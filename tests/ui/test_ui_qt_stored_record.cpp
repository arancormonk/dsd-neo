// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Holds the readers of stored_record.h to the window's own models.
 *
 * The same JSON text goes through a model of the window, as the content of its file, and through stored_record.h. Both
 * have to give a start the same input and arguments, find the same fields different in two records, save the same after
 * an edit and write a file byte for byte the same. This file has the parts that all records share and the saved systems; the scan lists and
 * the settings are in test_ui_qt_stored_record_lists.cpp.
 */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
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
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/session_message.h>
#include <functional>
#include <qtenvironmentvariables.h>
#include <string>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>

#include "../test_support/qt_test_paths.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "site_groups.h"
#include "stored_record_cases.h"

namespace stored_record_test {

namespace {

using dsd_library::Fields;
using dsd_library::Row;
using dsd_library::Store;
using dsd_library::StoredSystem;
using dsd_qt::SavedSystemsModel;

QString
name_of(const QByteArray& text) {
    return QString::fromUtf8(text);
}

/* ---- Saved systems ---- */

constexpr const char* kFile = "saved_systems.json";

const std::vector<FieldCases>&
system_fields() {
    static const std::vector<FieldCases> fields{
        {"name",
         {"\"County One\"", "\"North \\u2014 Site B\"", "\"\""},
         {"\"\xEF\xBB\xBF"
          "Mark\"",
          "\"\\ufeffMark\""}},
        {"sourceType", {"\"usb\"", "\"airspy\"", "\"rtltcp\"", "\"udp\"", "\"tcp\"", "\"file\"", "\"\""}},
        {"host", {"\"radio.example\"", "\"10.0.0.1\"", "\"\""}},
        {"port",
         {"1234", "7355", "0"},
         {"\"1234\"", "\"001234\"", "\" 1234 \"", "1234.0", "1234.6", "70000", "-5", "true"}},
        {"filePath", {"\"/tmp/a.wav\"", "\"/tmp/b.iq.json\"", "\"\""}},
        {"airspy",
         {"{}", "{\"serial\":\"0A0A0B0B0C0C0D0D\"}", "{\"gain_mode\":\"linearity\",\"linearity_gain\":\"12\"}",
          "{\"bias_tee\":\"1\",\"serial\":\"\"}"},
         {"{\"serial\":12}", "{\"serial\":null,\"gain_mode\":\" Manual \",\"lna_gain\":5}", "{\"new\":1}",
          "{\"new\":2,\"mixer_agc\":true}"}},
        {"rtlSerial", {"\"\"", "\"00000001\"", "\" two words\""}},
        {"biasTee", {"-1", "0", "1"}, {"true", "false", "2", "-2", "\"1\"", "\"0\""}},
        {"ppm", {"\"\"", "\"2\"", "\"-1.5\""}, {"3"}},
        {"freqMhz", {"\"851.0125\"", "\"851.0125000\"", "\"770.10625\"", "\"\""}, {"851.0125"}},
        {"decodeFlag", {"\"-f1\"", "\"-fs\"", "\"-mq\"", "\"-ft\"", "\"\""}, {"\"-f1 -mq\""}},
        {"radioSettings",
         {"{}", "{\"decodeFlag\":\"-fs\"}", "{\"modulation\":\"1\",\"squelch\":\"off\"}",
          "{\"decodeFlag\":\"-f1\",\"modulation\":\"0\"}", "{\"squelch\":\"auto+6\"}"},
         {"{\"modulation\":1}", "{\"modulation\":2.0,\"decodeFlag\":null}", "{\"new\":[1]}", "{\"modulation\":true}"}},
        {"trunking", {"true", "false"}, {"1", "0", "\"false\""}},
        {"gainDb", {"-1", "0", "30", "49"}, {"50", "-2", "\"20\"", "12.5"}},
        {"bandwidthKhz", {"-1", "48", "72"}, {"\"24\""}},
        {"hangtime", {"\"\"", "\"2.5\"", "\"0\""}, {"1.5"}},
        {"extraArgs", {"\"\"", "\"-v 2\"", "\"--bogus\""}},
        {"chanCsvPath", {"\"\"", "\"/tmp/chan.csv\""}},
        {"groupCsvPath", {"\"\"", "\"/tmp/group.csv\""}},
        {"p25BandplanCsvPath", {"\"\"", "\"/tmp/plan.csv\""}},
        {"srcCsvPath", {"\"\"", "\"/tmp/src.csv\""}},
        {"dmrChannels",
         {"[]", "[{\"hz\":451000000,\"lpcn\":1}]", "[{\"hz\":0,\"lpcn\":2},{\"hz\":452000000,\"lpcn\":7}]"},
         {"[{\"hz\":452000000,\"lpcn\":7},{\"hz\":0,\"lpcn\":2},{\"hz\":1,\"lpcn\":3}]",
          "[{\"hz\":451000000.0,\"lpcn\":1},{\"hz\":453000000,\"lpcn\":1}]", "[{\"hz\":\"451000000\",\"lpcn\":1}]",
          "[{\"hz\":451000000.5,\"lpcn\":1},{\"hz\":451000000,\"lpcn\":true},{\"hz\":0,\"lpcn\":4095},5]"}},
        {"encKeyType",
         {"\"\"", "\"basic\"", "\"hex\"", "\"rc4\"", "\"scrambler\""},
         {"0", "1", "2", "3", "4", "false"}},
        {"encKeyValue", {"\"\"", "\"12\"", "\"0A0A0B0B0C0C\""}, {"12"}},
        {"encForceKey", {"0", "1", "2"}, {"\"1\"", "3"}},
        {"encKeyConfigured", {"true", "false"}},
        {"decryptionProfileUid", {"\"\"", "\"profile-one\""}},
        {"keyCsvPath", {"\"\"", "\"/tmp/keys.csv\""}},
        {"keyCsvHex", {"false", "true"}},
        {"rrSid", {"0", "101", "102"}, {"-1", "\"101\""}},
        {"rrSiteId", {"0", "11", "12"}, {"11.4"}},
        {"siteName", {"\"\"", "\"Site A\"", "\"Site B\""}},
        {"siteLat", {"0", "40.5", "-12.25", "0.0001", "0.1", "95"}, {"\"40.5\"", "\"x\""}, true},
        {"siteLon", {"0", "-75.125", "100", "0.30000000000000004"}, {"\"-75.125\"", "null"}, true},
        {"hasSitePos", {"true", "false"}},
        {"rrSiteFreqsHz",
         {"[]", "[851012500]", "[770106250,851012500]"},
         {"[851012500,770106250,851012500]", "[851012500,\"770106250\"]", "[851012500.0]", "[99999]", "[851012500.5]"}},
        {"avoidSite", {"false", "true"}},
        {"place",
         {"{}",
          R"({"candidateStates":[],"counties":[{"ctid":5,"name":"One","stid":3}],"states":[{"name":"S","stid":3}]})",
          R"({"candidateStates":[1,2],"counties":[],"states":[]})"},
         {R"({"counties":[{"ctid":5},{"ctid":5,"stid":4,"name":"Two"},{"ctid":5,"stid":9}],"states":[{"stid":4}]})",
          R"({"states":[{"stid":0}]})", R"({"states":[{"stid":1.0,"name":""}],"new":1})",
          R"({"states":[{"stid":1,"name":5}]})", R"({"candidateStates":[4,4,"5"]})", R"({"candidateStates":[4,4,5]})",
          R"({"counties":[{"ctid":5,"stid":"3"}]})", R"({"counties":null})", R"({"new":2})"}},
        {"rememberTalkgroups", {"true", "false"}, {"0"}},
        {"lastHeard", {"0", "1700000000000"}, {"\"1700000000000\"", "1.5"}, true},
    };
    return fields;
}

const QMap<QString, QStringList>&
known_members() {
    static const QMap<QString, QStringList> known = [] {
        QMap<QString, QStringList> out{{QStringLiteral("uid"), {}}};
        for (const FieldCases& field : system_fields()) {
            out.insert(QLatin1String(field.key), {});
        }
        for (const char* key : dsd_session::kAirspyKeys) {
            out[QStringLiteral("airspy")].append(QLatin1String(key));
        }
        out[QStringLiteral("radioSettings")] = {QStringLiteral("decodeFlag"), QStringLiteral("modulation"),
                                                QStringLiteral("squelch")};
        out[QStringLiteral("place")] = {QStringLiteral("states"), QStringLiteral("counties"),
                                        QStringLiteral("candidateStates")};
        return out;
    }();
    return known;
}

QString
radio_fact(const dsd_session::RadioInput& radio) {
    return QStringLiteral("%1 %2 %3 %4")
        .arg(fact(radio.decode_flag), fact(radio.modulation), QString::number(radio.modulation_number),
             fact(radio.squelch));
}

QString
json_fact(const QVariant& value) {
    return QString::fromUtf8(QJsonDocument(QJsonArray{QJsonValue::fromVariant(value)}).toJson(QJsonDocument::Compact));
}

/* What the window's model holds of a system, its key included. */
QVariantMap
window_row(const SavedSystemsModel& model, int row) {
    QVariantMap map = model.get(row);
    map.insert(QStringLiteral("encKeyValue"), model.keyValueForUid(map.value(QStringLiteral("uid")).toString()));
    return map;
}

Facts
window_facts(const QVariantMap& map) {
    Facts out;
    for (const char* key : {"name", "sourceType", "host", "filePath", "rtlSerial", "ppm", "freqMhz", "decodeFlag",
                            "hangtime", "extraArgs", "chanCsvPath", "groupCsvPath", "p25BandplanCsvPath", "srcCsvPath",
                            "encKeyType", "encKeyValue", "decryptionProfileUid", "keyCsvPath", "siteName"}) {
        out.insert(QLatin1String(key), fact(map.value(QLatin1String(key)).toString()));
    }
    for (const char* key :
         {"port", "biasTee", "gainDb", "bandwidthKhz", "encForceKey", "rrSid", "rrSiteId", "lastHeard"}) {
        out.insert(QLatin1String(key), QString::number(map.value(QLatin1String(key)).toLongLong()));
    }
    for (const char* key : {"trunking", "keyCsvHex", "hasSitePos", "avoidSite", "rememberTalkgroups"}) {
        out.insert(QLatin1String(key), fact(map.value(QLatin1String(key)).toBool()));
    }
    for (const char* key : {"siteLat", "siteLon"}) {
        out.insert(QLatin1String(key), fact(map.value(QLatin1String(key)).toDouble()));
    }
    for (const char* key : {"place", "rrSiteFreqsHz", "dmrChannels"}) {
        out.insert(QLatin1String(key), json_fact(map.value(QLatin1String(key))));
    }
    out.insert(QStringLiteral("airspy"), fact(dsd_qt::airspy_input(map.value(QStringLiteral("airspy")).toMap())));
    out.insert(QStringLiteral("radioSettings"),
               radio_fact(dsd_qt::radio_input(map.value(QStringLiteral("radioSettings")))));
    return out;
}

Facts
our_facts(const StoredSystem& s) {
    QVariantList freqs;
    for (const std::int64_t hz : s.site_freqs_hz) {
        freqs.append(static_cast<qlonglong>(hz));
    }
    QVariantList channels;
    for (const dsd_session::DmrChannel& channel : s.dmr_channels) {
        channels.append(QVariantMap{{QStringLiteral("lpcn"), channel.lpcn},
                                    {QStringLiteral("hz"), static_cast<qlonglong>(channel.hz)}});
    }
    return {
        {QStringLiteral("name"), fact(s.name)},
        {QStringLiteral("sourceType"), fact(s.source)},
        {QStringLiteral("host"), fact(s.host)},
        {QStringLiteral("port"), QString::number(s.port)},
        {QStringLiteral("filePath"), fact(s.file_path)},
        {QStringLiteral("airspy"), fact(s.airspy)},
        {QStringLiteral("rtlSerial"), fact(s.rtl_serial)},
        {QStringLiteral("biasTee"), QString::number(s.bias_tee)},
        {QStringLiteral("ppm"), fact(s.ppm)},
        {QStringLiteral("freqMhz"), fact(s.freq_mhz)},
        {QStringLiteral("decodeFlag"), fact(s.decode_flag)},
        {QStringLiteral("radioSettings"), radio_fact(s.radio)},
        {QStringLiteral("trunking"), fact(s.trunking)},
        {QStringLiteral("gainDb"), QString::number(s.gain_db)},
        {QStringLiteral("bandwidthKhz"), QString::number(s.bandwidth_khz)},
        {QStringLiteral("hangtime"), fact(s.hangtime)},
        {QStringLiteral("extraArgs"), fact(s.extra_args)},
        {QStringLiteral("chanCsvPath"), fact(s.channel_csv)},
        {QStringLiteral("groupCsvPath"), fact(s.group_csv)},
        {QStringLiteral("p25BandplanCsvPath"), fact(s.bandplan_csv)},
        {QStringLiteral("srcCsvPath"), fact(s.source_csv)},
        {QStringLiteral("dmrChannels"), json_fact(channels)},
        {QStringLiteral("encKeyType"), fact(s.key_type)},
        {QStringLiteral("encKeyValue"), fact(s.key_value)},
        {QStringLiteral("encForceKey"), QString::number(s.force_key)},
        {QStringLiteral("decryptionProfileUid"), fact(s.profile_uid)},
        {QStringLiteral("keyCsvPath"), fact(s.key_csv)},
        {QStringLiteral("keyCsvHex"), fact(s.key_csv_hex)},
        {QStringLiteral("rrSid"), QString::number(s.rr_sid)},
        {QStringLiteral("rrSiteId"), QString::number(s.rr_site_id)},
        {QStringLiteral("siteName"), fact(s.site_name)},
        {QStringLiteral("siteLat"), fact(s.site_lat)},
        {QStringLiteral("siteLon"), fact(s.site_lon)},
        {QStringLiteral("hasSitePos"), fact(s.has_site_pos)},
        {QStringLiteral("rrSiteFreqsHz"), json_fact(freqs)},
        {QStringLiteral("avoidSite"), fact(s.avoid_site)},
        {QStringLiteral("place"), QLatin1Char('[')
                                      + QString::fromUtf8(s.place.data(), static_cast<qsizetype>(s.place.size()))
                                      + QLatin1Char(']')},
        {QStringLiteral("rememberTalkgroups"), fact(s.remember_talkgroups)},
        {QStringLiteral("lastHeard"), fact(s.last_heard)},
    };
}

/* One system as both read it, down to its arguments. */
void
check_reading(const QVariantMap& window, const Fields& fields, const QByteArray& text) {
    const StoredSystem ours = dsd_library::read_system(fields);
    expect_same_facts_at(__LINE__, our_facts(ours), window_facts(window), "a system's fields", text);
    const dsd_session::SystemInput input = dsd_library::system_input(ours);
    expect_same_facts_at(__LINE__, input_facts(input), input_facts(dsd_qt::system_input(window)), "a system's input",
                         text);
    dsd_qt::SessionArgsError error = dsd_qt::SessionArgsError::None;
    const QStringList window_args = dsd_qt::session_args_build(window, dsd_qt::SessionArgPrefs(), &error);
    const dsd_session::StartArgs built = dsd_session::build_start(input, dsd_session::StartPrefs());
    QStringList args;
    for (const dsd_session::Text& arg : built.args) {
        args.append(dsd_qt::to_qstring(arg));
    }
    EXPECT(args == window_args && built.refusal.error == error, "a system's arguments", name_of(text));
    EXPECT(QByteArray::fromStdString(dsd_session::dmr_channels_csv(ours.dmr_channels))
               == dsd_qt::session_args_dmr_channels_csv(window),
           "a system's channel file", name_of(text));
}

/* What the window's editor saves for the edit @p draft of @p previous: a change of the tuning ends the site, but for
   what the draft has of its own. */
QVariantMap
editor_fields(const SavedSystemsModel& model, const QVariantMap& previous, const QVariantMap& draft) {
    const bool ends = SavedSystemsModel::tuningChangeEndsSite(previous, draft);
    /* To the window the old form of a mode, which no form of its writes, is another one. */
    QVariantMap now = draft;
    if (now.value(QStringLiteral("decodeFlag")) == QLatin1String("-f1 -mq")) {
        now.insert(QStringLiteral("decodeFlag"), QStringLiteral("-mq"));
    }
    EXPECT(dsd_library::tuning_change_ends_site(fields_of(previous), fields_of(draft))
               == SavedSystemsModel::tuningChangeEndsSite(previous, now),
           "whether an edit ends the site");
    if (!ends) {
        return draft;
    }
    QVariantMap out = dsd_qt::rr_provenance_cleared(draft);
    for (const QString& key : model.importProvenanceFields()) {
        if (draft.contains(key)) {
            out.insert(key, draft.value(key));
        }
    }
    return out;
}

const StoreCase&
system_case() {
    static const StoreCase store{Store::Systems,
                                 kFile,
                                 [] {
                                     const SavedSystemsModel model;
                                     std::vector<Facts> out;
                                     out.reserve(static_cast<std::size_t>(model.count()));
                                     for (int row = 0; row < model.count(); ++row) {
                                         out.push_back(window_facts(window_row(model, row)));
                                     }
                                     return out;
                                 },
                                 [](const std::vector<QVariantMap>& edits) {
                                     SavedSystemsModel model;
                                     std::vector<QVariantMap> out;
                                     for (std::size_t i = 0; i < edits.size(); ++i) {
                                         const int row = static_cast<int>(i);
                                         out.push_back(editor_fields(model, model.get(row), edits[i]));
                                         EXPECT(edits[i].isEmpty() || model.update(row, edits[i]),
                                                "the window saves an edit");
                                     }
                                     return out;
                                 },
                                 [](const Fields& fields) { return our_facts(dsd_library::read_system(fields)); },
                                 known_members()};
    return store;
}

QByteArray
uid_text(Random& random, std::size_t number) {
    const QByteArray uuid =
        "0a0b0c0d-0000-4000-8000-" + QByteArray::number(qulonglong(number), 16).rightJustified(12, '0');
    const std::size_t kind = random.below(20);
    if (kind == 0) {
        return "\"{" + uuid.toUpper() + "}\"";
    }
    if (kind == 1) {
        return "\"0a0b0c0d-0000-4000-8000-000000000001\"";
    }
    if (kind == 2) {
        return random.percent(50) ? QByteArray() : QByteArray("\"0a0b\"");
    }
    return '"' + uuid + '"';
}

/* The rows' ids: the window gives a new one to a row whose own is missing or was seen before. */
void
check_uids(const std::vector<Row>& rows, const SavedSystemsModel& model) {
    QStringList seen;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const QString ours = dsd_qt::to_qstring(rows[i].uid);
        const QString window = model.get(static_cast<int>(i)).value(QStringLiteral("uid")).toString();
        const bool usable = !ours.isEmpty() && !seen.contains(ours);
        EXPECT(usable == (ours == window), "a row's id", ours + QStringLiteral(" against ") + window);
        EXPECT(rows[i].mark == "0a0a", "a row's mark");
        seen.append(ours);
    }
}

/* One file of generated systems, every other one the one before with an edit in it. */
void
check_generated_file(Random& random, bool with_edits) {
    constexpr std::size_t kRows = 20;
    static std::size_t number = 1;
    std::vector<QByteArray> texts;
    for (std::size_t i = 0; i < kRows; ++i) {
        ++number;
        const QByteArray uid = uid_text(random, number);
        if (texts.empty() || i % 2 == 0) {
            texts.push_back(record_text(random, system_fields(), uid));
            continue;
        }
        QVariantMap changed = map_of(texts.back());
        changed.insert(edit_of(random, system_fields()));
        changed.insert(map_of("{\"uid\":" + (uid.isEmpty() ? QByteArray("null") : uid) + '}'));
        texts.push_back(QJsonDocument(QJsonObject::fromVariantMap(changed)).toJson(QJsonDocument::Compact));
    }
    const QByteArray file = "[" + QByteArrayList(texts.cbegin(), texts.cend()).join(",\n") + "]\n";
    write_store(kFile, file);
    const std::vector<Row> rows = split(Store::Systems, file);
    EXPECT(rows.size() == kRows, "every system is read");
    if (rows.size() != kRows) {
        return;
    }
    EXPECT(joined(Store::Systems, rows) == rewritten(file), "a file written again", name_of(file));

    std::vector<Facts> facts;
    {
        const SavedSystemsModel model;
        EXPECT(model.count() == static_cast<int>(kRows), "the window reads every system");
        check_uids(rows, model);
        for (std::size_t i = 0; i < kRows; ++i) {
            const QVariantMap window = window_row(model, static_cast<int>(i));
            check_reading(window, rows[i].fields, texts[i]);
            facts.push_back(window_facts(window));
        }
    }
    for (std::size_t i = 1; i < kRows; ++i) {
        check_pair(system_case(), facts[i - 1], facts[i], texts[i - 1], texts[i]);
    }
    if (!with_edits) {
        return;
    }
    // The place is left out: at every edit the window adds the states that the counties of a place name.
    std::vector<FieldCases> edits = system_fields();
    edits.erase(std::remove_if(edits.begin(), edits.end(),
                               [](const FieldCases& f) { return std::strcmp(f.key, "place") == 0; }),
                edits.end());
    const auto drafts = [&] {
        std::vector<QVariantMap> out;
        out.reserve(kRows);
        for (std::size_t i = 0; i < kRows; ++i) {
            out.push_back(random.percent(40) ? edit_of(random, edits) : QVariantMap());
        }
        return out;
    };
    const std::vector<QVariantMap> first = drafts();
    check_two_edits(system_case(), rows, first, drafts());
}

/* A record of the window and of ours after @p edits one after another; the window starts again after each. */
void
check_edit_case(const char* record, const std::vector<const char*>& edits) {
    const QByteArray file = QByteArray("[") + record + ']';
    write_store(kFile, file);
    std::vector<OurStore> ours{{split(Store::Systems, file), false}};
    for (const char* edit : edits) {
        check_edits(system_case(), {map_of(edit)}, &ours);
    }
}

/* The dependent fields: each case brings an old value back when its rule is missing. */
void
check_dependent_fields() {
    // A mode without radio settings ends the confirmed ones, a squelch stays; the same mode again ends nothing.
    const char* const confirmed =
        R"({"decodeFlag":"-f1","radioSettings":{"decodeFlag":"-fs","modulation":"1","squelch":"off"}})";
    check_edit_case(confirmed, {R"({"decodeFlag":"-ft"})", R"({"decodeFlag":"-f1"})"});
    check_edit_case(confirmed, {R"({"decodeFlag":"-f1"})"});
    check_edit_case(confirmed, {R"({"decodeFlag":"-ft","radioSettings":{"modulation":"2"}})"});
    check_edit_case(R"({"decodeFlag":"-f1 -mq","radioSettings":{"modulation":"1"}})", {R"({"decodeFlag":"-mq"})"});
    check_edit_case(R"({"decodeFlag":"-mq","radioSettings":{"modulation":"1"}})", {R"({"decodeFlag":"-f1 -mq"})"});
    check_edit_case(R"({"radioSettings":5,"decodeFlag":"-f1"})", {R"({"decodeFlag":"-ft"})"});
    // A key kind of 0 was none without a value; a value set later does not make it a basic key.
    check_edit_case(R"({"encKeyType":0})", {R"({"encKeyValue":"12"})", R"({"encKeyType":"basic"})"});
    check_edit_case(R"({"encKeyType":0,"encKeyValue":"12"})", {R"({"encKeyValue":""})", R"({"encKeyValue":"13"})"});
    check_edit_case(R"({"encKeyType":null,"encKeyConfigured":true})", {R"({"encKeyValue":"12"})"});
    // What an older edit left of a site does not become the next site's.
    const char* const orphan =
        R"({"siteName":"Site A","siteLat":40.5,"siteLon":-75,"hasSitePos":true,"avoidSite":true,)"
        R"("rrSiteFreqsHz":[851012500]})";
    check_edit_case(orphan, {R"({"rrSid":101,"rrSiteId":11})"});
    check_edit_case(orphan, {R"({"rrSid":101,"rrSiteId":11,"siteName":"Site B","hasSitePos":true,"siteLat":1})"});
    const char* const site = R"({"rrSid":101,"rrSiteId":11,"siteName":"Site A","siteLat":40.5,"siteLon":-75,)"
                             R"("hasSitePos":true,"avoidSite":true,"freqMhz":"851.0125","rrSiteFreqsHz":[851012500]})";
    check_edit_case(site, {R"({"rrSid":0})", R"({"rrSid":102})"});
    check_edit_case(site, {R"({"freqMhz":"852"})", R"({"rrSid":101,"rrSiteId":11})"});
    // A position that did not count does not count again once a half of it changes.
    check_edit_case(R"({"rrSid":101,"rrSiteId":11,"hasSitePos":true,"siteLat":40.5})", {R"({"siteLon":5})"});
    check_edit_case(R"({"rrSid":101,"rrSiteId":11,"siteLon":5})", {R"({"hasSitePos":true})"});
    check_edit_case(R"({"rrSid":101,"rrSiteId":11,"siteLon":5,"siteLat":"x"})", {R"({"hasSitePos":true})"});
    check_edit_case(site, {R"({"siteLat":200})", R"({"siteLat":10})"});
    // The id is no field of an edit.
    check_edit_case(R"({"uid":"0a0b0c0d-0000-4000-8000-000000000001"})",
                    {R"({"uid":"0a0b0c0d-0000-4000-8000-000000000002","name":"One"})"});
}

/* A member nobody knows survives an edit of the object it is in, which the window drops, but for the radio settings. */
void
check_kept_members() {
    const Fields before =
        fields_of(R"({"airspy":{"new":1,"serial":""},"place":{"new":2},"radioSettings":{"new":3},"zNew":4})");
    const Fields draft = fields_of(R"({"airspy":{"lna_gain":"1"},"place":{},"radioSettings":{"squelch":"off"}})");
    EXPECT(joined(Store::Settings, {{"", {}, edited(Store::Systems, before, draft)}})
               == R"({"airspy":{"lna_gain":"1","new":1},"place":{"new":2},"radioSettings":{"squelch":"off"},"zNew":4})",
           "unknown members are kept");
}

/* Where the window's Qt reads a value otherwise than the one rule: what each makes of it. Nothing else may differ. */
void
check_known_differences() {
    struct Known {
        const char* record;
        const char* key;
        const char* ours;
        const char* window;
        const char* window_before_6_12;
    };

    const Known cases[] = {
        // A fraction that rounds to zero is no "yes" here; Qt 6.12 calls every number but 0 one.
        {R"({"trunking":0.4})", "trunking", "no", "yes", "no"},
        // A coordinate is a finite number.
        {R"({"siteLat":"inf","rrSid":1,"rrSiteId":1})", "siteLat", "0", "inf", "inf"},
        // A time that 64 bits cannot hold is none; Qt takes the last one there is.
        {R"({"lastHeard":1e20})", "lastHeard", "0", "9223372036854775807", "9223372036854775807"},
        // A number beyond int is none; Qt keeps its low half. No start takes such a modulation, whose text is checked.
        {R"({"radioSettings":{"modulation":4294967297}})", "radioSettings", "left out \"4294967297\" 0 left out",
         "left out \"4294967297\" 1 left out", "left out \"4294967297\" 1 left out"},
    };
    for (const Known& known : cases) {
        write_store(kFile, QByteArray("[") + known.record + ']');
        const SavedSystemsModel model;
        const QString key = QLatin1String(known.key);
        const QString window = window_facts(window_row(model, 0)).value(key);
        const QString ours = our_facts(dsd_library::read_system(fields_of(known.record))).value(key);
        EXPECT(ours == QLatin1String(known.ours), known.record, ours);
        EXPECT(window
                   == QLatin1String(QT_VERSION < QT_VERSION_CHECK(6, 12, 0) ? known.window_before_6_12 : known.window),
               known.record, window);
    }
}

} // namespace

/* Every text and number a file can hold, written again. */
void
check_numbers_and_texts() {
    Random random(20261);
    for (int unit = 0; unit <= 0xFFFF; ++unit) {
        const QString text = QString(QChar(unit)) + QLatin1Char('x');
        const QByteArray array = QJsonDocument(QJsonArray{QJsonObject{{text, text}}}).toJson(QJsonDocument::Compact);
        EXPECT(joined(Store::Systems, split(Store::Systems, array)) == rewritten(array), "a text",
               QString::number(unit, 16));
    }
    QByteArrayList numbers{"0.0001",
                           "0.00012",
                           "0.001",
                           "1e15",
                           "1e19",
                           "1.2e19",
                           "12345678901234567890",
                           "1e-5",
                           "1e100",
                           "1.5e-100",
                           "9223372036854775807.0",
                           "9223372036854774784.0",
                           "0.1",
                           "1e23",
                           "-0.0",
                           "-9223372036854775808",
                           "-9223372036854775809",
                           "1.7976931348623157e308",
                           "2.2250738585072014e-308",
                           "123456789012345.6",
                           "1e+05",
                           "1e-310",
                           "-5e-324",
                           "2.2250738585072011e-308",
                           "1E-7"};
    for (int i = 0; i < 100000; ++i) {
        const std::uint64_t high = random.below(1U << 31);
        const std::uint64_t low = random.below(1U << 31);
        const std::size_t digits = 1 + random.below(17);
        const std::size_t exponent = random.below(i % 4 == 0 ? 600 : 40);
        numbers.append(QByteArray::number(static_cast<double>((high << 31) | low), 'e', static_cast<int>(digits) - 1)
                           .split('e')
                           .first()
                       + 'e' + QByteArray::number(static_cast<int>(exponent) - (i % 4 == 0 ? 300 : 20)));
    }
    const QByteArray array = "[{\"v\":[" + numbers.join(',') + "]}]";
    const QByteArray ours = joined(Store::Systems, split(Store::Systems, array));
    const QByteArray window = rewritten(array);
    const QByteArrayList our_numbers = ours.split(',');
    const QByteArrayList window_numbers = window.split(',');
    EXPECT(our_numbers.size() == window_numbers.size() && our_numbers.size() == numbers.size(),
           "every number is there");
    for (qsizetype i = 0; i < std::min(our_numbers.size(), window_numbers.size()); ++i) {
        EXPECT(our_numbers.at(i) == window_numbers.at(i), "a number",
               name_of(numbers.at(i) + ": " + our_numbers.at(i) + " against " + window_numbers.at(i)));
    }
}

/* Files that are not what the window writes. */
void
check_files() {
    struct File {
        QByteArray text;
        dsd_library::StoredRows::State state = dsd_library::StoredRows::State::Whole;
        std::size_t rows = 0;
        bool window_reads = false;
    };

    using State = dsd_library::StoredRows::State;
    const QByteArray nested = QByteArray(33, '[') + QByteArray(33, ']');
    const std::vector<File> files{
        {"[]", State::Whole, 0, true},
        {" [ { } ] \n", State::Whole, 1, true},
        {"\xEF\xBB\xBF[{}]", State::Whole, 1, true},
        {"[{\"b\":1,\"a\":2,\"b\":3,\"\\u0061\":4}]", State::Whole, 1, true},
        {"[{\"z\\ud800\":1,\"z\xF0\x9F\x98\x80\":2,\"z\xEF\xBF\xBD\":3}]", State::Whole, 1, true},
        {"[{},5,null,[],{}]", State::Damaged, 2, true},
        {"{}", State::Damaged, 0, false},
        {"5", State::Damaged, 0, false},
        {"", State::Damaged, 0, false},
        {"[{}", State::Damaged, 0, false},
        {"[{}] x", State::Damaged, 0, false},
        {"[{\"a\":\"\xFF\"}]", State::Damaged, 0, false},
        {nested, State::CannotRead, 0, true},
        // What a person's own editor can leave: Qt reads these, the strict grammar does not. The window never writes them.
        {"[{\"a\":\"C:\\x\"}]", State::Damaged, 0, true},
        {"[{\"a\":\"1\t2\"}]", State::Damaged, 0, true},
        {"[{\"a\":1.}]", State::Damaged, 0, true},
        {"[{\"a\":.5}]", State::Damaged, 0, true},
        // And one that Qt refuses, a number beyond a double: it is kept as it is.
        {"[{\"a\":1e400,\"b\":-1e-400}]", State::Whole, 1, false},
    };
    for (const File& file : files) {
        const dsd_library::StoredRows ours = dsd_library::split_rows(Store::Systems, file.text.constData(),
                                                                     static_cast<std::size_t>(file.text.size()), "");
        EXPECT(ours.state == file.state && ours.rows.size() == file.rows, "a file's state", name_of(file.text));
        QJsonParseError error{};
        const QJsonDocument window = QJsonDocument::fromJson(file.text, &error);
        EXPECT((error.error == QJsonParseError::NoError && window.isArray()) == file.window_reads,
               "the window's reader", name_of(file.text));
        if (file.state == State::Whole && file.window_reads) {
            EXPECT(joined(Store::Systems, ours.rows) == rewritten(file.text), "a file written again",
                   name_of(file.text));
        }
    }
    EXPECT(joined(Store::Systems, split(Store::Systems, "[{\"a\":1e400}]")) == "[{\"a\":1e400}]", "a number is kept");
}

void
check_systems() {
    Random random(518);
    for (int i = 0; i < 150; ++i) {
        check_generated_file(random, i % 5 == 0);
    }
    check_dependent_fields();
    check_kept_members();
    check_known_differences();
}

} // namespace stored_record_test

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-stored-record-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    qunsetenv("DSD_NEO_CONFIG");
    stored_record_test::check_numbers_and_texts();
    stored_record_test::check_files();
    stored_record_test::check_systems();
    stored_record_test::check_scan_lists();
    stored_record_test::check_settings();
    return stored_record_test::failures() == 0 ? 0 : 1;
}
