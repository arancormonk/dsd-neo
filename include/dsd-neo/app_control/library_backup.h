// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A backup that is added to the shared library (<dsd-neo/app_control/library.h>): what of it is here already,
 * what comes in, and all of that put in with one hold of the lock between the programs.
 *
 *     backup = read_backup(folder, root);          a backup that was checked and staged
 *     plan = library.plan_add(*backup);            nothing is held while the user reads what it says
 *     done = library.add_all(*backup, plan);       Clash: something changed, and done.plan is the new question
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
 *   has grown took;
 * - after an adding that was stopped, a file that several records share, or half of a RadioReference pair;
 * - what another program changes to be the same, or changes and puts back, in the moment of the adding: that can also go
 *   unseen the other way, so that the answer is "all here";
 * - a record that names a file whose path has a `$` or a `~` that the decoder would fill in.
 *
 * A RadioReference pair whose halves lie in two pairs here is told as here. And when there is too little memory right
 * after the files went in, the log says that nothing was saved, although they are there.
 *
 * Or the backup takes the place of everything:
 *
 *     plan = library.plan_replace(*backup);        what goes
 *     done = library.replace_all(*backup, plan);   Clash: something changed, and done.plan is the new question
 *
 * Its records and those of its settings that the programs share are all there is then. A setting that it does not have
 * is at its default. What the window keeps for itself is the window's to put in once that is Ok: the other settings of
 * `prefs.json` in the staged folder, and the avoided frequencies of `avoids.json`.
 *
 * C++ only. For a thread that may wait for the disk.
 */
#ifndef DSD_NEO_APP_CONTROL_LIBRARY_BACKUP_H
#define DSD_NEO_APP_CONTROL_LIBRARY_BACKUP_H

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_files.h>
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
    /** Ok, or why nobody can tell: Busy, NotShared, Absent, ReadOnly, CannotRead (a store or the imports), Failed.
     * Unless it is Ok nothing else here says anything. */
    Status status = Status::Failed;
    /** The library that was looked at. */
    std::string mark;
    /** For each record of the backup, in its order. */
    std::vector<Fate> systems;
    std::vector<Fate> scan_lists;
    std::vector<Fate> profiles;
    /** For each imported file: Here or Added. */
    std::vector<Fate> files;
    /** What the user calls the channel maps and target lists that come in, or are here and used for a record that does,
     * and name a file of another import by its place, or one of their own by a way that leads up, as
     * `../other/map.csv`. They are not rewritten, and each has a folder of its own: so they may not find that file any
     * more, or find one that is here at that place. Importing such a list again with the file puts that right. */
    std::vector<std::string> cut_off_lists;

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

/** What became of Library::add_all(). */
struct AddedAll {
    /**
     * Ok: all of it is in. Clash: nothing was changed, for something else would come in than was agreed to: @c plan.
     * OtherLibrary, Busy, NotShared, Absent, ReadOnly, CannotRead: nothing was changed.
     *
     * Failed, MaybeSaved: what the counts below say is in, and whole. Imported files that went in before a store could not
     * be replaced stay, as imports like any other, although no record may name them yet. To add again adds the rest,
     * each record once. Failed also when @c left names something that could not be put back.
     */
    Status status = Status::Failed;
    /** Of Clash what would come in now. Of Ok, and of anything else once files or records went in, what was agreed to,
     * whether it is in or not. Its status is Ok then; else there is none. */
    AddPlan plan;
    /** How many records are in. They go in in this order. */
    std::size_t profiles = 0;
    std::size_t systems = 0;
    std::size_t scan_lists = 0;
    /** Saved::kept_as */
    std::string kept_as;
    /** Of an imported file that could not be put in or taken back: dsd_app_import_commit(). */
    dsd_app_import_left left = {};
};

/** What goes when a backup takes the place of everything. */
struct ReplacePlan {
    /** Ok, or why it cannot be done or nobody can tell: Busy, NotShared, Absent, CannotRead (also when a store cannot
     * be read now, and may have what nobody could be told of), Failed. ReadOnly also without a slot
     * (dsd_managed_has_slot()) and while `imports` is a link into the library, with which the files would go: on
     * Windows any link, since it cannot be told there where it leads. */
    Status status = Status::Failed;
    /** The library that was looked at, and what was in its stores. */
    std::string mark;
    std::array<std::uint64_t, 4> content{};
    /** How many there are; of a damaged store those that could be read. */
    std::size_t systems = 0;
    std::size_t scan_lists = 0;
    std::size_t profiles = 0;
    /** AddPlan::cut_off_lists */
    std::vector<std::string> cut_off_lists;
};

/** What became of Library::replace_all(). */
struct ReplacedAll {
    /**
     * Ok: the backup is the library. Clash: the library is another one than was shown, or has something else in it, and
     * nothing was changed: @c plan is the new question. InUse: nothing was changed, for a session uses something. Busy,
     * NotShared, Absent, ReadOnly, CannotRead: nothing was changed.
     *
     * Failed: the old library is still there. Imported files that went in stay, as imports like any other, and are used
     * the next time; @c left is of one that could not be put in or taken back. MaybeSaved: nobody can tell which
     * library is there, or there is none now, and then the next start of a program brings the old one back.
     */
    Status status = Status::Failed;
    /** What was here at the last try, if that came so far. */
    ReplacePlan plan;
    /** Of InUse who: "in use by the terminal program" (dsd_managed_refusal()). */
    std::string used_by;
    dsd_app_import_left left = {};
};

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_BACKUP_H */
