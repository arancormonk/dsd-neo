// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>

import QtQuick
import "Util.js" as Util

// Import a system straight from the RadioReference database: sign in, find the
// system by zip code, by browsing country/state/county, or by its system ID,
// pick the site — or, for a conventional networked system, the repeaters — and
// let the model generate the talkgroup list and channel map this app already
// reads.
//
// The screen saves nothing itself. `imported()` hands the generated file paths
// and the tune answers to the add-system wizard, which stays the single writer
// of a saved system, so the user's source, gain and ppm answers are never
// guessed at here.
Item {
    id: screen

    objectName: "radioReferenceScreen"

    signal closed
    // The result map from performImport(): {name, freqMhz, decodeFlag, trunking,
    // chanCsvPath, groupCsvPath}. chanCsvPath is absent when no channel map was
    // generated, which is a valid outcome — see the one-repeater case below.
    signal imported(var result)
    // Add sites (#962): performImport()'s batch result for the saved card in
    // addTarget. Main saves the rows; this screen saves nothing.
    signal sitesImported(var result)

    // 0 = zip code, 1 = browse, 2 = system ID.
    property int sourceMode: 0
    property alias zipText: zipField.text
    property alias sidText: sidField.text

    // Browse state. The country defaults to the United States (coid 1) because
    // that is where the systems these decode chips are pitched at live; every
    // other country is one tap away.
    property int browseCoid: 1
    property string browseCountryName: qsTr("United States")
    property int browseStid: -1
    property string browseStateName: ""
    property int browseCtid: -1
    property string browseCountyName: ""

    // Indexes into radioReference.sites, in selection order — that is what
    // buildImportPlan() takes. The first is the site the wizard's tune step
    // shows when several are imported.
    property var selectedSites: []
    property string siteSearch: ""
    property int planRevision: 0
    property int reviewedRevision: -1
    property bool accountEditorOpen: false
    // Add sites (#962): the saved card this visit adds sites to, or null.
    // {leadUid, rrSid, groupKey, leadReceiver, leadReceiverLabel, leadName,
    // title, savedSiteIds, reuseGroupPath, reuseName}; Main fills it
    // (openForAddSites()).
    property var addTarget: null
    readonly property bool addMode: addTarget !== null
    // A field of the Add sites card, "" without one. Read from the card itself
    // wherever a binding shows it: addMode, bound to the card, can still read
    // true while a binding runs on the card set to null.
    function cardField(key) {
        return screen.addTarget !== null ? screen.addTarget[key] : "";
    }
    // The card's saved site ids as a set, built once per target: hundreds of
    // rows and every plan rebuild ask it (#962).
    property var savedIdSet: ({})
    onAddTargetChanged: {
        var set = {};
        for (var id of (addTarget ? addTarget.savedSiteIds : []))
            set[id] = true;
        savedIdSet = set;
    }
    // Add sites whose card was removed while sites were chosen: the import is blocked.
    property bool cardGone: false
    // The wizard's Edit opened this screen: it edits one saved system, so a
    // trunked list picks one site and a tap replaces it.
    property bool editing: false
    // One saved system per site: several sites picked, or Add sites (#962).
    readonly property bool eachSite: batchSelection(selectedSites)
    // The same, read directly: a selectedSites handler runs before the
    // binding above has caught up with the new selection.
    function batchSelection(sites) {
        return radioReference.trunked && !screen.editing && (screen.addMode || sites.length > 1);
    }
    // The trunked list ticks several sites; under Edit it picks one.
    readonly property bool siteMultiSelect: radioReference.conventional || (radioReference.trunked && !editing)

    // Import options. The two overrides are tri-state: -1 follows what the
    // RadioReference record says, 0 and 1 are the user's own answer. Without
    // that a pre-checked toggle could not be turned off — assigning to the
    // property would destroy the binding that pre-checked it.
    property int encryptionPolicy: 1
    readonly property var encryptionPolicies: [qsTr("Keep talkgroups enabled"), qsTr("Exclude fully encrypted talkgroups"), qsTr("Exclude fully and partly encrypted talkgroups")]
    onEncryptionPolicyChanged: refreshPlan()
    ChoiceSheet {
        id: encryptionPolicyChoices
    }
    ChoiceSheet {
        id: simulcastChoiceSheet
        choiceObjectNamePrefix: "radioReferenceSimulcastChoice"
    }
    property int simulcastOverride: -1
    property int eskOverride: -1

    // The last preview. Recomputed on every selection or option change rather
    // than bound, because building it runs both generators.
    property var plan: ({})
    // A preview of one saved system per site (#962).
    readonly property bool batchPlan: plan.batch === true

    // Shared files: the import that is put in beside the interface, 0 for none. What it brings is for this visit to this
    // system: whoever leaves the screen or the system gives it up. Until then going back is all there is to press.
    property int importRequest: 0
    readonly property bool importing: importRequest > 0
    function giveUpImport() {
        if (!importing)
            return;
        var id = importRequest;
        importRequest = 0;
        radioReference.cancelSharedImport(id);
    }
    onVisibleChanged: {
        if (visible)
            return;
        giveUpImport();
        failureUnsaid = false;
    }
    // Shared files: what an import came to is said once nothing covers the notice, and the keyboard goes where the next
    // try is. The last problem read out and how many have been, for tests.
    property bool failureUnsaid: false
    property string announced: ""
    property int announcements: 0
    readonly property bool inFront: visible && Navigation.allows(screen)
    onInFrontChanged: Qt.callLater(screen.sayFailure)
    function sayFailure() {
        if (!failureUnsaid || !inFront)
            return;
        failureUnsaid = false;
        (importButton.enabled ? importButton : back).forceActiveFocus();
        Navigation.announce(screen, noticeLine, notice);
    }
    function showFailure(text) {
        notice = text;
        noticeIsProblem = true;
        failureUnsaid = importedFiles.shared;
        sayFailure();
    }
    // Shared files: a refresh that Imported files began can still be putting its file in. That is no request to cancel.
    readonly property bool savingRefresh: radioReference.savingRefresh === true
    readonly property bool savingInFront: savingRefresh && inFront
    onSavingInFrontChanged: {
        if (savingInFront)
            Navigation.announce(screen, noticeLine, noticeLine.text);
    }
    Connections {
        target: importedFiles.shared ? radioReference : null
        function onImportAnswered(id, result) {
            if (id !== screen.importRequest)
                return;
            screen.importRequest = 0;
            screen.finishImport(result);
        }
    }

    // Transient outcome line under the header; magenta when it reports a problem.
    property string notice: ""
    property bool noticeIsProblem: false
    // A saved password that could not be kept, read or removed: the form says
    // so itself while it is up, and it hides once a sign-in is accepted.
    readonly property string savedPasswordNotice: credentialsCard.visible ? "" : rrSavedPassword.problemText

    readonly property bool systemLoaded: radioReference.systemDetails.sid !== undefined && radioReference.systemDetails.sid > 0

    // Whether the application key is the user's to supply — and so whether this
    // screen offers a field for it and names it as a possible culprit. A build
    // that bakes a key in answers no to both: fillAuth() ignores any stored
    // override there, so the key is neither editable nor a credential in play.
    // Same rule as the Settings row.
    readonly property bool offersAppKey: !radioReference.buildHasAppKey

    // The resolved RadioReference type name, which is what decides whether the
    // simulcast and ESK toggles mean anything here. Matching the name rather
    // than the protocol enum keeps QML out of the business of tracking C
    // enumerator values.
    readonly property string typeDescr: {
        var descr = radioReference.systemDetails.typeDescr;
        return descr !== undefined ? String(descr) : "";
    }
    readonly property bool isP25: screen.typeDescr.indexOf("Project 25") >= 0
    readonly property bool isEdacs: screen.typeDescr.indexOf("EDACS") >= 0
    // The runtime's stable token rather than the type name, which the runtime
    // matches without regard to case (issue #803).
    readonly property bool isTetra: radioReference.systemDetails.protocolToken === "tetra"
    // What a TETRA import needs to decode, said in the preview before the
    // review and again in the review itself. App default runs TETRA at
    // 72 kHz on every radio; the Tetrapol systems RadioReference lists as
    // TETRA are the one thing no setting fixes.
    readonly property string tetraNote: qsTr("TETRA needs a radio source at a 72 kHz bandwidth (choose App default as the bandwidth for that). Some systems listed as TETRA actually run Tetrapol, which dsd-neo can't decode.")

    // Re-run per visit and whenever a new system's sites land: the options and
    // the selection belong to the system in hand, not to the screen.
    readonly property var siteList: radioReference.sites

    onSiteListChanged: {
        screen.simulcastOverride = -1;
        screen.eskOverride = -1;
        // Belongs to the system in hand like the two overrides do, not to the
        // screen: the back row makes "system A, back, system B" one visit, and
        // A's answer would otherwise be written into B's import provenance.
        screen.encryptionPolicy = 1;
        // A single-site trunked system has exactly one right answer, so give
        // it: the preview and the Import button light up without asking for a
        // tap on the only row there is. Conventional lists stay untouched —
        // "which repeaters can I hear" is a real question even with one entry.
        //
        // `trunked`, not `!conventional`: a system type this build cannot import
        // is neither, and reading it as trunked selected and lit up the one row
        // of an LTR or MPT-1327 system whose plan can never be built.
        //
        // Assigned once rather than cleared and then filled: every write to
        // selectedSites runs refreshPlan(), and that builds both CSVs.
        screen.selectedSites = radioReference.trunked ? screen.loneEligibleSite() : [];
        screen.refreshPlan();
        screen.openedSelection = screen.selectionState();
    }

    // Issue #718: the site selection and import options live on this screen,
    // and opening the system again starts them over. Leaving the system (the
    // header's back button, Android Back, or the "All systems"/"Search" row)
    // asks first once they differ from what the system opened with. That
    // baseline is taken after the screen's own pick of a lone trunked site, so
    // that pick is not counted as an edit.
    property string openedSelection: ""
    function selectionState() {
        return JSON.stringify([screen.selectedSites, screen.eachSite, screen.encryptionPolicy, screen.simulcastOverride, screen.eskOverride]);
    }
    function selectionEdited() {
        return screen.systemLoaded && screen.selectionState() !== screen.openedSelection;
    }
    function leaveSystem(action) {
        if (screen.selectionEdited())
            leaveDiscard.ask(action);
        else
            action();
    }
    /** Close the screen: the header's back button and Android Back. */
    function requestClose() {
        screen.leaveSystem(function () {
            screen.closed();
        });
    }
    DiscardDialog {
        id: leaveDiscard
        objectName: "radioReferenceLeaveDiscard"
        parent: screen
    }

    // What the RadioReference record itself says, which is where the toggles
    // start. Simulcast is read off the SITE the user picked rather than "any
    // site on this system": a system can have one simulcast cell and five
    // ordinary ones, and the demodulator answer differs between them.
    readonly property bool recordSimulcast: {
        var sites = radioReference.sites;
        var i = screen.selectedSites.length > 0 ? screen.selectedSites[0] : -1;
        return i >= 0 && i < sites.length && sites[i].simulcast === true;
    }
    readonly property bool simulcast: screen.simulcastOverride >= 0 ? screen.simulcastOverride === 1 : screen.recordSimulcast
    readonly property bool recordEsk: radioReference.systemDetails.esk === true
    readonly property bool esk: screen.eskOverride >= 0 ? screen.eskOverride === 1 : screen.recordEsk

    // A batch follows each site's own record unless overridden, so the first
    // site's record changing rebuilds nothing there.
    onSimulcastChanged: {
        if (!screen.batchSelection(screen.selectedSites))
            screen.refreshPlan();
    }
    onSimulcastOverrideChanged: screen.refreshPlan()
    onEskChanged: screen.refreshPlan()
    onSelectedSitesChanged: screen.refreshPlan()

    /**
     * Whether `radioReference` is the live model rather than the QML suite's map
     * of readings, which answers property reads and carries no invokables.
     *
     * Aliased to a local on purpose: the fixture-completeness check treats a
     * dotted read of that context property as a reading it must carry, and this
     * is a method, not a reading. It scans the file as text, comments included.
     */
    function rrLive() {
        var rr = radioReference;
        return typeof rr.loadSystem === "function";
    }

    /** Clear everything that belongs to one visit. */
    function reset() {
        // A visit never starts mid-system: drop whatever the last visit — or a
        // library refresh, which loads the system it re-fetches — left behind.
        // The model keeps the results list across this on purpose, so "come
        // back and import the next one" starts at the list, not at a search.
        //
        // Only when there is a system to drop, or a fetch still on its way to
        // becoming one: closeSystem() retires the model's error along with it,
        // and a rejected sign-in is the one error that must outlive a visit —
        // it is what holds the credentials form open for the retype, and the
        // password lives nowhere else. An idle visit that ended on one keeps it.
        if (screen.rrLive() && (screen.systemLoaded || radioReference.busy))
            radioReference.closeSystem();
        if (screen.sourceMode === 1)
            screen.sourceMode = 0;
        screen.accountEditorOpen = false;
        screen.siteSearch = "";
        screen.addTarget = null;
        screen.cardGone = false;
        screen.editing = false;
        countrySheet.searchText = "";
        stateSheet.searchText = "";
        countySheet.searchText = "";
        // The zip code and system ID typed on an earlier visit stay, with the
        // way in they belong to: leaving the screen is not a reason to retype
        // them. A finished import clears them (doImport()).
        screen.browseCoid = 1;
        screen.browseCountryName = qsTr("United States");
        screen.browseStid = -1;
        screen.browseStateName = "";
        screen.browseCtid = -1;
        screen.browseCountyName = "";
        screen.selectedSites = [];
        screen.encryptionPolicy = 1;
        screen.simulcastOverride = -1;
        screen.eskOverride = -1;
        screen.plan = ({});
        screen.notice = "";
        screen.noticeIsProblem = false;
    }

    // Each preview field with the value a screen that has no plan yet shows: a
    // bare `screen.plan.warnings.length` would throw before the first preview.
    function planOk() {
        return screen.plan.ok === true;
    }

    function planBlockedReason() {
        return screen.plan.blockedReason !== undefined ? screen.plan.blockedReason : "";
    }

    // The one blocked plan that is a question, not a refusal: no site picked yet.
    // It is also the state a SUCCESSFUL import leaves behind, which is why it must
    // not read as an error.
    function planAwaitingSelection() {
        return screen.plan.awaitingSelection === true;
    }

    function planWarnings() {
        return screen.plan.warnings !== undefined ? screen.plan.warnings : [];
    }

    function planField(key, fallback) {
        return screen.plan[key] !== undefined ? screen.plan[key] : fallback;
    }

    function systemName() {
        var name = radioReference.systemDetails.name;
        return name !== undefined ? name : "";
    }

    // The review sheet's one text: the system, the sites, the options, what
    // the session needs, then the files the import writes, or that it writes
    // none (issue #803: an empty "Generated files:" list read as a failure).
    function reviewText() {
        if (screen.batchPlan)
            return screen.batchReviewText();
        var sites = screen.selectedSites.map(function (index) {
            return screen.siteList[index] ? screen.siteList[index].descr : "";
        }).join("\n");
        var text = screen.systemName() + "\n" + screen.typeDescr + "\n" + sites + "\n\n" + screen.encryptionPolicies[screen.encryptionPolicy - 1] + (screen.encryptionPolicy === 1 ? qsTr("\nCalls follow listening policy and available keys.") : qsTr("\nExcluded talkgroups cannot play even their unencrypted calls."));
        if (screen.isP25)
            text += "\n" + (screen.simulcast ? qsTr("P25 simulcast (LSM/QPSK)") : qsTr("Standard P25"));
        // The radios -Y retunes, as the scan warning in the preview names them.
        if (radioReference.conventional && screen.selectedSites.length > 1)
            text += "\n" + qsTr("Scanning these repeaters needs a USB RTL-SDR, rtl_tcp or Airspy radio.");
        // Its own paragraph: three sentences read as part of the options above.
        if (screen.isTetra)
            text += "\n\n" + screen.tetraNote;
        var files = [];
        if (screen.planField("groupCsvText", "").length > 0)
            files.push(qsTr("Talkgroup list"));
        if (screen.planField("chanCsvText", "").length > 0)
            files.push(qsTr("Channel map"));
        return text + "\n\n" + (files.length > 0 ? qsTr("Generated files:") + "\n" + files.join("\n") : qsTr("No files are generated."));
    }

    // The batch's review (#962): every site, the talkgroup list it uses, the
    // modulation choice and what is saved where.
    function batchReviewText() {
        var sites = screen.planField("sites", []).map(function (site) {
            return site.siteName;
        }).join("\n");
        var text = screen.systemName() + "\n" + screen.typeDescr + "\n" + qsTr("%1 sites:").arg(screen.planField("siteCount", 0)) + "\n" + sites + "\n\n";
        if (screen.planField("groupReused", false))
            text += qsTr("Talkgroups: the list %1 uses").arg(screen.cardField("reuseName"));
        else
            text += screen.encryptionPolicies[screen.encryptionPolicy - 1] + (screen.encryptionPolicy === 1 ? qsTr("\nCalls follow listening policy and available keys.") : qsTr("\nExcluded talkgroups cannot play even their unencrypted calls."));
        if (screen.isP25)
            text += "\n" + screen.simulcastChoices()[screen.simulcastOverride + 1];
        if (screen.isTetra)
            text += "\n\n" + screen.tetraNote;
        text += "\n\n" + screen.batchFilesText(true);
        return text + "\n\n" + (screen.addTarget !== null ? screen.addTemplateText() : qsTr("Saves %1 systems on one card.").arg(screen.planField("siteCount", 0)));
    }

    // What Add sites copies (#962): the card's lead site, its receiver and settings.
    function addTemplateText() {
        var receiver = String(screen.cardField("leadReceiverLabel") || "");
        var lead = String(screen.cardField("leadName") || "");
        if (receiver.length === 0 || lead.length === 0)
            return qsTr("Adds them to %1, with its receiver and settings.").arg(screen.cardField("title"));
        return Util.fill(qsTr("Adds them to %1. New sites use %2 and the settings of %3."), [screen.cardField("title"), receiver, lead]);
    }

    // The files a batch writes, counted apart: one channel map per site that
    // has channel numbers, one talkgroup list for all of them or the saved one
    // it reuses (a TETRA batch can write none).
    // @a inReview: the review names a reused list in its own talkgroup line.
    function batchFilesText(inReview) {
        var files = [];
        var maps = screen.planField("chanMapCount", 0);
        if (maps > 0)
            files.push(maps === 1 ? qsTr("1 channel map") : qsTr("%1 channel maps").arg(maps));
        if (screen.planField("groupGenerated", false))
            files.push(qsTr("1 talkgroup list for every site"));
        var text = files.length > 0 ? qsTr("Generates: %1").arg(files.join(" · ")) : qsTr("No files are generated.");
        // A reused list is no file this import writes.
        if (screen.planField("groupReused", false) && inReview !== true)
            text += "\n" + qsTr("Talkgroups: the list %1 uses").arg(screen.cardField("reuseName"));
        return text;
    }

    // Each site's own warnings, prefixed with the site, after the system's.
    function batchWarnings() {
        var lines = screen.planWarnings().slice();
        for (var site of screen.planField("sites", [])) {
            for (var warning of (site.warnings || []))
                lines.push(Util.fill(qsTr("Site %1 · %2: %3"), [site.siteNumber, site.siteName, warning]));
        }
        return lines;
    }

    // A mixed P25 batch (#962): each site's own record, or one answer for all.
    function simulcastChoices() {
        return [qsTr("Follow each site's record"), qsTr("Standard P25 at every site"), qsTr("Simulcast at every site")];
    }

    function refreshPlan() {
        planRevision++;
        if (!screen.rrLive()) {
            screen.plan = ({});
            return;
        }
        // Add sites (#962) adds trunked sites; a system RadioReference no
        // longer lists as one, or that lists no site, has none to add.
        if (screen.addMode && screen.cardGone) {
            screen.plan = ({
                    "blockedReason": qsTr("That system is no longer saved, so no sites can be added to it.")
                });
            return;
        }
        // No site any import can take: the reason, not a prompt to select one.
        var none = screen.noImportableSiteReason();
        if (none.length > 0) {
            screen.plan = ({
                    "blockedReason": none
                });
            return;
        }
        // No site left to offer (each on the card, or one Add sites cannot tell apart): nothing to select, and the
        // count line says which; no prompt to select one.
        if (screen.addMode && screen.systemLoaded && radioReference.trunked && radioReference.sites.length > 0 && screen.countEligibleSites() === 0) {
            screen.plan = ({});
            return;
        }
        if (screen.addMode && screen.systemLoaded && (!radioReference.trunked || radioReference.sites.length === 0)) {
            screen.plan = ({
                    "blockedReason": radioReference.trunked ? qsTr("RadioReference lists no sites for this system.") : qsTr("This system is no longer a trunked system on RadioReference, so sites cannot be added to it.")
                });
            return;
        }
        var options = {
            "eachSite": screen.batchSelection(screen.selectedSites),
            "encryptionPolicy": screen.encryptionPolicy,
            "esk": screen.esk
        };
        if (screen.simulcastOverride >= 0)
            options.simulcast = screen.simulcastOverride === 1;
        if (screen.addMode && screen.addTarget.reuseGroupPath.length > 0)
            options.reuseGroupPath = screen.addTarget.reuseGroupPath;
        screen.plan = radioReference.buildImportPlan(screen.selectedSites, options);
    }

    // Why an ordinary import has nothing to offer, or "": every listed site
    // shares its RadioReference ID with another, so no import takes any.
    function noImportableSiteReason() {
        if (screen.addMode || radioReference.sites.length === 0 || screen.countEligibleSites() > 0)
            return "";
        return radioReference.conventional ? qsTr("Every repeater RadioReference lists for this system shares its ID with another, so none can be imported.") : qsTr("Every site RadioReference lists for this system shares its ID with another, so none can be imported.");
    }

    // The selection by site index, built once per change: every site row and
    // Select all read it, and a scan of the list from each of hundreds of rows
    // made one tap cost the square of the site count (#962).
    readonly property var selectedSet: {
        var set = {};
        for (var index of screen.selectedSites)
            set[index] = true;
        return set;
    }
    function siteSelected(index) {
        return screen.selectedSet[index] === true;
    }

    // The one site to offer, ticked as the system loads: a lone site, or under
    // Add sites the one site not yet on the card (#962). [] when there are
    // more, or none.
    function loneEligibleSite() {
        var eligible = [];
        for (var i = 0; i < radioReference.sites.length && eligible.length < 2; i++) {
            if (!screen.siteUnavailable(i))
                eligible.push(i);
        }
        return eligible.length === 1 ? eligible : [];
    }

    // Add sites (#962): a site already on the card, by RadioReference's site
    // id (the RF number can repeat). An id another listed site shares names
    // neither of them, so such a site is never Saved (siteShared()).
    function siteSaved(index) {
        if (!screen.addMode)
            return false;
        // The model's list, not the siteList binding, which a siteList handler can read before it follows.
        var site = radioReference.sites[index];
        return site !== undefined && site.idShared !== true && screen.savedIdSet[site.siteId] === true;
    }

    // A site whose RadioReference id another listed site shares cannot be
    // told apart from it, saved or not: no import takes it, so it is not
    // offered.
    function siteShared(index) {
        var site = radioReference.sites[index];
        return site !== undefined && site.idShared === true;
    }

    // Add sites: a site RadioReference gives no id (0) cannot join the card,
    // so it is not offered there. An ordinary import still takes one.
    function siteNoId(index) {
        if (!screen.addMode)
            return false;
        var site = radioReference.sites[index];
        return site !== undefined && !(site.siteId > 0);
    }

    // A site that takes no tick, Select all or count.
    function siteUnavailable(index) {
        return screen.siteSaved(index) || screen.siteShared(index) || screen.siteNoId(index);
    }

    // A tap adds or removes a site, or a repeater; under the wizard's Edit a
    // trunked tap replaces the one site. A site Add sites does not offer takes no tap.
    function toggleSite(index) {
        if (screen.siteUnavailable(index))
            return;
        if (!screen.siteMultiSelect) {
            screen.selectedSites = [index];
            return;
        }
        var next = [];
        var found = false;
        for (var i = 0; i < screen.selectedSites.length; i++) {
            if (screen.selectedSites[i] === index) {
                found = true;
                continue;
            }
            next.push(screen.selectedSites[i]);
        }
        if (!found)
            next.push(index);
        screen.selectedSites = next;
    }

    // Site rows carrying their index into radioReference.sites, sorted by
    // description for a conventional system so a user can find their town —
    // RadioReference returns repeaters in database order, which is neither
    // alphabetical nor geographic. Trunked sites keep the record's order, where
    // it carries meaning.
    readonly property var siteRows: {
        var rows = [];
        var sites = radioReference.sites;
        for (var i = 0; i < sites.length; i++)
            rows.push({
                "index": i,
                "site": sites[i]
            });
        if (radioReference.conventional) {
            rows.sort(function (a, b) {
                // textOrder, not localeCompare: Qt for Android has no ICU, so localeCompare is code-point order
                // there. Equal names keep the record's order.
                return textOrder.compare(String(a.site.descr), String(b.site.descr)) || a.index - b.index;
            });
        }
        return rows;
    }

    // The rows the site search shows.
    readonly property var shownRows: {
        var query = textOrder.fold(screen.siteSearch.trim());
        return screen.siteRows.filter(function (row) {
            return textOrder.fold(String(row.site.descr)).indexOf(query) >= 0;
        });
    }
    // The shown rows Select all would add: not picked yet, offered.
    readonly property var addableRows: screen.shownRows.filter(function (row) {
        return !screen.siteUnavailable(row.index) && !screen.siteSelected(row.index);
    })
    readonly property int eligibleSites: {
        void screen.siteList;
        void screen.addTarget;
        return screen.countEligibleSites();
    }
    // Counted directly where a handler needs it: a siteList handler runs before the binding above follows the list.
    function countEligibleSites() {
        var count = 0;
        for (var i = 0; i < radioReference.sites.length; i++)
            count += screen.siteUnavailable(i) ? 0 : 1;
        return count;
    }
    // Add sites: whether every site is on the card, rather than some not offered for another reason.
    function everySiteSaved() {
        for (var i = 0; i < radioReference.sites.length; i++) {
            if (!screen.siteSaved(i))
                return false;
        }
        return true;
    }

    // Adds the shown sites after the ones picked, which keep their order:
    // the first pick is the one the wizard shows. One assignment, one plan.
    function selectShown() {
        var next = screen.selectedSites.slice();
        for (var row of screen.addableRows)
            next.push(row.index);
        screen.selectedSites = next;
    }

    function clearSelection() {
        screen.selectedSites = [];
    }

    // The line under Select all / Clear.
    function selectionText() {
        var count = screen.selectedSites.length;
        if (screen.addTarget !== null) {
            if (screen.eligibleSites === 0)
                return screen.everySiteSaved() ? qsTr("Every site RadioReference lists for this system is saved.") : qsTr("No other site RadioReference lists for this system can be added.");
            if (count === 0)
                return qsTr("Select the sites to add to %1.").arg(screen.cardField("title"));
            return (count === 1 ? qsTr("1 new site selected.") : qsTr("%1 new sites selected.").arg(count)) + " " + qsTr("They use %1's receiver and settings.").arg(screen.cardField("title"));
        }
        if (screen.noImportableSiteReason().length > 0)
            return qsTr("No site RadioReference lists for this system can be imported.");
        if (count <= 1)
            return qsTr("Select one site, or several to save each as its own system on one card.");
        return qsTr("%1 sites selected. Each is saved as its own system on one card.").arg(count);
    }

    function clearNotice() {
        screen.notice = "";
        screen.noticeIsProblem = false;
    }

    // ---- Actions on the model ----
    // The account check lives in RadioReferenceAccountEditor, shared with
    // Settings: its fields and its Check button submit it.

    function findByZip() {
        screen.clearNotice();
        InputMethod.hide();
        if (screen.rrLive())
            radioReference.lookupZip(zipField.text);
    }

    function findBySid() {
        screen.clearNotice();
        InputMethod.hide();
        var sid = parseInt(sidField.text, 10);
        if (!isNaN(sid) && sid > 0 && screen.rrLive())
            radioReference.loadSystem(sid);
    }

    function openSystem(sid) {
        screen.clearNotice();
        if (screen.rrLive())
            radioReference.loadSystem(sid);
    }

    function browseCountries() {
        if (screen.rrLive())
            radioReference.loadCountries();
        countrySheet.visible = true;
    }

    function chooseCountry(row) {
        screen.browseCoid = row.coid;
        screen.browseCountryName = row.name;
        screen.browseStid = -1;
        screen.browseStateName = "";
        screen.browseCtid = -1;
        screen.browseCountyName = "";
        stateSheet.searchText = "";
        countySheet.searchText = "";
        countrySheet.visible = false;
        screen.browseStates();
    }

    function browseStates() {
        if (screen.rrLive())
            radioReference.loadCountryStates(screen.browseCoid);
        stateSheet.visible = true;
    }

    function chooseState(row) {
        screen.browseStid = row.stid;
        screen.browseStateName = row.name;
        screen.browseCtid = -1;
        screen.browseCountyName = "";
        countySheet.searchText = "";
        stateSheet.visible = false;
        screen.browseCounties();
    }

    function browseCounties() {
        if (screen.browseStid < 0)
            return;
        if (screen.rrLive())
            radioReference.loadStateCounties(screen.browseStid);
        countySheet.visible = true;
    }

    function chooseCounty(row) {
        screen.browseCtid = row.ctid;
        screen.browseCountyName = row.name;
        countySheet.visible = false;
        screen.clearNotice();
        if (screen.rrLive())
            radioReference.loadCountySystems(screen.browseCtid);
    }

    // getStateInfo answers with the whole state's system list, so this is one
    // round trip rather than a county the user would have to guess at first.
    function findStatewide() {
        if (screen.browseStid < 0)
            return;
        screen.clearNotice();
        if (screen.rrLive())
            radioReference.loadStateSystems(screen.browseStid);
    }

    function doImport() {
        if (!screen.planOk() || !screen.rrLive() || screen.importing)
            return;
        // -1: this screen never writes a saved system. The wizard owns that, and
        // it is the half that knows whether it is editing a row or adding one.
        var result = radioReference.performImport(screen.plan, screen.addMode ? screen.addTarget.title : screen.systemName(), -1);
        if (result.pending === true) {
            screen.clearNotice();
            screen.failureUnsaid = false;
            screen.importRequest = result.id;
            // The button that had the keyboard is off now.
            back.forceActiveFocus();
            return;
        }
        screen.finishImport(result);
    }

    function finishImport(result) {
        if (result.ok !== true) {
            var text = result.detail ? result.detail : result.error === "import" ? qsTr("The generated files could not be added to your library.") : qsTr("The import could not be completed.");
            // A batch whose rollback left files behind: the library removes them at its next start (#962).
            if (result.cleanupFailed === true)
                text += " " + qsTr("Some of them could not be removed yet; they are removed the next time DSD-neo starts.");
            screen.showFailure(text);
            return;
        }
        if (screen.addMode) {
            screen.sitesImported(result);
            return;
        }
        zipField.text = "";
        sidField.text = "";
        screen.sourceMode = 0;
        screen.imported(result);
    }

    /**
     * Open on a saved card's system to add sites to it (#962). @a target is
     * Main's addSitesTarget(). Call after reset().
     */
    function openForAddSites(target) {
        screen.addTarget = target;
        screen.loadAddTarget();
    }

    function loadAddTarget() {
        screen.clearNotice();
        if (screen.rrLive() && screen.addMode)
            radioReference.loadSystem(screen.addTarget.rrSid);
    }

    // The card changed while sites were chosen (#962): take it as it is now.
    // Sites it has saved since leave the selection; another system (its
    // first site re-imported meanwhile) is loaded afresh.
    function retarget(target) {
        // The card is gone: nothing to add sites to any more, so nothing to review.
        if (target === null) {
            screen.cardGone = true;
            screen.refreshPlan();
            return;
        }
        var reload = target.rrSid !== screen.addTarget.rrSid;
        screen.addTarget = target;
        if (reload) {
            // The reason nothing was saved stays on screen through the reload.
            var notice = screen.notice;
            var problem = screen.noticeIsProblem;
            screen.selectedSites = [];
            screen.loadAddTarget();
            screen.notice = notice;
            screen.noticeIsProblem = problem;
            return;
        }
        screen.selectedSites = screen.selectedSites.filter(function (index) {
            return !screen.siteUnavailable(index);
        });
        screen.refreshPlan();
    }

    // Main could not save the sites; the screen stays on them for another try.
    function showAddFailure(message) {
        screen.showFailure(message);
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    // One level of the place hierarchy — country, state, county — as a capped,
    // scrolling list over the standard sheet. Inline because the three levels
    // below are its only consumers and always will be: no other screen browses
    // places.
    //
    // Keep long browse lists bounded inside ModalSheet's outer scroll area so
    // browsing rows does not immediately scroll the title out of sight. The
    // outer sheet additionally handles short windows and the soft keyboard.
    component BrowseSheet: ModalSheet {
        id: browseSheet

        /** Section label above the list. */
        property string title: ""
        /** The rows to offer: objects carrying `name` and the key named by idKey. */
        property var rows: []
        /** Which key on a row holds its id — "coid", "stid", "ctid". */
        property string idKey: ""
        /** The id chosen at this level, highlighted in the list; -1 when none is. */
        property int selectedId: -1
        /** Whether a row can be tapped. Off while a request is running. */
        property bool rowsEnabled: true
        property alias searchText: placeSearch.text
        readonly property string foldedQuery: textOrder.fold(searchText.trim())
        readonly property var filteredRows: (rows || []).filter(function (row) {
            return textOrder.fold(String(row.name)).indexOf(foldedQuery) >= 0;
        })
        accessibleName: title
        PlexTextField {
            id: placeSearch
            objectName: "browseSearch"
            takesFind: true
            width: parent.width
            label: qsTr("Search %1").arg(browseSheet.title)
            placeholderText: label
        }

        /** Emitted with the tapped row. */
        signal chosen(var row)

        MicroLabel {
            text: browseSheet.title
        }

        Item {
            width: parent.width
            // ModalSheet owns scrolling; retain every choice in its content extent.
            height: listColumn.height
            visible: browseSheet.filteredRows.length > 0

            Column {
                id: listColumn

                width: parent.width

                Repeater {
                    model: browseSheet.filteredRows

                    Item {
                        id: sheetRow
                        // Issue #902: its reach for the keyboard (PressGate).
                        readonly property bool inReach: Navigation.allows(sheetRow) && sheetRow.visible
                        required property int index
                        objectName: "browseRow" + index

                        required property var modelData

                        width: listColumn.width
                        height: Math.max(Theme.minimumTouchSize, placeLabel.implicitHeight + 24)
                        activeFocusOnTab: (navigationAllowed && visible && browseSheet.rowsEnabled) || activeFocus
                        Accessible.role: Accessible.RadioButton
                        Accessible.name: !navigationAllowed || !visible ? "" : modelData.name
                        Accessible.focusable: navigationAllowed && visible
                        readonly property bool navigationAllowed: Navigation.allows(sheetRow)
                        Accessible.ignored: !navigationAllowed || !visible
                        Accessible.checkable: true
                        Accessible.checked: modelData[browseSheet.idKey] === browseSheet.selectedId
                        Accessible.onPressAction: choose()
                        function choose() {
                            if (browseSheet.rowsEnabled && Navigation.allows(sheetRow) && sheetRow.visible)
                                browseSheet.chosen(modelData);
                        }
                        Keys.onPressed: function (event) {
                            if (Navigation.activationPress(event, Window.activeFocusItem))
                                choose();
                        }
                        Keys.onReleased: function (event) {
                            Navigation.activationRelease(event);
                        }
                        FocusFrame {}
                        Text {
                            id: placeLabel
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.verticalCenter: parent.verticalCenter
                            text: sheetRow.modelData.name
                            // A RadioReference place name: drawn as written.
                            textFormat: Text.PlainText
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(15)
                            color: sheetRow.modelData[browseSheet.idKey] === browseSheet.selectedId ? Theme.cyan : Theme.textPrimary
                            wrapMode: Text.Wrap
                        }

                        GatedTapHandler {
                            enabled: browseSheet.rowsEnabled
                            onAllowedTap: sheetRow.choose()
                        }
                    }
                }
            }
        }

        ReadableText {
            objectName: "browseEmptyState"
            width: parent.width
            visible: browseSheet.filteredRows.length === 0
            text: radioReference.busy && (browseSheet.rows || []).length === 0 ? qsTr("Loading…") : browseSheet.searchText.trim().length > 0 ? qsTr("No matches") : qsTr("Nothing to show")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(13)
            color: Theme.textSubdued
        }
    }

    // One browse row: label left, current choice and caret right.
    component BrowseRow: DisclosureRow {
        property string value: ""
        subtitle: value
    }

    // Header: back chevron, title.
    Item {
        id: header

        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Theme.screenPadding
        height: 46

        IconButton {
            id: back
            icon: "back"
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            objectName: "radioReferenceBack"
            onClicked: screen.requestClose()
        }

        ReadableText {
            heading: true
            anchors.left: back.right
            anchors.leftMargin: 14
            anchors.verticalCenter: parent.verticalCenter
            text: screen.addMode ? qsTr("Add sites") : qsTr("RadioReference")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(22)
            font.weight: Font.Bold
            font.letterSpacing: -0.22
            color: Theme.textPrimary
        }
    }

    // One line for both the model's error and this screen's own outcome; the
    // model's wins, because it reports the thing that just failed.
    ReadableText {
        id: noticeLine

        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
        objectName: "radioReferenceNotice"

        anchors.top: header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.topMargin: 4
        anchors.leftMargin: Theme.screenPadding
        anchors.rightMargin: Theme.screenPadding
        visible: text.length > 0
        // The auth wording names only what the user can fix here, which is the
        // same set the form offers: a build that bakes the application key in,
        // with no override stored, leaves username and password as the two
        // possible culprits.
        text: radioReference.errorIsSubscription ? qsTr("This account's RadioReference premium subscription has expired.") : radioReference.errorIsAuth ? (screen.offersAppKey ? qsTr("RadioReference did not accept that username, password or application key.") : qsTr("RadioReference did not accept that username or password.")) : radioReference.errorText.length > 0 ? radioReference.errorText : screen.savingRefresh ? qsTr("Saving the refreshed file…") : screen.notice.length > 0 ? screen.notice : screen.savedPasswordNotice
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: (radioReference.errorText.length > 0 || (!screen.savingRefresh && (screen.noticeIsProblem || (screen.notice.length === 0 && screen.savedPasswordNotice.length > 0)))) ? Theme.magenta : Theme.textSubdued
        wrapMode: Text.Wrap
    }

    PlexFlickable {
        id: body

        anchors.top: noticeLine.visible ? noticeLine.bottom : header.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: importButton.visible ? importButton.top : parent.bottom
        anchors.topMargin: 6
        anchors.bottomMargin: 14
        contentHeight: content.height + 2 * Theme.screenPadding
        clip: true

        Column {
            id: content

            x: (parent.width - width) / 2
            y: Theme.screenPadding
            width: Math.min(Theme.formWidth, parent.width - 2 * Theme.screenPadding)
            spacing: Theme.gap
            // Deliberately NOT `enabled: !radioReference.busy`. `enabled` is
            // hierarchical, so binding it on a container fights the explicit
            // `enabled` bindings on the buttons inside — Qt reports that as a
            // binding loop, and only at run time on device, never in the
            // offscreen QML suite. The buttons carry the busy term themselves
            // instead, and a tap that does slip through during a request is
            // harmless: every action starts with startBatch(), which cancels
            // what is in flight and bumps the generation so the superseded
            // reply is dropped.

            // ---- Credentials gate ----
            // Every user authenticates with their own RadioReference account and
            // needs their own premium subscription; nothing is pooled. The
            // password lives in the model for the app session, and on Android
            // also encrypted on the device once the user turns Remember
            // password on (rrSavedPassword, issue #1160). A password manager
            // the user runs may offer to save it once RadioReference accepts it
            // (signInAutofill), and that copy is the password manager's.
            DisclosureRow {
                objectName: "radioReferenceChangeAccount"
                width: parent.width
                visible: radioReference.credentialsReady && !screen.systemLoaded
                showCaret: false
                // Filled credentials do not prove a successful account check.
                title: credentialsCard.visible ? qsTr("Account: %1 · Done").arg(prefs.rrUsername) : qsTr("Account: %1 · Change").arg(prefs.rrUsername)
                tapEnabled: !radioReference.busy
                onTapped: {
                    Navigation.clearInput(screen.Window.window);
                    screen.accountEditorOpen = !credentialsCard.visible;
                }
            }

            // Username and password lead, the way every sign-in form does. The
            // application key comes last and only where the user is the one who
            // supplies it — see offersAppKey.
            UiPanel {
                id: credentialsCard

                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                objectName: "radioReferenceCredentials"

                width: parent.width
                // credentialsReady means the fields are FILLED, not accepted —
                // so an account failure reopens the form, or the password
                // would have nowhere left to be retyped. Both account
                // errors qualify: auth wants a correction, an expired
                // subscription wants a different account. The form also stays
                // up through the check itself, so a password manager watching
                // the fields sees them until the verdict, and hides once
                // RadioReference has accepted them.
                visible: screen.accountEditorOpen || !radioReference.credentialsReady || radioReference.checkingAccount || radioReference.errorIsAuth || radioReference.errorIsSubscription || rrSavedPassword.notDeleted
                height: credentialsColumn.height + 2 * Theme.cardPadding

                Column {
                    id: credentialsColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: Theme.cardPadding
                    spacing: 10

                    MicroLabel {
                        text: qsTr("RadioReference account")
                    }

                    // The notice line above reports a failed check, so the
                    // form's own result line says only checking and verified.
                    RadioReferenceAccountEditor {
                        width: parent.width
                        active: screen.visible && !screen.importing
                        enabled: !screen.importing
                        showsFailures: false
                        usernameLabel: qsTr("RadioReference username")
                        appKeyLabel: qsTr("RadioReference application key")
                        appKeyHeading: qsTr("Application key")
                    }
                }
            }

            // ---- Where to look ----
            // Hidden while a system is loaded: the screen is a drill-down, and
            // showing the search controls above a system being configured made
            // it read as two screens at once — searching from there fetched a
            // results list that stayed invisible behind the loaded system.
            UiPanel {
                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                objectName: "radioReferenceSourcePanel"

                width: parent.width
                visible: radioReference.credentialsReady && !screen.systemLoaded && !screen.addMode
                height: sourceColumn.height + 2 * Theme.cardPadding

                Column {
                    id: sourceColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: Theme.cardPadding
                    spacing: 10

                    MicroLabel {
                        text: qsTr("Find a system")
                    }

                    SegmentedControl {
                        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                        objectName: "radioReferenceSourcePicker"

                        width: parent.width
                        model: [qsTr("Zip code"), qsTr("Browse"), qsTr("System ID")]
                        currentIndex: screen.sourceMode
                        onSelected: function (index) {
                            screen.sourceMode = index;
                        }
                    }

                    OutlineButton {
                        objectName: "radioReferenceNearby"
                        width: parent.width
                        text: qsTr("Use my location")
                        visible: decoderHost.locationSupported
                        enabled: !radioReference.busy
                        onClicked: radioReference.lookupNearby()
                    }

                    // Zip code
                    Row {
                        width: parent.width
                        visible: screen.sourceMode === 0
                        spacing: 10

                        PlexTextField {
                            id: zipField
                            label: qsTr("ZIP code")

                            // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                            objectName: "radioReferenceZipField"

                            width: parent.width - zipGo.width - 10
                            mono: true
                            placeholderText: qsTr("e.g. 12345")
                            inputMethodHints: Qt.ImhDigitsOnly
                            // A leading-zero zip resolves correctly as an int, so
                            // the validator is only here to stop a stray letter
                            // from a hardware keyboard.
                            input.validator: IntValidator {
                                bottom: 0
                                top: 99999
                            }
                            onAccepted: screen.findByZip()
                        }

                        OutlineButton {
                            id: zipGo

                            // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                            objectName: "radioReferenceZipGo"

                            width: 96
                            inputValid: zipField.text.length > 0
                            enabled: !radioReference.busy && (inputValid || Navigation.composing)
                            text: qsTr("Find")
                            onClicked: screen.findByZip()
                        }
                    }

                    // Browse
                    Column {
                        width: parent.width
                        visible: screen.sourceMode === 1
                        spacing: 0

                        BrowseRow {
                            objectName: "radioReferenceCountryRow"
                            title: qsTr("Country")
                            value: screen.browseCountryName
                            showDivider: true
                            enabled: !radioReference.busy
                            onTapped: screen.browseCountries()
                        }

                        BrowseRow {
                            objectName: "radioReferenceStateRow"
                            title: qsTr("State")
                            value: screen.browseStateName.length > 0 ? screen.browseStateName : qsTr("Choose")
                            showDivider: true
                            enabled: !radioReference.busy
                            onTapped: screen.browseStates()
                        }

                        BrowseRow {
                            objectName: "radioReferenceCountyRow"
                            title: qsTr("County")
                            value: screen.browseCountyName.length > 0 ? screen.browseCountyName : qsTr("Choose")
                            enabled: !radioReference.busy && screen.browseStid >= 0
                            onTapped: screen.browseCounties()
                        }
                    }

                    OutlineButton {
                        width: parent.width
                        visible: screen.sourceMode === 1 && screen.browseStid >= 0
                        enabled: !radioReference.busy
                        text: qsTr("Every system in %1").arg(screen.browseStateName)
                        onClicked: screen.findStatewide()
                    }

                    // System ID
                    Row {
                        width: parent.width
                        visible: screen.sourceMode === 2
                        spacing: 10

                        PlexTextField {
                            id: sidField
                            label: qsTr("RadioReference system ID")

                            // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                            objectName: "radioReferenceSidField"

                            width: parent.width - sidGo.width - 10
                            mono: true
                            placeholderText: qsTr("RadioReference system ID")
                            inputMethodHints: Qt.ImhDigitsOnly
                            input.validator: IntValidator {
                                bottom: 1
                                top: 999999
                            }
                            onAccepted: screen.findBySid()
                        }

                        OutlineButton {
                            id: sidGo

                            width: 96
                            inputValid: sidField.text.length > 0
                            enabled: !radioReference.busy && (inputValid || Navigation.composing)
                            text: qsTr("Open")
                            onClicked: screen.findBySid()
                        }
                    }
                }
            }

            // ---- Systems found ----
            UiPanel {
                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                objectName: "radioReferenceSystemList"

                width: parent.width
                visible: radioReference.systems.length > 0 && !screen.systemLoaded && !screen.addMode
                height: systemsColumn.height + Theme.cardPadding + 4

                Column {
                    id: systemsColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        text: qsTr("Systems")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    // A plain Column, not a list view: the body Flickable already
                    // scrolls this, and a list inside it would fight it for the
                    // drag.
                    Repeater {
                        model: radioReference.systems

                        DisclosureRow {
                            id: systemRow

                            required property var modelData
                            required property int index

                            title: systemRow.modelData.name
                            subtitle: systemRow.modelData.city.length > 0 ? systemRow.modelData.city + " · SID " + systemRow.modelData.sid : "SID " + systemRow.modelData.sid
                            showDivider: systemRow.index < radioReference.systems.length - 1
                            tapEnabled: !radioReference.busy
                            onTapped: screen.openSystem(systemRow.modelData.sid)
                        }
                    }
                }
            }

            // ---- Back to the find stage ----
            // The drill-down's way out: a loaded system replaces the find panel
            // and the results list, and this row is what puts them back. The
            // model keeps the results across closeSystem(), so "back, pick the
            // next one" is one tap — the loop for importing several systems
            // from one search.
            Item {
                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                id: backToResults
                // Issue #902: its reach for the keyboard (PressGate).
                readonly property bool inReach: Navigation.allows(backToResults) && backToResults.visible
                objectName: "radioReferenceBackToResults"
                Accessible.role: Accessible.Button
                Accessible.name: !navigationAllowed || !visible ? "" : radioReference.systems.length > 0 ? qsTr("All systems") : qsTr("Search")
                Accessible.focusable: navigationAllowed && visible
                readonly property bool navigationAllowed: Navigation.allows(backToResults)
                Accessible.ignored: !navigationAllowed || !visible
                Accessible.onPressAction: goBack()
                // Held while it has the focus (see OutlineButton).
                activeFocusOnTab: (Navigation.allows(backToResults) && visible && !radioReference.busy) || activeFocus
                Keys.onPressed: function (event) {
                    if (Navigation.activationPress(event, Window.activeFocusItem))
                        goBack();
                }
                Keys.onReleased: function (event) {
                    Navigation.activationRelease(event);
                }
                FocusFrame {}
                function goBack() {
                    if (radioReference.busy || !Navigation.allows(backToResults) || !backToResults.visible)
                        return;
                    Navigation.commitComposing(false);
                    screen.leaveSystem(function () {
                        screen.giveUpImport();
                        screen.clearNotice();
                        if (screen.rrLive())
                            radioReference.closeSystem();
                    });
                }

                width: parent.width
                height: Math.max(48, Theme.fontSize(14) + 24)
                // Add sites (#962) came for one system: Back closes instead.
                visible: screen.systemLoaded && !screen.addMode
                opacity: radioReference.busy ? 0.5 : 1.0

                Row {
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 8

                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: "‹"
                        font.pixelSize: Theme.fontSize(22)
                        color: Theme.cyan
                    }

                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        // Named after where it lands: the results list when one
                        // is in hand, otherwise the find-a-system panel.
                        text: radioReference.systems.length > 0 ? qsTr("All systems") : qsTr("Search")
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(14)
                        font.weight: Font.DemiBold
                        color: Theme.cyan
                    }
                }

                GatedTapHandler {
                    enabled: !radioReference.busy
                    onAllowedTap: {
                        backToResults.goBack();
                    }
                }
            }

            // Add sites (#962) loads one system and has no search to go back to:
            // a load that failed is tried again from here.
            OutlineButton {
                objectName: "radioReferenceAddRetry"
                width: parent.width
                visible: screen.addMode && !screen.systemLoaded && !radioReference.busy && radioReference.credentialsReady
                enabled: !radioReference.busy
                text: qsTr("Try again")
                onClicked: screen.loadAddTarget()
            }

            // ---- The system ----
            UiPanel {
                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                objectName: "radioReferenceSystemPanel"

                width: parent.width
                visible: screen.systemLoaded
                height: systemColumn.height + 2 * Theme.cardPadding

                Column {
                    id: systemColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: Theme.cardPadding
                    spacing: 8

                    ReadableText {
                        width: parent.width
                        text: screen.systemName()
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(17)
                        font.weight: Font.Bold
                        color: Theme.textPrimary
                        wrapMode: Text.Wrap
                    }

                    ReadableText {
                        width: parent.width
                        text: {
                            var details = radioReference.systemDetails;
                            var parts = [];
                            if (details.typeDescr !== undefined && String(details.typeDescr).length > 0)
                                parts.push(details.typeDescr);
                            if (details.flavorDescr !== undefined && String(details.flavorDescr).length > 0)
                                parts.push(details.flavorDescr);
                            return parts.join(" · ");
                        }
                        font.family: Theme.mono
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSubdued
                        wrapMode: Text.Wrap
                    }

                    ReadableText {
                        width: parent.width
                        visible: radioReference.talkgroupSummary.count !== undefined
                        text: {
                            var summary = radioReference.talkgroupSummary;
                            var line = summary.count === 1 ? qsTr("1 talkgroup") : qsTr("%1 talkgroups").arg(summary.count);
                            if (summary.encCount > 0)
                                line += " · " + qsTr("%1 encrypted").arg(summary.encCount);
                            var categories = summary.categories !== undefined ? summary.categories : [];
                            if (categories.length > 0)
                                line += " · " + qsTr("%1 categories").arg(categories.length);
                            return line;
                        }
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                        color: Theme.textSecondary
                        wrapMode: Text.Wrap
                    }
                }
            }

            // ---- Sites, or repeaters ----
            UiPanel {
                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                objectName: "radioReferenceSiteList"

                width: parent.width
                visible: screen.systemLoaded && radioReference.sites.length > 0
                height: sitesColumn.height + Theme.cardPadding + 4

                Column {
                    id: sitesColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        text: radioReference.conventional ? qsTr("Repeaters") : screen.siteMultiSelect ? qsTr("Sites") : qsTr("Site")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    PlexTextField {
                        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                        objectName: "radioReferenceSiteSearch"
                        takesFind: true

                        width: parent.width - 2 * Theme.cardPadding
                        x: Theme.cardPadding
                        placeholderText: radioReference.conventional ? qsTr("Search repeaters") : qsTr("Search sites")
                        enabled: !screen.importing
                        text: screen.siteSearch
                        onTextChanged: screen.siteSearch = text
                    }

                    // The column runs at spacing 0 so the site rows sit flush;
                    // the controls under the search field keep the 10 px the
                    // card's other controls are spaced by, and its padding.
                    Item {
                        width: parent.width
                        height: 10
                    }

                    // Several sites at once (#962): Select all (the shown ones while
                    // the search filters) and Clear, inset like the search field.
                    Row {
                        objectName: "radioReferenceSelectRow"
                        x: Theme.cardPadding
                        width: parent.width - 2 * Theme.cardPadding
                        spacing: 10
                        visible: radioReference.trunked && !screen.editing && radioReference.sites.length > 1

                        OutlineButton {
                            objectName: "radioReferenceSelectAll"
                            width: (parent.width - parent.spacing) / 2
                            enabled: !radioReference.busy && !screen.importing && screen.addableRows.length > 0
                            text: screen.siteSearch.trim().length > 0 ? qsTr("Select %1 shown").arg(screen.addableRows.length) : qsTr("Select all")
                            onClicked: screen.selectShown()
                        }
                        OutlineButton {
                            objectName: "radioReferenceClearSelection"
                            width: (parent.width - parent.spacing) / 2
                            enabled: !radioReference.busy && !screen.importing && screen.selectedSites.length > 0
                            text: qsTr("Clear")
                            onClicked: screen.clearSelection()
                        }
                    }

                    ReadableText {
                        objectName: "radioReferenceSiteCount"
                        width: parent.width
                        leftPadding: Theme.cardPadding
                        rightPadding: Theme.cardPadding
                        topPadding: 8
                        bottomPadding: 6
                        visible: radioReference.trunked && !screen.editing
                        text: screen.selectionText()
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSubdued
                        wrapMode: Text.Wrap
                    }

                    // Two things a conventional import has to say, because
                    // neither is guessable from the list itself. The third — which
                    // radios can scan the repeaters — rides in plan.warnings with
                    // every other warning.

                    ReadableText {
                        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                        objectName: "radioReferenceRepeaterCount"

                        width: parent.width
                        leftPadding: Theme.cardPadding
                        rightPadding: Theme.cardPadding
                        bottomPadding: 6
                        visible: radioReference.conventional
                        text: qsTr("%1 repeater(s) selected").arg(screen.selectedSites.length)
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSubdued
                        wrapMode: Text.Wrap
                    }

                    ReadableText {
                        width: parent.width
                        leftPadding: Theme.cardPadding
                        rightPadding: Theme.cardPadding
                        bottomPadding: 6
                        visible: radioReference.conventional
                        objectName: "radioReferenceRepeaterHint"
                        text: qsTr("One selected repeater tunes directly. Multiple selected repeaters are saved as one scanning system.")
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSubdued
                        wrapMode: Text.Wrap
                    }

                    // What a row reads of its node: the height of the site's lines in it.
                    component SiteNode: Item {
                        property real linesHeight: 0
                    }
                    Repeater {
                        model: screen.shownRows

                        Item {
                            id: siteRow

                            required property var modelData

                            readonly property bool chosen: screen.siteSelected(siteRow.modelData.index)
                            // Add sites (#962): already on the card, so not offered.
                            readonly property bool saved: screen.siteSaved(siteRow.modelData.index)
                            // Its id names another site too, so no import takes it.
                            readonly property bool shared: screen.siteShared(siteRow.modelData.index)
                            // Add sites: no RadioReference id, so it cannot join the card.
                            readonly property bool noId: screen.siteNoId(siteRow.modelData.index)
                            readonly property bool unavailable: saved || shared || noId
                            readonly property bool navigationAllowed: Navigation.allows(siteRow)
                            // The row's accessible node and keyboard stop: a site to pick, or a
                            // site Add sites does not offer. Only the one that applies exists, so
                            // a row that takes no pick carries no press or toggle action, which Qt
                            // offers for any item with the handler whatever its role.
                            readonly property Item node: siteNode.item as Item

                            width: sitesColumn.width
                            height: Math.max(Theme.minimumTouchSize, (siteNode.item ? (siteNode.item as SiteNode).linesHeight : 0) + 24)
                            // The root gates itself too, as CallRow does: covered, nothing of it is in the tree.
                            Accessible.ignored: !navigationAllowed || !visible
                            // A focus given to the row is passed on to its node.
                            onActiveFocusChanged: {
                                if (activeFocus && siteRow.node)
                                    siteRow.node.forceActiveFocus();
                            }
                            function choose() {
                                if (!radioReference.busy && !screen.importing && !siteRow.unavailable && Navigation.allows(siteRow) && siteRow.visible)
                                    screen.toggleSite(modelData.index);
                            }

                            // Sized by binding to the row, not anchored.
                            Loader {
                                id: siteNode
                                width: siteRow.width
                                height: siteRow.height
                                sourceComponent: siteRow.unavailable ? unavailableSiteNode : selectableSiteNode
                            }

                            // The site's lines, inside whichever node the row has.
                            Component {
                                id: siteLinesComponent

                                Column {
                                    spacing: 3

                                    Text {
                                        width: parent.width
                                        // A conventional repeater has no meaningful
                                        // site number — the value is a DMR-ID-like
                                        // identifier — so it is named, not numbered.
                                        text: radioReference.conventional ? siteRow.modelData.site.descr : Util.fill(qsTr("Site %1 · %2"), [siteRow.modelData.site.siteNumber, siteRow.modelData.site.descr])
                                        // RadioReference's own words, this line and the next.
                                        textFormat: Text.PlainText
                                        font.family: Theme.sans
                                        font.pixelSize: Theme.fontSize(15)
                                        font.weight: Font.DemiBold
                                        color: siteRow.unavailable ? Theme.textSubdued : siteRow.chosen ? Theme.cyan : Theme.textPrimary
                                        wrapMode: Text.Wrap
                                    }

                                    Text {
                                        width: parent.width
                                        // The colour code is shown to help pick a
                                        // repeater and goes into no file: dsd_opts
                                        // has no field for it, because DMR reads it
                                        // off air.
                                        text: {
                                            var site = siteRow.modelData.site;
                                            if (radioReference.conventional) {
                                                var parts = [];
                                                if (site.freqMhz.length > 0)
                                                    parts.push(site.freqMhz + " MHz");
                                                if (site.colorCode.length > 0)
                                                    parts.push(qsTr("CC %1").arg(site.colorCode));
                                                if (siteRow.shared)
                                                    parts.unshift(qsTr("Cannot be told apart"));
                                                return parts.join(" · ");
                                            }
                                            var line = site.freqCount === 1 ? qsTr("1 frequency") : qsTr("%1 frequencies").arg(site.freqCount);
                                            if (site.controlFreqMhz.length > 0)
                                                line += " · " + qsTr("control %1 MHz").arg(site.controlFreqMhz);
                                            if (siteRow.saved)
                                                line = qsTr("Saved") + " · " + line;
                                            else if (siteRow.shared)
                                                line = qsTr("Cannot be told apart") + " · " + line;
                                            else if (siteRow.noId)
                                                line = qsTr("No RadioReference ID") + " · " + line;
                                            return line;
                                        }
                                        textFormat: Text.PlainText
                                        font.family: Theme.sans
                                        font.pixelSize: Theme.fontSize(12)
                                        color: Theme.textSubdued
                                        wrapMode: Text.Wrap
                                    }
                                }
                            }

                            // A site to pick: a check box, or a radio button under the wizard's Edit.
                            Component {
                                id: selectableSiteNode

                                SiteNode {
                                    id: pickNode
                                    objectName: "radioReferenceSiteNode"

                                    // The row the node stands for (tests reach a row's state through it).
                                    readonly property Item row: siteRow
                                    linesHeight: pickLines.item ? (pickLines.item as Item).implicitHeight : 0
                                    readonly property bool navigationAllowed: Navigation.allows(pickNode)
                                    // Issue #902: its reach for the keyboard (PressGate).
                                    readonly property bool inReach: navigationAllowed && visible

                                    activeFocusOnTab: (navigationAllowed && visible && !radioReference.busy && !screen.importing) || activeFocus
                                    Accessible.role: screen.siteMultiSelect ? Accessible.CheckBox : Accessible.RadioButton
                                    Accessible.name: !navigationAllowed || !visible ? "" : siteRow.modelData.site.descr
                                    Accessible.focusable: navigationAllowed && visible
                                    // The site's lines as shown (issue #782): its number and its frequencies.
                                    Accessible.description: !navigationAllowed || !visible ? "" : Util.shownText(pickLines.item)
                                    Accessible.ignored: !navigationAllowed || !visible
                                    Accessible.checkable: true
                                    Accessible.checked: siteRow.chosen
                                    Accessible.onPressAction: siteRow.choose()
                                    // A client that toggles a check box instead of pressing it.
                                    Accessible.onToggleAction: siteRow.choose()
                                    Keys.onPressed: function (event) {
                                        if (Navigation.activationPress(event, Window.activeFocusItem))
                                            siteRow.choose();
                                    }
                                    Keys.onReleased: function (event) {
                                        Navigation.activationRelease(event);
                                    }
                                    FocusFrame {}
                                    Loader {
                                        id: pickLines
                                        anchors.left: parent.left
                                        anchors.right: pickMark.left
                                        anchors.leftMargin: Theme.cardPadding
                                        anchors.rightMargin: 12
                                        anchors.verticalCenter: parent.verticalCenter
                                        sourceComponent: siteLinesComponent
                                    }

                                    // A filled dot rather than a checkbox: this UI has no
                                    // checkbox component, and the chosen row's title
                                    // already turns cyan.
                                    Rectangle {
                                        id: pickMark

                                        anchors.right: parent.right
                                        anchors.rightMargin: Theme.cardPadding
                                        anchors.verticalCenter: parent.verticalCenter
                                        width: 18
                                        height: 18
                                        radius: screen.siteMultiSelect ? 3 : 9
                                        color: siteRow.chosen ? Theme.cyan : "transparent"
                                        border.width: 1
                                        border.color: siteRow.chosen ? Theme.cyan : Theme.controlBorder
                                    }

                                    GatedTapHandler {
                                        enabled: !radioReference.busy && !screen.importing
                                        onAllowedTap: siteRow.choose()
                                    }
                                }
                            }

                            // A site Add sites does not offer (on the card, or not told apart):
                            // read, not operated. No action, no Tab stop, no mark.
                            Component {
                                id: unavailableSiteNode

                                SiteNode {
                                    id: readNode
                                    objectName: "radioReferenceSiteNode"

                                    // The row the node stands for (tests reach a row's state through it).
                                    readonly property Item row: siteRow
                                    linesHeight: readLines.item ? (readLines.item as Item).implicitHeight : 0
                                    readonly property bool navigationAllowed: Navigation.allows(readNode)
                                    readonly property bool inReach: navigationAllowed && visible

                                    activeFocusOnTab: false
                                    // Qt keeps a static text focusable with a SetFocus action: a Pane while unreachable.
                                    Accessible.role: !navigationAllowed || !visible ? Accessible.Pane : Accessible.StaticText
                                    Accessible.name: !navigationAllowed || !visible ? "" : siteRow.modelData.site.descr
                                    Accessible.focusable: navigationAllowed && visible
                                    Accessible.description: !navigationAllowed || !visible ? "" : Util.shownText(readLines.item)
                                    Accessible.ignored: !navigationAllowed || !visible
                                    Loader {
                                        id: readLines
                                        // The same width as a selectable row's lines, so the text wraps alike.
                                        anchors.left: parent.left
                                        anchors.right: parent.right
                                        anchors.leftMargin: Theme.cardPadding
                                        anchors.rightMargin: Theme.cardPadding + 18 + 12
                                        anchors.verticalCenter: parent.verticalCenter
                                        sourceComponent: siteLinesComponent
                                    }
                                }
                            }

                            // Inset on both sides to the card's content: the
                            // row is the card's full width, and a divider run to
                            // its right edge met the card's border.
                            Rectangle {
                                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                                objectName: "radioReferenceSiteDivider"

                                anchors.bottom: parent.bottom
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.leftMargin: Theme.cardPadding
                                anchors.rightMargin: Theme.cardPadding
                                height: 1
                                color: Theme.divider
                            }
                        }
                    }
                }
            }

            // ---- What to generate ----
            UiPanel {
                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                objectName: "radioReferenceOptions"

                width: parent.width
                visible: screen.systemLoaded
                height: optionsColumn.height + Theme.cardPadding + 4

                Column {
                    id: optionsColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.topMargin: Theme.cardPadding
                    spacing: 0

                    MicroLabel {
                        text: qsTr("Import options")
                        leftPadding: Theme.cardPadding
                        bottomPadding: 6
                    }

                    DisclosureRow {
                        objectName: "radioReferencePartialEncRow"
                        // Add sites that reuses the card's list (#962) generates none.
                        visible: screen.cardField("reuseGroupPath").length === 0
                        title: screen.encryptionPolicies[screen.encryptionPolicy - 1]
                        subtitle: screen.encryptionPolicy === 1 ? qsTr("Individual calls follow your listening policy and available decryption keys.") : qsTr("Exclude these talkgroups entirely, including their unencrypted calls. Adding keys will not unblock them.")
                        showDivider: screen.isP25 || screen.isEdacs
                        tapEnabled: !screen.importing
                        onTapped: encryptionPolicyChoices.open(qsTr("Listening policy"), screen.encryptionPolicies, function (index) {
                            screen.encryptionPolicy = index + 1;
                        })
                    }

                    // A batch (#962): each site follows its own record unless one
                    // answer is chosen for all of them.
                    DisclosureRow {
                        objectName: "radioReferenceSimulcastChoice"
                        visible: screen.isP25 && screen.batchPlan
                        title: screen.simulcastChoices()[screen.simulcastOverride + 1]
                        // Counts of a batch that built; a blocked one has none to give.
                        subtitle: screen.planOk() ? qsTr("%1 of %2 selected sites are simulcast (LSM/QPSK) on RadioReference").arg(screen.planField("simulcastCount", 0)).arg(screen.planField("siteCount", 0)) : ""
                        showDivider: screen.isEdacs
                        tapEnabled: !screen.importing
                        onTapped: simulcastChoiceSheet.open(qsTr("Simulcast (LSM/QPSK)"), screen.simulcastChoices(), function (index) {
                            screen.simulcastOverride = index - 1;
                        }, screen.simulcastOverride + 1)
                    }

                    ToggleRow {
                        objectName: "radioReferenceSimulcastRow"
                        visible: screen.isP25 && !screen.batchPlan
                        title: qsTr("Simulcast (LSM/QPSK)")
                        subtitle: screen.recordSimulcast ? qsTr("Detected from the RadioReference site record") : qsTr("Turn on if standard P25 never locks here")
                        checked: screen.simulcast
                        enabled: !screen.importing
                        onToggled: function (state) {
                            screen.simulcastOverride = state ? 1 : 0;
                        }
                    }

                    ToggleRow {
                        objectName: "radioReferenceEskRow"
                        visible: screen.isEdacs
                        title: qsTr("ESK")
                        subtitle: screen.recordEsk ? qsTr("Detected from the RadioReference system flavor") : qsTr("EDACS scrambling — turn on if this system uses it")
                        checked: screen.esk
                        enabled: !screen.importing
                        onToggled: function (state) {
                            screen.eskOverride = state ? 1 : 0;
                        }
                    }
                }
            }

            // ---- Preview ----
            UiPanel {
                // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                objectName: "radioReferencePreview"

                width: parent.width
                visible: screen.systemLoaded
                height: previewColumn.height + 2 * Theme.cardPadding

                Column {
                    id: previewColumn

                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: Theme.cardPadding
                    spacing: 8

                    MicroLabel {
                        text: qsTr("What gets imported")
                    }

                    ReadableText {
                        objectName: "radioReferencePlanSummary"
                        width: parent.width
                        visible: screen.planOk()
                        text: {
                            var parts = [];
                            if (screen.batchPlan) {
                                parts.push(qsTr("%1 sites").arg(screen.planField("siteCount", 0)));
                                parts.push(screen.planField("decodeFlags", []).map(function (flag) {
                                    return Util.decodeLabel(flag);
                                }).join(", "));
                                if (screen.planField("trunking", false))
                                    parts.push(qsTr("trunked"));
                                return parts.join(" · ");
                            }
                            var freq = screen.planField("freqMhz", "");
                            if (freq.length > 0)
                                parts.push(freq + " MHz");
                            var flag = screen.planField("decodeFlag", "");
                            if (flag.length > 0)
                                parts.push(Util.decodeLabel(flag));
                            if (screen.planField("trunking", false))
                                parts.push(qsTr("trunked"));
                            if (screen.planField("scanList", false))
                                parts.push(qsTr("scanning system"));
                            return parts.join(" · ");
                        }
                        font.family: Theme.mono
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSecondary
                        wrapMode: Text.Wrap
                    }

                    ReadableText {
                        objectName: "radioReferencePlanFiles"
                        width: parent.width
                        visible: screen.planOk()
                        // A trunked import with no files (a TETRA system that
                        // lists no talkgroups) still follows calls: it does
                        // more than tune.
                        text: {
                            if (screen.batchPlan)
                                return screen.batchFilesText();
                            var files = [];
                            if (screen.planField("groupCsvText", "").length > 0)
                                files.push(qsTr("talkgroup list"));
                            if (screen.planField("chanCsvText", "").length > 0)
                                files.push(qsTr("channel map"));
                            if (files.length > 0)
                                return qsTr("Generates: %1").arg(files.join(" · "));
                            return screen.planField("trunking", false) ? qsTr("No files — the session follows calls from this control channel.") : qsTr("No files — the session simply tunes this frequency.");
                        }
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                        color: Theme.textSubdued
                        wrapMode: Text.Wrap
                    }

                    // Blocked: the reason, in magenta, with Import disabled
                    // rather than hidden so it is clear what is missing. An unmade
                    // site choice is the exception - it is a question, and it is
                    // also what a successful import leaves behind - so it is shown
                    // in the ordinary subdued text instead of the error colour.
                    ReadableText {
                        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                        objectName: "radioReferenceBlockedBanner"

                        width: parent.width
                        visible: screen.planBlockedReason().length > 0
                        // A batch names the site that blocks it (#962).
                        text: screen.planField("blockedSite", "").length > 0 ? Util.fill(qsTr("%1: %2"), [screen.planField("blockedSite", ""), screen.planBlockedReason()]) : screen.planBlockedReason()
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(13)
                        color: screen.planAwaitingSelection() ? Theme.textSubdued : Theme.magenta
                        wrapMode: Text.Wrap
                    }

                    ReadableText {
                        objectName: "radioReferenceTetraNote"
                        width: parent.width
                        visible: screen.isTetra
                        text: screen.tetraNote
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSubdued
                        wrapMode: Text.Wrap
                    }

                    // P25 advice: only a P25 system reads a band plan CSV.
                    ReadableText {
                        objectName: "radioReferenceBandplanNote"
                        width: parent.width
                        visible: screen.isP25 && radioReference.systemDetails.hasCustomBandplan === true
                        text: qsTr("This system publishes a custom band plan, which this import does not carry. Import a P25 band plan CSV (Imports → P25 band plan) if grants do not tune.")
                        font.family: Theme.sans
                        font.pixelSize: Theme.fontSize(12)
                        color: Theme.textSubdued
                        wrapMode: Text.Wrap
                    }

                    Repeater {
                        model: screen.batchPlan ? screen.batchWarnings() : screen.planWarnings()

                        ReadableText {
                            id: warningLine

                            // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
                            objectName: "radioReferencePlanWarning"

                            required property var modelData

                            width: previewColumn.width
                            text: "• " + warningLine.modelData
                            font.family: Theme.sans
                            font.pixelSize: Theme.fontSize(12)
                            color: Theme.textSubdued
                            wrapMode: Text.Wrap
                        }
                    }
                }
            }
        }
    }

    GradientButton {
        id: importButton

        // Named so UI_QT_QML_CALL_LISTS can reach it with findChild().
        objectName: "radioReferenceImportButton"

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: Theme.screenPadding
        anchors.leftMargin: Desktop.sideMargin(screen.width)
        anchors.rightMargin: Desktop.sideMargin(screen.width)
        anchors.bottomMargin: 22
        visible: screen.systemLoaded
        // Disabled rather than hidden: a button that vanishes when a site is
        // deselected reads as the screen breaking.
        enabled: !radioReference.busy && !screen.importing && screen.planOk() && screen.planBlockedReason().length === 0
        text: screen.importing ? qsTr("Importing…") : screen.addMode ? qsTr("Review · %1 new sites").arg(screen.selectedSites.length) : qsTr("Review import · %1 selected").arg(screen.selectedSites.length)
        onClicked: {
            screen.reviewedRevision = screen.planRevision;
            reviewSheet.visible = true;
        }
    }

    ModalSheet {
        id: reviewSheet
        objectName: "radioReferenceReviewSheet"
        accessibleName: qsTr("Review import")
        // The last step of an import (issue #718): only "Back to selection",
        // Back or Escape leaves it, never a stray tap beside it.
        closesOnOutsideTap: false
        ReadableText {
            objectName: "radioReferenceReviewBody"
            width: parent.width
            text: screen.reviewText()
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: Theme.textPrimary
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(15)
        }
        ReadableText {
            width: parent.width
            visible: screen.reviewedRevision !== screen.planRevision
            text: qsTr("The selection changed. Close this review and review the updated import.")
            wrapMode: Text.Wrap
            color: Theme.alert
        }
        GradientButton {
            objectName: "radioReferenceConfirmImport"
            width: parent.width
            text: qsTr("Import")
            enabled: screen.reviewedRevision === screen.planRevision && screen.planOk() && !radioReference.busy
            onClicked: {
                reviewSheet.visible = false;
                screen.doImport();
            }
        }
        OutlineButton {
            width: parent.width
            text: qsTr("Back to selection")
            onClicked: reviewSheet.visible = false
        }
    }

    // ---- Browse sheets ----

    BrowseSheet {
        id: countrySheet

        objectName: "radioReferenceCountrySheet"
        title: qsTr("Country")
        rows: radioReference.countries
        idKey: "coid"
        selectedId: screen.browseCoid
        rowsEnabled: !radioReference.busy
        onChosen: function (row) {
            screen.chooseCountry(row);
        }
    }

    BrowseSheet {
        id: stateSheet

        objectName: "radioReferenceStateSheet"
        title: qsTr("State")
        rows: radioReference.states
        idKey: "stid"
        selectedId: screen.browseStid
        rowsEnabled: !radioReference.busy
        onChosen: function (row) {
            screen.chooseState(row);
        }
    }

    BrowseSheet {
        id: countySheet

        objectName: "radioReferenceCountySheet"
        title: qsTr("County")
        rows: radioReference.counties
        idKey: "ctid"
        selectedId: screen.browseCtid
        rowsEnabled: !radioReference.busy
        onChosen: function (row) {
            screen.chooseCounty(row);
        }
    }

    ModalSheet {
        objectName: "radioReferenceBusyOverlay"
        accessibleName: qsTr("RadioReference request")
        visible: radioReference.busy && !screen.savingRefresh
        dismissHandler: function () {
            if (screen.rrLive())
                radioReference.cancel();
        }
        ReadableText {
            width: parent.width
            text: radioReference.statusText.length ? radioReference.statusText : qsTr("Talking to RadioReference…")
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(15)
            color: Theme.textPrimary
            wrapMode: Text.Wrap
        }
        OutlineButton {
            objectName: "radioReferenceCancelButton"
            width: parent.width
            text: qsTr("Cancel")
            onClicked: {
                if (screen.rrLive())
                    radioReference.cancel();
            }
        }
    }
}
