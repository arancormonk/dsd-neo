// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Which lists this run of the window works on: those of the library that the programs share, made of the window's
 * own if there is none yet, or its own.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_LISTS_START_H_
#define DSD_NEO_APPS_DSD_GUI_LISTS_START_H_

#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <functional>
#include <optional>
#include <string>

#include "backup_apply.h"

namespace dsd_gui {

/** What ListsStart shows meanwhile. */
struct ListsStartWindows {
    /** A first library is made of many files: shown until hideStill. */
    std::function<void()> showStill;
    std::function<void()> hideStill;
    /** There are no lists now, and why not. @return Whether to try again; else the program ends. */
    std::function<bool(const dsd_library::Obstacle& why)> askAgain;
};

/**
 * dsd_library::start() for the window, on its main thread and before anything reads a list:
 *
 *     ListsStart lists(makes_first);
 *     lists.askOwner();                       before SingleInstance::claim(), which makes missing folders
 *     if (!lists.decide(mended, windows)) ... once the folders are this process's and its settings were looked at
 */
class ListsStart {
  public:
    /** @param makesFirst Whether a first library may be made. Else one that is there is used, or begun anew where it was
     * removed, and the first one is not made.
     * @param applyRestore Applies a restore that waits (dsd_qt::backup::apply_pending_restore()). */
    explicit ListsStart(bool makesFirst, std::function<dsd_qt::backup::ApplyResult()> applyRestore = {});

    /** @brief Looks whose the folders are, and nothing else: those that are made from here on would be this user's. In
     * another user's, or where nobody can tell, nothing is made or shared then. */
    void askOwner();

    /**
     * @brief Decides it, asking the user as long as there are no lists.
     * @param mended Whether the settings were damaged at this start and mended (recover_settings_files()).
     * @return False when the user gave up: then the program has no lists and ends.
     */
    bool decide(bool mended, const ListsStartWindows& windows);

    const dsd_library::Started&
    started() const {
        return m_started;
    }

    /** @brief What the first library was made of, when started() says that it was made. */
    const dsd_library::WindowBrought&
    brought() const {
        return m_brought;
    }

    /** @brief What came of a restore that waited, when decide() has settled it: before a first library is made of the
     * lists that it is for. Else that is for dsd_qt::settle_restore(). */
    const std::optional<dsd_qt::backup::ApplyResult>&
    restored() const {
        return m_restored;
    }

  private:
    dsd_qt::backup::ApplyOutcome settleRestore(dsd_library::Present present);
    void start(bool mended, const ListsStartWindows& windows);

    bool m_makesFirst;
    const std::function<dsd_qt::backup::ApplyResult()> m_applyRestore;
    std::optional<dsd_qt::backup::ApplyResult> m_restored;
    const std::string m_config;
    dsd_library::FolderOwner m_owner;
    bool m_bringsLists = false; /* the first library is made of the window's own lists */
    dsd_library::Started m_started;
    dsd_library::WindowBrought m_brought;
};

/** @brief Whether more than @p most files are in the window's folder of imports, as a guess at how long a first library
 * takes: some of them may stay. Looks at no more than it takes to tell. */
bool brings_more_files_than(int most);

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_LISTS_START_H_ */
