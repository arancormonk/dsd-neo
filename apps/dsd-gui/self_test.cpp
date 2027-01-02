// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "self_test.h"

#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QList>
#include <QObject>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <Qt>
#include <dsd-neo/core/safe_api.h>
#include <initializer_list>
#include <qsystemdetection.h>
#include <stdio.h>
#include <string>

#include "diagnostics_log.h"
#include "end_process.h"
#include "json_store.h"

namespace dsd_gui {

SelfTestRequest
self_test_request(const QStringList& arguments) {
    SelfTestRequest request;
    const QString option = QStringLiteral("--self-test");
    for (const QString& argument : arguments.mid(1)) {
        if (argument == option) {
            request.asked = true;
        } else if (argument.startsWith(option + QLatin1Char('='))) {
            request.asked = true;
            request.picture = argument.mid(option.size() + 1);
        }
    }
    return request;
}

/* Removes the folder above @p dir if it is empty: the organization's, unless the user's app is in it. In Qt's test mode
   also those above that, up to the folder that Qt makes for it. */
static void
remove_empty_above(const QString& dir) {
    QString at = QFileInfo(dir).path();
    bool is_gone = QDir().rmdir(at);
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
    while (is_gone && at.contains(QStringLiteral("qttest/"))) {
        at = QFileInfo(at).path();
        is_gone = QDir().rmdir(at);
    }
#endif
    (void)is_gone;
}

SelfTestStores::SelfTestStores() {
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
    QStandardPaths::setTestModeEnabled(true);
#endif
    QCoreApplication::setApplicationName(
        QStringLiteral("DSD-neo-self-test-%1").arg(QCoreApplication::applicationPid()));
    if (!ready()) {
        return;
    }
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, m_settings.path());
}

bool
SelfTestStores::ready() const {
    return m_settings.isValid();
}

SelfTestStores::~SelfTestStores() {
    if (!ready()) {
        return;
    }
    dsd_qt::DiagnosticsLog::closeFiles();
    for (const auto place :
         {QStandardPaths::AppDataLocation, QStandardPaths::AppConfigLocation, QStandardPaths::CacheLocation}) {
        const QString dir = QStandardPaths::writableLocation(place);
        if (dir.contains(QCoreApplication::applicationName())) {
            (void)dsd_qt::json_store_remove_tree(dir);
            remove_empty_above(dir);
        }
    }
}

static void
finish(QQuickWindow* window, const QString& picture) {
    DSD_FPRINTF(stdout, "self-test: drawn on platform '%s', graphics API %d, %dx%d\n",
                qPrintable(QGuiApplication::platformName()),
                static_cast<int>(window->rendererInterface()->graphicsApi()), window->width(), window->height());
    (void)fflush(stdout); // whatever ends the process from here on, it was drawn
    if (!picture.isEmpty() && !window->grabWindow().save(picture)) {
        DSD_FPRINTF(stderr, "self-test: the picture could not be written\n");
        QCoreApplication::exit(1);
        return;
    }
    QCoreApplication::exit(0);
}

void
self_test_start(const QQmlApplicationEngine& engine, const QString& picture) {
    const QList<QObject*> roots = engine.rootObjects();
    auto* window = roots.isEmpty() ? nullptr : qobject_cast<QQuickWindow*>(roots.first());
    if (window == nullptr) {
        DSD_FPRINTF(stderr, "self-test: there is no window\n");
        QTimer::singleShot(0, QCoreApplication::instance(), [] { QCoreApplication::exit(1); });
        return;
    }
    // frameSwapped comes from the thread that draws; a drawn frame of a window that is not on screen counts for nothing.
    QObject::connect(
        window, &QQuickWindow::frameSwapped, window,
        [window, picture, done = false]() mutable {
            if (!done && window->isExposed()) {
                done = true;
                // A moment for what is still sliding or fading into place.
                QTimer::singleShot(1500, window, [window, picture] { finish(window, picture); });
            }
        },
        Qt::QueuedConnection);
    QTimer::singleShot(kSelfTestLimitMs, window, [] {
        DSD_FPRINTF(stderr, "self-test: no window was drawn within %d s\n", kSelfTestLimitMs / 1000);
        QCoreApplication::exit(1);
    });
    window->requestUpdate();
}

void
self_test_closes_within(int ms) {
    end_within(ms, kSelfTestHungClosing, "self-test: closing took longer than " + std::to_string(ms / 1000) + " s\n");
}

} // namespace dsd_gui
