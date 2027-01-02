// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the setup's questions came to, as a saved system of the shared library, when a start of it gives the decoder
 * the same options.
 *
 * It is not the answers that are compared. A record is made of the options that the setup left, the arguments of its start
 * are read by the decoder's own parser into options of their own, and those are held against the first ones, byte for
 * byte but for a list of what does not count (setup_difference()).
 *
 * That start has the shared settings of the library as every start has them. Only following encrypted calls, the hang time
 * and lockouts are taken as the setup's session has them: no question of the setup is about them, and a start takes them
 * from the library. A receiver or options that are set for all systems and change something are a difference, but for
 * automatic ppm.
 *
 * C++ only.
 */
#ifndef DSD_NEO_APP_CONTROL_SETUP_SYSTEM_H
#define DSD_NEO_APP_CONTROL_SETUP_SYSTEM_H

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <string>
#include <vector>

namespace dsd_library {

struct SetupSystem {
    /** What cannot be kept in a saved system, in the user's words, to go before "cannot be kept there"; empty when all of
     * it can. */
    std::string obstacle;
    /** The record, without a name, a mark and an id. */
    Row row;
    /** Its files in `imports` and `library`, as they were now (Library::add()). */
    std::vector<PickedFile> files;
    /** A name for it: "DMR 450.5 MHz". */
    Text name;
    /** The shared settings that it was compared with, without those that no start reads. */
    Row settings;
};

/** @brief Whether @p library, as it was read last, can take a system that nobody asked it to take: its systems and its
 * settings are whole, and nothing of its lists was lost. Else a save would put a list with what is left of it in the
 * place of the damaged one, or add the system that was lost a second time. */
bool takes_systems(const Library& library);

/**
 * @brief The saved system that starts as the setup left @p opts and @p state, before the input is opened, with the
 * settings of @p library, which takes_systems().
 *
 * It reads the files that the setup named once more, and logs nothing. On the thread that ran the bootstrap, before
 * there are others.
 */
SetupSystem system_of_setup(const Library& library, const dsd_opts& opts, const dsd_state& state);

/** @brief What of the options @p setup, which the setup left, a start with the options @p saved would do otherwise, in the
 * user's words; empty when nothing is. Both input specs have been read into them. */
std::string setup_difference(const dsd_opts& setup, const dsd_opts& saved);

/** @brief Whether @p library, as it was read last, has a system that is @p fields but for its name. */
bool has_system(const Library& library, const Fields& fields);

/**
 * @brief Adds @p row, of the library @p row.mark, by the program's own doing: a Clash without fields when @p is_new says
 * no of what is there when it goes in, CannotRead when its systems are not whole by then, and nothing is changed.
 */
Saved add_new_system(Library* library, const Row& row, const std::vector<PickedFile>& files,
                     const Library::Check& is_new);

/** @brief What to say when @p saved is not Ok: @p not_saved, "Not saved in your list.", and why; of one that may be saved
 * all the same only that, since nobody knows. */
std::string not_saved_text(const std::string& not_saved, const Saved& saved);

/**
 * @brief add_new_system() of @p system as @p name in the library @p mark, where nobody has it yet (has_system()) and the
 * shared settings are those that it was compared with.
 * @param is_there Whether somebody has it, of a Clash without fields: else the settings are others by now.
 */
Saved save_setup(Library* library, const std::string& mark, const SetupSystem& system, const Text& name,
                 bool* is_there);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_SETUP_SYSTEM_H */
