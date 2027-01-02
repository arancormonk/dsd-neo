// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick

Flickable {
    id: viewport
    property string accessibleName: qsTr("Scrollable content")
    /** Its scroll bar stands in the margin on its right: for a page whose content reaches its edge. */
    property bool barBeside: false
    /** How far it reaches beyond its content on each side, so that its clip cuts no focus ring (FocusFrame). */
    property int ringRoom: 0
    Component.onCompleted: Desktop.scrollBar(viewport, barBeside, ringRoom)
    Accessible.role: Accessible.Pane
    Accessible.name: !navigationAllowed || !visible ? "" : accessibleName
    Accessible.focusable: false
    readonly property bool navigationAllowed: Navigation.allows(viewport)
    Accessible.ignored: !navigationAllowed || !visible
    function scrollPage(direction) {
        if (!enabled || !visible || !Navigation.allows(viewport))
            return;
        contentY = Math.max(0, Math.min(contentHeight - height, contentY + direction * Math.max(48, height * 0.8)));
    }
    Accessible.onScrollDownAction: scrollPage(1)
    Accessible.onScrollUpAction: scrollPage(-1)
    Accessible.onNextPageAction: scrollPage(1)
    Accessible.onPreviousPageAction: scrollPage(-1)
}
