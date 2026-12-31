// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_FILE_SYSTEM_PROBE_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_FILE_SYSTEM_PROBE_H_

/*
 * What the file system of a test's folder can do, asked of the system itself and never of the code under test. A test
 * leaves something out only when the answer here is no; when it is yes and the code says otherwise, the test fails.
 * Each question asserts that nothing else went wrong.
 */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <errno.h>
#include <stdio.h>

#include "test_support.h"

#if DSD_PLATFORM_WIN_NATIVE
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/param.h>
#endif
#endif

/** @brief Whether the folder @p dir takes a new file from this user now, whatever its mode says: root and an access list
 * go past that. */
static inline int
dsd_test_fs_takes_files(const char* dir) {
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(path, sizeof path, dir, "probe") == 0);
    FILE* fp = dsd_fopen_private(path, "wbx");
    if (fp == NULL) {
        assert(errno == EACCES || errno == EPERM || errno == EROFS);
        return 0;
    }
    assert(fclose(fp) == 0 && dsd_remove_file(path) == 0);
    return 1;
}

/* CTest's code for a test that is reported as skipped. */
#define DSD_TEST_NOT_CHECKED 77

/** @brief Say what is left out, and why. @return DSD_TEST_NOT_CHECKED. */
static inline int
dsd_test_not_checked(const char* what) {
    DSD_FPRINTF(stderr, "NOT CHECKED: %s\n", what);
    return DSD_TEST_NOT_CHECKED;
}

#if DSD_PLATFORM_WIN_NATIVE

/** @brief Whether files in @p dir can be locked against other programs. */
static inline int
dsd_test_fs_has_locks(const char* dir) {
    char path[DSD_TEST_PATH_MAX];
    OVERLAPPED at;
    DSD_MEMSET(&at, 0, sizeof at);
    assert(dsd_test_path_join(path, sizeof path, dir, "probe") == 0);
    FILE* fp = dsd_fopen_private(path, "wb"); /* takes a long path */
    assert(fp != NULL);
    HANDLE h = (HANDLE)_get_osfhandle(dsd_fileno(fp));
    const int has = LockFileEx(h, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &at) != 0;
    const DWORD err = has ? ERROR_SUCCESS : GetLastError();
    assert(fclose(fp) == 0 && dsd_remove_file(path) == 0);
    assert(has || err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_FUNCTION);
    return has;
}

/** @brief Make the link @p name to @p target; @p folder: a link to a folder. 0 when there can be none here. */
static inline int
dsd_test_make_link(const char* target, const char* name, int folder) {
    const DWORD flags =
        (DWORD)(folder ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0) | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (CreateSymbolicLinkA(name, target, flags)) {
        return 1;
    }
    const DWORD err = GetLastError();
    assert(err == ERROR_PRIVILEGE_NOT_HELD || err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_FUNCTION);
    return 0;
}

#else

/** @brief Whether @p err is how a system says that it has no such thing, or that this user may have none. */
static inline int
dsd_test_errno_is_unsupported(int err) {
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
    if (err == EOPNOTSUPP) {
        return 1;
    }
#endif
    return err == ENOTSUP || err == ENOSYS || err == EPERM;
}

/** @brief Whether files in @p dir can be locked against other programs. */
static inline int
dsd_test_fs_has_locks(const char* dir) {
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(path, sizeof path, dir, "probe") == 0);
    FILE* fp = dsd_fopen_private(path, "wb");
    assert(fp != NULL);
    const int has = flock(fileno(fp), LOCK_EX | LOCK_NB) == 0;
    const int err = errno;
    assert(fclose(fp) == 0 && unlink(path) == 0);
    assert(has || dsd_test_errno_is_unsupported(err));
    return has;
}

/** @brief Whether files in @p dir belong to this user and keep the modes they are given. */
static inline int
dsd_test_fs_keeps_modes(const char* dir) {
    char path[DSD_TEST_PATH_MAX];
    struct stat narrow;
    struct stat wide;
#if defined(__APPLE__)
    struct statfs fs;
    assert(statfs(dir, &fs) == 0);
    if ((fs.f_flags & MNT_IGNORE_OWNERSHIP) != 0) {
        return 0; /* everything belongs to whoever asks */
    }
#endif
    assert(dsd_test_path_join(path, sizeof path, dir, "probe") == 0);
    assert(mkdir(path, 0700) == 0);
    const int fd = open(path, O_RDONLY | O_DIRECTORY);
    assert(fd >= 0 && fstat(fd, &narrow) == 0);
    const int changed = fchmod(fd, 0755) == 0;
    assert(changed || dsd_test_errno_is_unsupported(errno));
    assert(fstat(fd, &wide) == 0);
    assert(close(fd) == 0 && rmdir(path) == 0);
    return changed && narrow.st_uid == geteuid() && (narrow.st_mode & 0777) == 0700 && (wide.st_mode & 0777) == 0755;
}

/** @brief Whether the folder @p dir can be synced. */
static inline int
dsd_test_fs_syncs_folders(const char* dir) {
    const int fd = open(dir, O_RDONLY | O_DIRECTORY);
    assert(fd >= 0);
    const int synced = fsync(fd) == 0;
    const int err = errno;
    assert(close(fd) == 0);
    assert(synced || err == EINVAL || dsd_test_errno_is_unsupported(err));
    return synced;
}

/** @brief Make the link @p name to @p target. 0 when there can be none here. */
static inline int
dsd_test_make_link(const char* target, const char* name, int folder) {
    (void)folder;
    if (symlink(target, name) == 0) {
        return 1;
    }
    assert(dsd_test_errno_is_unsupported(errno));
    return 0;
}

#endif

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_FILE_SYSTEM_PROBE_H_ */
