// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_change.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <string>
#include <utility>
#include <vector>

#include "library_commit.h"
#include "library_losses.h"
#include "library_merge.h"

namespace dsd_library {

std::uint64_t
deadline_in(unsigned wait_ms) {
    return dsd_realtime_mono_ns() + std::uint64_t{wait_ms} * 1000000U;
}

Row
copy_of(const Row& row) {
    return row;
}

Change
only(Status status, const Text& uid) {
    Change out;
    out.saved.status = status;
    out.saved.uid = uid;
    return out;
}

Change
only_clashes(std::vector<Clash> clashes, const Text& uid) {
    Change out = only(Status::Clash, uid);
    out.saved.clashes = std::move(clashes);
    return out;
}

Change
write_rows(Store store, std::vector<Row> rows, const Text& uid) {
    Change out = only(Status::Ok, uid);
    out.writes.push_back({store, std::move(rows)});
    return out;
}

Change
write_record(const Loaded& now, Store store, const Row& row, Fields fields) {
    std::vector<Row> rows = now.at(store).stored.rows;
    const std::size_t at = static_cast<std::size_t>(&row - now.at(store).stored.rows.data());
    rows[at].fields = std::move(fields);
    (void)give_ids(store, &rows, at);
    return write_rows(store, std::move(rows), row.uid);
}

bool
unreadable(const Loaded& now, Store store) {
    return now.at(store).stored.state == StoredRows::State::CannotRead;
}

Status
who_names(const Loaded& now) {
    if (unreadable(now, Store::Systems) || unreadable(now, Store::ScanLists) || unreadable(now, Store::Profiles)) {
        return Status::CannotRead;
    }
    const Damage lost = losses_of(now);
    return std::all_of(lost.all.begin(), lost.all.end(),
                       [](const Damage::One& one) { return one.store == Store::Settings; })
               ? Status::Ok
               : Status::Lost;
}

Change
not_there(const Loaded& now, Store store, Status answer) {
    return only(now.at(store).stored.state == StoredRows::State::Whole ? answer : Status::CannotRead);
}

} // namespace dsd_library
