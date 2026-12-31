// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * APP_CONTROL_IMPORT_LIST_*: all imports with their records, beside another program
 * (dsd-neo/app_control/import_list.h), and free names for new ones (import_naming.h, in
 * test_app_control_import_list_names.c). One case for each run, named by the first argument, since a program shares its
 * files until it ends.
 *
 * import_list.c, import_naming.c and managed_share.c are built for this test (tests/CMakeLists.txt): import_list.c with
 * the looks at files and folders asked for through here, managed_share.c with the lock between the programs.
 */

#include <assert.h>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/import_record.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "file_system_probe.h"
#include "import_list_checks.h"
#include "managed_folder.h"
#include "managed_lock_seam.h"
#include "second_process.h"
#include "test_support.h"

#undef dsd_file_lock_take
dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);
#undef dsd_dir_list_all
#undef dsd_path_file_mark
#undef dsd_fopen_existing_regular_file
int dsd_dir_list_all(const char* dir, dsd_dir_list_cb cb, void* user);
int dsd_path_file_mark(const char* path, dsd_file_mark_t* out);
FILE* dsd_fopen_existing_regular_file(const char* path, const char* mode);
/* What import_list.c and import_naming.c call for them. */
int test_dir_list_all(const char* dir, dsd_dir_list_cb cb, void* user);
int test_path_file_mark(const char* path, dsd_file_mark_t* out);
FILE* test_fopen_existing_regular_file(const char* path, const char* mode);

#define SECOND "--second"

/* ---- seams ---- */

static int g_broken_locks;  /* 1: none here; 2: they fail otherwise */
static char g_unlisted[64]; /* the folder that cannot be listed, by the end of its path; "" for none */
static int g_list_error;
static int g_listed_before;    /* how many names are given before that */
static int g_goes_away;        /* `imports` is somewhere else then */
static char g_untold[64];      /* the file that cannot be looked at */
static char g_unread[64];      /* the file that cannot be opened */
static int g_unread_after;     /* once it could be so many times */
static int g_unread_times;     /* so many times; 0: always */
static char g_other_at[64];    /* the file in whose place "other" is, for one look */
static const char* g_newcomer; /* the import that is put in right after its record was looked for; NULL: none */
static int g_unplaced;         /* nobody can tell where a path leads */

static int
ends_in(const char* path, const char* end) {
    const size_t len = strlen(path);
    const size_t n = strlen(end);
    return n > 0U && len >= n && strcmp(path + len - n, end) == 0;
}

dsd_file_lock_status
test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    if (g_broken_locks != 0) {
        *out = NULL;
        errno = g_broken_locks == 1 ? ENOTSUP : EIO;
        return g_broken_locks == 1 ? DSD_FILE_LOCK_UNSUPPORTED : DSD_FILE_LOCK_FAILED;
    }
    return dsd_file_lock_take(path, shared, deadline_ns, out);
}

static dsd_dir_list_cb g_names_to;
static int g_names_left;

static int
some_names(const char* name, void* user) {
    return g_names_left-- <= 0 || g_names_to(name, user) != 0;
}

int
test_dir_list_all(const char* dir, dsd_dir_list_cb cb, void* user) {
    if (!ends_in(dir, g_unlisted)) {
        return dsd_dir_list_all(dir, cb, user);
    }
    g_names_to = cb;
    g_names_left = g_listed_before;
    assert(g_listed_before == 0 || dsd_dir_list_all(dir, some_names, user) == 0);
    if (g_goes_away) {
        assert(dsd_move_to_free(here("imports"), beside("away"), DSD_PATH_TYPE_DIR) == 0);
    }
    errno = g_list_error;
    return g_list_error != 0 ? -1 : 0;
}

int
test_path_file_mark(const char* path, dsd_file_mark_t* out) {
    if (ends_in(path, g_untold)) {
        DSD_MEMSET(out, 0, sizeof *out);
        errno = EACCES;
        return -1;
    }
    return dsd_path_file_mark(path, out);
}

FILE*
test_fopen_existing_regular_file(const char* path, const char* mode) {
    if (ends_in(path, g_other_at)) {
        g_other_at[0] = '\0';
        return dsd_fopen_existing_regular_file(beside("other"), mode);
    }
    if (ends_in(path, g_unread) && g_unread_after > 0) {
        g_unread_after--;
    } else if (ends_in(path, g_unread)) {
        if (g_unread_times == 1) {
            g_unread[0] = '\0';
        }
        g_unread_times -= g_unread_times > 0 ? 1 : 0;
        errno = EACCES;
        return NULL;
    }
    FILE* fp = dsd_fopen_existing_regular_file(path, mode);
    if (fp == NULL && g_newcomer != NULL && strstr(path, ".rr") != NULL) {
        const char* name = g_newcomer;
        g_newcomer = NULL;
        put_import(name, "another\n", RECORD_SYSTEM);
        errno = ENOENT;
    }
    return fp;
}

dsd_managed_place
test_managed_import_name(const char* path, char* name, size_t size) {
    if (g_unplaced) {
        name[0] = '\0';
        return DSD_MANAGED_UNTOLD;
    }
    return dsd_managed_import_name(path, name, size);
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

void
put_file(const char* path, const char* text) {
    put(path, text);
}

int
file_is(const char* path, const char* text) {
    char got[DSD_IMPORT_RECORD_TEXT_MAX];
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

static const char*
record_at(const char* name) {
    char side[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(side, sizeof side, "%s.rr", name);
    return here(side);
}

void
put_import(const char* name, const char* text, const char* record) {
    if (text != NULL) {
        put(here(name), text);
    }
    if (record != NULL) {
        put(record_at(name), record);
    }
}

void
remove_import(const char* name) {
    (void)dsd_remove_file(here(name));
    (void)dsd_remove_file(record_at(name));
    assert(!is_there(here(name)) && !is_there(record_at(name)));
}

static int
count_name(const char* name, void* user) {
    (void)name;
    (*(int*)user)++;
    return 0;
}

/* No change has left anything in imports/.staging. */
static int
staging_is_empty(void) {
    int count = 0;
    assert(!is_there(here("imports/.staging")) || dsd_dir_list_all(here("imports/.staging"), count_name, &count) == 0);
    return count == 0;
}

void
share(void) {
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_SHARED && dsd_managed_has_slot());
}

/* Whether @p path, made by the code, is that of @p name in the config folder, whose own name it can spell another
   way. */
static int
is_path_of(const char* path, const char* name) {
    return ends_in(path, here(name) + strlen(g_dir));
}

/* ---- lists ---- */

dsd_app_import_list
listed(void) {
    dsd_app_import_list list;
    assert(dsd_app_import_list_read(&list) == DSD_APP_IMPORTS_READ);
    for (size_t i = 0; i < list.count; i++) {
        assert(list.entries[i].state == DSD_APP_IMPORT_VALID || list.entries[i].state == DSD_APP_IMPORT_UNREADABLE);
        assert(i == 0U || strcmp(list.entries[i - 1U].path, list.entries[i].path) < 0);
    }
    for (size_t i = list.count; i < list.count + list.gone; i++) {
        assert(list.entries[i].state == DSD_APP_IMPORT_FILE_GONE);
    }
    return list;
}

const dsd_app_import_entry*
entry_of(const dsd_app_import_list* list, const char* name) {
    for (size_t i = 0; i < list->count; i++) {
        int same = 0; /* a file system can give an accent back in another spelling */
        if (is_path_of(list->entries[i].path, name)
            || (dsd_path_same_file(list->entries[i].path, here(name), &same) == 0 && same)) {
            return &list->entries[i];
        }
    }
    return NULL;
}

/* Whether the list has @p shown imports, and @p gone whose file is gone. */
static int
list_counts(size_t shown, size_t gone) {
    dsd_app_import_list list = listed();
    const int as_said = list.count == shown && list.gone == gone;
    if (!as_said) {
        DSD_FPRINTF(stderr, "%zu shown and %zu gone, not %zu and %zu\n", list.count, list.gone, shown, gone);
    }
    dsd_app_import_list_free(&list);
    assert(list.entries == NULL && list.count == 0U && list.gone == 0U);
    return as_said;
}

static int
list_fails(dsd_app_imports_answer answer) {
    dsd_app_import_list list;
    dsd_app_import_names* names = NULL;
    DSD_MEMSET(&list, 0x55, sizeof list);
    return dsd_app_import_list_read(&list) == answer && list.entries == NULL && list.count == 0U && list.gone == 0U
           && dsd_app_import_names_read(&names) == answer && names == NULL;
}

dsd_app_import_state
state_of(const char* name) {
    dsd_app_import_entry entry;
    const dsd_app_import_state state = dsd_app_import_read(here(name), &entry);
    assert(state == entry.state && strcmp(entry.path, here(name)) == 0);
    return state;
}

dsd_import_record
record_from(const char* text) {
    dsd_import_record record;
    DSD_MEMSET(&record, 0, sizeof record);
    put(beside("record"), text);
    FILE* fp = dsd_fopen_existing_regular_file(beside("record"), "rb");
    assert(fp != NULL && dsd_import_record_read_stream(fp, &record) == 0 && fclose(fp) == 0);
    assert(dsd_remove_file(beside("record")) == 0);
    return record;
}

dsd_app_import_outcome
put_alone(const char* path, const dsd_app_import_entry* there, const char* text, const dsd_import_record* record,
          const char* revision) {
    const dsd_app_import_wanted wanted = {.text = text, .len = strlen(text), .record = record, .revision = revision};
    dsd_app_import_change* change = dsd_app_import_change_new();
    assert(change != NULL);
    dsd_app_import_outcome outcome = dsd_app_import_put_record(change, path, there, &wanted);
    if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
        outcome = dsd_app_import_commit(change, NULL);
    } else {
        assert(dsd_app_import_commit(change, NULL) == DSD_APP_IMPORT_CHANGE_FAILED); /* it is over */
    }
    dsd_app_import_change_free(change);
    return outcome;
}

/* ---- the programs ---- */

static int run(int argc, char** argv);

static dsd_test_process*
start_part(const char* part, const char* word) {
    const char* const args[] = {SECOND, part, g_marks, word, NULL};
    dsd_test_process* second = dsd_test_process_start(run, args);
    assert(second != NULL);
    return second;
}

static void
go_on(void) {
    assert(dsd_test_mark_set(g_marks, "go") == 0 && dsd_test_mark_await(g_marks, "done") == 0);
}

static void
let_go(dsd_test_process* second) {
    assert(dsd_test_mark_set(g_marks, "let-go") == 0 && dsd_test_process_wait(second) == 0);
}

static void
say_done(void) {
    assert(dsd_test_mark_set(g_marks, "done") == 0 && dsd_test_mark_await(g_marks, "let-go") == 0);
}

enum { ROUNDS = 40, STEP = 8 };

/* Replace the import @p name again and again: its record counts as many rows as its file has bytes. */
static void
replace_often(const char* name) {
    char text[ROUNDS + 2];
    for (int i = 1; i <= ROUNDS; i++) {
        dsd_app_import_entry entry;
        assert(dsd_app_import_read(here(name), &entry) == DSD_APP_IMPORT_VALID);
        DSD_MEMSET(text, 'x', sizeof text);
        text[i] = '\0';
        dsd_import_record record = entry.record;
        record.counted = 1;
        record.usable = i;
        dsd_app_import_outcome outcome = DSD_APP_IMPORT_CHANGE_NOT_NOW;
        for (int tries = 0; outcome == DSD_APP_IMPORT_CHANGE_NOT_NOW && tries < 50; tries++) {
            outcome = put_alone(here(name), &entry, text, &record, NULL);
        }
        assert(outcome == DSD_APP_IMPORT_CHANGE_DONE);
        if (i % STEP == 0) { /* the other one sees this very import before there is another */
            char seen[16];
            DSD_SNPRINTF(seen, sizeof seen, "seen-%d", i);
            assert(dsd_test_mark_await(g_marks, seen) == 0);
            dsd_test_mark_clear(g_marks, seen);
        }
    }
}

/* What the second program does once it is told to: hold the lock, or replace the import @p word. It is started before
   this one shares its files: a fork() would take its slot along. */
static int
second_part(const char* part, const char* word) {
    assert(dsd_test_mark_await(g_marks, "go") == 0);
    if (strcmp(part, "lock") == 0) {
        dsd_file_lock* lock = NULL;
        assert(dsd_file_lock_take(in_dir("library.lock"), 0, 0U, &lock) == DSD_FILE_LOCK_OK);
        say_done();
        dsd_file_lock_release(lock);
    } else {
        share();
        assert(dsd_test_mark_set(g_marks, "done") == 0);
        replace_often(word);
        assert(dsd_test_mark_set(g_marks, "let-go") == 0);
    }
    return 0;
}

/* ---- the cases: what an import is ---- */

static int
case_outcomes(void) {
    static const struct {
        const char* name;
        const char* text;
        const char* record;
        dsd_app_import_state state;
    } k_imports[] = {
        {"imports/valid.csv", "1\n", RECORD_SYSTEM, DSD_APP_IMPORT_VALID},
        {"imports/empty.csv", "", RECORD_OWN, DSD_APP_IMPORT_VALID},
        {"imports/own.csv", "1\n", NULL, DSD_APP_IMPORT_NO_RECORD},
        {"imports/nothing.csv", NULL, NULL, DSD_APP_IMPORT_NO_RECORD},
        {"imports/no kind.csv", "1\n", "sid = 7\n", DSD_APP_IMPORT_UNREADABLE},
        {"imports/newer.csv", "1\n", "kind = newer\n", DSD_APP_IMPORT_UNREADABLE},
        {"imports/cut.csv", "1\n", "", DSD_APP_IMPORT_UNREADABLE},
        {"imports/not ours", NULL, "a file of somebody's that ends in .rr\n", DSD_APP_IMPORT_UNREADABLE},
        {"imports/gone.csv", NULL, RECORD_SYSTEM, DSD_APP_IMPORT_FILE_GONE},
    };

    enum { all = sizeof k_imports / sizeof k_imports[0] };

    share();
    for (size_t i = 0; i < all; i++) {
        put_import(k_imports[i].name, k_imports[i].text, k_imports[i].record);
        assert(state_of(k_imports[i].name) == k_imports[i].state);
    }
    dsd_app_import_list list = listed();
    assert(list.count == 6U && list.gone == 1U && is_path_of(list.entries[6].path, "imports/gone.csv")
           && list.entries[6].record.rr.sid == 7);
    for (size_t i = 0; i < all; i++) {
        const dsd_app_import_entry* entry = entry_of(&list, k_imports[i].name);
        const int shown = k_imports[i].state == DSD_APP_IMPORT_VALID || k_imports[i].state == DSD_APP_IMPORT_UNREADABLE;
        assert((entry != NULL) == shown);
        if (shown) {
            dsd_app_import_seen seen;
            assert(dsd_app_import_look(entry->path, NULL, &seen) == 0 && entry->state == k_imports[i].state);
            assert(dsd_file_mark_same(&seen.record, &entry->seen.record));
            assert(k_imports[i].text == NULL ? entry->seen.file.object.kind == 0
                                             : dsd_file_mark_same(&seen.file, &entry->seen.file));
            assert(strcmp(dsd_app_import_shown_name(entry), k_imports[i].name + strlen("imports/")) == 0);
        }
    }
    dsd_app_import_list_free(&list);
    for (size_t i = 0; i < all; i++) { /* and nothing is changed */
        assert(is_there(record_at(k_imports[i].name)) == (k_imports[i].record != NULL));
        assert(k_imports[i].text == NULL || file_is(here(k_imports[i].name), k_imports[i].text));
        remove_import(k_imports[i].name);
    }
    put_import("imports/named.csv", "", RECORD_OWN "name = What I called it.txt\n");
    dsd_app_import_entry entry;
    assert(dsd_app_import_read(here("imports/named.csv"), &entry) == DSD_APP_IMPORT_VALID
           && strcmp(dsd_app_import_shown_name(&entry), "What I called it.txt") == 0);
    remove_import("imports/named.csv");
    return 0;
}

/* Only an answer that nothing is there is one. */
static int
case_untold(void) {
    share();
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/gone.csv", NULL, RECORD_SYSTEM);
    DSD_SNPRINTF(g_untold, sizeof g_untold, "gone.csv");
    assert(state_of("imports/gone.csv") == DSD_APP_IMPORT_UNREADABLE && list_counts(2U, 0U));
    g_untold[0] = '\0';
    remove_import("imports/gone.csv");
    DSD_SNPRINTF(g_unread, sizeof g_unread, "a.csv.rr");
    assert(state_of("imports/a.csv") == DSD_APP_IMPORT_UNREADABLE);
    dsd_app_import_list list = listed();
    const dsd_app_import_entry* entry = entry_of(&list, "imports/a.csv");
    assert(entry != NULL && entry->state == DSD_APP_IMPORT_UNREADABLE && entry->seen.record.object.kind != 0
           && entry->seen.file.object.kind != 0);
    dsd_app_import_list_free(&list);
    g_unread[0] = '\0';
    make_folder(here("imports/dir.csv.rr"));
    make_folder(here("imports/dir2.csv"));
    put_import("imports/dir.csv", "1\n", NULL);
    put_import("imports/dir2.csv", NULL, RECORD_SYSTEM);
    assert(state_of("imports/dir.csv") == DSD_APP_IMPORT_UNREADABLE);
    assert(state_of("imports/dir2.csv") == DSD_APP_IMPORT_UNREADABLE && list_counts(3U, 0U));
    assert(dsd_rmdir(here("imports/dir.csv.rr")) == 0 && dsd_rmdir(here("imports/dir2.csv")) == 0);
    remove_import("imports/dir.csv");
    remove_import("imports/dir2.csv");
    remove_import("imports/a.csv");
    return 0;
}

/* ---- the cases: where they are found ---- */

static int
case_empty(void) {
    share();
    assert(list_counts(0U, 0U));
    assert(dsd_rmdir(here("imports/sub")) == 0 && dsd_rmdir(here("imports")) == 0);
    assert(list_counts(0U, 0U));
    make_folder(here("imports"));
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    assert(list_counts(0U, 0U));
    return 0;
}

static int
case_cannot_list(void) {
    static const char* const k_folders[] = {"imports", "bundles", "b1"};
    static const int k_errors[] = {EACCES, EIO, ENOENT, EMFILE}; /* ENOENT although it is there */
    share();
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/b.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/gone.csv", NULL, RECORD_SYSTEM);
    put_import("imports/bundles/b1/c.csv", "1\n", RECORD_OWN "bundle = b1\n");
    for (size_t i = 0; i < sizeof k_folders / sizeof k_folders[0]; i++) {
        for (size_t e = 0; e < sizeof k_errors / sizeof k_errors[0]; e++) {
            for (g_listed_before = 0; g_listed_before < 3; g_listed_before++) {
                g_list_error = k_errors[e];
                DSD_SNPRINTF(g_unlisted, sizeof g_unlisted, "%s", k_folders[i]);
                assert(list_fails(DSD_APP_IMPORTS_FAILED));
                assert(is_there(record_at("imports/gone.csv"))); /* and nothing is cleared */
            }
        }
    }
    g_unlisted[0] = '\0';
    assert(list_counts(3U, 1U));
    /* It goes away while it is read: what was found by then is not all there is. A folder that is open can be read to
       its end all the same. */
    g_goes_away = 1;
    for (int i = 0; i < 4; i++) {
        dsd_app_import_list list;
        g_list_error = i < 2 ? ENOENT : 0;
        g_listed_before = 2 * (i % 2);
        DSD_SNPRINTF(g_unlisted, sizeof g_unlisted, "imports");
        assert(dsd_app_import_list_read(&list) == DSD_APP_IMPORTS_FAILED && list.entries == NULL && list.count == 0U);
        assert(dsd_move_to_free(beside("away"), here("imports"), DSD_PATH_TYPE_DIR) == 0);
    }
    g_goes_away = 0;
    g_unlisted[0] = '\0';
    assert(list_counts(3U, 1U));
    return 0;
}

/* Somebody's file on Windows that has no name in UTF-8 does not hide the others, nor doubles them. */
static int
case_strange_name(void) {
    share();
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/b.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/gone.csv", NULL, RECORD_SYSTEM);
    g_list_error = EILSEQ;
    DSD_SNPRINTF(g_unlisted, sizeof g_unlisted, "imports");
    for (g_listed_before = 0; g_listed_before < 5; g_listed_before++) {
        assert(list_counts(2U, 1U));
        dsd_app_import_names* names = NULL;
        char path[DSD_APP_IMPORT_PATH_MAX];
        assert(dsd_app_import_names_read(&names) == DSD_APP_IMPORTS_READ);
        assert(dsd_app_import_names_file(names, "a.csv", 0, path) == 0 && is_path_of(path, "imports/a (2).csv"));
        dsd_app_import_names_free(names);
    }
    make_folder(here("imports/bundles"));
    DSD_SNPRINTF(g_unlisted, sizeof g_unlisted, "bundles"); /* a bundle could be missed there */
    assert(list_fails(DSD_APP_IMPORTS_FAILED));
    return 0;
}

static int
case_found(void) {
    static const char* const k_found[] = {
        "imports/A.CSV",
        "imports/list.txt",
        "imports/no ending",
        "imports/x",
        "imports/Zo\xC3\xAB \xE5\x8C\x97\xE4\xBA\xAC.csv",
        "imports/$HOME ~ %TEMP%.csv",
        "imports/tmp.csv.tmp.Ab12Cd",
        "imports/bundles/b1/map.csv",
        "imports/bundles/b1/other.csv",
        "imports/bundles/0f3a-B_1.x/map.csv",
    };
    static const char* const k_not[] = {
        "imports/.hidden.csv",
        "imports/._A.CSV",
        "imports/a.rr",
        "imports/a.RR",
        "imports/sub/deep.csv",
        "imports/bundles/b1/.hidden.csv",
        "imports/bundles/flat.csv",
    };
    share();
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    make_folder(here("imports/bundles/0f3a-B_1.x"));
    for (size_t i = 0; i < sizeof k_found / sizeof k_found[0]; i++) {
        const int inside = strncmp(k_found[i], "imports/bundles/", 16U) == 0;
        put_import(k_found[i], "1\n",
                   !inside                      ? RECORD_SYSTEM
                   : strstr(k_found[i], "0f3a") ? RECORD_OWN "bundle = 0f3a-B_1.x\n"
                                                : RECORD_OWN "bundle = b1\n");
    }
    for (size_t i = 0; i < sizeof k_not / sizeof k_not[0]; i++) {
        put_import(k_not[i], "1\n", RECORD_SYSTEM);
    }
    put(here("imports/A.CSV.rr.bak.1"), RECORD_SYSTEM);
    put(here("imports/A.CSV.rr.tmp.Ab12Cd"), RECORD_SYSTEM);
    dsd_app_import_list list = listed();
    /* "a.rr" and "a.RR" are records themselves, of a file "a" that is not there. */
    for (size_t i = 0; i < sizeof k_found / sizeof k_found[0]; i++) {
        const dsd_app_import_entry* entry = entry_of(&list, k_found[i]);
        assert(entry != NULL && entry->state == DSD_APP_IMPORT_VALID);
        assert((entry->seen.bundle.kind != 0) == (entry->record.bundle[0] != '\0'));
    }
    for (size_t i = 0; i < sizeof k_not / sizeof k_not[0]; i++) {
        assert(entry_of(&list, k_not[i]) == NULL);
    }
    assert(list.count == sizeof k_found / sizeof k_found[0] + 1U && entry_of(&list, "imports/a") != NULL);
    dsd_app_import_list_free(&list);
    /* A record is one by its ending in any case of letters, where the file system finds it so; it is there once. */
    remove_import("imports/list.txt");
    put(here("imports/list.txt"), "1\n");
    put(here("imports/list.txt.RR"), RECORD_SYSTEM);
    const dsd_app_import_state state = state_of("imports/list.txt");
    assert(state == (is_there(here("imports/list.txt.rr")) ? DSD_APP_IMPORT_VALID : DSD_APP_IMPORT_NO_RECORD));
    assert(list_counts(sizeof k_found / sizeof k_found[0] + (state == DSD_APP_IMPORT_VALID ? 1U : 0U), 0U));
    put(here("imports/list.txt.rr"), RECORD_SYSTEM);
    assert(list_counts(sizeof k_found / sizeof k_found[0] + 1U, 0U));
    return 0;
}

static int
case_links(void) {
    share();
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    put(beside("elsewhere"), "1\n");
    put(here("imports/record.csv"), "1\n");
    put_import("imports/file.csv", NULL, RECORD_SYSTEM);
    if (!dsd_test_make_link(beside("elsewhere"), here("imports/file.csv"), 0)) {
        return dsd_test_not_checked("links: none can be made here");
    }
    assert(dsd_test_make_link(beside("nowhere.csv"), here("imports/record.csv.rr"), 0));
    assert(state_of("imports/file.csv") == DSD_APP_IMPORT_UNREADABLE);
    assert(state_of("imports/record.csv") == DSD_APP_IMPORT_UNREADABLE && list_counts(3U, 0U));
    assert(dsd_remove_file(beside("elsewhere")) == 0);
    assert(state_of("imports/file.csv") == DSD_APP_IMPORT_UNREADABLE && list_counts(3U, 0U)); /* not gone */
    /* Bundles behind a link are nobody's here; imports can be one. */
    make_folder(beside("there"));
    make_folder(beside("there/b1"));
    put(beside("there/b1/c.csv"), "1\n");
    put(beside("there/b1/c.csv.rr"), RECORD_OWN "bundle = b1\n");
    assert(dsd_test_make_link(beside("there"), here("imports/bundles"), 1) && list_counts(3U, 0U));
    assert(dsd_remove_file(here("imports/bundles")) == 0 || dsd_rmdir(here("imports/bundles")) == 0);
    make_folder(here("imports/bundles"));
    assert(dsd_test_make_link(beside("there/b1"), here("imports/bundles/b1"), 1) && list_counts(3U, 0U));
    put_import("imports/flat.csv", NULL, RECORD_OWN "bundle = b1\n"); /* no bundle is seen, but something is there */
    assert(list_counts(3U, 1U) && list_counts(3U, 1U));
    remove_import("imports/flat.csv");
    assert(dsd_remove_file(here("imports/bundles/b1")) == 0 || dsd_rmdir(here("imports/bundles/b1")) == 0);
    remove_import("imports/file.csv");
    remove_import("imports/record.csv");
    assert(dsd_remove_tree(beside("there")) == 0);
    return 0;
}

/* A name with a "$" in it is that name, and never the one it could be expanded to. */
static int
case_literal(void) {
    share();
    put_import("imports/Metro group.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/Metro$DSD_NEO_NOT_SET group.csv", "mine\n", NULL);
    assert(state_of("imports/Metro$DSD_NEO_NOT_SET group.csv") == DSD_APP_IMPORT_NO_RECORD && list_counts(1U, 0U));
    return 0;
}

static int
case_bundles(void) {
    share();
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    make_folder(here("imports/bundles/b2"));
    put_import("imports/flat.csv", "1\n", RECORD_OWN "bundle = b1\n");
    put_import("imports/lost.csv", "1\n", RECORD_OWN "bundle = b9\n"); /* its folder is not there */
    put_import("imports/bundles/b2/in.csv", "1\n", RECORD_OWN "bundle = b2\n");
    put_import("imports/bundles/b2/other.csv", "1\n", RECORD_OWN "bundle = b1\n");
    put_import("imports/bundles/b2/none.csv", "1\n", RECORD_OWN);
    dsd_app_import_list list = listed();
    dsd_app_import_seen seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    assert(list.count == 5U);
    const dsd_app_import_entry* flat = entry_of(&list, "imports/flat.csv");
    assert(flat != NULL && flat->state == DSD_APP_IMPORT_VALID
           && dsd_app_import_look(flat->path, here("imports/bundles/b1"), &seen) == 0
           && dsd_file_object_same(&seen.bundle, &flat->seen.bundle) == 1);
    const dsd_app_import_entry* lost = entry_of(&list, "imports/lost.csv");
    assert(lost != NULL && lost->state == DSD_APP_IMPORT_VALID && lost->seen.bundle.kind == 0);
    const dsd_app_import_entry* in = entry_of(&list, "imports/bundles/b2/in.csv");
    assert(in != NULL && in->state == DSD_APP_IMPORT_VALID && in->seen.bundle.kind != 0);
    /* Taken away it would take a bundle along that is another's. */
    assert(entry_of(&list, "imports/bundles/b2/other.csv")->state == DSD_APP_IMPORT_UNREADABLE);
    assert(entry_of(&list, "imports/bundles/b2/none.csv")->state == DSD_APP_IMPORT_UNREADABLE);
    assert(state_of("imports/bundles/b2/other.csv") == DSD_APP_IMPORT_UNREADABLE);
    assert(state_of("imports/bundles/b2/in.csv") == DSD_APP_IMPORT_VALID);
    dsd_app_import_list_free(&list);
    return 0;
}

/* ---- the cases: records without their file ---- */

/* It stays, after the others, and a new import goes over it. */
static int
case_gone(void) {
    const dsd_import_record record = record_from(RECORD_OWN);
    share();
    put_import("imports/gone.csv", NULL, RECORD_SYSTEM);
    put_import("imports/gone2.csv", NULL, RECORD_OWN "bundle = b9\n");
    put_import("imports/z.csv", "1\n", RECORD_SYSTEM);
    for (int i = 0; i < 2; i++) {
        dsd_app_import_list list = listed();
        assert(list.count == 1U && list.gone == 2U && is_path_of(list.entries[0].path, "imports/z.csv"));
        assert(is_path_of(list.entries[1].path, "imports/gone.csv") && list.entries[1].record.rr.sid == 7);
        assert(is_path_of(list.entries[2].path, "imports/gone2.csv") && !is_there(here("imports/.staging")));
        if (i == 1) {
            assert(put_alone(list.entries[1].path, &list.entries[1], "1\n", &record, NULL)
                   == DSD_APP_IMPORT_CHANGE_DONE);
        }
        dsd_app_import_list_free(&list);
    }
    dsd_app_import_entry entry;
    assert(dsd_app_import_read(here("imports/gone.csv"), &entry) == DSD_APP_IMPORT_VALID && entry.record.rr.sid == 0);
    assert(list_counts(2U, 1U));
    return 0;
}

/* A folder that knows "a.rr" and "a.RR" apart gives one file twice. One look at it fails: it is shown, and stays. */
static int
case_doubles(void) {
    share();
    put(here("imports/a.csv.RR"), RECORD_SYSTEM);
    if (is_there(here("imports/a.csv.rr"))) {
        return dsd_test_not_checked("doubles: this file system takes capital and small letters for one");
    }
    put_import("imports/a.csv", NULL, RECORD_SYSTEM);
    put_import("imports/z.csv", "1\n", RECORD_SYSTEM);
    static const int k_looks[][2] = {{0, 1}, {1, 1}, {0, 2}}; /* so many work, then so many fail */
    for (size_t i = 0; i < sizeof k_looks / sizeof k_looks[0]; i++) {
        DSD_SNPRINTF(g_unread, sizeof g_unread, "a.csv.rr");
        g_unread_after = k_looks[i][0];
        g_unread_times = k_looks[i][1];
        dsd_app_import_list list = listed();
        assert(list.count == 2U && list.gone == 0U && list.entries[0].state == DSD_APP_IMPORT_UNREADABLE);
        assert(is_path_of(list.entries[0].path, "imports/a.csv") && is_there(record_at("imports/a.csv")));
        dsd_app_import_list_free(&list);
    }
    assert(list_counts(1U, 1U));
    return 0;
}

/* ---- the cases: pairs ---- */

/* Which file goes with which. Each is alone unless another line says that it is the other half of it. */
static int
case_pairs(void) {
    static const struct {
        const char* name;
        const char* record;
        const char* other; /* NULL: alone */
    } k_files[] = {
        {"Metro - East chan.csv", "kind = chan\nsid = 7\n", "Metro - East group.csv"},
        {"Metro - East group.csv", "kind = group\nsid = 7\n", "Metro - East chan.csv"},
        /* one system, another site: the names between two halves are no hindrance */
        {"Metro - East group (2).csv", "kind = group\nsid = 7\n", NULL},
        {"Metro - West chan.csv", "kind = chan\nsid = 7\n", NULL},
        /* one name, but not one system */
        {"Odd chan.csv", "kind = chan\nsid = 9\n", NULL},
        {"Odd group.csv", "kind = group\nsid = 8\n", NULL},
        /* a record that says another half than the name */
        {"Two chan.csv", "kind = group\nsid = 7\n", NULL},
        {"Two group.csv", "kind = group\nsid = 7\n", NULL},
        /* the user's own, and what cannot be read */
        {"Own chan.csv", "kind = chan\nsid = 0\n", NULL},
        {"Own group.csv", "kind = group\nsid = 0\n", NULL},
        {"Bad chan.csv", "kind = chan\nsid = 7\n", NULL},
        {"Bad group.csv", "kind = hologram\nsid = 7\n", NULL},
        /* nothing before the ending */
        {" chan.csv", "kind = chan\nsid = 7\n", NULL},
        {" group.csv", "kind = group\nsid = 7\n", NULL},
        {"\xC3\x96st chan.csv", "kind = chan\nsid = 7\n", "\xC3\x96st group.csv"},
        {"\xC3\x96st group.csv", "kind = group\nsid = 7\n", "\xC3\x96st chan.csv"},
    };

    enum { FILES = sizeof k_files / sizeof k_files[0] };

    share();
    for (size_t i = 0; i < FILES; i++) {
        char name[128];
        DSD_SNPRINTF(name, sizeof name, "imports/%s", k_files[i].name);
        put_import(name, "1\n", k_files[i].record);
    }
    dsd_app_import_list list = listed();
    size_t other[FILES];
    assert(list.count == FILES);
    dsd_app_import_pairs(list.entries, list.count, other);
    for (size_t i = 0; i < FILES; i++) {
        char name[128];
        DSD_SNPRINTF(name, sizeof name, "imports/%s", k_files[i].name);
        const dsd_app_import_entry* entry = entry_of(&list, name);
        assert(entry != NULL);
        const size_t at = other[entry - list.entries];
        DSD_SNPRINTF(name, sizeof name, "imports/%s", k_files[i].other != NULL ? k_files[i].other : k_files[i].name);
        assert(at < list.count && &list.entries[at] == entry_of(&list, name));
    }
    dsd_app_import_list_free(&list);
    return 0;
}

/* A stem as long as there is room for makes a pair, and a longer one is no half: a part of it could be another's. */
static int
case_pairs_long(void) {
    dsd_app_import_entry entries[2];
    size_t other[2] = {9, 9};
    char stem[DSD_APP_IMPORT_STEM_MAX + 1];
    DSD_MEMSET(entries, 0, sizeof entries);
    for (size_t len = DSD_APP_IMPORT_STEM_MAX - 1; len <= DSD_APP_IMPORT_STEM_MAX; len++) {
        DSD_MEMSET(stem, 'x', len);
        stem[len] = '\0';
        for (size_t i = 0; i < 2U; i++) {
            const char* kind = i == 0U ? "chan" : "group";
            entries[i].state = DSD_APP_IMPORT_VALID;
            entries[i].record.rr.sid = 7;
            DSD_SNPRINTF(entries[i].record.rr.kind, sizeof entries[i].record.rr.kind, "%s", kind);
            DSD_SNPRINTF(entries[i].path, sizeof entries[i].path, "%s %s.csv", stem, kind);
        }
        dsd_app_import_pairs(entries, 2U, other);
        const int pair = len < DSD_APP_IMPORT_STEM_MAX;
        assert(other[0] == (pair ? 1U : 0U) && other[1] == (pair ? 0U : 1U));
        /* One that cannot be used is no half, though its record was read. */
        for (size_t i = 0; pair && i < 2U; i++) {
            entries[i].state = DSD_APP_IMPORT_UNREADABLE;
            dsd_app_import_pairs(entries, 2U, other);
            assert(other[0] == 0U && other[1] == 1U);
            entries[i].state = DSD_APP_IMPORT_VALID;
        }
    }
    /* Two folders hold no pair. */
    static const char* const k_apart[][2] = {
        {"a/M chan.csv", "b/M group.csv"}, {"a/M chan.csv", "a/b/M group.csv"}, {"M chan.csv", "a/M group.csv"}};
    for (size_t k = 0; k < sizeof k_apart / sizeof k_apart[0]; k++) {
        for (size_t i = 0; i < 2U; i++) {
            DSD_SNPRINTF(entries[i].path, sizeof entries[i].path, "%s", k_apart[k][i]);
        }
        dsd_app_import_pairs(entries, 2U, other);
        assert(other[0] == 0U && other[1] == 1U);
    }
    dsd_app_import_pairs(NULL, 0U, other);
    return 0;
}

/* ---- the cases: what comes between two looks ---- */

/* An import that comes right after its record was looked for is not taken for what was seen. */
static int
case_newcomer(void) {
    const dsd_import_record record = record_from(RECORD_OWN);
    dsd_app_import_entry entry;
    share();
    g_newcomer = "imports/a.csv";
    assert(dsd_app_import_read(here("imports/a.csv"), &entry) == DSD_APP_IMPORT_NO_RECORD);
    assert(g_newcomer == NULL && entry.seen.record.object.kind == 0);
    assert(put_alone(here("imports/a.csv"), &entry, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
    assert(file_is(here("imports/a.csv"), "another\n") && file_is(record_at("imports/a.csv"), RECORD_SYSTEM));
    return 0;
}

static dsd_app_import_outcome take_away_seen(const dsd_app_import_entry* entry);
static dsd_app_import_outcome take_away(const char* name);

/* A record that could not be opened is read again before its import goes: it can name a bundle. */
static int
case_read_again(void) {
    dsd_app_import_entry entry;
    share();
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    put_import("imports/flat.csv", "1\n", RECORD_OWN "bundle = b1\n");
    DSD_SNPRINTF(g_unread, sizeof g_unread, "flat.csv.rr");
    assert(dsd_app_import_read(here("imports/flat.csv"), &entry) == DSD_APP_IMPORT_UNREADABLE);
    g_unread_times = 1; /* the second look at it fails, and what comes after that does not */
    assert(take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_CHANGED && g_unread[0] == '\0');
    assert(take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_CHANGED);
    assert(state_of("imports/flat.csv") == DSD_APP_IMPORT_VALID && is_there(here("imports/bundles/b1")));

    /* What is read is the one that was seen: another one can be there for that moment. */
    put(beside("other"), "kind = newer\n");
    DSD_SNPRINTF(g_other_at, sizeof g_other_at, "flat.csv.rr");
    assert(take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_CHANGED && g_other_at[0] == '\0');
    assert(dsd_remove_file(beside("other")) == 0 && state_of("imports/flat.csv") == DSD_APP_IMPORT_VALID);

    /* Another one that is not understood is not the one that was seen either. */
    put_import("imports/newer.csv", "1\n", "kind = newer\n");
    assert(dsd_app_import_read(here("imports/newer.csv"), &entry) == DSD_APP_IMPORT_UNREADABLE);
    put_import("imports/newer.csv", NULL, "kind = newer still\n");
    assert(take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_CHANGED && is_there(here("imports/newer.csv")));
    assert(dsd_app_import_read(here("imports/newer.csv"), &entry) == DSD_APP_IMPORT_UNREADABLE);
    assert(take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_DONE && !is_there(here("imports/newer.csv")));
    return 0;
}

/* An import whose place nobody can tell is not one without a bundle. */
static int
case_place_untold(void) {
    dsd_app_import_entry entry;
    const dsd_import_record record = record_from(RECORD_OWN);
    share();
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b2"));
    put_import("imports/bundles/b2/none.csv", "1\n", RECORD_OWN);
    put_import("imports/a.csv", "1\n", RECORD_OWN);
    assert(dsd_app_import_read(here("imports/a.csv"), &entry) == DSD_APP_IMPORT_VALID);
    g_unplaced = 1;
    assert(state_of("imports/bundles/b2/none.csv") == DSD_APP_IMPORT_UNREADABLE);
    assert(state_of("imports/a.csv") == DSD_APP_IMPORT_UNREADABLE);
    assert(take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(put_alone(here("imports/a.csv"), &entry, "2\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    g_unplaced = 0;
    assert(file_is(here("imports/a.csv"), "1\n") && take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_DONE);

    /* One that could not be told, and names a bundle elsewhere, takes that along only when it was read again. */
    make_folder(here("imports/bundles/b1"));
    put_import("imports/flat.csv", "1\n", RECORD_OWN "bundle = b1\n");
    g_unplaced = 1;
    assert(dsd_app_import_read(here("imports/flat.csv"), &entry) == DSD_APP_IMPORT_UNREADABLE);
    g_unplaced = 0;
    assert(take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_CHANGED);
    assert(is_there(here("imports/bundles/b1")) && is_there(here("imports/flat.csv")));
    assert(take_away("imports/flat.csv") == DSD_APP_IMPORT_CHANGE_DONE && !is_there(here("imports/bundles/b1")));

    /* Nor does one in a bundle that names another one. */
    make_folder(here("imports/bundles/b1"));
    put_import("imports/bundles/b2/other.csv", "1\n", RECORD_OWN "bundle = b1\n");
    assert(take_away("imports/bundles/b2/other.csv") == DSD_APP_IMPORT_CHANGE_CHANGED);
    assert(is_there(here("imports/bundles/b1")) && is_there(here("imports/bundles/b2/other.csv")));
    return 0;
}

/* Where no import is looked for there is none, whatever is there. */
static int
case_elsewhere(void) {
    static const char* const k_places[] = {"imports/sub/deep.csv",     "imports/bundles/b1/r1/deep.csv",
                                           "imports/bundles/flat.csv", "library/a.csv",
                                           "imports/.hidden.csv",      "imports/bundles/b1/.hidden.csv"};
    share();
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    make_folder(here("imports/bundles/b1/r1"));
    for (size_t i = 0; i < sizeof k_places / sizeof k_places[0]; i++) {
        dsd_app_import_entry entry;
        put_import(k_places[i], "1\n", RECORD_SYSTEM);
        assert(dsd_app_import_read(here(k_places[i]), &entry) == DSD_APP_IMPORT_NO_RECORD);
        assert(entry.record.rr.sid == 0 && entry.seen.file.object.kind == 0 && entry.seen.record.object.kind == 0);
        assert(dsd_app_import_look(here(k_places[i]), NULL, &entry.seen) == 0);
        assert(take_away_seen(&entry) == DSD_APP_IMPORT_CHANGE_FAILED);
        assert(file_is(here(k_places[i]), "1\n") && file_is(record_at(k_places[i]), RECORD_SYSTEM));
        remove_import(k_places[i]);
    }
    return 0;
}

/* ---- the cases: other programs ---- */

static int
case_locked(void) {
    dsd_test_process* second = start_part("lock", "");
    share();
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    go_on();
    assert(list_fails(DSD_APP_IMPORTS_BUSY));
    let_go(second);
    assert(list_counts(1U, 0U));
    return 0;
}

static int
case_decoding(void) {
    share();
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    dsd_managed_session_begin();
    assert(dsd_managed_session_narrow() == 0);
    dsd_managed_session_running(1);
    DSD_SNPRINTF(g_unlisted, sizeof g_unlisted, "imports");
    g_listed_before = 100;
    g_names_left = -1;
    assert(list_fails(DSD_APP_IMPORTS_FAILED) && g_names_left == -1); /* no folder was read */
    g_unlisted[0] = '\0';
    dsd_managed_session_running(0);
    assert(list_counts(1U, 0U));
    dsd_managed_session_end();
    return 0;
}

static int
case_unshared(void) {
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    assert(list_fails(DSD_APP_IMPORTS_FAILED));
    return 0;
}

/* Who does not share yet reads what it will read once it does, with the same paths, and touches no lock. */
static int
case_before_sharing(void) {
    char spelled[DSD_TEST_PATH_MAX];
    dsd_app_import_list early;
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/bad.csv", "1\n", "kind = hologram\n");
    put_import("imports/gone.csv", NULL, RECORD_SYSTEM);
    put_import("imports/bundles/b1/c.csv", "1\n", RECORD_OWN "bundle = b1\n");
    DSD_SNPRINTF(spelled, sizeof spelled, "%s/.", g_dir);
    g_broken_locks = 2;
    assert(dsd_app_import_list_read_in(spelled, &early) == DSD_APP_IMPORTS_READ);
    g_broken_locks = 0;
    assert(!dsd_managed_is_shared() && !is_there(here("library.lock")));
    share();
    dsd_app_import_list list = listed();
    assert(early.count == 3U && early.gone == 1U && list.count == 3U && list.gone == 1U);
    for (size_t i = 0; i < 4U; i++) {
        const dsd_app_import_entry* one = &early.entries[i];
        const dsd_app_import_entry* other = &list.entries[i];
        assert(strcmp(one->path, other->path) == 0 && one->state == other->state);
        assert(strcmp(one->record.bundle, other->record.bundle) == 0 && one->record.rr.sid == other->record.rr.sid);
        assert(one->seen.bundle.kind == other->seen.bundle.kind);
        assert(dsd_file_mark_same(&one->seen.record, &other->seen.record));
    }
    dsd_app_import_list_free(&early);
    dsd_app_import_list_free(&list);
    DSD_SNPRINTF(g_unlisted, sizeof g_unlisted, "bundles");
    g_list_error = EIO;
    assert(dsd_app_import_list_read_in(g_dir, &early) == DSD_APP_IMPORTS_FAILED && early.entries == NULL);
    g_unlisted[0] = '\0';
    assert(dsd_app_import_list_read_in(beside("nowhere"), &early) == DSD_APP_IMPORTS_FAILED && early.count == 0U);
    return 0;
}

/* What cannot be read now for a reason outside of it fails that list as a whole; what is wrong in itself is shown as it
   is. The list of those who share says UNREADABLE of both. */
static int
case_before_sharing_unread(void) {
    dsd_app_import_list list;
    make_folder(here("imports/bundles"));
    make_folder(here("imports/bundles/b1"));
    make_folder(here("imports/folder.csv"));
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/bad.csv", "1\n", "kind = hologram\n");
    put_import("imports/folder.csv", NULL, RECORD_SYSTEM);
    put_import("imports/bundles/b1/c.csv", "1\n", RECORD_OWN "bundle = b1\n");
    put_file(here("imports/d.csv"), "1\n");
    make_folder(record_at("imports/d.csv"));
    const int links = dsd_test_make_link(here("imports/a.csv"), here("imports/link.csv"), 0);
    put_import("imports/link.csv", NULL, links ? RECORD_SYSTEM : NULL);
    const size_t wrong = links ? 4U : 3U;
    assert(dsd_app_import_list_read_in(g_dir, &list) == DSD_APP_IMPORTS_READ && list.count == wrong + 2U);
    size_t unreadable = 0;
    for (size_t i = 0; i < list.count; i++) {
        unreadable += list.entries[i].state == DSD_APP_IMPORT_UNREADABLE ? 1U : 0U;
    }
    dsd_app_import_list_free(&list);
    assert(unreadable == wrong);
    static const char* const k_names[] = {"a.csv", "c.csv"};
    for (size_t i = 0; i < 2U; i++) {
        DSD_SNPRINTF(g_untold, sizeof g_untold, "%s", k_names[i]);
        assert(dsd_app_import_list_read_in(g_dir, &list) == DSD_APP_IMPORTS_FAILED && list.entries == NULL);
        g_untold[0] = '\0';
        DSD_SNPRINTF(g_unread, sizeof g_unread, "%s.rr", k_names[i]);
        assert(dsd_app_import_list_read_in(g_dir, &list) == DSD_APP_IMPORTS_FAILED && list.count == 0U);
        g_unread[0] = '\0';
    }
    share();
    DSD_SNPRINTF(g_unread, sizeof g_unread, "a.csv.rr");
    assert(list_counts(wrong + 2U, 0U) && state_of("imports/a.csv") == DSD_APP_IMPORT_UNREADABLE);
    g_unread[0] = '\0';
    assert(!links || dsd_remove_file(here("imports/link.csv")) == 0);
    return 0;
}

/* A config folder that is not there has no name here: "imports" is not looked for anywhere else. */
static int
case_unknown_folder(void) {
    assert(dsd_managed_share(beside("nowhere"), "terminal program") == DSD_MANAGED_BROKEN);
    assert(dsd_managed_config_dir()[0] == '\0' && list_fails(DSD_APP_IMPORTS_FAILED));
    return 0;
}

/* Without locks it is read all the same, and nothing is changed. */
static int
case_no_locks(void) {
    g_broken_locks = 1;
    assert(dsd_managed_share(g_dir, "terminal program") == DSD_MANAGED_NO_LOCKS);
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/gone.csv", NULL, RECORD_SYSTEM);
    assert(list_counts(1U, 1U) && !is_there(here("imports/.staging")));
    /* No `imports` is an empty list, no config folder is none at all. */
    assert(dsd_remove_tree(here("imports")) == 0 && list_counts(0U, 0U));
    char away[DSD_TEST_PATH_MAX];
    dsd_app_import_list list;
    DSD_SNPRINTF(away, sizeof away, "%s", beside("away"));
    assert(dsd_move_to_free(g_dir, away, DSD_PATH_TYPE_DIR) == 0);
    assert(dsd_app_import_list_read(&list) == DSD_APP_IMPORTS_FAILED && list.entries == NULL);
    assert(dsd_move_to_free(away, g_dir, DSD_PATH_TYPE_DIR) == 0);
    return 0;
}

/* While another program replaces an import, its file and its record are always of one. */
static int
case_replaced_beside(void) {
    dsd_test_process* second = start_part("replace", "imports/a.csv");
    share();
    put_import("imports/a.csv", "", RECORD_SYSTEM "rows = 0 0\n");
    go_on();
    const uint64_t limit_ns = dsd_time_monotonic_ns() + (uint64_t)DSD_TEST_TURN_LIMIT_MS * 1000000U;
    int others = 0; /* those that the other program waited for */
    int last = 0;
    while (!dsd_test_mark_is_set(g_marks, "let-go")) {
        assert(dsd_time_monotonic_ns() < limit_ns);
        dsd_app_import_list list;
        const dsd_app_imports_answer answer = dsd_app_import_list_read(&list);
        assert(answer == DSD_APP_IMPORTS_READ || answer == DSD_APP_IMPORTS_BUSY);
        if (answer == DSD_APP_IMPORTS_READ) {
            assert(list.count == 1U && list.gone == 0U && list.entries[0].state == DSD_APP_IMPORT_VALID);
            assert(list.entries[0].seen.file.identity.size == list.entries[0].record.usable);
            assert(list.entries[0].record.usable >= last);
            if (list.entries[0].record.usable != last && list.entries[0].record.usable % STEP == 0) {
                char seen[16];
                DSD_SNPRINTF(seen, sizeof seen, "seen-%d", list.entries[0].record.usable);
                assert(dsd_test_mark_set(g_marks, seen) == 0);
                others++;
            }
            last = list.entries[0].record.usable;
        }
        dsd_app_import_list_free(&list);
        dsd_sleep_ms(1); /* the other one gets its turn */
    }
    assert(dsd_test_process_wait(second) == 0 && others == ROUNDS / STEP);
    dsd_app_import_list list = listed();
    assert(list.count == 1U && list.entries[0].record.usable == ROUNDS);
    dsd_app_import_list_free(&list);
    return 0;
}

/* ---- the cases: a change ---- */

static int
case_put(void) {
    const char* path = here("imports/a.csv");
    dsd_import_record record = record_from(RECORD_SYSTEM "imported_at = 5\nname = a.csv\n");
    dsd_app_import_entry entry;
    share();
    assert(put_alone(path, NULL, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_read(path, &entry) == DSD_APP_IMPORT_VALID && entry.record.name[0] == '\0'
           && file_is(path, "1\n") && entry.record.rr.imported_at == 5);
    dsd_import_record_set_name(&record, "A");
    assert(put_alone(path, &entry, "2\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_DONE && file_is(path, "2\n"));
    /* What was seen before is not what is there. */
    assert(put_alone(path, &entry, "3\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_CHANGED && file_is(path, "2\n"));
    assert(put_alone(path, NULL, "3\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
    assert(dsd_app_import_read(path, &entry) == DSD_APP_IMPORT_VALID && strcmp(entry.record.name, "A") == 0);
    record.policy = -1;
    assert(put_alone(path, &entry, "3\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_FAILED && file_is(path, "2\n"));
    record.policy = 2;
    /* Where no list would find it. */
    assert(put_alone(here("imports/sub/a.csv"), NULL, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(put_alone(here("library/a.csv"), NULL, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(!is_there(here("imports/sub/a.csv")) && !is_there(here("library/a.csv")));
    /* The user's own, one that cannot be read, and the record of one that is gone. */
    put_import("imports/own.csv", "mine\n", NULL);
    assert(dsd_app_import_read(here("imports/own.csv"), &entry) == DSD_APP_IMPORT_NO_RECORD);
    assert(put_alone(here("imports/own.csv"), &entry, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
    put_import("imports/own.csv", NULL, "kind = newer\n");
    assert(dsd_app_import_read(here("imports/own.csv"), &entry) == DSD_APP_IMPORT_UNREADABLE);
    assert(put_alone(here("imports/own.csv"), &entry, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_TAKEN);
    assert(file_is(here("imports/own.csv"), "mine\n"));
    put_import("imports/gone.csv", NULL, RECORD_SYSTEM "name = old\n");
    assert(dsd_app_import_read(here("imports/gone.csv"), &entry) == DSD_APP_IMPORT_FILE_GONE);
    assert(put_alone(here("imports/gone.csv"), &entry, "1\n", &record, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_read(here("imports/gone.csv"), &entry) == DSD_APP_IMPORT_VALID
           && strcmp(entry.record.name, "A") == 0 && staging_is_empty());
    return 0;
}

/* A replacement keeps the bundle that is there, and a bundle has the folder that its record names. */
static int
case_put_bundle(void) {
    const char* flat = here("imports/flat.csv");
    const char* in = here("imports/bundles/b2/in.csv");
    dsd_import_record none = record_from(RECORD_OWN);
    dsd_import_record b1 = record_from(RECORD_OWN "bundle = b1\n");
    dsd_import_record b2 = record_from(RECORD_OWN "bundle = b2\n");
    dsd_import_record big = record_from(RECORD_OWN "bundle = B1\n");
    dsd_app_import_entry entry;
    share();
    assert(put_alone(flat, NULL, "1\n", &none, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_read(flat, &entry) == DSD_APP_IMPORT_VALID);
    assert(put_alone(flat, &entry, "2\n", &none, "r1") == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(put_alone(flat, &entry, "2\n", &b1, "r1") == DSD_APP_IMPORT_CHANGE_FAILED); /* none to add one to */
    assert(put_alone(flat, &entry, "2\n", &b1, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(is_there(here("imports/bundles/b1")));

    assert(dsd_app_import_read(flat, &entry) == DSD_APP_IMPORT_VALID && entry.seen.bundle.kind != 0);
    assert(put_alone(flat, &entry, "3\n", &none, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(put_alone(flat, &entry, "3\n", &b2, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(put_alone(flat, &entry, "3\n", &big, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(file_is(flat, "2\n") && !is_there(here("imports/bundles/b2")));
    assert(put_alone(flat, &entry, "3\n", &b1, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(dsd_app_import_read(flat, &entry) == DSD_APP_IMPORT_VALID);
    static const char* const k_bad[] = {"../b2", "..", ".", "", "a/b", "a\\b", ".r1"};
    for (size_t i = 0; i < sizeof k_bad / sizeof k_bad[0]; i++) {
        assert(put_alone(flat, &entry, "4\n", &b1, k_bad[i]) == DSD_APP_IMPORT_CHANGE_FAILED);
    }
    assert(file_is(flat, "3\n") && !is_there(here("imports/bundles/b2")));
    assert(put_alone(flat, &entry, "4\n", &b1, "r1") == DSD_APP_IMPORT_CHANGE_DONE);
    assert(is_there(here("imports/bundles/b1/r1")) && file_is(flat, "4\n"));

    /* One that lies in its bundle. */
    assert(put_alone(in, NULL, "1\n", &b1, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(put_alone(in, NULL, "1\n", &none, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(put_alone(in, NULL, "1\n", &b2, NULL) == DSD_APP_IMPORT_CHANGE_DONE && list_counts(2U, 0U));
    assert(dsd_app_import_read(in, &entry) == DSD_APP_IMPORT_VALID);
    assert(put_alone(in, &entry, "2\n", &b2, "r1") == DSD_APP_IMPORT_CHANGE_DONE && file_is(in, "2\n"));

    /* A folder that somebody removed is made anew. */
    assert(dsd_remove_tree(here("imports/bundles/b1")) == 0
           && dsd_app_import_read(flat, &entry) == DSD_APP_IMPORT_VALID);
    assert(put_alone(flat, &entry, "5\n", &b2, NULL) == DSD_APP_IMPORT_CHANGE_FAILED);
    assert(put_alone(flat, &entry, "5\n", &b1, NULL) == DSD_APP_IMPORT_CHANGE_DONE);
    assert(is_there(here("imports/bundles/b1")) && staging_is_empty());
    return 0;
}

static dsd_app_import_outcome
take_away_seen(const dsd_app_import_entry* entry) {
    dsd_app_import_change* change = dsd_app_import_change_new();
    assert(change != NULL);
    dsd_app_import_outcome outcome = dsd_app_import_take_away_entry(change, entry);
    outcome = outcome == DSD_APP_IMPORT_CHANGE_DONE ? dsd_app_import_commit(change, NULL) : outcome;
    dsd_app_import_change_free(change);
    return outcome;
}

static dsd_app_import_outcome
take_away(const char* name) {
    dsd_app_import_entry entry;
    (void)dsd_app_import_read(here(name), &entry);
    return take_away_seen(&entry);
}

static int
case_take_away(void) {
    static const char* const k_bundled[] = {"imports/flat.csv", "imports/bundles/b1/in.csv"};
    share();
    make_folder(here("imports/bundles"));
    put_import("imports/a.csv", "1\n", RECORD_SYSTEM);
    put_import("imports/newer.csv", "1\n", "kind = newer\n");
    put_import("imports/own.csv", "1\n", NULL);
    put_import("imports/both.csv", "1\n", RECORD_SYSTEM "bundle = b1\n"); /* which none from RadioReference has */
    assert(state_of("imports/both.csv") == DSD_APP_IMPORT_UNREADABLE);
    assert(take_away("imports/both.csv") == DSD_APP_IMPORT_CHANGE_DONE && !is_there(here("imports/both.csv")));
    assert(take_away("imports/a.csv") == DSD_APP_IMPORT_CHANGE_DONE && !is_there(here("imports/a.csv")));
    assert(take_away("imports/newer.csv") == DSD_APP_IMPORT_CHANGE_DONE && !is_there(here("imports/newer.csv")));
    assert(take_away("imports/own.csv") == DSD_APP_IMPORT_CHANGE_TAKEN && is_there(here("imports/own.csv")));
    for (size_t i = 0; i < 4U; i++) {
        make_folder(here("imports/bundles/b1"));
        put(here("imports/bundles/b1/keys.csv"), "1\n");
        put_import(k_bundled[i % 2U], "1\n", i < 3U ? RECORD_OWN "bundle = b1\n" : "kind = newer\n");
        if (i == 2U) {
            assert(dsd_remove_file(here(k_bundled[0])) == 0); /* its file is gone already */
        }
        assert(take_away(k_bundled[i % 2U]) == DSD_APP_IMPORT_CHANGE_DONE);
        assert(!is_there(here("imports/bundles/b1")) && !is_there(record_at("imports/flat.csv")));
    }
    assert(list_counts(0U, 0U) && staging_is_empty());
    return 0;
}

/* ---- the time ---- */

/* 200 imports; with DSD_NEO_TEST_TIMES set it says how long they take, and 2000. */
static int
case_times(void) {
    const char* asked = getenv("DSD_NEO_TEST_TIMES");
    const int most = asked != NULL && asked[0] != '\0' ? 2000 : 200;
    char name[64];
    share();
    int made = 0;
    for (int count = 200; count <= most; count *= 10) {
        for (; made < count; made++) {
            DSD_SNPRINTF(name, sizeof name, "imports/Example - Site (%d) group.csv", made + 1);
            put_import(name, "1\n", RECORD_SYSTEM);
        }
        uint64_t best = UINT64_MAX;
        for (int i = 0; i < 5; i++) {
            const uint64_t start = dsd_time_monotonic_ns();
            assert(list_counts((size_t)count, 0U));
            const uint64_t took = dsd_time_monotonic_ns() - start;
            best = took < best ? took : best;
        }
        const uint64_t start = dsd_time_monotonic_ns();
        dsd_app_import_names* names = NULL;
        char group[DSD_APP_IMPORT_PATH_MAX];
        char chan[DSD_APP_IMPORT_PATH_MAX];
        assert(dsd_app_import_names_read(&names) == DSD_APP_IMPORTS_READ);
        for (int i = 0; i < 200; i++) {
            assert(dsd_app_import_names_pair(names, "Example - Site", group, chan) == 0);
        }
        dsd_app_import_names_free(names);
        DSD_FPRINTF(stderr, "%d imports: listed in %.2f ms, 200 names more found in %.1f ms\n", count,
                    (double)best / 1e6, (double)(dsd_time_monotonic_ns() - start) / 1e6);
    }
    return 0;
}

/* ---- main ---- */

typedef struct {
    const char* name;
    int (*run)(void);
} named_case;

static const named_case k_cases[] = {
    {"outcomes", case_outcomes},
    {"untold", case_untold},
    {"empty", case_empty},
    {"cannot_list", case_cannot_list},
    {"strange_name", case_strange_name},
    {"found", case_found},
    {"links", case_links},
    {"literal", case_literal},
    {"bundles", case_bundles},
    {"gone", case_gone},
    {"doubles", case_doubles},
    {"pairs", case_pairs},
    {"pairs_long", case_pairs_long},
    {"newcomer", case_newcomer},
    {"read_again", case_read_again},
    {"elsewhere", case_elsewhere},
    {"place_untold", case_place_untold},
    {"locked", case_locked},
    {"decoding", case_decoding},
    {"unshared", case_unshared},
    {"before_sharing", case_before_sharing},
    {"before_sharing_unread", case_before_sharing_unread},
    {"unknown_folder", case_unknown_folder},
    {"no_locks", case_no_locks},
    {"replaced_beside", case_replaced_beside},
    {"put", case_put},
    {"put_bundle", case_put_bundle},
    {"take_away", case_take_away},
    {"times", case_times},
    {"names_free", case_names_free},
    {"names_pairs", case_names_pairs},
    {"names_left_records", case_names_left_records},
    {"names_limits", case_names_limits},
    {"names_cleaned", case_names_cleaned},
    {"names_letters", case_names_letters},
    {"names_all_taken", case_names_all_taken},
    {"names_refused", case_names_refused},
    {"names_opened", case_names_opened},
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
            managed_folder_make("dsd_neo_import_list");
            const int rc = dsd_test_fs_has_locks(g_marks) ? k_cases[i].run()
                                                          : dsd_test_not_checked("locks: this file system has none");
            static const char* const k_marks[] = {"go", "done", "let-go"};
            for (size_t n = 0; n < sizeof k_marks / sizeof k_marks[0]; n++) {
                dsd_test_mark_clear(g_marks, k_marks[n]);
            }
            assert(!is_there(here("imports")) || dsd_remove_tree(here("imports")) == 0);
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
