// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The terminal program's RadioReference imports as saved systems, with the receiver that config.ini names.
 *
 * It reads and gives back; it writes nothing and takes no lock. The imports and their records stay as they are.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_TERMINAL_SYSTEMS_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_TERMINAL_SYSTEMS_H_

#include <array>
#include <cstddef>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/runtime/config.h>
#include <string>
#include <vector>

namespace dsd_library {

struct TerminalSystems {
    /** A new record for each import or pair, in the order of their paths, without a mark and without an id. */
    std::vector<Row> systems;
    /** How many imports stay files, a pair counting once, by StaysFile. */
    std::array<std::size_t, kStaysFileReasons> staying{};
    /** The same by their names, but for those of StaysFile::OtherKind: a list is no system that is missing. */
    std::vector<LeftOut::Import> left;
    /** Fields of the settings that config.ini states: automatic ppm, and the RadioReference name and key. None when it
        could not be read whole. */
    Fields settings;
    /** config.ini, or a file it includes, cannot be read now for a reason that lies outside of it: no right, a disk error,
        too little memory. Another time it may, and what is here may be more then. */
    bool config_unread = false;

    std::size_t
    staying_for(StaysFile why) const {
        return staying[static_cast<std::size_t>(why)];
    }
};

/**
 * @brief What becomes of @p imports, as dsd_app_import_list_read() gives them, on the receiver of the config.ini at
 * dsd_user_config_default_path().
 *
 * A pair (dsd_app_import_pairs()) is one system. Of the receiver a record has what config.ini states of gain, ppm,
 * bandwidth and squelch. The rest is the app's own at each start.
 *
 * A start of it runs as "Use this system" in the terminal, but for this:
 * - The volume, and the level beneath an automatic squelch, have no place in a record.
 * - P25 simulcast is "-mq", as in every system that the window makes: all decoders stay on, while the terminal leaves
 *   on those of P25 and DMR alone.
 * - Gain, ppm and squelch stated for an rtl_tcp server count, though the terminal passes over them without an
 *   `rtl_freq`.
 * - TETRA without a stated bandwidth starts at the one it needs. The terminal is open at another by then, and refuses
 *   it.
 * - A gain above the highest is the highest, also one so large that the terminal takes none from it.
 */
TerminalSystems terminal_systems(const dsd_app_import_list& imports);

/** @brief The fields of the record @p fields that say on which radio its system or scan list is received, with the squelch
 * of a system; empty when it is none. What system_of_import() takes. */
Fields receiver_in(const Fields& fields);

/**
 * @brief The same for one import, or for a pair with @p second: its record in @p row. One without a path is of no file.
 * @param receiver The fields of a record that say on which receiver; null for the one of config.ini.
 * @return Whether there is one; else @p why not.
 */
bool system_of_import(const dsd_app_import_entry& first, const dsd_app_import_entry* second, const Fields* receiver,
                      Row* row, StaysFile* why);

/** @brief The same on the radio that @p session names, what a running session would save as its config. An RTL-SDR has
 * its bias tee on or off as @p bias_tee says, which a config does not, and never as it is set for all systems. */
bool system_of_import(const dsd_app_import_entry& first, const dsd_app_import_entry* second,
                      const dsdneoUserConfig& session, bool bias_tee, Row* row, StaysFile* why);

/** @brief Whether the input that @p config names is a radio, also one that no saved system can have. */
bool names_radio(const dsdneoUserConfig& config);

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_TERMINAL_SYSTEMS_H_ */
