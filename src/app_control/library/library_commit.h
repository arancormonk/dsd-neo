// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The library as it was read last, and the one way a change of it is saved.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_COMMIT_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_COMMIT_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <string>
#include <vector>

#include "library_files.h"
#include "library_losses.h"
#include "library_merge.h"

namespace dsd_library {

/** One store as it was read or written last. */
struct LoadedStore {
    LoadedStore() { stored.state = StoredRows::State::CannotRead; }

    /** Its rows have ids that the file may not have yet: given. */
    StoredRows stored;
    IdsGiven given;
    FileText::State file = FileText::State::Unreadable;
    FileLook look;
    std::uint64_t digest = 0;
};

struct Loaded {
    /** Ok, or why nothing could be read. */
    Status status = Status::CannotRead;
    /** What the last try to read came to, one before a save included: on Busy all else is from the one before. */
    Status last = Status::CannotRead;
    /** Another one each time the rows are others. */
    std::uint64_t revision = 0;
    /** The library's folder. */
    std::string dir;
    /** Empty unless the status is Ok; then no store can be read either. */
    std::string mark;
    FileLook mark_look;
    /** It may not be changed. */
    bool read_only = true;
    std::array<LoadedStore, 4> stores;
    /** What was noted of losses. */
    LossNote note;

    const LoadedStore&
    at(Store store) const {
        return stores[static_cast<std::size_t>(store)];
    }

    LoadedStore&
    at(Store store) {
        return stores[static_cast<std::size_t>(store)];
    }
};

/** What a change comes to on the rows as they are loaded. */
struct Change {
    struct Write {
        Store store = Store::Systems;
        std::vector<Row> rows;
    };

    /** The answer once everything is written, or when there is nothing to write. */
    Saved saved;
    /** Whole stores, written in this order. */
    std::vector<Write> writes;
    /** What else has to hold, asked under the lock before anything is put in place; one that does not says why in
        @c saved. */
    std::function<bool(Saved* saved)> condition;
    /** What is done last, under the same lock. */
    std::function<bool()> finish;
    /** The user goes on without what was lost: the note has no loss any more, after everything else. */
    bool accepts = false;
};

/** Works a change out from the rows. Asked again when it turns out that they are not what is stored. */
using Prepare = std::function<Change(const Loaded&)>;

/** How many hex digits a mark has. */
constexpr std::size_t kMarkDigits = 32;

/** @brief Whether @p text is a mark: so many of 0-9 and a-f, and nothing else. */
bool is_mark(const Json& text);

/** @brief Whether @p stored are the records @p rows, by their ids. */
bool same_ids(const StoredRows& stored, const std::vector<Row>& rows);

/** @brief The name of @p store's file. */
const char* name_of(Store store);

/** @brief The library in the folder @p dir, wherever that is, each record with an id, as a Library reads it.
 * For who made that folder, or keeps others from it: no lock is taken, and nothing is written. */
Loaded read_folder(const std::string& dir);

/** @brief Leaves no rows, as if nothing had been read. */
void forget(Loaded* loaded);

/** @brief Reads everything again. @p loaded is replaced unless the answer is Busy; then without rows, if it is not Ok. */
Status refresh(Loaded* loaded, std::uint64_t deadline_ns);

/** @brief Whether the files are not those of @p loaded, see Library::changed(). */
bool files_changed(const Loaded& loaded, bool read_again);

/**
 * @brief Saves what @p prepare makes of the rows. An answer other than a write is given only on rows that were read
 * during this call, and a write goes in only when all stores and the note still hold what it was worked out on. A write
 * over a store that is damaged or gone, or whose records lost their ids, is noted first (library_losses.h).
 * @param mark The library the change is meant for; null for whichever is there.
 */
Saved commit(Loaded* loaded, std::uint64_t deadline_ns, const std::string* mark, const Prepare& prepare);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_COMMIT_H_ */
