// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Holds the session plan's rules, as session_args_bridge.cpp gives them to the window, to the ones a start uses.
 *
 * Each input goes to a function of dsd_qt and to its namesake in dsd_qt::next, and the whole results are compared.
 * Nothing here says what a result should be. First come the cases a rule is known to turn on, then every UTF-16 code
 * unit, then random ones.
 */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QHash>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QVariantHash>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <map>
#include <string>
#include <utility>

#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>

#include "../test_support/qt_test_paths.h"
#include "app_prefs.h"
#include "app_receiver.h"
#include "app_squelch_default.h"
#include "decode_mode_flag.h"
#include "iq_capture_name.h"
#include "radio_settings.h"
#include "session_args.h"
#include "session_args_next.h"
#include "session_input_qt.h"
#include "site_groups.h"

namespace {

namespace live = dsd_qt;
namespace next = dsd_qt::next;
using dsd_session::MessageId;
using dsd_session::SessionArgsError;

/* What is being compared, for a failure. */
QString g_subject;
/* The answers each yes or no rule has given: 1 for yes, 2 for no. */
std::map<std::string, int> g_answers;
/* Every sentence a rule has given. The table of the refusals' own sentences is no rule. */
QSet<QString> g_sentences;

/* @p text with each character that does not print as its number. */
QString
printable(const QString& text) {
    QString out;
    for (const QChar c : text) {
        out += c.unicode() >= 0x20 && c.unicode() < 0x7F
                   ? QString(c)
                   : QStringLiteral("<%1>").arg(static_cast<int>(c.unicode()), 4, 16, QLatin1Char('0'));
    }
    return out;
}

void
expect(bool condition, int line) {
    if (!condition) {
        DSD_FPRINTF(stderr, "session rules differ at line %d: %s\n", line, printable(g_subject).toLatin1().constData());
        std::abort();
    }
}

#define check(condition) expect(!!(condition), __LINE__)

void
same_answer(const char* rule, bool current, bool candidate) {
    if (current != candidate) {
        g_subject += QStringLiteral(" / ") + QLatin1String(rule);
    }
    check(current == candidate);
    g_answers[rule] |= current ? 1 : 2;
}

void
same_sentence(const QString& current, const QString& candidate) {
    check(current == candidate);
    if (!current.isEmpty()) {
        g_sentences.insert(current);
    }
}

void
same_refusal(SessionArgsError current, SessionArgsError candidate) {
    check(current == candidate);
    same_sentence(live::session_args_error_text(current), next::session_args_error_text(candidate));
}

void
same_map(const QVariantMap& current, const QVariantMap& candidate) {
    check(current.keys() == candidate.keys());
    for (auto it = current.cbegin(); it != current.cend(); ++it) {
        check(it->typeId() == candidate.value(it.key()).typeId() && *it == candidate.value(it.key()));
    }
}

/* ---- One input for each rule that takes it ---- */

void
compare_serials(const QString& serial) {
    g_subject = QStringLiteral("serial ") + serial;
    same_answer("RTL serial", live::app_receiver_rtl_serial_valid(serial), next::app_receiver_rtl_serial_valid(serial));
    same_answer("Airspy serial", live::app_receiver_airspy_serial_valid(serial),
                next::app_receiver_airspy_serial_valid(serial));
}

void
compare_endpoint(const QString& host, const QVariant& port) {
    g_subject = QStringLiteral("endpoint ") + host + QLatin1Char(' ') + port.toString();
    same_sentence(live::app_receiver_endpoint_error(host, port), next::app_receiver_endpoint_error(host, port));
}

void
compare_airspy(const QVariantMap& airspy) {
    g_subject = QStringLiteral("Airspy");
    for (auto it = airspy.cbegin(); it != airspy.cend(); ++it) {
        g_subject += QLatin1Char(' ') + it.key() + QLatin1Char('=') + it.value().toString();
        check(live::app_receiver_airspy_value(it.key(), it.value())
              == next::app_receiver_airspy_value(it.key(), it.value()));
    }
    same_sentence(live::app_receiver_airspy_error(airspy), next::app_receiver_airspy_error(airspy));
}

void
compare_identity(const QVariantMap& system) {
    const QString source = system.value("sourceType").toString();
    const QString host = system.value("host").toString();
    const QString serial = system.value("airspy").toMap().value("serial").toString();
    const QString rtl_serial = system.value("rtlSerial").toString();
    const QString file = system.value("filePath").toString();
    g_subject = QStringList{"receiver", source, host, serial, rtl_serial, file}.join(QLatin1Char(' '));
    check(live::receiver_identity(system) == next::receiver_identity(system));
    check(live::receiver_identity(source, host, 1234, serial, rtl_serial, file)
          == next::receiver_identity(source, host, 1234, serial, rtl_serial, file));
    /* The rule itself, which the bridge hands mapped text: a serial and a host that are valid need none of Qt's mapping. */
    if (live::app_receiver_airspy_serial_valid(serial) && live::app_receiver_endpoint_error(host, 1).isEmpty()) {
        check(
            live::receiver_identity(system)
            == live::to_qstring(dsd_session::receiver_identity(live::system_input(system).tuner, live::to_text(file))));
    }
}

void
compare_frequency(const QString& mhz) {
    g_subject = QStringLiteral("frequency ") + mhz;
    const quint32 hz = live::session_args_freq_hz(mhz);
    check(hz == next::session_args_freq_hz(mhz));
    same_answer("frequency", hz != 0U, next::session_args_freq_hz(mhz) != 0U);
}

void
compare_tuning(quint32 hz) {
    g_subject = QString::number(hz);
    same_answer("Airspy tunes", live::app_receiver_airspy_tunes(hz), next::app_receiver_airspy_tunes(hz));
}

void
compare_bandwidth(const QString& source, int khz) {
    g_subject = QStringLiteral("bandwidth ") + source + QLatin1Char(' ') + QString::number(khz);
    check(live::session_args_dsp_bandwidth_khz(source, khz) == next::session_args_dsp_bandwidth_khz(source, khz));
    same_answer("AM width", live::session_args_am_fits_bandwidth(source, khz),
                next::session_args_am_fits_bandwidth(source, khz));
    same_answer("TETRA rate", live::session_args_tetra_runs_on(source, khz),
                next::session_args_tetra_runs_on(source, khz));
    same_sentence(live::session_args_tetra_rate_error(source, khz), next::session_args_tetra_rate_error(source, khz));
}

void
compare_width(const QString& source, int khz, int kind, int width_hz) {
    g_subject = QStringLiteral("width %1 %2 kHz, kind %3, %4 Hz").arg(source).arg(khz).arg(kind).arg(width_hz);
    /* Left alone when the width fits. */
    QString why = QStringLiteral("before");
    QString next_why = why;
    same_answer("width", live::session_args_analog_width_fits(source, khz, kind, width_hz, &why),
                next::session_args_analog_width_fits(source, khz, kind, width_hz, &next_why));
    check(why == next_why);
    check(live::session_args_analog_width_fits(source, khz, kind, width_hz, nullptr)
          == next::session_args_analog_width_fits(source, khz, kind, width_hz, nullptr));
}

void
compare_key(const QString& type, const QString& value) {
    g_subject = QStringLiteral("key ") + type + QLatin1Char(' ') + value;
    check(live::session_args_key_hex_normalize(value) == next::session_args_key_hex_normalize(value));
    check(live::session_args_key_value_normalize(type, value) == next::session_args_key_value_normalize(type, value));
    same_answer("hexadecimal key", live::session_args_key_type_hex(type), next::session_args_key_type_hex(type));
    same_answer("key", live::session_args_key_valid(type, value), next::session_args_key_valid(type, value));
    /* The rule itself, which the bridge maps with Qt: the digits a key that is taken is written with. */
    if (live::session_args_key_valid(type, value)) {
        check(live::session_args_key_value_normalize(type, value)
              == live::to_qstring(dsd_session::key_value_normalize(live::to_text(type), live::to_text(value))));
    }
}

void
compare_key_protocol(const QString& protocol, const QString& type, const QString& value) {
    g_subject = QStringList{"key", protocol, type, value}.join(QLatin1Char(' '));
    const QString error = live::session_args_key_protocol_error(protocol, type, value);
    same_sentence(error, next::session_args_key_protocol_error(protocol, type, value));
    /* The rule itself, which the bridge hands the key in upper case. */
    if (live::session_args_key_valid(type, value)) {
        const MessageId id =
            dsd_session::key_protocol_error(live::to_text(protocol), live::to_text(type), live::to_text(value));
        check(error == QString::fromUtf8(dsd_session::message_source(id)));
    }
}

void
compare_profile(const QVariantMap& system) {
    g_subject = QStringLiteral("profile ") + system.value("decryptionProtocol").toString() + QLatin1Char(' ')
                + system.value("decodeFlag").toString();
    same_answer("profile", live::session_args_profile_compatible(system),
                next::session_args_profile_compatible(system));
}

void
compare_flag(const QString& flag) {
    g_subject = QStringLiteral("decode flag ") + flag;
    check(live::decode_mode_for_flag(flag) == next::decode_mode_for_flag(flag));
}

void
compare_squelch(const QString& setting) {
    g_subject = QStringLiteral("squelch ") + setting;
    same_answer("default squelch", live::app_squelch_default_valid(setting), next::app_squelch_default_valid(setting));
    same_answer("squelch", live::radio_squelch_valid(setting), next::radio_squelch_valid(setting));
}

void
compare_radio(const QVariant& settings) {
    const QVariantMap map = settings.toMap();
    g_subject = QStringLiteral("radio settings of type ") + QLatin1String(settings.typeName());
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        g_subject += QLatin1Char(' ') + it.key() + QLatin1Char('=') + it.value().toString();
    }
    QStringList args{"before"};
    QStringList next_args = args;
    live::radio_settings_append(args, map);
    next::radio_settings_append(next_args, map);
    check(args == next_args);
    same_answer("radio settings", live::radio_settings_valid(settings), next::radio_settings_valid(settings));
}

void
compare_file_name(const QString& path) {
    g_subject = QStringLiteral("file ") + path;
    same_answer("capture", live::is_iq_capture_name(path), next::is_iq_capture_name(path));
}

void
compare_options(const QString& options) {
    g_subject = QStringLiteral("options ") + options;
    same_answer("safe", live::session_args_extra_safe(options), next::session_args_extra_safe(options));
    same_answer("safe in a scan", live::session_args_scan_extra_safe(options),
                next::session_args_scan_extra_safe(options));
    same_answer("incomplete", live::session_args_extra_incomplete(options),
                next::session_args_extra_incomplete(options));
    for (const bool record : {false, true}) {
        for (const bool no_storage : {false, true}) {
            same_refusal(live::session_args_recording_extra_error(options, record, no_storage),
                         next::session_args_recording_extra_error(options, record, no_storage));
        }
    }
    same_refusal(live::session_args_window_extra_error(options), next::session_args_window_extra_error(options));
    same_refusal(live::session_args_capture_extra_error(options), next::session_args_capture_extra_error(options));
    same_answer("pause", live::session_args_extra_sets_pause_hold(options),
                next::session_args_extra_sets_pause_hold(options));
    same_answer("pre-roll", live::session_args_extra_sets_preroll(options),
                next::session_args_extra_sets_preroll(options));
    check(live::session_args_scan_extras(options) == next::session_args_scan_extras(options));
}

/* override_field_error() is private to session_args.cpp. The preflight of a start that the app receiver replaced asks
   it before anything else. */
SessionArgsError
live_override_field_error(QVariantMap system, const live::SessionArgPrefs& prefs) {
    system.insert("appReceiver", true);
    const SessionArgsError error = live::session_args_preflight_error(system, prefs);
    return error >= SessionArgsError::ReceiverOptionDecode && error <= SessionArgsError::ReceiverArgsAppExtras
               ? error
               : SessionArgsError::None;
}

void
compare_typed_fields(const QVariantMap& system, const QString& app_extras) {
    g_subject = QStringList{"decode flag", system.value("decodeFlag").toString(),
                            "/ options",   system.value("extraArgs").toString(),
                            "/ app's",     app_extras}
                    .join(QLatin1Char(' '));
    live::SessionArgPrefs prefs;
    prefs.extraArgs = app_extras;
    for (const char* kind : {"usb", "rtltcp", "airspy"}) {
        const QVariantMap conflict = live::session_args_receiver_option_conflict(system, kind, prefs);
        const QVariantMap next_conflict = next::session_args_receiver_option_conflict(system, kind, prefs);
        same_map(conflict, next_conflict);
        same_sentence(conflict.value("message").toString(), next_conflict.value("message").toString());
    }
    same_refusal(live_override_field_error(system, prefs), next::override_field_error(system, prefs));
}

void
compare_typed_fields(const QString& decode_flag, const QString& extras, const QString& app_extras) {
    compare_typed_fields({{"decodeFlag", decode_flag}, {"extraArgs", extras}}, app_extras);
}

void
compare_capture_route(const QVariantMap& system, const live::SessionArgPrefs& prefs) {
    g_subject = QStringList{"capture",
                            system.value("sourceType").toString(),
                            system.value("decodeFlag").toString(),
                            system.value("extraArgs").toString(),
                            "/ app's",
                            prefs.extraArgs,
                            "/ receiver",
                            prefs.appReceiver.kind}
                    .join(QLatin1Char(' '));
    same_sentence(live::session_args_capture_route_error(system, prefs),
                  next::session_args_capture_route_error(system, prefs));
}

void
compare_rates(const live::SessionArgsBuilder& builder, int app_khz, const QString& flag, const QString& source,
              int system_khz) {
    g_subject =
        QStringLiteral("bandwidth %1 %2 kHz, the app's %3 kHz, ").arg(source).arg(system_khz).arg(app_khz) + flag;
    const int effective = next::session_args_effective_bandwidth_khz(flag, source, system_khz, app_khz);
    check(live::session_args_effective_bandwidth_khz(flag, source, system_khz, app_khz) == effective);
    check(builder.effectiveBandwidthKhz(flag, source, system_khz) == effective);
    same_sentence(builder.tetraRateError(flag, source, system_khz),
                  next::tetra_rate_error(flag, source, system_khz, app_khz));
    same_sentence(builder.amBandwidthError(source, system_khz), next::am_bandwidth_error(source, system_khz, app_khz));
}

/* ---- Known cases ---- */

/* A value of each type a record can hold, and texts that numbers and yes or no fields read differently. */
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

void
test_error_table() {
    for (int value = 0; value <= static_cast<int>(dsd_session::SessionArgsErrorLast) + 1; ++value) {
        g_subject = QStringLiteral("refusal ") + QString::number(value);
        const auto error = static_cast<SessionArgsError>(value);
        check(live::session_args_error_text(error) == next::session_args_error_text(error));
        check(live::session_args_error_code(error) == next::session_args_error_code(error));
    }
    check(live::session_args_am_bandwidth_choices() == next::session_args_am_bandwidth_choices());
}

void
test_receivers() {
    for (const char* serial :
         {"", " ", "A1B2", "1090", " A1B2", "A1B2 ", "A:B", "A\"B", "A B", "0123456789ABCDEF", "0123456789abcdef",
          "0123456789ABCDE", "0123456789ABCDEF0", "0123456789ABCDEG", "0123456789ABCDEF\n"}) {
        compare_serials(serial);
    }
    compare_serials(QString(127, 'a'));
    compare_serials(QString(128, 'a'));
    compare_serials(QStringLiteral("A1") + QChar(u'\0') + QStringLiteral("B2"));
    compare_serials(QStringLiteral("A1") + QChar(0xD800) + QStringLiteral("B2"));

    for (const QString& host :
         {QString(), QStringLiteral(" "), QStringLiteral("radio-1.example"), QStringLiteral(" 192.0.2.1\u00A0"),
          QStringLiteral("192.0.2.1:1234"), QStringLiteral("a b"), QStringLiteral("a\n"), QStringLiteral("\u00E9"),
          QString(1023, 'a'), QString(1024, 'a')}) {
        for (const QVariant& port : typed_values()) {
            compare_endpoint(host, port);
        }
    }
    for (const quint32 hz : {0U, 23999999U, 24000000U, 1700000000U, 1700000001U, 4294967295U}) {
        compare_tuning(hz);
    }
    for (const char* subject : {"A target at 10 MHz", "\u201cSite %1\u201d at 10 MHz", "%1%2", ""}) {
        g_subject = QString::fromUtf8(subject);
        same_sentence(live::app_receiver_airspy_range_text(g_subject), next::app_receiver_airspy_range_text(g_subject));
    }
}

void
test_airspy_settings() {
    QStringList keys;
    std::transform(std::begin(dsd_session::kAirspyKeys), std::end(dsd_session::kAirspyKeys), std::back_inserter(keys),
                   [](const char* key) { return QString::fromLatin1(key); });
    g_subject = QStringLiteral("Airspy keys");
    check(keys == live::app_receiver_airspy_keys());

    same_map(live::app_receiver_airspy_defaults(), next::app_receiver_airspy_defaults());

    keys << "other"
         << "Bias_tee";
    compare_airspy({});
    for (const QString& key : keys) {
        for (const QVariant& value : typed_values()) {
            compare_airspy({{key, value}});
        }
        for (const char* value :
             {"auto", " AUTO ", "true", "On", "YES", "false", "off", "No", " +07 ", "-3", "22", "2500000", "10000001",
              "9223372036854775807", "9223372036854775808", "Linearity", "manual", "sensitivity", "\u0130 K\u212A"}) {
            compare_airspy({{key, QString::fromUtf8(value)}});
        }
        compare_airspy({{key, QStringLiteral("1") + QChar(u'\0')}});
    }
    compare_airspy({{"gain_mode", "manual"}, {"lna_gain", "14"}, {"vga_gain", "15"}, {"mixer_gain", "15"}});
    compare_airspy({{"gain_mode", "manual"}, {"lna_gain", "15"}});
    compare_airspy({{"serial", "0123"}, {"sample_rate", "1"}});
}

void
test_identities() {
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "soapy", "USB", ""}) {
        for (const QVariant& value : typed_values()) {
            for (const char* key : {"host", "port", "airspy", "rtlSerial", "filePath"}) {
                compare_identity({{"sourceType", source}, {key, value}});
            }
            compare_identity({{"sourceType", source}, {"airspy", QVariantMap{{"serial", value}}}});
        }
        /* Letters whose other case is another number of letters, or lies outside ASCII. */
        for (const char* text : {" Radio.Example ", "\u0130\u00C9\u212A", "\u00DFa\uFB00\u00E9"}) {
            const QString value = QString::fromUtf8(text);
            compare_identity({{"sourceType", source},
                              {"host", value},
                              {"port", 1234},
                              {"rtlSerial", value},
                              {"airspy", QVariantMap{{"serial", value}}},
                              {"filePath", value}});
        }
    }
    for (const QVariant& value : typed_values()) {
        compare_identity({{"sourceType", value}, {"host", "a"}, {"port", 5}});
    }
}

void
test_frequencies_and_bandwidths() {
    for (const char* mhz :
         {"",          " ",         "0",        "-1",           "155.5",        " +155.500 ",   "1.555e2",
          "155.5M",    "155,5",     "0x9b",     "inf",          "nan",          "1e400",        "1e-400",
          "0.0000004", "0.0000005", "0.000001", "4294.967295",  "4294.9672954", "4294.967296",  "1e9",
          ".5",        "5.",        "155.5\n",  "155.50000049", "155.50000050", "155.50000051", "\u00A0155.5\u3000",
          "155.5 6"}) {
        compare_frequency(QString::fromUtf8(mhz));
    }
    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "Airspy", ""}) {
        for (int khz = -2; khz <= 200; ++khz) {
            compare_bandwidth(source, khz);
        }
        compare_bandwidth(source, std::numeric_limits<int>::max());
        compare_bandwidth(source, std::numeric_limits<int>::min());
        for (const int khz : {0, 4, 6, 8, 12, 16, 24, 25, 48, 72, 100}) {
            for (const int width_hz : {0, 1, 5000, 6000, 8333, 12500, 15000, 25000, 200000}) {
                compare_width(source, khz, DSD_ANALOG_DEMOD_AM, width_hz);
                compare_width(source, khz, DSD_ANALOG_DEMOD_FM, width_hz);
            }
        }
    }
}

const QStringList&
key_types() {
    static const QStringList types{"", "basic", "hex", "rc4", "scrambler", "m17Scrambler", "m17Aes", "Hex", "aes"};
    return types;
}

void
test_keys() {
    QStringList values{"",
                       " ",
                       "0",
                       "255",
                       "256",
                       "32767",
                       "32768",
                       "4294967296",
                       " 12 ",
                       "+5",
                       "-5",
                       "1 2",
                       "007",
                       "12\n3",
                       "0x",
                       "0X0x12",
                       "0x12-34:56",
                       "00-00",
                       "zz",
                       "ZZZZZZZZZZ",
                       "\u066112",
                       "\u00A01\u2003",
                       "ab\uFB00cd",
                       "12345678\uFB00",
                       "\u00DF\u00DF\u00DF\u00DF\u00DF",
                       "\uFB03",
                       "abcdefg",
                       "0 x 1 2 3"};
    for (const int digits : {1, 2, 3, 4, 5, 6, 9, 10, 11, 16, 17, 31, 32, 33, 47, 48, 49, 63, 64, 65}) {
        values << QString(digits, 'a') << QString(digits, '0') << QStringLiteral("0x") + QString(digits, 'B')
               << QString(digits - 1, '0') + QLatin1Char('1') << QString(digits - 1, 'A') + QLatin1Char('g');
    }
    /* A small letter whose two halves a blank parts: joined, it has an upper case. */
    values << QString(QChar(0xD801)) + QLatin1Char(' ') + QChar(0xDC28);
    values << QStringLiteral("AB") + QChar(0xD801) << QStringLiteral("0x") + QChar(0xDC28)
           << QStringLiteral("ab") + QChar(0xDC28) + QStringLiteral("cd") << QStringLiteral("12") + QChar(u'\0');
    for (const QString& type : key_types()) {
        for (const QString& value : values) {
            compare_key(type, value);
            for (const char* protocol : {"p25", "nxdn", "dmr", "P25", ""}) {
                compare_key_protocol(protocol, type, value);
            }
        }
    }
}

const QStringList&
flags() {
    static const QStringList known{"",    "-fa", "-fA", "-ft", "-f1",     "-f2",      "-mq",      "-fs", "-fi",
                                   "-fn", "-fm", "-fp", "-fz", "-fd",     "-fy",      "-fx",      "-fT", "-fM",
                                   "-fU", "-f",  "-f ", "   ", "-f1 -mq", "-mq -f1 ", "-fs\t-ft", "fs",  "-F1"};
    return known;
}

void
test_profiles_and_flags() {
    for (const QString& flag : flags()) {
        compare_flag(flag);
        for (const char* protocol : {"", "mixed", "p25", "dmr", "nxdn", "m17", "dstar", "ysf", "edacs", "P25"}) {
            compare_profile({{"decryptionProtocol", protocol}, {"decodeFlag", flag}});
            compare_profile({{"decryptionProtocol", protocol}, {"decodeFlag", flag}, {"decryptionLegacy", true}});
        }
    }
    compare_flag(QStringLiteral("-f\u0131"));
    compare_flag(QStringLiteral("-f\u0173"));
    compare_flag(QStringLiteral("\u00A0"));
    for (const QVariant& value : typed_values()) {
        compare_profile({{"decryptionProtocol", "p25"}, {"decodeFlag", "-fs"}, {"decryptionLegacy", value}});
        compare_profile({{"decryptionProtocol", value}, {"decodeFlag", "-fs"}});
        compare_profile({{"decryptionProtocol", "p25"}, {"decodeFlag", value}});
    }
}

const QStringList&
squelches() {
    static const QStringList known{
        "",          "off",      "OFF",     "0",       "-60",      "-60.5",     "0.001",    "auto",      "auto+2",
        "auto+3",    "auto+30",  "auto+31", "auto+03", "auto+300", "noise",     "noise+10", "noise+10 ", " off",
        "noise+ 1",  "noise++5", "auto+",   "auto-5",  "Auto+5",   "auto+10\n", "off\n",    "off\n\n",   "\n",
        "auto+1\n0", "-60 dB",   "1e-3",    "1e400",   "nan",      "+",         "xauto+5",  "auto+5+5",  "noise+5a"};
    return known;
}

void
test_radio_settings() {
    for (const QString& setting : squelches()) {
        compare_squelch(setting);
        compare_radio(QVariantMap{{"squelch", setting}});
    }
    for (const QString& flag : flags()) {
        compare_radio(QVariantMap{{"decodeFlag", flag}, {"modulation", "1"}});
    }
    for (const QVariant& value : typed_values()) {
        compare_radio(value);
        for (const char* key : {"decodeFlag", "modulation", "squelch", "other"}) {
            compare_radio(QVariantMap{{key, value}});
            compare_radio(QVariantMap{{"decodeFlag", "-fs"}, {"modulation", 2}, {"squelch", "off"}, {key, value}});
        }
    }
}

void
test_file_names() {
    for (const char* path :
         {"", ".iq", "a.iq", "a.IQ", "a.iq.json", "a.Iq.JSON", "a.iq.j\u017Fon", "a.json", "a.iq/", "a.iq/b.wav",
          "a.iq\\b.wav", "x\\a.iq", "x/y\\a.iq.json", "a.iq ", "a.iqx", "iq", "a.iq\n", "a.\u0131q", "a.\u0130q"}) {
        compare_file_name(QString::fromUtf8(path));
    }
}

/* Words of every sort: options with and without a value, known and not, grouped, their values attached or not, words
   that are none, and the end of the options. */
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

/* Each option a gate names, and options that begin like one. */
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

void
test_options() {
    for (const char* options : {"",
                                " ",
                                "--bogus -i",
                                "--bogus x",
                                "-i -- x",
                                "-i -- -7",
                                "-- -7",
                                "-7 --",
                                "-F -- -7",
                                "--api-token -- -7",
                                "--api-token --",
                                "-c -- -7",
                                "--wav-journal -- -7",
                                "--config -- -7",
                                "--config --",
                                "--config -7",
                                "--config a -7",
                                "--if-hz -7",
                                "--if-hz 1 -7",
                                "--if-hz",
                                "x -7",
                                "- -7",
                                "-Fw a",
                                "-FeP",
                                "-FcP -7",
                                "-c -7",
                                "-c5 -7",
                                "--bogus -7",
                                "-\u00E9",
                                "-\u00E9 -7",
                                "-F\u00E97 -7",
                                "--opt=value -7",
                                "--opt value -7",
                                "--squelch=-7 -7",
                                "--squelch -7",
                                "--squelch -- -7",
                                "-i \uFEFF",
                                "-i\uFEFF -7",
                                "\t-7\n\v\f\r-P",
                                "\u00A0-7",
                                "-7\u00A0",
                                "-c",
                                "-Fc",
                                "-Fc5",
                                "x -c",
                                "--bogus -c",
                                "-\u00E9 -c",
                                "--api-token -c",
                                "-c --api-token x"}) {
        const QString text = QString::fromUtf8(options);
        compare_options(text);
        compare_typed_fields(text, {}, {});
        compare_typed_fields({}, text, {});
        compare_typed_fields({}, {}, text);
    }
    /* Half of a surrogate pair: as an option's letter, in a value, and next to options it must not hide. */
    for (const char16_t half : {char16_t{0xD800}, char16_t{0xDC00}}) {
        for (const char* options : {"-%1", "-F%1", "-%1 -7", "-7 %1", "%1 -7", "-i %1", "-i%1", "--api-token %1 -r a",
                                    "--wav-journal%1", "--bogus%1 -r", "-f %1U", "-c %1"}) {
            const QString text = QString::fromLatin1(options).arg(QChar(half));
            compare_options(text);
            compare_typed_fields(text, {}, {});
            compare_typed_fields({}, text, {});
            compare_typed_fields({}, {}, text);
        }
    }
    compare_options(QStringLiteral("--api") + QChar(u'\0') + QStringLiteral("x -7"));
    compare_options(QStringLiteral("-") + QChar(u'\0') + QStringLiteral(" -7"));

    QStringList gated = gated_options();
    for (char16_t letter = 0x21; letter < 0x7F; ++letter) {
        gated << QStringLiteral("-") + QChar(letter);
    }
    for (const QString& option : gated) {
        for (const char* form :
             {"%1", "%1=1", "%1 1", "%1x", "%1-ms", "x%1", "--api-token %1", "-c %1", "-- %1", "--bogus %1", "%1 -7"}) {
            compare_options(QString::fromLatin1(form).arg(option));
        }
        compare_typed_fields({}, option, {});
        compare_typed_fields({}, option + QStringLiteral("=1"), {});
    }
    for (const QString& first : option_words()) {
        for (const QString& second : option_words()) {
            compare_options(first + QLatin1Char(' ') + second);
            compare_typed_fields({}, first + QLatin1Char(' ') + second, {});
        }
    }
}

void
test_typed_fields() {
    /* What one field ends with and the next begins with. */
    static const QStringList kEnds{"",        "-i",          "-f", "-c", "-F",     "--",
                                   "--bogus", "--api-token", "x",  "U",  "\u00A0", "-r"};
    for (const QString& flag : kEnds) {
        for (const QString& extras : kEnds) {
            for (const QString& app_extras : kEnds) {
                compare_typed_fields(flag, extras, app_extras);
            }
        }
    }
    /* Not through fromUtf8(), which leaves a first U+FEFF out. */
    const QString mark(QChar(0xFEFF));
    for (const QString& value :
         {QStringLiteral("x"), mark, mark + mark, mark + QLatin1Char('x'), QString(QChar(0x00A0)), QString()}) {
        compare_typed_fields("--rdio-api-key", "--api-token -i", value);
        compare_typed_fields("--rdio-api-key", QStringLiteral("--api-token -i ") + value, {});
        compare_typed_fields("--rdio-api-key", QStringLiteral("--api-token -i ") + value, "-F");
        compare_typed_fields("--rdio-api-key", QStringLiteral("--api-token -i") + value, "-F");
    }
    /* Read together, "--bogus" is the value of -c, and the last -i counts. */
    compare_typed_fields("-c", QStringLiteral("--bogus -ia -i") + mark, {});
    compare_typed_fields("-c", QStringLiteral("--bogus -i") + mark + QStringLiteral(" -ia"), {});
    /* Blanks that are trimmed around the two joined fields and kept inside them. */
    for (const char* blank : {" ", "\u00A0", " \u3000 ", "\u0085", "\t\u2028\n"}) {
        const QString around = QString::fromUtf8(blank);
        for (const QString& extras : {QString(), around, around + "-F", "-F" + around, "-F " + around}) {
            for (const QString& app_extras : {QString(), around, around + "-r", "-r" + around, "-c 5 " + around}) {
                compare_typed_fields(around, extras, app_extras);
                compare_typed_fields("-ft" + around, extras, app_extras);
            }
        }
    }
    for (const QVariant& value : typed_values()) {
        compare_typed_fields(QVariantMap{{"decodeFlag", value}}, "x");
        compare_typed_fields(QVariantMap{{"extraArgs", value}}, "-F");
    }
    compare_typed_fields(QVariantMap{}, {});
}

void
test_capture_routes() {
    g_subject = QStringLiteral("capture decode flags");
    check(live::session_args_recording_decode_flags() == next::session_args_recording_decode_flags());

    for (const char* source : {"usb", "airspy", "rtltcp", "tcp", "udp", "file", "USB", ""}) {
        for (const char* receiver : {"", "usb", "airspy", "rtltcp", "file"}) {
            for (const bool damaged : {false, true}) {
                live::SessionArgPrefs prefs;
                prefs.appReceiver.kind = receiver;
                prefs.appReceiver.damaged = damaged;
                for (const QString& flag : flags()) {
                    compare_capture_route({{"sourceType", source}, {"decodeFlag", flag}}, prefs);
                }
            }
        }
    }
    live::SessionArgPrefs prefs;
    for (const QString& text : {QString(), QStringLiteral(" "), QChar(0x00A0) + QStringLiteral("\n"),
                                QString(QChar(0xFEFF)), QStringLiteral("-F")}) {
        prefs.extraArgs = text;
        compare_capture_route({{"sourceType", "usb"}}, prefs);
        compare_capture_route({{"sourceType", "usb"}, {"extraArgs", "-F"}}, prefs);
        prefs.extraArgs.clear();
        compare_capture_route({{"sourceType", "usb"}, {"extraArgs", text}, {"decodeFlag", "-fx"}}, prefs);
    }
    for (const QVariant& value : typed_values()) {
        for (const char* key : {"sourceType", "decodeFlag", "extraArgs"}) {
            QVariantMap system{{"sourceType", "usb"}};
            system.insert(key, value);
            compare_capture_route(system, prefs);
        }
    }
}

void
test_rates() {
    QStringList modes = flags();
    modes << "-f T"
          << "-fTx"
          << "-fT -fs"
          << "-fs -fT"
          << "-FfT"
          << "-- -fT"
          << "--bogus -fT"
          << "x -fT"
          << "-c -fT"
          << "--api-token -fT"
          << "-fT -f"
          << "-f" << QStringLiteral("\u00A0-fT") << QStringLiteral("-fT ") + QChar(0xD800);
    live::AppPrefs prefs;
    const live::SessionArgsBuilder builder(&prefs);
    const live::SessionArgsBuilder unset(nullptr);
    for (const char* source : {"usb", "airspy", "rtltcp", "udp", "file", ""}) {
        for (const QString& flag : modes) {
            for (const int khz : {-1, 0, 6, 25, 36, 48, 72, 100}) {
                compare_rates(unset, live::SessionArgPrefs().bandwidthKhz, flag, source, khz);
                for (const int app_khz : {6, 48, 72}) {
                    prefs.setBandwidthKhz(app_khz);
                    compare_rates(builder, app_khz, flag, source, khz);
                }
            }
        }
    }
}

/* ---- Every code unit ---- */

void
test_every_code_unit() {
    /* The rules that know blanks or cases outside ASCII. */
    for (unsigned value = 0; value <= 0xFFFFU; ++value) {
        const QChar unit(static_cast<char16_t>(value));
        const QString key = QStringLiteral("123456789") + unit;
        compare_key(QStringLiteral("hex"), key);
        compare_key_protocol(QStringLiteral("p25"), QStringLiteral("hex"), key);
        compare_file_name(QStringLiteral("a.iq.j") + unit + QStringLiteral("on"));
    }
    /* The rules that know only ASCII, past 0xFF for a unit cut to one byte. */
    for (unsigned value = 0; value <= 0x2FFU; ++value) {
        const QChar unit(static_cast<char16_t>(value));
        compare_endpoint(QLatin1Char('a') + unit + QLatin1Char('b'), 1234);
        compare_serials(QStringLiteral("0123456789ABCDE") + unit);
        compare_key(QStringLiteral("basic"), QLatin1Char('1') + unit);
        compare_squelch(QStringLiteral("auto+1") + unit);
        compare_flag(QStringLiteral("-f") + unit);
        compare_file_name(QStringLiteral("a.i") + unit);
        compare_options(QStringLiteral("-F") + unit + QStringLiteral(" -7"));
    }
}

/* ---- Random cases ---- */

/* The same cases on every run and every platform (the splitmix64 sequence). */
unsigned
draw(unsigned count) {
    static std::uint64_t state = 899;
    state += 0x9E3779B97F4A7C15U;
    std::uint64_t mixed = state;
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9U;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBU;
    return static_cast<unsigned>(((mixed ^ (mixed >> 31)) >> 32) % count);
}

template <typename List>
auto
one_of(const List& list) {
    return list.at(static_cast<qsizetype>(draw(static_cast<unsigned>(list.size()))));
}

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

/* @p text as it is in half of the cases, else with one to three characters put in, taken out or replaced. */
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

/* A value for a field that usually holds a text of @p texts. */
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
        const QString key = one_of(live::app_receiver_airspy_keys());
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

void
test_random_cases() {
    static const QStringList kSources{"usb", "airspy", "rtltcp", "tcp", "udp", "file"};
    static const QStringList kHosts{"192.0.2.1", "radio.example", "a", "Radio_2"};
    static const QStringList kPorts{"1", "1234", "65535", "001234"};
    static const QStringList kSerials{"", "A1B2", "1090", "0123456789ABCDEF"};
    static const QStringList kFiles{"a.iq", "b/a.iq.json", "c\\d.wav", "a.bin"};
    static const QStringList kFrequencies{"155.5", "+851.0125", "8.510125e2", "0.000001", "4294.967295", "162"};
    static const QStringList kProtocols{"p25", "dmr", "nxdn", "m17", "dstar", "ysf", "mixed", ""};
    static const QStringList kModulations{"0", "1", "2"};
    for (int i = 0; i < 5000; ++i) {
        QVariantMap record{{"sourceType", field_value(kSources)}, {"host", field_value(kHosts)},
                           {"port", field_value(kPorts)},         {"rtlSerial", field_value(kSerials)},
                           {"airspy", random_airspy()},           {"filePath", field_value(kFiles)},
                           {"decodeFlag", field_value(flags())},  {"decryptionProtocol", field_value(kProtocols)}};
        compare_identity(record);
        compare_profile(record);
        compare_airspy(record.value("airspy").toMap());
        compare_endpoint(record.value("host").toString(), record.value("port"));
        compare_serials(record.value("rtlSerial").toString());
        compare_file_name(record.value("filePath").toString());
        compare_flag(record.value("decodeFlag").toString());
        compare_frequency(spoiled(one_of(kFrequencies)));
        compare_squelch(spoiled(one_of(squelches())));
        const QString type = one_of(key_types());
        const QString key = random_key();
        compare_key(type, key);
        compare_key_protocol(one_of(kProtocols), type, key);

        QVariantMap radio;
        if (draw(2) == 0) {
            radio.insert("decodeFlag", field_value(flags()));
        }
        if (draw(2) == 0) {
            radio.insert("modulation", field_value(kModulations));
        }
        if (draw(2) == 0) {
            radio.insert("squelch", field_value(squelches()));
        }
        compare_radio(radio);
    }
    /* Fewer: the window's rules compile an expression for each field they split. */
    for (int i = 0; i < 1500; ++i) {
        compare_options(random_options());
        /* Drawn in this order by every compiler, as the arguments of a call need not be. */
        const QStringList fields{draw(2) == 0 ? one_of(flags()) : random_options(), random_options(), random_options()};
        compare_typed_fields(fields.at(0), fields.at(1), fields.at(2));
    }
}

/* ---- What the cases reached ---- */

/* The refusals of a whole start. Until the plan builds one, only the table of the refusals' own sentences has them. */
constexpr MessageId kNotReached[] = {MessageId::Frequency,        MessageId::Ppm,
                                     MessageId::Hangtime,         MessageId::KeyType,
                                     MessageId::KeyBasic,         MessageId::KeyHex,
                                     MessageId::KeyRc4,           MessageId::KeyScrambler,
                                     MessageId::KeyM17Scrambler,  MessageId::KeyM17Aes,
                                     MessageId::KeyConflict,      MessageId::ForceKey,
                                     MessageId::UnsafeOption,     MessageId::AmNeedsRadio,
                                     MessageId::TetraNeedsIq,     MessageId::RecordingMissing,
                                     MessageId::FixedStreamInput, MessageId::ExtraIncomplete,
                                     MessageId::RtlSerial,        MessageId::Source,
                                     MessageId::Endpoint,         MessageId::AirspySettings,
                                     MessageId::ReceiverDamaged,  MessageId::AirspyFrequency,
                                     MessageId::ProfileProtocol,  MessageId::ExtraStructure,
                                     MessageId::ProfileArguments, MessageId::IqCaptureFile,
                                     MessageId::IqCaptureRequest};

/* Whether a rule gave the sentence of @p id, whatever stood for its %1. */
bool
reached(MessageId id) {
    const QStringList parts = QString::fromUtf8(dsd_session::message_source(id)).split(QStringLiteral("%1"));
    return std::any_of(g_sentences.cbegin(), g_sentences.cend(), [&parts](const QString& sentence) {
        return parts.size() == 1 ? sentence == parts.first()
                                 : sentence.startsWith(parts.first()) && sentence.endsWith(parts.last());
    });
}

/* Each sentence was given or stands on the list, never both, and each yes or no rule said yes and no. Every refusal has
   a sentence of its own, so none is missed either. */
void
test_everything_was_reached() {
    for (int value = 1; value <= static_cast<int>(dsd_session::MessageIdLast); ++value) {
        const auto id = static_cast<MessageId>(value);
        g_subject = QStringLiteral("never given, or given though listed: ")
                    + QString::fromUtf8(dsd_session::message_source(id));
        const bool listed = std::find(std::begin(kNotReached), std::end(kNotReached), id) != std::end(kNotReached);
        check(reached(id) != listed);
    }
    for (const auto& answers : g_answers) {
        g_subject = QStringLiteral("always the same answer: ") + QString::fromStdString(answers.first);
        check(answers.second == 3);
    }
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-session-args-differential-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths(); /* AppPrefs' settings */
    test_error_table();
    test_receivers();
    test_airspy_settings();
    test_identities();
    test_frequencies_and_bandwidths();
    test_keys();
    test_profiles_and_flags();
    test_radio_settings();
    test_file_names();
    test_options();
    test_typed_fields();
    test_capture_routes();
    test_rates();
    test_every_code_unit();
    test_random_cases();
    test_everything_was_reached();
    (void)std::printf("the session plan's rules match the window's\n");
    return 0;
}
