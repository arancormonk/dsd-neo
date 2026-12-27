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
#include <dsd-neo/platform/env.h>
#include <memory>
#include <signal.h>

#include "decoder_host_desktop.h"
#include "qt_ui.h"
#include "self_test.h"
#include "startup_gc_policy.h"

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
    const dsd_gui::SelfTestRequest selfTest = dsd_gui::self_test_request(QCoreApplication::arguments());
    if (selfTest.asked) {
        dsd_gui::self_test_start(*engine, selfTest.picture);
    }
    const int rc = QGuiApplication::exec();
    host->refuseStarts();
    engine.reset(); // the models save what they hold as they go, before the host they read
    host.reset();
    return rc;
}
