// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "stored_record_cases.h"

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <iterator>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "json_store.h"
#include "session_input_qt.h"

namespace stored_record_test {

namespace {

int g_failures = 0;

/* Values of every type for any field. */
const std::vector<const char*>&
odd_values() {
    static const std::vector<const char*> values{"null",
                                                 "true",
                                                 "false",
                                                 "0",
                                                 "1",
                                                 "-1",
                                                 "2",
                                                 "3",
                                                 "49",
                                                 "50",
                                                 "-7",
                                                 "1.0",
                                                 "1e2",
                                                 "0.6",
                                                 "-0.6",
                                                 "2.5",
                                                 "-2.5",
                                                 "1.4",
                                                 "1234.6",
                                                 "-0",
                                                 "0.0",
                                                 "\"\"",
                                                 "\"0\"",
                                                 "\"1\"",
                                                 "\"false\"",
                                                 "\"FALSE\"",
                                                 "\"no\"",
                                                 "\"5\"",
                                                 "\" 5 \"",
                                                 "\"5.0\"",
                                                 "\"1e3\"",
                                                 "\"-1\"",
                                                 "\"+7\"",
                                                 "\"001234\"",
                                                 "\"70000\"",
                                                 "\"off\"",
                                                 "\"abc\"",
                                                 "\"a\\nb\"",
                                                 "\"\\u0000\"",
                                                 "\"\\ud800x\"",
                                                 "\"\\ud83d\\ude00\"",
                                                 "\"5\\u0000\"",
                                                 "\"\\u00a05\"",
                                                 "\"\\u00e9\\/\"",
                                                 "[]",
                                                 "[1]",
                                                 "[null,\"a\"]",
                                                 "{}",
                                                 "{\"a\":1}",
                                                 "\"9223372036854775808\"",
                                                 "\"4294967297\""};
    return values;
}

/* Numbers beyond int, for the fields that hold no wider one. */
const std::vector<const char*>&
wide_values() {
    static const std::vector<const char*> values{
        "4294967297",           "-2147483649", "2147483648", "9223372036854775807", "9223372036854775808",
        "-9223372036854775809", "1e20",        "-1.5e300",   "9007199254740993",    "1234567890123456.5"};
    return values;
}

const char*
one_of(Random& random, const std::vector<const char*>& values) {
    return values.at(random.below(values.size()));
}

const char*
value_for(Random& random, const FieldCases& field) {
    if (random.percent(75)) {
        return one_of(random, field.usual);
    }
    if (!field.older.empty() && random.percent(40)) {
        return one_of(random, field.older);
    }
    if (!field.no_wide && random.percent(25)) {
        return one_of(random, wide_values());
    }
    const char* const odd = one_of(random, odd_values());
    return field.is_list && (odd[0] == '"' || odd[0] == '{') ? "null" : odd;
}

/* A name as it is or with its first character escaped. */
QByteArray
name_text(Random& random, const QByteArray& name) {
    if (!random.percent(5)) {
        return '"' + name + '"';
    }
    return "\"\\u00" + QByteArray::number(name.at(0), 16) + name.mid(1) + '"';
}

QByteArray
blank(Random& random) {
    static const char* const kBlanks[] = {"", "", "", "", " ", "\n  ", "\t", "\r\n"};
    return kBlanks[random.below(std::size(kBlanks))];
}

void
append_member(Random& random, QByteArray* out, const QByteArray& name, const QByteArray& value) {
    if (out->size() > 1) {
        *out += ',';
    }
    *out += blank(random);
    *out += name_text(random, name);
    *out += blank(random);
    *out += ':';
    *out += blank(random);
    *out += value;
    *out += blank(random);
}

QVariantMap
without(const QVariantMap& map, const QStringList& keys) {
    QVariantMap out = map;
    for (const QString& key : keys) {
        out.remove(key);
    }
    return out;
}

} // namespace

void
fail_at(int line, const char* what, const QString& detail) {
    ++g_failures;
    if (g_failures <= 40) {
        DSD_FPRINTF(stderr, "FAIL (line %d): %s %s\n", line, what, detail.toUtf8().constData());
    }
}

int
failures() {
    return g_failures;
}

void
expect_same_facts_at(int line, const Facts& ours, const Facts& windows, const char* what, const QByteArray& text) {
    if (ours == windows) {
        return;
    }
    QStringList details = differing(ours, windows);
    for (QString& detail : details) {
        detail =
            QStringLiteral("%1: %2 against the window's %3").arg(detail, ours.value(detail), windows.value(detail));
    }
    fail_at(line, what, details.join(QLatin1String("; ")) + QLatin1Char('\n') + QString::fromUtf8(text));
}

QByteArray
record_text(Random& random, const std::vector<FieldCases>& fields, const QByteArray& uid) {
    std::vector<const FieldCases*> order;
    for (const FieldCases& field : fields) {
        if (random.percent(75)) {
            order.push_back(&field);
        }
    }
    for (std::size_t i = order.size(); i > 1; --i) {
        std::swap(order[i - 1], order[random.below(i)]);
    }
    QByteArray out = "{";
    if (!uid.isEmpty()) {
        append_member(random, &out, "uid", uid);
    }
    for (const FieldCases* field : order) {
        if (random.percent(3)) { // the first of two names never counts
            append_member(random, &out, field->key, one_of(random, odd_values()));
        }
        append_member(random, &out, field->key, value_for(random, *field));
    }
    if (random.percent(20)) {
        const char* const name = random.percent(50) ? "zNew" : "Another";
        append_member(random, &out, name, one_of(random, odd_values()));
    }
    return out + '}';
}

QVariantMap
edit_of(Random& random, const std::vector<FieldCases>& fields) {
    QVariantMap out;
    const std::size_t count = 1 + random.below(4);
    for (std::size_t i = 0; i < count; ++i) {
        const FieldCases& field = fields.at(random.below(fields.size()));
        const QByteArray value = one_of(random, field.usual);
        out.insert(QLatin1String(field.key), map_of("{\"v\":" + value + '}').value(QStringLiteral("v")));
    }
    return out;
}

dsd_library::Fields
fields_of(const QByteArray& text) {
    // The settings are one object, which any other record is too.
    const std::vector<dsd_library::Row> rows = split(dsd_library::Store::Settings, text);
    EXPECT(rows.size() == 1, "one object", QString::fromUtf8(text));
    return rows.empty() ? dsd_library::Fields() : rows.front().fields;
}

dsd_library::Fields
fields_of(const QVariantMap& map) {
    return fields_of(QJsonDocument(QJsonObject::fromVariantMap(map)).toJson(QJsonDocument::Compact));
}

QVariantMap
map_of(const QByteArray& text) {
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(text, &error);
    EXPECT(document.isObject(), "a test's own JSON", error.errorString() + QString::fromUtf8(text));
    return document.object().toVariantMap();
}

QByteArray
rewritten(const QByteArray& array_text) {
    QJsonArray out;
    const QJsonArray array = QJsonDocument::fromJson(array_text).array();
    for (const auto& value : array) {
        out.append(QJsonObject::fromVariantMap(value.toObject().toVariantMap()));
    }
    return QJsonDocument(out).toJson(QJsonDocument::Compact);
}

QByteArray
joined(dsd_library::Store store, const std::vector<dsd_library::Row>& rows) {
    const dsd_library::Json text = dsd_library::join_rows(store, rows);
    return QByteArray(text.data(), static_cast<qsizetype>(text.size()));
}

std::vector<dsd_library::Row>
split(dsd_library::Store store, const QByteArray& text) {
    return dsd_library::split_rows(store, text.constData(), static_cast<std::size_t>(text.size()), "0a0a").rows;
}

void
write_store(const char* name, const QByteArray& text) {
    const QString path = dsd_qt::json_store_path(QString::fromLatin1(name));
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    EXPECT(file.open(QIODevice::WriteOnly) && file.write(text) == text.size(), "a store is written");
}

QByteArray
read_store(const char* name) {
    QFile file(dsd_qt::json_store_path(QString::fromLatin1(name)));
    EXPECT(file.open(QIODevice::ReadOnly), "a store is read");
    return file.readAll();
}

/* ---- Facts ---- */

QString
fact(const QString& text) {
    return QLatin1Char('"') + text + QLatin1Char('"');
}

QString
fact(const dsd_session::Text& text) {
    return fact(dsd_qt::to_qstring(text));
}

QString
fact(bool value) {
    return value ? QStringLiteral("yes") : QStringLiteral("no");
}

QString
fact(std::int64_t value) {
    return QString::number(value);
}

QString
fact(double value) {
    return QString::number(value + 0.0, 'g', 17); // -0 is 0
}

QString
fact(const dsd_session::OptionalInt& value) {
    return value.valid ? QString::number(value.value) : QStringLiteral("none");
}

QString
fact(const dsd_session::OptionalText& value) {
    return value.present ? fact(value.text) : QStringLiteral("left out");
}

QString
fact(const dsd_session::AirspyInput& airspy) {
    QString out = QStringLiteral("mode %1, serial text %2").arg(fact(airspy.gain_mode), fact(airspy.serial_is_text));
    for (std::size_t i = 0; i < dsd_session::kAirspyKeyCount; ++i) {
        out += QStringLiteral(", %1 %2").arg(QLatin1String(dsd_session::kAirspyKeys[i]), fact(airspy.settings[i]));
    }
    return out;
}

namespace {

Facts
tuner_facts(const dsd_session::TunerInput& tuner) {
    return {{QStringLiteral("source"), fact(tuner.source)},
            {QStringLiteral("source_is_text"), fact(tuner.source_is_text)},
            {QStringLiteral("host"), fact(tuner.host)},
            {QStringLiteral("port.valid"), fact(tuner.port.valid)},
            {QStringLiteral("port.number"), QString::number(tuner.port.number)},
            {QStringLiteral("rtl_serial"), fact(tuner.rtl_serial)},
            {QStringLiteral("airspy"), fact(tuner.airspy)},
            {QStringLiteral("gain_db"), fact(tuner.gain_db)},
            {QStringLiteral("bandwidth_khz"), fact(tuner.bandwidth_khz)},
            {QStringLiteral("bias_tee.is_bool"), fact(tuner.bias_tee.is_bool)},
            {QStringLiteral("bias_tee.on"), fact(tuner.bias_tee.on)},
            {QStringLiteral("bias_tee.number"), fact(tuner.bias_tee.number)},
            {QStringLiteral("ppm"), fact(tuner.ppm)},
            {QStringLiteral("freq_mhz"), fact(tuner.freq_mhz)},
            {QStringLiteral("app_receiver"), fact(tuner.app_receiver)}};
}

QString
profile_fact(const dsd_session::ProfileInput& profile) {
    const QString values =
        QStringLiteral("force %1, legacy %2, map clear %3, keys clear %4")
            .arg(fact(profile.force), fact(profile.legacy), fact(profile.dmr_tg_key_clear), fact(profile.clear_keys));
    const QString texts =
        QStringLiteral(", %1, %2, %3, %4, %5, %6, vendor:")
            .arg(fact(profile.protocol), fact(profile.mode), fact(profile.reference), fact(profile.keys_hex_csv),
                 fact(profile.keys_dec_csv), fact(profile.dmr_tg_key_csv));
    return std::accumulate(profile.vendor_args.begin(), profile.vendor_args.end(), values + texts,
                           [](const QString& facts, const dsd_session::Text& argument) {
                               return facts + QLatin1Char(' ') + fact(argument);
                           });
}

} // namespace

Facts
input_facts(const dsd_session::SystemInput& input) {
    Facts out = tuner_facts(input.tuner);
    out.insert({{QStringLiteral("name"), fact(input.name)},
                {QStringLiteral("file_path"), fact(input.file_path)},
                {QStringLiteral("hangtime"), fact(input.hangtime)},
                {QStringLiteral("extra_args"), fact(input.extra_args)},
                {QStringLiteral("decode_flag"), fact(input.decode_flag)},
                {QStringLiteral("trunking"), fact(input.trunking)},
                {QStringLiteral("channel_csv"), fact(input.channel_csv)},
                {QStringLiteral("group_csv"), fact(input.group_csv)},
                {QStringLiteral("key_csv"), fact(input.key_csv)},
                {QStringLiteral("key_csv_hex"), fact(input.key_csv_hex)},
                {QStringLiteral("bandplan_csv"), fact(input.bandplan_csv)},
                {QStringLiteral("source_csv"), fact(input.source_csv)},
                {QStringLiteral("key_type"), fact(input.key_type)},
                {QStringLiteral("key_value"), fact(input.key_value)},
                {QStringLiteral("force_key"), fact(input.force_key)},
                {QStringLiteral("profile"), profile_fact(input.profile)},
                {QStringLiteral("radio.given"), fact(input.radio.given)},
                {QStringLiteral("radio.is_map"), fact(input.radio.is_map)},
                {QStringLiteral("radio.unknown_key"), fact(input.radio.unknown_key)},
                {QStringLiteral("radio.decode_flag"), fact(input.radio.decode_flag)},
                {QStringLiteral("radio.modulation"), fact(input.radio.modulation)},
                {QStringLiteral("radio.modulation_number"), QString::number(input.radio.modulation_number)},
                {QStringLiteral("radio.squelch"), fact(input.radio.squelch)},
                {QStringLiteral("dmr_overrides_path"), fact(input.dmr_overrides_path)},
                {QStringLiteral("signal_search"), fact(input.signal_search)},
                {QStringLiteral("search_ranges"), QString::number(input.search_ranges.size())}});
    return out;
}

Facts
input_facts(const dsd_session::ScanListInput& input) {
    Facts out = tuner_facts(input.tuner);
    out.insert({{QStringLiteral("file_path"), fact(input.file_path)},
                {QStringLiteral("group_csv"), fact(input.group_csv)},
                {QStringLiteral("source_csv"), fact(input.source_csv)},
                {QStringLiteral("gain_text"), fact(input.gain_text)},
                {QStringLiteral("bandwidth_text"), fact(input.bandwidth_text)},
                {QStringLiteral("bias_text"), fact(input.bias_text)},
                {QStringLiteral("dwell_ms"), fact(input.dwell_ms)},
                {QStringLiteral("hold_ms"), fact(input.hold_ms)},
                {QStringLiteral("dwell_text"), fact(input.dwell_text)},
                {QStringLiteral("hold_text"), fact(input.hold_text)},
                {QStringLiteral("voice_only"), fact(input.voice_only)},
                {QStringLiteral("skip_silent"), fact(input.skip_silent)}});
    return out;
}

QStringList
differing(const Facts& a, const Facts& b) {
    QStringList out;
    for (auto it = a.cbegin(); it != a.cend(); ++it) {
        if (b.value(it.key()) != it.value()) {
            out.append(it.key());
        }
    }
    return out;
}

QStringList
differing(dsd_library::Store store, const dsd_library::Fields& a, const dsd_library::Fields& b) {
    QStringList out;
    for (const dsd_session::Text& key : dsd_library::differing_fields(store, a, b)) {
        out.append(dsd_qt::to_qstring(key));
    }
    out.sort();
    return out;
}

QStringList
differing_unknown(const QVariantMap& a, const QVariantMap& b, const QMap<QString, QStringList>& known) {
    const auto text = [](const QVariant& value) {
        return QJsonDocument(QJsonArray{QJsonValue::fromVariant(value)}).toJson(QJsonDocument::Compact);
    };
    QStringList out;
    QVariantMap all = a;
    all.insert(b);
    for (auto it = all.cbegin(); it != all.cend(); ++it) {
        const QString& key = it.key();
        const auto members = known.constFind(key);
        if (members == known.cend()) {
            if (a.contains(key) != b.contains(key) || text(a.value(key)) != text(b.value(key))) {
                out.append(key);
            }
        } else if (!members->isEmpty()
                   && text(without(a.value(key).toMap(), *members)) != text(without(b.value(key).toMap(), *members))) {
            out.append(key);
        }
    }
    return out;
}

/* ---- Pairs and edits ---- */

QStringList
window_differing(const StoreCase& store, const Facts& a, const Facts& b, const QByteArray& text_a,
                 const QByteArray& text_b) {
    QStringList out = differing(a, b) + differing_unknown(map_of(text_a), map_of(text_b), store.known);
    out.sort();
    out.removeDuplicates();
    return out;
}

void
check_pair(const StoreCase& store, const Facts& a, const Facts& b, const QByteArray& text_a, const QByteArray& text_b) {
    const QString expected = window_differing(store, a, b, text_a, text_b).join(QLatin1Char(','));
    const QString found = differing(store.store, fields_of(text_a), fields_of(text_b)).join(QLatin1Char(','));
    const QString turned = differing(store.store, fields_of(text_b), fields_of(text_a)).join(QLatin1Char(','));
    EXPECT(found == expected && turned == expected, "two records",
           QStringLiteral("%1; %2 against the window's %3; ").arg(found, turned, expected)
               + QString::fromUtf8(text_a + " and " + text_b));
}

dsd_library::Fields
edited(dsd_library::Store store, const dsd_library::Fields& fields, const dsd_library::Fields& draft) {
    dsd_library::Fields out = fields;
    for (const auto& field : draft) {
        out[field.first] = field.second;
    }
    dsd_library::settle(store, fields, draft, &out);
    return out;
}

namespace {

/* Saves the edits @p applied into @p ours, loads both sides again and compares: @p window and @p window_text are what the
   window made of them. */
void
check_saved(const StoreCase& store, const std::vector<QVariantMap>& applied, const std::vector<Facts>& window,
            const QByteArray& window_text, OurStore* ours) {
    std::vector<QByteArray> texts;
    std::vector<QStringList> kept;
    for (std::size_t i = 0; i < applied.size(); ++i) {
        const QByteArray before = joined(dsd_library::Store::Settings, {ours->rows[i]});
        const QByteArray edit = QJsonDocument(QJsonObject::fromVariantMap(applied[i])).toJson(QJsonDocument::Compact);
        texts.push_back(before + " with " + edit);
        kept.emplace_back();
        if (applied[i].isEmpty()) {
            continue;
        }
        QVariantMap plain = map_of(before);
        plain.insert(applied[i]);
        ours->rows[i].fields = edited(store.store, ours->rows[i].fields, fields_of(applied[i]));
        kept.back() =
            differing_unknown(plain, map_of(joined(dsd_library::Store::Settings, {ours->rows[i]})), store.known);
    }
    const QByteArray our_text = joined(store.store, ours->rows);
    write_store(store.file, our_text);
    ours->rows = split(store.store, our_text);
    const std::vector<Facts> back = store.window();
    std::vector<dsd_library::Row> as_window = ours->rows;
    const std::vector<dsd_library::Row> windows = split(store.store, window_text);
    for (std::size_t i = 0; i < applied.size(); ++i) {
        expect_same_facts_at(__LINE__, store.ours(ours->rows[i].fields), window[i], "a saved record, read here",
                             texts[i]);
        expect_same_facts_at(__LINE__, back[i], window[i], "a saved record, read by the window", texts[i]);
        for (const QString& key : kept[i]) {
            as_window[i].fields[dsd_qt::to_text(key)] = windows[i].fields.at(dsd_qt::to_text(key));
        }
    }
    const QByteArray text = joined(store.store, as_window);
    EXPECT(!ours->by_window || text == window_text, "a saved file, byte for byte",
           QString::fromUtf8(text + " against " + window_text));
}

} // namespace

void
check_edits(const StoreCase& store, const std::vector<QVariantMap>& edits, std::vector<OurStore>* stores) {
    const std::vector<QVariantMap> applied = store.window_edit(edits);
    const std::vector<Facts> window = store.window();
    const QByteArray window_text = read_store(store.file);
    for (OurStore& ours : *stores) {
        check_saved(store, applied, window, window_text, &ours);
    }
    write_store(store.file, window_text);
}

void
check_two_edits(const StoreCase& store, const std::vector<dsd_library::Row>& rows,
                const std::vector<QVariantMap>& first, const std::vector<QVariantMap>& second) {
    std::vector<OurStore> stores{{rows, false}};
    check_edits(store, first, &stores);
    stores.push_back({split(store.store, read_store(store.file)), true});
    check_edits(store, second, &stores);
}

} // namespace stored_record_test
