// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The library as a whole folder: made in `library.sessions`, put in its place by one rename, brought back,
 * removed. All of it is for who holds `library.takeover.lock` alone (library_start.h), and none of it takes that.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_WHOLE_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_WHOLE_H_

#include <cstdint>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_lock.h>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "library_commit.h"

namespace dsd_library {

/** @brief The path of @p name in the config folder @p config_dir. */
std::string beside(const std::string& config_dir, const char* name);

/** @brief @p path without its steps ".". Those ".." stay. */
std::string without_dots(const std::string& path);

/** @brief Whether @p path counts as the config or the data folder: the file system's own absolute path ("/..." or, on
 * Windows, one with a drive or of a share) without a step "..". Any other can be another folder for the next one who
 * opens it, or once a missing step is made. */
bool is_plain_path(const std::string& path);

/** @brief Whether @p path is "/", a drive or a share, all of it. */
bool is_root(const std::string& path);

/** @brief Whether @p path, in which nothing was found, is or lies behind a link that leads nowhere now, or nobody can
 * tell. */
bool is_out_of_reach(std::string path);

/** The window's old lists in its data folder: backup_store_names() (src/ui/qt/backup_archive.cpp). */
constexpr const char* kWindowStores[] = {"saved_systems.json", "scan_lists.json", "imported_files.json",
                                         "decryption_profiles.json", "signal-search-ranges.json"};

/** @brief The copies "<name>.unreadable-1" to 99 in @p dir, in which a damaged store was kept, or may have been. */
std::vector<std::string> kept_copies(const std::string& dir, const char* name);

/** @brief Whether one of them, or a copy of one, is in @p data_dir, or may be. */
bool has_old_lists(const std::string& data_dir);

/** Something in the way, or nothing (DSD_APP_LISTS_NO_REASON). */
struct Trouble {
    Obstacle what;
    /** It says nothing of how things are, only that it cannot be found out now. */
    bool passes = false;

    explicit
    operator bool() const {
        return what.reason != DSD_APP_LISTS_NO_REASON;
    }
};

/** @brief The errno @p error at @p name as what stands in the way of a library. */
Obstacle obstacle_of(int error, const std::string& name);

/** @brief The same for a look that failed: whatever the reason, it does not say that nothing is there. */
Trouble untold(int error, const std::string& name);

/** @brief The same for a lock or a folder to make: no right and no room are certain, anything else passes. */
Trouble trouble_of(int error, const std::string& name);

/** @brief Whether `library.sessions` is this user's own private folder, made with @p make if it is missing. Without it
 * one that is missing is no trouble. A link, a file or somebody else's folder in its place is certain. */
Trouble check_sessions(const std::string& config_dir, bool make);

/** @brief Whether the folder @p dir has the mark of a library. That it has none is certain. */
Trouble check_mark(const std::string& dir);

/** @brief Makes `library.sessions/new` with a new mark, all four stores, with nothing in those that are not in
 * @p stores, and a note of @p lost if there is something (library_losses.h); syncs it and reads it back. What a program
 * that was stopped left there goes first. */
Obstacle build_new(const std::string& config_dir, const std::vector<Change::Write>& stores,
                   const std::vector<Damage::One>& lost);

/** @brief Renames `library.sessions/new` to `library`, if nothing is there. When it cannot, that stays. */
Obstacle put_new(const std::string& config_dir);

/** Asked right before the library with the mark @p mark gets its place; null for no question. */
using MakerLook = std::function<Obstacle(const Json& mark)>;

/** @brief build_new() and then put_new(), if @p last_look, asked right before that, names no obstacle; null for no
 * look. Unless it comes to a library `library.sessions/new` is removed, also when something is thrown. What cannot be
 * removed then, as a file that somebody holds open on Windows, goes when a library is made the next time. */
Obstacle make_whole(const std::string& config_dir, const std::vector<Change::Write>& stores,
                    const std::vector<Damage::One>& lost, const MakerLook& last_look);

/** @brief Makes an empty library in the place of one that is gone, and notes that all of it was lost. */
Obstacle make_anew(const std::string& config_dir);

/** `library.lock`, the lock between the programs, or none. */
using ProgramsLock = std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)>;
ProgramsLock no_programs_lock();

/** @brief Takes that lock alone, for a program that does not share yet. */
Trouble lock_programs(const std::string& config_dir, std::uint64_t until_ns, ProgramsLock* lock);

/** @brief Renames `library.sessions/before`, if it is a library, to `library`, unless there is one. The lock between
 * the programs is held for it and waited for until @p until_ns: a save of the old library may have it. */
Trouble bring_back(const std::string& config_dir, std::uint64_t until_ns);

/** Which library is in its place. */
enum class Swapped {
    New,
    Old,
    /** None, so that the next start brings the old one back (bring_back()), or nobody can tell. */
    Untold
};

/** @brief Puts `library.sessions/new` in the place of the library, which becomes `library.sessions/before`. For one who
 * holds the lock between the programs too. What was called `before` until then is no library that anybody goes back to:
 * it is put away first. When the new one cannot get its place, the old one gets it back. */
Swapped swap_new(const std::string& config_dir);

/** @brief Removes the replaced libraries, `library.sessions/before` too if there is a library that can be read whole.
 * What cannot be removed stays for the next one who comes by. */
void remove_replaced(const std::string& config_dir);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_WHOLE_H_ */
