// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A backup in the place of the library.
 *
 * `library.takeover.lock` is held alone from the beginning to the end, as by a start that puts a library in place. The
 * new library is made in `library.sessions/new`, and the imported files are staged, before the lock between the
 * programs is asked for. With that all is looked at again, the files go in, and two renames put the new library in
 * place (swap_new()). A program that is stopped before the first leaves the old library, and files that nobody names;
 * between the two the next start brings the old one back; after the second it is the new one.
 */

#include <dsd-neo/app_control/library_backup.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "backup_plan.h"
#include "import_entries.h"
#include "library_arrivals.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_made.h"
#include "library_merge.h"
#include "library_whole.h"
#include "record_table.h"

namespace dsd_library {

struct ImportPlace;

namespace {

using Lock = std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)>;

Lock
hold(dsd_file_lock* taken) {
    return Lock(taken, dsd_file_lock_release);
}

/* What goes when @p now is replaced. */
ReplacePlan
plan_of(const Loaded& now) {
    ReplacePlan out;
    out.status = now.status;
    out.mark = now.mark;
    std::transform(now.stores.begin(), now.stores.end(), out.content.begin(),
                   [](const LoadedStore& store) { return store.digest; });
    out.systems = now.at(Store::Systems).stored.rows.size();
    out.scan_lists = now.at(Store::ScanLists).stored.rows.size();
    out.profiles = now.at(Store::Profiles).stored.rows.size();
    return out;
}

bool
same_library(const ReplacePlan& a, const ReplacePlan& b) {
    return a.mark == b.mark && a.content == b.content;
}

/* A store that cannot be read now may have what the user was not told of. */
bool
is_readable(const Loaded& now) {
    return std::none_of(now.stores.begin(), now.stores.end(),
                        [](const LoadedStore& store) { return store.stored.state == StoredRows::State::CannotRead; });
}

/* The shared settings of the backup. Those that no backup has, since a newer version made them, stay, but for what was
   noted of how the old library was made. */
Fields
settings_of(const Backup& backup, const Adding& adding, const Loaded& now) {
    Fields out = added_settings(backup, adding);
    const std::vector<Row>& rows = now.at(Store::Settings).stored.rows;
    const Fields before = rows.empty() ? Fields() : rows.front().fields;
    std::copy_if(before.begin(), before.end(), std::inserter(out, out.end()), [](const auto& field) {
        return find_row(settings_table(), field.first) == nullptr && !is_of_making(field.first);
    });
    return out;
}

/* Whether `imports` is a link into the library or `library.sessions`, or nobody can tell: what is moved there goes in
   the end. On Windows nothing here can say where a link leads. */
bool
imports_would_go() {
    const std::string path = dsd_managed_config_dir() + std::string("/imports");
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int there = dsd_path_type_nofollow(path.c_str(), &type);
    if (there == 0 || (there == 1 && type == DSD_PATH_TYPE_DIR)) {
        return false;
    }
#ifdef _WIN32
    return true;
#else
    const std::string real = canonical(path);
    return real.empty() || dsd_managed_place_of((real + "/x").c_str(), 0) != DSD_MANAGED_IMPORT
           || dsd_managed_place_of(real.substr(0, real.rfind('/') + 1).c_str(), 0) != DSD_MANAGED_ELSEWHERE;
#endif
}

/* One try. What is made for it goes with it. */
class Replacement {
  public:
    Replacement(const Backup& backup, const Loaded& now) : m_backup(backup), m_now(now) {}

    /* What stays of it when it cannot be removed, or after a stop, goes when a library is made the next time. */
    ~Replacement() {
        if (!m_made.empty()) {
            (void)dsd_remove_tree(m_made.c_str());
        }
    }

    Replacement(const Replacement&) = delete;
    Replacement& operator=(const Replacement&) = delete;

    /* Works out what becomes of the files. */
    Status
    work_out_files(ReplacePlan* plan) {
        if (!m_backup.has_settings) {
            LOG_ERROR("Library: nothing is replaced: the staged backup has no settings\n");
            return Status::Failed;
        }
        if (m_now.read_only || imports_would_go()) {
            LOG_ERROR("Library: nothing is replaced: %s\n",
                      m_now.read_only ? "it cannot be changed" : "the imports lie in a folder that would go with it");
            return Status::ReadOnly;
        }
        const Status read = m_ours.read(m_now);
        if (read != Status::Ok) {
            return read;
        }
        m_ours.forget_records();
        m_adding = work_out(m_backup.holding, m_ours.holding(), true);
        m_arrivals.reset(new Arrivals(m_backup.holding, m_adding, m_ours));
        plan->cut_off_lists = m_adding.told.cut_off_lists;
        return Status::Ok;
    }

    /* Has the files staged and the new library whole in its folder. */
    Status
    prepare(const Library& library, const std::string& config_dir) {
        const Status staged = m_arrivals->stage(library);
        if (staged != Status::Ok) {
            return staged;
        }
        std::vector<Change::Write> stores;
        for (const Store store : kOrder) {
            std::vector<Row> rows =
                added_rows(m_backup.holding, m_adding, store, std::string(), [this](const ImportPlace& place) {
                    return path_here(m_adding, m_ours, *m_arrivals, place);
                });
            (void)give_ids(store, &rows, rows.size());
            stores.push_back({store, std::move(rows)});
        }
        stores.push_back({Store::Settings, std::vector<Row>(1)});
        stores.back().rows.front().fields = settings_of(m_backup, m_adding, m_now);
        std::string made = beside(config_dir, "library.sessions/new");
        if (build_new(config_dir, stores, {}).reason != DSD_APP_LISTS_NO_REASON) {
            return Status::Failed;
        }
        m_made = std::move(made);
        return Status::Ok;
    }

    /* With the lock between the programs, and no session on anything. */
    Status
    put_in_place(const std::string& config_dir, const ReplacePlan& shown, ReplacedAll* out) {
        const Loaded now = read_folder(beside(config_dir, "library"));
        if (now.status != Status::Ok || !is_readable(now) || !same_library(plan_of(now), shown)
            || !m_ours.is_as_seen(m_adding.relied_on)) {
            return Status::Busy; /* another program came in between: the next try tells what that means */
        }
        const Status arrived = status_of(m_arrivals->commit(&out->left));
        if (arrived != Status::Ok || out->left.count != 0U) {
            return out->left.count != 0U ? Status::Failed : arrived;
        }
        const Swapped swapped = swap_new(config_dir);
        if (swapped != Swapped::Old) {
            m_made.clear();
        }
        return swapped == Swapped::New ? Status::Ok : swapped == Swapped::Old ? Status::Failed : Status::MaybeSaved;
    }

  private:
    const Backup& m_backup;
    const Loaded& m_now;
    Ours m_ours;
    Adding m_adding;
    std::unique_ptr<Arrivals> m_arrivals;
    /* The folder of the new library, until it is in its place. */
    std::string m_made;
};

/* Takes the lock between the programs, unless a session uses something. Asked before all the work, too, for a session
   can go on for hours. */
Status
ask_leases(std::uint64_t until_ns, Lock* lock, ReplacedAll* out) {
    dsd_file_lock* taken = nullptr;
    const dsd_managed_status locked = dsd_managed_lock(0, until_ns, &taken);
    *lock = hold(taken);
    if (locked != DSD_MANAGED_OK) {
        return locked == DSD_MANAGED_BUSY ? Status::Busy : Status::ReadOnly;
    }
    if (dsd_managed_anybody_uses() != 0) {
        out->used_by = dsd_managed_refusal();
        return Status::InUse;
    }
    return Status::Ok;
}

/* Does @p work, on which the answer does not depend any more. */
template <typename Work>
void
try_to(const char* what, const Work& work) {
    try {
        work();
    } catch (const std::exception& error) {
        LOG_WARN("WARNING: Library: %s not possible now: %s\n", what, error.what());
    }
}

/* What one try comes to. */
Status
replace_once(const Library& library, Loaded* loaded, const Backup& backup, const ReplacePlan& shown,
             std::uint64_t until_ns, ReplacedAll* out) {
    const std::string config_dir = dsd_managed_config_dir();
    Lock lock = hold(nullptr);
    Status status = ask_leases(until_ns, &lock, out);
    lock.reset();
    status = status == Status::Ok ? refresh(loaded, until_ns) : status;
    if (status != Status::Ok) {
        return status;
    }
    out->plan = plan_of(*loaded);
    if (!is_readable(*loaded)) {
        return Status::CannotRead;
    }
    Replacement next(backup, *loaded);
    status = next.work_out_files(&out->plan);
    if (status == Status::Ok && !same_library(out->plan, shown)) {
        return Status::Clash; /* with the whole question */
    }
    status = status == Status::Ok ? next.prepare(library, config_dir) : status;
    if (status != Status::Ok) {
        return status;
    }
    (void)do_step(FileStep::Lock, config_dir, []() { return true; });
    status = ask_leases(until_ns, &lock, out);
    (void)do_step(FileStep::Locked, config_dir, []() { return true; });
    if (status == Status::Ok && dsd_managed_has_slot() == 0) {
        return Status::ReadOnly; /* a session that ended meanwhile can have let it go */
    }
    return status == Status::Ok ? next.put_in_place(config_dir, shown, out) : status;
}

} // namespace

ReplacePlan
Library::plan_replace(const Backup& backup) {
    ReplacePlan out;
    out.status = may_change_imports();
    if (out.status != Status::Ok) {
        return out;
    }
    const Saved asked = guarded([&]() {
        const std::uint64_t until = deadline_in(std::max(m_wait_ms, kArrivalWaitMs));
        Saved done;
        do {
            done.status = refresh(m_loaded.get(), until); /* not load(), which saves missing ids */
            if (done.status == Status::Ok) {
                out = plan_of(*m_loaded);
                done.status =
                    is_readable(*m_loaded) ? Replacement(backup, *m_loaded).work_out_files(&out) : Status::CannotRead;
            }
        } while (done.status == Status::Busy && has_paused(until));
        return done;
    });
    out.status = asked.status;
    return out;
}

ReplacedAll
Library::replace_all(const Backup& backup, const ReplacePlan& shown) {
    ReplacedAll out;
    out.status = may_change_imports();
    if (out.status != Status::Ok) {
        return out;
    }
    std::string config_dir;
    Lock takeover = hold(nullptr);
    const Saved saved = guarded([&]() {
        config_dir = dsd_managed_config_dir();
        const std::uint64_t until = deadline_in(std::max(m_wait_ms, kArrivalWaitMs));
        dsd_file_lock* taken = nullptr;
        const dsd_file_lock_status alone =
            dsd_file_lock_take(beside(config_dir, "library.takeover.lock").c_str(), 0, until, &taken);
        takeover = hold(taken);
        Saved done;
        if (alone != DSD_FILE_LOCK_OK) {
            done.status = alone == DSD_FILE_LOCK_BUSY ? Status::Busy : Status::ReadOnly;
            return done;
        }
        do {
            out.used_by.clear();
            out.left = dsd_app_import_left();
            done.status = replace_once(*this, m_loaded.get(), backup, shown, until, &out);
        } while ((done.status == Status::Busy || done.status == Status::InUse) && has_paused(until));
        return done;
    });
    out.status = saved.status;
    if (out.status == Status::Ok || out.status == Status::MaybeSaved) {
        forget(m_loaded.get()); /* that was the old one: none, until this one is read */
        try_to("reading the library after its replacement is",
               [&]() { (void)refresh(m_loaded.get(), deadline_in(m_wait_ms)); });
    }
    if (takeover) {
        try_to("removing what an earlier library left is", [&]() { remove_replaced(config_dir); });
    }
    return out;
}

} // namespace dsd_library
