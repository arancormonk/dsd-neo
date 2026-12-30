// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_folder.h"

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/private_dir.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "file_system_probe.h"
#include "managed_folder.h"
#include "managed_lock_seam.h"
#include "test_support.h"

#undef dsd_file_lock_take
dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);

/* What managed_share.c calls for dsd_private_dir() in this test (tests/CMakeLists.txt). */
#undef dsd_private_dir
int dsd_private_dir(const char* path);

#undef dsd_path_same_file
#undef dsd_read
#undef dsd_realtime_mono_ns
#undef dsd_sleep_ns
int dsd_path_same_file(const char* a, const char* b, int* same);
ssize_t dsd_read(int fd, void* buf, size_t count);
uint64_t dsd_realtime_mono_ns(void);

static int g_same_file_fails;
static int g_failing_read;
static uint64_t g_stopped_at; /* 0 while the clock goes */
static uint64_t g_slept;
static int g_sleeps;
static int g_private_answer;
static int g_broken_locks;
static int g_waits;

dsd_file_lock_status
test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    g_waits += deadline_ns != 0U ? 1 : 0;
    if (g_broken_locks != 0) {
        *out = NULL;
        errno = g_broken_locks == 1 ? ENOTSUP : EACCES;
        return g_broken_locks == 1 ? DSD_FILE_LOCK_UNSUPPORTED : DSD_FILE_LOCK_FAILED;
    }
    return dsd_file_lock_take(path, shared, deadline_ns, out);
}

int
test_path_same_file(const char* a, const char* b, int* same) {
    if (g_same_file_fails) {
        errno = EACCES;
        return -1;
    }
    return dsd_path_same_file(a, b, same);
}

void
library_folder_fail_same_file(int on) {
    g_same_file_fails = on;
}

ssize_t
test_read(int fd, void* buf, size_t count) {
    if (g_failing_read > 0) {
        g_failing_read--;
        if (g_failing_read == 0) {
            errno = EIO;
            return -1;
        }
    }
    return dsd_read(fd, buf, count);
}

void
library_folder_fail_read(int nth) {
    g_failing_read = nth;
}

uint64_t
test_mono_ns(void) {
    return g_stopped_at != 0U ? g_stopped_at + g_slept : dsd_realtime_mono_ns();
}

void
test_sleep_ns(uint64_t ns) {
    g_slept += ns;
    g_sleeps++;
}

void
library_folder_stop_clock(int on) {
    g_stopped_at = on ? dsd_realtime_mono_ns() : 0U;
    g_slept = 0U;
    g_sleeps = 0;
}

int
library_folder_sleeps(uint64_t* total_ns) {
    *total_ns = g_slept;
    return g_sleeps;
}

int
test_private_dir(const char* path) {
    const int rc = dsd_private_dir(path); /* which also makes it */
    if (g_private_answer != 0) {
        errno = EPERM;
        return g_private_answer;
    }
    return rc;
}

void
library_folder_private_answer(int rc) {
    g_private_answer = rc;
}

void
library_folder_make(const char* prefix) {
    managed_folder_make(prefix);
}

void
library_folder_in(const char* temporary) {
    managed_folder_in(temporary);
}

void
library_folder_wipe(void) {
    managed_folder_wipe();
}

void
library_folder_empty(const char* path) {
    managed_folder_empty(path);
}

const char*
library_folder_marks(void) {
    return g_marks;
}

const char*
library_folder_config(void) {
    return g_dir;
}

int
library_folder_has_locks(void) {
    return dsd_test_fs_has_locks(g_marks);
}

int
library_folder_keeps_modes(void) {
#if DSD_PLATFORM_WIN_NATIVE
    return 0;
#else
    return dsd_test_fs_keeps_modes(library_folder_marks());
#endif
}

int
library_folder_link(const char* target, const char* name) {
    return dsd_test_make_link(target, name, 1);
}

void
library_folder_await_slots(void) {
    const uint64_t limit_ns = dsd_realtime_mono_ns() + UINT64_C(60000000000);
    for (int number = 1; number <= 2; number++) {
        char path[DSD_TEST_PATH_MAX];
        dsd_file_lock* lock = NULL;
        DSD_SNPRINTF(path, sizeof path, "%s/library.sessions/%02d.lock", library_folder_config(), number);
        assert(dsd_file_lock_take(path, 0, limit_ns, &lock) == DSD_FILE_LOCK_OK);
        dsd_file_lock_release(lock);
    }
}

int
library_folder_not_checked(const char* what) {
    return dsd_test_not_checked(what);
}

void
library_folder_break_locks(int how) {
    g_broken_locks = how;
}

int
library_folder_waits(void) {
    return g_waits;
}
