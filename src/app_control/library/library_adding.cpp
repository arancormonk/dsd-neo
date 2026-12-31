// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A backup added to the library.
 *
 * What is here is read and what comes in is worked out before the lock is asked for, as every change is
 * (library_commit.h), and so are the new files staged. With the lock each import here that this was worked out on is
 * looked at again; then the files go in, in one change of <dsd-neo/app_control/import_change.h>, and then the stores:
 * profiles, systems, lists. So a program that is stopped leaves files that nobody names, or records whose references
 * are all there, and adding again finds both.
 */

#include <dsd-neo/app_control/library_backup.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "backup_content.h"
#include "backup_plan.h"
#include "import_entries.h"
#include "library_arrivals.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_merge.h"

namespace dsd_library {

namespace {

struct Work {
    explicit Work(const Holding& b) : backup(b) {}

    const Holding& backup;
    /* What was agreed to; null for a question. */
    const AddPlan* agreed = nullptr;
    /* What follows is made anew for each try. */
    Ours ours;
    Adding adding;
    std::unique_ptr<Arrivals> arrivals;
    dsd_app_import_left left = {};
    /* The files are in place. */
    bool arrived = false;
};

bool
same_plan(const AddPlan& a, const AddPlan& b) {
    return a.systems == b.systems && a.scan_lists == b.scan_lists && a.profiles == b.profiles && a.files == b.files;
}

std::vector<Change::Write>
writes_of(const Loaded& now, const Work& work) {
    std::vector<Change::Write> out;
    for (const Store store : kOrder) {
        std::vector<Row> added =
            added_rows(work.backup, work.adding, store, now.mark, [&work](const ImportPlace& place) {
                return path_here(work.adding, work.ours, *work.arrivals, place);
            });
        if (!added.empty()) {
            std::vector<Row> rows = now.at(store).stored.rows;
            std::move(added.begin(), added.end(), std::back_inserter(rows));
            (void)give_ids(store, &rows, rows.size() - 1);
            out.push_back({store, std::move(rows)});
        }
    }
    return out;
}

/* With the lock: whether all is as it was when this was worked out, and the files are in place. */
bool
arrive(Work* work, Saved* saved) {
    saved->status = Status::Busy; /* another program came in between: worth another try */
    if (!work->ours.is_as_seen(work->adding.relied_on)) {
        return false;
    }
    saved->status = status_of(work->arrivals->commit(&work->left));
    work->arrived = saved->status == Status::Ok;
    if (work->left.count != 0U) { /* something was not put back: the user has to hear of it */
        saved->status = Status::Failed;
    }
    return work->arrived;
}

Change
worked_out(const Library& library, const Loaded& now, const std::shared_ptr<Work>& work) {
    work->arrivals.reset();
    work->ours = Ours();
    work->left = dsd_app_import_left();
    if (std::any_of(std::begin(kOrder), std::end(kOrder), [&now](Store store) { return unreadable(now, store); })) {
        return only(Status::CannotRead);
    }
    Status status = work->ours.read(now);
    if (status == Status::Ok) {
        work->adding = work_out(work->backup, work->ours.holding());
        work->adding.told.mark = now.mark;
        if (work->agreed == nullptr || work->adding.told.status != Status::Ok) {
            return only(work->adding.told.status);
        }
        if (!same_plan(*work->agreed, work->adding.told)) {
            return only(Status::Clash);
        }
        work->arrivals.reset(new Arrivals(work->backup, work->adding, work->ours));
        status = work->arrivals->stage(library);
    }
    if (status != Status::Ok) {
        return only(status);
    }
    Change out = only(Status::Ok);
    out.writes = writes_of(now, *work);
    if (!work->adding.told.is_empty()) {
        out.condition = [work](Saved* saved) { return arrive(work.get(), saved); };
        out.finish = []() { return true; }; /* also when there are only files */
    }
    return out;
}

/* How many records that came in are among the rows of @p store: one that is in place has them all, any other none. */
std::size_t
count_in(const Loaded& now, const Work& work, Store store) {
    const std::vector<Fate>& fates = work.adding.of(store);
    const auto first = std::find_if(fates.begin(), fates.end(), [](Fate fate) { return fate != Fate::Here; });
    if (first == fates.end()) {
        return 0;
    }
    const Row& row = work.backup.of(store)[static_cast<std::size_t>(first - fates.begin())];
    const Text& uid = work.adding.ids[static_cast<std::size_t>(store)].at(row.uid);
    return find_row(now.at(store).stored.rows, store, uid) != nullptr ? AddPlan::added(fates) : 0;
}

} // namespace

AddPlan
Library::plan_add(const Backup& backup) {
    AddPlan out;
    out.status = may_change_imports();
    if (out.status != Status::Ok) {
        return out;
    }
    const Saved asked = guarded([&]() {
        const std::uint64_t until = deadline_in(std::max(m_wait_ms, kArrivalWaitMs));
        const std::shared_ptr<Work> work = std::make_shared<Work>(backup.holding);
        Saved done;
        do {
            done.status = refresh(m_loaded.get(), until); /* not load(), which saves missing ids */
            if (done.status == Status::Ok) {
                done = worked_out(*this, *m_loaded, work).saved;
            }
        } while (done.status == Status::Busy && has_paused(until));
        if (done.status == Status::Ok) {
            out = std::move(work->adding.told);
        }
        return done;
    });
    out.status = asked.status;
    return out;
}

AddedAll
Library::add_all(const Backup& backup, const AddPlan& agreed) {
    AddedAll out;
    out.status = may_change_imports();
    if (out.status != Status::Ok) {
        return out;
    }
    std::shared_ptr<Work> work;
    Saved saved = guarded([&]() {
        work = std::make_shared<Work>(backup.holding);
        work->agreed = &agreed;
        const std::string mark = agreed.mark;
        const std::uint64_t until = deadline_in(std::max(m_wait_ms, kArrivalWaitMs));
        Saved done;
        do {
            done = Saved();
            done.status = load(); /* which saves the ids that records here lack: what comes in can name them */
            if (done.status == Status::Ok) {
                done = commit(m_loaded.get(), until, &mark,
                              [this, &work](const Loaded& now) { return worked_out(*this, now, work); });
            }
        } while (done.status == Status::Busy && has_paused(until));
        return done;
    });
    /* Nothing from here on asks for memory: what is in is said in any case. */
    out.status = saved.status;
    out.kept_as = std::move(saved.kept_as);
    if (!work) {
        return out;
    }
    out.left = work->left;
    if (work->arrived) {
        out.profiles = count_in(*m_loaded, *work, Store::Profiles);
        out.systems = count_in(*m_loaded, *work, Store::Systems);
        out.scan_lists = count_in(*m_loaded, *work, Store::ScanLists);
    }
    if (work->arrived || out.status == Status::Ok || out.status == Status::Clash) {
        out.plan = std::move(work->adding.told);
    }
    return out;
}

} // namespace dsd_library
