// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_PLATFORM_FILE_LOCK_INTERNAL_H
#define DSD_NEO_SRC_PLATFORM_FILE_LOCK_INTERNAL_H

#include <dsd-neo/platform/file_lock.h>
#include <stdint.h>

/* The system's half of a lock (file_lock_posix.c, file_lock_win32.c); file_lock.c has the waiting. */
struct dsd_file_lock {
    intptr_t handle; /* the descriptor, or the HANDLE */
    long owner;      /* POSIX: the process that took it; a child made by fork() is another */
};

/* Open the lock file at @p path and try once, without waiting. @p lock counts for DSD_FILE_LOCK_OK only;
   otherwise nothing is left open or locked. */
dsd_file_lock_status dsd_file_lock_attempt(const char* path, int shared, struct dsd_file_lock* lock);

/* Unlock and close what dsd_file_lock_attempt() took. */
void dsd_file_lock_drop(const struct dsd_file_lock* lock);

#endif /* DSD_NEO_SRC_PLATFORM_FILE_LOCK_INTERNAL_H */
