// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Saved radio systems the home screen lists, persisted as JSON.
 *
 * A "system" is everything one tap needs to start listening: the input spec, the
 * decode selection, trunking, and any per-system tuner overrides. Persistence is a
 * single JSON file in the app data directory, small and human-recoverable. Lists
 * grow to hundreds of rows (a per-site RadioReference import adds one per site),
 * and load() brings older rows up to the current rules in place, without schema
 * versions.
 *
 * When the window works on the library that the programs share (shared_lists.h), the
 * rows are the library's and each change is one of its operations. Nothing is
 * repaired in the store then: what load() brings up to date is so in the rows alone.
 */

#ifndef DSD_NEO_SRC_UI_QT_SAVED_SYSTEMS_MODEL_H_
#define DSD_NEO_SRC_UI_QT_SAVED_SYSTEMS_MODEL_H_

#include <QAbstractListModel>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>
#include <functional>
#include <memory>
#include <type_traits> // IWYU pragma: keep -- QPointer's conversion checks.
#include <vector>

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include "shared_lists.h"

class QByteArray;

namespace dsd_qt {
class ReplayStore;
struct SharedFilePaths;

class SavedSystemsModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    /* The library's systems cannot be read now: none of them is shown, which is not the same as having none. */
    Q_PROPERTY(bool unreadable READ isUnreadable NOTIFY countChanged)
    /* Issue #902: the viewer's local day, {startMs, revision}: the instant today began (ms since the Unix epoch) and
       the shared LocalDayWatch's revision, a new map whenever the day changes. QML bindings that say a time with its
       date only when it is not today read this, so they follow midnight, a sleep through it and a clock change. */
    Q_PROPERTY(QVariantMap localDay READ localDay NOTIFY localDayChanged)

  public:
    enum Roles {
        NameRole = Qt::UserRole + 1,
        SourceTypeRole, // "usb" | "airspy" | "rtltcp" | "udp" | "tcp" | "file"
        HostRole,
        PortRole,
        FreqMhzRole, // e.g. "851.375"; empty for PCM/file sources
        DecodeFlagRole,
        TrunkingRole,
        GainDbRole,       // -1 = use the app-wide default
        HangtimeRole,     // seconds as a string; empty = app default
        PpmRole,          // INT_MIN sentinel avoided; stored as string, empty = default
        BandwidthKhzRole, // -1 = default
        BiasTeeRole,      // tri-state: -1 = follow the app-wide pref, 0 = off, 1 = on
        ExtraArgsRole,
        FilePathRole,
        LastHeardRole,          // seconds since epoch; 0 = never
        ChanCsvPathRole,        // imported channel map (-C); empty = none
        GroupCsvPathRole,       // imported group list (-G); empty = none
        KeyCsvPathRole,         // imported key file (-k/-K); empty = none
        KeyCsvHexRole,          // true = hex keys (-K), false = decimal (-k)
        P25BandplanCsvPathRole, // imported P25 band plan (--p25-bandplan); empty = none
        SrcCsvPathRole,         // imported radio ID aliases (--src-csv); empty = none
        UidRole,
        EncKeyTypeRole,
        EncForceKeyRole,
        RrSidRole,
        RrSiteIdRole,
        SiteNameRole,
        SiteLatRole,
        SiteLonRole,
        HasSitePosRole,
        AvoidSiteRole,
        AirspyRole,
        PlaceRole,              // RadioReference place, validPlace()'s form; empty = none
        KeyConfiguredRole,      // a direct key, a key file or a decryption profile: whether one is set, never which
        RememberTalkgroupsRole, // issue #903: learn the talkgroups heard on it; true unless turned off
        RtlSerialRole,          // the RTL-SDR's USB serial as typed; empty selects the first device
    };

    /**
     * @brief @p raw as a stored place, or an empty map when it is none or breaks the schema anywhere.
     *
     * A place is `{states: [{stid, name?}], counties: [{ctid, stid?, name?}], candidateStates: [stid]}`: RadioReference
     * ids, whole numbers (not text) in 1..INT32_MAX; names text of at most 128 characters (an empty one is left out);
     * at most 64 states, 64 candidate states and 512 counties. Entries repeating an id merge into the first, which takes
     * only what it lacked. Unknown keys are ignored. A place with no entry at all is none.
     */
    static QVariantMap validPlace(const QVariant& raw);

    /**
     * @brief @p raw as stored DMR Tier III channels (discussion #900 F3): `[{lpcn, hz}]`, the user's channels over the
     * channel map, hz 0 for a hidden one. Only valid entries (a map with a whole-number lpcn 1..4094 and hz 0 or
     * 100000..2147483647: an integer, or a double with no fraction; never a bool, text or a fraction), the first for
     * each channel, at most 256, by channel ascending; an empty list for anything else.
     */
    static QVariantList validDmrChannels(const QVariant& raw);

    /**
     * @brief @p raw as a stored rrSiteFreqsHz: every frequency RadioReference lists for the row's site, in Hz, ascending,
     * each once. Only a list whose every entry is a whole number (an integer, or a double with no fraction; never a
     * bool, text or a fraction) from kSiteFreqMinHz to kSiteFreqMaxHz (freq_mhz.h) is kept, sorted and with repeats
     * dropped; anything else is an empty list.
     */
    static QVariantList validSiteFreqsHz(const QVariant& raw);

    /** @brief Where a start of saved system @p uid (a canonical uid) writes its --dmr-chan-overrides file; remove()
     *  deletes it with the system. */
    static QString dmrChannelsFilePath(const QString& uid);

    /**
     * @brief Write @p csv as saved system @p uid's channels file (dmrChannelsFilePath()), owner-only, never through a
     * link: the dmr_channels folder must be a real folder (made when absent), and the file is
     * replaced, a link at it included (the link goes, never what it names), by renaming a private temporary file
     * written beside it (<dsd-neo/platform/file_compat.h>). False, with @p reason, when it was not written.
     */
    static bool writeDmrChannelsFile(const QString& uid, const QByteArray& csv, QString* reason);

    /** @brief Remove saved system @p uid's channels file, only in a real dmr_channels folder: a link at the file goes,
     *  never what it names, and nothing is removed through a linked folder. */
    static void removeDmrChannelsFile(const QString& uid);

    /** @brief The saved system @p uid's DMR Tier III channels (validDmrChannels()'s form); empty for an unknown uid. */
    Q_INVOKABLE QVariantList dmrChannels(const QString& uid) const;

    /**
     * @brief Keep one channel edit the decoder accepted (DSD_APP_DMR_CHANNEL_SET_OK) on saved system @p uid: @p op 1
     * sets channel @p lpcn to @p hz, 2 hides it (hz 0; @p hz not read), 3 drops its entry. Persists first, and touches
     * no other field: never the channel map file or the RadioReference provenance.
     *
     * @return {ok: bool, error: ""} on success; otherwise ok false and error "no-system" (no such uid), "invalid" (no
     *         such channel, frequency or operation), "full" (a 257th channel), "not-saved" (the save failed; nothing
     *         changed) or "session-only" (a restore of a channel with no entry: nothing saved with the system set it,
     *         so there is nothing to keep). One dataChanged follows a change. Every start
     *         of the system passes the entries (SessionArgsBuilder), after every option the user typed, and the decoder
     *         applies them when the session decodes DMR frames and runs no trunk scan.
     *
     * On the library "error" "not-saved" comes with lastSave(), which can also be that nobody can tell.
     *
     * @param opened On the library the system as it was when the decoder was asked (sharedRecord()): channels that
     *               another program changed since are not overwritten. Null: as it is now.
     */
    Q_INVOKABLE QVariantMap applyDmrChannelEdit(const QString& uid, int lpcn, int op, qint64 hz,
                                                const dsd_qt::OpenedRecord& opened = {});

    /** @brief The library's record of system @p uid as it is shown, for one form or request; null for none and on the
     *  window's own lists. */
    OpenedRecord sharedRecord(const QString& uid) const;

    /** Fills names and county links a place lacks from what is already known (no network); may leave it as it was. */
    using PlaceNameFill = std::function<void(QVariantMap& place)>;
    /** @brief The fill add() and update() run on a place whose ids are new, before they save. Empty = none. */
    void setPlaceNameCache(PlaceNameFill fill);

    /** Private-store secret access for session argument assembly only. Not invokable from QML.
     * QString copies cannot promise erasure. Never log or export the returned value. */
    QString keyValueForUid(const QString& uid) const;

    /**
     * @brief The replay copies' owner (#832): add() and update() adopt a copy a row gains before they save, update()
     * and remove() release one no row names any more after they saved. Both save a cached file the migration moved
     * this session as its copy (ReplayStore::migratedPath()). Without one, file paths are only stored.
     */
    void setReplayStore(ReplayStore* replays);

    /** @brief Whether saved_systems.json read cleanly, or was absent, at load: what a deletion on its contents needs. */
    bool
    storeLoaded() const {
        return m_storeLoaded;
    }

    /** @brief Every non-empty filePath the systems hold (a replay's file), each once. */
    QStringList filePaths() const;

    /** Puts the files the systems play in @p paths; false, and nothing put, when they are not known. */
    using FilePathsAnswer = std::function<bool(QStringList* paths)>;
    /**
     * @brief What answers which files the systems play, as they are at each call, on any thread (the recording store asks
     * from its worker, also while Qt is paused in the background) and past this model's end, with its last rows.
     *
     * Only systems whose source is a file: one that was switched to a receiver keeps its path and does not play it. A path
     * is in the answer before the store names it, and after a save that failed until one works. The answer is false for as
     * long as storeLoaded() is: systems this run could not read may name any file.
     */
    FilePathsAnswer filePathsAnswer() const;

    /** @brief A row to point at a new replay file, while it still names the old one. */
    struct FilePathMove {
        QString uid;
        QString from;
        QString to;
    };

    /**
     * @brief Point each row @p moves names by uid at its new file, when its filePath is still the old one. Persists
     * first; the replay store is not told (the caller owns the copies).
     *
     * On the library a row that another program changed meanwhile keeps its path, and the others move.
     *
     * @param applied Receives every new path a row now names (empty when nothing moved or the save failed); when nobody
     *                can tell whether it was saved, every one that a row may name.
     * @return false when the save failed; nothing changed then, as far as anybody can tell.
     */
    bool moveFilePaths(const QList<FilePathMove>& moves, QStringList* applied);

    /**
     * @brief @p candidate in the form this model stores a UID (a brace-less UUID), or empty when it is no UUID.
     *
     * Loading adopts a stored UID through this and replaces one it rejects; a restored backup is held to it too.
     */
    static QString canonicalUid(const QString& candidate);

    explicit SavedSystemsModel(QObject* parent = nullptr);
    ~SavedSystemsModel() override;

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int
    count() const {
        return static_cast<int>(m_rows.size());
    }

    bool
    isUnreadable() const {
        return m_lists != nullptr && m_lists->isUnread(dsd_library::Store::Systems);
    }

    /** @brief Append a system from the wizard's field map. Persists immediately. */
    Q_INVOKABLE bool add(const QVariantMap& system);

    /** Append with a retained private key, resolved by stable source UID. No key
     * value crosses the QML boundary. Returns false without adding a row when
     * the source/key is absent, the type differs, or a replacement value is supplied.
     * QString copies retain the private store's existing erasure limitations. */
    Q_INVOKABLE bool addWithKeyFrom(const QString& sourceUid, const QVariantMap& system);

    /**
     * @brief Append every system in @p systems (a per-site import's rows), all in one save, or none of them.
     *
     * Every row is checked first as add() checks it, and, when @p keySourceUid names a row, takes that row's retained
     * key as addWithKeyFrom() would; an empty @p keySourceUid takes keys from the maps, as add() does. Each row gets
     * a fresh UID, its replay copy is adopted before the save (a copy adopted before a save that fails stays kept, as
     * add()'s does), and its place is filled from the place-name cache. One rowsInserted range follows the save.
     * Each map may carry update()'s "importIntent": "rejected", or "accepted" without a usable site, saves the row with
     * none of the map's RadioReference provenance but its place; any value other than those and "none" refuses all.
     *
     * On the library each map can have "pickedFiles" (take_picked()), and every import that it names has to be in there.
     * lastSave() has in "uids" the ids that the systems got. A form gives each map its newForm() as "form": when nobody
     * could tell whether they were saved, its next try adds none that is there a second time, and what it says otherwise
     * then is an edit of it (SharedLists::add()).
     *
     * @return The first inserted row, or -1 when nothing was inserted (an empty list, a refused row or key, a replay
     *         copy that could not be adopted, or a failed save); no signal then. On the library -1 is no proof that
     *         nothing is there: after an uncertain save, and after a second try whose edit was refused, the lists were read
     *         again (modelReset), with what is in. A second try can succeed without a new row: the first system's then.
     */
    Q_INVOKABLE int addAll(const QVariantList& systems, const QString& keySourceUid);
    /** @brief The system that a form opened with the value @p opened (get()) has now: as it opened it, with what it has
     *  saved since. What the form leaves unchanged is told by this, and not by what it kept itself. Empty without one. */
    Q_INVOKABLE QVariantMap openedNow(const QVariant& opened);
    /** @brief What a form of new systems begins with, for addAll(): each time it opens another one. Undefined on the
     *  window's own lists. */
    Q_INVOKABLE QVariant newForm() const;

    /** Why a row about to be saved would not start as saved (its own receiver, its key and profile resolved), or empty
     *  when it would: SessionArgsBuilder::savedRowError(). The map can carry the row's private key ("encKeyValue");
     *  it stays in C++. */
    using SavedRowCheck = std::function<QString(const QVariantMap& system)>;
    /** @brief The start check addSitesLike() holds every row it builds to. Without one it adds nothing. */
    void setSavedRowCheck(SavedRowCheck check);

    /**
     * @brief Add RadioReference sites to the site group of saved system @p leadUid (issue #962, Add sites), each a new
     * row built from that lead row, all in one save or none.
     *
     * The lead must still exist, still be in group @p leadGroupKey (site_group_key(), as the caller read it) and still be
     * saved on receiver @p leadReceiver (receiverIdentity(), as the caller read it: the new sites copy it). Each of
     * @p sites is what an import gives per site: {freqMhz, decodeFlag, trunking, chanCsvPath, groupCsvPath, rrSid,
     * rrSiteId, siteName, siteLat, siteLon, hasSitePos, place}; any other key is ignored. Every rrSid must be the
     * lead's, every rrSiteId positive, distinct and not already in the group (on any receiver).
     *
     * A new row takes from the lead its receiver and tuner (sourceType, host, port, filePath, rtlSerial, airspy, gainDb,
     * ppm, hangtime, bandwidthKhz, biasTee), extraArgs, rememberTalkgroups, its key list, key type, force key and
     * decryption profile, its band plan and radio alias list, and its private key by addAll()'s retained-key rule (the
     * lead is the key source only when it holds one). Never its uid, name, avoid, last heard, DMR Tier III channels or
     * radioSettings (those belong to the site they were set on). From its site: the name "<group title> — <siteName>"
     * (site_group_title() of the lead), the frequency, decode flag, trunking, channel map, talkgroup list,
     * RadioReference ids, site name, position and place. Every row must pass the start check (setSavedRowCheck())
     * before anything is saved, then all are appended as addAll() appends them.
     *
     * @return {ok: true, first: <first new row>, count: <rows added>}, or {ok: false, error, message, site}: error
     *         "lead-changed" (the lead is gone, no longer in @p leadGroupKey or no longer on @p leadReceiver), "invalid-site" (no sites, a site that is
     *         no map, a site id that is not positive or repeats, or a site of another system), "already-saved" (a site
     *         already in the group), "start-refused" (a row the start check refuses) or "not-saved" (the save failed);
     *         message the sentence to show and site the site it names, empty when none. Nothing is saved then, or on
     *         the library nobody can tell (lastSave()): a site that is there after all is "already-saved" the next time.
     *         There the lead is also looked at in the save, whose refusal is "not-saved". The files that the lead names,
     *         and a talkgroup list without a mark that a system names already, go in as they are then.
     */
    Q_INVOKABLE QVariantMap addSitesLike(const QString& leadUid, const QString& leadGroupKey,
                                         const QString& leadReceiver, const QVariantList& sites);

    /**
     * @brief Replace one system's fields. Unknown keys are ignored. Persists first; false leaves the row as it was.
     *
     * @p system may carry "importIntent", which is never stored and says what the edit is:
     *
     * - absent or "none": an ordinary edit or patch. When tuningChangeEndsSite() of the saved row and @p system says
     *   the row no longer tunes its imported site, the row's stored RadioReference provenance and geography are
     *   cleared (rr_provenance_cleared(): its group, its avoid, which only the group's site chooser could lift, its
     *   site name, position, place and rrSiteFreqsHz). What @p system itself carries of importProvenanceFields() is
     *   then applied, validated. Otherwise every field @p system carries is applied over the row and the rest stay (a
     *   place-only patch keeps the site).
     * - "accepted": an edit-mode re-import whose fresh provenance the caller kept (tuningChangeEndsSite() of the
     *   imported site and the draft said no). With a usable site (rrSid and rrSiteId above 0) the row's provenance is
     *   replaced as a unit by what @p system carries of it; the avoid stays only when the site is the row's own
     *   (same rrSid and rrSiteId), and is cleared for another. Without one it is "rejected".
     * - "rejected": a re-import whose provenance the caller dropped: the row's provenance is cleared and none of
     *   @p system's is taken, but for a place it carries (an import without a site, such as a conventional repeater
     *   list, still places the row).
     *
     * Any other value is refused (false). A changed siteName of the row's own site renames a generated
     * "base — oldSite" name (never on a rejected import).
     *
     * On the library @p system can carry "opened", get()'s value when the form opened, and "pickedFiles" (take_picked()).
     * The system is the one that was opened then, whatever row it has by now, and all that follows from the edit
     * follows from what was opened. Only what the edit changes is saved, and the row is what the library has after it:
     * also what another program changed. lastSave() tells a refusal from an answer that nobody knows. After one that
     * nobody knows the next edit finds out first what became of it, and is refused while that cannot be read.
     * With "over", the "theirs" of the lastSave() of a clash, it goes over what the other program made of the system
     * (Library::save(), @p seen).
     */
    Q_INVOKABLE bool update(int row, const QVariantMap& system);
    /** @brief update(), if @p check says yes to the library that the edit goes into. On the window's own lists, which no
     *  other program changes, it is not asked. */
    bool updateIf(int row, const QVariantMap& system, const dsd_library::Library::Check& check);

    /**
     * @brief What became of the last change of this model that somebody asked for: shared_answer(), until the next one.
     *
     * Empty for what was refused before the library was asked: there the yes or no of the call is all there is. On the
     * window's own lists it is own_lists_refusal(), and empty for any other failure. Names and places that come in by themselves, and when a system was last heard, leave it as
     * it is.
     */
    Q_INVOKABLE QVariantMap
    lastSave() const {
        return m_lastSave;
    }

    /**
     * @brief Whether the edit @p draft ends the RadioReference site @p previous was imported as (one rule for update()
     * and the wizard). @p previous is the saved row for an ordinary edit, or the imported site (its tuning answers and
     * its rrSiteFreqsHz) for a re-import draft.
     *
     * Only the tuningProvenanceFields() @p draft carries are compared; an omitted one is unchanged. freqMhz is compared
     * as the Hz it tunes (freq_mhz_hz()): the same text (two empty fields of audio or file rows included) or the same
     * Hz in another spelling is no change; a text that tunes nothing on either side is a change; another Hz (one Hz
     * apart included) keeps the site only when it is one of @p previous's rrSiteFreqsHz and no other field changed.
     * Every other field changes on any other value.
     */
    Q_INVOKABLE static bool tuningChangeEndsSite(const QVariantMap& previous, const QVariantMap& draft);

    /** Persist confirmed Radio controls by stable identity, preserving unrelated wizard fields. @p asked can have
     *  "opened", as the system was when the decoder was asked (update()). */
    Q_INVOKABLE bool updateRadioSettings(const QString& uid, const QVariantMap& asked);

    /**
     * @brief Whether attachGroupList() would attach a list to system @p uid: it exists, has no group list, every
     * tuningProvenanceFields() value equals what @p tuning (captured when the list was requested, with
     * groupListTuningFields()) holds for it, a missing one included (freqMhz as the Hz it tunes, so another spelling
     * is the same tuning while another frequency of the same site is not), it is still the RadioReference site
     * (rrSid and rrSiteId, both captured) the session started, and @p tuning names the same receiver: source and
     * endpoint (receiver_identity()), every receiver field captured. A refresh of rrSiteFreqsHz alone changes none of
     * that. Lets the caller tell a refusal from a failed save.
     */
    Q_INVOKABLE bool groupListAttachable(const QString& uid, const QVariantMap& tuning) const;
    /**
     * @brief Attach the talkgroup list at @p path as system @p uid's group list (issue #903, Save talkgroup list).
     *
     * Only when groupListAttachable(uid, tuning) and @p path is not empty. It sets groupCsvPath alone and is no edit:
     * the RadioReference ids, avoid, site name, position and place stay, since a list saved from the session describes
     * nothing of the site (update() would clear them). Persists first; false leaves the row as it was. One dataChanged.
     *
     * On the library @p tuning has "opened" too, which is among groupListTuningFields() there, and the system must still
     * be as it was then in all of that. @p mark is the mark of the list (ImportedFilesModel::markOf()).
     */
    Q_INVOKABLE bool attachGroupList(const QString& uid, const QString& path, const QVariantMap& tuning,
                                     const QString& mark = QString());

    /**
     * @brief Forget one confirmed Radio control (issue #899, B11): "Clear saved squelch" takes @p key "squelch" out,
     * so the system's next start runs what it would without it (the app's default squelch on an analog start).
     *
     * Only that key goes; the other saved controls and every wizard field stay. Persists first. True when the key is
     * no longer saved (a system that had none included); false for an unknown @p uid, a key that is no Radio control
     * ("squelch", "modulation", "decodeFlag"), or a failed save, which leaves the row as it was.
     */
    Q_INVOKABLE bool clearRadioSetting(const QString& uid, const QString& key);

    /**
     * @brief Remove one system. Persists first: on a failed save it returns false, keeps the row and signals nothing.
     *
     * A saved removal signals rowsAboutToBeRemoved/rowsRemoved, then sitesChanged and countChanged, so whatever
     * follows rows out of the model sees only removals that will hold.
     *
     * On the library a system that scan lists need is refused, with lastSave() "in-use" and those lists, unless each of
     * them is in @p agreed: the uids of the lists that the user was told. So is one that another program changed. While
     * the systems are unreadable no row is there to be removed: lastSave() says so, and they are read again.
     * @p opened, get()'s value when the user was asked, is the system that goes, whatever row it has by now: one that
     * another program changed since is a "clash", and the list shows it as it is then, for the next question.
     */
    Q_INVOKABLE bool remove(int row, const QStringList& agreed = QStringList(), const QVariant& opened = QVariant());

    /** Why the receiver options typed for a row would choose another input than the receiver @p kind
     *  ("usb", "rtltcp" or "airspy") a quick edit writes, or an empty map: {field, message}, field "decodeFlag",
     *  "extraArgs" or "appExtraArgs" (Settings). SessionArgsBuilder::receiverOptionConflict(). */
    using ReceiverOptionCheck = std::function<QVariantMap(const QVariantMap& system, const QString& kind)>;
    /** @brief The option check updateReceiver() holds a row to. Without one it changes nothing. */
    void setReceiverOptionCheck(ReceiverOptionCheck check);

    /**
     * @brief Switch saved system @p uid to the receiver @p receiver ({kind, rtlSerial, host, port, airspy}), as the
     * wizard's Source step writes it: kind "usb" sets rtlSerial (exactly as given; empty is any dongle); "rtltcp" sets
     * host and port and clears rtlSerial; "airspy" sets the airspy settings as one map and clears rtlSerial. Every other
     * field stays: tuner gain, PPM, bias tee, bandwidth, hang time, radio settings, extra options, files, keys,
     * RadioReference provenance, avoid, name, and the other kinds' host, port and airspy fields, which a later switch
     * back can offer again (get() returns them).
     *
     * Refused, with nothing written and no signal, when: the row is gone ("gone"); it is not saved on usb, rtltcp or
     * airspy ("unsupported"); the kind or its fields fail app_receiver_error() ("invalid", field "kind", "rtlSerial",
     * "host", "port" or "airspy"); the decode flag, extra options or Settings extras choose the input or override the
     * endpoint (setReceiverOptionCheck(); "options", its field); the switched row would not start as saved with its
     * own key and profile (setSavedRowCheck(); "start-refused"); it would be the same site (rrSid, rrSiteId) on the same
     * receiver (receiver_identity()) as another row ("duplicate"); or the save failed ("not-saved"). Without either
     * check nothing is written ("start-refused").
     *
     * @return {ok: true} (a switch to what the row already holds saves nothing and signals nothing), or {ok: false,
     *         reason, field, message}: field the receiver field or the option field at fault, empty when none;
     *         message a sentence to show. A switch that saves sends one dataChanged, then sitesChanged. On the library
     *         @p receiver can have "opened" (update()), and lastSave() tells more of "not-saved". "duplicate" is about the
     *         systems that are shown: a copy that another program made in that moment is there beside it.
     */
    Q_INVOKABLE QVariantMap updateReceiver(const QString& uid, const QVariantMap& receiver);

    /** @brief The field names whose change in update() clears a row's RadioReference provenance. */
    Q_INVOKABLE QStringList tuningProvenanceFields() const;
    /** @brief The RadioReference provenance fields a re-import carries of its site and update() replaces or clears as
     *  a unit: rrSid, rrSiteId, siteName, siteLat, siteLon, hasSitePos, place and rrSiteFreqsHz. */
    Q_INVOKABLE QStringList importProvenanceFields() const;
    /** @brief The fields a Save talkgroup list request captures for groupListAttachable() (issue #903): the
     *  tuningProvenanceFields(), the saved site's rrSid and rrSiteId, and the receiver's (sourceType, host, port,
     *  filePath, airspy, rtlSerial). */
    Q_INVOKABLE QStringList groupListTuningFields() const;
    /** @brief One system as a field map, for the wizard's edit path and argv building. */
    Q_INVOKABLE QVariantMap get(int row) const;
    /** @brief Row @p row's site group key (site_group_key(): its RadioReference system), read from its fields; empty
     *         for a row in no group or out of range. */
    QString groupKey(int row) const;
    /** @brief The rows of @p row's site group (groupKey()), in row order; empty for a row in no group. nearestRow()
     *         and siteCount() read the same group. */
    Q_INVOKABLE QVariantList siblingRows(int row) const;
    /** @brief Row @p row's site group key (groupKey()) for QML; empty out of range or for a row in no group. */
    Q_INVOKABLE QString siteGroupKey(int row) const;
    /** @brief The receiver row @p row is saved on (receiver_identity()); empty out of range. */
    Q_INVOKABLE QString receiverIdentity(int row) const;
    /** @brief What names system @p uid apart from the other sites of its card that have its name
     *         (site_disambiguation()): its receiver, its source, or its place among copies on one receiver ("(2)");
     *         empty when its name is the only one of its kind on its card, for a row in no group, or an unknown uid. */
    Q_INVOKABLE QString siteDisambiguation(const QString& uid) const;
    /** @brief The receiver system @p uid is saved on, as its site's lists name it (site_receiver_text()): "USB",
     *         "RTL-TCP <host>:<port>", "Airspy <SERIAL>", or the source of network audio and a file; empty for any other
     *         source or an unknown uid. */
    Q_INVOKABLE QString receiverLabel(const QString& uid) const;
    /** @brief System @p uid's name in a list of its card's sites (site_disambiguated_name()): its site name (else its
     *         name), with siteDisambiguation() where it has one; empty for an unknown uid. */
    Q_INVOKABLE QString siteLabel(const QString& uid) const;
    /** @brief The title of row @p row's site group: site_group_title() of the group's lead, its first row in row order
     *         (siblingRows()); empty out of range or for a row in no group. */
    Q_INVOKABLE QString siteGroupTitle(int row) const;
    /** @brief The rows whose groupKey() is @p key, in row order; empty for an empty key. */
    QVariantList groupRows(const QString& key) const;
    /** @brief Whether GPS roaming (#786) may start row @p row, read from its own fields (site_roamable()); false out of
     *         range. Roaming also needs the app-wide extra arguments to be empty, which this does not read. */
    Q_INVOKABLE bool roamable(int row) const;
    Q_INVOKABLE int nearestRow(int row, double lat, double lon) const;
    Q_INVOKABLE int siteCount(int row) const;
    Q_INVOKABLE double distanceKm(int row, double lat, double lon) const;
    /** @brief Mark a grouped site avoided or not; false when the row is unknown or the save failed. */
    Q_INVOKABLE bool setAvoidSite(int row, bool avoid);
    Q_INVOKABLE int rowForUid(const QString& uid) const;
    /** @brief Every system's uid. */
    QSet<QString> uids() const;
    /** @brief The uids of the systems with rememberTalkgroups on (issue #903). */
    QSet<QString> rememberingUids() const;
    Q_INVOKABLE QVariantMap getByUid(const QString& uid) const;

    /**
     * @brief Stamp lastHeard = now; called when a session on this system starts.
     *
     * Persists first, and a failed save leaves lastHeard as it was. Recency is advisory, so nothing is reported.
     */
    Q_INVOKABLE void touch(int row);

    /**
     * @brief The real clock lastHeard is stamped from, in ms since the Unix epoch.
     *
     * For QML that ages lastHeard ("Last listened 2 minutes ago"): the age of the viewer's own
     * listening is real time, and reading it here keeps the stamp and the age on one clock.
     */
    Q_INVOKABLE qint64 realtimeNowMs() const;

    /** @brief The local day as LocalDayWatch publishes it: {startMs, revision}. */
    QVariantMap localDay() const;

#ifdef DSD_NEO_TEST_HOOKS
    /** @brief Read @p clock (ms since the Unix epoch) for realtimeNowMs() and touch(); null is the real clock again. */
    void setRealtimeClockForTest(qint64 (*clock)());
    /** How many cards' site labels were worked out since the model was made (siteLabel(), siteDisambiguation()). */
    int siteLabelBuildsForTest() const;
#endif

    /** @brief Names of systems whose CSV fields reference @p path; for delete warnings. */
    Q_INVOKABLE QStringList systemsReferencingPath(const QString& path) const;

    /** @brief Every non-empty path the systems' CSV fields hold, each once: what clearCsvPath() can clear. */
    QStringList csvPaths() const;

    /**
     * @brief Blank every CSV field matching @p path, in every system. Persists first.
     *
     * Called when a library file is removed: a saved system pointing at a
     * deleted file would otherwise fail its next start with an opaque
     * "configure failed". A row that loses a file loses its RadioReference
     * provenance and geography too (rr_provenance_cleared()), except where
     * @p fromRadioReference is false (the user's own file, such as a saved
     * talkgroup list) and the file was only the row's group list: that file
     * never described the site, so the row keeps it. One dataChanged spans the
     * changed rows. Returns false, with every row unchanged, when the save
     * fails, and true when nothing referenced @p path.
     */
    Q_INVOKABLE bool clearCsvPath(const QString& path, bool fromRadioReference = true);

    /**
     * @brief Clear the RadioReference provenance and geography of every system whose CSV fields name @p path, keeping
     * the path. Persists first.
     *
     * Called once the user's own bytes replaced a library file in place: the file no longer describes the site the
     * rows came from. Returns false, with every row unchanged, when the save fails; true when nothing names @p path.
     */
    Q_INVOKABLE bool invalidatePathProvenance(const QString& path);

    /**
     * @brief RadioReference's names for state @p stid and its counties, applied to every row whose place names those
     * ids: the state's name, each listed county's name and its link to @p stid, and @p stid in the row's states once
     * one of its counties links to it. Metadata only, one save, one dataChanged spanning the changed rows.
     *
     * @return false when the save failed (every row as it was); true otherwise, nothing to change included. On the
     *         library also false when a row that another program changed meanwhile was left as it is: to be tried again.
     */
    bool applyPlaceNames(int stid, const QString& stateName, const QHash<int, QString>& countyNames);

    /** @brief applyPlaceNames()'s rule on one place (a cache fill's): true when @p place changed. */
    static bool namePlace(QVariantMap& place, int stid, const QString& stateName,
                          const QHash<int, QString>& countyNames);

    /** @brief Whether anything in @p place still lacks a name or, for a county, its state link; or it has candidate
     *         states and no state yet. */
    static bool placeNeedsNames(const QVariantMap& place);

    /** @brief One saved site's fresh RadioReference record, for refreshSites(). */
    struct SiteRefresh {
        QString uid;
        int rrSid = 0;
        int rrSiteId = 0;
        /** What the record says now: siteName, siteLat, siteLon, hasSitePos, place and rrSiteFreqsHz, each optional
         *  (a list given replaces the stored one, an empty list included). */
        QVariantMap fields;
    };

    /**
     * @brief Update from RadioReference's fresh records, applied to every row a refresh names by uid that is still
     * the site @p rrSid / @p rrSiteId it describes (a row edited onto another site meanwhile is left alone).
     *
     * Metadata only, as update() takes them without a tuning change: the site name (a changed one renames a generated
     * "base — oldSite" name), the position, the place (filled from the place-name cache when its ids are new), the
     * site's frequencies (rrSiteFreqsHz, replaced, never merged). One
     * save, then one dataChanged spanning the changed rows and sitesChanged.
     *
     * @param left Optional. Receives the uids of the rows that were left as they were, because another program changed
     *             or removed them meanwhile; only on the library.
     * @return The rows that were still the site they describe (changed or not), or -1 when the save failed (every
     *         row as it was, no signal).
     */
    int refreshSites(const QList<SiteRefresh>& refreshes, QStringList* left = nullptr);

  Q_SIGNALS:
    void sitesChanged();
    void countChanged();
    /** @brief A removal of the system @p uid was saved; sent after rowsRemoved, sitesChanged and countChanged. */
    void systemRemoved(const QString& uid);
    void localDayChanged();

  private:
    struct Row {
        QVariantMap airspy;
        QVariantMap radioSettings;

        // UUIDs survive row deletion/reordering; a pending start must never touch
        // whichever unrelated row moved into its old index.
        QString uid;
        QString encKeyType;
        QString encKeyValue;
        int encForceKey = 0;
        int rrSid = 0;
        int rrSiteId = 0;
        QString siteName;
        double siteLat = 0;
        double siteLon = 0;
        bool hasSitePos = false;
        bool avoidSite = false;
        /* Issue #903: on unless turned off, rows saved before the field existed included. */
        bool rememberTalkgroups = true;
        QVariantMap place; // validPlace()'s form
        /* Every frequency RadioReference lists for the site, in Hz (validSiteFreqsHz()'s form): a retune to one of
           them keeps the site (tuningChangeEndsSite()). Empty for a row imported before it was kept. */
        QList<qint64> rrSiteFreqsHz;
        // QString copies cannot promise secret erasure. Key values belong only to
        // private persistence and argv assembly, never labels or diagnostics.
        QString name;
        QString sourceType;
        QString host;
        int port = 0;
        QString freqMhz;
        QString decodeFlag;
        /* False, like every other layer reads an absent key: session_args'
         * `system.value("trunking").toBool()` appends -T only for a present
         * true, and the wizard starts a new system with it off. A default of
         * true here meant a map that never mentioned trunking - a hand-edited
         * or partially restored systems.json row, or a future caller that
         * simply forgot the key - was stored as call-following ON while every
         * reader of that same map said OFF. */
        bool trunking = false;
        int gainDb = -1;
        QString ppm;
        QString hangtime;
        int bandwidthKhz = -1;
        /* -1 follows the app-wide pref, 0 is explicitly off, 1 explicitly on. An
         * explicit off must survive a global on: it is the operator saying this
         * dongle or antenna must not be fed the tee's 4.5 V. */
        int biasTee = -1;
        /* The RTL-SDR (sourceType "usb") the row opens, by USB serial, kept exactly as typed (no trim, no case
           change: the decoder matches it exactly); empty opens the first device (`rtl:0`). */
        QString rtlSerial;
        QString extraArgs;
        QString filePath;
        QString decryptionProfileUid;
        qint64 lastHeard = 0;
        QString chanCsvPath;
        QString groupCsvPath;
        QString keyCsvPath;
        bool keyCsvHex = false;
        QString p25BandplanCsvPath;
        QString srcCsvPath;
        QVariantList dmrChannels; // validDmrChannels()'s form
        /* The library's record that the row was made from; null on the window's own lists. It goes only to forms
           (get()), never to a log: it can hold a key. */
        SharedRow stored;
        OpenedRecord form; // of a row that openedRow() gave: whose edit it is
    };

    static void fillRowKey(const QVariantMap& map, Row& row);
    static void fillRowDetails(const QVariantMap& map, Row& row);
    static Row rowFromMap(const QVariantMap& map, const Row& base);
    static QVariant identityRoleValue(const Row& row, int role);
    static QVariant detailRoleValue(const Row& row, int role);
    static QVariant tuningRoleValue(const Row& row, int role);
    QVariantMap mapFromRow(const Row& row) const;
    /** Load's normalization of a stored row; true when it changed something the store should save. */
    static bool normalizeLoaded(Row& row);
    /** @p system with row @p source's retained key (addWithKeyFrom()'s rule) in @p fields; false when it cannot be. */
    bool takeRetainedKey(int source, const QVariantMap& system, QVariantMap* fields) const;
    /** addAll()'s new row from @p system: checked, a fresh UID, its replay path and place filled; false = refused. */
    bool newRow(const QVariant& system, int keySource, Row* row) const;
    /** Adopt @p added's replay copies, save the rows with it appended, insert it as one range: its first row or -1. */
    int appendRows(const QList<Row>& added, const std::vector<dsd_library::PickedFile>& files,
                   const dsd_library::Library::Check& check, const OpenedRecord& form);
    /** Add @p added of the form @p form to the library; false when it is not saved. lastSave() has the ids. */
    bool addShared(const QList<Row>& added, const std::vector<dsd_library::PickedFile>& files,
                   const dsd_library::Library::Check& check, const OpenedRecord& form);
    /** Show @p added as they are saved, each in its row or at the end. The first's row. */
    int showAdded(const QList<Row>& added);
    /** addSitesLike()'s check of row @p lead (-1: gone) against @p expectedKey and @p expectedReceiver and of the ids
     *  of @p sites: its refusal, empty when the sites can be built. */
    QVariantMap addSitesRefusal(int lead, const QString& expectedKey, const QString& expectedReceiver,
                                const QVariantList& sites) const;

    /* A row's site label (siteLabel()) and its disambiguation (siteDisambiguation()). */
    struct SiteLabel {
        QString disambiguation;
        QString label;
    };

    /** System @p uid's SiteLabel; an unknown uid's is empty. Every label of its card is worked out at once, from the
     *  rows' fields alone, and kept until the rows change (m_siteLabels). */
    SiteLabel siteLabelOf(const QString& uid) const;
    /** addSitesLike()'s rows, one per site, built from row @p lead and passed by the start check; false with
     *  @p refusal set when one cannot be. */
    bool buildSitesLike(int lead, const QVariantList& sites, QList<Row>* added, QVariantMap* refusal) const;
    /** The files that addSitesLike()'s new rows name: each site's own as they were picked, the lead's as they are. */
    std::vector<dsd_library::PickedFile> filesOfSites(int lead, const QVariantList& sites) const;
    /** Keep @p previous's names and links for the same ids in @p row's place, then run the place-name fill on it when
     *  its ids differ from @p previous's or it still lacks a name. */
    void fillPlaceNames(Row& row, const QVariantMap& previous) const;
    /** updateReceiver()'s row @p row, as it was @p was, switched to @p receiver, or false with its refusal in @p
     *  refusal. */
    bool receiverSwitched(int row, const Row& was, const QVariantMap& receiver, Row* switched,
                          QVariantMap* refusal) const;
    /** Whether a row other than @p row is @p candidate's site (rrSid, rrSiteId) on @p candidate's receiver. */
    bool duplicatesSite(int row, const Row& candidate) const;
    /** Clear the provenance of every row with a CSV field naming @p path, blanking those fields too if asked. */
    bool clearPathProvenance(const QString& path, bool clearFields, bool fromRadioReference = true);
    /** Install @p next, saved, and signal one dataChanged from @p first to @p last. */
    void commitChangedRange(QList<Row>&& next, int first, int last, const QList<int>& roles, bool sites);

    /** The row that @p edit, whose "opened" it takes out, begins with, and in @p row where it is shown now: row
     *  @p row itself when nothing was opened. False, with lastSave(), when there is none. */
    bool openedRow(int* row, QVariantMap* edit, Row* was);
    /** openedRow() of system @p uid as it was @p opened, or without that as it is now; unread systems are read again. */
    bool openedByUid(const QString& uid, const OpenedRecord& opened, int* row, Row* was);
    /** update()'s row for the edit @p system of @p was; false when the edit is none. */
    bool editedRow(const Row& was, const QVariantMap& system, Row* edited) const;
    /** Save @p edited, made of @p was, in the place of row @p row, and take it over; false leaves the rows. On the library
     *  only what the two differ in, if @p check agrees. */
    bool storeRow(int row, const Row& was, const Row& edited, const std::vector<dsd_library::PickedFile>& files,
                  const dsd_library::Library::Check& check, const SharedRow& over = nullptr);
    /** Save the rows @p changed of @p next, in which one that another program changed meanwhile is as it was then. Ok,
     *  MaybeSaved, with the lists read again, or another status when nothing was saved. */
    dsd_library::Status storeRows(QList<Row>* next, const QList<int>& changed);
    /** @brief The row that @p refresh is for, or -1: gone, or another site by now. */
    int rowForSite(const SiteRefresh& refresh) const;
    /** The uids of those rows @p changed that storeRows() gave back in @p next as they were. */
    QStringList leftOut(const QList<Row>& next, const QList<int>& changed) const;
    /** remove() on the library: @p row, or the record @p opened. */
    bool removeShared(int row, const QStringList& agreed, const OpenedRecord& opened);
    /** Take row @p row out of the list, which is saved; @p next are the rows without it. */
    void dropRow(int row, QList<Row>&& next);
    /** Tell that the rows from @p first to @p last changed in @p roles, and with @p sites the sites of a card. On the
     *  library in any role and the sites too, since what another program changed came with it. */
    void tellChanged(int first, int last, const QList<int>& roles, bool sites);
    /** Shows what another program made of a record, when the last change was refused for it. */
    void readAfterClash();
    /** SharedLists::settle(), before any change. False, with lastSave(), while it cannot be told what became of the last
     *  one. The rows can be others after it. */
    bool isSettled();
    /** lastSave() says that the systems cannot be read, and they are read again for the next time. */
    void sayUnread();
    /** Put lastSave()'s sentence into @p refusal, when the library was asked. */
    void sayLastSave(QVariantMap* refusal) const;
    /** Keep @p saved for lastSave(); true when it is saved. When nobody can tell, the lists are read again. */
    bool isSaved(const dsd_library::Saved& saved, const QString& name = QString());

    void load();
    /** The rows of the library as they were read last. */
    void showShared();
    /** The row that the library's record @p stored is, with @p object from shared_objects(). */
    static Row sharedRow(const SharedRow& stored, const QJsonObject& object);
    static Row sharedRow(const SharedRow& stored);
    /** The record @p uid as the last save left it. Without one (no memory) @p otherwise. */
    Row savedRow(const QString& uid, const Row& otherwise) const;
    /** A row from the store's @p stored, held to what load() holds every row to but for its id. */
    static Row loadedRow(const QVariantMap& stored, bool* repaired);
    bool save();
    /** Write @p rows as the window's own store. Never on the library, where it says no. */
    bool saveRows(const QList<Row>& rows);
    /** @p row as saveRows() writes it to the store: its JSON, whose comparison tells a number from a string. */
    QJsonObject storedForm(const Row& row) const;
    /** Adopt @p path before a save names it; false when the replay store could not (nothing may be saved). */
    bool adoptReplay(const QString& path);
    /** @p path, or the copy the replay migration moved it to this session (a draft opened before it finished). */
    QString migratedReplay(const QString& uid, const QString& path) const;
    /** After a saved change: release @p path when no row names it any more. */
    void releaseReplayIfUnused(const QString& path);
    /** The files that @p rows play, each once: of those with a file as their source. */
    static QStringList playedPaths(const QList<Row>& rows);
    /** Give filePathsAnswer() what the rows play now. saveRows() does so for what it saves. */
    void sharePlayedPaths();
    /** Put what @p rows play in filePathsAnswer() too, before a store names it. */
    void sharePlayedPathsToo(const QList<Row>& rows) const;
    /** After a save that nobody can tell the end of: what filePathsAnswer() has now stays in it until the systems were read
     *  whole. */
    void keepMaybePlayed();

    SharedLists* m_lists; // null on the window's own lists
    QVariantMap m_lastSave;
    QStringList m_maybePlayed;
    QList<Row> m_rows;
    QPointer<ReplayStore> m_replays;
    PlaceNameFill m_placeNames;
    SavedRowCheck m_savedRowCheck;
    ReceiverOptionCheck m_receiverOptionCheck;
    bool m_storeLoaded = true;
    /* Of the library's systems, as they were shown last. */
    dsd_library::StoredRows::State m_shownState = dsd_library::StoredRows::State::Whole;
    std::shared_ptr<SharedFilePaths> m_sharedFilePaths;
    /* The site labels worked out since the rows last changed, by uid; any change of the rows (a dataChanged, an
       insertion, a removal, a reset) empties it. */
    mutable QHash<QString, SiteLabel> m_siteLabels;
    mutable int m_siteLabelBuilds = 0;
    /* The one real clock, in ms since the Unix epoch, that touch() stamps lastHeard from and realtimeNowMs() ages it
       against. */
    qint64 (*m_realtime_now_ms)();
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SAVED_SYSTEMS_MODEL_H_ */
