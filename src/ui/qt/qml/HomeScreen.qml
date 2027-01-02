// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util
import "ReceiverText.js" as ReceiverText

// Home (Listen): saved systems, scan lists and Explore, one group at a time under
// the Listen tabs, with consistent listen and manage actions.
Item {
    id: screen

    readonly property bool supportingPane: width >= 900
    property var failure: ({})
    // Whether the failed or pending start used a brokered receiver (RTL-SDR or
    // Airspy); only then does its details panel belong next to the failure.
    property bool localDeviceRelevant: true
    // The receiver a start is waiting on. Main binds it; the host's record names
    // it only once the request lands.
    property string requestedSource: decoderHost && decoderHost.localDeviceRequestedSource ? decoderHost.localDeviceRequestedSource : ""
    property string completionMessage: ""
    // #786: a GPS roam that left listening stopped ("Roaming did not switch
    // to …"), and the action that starts the site it left ("Listen to …").
    property string roamNotice: ""
    property string roamNoticeAction: ""
    signal roamNoticeListen
    signal retryFailure
    signal editFailure
    signal dismissFailure
    signal failureDetails
    signal replayAgain
    signal addScanList
    signal playScanList(int row)
    // An entry of the user's config file (ConfigEntriesModel).
    signal playConfigEntry(string entryId)
    // Issue #697: start the list at @a row with the lists @a companionUids
    // name, in that order, as one session.
    signal playScanLists(int row, var companionUids)
    signal editScanList(int row)
    signal addSystem
    signal importSystem
    signal chooseSites(int row)
    // Add sites (#962) to the card of a row; Main opens the import, or the
    // account screen when signed out.
    signal addSites(int row)
    // Update from RadioReference needs the account: signed out, Main opens it.
    signal openRadioReferenceAccount

    // Whether a card's menu offers Add sites (#962): RadioReference is built in
    // and the card is a site group whose lead row (the first of its group, not
    // the member the card shows) trunks.
    function addSitesOffered(row) {
        if (!radioReference.available || savedSystems.siteGroupKey(row).length === 0)
            return false;
        var siblings = savedSystems.siblingRows(row);
        return siblings.length > 0 && savedSystems.get(siblings[0]).trunking === true;
    }
    signal playSystem(int row)
    // Issue #940: "Start and record I/Q" on the saved site @a uid a card plays.
    signal recordSystem(string uid)
    // Issue #940: what a card's More offers to start with a recording: a
    // function of the site's uid giving null (not offered: not on a local
    // receiver) or {refusal, description}, read live while the menu is open.
    property var captureAction: null
    signal editSystem(int row)
    // Tap starts exploring with what was used last; long-press changes it. Same
    // split as a system card, where the face plays and the press manages.
    signal explore
    signal signalSearch
    signal exploreSetup
    // Issue #801: a pinned shortcut was tapped; Main resolves @a kind and
    // @a uid at that moment (Main.startPin()).
    signal startPin(string kind, string uid)
    // Issue #800: a recent call's "Show on map", with the sheet to return to.
    signal showOnMap(var record, var sheet)
    // The keyboard stop of the call row logged under @p uid, brought into
    // view: where a sheet opened again by uid (Back from the map) returns the
    // focus. The row it was opened from can be gone by then: a covered list
    // holds no rows (issue #782) and builds new ones. Null when not listed.
    function rowFocusFor(uid) {
        var row = callHistory.rowForUid(uid);
        if (row < 0 || !recentList.model)
            return null;
        recentList.positionViewAtIndex(row, ListView.Contain);
        var item = recentList.itemAtIndex(row) as CallRow;
        return item ? item.node : null;
    }
    // The receiver a tap on the Explore card starts on. Main binds it to the
    // remembered radio resolved against what is plugged in, so the card states
    // what the tap will do.
    property string exploreSource: prefs.exploreSourceType
    // Whether that tap starts Explore rather than asking where to start
    // (issue #924, R4#8: Main binds it to the decision its start makes).
    property bool exploreReady: prefs.exploreSourceType.length > 0
    // Issue #924: whether an app receiver is set, which every radio card
    // starts on: a card's source line names no receiver of its own then.
    property bool appReceiverSet: false

    // Re-derives "Heard n minutes ago" once a minute so rows do not go stale.
    property int heardTick: 0

    Timer {
        interval: 60000
        running: screen.visible
        repeat: true
        onTriggered: screen.heardTick++
    }

    // Keep auto-start blocked throughout menu-to-confirmation transitions.
    readonly property bool managementSheetOpen: manageMenu.visible || scanMenu.visible || addSystemMenu.visible
        || removeSystem.visible || systemRemovalError.visible || removeScanList.visible || scanListRemovalError.visible
        || scanTogether.visible || pinnedSheet.visible || exploreMenu.visible || searchMenu.visible || sortSheet.visible
        || receiverChoices.visible || receiverSheet.visible || leftOutSheet.visible

    // #647 WP6: where the host brokers USB access the title and the receiver
    // pill are pinned above the scrolling body, so the receiver's state and its
    // Connect or Retry never scroll away. The desktop opens its receiver itself
    // and has no pill; its title is fixed above the body only while the Pinned
    // strip or the Listen tabs are (fixedTitle).
    readonly property bool pinnedHeader: !!decoderHost && decoderHost.localDeviceBrokered === true
    // Issue #646: how tall the fixed region is with the Listen tabs in it,
    // down to the tabs' hairline, where the body starts: the title row (and
    // the receiver pill as it wraps), the Pinned strip as held, the gaps and
    // the tabs. It never reads where the tabs are, any `visible` or which tab
    // is chosen, so where they go cannot feed back into it.
    readonly property real fixedExtent: listenHeader.y + listenHeader.naturalHeight
        + (pinnedStrip.shown ? pinnedStrip.pinGap + pinnedStrip.height : 0) + pinnedStrip.pinGap + listenTabs.implicitHeight
    // The tabs stay fixed while that leaves the body at least half of Home
    // (a tie is fixed); on a shorter screen they are the first thing in the
    // body and scroll with it. With no height yet, the last answer stands
    // (fixed to begin with). Only placeTabs() sets it, from the inputs'
    // change signals: as a binding (even a readonly copy of a plain
    // property) it is first evaluated inside fixedTitle's own evaluation
    // while Home is built, which Qt reports as a binding loop.
    property bool tabsFixed: true
    function placeTabs() {
        if (height > 0)
            tabsFixed = fixedExtent <= height / 2;
    }
    onHeightChanged: placeTabs()
    onFixedExtentChanged: placeTabs()
    // Issue #801: the title is fixed above the body wherever the header is
    // pinned, and on the desktop too while the Pinned strip or the Listen tabs
    // are fixed, so the order is title, strip, tabs, body on both hosts. The
    // desktop's header then holds the title alone; with neither, the title
    // leads the body. Keyed on the strip's stored pins, not on `visible`
    // (below).
    readonly property bool fixedTitle: pinnedHeader || pinnedStrip.shown || tabsFixed
    readonly property bool dongleReady: pinnedHeader && deviceStatus.state === "ready"
    readonly property bool showDeviceDetails: pinnedHeader && localDeviceRelevant && !dongleReady && !(failure.message || "").length
    // The content column, which the pinned header lines up with.
    readonly property real columnWidth: supportingPane ? width - 280 - 3 * Theme.screenPadding : Math.min(Theme.formWidth, width - 2 * Theme.screenPadding)
    readonly property real columnX: supportingPane ? Theme.screenPadding : (width - columnWidth) / 2
    readonly property int headerClearance: 6
    // Issue #801: the Pinned strip's height, 0 with nothing pinned.
    readonly property real pinnedStripHeight: pinnedStrip.height

    // Issue #801 [r1-7]: the pins the strip shows, taken from listenPins only
    // while Home is shown. Hidden (another tab, a session, the wizard), it holds
    // the last list, so a rename or removal there raises nothing from the strip
    // and its height, and the body's scroll range, stay as they were; shown
    // again, it takes the list as it is then. The line they are laid out on is
    // held with them, its width and the pins' font, so a rotation or a text
    // size changed behind a hidden Home adds or removes no pin there either.
    property var heldPins: []
    property real heldStripWidth: 0
    property font heldPinFont: Theme.pinLabelFont
    function takePins() {
        if (!visible)
            return;
        heldPins = listenPins.entries;
        heldStripWidth = columnWidth;
        heldPinFont = Theme.pinLabelFont;
    }
    readonly property font pinLabelFont: Theme.pinLabelFont
    // The config file is changed elsewhere: it is read when Listen shows and when the window comes forward.
    readonly property bool looksAtConfig: visible && Application.state === Qt.ApplicationActive
    onLooksAtConfigChanged: {
        if (looksAtConfig)
            configEntries.refresh();
    }
    onVisibleChanged: {
        takePins();
        if (!visible) {
            leaveSystems();
            closeOverlays();
        }
        if (visible && restorePending)
            restoreTimer.restart();
        refreshSystemsTreeLater();
    }
    // Hidden (a start a USB grant completes, another tab, the wizard), every
    // overlay Home owns closes and drops its target: none comes back later
    // over rows that changed meanwhile, where its action could reach another
    // site than the one it names. The site chooser Home opens closes with
    // Home too (Main).
    function closeOverlays() {
        for (var overlay of [addSystemMenu, manageMenu, scanMenu, exploreMenu, searchMenu, receiverChoices, receiverSheet,
                             sortSheet, pinnedSheet, scanTogether, removeScanList, scanListRemovalError, removeSystem,
                             systemRemovalError, recentDetail, leftOutSheet])
            overlay.visible = false;
        manageMenu.systemUid = "";
        manageMenu.playUid = "";
        scanMenu.listUid = "";
        removeScanList.listUid = "";
        removeSystem.systemUid = "";
    }
    onColumnWidthChanged: takePins()
    onPinLabelFontChanged: takePins()
    Component.onCompleted: {
        section = knownSection(prefsStore ? prefsStore.listenSection : "");
        takePins();
        placeTabs();
    }

    // Issue #646 D5: the Listen tab shown. It is read once from the tab this
    // device remembers (AppPrefs listen/section), anything unknown reading as
    // Systems, and is Home's own from then on: a choice writes the preference
    // but never waits on it, so a store that keeps nothing (a test's plain map)
    // still switches the tab. prefsStore is the app's AppPrefs; a test may
    // hand in its own.
    property var prefsStore: typeof prefs !== "undefined" ? prefs : null
    // Issue #901 (D6): Compact view, read from the same store; Recent
    // activity's rows follow it.
    readonly property bool compactView: prefsStore && prefsStore.compactView !== undefined ? prefsStore.compactView === true : (typeof prefs !== "undefined" && !!prefs && prefs.compactView === true)
    property string section: "systems"
    readonly property var sectionTabs: [
        {id: "systems", label: qsTr("Systems")},
        {id: "scanLists", label: qsTr("Scan lists")},
        {id: "explore", label: qsTr("Explore")}
    ]
    function knownSection(id) {
        return id === "scanLists" || id === "explore" ? id : "systems";
    }
    function sectionItem(id) {
        return id === "scanLists" ? listenScanListsSection : id === "explore" ? listenExploreSection : listenSystemsSection;
    }
    function holdsFocus(item) {
        var window = screen.Window.window;
        for (var at = window ? window.activeFocusItem : null; at; at = at.parent) {
            if (at === item)
                return true;
        }
        return false;
    }
    // Shows the section @a id names (`systems`, `scanLists` or `explore`);
    // any other id does nothing. Keyboard focus inside the section being
    // hidden moves first to the current tab, else to the body, so nothing
    // hidden keeps it; the tabs then hand it to the new current tab.
    // The body returns to where this tab was left (see restoreTimer).
    function showSection(id) {
        if (id !== knownSection(id) || id === section)
            return;
        // A fling stops with the tab it was on. The place left is kept unless
        // a restore is still owed: until then the body shows a range clamped
        // to the section before, which is no place the user left.
        scrollBody.cancelFlick();
        // Nor while a density reset is owed (r2 E3): the body still shows
        // the place the reset forgot, which would be saved back.
        if (!restorePending && !listenResetPending)
            sectionScroll[section] = clampedScroll(scrollBody.contentY);
        restorePending = true;
        ++restoreGeneration;
        placeChase.active = false;
        revealFocusTimer.stop();
        focusRevealHeld = false;
        if ((holdsFocus(sectionItem(section)) || holdsFocus(configSection)) && !listenTabs.focusCurrent())
            scrollBody.forceActiveFocus();
        if (section === "systems")
            leaveSystems();
        section = id;
        if (prefsStore && prefsStore.listenSection !== undefined)
            prefsStore.listenSection = id;
        restoreTimer.generation = restoreGeneration;
        restoreTimer.restart();
    }

    // Issue #646: each tab's place in the body, its contentY when it was left;
    // a tab not yet left opens at the top.
    property var sectionScroll: ({})
    // A tab's place is owed to the body from the choice until restoreTimer
    // puts it back; restoreGeneration names the latest choice, so a timer
    // armed for an earlier one drops itself.
    property bool restorePending: false
    property int restoreGeneration: 0
    function clampedScroll(y) {
        return Math.max(scrollBody.originY, Math.min(y, scrollBody.originY + scrollBody.contentHeight - scrollBody.height));
    }
    function cancelRestore() {
        restorePending = false;
        ++restoreGeneration;
        restoreTimer.stop();
        placeChase.active = false;
    }
    // Puts the shown tab's place back a turn after the choice, once Home is
    // shown (a hidden Home waits to be shown again). It lays the section and
    // the body's column out itself first, so the range it clamps to is the
    // new section's, not one a positioning pass still owes. With the
    // keyboard focus on the tabs in the body, they stay in view: the place
    // yields to them.
    function restoreSection() {
        if (!restorePending || restoreTimer.generation !== restoreGeneration || !visible)
            return;
        sectionItem(section).forceLayout();
        content.forceLayout();
        restorePending = false;
        var place = sectionScroll[section];
        if (place === undefined)
            place = scrollBody.originY;
        scrollBody.contentY = clampedScroll(place);
        // A keyboard choice with the tabs in the body: the place yields to
        // the focused tab, now and as the range grows, so it is not followed.
        var keyboardOnBodyTabs = !tabsFixed && holdsFocus(listenTabs);
        if (keyboardOnBodyTabs)
            revealFocus();
        placeChase.active = !keyboardOnBodyTabs && scrollBody.contentY < place - 0.5;
        placeChase.place = place;
        placeChase.applied = scrollBody.contentY;
        placeChase.frames = 0;
    }
    // Issue #646: the restore lays out the section and the body's column, but
    // not the columns nested in them (a card's labels), which a text-size
    // change in the same turn leaves to the next polish; the range can then
    // grow after the place was clamped short of it. While a restore stands
    // clamped short, each change of the body's range puts the place back
    // again. It never starts after a keyboard choice with the tabs in the
    // body (the place yields to the focused tab). It stops when the place is
    // reached; when the body was moved
    // some other way (user movement at once; a focus reveal or any other
    // write at the next range change, by contentY no longer being what was
    // put back); when a tab is chosen or revealTop() runs; or once two
    // frames have been swapped since (the owed polish runs before the next
    // frame; the second covers one already in flight), so later growth, a
    // card added minutes on, never pulls the view.
    QtObject {
        id: placeChase
        property bool active: false
        property real place: 0
        property real applied: 0
        property int frames: 0
    }
    function chaseSectionPlace() {
        if (!placeChase.active)
            return;
        if (scrollBody.moving || Math.abs(scrollBody.contentY - placeChase.applied) >= 0.5) {
            placeChase.active = false;
            return;
        }
        scrollBody.contentY = clampedScroll(placeChase.place);
        placeChase.applied = scrollBody.contentY;
        if (placeChase.applied >= placeChase.place - 0.5)
            placeChase.active = false;
    }
    Connections {
        target: screen.Window.window
        enabled: placeChase.active
        function onFrameSwapped() {
            if (++placeChase.frames >= 2)
                placeChase.active = false;
        }
    }
    Timer {
        id: restoreTimer
        interval: 0
        // The choice this restore is for (restoreGeneration).
        property int generation: 0
        onTriggered: screen.restoreSection()
    }
    // Forgets every tab's place and any scroll still owed, as a new Home
    // starts. For tests, which reuse one Home across cases.
    function resetScrollMemory() {
        cancelRestore();
        revealFocusTimer.stop();
        focusRevealHeld = false;
        sectionScroll = {};
        scrollBody.cancelFlick();
        scrollBody.contentY = scrollBody.originY;
    }
    Connections {
        target: listenPins
        function onEntriesChanged() {
            screen.takePins();
        }
    }

    // Issue #801: Pin to Listen as every source's menu offers it, keyed "pin":
    // Unpin once pinned, disabled with the reason while Pinned is full.
    function pinAction(kind, uid, objectName) {
        return Object.assign({key: "pin", objectName: objectName}, listenPins.action(kind, uid));
    }
    // Does what the row said when it was offered (@a offeredPinned: it read
    // Unpin), never the opposite. A full row needs no notice here: the menus
    // are modal, so nothing fills it while one is open, and its Pin is disabled
    // with the reason. What could not be saved is PinRefusal's to say.
    function togglePin(kind, uid, offeredPinned) {
        if (offeredPinned)
            listenPins.unpin(kind, uid);
        else
            listenPins.pin(kind, uid);
    }

    // B5: a session's ending or failure is reported at the top of the body.
    // Issue #646 B3: this is the strongest of Home's scroll writers. It
    // drops a tab's place still owed and a focus reveal still pending, keeps
    // the top as the shown tab's place, and holds off focus reveals until the
    // user scrolls or moves the focus by key, so a sheet handing the focus
    // back to its opener later cannot scroll the failure card away.
    function revealTop() {
        cancelRestore();
        revealFocusTimer.stop();
        scrollBody.cancelFlick();
        scrollBody.contentY = scrollBody.originY;
        sectionScroll[section] = scrollBody.originY;
        focusRevealHeld = true;
    }

    // Saved systems: one card per site group or system from savedSystemCards,
    // searched and sorted. A card names its systems by uid; the row is looked
    // up when a control acts, never held across a change.
    Binding {
        target: savedSystemCards
        property: "protocolLabels"
        value: screen.decodeLabels()
    }
    // With a screen reader on, the cards' rows are positional: a reorder or a
    // search renames each row for the card now at its place, and a row past
    // the end is held, never removed (see the cards' Repeater). A reorder
    // nobody asked for waits while the cards are on screen.
    Binding {
        target: savedSystemCards
        property: "screenReaderActive"
        value: typeof screenReader !== "undefined" && screenReader !== null && screenReader.active
    }
    Binding {
        target: savedSystemCards
        property: "holdReorders"
        value: screen.visible && screen.section === "systems"
    }
    // The protocol label search finds a card by, per decode flag (the cards'
    // meta line's), with "" for any other flag.
    function decodeLabels() {
        var labels = {"": Util.decodeLabel("")};
        for (var mode of Util.DECODE_MODES)
            labels[mode.flag] = mode.short;
        for (var flag in Util.LEGACY_DECODE_LABELS)
            labels[flag] = Util.LEGACY_DECODE_LABELS[flag];
        return labels;
    }
    function rowsOf(uid) {
        var row = savedSystems.rowForUid(uid);
        if (row < 0)
            return [];
        var siblings = savedSystems.siblingRows(row);
        return siblings.length > 0 ? siblings : [row];
    }
    function playCard(playUid) {
        var row = savedSystems.rowForUid(playUid);
        if (row >= 0)
            playSystem(row);
    }
    function chooseCardSites(leadUid) {
        var row = savedSystems.rowForUid(leadUid);
        if (row >= 0)
            chooseSites(row);
    }
    // @a hasSites: the card is a site group (one site included), whose menu
    // offers Sites: compact can leave its site button out.
    // @a playUid: the site the card describes and plays, "" while it has
    // several to choose from.
    function manageCard(leadUid, title, rrLinked, hasSites, playUid) {
        var row = savedSystems.rowForUid(leadUid);
        if (row >= 0)
            manageMenu.openFor(row, title, rrLinked, hasSites, playUid);
    }

    // The app receiver, as Listen's Receiver row offers it (issue #924's
    // choice, from Listen): the four kinds, each with what it would store.
    // A kind whose stored fields make a complete choice is stored at once
    // (its fields and the shared bias tee as they are); one that is not yet
    // complete (RTL-TCP with no server), or any kind while the stored choice
    // is damaged, opens the Receiver sheet on it.
    // Those this build opens, and the one stored.
    readonly property var receiverKinds: ["", "usb", "rtltcp", "airspy"].filter(function (kind) {
        return Desktop.opens(kind) || kind === String((prefs.appReceiver || {}).kind || "");
    })
    property string receiverMessage: ""
    function receiverCandidate(kind) {
        var stored = prefs.appReceiver || {};
        return {kind: kind, rtlSerial: stored.rtlSerial || "", host: stored.host || "",
                port: stored.port > 0 ? stored.port : 1234, airspy: stored.airspy || {}};
    }
    function receiverChoiceText(kind) {
        var candidate = receiverCandidate(kind);
        if (kind === "rtltcp" && String(candidate.host).trim().length === 0)
            return qsTr("RTL-TCP · set up a server");
        return ReceiverText.summary(candidate);
    }
    function openReceiverChoices() {
        var stored = prefs.appReceiver || {};
        var damaged = stored.damaged === true;
        var kinds = receiverKinds;
        receiverMessage = "";
        receiverChoices.open(qsTr("Receiver · next start"), kinds.map(receiverChoiceText), function (index) {
            screen.chooseReceiver(kinds[index], damaged);
        }, damaged ? -1 : Math.max(0, kinds.indexOf(String(stored.kind || ""))));
    }
    function chooseReceiver(kind, damaged) {
        var stored = prefs.appReceiver || {};
        if (!damaged && stored.damaged !== true && String(stored.kind || "") === kind)
            return;
        var candidate = receiverCandidate(kind);
        if (damaged || stored.damaged === true || prefs.appReceiverError(candidate).length > 0) {
            receiverSheet.openEditor(listenReceiverRow, kind);
            return;
        }
        if (!prefs.setAppReceiver(candidate))
            receiverMessage = prefs.lastSave().text || qsTr("Could not save the receiver. Check the fields and try again.");
    }

    // Edit on a card: the site it describes for a card of several sites (the
    // one it plays), else its sites to choose from; the system for a card of
    // one.
    function editCard(row, playUid) {
        if (savedSystems.siblingRows(row).length < 2) {
            editSystem(row);
            return;
        }
        var site = savedSystems.rowForUid(playUid || "");
        if (site >= 0)
            editSystem(site);
        else
            chooseSites(row);
    }

    // Leaving Systems (another tab, or Home hidden): what was typed lands
    // unread, a location request is given up and an update's summary goes.
    function leaveSystems() {
        savedControls.leave();
    }

    // Brings the search row into view after a change the user asked for, on
    // Systems only. It leaves a tab's place still owed to its restore and a
    // revealTop() claim (a failure card) alone, and moves only up to the row.
    function revealSystemsTop() {
        if (!visible || section !== "systems" || restorePending || focusRevealHeld || !savedControls.shown)
            return;
        content.forceLayout();
        var top = savedControls.searchRow.mapToItem(scrollBody.contentItem, 0, 0).y - Theme.gap;
        if (scrollBody.contentY > top) {
            scrollBody.cancelFlick();
            scrollBody.contentY = clampedScroll(top);
        }
    }

    // With a screen reader, Android's bridge keeps its own copy of the tree
    // and reads it again only for a show or hide (docs/code_map.md, Network
    // sheet). The cards' positional rows rename, hold and take back rows, and
    // hold the parts a card lacks, with neither, so Android's copy kept a
    // row's last card: TalkBack read it, and its focus, which Qt's bridge
    // carries out as the keyboard focus, landed on parts that had gone, so Tab
    // skipped controls. Once such a change has landed, one show or hide of
    // this node (transparent, unnamed and not focusable, under the window's
    // content item, as each ModalSheet's) has the bridge read the window's
    // tree again: one event, where a show or hide in the list made it fetch
    // the scroll body, with every card under it, each time. Made on the first
    // change, visible as a new item is, so making it raises nothing. Changes
    // are noted as they come (a row's card, a held row, a line over the
    // cards) and answered once the cards' rebuild that settles them has been
    // applied (`rebuilt`): one event a change.
    //
    // Issue #901 (D8): a change of Compact view holds or shows parts of every
    // card with no rebuild, wherever Home is (it is made in Settings or the
    // session menu, with Home hidden or covered). It owes the refresh too, and
    // an owed refresh stays owed, through rebuilds, other tabs, Home hidden
    // and a sheet over it, until the Systems tab is shown and in reach; it is
    // then given once, with any other change owed, after the layout.
    property Item systemsTreeRefresh: null
    property bool systemsTreeOwed: false
    function noteSystemsChanged() {
        if (savedSystemCards.screenReaderActive && visible && section === "systems")
            systemsTreeOwed = true;
    }
    // A part shown or held in place (G2): also from layout alone (a resize or
    // a text size that draws or leaves out a site button), with no rebuild
    // to give the refresh, so it is scheduled here, coalesced with any other.
    function notePartsShown() {
        noteSystemsChanged();
        refreshSystemsTreeLater();
    }
    function systemsInReach() {
        return visible && section === "systems" && Navigation.allows(listenSystemsSection);
    }
    function refreshSystemsTree() {
        if (!systemsTreeOwed)
            return;
        if (!savedSystemCards.screenReaderActive) {
            systemsTreeOwed = false;
            return;
        }
        if (!systemsInReach())
            return;
        if (systemsTreeRefresh === null) {
            if (!Window.contentItem)
                return;
            systemsTreeRefresh = systemsTreeRefreshComponent.createObject(Window.contentItem);
        }
        systemsTreeOwed = false;
        systemsTreeRefresh.visible = !systemsTreeRefresh.visible;
    }
    // Gives a refresh still owed once the Systems tab is in reach again, after
    // the layout. Owned, so nothing runs after Home goes.
    function refreshSystemsTreeLater() {
        if (systemsTreeOwed)
            systemsTreeTimer.restart();
    }
    Timer {
        id: systemsTreeTimer
        interval: 0
        onTriggered: {
            listenSystemsSection.forceLayout();
            screen.refreshSystemsTree();
        }
    }
    onSectionChanged: refreshSystemsTreeLater()
    Connections {
        target: Navigation
        function onTopModalChanged() {
            screen.refreshSystemsTreeLater();
        }
        function onLayersChanged() {
            screen.refreshSystemsTreeLater();
        }
        function onRootSurfacesChanged() {
            screen.refreshSystemsTreeLater();
        }
    }
    Component.onDestruction: {
        if (systemsTreeRefresh !== null)
            systemsTreeRefresh.destroy();
    }
    Component {
        id: systemsTreeRefreshComponent
        Item {
            objectName: "savedSystemsTreeRefresh"
            width: 0
            height: 0
            opacity: 0
            Accessible.role: Accessible.Grouping
            Accessible.focusable: false
        }
    }
    Connections {
        target: savedSystemCards
        function onShownCountChanged() {
            screen.noteSystemsChanged();
        }
        // Deferred to the owned timer, so the parts a rebuild then shows or
        // holds in place (G2) are in the same one refresh.
        function onRebuilt() {
            screen.refreshSystemsTreeLater();
        }
    }

    // A card that leaves with the keyboard on it (filtered out, removed) hands
    // it to the search field, or to Add a system with nothing saved; checked
    // once the cards and a closing sheet's own hand-back have settled. A part
    // that goes with it (a card's Play or site button the row's card now
    // lacks, a line's action over the cards) hands it to its row's More
    // options, else the same way.
    property bool systemsFocusOwed: false
    // The row whose More options takes the keyboard; null: none.
    property Item systemsFocusRow: null
    // The scan list card that had the keyboard as all cards were made anew, {uid, control}: it gets it back when its list is
    // still there.
    property var listCardLeft: null
    function noteListCardRemoved(item) {
        if (holdsFocus(item)) {
            listCardLeft = {uid: item.uid, control: screen.Window.window.activeFocusItem.objectName};
            Qt.callLater(returnToListCard);
        }
    }
    function returnToListCard() {
        var left = listCardLeft;
        listCardLeft = null;
        for (var i = 0; left && !Navigation.topModal && i < scanListCards.count; ++i) {
            var card = scanListCards.itemAt(i) as ScanListCard;
            if (card.uid === left.uid && focusLost(screen.Window.window.activeFocusItem))
                (left.control === "scanListPlay" ? card.playControl : card.moreControl).forceActiveFocus();
        }
    }
    function noteCardRemoved(item) {
        if (!holdsFocus(item))
            return;
        noteKeyboardLeft(null);
    }
    function noteKeyboardLeft(row) {
        systemsFocusRow = row;
        systemsFocusOwed = true;
        systemsFocusTimer.restart();
    }
    // Where the keyboard is when it has no place of its own here: nowhere,
    // Home itself or a part of it, or (issue #902) the app's Back owner, the
    // fallback a closing sheet or a control that hid hands it to
    // (Navigation.keyOwner()); the hand-on still owed goes on from there.
    function focusLost(item) {
        return !item || item === scrollBody || item === content || item === listenSystemsSection
            || item === Navigation.backTarget || Navigation.contains(item, screen) || !Navigation.presented(item);
    }
    function settleSystemsFocus() {
        // Under a sheet it waits: the sheet hands the focus back as it closes, and this checks again then.
        if (!systemsFocusOwed || Navigation.topModal)
            return;
        systemsFocusOwed = false;
        var row = systemsFocusRow as SavedSystemEntry;
        systemsFocusRow = null;
        var window = screen.Window.window;
        if (!window || !visible || !focusLost(window.activeFocusItem))
            return;
        if (row && !row.held && row.moreOptions.enabled && Navigation.presented(row.moreOptions))
            row.moreOptions.forceActiveFocus();
        else if (savedControls.shown)
            savedControls.searchInput.forceActiveFocus();
        else
            addSystemButton.forceActiveFocus();
    }
    Timer {
        id: systemsFocusTimer
        interval: 0
        onTriggered: screen.settleSystemsFocus()
    }
    Connections {
        target: Navigation
        function onTopModalChanged() {
            // After the closing sheet's own deferred hand-back (ModalSheet's
            // restoreFocus), queued behind this: with its opener gone (the
            // card that left) it puts the focus on Home, and the hand-on to the
            // search field must come after it.
            if (screen.systemsFocusOwed && !Navigation.topModal)
                Qt.callLater(screen.settleSystemsFocusLater);
        }
    }
    function settleSystemsFocusLater() {
        systemsFocusTimer.restart();
    }

    // Issue #646 B3: keyboard focus moving onto a control in the body scrolls
    // it into view once the move has settled. The timer is owned, so a scroll
    // with a stronger claim can cancel a reveal still pending: revealTop()
    // above all, and a tab's place being put back (which reveals the tabs
    // itself when they hold the focus in the body).
    function revealFocus() {
        var window = screen.Window.window;
        if (window && screen.visible)
            Theme.revealFocus(scrollBody, scrollBody.contentItem, window.activeFocusItem);
    }
    Timer {
        id: revealFocusTimer
        interval: 0
        onTriggered: screen.revealFocus()
    }
    property bool focusRevealHeld: false
    // The last item with the keyboard focus, to tell a move by Tab or Backtab
    // (to the next stop either way from a control on screen) from the focus
    // being handed somewhere.
    property var lastFocusItem: null
    function movedByKey(from, to) {
        return !!from && !!to && from.visible && (from.nextItemInFocusChain(true) === to || from.nextItemInFocusChain(false) === to);
    }
    Connections {
        target: screen.Window.window
        function onActiveFocusItemChanged() {
            var from = screen.lastFocusItem;
            var to = screen.Window.window.activeFocusItem;
            screen.lastFocusItem = to;
            if (!screen.visible || screen.restorePending)
                return;
            if (screen.focusRevealHeld) {
                if (!screen.movedByKey(from, to))
                    return;
                screen.focusRevealHeld = false;
            }
            revealFocusTimer.restart();
        }
    }

    DeviceStatus {
        id: deviceStatus
        host: decoderHost
        requestedSource: screen.requestedSource
    }

    component ListenTitle: ReadableText {
        heading: true
        text: qsTr("Listen")
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(24)
        font.weight: Font.Bold
        font.letterSpacing: -0.24
        color: Theme.textPrimary
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    Item {
        id: listenHeader

        objectName: "listenHeader"
        visible: screen.fixedTitle
        enabled: !screen.managementSheetOpen
        x: screen.columnX
        y: Theme.screenPadding
        width: screen.columnWidth
        // One row while the title and the whole pill fit side by side; otherwise
        // the pill drops under the title, left-aligned, and its label wraps at
        // spaces rather than eliding.
        readonly property bool stacked: screen.pinnedHeader && headerTitle.implicitWidth + Theme.gap + dongleStatusPill.implicitWidth > width
        readonly property real titleHeight: Math.max(44, headerTitle.implicitHeight)
        // The pill as it is laid out, its label wrapped at the width it has,
        // never only its minimum (fixedExtent reads this too).
        readonly property real naturalHeight: !screen.pinnedHeader ? titleHeight : stacked ? titleHeight + 4 + dongleStatusPill.height : Math.max(titleHeight, dongleStatusPill.height)
        // Keyed on the host and the strip's held pins, not on `visible`: Main
        // hides Home on the other tabs, and a collapsing header would move the
        // body's scroll position.
        height: screen.fixedTitle ? naturalHeight : 0

        ListenTitle {
            id: headerTitle
            objectName: "listenHeaderTitle"
            y: listenHeader.stacked ? (listenHeader.titleHeight - height) / 2 : (listenHeader.height - height) / 2
        }

        Rectangle {
            id: dongleStatusPill
            // Issue #902: its reach for the keyboard (PressGate).
            readonly property bool inReach: Navigation.allows(dongleStatusPill) && dongleStatusPill.visible

            objectName: "dongleStatusPill"
            // Only where the host brokers USB: the desktop's header holds the title alone.
            visible: screen.pinnedHeader
            readonly property bool actionable: deviceStatus.canAct && !screen.managementSheetOpen
            readonly property bool navigationAllowed: Navigation.allows(dongleStatusPill)
            function activate() {
                if (!actionable || !Navigation.allows(dongleStatusPill) || !dongleStatusPill.visible)
                    return;
                decoderHost.requestLocalDeviceAccess();
            }
            // A tab stop whatever its state: pressing it opens Android's prompt,
            // which makes it inert under the user's focus, and focus stays put
            // as on any control. The role and activate() say whether it acts.
            // Held while it has the focus (see OutlineButton).
            activeFocusOnTab: (visible && navigationAllowed) || activeFocus
            Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : (deviceStatus.canAct ? Accessible.Button : Accessible.StaticText)
            Accessible.name: !navigationAllowed || !visible ? "" : deviceStatus.accessibleName
            Accessible.description: !navigationAllowed || !visible ? "" : deviceStatus.detailText
            // Issue #782: focusable only while in the tree (see OutlineButton).
            Accessible.focusable: navigationAllowed && visible
            Accessible.ignored: !navigationAllowed || !visible
            Accessible.onPressAction: activate()
            Keys.onPressed: function (event) {
                if (Navigation.activationPress(event, Window.activeFocusItem))
                    activate();
            }
            Keys.onReleased: function (event) {
                Navigation.activationRelease(event);
            }
            FocusFrame {}

            // The whole label on one line, which the one-row test measures.
            implicitWidth: Math.ceil(pillMetrics.advanceWidth) + 12 + 7 + 7 + 12
            implicitHeight: Math.max(Theme.minimumTouchSize, 30 * Theme.fontScale)
            x: listenHeader.stacked ? 0 : listenHeader.width - width
            y: listenHeader.stacked ? listenHeader.titleHeight + 4 : (listenHeader.height - height) / 2
            width: Math.min(implicitWidth, listenHeader.width)
            height: Math.max(implicitHeight, pillLabel.height + 16)
            radius: Theme.radiusButton
            color: pillTap.pressed && actionable ? Qt.alpha(Theme.cyan, 0.08) : Theme.panel
            border.width: 1
            border.color: Theme.panelBorder

            Behavior on color {
                ColorAnimation {
                    duration: 120
                }
            }

            TextMetrics {
                id: pillMetrics
                font: pillLabel.font
                text: pillLabel.text
            }

            Rectangle {
                x: 12
                // Level with the first line when the label wraps.
                y: pillLabel.y + (pillMetrics.height - height) / 2
                width: 7
                height: 7
                radius: 3.5
                color: deviceStatus.dotColor
            }

            Text {
                id: pillLabel

                objectName: "dongleStatusLabel"
                x: 12 + 7 + 7
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - x - 12
                wrapMode: Text.WordWrap
                text: deviceStatus.pillText
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(11)
                font.letterSpacing: 1.4
                color: deviceStatus.state === "ready" || deviceStatus.alerting ? Theme.textPrimary : Theme.textSubdued
            }

            GatedTapHandler {
                id: pillTap
                enabled: dongleStatusPill.actionable
                onAllowedTap: dongleStatusPill.activate()
            }
        }
    }

    // Issue #801: the Pinned strip, one line under the fixed title header and
    // above the body, on both hosts (see fixedTitle). It holds the pins that
    // are found, in order, as many as fit, each at most the line wide less
    // More; More always ends it and opens the
    // Pinned sheet with every pin. Pins that do not fit are not made, and the
    // strip is no Flickable, so it adds no container node a swipe could stick on.
    Item {
        id: pinnedStrip

        objectName: "pinnedStrip"
        // Keyed on what is stored, not on `visible` (see listenHeader), and kept
        // while every pin is not found, so More still reaches them to unpin.
        readonly property bool shown: screen.heldPins.length > 0
        readonly property int pinGap: 8
        visible: shown
        enabled: !screen.managementSheetOpen
        x: screen.columnX
        y: listenHeader.y + listenHeader.height + pinGap
        width: screen.columnWidth
        // One line of label in a pin, at any text size.
        height: shown ? Math.max(Theme.minimumTouchSize, Math.ceil(pinMetrics.height) + 24) : 0

        // PinButton's label font as held, to measure pins before any is made.
        FontMetrics {
            id: pinMetrics
            font: screen.heldPinFont
        }
        // The narrowest a pin is shown elided at the end of the line: its
        // padding and about five characters of label, and never under two
        // touch targets, so a stub of a pin never stands in for a name.
        readonly property real elidedMinimum: Math.max(2 * Theme.minimumTouchSize, Math.ceil(5 * pinMetrics.averageCharacterWidth) + 2 * 15)
        // The found pins that fit, in order, each with its place: a pin is as
        // wide as its label (at most the room left of More). The first one that
        // does not fit ends the line: shown elided in the room left when that is
        // at least elidedMinimum (a long name otherwise leaves most of the line
        // blank, as if nothing else were pinned), else left to the sheet.
        readonly property var placed: {
            // Nothing to lay out before Home has first shown. Reading the held
            // font here also lays the line out again when it changes, which the
            // advanceWidth() calls below, being calls, would not.
            if (screen.heldStripWidth <= 0 || screen.heldPinFont.pixelSize <= 0)
                return [];
            var room = screen.heldStripWidth - moreButton.width - pinGap;
            var out = [];
            var at = 0;
            for (var entry of screen.heldPins) {
                if (!entry.found)
                    continue;
                // As PinButton sizes its label: the wider of the advance and
                // the ink, and a pixel, or a whole name can elide by a fraction.
                var label = Math.ceil(Math.max(pinMetrics.advanceWidth(entry.label), pinMetrics.boundingRect(entry.label).width)) + 1;
                var wide = Math.min(room, Math.max(Theme.minimumTouchSize, label + 2 * 15));
                var last = out.length > 0 && at + wide > room;
                if (last) {
                    wide = Math.floor(room - at);
                    if (wide < elidedMinimum)
                        break;
                }
                out.push({key: entry.key, kind: entry.kind, uid: entry.uid, label: entry.label,
                    accessibleName: entry.accessibleName, x: at, width: wide});
                if (last)
                    break;
                at += wide + pinGap;
            }
            return out;
        }

        // A button per pin, kept on its pin (StableRows): a rename renames it,
        // a pin that leaves the line or arrives on it adds or removes only it.
        Repeater {
            model: StableRows {
                id: stripRows
                entries: pinnedStrip.placed
                keyOf: function (entry) {
                    return entry.key;
                }
                lineOf: function (entry) {
                    return JSON.stringify([entry.label, entry.accessibleName]);
                }
            }
            PinButton {
                required property int index
                required property string key
                required property string line
                readonly property var parts: JSON.parse(line)
                readonly property var place: index >= 0 && index < pinnedStrip.placed.length ? pinnedStrip.placed[index] : null
                readonly property string pinKey: key

                objectName: "pinnedStripPin"
                x: place ? place.x : 0
                width: place ? place.width : 0
                height: pinnedStrip.height
                // A pin past the end of a shrinking line goes at the end of the
                // turn; until then it is not drawn, reads as nothing and takes
                // no focus or press (StableRows' `shown` and `live`).
                opacity: index >= 0 && index < stripRows.shown ? 1 : 0
                live: index >= 0 && index < stripRows.live
                text: parts[0]
                accessibleName: parts[1]
                enabled: !decoderHost.transitioning
                onClicked: {
                    for (var entry of pinnedStrip.placed) {
                        if (entry.key === pinKey) {
                            screen.startPin(entry.kind, entry.uid);
                            return;
                        }
                    }
                }
            }
        }

        IconButton {
            id: moreButton

            objectName: "pinnedStripMore"
            icon: "more"
            accessibleName: qsTr("All pinned shortcuts")
            x: pinnedStrip.width - width
            anchors.verticalCenter: parent.verticalCenter
            onClicked: pinnedSheet.open()
        }
    }

    // Issue #646: the Listen tabs, under the Pinned strip (or the title with
    // nothing pinned) on the content column, the last of the fixed region and
    // the last Tab stop before the body. Their own hairline marks where the
    // body's cards scroll away, so the body starts right under it. On a short
    // screen (not tabsFixed) the same tabs move into the body's first slot
    // instead, where they sit as they would here and scroll with the cards.
    Item {
        id: fixedTabsSlot

        visible: screen.tabsFixed
        x: screen.columnX
        y: (pinnedStrip.shown ? pinnedStrip.y + pinnedStrip.height : listenHeader.y + listenHeader.height) + pinnedStrip.pinGap
        width: screen.columnWidth
        height: screen.tabsFixed ? listenTabs.implicitHeight : 0

        ListenTabs {
            id: listenTabs

            parent: screen.tabsFixed ? fixedTabsSlot : bodyTabsSlot
            enabled: !screen.managementSheetOpen
            width: screen.columnWidth
            height: implicitHeight
            model: screen.sectionTabs
            currentId: screen.section
            onSelected: function (id) {
                screen.showSection(id);
            }
        }
    }

    PlexFlickable {
        id: scrollBody

        objectName: "dongleScrollBody"
        anchors.fill: parent
        // The user scrolling takes over from revealTop() (focusRevealHeld)
        // and from a restore still following the range (placeChase).
        onMovementStarted: {
            screen.focusRevealHeld = false;
            placeChase.active = false;
        }
        onContentHeightChanged: screen.chaseSectionPlace()
        onOriginYChanged: screen.chaseSectionPlace()
        // Pinned, the body is clipped a few pixels below the header, so cards
        // scroll away short of the pill; the rest of the header's gap to the
        // first card stays at the body's top, and nothing moves at rest.
        // The Pinned strip, when shown, sits between them on the same terms.
        // Under the fixed Listen tabs it starts at their hairline.
        anchors.topMargin: screen.tabsFixed ? fixedTabsSlot.y + fixedTabsSlot.height
            : pinnedStrip.shown ? pinnedStrip.y + pinnedStrip.height + screen.headerClearance
            : screen.fixedTitle ? listenHeader.y + listenHeader.height + screen.headerClearance : 0
        contentHeight: content.y + content.height + Theme.screenPadding
        clip: true
        // Menu rows use passive tap grabs, so a tap on a manage-menu button
        // would otherwise also reach whatever sits under the overlay — observed as
        // "Edit this system" opening the add wizard through the card list.
        enabled: !screen.managementSheetOpen

        Column {
            id: content

            x: screen.columnX
            // Under fixed tabs the cards start a gap below their hairline.
            // With the tabs in the body under a fixed title, the tabs start
            // where fixed ones would, the strip's 8 px under what is fixed.
            y: screen.tabsFixed ? Theme.gap : screen.fixedTitle ? pinnedStrip.pinGap - screen.headerClearance : Theme.screenPadding
            width: screen.columnWidth
            spacing: Theme.gap

            Item {
                visible: !screen.fixedTitle
                width: parent.width
                height: 44

                ListenTitle {
                    objectName: "listenTitle"
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                }
            }

            // Issue #646: where the Listen tabs go on a short screen (see
            // fixedTabsSlot), first in the body, after the title when the
            // title leads it.
            Item {
                id: bodyTabsSlot
                visible: !screen.tabsFixed
                width: parent.width
                height: screen.tabsFixed ? 0 : listenTabs.implicitHeight
            }

            // Issue #580: what this start's restore did, first thing, until dismissed.
            BackupResultCard {
                width: parent.width
                outcome: backup.startupOutcome
            }

            // What is said once about the lists that the programs share.
            LibraryNoticeCard {
                id: libraryNotice
                width: parent.width
                readonly property real from: content.y + y - scrollBody.contentY
                inView: from + height <= scrollBody.height && (from >= 0 || height > scrollBody.height)
                onLeftOutRequested: leftOutSheet.show()
            }

            // Issue #828: a file this run couldn't read, and where it was kept.
            StoreNoticeCard {
                width: parent.width
            }

            // WP-D5: keep the complete USB diagnostic next to the dongle pill.
            UiPanel {
                objectName: "dongleDetailsPanel"
                width: parent.width
                visible: screen.showDeviceDetails
                // Keyed on its own condition, not on `visible`, which also goes
                // false while Main shows another tab and would collapse the body.
                height: screen.showDeviceDetails ? dongleDetails.implicitHeight + 2 * Theme.cardPadding : 0
                Column {
                    id: dongleDetails
                    x: Theme.cardPadding
                    y: Theme.cardPadding
                    width: parent.width - 2 * Theme.cardPadding
                    spacing: 12
                    // Read as the status pill's description (issue #782).
                    Text {
                        objectName: "dongleStatusText"
                        width: parent.width
                        text: deviceStatus.detailText
                        // Can name the USB device as it names itself.
                        textFormat: Text.PlainText
                        Accessible.ignored: true
                        wrapMode: Text.Wrap
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(14)
                        color: Theme.textPrimary
                    }
                    OutlineButton {
                        objectName: "dongleRetry"
                        width: Math.max(110, implicitWidth)
                        visible: deviceStatus.actionText.length > 0
                        text: deviceStatus.actionText
                        enabled: deviceStatus.canAct
                        onClicked: decoderHost.requestLocalDeviceAccess()
                    }
                }
            }

            FailureCard {
                objectName: "homeFailureCard"
                width: parent.width
                visible: (screen.failure.message || "").length > 0
                message: screen.failure.message || ""
                source: screen.failure.source || ""
                canRetry: screen.failure.canRetry === true
                retryText: screen.failure.retryText || qsTr("Retry")
                editText: screen.failure.editText || qsTr("Edit source")
                canEdit: screen.failure.canEdit !== false
                onRetry: screen.retryFailure()
                onEdit: screen.editFailure()
                onDismiss: screen.dismissFailure()
                onDetails: screen.failureDetails()
            }
            UiPanel {
                objectName: "homeCompletionCard"
                width: parent.width
                visible: screen.completionMessage.length > 0
                height: completionBody.implicitHeight + 2 * Theme.cardPadding
                Column {
                    id: completionBody
                    x: Theme.cardPadding
                    y: Theme.cardPadding
                    width: parent.width - 2 * Theme.cardPadding
                    spacing: 10
                    ReadableText {
                        width: parent.width
                        text: screen.completionMessage
                        wrapMode: Text.Wrap
                        color: Theme.textPrimary
                        font.pixelSize: Theme.fontSize(15)
                    }
                    OutlineButton {
                        objectName: "homeReplayAgain"
                        width: parent.width
                        text: qsTr("Play again")
                        enabled: !decoderHost.sessionActive
                        onClicked: screen.replayAgain()
                    }
                }
            }

            UiPanel {
                objectName: "homeRoamNotice"
                width: parent.width
                visible: screen.roamNotice.length > 0
                height: roamNoticeBody.implicitHeight + 2 * Theme.cardPadding
                Column {
                    id: roamNoticeBody
                    x: Theme.cardPadding
                    y: Theme.cardPadding
                    width: parent.width - 2 * Theme.cardPadding
                    spacing: 10
                    ReadableText {
                        width: parent.width
                        text: screen.roamNotice
                        wrapMode: Text.Wrap
                        color: Theme.textPrimary
                        font.pixelSize: Theme.fontSize(15)
                    }
                    // None once the site the roam left is no longer saved.
                    OutlineButton {
                        objectName: "homeRoamNoticeListen"
                        width: parent.width
                        visible: screen.roamNoticeAction.length > 0
                        text: screen.roamNoticeAction
                        enabled: !decoderHost.sessionActive && !decoderHost.transitioning
                        onClicked: screen.roamNoticeListen()
                    }
                }
            }

            PinRefusal {
                width: parent.width
            }

            // The app receiver for the next start, on every tab, under any
            // status card and over the section: a tap offers the four kinds
            // (issue #924, from Settings' Receiver).
            UiPanel {
                objectName: "listenReceiverPanel"
                width: parent.width
                height: listenReceiverRow.height + (listenReceiverError.visible ? listenReceiverError.height : 0)
                DisclosureRow {
                    id: listenReceiverRow
                    objectName: "listenReceiverRow"
                    readonly property var receiver: prefs.appReceiver || ({})
                    verticalPadding: 16
                    title: qsTr("Receiver · next start")
                    subtitle: ReceiverText.summary(receiver)
                    subtitleColor: receiver.damaged === true ? Theme.alert : ReceiverText.isSet(receiver) ? Theme.textSecondary : Theme.textSubdued
                    onTapped: screen.openReceiverChoices()
                }
                ReadableText {
                    id: listenReceiverError
                    objectName: "listenReceiverError"
                    x: Theme.cardPadding
                    y: listenReceiverRow.height
                    width: parent.width - 2 * Theme.cardPadding
                    bottomPadding: 12
                    visible: screen.receiverMessage.length > 0
                    text: screen.receiverMessage
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                    font.family: Theme.sans
                    font.pixelSize: Theme.fontSize(13)
                    color: Theme.alert
                    Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage
                }
            }

            // Issue #646: then the selected tab's section alone. A hidden
            // section is also disabled, so nothing in it takes the focus, a
            // key or a press, and its cards keep following their models (a
            // decided limit). Each section's height is keyed on the tab, never
            // on `visible`, which also goes false while Main hides Home (B1).
            // The tab's label is the section's heading, and each section
            // starts with its creation action, in reach however long it is.
            Column {
                id: listenSystemsSection

                objectName: "listenSystemsSection"
                readonly property bool shown: screen.section === "systems"
                // With rows held (a screen reader, a shorter list), the
                // section ends at the bottom of the last card shown: held rows
                // come last, below it, and keep their size, so holding one
                // moves nothing.
                readonly property bool rowsHeld: systemCards.count > savedSystemCards.shownCount
                property real shownBottom: 0
                function place() {
                    var shownCards = savedSystemCards.shownCount;
                    var last = shownCards > 0 ? systemCards.itemAt(shownCards - 1) : savedControls.shown ? savedControls : addSystemColumn;
                    shownBottom = last ? last.y + last.height : 0;
                }
                visible: shown
                enabled: shown
                width: parent.width
                height: !shown ? 0 : rowsHeld ? shownBottom : implicitHeight
                spacing: Theme.gap
                onRowsHeldChanged: place()
                Connections {
                    target: savedSystemCards
                    function onShownCountChanged() {
                        listenSystemsSection.place();
                    }
                }

                Column {
                    id: addSystemColumn
                    width: parent.width
                    spacing: 6
                    onYChanged: listenSystemsSection.place()
                    onHeightChanged: listenSystemsSection.place()
                    DashedActionButton {
                        id: addSystemButton
                        objectName: "addSystemButton"
                        width: parent.width
                        text: qsTr("+ Add a system")
                        onClicked: radioReference.available ? addSystemMenu.open() : screen.addSystem()
                    }
                    ReadableText {
                        objectName: "addSystemHint"
                        width: parent.width
                        text: qsTr("USB, Airspy, network or file")
                        wrapMode: Text.Wrap
                        color: Theme.textSecondary
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                    }
                }

                // Search and Sort, and the lines they put over the cards.
                SavedSystemsControls {
                    id: savedControls

                    width: parent.width
                    prefsStore: screen.prefsStore
                    current: screen.visible && screen.section === "systems"
                    heardTick: screen.heardTick
                    sortSheet: sortSheet
                    onYChanged: listenSystemsSection.place()
                    onHeightChanged: listenSystemsSection.place()
                    onOpenRadioReferenceAccount: screen.openRadioReferenceAccount()
                    // Its parts change with the search and sort, whose rebuild
                    // gives the refresh.
                    onPartsShownChanged: screen.noteSystemsChanged()
                    onKeyboardLeft: screen.noteKeyboardLeft(null)
                    onRevealRequested: screen.revealSystemsTop()
                    // A keyboard on them goes to Add a system.
                    onEmptied: function (hadFocus) {
                        if (hadFocus)
                            addSystemButton.forceActiveFocus();
                    }
                }

                // A card per site group or system, in the order chosen. A card
                // that moves keeps its delegate (and the keyboard on it); one
                // that leaves hands the keyboard on (noteCardRemoved()).
                //
                // With a screen reader on the rows are positional: row i
                // shows the i-th card, so a sort, a search or a new location
                // renames rows in place and the keyboard stays on the row it
                // was on, which now reads the card at its place. Made or
                // destroyed under a live Android accessibility bridge (Qt
                // 6.11.3), each delegate made the bridge walk the list again
                // from Android's main thread: a sort over 300 cards rebuilt
                // them all and the app stopped responding. A row past the end
                // of a shorter list is held (`held`), as the Network sheet's
                // rows are: out of the tree, transparent (Qt reports it
                // invisible) and unnamed, so a copy Android still holds reads
                // nothing, taking no press or keyboard, and below the section's
                // end; a longer list takes it back before a row is added.
                //
                // A part one card has and another lacks (the section heading,
                // the place, receiver and meta lines, the refresh hint, the
                // site button, Play; Compact view draws no place or meta line
                // and can leave the site button out) is shown or hidden with
                // `visible` without a screen reader. With one, the row's next
                // card would show or hide it, and each show or hide makes the
                // Android bridge fetch the part's parent again (the scroll
                // body, with every card under it): ~140 per sort at 300 cards
                // left TalkBack silent for over a minute. So in positional rows every such
                // part stays visible and is held as a held row is: transparent
                // (Qt reports it invisible), unnamed and out of the tree, off
                // Tab and presses (disabled), and no height in its column.
                Repeater {
                    id: systemCards

                    objectName: "savedSystemCardsRepeater"
                    model: savedSystemCards
                    onItemRemoved: function (index, item) {
                        screen.noteCardRemoved(item);
                    }

                    component SavedSystemEntry: Column {
                        id: entry

                        objectName: "savedSystemEntry"
                        required property string key
                        required property string leadUid
                        required property string playUid
                        required property string title
                        required property int siteCount
                        required property string sourceType
                        required property string host
                        required property int port
                        required property string freqMhz
                        required property string decodeFlag
                        required property bool trunking
                        required property string filePath
                        required property bool keyConfigured
                        required property double lastHeard
                        required property bool refreshHint
                        required property string placeLabel
                        required property double distanceKm
                        required property string section
                        required property bool sectionStart
                        required property bool rrLinked
                        required property string receiverLabel
                        required property int receiverCount
                        required property bool sharedTitle
                        required property bool held
                        // Rows are positional (a screen reader): a part this
                        // card lacks is held, never hidden (see the Repeater).
                        readonly property bool positional: savedSystemCards.screenReaderActive
                        // Held, once the keyboard was handed on (noteCardRemoved()
                        // reads it still on the card): no press or keyboard.
                        property bool parked: false
                        Component.onCompleted: parked = held

                        width: content.width
                        spacing: 8
                        opacity: held ? 0 : 1
                        enabled: !parked
                        onHeldChanged: {
                            if (held)
                                screen.noteCardRemoved(entry);
                            parked = held;
                            screen.noteSystemsChanged();
                        }
                        // Another card at this row (positional rows).
                        onKeyChanged: screen.noteSystemsChanged()
                        // The parts one card has and another lacks, each with
                        // its own `shown`, which its drawing, gates and
                        // holding read. Which are shown changes in place too
                        // (a place named after an import, a site avoided), and
                        // holding or showing one raises no show or hide, so
                        // Home refreshes Android's tree for it as for a reorder.
                        readonly property var lackableParts: [sectionHeading, receiverLine, receiverCountLine, placeLine, metaLine, refreshHintText, siteButton, play]
                        readonly property string partsShown: lackableParts.map(function (part) {
                            return part.shown;
                        }).join()
                        onPartsShownChanged: screen.notePartsShown()
                        // A part with the keyboard that goes (held, or hidden
                        // without a screen reader) is disabled or hidden with
                        // it, and Qt drops the keyboard: this row's More
                        // options, which every card has, takes it. A part
                        // still shown loses it only to another control.
                        function notePartGone(part) {
                            if (!part.shown && !part.activeFocus)
                                screen.noteKeyboardLeft(entry);
                        }
                        readonly property Item moreOptions: manageButton
                        onYChanged: if (listenSystemsSection.rowsHeld) listenSystemsSection.place()
                        onHeightChanged: if (listenSystemsSection.rowsHeld) listenSystemsSection.place()

                        // Place and Nearest order: the section's name over its first card.
                        // The slot takes the height (none while not shown), so the
                        // column skips it; the text keeps its own.
                        Item {
                            width: parent.width
                            height: sectionHeading.shown ? sectionHeading.implicitHeight : 0
                            visible: sectionHeading.shown || entry.positional
                            MicroLabel {
                                id: sectionHeading
                                objectName: "savedSystemSection"
                                readonly property bool shown: entry.sectionStart && entry.section.length > 0
                                opacity: shown ? 1 : 0
                                width: parent.width
                                topPadding: 6
                                wrapMode: Text.Wrap
                                text: entry.section
                                // B11: unnamed while covered or hidden, as while held.
                                Accessible.name: !navigationAllowed || !visible || !shown || entry.held ? "" : text
                                Accessible.focusable: navigationAllowed && visible && shown && !entry.held
                                Accessible.ignored: !navigationAllowed || !visible || !shown || entry.held
                            }
                        }

                        UiPanel {
                            id: card

                            objectName: "savedSystemCard"
                            // The card's own name for its systems, as its Listen pin says it.
                            readonly property string name: entry.title
                            readonly property bool hasSites: entry.siteCount > 0
                            // Play's own condition, which the site button lines up
                            // against: never Play's `visible`, which also goes false
                            // with the section or Home hidden (issue #646).
                            readonly property bool playShown: entry.playUid.length > 0
                            readonly property bool refreshHint: entry.refreshHint
                            // Issue #901 (D7): Compact view, one row a card.
                            readonly property bool compact: screen.compactView
                            // Issue #901 r3 S1: another card draws this title. Then the card
                            // draws every line the full card has that tells it apart (the
                            // source line, the receiver line, the place line), in either
                            // view, each wrapping whole instead of cut.
                            readonly property bool sharedTitle: entry.sharedTitle
                            // The title's and the one-line supporting line's boxes (r5 H3):
                            // a name or source in a taller script is drawn smaller to fit,
                            // never over the line below.
                            readonly property real titleBox: LineBoxes.lineHeight(Theme.sans, Theme.fontSize(17), Font.Bold)
                            readonly property real sourceBox: LineBoxes.lineHeight(Theme.mono, Theme.fontSize(12), Font.Normal)
                            // In Nearest order, how far, when known.
                            readonly property string distanceText: savedSystemCards.effectiveSort === "nearest" ? Util.fmtDistanceKm(entry.distanceKm, !!screen.prefsStore && screen.prefsStore.metricUnits === true) : ""
                            // The distance first: Nearest sorts by it, and a long
                            // place elides from the end (large text).
                            readonly property string placeText: [distanceText, entry.placeLabel].filter(function (part) {
                                return part.length > 0;
                            }).join(" · ")
                            // What the place line draws: the full card's place text; in
                            // compact (a shared title) the place's name alone, as the
                            // supporting line leads with the distance (r4 F4).
                            readonly property string placeLineText: compact ? entry.placeLabel : placeText
                            readonly property string siteCountText: entry.siteCount === 1 ? qsTr("1 site") : qsTr("%1 sites").arg(entry.siteCount)
                            readonly property string sourceText: Util.systemMeta(entry, screen.appReceiverSet)
                            // The line under the title: the site count while the site button
                            // is not drawn (either view), then the source. Compact leads with
                            // the distance in Nearest order, a shared title too (r4 F4: the
                            // sort value first, where two same-name cards differ); the full
                            // card has it on its place line.
                            readonly property string supportingText: [compact ? distanceText : "", hasSites && !actionPlan.siteDrawn ? siteCountText : "", sourceText].filter(function (part) {
                                return part.length > 0;
                            }).join(" · ")
                            // heardTick forces the minute-by-minute refresh.
                            readonly property string metaText: {
                                void screen.heardTick;
                                return (entry.keyConfigured ? qsTr("key configured") + " · " : "") + Util.heardText(entry.lastHeard, savedSystems.realtimeNowMs());
                            }
                            // D8: what compact does not draw (the place, unless the title is
                            // shared, the key and when last heard), which the title's
                            // description reads instead.
                            readonly property string undrawnWords: !compact ? "" : [sharedTitle ? "" : entry.placeLabel, metaText].filter(function (part) {
                                return part.length > 0;
                            }).join(", ")

                            width: parent.width
                            height: fullHeight

                            // Issue #901 (B1): where the actions go across the card and
                            // whether the site button is drawn, from the controls' natural
                            // widths only (Util.listenCardActions()).
                            readonly property var actionPlan: Util.listenCardActions({width: width, padding: Theme.cardPadding,
                                compact: compact, hasSites: hasSites, siteWidth: siteButton.implicitWidth, playShown: playShown,
                                playWidth: play.implicitWidth, moreWidth: manageButton.implicitWidth})
                            // And down it (Util.listenCardRows()), from the labels' heights.
                            // The head is the title and ONE supporting line, however far a
                            // shared title's supporting line wraps (r5 H5: Play and More
                            // were centred halfway down a 260-character path); the lines
                            // the wrap adds grow the card below the actions.
                            // One line is the one-line supporting line's box, so a wrapped
                            // card's actions sit where a plain card's do.
                            readonly property var rowPlan: Util.listenCardRows(actionPlan, {compact: compact, padding: Theme.cardPadding,
                                headLines: titleText.height + labels.spacing + sourceBox, labelsHeight: labels.height,
                                siteHeight: siteButton.implicitHeight, playHeight: play.implicitHeight, moreHeight: manageButton.implicitHeight})
                            // Issue #646 B8: as tall as what it holds, so larger text grows
                            // the card instead of running its labels into the hint or past
                            // its edges. At normal text that is the actions' 122 px, as
                            // before. Play counts even while it is hidden (several sites to
                            // play): the site button is centred on it.
                            readonly property real actionsBottom: rowPlan.actionsBottom
                            readonly property real labelsBottom: labels.y + labels.height
                            // The hint takes the full width, so it starts below both.
                            readonly property real hintTop: Math.max(labelsBottom, actionsBottom) + 8
                            readonly property real fullHeight: refreshHint ? hintTop + refreshHintText.height + rowPlan.bottomPadding : rowPlan.height

                            Column {
                                id: labels
                                x: Theme.cardPadding
                                width: card.actionPlan.labelsWidth
                                // Default: centred 10 px above the middle of the actions'
                                // box (the actions plus the bottom padding, 122 px at
                                // normal text), so they sit where they always have, never
                                // above the top padding. Compact: centred on the title row.
                                y: card.rowPlan.labelsY
                                spacing: 4

                                ReadableText {
                                    id: titleText
                                    width: parent.width
                                    objectName: "savedSystemTitle"
                                    reachable: navigationAllowed && visible && !entry.held
                                    // D8: compact's undrawn lines, from their own words.
                                    Accessible.description: reachable ? card.undrawnWords : ""
                                    // One line, cut, in either view (G6, r2 B1): a line
                                    // break in an imported name is a space, so the head
                                    // keeps its height and its name reads it whole.
                                    text: Util.oneLine(card.name)
                                    maximumLineCount: 1
                                    height: card.titleBox
                                    verticalAlignment: Text.AlignVCenter
                                    fontSizeMode: Text.VerticalFit
                                    minimumPixelSize: Math.max(4, Math.floor(font.pixelSize / 3))
                                    font.family: Theme.sans
                                    font.pixelSize: Theme.fontSize(17)
                                    font.weight: Font.Bold
                                    color: Theme.textPrimary
                                    elide: Text.ElideRight
                                }

                                ReadableText {
                                    id: sourceLine
                                    width: parent.width
                                    objectName: "savedSystemSource"
                                    reachable: navigationAllowed && visible && !entry.held
                                    text: Util.oneLine(card.supportingText)
                                    // One line, cut; whole, wrapping, on a shared title (r3 S1),
                                    // where it names the endpoint, file, frequency and mode.
                                    wrapMode: card.sharedTitle ? Text.Wrap : Text.NoWrap
                                    maximumLineCount: card.sharedTitle ? undefined : 1
                                    // One line: its box, fitted (r5 H3); wrapping: its lines, as
                                    // the unfitted probe below measures them, never this Text's
                                    // own implicit height, which the fit changes (a binding loop
                                    // where the box and the line differ: Noto CJK). The probe's
                                    // height, which it takes from its text (no height is set),
                                    // never the implicitHeight getter, which lays out pending
                                    // text under the binding reading it (r6 J6).
                                    height: card.sharedTitle ? sourceWrapProbe.height : card.sourceBox
                                    verticalAlignment: Text.AlignVCenter
                                    fontSizeMode: card.sharedTitle ? Text.FixedSize : Text.VerticalFit
                                    minimumPixelSize: Math.max(4, Math.floor(font.pixelSize / 3))
                                    font.family: Theme.mono
                                    font.pixelSize: Theme.fontSize(12)
                                    color: Theme.textSubdued
                                    elide: card.sharedTitle ? Text.ElideNone : Text.ElideRight
                                }

                                // The receiver, when another card has this title
                                // (one system saved for two receivers): a line of
                                // its own that wraps, so the address is never cut.
                                Item {
                                    width: parent.width
                                    height: receiverLine.shown ? receiverLine.implicitHeight : 0
                                    visible: receiverLine.shown || entry.positional
                                    ReadableText {
                                        id: receiverLine
                                        width: parent.width
                                        objectName: "savedSystemReceiver"
                                        readonly property bool shown: entry.receiverLabel.length > 0
                                        opacity: shown ? 1 : 0
                                        reachable: navigationAllowed && visible && shown && !entry.held
                                        text: entry.receiverLabel
                                        wrapMode: Text.Wrap
                                        font.family: Theme.mono
                                        font.pixelSize: Theme.fontSize(12)
                                        color: Theme.textSubdued
                                    }
                                }

                                // A card whose sites are saved on more than one
                                // receiver says how many, under the receiver of
                                // the site it describes.
                                Item {
                                    width: parent.width
                                    height: receiverCountLine.shown ? receiverCountLine.implicitHeight : 0
                                    visible: receiverCountLine.shown || entry.positional
                                    ReadableText {
                                        id: receiverCountLine
                                        width: parent.width
                                        objectName: "savedSystemReceiverCount"
                                        readonly property bool shown: entry.receiverCount > 1
                                        opacity: shown ? 1 : 0
                                        reachable: navigationAllowed && visible && shown && !entry.held
                                        text: shown ? qsTr("Sites use %1 receivers").arg(entry.receiverCount) : ""
                                        wrapMode: Text.Wrap
                                        font.family: Theme.sans
                                        font.pixelSize: Theme.fontSize(12)
                                        color: Theme.textSubdued
                                    }
                                }

                                // Where it is, and in Nearest order how far. Compact
                                // draws it only for a shared title (r3 S1); otherwise the
                                // title's description reads it.
                                Item {
                                    width: parent.width
                                    height: placeLine.shown ? placeLine.implicitHeight : 0
                                    visible: placeLine.shown || entry.positional
                                    ReadableText {
                                        id: placeLine
                                        width: parent.width
                                        objectName: "savedSystemPlace"
                                        readonly property bool shown: (!card.compact || card.sharedTitle) && card.placeLineText.length > 0
                                        reachable: navigationAllowed && visible && shown && !entry.held
                                        opacity: shown ? 1 : 0
                                        // One line (r2 B1): a break in an imported place is a space.
                                        // Cut, or whole and wrapping on a shared title (r3 S1).
                                        text: Util.oneLine(card.placeLineText)
                                        wrapMode: card.sharedTitle ? Text.Wrap : Text.NoWrap
                                        maximumLineCount: card.sharedTitle ? undefined : 1
                                        font.family: Theme.sans
                                        font.pixelSize: Theme.fontSize(13)
                                        color: Theme.textSecondary
                                        elide: card.sharedTitle ? Text.ElideNone : Text.ElideRight
                                    }
                                }

                                // The key and when last heard; compact does not draw it
                                // either (the title's description reads it).
                                Item {
                                    width: parent.width
                                    // Its line's height, not the implicitHeight getter (r6 J6).
                                    height: metaLine.shown ? metaLine.height : 0
                                    visible: metaLine.shown || entry.positional
                                    ReadableText {
                                        id: metaLine
                                        width: parent.width
                                        objectName: "savedSystemMeta"
                                        readonly property bool shown: !card.compact
                                        reachable: navigationAllowed && visible && shown && !entry.held
                                        opacity: shown ? 1 : 0
                                        text: Util.oneLine(card.metaText)
                                        maximumLineCount: 1
                                        font.family: Theme.sans
                                        font.pixelSize: Theme.fontSize(13)
                                        color: Theme.textSecondary
                                        elide: Text.ElideRight
                                    }
                                }
                            }

                            // A shared title's supporting line as it wraps, unfitted, for that
                            // line's height (r5 H3). Never shown; empty for other cards. No
                            // height is set: its height is its wrapped text's.
                            Text {
                                id: sourceWrapProbe
                                objectName: "savedSystemSourceProbe"
                                visible: false
                                width: sourceLine.width
                                text: card.sharedTitle ? sourceLine.text : ""
                                textFormat: Text.PlainText
                                wrapMode: Text.Wrap
                                font: sourceLine.font
                            }
                            ReadableText {
                                id: refreshHintText
                                objectName: "savedSystemRefreshHint"
                                readonly property bool shown: card.refreshHint
                                reachable: navigationAllowed && visible && shown && !entry.held
                                x: Theme.cardPadding
                                y: card.hintTop
                                width: parent.width - 2 * Theme.cardPadding
                                visible: shown || entry.positional
                                opacity: shown ? 1 : 0
                                text: qsTr("Import this site again from RadioReference to enable site grouping")
                                wrapMode: Text.Wrap
                                color: Theme.textSecondary
                                font.pixelSize: Theme.fontSize(12)
                            }
                            OutlineButton {
                                id: siteButton
                                objectName: "homeSiteChooserButton"
                                // Issue #901: drawn only while the title keeps its minimum
                                // beside it, in either view; the supporting line then leads
                                // with the count and More offers Sites.
                                readonly property bool shown: card.hasSites && card.actionPlan.siteDrawn
                                // Says its label too ("2 sites"), which a screen reader otherwise never hears.
                                // B11: unnamed while covered or hidden (the button's own gate), as while held.
                                accessibleName: entry.held || !shown ? "" : Util.fill(qsTr("Choose sites for %1, %2"), [card.name, text])
                                Accessible.focusable: navigationAllowed && visible && shown && !entry.held
                                Accessible.ignored: !navigationAllowed || !visible || !shown || entry.held
                                width: card.actionPlan.siteWidth
                                x: card.actionPlan.siteX
                                y: card.rowPlan.siteY
                                text: card.siteCountText
                                visible: shown || entry.positional
                                enabled: shown
                                opacity: shown ? 1 : 0
                                onActiveFocusChanged: entry.notePartGone(siteButton)
                                onClicked: screen.chooseCardSites(entry.leadUid)
                            }
                            PlayCircle {
                                id: play
                                readonly property bool shown: card.playShown
                                accessibleName: entry.held || !shown ? "" : entry.sourceType === "file" ? qsTr("Play %1").arg(card.name) : qsTr("Listen to %1").arg(card.name)
                                Accessible.focusable: navigationAllowed && visible && shown && !entry.held
                                Accessible.ignored: !navigationAllowed || !visible || !shown || entry.held
                                objectName: "savedSystemPlay"
                                visible: shown || entry.positional
                                opacity: !shown ? 0 : enabled ? 1 : 0.5
                                x: card.actionPlan.playX
                                y: card.rowPlan.playY
                                enabled: shown && !decoderHost.transitioning
                                onActiveFocusChanged: entry.notePartGone(play)
                                onClicked: screen.playCard(entry.playUid)
                            }

                            IconButton {
                                id: manageButton
                                objectName: "savedSystemManageButton"
                                icon: "more"
                                accessibleName: entry.held ? "" : qsTr("More options for %1").arg(card.name)
                                Accessible.focusable: navigationAllowed && visible && !entry.held
                                Accessible.ignored: !navigationAllowed || !visible || entry.held
                                x: card.actionPlan.moreX
                                y: card.rowPlan.moreY
                                onClicked: screen.manageCard(entry.leadUid, card.name, entry.rrLinked, card.hasSites, entry.playUid)
                            }
                            // Long-press manages the card: the design keeps card faces clean,
                            // so destructive actions hide behind the press.
                            GatedTapHandler {
                                hoverable: false
                                acceptedButtons: Qt.LeftButton
                                enabled: !entry.parked
                                onAllowedLongPress: screen.manageCard(entry.leadUid, card.name, entry.rrLinked, card.hasSites, entry.playUid)
                            }
                        }
                    }
                    SavedSystemEntry {}
                }
            }

            ConfigEntriesSection {
                id: configSection
                width: parent.width
                current: screen.section === "systems"
                query: savedSystemCards.query
                onPlay: function (entryId) {
                    screen.playConfigEntry(entryId);
                }
            }

            Column {
                id: listenScanListsSection

                objectName: "listenScanListsSection"
                readonly property bool shown: screen.section === "scanLists"
                visible: shown
                enabled: shown
                width: parent.width
                height: shown ? implicitHeight : 0
                spacing: Theme.gap

                Column {
                    width: parent.width
                    spacing: 6
                    DashedActionButton {
                        objectName: "addScanListButton"
                        width: parent.width
                        text: qsTr("+ Add a scan list")
                        onClicked: screen.addScanList()
                    }
                    // With no list yet, what one is for.
                    ReadableText {
                        objectName: "scanListsEmptyHint"
                        width: parent.width
                        visible: scanLists.count === 0
                        text: qsTr("A scan list steps through saved systems and frequencies one at a time.")
                        wrapMode: Text.Wrap
                        color: Theme.textSecondary
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                    }
                }

                // WP-S1: same play/edit gestures as saved systems.
                Repeater {
                    id: scanListCards
                    objectName: "scanListCardsRepeater"
                    model: scanLists
                    onItemRemoved: function (index, item) {
                        screen.noteListCardRemoved(item);
                    }
                    ScanListCard {
                        required property int index
                        required uid
                        required property string name
                        required property var entries
                        required property string targetSource
                        required property var targetsCsvPath
                        required isDraft
                        width: content.width
                        compact: screen.compactView
                        listName: name
                        entryCount: {
                            var changed = importedFiles.revision;
                            return scanLists.entryCount({targetSource: targetSource, entries: entries, targetsCsvPath: targetsCsvPath || ""});
                        }
                        onPlay: screen.playScanList(index)
                        onEdit: scanMenu.openFor(index)
                    }
                }
            }

            // Issue #646: Signal search first, then Explore the band.
            Column {
                id: listenExploreSection

                objectName: "listenExploreSection"
                readonly property bool shown: screen.section === "explore"
                visible: shown
                enabled: shown
                width: parent.width
                height: shown ? implicitHeight : 0
                spacing: Theme.gap

                // Issue #801 D5: the button fills the row; its More holds Pin to Listen.
                Item {
                    width: parent.width
                    height: searchButton.height

                    OutlineButton {
                        id: searchButton
                        objectName: "homeSignalSearch"
                        width: searchMore.x - 8
                        text: qsTr("Signal search")
                        accessibleName: qsTr("Signal search across frequency ranges")
                        onClicked: screen.signalSearch()
                    }
                    IconButton {
                        id: searchMore
                        objectName: "signalSearchManageButton"
                        icon: "more"
                        accessibleName: qsTr("More options for Signal search")
                        anchors.right: parent.right
                        // On the column of the Explore card's More just below, the
                        // axis every card's More shares.
                        anchors.rightMargin: exploreCard.width - exploreMore.x - exploreMore.width
                        anchors.verticalCenter: parent.verticalCenter
                        onClicked: searchMenu.openFor()
                    }
                }

                // Deliberately not a system card: there is nothing saved here, nothing
                // named, and nothing to come back to. It is a door, so it carries a
                // chevron rather than a play button, and its meta line states what the
                // tap will actually do so that starting is never a surprise.
                UiPanel {
                    id: exploreCard

                    objectName: "exploreCard"
                    width: content.width
                    height: Math.max(96, exploreLabels.implicitHeight + 2 * Theme.cardPadding)

                    readonly property string sourceLabel: screen.exploreSource === "rtltcp" ? qsTr("RTL-TCP") : screen.exploreSource === "airspy" ? qsTr("Airspy") : qsTr("USB dongle")
                    readonly property bool configured: screen.exploreReady

                    // The whole card is the tap target, More's spot aside (More takes
                    // its own press). Long-press manages the card, as a system card's does.
                    GatedTapHandler {
                        id: faceTap
                        enabled: exploreFace.enabled
                        onAllowedTap: exploreFace.activate()
                        onAllowedLongPress: exploreMenu.openFor()
                    }
                    Rectangle {
                        anchors.fill: parent
                        anchors.margins: 1
                        radius: Theme.radiusPanel - 1
                        color: faceTap.pressed ? Qt.alpha(Theme.cyan, 0.08) : "transparent"

                        Behavior on color {
                            ColorAnimation {
                                duration: 120
                            }
                        }
                    }

                    // B3: the card's face is the button that starts Explore, beside
                    // More rather than around it: it stops short of More's column, so
                    // its focus ring and its bounds leave More out, and a key pressed
                    // on More never reaches it. Its name carries both lines, which
                    // read nothing on their own, so nothing is said twice.
                    Item {
                        id: exploreFace
                        // Issue #902: its reach for the keyboard (PressGate).
                        readonly property bool inReach: Navigation.allows(exploreFace) && exploreFace.visible

                        objectName: "exploreStart"
                        width: exploreMore.x
                        height: parent.height
                        enabled: !decoderHost.transitioning
                        readonly property bool navigationAllowed: Navigation.allows(exploreFace)
                        // Held while focused, and the gate read first: see OutlineButton.
                        activeFocusOnTab: (navigationAllowed && enabled && visible) || activeFocus
                        Accessible.role: Accessible.Button
                        // No name while out of the tree, as ReadableText: a frequency
                        // changed in Explore's setup, Home hidden, renames nothing.
                        Accessible.name: !navigationAllowed || !visible ? "" : exploreCard.configured ? Util.fill(qsTr("Explore the band, start on %1 from %2 MHz"), [exploreCard.sourceLabel, prefs.exploreFreqMhz]) : qsTr("Explore the band, set up a radio to tune around and find what is on the air")
                        Accessible.focusable: navigationAllowed && visible
                        Accessible.ignored: !navigationAllowed || !visible
                        Accessible.onPressAction: activate()
                        // Nothing remembered means nothing to start from, so the first
                        // press asks rather than guessing at a radio and a frequency.
                        function activate() {
                            if (!enabled || !Navigation.allows(exploreFace) || !exploreFace.visible)
                                return;
                            if (exploreCard.configured)
                                screen.explore();
                            else
                                screen.exploreSetup();
                        }
                        Keys.onPressed: function (event) {
                            if (Navigation.activationPress(event, Window.activeFocusItem))
                                activate();
                        }
                        Keys.onReleased: function (event) {
                            Navigation.activationRelease(event);
                        }
                        FocusFrame {
                            radius: Theme.radiusPanel + 2
                        }

                        Column {
                            id: exploreLabels
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.leftMargin: Theme.cardPadding
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 4

                            Text {
                                objectName: "exploreTitle"
                                width: parent.width
                                Accessible.ignored: true
                                text: qsTr("Explore the band")
                                font.family: Theme.sans
                                font.pixelSize: Theme.fontSize(17)
                                font.weight: Font.Bold
                                color: Theme.textPrimary
                                elide: Text.ElideRight
                            }

                            Text {
                                width: parent.width
                                objectName: "homeExploreSubtitle"
                                Accessible.ignored: true
                                text: exploreCard.configured ? Util.fill(qsTr("%1 · from %2 MHz"), [exploreCard.sourceLabel, prefs.exploreFreqMhz]) : qsTr("Tune around and find what is on the air")
                                font.family: exploreCard.configured ? Theme.mono : Theme.sans
                                font.pixelSize: Theme.fontSize(exploreCard.configured ? 12 : 13)
                                color: Theme.textSubdued
                                // Two lines before it elides, so the frequency a tap
                                // starts on stays whole at large text; the card grows
                                // with the labels.
                                wrapMode: Text.Wrap
                                maximumLineCount: 2
                                elide: Text.ElideRight
                            }
                        }
                    }

                    // In More's column, under More: drawn, not read (the face's name
                    // says where a tap goes), and inside the card's tap target.
                    Caret {
                        id: exploreCaret

                        anchors.right: parent.right
                        anchors.rightMargin: Theme.cardPadding + 6
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: Theme.cardPadding
                        // Larger than the default: at the size a filter pill uses it
                        // reads as a speck against a full-width card, and this is the
                        // only thing saying the card goes somewhere.
                        width: 13
                        height: 9
                        // Points down at rotation 0; a quarter turn anticlockwise reads
                        // as forward navigation.
                        rotation: -90
                        color: Theme.cyan
                    }

                    // Issue #801 D5: a menu, as a system card's More opens: Edit
                    // connection and Pin to Listen. It never starts Explore.
                    IconButton {
                        id: exploreMore
                        objectName: "exploreManageButton"
                        icon: "more"
                        accessibleName: qsTr("More options for Explore")
                        anchors.right: parent.right
                        // Match the axis of the 52 px play circles on the cards.
                        anchors.rightMargin: Theme.cardPadding + 2
                        anchors.top: parent.top
                        onClicked: exploreMenu.openFor()
                        z: 2
                    }
                }
            }
        }
    }

    // Once cards pass under the pinned header or the Pinned strip, a hairline
    // marks where they go, as the bottom navigation's top edge does. Under the
    // fixed Listen tabs their own hairline does, so there is one line only;
    // with the tabs in the body, this one stands aside while theirs passes
    // the edge.
    function bodyTabsLineAtEdge() {
        var line = content.y + bodyTabsSlot.y + bodyTabsSlot.height - 1 - scrollBody.contentY;
        return line > -1 && line < 1;
    }
    Rectangle {
        objectName: "listenScrollDivider"
        visible: screen.fixedTitle && !screen.tabsFixed && scrollBody.contentY > scrollBody.originY + 0.5
            && !screen.bodyTabsLineAtEdge()
        y: scrollBody.y - 1
        width: screen.supportingPane ? screen.columnX + screen.columnWidth : screen.width
        height: 1
        color: Theme.divider
    }

    ActionMenu {
        id: addSystemMenu
        objectName: "addSystemMenu"
        title: qsTr("Add a system")
        actions: [
            {text: qsTr("Set up manually"), objectName: "addSystemManual"},
            {text: qsTr("Import from RadioReference"), objectName: "addSystemImport"}
        ]
        onTriggered: function (index) {
            if (index === 0)
                screen.addSystem();
            else
                screen.importSystem();
        }
    }

    // Resolve by uid when acting: rows can move while a menu is open.
    ActionMenu {
        id: manageMenu
        objectName: "savedSystemManageSheet"
        title: systemName
        property string systemUid: ""
        property string playUid: ""
        property string systemName: ""

        // @a rrLinked: the card's systems come from RadioReference (a site, or
        // a place) and RadioReference is built in, so Update from RadioReference
        // is offered (hidden where it cannot work). While an update
        // runs it is disabled and says why (the progress line under Systems
        // says how far), and it enables in place when that update ends.
        // Issue #901: @a hasSites offers Sites for a group of one site too,
        // whose card can leave its site button out (Compact view).
        function openFor(row, name, rrLinked, hasSites, playUid) {
            var system = savedSystems.get(row);
            systemUid = system.uid;
            manageMenu.playUid = playUid || "";
            systemName = name;
            var several = savedSystems.siblingRows(row).length > 1;
            var items = [];
            // Issue #940: beside the card's play, a start that records the
            // receiver's I/Q until listening stops (the site the card plays).
            var record = manageMenu.playUid.length > 0 && typeof screen.captureAction === "function"
                ? screen.captureAction(manageMenu.playUid) : null;
            if (record)
                items.push({text: qsTr("Start and record I/Q"), key: "record", objectName: "recordSavedSystemButton",
                    enabled: function () {
                        var now = screen.captureAction(manageMenu.playUid);
                        return !!now && now.refusal.length === 0;
                    },
                    description: function () {
                        var now = screen.captureAction(manageMenu.playUid);
                        return !now ? "" : now.refusal.length > 0 ? now.refusal : now.description;
                    }});
            items.push({text: qsTr("Edit"), key: "edit", objectName: "editSavedSystemButton"});
            if (hasSites === true || several)
                items.push({text: qsTr("Sites"), key: "sites", objectName: "sitesSavedSystemButton"});
            // A card of one site switches its receiver here; one of several
            // does it per site, in Sites.
            if (!several && ["usb", "rtltcp", "airspy"].indexOf(system.sourceType) >= 0)
                items.push({text: qsTr("Receiver…"), key: "receiver", objectName: "receiverSavedSystemButton"});
            // #962: more sites of this card's system, from RadioReference.
            if (screen.addSitesOffered(row))
                items.push({text: qsTr("Add sites…"), key: "addSites", objectName: "addSitesSavedSystemButton",
                    enabled: function () {
                        return !rrPlaces.updating && !radioReference.busy;
                    },
                    description: function () {
                        return rrPlaces.updating ? qsTr("Available when the running update ends") : "";
                    }});
            items.push(screen.pinAction("system", systemUid, "pinSavedSystemButton"));
            if (rrLinked === true && radioReference.available)
                items.push({text: qsTr("Update from RadioReference"), key: "rrUpdate", objectName: "updateSavedSystemButton",
                    enabled: function () {
                        return !rrPlaces.updating;
                    },
                    description: function () {
                        return rrPlaces.updating ? qsTr("Available when the running update ends") : "";
                    }});
            items.push({text: qsTr("Remove…"), key: "remove", destructive: true, objectName: "removeSavedSystemButton"});
            actions = items;
            open();
        }
        onTriggered: function (index) {
            var row = savedSystems.rowForUid(systemUid);
            if (row < 0)
                return;
            var key = actions[index].key;
            if (key === "record")
                screen.recordSystem(playUid);
            else if (key === "edit")
                screen.editCard(row, playUid);
            else if (key === "receiver")
                receiverSheet.openForSite(systemUid, null);
            else if (key === "sites")
                screen.chooseSites(row);
            else if (key === "addSites")
                screen.addSites(row);
            else if (key === "pin")
                screen.togglePin("system", systemUid, actions[index].pinned);
            else if (key === "rrUpdate")
                savedControls.updateFromRadioReference(screen.rowsOf(systemUid).map(function (member) {
                    return savedSystems.get(member).uid;
                }));
            else if (key === "remove")
                removeSystem.openFor(row);
            // Any other key does nothing; it used to fall through to Remove.
        }
    }

    ActionMenu {
        id: scanMenu
        objectName: "scanListManageSheet"
        property string listUid: ""
        // Issue #697: a ready list can start with the other ready lists, so
        // the choice is offered only where there is one to make.
        function canScanWithOthers(list) {
            if (list.isDraft)
                return false;
            for (var i = 0; i < scanLists.count; ++i) {
                var other = scanLists.get(i);
                if (other.uid !== list.uid && !other.isDraft)
                    return true;
            }
            return false;
        }
        function openFor(row) {
            var list = scanLists.get(row);
            listUid = list.uid;
            title = list.name;
            var items = [{text: qsTr("Edit"), key: "edit", objectName: "editScanListButton"}];
            if (canScanWithOthers(list))
                items.push({text: qsTr("Scan with other lists…"), key: "together", objectName: "scanWithOtherListsButton"});
            items.push(screen.pinAction("scan", listUid, "pinScanListButton"));
            items.push({text: qsTr("Remove…"), key: "remove", destructive: true, objectName: "removeScanListButton"});
            actions = items;
            open();
        }
        onTriggered: function (index) {
            var row = scanLists.rowForUid(listUid);
            if (row < 0)
                return;
            var key = actions[index].key;
            if (key === "edit")
                screen.editScanList(row);
            else if (key === "together")
                scanTogether.openFor(row);
            else if (key === "pin")
                screen.togglePin("scan", listUid, actions[index].pinned);
            else if (key === "remove")
                removeScanList.openFor(row);
        }
    }

    ActionMenu {
        id: exploreMenu
        objectName: "exploreManageSheet"
        title: qsTr("Explore")
        function openFor() {
            actions = [{text: qsTr("Edit connection"), key: "edit", objectName: "editExploreConnectionButton"},
                screen.pinAction("explore", "", "pinExploreButton")];
            open();
        }
        onTriggered: function (index) {
            var key = actions[index].key;
            if (key === "edit")
                screen.exploreSetup();
            else if (key === "pin")
                screen.togglePin("explore", "", actions[index].pinned);
        }
    }

    ActionMenu {
        id: searchMenu
        objectName: "signalSearchManageSheet"
        title: qsTr("Signal search")
        function openFor() {
            actions = [screen.pinAction("search", "", "pinSignalSearchButton")];
            open();
        }
        onTriggered: function (index) {
            if (actions[index].key === "pin")
                screen.togglePin("search", "", actions[index].pinned);
        }
    }

    // Listen's Receiver row: the kinds, the one in force checked, and the
    // sheet a kind that is not complete yet (or a damaged choice) opens.
    ChoiceSheet {
        id: receiverChoices
        objectName: "listenReceiverChoices"
        choiceObjectNamePrefix: "listenReceiverChoice"
    }
    // Also a one-site card's More, Receiver… (the site's own receiver).
    ReceiverSheet {
        id: receiverSheet
        objectName: "listenReceiverSheet"
    }

    // Sort: the order choices, the one shown checked.
    ChoiceSheet {
        id: sortSheet
        objectName: "systemsSortSheet"
        choiceObjectNamePrefix: "systemsSortChoice"
    }

    PinnedSheet {
        id: pinnedSheet
        onStartRequested: function (kind, uid) {
            screen.startPin(kind, uid);
        }
    }

    ScanTogetherSheet {
        id: scanTogether
        onStartRequested: function (primaryUid, companionUids) {
            var row = scanLists.rowForUid(primaryUid);
            if (row >= 0)
                screen.playScanLists(row, companionUids);
        }
    }

    ConfirmDialog {
        id: removeScanList
        objectName: "removeScanListConfirm"
        property string listUid: ""
        // The list that the question is about, as the library had it; undefined on the window's own lists.
        property var openedRecord: undefined
        destructive: true
        confirmText: qsTr("Remove list")
        message: qsTr("This deletes the scan list and its settings. Imported files stay in the library.")
        function openFor(row) {
            ask(row);
            open();
        }
        function ask(row) {
            var list = scanLists.get(row);
            listUid = list.uid;
            openedRecord = list.opened;
            title = qsTr("Remove %1?").arg(list.name);
        }
        onConfirmed: {
            var uid = listUid;
            var row = scanLists.rowForUid(uid);
            listUid = "";
            if ((row >= 0 || openedRecord !== undefined) && !scanLists.remove(row, openedRecord)) {
                var said = scanLists.lastSave();
                if (said.reason === "clash" && scanLists.rowForUid(uid) >= 0) {
                    ask(scanLists.rowForUid(uid));
                    askAgain(said.text);
                    return;
                }
                scanListRemovalError.said = said;
                scanListRemovalError.open();
            }
        }
        onCancelled: listUid = ""
    }
    ConfirmDialog {
        id: scanListRemovalError
        objectName: "scanListRemovalError"
        property var said: ({})
        title: said.uncertain === true ? qsTr("Scan list may be removed") : qsTr("Scan list removal failed")
        message: Util.saveText(said, qsTr("Could not remove the scan list."))
        confirmText: qsTr("OK")
        showCancel: false
    }

    ConfirmDialog {
        id: removeSystem
        objectName: "removeSystemConfirm"

        property string systemUid: ""
        // The scan lists that the question named: it is asked again when the system goes from others.
        property var agreedLists: []
        // The system that the question is about, as the library had it; undefined on the window's own lists.
        property var openedRecord: undefined
        destructive: true

        function openFor(row) {
            if (row < 0)
                return;
            ask(row);
            open();
        }
        function ask(row) {
            agreedLists = [];
            var system = savedSystems.get(row);
            systemUid = system.uid;
            openedRecord = system.opened;
            var grouped = savedSystems.siblingRows(row).length > 1;
            title = grouped
                ? Util.fill(qsTr("Remove site %1 of %2?"), [savedSystems.siteLabel(system.uid), savedSystems.siteGroupTitle(row)])
                : qsTr("Remove %1?").arg(system.name);
            message = grouped
                ? qsTr("This deletes the saved site and its settings. Other sites remain. Imported files stay in the library.")
                : qsTr("This deletes the saved system and its settings. Imported files stay in the library.");
            confirmText = grouped ? qsTr("Remove site") : qsTr("Remove system");
        }
        onConfirmed: {
            var uid = systemUid;
            var row = savedSystems.rowForUid(uid);
            systemUid = "";
            // Named before the removal is tried: a removal that cannot be
            // saved keeps the system, and the notice says which one.
            var system = savedSystems.get(row);
            var grouped = row >= 0 && savedSystems.siblingRows(row).length > 1;
            var label = grouped ? savedSystems.siteLabel(system.uid) : "";
            var groupTitle = grouped ? savedSystems.siteGroupTitle(row) : "";
            if ((row < 0 && openedRecord === undefined) || savedSystems.remove(row, agreedLists, openedRecord))
                return;
            var said = savedSystems.lastSave();
            if (said.users !== undefined && said.users.length > 0) {
                agreedLists = said.users.map(function (list) { return list.uid; });
                systemUid = uid;
                askAgain(Util.neededText(said));
                return;
            }
            if (said.reason === "clash" && savedSystems.rowForUid(uid) >= 0) {
                ask(savedSystems.rowForUid(uid));
                askAgain(said.text);
                return;
            }
            systemRemovalError.openFor(system, grouped, label, groupTitle, said);
        }
        onCancelled: systemUid = ""
    }
    LeftOutSheet {
        id: leftOutSheet
    }
    ConfirmDialog {
        id: systemRemovalError
        objectName: "systemRemovalError"
        confirmText: qsTr("OK")
        showCancel: false
        function openFor(system, grouped, label, groupTitle, said) {
            title = said.uncertain === true ? (grouped ? qsTr("Site may be removed") : qsTr("System may be removed"))
                : grouped ? qsTr("Site removal failed") : qsTr("System removal failed");
            message = Util.saveText(said, grouped
                ? Util.fill(qsTr("Could not remove site %1 of %2. It is still saved. Try again."), [label, groupTitle])
                : qsTr("Could not remove %1. It is still saved. Try again.").arg(system.name));
            open();
        }
    }

    UiPanel {
        visible: screen.supportingPane
        enabled: !screen.managementSheetOpen
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        anchors.margins: Theme.screenPadding
        width: 280
        PointerBarrier {}
        ReadableText {
            heading: true
            id: recentTitle
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: Theme.cardPadding
            text: qsTr("Recent activity")
            color: Theme.textPrimary
            wrapMode: Text.Wrap
            font.pixelSize: Theme.fontSize(20)
        }
        ListView {
            id: recentList
            Component.onCompleted: Desktop.scrollBar(recentList)
            objectName: "homeRecentList"
            anchors.top: recentTitle.bottom
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.topMargin: 12
            clip: true
            // Set by recentPlace below, only while the list is visible (issue #782).
            model: null
            delegate: CallRow {
                // The row's identity, for recentPlace.
                readonly property var rowUid: model.uid
                width: recentList.width
                compact: screen.compactView
                name: model.name
                metaText: model.systemName
                rightText: model.timeText
                enc: model.enc
                emergency: model.emergency
                hasRecording: model.hasRecording
                // Issue #909: the call a History playlist is on.
                playback: Util.playlistMark(decoderHost, model.uid)
                interactive: true
                onActivated: recentDetail.open(callHistory.recordFor(model.uid))
            }
            ReadableText {
                objectName: "homeRecentEmpty"
                anchors.centerIn: parent
                width: parent.width - 32
                // The store's count, not the view's: the view holds no rows while hidden.
                visible: callHistory.count === 0
                text: qsTr("Received activity will appear here.")
                wrapMode: Text.Wrap
                color: Theme.textSecondary
                font.pixelSize: Theme.fontSize(14)
            }
        }
        // Hidden, the list holds no rows (issue #782): a session runs on the
        // monitor with this screen under it, and every row built for a call
        // landing there is announced to accessibility clients as hidden.
        // Shown again, it lists the calls as they are then, and a reader who
        // had scrolled down is back on the same row.
        KeepPlace {
            id: recentPlace
            list: recentList
            model: callHistory
            keyOf: function (row) {
                return row.rowUid;
            }
            rowOf: function (uid) {
                return callHistory.rowForUid(uid);
            }
        }
    }
    // Issue #901 (D11): a change of density puts Recent activity back at the
    // newest call; hidden, it comes back there rather than at the place it
    // held. Deferred, as History's filter change is: the rows take their new
    // height first. A timer the screen owns, so nothing runs after it closes.
    // The rows are laid out at their new height before the view is placed, as
    // the Monitor and History do, so the start it finds is the new layout's.
    onCompactViewChanged: {
        recentPlace.forget();
        recentToStart.restart();
        // D8: every card holds or shows parts in place, which Android's copy
        // of the tree does not learn of (refreshSystemsTree()).
        if (savedSystemCards.screenReaderActive) {
            systemsTreeOwed = true;
            refreshSystemsTreeLater();
        }
        resetListenPlaces();
    }
    Timer {
        id: recentToStart
        interval: 0
        onTriggered: {
            recentList.forceLayout();
            recentList.positionViewAtBeginning();
        }
    }
    // Issue #901 (D11): every Listen tab (Systems, Scan lists, Explore) opens
    // at the top after a change of density, the one shown at once (once its
    // cards have their new height), hidden or not. The reset is owed from the
    // change itself (listenResetPending) until the timer applies it, so a tab
    // chosen in between saves no place for the tab it leaves (r2 E3).
    property bool listenResetPending: false
    function resetListenPlaces() {
        delete sectionScroll.systems;
        delete sectionScroll.scanLists;
        delete sectionScroll.explore;
        listenResetPending = true;
        listenToStart.restart();
    }
    Timer {
        id: listenToStart
        interval: 0
        onTriggered: {
            screen.listenResetPending = false;
            if (screen.restorePending)
                return;
            placeChase.active = false;
            scrollBody.cancelFlick();
            content.forceLayout();
            scrollBody.contentY = scrollBody.originY;
            screen.sectionScroll[screen.section] = scrollBody.originY;
        }
    }
    HistoryDetailSheet {
        id: recentDetail
        objectName: "homeRecentDetailSheet"
        onShowOnMapRequested: function (record) {
            screen.showOnMap(record, recentDetail);
        }
    }
}
