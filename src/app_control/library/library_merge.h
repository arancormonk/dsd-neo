// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief An edit put into a record that another program may have changed, and the ids of records and scan entries.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_MERGE_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_MERGE_H_

#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <vector>

namespace dsd_library {

struct Merged {
    /** What both changed. Then the rest is as if nothing was edited. */
    std::vector<Clash> clashes;
    /** What the edit changes of the present record: empty when that has it all. */
    std::vector<Text> changes;
    /** The record to save. */
    Fields fields;
    /** Saved::replaced */
    std::vector<Clash> replaced;
};

/** @brief Puts what @p draft changes of @p opened into @p present. @p insists: Library::save(). */
Merged merge(Store store, const Fields& opened, const Fields& draft, const Fields& present, bool insists = false);

/**
 * @brief merge() for an edit that is to go over what the other side made of the record, which is @p seen: there are clashes
 * only when @p present is another one by now.
 *
 * How a saved system is received goes as a whole, with what, where and how it is decrypted, and so does where a scan list
 * goes: nobody has seen two halves of it together. In either that is every field but a few that change nothing of it. When
 * the draft changes anything of it, all is as the draft has it, and as @p opened where the draft does not say.
 */
Merged put_over(Store store, const Fields& opened, const Fields& draft, const Fields& seen, const Fields& present);

/** @brief @p keys as clashes, with the values of @p present that may be shown. */
std::vector<Clash> clashes_of(Store store, const std::vector<Text>& keys, const Fields& present);

/** @brief The first row with the id @p uid, which is empty for the settings alone; null for none. */
const Row* find_row(const std::vector<Row>& rows, Store store, const Text& uid);

/** @brief A new random id. */
Text new_id();

/** Which ids were missing or there twice. */
struct IdsGiven {
    bool records = false;
    bool entries = false;
    /** A record had one: what was kept under it has no owner any more. */
    bool lost = false;
};

/** @brief Gives a new id to each saved system, scan list and entry of a scan list that has none or one that came before.
 * The entries of the row at @p last give way to those of all others. */
IdsGiven give_ids(Store store, std::vector<Row>* rows, std::size_t last);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_MERGE_H_ */
