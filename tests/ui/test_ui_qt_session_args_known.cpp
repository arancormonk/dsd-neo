// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What known starts and scans give: every argument in its place, or the sentence of the refusal and who mends it.
 *
 * Each table row is one start: what it sets beside a sound one, and the whole answer as one line of text. The tables of
 * refusals are in the order a start asks for them, so that of two faults the earlier row is the one that is told.
 */

#include <QByteArray>
#include <QChar>
#include <QCryptographicHash>
#include <QDir>
#include <QHash>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantHash>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>
#include <cstddef>
#include <cstdio>
#include <qtenvironmentvariables.h>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/analog_channel.h>

#include "app_prefs.h"
#include "app_receiver.h"
#include "app_squelch_default.h"
#include "decode_mode_flag.h"
#include "decryption_profile_provider.h"
#include "iq_capture_name.h"
#include "radio_settings.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "site_groups.h"
#include "test_ui_qt_session_args_known.h"
#include "ui_words.h"

namespace {

using dsd_qt::SessionArgPrefs;
using dsd_qt::SessionArgsError;
using dsd_qt::SessionArgsFault;
using dsd_qt::SessionArgsField;

int g_failures = 0;

void
expect_text(const char* table, std::size_t row, const QString& actual, const QString& expected) {
    if (actual != expected) {
        DSD_FPRINTF(stderr, "FAIL: %s, row %zu gives\n  %s\nnot\n  %s\n", table, row, actual.toUtf8().constData(),
                    expected.toUtf8().constData());
        ++g_failures;
    }
}

QString
nul(void) {
    return QString(QChar(u'\0'));
}

/* ---- What a row sets ---- */

QVariantMap
changed(QVariantMap map, const QVariantMap& changes) {
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        map.insert(it.key(), *it);
    }
    return map;
}

QVariantMap
with_endpoint(const QString& source) {
    QVariantMap map{{"sourceType", source}};
    if (source == QLatin1String("rtltcp") || source == QLatin1String("tcp") || source == QLatin1String("udp")) {
        map.insert("host", " 192.0.2.1 ");
        map.insert("port", 1234);
    }
    return map;
}

/* A saved system that starts. */
QVariantMap
sound_system(const QString& source) {
    QVariantMap system =
        changed(with_endpoint(source), {{"name", "Site %1"}, {"freqMhz", "155.5"}, {"decodeFlag", "-ft"}});
    if (source == QLatin1String("file")) {
        system.insert("filePath", "calls/a.wav");
    }
    return system;
}

/* The app's settings: its extra options, and each word of @p words away from the default. */
SessionArgPrefs
settings(const QString& extras, const char* words) {
    SessionArgPrefs prefs;
    prefs.extraArgs = extras;
    const QStringList given = QString::fromLatin1(words).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const QString& word : given) {
        const QString value = word.section(QLatin1Char('='), 1);
        if (word.startsWith(QLatin1String("receiver="))) {
            prefs.appReceiver.kind = value;
            prefs.appReceiver.rtlSerial = QStringLiteral("A1");
            prefs.appReceiver.host = QStringLiteral("192.0.2.2");
            prefs.appReceiver.airspy = {{"serial", ""}, {"bias_tee", "on"}, {"lna_gain", "007"}};
        } else if (word.startsWith(QLatin1String("hangtime="))) {
            prefs.hangtimeSec = value.toDouble();
        } else if (word.startsWith(QLatin1String("squelch="))) {
            prefs.squelchDefault = value;
        } else if (word.startsWith(QLatin1String("khz="))) {
            prefs.bandwidthKhz = value.toInt();
        } else if (word.startsWith(QLatin1String("gain="))) {
            prefs.gainDb = value.toInt();
        } else if (word.startsWith(QLatin1String("ppm="))) {
            prefs.ppm = value.toInt();
        } else if (word.startsWith(QLatin1String("gap="))) {
            prefs.analogMaxGapMs = value.toInt();
        } else if (word.startsWith(QLatin1String("preroll="))) {
            prefs.analogPrerollMs = value.toInt();
        } else if (word.startsWith(QLatin1String("folder="))) {
            prefs.recordingFolder = value;
        } else if (word.startsWith(QLatin1String("capture="))) {
            prefs.iqCapturePath = value;
        }
    }
    if (given.contains(QLatin1String("port=0")) || given.contains(QLatin1String("port=70000"))) {
        prefs.appReceiver.port = given.contains(QLatin1String("port=0")) ? 0 : 70000;
    }
    prefs.appReceiver.damaged = given.contains(QLatin1String("damaged"));
    prefs.recordCalls = given.contains(QLatin1String("record"));
    prefs.recordUnknownOnly = given.contains(QLatin1String("unknown"));
    prefs.recordingUnavailable = given.contains(QLatin1String("no-storage"));
    prefs.iqCaptureMaxMb = given.contains(QLatin1String("limit")) ? 100 : 0;
    prefs.desktopWindow = given.contains(QLatin1String("desktop"));
    prefs.autoPpm = given.contains(QLatin1String("auto-ppm"));
    prefs.relaxedCrc = given.contains(QLatin1String("relaxed-crc"));
    prefs.biasTee = given.contains(QLatin1String("bias-tee"));
    prefs.skipEncrypted = !given.contains(QLatin1String("encrypted"));
    prefs.persistTgLockouts = !given.contains(QLatin1String("lockouts-end"));
    prefs.checkStructure = !given.contains(QLatin1String("unchecked"));
    return prefs;
}

/* ---- What it gives ---- */

/* The arguments on one line. What every start begins with is left out, and what every start has stands as [sound] and
   [policy], unless a setting changes it. */
QString
line_of(const QStringList& args) {
    QStringList words;
    for (const QString& arg : args) {
        words << (arg.isEmpty() || arg.contains(QLatin1Char(' ')) ? QLatin1Char('\'') + arg + QLatin1Char('\'') : arg);
    }
    const QString front = QStringLiteral("--frontend none ");
    QString line = words.join(QLatin1Char(' '));
    line = line.startsWith(front) ? line.mid(front.size()) : QStringLiteral("[another front end] ") + line;
    line.replace(QChar(0xD800), QLatin1String("<d800>"));
    line.replace(QLatin1String("--squelch-analog-default noise+10 -o pulse"), QLatin1String("[sound]"));
    line.replace(QLatin1String("--tg-lockout-persist --enc-lockout -t 2.0"), QLatin1String("[policy]"));
    return line;
}

struct Answer {
    SessionArgsError error = SessionArgsError::None;
    QString text;
    /* What was given beside the error: 'm' for a closer sentence, 'f' for a fault, 'n' for an empty one. The rest was
       left alone. */
    QString given;
};

/* What a caller had before, to see what is left alone. */
const char k_before[] = "before";

/* "owner: sentence", or the sentence alone. */
QString
told(const QString& owner, const QString& sentence) {
    return owner.isEmpty() ? sentence : owner + QStringLiteral(": ") + sentence;
}

/* Whether @p fault is still the one that was there before. */
bool
untouched(const SessionArgsFault& fault) {
    return fault.field == SessionArgsField::AppExtras && fault.detail == QLatin1String(k_before);
}

QString
given_fault(const SessionArgsFault& fault) {
    if (untouched(fault)) {
        return {};
    }
    const bool empty = fault.field == SessionArgsField::None && fault.detail.isNull();
    return empty ? QStringLiteral("n") : QStringLiteral("f");
}

/* The arguments of a start of @p system, or who mends its refusal and the sentence shown. */
Answer
start_answer(const QVariantMap& system, const SessionArgPrefs& prefs) {
    Answer answer;
    answer.error = SessionArgsError::Ppm;
    QString message = QString::fromLatin1(k_before);
    SessionArgsFault fault{SessionArgsField::AppExtras, QString::fromLatin1(k_before)};
    const QStringList args = dsd_qt::session_args_build(system, prefs, &answer.error, &message, &fault);
    answer.given = QString::fromLatin1(message == QLatin1String(k_before) ? "" : "m") + given_fault(fault);
    if (answer.error == SessionArgsError::None) {
        answer.text = line_of(args);
        return answer;
    }
    if (answer.error == SessionArgsError::ExtraStructure) {
        message = dsd_qt::session_args_structure_text(fault, system.value("name").toString(), true);
    } else if (message == QLatin1String(k_before)) {
        message = dsd_qt::session_args_error_text(answer.error);
    }
    /* Asked of the system the start ran on. */
    const QVariantMap started = dsd_qt::session_args_apply_app_receiver(system, prefs.appReceiver);
    answer.text = told(dsd_qt::session_args_error_owner(answer.error, started, prefs), message);
    if (!args.isEmpty()) {
        answer.text += QStringLiteral(" (and arguments)");
    }
    return answer;
}

/* What the check before a receiver is touched says of the start: "" for nothing, "=" for what the start says too. */
QString
preflight_answer(const QVariantMap& system, const SessionArgPrefs& prefs, const Answer& start) {
    QString message = QString::fromLatin1(k_before);
    const SessionArgsError error = dsd_qt::session_args_preflight_error(system, prefs, &message);
    const bool closer = message != QLatin1String(k_before);
    if (error == SessionArgsError::None) {
        return QLatin1String(closer ? "a sentence for no refusal" : "");
    }
    const QString text = closer ? message : dsd_qt::session_args_error_text(error);
    const bool same = error == start.error && start.text.endsWith(QStringLiteral(": ") + text)
                      && closer == start.given.contains(QLatin1Char('m'));
    return same ? QStringLiteral("=") : text;
}

/* ---- Refused starts ---- */

/* The sentences that a refusal has whatever it is about. */
constexpr char kReceiverDamaged[] =
    "The receiver chosen in Settings can't be read. Choose it again in Settings, or set Receiver to As saved.";
constexpr char kReceiverOptionDecode[] =
    "This system's decode mode chooses another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on the app "
    "receiver. Choose another decode mode, or set Receiver to As saved in Settings.";
constexpr char kReceiverArgsDecode[] =
    "This system's decode mode contains \"--\", a word that is no option, or an option without its value, so the app "
    "receiver can't apply. Choose another decode mode, or set Receiver to As saved in Settings.";
constexpr char kReceiverOptionExtras[] =
    "This system's Advanced arguments choose another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on the "
    "app receiver. Remove it, or set Receiver to As saved in Settings.";
constexpr char kReceiverArgsExtras[] =
    "This system's Advanced arguments contain \"--\", a word that is no option, or an option without its value, so the "
    "app receiver can't apply. Fix them, or set Receiver to As saved in Settings.";
constexpr char kReceiverOptionAppExtras[] =
    "The app's Extra decoder arguments choose another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on the "
    "app receiver. Remove it in Settings, or set Receiver to As saved.";
constexpr char kReceiverArgsAppExtras[] =
    "The app's Extra decoder arguments contain \"--\", a word that is no option, or an option without its value, so "
    "the app receiver can't apply. Fix them in Settings, or set Receiver to As saved.";
constexpr char kUnsafeOption[] = "Extra options contain a prohibited option or grouped short options. Remove "
                                 "prohibited options and write each short option separately.";
constexpr char kExtraIncomplete[] = "The extra decoder arguments contain \"--\" or end with an option that needs a "
                                    "value. Remove the \"--\", or give the option its value.";
constexpr char kIqStreamOption[] = "An I/Q stream input is not available from saved systems yet. Run dsd-neo from the "
                                   "command line, or remove the -i option from the extra decoder arguments.";
constexpr char kIfAudioOption[] = "An IF audio input is not available from saved systems. Run dsd-neo from the command "
                                  "line, or remove the -i option from the extra decoder arguments.";
constexpr char kIqCaptureOption[] =
    "The app decides where I/Q captures are saved and how large they get. Remove --iq-capture, --iq-capture-format and "
    "--iq-capture-max-mb from the extra decoder arguments, and use Start and record I/Q in the system's More menu on "
    "Listen instead.";
constexpr char kCallRecordingOption[] =
    "The app decides where call recordings are saved and when they are deleted. Remove -7, --wav-journal and "
    "--rdio-api-delete-after-upload from the extra decoder arguments.";
constexpr char kCallRecordingStaticWav[] =
    "The -w option records to one file and can't run while Record calls is on. Remove it from the extra decoder "
    "arguments, or turn off Record calls in Settings.";
constexpr char kCallRecordingNoStorage[] = "There's no storage for call recordings right now, so -P can't record. "
                                           "Remove it from the extra decoder arguments to listen without recording.";
constexpr char kWindowOption[] =
    "On a desktop the app sets the display (-N, --frontend), the sound output (-o) and the settings file (--config, "
    "--profile) itself, serves no control API (--api), and can't run options that only print or ask something (such as "
    "-h, -O, --rtl-list or --interactive-setup). Remove them from the extra decoder arguments.";
constexpr char kIfAudioFile[] = "This system's file path names an IF audio input (ifaudio:), not a recording. Edit the "
                                "system and choose a recording, or run dsd-neo from the command line.";
constexpr char kIqStreamFile[] = "This system's file path names an I/Q stream (iqtcp: or iqudp:), not a recording. "
                                 "Edit the system and choose a recording, or run dsd-neo from the command line.";
constexpr char kIqCaptureFile[] =
    "This system's input is an I/Q capture, which a File source can't play: it would be read as audio. Edit the system "
    "and choose an audio or symbol recording (.wav, .bin), or replay the capture with --iq-replay.";
constexpr char kIqCaptureInExtras[] =
    "This system's Extra decoder arguments choose an I/Q capture as the input, which -i reads as audio. Edit the "
    "system and remove or replace that -i, or replay the capture with --iq-replay.";
constexpr char kIqCaptureInAppExtras[] =
    "The Extra decoder arguments in Settings choose an I/Q capture as the input, which -i reads as audio. Remove that "
    "-i in Settings, or replay the capture with --iq-replay.";
constexpr char kIqCaptureRequest[] = "The I/Q capture could not be set up. Try Start and record I/Q again.";
constexpr char kSource[] = "This system's source is not one the app knows. Edit it.";
constexpr char kAirspySerial[] = "Enter an Airspy serial of 16 hexadecimal digits, or leave it empty for any Airspy.";
constexpr char kAirspySettings[] = "This system's Airspy settings are outside what an Airspy takes (a sample rate from "
                                   "225000 to 10000000, or auto). Edit its source to correct them.";
constexpr char kEndpoint[] = "Enter a host name or IPv4 address, and a port from 1 to 65535.";
constexpr char kRtlSerial[] =
    "Enter an RTL-SDR serial of up to 127 printable ASCII characters, with no : or \" and no space at either end.";
constexpr char kFrequency[] = "Enter a frequency from 0.000001 to 4294.967295 MHz";
constexpr char kAmBandwidth[] = "AM needs a bandwidth of 8 kHz or more: its 6 kHz channel does not fit a narrower one. "
                                "Set the bandwidth to 8, 12, 16, 24, 48 or 72 kHz, or choose another decode mode.";
constexpr char kTetraRate[] = "TETRA needs a bandwidth of 72 kHz: no other bandwidth decodes it. Set the bandwidth to "
                              "72 kHz, or choose another decode mode.";
constexpr char kAmNeedsRadio[] = "AM needs a radio source (USB dongle, Airspy or RTL-TCP): network and file audio "
                                 "arrives already demodulated. Choose a radio source, or another decode mode.";
constexpr char kRecordingMissing[] =
    "This system's recording is missing. Edit the system and choose its recording again.";
constexpr char kTetraNeedsIq[] =
    "TETRA needs a radio source (USB dongle, Airspy or RTL-TCP), or a symbol capture (.bin) file: network audio and "
    "audio files arrive already demodulated. Choose a radio source, or another decode mode.";
constexpr char kPpm[] = "Enter a whole number for PPM.";
constexpr char kHangtime[] = "Enter hang time in seconds from 0 to 30.";
constexpr char kProfileProtocol[] =
    "The decryption profile is for another protocol. Choose a profile for this system's protocol.";
constexpr char kKeyConflict[] = "Choose either a direct key or a key CSV file.";
constexpr char kKeyType[] = "Choose one encryption key type.";
constexpr char kKeyBasic[] = "Enter a basic key from 0 to 255.";
constexpr char kKeyHex[] = "Enter 10, 32, or 64 hexadecimal digits.";
constexpr char kKeyRc4[] = "Enter 1 to 16 hexadecimal digits.";
constexpr char kKeyScrambler[] = "Enter a scrambler key from 0 to 32767.";
constexpr char kKeyM17Scrambler[] = "Enter a nonzero M17 seed with 2, 4, or 6 hex digits.";
constexpr char kKeyM17Aes[] =
    "Enter an M17 AES key with 32, 48, or 64 hex digits; an all-zero key is unavailable to the decoder.";
constexpr char kForceKey[] = "Choose force key mode 0, 1, or 2.";
constexpr char kProfileArguments[] = "Open this decryption profile and save it again.";
constexpr char kScanEndpoint[] = "Enter an RTL-TCP host and port from 1 to 65535.";
constexpr char kScanTuner[] =
    "Enter whole-number tuner settings: gain -1..49, bandwidth -1 or nonnegative, bias tee -1..1.";
constexpr char kScanTetraRate[] = "This scan has TETRA DMO targets, which decode only at a bandwidth of 72 kHz. Set "
                                  "this list's bandwidth to 72 kHz or App default, or remove the TETRA DMO targets.";
constexpr char kAirspyFrequency[] =
    "An Airspy tunes 24 to 1700 MHz. Choose another receiver, or a frequency in that range.";

struct RefusedStart {
    QVariantMap fields;
    QString extras;
    const char* words;
    const char* owner;
    const char* sentence;
};

const std::vector<RefusedStart>&
refused_starts() {
    const auto file = [](const char* path, const char* flag) {
        return QVariantMap{{"sourceType", "file"}, {"filePath", path}, {"decodeFlag", flag}};
    };
    const auto airspy = [](const char* key, const QVariant& value) {
        return QVariantMap{{"sourceType", "airspy"}, {"airspy", QVariantMap{{key, value}}}};
    };
    const QVariantList low{QVariantMap{{"enabled", true}, {"name", "Low %1"}, {"startMHz", 10}, {"endMHz", 30}}};
    static const std::vector<RefusedStart> kRows{
        {{}, {}, "damaged", "receiver", kReceiverDamaged},
        {{{"decodeFlag", "-fU"}}, {}, "receiver=usb", "item", kReceiverOptionDecode},
        {{{"decodeFlag", "x"}}, {}, "receiver=usb", "item", kReceiverArgsDecode},
        {{{"extraArgs", "-r a"}}, {}, "receiver=usb", "item", kReceiverOptionExtras},
        {{{"extraArgs", "x"}}, {}, "receiver=usb", "item", kReceiverArgsExtras},
        {{}, "-fB", "receiver=usb", "appExtras", kReceiverOptionAppExtras},
        {{}, "x", "receiver=usb", "appExtras", kReceiverArgsAppExtras},
        {{{"extraArgs", "--show-keys"}}, {}, "", "item", kUnsafeOption},
        {{}, "-Fe", "", "appExtras", kUnsafeOption},
        {{{"decodeFlag", "--trunk-scan-hold"}}, {}, "", "item", kUnsafeOption},
        {{{"extraArgs", "-c"}}, {}, "", "item", kExtraIncomplete},
        {{}, "--", "", "appExtras", kExtraIncomplete},
        {{{"extraArgs", "-i IQTCP:192.0.2.1:5:240k:cs16"}}, {}, "", "item", kIqStreamOption},
        {{}, "-i IfAudio", "", "appExtras", kIfAudioOption},
        {{{"extraArgs", "-i iqudp:192.0.2.1:5:240k:cs16"}}, "-i ifaudio", "", "item", kIqStreamOption},
        {{{"decodeFlag", "-i iqudp:192.0.2.1:5:240k:cs16"}}, {}, "", "item", kIqStreamOption},
        {{{"extraArgs", "--iq-capture a"}}, {}, "", "item", kIqCaptureOption},
        {{}, "-7 a", "", "appExtras", kCallRecordingOption},
        {{{"extraArgs", "-w a.wav"}}, {}, "record", "item", kCallRecordingStaticWav},
        {{{"extraArgs", "-P"}}, {}, "no-storage", "item", kCallRecordingNoStorage},
        {{}, "-N", "desktop", "appExtras", kWindowOption},
        {file("IfAudio:1", "-ft"), {}, "", "item", kIfAudioFile},
        {file("IQUDP:a", "-fM"), {}, "", "item", kIqStreamFile},
        {file("a.iq", "-ft"), {}, "", "item", kIqCaptureFile},
        {{{"extraArgs", "-i b.iq"}}, {}, "", "item", kIqCaptureInExtras},
        {{}, "-i c.IQ.json", "", "appExtras", kIqCaptureInAppExtras},
        {{}, {}, "capture=a.iq", "item", kIqCaptureRequest},
        {{{"radioSettings", QVariantMap{{"modulation", "5"}}}}, {}, "", "item", kUnsafeOption},
        {{{"radioSettings", QVariantMap{{"decodeFlag", "-fd"}}}}, {}, "", "item", kUnsafeOption},
        {{{"sourceType", "soapy"}}, {}, "", "item", kSource},
        {airspy("serial", 5), {}, "", "item", kAirspySerial},
        {airspy("sample_rate", "10000001"), {}, "", "item", kAirspySettings},
        {{{"sourceType", "rtltcp"}, {"host", "a b"}}, {}, "", "item", kEndpoint},
        {{{"sourceType", "tcp"}, {"host", "a"}, {"port", "65536"}}, {}, "", "item", kEndpoint},
        {{{"sourceType", "udp"}, {"port", true}}, {}, "", "item", kEndpoint},
        {{{"rtlSerial", "a:b"}}, {}, "", "item", kRtlSerial},
        {{{"freqMhz", "155.5M"}}, {}, "", "item", kFrequency},
        {{{"decodeFlag", "-fM"}, {"bandwidthKhz", 6}}, {}, "", "item", kAmBandwidth},
        {{{"decodeFlag", "-fT"}, {"bandwidthKhz", 48}}, {}, "", "item", kTetraRate},
        {file("a.bin", "-fM"), {}, "", "item", kAmNeedsRadio},
        {file(" ", "-fT"), {}, "", "item", kRecordingMissing},
        {file("a.wav", "-fT"), {}, "", "item", kTetraNeedsIq},
        {{{"sourceType", "airspy"}, {"signalSearch", true}, {"searchRanges", low}},
         {},
         "",
         "item",
         "Range \u201CLow %1\u201D (10.000000 to 30.000000 MHz) is outside the 24 to 1700 MHz an Airspy tunes. Choose "
         "another receiver, or a frequency in that range."},
        {{{"sourceType", "airspy"}, {"freqMhz", "10"}},
         {},
         "",
         "item",
         "\u201CSite %1\u201D at 10 MHz is outside the 24 to 1700 MHz an Airspy tunes. Choose another receiver, or a "
         "frequency in that range."},
        {{{"ppm", "1.5"}}, {}, "", "item", kPpm},
        {{{"hangtime", "30.01"}}, {}, "", "item", kHangtime},
        {{}, {}, "hangtime=-1", "item", kHangtime},
        {{{"decryptionProtocol", "ysf"}}, {}, "", "item", kProfileProtocol},
        {{{"encKeyType", "basic"}, {"keyCsvPath", "keys.csv"}}, {}, "", "item", kKeyConflict},
        {{{"encKeyValue", "1"}}, {}, "", "item", kKeyType},
        {{{"encKeyType", "basic"}, {"encKeyValue", "256"}}, {}, "", "item", kKeyBasic},
        {{{"encKeyType", "hex"}, {"encKeyValue", "12"}}, {}, "", "item", kKeyHex},
        {{{"encKeyType", "rc4"}, {"encKeyValue", "x"}}, {}, "", "item", kKeyRc4},
        {{{"encKeyType", "scrambler"}, {"encKeyValue", "32768"}}, {}, "", "item", kKeyScrambler},
        {{{"encKeyType", "m17Scrambler"}, {"encKeyValue", "00"}}, {}, "", "item", kKeyM17Scrambler},
        {{{"encKeyType", "m17Aes"}, {"encKeyValue", "12"}}, {}, "", "item", kKeyM17Aes},
        {{{"encForceKey", 3}}, {}, "", "item", kForceKey},
        {{{"encForceKey", QVariant::fromMetaType(QMetaType::fromType<std::nullptr_t>())}}, {}, "", "item", kForceKey},
        {{{"decodeFlag", "-ft -c"}},
         {},
         "",
         "item",
         "\u201CSite %1\u201D has decode options the decoder cannot read as written. Choose its decode mode again in "
         "the source's editor."},
        {{{"decryptionVendorArgs", QStringList{"-9", "99999"}}}, {}, "", "item", kProfileArguments},
        {{{"decryptionProfileRef", "-x"}}, {}, "", "item", kProfileArguments},
        {{{"decodeFlag", "-ft --bogus"}},
         {},
         "",
         "item",
         "\u201CSite %1\u201D has decode options the decoder refuses: Unrecognized option (argument 2). Edit the "
         "source to correct them."},
        {{{"extraArgs", "-F x"}},
         {},
         "",
         "item",
         "\u201CSite %1\u201D has Extra decoder arguments the decoder refuses: argument 2 is an unexpected file name; "
         "use -r for MBE playback. Edit the source to correct them."},
        {{},
         "-J --print-config -F",
         "",
         "appExtras",
         "The Extra decoder arguments in Settings were refused: -J needs a value, but an option follows it. Edit them, "
         "then tap Retry."},
        {{{"groupCsvPath", "a\nb"}},
         {},
         "",
         "item",
         "\u201CSite %1\u201D has settings the decoder refuses: -G: the value holds a control character. Edit the "
         "source to correct them."},
        {{{"srcCsvPath", QStringLiteral("a") + nul()}},
         {},
         "",
         "item",
         "\u201CSite %1\u201D has settings the decoder refuses. Edit the source to correct them."},
        {{},
         "--profile night",
         "",
         "appExtras",
         "The Extra decoder arguments in Settings were refused: --profile (argument 1): needs a config file to read "
         "the profile from; add --config [PATH] or set DSD_NEO_CONFIG. Edit them, then tap Retry."},
        /* Other ways to a refusal above. */
        {{{"ppm", "+"}}, {}, "", "item", kPpm},
        {{{"encForceKey", -1}}, {}, "", "item", kForceKey},
        {airspy("lna_gain", QStringLiteral("5") + nul()), {}, "", "item", kAirspySettings},
        {{{"radioSettings", QVariantMap{{"other", 1}}}}, {}, "", "item", kUnsafeOption},
        {{{"radioSettings", QVariantHash{{"modulation", "1"}}}}, {}, "", "item", kUnsafeOption},
        {{{"decodeFlag", "-mq"}, {"radioSettings", QVariantMap{{"decodeFlag", "-mq"}}}}, {}, "", "item", kUnsafeOption},
        /* A character that the decoder cannot read has a place in a typed field alone. */
        {{{"decodeFlag", QStringLiteral("-F --frame-log a") + nul()}},
         {},
         "",
         "item",
         "\u201CSite %1\u201D has decode options the decoder refuses: argument 3 holds a character the decoder cannot "
         "read. Edit the source to correct them."},
        {{{"extraArgs", QStringLiteral("-J a") + nul()}},
         {},
         "",
         "item",
         "\u201CSite %1\u201D has Extra decoder arguments the decoder refuses: argument 2 holds a character the "
         "decoder cannot read. Edit the source to correct them."},
        {{{"keysHexCsvPath", QStringLiteral("a") + nul()}}, {}, "", "item", kProfileArguments},
        /* A no-break space between the two fields is a word. */
        {{{"extraArgs", QStringLiteral("-c 5 ") + QChar(0x00A0)}},
         "-F",
         "",
         "item",
         "\u201CSite %1\u201D has Extra decoder arguments the decoder refuses: argument 3 is an unexpected file name; "
         "use -r for MBE playback. Edit the source to correct them."},
        /* The app receiver's own faults are the receiver's to mend. */
        {{{"rtlSerial", "B2"},
          {"appReceiver", true},
          {"sourceType", "airspy"},
          {"airspy", QVariantMap{{"serial", "5"}}}},
         {},
         "receiver=usb",
         "receiver",
         kAirspySerial},
        {{{"appReceiver", true}, {"sourceType", "rtltcp"}, {"host", "a b"}}, {}, "", "receiver", kEndpoint},
        {{}, {}, "receiver=rtltcp port=70000", "receiver", kEndpoint},
        {{}, {}, "receiver=rtltcp port=0", "receiver", kEndpoint},
    };
    return kRows;
}

/* The number of rows of refused_starts() that are in the order of the checks. */
constexpr std::size_t kOrderedStarts = 67;

QString
joined_options(const QString& first, const QString& second) {
    return first.isEmpty() || second.isEmpty() ? first + second : first + QLatin1Char(' ') + second;
}

/* @p first with what is wrong with @p second: its fields in place of those of the same name, its options after them. */
RefusedStart
with_fault(RefusedStart first, const RefusedStart& second) {
    for (auto it = second.fields.cbegin(); it != second.fields.cend(); ++it) {
        const bool typed = it.key() == QLatin1String("extraArgs") || it.key() == QLatin1String("decodeFlag");
        const QString before = typed ? first.fields.value(it.key()).toString() : QString();
        first.fields.insert(it.key(), typed ? QVariant(joined_options(before, it->toString())) : *it);
    }
    first.extras = joined_options(first.extras, second.extras);
    return first;
}

/* What two faults give together that is neither one's own answer. */
struct Together {
    int first;
    int second;
    const char* owner;
    const char* text;
};

/* Holds the answers to each two of @p count faults that are at most @p reach apart to the first one's, @p alone having
   each one's own: @p answer_of gives the two together. @p later lists the pairs that the second one tells, and @p third
   has the others with what they give. Not with the next one alone, for many of those are for different sources. */
template <typename AnswerOf>
void
check_order(const char* table, const QStringList& alone, qsizetype count, qsizetype reach, AnswerOf answer_of,
            const char* later, const std::vector<Together>& third) {
    QStringList second;
    std::size_t next = 0;
    for (qsizetype i = 0; i < count; ++i) {
        for (qsizetype j = i + 1; j < count && j <= i + reach; ++j) {
            const QString answer = answer_of(i, j);
            if (answer == alone.at(i)) {
                continue;
            }
            if (answer == alone.at(j)) {
                second << QStringLiteral("%1+%2").arg(i).arg(j);
                continue;
            }
            const QString pair = QStringLiteral("%1+%2 ");
            const Together known = next < third.size() ? third[next] : Together{0, 0, "", ""};
            expect_text(table, next, pair.arg(i).arg(j) + answer,
                        pair.arg(known.first).arg(known.second) + told(known.owner, QString::fromUtf8(known.text)));
            ++next;
        }
    }
    expect_text(table, 1000, second.join(QLatin1Char(' ')), later);
    expect_text(table, 1001, QString::number(next), QString::number(third.size()));
}

void
test_refused_starts(void) {
    const std::vector<RefusedStart>& rows = refused_starts();
    QStringList alone;
    QStringList given;
    QStringList preflight;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const QVariantMap system = changed(sound_system("usb"), rows[i].fields);
        const SessionArgPrefs prefs = settings(rows[i].extras, rows[i].words);
        const Answer answer = start_answer(system, prefs);
        expect_text("refused starts", i, answer.text, told(rows[i].owner, QString::fromUtf8(rows[i].sentence)));
        alone << answer.text;
        given << (answer.given.isEmpty() ? QStringLiteral("-") : answer.given);
        const QString early = preflight_answer(system, prefs, answer);
        preflight << (early.isEmpty() ? QStringLiteral("-") : early);
    }
    /* A row each: what was given beside the error, then what the check before says. */
    expect_text("given with refused starts", 0, given.join(QLatin1Char(' ')),
                "- - - - - - - - - - - - m m m m - - - - - m m - m m - - - - - - - - - - - - - - - - m m - - - - - - - "
                "- - - - - - - f n n f f f f f f - - - - - - f f n f - - - -");
    expect_text("preflight of refused starts", 0, preflight.join(QLatin1Char(' ')),
                "= = = = = = = - - - - - = = = = - - - - - = = = = = - - - = = = = = = = = = = = = = = = - - - - - - - "
                "- - - - - - - - - - - - - - - - - - = - - - - - - - = = = =");

    /* The first row's fields stay where both set the same one. */
    const RefusedStart sound{sound_system("usb"), {}, "", "", ""};
    const auto together = [&rows, &sound](qsizetype i, qsizetype j) {
        const RefusedStart& first = rows[static_cast<std::size_t>(i)];
        const RefusedStart& second = rows[static_cast<std::size_t>(j)];
        const RefusedStart both = with_fault(with_fault(sound, second), first);
        const QByteArray words = QByteArray(first.words) + ' ' + second.words;
        return start_answer(both.fields, settings(both.extras, words.constData())).text;
    };
    static const std::vector<Together> kThird{
        {3, 9, "item", kReceiverArgsDecode},
        {3, 10, "item", kReceiverArgsExtras},
        {4, 9, "item", kReceiverArgsDecode},
        {4, 10, "", "[sound] -ft [policy] -c x -i rtl:serial=A1:155.5M:30:0:48:0:2"},
        {5, 9, "item", kReceiverArgsDecode},
        {5, 10, "item", kReceiverArgsExtras},
        {5, 11, "appExtras", kReceiverArgsAppExtras},
        {6, 9, "item", kReceiverArgsDecode},
        {6, 10, "item", kReceiverArgsExtras},
        {37, 40, "item", kAmNeedsRadio},
        {37, 41, "item", kAmNeedsRadio},
        {38, 39, "", "-i a.bin [sound] -ft -fM -fT [policy]"},
        {49, 50, "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -b 1 -ft [policy]"},
        {49, 52, "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -1 1 -ft [policy]"},
        {49, 53, "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -R 1 -ft [policy]"},
        {59, 61, "item",
         "\u201CSite %1\u201D has decode options the decoder refuses: Unrecognized option (argument 3). Edit the "
         "source to correct them."},
        {60, 61, "item",
         "\u201CSite %1\u201D has decode options the decoder refuses: Unrecognized option (argument 3). Edit the "
         "source to correct them."},
        {61, 62, "item",
         "\u201CSite %1\u201D has decode options the decoder refuses: Unrecognized option (argument 3). Edit the "
         "source to correct them."},
        {61, 63, "item",
         "\u201CSite %1\u201D has decode options the decoder refuses: Unrecognized option (argument 3). Edit the "
         "source to correct them."},
        {61, 64, "item",
         "\u201CSite %1\u201D has decode options the decoder refuses: Unrecognized option (argument 3). Edit the "
         "source to correct them."},
        {61, 66, "item",
         "\u201CSite %1\u201D has decode options the decoder refuses: Unrecognized option (argument 3). Edit the "
         "source to correct them."},
    };
    check_order("order of refused starts", alone, static_cast<qsizetype>(kOrderedStarts), 12, together,
                "1+9 2+9 7+8 10+11 13+14 23+24 23+25 24+25 35+39 35+40 35+41 35+42 35+43 36+39 36+40 36+41 37+39 38+40 "
                "38+41 49+51 49+54 49+55 59+62 59+63 59+64 59+65 60+62 60+63 60+64 60+65 61+65 62+63 62+65 63+65 64+65",
                kThird);
}

/* ---- Starts and all their arguments ---- */

struct SoundStart {
    const char* source;
    QVariantMap fields;
    QString extras;
    const char* words;
    const char* expected;
};

/* Every field a saved system has, so that the place of each argument is seen. */
QVariantMap
every_field(void) {
    return {{"rtlSerial", "1090"},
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
}

const std::vector<SoundStart>&
sound_starts() {
    const QVariantMap wrong{{"host", "a b"}, {"rtlSerial", "a:b"}, {"freqMhz", "10"}, {"port", 0}, {"filePath", ""}};
    const QVariantList low{QVariantMap{{"enabled", true}, {"name", "Low"}, {"startMHz", 10}, {"endMHz", 30}}};
    const auto vendor = [](const QStringList& args) {
        return QVariantMap{{"decryptionVendorArgs", args}, {"dmrChanOverridesPath", "-c.csv"}, {"extraArgs", "-F"}};
    };
    static const std::vector<SoundStart> kRows{
        /* One on each source, then with every field and setting there is. */
        {"usb", {}, {}, "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -ft [policy]"},
        {"airspy", {}, {}, "", "-i airspy:155.5M:48:0:2 [sound] -ft [policy]"},
        {"rtltcp", {}, {}, "", "-i rtltcp:192.0.2.1:1234:155.5M:30:0:48:0:2 [sound] -ft [policy]"},
        {"tcp", {}, {}, "", "-i tcp:192.0.2.1:1234 [sound] -ft [policy]"},
        {"udp", {}, {}, "", "-i udp:0.0.0.0:1234 [sound] -ft [policy]"},
        {"file", {}, {}, "", "-i calls/a.wav [sound] -ft [policy]"},
        {"file", {{"filePath", "-a.bin"}, {"decodeFlag", "-fT"}}, {}, "", "-i ./-a.bin [sound] -fT [policy]"},
        {"usb", every_field(), "--dmr-chan-overrides typed.csv",
         "auto-ppm relaxed-crc record gap=750 preroll=300 unknown folder=-calls capture=-capture limit encrypted "
         "lockouts-end squelch=off",
         "-i rtl:serial=1090:155.5M:0:5:24:0:2:bias -o pulse -C 'chan map.csv' -G ./-group.csv --p25-bandplan plan.csv "
         "--src-csv names.csv -K ./-hex.csv -k dec.csv --dmr-tg-key-csv talkgroups.csv --dmr-tg-key-clear "
         "--no-decryption-keys --dmr-force-algid 1f -H 1234ABCDEF -0 -9 5 --key-profile-ref site_1 -ft -T "
         "--tg-lockout-session --auto-ppm -t 2.3 -F -7 ./-calls --wav-journal ./-calls/recordings.jsonl -P "
         "--record-unknown-only --analog-record-max-gap-ms 750 --analog-record-preroll-ms 300 --iq-capture ./-capture "
         "--iq-capture-format auto --iq-capture-max-mb 100 -c 5 --dmr-chan-overrides typed.csv -ma -ft -mq --squelch "
         "auto+5 --dmr-chan-overrides channels.csv"},
        {"airspy",
         every_field(),
         {},
         "auto-ppm",
         "-i airspy:155.5M:24:0:2 --airspy-serial 0123456789abcdef --airspy-gain-mode Manual --airspy-lna-agc Yes "
         "[sound] -C 'chan map.csv' -G ./-group.csv --p25-bandplan plan.csv --src-csv names.csv -K ./-hex.csv -k "
         "dec.csv --dmr-tg-key-csv talkgroups.csv --dmr-tg-key-clear --no-decryption-keys --dmr-force-algid 1f -H "
         "1234ABCDEF -0 -9 5 --key-profile-ref site_1 -ft -T --tg-lockout-persist --enc-lockout -t 2.3 -c 5 -ma -ft "
         "-mq --squelch auto+5 --dmr-chan-overrides channels.csv"},
        {"rtltcp",
         {{"biasTee", true}},
         {},
         "auto-ppm",
         "-i rtltcp:192.0.2.1:1234:155.5M:30:0:48:0:2:bias [sound] -ft --tg-lockout-persist --enc-lockout --auto-ppm "
         "-t 2.0"},
        /* The app receiver: last, after a typed -i too, and only on a radio's start. */
        {"usb",
         {{"biasTee", 1}, {"ppm", "9"}},
         "-i a.wav",
         "receiver=usb bias-tee",
         "[sound] -ft [policy] -i a.wav -i rtl:serial=A1:155.5M:30:0:48:0:2:bias"},
        {"rtltcp",
         {{"extraArgs", "-i a.wav"}, {"gainDb", 7}},
         {},
         "receiver=airspy",
         "[sound] -ft [policy] -i a.wav -i airspy:155.5M:48:0:2 --airspy-serial= --airspy-sample-rate 0 "
         "--airspy-gain-mode sensitivity --airspy-sensitivity-gain 10 --airspy-linearity-gain 10 --airspy-lna-gain 7 "
         "--airspy-mixer-gain 5 --airspy-vga-gain 5 --airspy-lna-agc 0 --airspy-mixer-agc 0 --airspy-bias-tee 1"},
        {"airspy", every_field(), "-F", "receiver=rtltcp",
         "[sound] -C 'chan map.csv' -G ./-group.csv --p25-bandplan plan.csv --src-csv names.csv -K ./-hex.csv -k "
         "dec.csv --dmr-tg-key-csv talkgroups.csv --dmr-tg-key-clear --no-decryption-keys --dmr-force-algid 1f -H "
         "1234ABCDEF -0 -9 5 --key-profile-ref site_1 -ft -T --tg-lockout-persist --enc-lockout -t 2.3 -c 5 -F -ma -ft "
         "-mq --squelch auto+5 --dmr-chan-overrides channels.csv -i rtltcp:192.0.2.2:1234:155.5M:0:0:24:0:2"},
        {"udp", {}, {}, "receiver=usb damaged", "-i udp:0.0.0.0:1234 [sound] -ft [policy]"},
        {"usb",
         {{"appReceiver", true}, {"rtlSerial", "B2"}, {"extraArgs", "-i a.iq"}},
         {},
         "receiver=airspy",
         "[sound] -ft [policy] -i a.iq -i rtl:serial=B2:155.5M:30:0:48:0:2"},
        /* A typed input: what the receiver's fields hold is the decoder's to judge. */
        {"usb", wrong, "-i b.wav", "", "-i rtl:serial=a:b:10M:30:0:48:0:2 [sound] -ft [policy] -i b.wav"},
        {"file", changed(wrong, {{"extraArgs", "--iq-replay a.iq"}}), {}, "", "[sound] -ft [policy] --iq-replay a.iq"},
        {"airspy",
         {{"airspy", QVariantMap{{"serial", "5"}}}, {"extraArgs", "-r a.mbe"}},
         {},
         "",
         "-i airspy:155.5M:48:0:2 --airspy-serial 5 [sound] -ft [policy] -r a.mbe"},
        {"rtltcp",
         changed(wrong, {{"decodeFlag", "-fU"}}),
         {},
         "",
         "-i 'rtltcp:a b:0:10M:30:0:48:0:2' [sound] -fU [policy]"},
        /* Inputs that are no files, whatever their names end in. */
        {"usb",
         {},
         "-i RTL:0:155M:radio.iq",
         "",
         "-i rtl:0:155.5M:30:0:48:0:2 [sound] -ft [policy] -i RTL:0:155M:radio.iq"},
        {"usb", {}, "-i pulse:a.iq", "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -ft [policy] -i pulse:a.iq"},
        {"usb", {}, "-i tcp:a.iq", "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -ft [policy] -i tcp:a.iq"},
        {"usb", {}, "-i udp:a.iq", "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -ft [policy] -i udp:a.iq"},
        {"usb", {}, "-i m17udp:a.iq", "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -ft [policy] -i m17udp:a.iq"},
        /* Numbers: the app's where the system leaves them open, then as they are written. */
        {"usb",
         {{"gainDb", -1}, {"bandwidthKhz", 0}},
         {},
         "gain=12 ppm=-7 khz=16 hangtime=4.5",
         "-i rtl:0:155.5M:12:-7:16:0:2 [sound] -ft --tg-lockout-persist --enc-lockout -t 4.5"},
        {"usb",
         {{"ppm", QChar(0x00A0) + QStringLiteral("7 ")}},
         {},
         "",
         "-i rtl:0:155.5M:30:7:48:0:2 [sound] -ft [policy]"},
        {"usb", {{"ppm", "-07"}}, {}, "", "-i rtl:0:155.5M:30:-07:48:0:2 [sound] -ft [policy]"},
        {"udp",
         {{"ppm", "x"}, {"hangtime", "0.05"}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -ft --tg-lockout-persist --enc-lockout -t 0.1"},
        {"udp",
         {{"hangtime", "0.25"}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -ft --tg-lockout-persist --enc-lockout -t 0.3"},
        {"udp",
         {{"hangtime", "1.95"}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -ft --tg-lockout-persist --enc-lockout -t 1.9"},
        {"udp",
         {{"hangtime", "3e1"}},
         {},
         "hangtime=-1",
         "-i udp:0.0.0.0:1234 [sound] -ft --tg-lockout-persist --enc-lockout -t 30.0"},
        {"udp",
         {{"hangtime", " "}},
         {},
         "hangtime=7.25",
         "-i udp:0.0.0.0:1234 [sound] -ft --tg-lockout-persist --enc-lockout -t 7.3"},
        /* The bias tee: an old store's yes or no, follow, off and on. */
        {"usb", {{"biasTee", false}}, {}, "bias-tee", "-i rtl:0:155.5M:30:0:48:0:2:bias [sound] -ft [policy]"},
        {"usb", {{"biasTee", -1}}, {}, "bias-tee", "-i rtl:0:155.5M:30:0:48:0:2:bias [sound] -ft [policy]"},
        {"usb", {{"biasTee", 0}}, {}, "bias-tee", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -ft [policy]"},
        {"usb", {{"biasTee", 2}}, {}, "", "-i rtl:0:155.5M:30:0:48:0:2 [sound] -ft [policy]"},
        /* The app's squelch and CRC policy. */
        {"udp",
         {},
         {},
         "squelch=auto+12",
         "-i udp:0.0.0.0:1234 --squelch-analog-default auto+12 -o pulse -ft [policy]"},
        {"udp", {}, {}, "squelch=auto+31", "-i udp:0.0.0.0:1234 [sound] -ft [policy]"},
        {"udp", {}, {}, "relaxed-crc", "-i udp:0.0.0.0:1234 [sound] -ft [policy] -F"},
        {"udp",
         {{"extraArgs", "-c -F"}},
         {},
         "relaxed-crc unchecked",
         "-i udp:0.0.0.0:1234 [sound] -ft [policy] -c -F"},
        {"udp", {}, "--strict-crc", "relaxed-crc", "-i udp:0.0.0.0:1234 [sound] -ft [policy] --strict-crc"},
        {"udp",
         {},
         {},
         "folder=/calls unknown",
         "-i udp:0.0.0.0:1234 [sound] -ft [policy] -7 /calls --wav-journal /calls/recordings.jsonl"},
        {"udp",
         {},
         {},
         "folder=/calls record",
         "-i udp:0.0.0.0:1234 [sound] -ft [policy] -7 /calls --wav-journal /calls/recordings.jsonl -P "
         "--analog-record-max-gap-ms 200 --analog-record-preroll-ms 200"},
        /* Keys and profiles. */
        {"udp",
         {{"encKeyType", "basic"}, {"encKeyValue", " 5 "}, {"encForceKey", 1}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -b 5 -4 -ft [policy]"},
        {"udp",
         {{"encKeyType", "rc4"}, {"encKeyValue", "0abc"}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -1 0ABC -ft [policy]"},
        {"udp",
         {{"encKeyType", "scrambler"}, {"encKeyValue", "32767"}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -R 32767 -ft [policy]"},
        {"udp",
         {{"encKeyType", "m17Scrambler"}, {"encKeyValue", "0a0b"}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] --m17-scrambler-key 0A0B -ft [policy]"},
        {"udp",
         {{"encKeyType", "m17Aes"}, {"encKeyValue", "0a0a0b0b0c0c0d0d 0A0A0B0B0C0C0D0D"}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] --m17-aes-key 0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D -ft [policy]"},
        {"udp",
         {{"keyCsvPath", "-keys.csv"}, {"keyCsvHex", true}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -K ./-keys.csv -ft [policy]"},
        {"udp",
         {{"keyCsvPath", "keys.csv"}, {"decryptionForce", 0}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -k keys.csv --no-force-key -ft [policy]"},
        {"udp",
         {{"decryptionForce", 1}, {"decryptionProtocol", "mixed"}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -4 -ft [policy]"},
        {"udp",
         {{"decryptionForce", -1}, {"decryptionProtocol", "ysf"}, {"decryptionLegacy", true}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -ft [policy]"},
        /* The channels file goes before a "--" that is no value, whatever gave it, and after every other option. */
        {"udp",
         vendor({"-9", "--"}),
         {},
         "unchecked",
         "-i udp:0.0.0.0:1234 [sound] -9 --dmr-chan-overrides ./-c.csv -- -ft [policy] -F"},
        {"udp",
         vendor({"--dmr-vertex-ks-csv", "--", "-x"}),
         {},
         "unchecked",
         "-i udp:0.0.0.0:1234 [sound] --dmr-vertex-ks-csv ./-- -x -ft [policy] -F --dmr-chan-overrides ./-c.csv"},
        {"udp",
         vendor({"--m17-aes-key=--", "--"}),
         {},
         "unchecked",
         "-i udp:0.0.0.0:1234 [sound] --m17-aes-key=-- --dmr-chan-overrides ./-c.csv -- -ft [policy] -F"},
        {"udp",
         vendor({QChar(0xD800) + QStringLiteral("--profile"), "--", "--"}),
         {},
         "unchecked",
         "-i udp:0.0.0.0:1234 [sound] <d800>--profile -- --dmr-chan-overrides ./-c.csv -- -ft [policy] -F"},
        {"udp",
         vendor({QString(QChar(0xFF0D)), "--"}),
         {},
         "unchecked",
         "-i udp:0.0.0.0:1234 [sound] \uFF0D --dmr-chan-overrides ./-c.csv -- -ft [policy] -F"},
        {"udp",
         vendor({"-", "--"}),
         {},
         "unchecked",
         "-i udp:0.0.0.0:1234 [sound] - --dmr-chan-overrides ./-c.csv -- -ft [policy] -F"},
        {"udp",
         vendor({"--bogus", "--"}),
         {},
         "unchecked",
         "-i udp:0.0.0.0:1234 [sound] --bogus --dmr-chan-overrides ./-c.csv -- -ft [policy] -F"},
        /* Bandwidth: TETRA's own, unless a later option chooses another mode; the AM width is the decoder's once typed. */
        {"usb", {{"decodeFlag", "-fT"}}, {}, "khz=24", "-i rtl:0:155.5M:30:0:72:0:2 [sound] -fT [policy]"},
        {"usb",
         {{"decodeFlag", "-fT"}, {"extraArgs", "-fs"}, {"bandwidthKhz", 24}},
         {},
         "",
         "-i rtl:0:155.5M:30:0:24:0:2 [sound] -fT [policy] -fs"},
        {"usb",
         {{"decodeFlag", "-fM"}, {"bandwidthKhz", 6}},
         "--am-bandwidth-hz 5000",
         "",
         "-i rtl:0:155.5M:30:0:6:0:2 [sound] -fM [policy] --am-bandwidth-hz 5000"},
        /* Confirmed radio settings come after every typed option. */
        {"udp",
         {{"radioSettings", QVariantMap{{"modulation", 2}}}},
         "-mc",
         "",
         "-i udp:0.0.0.0:1234 [sound] -ft [policy] -mc -mg"},
        {"udp",
         {{"decodeFlag", " -ft"}, {"radioSettings", QVariantHash{{"decodeFlag", "-ft "}}}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -ft [policy] -ma -ft"},
        {"udp",
         {{"decodeFlag", ""}, {"radioSettings", QVariantMap{{"decodeFlag", ""}, {"squelch", "-60"}}}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] [policy] -ma -fa --squelch -60"},
        /* A blank word at the end is trimmed (not between the two fields, as refused above), half of a surrogate pair is written out, and a range is a search's alone. */
        {"udp",
         {{"extraArgs", " -c\t5 "}},
         QStringLiteral("\n-F ") + QChar(0x00A0),
         "",
         "-i udp:0.0.0.0:1234 [sound] -ft [policy] -c 5 -F"},
        {"udp",
         {{"extraArgs", QStringLiteral("-c a") + QChar(0xD800)}},
         {},
         "",
         "-i udp:0.0.0.0:1234 [sound] -ft [policy] -c a\uFFFD"},
        {"airspy",
         {{"searchRanges", low}, {"airspy", QVariantMap{{"serial", ""}}}},
         {},
         "",
         "-i airspy:155.5M:48:0:2 --airspy-serial '' [sound] -ft [policy]"},
    };
    return kRows;
}

void
test_sound_starts(void) {
    const std::vector<SoundStart>& rows = sound_starts();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const SoundStart& row = rows[i];
        const QVariantMap system = changed(sound_system(row.source), row.fields);
        const Answer answer = start_answer(system, settings(row.extras, row.words));
        expect_text("starts", i, answer.text, row.expected);
        expect_text("given with starts", i, answer.given, "");
    }
}

/* ---- Scans ---- */

/* Of @p words, "tetra", "none" and "nine" for no list and too many, "two", "nameless" and "mhz=" are a scan's own; the
   others are settings(). */
struct RefusedScan {
    QVariantMap list;
    QString extras;
    const char* words;
    /* The typed field at fault, for a refusal of the decoder's own. */
    const char* owner;
    const char* sentence;
};

struct SoundScan {
    QVariantMap list;
    QString extras;
    const char* words;
    const char* expected;
};

QString
scan_answer(const QVariantMap& list, const QString& extras, const QByteArray& words) {
    const QStringList given = QString::fromLatin1(words).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QStringList paths{QStringLiteral("/lists/a.csv")};
    QString first_mhz = QStringLiteral("155.5");
    for (const QString& word : given) {
        if (word == QLatin1String("none")) {
            paths.clear();
        } else if (word == QLatin1String("nine")) {
            paths = QStringList(9, QStringLiteral("/lists/a.csv"));
        } else if (word == QLatin1String("two")) {
            paths = QStringList{"-b.csv", "/lists/a b.csv"};
        } else if (word == QLatin1String("nameless")) {
            paths = QStringList{QString()};
        } else if (word.startsWith(QLatin1String("mhz="))) {
            first_mhz = word.mid(4);
        }
    }
    QString error = QString::fromLatin1(k_before);
    SessionArgsFault fault{SessionArgsField::AppExtras, QString::fromLatin1(k_before)};
    const QStringList args =
        dsd_qt::session_args_scan_build_lists(list, first_mhz, paths, settings(extras, words.constData()), &error,
                                              given.contains(QLatin1String("tetra")), &fault);
    if (error.isEmpty()) {
        return line_of(args) + QLatin1String(untouched(fault) ? "" : " (and a fault)");
    }
    return told(untouched(fault) ? QString() : dsd_qt::session_args_field_name(fault.field), error)
           + QLatin1String(args.isEmpty() ? "" : " (and arguments)");
}

const std::vector<RefusedScan>&
refused_scans() {
    static const std::vector<RefusedScan> kRows{
        {{}, {}, "damaged", "", kReceiverDamaged},
        {{}, "-r a", "receiver=usb", "", kReceiverOptionAppExtras},
        {{}, "x", "receiver=usb", "", kReceiverArgsAppExtras},
        /* Not trimmed, as a saved system's are. */
        {{}, QStringLiteral("-F ") + QChar(0x00A0), "receiver=usb", "", kReceiverArgsAppExtras},
        {{}, "-T", "", "", kUnsafeOption},
        {{}, "--show-keys", "", "", kUnsafeOption},
        {{}, "-c", "", "", kExtraIncomplete},
        {{}, "--", "", "", kExtraIncomplete},
        {{}, "--iq-capture=a", "", "", kIqCaptureOption},
        {{}, "-7 a", "", "", kCallRecordingOption},
        {{}, "-w a.wav", "record", "", kCallRecordingStaticWav},
        {{}, "-P", "no-storage", "", kCallRecordingNoStorage},
        {{}, "-N", "desktop", "", kWindowOption},
        {{}, {}, "none", "", "Scan from 1 to 8 lists at once."},
        {{}, {}, "nine", "", "Scan from 1 to 8 lists at once."},
        {{{"sourceType", "rtltcp"}, {"host", "a b"}, {"port", 1}}, {}, "", "", kScanEndpoint},
        {{{"sourceType", "rtltcp"}, {"host", "a"}, {"port", "65536"}}, {}, "", "", kScanEndpoint},
        {{{"gainDb", 50}}, {}, "", "", kScanTuner},
        {{{"gainDb", "x"}}, {}, "", "", kScanTuner},
        {{{"gainDb", "-2"}}, {}, "", "", kScanTuner},
        {{{"bandwidthKhz", "-2"}}, {}, "", "", kScanTuner},
        {{{"bandwidthKhz", "x"}}, {}, "", "", kScanTuner},
        {{{"biasTee", 2}}, {}, "", "", kScanTuner},
        {{{"bandwidthKhz", 48}}, {}, "tetra", "", kScanTetraRate},
        {{}, {}, "capture=a.iq", "", kIqCaptureRequest},
        {{{"sourceType", "soapy"}}, {}, "", "", kSource},
        {{{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", 5}}}}, {}, "", "", kAirspySerial},
        {{{"sourceType", "airspy"}, {"airspy", QVariantMap{{"sample_rate", "10000001"}}}}, {}, "", "", kAirspySettings},
        /* No text to the scan's own check, which leaves it to the start's. */
        {{{"sourceType", QByteArray("rtltcp")}, {"host", "a b"}}, {}, "", "", kEndpoint},
        {{{"sourceType", "tcp"}, {"host", "a"}, {"port", 0}}, {}, "", "", kEndpoint},
        {{{"rtlSerial", "a:b"}}, {}, "", "", kRtlSerial},
        {{}, {}, "mhz=155.5M", "", kFrequency},
        /* A list's file is not passed on. */
        {{{"sourceType", "file"}, {"filePath", "a.wav"}}, {}, "", "", kRecordingMissing},
        {{{"sourceType", "airspy"}}, {}, "mhz=10", "", kAirspyFrequency},
        {{{"ppm", "1.5"}}, {}, "", "", kPpm},
        {{}, {}, "hangtime=-1", "", kHangtime},
        {{},
         "--bogus",
         "",
         "appExtras",
         "The Extra decoder arguments in Settings were refused: Unrecognized option (argument 1). Edit them, then tap "
         "Retry."},
        {{},
         "-F x",
         "",
         "appExtras",
         "The Extra decoder arguments in Settings were refused: argument 2 is an unexpected file name; use -r for MBE "
         "playback. Edit them, then tap Retry."},
        {{{"groupCsvPath", "a\nb"}},
         {},
         "",
         "item",
         "This source has settings the decoder refuses: -G: the value holds a control character. Edit the source to "
         "correct them."},
        {{},
         {},
         "nameless",
         "item",
         "This source has settings the decoder refuses: --trunk-scan requires a target CSV path. Edit the source to "
         "correct them."},
        {{{"srcCsvPath", QStringLiteral("a") + nul()}},
         {},
         "",
         "item",
         "This source has settings the decoder refuses. Edit the source to correct them."},
    };
    return kRows;
}

const std::vector<SoundScan>&
sound_scans() {
    const QVariantMap every{{"rtlSerial", "1090"},
                            {"gainDb", 0},
                            {"bandwidthKhz", 24},
                            {"biasTee", 1},
                            {"ppm", " +5 "},
                            {"airspy", QVariantMap{{"serial", "0123456789abcdef"}, {"gain_mode", "Manual"}}},
                            {"groupCsvPath", "-group.csv"},
                            {"srcCsvPath", "names of all.csv"},
                            {"defaultDwellMs", "+2500"},
                            {"defaultHoldMs", 900},
                            {"voiceOnly", true},
                            {"skipSilent", true},
                            /* A saved system's: a scan reads none of them. */
                            {"decodeFlag", "-fM --bogus"},
                            {"extraArgs", "-r x"},
                            {"hangtime", "99"},
                            {"freqMhz", "x"},
                            {"chanCsvPath", "c.csv"},
                            {"encKeyType", "basic"},
                            {"trunking", true}};
    static const std::vector<SoundScan> kRows{
        {{},
         {},
         "",
         "-i rtl:0:155.5M:30:0:48:0:2 [sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv "
         "--no-scan-voice-only --no-scan-skip-silent --enc-lockout"},
        {every, "--frame-log a.log", "two auto-ppm relaxed-crc record folder=-calls lockouts-end bias-tee",
         "-i rtl:serial=1090:155.5M:0:5:24:0:2:bias [sound] --tg-lockout-session -t 2.0 -7 ./-calls --wav-journal "
         "./-calls/recordings.jsonl -P --analog-record-max-gap-ms 200 --analog-record-preroll-ms 200 --trunk-scan "
         "./-b.csv --trunk-scan '/lists/a b.csv' -G ./-group.csv --src-csv 'names of all.csv' --trunk-scan-dwell-ms "
         "+2500 --trunk-scan-activity-hold-ms 900 --scan-voice-only --scan-skip-silent --enc-lockout --auto-ppm -F "
         "--frame-log a.log"},
        {changed(every, {{"sourceType", "airspy"}}),
         {},
         "auto-ppm encrypted squelch=off",
         "-i airspy:155.5M:24:0:2 --airspy-serial 0123456789abcdef --airspy-gain-mode Manual -o pulse "
         "--tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv -G ./-group.csv --src-csv 'names of all.csv' "
         "--trunk-scan-dwell-ms +2500 --trunk-scan-activity-hold-ms 900 --scan-voice-only --scan-skip-silent"},
        /* The app receiver comes last. It brings its bias tee, so what the list holds there is not looked at. */
        {{{"biasTee", 5}, {"ppm", "x"}},
         " -F  -c 5 ",
         "receiver=airspy relaxed-crc",
         "[sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv --no-scan-voice-only --no-scan-skip-silent "
         "--enc-lockout -F -c 5 -i airspy:155.5M:48:0:2 --airspy-serial= --airspy-sample-rate 0 --airspy-gain-mode "
         "sensitivity --airspy-sensitivity-gain 10 --airspy-linearity-gain 10 --airspy-lna-gain 7 --airspy-mixer-gain "
         "5 --airspy-vga-gain 5 --airspy-lna-agc 0 --airspy-mixer-agc 0 --airspy-bias-tee 1"},
        {{{"sourceType", "airspy"}, {"biasTee", true}},
         "--strict-crc",
         "receiver=rtltcp relaxed-crc",
         "[sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv --no-scan-voice-only --no-scan-skip-silent "
         "--enc-lockout --strict-crc -i rtltcp:192.0.2.2:1234:155.5M:30:0:48:0:2"},
        /* TETRA targets: 72 kHz unless the list has a bandwidth of its own that does. */
        {{{"defaultDwellMs", 0}, {"defaultHoldMs", "x"}},
         {},
         "tetra",
         "-i rtl:0:155.5M:30:0:72:0:2 [sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv "
         "--no-scan-voice-only --no-scan-skip-silent --enc-lockout"},
        {{{"bandwidthKhz", 65}, {"sourceType", "airspy"}},
         {},
         "tetra mhz=1700",
         "-i airspy:1700M:72:0:2 [sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv --no-scan-voice-only "
         "--no-scan-skip-silent --enc-lockout"},
        {changed(with_endpoint("udp"), {{"voiceOnly", true}}), "--scan-skip-silent-ms 500", "",
         "-i udp:0.0.0.0:1234 [sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv --scan-voice-only "
         "--no-scan-skip-silent --enc-lockout --scan-skip-silent-ms 500"},
        /* An RTL-SDR takes 65 for 48 and an Airspy for 72, so what counts is the receiver that opens. */
        {{{"bandwidthKhz", 65}},
         {},
         "tetra receiver=airspy",
         "[sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv --no-scan-voice-only --no-scan-skip-silent "
         "--enc-lockout -i airspy:155.5M:72:0:2 --airspy-serial= --airspy-sample-rate 0 --airspy-gain-mode sensitivity "
         "--airspy-sensitivity-gain 10 --airspy-linearity-gain 10 --airspy-lna-gain 7 --airspy-mixer-gain 5 "
         "--airspy-vga-gain 5 --airspy-lna-agc 0 --airspy-mixer-agc 0 --airspy-bias-tee 1"},
        /* One that is on its receiver already keeps it, whatever the app's is by now. */
        {{{"appReceiver", true}, {"rtlSerial", "B2"}},
         "-F",
         "receiver=airspy damaged",
         "[sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv --no-scan-voice-only --no-scan-skip-silent "
         "--enc-lockout -F -i rtl:serial=B2:155.5M:30:0:48:0:2"},
        {{{"appReceiver", true}, {"rtlSerial", "B2"}}, "-r a", "receiver=airspy damaged", kReceiverOptionAppExtras},
        {{{"biasTee", true}},
         {},
         "",
         "-i rtl:0:155.5M:30:0:48:0:2:bias [sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv "
         "--no-scan-voice-only --no-scan-skip-silent --enc-lockout"},
        {with_endpoint("udp"),
         {},
         "damaged",
         "-i udp:0.0.0.0:1234 [sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv --no-scan-voice-only "
         "--no-scan-skip-silent --enc-lockout"},
        {{},
         "x",
         "unchecked",
         "-i rtl:0:155.5M:30:0:48:0:2 [sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv "
         "--no-scan-voice-only --no-scan-skip-silent --enc-lockout x"},
    };
    return kRows;
}

void
test_scans(void) {
    const std::vector<RefusedScan>& refused = refused_scans();
    const QVariantMap list = with_endpoint("usb");
    QStringList alone;
    for (std::size_t i = 0; i < refused.size(); ++i) {
        alone << scan_answer(changed(list, refused[i].list), refused[i].extras, refused[i].words);
        expect_text("refused scans", i, alone.last(), told(refused[i].owner, QString::fromUtf8(refused[i].sentence)));
    }
    /* Of what both set, @p last has its own, and its options stand behind the other's. */
    const auto both = [&refused, &list](qsizetype first, qsizetype last) {
        const RefusedScan& before = refused[static_cast<std::size_t>(first)];
        const RefusedScan& after = refused[static_cast<std::size_t>(last)];
        const QByteArray words = QByteArray(before.words) + ' ' + after.words;
        return scan_answer(changed(changed(list, before.list), after.list), joined_options(before.extras, after.extras),
                           words);
    };
    static const char* const kFileName =
        "The Extra decoder arguments in Settings were refused: argument 3 is an unexpected "
        "file name; use -r for MBE playback. Edit them, then tap Retry.";
    static const char* const kDash = "The Extra decoder arguments in Settings were refused: -c: a file or folder name "
                                     "starting with '-' is written as ./<name>. Edit them, then tap Retry.";
    static const std::vector<Together> kThird{{6, 9, "appExtras", kFileName}, {6, 10, "appExtras", kFileName},
                                              {6, 11, "appExtras", kDash},    {6, 12, "appExtras", kDash},
                                              {6, 36, "appExtras", kDash},    {6, 37, "appExtras", kFileName}};
    check_order("order of refused scans", alone, alone.size(), alone.size(), both,
                "0+25 0+29 0+32 1+25 1+29 1+32 2+25 2+29 2+32 3+25 3+29 3+32 13+39 14+39 15+25 15+26 15+27 15+28 15+29 "
                "15+32 15+33 16+25 16+26 16+27 16+28 16+29 16+32 16+33 20+23 21+23 23+25 23+29 23+32 25+26 25+27 25+28 "
                "25+29 25+32 25+33 26+27 26+28 26+29 26+32 27+28 27+29 27+32 28+32 28+33 29+32 29+33 30+32 30+33 31+32 "
                "31+33 32+33 36+40 37+40 38+39 38+40 39+40",
                kThird);
    static const std::vector<Together> kThirdTurned{
        {1, 6, "", kReceiverArgsAppExtras},
        {1, 7, "", kReceiverArgsAppExtras},
        {2, 6, "",
         "[sound] --tg-lockout-persist -t 2.0 --trunk-scan /lists/a.csv --no-scan-voice-only --no-scan-skip-silent "
         "--enc-lockout -c x -i rtl:serial=A1:155.5M:30:0:48:0:2"},
        {36, 37, "appExtras",
         "The Extra decoder arguments in Settings were refused: Unrecognized option (argument 3). Edit them, then tap "
         "Retry."},
    };
    check_order(
        "order of refused scans, turned", alone, alone.size(), alone.size(),
        [&both](qsizetype i, qsizetype j) { return both(j, i); },
        "0+25 0+29 0+32 1+25 1+29 1+32 1+36 2+25 2+29 2+32 2+36 3+25 3+29 3+32 3+36 9+36 10+36 11+36 12+36 23+25 23+29 "
        "23+32 30+32 30+33 31+32 36+40 37+40 38+39 38+40 39+40",
        kThirdTurned);

    const std::vector<SoundScan>& rows = sound_scans();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        expect_text("scans", i, scan_answer(changed(list, rows[i].list), rows[i].extras, rows[i].words),
                    rows[i].expected);
    }
}

/* ---- Lists that one session scans ---- */

void
test_joined_lists(void) {
    const auto airspy = [](const char* key, const QVariant& value) {
        return QVariantMap{{"sourceType", "airspy"}, {"airspy", QVariantMap{{key, value}}}};
    };
    const auto host = [](const char* name) {
        return QVariantMap{{"sourceType", "tcp"}, {"host", QString::fromUtf8(name)}, {"port", 5}};
    };
    const QVariantMap usb{{"sourceType", "usb"}};
    const QVariantMap plain{{"sourceType", "airspy"}};

    const struct {
        QVariantMap one;
        QVariantMap two;
        /* What keeps them apart, without a TETRA target and with one. */
        const char* expected;
        const char* expected_tetra;
    } rows[] = {
        {usb, usb, "", ""},
        {usb, changed(usb, {{"gainDb", 30}, {"ppm", "+0"}, {"biasTee", false}, {"defaultDwellMs", 3000}}), "", ""},
        {usb, changed(usb, {{"defaultHoldMs", 1200}, {"voiceOnly", 0}, {"bandwidthKhz", 47}}), "",
         "Different bandwidth"},
        {usb, changed(usb, {{"bandwidthKhz", 72}}), "Different bandwidth", ""},
        {changed(usb, {{"bandwidthKhz", 48}}), changed(usb, {{"bandwidthKhz", 72}}), "Different bandwidth",
         "Different bandwidth"},
        {changed(plain, {{"bandwidthKhz", 65}}), changed(plain, {{"bandwidthKhz", 72}}), "", ""},
        {changed(usb, {{"gainDb", 10}}), changed(usb, {{"gainDb", 11}, {"ppm", "2"}}), "Different gain",
         "Different gain"},
        {changed(usb, {{"ppm", "10"}}), changed(usb, {{"ppm", "11"}, {"bandwidthKhz", 24}}), "Different PPM correction",
         "Different PPM correction"},
        {changed(usb, {{"ppm", "99999999999"}}), changed(usb, {{"ppm", "999999999991"}}), "Different PPM correction",
         "Different PPM correction"},
        {usb, changed(usb, {{"bandwidthKhz", 24}, {"biasTee", 1}}), "Different bandwidth", "Different bandwidth"},
        {usb, changed(usb, {{"biasTee", 1}, {"voiceOnly", true}}), "Different bias tee", "Different bias tee"},
        {plain, changed(airspy("linearity_gain", 11), {{"voiceOnly", true}, {"skipSilent", true}}),
         "Different Airspy settings", "Different Airspy settings"},
        {usb, changed(usb, {{"voiceOnly", true}, {"skipSilent", true}}), "Different voice-only setting",
         "Different voice-only setting"},
        {usb, changed(usb, {{"skipSilent", true}, {"defaultDwellMs", 10}}), "Different skip-silent setting",
         "Different skip-silent setting"},
        {changed(usb, {{"defaultDwellMs", 10}}), changed(usb, {{"defaultDwellMs", 11}, {"defaultHoldMs", 5}}),
         "Different default dwell", "Different default dwell"},
        {changed(usb, {{"defaultHoldMs", 10}}), changed(usb, {{"defaultHoldMs", 11}, {"groupCsvPath", "/a"}}),
         "Different default hold", "Different default hold"},
        {usb, changed(usb, {{"groupCsvPath", "/a.csv"}, {"srcCsvPath", "/b.csv"}}), "Different fallback talkgroups",
         "Different fallback talkgroups"},
        {usb, changed(usb, {{"srcCsvPath", "/b.csv"}}), "Different source aliases", "Different source aliases"},
        /* One file by two names. */
        {changed(usb, {{"groupCsvPath", "/b/../a.csv"}}), changed(usb, {{"groupCsvPath", "/a.csv"}}), "", ""},
        /* An RTL-SDR's serial counts as it is written, an Airspy's and a host's name in either case, as Qt maps it. */
        {changed(usb, {{"rtlSerial", "abc"}}), changed(usb, {{"rtlSerial", "ABC"}, {"gainDb", 1}}),
         "Different radio source", "Different radio source"},
        {airspy("serial", "0123456789abcdef"), airspy("serial", "0123456789ABCDEF"), "", ""},
        {host(" Radio.\u00C9 "), host("radio.\u00E9"), "", ""},
        {host("a"), changed(host("a"), {{"port", 6}}), "Different radio source", "Different radio source"},
        {airspy("gain_mode", " \u00C9"), airspy("gain_mode", QString::fromUtf8("\u00E9")), "", ""},
        {airspy("lna_agc", true), airspy("lna_agc", "1"), "", ""},
        {plain, airspy("sensitivity_gain", 10), "", ""},
        /* What a source does not have keeps no list out. */
        {plain, changed(plain, {{"gainDb", 5}, {"ppm", "x"}, {"biasTee", 1}}), "", ""},
        {host("a"), changed(host("a"), {{"gainDb", 5}, {"bandwidthKhz", 24}, {"rtlSerial", "A1"}}), "", ""},
    };

    const SessionArgPrefs prefs;
    for (std::size_t i = 0; i < sizeof rows / sizeof rows[0]; ++i) {
        const auto& row = rows[i];
        expect_text("joined lists", i, dsd_qt::session_args_scan_join_conflict(row.one, row.two, prefs), row.expected);
        expect_text("joined lists with TETRA", i,
                    dsd_qt::session_args_scan_join_conflict(row.one, row.two, prefs, true), row.expected_tetra);
    }
}

/* ---- What the other questions are answered ---- */

void
test_preflight_and_receivers(void) {
    /* The preflight leaves the options that are no input to the build. */
    const SessionArgPrefs prefs = settings("-T --bogus -7 a", "receiver=rtltcp");
    const QVariantMap system = changed(sound_system("airspy"), {{"rtlSerial", "B2"}, {"hangtime", "99"}});
    expect_text("preflight", 0, dsd_qt::session_args_error_code(dsd_qt::session_args_preflight_error(system, prefs)),
                "");
    expect_text("preflight", 1,
                dsd_qt::session_args_error_code(dsd_qt::session_args_preflight_error(
                    changed(system, {{"decodeFlag", "-i a.iq"}}), settings({}, ""))),
                "iq-capture-file");
    expect_text("saved row", 0, dsd_qt::session_args_saved_row_error(system, prefs),
                "Enter hang time in seconds from 0 to 30.");
    expect_text("saved row", 1,
                dsd_qt::session_args_saved_row_error(sound_system("usb"), settings("--bogus", "damaged")), "");

    /* The receiver a start opens: what its source does not have is empty. */
    const auto opened = [](const QVariantMap& map) {
        const QVariantMap receiver = dsd_qt::session_args_receiver_of_map(map);
        QStringList out;
        for (auto it = receiver.cbegin(); it != receiver.cend(); ++it) {
            const QVariantMap inner = it->toMap();
            out << it.key() + QLatin1Char('=') + (inner.isEmpty() ? it->toString() : inner.firstKey());
        }
        return out.join(QLatin1Char(' '));
    };
    const char* const kOpened[][2] = {{"usb", "airspy= host= kind=usb port=0 rtlSerial=B2"},
                                      {"airspy", "airspy=serial host= kind=airspy port=0 rtlSerial="},
                                      {"rtltcp", "airspy= host=a kind=rtltcp port=5 rtlSerial="},
                                      {"tcp", "airspy= host=a kind=tcp port=5 rtlSerial="},
                                      {"udp", "airspy= host= kind=udp port=5 rtlSerial="},
                                      {"file", "airspy= filePath=a.wav host= kind=file port=0 rtlSerial="}};
    for (std::size_t i = 0; i < sizeof kOpened / sizeof kOpened[0]; ++i) {
        const QVariantMap own = changed(sound_system(kOpened[i][0]), {{"rtlSerial", "B2"},
                                                                      {"filePath", "a.wav"},
                                                                      {"host", " a "},
                                                                      {"port", 5},
                                                                      {"airspy", QVariantMap{{"serial", "0"}}}});
        expect_text("opened receivers", i, opened(own), kOpened[i][1]);
    }
    expect_text("opened receivers", 6, opened(dsd_qt::session_args_apply_app_receiver(system, prefs.appReceiver)),
                "airspy= host=192.0.2.2 kind=rtltcp port=1234 rtlSerial=");

    /* A range is named with what it holds. */
    const auto range = [](const QVariant& start, const QVariant& end) {
        QString message;
        const QVariantMap one{{"enabled", true}, {"name", "R %1"}, {"startMHz", start}, {"endMHz", end}};
        const QVariantMap off = changed(one, {{"enabled", false}, {"startMHz", 1}});
        (void)dsd_qt::session_args_airspy_ranges_error({off, one}, &message);
        return message.left(message.indexOf(QLatin1String(" is outside")));
    };
    expect_text("ranges", 0, range(24, 1700.0000004), "");
    expect_text("ranges", 1, range("23.9999994", 100), "Range \u201CR %1\u201D (23.999999 to 100.000000 MHz)");
    expect_text("ranges", 2, range("x", 1e300), "Range \u201CR %1\u201D (0.000000 to 0.000000 MHz)");
    expect_text("ranges", 3, range(24, 1700.0000005), "Range \u201CR %1\u201D (24.000000 to 1700.000001 MHz)");
    expect_text("ranges", 4, range(1e-7, 4294.967295), "Range \u201CR %1\u201D (0.000000 to 0.000000 MHz)");

    /* Confirmed settings that name a decode flag need a system that has one, if only an empty one. */
    QVariantMap unset = changed(sound_system("udp"), {{"radioSettings", QVariantMap{{"decodeFlag", ""}}}});
    unset.remove("decodeFlag");
    expect_text("no decode flag", 0, start_answer(unset, settings({}, "")).text,
                "item: Extra options contain a prohibited option or grouped short options. Remove prohibited options "
                "and write each short option separately.");

    /* Values that no refusal has. */
    const SessionArgsFault none;
    const auto beyond = static_cast<SessionArgsError>(static_cast<int>(dsd_qt::SessionArgsErrorLast) + 1);
    expect_text("no refusal", 0, dsd_qt::session_args_field_name(none.field), "");
    expect_text("no refusal", 1, dsd_qt::session_args_structure_text(none, QString(), true),
                "This source has settings the decoder refuses. Edit the source to correct them.");
    expect_text("no refusal", 2,
                dsd_qt::session_args_error_code(beyond) + QLatin1Char(' ') + dsd_qt::session_args_error_text(beyond),
                "encryption ");
    const SessionArgsFault unknown{static_cast<dsd_qt::SessionArgsField>(99), QStringLiteral("x")};
    expect_text("no refusal", 3, dsd_qt::session_args_field_name(unknown.field), "");
    expect_text("no refusal", 4, dsd_qt::session_args_structure_text(unknown, QStringLiteral("A"), false),
                "\u201CA\u201D has settings the decoder refuses: x.");
    expect_text("fields", 0,
                dsd_qt::session_args_field_name(dsd_qt::SessionArgsField::Item) + QLatin1Char(' ')
                    + dsd_qt::session_args_field_name(dsd_qt::SessionArgsField::DecodeFlag),
                "item decodeFlag");
}

/* ---- Null and empty, and the types inside a map ---- */

/* @p value so that its type and a null text are seen: a text in quotes, a number and a yes or no bare. */
QString
spelled(const QVariant& value) {
    if (value.typeId() == QMetaType::QVariantMap) {
        const QVariantMap map = value.toMap();
        QStringList fields;
        for (auto it = map.cbegin(); it != map.cend(); ++it) {
            fields << it.key() + QLatin1Char('=') + spelled(*it);
        }
        return QLatin1Char('{') + fields.join(QLatin1Char(' ')) + QLatin1Char('}');
    }
    const QString text = value.toString();
    if (value.typeId() == QMetaType::QString) {
        return text.isNull() ? QStringLiteral("null") : QLatin1Char('\'') + text + QLatin1Char('\'');
    }
    const bool plain = value.typeId() == QMetaType::Int || value.typeId() == QMetaType::Bool;
    return plain ? text : QLatin1String(value.typeName()) + QLatin1Char('(') + text + QLatin1Char(')');
}

/* A system or a list as its session runs it, the receiver a start of it opens and the one the start's result names. */
void
test_receiver_maps(void) {
    static const struct {
        QVariantMap map;
        const char* words;
        const char* applied;
        const char* opened;
        const char* start;
    } kRows[] = {
        /* What the record lacks is null; what it has is given as it is. */
        {{}, "", "same", "{airspy={} host=null kind=null port=0 rtlSerial=null}", "{kind=null serial=null}"},
        {{{"sourceType", "usb"}},
         "",
         "same",
         "{airspy={} host=null kind='usb' port=0 rtlSerial=null}",
         "{kind='usb' serial=null}"},
        {{{"sourceType", "usb"}, {"rtlSerial", ""}},
         "",
         "same",
         "{airspy={} host=null kind='usb' port=0 rtlSerial=''}",
         "{kind='usb' serial=''}"},
        {{{"sourceType", "usb"}, {"rtlSerial", "B2"}, {"host", "a"}, {"port", 5}},
         "",
         "same",
         "{airspy={} host=null kind='usb' port=0 rtlSerial='B2'}",
         "{kind='usb' serial='B2'}"},
        {{{"sourceType", "airspy"}},
         "",
         "same",
         "{airspy={} host=null kind='airspy' port=0 rtlSerial=null}",
         "{kind='airspy' serial=null}"},
        {{{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", ""}}}},
         "",
         "same",
         "{airspy={serial=''} host=null kind='airspy' port=0 rtlSerial=null}",
         "{kind='airspy' serial=''}"},
        {{{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", 5}, {"other", true}}}},
         "",
         "same",
         "{airspy={other=true serial=5} host=null kind='airspy' port=0 rtlSerial=null}",
         "{kind='airspy' serial='5'}"},
        {{{"sourceType", "rtltcp"}, {"host", " a "}, {"port", "001234"}},
         "",
         "same",
         "{airspy={} host='a' kind='rtltcp' port=1234 rtlSerial=null}",
         "{kind='rtltcp' serial=null}"},
        {{{"sourceType", "tcp"}},
         "receiver=usb",
         "same",
         "{airspy={} host=null kind='tcp' port=0 rtlSerial=null}",
         "{kind='tcp' serial=null}"},
        {{{"sourceType", "udp"}, {"host", "a"}, {"port", 5.0}},
         "receiver=usb",
         "same",
         "{airspy={} host=null kind='udp' port=5 rtlSerial=null}",
         "{kind='udp' serial=null}"},
        {{{"sourceType", "file"}},
         "receiver=usb",
         "same",
         "{airspy={} filePath=null host=null kind='file' port=0 rtlSerial=null}",
         "{filePath=null kind='file' serial=null}"},
        {{{"sourceType", "file"}, {"filePath", ""}},
         "",
         "same",
         "{airspy={} filePath='' host=null kind='file' port=0 rtlSerial=null}",
         "{filePath='' kind='file' serial=null}"},
        /* The app receiver in the place of the record's own. */
        {{{"sourceType", "usb"}, {"gainDb", "7"}, {"biasTee", true}},
         "receiver=usb",
         "{airspy={} appReceiver=true biasTee=-1 gainDb='7' host=null port=0 ppm=null rtlSerial='A1' sourceType='usb'}",
         "{airspy={} host=null kind='usb' port=0 rtlSerial=null}",
         "{kind='usb' serial='A1'}"},
        {{{"sourceType", "airspy"}, {"airspy", QVariantMap{{"serial", "0"}}}},
         "receiver=rtltcp",
         "{airspy={} appReceiver=true biasTee=-1 host='192.0.2.2' port=1234 ppm=null rtlSerial=null "
         "sourceType='rtltcp'}",
         "{airspy={serial='0'} host=null kind='airspy' port=0 rtlSerial=null}",
         "{kind='rtltcp' serial=null}"},
        {{{"sourceType", "rtltcp"}, {"host", "a"}, {"port", 5}},
         "receiver=airspy",
         "{airspy={bias_tee='on' lna_gain='007' serial=''} appReceiver=true biasTee=-1 host=null port=0 ppm=null "
         "rtlSerial=null sourceType='airspy'}",
         "{airspy={} host='a' kind='rtltcp' port=5 rtlSerial=null}",
         "{kind='airspy' serial=''}"},
        {{{"sourceType", "usb"}},
         "receiver=usb damaged",
         "same",
         "{airspy={} host=null kind='usb' port=0 rtlSerial=null}",
         "{kind='usb' serial=null}"},
        {{{"sourceType", "usb"}, {"rtlSerial", "B2"}, {"appReceiver", 1}},
         "receiver=airspy",
         "same",
         "{airspy={} host=null kind='usb' port=0 rtlSerial='B2'}",
         "{kind='usb' serial='B2'}"},
    };

    std::size_t row = 0;
    for (const auto& known : kRows) {
        const SessionArgPrefs prefs = settings({}, known.words);
        const QVariantMap applied = dsd_qt::session_args_apply_app_receiver(known.map, prefs.appReceiver);
        expect_text("applied receivers", row,
                    spelled(applied) == spelled(known.map) ? QStringLiteral("same") : spelled(applied), known.applied);
        expect_text("receivers of maps", row, spelled(dsd_qt::session_args_receiver_of_map(known.map)), known.opened);
        expect_text("receivers of starts", row, spelled(dsd_qt::session_args_start_receiver(known.map, prefs)),
                    known.start);
        ++row;
    }
}

/* What there is to say of nothing is null, and a null text given back stays null. */
void
test_nothing_is_null(void) {
    const SessionArgPrefs prefs;
    QString scan_error = QString::fromLatin1(k_before);
    (void)dsd_qt::session_args_scan_build(with_endpoint("usb"), "155.5", "/a.csv", prefs, &scan_error);
    QString first_error = QString::fromLatin1(k_before);
    SessionArgsFault fault;
    (void)dsd_qt::session_args_scan_build(with_endpoint("usb"), "155.5", "", prefs, &first_error);
    (void)dsd_qt::session_args_build(changed(sound_system("usb"), {{"srcCsvPath", nul()}}), prefs, nullptr, nullptr,
                                     &fault);
    QStringList squelch;
    dsd_qt::radio_settings_append(squelch, {{"squelch", QString()}});
    const QVariantMap usb = with_endpoint("usb");

    const struct {
        const char* what;
        QString text;
    } nothing[] = {
        {"the error of a scan", scan_error},
        {"a fault's reason", fault.detail},
        {"a refusal's sentence", dsd_qt::session_args_error_text(SessionArgsError::None)},
        {"a refusal's code", dsd_qt::session_args_error_code(SessionArgsError::None)},
        {"who mends", dsd_qt::session_args_error_owner(SessionArgsError::None, usb, prefs)},
        {"a field's name", dsd_qt::session_args_field_name(SessionArgsField::None)},
        {"a saved row's error", dsd_qt::session_args_saved_row_error(sound_system("usb"), prefs)},
        {"the app's extra options for a scan", dsd_qt::session_args_scan_extras(" ")},
        {"their error", dsd_qt::session_args_scan_extras_error(prefs)},
        {"a scan's rate", dsd_qt::session_args_scan_list_rate_error(usb, true, 48)},
        {"a join", dsd_qt::session_args_scan_join_conflict(usb, usb, prefs)},
        {"TETRA's rate", dsd_qt::session_args_tetra_rate_error("usb", 72)},
        {"a key and its protocol", dsd_qt::session_args_key_protocol_error("dmr", "hex", "12")},
        {"no key", dsd_qt::session_args_key_value_normalize("basic", QString())},
        {"a capture's route", dsd_qt::session_args_capture_route_error(usb, prefs)},
        {"no decode flag", dsd_qt::session_args_recording_decode_flags().value(0)},
        {"a search's resume", dsd_qt::session_args_search_resume_error({}, {{"sourceType", "airspy"}})},
        {"an endpoint", dsd_qt::app_receiver_endpoint_error("a", 5)},
        {"Airspy settings", dsd_qt::app_receiver_airspy_error({})},
        {"no Airspy setting", dsd_qt::app_receiver_airspy_value("lna_gain", QVariant())},
        {"no source", dsd_qt::receiver_identity(QString(), "a", 5, "b", "c", "d")},
        {"no squelch", squelch.value(1)},
    };

    for (const auto& known : nothing) {
        expect_text(known.what, 0, spelled(known.text), "null");
    }
    expect_text("a file of no channels", 0, spelled(QVariant(dsd_qt::session_args_dmr_channels_csv({}).isNull())),
                "true");
    /* An empty text given back is not null. */
    expect_text("an empty key", 0, spelled(dsd_qt::session_args_key_value_normalize("basic", "")), "''");
    expect_text("an empty hexadecimal key", 0, spelled(dsd_qt::session_args_key_hex_normalize("0x")), "''");
    expect_text("an empty Airspy setting", 0, spelled(dsd_qt::app_receiver_airspy_value("lna_gain", "")), "''");
    expect_text("an empty source", 0, spelled(dsd_qt::receiver_identity("", "a", 5, "b", "c", "d")), "''");
    expect_text("an empty argument", 0,
                line_of(dsd_qt::session_args_build(
                    changed(sound_system("airspy"), {{"airspy", QVariantMap{{"serial", QString()}}}}), prefs, nullptr)),
                "-i airspy:155.5M:48:0:2 --airspy-serial '' [sound] -ft [policy]");
}

/* ---- What the window's builder tells QML ---- */

/* Stands in for the stored decryption profiles. */
class Profiles : public dsd_qt::DecryptionProfileProvider {
  public:
    QVariantMap
    configuration(const QString& uid, QString* error, dsd_library::LiveProfile* /*live*/) const override {
        if (uid == QLatin1String("other protocol")) {
            return {{"decryptionProtocol", "ysf"}};
        }
        if (uid == QLatin1String("damaged")) {
            return {{"decryptionVendorArgs", QStringList{"-9", "99999"}}};
        }
        *error = uid == QLatin1String("missing") ? QStringLiteral("There is no such profile.") : QString();
        return {};
    }
};

void
test_builder_answers(void) {
    static const struct {
        QVariantMap fields;
        QString extras;
        const char* build;
        /* "same" where they say what the build does. */
        const char* preflight;
        const char* saved_row;
    } kRows[] = {
        {{}, {}, "{category=null error=null errorText=null ok=true}", "{}", "null"},
        {{{"freqMhz", "x"}},
         {},
         "{category='item' error='frequency' errorText='Enter a frequency from 0.000001 to 4294.967295 MHz' ok=false}",
         "same",
         "same"},
        {{{"sourceType", "airspy"}, {"freqMhz", "10"}},
         {},
         "{category='item' error='airspy-frequency' errorText='\u201CSite %1\u201D at 10 MHz is outside the 24 to 1700 "
         "MHz an Airspy tunes. Choose another receiver, or a frequency in that range.' ok=false}",
         "same",
         "same"},
        {{{"decodeFlag", "-fM"}, {"bandwidthKhz", 6}},
         {},
         "{bandwidthChoices='8, 12, 16, 24, 48 or 72' category='item' error='am-bandwidth' errorText='AM needs a "
         "bandwidth of 8 kHz or more: its 6 kHz channel does not fit a narrower one. Set the bandwidth to 8, 12, 16, "
         "24, 48 or 72 kHz, or choose another decode mode.' ok=false}",
         "same",
         "same"},
        {{},
         "-i ifaudio",
         "{category='appExtras' error='fixed-stream-input' errorText='An IF audio input is not available from saved "
         "systems. Run dsd-neo from the command line, or remove the -i option from the extra decoder arguments.' "
         "ok=false}",
         "same",
         "same"},
        {{{"sourceType", "file"}, {"filePath", "iqtcp:a"}},
         {},
         "{category='item' error='fixed-stream-input' errorText='This system's file path names an I/Q stream (iqtcp: "
         "or iqudp:), not a recording. Edit the system and choose a recording, or run dsd-neo from the command line.' "
         "ok=false}",
         "same",
         "same"},
        {{},
         "-i a.iq",
         "{category='appExtras' error='iq-capture-file' errorText='The Extra decoder arguments in Settings choose an "
         "I/Q capture as the input, which -i reads as audio. Remove that -i in Settings, or replay the capture with "
         "--iq-replay.' ok=false}",
         "same",
         "same"},
        {{{"hangtime", "99"}},
         {},
         "{category='item' error='hangtime' errorText='Enter hang time in seconds from 0 to 30.' ok=false}",
         "{}",
         "same"},
        {{},
         "-7 a",
         "{category='appExtras' error='call-recording-option' errorText='The app decides where call recordings are "
         "saved and when they are deleted. Remove -7, --wav-journal and --rdio-api-delete-after-upload from the extra "
         "decoder arguments.' ok=false}",
         "{}",
         "same"},
        {{{"decodeFlag", "-ft --bogus"}},
         {},
         "{category='item' code='extra-structure' detail='Unrecognized option (argument 2)' error='extra-structure' "
         "errorText='\u201CSite %1\u201D has decode options the decoder refuses: Unrecognized option (argument 2). "
         "Edit the source to correct them.' field='decodeFlag' ok=false shortText='\u201CSite %1\u201D has decode "
         "options the decoder refuses: Unrecognized option (argument 2).'}",
         "{}",
         "null"},
        {{{"decodeFlag", "-ft -c"}},
         {},
         "{category='item' code='extra-structure' detail=null error='extra-structure' errorText='\u201CSite %1\u201D "
         "has decode options the decoder cannot read as written. Choose its decode mode again in the source's editor.' "
         "field='decodeFlag' ok=false shortText='\u201CSite %1\u201D has decode options the decoder cannot read as "
         "written.'}",
         "{}",
         "null"},
        {{},
         "-F x",
         "{category='appExtras' code='extra-structure' detail='argument 2 is an unexpected file name; use -r for MBE "
         "playback' error='extra-structure' errorText='The Extra decoder arguments in Settings were refused: argument "
         "2 is an unexpected file name; use -r for MBE playback. Edit them, then tap Retry.' field='appExtras' "
         "ok=false shortText='The Extra decoder arguments in Settings were refused: argument 2 is an unexpected file "
         "name; use -r for MBE playback.'}",
         "{}",
         "null"},
        {{{"encKeyType", "basic"}, {"encKeyValue", "x"}},
         {},
         "{category='item' error='encryption' errorText='Enter a basic key from 0 to 255.' ok=false}",
         "{}",
         "same"},
        {{{"decryptionProfileUid", "other protocol"}},
         {},
         "{category='item' error='encryption' errorText='The decryption profile is for another protocol. Choose a "
         "profile for this system's protocol.' ok=false profileError='The decryption profile is for another protocol. "
         "Choose a profile for this system's protocol.'}",
         "{}",
         "same"},
        {{{"decryptionProfileUid", "damaged"}},
         {},
         "{category='item' error='encryption' errorText='Open this decryption profile and save it again.' ok=false "
         "profileError='Open this decryption profile and save it again.'}",
         "{}",
         "null"},
        {{{"decryptionProfileUid", "missing"}},
         {},
         "{category='item' error='encryption' errorText='Choose one encryption key type.' ok=false profileError='There "
         "is no such profile.'}",
         "{}",
         "'There is no such profile.'"},
        {{{"decryptionProfileUid", "silent"}},
         {},
         "{category='item' error='encryption' errorText='Choose one encryption key type.' ok=false}",
         "{}",
         "same"},
    };

    dsd_qt::AppPrefs app;
    const QString extras_before = app.extraArgs();
    Profiles profiles;
    dsd_qt::SessionArgsBuilder builder(&app);
    builder.setDecryptionProfiles(&profiles);
    std::size_t row = 0;
    for (const auto& known : kRows) {
        app.setExtraArgs(known.extras);
        const QVariantMap system = changed(sound_system("usb"), known.fields);
        const QVariantMap build = builder.build(system);
        const QVariantMap preflight = builder.preflightError(system);
        const QString saved_row = builder.savedRowError(system);
        const bool same = preflight.value("message") == build.value("errorText")
                          && preflight.value("code") == build.value("error")
                          && preflight.value("category") == build.value("category")
                          && preflight.value("bandwidthChoices") == build.value("bandwidthChoices");
        expect_text("builds", row, spelled(build), known.build);
        expect_text("preflights", row, same && preflight.size() > 2 ? QStringLiteral("same") : spelled(preflight),
                    known.preflight);
        expect_text("saved rows", row,
                    !saved_row.isEmpty() && saved_row == build.value("errorText") ? QStringLiteral("same")
                                                                                  : spelled(saved_row),
                    known.saved_row);
        ++row;
    }
    app.setExtraArgs(QStringLiteral("-F x"));
    dsd_qt::use_computer_words(true);
    expect_text("builds on a computer", 0,
                builder.build(sound_system("usb")).value("errorText").toString().section(QLatin1Char('.'), 1),
                " Edit them, then click Retry.");
    dsd_qt::use_computer_words(false);
    app.setExtraArgs(extras_before);
}

/* A --profile needs a settings file, which DSD_NEO_CONFIG can name. The one of a session that runs is not the next
   start's, and an empty one is none. */
void
test_config_from_environment(void) {
    const auto gives = [](const char* host, const char* session) {
        (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", host);
        if (session != nullptr) {
            (void)dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_CONFIG", session);
        }
        const SessionArgPrefs prefs = settings("--profile night", "");
        const bool start = start_answer(sound_system("usb"), prefs).error == SessionArgsError::None;
        const bool scan =
            !dsd_qt::session_args_scan_build(with_endpoint("usb"), "155.5", "/a.csv", prefs, nullptr).isEmpty();
        const bool sound = dsd_qt::session_args_argv_sound({"--profile", "night"});
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr);
        return QStringLiteral("start %1, scan %2, argv %3").arg(start).arg(scan).arg(sound);
    };
    expect_text("no settings file", 0, gives(nullptr, nullptr), "start 0, scan 0, argv 0");
    expect_text("the host's settings file", 0, gives("d.ini", nullptr), "start 1, scan 1, argv 1");
    expect_text("an empty name", 0, gives("", nullptr), "start 0, scan 0, argv 0");
    expect_text("the running session's alone", 0, gives(nullptr, "e.ini"), "start 0, scan 0, argv 0");
    expect_text("both", 0, gives("d.ini", "e.ini"), "start 1, scan 1, argv 1");
}

/* ---- Every UTF-16 code unit ---- */

/* The code units that @p taken takes, as ranges. */
template <typename Taken>
QString
units(Taken taken) {
    QStringList ranges;
    int first = -1;
    for (int unit = 0; unit <= 0x10000; ++unit) {
        const bool now = unit <= 0xFFFF && taken(QChar(static_cast<char16_t>(unit)));
        if (now && first < 0) {
            first = unit;
        } else if (!now && first >= 0) {
            const QString from = QString::number(first, 16);
            ranges << (first == unit - 1 ? from : from + QLatin1Char('-') + QString::number(unit - 1, 16));
            first = -1;
        }
    }
    return ranges.join(QLatin1Char(' '));
}

void
test_every_code_unit(void) {
    using dsd_qt::session_args_key_hex_normalize;
    using dsd_qt::session_args_key_valid;
    const QString nine = QStringLiteral("123456789");
    expect_text("units", 0, units([&nine](QChar c) { return session_args_key_valid("hex", nine + c); }),
                "30-39 41-46 61-66");
    expect_text("units", 1, units([&nine](QChar c) { return session_args_key_valid("hex", nine.left(8) + c); }),
                "fb00");
    expect_text("units", 2, units([](QChar c) { return session_args_key_hex_normalize(c).isEmpty(); }),
                "9-d 20 2d 3a 85 a0 1680 2000-200a 2028-2029 202f 205f 3000");
    expect_text("units", 3, units([](QChar c) { return session_args_key_valid("basic", QLatin1Char('1') + c); }),
                "9-d 20 30-39 85 a0 1680 2000-200a 2028-2029 202f 205f 3000");
    expect_text("units", 4, units([](QChar c) { return dsd_qt::is_iq_capture_name("a.iq.j" + QString(c) + "on"); }),
                "53 73 17f");
    expect_text("units", 5, units([](QChar c) { return dsd_qt::is_iq_capture_name("a.i" + QString(c)); }), "51 71");
    expect_text(
        "units", 6, units([](QChar c) {
            return dsd_qt::app_receiver_endpoint_error(QLatin1Char('a') + QString(c) + QLatin1Char('b'), 5).isEmpty();
        }),
        "2d-2e 30-39 41-5a 5f 61-7a");
    expect_text("units", 7, units([](QChar c) {
                    return dsd_qt::app_receiver_endpoint_error(QLatin1Char('a') + QString(c), 5).isEmpty();
                }),
                "9-d 20 2d-2e 30-39 41-5a 5f 61-7a 85 a0 1680 2000-200a 2028-2029 202f 205f 3000");
    expect_text("units", 8, units([](QChar c) {
                    return dsd_qt::app_receiver_airspy_serial_valid(QStringLiteral("0123456789ABCDE") + c);
                }),
                "30-39 41-46 61-66");
    expect_text("units", 9, units([](QChar c) {
                    return dsd_qt::app_receiver_rtl_serial_valid(QLatin1Char('a') + QString(c) + QLatin1Char('b'));
                }),
                "20-21 23-39 3b-7e d800-dfff");
    expect_text("units", 10, units([](QChar c) { return dsd_qt::app_receiver_rtl_serial_valid(c); }), "21 23-39 3b-7e");
    expect_text("units", 11,
                units([](QChar c) { return dsd_qt::app_squelch_default_valid(QStringLiteral("auto+1") + c); }),
                "30-39");
    expect_text("units", 12, units([](QChar c) { return dsd_qt::radio_squelch_valid(QStringLiteral("auto+1") + c); }),
                "30-39");
    expect_text("units", 13, units([](QChar c) { return dsd_qt::decode_mode_for_flag(QStringLiteral("-f") + c) >= 0; }),
                "31-32 41 4d 54 61 64 69 6d-6e 73-74 78-7a");
    expect_text("units", 14, units([](QChar c) { return dsd_qt::session_args_freq_valid(QStringLiteral("15") + c); }),
                "9-d 20 2e 30-39 85 a0 1680 2000-200a 2028-2029 202f 205f 3000");
    expect_text("units", 15, units([](QChar c) { return dsd_qt::session_args_scan_hold_id_valid(c); }),
                "20-7e a0-d7ff e000-ffff");
    /* Each side of an option: the blanks that part two words, and the letters after which nothing is read. */
    expect_text("units", 16, units([](QChar c) {
                    return dsd_qt::session_args_recording_extra_error(QStringLiteral("-F") + c + QStringLiteral("-7"),
                                                                      false)
                           != SessionArgsError::None;
                }),
                "9-d 20 37");
}

/* ---- Airspy settings ---- */

void
test_airspy_settings(void) {
    const auto error = [](const QVariantMap& airspy) { return dsd_qt::app_receiver_airspy_error(airspy).left(9); };
    static const char* const kValues[] = {
        "",   "0",  "1",       "5",        "14",   "15",   "16",        "21",
        "22", "-3", "2500000", "10000001", "auto", "true", "Linearity", "0123456789abcdef"};
    static const char* const kExpected[] = {
        "serial: 0 1 5 14 15 16 21 22 -3 2500000 10000001 auto true Linearity",
        "sample_rate: '' 1 5 14 15 16 21 22 -3 10000001 true Linearity 0123456789abcdef",
        "gain_mode: '' 0 1 5 14 15 16 21 22 -3 2500000 10000001 auto true 0123456789abcdef",
        "sensitivity_gain: '' 22 -3 2500000 10000001 auto true Linearity 0123456789abcdef",
        "linearity_gain: '' 22 -3 2500000 10000001 auto true Linearity 0123456789abcdef",
        "lna_gain: '' 16 21 22 -3 2500000 10000001 auto true Linearity 0123456789abcdef",
        "mixer_gain: '' 16 21 22 -3 2500000 10000001 auto true Linearity 0123456789abcdef",
        "vga_gain: '' 16 21 22 -3 2500000 10000001 auto true Linearity 0123456789abcdef",
        "lna_agc: '' 5 14 15 16 21 22 -3 2500000 10000001 auto Linearity 0123456789abcdef",
        "mixer_agc: '' 5 14 15 16 21 22 -3 2500000 10000001 auto Linearity 0123456789abcdef",
        "bias_tee: '' 5 14 15 16 21 22 -3 2500000 10000001 auto Linearity 0123456789abcdef"};
    const QStringList& keys = dsd_qt::app_receiver_airspy_keys();
    for (qsizetype i = 0; i < keys.size(); ++i) {
        QStringList refused;
        for (const char* value : kValues) {
            if (!error({{keys.at(i), value}}).isEmpty()) {
                refused << (*value == '\0' ? QStringLiteral("''") : QString::fromLatin1(value));
            }
        }
        expect_text("refused Airspy settings", static_cast<std::size_t>(i),
                    keys.at(i) + QStringLiteral(": ") + refused.join(QLatin1Char(' ')), kExpected[i]);
    }
    expect_text("Airspy settings together", 0, error({{"serial", "0123"}, {"sample_rate", "1"}}), "Enter an ");
    expect_text("Airspy settings together", 1, error({{"serial", 5}}), "Enter an ");
    expect_text("Airspy settings together", 2, error({{"other", "x"}}), "");
    expect_text("Airspy defaults", 0, spelled(dsd_qt::app_receiver_airspy_defaults()),
                "{bias_tee='0' gain_mode='sensitivity' linearity_gain='10' lna_agc='0' lna_gain='1' mixer_agc='0' "
                "mixer_gain='5' sample_rate='0' sensitivity_gain='10' vga_gain='5'}");
    expect_text("an Airspy's range", 0,
                units([](QChar c) { return dsd_qt::app_receiver_airspy_tunes(c.unicode() * 30000U); }), "320-dd5a");
    expect_text(
        "an Airspy's range", 1, dsd_qt::app_receiver_airspy_range_text("%1%2"),
        "%1%2 is outside the 24 to 1700 MHz an Airspy tunes. Choose another receiver, or a frequency in that range.");
}

/* ---- The rest of the sentences and names ---- */

void
test_other_sentences(void) {
    const SessionArgPrefs prefs;
    const auto conflict = [](const char* flag, const char* extras, const char* app) {
        return spelled(dsd_qt::session_args_receiver_option_conflict({{"decodeFlag", flag}, {"extraArgs", extras}},
                                                                     "usb", settings(app, "")));
    };
    expect_text("receiver conflicts", 0, conflict("-ft", "-c 5", "-F"), "{}");
    expect_text(
        "receiver conflicts", 1, conflict("-ft -i a", "-i b", "-i c"),
        "{field='decodeFlag' message='This site's decode options choose the receiver. Edit the site to change it.'}");
    expect_text(
        "receiver conflicts", 2, conflict("-ft", "-i b", "-i c"),
        "{field='extraArgs' message='This site's extra options choose the receiver. Edit the site to change it.'}");
    expect_text("receiver conflicts", 3, conflict("-ft", "-F", "-i c"),
                "{field='appExtraArgs' message='The extra options in Settings choose the receiver. Remove them there "
                "to change it here.'}");
    expect_text(
        "receiver conflicts", 4, conflict("-ft", "-f", "U"),
        "{field='extraArgs' message='This site's extra options choose the receiver. Edit the site to change it.'}");
    const auto route = [](const QVariantMap& fields, const char* app) {
        return dsd_qt::session_args_capture_route_error(changed(sound_system("usb"), fields), settings(app, ""));
    };
    expect_text("capture routes", 0, route({{"sourceType", "udp"}, {"extraArgs", "-F"}}, "-F"),
                "Record I/Q needs a system on an RTL-SDR, rtl_tcp or Airspy receiver.");
    expect_text("capture routes", 1, route({{"extraArgs", "-F"}, {"decodeFlag", "-fx"}}, "-F"),
                "To record I/Q, clear this system's Extra decoder arguments (Edit, then Advanced).");
    expect_text("capture routes", 2, route({{"decodeFlag", "-fx"}}, "-F"),
                "To record I/Q, clear the Extra decoder arguments in Settings.");
    expect_text("capture routes", 3, route({{"decodeFlag", "-fx"}}, ""),
                "To record I/Q, choose one of the decode modes for this system (Edit, then Decode).");
    expect_text("capture routes", 4, dsd_qt::session_args_recording_decode_flags().join(QLatin1Char(' ')),
                " -ft -mq -fs -fi -fn -fm -fd -fy -fz -fT -fA -fM");
    expect_text("endpoints", 0, dsd_qt::app_receiver_endpoint_error("a b", "x"), "Enter a host name or IPv4 address.");
    expect_text("endpoints", 1, dsd_qt::app_receiver_endpoint_error("a", "x"), "Enter a port from 1 to 65535.");
    expect_text("Airspy errors", 0, dsd_qt::app_receiver_airspy_error({{"sample_rate", "x"}}),
                "Check the Airspy settings.");
    expect_text("Airspy errors", 1, dsd_qt::app_receiver_airspy_error({{"serial", "x"}}),
                "Enter an Airspy serial of 16 hexadecimal digits, or leave it empty for any Airspy.");
    /* Two that a start always has a closer one for. */
    expect_text("general sentences", 0, dsd_qt::session_args_error_text(SessionArgsError::FixedStreamInput),
                "A saved system can't start an I/Q stream or IF audio input. Run dsd-neo from the command line, or "
                "remove that input from the system.");
    expect_text("general sentences", 1, dsd_qt::session_args_error_text(SessionArgsError::ExtraStructure),
                "The decoder refuses these arguments as written: an option where a value belongs, an unknown option, "
                "or a word that is no option. Correct the extra decoder arguments.");
    /* The code of each refusal, in the order of the enum. */
    QStringList codes;
    for (int value = 1; value <= static_cast<int>(dsd_qt::SessionArgsErrorLast); ++value) {
        codes << dsd_qt::session_args_error_code(static_cast<SessionArgsError>(value));
    }
    expect_text(
        "codes", 0, codes.join(QLatin1Char(' ')),
        "frequency ppm hangtime encryption encryption encryption encryption encryption encryption encryption "
        "encryption encryption unsafe-option am-needs-radio am-bandwidth tetra-needs-iq recording-missing "
        "call-recording-option window-option call-recording-static-wav call-recording-option tetra-rate "
        "fixed-stream-input extra-incomplete rtl-serial source endpoint airspy-serial airspy-settings receiver-damaged "
        "receiver-option receiver-option receiver-option receiver-args receiver-args receiver-args airspy-frequency "
        "encryption extra-structure encryption iq-capture-option iq-capture-file iq-capture-request host-option "
        "settings-unread");
}

/* ---- Many starts, by a checksum ---- */

/* @p answers by their checksum, for more of them than a table can show. When it differs and the change is meant, run this
   test with DSD_NEO_TEST_PRINT_ANSWERS set before and after the change, and compare what it prints. */
void
check_answers(const char* table, const QStringList& answers, const char* checksum) {
    if (qEnvironmentVariableIsSet("DSD_NEO_TEST_PRINT_ANSWERS")) {
        for (const QString& answer : answers) {
            DSD_FPRINTF(stderr, "%s: %s\n", table, answer.toUtf8().constData());
        }
    }
    const QByteArray hash =
        QCryptographicHash::hash(answers.join(QLatin1Char('\n')).toUtf8(), QCryptographicHash::Sha256).toHex().left(16);
    expect_text(table, static_cast<std::size_t>(answers.size()), QString::fromLatin1(hash), checksum);
}

/* A start's arguments, or the code of its refusal with who mends it. The decoder's own words are not in it: they are the
   command line's to change. */
QString
brief_answer(const QVariantMap& system, const SessionArgPrefs& prefs) {
    SessionArgsError error = SessionArgsError::None;
    SessionArgsFault fault;
    const QStringList args = dsd_qt::session_args_build(system, prefs, &error, nullptr, &fault);
    const SessionArgsError early = dsd_qt::session_args_preflight_error(system, prefs);
    const QVariantMap started = dsd_qt::session_args_apply_app_receiver(system, prefs.appReceiver);
    return QStringList{error == SessionArgsError::None ? line_of(args) : dsd_qt::session_args_error_code(error),
                       dsd_qt::session_args_error_owner(error, started, prefs),
                       dsd_qt::session_args_field_name(fault.field), dsd_qt::session_args_error_code(early),
                       dsd_qt::session_args_error_owner(early, started, prefs)}
        .join(QLatin1Char('|'));
}

const char* const kSources[] = {"usb", "airspy", "rtltcp", "tcp", "udp", "file"};
const char* const kReceivers[] = {"", "receiver=usb", "receiver=airspy", "receiver=rtltcp"};

void
test_many_starts(void) {
    QStringList sources;
    QStringList inputs;
    QStringList modes;
    const QVariantMap wrong{{"host", "a b"}, {"rtlSerial", "a:b"}, {"freqMhz", "10"},
                            {"port", 0},     {"filePath", ""},     {"airspy", QVariantMap{{"serial", "5"}}}};
    for (const char* source : kSources) {
        const QVariantMap system = sound_system(source);
        for (const char* receiver : kReceivers) {
            const QByteArray more = QByteArray(receiver) + " auto-ppm relaxed-crc record unknown gap=750 folder=-calls";
            sources << brief_answer(system, settings({}, receiver))
                    << brief_answer(changed(system, every_field()), settings("--dmr-chan-overrides typed.csv", more))
                    << brief_answer(changed(system, {{"biasTee", true}, {"freqMhz", "1800"}}),
                                    settings("-F", receiver));
        }
        for (const char* option : {"-i b.wav", "-i", "--iq-replay a.iq", "-r a.mbe", "-fU", "-fT", "-fM", "-i a.iq",
                                   "-i pulse:a.iq", "-i ./ifaudio", "-i RTL:0:155M:a.iq"}) {
            inputs << brief_answer(changed(system, {{"extraArgs", option}}), settings({}, ""))
                   << brief_answer(changed(system, {{"decodeFlag", option}}), settings({}, ""))
                   << brief_answer(system, settings(option, ""))
                   << brief_answer(system, settings(option, "receiver=usb"))
                   << brief_answer(changed(changed(system, wrong), {{"extraArgs", option}}), settings({}, ""))
                   << brief_answer(changed(system, {{"extraArgs", option},
                                                    {"freqMhz", "x"},
                                                    {"airspy", QVariantMap{{"sample_rate", "1"}}}}),
                                   settings({}, ""));
        }
        for (const char* flag : {"-fT", "-fM"}) {
            for (const char* extras : {"", "-fs", "--am-bandwidth-hz 5000"}) {
                for (const int khz : {-1, 6, 36, 72}) {
                    modes << brief_answer(
                        changed(system, {{"extraArgs", extras}, {"decodeFlag", flag}, {"bandwidthKhz", khz}}),
                        settings({}, "khz=6"));
                }
                modes << brief_answer(
                    changed(system, {{"decodeFlag", flag}, {"radioSettings", QVariantMap{{"decodeFlag", flag}}}}),
                    settings(extras, ""));
            }
        }
    }
    check_answers("many starts: sources", sources, "08d669a0c9df9ed2");
    check_answers("many starts: inputs", inputs, "11245d6698857ee5");
    check_answers("many starts: decode modes", modes, "91dd847fe57d59aa");

    QStringList flags;
    for (const char* flag : {"-ft", " -ft\u00A0", ""}) {
        for (const char* confirmed : {"-ft", "-ft ", "", " "}) {
            const QVariantMap radio{{"decodeFlag", QString::fromUtf8(confirmed)}};
            flags << brief_answer(
                changed(sound_system("usb"), {{"decodeFlag", QString::fromUtf8(flag)}, {"radioSettings", radio}}),
                settings({}, ""));
        }
    }
    for (const char* path :
         {"a.bin", "a.RAW", "b.sym", "a.bin.wav", "tcp.iq", "a.iq", "iqtcp", "ifaudio.wav", "-a.wav"}) {
        for (const char* flag : {"-ft", "-fT"}) {
            const QVariantMap system = changed(sound_system("file"), {{"filePath", path}, {"decodeFlag", flag}});
            flags << brief_answer(system, settings({}, "")) << brief_answer(system, settings("--iq-replay b.iq", ""));
        }
    }
    check_answers("many starts: flags and files", flags, "3e30f5682c5d15d8");
}

/* The refusals again, but with the second row's fields where both set the same one, and who mends each refusal there is
   when it is one of these starts that had it. */
void
test_many_refusals(void) {
    const std::vector<RefusedStart>& rows = refused_starts();
    const RefusedStart sound{sound_system("usb"), {}, "", "", ""};
    QStringList pairs;
    QStringList owners;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        for (std::size_t j = i + 1; j < kOrderedStarts && j <= i + 12; ++j) {
            const RefusedStart both = with_fault(with_fault(sound, rows[i]), rows[j]);
            const QByteArray words = QByteArray(rows[i].words) + ' ' + rows[j].words;
            pairs << brief_answer(both.fields, settings(both.extras, words.constData()));
        }
        const RefusedStart one = with_fault(sound, rows[i]);
        QString line;
        for (int value = 0; value <= static_cast<int>(dsd_qt::SessionArgsErrorLast) + 1; ++value) {
            line += dsd_qt::session_args_error_owner(static_cast<SessionArgsError>(value), one.fields,
                                                     settings(one.extras, one.words))
                        .left(1)
                    + QLatin1Char('.');
        }
        owners << line;
    }
    check_answers("many refusals: pairs", pairs, "486a1faf3f7afd36");
    check_answers("many refusals: owners", owners, "8f1d5f08794e1ef7");
}

QString
brief_scan(const QVariantMap& list, const QString& extras, const QByteArray& words) {
    const QString answer = scan_answer(list, extras, words);
    const qsizetype reason = answer.indexOf(QLatin1String("refused: "));
    return answer.left(reason < 0 ? answer.size() : reason);
}

void
test_many_scans(void) {
    QStringList receivers;
    for (const char* source : kSources) {
        const QVariantMap list = with_endpoint(source);
        for (const char* receiver : kReceivers) {
            for (const char* tetra : {"", " tetra"}) {
                const QByteArray words = QByteArray(receiver) + tetra;
                for (const QVariant& khz :
                     {QVariant(), QVariant(-1), QVariant(0), QVariant("x"), QVariant(24), QVariant(65), QVariant(72)}) {
                    receivers << brief_scan(
                        changed(list, {{"bandwidthKhz", khz}, {"airspy", QVariantMap{{"lna_agc", "on"}}}}), "-F",
                        words);
                }
                receivers << brief_scan(changed(list, {{"appReceiver", true}, {"rtlSerial", "B2"}, {"biasTee", 5}}), {},
                                        words)
                          << brief_scan(changed(list, {{"biasTee", "x"}}), {}, words)
                          << brief_scan(list, "-r a", words);
            }
        }
    }
    check_answers("many scans: receivers", receivers, "045423365547d04a");

    QStringList extras;
    const QString mark(QChar(0xFEFF));
    for (const QString& text : {QStringLiteral("-F"),
                                QStringLiteral("--strict-crc"),
                                QStringLiteral("-c -F"),
                                QStringLiteral("-F -c 5"),
                                QStringLiteral("--squelch-analog-default auto+5"),
                                QStringLiteral("--scan-skip-silent-ms=500"),
                                QStringLiteral("-fU"),
                                QStringLiteral("-f U"),
                                QStringLiteral("--config"),
                                QStringLiteral("--airspy-serial 5"),
                                QStringLiteral("\u00A0"),
                                QStringLiteral("\u00A0-F"),
                                QStringLiteral("-F\u00A0"),
                                QStringLiteral("\u3000 -F"),
                                mark,
                                mark + QStringLiteral("-F"),
                                QStringLiteral("-c ") + mark,
                                QString(QChar(0xD800)),
                                QChar(0xD800) + QStringLiteral(" -F"),
                                QStringLiteral("-J a") + nul(),
                                QStringLiteral("-F\t\n-J  a ")}) {
        extras << brief_scan(with_endpoint("usb"), text, "relaxed-crc")
               << brief_scan(with_endpoint("airspy"), text, "receiver=usb")
               << brief_scan(with_endpoint("usb"), text, "unchecked");
    }
    for (const char* field : {"gainDb", "bandwidthKhz", "biasTee", "defaultDwellMs", "defaultHoldMs"}) {
        for (const char* text : {"-1", "-2", "0", "49", "50", "1", "2", " 5 ", "5.0", "2147483647", "2147483648"}) {
            extras << brief_scan(changed(with_endpoint("usb"), {{field, text}}), {}, "");
        }
    }
    check_answers("many scans: options and numbers", extras, "f5c8304bdb655f64");
}

/* The bandwidths the window shows and refuses, for the app's own of 6, 48 and 72 kHz. */
void
test_many_bandwidths(void) {
    dsd_qt::AppPrefs app;
    const dsd_qt::SessionArgsBuilder builder(&app);
    const int before = app.bandwidthKhz();
    QStringList answers;
    for (const int app_khz : {6, 48, 72}) {
        app.setBandwidthKhz(app_khz);
        for (const char* source : kSources) {
            for (const char* flag : {"", "-ft", "-f T", "-fTx", "-fT -fs", "-fs -fT", "-FfT", "-- -fT", "--bogus -fT",
                                     "x -fT", "-c -fT", "--api-token -fT", "-fT -f", "\u00A0-fT"}) {
                const QString text = QString::fromUtf8(flag);
                for (const int khz : {-1, 0, 6, 25, 36, 48, 72, 100}) {
                    answers << QString::number(builder.effectiveBandwidthKhz(text, source, khz))
                                   + (builder.tetraRateError(text, source, khz).isNull() ? "" : " no TETRA")
                                   + (builder.amBandwidthError(source, khz).isNull() ? "" : " no AM");
                }
            }
        }
    }
    app.setBandwidthKhz(before);
    check_answers("many bandwidths", answers, "6db850de48171abb");
    QStringList widths;
    for (const char* source : kSources) {
        for (int khz = -2; khz <= 200; ++khz) {
            for (const int width_hz : {0, 1, 5000, 6000, 8333, 12500, 15000, 25000, 200000}) {
                for (const int kind : {DSD_ANALOG_DEMOD_AM, DSD_ANALOG_DEMOD_FM}) {
                    widths << (dsd_qt::session_args_analog_width_fits(source, khz, kind, width_hz, nullptr) ? "1"
                                                                                                            : "0");
                }
            }
            widths << QString::number(dsd_qt::session_args_dsp_bandwidth_khz(source, khz))
                   << QString::number(dsd_qt::session_args_tetra_runs_on(source, khz) ? 1 : 0);
        }
    }
    check_answers("many widths", widths, "b2ee7b22e2ce9499");
}

/* A value of each type that a record can hold, and texts that are numbers or yes or no to one rule and not to another. A
   number below one half is not here: whether that is a yes depends on the version of Qt (UI_QT_SESSION_INPUT has it). */
QVariantList
typed_values(void) {
    return {QVariant(),
            QVariant::fromMetaType(QMetaType::fromType<std::nullptr_t>()),
            true,
            false,
            0,
            2,
            -1,
            70000,
            QVariant::fromValue(static_cast<short>(1234)),
            4294967297LL,
            1.5,
            1234.0,
            1234.0000001,
            "",
            "1",
            " 001234 ",
            "+5",
            "1e3",
            "airspy",
            QByteArray("1234"),
            QByteArray("0123456789ABCDEF"),
            QByteArray("rtltcp"),
            QStringList{"1"},
            QVariantList{1, "b"},
            QVariantMap{},
            QVariantMap{{"serial", 5}, {"other", 1}},
            QVariant::fromValue(QVariantHash{{"decodeFlag", "-fs"}, {"modulation", 1}})};
}

/* A text, with half of a pair in it written out: as UTF-8 one half is as good as the other. */
QString
whole(const QString& text) {
    QString out;
    for (const QChar unit : text) {
        out += unit.isSurrogate() ? QStringLiteral("<%1>").arg(unsigned{unit.unicode()}, 4, 16) : QString(unit);
    }
    return out;
}

void
test_many_joins(void) {
    QStringList answers;
    SessionArgPrefs prefs;
    const auto join = [&answers, &prefs](const QVariantMap& one, const QVariantMap& two) {
        answers << dsd_qt::session_args_scan_join_conflict(one, two, prefs) + QLatin1Char('|')
                       + dsd_qt::session_args_scan_join_conflict(one, two, prefs, true);
    };
    const QVariantMap base = with_endpoint("usb");
    const QList<QVariantMap> changes{{{"rtlSerial", "A1"}},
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
    for (qsizetype i = 0; i < changes.size(); ++i) {
        for (qsizetype j = i; j < changes.size(); ++j) {
            join(base, changed(changed(base, changes.at(i)), changes.at(j)));
            join(changed(base, changes.at(i)), changed(base, changes.at(j)));
        }
    }
    const QVariantMap stored{{"gainDb", 5}, {"ppm", "x"},       {"bandwidthKhz", 24}, {"biasTee", 1},
                             {"host", "5"}, {"rtlSerial", "5"}, {"port", "5"},        {"filePath", "5"}};
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "soapy", "usb|A1"}) {
        const QVariantMap list = with_endpoint(source);
        for (auto it = stored.cbegin(); it != stored.cend(); ++it) {
            join(list, changed(list, {{it.key(), *it}}));
        }
        for (const char* other : kSources) {
            join(changed(list, stored), with_endpoint(other));
        }
    }
    const auto airspy = [](const QString& key, const QVariant& value) {
        return QVariantMap{{"sourceType", "airspy"}, {"airspy", QVariantMap{{key, value}}}};
    };
    for (const QString& key : dsd_qt::app_receiver_airspy_keys()) {
        for (const char* value : {"", "0", "1", "5", "auto", "Sensitivity", "MANUAL", "0123456789abcdef"}) {
            join(airspy("other", 1), airspy(key, value));
            join(airspy(key, value), airspy(key, QString::fromUtf8(value).toUpper()));
        }
        for (const QVariant& value : typed_values()) {
            join(airspy("other", 1), airspy(key, value));
        }
    }
    const QString half(QChar(0xD801));
    const QString low(QChar(0xDC28));
    const QStringList names{QStringLiteral("\u00C9"),
                            QStringLiteral("\u00E9"),
                            QStringLiteral("\u0130"),
                            half,
                            half + 'a',
                            half + 'A',
                            half + low,
                            QStringLiteral("I"),
                            QStringLiteral("\u00A0i")};
    for (const QString& one : names) {
        for (const QString& two : names) {
            join(airspy("gain_mode", one), airspy("gain_mode", two));
            join(airspy("serial", one), airspy("serial", two));
            join(changed(with_endpoint("tcp"), {{"host", one}}), changed(with_endpoint("tcp"), {{"host", two}}));
        }
    }
    /* One file by several names, and files that are not. In a folder of their own: from "/", "a.csv" is "/a.csv". */
    const QString folder_before = QDir::currentPath();
    const QTemporaryDir folder;
    expect_text("the folder for the paths", 0, QString::number(QDir::setCurrent(folder.path()) ? 1 : 0), "1");
    const QStringList paths{"",      "a.csv",  "./a.csv",     "b/../a.csv", QDir::currentPath() + "/a.csv",
                            "A.csv", "/a.csv", "/b/../a.csv", "a.csv/",     " a.csv",
                            half};
    for (const QString& one : paths) {
        for (const QString& two : paths) {
            join(changed(base, {{"groupCsvPath", one}}), changed(base, {{"groupCsvPath", two}}));
            join(changed(base, {{"srcCsvPath", one}}), changed(base, {{"srcCsvPath", two}}));
        }
    }
    (void)QDir::setCurrent(folder_before);
    /* The app's settings fill what a list leaves open, and each type of value is read. */
    prefs = settings({}, "gain=31 ppm=3 khz=24 bias-tee");
    for (const char* ppm : {"+3", "03", "3.0", "-3", "+", "x", " 3 ", "99999999999"}) {
        join(base, changed(base, {{"ppm", ppm}}));
    }
    for (const char* key : {"sourceType", "gainDb", "ppm", "bandwidthKhz", "biasTee", "voiceOnly", "skipSilent",
                            "defaultDwellMs", "defaultHoldMs", "groupCsvPath", "srcCsvPath", "airspy"}) {
        for (const QVariant& value : typed_values()) {
            join(base, changed(base, {{key, value}}));
        }
    }
    for (const int ms : {-1, 0, 1, 1200, 3000}) {
        join(base, changed(base, {{"defaultDwellMs", ms}}));
        join(base, changed(base, {{"defaultHoldMs", ms}}));
    }
    check_answers("many joins", answers, "511a2561dd4ecd84");
}

void
test_many_holds(void) {
    QStringList answers;
    const auto hold = [&answers](const QStringList& args, const QString& id) {
        answers << QString::number(dsd_qt::session_args_scan_hold_id_valid(id) ? 1 : 0) + QLatin1Char(' ')
                       + whole(dsd_qt::session_args_with_scan_hold(args, id).join(QLatin1Char('|')));
    };
    const QStringList scan{"--frontend", "none", "--trunk-scan", "/a.csv", "--trunk-scan", "/b.csv", "-F"};
    for (const QStringList& args :
         {scan, QStringList{}, QStringList{"-F"}, QStringList{"--trunk-scan"}, QStringList{"--trunk-scan", "/a.csv"},
          QStringList{"--trunk-scan", "/a.csv", "--trunk-scan"}, QStringList{"--trunk-scan", "--trunk-scan"}}) {
        hold(args, "desk");
        hold(args, QString());
    }
    for (const QString& id : {QString(63, 'a'), QString(64, 'a'), QString(31, QChar(0x00E9)),
                              QString(32, QChar(0x00E9)), QString(63, 'a') + QChar(0xD800), QString(QChar(0xFEFF)),
                              QStringLiteral("--print-config"), QStringLiteral(" "), QStringLiteral("a\tb")}) {
        hold(scan, id);
    }
    /* Control characters end at U+009F. */
    for (unsigned value = 0; value <= 0x2FFU; ++value) {
        hold(scan, QString(QChar(static_cast<char16_t>(value))));
    }
    check_answers("many holds", answers, "09f7cc32921033aa");
}

void
test_many_fields(void) {
    QStringList identities;
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "soapy", "USB", ""}) {
        const auto identity = [&identities, source](const QString& key, const QVariant& value) {
            const QVariantMap map = changed(sound_system(source), {{key, value}});
            const QString text = value.toString();
            identities << whole(dsd_qt::receiver_identity(map))
                       << whole(dsd_qt::receiver_identity(source, text, 5, text, text, text));
        };
        for (const char* key : {"sourceType", "host", "port", "airspy", "rtlSerial", "filePath"}) {
            for (const QVariant& value : typed_values()) {
                identity(key, value);
            }
            /* Letters whose other case is another number of letters, or lies outside ASCII. */
            for (const char* text : {" Radio.Example ", "\u0130\u00C9\u212A", "\u00DFa\uFB00\u00E9"}) {
                identity(key, QString::fromUtf8(text));
            }
        }
        for (const QVariant& value : typed_values()) {
            identity("airspy", QVariantMap{{"serial", value}});
        }
        identity("airspy", QVariantMap{{"serial", QStringLiteral("\u0130\u00C9")}});
    }
    check_answers("many identities", identities, "ec716c953d013384");

    QStringList endpoints;
    for (const QString& host :
         {QString(), QStringLiteral(" "), QStringLiteral("radio-1.example"), QStringLiteral(" 192.0.2.1\u00A0"),
          QStringLiteral("192.0.2.1:1234"), QStringLiteral("a b"), QStringLiteral("a\n"), QStringLiteral("\u00E9"),
          QString(1023, 'a'), QString(1024, 'a')}) {
        for (const QVariant& port : typed_values()) {
            endpoints << dsd_qt::app_receiver_endpoint_error(host, port);
        }
    }
    check_answers("many endpoints", endpoints, "fee6dbbb1bdb2ffb");

    QStringList keys;
    QStringList values{"",      " ",  "0",       "255",        "256",       "32767",     "32768", "4294967296",
                       " 12 ",  "+5", "-5",      "1 2",        "007",       "12\n3",     "0x",    "0X0x12",
                       "00-00", "zz", "abcdefg", "0x12-34:56", "0 x 1 2 3", "ZZZZZZZZZZ"};
    values << QStringLiteral("\u066112") << QStringLiteral("\u00A01\u2003") << QStringLiteral("ab\uFB00cd")
           << QStringLiteral("12345678\uFB00") << QStringLiteral("\u00DF\u00DF\u00DF\u00DF\u00DF")
           << QString(QChar(0xD801)) + QLatin1Char(' ') + QChar(0xDC28) << QStringLiteral("AB") + QChar(0xD801)
           << QStringLiteral("0x") + QChar(0xDC28) << QStringLiteral("12") + nul();
    for (const int digits : {1, 4, 5, 6, 9, 10, 11, 16, 17, 31, 32, 33, 47, 48, 49, 63, 64, 65}) {
        values << QString(digits, 'a') << QString(digits, '0') << QStringLiteral("0x") + QString(digits, 'B')
               << QString(digits - 1, '0') + QLatin1Char('1') << QString(digits - 1, 'A') + QLatin1Char('g');
    }
    const dsd_qt::SessionArgsBuilder builder(nullptr);
    for (const char* type : {"", "basic", "hex", "rc4", "scrambler", "m17Scrambler", "m17Aes", "Hex", "aes"}) {
        for (const QString& value : values) {
            QString line = whole(dsd_qt::session_args_key_value_normalize(type, value)) + QLatin1Char('|')
                           + QString::number(dsd_qt::session_args_key_valid(type, value) ? 1 : 0);
            for (const char* protocol : {"p25", "nxdn", "dmr", "P25", ""}) {
                line += QLatin1Char('|') + dsd_qt::session_args_key_protocol_error(protocol, type, value);
            }
            for (const char* file : {"", "keys.csv"}) {
                for (const int force : {-1, 0, 2, 3}) {
                    line += QLatin1Char('|') + builder.keyError(type, value, file, force, "p25");
                }
            }
            keys << line;
        }
    }
    check_answers("many keys", keys, "69499e138b6ab795");

    QStringList records;
    const QVariantMap usb = sound_system("usb");
    const auto range = [](const QVariant& start, const QVariant& end) {
        return QVariantMap{{"enabled", true}, {"name", "Range %1 %2"}, {"startMHz", start}, {"endMHz", end}};
    };
    const auto ranges = [&records](const QVariantList& rows) {
        QString message = QString::fromLatin1(k_before);
        const SessionArgsError error = dsd_qt::session_args_airspy_ranges_error(rows, &message);
        records << dsd_qt::session_args_error_code(error) + QLatin1Char('|') + message;
    };
    const auto channels = [&records](const QVariant& given) {
        records << QString::fromUtf8(dsd_qt::session_args_dmr_channels_csv({{"dmrChannels", given}}));
    };
    const auto part = [&records, &usb](const QString& key, const QVariant& value) {
        const QVariantMap system = changed(usb, {{key, value}});
        records << dsd_qt::session_args_capture_route_error(system, settings({}, "")) + QLatin1Char('|')
                       + QString::number(dsd_session::profile_compatible(
                                             dsd_qt::system_input(changed(system, {{"decryptionProtocol", "p25"}})))
                                             ? 1
                                             : 0);
    };
    for (const double mhz : {-1.0, 0.0, 4e-7, 1e-6, 1.5e-6, 10.0, 23.9999994, 23.9999995, 24.0, 155.1234565, 1700.0,
                             1700.0000004, 1700.0000005, 4294.967295, 4294.9672951, 1e300}) {
        ranges({range(mhz, 100)});
        ranges({range("100", mhz)});
    }
    ranges({});
    channels(QVariantList{QVariantMap{{"lpcn", 40}, {"hz", 451137500}}, QVariantMap{{"lpcn", 3}, {"hz", 4294967295LL}},
                          QVariantMap{{"lpcn", 40}, {"hz", 1}}});
    for (const QVariant& value : typed_values()) {
        ranges({range(value, 100)});
        ranges({value, range(100, 1)});
        for (const char* key : {"enabled", "name"}) {
            ranges({changed(range(1, 2), {{key, value}}), range(3, 4)});
        }
        channels(value);
        channels(QVariantList{QVariantMap{{"lpcn", 7}, {"hz", value}}, QVariantMap{{"lpcn", value}, {"hz", 0}}});
        for (const char* key : {"sourceType", "decodeFlag", "extraArgs", "decryptionLegacy"}) {
            part(key, value);
        }
        for (const char* key : {"decodeFlag", "modulation", "squelch", "other"}) {
            const QVariantMap radio{{key, value}};
            QStringList args{"before"};
            dsd_qt::radio_settings_append(args, radio);
            records << QString::number(dsd_qt::radio_settings_valid(radio) ? 1 : 0) + args.join(QLatin1Char('|'));
        }
        records << QString::number(dsd_qt::radio_settings_valid(value) ? 1 : 0);
        /* Every field of a start. */
        for (const char* key : {"sourceType",
                                "freqMhz",
                                "ppm",
                                "gainDb",
                                "bandwidthKhz",
                                "biasTee",
                                "hangtime",
                                "trunking",
                                "encLockout",
                                "tgPriority",
                                "chanCsvPath",
                                "groupCsvPath",
                                "keyCsvPath",
                                "keyCsvHex",
                                "encKeyType",
                                "encForceKey",
                                "extraArgs",
                                "dmrTgKeyClear",
                                "decryptionProtocol",
                                "decryptionLegacy",
                                "decryptionForce",
                                "decryptionClearKeys",
                                "decryptionVendorArgs",
                                "appReceiver",
                                "name",
                                "dmrChannels",
                                "signalSearch",
                                "searchRanges"}) {
            records << whole(brief_answer(changed(usb, {{key, value}}), settings({}, "")));
        }
        /* Every field of a scan. */
        for (const char* key :
             {"sourceType", "gainDb", "ppm", "bandwidthKhz", "biasTee", "defaultDwellMs", "defaultHoldMs", "voiceOnly",
              "skipSilent", "groupCsvPath", "srcCsvPath", "airspy", "rtlSerial", "appReceiver"}) {
            records << whole(brief_scan(changed(with_endpoint("usb"), {{key, value}}), {}, ""));
        }
    }
    check_answers("many records", records, "a29f46e58d37b4ec");

    /* A fault's sentence for each field, on a phone and on a computer. */
    QStringList sentences;
    for (const bool computer : {false, true}) {
        dsd_qt::use_computer_words(computer);
        for (int value = 0; value <= static_cast<int>(SessionArgsField::Item) + 1; ++value) {
            const auto field = static_cast<SessionArgsField>(value);
            sentences << dsd_qt::session_args_field_name(field);
            for (const char* name : {"", "Site %1"}) {
                for (const char* detail : {"", "-c needs a value %1"}) {
                    for (const bool instruction : {false, true}) {
                        sentences << dsd_qt::session_args_structure_text({field, QString::fromLatin1(detail)},
                                                                         QString::fromLatin1(name), instruction);
                    }
                }
            }
        }
        for (int value = 0; value <= static_cast<int>(dsd_qt::SessionArgsErrorLast) + 1; ++value) {
            sentences << dsd_qt::session_args_error_text(static_cast<SessionArgsError>(value));
        }
    }
    dsd_qt::use_computer_words(false);
    check_answers("many sentences", sentences, "0bb66472a761d3bd");
}

/* What the builder makes of the app's settings: each away from its default, with and without an app receiver, and with
   the systems whose own fields are refused. */
void
test_many_builds(void) {
    dsd_qt::AppPrefs app;
    Profiles profiles;
    dsd_qt::SessionArgsBuilder builder(&app);
    builder.setDecryptionProfiles(&profiles);
    const int gain = app.gainDb();
    const int ppm = app.ppm();
    const bool bias_tee = app.biasTee();
    const double hangtime = app.hangtimeSec();
    const QString extras_before = app.extraArgs();
    const QVariantMap receiver_before = app.appReceiver();
    app.setGainDb(20);
    app.setPpm(3);
    app.setBiasTee(true);
    app.setHangtimeSec(3.5);
    QList<QVariantMap> systems{sound_system("file"), sound_system("usb")};
    for (const char* profile : {"other protocol", "damaged", "missing", "silent"}) {
        systems << changed(sound_system("usb"), {{"decryptionProfileUid", profile}});
    }
    const RefusedStart sound{sound_system("usb"), {}, "", "", ""};
    for (const RefusedStart& row : refused_starts()) {
        systems << with_fault(sound, row).fields;
    }
    const auto brief = [](QVariantMap answer) {
        /* The decoder's own words are the command line's to change. */
        if (!answer.value("detail").toString().isEmpty()) {
            for (const char* key : {"detail", "errorText", "shortText"}) {
                answer.remove(key);
            }
        }
        answer.insert("args", answer.value("args").toStringList().join(QLatin1Char('|')));
        return whole(spelled(answer));
    };
    QStringList answers;
    for (const char* kind : {"", "airspy"}) {
        (void)app.setAppReceiver(
            {{"kind", kind}, {"airspy", QVariantMap{{"gain_mode", "Manual"}, {"bias_tee", "on"}}}});
        for (const char* extras : {"", "-N", "--bogus", "-i ifaudio", "-i a.iq", "-F"}) {
            app.setExtraArgs(extras);
            for (qsizetype i = 0; i < (*extras == '\0' ? systems.size() : 6); ++i) {
                answers << brief(builder.build(systems.at(i))) << brief(builder.preflightError(systems.at(i)));
                /* Its text is the build's unless the decoder's words are in it. */
                answers << QString::number(builder.savedRowError(systems.at(i)).isNull() ? 1 : 0);
            }
        }
    }
    app.setGainDb(gain);
    app.setPpm(ppm);
    app.setBiasTee(bias_tee);
    app.setHangtimeSec(hangtime);
    app.setExtraArgs(extras_before);
    (void)app.setAppReceiver(receiver_before);
    check_answers("many builds", answers, "b5326a363cbb45d6");
}

} // namespace

int
session_args_known_tests(void) {
    test_refused_starts();
    test_sound_starts();
    test_scans();
    test_joined_lists();
    test_preflight_and_receivers();
    test_receiver_maps();
    test_nothing_is_null();
    test_builder_answers();
    test_config_from_environment();
    test_every_code_unit();
    test_airspy_settings();
    test_other_sentences();
    test_many_starts();
    test_many_refusals();
    test_many_scans();
    test_many_bandwidths();
    test_many_joins();
    test_many_holds();
    test_many_fields();
    test_many_builds();
    return g_failures;
}
