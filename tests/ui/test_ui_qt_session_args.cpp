// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests: the session-args builder — the ':'-delimited rtl input specs and
 * flag set a saved system starts with. These strings silently mistune a session
 * when malformed, which is why they are assembled in C++ under test rather than
 * in QML-side JavaScript. The bias-tee tri-state matrix is the load-bearing
 * case: a per-system explicit Off must survive an app-wide On. */

#include <QByteArray>
#include <QByteArrayView>
#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaProperty>
#include <QObject>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <limits>
#include <qflags.h>
#include <qsystemdetection.h>
#include <qtenvironmentvariables.h>
#include <stdio.h>
#include <utility>
#include "app_prefs.h"
#include "decoder_host.h"
#include "document_import_transport.h"
#include "json_store.h"
#include "recording_sessions.h"

#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include "dsd-neo/core/safe_api.h"
#include "qt_fs_fixtures.h"
#include "qt_test_paths.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "test_ui_qt_session_args_add_sites.h"
#include "test_ui_qt_session_args_known.h"
#include "test_ui_qt_session_args_receiver.h"
#include "test_ui_qt_session_args_receiver_edit.h"
#include "test_ui_qt_session_args_structure.h"

using dsd_qt::session_args_build;
using dsd_qt::session_args_error_text;
using dsd_qt::session_args_freq_valid;
using dsd_qt::SessionArgPrefs;
using dsd_qt::SessionArgsError;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

QVariantMap
usb_system(void) {
    QVariantMap sys;
    sys.insert(QStringLiteral("sourceType"), QStringLiteral("usb"));
    sys.insert(QStringLiteral("freqMhz"), QStringLiteral("851.375"));
    sys.insert(QStringLiteral("trunking"), false);
    return sys;
}

QString
input_spec(const QStringList& args) {
    const qsizetype i = args.indexOf(QStringLiteral("-i"));
    return (i >= 0 && i + 1 < args.size()) ? args.at(i + 1) : QString();
}

/* The value the argv gives --squelch-analog-default (issue #899), the last one the parser keeps; empty for none. */
QString
squelch_default_arg(const QStringList& args) {
    const qsizetype i = args.lastIndexOf(QStringLiteral("--squelch-analog-default"));
    return (i >= 0 && i + 1 < args.size()) ? args.at(i + 1) : QString();
}

void
test_tg_lockout_preference(void) {
    auto system = usb_system();
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    auto args = session_args_build(system, prefs, &error);
    expect("saved lockouts default", args.count("--tg-lockout-persist") == 1);
    prefs.persistTgLockouts = false;
    args = session_args_build(system, prefs, &error);
    expect("temporary lockout args", args.count("--tg-lockout-session") == 1 && !args.contains("--tg-lockout-persist"));
    QString scanError;
    args = dsd_qt::session_args_scan_build(system, "851.375", "scan.csv", prefs, &scanError);
    expect("scan temporary lockout args", scanError.isEmpty() && args.count("--tg-lockout-session") == 1);
    prefs.persistTgLockouts = true;
    args = dsd_qt::session_args_scan_build(system, "851.375", "scan.csv", prefs, &scanError);
    expect("scan saved lockout args", scanError.isEmpty() && args.count("--tg-lockout-persist") == 1);
    system["extraArgs"] = "--tg-lockout-session";
    args = session_args_build(system, prefs, &error);
    expect("extra args override default", args.indexOf("--tg-lockout-session") > args.indexOf("--tg-lockout-persist"));
}

/* Issue #518 voice level: Qt has no gain or filter control of its own, so the Extra decoder arguments are the way to set
 * -g, -n and -v. They reach the decoder unchanged, fractions and hex as typed (the decoder validates them), after the
 * options the app adds, from a saved system's own extras, the app-wide extras and a scan list's; with none the app sends
 * none of the three. */
qsizetype
index_of_sequence(const QStringList& args, const QStringList& seq) {
    for (qsizetype i = 0; i + seq.size() <= args.size(); i++) {
        if (args.mid(i, seq.size()) == seq) {
            return i;
        }
    }
    return -1;
}

void
test_extra_gain_and_filter_args(void) {
    auto sys = usb_system();
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    auto args = session_args_build(sys, prefs, &error);
    expect("no extras sends no -g, -n or -v",
           error == SessionArgsError::None && !args.contains("-g") && !args.contains("-n") && !args.contains("-v"));

    sys["extraArgs"] = QStringLiteral("-g 0.5 -n 37.5 -v 0x9");
    prefs.extraArgs = QStringLiteral("-g 0.0011  -n 0 -v 1");
    args = session_args_build(sys, prefs, &error);
    const QStringList own = {"-g", "0.5", "-n", "37.5", "-v", "0x9"};
    const QStringList app = {"-g", "0.0011", "-n", "0", "-v", "1"};
    const qsizetype own_at = index_of_sequence(args, own);
    const qsizetype app_at = index_of_sequence(args, app);
    expect("a system's -g/-n/-v pass through as typed", error == SessionArgsError::None && own_at >= 0);
    expect("the app-wide -g/-n/-v pass through after the system's", own_at >= 0 && app_at > own_at);
    expect("the extras come after the options the app adds", own_at > args.indexOf("-t"));
    expect("the gain options appear only as typed",
           args.count("-g") == 2 && args.count("-n") == 2 && args.count("-v") == 2);

    QString scanError;
    prefs.extraArgs = QStringLiteral("-g 2.5 -n 50 -v 0x1");
    args = dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError);
    expect("a scan list's -g/-n/-v pass through as typed",
           scanError.isEmpty() && index_of_sequence(args, {"-g", "2.5", "-n", "50", "-v", "0x1"}) >= 0
               && args.count("-g") == 1);
}

/* Relaxed CRC is an app preference: every session the app starts gets -F (a saved system, an Explore or search map, a
 * scan list) unless the options the user typed name the CRC policy themselves (-F or --strict-crc, the system's own or
 * the app-wide Extra options), which win. */
void
test_relaxed_crc_preference(void) {
    auto sys = usb_system();
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    auto args = session_args_build(sys, prefs, &error);
    expect("relaxed CRC is off by default", !prefs.relaxedCrc);
    expect("off adds no CRC option",
           error == SessionArgsError::None && !args.contains("-F") && !args.contains("--strict-crc"));
    prefs.relaxedCrc = true;
    args = session_args_build(sys, prefs, &error);
    expect("on adds -F once", error == SessionArgsError::None && args.count("-F") == 1);
    sys["extraArgs"] = "--strict-crc";
    args = session_args_build(sys, prefs, &error);
    expect("a system's --strict-crc wins", args.count("--strict-crc") == 1 && !args.contains("-F"));
    sys["extraArgs"] = "-t 9 -F";
    args = session_args_build(sys, prefs, &error);
    expect("a system's own -F is not doubled", args.count("-F") == 1);
    sys["extraArgs"] = "";
    prefs.extraArgs = "--strict-crc";
    args = session_args_build(sys, prefs, &error);
    expect("the app-wide --strict-crc wins", args.count("--strict-crc") == 1 && !args.contains("-F"));
    // Issue #1044: an option the decoder does not know is refused before any start, so it never names the CRC policy.
    prefs.extraArgs = "--strict-crc-typo";
    dsd_qt::SessionArgsFault fault;
    args = session_args_build(sys, prefs, &error, nullptr, &fault);
    expect("an unknown --strict-crc-typo is refused, in the app's extra options",
           args.isEmpty() && error == SessionArgsError::ExtraStructure
               && fault.field == dsd_qt::SessionArgsField::AppExtras);
    prefs.extraArgs.clear();

    /* An Explore session is a map that was never saved; the same builder starts it. */
    QVariantMap explore;
    explore["sourceType"] = "rtltcp";
    explore["host"] = "127.0.0.1";
    explore["port"] = 1234;
    explore["freqMhz"] = "851.0125";
    args = session_args_build(explore, prefs, &error);
    expect("an explore session gets -F", error == SessionArgsError::None && args.count("-F") == 1);

    /* A scan list: the -F is the configured value its rows' own -F or --strict-crc run over. */
    QString scanError;
    args = dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError);
    expect("a scan list gets -F once", scanError.isEmpty() && args.count("-F") == 1);
    prefs.extraArgs = "--strict-crc";
    args = dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError);
    expect("the app-wide --strict-crc wins on a scan list",
           scanError.isEmpty() && !args.contains("-F") && args.count("--strict-crc") == 1);
    prefs.extraArgs.clear();
    prefs.relaxedCrc = false;
    args = dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError);
    expect("off adds nothing to a scan list", scanError.isEmpty() && !args.contains("-F"));
}

/* One mapping from the live AppPrefs to a session's defaults, which the saved-system builder and the scan-list starter
 * share. */
void
test_prefs_mapping(void) {
    const SessionArgPrefs defaults;
    const SessionArgPrefs none = dsd_qt::session_args_prefs(nullptr);
    expect("no preferences: the defaults", none.gainDb == defaults.gainDb && none.relaxedCrc == defaults.relaxedCrc
                                               && none.extraArgs == defaults.extraArgs);
    dsd_qt::AppPrefs prefs;
    prefs.setGainDb(41);
    prefs.setPpm(7);
    prefs.setBandwidthKhz(24);
    prefs.setBiasTee(true);
    prefs.setSkipEncrypted(false);
    prefs.setPersistTgLockouts(false);
    prefs.setAutoPpm(true);
    prefs.setRelaxedCrc(true);
    prefs.setHangtimeSec(3.5);
    prefs.setExtraArgs(QStringLiteral("-Z"));
    prefs.setRecordCalls(true);
    prefs.setRecordUnknownOnly(true);
    prefs.setAnalogMaxGapMs(1500);
    prefs.setAnalogPrerollMs(300);
    prefs.setSquelch(QStringLiteral("auto+14"));
    const SessionArgPrefs mapped = dsd_qt::session_args_prefs(&prefs);
    expect("the call recording preferences map, never a folder",
           mapped.recordCalls && mapped.recordUnknownOnly && mapped.analogMaxGapMs == 1500
               && mapped.analogPrerollMs == 300 && mapped.recordingFolder.isEmpty());
    expect("call recording is off by default", !none.recordCalls && !none.recordUnknownOnly
                                                   && none.analogMaxGapMs == 200
                                                   && none.analogPrerollMs == DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS);
    expect("the default squelch maps, and is Noise +10 with no preferences (issue #899)",
           mapped.squelchDefault == QStringLiteral("auto+14") && none.squelchDefault == QStringLiteral("noise+10")
               && defaults.squelchDefault == QStringLiteral("noise+10"));
    expect("every preference maps",
           mapped.gainDb == 41 && mapped.ppm == 7 && mapped.bandwidthKhz == 24 && mapped.biasTee
               && !mapped.skipEncrypted && !mapped.persistTgLockouts && mapped.autoPpm && mapped.relaxedCrc
               && std::fabs(mapped.hangtimeSec - 3.5) < 1e-9 && mapped.extraArgs == QStringLiteral("-Z"));
    prefs.setGainDb(defaults.gainDb);
    prefs.setPpm(defaults.ppm);
    prefs.setBandwidthKhz(defaults.bandwidthKhz);
    prefs.setBiasTee(defaults.biasTee);
    prefs.setSkipEncrypted(defaults.skipEncrypted);
    prefs.setPersistTgLockouts(defaults.persistTgLockouts);
    prefs.setAutoPpm(defaults.autoPpm);
    prefs.setRelaxedCrc(defaults.relaxedCrc);
    prefs.setHangtimeSec(defaults.hangtimeSec);
    prefs.setExtraArgs(defaults.extraArgs);
    prefs.setSquelch(defaults.squelchDefault);
    prefs.setRecordCalls(defaults.recordCalls);
    prefs.setRecordUnknownOnly(defaults.recordUnknownOnly);
    prefs.setAnalogMaxGapMs(defaults.analogMaxGapMs);
    prefs.setAnalogPrerollMs(defaults.analogPrerollMs);
}

/* Issue #708: the call recording a session's argv names, from the store's folder and the two preferences, before the
 * extra options so they can add to it; once in a scan list's argv. */
void
test_recording_args(void) {
    auto sys = usb_system();
    sys["extraArgs"] = QStringLiteral("-Z");
    SessionArgPrefs prefs;
    prefs.recordCalls = true;
    prefs.recordUnknownOnly = true;
    SessionArgsError error = SessionArgsError::None;
    auto args = session_args_build(sys, prefs, &error);
    expect("no folder: no call recording at all", error == SessionArgsError::None && !args.contains("-7")
                                                      && !args.contains("--wav-journal") && !args.contains("-P")
                                                      && !args.contains("--record-unknown-only"));

    prefs.recordingFolder = QStringLiteral("/data/Call recordings/County (abcd1234)");
    args = session_args_build(sys, prefs, &error);
    const QStringList want{QStringLiteral("-7"),
                           prefs.recordingFolder,
                           QStringLiteral("--wav-journal"),
                           prefs.recordingFolder + QStringLiteral("/recordings.jsonl"),
                           QStringLiteral("-P"),
                           QStringLiteral("--record-unknown-only"),
                           QStringLiteral("--analog-record-max-gap-ms"),
                           QStringLiteral("200"),
                           QStringLiteral("--analog-record-preroll-ms"),
                           QString::number(DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS),
                           QStringLiteral("-Z")};
    const qsizetype at = args.indexOf(QStringLiteral("-7"));
    expect("folder, journal, -P, unknown-only, the analog pause hold and the NFM pre-roll, then the extra options, "
           "after the "
           "hang time",
           error == SessionArgsError::None && at > args.indexOf(QStringLiteral("-t"))
               && args.mid(at, want.size()) == want && args.count(QStringLiteral("-7")) == 1);

    /* A relative folder starting with '-' (issue #1037) reaches the decoder as ./-name, its journal under it too, and
       the checked build takes it. */
    const QString dashed_folder = prefs.recordingFolder;
    prefs.recordingFolder = QStringLiteral("-calls");
    args = session_args_build(sys, prefs, &error);
    const qsizetype dash_at = args.indexOf(QStringLiteral("-7"));
    expect("a dash-leading recording folder is written ./-name",
           error == SessionArgsError::None && dash_at >= 0 && dash_at + 3 < args.size()
               && args.at(dash_at + 1) == QStringLiteral("./-calls")
               && args.at(dash_at + 2) == QStringLiteral("--wav-journal")
               && args.at(dash_at + 3) == QStringLiteral("./-calls/recordings.jsonl"));
    prefs.recordingFolder = dashed_folder;

    prefs.recordCalls = false;
    prefs.recordUnknownOnly = false;
    args = session_args_build(sys, prefs, &error);
    expect("Record calls off still names the folder and journal, so an extra -P records there",
           args.contains("-7") && args.contains("--wav-journal") && !args.contains("-P")
               && !args.contains("--record-unknown-only") && !args.contains("--analog-record-max-gap-ms")
               && !args.contains("--analog-record-preroll-ms"));

    // Unknown-only, the analog pause hold and the NFM pre-roll travel with -P: none while Record calls is off, whatever
    // their own settings say.
    for (const bool record : {false, true}) {
        for (const bool unknown : {false, true}) {
            prefs.recordCalls = record;
            prefs.recordUnknownOnly = unknown;
            prefs.analogMaxGapMs = 2000;
            prefs.analogPrerollMs = 300;
            args = session_args_build(sys, prefs, &error);
            const qsizetype hold = args.indexOf(QStringLiteral("--analog-record-max-gap-ms"));
            const qsizetype preroll = args.indexOf(QStringLiteral("--analog-record-preroll-ms"));
            const QString what = QStringLiteral("Record calls %1, unknown-only %2").arg(record).arg(unknown);
            expect(qPrintable(what),
                   args.contains(QStringLiteral("-P")) == record
                       && args.contains(QStringLiteral("--record-unknown-only")) == (record && unknown));
            expect(qPrintable(what + QStringLiteral(": the analog pause hold")),
                   (hold >= 0) == record
                       && (!record || (args.value(hold + 1) == QStringLiteral("2000") && hold > args.indexOf("-P"))));
            expect(
                qPrintable(what + QStringLiteral(": the NFM pre-roll")),
                (preroll >= 0) == record
                    && (!record || (args.value(preroll + 1) == QStringLiteral("300") && preroll > args.indexOf("-P"))));
        }
    }
    prefs.recordUnknownOnly = false;

    // The hold is sent as the preference holds it, off and custom values included, before the extra options: one
    // there comes later and wins (the parser keeps the last).
    prefs.recordCalls = true;
    for (const int ms : {0, 200, 1500, 10000}) {
        prefs.analogMaxGapMs = ms;
        args = session_args_build(sys, prefs, &error);
        const qsizetype hold = args.indexOf(QStringLiteral("--analog-record-max-gap-ms"));
        expect(qPrintable(QStringLiteral("the hold %1 ms is sent once").arg(ms)),
               hold >= 0 && args.value(hold + 1) == QString::number(ms)
                   && args.count(QStringLiteral("--analog-record-max-gap-ms")) == 1);
    }
    sys["extraArgs"] = QStringLiteral("--analog-record-max-gap-ms 4000");
    args = session_args_build(sys, prefs, &error);
    expect("an extra hold comes after the app's",
           error == SessionArgsError::None && args.count(QStringLiteral("--analog-record-max-gap-ms")) == 2
               && args.lastIndexOf(QStringLiteral("--analog-record-max-gap-ms"))
                      == args.indexOf(QStringLiteral("4000")) - 1
               && args.indexOf(QStringLiteral("4000")) > args.indexOf(QStringLiteral("10000")));
    sys["extraArgs"] = QStringLiteral("-Z");
    prefs.analogMaxGapMs = 200;

    // Issue #668: the pre-roll the same way, off included.
    for (const int ms : {0, 100, 200, 1000}) {
        prefs.analogPrerollMs = ms;
        args = session_args_build(sys, prefs, &error);
        const qsizetype preroll = args.indexOf(QStringLiteral("--analog-record-preroll-ms"));
        expect(qPrintable(QStringLiteral("the pre-roll %1 ms is sent once").arg(ms)),
               preroll >= 0 && args.value(preroll + 1) == QString::number(ms)
                   && args.count(QStringLiteral("--analog-record-preroll-ms")) == 1);
    }
    sys["extraArgs"] = QStringLiteral("--analog-record-preroll-ms 700");
    args = session_args_build(sys, prefs, &error);
    expect("an extra pre-roll comes after the app's",
           error == SessionArgsError::None && args.count(QStringLiteral("--analog-record-preroll-ms")) == 2
               && args.lastIndexOf(QStringLiteral("--analog-record-preroll-ms"))
                      == args.indexOf(QStringLiteral("700")) - 1
               && args.indexOf(QStringLiteral("700")) > args.indexOf(QStringLiteral("1000")));
    sys["extraArgs"] = QStringLiteral("-Z");
    prefs.analogPrerollMs = DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS;

    prefs.recordCalls = true;
    prefs.extraArgs = QStringLiteral("-Z");
    QString scanError;
    args = dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError);
    const qsizetype scanAt = args.indexOf(QStringLiteral("-7"));
    expect("a scan list names the folder once, before the scan and extra options",
           scanError.isEmpty() && args.count(QStringLiteral("-7")) == 1 && args.count(QStringLiteral("-P")) == 1
               && args.count(QStringLiteral("--wav-journal")) == 1 && scanAt >= 0
               && scanAt < args.indexOf(QStringLiteral("--trunk-scan")) && scanAt < args.indexOf(QStringLiteral("-Z"))
               && args.value(scanAt + 1) == prefs.recordingFolder);
}

/* Issue #708: the app owns where call recordings go and when they are deleted, so extra options that say otherwise
 * refuse the start, in every place they can be typed and in either option form; -w only while Record calls is on. */
void
test_recording_refused_extras(void) {
    using dsd_qt::session_args_recording_extra_error;
    for (const auto& tokens :
         QStringList{"-7 /x", "-7/x", "-F -7 /x", "--wav-journal /x/j.jsonl", "--wav-journal=/x/j.jsonl",
                     "--rdio-api-delete-after-upload", "--rdio-api-delete-after-upload=1",
                     // A switch takes no value: the -7 after it is an option, as the decoder reads it.
                     "--record-unknown-only -7 /x", "--enc-lockout -7 /x",
                     // --config takes the next argument only when it is not an option.
                     "--config -7 /x", "--frontend=none -7 /x"}) {
        expect(qPrintable(QStringLiteral("refused: %1").arg(tokens)),
               session_args_recording_extra_error(tokens, false) == SessionArgsError::CallRecordingOption);
    }
    for (const auto& tokens : QStringList{"-w out.wav", "-wout.wav", "-Z -w out.wav"}) {
        expect(qPrintable(QStringLiteral("-w refused with Record calls: %1").arg(tokens)),
               session_args_recording_extra_error(tokens, true) == SessionArgsError::CallRecordingStaticWav);
        expect(qPrintable(QStringLiteral("-w kept without Record calls: %1").arg(tokens)),
               session_args_recording_extra_error(tokens, false) == SessionArgsError::None);
    }
    for (const auto& tokens : QStringList{"", "-P", "--record-unknown-only", "--input-level-warn-db -7",
                                          "--frame-log -7", "-c -7", "-o -w", "--api-token -7", "--config cfg.ini -P",
                                          "--wav-journalx /x", "--rdio-api-delete-after-uploads", "-Z -- -7 /x"}) {
        expect(qPrintable(QStringLiteral("kept: %1").arg(tokens)),
               session_args_recording_extra_error(tokens, true) == SessionArgsError::None);
    }
    // getopt reads a group letter by letter, and a "--" that is a value ends nothing; one that is no value ends the
    // options.
    for (const auto& tokens : QStringList{"-F7/x", "-o -- -7 /x"}) {
        expect(qPrintable(QStringLiteral("refused as getopt reads it: %1").arg(tokens)),
               session_args_recording_extra_error(tokens, false) == SessionArgsError::CallRecordingOption);
    }
    for (const auto& tokens : QStringList{"-o x -- -7 /x", "-o -- -- -7 /x"}) {
        expect(qPrintable(QStringLiteral("kept as getopt reads it: %1").arg(tokens)),
               session_args_recording_extra_error(tokens, true) == SessionArgsError::None);
    }

    // With no storage for call recordings, an extra -P would record outside it; nothing else is refused for that.
    expect("-P with no storage", session_args_recording_extra_error(QStringLiteral("-Z -P"), false, true)
                                     == SessionArgsError::CallRecordingNoStorage);
    expect("-P as a value is not",
           session_args_recording_extra_error(QStringLiteral("-c -P"), false, true) == SessionArgsError::None);
    expect("no -P, nothing refused",
           session_args_recording_extra_error(QStringLiteral("-Z"), true, true) == SessionArgsError::None);

    auto sys = usb_system();
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    sys["extraArgs"] = QStringLiteral("-P");
    prefs.recordingUnavailable = true;
    expect("an extra -P with no storage",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::CallRecordingNoStorage);
    QString noStorage;
    prefs.extraArgs = QStringLiteral("-P");
    expect("in a scan list too",
           dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &noStorage).isEmpty()
               && noStorage == dsd_qt::session_args_error_text(SessionArgsError::CallRecordingNoStorage));
    prefs.extraArgs.clear();
    prefs.recordingUnavailable = false;
    expect("a validation build asks no storage", !session_args_build(sys, prefs, &error).isEmpty());
    sys["extraArgs"] = QStringLiteral("-7 /x");
    expect("a system's own extra options",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::CallRecordingOption);
    sys.remove("extraArgs");
    prefs.extraArgs = QStringLiteral("--wav-journal=/x");
    expect("the app-wide extra options",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::CallRecordingOption);
    prefs.extraArgs = QStringLiteral("-w out.wav");
    prefs.recordCalls = true;
    expect("-w beside Record calls",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::CallRecordingStaticWav);
    QString scanError;
    expect("a scan list's extra options",
           dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError).isEmpty()
               && scanError == dsd_qt::session_args_error_text(SessionArgsError::CallRecordingStaticWav));
    prefs.extraArgs = QStringLiteral("--rdio-api-delete-after-upload");
    expect("delete after upload in a scan list",
           dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError).isEmpty()
               && scanError == dsd_qt::session_args_error_text(SessionArgsError::CallRecordingOption));

    dsd_qt::AppPrefs appPrefs;
    appPrefs.setExtraArgs(QStringLiteral("-w out.wav"));
    appPrefs.setRecordCalls(true);
    const dsd_qt::SessionArgsBuilder builder(&appPrefs);
    const auto result = builder.build(usb_system());
    expect("the builder names the refusal for the start screen",
           !result.value("ok").toBool()
               && result.value("error").toString() == QStringLiteral("call-recording-static-wav")
               && result.value("errorText").toString()
                      == dsd_qt::session_args_error_text(SessionArgsError::CallRecordingStaticWav));
    appPrefs.setRecordCalls(false);
    expect("and lets it start once Record calls is off", builder.build(usb_system()).value("ok").toBool());
    appPrefs.setExtraArgs(QString());
}

/* On a desktop the window decides the display, the sound output and the settings file, and a session is one that listens:
 * extra options that say otherwise refuse the start, wherever they can be typed. Android's are as they were. */
void
test_desktop_window_refused_extras(void) {
    using dsd_qt::session_args_window_extra_error;
    for (const auto& tokens : QStringList{"-N",
                                          "-o null",
                                          "-onull",
                                          "-h",
                                          "-O",
                                          "-Z -N",
                                          "--frontend terminal",
                                          "--frontend=terminal",
                                          "--config",
                                          "--config /x.ini",
                                          "--config=/x.ini",
                                          "--no-config",
                                          "--profile home",
                                          "--strict-config",
                                          "--print-config",
                                          "--validate-config /x.ini",
                                          "--dump-config-template",
                                          "--list-profiles",
                                          "--interactive-setup",
                                          "--iq-info /x.iq",
                                          "--rtl-list",
                                          "--airspy-list",
                                          "--calc-lcn /x.txt",
                                          "--api 9911",
                                          "--api-bind=127.0.0.1",
                                          "--api-token x",
                                          "--strict-crc -N"}) {
        expect(qPrintable(QStringLiteral("window: refused: %1").arg(tokens)),
               session_args_window_extra_error(tokens) == SessionArgsError::WindowOption);
    }
    // Another option's value is no option, and what follows the end of the options is none either.
    for (const auto& tokens :
         QStringList{"", "-Z", "-i pulse", "--iq-replay /x.iq", "--strict-crc", "--calc-step 12500", "-c -N",
                     "--rdio-api-key -o", "--frame-log -h", "--configx", "-Z -- -N"}) {
        expect(qPrintable(QStringLiteral("window: kept: %1").arg(tokens)),
               session_args_window_extra_error(tokens) == SessionArgsError::None);
    }

    auto sys = usb_system();
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    QString scanError;
    prefs.extraArgs = QStringLiteral("-N");
    expect("window: Android's are as they were", !session_args_build(sys, prefs, &error).isEmpty());
    prefs.desktopWindow = true;
    expect("window: the app-wide extra options",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::WindowOption);
    expect("window: a scan list's",
           dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError).isEmpty()
               && scanError == dsd_qt::session_args_error_text(SessionArgsError::WindowOption));
    prefs.extraArgs.clear();
    expect("window: a start without them", !session_args_build(sys, prefs, &error).isEmpty());
    sys["extraArgs"] = QStringLiteral("--frontend terminal");
    expect("window: a system's own",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::WindowOption);

    dsd_qt::AppPrefs appPrefs;
    const dsd_qt::SessionArgsBuilder builder(&appPrefs);
    expect("window: no desktop until the app says so", builder.build(sys).value("ok").toBool());
    dsd_qt::session_args_set_desktop_window(true);
    expect("window: the builder names the refusal",
           builder.build(sys).value("error").toString() == QStringLiteral("window-option"));
    dsd_qt::session_args_set_desktop_window(false);
}

/* Issue #756: Settings shuts the analog pause hold row only when the extra options set the hold as the decoder reads
 * them: wherever a long option stands, in either form, but never as another option's value or after a "--" that is no
 * value. Read by name alone, those two set nothing the decoder takes, and Record calls on then sent no hold. */
void
test_extra_sets_pause_hold(void) {
    using dsd_qt::session_args_extra_sets_pause_hold;
    for (const auto& tokens : QStringList{
             "--analog-record-max-gap-ms 7000",
             "--analog-record-max-gap-ms=7000",
             "-Z --analog-record-max-gap-ms 7500",
             // A value-taking option before it, with its value: the hold is the next option.
             "--api-token secret --analog-record-max-gap-ms 7000",
             "--api-token=secret --analog-record-max-gap-ms 7000",
             // The long options come out first, a short option's value position included, as the decoder takes them.
             "-c --analog-record-max-gap-ms 7000",
             "--analog-record-max-gap-ms 7000 -- -Z",
         }) {
        expect(qPrintable(QStringLiteral("sets the hold: %1").arg(tokens)), session_args_extra_sets_pause_hold(tokens));
    }
    for (const auto& tokens : QStringList{
             "",
             "-Z",
             "-- --analog-record-max-gap-ms 7000",
             "-Z -- --analog-record-max-gap-ms=7000",
             "--api-token --analog-record-max-gap-ms",
             "-Z --api-token --analog-record-max-gap-ms 7000",
             "--frame-log --analog-record-max-gap-ms=7000",
             "--analog-record-max-gap-msx 1",
             "--analog-record-max-gap 7000",
         }) {
        expect(qPrintable(QStringLiteral("sets no hold: %1").arg(tokens)), !session_args_extra_sets_pause_hold(tokens));
    }

    // Settings reads it from the builder, off the app-wide extra options every session starts with, and follows them.
    expect("no preferences, no hold", !dsd_qt::SessionArgsBuilder(nullptr).extraArgsSetPauseHold());
    dsd_qt::AppPrefs appPrefs;
    const dsd_qt::SessionArgsBuilder builder(&appPrefs);
    int changes = 0;
    QObject::connect(&builder, &dsd_qt::SessionArgsBuilder::extraArgsSetPauseHoldChanged, [&changes] { changes++; });
    appPrefs.setExtraArgs(QStringLiteral("--analog-record-max-gap-ms=7000"));
    expect("the builder reads a hold", builder.extraArgsSetPauseHold() && changes == 1);
    appPrefs.setExtraArgs(QStringLiteral("-- --analog-record-max-gap-ms 7000"));
    expect("the builder reads no hold after --", !builder.extraArgsSetPauseHold() && changes == 2);
    appPrefs.setExtraArgs(QString());
    expect("QML reads it as a property",
           dsd_qt::SessionArgsBuilder::staticMetaObject
               .property(dsd_qt::SessionArgsBuilder::staticMetaObject.indexOfProperty("extraArgsSetPauseHold"))
               .hasNotifySignal());
}

/* Issue #668: the NFM pre-roll row is shut by the same reading as the pause hold row: the long option wherever it
 * stands, in either form, never as another option's value or after a "--" that is no value. */
void
test_extra_sets_preroll(void) {
    using dsd_qt::session_args_extra_sets_preroll;
    for (const auto& tokens : QStringList{
             "--analog-record-preroll-ms 700",
             "--analog-record-preroll-ms=700",
             "-Z --analog-record-preroll-ms 0",
             "--api-token secret --analog-record-preroll-ms 700",
             "-c --analog-record-preroll-ms 700",
             "--analog-record-preroll-ms 700 -- -Z",
         }) {
        expect(qPrintable(QStringLiteral("sets the pre-roll: %1").arg(tokens)),
               session_args_extra_sets_preroll(tokens));
    }
    for (const auto& tokens : QStringList{
             "",
             "-Z",
             "-- --analog-record-preroll-ms 700",
             "--api-token --analog-record-preroll-ms",
             "--frame-log --analog-record-preroll-ms=700",
             "--analog-record-preroll-msx 1",
             "--analog-record-preroll 700",
             "--analog-record-max-gap-ms 700",
         }) {
        expect(qPrintable(QStringLiteral("sets no pre-roll: %1").arg(tokens)),
               !session_args_extra_sets_preroll(tokens));
    }
    expect("the pre-roll does not shut the pause hold row",
           !dsd_qt::session_args_extra_sets_pause_hold(QStringLiteral("--analog-record-preroll-ms 700")));

    expect("no preferences, no pre-roll", !dsd_qt::SessionArgsBuilder(nullptr).extraArgsSetPreroll());
    dsd_qt::AppPrefs appPrefs;
    const dsd_qt::SessionArgsBuilder builder(&appPrefs);
    int changes = 0;
    QObject::connect(&builder, &dsd_qt::SessionArgsBuilder::extraArgsSetPrerollChanged, [&changes] { changes++; });
    appPrefs.setExtraArgs(QStringLiteral("--analog-record-preroll-ms=700"));
    expect("the builder reads a pre-roll",
           builder.extraArgsSetPreroll() && !builder.extraArgsSetPauseHold() && changes == 1);
    appPrefs.setExtraArgs(QStringLiteral("-- --analog-record-preroll-ms 700"));
    expect("the builder reads no pre-roll after --", !builder.extraArgsSetPreroll() && changes == 2);
    appPrefs.setExtraArgs(QString());
    expect("QML reads it as a property",
           dsd_qt::SessionArgsBuilder::staticMetaObject
               .property(dsd_qt::SessionArgsBuilder::staticMetaObject.indexOfProperty("extraArgsSetPreroll"))
               .hasNotifySignal());
}

/* Issue #708: a start asks the call recording store for the session's folder before the host starts, names it in the
 * argv, and frees it when the start did not happen. The caller says what the start is: a saved system has its own
 * folder; Explore and Signal search share one, whatever uid the map carries (an edited Explore start can carry the
 * uid of the saved system it was copied from). An invalid system asks for nothing. */
void
test_recording_sessions(void) {
    class Sessions : public dsd_qt::RecordingSessions {
      public:
        QStringList calls;
        QString folder = QStringLiteral("/recordings/folder");

        QString
        beginSession(const QString& kind, const QString& uid, const QString& name) override {
            calls.append(QStringLiteral("begin %1 %2 %3").arg(kind, uid, name));
            return folder;
        }

        void
        holdInput(const QString& path) override {
            calls.append(QStringLiteral("hold ") + path);
        }

        void
        endSession() override {
            calls.append(QStringLiteral("end"));
        }
    } sessions;

    class Host : public dsd_qt::DecoderHost {
      public:
        QStringList* calls = nullptr;
        QStringList received;
        bool accept = true;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList& args) override {
            received = args;
            calls->append(QStringLiteral("start"));
            return accept;
        }

        void
        noteStartAttempt(const QString& sourceType) override {
            calls->append(QStringLiteral("note ") + sourceType);
        }

        void
        stop() override {}
    } host;

    host.calls = &sessions.calls;
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setRecordingSessions(&sessions);
    auto sys = usb_system();
    sys["uid"] = QStringLiteral("sys-1");
    sys["name"] = QStringLiteral("County");
    expect("a saved system starts", builder.start(sys, &host, QStringLiteral("saved")).value("started").toBool());
    expect("its folder is asked for before the host starts",
           sessions.calls
               == QStringList(
                   {QStringLiteral("begin saved sys-1 County"), QStringLiteral("note usb"), QStringLiteral("start")}));
    const qsizetype folderAt = host.received.indexOf(QStringLiteral("-7"));
    const qsizetype journalAt = host.received.indexOf(QStringLiteral("--wav-journal"));
    expect("the session records into that folder",
           folderAt >= 0 && host.received.value(folderAt + 1) == QStringLiteral("/recordings/folder"));
    expect("and journals there",
           journalAt >= 0
               && host.received.value(journalAt + 1) == QStringLiteral("/recordings/folder/recordings.jsonl"));

    sessions.calls.clear();
    (void)builder.start(sys, &host, QStringLiteral("search"));
    expect("a signal search records into Explore",
           sessions.calls.value(0) == QStringLiteral("begin explore sys-1 County"));
    sessions.calls.clear();
    (void)builder.start(sys, &host, QStringLiteral("explore"));
    expect("so does an Explore start carrying a saved system's uid",
           sessions.calls.value(0) == QStringLiteral("begin explore sys-1 County"));
    sessions.calls.clear();
    sys.remove("uid");
    (void)builder.start(sys, &host, QStringLiteral("saved"));
    expect("and a map no one saved", sessions.calls.value(0).startsWith(QStringLiteral("begin explore ")));

    sessions.calls.clear();
    sessions.folder.clear();
    expect("with no storage to record to",
           builder.start(sys, &host, QStringLiteral("explore")).value("started").toBool());
    expect("the session still starts, recording nothing",
           !host.received.contains(QStringLiteral("-7")) && !host.received.contains(QStringLiteral("--wav-journal"))
               && !host.received.contains(QStringLiteral("-P")));
    sessions.folder = QStringLiteral("/recordings/folder");

    sessions.calls.clear();
    host.accept = false;
    expect("a refused start", !builder.start(sys, &host, QStringLiteral("explore")).value("started").toBool());
    expect("frees the folder", sessions.calls.size() == 4 && sessions.calls.value(3) == QStringLiteral("end"));

    // A replay's file is held before anything else, so a limit on recordings cannot take it as the session starts.
    sessions.calls.clear();
    host.accept = true;
    const QVariantMap replay{
        {"uid", "sys-2"}, {"name", "Replay"}, {"sourceType", "file"}, {"filePath", "/calls/a.wav"}};
    expect("a replay starts", builder.start(replay, &host, QStringLiteral("saved")).value("started").toBool());
    expect("its file is held first", sessions.calls.value(0) == QStringLiteral("hold /calls/a.wav")
                                         && sessions.calls.value(1) == QStringLiteral("begin saved sys-2 Replay"));

    sessions.calls.clear();
    sys["freqMhz"] = QStringLiteral("not a frequency");
    (void)builder.start(sys, &host, QStringLiteral("explore"));
    expect("an invalid system asks for nothing", sessions.calls.isEmpty());

    // No storage: an extra -P would record outside it, so the start is refused and frees what it asked for.
    sessions.calls.clear();
    sessions.folder.clear();
    sys["freqMhz"] = QStringLiteral("851.375");
    sys["extraArgs"] = QStringLiteral("-P");
    host.accept = true;
    const auto noStorage = builder.start(sys, &host, QStringLiteral("explore"));
    expect("an extra -P with no storage refuses the start",
           noStorage.value("error").toString() == QStringLiteral("call-recording-option")
               && noStorage.value("errorText").toString()
                      == dsd_qt::session_args_error_text(SessionArgsError::CallRecordingNoStorage)
               && !noStorage.value("started").toBool());
    expect("and frees the session it began",
           sessions.calls.size() == 2 && sessions.calls.value(1) == QStringLiteral("end"));
    expect("and notes no start attempt: the device was never asked",
           !sessions.calls.contains(QStringLiteral("note usb")));
    sessions.folder = QStringLiteral("/recordings/folder");

    sessions.calls.clear();
    sys["extraArgs"] = QStringLiteral("-7 /elsewhere");
    const auto refused = builder.start(sys, &host, QStringLiteral("explore"));
    expect("extra options naming the folder refuse the start, asking for nothing",
           refused.value("error").toString() == QStringLiteral("call-recording-option")
               && !refused.value("started").toBool() && sessions.calls.isEmpty());
}

/* #786: a roam's start carries the stop generation it expects to the host, and says when a user stop superseded it;
 * a start with none goes through start() as before. The base host has no roaming: its defaults are start() and stop(),
 * reads of 0, and a start it accepted runs. */
void
test_stop_expectation(void) {
    class Host : public dsd_qt::DecoderHost {
      public:
        QStringList calls;
        qint64 generation = 4;
        qint64 epoch = 2;
        bool superseded = false;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList&) override {
            calls.append(QStringLiteral("start"));
            return true;
        }

        void
        stop() override {
            calls.append(QStringLiteral("stop"));
        }
    } plain;

    class RoamingHost : public Host {
      public:
        bool
        startWithStopExpectation(const QStringList&, qint64 expected, qint64 expectedEpoch) override {
            calls.append(QStringLiteral("expect %1 %2").arg(expected).arg(expectedEpoch));
            superseded = expected != generation || expectedEpoch != epoch;
            return !superseded;
        }

        bool
        startSuperseded() const override {
            return superseded;
        }
    } roaming;

    dsd_qt::SessionArgsBuilder builder(nullptr);
    const auto sys = usb_system();
    const QVariantMap manual = builder.start(sys, &roaming, QStringLiteral("saved"));
    expect("a start with no expectation goes through start()",
           manual.value("started").toBool() && roaming.calls == QStringList{QStringLiteral("start")});
    expect("and its result says nothing of a supersede", !manual.contains(QStringLiteral("superseded")));

    roaming.calls.clear();
    const QVariantMap held = builder.start(sys, &roaming, QStringLiteral("saved"), 4, 2);
    expect("a roam's start carries its expectations",
           held.value("started").toBool() && roaming.calls == QStringList{QStringLiteral("expect 4 2")});
    expect("and was not superseded", held.contains(QStringLiteral("superseded")) && !held.value("superseded").toBool());

    roaming.calls.clear();
    roaming.generation = 5;
    const QVariantMap stopped = builder.start(sys, &roaming, QStringLiteral("saved"), 4, 2);
    expect("a start a user stop superseded is refused, and says so",
           !stopped.value("started").toBool() && stopped.value("superseded").toBool());
    expect("as no build error", stopped.value("ok").toBool() && stopped.value("error").toString().isEmpty());
    roaming.generation = 4;
    roaming.epoch = 3;
    const QVariantMap hidden = builder.start(sys, &roaming, QStringLiteral("saved"), 4, 2);
    expect("so is one leaving the foreground superseded",
           !hidden.value("started").toBool() && hidden.value("superseded").toBool() && hidden.value("ok").toBool());
    roaming.generation = 5;
    roaming.epoch = 2;

    const QVariantMap invalid = builder.start(QVariantMap{{QStringLiteral("sourceType"), QStringLiteral("usb")},
                                                          {QStringLiteral("freqMhz"), QStringLiteral("nope")}},
                                              &roaming, QStringLiteral("saved"), 5, 2);
    expect("a start the build refused is no supersede",
           !invalid.value("started").toBool() && !invalid.value("superseded").toBool());

    for (const auto& [generation, epoch] : {std::pair<qint64, qint64>{-1, 2}, std::pair<qint64, qint64>{5, -1}}) {
        roaming.calls.clear();
        const QVariantMap unread = builder.start(sys, &roaming, QStringLiteral("saved"), generation, epoch);
        expect("a negative expectation is a failed read, refused before the host is asked",
               !unread.value("started").toBool() && !unread.value("ok").toBool() && roaming.calls.isEmpty());
        expect("with its own error, and no supersede",
               unread.value("error").toString() == QStringLiteral("stop-generation")
                   && unread.value("errorText").toString() == dsd_qt::DecoderHost::stopGenerationUnreadableText()
                   && !unread.value("superseded").toBool());
    }

    plain.calls.clear();
    expect("the base host refuses a negative expectation", !plain.startWithStopExpectation({}, -1, 0)
                                                               && !plain.startWithStopExpectation({}, 0, -1)
                                                               && plain.calls.isEmpty());
    expect("the base host starts a roam's start through start()",
           builder.start(sys, &plain, QStringLiteral("saved"), 0, 0).value("started").toBool()
               && plain.calls == QStringList{QStringLiteral("start")});
    plain.stopForSwitch();
    expect("and stops for a switch through stop()", plain.calls.value(1) == QStringLiteral("stop"));
    expect("its reads are 0, and nothing superseded", plain.userStopGeneration() == 0 && plain.foregroundEpoch() == 0
                                                          && !plain.startSuperseded()
                                                          && !plain.property("startSuperseded").toBool());
    expect("and a start it accepted runs: a retirement never wins", !plain.retireRoamAttempt());
    expect("QML can start with no expectation",
           dsd_qt::SessionArgsBuilder::staticMetaObject.indexOfMethod("start(QVariantMap,dsd_qt::DecoderHost*,QString)")
               >= 0);
    expect("QML can pass the expectation", dsd_qt::SessionArgsBuilder::staticMetaObject.indexOfMethod(
                                               "start(QVariantMap,dsd_qt::DecoderHost*,QString,qint64,qint64)")
                                               >= 0);
}

/* The QML-facing builder reads the preference from the live AppPrefs, as a start does. */
void
test_relaxed_crc_app_preference(void) {
    class Host : public dsd_qt::DecoderHost {
      public:
        QStringList received;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList& args) override {
            received = args;
            return true;
        }

        void
        stop() override {}
    } host;

    dsd_qt::AppPrefs prefs;
    expect("the preference is a property", prefs.setProperty("relaxedCrc", true));
    dsd_qt::SessionArgsBuilder builder(&prefs);
    auto sys = usb_system();
    expect("start succeeds", builder.start(sys, &host, QStringLiteral("saved")).value("started").toBool());
    expect("a started system gets -F", host.received.count("-F") == 1);
    sys["extraArgs"] = "--strict-crc";
    expect("start with --strict-crc", builder.start(sys, &host, QStringLiteral("saved")).value("started").toBool());
    expect("the system's --strict-crc wins at start", !host.received.contains("-F"));
    {
        dsd_qt::AppPrefs reopened;
        expect("the preference survives a restart", reopened.property("relaxedCrc").toBool());
    }
    expect("the preference turns off", prefs.setProperty("relaxedCrc", false));
    sys.remove("extraArgs");
    expect("start without the preference",
           builder.start(sys, &host, QStringLiteral("saved")).value("started").toBool());
    expect("off starts without -F", !host.received.contains("-F"));
}

void
test_hangtime(void) {
    auto sys = usb_system();
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    auto args = session_args_build(sys, prefs, &error);
    expect("default hang time", args.count("-t") == 1 && args.value(args.indexOf("-t") + 1) == "2.0");
    prefs.hangtimeSec = 3.5;
    args = session_args_build(sys, prefs, &error);
    expect("preference hang time", args.value(args.indexOf("-t") + 1) == "3.5");
    sys["hangtime"] = "1.5";
    sys["extraArgs"] = "-t 9 -F";
    prefs.extraArgs = "-t 8";
    args = session_args_build(sys, prefs, &error);
    expect("system override precedes extras",
           error == SessionArgsError::None && args.count("-t") == 3
               && args.mid(args.indexOf("-t")) == QStringList({"-t", "1.5", "-t", "9", "-F", "-t", "8"}));
    dsd_qt::SessionArgsBuilder builder(nullptr);
    for (const auto& value : QStringList{"abc", "-1", "45", "nan", "inf"}) {
        sys["hangtime"] = value;
        expect("invalid hang time refuses argv",
               session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::Hangtime);
        const auto result = builder.build(sys);
        expect("hang time has its own validation category",
               !result.value("ok").toBool() && result.value("error") == "hangtime"
                   && result.value("errorText") == "Enter hang time in seconds from 0 to 30.");
    }
    for (const auto& value : QStringList{"0", "30", " 2.5 "}) {
        sys["hangtime"] = value;
        expect("boundary hang times accepted", !session_args_build(sys, prefs, &error).isEmpty());
    }
    sys["hangtime"] = "";
    prefs.hangtimeSec = std::numeric_limits<double>::quiet_NaN();
    expect("nonfinite preference refuses argv",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::Hangtime);
}

void
test_freq_validation(void) {
    expect("plain MHz parses", session_args_freq_valid(QStringLiteral("851.375")));
    expect("surrounding whitespace is tolerated", session_args_freq_valid(QStringLiteral(" 851.375 ")));
    expect("trailing junk is refused", !session_args_freq_valid(QStringLiteral("851.375M")));
    expect("zero is refused", !session_args_freq_valid(QStringLiteral("0")));
    expect("negative is refused", !session_args_freq_valid(QStringLiteral("-851")));
    expect("empty is refused", !session_args_freq_valid(QString()));
    expect("highest tunable frequency is accepted", session_args_freq_valid(QStringLiteral("4294.967295")));
    expect("lowest tunable frequency is accepted", session_args_freq_valid(QStringLiteral("0.000001")));
    expect("one hertz past the ceiling is refused", !session_args_freq_valid(QStringLiteral("4294.967296")));
    expect("far above the ceiling is refused", !session_args_freq_valid(QStringLiteral("5000")));
    expect("a value rounding to 0 Hz is refused", !session_args_freq_valid(QStringLiteral("0.0000001")));
    expect("infinity is refused", !session_args_freq_valid(QStringLiteral("inf")));
    /* Same exact rounding as the runtime's "<text>M" spec parse (dsd_parse_freq_hz). */
    expect("7-decimal text rounding above the ceiling is refused",
           !session_args_freq_valid(QStringLiteral("4294.9672955")));
    expect("7-decimal text rounding to the ceiling is accepted",
           session_args_freq_valid(QStringLiteral("4294.9672954")));
    expect("6-decimal ceiling is accepted", session_args_freq_valid(QStringLiteral("4294.967295")));
    expect("half a hertz rounds up to 1 Hz and is accepted", session_args_freq_valid(QStringLiteral("0.0000005")));
    expect("under half a hertz rounds to 0 and is refused", !session_args_freq_valid(QStringLiteral("0.0000004")));

    SessionArgsError error = SessionArgsError::None;
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("freqMhz"), QStringLiteral("garbage"));
    expect("bad frequency refuses the build",
           session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::Frequency);

    dsd_qt::SessionArgsBuilder builder(nullptr);
    sys.insert(QStringLiteral("freqMhz"), QStringLiteral("5000"));
    const auto result = builder.build(sys);
    expect("out-of-range frequency error names the range",
           !result.value("ok").toBool() && result.value("error") == "frequency"
               && result.value("errorText") == "Enter a frequency from 0.000001 to 4294.967295 MHz");
}

/*
 * An explore session is an ordinary session over a map that was never saved, so
 * the only thing keeping it honest is the shape of that map. Two properties are
 * load-bearing and neither is visible anywhere else: no -T, because a trunker
 * would take the tuner straight back from the user who came here to drive it,
 * and no decode flag, because the point is to hear whatever it lands on.
 */
/*
 * A USB dongle chosen by serial: the spec names it in the explicit `serial=` form (so "1090" is never read as an
 * index), the value as stored, case and inner spaces kept; none keeps `rtl:0`. A serial no spec can carry is refused
 * with a reason, whatever saved it: a map from an import or a restored backup never passed the editor's check, and a
 * ':' would otherwise split the spec into fields of its own, a trimmed " A" open the dongle named "A".
 */
void
test_rtl_serial(void) {
    SessionArgsError error = SessionArgsError::None;
    QVariantMap sys = usb_system();
    expect("no serial opens the first device", input_spec(session_args_build(sys, SessionArgPrefs(), &error))
                                                   == QStringLiteral("rtl:0:851.375M:30:0:48:0:2"));
    sys.insert(QStringLiteral("rtlSerial"), QString());
    expect("an empty serial opens the first device", input_spec(session_args_build(sys, SessionArgPrefs(), &error))
                                                         == QStringLiteral("rtl:0:851.375M:30:0:48:0:2"));

    const struct {
        const char* serial;
        const char* spec;
    } named[] = {
        {"00000001", "rtl:serial=00000001:851.375M:30:0:48:0:2"},
        {"1090", "rtl:serial=1090:851.375M:30:0:48:0:2"},
        {"AbC 1", "rtl:serial=AbC 1:851.375M:30:0:48:0:2"},
        {"serial=x", "rtl:serial=serial=x:851.375M:30:0:48:0:2"},
    };

    for (const auto& c : named) {
        sys.insert(QStringLiteral("rtlSerial"), QString::fromLatin1(c.serial));
        const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
        if (error != SessionArgsError::None || input_spec(args) != QLatin1String(c.spec)) {
            DSD_FPRINTF(stderr, "FAIL: serial '%s' gave '%s'\n", c.serial, qPrintable(input_spec(args)));
            g_failures++;
        }
    }
    sys.insert(QStringLiteral("rtlSerial"), QStringLiteral("00000001"));
    sys.insert(QStringLiteral("biasTee"), 1);
    expect("the bias token still ends a serial's spec",
           input_spec(session_args_build(sys, SessionArgPrefs(), &error))
               == QStringLiteral("rtl:serial=00000001:851.375M:30:0:48:0:2:bias"));
    sys.remove(QStringLiteral("biasTee"));

    const QString refused[] = {
        QStringLiteral("A:B"),
        QStringLiteral(" A"),
        QStringLiteral("A "),
        QStringLiteral("say \"hi\""),
        QStringLiteral("tab\there"),
        QStringLiteral("caf\u00e9"),
        QString(QStringLiteral("A")) + QChar(u'\0') + QStringLiteral("B"),
        QString(128, QLatin1Char('x')),
    };
    for (const QString& serial : refused) {
        sys.insert(QStringLiteral("rtlSerial"), serial);
        const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
        if (!args.isEmpty() || error != SessionArgsError::RtlSerial) {
            DSD_FPRINTF(stderr, "FAIL: serial '%s' (%d chars) was not refused\n", qPrintable(serial),
                        static_cast<int>(serial.size()));
            g_failures++;
        }
    }
    expect("the refusal says what a serial may hold",
           dsd_qt::session_args_error_text(SessionArgsError::RtlSerial).contains(QStringLiteral("RTL-SDR serial")));
    /* The start check QML reads names the serial, not the decryption configuration every unnamed error once fell to. */
    {
        dsd_qt::AppPrefs appPrefs;
        const dsd_qt::SessionArgsBuilder builder(&appPrefs);
        QVariantMap bad = usb_system();
        bad.insert(QStringLiteral("rtlSerial"), QStringLiteral("A:B"));
        const QVariantMap result = builder.build(bad);
        expect("the start check refuses an RTL-SDR serial as one",
               !result.value(QStringLiteral("ok")).toBool()
                   && result.value(QStringLiteral("error")).toString() == QStringLiteral("rtl-serial")
                   && result.value(QStringLiteral("errorText")).toString()
                          == dsd_qt::session_args_error_text(SessionArgsError::RtlSerial));
    }
    sys.insert(QStringLiteral("rtlSerial"), QString(127, QLatin1Char('x')));
    expect("127 characters fit",
           !session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);

    /* Only a USB dongle opens by it: rtl_tcp and an Airspy keep their own specs, whatever the map still holds. */
    sys.insert(QStringLiteral("rtlSerial"), QStringLiteral("A:B"));
    sys.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
    sys.insert(QStringLiteral("host"), QStringLiteral("10.0.2.2"));
    sys.insert(QStringLiteral("port"), 1234);
    expect("rtl_tcp ignores an RTL-SDR serial", input_spec(session_args_build(sys, SessionArgPrefs(), &error))
                                                    == QStringLiteral("rtltcp:10.0.2.2:1234:851.375M:30:0:48:0:2"));

    /* A scan list's tuner carries it to the session, and an invalid one refuses the scan with the same reason. */
    QVariantMap list{{"sourceType", "usb"}, {"rtlSerial", "00000003"}};
    QString scanError;
    const QStringList scan =
        dsd_qt::session_args_scan_build_lists(list, "851.375", {"/a.csv"}, SessionArgPrefs(), &scanError);
    expect("a scan list opens its dongle by serial",
           scanError.isEmpty() && input_spec(scan).startsWith(QStringLiteral("rtl:serial=00000003:851.375M:")));
    list.insert("rtlSerial", "00000003 ");
    expect("a scan list with a serial no spec can carry is refused",
           dsd_qt::session_args_scan_build_lists(list, "851.375", {"/a.csv"}, SessionArgPrefs(), &scanError).isEmpty()
               && scanError == dsd_qt::session_args_error_text(SessionArgsError::RtlSerial));
}

void
test_explore_system(void) {
    QVariantMap sys;
    sys.insert(QStringLiteral("name"), QStringLiteral("Exploring"));
    sys.insert(QStringLiteral("sourceType"), QStringLiteral("usb"));
    sys.insert(QStringLiteral("host"), QString());
    sys.insert(QStringLiteral("port"), 0);
    sys.insert(QStringLiteral("freqMhz"), QStringLiteral("855.0000"));
    sys.insert(QStringLiteral("decodeFlag"), QString());
    sys.insert(QStringLiteral("trunking"), false);

    SessionArgsError error = SessionArgsError::None;
    const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
    expect("an explore map builds", error == SessionArgsError::None);
    expect("explore tunes where it was told", input_spec(args) == QStringLiteral("rtl:0:855.0000M:30:0:48:0:2"));
    expect("explore never follows calls across channels", !args.contains(QStringLiteral("-T")));
    expect("explore leaves the decoder to work it out", !args.contains(QStringLiteral("-f1"))
                                                            && !args.contains(QStringLiteral("-fs"))
                                                            && !args.contains(QStringLiteral("-ft")));

    // Over rtl_tcp it is the same session with a different front end. The host
    // lands in the ':'-delimited spec verbatim, so stray whitespace from the
    // soft keyboard or a paste must be trimmed here — "10.0.2.2 " resolves to
    // nothing and the start fails with an opaque input error.
    sys.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
    sys.insert(QStringLiteral("host"), QStringLiteral("10.0.2.2  "));
    sys.insert(QStringLiteral("port"), 1234);
    const QStringList remote = session_args_build(sys, SessionArgPrefs(), &error);
    expect("explore builds over rtl_tcp", error == SessionArgsError::None);
    expect("explore reaches the remote tuner, host trimmed",
           input_spec(remote) == QStringLiteral("rtltcp:10.0.2.2:1234:855.0000M:30:0:48:0:2"));

    // A frequency that never made it into the prefs must be refused here, the
    // same as a saved system's would be, rather than starting a mistuned session.
    sys.insert(QStringLiteral("freqMhz"), QString());
    expect("an explore map with no frequency is refused",
           session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::Frequency);
}

/*
 * Issue #525: the NFM chip (-fA, the analog monitor) sits in the shared decode catalog, so the setup wizard and a
 * saved system can carry it, not only the Radio sheet. It has to reach the session as the bare -fA, on a local dongle
 * and over rtl_tcp, with no trunking flag: the monitor follows no control channel.
 */
void
test_nfm_system(void) {
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fA"));
    SessionArgsError error = SessionArgsError::None;
    const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
    expect("an NFM system builds", error == SessionArgsError::None);
    expect("the NFM chip reaches the session as -fA", args.count(QStringLiteral("-fA")) == 1);
    expect("an NFM system follows no calls", !args.contains(QStringLiteral("-T")));
    expect("an NFM system names no digital decoder", !args.contains(QStringLiteral("-fa"))
                                                         && !args.contains(QStringLiteral("-ft"))
                                                         && !args.contains(QStringLiteral("-fs")));
    expect("an NFM system tunes where it was told, its spec's squelch field unset",
           input_spec(args) == QStringLiteral("rtl:0:851.375M:30:0:48:0:2"));
    expect("and it carries the app's default for the decoder to run (issue #899)",
           squelch_default_arg(args) == QStringLiteral("noise+10"));

    sys.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
    sys.insert(QStringLiteral("host"), QStringLiteral("10.0.2.2"));
    sys.insert(QStringLiteral("port"), 1234);
    const QStringList remote = session_args_build(sys, SessionArgPrefs(), &error);
    expect("an NFM system builds over rtl_tcp", error == SessionArgsError::None);
    expect("NFM over rtl_tcp is still -fA",
           remote.count(QStringLiteral("-fA")) == 1 && !remote.contains(QStringLiteral("-T")));
    expect("NFM over rtl_tcp reaches the remote tuner",
           input_spec(remote) == QStringLiteral("rtltcp:10.0.2.2:1234:851.375M:30:0:48:0:2")
               && squelch_default_arg(remote) == QStringLiteral("noise+10"));
}

/*
 * Issue #524: the AM chip (-fM) demodulates from the radio's I/Q. A system on a radio source reaches the session with
 * it; one on a network or file source, which the wizard no longer saves but an older save may hold, fails with its own
 * reason instead of reaching the engine, which would refuse -fM on audio that arrives demodulated.
 */
void
test_am_system(void) {
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fM"));
    SessionArgsError error = SessionArgsError::None;
    const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
    expect("an AM system builds on a USB dongle", error == SessionArgsError::None);
    expect("the AM chip reaches the session as -fM", args.count(QStringLiteral("-fM")) == 1);
    expect("an AM system follows no calls", !args.contains(QStringLiteral("-T")));

    for (const char* source : {"tcp", "udp", "file"}) {
        QVariantMap pcm = sys;
        pcm.insert(QStringLiteral("sourceType"), QString::fromLatin1(source));
        pcm.insert(QStringLiteral("host"), QStringLiteral("127.0.0.1"));
        pcm.insert(QStringLiteral("port"), 7355);
        pcm.insert(QStringLiteral("path"), QStringLiteral("/tmp/capture.wav"));
        error = SessionArgsError::None;
        expect("an AM system on a network or file source is refused",
               session_args_build(pcm, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::AmNeedsRadio);
    }
    expect("the refusal says why",
           session_args_error_text(SessionArgsError::AmNeedsRadio).contains(QStringLiteral("AM needs a radio source")));

    /* Among other tokens, as an import could save it; and a flag that merely contains the letters is not AM. */
    QVariantMap composite = sys;
    composite.insert(QStringLiteral("sourceType"), QStringLiteral("tcp"));
    composite.insert(QStringLiteral("host"), QStringLiteral("127.0.0.1"));
    composite.insert(QStringLiteral("port"), 7355);
    composite.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fM -Y"));
    expect("a composite AM flag is refused off a radio",
           session_args_build(composite, SessionArgPrefs(), &error).isEmpty()
               && error == SessionArgsError::AmNeedsRadio);
    composite.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fA"));
    error = SessionArgsError::None;
    expect("NFM still builds on TCP audio",
           !session_args_build(composite, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);

    /* TETRA (-fT) reads its symbols from a radio's I/Q, or from a symbol capture file of them: on network audio or an
       audio file it is refused here, as the engine refuses it, with its own reason. */
    QVariantMap tetra = usb_system();
    tetra.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fT"));
    error = SessionArgsError::None;
    expect("a TETRA system builds on a USB dongle",
           !session_args_build(tetra, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);
    /* With no bandwidth of its own a TETRA system takes 72 kHz, the rate -fT takes: TETRA runs only at a multiple of
       18 kHz, and the app-wide default is 48. An own bandwidth TETRA cannot run at is refused (test_tetra_rate()). */
    expect("a TETRA system without its own bandwidth runs at 72 kHz",
           input_spec(session_args_build(tetra, SessionArgPrefs(), &error)).contains(QStringLiteral(":72:")));
    QVariantMap tetraOwnBw = tetra;
    tetraOwnBw.insert(QStringLiteral("bandwidthKhz"), 48);
    error = SessionArgsError::None;
    expect("a TETRA system's own 48 kHz bandwidth is refused",
           session_args_build(tetraOwnBw, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::TetraRate);
    QVariantMap dmrDefault = usb_system();
    dmrDefault.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fs"));
    expect("other modes keep the app-wide default bandwidth",
           input_spec(session_args_build(dmrDefault, SessionArgPrefs(), &error)).contains(QStringLiteral(":48:")));
    for (const char* source : {"tcp", "udp", "file"}) {
        QVariantMap pcm = tetra;
        pcm.insert(QStringLiteral("sourceType"), QString::fromLatin1(source));
        pcm.insert(QStringLiteral("host"), QStringLiteral("127.0.0.1"));
        pcm.insert(QStringLiteral("port"), 7355);
        pcm.insert(QStringLiteral("filePath"), QStringLiteral("/tmp/capture.wav"));
        error = SessionArgsError::None;
        expect("a TETRA system on network audio or an audio file is refused",
               session_args_build(pcm, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::TetraNeedsIq);
    }
    for (const char* capture : {"/tmp/tetra.bin", "/tmp/tetra.raw", "/tmp/tetra.sym"}) {
        QVariantMap symbols = tetra;
        symbols.insert(QStringLiteral("sourceType"), QStringLiteral("file"));
        symbols.insert(QStringLiteral("filePath"), QString::fromLatin1(capture));
        error = SessionArgsError::None;
        const QStringList args = session_args_build(symbols, SessionArgPrefs(), &error);
        expect("a TETRA system replays a symbol capture",
               !args.isEmpty() && error == SessionArgsError::None && input_spec(args) == QString::fromLatin1(capture));
    }
    /* Issue #806: an Airspy decodes TETRA too, so the refusal names every radio source, as the AM one does. */
    expect(
        "the TETRA refusal says why and names the radios TETRA runs on",
        session_args_error_text(SessionArgsError::TetraNeedsIq)
            == QStringLiteral("TETRA needs a radio source (USB dongle, Airspy or RTL-TCP), or a symbol capture (.bin) "
                              "file: network audio and audio files arrive already demodulated. Choose a radio source, "
                              "or another decode mode."));
    const dsd_qt::SessionArgsBuilder tetraBuilder(nullptr);
    QVariantMap tcpTetra = tetra;
    tcpTetra.insert(QStringLiteral("sourceType"), QStringLiteral("tcp"));
    tcpTetra.insert(QStringLiteral("host"), QStringLiteral("127.0.0.1"));
    tcpTetra.insert(QStringLiteral("port"), 7355);
    expect("the TETRA start refusal carries its category",
           tetraBuilder.build(tcpTetra).value(QStringLiteral("error")).toString() == QStringLiteral("tetra-needs-iq"));

    /* Issue #580: a restored backup leaves every replay system without its recording. Such a system is refused before
       it starts (never "-i" with an empty path), for that reason, ahead of what its decode mode needs of the file: a
       TETRA one must not be told to choose a radio. AM still needs a radio whatever the file. */
    for (const char* flag : {"", "-ft", "-fT"}) {
        for (const char* path : {"", "   "}) {
            QVariantMap replay;
            replay.insert(QStringLiteral("sourceType"), QStringLiteral("file"));
            replay.insert(QStringLiteral("filePath"), QString::fromLatin1(path));
            replay.insert(QStringLiteral("decodeFlag"), QString::fromLatin1(flag));
            error = SessionArgsError::None;
            expect(qPrintable(QStringLiteral("a file system without its recording is refused for that (%1)")
                                  .arg(QString::fromLatin1(flag))),
                   session_args_build(replay, SessionArgPrefs(), &error).isEmpty()
                       && error == SessionArgsError::RecordingMissing);
            expect("the missing-recording start refusal carries its category",
                   tetraBuilder.build(replay).value(QStringLiteral("error")).toString()
                       == QStringLiteral("recording-missing"));
        }
    }
    QVariantMap amReplay;
    amReplay.insert(QStringLiteral("sourceType"), QStringLiteral("file"));
    amReplay.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fM"));
    error = SessionArgsError::None;
    expect("AM on a file still needs a radio, recording or not",
           session_args_build(amReplay, SessionArgPrefs(), &error).isEmpty()
               && error == SessionArgsError::AmNeedsRadio);
    expect(
        "the missing-recording refusal says how to fix it",
        session_args_error_text(SessionArgsError::RecordingMissing)
            == QStringLiteral("This system's recording is missing. Edit the system and choose its recording again."));
}

/*
 * Issue #524: the engine holds the AM channel (the 6 kHz default) to the DSP bandwidth a USB or rtl_tcp spec carries
 * and refuses to start at 4 or 6 kHz, where no AM width fits. A system with that pair fails here with its own reason,
 * whether the bandwidth is its own or the app-wide default, and the wizard's gate says the same. A bandwidth the engine
 * does not run is its 48 kHz default, and a digital mode is not held. Issue #806: an Airspy runs at its DSP bandwidth
 * too (its capture rate stepped to it), so it is held the same way, at the bandwidth its spec carries (snapped as the
 * session snaps it), where it was let through to stream start before.
 */
void
test_am_bandwidth(void) {
    char fits[64];
    expect("the refusal lists the bandwidths the AM default fits",
           dsd_analog_width_fitting_rtl_bandwidths(DSD_ANALOG_AM_WIDTH_DEFAULT_HZ, fits, sizeof fits) == 0
               && session_args_error_text(SessionArgsError::AmBandwidth)
                      .contains(QStringLiteral("Set the bandwidth to %1 kHz").arg(QString::fromLatin1(fits))));

    for (const char* source : {"usb", "rtltcp"}) {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("sourceType"), QString::fromLatin1(source));
        sys.insert(QStringLiteral("host"), QStringLiteral("10.0.2.2"));
        sys.insert(QStringLiteral("port"), 1234);
        sys.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fM"));
        for (const int khz : {4, 6}) {
            sys.insert(QStringLiteral("bandwidthKhz"), khz);
            SessionArgsError error = SessionArgsError::None;
            expect("AM at a 4 or 6 kHz DSP bandwidth is refused",
                   session_args_build(sys, SessionArgPrefs(), &error).isEmpty()
                       && error == SessionArgsError::AmBandwidth);
            expect("the gate refuses it too",
                   !dsd_qt::session_args_am_fits_bandwidth(QString::fromLatin1(source), khz));
        }
        for (const int khz : {8, 12, 16, 24, 48, 72, 5, 10}) {
            sys.insert(QStringLiteral("bandwidthKhz"), khz);
            SessionArgsError error = SessionArgsError::None;
            const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
            expect("AM builds at 8 kHz and up, and at a bandwidth the engine runs at 48 kHz",
                   !args.isEmpty() && error == SessionArgsError::None);
        }

        /* No override: the app-wide default is the bandwidth the spec carries. */
        sys.remove(QStringLiteral("bandwidthKhz"));
        SessionArgPrefs narrow;
        narrow.bandwidthKhz = 6;
        SessionArgsError error = SessionArgsError::None;
        expect("AM under a 6 kHz app default is refused",
               session_args_build(sys, narrow, &error).isEmpty() && error == SessionArgsError::AmBandwidth);
        sys.insert(QStringLiteral("bandwidthKhz"), 12);
        error = SessionArgsError::None;
        expect("the system's own bandwidth wins over the app default",
               !session_args_build(sys, narrow, &error).isEmpty() && error == SessionArgsError::None);

        sys.insert(QStringLiteral("bandwidthKhz"), 6);
        sys.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fs"));
        error = SessionArgsError::None;
        expect("a digital mode at 6 kHz is not held to the AM channel",
               !session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);
    }

    QVariantMap airspy = usb_system();
    airspy.insert(QStringLiteral("sourceType"), QStringLiteral("airspy"));
    airspy.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fM"));
    SessionArgsError error = SessionArgsError::None;
    /* 5 snaps to 4 on an Airspy (the narrower of two as near); on a USB radio it runs at 48 and builds (above). */
    for (const int khz : {4, 6, 5}) {
        airspy.insert(QStringLiteral("bandwidthKhz"), khz);
        error = SessionArgsError::None;
        expect("AM on an Airspy at a 4 or 6 kHz DSP bandwidth is refused",
               session_args_build(airspy, SessionArgPrefs(), &error).isEmpty()
                   && error == SessionArgsError::AmBandwidth);
        expect("the gate refuses it on an Airspy too",
               !dsd_qt::session_args_am_fits_bandwidth(QStringLiteral("airspy"), khz));
    }
    /* 100 is above the widest Airspy bandwidth: it runs at the 48 kHz default, as on a USB radio. */
    for (const int khz : {8, 12, 24, 48, 72, 100}) {
        airspy.insert(QStringLiteral("bandwidthKhz"), khz);
        error = SessionArgsError::None;
        expect("AM on an Airspy builds at 8 kHz and up, and above 72 kHz at 48 kHz",
               !session_args_build(airspy, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);
    }
    airspy.remove(QStringLiteral("bandwidthKhz"));
    SessionArgPrefs narrowDefault;
    narrowDefault.bandwidthKhz = 6;
    error = SessionArgsError::None;
    expect("AM on an Airspy under a 6 kHz app default is refused",
           session_args_build(airspy, narrowDefault, &error).isEmpty() && error == SessionArgsError::AmBandwidth);
    QString why;
    expect("an Airspy's width refusal is the engine's, with the DSP bandwidth fix for a device",
           !dsd_qt::session_args_analog_width_fits(QStringLiteral("airspy"), 6, DSD_ANALOG_DEMOD_AM,
                                                   DSD_ANALOG_AM_WIDTH_DEFAULT_HZ, &why)
               && why.startsWith(QStringLiteral("AM bandwidth 6 kHz does not fit the 6 kHz DSP rate"))
               && why.endsWith(QStringLiteral("; set the DSP bandwidth to 8, 12, 16, 24, 48 or 72 kHz")));
    why.clear();
    expect("a USB radio's names the RTL DSP bandwidth",
           !dsd_qt::session_args_analog_width_fits(QStringLiteral("usb"), 6, DSD_ANALOG_DEMOD_AM,
                                                   DSD_ANALOG_AM_WIDTH_DEFAULT_HZ, &why)
               && why.endsWith(QStringLiteral("; set the RTL DSP bandwidth to 8, 12, 16, 24, 48 or 72 kHz")));
    why.clear();
    expect("a fitting width leaves the reason alone",
           dsd_qt::session_args_analog_width_fits(QStringLiteral("airspy"), 24, DSD_ANALOG_DEMOD_FM, 12500, &why)
               && why.isEmpty());
    expect("a 12.5 kHz NFM channel does not fit an Airspy at 12 kHz",
           !dsd_qt::session_args_analog_width_fits(QStringLiteral("airspy"), 12, DSD_ANALOG_DEMOD_FM, 12500, nullptr)
               && !dsd_qt::session_args_analog_width_fits(QStringLiteral("rtltcp"), 12, DSD_ANALOG_DEMOD_FM, 12500,
                                                          nullptr));
    expect("a non-radio source is the I/Q refusal's, not this one",
           dsd_qt::session_args_am_fits_bandwidth(QStringLiteral("tcp"), 6));

    const dsd_qt::SessionArgsBuilder builder(nullptr);
    expect("the wizard gate names the fix", builder.amBandwidthError(QStringLiteral("usb"), 6)
                                                == session_args_error_text(SessionArgsError::AmBandwidth));
    expect("the wizard gate names the fix on an Airspy", builder.amBandwidthError(QStringLiteral("airspy"), 6)
                                                             == session_args_error_text(SessionArgsError::AmBandwidth));
    expect("the wizard gate passes an empty Airspy field at the 48 kHz default",
           builder.amBandwidthError(QStringLiteral("airspy"), -1).isEmpty());
    expect("the wizard gate passes 8 kHz", builder.amBandwidthError(QStringLiteral("usb"), 8).isEmpty());
    expect("an empty bandwidth field follows the 48 kHz default",
           builder.amBandwidthError(QStringLiteral("rtltcp"), -1).isEmpty());
    const QVariantMap result = builder.build(QVariantMap{{QStringLiteral("sourceType"), QStringLiteral("usb")},
                                                         {QStringLiteral("freqMhz"), QStringLiteral("118.1")},
                                                         {QStringLiteral("decodeFlag"), QStringLiteral("-fM")},
                                                         {QStringLiteral("bandwidthKhz"), 4}});
    expect("the start refusal carries its category and text",
           !result.value(QStringLiteral("ok")).toBool()
               && result.value(QStringLiteral("error")).toString() == QStringLiteral("am-bandwidth")
               && result.value(QStringLiteral("errorText")).toString()
                      == session_args_error_text(SessionArgsError::AmBandwidth));
    expect("the start refusal names the bandwidths that fit, 72 kHz among them",
           result.value(QStringLiteral("bandwidthChoices")).toString() == QString::fromLatin1(fits)
               && QString::fromLatin1(fits) == QStringLiteral("8, 12, 16, 24, 48 or 72"));
    expect("only the AM bandwidth refusal carries the choices",
           !builder.build(usb_system()).contains(QStringLiteral("bandwidthChoices")));
}

/*
 * Issue #803 (D-B1, D-B2): TETRA runs only where the DSP rate is a multiple of 18 kHz, which on a radio is the 72 kHz
 * DSP bandwidth. A system that would start where TETRA cannot decode is refused, as an AM system at a bandwidth too
 * narrow for its channel is, rather than starting and never decoding. The bandwidth judged is the one the engine runs:
 * a value it does not select (36) runs at its 48 kHz default. Issue #806: an Airspy's capture rate is stepped to its
 * DSP bandwidth, so a TETRA system on an Airspy builds blank or at 72 kHz (it was refused at every bandwidth) and is
 * refused elsewhere with the same bandwidth fix a USB radio gets (it named another radio).
 */
void
test_tetra_rate(void) {
    using dsd_qt::session_args_effective_bandwidth_khz;
    using dsd_qt::session_args_tetra_runs_on;

    QVariantMap airspy = usb_system();
    airspy.insert(QStringLiteral("sourceType"), QStringLiteral("airspy"));
    airspy.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fT"));
    /* 61 is nearer 72 than 48; 100 and 73 are above the widest and run at 48; 36 snaps to 24 (of two as near). */
    for (const int khz : {48, 24, 4, 25, 36, 100, 73}) {
        airspy.insert(QStringLiteral("bandwidthKhz"), khz);
        SessionArgsError error = SessionArgsError::None;
        expect("a TETRA system on an Airspy off 72 kHz is refused",
               session_args_build(airspy, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::TetraRate);
    }
    for (const int khz : {-1, 72, 61}) {
        airspy.insert(QStringLiteral("bandwidthKhz"), khz);
        SessionArgsError error = SessionArgsError::None;
        const QStringList args = session_args_build(airspy, SessionArgPrefs(), &error);
        expect("a TETRA system on an Airspy builds blank or at 72 kHz",
               error == SessionArgsError::None && input_spec(args) == QStringLiteral("airspy:851.375M:72:0:2")
                   && args.contains(QStringLiteral("-fT")));
    }
    {
        airspy.remove(QStringLiteral("bandwidthKhz"));
        SessionArgPrefs narrow;
        narrow.bandwidthKhz = 24;
        SessionArgsError error = SessionArgsError::None;
        expect("a blank TETRA bandwidth on an Airspy ignores the app-wide default",
               input_spec(session_args_build(airspy, narrow, &error)) == QStringLiteral("airspy:851.375M:72:0:2")
                   && error == SessionArgsError::None);
        airspy.insert(QStringLiteral("bandwidthKhz"), 48);
    }

    for (const char* source : {"usb", "rtltcp"}) {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("sourceType"), QString::fromLatin1(source));
        sys.insert(QStringLiteral("host"), QStringLiteral("10.0.2.2"));
        sys.insert(QStringLiteral("port"), 1234);
        sys.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fT"));
        /* 36 is no selectable bandwidth: the engine runs it at 48 kHz. */
        for (const int khz : {48, 36, 24, 4, 25}) {
            sys.insert(QStringLiteral("bandwidthKhz"), khz);
            SessionArgsError error = SessionArgsError::None;
            expect("D-B2: TETRA on a USB or rtl_tcp radio at a bandwidth other than 72 kHz is refused",
                   session_args_build(sys, SessionArgPrefs(), &error).isEmpty()
                       && error == SessionArgsError::TetraRate);
        }
        for (const int khz : {-1, 72}) {
            sys.insert(QStringLiteral("bandwidthKhz"), khz);
            SessionArgsError error = SessionArgsError::None;
            const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
            expect("TETRA builds blank or at 72 kHz",
                   error == SessionArgsError::None && input_spec(args).contains(QStringLiteral(":72:")));
        }
        /* A blank bandwidth is 72 kHz for TETRA, whatever the app-wide default. */
        sys.remove(QStringLiteral("bandwidthKhz"));
        SessionArgPrefs narrow;
        narrow.bandwidthKhz = 24;
        SessionArgsError error = SessionArgsError::None;
        expect("a blank TETRA bandwidth ignores the app-wide default",
               !session_args_build(sys, narrow, &error).isEmpty() && error == SessionArgsError::None);

        /* Every other mode keeps its own bandwidth at 48 kHz, as before. */
        sys.insert(QStringLiteral("bandwidthKhz"), 48);
        for (const char* flag : {"-fs", "-ft", "", "-fA", "-fM"}) {
            sys.insert(QStringLiteral("decodeFlag"), QString::fromLatin1(flag));
            error = SessionArgsError::None;
            expect("a non-TETRA mode at 48 kHz still builds",
                   input_spec(session_args_build(sys, SessionArgPrefs(), &error)).contains(QStringLiteral(":48:"))
                       && error == SessionArgsError::None);
        }
    }
    QVariantMap airspyDmr = airspy;
    airspyDmr.insert(QStringLiteral("decodeFlag"), QStringLiteral("-fs"));
    SessionArgsError error = SessionArgsError::None;
    expect("a non-TETRA mode on an Airspy still builds",
           !session_args_build(airspyDmr, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);

    /* The one effective-bandwidth rule the start check, the wizard gate and its placeholder share. */
    const QString tetra = QStringLiteral("-fT");
    const QString usb = QStringLiteral("usb");
    expect("effective: blank TETRA is 72 kHz", session_args_effective_bandwidth_khz(tetra, usb, -1, 48) == 72);
    expect("effective: blank TETRA ignores the app default",
           session_args_effective_bandwidth_khz(tetra, QStringLiteral("rtltcp"), 0, 24) == 72);
    expect("effective: an own bandwidth wins", session_args_effective_bandwidth_khz(tetra, usb, 48, 72) == 48);
    expect("effective: 36 runs at 48", session_args_effective_bandwidth_khz(tetra, usb, 36, 48) == 48);
    expect("effective: blank non-TETRA is the app default",
           session_args_effective_bandwidth_khz(QStringLiteral("-fs"), usb, -1, 24) == 24);
    expect("effective: an app default the engine does not run is 48",
           session_args_effective_bandwidth_khz(QString(), usb, -1, 36) == 48);
    expect("effective: blank TETRA on an Airspy is 72 kHz",
           session_args_effective_bandwidth_khz(tetra, QStringLiteral("airspy"), -1, 48) == 72);
    expect("effective: an Airspy snaps to the nearest bandwidth",
           session_args_effective_bandwidth_khz(tetra, QStringLiteral("airspy"), 25, 48) == 24);
    expect("effective: an Airspy above 72 kHz runs at 48, as a USB radio does",
           session_args_effective_bandwidth_khz(tetra, QStringLiteral("airspy"), 100, 48) == 48
               && session_args_effective_bandwidth_khz(tetra, usb, 100, 48) == 48);
    expect("effective: a composite flag names TETRA",
           session_args_effective_bandwidth_khz(QStringLiteral("-fT -Z"), usb, -1, 48) == 72);
    expect("effective: a source with no DSP bandwidth keeps the request",
           session_args_effective_bandwidth_khz(QString(), QStringLiteral("tcp"), 36, 48) == 36);
    expect("runs: 72 kHz on USB", session_args_tetra_runs_on(usb, 72));
    expect("runs: not 48 kHz on rtl_tcp", !session_args_tetra_runs_on(QStringLiteral("rtltcp"), 48));
    expect("runs: 72 kHz on an Airspy", session_args_tetra_runs_on(QStringLiteral("airspy"), 72));
    expect("runs: not 48 kHz on an Airspy", !session_args_tetra_runs_on(QStringLiteral("airspy"), 48));
    expect("runs: an out-of-range request on an Airspy is no TETRA rate",
           !session_args_tetra_runs_on(QStringLiteral("airspy"), std::numeric_limits<int>::max()));
    expect("runs: an out-of-range request is no TETRA rate",
           !session_args_tetra_runs_on(usb, std::numeric_limits<int>::max()));
    expect("runs: a non-radio source is the I/Q refusal's", session_args_tetra_runs_on(QStringLiteral("tcp"), 48));

    const dsd_qt::SessionArgsBuilder builder(nullptr);
    const QString airspyText = builder.tetraRateError(tetra, QStringLiteral("airspy"), 48);
    const QString bandwidthText = builder.tetraRateError(tetra, usb, 48);
    expect("gate: the bandwidth fix is named",
           bandwidthText
               == QStringLiteral("TETRA needs a bandwidth of 72 kHz: no other bandwidth decodes it. Set the bandwidth "
                                 "to 72 kHz, or choose another decode mode."));
    expect("gate: an Airspy off 72 kHz gets the same fix", airspyText == bandwidthText);
    expect("gate: blank TETRA on an Airspy passes",
           builder.tetraRateError(tetra, QStringLiteral("airspy"), -1).isEmpty());
    expect("gate: 72 kHz on an Airspy passes", builder.tetraRateError(tetra, QStringLiteral("airspy"), 72).isEmpty());
    expect("gate: blank TETRA on USB passes", builder.tetraRateError(tetra, usb, -1).isEmpty());
    expect("gate: 72 kHz on rtl_tcp passes", builder.tetraRateError(tetra, QStringLiteral("rtltcp"), 72).isEmpty());
    expect("gate: 36 kHz is refused", !builder.tetraRateError(tetra, usb, 36).isEmpty());
    expect("gate: only TETRA is held",
           builder.tetraRateError(QStringLiteral("-fs"), QStringLiteral("airspy"), 48).isEmpty());
    expect("gate: a non-radio source is the I/Q refusal's",
           builder.tetraRateError(tetra, QStringLiteral("tcp"), -1).isEmpty());
    expect("placeholder: blank TETRA shows 72", builder.effectiveBandwidthKhz(tetra, usb, -1) == 72);
    expect("placeholder: blank otherwise shows the app default",
           builder.effectiveBandwidthKhz(QStringLiteral("-fs"), usb, -1) == SessionArgPrefs().bandwidthKhz);

    /* The start refusal says the one fix, as the gate does. */
    const QVariantMap result = builder.build(airspy);
    expect("the Airspy start refusal carries its category and the bandwidth text",
           !result.value(QStringLiteral("ok")).toBool()
               && result.value(QStringLiteral("error")).toString() == QStringLiteral("tetra-rate")
               && result.value(QStringLiteral("errorText")).toString() == bandwidthText);
    QVariantMap airspyBlank = airspy;
    airspyBlank.remove(QStringLiteral("bandwidthKhz"));
    expect("a blank Airspy TETRA system passes the start check",
           builder.build(airspyBlank).value(QStringLiteral("ok")).toBool());
    QVariantMap remote = usb_system();
    remote.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
    remote.insert(QStringLiteral("host"), QStringLiteral("10.0.2.2"));
    remote.insert(QStringLiteral("port"), 1234);
    remote.insert(QStringLiteral("decodeFlag"), tetra);
    remote.insert(QStringLiteral("bandwidthKhz"), 48);
    const QVariantMap remoteResult = builder.build(remote);
    expect("the rtl_tcp start refusal carries its category and the bandwidth text",
           remoteResult.value(QStringLiteral("error")).toString() == QStringLiteral("tetra-rate")
               && remoteResult.value(QStringLiteral("errorText")).toString() == bandwidthText);
    expect("the start refusal names the one fix, never another radio",
           session_args_error_text(SessionArgsError::TetraRate) == bandwidthText);
}

void
test_defaults_and_overrides(void) {
    SessionArgsError error = SessionArgsError::None;
    const QStringList defaults = session_args_build(usb_system(), SessionArgPrefs(), &error);
    expect("default build succeeds", error == SessionArgsError::None);
    expect("defaults fill the rtl spec", input_spec(defaults) == QStringLiteral("rtl:0:851.375M:30:0:48:0:2"));
    expect("frontend none is requested",
           defaults.mid(0, 2) == QStringList{QStringLiteral("--frontend"), QStringLiteral("none")});
    expect("pulse output is requested", defaults.contains(QStringLiteral("-o")));
    expect("skip-encrypted default adds the lockout", defaults.contains(QStringLiteral("--enc-lockout")));
    expect("auto-ppm stays off by default", !defaults.contains(QStringLiteral("--auto-ppm")));
    expect("no trunking flag without trunking", !defaults.contains(QStringLiteral("-T")));

    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("gainDb"), 36);
    sys.insert(QStringLiteral("ppm"), QStringLiteral("-2"));
    sys.insert(QStringLiteral("bandwidthKhz"), 12);
    sys.insert(QStringLiteral("trunking"), true);
    sys.insert(QStringLiteral("decodeFlag"), QStringLiteral("-f1 -mq"));
    sys.insert(QStringLiteral("extraArgs"), QStringLiteral("-C chan.csv"));
    SessionArgPrefs prefs;
    prefs.autoPpm = true;
    prefs.extraArgs = QStringLiteral("--frame-log /tmp/x");
    const QStringList args = session_args_build(sys, prefs, &error);
    expect("override build succeeds", error == SessionArgsError::None);
    expect("overrides land in the rtl spec", input_spec(args) == QStringLiteral("rtl:0:851.375M:36:-2:12:0:2"));
    expect("multi-flag decode chip splits",
           args.contains(QStringLiteral("-f1")) && args.contains(QStringLiteral("-mq")));
    expect("trunking adds -T", args.contains(QStringLiteral("-T")));
    expect("auto-ppm pref adds the flag", args.contains(QStringLiteral("--auto-ppm")));
    expect("system and app extra args both land",
           args.contains(QStringLiteral("chan.csv")) && args.contains(QStringLiteral("--frame-log")));
}

void
test_airspy_bandwidth(void) {
    const struct {
        int requested;
        int expected;
    } cases[] = {{25, 24},
                 {4, 4},
                 {6, 6},
                 {8, 8},
                 {12, 12},
                 {16, 16},
                 {24, 24},
                 {48, 48},
                 {1, 4},
                 {10, 8},
                 {20, 16},
                 /* Issue #806: an Airspy runs 72 kHz (TETRA's); above it, the 48 kHz default, as a USB radio runs it
                    (D4: never a silent jump to the widest for a mistyped 100). Of two as near (60), the narrower. */
                 {72, 72},
                 {61, 72},
                 {73, 48},
                 {100, 48},
                 {36, 24},
                 {60, 48},
                 {0, 48},
                 {-1, 48},
                 {std::numeric_limits<int>::min(), 48},
                 {std::numeric_limits<int>::max(), 48}};

    for (const auto& row : cases) {
        auto sys = usb_system();
        sys["sourceType"] = "airspy";
        SessionArgPrefs prefs;
        prefs.bandwidthKhz = row.requested;
        const QString expected = QStringLiteral("airspy:851.375M:%1:0:2").arg(row.expected);
        SessionArgsError error;
        expect("Airspy preference bandwidth snaps to a supported spec",
               input_spec(session_args_build(sys, prefs, &error)) == expected && error == SessionArgsError::None);
        QString scanError;
        expect("Airspy scan preference bandwidth snaps to a supported spec",
               input_spec(dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError)) == expected
                   && scanError.isEmpty());
        if (row.requested > 0) {
            sys["bandwidthKhz"] = row.requested;
            prefs.bandwidthKhz = 6;
            expect("Airspy system bandwidth overrides preference and snaps",
                   input_spec(session_args_build(sys, prefs, &error)) == expected && error == SessionArgsError::None);
            expect("Airspy scan bandwidth overrides preference and snaps",
                   input_spec(dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError))
                           == expected
                       && scanError.isEmpty());
        }
    }
    auto sys = usb_system();
    SessionArgPrefs prefs;
    prefs.bandwidthKhz = 25;
    expect("USB bandwidth retains its existing spec",
           input_spec(session_args_build(sys, prefs, nullptr)) == "rtl:0:851.375M:30:0:25:0:2");
    sys["sourceType"] = "rtltcp";
    sys["host"] = "localhost";
    sys["port"] = 1234;
    expect("RTL-TCP bandwidth retains its existing spec",
           input_spec(session_args_build(sys, prefs, nullptr)) == "rtltcp:localhost:1234:851.375M:30:0:25:0:2");
    // Issue #924 (A-B1): a host no endpoint spec can carry, text that looks like a placeholder included, is refused.
    sys["host"] = "relay%1";
    SessionArgsError hostError = SessionArgsError::None;
    expect("RTL-TCP host outside the endpoint rule is refused",
           session_args_build(sys, prefs, &hostError).isEmpty() && hostError == SessionArgsError::Endpoint);
    sys["host"] = "localhost";
    /* 72 kHz reaches the RTL spec as it is: the engine runs TETRA there. */
    prefs.bandwidthKhz = 72;
    expect("RTL-TCP carries 72 kHz",
           input_spec(session_args_build(sys, prefs, nullptr)) == "rtltcp:localhost:1234:851.375M:30:0:72:0:2");
    auto usb = usb_system();
    usb["bandwidthKhz"] = 72;
    usb["decodeFlag"] = "-fT";
    expect("USB carries 72 kHz",
           input_spec(session_args_build(usb, SessionArgPrefs(), nullptr)) == "rtl:0:851.375M:30:0:72:0:2");
}

void
test_csv_args(void) {
    SessionArgsError error = SessionArgsError::None;

    /* CSV paths must be discrete argv elements: the extraArgs field is
     * whitespace-split, so a path with a space can only survive here. */
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("chanCsvPath"), QStringLiteral("/data/imports/chan map.csv"));
    sys.insert(QStringLiteral("groupCsvPath"), QStringLiteral("/data/imports/county.csv"));
    sys.insert(QStringLiteral("keyCsvPath"), QStringLiteral("/data/imports/keys.csv"));
    sys.insert(QStringLiteral("keyCsvHex"), false);
    sys.insert(QStringLiteral("p25BandplanCsvPath"), QStringLiteral("/data/imports/band plan.csv"));
    sys.insert(QStringLiteral("srcCsvPath"), QStringLiteral("/data/imports/radio IDs.csv"));
    sys.insert(QStringLiteral("extraArgs"), QStringLiteral("--frame-log /tmp/x"));
    const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
    expect("csv build succeeds", error == SessionArgsError::None);
    qsizetype at = args.indexOf(QStringLiteral("--p25-bandplan"));
    expect("band plan path follows --p25-bandplan intact",
           at >= 0 && at + 1 < args.size() && args.at(at + 1) == QStringLiteral("/data/imports/band plan.csv"));
    at = args.indexOf(QStringLiteral("--src-csv"));
    expect("source path follows --src-csv intact",
           at >= 0 && at + 1 < args.size() && args.at(at + 1) == QStringLiteral("/data/imports/radio IDs.csv"));
    at = args.indexOf(QStringLiteral("-C"));
    expect("chan path follows -C intact",
           at >= 0 && at + 1 < args.size() && args.at(at + 1) == QStringLiteral("/data/imports/chan map.csv"));
    at = args.indexOf(QStringLiteral("-G"));
    expect("group path follows -G",
           at >= 0 && at + 1 < args.size() && args.at(at + 1) == QStringLiteral("/data/imports/county.csv"));
    at = args.indexOf(QStringLiteral("-k"));
    expect("dec keys use -k",
           at >= 0 && at + 1 < args.size() && args.at(at + 1) == QStringLiteral("/data/imports/keys.csv"));
    expect("dec keys never emit -K", !args.contains(QStringLiteral("-K")));
    expect("csv args coexist with extra args", args.contains(QStringLiteral("--frame-log")));

    sys.insert(QStringLiteral("keyCsvHex"), true);
    const QStringList hexArgs = session_args_build(sys, SessionArgPrefs(), &error);
    expect("hex keys use -K", hexArgs.contains(QStringLiteral("-K")));
    expect("hex keys never emit -k", !hexArgs.contains(QStringLiteral("-k")));

    /* Absent or empty fields emit nothing — legacy systems keep their argv. */
    const QStringList bare = session_args_build(usb_system(), SessionArgPrefs(), &error);
    expect("no csv fields emit no csv flags",
           !bare.contains(QStringLiteral("-C")) && !bare.contains(QStringLiteral("-G"))
               && !bare.contains(QStringLiteral("-k")) && !bare.contains(QStringLiteral("-K"))
               && !bare.contains(QStringLiteral("--p25-bandplan")) && !bare.contains(QStringLiteral("--src-csv")));
}

void
test_ppm_shapes(void) {
    SessionArgsError error = SessionArgsError::None;
    QVariantMap sys = usb_system();
    sys.insert(QStringLiteral("ppm"), QStringLiteral("+5"));
    const QStringList plus = session_args_build(sys, SessionArgPrefs(), &error);
    expect("explicit plus sign is normalized",
           error == SessionArgsError::None && input_spec(plus) == QStringLiteral("rtl:0:851.375M:30:5:48:0:2"));

    sys.insert(QStringLiteral("ppm"), QStringLiteral("abc"));
    expect("junk ppm refuses the build",
           session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::Ppm);
}

void
test_bias_tee_tristate(void) {
    SessionArgsError error = SessionArgsError::None;
    SessionArgPrefs prefOn;
    prefOn.biasTee = true;
    SessionArgPrefs prefOff;

    QVariantMap sys = usb_system();
    // Follow (-1): the app-wide pref decides.
    sys.insert(QStringLiteral("biasTee"), -1);
    expect("follow + pref on powers the tee",
           input_spec(session_args_build(sys, prefOn, &error)).endsWith(QStringLiteral(":bias")));
    expect("follow + pref off leaves the tee off",
           !input_spec(session_args_build(sys, prefOff, &error)).endsWith(QStringLiteral(":bias")));

    // Explicit off (0) must survive a global on — the hardware-protection case.
    sys.insert(QStringLiteral("biasTee"), 0);
    expect("explicit off beats the app-wide on",
           !input_spec(session_args_build(sys, prefOn, &error)).endsWith(QStringLiteral(":bias")));

    // Explicit on (1) needs no global blessing.
    sys.insert(QStringLiteral("biasTee"), 1);
    expect("explicit on works with the pref off",
           input_spec(session_args_build(sys, prefOff, &error)).endsWith(QStringLiteral(":bias")));

    // Legacy bool stores: true was an explicit choice, false the untouched
    // default whose observed behavior followed the pref.
    sys.insert(QStringLiteral("biasTee"), true);
    expect("legacy true powers the tee",
           input_spec(session_args_build(sys, prefOff, &error)).endsWith(QStringLiteral(":bias")));
    sys.insert(QStringLiteral("biasTee"), false);
    expect("legacy false keeps following the pref",
           input_spec(session_args_build(sys, prefOn, &error)).endsWith(QStringLiteral(":bias")));
}

/* A restored system or scan list whose whole numbers are past int's range (a backup keeps a large JSON number as a
 * 64-bit integer) never starts on their low 32 bits. Unchecked fields read as their defaults, as absent keys do: gain,
 * bandwidth and bias tee follow the app, a profile's force adds no option. Checked fields fail their checks: the force
 * key, an rtl_tcp or UDP port (issue #924, A-B1; gate r5y) and a scan list's port. A scan list's dwell is left to its default. */
void
test_past_int_range(void) {
    const qlonglong past = qlonglong(1) << 32;
    SessionArgsError error = SessionArgsError::None;
    QVariantMap rtltcp = usb_system();
    rtltcp.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
    rtltcp.insert(QStringLiteral("host"), QStringLiteral("192.168.1.10"));
    rtltcp.insert(QStringLiteral("port"), past + 1234);
    rtltcp.insert(QStringLiteral("gainDb"), past + 36);
    rtltcp.insert(QStringLiteral("bandwidthKhz"), past + 12);
    rtltcp.insert(QStringLiteral("biasTee"), past + 1);
    QStringList args = session_args_build(rtltcp, SessionArgPrefs(), &error);
    expect("an oversized rtl_tcp port is refused", args.isEmpty() && error == SessionArgsError::Endpoint);
    rtltcp.insert(QStringLiteral("port"), 1234);
    args = session_args_build(rtltcp, SessionArgPrefs(), &error);
    expect("oversized tuning reads as the defaults",
           error == SessionArgsError::None
               && input_spec(args) == QStringLiteral("rtltcp:192.168.1.10:1234:851.375M:30:0:48:0:2"));
    const QVariantMap udp{
        {QStringLiteral("sourceType"), QStringLiteral("udp")},
        {QStringLiteral("port"), past + 7355},
    };
    // Gate r5y: refused, as an rtl_tcp port is; it used to start udp:0.0.0.0:0, which the engine reads as its default.
    expect("an oversized udp port is refused",
           session_args_build(udp, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::Endpoint);

    QVariantMap forced = usb_system();
    forced.insert(QStringLiteral("encForceKey"), past + 1);
    expect("an oversized force key is refused",
           session_args_build(forced, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::ForceKey);
    QVariantMap profile = usb_system();
    profile.insert(QStringLiteral("decryptionForce"), past + 1);
    args = session_args_build(profile, SessionArgPrefs(), &error);
    expect("an oversized profile force adds no option", error == SessionArgsError::None
                                                            && !args.contains(QStringLiteral("-4"))
                                                            && !args.contains(QStringLiteral("--no-force-key"))
                                                            && !args.contains(QStringLiteral("--dmr-force-algid")));

    QString scanError;
    QVariantMap list{
        {QStringLiteral("sourceType"), QStringLiteral("rtltcp")},
        {QStringLiteral("host"), QStringLiteral("192.168.1.10")},
        {QStringLiteral("port"), past + 1234},
    };
    expect("an oversized scan list port is refused",
           dsd_qt::session_args_scan_build(list, "851.375", "scan.csv", SessionArgPrefs(), &scanError).isEmpty()
               && !scanError.isEmpty());
    list = {{QStringLiteral("sourceType"), QStringLiteral("usb")}, {QStringLiteral("defaultDwellMs"), past + 500}};
    args = dsd_qt::session_args_scan_build(list, "851.375", "scan.csv", SessionArgPrefs(), &scanError);
    expect("an oversized scan dwell is left to the default",
           scanError.isEmpty() && !args.isEmpty() && !args.contains(QStringLiteral("--trunk-scan-dwell-ms")));
}

void
test_network_and_file_sources(void) {
    SessionArgsError error = SessionArgsError::None;

    QVariantMap rtltcp = usb_system();
    rtltcp.insert(QStringLiteral("sourceType"), QStringLiteral("rtltcp"));
    rtltcp.insert(QStringLiteral("host"), QStringLiteral("192.168.1.10"));
    rtltcp.insert(QStringLiteral("port"), 1234);
    rtltcp.insert(QStringLiteral("biasTee"), 1);
    expect("rtltcp spec carries host, port, tail and bias",
           input_spec(session_args_build(rtltcp, SessionArgPrefs(), &error))
               == QStringLiteral("rtltcp:192.168.1.10:1234:851.375M:30:0:48:0:2:bias"));

    QVariantMap udp;
    udp.insert(QStringLiteral("sourceType"), QStringLiteral("udp"));
    udp.insert(QStringLiteral("port"), 7355);
    expect("udp spec binds all interfaces",
           input_spec(session_args_build(udp, SessionArgPrefs(), &error)) == QStringLiteral("udp:0.0.0.0:7355"));
    expect("udp needs no frequency", error == SessionArgsError::None);

    QVariantMap tcp;
    tcp.insert(QStringLiteral("sourceType"), QStringLiteral("tcp"));
    tcp.insert(QStringLiteral("host"), QStringLiteral("127.0.0.1"));
    tcp.insert(QStringLiteral("port"), 7355);
    expect("tcp spec carries host and port",
           input_spec(session_args_build(tcp, SessionArgPrefs(), &error)) == QStringLiteral("tcp:127.0.0.1:7355"));

    QVariantMap file;
    file.insert(QStringLiteral("sourceType"), QStringLiteral("file"));
    file.insert(QStringLiteral("filePath"), QStringLiteral("/sdcard/capture.wav"));
    expect("file source passes the path through",
           input_spec(session_args_build(file, SessionArgPrefs(), &error)) == QStringLiteral("/sdcard/capture.wav"));
}

/* #924 A-B1: an rtl_tcp or TCP audio host or port no endpoint spec can carry builds nothing. Spliced into the
   ':'-delimited spec, "192.168.1.10:1234" shifted every field after it (the session tuned 1234 Hz with gain 851), and
   an inner space resolved to nothing; imported and restored rows never pass the editors' checks. */
void
test_endpoint_refused(void) {
    const struct {
        const char* host;
        QVariant port;
    } refused[] = {
        {"192.168.1.10:1234", 1234}, {"my host", 1234},   {"", 1234},          {"http://x", 1234}, {"10.0.2.2", 0},
        {"10.0.2.2", 65536},         {"10.0.2.2", "1e3"}, {"10.0.2.2", "12a"},
    };

    for (const char* source : {"rtltcp", "tcp"}) {
        for (const auto& c : refused) {
            QVariantMap sys = usb_system();
            sys.insert(QStringLiteral("sourceType"), QLatin1String(source));
            sys.insert(QStringLiteral("host"), QLatin1String(c.host));
            sys.insert(QStringLiteral("port"), c.port);
            SessionArgsError error = SessionArgsError::None;
            const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
            if (!args.isEmpty() || error != SessionArgsError::Endpoint) {
                DSD_FPRINTF(stderr, "FAIL: %s host '%s' port '%s' built '%s'\n", source, c.host,
                            qPrintable(c.port.toString()), qPrintable(input_spec(args)));
                g_failures++;
            }
        }
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("sourceType"), QLatin1String(source));
        sys.insert(QStringLiteral("host"), QStringLiteral(" radio-1.lan "));
        sys.insert(QStringLiteral("port"), QStringLiteral("01234"));
        SessionArgsError error = SessionArgsError::None;
        expect("a trimmed host name and a decimal port build",
               !session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);
    }
    expect("the endpoint rule names the host", dsd_qt::session_args_endpoint_error(QStringLiteral("a:b"), 1234)
                                                   == QStringLiteral("Enter a host name or IPv4 address."));
    expect("the endpoint rule names the port", dsd_qt::session_args_endpoint_error(QStringLiteral("a"), 0)
                                                   == QStringLiteral("Enter a port from 1 to 65535."));
    expect("the endpoint rule takes a valid pair",
           dsd_qt::session_args_endpoint_error(QStringLiteral("192.168.1.10"), 1234).isEmpty());
}

/* #924 A-B3: an empty or unknown source (a hand-edited or crafted store) starts nothing, with a reason. Today an
   unknown one opened -i <filePath>, usually -i "". */
void
test_unknown_source_refused(void) {
    for (const char* source : {"", "soapy", "USB", "file "}) {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("sourceType"), QLatin1String(source));
        SessionArgsError error = SessionArgsError::None;
        const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
        if (!args.isEmpty() || error != SessionArgsError::Source) {
            DSD_FPRINTF(stderr, "FAIL: source '%s' built '%s'\n", source, qPrintable(input_spec(args)));
            g_failures++;
        }
    }
    QVariantMap none = usb_system();
    none.remove(QStringLiteral("sourceType"));
    SessionArgsError error = SessionArgsError::None;
    expect("a map with no source builds nothing",
           session_args_build(none, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::Source);
    expect("the unknown source names the fix", dsd_qt::session_args_error_text(SessionArgsError::Source)
                                                   == QStringLiteral("This system's source is not one the app knows. "
                                                                     "Edit it."));
}

/* #924 A-B4: an Airspy serial is empty (the first Airspy) or exactly 16 hex digits, the native grammar. A saved "0x..."
   one waited for a match it never got. */
void
test_airspy_serial_refused(void) {
    for (const char* serial : {"0x1234", "12345", "3A2B4C5D6E7F80911", "3A2B4C5D6E7F809G", " 3A2B4C5D6E7F8091"}) {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("sourceType"), QStringLiteral("airspy"));
        sys.insert(QStringLiteral("airspy"), QVariantMap{{QStringLiteral("serial"), QLatin1String(serial)}});
        SessionArgsError error = SessionArgsError::None;
        const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
        if (!args.isEmpty() || error != SessionArgsError::AirspySerial) {
            DSD_FPRINTF(stderr, "FAIL: Airspy serial '%s' built '%s'\n", serial, qPrintable(args.join(' ')));
            g_failures++;
        }
    }
    for (const char* serial : {"", "3A2B4C5D6E7F8091", "3a2b4c5d6e7f8091"}) {
        QVariantMap sys = usb_system();
        sys.insert(QStringLiteral("sourceType"), QStringLiteral("airspy"));
        sys.insert(QStringLiteral("airspy"), QVariantMap{{QStringLiteral("serial"), QLatin1String(serial)}});
        SessionArgsError error = SessionArgsError::None;
        expect("a valid Airspy serial builds",
               !session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);
    }
}

/* I5 (#832): desktop Browse hands the wizard a file:// URL; the replay store keeps its plain path, which -i opens. */
void
test_desktop_browse_stores_a_plain_path(void) {
    const QString path = QStringLiteral("/home/user/captures/site 1.wav");
    const QString stored = dsd_qt::local_document_path(QUrl::fromLocalFile(path).toString());
    expect("a file URL is stored as its plain path", stored == path);
    expect("a plain path is stored as it is", dsd_qt::local_document_path(path) == path);
    QVariantMap file;
    file.insert(QStringLiteral("sourceType"), QStringLiteral("file"));
    file.insert(QStringLiteral("filePath"), stored);
    SessionArgsError error = SessionArgsError::None;
    expect("-i gets the plain path", input_spec(session_args_build(file, SessionArgPrefs(), &error)) == path);
}

void
test_keys() {
    using namespace dsd_qt;
    const QStringList types{"basic", "hex", "rc4", "scrambler"};
    const QStringList values{"0", "0011223344", "ABC", "32767"};
    const QStringList flags{"-b", "-H", "-1", "-R"};
    for (int i = 0; i < types.size(); ++i) {
        auto sys = usb_system();
        sys["encKeyType"] = types[i];
        sys["encKeyValue"] = values[i];
        sys["encForceKey"] = i % 3;
        SessionArgsError error;
        const auto args = session_args_build(sys, SessionArgPrefs(), &error);
        const auto at = args.indexOf(flags[i]);
        expect("direct key is a discrete argument",
               error == SessionArgsError::None && at >= 0 && at + 1 < args.size() && args[at + 1] == values[i]);
        expect("force flags are discrete", args.contains("-4") == (i % 3 == 1) && args.contains("-0") == (i % 3 == 2));
        sys["keyCsvPath"] = "keys.csv";
        expect("direct key and CSV refused",
               session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::KeyConflict);
    }
    expect("hex normalization", session_args_key_hex_normalize(" 0x ab cd\t ") == "ABCD");
    expect("basic bounds", session_args_key_valid("basic", "255") && !session_args_key_valid("basic", "256")
                               && !session_args_key_valid("basic", "-1"));
    expect("hex widths", session_args_key_valid("hex", QString(32, '0'))
                             && session_args_key_valid("hex", QString(64, '0'))
                             && !session_args_key_valid("hex", QString(11, '0')));
    expect("rc4 bounds", session_args_key_valid("rc4", "0") && session_args_key_valid("rc4", QString(16, 'F'))
                             && !session_args_key_valid("rc4", QString(17, 'F')));
    expect("scrambler bounds",
           session_args_key_valid("scrambler", "0") && !session_args_key_valid("scrambler", "32768"));
    expect("invalid types and text", !session_args_key_valid("other", "0") && !session_args_key_valid("basic", "1junk")
                                         && !session_args_key_valid("rc4", "xyz"));
    auto sys = usb_system();
    sys["encKeyValue"] = "orphan";
    SessionArgsError error;
    expect("orphan key refused", session_args_build(sys, SessionArgPrefs(), &error).isEmpty());
}

/* A saved system or a preference stored past the gain range the app edits starts at the nearest gain it can edit: a
 * system's 60 runs at 49 dB, as does Settings' 60, and Settings' -5 runs automatic. Main started both 60s as 60 dB. */
void
test_out_of_range_gains() {
    expect(
        "a system store with an out-of-range gain saves",
        dsd_qt::json_store_save_array(
            QStringLiteral("saved_systems.json"),
            QJsonArray{QJsonObject{{"name", "High"}, {"sourceType", "usb"}, {"freqMhz", "851.375"}, {"gainDb", 60}}}));
    {
        dsd_qt::SavedSystemsModel systems;
        SessionArgsError error = SessionArgsError::None;
        const QStringList args = session_args_build(systems.get(0), SessionArgPrefs(), &error);
        expect("a system saved at 60 dB starts at 49 dB",
               error == SessionArgsError::None && input_spec(args) == QStringLiteral("rtl:0:851.375M:49:0:48:0:2"));
        systems.remove(0);
    }
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("dsd-neo"),
                     QStringLiteral("dsd-neo-app"));
    dsd_qt::AppPrefs prefs;
    stored.setValue(QStringLiteral("tuner/gainDb"), 60);
    SessionArgsError error = SessionArgsError::None;
    QStringList args = session_args_build(usb_system(), dsd_qt::session_args_prefs(&prefs), &error);
    expect("a Settings gain stored as 60 dB starts at 49 dB",
           error == SessionArgsError::None && input_spec(args) == QStringLiteral("rtl:0:851.375M:49:0:48:0:2"));
    stored.setValue(QStringLiteral("tuner/gainDb"), -5);
    args = session_args_build(usb_system(), dsd_qt::session_args_prefs(&prefs), &error);
    expect("a Settings gain stored below 0 starts automatic",
           error == SessionArgsError::None && input_spec(args) == QStringLiteral("rtl:0:851.375M:0:0:48:0:2"));
    stored.remove(QStringLiteral("tuner/gainDb"));
}

void
test_retained_key_validation_boundary() {
    dsd_qt::SavedSystemsModel systems;
    auto sys = usb_system();
    const QString secret = QStringLiteral("C1D2E3F405");
    sys["encKeyType"] = "rc4";
    sys["encKeyValue"] = secret;
    systems.add(sys);
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);
    const auto result = builder.build(systems.get(systems.count() - 1));
    expect("retained key validates without returning secret arguments",
           result.value("ok").toBool() && !result.contains("args")
               && !QJsonDocument::fromVariant(result).toJson().contains(secret.toUtf8()));

    class Host : public dsd_qt::DecoderHost {
      public:
        QStringList received;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList& args) override {
            received = args;
            return true;
        }

        void
        stop() override {}
    } host;

    auto started = builder.start(systems.get(systems.count() - 1), &host, QStringLiteral("saved"));
    const int key = host.received.indexOf("-1");
    expect("C++ start resolves the retained key into host arguments",
           started.value("started").toBool() && key >= 0 && host.received.value(key + 1) == secret);
    expect("start result never exposes private arguments",
           !started.contains("args") && !QJsonDocument::fromVariant(started).toJson().contains(secret.toUtf8()));
    host.received.clear();
    sys["freqMhz"] = "invalid";
    started = builder.start(sys, &host, QStringLiteral("saved"));
    expect("invalid session never starts",
           !started.value("ok").toBool() && !started.value("started").toBool() && host.received.isEmpty());
}

void
test_extra_short_options(void) {
    // Grouping is refused in both gates, including groups ending in an option
    // with an attached argument. The single-option attached form stays usable.
    for (const auto& token :
         QStringList{"-FT", "-FY", "-Fiother-input", "-FTZ", "-FCT.csv", "-Ff1", "-Fmq", "-Fv2", "-FZ"}) {
        expect("shared gate refuses grouped short options", !dsd_qt::session_args_extra_safe(token));
        auto sys = usb_system();
        sys["extraArgs"] = token;
        SessionArgsError error = SessionArgsError::None;
        expect("saved extra group refuses argv",
               session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::UnsafeOption);
        sys.remove("extraArgs");
        SessionArgPrefs prefs;
        prefs.extraArgs = token;
        expect("preference extra group refuses argv",
               session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::UnsafeOption);
    }
    expect("rejection explains separate short options",
           dsd_qt::session_args_error_text(SessionArgsError::UnsafeOption).contains("each short option separately"));
    for (const auto& token : QStringList{"-F -e -v2", "-GFT.csv", "-ft", "-mq", "--enc-lockout"}) {
        expect("single options and attached arguments remain accepted", dsd_qt::session_args_extra_safe(token));
        auto sys = usb_system();
        sys["extraArgs"] = token;
        SessionArgsError error = SessionArgsError::UnsafeOption;
        expect("permitted extra options still build argv",
               !session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);
    }
}

/* Issue #940: a Record start's one-shot capture rides the argv as exactly six elements beside the call recording, before
 * the typed fields (so before any "--" among them), a path with spaces kept whole; a start without one carries none. */
void
test_capture_request_argv(void) {
    auto sys = usb_system();
    SessionArgPrefs prefs;
    prefs.recordingFolder = QStringLiteral("/data/rec");
    prefs.extraArgs = QStringLiteral("-Z");
    SessionArgsError error = SessionArgsError::None;
    QStringList args = session_args_build(sys, prefs, &error);
    expect("no capture asked: no capture option", error == SessionArgsError::None && !args.isEmpty()
                                                      && !args.join(QLatin1Char(' ')).contains(QStringLiteral("iq-")));
    prefs.iqCapturePath = QStringLiteral("/data/I-Q captures/20261220-101500Z-7/dsdneo_20261220_101500Z.iq");
    prefs.iqCaptureMaxMb = 512;
    sys["extraArgs"] = QStringLiteral("-N");
    args = session_args_build(sys, prefs, &error);
    const qsizetype at = args.indexOf(QStringLiteral("--iq-capture"));
    expect("a capture start builds", error == SessionArgsError::None && at >= 0);
    expect("its six elements, the path whole",
           args.mid(at, 6)
               == QStringList{QStringLiteral("--iq-capture"), prefs.iqCapturePath,
                              QStringLiteral("--iq-capture-format"), QStringLiteral("auto"),
                              QStringLiteral("--iq-capture-max-mb"), QStringLiteral("512")});
    expect("once",
           args.count(QStringLiteral("--iq-capture")) == 1 && args.count(QStringLiteral("--iq-capture-format")) == 1);
    expect("after the call recording, before the typed fields", at > args.indexOf(QStringLiteral("-7"))
                                                                    && at < args.indexOf(QStringLiteral("-N"))
                                                                    && at < args.indexOf(QStringLiteral("-Z")));
    prefs.iqCaptureMaxMb = 0;
    expect("a capture with no limit is refused rather than run unbounded",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureRequest);
}

/* A host that records each start it is asked for, and why it refused one ("superseded" for a stale generation). */
class CaptureHost : public dsd_qt::DecoderHost {
  public:
    QStringList received;
    QStringList calls;
    QString refusal;
    qint64 generation = 4;

    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return {};
    }

    bool
    start(const QStringList& args) override {
        calls.append(QStringLiteral("start"));
        received = args;
        refusal.clear();
        return true;
    }

    bool
    startWithStopExpectation(const QStringList& args, qint64 expected, qint64 epoch) override {
        calls.append(QStringLiteral("expect %1 %2").arg(expected).arg(epoch));
        received = args;
        refusal = expected == generation ? QString() : QStringLiteral("superseded");
        return refusal.isEmpty();
    }

    bool
    startSuperseded() const override {
        return refusal == QLatin1String("superseded");
    }

    void
    stop() override {}
};

/* Issue #940: "Start and record I/Q" is an ordinary saved start whose argv alone carries the capture: refused before
 * the host when the store's last check refuses it or the start cannot record (captureRefusal()), and never carried by
 * any other start, whatever happened to an earlier one. */
void
test_capture_record_start(void) {
    CaptureHost host;
    const QString path = QStringLiteral("/data/I-Q captures/20261220-101500Z-0/dsdneo_20261220_101500Z.iq");
    dsd_qt::SessionArgsBuilder builder(nullptr);
    auto sys = usb_system();
    sys["uid"] = QStringLiteral("sys-1");
    QVariantMap refused = builder.startRecording(sys, &host, path, 1024);
    expect("no capture store: refused before the host",
           refused.value("error").toString() == QStringLiteral("iq-capture-space") && host.calls.isEmpty());
    QString answer = QStringLiteral("space");
    QStringList admitted;
    builder.setCaptureAdmission([&admitted, &answer](const QString& p, int mb) {
        admitted.append(p + QLatin1Char(' ') + QString::number(mb));
        return answer;
    });
    refused = builder.startRecording(sys, &host, path, 1024);
    expect("the store's last check refuses, with its sentence",
           refused.value("error").toString() == QStringLiteral("iq-capture-space")
               && refused.value("errorText").toString().contains(QStringLiteral("200 MiB")) && host.calls.isEmpty()
               && admitted == QStringList{path + QStringLiteral(" 1024")});
    expect("a refused recording start leaves nothing behind",
           builder.start(sys, &host, QStringLiteral("saved")).value("started").toBool()
               && !host.received.contains(QStringLiteral("--iq-capture")));
    const QVariantMap guarded = builder.start(sys, &host, QStringLiteral("saved"), -1, 1);
    expect("nor does a refused guarded start",
           !guarded.value("ok").toBool() && builder.start(sys, &host, QStringLiteral("saved")).value("started").toBool()
               && !host.received.contains(QStringLiteral("--iq-capture")));
    answer.clear();
    expect("a recording start records", builder.startRecording(sys, &host, path, 1024).value("started").toBool());
    const qsizetype at = host.received.indexOf(QStringLiteral("--iq-capture"));
    expect("its six elements",
           at >= 0
               && host.received.mid(at, 6)
                      == QStringList{QStringLiteral("--iq-capture"), path, QStringLiteral("--iq-capture-format"),
                                     QStringLiteral("auto"), QStringLiteral("--iq-capture-max-mb"),
                                     QStringLiteral("1024")});
    expect("the next start carries none", builder.start(sys, &host, QStringLiteral("saved")).value("started").toBool()
                                              && !host.received.contains(QStringLiteral("--iq-capture")));
    const QVariantMap stale = builder.start(sys, &host, QStringLiteral("saved"), 3, 1);
    expect("a guarded start's refusal says superseded", !stale.value("started").toBool()
                                                            && stale.value("superseded").toBool()
                                                            && host.refusal == QStringLiteral("superseded"));
}

/* Issue #940: what a start with a capture needs beyond an ordinary start: a local receiver (the app receiver, written
 * last, decides it), nothing typed in either extra-arguments field, and a decode flag exactly as the mode picker writes
 * it; each reason names the field to clear. */
void
test_capture_route(void) {
    using dsd_qt::session_args_capture_route_error;
    SessionArgPrefs prefs;
    expect("a USB system records", session_args_capture_route_error(usb_system(), prefs).isEmpty());
    for (const auto& extra : QStringList{"-i /x/audio.wav", "--iq-info /x/other.iq", "--airspy-serial=0x1", " -Z "}) {
        QVariantMap sys = usb_system();
        sys["extraArgs"] = extra;
        expect(qPrintable(QStringLiteral("the system's extras refuse: %1").arg(extra)),
               session_args_capture_route_error(sys, prefs).contains(QStringLiteral("this system's Extra decoder")));
    }
    QVariantMap blank = usb_system();
    blank["extraArgs"] = QStringLiteral("   ");
    expect("blank extras are none", session_args_capture_route_error(blank, prefs).isEmpty());
    SessionArgPrefs appTyped;
    appTyped.extraArgs = QStringLiteral("-h");
    expect("the app's extras refuse, naming Settings",
           session_args_capture_route_error(usb_system(), appTyped).contains(QStringLiteral("in Settings")));
    expect(
        "the picker's thirteen flags (Util.js DECODE_MODES)",
        dsd_qt::session_args_recording_decode_flags()
            == QStringList({"", "-ft", "-mq", "-fs", "-fi", "-fn", "-fm", "-fd", "-fy", "-fz", "-fT", "-fA", "-fM"}));
    for (const auto& flag : dsd_qt::session_args_recording_decode_flags()) {
        QVariantMap sys = usb_system();
        sys["decodeFlag"] = flag;
        expect(qPrintable(QStringLiteral("a picker mode records: '%1'").arg(flag)),
               session_args_capture_route_error(sys, prefs).isEmpty());
    }
    for (const auto& flag : QStringList{"-fp", "-ft -O", "-f1", " -ft", "-fB"}) {
        QVariantMap sys = usb_system();
        sys["decodeFlag"] = flag;
        expect(qPrintable(QStringLiteral("not the picker's: '%1'").arg(flag)),
               session_args_capture_route_error(sys, prefs).contains(QStringLiteral("decode modes")));
    }
    for (const auto& source : QStringList{"udp", "tcp", "file"}) {
        QVariantMap sys{{QStringLiteral("sourceType"), source},
                        {QStringLiteral("port"), 7355},
                        {QStringLiteral("filePath"), QStringLiteral("/x/a.wav")}};
        expect(qPrintable(QStringLiteral("no local receiver: %1").arg(source)),
               !session_args_capture_route_error(sys, prefs).isEmpty());
    }
    QVariantMap airspy{{QStringLiteral("sourceType"), QStringLiteral("airspy")},
                       {QStringLiteral("freqMhz"), QStringLiteral("460.125")}};
    expect("an Airspy records", session_args_capture_route_error(airspy, prefs).isEmpty());
}

/* Issue #940: the builder's own last check refuses a recording start the route refuses, before the host and before the
 * store's admission; nothing is left for the next start. */
void
test_capture_record_route_refused(void) {
    CaptureHost host;
    const QString path = QStringLiteral("/data/I-Q captures/20261220-101500Z-0/dsdneo_20261220_101500Z.iq");
    dsd_qt::SessionArgsBuilder builder(nullptr);
    int admitted = 0;
    builder.setCaptureAdmission([&admitted](const QString&, int) {
        ++admitted;
        return QString();
    });
    QVariantMap typed = usb_system();
    typed["extraArgs"] = QStringLiteral("-i /x/audio.wav");
    const QVariantMap refused = builder.startRecording(typed, &host, path, 1024);
    expect("refused as a route", refused.value("error").toString() == QStringLiteral("iq-capture-route")
                                     && refused.value("errorText").toString().contains(QStringLiteral("Extra")));
    expect("before the host and the admission", host.calls.isEmpty() && admitted == 0);
    // The admission runs on the finished argv, just before the host: a start its build refuses never reaches it.
    QVariantMap unbuilt = usb_system();
    unbuilt["freqMhz"] = QStringLiteral("not a frequency");
    const QVariantMap badBuild = builder.startRecording(unbuilt, &host, path, 1024);
    expect("a build refusal comes first", !badBuild.value("ok").toBool() && admitted == 0 && host.calls.isEmpty());
    expect("an admitted start reaches the host once its argv is built",
           builder.startRecording(usb_system(), &host, path, 1024).value("started").toBool() && admitted == 1);
    expect("the next start carries none",
           builder.start(usb_system(), &host, QStringLiteral("saved")).value("started").toBool()
               && !host.received.contains(QStringLiteral("--iq-capture")));
}

/* Issue #940 (D3): the app owns where a capture goes and how large it gets, so a typed --iq-capture,
 * --iq-capture-format or --iq-capture-max-mb, in either form, refuses the start in every field it can be typed in and in
 * a scan list's; another option's value, a longer option name and typed --iq-replay stay usable. */
void
test_capture_typed_refused(void) {
    using dsd_qt::session_args_capture_extra_error;
    for (const auto& tokens :
         QStringList{"--iq-capture /x/a.iq", "--iq-capture=/x/a.iq", "--iq-capture-format cf32",
                     "--iq-capture-format=auto", "--iq-capture-max-mb 8", "--iq-capture-max-mb=8", "-Z --iq-capture a",
                     "--enc-lockout --iq-capture a", "-o -- --iq-capture a"}) {
        expect(qPrintable(QStringLiteral("refused: %1").arg(tokens)),
               session_args_capture_extra_error(tokens) == SessionArgsError::IqCaptureOption);
    }
    for (const auto& tokens : QStringList{"", "--iq-replay /x/a.iq.json", "--iq-replay=/x/a.iq", "--iq-loop",
                                          "--api-token --iq-capture", "--iq-capturex a", "--iq-capture-formats cf32",
                                          "-Z -- --iq-capture a", "--frame-log --iq-capture-max-mb"}) {
        expect(qPrintable(QStringLiteral("kept: %1").arg(tokens)),
               session_args_capture_extra_error(tokens) == SessionArgsError::None);
    }
    auto sys = usb_system();
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    sys["extraArgs"] = QStringLiteral("--iq-capture /x/a.iq");
    expect("a system's own extra options",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureOption);
    sys.remove("extraArgs");
    sys["decodeFlag"] = QStringLiteral("-fa --iq-capture-max-mb=4");
    expect("the decode flag",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureOption);
    sys.remove("decodeFlag");
    prefs.extraArgs = QStringLiteral("--iq-capture-format=cf32");
    expect("the app-wide extra options",
           session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureOption);
    QString scanError;
    expect("a scan list's extra options",
           dsd_qt::session_args_scan_build(sys, "851.375", "scan.csv", prefs, &scanError).isEmpty()
               && scanError == dsd_qt::session_args_error_text(SessionArgsError::IqCaptureOption));
    expect("the refusal points to Start and record I/Q",
           dsd_qt::session_args_error_text(SessionArgsError::IqCaptureOption)
               .contains(QStringLiteral("Start and record I/Q in the system's More menu on Listen")));
    prefs.extraArgs = QStringLiteral("--iq-replay /x/a.iq.json");
    QVariantMap file{{QStringLiteral("sourceType"), QStringLiteral("file")}};
    expect("a typed --iq-replay still starts a file system with no file",
           !session_args_build(file, prefs, &error).isEmpty() && error == SessionArgsError::None);
    dsd_qt::AppPrefs appPrefs;
    appPrefs.setExtraArgs(QStringLiteral("--iq-capture a"));
    const dsd_qt::SessionArgsBuilder builder(&appPrefs);
    const auto result = builder.build(usb_system());
    expect("the builder names it, the app's own field to mend",
           !result.value("ok").toBool() && result.value("error").toString() == QStringLiteral("iq-capture-option")
               && result.value("category").toString() == QStringLiteral("appExtras"));
    appPrefs.setExtraArgs(QString());
}

/* Issue #940 (B6): the typed -i that wins is the last one the decoder reads, in its argv order (the decode flag, the
 * system's extra options, then the app's), and the field it is in mends a refusal. */
void
test_capture_input_order(void) {
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    // The decoder's own order: the decode flag, the system's extra options, then the app's; the last -i wins.
    QVariantMap ordered = usb_system();
    ordered["decodeFlag"] = QStringLiteral("-fp -i /x/audio.wav");
    ordered["extraArgs"] = QStringLiteral("-i /x/capture.iq");
    expect("a capture after an audio -i is the input",
           session_args_build(ordered, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureFile);
    ordered["decodeFlag"] = QStringLiteral("-fp -i /x/capture.iq");
    ordered["extraArgs"] = QStringLiteral("-i /x/audio.wav");
    expect("an audio -i after a capture is the input",
           !session_args_build(ordered, prefs, &error).isEmpty() && error == SessionArgsError::None);
    QVariantMap overridden{{QStringLiteral("sourceType"), QStringLiteral("file")},
                           {QStringLiteral("filePath"), QStringLiteral("/x/a.iq")},
                           {QStringLiteral("extraArgs"), QStringLiteral("-i /x/audio.wav")}};
    expect("a typed -i over a capture recording does not save it (B6: whatever the mode)",
           session_args_build(overridden, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureFile);
    // Who mends it: the field whose -i wins.
    dsd_qt::AppPrefs ownerPrefs;
    ownerPrefs.setExtraArgs(QStringLiteral("-i /x/run.iq"));
    const dsd_qt::SessionArgsBuilder ownerBuilder(&ownerPrefs);
    const QVariantMap appOwned = ownerBuilder.preflightError(usb_system());
    expect("the app's extra options chose it: Settings mends it",
           appOwned.value("code").toString() == QStringLiteral("iq-capture-file")
               && appOwned.value("category").toString() == QStringLiteral("appExtras")
               && appOwned.value("message").toString().contains(QStringLiteral("Settings")));
    ownerPrefs.setExtraArgs(QString());
    QVariantMap systemTyped = usb_system();
    systemTyped["extraArgs"] = QStringLiteral("-i /x/run.iq");
    const QVariantMap systemOwned = ownerBuilder.preflightError(systemTyped);
    expect("the system's chose it: the source mends it",
           systemOwned.value("category").toString() == QStringLiteral("item"));
    expect("and is told to remove or replace that -i, not to pick a File recording",
           systemOwned.value("message").toString().contains(QStringLiteral("remove or replace that -i"))
               && !systemOwned.value("message").toString().contains(QStringLiteral("audio or symbol recording")));
    QVariantMap file{{QStringLiteral("sourceType"), QStringLiteral("file")},
                     {QStringLiteral("filePath"), QStringLiteral("/x/c.iq")}};
    expect("a File source's own capture keeps the File sentence",
           ownerBuilder.preflightError(file).value("message").toString().contains(QStringLiteral("audio or symbol")));
}

/* Issue #940 (B6): a file system whose recording is an I/Q capture, its data or its sidecar in any case, is refused with
 * its own reason instead of being read as raw audio; a name that merely contains ".iq" starts. */
void
test_capture_file_refused(void) {
    SessionArgPrefs prefs;
    SessionArgsError error = SessionArgsError::None;
    for (const auto& path : QStringList{"/x/cap.iq", "/x/cap.IQ", "/x/cap.iq.json", "/x/cap.Iq.JSON", "/x/a b.iq"}) {
        QVariantMap file{{QStringLiteral("sourceType"), QStringLiteral("file")}, {QStringLiteral("filePath"), path}};
        expect(qPrintable(QStringLiteral("refused: %1").arg(path)),
               session_args_build(file, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureFile);
    }
    for (const auto& path :
         QStringList{"/x/cap.iqx", "/x/cap.iq.wav", "/x/iq.bin", "/x/cap.json", "/x/cap.iq.json.bak"}) {
        QVariantMap file{{QStringLiteral("sourceType"), QStringLiteral("file")}, {QStringLiteral("filePath"), path}};
        expect(qPrintable(QStringLiteral("kept: %1").arg(path)),
               !session_args_build(file, prefs, &error).isEmpty() && error == SessionArgsError::None);
    }
    // The -i the typed fields choose, in either form and case, is the input too; a typed --iq-replay replays instead.
    for (const auto& extra : QStringList{"-i /tmp/run.iq", "-i/tmp/run.IQ.JSON", "-o null -i /x/a.iq"}) {
        QVariantMap file{{QStringLiteral("sourceType"), QStringLiteral("file")}, {QStringLiteral("extraArgs"), extra}};
        expect(qPrintable(QStringLiteral("a typed -i refused: %1").arg(extra)),
               session_args_build(file, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureFile);
        const dsd_qt::SessionArgsBuilder plain(nullptr);
        expect(qPrintable(QStringLiteral("before anything stops: %1").arg(extra)),
               plain.preflightError(file).value("code").toString() == QStringLiteral("iq-capture-file"));
    }
    QVariantMap serial = usb_system();
    serial["extraArgs"] = QStringLiteral("-i rtl:serial=radio.iq");
    session_args_build(serial, prefs, &error);
    expect("a device spec is no capture file, whatever its text", error != SessionArgsError::IqCaptureFile);
    for (const auto& extra :
         QStringList{"--iq-replay /x/a.iq.json", "--iq-replay=/x/a.iq -i /x/a.iq", "--frame-log /x/a.iq -i /x/a.wav"}) {
        QVariantMap file{{QStringLiteral("sourceType"), QStringLiteral("file")}, {QStringLiteral("extraArgs"), extra}};
        expect(qPrintable(QStringLiteral("kept: %1").arg(extra)),
               !session_args_build(file, prefs, &error).isEmpty() && error == SessionArgsError::None);
    }
    // A saved capture file is refused whatever the decode mode (an M17 mode still opens the file); a typed
    // --iq-replay, either form, replays instead.
    for (const auto& flag : QStringList{"-fB", "-fP", "-fU", "-fp", "-ft"}) {
        QVariantMap file{{QStringLiteral("sourceType"), QStringLiteral("file")},
                         {QStringLiteral("filePath"), QStringLiteral("/x/cap.iq.json")},
                         {QStringLiteral("decodeFlag"), flag}};
        expect(qPrintable(QStringLiteral("refused in mode %1").arg(flag)),
               session_args_build(file, prefs, &error).isEmpty() && error == SessionArgsError::IqCaptureFile);
        file["extraArgs"] = QStringLiteral("--iq-replay=/x/cap.iq.json");
        error = SessionArgsError::None;
        session_args_build(file, prefs, &error);
        expect(qPrintable(QStringLiteral("a typed replay starts in mode %1").arg(flag)),
               error != SessionArgsError::IqCaptureFile);
    }
    QVariantMap logged = usb_system();
    logged["extraArgs"] = QStringLiteral("--frame-log /x/a.iq");
    expect("another option's value is no input",
           !session_args_build(logged, prefs, &error).isEmpty() && error == SessionArgsError::None);
    SessionArgPrefs appTyped;
    appTyped.extraArgs = QStringLiteral("-i /x/a.iq");
    expect("the app's own typed -i too",
           session_args_build(usb_system(), appTyped, &error).isEmpty() && error == SessionArgsError::IqCaptureFile);
    expect("the sentence says what the file is",
           dsd_qt::session_args_error_text(SessionArgsError::IqCaptureFile).contains(QStringLiteral("I/Q capture")));
    const dsd_qt::SessionArgsBuilder builder(nullptr);
    const QVariantMap refused = builder.preflightError({{QStringLiteral("sourceType"), QStringLiteral("file")},
                                                        {QStringLiteral("filePath"), QStringLiteral("/x/c.iq")}});
    expect("the start's preflight refuses it before anything stops",
           refused.value("code").toString() == QStringLiteral("iq-capture-file"));
}

/* Every error value the builder can report has a sentence for the rejection UI (the Qt start error shows it), and
 * None has none: a value without its text would show an empty or generic start error. */
void
test_every_error_has_text() {
    const auto last = static_cast<int>(dsd_qt::SessionArgsErrorLast);
    expect("None has no text", dsd_qt::session_args_error_text(SessionArgsError::None).isEmpty());
    for (int value = static_cast<int>(SessionArgsError::None) + 1; value <= last; value++) {
        if (dsd_qt::session_args_error_text(static_cast<SessionArgsError>(value)).trimmed().isEmpty()) {
            DSD_FPRINTF(stderr, "FAIL: SessionArgsError %d has no error text\n", value);
            g_failures++;
        }
    }
    expect("the last error value is an I/Q capture start's own request (issue #940)",
           dsd_qt::SessionArgsErrorLast == SessionArgsError::IqCaptureRequest);
    expect("a value past the last one has no text",
           dsd_qt::session_args_error_text(static_cast<SessionArgsError>(last + 1)).isEmpty());
}

} // namespace

/* Issue #743 (D4 a): extra options that pick an I/Q stream input are refused with their own reason, whichever source
   the system saves: every check before the extras judges that saved source (its frequency, TETRA's bandwidth, -T and
   --auto-ppm the stream refuses), so the start would be judged, or die, as the wrong input. Both kinds, both spellings
   of -i, a system's own and the app-wide extras; another -i is not this refusal, nor is a spec that is an option's
   value rather than -i's. The start screen shows the reason. */
static void
test_iq_stream_extra_refused() {
    static const char* const k_extras[] = {
        "-i iqtcp:127.0.0.1:1234:240k:cs16",
        "-iiqudp:0.0.0.0:7355:48k:cu8",
        "-f1 -i iqudp:0.0.0.0:7355:48k:cu8:426.7M",
        /* The decoder lower-cases a known scheme at -i, so these open the same streams. */
        "-i IQTCP:127.0.0.1:1234:240k:cs16",
        "-iIqUdp:0.0.0.0:7355:48k:cu8",
    };
    for (const char* extra : k_extras) {
        auto sys = usb_system();
        sys["extraArgs"] = QString::fromLatin1(extra);
        SessionArgsError error = SessionArgsError::None;
        expect(extra, session_args_build(sys, SessionArgPrefs(), &error).isEmpty()
                          && error == SessionArgsError::FixedStreamInput);
        SessionArgPrefs prefs;
        prefs.extraArgs = QString::fromLatin1(extra);
        sys.remove("extraArgs");
        error = SessionArgsError::None;
        expect("app-wide extras",
               session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::FixedStreamInput);
    }
    auto network = usb_system();
    network["sourceType"] = "tcp";
    network["host"] = "127.0.0.1";
    network["port"] = 7355;
    network["extraArgs"] = "-i iqtcp:127.0.0.1:1234:240k:cs16";
    SessionArgsError error = SessionArgsError::None;
    expect("a network system's extras", session_args_build(network, SessionArgPrefs(), &error).isEmpty()
                                            && error == SessionArgsError::FixedStreamInput);

    auto sys = usb_system();
    sys["extraArgs"] = "-i rtl:0:851.375M";
    error = SessionArgsError::None;
    (void)session_args_build(sys, SessionArgPrefs(), &error);
    expect("another -i is not refused as a stream", error != SessionArgsError::FixedStreamInput);
    sys["extraArgs"] = "-w iqtcp:capture.wav";
    error = SessionArgsError::None;
    (void)session_args_build(sys, SessionArgPrefs(), &error);
    expect("an option's value is no -i", error != SessionArgsError::FixedStreamInput);

    static const QString kIqText =
        QStringLiteral("An I/Q stream input is not available from saved systems yet. Run dsd-neo from the command "
                       "line, or remove the -i option from the extra decoder arguments.");
    QString message;
    error = SessionArgsError::None;
    auto extras = usb_system();
    extras["extraArgs"] = "-i iqtcp:127.0.0.1:1234:240k:cs16";
    expect("the reason says what to do",
           session_args_build(extras, SessionArgPrefs(), &error, &message).isEmpty() && message == kIqText);
    expect("the code's own text names both inputs",
           dsd_qt::session_args_error_text(SessionArgsError::FixedStreamInput).contains(QStringLiteral("IF audio")));
    dsd_qt::AppPrefs appPrefs;
    appPrefs.setExtraArgs(QStringLiteral("-i iqtcp:127.0.0.1:1234:240k:cs16"));
    const dsd_qt::SessionArgsBuilder builder(&appPrefs);
    const auto result = builder.build(usb_system());
    expect("the builder names the refusal for the start screen",
           !result.value("ok").toBool() && result.value("error").toString() == QStringLiteral("fixed-stream-input")
               && result.value("errorText").toString() == kIqText);
    appPrefs.setExtraArgs(QString());
}

/* Issue #947 (D5): a saved system cannot start a receiver's IF audio input: extra options that pick one (-i ifaudio in
   any case or form, alone or with fields, attached to -i), the system's or the app's, are refused with the IF audio
   input named; so is a file source whose path the decoder would open as one (ifaudio:..., or ifaudio alone, any case),
   or as an I/Q stream (iqtcp: / iqudp:). A file named ./ifaudio, or ifaudio.wav, is a file. */
static void
test_if_audio_input_refused() {
    static const QString kIfText =
        QStringLiteral("An IF audio input is not available from saved systems. Run dsd-neo from the command line, or "
                       "remove the -i option from the extra decoder arguments.");
    static const char* const k_extras[] = {
        "-i ifaudio",
        "-i IFAUDIO",
        "-iifaudio:851M",
        "-f1 -i IfAudio::Receiver",
    };
    for (const char* extra : k_extras) {
        auto sys = usb_system();
        sys["extraArgs"] = QString::fromLatin1(extra);
        SessionArgsError error = SessionArgsError::None;
        QString message;
        expect(extra, session_args_build(sys, SessionArgPrefs(), &error, &message).isEmpty()
                          && error == SessionArgsError::FixedStreamInput && message == kIfText);
        /* The start's preflight (asked before any USB request) gives the same reason. */
        message.clear();
        expect("the preflight refuses IF extras",
               session_args_preflight_error(sys, SessionArgPrefs(), &message) == SessionArgsError::FixedStreamInput
                   && message == kIfText);
        SessionArgPrefs prefs;
        prefs.extraArgs = QString::fromLatin1(extra);
        sys.remove("extraArgs");
        error = SessionArgsError::None;
        expect("app-wide IF extras",
               session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::FixedStreamInput);
        expect("the preflight refuses app-wide IF extras",
               session_args_preflight_error(sys, prefs, nullptr) == SessionArgsError::FixedStreamInput);
    }

    static const struct {
        const char* path;
        const char* names;
    } k_paths[] = {
        {"ifaudio:851M:Receiver", "an IF audio input (ifaudio:)"},
        {"IFAUDIO", "an IF audio input (ifaudio:)"},
        {"iqtcp:127.0.0.1:1234:240k:cs16", "an I/Q stream (iqtcp: or iqudp:)"},
        {"IQUDP:0.0.0.0:7355:48k:cu8", "an I/Q stream (iqtcp: or iqudp:)"},
    };

    for (const auto& p : k_paths) {
        QVariantMap file;
        file["sourceType"] = "file";
        file["filePath"] = QString::fromLatin1(p.path);
        file["decodeFlag"] = "-fa";
        SessionArgsError error = SessionArgsError::None;
        QString message;
        expect(p.path, session_args_build(file, SessionArgPrefs(), &error, &message).isEmpty()
                           && error == SessionArgsError::FixedStreamInput
                           && message.contains(QString::fromLatin1(p.names)));
        /* The preflight names the input before it judges the file's mode (an AM file, here). */
        file["decodeFlag"] = "-fM";
        message.clear();
        expect("the preflight names the file path's input",
               session_args_preflight_error(file, SessionArgPrefs(), &message) == SessionArgsError::FixedStreamInput
                   && message.contains(QString::fromLatin1(p.names)));
    }
    for (const char* path : {"./ifaudio", "ifaudio.wav", "/recordings/iqtcp.wav"}) {
        QVariantMap file;
        file["sourceType"] = "file";
        file["filePath"] = QString::fromLatin1(path);
        file["decodeFlag"] = "-fa";
        SessionArgsError error = SessionArgsError::None;
        const QStringList args = session_args_build(file, SessionArgPrefs(), &error);
        const qsizetype at = args.indexOf(QStringLiteral("-i"));
        expect(path, error == SessionArgsError::None && at >= 0 && at + 1 < args.size()
                         && args.at(at + 1) == QString::fromLatin1(path));
    }
    /* A stored relative path starting with '-' reaches the decoder as ./-name, which it takes as that file (issue
       #1037: a path value starting with '-' is refused, as a swallowed option could be one); others stay as stored. */
    {
        QVariantMap dashed;
        dashed["sourceType"] = "file";
        dashed["filePath"] = "-capture.wav";
        dashed["decodeFlag"] = "-fa";
        dashed["chanCsvPath"] = "-chan.csv";
        dashed["srcCsvPath"] = "/data/-src.csv";
        SessionArgsError error = SessionArgsError::None;
        const QStringList args = session_args_build(dashed, SessionArgPrefs(), &error);
        const qsizetype in = args.indexOf(QStringLiteral("-i"));
        const qsizetype chan = args.indexOf(QStringLiteral("-C"));
        const qsizetype src = args.indexOf(QStringLiteral("--src-csv"));
        expect("a dash-leading stored file path is written ./-name",
               error == SessionArgsError::None && in >= 0 && in + 1 < args.size()
                   && args.at(in + 1) == QStringLiteral("./-capture.wav") && chan >= 0 && chan + 1 < args.size()
                   && args.at(chan + 1) == QStringLiteral("./-chan.csv") && src >= 0 && src + 1 < args.size()
                   && args.at(src + 1) == QStringLiteral("/data/-src.csv"));
    }
    dsd_qt::AppPrefs appPrefs;
    const dsd_qt::SessionArgsBuilder builder(&appPrefs);
    QVariantMap file;
    file["sourceType"] = "file";
    file["filePath"] = "ifaudio:851M";
    file["decodeFlag"] = "-fa";
    const auto result = builder.build(file);
    expect("the builder names the IF audio input for the start screen",
           !result.value("ok").toBool() && result.value("error").toString() == QStringLiteral("fixed-stream-input")
               && result.value("errorText").toString().contains(QStringLiteral("an IF audio input (ifaudio:)")));
}

static void
test_radio_settings_args() {
    auto system = usb_system();
    system["sourceType"] = "rtltcp";
    system["host"] = "127.0.0.1";
    system["port"] = 1234;
    system["decodeFlag"] = "-fA";
    system["extraArgs"] = "-f1 -mg --squelch=-80";
    SessionArgPrefs prefs;
    prefs.extraArgs = "-mq --squelch off";
    const auto legacy = session_args_build(system, prefs, nullptr);
    expect("advanced-option baseline is valid", !legacy.isEmpty());
    system["radioSettings"] = QVariantMap{};
    expect("legacy systems keep their argument order", session_args_build(system, prefs, nullptr) == legacy);
    for (const auto& sql : QStringList{"-65", "off", "auto+12", "noise+8", "1"}) {
        system["radioSettings"] = QVariantMap{{"decodeFlag", "-fA"}, {"modulation", 0}, {"squelch", sql}};
        const auto args = session_args_build(system, prefs, nullptr);
        expect("confirmed controls override old system and global extras in decoder/modulation/squelch order",
               args == legacy + QStringList{"-ma", "-fA", "-mc", "--squelch", sql});
    }
    system["decodeFlag"] = "";
    system["radioSettings"] = QVariantMap{{"decodeFlag", ""}};
    const auto automatic = session_args_build(system, prefs, nullptr);
    expect("Auto clears any old manual modulation lock and explicitly resets the decoder",
           automatic.mid(automatic.size() - 2) == QStringList{"-ma", "-fa"});
    system["decodeFlag"] = "-fA";
    for (const auto& bad : QList<QVariant>{QStringLiteral("--show-keys"), QVariantMap{{"modulation", -1}},
                                           QVariantMap{{"squelch", "noise+99"}}, QVariantMap{{"decodeFlag", "-fM"}}}) {
        system["radioSettings"] = bad;
        SessionArgsError error = SessionArgsError::None;
        expect("malformed or inconsistent saved controls cannot bypass start validation",
               session_args_build(system, prefs, &error).isEmpty() && error == SessionArgsError::UnsafeOption);
    }
}

/* Grouped hex key material (issue reports: byte-spaced, NBSP, '-'/':' groups, 0X) is the key the decoder takes, on
   every hex type and in argv; decimal keys keep their own form. The profile protocol rule is shared with QML. */
static void
test_grouped_hex_keys() {
    const QString plain = QStringLiteral("0123456789ABCDEF0000000000000000FEDCBA98765432101122334455667788");
    QString grouped = QStringLiteral("0X");
    for (int at = 0; at < plain.size(); at += 2) {
        if (at) {
            grouped += at % 16 == 0 ? QChar(0x00A0) : at % 8 == 0 ? QChar('-') : at % 4 == 0 ? QChar(':') : QChar(' ');
        }
        grouped += plain.mid(at, 2).toLower();
    }
    expect("grouped hex normalises", dsd_qt::session_args_key_hex_normalize(grouped) == plain);
    expect("Unicode spaces normalise", dsd_qt::session_args_key_hex_normalize(QStringLiteral("0x12") + QChar(0x2009)
                                                                              + "ab" + QChar(0x3000) + "CD\t")
                                           == "12ABCD");
    expect("grouped hex is valid", dsd_qt::session_args_key_valid("hex", grouped)
                                       && dsd_qt::session_args_key_valid("m17Aes", grouped)
                                       && dsd_qt::session_args_key_valid("rc4", "12:34-56 78"));
    expect("hex types normalise", dsd_qt::session_args_key_value_normalize("m17Scrambler", "0X12-34") == "1234"
                                      && dsd_qt::session_args_key_value_normalize("hex", grouped) == plain);
    // Decimal kinds: trimmed only, no grouping (baseline).
    expect("decimal keys trim", dsd_qt::session_args_key_value_normalize("basic", " 73 ") == "73");
    expect("decimal keys take no grouping",
           !dsd_qt::session_args_key_valid("basic", "1-2") && !dsd_qt::session_args_key_valid("scrambler", "1:2"));
    auto sys = usb_system();
    sys["encKeyType"] = "hex";
    sys["encKeyValue"] = grouped;
    SessionArgsError error = SessionArgsError::None;
    const auto args = session_args_build(sys, SessionArgPrefs(), &error);
    const auto at = args.indexOf("-H");
    expect("grouped key starts as plain hex",
           error == SessionArgsError::None && at >= 0 && args.value(at + 1) == plain);

    // EncryptionEditor's protocol rule in C++: a grouped NXDN AES-256 key is accepted, a grouped 10-digit P25 key is
    // not. The four-argument form QML already calls stays.
    dsd_qt::SessionArgsBuilder builder(nullptr);
    expect("grouped NXDN AES-256 accepted", builder.keyError("hex", grouped, "", 0, "nxdn").isEmpty());
    expect("grouped 10-digit P25 hex refused",
           builder.keyError("hex", "12 34-56:78 90", "", 0, "p25") == "P25 AES needs 32 or 64 hex digits.");
    expect("NXDN AES needs 64 digits",
           builder.keyError("hex", QString(32, 'A'), "", 0, "nxdn") == "NXDN AES needs 64 hex digits.");
    expect("no protocol, no protocol rule", builder.keyError("hex", "12 34-56:78 90", "", 0).isEmpty()
                                                && builder.keyError("hex", "12 34-56:78 90", "", 0, "dmr").isEmpty());
    expect("shape errors still apply", builder.keyError("hex", QString(11, 'A'), "", 0, "dmr")
                                           == dsd_qt::session_args_error_text(SessionArgsError::KeyHex));
    expect("QML keeps the four-argument keyError",
           dsd_qt::SessionArgsBuilder::staticMetaObject.indexOfMethod("keyError(QString,QString,QString,int)") >= 0
               && dsd_qt::SessionArgsBuilder::staticMetaObject.indexOfMethod(
                      "keyError(QString,QString,QString,int,QString)")
                      >= 0);
}

/* Issue #697: one session over several lists is the first list's receiver and options with one --trunk-scan per
   list, in order, and nothing else of the others; the extra options still may not add a list of their own. */
static void
test_scan_lists_argv(void) {
    QVariantMap list{{"sourceType", "rtltcp"}, {"host", "10.0.2.2"},      {"port", 1234},
                     {"gainDb", 20},           {"voiceOnly", true},       {"skipSilent", true},
                     {"defaultDwellMs", 2500}, {"groupCsvPath", "/g.csv"}};
    SessionArgPrefs prefs;
    prefs.extraArgs = QStringLiteral("-N");
    QString error;
    const QStringList one = dsd_qt::session_args_scan_build(list, "851.375", "/a.csv", prefs, &error);
    expect("one list builds", error.isEmpty() && !one.isEmpty());
    expect("one list is the same argv through the list builder",
           dsd_qt::session_args_scan_build_lists(list, "851.375", {"/a.csv"}, prefs, &error) == one);
    expect("one list names one --trunk-scan", one.count(QStringLiteral("--trunk-scan")) == 1);
    const QStringList three =
        dsd_qt::session_args_scan_build_lists(list, "851.375", {"/a.csv", "/b.csv", "/c.csv"}, prefs, &error);
    expect("three lists build", error.isEmpty() && !three.isEmpty());
    expect("three lists name three --trunk-scan", three.count(QStringLiteral("--trunk-scan")) == 3);
    const qsizetype first = three.indexOf(QStringLiteral("--trunk-scan"));
    expect("the lists follow one another, in order",
           first > 0
               && three.mid(first, 6)
                      == QStringList({"--trunk-scan", "/a.csv", "--trunk-scan", "/b.csv", "--trunk-scan", "/c.csv"}));
    QStringList withoutLists = three;
    withoutLists.remove(first + 2, 4);
    expect("everything else is the first list's argv", withoutLists == one);
    expect("the receiver and options appear once", three.count(QStringLiteral("-i")) == 1
                                                       && three.count(QStringLiteral("-G")) == 1
                                                       && three.count(QStringLiteral("--trunk-scan-dwell-ms")) == 1
                                                       && three.count(QStringLiteral("--scan-voice-only")) == 1
                                                       && three.count(QStringLiteral("--scan-skip-silent")) == 1);
    expect("the extra options come last", three.constLast() == QStringLiteral("-N"));
    expect("a list with both switches on sends no off flag",
           three.count(QStringLiteral("--no-scan-skip-silent")) == 0
               && three.count(QStringLiteral("--no-scan-voice-only")) == 0);
    /* Voice only off, or a list saved without it, says so too, over a config file the extra options load. */
    QVariantMap anyCall = list;
    anyCall["voiceOnly"] = false;
    QStringList voiceOff = dsd_qt::session_args_scan_build(anyCall, "851.375", "/a.csv", prefs, &error);
    expect("a list with voice-only off sends the off flag, once",
           !voiceOff.contains("--scan-voice-only") && voiceOff.count(QStringLiteral("--no-scan-voice-only")) == 1);
    anyCall.remove("voiceOnly");
    voiceOff = dsd_qt::session_args_scan_build(anyCall, "851.375", "/a.csv", prefs, &error);
    expect("a list without voice-only sends the off flag, once",
           !voiceOff.contains("--scan-voice-only") && voiceOff.count(QStringLiteral("--no-scan-voice-only")) == 1);
    /* Issue #834: skip-silent is off unless the list turns it on, and a list saved before it existed reads as off. The
       box owns the setting, so off is said over a config file the extra options load (UI_QT_SESSION_ARGS_PARSE). */
    QVariantMap quiet = list;
    quiet["skipSilent"] = false;
    QStringList off = dsd_qt::session_args_scan_build(quiet, "851.375", "/a.csv", prefs, &error);
    expect("a list with skip-silent off sends the off flag, once",
           !off.contains("--scan-skip-silent") && off.count(QStringLiteral("--no-scan-skip-silent")) == 1);
    quiet.remove("skipSilent");
    off = dsd_qt::session_args_scan_build(quiet, "851.375", "/a.csv", prefs, &error);
    expect("a list without the setting sends the off flag, once",
           !off.contains("--scan-skip-silent") && off.count(QStringLiteral("--no-scan-skip-silent")) == 1);
    QStringList nine;
    for (int i = 0; i < 9; ++i) {
        nine << QStringLiteral("/%1.csv").arg(i);
    }
    expect("nine lists are refused",
           dsd_qt::session_args_scan_build_lists(list, "851.375", nine, prefs, &error).isEmpty()
               && error == QStringLiteral("Scan from 1 to 8 lists at once."));
    expect("no list is refused",
           dsd_qt::session_args_scan_build_lists(list, "851.375", {}, prefs, &error).isEmpty() && !error.isEmpty());
    for (const char* extra :
         {"--trunk-scan /x.csv", "--trunk-scan=/x.csv", "--trunk-scan-off /x.csv", "--trunk-scan-off=/x.csv"}) {
        prefs.extraArgs = QString::fromUtf8(extra);
        expect(extra,
               dsd_qt::session_args_scan_build_lists(list, "851.375", {"/a.csv", "/b.csv"}, prefs, &error).isEmpty()
                   && error == dsd_qt::session_args_error_text(SessionArgsError::UnsafeOption));
    }
}

/* Issue #697: which list can join a session, after the app-wide defaults and path resolution, and the first
   setting that keeps one out, in order. */
static void
test_scan_join_conflict(void) {
    using dsd_qt::session_args_scan_join_conflict;
    expect("the engine's dwell and hold defaults",
           dsd_qt::SessionArgsScanDwellDefaultMs == DSD_TRUNK_SCAN_IDLE_DWELL_DEFAULT_MS
               && dsd_qt::SessionArgsScanHoldDefaultMs == DSD_TRUNK_SCAN_ACTIVITY_HOLD_DEFAULT_MS);
    SessionArgPrefs prefs;
    prefs.gainDb = 30;
    prefs.ppm = 2;
    prefs.bandwidthKhz = 24;
    prefs.biasTee = false;
    const QVariantMap base{{"sourceType", "usb"}, {"gainDb", -1},       {"ppm", ""},           {"bandwidthKhz", -1},
                           {"biasTee", -1},       {"voiceOnly", false}, {"skipSilent", false}, {"defaultDwellMs", 0},
                           {"defaultHoldMs", 0},  {"groupCsvPath", ""}, {"srcCsvPath", ""}};
    expect("a list joins itself", session_args_scan_join_conflict(base, base, prefs).isEmpty());
    const auto with = [&base](const QVariantMap& changes) {
        QVariantMap list = base;
        for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
            list.insert(it.key(), it.value());
        }
        return list;
    };
    const auto conflict = [&](const QVariantMap& a, const QVariantMap& b) {
        return session_args_scan_join_conflict(a, b, prefs);
    };
    /* Defaults against the same value written out: one setting. */
    expect("default gain vs the same explicit gain", conflict(base, with({{"gainDb", 30}})).isEmpty());
    expect("default PPM vs the same explicit PPM, with a sign", conflict(base, with({{"ppm", "+2"}})).isEmpty());
    expect("default bandwidth vs the same explicit bandwidth", conflict(base, with({{"bandwidthKhz", 24}})).isEmpty());
    expect("a bandwidth the radio runs at the same rate",
           conflict(with({{"bandwidthKhz", 36}}), with({{"bandwidthKhz", 48}})).isEmpty());
    expect("default bias tee vs explicit off", conflict(base, with({{"biasTee", 0}})).isEmpty());
    expect("default dwell vs the engine's", conflict(base, with({{"defaultDwellMs", 3000}})).isEmpty());
    expect("default hold vs the engine's", conflict(base, with({{"defaultHoldMs", 1200}})).isEmpty());
    QVariantMap unset = base;
    unset.remove("skipSilent");
    expect("a list saved before skip-silent existed joins one with it off", conflict(base, unset).isEmpty());
    expect("a list saved before the RTL-SDR serial existed joins one with none",
           conflict(base, with({{"rtlSerial", ""}})).isEmpty());
    expect("the same RTL-SDR serial joins",
           conflict(with({{"rtlSerial", "00000001"}}), with({{"rtlSerial", "00000001"}})).isEmpty());

    /* Every setting, each alone. */
    const struct {
        QVariantMap a;
        QVariantMap b;
        const char* want;
    } cases[] = {
        {base, with({{"sourceType", "rtltcp"}, {"host", "h"}, {"port", 1234}}), "Different radio source"},
        {with({{"sourceType", "rtltcp"}, {"host", "a"}, {"port", 1234}}),
         with({{"sourceType", "rtltcp"}, {"host", "b"}, {"port", 1234}}), "Different radio source"},
        {with({{"sourceType", "rtltcp"}, {"host", "a"}, {"port", 1234}}),
         with({{"sourceType", "rtltcp"}, {"host", "a"}, {"port", 1235}}), "Different radio source"},
        {with({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "A1"}}}}),
         with({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "B2"}}}}), "Different radio source"},
        /* An RTL-SDR by its serial, matched exactly as the decoder opens it; none is the first device. */
        {base, with({{"rtlSerial", "00000001"}}), "Different radio source"},
        {with({{"rtlSerial", "00000001"}}), with({{"rtlSerial", "00000002"}}), "Different radio source"},
        {with({{"rtlSerial", "abc"}}), with({{"rtlSerial", "ABC"}}), "Different radio source"},
        {base, with({{"gainDb", 31}}), "Different gain"},
        {base, with({{"gainDb", 0}}), "Different gain"},
        {base, with({{"ppm", "3"}}), "Different PPM correction"},
        {base, with({{"bandwidthKhz", 48}}), "Different bandwidth"},
        {base, with({{"biasTee", 1}}), "Different bias tee"},
        {with({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "A1"}, {"lna_gain", 5}}}}),
         with({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "A1"}, {"lna_gain", 6}}}}),
         "Different Airspy settings"},
        {with({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "A1"}}}}),
         with({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "A1"}, {"bias_tee", 1}}}}),
         "Different Airspy settings"},
        {base, with({{"voiceOnly", true}}), "Different voice-only setting"},
        {base, with({{"skipSilent", true}}), "Different skip-silent setting"},
        {with({{"skipSilent", true}}), base, "Different skip-silent setting"},
        {base, with({{"defaultDwellMs", 2000}}), "Different default dwell"},
        {base, with({{"defaultHoldMs", 900}}), "Different default hold"},
        {base, with({{"groupCsvPath", "/lists/groups.csv"}}), "Different fallback talkgroups"},
        {with({{"groupCsvPath", "/lists/a.csv"}}), with({{"groupCsvPath", "/lists/b.csv"}}),
         "Different fallback talkgroups"},
        {base, with({{"srcCsvPath", "/lists/aliases.csv"}}), "Different source aliases"},
    };

    for (const auto& c : cases) {
        const QString got = conflict(c.a, c.b);
        if (got != QLatin1String(c.want)) {
            DSD_FPRINTF(stderr, "join: got '%s' want '%s'\n", got.toUtf8().constData(), c.want);
        }
        expect(c.want, got == QLatin1String(c.want));
    }
    /* A setting the source leaves out of its argv keeps no list out: an Airspy spec carries no RTL gain or PPM, and a
       network or file source no gain, PPM or bandwidth. The same settings still differ between two RTL lists. */
    const QVariantMap airspyList{{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "A1"}}}};
    const auto withIn = [&with](const QVariantMap& source, const QVariantMap& changes) {
        QVariantMap list = with(source);
        for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
            list.insert(it.key(), it.value());
        }
        return list;
    };
    expect(
        "two Airspy lists with different stored RTL gain and PPM join",
        conflict(withIn(airspyList, {{"gainDb", 10}, {"ppm", "4"}}), withIn(airspyList, {{"gainDb", 40}, {"ppm", ""}}))
            .isEmpty());
    expect("two Airspy lists with different bandwidths do not",
           conflict(withIn(airspyList, {{"bandwidthKhz", 24}}), withIn(airspyList, {{"bandwidthKhz", 96}}))
               == QStringLiteral("Different bandwidth"));
    const QVariantMap udpList{{"sourceType", "udp"}, {"port", 7355}};
    expect("two UDP lists with different stored gain, PPM and bandwidth join",
           conflict(withIn(udpList, {{"gainDb", 10}, {"ppm", "4"}, {"bandwidthKhz", 24}}),
                    withIn(udpList, {{"gainDb", 40}, {"ppm", "-3"}, {"bandwidthKhz", 48}}))
               .isEmpty());
    expect("two RTL lists with different gain do not",
           conflict(with({{"gainDb", 10}}), with({{"gainDb", 40}})) == QStringLiteral("Different gain"));
    expect("two rtl_tcp lists with different PPM do not",
           conflict(with({{"sourceType", "rtltcp"}, {"host", "h"}, {"port", 1}, {"ppm", "1"}}),
                    with({{"sourceType", "rtltcp"}, {"host", "h"}, {"port", 1}, {"ppm", "5"}}))
               == QStringLiteral("Different PPM correction"));
    /* Airspy settings after the engine's defaults: unset and set to the default are one; a switch as true or 1. */
    const auto airspy = [&with](const QVariantMap& native) {
        QVariantMap settings{{"serial", "A1"}};
        for (auto it = native.cbegin(); it != native.cend(); ++it) {
            settings.insert(it.key(), it.value());
        }
        return with({{"sourceType", "airspy"}, {"airspy", settings}});
    };
    expect("an unset Airspy setting is its default", conflict(airspy({}), airspy({{"lna_gain", 1},
                                                                                  {"mixer_gain", 5},
                                                                                  {"gain_mode", "sensitivity"},
                                                                                  {"sensitivity_gain", 10},
                                                                                  {"lna_agc", false},
                                                                                  {"bias_tee", 0},
                                                                                  {"sample_rate", 0}}))
                                                         .isEmpty());
    expect("a switch is one setting however it is written",
           conflict(airspy({{"lna_agc", true}}), airspy({{"lna_agc", "1"}})).isEmpty());
    expect("a gain mode is one setting in any case",
           conflict(airspy({{"gain_mode", "Linearity"}}), airspy({{"gain_mode", "linearity"}})).isEmpty());
    expect("a sample rate of auto is the default rate",
           conflict(airspy({{"sample_rate", "auto"}}), airspy({})).isEmpty()
               && conflict(airspy({{"sample_rate", "Auto"}}), airspy({{"sample_rate", 0}})).isEmpty());
    expect("an auto rate is not a set rate",
           conflict(airspy({{"sample_rate", "auto"}}), airspy({{"sample_rate", 3000000}}))
               == QStringLiteral("Different Airspy settings"));
    expect("a switch in the engine's words",
           conflict(airspy({{"bias_tee", "off"}}), airspy({})).isEmpty()
               && conflict(airspy({{"bias_tee", "No"}}), airspy({{"bias_tee", false}})).isEmpty()
               && conflict(airspy({{"lna_agc", "on"}}), airspy({{"lna_agc", 1}})).isEmpty()
               && conflict(airspy({{"mixer_agc", "YES"}}), airspy({{"mixer_agc", true}})).isEmpty());
    expect("a value other than the default differs",
           conflict(airspy({}), airspy({{"vga_gain", 6}})) == QStringLiteral("Different Airspy settings"));
    expect("a switch away from its default differs",
           conflict(airspy({}), airspy({{"mixer_agc", true}})) == QStringLiteral("Different Airspy settings"));
    /* Resolution: a host's case and blanks, an Airspy serial's case, a relative path and one with "..". */
    expect("a host is matched as the argv sends it",
           conflict(with({{"sourceType", "rtltcp"}, {"host", " Radio.lan "}, {"port", 1234}}),
                    with({{"sourceType", "rtltcp"}, {"host", "radio.lan"}, {"port", "1234"}}))
               .isEmpty());
    expect("an Airspy serial without case",
           conflict(with({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "a1"}}}}),
                    with({{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "A1"}}}}))
               .isEmpty());
    const QString cwd = QDir::currentPath();
    expect(
        "a relative path and its absolute form are one file",
        conflict(with({{"srcCsvPath", "aliases.csv"}}), with({{"srcCsvPath", cwd + "/sub/../aliases.csv"}})).isEmpty());
    /* The first that differs is named, in the documented order. */
    expect("the first difference wins",
           conflict(base, with({{"gainDb", 31}, {"voiceOnly", true}, {"srcCsvPath", "/x"}}))
               == QStringLiteral("Different gain"));
    expect("voice-only is named before skip-silent", conflict(base, with({{"voiceOnly", true}, {"skipSilent", true}}))
                                                         == QStringLiteral("Different voice-only setting"));
    expect("skip-silent is named before the default dwell",
           conflict(base, with({{"skipSilent", true}, {"defaultDwellMs", 2000}}))
               == QStringLiteral("Different skip-silent setting"));
    /* An app default changes what an unset field means for both lists alike. */
    prefs.gainDb = 31;
    expect("an unset gain follows the app default", conflict(base, with({{"gainDb", 31}})).isEmpty());
}

/* Issue #834: a saved system runs -Y when its decode flag says so (a RadioReference conventional system), so its own
   or the app's extra options may turn skip-silent on or off; only a scan list, which has its own checkbox, refuses
   them. */
static void
test_saved_system_skip_silent_extra(void) {
    for (const auto& token : {QStringLiteral("--scan-skip-silent"), QStringLiteral("--no-scan-skip-silent")}) {
        expect("the shared gate takes a skip-silent option", dsd_qt::session_args_extra_safe(token));
        expect("the scan gate refuses it", !dsd_qt::session_args_scan_extra_safe(token));
        auto sys = usb_system();
        sys.insert(QStringLiteral("decodeFlag"), QStringLiteral("-ft -Y"));
        sys.insert(QStringLiteral("extraArgs"), token);
        SessionArgsError error = SessionArgsError::None;
        const QStringList own = session_args_build(sys, SessionArgPrefs(), &error);
        expect("a -Y system's own skip-silent option is passed",
               error == SessionArgsError::None && own.contains(token) && own.contains(QStringLiteral("-Y")));
        sys.remove(QStringLiteral("extraArgs"));
        SessionArgPrefs prefs;
        prefs.extraArgs = token;
        const QStringList app = session_args_build(sys, prefs, &error);
        expect("the app's skip-silent option is passed to a -Y system",
               error == SessionArgsError::None && app.contains(token));
        QString why;
        expect("a scan list's session refuses it",
               dsd_qt::session_args_scan_build(usb_system(), QStringLiteral("851.012500"), QStringLiteral("/t/a.csv"),
                                               prefs, &why)
                       .isEmpty()
                   && why == dsd_qt::session_args_error_text(SessionArgsError::UnsafeOption));
    }
}

/* Issue #644: a scan list starts held on one of its rows only through session_args_with_scan_hold(), which the
   frontend calls once for the start that asked for it. The option never comes from extra arguments, which are saved
   with a system or the app and would hold every start after it. */
static void
test_scan_hold_option(void) {
    for (const auto& token : {QStringLiteral("--trunk-scan-hold er-desk"), QStringLiteral("--trunk-scan-hold=er-desk"),
                              QStringLiteral("-F --trunk-scan-hold")}) {
        expect("the shared gate refuses a start hold in extra options", !dsd_qt::session_args_extra_safe(token));
        expect("the scan gate refuses it too", !dsd_qt::session_args_scan_extra_safe(token));
        auto sys = usb_system();
        sys["extraArgs"] = token;
        SessionArgsError error = SessionArgsError::None;
        expect("a saved system's extra start hold refuses argv",
               session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::UnsafeOption);
        sys.remove("extraArgs");
        SessionArgPrefs prefs;
        prefs.extraArgs = token;
        expect("the app's extra start hold refuses argv",
               session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::UnsafeOption);
        QString why;
        expect("a scan list's session refuses it",
               dsd_qt::session_args_scan_build(usb_system(), QStringLiteral("851.012500"), QStringLiteral("/t/a.csv"),
                                               prefs, &why)
                       .isEmpty()
                   && why == dsd_qt::session_args_error_text(SessionArgsError::UnsafeOption));
    }
    expect("an option that only begins alike is not refused",
           dsd_qt::session_args_extra_safe(QStringLiteral("--trunk-scan-holdover")));

    SessionArgPrefs prefs;
    /* Issue #899 (B17): a bare "--" ends the options, so extra options never carry one; a "--" that is an option's
       value is still passed as it is, after the hold. */
    prefs.extraArgs = QStringLiteral("-F -- operand");
    QString why;
    expect("a scan list's extra options refuse a bare \"--\"",
           dsd_qt::session_args_scan_build_lists(usb_system(), QStringLiteral("851.012500"),
                                                 {QStringLiteral("/t/a.csv")}, prefs, &why)
                   .isEmpty()
               && why == dsd_qt::session_args_error_text(SessionArgsError::ExtraIncomplete));
    prefs.extraArgs = QStringLiteral("-F --api-token --");
    const QStringList args =
        dsd_qt::session_args_scan_build_lists(usb_system(), QStringLiteral("851.012500"),
                                              {QStringLiteral("/t/a.csv"), QStringLiteral("/t/b.csv")}, prefs, &why);
    expect("the scan argv builds", !args.isEmpty() && why.isEmpty());
    const QStringList held = dsd_qt::session_args_with_scan_hold(args, QStringLiteral("er-desk"));
    const qsizetype at = held.indexOf(QStringLiteral("--trunk-scan-hold"));
    expect("the hold follows the last list, before the extra options and their \"--\"",
           at == args.lastIndexOf(QStringLiteral("--trunk-scan")) + 2 && held.value(at + 1) == QStringLiteral("er-desk")
               && at < held.indexOf(QStringLiteral("--")) && held.size() == args.size() + 2);
    expect("the hold's id is passed as it is, even one spelled like an option",
           dsd_qt::session_args_with_scan_hold(args, QStringLiteral("--print-config")).contains("--print-config"));
    const QString longest(63, QLatin1Char('a'));
    expect("an id of the most bytes the decoder keeps is held",
           !dsd_qt::session_args_with_scan_hold(args, longest).isEmpty());
    expect("an id of the most bytes the decoder keeps is valid", dsd_qt::session_args_scan_hold_id_valid(longest));
    for (const QString& bad :
         {QString(), longest + QLatin1Char('a'), QStringLiteral("er\ndesk"), QStringLiteral("er\tdesk"),
          QString::fromUtf8("\xc3\xa9") + QString(62, QLatin1Char('a'))}) {
        expect("an id the decoder cannot take refuses the argv",
               dsd_qt::session_args_with_scan_hold(args, bad).isEmpty());
        expect("an id the decoder cannot take is not valid", !dsd_qt::session_args_scan_hold_id_valid(bad));
    }
    expect("an argv with no scan list refuses a hold",
           dsd_qt::session_args_with_scan_hold(session_args_build(usb_system(), SessionArgPrefs(), nullptr),
                                               QStringLiteral("er-desk"))
               .isEmpty());
}

/* Issue #899 (D1, after the final-diff reviews): every session the app builds passes its Settings default as
   --squelch-analog-default, whatever it decodes and whatever its saved source: the decoder runs it on analog channels
   of a radio input while nothing sets a squelch, and nowhere else, so it decides, not the saved source type (an
   Advanced -i or --iq-replay can make an audio system's input a radio). A default of Off passes no option at all (the
   decoder takes only auto[+N] or noise[+N]). The spec's squelch field is always 0 (no squelch). A saved Radio-sheet
   squelch is still the last word (--squelch, explicit), and extra options come after the default, so an Advanced
   --squelch or a default of their own win. */
static void
test_default_squelch_option(void) {
    const SessionArgPrefs prefs;
    QVariantMap remote = usb_system();
    remote["sourceType"] = "rtltcp";
    remote["host"] = "10.0.2.2";
    remote["port"] = 1234;
    QVariantMap airspy = usb_system();
    airspy["sourceType"] = "airspy";

    const struct {
        QVariantMap system;
        QString spec;
    } radios[] = {
        {usb_system(), QStringLiteral("rtl:0:851.375M:30:0:48:0:2")},
        {remote, QStringLiteral("rtltcp:10.0.2.2:1234:851.375M:30:0:48:0:2")},
        {airspy, QStringLiteral("airspy:851.375M:48:0:2")},
    };

    for (const auto& radio : radios) {
        for (const QString& decode : {QStringLiteral("-fA"), QStringLiteral("-fM"), QString(), QStringLiteral("-ft"),
                                      QStringLiteral("-fs"), QStringLiteral("-fh")}) {
            QVariantMap sys = radio.system;
            sys["decodeFlag"] = decode;
            const QStringList args = session_args_build(sys, prefs, nullptr);
            expect("every radio start passes the default, its spec's squelch field 0",
                   squelch_default_arg(args) == QStringLiteral("noise+10") && input_spec(args) == radio.spec
                       && args.count(QStringLiteral("--squelch-analog-default")) == 1);
        }
    }
    SessionArgPrefs automatic;
    automatic.squelchDefault = QStringLiteral("auto+15");
    expect("the default Settings holds is the one passed",
           squelch_default_arg(session_args_build(usb_system(), automatic, nullptr)) == QStringLiteral("auto+15"));
    SessionArgPrefs off;
    off.squelchDefault = QStringLiteral("off");
    for (const auto& radio : radios) {
        const QStringList offArgs = session_args_build(radio.system, off, nullptr);
        expect("a default of Off passes no option", !offArgs.isEmpty()
                                                        && !offArgs.contains(QStringLiteral("--squelch-analog-default"))
                                                        && input_spec(offArgs) == radio.spec);
    }
    SessionArgPrefs damaged;
    damaged.squelchDefault = QStringLiteral("auto+31");
    expect("a damaged default is the app's own",
           squelch_default_arg(session_args_build(usb_system(), damaged, nullptr)) == QStringLiteral("noise+10"));
    for (const QString& source : {QStringLiteral("udp"), QStringLiteral("tcp"), QStringLiteral("file")}) {
        QVariantMap audio = usb_system();
        audio["decodeFlag"] = "-fA";
        audio["sourceType"] = source;
        audio["host"] = "10.0.2.2";
        audio["port"] = 7355;
        audio["filePath"] = "/tmp/audio.wav";
        const QStringList audioArgs = session_args_build(audio, prefs, nullptr);
        expect("an audio source passes it too (the decoder ignores it on audio)",
               squelch_default_arg(audioArgs) == QStringLiteral("noise+10")
                   && audioArgs.count(QStringLiteral("--squelch-analog-default")) == 1);
        expect("and none for a default of Off",
               !session_args_build(audio, off, nullptr).contains(QStringLiteral("--squelch-analog-default")));
        /* The review's cases: an allowed Advanced -i or --iq-replay makes the input a radio, and the default still
           comes before it, so the input the parser keeps decides. */
        for (const QString& extra :
             {QStringLiteral("-i rtl:0:154.43M:30:0:48:0:2"), QStringLiteral("--iq-replay /tmp/capture.cu8")}) {
            QVariantMap radioOverride = audio;
            radioOverride["extraArgs"] = extra;
            const QStringList overrideArgs = session_args_build(radioOverride, prefs, nullptr);
            const qsizetype extraAt = overrideArgs.lastIndexOf(extra.split(QLatin1Char(' ')).first());
            expect("an Advanced input that makes it a radio still gets the default",
                   squelch_default_arg(overrideArgs) == QStringLiteral("noise+10") && extraAt > 0
                       && overrideArgs.indexOf(QStringLiteral("--squelch-analog-default")) < extraAt);
        }
    }

    QVariantMap saved = usb_system();
    saved["decodeFlag"] = "-fA";
    saved["radioSettings"] = QVariantMap{{"squelch", "-60"}};
    const QStringList savedArgs = session_args_build(saved, prefs, nullptr);
    expect("a saved squelch is the last word, after the default",
           input_spec(savedArgs) == QStringLiteral("rtl:0:851.375M:30:0:48:0:2")
               && savedArgs.mid(savedArgs.size() - 2) == QStringList({"--squelch", "-60"})
               && savedArgs.indexOf(QStringLiteral("--squelch-analog-default"))
                      < savedArgs.lastIndexOf(QStringLiteral("--squelch")));
    for (const QString& extra : {QStringLiteral("--squelch off"), QStringLiteral("--squelch=auto+20")}) {
        QVariantMap own = usb_system();
        own["extraArgs"] = extra;
        const QStringList ownArgs = session_args_build(own, prefs, nullptr);
        expect("a system's Advanced squelch comes after the default",
               ownArgs.indexOf(QStringLiteral("--squelch-analog-default"))
                   < ownArgs.indexOf(extra.split(QLatin1Char(' ')).first()));
    }
    SessionArgPrefs advanced;
    advanced.extraArgs = QStringLiteral("--squelch-analog-default auto+20");
    expect("an Advanced default of its own is the one the parser keeps",
           squelch_default_arg(session_args_build(usb_system(), advanced, nullptr)) == QStringLiteral("auto+20"));

    QString why;
    const QStringList scan = dsd_qt::session_args_scan_build_lists(usb_system(), QStringLiteral("851.012500"),
                                                                   {QStringLiteral("/t/a.csv")}, prefs, &why);
    expect("a scan list passes it for its rows", why.isEmpty()
                                                     && squelch_default_arg(scan) == QStringLiteral("noise+10")
                                                     && input_spec(scan).contains(QStringLiteral(":0:2")));
}

/* Typed text reaches the argv as UTF-8: a character of two UTF-16 units stays whole beside a stray unit, which has no
   UTF-8 form and becomes the replacement character. */
static void
test_extra_surrogates(void) {
    const QString emoji = QString::fromUcs4(U"\U0001F4FB");
    QVariantMap sys = usb_system();
    sys["extraArgs"] = QString(QStringLiteral("--p25-sm-log a") + emoji + QChar(0xDCFB) + emoji + QChar(0xD83D));
    SessionArgsError error = SessionArgsError::None;
    const QStringList args = session_args_build(sys, {}, &error);
    const QString want =
        QStringLiteral("a") + emoji + QChar(QChar::ReplacementCharacter) + emoji + QChar(QChar::ReplacementCharacter);
    expect("a stray UTF-16 unit is replaced and whole characters are kept",
           error == SessionArgsError::None && args.contains(want));
}

/* Issue #899 (B17): the app appends the decode choices and a saved squelch after the extra options, as their last
   word. A bare "--" in either extra-options field ended the options there (args.c), so "--squelch off --" turned a
   saved Noise system's squelch into an operand and the session started with hiss; a field ending with an option that
   still waits for its value took the next token as it. Both are refused with their own error. */
static void
test_extra_incomplete(void) {
    for (const QString& bad :
         {QStringLiteral("--squelch off --"), QStringLiteral("--squelch off --api-token"), QStringLiteral("-c"),
          QStringLiteral("-Z -c"), QStringLiteral("-c --"), QStringLiteral("--"),
          QStringLiteral("-- --squelch noise+17"), QStringLiteral("--api-bind"), QStringLiteral("--tetra-key"),
          QStringLiteral("-Z --api"), QStringLiteral("--squelch off --api-bind")}) {
        expect("an extra-options field that hides what follows it is incomplete",
               dsd_qt::session_args_extra_incomplete(bad));
        QVariantMap sys = usb_system();
        sys["decodeFlag"] = "-fA";
        sys["radioSettings"] = QVariantMap{{"squelch", "noise+17"}};
        sys["extraArgs"] = bad;
        SessionArgsError error = SessionArgsError::None;
        expect("a saved system's field refuses the start", session_args_build(sys, SessionArgPrefs(), &error).isEmpty()
                                                               && error == SessionArgsError::ExtraIncomplete);
        sys.remove("extraArgs");
        SessionArgPrefs prefs;
        prefs.extraArgs = bad;
        error = SessionArgsError::None;
        expect("the app's field refuses it too",
               session_args_build(sys, prefs, &error).isEmpty() && error == SessionArgsError::ExtraIncomplete);
    }
    for (const QString& good :
         {QString(), QStringLiteral("--squelch off --api-token --"), QStringLiteral("--squelch off"),
          QStringLiteral("-c5"), QStringLiteral("-c 5"), QStringLiteral("--config"), QStringLiteral("-Z"),
          QStringLiteral("--squelch=noise+12 -mq"), QStringLiteral("--config -Z")}) {
        expect("a complete field is not", !dsd_qt::session_args_extra_incomplete(good));
        QVariantMap sys = usb_system();
        sys["decodeFlag"] = "-fA";
        sys["radioSettings"] = QVariantMap{{"squelch", "noise+17"}};
        sys["extraArgs"] = good;
        SessionArgsError error = SessionArgsError::None;
        const QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
        expect("a complete field starts, the saved squelch last",
               error == SessionArgsError::None && args.mid(args.size() - 2) == QStringList({"--squelch", "noise+17"}));
    }
    /* The CLI's own tables say which options that take the next argument do without it (the review's "--api-bind" and
       "--tetra-key" passed): --config and --validate-config read the default path. */
    for (const QString& optional : {QStringLiteral("--validate-config"), QStringLiteral("--config --squelch off")}) {
        expect("an option the CLI takes bare is complete", !dsd_qt::session_args_extra_incomplete(optional));
    }
    for (const QString& given : {QStringLiteral("--api-bind 127.0.0.1"), QStringLiteral("--api=4000"),
                                 QStringLiteral("--tetra-key 262,1001,00112233445566778899")}) {
        expect("a required value given is complete", !dsd_qt::session_args_extra_incomplete(given));
    }
    /* Issue #931: the parser takes --api-bind's value whatever it starts with, so "--api-bind --squelch off" hides
       nothing after the field: its value is the field's own "--squelch", which the decoder then refuses as an
       address. */
    expect("a value taken whatever it starts with stays in the field",
           !dsd_qt::session_args_extra_incomplete(QStringLiteral("--api-bind --squelch off")));
    QVariantMap sys = usb_system();
    sys["extraArgs"] = "-c";
    QVariantMap result = dsd_qt::SessionArgsBuilder(nullptr).build(sys);
    expect("the start check names it",
           !result.value("ok").toBool() && result.value("error").toString() == QStringLiteral("extra-incomplete")
               && result.value("errorText").toString()
                      == dsd_qt::session_args_error_text(SessionArgsError::ExtraIncomplete));
}

/* Issue #899: every start kind of a radio system (Explore, saved, a search's) passes the default through the builder's
   start, and a start the host refuses passes nothing anywhere. */
static void
test_start_passes_squelch_default(void) {
    class Host : public dsd_qt::DecoderHost {
      public:
        QStringList last;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList& args) override {
            last = args;
            return true;
        }

        void
        stop() override {}
    } host;

    dsd_qt::SessionArgsBuilder builder(nullptr);
    QVariantMap search = usb_system();
    search["signalSearch"] = true;

    const struct {
        QVariantMap system;
        const char* kind;
    } starts[] = {{usb_system(), "explore"}, {usb_system(), "saved"}, {search, "search"}};

    for (const auto& start : starts) {
        host.last.clear();
        expect("a radio start",
               builder.start(start.system, &host, QString::fromLatin1(start.kind)).value("started").toBool());
        expect("passes the default", squelch_default_arg(host.last) == QStringLiteral("noise+10"));
    }
}

/* Issue #890 (D3): one effective rate for a scan session with TETRA DMO targets. App default runs at the 72 kHz TETRA
   decodes at, whatever the app's own default; an explicit TETRA rate is kept; any other explicit rate is refused before
   launch with the fix named. Without TETRA targets nothing changes. The same answer feeds the argv and the join
   check. */
static void
test_scan_list_tetra_rate(void) {
    using dsd_qt::session_args_scan_build_lists;
    using dsd_qt::session_args_scan_join_conflict;
    using dsd_qt::session_args_scan_list_bandwidth_khz;
    using dsd_qt::session_args_scan_list_rate_error;
    SessionArgPrefs prefs;
    prefs.bandwidthKhz = 48;
    const QString refusal =
        QStringLiteral("This scan has TETRA DMO targets, which decode only at a bandwidth of 72 kHz. "
                       "Set this list's bandwidth to 72 kHz or App default, or remove the TETRA "
                       "DMO targets.");
    for (const char* source : {"usb", "rtltcp", "airspy"}) {
        QVariantMap list{{"sourceType", source}, {"host", "localhost"}, {"port", 1234}, {"bandwidthKhz", -1}};
        const QString what = QString::fromLatin1(source);
        // Default P25 list (and a TETRA companion): 72 kHz for the whole session; without TETRA the app's 48.
        expect(qPrintable(what + ": App default without TETRA is the app's"),
               session_args_scan_list_bandwidth_khz(list, false, 48) == 48);
        expect(qPrintable(what + ": App default with TETRA is 72 kHz"),
               session_args_scan_list_bandwidth_khz(list, true, 48) == 72
                   && session_args_scan_list_rate_error(list, true, 48).isEmpty());
        QString error;
        QStringList args = session_args_scan_build_lists(list, "430", {"/a.csv", "/b.csv"}, prefs, &error, true);
        expect(qPrintable(what + ": App default with TETRA builds at 72 kHz"),
               error.isEmpty() && input_spec(args).contains(QStringLiteral(":430M:"))
                   && input_spec(args).contains(":72:"));
        args = session_args_scan_build_lists(list, "430", {"/a.csv"}, prefs, &error, false);
        expect(qPrintable(what + ": App default without TETRA builds at 48 kHz"),
               error.isEmpty() && input_spec(args).contains(":48:") && !input_spec(args).contains(":72:"));
        // Explicit 72: kept, with or without TETRA.
        list["bandwidthKhz"] = 72;
        expect(qPrintable(what + ": explicit 72 kHz with TETRA"),
               session_args_scan_list_bandwidth_khz(list, true, 48) == 72
                   && session_args_scan_list_rate_error(list, true, 48).isEmpty());
        args = session_args_scan_build_lists(list, "430", {"/a.csv"}, prefs, &error, true);
        expect(qPrintable(what + ": explicit 72 kHz builds"), error.isEmpty() && input_spec(args).contains(":72:"));
        // Explicit 48: fine without TETRA (a TETRA entry switched off is left out of the CSV, so it does not count);
        // refused with TETRA, before any argv is built.
        list["bandwidthKhz"] = 48;
        expect(qPrintable(what + ": explicit 48 kHz without TETRA"),
               session_args_scan_list_rate_error(list, false, 48).isEmpty()
                   && !session_args_scan_build_lists(list, "430", {"/a.csv"}, prefs, &error, false).isEmpty()
                   && error.isEmpty());
        expect(qPrintable(what + ": explicit 48 kHz with TETRA is refused"),
               session_args_scan_list_rate_error(list, true, 48) == refusal
                   && session_args_scan_build_lists(list, "430", {"/a.csv"}, prefs, &error, true).isEmpty()
                   && error == refusal);
        // An app default that TETRA cannot run at does not matter: App default is 72 kHz for it.
        list["bandwidthKhz"] = -1;
        expect(qPrintable(what + ": App default with TETRA ignores the app's 24 kHz"),
               session_args_scan_list_bandwidth_khz(list, true, 24) == 72
                   && session_args_scan_list_rate_error(list, true, 24).isEmpty());
    }
    // The join check reads the same answer: Default joins explicit 72 in a TETRA session (both run 72), not outside
    // one (Default runs the app's 48); explicit 48 never joins a TETRA session's Default.
    const QVariantMap base{{"sourceType", "usb"}, {"gainDb", -1},       {"ppm", ""},           {"bandwidthKhz", -1},
                           {"biasTee", -1},       {"voiceOnly", false}, {"skipSilent", false}, {"defaultDwellMs", 0},
                           {"defaultHoldMs", 0},  {"groupCsvPath", ""}, {"srcCsvPath", ""}};
    QVariantMap at72 = base;
    at72["bandwidthKhz"] = 72;
    QVariantMap at48 = base;
    at48["bandwidthKhz"] = 48;
    expect("Default joins explicit 72 kHz with TETRA",
           session_args_scan_join_conflict(base, at72, prefs, true).isEmpty());
    expect("Default does not join explicit 72 kHz without TETRA",
           session_args_scan_join_conflict(base, at72, prefs, false) == QStringLiteral("Different bandwidth"));
    expect("Default joins explicit 48 kHz without TETRA",
           session_args_scan_join_conflict(base, at48, prefs, false).isEmpty());
    expect("Default does not join explicit 48 kHz with TETRA",
           session_args_scan_join_conflict(base, at48, prefs, true) == QStringLiteral("Different bandwidth")
               && session_args_scan_join_conflict(at48, base, prefs, true) == QStringLiteral("Different bandwidth"));
    expect("explicit 72 and 48 never join",
           session_args_scan_join_conflict(at72, at48, prefs, false) == QStringLiteral("Different bandwidth"));
}

/* Discussion #900 F3: a saved system's own Tier III channels travel in its start as --dmr-chan-overrides, a file in the
 * app's private folder (lpcn,frequency_hz rows, 0 = hidden). Only a saved system's start carries it, for a system with
 * entries, whatever it decodes: the decoder applies the file only to a session that decodes DMR frames and runs no
 * trunk scan. */
static QVariantMap
tier3_system() {
    auto sys = usb_system();
    sys["uid"] = QStringLiteral("0b6a3f0e-6c3d-4f7e-9a51-3d1c2b4a5e6f");
    sys["name"] = QStringLiteral("Tier III");
    sys["decodeFlag"] = QStringLiteral("-fs");
    sys["trunking"] = true;
    sys["dmrChannels"] =
        QVariantList{QVariantMap{{"lpcn", 40}, {"hz", 451137500}}, QVariantMap{{"lpcn", 12}, {"hz", 0}},
                     QVariantMap{{"lpcn", 5000}, {"hz", 451000000}}};
    return sys;
}

static void
test_dmr_channels_csv(void) {
    const SessionArgPrefs prefs;
    auto sys = tier3_system();
    const QByteArray want("lpcn,frequency_hz\n12,0\n40,451137500\n");
    expect("the system's channels, valid ones, by channel", dsd_qt::session_args_dmr_channels_csv(sys) == want);
    /* What the session decodes is the decoder's to judge, from every option it reads. */
    for (const QString& flag : {QStringLiteral("-fi"), QStringLiteral("-fp"), QStringLiteral("-fs -fi")}) {
        sys["decodeFlag"] = flag;
        expect(qPrintable(QStringLiteral("passed whatever the decode flag: '%1'").arg(flag)),
               dsd_qt::session_args_dmr_channels_csv(sys) == want);
    }
    sys["extraArgs"] = QStringLiteral("--trunk-scan /data/targets.csv -r /data/call.amb");
    expect("and whatever the extra options", dsd_qt::session_args_dmr_channels_csv(sys) == want);
    sys["dmrChannels"] = QVariantList();
    expect("no channels, no file", dsd_qt::session_args_dmr_channels_csv(sys).isEmpty());

    sys = tier3_system();
    expect("an argv names no file the start did not write",
           !session_args_build(sys, prefs, nullptr).contains(QStringLiteral("--dmr-chan-overrides")));
    sys["dmrChanOverridesPath"] = QStringLiteral("/data/dmr_channels/a.csv");
    const QStringList args = session_args_build(sys, prefs, nullptr);
    const qsizetype at = args.indexOf(QStringLiteral("--dmr-chan-overrides"));
    expect("the start's file is passed", at >= 0 && args.value(at + 1) == QStringLiteral("/data/dmr_channels/a.csv"));
    QVariantMap list{{"name", "Scan"}, {"sourceType", "usb"}, {"dmrChannels", tier3_system().value("dmrChannels")}};
    expect(
        "a scan list's argv never names one",
        !dsd_qt::session_args_scan_build(list, QStringLiteral("851.375"), QStringLiteral("/data/t.csv"), prefs, nullptr)
             .contains(QStringLiteral("--dmr-chan-overrides")));
}

/* The decoder keeps the last --dmr-chan-overrides, so the start puts the saved channels after
   every option the user typed: the decode flag's tokens, the system's and the app's extra options, and the live radio
   settings. A file the user named among them starts too, and the saved channels win over it. */
static void
test_dmr_channels_last(void) {
    auto sys = tier3_system();
    sys["decodeFlag"] = QStringLiteral("-fs --dmr-chan-overrides=/data/flag.csv");
    sys["extraArgs"] = QStringLiteral("--dmr-chan-overrides /data/system.csv");
    sys["radioSettings"] = QVariantMap{{"modulation", "1"}};
    sys["dmrChanOverridesPath"] = QStringLiteral("/data/dmr_channels/a.csv");
    SessionArgPrefs prefs;
    prefs.extraArgs = QStringLiteral("--dmr-chan-overrides=/data/app.csv -fs");
    SessionArgsError error = SessionArgsError::Frequency;
    const QStringList args = session_args_build(sys, prefs, &error);
    expect("a start with the user's own channels files is not refused", error == SessionArgsError::None);
    expect("the saved channels come last of all",
           args.size() >= 2 && args.at(args.size() - 2) == QStringLiteral("--dmr-chan-overrides")
               && args.last() == QStringLiteral("/data/dmr_channels/a.csv"));
    for (const QString& token : {
             QStringLiteral("--dmr-chan-overrides=/data/flag.csv"),
             QStringLiteral("/data/system.csv"),
             QStringLiteral("--dmr-chan-overrides=/data/app.csv"),
             QStringLiteral("-fs"),
             QStringLiteral("-mq"),
         }) {
        expect(qPrintable(QStringLiteral("after the user's '%1'").arg(token)),
               args.contains(token) && args.lastIndexOf(token) < args.size() - 2);
    }

    /* A "--" in the extra options would end the options the decoder reads, before the saved channels and the other
       options the app adds after the extras: such a start is refused (issue #899 B17), never built with the saved
       channels lost; a "--" that is a long option's value ends nothing. */
    sys["extraArgs"] = QStringLiteral("--dmr-chan-overrides /data/system.csv -- /data/operand.csv");
    prefs.extraArgs.clear();
    const QStringList ended = session_args_build(sys, prefs, &error);
    expect("a bare '--' in the extra options refuses the start",
           ended.isEmpty() && error == SessionArgsError::ExtraIncomplete);
    /* A profile named "--" is a name, as the decoder reads it (RUNTIME_CLI_PARSE), so it ends
       nothing either: the saved channels still come last, after the user's file. A profile reads from the config the
       extra options load (issue #1043); with none it is refused before the start. */
    sys["extraArgs"] = QStringLiteral("--profile -- --dmr-chan-overrides /data/system.csv");
    (void)session_args_build(sys, prefs, &error);
    expect("a profile with no config is refused", error == SessionArgsError::ExtraStructure);
    sys["extraArgs"] = QStringLiteral("--config /data/a.ini --profile -- --dmr-chan-overrides /data/system.csv");
    const QStringList profiled = session_args_build(sys, prefs, &error);
    expect("a profile named '--' ends nothing",
           error == SessionArgsError::None && profiled.size() >= 2
               && profiled.at(profiled.size() - 2) == QStringLiteral("--dmr-chan-overrides")
               && profiled.last() == QStringLiteral("/data/dmr_channels/a.csv")
               && profiled.indexOf(QStringLiteral("/data/system.csv")) >= 0
               && profiled.indexOf(QStringLiteral("/data/system.csv")) < profiled.size() - 2);
    /* A "--" taken as a value ends nothing: an API token "--" leaves the saved channels last. As a file name it is
       refused (issue #1037: a path value starting with '-' is written ./-name). */
    sys["extraArgs"] = QStringLiteral("--api-token --");
    const QStringList value = session_args_build(sys, prefs, &error);
    expect("a '--' that is an option's value ends nothing",
           error == SessionArgsError::None && value.size() >= 2
               && value.at(value.size() - 2) == QStringLiteral("--dmr-chan-overrides")
               && value.last() == QStringLiteral("/data/dmr_channels/a.csv"));
    sys["extraArgs"] = QStringLiteral("--dmr-chan-overrides --");
    (void)session_args_build(sys, prefs, &error);
    expect("a '--' file name is refused", error == SessionArgsError::ExtraStructure);
}

static void
test_dmr_channels_start(void) {
    class Host : public dsd_qt::DecoderHost {
      public:
        QStringList received;
        int starts = 0;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList& args) override {
            received = args;
            starts++;
            return true;
        }

        void
        stop() override {}
    } host;

    dsd_qt::SavedSystemsModel systems;
    while (systems.count() > 0 && systems.remove(0)) {}
    auto saved = tier3_system();
    saved.remove("uid");
    expect("a saved Tier III system", systems.add(saved));
    QVariantMap sys = systems.get(0);
    const QString uid = sys.value("uid").toString();
    const QString path = dsd_qt::json_store_path(QStringLiteral("dmr_channels/") + uid + QStringLiteral(".csv"));
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);

    sys.remove("dmrChannels"); // the start reads the saved system's own, not a stale copy
    auto result = builder.start(sys, &host, QStringLiteral("saved"));
    const qsizetype at = host.received.indexOf(QStringLiteral("--dmr-chan-overrides"));
    expect("a saved Tier III start passes its channels",
           result.value("started").toBool() && at >= 0 && host.received.value(at + 1) == path);
    QFile file(path);
    expect("in a file of the app's",
           file.open(QIODevice::ReadOnly) && file.readAll() == QByteArray("lpcn,frequency_hz\n12,0\n40,451137500\n"));
    file.close();
#ifdef Q_OS_UNIX
    expect("that only the app reads",
           (QFileInfo(path).permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther)) == 0);
#endif

    (void)builder.start(sys, &host, QStringLiteral("explore"));
    expect("an Explore start with the system's uid passes none",
           !host.received.contains(QStringLiteral("--dmr-chan-overrides")));
    expect("a validation writes nothing and passes none", builder.build(sys).value("ok").toBool());

    expect("the channels removed", systems.applyDmrChannelEdit(uid, 12, 3, 0).value("ok").toBool()
                                       && systems.applyDmrChannelEdit(uid, 40, 3, 0).value("ok").toBool());
    (void)builder.start(sys, &host, QStringLiteral("saved"));
    expect("a system with none passes none", !host.received.contains(QStringLiteral("--dmr-chan-overrides")));
    expect("and leaves no stale file", !QFileInfo::exists(path));

    expect("a channel again", systems.applyDmrChannelEdit(uid, 40, 1, 451137500).value("ok").toBool());
    const QString folder = QFileInfo(path).absolutePath();
    /* A plain file where the folder goes, which only this test reads, closed before the builder runs. */
    const auto block = [&folder] {
        if (!QDir(folder).removeRecursively()) {
            return false;
        }
        FILE* blocker = dsd_fopen_private(folder.toUtf8().constData(), "wb");
        return blocker != nullptr && fclose(blocker) == 0;
    };
    expect("the folder blocked", block());
    host.starts = 0;
    result = builder.start(sys, &host, QStringLiteral("saved"));
    /* A file that cannot be written never stops the start: it goes on without the channels, and
       Home's notice list says so. */
    expect("a file that cannot be written starts without it",
           result.value("ok").toBool() && result.value("started").toBool() && host.starts == 1
               && !host.received.contains(QStringLiteral("--dmr-chan-overrides")));
    const QString noticeName = QStringLiteral("dmr_channels/") + uid + QStringLiteral(".csv");
    /* The episode of the notice for the file, -1 for none. */
    const auto episode = [&noticeName] {
        const QList<dsd_qt::JsonStoreNotice> notices = dsd_qt::json_store_notices();
        const auto it = std::find_if(notices.cbegin(), notices.cend(), [&noticeName](const dsd_qt::JsonStoreNotice& n) {
            return n.fileName == noticeName;
        });
        return it == notices.cend() ? qint64(-1) : static_cast<qint64>(it->episode);
    };
    const qint64 first = episode();
    expect("and posts a notice for the file", first >= 0);
    /* While the file keeps failing the notice stays the same one, so a dismissal holds. A file
       written for a start that never reaches the host ends nothing. Once a start hands the host the channels, the notice
       is withdrawn, and the next failure is a new one, which an earlier dismissal does not hide. */
    (void)builder.start(sys, &host, QStringLiteral("saved"));
    expect("a failure again is the same episode", episode() == first);
    expect("the folder unblocked", QFile::remove(folder));
    expect("a start with no host is refused",
           !builder.start(sys, nullptr, QStringLiteral("saved")).value("started").toBool());
    expect("its file was written", QFileInfo::exists(path));
    expect("but the notice stays", episode() == first);
    expect("the folder blocked again", block());
    (void)builder.start(sys, &host, QStringLiteral("saved"));
    expect("so a failure after it is the same episode", episode() == first);
    expect("the folder unblocked again", QFile::remove(folder));
    (void)builder.start(sys, &host, QStringLiteral("saved"));
    expect("a start with its channels", host.received.contains(QStringLiteral("--dmr-chan-overrides")));
    expect("withdraws the notice", episode() == -1);
    expect("the folder blocked a third time", block());
    (void)builder.start(sys, &host, QStringLiteral("saved"));
    expect("a failure after it is a new episode", episode() == first + 1);
    expect("the folder unblocked a third time", QFile::remove(folder));
    (void)builder.start(sys, &host, QStringLiteral("saved"));
    expect("a start that passes them withdraws it again", episode() == -1);

    /* A saved system whose extra options name a channels file of their own starts with both, the saved channels last,
       which the decoder keeps. */
    host.starts = 0;
    QVariantMap own = sys;
    own["extraArgs"] = QStringLiteral("--dmr-chan-overrides /data/old.csv");
    expect("channels kept again", systems.applyDmrChannelEdit(uid, 12, 2, 0).value("ok").toBool());
    result = builder.start(own, &host, QStringLiteral("saved"));
    expect("the user's own file does not refuse the start", result.value("started").toBool() && host.starts == 1);
    expect("the saved channels come after it",
           host.received.count(QStringLiteral("--dmr-chan-overrides")) == 2 && host.received.last() == path
               && host.received.indexOf(QStringLiteral("/data/old.csv")) < host.received.size() - 2);
    while (systems.count() > 0 && systems.remove(0)) {}
}

/* The generated channels file is written and cleaned up without following a link. A link at the
   file is replaced, never written through; a linked dmr_channels folder is neither written into nor cleaned up in, and
   the start goes on without the channels. */
static void
test_dmr_channels_never_follow_links(void) {
    class Host : public dsd_qt::DecoderHost {
      public:
        QStringList received;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList& args) override {
            received = args;
            return true;
        }

        void
        stop() override {}
    } host;

    dsd_qt::SavedSystemsModel systems;
    while (systems.count() > 0 && systems.remove(0)) {}
    auto saved = tier3_system();
    saved.remove("uid");
    expect("links: a saved Tier III system", systems.add(saved));
    const QVariantMap sys = systems.get(0);
    const QString uid = sys.value("uid").toString();
    const QString path = dsd_qt::SavedSystemsModel::dmrChannelsFilePath(uid);
    const QString folder = QFileInfo(path).absolutePath();
    /* What the links name lives in a scratch folder of this test's own; only the links stand where
       the builder looks. */
    const QTemporaryDir scratch;
    expect("links: a scratch folder", scratch.isValid());
    if (!scratch.isValid()) {
        return; // every path below would start at "/"
    }
    const QString elsewhere = scratch.path() + QStringLiteral("/elsewhere");
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);
    const auto write = [](const QString& file, const QByteArray& bytes) {
        FILE* out = dsd_fopen_private(file.toUtf8().constData(), "wb");
        if (out == nullptr) {
            return false;
        }
        const bool wrote =
            fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), out) == static_cast<size_t>(bytes.size());
        return fclose(out) == 0 && wrote;
    };
    const auto read = [](const QString& file) {
        QFile in(file);
        return in.open(QIODevice::ReadOnly) ? in.readAll() : QByteArray();
    };

    QVariantMap result;
    /* A link at the file: replaced by the file, the file it named left as it was. */
    const QString victim = scratch.path() + QStringLiteral("/victim.txt");
    expect("links: a file elsewhere", write(victim, "keep\n"));
    QDir(folder).removeRecursively();
    expect("links: the folder", QDir().mkpath(folder));
    expect("links: a link at the file", dsd_test_qt_symlink(victim, path));
    result = builder.start(sys, &host, QStringLiteral("saved"));
    expect("links: the start passes the channels", result.value("started").toBool() && host.received.last() == path);
    expect("links: the linked file is not written", read(victim) == QByteArray("keep\n"));
    expect("links: the link was replaced by the file",
           !QFileInfo(path).isSymLink() && read(path) == QByteArray("lpcn,frequency_hz\n12,0\n40,451137500\n"));

    /* A linked folder: nothing written in the folder it names, and the start goes on without the channels. */
    expect("links: a folder elsewhere", QDir(folder).removeRecursively() && QDir().mkpath(elsewhere));
    expect("links: the folder is a link", dsd_test_qt_symlink(elsewhere, folder));
    result = builder.start(sys, &host, QStringLiteral("saved"));
    expect("links: the start goes on without the channels",
           result.value("started").toBool() && !host.received.contains(QStringLiteral("--dmr-chan-overrides")));
    expect("links: nothing written through the folder link",
           !QFileInfo::exists(elsewhere + QStringLiteral("/") + uid + QStringLiteral(".csv")));

    /* Nor is a file in the folder it names removed: neither by a start with no channels nor with the system. */
    const QString kept = elsewhere + QStringLiteral("/") + uid + QStringLiteral(".csv");
    expect("links: a file in the other folder", write(kept, "keep\n"));
    expect("links: the channels removed", systems.applyDmrChannelEdit(uid, 12, 3, 0).value("ok").toBool()
                                              && systems.applyDmrChannelEdit(uid, 40, 3, 0).value("ok").toBool());
    (void)builder.start(sys, &host, QStringLiteral("saved"));
    expect("links: a start with none removes nothing through the link", read(kept) == QByteArray("keep\n"));
    expect("links: the system removed", systems.remove(systems.rowForUid(uid)));
    expect("links: nor does removing the system", read(kept) == QByteArray("keep\n"));
    expect("links: the folder link removed", QFile::remove(folder) || QDir().rmdir(folder)); // a folder's, on Windows
}

/* A generated path the decoder's 1024-byte field cannot hold is a file that could not be prepared:
   the start goes on without the option, and the notice says so. Linux only: there the store follows XDG_DATA_HOME, and
   a path that long can be made. */
static void
test_dmr_channels_path_too_long(void) {
#ifdef Q_OS_LINUX
    class Host : public dsd_qt::DecoderHost {
      public:
        QStringList received;

        bool
        isRunning() const override {
            return false;
        }

        QString
        statusText() const override {
            return {};
        }

        bool
        start(const QStringList& args) override {
            received = args;
            return true;
        }

        void
        stop() override {}
    } host;

    dsd_qt::SavedSystemsModel systems;
    while (systems.count() > 0 && systems.remove(0)) {}
    auto saved = tier3_system();
    saved.remove("uid");
    expect("long: a saved Tier III system", systems.add(saved));
    const QVariantMap sys = systems.get(0);
    const QString uid = sys.value("uid").toString();
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);

    const QByteArray home = qgetenv("XDG_DATA_HOME");
    const QTemporaryDir scratch;
    expect("long: a scratch folder", scratch.isValid());
    if (!scratch.isValid()) {
        return; // the deep folder would be made from "/"
    }
    QString deep = scratch.path();
    while (deep.toUtf8().size() < 1100) {
        deep += QStringLiteral("/") + QString(100, QLatin1Char('d'));
    }
    expect("long: the deep folder", QDir().mkpath(deep));
    qputenv("XDG_DATA_HOME", deep.toUtf8());
    const QString path = dsd_qt::SavedSystemsModel::dmrChannelsFilePath(uid);
    expect("long: the path is past the field", path.toUtf8().size() >= 1024);
    /* The app's check before the start leaves the file out as the start does, so the decoder's value check (issue
       #1037) does not refuse the start over it. */
    expect("long: the check before the start passes", builder.build(sys, QStringLiteral("saved")).value("ok").toBool());
    const auto result = builder.start(sys, &host, QStringLiteral("saved"));
    expect("long: the start goes on without the channels",
           result.value("started").toBool() && !host.received.contains(QStringLiteral("--dmr-chan-overrides")));
    expect("long: nothing written", !QFileInfo::exists(path));
    const QString noticeName = QStringLiteral("dmr_channels/") + uid + QStringLiteral(".csv");
    const QList<dsd_qt::JsonStoreNotice> notices = dsd_qt::json_store_notices();
    expect("long: and the notice says so",
           std::any_of(notices.cbegin(), notices.cend(),
                       [&noticeName](const dsd_qt::JsonStoreNotice& n) { return n.fileName == noticeName; }));
    qputenv("XDG_DATA_HOME", home);
    while (systems.count() > 0 && systems.remove(0)) {}
#endif
}

/* Issue #1037: the paths a compiled decryption profile carries (the key CSVs, the DMR TG key CSV, the Vertex keystream
   CSV among its vendor options) reach the decoder as ./-name when they start with '-', which it would otherwise refuse
   as a swallowed option; other vendor options and absolute paths stay as stored. A file system with no file named
   (its extra options choose the input) passes no empty -i, which the decoder refuses. Before, each dash path was
   passed as stored and an empty -i came ahead of the extras. */
static void
test_profile_paths_and_empty_file_input() {
    QVariantMap sys;
    sys["sourceType"] = "file";
    sys["filePath"] = "capture.wav";
    sys["decodeFlag"] = "-fs";
    sys["keysHexCsvPath"] = "-keys.csv";
    sys["keysDecCsvPath"] = "-dec.csv";
    sys["dmrTgKeyCsvPath"] = "/data/-tg.csv";
    sys["dmrChanOverridesPath"] = "-channels.csv";
    sys["decryptionVendorArgs"] = QStringList{QStringLiteral("--dmr-vertex-ks-csv"), QStringLiteral("-v.csv"),
                                              QStringLiteral("--dmr-vertex-ks-csv"), QStringLiteral("v2.csv")};
    SessionArgsError error = SessionArgsError::None;
    QStringList args = session_args_build(sys, SessionArgPrefs(), &error);
    const auto value_of = [&args](const QString& option, qsizetype from) {
        const qsizetype at = args.indexOf(option, from);
        return at >= 0 && at + 1 < args.size() ? args.at(at + 1) : QString();
    };
    const qsizetype vertex = args.indexOf(QStringLiteral("--dmr-vertex-ks-csv"));
    expect("profile key CSV paths are written ./-name",
           error == SessionArgsError::None && value_of(QStringLiteral("-K"), 0) == QStringLiteral("./-keys.csv")
               && value_of(QStringLiteral("-k"), 0) == QStringLiteral("./-dec.csv")
               && value_of(QStringLiteral("--dmr-tg-key-csv"), 0) == QStringLiteral("/data/-tg.csv"));
    expect("a Vertex keystream CSV path is written ./-name, other vendor options as stored",
           vertex >= 0 && value_of(QStringLiteral("--dmr-vertex-ks-csv"), 0) == QStringLiteral("./-v.csv")
               && value_of(QStringLiteral("--dmr-vertex-ks-csv"), vertex + 1) == QStringLiteral("v2.csv")
               && !args.contains(QStringLiteral("-v.csv")));
    expect("the saved DMR channels file is written ./-name",
           value_of(QStringLiteral("--dmr-chan-overrides"), 0) == QStringLiteral("./-channels.csv")
               && !args.contains(QStringLiteral("-channels.csv")));

    QVariantMap extra;
    extra["sourceType"] = "file";
    extra["filePath"] = "";
    extra["decodeFlag"] = "-fs";
    extra["extraArgs"] = QStringLiteral("-i /data/x.wav");
    error = SessionArgsError::None;
    args = session_args_build(extra, SessionArgPrefs(), &error);
    bool empty_after_i = false;
    for (qsizetype i = 0; i + 1 < args.size(); ++i) {
        empty_after_i = empty_after_i || (args.at(i) == QStringLiteral("-i") && args.at(i + 1).isEmpty());
    }
    expect("no empty -i when the extras name the input",
           error == SessionArgsError::None && !empty_after_i && args.count(QStringLiteral("-i")) == 1
               && value_of(QStringLiteral("-i"), 0) == QStringLiteral("/data/x.wav"));
    expect("no empty element anywhere", !args.contains(QString()));
}

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    /* A DSD_NEO_CONFIG the caller exported would give a --profile its config: hidden, as a host would (#1043). */
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-session-args-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths(); /* the stores, and AppPrefs' QSettings */
    test_retained_key_validation_boundary();
    test_out_of_range_gains();
    test_keys();
    test_extra_short_options();
    test_scan_hold_option();
    test_saved_system_skip_silent_extra();
    for (const auto& token : {QStringLiteral("--show-keys"), QStringLiteral("--show-keys=1")}) {
        expect("shared scan token gate refuses key display", !dsd_qt::session_args_extra_safe(token));
        auto sys = usb_system();
        sys.insert(QStringLiteral("extraArgs"), token);
        expect("key display is refused", session_args_build(sys, SessionArgPrefs(), nullptr).isEmpty());
        sys.remove(QStringLiteral("extraArgs"));
        SessionArgPrefs prefs;
        prefs.extraArgs = token;
        expect("global key display is refused", session_args_build(sys, prefs, nullptr).isEmpty());
    }
    test_freq_validation();
    test_hangtime();
    test_tg_lockout_preference();
    test_extra_gain_and_filter_args();
    test_relaxed_crc_preference();
    test_relaxed_crc_app_preference();
    test_stop_expectation();
    test_recording_sessions();
    test_prefs_mapping();
    test_recording_args();
    test_recording_refused_extras();
    test_desktop_window_refused_extras();
    test_extra_sets_pause_hold();
    test_extra_sets_preroll();
    test_defaults_and_overrides();
    test_nfm_system();
    test_am_system();
    test_am_bandwidth();
    test_tetra_rate();
    test_every_error_has_text();
    test_capture_request_argv();
    test_capture_record_start();
    test_capture_route();
    test_capture_record_route_refused();
    test_capture_typed_refused();
    test_capture_file_refused();
    test_capture_input_order();
    test_airspy_bandwidth();
    test_csv_args();
    test_ppm_shapes();
    test_bias_tee_tristate();
    test_network_and_file_sources();
    test_endpoint_refused();
    test_unknown_source_refused();
    test_airspy_serial_refused();
    test_desktop_browse_stores_a_plain_path();
    test_past_int_range();
    test_explore_system();
    test_rtl_serial();
    test_radio_settings_args();
    test_iq_stream_extra_refused();
    test_if_audio_input_refused();
    test_profile_paths_and_empty_file_input();
    test_grouped_hex_keys();
    test_scan_lists_argv();
    test_scan_join_conflict();
    test_default_squelch_option();
    test_extra_surrogates();
    test_extra_incomplete();
    test_start_passes_squelch_default();
    test_scan_list_tetra_rate();
    test_dmr_channels_csv();
    test_dmr_channels_last();
    test_dmr_channels_start();
    test_dmr_channels_never_follow_links();
    test_dmr_channels_path_too_long();
    g_failures += session_args_receiver_tests();
    g_failures += session_args_add_sites_tests();
    g_failures += session_args_receiver_edit_tests();
    g_failures += session_args_structure_tests();
    g_failures += session_args_known_tests();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "OK\n");
    return 0;
}
