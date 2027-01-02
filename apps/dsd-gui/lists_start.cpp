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
#include <utility>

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

/* No session runs before the window is there. */
dsd_qt::backup::ApplyResult
apply_restore() {
    return dsd_qt::backup::apply_pending_restore({});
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

ListsStart::ListsStart(bool makesFirst, std::function<dsd_qt::backup::ApplyResult()> applyRestore)
    : m_makesFirst(makesFirst), m_applyRestore(applyRestore ? std::move(applyRestore) : apply_restore),
      m_config(config_folder()) {}

void
ListsStart::askOwner() {
    m_owner = dsd_library::find_owner(m_config, data_folder());
}

/* Before a first library is made of the window's lists a restore that the user confirmed goes into them. What the maker is
   told of it: lists that stay where they are have no part in it, and where nobody can tell which these are it waits.
   Without one the maker finds for itself what cannot be told, and says which file that is. */
dsd_qt::backup::ApplyOutcome
ListsStart::settleRestore(dsd_library::Present present) {
    using dsd_library::FolderBefore;
    using dsd_qt::backup::ApplyOutcome;
    const FolderBefore before = dsd_library::folder_before(data_folder(), m_config);
    if (present == dsd_library::Present::Untold || before == FolderBefore::Untold) {
        return dsd_qt::backup::pending_confirmed() == dsd_qt::backup::Confirmed::No ? ApplyOutcome::None
                                                                                    : ApplyOutcome::Deferred;
    }
    m_bringsLists = m_makesFirst && m_owner.is == dsd_library::FolderOwner::Is::Ours
                    && present == dsd_library::Present::Nothing && before == FolderBefore::Free;
    if (!m_bringsLists) {
        return ApplyOutcome::None;
    }
    dsd_qt::backup::ApplyResult result = m_applyRestore();
    const ApplyOutcome outcome = result.outcome;
    // At another try nothing is left of one that was settled, and what came of it then is what the user is told.
    const bool wasSettled =
        m_restored && (m_restored->outcome == ApplyOutcome::Applied || m_restored->outcome == ApplyOutcome::Failed);
    if (outcome != ApplyOutcome::None || !wasSettled) {
        m_restored = std::move(result);
    }
    return outcome;
}

void
ListsStart::start(bool mended, const ListsStartWindows& windows) {
    m_bringsLists = false;
    const dsd_qt::backup::ApplyOutcome restore = settleRestore(dsd_library::probe(m_config));
    const bool takesLong =
        m_bringsLists && dsd_qt::backup::restore_settled(restore) && brings_more_files_than(kFilesInNoTime);
    if (takesLong) {
        windows.showStill();
    }
    dsd_library::StartRequest request =
        dsd_qt::first_library_request(m_config, m_makesFirst, restore, m_bringsLists, mended, &m_brought);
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
