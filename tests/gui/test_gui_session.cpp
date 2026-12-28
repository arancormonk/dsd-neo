// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A session from end to end: the window's own UI starts a saved system, the decoder plays a recording, and its
 * call and its text arrive where the user looks for them.
 */

#include <QChar>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QGuiApplication>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QObject>
#include <QQmlApplicationEngine>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QtGlobal>
#include <dsd-neo/platform/env.h>
#include <functional>
#include <memory>
#include <stddef.h>
#include <utility>

#include "../test_support/qt_test_paths.h"
#include "call_history_model.h"
#include "console_capture.h"
#include "decoder_host.h"
#include "decoder_host_desktop.h"
#include "diagnostics_log.h"
#include "qml_gc_policy.h"
#include "qt_ui.h"
#include "saved_systems_model.h"

using Host = dsd_qt::DecoderHost;

namespace {

/* Without sound: a runner may have no output to open. */
class SilentHost : public dsd_gui::DecoderHostDesktop {
  public:
    bool
    start(const QStringList& argv) override {
        QStringList silent = argv;
        const qsizetype at = silent.indexOf(QStringLiteral("-o"));
        if (at >= 0 && at + 1 < silent.size()) {
            silent[at + 1] = QStringLiteral("null");
        }
        return dsd_gui::DecoderHostDesktop::start(silent);
    }
};

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

bool
wait_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 60000) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 20);
    }
    return true;
}

void
test_a_recording(QQmlApplicationEngine& engine, const dsd_gui::DecoderHostDesktop& host, const QString& capture) {
    auto* systems = engine.findChild<dsd_qt::SavedSystemsModel*>();
    const auto* history = engine.findChild<dsd_qt::CallHistoryModel*>();
    QObject* window = engine.rootObjects().value(0);
    if (systems == nullptr || history == nullptr || window == nullptr) {
        check("the UI is there", false);
        return;
    }
    check("the system is saved",
          systems->add({{"name", "Recording"},
                        {"sourceType", "file"},
                        {"filePath", QString()},
                        {"decodeFlag", "-fa"},
                        {"extraArgs", QStringLiteral("--iq-replay %1 --iq-replay-rate fast").arg(capture)}}));
    check("no calls yet", history->rowCount() == 0);

    QList<Host::SessionState> states;
    QObject::connect(&host, &Host::sessionStateChanged, window, [&] { states.append(host.sessionState()); });
    const QVariant uid = systems->get(0).value(QStringLiteral("uid"));
    check("the UI starts it", QMetaObject::invokeMethod(window, "startSavedByUid", Q_ARG(QVariant, uid),
                                                        Q_ARG(QVariant, QVariant()), Q_ARG(QVariant, QVariant())));
    check("it runs and ends", wait_until([&] { return states.contains(Host::Idle) || states.contains(Host::Failed); }));
    check("as played to its end", states.value(0) == Host::Starting && states.contains(Host::Running)
                                      && states.last() == Host::Idle && host.terminalReason() == 1);
    check("its call is in History", wait_until([&] { return history->rowCount() > 0; }));
    check("the decoder's text is in Diagnostics", wait_until([] {
              return dsd_qt::DiagnosticsLog::instance()
                  .snapshot()
                  .join(QLatin1Char('\n'))
                  .contains(QStringLiteral("Sync:"));
          }));
    if (g_failures > 0) {
        qWarning("states %s, %d calls, failure %d/%d", qPrintable(QVariant::fromValue(states.size()).toString()),
                 history->rowCount(), host.inputFailureKind(), host.inputFailureCode());
    }
}

} // namespace

int
main(int argc, char** argv) {
    (void)dsd_qt::applyQmlGcPolicy(); // as the program does, before any thread
    // The caller's settings file: the decoder saves into it what a session ran with.
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr);
    const QGuiApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("gui-session-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    if (argc < 2) {
        qWarning("usage: %s <capture.iq>", argv[0]);
        return 1;
    }
    dsd_qt::ui_apply_style();
    dsd_qt::DiagnosticsLog::StreamCapture records(dsd_qt::DiagnosticsLog::instance(), QStringLiteral("stderr"));
    dsd_gui::ConsoleCapture console([&records](const char* bytes, size_t len) { records.feed(bytes, len); });
    SilentHost host;
    auto engine = std::make_unique<QQmlApplicationEngine>();
    check("the UI loads", dsd_qt::ui_load(*engine, &host));
    if (g_failures == 0) {
        test_a_recording(*engine, host, QCoreApplication::arguments().at(1));
    }
    engine.reset();
    // Windows removes no file that is open.
    console.stop();
    records.finish();
    dsd_qt::DiagnosticsLog::closeFiles();
    if (g_failures == 0) {
        qInfo("GUI_SESSION: all passed");
    }
    return g_failures == 0 ? 0 : 1;
}
