// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_terminal.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/user_data_dir.h>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "library_commit.h"
#include "library_files.h"
#include "library_made.h"
#include "library_merge.h"
#include "library_pairing.h"
#include "library_start_steps.h"
#include "library_wait.h"
#include "library_whole.h"
#include "terminal_systems.h"

namespace dsd_library {

namespace {

constexpr std::uint64_t kLockWaitNs = 5000000000;

/* A restore that is prepared or under way (src/ui/qt/backup_apply.h). */
constexpr const char* kWindowRestore = "restore-pending";

/* The window's settings (src/ui/qt/app_prefs.cpp), and what it holds while it runs
   (apps/dsd-gui/single_instance.cpp). */
constexpr const char* kWindowSettings = "dsd-neo-app.ini";
constexpr const char* kWindowLock = "window.lock";

struct Imports {
    dsd_app_import_list list = {};

    Imports() = default;

    ~Imports() { dsd_app_import_list_free(&list); }

    Imports(const Imports&) = delete;
    Imports& operator=(const Imports&) = delete;
};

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

/* The first of @p names in @p dir that is there, or nobody can tell, as a sign of the window. */
Obstacle
sign_in(const std::string& dir, const std::vector<std::string>& names) {
    for (const std::string& name : names) {
        Obstacle there = unless_absent(beside(dir, name.c_str()), DSD_APP_LISTS_WINDOW_STORES);
        if (there.reason != DSD_APP_LISTS_NO_REASON) {
            return there;
        }
    }
    return Obstacle();
}

/* The window's stores in its data folder, and what else it leaves there. */
Obstacle
sign_of_stores(const std::string& window_dir) {
    for (const char* const store : kWindowStores) {
        std::vector<std::string> names = kept_copies(window_dir, store);
        names.insert(names.begin(), store);
        Obstacle there = sign_in(window_dir, names);
        if (there.reason != DSD_APP_LISTS_NO_REASON) {
            return there;
        }
    }
    return Obstacle();
}

/* The window's settings in one of @p places. */
Obstacle
sign_of_settings(const std::vector<std::string>& places) {
    for (const std::string& place : places) {
        std::vector<std::string> names = kept_copies(place, kWindowSettings);
        names.insert(names.begin(), {kWindowSettings, kWindowLock});
        Obstacle there = sign_in(place, names);
        if (there.reason != DSD_APP_LISTS_NO_REASON) {
            return there;
        }
        if (is_out_of_reach(place)) {
            return untold(ENOENT, place).what;
        }
    }
    return Obstacle();
}

} // namespace

Obstacle
terminal_may_make(const std::string& window_dir, const std::string& config_dir) {
    std::vector<std::string> places = {config_dir};
    std::array<char, 4096> by_system = {}; /* where it has them when it was started without this environment */
    Obstacle failed;
    if (dsd_user_settings_dir(by_system.data(), by_system.size()) == 0) {
        places.emplace_back(by_system.data());
    } else if (errno != ENOTSUP) {
        failed = untold(errno, kWindowSettings).what;
    }
    Obstacle sign = sign_of_window(window_dir, config_dir, places);
    return sign.reason != DSD_APP_LISTS_NO_REASON ? sign : failed;
}

Obstacle
sign_of_window(const std::string& window_dir, const std::string& config_dir,
               const std::vector<std::string>& settings_dirs) {
    if (!is_plain_path(window_dir)) { /* the window takes ".." out of a name, and the system follows it */
        return not_told(window_dir);
    }
    /* The restore first: it goes once the stores it brought are there. */
    const Obstacle restore = unless_absent(beside(window_dir, kWindowRestore), DSD_APP_LISTS_RESTORE_WAITS);
    const FolderBefore before = folder_before(window_dir, config_dir);
    if (before == FolderBefore::NotBrought || before == FolderBefore::Untold) {
        return {before == FolderBefore::Untold ? DSD_APP_LISTS_UNREADABLE : DSD_APP_LISTS_WINDOW_STORES,
                beside(window_dir, "shared-with")};
    }
    Obstacle there = before == FolderBefore::Others ? Obstacle() : sign_of_stores(window_dir);
    if (there.reason == DSD_APP_LISTS_NO_REASON && before != FolderBefore::Others) {
        there = restore.reason != DSD_APP_LISTS_NO_REASON ? restore : sign_in(window_dir, {kWindowLock});
    }
    if (there.reason == DSD_APP_LISTS_NO_REASON) {
        there = sign_of_settings(settings_dirs);
    }
    return there.reason == DSD_APP_LISTS_NO_REASON && is_out_of_reach(window_dir) ? not_told(window_dir) : there;
}

Obstacle
make_of_terminal(const std::string& config_dir, const std::string& window_dir, TerminalBrought* brought) {
    FolderMaker folder(window_dir, config_dir, kLockWaitNs); /* its lock comes before the one between the programs */
    if (folder.before() == FolderBefore::Untold) {
        return folder.obstacle();
    }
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
    Made made;
    made.of_terminal = static_cast<std::int64_t>(all.systems.size());
    made.left.imports = std::move(all.left);
    note_made(made, &all.settings);
    out.staying = all.staying;
    Obstacle failed = make_whole(config_dir, stores_of(std::move(all)), {}, [&](const Json& mark) {
        Obstacle sign = terminal_may_make(window_dir, config_dir);
        return sign.reason != DSD_APP_LISTS_NO_REASON ? sign : folder.note(mark);
    });
    if (failed.reason == DSD_APP_LISTS_NO_REASON) {
        *brought = out;
        folder.made();
    }
    return failed;
}

} // namespace dsd_library

dsd_app_library_started
dsd_app_library_start_terminal(int has_screen, int makes_first) {
    const auto request = [has_screen, makes_first]() {
        std::array<char, 4096> data_dir = {};
        const char* const config = dsd_user_config_default_path();
        const std::string path = config != nullptr ? config : "";
        const std::size_t end = path.find_last_of(dsd_library::kSeparators);
        dsd_library::StartRequest asked;
        asked.config_dir = dsd_library::without_dots(path.substr(0, end == std::string::npos ? 0 : end));
        asked.data_dir_untold = dsd_user_data_dir(data_dir.data(), data_dir.size()) != 0;
        asked.data_dir = asked.data_dir_untold ? "" : dsd_library::without_dots(data_dir.data());
        asked.program = "terminal program";
        asked.only_joins = has_screen == 0;
        asked.is_said = true;
        if (makes_first != 0) {
            const std::string config_dir = asked.config_dir;
            const std::string window_dir = asked.data_dir;
            asked.may_make = [=]() { return dsd_library::terminal_may_make(window_dir, config_dir); };
            asked.make = [=]() {
                dsd_library::TerminalBrought brought; /* which the library notes too (library_notices.h) */
                return dsd_library::make_of_terminal(config_dir, window_dir, &brought);
            };
        }
        return asked;
    };
    return dsd_library::start_in_c(request, []() {
        dsd_library::Library library(dsd_library::terminal_wait_ms());
        (void)library.remove_left_records(); /* of imports whose files are gone */
    });
}
