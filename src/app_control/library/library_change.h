// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the changes of a Library are put together from.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_CHANGE_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_CHANGE_H_

#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <string>
#include <vector>

#include "library_commit.h"

namespace dsd_library {

/** @brief What @p work returns, or a failure when there is too little memory or no source of random numbers. */
template <typename Work>
Saved
guarded(const Work& work) {
    try {
        return work();
    } catch (const std::exception& error) {
        LOG_ERROR("Library: nothing was saved: %s\n", error.what());
    }
    return Saved();
}

/** @brief The end of a call that begins now and may wait for @p wait_ms. */
std::uint64_t deadline_in(unsigned wait_ms);

/** @brief A record that a caller hands in can be a row of the library itself, which a change replaces. */
Row copy_of(const Row& row);

/** @brief An answer with nothing to write. */
Change only(Status status, const Text& uid = Text());
Change only_clashes(std::vector<Clash> clashes, const Text& uid);

/** @brief Saves @p rows as the whole of @p store. @p uid is the record it is about. */
Change write_rows(Store store, std::vector<Row> rows, const Text& uid);

/** @brief Saves @p fields as those of @p row, a record of @p store in @p now. */
Change write_record(const Loaded& now, Store store, const Row& row, Fields fields);

bool unreadable(const Loaded& now, Store store);

/** @brief Whether all who can name a file or a profile are in the lists: Ok, CannotRead or Lost. The settings name none.
 * For what removes one because nobody names it, inside its own change. */
Status who_names(const Loaded& now);

/** @brief @p answer for a record that is not among the rows of @p store, or CannotRead when it may be in what could not be
 * read of a damaged one. */
Change not_there(const Loaded& now, Store store, Status answer);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_CHANGE_H_ */
