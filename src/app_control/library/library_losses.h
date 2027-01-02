// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the lists of the library lost, and the note of it in `library/incomplete`, which outlives the save that
 * makes the stores whole again.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_LOSSES_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_LOSSES_H_

#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <vector>

#include "library_files.h"

namespace dsd_library {

struct Loaded;
struct LoadedStore;

/** The note as it was read. */
struct LossNote {
    FileLook look;
    /** Which note it is: another one each time it is written, whatever it says. One that cannot be read, or not
     * understood, is known by its file; "" for none. */
    std::string id;
    std::vector<Damage::One> lost;
    /** It cannot be read, or not understood: it stays as it is until the user goes on without what was lost. */
    bool is_unknown = false;
};

/** @brief The name of its file in the library's folder. */
constexpr const char* kLossNoteName = "incomplete";

/** @brief What the file @p text says. One that cannot be read, or not understood, is Damage::Why::Unknown. */
LossNote loss_note(const FileText& text);

/** @brief The text of a new note of @p lost. */
Json loss_text(const std::vector<Damage::One>& lost);

/** @brief Adds what was lost before the library was made to @p lost, if it is not among them. */
void add_loss(Store store, Damage::Why why, const std::string& kept, std::vector<Damage::One>* lost);

/** @brief Has @p note say by itself that it could not be told what was lost, for a new one written in its place. */
void take_over(LossNote* note);

/** @brief Adds to @p note what @p store shows now that it has lost. That has an id of its own once it is to be noted,
 * @p is_noted, and is known until then by the note and by what is in the store.
 * @return Whether it has lost something. */
bool add_losses_of(Store store, const LoadedStore& read, bool is_noted, LossNote* note);

/** @brief All that is noted in @p now, and what is wrong with its stores and was not noted yet. */
Damage losses_of(const Loaded& now);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_LOSSES_H_ */
