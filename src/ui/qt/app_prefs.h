// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Persistent app preferences exposed to QML.
 *
 * Everything the settings screen edits, plus the onboarding-completed flag. Values
 * persist through QSettings so they survive process death on every platform. The
 * advanced tuner values here are the app-wide defaults; a saved system may carry
 * its own overrides (see saved_systems_model.h).
 *
 * When the window works on the library that the programs share, the settings that are the library's (KeySpec::shared,
 * and what was last started) are read from there and saved there, each with one save (shared_settings.h); the file has
 * the rest. A save can be refused then: the setting stays what it is, and settingRefused() says so.
 */

#ifndef DSD_NEO_SRC_UI_QT_APP_PREFS_H_
#define DSD_NEO_SRC_UI_QT_APP_PREFS_H_

#include <QList>
#include <QMap>
#include <QObject>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>
#include <functional>

#include "shared_lists.h"
#include "shared_settings.h"

namespace dsd_qt {

class AppPrefs : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool autoStartOnAttach READ autoStartOnAttach WRITE setAutoStartOnAttach NOTIFY autoStartOnAttachChanged)
    Q_PROPERTY(QString lastStartedKind READ lastStartedKind WRITE setLastStartedKind NOTIFY lastStartedKindChanged)
    Q_PROPERTY(QString lastStartedUid READ lastStartedUid WRITE setLastStartedUid NOTIFY lastStartedUidChanged)
    /* The session the host last accepted a start for ("scan", "explore" or "saved") and its UID (issue #671). Written
     * when the start is accepted, unlike lastStarted*, which wait for the post-initialization edge and drive Home and
     * auto-start: a recreated Activity takes the identity of the session it finds running from these. Device-local. */
    Q_PROPERTY(QString acceptedStartKind READ acceptedStartKind WRITE setAcceptedStartKind NOTIFY acceptedStartChanged)
    Q_PROPERTY(QString acceptedStartUid READ acceptedStartUid WRITE setAcceptedStartUid NOTIFY acceptedStartChanged)
    /* Issue #697: the other scan lists a scan session scans with its list (the UID above), in list order: the rest of
     * the session's identity, written with acceptedStart* and lastStarted* (acceptedStartCompanions,
     * lastStartedCompanions), empty for every other start. Device-local: a backup carries no list identity a restore
     * could leave dangling, and a restore clears them (forgetScanCompanions()). */
    Q_PROPERTY(QStringList acceptedStartCompanions READ acceptedStartCompanions WRITE setAcceptedStartCompanions NOTIFY
                   acceptedStartChanged)
    Q_PROPERTY(QStringList lastStartedCompanions READ lastStartedCompanions WRITE setLastStartedCompanions NOTIFY
                   lastStartedCompanionsChanged)
    /* Issue #644: the targets the accepted scan session runs (the list of maps KnownFrequencyIndex::sessionTargets()
     * gives), written when its start is accepted, empty for every other start: a recreated Activity takes them up from
     * here, since a list deleted while its session runs takes its generated target files with it. Device-local. */
    Q_PROPERTY(QVariantList acceptedStartTargets READ acceptedStartTargets WRITE setAcceptedStartTargets NOTIFY
                   acceptedStartChanged)
    /* Issue #924: the receiver the accepted session runs on ({kind, rtlSerial, host, port, airspy}, as the start's argv
     * names it), written with acceptedStart*, so a recreated Activity keeps the running session's receiver rather than
     * the next start's choice; {} for none. Device-local. */
    Q_PROPERTY(QVariantMap acceptedStartReceiver READ acceptedStartReceiver WRITE setAcceptedStartReceiver NOTIFY
                   acceptedStartChanged)
    /* Issue #924: the app receiver every radio start runs on while one is chosen: {kind, rtlSerial, host, port,
     * airspy, damaged}. kind "" is As saved (each system's, list's and Explore's own receiver), else "usb", "airspy"
     * or "rtltcp"; every kind's fields are given, the chosen one's in use. damaged: what is stored fails its rules (an
     * unknown kind, the chosen kind's fields), and radio starts refuse rather than run on any receiver. Written only
     * whole, by setAppReceiver(). Portable. */
    Q_PROPERTY(QVariantMap appReceiver READ appReceiver NOTIFY appReceiverChanged)
    /* Issue #801: the shortcuts pinned to Listen, in order, each {kind, uid}: "system" or "site" (a saved row's UID),
     * "scan" (a scan list's UID), "search" or "explore" (uid empty). Read sanitized (unknown kinds, malformed UIDs and
     * repeats dropped, at most kPinnedCap); ListenPins resolves and edits them. Portable. */
    Q_PROPERTY(QVariantList pinned READ pinned WRITE setPinned NOTIFY pinnedChanged)
    Q_PROPERTY(double lastLat READ lastLat NOTIFY locationChanged)
    Q_PROPERTY(double lastLon READ lastLon NOTIFY locationChanged)
    Q_PROPERTY(qint64 lastFixAt READ lastFixAt NOTIFY locationChanged)
    Q_PROPERTY(double lastAccuracyM READ lastAccuracyM NOTIFY locationChanged)

    Q_PROPERTY(int appearance READ appearance WRITE setAppearance NOTIFY appearanceChanged)
    Q_PROPERTY(bool metricUnits READ metricUnits WRITE setMetricUnits NOTIFY metricUnitsChanged)
    Q_PROPERTY(bool onboardingDone READ onboardingDone WRITE setOnboardingDone NOTIFY onboardingDoneChanged)
    /* Whether the welcome pages are behind the user: onboardingDone, or this run has no need of them. */
    Q_PROPERTY(bool welcomeDone READ welcomeDone NOTIFY onboardingDoneChanged)
    Q_PROPERTY(bool notificationExplained READ notificationExplained WRITE setNotificationExplained NOTIFY
                   notificationExplainedChanged)
    Q_PROPERTY(bool backgroundListening READ backgroundListening WRITE setBackgroundListening NOTIFY
                   backgroundListeningChanged)
    /* How the screen behaves while the app is open (#574). One signal for both:
     * the host takes them as a single policy, so a change to either re-applies the
     * pair. The delay matters only to the two between-calls modes. */
    Q_PROPERTY(int screenMode READ screenMode WRITE setScreenMode NOTIFY screenPolicyChanged)
    Q_PROPERTY(int screenDelaySec READ screenDelaySec WRITE setScreenDelaySec NOTIFY screenPolicyChanged)
    Q_PROPERTY(QVariantList screenDelayChoices READ screenDelayChoices CONSTANT)
    Q_PROPERTY(bool skipEncrypted READ skipEncrypted WRITE setSkipEncrypted NOTIFY skipEncryptedChanged)
    Q_PROPERTY(bool persistTgLockouts READ persistTgLockouts WRITE setPersistTgLockouts NOTIFY persistTgLockoutsChanged)
    Q_PROPERTY(double hangtimeSec READ hangtimeSec WRITE setHangtimeSec NOTIFY hangtimeSecChanged)
    Q_PROPERTY(bool autoPpm READ autoPpm WRITE setAutoPpm NOTIFY autoPpmChanged)
    Q_PROPERTY(bool relaxedCrc READ relaxedCrc WRITE setRelaxedCrc NOTIFY relaxedCrcChanged)
    Q_PROPERTY(int gainDb READ gainDb WRITE setGainDb NOTIFY gainDbChanged)
    Q_PROPERTY(int ppm READ ppm WRITE setPpm NOTIFY ppmChanged)
    Q_PROPERTY(int bandwidthKhz READ bandwidthKhz WRITE setBandwidthKhz NOTIFY bandwidthKhzChanged)
    Q_PROPERTY(bool biasTee READ biasTee WRITE setBiasTee NOTIFY biasTeeChanged)
    /* Issue #899: the squelch a radio session's analog channels run while nothing sets one ("off", "auto+N" or "noise+N",
     * N 3..30; --squelch-analog-default); "noise+10" unless chosen. Portable. */
    Q_PROPERTY(QString squelch READ squelch WRITE setSquelch NOTIFY squelchChanged)
    Q_PROPERTY(QString extraArgs READ extraArgs WRITE setExtraArgs NOTIFY extraArgsChanged)
    /* RadioReference account. The password is deliberately absent, so it can never
     * reach a settings file, a backup or a log: it is held in memory, and one the
     * user asked to remember is RrSavedPassword's (#1160), encrypted elsewhere. */
    Q_PROPERTY(QString rrUsername READ rrUsername WRITE setRrUsername NOTIFY rrUsernameChanged)
    Q_PROPERTY(QString rrAppKey READ rrAppKey WRITE setRrAppKey NOTIFY rrAppKeyChanged)
    /* Where exploring was left off. One signal for all four: they are written
     * together as a single "how to start exploring" answer, and nothing binds to
     * one of them without the rest. */
    Q_PROPERTY(QString exploreSourceType READ exploreSourceType WRITE setExploreSourceType NOTIFY exploreChanged)
    Q_PROPERTY(QString exploreHost READ exploreHost WRITE setExploreHost NOTIFY exploreChanged)
    Q_PROPERTY(int explorePort READ explorePort WRITE setExplorePort NOTIFY exploreChanged)
    Q_PROPERTY(QString exploreFreqMhz READ exploreFreqMhz WRITE setExploreFreqMhz NOTIFY exploreChanged)
    /* The radio the last signal search started on, written together when Start
     * search is pressed. Separate from the explore keys: a search must not move
     * where Explore resumes, and Explore's start frequency has no meaning here. */
    Q_PROPERTY(QString searchSourceType READ searchSourceType WRITE setSearchSourceType NOTIFY searchChanged)
    Q_PROPERTY(QString searchHost READ searchHost WRITE setSearchHost NOTIFY searchChanged)
    Q_PROPERTY(int searchPort READ searchPort WRITE setSearchPort NOTIFY searchChanged)
    /* Whether the Monitor's "Signal & site" readings were left open (#718). How this
     * phone's screen was arranged, so it stays on the device and out of backups. */
    Q_PROPERTY(bool monitorDetailsExpanded READ monitorDetailsExpanded WRITE setMonitorDetailsExpanded NOTIFY
                   monitorDetailsExpandedChanged)
    /* Issue #646: the Listen tab last chosen ("systems", "scanLists" or "explore"), so Listen opens on it. How this
     * phone's screen was arranged, like the one above: device-local. */
    Q_PROPERTY(QString listenSection READ listenSection WRITE setListenSection NOTIFY listenSectionChanged)
    /* The order the saved-systems list is shown in ("name", "place", "nearest", "recent" or "added"). How this
     * phone's screen was arranged, like the one above: device-local. */
    Q_PROPERTY(QString systemsSort READ systemsSort WRITE setSystemsSort NOTIFY systemsSortChanged)
    /* Issue #830: open the file browser DSD-neo has (Android) before Android's picker when Restore, a CSV import or a
     * replay file asks for a file. Whether this device's picker works is the device's, so device-local. */
    Q_PROPERTY(bool chooseFilesInApp READ chooseFilesInApp WRITE setChooseFilesInApp NOTIFY chooseFilesInAppChanged)
    /* Call recording (issue #708). Every session the app starts records per call while recordCalls is on; Settings
     * also applies both switches to a running session. The limit is the recording store's, in decimal MB. */
    Q_PROPERTY(bool recordCalls READ recordCalls WRITE setRecordCalls NOTIFY recordCallsChanged)
    Q_PROPERTY(bool recordUnknownOnly READ recordUnknownOnly WRITE setRecordUnknownOnly NOTIFY recordUnknownOnlyChanged)
    Q_PROPERTY(QString settingsProblem READ settingsProblem NOTIFY settingsProblemChanged)
    Q_PROPERTY(int recordingLimitMb READ recordingLimitMb WRITE setRecordingLimitMb NOTIFY recordingLimitMbChanged)
    Q_PROPERTY(QVariantList recordingLimitChoices READ recordingLimitChoices CONSTANT)
    /* Issue #1052: how much Signal search detection history is kept: the newest searchHistoryRows detections, none older
     * than searchHistoryDays days (0: any age). */
    Q_PROPERTY(int searchHistoryRows READ searchHistoryRows WRITE setSearchHistoryRows NOTIFY searchHistoryRowsChanged)
    Q_PROPERTY(QVariantList searchHistoryRowChoices READ searchHistoryRowChoices CONSTANT)
    Q_PROPERTY(int searchHistoryDays READ searchHistoryDays WRITE setSearchHistoryDays NOTIFY searchHistoryDaysChanged)
    Q_PROPERTY(QVariantList searchHistoryDayChoices READ searchHistoryDayChoices CONSTANT)
    /* Issue #940: the most one I/Q capture (Record I/Q) may write, in MiB; device-local. */
    Q_PROPERTY(int iqCaptureMaxMb READ iqCaptureMaxMb WRITE setIqCaptureMaxMb NOTIFY iqCaptureMaxMbChanged)
    Q_PROPERTY(QVariantList iqCaptureLimitChoices READ iqCaptureLimitChoices CONSTANT)
    /* Issue #756: the longest pause one analog call recording keeps going through, in ms; sent with -P and live by
     * Settings like the switches above. */
    Q_PROPERTY(int analogMaxGapMs READ analogMaxGapMs WRITE setAnalogMaxGapMs NOTIFY analogMaxGapMsChanged)
    Q_PROPERTY(QVariantList analogMaxGapChoices READ analogMaxGapChoices CONSTANT)
    /* Issue #668: how much of what was heard just before an NFM call each recording starts with, in ms; sent with -P
     * and live by Settings like the pause hold. */
    Q_PROPERTY(int analogPrerollMs READ analogPrerollMs WRITE setAnalogPrerollMs NOTIFY analogPrerollMsChanged)
    Q_PROPERTY(QVariantList analogPrerollChoices READ analogPrerollChoices CONSTANT)
    /* Issue #786: GPS site roaming. The switch is device-local, off by default. The two distances are in km and
     * portable; one never picked reads as the default of the unit shown (100 km / 2 km, or 60 mi / 1 mi), so
     * roamingDistancesChanged follows metricUnits too. The choices are the unit shown's, in km. */
    Q_PROPERTY(bool roamingEnabled READ roamingEnabled WRITE setRoamingEnabled NOTIFY roamingEnabledChanged)
    Q_PROPERTY(double roamingMaxDistanceKm READ roamingMaxDistanceKm WRITE setRoamingMaxDistanceKm NOTIFY
                   roamingDistancesChanged)
    Q_PROPERTY(double roamingMarginKm READ roamingMarginKm WRITE setRoamingMarginKm NOTIFY roamingDistancesChanged)
    Q_PROPERTY(QVariantList roamingMaxDistanceChoices READ roamingMaxDistanceChoices NOTIFY roamingDistancesChanged)
    Q_PROPERTY(QVariantList roamingMarginChoices READ roamingMarginChoices NOTIFY roamingDistancesChanged)
    /* Issue #800 (spec 4.8): the map. All device-local: a tile URL can carry a key, the view is a place the user
     * looked at, and the switch and the filter follow this device. Following a radio or the device is never saved.
     * One signal for the tile source's three: the map settings sheet saves them together. */
    Q_PROPERTY(bool mapTilesEnabled READ mapTilesEnabled WRITE setMapTilesEnabled NOTIFY mapTilesChanged)
    Q_PROPERTY(QString mapTileUrl READ mapTileUrl WRITE setMapTileUrl NOTIFY mapTilesChanged)
    Q_PROPERTY(QString mapTileAttribution READ mapTileAttribution WRITE setMapTileAttribution NOTIFY mapTilesChanged)
    Q_PROPERTY(int mapAgeFilter READ mapAgeFilter WRITE setMapAgeFilter NOTIFY mapAgeFilterChanged)
    /* {latitude, longitude, zoom} of the map's view, or {} when none is saved. The map writes it only while its view
     * owes nothing to the device's own position (MapViewKeeper.qml); AppPrefs only keeps what it is given. */
    Q_PROPERTY(QVariantMap mapViewport READ mapViewport WRITE setMapViewport NOTIFY mapViewportChanged)
    /* Issue #901: denser rows on the Monitor, Listen, scan lists and call lists, so more fit on the screen. How this
     * device's screen is arranged, like monitorDetailsExpanded: device-local, off by default. */
    Q_PROPERTY(bool compactView READ compactView WRITE setCompactView NOTIFY compactViewChanged)

  public:
    /** @brief Appearance follows the OS by default; see the settings screen. */
    enum Appearance { FollowSystem = 0, Light = 1, Dark = 2 };
    Q_ENUM(Appearance)

    /**
     * @brief The screen modes the settings screen offers (#574).
     *
     * The codes are a contract with the Android policy's `ScreenPolicy.Mode`
     * (android/package/src/io/github/arancormonk/dsdneo/ScreenPolicy.kt), which
     * receives them unchanged through DecoderHost::setScreenPolicy(). They are
     * also persisted. Never renumber them.
     */
    enum ScreenMode { ScreenSystem = 0, ScreenAlwaysOn = 1, ScreenDimBetweenCalls = 2, ScreenOffBetweenCalls = 3 };
    Q_ENUM(ScreenMode)

    /** @brief How many shortcuts Listen holds pinned (issue #801). */
    static constexpr int kPinnedCap = 6;

    /** @brief One persisted key and whether it travels with a backup; device-local state does not. */
    struct KeySpec {
        const char* name = nullptr;
        bool portable = false;
        /** Portable, and with a library (<dsd-neo/app_control/library.h>) it is one of its settings: the programs of this
            user share it. The window's own file has the rest. */
        bool shared = false;
    };

    /** @brief Every key AppPrefs persists. */
    static QList<KeySpec> keyTable();
    /** @brief The names of the keys with portable set. */
    static QStringList portableKeys();
    /** @brief The names of the keys with shared set. */
    static QStringList sharedKeys();
    /** @brief Portable keys present in the persisted settings, read through a fresh QSettings on the same file. */
    static QVariantMap readPortable();
    /** @brief What of these settings a library has: as in readPortable() the keys with shared set, and the other lists of
     *         the scan last started ("listen/lastStartedCompanions", a string list), which no backup has. False when the
     *         settings file could not be read. */
    static bool readShared(QVariantMap* values);
    /** @brief Set every portable key present in @p values, remove every portable key absent from it; ignore other
     *         keys; sync() and return status() == QSettings::NoError. Device-local keys are never touched. */
    static bool replacePortable(const QVariantMap& values);
    /** @brief replacePortable() for the keys that are the window's own with a library (not shared), while the window is
     *         open: what reads them is told. */
    bool adoptOwn(const QVariantMap& values);
    /** @brief Remove both scan-list companion keys (issue #697), as a restore or a repaired list UID must: the UIDs they
     *         name may now be other lists or none. sync() and return status() == QSettings::NoError. False as well when
     *         the one that goes into the library has to stay (own_lists_refusal()). */
    static bool forgetScanCompanions();
    /** @brief The remembered companions are none in this run, whatever is stored, until a start notes others. */
    void forgetCompanionsNow();
    /** @brief The settings file's organization and application names (IniFormat, UserScope), which settings recovery
     *         checks before the first AppPrefs opens it (issue #828). */
    static QString settingsOrganization();
    static QString settingsApplication();

    explicit AppPrefs(QObject* parent = nullptr);
    ~AppPrefs() override;

    bool autoStartOnAttach() const;
    void setAutoStartOnAttach(bool value);
    QString lastStartedKind() const;
    void setLastStartedKind(const QString& value);
    QString lastStartedUid() const;
    void setLastStartedUid(const QString& value);
    QString acceptedStartKind() const;
    void setAcceptedStartKind(const QString& value);
    QString acceptedStartUid() const;
    void setAcceptedStartUid(const QString& value);
    QStringList acceptedStartCompanions() const;
    void setAcceptedStartCompanions(const QStringList& value);
    QStringList lastStartedCompanions() const;
    void setLastStartedCompanions(const QStringList& value);
    QVariantList acceptedStartTargets() const;
    void setAcceptedStartTargets(const QVariantList& value);
    /** @brief The accepted session's receiver as stored (a JSON object), else {}. */
    QVariantMap acceptedStartReceiver() const;
    /** @brief Store @p value as compact JSON, or remove the key for {}. */
    void setAcceptedStartReceiver(const QVariantMap& value);
    /** @brief The app receiver as stored (see the appReceiver property). */
    QVariantMap appReceiver() const;
    /** @brief Whether an app receiver is set, a damaged one included (AppReceiver::isSet()): radio starts run on it. */
    bool appReceiverSet() const;
    /**
     * @brief Store the whole choice @p choice ({kind, rtlSerial, host, port, airspy}) in one write: the kind and that
     * kind's own fields (the host trimmed, the Airspy settings canonical, app_receiver_airspy_canonical()); the other
     * kinds' fields stay as stored. @p teeDraft, when given (a bool), is the shared RTL bias tee (biasTee), written in
     * the same sync. A choice appReceiverError() refuses writes nothing, and a write the settings file cannot take
     * (QSettings::status() after sync()) puts both back as they were.
     * @return whether it was stored.
     */
    Q_INVOKABLE bool setAppReceiver(const QVariantMap& choice, const QVariant& teeDraft = QVariant());
    /** @brief Why @p choice cannot be stored (app_receiver_error()), or empty: the text for the field to fix. */
    Q_INVOKABLE static QString appReceiverError(const QVariantMap& choice);
    /** @brief The pinned shortcuts as stored, sanitized: text that is no JSON array (a hand-edited unquoted value
     *         included) reads as none. */
    QVariantList pinned() const;
    /** @brief Store @p value sanitized as compact JSON, or remove the key when that leaves none. */
    bool setPinned(const QVariantList& value);
    /** @brief On the library: @p change of the pins as they are stored, each a map, with those that are not shown. They are
     *  read first, so @p change finds what is there now. @return False, with lastSave(), when it is not saved. */
    bool changePins(const std::function<void(QVariantList* stored)>& change);
    /** @brief What pinned() has for the one pin @p stored, or empty when it leaves it out. */
    static QVariantMap pinAsRead(const QVariant& stored);
    /** @brief On the library: how many pins are stored, with those that are not shown. */
    int storedPins() const;

    /**
     * @brief Note what was started last: @p kind, @p uid and the scan's other lists, which Listen and auto-start take
     * up.
     *
     * On the library with one save, so that nobody sees the lists of another scan with it.
     */
    Q_INVOKABLE void rememberStarted(const QString& kind, const QString& uid, const QStringList& companions);
    /** @brief Note how Explore was started: its frequency, and its radio when @p radio has one ({sourceType, host,
     *  port}). On the library with one save, as the three of saveSearch(). */
    Q_INVOKABLE bool saveExplore(const QVariantMap& radio, const QString& freqMhz);
    /** @brief Notes that an Explore session that started at @p from got to @p to. On the library only while @p from is what
     *  is stored: another frequency there is a choice made since, which nothing writes over by itself.
     *  @return Whether it is noted. */
    Q_INVOKABLE bool moveExplore(const QString& from, const QString& to);
    Q_INVOKABLE bool saveSearch(const QString& sourceType, const QString& host, int port);

    /** Whether the settings that the programs share are the library's: the window writes there what the user changes,
     *  and nothing to tidy up. */
    Q_INVOKABLE bool
    sharesLists() const {
        return m_shared.used();
    }

    /** @brief Why the settings that the programs share are not known: they could not be read since the window started. They
     *  read as their defaults then, which nobody chose, so nothing may be decided by them and no session starts. Empty
     *  once they were read, and on the window's own lists. */
    QString settingsProblem() const;

    /** @brief Reads them if they are not known: before a start. */
    Q_INVOKABLE void
    readSettings() {
        m_shared.readIfUnknown();
    }

    /** @brief What became of the last save of a shared setting: shared_answer(), with the sentence of settingRefused().
     *  Empty on the window's own lists. */
    Q_INVOKABLE QVariantMap
    lastSave() const {
        return m_lastSave;
    }

    double lastLat() const;
    void setLastLat(double value);
    double lastLon() const;
    void setLastLon(double value);
    /** Publish coordinates and timestamp together. Separate property writes can
     * notify a reader before the timestamp makes the new coordinates valid. A
     * stamp ahead of this device's wall clock (a GPS time ahead of a phone
     * clock set behind) is stored as now, so the fix is not expired, and the
     * one it replaced lost, the moment it is written. */
    Q_INVOKABLE void setLocationFix(double lat, double lon, qint64 fixAtMs, double accuracyM = 0);
    double lastAccuracyM() const;
    qint64 lastFixAt() const;
    void setLastFixAt(qint64 value);

    int appearance() const;
    void setAppearance(int mode);

    /** @brief Display metric units when enabled; imperial is the default. */
    bool metricUnits() const;
    void setMetricUnits(bool on);

    bool onboardingDone() const;
    void setOnboardingDone(bool done);
    bool welcomeDone() const;
    /** @brief No welcome pages in this run, for somebody who has something to start (has_something_to_start()). Nothing
     *  is stored: the next run asks anew. */
    void passWelcome();

    bool notificationExplained() const;
    void setNotificationExplained(bool value);
    bool backgroundListening() const;
    void setBackgroundListening(bool on);

    /**
     * @brief The stored ScreenMode, or System default if the stored value is not one.
     *
     * An install that never chose a mode reads the switch this replaced: keep-awake
     * on reads as Always on. Reading never writes.
     */
    int screenMode() const;
    void setScreenMode(int mode);

    /** @brief Seconds without audio before a between-calls mode acts; one of screenDelayChoices(), else 30. */
    int screenDelaySec() const;
    void setScreenDelaySec(int seconds);

    /** @brief The delays offered, in seconds; the same list as ScreenPolicy's DELAY_CHOICES_SECONDS. */
    QVariantList screenDelayChoices() const;

    bool persistTgLockouts() const;
    void setPersistTgLockouts(bool on);

    bool skipEncrypted() const;
    void setSkipEncrypted(bool on);

    double hangtimeSec() const;
    void setHangtimeSec(double seconds);

    bool autoPpm() const;
    void setAutoPpm(bool on);

    /** @brief Relaxed CRC (-F) for every session the app starts; off by default. Settings also applies it live. */
    bool relaxedCrc() const;
    void setRelaxedCrc(bool on);

    /** @brief Tuner gain: 0 automatic, 1..49 dB manual; stored values past that read and are written as the nearest. */
    int gainDb() const;
    void setGainDb(int db);

    int ppm() const;
    void setPpm(int value);

    int bandwidthKhz() const;
    void setBandwidthKhz(int khz);

    bool biasTee() const;
    void setBiasTee(bool on);

    /**
     * @brief The squelch the app has the decoder run on analog channels that have none of their own (issue #899,
     *        --squelch-analog-default): "off", "auto+N" or "noise+N" with N a whole 3..30 dB, as
     *        app_squelch_default_valid() takes it; else, absent or anything
     *        stored that is not one of those, the default "noise+10". A write of anything else is refused and writes
     *        nothing; a valid write over a damaged stored value replaces it.
     */
    QString squelch() const;
    void setSquelch(const QString& setting);

    QString extraArgs() const;
    void setExtraArgs(const QString& args);

    /** @brief RadioReference.com username; empty until the user signs in. */
    QString rrUsername() const;
    void setRrUsername(const QString& username);

    /** @brief User-supplied RadioReference application key; empty means use the
     *         key baked in at build time, if this build carries one. */
    QString rrAppKey() const;
    void setRrAppKey(const QString& key);

    /** @brief "usb", "airspy" or "rtltcp"; empty until the user has chosen, which is what
     *         makes the first Explore tap open the setup sheet instead of starting blind. */
    QString exploreSourceType() const;
    void setExploreSourceType(const QString& type);

    QString exploreHost() const;
    void setExploreHost(const QString& host);

    int explorePort() const;
    void setExplorePort(int port);

    /** @brief Start frequency in MHz, as text; empty until an explore session has run. */
    QString exploreFreqMhz() const;
    void setExploreFreqMhz(const QString& mhz);

    /** @brief "usb", "airspy" or "rtltcp" as the last search started; empty until one has. */
    QString searchSourceType() const;
    void setSearchSourceType(const QString& type);

    QString searchHost() const;
    void setSearchHost(const QString& host);

    int searchPort() const;
    void setSearchPort(int port);

    /** @brief The Monitor's "Signal & site" disclosure is open; closed by default. Device-local. */
    bool monitorDetailsExpanded() const;
    void setMonitorDetailsExpanded(bool on);

    /** @brief Compact view (issue #901): denser rows so more fit on the screen; off by default. Device-local. */
    bool compactView() const;
    void setCompactView(bool on);

    /** @brief The Listen tab to open on: "systems", "scanLists" or "explore"; anything else stored reads as "systems".
     *         Device-local. */
    QString listenSection() const;
    /** @brief The Listen tab of this run until the user chooses one, if none was ever chosen. Nothing is stored. */
    void openListenOn(const QString& section);
    /** @brief Store @p section if it is one of the three ids; any other text is refused and writes nothing. */
    void setListenSection(const QString& section);

    /** @brief The saved-systems order: "name", "place", "nearest", "recent" or "added"; anything else stored reads as
     *         "added". Device-local. */
    QString systemsSort() const;
    /** @brief Store @p sort if it is one of the five ids; any other text is refused and writes nothing. */
    void setSystemsSort(const QString& sort);

    /** @brief Pickers that DSD-neo's file browser serves open it first; off by default. Device-local. */
    bool chooseFilesInApp() const;
    void setChooseFilesInApp(bool on);

    /** @brief Record each call of every session the app starts (-P); off by default. */
    bool recordCalls() const;
    void setRecordCalls(bool on);

    /** @brief Record only calls no talkgroup row knows (--record-unknown-only); off by default. */
    bool recordUnknownOnly() const;
    void setRecordUnknownOnly(bool on);

    /** @brief The call recordings' storage limit in decimal MB, 0 for none; one of recordingLimitChoices(), else
     *         1000 (1 GB). */
    int recordingLimitMb() const;
    void setRecordingLimitMb(int mb);

    /** @brief The limits offered, in MB: 250, 500, 1000, 2000, 5000 and 0 (no limit). */
    QVariantList recordingLimitChoices() const;

    /** @brief How many Signal search detections are kept (issue #1052): one of searchHistoryRowChoices(), else 1000. */
    int searchHistoryRows() const;
    void setSearchHistoryRows(int rows);

    /** @brief The row limits offered: 1000, 5000 and 20000. */
    QVariantList searchHistoryRowChoices() const;

    /** @brief How many days a Signal search detection is kept (issue #1052), 0 for any age: one of
     *         searchHistoryDayChoices(), else 0. */
    int searchHistoryDays() const;
    void setSearchHistoryDays(int days);

    /** @brief The age limits offered, in days: 0 (no limit), 7, 30 and 90. */
    QVariantList searchHistoryDayChoices() const;

    /** @brief The most one I/Q capture may write, in MiB (issue #940): one of iqCaptureLimitChoices(), else 1024. */
    int iqCaptureMaxMb() const;
    void setIqCaptureMaxMb(int mb);
    /** @brief The capture limits offered, in MiB: 256, 512, 1024 and 2048. */
    QVariantList iqCaptureLimitChoices() const;

    /** @brief The longest pause in ms one analog call recording keeps going through (--analog-record-max-gap-ms):
     *         any value the decoder takes, 0..10000, 200 or less meaning off; else 200 (off, the decoder's default).
     *         A value in range that Settings does not offer is kept as it is. */
    int analogMaxGapMs() const;
    void setAnalogMaxGapMs(int ms);

    /** @brief The pause holds offered, in ms: 200 (off), 500, 1000, 2000, 3000, 5000 and 10000. */
    QVariantList analogMaxGapChoices() const;

    /** @brief How much in ms of what was heard just before an NFM call each recording starts with
     *         (--analog-record-preroll-ms): any value the decoder takes, 0..1000, 0 meaning off; else the decoder's
     *         default. A value in range that Settings does not offer is kept as it is. */
    int analogPrerollMs() const;
    void setAnalogPrerollMs(int ms);

    /** @brief The pre-rolls offered, in ms: 0 (off), 100, 200, 300, 500 and 1000. */
    static QVariantList analogPrerollChoices();

    /** @brief GPS site roaming (#786) is switched on; off by default. Device-local. */
    bool roamingEnabled() const;
    void setRoamingEnabled(bool on);

    /**
     * @brief The farthest a site may be for roaming to switch to it, in km: a choice of either unit (25, 50, 100, 200
     * km; 15, 30, 60, 125 mi), else the default of the unit shown (100 km; 60 mi). Portable.
     */
    double roamingMaxDistanceKm() const;
    /** @brief Store @p km if it is one of the choices of either unit; any other value is refused and writes nothing. */
    void setRoamingMaxDistanceKm(double km);

    /**
     * @brief How much closer another site must be before roaming switches to it, in km: a choice of either unit (1,
     * 2, 5 km; 0.5, 1, 3 mi), else the default of the unit shown (2 km; 1 mi). Portable.
     */
    double roamingMarginKm() const;
    /** @brief Store @p km if it is one of the choices of either unit; any other value is refused and writes nothing. */
    void setRoamingMarginKm(double km);

    /** @brief The maximum distances the unit shown offers, in km. */
    QVariantList roamingMaxDistanceChoices() const;
    /** @brief The margins the unit shown offers, in km. */
    QVariantList roamingMarginChoices() const;

    /** @brief The map loads online tiles (issue #800); off by default, so nothing is sent until the user turns it on.
     *         Device-local. */
    bool mapTilesEnabled() const;
    void setMapTilesEnabled(bool on);

    /** @brief The tile URL template; the OpenStreetMap one when none (or empty text) is stored. Kept as given: the
     *         tile source checks it before any request. Device-local, since a template can carry a key. */
    QString mapTileUrl() const;
    /** @brief Store @p url; empty text removes the key, so the default reads again. */
    void setMapTileUrl(const QString& url);

    /** @brief The attribution the map shows for its tiles; "© OpenStreetMap contributors" when none (or empty text) is
     *         stored. Device-local with the template it belongs to. */
    QString mapTileAttribution() const;
    /** @brief Store @p text; empty text removes the key, so the default reads again. */
    void setMapTileAttribution(const QString& text);

    /** @brief The map's age filter in seconds: 0 (all), 900 or 3600; anything else stored reads as 0. Device-local. */
    int mapAgeFilter() const;
    /** @brief Store @p seconds if it is one of the three; any other value is refused and writes nothing. */
    void setMapAgeFilter(int seconds);

    /**
     * @brief The saved map view as {latitude, longitude, zoom} (degrees, zoom level), or {} when none is saved or
     * what is stored is not one. Device-local.
     *
     * A write is kept in memory and reaches the settings file a second after the last one, when the app leaves the
     * foreground, or when this object goes: a pan writes on every frame, and each QSettings write rewrites the file.
     * Reads see the newest write at once.
     */
    QVariantMap mapViewport() const;
    /** @brief Store @p view: latitude within the map's ±85.0511°, longitude within ±180°, zoom within 0..19, all
     *         finite (kept to 1e-7° and 0.001 zoom). {} removes the saved view; anything else is refused and writes
     *         nothing. */
    void setMapViewport(const QVariantMap& view);
    /** @brief Write a map view still held in memory to the settings file now (see mapViewport()). */
    void flushMapViewport();

  public Q_SLOTS:
    /** @brief The app left the foreground (anything but Active): write a held map view to the file now, since Android
     *         may end a background app without another turn of the event loop. Connected to QGuiApplication when
     *         there is one. */
    void onApplicationStateChanged(Qt::ApplicationState state);

  Q_SIGNALS:
    void settingsProblemChanged();
    /** @brief The shared setting @p name was not saved, or nobody can tell whether it was. It reads as it is stored.
     *  @param text The sentence for the user, which names it. */
    void settingRefused(const QString& name, const QString& text);
    /** @brief The shared setting @p name is saved in the library. Never sent on the window's own lists. */
    void settingSaved(const QString& name);
    void autoStartOnAttachChanged();
    void lastStartedKindChanged();
    void lastStartedUidChanged();
    void acceptedStartChanged();
    void lastStartedCompanionsChanged();
    void pinnedChanged();
    void locationChanged();

    void appearanceChanged();
    void metricUnitsChanged();
    void onboardingDoneChanged();
    void notificationExplainedChanged();
    void backgroundListeningChanged();
    void screenPolicyChanged();
    void skipEncryptedChanged();
    void persistTgLockoutsChanged();
    void hangtimeSecChanged();
    void autoPpmChanged();
    void relaxedCrcChanged();
    void gainDbChanged();
    void ppmChanged();
    void bandwidthKhzChanged();
    void biasTeeChanged();
    void squelchChanged();
    void extraArgsChanged();
    void rrUsernameChanged();
    void rrAppKeyChanged();
    void exploreChanged();
    void searchChanged();
    void monitorDetailsExpandedChanged();
    void listenSectionChanged();
    void systemsSortChanged();
    void chooseFilesInAppChanged();
    void recordCallsChanged();
    void recordUnknownOnlyChanged();
    void recordingLimitMbChanged();
    void searchHistoryRowsChanged();
    void searchHistoryDaysChanged();
    void iqCaptureMaxMbChanged();
    void analogMaxGapMsChanged();
    void analogPrerollMsChanged();
    void roamingEnabledChanged();
    void roamingDistancesChanged();
    void mapTilesChanged();
    void mapAgeFilterChanged();
    void mapViewportChanged();
    void compactViewChanged();
    void appReceiverChanged();

  private:
    /** A shared setting as it is stored, by its name in the key table. */
    QVariant kept(const QString& name, const QVariant& otherwise = QVariant()) const;
    /** Store a shared setting; false when it was refused, or only put to those that are saved together. */
    bool put(const QString& name, const QVariant& value);
    /** On the window's own lists, before the shared setting @p name is changed: false when it is refused, which is said
     *  then (own_lists_refusal()). */
    bool mayChangeOwn(const QString& name);
    /** That the shared setting @p name is saved on the window's own lists, as the library says it. */
    void savedOwn(const QString& name);
    /** Save @p values in the library with one save, asked for as the setting @p name. */
    bool share(const QString& name, const QVariantMap& values, const OpenedRecord& form = nullptr,
               bool insists = false);
    /** Whether choosing a value that is shown is no change: not while nobody knows what became of the last save. */
    bool isSame(bool same) const;
    /** SharedSettings::settle(); while that cannot be told false, and the setting @p name is refused. */
    bool settleShared(const QString& name);
    bool isShared(const QString& name, const QVariantMap& answer, const QStringList& others);
    bool shareReceiver(const QString& name, const QVariant& choice, const QVariant& tee);
    static bool storeReceiver(const QVariantMap& choice, const QVariant& teeDraft);
    /** Drop a fix 24 h old (or from the future); true when one was stored. Tells no one: callers do. */
    bool expireLocation() const;
    /** A read's expireLocation(): a fix it drops queues one locationChanged (after the read, never inside it). */
    void expireLocationOnRead() const;
    void armLocationExpiry();
    /** Store roaming distance @p km under key @p key (the Key enum's) if it is one of the key's choices. */
    void setRoamingKm(int key, double km);
    /** Store map text @p text under key @p key (the Key enum's), or remove the key for empty text. */
    void setMapText(int key, const QString& text);

    /** @brief The app's settings file; the single place its scope and names are spelled. */
    class Settings : public QSettings {
      public:
        Settings();
    };

    QTimer m_locationExpiry;
    mutable Settings m_settings;
    SharedSettings m_shared;
    QVariantMap m_lastSave;
    bool m_welcomePassed = false;
    bool m_companionsForgotten = false;
    QString m_firstSection = QStringLiteral("systems");
    /* The map view not yet written (issue #800): its stored text ("" removes the key), while m_viewportHeld. */
    QString m_viewportText;
    bool m_viewportHeld = false;
    QTimer m_viewportWrite;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_APP_PREFS_H_ */
