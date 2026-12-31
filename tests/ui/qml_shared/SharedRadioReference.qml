// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
import QtQuick
import "../qml"

// FakeRadioReference over files that the terminal program has too: what is asked for is answered when the case says so.
FakeRadioReference {
    id: fake

    // The request that is under way, and those that were given up.
    property int request: 0
    property var cancelled: []

    signal importAnswered(int id, var result)
    signal refreshFinished(int row, var result)

    function loadSystem(sid) {
        loadedSid = sid;
        systemDetails = {sid: sid, name: "County radio", typeDescr: "Project 25", protocolToken: "p25"};
        sites = [{siteNumber: 1, siteId: 79, descr: "North", freqCount: 1, controlFreqMhz: "852.5", freqMhz: "852.5",
                  simulcast: false, colorCode: ""}];
    }
    function performImport(plan, name, row) {
        imports++;
        return {ok: false, pending: true, id: ++request};
    }
    function cancelSharedImport(id) {
        cancelled = cancelled.concat([id]);
    }
    function refreshRow(row) {
        return true;
    }
}
