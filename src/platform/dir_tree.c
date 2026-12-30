// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A folder with all that is in it: removed, or synced, and what can be moved as one or as a file
   (<dsd-neo/platform/file_compat.h>). */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "file_compat_internal.h"

#if DSD_PLATFORM_WIN_NATIVE
#define TREE_SEPS "\\/"
#else
#define TREE_SEPS "/"
#endif

#define TREE_PATH_MAX  2048
#define TREE_DEPTH_MAX 16 /* folders in each other: each takes a path of the stack */

/* A folder on its way. */
typedef struct {
    const char* dir;
    int removes; /* else it is synced */
    int depth;
    size_t removed;
    int error; /* of the first entry that could not be done; 0 for none */
} tree_walk;

int
dsd_move_source_check(const char* from, dsd_path_type type) {
    dsd_path_type is = DSD_PATH_TYPE_OTHER;
    if (dsd_path_type_nofollow(from, &is) != 1) {
        return -1; /* with the errno of the look */
    }
    if ((is == DSD_PATH_TYPE_DIR) != (type == DSD_PATH_TYPE_DIR)) {
        errno = type == DSD_PATH_TYPE_DIR ? ENOTDIR : EISDIR;
        return -1;
    }
    return 0;
}

static int
tree_sync_file(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    FILE* fp = dsd_fopen_append_existing_regular(path); /* only a file open for writing can be flushed there */
#else
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
#endif
    if (fp == NULL) {
        return -1;
    }
    const int rc = dsd_fsync(dsd_fileno(fp));
    const int error = errno;
    (void)fclose(fp);
    errno = error;
    return rc;
}

static int tree_do(const char* path, int removes, int depth);

/* Do @p path, something in the folder of @p walk. */
static int
tree_do_entry(const tree_walk* walk, const char* path) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (dsd_path_type_nofollow(path, &type) != 1) {
        return -1; /* gone, or nobody can tell */
    }
    if (type == DSD_PATH_TYPE_DIR) {
        return tree_do(path, walk->removes, walk->depth + 1);
    }
    if (type == DSD_PATH_TYPE_LINK) {
        errno = ELOOP;
        return -1;
    }
    return walk->removes ? dsd_remove_file(path) : tree_sync_file(path);
}

static int
tree_entry(const char* name, void* user) {
    tree_walk* walk = (tree_walk*)user;
    char path[TREE_PATH_MAX];
    const int n = DSD_SNPRINTF(path, sizeof path, "%s%c%s", walk->dir, TREE_SEPS[0], name);
    errno = ENAMETOOLONG;
    if (n <= 0 || (size_t)n >= sizeof path || tree_do_entry(walk, path) != 0) {
        walk->error = errno != 0 ? errno : EIO;
        return 1;
    }
    walk->removed += walk->removes ? 1U : 0U;
    return 0;
}

/* Remove or sync the folder @p path, @p depth folders below the one that was asked for. */
static int
tree_do(const char* path, int removes, int depth) {
    if (depth > TREE_DEPTH_MAX) {
        errno = ELOOP;
        return -1;
    }
    tree_walk walk = {.dir = path, .removes = removes, .depth = depth, .removed = 0U, .error = 0};
    do {
        /* Removing goes on until nothing is left: a file system may skip a name when others go while it lists them. */
        walk.removed = 0U;
        if (dsd_dir_list_all(path, tree_entry, &walk) != 0) {
            return -1;
        }
        if (walk.error != 0) {
            errno = walk.error;
            return -1;
        }
    } while (walk.removed > 0U);
    if (removes) {
        return dsd_rmdir(path);
    }
    char inside[TREE_PATH_MAX + 2];
    DSD_SNPRINTF(inside, sizeof inside, "%s%c.", path, TREE_SEPS[0]);
    dsd_fsync_parent_dir(inside);
    return 0;
}

/* The same for the folder that was asked for. With a separator, "." or ".." at its end a link would be looked at as
   what it leads to, and never through a link: what is in that folder is not this one's. */
static int
tree_do_root(const char* path, int removes) {
    char root[TREE_PATH_MAX];
    size_t len = path != NULL ? strlen(path) : 0U;
    while (len > 1U && strchr(TREE_SEPS, path[len - 1U]) != NULL) {
        len--;
    }
    size_t leaf = len;
    while (leaf > 0U && strchr(TREE_SEPS, path[leaf - 1U]) == NULL) {
        leaf--;
    }
    if (len == 0U || len >= sizeof root) {
        errno = len == 0U ? EINVAL : ENAMETOOLONG;
        return -1;
    }
    DSD_MEMCPY(root, path, len);
    root[len] = '\0';
    if (strcmp(root + leaf, ".") == 0 || strcmp(root + leaf, "..") == 0) {
        errno = EINVAL;
        return -1;
    }
    return dsd_move_source_check(root, DSD_PATH_TYPE_DIR) == 0 ? tree_do(root, removes, 0) : -1;
}

int
dsd_remove_tree(const char* path) {
    return tree_do_root(path, 1);
}

int
dsd_sync_tree(const char* path) {
    return tree_do_root(path, 0);
}
