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
#include <dsd-neo/runtime/decode_clock.h>
#include <qflags.h>

namespace dsd_gui {

namespace {

constexpr int kSettleMs = 400;
/* The changes that come of one act, a maximizing say, are closer together than this; two acts of a user are not. */
constexpr uint64_t kStoodMs = 50;
/* As much of the window's top as it takes to get hold of it. */
constexpr QSize kHandle(120, 24);
/* How far from a screen's corner a window is put that has had no place there. */
constexpr int kFromCorner = 40;
/* No screen is this large: a size or position beyond it is a damaged file's. */
constexpr int kLargest = 32767;

constexpr QLatin1String kSizeKey("desktopWindow/size");
constexpr QLatin1String kPositionKey("desktopWindow/position");
constexpr QLatin1String kFillKey("desktopWindow/fill");
/* The frame's left and top, and its right and bottom. */
constexpr QLatin1String kFrameKey("desktopWindow/frame");
constexpr QLatin1String kFrameEndKey("desktopWindow/frameEnd");
constexpr int kLargestFrame = 200;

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

/* What each of @p screens has free for windows. */
QList<QRect>
free_areas(const QList<QScreen*>& screens) {
    QList<QRect> areas;
    for (const QScreen* screen : screens) {
        areas.append(screen->availableGeometry());
    }
    return areas;
}

/* Whether the window is on the screen at a size of its own. */
bool
fills_none(Qt::WindowStates states) {
    return (states & (Qt::WindowMinimized | Qt::WindowMaximized | Qt::WindowFullScreen)) == 0;
}

/* The size @p place opens with on the screen area @p area: no larger with its frame, and at least @p smallest. */
QSize
fitted(const WindowPlace& place, const QRect& area, QSize smallest) {
    return place.size.boundedTo(area.marginsRemoved(place.frame).size()).expandedTo(smallest);
}

} // namespace

WindowPlace
place_to_open(const std::optional<WindowPlace>& saved, const QList<QRect>& screens, QSize smallest) {
    WindowPlace place = saved.value_or(WindowPlace{kFirstWindowSize});
    if (place.position) {
        const QRect whole = QRect(*place.position, place.size).marginsAdded(place.frame);
        int best = -1;
        qint64 most = 0;
        for (int i = 0; i < screens.size(); i++) {
            const QRect& area = screens.at(i);
            const QRect opened = QRect(*place.position, fitted(place, area, smallest)).marginsAdded(place.frame);
            const QRect handle = area.intersected(QRect(opened.topLeft(), QSize(opened.width(), kHandle.height())));
            const QRect shown = area.intersected(whole);
            const qint64 much = static_cast<qint64>(shown.width()) * shown.height();
            if (handle.width() >= kHandle.width() && handle.height() >= kHandle.height() && much > most) {
                best = i;
                most = much;
            }
        }
        if (best >= 0) {
            const QSize size = fitted(place, screens.at(best), smallest);
            if (size != place.size) { // cut to that screen, it lies on it, and on no other by more
                const QRect room = screens.at(best).marginsRemoved(place.frame);
                place.position =
                    QPoint(qMax(room.left(), qMin(place.position->x(), room.left() + room.width() - size.width())),
                           qMax(room.top(), qMin(place.position->y(), room.top() + room.height() - size.height())));
            }
            place.size = size;
            place.screen = best;
            return place;
        }
        place.position.reset();
    }
    const QRect main = screens.value(0);
    place.size = main.isValid() ? fitted(place, main, smallest) : place.size.expandedTo(smallest);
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
    const QList<QScreen*> known = QGuiApplication::screens(); // the main one is first
    std::optional<WindowPlace> saved = read(m_file);
    if (saved && !positions_known()) {
        saved->position.reset(); // of another session, which could tell it
    }
    m_place = place_to_open(saved, free_areas(known), m_window->minimumSize());
    // Before there is a platform window: it is made there, so one that opens filling the screen fills that one and goes
    // back to this place.
    m_window->resize(m_place.size);
    if (m_place.position) {
        m_window->setScreen(known.value(m_place.screen));
        m_window->setPosition(*m_place.position);
    }
    m_window->create();
    connect(m_window, &QWindow::widthChanged, this, &WindowPlaceKeeper::changed);
    connect(m_window, &QWindow::heightChanged, this, &WindowPlaceKeeper::changed);
    connect(m_window, &QWindow::xChanged, this, &WindowPlaceKeeper::changed);
    connect(m_window, &QWindow::yChanged, this, &WindowPlaceKeeper::changed);
    connect(m_window, &QWindow::windowStateChanged, this, &WindowPlaceKeeper::changed);
    connect(m_window, &QWindow::screenChanged, this, &WindowPlaceKeeper::changed);
    switch (m_place.fill) {
        case WindowPlace::Fill::Maximized: m_window->showMaximized(); break;
        case WindowPlace::Fill::FullScreen: m_window->showFullScreen(); break;
        case WindowPlace::Fill::None: m_window->showNormal(); break;
    }
    m_settled.start();
}

void
WindowPlaceKeeper::changed() {
    if (m_window == nullptr) {
        return;
    }
    settleLatest();
    if (fills_none(m_window->windowStates())) {
        m_latest = m_window->geometry();
        m_latestSince = dsd_realtime_mono_ms();
    } else if ((m_window->windowStates() & Qt::WindowMinimized) == 0) {
        m_place.fill = fill_of(m_window->windowStates()); // at once: put away the next moment, it still comes back so
    }
    m_settled.start();
}

void
WindowPlaceKeeper::settleLatest() {
    if (m_latest && dsd_realtime_mono_ms() - m_latestSince >= kStoodMs) {
        keep(*m_latest);
    }
    m_latest.reset();
}

void
WindowPlaceKeeper::keep(const QRect& normal) {
    m_place.fill = WindowPlace::Fill::None;
    m_place.size = normal.size();
    m_place.position = positions_known() ? std::optional<QPoint>(normal.topLeft()) : std::nullopt;
}

/* It opened by a guess at its frame, or by the frame of another day's desktop: once its own is known, it is fitted to
 * the screen, the one time. */
void
WindowPlaceKeeper::fitToFrame() {
    const QScreen* screen = m_window->screen();
    if (m_fitted || screen == nullptr) {
        return;
    }
    m_fitted = true;
    m_place.frame = m_window->frameMargins();
    m_place.size = m_window->size();
    const QSize size = fitted(m_place, screen->availableGeometry(), m_window->minimumSize());
    if (size != m_window->size()) {
        m_window->resize(size);
    }
}

void
WindowPlaceKeeper::note() {
    m_settled.stop();
    if (m_window == nullptr) {
        return; // on its way out
    }
    settleLatest();
    if (fills_none(m_window->windowStates())) {
        fitToFrame();
        keep(m_window->geometry());
        m_place.frame = m_window->frameMargins(); // none on a desktop that puts none there
    }
    if ((m_window->windowStates() & Qt::WindowMinimized) == 0) { // put away, it comes back as it was
        m_place.fill = fill_of(m_window->windowStates());
    }
    noteScreen();
    write(m_file, m_place);
}

/* A window filling a screen can be moved to another without having a place of its own there: it is given one, near that
 * screen's corner and no larger than it, so it opens there again. */
void
WindowPlaceKeeper::noteScreen() {
    const QScreen* screen = m_window->screen();
    if (m_place.fill == WindowPlace::Fill::None || screen == nullptr || !positions_known()) {
        return;
    }
    const QList<QScreen*> known = QGuiApplication::screens();
    const WindowPlace next = place_to_open(m_place, free_areas(known), m_window->minimumSize());
    if (!next.position || known.value(next.screen) != screen) {
        const QRect area = screen->availableGeometry();
        m_place.size = fitted(m_place, area, m_window->minimumSize());
        const QSize spare = area.marginsRemoved(m_place.frame).size() - m_place.size;
        m_place.position = area.topLeft()
                           + QPoint(m_place.frame.left() + qBound(0, spare.width(), kFromCorner),
                                    m_place.frame.top() + qBound(0, spare.height(), kFromCorner));
    }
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
    const QPoint before = settings.value(kFrameKey, QPoint(-1, -1)).toPoint();
    const QPoint after = settings.value(kFrameEndKey, QPoint(-1, -1)).toPoint();
    const auto sound = [](int margin) { return margin >= 0 && margin <= kLargestFrame; };
    if (sound(before.x()) && sound(before.y()) && sound(after.x()) && sound(after.y())) {
        place.frame = QMargins(before.x(), before.y(), after.x(), after.y());
    }
    return place;
}

void
WindowPlaceKeeper::write(const QString& file, const WindowPlace& place) {
    QSettings settings(file, QSettings::IniFormat);
    settings.setValue(kSizeKey, place.size);
    settings.setValue(kFrameKey, QPoint(place.frame.left(), place.frame.top()));
    settings.setValue(kFrameEndKey, QPoint(place.frame.right(), place.frame.bottom()));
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
