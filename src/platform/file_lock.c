// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The lock between programs (file_lock.h): waiting and ownership. One try is the system's (file_lock_internal.h). */

#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/timing.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

#include "file_lock_internal.h"

/* How long a waiter sleeps between two tries. */
#define DSD_FILE_LOCK_RETRY_NS 10000000ULL

/* Sleep until the next try. 0 when the deadline has passed, before the sleep or in it: there is none. */
static int
dsd_file_lock_wait_turn(uint64_t deadline_ns) {
    if (deadline_ns == 0) {
        return 0;
    }
    const uint64_t now_ns = dsd_time_monotonic_ns();
    if (now_ns >= deadline_ns) {
        return 0;
    }
    const uint64_t left_ns = deadline_ns - now_ns;
    dsd_sleep_ns(left_ns < DSD_FILE_LOCK_RETRY_NS ? left_ns : DSD_FILE_LOCK_RETRY_NS);
    return dsd_time_monotonic_ns() < deadline_ns;
}

dsd_file_lock_status
dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    if (out) {
        *out = NULL;
    }
    if (!path || path[0] == '\0' || !out) {
        errno = EINVAL;
        return DSD_FILE_LOCK_FAILED;
    }
    dsd_file_lock* lock = (dsd_file_lock*)calloc(1, sizeof *lock);
    if (!lock) {
        errno = ENOMEM;
        return DSD_FILE_LOCK_FAILED;
    }
    dsd_file_lock_status status = dsd_file_lock_attempt(path, shared, lock);
    while (status == DSD_FILE_LOCK_BUSY && dsd_file_lock_wait_turn(deadline_ns)) {
        status = dsd_file_lock_attempt(path, shared, lock);
    }
    if (status != DSD_FILE_LOCK_OK) {
        const int saved_errno = errno;
        free(lock);
        errno = saved_errno;
        return status;
    }
    *out = lock;
    return DSD_FILE_LOCK_OK;
}

void
dsd_file_lock_release(dsd_file_lock* lock) {
    if (lock) {
        dsd_file_lock_drop(lock);
        free(lock);
    }
}
