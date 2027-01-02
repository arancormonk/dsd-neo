// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The first library, made by the desktop window of its own old lists and of the terminal's imports: what it gives
 * to start() (<dsd-neo/app_control/library_start.h>) as StartRequest::make.
 *
 * The old stores and files are only read. The window's imported files are copied into `imports`, for which this program
 * has to share: when no library comes of it then, it goes on sharing in this run, so who wants to know the lists asks
 * source().
 *
 * Files that were copied stay, whatever happens then: they are whole, and nothing names them yet. The next try takes an
 * import that is there, is the same and is named by nobody in the place of a copy of its own, a RadioReference pair only
 * for a pair. One that was changed since is the user's by now, and the file is brought beside it; so is a pair of which
 * only one half is there and the same, and that half stays. The terminal's own import of the same content is taken too,
 * and both programs have that one. It becomes a system all the same, unless a saved system of the window names it then.
 *
 * C++ only. Before the program starts threads.
 */
#ifndef DSD_NEO_APP_CONTROL_LIBRARY_WINDOW_H
#define DSD_NEO_APP_CONTROL_LIBRARY_WINDOW_H

#include <array>
#include <cstddef>
#include <dsd-neo/app_control/library_start.h>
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
    /** Its path is no UTF-8, or has a '$' or a '~' that a start expands, so that a saved system would name another file. */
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

/** The window's own lists. */
struct WindowSource {
    /** Its data folder, with '/', as the paths in its records begin. */
    std::string data_dir;
    /** Nothing is made when the lists in there are to stay where they are by now: the data folder is another library's,
     * or they were left on purpose. Else it is made without them. */
    bool have_to_come = false;
    /** What the programs share of its settings, by the names of read_settings(). */
    Fields settings;
    /** They were damaged at this start and mended: some can be missing. */
    bool settings_mended = false;
    /** The file they are in. A kept copy of it, `<file>.unreadable-N`, says that it was damaged at an earlier start. */
    std::string settings_file;
};

/** What went into the library, to be told to the user once start() says DSD_APP_LISTS_MADE. */
struct WindowBrought {
    /** Of the window. */
    std::size_t systems = 0;
    std::size_t scan_lists = 0;
    std::size_t profiles = 0;
    std::size_t files = 0;
    /** The stores that are damaged: what could be told of them is in. */
    std::vector<std::string> damaged;
    /** The files of the list of imported files that no library can have and that stay where they are. */
    std::vector<std::string> staying;
    /** Of the terminal, and how many of its imports stay files, by StaysFile. */
    std::size_t terminal_systems = 0;
    std::array<std::size_t, kStaysFileReasons> terminal_staying{};
};

/**
 * @brief Makes the library in @p config_dir, which has to be the folder of the config.ini at
 * dsd_user_config_default_path(), of the window's @p lists, and after them of the terminal's imports and config.ini.
 *
 * The files go in and the library is renamed to its place with one hold of the lock between the programs, which is waited
 * for 5 seconds.
 * @param program As for dsd_managed_share().
 * @param brought Set only when there is no obstacle.
 */
Obstacle make_of_window(const std::string& config_dir, const std::string& program, const WindowSource& lists,
                        WindowBrought* brought);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_WINDOW_H */
