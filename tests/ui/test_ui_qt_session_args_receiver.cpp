// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests (issue #924): the app receiver in the session builder. The replace rule over every stored source and
 * receiver kind, its idempotence, the argv order that makes the receiver's options the session's (last, after the
 * decode flag and both extra options fields), the argv of a start the receiver does not replace, the preflight
 * refusals and who fixes them, and the receiver an argv runs on. Called from test_ui_qt_session_args.cpp's main. */

#include <QChar>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <cstddef>
#include <dsd-neo/app_control/session_message.h>
#include <stdio.h>
#include <utility>
#include "app_prefs.h"
#include "app_receiver.h"
#include "decoder_host.h"
#include "json_store.h"
#include "recording_sessions.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "test_ui_qt_session_args_receiver.h"

#include "dsd-neo/core/safe_api.h"

using dsd_qt::AppReceiver;
using dsd_qt::session_args_apply_app_receiver;
using dsd_qt::session_args_build;
using dsd_qt::SessionArgPrefs;
using dsd_qt::SessionArgsError;
using dsd_qt::SessionArgsFault;
using dsd_qt::SessionArgsField;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

void
expect(const QString& what, bool ok) {
    expect(qPrintable(what), ok);
}

/* A stored system of @p source with every receiver field of its own, at 851.375 MHz. */
QVariantMap
stored_system(const QString& source) {
    return {{"name", "Stored"},
            {"sourceType", source},
            {"freqMhz", "851.375"},
            {"trunking", false},
            {"rtlSerial", "OWN"},
            {"host", "own.lan"},
            {"port", 7355},
            {"airspy", QVariantMap{{"serial", "0000000000000001"}, {"bias_tee", "1"}}},
            {"gainDb", 22},
            {"bandwidthKhz", 24},
            {"ppm", "5"},
            {"biasTee", 1},
            {"filePath", "/sdcard/capture.wav"}};
}

AppReceiver
receiver(const QString& kind) {
    AppReceiver r;
    r.kind = kind;
    r.rtlSerial = kind == QLatin1String("usb") ? QStringLiteral("00000102") : QStringLiteral("KEPT");
    r.host = QStringLiteral("192.168.1.5");
    r.port = 1235;
    r.airspy = {{"serial", "3A2B4C5D6E7F8091"}, {"gain_mode", "linearity"}, {"linearity_gain", "12"}};
    return r;
}

SessionArgPrefs
prefs_with(const AppReceiver& r) {
    SessionArgPrefs prefs;
    prefs.appReceiver = r;
    return prefs;
}

/* The value of the last @p option in @p args; empty for none. */
QString
last_value(const QStringList& args, const QString& option) {
    const qsizetype i = args.lastIndexOf(option);
    return i >= 0 && i + 1 < args.size() ? args.at(i + 1) : QString();
}

/* Each stored source under each app receiver: a radio's receiver fields are the receiver's and nothing else changes;
   a network or file source, As saved and a damaged choice change nothing. */
void
test_apply_matrix(void) {
    const QStringList sources{"usb", "airspy", "rtltcp", "udp", "tcp", "file"};
    QList<QPair<QString, AppReceiver>> receivers{{"none", AppReceiver()}};
    for (const char* kind : {"usb", "airspy", "rtltcp"}) {
        receivers.append({QLatin1String(kind), receiver(QLatin1String(kind))});
    }
    AppReceiver anyUsb = receiver("usb");
    anyUsb.rtlSerial.clear();
    receivers.append({"usb any", anyUsb});
    AppReceiver anyAirspy = receiver("airspy");
    anyAirspy.airspy.remove("serial");
    receivers.append({"airspy any", anyAirspy});
    AppReceiver damaged = receiver("usb");
    damaged.damaged = true;
    receivers.append({"damaged", damaged});

    for (const QString& source : sources) {
        const QVariantMap stored = stored_system(source);
        const bool radio = source == "usb" || source == "airspy" || source == "rtltcp";
        for (const auto& named : receivers) {
            const AppReceiver& r = named.second;
            const QString what = source + " under " + named.first + ": ";
            const QVariantMap out = session_args_apply_app_receiver(stored, r);
            const bool replaces = radio && r.isSet() && !r.damaged;
            expect(what + "applies as the rule says",
                   dsd_qt::session_args_app_receiver_applies(stored, r) == (radio && r.isSet()));
            if (!replaces) {
                expect(what + "unchanged", out == stored);
                continue;
            }
            expect(what + "kind", out.value("sourceType") == r.kind);
            expect(what + "marked", dsd_qt::session_args_app_receiver_overridden(out));
            expect(what + "serial", out.value("rtlSerial") == (r.kind == "usb" ? r.rtlSerial : QString()));
            expect(what + "endpoint", out.value("host") == (r.kind == "rtltcp" ? r.host : QString())
                                          && out.value("port").toInt() == (r.kind == "rtltcp" ? r.port : 0));
            expect(what + "airspy", out.value("airspy").toMap() == (r.kind == "airspy" ? r.airspy : QVariantMap()));
            expect(what + "PPM and bias tee follow the receiver",
                   out.value("ppm").toString().isEmpty() && out.value("biasTee").toInt() == -1);
            expect(what + "gain and bandwidth stay",
                   out.value("gainDb").toInt() == 22 && out.value("bandwidthKhz").toInt() == 24);
            expect(what + "everything else stays", out.value("freqMhz") == stored.value("freqMhz")
                                                       && out.value("name") == stored.value("name")
                                                       && out.value("filePath") == stored.value("filePath"));
            expect(what + "applying it twice is once", session_args_apply_app_receiver(out, r) == out);
            expect(what + "a resolved map keeps its receiver",
                   session_args_apply_app_receiver(out, receiver("usb")) == out);
        }
    }
}

/* A start the receiver does not replace keeps the argv it had: As saved, every source kind; and a network or file
   source while a receiver is set. */
void
test_unreplaced_argv(void) {
    const struct {
        const char* source = nullptr;
        QStringList argv;
    } cases[] = {
        {"usb",
         {"--frontend", "none", "-i", "rtl:serial=OWN:851.375M:22:5:24:0:2:bias", "--squelch-analog-default",
          "noise+10", "-o", "pulse", "-fs", "--tg-lockout-persist", "--enc-lockout", "-t", "2.0", "-Z"}},
        {"airspy",
         {"--frontend", "none", "-i", "airspy:851.375M:24:0:2", "--airspy-serial", "0000000000000001",
          "--airspy-bias-tee", "1", "--squelch-analog-default", "noise+10", "-o", "pulse", "-fs",
          "--tg-lockout-persist", "--enc-lockout", "-t", "2.0", "-Z"}},
        {"rtltcp",
         {"--frontend", "none", "-i", "rtltcp:own.lan:7355:851.375M:22:5:24:0:2:bias", "--squelch-analog-default",
          "noise+10", "-o", "pulse", "-fs", "--tg-lockout-persist", "--enc-lockout", "-t", "2.0", "-Z"}},
        {"udp",
         {"--frontend", "none", "-i", "udp:0.0.0.0:7355", "--squelch-analog-default", "noise+10", "-o", "pulse", "-fs",
          "--tg-lockout-persist", "--enc-lockout", "-t", "2.0", "-Z"}},
        {"tcp",
         {"--frontend", "none", "-i", "tcp:own.lan:7355", "--squelch-analog-default", "noise+10", "-o", "pulse", "-fs",
          "--tg-lockout-persist", "--enc-lockout", "-t", "2.0", "-Z"}},
        {"file",
         {"--frontend", "none", "-i", "/sdcard/capture.wav", "--squelch-analog-default", "noise+10", "-o", "pulse",
          "-fs", "--tg-lockout-persist", "--enc-lockout", "-t", "2.0", "-Z"}},
    };

    for (const auto& c : cases) {
        QVariantMap sys = stored_system(QLatin1String(c.source));
        sys.insert("decodeFlag", "-fs");
        sys.insert("extraArgs", "-Z");
        SessionArgsError error = SessionArgsError::None;
        const QStringList asSaved = session_args_build(sys, SessionArgPrefs(), &error);
        if (asSaved != c.argv) {
            DSD_FPRINTF(stderr, "FAIL: %s As saved argv '%s'\n", c.source, qPrintable(asSaved.join(' ')));
            g_failures++;
        }
        const bool radio =
            QLatin1String(c.source) != "udp" && QLatin1String(c.source) != "tcp" && QLatin1String(c.source) != "file";
        if (!radio) {
            for (const char* kind : {"usb", "airspy", "rtltcp"}) {
                expect(QStringLiteral("%1 under %2 keeps its argv").arg(c.source, kind),
                       session_args_build(sys, prefs_with(receiver(QLatin1String(kind))), &error) == c.argv);
            }
        }
    }
}

/* On a replaced start the receiver's options come last: after the decode flag, the system's extra options (an -i of
   their own among them) and the app's; an Airspy's every setting written, the bias tee off when its settings leave it
   out, the serial only when it names one. The scan path puts them after the app's extra options the outer builder adds.
 */
void
test_receiver_options_last(void) {
    QVariantMap sys = stored_system("usb");
    sys.insert("decodeFlag", "-fs");
    sys.insert("extraArgs", "-i rtl:serial=OTHER:851M --airspy-serial 0000000000000009 -c own.ini");
    SessionArgPrefs prefs = prefs_with(receiver("usb"));
    prefs.extraArgs = QStringLiteral("--rtl-udp-control 9999 -i rtl:3");
    prefs.biasTee = true;
    SessionArgsError error = SessionArgsError::None;
    QStringList args = session_args_build(sys, prefs, &error);
    const qsizetype lastI = args.lastIndexOf("-i");
    expect("a replaced usb start builds", error == SessionArgsError::None && !args.isEmpty());
    expect("the receiver's -i is the last word",
           lastI == args.size() - 2 && args.at(lastI + 1) == "rtl:serial=00000102:851.375M:22:0:24:0:2:bias");
    expect("after the decode flag and both extra options fields",
           lastI > args.indexOf("-fs") && lastI > args.indexOf("own.ini") && lastI > args.indexOf("rtl:3"));
    expect("the app PPM and bias tee, the system's gain and bandwidth", args.at(lastI + 1).contains(":22:0:24:"));
    expect("only one -i the app wrote", args.count("-i") == 3);

    sys.insert("sourceType", "rtltcp");
    args = session_args_build(sys, prefs_with(receiver("airspy")), &error);
    const qsizetype airspyI = args.lastIndexOf("-i");
    expect("an Airspy receiver's spec",
           error == SessionArgsError::None && args.at(airspyI + 1) == QStringLiteral("airspy:851.375M:24:0:2"));
    const QStringList airspyTail{"--airspy-serial",           "3A2B4C5D6E7F8091",
                                 "--airspy-sample-rate",      "0",
                                 "--airspy-gain-mode",        "linearity",
                                 "--airspy-sensitivity-gain", "10",
                                 "--airspy-linearity-gain",   "12",
                                 "--airspy-lna-gain",         "1",
                                 "--airspy-mixer-gain",       "5",
                                 "--airspy-vga-gain",         "5",
                                 "--airspy-lna-agc",          "0",
                                 "--airspy-mixer-agc",        "0",
                                 "--airspy-bias-tee",         "0"};
    expect("every Airspy setting written last, the bias tee off", args.mid(airspyI + 2) == airspyTail);
    expect("the system's --airspy-serial is not the last", last_value(args, "--airspy-serial") == "3A2B4C5D6E7F8091");

    AppReceiver anyAirspy = receiver("airspy");
    anyAirspy.airspy = {{"serial", ""}, {"bias_tee", "on"}};
    args = session_args_build(sys, prefs_with(anyAirspy), &error);
    expect("any Airspy writes its empty serial last, attached",
           args.count("--airspy-serial=") == 1 && args.indexOf("--airspy-serial=") > args.indexOf("--airspy-serial"));
    expect("the receiver's tee switch canonical", last_value(args, "--airspy-bias-tee") == "1");

    QVariantMap list{{"sourceType", "usb"}, {"gainDb", 33}};
    SessionArgPrefs scanPrefs = prefs_with(receiver("rtltcp"));
    scanPrefs.extraArgs = QStringLiteral("--rtl-udp-control 9999 -g 2");
    QString scanError;
    args = dsd_qt::session_args_scan_build(list, "851.375", "scan.csv", scanPrefs, &scanError);
    expect("a replaced scan builds", scanError.isEmpty() && !args.isEmpty());
    expect("the scan's receiver options follow the app's extra options",
           args.lastIndexOf("-i") == args.size() - 2 && args.lastIndexOf("-i") > args.indexOf("-g")
               && args.lastIndexOf("-i") > args.indexOf("--trunk-scan")
               && args.constLast() == "rtltcp:192.168.1.5:1235:851.375M:33:0:48:0:2");
}

/* A replaced start refuses what would keep its options from being the session's, and names the field; everything
   else an extra option may say stays allowed. */
void
test_replaced_start_refusals(void) {
    const struct {
        const char* tokens;
        SessionArgsError decode;
        SessionArgsError extras;
        SessionArgsError app;
    } refused[] = {
        {"--", SessionArgsError::ReceiverArgsDecode, SessionArgsError::ReceiverArgsExtras,
         SessionArgsError::ReceiverArgsAppExtras},
        {"stray", SessionArgsError::ReceiverArgsDecode, SessionArgsError::ReceiverArgsExtras,
         SessionArgsError::ReceiverArgsAppExtras},
        {"-Z -", SessionArgsError::ReceiverArgsDecode, SessionArgsError::ReceiverArgsExtras,
         SessionArgsError::ReceiverArgsAppExtras},
        {"-g 2 stray", SessionArgsError::ReceiverArgsDecode, SessionArgsError::ReceiverArgsExtras,
         SessionArgsError::ReceiverArgsAppExtras},
        {"-c", SessionArgsError::ReceiverArgsDecode, SessionArgsError::ReceiverArgsExtras,
         SessionArgsError::ReceiverArgsAppExtras},
        {"--rtl-udp-control", SessionArgsError::ReceiverArgsDecode, SessionArgsError::ReceiverArgsExtras,
         SessionArgsError::ReceiverArgsAppExtras},
        {"-fU", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
        {"-f U", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
        {"-fB", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
        {"-fP", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
        {"-r", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
        // Gate r5 L3: -r's files are no stray operands; the input -r chooses is the refusal.
        {"-r capture.mbe", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
        {"-r a.mbe b.mbe", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
        {"--iq-replay cap.iq", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
        {"--iq-replay=cap.iq", SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverOptionExtras,
         SessionArgsError::ReceiverOptionAppExtras},
    };

    const SessionArgPrefs replaced = prefs_with(receiver("airspy"));
    for (const auto& c : refused) {
        const QString tokens = QLatin1String(c.tokens);
        for (int field = 0; field < 3; ++field) {
            QVariantMap sys = stored_system("usb");
            SessionArgPrefs prefs = replaced;
            SessionArgsError want = c.app;
            if (field == 0) {
                sys.insert("decodeFlag", tokens);
                want = c.decode;
            } else if (field == 1) {
                sys.insert("extraArgs", tokens);
                want = c.extras;
            } else {
                prefs.extraArgs = tokens;
            }
            SessionArgsError error = SessionArgsError::None;
            const bool built = !session_args_build(sys, prefs, &error).isEmpty();
            const SessionArgsError pre = dsd_qt::session_args_preflight_error(sys, prefs);
            if (built || error != want || pre != want) {
                DSD_FPRINTF(stderr, "FAIL: '%s' in field %d gave build %d preflight %d\n", c.tokens, field,
                            static_cast<int>(error), static_cast<int>(pre));
                g_failures++;
            }
        }
    }
    for (const char* allowed : {"-c own.ini", "--rtl-udp-control 9999", "--rtl-udp-control-bind 0.0.0.0", "-g 2", "-fs",
                                "-f1 -mq", "--config own.ini", "--iq-replay-rate 2", "-fz"}) {
        QVariantMap sys = stored_system("usb");
        sys.insert("extraArgs", QLatin1String(allowed));
        SessionArgsError error = SessionArgsError::None;
        expect(QStringLiteral("'%1' stays allowed on a replaced start").arg(allowed),
               !session_args_build(sys, replaced, &error).isEmpty() && error == SessionArgsError::None);
    }
    QVariantMap asSaved = stored_system("usb");
    asSaved.insert("extraArgs", "-r capture.mbe");
    SessionArgsError error = SessionArgsError::None;
    expect("As saved, -r is the system's own business",
           !session_args_build(asSaved, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);
    /* -r with no file to play is one the decoder refuses (issue #1037 part 2), named in the field it was typed in. */
    asSaved.insert("extraArgs", "-r");
    SessionArgsFault fault;
    expect("-r with no file is refused",
           session_args_build(asSaved, SessionArgPrefs(), &error, nullptr, &fault).isEmpty()
               && error == SessionArgsError::ExtraStructure && fault.field == SessionArgsField::SystemExtras
               && fault.detail == QStringLiteral("-r needs at least one MBE file to play"));
    QVariantMap network = stored_system("udp");
    network.insert("extraArgs", "-fU");
    expect("a network source the receiver never replaces keeps -fU",
           !session_args_build(network, replaced, &error).isEmpty() && error == SessionArgsError::None);

    AppReceiver broken = receiver("usb");
    broken.damaged = true;
    expect("a damaged receiver refuses a radio start",
           session_args_build(stored_system("usb"), prefs_with(broken), &error).isEmpty()
               && error == SessionArgsError::ReceiverDamaged);
    expect("and its preflight says so",
           dsd_qt::session_args_preflight_error(stored_system("rtltcp"), prefs_with(broken))
               == SessionArgsError::ReceiverDamaged);
    expect("a damaged receiver leaves a file start alone",
           !session_args_build(stored_system("file"), prefs_with(broken), &error).isEmpty());
    expect("a damaged receiver refuses a radio scan list",
           dsd_qt::session_args_scan_preflight_error({{"sourceType", "airspy"}}, prefs_with(broken))
               == SessionArgsError::ReceiverDamaged);
    SessionArgPrefs scanPrefs = replaced;
    scanPrefs.extraArgs = QStringLiteral("stray");
    expect("a scan names the app's extra options",
           dsd_qt::session_args_scan_preflight_error({{"sourceType", "usb"}}, scanPrefs)
               == SessionArgsError::ReceiverArgsAppExtras);
}

/* An Airspy tunes 24 to 1700 MHz: the system's frequency on the effective receiver, and every enabled Signal search
   range, named in the sentence. */
void
test_airspy_frequency(void) {
    const SessionArgPrefs airspy = prefs_with(receiver("airspy"));
    for (const char* mhz : {"10", "23.999999", "1700.000001", "1800"}) {
        QVariantMap sys = stored_system("usb");
        sys.insert("freqMhz", QLatin1String(mhz));
        SessionArgsError error = SessionArgsError::None;
        QString message;
        const bool built = !session_args_build(sys, airspy, &error, &message).isEmpty();
        expect(QStringLiteral("%1 MHz on an Airspy is refused").arg(mhz),
               !built && error == SessionArgsError::AirspyFrequency);
        expect(QStringLiteral("the sentence names %1 MHz and the system").arg(mhz),
               message.contains(QStringLiteral("%1 MHz").arg(mhz)) && message.contains(QStringLiteral("“Stored”")));
        expect("the same system on USB starts", !session_args_build(sys, SessionArgPrefs(), &error).isEmpty());
    }
    for (const char* mhz : {"24", "1700"}) {
        QVariantMap sys = stored_system("usb");
        sys.insert("freqMhz", QLatin1String(mhz));
        SessionArgsError error = SessionArgsError::None;
        expect(QStringLiteral("%1 MHz on an Airspy starts").arg(mhz),
               !session_args_build(sys, airspy, &error).isEmpty() && error == SessionArgsError::None);
    }
    QVariantMap search{{"name", "Signal search"}, {"sourceType", "usb"}, {"freqMhz", "150"}, {"signalSearch", true}};
    search.insert(
        "searchRanges",
        QVariantList{QVariantMap{{"name", "Marine"}, {"startMHz", "156"}, {"endMHz", "163"}, {"enabled", true}},
                     QVariantMap{{"name", "Low"}, {"startMHz", "10"}, {"endMHz", "30"}, {"enabled", false}}});
    QString message;
    expect("disabled ranges are not checked",
           dsd_qt::session_args_preflight_error(search, airspy, &message) == SessionArgsError::None);
    QVariantList ranges = search.value("searchRanges").toList();
    QVariantMap low = ranges.at(1).toMap();
    low.insert("enabled", true);
    ranges[1] = low;
    search.insert("searchRanges", ranges);
    expect("an enabled range outside the Airspy's is refused",
           dsd_qt::session_args_preflight_error(search, airspy, &message) == SessionArgsError::AirspyFrequency
               && message.contains(QStringLiteral("“Low”")) && message.contains(QStringLiteral("10.000000")));
    expect("the same search on USB passes",
           dsd_qt::session_args_preflight_error(search, SessionArgPrefs(), &message) == SessionArgsError::None);
    QVariantMap tetra = stored_system("usb");
    tetra.insert("decodeFlag", "-fT");
    tetra.insert("bandwidthKhz", 48);
    expect("TETRA's width is judged on the receiver it runs on",
           dsd_qt::session_args_preflight_error(tetra, airspy) == SessionArgsError::TetraRate);
}

/* Who fixes each refusal: Settings' Receiver for a damaged choice and a replaced start's receiver fields, Settings'
   Extra decoder arguments for the app's own, the item's editor for the rest. */
void
test_error_owner(void) {
    const SessionArgPrefs prefs;
    const QVariantMap replaced = session_args_apply_app_receiver(stored_system("usb"), receiver("usb"));
    const QVariantMap asSaved = stored_system("usb");
    expect("damaged: receiver",
           dsd_qt::session_args_error_owner(SessionArgsError::ReceiverDamaged, asSaved, prefs) == "receiver");
    for (SessionArgsError e :
         {SessionArgsError::Endpoint, SessionArgsError::RtlSerial, SessionArgsError::AirspySerial}) {
        expect("a replaced start's receiver field: receiver",
               dsd_qt::session_args_error_owner(e, replaced, prefs) == "receiver");
        expect("an As saved start's receiver field: item",
               dsd_qt::session_args_error_owner(e, asSaved, prefs) == "item");
    }
    for (SessionArgsError e : {SessionArgsError::ReceiverOptionAppExtras, SessionArgsError::ReceiverArgsAppExtras}) {
        expect("the app's extra options: appExtras",
               dsd_qt::session_args_error_owner(e, replaced, prefs) == "appExtras");
    }
    for (SessionArgsError e :
         {SessionArgsError::ReceiverOptionExtras, SessionArgsError::ReceiverArgsDecode,
          SessionArgsError::AirspyFrequency, SessionArgsError::Frequency, SessionArgsError::Source}) {
        expect("the item's own: item", dsd_qt::session_args_error_owner(e, replaced, prefs) == "item");
    }
    SessionArgPrefs unsafe;
    unsafe.extraArgs = QStringLiteral("--show-keys");
    expect("an unsafe option of the app's own: appExtras",
           dsd_qt::session_args_error_owner(SessionArgsError::UnsafeOption, asSaved, unsafe) == "appExtras");
    expect("an unsafe option of the system's: item",
           dsd_qt::session_args_error_owner(SessionArgsError::UnsafeOption, asSaved, prefs) == "item");
    expect("None has no owner", dsd_qt::session_args_error_owner(SessionArgsError::None, asSaved, prefs).isEmpty());
}

/* Remove every app receiver key, as a fresh install has none: a case that stores a choice leaves none behind. */
void
clear_receiver_keys(void) {
    QSettings stored(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
                     dsd_qt::AppPrefs::settingsApplication());
    stored.remove(QStringLiteral("receiver/choice"));
}

/* A Signal search start takes its ranges from the search model the builder is given (qt_ui.cpp wires
   SignalSearchModel::ranges()): on an Airspy receiver an enabled range below 24 MHz refuses it, though its own
   frequency is in range; without the provider there are no ranges to check. */
void
test_search_ranges_provider(void) {
    dsd_qt::AppPrefs prefs;
    dsd_qt::SessionArgsBuilder builder(&prefs);
    const QVariantMap search{{"name", "Signal search"}, {"sourceType", "rtltcp"}, {"host", "10.0.0.7"}, {"port", 1234},
                             {"freqMhz", "450.000000"}, {"signalSearch", true}};
    expect("the choice is stored", prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap()}}));
    expect("without ranges the search passes", builder.preflightError(search).isEmpty());
    builder.setSearchRanges([]() {
        return QVariantList{
            QVariantMap{{"name", "Local UHF"}, {"startMHz", "450"}, {"endMHz", "460"}, {"enabled", true}},
            QVariantMap{{"name", "Low"}, {"startMHz", "10"}, {"endMHz", "30"}, {"enabled", true}}};
    });
    const QVariantMap refused = builder.preflightError(search);
    expect("an enabled range the Airspy cannot tune refuses the search",
           refused.value("code") == "airspy-frequency" && refused.value("category") == "item"
               && refused.value("message").toString().contains(QStringLiteral("\u201cLow\u201d")));
    const QVariantMap started = builder.start(search, nullptr, QStringLiteral("search"));
    expect("and its start", !started.value("ok").toBool() && started.value("error") == "airspy-frequency"
                                && started.value("errorText").toString().contains(QStringLiteral("10.000000")));
    clear_receiver_keys();
    expect("As saved, the rtl_tcp search starts", builder.preflightError(search).isEmpty());
}

/* The QML-facing calls read the live AppPrefs: withAppReceiver(), appReceiverApplies(), preflightError() with its
   code, category and sentence, and a validation's category. */
void
test_builder_calls(void) {
    dsd_qt::AppPrefs prefs;
    dsd_qt::SessionArgsBuilder builder(&prefs);
    const QVariantMap sys = stored_system("usb");
    expect("As saved applies to nothing", !builder.appReceiverApplies(sys) && builder.withAppReceiver(sys) == sys);
    expect("As saved, a valid start has no preflight error", builder.preflightError(sys).isEmpty());
    expect("the choice is stored", prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "10.0.2.2"}, {"port", 1235}}));
    expect("an rtl_tcp receiver applies",
           builder.appReceiverApplies(sys) && builder.withAppReceiver(sys).value("host") == "10.0.2.2");
    QVariantMap tcp = stored_system("tcp");
    tcp.insert("host", "a:b");
    const QVariantMap endpoint = builder.preflightError(tcp);
    expect("a TCP endpoint the rule refuses is the item's", endpoint.value("code") == "endpoint"
                                                                && endpoint.value("category") == "item"
                                                                && !endpoint.value("message").toString().isEmpty());
    QVariantMap extras = sys;
    extras.insert("extraArgs", "-fU");
    const QVariantMap option = builder.preflightError(extras);
    expect("an input option on a replaced start names the system's field",
           option.value("code") == "receiver-option" && option.value("category") == "item"
               && option.value("message").toString().startsWith("This system's Advanced arguments"));
    const QVariantMap verdict = builder.build(extras);
    expect("a validation carries the category", !verdict.value("ok").toBool()
                                                    && verdict.value("error") == "receiver-option"
                                                    && verdict.value("category") == "item");
    expect("endpointError is the rule", dsd_qt::SessionArgsBuilder::endpointError("my host", 1234)
                                            == QStringLiteral("Enter a host name or IPv4 address."));
    expect("airspySerialValid is the native grammar",
           dsd_qt::SessionArgsBuilder::airspySerialValid("") && !dsd_qt::SessionArgsBuilder::airspySerialValid("0x12"));
    QSettings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
              dsd_qt::AppPrefs::settingsApplication())
        .setValue("receiver/choice", R"({"kind":"soapy"})");
    const QVariantMap damaged = builder.preflightError(sys);
    expect("a damaged choice is the receiver's to fix",
           damaged.value("code") == "receiver-damaged" && damaged.value("category") == "receiver");
    clear_receiver_keys();
    expect("cleared, the receiver is As saved again", prefs.appReceiver().value("kind").toString().isEmpty());
}

/* Gate r1 F1: an Airspy serial that is no text (a restored `{"serial":{}}`) names no Airspy: read as text it would be
   empty, any Airspy. The app receiver reads as damaged; a saved system's start is refused. */
void
test_airspy_serial_not_text(void) {
    for (const QVariant& serial : {QVariant(QVariantMap()), QVariant(1234), QVariant(QVariantList()), QVariant(true)}) {
        const QVariantMap airspy{{"serial", serial}};
        expect(QStringLiteral("a %1 serial is refused").arg(QString::fromLatin1(serial.typeName())),
               !dsd_qt::app_receiver_airspy_error(airspy).isEmpty()
                   && dsd_qt::app_receiver_from_map({{"kind", "airspy"}, {"airspy", airspy}}).damaged);
        QVariantMap sys = stored_system("airspy");
        sys.insert("airspy", airspy);
        SessionArgsError error = SessionArgsError::None;
        expect(QStringLiteral("a saved %1 serial refuses the start").arg(QString::fromLatin1(serial.typeName())),
               session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::AirspySerial);
    }
    expect("an empty text serial is any Airspy", dsd_qt::app_receiver_airspy_error({{"serial", QString()}}).isEmpty());
    expect("no serial is any Airspy", dsd_qt::app_receiver_airspy_error(QVariantMap()).isEmpty());
}

/* A saved Airspy's settings the engine's Airspy configuration refuses (a sample rate above 10000000 or below 225000, a
   gain mode it does not know) refuse the start before anything stops, with their own error; a rate in range, or auto,
   starts. The site chooser's switch check asks the same build, so a running session is not stopped for it. */
void
test_airspy_settings_refused(void) {
    for (const char* rate : {"25000000", "100000"}) {
        QVariantMap sys = stored_system("airspy");
        sys.insert("airspy", QVariantMap{{"serial", "0000000000000001"}, {"sample_rate", rate}});
        SessionArgsError error = SessionArgsError::None;
        expect(QStringLiteral("a saved sample rate of %1 refuses the start").arg(QString::fromLatin1(rate)),
               session_args_build(sys, SessionArgPrefs(), &error).isEmpty()
                   && error == SessionArgsError::AirspySettings);
        expect("its category and owner",
               dsd_qt::session_args_error_code(error) == "airspy-settings"
                   && dsd_qt::session_args_error_owner(error, sys, SessionArgPrefs()) == "item");
    }
    QVariantMap badMode = stored_system("airspy");
    badMode.insert("airspy", QVariantMap{{"gain_mode", "loudest"}});
    SessionArgsError modeError = SessionArgsError::None;
    expect("an unknown gain mode refuses the start",
           session_args_build(badMode, SessionArgPrefs(), &modeError).isEmpty()
               && modeError == SessionArgsError::AirspySettings);
    for (const char* rate : {"10000000", "auto"}) {
        QVariantMap sys = stored_system("airspy");
        sys.insert("airspy", QVariantMap{{"sample_rate", rate}});
        SessionArgsError error = SessionArgsError::None;
        expect(QStringLiteral("a saved sample rate of %1 starts").arg(QString::fromLatin1(rate)),
               !session_args_build(sys, SessionArgPrefs(), &error).isEmpty() && error == SessionArgsError::None);
    }
    // Extra options that choose the input themselves still run with the Airspy settings the start writes.
    QVariantMap typed = stored_system("airspy");
    typed.insert("airspy", QVariantMap{{"sample_rate", "25000000"}});
    typed.insert("extraArgs", "-i airspy:851.5M");
    SessionArgsError typedError = SessionArgsError::None;
    expect("a typed input does not pass the settings",
           session_args_build(typed, SessionArgPrefs(), &typedError).isEmpty()
               && typedError == SessionArgsError::AirspySettings);
    typed.insert("airspy", QVariantMap{{"serial", "not hex"}, {"sample_rate", "auto"}});
    expect("a typed input still leaves the serial to the decoder",
           !session_args_build(typed, SessionArgPrefs(), &typedError).isEmpty()
               && typedError == SessionArgsError::None);
    QVariantMap usb = stored_system("usb");
    usb.insert("airspy", QVariantMap{{"sample_rate", "25000000"}});
    SessionArgsError usbError = SessionArgsError::None;
    expect("another receiver ignores the Airspy settings it keeps",
           !session_args_build(usb, SessionArgPrefs(), &usbError).isEmpty() && usbError == SessionArgsError::None);
}

/* Gate r2 R19: the checks before USB judge the receiver the app builds (the saved row As saved, or the app receiver).
   When an As saved start's decode flag or extra options choose the input themselves (an -i, an --iq-replay), its
   serial, endpoint, Airspy range and AM/TETRA widths are the decoder's to judge at start, as before the app receiver;
   the source and frequency still are checked. */
void
test_typed_input_is_the_decoders(void) {
    SessionArgsError error = SessionArgsError::None;
    QVariantMap low = stored_system("airspy");
    low.insert("freqMhz", "10");
    expect("the app-built Airspy at 10 MHz is refused",
           dsd_qt::session_args_preflight_error(low, SessionArgPrefs()) == SessionArgsError::AirspyFrequency);
    for (const char* extra : {"-i airspy:145M", "-i rtl:0", "--iq-replay capture.iq", "-i airspy:10M"}) {
        low.insert("extraArgs", QLatin1String(extra));
        expect(QStringLiteral("an Advanced '%1' leaves the input to the decoder").arg(extra),
               dsd_qt::session_args_preflight_error(low, SessionArgPrefs()) == SessionArgsError::None
                   && !session_args_build(low, SessionArgPrefs(), &error).isEmpty());
    }
    QVariantMap badSerial = stored_system("usb");
    badSerial.insert("rtlSerial", "A:B");
    expect("the app-built dongle's serial is judged",
           dsd_qt::session_args_preflight_error(badSerial, SessionArgPrefs()) == SessionArgsError::RtlSerial);
    badSerial.insert("decodeFlag", "-fs -i rtl:serial=B");
    expect("an -i in the decode flag chooses the input too",
           dsd_qt::session_args_preflight_error(badSerial, SessionArgPrefs()) == SessionArgsError::None);
    QVariantMap tetra = stored_system("usb");
    tetra.insert("decodeFlag", "-fT");
    tetra.insert("bandwidthKhz", 48);
    expect("the app-built radio's TETRA rate is judged",
           dsd_qt::session_args_preflight_error(tetra, SessionArgPrefs()) == SessionArgsError::TetraRate);
    SessionArgPrefs appInput;
    appInput.extraArgs = QStringLiteral("-i airspy:145M");
    expect("an -i among the app's extra options chooses it too",
           dsd_qt::session_args_preflight_error(tetra, appInput) == SessionArgsError::None);
    QVariantMap noFreq = stored_system("usb");
    noFreq.insert("freqMhz", "abc");
    noFreq.insert("extraArgs", "-i airspy:145M");
    expect("the saved frequency is still judged",
           dsd_qt::session_args_preflight_error(noFreq, SessionArgPrefs()) == SessionArgsError::Frequency);
    // Gate r5f, r5m: -r plays MBE files, -fU takes M17 over UDP and -fB/-fP generate, none opening a receiver: a
    // restored RTL-TCP row with no host runs them As saved; a start the app receiver replaced still refuses them by
    // name.
    QVariantMap playback = stored_system("rtltcp");
    playback.insert("host", "");
    playback.insert("port", 1234);
    expect("an RTL-TCP row without a host is refused",
           dsd_qt::session_args_preflight_error(playback, SessionArgPrefs()) == SessionArgsError::Endpoint);
    for (const char* extra : {"-r capture.mbe", "-r a.mbe b.mbe", "-fB", "-f P", "-fU"}) {
        playback.insert("extraArgs", QLatin1String(extra));
        expect(QStringLiteral("an Advanced '%1' runs As saved").arg(extra),
               dsd_qt::session_args_preflight_error(playback, SessionArgPrefs()) == SessionArgsError::None
                   && !session_args_build(playback, SessionArgPrefs(), &error).isEmpty());
        expect(QStringLiteral("and '%1' is refused on a replaced start").arg(extra),
               dsd_qt::session_args_preflight_error(playback, prefs_with(receiver("usb")))
                   == SessionArgsError::ReceiverOptionExtras);
    }
    // Gate r5m: AM on an audio row whose Advanced -i opens a radio is the decoder's to judge too.
    QVariantMap tcpAm = stored_system("tcp");
    tcpAm.insert("host", "127.0.0.1");
    tcpAm.insert("decodeFlag", "-f M");
    expect("AM on TCP audio is refused",
           dsd_qt::session_args_preflight_error(tcpAm, SessionArgPrefs()) == SessionArgsError::AmNeedsRadio);
    tcpAm.insert("extraArgs", "-i rtl:0");
    expect("unless an Advanced -i opens a radio",
           dsd_qt::session_args_preflight_error(tcpAm, SessionArgPrefs()) == SessionArgsError::None);
    QVariantMap replaced = stored_system("usb");
    replaced.insert("freqMhz", "10");
    replaced.insert("extraArgs", "-i airspy:145M");
    expect("a replaced start runs on the app receiver, judged whatever -i the extras name",
           dsd_qt::session_args_preflight_error(replaced, prefs_with(receiver("airspy")))
               == SessionArgsError::AirspyFrequency);
}

/* Gate r5m: a stored Airspy serial as the text that names it: text as it is, none as "" (any), an exact whole number
   below 2^53 in digits; anything else (2^53 and up, a fraction, a negative, a list, an object, null) is no text. */
void
test_airspy_serial_text(void) {
    const QVariant none;
    expect("no serial is any", dsd_qt::app_receiver_airspy_serial_text(none) == QVariant(QString()));
    expect("text stays",
           dsd_qt::app_receiver_airspy_serial_text(QVariant("0123456789ABCDEF")) == QVariant("0123456789ABCDEF"));
    expect(
        "an exact whole number is its digits",
        dsd_qt::app_receiver_airspy_serial_text(QVariant(qlonglong{1234567890123456})) == QVariant("1234567890123456")
            && dsd_qt::app_receiver_airspy_serial_text(QVariant(1234567890123456.0)) == QVariant("1234567890123456"));
    expect("2^53 - 1 is", dsd_qt::app_receiver_airspy_serial_text(QVariant(qlonglong{9007199254740991}))
                              == QVariant("9007199254740991"));
    for (const QVariant& bad : {QVariant(qlonglong{9007199254740993}), QVariant(9007199254740992.0), QVariant(1234.5),
                                QVariant(qlonglong{-1}), QVariant(QVariantList()), QVariant(QVariantMap()),
                                QVariant(true), QVariant::fromMetaType(QMetaType::fromType<std::nullptr_t>())}) {
        expect(QStringLiteral("'%1' is no text").arg(bad.toString()),
               dsd_qt::app_receiver_airspy_serial_text(bad).isNull());
    }
}

/* Gate r5z: an Airspy's effective settings fill the engine's defaults, so a default left out and the same default saved
   are one receiver; the serial compares without case; another setting is another receiver. */
void
test_effective_airspy(void) {
    const QVariantMap sparse{{"serial", "00000000000000AB"}};
    const QVariantMap spelled{
        {"serial", "00000000000000ab"}, {"sample_rate", "0"}, {"gain_mode", "Sensitivity"}, {"bias_tee", "off"}};
    expect("a default spelled out is the same receiver",
           dsd_qt::session_args_effective_airspy(sparse) == dsd_qt::session_args_effective_airspy(spelled));
    expect("every key is filled", dsd_qt::session_args_effective_airspy({}).size() == 11);
    expect("another gain mode is another receiver",
           dsd_qt::session_args_effective_airspy(sparse)
               != dsd_qt::session_args_effective_airspy({{"serial", "00000000000000AB"}, {"gain_mode", "linearity"}}));
    expect("a serial no text names is none of them",
           dsd_qt::session_args_effective_airspy({{"serial", QVariantList()}}).value("serial") == QStringLiteral("?"));
}

/* Gate r1 F5: the editors show a switch as the engine reads it: a decimal 1 with a sign or a leading zero is on. */
void
test_airspy_switch_values(void) {
    for (const QVariant& on : {QVariant("on"), QVariant("YES"), QVariant(" true "), QVariant(true), QVariant(1),
                               QVariant("1"), QVariant("01"), QVariant("+1")}) {
        expect(QStringLiteral("'%1' is on").arg(on.toString()),
               dsd_qt::SessionArgsBuilder::airspyValue("bias_tee", on) == "1");
    }
    for (const QVariant& off : {QVariant("off"), QVariant("0"), QVariant("+0"), QVariant("2"), QVariant(false)}) {
        expect(QStringLiteral("'%1' is not on").arg(off.toString()),
               dsd_qt::SessionArgsBuilder::airspyValue("bias_tee", off) != "1");
    }
}

/* Gate r1 F10: a Resume of a paused search checks its ranges against the receiver the running session is on. */
void
test_search_resume_check(void) {
    const QVariantList ranges{
        QVariantMap{{"name", "Local UHF"}, {"startMHz", "450"}, {"endMHz", "460"}, {"enabled", true}},
        QVariantMap{{"name", "Low"}, {"startMHz", "10"}, {"endMHz", "30"}, {"enabled", true}}};
    expect("a running Airspy refuses a range it cannot tune",
           dsd_qt::session_args_search_resume_error(ranges, QVariantMap{{"sourceType", "airspy"}})
               .contains(QStringLiteral("“Low”")));
    for (const char* kind : {"usb", "rtltcp", ""}) {
        expect(QStringLiteral("a running %1 does not").arg(kind),
               dsd_qt::session_args_search_resume_error(ranges, QVariantMap{{"sourceType", QLatin1String(kind)}})
                   .isEmpty());
    }
    expect("no running receiver does not", dsd_qt::session_args_search_resume_error(ranges, QVariantMap()).isEmpty());
}

/* Gate r2 G9: a port is decimal digits, any number of them, in 1..65535 after a checked conversion. */
void
test_port_digits(void) {
    for (const char* port : {"001234", "1234", "65535", "0000000000000001"}) {
        expect(QStringLiteral("port '%1' is one").arg(port),
               dsd_qt::session_args_endpoint_error("10.0.2.2", QString::fromLatin1(port)).isEmpty());
    }
    for (const char* port : {"0", "65536", "0065536", "99999999999999999999999", "1e3", "+1234", " ", ""}) {
        expect(QStringLiteral("port '%1' is none").arg(port),
               !dsd_qt::session_args_endpoint_error("10.0.2.2", QString::fromLatin1(port)).isEmpty());
    }
}

/* Gate r2 G1: an app receiver field stored as anything but text is malformed, never "any": a choice carrying one is
   refused. */
void
test_receiver_fields_are_text(void) {
    expect("a usb serial that is no text is refused",
           !dsd_qt::app_receiver_error({{"kind", "usb"}, {"rtlSerial", QVariantMap()}}).isEmpty());
    expect("an rtl_tcp host that is no text is refused",
           !dsd_qt::app_receiver_error({{"kind", "rtltcp"}, {"host", QVariantList()}, {"port", 1234}}).isEmpty());
    expect("an absent usb serial is any dongle", dsd_qt::app_receiver_error({{"kind", "usb"}}).isEmpty());
}

/* Gate r3 H4: a restored row's port that is no whole number (a JSON true, 1234.6) stays no port through the load, so
   the start's endpoint rule refuses it, rather than starting on the 1 or 1235 a conversion makes of it. */
void
test_persisted_row_ports(void) {
    const QString file = QStringLiteral("saved_systems.json");
    const QJsonArray previous = dsd_qt::json_store_load_array(file);

    const struct {
        QJsonValue port;
        const char* source = nullptr;
        bool starts = false;
    } cases[] = {
        {QJsonValue(true), "rtltcp", false},
        {QJsonValue(1234.6), "rtltcp", false},
        {QJsonValue(true), "tcp", false},
        {QJsonValue(1234.6), "tcp", false},
        {QJsonValue(1234), "rtltcp", true},
        {QJsonValue(1234.0), "tcp", true},
        {QJsonValue("01234"), "rtltcp", true},
        {QJsonValue(1234.0000001), "rtltcp", false},
        {QJsonValue("12a"), "rtltcp", false},
        // Gate r5y: a UDP input's port too, which loads as 0 and the engine would read as its default port.
        {QJsonValue(1234.6), "udp", false},
        {QJsonValue(true), "udp", false},
        {QJsonValue("12a"), "udp", false},
        {QJsonValue(7355), "udp", true},
        {QJsonValue("07355"), "udp", true},
    };

    for (const auto& c : cases) {
        const QJsonObject row{{"uid", "5c7b0c02-2b8b-4a52-9d55-6a3a2f1c0f11"},
                              {"name", "Restored"},
                              {"sourceType", QLatin1String(c.source)},
                              {"host", "10.0.2.2"},
                              {"port", c.port},
                              {"freqMhz", "851.375"}};
        expect("the row is written", dsd_qt::json_store_save_array(file, QJsonArray{row}));
        const dsd_qt::SavedSystemsModel systems;
        SessionArgsError error = SessionArgsError::None;
        const bool built = !session_args_build(systems.get(0), SessionArgPrefs(), &error).isEmpty();
        expect(QStringLiteral("%1 port %2 %3")
                   .arg(QLatin1String(c.source),
                        QString::fromUtf8(QJsonDocument(QJsonArray{c.port}).toJson(QJsonDocument::Compact)),
                        c.starts ? QStringLiteral("starts") : QStringLiteral("is refused")),
               built == c.starts && (c.starts || error == SessionArgsError::Endpoint));
        expect(
            QStringLiteral("and %1's preflight agrees, the item fixing it").arg(QLatin1String(c.source)),
            c.starts
                ? dsd_qt::session_args_preflight_error(systems.get(0), SessionArgPrefs()) == SessionArgsError::None
                : dsd_qt::session_args_preflight_error(systems.get(0), SessionArgPrefs()) == SessionArgsError::Endpoint
                      && dsd_qt::session_args_error_owner(SessionArgsError::Endpoint, systems.get(0), SessionArgPrefs())
                             == QStringLiteral("item"));
    }
    expect("the saved systems are put back", dsd_qt::json_store_save_array(file, previous));
}

/* Gate r5y: a host is no longer than the decoder's host fields hold with their terminator (1023 characters). */
void
test_host_length(void) {
    expect("the fields hold 1023 characters", dsd_qt::kAppReceiverHostMax == 1023U);
    expect("a host at the limit is one", dsd_qt::session_args_endpoint_error(QString(1023, 'a'), 1234).isEmpty());
    expect("one past it is none", dsd_qt::session_args_endpoint_error(QString(1024, 'a'), 1234)
                                      == QString::fromLatin1(dsd_qt::kAppReceiverHostText));
    expect("spaces around it are not counted",
           dsd_qt::session_args_endpoint_error(QStringLiteral(" ") + QString(1023, 'a') + QStringLiteral(" "), 1234)
               .isEmpty());
    expect("the app receiver refuses one past it",
           !dsd_qt::app_receiver_error({{"kind", "rtltcp"}, {"host", QString(1024, 'a')}, {"port", 1234}}).isEmpty());
}

/* Gate r3 H9: an Airspy serial is exactly 16 hex digits, with nothing after them. */
void
test_serial_end(void) {
    expect("a trailing newline is no serial", !dsd_qt::app_receiver_airspy_serial_valid("3A2B4C5D6E7F8091\n"));
    expect("nor a non-ASCII digit", !dsd_qt::app_receiver_airspy_serial_valid(QString(15, '0') + QChar(0x0660)));
    expect("16 hex digits are one", dsd_qt::app_receiver_airspy_serial_valid("3a2b4c5d6e7f8091"));
}

/* Gate r4 R22: the receiver a start uses (the USB gate, auto-start, the accepted record) is the one the app builds:
   the resolved map's own fields, never read back from an argv. With an app receiver its options come last, so the
   argv opens exactly that receiver; As saved, Advanced arguments that choose another input are a documented limit,
   described by the saved row. */
void
test_receiver_of_map(void) {
    using dsd_qt::session_args_receiver_of_map;
    using dsd_qt::session_args_start_receiver;
    QVariantMap sys = stored_system("usb");
    sys.insert("extraArgs", "-i rtl:serial=X:851M --iq-replay capture.iq");
    QVariantMap r = session_args_receiver_of_map(sys);
    expect("As saved, the saved dongle, whatever the Advanced arguments say",
           r.value("kind") == "usb" && r.value("rtlSerial") == "OWN" && !r.contains("filePath"));
    QVariantMap start = session_args_start_receiver(sys, SessionArgPrefs());
    expect("and the gate asks for it", start.value("kind") == "usb" && start.value("serial") == "OWN");
    start = session_args_start_receiver(sys, prefs_with(receiver("airspy")));
    expect("an app Airspy names its serial",
           start.value("kind") == "airspy" && start.value("serial") == "3A2B4C5D6E7F8091");
    start = session_args_start_receiver(sys, prefs_with(receiver("rtltcp")));
    expect("an app rtl_tcp server names no serial",
           start.value("kind") == "rtltcp" && start.value("serial").toString().isEmpty());
    r = session_args_receiver_of_map(session_args_apply_app_receiver(sys, receiver("rtltcp")));
    expect("its endpoint", r.value("host") == "192.168.1.5" && r.value("port").toInt() == 1235
                               && r.value("rtlSerial").toString().isEmpty());
    start = session_args_start_receiver(stored_system("file"), prefs_with(receiver("usb")));
    expect("a file row keeps its own file under any receiver",
           start.value("kind") == "file" && start.value("filePath") == QStringLiteral("/sdcard/capture.wav"));
    r = session_args_receiver_of_map(stored_system("airspy"));
    expect("a saved Airspy's settings",
           r.value("kind") == "airspy" && r.value("airspy").toMap().value("serial") == "0000000000000001");
    dsd_qt::AppPrefs prefs;
    dsd_qt::SessionArgsBuilder builder(&prefs);
    expect("startReceiver() is the same answer on the live prefs, a scan list's alike",
           builder.startReceiver(sys) == session_args_start_receiver(sys, dsd_qt::session_args_prefs(&prefs))
               && builder.startReceiver(sys, true) == builder.startReceiver(sys));
}

/* Gate r5 L6: a decode preset the extra options carry (the system's or the app's, either form) comes after the decode
   flag, so the AM and TETRA needs are the decoder's to judge (R19); a live preset, written after them, is the decode
   flag again, so it is judged. */
void
test_typed_presets(void) {
    QVariantMap tetra = stored_system("usb");
    tetra.insert("decodeFlag", "-f T");
    tetra.insert("bandwidthKhz", 48);
    expect("TETRA at 48 kHz is refused",
           dsd_qt::session_args_preflight_error(tetra, SessionArgPrefs()) == SessionArgsError::TetraRate);
    for (const char* extra : {"-fs", "-f s", "-g 2 -fs"}) {
        QVariantMap typed = tetra;
        typed.insert("extraArgs", QLatin1String(extra));
        SessionArgsError error = SessionArgsError::None;
        const bool built = !session_args_build(typed, SessionArgPrefs(), &error).isEmpty();
        expect(QStringLiteral("extra '%1' leaves the preset to the decoder").arg(extra),
               dsd_qt::session_args_preflight_error(typed, SessionArgPrefs()) == SessionArgsError::None && built
                   && error == SessionArgsError::None);
    }
    SessionArgPrefs appPreset;
    appPreset.extraArgs = QStringLiteral("-fs");
    expect("and so does the app's", dsd_qt::session_args_preflight_error(tetra, appPreset) == SessionArgsError::None);
    QVariantMap typedTetra = stored_system("usb");
    typedTetra.insert("decodeFlag", "-fs");
    typedTetra.insert("extraArgs", "-fT");
    typedTetra.insert("bandwidthKhz", 48);
    expect("a TETRA preset in the extras is the decoder's too",
           dsd_qt::session_args_preflight_error(typedTetra, SessionArgPrefs()) == SessionArgsError::None);
    QVariantMap am = stored_system("udp");
    am.insert("decodeFlag", "-fM");
    expect("AM on audio is refused",
           dsd_qt::session_args_preflight_error(am, SessionArgPrefs()) != SessionArgsError::None);
    am.insert("extraArgs", "-fs");
    expect("unless the extras choose the preset",
           dsd_qt::session_args_preflight_error(am, SessionArgPrefs()) == SessionArgsError::None);
    // A live preset takes the three-character form only (radio_settings_valid()), and the decode flag matches it.
    QVariantMap live = tetra;
    live.insert("decodeFlag", "-fT");
    live.insert("extraArgs", "-fs");
    live.insert("radioSettings", QVariantMap{{"decodeFlag", "-fT"}});
    SessionArgsError liveError = SessionArgsError::None;
    const bool liveBuilt = !session_args_build(live, SessionArgPrefs(), &liveError).isEmpty();
    expect("a live preset is written last, so it is judged, by the preflight and the build",
           dsd_qt::session_args_preflight_error(live, SessionArgPrefs()) == SessionArgsError::TetraRate && !liveBuilt
               && liveError == SessionArgsError::TetraRate);
}

/* Gate r4 K4, K5: an AM width the decode flag or extra options set is the decoder's to judge; -f's argument is read
   by the short-option rules, so "-f T" is TETRA as "-fT" is. */
void
test_typed_widths_and_modes(void) {
    QVariantMap am = stored_system("usb");
    am.insert("decodeFlag", "-fM");
    am.insert("bandwidthKhz", 6);
    expect("AM at 6 kHz is refused",
           dsd_qt::session_args_preflight_error(am, SessionArgPrefs()) == SessionArgsError::AmBandwidth);
    for (const char* extra : {"--am-bandwidth-hz 4000", "--am-bandwidth-hz=4000"}) {
        QVariantMap typed = am;
        typed.insert("extraArgs", QLatin1String(extra));
        expect(QStringLiteral("'%1' leaves the AM width to the decoder").arg(extra),
               dsd_qt::session_args_preflight_error(typed, SessionArgPrefs()) == SessionArgsError::None);
    }
    SessionArgPrefs appWidth;
    appWidth.extraArgs = QStringLiteral("--am-bandwidth-hz 4000");
    expect("and so does the app's", dsd_qt::session_args_preflight_error(am, appWidth) == SessionArgsError::None);
    for (const char* flag : {"-fT", "-f T", "-fs -f T"}) {
        QVariantMap tetra = stored_system("usb");
        tetra.insert("decodeFlag", QLatin1String(flag));
        tetra.insert("bandwidthKhz", 48);
        expect(QStringLiteral("'%1' is TETRA").arg(flag),
               dsd_qt::session_args_preflight_error(tetra, SessionArgPrefs()) == SessionArgsError::TetraRate);
        tetra.remove("bandwidthKhz");
        expect(QStringLiteral("'%1' runs at 72 kHz").arg(flag),
               dsd_qt::session_args_effective_bandwidth_khz(QLatin1String(flag), "usb", -1, 48) == 72);
    }
    QVariantMap notTetra = stored_system("usb");
    notTetra.insert("decodeFlag", "-fT -fs");
    notTetra.insert("bandwidthKhz", 48);
    expect("the last -f is the mode",
           dsd_qt::session_args_preflight_error(notTetra, SessionArgPrefs()) == SessionArgsError::None);
    test_typed_presets();
}

/* Gate r4 K7: a port is exactly whole: a fraction however small is none. */
void
test_port_exactly_whole(void) {
    expect("1234.0000001 is no port", !dsd_qt::session_args_endpoint_error("10.0.2.2", 1234.0000001).isEmpty());
    expect("1234.0 is one", dsd_qt::session_args_endpoint_error("10.0.2.2", 1234.0).isEmpty());
    expect("a stored 1234.0000001 is damaged",
           dsd_qt::app_receiver_from_stored(R"({"kind":"rtltcp","host":"a","port":1234.0000001})", true)
               .value("damaged")
               .toBool());
    expect("a stored 1234.0 is a port",
           !dsd_qt::app_receiver_from_stored(R"({"kind":"rtltcp","host":"a","port":1234.0})", true)
                .value("damaged")
                .toBool());
}

/* Gate r4 K3: an extra -P with no storage to record into is the app's own extra options' to remove, when they hold it:
   the verdict names the owner by the prefs the final build ran with. */
void
test_no_storage_owner(void) {
    class Sessions : public dsd_qt::RecordingSessions {
      public:
        QString
        beginSession(const QString&, const QString&, const QString&) override {
            return QString();
        }

        void
        endSession() override {}
    } sessions;

    class Host : public dsd_qt::DecoderHost {
      public:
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
            return true;
        }

        void
        stop() override {}
    } host;

    dsd_qt::AppPrefs prefs;
    const QString extras = prefs.extraArgs();
    prefs.setExtraArgs(QStringLiteral("-P"));
    dsd_qt::SessionArgsBuilder builder(&prefs);
    builder.setRecordingSessions(&sessions);
    QVariantMap sys = stored_system("usb");
    sys.insert("uid", "sys-k3");
    const QVariantMap result = builder.start(sys, &host, QStringLiteral("saved"));
    expect("an extra -P with no storage is refused",
           !result.value("ok").toBool() && result.value("error") == "call-recording-option");
    expect("and is the app's extra options' to fix", result.value("category") == "appExtras");
    prefs.setExtraArgs(QString());
    sys.insert("extraArgs", "-P");
    expect("the system's own -P is the system's",
           builder.start(sys, &host, QStringLiteral("saved")).value("category") == "item");
    prefs.setExtraArgs(extras);
}

} // namespace

int
session_args_receiver_tests(void) {
    test_airspy_serial_not_text();
    test_airspy_settings_refused();
    test_typed_input_is_the_decoders();
    test_port_digits();
    test_receiver_fields_are_text();
    test_persisted_row_ports();
    test_serial_end();
    test_airspy_switch_values();
    test_airspy_serial_text();
    test_host_length();
    test_effective_airspy();
    test_search_resume_check();
    test_apply_matrix();
    test_unreplaced_argv();
    test_receiver_options_last();
    test_replaced_start_refusals();
    test_airspy_frequency();
    test_error_owner();
    test_builder_calls();
    test_search_ranges_provider();
    test_receiver_of_map();
    test_typed_widths_and_modes();
    test_port_exactly_whole();
    test_no_storage_owner();
    return g_failures;
}
