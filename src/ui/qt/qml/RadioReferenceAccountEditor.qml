// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick

// The RadioReference sign-in form, shared by the import screen's credentials
// card and Settings → Account → RadioReference: username, password, the
// application key where this build needs one, "Check account" and the
// account check's verdict.
//
// The password is held by the model only (hasPassword). The field is a local
// draft: cleared and masked again whenever the screen shows or leaves,
// committed only when it holds something, so the two forms never disagree and
// tapping in and out never clears the held password. With the draft empty and
// a password held, the placeholder says whether it is the session's or the one
// saved on the device.
//
// "Remember password" (issue #1160) is there only where the platform can keep
// one encrypted (rrSavedPassword, which QML asks for actions and never for the
// password). It acts at once, off included, so it is a switch.
//
// While `active` the form is the one a password manager fills: it takes a
// signInAutofill token, tracks its two inputs (never the application key) and
// applies a fill for that token as one pair, checked once.
Column {
    id: editor

    // The screen's own visibility. Only one of the two forms is on screen at a
    // time, and begin() from the one now shown retires the other's token.
    property bool active: false
    // The import screen reports a failed check in its notice line, so its form
    // shows only the checking and verified lines; Settings shows them all.
    property bool showsFailures: true
    property string usernameLabel: qsTr("Username")
    property string appKeyLabel: qsTr("Application key")
    property string appKeyHeading: ""
    property bool revealed: false
    // The live signInAutofill token while active; 0 otherwise.
    property int autofillToken: 0
    // The visibility last reported with the fields (see settleVisibility()).
    property bool shownToRelay: false
    // Set while a fill or the Check tap commits the fields itself, so the
    // fields' own handlers do not check the account a second time.
    property bool fillApplying: false
    property bool checkCommitting: false
    // "Check account" found a field empty; cleared by the next check or edit.
    property string missingNotice: ""
    // Lists that the programs share: a field says itself why what it shows is
    // not stored (PlexTextField.notSaved). The sign-in goes by what is stored,
    // so no password is handed over and no account checked until it is.
    readonly property bool showsUnsaved: usernameField.notSaved.length > 0 || (appKeyField.visible && appKeyField.notSaved.length > 0)
    // While a field is saved, or a password manager's username: why it was not.
    property string refusal: ""
    property string announced: ""
    property int announcements: 0
    // What the password field shows has been handed to the model.
    property bool draftCommitted: false
    // A draft belongs to the username that the field showed as it was typed,
    // stored or not: once the field shows another one it goes. One typed before
    // there was any username is for the first.
    readonly property string storedUsername: prefs.rrUsername
    property string typedBeside: ""
    property bool typedFirst: false
    onStoredUsernameChanged: {
        // While the field is saved, and while it shows one that was refused,
        // what it shows is the user's own.
        if (!usernameField.saving && !usernameField.notSaved.length)
            editor.claimDraft(editor.storedUsername);
    }
    function claimDraft(username) {
        if (editor.typedFirst && username.length > 0) {
            editor.typedFirst = false;
            editor.typedBeside = username;
        }
        if (!editor.typedFirst && passwordField.text.length > 0 && editor.typedBeside !== username)
            editor.resetDraft();
    }
    // One the account check accepted needs no draft either: the placeholder
    // then says which password is held.
    readonly property bool accountAccepted: radioReference.accountState === editor.accountVerified || radioReference.accountState === editor.accountExpired
    // Not under a word being composed there: that is the next one.
    onAccountAcceptedChanged: {
        if (editor.accountAccepted && editor.draftCommitted && passwordField.input.preeditText.length === 0)
            editor.resetDraft();
    }
    spacing: 10

    // RadioReferenceModel::AccountState, which QML sees only as an int.
    readonly property int accountNone: 0
    readonly property int accountChecking: 1
    readonly property int accountVerified: 2
    readonly property int accountRejected: 3
    readonly property int accountExpired: 4
    readonly property int accountFailed: 5

    readonly property string resultText: {
        if (editor.missingNotice.length > 0)
            return editor.missingNotice;
        switch (radioReference.accountState) {
        case editor.accountChecking:
            return qsTr("Checking your RadioReference account…");
        case editor.accountVerified:
            return qsTr("Account verified.");
        case editor.accountRejected:
            if (!editor.showsFailures)
                return "";
            return radioReference.buildHasAppKey ? qsTr("RadioReference did not accept that username or password.") : qsTr("RadioReference did not accept that username, password or application key.");
        case editor.accountExpired:
            return editor.showsFailures ? qsTr("This account's RadioReference premium subscription has expired.") : "";
        case editor.accountFailed:
            if (!editor.showsFailures)
                return "";
            return radioReference.accountMessage.length > 0 ? radioReference.accountMessage : qsTr("The account could not be checked. Try again.");
        default:
            return "";
        }
    }
    readonly property bool resultIsProblem: editor.missingNotice.length > 0 || radioReference.accountState >= editor.accountRejected

    function resetDraft() {
        passwordField.text = "";
        editor.draftCommitted = false;
        editor.revealed = false;
    }

    function trackFields() {
        editor.shownToRelay = editor.visible;
        if (editor.autofillToken <= 0)
            return;
        signInAutofill.track(editor.autofillToken, 1, usernameField.input, editor.visible);
        signInAutofill.track(editor.autofillToken, 2, passwordField.input, editor.visible);
    }

    function startSession() {
        editor.resetDraft();
        editor.missingNotice = "";
        editor.autofillToken = signInAutofill.begin();
        editor.trackFields();
        if (editor.autofillToken > 0)
            signInAutofill.note(editor.autofillToken, 1, usernameField.text);
    }

    function endSession() {
        editor.resetDraft();
        editor.missingNotice = "";
        if (editor.autofillToken > 0)
            signInAutofill.end(editor.autofillToken);
        editor.autofillToken = 0;
    }

    onActiveChanged: {
        if (editor.active)
            editor.startSession();
        else
            editor.endSession();
    }
    Component.onCompleted: {
        if (editor.active)
            editor.startSession();
    }
    // The import screen's card hides while the screen stays up: the fields
    // leave the password manager's view, the session stays. Settled first:
    // within one commit or fill the card can hide and show again (the
    // credentials turn ready a moment before the check starts), and that
    // flicker must neither reach the password manager, which may end its
    // session when every field goes, nor mask a revealed password.
    onVisibleChanged: visibilitySettle.restart()
    // A child timer rather than Qt.callLater(): it goes with the editor, so a
    // form torn down meanwhile is never called back.
    Timer {
        id: visibilitySettle
        interval: 0
        onTriggered: editor.settleVisibility()
    }

    function settleVisibility() {
        if (editor.visible === editor.shownToRelay)
            return;
        // Hidden with no field in use: the credentials are committed (the
        // card hides only once they are, or after Done commits them), so the
        // draft goes and Change shows the session placeholder.
        if (!editor.visible) {
            editor.revealed = false;
            if (!usernameField.input.activeFocus && !passwordField.input.activeFocus)
                passwordField.text = "";
        }
        editor.trackFields();
    }

    /** Username editingFinished: store what the field shows if it changed. */
    function commitUsername() {
        if (usernameField.text !== prefs.rrUsername || usernameField.notSaved.length)
            editor.saveTyped(usernameField, function (typed) {
                prefs.rrUsername = typed;
            });
        editor.claimDraft(usernameField.text);
        if (editor.autofillToken > 0)
            signInAutofill.note(editor.autofillToken, 1, usernameField.text);
    }

    /**
     * Lists that the programs share: whether the username beside the password
     * is the stored one. Until it is, the password is in the field alone:
     * the model would take it for the next username that is stored.
     */
    function ownerStored() {
        return !prefs.sharesLists || !prefs.sharesLists() || (prefs.rrUsername.length > 0 && usernameField.text === prefs.rrUsername);
    }
    /** Password editingFinished: an empty draft keeps the session password. */
    function commitPassword() {
        if (passwordField.text.length === 0 || editor.showsUnsaved || !editor.ownerStored())
            return;
        editor.draftCommitted = true;
        radioReference.setPassword(passwordField.text);
        // The very password already accepted, typed once more.
        if (editor.accountAccepted)
            editor.resetDraft();
    }

    function saveTyped(field, save) {
        field.saveTyped(function (typed) {
            editor.refusal = "";
            save(typed);
            if (editor.refusal.length)
                Navigation.announce(editor, null, editor.refusal);
            return editor.refusal;
        });
    }

    /**
     * A field's commit checks the account once every field is filled, unless
     * these credentials were already checked: every edit resets the verdict to
     * none, so a commit that changed nothing (focus leaving an untouched field,
     * the card hiding) starts no request. Check account always asks.
     */
    function fieldCommitted(changed) {
        editor.missingNotice = "";
        if (editor.fillApplying || editor.checkCommitting)
            return;
        // A saved password makes the sign-in complete before anything was
        // typed: a field only passed through asks nothing.
        if (!changed || editor.showsUnsaved)
            return;
        // One that waited for the account it belongs to.
        if (!editor.draftCommitted)
            editor.commitPassword();
        if (radioReference.credentialsReady && radioReference.accountState === editor.accountNone)
            radioReference.checkAccount();
    }

    /**
     * The "Check account" button. A TapHandler takes no focus, so the field the
     * user just typed in has not committed yet: move the focus off it first
     * (under checkCommitting, so its commit does not ask too), then check what
     * the form holds, with the session password when the draft is empty.
     */
    function checkTapped() {
        editor.checkCommitting = true;
        editor.forceActiveFocus();
        InputMethod.hide();
        editor.checkCommitting = false;
        // One that waited for what was just saved.
        if (!editor.draftCommitted)
            editor.commitPassword();
        if (!radioReference.credentialsReady) {
            editor.missingNotice = qsTr("Fill in every field above first.");
            return;
        }
        editor.missingNotice = "";
        if (!editor.showsUnsaved)
            radioReference.checkAccount();
    }

    /**
     * "Remember password" turned on or off. What is still being typed is
     * finished first, as leaving the field would (which checks a complete
     * sign-in): on then saves the password shown, never one it replaces.
     */
    function rememberToggled(on) {
        if (on) {
            editor.forceActiveFocus();
            InputMethod.hide();
        }
        rrSavedPassword.setRemember(on);
    }

    /**
     * "Forget password". Nothing typed is committed on the way: the draft goes
     * with what is forgotten, and a new form session retires the password
     * manager's, so a fill made for the old one cannot bring it back.
     */
    function forgetTapped() {
        editor.resetDraft();
        rrSavedPassword.forget();
        if (editor.active)
            editor.startSession();
    }

    /** A field took the focus: a saved password still loading stays out of a form in use. */
    function fieldFocused(input) {
        if (input.activeFocus)
            rrSavedPassword.fieldTouched();
    }

    /**
     * A password manager filled this form. The relay has already stored what it
     * filled (the username through prefs, which the field's binding shows; the
     * password in the model, never here). A field it left alone commits what it
     * shows, and the pair is then checked once.
     *
     * A filled username equal to the stored one changes nothing in prefs, so
     * the binding alone would leave a different draft in the field, committed
     * over the fill once the field loses focus. So the field is pointed at
     * prefs again first, before the check's busy sheet can take the focus.
     * Any word still composing is finished before either field is read.
     */
    function applyFill(hasUsername, hasPassword) {
        editor.fillApplying = true;
        rrSavedPassword.fieldTouched();
        // A word still composing in a field the fill left alone belongs to
        // what is checked, and one in a filled field must not land after it.
        Navigation.commitComposing(false);
        if (hasUsername) {
            usernameField.text = Qt.binding(function () {
                return prefs.rrUsername;
            });
        } else {
            editor.commitUsername();
        }
        if (hasPassword)
            editor.resetDraft();
        else
            editor.commitPassword();
        editor.fillApplying = false;
        // The username that was filled in could not be saved.
        editor.missingNotice = hasUsername ? editor.refusal : "";
        if (radioReference.credentialsReady && !editor.showsUnsaved && !editor.missingNotice.length)
            radioReference.checkAccount();
    }

    Connections {
        target: prefs instanceof QtObject ? prefs : null
        function onSettingRefused(name, text) {
            if (name === "rr/username" || name === "rr/appKey")
                editor.refusal = text;
        }
    }
    Connections {
        target: signInAutofill
        function onFilling(token, hasUsername, hasPassword) {
            if (token <= 0 || token !== editor.autofillToken)
                return;
            // First any word still composing, in either field: a password's
            // is part of the draft a new username takes away.
            Navigation.commitComposing(false);
            editor.refusal = "";
            if (hasUsername)
                return;
            editor.fillApplying = true;
            editor.commitUsername();
            editor.fillApplying = false;
        }
        function onFilled(token, hasUsername, hasPassword) {
            if (token > 0 && token === editor.autofillToken)
                editor.applyFill(hasUsername, hasPassword);
        }
    }

    Connections {
        target: usernameField.input
        function onActiveFocusChanged() {
            editor.fieldFocused(usernameField.input);
        }
    }
    Connections {
        target: passwordField.input
        function onActiveFocusChanged() {
            editor.fieldFocused(passwordField.input);
        }
        function onTextEdited() {
            editor.draftCommitted = false;
        }
        function onTextChanged() {
            if (!passwordField.text.length)
                return;
            editor.typedBeside = usernameField.text;
            editor.typedFirst = !usernameField.text.length && !editor.storedUsername.length;
        }
    }
    Connections {
        target: appKeyField.input
        function onActiveFocusChanged() {
            editor.fieldFocused(appKeyField.input);
        }
    }

    PlexTextField {
        id: usernameField
        objectName: "radioReferenceUsernameField"
        width: parent.width
        label: editor.usernameLabel
        nextField: passwordField
        text: prefs.rrUsername
        placeholderText: qsTr("radioreference.com username")
        inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
        onEditingFinished: {
            var changed = usernameField.text !== prefs.rrUsername;
            editor.commitUsername();
            editor.fieldCommitted(changed);
        }
    }

    Row {
        width: parent.width
        spacing: 8

        PlexTextField {
            id: passwordField
            objectName: "radioReferencePasswordField"
            width: parent.width - reveal.width - parent.spacing
            label: qsTr("Password")
            input.echoMode: editor.revealed ? TextInput.Normal : TextInput.Password
            // No example: under the label it would only repeat the word. With
            // the draft empty and a password held, it says which one.
            placeholderText: passwordField.text.length > 0 || !radioReference.hasPassword ? "" : rrSavedPassword.inUse ? qsTr("Saved on this device") : qsTr("Entered for this session")
            inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText | Qt.ImhSensitiveData
            // Commits on Enter or focus loss, never per keystroke.
            onEditingFinished: {
                if (passwordField.text.length === 0)
                    return;
                var changed = !editor.draftCommitted;
                editor.commitPassword();
                editor.fieldCommitted(changed);
            }
        }

        // Keeps the field's editing open: a reveal is not a commit, so it
        // never checks the account.
        RevealButton {
            id: reveal
            objectName: "radioReferencePasswordReveal"
            // Level with the input, below the field's label.
            y: passwordField.labelHeight
            finishesEditing: false
            revealed: editor.revealed
            revealedName: qsTr("Hide password")
            hiddenName: qsTr("Show password")
            onClicked: editor.revealed = !editor.revealed
        }
    }

    // Across the whole card, as every switch row is: the row brings its own
    // card padding, which puts its words in line with the fields.
    ToggleRow {
        objectName: "radioReferenceRememberRow"
        x: -Theme.cardPadding
        width: parent.width + 2 * Theme.cardPadding
        visible: rrSavedPassword.supported
        title: qsTr("Remember password")
        subtitle: qsTr("Saved encrypted on this device once RadioReference accepts it")
        checked: rrSavedPassword.remember
        onToggled: function (on) {
            editor.rememberToggled(on);
        }
    }

    ReadableText {
        objectName: "radioReferenceSavedPasswordProblem"
        width: parent.width
        visible: text.length > 0
        text: rrSavedPassword.problemText
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.magenta
        wrapMode: Text.Wrap
    }

    ReadableText {
        objectName: "radioReferencePasswordHint"
        width: parent.width
        // What becomes of the password, unless the switch above says it.
        text: {
            var subscription = qsTr("A RadioReference premium subscription is required.");
            if (rrSavedPassword.remember)
                return subscription;
            if (rrSavedPassword.recordExists)
                return qsTr("A password saved earlier is still on this device.") + " " + subscription;
            if (rrSavedPassword.supported)
                return qsTr("DSD-neo keeps your password only until the app closes.") + " " + subscription;
            return qsTr("DSD-neo keeps your password only until the app closes and never saves it.") + " " + subscription;
        }
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(12)
        color: Theme.textSubdued
        wrapMode: Text.Wrap
    }

    ReadableText {
        objectName: "radioReferenceAppKeyHeading"
        width: parent.width
        visible: !radioReference.buildHasAppKey && editor.appKeyHeading.length > 0
        text: editor.appKeyHeading
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: Theme.textSecondary
    }

    PlexTextField {
        id: appKeyField
        objectName: "radioReferenceAppKeyField"
        width: parent.width
        visible: !radioReference.buildHasAppKey
        label: editor.appKeyLabel
        mono: true
        text: prefs.rrAppKey
        placeholderText: qsTr("application key")
        inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
        onEditingFinished: {
            var changed = text !== prefs.rrAppKey;
            editor.saveTyped(appKeyField, function (typed) {
                prefs.rrAppKey = typed;
            });
            editor.fieldCommitted(changed);
        }
    }

    // A link a screen reader can open (issue #782): one node, the wrapper,
    // read as the words the line shows and pressed as the link in it. The
    // line itself stays a plain Text with no accessible interface, so Qt adds
    // no second, unpressable hyperlink node for its anchor.
    Item {
        id: appKeyRequest
        objectName: "radioReferenceAppKeyLink"
        width: parent.width
        height: appKeyRequestText.height
        visible: !radioReference.buildHasAppKey
        readonly property string linkUrl: (appKeyRequestText.text.match(/href="([^"]+)"/) || ["", ""])[1]
        Accessible.role: Accessible.Link
        readonly property bool navigationAllowed: Navigation.allows(appKeyRequest)
        Accessible.ignored: !navigationAllowed || !visible
        Accessible.name: !navigationAllowed || !visible ? "" : appKeyRequestText.text.replace(/<[^>]*>/g, "")
        Accessible.onPressAction: {
            if (Navigation.allows(appKeyRequest) && appKeyRequest.visible && linkUrl.length > 0)
                Qt.openUrlExternally(linkUrl);
        }

        Text {
            id: appKeyRequestText
            width: parent.width
            text: qsTr("This build carries no application key. Request one at <a href=\"https://www.radioreference.com/account/api/apply\">radioreference.com/account/api/apply</a>.")
            textFormat: Text.StyledText
            linkColor: Theme.cyan
            font.family: Theme.sans
            font.pixelSize: Theme.fontSize(12)
            color: Theme.textSubdued
            wrapMode: Text.Wrap
            onLinkActivated: function (link) {
                Qt.openUrlExternally(link);
            }
        }
    }

    OutlineButton {
        objectName: "radioReferenceCheckAccountButton"
        width: parent.width
        // Deliberately not gated on credentialsReady: the field the user is
        // still typing in has not committed when they reach for this button,
        // and gating on the committed state greys it out exactly when the last
        // answer is the one still sitting in it. checkTapped() moves the focus
        // off that field itself, so the button only finishes the word.
        enabled: !radioReference.busy
        finishesEditing: false
        text: qsTr("Check account")
        onClicked: editor.checkTapped()
    }

    ReadableText {
        objectName: "radioReferenceAccountResult"
        width: parent.width
        visible: text.length > 0
        text: editor.resultText
        font.family: Theme.sans
        font.pixelSize: Theme.fontSize(13)
        color: editor.resultIsProblem ? Theme.magenta : Theme.textSubdued
        wrapMode: Text.Wrap
    }

    // No confirmation: typing the password once more undoes it.
    OutlineButton {
        objectName: "radioReferenceForgetPasswordButton"
        width: parent.width
        visible: rrSavedPassword.recordExists
        // It commits nothing: what the field holds is discarded with the rest.
        finishesEditing: false
        text: qsTr("Forget password")
        onClicked: editor.forgetTapped()
    }
}
