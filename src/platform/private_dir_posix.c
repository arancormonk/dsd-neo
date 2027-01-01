// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A folder that only this user can enter (private_dir.h) on POSIX. Everything is asked of and set on an open descriptor,
   so what is corrected is what was looked at. */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/private_dir.h>

#if !DSD_PLATFORM_WIN_NATIVE

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/statfs.h>
#elif defined(__APPLE__)
#include <sys/acl.h>
#include <sys/mount.h>
#include <sys/param.h>
#endif

#include "file_compat_internal.h"

/* The rights of the group and of all others. */
#define DSD_OTHERS_MODE ((mode_t)(S_IRWXG | S_IRWXO))

#if defined(__linux__)
/* f_type of FAT and exFAT, from <linux/magic.h>, which not every C library brings along. */
#define DSD_FAT_MAGIC   0x4D44UL
#define DSD_EXFAT_MAGIC 0x2011BAB0UL
#endif

#if defined(__linux__) || defined(__APPLE__)
/* Whether the file system @p fd is on keeps no permissions: 1, 0, or -1 with errno. Elsewhere it is not asked, and one
   that keeps none is found by reading back. */
static int
dsd_fs_has_no_permissions(int fd) {
    struct statfs fs;
    if (fstatfs(fd, &fs) != 0) {
        return -1;
    }
#if defined(__linux__)
    const unsigned long type = (unsigned long)fs.f_type & 0xFFFFFFFFUL;
    return type == DSD_FAT_MAGIC || type == DSD_EXFAT_MAGIC;
#else
    /* A volume that ignores ownership shows every user the files as their own. */
    return (fs.f_flags & MNT_IGNORE_OWNERSHIP) != 0 || strcmp(fs.f_fstypename, "msdos") == 0
           || strcmp(fs.f_fstypename, "exfat") == 0;
#endif
}
#endif

#if defined(__APPLE__)
/* Whether @p fd has an access list with entries: 1, 0, or -1 with errno. */
static int
dsd_fd_has_acl(int fd) {
    acl_t acl = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
    if (!acl) {
        return errno == ENOENT || errno == ENOTSUP || errno == EOPNOTSUPP ? 0 : -1;
    }
    acl_entry_t entry = NULL;
    const int has = acl_get_entry(acl, ACL_FIRST_ENTRY, &entry) == 0;
    (void)acl_free(acl);
    return has;
}

/* Remove the access list of @p fd. 0, or -1 with errno. */
static int
dsd_fd_drop_acl(int fd) {
    acl_t none = acl_init(0);
    if (!none) {
        return -1;
    }
    const int rc = acl_set_fd_np(fd, none, ACL_TYPE_EXTENDED);
    const int saved_errno = errno;
    (void)acl_free(none);
    errno = saved_errno;
    return rc;
}
#endif

/* Whether nobody else has a right to the folder open as @p fd: 1, 0, or -1 with errno when it cannot be read or is
   another user's (EPERM). On Linux the group bits of the mode are the mask of an access list: with none of them no named
   entry has any right. */
static int
dsd_fd_is_private(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -1;
    }
    if (st.st_uid != geteuid()) {
        errno = EPERM;
        return -1;
    }
    if ((st.st_mode & DSD_OTHERS_MODE) != 0) {
        return 0;
    }
#if defined(__APPLE__)
    const int has_acl = dsd_fd_has_acl(fd);
    return has_acl < 0 ? -1 : !has_acl;
#else
    return 1;
#endif
}

/* Take the rights of others away from the folder open as @p fd. */
static int
dsd_fd_narrow(int fd) {
#if defined(__APPLE__)
    const int has_acl = dsd_fd_has_acl(fd);
    if (has_acl < 0 || (has_acl > 0 && dsd_fd_drop_acl(fd) != 0)) {
        return -1;
    }
#endif
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return -1;
    }
    return fchmod(fd, st.st_mode & (mode_t)07777 & ~DSD_OTHERS_MODE);
}

/* The answer (private_dir.h) for the folder open as @p fd. */
static int
dsd_private_folder_answer(int fd) {
#if defined(__linux__) || defined(__APPLE__)
    const int none = dsd_fs_has_no_permissions(fd);
    if (none != 0) {
        return none;
    }
#endif
    int is_private = dsd_fd_is_private(fd);
    if (is_private == 0) {
        if (dsd_fd_narrow(fd) != 0) {
            return -1;
        }
        is_private = dsd_fd_is_private(fd);
        errno = is_private == 0 ? EPERM : errno;
    }
    return is_private > 0 ? 0 : -1;
}

/* The folder @p path, with @p make made if it is missing, and never followed if it is a link, open for reading. A
   separator at the end would make the system follow a link before it, so there it is dropped. */
static int
dsd_private_folder_open(const char* path, int make) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    size_t len = strlen(path);
    while (len > 1U && path[len - 1U] == '/') {
        --len;
    }
    char* name = (char*)malloc(len + 1U);
    if (!name) {
        errno = ENOMEM;
        return -1;
    }
    DSD_MEMCPY(name, path, len);
    name[len] = '\0';
    int fd = -1;
    if (!make || mkdir(name, S_IRWXU) == 0 || errno == EEXIST) {
        fd = dsd_open_folder_nofollow_internal(name);
    }
    const int saved_errno = errno;
    free(name);
    errno = saved_errno;
    return fd;
}

static int
dsd_private_dir_answer(const char* path, int make) {
    const int fd = dsd_private_folder_open(path, make);
    if (fd < 0) {
        return -1;
    }
    const int answer = dsd_private_folder_answer(fd);
    const int saved_errno = errno;
    (void)close(fd);
    errno = saved_errno;
    return answer;
}

int
dsd_private_dir(const char* path) {
    return dsd_private_dir_answer(path, 1);
}

int
dsd_private_dir_there(const char* path) {
    return dsd_private_dir_answer(path, 0);
}

int
dsd_path_is_own(const char* path) {
    struct stat st;
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    return stat(path, &st) != 0 ? -1 : st.st_uid == geteuid();
}

#endif /* !DSD_PLATFORM_WIN_NATIVE */
