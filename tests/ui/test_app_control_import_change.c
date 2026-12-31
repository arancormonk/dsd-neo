// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * APP_CONTROL_IMPORT_CHANGE_*: imports put in, replaced and taken away, all or none, beside another program
 * (dsd-neo/app_control/import_change.h). One case for each run, named by the first argument, since a program shares its
 * files until it ends. What goes wrong half way is in test_app_control_import_change_faults.c.
 *
 * import_change.c and managed_share.c are built for this test (tests/CMakeLists.txt): the first with its test hooks,
 * and the mutex, the syncs and the looks at files asked for through here, the second with the lock between the
 * programs.
 */

#include <assert.h>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "file_system_probe.h"
#include "import_change_checks.h"
#include "managed_folder.h"
#include "managed_lock_seam.h"
#include "second_process.h"
#include "test_support.h"

#undef dsd_file_lock_take
dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);
#undef dsd_managed_file_lock
#undef dsd_managed_file_unlock
void dsd_managed_file_lock(void);
void dsd_managed_file_unlock(void);
#undef dsd_fsync
#undef dsd_fsync_parent_dir
#undef dsd_path_file_mark
#undef dsd_path_object
int dsd_path_object(const char* path, dsd_file_object_t* out);
int dsd_path_file_mark(const char* path, dsd_file_mark_t* out);
int dsd_fsync(int fd);
void dsd_fsync_parent_dir(const char* path);
/* What import_change.c calls for them. */
void test_managed_file_lock(void);
void test_managed_file_unlock(void);
int test_fsync(int fd);
void test_fsync_parent_dir(const char* path);
int test_path_file_mark(const char* path, dsd_file_mark_t* out);
int test_path_object(const char* path, dsd_file_object_t* out);

#define SECOND "--second"

/* ---- seams ---- */

static int g_broken_locks;
static int g_waits;
static int g_mutex_held;
static int g_mutex_holds;
static uint64_t g_mutex_since;
static uint64_t g_mutex_longest;
static uint64_t g_mutex_all;

dsd_file_lock_status
test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    assert(!g_mutex_held); /* nobody waits for another program behind the mutex */
    g_waits += deadline_ns != 0U ? 1 : 0;
    if (g_broken_locks != 0) {
        *out = NULL;
        errno = g_broken_locks == 1 ? ENOTSUP : EACCES;
        return g_broken_locks == 1 ? DSD_FILE_LOCK_UNSUPPORTED : DSD_FILE_LOCK_FAILED;
    }
    return dsd_file_lock_take(path, shared, deadline_ns, out);
}

void
break_locks(int how) {
    g_broken_locks = how;
}

int
lock_waits(void) {
    return g_waits;
}

void
test_managed_file_lock(void) {
    dsd_managed_file_lock();
    g_mutex_held = 1;
    g_mutex_holds++;
    g_mutex_since = dsd_time_monotonic_ns();
}

void
test_managed_file_unlock(void) {
    const uint64_t held = dsd_time_monotonic_ns() - g_mutex_since;
    g_mutex_longest = held > g_mutex_longest ? held : g_mutex_longest;
    g_mutex_all += held;
    g_mutex_held = 0;
    dsd_managed_file_unlock();
}

/* Only a power cut asks for it, and a slow disk takes minutes for all the stops and failures. */
static int g_syncs;
static int g_synced;
static int g_fail_at;

/* Whether the sync that is asked for now works. Never with the mutex: nobody waits for a disk behind it. */
static int
sync_works(void) {
    assert(!g_mutex_held);
    g_synced++;
    return g_synced != g_fail_at;
}

int
test_fsync(int fd) {
    if (!sync_works()) {
        errno = EIO;
        return -1;
    }
    return g_syncs ? dsd_fsync(fd) : 0;
}

void
test_fsync_parent_dir(const char* path) {
    (void)sync_works();
    if (g_syncs) {
        dsd_fsync_parent_dir(path);
    }
}

int
syncs_since(int fail_at) {
    const int synced = g_synced;
    g_synced = 0;
    g_fail_at = fail_at;
    return synced;
}

static int g_blind_looks;
static char g_blind_at[DSD_TEST_PATH_MAX];

int
test_path_file_mark(const char* path, dsd_file_mark_t* out) {
    const int blind = g_blind_looks > 0;
    g_blind_looks -= blind;
    if (blind || same_place(path, g_blind_at)) {
        DSD_MEMSET(out, 0, sizeof *out);
        errno = EACCES;
        return -1;
    }
    return dsd_path_file_mark(path, out);
}

static int g_blind_folders;

int
test_path_object(const char* path, dsd_file_object_t* out) {
    if (g_blind_folders > 0) {
        g_blind_folders--;
        DSD_MEMSET(out, 0, sizeof *out);
        errno = EACCES;
        return -1;
    }
    return dsd_path_object(path, out);
}

void
fail_folder_looks(int count) {
    g_blind_folders = count;
}

void
fail_looks(int count, const char* path) {
    g_blind_looks = count;
    DSD_SNPRINTF(g_blind_at, sizeof g_blind_at, "%s", path);
}

int
mutex_held(void) {
    return g_mutex_held;
}

int
mutex_holds(void) {
    return g_mutex_holds;
}

uint64_t
mutex_longest_ns(void) {
    return g_mutex_longest;
}

uint64_t
mutex_all_ns(void) {
    return g_mutex_all;
}

void
mutex_reset(void) {
    g_mutex_holds = 0;
    g_mutex_all = 0U;
    g_mutex_longest = 0U;
}

/* ---- the folder ---- */

static const char*
path_in(const char* folder, const char* name) {
    enum { paths = 64 };

    static char at[paths][DSD_TEST_PATH_MAX];
    static size_t next;
    char* path = at[next++ % paths];
    const int n = DSD_SNPRINTF(path, DSD_TEST_PATH_MAX, "%s/%s", folder, name);
    assert(n > 0 && n < DSD_TEST_PATH_MAX);
#ifdef _WIN32
    for (char* p = path + strlen(folder); *p != '\0'; p++) {
        *p = (char)(*p == '/' ? '\\' : *p);
    }
#endif
    return path;
}

const char*
here(const char* name) {
    return path_in(g_dir, name);
}

const char*
beside(const char* name) {
    return path_in(g_marks, name);
}

const char*
marks(void) {
    return g_marks;
}

int
same_place(const char* path, const char* ours) {
    if (strncmp(ours, g_dir, strlen(g_dir)) != 0) {
        return 0;
    }
    const char* below = ours + strlen(g_dir); /* what is before that can be spelled in two ways */
    const size_t len = strlen(path);
    const size_t n = strlen(below);
    size_t i = 0;
    while (len >= n && i < n
           && (path[len - n + i] == below[i] || (path[len - n + i] == '\\' && below[i] == '/')
               || (path[len - n + i] == '/' && below[i] == '\\'))) {
        i++;
    }
    return n > 0U && i == n;
}

void
put_file(const char* path, const char* text) {
    put(path, text);
}

int
file_is(const char* path, const char* text) {
    char got[512];
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return 0;
    }
    const size_t n = fread(got, 1U, sizeof got, fp);
    assert(fclose(fp) == 0 && n < sizeof got);
    return n == strlen(text) && memcmp(got, text, n) == 0;
}

int
is_there(const char* path) {
    const int there = dsd_path_exists_nofollow(path);
    assert(there >= 0);
    return there;
}

void
make_folder(const char* path) {
    assert(dsd_mkdir(path, 0700) == 0 || errno == EEXIST);
}

static int
count_entry(const char* name, void* user) {
    (void)name;
    (*(int*)user)++;
    return 0;
}

int
entries_in(const char* path) {
    int count = 0;
    if (is_there(path)) {
        assert(dsd_dir_list_all(path, count_entry, &count) == 0);
    }
    return count;
}

int
changes_left(void) {
    return entries_in(here("imports/.staging"));
}

void
put_import(const char* path, const char* text, const char* record) {
    char side[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", path);
    put(path, text);
    if (record != NULL) {
        put(side, record);
    }
}

int
import_is(const char* path, const char* text, const char* record) {
    char side[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", path);
    return (text != NULL ? file_is(path, text) : !is_there(path))
           && (record != NULL ? file_is(side, record) : !is_there(side));
}

void
clear_import(const char* path) {
    static const char* const k_endings[] = {"", ".rr", ".bak.1", ".bak.2", ".rr.bak.1"};
    for (size_t i = 0; i < sizeof k_endings / sizeof k_endings[0]; i++) {
        char name[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(name, sizeof name, "%s%s", path, k_endings[i]);
        (void)dsd_remove_file(name);
        assert(!is_there(name));
    }
}

dsd_app_import_seen
seen_with(const char* path, const char* bundle) {
    dsd_app_import_seen seen;
    assert(dsd_app_import_look(path, bundle, &seen) == 0);
    return seen;
}

dsd_app_import_seen
seen_at(const char* path) {
    return seen_with(path, NULL);
}

dsd_app_import_seen
nothing_seen(void) {
    dsd_app_import_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    return seen;
}

dsd_app_import_outcome
put_in(dsd_app_import_change* change, const char* path, const dsd_app_import_seen* seen, const char* text,
       const char* record, const char* bundle) {
    const dsd_app_import_content content = {.text = text, .len = strlen(text), .record = record, .bundle = bundle};
    return dsd_app_import_put(change, path, seen, &content);
}

/* ---- the programs ---- */

void
share(void) {
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED && dsd_managed_has_slot());
}

int
use_file(const char* name) {
    char before[DSD_TEST_PATH_MAX];
    assert(dsd_test_getcwd(before, sizeof before) != NULL && dsd_test_chdir(g_dir) == 0);
    const int used = dsd_managed_use(name);
    assert(dsd_test_chdir(before) == 0);
    return used;
}

void
lose_slot(void) {
    dsd_file_lock* lock = NULL;
    dsd_managed_session_begin();
    assert(dsd_file_lock_take(in_dir("library.lock"), 0, 0U, &lock) == DSD_FILE_LOCK_OK);
    dsd_managed_session_end();
    dsd_file_lock_release(lock);
    assert(!dsd_managed_has_slot());
}

void
await_slots(void) {
    const uint64_t limit_ns = dsd_time_monotonic_ns() + UINT64_C(60000000000);
    for (int number = 1; number <= 2; number++) {
        char name[64];
        dsd_file_lock* lock = NULL;
        DSD_SNPRINTF(name, sizeof name, "library.sessions/%02d.lock", number);
        if (is_there(here(name))) {
            assert(dsd_file_lock_take(here(name), 0, limit_ns, &lock) == DSD_FILE_LOCK_OK);
            dsd_file_lock_release(lock);
        }
    }
}

static int run(int argc, char** argv);

dsd_test_process*
start_part(const char* part, const char* word) {
    const char* const args[] = {SECOND, part, g_marks, word, NULL};
    dsd_test_process* second = dsd_test_process_start(run, args);
    assert(second != NULL);
    return second;
}

int
run_part(const char* part, const char* word) {
    return dsd_test_process_wait(start_part(part, word));
}

dsd_test_process*
start_waiting(const char* part, const char* word) {
    dsd_test_mark_clear(g_marks, "go");
    dsd_test_mark_clear(g_marks, "done");
    dsd_test_mark_clear(g_marks, "let-go");
    return start_part(part, word);
}

void
go_on(void) {
    assert(dsd_test_mark_set(g_marks, "go") == 0);
    assert(dsd_test_mark_await(g_marks, "done") == 0);
}

void
let_go(dsd_test_process* second) {
    assert(dsd_test_mark_set(g_marks, "let-go") == 0);
    assert(dsd_test_process_wait(second) == 0);
}

/* The other half of the three above. */
static void
await_go(void) {
    assert(dsd_test_mark_await(g_marks, "go") == 0);
}

static void
say_done(void) {
    assert(dsd_test_mark_set(g_marks, "done") == 0);
    assert(dsd_test_mark_await(g_marks, "let-go") == 0);
}

/* The parts: another program that runs, one whose session uses the file @p word, one that holds the lock. */
static int
second_part(const char* part, const char* word) {
    if (strcmp(part, "run") == 0) {
        await_go();
        share();
        say_done();
        return 0;
    }
    if (strcmp(part, "use") == 0) {
        await_go();
        assert(dsd_managed_share(g_dir, "desktop window") == DSD_MANAGED_SHARED);
        dsd_managed_session_begin();
        assert(use_file(word) == 1 && dsd_managed_session_narrow() == 0);
        say_done();
        dsd_managed_session_end();
        return 0;
    }
    if (strcmp(part, "hold-lock") == 0) {
        dsd_file_lock* lock = NULL;
        await_go();
        assert(dsd_file_lock_take(in_dir("library.lock"), 0, 0U, &lock) == DSD_FILE_LOCK_OK);
        say_done();
        dsd_file_lock_release(lock);
        return 0;
    }
    if (strcmp(part, "start") == 0) {
        share();
        return 0;
    }
    return faults_part(part, word);
}

/* ---- the cases ---- */

dsd_app_import_change*
begun(void) {
    dsd_app_import_change* change = dsd_app_import_change_new();
    assert(change != NULL && changes_left() == 1);
    return change;
}

dsd_app_import_outcome
finish(dsd_app_import_change* change) {
    dsd_app_import_left left;
    const dsd_app_import_outcome outcome = dsd_app_import_commit(change, &left);
    assert(left.count == 0U && left.path[0] == '\0' && left.kept[0] == '\0');
    dsd_app_import_change_free(change);
    assert(changes_left() == 0);
    return outcome;
}

/* Only with a lock that works: the mode says so, not that the files are shared. */
static int
case_unshared(void) {
    assert(dsd_managed_current_mode() == DSD_MANAGED_UNSHARED && dsd_app_import_change_new() == NULL);
    assert(!is_there(here("imports/.staging")));
    return 0;
}

static int
case_no_locks(void) {
    break_locks(1);
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_NO_LOCKS && dsd_managed_is_shared());
    assert(dsd_managed_current_mode() == DSD_MANAGED_NO_LOCKS && dsd_app_import_change_new() == NULL);
    assert(!is_there(here("imports/.staging")));
    return 0;
}

static int
case_broken_locks(void) {
    break_locks(2);
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_BROKEN && dsd_managed_is_shared());
    assert(dsd_managed_current_mode() == DSD_MANAGED_BROKEN && dsd_app_import_change_new() == NULL);
    assert(!is_there(here("imports/.staging")));
    return 0;
}

static int
case_all_kinds(void) {
    const char* fresh = here("imports/new one.csv");
    const char* over = here("imports/over.csv");
    const char* gone = here("imports/sub/gone.csv");
    g_syncs = 1;
    share();
    put_import(over, "old\n", RECORD_OLD);
    put_import(gone, "old\n", RECORD_OLD);
    const dsd_app_import_seen none = nothing_seen();
    const dsd_app_import_seen seen_over = seen_at(over);
    const dsd_app_import_seen seen_gone = seen_at(gone);

    dsd_app_import_change* change = begun();
    assert(put_in(change, fresh, &none, "new\nline\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(put_in(change, over, &seen_over, "", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_take_away(change, gone, &seen_gone, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(import_is(fresh, NULL, NULL) && import_is(over, "old\n", RECORD_OLD)
           && import_is(gone, "old\n", RECORD_OLD));
    assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(import_is(fresh, "new\nline\n", RECORD_OWN) && import_is(over, "", RECORD_NEW)
           && import_is(gone, NULL, NULL));
    assert(changes_left() == 0);
    assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_FAILED); /* once is all */
    dsd_app_import_change_free(change);

    /* A record without its file is taken away, or taken over by a new file. */
    put(here("imports/orphan.csv.rr"), RECORD_OLD);
    const dsd_app_import_seen orphan = seen_at(here("imports/orphan.csv"));
    change = begun();
    assert(dsd_app_import_take_away(change, here("imports/orphan.csv"), &orphan, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && import_is(here("imports/orphan.csv"), NULL, NULL));

    change = begun(); /* an empty one, and one that is given up */
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE);
    change = begun();
    assert(put_in(change, here("imports/never.csv"), &none, "x", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    dsd_app_import_change_free(change);
    dsd_app_import_change_free(NULL);
    assert(changes_left() == 0 && import_is(here("imports/never.csv"), NULL, NULL));
    clear_import(over);
    clear_import(fresh);
    return 0;
}

static int
is_seen(const dsd_app_import_seen* a, const dsd_app_import_seen* b) {
    return dsd_file_mark_same(&a->file, &b->file) == 1 && dsd_file_mark_same(&a->record, &b->record) == 1;
}

/* Another file with @p text in the place of the one at @p path: the old one is there until then, so they are two. */
static void
put_other(const char* path, const char* text) {
    const char* staged = here("put-other");
    put(staged, text);
    assert(dsd_replace_file_with_temp(staged, path) == 0);
}

/* What a change put in is known by the marks of its own files, whatever somebody else has put there since. */
static int
case_installed(void) {
    const char* fresh = here("imports/new one.csv");
    const char* over = here("imports/over.csv");
    const char* gone = here("imports/gone.csv");
    share();
    for (int copies = 0; copies < 2; copies++) {
        dsd_app_import_seen seen;
        dsd_app_import_change_copies_for_test(copies);
        put_import(over, "old\n", RECORD_OLD);
        put_import(gone, "old\n", RECORD_OLD);
        const dsd_app_import_seen none = nothing_seen();
        const dsd_app_import_seen seen_over = seen_at(over);
        const dsd_app_import_seen seen_gone = seen_at(gone);
        dsd_app_import_change* change = begun();
        assert(put_in(change, fresh, &none, "new\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(put_in(change, over, &seen_over, "newer\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_app_import_take_away(change, gone, &seen_gone, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_app_import_installed(change, over, &seen) == -1 && !seen.file.object.kind); /* not yet */
        assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        const dsd_app_import_seen now = seen_at(over);
        put_other(over, "newer\n"); /* the same bytes, in files of their own */
        char side[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(side, sizeof side, "%s.rr", over);
        put_other(side, RECORD_NEW);
        const dsd_app_import_seen later = seen_at(over);
        assert(dsd_app_import_installed(change, over, &seen) == 0);
        assert(is_seen(&seen, &now) && !is_seen(&seen, &later));
        const dsd_app_import_seen now_fresh = seen_at(fresh);
        assert(dsd_app_import_installed(change, fresh, &seen) == 0 && is_seen(&seen, &now_fresh));
        assert(dsd_app_import_installed(change, gone, &seen) == -1 && !seen.file.object.kind);
        assert(dsd_app_import_installed(change, here("imports/other.csv"), &seen) == -1);
        dsd_app_import_change_free(change);

        /* Of a change that was refused nothing is in place. */
        change = begun();
        assert(put_in(change, fresh, &now_fresh, "x\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        put_import(fresh, "theirs\n", RECORD_OWN);
        assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_CHANGED);
        assert(dsd_app_import_installed(change, fresh, &seen) == -1);
        dsd_app_import_change_free(change);
        clear_import(fresh);
        clear_import(over);
    }
    dsd_app_import_change_copies_for_test(0);
    return 0;
}

/* Try to put a file at @p path in, in a change of its own. */
static dsd_app_import_outcome
try_put(const char* path, const char* record, const char* bundle) {
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_change* change = begun();
    const dsd_app_import_outcome outcome = put_in(change, path, &none, "x\n", record, bundle);
    if (outcome != DSD_APP_IMPORT_CHANGE_DONE) {
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED); /* not without what was refused */
        return outcome;
    }
    return finish(change);
}

static int
case_names(void) {
    static const char* const k_refused[] = {
        "imports/.csv",        "imports/.hidden.csv",  "imports/list.rr", "imports",        "imports/.staging/x",
        "elsewhere.csv",       "library/settings.csv", "imports/a.csv.",  "imports/a.csv ", "imports/list.RR",
        "imports/list.csv.Rr", "imports/sub/",         "library.lock",
    };
    /* They look like what a temporary file is called, and are none. */
    static const char* const k_taken[] = {"imports/fleet.old.tmp.ABC123",
                                          "imports/new-west.csv",
                                          "imports/a.csv.tmp.abcdef",
                                          "imports/12.old",
                                          "imports/keep",
                                          "imports/03-AbCdEf"};
    share();
    for (size_t i = 0; i < sizeof k_refused / sizeof k_refused[0]; i++) {
        assert(try_put(here(k_refused[i]), RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    }
#ifndef _WIN32
    /* Windows takes the "." away before anybody sees it: there that is the place without it. */
    assert(try_put(here("imports/sub./a.csv"), RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
#endif
    assert(try_put("name-without-a-folder.csv", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    for (size_t i = 0; i < sizeof k_taken / sizeof k_taken[0]; i++) {
        assert(try_put(here(k_taken[i]), RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(import_is(here(k_taken[i]), "x\n", RECORD_OWN));
    }
    for (size_t i = 0; i < sizeof k_taken / sizeof k_taken[0]; i++) {
        clear_import(here(k_taken[i]));
    }
    /* A folder of the imports is no bundle, nor is one with a dot; a record nobody can read is none. */
    assert(try_put(here("imports/a.csv"), RECORD_OWN, here("imports/bundles")) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(try_put(here("imports/a.csv"), RECORD_OWN, here("imports/bundles/.b")) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(try_put(here("imports/a.csv"), "sid = many\n", NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(try_put(here("imports/a.csv"), RECORD_NEW, here("imports/bundles/b")) == DSD_APP_IMPORT_CHANGE_FAILED);
    /* One path twice. */
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_change* change = begun();
    assert(put_in(change, here("imports/a.csv"), &none, "1", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(put_in(change, here("imports/a.csv"), &none, "2", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(here("imports/a.csv"), NULL, NULL));
    /* Nobody else asks for the staging folder either. */
    const char* staging = here("imports/.staging/01-abcdef/1");
    dsd_file_lock* claim = NULL;
    assert(dsd_managed_place_of(staging, 0) == DSD_MANAGED_OWN);
    assert(dsd_managed_claim(&staging, 1U, &claim) == DSD_MANAGED_REFUSED && claim == NULL);
    assert(dsd_managed_place_of(here("imports/.stagings"), 0) == DSD_MANAGED_IMPORT);
    char name[] = "not touched";
    assert(dsd_managed_import_name(here("imports/a.csv"), name, 0U) == DSD_MANAGED_UNTOLD);
    assert(strcmp(name, "not touched") == 0);
    return 0;
}

/* What becomes of an import between the look and the commit. */
typedef enum {
    MEANWHILE_NOTHING,
    MEANWHILE_WRITTEN,  /* the file is longer */
    MEANWHILE_REPLACED, /* another file has its place */
    MEANWHILE_GONE,
    MEANWHILE_RECORD, /* the record is another */
    MEANWHILE_RECORD_GONE,
    MEANWHILE_FOLDER, /* a folder has its place */
} meanwhile;

static void
meanwhile_at(const char* path, meanwhile what) {
    char side[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", path);
    if (what == MEANWHILE_WRITTEN) {
        FILE* fp = dsd_fopen_append_existing_regular(path);
        assert(fp != NULL && fputs("more\n", fp) >= 0 && fclose(fp) == 0);
    } else if (what == MEANWHILE_REPLACED) {
        put(beside("another"), "ol2\n"); /* as long as what is there */
        assert(dsd_replace_file_with_temp(beside("another"), path) == 0);
    } else if (what == MEANWHILE_RECORD) {
        put(side, RECORD_OLD "rows = 1\n");
    } else if (what == MEANWHILE_RECORD_GONE) {
        assert(dsd_remove_file(side) == 0);
    } else if (what == MEANWHILE_GONE || what == MEANWHILE_FOLDER) {
        assert(dsd_remove_file(path) == 0);
        assert(what == MEANWHILE_GONE || dsd_mkdir(path, 0700) == 0);
    }
}

/* The same once the commit has begun to move: what meanwhile_at() is given then. */
static struct {
    char path[DSD_TEST_PATH_MAX];
    meanwhile what;
} g_during;

static dsd_app_import_fate
change_during(dsd_app_import_step step, const char* from, const char* to) {
    (void)from;
    (void)to;
    if (step == DSD_APP_IMPORT_STEP_MOVE && g_during.path[0] != '\0') {
        char path[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(path, sizeof path, "%s", g_during.path);
        g_during.path[0] = '\0';
        meanwhile_at(path, g_during.what);
    }
    return DSD_APP_IMPORT_STEP_GO;
}

/* Changed before the commit, before it but after all was written, and while it moves another one. */
static int
case_changed(void) {
    dsd_app_import_change_steps_for_test(change_during);
    char path[DSD_TEST_PATH_MAX]; /* too many paths are asked for below for here()'s to last */
    char other[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(path, sizeof path, "%s", here("imports/a.csv"));
    DSD_SNPRINTF(other, sizeof other, "%s", here("imports/b.csv"));
    const dsd_app_import_seen none = nothing_seen();
    share();
    for (int takes = 0; takes < 2; takes++) {
        for (int late = 0; late < 3; late++) {
            for (int what = MEANWHILE_NOTHING; what <= MEANWHILE_FOLDER; what++) {
                put_import(path, "old\n", RECORD_OLD);
                const dsd_app_import_seen seen = seen_at(path);
                dsd_app_import_change* change = begun();
                if (!late) {
                    meanwhile_at(path, (meanwhile)what);
                }
                assert(put_in(change, other, &none, "b\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
                dsd_app_import_outcome outcome = takes ? dsd_app_import_take_away(change, path, &seen, NULL)
                                                       : put_in(change, path, &seen, "new\n", RECORD_OWN, NULL);
                /* A record that is another already is seen when it is read. */
                const int at_once = outcome == DSD_APP_IMPORT_CHANGE_CHANGED;
                assert(outcome == DSD_APP_IMPORT_CHANGE_DONE
                       || (at_once && !late && (what == MEANWHILE_RECORD || what == MEANWHILE_RECORD_GONE)));
                if (late == 1) {
                    meanwhile_at(path, (meanwhile)what);
                } else if (late == 2) {
                    DSD_SNPRINTF(g_during.path, sizeof g_during.path, "%s", path);
                    g_during.what = (meanwhile)what;
                }
                outcome = finish(change);
                assert(outcome
                       == (what == MEANWHILE_NOTHING ? DSD_APP_IMPORT_CHANGE_DONE
                           : at_once                 ? DSD_APP_IMPORT_CHANGE_FAILED
                                                     : DSD_APP_IMPORT_CHANGE_CHANGED));
                assert((what == MEANWHILE_NOTHING) == import_is(other, "b\n", RECORD_OWN));
                assert(what != MEANWHILE_REPLACED || file_is(path, "ol2\n"));
                assert(what != MEANWHILE_WRITTEN || file_is(path, "old\nmore\n"));
                if (what == MEANWHILE_FOLDER) {
                    assert(dsd_rmdir(path) == 0);
                }
                clear_import(path);
                clear_import(other);
            }
        }
    }
    return 0;
}

/* Somebody puts a file at the very place between the last look and the move. */
static dsd_app_import_fate
come_between(dsd_app_import_step step, const char* from, const char* to) {
    (void)from;
    if (step == DSD_APP_IMPORT_STEP_MOVE && same_place(to, here("imports/a.csv"))) {
        put(to, "mine\n");
    }
    return DSD_APP_IMPORT_STEP_GO;
}

static int
case_taken(void) {
    const char* path = here("imports/a.csv");
    const dsd_app_import_seen none = nothing_seen();
    share();
    dsd_app_import_change_steps_for_test(come_between);
    dsd_app_import_left left;
    dsd_app_import_change* late = begun();
    assert(put_in(late, path, &none, "x\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_commit(late, &left) == DSD_APP_IMPORT_CHANGE_TAKEN && left.count == 1U);
    dsd_app_import_change_steps_for_test(NULL);
    dsd_app_import_change_free(late);
    assert(import_is(path, "mine\n", NULL) && dsd_remove_tree(here("imports/.staging")) == 0);
    clear_import(path);
    /* Something came where nothing was. */
    put(path, "mine\n");
    assert(try_put(path, RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN && import_is(path, "mine\n", NULL));
    clear_import(path);
    put(here("imports/a.csv.rr"), RECORD_OLD);
    assert(try_put(path, RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN && import_is(path, NULL, RECORD_OLD));
    clear_import(path);
    if (dsd_test_make_link(beside("nowhere.csv"), path, 0)) {
        dsd_app_import_seen seen;
        assert(try_put(path, RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN && is_there(path));
        assert(dsd_app_import_look(path, NULL, &seen) == -1);
        clear_import(path);
    }
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    put(here("imports/bundles/b1/file"), "x");
    assert(try_put(path, RECORD_OWN, here("imports/bundles/b1")) == DSD_APP_IMPORT_CHANGE_TAKEN);
    assert(import_is(path, NULL, NULL) && file_is(here("imports/bundles/b1/file"), "x"));
    assert(dsd_remove_tree(here("imports/bundles")) == 0);

    /* The user's own bytes: without a record nothing goes over them, and nothing takes them away. */
    put(path, "mine\n");
    dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED);
    change = begun();
    assert(dsd_app_import_take_away(change, path, &seen, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(path, "mine\n", NULL));
    change = begun();
    assert(dsd_app_import_take_away(change, here("imports/none.csv"), &none, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED);
    /* With one that is not from RadioReference, or that nobody can read, no record from there does. */
    static const char* const k_records[] = {RECORD_OWN, "sid = many\n"};
    for (size_t i = 0; i < 2U; i++) {
        put_import(path, "mine\n", k_records[i]);
        seen = seen_at(path);
        change = begun();
        assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(path, "mine\n", k_records[i]));
        change = begun();
        assert(put_in(change, path, &seen, "new\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && import_is(path, "new\n", RECORD_OWN));
    }
    clear_import(path);
    return 0;
}

/* A new bundle with its import in it or beside it, one more revision in it, and both gone. */
static int
case_bundles(void) {
    const char* flat = here("imports/flat.csv");
    const char* inside = here("imports/bundles/b1/main.csv");
    const char* b1 = here("imports/bundles/b1");
    const char* b2 = here("imports/bundles/b2");
    const char* second = here("imports/bundles/b1/r2");
    char built[DSD_TEST_PATH_MAX];
    char inner[DSD_TEST_PATH_MAX];
    const dsd_app_import_seen none = nothing_seen();
    share();
    put_import(flat, "old\n", RECORD_OLD);
    dsd_app_import_seen seen = seen_at(flat);

    dsd_app_import_change* change = begun();
    assert(dsd_app_import_bundle_dir(change, built, sizeof built) == -1);
    assert(put_in(change, inside, &none, "main\n", RECORD_OWN, b1) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_bundle_dir(change, built, sizeof built) == 0);
    assert(dsd_test_path_join(inner, sizeof inner, built, "r1") == 0 && dsd_mkdir(inner, 0700) == 0);
    assert(dsd_test_path_join(built, sizeof built, inner, "keys.csv") == 0);
    put(built, "keys\n");
    assert(put_in(change, flat, &seen, "flat\n", RECORD_OWN, b2) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_bundle_dir(change, built, 4U) == -1);
    assert(dsd_app_import_bundle_dir(change, built, sizeof built) == 0);
    assert(dsd_test_path_join(inner, sizeof inner, built, "keys.csv") == 0);
    put(inner, "more\n");
    assert(!is_there(b1) && !is_there(b2));
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(import_is(inside, "main\n", RECORD_OWN) && file_is(here("imports/bundles/b1/r1/keys.csv"), "keys\n"));
    assert(import_is(flat, "flat\n", RECORD_OWN) && file_is(here("imports/bundles/b2/keys.csv"), "more\n"));

    /* One more revision goes in beside the first. */
    seen = seen_at(inside);
    change = begun();
    assert(put_in(change, inside, &seen, "main 2\n", RECORD_OWN, second) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && import_is(inside, "main 2\n", RECORD_OWN)
           && is_there(second));

    /* Gone with everything, but not when the import in it is another by now. */
    seen = seen_with(inside, b1);
    const dsd_app_import_seen seen_flat = seen_with(flat, b2);
    change = begun();
    assert(dsd_app_import_take_away(change, inside, &seen, b1) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_take_away(change, flat, &seen_flat, b2) == DSD_APP_IMPORT_CHANGE_DONE);
    put(inside, "edited by hand\n");
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_CHANGED);
    assert(is_there(b1) && is_there(b2) && import_is(flat, "flat\n", RECORD_OWN));
    seen = seen_with(inside, b1);
    change = begun();
    assert(dsd_app_import_take_away(change, inside, &seen, b1) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_take_away(change, flat, &seen_flat, b2) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(entries_in(here("imports/bundles")) == 0 && import_is(flat, NULL, NULL));

    /* What was left of a removal: the bundle and the record, then the record alone. */
    make_folder(b2);
    for (int n = 0; n < 2; n++) {
        put(here("imports/flat.csv.rr"), RECORD_OWN);
        seen = seen_with(flat, b2);
        change = begun();
        assert(dsd_app_import_take_away(change, flat, &seen, b2) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && !is_there(b2) && import_is(flat, NULL, NULL));
    }
    return 0;
}

/* Nothing is written or copied while the decoder could wait for the mutex, and what is moved is moved with it and with
   the lock between the programs. */
static dsd_app_import_fate
watch_locks(dsd_app_import_step step, const char* from, const char* to) {
    (void)from;
    (void)to;
    const int moves = step == DSD_APP_IMPORT_STEP_MOVE || step == DSD_APP_IMPORT_STEP_BACK;
    dsd_file_lock* lock = NULL;
    /* Not even a reader comes in while something moves. */
    const dsd_file_lock_status status = dsd_file_lock_take(in_dir("library.lock"), 1, 0U, &lock);
    dsd_file_lock_release(lock);
    assert(mutex_held() == moves);
    assert(step == DSD_APP_IMPORT_STEP_SYNC || status == (moves ? DSD_FILE_LOCK_BUSY : DSD_FILE_LOCK_OK));
    return DSD_APP_IMPORT_STEP_GO;
}

static int
case_locks(void) {
    const char* path = here("imports/a.csv");
    const dsd_app_import_seen none = nothing_seen();
    share();
    put_import(path, "old\n", RECORD_OLD);
    const dsd_app_import_seen seen = seen_at(path);
    for (int copies = 0; copies < 2; copies++) {
        dsd_app_import_change_copies_for_test(copies);
        dsd_app_import_change_steps_for_test(watch_locks);
        dsd_app_import_change* change = begun();
        const dsd_app_import_seen now = copies ? seen_at(path) : seen;
        assert(put_in(change, path, &now, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        if (!copies) {
            assert(put_in(change, here("imports/b.csv"), &none, "b\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        }
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE);
        dsd_app_import_change_steps_for_test(NULL);
    }
    clear_import(path);
    clear_import(here("imports/b.csv"));
    return 0;
}

/* Another program uses a file, or holds the lock. The change waits for its next try. */
static int
case_other_program(void) {
    const char* path = here("imports/a.csv");
    const char* other = here("imports/b.csv");
    put_import(path, "old\n", RECORD_OLD);
    dsd_test_process* user = start_waiting("use", "imports/a.csv");
    share();
    go_on();
    dsd_app_import_left left;
    const dsd_app_import_seen seen = seen_at(path);
    const dsd_app_import_seen none = nothing_seen();
    dsd_app_import_change* take = begun();
    assert(dsd_app_import_take_away(take, path, &seen, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_commit(take, &left) == DSD_APP_IMPORT_CHANGE_NOT_NOW && left.count == 0U);
    assert(strcmp(dsd_managed_refusal(), "in use by the desktop window") == 0);
    dsd_app_import_change_free(take);
    dsd_app_import_change* change = begun();
    assert(put_in(change, other, &none, "b\n", RECORD_OWN, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_commit(change, &left) == DSD_APP_IMPORT_CHANGE_NOT_NOW);
    assert(import_is(path, "old\n", RECORD_OLD) && import_is(other, NULL, NULL) && changes_left() == 1);
    let_go(user);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(import_is(path, "new\n", RECORD_NEW) && import_is(other, "b\n", RECORD_OWN));
    clear_import(path);
    clear_import(other);
    return 0;
}

static int
case_lock_held(void) {
    const char* path = here("imports/a.csv");
    const dsd_app_import_seen none = nothing_seen();
    dsd_test_process* holder = start_waiting("hold-lock", "");
    share();
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &none, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    go_on();
    assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW);
    assert(strcmp(dsd_managed_refusal(), "locked by another program; try again") == 0);
    assert(import_is(path, NULL, NULL));
    /* On the thread that decodes it is one try. */
    dsd_managed_session_begin();
    dsd_managed_session_running(1);
    const int waits = lock_waits();
    assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW && lock_waits() == waits);
    dsd_managed_session_running(0);
    dsd_managed_session_end(); /* which lets the slot go: the lock is held */
    assert(!dsd_managed_has_slot() && dsd_app_import_change_new() == NULL);
    assert(strcmp(dsd_managed_refusal(), "locked by another program; try again") == 0);
    let_go(holder);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && import_is(path, "new\n", RECORD_NEW));
    clear_import(path);
    return 0;
}

/* This program's own session: what it uses can be replaced, not taken away; one who holds the lock changes neither. */
static int
case_own_session(void) {
    const char* path = here("imports/a.csv");
    share();
    put_import(path, "old\n", RECORD_OLD);
    dsd_managed_session_begin();
    assert(use_file("imports/a.csv") == 1 && dsd_managed_session_narrow() == 0);
    dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(dsd_app_import_take_away(change, path, &seen, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW);
    assert(strcmp(dsd_managed_refusal(), "in use by the terminal program") == 0);
    dsd_app_import_change_free(change);
    dsd_file_lock* lock = NULL;
    for (int takes = 0; takes < 2; takes++) {
        change = begun();
        assert((takes ? dsd_app_import_take_away(change, path, &seen, NULL)
                      : put_in(change, path, &seen, "new\n", RECORD_NEW, NULL))
               == DSD_APP_IMPORT_CHANGE_DONE);
        assert(dsd_managed_lock(0, dsd_time_monotonic_ns() + 1000000000U, &lock) == DSD_MANAGED_OK);
        assert(dsd_app_import_commit_locked(change, NULL) == DSD_APP_IMPORT_CHANGE_NOT_NOW);
        dsd_file_lock_release(lock);
        dsd_app_import_change_free(change);
    }
    assert(import_is(path, "old\n", RECORD_OLD));
    change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && import_is(path, "new\n", RECORD_NEW));
    dsd_managed_session_end();
    seen = seen_at(path);
    change = begun();
    assert(dsd_app_import_take_away(change, path, &seen, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_managed_lock(0, dsd_time_monotonic_ns() + 1000000000U, &lock) == DSD_MANAGED_OK);
    assert(dsd_app_import_commit_locked(change, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    dsd_file_lock_release(lock);
    dsd_app_import_change_free(change);
    assert(import_is(path, NULL, NULL) && changes_left() == 0);
    return 0;
}

/* What a program that was stopped has left, and what is none of that. */
static void
plant_leftovers(void) {
    make_folder(here("imports/.staging"));
    make_folder(here("imports/.staging/07-Ab3dE9"));
    make_folder(here("imports/.staging/07-Ab3dE9/3.d"));
    make_folder(here("imports/.staging/07-Ab3dE9/3.d/r1"));
    put(here("imports/.staging/07-Ab3dE9/3.d/r1/keys.csv"), "keys\n");
    put(here("imports/.staging/07-Ab3dE9/1.old"), "old\n");
    make_folder(here("imports/.staging/11-zzzzzz"));
    put(here("imports/.staging/11-zzzzzz/2.old"), "the only copy\n");
    put(here("imports/.staging/11-zzzzzz/" DSD_MANAGED_STAGING_KEEP), "");
    make_folder(here("imports/.staging/mine"));
    make_folder(here("imports/.staging/7-Ab3dE9"));
    put(here("imports/.staging/08-Ab3dE9"), "a file\n");
    make_folder(here("imports/.staging/00-Ab3dE9"));
    make_folder(here("imports/.staging/65-Ab3dE9"));
    make_folder(here("imports/03-AbCdEf"));
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/new-west"));
    put(here("imports/keep"), "x");
    put(here("imports/12.old"), "x");
    put(here("imports/a.csv.old.tmp.ABC123"), "x");
    put(here("imports/a.csv.tmp.ABC123"), "x");
    put(here("imports/a.csv.bak.1"), "x");
}

/* Whether what is no leftover is there, and, @p leftover, what is. */
static int
planted(int leftover) {
    static const char* const k_others[] = {
        "imports/.staging/11-zzzzzz/2.old",
        "imports/.staging/mine",
        "imports/.staging/7-Ab3dE9",
        "imports/.staging/08-Ab3dE9",
        "imports/bundles/new-west",
        "imports/a.csv.old.tmp.ABC123",
        "imports/a.csv.tmp.ABC123",
        "imports/a.csv.bak.1",
        "imports/.staging/00-Ab3dE9",
        "imports/.staging/65-Ab3dE9",
        "imports/03-AbCdEf",
        "imports/keep",
        "imports/12.old",
    };
    for (size_t i = 0; i < sizeof k_others / sizeof k_others[0]; i++) {
        if (!is_there(here(k_others[i]))) {
            return 0;
        }
    }
    return is_there(here("imports/.staging/07-Ab3dE9")) == leftover
           && is_there(here("imports/.staging/07-Ab3dE9/3.d/r1/keys.csv")) == leftover;
}

static int
case_clean_alone(void) {
    make_folder(beside("elsewhere"));
    put(beside("elsewhere/file"), "x");
    plant_leftovers();
    const int linked = dsd_test_make_link(beside("elsewhere"), here("imports/.staging/09-Ab3dE9"), 1);
    share();
    assert(planted(0) && file_is(beside("elsewhere/file"), "x"));
    assert(!linked || is_there(here("imports/.staging/09-Ab3dE9")));
    managed_folder_empty(here("imports/.staging/09-Ab3dE9"));
    return 0;
}

static int
case_clean_beside(void) {
    dsd_test_process* other = start_waiting("run", "");
    go_on();
    plant_leftovers();
    share();
    assert(planted(1));
    let_go(other);
    return 0;
}

/* Without a slot the next program to start does not know of this one, nor this one whether it is alone for long. */
static int
case_clean_without_slot(void) {
    plant_leftovers();
    put(here("library.sessions"), "no folder");
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED && !dsd_managed_has_slot());
    assert(planted(1));
    assert(dsd_app_import_change_new() == NULL && strncmp(dsd_managed_refusal(), "not protected: ", 15U) == 0);
    /* Once it has one it works, and what is left waits for the next start. */
    assert(dsd_remove_file(here("library.sessions")) == 0);
    dsd_app_import_change* change = dsd_app_import_change_new();
    assert(change != NULL && dsd_managed_has_slot() && planted(1));
    dsd_app_import_change_free(change);
    assert(planted(1));
    return 0;
}

/* The path of @p name in the folder of the one change that is not planted here, in @p out. Whether there is one. */
static int
find_staged(const char* name, void* out) {
    if (strncmp(name, "01-", 3U) == 0) {
        DSD_SNPRINTF((char*)out, DSD_TEST_PATH_MAX, "%s", name);
    }
    return 0;
}

static int
staged_name(char* out, size_t size, const char* name) {
    char change[DSD_TEST_PATH_MAX] = "";
    assert(dsd_dir_list_all(here("imports/.staging"), find_staged, change) == 0);
    DSD_SNPRINTF(out, size, "%s/%s/%s", here("imports/.staging"), change, name);
    return change[0] != '\0';
}

/* The folder of the imports is a link: another config folder can have one to the same, with slots of its own. */
static int
case_clean_linked_imports(void) {
    make_folder(beside("elsewhere"));
    make_folder(beside("elsewhere/.staging"));
    make_folder(beside("elsewhere/.staging/07-Ab3dE9"));
    assert(dsd_rmdir(here("imports/sub")) == 0 && dsd_rmdir(here("imports")) == 0);
    const int linked = dsd_test_make_link(beside("elsewhere"), here("imports"), 1);
    if (linked) {
        share();
        /* What it makes there itself is kept from that other one, which can have no link and take it for its own. */
        dsd_app_import_change* change = dsd_app_import_change_new();
        char kept[DSD_TEST_PATH_MAX];
        assert(change != NULL && staged_name(kept, sizeof kept, DSD_MANAGED_STAGING_KEEP) && is_there(kept));
        dsd_app_import_change_free(change);
        assert(!is_there(kept));
    }
    const int stays = is_there(beside("elsewhere/.staging/07-Ab3dE9"));
    managed_folder_empty(here("imports"));
    assert(dsd_remove_tree(beside("elsewhere")) == 0);
    assert(stays);
    return linked ? 0 : dsd_test_not_checked("a link for a folder: there can be none here");
}

static int
case_clean_link(void) {
    make_folder(beside("elsewhere"));
    make_folder(beside("elsewhere/07-Ab3dE9"));
    if (!dsd_test_make_link(beside("elsewhere"), here("imports/.staging"), 1)) {
        return dsd_test_not_checked("a link for a folder: there can be none here");
    }
    share();
    assert(is_there(beside("elsewhere/07-Ab3dE9")));
    assert(dsd_app_import_change_new() == NULL);
    managed_folder_empty(here("imports/.staging"));
    assert(dsd_rmdir(beside("elsewhere/07-Ab3dE9")) == 0);
    return 0;
}

/* The kept copy goes just before the lock is asked for, as another program's clean-up would have it. */
static dsd_app_import_fate
lose_kept(dsd_app_import_step step, const char* from, const char* to) {
    static char kept[DSD_TEST_PATH_MAX];
    (void)from;
    if (step == DSD_APP_IMPORT_STEP_KEEP) {
        DSD_SNPRINTF(kept, sizeof kept, "%s", to);
    } else if (step == DSD_APP_IMPORT_STEP_LOCK) {
        assert(dsd_remove_file(kept) == 0);
    }
    return DSD_APP_IMPORT_STEP_GO;
}

/* The slot is lost while a change is prepared. Another program that starts then takes its files for leftovers: nothing
   is changed. If none did, it goes on. */
static int
case_slot_lost(void) {
    const char* path = here("imports/a.csv");
    put_import(path, "old\n", RECORD_OLD);
    dsd_test_process* other = start_waiting("run", "");
    share();
    const dsd_app_import_seen seen = seen_at(path);
    dsd_app_import_change* change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    lose_slot();
    go_on();
    assert(changes_left() == 0);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(path, "old\n", RECORD_OLD));
    let_go(other);
    change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    dsd_app_import_change_steps_for_test(lose_kept);
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_FAILED && import_is(path, "old\n", RECORD_OLD));
    dsd_app_import_change_steps_for_test(NULL);
    change = begun();
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    lose_slot();
    assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE && dsd_managed_has_slot()
           && import_is(path, "new\n", RECORD_NEW));
    clear_import(path);
    return 0;
}

/* A reader has a file open. Windows refuses to replace it then, and everything is put back. */
static int
case_open_file(void) {
    const char* path = here("imports/a.csv");
    const char* first = here("imports/0.csv");
    const dsd_app_import_seen none = nothing_seen();
    share();
    put_import(path, "old\n", RECORD_OLD);
    const dsd_app_import_seen seen = seen_at(path);
    FILE* reader = dsd_fopen_existing_regular_file(path, "rb");
    assert(reader != NULL);
    dsd_app_import_change* change = begun();
    assert(put_in(change, first, &none, "0\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(put_in(change, path, &seen, "new\n", RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    const dsd_app_import_outcome outcome = finish(change);
    assert(fclose(reader) == 0);
#ifdef _WIN32
    assert(outcome == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(import_is(path, "old\n", RECORD_OLD) && import_is(first, NULL, NULL));
#else
    assert(outcome == DSD_APP_IMPORT_CHANGE_DONE);
    assert(import_is(path, "new\n", RECORD_NEW) && import_is(first, "0\n", RECORD_NEW));
#endif
    clear_import(path);
    clear_import(first);
    return 0;
}

/* How long new and replaced imports take: said, not judged. 200 of each with DSD_NEO_TEST_TIMES set, which a slow disk
   can take minutes for. */
static int
case_times(void) {
    enum { most = 200 };

    static dsd_app_import_seen seen[most];
    const int imports = getenv("DSD_NEO_TEST_TIMES") != NULL ? most : 20;
    static const char* const k_ways[] = {"new", "replaced", "replaced by copies"};
    static const char* const k_texts[] = {"first\n", "second\n", "third\n"};
    char name[64];
    g_syncs = 1;
    share();
    for (int way = 0; way < 3; way++) {
        dsd_app_import_change_copies_for_test(way == 2);
        dsd_app_import_change* change = begun();
        const uint64_t start = dsd_time_monotonic_ns();
        for (int i = 0; i < imports; i++) {
            DSD_SNPRINTF(name, sizeof name, "imports/time-%d.csv", i);
            seen[i] = seen_at(here(name));
            assert(put_in(change, here(name), &seen[i], k_texts[way], RECORD_NEW, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
        }
        const uint64_t staged = dsd_time_monotonic_ns();
        mutex_reset();
        assert(finish(change) == DSD_APP_IMPORT_CHANGE_DONE);
        const uint64_t done = dsd_time_monotonic_ns();
        assert(mutex_holds() == imports); /* once for each, so that nobody waits for all of them */
        DSD_FPRINTF(stderr,
                    "%d %s: written in %.1f ms, committed in %.1f ms, the mutex %.3f ms at most and %.1f ms in all\n",
                    imports, k_ways[way], (double)(staged - start) / 1e6, (double)(done - staged) / 1e6,
                    (double)mutex_longest_ns() / 1e6, (double)mutex_all_ns() / 1e6);
    }
    for (int i = 0; i < imports; i++) {
        DSD_SNPRINTF(name, sizeof name, "imports/time-%d.csv", i);
        assert(import_is(here(name), "third\n", RECORD_NEW));
        clear_import(here(name));
    }
    return 0;
}

/* ---- main ---- */

typedef struct {
    const char* name;
    int (*run)(void);
} named_case;

static const named_case k_cases[] = {
    {"unshared", case_unshared},
    {"no_locks", case_no_locks},
    {"broken_locks", case_broken_locks},
    {"all_kinds", case_all_kinds},
    {"installed", case_installed},
    {"names", case_names},
    {"changed", case_changed},
    {"taken", case_taken},
    {"bundles", case_bundles},
    {"locks", case_locks},
    {"other_program", case_other_program},
    {"lock_held", case_lock_held},
    {"own_session", case_own_session},
    {"clean_alone", case_clean_alone},
    {"clean_beside", case_clean_beside},
    {"clean_without_slot", case_clean_without_slot},
    {"clean_link", case_clean_link},
    {"clean_linked_imports", case_clean_linked_imports},
    {"slot_lost", case_slot_lost},
    {"open_file", case_open_file},
    {"times", case_times},
    {"stops_one", case_stops_one},
    {"stops_two", case_stops_two},
    {"stops_many", case_stops_many},
    {"stops_bundle", case_stops_bundle},
    {"killed", case_killed},
    {"failures", case_failures},
    {"failures_many", case_failures_many},
    {"untold", case_untold},
    {"outcomes", case_outcomes},
    {"undo_failures", case_undo_failures},
    {"bundle_places", case_bundle_places},
    {"overlaps", case_overlaps},
    {"bundle_seen", case_bundle_seen},
    {"whole_touched", case_whole_touched},
    {"whole_staged", case_whole_staged},
    {"looked_at_whole", case_looked_at_whole},
    {"newcomer", case_newcomer},
    {"literal_record", case_literal_record},
    {"moved_away", case_moved_away},
    {"records_in_use", case_records_in_use},
    {"records_in_use_elsewhere", case_records_in_use_elsewhere},
    {"changed_first", case_changed_first},
    {"staging_lost", case_staging_lost},
    {"untold_bundles", case_untold_bundles},
    {"most_imports", case_most_imports},
    {"bundle_synced", case_bundle_synced},
    {"links_on_the_way", case_links_on_the_way},
    {"bundle_look_fails", case_bundle_look_fails},
    {"old_vanished", case_old_vanished},
    {"revision_undone", case_revision_undone},
    {"record_replaced", case_record_replaced},
    {"record_out_untold", case_record_out_untold},
    {"newcomer_untold", case_newcomer_untold},
    {"kept_stays", case_kept_stays},
};

/* main(), and what a second process comes to. */
static int
run(int argc, char** argv) {
    if (argc == 5 && strcmp(argv[1], SECOND) == 0) {
        managed_folder_in(argv[3]);
        return second_part(argv[2], argv[4]);
    }
    for (size_t i = 0; argc == 2 && i < sizeof k_cases / sizeof k_cases[0]; i++) {
        if (strcmp(argv[1], k_cases[i].name) == 0) {
            managed_folder_make("dsd_neo_import_change");
            const int rc = dsd_test_fs_has_locks(g_marks) ? k_cases[i].run()
                                                          : dsd_test_not_checked("locks: this file system has none");
            static const char* const k_marks[] = {"go", "done", "let-go"};
            for (size_t n = 0; n < sizeof k_marks / sizeof k_marks[0]; n++) {
                dsd_test_mark_clear(g_marks, k_marks[n]);
            }
            assert(!is_there(here("imports/.staging")) || dsd_remove_tree(here("imports/.staging")) == 0);
            assert(!is_there(here("imports/bundles")) || dsd_remove_tree(here("imports/bundles")) == 0);
            (void)dsd_rmdir(here("imports/03-AbCdEf"));
            managed_folder_wipe();
            assert(!is_there(g_marks)); /* nothing of it is left */
            return rc;
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}

int
main(int argc, char** argv) {
    return run(argc, argv);
}
