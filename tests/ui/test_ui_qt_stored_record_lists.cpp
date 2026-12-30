// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief The scan lists and the settings of UI_QT_STORED_RECORD (test_ui_qt_stored_record.cpp). */

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1Char>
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
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>

#include "app_prefs.h"
#include "app_receiver.h"
#include "scan_lists_model.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "stored_record_cases.h"

namespace stored_record_test {

namespace {

using dsd_library::Fields;
using dsd_library::Row;
using dsd_library::Store;
using dsd_library::StoredScanEntry;
using dsd_library::StoredScanList;
using dsd_library::StoredSettings;
using dsd_qt::AppPrefs;
using dsd_qt::ScanListsModel;

QString
name_of(const QByteArray& text) {
    return QString::fromUtf8(text);
}

QString
key_of(const char* key) {
    return QString::fromLatin1(key);
}

/* ---- Scan lists ---- */

constexpr const char* kListFile = "scan_lists.json";

/* U# stands for a text of the record's own, so that no two lists of a file share a target. */
const std::vector<FieldCases>&
list_fields() {
    static const std::vector<FieldCases> fields{
        {"name", {"\"List One\"", "\"\""}, {"5"}},
        {"sourceType", {"\"usb\"", "\"airspy\"", "\"rtltcp\"", "\"udp\"", "\"file\""}, {"null"}},
        {"host", {"\"radio.example\"", "\"\""}},
        {"port", {"1234", "7355"}, {"\"001234\"", "\"\\u00a01234\"", "\" 1234 \"", "1234.6", "true", "65536", "null"}},
        {"airspy",
         {"{}", "{\"serial\":\"0A0A0B0B0C0C0D0D\"}"},
         {"{\"serial\":12,\"new\":1}", "{\"gain_mode\":\"MANUAL\"}"}},
        {"rtlSerial", {"\"\"", "\"00000001\""}},
        {"gainDb", {"-1", "0", "49"}, {"\"5\"", "5.4", "50", "null"}},
        {"ppm", {"\"\"", "\"2\""}},
        {"bandwidthKhz", {"-1", "48"}, {"\"48\"", "null"}},
        {"biasTee", {"-1", "0", "1"}, {"true", "false", "\"true\"", "\"1\"", "0.9", "\"0.9\"", "null"}},
        {"voiceOnly", {"false", "true"}},
        {"skipSilent", {"false", "true"}},
        {"defaultDwellMs", {"0", "3000"}, {"\"3000\"", "2.6"}},
        {"defaultHoldMs", {"0", "1200"}, {"\"abc\""}},
        {"groupCsvPath", {"\"\"", "\"/tmp/group.csv\""}},
        {"srcCsvPath", {"\"\"", "\"/tmp/src.csv\""}},
        {"lastHeard", {"0", "1700000000"}, {"\"1700000000\""}, true},
        {"isDraft", {"false", "true"}},
        {"targetSource", {"\"entries\"", "\"csv\""}, {"\"other\"", "null"}},
        {"targetsCsvPath", {"\"\"", "\"/tmp/targets.csv\""}},
        {"entries",
         {"[]",
          "[{\"dwellMs\":0,\"enabled\":true,\"freqMhz\":\"851.0125\",\"gainDb\":-1,\"holdMs\":0,\"kind\":\"freq\","
          "\"modulation\":\"\",\"protocol\":\"p25\",\"uid\":\"a-U#\"}]",
          "[{\"decryptionMode\":\"profile\",\"decryptionProfileUid\":\"profile-one\",\"dwellMs\":500,\"enabled\":false,"
          "\"gainDb\":20,\"holdMs\":250,\"kind\":\"system\",\"modulation\":\"c4fm\",\"systemUid\":\"0a0b\",\"uid\":\"b-"
          "U#\"},"
          "{\"dwellMs\":0,\"enabled\":true,\"gainDb\":-1,\"holdMs\":0,\"kind\":\"freq\",\"modulation\":\"\",\"name\":"
          "\"Two\","
          "\"uid\":\"a-U#\"}]"},
         {"[{\"uid\":\"a-U#\",\"new\":1}]",
          "[{\"uid\":\"a-U#\",\"new\":2,\"dwellMs\":\"500\",\"enabled\":0,\"gainDb\":true}]",
          "[{\"dwellMs\":5.0,\"holdMs\":\" 7 \"}]", "[{\"uid\":\"c-U#\"},{\"uid\":\"c-U#\"},5,null]",
          "[{\"uid\":7,\"kind\":null,\"decryptionMode\":null,\"dwellMs\":0.4,\"holdMs\":null}]"},
         true,
         true},
    };
    return fields;
}

const QStringList&
entry_members() {
    static const QStringList members{"uid",
                                     "kind",
                                     "systemUid",
                                     "name",
                                     "protocol",
                                     "freqMhz",
                                     "enabled",
                                     "dwellMs",
                                     "holdMs",
                                     "modulation",
                                     "gainDb",
                                     "decryptionMode",
                                     "decryptionProfileUid"};
    return members;
}

QMap<QString, QStringList>
known_list_fields() {
    QMap<QString, QStringList> known{{QStringLiteral("uid"), {}}};
    for (const FieldCases& field : list_fields()) {
        known.insert(key_of(field.key), {});
    }
    for (const char* key : dsd_session::kAirspyKeys) {
        known[QStringLiteral("airspy")].append(key_of(key));
    }
    return known;
}

QString
entry_fact(const QStringList& parts) {
    return QLatin1Char('{') + parts.join(QLatin1String(", ")) + QLatin1Char('}');
}

/* A text as an int, the way an entry's numbers are checked and then used. */
QString
text_number(const QVariant& value) {
    bool ok = false;
    const int number = value.toString().toInt(&ok);
    return ok ? QString::number(number) : QStringLiteral("none");
}

/* What the window has of an entry. Its uid is the stored one, @p stored: the model gives an entry without one its own.
   So are the members that nobody knows, which the model drops. */
QString
window_entry(const QVariantMap& entry, const QVariantMap& stored) {
    QVariantMap unknown = stored;
    for (const QString& member : entry_members()) {
        unknown.remove(member);
    }
    return entry_fact({fact(stored.value("uid").toString()), fact(entry.value("kind").toString()),
                       fact(entry.value("systemUid").toString()), fact(entry.value("name").toString()),
                       fact(entry.value("protocol").toString()), fact(entry.value("freqMhz").toString()),
                       fact(entry.value("enabled", true).toBool()), text_number(entry.value("dwellMs", 0)),
                       text_number(entry.value("holdMs", 0)), text_number(entry.value("gainDb", -1)),
                       fact(entry.value("modulation").toString()),
                       fact(entry.value("decryptionMode", "inherit").toString()),
                       fact(entry.value("decryptionProfileUid").toString()),
                       name_of(QJsonDocument(QJsonObject::fromVariantMap(unknown)).toJson(QJsonDocument::Compact))});
}

QString
our_entry(const StoredScanEntry& entry) {
    return entry_fact({fact(entry.uid), fact(entry.kind), fact(entry.system_uid), fact(entry.name),
                       fact(entry.protocol), fact(entry.freq_mhz), fact(entry.enabled), fact(entry.dwell_ms),
                       fact(entry.hold_ms), fact(entry.gain_db), fact(entry.modulation), fact(entry.decryption_mode),
                       fact(entry.profile_uid), name_of(joined(Store::Settings, {Row{"", {}, entry.unknown}}))});
}

/* The facts of the input that field @p key fills. */
Facts
list_facts(const dsd_session::ScanListInput& input) {
    const Facts all = input_facts(input);
    const auto of = [&all](const QStringList& names) {
        QStringList out;
        for (const QString& name : names) {
            out.append(all.value(name));
        }
        return out.join(QLatin1Char(' '));
    };
    return {{"sourceType", of({"source", "source_is_text"})},
            {"host", of({"host"})},
            {"port", of({"port.valid", "port.number"})},
            {"airspy", of({"airspy"})},
            {"rtlSerial", of({"rtl_serial"})},
            {"gainDb", of({"gain_db", "gain_text"})},
            {"ppm", of({"ppm"})},
            {"bandwidthKhz", of({"bandwidth_khz", "bandwidth_text"})},
            {"biasTee", of({"bias_tee.is_bool", "bias_tee.on", "bias_tee.number", "bias_text"})},
            {"voiceOnly", of({"voice_only"})},
            {"skipSilent", of({"skip_silent"})},
            {"defaultDwellMs", of({"dwell_ms", "dwell_text"})},
            {"defaultHoldMs", of({"hold_ms", "hold_text"})},
            {"groupCsvPath", of({"group_csv"})},
            {"srcCsvPath", of({"source_csv"})}};
}

Facts
window_facts(const QVariantMap& list, const QVariantMap& stored) {
    Facts out = list_facts(dsd_qt::scan_list_input(list));
    out.insert("name", fact(list.value("name").toString()));
    out.insert("lastHeard", QString::number(list.value("lastHeard").toLongLong()));
    out.insert("isDraft", fact(list.value("isDraft").toBool()));
    out.insert("targetSource", fact(list.value("targetSource").toString()));
    out.insert("targetsCsvPath", fact(list.value("targetsCsvPath").toString()));
    const QVariantList entries = list.value("entries").toList();
    const QVariantList stored_entries = stored.value("entries").toList();
    QStringList facts;
    for (qsizetype i = 0; i < entries.size(); ++i) {
        facts.append(window_entry(entries.at(i).toMap(), stored_entries.value(i).toMap()));
    }
    out.insert("entries", facts.join(QLatin1Char(' ')));
    return out;
}

Facts
our_facts(const StoredScanList& list) {
    Facts out = list_facts(dsd_library::scan_list_input(list));
    out.insert("name", fact(list.name));
    out.insert("lastHeard", fact(list.last_heard));
    out.insert("isDraft", fact(list.is_draft));
    out.insert("targetSource", fact(list.target_source));
    out.insert("targetsCsvPath", fact(list.targets_csv));
    QStringList facts;
    for (const StoredScanEntry& entry : list.entries) {
        facts.append(our_entry(entry));
    }
    out.insert("entries", facts.join(QLatin1Char(' ')));
    return out;
}

/* The rows of the file, whose ids are all right, without what nobody knows. */
std::vector<Facts>
window_lists() {
    const ScanListsModel model;
    std::vector<Facts> out;
    out.reserve(static_cast<std::size_t>(model.count()));
    for (int row = 0; row < model.count(); ++row) {
        out.push_back(window_facts(model.get(row), model.get(row)));
    }
    return out;
}

Facts
our_list(const Fields& fields) {
    StoredScanList list = dsd_library::read_scan_list(fields);
    for (StoredScanEntry& entry : list.entries) {
        entry.unknown.clear();
    }
    return our_facts(list);
}

const StoreCase&
list_case() {
    static const StoreCase store{Store::ScanLists,
                                 kListFile,
                                 &window_lists,
                                 [](const std::vector<QVariantMap>& edits) {
                                     ScanListsModel model;
                                     for (std::size_t i = 0; i < edits.size(); ++i) {
                                         EXPECT(edits[i].isEmpty() || model.update(static_cast<int>(i), edits[i]),
                                                "the window saves a list");
                                     }
                                     return edits;
                                 },
                                 &our_list,
                                 known_list_fields()};
    return store;
}

/* A list as a whole: what the builder gets of both, and its arguments. */
void
check_list(const QVariantMap& window, const Fields& fields, const QByteArray& text) {
    const dsd_session::ScanListInput input = dsd_library::scan_list_input(dsd_library::read_scan_list(fields));
    expect_same_facts_at(__LINE__, input_facts(input), input_facts(dsd_qt::scan_list_input(window)), "a list's input",
                         text);
    QString error;
    const QStringList window_args = dsd_qt::session_args_scan_build(
        window, QStringLiteral("851.0125"), QStringLiteral("/tmp/targets.csv"), dsd_qt::SessionArgPrefs(), &error);
    dsd_session::ScanTargets targets;
    targets.csv_paths = {u"/tmp/targets.csv"};
    targets.first_freq_mhz = u"851.0125";
    const dsd_session::ScanArgs built = dsd_session::build_scan(input, targets, dsd_session::StartPrefs());
    QStringList args;
    for (const dsd_session::Text& arg : built.args) {
        args.append(dsd_qt::to_qstring(arg));
    }
    EXPECT(args == window_args && (built.refusal.id == dsd_session::MessageId::None) == error.isEmpty(),
           "a list's arguments", name_of(text));
}

QByteArray
numbered(QByteArray text, std::size_t number) {
    return text.replace("U#", QByteArray::number(qulonglong(number)));
}

/* The ids of the lists and their entries: the model gives a new one where one is missing or was seen before. */
void
check_ids(const std::vector<Row>& rows, const ScanListsModel& model) {
    QStringList lists;
    QStringList entries;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const QVariantMap window = model.get(static_cast<int>(i));
        const QString uid = dsd_qt::to_qstring(rows[i].uid);
        EXPECT((!uid.isEmpty() && !lists.contains(uid)) == (uid == window.value("uid").toString()), "a list's id", uid);
        lists.append(uid);
        const StoredScanList list = dsd_library::read_scan_list(rows[i].fields);
        const QVariantList window_entries = window.value("entries").toList();
        for (std::size_t e = 0; e < list.entries.size(); ++e) {
            const QString id = dsd_qt::to_qstring(list.entries[e].uid);
            const QString theirs = window_entries.value(static_cast<qsizetype>(e)).toMap().value("uid").toString();
            EXPECT((!id.isEmpty() && !entries.contains(id)) == (id == theirs), "an entry's id", id);
            entries.append(id);
        }
    }
}

/* One file of generated lists, every other one the one before with an edit in it. */
void
check_generated_lists(Random& random) {
    static std::size_t number = 0;
    static const char* const kUids[] = {"\"list-U#\"", "\"list-U#\"",
                                        "\"list-U#\"", "\"list-U#\"",
                                        "\"list-U#\"", "\"list-U#\"",
                                        "\"list-1\"",  "",
                                        "null",        "5"};
    std::vector<QByteArray> texts;
    for (int i = 0; i < 20; ++i) {
        ++number;
        const QByteArray uid = kUids[random.below(10)];
        if (texts.empty() || i % 2 == 0) {
            texts.push_back(numbered(record_text(random, list_fields(), uid), number));
            continue;
        }
        QVariantMap changed = map_of(texts.back());
        changed.insert(edit_of(random, list_fields()));
        texts.push_back(
            numbered(QJsonDocument(QJsonObject::fromVariantMap(changed)).toJson(QJsonDocument::Compact), number));
    }
    const QByteArray file = "[" + QByteArrayList(texts.cbegin(), texts.cend()).join(",\n") + "]";
    const std::vector<Row> rows = split(Store::ScanLists, file);
    EXPECT(joined(Store::ScanLists, rows) == rewritten(file), "a file written again", name_of(file));
    write_store(kListFile, file);
    const ScanListsModel model;
    EXPECT(model.count() == 20 && rows.size() == 20, "every list is read");
    if (model.count() != 20 || rows.size() != 20) {
        return;
    }
    check_ids(rows, model);
    std::vector<Facts> facts;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const QVariantMap window = model.get(static_cast<int>(i));
        facts.push_back(window_facts(window, map_of(texts[i])));
        expect_same_facts_at(__LINE__, our_facts(dsd_library::read_scan_list(rows[i].fields)), facts[i],
                             "a list's fields", texts[i]);
        check_list(window, rows[i].fields, texts[i]);
        if (i > 0) {
            check_pair(list_case(), facts[i - 1], facts[i], texts[i - 1], texts[i]);
        }
    }
}

/* One file of generated lists, each with ids of its own, edited twice. */
void
check_edited_lists(Random& random) {
    static std::size_t number = 100000;
    QByteArrayList texts;
    for (int i = 0; i < 20; ++i) {
        ++number;
        texts.append(numbered(record_text(random, list_fields(), "\"list-U#\""), number));
    }
    write_store(kListFile, "[" + texts.join(',') + "]");
    (void)window_lists(); // the ids are repaired first: from then on both start from the same
    const auto edits = [&] {
        std::vector<QVariantMap> out;
        for (int i = 0; i < 20; ++i) {
            ++number;
            const QVariantMap edit = random.percent(40) ? edit_of(random, list_fields()) : QVariantMap();
            out.push_back(map_of(numbered(QJsonDocument(QJsonObject::fromVariantMap(edit)).toJson(), number)));
        }
        return out;
    };
    const std::vector<QVariantMap> first = edits();
    check_two_edits(list_case(), split(Store::ScanLists, read_store(kListFile)), first, edits());
}

/* A file's targets and a list's own never both count, nor come back. */
void
check_dependent_fields() {
    const auto check_case = [](const char* record, const std::vector<const char*>& edits) {
        write_store(kListFile, QByteArray("[") + record + ']');
        std::vector<OurStore> ours{{split(Store::ScanLists, read_store(kListFile)), false}};
        for (const char* edit : edits) {
            check_edits(list_case(), {map_of(edit)}, &ours);
        }
    };
    const char* const both =
        R"({"uid":"list-1","targetSource":"csv","targetsCsvPath":"/tmp/t.csv","entries":[{"uid":"a"}]})";
    check_case(both, {R"({"targetSource":"entries"})", R"({"targetSource":"csv"})"});
    check_case(both, {R"({"name":"One"})", R"({"targetSource":"entries","entries":[{"uid":"b"}]})"});
    check_case(R"({"uid":"list-1","targetsCsvPath":"/tmp/t.csv","entries":[{"uid":"a"}]})",
               {R"({"targetSource":"csv"})"});
    check_case(R"({"uid":"list-1"})", {R"({"uid":"list-2","name":"One"})"});
    // Members nobody knows stay in an entry and in the Airspy settings; they do not follow an entry that is gone.
    const Fields before = fields_of(
        R"({"airspy":{"new":1},"entries":[{"uid":"a","new":2},{"uid":"b","new":3},{"new":4},{"uid":"b","new":5}]})");
    const Fields draft =
        fields_of(R"({"airspy":{},"entries":[{"uid":"b","name":"B"},{"uid":"c"},{},5,{"uid":"b","new":6}]})");
    EXPECT(
        joined(Store::Settings, {{"", {}, edited(Store::ScanLists, before, draft)}})
            == R"({"airspy":{"new":1},"entries":[{"name":"B","new":3,"uid":"b"},{"uid":"c"},{},5,{"new":6,"uid":"b"}],"targetsCsvPath":""})",
        "unknown members are kept");
    // A text is no list here. Qt makes an entry of each of its characters.
    const char* const text = R"({"uid":"list-1","entries":"abc"})";
    write_store(kListFile, QByteArray("[") + text + ']');
    EXPECT(ScanListsModel().get(0).value("entries").toList().size() == 3
               && dsd_library::read_scan_list(fields_of(text)).entries.empty(),
           "a text for the entries");
}

/* ---- Settings ---- */

const std::vector<FieldCases>&
settings_fields() {
    static const std::vector<FieldCases> fields{
        {"listen/lastStartedKind", {"\"system\"", "\"scan\"", "\"\""}},
        {"listen/lastStartedUid", {"\"list-1\"", "\"\""}},
        {"listen/lastStartedCompanions", {"[\"list-2\"]", "[\"list-2\",\"list-3\"]"}, {"\"list-2\"", "[\"\",5,null]"}},
        {"listen/pinned",
         {R"("[{\"kind\":\"scan\",\"uid\":\"list-1\"},{\"kind\":\"search\",\"uid\":\"\"}]")",
          R"("[{\"kind\":\"system\",\"uid\":\"0a0b0c0d-0000-4000-8000-000000000001\"}]")"},
         {R"("[{\"kind\":\"site\",\"uid\":\"{0A0B0C0D-0000-4000-8000-000000000001}x\"},{\"kind\":\"site\",\"uid\":\"0a\"},{\"kind\":\"scan\"},5]")",
          R"("[{\"kind\":\"explore\",\"uid\":\"x\"},{\"kind\":\"explore\"},{\"kind\":5},{\"kind\":\"other\",\"uid\":\"y\"},{\"kind\":\"scan\",\"uid\":7}]")",
          R"("[{\"kind\":\"scan\",\"uid\":\"1\"},{\"kind\":\"scan\",\"uid\":\"2\"},{\"kind\":\"scan\",\"uid\":\"3\"},{\"kind\":\"scan\",\"uid\":\"1\"},{\"kind\":\"scan\",\"uid\":\"4\"},{\"kind\":\"scan\",\"uid\":\"5\"},{\"kind\":\"scan\",\"uid\":\"6\"},{\"kind\":\"scan\",\"uid\":\"7\"}]")",
          R"("[{\"kind\":\"search\"},{\"kind\":\"explore\",\"new\":1e-400}]")",
          R"("[{\"kind\":\"search\"},{\"kind\":\"explore\",\"new\":1e-310}]")", "\"{}\"", "[{\"kind\":\"search\"}]"}},
        {"decode/skipEncrypted", {"true", "false"}, {"\" TRUE \"", "\"off\"", "\"0\"", "2"}},
        {"decode/persistTgLockouts", {"true", "false"}, {"\"false\"", "\"off\""}},
        {"decode/hangtimeSec", {"2", "0.5", "30"}, {"\"2.5\"", "-1", "31", "1.25", "\"x\"", "0.05", "2.449"}},
        {"decode/autoPpm", {"true", "false"}, {"1", "\"on\""}},
        {"decode/relaxedCrc", {"true", "false"}, {"1.0"}},
        {"decode/extraArgs", {"\"\"", "\"-v 2\""}},
        {"tuner/gainDb", {"30", "0", "49"}, {"-1", "50", "\"12\"", "12.5"}},
        {"tuner/ppm", {"0", "-3"}, {"\"2\""}},
        {"tuner/bandwidthKhz", {"48", "72"}},
        {"tuner/biasTee", {"true", "false"}, {"\"yes\""}},
        {"radio/squelch", {"\"off\"", "\"auto+6\"", "\"noise+10\""}, {"\"auto+2\"", "\"auto+6 \""}},
        {"receiver/choice",
         {R"("{\"kind\":\"\"}")", R"("{\"kind\":\"usb\",\"rtlSerial\":\"00000001\"}")",
          R"("{\"host\":\"radio.example\",\"kind\":\"rtltcp\",\"port\":1234}")",
          R"("{\"airspy\":{\"gain_mode\":\"linearity\",\"linearity_gain\":\"12\",\"serial\":\"\"},\"kind\":\"airspy\"}")"},
         {R"("{\"kind\":\"usb\",\"rtlSerial\":5}")", R"("{\"kind\":\"rtltcp\"}")", R"("{\"rtlSerial\":\"1\"}")",
          R"("{\"kind\":\"rtltcp\",\"host\":\" radio.example \",\"port\":\"1234\"}")",
          R"("{\"kind\":\"rtltcp\",\"host\":\"a b\",\"port\":1234.0}")", R"("{\"kind\":\"usb\",\"port\":70000}")",
          R"("{\"kind\":\"usb\",\"new\":1e400}")", R"("{\"kind\":\"usb\",\"new\":[1e-310]}")",
          R"("{\"kind\":\"\",\"rtlSerial\":\"1\",\"host\":\"h\",\"port\":7355,\"airspy\":{\"lna_gain\":\"01\"}}")",
          R"("{\"kind\":\"usb\",\"rtlSerial\":\"a:b\",\"host\":\"a b\",\"port\":0,\"airspy\":{\"serial\":\"\"}}")",
          R"("{\"kind\":\"airspy\",\"airspy\":{\"lna_agc\":\"ON\",\"sample_rate\":\"Auto\",\"gain_mode\":\"MANUAL\"}}")",
          R"("{\"kind\":\"airspy\",\"airspy\":{\"lna_gain\":5}}")", R"("{\"kind\":\"airspy\",\"airspy\":[]}")",
          R"("{\"kind\":\"airspy\",\"airspy\":{\"serial\":\"xyz\"}}")",
          R"("{\"kind\":\"airspy\",\"airspy\":{\"new\":\"1\"}}")", R"("{\"kind\":\"soapy\"}")", R"("{\"kind\":5}")",
          "\"[]\"", "{\"kind\":\"usb\"}"}},
        {"rr/username", {"\"\"", "\"someone\""}},
        {"rr/appKey", {"\"\"", "\"0A0A0B0B0C0C\""}},
        {"explore/sourceType", {"\"usb\"", "\"airspy\"", "\"rtltcp\"", "\"\""}, {"\"udp\""}},
        {"explore/host", {"\"radio.example\"", "\"\""}},
        {"explore/port", {"1234", "65535"}, {"0", "65536", "\"7355\""}},
        {"explore/freqMhz", {"\"851.0125\"", "\"\""}, {"851.0125"}},
        {"search/sourceType", {"\"usb\"", "\"rtltcp\""}, {"\"file\""}},
        {"search/host", {"\"radio.example\"", "\"\""}},
        {"search/port", {"1234", "7355"}, {"-1"}},
        {"search/ranges", {"[]", "[{\"enabled\":true,\"name\":\"One\"}]"}},
        {"recording/recordCalls", {"true", "false"}},
        {"recording/recordUnknownOnly", {"true", "false"}},
        {"recording/limitMb", {"250", "500", "1000", "2000", "5000", "0"}, {"300", "\"500\""}},
        {"recording/analogMaxGapMs", {"200", "10000", "0"}, {"10001", "-1", "\"500\""}},
        {"recording/analogPrerollMs", {"0", "200", "1000"}, {"1001", "-1"}},
    };
    return fields;
}

QString
receiver_fact(const dsd_session::AppReceiver& receiver) {
    return entry_fact({fact(receiver.kind), fact(receiver.rtl_serial), fact(receiver.host),
                       QString::number(receiver.port), fact(receiver.airspy), fact(receiver.damaged)});
}

/* What the window's getters give once the settings file holds @p stored. */
Facts
window_settings(const QVariantMap& stored) {
    {
        AppPrefs prefs;
        (void)prefs.replacePortable(stored);
        QSettings settings(QSettings::IniFormat, QSettings::UserScope, AppPrefs::settingsOrganization(),
                           AppPrefs::settingsApplication());
        const QString companions = QStringLiteral("listen/lastStartedCompanions");
        settings.remove(companions);
        if (stored.contains(companions)) {
            settings.setValue(companions, stored.value(companions));
        }
    }
    const AppPrefs prefs;
    const dsd_qt::AppReceiver receiver = dsd_qt::app_receiver_from_map(prefs.appReceiver());
    dsd_session::AppReceiver choice;
    choice.kind = dsd_qt::to_text(receiver.kind);
    choice.rtl_serial = dsd_qt::to_text(receiver.rtlSerial);
    choice.host = dsd_qt::to_text(receiver.host);
    choice.port = receiver.port;
    choice.airspy = dsd_qt::airspy_input(receiver.airspy);
    choice.damaged = receiver.damaged;
    QStringList pins;
    for (const QVariant& pin : prefs.pinned()) {
        pins.append(pin.toMap().value("kind").toString() + QLatin1Char(' ') + pin.toMap().value("uid").toString());
    }
    const QVariant ranges = stored.value("search/ranges", QVariantList());
    return {{"listen/lastStartedKind", fact(prefs.lastStartedKind())},
            {"listen/lastStartedUid", fact(prefs.lastStartedUid())},
            {"listen/lastStartedCompanions", prefs.lastStartedCompanions().join(QLatin1Char('|'))},
            {"listen/pinned", pins.join(QLatin1Char('|'))},
            {"decode/skipEncrypted", fact(prefs.skipEncrypted())},
            {"decode/persistTgLockouts", fact(prefs.persistTgLockouts())},
            {"decode/hangtimeSec", fact(prefs.hangtimeSec())},
            {"decode/autoPpm", fact(prefs.autoPpm())},
            {"decode/relaxedCrc", fact(prefs.relaxedCrc())},
            {"decode/extraArgs", fact(prefs.extraArgs())},
            {"tuner/gainDb", QString::number(prefs.gainDb())},
            {"tuner/ppm", QString::number(prefs.ppm())},
            {"tuner/bandwidthKhz", QString::number(prefs.bandwidthKhz())},
            {"tuner/biasTee", fact(prefs.biasTee())},
            {"radio/squelch", fact(prefs.squelch())},
            {"receiver/choice", receiver_fact(choice)},
            {"rr/username", fact(prefs.rrUsername())},
            {"rr/appKey", fact(prefs.rrAppKey())},
            {"explore/sourceType", fact(prefs.exploreSourceType())},
            {"explore/host", fact(prefs.exploreHost())},
            {"explore/port", QString::number(prefs.explorePort())},
            {"explore/freqMhz", fact(prefs.exploreFreqMhz())},
            {"search/sourceType", fact(prefs.searchSourceType())},
            {"search/host", fact(prefs.searchHost())},
            {"search/port", QString::number(prefs.searchPort())},
            {"search/ranges",
             name_of(QJsonDocument(QJsonArray{QJsonValue::fromVariant(ranges)}).toJson(QJsonDocument::Compact))},
            {"recording/recordCalls", fact(prefs.recordCalls())},
            {"recording/recordUnknownOnly", fact(prefs.recordUnknownOnly())},
            {"recording/limitMb", QString::number(prefs.recordingLimitMb())},
            {"recording/analogMaxGapMs", QString::number(prefs.analogMaxGapMs())},
            {"recording/analogPrerollMs", QString::number(prefs.analogPrerollMs())}};
}

Facts
our_settings(const StoredSettings& s) {
    QStringList companions;
    for (const dsd_session::Text& uid : s.last_started_companions) {
        companions.append(dsd_qt::to_qstring(uid));
    }
    QStringList pins;
    for (const dsd_library::StoredPin& pin : s.pinned) {
        pins.append(dsd_qt::to_qstring(pin.kind) + QLatin1Char(' ') + dsd_qt::to_qstring(pin.uid));
    }
    return {{"listen/lastStartedKind", fact(s.last_started_kind)},
            {"listen/lastStartedUid", fact(s.last_started_uid)},
            {"listen/lastStartedCompanions", companions.join(QLatin1Char('|'))},
            {"listen/pinned", pins.join(QLatin1Char('|'))},
            {"decode/skipEncrypted", fact(s.skip_encrypted)},
            {"decode/persistTgLockouts", fact(s.persist_lockouts)},
            {"decode/hangtimeSec", fact(s.hangtime_sec)},
            {"decode/autoPpm", fact(s.auto_ppm)},
            {"decode/relaxedCrc", fact(s.relaxed_crc)},
            {"decode/extraArgs", fact(s.extra_args)},
            {"tuner/gainDb", QString::number(s.gain_db)},
            {"tuner/ppm", QString::number(s.ppm)},
            {"tuner/bandwidthKhz", QString::number(s.bandwidth_khz)},
            {"tuner/biasTee", fact(s.bias_tee)},
            {"radio/squelch", fact(s.squelch)},
            {"receiver/choice", receiver_fact(s.receiver)},
            {"rr/username", fact(s.rr_username)},
            {"rr/appKey", fact(s.rr_app_key)},
            {"explore/sourceType", fact(s.explore.source)},
            {"explore/host", fact(s.explore.host)},
            {"explore/port", QString::number(s.explore.port)},
            {"explore/freqMhz", fact(s.explore_freq_mhz)},
            {"search/sourceType", fact(s.search.source)},
            {"search/host", fact(s.search.host)},
            {"search/port", QString::number(s.search.port)},
            {"search/ranges",
             QLatin1Char('[')
                 + QString::fromUtf8(s.search_ranges.data(), static_cast<qsizetype>(s.search_ranges.size()))
                 + QLatin1Char(']')},
            {"recording/recordCalls", fact(s.record_calls)},
            {"recording/recordUnknownOnly", fact(s.record_unknown_only)},
            {"recording/limitMb", QString::number(s.recording_limit_mb)},
            {"recording/analogMaxGapMs", QString::number(s.analog_max_gap_ms)},
            {"recording/analogPrerollMs", QString::number(s.analog_preroll_ms)}};
}

const StoreCase&
settings_case() {
    static const StoreCase store = [] {
        StoreCase out;
        out.store = Store::Settings;
        for (const FieldCases& field : settings_fields()) {
            out.known.insert(key_of(field.key), {});
        }
        return out;
    }();
    return store;
}

/* Every receiver that can be chosen over every one that can be stored: the same text as the window's. */
void
check_receiver_saving() {
    std::vector<QByteArray> texts;
    for (const FieldCases& field : settings_fields()) {
        if (key_of(field.key) == QLatin1String("receiver/choice")) {
            texts.insert(texts.end(), field.usual.begin(), field.usual.end());
            texts.insert(texts.end(), field.older.begin(), field.older.end());
        }
    }
    int saved = 0;
    for (const QByteArray& stored : texts) {
        for (const QByteArray& draft : texts) {
            const QVariantMap before = map_of("{\"receiver/choice\":" + stored + '}');
            const QVariantMap edit = map_of("{\"receiver/choice\":" + draft + '}');
            const QVariant& choice = edit.first();
            const QVariantMap receiver = dsd_qt::app_receiver_from_stored(
                choice.typeId() == QMetaType::QString ? choice.toString() : QString(), true);
            if (receiver.value("damaged").toBool()) {
                continue; // the window's editor refuses it
            }
            const Fields row = edited(Store::Settings, fields_of(before), fields_of(edit));
            const QString stored_text =
                before.first().typeId() == QMetaType::QString ? before.first().toString() : QString();
            const QString expected = dsd_qt::app_receiver_to_stored(receiver, stored_text);
            const QString ours = map_of(joined(Store::Settings, {Row{"", {}, row}})).first().toString();
            EXPECT(ours == expected, "a saved receiver", ours + QStringLiteral(" against ") + expected);
            ++saved;
        }
    }
    EXPECT(saved > 100, "receivers are saved");
}

} // namespace

void
check_scan_lists() {
    Random random(697);
    for (int i = 0; i < 60; ++i) {
        check_generated_lists(random);
    }
    for (int i = 0; i < 15; ++i) {
        check_edited_lists(random);
    }
    check_dependent_fields();
}

void
check_settings() {
    check_receiver_saving();
    Random random(924);
    QByteArray before;
    Facts facts_before;
    for (int i = 0; i < 300; ++i) {
        QByteArray text = record_text(random, settings_fields(), QByteArray());
        if (i % 2 == 1) {
            QVariantMap changed = map_of(before);
            changed.insert(edit_of(random, settings_fields()));
            text = QJsonDocument(QJsonObject::fromVariantMap(changed)).toJson(QJsonDocument::Compact);
        }
        const Facts facts = window_settings(map_of(text));
        expect_same_facts_at(__LINE__, our_settings(dsd_library::read_settings(fields_of(text))), facts, "the settings",
                             text);
        EXPECT(joined(Store::Settings, split(Store::Settings, text))
                   == QJsonDocument(QJsonObject::fromVariantMap(map_of(text))).toJson(QJsonDocument::Compact),
               "the settings written again", name_of(text));
        if (i > 0) {
            check_pair(settings_case(), facts_before, facts, before, text);
        }
        before = text;
        facts_before = facts;
    }
    expect_same_facts_at(__LINE__, our_settings(dsd_library::read_settings(Fields())), window_settings({}),
                         "no settings", "");
}

} // namespace stored_record_test
