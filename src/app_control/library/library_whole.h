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
#include <dsd-neo/app_control/library_start.h>
#include <string>
#include <vector>

#include "library_commit.h"

namespace dsd_library {

/** @brief The path of @p name in the config folder @p config_dir. */
std::string beside(const std::string& config_dir, const char* name);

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

/** @brief Makes `library.sessions/new` with a new mark and @p stores, syncs it and reads it back. A store that is not
 * in @p stores has no file. What a program that was stopped left there goes first. */
Obstacle build_new(const std::string& config_dir, const std::vector<Change::Write>& stores);

/** @brief Renames `library.sessions/new` to `library`, if nothing is there. When it cannot, that stays. */
Obstacle put_new(const std::string& config_dir);

/** @brief Renames `library.sessions/before`, if it is a library, to `library`, unless there is one. The lock between
 * the programs is held for it and waited for until @p until_ns: a save of the old library may have it. */
Trouble bring_back(const std::string& config_dir, std::uint64_t until_ns);

/** @brief Removes the replaced libraries, `library.sessions/before` too if there is a library that can be read whole.
 * What cannot be removed stays for the next one who comes by. */
void remove_replaced(const std::string& config_dir);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_WHOLE_H_ */
