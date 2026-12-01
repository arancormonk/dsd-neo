// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick

// Callers disable the surface underneath while this menu is visible. Rows keep
// passive tap grabs so a drag that starts on an action can scroll the sheet.
ModalSheet {
    id: menu

    property string title: ""
    // Each action has text and optional destructive, enabled, description,
    // accessibleName (what a screen reader says for text) and objectName
    // fields. Callers may carry a key for routing conditional rows. enabled
    // and description may also be functions: the row reads them in its
    // bindings, so what they read keeps the row current while the menu is
    // open (a state that ends meanwhile enables it in place).
    property var actions: []
    // Optional function (key) -> label for a row whose label follows a state
    // the action list must not read (issue #949: the session menu's "Turn on
    // compact view" / "Turn off compact view"); "" keeps the action's own
    // text. The row calls it in its own binding, so the row follows the state
    // in place, while the list stays plain data the Repeater finds equal when
    // its binding re-runs. A function inside the list is never equal to the
    // last run's (not even the same one), so each re-run rebuilt every row.
    property var label: null
    signal triggered(int index)
    signal cancelled
    accessibleName: title
    dismissHandler: cancel

    function actionField(index, field) {
        var value = index >= 0 && index < actions.length ? actions[index][field] : undefined;
        return typeof value === "function" ? value() : value;
    }
    function actionEnabled(index) {
        return index >= 0 && index < actions.length && actionField(index, "enabled") !== false;
    }
    function actionDescription(index) {
        return actionField(index, "description") || "";
    }
    function actionText(index) {
        if (index < 0 || index >= actions.length)
            return "";
        var shown = typeof label === "function" ? label(actions[index].key) : "";
        return shown || actions[index].text || "";
    }
    function activate(index) {
        if (!visible || !actionEnabled(index))
            return;
        visible = false;
        triggered(index);
    }
    function cancel() {
        if (!visible)
            return;
        visible = false;
        cancelled();
    }

    Text {
        width: parent.width
        text: menu.title
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        color: Theme.textPrimary
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(17)
        font.weight: Font.Bold
    }
    Repeater {
        model: menu.actions
        Column {
            id: row
            required property int index
            required property var modelData
            width: parent.width
            spacing: 4

            OutlineButton {
                objectName: row.modelData.objectName || "actionMenuAction" + row.index
                width: parent.width
                text: menu.actionText(row.index)
                textColor: row.modelData.destructive ? Theme.magenta : Theme.buttonSecondaryText
                enabled: menu.actionEnabled(row.index)
                readonly property string descriptionText: menu.actionDescription(row.index)
                // The description only while shown: a description that changes
                // with the menu closed (a function one) renames nothing under it.
                accessibleName: (row.modelData.accessibleName || text)
                    + (descriptionText && visible ? ". " + descriptionText : "")
                // Issue #949: a tap acts only on the label its press began on,
                // so a label that follows a state is never turned into the
                // opposite command between press and release.
                pressKey: function () {
                    return text;
                }
                onClicked: menu.activate(row.index)
            }
            // Read in the action's own name above (issue #782).
            Text {
                objectName: "actionMenuDescription" + row.index
                width: parent.width
                Accessible.ignored: true
                visible: text.length > 0
                text: menu.actionDescription(row.index)
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: Theme.textSecondary
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(13)
            }
        }
    }
    OutlineButton {
        objectName: "actionMenuCancel"
        width: parent.width
        text: qsTr("Cancel")
        onClicked: menu.cancel()
    }
}
