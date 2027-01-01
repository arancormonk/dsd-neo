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

/** @brief The name of the file @p path. "not known" for an address, which can have a password in it; what is behind a "?",
 * which can be a key, is left out. */
std::string file_name_of(const Text& path);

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
