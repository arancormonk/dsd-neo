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
#include <string.h>
#include <sys/types.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "file_system_probe.h"
#include "managed_folder.h"
#include "managed_lock_seam.h"
#include "test_env.h"
#include "test_support.h"

#undef dsd_file_lock_take
#undef dsd_file_lock_release
dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);
void dsd_file_lock_release(dsd_file_lock* lock);
void test_lock_release(dsd_file_lock* lock);

/* What managed_share.c calls for dsd_private_dir() in this test (tests/CMakeLists.txt). */
#undef dsd_private_dir
#undef dsd_private_dir_there
int dsd_private_dir(const char* path);
int dsd_private_dir_there(const char* path);

#undef dsd_read
#undef dsd_realtime_mono_ns
#undef dsd_sleep_ns
ssize_t dsd_read(int fd, void* buf, size_t count);
uint64_t dsd_realtime_mono_ns(void);
void dsd_sleep_ns(uint64_t ns);

static int g_failing_read;
static uint64_t g_stopped_at; /* 0 while the clock goes */
static uint64_t g_slept;
static int g_sleeps;
static int g_private_answer;
static int g_broken_locks;
static int g_waits;
static uint64_t g_longest_wait; /* 0 for any */
static uint64_t g_takeover_wait;
static int g_resolved;
static char g_failing_object[64];
static char g_absent[64];
static void (*g_then)(void);
static int g_holds;
static uint64_t g_first_deadline;
static int g_other_deadlines;
static int g_deadlines;
static const dsd_file_lock* g_alone; /* the lock between the programs, not shared */
static uint64_t g_alone_since;
static uint64_t g_held_ns;

static void (*g_before_check)(void);
static void (*g_before_lock)(void);

/* What is to happen once at @p at. */
static void
happens(void (**at)(void)) {
    void (*const then)(void) = *at;
    *at = NULL;
    if (then != NULL) {
        then();
    }
}

void
library_folder_limit_waits(unsigned ms) {
    g_longest_wait = UINT64_C(1000000) * ms;
}

uint64_t
library_folder_takeover_wait_ns(void) {
    return g_takeover_wait;
}

void
library_folder_before_check(void (*then)(void)) {
    g_before_check = then;
}

void
library_folder_before_lock(void (*then)(void)) {
    g_before_lock = then;
}

static int
ends_in(const char* path, const char* end) {
    const size_t len = strlen(path);
    const size_t n = strlen(end);
    return n > 0U && len >= n && strcmp(path + len - n, end) == 0;
}

static void (*g_before_takeover_wait)(void);
static uint64_t g_takeover_end;
static char g_failing_look[64];
static int g_looks_left;
static int g_no_moves;

void
library_folder_before_takeover_wait(void (*then)(void)) {
    g_before_takeover_wait = then;
}

int
library_folder_one_end(void) {
    return g_takeover_end != 0U && g_takeover_end == g_first_deadline;
}

void
library_folder_fail_look(const char* end, int after) {
    DSD_SNPRINTF(g_failing_look, sizeof g_failing_look, "%s", end);
    g_looks_left = after;
}

static char g_answered_look[64];
static int (*g_answer)(int nth);
static int g_looks;

void
library_folder_answer_looks(const char* end, int (*answer)(int nth)) {
    DSD_SNPRINTF(g_answered_look, sizeof g_answered_look, "%s", end);
    g_answer = answer;
    g_looks = 0;
}

/* What the look at @p path gives: 1 for what is there. */
static int
look_gives(const char* path) {
    int gives = 1;
    if (g_answer != NULL && ends_in(path, g_answered_look)) {
        gives = g_answer(++g_looks);
    } else if (ends_in(path, g_failing_look) && g_looks_left-- <= 0) {
        g_looks_left = 0;
        gives = -1;
    }
    errno = gives < 0 ? EACCES : errno;
    return gives;
}

int
test_path_exists(const char* path) {
    const int gives = look_gives(path);
    return gives == 1 ? dsd_path_exists_nofollow(path) : gives;
}

static char g_given_away[1024];

void
library_folder_give_away(const char* path) {
    DSD_SNPRINTF(g_given_away, sizeof g_given_away, "%s", path);
}

static char g_owner_hidden[1024];

void
library_folder_hide_owner(const char* path) {
    DSD_SNPRINTF(g_owner_hidden, sizeof g_owner_hidden, "%s", path);
}

int
test_path_is_own(const char* path) {
    const int own = dsd_path_is_own(path);
    const size_t hidden = strlen(g_owner_hidden);
    if (own >= 0 && hidden > 0U && strncmp(path, g_owner_hidden, hidden) == 0) {
        errno = EIO;
        return -1;
    }
    const size_t len = strlen(g_given_away);
    return own == 1 && len > 0U && strncmp(path, g_given_away, len) == 0 ? 0 : own;
}

int
test_path_type(const char* path, dsd_path_type* out_type) {
    const int gives = look_gives(path);
    return gives == 1 ? dsd_path_type_nofollow(path, out_type) : gives;
}

void
library_folder_lie_about_moves(int on) {
    g_no_moves = on;
}

int
test_move_to_free(const char* from, const char* to, dsd_path_type type) {
    return g_no_moves ? 0 : dsd_move_to_free(from, to, type);
}

int
test_path_object(const char* path, dsd_file_object_t* out) {
    if (ends_in(path, g_failing_object)) {
        DSD_MEMSET(out, 0, sizeof *out);
        errno = EACCES;
        return -1;
    }
    const int rc = dsd_path_object(path, out);
    if (rc != 0 && ends_in(path, g_absent)) {
        void (*const then)(void) = g_then;
        const int error = errno;
        library_folder_after_absence("", NULL);
        then();
        errno = error;
    }
    return rc;
}

void
library_folder_after_absence(const char* end, void (*then)(void)) {
    DSD_SNPRINTF(g_absent, sizeof g_absent, "%s", end);
    g_then = then;
}

int
test_path_canonical(const char* path, char* out, size_t out_size) {
    g_resolved++;
    return dsd_path_canonical(path, out, out_size);
}

int
library_folder_resolved(void) {
    return g_resolved;
}

void
library_folder_fail_object(const char* end) {
    DSD_SNPRINTF(g_failing_object, sizeof g_failing_object, "%s", end);
}

void
test_lock_release(dsd_file_lock* lock) {
    if (lock != NULL && lock == g_alone) {
        g_held_ns = dsd_realtime_mono_ns() - g_alone_since;
        g_holds++;
        g_alone = NULL;
    }
    dsd_file_lock_release(lock);
}

uint64_t
library_folder_held_ns(void) {
    return g_held_ns;
}

int
library_folder_holds(void) {
    return g_holds;
}

void
library_folder_forget_waits(void) {
    g_first_deadline = 0U;
    g_other_deadlines = 0;
    g_deadlines = 0;
}

int
library_folder_waited_once(void) {
    return g_deadlines > 1 && g_other_deadlines == 0;
}

dsd_file_lock_status
test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    g_waits += deadline_ns != 0U ? 1 : 0;
    if (ends_in(path, "library.lock")) {
        happens(&g_before_lock);
    }
    if (deadline_ns != 0U && ends_in(path, "library.lock")) {
        g_first_deadline = g_first_deadline != 0U ? g_first_deadline : deadline_ns;
        g_other_deadlines += deadline_ns != g_first_deadline ? 1 : 0;
        g_deadlines++;
    }
    if (g_broken_locks != 0) {
        *out = NULL;
        static const int k_errors[] = {0, ENOTSUP, EIO, EACCES, ENOSPC};
        errno = k_errors[g_broken_locks];
        return g_broken_locks == 1 ? DSD_FILE_LOCK_UNSUPPORTED : DSD_FILE_LOCK_FAILED;
    }
    if (deadline_ns != 0U && ends_in(path, "library.takeover.lock")) {
        g_takeover_wait = deadline_ns - test_mono_ns();
        g_takeover_end = deadline_ns;
        happens(&g_before_takeover_wait);
    }
    const uint64_t latest = dsd_realtime_mono_ns() + g_longest_wait;
    const dsd_file_lock_status status =
        dsd_file_lock_take(path, shared, g_longest_wait != 0U && deadline_ns > latest ? latest : deadline_ns, out);
    if (status == DSD_FILE_LOCK_OK && !shared && ends_in(path, "library.lock")) {
        g_alone = *out;
        g_alone_since = dsd_realtime_mono_ns();
    }
    return status;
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

static int64_t g_free_bytes = -1;

static int64_t g_later = 0;

void
library_folder_later(int64_t seconds) {
    g_later = seconds;
}

time_t
test_time(void) {
    return (time_t)(dsd_realtime_time() + g_later);
}

int64_t
test_path_free_bytes(const char* path) {
    return g_free_bytes >= 0 ? g_free_bytes : dsd_path_free_bytes(path);
}

void
library_folder_free_bytes(int64_t bytes) {
    g_free_bytes = bytes;
}

uint64_t
test_mono_ns(void) {
    return g_stopped_at != 0U ? g_stopped_at + g_slept : dsd_realtime_mono_ns();
}

/* The steps of a sync can fail all the same (FileStep::Sync, DSD_APP_IMPORT_STEP_SYNC). */
int
test_fsync(int fd) {
    (void)fd;
    return 0;
}

void
test_fsync_parent_dir(const char* path) {
    (void)path;
}

int
test_sync_tree(const char* path) {
    (void)path;
    return 0;
}

void
test_sleep_ns(uint64_t ns) {
    if (g_stopped_at == 0U) {
        dsd_sleep_ns(ns);
        return;
    }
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

/* The answer @p rc, or the one that the test gives instead. */
static int
private_answer(int rc) {
    if (g_private_answer != 0) {
        errno = EPERM;
        return g_private_answer;
    }
    return rc;
}

int
test_private_dir(const char* path) {
    return private_answer(dsd_private_dir(path)); /* which also makes it */
}

int
test_private_dir_there(const char* path) {
    happens(&g_before_check);
    return private_answer(dsd_private_dir_there(path));
}

void
library_folder_private_answer(int rc) {
    g_private_answer = rc;
}

/* "~" is the temporary folder: a path in it can be written so that nothing in its name is expanded. */
static void
set_home(void) {
    assert(dsd_test_setenv("HOME", g_marks, 1) == 0 && dsd_test_setenv("USERPROFILE", g_marks, 1) == 0);
}

void
library_folder_make(const char* prefix) {
    managed_folder_make(prefix);
    set_home();
}

void
library_folder_in(const char* temporary) {
    managed_folder_in(temporary);
    set_home();
}

void
library_folder_leave(void) {
    managed_folder_leave();
}

void
library_folder_leave_by(const char* library_lock) {
    managed_folder_leave_by(library_lock);
}

void
library_folder_wipe(void) {
    /* The data folder, and the config folders of others. */
    static const char* const k_beside[] = {"data", "data-away", "other", "third"};
    for (size_t i = 0; i < sizeof k_beside / sizeof k_beside[0]; i++) {
        char path[DSD_TEST_PATH_MAX];
        assert(dsd_test_path_join(path, sizeof path, g_marks, k_beside[i]) == 0);
        (void)dsd_remove_tree(path);
    }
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
library_folder_read_only(const char* path, int on) {
#if DSD_PLATFORM_WIN_NATIVE
    (void)path;
    (void)on;
    return 0;
#else
    const int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(fd >= 0 && fchmod(fd, on ? 0500 : 0700) == 0);
    const int is_writable = on && dsd_test_fs_takes_files(path);
    assert(!is_writable || fchmod(fd, 0700) == 0);
    assert(close(fd) == 0);
    return on && !is_writable;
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
