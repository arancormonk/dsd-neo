// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Whether a record or an imported file of a backup is here already: whether one here has the same content now.
 *
 * It says nothing of ids: two records are one when their fields mean the same and what they name is the same, file by
 * file, profile by profile, system by system. Nothing is written, no lock is taken, and of the files only those are
 * read that agree in everything else.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_BACKUP_CONTENT_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_BACKUP_CONTENT_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/import_record.h>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace dsd_library {

/** The largest imported file that is compared or brought: what a backup carries is half of that at most. */
constexpr std::int64_t kMostImportBytes = std::int64_t{64} * 1024 * 1024;

/** A file of a bundle. */
struct Companion {
    /** From the folder of the import that it belongs to, with '/': as that names it, whatever the bundle is called. */
    std::string name;
    /** Where it is. */
    std::string file;
    /** Of the window's own lists: a channel map in which every name was found to be kept (names_in()). */
    bool is_map = false;
};

/** An imported file, of the backup or of those here. */
struct ImportCopy {
    /** Without its bundle, and without its name. */
    dsd_import_record record = {};
    /** What the user calls it. */
    std::string name;
    /** Where it is. */
    std::string file;
    /** By their names. */
    std::vector<Companion> companions;
    /** Of one here: a record of the library names it or a file of its bundle, or may. */
    bool named = false;
    /** Of a backup: a list with a name that may lead elsewhere from another folder (AddPlan::cut_off_lists). */
    bool cut_off = false;
};

/** What a path in a record leads to. */
struct ImportPlace {
    std::size_t import = 0;
    /** The companion of that name; empty for the import itself. */
    std::string companion;
};

/** The records and the imported files of one side. */
struct Holding {
    /** By Store, without the settings. */
    std::array<std::vector<Row>, 3> rows;
    std::vector<ImportCopy> imports;
    /** Where each path in a field of a record leads (files_of()). One that is not here leads to no import. */
    std::map<Text, ImportPlace> places;
    /** Of those here, the paths that lead out of the programs' folders: no backup carries such a file. */
    std::set<Text> elsewhere;

    const std::vector<Row>&
    of(Store store) const {
        return rows[static_cast<std::size_t>(store)];
    }

    std::vector<Row>&
    of(Store store) {
        return rows[static_cast<std::size_t>(store)];
    }
};

/** @brief @p record as it is compared, and what it calls the file: @p name as a record keeps it. */
ImportCopy import_copy(const dsd_import_record& record, const std::string& name);

/** @brief The record of a file that has none, by the field @p key that names it in @p fields, a record of @p store. */
dsd_import_record record_by_field(Store store, const Fields& fields, const Text& key);

/** @brief What the user calls the record @p fields: its name, or a profile's label. */
Text title_of(Store store, const Fields& fields);

/** Compares a backup with what is here. What files were read for is noted, and not read again. */
class SameContent {
  public:
    /** Both have to stay as they are as long as this is asked. */
    SameContent(const Holding& backup, const Holding& here) : m_backup(backup), m_here(here) {}

    enum class Match {
        No,
        Equal,
        /** The one here has more, by what the decoder learned. */
        Grown
    };

    /**
     * @brief Whether the import @p theirs of the backup is the import @p ours, and how.
     *
     * Kind, name, system, sites, what became of encrypted talkgroups, bytes and companions are the same. A recipe that
     * only one of them has is no difference. Nor is it that a talkgroup list here has grown by the names of radios that
     * the decoder learned (dsd_tg_policy_group_text_grew()); one in the backup that has is another list.
     */
    Match imports(std::size_t theirs, std::size_t ours);

    /** @brief Whether the record @p theirs of the backup and @p ours, both of @p store, are the same but for what no
     * backup brings: ids, when they were last heard, recordings, where they came from, and what is made from a profile.
     * Two references that lead nowhere are the same. So is a file of @p ours that no backup carries (Holding::elsewhere)
     * and none in @p theirs, but not the other way. */
    bool records(Store store, const Row& theirs, const Row& ours);

    /** @brief The imports here that were found to be one of the backup. */
    const std::set<std::size_t>&
    relied_on() const {
        return m_relied_on;
    }

  private:
    struct Pair;

    static bool same_but_for(Store store, const Row& theirs, const Row& ours, std::vector<Pair>* pairs);
    bool files(const Text& theirs, const Text& ours);
    bool leads_to_same(const Pair& pair);

    const Holding& m_backup;
    const Holding& m_here;
    std::map<std::pair<std::size_t, std::size_t>, Match> m_imports;
    std::set<std::size_t> m_relied_on;
};

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_BACKUP_CONTENT_H_ */
