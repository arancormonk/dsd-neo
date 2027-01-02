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

#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/session_message.h>
#include <string>
#include <vector>

namespace dsd_library {

class Library;

enum class Program { Terminal, Window };

/** What is said once in each program it concerns. */
enum class Notice {
    /** To the program that made the library: what it brought. */
    Brought,
    /** To the other one: that both have the same lists now. Not while the data folder has several. */
    SharedNow,
    /** Imports that could not become saved systems (LeftOut). */
    LeftOut,
    /** Files of the window that no library can have (LeftOut). */
    FilesLeft,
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
    /** What it is about: each loss that was not told yet, or the data folder. One that is empty for what can be only
     * once. */
    std::vector<std::string> incidents;
    /** The library of which it is said. */
    std::string mark;
    dsd_session::Message said;
};

/** What did not become a part of the library when it was made, and stays where it is. */
struct LeftOut {
    /** One import, or the two files of a pair. None that is no more than a list, which nobody takes for a system. */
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

/** @brief Why the terminal has no shared lists in this run, for who asks for one: @p lists is OLD or NONE, and @p why
 * what the start said. */
dsd_session::Message lists_said(Source lists, const Obstacle& why);

/** What the window says while it works on its own lists. */
struct OwnLists {
    /** Why, as it was found at the start, with what to do, and what it means until then; empty for no reason. */
    std::vector<dsd_session::Message> said;
    /** Nobody can do anything about it: for who looks for it, and not for everybody. */
    bool only_on_request = false;
};

/** @brief The same for the window, where @p why is why it has no shared lists (obstacle()). */
OwnLists own_lists_said(const Obstacle& why);

/** @brief What the user agrees to by going on with what is here (go_on()), a sentence each. Every other folder that
 * @p data is used with is named, however long that is: nobody is put out whom the user was not shown. */
std::vector<dsd_session::Message> accept_said(const Damage& damage, const Pairing& data);

/** @brief Why there are no lists now, and what the user can do about it before trying again; none where the log alone can
 * tell. @p why is what the start said with DSD_APP_LISTS_NONE. */
dsd_session::Message unavailable_said(const Obstacle& why);

/** What came of going on with what is here. */
struct WentOn {
    /** Nothing is lost any more, and the data folder is this library's alone. */
    bool done = false;
    Pairing data;
    /** Why it is not done; none when it is. */
    dsd_session::Message said;
};

/**
 * @brief Goes on with what is here, as the user agreed to when @p shown and @p data were shown: reads the library and
 * asks for the data folder anew, accepts the losses, and then takes the folder (take_folder()). What is another one by
 * now is not agreed to. What was accepted stays so when the folder could not be taken.
 */
WentOn go_on(Library* library, const Damage& shown, const Pairing& data);

/** @brief What @p one was lost of, in a sentence: "scan lists". */
const char* lost_name(const Damage::One& one);

/** @brief Why @p why kept an import from being a saved system, for one import: "config.ini names the receiver by its
 * number". */
const char* left_out_reason(StaysFile why);

/** @brief What was lost, and after it what was left out, a row each in UTF-8: "Scan lists: could not be read; the file is
 * kept as scan_lists.json.unreadable-1", "Metro: config.ini names the receiver by its number". */
std::vector<std::string> left_rows(const LeftOut& left, const Damage& damage);

/** @brief What a program says of a change of its own old lists that dsd_app_old_lists_may_change() refused for @p why. */
dsd_session::Message old_change_said(dsd_app_lists_reason why);

} // namespace dsd_library

#endif /* DSD_NEO_APP_CONTROL_LIBRARY_NOTICES_H */
