// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The small windows before the program's own one (apps/dsd-gui/startup_message.h). With a folder as the argument it
 * puts pictures of them there.
 */

#include <QAccessible>
#include <QColor>
#include <QGuiApplication>
#include <QImage>
#include <QLatin1String>
#include <QList>
#include <QObject>
#include <QPointF>
#include <QQuickItem>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QWindow>
#include <Qt>
#include <QtLogging>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_start.h>
#include <functional>
#include <initializer_list>
#include <qtestkeyboard.h>
#include <qtestmouse.h>
#include <qtestsupport_core.h>
#include <qwindowdefs.h>
#include <string>

#include "session_input_qt.h"
#include "startup_message.h"

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

constexpr char kUnavailable[] = "Saved lists are unavailable.";
constexpr char kBusy[] = "Another DSD-neo is busy with the lists. Nothing in them was changed.";

/* What a screen reader was given to say. */
QStringList g_announced;

void
hear(QAccessibleEvent* event) {
    if (event->type() == QAccessible::Announcement) {
        g_announced.append(static_cast<QAccessibleAnnouncementEvent*>(event)->message());
    }
}

QQuickWindow*
window_there() {
    const QWindowList windows = QGuiApplication::topLevelWindows();
    return windows.size() == 1 ? qobject_cast<QQuickWindow*>(windows.first()) : nullptr;
}

/* Ask, and do @p what once the window is there and laid out. */
bool
ask_and(const std::function<void(QQuickWindow& window)>& what, int appearance = 0,
        const QString& reason = QString::fromLatin1(kBusy)) {
    int met = 0;
    QTimer look;
    look.setInterval(150);
    QObject::connect(&look, &QTimer::timeout, [&what, &met] {
        QQuickWindow* window = window_there();
        if (window == nullptr || !window->isExposed()) {
            return;
        }
        if (met++ == 0) {
            what(*window);
        } else {
            check("ask: it went", false);
            window->close();
        }
    });
    look.start();
    const bool again = dsd_gui::ask_to_try_again(QString::fromLatin1(kUnavailable), reason, appearance);
    check("ask: one window was there", met == 1 && window_there() == nullptr);
    return again;
}

void
press(QQuickWindow& window, Qt::Key key) {
    QTest::keyClick(&window, key);
}

/* The button that says @p text, in @p parent; null for none. */
const QQuickItem*
button_of(const QQuickItem* parent, const QString& text) {
    for (const QQuickItem* item : parent->childItems()) {
        const QQuickItem* found =
            item->isVisible() && item->property("text").toString() == text ? item : button_of(item, text);
        if (found != nullptr && found->isVisible()) {
            return found;
        }
    }
    return nullptr;
}

void
click(QQuickWindow& window, const QString& text) {
    const QQuickItem* button = button_of(window.contentItem(), text);
    check("click: the button is there", button != nullptr);
    if (button != nullptr) {
        QTest::mouseClick(&window, Qt::LeftButton, Qt::NoModifier,
                          button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint());
    }
}

void
test_the_question() {
    g_announced.clear();
    check("ask: Return tries again", ask_and([](QQuickWindow& window) { press(window, Qt::Key_Return); }));
    check("ask: read out once", g_announced
                                    == QStringList{QStringLiteral("%1 %2").arg(QString::fromLatin1(kUnavailable),
                                                                               QString::fromLatin1(kBusy))});
    check("ask: Space tries again", ask_and([](QQuickWindow& window) { press(window, Qt::Key_Space); }));
    check("ask: Escape does not", !ask_and([](QQuickWindow& window) { press(window, Qt::Key_Escape); }));
    check("ask: closed, it does not", !ask_and([](QQuickWindow& window) { window.close(); }));
    check("ask: Tab leads to Close", !ask_and([](QQuickWindow& window) {
              press(window, Qt::Key_Tab);
              press(window, Qt::Key_Return);
          }));
    check("ask: and back again", ask_and([](QQuickWindow& window) {
              press(window, Qt::Key_Tab);
              press(window, Qt::Key_Tab);
              press(window, Qt::Key_Return);
          }));
    check("ask: Backtab leads to Close", !ask_and([](QQuickWindow& window) {
              press(window, Qt::Key_Backtab);
              press(window, Qt::Key_Return);
          }));
    check("ask: a click on Try again",
          ask_and([](QQuickWindow& window) { click(window, QStringLiteral("Try again")); }));
    check("ask: a click on Close", !ask_and([](QQuickWindow& window) { click(window, QStringLiteral("Close")); }));
}

/* It is there while this thread works, and nothing in it does anything. */
void
test_the_still_one() {
    for (int appearance : {1, 2}) {
        const dsd_gui::StillWindow still(QStringLiteral("Getting your lists ready\u2026"), appearance);
        QQuickWindow* window = window_there();
        check("still: drawn", window != nullptr && still.drawn() && window->isVisible());
        if (window == nullptr) {
            return;
        }
        check("still: read out before the work begins",
              g_announced == QStringList{QStringLiteral("Getting your lists ready\u2026")});
        g_announced.clear();
        check("still: no button", button_of(window->contentItem(), QStringLiteral("Close")) == nullptr);
        press(*window, Qt::Key_Escape);
        press(*window, Qt::Key_Return);
        check("still: it stays", window->isVisible());
        const QColor ground = window->color();
        check("still: light or dark as the user has it", (ground.lightness() > 127) == (appearance == 1));
    }
    check("still: gone", window_there() == nullptr);
}

/* None of them ends the program that is still to open its own window. */
void
test_the_program_goes_on() {
    bool reached = false;
    QTimer::singleShot(300, qApp, [&reached] {
        reached = true;
        QGuiApplication::exit(7);
    });
    check("goes on", QGuiApplication::exec() == 7 && reached);
    check("goes on: a last window ends it as before", QGuiApplication::quitOnLastWindowClosed());
}

void
take_pictures(const QString& folder) {
    for (const int width : {360, 420}) {
        for (const int appearance : {1, 2}) {
            const QString name = QStringLiteral("%1/%2-%3-%4.png").arg(folder);
            const QString look = appearance == 1 ? QStringLiteral("light") : QStringLiteral("dark");
            const auto take = [&](QQuickWindow& window, const QString& which) {
                window.resize(width, window.height());
                QTest::qWait(200);
                window.resize(width, window.contentItem()->childItems().value(0)->height() + 40);
                QTest::qWait(200);
                check("picture", window.grabWindow().save(name.arg(which).arg(width).arg(look)));
            };
            {
                const dsd_gui::StillWindow still(QStringLiteral("Getting your lists ready\u2026"), appearance);
                take(*window_there(), QStringLiteral("still"));
            }

            const struct {
                const char* name;
                dsd_library::Obstacle why;
            } reasons[] = {{"busy", {DSD_APP_LISTS_OTHERS_RUN, ""}},
                           {"unreadable", {DSD_APP_LISTS_UNREADABLE, "/home/somebody/.config/dsd-neo/library"}},
                           {"no-room", {DSD_APP_LISTS_NO_ROOM, ""}},
                           {"no-right", {DSD_APP_LISTS_NO_RIGHT, "/home/somebody/.config/dsd-neo"}},
                           {"no-reason", {DSD_APP_LISTS_THERE_NOW, ""}}};

            for (const auto& reason : reasons) {
                const QString why = dsd_qt::session_sentence(dsd_library::unavailable_said(reason.why));
                (void)ask_and(
                    [&](QQuickWindow& window) {
                        take(window, QStringLiteral("unavailable-") + QLatin1String(reason.name));
                        window.close();
                    },
                    appearance, (why + QStringLiteral(" Nothing in them was changed.")).trimmed());
            }
        }
    }
}

} // namespace

int
main(int argc, char** argv) {
    const QGuiApplication app(argc, argv);
    if (argc > 1) {
        take_pictures(QGuiApplication::arguments().at(1));
        return g_failures == 0 ? 0 : 1;
    }
    (void)QAccessible::installUpdateHandler(hear);
    test_the_question();
    g_announced.clear();
    test_the_still_one();
    test_the_program_goes_on();
    if (g_failures == 0) {
        qInfo("GUI_STARTUP_WINDOWS: all passed");
    }
    return g_failures == 0 ? 0 : 1;
}
