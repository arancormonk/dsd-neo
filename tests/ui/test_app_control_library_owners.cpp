// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Whether the shared library knows all who own something (dsd-neo/app_control/library_owners.h): the part of
 * APP_CONTROL_LIBRARY_* (test_app_control_library.cpp) on what was lost of the lists.
 */

#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_lock.h>
#include <string>
#include <vector>

#include "library_checks.h"
#include "library_folder.h"
#include "stored_record_checks.h"

namespace library_checks {

namespace {

using dsd_library::Damage;
using dsd_library::Owners;
using dsd_library::OwnerUse;
using dsd_library::Pairing;

Pairing
folder(Pairing::Is is) {
    Pairing out;
    out.is = is;
    return out;
}

constexpr OwnerUse kUse = OwnerUse::SystemsAndSettings;

} // namespace

/* Each answer, and that nobody saves while something is removed by it. */
int
owners_told() {
    make_library();
    put_stores(R"({"name":"one","uid":"0a0b0c0d-0000-4000-8000-000000000001"})", "", "");
    Library library(kPatientMs);
    const Pairing ours = folder(Pairing::Is::Ours);
    CHECK(library.load() == Status::NotShared && library.reading() == Status::NotShared);
    CHECK(library.may_change() == Status::NotShared && library.owners(ours, kUse) == Owners::NotNow);
    share();
    CHECK(library.load() == Status::Ok && library.reading() == Status::Ok && library.may_change() == Status::Ok);
    CHECK(library.owners(ours, kUse) == Owners::Certain);
    CHECK(library.owners(folder(Pairing::Is::Several), kUse) == Owners::OtherFolder);
    CHECK(library.owners(folder(Pairing::Is::NotBrought), kUse) == Owners::OtherFolder);
    CHECK(library.owners(folder(Pairing::Is::Untold), kUse) == Owners::OtherFolder);

    dsd_file_lock* lock = nullptr;
    const std::uint64_t seen = library.revision();
    CHECK(!library.owners_hold(folder(Pairing::Is::Several), kUse, seen, &lock) && lock == nullptr);
    CHECK(library.load() == Status::Ok && library.revision() == seen);
    CHECK(library.owners_hold(ours, kUse, seen, &lock) && lock != nullptr);
    Library other(0);
    CHECK(other.load() == Status::Ok);
    const Row row = *other.find(Store::Systems, wide(kSystem));
    CHECK(other.save(Store::Systems, row, fields(R"({"name":"two"})")).status == Status::Busy);
    dsd_file_lock_release(lock);
    CHECK(other.save(Store::Systems, row, fields(R"({"name":"two"})")).status == Status::Ok);
    CHECK(!library.owners_hold(ours, kUse, seen, &lock) && lock == nullptr);
    /* Nor by rows that were read since: what goes was chosen by those before. */
    CHECK(library.load() == Status::Ok && library.revision() != seen);
    CHECK(!library.owners_hold(ours, kUse, seen, &lock) && lock == nullptr);
    CHECK(library.owners_hold(ours, kUse, library.revision(), &lock));
    dsd_file_lock_release(lock);

    /* What is shown stays when another program is busy, and nothing is decided by it. */
    dsd_file_lock* held = nullptr;
    CHECK(dsd_managed_lock(0, 0, &held) == DSD_MANAGED_OK);
    CHECK(other.load() == Status::Busy && other.reading() == Status::Busy && other.may_change() == Status::Ok);
    CHECK(other.rows(Store::Systems).size() == 1 && other.owners(ours, kUse) == Owners::NotNow);
    dsd_file_lock_release(held);
    CHECK(other.load() == Status::Ok && other.owners(ours, kUse) == Owners::Certain);

    const std::string before = text_at(store_file(Store::Systems));
    put_text(store_file(Store::Systems), "[7]");
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::Lost);
    const Damage lost = library.damage();
    CHECK(lost.all.size() == 1 && lost.all[0].store == Store::Systems && lost.all[0].why == Damage::Why::Damaged);
    CHECK(lost == library.damage() && !(lost == Damage()) && !lost.has_settings());
    put_text(store_file(Store::Systems), "[8]");
    CHECK(library.load() == Status::Ok && !(lost == library.damage())); /* damaged once more */
    put_text(store_file(Store::Systems), std::string(std::size_t{17} << 20, ' '));
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::NotNow);
    put_text(store_file(Store::Systems), before);
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::Certain);
    /* A profile names files, and owns no recording. */
    put_text(store_file(Store::Profiles), "[7]");
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::Certain);
    CHECK(library.owners(ours, OwnerUse::FileReferences) == Owners::Lost);
    CHECK(dsd_library::pair_folder("", library_folder_config()).is == Pairing::Is::Untold);
    CHECK(dsd_library::owners_said(Owners::Certain, ours).id == dsd_session::MessageId::None);
    CHECK(dsd_library::owners_said(Owners::Lost, ours).id != dsd_session::MessageId::None);
    return 0;
}

/* Without a lock another program can save at any moment. */
int
owners_no_lock() {
    library_folder_break_locks(1);
    make_library();
    share();
    Library library;
    dsd_file_lock* lock = nullptr;
    const Pairing ours = folder(Pairing::Is::Ours);
    CHECK(library.load() == Status::Ok && library.may_change() == Status::ReadOnly);
    CHECK(library.owners(ours, kUse) == Owners::NoLock && !library.owners_hold(ours, kUse, library.revision(), &lock));
    return 0;
}

} // namespace library_checks
