// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief QML-facing brain for the RadioReference.com import.
 *
 * Owns a dsd_rr_client, drives the browse pipeline (zip or country/state/county
 * to systems to sites), previews what an import would produce, and writes the
 * generated CSVs into the imported-files library with provenance.
 *
 * Two rules shape this header and must survive edits:
 *
 * 1. No USE_EXPAT / USE_CURL conditional and no curl or expat type appears here.
 *    dsd-neo_ui_qt links dsd-neo_runtime PRIVATE, so the Android JNI sources
 *    compile without those defines; a conditional member would be an ODR violation that
 *    links cleanly and crashes at run time. Availability is answered at run time
 *    by dsd_rr_available().
 * 2. The password lives in a plain member for the process lifetime. This model
 *    never persists it, never logs it, and never binds it into a QML property.
 *    No credential may reach statusText, errorText, or any other user-visible
 *    string, and no signal carries one: the only ways out are the C++ verified
 *    sinks and passVerifiedCredentials(). RrSavedPassword (#1160) is the one
 *    that may keep it, encrypted by the platform, when the user asked for that.
 */

#ifndef DSD_NEO_SRC_UI_QT_RADIO_REFERENCE_MODEL_H_
#define DSD_NEO_SRC_UI_QT_RADIO_REFERENCE_MODEL_H_

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>

#include <functional>
#include <memory>
#include <stddef.h>
#include <vector>

#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <type_traits> // IWYU pragma: keep -- QPointer's conversion checks.

namespace dsd_qt {

QString rr_zip_from_postal(const QString& postalCode, const QString& countryCode);

/**
 * @brief The place a saved site or repeater list starts with, from ids RadioReference already sent: @p countyIds
 *        (the chosen sites' TrsSite.siteCtid) as counties, @p systemStateIds (Trs.sState) as candidate states, and the
 *        state itself when the system lists exactly one.
 *
 * Ids that are not positive are skipped and repeats kept once. No names: those come from the place name lookups. An
 * empty map when there is no id at all.
 */
QVariantMap rr_site_place(const QList<int>& countyIds, const QVariantList& systemStateIds);

/**
 * @brief Every frequency RadioReference lists for @p site, whatever its use, as a saved site keeps them
 *        (rrSiteFreqsHz): the whole Hz of each from kSiteFreqMinHz to kSiteFreqMaxHz (freq_mhz.h), read as the
 *        integers the record holds, ascending, each once, with no cap. Pure, so a worker thread can copy them out of a
 *        reply before it is freed.
 */
QVariantList rr_site_freqs_hz(const dsd_rr_site& site);

class AppPrefs;
class DecoderHost;
class ImportedFilesModel;
struct SharedImport;
struct SharedPair;
class LocationRequests;

class RadioReferenceModel : public QObject {
    Q_OBJECT
    /* Whether the SHIPPED transport and parser exist in this build. A UI gate,
     * not a functional one: with an injected transport the model works while
     * this is false. */
    Q_PROPERTY(bool available READ available CONSTANT)
    Q_PROPERTY(bool hasAppKey READ hasAppKey NOTIFY credentialsChanged)
    /* Whether THIS BUILD carries a baked-in application key, ignoring the prefs
     * override — the predicate for "must the user supply a key at all". CONSTANT
     * because it is decided at compile time. */
    Q_PROPERTY(bool buildHasAppKey READ buildHasAppKey CONSTANT)
    Q_PROPERTY(bool credentialsReady READ credentialsReady NOTIFY credentialsChanged)
    /* Whether a session password is held. Never the password itself. */
    Q_PROPERTY(bool hasPassword READ hasPassword NOTIFY credentialsChanged)
    /* The account check's verdict for the CURRENT credentials, as an AccountState
     * int. Every credential edit resets it to AccountNone, so a verdict on screen
     * always describes what the fields hold now. */
    Q_PROPERTY(int accountState READ accountState NOTIFY accountStateChanged)
    /* The failure text for AccountFailed; empty in every other state. */
    Q_PROPERTY(QString accountMessage READ accountMessage NOTIFY accountStateChanged)
    /* accountState == AccountChecking, for QML that cannot see the enum names. */
    Q_PROPERTY(bool checkingAccount READ checkingAccount NOTIFY accountStateChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    /** Shared files: busy only because a refreshed file goes in, which nobody can cancel. */
    Q_PROPERTY(bool savingRefresh READ savingRefresh NOTIFY busyChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusChanged)
    Q_PROPERTY(QString errorText READ errorText NOTIFY statusChanged)
    /* An opaque int for C++ and tests. QML branches on the two derived booleans
     * instead: Q_ENUM does not make the names reachable from QML for a context
     * property, and this tree registers no QML types beyond the two Quick items. */
    Q_PROPERTY(int errorKind READ errorKind NOTIFY statusChanged)
    Q_PROPERTY(bool errorIsAuth READ errorIsAuth NOTIFY statusChanged)
    Q_PROPERTY(bool errorIsSubscription READ errorIsSubscription NOTIFY statusChanged)
    Q_PROPERTY(QVariantList countries READ countries NOTIFY listsChanged)
    Q_PROPERTY(QVariantList states READ states NOTIFY listsChanged)
    Q_PROPERTY(QVariantList counties READ counties NOTIFY listsChanged)
    Q_PROPERTY(QVariantList systems READ systems NOTIFY listsChanged)
    Q_PROPERTY(QVariantList sites READ sites NOTIFY systemChanged)
    Q_PROPERTY(QVariantMap systemDetails READ systemDetails NOTIFY systemChanged)
    Q_PROPERTY(QVariantMap talkgroupSummary READ talkgroupSummary NOTIFY systemChanged)
    /* So the site list can switch between single- and multi-select without
     * knowing the protocol enum, for the same reason errorIsAuth exists.
     *
     * Both, not one and its negation: an unresolved protocol is neither, so
     * `!conventional` does not mean "trunked". A system type this build cannot
     * import answers false to both, which is what keeps its site list from
     * auto-selecting a row that could never be imported. */
    Q_PROPERTY(bool conventional READ conventional NOTIFY systemChanged)
    Q_PROPERTY(bool trunked READ trunked NOTIFY systemChanged)

  public:
    /** @brief What went wrong, as QML-agnostic integers. */
    enum ErrorKind {
        NoError = 0,
        AuthError,
        SubscriptionError,
        NetworkError,
        ServerError,
        ParseError,
        CancelledError,
        UnsupportedError,
        ConfigError
    };
    Q_ENUM(ErrorKind)

    /** @brief The account check's verdict for the current credentials. */
    enum AccountState {
        AccountNone = 0, /**< Not checked since the credentials last changed. */
        AccountChecking, /**< A getUserData for the current credentials is in flight. */
        AccountVerified, /**< RadioReference accepted them, subscription included. */
        AccountRejected, /**< The username or password was refused. */
        AccountExpired,  /**< Accepted, but the premium subscription is not active. */
        AccountFailed    /**< Anything else; accountMessage says what. */
    };
    Q_ENUM(AccountState)

    /**
     * @brief Receives credentials RadioReference accepted; @p restored when the password came from restorePassword()
     *        rather than from the person or a password manager.
     */
    using VerifiedSink = std::function<void(const QString& username, const QString& password, bool restored)>;

    RadioReferenceModel(AppPrefs* prefs, ImportedFilesModel* importedFiles, DecoderHost* host,
                        QObject* parent = nullptr);
    ~RadioReferenceModel() override;

    /** @brief The one-shot location broker the nearby lookup asks through (as "radioReference"); none: no lookup. */
    void setLocationRequests(LocationRequests* requests);

    bool available() const;
    bool hasAppKey() const;
    bool buildHasAppKey() const;
    bool credentialsReady() const;

    bool
    hasPassword() const {
        return !m_password.isEmpty();
    }

    /** @brief Whether the held password came from restorePassword(). */
    bool
    passwordRestored() const {
        return m_passwordRestored;
    }

    int
    accountState() const {
        return m_accountState;
    }

    QString
    accountMessage() const {
        return m_accountMessage;
    }

    bool
    checkingAccount() const {
        return m_accountState == AccountChecking;
    }

    /**
     * @brief Which application key a request carries, given the two candidates.
     *
     * @param builtin  The key baked in at build time; NULL or empty for none.
     * @param override The key stored in the app's settings; empty for none.
     * @return The chosen key, or empty when there is none to send.
     *
     * The baked key wins wherever there is one: a build that ships a key is not
     * asking the user for one, so it must not be substitutable either. Without
     * a baked key the stored key is the only key there is.
     *
     * Static and public so both branches can be tested from either build. The
     * baked value is a compile-time constant, so a test that could only reach
     * this through fillAuth() would exercise whichever single branch the build
     * it ran in was configured for - and the branch that matters most is the one
     * a developer's keyless build can never take.
     */
    static QByteArray chooseAppKey(const char* builtin, const QString& override);

    bool
    busy() const {
        return m_outstanding > 0 || m_locationRequestId != 0 || !m_sharedRefreshes.isEmpty();
    }

    bool
    savingRefresh() const {
        return m_outstanding == 0 && m_locationRequestId == 0 && !m_sharedRefreshes.isEmpty();
    }

    QString
    statusText() const {
        return m_statusText;
    }

    QString
    errorText() const {
        return m_errorText;
    }

    int
    errorKind() const {
        return m_errorKind;
    }

    bool
    errorIsAuth() const {
        return m_errorKind == AuthError;
    }

    bool
    errorIsSubscription() const {
        return m_errorKind == SubscriptionError;
    }

    QVariantList
    countries() const {
        return m_countries;
    }

    QVariantList
    states() const {
        return m_states;
    }

    QVariantList
    counties() const {
        return m_counties;
    }

    QVariantList
    systems() const {
        return m_systems;
    }

    QVariantList
    sites() const {
        return m_sites;
    }

    QVariantMap
    systemDetails() const {
        return m_systemDetails;
    }

    QVariantMap
    talkgroupSummary() const {
        return m_talkgroupSummary;
    }

    bool
    conventional() const {
        return dsd_rr_protocol_is_conventional(m_protocol) != 0;
    }

    bool
    trunked() const {
        return dsd_rr_protocol_is_trunked(m_protocol) != 0;
    }

    /** @brief Hold the account password for this process only. Not persisted here. */
    Q_INVOKABLE void setPassword(const QString& password);

    /**
     * @brief Hold a password kept from an earlier run for @p username; nothing is sent for it.
     *
     * It is that username's alone (see fillAuth()), and one RadioReference refuses is dropped, so the form asks for a
     * new one. Not Q_INVOKABLE. @return false, holding nothing new, when a password is already held or the stored
     * username is another.
     */
    bool restorePassword(const QString& username, const QString& password);

    /** @brief Overwrite and drop the held password. */
    Q_INVOKABLE void clearPassword();

    /**
     * @brief Verify the credentials and the premium subscription via getUserData.
     *
     * A no-op while a check is already in flight: every credential edit resets
     * accountState, so a check still Checking is one for the current credentials
     * and a second would only repeat it. A finished check can be run again.
     */
    Q_INVOKABLE void checkAccount();

    /** @brief Resolve a ZIP to its county, then list that county's systems. */
    Q_INVOKABLE void lookupNearby();

    Q_INVOKABLE void lookupZip(const QString& zip);

    Q_INVOKABLE void loadCountries();
    Q_INVOKABLE void loadCountryStates(int coid);
    Q_INVOKABLE void loadStateCounties(int stid);
    Q_INVOKABLE void loadStateSystems(int stid);
    Q_INVOKABLE void loadCountySystems(int ctid);

    /**
     * @brief Fetch everything one system needs: details, sites, talkgroups and
     *        talkgroup categories, plus the support tables on first use.
     */
    Q_INVOKABLE void loadSystem(int sid);

    /** @brief Best-effort cancel of everything in flight. */
    Q_INVOKABLE void cancel();

    /**
     * @brief Drop the loaded system, returning the screen to its results stage.
     *
     * The systems list survives — "back to the list, pick another" is the whole
     * point. Any lingering error is retired with the system it described.
     *
     * A system load still in flight is retired too. The back row only offers
     * this while the model is idle, but reset() calls it on every visit, and a
     * reply that landed afterwards would rebuild the system around the sid this
     * just zeroed — a system the screen can never show again.
     */
    Q_INVOKABLE void closeSystem();

    /**
     * @brief Preview an import. Pure: no network, no files.
     *
     * @param siteIndexes Indexes into sites(). A list, not an index, because a
     *                    Conventional Networked import selects several repeaters;
     *                    a trunked protocol selects one site, or builds one plan per site
     *                    when options.eachSite is true (a batch, #962).
     * @param options     eachSite, partialEncAsDe, simulcast, esk, reuseGroupPath. simulcast and esk
     *                    default to what the RadioReference record says when absent; a batch
     *                    with reuseGroupPath (Add sites) generates no talkgroup list and uses that one.
     * @return {ok, protocol, protocolName, conventional, scanList, siteCount,
     *          decodeFlag, trunking, freqMhz, groupCsvText, chanCsvText, chanNeed,
     *          warnings, blockedReason, awaitingSelection}. awaitingSelection marks
     *          the one blocked plan that is a question rather than a refusal (no
     *          site picked yet), so a frontend can say so without the error styling.
     *          A batch carries no CSV text: {batch, token, sites[{index, siteId, siteNumber,
     *          siteName, freqMhz, decodeFlag, simulcast, chanMap, warnings}], warnings (the
     *          system's, once), chanMapCount, simulcastCount, decodeFlags, groupGenerated,
     *          groupReused, blockedSite} over the first site's fields; the texts stay in
     *          the model until performImport() takes the current token.
     */
    Q_INVOKABLE QVariantMap buildImportPlan(const QVariantList& siteIndexes, const QVariantMap& options);

    /**
     * @brief Write a plan's CSVs into the imported-files library.
     *
     * @param plan       A map from buildImportPlan().
     * @param systemName Name for the saved system.
     * @param savedRow   Existing saved-system row to update, or -1 for a new one.
     * @return The saved-system field map for QML to merge into a wizard-shaped
     *         map, plus {ok, error}; a per-site batch returns {ok, error, rows, adoptedPaths}:
     *         one talkgroup file shared by every row (or the reused list), each row its own
     *         channel map; a stale token is {ok: false, error: "state"}. When it cannot be told whether a file was
     *         stored, {ok: false, error: "untold", detail} with the sentence to show.
     *         Every single-site row carries the RR database IDs and position.
     *         Never calls savedSystems.add() itself.
     *
     *         Shared files (ImportedFilesModel::shared()) go in beside this thread: {ok: false, pending: true, id}.
     *         importAnswered() has the result then, one that cannot begin is answered here. One site: the field map
     *         above. A per-site batch: {ok, error, rows}, without adoptedPaths, because what went in stays. Both have
     *         "files", a map with "path" and "mark" for each file that went in, and beside each path of the field map
     *         or a row the mark of a file that went in ("groupCsvMark", "chanCsvMark"); a reused list has none.
     */
    Q_INVOKABLE QVariantMap performImport(const QVariantMap& plan, const QString& systemName, int savedRow);

    /**
     * @brief Take back library files a batch import adopted (its result's adoptedPaths), after the caller's own
     *        save failed (#962). Not for shared files, which stay. Never pass a reused list. False when a file could not be removed; it stays in Imports.
     */
    Q_INVOKABLE bool discardImport(const QStringList& paths);

    /** @brief Shared files: nobody waits for the import @p id any more. It is answered "cancelled". Nothing goes in if
     *         that had not begun; else what went in is in Imported files. */
    Q_INVOKABLE void cancelSharedImport(int id);

    /**
     * @brief Re-fetch a generated library row and replace its file in place.
     *
     * Asynchronous: the answer arrives as refreshFinished(). The stored path is
     * preserved, so every saved system referencing it stays valid, and the
     * staging file is validated before the stored copy is touched.
     *
     * The site selection is recovered from the row's `rrSiteIds` provenance and
     * matched by site id, never by index: RadioReference is free to reorder
     * getTrsSites, and an index would refresh the wrong repeater. Never by the RF
     * site number either - a system numbers several sites the same.
     *
     * One thing provenance does not record and this therefore cannot restore:
     * whatever system the RadioReference screen currently has loaded, which this
     * replaces.
     *
     * @param row Library row.
     * @return false when the refresh could not even be started; the reason is in
     *         errorText. true means refreshFinished() will follow.
     */
    Q_INVOKABLE bool refreshRow(int row);

    /**
     * @brief Replace the HTTP transport. Test seam; NULL restores the built-in one.
     *
     * Not Q_INVOKABLE: it names a C struct QML has no way to build.
     */
    void setTransportForTests(const dsd_rr_transport* transport);

    /**
     * @brief Hand each verified account check's credentials to C++, under @p owner; a second call replaces its sink.
     *
     * Called synchronously on the GUI thread when a check succeeds, after
     * accountState has become AccountVerified, with the username and password
     * the request itself was sent with - never what the fields hold by then.
     * The model scrubs its copies once the call returns, so a sink that needs
     * them later must copy them. A check whose credentials have since changed
     * never reaches it.
     *
     * Deliberately not a slot, not Q_INVOKABLE and not a signal: QML must never
     * see a password.
     */
    void addVerifiedSink(const QObject* owner, VerifiedSink sink);
    void removeVerifiedSink(const QObject* owner);

    /**
     * @brief Hand @p sink the held credentials now if RadioReference accepted exactly them (accountState is
     *        AccountVerified, for the username still stored); else do nothing. Scrubbed as for a verified sink.
     */
    void passVerifiedCredentials(const VerifiedSink& sink) const;

    /** @brief Which credentials a request sent now would carry; grows with every edit. For noteRefusal(). */
    quint64
    credentialRevision() const {
        return m_credRevision;
    }

    /** @brief Whether fillAuth() can send the credentials: all there, and none too long or not sendable as entered. */
    bool
    credentialsSendable() const {
        return credentialProblem().isEmpty();
    }

    /**
     * @brief RadioReference refused a request of RrPlaceService's sent under @p revision: as for one of this model's. An
     *        account check still in flight for the same credentials is retired, so it cannot land beside the refusal.
     */
    void noteRefusal(quint64 revision, const QString& detail);

    /**
     * @brief Fill @p auth from prefs and the held password; false (and @p auth zeroed) when the credentials are not
     *        ready or cannot be sent as they are (credentialProblem() says which). The caller scrubs it.
     *
     * A password goes out with the username it was entered beside, or restored for, and no other.
     *
     * Public for RrPlaceService, which sends its own requests with the same account and key choice. Not Q_INVOKABLE:
     * the struct carries the password, which QML must never see.
     */
    bool fillAuth(dsd_rr_auth* auth) const;

  Q_SIGNALS:
    void credentialsChanged();
    /** @brief The held password was replaced or dropped. Carries nothing: no signal ever does. */
    void passwordChanged();
    void accountStateChanged();
    void busyChanged();
    void statusChanged();
    void listsChanged();
    void systemChanged();
    /**
     * @brief A loaded system's states (Trs.sState stids, in RadioReference's order), once its load completes.
     *
     * Its own signal, never systemChanged(): what follows it (the place name lookups) must not look like the loaded
     * system changing. Not sent for a system that lists no state.
     */
    void systemPlaceIdsReady(const QVariantList& stids);
    /** @brief One refreshRow() outcome; @p result has ImportedFilesModel::refreshGeneratedFile()'s shape. */
    void refreshFinished(int row, const QVariantMap& result);
    /** @brief performImport()'s answer for shared files, once for each id. */
    void importAnswered(int id, const QVariantMap& result);

  private:
    /** @brief Which call a completion belongs to. */
    enum Fetch {
        FetchUserData,
        FetchZip,
        FetchCountries,
        FetchStates,
        FetchCounties,
        FetchSystems,
        FetchDetails,
        FetchSites,
        FetchTalkgroups,
        FetchTalkgroupCats
    };

    /** @brief One completion, already converted off the worker thread. */
    struct Reply;

    /** @brief A verified check's own credentials, scrubbed when dropped. */
    struct VerifiedCredentials;

    /** @brief Per-request context handed to the C callback as its user pointer. */
    struct Request;

    /** @brief C completion callback. RUNS ON THE CLIENT'S WORKER THREAD. */
    static void onFetchDone(void* user, dsd_rr_status status, const dsd_rr_error* err, void* result);

    /** @brief Take ownership of a C result into a reply. WORKER THREAD ONLY. */
    static void convertResult(const Request& request, void* result, Reply* reply);

    /** @brief Apply one completion. GUI thread only. */
    void applyReply(const Reply& reply);

    /**
     * @brief The failed half of applyReply(): retire the batch, show the error (a refusal only while its credentials are
     *        @p stillCurrent), and say that a restored password was @p dropped.
     */
    void applyFailure(const Reply& reply, bool stillCurrent, bool dropped);

    /** @brief Apply a browse-list completion. @return true when it was one. */
    bool applyListReply(const Reply& reply);

    /** @brief Publish a successful account check and hand its credentials on. */
    void applyAccountVerified(const Reply& reply);

    /**
     * @brief Set accountState from an account check's outcome.
     *
     * No-op for any other fetch, and for a check whose credentials have since
     * changed (@p current is false). Runs before the reply settles busy.
     */
    void applyAccountVerdict(const Reply& reply, bool current);

    /** @brief Apply one of loadSystem()'s four completions. @return true when it was one. */
    bool applySystemReply(const Reply& reply);

    /**
     * @brief Open a new request batch: cancel what is in flight, retire older
     *        replies by bumping the generation, and clear the error.
     */
    void cancelLocation();
    void applyLocation(qint64 id, bool fixOk, double lat, double lon, double accuracyM, qint64 fixAtMs, bool geocodeOk,
                       const QString& postal, const QString& country, const QString& error);
    void applyLocationCancelled(qint64 id);
    void onLocationAnswered(const QString& requester, qint64 id, const QVariantMap& result);
    void onLocationEnded(const QString& requester, qint64 id);
    void startBatch(const QString& status);

    /**
     * @brief Retire the whole batch in flight: cancel it, drop its replies by
     *        bumping the generation, settle busy, and answer a pending refresh.
     *
     * @param status What statusText becomes: "Cancelled." for cancel(), empty
     *               for a check retired by a credential edit.
     */
    void retireBatch(const QString& status);

    /**
     * @brief The one handler every credential change goes through.
     *
     * Bumps the credential revision, quietly retires an account check still in
     * flight (its verdict would describe credentials that no longer exist),
     * resets accountState and emits credentialsChanged(). Other fetches are left
     * alone: they do not report on the credentials.
     */
    void onCredentialEdited();

    /** @brief The stored username changed: the password goes with the old one, before anything can use it. One entered
     *         before there was any username now belongs to this one. */
    void onUsernameChanged();

    /** @brief Whether the held password may go out with the username stored now. */
    bool passwordFitsUsername() const;

    /** @brief Overwrite the held password and forget whose it was. @return whether one was held. */
    bool wipePassword();

    /**
     * @brief A refusal of the current credentials: drop a restored password, with no signal yet. Before the refusal is
     *        published, so nothing it sets off can send that password again. @return whether one was dropped; the caller
     *        then emits credentialsChanged() and passwordChanged() once the verdict and the error say why.
     */
    bool dropRefusedPassword();

    /** @brief Whether the application key a request would carry can go out as it was entered. */
    bool appKeySendable() const;

    /** @brief Why fillAuth() cannot send the credentials, for the person; empty when it can. */
    QString credentialProblem() const;

    void setAccountState(int state, const QString& message = QString());

    /** @brief Build a request context, or report why one could not be made. */
    Request* beginFetch(Fetch kind);

    /** @brief Account for a submitted request; frees the context if it failed. */
    void endFetch(quint64 id, Request* request);

    void setStatus(const QString& status);
    void setError(int kind, const QString& text);
    void clearSystem();
    void finishSystemLoad();

    /**
     * @brief Run both generators for @p chosen into @p plan.
     *
     * @return false only on a hard generator failure; an empty channel map is a
     *         valid outcome, not an error.
     */
    bool generateFiles(const QList<dsd_rr_site>& chosen, int encryptionPolicy, QVariantMap* plan,
                       QVariantList* warnings) const;

    /** @brief A batch preview (#962): each site's plan without the talkgroups, the system's list once. */
    QVariantMap buildSiteImportPlans(const QVariantList& siteIndexes, const QVariantMap& options);
    /** @brief One plan over @p selected; the talkgroup list only when @p withTalkgroups (a batch builds it once). */
    QVariantMap buildPlanFor(const std::vector<size_t>& selected, const QVariantMap& options,
                             bool withTalkgroups) const;
    /** @brief The batch's one talkgroup list under @p encryptionPolicy, and its warnings; false on a generator failure. */
    bool batchGroupText(int encryptionPolicy, QString* text, QVariantList* warnings) const;
    /** @brief What QML gets for a batch: the first plan's fields with no CSV text, each site's line, the counts. */
    QVariantMap batchSummary(const QVariantList& plans, const QVariantList& siteLines,
                             const QVariantList& systemWarnings) const;
    /** @brief rr_site_place() for the loaded system's sites @p siteIds (comma-joined TrsSite.siteId). */
    QVariantMap planPlace(const std::vector<size_t>& selected, int siteCount) const;
    static QString refreshProvenanceRefusal(const QVariantMap& entry);
    QVariantMap performSiteImports(const QVariantMap& plan, const QString& systemName);
    /** @brief Stage the batch's talkgroup list (when @p generatesGroup) and channel maps into @p dir as @p files. */
    bool stageBatchFiles(const QString& dir, const QString& systemName, bool generatesGroup, QVariantList* files) const;

    /** What was asked of performImport(), which another preview does not change any more. */
    struct Import {
        QVariantMap plan;
        QString systemName;
        int savedRow = -1;
        /* A batch: the plan of each site. */
        QVariantList sites;
        QString reusedGroup;
        /* Empty for none, and for a batch that uses a list again. */
        QString groupText;
        /* Shared files: nobody waits for it any more (cancelSharedImport()). */
        bool dropped = false;
    };

    /** @brief Whether @p plan is the batch that was previewed last. */
    bool takesBatch(const QVariantMap& plan) const;
    Import importOf(const QVariantMap& plan, const QString& systemName, int savedRow) const;
    /** @brief performImport()'s result once @p files are in, each a map with its path, a list before its map. */
    static QVariantMap importResult(const Import& import, const QVariantList& files);
    static QVariantMap sitesResult(const Import& import, const QVariantList& files);
    static QVariantMap systemResult(const Import& import, const QVariantList& files);

    /* Shared files, radio_reference_shared.cpp. */

    /** @brief performImport(): has the library put the files in. */
    QVariantMap beginSharedImport(const QVariantMap& plan, const QString& systemName, int savedRow);
    /** @brief The files of @p import, each with its record. False when one cannot have one. */
    static bool sharedPairs(const Import& import, QList<SharedPair>* pairs);
    /** @brief The library's answer to @p id, if that is an import or a refresh of this. */
    void onSharedFinished(int id, const QVariantMap& result);
    /** @brief refreshProvenanceRefusal() by the shared rule. */
    static QString sharedRefreshRefusal(const SharedImport& file);
    /** @brief completeRefresh() by the shared rule. The pending refresh ends here: what the library then does with the
     *         new text cannot be abandoned any more. */
    void completeSharedRefresh();

    /** @brief A batch site's name, "<systemName> — <site>". */
    static QString batchRowName(const QVariantMap& site, const QString& systemName);
    /** @brief Write @p text into @p dir and append its importGeneratedFiles() entry to @p files; false on a write error. */
    static bool stageBatchFile(const QString& dir, const QString& kind, const QString& text, const QString& systemName,
                               QVariantMap origin, const QString& siteIds, QVariantList* files);

    /**
     * @brief Retire the batch in flight after a failure: cancel its requests, drop their replies (the generation
     * moves on, so finishSystemLoad() never runs on part of a system), and settle busy. Leaves the error as set.
     */
    void dropBatchReplies();

    /** @brief Regenerate and commit the pending refresh. GUI thread only. */
    void completeRefresh();
    /** @brief The pending refresh's channel map, from the sites it records (matched by siteId); false with the error
     *         set when none is listed any more or nothing could be generated. */
    bool refreshChanText(QString* text);
    /** @brief The pending refresh's talkgroup list, from the system's talkgroups and the stored listening policy
     *         only; false with the error set when no talkgroup is writable (the stored copy is kept). */
    bool refreshGroupText(QString* text);

    /** A refresh that is over and still to be answered: before anything is said that somebody can act on. */
    struct EndedRefresh {
        int row = -1; // none
        /* Of a shared file, whose row is where it is when the answer goes out. */
        QString sharedPath;
    };

    /** @brief Forget the pending refresh, if there is one. */
    EndedRefresh forgetRefresh();
    /** @brief Answer @p ended, unless it is none. */
    void answerRefresh(const EndedRefresh& ended, const QVariantMap& result);
    /** @brief Report a refresh outcome and forget the pending state. */
    void endRefresh(const QVariantMap& result);

    /**
     * @brief Answer a refresh that will never complete, which forgetRefresh()
     *        gave, without leaving its caller waiting.
     *
     * refreshRow() documents that a true return means refreshFinished() follows,
     * so every path that abandons one - a second request, a cancel - has to say
     * so. No-op when none was pending.
     */
    void abandonRefresh(const EndedRefresh& ended);

    AppPrefs* m_prefs = nullptr;
    ImportedFilesModel* m_importedFiles = nullptr;
    DecoderHost* m_host = nullptr;
    QPointer<LocationRequests> m_locationRequests;
    dsd_rr_client* m_client = nullptr;

    /* Never persisted here, never shown. */
    QString m_password;
    /* The username it was entered beside, or the first one stored after it was entered with none; empty while there is
     * none. It goes out with that one and no other. */
    QString m_passwordOwner;
    /* It came from restorePassword(). */
    bool m_passwordRestored = false;
    /* Bumped by every credential edit. A request records the revision it was
     * sent under, so a verdict for older credentials is recognisable as such. */
    quint64 m_credRevision = 0;
    int m_accountState = AccountNone;
    QString m_accountMessage;

    struct OwnedSink {
        const QObject* owner = nullptr;
        VerifiedSink sink;
    };

    std::vector<OwnedSink> m_verifiedSinks;

    QString m_statusText;
    QString m_errorText;
    int m_errorKind = NoError;
    int m_outstanding = 0;
    /* Bumped on every new request batch and on cancel, so a reply that arrives
     * after the user moved on is dropped instead of overwriting fresh state. */
    quint64 m_generation = 1;
    QList<quint64> m_pendingIds;
    qint64 m_locationRequestId = 0;
    quint64 m_locationGeneration = 0;

    QVariantList m_countries;
    QVariantList m_states;
    QVariantList m_counties;
    QVariantList m_systems;
    QVariantList m_sites;
    QVariantMap m_systemDetails;
    QVariantMap m_talkgroupSummary;
    /* The last batch preview (#962): each site's plan with its channel-map text, the batch's one talkgroup text or the
     * saved list it reuses, and the token the preview handed QML. performImport() takes only the current token. */
    QVariantList m_batchPlans;
    QString m_batchGroupText;
    QString m_batchGroupReuse;
    qulonglong m_batchToken = 0;

    /* The fetched C data, kept because the generators read the structs, not the
     * QVariant views. Freed here and nowhere else. */
    int m_sid = 0;
    dsd_rr_protocol m_protocol = DSD_RR_PROTO_UNSUPPORTED;
    bool m_recordSaysSimulcast = false;
    bool m_recordSaysEsk = false;
    dsd_rr_site_list m_siteData;
    dsd_rr_talkgroup_list m_talkgroupData;
    dsd_rr_talkgroup_cat_list m_talkgroupCatData{};
    /* How many of the four system calls are still outstanding, so the preview is
     * assembled once rather than four times. */
    int m_systemPending = 0;

    /* The library row a refresh is fetching for, or -1. Cleared by startBatch(),
     * so any other action the user takes retires a refresh still in flight. */
    int m_refreshRow = -1;
    /* The row's IDENTITY, which is its stored path (imported_files_model.h) - an
     * index is only where it sat when the user tapped. The imports library stays
     * interactive across the four fetches this waits on, so a row removed
     * meanwhile shifts every later index down and completing on the index would
     * overwrite a different file in place. */
    QString m_refreshPath;
    /* The row as the refresh found it (ImportedFilesModel::refreshSnapshot()): the commit installs only over that
     * row and file, never over an update from a file, a same-name import or a session's talkgroup edit made since. */
    QVariantMap m_refreshSnapshot;
    /* The same of a shared file: what the user saw, with its record. Null when files are not shared. */
    std::shared_ptr<const SharedImport> m_refreshSeen;
    QString m_refreshKind;
    /* Every site to regenerate from, as TrsSite.siteId in selection order.
     * siteId and never the RF site number: a system numbers several sites the
     * same, so a number could name the wrong tower. */
    QList<int> m_refreshSiteIds;
    /* The partial-encryption answer the original import was given, so a refresh
     * regenerates the same group CSV instead of the UI default. */
    int m_refreshEncryptionPolicy = DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL;
    /* Shared files: what the library was asked for and has not answered, by its request: imports, and the path of each
     * file that is refreshed. */
    QHash<int, Import> m_sharedImports;
    QHash<int, QString> m_sharedRefreshes;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_RADIO_REFERENCE_MODEL_H_ */
