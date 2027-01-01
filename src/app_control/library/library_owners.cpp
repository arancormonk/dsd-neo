// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Whether the lists have all who own something, and how it goes on when they do not. */

#include <dsd-neo/app_control/library_owners.h>

#include <algorithm>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_lock.h>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "library_change.h"
#include "library_commit.h"
#include "library_losses.h"
#include "library_merge.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

constexpr Store kStores[] = {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings};

/* Whether @p use has to do with who is in @p store. */
bool
counts(Store store, OwnerUse use) {
    return store != Store::Profiles || use == OwnerUse::FileReferences;
}

/* Whether what was read is that of now, and each store that counts was not too much for it. */
bool
can_be_read(const Loaded& loaded, OwnerUse use) {
    return loaded.last == Status::Ok
           && std::none_of(std::begin(kStores), std::end(kStores), [&loaded, use](Store store) {
                  return counts(store, use) && loaded.at(store).stored.state == StoredRows::State::CannotRead;
              });
}

} // namespace

bool
Damage::has_settings() const {
    return std::any_of(all.begin(), all.end(),
                       [](const One& one) { return one.store == Store::Settings || one.why == Why::Unknown; });
}

bool
operator==(const Damage& a, const Damage& b) {
    return a.mark == b.mark && a.content == b.content && a.unsets_limit == b.unsets_limit;
}

/* Nothing is noted in a data folder yet, so no other library is known there. */
Pairing
pair_folder(const std::string& data_dir, const std::string& config_dir) {
    Pairing out;
    out.is = data_dir.empty() || config_dir.empty() ? Pairing::Is::Untold : Pairing::Is::Ours;
    return out;
}

Pairing
take_folder(const std::string& data_dir, const std::string& config_dir) {
    return pair_folder(data_dir, config_dir);
}

Owners
Library::owners(const Pairing& data, OwnerUse use) const {
    if (!can_be_read(*m_loaded, use)) {
        return Owners::NotNow;
    }
    if (dsd_managed_current_mode() != DSD_MANAGED_SHARED || dsd_managed_has_slot() == 0) {
        return Owners::NoLock;
    }
    if (data.is != Pairing::Is::Ours) {
        return Owners::OtherFolder;
    }
    const Damage lost = damage();
    return std::any_of(lost.all.begin(), lost.all.end(),
                       [use](const Damage::One& one) { return counts(one.store, use); })
               ? Owners::Lost
               : Owners::Certain;
}

bool
Library::owners_hold(const Pairing& data, OwnerUse use, std::uint64_t seen, dsd_file_lock** lock) const {
    *lock = nullptr;
    if (seen == revision() && owners(data, use) == Owners::Certain && dsd_managed_lock(1, 0, lock) == DSD_MANAGED_OK
        && !changed(false)) {
        return true;
    }
    dsd_file_lock_release(*lock);
    *lock = nullptr;
    return false;
}

bool
Library::is_complete(Store store) const {
    return reading() == Status::Ok && state(store) == StoredRows::State::Whole && damage().empty();
}

Damage
Library::damage() const {
    return losses_of(*m_loaded);
}

namespace {

/* What is saved when the user goes on with what is here: each store that is damaged, gone or has new ids as it was read.
   Of settings that were lost no limit of the recordings is known, and none is better than one that nobody chose. */
std::vector<Change::Write>
what_is_here(const Loaded& now, const Damage& lost) {
    std::vector<Change::Write> out;
    /* The settings first: what they forget follows from what the others lost, which those do not show once they are
       written. */
    for (const Store store : {Store::Settings, Store::Systems, Store::ScanLists, Store::Profiles}) {
        const LoadedStore& read = now.at(store);
        std::vector<Row> rows = read.stored.rows;
        bool is_new = read.stored.state != StoredRows::State::Whole || read.given.lost;
        if (store == Store::Settings) {
            if (rows.empty()) {
                rows.emplace_back();
            }
            Fields& fields = rows.front().fields;
            if (lost.unsets_limit) {
                fields[u"recording/limitMb"] = whole_json(0);
                is_new = true;
            }
            /* A list with another id can be another one than that which a scan was started with. */
            const bool is_other = std::any_of(lost.all.begin(), lost.all.end(), [](const Damage::One& one) {
                return one.store == Store::ScanLists && one.why == Damage::Why::OtherId;
            });
            is_new = (is_other && fields.erase(u"listen/lastStartedCompanions") != 0) || is_new;
        }
        if (is_new) {
            out.push_back({store, std::move(rows)});
        }
    }
    return out;
}

} // namespace

Saved
Library::accept(const Damage& shown) {
    return guarded([&]() {
        return commit(m_loaded.get(), deadline_in(m_wait_ms), &shown.mark, [&shown](const Loaded& now) {
            if (std::any_of(std::begin(kStores), std::end(kStores),
                            [&now](Store store) { return unreadable(now, store); })) {
                return only(Status::CannotRead);
            }
            const Damage lost = losses_of(now);
            if (!(lost == shown)) {
                return only(Status::Clash);
            }
            Change out = only(Status::Ok);
            out.writes = what_is_here(now, lost);
            out.accepts = true;
            return out;
        });
    });
}

} // namespace dsd_library
