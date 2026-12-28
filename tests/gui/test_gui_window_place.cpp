// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Where the desktop window opens (apps/dsd-gui/window_place.h).
 */

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QGuiApplication>
#include <QList>
#include <QMargins>
#include <QPoint>
#include <QRect>
#include <QSettings>
#include <QSize>
#include <QString>
#include <QTemporaryDir>
#include <QVariant>
#include <QWindow>
#include <Qt>
#include <QtLogging>
#include <functional>
#include <initializer_list>
#include <optional>
#include <qflags.h>

#include "window_place.h"

using dsd_gui::place_to_open;
using dsd_gui::WindowPlace;
using dsd_gui::WindowPlaceKeeper;
using Fill = WindowPlace::Fill;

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
wait_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 20000) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 10);
    }
    return true;
}

void
run_for(int ms) {
    QElapsedTimer timer;
    timer.start();
    (void)wait_until([&timer, ms] { return timer.elapsed() >= ms; });
}

void
test_the_choice() {
    const QSize smallest(420, 560);
    const QRect main(0, 30, 1920, 1050);
    const QRect right(1920, 0, 1280, 1024);
    const QSize usual(900, 700);

    struct Row {
        const char* what;
        std::optional<WindowPlace> saved;
        QList<QRect> screens;
        QSize size;
        std::optional<QPoint> position;
        Fill fill;
    };

    const QList<Row> rows = {
        {"first start", std::nullopt, {main}, dsd_gui::kFirstWindowSize, std::nullopt, Fill::None},
        {"first start on a small screen",
         std::nullopt,
         {QRect(0, 0, 1024, 600)},
         QSize(1024, 568),
         std::nullopt,
         Fill::None},
        {"a screen below the smallest size", std::nullopt, {QRect(0, 0, 400, 300)}, smallest, std::nullopt, Fill::None},
        {"no screen known", std::nullopt, {}, dsd_gui::kFirstWindowSize, std::nullopt, Fill::None},
        {"as it was", WindowPlace{usual, QPoint(100, 100), Fill::None}, {main}, usual, QPoint(100, 100), Fill::None},
        {"on the second screen",
         WindowPlace{usual, QPoint(2000, 50), Fill::None},
         {main, right},
         usual,
         QPoint(2000, 50),
         Fill::None},
        {"the second screen is gone",
         WindowPlace{usual, QPoint(2000, 50), Fill::None},
         {main},
         usual,
         std::nullopt,
         Fill::None},
        {"left of the main screen, which is there",
         WindowPlace{usual, QPoint(-1200, 40), Fill::None},
         {main, QRect(-1280, 0, 1280, 1024)},
         usual,
         QPoint(-1200, 40),
         Fill::None},
        {"mostly off the side, enough to get hold of",
         WindowPlace{usual, QPoint(1800, 100), Fill::None},
         {main},
         usual,
         QPoint(1800, 100),
         Fill::None},
        {"off the side but for a strip",
         WindowPlace{usual, QPoint(1801, 100), Fill::None},
         {main},
         usual,
         std::nullopt,
         Fill::None},
        {"its top above the screen",
         WindowPlace{usual, QPoint(100, 29), Fill::None},
         {main},
         usual,
         std::nullopt,
         Fill::None},
        {"its top below the screen",
         WindowPlace{usual, QPoint(100, 1089), Fill::None},
         {main},
         usual,
         std::nullopt,
         Fill::None},
        {"larger than the screen it is on",
         WindowPlace{QSize(1900, 1040), QPoint(1930, 40), Fill::None},
         {main, right},
         QSize(1280, 992),
         QPoint(1930, 40),
         Fill::None},
        {"its title bar above the screen, its content not",
         WindowPlace{usual, QPoint(100, 30), Fill::None},
         {main},
         usual,
         std::nullopt,
         Fill::None},
        {"the same without a title bar",
         WindowPlace{usual, QPoint(100, 30), Fill::None, QMargins()},
         {main},
         usual,
         QPoint(100, 30),
         Fill::None},
        {"on the main screen by a part too narrow once it is cut to it",
         WindowPlace{QSize(2000, 700), QPoint(-1500, 100), Fill::None},
         {QRect(0, 0, 1280, 1024)},
         QSize(1280, 700),
         std::nullopt,
         Fill::None},
        {"mostly on the larger second screen",
         WindowPlace{QSize(1800, 1000), QPoint(1160, 50), Fill::None},
         {QRect(0, 0, 1280, 720), QRect(1280, 0, 2560, 1440)},
         QSize(1800, 1000),
         QPoint(1160, 50),
         Fill::None},
        {"maximized, over its own size",
         WindowPlace{usual, QPoint(100, 100), Fill::Maximized},
         {main},
         usual,
         QPoint(100, 100),
         Fill::Maximized},
        {"too small a size saved",
         WindowPlace{QSize(10, 10), std::nullopt, Fill::None},
         {main},
         smallest,
         std::nullopt,
         Fill::None},
    };
    for (const Row& row : rows) {
        const WindowPlace place = place_to_open(row.saved, row.screens, smallest);
        check(row.what, place.size == row.size && place.position == row.position && place.fill == row.fill);
    }
}

void
test_the_file(const QString& file) {
    check("file: none yet", !WindowPlaceKeeper::read(file));
    {
        QSettings other(file, QSettings::IniFormat);
        other.setValue(QStringLiteral("appearance"), 2);
    }
    WindowPlaceKeeper::write(file, {QSize(900, 700), QPoint(-5, 40), Fill::Maximized, QMargins(1, 27, 2, 3)});
    std::optional<WindowPlace> place = WindowPlaceKeeper::read(file);
    check("file: read as written", place && place->size == QSize(900, 700) && place->position == QPoint(-5, 40)
                                       && place->fill == Fill::Maximized && place->frame == QMargins(1, 27, 2, 3));
    WindowPlaceKeeper::write(file, {QSize(901, 701), std::nullopt, Fill::None});
    place = WindowPlaceKeeper::read(file);
    check("file: a position no longer known goes, and so does the fill",
          place && place->size == QSize(901, 701) && !place->position && place->fill == Fill::None);
    {
        QSettings settings(file, QSettings::IniFormat);
        check("file: the rest of it stays", settings.value(QStringLiteral("appearance")).toInt() == 2);
        settings.setValue(QStringLiteral("desktopWindow/frame"), QPoint(0, 5000));
        settings.sync();
        place = WindowPlaceKeeper::read(file);
        check("file: a damaged frame is the usual one", place && place->frame == WindowPlace::kUsualFrame);
        settings.setValue(QStringLiteral("desktopWindow/size"), QStringLiteral("wide"));
    }
    check("file: a damaged size is none", !WindowPlaceKeeper::read(file));
    WindowPlaceKeeper::write(file, {QSize(2000000, 700), std::nullopt, Fill::None});
    check("file: nor is one no screen has", !WindowPlaceKeeper::read(file));
}

void
test_a_window(const QString& file) {
    {
        QWindow window;
        window.setMinimumSize(QSize(420, 560));
        WindowPlaceKeeper keeper(&window, file);
        keeper.open();
        check("window: shown", window.isVisible());
        window.resize(640, 600);
        check("window: a change is saved by itself", wait_until([&file] {
                  const std::optional<WindowPlace> place = WindowPlaceKeeper::read(file);
                  return place && place->size == QSize(640, 600);
              }));
        window.setWindowStates(Qt::WindowMaximized);
        check("window: maximized is saved", wait_until([&file] {
                  const std::optional<WindowPlace> place = WindowPlaceKeeper::read(file);
                  return place && place->fill == Fill::Maximized;
              }));
        const std::optional<WindowPlace> place = WindowPlaceKeeper::read(file);
        check("window: over the size it goes back to", place && place->size == QSize(640, 600));
    }
    {
        QWindow window;
        window.setMinimumSize(QSize(420, 560));
        WindowPlaceKeeper keeper(&window, file);
        keeper.open();
        check("window: opens maximized again", (window.windowStates() & Qt::WindowMaximized) != 0);
        window.showNormal();
        check("window: and goes back to the size under it", window.size() == QSize(640, 600));
        window.resize(650, 610);
    }
    std::optional<WindowPlace> place = WindowPlaceKeeper::read(file);
    check("window: a change right before the end is saved",
          place && place->size == QSize(650, 610) && place->fill == Fill::None);
    for (const Qt::WindowState next : {Qt::WindowMaximized, Qt::WindowMinimized}) {
        const QSize size = next == Qt::WindowMaximized ? QSize(660, 620) : QSize(670, 630);
        {
            QWindow window;
            window.setMinimumSize(QSize(420, 560));
            WindowPlaceKeeper keeper(&window, file);
            keeper.open();
            window.showNormal();
            window.resize(size);
            run_for(100); // sooner than the change is saved, later than one act's own changes
            window.setWindowStates(next);
        }
        place = WindowPlaceKeeper::read(file);
        check("window: a size it had for a moment is what it goes back to",
              place && place->size == size
                  && place->fill == (next == Qt::WindowMaximized ? Fill::Maximized : Fill::None));
    }
}

} // namespace

int
main(int argc, char** argv) {
    const QGuiApplication app(argc, argv);
    const QTemporaryDir dir;
    if (!dir.isValid()) {
        return 1;
    }
    test_the_choice();
    test_the_file(dir.filePath(QStringLiteral("file.ini")));
    test_a_window(dir.filePath(QStringLiteral("window.ini")));
    if (g_failures == 0) {
        qInfo("GUI_WINDOW_PLACE: all passed");
    }
    return g_failures == 0 ? 0 : 1;
}
