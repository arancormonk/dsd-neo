// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Answers a system rarely gives, put into its place at the link (GNU ld --wrap): what the file lock makes of a flock()
 * that is not supported or fails, of a name that goes to another file between the open and the lock, how often it
 * tries and when it stops, and whether it keeps a lock it gives nobody; what a private folder is on FAT, where a mode
 * does not take, and where its owner changes; and a folder that cannot be synced after a rename. No path leaves a descriptor open. Ends with 77, which CTest reports as skipped, when the file system could not
 * show all of it.
 */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/private_dir.h>
#include <dsd-neo/platform/timing.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <unistd.h>

#include "file_system_probe.h"
#include "test_platform_shared_file_seams.h"
#include "test_support.h"

static char g_dir[DSD_TEST_PATH_MAX];
static char g_lock[DSD_TEST_PATH_MAX];

static int g_result; /* DSD_TEST_NOT_CHECKED once something could not be */

static int g_flock_calls;
static int g_flock_errno;    /* what the next g_flock_failures calls fail with */
static int g_flock_failures; /* how many */
static int g_flock_replaces; /* before how many calls the lock file is replaced by another one */
static unsigned long g_fs_type;
static int g_fchmod_calls;
static int g_fchmod_ignored;    /* the call succeeds and does nothing */
static int g_fchmod_gives_away; /* the folder is somebody else's after the call */
static int g_fsync_errno;
static int g_other_user;         /* this process runs as somebody else */
static uint64_t g_clock_ns;      /* the time when it is not 0; it stands still but for sleeps */
static uint64_t g_sleep_ns;      /* how long a sleep takes then, whatever was asked for */
static int g_name_check_fails;   /* the next look at the lock file's name fails */
static int g_name_check_differs; /* or finds another file */
static int g_shared_fd = -1;     /* the descriptor of that lock as a child made by fork() at that moment has it */

static void
replace_lock_file(void) {
    assert(unlink(g_lock) == 0);
    FILE* fp = dsd_fopen_private(g_lock, "wb");
    assert(fp != NULL && fclose(fp) == 0);
}

int
seam_flock(int fd, int op) {
    if ((op & LOCK_UN) != 0) {
        return real_flock(fd, op);
    }
    g_flock_calls++;
    if (g_flock_failures > 0) {
        g_flock_failures--;
        errno = g_flock_errno;
        return -1;
    }
    if (g_flock_replaces > 0) {
        g_flock_replaces--;
        replace_lock_file();
    }
    return real_flock(fd, op);
}

int
seam_fchmod(int fd, mode_t mode) {
    g_fchmod_calls++;
    g_other_user = g_fchmod_gives_away;
    return g_fchmod_ignored ? 0 : real_fchmod(fd, mode);
}

int
seam_fsync(int fd) {
    if (g_fsync_errno != 0) {
        errno = g_fsync_errno;
        return -1;
    }
    return real_fsync(fd);
}

uid_t
seam_geteuid(void) {
    return g_other_user ? real_geteuid() + 1U : real_geteuid();
}

int
seam_fstatfs(int fd, struct statfs* out) {
    (void)fd;
    DSD_MEMSET(out, 0, sizeof *out);
    out->f_type = (__typeof__(out->f_type))g_fs_type;
    return 0;
}

int
seam_fstatfs64(int fd, struct statfs* out) {
    return seam_fstatfs(fd, out);
}

uint64_t
seam_monotonic_ns(void) {
    return g_clock_ns != 0 ? g_clock_ns : real_monotonic_ns();
}

void
seam_sleep_ns(uint64_t ns) {
    if (g_clock_ns != 0) {
        g_clock_ns += g_sleep_ns;
    } else {
        real_sleep_ns(ns);
    }
}

int
seam_fd_is_at_path(int fd, const char* path) {
    if (!g_name_check_fails && !g_name_check_differs) {
        return real_fd_is_at_path(fd, path);
    }
    const int answer = g_name_check_fails ? -1 : 0;
    g_name_check_fails = 0;
    g_name_check_differs = 0;
    g_shared_fd = dup(fd);
    assert(g_shared_fd >= 0);
    errno = EIO;
    return answer;
}

/* The number the next descriptor gets: the same before and after whatever closes all it opened. */
static int
next_descriptor(void) {
    const int fd = dup(STDERR_FILENO);
    assert(fd >= 0 && close(fd) == 0);
    return fd;
}

static uint64_t
far_deadline(void) {
    return dsd_time_monotonic_ns() + 60000000000ULL;
}

static dsd_file_lock_status
take(uint64_t deadline_ns, dsd_file_lock** out) {
    g_flock_calls = 0;
    return dsd_file_lock_take(g_lock, 0, deadline_ns, out);
}

/* A flock() that fails with @p err answers @p expected after a single try, though there is time for more. */
static void
expect_flock_failure(int err, dsd_file_lock_status expected) {
    dsd_file_lock* lock = NULL;
    g_flock_errno = err;
    g_flock_failures = 1;
    assert(take(far_deadline(), &lock) == expected);
    assert(errno == err && lock == NULL && g_flock_calls == 1);
}

static void
test_lock_answers(void) {
    const int free_fd = next_descriptor();
    expect_flock_failure(ENOTSUP, DSD_FILE_LOCK_UNSUPPORTED);
    expect_flock_failure(ENOLCK, DSD_FILE_LOCK_UNSUPPORTED); /* a network file system without a lock service */
    expect_flock_failure(EOPNOTSUPP, DSD_FILE_LOCK_UNSUPPORTED);
    expect_flock_failure(ENOSYS, DSD_FILE_LOCK_UNSUPPORTED);
    expect_flock_failure(EIO, DSD_FILE_LOCK_FAILED);

    dsd_file_lock* lock = NULL;
    g_flock_errno = EINTR; /* a signal is no answer */
    g_flock_failures = 2;
    assert(take(0, &lock) == DSD_FILE_LOCK_OK && g_flock_calls == 3);
    dsd_file_lock_release(lock);
    g_flock_errno = EWOULDBLOCK; /* held three times over, then free */
    g_flock_failures = 3;
    assert(take(far_deadline(), &lock) == DSD_FILE_LOCK_OK && g_flock_calls == 4);
    dsd_file_lock_release(lock);
    g_flock_failures = 1;
    assert(take(0, &lock) == DSD_FILE_LOCK_BUSY && g_flock_calls == 1);
    assert(next_descriptor() == free_fd);
}

static void
test_lock_name_goes_away(void) {
    const int free_fd = next_descriptor();
    dsd_file_lock* lock = NULL;
    dsd_file_lock* second = NULL;
    g_flock_replaces = 1;
    assert(take(0, &lock) == DSD_FILE_LOCK_OK);
    assert(g_flock_calls == 2);
    assert(take(0, &second) == DSD_FILE_LOCK_BUSY); /* it is on the file the next one opens */
    dsd_file_lock_release(lock);
    g_flock_replaces = 1000; /* every time: one try comes to an end */
    assert(take(0, &lock) == DSD_FILE_LOCK_BUSY && lock == NULL);
    g_flock_replaces = 0;
    assert(next_descriptor() == free_fd);
    assert(unlink(g_lock) == 0);
}

/* A holder that lets go only after the time was up, while the waiter slept: the lock was busy all the time allowed. */
static void
test_deadline_in_sleep(void) {
    dsd_file_lock* lock = NULL;
    g_flock_errno = EWOULDBLOCK;
    g_clock_ns = 1000000ULL;
    g_sleep_ns = 20000000ULL;
    g_flock_failures = 1;
    assert(take(g_clock_ns + 10000000ULL, &lock) == DSD_FILE_LOCK_BUSY && g_flock_calls == 1);
    assert(take(g_clock_ns, &lock) == DSD_FILE_LOCK_OK); /* the first try is made in any case */
    dsd_file_lock_release(lock);
    g_sleep_ns = 4000000ULL; /* two short sleeps, and the time is not up yet */
    g_flock_failures = 2;
    assert(take(g_clock_ns + 10000000ULL, &lock) == DSD_FILE_LOCK_OK && g_flock_calls == 3);
    dsd_file_lock_release(lock);
    g_clock_ns = 0;
}

/* A lock that is given up inside the call is free at once, though a child of this process has its descriptor. */
static void
test_lock_thrown_away(void) {
    const int free_fd = next_descriptor();
    dsd_file_lock* lock = NULL;
    g_name_check_fails = 1;
    assert(take(0, &lock) == DSD_FILE_LOCK_FAILED && errno == EIO && lock == NULL);
    assert(take(0, &lock) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(lock);
    assert(close(g_shared_fd) == 0);
    g_name_check_differs = 1;
    assert(take(0, &lock) == DSD_FILE_LOCK_OK && g_flock_calls == 2);
    dsd_file_lock_release(lock);
    assert(close(g_shared_fd) == 0);
    assert(next_descriptor() == free_fd);
}

static unsigned
mode_of(const char* path) {
    struct stat st;
    const int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    assert(fd >= 0 && fstat(fd, &st) == 0 && close(fd) == 0);
    return (unsigned)(st.st_mode & 0777);
}

/* Let everybody into the folder @p path, behind the seam's back. */
static void
open_to_all(const char* path) {
    const int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    assert(fd >= 0 && real_fchmod(fd, 0755) == 0 && close(fd) == 0);
}

/* FAT and exFAT: there is nothing to set, and nothing is. */
static void
expect_no_permissions(const char* home, unsigned long fs_type) {
    g_fs_type = fs_type;
    g_fchmod_calls = 0;
    assert(dsd_private_dir(home) == 1);
    assert(mode_of(home) == 0755 && g_fchmod_calls == 0);
    g_fs_type = 0;
}

static void
test_private_folder(void) {
    char home[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(home, sizeof home, g_dir, "home") == 0);
    if (!dsd_test_fs_keeps_modes(g_dir)) {
        g_result = dsd_test_not_checked("private folders: this file system keeps no modes");
        return;
    }
    assert(mkdir(home, 0700) == 0);
    open_to_all(home);
    const int free_fd = next_descriptor();
    expect_no_permissions(home, 0x4D44UL);
    expect_no_permissions(home, 0x2011BAB0UL);

    g_fchmod_ignored = 1; /* as a share that makes modes up does: found by reading back */
    errno = 0;
    assert(dsd_private_dir(home) == -1 && errno == EPERM);
    g_fchmod_ignored = 0;
    assert(dsd_private_dir(home) == 0 && mode_of(home) == 0700);

    g_other_user = 1; /* closed to all others, but its owner is one of them */
    errno = 0;
    assert(dsd_private_dir(home) == -1 && errno == EPERM);
    g_other_user = 0;

    g_fchmod_gives_away = 1;
    open_to_all(home);
    errno = 0;
    assert(dsd_private_dir(home) == -1 && errno == EPERM); /* everything is asked again after the last change */
    g_fchmod_gives_away = 0;
    g_other_user = 0;
    assert(rmdir(home) == 0);
    assert(next_descriptor() == free_fd);
}

static void
test_folder_sync(void) {
    char temp[DSD_TEST_PATH_MAX];
    char final[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(temp, sizeof temp, g_dir, "temp") == 0);
    assert(dsd_test_path_join(final, sizeof final, g_dir, "final") == 0);
    const int free_fd = next_descriptor();
    for (int older = 0; older < 2; older++) {
        dsd_replace_error error = {0, 0};
        FILE* fp = dsd_fopen_private(temp, "wb");
        assert(fp != NULL && fclose(fp) == 0);
        g_fsync_errno = EIO;
        if (older) {
            assert(dsd_replace_file_with_temp(temp, final) == 0); /* does not tell */
        } else {
            assert(dsd_replace_file_with_temp_report(temp, final, &error) == DSD_REPLACE_UNSYNCED);
            assert(error.code == EIO && error.native == (uint32_t)EIO);
        }
        g_fsync_errno = 0;
        assert(dsd_path_exists_nofollow(temp) == 0 && unlink(final) == 0);
    }
    assert(next_descriptor() == free_fd);
}

int
main(void) {
    assert(dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsd_neo_file_seams") != NULL);
    assert(dsd_test_path_join(g_lock, sizeof g_lock, g_dir, "lock") == 0);
    if (dsd_test_fs_has_locks(g_dir)) {
        test_lock_answers();
        test_deadline_in_sleep();
        test_lock_thrown_away();
        test_lock_name_goes_away();
    } else {
        g_result = dsd_test_not_checked("the lock: this file system has none between programs");
    }
    test_private_folder();
    test_folder_sync();
    assert(rmdir(g_dir) == 0);
    return g_result;
}
