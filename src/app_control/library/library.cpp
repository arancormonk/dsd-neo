// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/library.h>

#include <algorithm>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "library_change.h"
#include "library_commit.h"
#include "library_merge.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

Change
added(const Loaded& now, Store store, const Fields& draft, const Text& uid) {
    if (unreadable(now, store)) {
        return only(Status::CannotRead);
    }
    std::vector<Row> rows = now.at(store).stored.rows;
    if (find_row(rows, store, uid) != nullptr) {
        return only_clashes(clashes_of(store, {u"uid"}, Fields()), uid);
    }
    Row row;
    row.mark = now.mark;
    row.uid = uid;
    row.fields = draft;
    settle(store, Fields(), draft, &row.fields);
    row.fields[u"uid"] = text_json(uid);
    rows.push_back(std::move(row));
    (void)give_ids(store, &rows, rows.size() - 1);
    return write_rows(store, std::move(rows), uid);
}

Change
edited(const Loaded& now, Store store, const Row& opened, const Fields& draft) {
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
    return write_record(now, store, *present, std::move(merged.fields));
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
    return write_rows(store, std::move(rows), Text());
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
Library::add(Store store, const Row& draft) {
    if (store == Store::Settings) {
        return Saved();
    }
    return guarded([&]() {
        const Row row = copy_of(draft);
        const Text uid = row.uid.empty() ? new_id() : row.uid;
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &row.mark,
                      [&](const Loaded& now) { return added(now, store, row.fields, uid); });
    });
}

Saved
Library::save(Store store, const Row& opened, const Fields& draft) {
    return guarded([&]() {
        const Row row = copy_of(opened);
        Fields edit = draft;
        if (store != Store::Settings) {
            edit.erase(u"uid");
        }
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &row.mark,
                      [&](const Loaded& now) { return edited(now, store, row, edit); });
    });
}

Saved
Library::remove(Store store, const Row& opened) {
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
