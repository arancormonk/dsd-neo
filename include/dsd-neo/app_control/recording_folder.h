// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_FOLDER_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_FOLDER_H_

/**
 * @file
 * @brief The folder a session records into, for that session alone: found or made, locked, and given back.
 *
 *     <data folder>/Call recordings/<name> (<uid8>)/       and "<name> (<uid8>) 2", "Explore", "Explore 2" and so on
 *         folder.json        whose it is: {"kind":"saved","name":"...","uid":"..."}
 *         recordings.jsonl   the journal, written by one session at a time
 *         recordings.lock    empty; held by the start or the session the folder was given to
 *
 * The desktop window reads and writes the same folders. An owner is a saved system or a scan list, by its uid; every
 * other session records for "Explore". One owner can have several folders, one for each session that ran at a time.
 *
 * A start asks for a folder and gets a hold, which is that start's alone. It hands the pointer on to the session once
 * that is accepted, and whoever has it then gives it back with dsd_app_recording_hold_release(): the start when it is
 * refused, given up or superseded, or when its session gets no thread; the session when its engine is through with
 * everything it writes there, the uploads of its last calls included. Two holds never are for one folder, whichever
 * program or thread has them, so giving one back frees nobody else's. Only who asks for it
 * (dsd_app_recording_folder_share()) gets a hand on a hold that is there. A program that is killed gives back all of
 * its holds.
 *
 * Without locks (DSD_APP_RECORDING_UNLOCKED) this holds within one program only, which keeps a list of its holds. A
 * second program is given the same folder and writes into the same journal, as it was before there was a lock. Nobody
 * can tell then who records, so no journal is rewritten and no other program's unfinished recording is touched.
 *
 * These functions read and write files, so none of them is for the thread that decodes. Paths and texts are UTF-8 on
 * Windows; elsewhere a path is the bytes the system has.
 */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** One folder, held for one start and then for its session. Released once, by the program that asked for it. */
typedef struct dsd_app_recording_hold dsd_app_recording_hold;

/** What became of a question for a folder. There is a hold with the first two only; for all others errno says more. */
typedef enum {
    DSD_APP_RECORDING_LOCKED = 0,  /**< held against every program */
    DSD_APP_RECORDING_UNLOCKED,    /**< held within this program; the file system has no locks */
    DSD_APP_RECORDING_BUSY,        /**< somebody else holds it */
    DSD_APP_RECORDING_DENIED,      /**< no right to read or write there, or a read-only disk */
    DSD_APP_RECORDING_DISK_FULL,   /**< no space, or none left for this user */
    DSD_APP_RECORDING_LINK,        /**< a link is where a folder or its lock file has to be */
    DSD_APP_RECORDING_LOCK_BROKEN, /**< there are locks, but this one failed: nobody knows who holds the folder */
    DSD_APP_RECORDING_FAILED,      /**< anything else */
} dsd_app_recording_answer;

/** Room for the path of a recording folder, terminator included; a longer one is DSD_APP_RECORDING_FAILED,
 * ENAMETOOLONG. */
#define DSD_APP_RECORDING_PATH_MAX 1024

/**
 * @brief The folder all recording folders lie in, where the window looks for them too. It is not made and need not be
 * there.
 * @return As dsd_user_data_dir() (<dsd-neo/runtime/user_data_dir.h>).
 */
int dsd_app_recording_root(char* out, size_t out_size);

/**
 * @brief A folder in @p root for one start to record into.
 *
 * The first of the owner's folders, in order of name, that nobody holds; each is tried once. Else a new one: the first
 * number whose name is free. Only a name that is taken leads to the next number, and only a folder that is held, or not
 * there any more, to the owner's next: every other failure ends the search. A new folder is removed again then when it
 * is certain that nobody else has it; else it stays, belongs to nobody, and its number is passed over. A root that was
 * made stays, and so does the lock file in a folder that was there.
 *
 * A folder counts as the owner's by the uid in its folder.json alone. One whose folder.json is missing, damaged, cannot
 * be read or names somebody else is nobody's: it is left as it is, and its name is taken. A folder whose own name is no
 * UTF-8 is passed over. A link to a folder is not followed; one that has the name of the new folder ends the search.
 * The folder that is given has just taken a file. The name in an older folder.json is brought up to date if that works,
 * and stays when @p name is empty or makes the file too large to be read (64 KiB), which a new folder is refused for
 * (EFBIG).
 *
 * @param root  dsd_app_recording_root(). Made, with the folders above it, when it is missing.
 * @param kind  "saved" or "scan"; anything else, or an empty @p uid, is "Explore".
 * @param uid   Whose the folder is. For "saved" and "scan", one that is no UTF-8 or begins with a byte order mark is
 *              refused (EINVAL).
 * @param name  What the user calls it: the start of a new folder's name.
 * @param hold  Receives the hold; NULL without one.
 * @return DSD_APP_RECORDING_LOCKED or DSD_APP_RECORDING_UNLOCKED with a hold; else why there is none, and the log says
 *         it too. Never DSD_APP_RECORDING_BUSY.
 */
dsd_app_recording_answer dsd_app_recording_folder(const char* root, const char* kind, const char* uid, const char* name,
                                                  dsd_app_recording_hold** hold);

/**
 * @brief Hold the recording folder @p folder, one that is there, to look at its unfinished recordings or to rewrite its
 * journal, with one try. A folder a session of this program has is busy too.
 *
 * Not for long: a start that meets it takes the owner's next folder.
 *
 * @return DSD_APP_RECORDING_LOCKED with a hold. Without locks there is none, and DSD_APP_RECORDING_UNLOCKED says that
 *         nobody knows who records there.
 */
dsd_app_recording_answer dsd_app_recording_folder_hold(const char* folder, dsd_app_recording_hold** hold);

/**
 * @brief dsd_app_recording_folder_hold() for one who does not mind a session of this program there: when this program
 * has the folder with its lock taken, one more hand on that hold.
 *
 * Every hand is given back with dsd_app_recording_hold_release(), in any order, and the lock goes with the last one. So
 * a session that ends meanwhile frees the folder only once this hand is off it too. Not for long, as above.
 *
 * @return DSD_APP_RECORDING_LOCKED with a hold. DSD_APP_RECORDING_BUSY: another program has the folder, or a start of
 *         this one only asks for it, is still making it, or has it without a lock. DSD_APP_RECORDING_UNLOCKED as above.
 *         Else nobody can tell, and errno says why; the log does not.
 */
dsd_app_recording_answer dsd_app_recording_folder_share(const char* folder, dsd_app_recording_hold** hold);

/** @brief The folder, below the root as it was given; as long as somebody has the hold. Of a hold that is shared it is
 *  the path its first holder gave, whatever the folder is called since. */
const char* dsd_app_recording_hold_path(const dsd_app_recording_hold* hold);

/** @brief Give the folder of @p *hold back, if there is one, and set it to NULL. From any thread. */
void dsd_app_recording_hold_release(dsd_app_recording_hold** hold);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_RECORDING_FOLDER_H_ */
