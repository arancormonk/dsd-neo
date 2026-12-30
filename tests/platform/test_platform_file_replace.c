// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * dsd_replace_file_with_temp_report(): each answer, provoked for real, beside dsd_replace_file_with_temp() for the same
 * files; and which file something is (dsd_path_object(), dsd_stream_object()). One case per run, named by the first
 * argument. A case this user or the file system cannot show ends with 77, which CTest reports as skipped.
 */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "file_system_probe.h"
#include "test_support.h"

#if DSD_PLATFORM_WIN_NATIVE
#include <windows.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

static char g_dir[DSD_TEST_PATH_MAX];
static char g_temp[DSD_TEST_PATH_MAX];
static char g_final[DSD_TEST_PATH_MAX];

static void
write_text(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    assert(fp != NULL);
    assert(fputs(text, fp) >= 0);
    assert(fclose(fp) == 0);
}

static int
holds_text(const char* path, const char* text) {
    char got[16] = {0};
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (!fp) {
        return 0;
    }
    const size_t n = fread(got, 1, sizeof got - 1U, fp);
    assert(fclose(fp) == 0);
    return n == strlen(text) && strcmp(got, text) == 0;
}

static dsd_replace_status
replace(dsd_replace_error* error) {
    DSD_MEMSET(error, 0x5A, sizeof *error);
    return dsd_replace_file_with_temp_report(g_temp, g_final, error);
}

/* A replacement that fails for @p code, and leaves both files as they were. */
static dsd_replace_error
expect_failed(int code) {
    dsd_replace_error error;
    errno = 0;
    const dsd_replace_status status = replace(&error);
    const int left = errno;
    assert(status == DSD_REPLACE_FAILED);
    assert(left == error.code);
    DSD_FPRINTF(stderr, "failed with %d, native %lu\n", error.code, (unsigned long)error.native);
    assert(code == 0 || error.code == code);
    assert(error.code != 0);
    return error;
}

static int
case_in_place(void) {
    dsd_replace_error error;
    write_text(g_temp, "first");
    dsd_replace_status status = replace(&error); /* nothing there yet */
    assert(status != DSD_REPLACE_FAILED);
    assert(holds_text(g_final, "first") && dsd_path_exists_nofollow(g_temp) == 0);
    write_text(g_temp, "second");
    assert(dsd_replace_file_with_temp_report(g_temp, g_final, NULL) == status);
    assert(holds_text(g_final, "second") && dsd_path_exists_nofollow(g_temp) == 0);
#if DSD_PLATFORM_WIN_NATIVE
    assert(status == DSD_REPLACE_UNSYNCED && error.code == ENOTSUP && error.native == 0U);
#else
    if (!dsd_test_fs_syncs_folders(g_dir)) {
        assert(status == DSD_REPLACE_UNSYNCED && error.code != 0);
        return dsd_test_not_checked("a synced folder: this file system does not sync one");
    }
    assert(status == DSD_REPLACE_SYNCED && error.code == 0 && error.native == 0U);
#endif
    return 0;
}

static int
case_failed(void) {
    dsd_replace_error error;
    write_text(g_final, "old");
    (void)expect_failed(ENOENT); /* no temporary file */
    assert(holds_text(g_final, "old"));

    assert(dsd_mkdir(g_temp, 0700) == 0);
    error = expect_failed(EISDIR);
#if DSD_PLATFORM_WIN_NATIVE
    assert(error.native == 0U); /* refused before Windows was asked */
#else
    assert(error.native == (uint32_t)EISDIR);
#endif
    assert(dsd_test_rmdir(g_temp) == 0);
    assert(dsd_remove_file(g_final) == 0);

    write_text(g_temp, "new");
    assert(dsd_mkdir(g_final, 0700) == 0);
    error = expect_failed(0); /* a folder in the way */
    assert(error.native != 0U);
    assert(holds_text(g_temp, "new"));
    assert(dsd_test_rmdir(g_final) == 0);

    assert(dsd_replace_file_with_temp_report(NULL, g_final, &error) == DSD_REPLACE_FAILED && error.code == EINVAL);
    assert(dsd_replace_file_with_temp_report(g_temp, "", &error) == DSD_REPLACE_FAILED && error.code == EINVAL);
    return 0;
}

#if DSD_PLATFORM_WIN_NATIVE
static int
case_open_elsewhere(void) {
    write_text(g_temp, "new");
    write_text(g_final, "old");
    /* The temporary file open without delete sharing, as a scanner may have it: a sharing violation, which passes. */
    HANDLE h = CreateFileA(g_temp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(h != INVALID_HANDLE_VALUE);
    const dsd_replace_error error = expect_failed(EBUSY);
    assert(error.native == ERROR_SHARING_VIOLATION);
    errno = 0;
    assert(dsd_replace_file_with_temp_report(g_temp, g_final, NULL) == DSD_REPLACE_FAILED && errno == EBUSY);
    errno = 0;
    assert(dsd_replace_file_with_temp(g_temp, g_final) == -1);
    assert(errno == EACCES); /* the older call's answer stays what it was */
    CloseHandle(h);
    /* The destination open the same way: denied or in use, as Windows puts it. */
    h = CreateFileA(g_final, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(h != INVALID_HANDLE_VALUE);
    const dsd_replace_error other = expect_failed(0);
    assert(other.native == ERROR_ACCESS_DENIED || other.native == ERROR_SHARING_VIOLATION);
    CloseHandle(h);
    assert(holds_text(g_final, "old") && holds_text(g_temp, "new"));
    dsd_replace_error none;
    assert(replace(&none) == DSD_REPLACE_UNSYNCED);
    return 0;
}
#else
/* The mode of the test's folder set to @p mode; 0 where that does not bind this user. */
static int
folder_mode(unsigned mode) {
    return geteuid() != 0 && chmod(g_dir, (mode_t)mode) == 0 && (access(g_dir, R_OK) == 0) == ((mode & 0400U) != 0)
           && (access(g_dir, W_OK) == 0) == ((mode & 0200U) != 0);
}

static int
case_unsynced(void) {
    dsd_replace_error error;
    write_text(g_temp, "new");
    write_text(g_final, "old");
    /* Names in it can be changed, but it cannot be opened to be synced. */
    if (!folder_mode(0300)) {
        (void)folder_mode(0700);
        return dsd_test_not_checked("a folder that cannot be read: modes do not bind here");
    }
    const dsd_replace_status status = replace(&error);
    assert(chmod(g_dir, 0700) == 0);
    assert(status == DSD_REPLACE_UNSYNCED);
    assert(error.code == EACCES && error.native == (uint32_t)EACCES);
    assert(holds_text(g_final, "new") && dsd_path_exists_nofollow(g_temp) == 0);
    return 0;
}

static int
case_denied(void) {
    dsd_replace_error error;
    write_text(g_temp, "new");
    write_text(g_final, "old");
    if (!folder_mode(0500)) {
        (void)folder_mode(0700);
        return dsd_test_not_checked("a folder that cannot be written: modes do not bind here");
    }
    const dsd_replace_status status = replace(&error);
    assert(chmod(g_dir, 0700) == 0);
    assert(status == DSD_REPLACE_FAILED);
    assert(error.code == EACCES && error.native == (uint32_t)EACCES);
    assert(holds_text(g_final, "old") && holds_text(g_temp, "new"));
    return 0;
}

static int
case_other_volume(void) {
    char elsewhere[64];
    struct stat here_st;
    struct stat shm_st;
    assert(stat(g_dir, &here_st) == 0);
    if (stat("/dev/shm", &shm_st) != 0 || shm_st.st_dev == here_st.st_dev) {
        return dsd_test_not_checked("another volume: there is none at hand");
    }
    DSD_SNPRINTF(elsewhere, sizeof elsewhere, "/dev/shm/dsd_neo_replace_%ld", (long)getpid());
    FILE* fp = dsd_fopen_private(elsewhere, "wb");
    if (fp == NULL) {
        return dsd_test_not_checked("another volume: it takes no file");
    }
    assert(fclose(fp) == 0);
    write_text(g_temp, "new");
    dsd_replace_error error;
    const dsd_replace_status status = dsd_replace_file_with_temp_report(g_temp, elsewhere, &error);
    assert(unlink(elsewhere) == 0);
    assert(status == DSD_REPLACE_FAILED && error.code == EXDEV);
    assert(holds_text(g_temp, "new"));
    return 0;
}
#endif

static dsd_file_object_t
object_of(const char* path) {
    dsd_file_object_t object;
    assert(dsd_path_object(path, &object) == 0);
    assert(object.kind != 0);
    return object;
}

static int
case_objects(void) {
    write_text(g_temp, "one");
    write_text(g_final, "two");
    const dsd_file_object_t temp = object_of(g_temp);
    const dsd_file_object_t old_final = object_of(g_final);
    const dsd_file_object_t folder = object_of(g_dir);
    assert(dsd_file_object_same(&temp, &temp) == 1);
    assert(dsd_file_object_same(&temp, &old_final) == 0);
    assert(dsd_file_object_same(&temp, &folder) == 0);
    char spelled[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(spelled, sizeof spelled, g_dir, "./temp") == 0);
    const dsd_file_object_t again = object_of(spelled);
    assert(dsd_file_object_same(&temp, &again) == 1);

    /* A stream stays with its file when the name goes to another one. Opened for reading by the project's call, which on
       Windows shares no delete, so there the stream is on the file that is moved away. */
    FILE* fp = dsd_fopen_existing_regular_file(g_final, "rb");
    assert(fp != NULL);
    dsd_file_object_t stream;
    assert(dsd_stream_object(fp, &stream) == 0);
    assert(dsd_file_object_same(&stream, &old_final) == 1);
#if !DSD_PLATFORM_WIN_NATIVE
    struct stat before;
    struct stat after;
    assert(stat(g_temp, &before) == 0);
    assert(dsd_replace_file_with_temp(g_temp, g_final) == 0);
    assert(stat(g_final, &after) == 0);
    assert(dsd_stream_object(fp, &stream) == 0);
    assert(dsd_file_object_same(&stream, &old_final) == 1);
    const dsd_file_object_t new_final = object_of(g_final);
    const int number_kept = before.st_dev == after.st_dev && before.st_ino == after.st_ino;
    assert(dsd_file_object_same(&new_final, &temp) == number_kept);
    if (!number_kept) {
        assert(fclose(fp) == 0);
        return dsd_test_not_checked("a renamed file's number: this file system gives it a new one");
    }
    assert(dsd_file_object_same(&stream, &new_final) == 0);
#endif
    assert(fclose(fp) == 0);

    dsd_file_object_t none;
    errno = 0;
    assert(dsd_path_object("", &none) == -1 && errno == EINVAL && none.kind == 0);
    assert(dsd_path_object(g_dir, NULL) == -1);
    assert(dsd_test_path_join(spelled, sizeof spelled, g_dir, "missing") == 0);
    assert(dsd_path_object(spelled, &none) == -1 && errno == ENOENT && none.kind == 0);
    assert(dsd_stream_object(NULL, &none) == -1 && errno == EINVAL && none.kind == 0);
    assert(dsd_file_object_same(&none, &none) == -1 && errno == EINVAL);
    assert(dsd_file_object_same(&temp, NULL) == -1);
    dsd_file_object_t other_kind = temp;
    other_kind.kind = temp.kind == 1 ? 2 : 1;
    assert(dsd_file_object_same(&temp, &other_kind) == -1 && errno == EIO);

    /* A mark is one look at the object, the size and the time, and has none of a folder. */
    dsd_file_mark_t mark;
    dsd_file_mark_t same;
    dsd_file_identity_t identity;
    fp = dsd_fopen_existing_regular_file(g_final, "rb");
    assert(fp != NULL && dsd_file_stream_mark(fp, &same) == 0 && fclose(fp) == 0);
    const dsd_file_object_t final = object_of(g_final);
    assert(dsd_path_file_mark(g_final, &mark) == 0 && dsd_path_file_identity(g_final, &identity) == 0);
    assert(dsd_file_object_same(&mark.object, &final) == 1);
    assert(dsd_file_identity_equal(&mark.identity, &identity) == 1);
    assert(dsd_file_mark_same(&mark, &same) == 1);
    same.identity.size++;
    assert(dsd_file_mark_same(&mark, &same) == 0);
    assert(dsd_path_file_mark(g_dir, &same) == -1 && errno == EISDIR && same.object.kind == 0);
    assert(dsd_file_mark_same(&same, &same) == 0 && dsd_path_file_mark(g_final, NULL) == -1);
    return 0;
}

typedef struct {
    const char* name;
    int (*run)(void);
} replace_case;

static const replace_case k_cases[] = {
    {"in_place", case_in_place},
    {"failed", case_failed},
#if DSD_PLATFORM_WIN_NATIVE
    {"open_elsewhere", case_open_elsewhere},
#else
    {"unsynced", case_unsynced}, {"denied", case_denied}, {"other_volume", case_other_volume},
#endif
    {"objects", case_objects},
};

int
main(int argc, char** argv) {
    for (size_t i = 0; argc == 2 && i < sizeof k_cases / sizeof k_cases[0]; i++) {
        if (strcmp(argv[1], k_cases[i].name) != 0) {
            continue;
        }
        assert(dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsd_neo_replace") != NULL);
        assert(dsd_test_path_join(g_temp, sizeof g_temp, g_dir, "temp") == 0);
        assert(dsd_test_path_join(g_final, sizeof g_final, g_dir, "final") == 0);
        const int rc = k_cases[i].run();
        static const char* const k_left[] = {"temp", "final", NULL};
        assert(dsd_test_remove_temp_dir(g_dir, k_left) == 0);
        return rc;
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}
