// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "recording_tidy_host.h"

#include <assert.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#if DSD_PLATFORM_WIN_NATIVE
#include <dsd-neo/platform/file_lock.h>
#include <stdlib.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#endif

#undef dsd_fopen_existing_regular_file
#undef dsd_remove_file
#undef dsd_path_object
#undef dsd_path_type_nofollow
#undef dsd_path_file_mark
#undef dsd_dir_list_all
#undef dsd_realtime_mono_ns
FILE* dsd_fopen_existing_regular_file(const char* path, const char* mode);
int dsd_remove_file(const char* path);
int dsd_path_object(const char* path, dsd_file_object_t* out);
int dsd_path_type_nofollow(const char* path, dsd_path_type* out_type);
int dsd_path_file_mark(const char* path, dsd_file_mark_t* out);
int dsd_dir_list_all(const char* dir, dsd_dir_list_cb cb, void* user);
uint64_t dsd_realtime_mono_ns(void);

/* A step that fails for some paths. */
typedef struct {
    char end[256];
    int error;
} failing;

static failing g_open;
static failing g_remove;
static failing g_object;
static failing g_kind;
static failing g_type;
static failing g_mark;
static failing g_list;
static failing g_hooked;
static void (*g_before_open)(void);
static int (*g_uploads)(const char* path);
static int64_t g_later_ms;

void
tidy_host_share(const char* config) {
    assert(dsd_managed_share(config, "terminal program") == DSD_MANAGED_SHARED);
}

/* As managed_folder_leave(): a session's end lets the slot go when the lock between the programs is busy. */
void
tidy_host_leave(const char* config) {
#if DSD_PLATFORM_WIN_NATIVE
    if (dsd_managed_is_shared()) {
        char path[2048];
        dsd_file_lock* lock = NULL;
        host_before_lock(NULL);
        host_fail_locks(0); /* a case can end with locks that fail, and the slot is given back with one */
        DSD_SNPRINTF(path, sizeof path, "%s/library.lock", config);
        assert(dsd_file_lock_take(path, 0, 0U, &lock) == DSD_FILE_LOCK_OK || lock == NULL);
        dsd_managed_session_begin();
        dsd_managed_session_end();
        dsd_file_lock_release(lock);
    }
#else
    (void)config;
#endif
}

void
tidy_host_set_time(const char* path, int64_t seconds) {
#if DSD_PLATFORM_WIN_NATIVE
    wchar_t* wide = NULL;
    assert(dsd_win32_path_wide(path, &wide) == 1);
    HANDLE h = CreateFileW(wide, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wide);
    assert(h != INVALID_HANDLE_VALUE);
    const uint64_t ticks = (uint64_t)(seconds + INT64_C(11644473600)) * UINT64_C(10000000);
    FILETIME when;
    when.dwLowDateTime = (DWORD)(ticks & UINT32_MAX);
    when.dwHighDateTime = (DWORD)(ticks >> 32);
    const int ok = SetFileTime(h, NULL, NULL, &when) != 0;
    assert(CloseHandle(h) && ok);
#else
    struct timespec times[2];
    DSD_MEMSET(times, 0, sizeof times);
    times[0].tv_sec = (time_t)seconds;
    times[1].tv_sec = (time_t)seconds;
    assert(utimensat(AT_FDCWD, path, times, 0) == 0);
#endif
}

static void
set_failing(failing* which, const char* end, int error) {
    DSD_SNPRINTF(which->end, sizeof which->end, "%s", end != NULL ? end : "");
    which->error = error;
}

/* Whether @p which is to fail for @p path, with errno set then. */
static int
fails(const failing* which, const char* path) {
    const size_t length = strlen(which->end);
    const size_t size = strlen(path);
    if (length == 0U || size < length || strcmp(path + (size - length), which->end) != 0) {
        return 0;
    }
    errno = which->error;
    return 1;
}

void
tidy_host_fail_open(const char* end, int error) {
    set_failing(&g_open, end, error);
}

void
tidy_host_before_open(const char* end, void (*hook)(void)) {
    set_failing(&g_hooked, end, 0);
    g_before_open = hook;
}

void
tidy_host_fail_remove(const char* end, int error) {
    set_failing(&g_remove, end, error);
}

void
tidy_host_fail_object(const char* end, int error) {
    set_failing(&g_object, end, error);
}

void
tidy_host_other_kind(const char* end) {
    set_failing(&g_kind, end, 0);
}

void
tidy_host_fail_type(const char* end, int error) {
    set_failing(&g_type, end, error);
}

void
tidy_host_fail_mark(const char* end, int error) {
    set_failing(&g_mark, end, error);
}

void
tidy_host_fail_list(const char* end, int error) {
    set_failing(&g_list, end, error);
}

void
tidy_host_uploads(int (*holds)(const char* path)) {
    g_uploads = holds;
}

void
tidy_host_later(int64_t ms) {
    g_later_ms = ms;
}

FILE*
test_open(const char* path, const char* mode) {
    if (g_before_open != NULL && fails(&g_hooked, path)) {
        void (*const hook)(void) = g_before_open;
        g_before_open = NULL;
        hook();
    }
    return fails(&g_open, path) ? NULL : dsd_fopen_existing_regular_file(path, mode);
}

int
test_remove(const char* path) {
    return fails(&g_remove, path) ? -1 : dsd_remove_file(path);
}

int
test_path_object(const char* path, dsd_file_object_t* out) {
    if (fails(&g_object, path)) {
        return -1;
    }
    const int rc = dsd_path_object(path, out);
    if (rc == 0 && fails(&g_kind, path)) {
        out->kind = out->kind == 1 ? 2 : 1;
    }
    return rc;
}

int
test_path_type(const char* path, dsd_path_type* out_type) {
    return fails(&g_type, path) ? -1 : dsd_path_type_nofollow(path, out_type);
}

int
test_path_mark(const char* path, dsd_file_mark_t* out) {
    return fails(&g_mark, path) ? -1 : dsd_path_file_mark(path, out);
}

int
test_list_all(const char* dir, dsd_dir_list_cb cb, void* user) {
    const int rc = dsd_dir_list_all(dir, cb, user);
    return fails(&g_list, dir) ? -1 : rc;
}

int
test_upload_holds(const char* path) {
    return g_uploads != NULL ? g_uploads(path) : 0;
}

/* An hour ahead of the real one while it stands still: what the code under test waits for has to come before it gives
   up, however slow the machine is. */
uint64_t
test_mono_ns(void) {
    static uint64_t start_ns;
    if (g_later_ms < 0) {
        return dsd_realtime_mono_ns();
    }
    if (start_ns == 0U) {
        start_ns = dsd_realtime_mono_ns() + UINT64_C(3600000000000);
    }
    return start_ns + ((uint64_t)g_later_ms * 1000000U);
}
