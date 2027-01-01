// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "recording_folder_host.h"

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "file_system_probe.h"
#include "test_support.h"

#if DSD_PLATFORM_WIN_NATIVE
#include <windows.h>
#else
#include <dirent.h>
#endif

#undef dsd_file_lock_take
#undef dsd_mkdir
dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);
int dsd_mkdir(const char* path, int mode);

enum { PATH_SIZE = 2048 };

static char g_dir[DSD_TEST_PATH_MAX];
static int g_lock_error;
static int g_mkdir_nth;
static int g_mkdir_error;
static int g_mkdirs;
static int g_waits;
static uint64_t g_longest_pairing_wait;
static void (*g_before_mkdir)(void);
static void (*g_before_lock)(void);

void
host_make(void) {
    assert(dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsd_neo_recording_folder") != NULL);
}

void
host_in(const char* temporary) {
    DSD_SNPRINTF(g_dir, sizeof g_dir, "%s", temporary);
}

const char*
host_dir(void) {
    return g_dir;
}

typedef struct {
    char names[64][256];
    size_t count;
} entry_list;

/* Some of what is in @p dir, links included, which the functions of the program leave out. */
static void
list_entries(const char* dir, entry_list* out) {
    out->count = 0;
#if DSD_PLATFORM_WIN_NATIVE
    char pattern[PATH_SIZE];
    DSD_SNPRINTF(pattern, sizeof pattern, "%s/*", dir);
    wchar_t* wide = NULL;
    assert(dsd_win32_path_wide(pattern, &wide) == 1);
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW(wide, &data);
    free(wide);
    assert(handle != INVALID_HANDLE_VALUE);
    do {
        char* name = out->names[out->count];
        assert(WideCharToMultiByte(CP_UTF8, 0, data.cFileName, -1, name, (int)sizeof out->names[0], NULL, NULL) > 0);
        out->count += strcmp(name, ".") != 0 && strcmp(name, "..") != 0 ? 1U : 0U;
    } while (out->count < 64U && FindNextFileW(handle, &data));
    assert(FindClose(handle));
#else
    DIR* listed = opendir(dir);
    assert(listed != NULL);
    const struct dirent* entry = NULL;
    while (out->count < 64U && (entry = readdir(listed)) != NULL) {
        DSD_SNPRINTF(out->names[out->count], sizeof out->names[0], "%s", entry->d_name);
        out->count += strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0 ? 1U : 0U;
    }
    assert(closedir(listed) == 0);
#endif
}

/* Windows removes no file that a program has open, and one that was killed may have it for a moment longer. */
static void
remove_one(const char* path, int (*removes)(const char* path)) {
    const uint64_t start_ms = dsd_realtime_mono_ms();
    while (removes(path) != 0) {
        if (dsd_realtime_mono_ms() - start_ms > 30000U) {
            DSD_FPRINTF(stderr, "%s cannot be removed: %s\n", path, strerror(errno));
            abort();
        }
        dsd_sleep_ms(5);
    }
}

void
host_remove(const char* path) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (dsd_path_type_nofollow(path, &type) != 1) {
        return;
    }
    if (type == DSD_PATH_TYPE_LINK) {
        assert(dsd_remove_file(path) == 0 || dsd_rmdir(path) == 0);
        return;
    }
    if (type != DSD_PATH_TYPE_DIR) {
        remove_one(path, dsd_remove_file);
        return;
    }
    entry_list* entries = (entry_list*)calloc(1, sizeof *entries);
    assert(entries != NULL);
    for (list_entries(path, entries); entries->count > 0U; list_entries(path, entries)) {
        for (size_t i = 0; i < entries->count; i++) {
            char inside[PATH_SIZE];
            const int n = DSD_SNPRINTF(inside, sizeof inside, "%s/%s", path, entries->names[i]);
            assert(n > 0 && (size_t)n < sizeof inside);
            host_remove(inside);
        }
    }
    free(entries);
    remove_one(path, dsd_rmdir);
}

int
host_has_locks(void) {
    return dsd_test_fs_has_locks(g_dir);
}

int
host_link(const char* target, const char* name, int folder) {
    return dsd_test_make_link(target, name, folder);
}

int
host_not_checked(const char* what) {
    return dsd_test_not_checked(what);
}

void
host_fail_locks(int error) {
    g_lock_error = error;
}

void
host_fail_mkdir(int nth, int error) {
    g_mkdirs = 0;
    g_mkdir_nth = nth;
    g_mkdir_error = error;
}

int
host_waits(void) {
    return g_waits;
}

uint64_t
host_longest_pairing_wait_ns(void) {
    return g_longest_pairing_wait;
}

int
host_mkdirs(void) {
    return g_mkdirs;
}

void
host_before_mkdir(void (*hook)(void)) {
    g_before_mkdir = hook;
}

void
host_before_lock(void (*hook)(void)) {
    g_before_lock = hook;
}

/* Calls the hook in @p at, which is none from then on. Several threads may come here while there is none. */
static void
hook_once(void (**at)(void)) {
    void (*const hook)(void) = *at;
    if (hook != NULL) {
        *at = NULL;
        hook();
    }
}

dsd_file_lock_status
test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    const int is_pairing = strstr(path, "shared-with.lock") != NULL;
    if (!is_pairing) {
        hook_once(&g_before_lock);
    }
    if (g_mkdir_nth != 0 && deadline_ns != 0U) {
        g_waits++;
    }
    if (deadline_ns != 0U && is_pairing) {
        const uint64_t now = dsd_realtime_mono_ns();
        const uint64_t wait = deadline_ns > now ? deadline_ns - now : 0U;
        g_longest_pairing_wait = wait > g_longest_pairing_wait ? wait : g_longest_pairing_wait;
    }
    const dsd_file_lock_status status = dsd_file_lock_take(path, shared, deadline_ns, out);
    if (g_lock_error == 0 || status != DSD_FILE_LOCK_OK) {
        return status;
    }
    dsd_file_lock_release(*out); /* the file stays, as where only the lock itself fails */
    *out = NULL;
    errno = g_lock_error;
    return g_lock_error == ENOTSUP ? DSD_FILE_LOCK_UNSUPPORTED : DSD_FILE_LOCK_FAILED;
}

int
test_mkdir(const char* path, int mode) {
    hook_once(&g_before_mkdir);
    if (g_mkdir_nth != 0) {
        g_mkdirs++;
        if (g_mkdirs == g_mkdir_nth) {
            errno = g_mkdir_error;
            return -1;
        }
    }
    return dsd_mkdir(path, mode);
}
