// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The window's list of imported files, imported_files.json, as the records that the files get in the library, and
 * what becomes of the names in a list that comes in from there: for a backup and for the window's own old lists.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_WINDOW_INDEX_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_WINDOW_INDEX_H_

#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/import_record.h>
#include <set>
#include <string>

namespace dsd_library {

struct ImportCopy;

/** The names of that file, and of the ranges of a Signal search, which are a setting in the library. */
constexpr const char* kWindowIndex = "imported_files.json";
constexpr const char* kWindowRanges = "signal-search-ranges.json";

/**
 * @brief The record of the file in @p row, without its name; false for a type that is not known.
 *
 * One that could not be written as RadioReference's, for it has a bundle or too many sites to make its channel map again,
 * is the user's own, which nothing refreshes; and so is one whose sites or kind the phone would not refresh: a NUL among
 * the sites would cut them off, a channel map needs all of them, and the kind has to be that of the type.
 */
bool read_index_row(const Fields& row, bool has_bundle, dsd_import_record* out);

/** @brief @p record as that of a file of the user's own. */
dsd_import_record own_record(const dsd_import_record& record);

/** What becomes of a name in a list that comes in with its companions, somewhere else than it was; from good to bad. */
enum class Names {
    /** It leads down to a companion, and not by a link, or is a whole path. */
    Kept,
    /** It leads to nothing where the list comes from, or nobody can tell what it is: it was no better there. */
    Open,
    /** It leads to another file there by its place, or up on its way, where nothing comes along. */
    Lost
};

/**
 * @brief The worst of the names in @p copy, and in the channel maps that it brings.
 * @param inside The real path of the folder where such another file is; what is outside of it is as nothing. "" for none.
 * @param maps Gets the real paths of the channel maps among the companions that were looked into; or null.
 */
Names names_in(const ImportCopy& copy, const std::string& inside, std::set<std::string>* maps = nullptr);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_WINDOW_INDEX_H_ */
