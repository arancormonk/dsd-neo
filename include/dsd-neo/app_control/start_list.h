// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What a program without the window can start, as one list: the saved systems and the scan lists of the shared
 * library, then the config file with its profiles (<dsd-neo/app_control/config_entries.h>).
 *
 * An entry is asked for by its name or its id. The id of a config is "config.ini", or "config.ini:" and the profile,
 * whatever its file is called. Before an id can stand what it is the id of: "system:", "scan:", "config:".
 *
 * Nothing here holds a key. A name can hold anything: for a screen or a file it goes through shown_text().
 *
 * C++ only.
 */
#ifndef DSD_NEO_APP_CONTROL_START_LIST_H
#define DSD_NEO_APP_CONTROL_START_LIST_H

#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <vector>

namespace dsd_session {
struct ConfigEntry;
} // namespace dsd_session

namespace dsd_library {

/* ---- What a saved system looks like in a list ---- */

/** How a start of it runs now, with the receiver that is set for all systems in the place of its own. */
struct SystemLook {
    /** "P25", "P25 LSM", "NFM", as the window's picker calls it where there is little room; "custom" for decode options
     * that no editor offers. An -mc among other options, which takes the LSM of "P25 LSM" away, is not seen. */
    Text mode;
    /** The receiver: "USB", "RTL-TCP", "file"; "options" when typed options choose it or its serial, and "unknown" when
     * what is set for all systems cannot be told, or for a serial or an address that no start takes: that can be anything,
     * a password too. */
    Text receiver;
    /** Which one: its serial, "192.0.2.1:1234", a port, or the name of the file. Empty for the first one there is, for a
     * file at an address, which can have a password in it, and for the last two. */
    Text which;
    /** What it tunes; 0 for an input that is not tuned, for a text that is no frequency, and for the last two. */
    std::uint32_t hz = 0;
    /** Whether it follows calls, as its options and those for all systems have it in the end. */
    bool trunked = false;
};

/** @param settings What is set for all systems; null when that cannot be read. */
SystemLook look_of(const StoredSystem& system, const StoredSettings* settings);

/** @brief How long before @p now @p when was, both in seconds: "2 days ago", "just now"; "never" for 0. */
std::string heard_ago(std::int64_t when, std::int64_t now);

/* ---- The list ---- */

enum class StartKind { System, ScanList, Config };

struct StartEntry {
    StartKind kind = StartKind::System;
    /** The record's id, or that of the config: "config.ini", or "config.ini:" and the name of the profile. What a screen
     * cannot show of such a name is there as "\xNN" for each byte, so that no two profiles have one id. */
    Text id;
    Text name;
    /** What it decodes (SystemLook::mode): "P25 trunked", "scan list"; empty when a config leaves it open. */
    Text mode;
    /** What the receiver is tuned to first; 0 for none, or when only the start tells. */
    std::uint32_t hz = 0;
    /** SystemLook::receiver; can be empty. */
    Text receiver;
    /** In seconds since 1970; 0 for never, and for a config. */
    std::int64_t last_heard = 0;
    /** Of a system that is called like another one, what tells it from that: its own receiver, "from the terminal", or both
     * with a comma. Empty for every other entry, and when neither does. */
    Text apart;
    /** Why it cannot be started here, as the end of its line; empty when it can be tried. */
    Text obstacle;
    /** Of a config alone. */
    std::string config_path;
    std::string config_profile;
};

/** @brief @p config as the list has it. */
StartEntry config_start_entry(const dsd_session::ConfigEntry& config);

struct StartList {
    /** Of Library::load(). Unless it is Ok, only configs are listed. */
    Status status = Status::Failed;
    /** Whether all systems and scan lists are there: a damaged store has the others. */
    bool whole = false;
    /** The library they are from. */
    std::string mark;
    /** Those heard last first, then those never heard as the library has them, then the configs. */
    std::vector<StartEntry> entries;
};

/** @brief Reads @p library anew, and the config file. Not for the thread that decodes or draws. */
StartList start_list(Library* library);

/** @brief The places in @p entries of those that @p asked names: by their id, else by the name as it is written, else by
 * the name in any case of A to Z. A config is asked for by its id, or by that with the profile's name as it is in the
 * file: the name of the file can be that of a system. None, or several, when it names no single one. */
std::vector<std::size_t> entries_named(const std::vector<StartEntry>& entries, const Text& asked);

/** @brief The places in @p entries of those with @p part in their name, in any case of A to Z. */
std::vector<std::size_t> entries_with(const std::vector<StartEntry>& entries, const Text& part);

/** @brief The name of @p kind before an id: "system", "scan" or "config". */
const char* start_kind_name(StartKind kind);

/** @brief The id of @p entry with its kind, which names it alone: "system:0a0b...". */
Text full_id(const StartEntry& entry);

/** @brief @p text in UTF-8 for one line of a screen or a file: a tab as "\t" and a line end as "\n" in letters, and
 * U+FFFD for every other control character, those that turn the writing direction too, and for half of a surrogate
 * pair. */
std::string shown_text(const Text& text);

/** @brief The text of the UTF-8 @p bytes, as they come from a command line or a terminal. */
Text text_from_utf8(const std::string& bytes);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_START_LIST_H */
