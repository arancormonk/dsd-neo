// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import DsdNeo 1.0
import "Util.js" as Util

ModalSheet {
    id: sheet
    objectName: "siteChooserSheet"
    accessibleName: qsTr("Choose a site")
    property string groupUid: ""
    property string currentSiteUid: ""
    property int sessionState: decoderHost.sessionState
    // The fix every distance here is measured from: GPS roaming's own while
    // it supplies one (#786, `live`), else the one last saved; null with
    // neither.
    readonly property var activeFix: {
        var roaming = siteRoaming.fix;
        if (roaming && roaming.lat !== undefined)
            return {lat: roaming.lat, lon: roaming.lon, accuracyM: roaming.accuracyM, live: true};
        if (prefs.lastFixAt > 0)
            return {lat: prefs.lastLat, lon: prefs.lastLon, accuracyM: prefs.lastAccuracyM, live: false};
        return null;
    }
    readonly property bool liveFix: activeFix !== null && activeFix.live
    // The group's sites in row order, each {row, uid, avoid, distance} with
    // its distance from the fix measured once here (-1 without a fix or a
    // position); every binding below reads it from here.
    readonly property var measured: {
        void revision;
        return measure();
    }
    // The order the sites are shown in, by uid: nearest first while a fix
    // is there (open sites first, measured before the rest). While GPS
    // roaming supplies fixes (#786) it stays as it was when the sheet opened
    // or Use my location answered, and only each row's distance moves: the
    // rows are made once per uid, so a fix rebuilds none of them and the
    // keyboard and a screen reader stay on the control they are on. A site
    // added or gone takes the new order.
    property var order: []
    // Whether `order` was ranked from a fix. One taken with none (the sheet
    // opened before any fix) is ranked once when the first fix comes, then
    // kept like any other: nothing was in order to keep yet.
    property bool orderRanked: false
    readonly property var liveOrder: ranked(measured).map(function (entry) { return entry.uid; })
    // Reads the fix itself: `liveFix` may not have caught up with it yet
    // when this runs.
    onLiveOrderChanged: {
        var live = activeFix !== null && activeFix.live;
        if (!live || !orderRanked || !sameSites(order, liveOrder))
            takeOrder();
    }
    // The sites in the order shown, each with its distance now.
    readonly property var rowModel: {
        var byUid = {};
        for (var entry of measured)
            byUid[entry.uid] = entry;
        return order.filter(function (uid) { return byUid[uid] !== undefined; }).map(function (uid) { return byUid[uid]; });
    }
    readonly property var rows: rowModel.map(function (entry) { return entry.row; })
    property int revision: 0
    property double locationId: 0
    property bool locationUpdated: false
    SiteInteractionGuard {
        id: interactionGuard
        onInteraction: sheet.userAction()
    }
    property string notice: ""
    // Issue #801 B7: the site whose avoid change could not be saved, and the
    // change asked for, so its row says so. Kept here, not on the row: a
    // change can rebuild the rows.
    property string avoidFailedUid: ""
    property string avoidFailure: ""
    // It has no row to say so: the systems could not be read after the save, or another program removed it.
    readonly property bool avoidLost: avoidFailedUid.length > 0 && !rowModel.some(function (entry) { return entry.uid === avoidFailedUid; })
    readonly property int groupRow: {
        void revision;
        return savedSystems.rowForUid(groupUid);
    }
    // The nearest open, measured site, whatever the order shown.
    readonly property var nearestEntry: {
        var best = null;
        for (var entry of measured) {
            if (!entry.avoid && entry.distance >= 0 && (best === null || closer(entry, best) < 0))
                best = entry;
        }
        return best;
    }
    readonly property int nearest: nearestEntry ? nearestEntry.row : -1
    readonly property var nearestSite: {
        void revision;
        return savedSystems.get(nearest);
    }
    // The nearest site as the rows name it: with its receiver where the card
    // holds its name twice.
    readonly property string nearestName: {
        void revision;
        return nearestSite.uid ? savedSystems.siteLabel(nearestSite.uid) : "";
    }
    readonly property real nearestDistance: nearestEntry ? nearestEntry.distance : -1
    readonly property bool listeningToNearest: sessionState === 2 && !!nearestSite.uid && nearestSite.uid === currentSiteUid
    readonly property string accuracyText: accuracyFor(activeFix ? activeFix.accuracyM : 0)
    // What a screen reader hears of it: while GPS roaming moves it with each
    // fix, only a step to another band (10, 25, 50, 100, 250, 500 m, then
    // whole km), so a focused line is not read out again on every fix.
    readonly property string spokenAccuracy: liveFix ? accuracyFor(accuracyBand(activeFix.accuracyM)) : accuracyText
    function accuracyBand(meters) {
        if (!isFinite(meters) || meters <= 0)
            return 0;
        for (var band of [10, 25, 50, 100, 250, 500, 1000]) {
            if (meters <= band)
                return band;
        }
        return Math.ceil(meters / 1000) * 1000;
    }
    function accuracyFor(meters) {
        if (!activeFix || !isFinite(meters) || meters <= 0)
            return "";
        if (prefs.metricUnits && meters < 1000)
            return qsTr("Location accuracy: about %1\u00a0m").arg(Math.ceil(meters));
        if (!prefs.metricUnits && meters < 1609.344)
            return qsTr("Location accuracy: about %1\u00a0ft").arg(Math.ceil(meters / 0.3048));
        return qsTr("Location accuracy: about %1").arg(Util.fmtDistanceKm(meters / 1000, prefs.metricUnits).replace(" ", "\u00a0"));
    }
    readonly property bool uncertainNearest: {
        if (nearest < 0 || !activeFix || !(activeFix.accuracyM > 0))
            return false;
        for (var entry of measured) {
            if (entry.row === nearest || entry.avoid)
                continue;
            if (entry.distance >= 0 && entry.distance - nearestDistance <= 2 * activeFix.accuracyM / 1000)
                return true;
        }
        return false;
    }
    // #786 GPS roaming, as this sheet shows it. Roaming follows one session
    // (siteRoaming says which); this card is that session's system when the
    // site it runs is one of these. It moves only between sites saved on one
    // receiver: the running session's, else the one holding the most of this
    // card's sites (siteRoaming.roamingSites()).
    readonly property var roamingSites: {
        void revision;
        void sessionState;
        void siteRoaming.state;
        void siteRoaming.reason;
        void siteRoaming.currentUid;
        return groupRow >= 0 ? siteRoaming.roamingSites(groupRow) : ({count: 0, rows: []});
    }
    readonly property int roamableCount: roamingSites.count || 0
    // How many receivers this card's sites are saved on.
    readonly property int receiverCount: {
        void revision;
        return rows.reduce(function (seen, row) {
            var receiver = savedSystems.receiverIdentity(row);
            return seen.indexOf(receiver) < 0 ? seen.concat([receiver]) : seen;
        }, []).length;
    }
    // Roaming also needs the extra options in Settings to be empty.
    readonly property bool globalExtraArgs: String(prefs.extraArgs || "").trim().length > 0
    // Why roaming cannot be switched on for this card; empty when it can. The
    // extra-options sentence is the executor's own (its GlobalExtraArgs reason).
    readonly property string roamingBlockedReason: globalExtraArgs ? siteRoaming.globalExtraArgsText
        : roamableCount >= 2 ? "" : fewSitesReason
    readonly property string fewSitesReason: receiverCount > 1
        ? qsTr("Needs two or more sites saved on one receiver that GPS roaming can use: trunking on, a receiver it can tune, and no extra options.")
        : qsTr("Needs two or more sites in this system that GPS roaming can use: trunking on, a receiver it can tune, and no extra options.")
    // Why the running session of this card cannot roam, said whatever the
    // switch's state: its site's receiver was changed while it runs (for the
    // rest of that session), or its receiver holds too few sites.
    readonly property string roamingSessionReason: !roamingSites.session ? ""
        : roamingSites.receiverEdited ? qsTr("The receiver of the site you are listening to changed. GPS roaming stays off for the rest of this session.")
        : roamableCount < 2 ? fewSitesReason : ""
    // The line under the GPS roaming switch, and the disabled switch's
    // accessible description: the running session's reason, whatever the
    // switch's state (a site count taken on the receiver it no longer runs
    // would mislead), with the Settings extra options where they also keep
    // the switch off; else why the switch cannot be turned on.
    readonly property string roamingUnavailableText: {
        var off = !siteRoaming.enabled && roamingBlockedReason.length > 0;
        if (!roamingSessionReason.length)
            return off ? roamingBlockedReason : "";
        return off && globalExtraArgs ? roamingSessionReason + " " + roamingBlockedReason : roamingSessionReason;
    }
    // On a card whose sites use more than one receiver, the ones roaming uses
    // (never while the running session cannot roam).
    readonly property string roamingSitesText: {
        if (roamingSessionReason.length > 0 || receiverCount < 2 || roamableCount < 2)
            return "";
        var first = savedSystems.get(roamingSites.rows[0]);
        return Util.fill(qsTr("GPS roaming uses the %1 sites saved on %2."), [roamableCount, savedSystems.receiverLabel(first.uid || "")]);
    }
    readonly property bool roamingHere: siteRoaming.currentUid.length > 0 && order.indexOf(siteRoaming.currentUid) >= 0
    readonly property int roamingState: siteRoaming.state
    // Roaming judges the session (neither Off nor Idle): it follows a site,
    // checks one, waits, switches, holds or is paused.
    readonly property bool roamingJudges: roamingState !== SiteRoaming.Off && roamingState !== SiteRoaming.Idle
    // A state change is read out once (the distances moving are not).
    readonly property string roamingStep: [roamingState, siteRoaming.reason, siteRoaming.candidateUid, siteRoaming.destinationUid].join("|")
    onRoamingStepChanged: Qt.callLater(announceRoaming)
    // Once the bindings have settled, and only while the line shows here.
    function announceRoaming() {
        if (visible && isTopModal && roamingStateLine.text.length > 0 && Navigation.presented(roamingStateLine))
            Navigation.announce(roamingSpeech, roamingStateLine, roamingStateLine.text);
    }
    QtObject {
        id: roamingSpeech
        objectName: "siteRoamingSpeech"
        property string announced: ""
        property int announcements: 0
    }
    signal startSite(int row)
    signal restartSite(string uid)
    // Why a switch to saved site @a uid would be refused, checked before the
    // running session is stopped for it (Main's start checks); "" lets it go.
    property var switchCheck: null
    // The switch last refused here: the site's uid, why, and whether the
    // nearest-site button asked for it (its line is under that button).
    property string switchRefusedUid: ""
    property string switchRefusal: ""
    property bool switchRefusedNearest: false
    // A refusal under the nearest-site button names the site that was the
    // nearest: another one taking its place (a fix, an avoid) drops it.
    readonly property string nearestUid: nearestSite.uid || ""
    onNearestUidChanged: {
        if (switchRefusedNearest && nearestUid !== switchRefusedUid)
            clearSwitchRefusal();
    }
    // A saved site changed (its receiver repaired, say): a refusal recorded
    // before may no longer hold, so it goes; the next tap checks again.
    function clearSwitchRefusal() {
        switchRefusedUid = "";
        switchRefusal = "";
        switchRefusedNearest = false;
    }
    signal editSite(int row)
    signal userAction
    // Update from RadioReference needs the account: signed out, the sheet
    // closes and Main opens it.
    signal openRadioReferenceAccount
    // Add sites (#962) to this card; Main closes the sheet and opens the import.
    signal addSites(int row)
    // A site with no coordinates: Update from RadioReference reads the sites
    // again (re-importing one used to add a second copy of it).
    readonly property bool missingPositions: {
        void revision;
        return rows.some(function (row) {
            return !savedSystems.get(row).hasSitePos;
        });
    }
    // Add sites (#962): RadioReference built in, and the card a site group
    // whose lead row (the first of the group) trunks.
    readonly property bool addSitesOffered: {
        void revision;
        return radioReference.available && groupRow >= 0 && savedSystems.siteGroupKey(groupRow).length > 0
            && savedSystems.get(savedSystems.siblingRows(groupRow)[0]).trunking === true;
    }
    // An update this sheet started, whose summary it then shows.
    property bool rrUpdateStarted: false
    // Where the keyboard is in this sheet, kept as it moves: a site's row (by
    // uid, and which of its controls) or another control. The rows are
    // rebuilt whenever a saved site changes (an update started here or
    // anywhere else saves them), and Update disables while an update runs;
    // either leaves the keyboard on no control here, and it goes back: to
    // the same control of that site's row, else that row's first; with the
    // site gone, or the control no longer offered, the first site's, else
    // Update.
    property var keyboardPlace: null
    function measure() {
        var fix = activeFix;
        return savedSystems.siblingRows(groupRow).map(function (row) {
            var site = savedSystems.get(row);
            return {row: row, uid: site.uid || "", avoid: !!site.avoidSite, distance: fix ? savedSystems.distanceKm(row, fix.lat, fix.lon) : -1};
        });
    }
    // Open sites first, measured ones before the rest, then the nearer; ties
    // keep row order.
    function closer(a, b) {
        if (a.avoid !== b.avoid)
            return a.avoid ? 1 : -1;
        if ((a.distance < 0) !== (b.distance < 0))
            return a.distance < 0 ? 1 : -1;
        return a.distance - b.distance || a.row - b.row;
    }
    function ranked(entries) {
        return activeFix ? entries.slice().sort(closer) : entries;
    }
    function sameSites(a, b) {
        return a.length === b.length && a.every(function (uid) { return b.indexOf(uid) >= 0; });
    }
    // Shows the order as it is now; the rows are remade only when it moved.
    function takeOrder() {
        orderRanked = activeFix !== null;
        var next = liveOrder;
        if (next.join("\n") !== order.join("\n"))
            order = next;
    }
    function distanceOf(uid) {
        for (var entry of rowModel) {
            if (entry.uid === uid)
                return entry.distance;
        }
        return -1;
    }
    function setRoaming(on) {
        userAction();
        siteRoaming.setEnabledByUser(on);
    }
    function roamingAction() {
        userAction();
        siteRoaming.performAction();
    }
    function refresh() {
        revision++;
    }
    function openFor(row) {
        groupUid = savedSystems.get(row).uid || "";
        notice = "";
        avoidFailedUid = "";
        switchRefusedUid = "";
        switchRefusal = "";
        locationUpdated = false;
        rrUpdateStarted = false;
        keyboardPlace = null;
        refresh();
        takeOrder();
        visible = rows.length > 0;
    }
    function choose(row) {
        userAction();
        var site = savedSystems.get(row);
        if (sessionState !== 0 || !site.uid || site.avoidSite || rows.indexOf(row) < 0)
            return;
        visible = false;
        startSite(row);
    }
    function stopAndSwitch(row, fromNearest) {
        userAction();
        var site = savedSystems.get(row);
        if (sessionState !== 2 || !site.uid || site.avoidSite || rows.indexOf(row) < 0)
            return;
        // A switch its start would refuse leaves the session running.
        var refusal = typeof switchCheck === "function" ? switchCheck(site.uid) : "";
        switchRefusedUid = refusal.length ? site.uid : "";
        switchRefusal = refusal;
        switchRefusedNearest = refusal.length > 0 && fromNearest === true;
        if (refusal.length) {
            Qt.callLater(revealSwitchRefusal);
            return;
        }
        visible = false;
        restartSite(site.uid);
    }
    // A refused switch's reason, scrolled into view once laid out: it shows
    // under the button pressed, which can sit at the bottom of the view.
    function revealSwitchRefusal() {
        if (!visible || !switchRefusal.length)
            return;
        // Every row first: the refused one grew its line and the one refused
        // before lost its own, and reveal() lays out only the sheet's column.
        var refused = null;
        for (var i = 0; i < siteRows.count; ++i) {
            var item = siteRows.itemAt(i) as SiteRow;
            if (!item)
                continue;
            item.forceLayout();
            if (item.siteUid === switchRefusedUid)
                refused = item.switchRefusalLine;
        }
        if (switchRefusedNearest)
            reveal(nearestRefusal);
        else if (refused)
            reveal(refused);
    }
    function chooseNearest() {
        if (locationId || nearest < 0 || listeningToNearest)
            return;
        if (sessionState === 2)
            stopAndSwitch(nearest, true);
        else
            choose(nearest);
    }
    // Remove site… (only while nothing runs or starts).
    readonly property bool removalAllowed: sessionState === 0 && !decoderHost.transitioning
    function askRemove(uid) {
        userAction();
        var row = savedSystems.rowForUid(uid);
        if (!removalAllowed || row < 0 || rows.indexOf(row) < 0)
            return;
        removeConfirm.openFor(uid);
    }
    // After site @a uid of rows @a cardUids (in row order) was removed: a
    // sheet opened on it opens on the card's next site, else the one before,
    // and closes with none left.
    function reanchor(uid, cardUids) {
        if (uid !== groupUid) {
            refresh();
            return;
        }
        var at = cardUids.indexOf(uid);
        var rest = cardUids.slice(at + 1).concat(cardUids.slice(0, at).reverse()).filter(function (other) {
            return savedSystems.rowForUid(other) >= 0;
        });
        if (rest.length === 0) {
            visible = false;
            return;
        }
        groupUid = rest[0];
        refresh();
    }
    function setAvoid(row, avoid) {
        userAction();
        // Before the save: after one that nobody can tell the end of the lists are others.
        var uid = savedSystems.get(row).uid || "";
        var saved = savedSystems.setAvoidSite(row, avoid);
        avoidFailedUid = saved ? "" : uid;
        avoidFailure = saved ? "" : Util.saveText(savedSystems.lastSave(),
            avoid ? qsTr("Could not avoid this site. Try again.") : qsTr("Could not stop avoiding this site. Try again."));
        // Rebuilt either way, so the toggle shows what is saved.
        refresh();
        if (avoidLost)
            reveal(avoidLostLine);
    }
    // Issue #801: does what the button read (@a offeredPinned: Unpin). A full
    // row needs no line of its own: the sheet is modal, so nothing fills it
    // from behind, and its Pin is disabled with the reason. What could not be
    // saved is PinRefusal's to say.
    function togglePin(uid, offeredPinned) {
        userAction();
        if (offeredPinned)
            listenPins.unpin("site", uid);
        else
            listenPins.pin("site", uid);
    }
    function updateFromRadioReference() {
        userAction();
        // One update at a time: Update is disabled while one runs.
        if (rrPlaces.updating)
            return;
        var uids = rows.map(function (row) {
            return savedSystems.get(row).uid;
        });
        if (!rrPlaces.updateFromRadioReference(uids)) {
            visible = false;
            openRadioReferenceAccount();
            return;
        }
        rrUpdateStarted = true;
    }
    function usable(item) {
        return !!item && item !== sheet && Navigation.contains(sheet, item) && Navigation.presented(item)
            && item.enabled && item.activeFocusOnTab;
    }
    function siteRowOf(item) {
        for (var at = item; at && at !== sheet; at = at.parent) {
            if (at.parent && at.parent.isSiteRow === true)
                return {row: at.parent, control: at};
        }
        return null;
    }
    // The keyboard's place here, or null when no control here has it.
    function keyboardMark() {
        var window = sheet.Window.window;
        var focused = window ? window.activeFocusItem : null;
        if (!focused || focused === sheet || !Navigation.contains(sheet, focused))
            return null;
        var inRow = siteRowOf(focused);
        if (!inRow)
            return {item: focused};
        for (var i = 0; i < inRow.row.children.length; ++i) {
            if (inRow.row.children[i] === inRow.control)
                return {uid: inRow.row.siteUid, control: i};
        }
        return {uid: inRow.row.siteUid, control: -1};
    }
    function keyboardMoved() {
        if (!visible || !isTopModal)
            return;
        var mark = keyboardMark();
        if (mark)
            keyboardPlace = mark;
        else if (keyboardPlace)
            Qt.callLater(restoreKeyboard);
    }
    function firstUsable(row) {
        for (var i = 0; row && i < row.children.length; ++i) {
            if (usable(row.children[i]))
                return row.children[i];
        }
        return null;
    }
    function siteRowFor(uid) {
        for (var i = 0; i < siteRows.count; ++i) {
            var row = siteRows.itemAt(i) as SiteRow;
            if (row && row.siteUid === uid)
                return row;
        }
        return null;
    }
    function keyboardTarget(place) {
        var row = place.uid !== undefined ? siteRowFor(place.uid) : null;
        if (row) {
            var same = place.control >= 0 && place.control < row.children.length ? row.children[place.control] : null;
            return usable(same) ? same : firstUsable(row);
        }
        if (place.uid === undefined && usable(place.item))
            return place.item;
        return firstUsable(siteRows.count > 0 ? siteRows.itemAt(0) : null) || (usable(rrUpdate) ? rrUpdate : null);
    }
    // Run after the change that moved the keyboard has settled (a rebuild
    // makes the new rows first): only while it is still on no control here.
    function restoreKeyboard() {
        var place = keyboardPlace;
        if (!place || !visible || !isTopModal || keyboardMark())
            return;
        var target = keyboardTarget(place);
        if (target)
            target.forceActiveFocus();
    }
    Connections {
        target: sheet.Window.window
        function onActiveFocusItemChanged() {
            sheet.keyboardMoved();
        }
    }
    function useLocation() {
        userAction();
        notice = "";
        locationUpdated = false;
        if (locationId)
            locationRequests.cancel(locationId);
        locationId = locationRequests.requestSite("siteChooser");
    }
    onVisibleChanged: {
        if (!visible)
            keyboardPlace = null;
        // Closed (or hidden with Home, which closes it), its Remove
        // confirmation closes too and drops its site; its Receiver sheet
        // closes itself.
        if (!visible) {
            removeConfirm.visible = false;
            removeConfirm.siteUid = "";
        }
        if (!visible && locationId) {
            locationRequests.cancel(locationId);
            locationId = 0;
        }
    }
    Component.onDestruction: {
        if (locationId)
            locationRequests.cancel(locationId);
    }
    onDismissed: userAction()
    Connections {
        target: savedSystems
        function onSitesChanged() {
            sheet.clearSwitchRefusal();
            sheet.refresh();
        }
        function onDataChanged() {
            sheet.clearSwitchRefusal();
        }
    }
    // What an update changed (names, positions) shows at once.
    Connections {
        target: rrPlaces
        ignoreUnknownSignals: true
        function onUpdateFinished() {
            sheet.refresh();
        }
    }
    // The one-shot broker answers only the request still pending; a newer one anywhere ends this one.
    Connections {
        target: locationRequests
        function onAnswered(requester, requestId, result) {
            if (!sheet.visible || requestId !== sheet.locationId || !sheet.locationId)
                return;
            sheet.locationId = 0;
            if (result.fixOk) {
                prefs.setLocationFix(result.lat, result.lon, result.fixAtMs, result.accuracyM);
                sheet.locationUpdated = prefs.lastFixAt > 0;
            }
            // Asked for: the rows take the order of now, also while GPS roaming holds it.
            sheet.takeOrder();
            sheet.notice = sheet.locationUpdated ? "" : (prefs.lastFixAt > 0 ? qsTr("Location unavailable. Distances still use your saved location. Try again or choose a site manually.") : qsTr("Location unavailable. Check location access in your device settings, then try again or choose a site manually."));
        }
        // A permission prompt Android closed unanswered (#782), or a newer request elsewhere: nothing failed, so the
        // sheet just returns to idle.
        function onEnded(requester, requestId) {
            if (requestId === sheet.locationId && sheet.locationId)
                sheet.locationId = 0;
        }
    }
    Text {
        text: qsTr("Choose a site")
        color: Theme.textPrimary
        font.pixelSize: Theme.fontSize(20)
    }
    OutlineButton {
        objectName: "siteLocationButton"
        width: parent.width
        text: sheet.locationId ? qsTr("Finding your location…") : qsTr("Use my location")
        visible: decoderHost.locationSupported
        enabled: !sheet.locationId
        onClicked: sheet.useLocation()
    }
    ReadableText {
        objectName: "siteLocationNotice"
        width: parent.width
        text: sheet.locationId ? qsTr("Finding the nearest saved site in this system…") : sheet.notice || (sheet.liveFix ? qsTr("Distances follow your location while GPS roaming runs.") : prefs.lastFixAt > 0 ? (sheet.locationUpdated ? qsTr("Sites ordered by distance from your location.") : qsTr("Using your saved location. Refresh if you have moved.")) : qsTr("Use your location to find the nearest saved site in this system."))
        visible: text.length > 0
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.textSecondary
    }
    PinRefusal {
        width: parent.width
    }
    ReadableText {
        id: avoidLostLine
        objectName: "siteAvoidLost"
        width: parent.width
        visible: sheet.avoidLost
        text: sheet.avoidFailure
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.alert
        Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage
    }
    ReadableText {
        objectName: "nearestSiteSummary"
        width: parent.width
        visible: sheet.activeFix !== null && !sheet.locationId
        text: sheet.nearest >= 0 ? Util.fill(qsTr("Nearest site: %1 · %2"), [sheet.nearestName, Util.fmtDistanceKm(sheet.nearestDistance, prefs.metricUnits).replace(" ", "\u00a0")]) : qsTr("No site can be ranked. Check the sites’ coordinates and Avoid settings below.")
        // While GPS roaming moves the distance with each fix, a screen reader
        // hears the site alone, so a focused line is not read out again.
        Accessible.name: !reachable ? "" : sheet.liveFix && sheet.nearest >= 0 ? qsTr("Nearest site: %1").arg(sheet.nearestName) : text
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(16)
        font.weight: Font.DemiBold
        color: Theme.textPrimary
    }
    ReadableText {
        objectName: "siteLocationAccuracy"
        width: parent.width
        visible: text.length > 0 && !sheet.locationId
        readonly property string uncertainText: sheet.uncertainNearest ? qsTr(". Nearby sites may change order within this accuracy. For a better fix, enable precise location in your device settings.") : ""
        text: sheet.accuracyText + uncertainText
        Accessible.name: reachable ? sheet.spokenAccuracy + uncertainText : ""
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.textSecondary
    }
    GradientButton {
        objectName: "nearestSiteButton"
        width: parent.width
        text: sheet.listeningToNearest ? qsTr("Listening to nearest site") : sheet.sessionState === 2 ? qsTr("Stop and switch to nearest") : qsTr("Listen to nearest site")
        enabled: (sheet.sessionState === 0 || sheet.sessionState === 2) && sheet.nearest >= 0 && !sheet.locationId && !sheet.listeningToNearest
        onClicked: sheet.chooseNearest()
    }
    ReadableText {
        id: nearestRefusal
        objectName: "nearestSwitchRefusal"
        width: parent.width
        visible: sheet.switchRefusedNearest && sheet.switchRefusal.length > 0 && sheet.switchRefusedUid === sheet.nearestUid
        text: visible ? sheet.switchRefusal : ""
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.alert
        Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage
    }
    // #786: GPS roaming, the same switch as Settings' (one for the app). Off
    // it says what it would do; on, what it is doing for the session it
    // follows. Hidden where the platform has no location feed.
    Column {
        id: roamingBlock
        objectName: "siteRoamingBlock"
        width: parent.width
        spacing: 6
        // Set apart from the site rows below, whose names are as bold.
        bottomPadding: 12
        visible: siteRoaming.available
        PlexToggle {
            id: roamingToggle
            objectName: "siteRoamingToggle"
            width: parent.width
            text: qsTr("GPS roaming")
            checked: siteRoaming.enabled
            // Always switchable off; on only where this system has two sites
            // roaming can use and Settings has no extra options. While it
            // cannot be switched on, a screen reader hears why on the switch.
            enabled: siteRoaming.enabled || sheet.roamingBlockedReason.length === 0
            Accessible.description: !navigationAllowed || !visible || enabled ? "" : sheet.roamingUnavailableText
            onToggled: {
                sheet.setRoaming(checked);
                checked = Qt.binding(function () { return siteRoaming.enabled; });
            }
        }
        ReadableText {
            objectName: "siteRoamingDisclosure"
            width: parent.width
            text: qsTr("Switch to the nearest saved site of the system you are listening to as you move. Uses precise location while DSD-neo is on screen.")
            wrapMode: Text.Wrap
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
            color: Theme.textSecondary
        }
        ReadableText {
            objectName: "siteRoamingSites"
            width: parent.width
            visible: text.length > 0
            text: sheet.roamingSitesText
            wrapMode: Text.Wrap
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
            color: Theme.textSecondary
        }
        ReadableText {
            objectName: "siteRoamingUnavailable"
            width: parent.width
            visible: text.length > 0
            text: sheet.roamingUnavailableText
            wrapMode: Text.Wrap
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
            color: Theme.textSecondary
        }
        // The session roaming follows, here: the site it runs and how far it
        // is (the distance moves with each fix, so a screen reader hears the
        // site alone). For another system, or nothing roaming can follow,
        // one line says so instead, and the state line below is left out.
        ReadableText {
            id: roamingContextLine
            objectName: "siteRoamingContext"
            readonly property string distanceText: Util.fmtDistanceKm(siteRoaming.currentDistanceKm, prefs.metricUnits)
            readonly property string spoken: {
                if (!siteRoaming.enabled)
                    return "";
                if (sheet.roamingJudges && sheet.roamingHere)
                    return siteRoaming.currentName.length > 0 ? qsTr("Listening to %1").arg(siteRoaming.currentName) : "";
                if (sheet.roamingJudges && siteRoaming.systemName.length > 0)
                    return qsTr("GPS roaming follows %1, the system you are listening to").arg(siteRoaming.systemName);
                return siteRoaming.state === SiteRoaming.Idle ? siteRoaming.statusText : "";
            }
            width: parent.width
            // Its own paragraph, under what the switch does.
            topPadding: 6
            visible: text.length > 0
            text: sheet.roamingJudges && sheet.roamingHere && spoken.length > 0 && distanceText.length > 0
                ? Util.fill(qsTr("%1 · %2"), [spoken, distanceText.replace(" ", "\u00a0")]) : spoken
            Accessible.name: reachable ? spoken : ""
            wrapMode: Text.Wrap
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(14)
            color: Theme.textSecondary
        }
        ReadableText {
            id: roamingStateLine
            objectName: "siteRoamingState"
            readonly property bool problem: siteRoaming.action === SiteRoaming.OpenAppSettings || siteRoaming.action === SiteRoaming.TurnOnLocation || siteRoaming.reason === SiteRoaming.SwitchFailed
            width: parent.width
            visible: text.length > 0
            text: siteRoaming.enabled && sheet.roamingJudges && sheet.roamingHere ? siteRoaming.statusText : ""
            wrapMode: Text.Wrap
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(15)
            color: problem ? Theme.alert : Theme.textPrimary
        }
        OutlineButton {
            objectName: "siteRoamingAction"
            width: parent.width
            visible: roamingStateLine.visible && text.length > 0
            text: siteRoaming.action === SiteRoaming.ResumeRoaming ? qsTr("Resume roaming")
                : siteRoaming.action === SiteRoaming.OpenAppSettings ? qsTr("Open app settings")
                : siteRoaming.action === SiteRoaming.TurnOnLocation ? qsTr("Turn on location") : ""
            onClicked: sheet.roamingAction()
        }
    }
    OutlineButton {
        objectName: "siteRecoverButton"
        width: parent.width
        text: qsTr("Dismiss failure and choose a site")
        visible: sheet.sessionState === 4
        onClicked: {
            sheet.userAction();
            decoderHost.stop();
        }
    }
    OutlineButton {
        id: rrUpdate
        objectName: "siteUpdateFromRr"
        width: parent.width
        visible: sheet.missingPositions && radioReference.available
        enabled: !rrPlaces.updating
        text: qsTr("Update from RadioReference")
        onClicked: sheet.updateFromRadioReference()
    }
    // Moves with every system done, so it is paced for a screen reader.
    LiveText {
        objectName: "siteUpdateProgress"
        width: parent.width
        visible: sheet.missingPositions && rrPlaces.updating
        text: rrPlaces.progressText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.textSecondary
    }
    ReadableText {
        objectName: "siteUpdateSummary"
        width: parent.width
        visible: sheet.rrUpdateStarted && !rrPlaces.updating && text.length > 0
        text: rrPlaces.summaryText
        wrapMode: Text.Wrap
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(14)
        color: Theme.textSecondary
    }
    Repeater {
        id: siteRows
        // One row per site uid, in the order shown: a fix that only moves
        // the distances leaves every row as it is (#786).
        model: sheet.order
        component SiteRow: Column {
            id: siteRow
            required property var modelData
            readonly property bool isSiteRow: true
            readonly property string siteUid: modelData
            readonly property Item switchRefusalLine: rowRefusal
            readonly property int row: {
                void sheet.revision;
                return savedSystems.rowForUid(modelData);
            }
            width: parent.width
            spacing: 6
            property var site: {
                void sheet.revision;
                return savedSystems.getByUid(modelData);
            }
            readonly property real distance: sheet.distanceOf(modelData)
            readonly property string distanceText: Util.fmtDistanceKm(distance, prefs.metricUnits)
            // With its receiver where the card holds its name twice.
            readonly property string name: {
                void sheet.revision;
                return savedSystems.siteLabel(modelData);
            }
            readonly property string receiverText: {
                void sheet.revision;
                return savedSystems.receiverLabel(modelData);
            }
            // RTL-SDR, RTL-TCP and Airspy sites switch receivers here; others in their editor.
            readonly property bool receiverEditable: ["usb", "rtltcp", "airspy"].indexOf(site.sourceType) >= 0
            readonly property string title: name + (distanceText.length > 0 ? " · " + distanceText : "")
            // While GPS roaming moves the distances, a screen reader hears the
            // site alone: a focused row is not read out again on every fix.
            readonly property string spokenTitle: sheet.liveFix ? name : title
            ReadableText {
                objectName: "siteTitle" + siteRow.row
                width: parent.width
                visible: sheet.sessionState !== 0
                text: siteRow.title
                Accessible.name: reachable ? siteRow.spokenTitle : ""
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(16)
                font.weight: Font.DemiBold
                color: Theme.textPrimary
            }
            OutlineButton {
                objectName: "siteChoice" + siteRow.row
                width: parent.width
                visible: sheet.sessionState === 0
                text: siteRow.title
                accessibleName: siteRow.spokenTitle
                enabled: sheet.sessionState === 0 && !siteRow.site.avoidSite
                onClicked: sheet.choose(siteRow.row)
            }
            ReadableText {
                objectName: "sitePositionNotice" + siteRow.row
                width: parent.width
                visible: !siteRow.site.hasSitePos
                text: radioReference.available ? qsTr("No coordinates. Use Update from RadioReference to check for new location data.")
                    : qsTr("No coordinates.")
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
                color: Theme.textSecondary
            }
            // #786 (§2.1): a site with options of its own is never a roaming
            // destination; while roaming is on, its row says so.
            ReadableText {
                objectName: "siteRoamingExtraArgs" + siteRow.row
                width: parent.width
                visible: siteRoaming.available && siteRoaming.enabled && String(siteRow.site.extraArgs || "").trim().length > 0
                text: qsTr("Not used by GPS roaming: this site has extra options")
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
                color: Theme.textSecondary
            }
            // The receiver it is saved on: switched here for a radio the
            // quick switch knows, read-only for any other source.
            OutlineButton {
                objectName: "siteReceiver" + siteRow.row
                width: parent.width
                visible: siteRow.receiverEditable
                text: Util.fill(qsTr("Receiver · %1"), [siteRow.receiverText])
                accessibleName: Util.fill(qsTr("Receiver for %1: %2"), [siteRow.name, siteRow.receiverText])
                onClicked: sheet.openReceiver(siteRow.siteUid)
            }
            ReadableText {
                objectName: "siteSource" + siteRow.row
                width: parent.width
                visible: !siteRow.receiverEditable
                text: Util.fill(qsTr("Source · %1"), [siteRow.receiverText.length > 0 ? siteRow.receiverText : siteRow.site.sourceType === "soapy" ? qsTr("SoapySDR") : qsTr("Other")])
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.family: Theme.mono
                font.pixelSize: Theme.fontSize(12)
                color: Theme.textSecondary
            }
            // A screen reader hears which site each row's actions are for
            // (#786); the name alone, never the moving distance.
            OutlineButton {
                objectName: "siteEdit" + siteRow.row
                width: parent.width
                text: qsTr("Edit site")
                accessibleName: qsTr("Edit %1").arg(siteRow.name)
                visible: sheet.sessionState === 0
                onClicked: {
                    sheet.userAction();
                    sheet.visible = false;
                    sheet.editSite(siteRow.row);
                }
            }
            // Issue #801 D4: one site pinned to Listen on its own. It re-reads
            // the pins, so it flips in place; while Pinned is full it is
            // disabled and the line under it says why, here in the chooser.
            OutlineButton {
                id: sitePin
                objectName: "sitePin" + siteRow.row
                readonly property var action: {
                    void listenPins.revision;
                    return listenPins.action("site", siteRow.site.uid || "");
                }
                width: parent.width
                text: action.text
                accessibleName: action.accessibleName
                enabled: action.enabled
                onClicked: sheet.togglePin(siteRow.site.uid || "", action.pinned)
            }
            ReadableText {
                objectName: "sitePinReason" + siteRow.row
                width: parent.width
                visible: text.length > 0
                text: sitePin.action.description
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
                color: Theme.textSecondary
            }
            PlexToggle {
                objectName: "siteAvoid" + siteRow.row
                text: qsTr("Avoid site")
                Accessible.name: !navigationAllowed || !visible ? "" : qsTr("Avoid %1").arg(siteRow.name)
                checked: !!siteRow.site.avoidSite
                // Shows what is saved, also when the save failed.
                onToggled: {
                    sheet.setAvoid(siteRow.row, checked);
                    checked = Qt.binding(function () { return !!siteRow.site.avoidSite; });
                }
            }
            ReadableText {
                objectName: "siteAvoidError" + siteRow.row
                width: parent.width
                visible: sheet.avoidFailedUid.length > 0 && sheet.avoidFailedUid === siteRow.site.uid
                text: sheet.avoidFailure
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
                color: Theme.alert
            }
            OutlineButton {
                objectName: "siteSwitch" + siteRow.row
                width: parent.width
                text: qsTr("Stop and switch")
                accessibleName: qsTr("Stop and switch to %1").arg(siteRow.name)
                visible: sheet.sessionState === 2
                enabled: !siteRow.site.avoidSite
                onClicked: sheet.stopAndSwitch(siteRow.row, false)
            }
            ReadableText {
                id: rowRefusal
                objectName: "siteSwitchRefusal" + siteRow.row
                width: parent.width
                visible: !sheet.switchRefusedNearest && sheet.switchRefusal.length > 0 && sheet.switchRefusedUid === siteRow.siteUid
                text: visible ? sheet.switchRefusal : ""
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.family: Theme.sans
                font.pixelSize: Theme.fontSize(14)
                color: Theme.alert
                Accessible.role: !reachable ? Accessible.Pane : Accessible.AlertMessage
            }
            OutlineButton {
                objectName: "siteRemove" + siteRow.row
                width: parent.width
                text: qsTr("Remove site…")
                accessibleName: qsTr("Remove %1…").arg(siteRow.name)
                textColor: Theme.magenta
                visible: sheet.removalAllowed
                onClicked: sheet.askRemove(siteRow.siteUid)
            }
        }
        SiteRow {}
    }
    // #962: more sites of this system, from RadioReference, under the ones
    // saved; the dashed shape Home's Add a system uses.
    DashedActionButton {
        objectName: "siteAddSites"
        width: parent.width
        visible: sheet.addSitesOffered
        enabled: !rrPlaces.updating && !radioReference.busy
        opacity: enabled ? 1 : 0.5
        text: qsTr("+ Add sites from RadioReference")
        onClicked: sheet.addSites(sheet.groupRow)
    }
    OutlineButton {
        width: parent.width
        text: qsTr("Close")
        onClicked: {
            sheet.userAction();
            sheet.visible = false;
        }
    }

    function openReceiver(uid) {
        userAction();
        receiverSheet.openForSite(uid, null);
    }
    // A site's own receiver, over this sheet.
    ReceiverSheet {
        id: receiverSheet
        objectName: "siteReceiverSheet"
        parent: sheet
    }
    // Remove site… : named with its receiver where the card holds its name
    // twice, resolved by uid, and only while nothing runs or starts.
    ConfirmDialog {
        id: removeConfirm
        objectName: "siteRemoveConfirm"
        parent: sheet
        destructive: true
        closeOnConfirm: false
        property string siteUid: ""
        property bool grouped: false
        property string label: ""
        property string groupTitle: ""
        // The scan lists that the question named: it is asked again when the system goes from others.
        property var agreedLists: []
        // The system that the question is about, as the library had it; undefined on the window's own lists.
        property var openedRecord: undefined
        function openFor(uid) {
            ask(uid);
            open();
        }
        function ask(uid) {
            var row = savedSystems.rowForUid(uid);
            openedRecord = savedSystems.get(row).opened;
            siteUid = uid;
            grouped = savedSystems.siblingRows(row).length > 1;
            label = savedSystems.siteLabel(uid);
            groupTitle = savedSystems.siteGroupTitle(row);
            error = "";
            agreedLists = [];
            title = grouped ? Util.fill(qsTr("Remove site %1 of %2?"), [label, groupTitle]) : qsTr("Remove %1?").arg(label);
            message = grouped
                ? qsTr("This deletes the saved site and its settings. Other sites remain. Imported files stay in the library.")
                : qsTr("This deletes the saved system and its settings. Imported files stay in the library.");
            confirmText = grouped ? qsTr("Remove site") : qsTr("Remove system");
        }
        onConfirmed: {
            var row = savedSystems.rowForUid(siteUid);
            if (row < 0 && openedRecord === undefined) {
                visible = false;
                sheet.refresh();
                return;
            }
            if (!sheet.removalAllowed) {
                error = qsTr("Stop listening first, then remove the site.");
                return;
            }
            var cardUids = sheet.rows.map(function (at) { return savedSystems.get(at).uid || ""; });
            if (!savedSystems.remove(row, agreedLists, openedRecord)) {
                var said = savedSystems.lastSave();
                if (said.users !== undefined && said.users.length > 0) {
                    agreedLists = said.users.map(function (list) { return list.uid; });
                    askAgain(Util.neededText(said));
                    return;
                }
                if (said.reason === "clash" && savedSystems.rowForUid(siteUid) >= 0) {
                    ask(siteUid);
                    askAgain(said.text);
                    return;
                }
                error = Util.saveText(said, grouped ? Util.fill(qsTr("Could not remove site %1 of %2. It is still saved. Try again."), [label, groupTitle])
                    : qsTr("Could not remove %1. It is still saved. Try again.").arg(label));
                return;
            }
            var removed = siteUid;
            siteUid = "";
            visible = false;
            sheet.reanchor(removed, cardUids);
        }
        onCancelled: siteUid = ""
    }
}
