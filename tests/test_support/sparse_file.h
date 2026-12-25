// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_SPARSE_FILE_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_SPARSE_FILE_H_

/*
 * Large sparse files for tests of 64-bit file sizes and offsets. Kept out of test_support.h so that only the tests
 * that need it pull in <windows.h>.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/platform.h>

#include <errno.h>
#include <stdint.h>

#if DSD_PLATFORM_WIN_NATIVE
#include <io.h>
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* dsd_test_grow_sparse()'s result when the filesystem cannot hold the sparse file: the caller skips its case. */
#define DSD_TEST_SPARSE_SKIP 1

/* Whether a failed grow's @p err, on a regular file open for writing, says the filesystem has no room for the size,
   cannot hold a file that large (EFBIG; EINVAL, which POSIX allows for a length past the maximum file size) or cannot
   extend a file this way (EPERM, as Linux documents for such filesystems). */
static inline int
dsd_test_sparse_errno_is_skip(int err) {
#ifdef EDQUOT
    if (err == EDQUOT) {
        return 1;
    }
#endif
    return err == ENOSPC || err == EFBIG || err == EINVAL || err == EPERM;
}

/**
 * @brief Grow the open file @p fd to @p size bytes as a sparse file, writing none of the bytes between.
 *
 * Two kinds of failure. Where the filesystem or the process cannot hold a sparse file of that size (no sparse files,
 * in which case the file is cut back to 0 bytes; no room or quota; a size past the filesystem's or the process's
 * file-size limit; a filesystem that cannot extend a file this way) it returns DSD_TEST_SPARSE_SKIP and a test skips
 * its large-file case. Anything else is a failure the test reports: EOVERFLOW (POSIX built without 64-bit file
 * offsets, so off_t cannot hold @p size), a bad argument or descriptor, a descriptor that is not a regular file, a
 * failed fstat(), the space not given back, or another error from the system.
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
        const DWORD err = GetLastError();
        /* A filesystem without sparse files (FAT, exFAT) skips; any other refusal (access, I/O) is a failure. */
        if (err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_PARAMETER) {
            errno = ENOSYS;
            return DSD_TEST_SPARSE_SKIP;
        }
        errno = EIO;
        return -1;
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
        if (err == ERROR_DISK_FULL || err == ERROR_HANDLE_DISK_FULL || err == ERROR_DISK_QUOTA_EXCEEDED) {
            errno = ENOSPC;
            return DSD_TEST_SPARSE_SKIP;
        }
        if (err == ERROR_FILE_TOO_LARGE) {
            errno = EFBIG;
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
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -1;
    }
    /* Only a writable regular file can be grown: anything else is the fixture's own failure, never a skip (a read-only
       descriptor would otherwise give EINVAL, which below means a size past the filesystem's limit). */
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return -1;
    }
    const int access = flags & O_ACCMODE;
    if (!S_ISREG(st.st_mode) || (access != O_WRONLY && access != O_RDWR)) {
        errno = EINVAL;
        return -1;
    }
    /* A process file-size limit below the size: with SIGXFSZ ignored, ftruncate() fails with EFBIG (POSIX) instead of
       the signal ending the test, and the case skips. Ignoring it, rather than reading the limit, works where rlim_t
       is narrower than off_t (32-bit bionic). */
    struct sigaction ignore;
    struct sigaction previous;
    DSD_MEMSET(&ignore, 0, sizeof ignore);
    ignore.sa_handler = SIG_IGN;
    (void)sigemptyset(&ignore.sa_mask);
    if (sigaction(SIGXFSZ, &ignore, &previous) != 0) {
        return -1; /* unguarded, the grow could end the test: the helper's own failure */
    }
    const int truncated = ftruncate(fd, (off_t)size);
    const int truncate_errno = errno;
    if (sigaction(SIGXFSZ, &previous, NULL) != 0) {
        return -1;
    }
    if (truncated != 0) {
        errno = truncate_errno;
        return dsd_test_sparse_errno_is_skip(truncate_errno) ? DSD_TEST_SPARSE_SKIP : -1;
    }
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

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_SPARSE_FILE_H_ */
