// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A staged backup on its way into the library that the programs share (<dsd-neo/app_control/library_backup.h>):
 * the question for the user, and then the whole of it added, or put in the place of everything.
 */
#ifndef DSD_NEO_SRC_UI_QT_LIBRARY_RESTORE_H_
#define DSD_NEO_SRC_UI_QT_LIBRARY_RESTORE_H_

#include <QMap>
#include <QString>
#include <QVariant>
#include <QVariantMap>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_backup.h>
#include <memory>
#include <vector>

namespace dsd_library {
struct Backup;
} // namespace dsd_library

namespace dsd_qt {

class AppPrefs;
class ImportedFilesModel;

/**
 * Each call waits for the disk and for other programs: for a worker, one call at a time. Nothing is held between them.
 *
 * What it answers is for the screen: numbers, names of lists and sentences, and no value of a setting or a record. A
 * question is a map, and every number in it is from plans that were made after the last change, both from one reading:
 *
 *     adds, here, goes   {systems, scanLists, profiles, files}: what comes in, what is here already, and what goes when
 *                        everything is replaced (that one without files)
 *     versions           how many of the records that come in are other versions of ones that are here
 *     recordings         how many of the systems that come in need their recording chosen again; -1 when that is not known
 *     extras             how many of them carry options for the decoder; -1 as above
 *     addText            why it cannot be added now, a sentence; empty when it can
 *     replaceText        the same for replacing
 *     settingsUnread     it cannot be replaced, for the settings of the backup cannot be read
 *     addCutOff          names of lists that may not find a file any more that they name, when it is added
 *     replaceCutOff      the same when it replaces everything
 *     damaged            something here could not be read, and is not counted in goes
 *
 * An answer has "ok", and when that is false "error" and "text", a sentence of the library's if it has one:
 *
 *     Changed     nothing was changed: something else would come in or go by now than was asked
 *     InUse       nothing was changed: a session uses a file. "usedBy" says whose
 *     Partly      "in" came in, and something else did not
 *     Uncertain   "in" came in, and nobody can tell what else did
 *     NotReplaced the lists are as they were, or nobody can tell, and imported files of the backup can be here now
 *     Library     nothing was changed, for the reason in "text"
 *     StagingFailed  the staged backup cannot be read
 *
 * "in" is a map as "adds". "leftFiles" is how many files could not be put back as they were. Each answer but Ok of add()
 * and replace() has "question" when a new one could be made, and no number of before is to be shown again; without it
 * ask() is the way on. What is still to add is what the new question adds.
 */
class LibraryRestore {
  public:
    /** @param folder The staged backup. @param root The folder that the paths in its records begin with. */
    LibraryRestore(const QString& folder, const QString& root);

    /** @brief Reads the backup, and what it comes to now. @return An answer with its question. */
    QVariantMap ask();

    /** @brief Adds what the last question said. Ok has "in". */
    QVariantMap add();

    /** @brief Puts the backup in the place of everything, as the last question said, and its frequencies for the Signal
     * search to pass over in the place of those here. Ok has "avoidsSaved". */
    QVariantMap replace();

    /** @brief The settings of the backup that are the window's own with a library (AppPrefs::adoptOwn()), for the window
     * alone. They were read whole when it was asked. */
    const QVariantMap&
    ownSettings() const {
        return m_ownSettings;
    }

  private:
    bool readWindowPart();
    void readSystems();
    int countAdded(const std::vector<bool>& which) const;
    QVariantMap question() const;
    /** @p answer with the question as it is now, if one can be made; else nothing that was asked holds any more. */
    QVariantMap askedAgain(QVariantMap answer);

    QString m_folder;
    QString m_root;
    std::shared_ptr<const dsd_library::Backup> m_backup;
    bool m_windowPartRead = false;
    QVariantMap m_ownSettings;
    std::vector<std::uint32_t> m_avoids;
    /* For each system of the backup, in its order. */
    std::vector<bool> m_needRecording;
    std::vector<bool> m_haveExtras;
    dsd_library::Library m_library;
    dsd_library::AddPlan m_add;
    dsd_library::ReplacePlan m_replace;
};

/**
 * @brief What the window does once LibraryRestore changed the library, or may have: shows it as it is now, and of a backup
 * that replaced everything takes @p own, the window's own settings (null for any other answer).
 * @return False when those are not saved for good.
 */
bool take_over_restore(const QVariantMap* own, AppPrefs* prefs, ImportedFilesModel* files);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_LIBRARY_RESTORE_H_ */
