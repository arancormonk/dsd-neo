// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_terminal.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <string>
#include <utility>
#include <vector>

#include "library_commit.h"
#include "library_merge.h"
#include "library_whole.h"
#include "terminal_systems.h"

namespace dsd_library {

namespace {

constexpr std::uint64_t kLockWaitNs = 5000000000;

/* The window's old lists: backup_store_names() (src/ui/qt/backup_archive.cpp). */
constexpr const char* kWindowStores[] = {"saved_systems.json", "scan_lists.json", "imported_files.json",
                                         "decryption_profiles.json", "signal-search-ranges.json"};
/* A restore that is prepared or under way (src/ui/qt/backup_apply.h). */
constexpr const char* kWindowRestore = "restore-pending";

/* What stands between two folders of a path. */
#ifdef _WIN32
constexpr const char* kSeparators = "/\\";
#else
constexpr const char* kSeparators = "/";
#endif

struct Imports {
    dsd_app_import_list list = {};

    Imports() = default;

    ~Imports() { dsd_app_import_list_free(&list); }

    Imports(const Imports&) = delete;
    Imports& operator=(const Imports&) = delete;
};

/* Whether a step of @p path leads up. The window's program takes it out of the name, the system goes there from where a
   link before it led, and these can be two folders. */
bool
leads_up(const std::string& path) {
    for (std::size_t from = 0; from != std::string::npos;) {
        const std::size_t end = path.find_first_of(kSeparators, from);
        if (path.compare(from, end - from, "..") == 0) {
            return true;
        }
        from = end == std::string::npos ? end : end + 1;
    }
    return false;
}

/* Whether @p path, in which nothing was found, is or lies behind a link that leads nowhere now, or nobody can tell. */
bool
is_out_of_reach(std::string path) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    int there = dsd_path_type_nofollow(path.c_str(), &type);
    while (there == 0) {
        const std::size_t end = path.find_last_of(kSeparators);
        if (end == std::string::npos || end == 0) {
            return false;
        }
        path.resize(end);
        there = dsd_path_type_nofollow(path.c_str(), &type);
    }
    dsd_file_object_t target;
    return there < 0 || (type == DSD_PATH_TYPE_LINK && dsd_path_object(path.c_str(), &target) != 0);
}

/* Nobody can tell whether the window has old lists. */
Obstacle
not_told(const std::string& window_dir) {
    LOG_ERROR("Library: the desktop window's data folder cannot be told or reached: \"%s\"\n", window_dir.c_str());
    return {DSD_APP_LISTS_WINDOW_STORES, ""};
}

/* @p reason if something is at @p path, or if nobody can tell, that. */
Obstacle
unless_absent(const std::string& path, dsd_app_lists_reason reason) {
    const int there = dsd_path_exists_nofollow(path.c_str());
    return there == 0 ? Obstacle() : there > 0 ? Obstacle{reason, path} : untold(errno, path).what;
}

/* All four stores of the library that @p all becomes. */
std::vector<Change::Write>
stores_of(TerminalSystems all) {
    std::vector<Change::Write> out(4);
    out[0].store = Store::Systems;
    out[0].rows = std::move(all.systems);
    (void)give_ids(Store::Systems, &out[0].rows, out[0].rows.size());
    out[1].store = Store::ScanLists;
    out[2].store = Store::Profiles;
    out[3].store = Store::Settings;
    out[3].rows.emplace_back();
    out[3].rows.back().fields = std::move(all.settings);
    return out;
}

} // namespace

Obstacle
terminal_may_make(const std::string& window_dir) {
    if (window_dir.empty() || leads_up(window_dir)) {
        return not_told(window_dir);
    }
    /* The restore first: it goes once the stores it brought are there. */
    Obstacle restore = unless_absent(beside(window_dir, kWindowRestore), DSD_APP_LISTS_RESTORE_WAITS);
    for (const char* const store : kWindowStores) {
        Obstacle there = unless_absent(beside(window_dir, store), DSD_APP_LISTS_WINDOW_STORES);
        if (there.reason != DSD_APP_LISTS_NO_REASON) {
            return there;
        }
    }
    return restore.reason == DSD_APP_LISTS_NO_REASON && is_out_of_reach(window_dir) ? not_told(window_dir) : restore;
}

Obstacle
make_of_terminal(const std::string& config_dir, const std::string& window_dir, TerminalBrought* brought) {
    ProgramsLock lock = no_programs_lock();
    Trouble trouble = lock_programs(config_dir, dsd_realtime_mono_ns() + kLockWaitNs, &lock);
    if (trouble) {
        return std::move(trouble.what);
    }
    Imports imports;
    if (dsd_app_import_list_read_in(config_dir.c_str(), &imports.list) != DSD_APP_IMPORTS_READ) {
        return {DSD_APP_LISTS_UNREADABLE, beside(config_dir, "imports")};
    }
    TerminalSystems all = terminal_systems(imports.list);
    if (all.config_unread) {
        return {DSD_APP_LISTS_UNREADABLE, dsd_user_config_default_path()};
    }
    TerminalBrought out;
    out.systems = all.systems.size();
    out.staying = all.staying;
    Obstacle failed =
        make_whole(config_dir, stores_of(std::move(all)), [&]() { return terminal_may_make(window_dir); });
    if (failed.reason == DSD_APP_LISTS_NO_REASON) {
        *brought = out;
    }
    return failed;
}

} // namespace dsd_library
