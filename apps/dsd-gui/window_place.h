// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Where the desktop window opens and how large: as it was left, on a screen that is still there.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_WINDOW_PLACE_H_
#define DSD_NEO_APPS_DSD_GUI_WINDOW_PLACE_H_

#include <QList>
#include <QMargins>
#include <QObject>
#include <QPoint>
#include <QPointer>
#include <QRect>
#include <QSize>
#include <QString>
#include <QTimer>
#include <cstdint>
#include <optional>
#include <type_traits>

class QWindow;

namespace dsd_gui {

/** A window's place: its size and, where the desktop tells it, its position, both as they are when it fills no screen. */
struct WindowPlace {
    enum class Fill { None, Maximized, FullScreen };

    QSize size;
    std::optional<QPoint> position = std::nullopt;
    Fill fill = Fill::None;
    /** What the desktop puts around that size: its title bar and borders. They count when it has to fit a screen. */
    QMargins frame = kUsualFrame;
    /** Which of the screens it opens on, counted from the main one. Not saved. */
    int screen = 0;

    /** Until a window has shown what its desktop puts there: a title bar, about as high as they come. */
    static constexpr QMargins kUsualFrame{0, 32, 0, 0};
};

/** The first start's size. Wide enough for the side bar's layout (Main.qml, expanded). */
constexpr QSize kFirstWindowSize(1100, 760);

/**
 * @brief The place to open at, from the one @p saved, if any, and the free areas of the @p screens, the main one first.
 *
 * A saved position is kept only where enough of the window's top, by which it is moved, is on a screen at the size it
 * opens with; otherwise the desktop picks one. Of several such screens it is on the one that shows most of it. The size
 * is at least @p smallest and, but for that, no larger with its frame than the screen.
 */
WindowPlace place_to_open(const std::optional<WindowPlace>& saved, const QList<QRect>& screens, QSize smallest);

/**
 * @brief Opens @p window at its saved place and saves the place whenever it has changed, in the settings file @p file.
 *
 * The keys are this computer's own: a backup does not carry them.
 */
class WindowPlaceKeeper : public QObject {
    Q_OBJECT

  public:
    WindowPlaceKeeper(QWindow* window, const QString& file, QObject* parent = nullptr);
    /** Saves what has changed since the last save. */
    ~WindowPlaceKeeper() override;

    /** @brief Give the window its place and show it. */
    void open();

    static std::optional<WindowPlace> read(const QString& file);
    static void write(const QString& file, const WindowPlace& place);

  private:
    void changed();
    void settleLatest();
    void fitToFrame();
    void note();
    void noteScreen();
    void keep(const QRect& normal);

    QPointer<QWindow> m_window;
    QString m_file;
    WindowPlace m_place;
    /* Where the window has just come to be, while it fills no screen. A change of size arrives before the change of
     * state it comes from, so it is no place to keep until it has stood a moment. */
    std::optional<QRect> m_latest;
    uint64_t m_latestSince = 0;
    QTimer m_settled;
    bool m_fitted = false; // to the frame the desktop really gives it
};

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_WINDOW_PLACE_H_ */
