// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "welcome.h"

#include <algorithm>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <vector>

#include "shared_lists.h"

namespace dsd_qt {

using dsd_library::Store;

namespace {

/* What the window shows of the library; null on its own lists. */
const dsd_library::Library*
shown_library() {
    return dsd_library::source() == DSD_APP_LISTS_LIBRARY ? &SharedLists::instance()->shown() : nullptr;
}

/* Whether @p store surely has no record. */
bool
is_empty(const dsd_library::Library& shown, Store store) {
    return shown.reading() == dsd_library::Status::Ok && shown.state(store) == dsd_library::StoredRows::State::Whole
           && shown.rows(store).empty();
}

} // namespace

bool
has_scan_lists_alone() {
    const dsd_library::Library* const shown = shown_library();
    return shown != nullptr && is_empty(*shown, Store::Systems) && !shown->rows(Store::ScanLists).empty();
}

bool
has_something_to_start() {
    const dsd_library::Library* const shown = shown_library();
    if (shown == nullptr) {
        return false;
    }
    if (!is_empty(*shown, Store::Systems) || !is_empty(*shown, Store::ScanLists)) {
        return true;
    }
    const std::vector<dsd_session::ConfigEntry> entries = dsd_session::config_entries();
    return std::any_of(entries.begin(), entries.end(), [](const dsd_session::ConfigEntry& entry) {
        return dsd_library::config_start_entry(entry).obstacle.empty();
    });
}

} // namespace dsd_qt
