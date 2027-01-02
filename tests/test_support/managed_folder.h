// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_FOLDER_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_FOLDER_H_

/*
 * A config folder with managed files in it (dsd-neo/core/managed_share.h), for a test of two programs on it: made and
 * emptied, written to, and its leases read as they lie on the disk. The marks of second_process.h go beside it.
 */

#include <assert.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <stdio.h>
#include <string.h>

#include "test_support.h"

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

static char g_marks[DSD_TEST_PATH_MAX]; /* the temporary folder; marks are set in it */
static char g_dir[DSD_TEST_PATH_MAX];   /* the config folder in it */

/* @p name in the config folder: one string for each name, for as long as the test runs. */
static inline const char*
in_dir(const char* name) {
    enum { names = 512 }; /* managed_folder_wipe() asks for one per slot and folder */

    static char paths[names][DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(path, sizeof path, g_dir, name) == 0);
    size_t i = 0;
    while (paths[i][0] != '\0' && strcmp(paths[i], path) != 0) {
        i++;
        assert(i < names);
    }
    DSD_SNPRINTF(paths[i], sizeof paths[i], "%s", path);
    return paths[i];
}

static inline void
managed_folder_in(const char* marks) {
    char at[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(at, sizeof at, "%s", marks);
    DSD_SNPRINTF(g_marks, sizeof g_marks, "%s", at);
    assert(dsd_test_path_join(g_dir, sizeof g_dir, at, "config") == 0);
}

static inline void
managed_folder_make(const char* prefix) {
    char made[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(made, sizeof made, prefix) != NULL);
    managed_folder_in(made);
    static const char* const k_dirs[] = {"", "imports", "imports" SEP "sub", "library", "library" SEP "decryption"};
    for (size_t i = 0; i < sizeof k_dirs / sizeof k_dirs[0]; i++) {
        assert(dsd_mkdir(i == 0U ? g_dir : in_dir(k_dirs[i]), 0700) == 0);
    }
}

static inline int
managed_folder_remove_file(const char* name, void* dir) {
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(path, sizeof path, (const char*)dir, name) == 0);
    (void)dsd_remove_file(path);
    return 0;
}

/* Remove @p path, a folder with files in it, a link or nothing. */
static inline void
managed_folder_empty(const char* path) {
    char dir[DSD_TEST_PATH_MAX];
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    DSD_SNPRINTF(dir, sizeof dir, "%s", path);
    if (dsd_path_type_nofollow(dir, &type) != 1) {
        return;
    }
    if (type == DSD_PATH_TYPE_DIR) {
        (void)dsd_dir_list(dir, managed_folder_remove_file, dir);
        (void)dsd_rmdir(dir);
    } else if (dsd_remove_file(dir) != 0) {
        (void)dsd_rmdir(dir);
    }
}

/* A program that shares keeps its slot's lock until it ends, and on Windows a file that is open cannot be removed: let
   the slot go, as a session's end does when the lock between the programs is busy. */
static inline void
managed_folder_leave_by(const char* library_lock) {
#ifdef _WIN32
    if (dsd_managed_is_shared()) {
        dsd_file_lock* lock = NULL;
        assert(dsd_file_lock_take(library_lock, 0, 0U, &lock) == DSD_FILE_LOCK_OK || lock == NULL);
        dsd_managed_session_begin();
        dsd_managed_session_end();
        dsd_file_lock_release(lock);
    }
#else
    (void)library_lock;
#endif
}

/* The same for the folder that the tests have. */
static inline void
managed_folder_leave(void) {
    managed_folder_leave_by(in_dir("library.lock"));
}

/* Remove all of it, whatever a test left in the managed folders. */
static inline void
managed_folder_wipe(void) {
    char name[64];
    managed_folder_leave();
    for (int slot = 1; slot <= 64; slot++) {
        for (int n = 1; n <= 3; n++) {
            DSD_SNPRINTF(name, sizeof name, "library.sessions" SEP "%02d" SEP "%d", slot, n);
            managed_folder_empty(in_dir(name));
        }
        DSD_SNPRINTF(name, sizeof name, "library.sessions" SEP "%02d", slot);
        managed_folder_empty(in_dir(name));
    }
    static const char* const k_dirs[] = {"library.sessions", "library" SEP "decryption", "library", "imports" SEP "sub",
                                         "imports"};
    for (size_t i = 0; i < sizeof k_dirs / sizeof k_dirs[0]; i++) {
        managed_folder_empty(in_dir(k_dirs[i]));
    }
    managed_folder_empty(g_dir);
    char beside[DSD_TEST_PATH_MAX];
    static const char* const k_beside[] = {"elsewhere", "other-name", "there", "link.csv", "nowhere.csv"};
    for (size_t i = 0; i < sizeof k_beside / sizeof k_beside[0]; i++) {
        assert(dsd_test_path_join(beside, sizeof beside, g_marks, k_beside[i]) == 0);
        managed_folder_empty(beside);
    }
    managed_folder_empty(g_marks);
}

static inline void
put(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    assert(fp != NULL && fputs(text, fp) >= 0 && fclose(fp) == 0);
}

/* Whether the file at @p path is @p text, whichever way its lines end: Windows writes a talkgroup list as text. */
static inline int
holds(const char* path, const char* text) {
    char got[4096];
    size_t n = 0;
    int c = 0;
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return 0;
    }
    while (n + 1U < sizeof got && (c = fgetc(fp)) != EOF) {
        if (c != '\r') {
            got[n++] = (char)c;
        }
    }
    got[n] = '\0';
    assert(fclose(fp) == 0);
    return strcmp(got, text) == 0;
}

/* The lease of slot @p number without the program's name: each entry ended by '|'. */
static inline const char*
lease_of(int number) {
    static char got[16384];
    char name[64];
    DSD_SNPRINTF(name, sizeof name, "library.sessions" SEP "%02d" SEP "files", number);
    FILE* fp = dsd_fopen_existing_regular_file(in_dir(name), "rb");
    assert(fp != NULL);
    const size_t n = fread(got, 1U, sizeof got - 1U, fp);
    assert(fclose(fp) == 0 && n >= 2U && got[n - 1U] == '\0' && got[n - 2U] == '\0');
    for (size_t i = 0; i + 1U < n; i++) {
        got[i] = (char)(got[i] == '\0' ? '|' : got[i]);
    }
    const char* rest = strchr(got, '|');
    assert(rest != NULL);
    return rest + 1;
}

static inline int
lease_is(int number, const char* entries) {
    const char* got = lease_of(number);
    if (strcmp(got, entries) != 0) {
        DSD_FPRINTF(stderr, "lease %d is \"%s\", not \"%s\"\n", number, got, entries);
        return 0;
    }
    return 1;
}

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_MANAGED_FOLDER_H_ */
