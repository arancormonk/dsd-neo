// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/library.h>

#include <algorithm>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_merge.h"
#include "library_references.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

constexpr const char* kProfilePrefix = DSD_MANAGED_PROFILE;

/* @p change of the record @p uid from @p before to @p next, unless that does not go together with others or with its
   files. */
Change
checked(const Loaded& now, Store store, const Text& uid, const Fields& before, const Fields& next,
        const std::shared_ptr<Picks>& files, Change change) {
    const Verdict verdict = judge(now, store, uid, before, next);
    if (verdict.status != Status::Ok) {
        Change out = only(verdict.status, uid);
        out.saved.message = verdict.message;
        return out;
    }
    change.condition = files_as_picked(store, before, next, files);
    return change;
}

/* A record on its way, with the id it is to have. */
struct Draft {
    Text uid;
    Fields fields;
};

Change
added(const Loaded& now, Store store, const std::vector<Draft>& drafts, const std::vector<PickedFile>& files) {
    if (unreadable(now, store)) {
        return only(Status::CannotRead);
    }
    const std::shared_ptr<Picks> picks = std::make_shared<Picks>(files);
    std::vector<Row> rows = now.at(store).stored.rows;
    std::vector<std::pair<Text, std::function<bool(Saved*)>>> conditions;
    for (const Draft& draft : drafts) {
        if (find_row(rows, store, draft.uid) != nullptr) {
            return only_clashes(clashes_of(store, {u"uid"}, Fields()), draft.uid);
        }
        Row row;
        row.mark = now.mark;
        row.uid = draft.uid;
        row.fields = draft.fields;
        settle(store, Fields(), draft.fields, &row.fields);
        row.fields[u"uid"] = text_json(draft.uid);
        const Change change = checked(now, store, draft.uid, Fields(), row.fields, picks, only(Status::Ok));
        if (change.saved.status != Status::Ok) {
            return change;
        }
        if (change.condition) {
            conditions.emplace_back(draft.uid, change.condition);
        }
        rows.push_back(std::move(row));
    }
    (void)give_ids(store, &rows, rows.size() - 1); /* what comes last gives way */
    Change out = write_rows(store, std::move(rows), drafts.size() == 1 ? drafts.front().uid : Text());
    if (!conditions.empty()) {
        out.condition = [conditions](Saved* saved) {
            return std::all_of(conditions.begin(), conditions.end(), [saved](const auto& condition) {
                const bool holds = condition.second(saved);
                saved->uid = holds ? saved->uid : condition.first;
                return holds;
            });
        };
    }
    return out;
}

Change
edited(const Loaded& now, Store store, const Row& opened, const Fields& draft, const std::vector<PickedFile>& files) {
    if (unreadable(now, store)) {
        return only(Status::CannotRead);
    }
    const Row* const present = find_row(now.at(store).stored.rows, store, opened.uid);
    if (present == nullptr) {
        return not_there(now, store, Status::Deleted);
    }
    Merged merged = merge(store, opened.fields, draft, present->fields);
    if (!merged.clashes.empty()) {
        return only_clashes(std::move(merged.clashes), opened.uid);
    }
    if (merged.changes.empty()) {
        return only(Status::Ok, opened.uid);
    }
    return checked(now, store, opened.uid, present->fields, merged.fields, std::make_shared<Picks>(files),
                   write_record(now, store, *present, merged.fields));
}

Change
removed(const Loaded& now, Store store, const Row& opened) {
    if (unreadable(now, store)) {
        return only(Status::CannotRead);
    }
    const Row* const present = find_row(now.at(store).stored.rows, store, opened.uid);
    if (present == nullptr) {
        return not_there(now, store, Status::Ok);
    }
    std::vector<Text> theirs = differing_fields(store, opened.fields, present->fields);
    theirs.erase(std::remove(theirs.begin(), theirs.end(), u"lastHeard"), theirs.end());
    if (!theirs.empty()) {
        return only_clashes(clashes_of(store, theirs, present->fields), opened.uid);
    }
    /* Every one with this id: of two profiles that have one the second was never seen. */
    std::vector<Row> rows = now.at(store).stored.rows;
    rows.erase(std::remove_if(rows.begin(), rows.end(), [&opened](const Row& row) { return row.uid == opened.uid; }),
               rows.end());
    Change out = write_rows(store, std::move(rows), Text());
    if (store == Store::Profiles) {
        const Status status = judge_removal(now, opened.uid);
        if (status != Status::Ok) {
            return only(status, opened.uid);
        }
        /* What sessions use: a profile by the reference they began with, which each save of it replaces, or a file that was
           made for it. */
        const std::string uid = dsd_session::c_text(opened.uid);
        std::vector<std::string> used = {now.dir + "/decryption/" + uid, kProfilePrefix + uid};
        const auto add = [&used](const Value& reference) {
            used.push_back(kProfilePrefix + dsd_session::c_text(text_of(reference)));
        };
        add(value_in(present->fields, u"runtimeRef"));
        const auto compiled = present->fields.find(u"compiled");
        if (compiled != present->fields.end()) {
            add(value_in(members_of(compiled->second), u"decryptionProfileRef"));
        }
        const auto past = present->fields.find(u"pastRuntimeRefs");
        if (past != present->fields.end()) {
            for (const Json& reference : elements_of(past->second)) {
                add(value_of(reference));
            }
        }
        out.condition = [used](Saved* saved) {
            std::vector<const char*> paths;
            std::transform(used.begin(), used.end(), std::back_inserter(paths),
                           [](const std::string& path) { return path.c_str(); });
            saved->status = dsd_managed_in_use(paths.data(), paths.size()) != 0 ? Status::InUse : Status::Ok;
            return saved->status == Status::Ok;
        };
    }
    return out;
}

/* Saves the ids that were given to the records and entries of @p store, or says that they do not last. */
void
save_ids(Loaded* loaded, std::uint64_t deadline_ns, Store store) {
    const auto due = [store](const Loaded& now) {
        const LoadedStore& content = now.at(store);
        return !now.read_only && content.stored.state == StoredRows::State::Whole
               && (content.given.records || content.given.entries);
    };
    if (!due(*loaded)) {
        return;
    }
    const Saved saved = guarded([&]() {
        return commit(loaded, deadline_ns, nullptr, [&](const Loaded& now) {
            return due(now) ? write_rows(store, now.at(store).stored.rows, Text()) : only(Status::Ok);
        });
    });
    if (saved.status != Status::Ok) {
        LOG_WARN("WARNING: Library: missing ids could not be saved; they are others the next time\n");
    }
}

} // namespace

constexpr unsigned Library::kWaitMs;

Library::Library(unsigned wait_ms) : m_loaded(new Loaded), m_wait_ms(wait_ms) {}

Library::~Library() = default;

Status
Library::load() {
    const std::uint64_t until = deadline_in(m_wait_ms);
    try {
        const Status status = refresh(m_loaded.get(), until);
        if (status != Status::Ok) {
            return status;
        }
        save_ids(m_loaded.get(), until, Store::Systems);
        save_ids(m_loaded.get(), until, Store::ScanLists);
        return m_loaded->status;
    } catch (const std::exception& error) {
        LOG_ERROR("Library: it cannot be read now: %s\n", error.what());
    }
    *m_loaded = Loaded();
    return Status::CannotRead;
}

bool
Library::changed(bool read_again) const {
    try {
        return files_changed(*m_loaded, read_again);
    } catch (const std::exception&) {
        return true; /* load() says what is wrong */
    }
}

const std::string&
Library::mark() const {
    return m_loaded->mark;
}

StoredRows::State
Library::state(Store store) const {
    return m_loaded->at(store).stored.state;
}

const std::vector<Row>&
Library::rows(Store store) const {
    return m_loaded->at(store).stored.rows;
}

const Row*
Library::find(Store store, const Text& uid) const {
    return find_row(rows(store), store, uid);
}

Saved
Library::add(Store store, const Row& draft, const std::vector<PickedFile>& files) {
    return guarded([&]() { return add(store, std::vector<Row>(1, draft), files, nullptr, nullptr); });
}

Saved
Library::add(Store store, const std::vector<Row>& drafts, const std::vector<PickedFile>& files, const Check& check,
             std::vector<Text>* uids) {
    if (store == Store::Settings) {
        return Saved();
    }
    return guarded([&]() {
        std::vector<Draft> next;
        std::transform(drafts.begin(), drafts.end(), std::back_inserter(next),
                       [](const Row& draft) { return Draft{draft.uid.empty() ? new_id() : draft.uid, draft.fields}; });
        if (uids != nullptr) {
            uids->clear();
            std::transform(next.begin(), next.end(), std::back_inserter(*uids), [](const Draft& d) { return d.uid; });
        }
        const std::string from = drafts.empty() ? std::string() : drafts.front().mark;
        Saved out;
        if (next.empty()) {
            out.status = Status::Ok;
            return out;
        }
        if (std::any_of(drafts.begin(), drafts.end(), [&from](const Row& draft) { return draft.mark != from; })) {
            out.status = Status::OtherLibrary;
            return out;
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &from, [&](const Loaded& now) {
            return !check || check(*this) ? added(now, store, next, files) : only(Status::Clash);
        });
    });
}

Saved
Library::save(Store store, const Row& opened, const Fields& draft, const std::vector<PickedFile>& files,
              const Check& /*check*/) {
    return guarded([&]() {
        const Row row = copy_of(opened);
        Fields edit = draft;
        if (store != Store::Settings) {
            edit.erase(u"uid");
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &row.mark,
                      [&](const Loaded& now) { return edited(now, store, row, edit, files); });
    });
}

Saved
Library::remove(Store store, const Row& opened, const std::vector<Text>& /*agreed*/) {
    if (store == Store::Settings || opened.uid.empty()) {
        return Saved();
    }
    return guarded([&]() {
        const Row row = copy_of(opened);
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &row.mark,
                      [&](const Loaded& now) { return removed(now, store, row); });
    });
}

} // namespace dsd_library
