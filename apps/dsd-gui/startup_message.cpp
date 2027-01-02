// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "startup_message.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QEventLoop>
#include <QGuiApplication>
#include <QList>
#include <QMap>
#include <QObject>
#include <QQmlApplicationEngine>
#include <QQuickWindow>
#include <QTimer>
#include <QVariant>
#include <QVariantMap>
#include <QWindow>
#include <Qt>
#include <qflags.h>
#include <utility>

namespace dsd_gui {

namespace {

constexpr int kDrawnMs = 500;

/* Self-contained: the app's own screens need the stores this start could not have, and the Qt Quick Controls module, whose
   absence can be what there is to say. The colours are Theme.qml's. */
const char k_window[] = R"(
import QtQuick

Window {
    id: root
    required property string message
    property string reason: ""
    property int appearance: 0
    property bool still: false // nothing can be pressed
    property bool asks: false // Try again beside Close
    property bool triesAgain: false
    readonly property string speech: reason === "" ? message : message + " " + reason
    property bool announced: false
    // It comes by itself, so it is read out once it is on the screen, whatever has the focus.
    function announce() {
        if (announced)
            return;
        announced = true;
        said.Accessible.announce(speech, Accessible.Assertive);
    }
    onFrameSwapped: announce()

    readonly property bool dark: appearance === 2 || (appearance !== 1 && Application.styleHints.colorScheme !== 1)
    readonly property color textPrimary: dark ? "#E6EAF2" : "#10141C"
    readonly property color textSecondary: dark ? "#9AA5BD" : "#5B6478"
    readonly property color accent: dark ? "#22DCF5" : "#006B91"
    readonly property color controlBorder: dark ? "#69738A" : "#757E93"
    // As the app's own screens follow a larger text of the desktop.
    readonly property real textScale: Math.min(1.6, Math.max(1, Application.font.pixelSize / 16))

    visible: true
    width: 420
    height: column.implicitHeight + 40
    minimumWidth: 280
    title: "DSD-neo"
    color: dark ? "#0E1116" : "#F2F4F8"

    component Key: Rectangle {
        id: key
        required property string text
        property bool first: false
        signal pressed
        width: label.implicitWidth + 32
        height: Math.max(40, label.implicitHeight + 16)
        radius: 8
        color: area.pressed || area.containsMouse ? Qt.alpha(root.accent, area.pressed ? 0.16 : 0.08) : root.dark ? "#12161E" : "#FFFFFF"
        border.width: activeFocus ? 2 : 1
        border.color: activeFocus || first ? root.accent : root.controlBorder
        activeFocusOnTab: true
        Keys.onSpacePressed: event => event.isAutoRepeat || key.pressed()
        Keys.onReturnPressed: event => event.isAutoRepeat || key.pressed()
        Keys.onEnterPressed: event => event.isAutoRepeat || key.pressed()
        Accessible.role: Accessible.Button
        Accessible.name: text
        Accessible.focusable: true
        Accessible.onPressAction: key.pressed()
        Text {
            id: label
            anchors.centerIn: parent
            text: key.text
            color: root.textPrimary
            font.pixelSize: 15 * root.textScale
            Accessible.ignored: true
        }
        MouseArea {
            id: area
            anchors.fill: parent
            hoverEnabled: true
            onClicked: key.pressed()
        }
    }

    Column {
        id: column
        // A desktop can give the window another size than it asks for.
        width: Math.min(parent.width - 40, 560)
        x: (parent.width - width) / 2
        y: Math.max(20, (parent.height - height) / 2)
        spacing: 16
        Keys.onEscapePressed: root.still || root.close()
        Column {
            width: parent.width
            spacing: 6
            Text {
                id: said
                width: parent.width
                text: root.message
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: root.textPrimary
                font.pixelSize: 15 * root.textScale
                Accessible.role: Accessible.AlertMessage
                Accessible.name: root.speech
            }
            Text {
                width: parent.width
                visible: text !== ""
                text: root.reason
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: root.textSecondary
                font.pixelSize: 14 * root.textScale
                Accessible.ignored: true
            }
        }
        Flow {
            width: parent.width
            visible: !root.still
            enabled: visible
            layoutDirection: Qt.RightToLeft
            spacing: 12
            // Tab goes between the two, also where the desktop keeps it to text and lists.
            Key {
                id: again
                visible: root.asks
                KeyNavigation.tab: close
                KeyNavigation.backtab: close
                text: qsTr("Try again")
                first: true
                focus: root.asks
                onPressed: {
                    root.triesAgain = true;
                    root.close();
                }
            }
            Key {
                id: close
                KeyNavigation.tab: root.asks ? again : null
                KeyNavigation.backtab: root.asks ? again : null
                text: qsTr("Close")
                focus: !root.asks && !root.still
                onPressed: root.close()
            }
        }
    }
}
)";

QQuickWindow*
make_window(QQmlApplicationEngine& engine, const QVariantMap& properties) {
    engine.setInitialProperties(properties);
    engine.loadData(QByteArray(k_window));
    return qobject_cast<QQuickWindow*>(engine.rootObjects().value(0));
}

/* While it lives the program does not end for want of a window: the next one is still to come. */
class NoEnd {
  public:
    NoEnd() : m_ended(QGuiApplication::quitOnLastWindowClosed()) { QGuiApplication::setQuitOnLastWindowClosed(false); }

    ~NoEnd() { QGuiApplication::setQuitOnLastWindowClosed(m_ended); }

    NoEnd(const NoEnd&) = delete;
    NoEnd& operator=(const NoEnd&) = delete;

  private:
    const bool m_ended;
};

} // namespace

void
show_startup_message(const QString& text) {
    QQmlApplicationEngine engine;
    if (make_window(engine, {{QStringLiteral("message"), text}}) != nullptr) {
        (void)QGuiApplication::exec(); // until its one window is closed
    }
}

bool
ask_to_try_again(const QString& text, const QString& reason, int appearance) {
    const NoEnd stay;
    QQmlApplicationEngine engine;
    const QQuickWindow* window = make_window(engine, {{QStringLiteral("message"), text},
                                                      {QStringLiteral("reason"), reason},
                                                      {QStringLiteral("appearance"), appearance},
                                                      {QStringLiteral("asks"), true}});
    if (window == nullptr) {
        return false;
    }
    QEventLoop loop;
    QObject::connect(window, &QWindow::visibleChanged, &loop, [&loop](bool visible) {
        if (!visible) {
            loop.quit();
        }
    });
    (void)loop.exec();
    return window->property("triesAgain").toBool();
}

StillWindow::StillWindow(const QString& text, int appearance) : m_engine(std::make_unique<QQmlApplicationEngine>()) {
    QQuickWindow* window = make_window(
        *m_engine, {{QStringLiteral("message"), text},
                    {QStringLiteral("appearance"), appearance},
                    {QStringLiteral("still"), true},
                    // No button of the desktop's that would do nothing.
                    {QStringLiteral("flags"), QVariant::fromValue(Qt::WindowFlags(Qt::Window | Qt::CustomizeWindowHint
                                                                                  | Qt::WindowTitleHint))}});
    if (window == nullptr) {
        return;
    }
    QEventLoop loop;
    // From the thread that draws; what is drawn of a window that is not on the screen counts for nothing.
    QObject::connect(
        window, &QQuickWindow::frameSwapped, &loop,
        [this, window, &loop] {
            if (window->isExposed()) {
                m_drawn = true;
                loop.quit();
            }
        },
        Qt::QueuedConnection);
    QTimer::singleShot(kDrawnMs, &loop, &QEventLoop::quit);
    (void)loop.exec(QEventLoop::ExcludeUserInputEvents);
    // This thread is busy from here on: what is read out has to be on its way.
    (void)QMetaObject::invokeMethod(window, "announce");
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

StillWindow::~StillWindow() {
    const NoEnd stay;
    m_engine.reset();
}

} // namespace dsd_gui
