// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Templates as T

Flickable {
    id: viewport
    property string accessibleName: qsTr("Scrollable content")
    /** Its scroll bar stands in the margin on its right: for a page whose content reaches its edge. */
    property bool barBeside: false
    T.ScrollBar.vertical: Desktop.scrollBar(viewport, barBeside)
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
