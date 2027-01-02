// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "lists_start.h"

#include <QDir>
#include <QDirIterator>
#include <QString>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/runtime/config.h>
#include <qflags.h>

#include "backup_apply.h"
#include "first_library.h"
#include "json_store.h"

namespace dsd_gui {

namespace {

/* So many files are copied before anybody asks where the window is. */
constexpr int kFilesInNoTime = 50;

/* The folder of config.ini, which both programs go by; "" for none. */
std::string
config_folder() {
    const char* const config = dsd_user_config_default_path();
    const std::string path = config != nullptr ? config : "";
    const std::string::size_type end = path.find_last_of("/\\");
    return path.substr(0, end == std::string::npos ? 0 : end);
}

std::string
data_folder() {
    return dsd_qt::json_store_root().toStdString();
}

} // namespace

bool
brings_more_files_than(int most) {
    QDirIterator files(dsd_qt::json_store_path(QStringLiteral("imports")),
                       QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDirIterator::Subdirectories);
    int count = 0;
    while (count <= most && files.hasNext()) {
        (void)files.next();
        count++;
    }
    return count > most;
}

ListsStart::ListsStart(bool makesFirst) : m_makesFirst(makesFirst), m_config(config_folder()) {}

void
ListsStart::askOwner() {
    m_owner = dsd_library::find_owner(m_config, data_folder());
}

void
ListsStart::start(bool mended, const ListsStartWindows& windows) {
    using dsd_qt::backup::ApplyOutcome;
    const dsd_library::Present present = dsd_library::probe(m_config);
    const dsd_library::FolderBefore before = dsd_library::folder_before(data_folder(), m_config);
    // What the maker is told of a restore. One that the user confirmed is not in the lists yet, so these are not what a first
    // library is made of; lists that stay where they are have no part in it.
    const bool isTold = present != dsd_library::Present::Untold && before != dsd_library::FolderBefore::Untold;
    const bool waits = before == dsd_library::FolderBefore::Free && dsd_qt::backup::pending_committed();
    const ApplyOutcome restore = !isTold || waits ? ApplyOutcome::Deferred : ApplyOutcome::None;
    const bool takesLong = m_makesFirst && m_owner.is == dsd_library::FolderOwner::Is::Ours
                           && restore == ApplyOutcome::None && present == dsd_library::Present::Nothing
                           && before == dsd_library::FolderBefore::Free && brings_more_files_than(kFilesInNoTime);
    if (takesLong) {
        windows.showStill();
    }
    dsd_library::StartRequest request =
        dsd_qt::first_library_request(m_config, m_makesFirst, restore, mended, &m_brought);
    request.owner = m_owner;
    m_started = dsd_library::start(request, nullptr);
    if (takesLong) {
        windows.hideStill();
    }
}

bool
ListsStart::decide(bool mended, const ListsStartWindows& windows) {
    start(mended, windows);
    while (m_started.source == DSD_APP_LISTS_NONE) {
        if (!windows.askAgain(m_started.obstacle)) {
            return false;
        }
        if (m_owner.is == dsd_library::FolderOwner::Is::Untold) {
            // It can be told by now. The folders can be made by this process since, so no first library is made in them.
            m_owner = dsd_library::FolderOwner();
            m_makesFirst = false;
        }
        start(mended, windows);
    }
    return true;
}

} // namespace dsd_gui
