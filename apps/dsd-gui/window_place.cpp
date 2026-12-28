// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "window_place.h"

#include <QDebug>
#include <QGuiApplication>
#include <QLatin1String>
#include <QMetaType>
#include <QScreen>
#include <QSettings>
#include <QVariant>
#include <QWindow>
#include <Qt>
#include <QtGlobal>
#include <algorithm>
#include <qflags.h>

namespace dsd_gui {

namespace {

constexpr int kSettleMs = 400;
/* As much of the window's top as it takes to get hold of it. */
constexpr QSize kHandle(120, 24);
/* No screen is this large: a size or position beyond it is a damaged file's. */
constexpr int kLargest = 32767;

constexpr QLatin1String kSizeKey("desktopWindow/size");
constexpr QLatin1String kPositionKey("desktopWindow/position");
constexpr QLatin1String kFillKey("desktopWindow/fill");

/* Whether windows are told where they are; Wayland keeps that to itself. */
bool
positions_known() {
    return !QGuiApplication::platformName().startsWith(QLatin1String("wayland"));
}

WindowPlace::Fill
fill_of(Qt::WindowStates states) {
    if ((states & Qt::WindowFullScreen) != 0) {
        return WindowPlace::Fill::FullScreen;
    }
    return (states & Qt::WindowMaximized) != 0 ? WindowPlace::Fill::Maximized : WindowPlace::Fill::None;
}

} // namespace

WindowPlace
place_to_open(const std::optional<WindowPlace>& saved, const QList<QRect>& screens, QSize smallest) {
    WindowPlace place = saved.value_or(WindowPlace{kFirstWindowSize, std::nullopt, WindowPlace::Fill::None});
    QRect screen = screens.value(0);
    if (place.position) {
        const QRect top(*place.position, QSize(place.size.width(), kHandle.height()));
        const auto holds = [&top](const QRect& area) {
            const QRect shown = area.intersected(top);
            return shown.width() >= kHandle.width() && shown.height() >= kHandle.height();
        };
        const auto found = std::find_if(screens.cbegin(), screens.cend(), holds);
        if (found != screens.cend()) {
            screen = *found;
        } else {
            place.position.reset();
        }
    }
    if (screen.isValid()) {
        place.size = place.size.boundedTo(screen.size());
    }
    place.size = place.size.expandedTo(smallest);
    return place;
}

WindowPlaceKeeper::WindowPlaceKeeper(QWindow* window, const QString& file, QObject* parent)
    : QObject(parent), m_window(window), m_file(file) {
    m_settled.setSingleShot(true);
    m_settled.setInterval(kSettleMs);
    connect(&m_settled, &QTimer::timeout, this, &WindowPlaceKeeper::note);
}

WindowPlaceKeeper::~WindowPlaceKeeper() {
    if (m_settled.isActive()) {
        note();
    }
}

void
WindowPlaceKeeper::open() {
    if (m_window == nullptr) {
        return;
    }
    QList<QRect> screens;
    for (const QScreen* screen : QGuiApplication::screens()) { // the main one is first
        screens.append(screen->availableGeometry());
    }
    m_place = place_to_open(read(m_file), screens, m_window->minimumSize());
    m_window->resize(m_place.size);
    if (m_place.position && positions_known()) {
        m_window->setPosition(*m_place.position);
    }
    const auto changed = [this] { m_settled.start(); };
    connect(m_window, &QWindow::widthChanged, this, changed);
    connect(m_window, &QWindow::heightChanged, this, changed);
    connect(m_window, &QWindow::xChanged, this, changed);
    connect(m_window, &QWindow::yChanged, this, changed);
    connect(m_window, &QWindow::windowStateChanged, this, changed);
    switch (m_place.fill) {
        case WindowPlace::Fill::Maximized: m_window->showMaximized(); break;
        case WindowPlace::Fill::FullScreen: m_window->showFullScreen(); break;
        case WindowPlace::Fill::None: m_window->showNormal(); break;
    }
}

void
WindowPlaceKeeper::note() {
    m_settled.stop();
    if (m_window == nullptr || (m_window->windowStates() & Qt::WindowMinimized) != 0) {
        return; // on its way out, or put away: it comes back as it was
    }
    m_place.fill = fill_of(m_window->windowStates());
    if (m_place.fill == WindowPlace::Fill::None) {
        m_place.size = m_window->size();
        m_place.position = positions_known() ? std::optional<QPoint>(m_window->position()) : std::nullopt;
    }
    write(m_file, m_place);
}

std::optional<WindowPlace>
WindowPlaceKeeper::read(const QString& file) {
    const QSettings settings(file, QSettings::IniFormat);
    WindowPlace place;
    place.size = settings.value(kSizeKey).toSize();
    if (place.size.isEmpty() || place.size.width() > kLargest || place.size.height() > kLargest) {
        return std::nullopt;
    }
    const QVariant position = settings.value(kPositionKey);
    if (position.typeId() == QMetaType::QPoint) {
        const QPoint at = position.toPoint();
        if (qAbs(static_cast<qint64>(at.x())) <= kLargest && qAbs(static_cast<qint64>(at.y())) <= kLargest) {
            place.position = at;
        }
    }
    const QString fill = settings.value(kFillKey).toString();
    if (fill == QLatin1String("maximized")) {
        place.fill = WindowPlace::Fill::Maximized;
    } else if (fill == QLatin1String("fullscreen")) {
        place.fill = WindowPlace::Fill::FullScreen;
    }
    return place;
}

void
WindowPlaceKeeper::write(const QString& file, const WindowPlace& place) {
    QSettings settings(file, QSettings::IniFormat);
    settings.setValue(kSizeKey, place.size);
    if (place.position) {
        settings.setValue(kPositionKey, *place.position);
    } else {
        settings.remove(kPositionKey);
    }
    switch (place.fill) {
        case WindowPlace::Fill::Maximized: settings.setValue(kFillKey, QStringLiteral("maximized")); break;
        case WindowPlace::Fill::FullScreen: settings.setValue(kFillKey, QStringLiteral("fullscreen")); break;
        case WindowPlace::Fill::None: settings.remove(kFillKey); break;
    }
}

} // namespace dsd_gui
