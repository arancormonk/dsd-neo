// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "session_args_cases.h"

#include <QByteArray>
#include <QChar>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLatin1String>
#include <QMap>
#include <QMetaType>
#include <QUrl>
#include <QVariantHash>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

#include <dsd-neo/app_control/session_message.h>

#include "app_receiver.h"
#include "session_args.h"

using dsd_qt::SessionArgPrefs;
using dsd_qt::SessionArgsError;
using dsd_session::MessageId;

/* ---- Values and options ---- */

QVariantList
typed_values() {
    return {QVariant(),
            QVariant::fromMetaType(QMetaType::fromType<std::nullptr_t>()),
            true,
            false,
            0,
            2,
            -1,
            70000,
            QVariant::fromValue(static_cast<short>(1234)),
            1234U,
            4294967297LL,
            std::numeric_limits<qulonglong>::max(),
            0.4,
            1234.0,
            1234.0000001,
            1234.5F,
            "",
            "1",
            " 001234 ",
            "+5",
            "1e3",
            "65536",
            "airspy",
            QString(QChar(0xD800)),
            QByteArray("1234"),
            QByteArray("0123456789ABCDEF"),
            QByteArray("rtltcp"),
            QUrl("1"),
            QStringList{"1"},
            QVariantList{1, "b"},
            QVariantMap{},
            QVariantMap{{"serial", 5}, {"other", 1}},
            QVariant::fromValue(QVariantHash{{"decodeFlag", "-fs"}, {"modulation", 1}}),
            QVariant::fromValue(QVariantHash{{"modulation", "2"}})};
}

const QStringList&
key_types() {
    static const QStringList types{"", "basic", "hex", "rc4", "scrambler", "m17Scrambler", "m17Aes", "Hex", "aes"};
    return types;
}

const QStringList&
flags() {
    static const QStringList known{"",    "-fa", "-fA", "-ft", "-f1",     "-f2",      "-mq",      "-fs", "-fi",
                                   "-fn", "-fm", "-fp", "-fz", "-fd",     "-fy",      "-fx",      "-fT", "-fM",
                                   "-fU", "-f",  "-f ", "   ", "-f1 -mq", "-mq -f1 ", "-fs\t-ft", "fs",  "-F1"};
    return known;
}

const QStringList&
squelches() {
    static const QStringList known{"",         "off",      "OFF",       "0",         "-60",
                                   "-60.5",    "0.001",    "auto",      "auto+2",    "auto+3",
                                   "auto+30",  "auto+31",  "auto+03",   "auto+300",  "auto+99999999999",
                                   "noise",    "noise+10", "noise+10 ", " off",      "noise+ 1",
                                   "noise++5", "auto+",    "auto-5",    "Auto+5",    "auto+10\n",
                                   "off\n",    "off\n\n",  "\n",        "auto+1\n0", "-60 dB",
                                   "1e-3",     "1e400",    "nan",       "+",         "xauto+5",
                                   "auto+5+5", "noise+5a"};
    return known;
}

const QStringList&
option_words() {
    static const QStringList known{"-i",
                                   "-ia.wav",
                                   "-i\uFEFF",
                                   "-f",
                                   "-fU",
                                   "-fBx",
                                   "-fs",
                                   "-c",
                                   "-c5",
                                   "-F",
                                   "-Fe",
                                   "-Fi",
                                   "-FfP",
                                   "-F\u00E9",
                                   "-\u00E9",
                                   "-\u00E9F",
                                   "-:",
                                   "-r",
                                   "-w",
                                   "-P",
                                   "-7",
                                   "-7calls",
                                   "-N",
                                   "-T",
                                   "-",
                                   "--",
                                   "---",
                                   "x",
                                   "U",
                                   "\uFEFF",
                                   "\u00A0",
                                   "\u00A0-F",
                                   "--bogus",
                                   "--bogus=1",
                                   "--api-token",
                                   "--api-token=-7",
                                   "--config",
                                   "--if-hz",
                                   "--iq-replay",
                                   "--enc-lockout",
                                   "--squelch",
                                   "--squelch=off",
                                   "--airspy-serial",
                                   "--airspy-serial=1",
                                   "--analog-record-max-gap-ms",
                                   "--iq-capture=a"};
    return known;
}

const QStringList&
gated_options() {
    static const QStringList known{"--show-keys",
                                   "--trunk-scan-hold",
                                   "--trunk-scan",
                                   "--p25-bandplan",
                                   "--iq-replay",
                                   "--scan-voice-only",
                                   "--no-scan-voice-only",
                                   "--scan-skip-silent",
                                   "--scan-skip-silent-ms",
                                   "--no-scan-skip-silent",
                                   "--wav-journal",
                                   "--rdio-api-delete-after-upload",
                                   "--frontend",
                                   "--config",
                                   "--no-config",
                                   "--profile",
                                   "--strict-config",
                                   "--print-config",
                                   "--validate-config",
                                   "--dump-config-template",
                                   "--list-profiles",
                                   "--interactive-setup",
                                   "--iq-info",
                                   "--rtl-list",
                                   "--airspy-list",
                                   "--calc-lcn",
                                   "--api",
                                   "--api-bind",
                                   "--api-token",
                                   "--api-token-file",
                                   "--iq-capture",
                                   "--iq-capture-format",
                                   "--iq-capture-max-mb",
                                   "--iq-replay-rate",
                                   "--analog-record-max-gap-ms",
                                   "--analog-record-preroll-ms",
                                   "--airspy-serial",
                                   "--SHOW-KEYS"};
    return known;
}

/* ---- Random ones ---- */

/* The splitmix64 sequence. */
unsigned
draw(unsigned count) {
    static std::uint64_t state = 899;
    state += 0x9E3779B97F4A7C15U;
    std::uint64_t mixed = state;
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9U;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBU;
    return static_cast<unsigned>(((mixed ^ (mixed >> 31)) >> 32) % count);
}

namespace {

QChar
special_unit() {
    static const QString kSpecial = QStringLiteral(
        "\n\t  \u00A0\u3000--::++..//\\001199aAfFgxX%1\uFB00\uFB03\u00DF\u017F\u0130\u0131\u212A\u00E9\uFEFF");
    switch (draw(8)) {
        case 0: return QChar(static_cast<char16_t>(0xD800U + draw(0x800)));
        case 1: return QChar(static_cast<char16_t>(draw(0x10000)));
        case 2: return QChar(u'\0');
        default: return one_of(kSpecial);
    }
}

} // namespace

QString
spoiled(QString text) {
    const unsigned spoil = draw(2);
    for (unsigned left = spoil * (1 + draw(3)); left > 0; --left) {
        const auto at = static_cast<qsizetype>(draw(static_cast<unsigned>(text.size()) + 1));
        text.remove(at, draw(2));
        if (draw(3) != 0) {
            text.insert(at, special_unit());
        }
    }
    return text;
}

QVariant
field_value(const QStringList& texts) {
    static const QVariantList kTyped = typed_values();
    return draw(8) == 0 ? one_of(kTyped) : QVariant(spoiled(one_of(texts)));
}

QVariantMap
random_airspy() {
    static const QStringList kValues{"0", "1", "5", "10", "14", "22", "auto", "on", "off", "manual", "linearity"};
    static const QStringList kSerials{"", "0123456789ABCDEF", "fedcba9876543210"};
    QVariantMap airspy;
    for (unsigned left = draw(4); left > 0; --left) {
        /* One draw a statement: compilers do not agree on the order of arguments. */
        const QString key = one_of(dsd_qt::app_receiver_airspy_keys());
        airspy.insert(key, field_value(kValues));
    }
    if (draw(2) == 0) {
        airspy.insert("serial", field_value(kSerials));
    }
    return airspy;
}

QString
random_key() {
    static const QList<int> kWidths{1, 2, 4, 5, 6, 10, 16, 32, 48, 64};
    static const QString kDigits = QStringLiteral("0123456789abcdefABCDEF");
    QString key = draw(4) == 0 ? QStringLiteral("0x") : QString();
    const bool decimal = draw(3) == 0;
    for (int left = one_of(kWidths); left > 0; --left) {
        key += decimal ? kDigits.at(draw(10)) : one_of(kDigits);
    }
    return spoiled(key);
}

QString
random_options() {
    QStringList options;
    for (unsigned left = draw(6); left > 0; --left) {
        options << one_of(draw(4) == 0 ? gated_options() : option_words());
    }
    return spoiled(options.join(QLatin1Char(' ')));
}

/* ---- Whole starts ---- */

QVariantMap
sound_system(const QString& source) {
    QVariantMap system{{"sourceType", source}, {"name", "Site %1"}, {"freqMhz", "155.5"}, {"decodeFlag", "-ft"}};
    if (source == QLatin1String("rtltcp") || source == QLatin1String("tcp") || source == QLatin1String("udp")) {
        system.insert("host", " 192.0.2.1 ");
        system.insert("port", 1234);
    }
    if (source == QLatin1String("file")) {
        system.insert("filePath", "calls/a.wav");
    }
    return system;
}

namespace {

StartCase
fault(SessionArgsError error, const QVariantMap& fields, const QString& appExtras = QString()) {
    StartCase out;
    out.system = fields;
    out.prefs.extraArgs = appExtras;
    out.error = error;
    return out;
}

/* The same, but for a setting of the app's. */
template <typename Change>
StartCase
fault(SessionArgsError error, const QVariantMap& fields, const QString& appExtras, Change change) {
    StartCase out = fault(error, fields, appExtras);
    change(out.prefs);
    return out;
}

void
use_receiver(SessionArgPrefs& prefs) {
    prefs.appReceiver.kind = QStringLiteral("usb");
}

QString
joined_options(const QString& first, const QString& second) {
    return first.isEmpty() || second.isEmpty() ? first + second : first + QLatin1Char(' ') + second;
}

} // namespace

const QList<StartCase>&
faulty_starts() {
    using E = SessionArgsError;
    const auto file = [](const char* path, const char* flag) {
        return QVariantMap{{"sourceType", "file"}, {"filePath", path}, {"decodeFlag", flag}};
    };
    const auto airspy = [](const char* key, const QVariant& value) {
        return QVariantMap{{"sourceType", "airspy"}, {"airspy", QVariantMap{{key, value}}}};
    };
    const QVariantList low{QVariantMap{{"enabled", true}, {"name", "Low %1"}, {"startMHz", 10}, {"endMHz", 30}}};
    static const QList<StartCase> kFaults{
        fault(E::ReceiverDamaged, {}, {}, [](SessionArgPrefs& prefs) { prefs.appReceiver.damaged = true; }),
        fault(E::ReceiverOptionDecode, {{"decodeFlag", "-fU"}}, {}, use_receiver),
        fault(E::ReceiverArgsDecode, {{"decodeFlag", "x"}}, {}, use_receiver),
        fault(E::ReceiverOptionExtras, {{"extraArgs", "-r a"}}, {}, use_receiver),
        fault(E::ReceiverArgsExtras, {{"extraArgs", "x"}}, {}, use_receiver),
        fault(E::ReceiverOptionAppExtras, {}, "-fB", use_receiver),
        fault(E::ReceiverArgsAppExtras, {}, "x", use_receiver),
        fault(E::UnsafeOption, {{"extraArgs", "--show-keys"}}),
        fault(E::UnsafeOption, {}, "-Fe"),
        fault(E::UnsafeOption, {{"decodeFlag", "--trunk-scan-hold"}}),
        fault(E::ExtraIncomplete, {{"extraArgs", "-c"}}),
        fault(E::ExtraIncomplete, {}, "--"),
        fault(E::FixedStreamInput, {{"extraArgs", "-i IQTCP:192.0.2.1:5:240k:cs16"}}),
        fault(E::FixedStreamInput, {}, "-i IfAudio"),
        fault(E::FixedStreamInput, {{"decodeFlag", "-i iqudp:192.0.2.1:5:240k:cs16"}}),
        fault(E::IqCaptureOption, {{"extraArgs", "--iq-capture a"}}),
        fault(E::CallRecordingOption, {}, "-7 a"),
        fault(E::CallRecordingStaticWav, {{"extraArgs", "-w a.wav"}}, {},
              [](SessionArgPrefs& prefs) { prefs.recordCalls = true; }),
        fault(E::CallRecordingNoStorage, {{"extraArgs", "-P"}}, {},
              [](SessionArgPrefs& prefs) { prefs.recordingUnavailable = true; }),
        fault(E::WindowOption, {}, "-N", [](SessionArgPrefs& prefs) { prefs.desktopWindow = true; }),
        fault(E::FixedStreamInput, file("IfAudio:1", "-ft")),
        fault(E::FixedStreamInput, file("IQUDP:a", "-fM")),
        fault(E::IqCaptureFile, file("a.iq", "-ft")),
        fault(E::IqCaptureFile, {{"extraArgs", "-i b.iq"}}),
        fault(E::IqCaptureFile, {}, "-i c.IQ.json"),
        fault(E::IqCaptureRequest, {}, {},
              [](SessionArgPrefs& prefs) { prefs.iqCapturePath = QStringLiteral("a.iq"); }),
        fault(E::UnsafeOption, {{"radioSettings", QVariantMap{{"modulation", "5"}}}}),
        fault(E::UnsafeOption, {{"radioSettings", QVariantMap{{"decodeFlag", "-fd"}}}}),
        fault(E::Source, {{"sourceType", "soapy"}}),
        fault(E::AirspySerial, airspy("serial", 5)),
        fault(E::AirspySettings, airspy("sample_rate", "10000001")),
        fault(E::Endpoint, {{"sourceType", "rtltcp"}, {"host", "a b"}}),
        fault(E::Endpoint, {{"sourceType", "tcp"}, {"host", "a"}, {"port", "65536"}}),
        fault(E::Endpoint, {{"sourceType", "udp"}, {"port", true}}),
        fault(E::RtlSerial, {{"rtlSerial", "a:b"}}),
        fault(E::Frequency, {{"freqMhz", "155.5M"}}),
        fault(E::AmBandwidth, {{"decodeFlag", "-fM"}, {"bandwidthKhz", 6}}),
        fault(E::TetraRate, {{"decodeFlag", "-fT"}, {"bandwidthKhz", 48}}),
        fault(E::AmNeedsRadio, file("a.bin", "-fM")),
        fault(E::RecordingMissing, file(" ", "-fT")),
        fault(E::TetraNeedsIq, file("a.wav", "-fT")),
        fault(E::AirspyFrequency, {{"sourceType", "airspy"}, {"signalSearch", true}, {"searchRanges", low}}),
        fault(E::AirspyFrequency, {{"sourceType", "airspy"}, {"freqMhz", "10"}}),
        fault(E::Ppm, {{"ppm", "1.5"}}),
        fault(E::Hangtime, {{"hangtime", "30.01"}}),
        fault(E::Hangtime, {}, {}, [](SessionArgPrefs& prefs) { prefs.hangtimeSec = -1.0; }),
        fault(E::ProfileProtocol, {{"decryptionProtocol", "ysf"}}),
        fault(E::KeyConflict, {{"encKeyType", "basic"}, {"keyCsvPath", "keys.csv"}}),
        fault(E::KeyType, {{"encKeyValue", "1"}}),
        fault(E::KeyBasic, {{"encKeyType", "basic"}, {"encKeyValue", "256"}}),
        fault(E::KeyHex, {{"encKeyType", "hex"}, {"encKeyValue", "12"}}),
        fault(E::KeyRc4, {{"encKeyType", "rc4"}, {"encKeyValue", "x"}}),
        fault(E::KeyScrambler, {{"encKeyType", "scrambler"}, {"encKeyValue", "32768"}}),
        fault(E::KeyM17Scrambler, {{"encKeyType", "m17Scrambler"}, {"encKeyValue", "00"}}),
        fault(E::KeyM17Aes, {{"encKeyType", "m17Aes"}, {"encKeyValue", "12"}}),
        fault(E::ForceKey, {{"encForceKey", 3}}),
        fault(E::ForceKey, {{"encForceKey", QVariant::fromMetaType(QMetaType::fromType<std::nullptr_t>())}}),
        fault(E::ExtraStructure, {{"decodeFlag", "-ft -c"}}),
        fault(E::ProfileArguments, {{"decryptionVendorArgs", QStringList{"-9", "99999"}}}),
        fault(E::ProfileArguments, {{"decryptionProfileRef", "-x"}}),
        fault(E::ExtraStructure, {{"decodeFlag", "-ft --bogus"}}),
        fault(E::ExtraStructure, {{"extraArgs", "-F x"}}),
        fault(E::ExtraStructure, {}, "-J --print-config -F"),
        fault(E::ExtraStructure, {{"groupCsvPath", "a\nb"}}),
        fault(E::ExtraStructure, {{"srcCsvPath", QStringLiteral("a") + QChar(u'\0')}}),
        fault(E::ExtraStructure, {}, "--profile night")};
    return kFaults;
}

StartCase
with_fault(StartCase first, const StartCase& second) {
    for (auto it = second.system.cbegin(); it != second.system.cend(); ++it) {
        const bool typed = it.key() == QLatin1String("extraArgs") || it.key() == QLatin1String("decodeFlag");
        const QString before = typed ? first.system.value(it.key()).toString() : QString();
        first.system.insert(it.key(), typed ? QVariant(joined_options(before, it->toString())) : *it);
    }
    const SessionArgPrefs& added = second.prefs;
    SessionArgPrefs& prefs = first.prefs;
    prefs.extraArgs = joined_options(prefs.extraArgs, added.extraArgs);
    prefs.appReceiver.kind += prefs.appReceiver.kind.isEmpty() ? added.appReceiver.kind : QString();
    prefs.appReceiver.damaged = prefs.appReceiver.damaged || added.appReceiver.damaged;
    prefs.recordCalls = prefs.recordCalls || added.recordCalls;
    prefs.recordingUnavailable = prefs.recordingUnavailable || added.recordingUnavailable;
    prefs.desktopWindow = prefs.desktopWindow || added.desktopWindow;
    prefs.iqCapturePath += added.iqCapturePath;
    prefs.hangtimeSec = qMin(prefs.hangtimeSec, added.hangtimeSec);
    first.error = second.error;
    return first;
}

namespace {

/* A start with every argument there is, so that the place of each is compared. */
StartCase
full_start(const QString& source) {
    StartCase full;
    full.system = sound_system(source);
    const QVariantMap more{
        {"rtlSerial", "1090"},
        {"gainDb", 0},
        {"bandwidthKhz", 24},
        {"biasTee", 1},
        {"ppm", " +5 "},
        {"hangtime", "2.25"},
        {"airspy", QVariantMap{{"serial", "0123456789abcdef"}, {"lna_agc", "Yes"}, {"gain_mode", "Manual"}}},
        {"chanCsvPath", "chan map.csv"},
        {"groupCsvPath", "-group.csv"},
        {"p25BandplanCsvPath", "plan.csv"},
        {"srcCsvPath", "names.csv"},
        {"keysHexCsvPath", "-hex.csv"},
        {"keysDecCsvPath", "dec.csv"},
        {"dmrTgKeyCsvPath", "talkgroups.csv"},
        {"dmrTgKeyClear", true},
        {"decryptionClearKeys", true},
        {"decryptionForce", 31},
        {"decryptionProtocol", "p25"},
        {"decryptionVendorArgs", QStringList{"-9", "5"}},
        {"decryptionProfileRef", "site_1"},
        {"encKeyType", "hex"},
        {"encKeyValue", "0x12 34-ab:cd ef"},
        {"encForceKey", 2},
        {"trunking", true},
        {"extraArgs", "-c 5"},
        {"radioSettings", QVariantMap{{"decodeFlag", "-ft"}, {"modulation", 1}, {"squelch", "auto+5"}}},
        {"dmrChanOverridesPath", "channels.csv"}};
    for (auto it = more.cbegin(); it != more.cend(); ++it) {
        full.system.insert(it.key(), *it);
    }
    full.prefs.extraArgs = QStringLiteral("--dmr-chan-overrides typed.csv");
    /* No two alike, and none the default, where a mistake would not be seen. */
    full.prefs.gainDb = 12;
    full.prefs.ppm = -7;
    full.prefs.bandwidthKhz = 16;
    full.prefs.hangtimeSec = 4.5;
    full.prefs.analogMaxGapMs = 750;
    full.prefs.analogPrerollMs = 300;
    full.prefs.autoPpm = true;
    full.prefs.relaxedCrc = true;
    full.prefs.recordCalls = true;
    full.prefs.recordUnknownOnly = true;
    full.prefs.recordingFolder = QStringLiteral("-calls");
    full.prefs.iqCapturePath = QStringLiteral("-capture");
    full.prefs.iqCaptureMaxMb = 100;
    return full;
}

} // namespace

namespace {

struct Starts {
    QList<StartCase> list;

    /* A sound start on @p source but for @p fields and the app's options. The app's settings are the caller's to add. */
    SessionArgPrefs&
    add(const QString& source, const QVariantMap& fields, const QString& appExtras = QString()) {
        StartCase start;
        start.system = sound_system(source);
        for (auto it = fields.cbegin(); it != fields.cend(); ++it) {
            start.system.insert(it.key(), *it);
        }
        start.prefs.extraArgs = appExtras;
        list << start;
        return list.last().prefs;
    }
};

void
add_sources(Starts& starts) {
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file"}) {
        for (const char* receiver : {"", "usb", "airspy", "rtltcp"}) {
            StartCase full = full_start(source);
            full.prefs.appReceiver.kind = receiver;
            full.prefs.appReceiver.rtlSerial = QStringLiteral("A1");
            full.prefs.appReceiver.host = QStringLiteral("192.0.2.2");
            full.prefs.appReceiver.airspy = {{"serial", ""}, {"bias_tee", "1"}, {"lna_gain", "007"}};
            starts.list << full;
            full.system = sound_system(source);
            starts.list << full;
            full.prefs.appReceiver.airspy = {{"serial", "0123456789ABCDEF"}, {"gain_mode", "Linearity"}};
            full.system.insert("biasTee", true);
            starts.list << full;
            full.prefs.appReceiver.airspy.clear();
            full.prefs.appReceiver.port = 70000;
            starts.list << full;
        }
        for (const char* option :
             {"-i b.wav", "-i", "-i \uFEFF", "--iq-replay a.iq", "-r a.mbe", "-fU", "-fT", "-fM"}) {
            const QString text = QString::fromUtf8(option);
            starts.add(source, {{"extraArgs", text}});
            starts.add(source, {{"decodeFlag", text}});
            starts.add(source, {}, text);
            /* The receiver's fields, the frequency and the mode are the decoder's to judge on a typed input. */
            starts.add(source, {{"extraArgs", text},
                                {"host", "a b"},
                                {"rtlSerial", "a:b"},
                                {"freqMhz", "10"},
                                {"port", 0},
                                {"filePath", ""},
                                {"airspy", QVariantMap{{"serial", "5"}}}});
            starts.add(source, {{"extraArgs", text}, {"freqMhz", "x"}, {"airspy", QVariantMap{{"sample_rate", "1"}}}});
        }
        for (const char* flag : {"-fT", "-fM"}) {
            for (const char* extras : {"", "-fs", "--am-bandwidth-hz 5000"}) {
                for (const int khz : {-1, 6, 36, 72}) {
                    starts.add(source, {{"extraArgs", extras}, {"decodeFlag", flag}, {"bandwidthKhz", khz}});
                }
                starts.add(source, {{"decodeFlag", flag}, {"radioSettings", QVariantMap{{"decodeFlag", flag}}}},
                           extras);
            }
        }
    }
}

void
add_inputs_that_are_files(Starts& starts) {
    for (const char* path :
         {"a.bin", "a.RAW", "b.sym", "a.bin.wav", "tcp.iq", "a.iq", "iqtcp", "ifaudio.wav", "-a.wav"}) {
        for (const char* flag : {"-ft", "-fT"}) {
            starts.add("file", {{"filePath", path}, {"decodeFlag", flag}});
            starts.add("file", {{"filePath", path}, {"decodeFlag", flag}}, "--iq-replay b.iq");
        }
    }
    for (const char* input :
         {"rtl:serial=a.iq", "RTL:0:155M:radio.iq", "^rtl:0:a.iq", "^RTL:0:a.iq", "pulse:a.iq", "tcp:a.iq", "udp:a.iq",
          "m17udp:a.iq", "soapy:a.iq", "Airspy:a.iq", "./ifaudio", "a.iq"}) {
        /* U+FEFF for the '^': read from UTF-8, a first one would be left out. */
        const QString option =
            QStringLiteral("-i ") + QString::fromLatin1(input).replace(QLatin1Char('^'), QChar(0xFEFF));
        starts.add("usb", {}, option);
        starts.add("usb", {{"extraArgs", option}});
        starts.add("usb", {{"extraArgs", option}}, "-i b.wav");
        starts.add("usb", {{"decodeFlag", option}}, "-i pulse");
        starts.add("usb", {{"appReceiver", true}, {"extraArgs", option}});
    }
}

void
add_settings(Starts& starts) {
    /* The decode flag of the confirmed settings is compared as the arguments carry both. */
    for (const char* flag : {"-ft", " -ft\u00A0", ""}) {
        for (const char* confirmed : {"-ft", "-ft ", "", " "}) {
            const QVariantMap radio{{"decodeFlag", QString::fromUtf8(confirmed)}};
            StartCase start;
            start.system = {{"sourceType", "usb"}, {"freqMhz", "155.5"}, {"radioSettings", radio}};
            starts.list << start;
            start.system.insert("radioSettings", QVariantHash{{"decodeFlag", QString::fromUtf8(confirmed)}});
            start.system.insert("decodeFlag", QString::fromUtf8(flag));
            starts.list << start;
        }
    }
    const QMap<QString, QString> keys{{"basic", " 5 "},         {"hex", "0x12-34:56 78 9a"},
                                      {"rc4", "0abc"},          {"scrambler", "32767"},
                                      {"m17Scrambler", "0a0b"}, {"m17Aes", "0123456789abcdef 0123456789ABCDEF"}};
    for (auto it = keys.cbegin(); it != keys.cend(); ++it) {
        starts.add("usb", {{"decodeFlag", "-fz"}, {"encKeyType", it.key()}, {"encKeyValue", *it}});
    }
    for (const bool hex : {false, true}) {
        starts.add("usb", {{"keyCsvPath", "-keys.csv"}, {"keyCsvHex", hex}});
    }
    starts.add("airspy", {{"airspy", QVariantMap{{"serial", ""}}}});
    starts.add("airspy", {{"name", ""}, {"freqMhz", "10"}});
    /* What becomes of the lone half depends on the capital before it. */
    const QString mode = QStringLiteral("M") + QChar(0xD800) + QStringLiteral("ANUAL");
    starts.add("usb", {}).appReceiver.kind = QStringLiteral("airspy");
    starts.list.last().prefs.appReceiver.airspy = {{"gain_mode", mode}};
    for (const char* text :
         {" ", "0", "-0", "0.05", "0.15", "0.25", "1.95", "29.95", "30", "3e1", "1e-400", "-1", "x", "nan"}) {
        starts.add("udp", {{"hangtime", text}});
    }
    for (const char* text : {"+5", "-5", "+-5", "++5", "+", "-", "5\n", "\u00A07 ", "007", "1 2", "99999999999"}) {
        starts.add("usb", {{"ppm", QString::fromUtf8(text)}});
        starts.add("udp", {{"ppm", QString::fromUtf8(text)}});
    }
    for (const QVariant& bias :
         {QVariant(true), QVariant(false), QVariant(-1), QVariant(0), QVariant(1), QVariant(2)}) {
        starts.add("usb", {{"biasTee", bias}}).biasTee = true;
        starts.add("rtltcp", {{"biasTee", bias}});
    }
    for (const QString& squelch : squelches()) {
        starts.add("udp", {}).squelchDefault = squelch;
    }
    for (const QString& extras : {QStringLiteral("-F"), QStringLiteral("--strict-crc"), QStringLiteral("-c -F"),
                                  QStringLiteral("\u00A0-F"), QString(QChar(0xD800)) + QStringLiteral(" -F")}) {
        starts.add("usb", {{"extraArgs", extras}}).relaxedCrc = true;
        starts.add("usb", {}, extras).relaxedCrc = true;
    }
    /* A recording folder without recording; what goes with the app's -P only. */
    starts.add("usb", {}).recordingFolder = QStringLiteral("/calls");
}

void
add_refused_arguments(Starts& starts) {
    /* A "--" that a profile gives ends the options: the channels file goes before it, and every place moves. */
    for (const QStringList& vendor :
         {QStringList{"--"}, QStringList{"-9", "--"}, QStringList{"--dmr-vertex-ks-csv", "--"}, QStringList{"", "-5"},
          QStringList{"--dmr-vertex-ks-csv", "--dmr-vertex-ks-csv", "-x"}, QStringList{"--dmr-vertex-ks-csv"},
          QStringList{"--dmr-vertex-ks-csv", ""}, QStringList{"-5", QStringLiteral("0A") + QChar(u'\0')}}) {
        for (const char* extras : {"", "x", "--bogus"}) {
            const QVariantMap fields{{"decryptionVendorArgs", vendor},
                                     {"decryptionProfileRef", "site_1"},
                                     {"dmrChanOverridesPath", "-c.csv"},
                                     {"extraArgs", extras}};
            starts.add("usb", fields);
            starts.add("usb", fields).checkStructure = false;
            starts.add("usb", fields).appReceiver.kind = QStringLiteral("airspy");
        }
    }
    /* The same without a reference, which would be refused first: a character that cannot be read in a second word. */
    const QString unreadable = QStringLiteral("-F --frame-log a") + QChar(u'\0');
    const QVariantMap ended{{"decryptionVendorArgs", QStringList{"--"}}, {"dmrChanOverridesPath", "c.csv"}};
    for (const char* field : {"decodeFlag", "extraArgs", ""}) {
        QVariantMap fields = ended;
        fields.insert(field, unreadable);
        starts.add("usb", fields, *field == '\0' ? unreadable : QString());
    }
    /* The channels file itself is the system's, though it stands where the profile's words began. */
    starts.add("usb", {{"decryptionVendorArgs", QStringList{"--"}},
                       {"dmrChanOverridesPath", QStringLiteral("c") + QChar(u'\0')}});
    /* It parts the profile's words, and those behind it are still the profile's. */
    starts.add("usb", {{"decryptionVendorArgs", QStringList{"-9", "5", "--", QStringLiteral("a") + QChar(u'\0')}},
                       {"dmrChanOverridesPath", "c.csv"}});
    /* An attached value belongs to its option, and one that is not is stepped over. */
    for (const char* option : {"--m17-aes-key=--", "--api-token=x", "--api-token", "--profile=", "--bogus=x"}) {
        starts
            .add("usb", {{"decryptionVendorArgs", QStringList{option, "--", "--"}}, {"dmrChanOverridesPath", "c.csv"}})
            .checkStructure = false;
    }
    /* Half of a surrogate pair does not hide an option from the search for the "--". */
    for (const char* option : {"--profile", "--bogus"}) {
        const QStringList vendor{QChar(0xD800) + QString(option), "--", "-" + QString(QChar(0xDC00)) + "-if-hz", "--"};
        starts.add("usb", {{"decryptionVendorArgs", vendor}, {"dmrChanOverridesPath", "c.csv"}}).checkStructure = false;
    }
    for (const char* field : {"keysHexCsvPath", "keysDecCsvPath", "dmrTgKeyCsvPath", "keyCsvPath"}) {
        starts.add("usb", {{field, "a\nb"}});
        starts.add("usb", {{field, QStringLiteral("a") + QChar(u'\0')}});
    }
    starts.add("usb", {{"decodeFlag", "-ft -- -F"}, {"dmrChanOverridesPath", "c.csv"}}).checkStructure = false;
    starts.add("usb", {{"decodeFlag", "-ft --frame-log -- -F"}, {"dmrChanOverridesPath", "c.csv"}});
    /* The sentences of the decoder that count an argument inside its field, or have nothing to say of it. */
    for (const char* options :
         {"-F -t nan", "-F -9 32768", "-F --calc-step 5", "-F --key-profile-ref=-x", "-F -r", "-F -r -",
          "-F --frontend=gui", "-F -o bogus", "-F --frame-log=x", "-F --config a.ini --profile b]",
          "-F --config a.ini --profile b --validate-config c.ini", "-F --profile b",
          "-F --profile b --validate-config d.ini", "-F --profile b --validate-config", "-H 12 34"}) {
        starts.add("usb", {{"extraArgs", options}});
        starts.add("usb", {{"decodeFlag", options}});
        starts.add("usb", {{"extraArgs", "-F"}}, options);
        /* A confirmed squelch or a stored path is no typed field. */
        starts.add("usb", {{"p25BandplanCsvPath", QString(3000, 'a')}}, options);
    }
    starts.add("usb", {{"extraArgs", QStringLiteral("-J a") + QChar(u'\0')}});
    starts.add("usb", {{"decryptionProfileRef", QStringLiteral("a") + QChar(u'\0')}});
}

void
add_typed_values(Starts& starts) {
    for (const QVariant& value : typed_values()) {
        for (const char* key :
             {"encForceKey", "encKeyValue", "decryptionForce", "decryptionVendorArgs", "biasTee", "gainDb",
              "bandwidthKhz", "decodeFlag", "extraArgs", "radioSettings", "airspy", "appReceiver", "sourceType"}) {
            starts.add("usb", {{key, value}});
        }
        starts.add("rtltcp", {{"port", value}});
        starts.add("udp", {{"port", value}});
        starts.add("file", {{"filePath", value}});
        for (const char* key : {"signalSearch", "searchRanges"}) {
            starts.add("airspy", {{"signalSearch", true}, {key, value}});
        }
    }
    /* Ranges an Airspy cannot tune are a search's alone. */
    const QVariantList below{QVariantMap{{"name", "Low"}, {"enabled", true}, {"startMHz", 10.0}, {"endMHz", 30.0}}};
    for (const bool search : {false, true}) {
        starts.add("airspy", {{"signalSearch", search}, {"searchRanges", below}});
    }
}

} // namespace

QList<StartCase>
special_starts() {
    Starts starts;
    add_sources(starts);
    add_inputs_that_are_files(starts);
    add_settings(starts);
    add_refused_arguments(starts);
    add_typed_values(starts);
    return starts.list;
}

StartCase
random_start() {
    static const QStringList kSources{"usb", "usb", "airspy", "rtltcp", "tcp", "udp", "file"};
    static const QStringList kOptions{"",
                                      "",
                                      "",
                                      "-F",
                                      "-c 5",
                                      "--strict-crc",
                                      "--squelch auto+5",
                                      "-fs",
                                      "-w a.wav",
                                      "-P",
                                      "-i b.wav",
                                      "--iq-replay c.iq",
                                      "--am-bandwidth-hz 5000",
                                      "--frame-log a.log"};
    static const QList<QVariantMap> kExtras{
        {{"trunking", true}, {"chanCsvPath", "a.csv"}},
        {{"groupCsvPath", "b c.csv"}, {"srcCsvPath", "-d.csv"}},
        {{"p25BandplanCsvPath", "e.csv"}, {"keyCsvPath", "k.csv"}, {"keyCsvHex", true}},
        {{"encKeyType", "basic"}, {"encKeyValue", " 5 "}, {"encForceKey", 1}},
        {{"encKeyType", "hex"}, {"encKeyValue", "0x1234567890"}},
        {{"decryptionProtocol", "mixed"}, {"keysHexCsvPath", "h.csv"}, {"decryptionForce", 0}},
        {{"decryptionVendorArgs", QStringList{"-9", "7"}}, {"dmrTgKeyClear", true}},
        {{"dmrChanOverridesPath", "t.csv"}, {"hangtime", "3.35"}},
        {{"gainDb", 12}, {"ppm", "-3"}, {"biasTee", 1}, {"rtlSerial", "A1B2"}},
        {{"radioSettings", QVariantMap{{"squelch", "-60"}, {"modulation", 2}}}},
        {{"bandwidthKhz", 24}, {"airspy", QVariantMap{{"lna_gain", "5"}}}}};
    static const QList<double> kSeconds{0.0, 2.0, 2.05, 7.25, 30.0};
    static const QStringList kReceivers{"", "", "", "usb", "airspy", "rtltcp"};
    StartCase start;
    start.system = sound_system(one_of(kSources));
    for (unsigned left = draw(4); left > 0; --left) {
        const QVariantMap extra = one_of(kExtras);
        for (auto it = extra.cbegin(); it != extra.cend(); ++it) {
            start.system.insert(it.key(), *it);
        }
    }
    start.system.insert("extraArgs", one_of(kOptions));
    if (draw(4) == 0) {
        start.system.insert("decodeFlag", one_of(flags()));
    }
    SessionArgPrefs& prefs = start.prefs;
    prefs.extraArgs = one_of(kOptions);
    prefs.appReceiver.kind = one_of(kReceivers);
    prefs.appReceiver.host = QStringLiteral("192.0.2.3");
    prefs.hangtimeSec = one_of(kSeconds);
    prefs.biasTee = draw(2) == 0;
    prefs.skipEncrypted = draw(2) == 0;
    prefs.persistTgLockouts = draw(2) == 0;
    prefs.autoPpm = draw(2) == 0;
    prefs.relaxedCrc = draw(2) == 0;
    prefs.recordCalls = draw(3) == 0;
    prefs.recordUnknownOnly = draw(2) == 0;
    prefs.desktopWindow = draw(2) == 0;
    prefs.recordingFolder = draw(2) == 0 ? QString() : QStringLiteral("/calls");
    prefs.ppm = static_cast<int>(draw(9)) - 4;
    /* One to three things wrong, in two cases of three. */
    for (unsigned left = draw(3) == 0 ? 0 : 1 + draw(3); left > 0; --left) {
        const unsigned sort = draw(4);
        if (sort == 0) {
            start = with_fault(start, one_of(faulty_starts()));
        } else if (sort == 1) {
            const QString field = draw(2) == 0 ? "extraArgs" : "decodeFlag";
            start.system.insert(field, random_options());
        } else {
            const QString key = one_of(start.system.keys());
            start.system.insert(key, field_value({start.system.value(key).toString()}));
        }
    }
    if (draw(2) == 0) {
        const QByteArray stored = QJsonDocument(QJsonObject::fromVariantMap(start.system)).toJson();
        start.system = QJsonDocument::fromJson(stored).object().toVariantMap();
    }
    return start;
}

/* ---- Scans ---- */

QVariantMap
sound_list(const QString& source) {
    QVariantMap list{{"sourceType", source}};
    if (source == QLatin1String("rtltcp") || source == QLatin1String("tcp") || source == QLatin1String("udp")) {
        list.insert("host", " 192.0.2.1 ");
        list.insert("port", 1234);
    }
    return list;
}

QVariantMap
changed(QVariantMap list, const QVariantMap& changes) {
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        list.insert(it.key(), *it);
    }
    return list;
}

namespace {

ScanCase
scan_fault(MessageId refusal, const QVariantMap& fields, const QString& appExtras = QString()) {
    ScanCase out;
    out.start.system = fields;
    out.start.prefs.extraArgs = appExtras;
    out.refusal = refusal;
    return out;
}

/* The same, but for something that is not the list's. */
template <typename Change>
ScanCase
scan_fault(MessageId refusal, const QVariantMap& fields, const QString& appExtras, Change change) {
    ScanCase out = scan_fault(refusal, fields, appExtras);
    change(out);
    return out;
}

void
use_receiver_in_scan(ScanCase& scan) {
    use_receiver(scan.start.prefs);
}

QStringList
list_paths(int count) {
    QStringList paths;
    for (int i = 1; i <= count; ++i) {
        paths << QStringLiteral("/lists/%1.csv").arg(i);
    }
    return paths;
}

} // namespace

const QList<ScanCase>&
faulty_scans() {
    using M = MessageId;
    static const QList<ScanCase> kFaults{
        scan_fault(M::ReceiverDamaged, {}, {}, [](ScanCase& scan) { scan.start.prefs.appReceiver.damaged = true; }),
        scan_fault(M::ReceiverOptionAppExtras, {}, "-r a", use_receiver_in_scan),
        scan_fault(M::ReceiverArgsAppExtras, {}, "x", use_receiver_in_scan),
        /* Not trimmed, as a saved system's are. */
        scan_fault(M::ReceiverArgsAppExtras, {}, QStringLiteral("-F \u00A0"), use_receiver_in_scan),
        scan_fault(M::UnsafeOption, {}, "-T"), scan_fault(M::UnsafeOption, {}, "--show-keys"),
        scan_fault(M::ExtraIncomplete, {}, "-c"), scan_fault(M::ExtraIncomplete, {}, "--"),
        scan_fault(M::IqCaptureOption, {}, "--iq-capture=a"), scan_fault(M::CallRecordingOption, {}, "-7 a"),
        scan_fault(M::CallRecordingStaticWav, {}, "-w a.wav",
                   [](ScanCase& scan) { scan.start.prefs.recordCalls = true; }),
        scan_fault(M::CallRecordingNoStorage, {}, "-P",
                   [](ScanCase& scan) { scan.start.prefs.recordingUnavailable = true; }),
        scan_fault(M::WindowOption, {}, "-N", [](ScanCase& scan) { scan.start.prefs.desktopWindow = true; }),
        scan_fault(M::ScanListCount, {}, {}, [](ScanCase& scan) { scan.paths.clear(); }),
        scan_fault(M::ScanListCount, {}, {}, [](ScanCase& scan) { scan.paths = list_paths(9); }),
        scan_fault(M::ScanEndpoint, {{"sourceType", "rtltcp"}, {"host", "a b"}, {"port", 1}}),
        scan_fault(M::ScanEndpoint, {{"sourceType", "rtltcp"}, {"host", "a"}, {"port", "65536"}}),
        scan_fault(M::ScanTuner, {{"gainDb", 50}}), scan_fault(M::ScanTuner, {{"bandwidthKhz", "-2"}}),
        scan_fault(M::ScanTuner, {{"biasTee", 2}}),
        scan_fault(M::ScanTetraRate, {{"bandwidthKhz", 48}}, {}, [](ScanCase& scan) { scan.tetra = true; }),
        scan_fault(M::IqCaptureRequest, {}, {},
                   [](ScanCase& scan) { scan.start.prefs.iqCapturePath = QStringLiteral("a.iq"); }),
        scan_fault(M::Source, {{"sourceType", "soapy"}}),
        scan_fault(M::AirspySerial, {{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", 5}}}}),
        scan_fault(M::AirspySettings, {{"sourceType", "airspy"}, {"airspy", QVariantMap{{"sample_rate", "10000001"}}}}),
        /* No text to the scan's own check, which leaves it to the start's. */
        scan_fault(M::Endpoint, {{"sourceType", QByteArray("rtltcp")}, {"host", "a b"}}),
        scan_fault(M::Endpoint, {{"sourceType", "tcp"}, {"host", "a"}, {"port", 0}}),
        scan_fault(M::Endpoint, {{"sourceType", "udp"}, {"port", true}}),
        scan_fault(M::RtlSerial, {{"rtlSerial", "a:b"}}),
        scan_fault(M::Frequency, {}, {}, [](ScanCase& scan) { scan.first_freq = QStringLiteral("155.5M"); }),
        /* A list's file is not passed on. */
        scan_fault(M::RecordingMissing, {{"sourceType", "file"}, {"filePath", "a.wav"}}),
        scan_fault(M::AirspyFrequency, {{"sourceType", "airspy"}}, {},
                   [](ScanCase& scan) { scan.first_freq = QStringLiteral("10"); }),
        scan_fault(M::Ppm, {{"ppm", "1.5"}}),
        scan_fault(M::Hangtime, {}, {}, [](ScanCase& scan) { scan.start.prefs.hangtimeSec = -1.0; }),
        scan_fault(M::AppExtrasRefused, {}, "--bogus"), scan_fault(M::AppExtrasRefused, {}, "-F x"),
        scan_fault(M::AppExtrasRefused, {}, "--profile night"),
        scan_fault(M::SettingsRefused, {{"groupCsvPath", "a\nb"}}),
        scan_fault(M::SettingsRefused, {}, {}, [](ScanCase& scan) { scan.paths = QStringList{QString()}; }),
        scan_fault(M::SettingsRefused, {{"srcCsvPath", QStringLiteral("a") + QChar(u'\0')}})};
    return kFaults;
}

ScanCase
with_fault(ScanCase first, const ScanCase& second) {
    static const ScanCase kSound;
    first.start = with_fault(first.start, second.start);
    first.first_freq = second.first_freq != kSound.first_freq ? second.first_freq : first.first_freq;
    first.paths = second.paths != kSound.paths ? second.paths : first.paths;
    first.tetra = first.tetra || second.tetra;
    first.refusal = second.refusal;
    return first;
}

namespace {

struct Scans {
    QList<ScanCase> list;

    /* A sound scan on @p source but for @p fields and the app's options. The rest is the caller's to change. */
    ScanCase&
    add(const QString& source, const QVariantMap& fields, const QString& appExtras = QString()) {
        ScanCase scan;
        scan.start.system = changed(sound_list(source), fields);
        scan.start.prefs.extraArgs = appExtras;
        list << scan;
        return list.last();
    }
};

/* A scan with every argument there is, so that the place of each is compared. */
ScanCase
full_scan(const QString& source) {
    ScanCase full;
    /* The app's settings of a whole start; the options are a scan's. */
    full.start.prefs = full_start(source).prefs;
    full.start.prefs.extraArgs = QStringLiteral("--frame-log a.log");
    full.start.system =
        changed(sound_list(source),
                {{"rtlSerial", "1090"},
                 {"gainDb", 0},
                 {"bandwidthKhz", 24},
                 {"biasTee", 1},
                 {"ppm", " +5 "},
                 {"airspy", QVariantMap{{"serial", "0123456789abcdef"}, {"lna_agc", "Yes"}, {"gain_mode", "Manual"}}},
                 {"groupCsvPath", "-group.csv"},
                 {"srcCsvPath", "names of all.csv"},
                 {"defaultDwellMs", "+2500"},
                 {"defaultHoldMs", 900.0},
                 {"voiceOnly", true},
                 {"skipSilent", true},
                 /* A saved system's: a scan reads none of them. */
                 {"decodeFlag", "-fM --bogus"},
                 {"extraArgs", "-r x"},
                 {"hangtime", "99"},
                 {"freqMhz", "x"},
                 {"chanCsvPath", "c.csv"},
                 {"encKeyType", "basic"},
                 {"trunking", true}});
    full.paths = QStringList{"-b.csv", "/lists/a b.csv", "/lists/c.csv"};
    return full;
}

void
add_scan_sources(Scans& scans) {
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file"}) {
        for (const char* receiver : {"", "usb", "airspy", "rtltcp"}) {
            for (const bool tetra : {false, true}) {
                ScanCase scan = full_scan(source);
                scan.tetra = tetra;
                scan.start.prefs.appReceiver.kind = receiver;
                scan.start.prefs.appReceiver.rtlSerial = QStringLiteral("A1");
                scan.start.prefs.appReceiver.host = QStringLiteral("192.0.2.2");
                scan.start.prefs.appReceiver.airspy = {{"serial", ""}, {"bias_tee", "1"}, {"lna_gain", "007"}};
                scans.list << scan;
                /* An RTL-SDR takes 65 for 48 and an Airspy for 72, so what counts is the receiver that opens. */
                for (const QVariant& khz :
                     {QVariant(), QVariant(-1), QVariant(0), QVariant("x"), QVariant(65), QVariant(72)}) {
                    scan.start.system.insert("bandwidthKhz", khz);
                    scans.list << scan;
                }
                scan.start.system = sound_list(source);
                scans.list << scan;
                scan.start.prefs.appReceiver.port = 70000;
                scan.start.prefs.appReceiver.airspy = {{"sample_rate", "1"}};
                scans.list << scan;
            }
        }
        scans.add(source, {{"appReceiver", true}, {"biasTee", 5}}, "-i a.wav");
        /* One that is on its receiver already keeps it, whatever the app's is by now, and its bias tee is looked at. */
        for (const char* receiver : {"", "usb", "airspy", "rtltcp"}) {
            for (const QVariant& bias : {QVariant(1), QVariant(5)}) {
                for (const char* extras : {"-F", "-r a"}) {
                    for (const bool damaged : {false, true}) {
                        SessionArgPrefs& prefs =
                            scans.add(source, {{"appReceiver", true}, {"rtlSerial", "B2"}, {"biasTee", bias}}, extras)
                                .start.prefs;
                        prefs.appReceiver.kind = receiver;
                        prefs.appReceiver.host = QStringLiteral("192.0.2.2");
                        prefs.appReceiver.damaged = damaged;
                    }
                }
            }
        }
        /* The receiver brings a bias tee of its own, so what the list holds there is not looked at. */
        for (const QVariant& bias : {QVariant(5), QVariant("x"), QVariant(true)}) {
            use_receiver_in_scan(scans.add(source, {{"biasTee", bias}}));
        }
    }
}

void
add_scan_options(Scans& scans) {
    const QString mark(QChar(0xFEFF));
    const QString half(QChar(0xD800));
    QStringList extras{"-F",
                       "--strict-crc",
                       "-c -F",
                       "-F -c 5",
                       "--squelch-analog-default auto+5",
                       "--scan-skip-silent-ms 500",
                       "--scan-skip-silent-ms=500",
                       "--trunk-scan-dwell-ms 700",
                       "-F --profile night",
                       "-F -t nan",
                       "-F -9 32768",
                       "-J --print-config -F",
                       "-F --frontend=gui",
                       "-F -o bogus",
                       "-fU",
                       "-f U",
                       "-r a",
                       "--config",
                       "--config a.ini --profile b",
                       "--airspy-serial 5",
                       "\u00A0",
                       "\u00A0-F",
                       "-F\u00A0",
                       "\u3000 -F"};
    extras << mark << mark + QStringLiteral("-F") << QStringLiteral("-c ") + mark << half
           << half + QStringLiteral(" -F") << QStringLiteral("-c ") + half + QStringLiteral(" -T")
           << QStringLiteral("-J a") + QChar(u'\0') << QStringLiteral("-F\t\n-J  a ");
    for (const QString& text : extras) {
        scans.add("usb", {}, text).start.prefs.relaxedCrc = true;
        use_receiver_in_scan(scans.add("airspy", {}, text));
        /* Not checked, then with a stored path that the decoder refuses for its length. */
        scans.add("usb", {}, text).start.prefs.checkStructure = false;
        scans.add("usb", {{"groupCsvPath", QString(3000, 'a')}}, text);
    }
    for (const bool on : {false, true}) {
        SessionArgPrefs& prefs = scans.add("usb", {{"voiceOnly", on}, {"skipSilent", !on}}).start.prefs;
        prefs.skipEncrypted = on;
        prefs.autoPpm = !on;
        prefs.persistTgLockouts = on;
        prefs.biasTee = on;
        prefs.recordingFolder = QStringLiteral("/calls");
    }
}

void
add_scan_targets(Scans& scans) {
    const QString half(QChar(0xD800));
    /* What becomes of the lone half depends on the capital before it. */
    SessionArgPrefs& prefs = scans.add("usb", {}).start.prefs;
    prefs.appReceiver.kind = QStringLiteral("airspy");
    prefs.appReceiver.airspy = {{"gain_mode", QStringLiteral("M") + QChar(0xD801) + QStringLiteral("ANUAL")}};
    for (const QStringList& paths :
         {QStringList{"--trunk-scan"}, QStringList{"--trunk-scan", "--trunk-scan"}, QStringList{" "},
          QStringList{"/a.csv", ""}, QStringList{"/a.csv", QStringLiteral("b") + QChar(u'\0')},
          QStringList{QChar(0xFEFF) + QStringLiteral("a.csv")}, QStringList{half}, list_paths(8), list_paths(9)}) {
        scans.add("usb", {}).paths = paths;
        scans.add("usb", {}, "-F x").paths = paths;
    }
    for (const char* mhz : {"", " 155.5 ", "+155.5", "0", "10", "23.999999", "24", "1700", "1700.000001"}) {
        for (const char* source : {"usb", "airspy", "rtltcp", "udp"}) {
            scans.add(source, {}).first_freq = QString::fromUtf8(mhz);
        }
    }
}

void
add_scan_values(Scans& scans) {
    for (const QVariant& value : typed_values()) {
        for (const char* key :
             {"gainDb", "bandwidthKhz", "biasTee", "defaultDwellMs", "defaultHoldMs", "voiceOnly", "skipSilent",
              "groupCsvPath", "srcCsvPath", "sourceType", "ppm", "rtlSerial", "airspy", "appReceiver"}) {
            scans.add("usb", {{key, value}});
        }
        for (const char* key : {"host", "port", "sourceType"}) {
            scans.add("rtltcp", {{key, value}});
        }
        scans.add("airspy", {{"airspy", QVariantMap{{"serial", value}}}});
        scans.add("airspy", {{"airspy", QVariantMap{{"gain_mode", value}}}});
    }
    for (const char* text : {"-1", "-2", "0", "49", "50", "1", "2", " 5 ", "5.0", "2147483647", "2147483648"}) {
        for (const char* key : {"gainDb", "bandwidthKhz", "biasTee", "defaultDwellMs", "defaultHoldMs"}) {
            scans.add("usb", {{key, text}});
        }
    }
}

} // namespace

QList<ScanCase>
special_scans() {
    Scans scans;
    add_scan_sources(scans);
    add_scan_options(scans);
    add_scan_targets(scans);
    add_scan_values(scans);
    return scans.list;
}

ScanCase
random_scan() {
    static const QStringList kSources{"usb", "usb", "airspy", "rtltcp", "tcp", "udp", "file"};
    static const QList<QVariantMap> kExtras{{{"groupCsvPath", "b c.csv"}, {"srcCsvPath", "-d.csv"}},
                                            {{"gainDb", 12}, {"ppm", "-3"}, {"biasTee", 1}, {"rtlSerial", "A1B2"}},
                                            {{"bandwidthKhz", 24}, {"airspy", QVariantMap{{"lna_gain", "5"}}}},
                                            {{"defaultDwellMs", 2000}, {"voiceOnly", true}},
                                            {{"defaultHoldMs", 700}, {"skipSilent", true}}};
    static const QStringList kFrequencies{"155.5", "155.5", "851.0125", "1800", "x"};
    static const QStringList kOptions{
        "", "", "-F", "-c 5", "--strict-crc", "--squelch auto+5", "-w a.wav", "-P", "--frame-log a.log"};
    ScanCase scan;
    /* The app's settings, and some of what can be wrong with them. */
    scan.start.prefs = random_start().prefs;
    scan.start.prefs.extraArgs = one_of(kOptions);
    scan.start.system = sound_list(one_of(kSources));
    for (unsigned left = draw(4); left > 0; --left) {
        scan.start.system = changed(scan.start.system, one_of(kExtras));
    }
    scan.paths = list_paths(static_cast<int>(1 + draw(8)));
    scan.tetra = draw(4) == 0;
    /* One or two things wrong, in two cases of three. */
    for (unsigned left = draw(3); left > 0; --left) {
        const unsigned sort = draw(4);
        if (sort == 0) {
            scan = with_fault(scan, one_of(faulty_scans()));
        } else if (sort == 1) {
            scan.start.prefs.extraArgs = random_options();
        } else if (sort == 2) {
            scan.first_freq = one_of(kFrequencies);
        } else {
            const QString key = one_of(scan.start.system.keys());
            scan.start.system.insert(key, field_value({scan.start.system.value(key).toString()}));
        }
    }
    return scan;
}

/* ---- Lists that one session scans ---- */

const QList<QVariantMap>&
list_changes() {
    static const QList<QVariantMap> kChanges{{{"rtlSerial", "A1"}},
                                             {{"gainDb", 31}},
                                             {{"ppm", "3"}},
                                             {{"bandwidthKhz", 24}},
                                             {{"biasTee", 1}},
                                             {{"voiceOnly", true}},
                                             {{"skipSilent", true}},
                                             {{"defaultDwellMs", 2000}},
                                             {{"defaultHoldMs", 900}},
                                             {{"groupCsvPath", "/lists/groups.csv"}},
                                             {{"srcCsvPath", "/lists/names.csv"}}};
    return kChanges;
}

QPair<QVariantMap, QVariantMap>
random_lists() {
    static const QStringList kSources{"usb", "usb", "airspy", "airspy", "rtltcp", "tcp", "udp", "file"};
    static const QList<QVariantMap> kSame{
        {{"gainDb", 30}},           {{"gainDb", "-1"}},          {{"ppm", "+0"}},          {{"ppm", " "}},
        {{"bandwidthKhz", 48}},     {{"bandwidthKhz", 47}},      {{"biasTee", false}},     {{"biasTee", 0}},
        {{"defaultDwellMs", 3000}}, {{"defaultHoldMs", "1200"}}, {{"defaultDwellMs", -5}}, {{"voiceOnly", 0}}};
    const QVariantMap list = sound_list(one_of(kSources));
    QPair<QVariantMap, QVariantMap> lists{list, list};
    const QVariantMap airspy = random_airspy();
    lists.first.insert("airspy", airspy);
    lists.second.insert("airspy", draw(3) == 0 ? random_airspy() : airspy);
    for (unsigned left = draw(3); left > 0; --left) {
        QVariantMap& other = draw(2) == 0 ? lists.first : lists.second;
        other = changed(other, draw(3) == 0 ? one_of(list_changes()) : one_of(kSame));
    }
    if (draw(3) == 0) {
        const QString key = one_of(lists.second.keys());
        lists.second.insert(key, field_value({lists.second.value(key).toString()}));
    }
    return lists;
}
