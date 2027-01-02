// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Entry points a platform host uses to bring up the shared Qt Quick UI.
 */

#ifndef DSD_NEO_SRC_UI_QT_QT_UI_H_
#define DSD_NEO_SRC_UI_QT_QT_UI_H_

class QObject;
class QQmlApplicationEngine;

namespace dsd_qt {

namespace backup {
enum class ApplyOutcome;
struct ApplyResult;
} // namespace backup

class AppPrefs;
class DecoderHost;
class ImportService;
class ImportedFilesModel;
class ListenPins;
class ReplayStore;
class SavedSystemsModel;
class ScanListsModel;

/**
 * @brief Pin the look shared by every platform.
 *
 * Must run before the QML engine loads anything, and before a QGuiApplication is
 * required — style selection is process-global.
 */
void ui_apply_style(void);

/**
 * @brief Register QML types, expose @p host, and load the root QML document.
 * @param engine Engine owned by the caller; must outlive the UI.
 * @param host Decoder lifecycle implementation owned by the caller.
 * @param restore What came of a restore that waited, from a caller who has recovered the settings
 * (recover_settings_files()) and settled that before; neither is done once more then. Null has both done here.
 * @return true when the root document instantiated a window.
 */
bool ui_load(QQmlApplicationEngine& engine, DecoderHost* host, const backup::ApplyResult* restore = nullptr);

/**
 * @brief Applies a restore that waits, once it is known which lists the window works on and before any model reads one.
 *
 * Only a window that works on its own lists applies one, and only while these may be changed
 * (dsd_app_old_lists_may_change()); else it is Deferred. With the library nobody reads the lists that it is for, and
 * while it is not known which lists there are nobody can tell: it stays as it is then, and the second is Deferred, so
 * that nothing is removed on the strength of lists that are not settled.
 */
backup::ApplyResult settle_restore(const DecoderHost* host);

/** @brief What ui_load() does first when nobody has: recover_settings_files(), and settle_restore(). */
backup::ApplyResult recover_settings_and_apply_restore(const DecoderHost* host);

/**
 * @brief Clear what saved systems and scan lists name of library files that are gone.
 *
 * load_listen_pins() runs it, from ui_load(), once the models have loaded and the pins are built: the paths the
 * library pruned this load, and every path into ImportedFilesModel::libraryRoot() whose file no longer exists, so a
 * clear whose save failed at one launch is done at a later one. A path outside the library is left as it is.
 *
 * While the terminal program has the same files this only asks for ImportedFilesModel::cleanUpShared(), which does the
 * same to the records of the shared library, and leaves both models alone.
 */
void prune_missing_csv_paths(ImportedFilesModel* importedFiles, SavedSystemsModel* systems, ScanListsModel* scanLists);

/**
 * @brief Build the shortcuts pinned to Listen over the loaded models, then run prune_missing_csv_paths().
 *
 * ui_load() publishes what this returns, owned by @p owner. The pins are built first so they see each saved row's
 * RadioReference group as stored: a system pin whose row the cleanup takes out of its group then moves to the group's
 * lead, as it does when the row is edited out of the group (issue #801).
 */
ListenPins* load_listen_pins(AppPrefs* prefs, ImportedFilesModel* importedFiles, SavedSystemsModel* systems,
                             ScanListsModel* scanLists, QObject* owner);

/**
 * @brief Make the replay store (#832) over the loaded saved systems, owned by @p owner, and run its startup work.
 *
 * ui_load() calls it once the saved systems have loaded: the store becomes the systems' replay store, reclaims the
 * pending copies no system names (not when @p restore says a restore is still waiting to apply or stopped part-way,
 * Deferred or Stuck: its stores are not settled) and starts the cached-replay migration on the import worker.
 */
ReplayStore* load_replays(DecoderHost* host, ImportService* imports, SavedSystemsModel* systems,
                          backup::ApplyOutcome restore, QObject* owner);

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_QT_UI_H_ */
