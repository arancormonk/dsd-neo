// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What adding a backup comes to, worked out from the backup and what is here, and the records that come in. No
 * lock is taken and nothing is written.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_BACKUP_PLAN_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_BACKUP_PLAN_H_

#include <array>
#include <cstddef>
#include <dsd-neo/app_control/library_backup.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "backup_content.h"

namespace dsd_library {

struct Backup {
    Holding holding;
    /** Its settings that the programs share (settings_table()), and whether it has any file of them: without one nobody
     * can say that all are at their defaults. */
    Fields settings;
    bool has_settings = false;
};

/** What an adding does with an imported file of the backup. */
struct ImportSource {
    enum class From {
        /** Nothing: no record that comes in names it, or it is here. */
        Nowhere,
        /** It comes in with the records. */
        Backup,
        /** The records that come in name the one here with the number @c ours. */
        Here
    };

    From from = From::Nowhere;
    std::size_t ours = 0;
};

/** What adding comes to. */
struct Adding {
    /** What the user is told, without the mark. */
    AddPlan told;
    /** Of each store: the id each record of the backup has here afterwards. The records that are Added, in the order of
     * the backup, get these. A reference to a record that the backup does not have gets one that nobody has. */
    std::array<std::map<Text, Text>, 3> ids;
    std::vector<ImportSource> imports;
    /** For each of them the other half of its RadioReference pair, which comes in with it, or itself. */
    std::vector<std::size_t> other_half;
    /** The imports here that this was worked out on: it holds as long as they are what they were. */
    std::set<std::size_t> relied_on;

    std::vector<Fate>&
    of(Store store) {
        return store == Store::Systems ? told.systems : store == Store::ScanLists ? told.scan_lists : told.profiles;
    }

    const std::vector<Fate>&
    of(Store store) const {
        return store == Store::Systems ? told.systems : store == Store::ScanLists ? told.scan_lists : told.profiles;
    }
};

/** @brief For each of @p imports the number of the other half of its RadioReference pair, or its own when it is in none. */
std::vector<std::size_t> other_halves(const std::vector<ImportCopy>& imports);

/**
 * @brief What becomes of the records and the files of @p backup.
 * @param replaces It takes the place of all records, and @p here has only imports: every record comes in, and an import
 *                 here is used when it is equal, not when it has grown.
 */
Adding work_out(const Holding& backup, const Holding& here, bool replaces = false);

/** @brief The settings of @p backup with the ids that its records have here: of what was started last, and of the
 * pins. */
Fields added_settings(const Backup& backup, const Adding& adding);

/**
 * @brief The records of @p store that come in, made for the library @p mark.
 * @param path_of Where the file at a place in the backup is here afterwards.
 */
std::vector<Row> added_rows(const Holding& backup, const Adding& adding, Store store, const std::string& mark,
                            const std::function<Text(const ImportPlace& place)>& path_of);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_BACKUP_PLAN_H_ */
