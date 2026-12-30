// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/platform/file_compat.h>
#include <errno.h>
#include <stddef.h>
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
