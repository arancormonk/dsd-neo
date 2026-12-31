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
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <vector>

namespace dsd_library {

/** Why an import stays a file and nothing more. The first that fits counts. */
enum class StaysFile {
    /** Its record cannot be read. */
    Unreadable,
    /** Not from RadioReference, or no talkgroup list or channel map. */
    OtherKind,
    /** Its record does not say how to receive the system, or not in a way that can be used. */
    NoRecipe,
    /** Its path is no UTF-8, so that a saved system would name another file. */
    PathNoText,
    /** config.ini could not be read whole, or no start takes it. */
    ConfigNotRead,
    /** config.ini names the RTL-SDR by its number, which says nothing on another day. */
    ReceiverNumber,
    /** config.ini names a receiver by a serial that is not valid. */
    ReceiverSerial,
    /** config.ini names a SoapySDR device, which no saved system can have yet. */
    ReceiverSoapy,
    /** A start would refuse the system on that receiver (saved_row_error()): TETRA at another bandwidth than it needs,
        a frequency that an Airspy does not tune, an address that is none, a squelch that no option takes. */
    CannotStart
};

constexpr std::size_t kStaysFileReasons = 9;

struct TerminalSystems {
    /** A new record for each import or pair, in the order of their paths, without a mark and without an id. */
    std::vector<Row> systems;
    /** How many imports stay files, a pair counting once, by StaysFile. */
    std::array<std::size_t, kStaysFileReasons> staying{};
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

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_TERMINAL_SYSTEMS_H_ */
