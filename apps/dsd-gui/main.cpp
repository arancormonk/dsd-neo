// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The desktop window's entry point.
 */

#include <QCoreApplication>
#include <QFileInfo>
#include <QGuiApplication>
#include <QList>
#include <QQmlApplicationEngine>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QWindow>
#include <Qt>
#include <cstdlib>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/log.h>
#include <memory>
#include <signal.h>

#include "app_prefs.h"
#include "backup_model.h"
#include "call_history_exporter.h"
#include "call_history_model.h"
#include "console_capture.h"
#include "decoder_host_desktop.h"
#include "diagnostics_log.h"
#include "heard_talkgroup_store.h"
#include "import_service.h"
#include "json_store.h"
#include "qt_ui.h"
#include "quit_coordinator.h"
#include "quit_signals.h"
#include "self_test.h"
#include "signal_search_model.h"
#include "single_instance.h"
#include "startup_gc_policy.h"
#include "ui_controller.h"

namespace {

/* Whether @p Model says so of itself, where the UI has one. */
template <typename Model>
bool
says(const QQmlApplicationEngine& engine, bool (Model::*question)() const) {
    const auto* model = engine.findChild<Model*>();
    return model != nullptr && (model->*question)();
}

/* Whether a file is being read in or written out: an import, a backup, an export, or what the UI remembers. */
bool
files_busy(const QQmlApplicationEngine& engine) {
    return says(engine, &dsd_qt::ImportService::busy) || says(engine, &dsd_qt::BackupModel::busy)
           || says(engine, &dsd_qt::CallHistoryExporter::busy) || says(engine, &dsd_qt::SignalSearchModel::exportBusy)
           || says(engine, &dsd_qt::CallHistoryModel::saving) || says(engine, &dsd_qt::HeardTalkgroupStore::writing);
}

/* The folders whose files have one writer: the app's data, and the settings, which another data folder can share. */
QStringList
owned_folders() {
    const QSettings settings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
                             dsd_qt::AppPrefs::settingsApplication());
    return {dsd_qt::json_store_root(), QFileInfo(settings.fileName()).path()};
}

dsd_gui::QuitSteps
quit_steps(dsd_gui::DecoderHostDesktop& host, const QQmlApplicationEngine& engine) {
    dsd_gui::QuitSteps steps;
    steps.refuseStarts = [&host] { host.refuseStarts(); };
    steps.stopSession = [&host] { host.stop(); };
    steps.sessionRuns = [&host] {
        host.refresh();
        return host.isRunning();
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
    steps.filesBusy = [&engine] { return files_busy(engine); };
    // exit(), not quit(): that one asks the window first, which asks the coordinator.
    steps.quit = [] { QCoreApplication::exit(0); };
    return steps;
}

/* The window in front, from wherever it was. A desktop that lets no window take the focus marks it instead. */
void
come_forward(const QQmlApplicationEngine& engine) {
    const QList<QObject*> roots = engine.rootObjects();
    auto* window = roots.isEmpty() ? nullptr : qobject_cast<QWindow*>(roots.first());
    if (window == nullptr) {
        return;
    }
    if ((window->windowStates() & Qt::WindowMinimized) != 0) {
        window->setWindowStates(window->windowStates() & ~Qt::WindowMinimized);
    }
    window->show();
    window->raise();
    window->requestActivate();
    window->alert(0);
}

} // namespace

int
main(int argc, char* argv[]) {
    dsd_gui::apply_startup_gc_policy(); // before any thread starts
    dsd_qt::ui_apply_style();

    const QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("DSD-neo"));
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo"));
    const dsd_gui::SelfTestRequest selfTest = dsd_gui::self_test_request(QCoreApplication::arguments());
    std::unique_ptr<dsd_gui::SelfTestStores> selfTestStores;
    if (selfTest.asked) {
        selfTestStores = std::make_unique<dsd_gui::SelfTestStores>();
    }

    // Before the first store is read: they have one writer.
    dsd_gui::SingleInstance instance(owned_folders(), dsd_gui::place_of_start());
    switch (instance.claim()) {
        case dsd_gui::SingleInstance::Claim::Owner: break;
        case dsd_gui::SingleInstance::Claim::Raised: return 0;
        case dsd_gui::SingleInstance::Claim::Elsewhere:
            LOG_ERROR("DSD-neo is already open on another desktop or with other settings. Close it there first.\n");
            return 1;
        case dsd_gui::SingleInstance::Claim::NoStores:
            LOG_ERROR("DSD-neo cannot use one of its folders: %s\n",
                      qPrintable(owned_folders().join(QStringLiteral(", "))));
            return 1;
    }

    // The signals are the window's, not a session's: it closes on them as it does from its own button.
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_NO_SIGNAL_HANDLERS", "1");
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN); // a reader that goes away costs its output an error, never the app
#endif

    // What the decoder prints; the log's messages reach Diagnostics by its own tap, which ui_load() installs.
    dsd_qt::DiagnosticsLog::StreamCapture records(dsd_qt::DiagnosticsLog::instance(), QStringLiteral("stderr"));
    dsd_gui::ConsoleCapture console([&records](const char* bytes, size_t len) { records.feed(bytes, len); });

    auto host = std::make_unique<dsd_gui::DecoderHostDesktop>();
    auto engine = std::make_unique<QQmlApplicationEngine>();
    if (!dsd_qt::ui_load(*engine, host.get())) {
        return 1;
    }
    dsd_gui::QuitCoordinator quit(quit_steps(*host, *engine));
    host->setQuitCoordinator(&quit);
    if (!dsd_gui::watch_quit_signals(&quit, [&quit] { quit.requestOrQuitNow(); })) {
        LOG_WARN("The window could not take over the quit signals; they end it at once.\n");
    }
#ifndef QT_NO_SESSIONMANAGER
    QObject::connect(
        &app, &QGuiApplication::commitDataRequest, &quit, [&quit] { quit.endOfDesktopSession(); },
        Qt::DirectConnection);
#endif

    instance.setClosing([&quit] { return quit.taking() != dsd_gui::QuitCoordinator::Taking::NotAsked; });
    QObject::connect(&instance, &dsd_gui::SingleInstance::raiseRequested, engine.get(),
                     [&engine] { come_forward(*engine); });

    if (selfTest.asked) {
        dsd_gui::self_test_start(*engine, selfTest.picture);
    }
    const int rc = QGuiApplication::exec();
    host->refuseStarts();
    if (quit.hurried() && (host->isRunning() || files_busy(*engine))) {
        // "Close now", or a second signal: what is still going on is what was not to be waited for. The models saved what
        // they hold as the event loop ended. No stream is flushed: the decoder can be stuck in a write to one.
        std::_Exit(rc);
    }
    engine.reset(); // the models save what they hold as they go, before the host they read
    host.reset();
    // The decoder's last lines, once nothing prints any more.
    console.stop();
    records.finish();
    dsd_qt::DiagnosticsLog::flushAtQuit();
    return rc;
}
