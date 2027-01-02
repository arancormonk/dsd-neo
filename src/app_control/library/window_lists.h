// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What becomes of the desktop window's own old lists in the first library: its stores, its settings and its
 * imported files.
 *
 * It reads and gives back; it writes nothing and takes no lock. The old stores and files stay as they are.
 *
 * What cannot be read now for a reason that lies outside of it is an obstacle, for a library is made once. What is wrong
 * in itself holds nothing up: a damaged store gives the records that can be told. And only what is simple is copied; in
 * doubt a file stays where it is, and the records go on naming it there.
 *
 * Limits:
 * - A list of imported files or of ranges with more than a million values, or 32 levels, is taken for a damaged one.
 * - On Windows a store that is a link to a file cannot be read here, so there is no library as long as it is one.
 * - Two rows of the list of imported files with one file are one, the first; so when that is gone, the first says whose
 *   it was.
 * - Two scan lists that share a file, one by its whole path, have two of the same content afterwards when the other one's
 *   bundle is copied. A combined scan of both can be refused then.
 * - A file is known by its name, also where a system does not tell the case of letters: a path that spells it in another
 *   way goes on naming the old file.
 * - A name in a list that was just short enough for the decoder can be too long in the library's folder.
 * - Sites of a channel map that cannot be checked for lack of memory, or that have a damaged letter, are taken as
 *   read_index_row() takes them.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_WINDOW_LISTS_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_WINDOW_LISTS_H_

#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <string>
#include <vector>

#include "backup_content.h"
#include "library_commit.h"

namespace dsd_library {

struct TerminalSystems;

struct WindowLists {
    /** Why no library can be made of them this time; then nothing else is told. */
    Obstacle obstacle;
    /**
     * The records as they are stored, but that a system or a scan list names no file of the window's `imports` any more
     * that is certainly gone, as after every start of the window. The site of a system ends with it, unless that was a
     * talkgroup list of the user's own.
     *
     * The imports are the files to copy: those in the list of imported files, each with its record and with the other
     * files of its bundle. Holding::places has each path in a record that leads to one of them; a field
     * for another kind of file than the list says goes on naming the old one all the same.
     */
    Holding holding;
    /** The given settings, and the ranges of a Signal search. */
    Fields settings;
    /** The stores that are damaged. */
    std::vector<std::string> damaged;
    /** What may be missing for that, or because an unreadable store was kept beside one that is here now. */
    std::vector<Damage::One> lost;
    /** The files of the list of imported files, and others in `imports` that a record names, that are not copied: one that
     * is in no list, not in `imports`, no regular file, over 64 MB, of a type that is not known, whose path has "..", or a
     * `~` or a `$` that is filled in when it is opened, whose bundle has such a file or a link in it, or a list that is
     * damaged or has a relative name that does not lead down to a file of its bundle. */
    std::vector<std::string> staying;
};

/**
 * @brief Reads the window's lists.
 * @param data_dir The window's data folder, with '/', as the paths in its records begin; "" for none of its lists.
 * @param settings Those of the window that the programs share, by the names of read_settings().
 */
WindowLists window_lists(const std::string& data_dir, Fields settings);

/**
 * @brief The four stores of the first library: @p window, and after it the systems of @p terminal, but for one
 * that names a file which a system of the window names then too. Those of @p terminal start with the antenna power that
 * they had there, whatever the window has set for all systems, and with none where its extra options choose the receiver.
 * Of the settings in config.ini those that the window has none for, or an empty one.
 *
 * Systems, scan lists and their entries without an id, or with one that came before, get a new one; that a record had one
 * is added to @p lost.
 * @param path_of Where the file at a place in WindowLists::holding is in the library.
 */
std::vector<Change::Write> first_stores(const WindowLists& window, const TerminalSystems& terminal,
                                        std::vector<Damage::One>* lost,
                                        const std::function<Text(const ImportPlace& place)>& path_of);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_WINDOW_LISTS_H_ */
