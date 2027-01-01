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

#include "library_commit.h"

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
    return std::any_of(all.begin(), all.end(), [](const One& one) { return one.store == Store::Settings; });
}

bool
operator==(const Damage& a, const Damage& b) {
    return a.mark == b.mark && a.content == b.content
           && std::equal(a.all.begin(), a.all.end(), b.all.begin(), b.all.end(),
                         [](const Damage::One& x, const Damage::One& y) {
                             return x.store == y.store && x.why == y.why && x.kept == y.kept;
                         });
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

Damage
Library::damage() const {
    Damage out;
    out.mark = mark();
    for (const Store store : kStores) {
        const LoadedStore& read = m_loaded->at(store);
        if (read.stored.state == StoredRows::State::Damaged) {
            out.all.push_back({store, Damage::Why::Damaged, std::string()});
            out.content = out.content * 31 + read.digest;
        }
    }
    return out;
}

/* Nothing can be accepted yet. */
Saved
Library::accept(const Damage& shown) {
    Saved out;
    out.status = load();
    if (out.status == Status::Ok) {
        out.status = shown == damage() ? Status::Failed : Status::Clash;
    }
    return out;
}

} // namespace dsd_library
