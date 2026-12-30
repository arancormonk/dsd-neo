// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A folder with all that is in it: removed, or synced (<dsd-neo/platform/file_compat.h>). */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>

#if DSD_PLATFORM_WIN_NATIVE
#define TREE_SEP '\\'
#else
#define TREE_SEP '/'
#endif

#define TREE_PATH_MAX 2048

typedef struct {
    const char* dir;
    size_t done;
    int error; /* of the first entry that could not be done; 0 for none */
} tree_walk;

/* The path of @p name in the folder of @p walk. */
static int
tree_path(const tree_walk* walk, const char* name, char* out) {
    const int n = DSD_SNPRINTF(out, TREE_PATH_MAX, "%s%c%s", walk->dir, TREE_SEP, name);
    if (n <= 0 || n >= TREE_PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

/* Note how an entry went. Nonzero ends the listing. */
static int
tree_note(tree_walk* walk, int rc) {
    if (rc != 0) {
        walk->error = errno != 0 ? errno : EIO;
        return 1;
    }
    walk->done++;
    return 0;
}

static int
tree_remove_file(const char* name, void* user) {
    tree_walk* walk = (tree_walk*)user;
    char path[TREE_PATH_MAX];
    return tree_note(walk, tree_path(walk, name, path) == 0 ? dsd_remove_file(path) : -1);
}

static int
tree_remove_folder(const char* name, void* user) {
    tree_walk* walk = (tree_walk*)user;
    char path[TREE_PATH_MAX];
    return tree_note(walk, tree_path(walk, name, path) == 0 ? dsd_remove_tree(path) : -1);
}

int
dsd_remove_tree(const char* path) {
    tree_walk walk;
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int there = dsd_path_type_nofollow(path, &type);
    if (there != 1 || type != DSD_PATH_TYPE_DIR) {
        /* Never through a link: what is in the folder it leads to is not this one's. */
        errno = there == 0 ? ENOENT : there == 1 ? ENOTDIR : errno;
        return -1;
    }
    do {
        /* Again until nothing is left: a file system may skip a name when others go while it lists them. */
        walk = (tree_walk){.dir = path, .done = 0U, .error = 0};
        if (dsd_dir_list(path, tree_remove_file, &walk) != 0
            || (walk.error == 0 && dsd_dir_list_folders(path, tree_remove_folder, &walk) != 0)) {
            return -1;
        }
        if (walk.error != 0) {
            errno = walk.error;
            return -1;
        }
    } while (walk.done > 0U);
    return dsd_rmdir(path);
}

static int
tree_sync_file(const char* name, void* user) {
    tree_walk* walk = (tree_walk*)user;
    char path[TREE_PATH_MAX];
    if (tree_path(walk, name, path) != 0) {
        return tree_note(walk, -1);
    }
#if DSD_PLATFORM_WIN_NATIVE
    FILE* fp = dsd_fopen_append_existing_regular(path); /* only a file open for writing can be flushed there */
#else
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
#endif
    int rc = fp != NULL ? dsd_fsync(dsd_fileno(fp)) : -1;
    const int error = errno;
    if (fp != NULL) {
        (void)fclose(fp);
    }
    errno = error;
    return tree_note(walk, rc);
}

static int
tree_sync_folder(const char* name, void* user) {
    tree_walk* walk = (tree_walk*)user;
    char path[TREE_PATH_MAX];
    return tree_note(walk, tree_path(walk, name, path) == 0 ? dsd_sync_tree(path) : -1);
}

int
dsd_sync_tree(const char* path) {
    tree_walk walk = {.dir = path, .done = 0U, .error = 0};
    if (dsd_dir_list(path, tree_sync_file, &walk) != 0
        || (walk.error == 0 && dsd_dir_list_folders(path, tree_sync_folder, &walk) != 0)) {
        return -1;
    }
    char inside[TREE_PATH_MAX];
    if (walk.error != 0 || tree_path(&walk, ".", inside) != 0) {
        errno = walk.error != 0 ? walk.error : errno;
        return -1;
    }
    dsd_fsync_parent_dir(inside);
    return 0;
}
