// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the terminal needs of the shared library (<dsd-neo/app_control/library.h>, C++) to remove imports: who
 * uses them, for its question, and the removal itself once the user has agreed.
 *
 *     removal = dsd_app_library_removal_new(entries, count);
 *     dsd_app_library_removal_ask(removal);      then the question, with dsd_app_library_removal_users()
 *     dsd_app_library_removal_go(removal);       ASK again: somebody new uses them, so the question comes again
 *     dsd_app_library_removal_free(removal);
 *
 * Only with files that are shared (DSD_MANAGED_SHARED). Asking and removing wait for other programs and for the disk:
 * on a thread that may, never on the one that draws or the one that decodes. A removal belongs to one thread at a time.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_IMPORTS_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_IMPORTS_H_

#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** What somebody who uses an import does when it is to go. */
typedef enum {
    DSD_APP_LIBRARY_LETS_GO = 0,    /**< a saved system or a scan list: it loses the file if the user agrees */
    DSD_APP_LIBRARY_HOLDS_PROFILE,  /**< a decryption profile: the user changes that first */
    DSD_APP_LIBRARY_HOLDS_THROUGH,  /**< it names the file in the imported list @c through */
    DSD_APP_LIBRARY_HOLDS_UNKNOWN,  /**< the import cannot be read: nobody knows what would be lost with it */
    DSD_APP_LIBRARY_HOLDS_UNPLACED, /**< it, or the list @c through, names a file, and nobody can tell which */
} dsd_app_library_hold;

/** Room for a name, terminator included; a longer one is cut between two letters. */
#define DSD_APP_LIBRARY_NAME_MAX 256

/** Somebody who uses one of the imports. */
typedef struct {
    dsd_app_library_hold hold;
    char name[DSD_APP_LIBRARY_NAME_MAX];    /**< what the user calls it; "" when it has no name */
    char through[DSD_APP_LIBRARY_NAME_MAX]; /**< the name of that import; "" for none */
    int is_new;                             /**< the last question did not name them, or not for this file */
    int ends_site;                          /**< a saved system that loses its RadioReference site with the file */
} dsd_app_library_user;

/** What came of a question or a removal. */
typedef enum {
    DSD_APP_LIBRARY_ASK = 0,        /**< nothing was changed; the users are who the question has to name */
    DSD_APP_LIBRARY_REMOVED,        /**< all of them are gone, files and records */
    DSD_APP_LIBRARY_USED_HERE,      /**< this program's session uses one, or has used it */
    DSD_APP_LIBRARY_USED_ELSEWHERE, /**< another program does: dsd_app_library_removal_refusal() */
    DSD_APP_LIBRARY_CHANGED,        /**< one is not as it was listed any more */
    DSD_APP_LIBRARY_REPLACED,       /**< it is another library than the one that was asked */
    DSD_APP_LIBRARY_BUSY,       /**< another program holds the lock, or was faster, twice: worth another try later */
    DSD_APP_LIBRARY_NOT_READ,   /**< the library cannot be read, or is not there: nobody knows who uses them */
    DSD_APP_LIBRARY_READ_ONLY,  /**< the library cannot be changed here; the log says why */
    DSD_APP_LIBRARY_FAILED,     /**< nothing was changed; the log says why */
    DSD_APP_LIBRARY_UNFINISHED, /**< somebody has let go already, or may have, a file or a record is still there, or
                                   dsd_app_library_removal_left() names something: list anew and remove the rest */
} dsd_app_library_outcome;

typedef struct dsd_app_library_removal dsd_app_library_removal;

/** @brief Begin the removal of the @p count imports @p entries, which are copied.
 * @return NULL for too little memory. */
dsd_app_library_removal* dsd_app_library_removal_new(const dsd_app_import_entry* entries, size_t count);

/** @brief Find out who uses them. Nothing is changed. */
dsd_app_library_outcome dsd_app_library_removal_ask(dsd_app_library_removal* removal);

/** @brief Remove them, if nobody uses them but who was named by the last answer DSD_APP_LIBRARY_ASK. Those let go
 * first. */
dsd_app_library_outcome dsd_app_library_removal_go(dsd_app_library_removal* removal);

/** @brief Who uses them, each saved system, scan list and profile once: those who hold them first, then those whom the
 * question before this one did not name.
 * @param users Receives them, good until the next call but for the free functions here.
 * @return How many; 0 unless the last answer was DSD_APP_LIBRARY_ASK. */
size_t dsd_app_library_removal_users(const dsd_app_library_removal* removal, const dsd_app_library_user** users);

/** @brief After DSD_APP_LIBRARY_USED_ELSEWHERE: "in use by the desktop window", to follow "the file is". */
const char* dsd_app_library_removal_refusal(const dsd_app_library_removal* removal);

/** @brief After a failure: what is not certain to be as it was, and where that is kept (dsd_app_import_commit()). */
const dsd_app_import_left* dsd_app_library_removal_left(const dsd_app_library_removal* removal);

/** @brief Forget @p removal (NULL is nothing). */
void dsd_app_library_removal_free(dsd_app_library_removal* removal);

#ifdef DSD_NEO_TEST_HOOKS
/** @brief How long the library is waited for from now on, in place of a quarter of a second: a test of anything else
 * must not end in BUSY on a slow machine. */
void dsd_app_library_wait_for_test(unsigned int wait_ms);

/** @brief Call @p fn right before a question or a removal that was too busy is tried once more; NULL ends it. */
void dsd_app_library_before_retry_for_test(void (*fn)(void));
#endif

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_IMPORTS_H_ */
