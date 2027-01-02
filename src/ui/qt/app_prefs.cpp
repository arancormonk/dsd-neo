// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "app_prefs.h"
#include "app_receiver.h"
#include "app_squelch_default.h"

#include <QAnyStringView>
#include <QChar>
#include <QCoreApplication>
#include <QDebug>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QSet>
#include <QStringList>
#include <QUuid>
#include <QVariant>
#include <QVariantMap>
#include <Qt>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/signal_search.h>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <iterator>
#include <limits>
#include <utility>
#include "map_math.h"
#include "realtime_clock.h"
#include "settings_path.h"
#include "stored_int.h"

namespace dsd_qt {

namespace {

// Keys are flat and stable: renaming one silently resets that preference for
// every existing install, so treat them as a persistence format. This table is
// the one place that names them and says whether a key travels with a backup
// (portable) or belongs to this device only. Append new keys; never reorder
// without moving the Key enum with them.
enum Key {
    kAppearance,
    kMetricUnits,
    kOnboardingDone,
    kNotificationExplained,
    kBackgroundListening,
    kScreenMode,
    kScreenDelaySec,
    // The keep-awake switch the screen mode replaced (#574). Read only, to migrate an
    // install that never chose a mode; never written, so a downgrade finds it intact.
    kLegacyKeepAwake,
    kAutoStartOnAttach,
    kLastStartedKind,
    kLastStartedUid,
    kSkipEncrypted,
    kPersistTgLockouts,
    kHangtimeSec,
    kAutoPpm,
    // Relaxed CRC (-F) for every session the app starts; a system's own -F or --strict-crc wins.
    kRelaxedCrc,
    kGainDb,
    kPpm,
    kBandwidthKhz,
    kBiasTee,
    kExtraArgs,
    // RadioReference account. There is deliberately no password key, and none that says whether
    // one is remembered: RrSavedPassword (#1160) keeps it encrypted elsewhere, and its record is the setting.
    kRrUsername,
    kRrAppKey,
    // Where the last explore session was pointed, so the next one resumes there
    // instead of asking again. Not a saved system: exploring has no card, no name and
    // no trunking, and it must not appear in the list of things to listen to.
    kExploreSourceType,
    kExploreHost,
    kExplorePort,
    kExploreFreqMhz,
    // The radio the last signal search started on. Kept apart from the explore keys
    // so starting a search never rewrites where Explore resumes.
    kSearchSourceType,
    kSearchHost,
    kSearchPort,
    // The last location fix is a short-lived private hint tied to this device.
    kLastLat,
    kLastLon,
    kLastFixAt,
    kLastAccuracyM,
    // Whether the Monitor's "Signal & site" readings were left open (#718): how
    // this device's screen was arranged, so it is not carried by a backup.
    kMonitorDetailsExpanded,
    // Call recording (issue #708): what to record and how much storage it may take. Portable: they are choices,
    // never a path, and never the recordings themselves.
    kRecordCalls,
    kRecordUnknownOnly,
    kRecordingLimitMb,
    // The session the host last accepted a start for, written when it accepts, before the post-initialization edge
    // writes lastStarted* (issue #671): what a recreated Activity finds running, which this device's service runs.
    kAcceptedStartKind,
    kAcceptedStartUid,
    // Issue #756: the longest pause one analog call recording keeps going through (--analog-record-max-gap-ms).
    // Portable with the other recording choices.
    kRecordingAnalogMaxGapMs,
    // Issue #668: how much of what was heard just before an NFM call each recording starts with
    // (--analog-record-preroll-ms). Portable with the other recording choices.
    kRecordingAnalogPrerollMs,
    // Issue #697: the other scan lists a scan session scans with its own, as accepted and as last started. Device-local
    // (list UIDs a restore can re-mint), and removed by a restore.
    kAcceptedStartCompanions,
    kLastStartedCompanions,
    // Issue #644: the targets the accepted scan session runs, as its start wrote them (JSON), so a recreated Activity
    // takes them up from here rather than from the saved lists' files, which a list deleted mid-session takes away.
    // Device-local with the rest of the accepted start.
    kAcceptedStartTargets,
    // Issue #801: the shortcuts pinned to Listen, in order (JSON). Portable: they name saved systems and scan lists by
    // UID, which a restore keeps, as it keeps lastStartedUid.
    kPinned,
    // Issue #646: the Listen tab last chosen. Device-local: how this device's screen was arranged, like
    // kMonitorDetailsExpanded.
    kListenSection,
    // Issue #830: DSD-neo's file browser before Android's picker. Device-local: whether this device's picker works is
    // the device's, not something a backup should carry to another one.
    kChooseFilesInApp,
    // The order the saved-systems list is shown in. Device-local: it follows how this device's screen was arranged,
    // like kListenSection.
    kSystemsSort,
    // Issue #786: GPS site roaming. The switch is device-local (whether this device may use its location for it); the
    // two distances, in km, are portable with the other listening choices.
    kRoamingEnabled,
    kRoamingMaxDistanceKm,
    kRoamingMarginKm,
    // Issue #800: the map (spec 4.8). Device-local: a tile URL template can carry a key, the saved view is a place
    // the user looked at, and the tiles switch and the age filter follow this device. Following is never saved.
    kMapTilesEnabled,
    kMapTileUrl,
    kMapTileAttribution,
    kMapViewport,
    kMapAgeFilter,
    // Issue #899: the squelch analog channels run while nothing sets one (off, auto+N, noise+N). Portable with the other tuner
    // defaults; a backup without it restores the default, as an install that never chose one reads it.
    kRadioSquelch,
    // Issue #901: compact view. Device-local: how this device's screen is arranged, like kMonitorDetailsExpanded.
    kCompactView,
    // Issue #924: the app receiver, the one receiver every radio start runs on while one is chosen, stored whole as one
    // compact JSON object (gate r3 R21), so its types survive the settings file and a backup: the kind ("" As saved)
    // and each kind's fields, kept apart so a switch back finds them. Absent is As saved. Portable, as the Explore and
    // Signal search sources and the RTL defaults are.
    kReceiverChoice,
    // Issue #924: the receiver the accepted session runs on (JSON), written with the rest of the accepted start, so a
    // recreated Activity keeps what is running, not the next start's choice. Device-local with it.
    kAcceptedStartReceiver,
    // Issue #940: the most one I/Q capture may write, in MiB. Device-local: what fits is this device's storage, and a
    // capture never travels in a backup.
    kIqCaptureMaxMb,
    // Issue #1052: how much Signal search detection history is kept, by rows and by days. Portable: they are choices, and
    // the history itself is in no backup.
    kSearchHistoryRows,
    kSearchHistoryDays,
    kKeyCount
};

constexpr AppPrefs::KeySpec kKeyTable[] = {
    {"ui/appearance", true},
    {"ui/metricUnits", true},
    {"ui/onboardingDone", false},
    {"ui/notificationExplained", false},
    {"listen/background", true},
    {"listen/screenMode", true},
    {"listen/screenDelaySec", true},
    {"listen/keepAwake", true},
    {"listen/autoStartOnAttach", true},
    {"listen/lastStartedKind", true, true},
    {"listen/lastStartedUid", true, true},
    {"decode/skipEncrypted", true, true},
    {"decode/persistTgLockouts", true, true},
    {"decode/hangtimeSec", true, true},
    {"decode/autoPpm", true, true},
    {"decode/relaxedCrc", true, true},
    {"tuner/gainDb", true, true},
    {"tuner/ppm", true, true},
    {"tuner/bandwidthKhz", true, true},
    {"tuner/biasTee", true, true},
    {"decode/extraArgs", true, true},
    {"rr/username", true, true},
    {"rr/appKey", true, true},
    {"explore/sourceType", true, true},
    {"explore/host", true, true},
    {"explore/port", true, true},
    {"explore/freqMhz", true, true},
    {"search/sourceType", true, true},
    {"search/host", true, true},
    {"search/port", true, true},
    {"location/lastLat", false},
    {"location/lastLon", false},
    {"location/lastFixAt", false},
    {"location/lastAccuracyM", false},
    {"monitor/detailsExpanded", false},
    {"recording/recordCalls", true, true},
    {"recording/recordUnknownOnly", true, true},
    {"recording/limitMb", true, true},
    {"listen/acceptedStartKind", false},
    {"listen/acceptedStartUid", false},
    {"recording/analogMaxGapMs", true, true},
    {"recording/analogPrerollMs", true, true},
    {"listen/acceptedStartCompanions", false},
    {"listen/lastStartedCompanions", false},
    {"listen/acceptedStartTargets", false},
    {"listen/pinned", true, true},
    {"listen/section", false},
    {"ui/chooseFilesInApp", false},
    {"listen/systemsSort", false},
    {"roaming/enabled", false},
    {"roaming/maxDistanceKm", true},
    {"roaming/marginKm", true},
    {"map/tilesEnabled", false},
    {"map/tileUrl", false},
    {"map/tileAttribution", false},
    {"map/viewport", false},
    {"map/ageFilter", false},
    {"radio/squelch", true, true},
    {"ui/compactView", false},
    {"receiver/choice", true, true},
    {"listen/acceptedStartReceiver", false},
    {"capture/maxMb", false},
    {"search/historyRows", true},
    {"search/historyDays", true},
};
static_assert(sizeof(kKeyTable) / sizeof(kKeyTable[0]) == kKeyCount, "key table and Key enum must stay in step");

/** @brief The settings key for @p id. */
QString
key_name(Key id) {
    return QLatin1String(kKeyTable[id].name);
}

/** @brief A JSON scalar for a stored value: the ini backend can hand back a list for text with commas. */
QVariant
as_scalar(const QVariant& stored) {
    if (stored.metaType().id() == QMetaType::QStringList) {
        return stored.toStringList().join(QLatin1Char(','));
    }
    return stored;
}

/*
 * Preferences are range-checked on the way out. They are checked on the way
 * in as well, and the setters below compare against what is *stored* rather than
 * against the checked reading — otherwise an out-of-range write persists (the
 * getter hides it) and the corrective write that follows looks like a no-op and is
 * dropped, leaving the file permanently disagreeing with the app.
 */

constexpr double kDefaultHangtimeSec = 2.0;

/** @brief The squelch @p raw holds when it is one app_squelch_default_valid() takes, else the default. */
QString
sane_squelch(const QVariant& raw) {
    const QString setting = raw.metaType().id() == QMetaType::QString ? raw.toString() : QString();
    return app_squelch_default_valid(setting) ? setting : QString::fromLatin1(kAppSquelchDefault);
}

/*
 * Issue #786: GPS roaming's distances, stored in km. Each unit offers its own choices; a value offered in either unit
 * is kept as it was picked (62 mi stays 99.779… km in metric), any other reads as the default of the unit shown now.
 */
constexpr double kKmPerMile = 1.609344;
constexpr double kRoamingMatchKm = 1e-6;

struct RoamingChoices {
    QList<double> km;
    QList<double> miles;
    double kmDefault = 0;
    double milesDefault = 0;
};

const RoamingChoices&
roaming_max_choices() {
    static const RoamingChoices choices{{25, 50, 100, 200}, {15, 30, 60, 125}, 100, 60};
    return choices;
}

const RoamingChoices&
roaming_margin_choices() {
    static const RoamingChoices choices{{1, 2, 5}, {0.5, 1, 3}, 2, 1};
    return choices;
}

/** @brief The choice @p km is, in km, from either unit's list; false when it is none of them. */
bool
roaming_offered(const RoamingChoices& choices, double km, double* offered) {
    if (!std::isfinite(km)) {
        return false;
    }
    const auto inKm = [km](double value) { return std::fabs(value - km) < kRoamingMatchKm; };
    const auto km_it = std::find_if(choices.km.cbegin(), choices.km.cend(), inKm);
    if (km_it != choices.km.cend()) {
        *offered = *km_it;
        return true;
    }
    const auto inMiles = [km](double value) { return std::fabs(value * kKmPerMile - km) < kRoamingMatchKm; };
    const auto mi_it = std::find_if(choices.miles.cbegin(), choices.miles.cend(), inMiles);
    if (mi_it != choices.miles.cend()) {
        *offered = *mi_it * kKmPerMile;
        return true;
    }
    return false;
}

/** @brief The distance @p stored holds when it is an offered choice, else the default in the unit shown. */
double
stored_roaming_km(const RoamingChoices& choices, const QVariant& stored, bool metric) {
    bool ok = false;
    const double km = stored.toDouble(&ok);
    double offered = 0;
    if (stored.isValid() && ok && roaming_offered(choices, km, &offered)) {
        return offered;
    }
    return metric ? choices.kmDefault : choices.milesDefault * kKmPerMile;
}

/** @brief The choices of the unit shown, in km. */
QVariantList
roaming_unit_choices(const RoamingChoices& choices, bool metric) {
    QVariantList out;
    for (const double value : metric ? choices.km : choices.miles) {
        out.append(metric ? value : value * kKmPerMile);
    }
    return out;
}

/** @brief Finite seconds in the UI range, rounded to the displayed precision. */
double
sane_hangtime(double seconds) {
    if (!std::isfinite(seconds)) {
        return kDefaultHangtimeSec;
    }
    return std::round(qBound(0.0, seconds, 30.0) * 10.0) / 10.0;
}

/** @brief The hang time @p raw holds, else the default: text that is no number would otherwise read as 0 s. */
double
stored_hangtime(const QVariant& raw) {
    bool ok = false;
    const double seconds = raw.toDouble(&ok);
    return ok ? sane_hangtime(seconds) : kDefaultHangtimeSec;
}

/** @brief Whether writing @p next would change the hang time stored as @p stored; one that is no number differs. */
bool
stored_hangtime_differs(const QVariant& stored, double next) {
    bool ok = false;
    const double seconds = stored.toDouble(&ok);
    return !ok || !qFuzzyCompare(seconds, next);
}

/**
 * @brief @p db held to the tuner gains Settings edits: 0 (automatic) and 1..49 dB.
 *
 * Below 0 is what the engine runs as automatic; above 49 is past every librtlsdr
 * tuner's top step (49.6 dB at most), so 49 picks the same step.
 */
int
sane_gain_db(int db) {
    return qBound(0, db, 49);
}

/** @brief @p mode if it names an appearance, else the default. */
int
sane_appearance(int mode) {
    return (mode >= AppPrefs::FollowSystem && mode <= AppPrefs::Dark) ? mode : AppPrefs::FollowSystem;
}

/**
 * @brief @p type if it is a tuner source Explore and Signal search can start on, else empty.
 *
 * Only the tuner sources can explore or search -- an RTL-SDR dongle, an Airspy, or
 * an rtl_tcp server; a PCM feed or a file has nothing to point anywhere -- so
 * anything else reads as "not chosen yet" and sends the user to the setup sheet
 * rather than starting something that cannot tune. Empty is the honest default: it
 * is what makes the first tap ask.
 */
QString
sane_tuner_source_type(const QString& type) {
    return (type == QLatin1String("usb") || type == QLatin1String("airspy") || type == QLatin1String("rtltcp"))
               ? type
               : QString();
}

/** @brief Whether @p section names a Listen tab (issue #646). The ids are persisted: never rename one. */
bool
is_listen_section(const QString& section) {
    return section == QLatin1String("systems") || section == QLatin1String("scanLists")
           || section == QLatin1String("explore");
}

/** @brief The Listen tab @p raw names, else Systems: text QSettings did not write as one string (a list) included. */
QString
sane_listen_section(const QVariant& raw) {
    const QString section = raw.metaType().id() == QMetaType::QString ? raw.toString() : QString();
    return is_listen_section(section) ? section : QStringLiteral("systems");
}

/** @brief Whether @p sort names a saved-systems order. The ids are persisted: never rename one. */
bool
is_systems_sort(const QString& sort) {
    return sort == QLatin1String("name") || sort == QLatin1String("place") || sort == QLatin1String("nearest")
           || sort == QLatin1String("recent") || sort == QLatin1String("added");
}

/** @brief The order @p raw names, else the order added: text QSettings did not write as one string included. */
QString
sane_systems_sort(const QVariant& raw) {
    const QString sort = raw.metaType().id() == QMetaType::QString ? raw.toString() : QString();
    return is_systems_sort(sort) ? sort : QStringLiteral("added");
}

/** @brief @p port if it is a usable TCP port, else the rtl_tcp default. */
int
sane_tuner_port(int port) {
    return (port >= 1 && port <= 65535) ? port : 1234;
}

// The delays the settings offer, in seconds. Must match ScreenPolicy.kt's
// DELAY_CHOICES_SECONDS and DEFAULT_DELAY_SECONDS.
constexpr int kScreenDelayChoices[] = {10, 30, 60, 120, 300};
constexpr int kDefaultScreenDelaySec = 30;

/** @brief @p raw if it holds a ScreenMode code, else System default; text that is not a number included. */
int
sane_screen_mode(const QVariant& raw) {
    int mode = 0;
    const bool ok = stored_int(raw, &mode);
    return (ok && mode >= AppPrefs::ScreenSystem && mode <= AppPrefs::ScreenOffBetweenCalls) ? mode
                                                                                             : AppPrefs::ScreenSystem;
}

/** @brief @p raw if it holds one of the offered delays, else the default; text that is not a number included. */
int
sane_screen_delay(const QVariant& raw) {
    int seconds = 0;
    const bool ok = stored_int(raw, &seconds);
    const bool offered = ok
                         && std::any_of(std::begin(kScreenDelayChoices), std::end(kScreenDelayChoices),
                                        [seconds](int choice) { return choice == seconds; });
    return offered ? seconds : kDefaultScreenDelaySec;
}

// The storage limits the settings offer, in decimal MB (0: no limit), and the 1 GB default (D2). The recording store
// counts in the same units (RecordingStore::kBytesPerMb).
constexpr int kRecordingLimitChoices[] = {250, 500, 1000, 2000, 5000, 0};
constexpr int kDefaultRecordingLimitMb = 1000;

/** @brief @p raw if it holds one of the offered limits, else the default; text that is not a number included. */
int
sane_recording_limit(const QVariant& raw) {
    int mb = 0;
    const bool ok = stored_int(raw, &mb);
    const bool offered = ok
                         && std::any_of(std::begin(kRecordingLimitChoices), std::end(kRecordingLimitChoices),
                                        [mb](int choice) { return choice == mb; });
    return offered ? mb : kDefaultRecordingLimitMb;
}

/** @brief stored_int(), but a number with a fraction holds none: QVariant rounds one, and the same setting read back from
 *         its file, as text, would then differ. */
bool
stored_whole(const QVariant& raw, int* value) {
    if (raw.typeId() == QMetaType::Double || raw.typeId() == QMetaType::Float) {
        double whole = 0.0;
        if (std::abs(std::modf(raw.toDouble(), &whole)) > 0.0) {
            return false;
        }
    }
    return stored_int(raw, value);
}

/** @brief @p raw if it holds one of the @p offered whole numbers, else @p fallback; text that is no number included. */
template <size_t N>
int
offered_or(const QVariant& raw, const int (&offered)[N], int fallback) {
    int value = 0;
    const bool ok = stored_whole(raw, &value);
    return ok && std::find(std::begin(offered), std::end(offered), value) != std::end(offered) ? value : fallback;
}

/** @brief @p choices as QML takes them. */
template <size_t N>
QVariantList
choice_list(const int (&choices)[N]) {
    QVariantList list;
    for (const int choice : choices) {
        list.append(choice);
    }
    return list;
}

// Issue #1052: the detection history limits offered: the newest rows kept, and the age in days (0: any). Whichever is
// reached first applies.
constexpr int kSearchHistoryRowChoices[] = {DSD_SEARCH_HISTORY_LIMIT, 5000, DSD_SEARCH_HISTORY_MAX};
constexpr int kSearchHistoryDayChoices[] = {0, 7, 30, 90};
constexpr int kDefaultSearchHistoryRows = DSD_SEARCH_HISTORY_LIMIT;
constexpr int kDefaultSearchHistoryDays = 0;

// Issue #940: the I/Q capture limits offered, in MiB as --iq-capture-max-mb takes them, and the 1 GiB default. 2 GiB keeps
// one capture's ZIP export below 4 GiB.
constexpr int kIqCaptureLimitChoices[] = {256, 512, 1024, 2048};
constexpr int kDefaultIqCaptureMaxMb = 1024;

/** @brief @p raw if it holds one of the offered capture limits, else the default. */
int
sane_iq_capture_limit(const QVariant& raw) {
    int mb = 0;
    const bool ok = stored_int(raw, &mb);
    const bool offered = ok
                         && std::any_of(std::begin(kIqCaptureLimitChoices), std::end(kIqCaptureLimitChoices),
                                        [mb](int choice) { return choice == mb; });
    return offered ? mb : kDefaultIqCaptureMaxMb;
}

// The analog pause holds the settings offer, in ms (200: off, the decoder's default; 200 or less is off), and the range
// the decoder takes (--analog-record-max-gap-ms). A value in range but not offered is kept as it is: it came from a
// backup or an older build, and Settings shows it as itself.
constexpr int kAnalogMaxGapChoices[] = {DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS, 500, 1000, 2000, 3000, 5000,
                                        DSD_ANALOG_RECORD_MAX_GAP_MAX_MS};
constexpr int kDefaultAnalogMaxGapMs = DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS;
constexpr int kMaxAnalogMaxGapMs = DSD_ANALOG_RECORD_MAX_GAP_MAX_MS;

/** @brief @p raw if it holds a value the decoder takes (0..10000 ms), else the default; text that is not a number
 *         included. */
int
sane_analog_max_gap(const QVariant& raw) {
    int ms = 0;
    const bool ok = stored_int(raw, &ms);
    return ok && ms >= 0 && ms <= kMaxAnalogMaxGapMs ? ms : kDefaultAnalogMaxGapMs;
}

// The NFM pre-rolls the settings offer, in ms (0: off), and the range the decoder takes (--analog-record-preroll-ms).
// As with the pause hold, a value in range but not offered is kept as it is.
constexpr int kAnalogPrerollChoices[] = {0, 100, 200, 300, 500, DSD_ANALOG_RECORD_PREROLL_MAX_MS};
constexpr int kDefaultAnalogPrerollMs = DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS;
constexpr int kMaxAnalogPrerollMs = DSD_ANALOG_RECORD_PREROLL_MAX_MS;

/** @brief @p raw if it holds a value the decoder takes (0..1000 ms), else the default; text that is not a number
 *         included. */
int
sane_analog_preroll(const QVariant& raw) {
    int ms = 0;
    const bool ok = stored_int(raw, &ms);
    return ok && ms >= 0 && ms <= kMaxAnalogPrerollMs ? ms : kDefaultAnalogPrerollMs;
}

// Issue #800: the map's defaults (spec 4.4) and the age filters its pills offer, in seconds (0: all).
constexpr char kDefaultMapTileUrl[] = "https://tile.openstreetmap.org/{z}/{x}/{y}.png";
constexpr char kDefaultMapTileAttribution[] = "\xC2\xA9 OpenStreetMap contributors"; // UTF-8 copyright sign
constexpr int kMapAgeFilterChoices[] = {0, 900, 3600};
// How long a map view waits in memory after its last write before it goes to the file.
constexpr int kMapViewportWriteDelayMs = 1000;

/** @brief Whether @p seconds is one of the age filters the map offers. */
bool
is_map_age_filter(int seconds) {
    return std::any_of(std::begin(kMapAgeFilterChoices), std::end(kMapAgeFilterChoices),
                       [seconds](int choice) { return choice == seconds; });
}

/** @brief The text @p raw holds (a list the ini backend split at commas joined again), else empty. */
QString
stored_text(const QVariant& raw) {
    return as_scalar(raw).toString();
}

/** @brief The app receiver's stored JSON text (gate r4 K1): only a QString is one. Bytes, even of valid JSON, a list
 *         or any other value read as "", which a present preference reads as damaged. */
QString
receiver_choice_text(const QVariant& raw) {
    return raw.typeId() == QMetaType::QString ? raw.toString() : QString();
}

/*
 * A stored switch: a bool, or the text QSettings writes for one ("true"/"false", any case) or 1/0. Anything else, a
 * garbled or hand-edited value such as "off", is @p fallback: QVariant::toBool() would read every other non-empty
 * text as true, and switches like the map's tile opt-in must never turn on that way.
 */
bool
stored_flag(const QVariant& raw, bool fallback) {
    const QVariant value = as_scalar(raw);
    if (!value.isValid()) {
        return fallback;
    }
    if (value.typeId() == QMetaType::Bool) {
        return value.toBool();
    }
    const QString text = value.toString().trimmed().toLower();
    if (text == QLatin1String("true") || text == QLatin1String("1")) {
        return true;
    }
    if (text == QLatin1String("false") || text == QLatin1String("0")) {
        return false;
    }
    return fallback;
}

/*
 * The saved map view is stored as JSON whole numbers, latitude and longitude in 1e-7 degrees and the zoom in
 * thousandths, so a value read back is exactly the one written and compares without a tolerance.
 */
constexpr double kE7 = 1e7;
constexpr double kZoomE3 = 1e3;
// Rounded down, so the edge read back is still within the map's range.
const qint64 kMaxViewLatE7 = static_cast<qint64>(std::floor(map_math::kMaxLatitudeDeg * kE7));
constexpr qint64 kMaxViewLonE7 = 1800000000;
constexpr qint64 kMinViewZoomE3 = static_cast<qint64>(map_math::kMinZoom * kZoomE3);
constexpr qint64 kMaxViewZoomE3 = static_cast<qint64>(map_math::kMaxZoom * kZoomE3);

/** @brief One whole-number field of a stored view, if @p value is one within [@p low, @p high]. */
bool
view_field(const QJsonValue& value, qint64 low, qint64 high, qint64* out) {
    if (!value.isDouble()) {
        return false;
    }
    constexpr qint64 kNotWhole = std::numeric_limits<qint64>::min();
    const qint64 whole = value.toInteger(kNotWhole);
    if (whole == kNotWhole || whole < low || whole > high) {
        return false;
    }
    *out = whole;
    return true;
}

/** @brief The view the stored text @p text names, else {}: text that is no such JSON object reads as no view. */
QVariantMap
view_from_text(const QString& text) {
    const QJsonObject view = QJsonDocument::fromJson(text.toUtf8()).object();
    qint64 lat = 0;
    qint64 lon = 0;
    qint64 zoom = 0;
    if (!view_field(view.value(QLatin1String("latE7")), -kMaxViewLatE7, kMaxViewLatE7, &lat)
        || !view_field(view.value(QLatin1String("lonE7")), -kMaxViewLonE7, kMaxViewLonE7, &lon)
        || !view_field(view.value(QLatin1String("zoomE3")), kMinViewZoomE3, kMaxViewZoomE3, &zoom)) {
        return {};
    }
    return {{QStringLiteral("latitude"), static_cast<double>(lat) / kE7},
            {QStringLiteral("longitude"), static_cast<double>(lon) / kE7},
            {QStringLiteral("zoom"), static_cast<double>(zoom) / kZoomE3}};
}

/** @brief A finite number within [@p low, @p high] that @p value holds, checked before any conversion. */
bool
view_number(const QVariant& value, double low, double high, double* out) {
    bool ok = false;
    const double number = value.toDouble(&ok);
    if (!ok || !std::isfinite(number) || number < low || number > high) {
        return false;
    }
    *out = number;
    return true;
}

/** @brief The stored text for @p view: "" for {}, the JSON for a valid view; false when @p view is neither. */
bool
view_to_text(const QVariantMap& view, QString* text) {
    if (view.isEmpty()) {
        text->clear();
        return true;
    }
    double lat = 0;
    double lon = 0;
    double zoom = 0;
    if (!view_number(view.value(QStringLiteral("latitude")), -map_math::kMaxLatitudeDeg, map_math::kMaxLatitudeDeg,
                     &lat)
        || !view_number(view.value(QStringLiteral("longitude")), -180.0, 180.0, &lon)
        || !view_number(view.value(QStringLiteral("zoom")), map_math::kMinZoom, map_math::kMaxZoom, &zoom)) {
        return false;
    }
    const qint64 latE7 = std::clamp<qint64>(std::llround(lat * kE7), -kMaxViewLatE7, kMaxViewLatE7);
    const QJsonObject json{{QStringLiteral("latE7"), latE7},
                           {QStringLiteral("lonE7"), static_cast<qint64>(std::llround(lon * kE7))},
                           {QStringLiteral("zoomE3"), static_cast<qint64>(std::llround(zoom * kZoomE3))}};
    *text = QString::fromUtf8(QJsonDocument(json).toJson(QJsonDocument::Compact));
    return true;
}

/**
 * @brief Whether writing @p next would change what is stored as @p stored.
 *
 * Compares with the raw stored value, per the rule above: a stored value that
 * is out of range or not a number differs from every clean value, so the
 * corrective write lands.
 */
bool
stored_int_differs(const QVariant& stored, int next) {
    int value = 0;
    return !stored_int(stored, &value) || value != next;
}

/** @brief stored_int_differs() for a setting offered_or() reads: a stored fraction differs from every choice. */
bool
stored_choice_differs(const QVariant& stored, int next) {
    int value = 0;
    return !stored_whole(stored, &value) || value != next;
}

struct SettingSignal {
    Key key;
    void (AppPrefs::*changed)();
};

constexpr SettingSignal kSettingSignals[] = {
    {kLastStartedKind, &AppPrefs::lastStartedKindChanged},
    {kLastStartedUid, &AppPrefs::lastStartedUidChanged},
    {kLastStartedCompanions, &AppPrefs::lastStartedCompanionsChanged},
    {kSkipEncrypted, &AppPrefs::skipEncryptedChanged},
    {kPersistTgLockouts, &AppPrefs::persistTgLockoutsChanged},
    {kHangtimeSec, &AppPrefs::hangtimeSecChanged},
    {kAutoPpm, &AppPrefs::autoPpmChanged},
    {kRelaxedCrc, &AppPrefs::relaxedCrcChanged},
    {kGainDb, &AppPrefs::gainDbChanged},
    {kPpm, &AppPrefs::ppmChanged},
    {kBandwidthKhz, &AppPrefs::bandwidthKhzChanged},
    {kBiasTee, &AppPrefs::biasTeeChanged},
    {kExtraArgs, &AppPrefs::extraArgsChanged},
    {kRrUsername, &AppPrefs::rrUsernameChanged},
    {kRrAppKey, &AppPrefs::rrAppKeyChanged},
    {kExploreSourceType, &AppPrefs::exploreChanged},
    {kExploreHost, &AppPrefs::exploreChanged},
    {kExplorePort, &AppPrefs::exploreChanged},
    {kExploreFreqMhz, &AppPrefs::exploreChanged},
    {kSearchSourceType, &AppPrefs::searchChanged},
    {kSearchHost, &AppPrefs::searchChanged},
    {kSearchPort, &AppPrefs::searchChanged},
    {kRecordCalls, &AppPrefs::recordCallsChanged},
    {kRecordUnknownOnly, &AppPrefs::recordUnknownOnlyChanged},
    {kRecordingLimitMb, &AppPrefs::recordingLimitMbChanged},
    {kRecordingAnalogMaxGapMs, &AppPrefs::analogMaxGapMsChanged},
    {kRecordingAnalogPrerollMs, &AppPrefs::analogPrerollMsChanged},
    {kPinned, &AppPrefs::pinnedChanged},
    {kRadioSquelch, &AppPrefs::squelchChanged},
    {kReceiverChoice, &AppPrefs::appReceiverChanged},
};

/* Tells of the settings with the keys in @p names, each with its own signal. */
void
tell_changed(AppPrefs* prefs, const QStringList& names) {
    for (const SettingSignal& one : kSettingSignals) {
        if (names.contains(key_name(one.key))) {
            Q_EMIT(prefs->*one.changed)();
        }
    }
}
} // namespace

AppPrefs::AppPrefs(QObject* parent) : QObject(parent), m_settings() {
    // A roaming distance never picked reads as the default of the unit shown, so the unit moves it.
    connect(this, &AppPrefs::metricUnitsChanged, this, &AppPrefs::roamingDistancesChanged);
    m_locationExpiry.setSingleShot(true);
    connect(&m_locationExpiry, &QTimer::timeout, this, [this]() {
        armLocationExpiry(); // Re-arm if the wall clock moved backwards before the timer fired.
        Q_EMIT locationChanged();
    });
    armLocationExpiry();
    if (m_shared.used()) {
        m_shared.whenRead(this, [this, known = m_shared.isKnown()](const QStringList& changed) mutable {
            tell_changed(this, changed);
            if (known != m_shared.isKnown()) {
                known = true;
                Q_EMIT settingsProblemChanged();
            }
        });
    }
    // Issue #800: a map view goes to the file a second after its last write, or at once when the app leaves the
    // foreground (Android may end a background app before the timer runs) or this object goes.
    m_viewportWrite.setSingleShot(true);
    m_viewportWrite.setInterval(kMapViewportWriteDelayMs);
    connect(&m_viewportWrite, &QTimer::timeout, this, &AppPrefs::flushMapViewport);
    if (auto* app = qobject_cast<QGuiApplication*>(QCoreApplication::instance())) {
        connect(app, &QGuiApplication::applicationStateChanged, this, &AppPrefs::onApplicationStateChanged);
    }
}

AppPrefs::~AppPrefs() { flushMapViewport(); }

namespace {

/* What the pages call a shared setting. */
struct SettingName {
    Key key;
    const char* name;
};

constexpr SettingName kSettingNames[] = {
    {kSkipEncrypted, QT_TRANSLATE_NOOP("AppPrefs", "Skip encrypted calls")},
    {kPersistTgLockouts, QT_TRANSLATE_NOOP("AppPrefs", "Save avoided talkgroups")},
    {kHangtimeSec, QT_TRANSLATE_NOOP("AppPrefs", "Voice hang time")},
    {kAutoPpm, QT_TRANSLATE_NOOP("AppPrefs", "Auto tuner correction")},
    {kRelaxedCrc, QT_TRANSLATE_NOOP("AppPrefs", "Relaxed CRC")},
    {kGainDb, QT_TRANSLATE_NOOP("AppPrefs", "Tuner gain")},
    {kPpm, QT_TRANSLATE_NOOP("AppPrefs", "PPM correction")},
    {kBandwidthKhz, QT_TRANSLATE_NOOP("AppPrefs", "Bandwidth")},
    {kBiasTee, QT_TRANSLATE_NOOP("AppPrefs", "Bias tee")},
    {kExtraArgs, QT_TRANSLATE_NOOP("AppPrefs", "Extra decoder arguments")},
    {kRrUsername, QT_TRANSLATE_NOOP("AppPrefs", "RadioReference username")},
    {kRrAppKey, QT_TRANSLATE_NOOP("AppPrefs", "RadioReference application key")},
    {kRecordCalls, QT_TRANSLATE_NOOP("AppPrefs", "Record calls")},
    {kRecordUnknownOnly, QT_TRANSLATE_NOOP("AppPrefs", "Only unknown talkgroups")},
    {kRecordingLimitMb, QT_TRANSLATE_NOOP("AppPrefs", "Storage limit")},
    {kRecordingAnalogMaxGapMs, QT_TRANSLATE_NOOP("AppPrefs", "Analog pause hold")},
    {kRecordingAnalogPrerollMs, QT_TRANSLATE_NOOP("AppPrefs", "NFM pre-roll")},
    {kRadioSquelch, QT_TRANSLATE_NOOP("AppPrefs", "Squelch")},
    {kReceiverChoice, QT_TRANSLATE_NOOP("AppPrefs", "Receiver")},
    {kExploreFreqMhz, QT_TRANSLATE_NOOP("AppPrefs", "Explore")},
    {kSearchSourceType, QT_TRANSLATE_NOOP("AppPrefs", "The receiver of Signal search")},
};

/* Empty for one that no page has under a name. */
QString
setting_name(const QString& key) {
    const auto* const found =
        std::find_if(std::begin(kSettingNames), std::end(kSettingNames),
                     [&key](const SettingName& one) { return key == QLatin1String(kKeyTable[one.key].name); });
    return found != std::end(kSettingNames) ? QCoreApplication::translate("AppPrefs", found->name) : QString();
}

/* The sentence for the setting @p key that was not saved, or that nobody can tell of, from SharedSettings::save(). */
QString
refusal_text(const QString& key, const QVariantMap& answer) {
    const QString name = setting_name(key);
    const QString text = answer.value(QStringLiteral("text")).toString();
    const bool isOfOwn = !answer.contains(QStringLiteral("reason")); // own_lists_refusal(), which says all of it
    if (name.isEmpty() || isOfOwn || answer.value(QStringLiteral("uncertain")).toBool()) {
        return name.isEmpty() ? text : QCoreApplication::translate("AppPrefs", "%1: %2").arg(name, text);
    }
    const QString other = answer.value(QStringLiteral("key")).toString();
    if (other.isEmpty()) {
        return QCoreApplication::translate("AppPrefs", "%1 was not saved. %2").arg(name, text);
    }
    if (other != key) {
        return QCoreApplication::translate("AppPrefs", "%1 was not saved: another program changed what goes with it.")
            .arg(name);
    }
    const QString now = answer.value(QStringLiteral("now")).toString();
    // A switch says it by itself.
    return now.isEmpty() || now == QLatin1String("true") || now == QLatin1String("false")
               ? QCoreApplication::translate("AppPrefs", "%1 was not saved: another program changed it too.").arg(name)
               : QCoreApplication::translate("AppPrefs", "%1 was not saved: another program changed it too (now %2).")
                     .arg(name, now);
}

} // namespace

QString
AppPrefs::settingsProblem() const {
    dsd_library::Saved unread;
    unread.status = dsd_library::Status::CannotRead;
    return !m_shared.used() || m_shared.isKnown() ? QString()
                                                  : shared_answer(unread).value(QStringLiteral("text")).toString();
}

QVariant
AppPrefs::kept(const QString& name, const QVariant& otherwise) const {
    return m_shared.used() ? m_shared.value(name, otherwise) : m_settings.value(name, otherwise);
}

bool
AppPrefs::isSame(bool same) const {
    return same && !m_shared.isOpen();
}

bool
AppPrefs::settleShared(const QString& name) {
    const QVariantMap busy = m_shared.settle();
    return busy.isEmpty() || isShared(name, busy, {});
}

bool
AppPrefs::put(const QString& name, const QVariant& value) {
    if (!m_shared.used()) {
        if (!mayChangeOwn(name)) {
            return false;
        }
        m_settings.setValue(name, value);
        savedOwn(name);
        return true;
    }
    return share(name, {{name, value}});
}

bool
AppPrefs::mayChangeOwn(const QString& name) {
    const QVariantMap refusal = own_lists_refusal();
    return refusal.isEmpty() || isShared(name, refusal, {});
}

void
AppPrefs::savedOwn(const QString& name) {
    (void)isShared(name, {{QStringLiteral("ok"), true}}, {}); // what was refused before is over
}

bool
AppPrefs::share(const QString& name, const QVariantMap& values, const OpenedRecord& form, bool insists) {
    QStringList others;
    const QVariantMap answer = m_shared.save(values, &others, form, insists);
    return isShared(name, answer, others);
}

bool
AppPrefs::isShared(const QString& name, const QVariantMap& answer, const QStringList& others) {
    m_lastSave = answer;
    tell_changed(this, others);
    if (answer.value(QStringLiteral("ok")).toBool()) {
        Q_EMIT settingSaved(name);
        return true;
    }
    LOG_WARN("The setting %s: %s\n", qUtf8Printable(name),
             qUtf8Printable(answer.value(QStringLiteral("text")).toString()));
    m_lastSave.insert(QStringLiteral("text"), refusal_text(name, answer));
    Q_EMIT settingRefused(name, m_lastSave.value(QStringLiteral("text")).toString());
    return false;
}

void
AppPrefs::rememberStarted(const QString& kind, const QString& uid, const QStringList& companions) {
    if (!m_shared.used()) {
        if (!mayChangeOwn(key_name(kLastStartedUid))) {
            return;
        }
        setLastStartedCompanions(companions);
        setLastStartedKind(kind);
        setLastStartedUid(uid);
        savedOwn(key_name(kLastStartedUid));
        return;
    }
    QStringList others;
    const QVariantMap answer = m_shared.rememberStarted(kind, uid, companions, &others);
    (void)isShared(key_name(kLastStartedUid), answer, others);
}

bool
AppPrefs::saveExplore(const QVariantMap& radio, const QString& freqMhz) {
    if (!m_shared.used()) {
        if (!mayChangeOwn(key_name(kExploreFreqMhz))) {
            return false;
        }
        if (!radio.isEmpty()) {
            setExploreSourceType(radio.value(QStringLiteral("sourceType")).toString());
            setExploreHost(radio.value(QStringLiteral("host")).toString());
            setExplorePort(radio.value(QStringLiteral("port")).toInt());
        }
        setExploreFreqMhz(freqMhz);
        savedOwn(key_name(kExploreFreqMhz));
        return true;
    }
    QVariantMap all{{key_name(kExploreFreqMhz), freqMhz}};
    if (!radio.isEmpty()) {
        all.insert(key_name(kExploreSourceType),
                   sane_tuner_source_type(radio.value(QStringLiteral("sourceType")).toString()));
        all.insert(key_name(kExploreHost), radio.value(QStringLiteral("host")).toString());
        all.insert(key_name(kExplorePort), sane_tuner_port(radio.value(QStringLiteral("port")).toInt()));
    }
    if (!share(key_name(kExploreFreqMhz), all, nullptr, true)) {
        return false;
    }
    Q_EMIT exploreChanged();
    return true;
}

bool
AppPrefs::moveExplore(const QString& from, const QString& to) {
    // Nobody asked for it, so nobody is told when it is not saved.
    if (!m_shared.used()) {
        if (!own_lists_refusal().isEmpty()) {
            return false;
        }
        setExploreFreqMhz(to);
        return true;
    }
    if (!m_shared.settle().isEmpty() || exploreFreqMhz() != from) {
        return false;
    }
    QStringList others;
    const QVariantMap answer = m_shared.save({{key_name(kExploreFreqMhz), to}}, &others);
    tell_changed(this, others);
    if (!answer.value(QStringLiteral("ok")).toBool()) {
        return false;
    }
    Q_EMIT exploreChanged();
    return true;
}

bool
AppPrefs::saveSearch(const QString& sourceType, const QString& host, int port) {
    if (!m_shared.used()) {
        if (!mayChangeOwn(key_name(kSearchSourceType))) {
            return false;
        }
        setSearchSourceType(sourceType);
        setSearchHost(host);
        setSearchPort(port);
        savedOwn(key_name(kSearchSourceType));
        return true;
    }
    if (!share(key_name(kSearchSourceType),
               {{key_name(kSearchSourceType), sane_tuner_source_type(sourceType)},
                {key_name(kSearchHost), host},
                {key_name(kSearchPort), sane_tuner_port(port)}},
               nullptr, true)) {
        return false;
    }
    Q_EMIT searchChanged();
    return true;
}

// Explicit scope and names: the organization name is empty on some platforms,
// and QSettings' fallback location would then depend on how the process was
// launched rather than on the app. The one place the settings file is opened. It is opened as that one file, so no
// fallback file is read: the app never writes one, and a malformed one, read again whenever it changes, would set
// FormatError on every instance, failing replacePortable() (issue #828).
AppPrefs::Settings::Settings()
    : QSettings(settings_file_path(QSettings::IniFormat, settingsOrganization(), settingsApplication()),
                QSettings::IniFormat) {}

QString
AppPrefs::settingsOrganization() {
    return QStringLiteral("dsd-neo");
}

QString
AppPrefs::settingsApplication() {
    return QStringLiteral("dsd-neo-app");
}

QList<AppPrefs::KeySpec>
AppPrefs::keyTable() {
    QList<KeySpec> table;
    for (const KeySpec& spec : kKeyTable) {
        table.append(spec);
    }
    return table;
}

QStringList
AppPrefs::portableKeys() {
    QStringList keys;
    for (const KeySpec& spec : kKeyTable) {
        if (spec.portable) {
            keys.append(QLatin1String(spec.name));
        }
    }
    return keys;
}

QStringList
AppPrefs::sharedKeys() {
    QStringList keys;
    for (const KeySpec& spec : kKeyTable) {
        if (spec.shared) {
            keys.append(QLatin1String(spec.name));
        }
    }
    return keys;
}

/** @brief What a portable key @p name travels as when it is stored as @p stored. R21: the app receiver travels as the one
 *         text it is stored as; one that is no text travels as "", which reads as damaged again, never as As saved. */
static QVariant
portable_value(const QString& name, const QVariant& stored) {
    return name == key_name(kReceiverChoice) ? QVariant(receiver_choice_text(stored)) : as_scalar(stored);
}

QVariantMap
AppPrefs::readPortable() {
    Settings settings;
    QVariantMap values;
    for (const KeySpec& spec : kKeyTable) {
        const QString name = QLatin1String(spec.name);
        if (spec.portable && settings.contains(name)) {
            values.insert(name, portable_value(name, settings.value(name)));
        }
    }
    return values;
}

bool
AppPrefs::adoptOwn(const QVariantMap& values) {
    Settings settings; // its status is this write's alone, as replacePortable()'s
    for (const KeySpec& spec : kKeyTable) {
        const QString name = QLatin1String(spec.name);
        if (!spec.portable || spec.shared) {
            continue;
        }
        if (values.contains(name)) {
            settings.setValue(name, values.value(name));
        } else {
            settings.remove(name);
        }
    }
    settings.sync();
    m_settings.sync();
    Q_EMIT metricUnitsChanged(); // before the distances, which read by it
    Q_EMIT roamingDistancesChanged();
    Q_EMIT appearanceChanged();
    Q_EMIT backgroundListeningChanged();
    Q_EMIT screenPolicyChanged();
    Q_EMIT autoStartOnAttachChanged();
    Q_EMIT searchHistoryRowsChanged();
    Q_EMIT searchHistoryDaysChanged();
    return settings.status() == QSettings::NoError;
}

bool
AppPrefs::replacePortable(const QVariantMap& values) {
    Settings settings;
    for (const KeySpec& spec : kKeyTable) {
        if (!spec.portable) {
            continue;
        }
        const QString name = QLatin1String(spec.name);
        const auto it = values.constFind(name);
        if (it != values.constEnd()) {
            settings.setValue(name, it.value());
        } else {
            settings.remove(name);
        }
    }
    settings.sync();
    return settings.status() == QSettings::NoError;
}

void
AppPrefs::armLocationExpiry() {
    m_locationExpiry.stop();
    (void)expireLocation();
    const qint64 at = m_settings.value(key_name(kLastFixAt), 0).toLongLong();
    if (at > 0) {
        const qint64 remaining = 24LL * 60 * 60 * 1000 - (realtimeMSecsSinceEpoch() - at);
        m_locationExpiry.start(static_cast<int>(qMax<qint64>(1, remaining)));
    }
}

// Location is a short-lived private hint. Delete the whole fix on expiry so
// stale coordinates cannot silently be reused or survive in a settings export.
bool
AppPrefs::expireLocation() const {
    const qint64 at = m_settings.value(key_name(kLastFixAt), 0).toLongLong();
    const qint64 now = realtimeMSecsSinceEpoch();
    if (at > 0 && at <= now && now - at < 24LL * 60 * 60 * 1000) {
        return false;
    }
    bool held = false;
    for (const Key key : {kLastLat, kLastLon, kLastFixAt, kLastAccuracyM}) {
        held = held || m_settings.contains(key_name(key));
        m_settings.remove(key_name(key));
    }
    return held;
}

// The expiry timer runs on the monotonic clock, which stops while a phone
// sleeps, so a fix can lapse first at a read. Every reader hears of it once,
// queued: a reader in the middle of its own rebuild is never re-entered.
void
AppPrefs::expireLocationOnRead() const {
    if (!expireLocation()) {
        return;
    }
    auto* self = const_cast<AppPrefs*>(this);
    QMetaObject::invokeMethod(
        self,
        [self]() {
            self->armLocationExpiry();
            Q_EMIT self->locationChanged();
        },
        Qt::QueuedConnection);
}

int
AppPrefs::appearance() const {
    return sane_appearance(stored_int_or(m_settings.value(key_name(kAppearance)), FollowSystem));
}

void
AppPrefs::setAppearance(int mode) {
    const int next = sane_appearance(mode);
    if (!stored_int_differs(m_settings.value(key_name(kAppearance), FollowSystem), next)) {
        return;
    }
    m_settings.setValue(key_name(kAppearance), next);
    Q_EMIT appearanceChanged();
}

bool
AppPrefs::metricUnits() const {
    return stored_flag(m_settings.value(key_name(kMetricUnits)), false);
}

void
AppPrefs::setMetricUnits(bool on) {
    if (on == metricUnits()) {
        return;
    }
    m_settings.setValue(key_name(kMetricUnits), on);
    Q_EMIT metricUnitsChanged();
}

bool
AppPrefs::onboardingDone() const {
    return stored_flag(m_settings.value(key_name(kOnboardingDone)), false);
}

void
AppPrefs::setOnboardingDone(bool done) {
    if (done == onboardingDone()) {
        return;
    }
    m_settings.setValue(key_name(kOnboardingDone), done);
    Q_EMIT onboardingDoneChanged();
}

bool
AppPrefs::welcomeDone() const {
    return m_welcomePassed || onboardingDone();
}

void
AppPrefs::passWelcome() {
    if (!m_welcomePassed) {
        m_welcomePassed = true;
        Q_EMIT onboardingDoneChanged();
    }
}

bool
AppPrefs::notificationExplained() const {
    return stored_flag(m_settings.value(key_name(kNotificationExplained)), false);
}

void
AppPrefs::setNotificationExplained(bool value) {
    if (value == notificationExplained()) {
        return;
    }
    m_settings.setValue(key_name(kNotificationExplained), value);
    Q_EMIT notificationExplainedChanged();
}

bool
AppPrefs::backgroundListening() const {
    return stored_flag(m_settings.value(key_name(kBackgroundListening)), true);
}

void
AppPrefs::setBackgroundListening(bool on) {
    if (on == backgroundListening()) {
        return;
    }
    m_settings.setValue(key_name(kBackgroundListening), on);
    Q_EMIT backgroundListeningChanged();
}

int
AppPrefs::screenMode() const {
    const QVariant stored = m_settings.value(key_name(kScreenMode));
    if (stored.isValid()) {
        return sane_screen_mode(stored);
    }
    // Never chosen: carry the old switch over. Reading only — the new key is
    // written when the user picks a mode, and the old one never is.
    return stored_flag(m_settings.value(key_name(kLegacyKeepAwake)), false) ? ScreenAlwaysOn : ScreenSystem;
}

void
AppPrefs::setScreenMode(int mode) {
    const int next = sane_screen_mode(mode);
    const QVariant stored = m_settings.value(key_name(kScreenMode));
    // With no stored mode, what the user sees is the migrated one: choosing it
    // again is not a change.
    if (stored.isValid() ? !stored_int_differs(stored, next) : next == screenMode()) {
        return;
    }
    // Storage only. The platform effect (the Android screen policy) is applied by
    // the DecoderHost the shared UI wires this preference to — this layer stays
    // free of platform APIs.
    m_settings.setValue(key_name(kScreenMode), next);
    Q_EMIT screenPolicyChanged();
}

int
AppPrefs::screenDelaySec() const {
    return sane_screen_delay(m_settings.value(key_name(kScreenDelaySec), kDefaultScreenDelaySec));
}

void
AppPrefs::setScreenDelaySec(int seconds) {
    const int next = sane_screen_delay(seconds);
    if (!stored_int_differs(m_settings.value(key_name(kScreenDelaySec), kDefaultScreenDelaySec), next)) {
        return;
    }
    m_settings.setValue(key_name(kScreenDelaySec), next);
    Q_EMIT screenPolicyChanged();
}

QVariantList
AppPrefs::screenDelayChoices() const {
    QVariantList choices;
    for (const int choice : kScreenDelayChoices) {
        choices.append(choice);
    }
    return choices;
}

bool
AppPrefs::persistTgLockouts() const {
    return stored_flag(kept(key_name(kPersistTgLockouts)), true);
}

void
AppPrefs::setPersistTgLockouts(bool on) {
    if (isSame(on == persistTgLockouts())) {
        return;
    }
    if (put(key_name(kPersistTgLockouts), on)) {
        Q_EMIT persistTgLockoutsChanged();
    }
}

bool
AppPrefs::skipEncrypted() const {
    return stored_flag(kept(key_name(kSkipEncrypted)), true);
}

void
AppPrefs::setSkipEncrypted(bool on) {
    if (isSame(on == skipEncrypted())) {
        return;
    }
    if (put(key_name(kSkipEncrypted), on)) {
        Q_EMIT skipEncryptedChanged();
    }
}

double
AppPrefs::hangtimeSec() const {
    return stored_hangtime(kept(key_name(kHangtimeSec), kDefaultHangtimeSec));
}

void
AppPrefs::setHangtimeSec(double seconds) {
    const double value = sane_hangtime(seconds);
    if (isSame(!stored_hangtime_differs(kept(key_name(kHangtimeSec), kDefaultHangtimeSec), value))) {
        return;
    }
    if (put(key_name(kHangtimeSec), value)) {
        Q_EMIT hangtimeSecChanged();
    }
}

bool
AppPrefs::autoPpm() const {
    return stored_flag(kept(key_name(kAutoPpm)), false);
}

void
AppPrefs::setAutoPpm(bool on) {
    if (isSame(on == autoPpm())) {
        return;
    }
    if (put(key_name(kAutoPpm), on)) {
        Q_EMIT autoPpmChanged();
    }
}

bool
AppPrefs::relaxedCrc() const {
    return stored_flag(kept(key_name(kRelaxedCrc)), false);
}

void
AppPrefs::setRelaxedCrc(bool on) {
    if (isSame(on == relaxedCrc())) {
        return;
    }
    if (put(key_name(kRelaxedCrc), on)) {
        Q_EMIT relaxedCrcChanged();
    }
}

int
AppPrefs::gainDb() const {
    return sane_gain_db(stored_int_or(kept(key_name(kGainDb)), 30));
}

void
AppPrefs::setGainDb(int db) {
    const int next = sane_gain_db(db);
    if (isSame(!stored_int_differs(kept(key_name(kGainDb), 30), next))) {
        return;
    }
    if (put(key_name(kGainDb), next)) {
        Q_EMIT gainDbChanged();
    }
}

int
AppPrefs::ppm() const {
    return stored_int_or(kept(key_name(kPpm)), 0);
}

void
AppPrefs::setPpm(int value) {
    if (isSame(!stored_int_differs(kept(key_name(kPpm), 0), value))) {
        return;
    }
    if (put(key_name(kPpm), value)) {
        Q_EMIT ppmChanged();
    }
}

int
AppPrefs::bandwidthKhz() const {
    return stored_int_or(kept(key_name(kBandwidthKhz)), 48);
}

void
AppPrefs::setBandwidthKhz(int khz) {
    if (isSame(!stored_int_differs(kept(key_name(kBandwidthKhz), 48), khz))) {
        return;
    }
    if (put(key_name(kBandwidthKhz), khz)) {
        Q_EMIT bandwidthKhzChanged();
    }
}

bool
AppPrefs::biasTee() const {
    return stored_flag(kept(key_name(kBiasTee)), false);
}

void
AppPrefs::setBiasTee(bool on) {
    if (isSame(on == biasTee())) {
        return;
    }
    if (m_shared.used() ? shareReceiver(key_name(kBiasTee), QVariant(), on) : put(key_name(kBiasTee), on)) {
        Q_EMIT biasTeeChanged();
    }
}

QString
AppPrefs::squelch() const {
    return sane_squelch(kept(key_name(kRadioSquelch)));
}

void
AppPrefs::setSquelch(const QString& setting) {
    if (!app_squelch_default_valid(setting)) {
        return;
    }
    // Compared with the raw stored value (absent reads as the default), so a write over a value that only reads as
    // the same setting still lands and repairs it.
    const QVariant stored = kept(key_name(kRadioSquelch), QString::fromLatin1(kAppSquelchDefault));
    if (isSame(stored.metaType().id() == QMetaType::QString && stored.toString() == setting)) {
        return;
    }
    if (put(key_name(kRadioSquelch), setting)) {
        Q_EMIT squelchChanged();
    }
}

QString
AppPrefs::extraArgs() const {
    return kept(key_name(kExtraArgs), QString()).toString();
}

void
AppPrefs::setExtraArgs(const QString& args) {
    if (isSame(args == extraArgs())) {
        return;
    }
    if (put(key_name(kExtraArgs), args)) {
        Q_EMIT extraArgsChanged();
    }
}

QString
AppPrefs::rrUsername() const {
    return kept(key_name(kRrUsername), QString()).toString();
}

void
AppPrefs::setRrUsername(const QString& username) {
    if (isSame(username == rrUsername())) {
        return;
    }
    if (put(key_name(kRrUsername), username)) {
        Q_EMIT rrUsernameChanged();
    }
}

QString
AppPrefs::rrAppKey() const {
    return kept(key_name(kRrAppKey), QString()).toString();
}

void
AppPrefs::setRrAppKey(const QString& key) {
    if (isSame(key == rrAppKey())) {
        return;
    }
    if (put(key_name(kRrAppKey), key)) {
        Q_EMIT rrAppKeyChanged();
    }
}

QString
AppPrefs::exploreSourceType() const {
    return sane_tuner_source_type(kept(key_name(kExploreSourceType), QString()).toString());
}

void
AppPrefs::setExploreSourceType(const QString& type) {
    const QString next = sane_tuner_source_type(type);
    if (isSame(next == kept(key_name(kExploreSourceType), QString()).toString())) {
        return;
    }
    if (put(key_name(kExploreSourceType), next)) {
        Q_EMIT exploreChanged();
    }
}

QString
AppPrefs::exploreHost() const {
    return kept(key_name(kExploreHost), QString()).toString();
}

void
AppPrefs::setExploreHost(const QString& host) {
    if (isSame(host == exploreHost())) {
        return;
    }
    if (put(key_name(kExploreHost), host)) {
        Q_EMIT exploreChanged();
    }
}

int
AppPrefs::explorePort() const {
    return sane_tuner_port(stored_int_or(kept(key_name(kExplorePort)), 1234));
}

void
AppPrefs::setExplorePort(int port) {
    const int next = sane_tuner_port(port);
    if (isSame(!stored_int_differs(kept(key_name(kExplorePort), 1234), next))) {
        return;
    }
    if (put(key_name(kExplorePort), next)) {
        Q_EMIT exploreChanged();
    }
}

QString
AppPrefs::exploreFreqMhz() const {
    /* A string, like every other frequency in this app: the session-args builder and
     * the card meta both read freqMhz as text, and a number here loses the trailing
     * digits that tell a user which channel they were on. */
    return kept(key_name(kExploreFreqMhz), QString()).toString();
}

void
AppPrefs::setExploreFreqMhz(const QString& mhz) {
    if (isSame(mhz == exploreFreqMhz())) {
        return;
    }
    if (put(key_name(kExploreFreqMhz), mhz)) {
        Q_EMIT exploreChanged();
    }
}

QString
AppPrefs::searchSourceType() const {
    return sane_tuner_source_type(kept(key_name(kSearchSourceType), QString()).toString());
}

void
AppPrefs::setSearchSourceType(const QString& type) {
    const QString next = sane_tuner_source_type(type);
    if (isSame(next == kept(key_name(kSearchSourceType), QString()).toString())) {
        return;
    }
    if (put(key_name(kSearchSourceType), next)) {
        Q_EMIT searchChanged();
    }
}

QString
AppPrefs::searchHost() const {
    return kept(key_name(kSearchHost), QString()).toString();
}

void
AppPrefs::setSearchHost(const QString& host) {
    if (isSame(host == searchHost())) {
        return;
    }
    if (put(key_name(kSearchHost), host)) {
        Q_EMIT searchChanged();
    }
}

int
AppPrefs::searchPort() const {
    return sane_tuner_port(stored_int_or(kept(key_name(kSearchPort)), 1234));
}

void
AppPrefs::setSearchPort(int port) {
    const int next = sane_tuner_port(port);
    if (isSame(!stored_int_differs(kept(key_name(kSearchPort), 1234), next))) {
        return;
    }
    if (put(key_name(kSearchPort), next)) {
        Q_EMIT searchChanged();
    }
}

bool
AppPrefs::monitorDetailsExpanded() const {
    return stored_flag(m_settings.value(key_name(kMonitorDetailsExpanded)), false);
}

void
AppPrefs::setMonitorDetailsExpanded(bool on) {
    if (on == monitorDetailsExpanded()) {
        return;
    }
    m_settings.setValue(key_name(kMonitorDetailsExpanded), on);
    Q_EMIT monitorDetailsExpandedChanged();
}

bool
AppPrefs::compactView() const {
    return stored_flag(m_settings.value(key_name(kCompactView)), false);
}

void
AppPrefs::setCompactView(bool on) {
    if (on == compactView()) {
        return;
    }
    m_settings.setValue(key_name(kCompactView), on);
    Q_EMIT compactViewChanged();
}

bool
AppPrefs::chooseFilesInApp() const {
    return stored_flag(m_settings.value(key_name(kChooseFilesInApp)), false);
}

void
AppPrefs::setChooseFilesInApp(bool on) {
    if (on == chooseFilesInApp()) {
        return;
    }
    m_settings.setValue(key_name(kChooseFilesInApp), on);
    Q_EMIT chooseFilesInAppChanged();
}

QString
AppPrefs::listenSection() const {
    return sane_listen_section(m_settings.value(key_name(kListenSection), m_firstSection));
}

void
AppPrefs::setListenSection(const QString& section) {
    if (!is_listen_section(section)) {
        return;
    }
    // Compared with the raw stored value (absent counts as the one it opens on), so choosing Systems over a value that
    // only reads as Systems still lands.
    const QVariant stored = m_settings.value(key_name(kListenSection), m_firstSection);
    if (stored.metaType().id() == QMetaType::QString && stored.toString() == section) {
        return;
    }
    m_settings.setValue(key_name(kListenSection), section);
    Q_EMIT listenSectionChanged();
}

void
AppPrefs::openListenOn(const QString& section) {
    m_firstSection = sane_listen_section(section);
}

QString
AppPrefs::systemsSort() const {
    return sane_systems_sort(m_settings.value(key_name(kSystemsSort)));
}

void
AppPrefs::setSystemsSort(const QString& sort) {
    if (!is_systems_sort(sort)) {
        return;
    }
    // Compared with the raw stored value (absent counts as the order added), so choosing it over a value that only
    // reads as that still lands.
    const QVariant stored = m_settings.value(key_name(kSystemsSort), QStringLiteral("added"));
    if (stored.metaType().id() == QMetaType::QString && stored.toString() == sort) {
        return;
    }
    m_settings.setValue(key_name(kSystemsSort), sort);
    Q_EMIT systemsSortChanged();
}

bool
AppPrefs::roamingEnabled() const {
    return stored_flag(m_settings.value(key_name(kRoamingEnabled)), false);
}

void
AppPrefs::setRoamingEnabled(bool on) {
    if (on == roamingEnabled()) {
        return;
    }
    m_settings.setValue(key_name(kRoamingEnabled), on);
    Q_EMIT roamingEnabledChanged();
}

double
AppPrefs::roamingMaxDistanceKm() const {
    return stored_roaming_km(roaming_max_choices(), m_settings.value(key_name(kRoamingMaxDistanceKm)), metricUnits());
}

void
AppPrefs::setRoamingMaxDistanceKm(double km) {
    setRoamingKm(kRoamingMaxDistanceKm, km);
}

double
AppPrefs::roamingMarginKm() const {
    return stored_roaming_km(roaming_margin_choices(), m_settings.value(key_name(kRoamingMarginKm)), metricUnits());
}

void
AppPrefs::setRoamingMarginKm(double km) {
    setRoamingKm(kRoamingMarginKm, km);
}

void
AppPrefs::setRoamingKm(int key, double km) {
    const RoamingChoices& choices = key == kRoamingMarginKm ? roaming_margin_choices() : roaming_max_choices();
    double offered = 0;
    if (!roaming_offered(choices, km, &offered)) {
        return;
    }
    // Compared with what is stored, not with what reads: picking the default writes it, so a later unit change keeps
    // the value the user picked.
    const QVariant stored = m_settings.value(key_name(static_cast<Key>(key)));
    bool ok = false;
    const double was = stored.toDouble(&ok);
    if (stored.isValid() && ok && std::fabs(was - offered) < kRoamingMatchKm) {
        return;
    }
    m_settings.setValue(key_name(static_cast<Key>(key)), offered);
    Q_EMIT roamingDistancesChanged();
}

QVariantList
AppPrefs::roamingMaxDistanceChoices() const {
    return roaming_unit_choices(roaming_max_choices(), metricUnits());
}

QVariantList
AppPrefs::roamingMarginChoices() const {
    return roaming_unit_choices(roaming_margin_choices(), metricUnits());
}

bool
AppPrefs::autoStartOnAttach() const {
    return stored_flag(m_settings.value(key_name(kAutoStartOnAttach)), false);
}

void
AppPrefs::setAutoStartOnAttach(bool value) {
    if (stored_flag(m_settings.value(key_name(kAutoStartOnAttach)), false) == value) {
        return;
    }
    m_settings.setValue(key_name(kAutoStartOnAttach), value);
    Q_EMIT autoStartOnAttachChanged();
}

QString
AppPrefs::lastStartedKind() const {
    return kept(key_name(kLastStartedKind), QString()).toString();
}

void
AppPrefs::setLastStartedKind(const QString& value) {
    if (isSame(kept(key_name(kLastStartedKind), QString()).toString() == value)) {
        return;
    }
    if (put(key_name(kLastStartedKind), value)) {
        Q_EMIT lastStartedKindChanged();
    }
}

QString
AppPrefs::lastStartedUid() const {
    return kept(key_name(kLastStartedUid), QString()).toString();
}

void
AppPrefs::setLastStartedUid(const QString& value) {
    if (isSame(kept(key_name(kLastStartedUid), QString()).toString() == value)) {
        return;
    }
    if (put(key_name(kLastStartedUid), value)) {
        Q_EMIT lastStartedUidChanged();
    }
}

QString
AppPrefs::acceptedStartKind() const {
    return m_settings.value(key_name(kAcceptedStartKind), QString()).toString();
}

void
AppPrefs::setAcceptedStartKind(const QString& value) {
    if (acceptedStartKind() == value) {
        return;
    }
    m_settings.setValue(key_name(kAcceptedStartKind), value);
    Q_EMIT acceptedStartChanged();
}

QString
AppPrefs::acceptedStartUid() const {
    return m_settings.value(key_name(kAcceptedStartUid), QString()).toString();
}

void
AppPrefs::setAcceptedStartUid(const QString& value) {
    if (acceptedStartUid() == value) {
        return;
    }
    m_settings.setValue(key_name(kAcceptedStartUid), value);
    Q_EMIT acceptedStartChanged();
}

namespace {
/* A list of UIDs as stored: a list, or one UID the ini backend handed back as text; empty entries dropped. */
QStringList
stored_uids(const QVariant& stored) {
    QStringList uids = stored.toStringList();
    uids.removeAll(QString());
    return uids;
}
} // namespace

QStringList
AppPrefs::acceptedStartCompanions() const {
    return stored_uids(m_settings.value(key_name(kAcceptedStartCompanions)));
}

void
AppPrefs::setAcceptedStartCompanions(const QStringList& value) {
    if (acceptedStartCompanions() == value) {
        return;
    }
    if (value.isEmpty()) {
        m_settings.remove(key_name(kAcceptedStartCompanions));
    } else {
        m_settings.setValue(key_name(kAcceptedStartCompanions), value);
    }
    Q_EMIT acceptedStartChanged();
}

bool
AppPrefs::readShared(QVariantMap* values) {
    const Settings settings;
    for (const QString& key : sharedKeys()) {
        if (settings.contains(key)) {
            values->insert(key, portable_value(key, settings.value(key)));
        }
    }
    const QStringList companions = stored_uids(settings.value(key_name(kLastStartedCompanions)));
    if (!companions.isEmpty()) {
        values->insert(key_name(kLastStartedCompanions), companions);
    }
    return settings.status() == QSettings::NoError;
}

QStringList
AppPrefs::lastStartedCompanions() const {
    return m_companionsForgotten ? QStringList() : stored_uids(kept(key_name(kLastStartedCompanions)));
}

void
AppPrefs::setLastStartedCompanions(const QStringList& value) {
    if (!m_companionsForgotten && isSame(lastStartedCompanions() == value)) {
        return;
    }
    if (m_shared.used()) {
        return; // the next start notes its own; to leave one out that is gone is no reason to write
    }
    if (value.isEmpty()) {
        if (!mayChangeOwn(key_name(kLastStartedCompanions))) {
            return;
        }
        m_settings.remove(key_name(kLastStartedCompanions));
    } else if (!put(key_name(kLastStartedCompanions), value)) {
        return;
    }
    m_companionsForgotten = false;
    Q_EMIT lastStartedCompanionsChanged();
}

void
AppPrefs::forgetCompanionsNow() {
    m_companionsForgotten = true;
    Q_EMIT lastStartedCompanionsChanged();
}

QVariantList
AppPrefs::acceptedStartTargets() const {
    const QJsonDocument stored =
        QJsonDocument::fromJson(m_settings.value(key_name(kAcceptedStartTargets)).toString().toUtf8());
    return stored.isArray() ? stored.array().toVariantList() : QVariantList();
}

void
AppPrefs::setAcceptedStartTargets(const QVariantList& value) {
    const QString text =
        value.isEmpty()
            ? QString()
            : QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(value)).toJson(QJsonDocument::Compact));
    if (m_settings.value(key_name(kAcceptedStartTargets)).toString() == text) {
        return;
    }
    if (text.isEmpty()) {
        m_settings.remove(key_name(kAcceptedStartTargets));
    } else {
        m_settings.setValue(key_name(kAcceptedStartTargets), text);
    }
    Q_EMIT acceptedStartChanged();
}

namespace {
// Issue #801: a restored scan list's UID is any non-empty text, so a pinned one is bounded rather than shaped.
constexpr int kMaxPinnedScanUidLength = 128;

/* One pinned shortcut as stored, or empty when it is none: a known kind, and the UID that kind takes -- a saved row's
 * UUID in the form the model stores it, a scan list's UID as stored, none for Signal search and Explore. */
QVariantMap
sane_pin(const QJsonValue& value) {
    const QJsonObject pin = value.toObject();
    const QString kind = pin.value(QLatin1String("kind")).toString();
    const QString uid = pin.value(QLatin1String("uid")).toString();
    QString kept;
    if (kind == QLatin1String("system") || kind == QLatin1String("site")) {
        const QUuid parsed(uid);
        if (parsed.isNull()) {
            return {};
        }
        kept = parsed.toString(QUuid::WithoutBraces);
    } else if (kind == QLatin1String("scan")) {
        if (uid.isEmpty() || uid.size() > kMaxPinnedScanUidLength) {
            return {};
        }
        kept = uid;
    } else if (kind != QLatin1String("search") && kind != QLatin1String("explore")) {
        return {};
    }
    return {{QStringLiteral("kind"), kind}, {QStringLiteral("uid"), kept}};
}

/* The pins of @p stored in order: those that are none dropped, a repeat of a kind and UID dropped after its first, and
 * no more than the cap. */
QVariantList
sane_pins(const QJsonArray& stored) {
    QVariantList pins;
    QSet<QString> seen;
    for (const auto& value : stored) {
        const QVariantMap pin = sane_pin(value);
        const QString key = pin.value(QStringLiteral("kind")).toString() + QLatin1Char(':')
                            + pin.value(QStringLiteral("uid")).toString();
        if (pin.isEmpty() || seen.contains(key)) {
            continue;
        }
        if (pins.size() == AppPrefs::kPinnedCap) {
            break;
        }
        seen.insert(key);
        pins.append(pin);
    }
    return pins;
}
} // namespace

QVariantList
AppPrefs::pinned() const {
    // Only text QSettings wrote reads back as one string: a hand-edited unquoted value arrives as a list, split at its
    // commas and stripped of its quotes, and reads as no pins, as text that is no JSON array does.
    const QVariant stored = kept(key_name(kPinned));
    if (stored.metaType().id() != QMetaType::QString) {
        return {};
    }
    const QJsonDocument parsed = QJsonDocument::fromJson(stored.toString().toUtf8());
    return parsed.isArray() ? sane_pins(parsed.array()) : QVariantList();
}

bool
AppPrefs::setPinned(const QVariantList& value) {
    const QVariantList pins = sane_pins(QJsonArray::fromVariantList(value));
    const QString text =
        pins.isEmpty()
            ? QString()
            : QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(pins)).toJson(QJsonDocument::Compact));
    if (m_shared.used()) {
        return changePins([&pins](QVariantList* stored) { *stored = pins; });
    }
    // Compared with the raw stored value, so a value the getter reads as no pins is still replaced or removed.
    const QVariant stored = kept(key_name(kPinned));
    const bool same =
        text.isEmpty() ? !stored.isValid() : stored.metaType().id() == QMetaType::QString && stored.toString() == text;
    if (same) {
        return true;
    }
    if (!mayChangeOwn(key_name(kPinned))) {
        return false;
    }
    if (text.isEmpty()) {
        m_settings.remove(key_name(kPinned));
    } else {
        m_settings.setValue(key_name(kPinned), text);
    }
    savedOwn(key_name(kPinned));
    Q_EMIT pinnedChanged();
    return true;
}

QVariantMap
AppPrefs::pinAsRead(const QVariant& stored) {
    return sane_pin(QJsonValue::fromVariant(stored));
}

int
AppPrefs::storedPins() const {
    return static_cast<int>(QJsonDocument::fromJson(kept(key_name(kPinned)).toString().toUtf8()).array().size());
}

bool
AppPrefs::changePins(const std::function<void(QVariantList* stored)>& change) {
    if (!settleShared(key_name(kPinned))) {
        return false;
    }
    const QString before = kept(key_name(kPinned)).toString();
    QVariantList pins = QJsonDocument::fromJson(before.toUtf8()).array().toVariantList();
    change(&pins);
    const QString text =
        QString::fromUtf8(QJsonDocument(QJsonArray::fromVariantList(pins)).toJson(QJsonDocument::Compact));
    if (text == before || (pins.isEmpty() && before.isEmpty())) {
        return true;
    }
    if (!share(key_name(kPinned), {{key_name(kPinned), text}})) {
        return false;
    }
    Q_EMIT pinnedChanged();
    return true;
}

QVariantMap
AppPrefs::acceptedStartReceiver() const {
    const QJsonDocument stored =
        QJsonDocument::fromJson(as_scalar(m_settings.value(key_name(kAcceptedStartReceiver))).toString().toUtf8());
    return stored.isObject() ? stored.object().toVariantMap() : QVariantMap();
}

void
AppPrefs::setAcceptedStartReceiver(const QVariantMap& value) {
    const QString text =
        value.isEmpty()
            ? QString()
            : QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(value)).toJson(QJsonDocument::Compact));
    const QVariant stored = m_settings.value(key_name(kAcceptedStartReceiver));
    if (text.isEmpty() ? !stored.isValid() : as_scalar(stored).toString() == text) {
        return;
    }
    if (text.isEmpty()) {
        m_settings.remove(key_name(kAcceptedStartReceiver));
    } else {
        m_settings.setValue(key_name(kAcceptedStartReceiver), text);
    }
    Q_EMIT acceptedStartChanged();
}

QVariantMap
AppPrefs::appReceiver() const {
    const QString name = key_name(kReceiverChoice);
    return app_receiver_from_stored(receiver_choice_text(kept(name)),
                                    m_shared.used() ? m_shared.contains(name) : m_settings.contains(name));
}

bool
AppPrefs::appReceiverSet() const {
    return app_receiver_from_map(appReceiver()).isSet();
}

QString
AppPrefs::appReceiverError(const QVariantMap& choice) {
    return app_receiver_error(choice);
}

namespace {

/* A key as it was before a write: its value, or that it was absent. */
struct StoredKey {
    QString name;
    QVariant value;
    bool present = false;
};

StoredKey
stored_key(const QSettings& settings, const QString& name) {
    return {name, settings.value(name), settings.contains(name)};
}

void
restore_key(QSettings& settings, const StoredKey& key) {
    if (key.present) {
        settings.setValue(key.name, key.value);
    } else {
        settings.remove(key.name);
    }
}

} // namespace

/* The receiver and the bias tee are one choice, as they are shown: neither goes without the other, and where another
   program changed one of them both stay. @p name is the one that is chosen now, with @p choice or @p tee, invalid for the
   other one. */
bool
AppPrefs::shareReceiver(const QString& name, const QVariant& choice, const QVariant& tee) {
    const QString receiver = key_name(kReceiverChoice);
    const OpenedRecord begun = m_shared.current();
    // As the page has it now, before anything is read: it is said also where none is stored yet.
    const QVariant shown = m_shared.contains(receiver) ? kept(receiver) : app_receiver_to_stored(appReceiver(), {});
    if (!settleShared(name)) { // what it keeps of the other kinds is what is stored
        return false;
    }
    QVariantMap values;
    if (choice.isValid()) {
        values.insert(receiver, app_receiver_to_stored(choice.toMap(), receiver_choice_text(kept(receiver))));
    } else {
        values.insert(receiver, shown);
    }
    if (tee.isValid()) {
        values.insert(key_name(kBiasTee), tee.toBool());
    }
    return share(name, values, begun, true);
}

bool
AppPrefs::storeReceiver(const QVariantMap& choice, const QVariant& teeDraft) {
    // Gate r5 L2: on the file now, or not stored at all. The write goes through its own settings object, whose status
    // is this write's alone (as replacePortable()'s); one that fails puts the old values back and says so, so the
    // sheet keeps its draft. Gate r5t: the RTL bias tee the sheet shows goes in the same write, so a choice is never
    // on the file with another dongle's antenna power.
    Settings settings;
    const StoredKey receiverKey = stored_key(settings, key_name(kReceiverChoice));
    const StoredKey teeKey = stored_key(settings, key_name(kBiasTee));
    /* One write of the whole choice: the kind and its fields, the other kinds' kept for a switch back. */
    settings.setValue(receiverKey.name, app_receiver_to_stored(choice, receiver_choice_text(receiverKey.value)));
    if (teeDraft.isValid()) {
        settings.setValue(teeKey.name, teeDraft.toBool());
    }
    settings.sync();
    if (settings.status() != QSettings::NoError) {
        restore_key(settings, receiverKey);
        restore_key(settings, teeKey);
        return false;
    }
    return true;
}

bool
AppPrefs::setAppReceiver(const QVariantMap& choice, const QVariant& teeDraft) {
    m_lastSave.clear();
    if (!app_receiver_error(choice).isEmpty()) {
        return false;
    }
    const QVariantMap before = appReceiver();
    const bool teeBefore = biasTee();
    // What the bias tee is about: an RTL-SDR, which As saved can come to as well.
    const bool powers = choice.value(QStringLiteral("kind")).toString() != QLatin1String("airspy");
    const QVariant tee = m_shared.used() && !teeDraft.isValid() && powers ? QVariant(teeBefore) : teeDraft;
    if (!m_shared.used() && !mayChangeOwn(key_name(kReceiverChoice))) {
        return false;
    }
    if (!(m_shared.used() ? shareReceiver(key_name(kReceiverChoice), choice, tee) : storeReceiver(choice, teeDraft))) {
        return false;
    }
    if (!m_shared.used()) {
        savedOwn(key_name(kReceiverChoice));
    }
    if (appReceiver() != before) {
        Q_EMIT appReceiverChanged();
    }
    if (biasTee() != teeBefore) {
        Q_EMIT biasTeeChanged();
    }
    return true;
}

bool
AppPrefs::forgetScanCompanions() {
    Settings settings;
    settings.remove(key_name(kAcceptedStartCompanions));
    const bool may = own_lists_refusal().isEmpty(); // the other one goes into the library
    if (may) {
        settings.remove(key_name(kLastStartedCompanions));
    }
    settings.sync();
    return may && settings.status() == QSettings::NoError;
}

double
AppPrefs::lastLat() const {
    expireLocationOnRead();
    return m_settings.value(key_name(kLastLat), 0.0).toDouble();
}

void
AppPrefs::setLastLat(double value) {
    if (qFuzzyCompare(m_settings.value(key_name(kLastLat), 0.0).toDouble(), value)) {
        return;
    }
    m_settings.setValue(key_name(kLastLat), value);
    Q_EMIT locationChanged();
}

double
AppPrefs::lastLon() const {
    expireLocationOnRead();
    return m_settings.value(key_name(kLastLon), 0.0).toDouble();
}

void
AppPrefs::setLastLon(double value) {
    if (qFuzzyCompare(m_settings.value(key_name(kLastLon), 0.0).toDouble(), value)) {
        return;
    }
    m_settings.setValue(key_name(kLastLon), value);
    Q_EMIT locationChanged();
}

void
AppPrefs::setLocationFix(double lat, double lon, qint64 fixAtMs, double accuracyM) {
    fixAtMs = std::min(fixAtMs, realtimeMSecsSinceEpoch());
    m_settings.setValue(key_name(kLastAccuracyM), accuracyM);
    m_settings.setValue(key_name(kLastLat), lat);
    m_settings.setValue(key_name(kLastLon), lon);
    m_settings.setValue(key_name(kLastFixAt), fixAtMs);
    armLocationExpiry();
    Q_EMIT locationChanged();
}

double
AppPrefs::lastAccuracyM() const {
    expireLocationOnRead();
    return m_settings.value(key_name(kLastAccuracyM), 0.0).toDouble();
}

qint64
AppPrefs::lastFixAt() const {
    expireLocationOnRead();
    return m_settings.value(key_name(kLastFixAt), 0).toLongLong();
}

void
AppPrefs::setLastFixAt(qint64 value) {
    if (m_settings.value(key_name(kLastFixAt), 0).toLongLong() == value) {
        return;
    }
    m_settings.setValue(key_name(kLastFixAt), value);
    armLocationExpiry();
    Q_EMIT locationChanged();
}

bool
AppPrefs::recordCalls() const {
    return stored_flag(kept(key_name(kRecordCalls)), false);
}

void
AppPrefs::setRecordCalls(bool on) {
    if (isSame(on == recordCalls())) {
        return;
    }
    if (put(key_name(kRecordCalls), on)) {
        Q_EMIT recordCallsChanged();
    }
}

bool
AppPrefs::recordUnknownOnly() const {
    return stored_flag(kept(key_name(kRecordUnknownOnly)), false);
}

void
AppPrefs::setRecordUnknownOnly(bool on) {
    if (isSame(on == recordUnknownOnly())) {
        return;
    }
    if (put(key_name(kRecordUnknownOnly), on)) {
        Q_EMIT recordUnknownOnlyChanged();
    }
}

int
AppPrefs::recordingLimitMb() const {
    return sane_recording_limit(kept(key_name(kRecordingLimitMb), kDefaultRecordingLimitMb));
}

void
AppPrefs::setRecordingLimitMb(int mb) {
    const int next = sane_recording_limit(mb);
    if (isSame(!stored_int_differs(kept(key_name(kRecordingLimitMb), kDefaultRecordingLimitMb), next))) {
        return;
    }
    if (put(key_name(kRecordingLimitMb), next)) {
        Q_EMIT recordingLimitMbChanged();
    }
}

QVariantList
AppPrefs::recordingLimitChoices() const {
    QVariantList choices;
    for (const int choice : kRecordingLimitChoices) {
        choices.append(choice);
    }
    return choices;
}

int
AppPrefs::searchHistoryRows() const {
    return offered_or(m_settings.value(key_name(kSearchHistoryRows), kDefaultSearchHistoryRows),
                      kSearchHistoryRowChoices, kDefaultSearchHistoryRows);
}

void
AppPrefs::setSearchHistoryRows(int rows) {
    const int next = offered_or(rows, kSearchHistoryRowChoices, kDefaultSearchHistoryRows);
    if (!stored_choice_differs(m_settings.value(key_name(kSearchHistoryRows), kDefaultSearchHistoryRows), next)) {
        return;
    }
    m_settings.setValue(key_name(kSearchHistoryRows), next);
    Q_EMIT searchHistoryRowsChanged();
}

QVariantList
AppPrefs::searchHistoryRowChoices() const {
    return choice_list(kSearchHistoryRowChoices);
}

int
AppPrefs::searchHistoryDays() const {
    return offered_or(m_settings.value(key_name(kSearchHistoryDays), kDefaultSearchHistoryDays),
                      kSearchHistoryDayChoices, kDefaultSearchHistoryDays);
}

void
AppPrefs::setSearchHistoryDays(int days) {
    const int next = offered_or(days, kSearchHistoryDayChoices, kDefaultSearchHistoryDays);
    if (!stored_choice_differs(m_settings.value(key_name(kSearchHistoryDays), kDefaultSearchHistoryDays), next)) {
        return;
    }
    m_settings.setValue(key_name(kSearchHistoryDays), next);
    Q_EMIT searchHistoryDaysChanged();
}

QVariantList
AppPrefs::searchHistoryDayChoices() const {
    return choice_list(kSearchHistoryDayChoices);
}

int
AppPrefs::iqCaptureMaxMb() const {
    return sane_iq_capture_limit(m_settings.value(key_name(kIqCaptureMaxMb), kDefaultIqCaptureMaxMb));
}

void
AppPrefs::setIqCaptureMaxMb(int mb) {
    const int next = sane_iq_capture_limit(mb);
    if (!stored_int_differs(m_settings.value(key_name(kIqCaptureMaxMb), kDefaultIqCaptureMaxMb), next)) {
        return;
    }
    m_settings.setValue(key_name(kIqCaptureMaxMb), next);
    Q_EMIT iqCaptureMaxMbChanged();
}

QVariantList
AppPrefs::iqCaptureLimitChoices() const {
    QVariantList choices;
    for (const int choice : kIqCaptureLimitChoices) {
        choices.append(choice);
    }
    return choices;
}

int
AppPrefs::analogMaxGapMs() const {
    return sane_analog_max_gap(kept(key_name(kRecordingAnalogMaxGapMs), kDefaultAnalogMaxGapMs));
}

void
AppPrefs::setAnalogMaxGapMs(int ms) {
    const int next = sane_analog_max_gap(ms);
    if (isSame(!stored_int_differs(kept(key_name(kRecordingAnalogMaxGapMs), kDefaultAnalogMaxGapMs), next))) {
        return;
    }
    if (put(key_name(kRecordingAnalogMaxGapMs), next)) {
        Q_EMIT analogMaxGapMsChanged();
    }
}

QVariantList
AppPrefs::analogMaxGapChoices() const {
    QVariantList choices;
    for (const int choice : kAnalogMaxGapChoices) {
        choices.append(choice);
    }
    return choices;
}

int
AppPrefs::analogPrerollMs() const {
    return sane_analog_preroll(kept(key_name(kRecordingAnalogPrerollMs), kDefaultAnalogPrerollMs));
}

void
AppPrefs::setAnalogPrerollMs(int ms) {
    const int next = sane_analog_preroll(ms);
    if (isSame(!stored_int_differs(kept(key_name(kRecordingAnalogPrerollMs), kDefaultAnalogPrerollMs), next))) {
        return;
    }
    if (put(key_name(kRecordingAnalogPrerollMs), next)) {
        Q_EMIT analogPrerollMsChanged();
    }
}

QVariantList
AppPrefs::analogPrerollChoices() {
    QVariantList choices;
    for (const int choice : kAnalogPrerollChoices) {
        choices.append(choice);
    }
    return choices;
}

bool
AppPrefs::mapTilesEnabled() const {
    return stored_flag(m_settings.value(key_name(kMapTilesEnabled)), false);
}

void
AppPrefs::setMapTilesEnabled(bool on) {
    if (on == mapTilesEnabled()) {
        return;
    }
    m_settings.setValue(key_name(kMapTilesEnabled), on);
    Q_EMIT mapTilesChanged();
}

QString
AppPrefs::mapTileUrl() const {
    const QString url = stored_text(m_settings.value(key_name(kMapTileUrl)));
    return url.isEmpty() ? QString::fromUtf8(kDefaultMapTileUrl) : url;
}

void
AppPrefs::setMapTileUrl(const QString& url) {
    setMapText(kMapTileUrl, url);
}

QString
AppPrefs::mapTileAttribution() const {
    const QString text = stored_text(m_settings.value(key_name(kMapTileAttribution)));
    return text.isEmpty() ? QString::fromUtf8(kDefaultMapTileAttribution) : text;
}

void
AppPrefs::setMapTileAttribution(const QString& text) {
    setMapText(kMapTileAttribution, text);
}

void
AppPrefs::setMapText(int key, const QString& text) {
    // Compared with the raw stored value, so text over a stored list or a removal over a stored empty string lands.
    const QString name = key_name(static_cast<Key>(key));
    const QVariant stored = m_settings.value(name);
    if (text.isEmpty() ? !stored.isValid()
                       : stored.metaType().id() == QMetaType::QString && stored.toString() == text) {
        return;
    }
    if (text.isEmpty()) {
        m_settings.remove(name);
    } else {
        m_settings.setValue(name, text);
    }
    Q_EMIT mapTilesChanged();
}

int
AppPrefs::mapAgeFilter() const {
    int seconds = 0;
    return stored_int(m_settings.value(key_name(kMapAgeFilter)), &seconds) && is_map_age_filter(seconds) ? seconds : 0;
}

void
AppPrefs::setMapAgeFilter(int seconds) {
    if (!is_map_age_filter(seconds) || !stored_int_differs(m_settings.value(key_name(kMapAgeFilter), 0), seconds)) {
        return;
    }
    m_settings.setValue(key_name(kMapAgeFilter), seconds);
    Q_EMIT mapAgeFilterChanged();
}

QVariantMap
AppPrefs::mapViewport() const {
    if (m_viewportHeld) {
        return view_from_text(m_viewportText);
    }
    // Only text QSettings wrote reads back as one string; anything else (a hand-edited list) is no view.
    const QVariant stored = m_settings.value(key_name(kMapViewport));
    return stored.metaType().id() == QMetaType::QString ? view_from_text(stored.toString()) : QVariantMap();
}

void
AppPrefs::setMapViewport(const QVariantMap& view) {
    QString text;
    if (!view_to_text(view, &text)) {
        return;
    }
    const QVariant stored = m_settings.value(key_name(kMapViewport));
    const bool same = m_viewportHeld   ? m_viewportText == text
                      : text.isEmpty() ? !stored.isValid()
                                       : stored.metaType().id() == QMetaType::QString && stored.toString() == text;
    if (same) {
        return;
    }
    m_viewportText = std::move(text);
    m_viewportHeld = true;
    m_viewportWrite.start();
    Q_EMIT mapViewportChanged();
}

void
AppPrefs::flushMapViewport() {
    m_viewportWrite.stop();
    if (!m_viewportHeld) {
        return;
    }
    m_viewportHeld = false;
    if (m_viewportText.isEmpty()) {
        m_settings.remove(key_name(kMapViewport));
    } else {
        m_settings.setValue(key_name(kMapViewport), m_viewportText);
    }
}

void
AppPrefs::onApplicationStateChanged(Qt::ApplicationState state) {
    if (state == Qt::ApplicationActive || !m_viewportHeld) {
        return;
    }
    flushMapViewport();
    // QSettings writes the file at its next event, which a suspended app may never get.
    m_settings.sync();
}

} // namespace dsd_qt
