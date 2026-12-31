// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief All imports of the programs that share their files, each with its record, and what an import may become of it.
 *
 * An import is a file with a record beside it (<dsd-neo/runtime/import_record.h>), right in `<config dir>/imports` or
 * in `imports/bundles/<id>`. It is found by its record, whatever its own name ends in. Not found are the names no
 * import can have (<dsd-neo/app_control/import_change.h>) and what is behind a link; `imports` can be one itself.
 *
 * Paths are taken as they are spelled, never expanded, and are made from dsd_managed_config_dir(), so that a saved
 * system can name the same file in another way. Not for the thread that decodes: that waits for no disk. It is refused
 * where dsd_managed_is_decoding() knows it, with files that are shared (DSD_MANAGED_SHARED).
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_LIST_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_LIST_H_

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/runtime/import_record.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** What a file and its record are together. */
typedef enum {
    DSD_APP_IMPORT_VALID = 0,  /**< an import */
    DSD_APP_IMPORT_NO_RECORD,  /**< a file of the user's own, which nothing here replaces or removes, or none at all */
    DSD_APP_IMPORT_UNREADABLE, /**< there is a record, but it cannot be read or understood; or it can, and nobody can
                                    tell what the file is, or it is a link or a folder, or it is in a bundle that its
                                    record does not name, or may be. To be shown as "cannot be read", with its name. */
    DSD_APP_IMPORT_FILE_GONE,  /**< the record of an import whose file is certainly not there */
} dsd_app_import_state;

/** An import as it was at one look. */
typedef struct {
    char path[DSD_APP_IMPORT_PATH_MAX]; /**< of the file */
    dsd_app_import_state state;
    dsd_app_import_seen seen; /**< for a change: which file, record and folder of a bundle this is about */
    dsd_import_record record; /**< zero-filled unless the state is VALID or FILE_GONE, or its file is the trouble */
} dsd_app_import_entry;

/** @brief Look at the import @p path alone. Where no import is looked for there is none (NO_RECORD, nothing seen). With
 * the lock between the programs (dsd_managed_lock()) both of its files are of one import; without, a change can come in
 * between, which a commit with @c seen then notices. */
dsd_app_import_state dsd_app_import_read(const char* path, dsd_app_import_entry* out);

/** @brief What to call @p entry: the name in its record, or that of the file. Good as long as @p entry is. */
const char* dsd_app_import_shown_name(const dsd_app_import_entry* entry);

/** The imports in the order of their paths. Zero-filled: none. */
typedef struct {
    dsd_app_import_entry* entries;
    size_t count; /**< how many can be shown: VALID and UNREADABLE */
    size_t gone;  /**< how many FILE_GONE follow them in @c entries: for who clears what names them and removes them */
} dsd_app_import_list;

/** What became of dsd_app_import_list_read() and dsd_app_import_names_read(). */
typedef enum {
    DSD_APP_IMPORTS_READ = 0,
    DSD_APP_IMPORTS_BUSY,   /**< another program holds the lock: worth another try */
    DSD_APP_IMPORTS_FAILED, /**< nobody knows what is there: a folder that cannot be listed, a path that is too long,
                                 too little memory, or nothing is shared (dsd_managed_share()). The log says why. */
} dsd_app_imports_answer;

/**
 * @brief Read all imports, waiting up to a quarter of a second for other programs.
 *
 * A folder `imports` that was never made is an empty list. After anything but DSD_APP_IMPORTS_READ @p out is empty too,
 * and says nothing about what is there: nothing may be cleared because of it.
 *
 * Nothing is changed. The record of an import whose file is gone stays, and a new import can go over it with a record
 * of its own, unless it names a bundle. Who removes imports takes it away: that needs the lock, and to know who names a
 * file and which bundle belongs to whom. Until then a file that somebody puts there by hand is taken for the import, as
 * an edit of the old one would be.
 * @param out Receives what dsd_app_import_list_free() takes.
 */
dsd_app_imports_answer dsd_app_import_list_read(dsd_app_import_list* out);

/**
 * @brief dsd_app_import_list_read() of the config folder @p config_dir for a program that does not share yet, and makes
 * the first library of what is there.
 *
 * It takes no lock: the caller keeps others from changing the imports. The paths are those that this program is given
 * once it shares that folder. Never DSD_APP_IMPORTS_BUSY.
 *
 * A library is made once, so this fails as a whole when a record or a file cannot be read now for a reason that lies
 * outside of it: no right, a disk error, too little memory, somebody who holds it. UNREADABLE are only those that are
 * wrong in themselves. A record is read; its file is looked at and not opened, so one that nobody may read is VALID.
 */
dsd_app_imports_answer dsd_app_import_list_read_in(const char* config_dir, dsd_app_import_list* out);

/** @brief Free what @p list holds, and empty it. */
void dsd_app_import_list_free(dsd_app_import_list* list);

/**
 * @brief Find the RadioReference pairs among @p entries: a talkgroup list and a channel map by the rule of
 * dsd_app_import_half_of(), both VALID, in one folder as their paths are spelled, and with one system id.
 * @param other Receives for each of the @p count entries the place of the other file of its pair, or its own place when
 *              it is in none.
 */
void dsd_app_import_pairs(const dsd_app_import_entry* entries, size_t count, size_t* other);

/** What a file is to become, with its record. Nothing of it is kept. */
typedef struct {
    const char* text; /**< the file's bytes, written as they are */
    size_t len;
    const dsd_import_record* record; /**< a name that is the file's own is left out */
    const char* revision;            /**< a folder to be made in the bundle that is there; NULL for none */
} dsd_app_import_wanted;

/**
 * @brief dsd_app_import_put() of @p wanted at @p path, over the import @p there, NULL where nothing is.
 *
 * A bundle is the one its record names. One that is there keeps its name: an import that is replaced has to have it in
 * its new record too, or nobody would find the folder again. A record that names a new one makes the folder: the caller
 * gives it an id that no record has, whose folder may be missing (dsd_app_import_list_read() knows them). The files of
 * a new bundle or revision go to dsd_app_import_bundle_dir(). A bundle that stays is not compared at the commit:
 * whoever changes it changes the record too, and that is.
 * @return As dsd_app_import_put(). TAKEN also when @p there cannot be read, FAILED also for a record that cannot be
 *         written or has another bundle.
 */
dsd_app_import_outcome dsd_app_import_put_record(dsd_app_import_change* change, const char* path,
                                                 const dsd_app_import_entry* there,
                                                 const dsd_app_import_wanted* wanted);

/**
 * @brief dsd_app_import_take_away() of @p entry with its bundle.
 *
 * For who knows that nothing names a file of either any more: no saved system, scan list or profile, and no second
 * record the same bundle, as a copy made by hand has.
 *
 * Also of one that is UNREADABLE. It takes a bundle only when it lies in it. A record that was not understood is read
 * again, and one that was, and names a bundle elsewhere, has to be read again by the caller: that is CHANGED, as it is
 * when the record is another one, is understood by now, or cannot be opened. One in a bundle whose record has a system
 * id, which only somebody's hand can have made, cannot be taken away with this.
 */
dsd_app_import_outcome dsd_app_import_take_away_entry(dsd_app_import_change* change, const dsd_app_import_entry* entry);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_LIST_H_ */
