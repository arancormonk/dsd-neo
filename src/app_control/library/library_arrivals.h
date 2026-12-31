// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What is here, for a backup that is compared with it, and the imported files of the backup that come in: for an
 * adding (library_adding.cpp) and for a replacement (library_replacing.cpp); and the same for the window's own old lists
 * (library_window.cpp).
 *
 * Both are made ready before the lock between the programs is asked for. With it what this was worked out on is looked
 * at again, and then the files go in, in one change of <dsd-neo/app_control/import_change.h>.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_ARRIVALS_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_ARRIVALS_H_

#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "backup_content.h"
#include "backup_plan.h"
#include "library_files.h"
#include "library_namings.h"

namespace dsd_library {

class ImportList;
struct Loaded;
struct NamedPlace;

/** How long an adding or a replacement tries: a program that is just starting counts as using every file. */
constexpr unsigned kArrivalWaitMs = 5000;

/** The order in which the stores go in: what names something after it. */
constexpr Store kOrder[] = {Store::Profiles, Store::Systems, Store::ScanLists};

/** The imports here, and the records with what they name. */
class Ours {
  public:
    const Holding&
    holding() const {
        return m_holding;
    }

    /* The import with the number @p i as it was seen. */
    const dsd_app_import_entry&
    seen(std::size_t i) const {
        return m_entries[i].entry;
    }

    /* The paths in `imports` that somebody names and where nothing is. */
    const std::vector<std::string>&
    missing() const {
        return m_missing;
    }

    Status read(const Loaded& now);
    /** @brief The same of the list @p all. */
    void read(const ImportList& all, const Loaded& now);

    /** @brief Leaves the imports that have a record alone, for records that take the place of all that are here: nobody
     * names one then. What is missing stays: the records are there until they are replaced. */
    void forget_records();

    bool is_as_seen(const std::set<std::size_t>& relied_on) const;

  private:
    struct Entry {
        dsd_app_import_entry entry = {};
        /* The folder of its bundle with its links resolved and a separator at its end; empty for none. */
        std::string bundle;
        /* The files in it as they were before they were compared, by their names. */
        std::vector<std::pair<std::string, FileLook>> files;
    };

    static bool look_into(const std::string& folder, std::vector<std::pair<std::string, FileLook>>* files);

    void add(const dsd_app_import_entry& entry);
    bool find(const NamedPlace& where, ImportPlace* out) const;
    void place(Store store, const Row& row);
    void note_named(const Loaded& now);

    Holding m_holding;
    std::vector<Entry> m_entries;
    std::vector<std::string> m_missing;
    Namings m_namings;
};

/** The files of the backup that come in: their names here, and the change that has them. */
class Arrivals {
  public:
    Arrivals(const Holding& backup, const Adding& adding, const Ours& ours)
        : m_imports(backup.imports), m_other_half(adding.other_half), m_missing(ours.missing()),
          m_paths(m_imports.size()) {
        for (std::size_t i = 0; i < m_imports.size(); ++i) {
            if (adding.imports[i].from == ImportSource::From::Backup) {
                m_which.push_back(i);
            }
        }
    }

    Status stage(const Library& library);
    dsd_app_import_outcome commit(dsd_app_import_left* left);

    const std::string&
    path_of(std::size_t i) const {
        return m_paths[i];
    }

  private:
    Status name(const Library& library);
    bool name_one(dsd_app_import_names* names, std::size_t i);
    Status bring(std::size_t i);
    bool put_companions(const ImportCopy& copy) const;

    const std::vector<ImportCopy>& m_imports;
    const std::vector<std::size_t>& m_other_half;
    const std::vector<std::string>& m_missing;
    std::vector<std::size_t> m_which;
    std::vector<std::string> m_paths;
    std::unique_ptr<dsd_app_import_change, decltype(&dsd_app_import_change_free)> m_change{nullptr,
                                                                                           dsd_app_import_change_free};
};

/** @brief Where the file at @p place in the backup is afterwards, as a record has it. */
Text path_here(const Adding& adding, const Ours& ours, const Arrivals& arrivals, const ImportPlace& place);

/** @brief What became of a change of the imports. Busy: somebody was faster, and other names, or the same a moment
 * later, may do. */
Status status_of(dsd_app_import_outcome outcome);

/** @brief Waits a moment for another try, which writes all the files once more. False when the time is up by then. */
bool has_paused(std::uint64_t until_ns);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_ARRIVALS_H_ */
