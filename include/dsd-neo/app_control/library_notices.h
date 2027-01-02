// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the programs say once about the library (<dsd-neo/app_control/library.h>) they share, and what did not
 * become a part of it.
 *
 *     for (const Owed& one : library.owed(Program::Window, data, has_variable)) ...      message_text() of one.said
 *     library.told(Program::Window, {one});                                             once the user has seen it
 *
 * No frontend has a sentence of its own for any of this.
 */
#ifndef DSD_NEO_APP_CONTROL_LIBRARY_NOTICES_H
#define DSD_NEO_APP_CONTROL_LIBRARY_NOTICES_H

#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/session_message.h>
#include <string>
#include <vector>

namespace dsd_library {

/* <dsd-neo/app_control/library_owners.h> */
enum class Owners;
struct Pairing;

enum class Program { Terminal, Window };

/** What is said once in each program it concerns. */
enum class Notice {
    /** To the program that made the library: what it brought. */
    Brought,
    /** To the other one: that both have the same lists now. Not while the data folder has several. */
    SharedNow,
    /** Imports that could not become saved systems (LeftOut). */
    LeftOut,
    /** In the window: a session of a saved system does not take the settings of DSD_NEO_CONFIG any more. */
    ConfigVariable,
    /** There are lists in another folder too, or old ones that were left as they are. */
    Elsewhere,
    /** Something was lost (Library::damage()). */
    Lost
};

/** One that was not said yet, with its sentence. */
struct Owed {
    Notice what = Notice::Brought;
    /** Which incident it is about: what was lost after one was told of is told again. Empty for what can be only once. */
    std::string incident;
    dsd_session::Message said;
};

/** What did not become a part of the library when it was made, and stays where it is. */
struct LeftOut {
    struct Import {
        /** As the list of imports calls it. */
        std::string name;
        StaysFile why = StaysFile::Unreadable;
    };

    std::vector<Import> imports;
    /** Files of the window that no library can have. */
    std::vector<std::string> window_files;
};

/** @brief Why nothing is removed now that has no owner; none for Certain. */
dsd_session::Message owners_said(Owners owners, const Pairing& data);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_NOTICES_H */
