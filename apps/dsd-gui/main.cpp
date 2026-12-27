// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The desktop window's entry point.
 */

#include <QCoreApplication>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QString>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/log.h>
#include <memory>
#include <signal.h>

#include "backup_model.h"
#include "call_history_exporter.h"
#include "decoder_host_desktop.h"
#include "import_service.h"
#include "qt_ui.h"
#include "quit_coordinator.h"
#include "quit_signals.h"
#include "self_test.h"
#include "startup_gc_policy.h"
#include "ui_controller.h"

namespace {

/* Whether a file is being read in or written out: a CSV or replay import, a backup, a history export. */
bool
files_busy(const QQmlApplicationEngine& engine) {
    const auto* imports = engine.findChild<dsd_qt::ImportService*>();
    const auto* backup = engine.findChild<dsd_qt::BackupModel*>();
    const auto* history = engine.findChild<dsd_qt::CallHistoryExporter*>();
    return (imports != nullptr && imports->busy()) || (backup != nullptr && backup->busy())
           || (history != nullptr && history->busy());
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
    steps.filesBusy = [&engine] { return files_busy(engine); };
    // exit(), not quit(): that one asks the window first, which asks the coordinator.
    steps.quit = [] { QCoreApplication::exit(0); };
    return steps;
}

} // namespace

int
main(int argc, char* argv[]) {
    dsd_gui::apply_startup_gc_policy(); // before any thread starts
    dsd_qt::ui_apply_style();

    const QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("DSD-neo"));
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo"));

    // The signals are the window's, not a session's: it closes on them as it does from its own button.
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_NO_SIGNAL_HANDLERS", "1");
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN); // a reader that goes away costs its output an error, never the app
#endif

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
#if QT_CONFIG(sessionmanager)
    QObject::connect(
        &app, &QGuiApplication::commitDataRequest, &quit, [&quit] { quit.endOfDesktopSession(); },
        Qt::DirectConnection);
#endif

    const dsd_gui::SelfTestRequest selfTest = dsd_gui::self_test_request(QCoreApplication::arguments());
    if (selfTest.asked) {
        dsd_gui::self_test_start(*engine, selfTest.picture);
    }
    const int rc = QGuiApplication::exec();
    host->refuseStarts();
    if (quit.taking() != dsd_gui::QuitCoordinator::Taking::NotAsked && host->isRunning()) {
        // "Close now", or a second signal: the session has not ended, and joining it is what was not waited for. The
        // models saved what they hold when the event loop ended.
        (void)fflush(nullptr);
        std::_Exit(rc);
    }
    engine.reset(); // the models save what they hold as they go, before the host they read
    host.reset();
    return rc;
}
