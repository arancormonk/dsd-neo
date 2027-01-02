// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The talkgroup list and the channel map of a RadioReference system put into the shared imports together: a new
 * import, and new texts for one that is there. For the terminal, whose names for the two are "<stem> group.csv" and
 * "<stem> chan.csv".
 *
 * Everything goes in with one change (<dsd-neo/app_control/import_change.h>), records first, or nothing does. A program
 * that is ended in the middle of replacing a pair leaves each file whole, but maybe a new one beside an old one, and one
 * beside the record of the other import, since the record goes first: to import again puts that right.
 *
 * Only with files that are shared (DSD_MANAGED_SHARED). These wait for other programs and for the disk: on a thread that
 * may, never on the one that draws or the one that decodes.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_PAIRS_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_PAIRS_H_

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** One of the two files. */
typedef struct {
    const char* text; /**< NULL: RadioReference has nothing for it */
    size_t len;
    const dsd_import_record* record; /**< with its kind, system, sites and how to start the system, also without text */
} dsd_app_library_half;

/** What is to be imported. Nothing of it is kept. */
typedef struct {
    const char* stem; /**< what both names begin with */
    /** The stem is "<system> - <site>", the terminal's own form: an earlier pair of that name whose two records name
     * the same sites is replaced, and so is an earlier file alone when this is one text with the same bytes. Else, and for
     * any other pair, it is a new import with a number of its own. */
    int may_replace;
    /** A half without text that the earlier import has stays, if the session takes it: its record gets the new way to
     * start the system. Not for a list whose channel map is the list itself: that import is a new one then. */
    int may_keep;
    const char* keep_refusal; /**< why the session does not take one that stays; NULL when it does */
    dsd_rr_protocol protocol; /**< of the system: one that stays has no other */
    dsd_app_library_half group;
    dsd_app_library_half chan;
} dsd_app_library_pair;

/** New text for a file that is there. */
typedef struct {
    const dsd_app_import_entry* there; /**< as the user saw it before anything was fetched */
    const char* text;
    size_t len;
    const dsd_rr_provenance*
        record; /**< with @c policy, what dsd_rr_refresh_build() gave; the rest of the record stays */
    int policy;
} dsd_app_library_renewal;

typedef enum {
    DSD_APP_LIBRARY_PAIR_DONE = 0,
    DSD_APP_LIBRARY_PAIR_NOT_NOW,    /**< another program uses one of the files or holds the lock: @c refusal */
    DSD_APP_LIBRARY_PAIR_NO_IMPORTS, /**< the folder `imports` cannot be read */
    DSD_APP_LIBRARY_PAIR_NO_LIBRARY, /**< the library cannot be read, so nobody knows which names it has */
    DSD_APP_LIBRARY_PAIR_NO_NAME,    /**< all numbers are taken */
    DSD_APP_LIBRARY_PAIR_TOO_LONG,   /**< the path of such a file would be longer than one can be */
    DSD_APP_LIBRARY_PAIR_NO_MEMORY,
    DSD_APP_LIBRARY_PAIR_KEEP_REFUSED, /**< a file would stay, and the session does not take it: @c keep_refusal */
    DSD_APP_LIBRARY_PAIR_NOT_KEPT,     /**< a file would stay, and could not be copied: @c refusal says why */
    DSD_APP_LIBRARY_PAIR_CHANGED,      /**< a file is not as it was seen any more */
    DSD_APP_LIBRARY_PAIR_UNUSABLE,     /**< a new text has no row that can be used */
    DSD_APP_LIBRARY_PAIR_FAILED,       /**< the log says why */
} dsd_app_library_pair_outcome;

/** What became of it. Unless it is DONE nothing was changed, but for what @c left says. */
typedef struct {
    dsd_app_library_pair_outcome outcome;
    char refusal[192];        /**< dsd_managed_refusal(), to follow "the file is"; of NOT_KEPT the system's reason */
    dsd_app_import_left left; /**< dsd_app_import_commit() */
    /* Of an import that is DONE: */
    char group_path[DSD_APP_IMPORT_PATH_MAX]; /**< "" for none */
    char chan_path[DSD_APP_IMPORT_PATH_MAX];
    int group_stays; /**< the file of the earlier import is in use still */
    int chan_stays;
    int not_told; /**< what was put in could not be looked up: nobody can hold it, so no session may get it */
    dsd_app_import_seen group_seen; /**< what was put there, for dsd_app_import_hold(), whoever has been there since */
    dsd_app_import_seen chan_seen;
} dsd_app_library_pair_result;

/**
 * @brief Import @p pair, which has at least one text.
 *
 * No name is taken that a saved system, a scan list or a profile has, also of a file that is not there. When another
 * program is faster with a name, or changes the pair that would be replaced, it is decided anew.
 */
void dsd_app_library_pair_install(const dsd_app_library_pair* pair, dsd_app_library_pair_result* result);

/** @brief Put the new texts of @p count files in place, all or none, each over the very file and record that was seen.
 */
void dsd_app_library_pair_renew(const dsd_app_library_renewal* files, size_t count,
                                dsd_app_library_pair_result* result);

/** @brief Save the system of @p installed, an import that is DONE, as a saved system of the library.
 *
 * On the radio of the record that this session was started from, as it was then; else on that of @p session, and when it
 * runs on none on the one that config.ini names.
 * Nothing is saved when a saved system names one of the two files already, as when the import went over an earlier one;
 * of an import without files, when there is the same system. Nor when a file is another one by then than was put in, or
 * without a library, or while its systems or settings cannot be read whole. Nor when the extra options that are set for
 * all systems choose the receiver: another one would get what is saved for this one, as the power for its antenna.
 *
 * @param record That of either half, which says how to start the system, for an import without files.
 * @param session This session's input, as a config of it would be saved; null when that is not known, and for a replay.
 * @param bias_tee Whether @p session has an RTL-SDR's bias tee on, which a config does not say. It is saved as on or off.
 * @param out Receives a sentence, "Saved as ..." or why it is not saved; "" when there is nothing to say.
 * @return 1 when it says that a file is another one by then, which the caller can have said already; else 0.
 */
int dsd_app_library_pair_save_system(const dsd_app_library_pair_result* installed, const dsd_import_record* record,
                                     const dsdneoUserConfig* session, int bias_tee, char* out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_PAIRS_H_ */
