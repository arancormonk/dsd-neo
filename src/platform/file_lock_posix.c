// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* One try of the lock between programs (file_lock.h) on POSIX: flock() on a descriptor of its own. */

#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>

#if !DSD_PLATFORM_WIN_NATIVE

#include <errno.h>
#include <sys/file.h>
#include <unistd.h>

#include "file_compat_internal.h"
#include "file_lock_internal.h"

/* How often one try opens the file again because its name was given to another one meanwhile. */
#define DSD_FILE_LOCK_REOPENS 8

/* A failed flock(): the file system has no such locks, or this one failed. EWOULDBLOCK is a holder. A network file system
   whose server has no lock service says ENOLCK, each time. */
static dsd_file_lock_status
dsd_flock_errno_status(int err) {
    if (err == EWOULDBLOCK) {
        return DSD_FILE_LOCK_BUSY;
    }
    if (err == ENOTSUP || err == ENOSYS || err == ENOLCK) {
        return DSD_FILE_LOCK_UNSUPPORTED;
    }
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
    if (err == EOPNOTSUPP) {
        return DSD_FILE_LOCK_UNSUPPORTED;
    }
#endif
    return DSD_FILE_LOCK_FAILED;
}

static dsd_file_lock_status
dsd_flock_try(int fd, int shared) {
    const int op = (shared ? LOCK_SH : LOCK_EX) | LOCK_NB;
    int rc = 0;
    do {
        rc = flock(fd, op);
    } while (rc != 0 && errno == EINTR);
    return rc == 0 ? DSD_FILE_LOCK_OK : dsd_flock_errno_status(errno);
}

dsd_file_lock_status
dsd_file_lock_attempt(const char* path, int shared, struct dsd_file_lock* lock) {
    for (int i = 0; i < DSD_FILE_LOCK_REOPENS; ++i) {
        const int fd = dsd_open_lock_file_internal(path);
        if (fd < 0) {
            return DSD_FILE_LOCK_FAILED;
        }
        const dsd_file_lock_status status = dsd_flock_try(fd, shared);
        if (status != DSD_FILE_LOCK_OK) {
            const int saved_errno = errno;
            (void)close(fd);
            errno = saved_errno;
            return status;
        }
        lock->handle = fd;
        lock->owner = (long)getpid();
        /* The name can have gone to another file between the open and the lock. The next program opens that one, so a
           lock on this one excludes nobody. */
        const int named = dsd_fd_is_at_path_internal(fd, path);
        if (named == 1) {
            return DSD_FILE_LOCK_OK;
        }
        const int saved_errno = errno;
        dsd_file_lock_drop(lock);
        errno = saved_errno;
        if (named < 0) {
            return DSD_FILE_LOCK_FAILED;
        }
    }
    return DSD_FILE_LOCK_BUSY;
}

void
dsd_file_lock_drop(const struct dsd_file_lock* lock) {
    const int fd = (int)lock->handle;
    /* LOCK_UN frees the lock for every descriptor that shares it, so a child that fork() left with one does not keep a
       lock its parent gave up. For the same reason such a child never unlocks: it would free its parent's. */
    if (lock->owner == (long)getpid()) {
        (void)flock(fd, LOCK_UN);
    }
    (void)close(fd);
}

#endif /* !DSD_PLATFORM_WIN_NATIVE */
