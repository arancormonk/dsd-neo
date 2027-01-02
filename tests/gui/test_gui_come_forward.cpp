// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Which window a second start brings forward (apps/dsd-gui/come_forward.h).
 */

#include <QByteArray>
#include <QGuiApplication>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QWindow>
#include <Qt>
#include <QtLogging>
#include <qflags.h>
#include <qwindowdefs.h>

#include "come_forward.h"
#include "single_instance.h"
#include "startup_message.h"

using dsd_gui::SingleInstance;

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

bool
is_minimized(const QWindow& window) {
    return (window.windowStates() & Qt::WindowMinimized) != 0;
}

/* A window of a start that is not done yet: the program has no other one, and it is closed once it came forward. */
void
test_a_message(SingleInstance& instance) {
    int met = 0;
    QTimer::singleShot(0, &instance, [&instance, &met] {
        const QWindowList windows = QGuiApplication::topLevelWindows();
        check("message: one window", windows.size() == 1);
        for (QWindow* window : windows) {
            window->showMinimized();
            check("message: put away", is_minimized(*window));
            Q_EMIT instance.raiseRequested();
            check("message: comes forward", window->isVisible() && !is_minimized(*window));
            met++;
            window->close();
        }
    });
    dsd_gui::show_startup_message(QStringLiteral("A word"));
    check("message: it was there", met == 1);
}

/* The program's own window, with what belongs to it and one that it has not shown yet. */
void
test_the_window(SingleInstance& instance) {
    QWindow hidden; // the window comes last, as Qt lists them in this order
    QWindow dialog;
    QWindow tip;
    QWindow main;
    dialog.setTransientParent(&main);
    tip.setFlags(Qt::ToolTip);
    dialog.showMinimized();
    tip.show();
    main.showMinimized();
    check("window: put away", is_minimized(main));
    Q_EMIT instance.raiseRequested();
    check("window: comes forward", main.isVisible() && !is_minimized(main));
    check("window: its dialog is left alone", is_minimized(dialog));
    check("window: a hidden one stays hidden", !hidden.isVisible());

    main.showMaximized();
    Q_EMIT instance.raiseRequested();
    check("window: it still fills the screen", main.windowStates() == Qt::WindowMaximized);
    main.setWindowStates(Qt::WindowMaximized | Qt::WindowMinimized);
    Q_EMIT instance.raiseRequested();
    check("window: put away, it fills the screen again", main.windowStates() == Qt::WindowMaximized);

    main.hide();
    Q_EMIT instance.raiseRequested();
    check("window: hidden, it stays so", !main.isVisible() && !hidden.isVisible());
}

} // namespace

int
main(int argc, char** argv) {
    const QGuiApplication app(argc, argv);
    QGuiApplication::setQuitOnLastWindowClosed(true);
    const QTemporaryDir dir;
    check("folder", dir.isValid());
    SingleInstance instance(QStringList{dir.path()}, QByteArray("test"));
    dsd_gui::come_forward_when_asked(instance);
    Q_EMIT instance.raiseRequested(); // no window yet
    test_a_message(instance);
    test_a_message(instance); // another one after it
    test_the_window(instance);
    if (g_failures == 0) {
        qInfo("GUI_COME_FORWARD: all passed");
    }
    return g_failures == 0 ? 0 : 1;
}
