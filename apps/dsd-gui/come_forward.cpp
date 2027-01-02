// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "come_forward.h"

#include <QGuiApplication>
#include <QObject>
#include <QWindow>
#include <Qt>
#include <algorithm>
#include <qflags.h>
#include <qwindowdefs.h>

#include "single_instance.h"

namespace dsd_gui {

namespace {

/* Not a dialog, menu or tip, which has the window it belongs to. A minimized window counts as visible. */
bool
stands_alone(const QWindow* window) {
    return window->isVisible() && window->type() == Qt::Window && window->transientParent() == nullptr;
}

/* The window in front, from wherever it was. A desktop that lets no window take the focus marks it instead. */
void
come_forward() {
    const QWindowList windows = QGuiApplication::topLevelWindows();
    const auto found = std::find_if(windows.begin(), windows.end(), stands_alone);
    if (found == windows.end()) {
        return;
    }
    QWindow* window = *found;
    // Not by show(), which would make a window that fills the screen a small one.
    if ((window->windowStates() & Qt::WindowMinimized) != 0) {
        window->setWindowStates(window->windowStates() & ~Qt::WindowMinimized);
    }
    window->raise();
    window->requestActivate();
    window->alert(0);
}

} // namespace

void
come_forward_when_asked(SingleInstance& instance) {
    QObject::connect(&instance, &SingleInstance::raiseRequested, &instance, come_forward);
}

} // namespace dsd_gui
