// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The library that the programs share (<dsd-neo/app_control/library.h>) as what a backup is made of.
 * Module-private.
 *
 * Another program can change the library and the imports at any moment, so what was read is remembered as it was at one
 * look, and looked at again once the archive is built: everything was then as in the archive from the end of the first
 * look to the beginning of the second. Works on any thread but the one that decodes, one at a time for a snapshot.
 */

#ifndef DSD_NEO_SRC_UI_QT_BACKUP_LIBRARY_H_
#define DSD_NEO_SRC_UI_QT_BACKUP_LIBRARY_H_

#include <QString>
#include <QStringList>
#include <atomic>

namespace dsd_qt {
namespace backup {

struct Snapshot;

namespace detail {

/** What Snapshot::unreadable calls the library as a whole, each of its stores ("library/scan_lists.json") and all
 * imports. */
constexpr char kLibraryName[] = "library";
constexpr char kImportsName[] = "imports";

/** Whether @p cancel, null for none, is raised. */
inline bool
raised(const std::atomic<bool>* cancel) {
    return cancel != nullptr && cancel->load();
}

/**
 * Read the library and the imports into @p snapshot: the root, which is the config folder, the four stores, a row of
 * imported_files.json for each import, and the settings that are the library's (AppPrefs::sharedKeys()); the window's
 * own in Snapshot::prefs stay. Waits up to a quarter of a second for other programs, twice, and not again once @p cancel
 * is raised. What cannot be read is in Snapshot::unreadable, a store that Qt cannot read as the library does too. The
 * paths in the records are as they are written: expanded_path() finds what they name.
 *
 * Reading the library gives ids to records that have none, and saves them, as every start does. The list of imports is
 * read here too, in the window's thread: one level of folders, besides those waits.
 *
 * A row has what the import's record says, for older readers too:
 * - "type" by the table of the nine kinds; "" for an import whose record nobody understands, which the export then
 *   lists as not included.
 * - "accepted" and "skipped" only when the record has them: count_import_rows() adds the others.
 * - "rrRecipe" when the record says how to start its system: {"protocol": dsd_rr_protocol_token(), "tuneHz": number,
 *   "trunking", "scanList", "simulcast", "esk": bool, "systemName", "siteLabel": text}. A reader that does not know it
 *   passes over it.
 * A saved system has no "addedBy".
 */
void read_library(Snapshot* snapshot, const std::atomic<bool>* cancel = nullptr);

/** Whether read_library() came to its end: false when another program was changing something all the while. */
bool library_was_read(const Snapshot& snapshot);

/**
 * Take the look at the files of all bundles that read_library() leaves out, since it goes through every folder of them:
 * for the worker, before it reads the first file. When a folder cannot be listed to its end, or nobody can tell what a
 * name in it is, "imports" is in Snapshot::unreadable. It ends early when @p cancel is raised.
 */
void look_at_bundles(Snapshot* snapshot, const std::atomic<bool>* cancel);

/** The regular files that look_at_bundles() found below the real path @p directory, by their real paths. */
QStringList files_in_bundle(const Snapshot& snapshot, const QString& directory);

/** Whether the library, all imports and all files of their bundles still are what the two looks saw. False also when
 * that cannot be told now, or @p cancel is raised. An import is told by which file it is, its size and its time, as
 * everywhere while files are shared. */
bool library_is_unchanged(const Snapshot& snapshot, const std::atomic<bool>* cancel);

/** Count the rows of the imports whose record does not say how many they have. Reads each of those files, unless it is
 * larger than a backup carries or @p cancel is raised. They are opened as an import opens them: `$NAME` in the name of a
 * file is expanded there, and companions are read whatever their size. */
void count_import_rows(Snapshot* snapshot, const std::atomic<bool>* cancel);

/** Whether @p canonical, a real path, is the record of an import that read_library() found. A backup has a row of
 * imported_files.json instead. */
bool is_import_record(const Snapshot& snapshot, const QString& canonical);

/** @p path of a record as those that open it for the user take it (~, $NAME); no link in it is resolved. */
QString expanded_path(const QString& path);

} // namespace detail
} // namespace backup
} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_BACKUP_LIBRARY_H_ */
