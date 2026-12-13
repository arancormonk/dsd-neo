// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#pragma once

/*
 * Large sparse files for tests of 64-bit file sizes and offsets. Kept out of test_support.h so that only the tests
 * that need it pull in <windows.h>.
 */

#include <dsd-neo/platform/platform.h>

#include <errno.h>
#include <stdint.h>

#if DSD_PLATFORM_WIN_NATIVE
#include <io.h>
#include <windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* dsd_test_grow_sparse()'s result when the filesystem cannot hold the sparse file: the caller skips its case. */
#define DSD_TEST_SPARSE_SKIP 1

/* Whether a failed grow's @p err says the filesystem has no room for the size or cannot hold a file that large. */
static inline int
dsd_test_sparse_errno_is_skip(int err) {
#ifdef EDQUOT
    if (err == EDQUOT) {
        return 1;
    }
#endif
    return err == ENOSPC || err == EFBIG;
}

/**
 * @brief Grow the open file @p fd to @p size bytes as a sparse file, writing none of the bytes between.
 *
 * Two kinds of failure. Where the filesystem cannot hold a sparse file of that size (no sparse files, in which case
 * the file is cut back to 0 bytes; no room; a size past its limit) it returns DSD_TEST_SPARSE_SKIP and a test skips
 * its large-file case. Anything else is a failure the test reports: EOVERFLOW (POSIX built without 64-bit file
 * offsets, so off_t cannot hold @p size), a bad argument, a failed fstat(), the space not given back, or another
 * error from the system.
 *
 * @return 0 on success, DSD_TEST_SPARSE_SKIP or -1 with errno set otherwise.
 */
static inline int
dsd_test_grow_sparse(int fd, int64_t size) {
    if (fd < 0 || size < 0) {
        errno = EINVAL;
        return -1;
    }
#if DSD_PLATFORM_WIN_NATIVE
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return -1;
    }
    DWORD returned = 0;
    if (!DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &returned, NULL)) {
        errno = ENOSYS; /* a filesystem without sparse files (FAT, exFAT) */
        return DSD_TEST_SPARSE_SKIP;
    }
    /* The end of file is set, not written up to: _chsize_s() writes the gap as zeros, which NTFS allocates even in a
       sparse file. The handle's position is put back at the start. */
    LARGE_INTEGER end;
    end.QuadPart = (LONGLONG)size;
    LARGE_INTEGER start;
    start.QuadPart = 0;
    if (!SetFilePointerEx(h, end, NULL, FILE_BEGIN) || !SetEndOfFile(h)) {
        const DWORD err = GetLastError();
        (void)SetFilePointerEx(h, start, NULL, FILE_BEGIN);
        if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL) {
            errno = ENOSPC;
            return DSD_TEST_SPARSE_SKIP;
        }
        errno = EIO;
        return -1;
    }
    if (!SetFilePointerEx(h, start, NULL, FILE_BEGIN)) {
        errno = EIO;
        return -1;
    }
    return 0;
#else
    /* The build's file offsets are too narrow for the size, not the filesystem: a failure, never a skip. */
    if ((int64_t)(off_t)size != size) {
        errno = EOVERFLOW;
        return -1;
    }
    if (ftruncate(fd, (off_t)size) != 0) {
        return dsd_test_sparse_errno_is_skip(errno) ? DSD_TEST_SPARSE_SKIP : -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -1;
    }
    /* A filesystem without sparse files allocates the whole size: give the space back and skip. */
    if ((int64_t)st.st_blocks * 512 >= size) {
        if (ftruncate(fd, 0) != 0) {
            return -1; /* ftruncate's errno: the space was not given back, so this is a failure, not a skip */
        }
        errno = ENOSPC;
        return DSD_TEST_SPARSE_SKIP;
    }
    return 0;
#endif
}

#ifdef __cplusplus
}
#endif
