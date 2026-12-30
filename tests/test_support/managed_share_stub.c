// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/* The managed files' sharing (dsd-neo/core/managed_share.h) as it is until a program asks for it, for a test that builds
 * a writer of them without what the real one needs of the runtime. */

#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <stddef.h>

int
dsd_managed_is_shared(void) {
    return 0;
}

int
dsd_managed_use(const char* path) {
    (void)path;
    return 0;
}

int
dsd_managed_hold_written(const char* path, dsd_managed_command** held) {
    (void)path;
    *held = NULL;
    return 0;
}

void
dsd_managed_keep(dsd_managed_command* held) {
    (void)held;
}

void
dsd_managed_unreserve(dsd_managed_command* command) {
    (void)command;
}

void
dsd_managed_tidy(void) {}

int
dsd_managed_forbids(const char* path) {
    (void)path;
    return 0;
}

dsd_managed_status
dsd_managed_claim(const char* const* paths, size_t count, dsd_file_lock** claim) {
    (void)paths;
    (void)count;
    *claim = NULL;
    return DSD_MANAGED_OK;
}

int
dsd_managed_replace(const char* tmp, const char* path, dsd_file_object_t* expected) {
    (void)expected;
    return dsd_replace_file_with_temp(tmp, path) == 0 ? 0 : -1;
}

int
dsd_managed_replace_chosen(const char* tmp, const char* path) {
    return dsd_replace_file_with_temp(tmp, path) == 0 ? 0 : -1;
}
