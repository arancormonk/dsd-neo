// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Free names for new imports right in `<config dir>/imports`, for the programs that share their files.
 *
 *     dsd_app_import_names_read(&names);          what is there now
 *     dsd_app_import_names_add(names, ...);       each file that a saved system or scan list names
 *     dsd_app_import_names_file(names, ...);      any number of these, each a name of its own
 *     dsd_app_import_names_free(names);
 *
 * A name is free when there is no such file and no record beside it, no saved system or scan list names it, and it was
 * not given out here before. A RadioReference pair has both of its names at once. The record of an import whose file is
 * gone takes no name (dsd_app_import_read() at the path says so, and a change puts the new record over it). Nothing is
 * reserved: when another program is faster the change is refused (DSD_APP_IMPORT_CHANGE_TAKEN), and the names are read
 * again.
 *
 * A name is what was asked for, or that with " (2)" to " (9999)" before its ending. It is changed where a system could
 * not have it, on every system alike: "_" is put for a control character, for < > : " / \ | ? * and for bytes that are
 * no UTF-8; for "$" and "~", which stand for something else in a path; for a "." in front; and before the name of a
 * device (CON, NUL, COM1). Blanks in front, and blanks and dots at the end, go. "bundles" is never given: that is a
 * folder. It has at most DSD_APP_IMPORT_NAME_MAX bytes, cut between two letters. The whole name goes to the record
 * (dsd_import_record_set_name()).
 *
 * Which names are one is for the file system to say, and it is asked about all that lies in `imports`. Of names without
 * a file two are one when they differ in the case of A to Z alone. And while a file that a saved system names is
 * missing, every name that has letters outside of ASCII too, and the same digits, is taken for it: a number that was
 * not needed, rather than a file at the place of another. Of two names given out here that differ in the case or the
 * accents of such letters nothing is said: where the file system takes them for one, a change with both is refused as a
 * whole, and nothing is lost.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_NAMING_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_NAMING_H_

#include <dsd-neo/app_control/import_list.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The most bytes of an import's name, its number included: with ".rr" and the ending of a temporary file after it,
 * a name still has no more than the 255 that file systems take. */
#define DSD_APP_IMPORT_NAME_MAX 237

/** The names that are taken. For one thread, and not for the one that decodes. */
typedef struct dsd_app_import_names dsd_app_import_names;

/** @brief Be ready to give names.
 * @param out Receives what dsd_app_import_names_free() takes; NULL unless this returns DSD_APP_IMPORTS_READ.
 * @return As dsd_app_import_list_read(), which is asked whether the imports can be read. */
dsd_app_imports_answer dsd_app_import_names_read(dsd_app_import_names** out);

/** @brief Take the name of the file @p path too, if it is right in `imports`, whether it is there or not. The path is
 * taken as it stands and as a function that opens a file for the user takes it.
 * @return 0; -1 when there was no memory to note it: no name is given any more then. */
int dsd_app_import_names_add(dsd_app_import_names* names, const char* path);

/** Why there is no name. */
#define DSD_APP_IMPORT_NAMES_TAKEN     (-1) /**< all numbers are taken */
#define DSD_APP_IMPORT_NAMES_TOO_LONG  (-2) /**< the path would be, with any */
#define DSD_APP_IMPORT_NAMES_NO_MEMORY (-3)

/**
 * @brief A path for a file called @p wanted, a name and not a path. What follows its last "." is its ending, up to 32
 * bytes after it; one that ends as a record does gets ".csv".
 * @param file_first The file is written before its record, by somebody who knows nothing of that: a record that is left
 *                   takes the name then, or it would describe the file until its own comes.
 * @param path Receives it, DSD_APP_IMPORT_PATH_MAX bytes.
 * @return 0; one of DSD_APP_IMPORT_NAMES_* when there is none.
 */
int dsd_app_import_names_file(dsd_app_import_names* names, const char* wanted, int file_first, char* path);

/** @brief The same for the two files of a RadioReference import, "<stem> group.csv" and "<stem> chan.csv", with one
 * number: "<stem> (2) group.csv". */
int dsd_app_import_names_pair(dsd_app_import_names* names, const char* stem, char* group_path, char* chan_path);

/** @brief The stem that dsd_app_import_names_pair() makes of @p stem, before a number and the endings: to look for an
 * import that has it. @param clean Receives it, DSD_APP_IMPORT_PATH_MAX bytes. */
void dsd_app_import_names_clean(const char* stem, char* clean);

/** @brief Forget @p names (NULL is nothing). */
void dsd_app_import_names_free(dsd_app_import_names* names);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_NAMING_H_ */
