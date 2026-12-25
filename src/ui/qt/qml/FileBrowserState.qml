// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick

// Issue #830: what a browse is showing and waiting for. FileBrowserScreen owns
// it and alone writes it; its views (FileBrowserLocations, FileBrowserFolder)
// read it.
QtObject {
    property int token: 0
    property double session: 0
    property var opener: null
    property var standIn: null
    property var modalsUnder: []
    // "roots" (the locations) or "folder".
    property string view: "roots"
    property var roots: []
    property double generation: 0
    property string rootsStatus: ""
    property var root: null
    property string path: ""
    property var entries: []
    property double snapshot: 0
    property bool more: false
    property int hiddenByFilter: 0
    // Items left out because their names are not text DSD-neo can read.
    property int hiddenByName: 0
    // The open folder's listing status; "" while it is read.
    property string folderStatus: ""
    property string pageProblem: ""
    property bool showAll: false
    // The one request of each kind this screen waits for; 0 for none.
    property double rootsId: 0
    property double listingId: 0
    property double pageId: 0
    property double handoffId: 0
    property double accessId: 0
    // The file being checked (null for none), and whether its check was
    // already asked again after a stale answer.
    property var opening: null
    property bool handoffRetried: false
    property bool checkingBehind: false
    property bool refreshingAccess: false
    property var seenAccess: ({})
    property bool readingShown: false
    property bool focusFirst: false
    property string notice: ""
    // The removed drive the notice is about, "" for none, and whether a
    // list of the locations has been read without it since.
    property string removedKey: ""
    property bool removedSeenGone: false
    property bool accessAwaitingReturn: false
    property bool accessHelp: false
    property bool accessBlocked: false
    property bool accessDenied: false
    // The app came back to the front while an access request was out.
    property bool accessReturnSeen: false
    // The drive whose Close DSD-neo was pressed, and why it did not close.
    property string closeKey: ""
    property string closeProblem: ""
    property string copied: ""
}
