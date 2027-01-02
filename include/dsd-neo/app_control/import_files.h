// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The imports directory's reads and writes a frontend asks for: list its generated CSVs with their provenance
 * sidecars, write and replace an import's files, read and write a sidecar, delete an import (issue #672).
 *
 * The terminal's CSV picker, Imported Systems browser and RadioReference import wizard select and call these; they do
 * no file I/O themselves (the "menu callbacks call app-control services" rule, docs/code_map.md). Each runs on the
 * caller's thread and touches no decoder struct. A generated CSV's sidecar is "<csv path>.rr"
 * (dsd_rr_provenance_write()).
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_FILES_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_FILES_H_

#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Longest path, terminator included, a listed import can carry; a longer one is skipped, never shortened. */
#define DSD_APP_IMPORT_PATH_MAX 1024

/** @brief Which files a stored CSV and its sidecar were at one look, each zero-filled for none (dsd_path_file_mark()).
 * An edit in place of the same length within one tick of the file system's clock does not show. */
typedef struct {
    dsd_file_mark_t csv;
    dsd_file_mark_t sidecar;
} dsd_app_import_marks;

/**
 * @brief One listed import: @p path is "<dir><sep><name>", @p name the bare file name, @p prov its parsed sidecar, @p
 * marks which files both were right before that was read. All four are good only for the call.
 * @return 0 to go on, non-zero to stop the walk.
 */
typedef int (*dsd_app_import_visit_fn)(const char* path, const char* name, const dsd_rr_provenance* prov,
                                       const dsd_app_import_marks* marks, void* user);

/**
 * @brief Walk the directory @p dir and hand @p visit each ".csv" that has a readable provenance sidecar, in the order
 * the platform lists them. A file without one is skipped (its kind is unknown, and it cannot be refreshed), as is a
 * name whose path would not fit DSD_APP_IMPORT_PATH_MAX.
 * @return 0 when the directory was walked (to its end or until @p visit stopped it); 1 when it does not exist, the
 * first-run state before any import; -1 when it exists but could not be listed (entries already visited stand), or for
 * a NULL or empty @p dir or a NULL @p visit.
 */
int dsd_app_imports_list(const char* dir, dsd_app_import_visit_fn visit, void* user);

/** @brief Room for what the names of a pair have in common, terminator included; a longer one is no half of a pair. */
#define DSD_APP_IMPORT_STEM_MAX 256

/**
 * @brief Which half of a RadioReference pair the stored import @p csv_path is: "<stem> group.csv", the talkgroup list,
 * or "<stem> chan.csv", the channel map. Two halves with one stem in one folder are a pair.
 *
 * The system id does not tell a pair: one system is stored once for each of its sites.
 * @param prov    Its record, which has to have a system id, and the kind that the name says.
 * @param is_chan Receives 1 for the channel map, else 0.
 * @param stem    Receives the stem; untouched when it is no half.
 * @return 0; -1 when it is no half, or the stem does not fit in @p stem_size: a part of it would pass for another.
 */
int dsd_app_import_half_of(const char* csv_path, const dsd_rr_provenance* prov, int* is_chan, char* stem,
                           size_t stem_size);

/**
 * @brief Create the imports directory (dsd_user_imports_dir()) and its parents with mode 0700.
 * @return 0 when it exists afterwards, -1 otherwise.
 */
int dsd_app_imports_dir_create(void);

/** @brief Asked on the changing thread before each change of an import here: NULL when it may go on, else what the user
 * can do, or why there is nothing to do: "free some space and try again". It does not wait. */
typedef const char* (*dsd_app_imports_guard_fn)(void);

/** @brief Has every change here ask @p guard first, before the program has other threads; NULL for none. That is for a
 * program on its own lists, which others can make a library of meanwhile (<dsd-neo/app_control/library_start.h>). */
void dsd_app_imports_set_guard(dsd_app_imports_guard_fn guard);

/** @brief Whether nothing at @p path, a file or a folder, may be changed now whoever uses it: the guard says so, or
 * there is no lock between the programs. To be asked before a folder is made for an import. dsd_managed_refusal() says
 * why, to follow "the folder is". */
int dsd_app_imports_held(const char* path);

/** @brief What dsd_app_import_remove() did. */
typedef enum {
    DSD_APP_IMPORT_ORPHAN_LEFT = -2, /**< there was no CSV, and the sidecar left without one could not be removed */
    DSD_APP_IMPORT_KEPT = -1,        /**< the CSV could not be removed; it and its sidecar are as they were */
    DSD_APP_IMPORT_ABSENT = 0,       /**< there was no CSV; a sidecar left without one is gone too */
    DSD_APP_IMPORT_REMOVED = 1,      /**< both are gone */
    DSD_APP_IMPORT_SIDECAR_LEFT = 2, /**< the CSV is gone, its sidecar "<csv path>.rr" could not be removed */
} dsd_app_import_removal;

/**
 * @brief Delete one stored import: the CSV @p csv_path, and only once that is gone its sidecar, without which the
 * browser would not list a CSV that stayed. The log names what could not be removed. A sidecar path that would not fit
 * is left alone rather than shortened, since a shortened path names a different file. A CSV another program uses stays.
 * @return As dsd_app_import_removal says; DSD_APP_IMPORT_ABSENT for a NULL or empty path.
 */
dsd_app_import_removal dsd_app_import_remove(const char* csv_path);

/** @brief One half of a stored import that is to be deleted: its CSV, "" for a half it does not have, and which files
 * that and its sidecar were in the list the user chose it from. */
typedef struct {
    char path[DSD_APP_IMPORT_PATH_MAX];
    dsd_app_import_marks seen;
} dsd_app_import_delete_half;

/** @brief A stored import to delete (DSD_APP_CMD_IMPORT_DELETE), by value: no pointer to its maker's memory in it. */
typedef struct {
    uint32_t request; /**< the sender's id for it, which its result carries (dsd_app_import_delete_result) */
    char name[128];   /**< what the user knows it by; the messages cut it to fit */
    dsd_app_import_delete_half group;
    dsd_app_import_delete_half chan;
} dsd_app_import_delete_payload;

/** @brief Room for the message of dsd_app_import_delete(), terminator included. */
#define DSD_APP_IMPORT_DELETE_TEXT_MAX 128

/**
 * @brief Delete the import @p import with its sidecars, in one claim and one hold of the managed-file lock.
 *
 * Each of its four files has to be the one that was listed, or not there any more. When one is anything else (another
 * file, a link, a folder, or something that cannot be looked at), or another program uses one, all stay. A CSV that
 * will not go keeps its sidecar, as with dsd_app_import_remove(). Whoever calls this knows that no session uses either
 * CSV.
 * @param text Receives what was done, as a sentence that names what is still there.
 * @return 0 when nothing of it is left, -1 otherwise.
 */
int dsd_app_import_delete(const dsd_app_import_delete_payload* import, char* text, size_t text_size);

/** @brief One file of an import: @p len bytes of @p text for the CSV @p path, and the sidecar to write beside it. */
typedef struct {
    const char* path;
    const char* text;
    size_t len;
    const dsd_rr_provenance* prov;
    /** Not NULL: the CSV stays as it is, @c text is not read, and only its sidecar is written, if both files are still
     * these. */
    const dsd_app_import_marks* stays;
} dsd_app_import_file;

/** @brief Nothing was changed: another program uses the file or holds the lock, or the guard says no
 * (dsd_app_imports_set_guard()). dsd_managed_refusal() (<dsd-neo/core/managed_share.h>) says which, to follow "the file
 * is". */
#define DSD_APP_IMPORT_NOT_NOW     (-5)

/** @brief Most files one dsd_app_import_install() takes: an import's group list and its channel map. */
#define DSD_APP_IMPORT_INSTALL_MAX 2U

/** @brief What a failed dsd_app_import_install() could not put back as it was. */
typedef struct {
    size_t count; /**< how many paths, CSVs and sidecars; 0: all are as they were */
    int untold; /**< of the first: what it holds, or what @c kept holds now, is not certain. Else @c kept has what it held, or,
                     with none, the import's own file is there and could not be removed. */
    char path[DSD_APP_IMPORT_PATH_MAX + 4]; /**< the first of them */
    char
        kept[DSD_APP_IMPORT_PATH_MAX + 32]; /**< the file kept of what that path held before; "" when it held nothing */
} dsd_app_import_left;

/**
 * @brief Put an import's CSVs and their sidecars in place, all of them or none.
 *
 * Every file is first written through a private temp sibling, synced (binary: the generator's '\n' stays '\n' on
 * Windows). Then, under the managed-file lock (<dsd-neo/core/managed_file.h>), so it never lands inside the decoder's
 * check and rewrite of the same group list, what each path holds is kept aside and the new files are moved in. When
 * any step fails, every path is put back as it was: a re-import that fails leaves the import it would have replaced. A
 * sidecar goes in before its CSV and is put back after it, so a program killed in between leaves no CSV without one. A
 * path that holds anything but a regular file (a link, a folder), that dsd_app_import_path_conflicts() with the file's
 * sidecar, or whose file changed since it was kept aside, is such a failure; a CSV is looked at once more right before
 * its sidecar goes in. The paths name different files.
 *
 * Putting back touches only what is still the installed file: the same file object, size, time and content. A file someone
 * edited or put there meanwhile stays, and so does the kept one of what the path held before; the log and @p left name
 * both, as they do when putting back fails. The sidecar that is there afterwards is the CSV's: someone else's bytes
 * have none, and what the sidecar's path held is kept beside them; an installed CSV that will not go keeps its own.
 * @param left Optional. Receives what a failure could not put back; zero-filled otherwise.
 * @return 0 when all are in place; DSD_APP_IMPORT_NOT_NOW, with nothing changed; -1 when not, with nothing changed but
 * what @p left says (also for a NULL @p files, a
 * @p count of 0 or above DSD_APP_IMPORT_INSTALL_MAX, a file with no path, text or sidecar, one that @c stays and
 * is not what it was, or two of one path). A temp file that
 * could not be removed is named in the log.
 */
int dsd_app_import_install(const dsd_app_import_file* files, size_t count, dsd_app_import_left* left);

/** @brief A stored import's CSV as one read saw it: size, modification time and a digest of its bytes. */
typedef struct {
    int read; /**< 1 when the file was read, 0 when it could not be. */
    int64_t size;
    int64_t mtime_s;
    int32_t mtime_ns;
    uint64_t digest;
} dsd_app_import_identity;

/**
 * @brief Read what the stored CSV @p path holds now, for a later dsd_app_import_replace_checked() to compare.
 * Takes the managed-file lock for the read.
 * @return 0 on success; -1 when it is missing, no regular file, not readable whole or no longer the file at @p path once
 * read, with @p out saying so.
 */
int dsd_app_import_identity_read(const char* path, dsd_app_import_identity* out);

/**
 * @brief Replace the stored import @p path with @p len bytes of @p text, but only when the new text validates as a
 * channel map (@p is_chan) or a group list with at least one accepted row: it is staged in a private temp sibling,
 * checked there, then swapped in under the managed-file lock, as dsd_app_import_install() does.
 * @param expected What the file held when the refresh began (dsd_app_import_identity_read()), compared under the lock
 *                 just before the swap; NULL replaces whatever is there.
 * @return 0 when replaced; -1 when the staging file could not be written or moved; -2 when it was written but did not validate;
 * -3 when the file is no longer the @p expected one (edited, replaced or removed since); -4 when the move was reported as
 * failed and it cannot be told whether it happened; DSD_APP_IMPORT_NOT_NOW. The stored file is untouched in every other
 * failure case.
 */
int dsd_app_import_replace_checked(const char* path, const char* text, size_t len, int is_chan,
                                   const dsd_app_import_identity* expected);

#ifdef DSD_NEO_TEST_HOOKS
/**
 * @brief Make a step of the next dsd_app_import_install() calls fail: -1 (the default) none, n >= 0 the (n+1)-th. The
 * steps of an install of N files, in order: CSV and sidecar staged for each (2N), what each path holds kept aside (2N),
 * each moved in, a sidecar before its CSV (2N). A CSV that @c stays has none.
 */
void dsd_app_import_fail_step_for_test(int n);

/** @brief Install as on a file system with no hard links, by copies, while @p on is set. */
void dsd_app_import_without_links_for_test(int on);

/** @brief A moment at which dsd_app_import_stop_for_test()'s function is called, with the paths it is given. */
typedef enum {
    DSD_APP_IMPORT_STOP_COPYING, /**< a path's file was read for a copy, and is still open: the path, the copy */
    DSD_APP_IMPORT_STOP_KEPT,    /**< what a path holds was kept aside: the path, the kept file */
    DSD_APP_IMPORT_STOP_RENAME,  /**< a file is about to be renamed: its name, the new one */
    DSD_APP_IMPORT_STOP_UNDO,    /**< a path is about to be put back: the path, the kept file or "" */
    DSD_APP_IMPORT_STOP_READ,    /**< a file was read whole, and is still open: its path, "" */
} dsd_app_import_stop;

typedef void (*dsd_app_import_stop_fn)(dsd_app_import_stop stop, const char* from, const char* to);

/** @brief Call @p fn at each dsd_app_import_stop from now on; NULL ends it. */
void dsd_app_import_stop_for_test(dsd_app_import_stop_fn fn);
#endif

/**
 * @brief Read the sidecar of the generated CSV @p csv_path (dsd_rr_provenance_read()).
 * @return 0 on success, -1 when it is absent, unreadable or malformed.
 */
int dsd_app_import_provenance_read(const char* csv_path, dsd_rr_provenance* out);

/**
 * @brief Write the sidecar of the generated CSV @p csv_path atomically (dsd_rr_provenance_write()).
 * @return 0 on success, -1 on failure.
 */
int dsd_app_import_provenance_write(const char* csv_path, const dsd_rr_provenance* prov);

/**
 * @brief Whether the CSV path @p path is spoken for by something other than this import: a file is there and its
 * sidecar is missing (a hand-made file) or names another system (@p sid) or other sites (@p site_ids, the import
 * plan's site list). One system is stored once per site, so the same system with other sites is another stored import.
 * @return 0 when @p path is free (an orphan sidecar with no CSV does not count) or holds this same import, which a
 * re-import overwrites in place; 1 otherwise.
 */
int dsd_app_import_path_conflicts(const char* path, int sid, const char* site_ids);

/**
 * @brief Whether the CSV at @p path can stay in use as the @p kind ("group" or "chan") of an import that has none
 * itself: its sidecar is of that kind, of this same import (as dsd_app_import_path_conflicts() tells it) and names no
 * other protocol than @p protocol, and the file loads with at least one usable row. Holds the managed-file lock while
 * it reads.
 * @param out Receives its sidecar.
 * @param marks Receives what both files were, for dsd_app_import_file::stays.
 * @return 1 when it can; 0 when no file is there; -1 when one is that cannot.
 */
int dsd_app_import_half_usable(const char* path, const char* kind, int sid, const char* site_ids,
                               dsd_rr_protocol protocol, dsd_rr_provenance* out, dsd_app_import_marks* marks);

/**
 * @brief Find which numbers of the import name @p base are taken in the folder @p dir, by one walk through it.
 * @param taken Entry n, below @p count, is set to 1 when "<base> (n) group.csv" or "<base> (n) chan.csv" is there,
 *              entry 1 for the name without a number, and the others to 0. A folder that cannot be listed has none.
 * @return How many such files there are.
 */
int dsd_app_import_numbers_taken(const char* dir, const char* base, unsigned char* taken, size_t count);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_FILES_H_ */
