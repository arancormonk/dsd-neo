// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * An event log (-J) that cannot open (issue #1023): its events are dropped as before, and now it is said, once per
 * destination per session. Events to a path under a regular file (destination A), a switch to B, back to A, then a new
 * session on A; nine more destinations and back to the first; the staged replay of a run's first records; a notice
 * written inside the event-history transaction, said after it, to a log tap that reads call state; and a destination
 * that opens (the control).
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/staged_text.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/log.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "test_support.h"

static dsd_opts* g_opts;
static dsd_state* g_state;
static char g_dir[DSD_TEST_PATH_MAX];
static int g_failures;

static const char* const k_files[] = {"blocker", "events.log", NULL};

#define EXPECT(cond, ...)                                                                                              \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            DSD_FPRINTF(stderr, "%s:%d: ", __func__, __LINE__);                                                        \
            DSD_FPRINTF(stderr, __VA_ARGS__);                                                                          \
            DSD_FPRINTF(stderr, "\n");                                                                                 \
            g_failures++;                                                                                              \
        }                                                                                                              \
    } while (0)

/* Error lines that name an event log, counted through the log tap, and the last one's text. */
static int g_event_log_errors;
static char g_last_error[1536];

/* While set, the tap reads call state for each error line, as a tap that adds call context to errors does. It reads on
   a helper thread and waits up to two seconds for it, so a line said while this thread holds the call-state lock shows
   as a read that did not finish instead of a test that never ends. */
static int g_tap_reads_call_state;
static int g_call_state_reads;
static int g_call_state_reads_blocked;
static atomic_int g_read_done;

static dsd_thread_t g_reader;
static int g_reader_running;

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    read_call_state(void* arg) {
    (void)arg;
    dsd_call_snapshot call;
    (void)dsd_call_state_get(g_state, 0, &call);
    atomic_store(&g_read_done, 1);
    DSD_THREAD_RETURN;
}

static void
tap_read_call_state(void) {
    if (g_reader_running) {
        return;
    }
    atomic_store(&g_read_done, 0);
    if (dsd_thread_create(&g_reader, read_call_state, NULL) != 0) {
        g_call_state_reads_blocked++;
        return;
    }
    g_reader_running = 1;
    for (int waited = 0; waited < 2000 && atomic_load(&g_read_done) == 0; waited += 5) {
        dsd_sleep_ms(5);
    }
    if (atomic_load(&g_read_done) == 0) {
        g_call_state_reads_blocked++;
    }
    g_call_state_reads++;
    /* A blocked read finishes once the lock is released, after this tap returns: the test joins it then. */
}

static void
count_errors(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)ctx;
    if (level == LOG_LEVEL_ERROR && text != NULL && strstr(text, "event log") != NULL) {
        g_event_log_errors++;
        DSD_SNPRINTF(g_last_error, sizeof g_last_error, "%s", text);
        if (g_tap_reads_call_state) {
            tap_read_call_state();
        }
    }
}

static void
path_in_dir(char* out, size_t out_size, const char* leaf) {
    if (dsd_test_path_join(out, out_size, g_dir, leaf) != 0) {
        DSD_FPRINTF(stderr, "path_join(%s) failed\n", leaf);
        exit(1);
    }
}

static void
log_to(const char* leaf) {
    path_in_dir(g_opts->event_out_file, sizeof g_opts->event_out_file, leaf);
}

static void
log_events(int n) {
    for (int i = 0; i < n; i++) {
        Event_History* row = &g_state->event_history_s[0].Event_History_Items[0];
        DSD_MEMSET(row, 0, sizeof *row);
        char line[64];
        DSD_SNPRINTF(line, sizeof line, "2026-01-02 03:04:05 event %d;", i);
        write_event_to_log_file(g_opts, g_state, 0, 0, line);
    }
}

static void
expect_said(const char* what, int count, const char* leaf) {
    EXPECT(g_event_log_errors == count, "%s: %d error lines, want %d", what, g_event_log_errors, count);
    if (leaf != NULL) {
        char path[DSD_TEST_PATH_MAX];
        path_in_dir(path, sizeof path, leaf);
        char want[DSD_TEST_PATH_MAX + 128];
        DSD_SNPRINTF(want, sizeof want, "Error - could not open event log file %s; events are not saved to it\n", path);
        EXPECT(strcmp(g_last_error, want) == 0, "%s: said \"%s\", want \"%s\"", what, g_last_error, want);
    }
}

static void
test_once_per_destination_per_session(void) {
    dsd_event_log_session_reset();
    g_event_log_errors = 0;

    log_to("blocker/events.log"); /* A */
    log_events(3);
    expect_said("A", 1, "blocker/events.log");

    log_to("blocker/other.log"); /* B */
    log_events(2);
    expect_said("B", 2, "blocker/other.log");

    log_to("blocker/events.log"); /* back to A: said already this session */
    log_events(2);
    expect_said("back to A", 2, NULL);

    dsd_event_log_session_reset(); /* a new session on A */
    log_events(2);
    expect_said("new session on A", 3, "blocker/events.log");
}

/* Nine more destinations after the first, each said once, then the first again: still said once this session. */
static void
test_every_destination_is_kept_for_the_session(void) {
    dsd_event_log_session_reset();
    g_event_log_errors = 0;
    char leaf[64];
    for (int i = 0; i < 10; i++) {
        DSD_SNPRINTF(leaf, sizeof leaf, "blocker/d%d.log", i);
        log_to(leaf);
        log_events(2);
    }
    expect_said("ten destinations", 10, "blocker/d9.log");
    for (int i = 0; i < 10; i++) {
        DSD_SNPRINTF(leaf, sizeof leaf, "blocker/d%d.log", i);
        log_to(leaf);
        log_events(1);
    }
    expect_said("back through all ten", 10, NULL);
}

/* A system notice writes its event-log line inside the event-history transaction: the failure is said after the
   transaction released the call-state lock, so a tap that reads call state gets it. */
static void
test_failure_is_said_outside_the_transaction(void) {
    dsd_event_log_session_reset();
    g_event_log_errors = 0;
    g_call_state_reads = 0;
    g_call_state_reads_blocked = 0;
    log_to("blocker/events.log");
    g_tap_reads_call_state = 1;
    EXPECT(dsd_event_emit_system_notice(g_opts, g_state, 0, "a notice") == 0, "the notice was refused");
    g_tap_reads_call_state = 0;
    expect_said("notice", 1, "blocker/events.log");
    EXPECT(g_call_state_reads == 1, "the tap read call state %d times, want 1", g_call_state_reads);
    EXPECT(g_call_state_reads_blocked == 0, "the tap's call-state read waited on a lock the writer held");
    if (g_reader_running) {
        (void)dsd_thread_join(g_reader);
        g_reader_running = 0;
    }
}

/* A run's first records are staged and replayed when its outputs open: the replay says it once, and only then. */
static void
test_staged_replay_says_it_once(void) {
    dsd_event_log_session_reset();
    g_event_log_errors = 0;
    log_to("blocker/events.log");
    dsd_staged_text_begin();
    log_events(3);
    expect_said("staged, not replayed yet", 0, NULL);
    dsd_staged_text_activate(g_opts);
    expect_said("replayed", 1, "blocker/events.log");
    log_events(2);
    expect_said("after the replay", 1, NULL);
}

static void
test_a_log_that_opens_says_nothing(void) {
    dsd_event_log_session_reset();
    g_event_log_errors = 0;
    log_to("events.log");
    log_events(2);
    expect_said("opens", 0, NULL);
    char path[DSD_TEST_PATH_MAX];
    path_in_dir(path, sizeof path, "events.log");
    FILE* f = dsd_fopen_private(path, "rb");
    EXPECT(f != NULL, "the event log was not written");
    if (f != NULL) {
        char buf[256] = {0};
        const size_t n = fread(buf, 1, sizeof buf - 1U, f);
        buf[n] = '\0';
        EXPECT(strstr(buf, "event 1;") != NULL, "the event log holds \"%s\"", buf);
        (void)fclose(f);
    }
}

int
main(void) {
    if (dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsdneo_event_log_open") == NULL) {
        DSD_FPRINTF(stderr, "mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    char blocker[DSD_TEST_PATH_MAX];
    path_in_dir(blocker, sizeof blocker, "blocker");
    FILE* f = dsd_fopen_private(blocker, "wb");
    if (f == NULL || fclose(f) != 0) {
        DSD_FPRINTF(stderr, "could not make %s\n", blocker);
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
    initState(g_state);
    if (g_state->event_history_s == NULL) {
        DSD_FPRINTF(stderr, "no event history\n");
        return 1;
    }
    dsd_neo_log_set_tap(count_errors, NULL);

    test_once_per_destination_per_session();
    test_every_destination_is_kept_for_the_session();
    test_failure_is_said_outside_the_transaction();
    test_staged_replay_says_it_once();
    test_a_log_that_opens_says_nothing();

    freeState(g_state);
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
