// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A backup that is to be added to the shared library (<dsd-neo/app_control/library.h>): read from where it was
 * staged, and what of it is here already and what comes in.
 *
 * Here already is what has the same content now, whatever its id: a record whose fields mean the same and whose files,
 * decryption profile and systems are the same in their turn, an imported file with the same kind, name, site, bytes and
 * companions. One record here answers for one of the backup at most. A talkgroup list here that only grew by the names
 * of radios that the decoder learned is still the backup's, and so is a record here that names a file outside of the
 * programs' folders where the backup has none, for it carries no such file. A record that was edited since is another
 * one: the backup's comes beside it. Nothing here is changed or removed, and the settings of the backup are not used.
 *
 * What comes in keeps its id when that is free, and brings its own files; one here is used in place of one of those
 * only when it is the same and no record names it, as after an adding that was stopped.
 *
 * What is here already can still come in once more:
 * - a system whose own key a phone has moved into a decryption profile since, with that profile;
 * - a record that names a file which the backup does not list, if others name the same file for another kind of keys;
 * - a talkgroup list that has grown, below a first line of more than 639 bytes, or one whose place another list that
 *   has grown took.
 *
 * A RadioReference pair whose halves lie in two pairs here is told as here.
 *
 * C++ only. For a thread that may wait for the disk.
 */
#ifndef DSD_NEO_APP_CONTROL_LIBRARY_BACKUP_H
#define DSD_NEO_APP_CONTROL_LIBRARY_BACKUP_H

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <memory>
#include <string>
#include <vector>

namespace dsd_library {

/** The records and the imported files of a staged backup. It holds keys, as the records do (stored_record.h). */
struct Backup;

/**
 * @brief Reads the staged backup in @p folder: `stores/<store>`, and each file as `files/<its path below the root>`.
 *
 * Whoever staged it has checked it: its records name only files of `<root>/imports` that are staged too.
 * @param root The folder that the paths in its records begin with, with '/'.
 * @return Null when something of it cannot be read; the log says what.
 */
std::shared_ptr<const Backup> read_backup(const std::string& folder, const std::string& root);

/** What becomes of a record or an imported file of a backup. */
enum class Fate : unsigned char {
    /** It is here already. Of a file: or only records name it that are. */
    Here,
    Added,
    /** It comes beside another one here with its id or its name. */
    AddedVersion
};

/** What adding a backup comes to. */
struct AddPlan {
    /** Ok, NamesLost when the backup cannot be added at all, or why nobody can tell: Busy, NotShared, Absent, ReadOnly,
     * CannotRead (a store or the imports), Failed. Unless it is Ok nothing else here says anything. */
    Status status = Status::Failed;
    /** The library that was looked at. */
    std::string mark;
    /** For each record of the backup, in its order. */
    std::vector<Fate> systems;
    std::vector<Fate> scan_lists;
    std::vector<Fate> profiles;
    /** For each imported file: Here or Added. */
    std::vector<Fate> files;

    static std::size_t
    here(const std::vector<Fate>& fates) {
        return static_cast<std::size_t>(std::count(fates.begin(), fates.end(), Fate::Here));
    }

    /** @brief How many come in, other versions too. */
    static std::size_t
    added(const std::vector<Fate>& fates) {
        return fates.size() - here(fates);
    }

    static std::size_t
    versions(const std::vector<Fate>& fates) {
        return static_cast<std::size_t>(std::count(fates.begin(), fates.end(), Fate::AddedVersion));
    }

    /** @brief Whether everything in the backup is here. */
    bool
    is_empty() const {
        return added(systems) + added(scan_lists) + added(profiles) + added(files) == 0;
    }
};

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_BACKUP_H */
