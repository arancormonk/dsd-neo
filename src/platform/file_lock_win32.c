// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* One try of the lock between programs (file_lock.h) on Windows: LockFileEx() on a handle of its own. */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>

#if DSD_PLATFORM_WIN_NATIVE

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <wchar.h>
#include <windows.h>

#include "file_compat_internal.h"
#include "file_lock_internal.h"

/* The handle one try uses. Others may read and write, so they can open the file and try as well, but nobody can delete
   or rename it while the handle is open: the name cannot go to another file, as it can on POSIX. NULL security
   attributes: no child process inherits the handle. */
static HANDLE
dsd_lock_file_open(const wchar_t* path) {
    return CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
}

/* 0 for a plain file; -1 with errno for a link or another reparse point, or a device (NUL). A folder never opens. */
static int
dsd_lock_file_is_plain(HANDLE h) {
    if (GetFileType(h) != FILE_TYPE_DISK) {
        errno = EINVAL;
        return -1;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) {
        errno = dsd_win32_file_errno(GetLastError());
        return -1;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        errno = ELOOP;
        return -1;
    }
    return 0;
}

static dsd_file_lock_status
dsd_lock_byte(HANDLE h, int shared) {
    OVERLAPPED at;
    DSD_MEMSET(&at, 0, sizeof at); /* byte 0; past the end of an empty file is allowed */
    const DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (shared ? 0U : LOCKFILE_EXCLUSIVE_LOCK);
    if (LockFileEx(h, flags, 0, 1, 0, &at)) {
        return DSD_FILE_LOCK_OK;
    }
    const DWORD err = GetLastError();
    errno = dsd_win32_file_errno(err);
    switch (err) {
        case ERROR_LOCK_VIOLATION:
        case ERROR_IO_PENDING: return DSD_FILE_LOCK_BUSY;
        case ERROR_NOT_SUPPORTED:
        case ERROR_INVALID_FUNCTION: errno = ENOTSUP; return DSD_FILE_LOCK_UNSUPPORTED;
        default: return DSD_FILE_LOCK_FAILED;
    }
}

dsd_file_lock_status
dsd_file_lock_attempt(const char* path, int shared, struct dsd_file_lock* lock) {
    wchar_t* wide = NULL;
    if (dsd_win32_path_any_wide(path, MAX_PATH, &wide) != 0) {
        return DSD_FILE_LOCK_FAILED;
    }
    HANDLE h = dsd_lock_file_open(wide);
    const DWORD err = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    free(wide);
    if (h == INVALID_HANDLE_VALUE) {
        errno = dsd_win32_file_errno(err);
        /* A program that shares nothing, a scanner say, has the file open for the moment. */
        return err == ERROR_SHARING_VIOLATION ? DSD_FILE_LOCK_BUSY : DSD_FILE_LOCK_FAILED;
    }
    const dsd_file_lock_status status =
        dsd_lock_file_is_plain(h) == 0 ? dsd_lock_byte(h, shared) : DSD_FILE_LOCK_FAILED;
    if (status != DSD_FILE_LOCK_OK) {
        const int saved_errno = errno;
        CloseHandle(h);
        errno = saved_errno;
        return status;
    }
    lock->handle = (intptr_t)h;
    lock->owner = 0;
    return DSD_FILE_LOCK_OK;
}

void
dsd_file_lock_drop(const struct dsd_file_lock* lock) {
    HANDLE h = (HANDLE)lock->handle;
    OVERLAPPED at;
    DSD_MEMSET(&at, 0, sizeof at);
    (void)UnlockFileEx(h, 0, 1, 0, &at);
    CloseHandle(h);
}

#endif /* DSD_PLATFORM_WIN_NATIVE */
