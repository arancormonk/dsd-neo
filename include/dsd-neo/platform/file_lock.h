// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_FILE_LOCK_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_FILE_LOCK_H_

/**
 * @file
 * @brief A lock between programs, held on a file that carries nothing else.
 *
 * Every acquisition opens the lock file anew and owns that handle, so two threads of one program exclude each other as
 * two programs do: flock() on POSIX, LockFileEx() on byte 0 on Windows. It excludes only those that take it. It is a
 * lock on files, not on memory: what two threads share in memory needs its own mutex.
 *
 * - The lock file stays empty and stays where it is. On Windows it cannot be removed or renamed while a program holds
 *   or tries the lock. On POSIX somebody can delete it by hand while it is held; whoever comes next makes a new file,
 *   and then there are two holders.
 * - A lock file made here has mode 0600 on POSIX and the rights its folder hands down on Windows. One that is there is
 *   used as it is.
 * - The system frees the lock of a program that ends, however it ends (Windows promises no time for it). A stopped
 *   program (Ctrl+Z) keeps it.
 * - A program started while the lock is held does not inherit it. A child made by fork() alone shares it until that child
 *   ends or runs another program: a holder that dies leaves it held for so long. The holder's own release frees it at
 *   once, and a release in the child leaves it held.
 * - A shared lock is never turned into an exclusive one: release it, take the other, and look again at what it guards.
 * - On a network folder the lock reaches as far as the server and the mount options pass it on, and a server that does
 *   not answer holds up any call, a single try included.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** One acquisition: the handle it was taken on. Released once, by the program that took it. */
typedef struct dsd_file_lock dsd_file_lock;

/** What became of dsd_file_lock_take(). */
typedef enum {
    DSD_FILE_LOCK_OK,          /**< taken */
    DSD_FILE_LOCK_BUSY,        /**< held by somebody else until the deadline */
    DSD_FILE_LOCK_UNSUPPORTED, /**< this file system has no such locks; errno says how it put it */
    DSD_FILE_LOCK_FAILED,      /**< anything else: no right to make the file, a full disk, something that is no regular
                                    file at the path; errno says why */
} dsd_file_lock_status;

/**
 * @brief Take the lock on the file at @p path, making the file, in a folder that is there, if it is missing.
 *
 * Tries at once, then again every 10 ms or so until the deadline. Waiters are not served in order.
 *
 * @param path         The lock file. A link, a folder, a FIFO or a device there is refused (DSD_FILE_LOCK_FAILED), and
 *                     nothing is made through a link.
 * @param shared       Nonzero: beside other shared holders. 0: alone.
 * @param deadline_ns  When to give up, on dsd_time_monotonic_ns()'s clock; 0, or a time gone by, is one try.
 * @param out          Receives the lock when the answer is DSD_FILE_LOCK_OK, NULL otherwise.
 */
dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);

/** @brief Give up @p lock (NULL is nothing) and free it. The file stays. */
void dsd_file_lock_release(dsd_file_lock* lock);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_FILE_LOCK_H_ */
