// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "startup_message.h"

#include <QByteArray>
#include <QGuiApplication>
#include <QList>
#include <QMap>
#include <QQmlApplicationEngine>
#include <QString>
#include <QVariant>
#include <utility>

namespace dsd_gui {

/* Self-contained: the app's own screens need the stores this start could not have, and the Qt Quick Controls module, whose
   absence can be what there is to say. */
static const char k_window[] = R"(
import QtQuick

Window {
    id: root
    required property string message
    visible: true
    width: 420
    height: column.implicitHeight + 40
    title: "DSD-neo"
    color: "#0d1015"
    Column {
        id: column
        x: 20
        y: 20
        width: parent.width - 40
        spacing: 16
        Text {
            width: parent.width
            text: root.message
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: "#e8eaf0"
            font.pixelSize: 15
            Accessible.role: Accessible.AlertMessage
            Accessible.name: text
        }
        Rectangle {
            anchors.right: parent.right
            width: label.implicitWidth + 32
            height: Math.max(40, label.implicitHeight + 16)
            radius: 6
            color: area.pressed ? "#2a3140" : area.containsMouse ? "#222836" : "#1a1f2a"
            border.width: activeFocus ? 2 : 1
            border.color: activeFocus ? "#4fd1e0" : "#5a6375"
            focus: true
            Keys.onSpacePressed: root.close()
            Keys.onReturnPressed: root.close()
            Keys.onEnterPressed: root.close()
            Keys.onEscapePressed: root.close()
            Accessible.role: Accessible.Button
            Accessible.name: label.text
            Accessible.focusable: true
            Accessible.onPressAction: root.close()
            Text {
                id: label
                anchors.centerIn: parent
                text: qsTr("Close")
                color: "#e8eaf0"
                font.pixelSize: 15
                Accessible.ignored: true
            }
            MouseArea {
                id: area
                anchors.fill: parent
                hoverEnabled: true
                onClicked: root.close()
            }
        }
    }
}
)";

void
show_startup_message(const QString& text) {
    QQmlApplicationEngine engine;
    engine.setInitialProperties({{QStringLiteral("message"), text}});
    engine.loadData(QByteArray(k_window));
    if (!engine.rootObjects().isEmpty()) {
        (void)QGuiApplication::exec(); // until its one window is closed
    }
}

} // namespace dsd_gui
