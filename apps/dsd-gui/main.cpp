// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The desktop window's entry point.
 */

#include <QChar>
#include <QCoreApplication>
#include <QEvent>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIcon>
#include <QList>
#include <QMap>
#include <QObject>
#include <QQmlApplicationEngine>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QWindow>
#include <Qt>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/signal_search.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <memory>
#include <optional>
#include <signal.h>

#include "app_prefs.h"
#include "backup_apply.h"
#include "backup_model.h"
#include "call_history_exporter.h"
#include "call_history_model.h"
#include "capture_store.h"
#include "come_forward.h"
#include "console_capture.h"
#include "decoder_host_desktop.h"
#include "diagnostics_log.h"
#include "end_process.h"
#include "heard_talkgroup_store.h"
#include "import_service.h"
#include "json_store.h"
#include "launch_word.h"
#include "lists_start.h"
#include "map_tile_worker.h"
#include "qml_gc_policy.h"
#include "qt_ui.h"
#include "quit_coordinator.h"
#include "quit_signals.h"
#include "recording_store.h"
#include "self_test.h"
#include "session_input_qt.h"
#include "settings_path.h"
#include "settings_recovery.h"
#include "signal_search_model.h"
#include "single_instance.h"
#include "startup_message.h"
#include "ui_controller.h"
#include "ui_words.h"
#include "window_place.h"

/* DSD_APP_LIBRARY, which the build gives (apps/CMakeLists.txt), is what the window does with a library that the
   programs share: 0 nothing, as if it knew of none; 1 works on it, and makes the first one; 2 works on one that is
   there, and makes none. */

namespace {

constexpr int kTeardownMs = 10000;

/* Whether @p Model says so of itself, where the UI has one. */
template <typename Model>
bool
says(const QQmlApplicationEngine& engine, bool (Model::*question)() const) {
    const auto* model = engine.findChild<Model*>();
    return model != nullptr && (model->*question)();
}

/* Whether a file is being read in, written out or deleted: an import, a backup, an export, what the UI remembers, or a
   recording the user is rid of, which an upload or the player can still hold. */
bool
files_busy(const QQmlApplicationEngine& engine, const dsd_gui::DecoderHostDesktop& host) {
    return host.recordingTransferActive() || says(engine, &dsd_qt::ImportService::busy)
           || says(engine, &dsd_qt::BackupModel::busy) || says(engine, &dsd_qt::CallHistoryExporter::busy)
           || says(engine, &dsd_qt::SignalSearchModel::exportBusy) || says(engine, &dsd_qt::CallHistoryModel::saving)
           || says(engine, &dsd_qt::HeardTalkgroupStore::writing) || says(engine, &dsd_qt::RecordingStore::deleting)
           || says(engine, &dsd_qt::CaptureStore::deleting);
}

/* The settings file's name alone: before the folder is this process's and the file is repaired, it must not be read. */
QString
settings_file() {
    return dsd_qt::settings_file_path(QSettings::IniFormat, dsd_qt::AppPrefs::settingsOrganization(),
                                      dsd_qt::AppPrefs::settingsApplication());
}

/* The folders whose files have one writer: the app's data, and the settings and the exports in the making, which another
   data folder can share. */
QStringList
owned_folders() {
    return {dsd_qt::json_store_root(), QFileInfo(settings_file()).path(),
            QStandardPaths::writableLocation(QStandardPaths::CacheLocation)};
}

dsd_gui::QuitSteps
quit_steps(dsd_gui::DecoderHostDesktop& host, const QQmlApplicationEngine& engine, int code) {
    dsd_gui::QuitSteps steps;
    steps.refuseStarts = [&host] { host.refuseStarts(); };
    steps.stopSession = [&host](bool byUser) {
        if (byUser) {
            host.stop();
        } else {
            host.stopAfterUploads();
        }
    };
    steps.sessionRuns = [&host] {
        host.refresh();
        return host.engineBusy();
    };
    steps.waitForEnd = [&host](int ms) { return host.waitForEnd(ms); };
    steps.settle = [&engine] {
        if (auto* controller = engine.findChild<dsd_qt::UiController*>()) {
            controller->settleForQuit();
        }
    };
    steps.waitForSaves = [&engine](int ms) {
        if (auto* history = engine.findChild<dsd_qt::CallHistoryModel*>()) {
            (void)history->waitForSaves(ms / 2);
        }
        if (auto* heard = engine.findChild<dsd_qt::HeardTalkgroupStore*>()) {
            heard->waitForWrites(ms / 2);
        }
    };
    steps.filesBusy = [&engine, &host] { return files_busy(engine, host); };
    // exit(), not quit(): that one asks the window first, which asks the coordinator.
    steps.quit = [code] { QCoreApplication::exit(code); };
    steps.endWithin = [code](int ms) { dsd_gui::end_within(ms, code); };
    steps.endNow = [code] {
        dsd_qt::DiagnosticsLog::flushAtQuit(); // bounded
        dsd_gui::end_process(code);
    };
    return steps;
}

/* Why no window opens, in the log and, unless this is a self-test, to the user. The program's exit code. */
int
cannot_open(bool selfTest, const QString& why) {
    LOG_ERROR("%s\n", qPrintable(why));
    if (!selfTest) {
        dsd_gui::show_startup_message(why);
    }
    return 1;
}

/* Why there are no lists now, where that tells the user something, and that they are as they were. */
QString
why_no_lists(const dsd_library::Obstacle& why) {
    const QString reason = dsd_qt::session_sentence(dsd_library::unavailable_said(why));
    const QString unchanged = QCoreApplication::translate("main", "Nothing in them was changed.");
    const bool isGone = why.reason == DSD_APP_LISTS_GONE;
    return isGone ? reason : reason.isEmpty() ? unchanged : reason + QLatin1Char(' ') + unchanged;
}

/* The start on the library of the programs, as it is before the folders are this process's; none where the window knows of no
   library. A self-test has folders of its own, and no library. */
std::unique_ptr<dsd_gui::ListsStart>
lists_start(bool selfTest) {
    if (DSD_APP_LIBRARY == 0 || selfTest) {
        return nullptr;
    }
    auto lists = std::make_unique<dsd_gui::ListsStart>(DSD_APP_LIBRARY == 1);
    lists->askOwner();
    return lists;
}

/* Which lists the window works on, before anything reads one. Whether the program goes on. */
bool
decide_on_lists(dsd_gui::ListsStart& lists) {
    const bool mended = dsd_qt::recover_settings_files();
    const int appearance = dsd_qt::AppPrefs::readPortable().value(QStringLiteral("ui/appearance")).toInt();
    std::unique_ptr<dsd_gui::StillWindow> still;
    dsd_gui::ListsStartWindows windows;
    windows.showStill = [&still, appearance] {
        still = std::make_unique<dsd_gui::StillWindow>(
            QCoreApplication::translate("main", "Getting your lists ready\u2026"), appearance);
    };
    windows.hideStill = [&still] { still.reset(); };
    windows.askAgain = [appearance](const dsd_library::Obstacle& why) {
        return dsd_gui::ask_to_try_again(QCoreApplication::translate("main", "Saved lists are unavailable."),
                                         why_no_lists(why), appearance);
    };
    return lists.decide(mended, windows);
}

/* Load the UI and run it until it quits. The program's exit code. */
int
run_window(const QGuiApplication& app, QQmlApplicationEngine& engine, dsd_gui::DecoderHostDesktop& host,
           dsd_gui::SingleInstance& instance, const dsd_gui::SelfTestRequest& selfTest,
           const dsd_qt::backup::ApplyResult* restore, std::unique_ptr<dsd_gui::WindowPlaceKeeper>& place) {
    dsd_qt::use_computer_words();
    if (!dsd_qt::ui_load(engine, &host, restore)) {
        return cannot_open(selfTest.asked, QCoreApplication::translate(
                                               "main", "The window could not be loaded. A part of Qt it needs may be "
                                                       "missing: install DSD-neo again."));
    }
    dsd_gui::QuitCoordinator quit(
        quit_steps(host, engine, selfTest.asked ? 1 : 0)); // a self-test cut short has not passed
    host.setQuitCoordinator(&quit);
    if (!dsd_gui::watch_quit_signals(&quit, [&quit](int number) { quit.requestOrQuitNow(number == SIGINT); })) {
        LOG_WARN("The window could not take over the quit signals; they end it at once.\n");
    }
#ifndef QT_NO_SESSIONMANAGER
    // A logout is announced, and can still be called off: what there is is saved, and nothing ends.
    QObject::connect(
        &app, &QGuiApplication::commitDataRequest, &quit, [&quit] { quit.saveNow(); }, Qt::DirectConnection);
#endif

    // It comes about: on Windows the process ends when this returns, with no event loop left. After an ordinary close there
    // is nothing left to do.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &quit, [&quit] { quit.endOfDesktopSession(); });

    instance.setClosing([&quit] { return quit.taking() != dsd_gui::QuitCoordinator::Taking::NotAsked; });

    // The UI's first window, at the place it was left; its file was read, and repaired if need be, by ui_load().
    place = std::make_unique<dsd_gui::WindowPlaceKeeper>(qobject_cast<QWindow*>(engine.rootObjects().value(0)),
                                                         settings_file());
    place->open();

    if (selfTest.asked) {
        dsd_gui::self_test_start(engine, selfTest.picture);
    }
    const int rc = QGuiApplication::exec();
    instance.setClosing(nullptr); // it asked what goes with this call
    return rc;
}

/* Makes the folders this process's, and says to a dsd-neo that waits for it how that went. Else the exit code: another window
   has them, and came forward, or the user was told why there is none here. */
std::optional<int>
claim_the_folders(dsd_gui::SingleInstance& instance, dsd_gui::LaunchWord& launched, bool selfTest) {
    QString why;
    switch (instance.claim()) {
        case dsd_gui::SingleInstance::Claim::Owner: return launched.open() ? std::nullopt : std::optional<int>(1);
        case dsd_gui::SingleInstance::Claim::Raised: (void)launched.say("raised"); return 0;
        case dsd_gui::SingleInstance::Claim::Elsewhere:
            why = QCoreApplication::translate("main",
                                              "DSD-neo is already open on another desktop or with other settings. "
                                              "Close it there, then open it here.");
            break;
        case dsd_gui::SingleInstance::Claim::Starting:
            why = QCoreApplication::translate("main", "DSD-neo is still starting. Its window opens in a moment.");
            break;
        case dsd_gui::SingleInstance::Claim::NoStores:
            why = QCoreApplication::translate("main", "DSD-neo cannot use one of its folders: %1")
                      .arg(owned_folders().join(QStringLiteral(", ")));
            break;
    }
    (void)launched.say("busy");
    return cannot_open(selfTest, why);
}

} // namespace

int
main(int argc, char* argv[]) {
    // Before any thread starts, which is when the environment may be written; Qt reads this of it for each QML engine.
    // nosemgrep: dsd-neo.no-environment-write -- Qt's own input, written by the first line of main()
    (void)dsd_qt::applyQmlGcPolicy();
    dsd_gui::LaunchWord launched(argc, argv); // before anything can start a process that would inherit its pipe
    dsd_qt::ui_apply_style();

    const QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("DSD-neo"));
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo"));
    QGuiApplication::setDesktopFileName(QStringLiteral("dsd-neo")); // Wayland takes the icon from that entry
    QGuiApplication::setWindowIcon(QIcon(QStringLiteral(":/dsd-gui/dsd-neo.png")));
    const dsd_gui::SelfTestRequest selfTest = dsd_gui::self_test_request(QCoreApplication::arguments());
    std::unique_ptr<dsd_gui::SelfTestStores> selfTestStores;
    if (selfTest.asked) {
        selfTestStores = std::make_unique<dsd_gui::SelfTestStores>();
        if (!selfTestStores->ready()) {
            return cannot_open(true, QStringLiteral("self-test: no folder of its own could be made"));
        }
    }

#ifdef SIGPIPE
    (void)signal(SIGPIPE, SIG_IGN); // a reader that goes away costs its output an error, never the app
#endif
    // A dsd-neo that started this one goes on in its terminal if it ends without a word: nothing is read or written yet.
    if (launched.awaited() && !dsd_gui::shows_windows(QGuiApplication::platformName())) {
        return 1;
    }

    const std::unique_ptr<dsd_gui::ListsStart> lists = lists_start(selfTest.asked);

    // Before the first store is read: they have one writer.
    dsd_gui::SingleInstance instance(owned_folders(), dsd_gui::place_of_start());
    dsd_gui::come_forward_when_asked(instance); // from the first window on, be it only a message
    if (const std::optional<int> ended = claim_the_folders(instance, launched, selfTest.asked)) {
        return *ended;
    }

    // The signals are the window's, not a session's: it closes on them as it does from its own button.
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_NO_SIGNAL_HANDLERS", "1");

    std::optional<dsd_qt::backup::ApplyResult> restore; // none where ui_load() is to see to that and to the settings
    if (lists) {
        dsd_qt::DiagnosticsLog::holdRecords(); // without a thread or a file, until the lists are there
        if (!decide_on_lists(*lists)) {
            (void)dsd_qt::DiagnosticsLog::instance(); // what was held is in it now
            dsd_qt::DiagnosticsLog::flushAtQuit();
            dsd_qt::DiagnosticsLog::closeFiles();
            return 1;
        }
        restore = lists->restored() ? lists->restored() : dsd_qt::settle_restore(nullptr);
    }

    // What the decoder prints; the log's messages reach Diagnostics by its own tap, which ui_load() installs.
    dsd_qt::DiagnosticsLog::StreamCapture records(dsd_qt::DiagnosticsLog::instance(), QStringLiteral("stderr"));
    dsd_gui::ConsoleCapture console([&records](const char* bytes, size_t len) { records.feed(bytes, len); });

    auto host = std::make_unique<dsd_gui::DecoderHostDesktop>();
    auto engine = std::make_unique<QQmlApplicationEngine>();
    std::unique_ptr<dsd_gui::WindowPlaceKeeper> place;
    const int rc = run_window(app, *engine, *host, instance, selfTest, restore ? &*restore : nullptr, place);
    host->refuseStarts();
    // What is left waits for disks and threads, and nobody is asked any more.
    if (selfTest.asked) {
        dsd_gui::self_test_closes_within(kTeardownMs);
    } else {
        dsd_gui::end_within(kTeardownMs, rc);
    }
    place.reset();  // it can have the window's last place to write
    engine.reset(); // the models save what they hold as they go, before the host they read
    // What the UI left to be deleted later, such as the pictures of its canvases: no event loop comes to it any more, and
    // it needs Qt's libraries as they are now.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    host.reset();
    dsd_app_signal_search_store_close(); // its worker writes to a store this process still owns
    // The decoder's last lines, once nothing prints any more.
    console.stop();
    records.finish();
    dsd_qt::DiagnosticsLog::closeFiles(); // while the folder is still this process's
    // So is the cache folder, for a map tile being stored: until its thread is done, or the limit above ends them all.
    (void)dsd_qt::MapTileWorker::shutdownThreads(kTeardownMs);
    return rc;
}
