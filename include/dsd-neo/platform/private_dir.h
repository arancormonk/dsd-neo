// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_PRIVATE_DIR_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_PRIVATE_DIR_H_

/**
 * @file
 * @brief A folder that only this user can enter.
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Make the folder @p path private, or check and correct one that is there.
 *
 * What private means is set where it does not hold yet, and then read back:
 * - POSIX: owned by this user, and nobody else has a right to it (mode 0700 or less). On Linux the mode's group bits are
 *   the mask of an access list, so a list cannot widen it. On macOS an access list is asked before the mode, so it is
 *   removed.
 * - Windows: owned by this user (or by the system or the administrators, who reach everything anyway), and a list that
 *   takes nothing over from the folder above and holds two grants and nothing else: everything to this user and to the
 *   system, handed on to whatever is made inside.
 *
 * It goes by what the file system reports, which a mount can make up: a network or FUSE mount that shows every user the
 * same owner and mode keeps nobody out by itself.
 *
 * It speaks for the folder and for what is made in it from then on. It neither looks at nor changes what was in it
 * before, and what is moved in brings its own rights along.
 *
 * The folder above must exist. The last name of the path must be the folder itself: a link or a reparse point there is
 * refused, never followed.
 *
 * @return 0: private. 1: rights are not kept here or cannot be relied on, so nothing is set and nothing keeps others
 *         out: FAT and exFAT; a macOS volume that ignores ownership; on Windows a volume that is not known to be on this
 *         computer, where a list naming this computer's user could shut that user out. -1: not private, or not known to
 *         be, with errno set.
 */
int dsd_private_dir(const char* path);

/** @brief dsd_private_dir() for a folder that is there: it is checked and corrected in the same way. One that is not
 * there is not made (-1, ENOENT). */
int dsd_private_dir_there(const char* path);

/**
 * @brief Whether what @p path names, following a link at it, is this user's.
 *
 * POSIX: its owner is the user as whom this process works, so with `sudo` the folders of the one who called it are
 * another user's. Windows has no such change of user in a console: there all that is there counts as this user's.
 * @return 1 or 0; -1 with errno set when it cannot be looked at (ENOENT for nothing there).
 */
int dsd_path_is_own(const char* path);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_PRIVATE_DIR_H_ */
