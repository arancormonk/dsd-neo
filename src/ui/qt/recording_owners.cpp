// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "recording_owners.h"

#include <memory>
#include <utility>

#include "recording_store.h"
#include "saved_systems_model.h"
#include "shared_owners.h"

namespace dsd_qt {

void
recording_store_follow_systems(RecordingStore* store, const SavedSystemsModel* systems) {
    if (std::unique_ptr<RecordingLimitOwner> library = shared_recording_limit()) {
        store->setLimitOwner(std::move(library)); // and not by the rows, which can show what was
    } else {
        store->setNamedFiles(systems->filePathsAnswer());
    }
}

} // namespace dsd_qt
