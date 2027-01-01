// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* When the storage limit of the recordings is looked at, and that its thread never holds the program up. The pass itself
   is a stand-in, and a minute is 20 ms (tests/CMakeLists.txt). */

#include <dsd-neo/app_control/recording_tidy.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/user_data_dir.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "storage_limit.h"
#include "test_support.h"

/* The names stand for test_*() in this program (tests/CMakeLists.txt), which its storage_limit.c calls. Here they are the
   real ones. */
#undef dsd_mutex_init
#undef dsd_cond_init_monotonic
#undef dsd_path_file_mark
int dsd_mutex_init(dsd_mutex_t* mutex);
int dsd_cond_init_monotonic(dsd_cond_t* cond);
int dsd_path_file_mark(const char* path, dsd_file_mark_t* out);

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            DSD_FPRINTF(stderr, "%d: %s\n", __LINE__, #condition);                                                     \
            abort();                                                                                                   \
        }                                                                                                              \
    } while (0)

static dsd_mutex_t g_mu;
static int g_looks; /* how often the thread looked whether a pass is due */
static int g_passes;
static dsd_app_tidy_answer g_answer;
static int g_waits;    /* the next pass goes on until it is told to stop */
static int g_switches; /* the pass that waits leaves the session on another input */
static dsd_storage_limit* g_limit;
static int g_hangs;    /* the next pass hears nothing until this is 0 again */
static int g_told_end; /* how many of them were told to stop */
static int g_told;     /* what the last pass heard about what is played */
static char g_played[64];
static int g_no_mutex;
static int g_no_cond;

int
test_mutex_init(dsd_mutex_t* mutex) {
    return g_no_mutex ? -1 : dsd_mutex_init(mutex);
}

int
test_cond_init_monotonic(dsd_cond_t* cond) {
    return g_no_cond ? -1 : dsd_cond_init_monotonic(cond);
}

int
test_path_file_mark(const char* path, dsd_file_mark_t* out) {
    dsd_mutex_lock(&g_mu);
    g_looks++;
    dsd_mutex_unlock(&g_mu);
    return dsd_path_file_mark(path, out);
}

static void
take_path(void* to, const char* path) {
    (void)to;
    DSD_SNPRINTF(g_played, sizeof g_played, "%s", path);
}

static int
read_now(const int* value) {
    dsd_mutex_lock(&g_mu);
    const int now = *value;
    dsd_mutex_unlock(&g_mu);
    return now;
}

/* Has the pass @p request tell what is played, as before a removal. */
static void
ask_played(const dsd_app_tidy_request* request) {
    dsd_mutex_lock(&g_mu);
    g_played[0] = '\0';
    g_told = request->played(request->user, take_path, NULL);
    dsd_mutex_unlock(&g_mu);
}

/* What storage_limit.c calls for dsd_app_recording_tidy(). */
dsd_app_tidy_answer
test_recording_tidy(const dsd_app_tidy_request* request, size_t* removed) {
    (void)removed;
    char data_dir[4096];
    CHECK(strcmp(request->root, "root") == 0 && request->limit == DSD_APP_TIDY_SHARED_LIMIT);
    CHECK(strcmp(request->data_dir, dsd_user_data_dir(data_dir, sizeof data_dir) == 0 ? data_dir : "") == 0);
    ask_played(request);
    dsd_mutex_lock(&g_mu);
    g_passes++;
    const dsd_app_tidy_answer answer = g_answer;
    const int waits = g_waits;
    const int hangs = g_hangs;
    g_waits = 0;
    dsd_mutex_unlock(&g_mu);
    while (waits && !request->stop(request->user)) {
        dsd_sleep_ms(1);
    }
    while (hangs && read_now(&g_hangs)) {
        dsd_sleep_ms(1);
    }
    if (!waits && !hangs) {
        return answer;
    }
    CHECK(request->stop(request->user) != 0);
    ask_played(request);
    if (read_now(&g_switches)) {
        dsd_storage_limit_input(g_limit, DSD_STORAGE_INPUT_OTHER);
    }
    dsd_mutex_lock(&g_mu);
    g_told_end++;
    dsd_mutex_unlock(&g_mu);
    return DSD_APP_TIDY_STOPPED;
}

static void
await(const int* value, int at_least) {
    for (int i = 0; i < 10000 && read_now(value) < at_least; i++) {
        dsd_sleep_ms(1);
    }
    CHECK(read_now(value) >= at_least);
}

static void
set(dsd_app_tidy_answer answer, int waits, int hangs) {
    dsd_mutex_lock(&g_mu);
    g_answer = answer;
    g_waits = waits;
    g_hangs = hangs;
    g_told_end = 0;
    g_passes = 0;
    dsd_mutex_unlock(&g_mu);
}

/* The thread looks twice more: whatever was due when this was called, or is since, has begun by then. */
static void
await_looks(void) {
    await(&g_looks, read_now(&g_looks) + 3);
}

static void
write_journal(const char* path, const char* text) {
    char whole[DSD_TEST_PATH_MAX]; /* it appears at once: each look at it is the same then */
    DSD_SNPRINTF(whole, sizeof whole, "%s.new", path);
    FILE* fp = dsd_fopen_private(whole, "wb");
    CHECK(fp != NULL && fputs(text, fp) >= 0 && fclose(fp) == 0 && rename(whole, path) == 0);
}

/* When a pass begins. */
static void
check_times(const char* journal) {
    /* Once at the start, then only when something was recorded, and once more at the end. */
    set(DSD_APP_TIDY_DONE, 0, 0);
    dsd_storage_limit* limit = dsd_storage_limit_begin("root", journal, "played.wav");
    CHECK(limit != NULL);
    await(&g_passes, 1);
    await_looks();
    CHECK(read_now(&g_passes) == 1 && strcmp(g_played, "played.wav") == 0);
    write_journal(journal, "{}\n");
    await(&g_passes, 2);
    await_looks();
    CHECK(read_now(&g_passes) == 2);
    dsd_storage_limit_end(limit, 60000);
    CHECK(g_passes == 3);

    /* As long as a pass asks for another one. None begins once the exit flag is up, but for the last. */
    set(DSD_APP_TIDY_HELD_BACK, 0, 0);
    limit = dsd_storage_limit_begin("root", journal, "");
    await(&g_passes, 4);
    dsd_exitflag_store(1);
    await_looks(); /* one that began before is through */
    const int until_then = read_now(&g_passes);
    await_looks();
    CHECK(read_now(&g_passes) == until_then);
    dsd_storage_limit_end(limit, 60000);
    CHECK(g_passes == until_then + 1);
    dsd_exitflag_store(0);
}

/* When one ends. */
static void
check_stops(const char* journal) {
    /* One that runs stops when the flag comes up, and when the session is over: the last one is another. */
    for (int with_flag = 0; with_flag < 2; with_flag++) {
        set(DSD_APP_TIDY_DONE, 1, 0);
        dsd_storage_limit* limit = dsd_storage_limit_begin("root", journal, "");
        await(&g_passes, 1);
        CHECK(read_now(&g_told_end) == 0);
        dsd_exitflag_store(with_flag);
        if (with_flag) {
            await(&g_told_end, 1);
        }
        dsd_storage_limit_end(limit, 60000);
        CHECK(g_told_end == 1 && g_passes == 2);
        dsd_exitflag_store(0);
    }

    /* One that hears nothing is not waited for longer than was said. When it comes back it is told to stop, and that
       nobody knows what is played. */
    set(DSD_APP_TIDY_DONE, 0, 1);
    dsd_storage_limit* limit = dsd_storage_limit_begin("root", journal, "played.wav");
    await(&g_passes, 1);
    dsd_storage_limit_end(limit, 50);
    CHECK(read_now(&g_told_end) == 0);
    dsd_mutex_lock(&g_mu);
    g_hangs = 0;
    dsd_mutex_unlock(&g_mu);
    await(&g_told_end, 1);
    CHECK(read_now(&g_told) == -1 && read_now(&g_passes) == 1);
}

/* What a command of the session does to it. */
static void
check_input(const char* journal) {
    /* While a command runs none begins, and one that runs stops. It goes on when the input is the same after it. */
    set(DSD_APP_TIDY_DONE, 1, 0);
    dsd_storage_limit* limit = dsd_storage_limit_begin("root", journal, "a.wav");
    await(&g_passes, 1);
    CHECK(read_now(&g_told) == 0);
    dsd_storage_limit_input(limit, DSD_STORAGE_INPUT_IN_A_COMMAND);
    await(&g_told_end, 1);
    CHECK(read_now(&g_told) == -1);
    await_looks();
    CHECK(read_now(&g_passes) == 1);
    dsd_storage_limit_input(limit, DSD_STORAGE_INPUT_SAME);
    await(&g_passes, 2);
    dsd_storage_limit_end(limit, 60000);
    CHECK(g_passes == 3);

    /* On another input it is over: one that runs stops, and there is no other one, neither when it is the first input
       again nor at the end. */
    set(DSD_APP_TIDY_HELD_BACK, 1, 0);
    limit = dsd_storage_limit_begin("root", journal, "a.wav");
    await(&g_passes, 1);
    dsd_storage_limit_input(limit, DSD_STORAGE_INPUT_OTHER);
    dsd_storage_limit_input(limit, DSD_STORAGE_INPUT_IN_A_COMMAND);
    dsd_storage_limit_input(limit, DSD_STORAGE_INPUT_SAME);
    await(&g_told_end, 1);
    dsd_storage_limit_end(limit, 60000);
    CHECK(g_passes == 1 && g_told == -1);
    /* The same when the session ends at once. */
    set(DSD_APP_TIDY_DONE, 1, 0);
    g_switches = 1;
    g_limit = dsd_storage_limit_begin("root", journal, "a.wav");
    await(&g_passes, 1);
    dsd_storage_limit_end(g_limit, 60000);
    CHECK(g_passes == 1 && g_told_end == 1);
    g_switches = 0;
}

/* When there is none. */
static void
check_without(const char* journal) {
    /* Without what the thread needs there is none, and that harms nothing. */
    g_no_mutex = 1;
    CHECK(dsd_storage_limit_begin("root", journal, "") == NULL);
    g_no_mutex = 0;
    g_no_cond = 1;
    CHECK(dsd_storage_limit_begin("root", journal, "") == NULL);
    g_no_cond = 0;

    /* Without locks there is none but the first. */
    set(DSD_APP_TIDY_NO_LOCKS, 0, 0);
    dsd_storage_limit* limit = dsd_storage_limit_begin("root", journal, "");
    await(&g_passes, 1);
    dsd_storage_limit_end(limit, 60000);
    CHECK(g_passes == 1);
    dsd_storage_limit_end(NULL, 0);
}

int
main(void) {
    char dir[DSD_TEST_PATH_MAX];
    char journal[DSD_TEST_PATH_MAX];
    CHECK(dsd_mutex_init(&g_mu) == 0 && dsd_test_mkdtemp(dir, sizeof dir, "storage_limit") != NULL);
    CHECK(dsd_test_path_join(journal, sizeof journal, dir, "recordings.jsonl") == 0);

    check_times(journal);
    check_stops(journal);
    check_input(journal);
    check_without(journal);
    CHECK(remove(journal) == 0 && dsd_test_rmdir(dir) == 0);
    return 0;
}
