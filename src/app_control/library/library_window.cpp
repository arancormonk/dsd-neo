// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/library_window.h>

#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <memory>
#include <numeric>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "backup_content.h"
#include "backup_plan.h"
#include "import_entries.h"
#include "library_arrivals.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_losses.h"
#include "library_made.h"
#include "library_pairing.h"
#include "library_whole.h"
#include "terminal_systems.h"
#include "window_lists.h"

namespace dsd_library {

namespace {

constexpr std::uint64_t kLockWaitNs = 5000000000;
constexpr std::int64_t kSpareBytes = 1000000;

/* Which files of the window are copied, and which imports here are used in the place of others. */
Adding
find_sources(const Holding& window, const Holding& here) {
    Adding out;
    SameContent same(window, here);
    std::set<std::size_t> taken;
    const std::vector<std::size_t> halves_here = other_halves(here.imports);
    const auto is_free = [&](std::size_t i, std::size_t j) {
        return !here.imports[j].named && taken.count(j) == 0 && same.imports(i, j) == SameContent::Match::Equal;
    };
    out.other_half = other_halves(window.imports);
    out.imports.resize(window.imports.size());
    for (std::size_t i = 0; i < out.imports.size(); ++i) {
        const std::size_t other = out.other_half[i];
        std::size_t j = 0;
        if (other < i) {
            continue; /* it came with the first half */
        }
        /* A pair is used only for a pair, and what stands alone here only for what does there. */
        while (j < here.imports.size()
               && !(is_free(i, j)
                    && (other == i ? halves_here[j] == j : (halves_here[j] != j && is_free(other, halves_here[j]))))) {
            ++j;
        }
        if (j == here.imports.size()) {
            out.imports[i].from = out.imports[other].from = ImportSource::From::Backup;
            continue;
        }
        const std::size_t other_here = other == i ? j : halves_here[j];
        out.imports[i] = {ImportSource::From::Here, j};
        out.imports[other] = {ImportSource::From::Here, other_here};
        taken.insert({j, other_here});
    }
    out.relied_on = same.relied_on();
    return out;
}

/* Whether the disk has no room for the files that are copied, which are there twice for a moment. */
bool
is_too_full(const std::string& config_dir, const std::vector<ImportCopy>& imports, const Adding& sources) {
    const auto size_of = [](const std::string& file) { return look_at(file).mark.identity.size; };
    std::int64_t bytes = 0;
    for (std::size_t i = 0; i < imports.size(); ++i) {
        if (sources.imports[i].from == ImportSource::From::Backup) {
            bytes = std::accumulate(
                imports[i].companions.begin(), imports[i].companions.end(), bytes + size_of(imports[i].file),
                [&size_of](std::int64_t sum, const Companion& one) { return sum + size_of(one.file); });
        }
    }
    const std::int64_t free = dsd_path_free_bytes(config_dir.c_str());
    return free >= 0 && free < 2 * bytes + kSpareBytes;
}

/* Has this program share, with a slot: only then can it change the imports. */
Obstacle
share(const std::string& config_dir, const std::string& program) {
    if (dsd_managed_share(config_dir.c_str(), program.c_str()) != DSD_MANAGED_SHARED
        || dsd_managed_take_slot(dsd_realtime_mono_ns() + kLockWaitNs) == 0) {
        LOG_ERROR("Library: the imported files cannot be brought: %s\n", dsd_managed_refusal());
        return {DSD_APP_LISTS_NO_RIGHT, config_dir};
    }
    return Obstacle();
}

/* Has the change with the files ready. */
Obstacle
stage(Arrivals* arrivals, const std::string& config_dir) {
    const Status status = arrivals->stage(Library()); /* which has no records yet that name a file */
    return status == Status::Ok     ? Obstacle()
           : status == Status::Busy ? Obstacle{DSD_APP_LISTS_OTHERS_RUN, ""}
                                    : Obstacle{DSD_APP_LISTS_NO_RIGHT, beside(config_dir, "imports")};
}

/* What may be missing of the settings: mended now, or at an earlier start that came to no library. */
void
add_lost_settings(const WindowSource& lists, std::vector<Damage::One>* lost) {
    if (lists.settings_mended) {
        add_loss(Store::Settings, Damage::Why::SettingsMended, std::string(), lost);
        return;
    }
    const std::size_t end = lists.settings_file.find_last_of(kSeparators);
    if (end != std::string::npos) {
        const std::string dir = lists.settings_file.substr(0, end);
        for (const std::string& kept : kept_copies(dir, lists.settings_file.c_str() + end + 1)) {
            add_loss(Store::Settings, Damage::Why::KeptBefore, kept, lost);
        }
    }
}

/* Why nothing is made of @p lists in a data folder that is @p before by now, which @p folder holds. */
Obstacle
folder_refuses(const FolderMaker& folder, FolderBefore before, const WindowSource& lists) {
    if (before == FolderBefore::Untold) {
        return folder.obstacle();
    }
    if (before != FolderBefore::Free && lists.have_to_come) {
        LOG_WARN("Library: none is made, for another one came to have %s meanwhile\n", lists.data_dir.c_str());
        return {DSD_APP_LISTS_OTHERS_RUN, ""};
    }
    return Obstacle();
}

using ManagedLock = std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)>;

} // namespace

Obstacle
make_of_window(const std::string& config_dir, const std::string& program, const WindowSource& lists,
               WindowBrought* brought) {
    FolderMaker folder(lists.data_dir, config_dir,
                       kLockWaitNs); /* its lock comes before the one between the programs */
    const FolderBefore before = folder.before();
    Obstacle failed = folder_refuses(folder, before, lists);
    if (failed.reason != DSD_APP_LISTS_NO_REASON) {
        return failed;
    }
    /* Else what is there is another library's, or was left on purpose. */
    WindowLists window = window_lists(before == FolderBefore::Free ? lists.data_dir : std::string(), lists.settings);
    if (window.obstacle.reason != DSD_APP_LISTS_NO_REASON) {
        return std::move(window.obstacle);
    }
    const std::vector<ImportCopy>& imports = window.holding.imports;
    ImportList all;
    if (all.read_in(config_dir) != Status::Ok) {
        return {DSD_APP_LISTS_UNREADABLE, beside(config_dir, "imports")};
    }
    const TerminalSystems terminal = terminal_systems(all.list());
    if (terminal.config_unread) {
        return {DSD_APP_LISTS_UNREADABLE, dsd_user_config_default_path()};
    }
    failed = share(config_dir, program);
    if (failed.reason != DSD_APP_LISTS_NO_REASON) {
        return failed;
    }
    Ours here;
    here.read(all, Loaded());
    const Adding sources = find_sources(window.holding, here.holding());
    if (is_too_full(config_dir, imports, sources)) {
        return {DSD_APP_LISTS_NO_ROOM, ""};
    }
    Arrivals arrivals(window.holding, sources, here);
    failed = stage(&arrivals, config_dir);
    if (failed.reason != DSD_APP_LISTS_NO_REASON) {
        return failed;
    }
    std::vector<Damage::One> lost = window.lost;
    add_lost_settings(lists, &lost);
    std::vector<Change::Write> stores = first_stores(
        window, terminal, &lost, [&](const ImportPlace& place) { return path_here(sources, here, arrivals, place); });
    WindowBrought out;
    out.systems = window.holding.of(Store::Systems).size();
    out.scan_lists = window.holding.of(Store::ScanLists).size();
    out.profiles = window.holding.of(Store::Profiles).size();
    out.files = imports.size();
    out.damaged = std::move(window.damaged);
    out.staying = std::move(window.staying);
    out.terminal_systems = stores.front().rows.size() - out.systems;
    out.terminal_staying = terminal.staying;
    Made made;
    made.by = Program::Window;
    made.of_terminal = static_cast<std::int64_t>(out.terminal_systems);
    made.of_window = static_cast<std::int64_t>(out.systems + out.scan_lists + out.profiles);
    made.left = {terminal.left, out.staying};
    note_made(made, &stores.back().rows.front().fields);
    ManagedLock lock(nullptr, dsd_file_lock_release); /* from before the files go in until the library is in place */
    failed = make_whole(config_dir, stores, lost, [&](const Json& mark) {
        dsd_file_lock* taken = nullptr;
        const dsd_managed_status locked = dsd_managed_lock(0, dsd_realtime_mono_ns() + kLockWaitNs, &taken);
        lock.reset(taken);
        if (locked != DSD_MANAGED_OK || !here.is_as_seen(sources.relied_on)) {
            return Obstacle{DSD_APP_LISTS_OTHERS_RUN, ""};
        }
        Obstacle noted = folder.note(mark);
        if (noted.reason != DSD_APP_LISTS_NO_REASON) {
            return noted;
        }
        dsd_app_import_left left = {};
        return arrivals.commit(&left) == DSD_APP_IMPORT_CHANGE_DONE
                   ? Obstacle()
                   : Obstacle{DSD_APP_LISTS_NO_RIGHT, beside(config_dir, "imports")};
    });
    if (failed.reason == DSD_APP_LISTS_NO_REASON) {
        *brought = std::move(out);
        folder.made();
    }
    return failed;
}

} // namespace dsd_library
