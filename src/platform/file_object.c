// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/platform/file_compat.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

int
dsd_file_object_same(const dsd_file_object_t* a, const dsd_file_object_t* b) {
    if (a == NULL || b == NULL || a->kind == 0 || b->kind == 0) {
        errno = EINVAL;
        return -1;
    }
    if (a->kind != b->kind) {
        errno = EIO;
        return -1;
    }
    return a->volume == b->volume && memcmp(a->id, b->id, sizeof a->id) == 0;
}

int
dsd_file_mark_same(const dsd_file_mark_t* a, const dsd_file_mark_t* b) {
    return a != NULL && b != NULL && dsd_file_object_same(&a->object, &b->object) == 1
           && dsd_file_identity_equal(&a->identity, &b->identity);
}

int
dsd_path_file_identity(const char* path, dsd_file_identity_t* out) {
    if (out == NULL) {
        return dsd_path_file_mark(path, NULL);
    }
    dsd_file_mark_t mark;
    const int rc = dsd_path_file_mark(path, &mark);
    *out = mark.identity;
    return rc;
}

int
dsd_file_stream_identity(FILE* fp, dsd_file_identity_t* out) {
    if (out == NULL) {
        return dsd_file_stream_mark(fp, NULL);
    }
    dsd_file_mark_t mark;
    const int rc = dsd_file_stream_mark(fp, &mark);
    *out = mark.identity;
    return rc;
}
