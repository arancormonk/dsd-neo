// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the list of saved systems (library_systems.cpp) has for the form of one (library_editor.cpp).
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_SYSTEMS_LIST_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_SYSTEMS_LIST_H_

#include <array>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_systems.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <vector>

namespace dsd_library {

#ifdef _WIN32
constexpr char16_t kPathSeparator = u'\\';
#else
constexpr char16_t kPathSeparator = u'/';
#endif

struct ListedSystem {
    Row row;
    std::string uid;
    std::string name;
    std::string mode;
    std::string frequency;
    std::string receiver;
    std::string start_line;
    std::string apart;
    dsd_app_system_row shown = {};
};

struct ModeName {
    const char16_t* flag;
    const char* label;
};

/** @brief The modes that the window's picker has (DECODE_MODES in Util.js), by what they are called where there is
 * little room. */
const std::array<ModeName, 13>& mode_names();

/** @brief @p text with what a sentence has room for, and without control characters: of one that is longer than 40 letters
 * its beginning and its end. */
std::string short_text(const std::string& text);

/** @brief The name of the file @p path as it may be shown (shown_file()); "not known" when it may not. */
std::string file_name_of(const Text& path);

struct OwnReceiver {
    /** Equal for the same receiver alone (dsd_session::receiver_identity()). Never to be shown. */
    Text identity;
    /** "USB 00000001", "RTL-TCP 192.0.2.1:1234", as it may be shown. */
    std::string text;
};

/** @brief The receiver that @p system names itself, whatever is set for all systems. */
OwnReceiver own_receiver(const StoredSystem& system);

/**
 * @brief What stands behind the name of each of @p systems, in their order, in a list of them: its own receiver where
 * others of its name have another one, and "from the terminal" where it alone of those on its receiver is from there.
 * Empty for one that no other is called like, and where nothing of that tells it from another. Names are compared in any
 * case of A to Z, as --system looks for one (entries_named()).
 *
 * It is the rule of the window for the sites of a card (site_disambiguations() in site_groups.h), which also counts those
 * that are left.
 */
std::vector<std::string> told_apart(const std::vector<Row>& systems);

/** @brief The path of an import as the programs store it: with '/' where the system has @p separator. */
Text shared_path(Text path, char16_t separator = kPathSeparator);

/** @brief The sentence for @p saved, about the system that the user calls @p name. */
std::string said_of(const Saved& saved, const std::string& name = std::string());

} // namespace dsd_library

struct dsd_app_systems {
    dsd_library::Library library;
    std::vector<dsd_library::ListedSystem> rows;
    /* The scan lists that the last question told of. */
    std::vector<dsd_library::Text> agreed;
    std::string said;

    dsd_app_systems();
};

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_SYSTEMS_LIST_H_ */
