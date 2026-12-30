// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Holds the session plan's text rules and field readings to Qt.
 *
 * Every expected value comes from Qt itself: the text rules from QString, the fields from the QVariant expressions the
 * window has always read them by, written out here. Nothing expected comes from the code under test.
 */

#include <QByteArray>
#include <QChar>
#include <QHash>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QMetaType>
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QStringView>
#include <QUrl>
#include <QVariant>
#include <QVariantHash>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/c_numeric.h>

#include "app_receiver.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "site_groups.h"
#include "text_rules.h"

namespace {

using dsd_session::MessageId;
using dsd_session::OptionalInt;
using dsd_session::OptionalReal;
using dsd_session::OptionalText;
using dsd_session::Text;

/* What is being compared, for a failure. */
QString g_subject;

void
expect(bool condition, int line) {
    if (!condition) {
        DSD_FPRINTF(stderr, "session input assertion failed at line %d: %s\n", line, g_subject.toUtf8().constData());
        std::abort();
    }
}

#define check(condition) expect(!!(condition), __LINE__)

bool
same(const Text& actual, const QString& expected) {
    return QStringView(actual) == expected;
}

bool
same(const std::vector<Text>& actual, const QStringList& expected) {
    if (actual.size() != static_cast<std::size_t>(expected.size())) {
        return false;
    }
    for (std::size_t i = 0; i < actual.size(); ++i) {
        if (!same(actual[i], expected.at(static_cast<qsizetype>(i)))) {
            return false;
        }
    }
    return true;
}

/* ---- Text rules ---- */

const QRegularExpression&
qt_whitespace() {
    static const QRegularExpression whitespace(QStringLiteral("\\s+"));
    return whitespace;
}

/* A lone surrogate becomes U+FFFD. */
QString
qt_typed_text(const QString& text) {
    if (text.isValidUtf16()) {
        return text;
    }
    QString out;
    qsizetype i = 0;
    while (i < text.size()) {
        const QChar ch = text.at(i);
        if (ch.isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
            out.append(ch);
            out.append(text.at(i + 1));
            i += 2;
        } else {
            out.append(ch.isSurrogate() ? QChar(QChar::ReplacementCharacter) : ch);
            ++i;
        }
    }
    return out;
}

/* Qt's case mapping of the ASCII characters of @p text alone. */
QString
qt_ascii_case(const QString& text, bool upper) {
    QString out = text;
    for (QChar& ch : out) {
        if (ch.unicode() < 0x80) {
            ch = upper ? ch.toUpper() : ch.toLower();
        }
    }
    return out;
}

void
check_text_numbers(const QString& q, const Text& text) {
    bool ok = false;
    const qlonglong wide = q.toLongLong(&ok);
    std::int64_t wide_read = 77;
    check(dsd_session::parse_int64(text, &wide_read) == ok);
    check(wide_read == (ok ? wide : 77));

    const int narrow = q.toInt(&ok);
    int narrow_read = 77;
    check(dsd_session::parse_int(text, &narrow_read) == ok);
    check(narrow_read == (ok ? narrow : 77));

    const double real = q.toDouble(&ok);
    ok = ok && std::isfinite(real);
    double real_read = 77.0;
    check(dsd_session::parse_real(text, &real_read) == ok);
    check(dsd_double_same_bits(real_read, ok ? real : 77.0) != 0);
}

/* Every rule that takes a text, for @p q. */
void
check_text(const QString& q) {
    g_subject = QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(q.utf16()), q.size() * 2).toHex(' '));
    const Text text = q.toStdU16String();
    check(dsd_qt::to_text(q) == text);
    check(dsd_qt::to_qstring(text) == q);

    check(same(dsd_session::trim(text), q.trimmed()));
    check(same(dsd_session::simplify(text), q.simplified()));
    check(dsd_session::has_lone_surrogate(text) == !q.isValidUtf16());
    check(same(dsd_session::words(text), q.split(qt_whitespace(), Qt::SkipEmptyParts)));
    check(same(dsd_session::typed_text(text), qt_typed_text(q)));
    check(same(dsd_session::typed_words(text), qt_typed_text(q).trimmed().split(qt_whitespace(), Qt::SkipEmptyParts)));
    check(dsd_session::c_text(text) == q.toUtf8().toStdString());
    check(same(dsd_session::from_c_text(q.toUtf8().toStdString()), QString::fromUtf8(q.toUtf8())));
    check(same(dsd_session::upper_ascii(text), qt_ascii_case(q, true)));
    check(same(dsd_session::lower_ascii(text), qt_ascii_case(q, false)));
    check_text_numbers(q, text);
}

void
test_every_code_unit() {
    check_text(QString());
    for (unsigned unit = 0; unit <= 0xFFFFU; ++unit) {
        const QString c = QChar(static_cast<char16_t>(unit));
        check_text(c);
        check_text(QLatin1Char('a') + c + QLatin1Char('b'));
        check_text(c + QLatin1Char('1') + c);
        check_text(QLatin1Char('1') + c + QLatin1Char('2'));
    }
}

/* The same cases on every run and every platform (the splitmix64 sequence). */
std::uint32_t
draw_word() {
    static std::uint64_t state = 1044;
    state += 0x9E3779B97F4A7C15U;
    std::uint64_t mixed = state;
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9U;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBU;
    return static_cast<std::uint32_t>((mixed ^ (mixed >> 31)) >> 32);
}

unsigned
draw(unsigned count) {
    return draw_word() % count;
}

/* A code unit, most often one a rule treats apart. */
QChar
random_unit(bool numeric) {
    static const QString kNumber = QStringLiteral("0123456789012345678900++--..eE ");
    static const QString kSpecial =
        QStringLiteral("aZ-:xX,\t\n\v\f\r \u0085\u00A0\u1680\u2003\u2028\u3000\uFEFF\uFFFD\u00DF");
    if (numeric && draw(40) != 0) {
        return kNumber.at(draw(static_cast<unsigned>(kNumber.size())));
    }
    switch (draw(8)) {
        case 0: return QChar(static_cast<char16_t>(0xD800U + draw(0x400)));
        case 1: return QChar(static_cast<char16_t>(0xDC00U + draw(0x400)));
        case 2: return QChar(u'\0');
        case 3: return QChar(static_cast<char16_t>(draw(0x10000)));
        case 4: return kNumber.at(draw(static_cast<unsigned>(kNumber.size())));
        default: return kSpecial.at(draw(static_cast<unsigned>(kSpecial.size())));
    }
}

void
test_random_texts() {
    int numbers = 0;
    for (int i = 0; i < 100000; ++i) {
        const bool numeric = i % 2 == 0;
        QString text;
        for (unsigned left = draw(numeric ? 9 : 24); left > 0; --left) {
            text += random_unit(numeric);
        }
        check_text(text);
        bool ok = false;
        (void)text.toDouble(&ok);
        numbers += ok ? 1 : 0;
    }
    /* Enough of them are numbers for the comparison to mean something. */
    g_subject = QString::number(numbers);
    check(numbers > 5000);
}

void
test_random_bytes() {
    static const unsigned char kLead[] = {0x00, 0x41, 0x7F, 0x80, 0xA0, 0xBB, 0xBF, 0xC0, 0xC3,
                                          0xE0, 0xE2, 0xED, 0xEF, 0xF0, 0xF1, 0xF4, 0xF5, 0xFF};
    for (int i = 0; i < 100000; ++i) {
        QByteArray bytes = i % 4 == 0 ? QByteArray("\xEF\xBB\xBF") : QByteArray();
        for (unsigned left = draw(12); left > 0; --left) {
            bytes.append(static_cast<char>(draw(4) == 0 ? draw(0x100) : kLead[draw(sizeof kLead)]));
        }
        g_subject = QString::fromLatin1(bytes.toHex(' '));
        check(same(dsd_session::from_c_text(bytes.toStdString()), QString::fromUtf8(bytes)));
    }
}

void
test_number_edges() {
    for (const char* text : {"9223372036854775807",
                             "9223372036854775808",
                             "-9223372036854775808",
                             "-9223372036854775809",
                             "99999999999999999999999999",
                             "2147483647",
                             "2147483648",
                             "-2147483648",
                             "-2147483649",
                             "4294967297",
                             "5.0",
                             "1e3",
                             "0x10",
                             "0X1P3",
                             "1e400",
                             "-1e400",
                             "1e-400",
                             "0e-400",
                             "0.000e999999999999",
                             "1e999999999999",
                             "1e-999999999999",
                             "4.9e-324",
                             "2.4e-324",
                             "2.2250738585072014e-308",
                             "1.7976931348623157e308",
                             "1.7976931348623159e308",
                             "inf",
                             "-inf",
                             "+inf",
                             "infinity",
                             "nan",
                             "NaN",
                             "INF",
                             "1,5",
                             "1,000",
                             "1.",
                             ".5",
                             ".",
                             "+.",
                             "1e",
                             "1e+",
                             "1.e5",
                             "e5",
                             "--1",
                             "+-1",
                             "1 e5",
                             "0.1000000000000000055511151231257827021181583",
                             "123456789012345678901234567890",
                             "851.0125",
                             "1_000",
                             "1f",
                             "1d",
                             "0b1",
                             "017"}) {
        check_text(QString::fromLatin1(text));
        check_text(QStringLiteral(" \u00A0") + QString::fromLatin1(text) + QStringLiteral("\u3000\n"));
        check_text(QStringLiteral(" ") + QString::fromLatin1(text) + QStringLiteral(" \n"));
    }
}

void
check_tenths(double value) {
    g_subject = QString::number(value, 'g', 17);
    check(same(dsd_session::tenths(value), QString::number(value, 'f', 1)));
}

void
test_written_numbers() {
    check_tenths(0.0);
    check_tenths(-0.0);
    check_tenths(30.0);
    check_tenths(std::numeric_limits<double>::denorm_min());
    for (int half = 1; half < 600; half += 2) {
        const double boundary = half / 20.0;
        check_tenths(boundary);
        check_tenths(std::nextafter(boundary, 0.0));
        check_tenths(std::nextafter(boundary, 30.0));
    }
    for (int i = 0; i < 200000; ++i) {
        check_tenths(draw_word() / 4294967296.0 * 30.0);
    }
    for (int i = 0; i < 20000; ++i) {
        const int value = i < 5000 ? i - 1000 : static_cast<int>(static_cast<qint64>(draw_word()) - 2147483648LL);
        g_subject = QString::number(value);
        check(same(dsd_session::number(value), QString::number(value)));
        check(same(dsd_session::hex_number(value), QString::number(value, 16)));
    }
    check(same(dsd_session::number(std::numeric_limits<int>::min()), QString::number(std::numeric_limits<int>::min())));
}

/* ---- Fields ---- */

/* stored_int() of stored_int.h. */
bool
qt_stored_int(const QVariant& raw, int* value) {
    bool ok = false;
    const qlonglong wide = raw.toLongLong(&ok);
    if (!ok || wide < std::numeric_limits<int>::min() || wide > std::numeric_limits<int>::max()) {
        return false;
    }
    *value = static_cast<int>(wide);
    return true;
}

int
qt_stored_int_or(const QVariant& raw, int fallback) {
    int value = fallback;
    return qt_stored_int(raw, &value) ? value : fallback;
}

/* port_valid() of app_receiver.cpp. */
bool
qt_port_valid(const QVariant& port) {
    const int type = port.typeId();
    if (type == QMetaType::QString || type == QMetaType::QByteArray) {
        static const QRegularExpression digits(QRegularExpression::anchoredPattern(QStringLiteral("[0-9]+")));
        const QString text = port.toString().trimmed();
        bool ok = false;
        const qulonglong value = digits.match(text).hasMatch() ? text.toULongLong(&ok) : 0U;
        return ok && value >= 1U && value <= 65535U;
    }
    if (type == QMetaType::Double || type == QMetaType::Float) {
        const qint64 value = QJsonValue(port.toDouble()).toInteger(-1);
        return value >= 1 && value <= 65535;
    }
    if (type == QMetaType::Bool || !port.isValid()) {
        return false;
    }
    int value = 0;
    return qt_stored_int(port, &value) && value >= 1 && value <= 65535;
}

bool
same(const OptionalText& actual, const QVariantMap& map, const QString& key) {
    return actual.present == map.contains(key) && same(actual.text, map.value(key).toString());
}

bool
same(const OptionalInt& actual, const QVariant& stored) {
    int value = 0;
    const bool valid = qt_stored_int(stored, &value);
    return actual.valid == valid && actual.value == value;
}

bool
same(const OptionalReal& actual, const QVariant& stored) {
    bool ok = false;
    const double value = stored.toDouble(&ok);
    return actual.valid == ok && dsd_double_same_bits(actual.value, ok ? value : 0.0) != 0;
}

void
check_tuner(const dsd_session::TunerInput& tuner, const QVariantMap& map) {
    check(same(tuner.source, map.value("sourceType").toString()));
    for (const char* kind : {"usb", "airspy", "rtltcp"}) {
        /* A scan's own endpoint check: a QVariant compared with a text. */
        check((tuner.source_is_text && same(tuner.source, QString::fromLatin1(kind)))
              == (map.value("sourceType") == kind));
    }
    check(same(tuner.host, map.value("host").toString()));
    check(tuner.port.valid == qt_port_valid(map.value("port")));
    check(tuner.port.number == qt_stored_int_or(map.value("port"), 0));
    check(same(tuner.rtl_serial, map.value("rtlSerial").toString()));
    const QVariantMap airspy = map.value("airspy").toMap();
    const QStringList keys{"serial",     "sample_rate", "gain_mode", "sensitivity_gain", "linearity_gain", "lna_gain",
                           "mixer_gain", "vga_gain",    "lna_agc",   "mixer_agc",        "bias_tee"};
    check(static_cast<std::size_t>(keys.size()) == dsd_session::kAirspyKeyCount);
    for (qsizetype i = 0; i < keys.size(); ++i) {
        check(same(tuner.airspy.settings[i], airspy, keys.at(i)));
    }
    check(tuner.airspy.serial_is_text == (airspy.value("serial").typeId() == QMetaType::QString));
    check(same(tuner.airspy.gain_mode, airspy.value("gain_mode").toString().trimmed().toLower()));
    check(same(tuner.gain_db, map.value("gainDb")));
    check(same(tuner.bandwidth_khz, map.value("bandwidthKhz")));
    const QVariant bias = map.value("biasTee");
    check(tuner.bias_tee.is_bool == (bias.typeId() == QMetaType::Bool));
    check(tuner.bias_tee.on == (bias.typeId() == QMetaType::Bool && bias.toBool()));
    check(same(tuner.bias_tee.number, bias));
    check(same(tuner.ppm, map.value("ppm").toString()));
    check(same(tuner.freq_mhz, map.value("freqMhz").toString()));
    check(tuner.app_receiver == map.value("appReceiver").toBool());
}

void
check_radio(const dsd_session::RadioInput& radio, const QVariantMap& map) {
    /* A start writes settings with a decode flag back as a map before it looks at their type. */
    QVariant stored = map.value("radioSettings");
    const QVariantMap settings = stored.toMap();
    if (settings.contains("decodeFlag")) {
        stored = settings;
    }
    check(radio.given == stored.isValid());
    check(radio.is_map == (stored.typeId() == QMetaType::QVariantMap));
    bool unknown = false;
    for (auto it = settings.cbegin(); it != settings.cend(); ++it) {
        unknown = unknown || (it.key() != "decodeFlag" && it.key() != "modulation" && it.key() != "squelch");
    }
    check(radio.unknown_key == unknown);
    check(same(radio.decode_flag, settings, "decodeFlag"));
    check(same(radio.modulation, settings, "modulation"));
    check(radio.modulation_number == settings.value("modulation").toInt());
    check(same(radio.squelch, settings, "squelch"));
}

void
check_profile(const dsd_session::ProfileInput& profile, const QVariantMap& map) {
    check(same(profile.protocol, map.value("decryptionProtocol").toString()));
    check(same(profile.keys_hex_csv, map.value("keysHexCsvPath").toString()));
    check(same(profile.keys_dec_csv, map.value("keysDecCsvPath").toString()));
    check(same(profile.dmr_tg_key_csv, map.value("dmrTgKeyCsvPath").toString()));
    check(same(profile.reference, map.value("decryptionProfileRef").toString()));
    check(profile.legacy == map.value("decryptionLegacy").toBool());
    check(profile.dmr_tg_key_clear == map.value("dmrTgKeyClear").toBool());
    check(profile.clear_keys == map.value("decryptionClearKeys").toBool());
    check(same(profile.force, map.value("decryptionForce")));
    check(same(profile.vendor_args, map.value("decryptionVendorArgs").toStringList()));
    check(profile.mode.empty()); /* a scan target's alone */
}

void
check_ranges(const std::vector<dsd_session::SearchRange>& ranges, const QVariantMap& map) {
    const QVariantList rows = map.value("searchRanges").toList();
    check(ranges.size() == static_cast<std::size_t>(rows.size()));
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        const QVariantMap row = rows.at(static_cast<qsizetype>(i)).toMap();
        check(ranges[i].enabled == row.value("enabled").toBool());
        check(same(ranges[i].name, row.value("name").toString()));
        check(same(ranges[i].start_mhz, row.value("startMHz")));
        check(same(ranges[i].end_mhz, row.value("endMHz")));
    }
}

void
check_system(const QVariantMap& map) {
    const dsd_session::SystemInput system = dsd_qt::system_input(map);
    check_tuner(system.tuner, map);
    check_radio(system.radio, map);
    check_profile(system.profile, map);
    check_ranges(system.search_ranges, map);
    check(same(system.name, map.value("name").toString()));
    check(same(system.file_path, map.value("filePath").toString()));
    check(same(system.hangtime, map.value("hangtime").toString()));
    check(same(system.extra_args, map.value("extraArgs").toString()));
    check(same(system.decode_flag, map, "decodeFlag"));
    check(system.trunking == map.value("trunking").toBool());
    check(same(system.channel_csv, map.value("chanCsvPath").toString()));
    check(same(system.group_csv, map.value("groupCsvPath").toString()));
    check(same(system.key_csv, map.value("keyCsvPath").toString()));
    check(system.key_csv_hex == map.value("keyCsvHex").toBool());
    check(same(system.bandplan_csv, map.value("p25BandplanCsvPath").toString()));
    check(same(system.source_csv, map.value("srcCsvPath").toString()));
    check(same(system.key_type, map.value("encKeyType").toString()));
    check(same(system.key_value, map.value("encKeyValue").toString()));
    check(same(system.force_key, map.value("encForceKey", 0)));
    check(same(system.dmr_overrides_path, map.value("dmrChanOverridesPath").toString()));
    check(system.signal_search == map.value("signalSearch").toBool());
}

void
check_scan_list(const QVariantMap& map) {
    const dsd_session::ScanListInput list = dsd_qt::scan_list_input(map);
    check_tuner(list.tuner, map);
    check(same(list.file_path, map.value("filePath").toString()));
    check(same(list.group_csv, map.value("groupCsvPath").toString()));
    check(same(list.source_csv, map.value("srcCsvPath").toString()));
    check(same(list.gain_text, map.value("gainDb", -1).toString()));
    check(same(list.bandwidth_text, map.value("bandwidthKhz", -1).toString()));
    check(same(list.bias_text, map.value("biasTee", -1).toString()));
    check(same(list.dwell_ms, map.value("defaultDwellMs")));
    check(same(list.hold_ms, map.value("defaultHoldMs")));
    check(same(list.dwell_text, map.value("defaultDwellMs").toString()));
    check(same(list.hold_text, map.value("defaultHoldMs").toString()));
    check(list.voice_only == map.value("voiceOnly").toBool());
    check(list.skip_silent == map.value("skipSilent").toBool());
}

/* Both readings of a record whose field @p key holds @p value. */
void
check_field(const QString& key, const QVariant& value) {
    g_subject = key + QStringLiteral(" = ") + QString::fromLatin1(value.typeName()) + QStringLiteral(" \"")
                + value.toString() + QStringLiteral("\"");
    check_system({{key, value}});
    check_scan_list({{key, value}});
}

/* A value of each type a record can hold, and texts that numbers and yes or no fields read differently. */
QVariantList
typed_values() {
    QVariantHash flagged{{"decodeFlag", "-fs"}, {"modulation", 1}};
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
            1e20,
            std::numeric_limits<double>::infinity(),
            1234.5F,
            "",
            "0",
            "1",
            " 001234 ",
            "+5",
            "5.0",
            "1e3",
            "65536",
            "false",
            "yes",
            "rtltcp",
            QString(QChar(0xD800)),
            QByteArray("1234"),
            QByteArray("rtltcp"),
            QByteArray(),
            QUrl("1"),
            QStringList{"1"},
            QStringList{"--a", ""},
            QVariantList{1, "b", QVariantMap{{"enabled", true}}},
            QVariantMap{},
            QVariantMap{{"other", 1}, {"serial", 5}},
            QVariant::fromValue(flagged),
            QVariant::fromValue(QVariantHash{{"modulation", "2"}})};
}

void
test_every_field_of_every_type() {
    const QStringList fields{"sourceType",
                             "host",
                             "port",
                             "rtlSerial",
                             "airspy",
                             "gainDb",
                             "bandwidthKhz",
                             "biasTee",
                             "ppm",
                             "freqMhz",
                             "appReceiver",
                             "name",
                             "filePath",
                             "hangtime",
                             "extraArgs",
                             "decodeFlag",
                             "trunking",
                             "chanCsvPath",
                             "groupCsvPath",
                             "keyCsvPath",
                             "keyCsvHex",
                             "srcCsvPath",
                             "encKeyType",
                             "p25BandplanCsvPath",
                             "encKeyValue",
                             "encForceKey",
                             "radioSettings",
                             "signalSearch",
                             "dmrChanOverridesPath",
                             "searchRanges",
                             "keysHexCsvPath",
                             "keysDecCsvPath",
                             "dmrTgKeyCsvPath",
                             "decryptionProtocol",
                             "decryptionProfileRef",
                             "decryptionLegacy",
                             "dmrTgKeyClear",
                             "decryptionForce",
                             "decryptionClearKeys",
                             "decryptionVendorArgs",
                             "decryptionSelectionMode",
                             "defaultDwellMs",
                             "defaultHoldMs",
                             "voiceOnly",
                             "skipSilent"};
    g_subject = QStringLiteral("no field");
    check_system({});
    check_scan_list({});
    for (const QVariant& value : typed_values()) {
        for (const QString& field : fields) {
            check_field(field, value);
        }
        for (const char* key : dsd_session::kAirspyKeys) {
            check_field("airspy", QVariantMap{{key, value}});
        }
        for (const char* key : {"decodeFlag", "modulation", "squelch", "other"}) {
            check_field("radioSettings", QVariantMap{{key, value}});
        }
        for (const char* key : {"enabled", "name", "startMHz", "endMHz"}) {
            check_field("searchRanges", QVariantList{QVariantMap{{key, value}}, QVariantMap{}});
        }
    }
}

/* The readings that are easy to get wrong, as plain values. */
void
test_named_tuner_cases() {
    using dsd_qt::scan_list_input;
    using dsd_qt::system_input;
    g_subject = QStringLiteral("named tuner case");

    const auto bytes = system_input({{"sourceType", QByteArray("rtltcp")},
                                     {"port", QByteArray("001234")},
                                     {"airspy", QVariantMap{{"serial", QByteArray("0123456789ABCDEF")}}}});
    check(bytes.tuner.source == u"rtltcp" && !bytes.tuner.source_is_text);
    check(bytes.tuner.port.valid && bytes.tuner.port.number == 1234);
    check(bytes.tuner.airspy.settings[0].present && !bytes.tuner.airspy.serial_is_text);
    check(!bytes.tuner.airspy.settings[1].present);

    const auto port = [](const QVariant& value) { return system_input({{"port", value}}).tuner.port; };
    check(port(QVariant::fromValue(static_cast<short>(1234))).valid);
    check(!port(70000).valid && port(70000).number == 70000);
    check(!port(true).valid && port(true).number == 1);
    check(!port("+5").valid && port("+5").number == 5);

    check(scan_list_input({}).gain_text == u"-1");
    check(scan_list_input({{"gainDb", QVariant()}}).gain_text.empty());
}

void
test_named_cases() {
    using dsd_qt::system_input;
    g_subject = QStringLiteral("named case");

    check(system_input({}).force_key.valid && system_input({}).force_key.value == 0);
    check(!system_input({{"encForceKey", QVariant::fromMetaType(QMetaType::fromType<std::nullptr_t>())}})
               .force_key.valid);
    check(!system_input({}).profile.force.valid);

    for (const QVariant& one : {QVariant(QUrl("1")), QVariant(QStringList{"1"})}) {
        const auto radio = system_input({{"radioSettings", QVariantMap{{"modulation", one}}}}).radio;
        check(radio.is_map && radio.modulation.text == u"1" && radio.modulation_number == 0);
    }
    const auto hash = [](const QVariantHash& settings) {
        return system_input({{"radioSettings", QVariant::fromValue(settings)}}).radio;
    };
    check(hash({{"decodeFlag", "-fs"}}).is_map);
    check(hash({{"squelch", "off"}}).given && !hash({{"squelch", "off"}}).is_map);

    check(system_input({{"decryptionVendorArgs", "--a b"}}).profile.vendor_args == std::vector<Text>{u"--a b"});
    /* A text is a list of its characters to Qt, a list of texts one of texts: rows with nothing in them. */
    for (const QVariant& two : {QVariant("ab"), QVariant(QStringList{"Range", "Other"})}) {
        const auto rows = system_input({{"searchRanges", two}}).search_ranges;
        check(rows.size() == 2 && !rows[0].enabled && rows[0].name.empty() && !rows[0].start_mhz.valid);
    }
}

/* ---- Questions that read a part of a record ---- */

/* The window asks some rules about a few fields of a record, without reading the rest, or answers from the record
   itself. The answer is the plan's for the whole record. */

QString
sentence(MessageId id) {
    return QString::fromUtf8(dsd_session::message_source(id));
}

/* Whether @p a holds what @p b does, each value of the same type and null only where the other is: QVariant's == takes 1
   for true and "5" for 5. */
bool
same_record(const QVariantMap& a, const QVariantMap& b) {
    return a.keys() == b.keys()
           && std::equal(a.cbegin(), a.cend(), b.cbegin(), [](const QVariant& x, const QVariant& y) {
                  return x.metaType() == y.metaType() && x == y && x.toString().isNull() == y.toString().isNull();
              });
}

/* The receiver that goes in the place of the record's own: the same fields as the plan writes. */
void
check_applied(const QVariantMap& map, const dsd_qt::AppReceiver& receiver, const dsd_session::AppReceiver& plan) {
    dsd_session::ScanListInput list = dsd_qt::scan_list_input(map);
    const bool applied = dsd_session::apply_app_receiver(&list, plan);
    const QVariantMap out = dsd_qt::session_args_apply_app_receiver(map, receiver);
    check(applied != same_record(out, map));
    const dsd_session::ScanListInput read = dsd_qt::scan_list_input(out);
    const dsd_session::TunerInput& actual = read.tuner;
    const dsd_session::TunerInput& expected = list.tuner;
    check(read.bias_text == list.bias_text);
    check(actual.source == expected.source && actual.source_is_text == expected.source_is_text);
    check(actual.host == expected.host && actual.rtl_serial == expected.rtl_serial && actual.ppm == expected.ppm);
    check(actual.port.valid == expected.port.valid && actual.port.number == expected.port.number);
    check(actual.bias_tee.is_bool == expected.bias_tee.is_bool && actual.bias_tee.on == expected.bias_tee.on);
    check(actual.bias_tee.number.valid == expected.bias_tee.number.valid);
    check(actual.bias_tee.number.value == expected.bias_tee.number.value);
    check(actual.app_receiver == expected.app_receiver);
    check(actual.gain_db.value == expected.gain_db.value && actual.freq_mhz == expected.freq_mhz);
    check(actual.airspy.serial_is_text == expected.airspy.serial_is_text);
    check(actual.airspy.gain_mode == expected.airspy.gain_mode);
    for (std::size_t i = 0; i < dsd_session::kAirspyKeyCount; ++i) {
        check(actual.airspy.settings[i].present == expected.airspy.settings[i].present);
        check(actual.airspy.settings[i].text == expected.airspy.settings[i].text);
    }
}

/* The receiver a start opens. */
void
check_opened(const QVariantMap& map, const dsd_session::SystemInput& system) {
    const dsd_session::OpenedReceiver plan = dsd_session::opened_receiver(system);
    const QVariantMap opened = dsd_qt::session_args_receiver_of_map(map);
    const bool airspy = plan.source == u"airspy";
    check(same(plan.source, opened.value("kind").toString()) && same(plan.host, opened.value("host").toString()));
    check(same(plan.serial, airspy ? opened.value("airspy").toMap().value("serial").toString()
                                   : opened.value("rtlSerial").toString()));
    check(plan.port == opened.value("port").toInt());
    check(plan.file_path.present == opened.contains("filePath"));
    check(same(plan.file_path.text, opened.value("filePath").toString()));
}

void
check_questions(const QVariantMap& map) {
    const dsd_session::SystemInput system = dsd_qt::system_input(map);
    const dsd_session::ScanListInput list = dsd_qt::scan_list_input(map);
    check_opened(map, system);
    check(same(dsd_session::receiver_identity(system.tuner, system.file_path), dsd_qt::receiver_identity(map)));
    check(dsd_session::profile_compatible(system) == dsd_qt::session_args_profile_compatible(map));
    check(sentence(dsd_session::airspy_error(system.tuner.airspy))
          == dsd_qt::app_receiver_airspy_error(map.value("airspy").toMap()));
    check(sentence(dsd_session::airspy_ranges_error(system.search_ranges).id).isEmpty()
          == (dsd_qt::session_args_airspy_ranges_error(map.value("searchRanges").toList())
              == dsd_session::SessionArgsError::None));
    for (const bool tetra : {false, true}) {
        check(dsd_session::scan_bandwidth_khz(list.tuner, tetra, 24)
              == dsd_qt::session_args_scan_list_bandwidth_khz(map, tetra, 24));
        check(sentence(dsd_session::scan_rate_error(list.tuner, tetra, 24))
              == dsd_qt::session_args_scan_list_rate_error(map, tetra, 24));
    }
    for (const char* kind : {"", "usb", "airspy", "rtltcp"}) {
        for (const bool damaged : {false, true}) {
            if (damaged && *kind != 'u') {
                continue;
            }
            dsd_qt::SessionArgPrefs window;
            window.appReceiver.kind = QString::fromLatin1(kind);
            window.appReceiver.damaged = damaged;
            window.appReceiver.rtlSerial = QStringLiteral("Z9");
            window.appReceiver.host = QStringLiteral("192.0.2.9");
            window.appReceiver.airspy = {{"serial", "0123456789ABCDEF"}, {"gain_mode", "Manual"}};
            window.extraArgs = QStringLiteral("-F x");
            dsd_session::StartPrefs plan;
            plan.app_receiver.kind = dsd_qt::to_text(window.appReceiver.kind);
            plan.app_receiver.damaged = damaged;
            plan.app_receiver.rtl_serial = u"Z9";
            plan.app_receiver.host = u"192.0.2.9";
            plan.app_receiver.airspy = dsd_qt::airspy_input(window.appReceiver.airspy);
            plan.extra_args = u"-F x";
            check_applied(map, window.appReceiver, plan.app_receiver);
            check(dsd_session::app_receiver_applies(system.tuner.source, plan.app_receiver)
                  == dsd_qt::session_args_app_receiver_applies(map, window.appReceiver));
            check(dsd_session::scan_receiver_error(list.tuner, plan)
                  == dsd_qt::session_args_scan_preflight_error(map, window));
            dsd_session::SystemInput started = system;
            (void)dsd_session::apply_app_receiver(&started.tuner, plan.app_receiver);
            for (const char16_t* extras : {u"", u"-F"}) {
                window.extraArgs = dsd_qt::to_qstring(extras);
                check(sentence(dsd_session::capture_route_error(started, extras))
                      == dsd_qt::session_args_capture_route_error(map, window));
            }
        }
    }
}

void
test_questions_about_parts() {
    static const QStringList kFields{"sourceType",
                                     "host",
                                     "port",
                                     "rtlSerial",
                                     "filePath",
                                     "airspy",
                                     "biasTee",
                                     "gainDb",
                                     "bandwidthKhz",
                                     "appReceiver",
                                     "decryptionProtocol",
                                     "decodeFlag",
                                     "extraArgs",
                                     "decryptionLegacy",
                                     "searchRanges",
                                     "ppm"};
    for (const char* source : {"usb", "airspy", "rtltcp", "file"}) {
        const QVariantMap record{{"sourceType", source},
                                 {"host", " radio.example "},
                                 {"port", 5},
                                 {"rtlSerial", "B2"},
                                 {"filePath", "a.wav"},
                                 {"decodeFlag", "-fs"},
                                 {"decryptionProtocol", "p25"},
                                 {"airspy", QVariantMap{{"serial", "0"}}}};
        g_subject = QStringLiteral("questions about ") + QLatin1String(source);
        check_questions(record);
        for (const QString& field : kFields) {
            QVariantMap other = record;
            other.remove(field);
            g_subject = QStringLiteral("questions without ") + field;
            check_questions(other);
            for (const QVariant& value : typed_values()) {
                g_subject = QStringLiteral("questions with %1 of type %2").arg(field, QLatin1String(value.typeName()));
                other.insert(field, value);
                check_questions(other);
            }
        }
    }
}

/* What a program without Qt starts with, unless it says otherwise, is what the window starts with. */
void
test_default_settings() {
    g_subject = QStringLiteral("default settings");
    const dsd_qt::SessionArgPrefs window;
    const dsd_session::StartPrefs plan;
    check(plan.gain_db == window.gainDb && plan.ppm == window.ppm && plan.bandwidth_khz == window.bandwidthKhz);
    check(plan.bias_tee == window.biasTee && plan.skip_encrypted == window.skipEncrypted);
    check(plan.persist_lockouts == window.persistTgLockouts && plan.auto_ppm == window.autoPpm);
    check(plan.relaxed_crc == window.relaxedCrc);
    check(dsd_double_same_bits(plan.hangtime_sec, window.hangtimeSec) != 0);
    check(same(plan.extra_args, window.extraArgs) && same(plan.squelch_default, window.squelchDefault));
    check(plan.record_calls == window.recordCalls && plan.record_unknown_only == window.recordUnknownOnly);
    check(plan.analog_max_gap_ms == window.analogMaxGapMs && plan.analog_preroll_ms == window.analogPrerollMs);
    check(same(plan.recording_folder, window.recordingFolder));
    check(plan.recording_unavailable == window.recordingUnavailable);
    check(same(plan.iq_capture_path, window.iqCapturePath) && plan.iq_capture_max_mb == window.iqCaptureMaxMb);
    check(same(plan.app_receiver.kind, window.appReceiver.kind) && plan.app_receiver.port == window.appReceiver.port);
    check(plan.app_receiver.damaged == window.appReceiver.damaged);
    check(plan.check_structure == window.checkStructure && plan.desktop_window == window.desktopWindow);
}

} // namespace

int
main() {
    test_every_code_unit();
    test_number_edges();
    test_random_texts();
    test_random_bytes();
    test_written_numbers();
    test_every_field_of_every_type();
    test_named_tuner_cases();
    test_named_cases();
    test_questions_about_parts();
    test_default_settings();
    (void)std::printf("session input matches Qt\n");
    return 0;
}
