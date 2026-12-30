// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_TIDY_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_TIDY_H_

/**
 * @file
 * @brief The storage limit of the call recordings, applied by a program without the desktop window, and the lock that
 * has one program at a time apply it.
 *
 *     <data folder>/Call recordings/tidy.lock        empty; held by the program that applies the limit now
 *
 * The window holds that lock as long as it is open and applies the limit by its own index. Any other program takes it
 * for one pass (dsd_app_recording_tidy()): it counts the recordings, asks the shared rule which go
 * (<dsd-neo/app_control/recording_limit.h>), and looks at each once more before it removes it.
 *
 * What counts is what the window counts: in each folder of the root that has an owner in its folder.json, the files its
 * journal names, and the "TEMP_..." files that a program which is gone left unfinished. Everything else is left alone:
 * the journal and its lines, a file beside a recording, a folder that has become empty, a link and what it leads to.
 *
 * What stays, whatever the limit says:
 * - a file that a saved system plays, in the shared library (<dsd-neo/core/managed_share.h>), or this program's
 *   session;
 * - a file this program still writes or uploads;
 * - in a folder another program holds, what is unfinished, and what was written less than an hour ago by this
 *   computer's clock. When that clock was wrong while a recording was made and is put right, its age is wrong as well.
 *
 * It removes nothing at all while it cannot tell: when a folder.json, a journal or the saved systems cannot be read, or
 * the program did not call dsd_managed_share(). A system that is saved in the very moment between the last question and
 * the removal finds its file gone, as it would had it been saved a moment later.
 */

#include <dsd-neo/platform/file_lock.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Take the right to apply the limit in @p root, with one try, for as long as the caller wants. Whoever got
 * @p lock gives it back with dsd_file_lock_release().
 *
 * Nothing is made but the lock file: a root that is not there is DSD_FILE_LOCK_FAILED with ENOENT. With
 * DSD_FILE_LOCK_UNSUPPORTED nobody can hold it, and the window alone applies the limit.
 */
dsd_file_lock_status dsd_app_recording_tidy_lock(const char* root, dsd_file_lock** lock);

/** @brief What a pass came to, and what the caller does about it. */
typedef enum {
    /** The limit is kept, or nothing more may go for it. The next pass is due when something was recorded. */
    DSD_APP_TIDY_DONE = 0,
    /** Another program has the right to apply the limit, and nothing was looked at. Again in a minute, whether
     *  something was recorded or not: that program can end without having seen the last recordings. */
    DSD_APP_TIDY_SKIPPED,
    /** There is more than the limit, or it cannot be told, and something stands in the way for now: a file that cannot
     *  be read (the log says which, once), a recording that is uploaded, a removal that was refused, a drive that went
     *  away, or changes faster than they can be counted. Again in a minute, as above. Some may have been removed. */
    DSD_APP_TIDY_HELD_BACK,
    /** The caller's @c stop said so. What was removed until then stays removed; the next pass begins anew. */
    DSD_APP_TIDY_STOPPED,
    /** There are no locks in the root, so only the window may apply the limit. Not again while this program runs. */
    DSD_APP_TIDY_NO_LOCKS,
} dsd_app_tidy_answer;

/** @brief Takes one path from dsd_app_tidy_request::played; @p to is what that was given. */
typedef void (*dsd_app_tidy_path_fn)(void* to, const char* path);

/** @brief One pass. The functions are called on the thread of the pass, with nothing locked. */
typedef struct {
    const char* root; /**< dsd_app_recording_root(), spelled as for dsd_app_recording_folder() */
    int64_t limit;    /**< in bytes; 0 or less is none */
    /** Gives @p add each file that a session of this program plays or a start of it is about to play, as the user
     *  spells it: from before the start looks at the file until the session has ended. Asked again before each removal,
     *  so it only copies what it has. Returns 0, or -1 when it cannot tell now. NULL: nothing is played. */
    int (*played)(void* user, dsd_app_tidy_path_fn add, void* to);
    int (*stop)(void* user); /**< whether to stop; asked every few files and before each removal. NULL: never */
    void* user;              /**< for both */
} dsd_app_tidy_request;

/**
 * @brief Apply the limit once.
 *
 * For a thread of its own, never the one that decodes: at the start, once the session has its folder, then once a
 * minute when something was recorded or the last answer asks for it, and at the end, once the last upload is through.
 * It waits for no other program longer than a quarter of a second, for the saved systems. A network folder that does
 * not answer can hold it up in any look at a file, where it does not see @c stop either.
 *
 * While it looks at the unfinished recordings of a folder it holds that folder: a start that meets it takes the owner's
 * next one.
 *
 * @param removed Receives how many recordings were removed, whatever the answer. May be NULL.
 */
dsd_app_tidy_answer dsd_app_recording_tidy(const dsd_app_tidy_request* request, size_t* removed);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_TIDY_H_ */
