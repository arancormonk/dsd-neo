// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Tells test_gui_first_start.py what is on the screen of the whole window, and presses a button for it.
 *
 * DSD_TEST_EYE is a port of this computer where the test listens. Its lines are "look", "press <objectName, text or
 * what a screen reader says>" and "close". Each is answered by a line of JSON. Without the variable nothing happens.
 *
 * On Windows and macOS the environment does not say where the window's folders are. They are those of Qt's test mode
 * there, never the user's own, for the run DSD_TEST_RUN alone (DsdTestQtStores), and all its settings are INI files in
 * DSD_TEST_SETTINGS: the native ones are the registry and the user's preferences. With DSD_TEST_FOLDER the program
 * removes these folders, prints them, its data folder first and a line each, and ends. Elsewhere it prints its data
 * folder alone.
 */

#include <QAccessible>
#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QList>
#include <QObject>
#include <QQuickItem>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTcpSocket>
#include <QVariant>
#include <QWindow>
#include <Qt>
#include <QtGlobal>
#include <cstdio>
#include <cstdlib>
#include <qsystemdetection.h>
#include <qtenvironmentvariables.h>
#include <utility>

#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
#include <QSettings>

#include "qt_test_paths.h"
#endif

namespace {

/* Each item that can be seen, or scrolled to. */
void
collect(QQuickItem* item, QList<QQuickItem*>* out) {
    if (!item->isVisible() || qFuzzyIsNull(item->opacity())) {
        return;
    }
    out->append(item);
    const QList<QQuickItem*> children = item->childItems();
    for (QQuickItem* child : children) {
        collect(child, out);
    }
}

QList<QQuickItem*>
on_the_screen() {
    QList<QQuickItem*> out;
    const QList<QWindow*> windows = QGuiApplication::topLevelWindows();
    for (QWindow* window : windows) {
        const auto* quick = qobject_cast<QQuickWindow*>(window);
        if (quick != nullptr && quick->isVisible()) {
            collect(quick->contentItem(), &out);
        }
    }
    return out;
}

QJsonObject
look() {
    QJsonArray items;
    for (const QQuickItem* item : on_the_screen()) {
        const QString text = item->property("text").toString();
        if (!item->objectName().isEmpty() || !text.isEmpty()) {
            items.append(QJsonObject{{QStringLiteral("name"), item->objectName()}, {QStringLiteral("text"), text}});
        }
    }
    return {{QStringLiteral("items"), items}};
}

/* As a screen reader presses it. */
QJsonObject
press(const QString& what) {
    for (QQuickItem* item : on_the_screen()) {
        QAccessibleInterface* const said = item->isEnabled() ? QAccessible::queryAccessibleInterface(item) : nullptr;
        if (said == nullptr
            || (item->objectName() != what && item->property("text").toString() != what
                && said->text(QAccessible::Name) != what)) {
            continue;
        }
        QAccessibleActionInterface* const does = said->actionInterface();
        if (does != nullptr && does->actionNames().contains(QAccessibleActionInterface::pressAction())) {
            does->doAction(QAccessibleActionInterface::pressAction());
            return {{QStringLiteral("pressed"), true}};
        }
    }
    return {{QStringLiteral("pressed"), false}};
}

/* As the user closes it, once the answer is on its way. */
QJsonObject
close_all() {
    const QList<QWindow*> windows = QGuiApplication::topLevelWindows();
    for (QWindow* window : windows) {
        if (window->isVisible()) {
            QMetaObject::invokeMethod(window, &QWindow::close, Qt::QueuedConnection);
        }
    }
    return {{QStringLiteral("closes"), true}};
}

void
answer(QTcpSocket* test) {
    while (test->canReadLine()) {
        const QString asked = QString::fromUtf8(test->readLine()).trimmed();
        const QString pressed = QStringLiteral("press ");
        const QJsonObject said = asked == QStringLiteral("look") ? look()
                                 : asked.startsWith(pressed)     ? press(asked.mid(pressed.size()))
                                                                 : close_all();
        (void)test->write(QJsonDocument(said).toJson(QJsonDocument::Compact) + '\n');
        (void)test->flush();
    }
}

/* Its folders, where the environment does not say them: after this they are those of the test. */
QStringList
folders() {
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
    QStandardPaths::setTestModeEnabled(true);
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, qEnvironmentVariable("DSD_TEST_SETTINGS"));
    const QString run = qEnvironmentVariable("DSD_TEST_RUN");
    if (run.isEmpty()) {
        qFatal("DSD_TEST_RUN does not say whose folders these are");
    }
    return DsdTestQtStores::foldersOf(run);
#else
    return {QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)};
#endif
}

void
open_the_eye() {
    if (qEnvironmentVariableIsSet("DSD_TEST_FOLDER")) {
        QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo")); // as main() does after this
        QCoreApplication::setApplicationName(QStringLiteral("DSD-neo"));
        const QStringList all = folders();
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
        DsdTestQtStores::clear(all);
#endif
        const QByteArray said = (all.join(u'\n') + u'\n').toUtf8();
        (void)std::fwrite(said.constData(), 1, static_cast<size_t>(said.size()), stdout);
        (void)std::fflush(stdout);
        std::_Exit(0);
    }
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
    /* main() gives the names after this, and each is a part of the path. */
    const auto named = [] { (void)folders(); };
    QObject::connect(QCoreApplication::instance(), &QCoreApplication::applicationNameChanged, named);
    QObject::connect(QCoreApplication::instance(), &QCoreApplication::organizationNameChanged, named);
    named();
#endif
    const int port = qEnvironmentVariableIntValue("DSD_TEST_EYE");
    if (port == 0) {
        return;
    }
    auto* test = new QTcpSocket(QCoreApplication::instance());
    QObject::connect(test, &QTcpSocket::readyRead, test, [test] { answer(test); });
    test->connectToHost(QHostAddress(QHostAddress::LocalHost), static_cast<quint16>(port));
}

} // namespace

Q_COREAPP_STARTUP_FUNCTION(open_the_eye)
