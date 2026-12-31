// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Put in, replace and take away any number of imported files with their records, all or none, for programs that
 * share their files (<dsd-neo/core/managed_share.h>).
 *
 * An import is a file below `<config dir>/imports` and its record beside it, "<file>.rr". It can have a bundle, a
 * folder with the files it names: a new one, `imports/bundles/<id>`, in which the import itself can lie, or a new
 * revision of one that is there, `imports/bundles/<id>/<rev>`. `<id>` and `<rev>` are of ASCII letters, digits, "-",
 * "_" and ".". A record names the `<id>`, and one that replaces another has to keep the `<id>` that names: nothing here
 * looks for a bundle that no record names any more. Between `imports`, which can be a link itself, and a file or a
 * bundle there are only real folders.
 *
 * Only when dsd_managed_current_mode() is DSD_MANAGED_SHARED. Everybody else uses <dsd-neo/app_control/import_files.h>,
 * which works as before and knows nothing of this.
 *
 *     change = dsd_app_import_change_new();          a slot is held, a folder in imports/.staging made
 *     dsd_app_import_put(change, ...);               written and synced there, once for each import
 *     dsd_app_import_take_away(change, ...);
 *     dsd_app_import_commit(change, &left);          kept copies, the lock, comparisons and renames
 *     dsd_app_import_change_free(change);            what was not put in goes
 *
 * - A record goes in before its bundle and file and leaves after them. A program that is stopped half way leaves whole
 *   files: a new record can be over the old file, or without one, and a bundle always has its record. What had been
 *   done by then stays done.
 * - A failure is undone at once. Then every place that was begun with is looked at once more. Is one not certain to be
 *   as it was, nothing is thrown away: the change's folder in imports/.staging stays, with what was there before, and
 *   dsd_app_import_left names the place and the folder.
 * - A record from RadioReference is left only beside a file that is certain to be its import's. The user's own record
 *   is put back beside any file, so that a bundle keeps the one that names it.
 * - The lock between the programs is held for the comparisons and renames, and the mutex of
 *   <dsd-neo/core/managed_file.h> for those of one import at a time. Files are written and copied with neither.
 * - A change holds a slot, but a session of this program that ends can lose it. If another program starts then and
 *   takes the change's folder for a leftover, the commit fails and nothing is changed.
 * - What another program does that asks nobody is seen up to the look right before each rename. The files of a bundle
 *   beside the import are never compared.
 * - A change belongs to one thread, and not to the one that decodes: that waits for no disk.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_CHANGE_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_CHANGE_H_

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/platform/file_compat.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** An import as somebody saw it: its file, its record, and the folder of its bundle. Zero-filled: nothing was there. */
typedef struct {
    dsd_file_mark_t file;
    dsd_file_mark_t record;
    dsd_file_object_t bundle;
} dsd_app_import_seen;

/** @brief See what is at the import @p path and at @p bundle, the folder that comes or goes with it, NULL for none.
 * @return 0; -1 when it cannot be told, or something there is no regular file, or no folder. */
int dsd_app_import_look(const char* path, const char* bundle, dsd_app_import_seen* seen);

/** What an import is to be. Nothing of it is kept. */
typedef struct {
    const char* text; /**< the file's bytes, written as they are */
    size_t len;
    const char* record; /**< the record's text, as dsd_rr_provenance_read() understands it */
    const char* bundle; /**< the folder to put in with it, where nothing is yet; NULL for none */
} dsd_app_import_content;

/** What became of a change. Whatever it is but DONE, nothing was changed, except for what dsd_app_import_left says. */
typedef enum {
    DSD_APP_IMPORT_CHANGE_DONE = 0,
    DSD_APP_IMPORT_CHANGE_NOT_NOW, /**< another program uses one of the files or holds the lock, this one uses what is
                                        to be taken away, or the lock cannot be had at all: dsd_managed_refusal() says
                                        which. The commit can be tried again when the user asks for it. */
    DSD_APP_IMPORT_CHANGE_CHANGED, /**< an import is not as it was seen any more, or not where it was */
    DSD_APP_IMPORT_CHANGE_TAKEN,   /**< where an import is to go is something it must not replace: anything at a place
                                      where nothing was, a file without a record, or, for a RadioReference record, a
                                      file with another kind */
    DSD_APP_IMPORT_CHANGE_FAILED,  /**< the log says why */
} dsd_app_import_outcome;

typedef struct dsd_app_import_change dsd_app_import_change;

/** @brief Begin a change. @return NULL when it cannot be begun: dsd_managed_refusal() says why, "" for too little
 * memory or a folder that cannot be made. */
dsd_app_import_change* dsd_app_import_change_new(void);

/**
 * @brief Put the import @p path in, or over the one that @p seen is.
 *
 * A name that begins with a dot, or ends as a record's does or in "." or a blank, is refused, and so is a
 * RadioReference record with a bundle. No two imports of a change, nor their bundles, may be in one another's place,
 * whatever the case of the letters, and there are at most 4096.
 * @return DONE when it is ready to go in. After anything else the change can only be freed.
 */
dsd_app_import_outcome dsd_app_import_put(dsd_app_import_change* change, const char* path,
                                          const dsd_app_import_seen* seen, const dsd_app_import_content* content);

/** @brief Where to write the files of the bundle of the last dsd_app_import_put(), before the commit, which syncs them.
 * An import that lies in its bundle is there already. @return 0, or -1 when that had none. */
int dsd_app_import_bundle_dir(const dsd_app_import_change* change, char* out, size_t out_size);

/**
 * @brief Take the import @p path away with its record, and with the folder @p bundle, NULL for none.
 *
 * One from RadioReference has no bundle, and none is taken away with it. What is gone already is taken as done: @p seen
 * without a file is a record that was left, whose bundle goes too. A file without a record is the user's own and
 * refused.
 * @return As dsd_app_import_put().
 */
dsd_app_import_outcome dsd_app_import_take_away(dsd_app_import_change* change, const char* path,
                                                const dsd_app_import_seen* seen, const char* bundle);

/**
 * @brief Do all of it, or nothing.
 *
 * A record that cannot be removed after its file is gone is no failure: it is no import any more, and stays
 * until who removes imports finds it (<dsd-neo/app_control/import_list.h>).
 * @param left Optional. After a failure, how many files, records and folders are not certain to be as they were, the
 *             first of them in @c path, and in @c kept the change's folder, which stays then. @c untold: one of them
 *             could not be looked at. Zero-filled otherwise. Somebody else's file that came in between counts too.
 */
dsd_app_import_outcome dsd_app_import_commit(dsd_app_import_change* change, dsd_app_import_left* left);

/** @brief Do what takes the disk's time and needs no lock, once all is put into @p change with the files of its bundles:
 * for dsd_app_import_commit_locked(), which looks at everything again. @return As dsd_app_import_commit(), but that
 * nothing is changed yet. */
dsd_app_import_outcome dsd_app_import_prepare(dsd_app_import_change* change);

/** @brief The same for one who holds the lock between the programs (dsd_managed_lock(), not shared). Nothing that this
 * program's own session uses is changed either. What is replaced is copied with the lock held then, where there are no
 * hard links, and the new bundles are synced, unless dsd_app_import_prepare() has done both. */
dsd_app_import_outcome dsd_app_import_commit_locked(dsd_app_import_change* change, dsd_app_import_left* left);

/**
 * @brief What @p change put in at @p path, once its commit is DONE: the marks of the very file and record that were
 * staged, which a rename keeps. So they stay true when somebody else has been there since.
 * @param seen Receives them, without a bundle; zero-filled otherwise.
 * @return 0; -1 when nothing was put in there.
 */
int dsd_app_import_installed(const dsd_app_import_change* change, const char* path, dsd_app_import_seen* seen);

/** @brief End @p change (NULL is nothing) and remove what of it was not put in. */
void dsd_app_import_change_free(dsd_app_import_change* change);

/** What is about to be done, for a test: between two files, or to the first. */
typedef enum {
    DSD_APP_IMPORT_STEP_WRITE,  /**< a file written for the change */
    DSD_APP_IMPORT_STEP_KEEP,   /**< a second name or a copy made of what is to be replaced */
    DSD_APP_IMPORT_STEP_SYNC,   /**< a bundle, or the folder of what was moved, synced */
    DSD_APP_IMPORT_STEP_LOCK,   /**< the lock between the programs asked for */
    DSD_APP_IMPORT_STEP_MOVE,   /**< something moved in or away */
    DSD_APP_IMPORT_STEP_BACK,   /**< the same undone */
    DSD_APP_IMPORT_STEP_STAY,   /**< the change's folder marked to stay (DSD_MANAGED_STAGING_KEEP) */
    DSD_APP_IMPORT_STEP_REMOVE, /**< the change's folder removed */
} dsd_app_import_step;

/** What a test has become of it. */
typedef enum {
    DSD_APP_IMPORT_STEP_GO = 0,
    DSD_APP_IMPORT_STEP_FAIL,          /**< not done, and failed with the errno the hook left */
    DSD_APP_IMPORT_STEP_DONE_BUT_FAIL, /**< done, and reported as failed */
} dsd_app_import_fate;

#ifdef DSD_NEO_TEST_HOOKS
typedef dsd_app_import_fate (*dsd_app_import_step_fn)(dsd_app_import_step step, const char* from, const char* to);

/** @brief Ask @p fn before each step from now on, which can also end the program there; NULL ends it. */
void dsd_app_import_change_steps_for_test(dsd_app_import_step_fn fn);

/** @brief Keep what is replaced by copies, as on Windows and where there are no hard links, while @p on is set. */
void dsd_app_import_change_copies_for_test(int on);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_CHANGE_H_ */
