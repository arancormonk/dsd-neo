// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the window makes of stored scan lists: the arguments and the target file of a scan, byte for byte, or the
 * refusal as it is read, and what the editor and the index of known frequencies take from the table of protocols.
 */

#include <QByteArray>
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
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <cstdio>
#include <qtenvironmentvariables.h>
#include <string>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/scan_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>

#include "../test_support/qt_test_paths.h"
#include "app_prefs.h"
#include "decryption_profiles_model.h"
#include "json_store.h"
#include "known_answers.h"
#include "known_frequency_index.h"
#include "saved_systems_model.h"
#include "scan_entry_name.h"
#include "scan_list_starter.h"
#include "scan_lists_model.h"
#include "session_input_qt.h"

namespace {

using known_answers::expect_answers;
using known_answers::expect_text;

void
expect(bool condition, int line) {
    if (!condition) {
        DSD_FPRINTF(stderr, "FAIL: line %d\n", line);
        ++known_answers::failures();
    }
}

#define check(...) expect(!!(__VA_ARGS__), __LINE__)

/* Made-up keys: 32 and 64 digits. */
const char* const kKey32 = "0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D";
const char* const kKey64 = "0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D";

QVariantMap
changed(QVariantMap map, const QVariantMap& changes) {
    for (auto it = changes.cbegin(); it != changes.cend(); ++it) {
        map.insert(it.key(), *it);
    }
    return map;
}

/* ---- What is stored ---- */

class Files {
  public:
    Files() {
        for (const char* name : {"c.csv", "g h.csv", "k.csv", "h.csv", "d.csv", "m.csv", "b.csv", "names.csv"}) {
            write(name, "a,b\n1,2\n");
        }
    }

    QString
    path(const char* name) const {
        return m_folder.filePath(QString::fromUtf8(name));
    }

    void
    write(const char* name, const QByteArray& text) const {
        QFile file(path(name));
        check(file.open(QIODevice::WriteOnly) && file.write(text) == text.size());
    }

    /* @p text with the folders of this run by a name of their own. */
    QString
    told(QString text) const {
        text.replace(m_folder.path(), QLatin1String("<files>"));
        return text.replace(dsd_qt::json_store_root(), QLatin1String("<data>"));
    }

  private:
    QTemporaryDir m_folder;
};

/* A profile as the window stores one, with the direct key @p typed and @p changes in what was made for the decoder. */
QJsonObject
profile(const char* uid, const char* protocol, const char* mode, const QVariantMap& changes,
        const QString& typed = QString()) {
    const QString reference = QStringLiteral("ref-") + QLatin1String(uid);
    const QVariantMap compiled = changed({{"encKeyType", ""},
                                          {"encKeyValue", ""},
                                          {"encForceKey", 0},
                                          {"keyCsvPath", ""},
                                          {"keysHexCsvPath", ""},
                                          {"keysDecCsvPath", ""},
                                          {"dmrTgKeyCsvPath", ""},
                                          {"dmrTgKeyClear", QLatin1String(protocol) == QLatin1String("dmr")},
                                          {"decryptionForce", -1},
                                          {"decryptionClearKeys", QLatin1String(mode) == QLatin1String("none")},
                                          {"decryptionProfileRef", reference},
                                          {"decryptionSelectionMode", mode},
                                          {"decryptionProtocol", protocol},
                                          {"decryptionLegacy", false}},
                                         changes);
    return QJsonObject::fromVariantMap({{"uid", uid},
                                        {"label", uid},
                                        {"protocol", protocol},
                                        {"mode", mode},
                                        {"runtimeRef", reference},
                                        {"directValue", typed},
                                        {"compiled", compiled}});
}

QJsonArray
stored_profiles(const Files& files) {
    QJsonObject again = profile("again", "p25", "automatic", {});
    again.insert(QStringLiteral("runtimeRef"), QStringLiteral("-r"));
    return {profile("files", "p25", "automatic",
                    {{"keysHexCsvPath", files.path("h.csv")}, {"keysDecCsvPath", files.path("d.csv")}}),
            profile("map", "dmr", "automatic",
                    {{"keysDecCsvPath", files.path("d.csv")},
                     {"dmrTgKeyCsvPath", files.path("m.csv")},
                     {"dmrTgKeyClear", false},
                     {"decryptionForce", 33}}),
            profile("basic", "dmr", "direct", {{"encKeyType", "basic"}, {"decryptionForce", 1}}, " 012 "),
            profile("aes", "p25", "direct", {{"encKeyType", "hex"}}, QString::fromLatin1(kKey32).toLower()),
            profile("scrambler", "mixed", "direct", {{"encKeyType", "scrambler"}, {"decryptionForce", 0}}, "17"),
            profile("none", "mixed", "none", {{"decryptionForce", 0}}),
            profile("vendor", "dmr", "vendor", {{"decryptionVendorArgs", QStringList{"-2", "0A0B"}}}),
            again,
            profile("gone", "p25", "automatic", {{"keysHexCsvPath", files.path("gone.csv")}})};
}

QString
uid_of(int number) {
    return QStringLiteral("00000000-0000-4000-8000-%1").arg(number, 12, 10, QLatin1Char('0'));
}

/* Saved systems, the uid of each its place here from 1 on. */
QJsonArray
stored_systems(const Files& files) {
    const QList<QVariantMap> systems{
        {{"name", "Trunked %1"},
         {"decodeFlag", "-ft -^"},
         {"trunking", true},
         {"chanCsvPath", files.path("c.csv")},
         {"p25BandplanCsvPath", files.path("b.csv")},
         {"groupCsvPath", files.path("g h.csv")},
         {"srcCsvPath", files.path("names.csv")},
         {"decryptionProfileUid", "files"},
         {"gainDb", 30}},
        {{"name", "Simulcast"}, {"decodeFlag", "-mq"}, {"encKeyType", "hex"}, {"encKeyValue", kKey64}},
        {{"name", "Mapped \"2\""}, {"decodeFlag", "-fs"}, {"decryptionProfileUid", "map"}},
        {{"name", "Older"}, {"decodeFlag", "-fs"}, {"keyCsvPath", files.path("k.csv")}, {"keyCsvHex", true}},
        {{"name", "Wide"}, {"decodeFlag", "-fn"}, {"encKeyType", "rc4"}, {"encKeyValue", "0a:0b"}},
        {{"name", "Narrow"}, {"decodeFlag", "-fi"}, {"decryptionProfileUid", "scrambler"}},
        {{"name", "Scrambled"},
         {"decodeFlag", "-fm"},
         {"encKeyType", "scrambler"},
         {"encKeyValue", "17"},
         {"encForceKey", 1}},
        {{"name", "Star"}, {"decodeFlag", "-fd"}, {"decryptionProfileUid", "gone"}},
        {{"name", "Fusion"}, {"decodeFlag", "-fy"}, {"groupCsvPath", files.path("g h.csv")}},
        {{"name", "Open"}, {"decodeFlag", "-fz"}},
        {{"name", "Keyed"}, {"decodeFlag", "-fz"}, {"decryptionProfileUid", "none"}},
        {{"name", "Direct mode"},
         {"decodeFlag", "-fT"},
         {"radioSettings", QVariantMap{{"decodeFlag", "-fT"}, {"squelch", "-60.4"}}}},
        {{"name", "Ground"}, {"decodeFlag", "-fA"}, {"extraArgs", "--nfm-bandwidth-hz 12500"}},
        {{"name", "Tower"},
         {"decodeFlag", "-fM"},
         {"radioSettings", QVariantMap{{"decodeFlag", "-fM"}, {"squelch", "noise+12"}}}},
        {{"name", "ProVoice"}, {"decodeFlag", "-fp"}},
        {{"name", "Extras"}, {"decodeFlag", "-fs"}, {"extraArgs", "-v"}},
        {{"name", "Lost"}, {"decodeFlag", "-ft"}, {"groupCsvPath", files.path("gone.csv")}},
        {{"name", "Comma"}, {"decodeFlag", "-ft"}, {"groupCsvPath", files.path("g,h.csv")}},
        {{"name", "Again"}, {"decodeFlag", "-ft"}, {"decryptionProfileUid", "again"}},
        {{"name", "Vendor"}, {"decodeFlag", "-fs"}, {"decryptionProfileUid", "vendor"}},
        {{"name", "Missing"}, {"decodeFlag", "-fs"}, {"decryptionProfileUid", "nobody"}}};
    QJsonArray out;
    for (const QVariantMap& system : systems) {
        const int number = static_cast<int>(out.size()) + 1;
        out.append(QJsonObject::fromVariantMap(changed(
            {{"uid", uid_of(number)}, {"sourceType", "usb"}, {"freqMhz", QString::number(150 + number)}}, system)));
    }
    return out;
}

/* ---- What a scan is started with ---- */

QVariantMap
entry_of(int system, const QVariantMap& changes = {}) {
    return changed({{"uid", QStringLiteral("s%1").arg(system)}, {"kind", "system"}, {"systemUid", uid_of(system)}},
                   changes);
}

QVariantMap
frequency_of(const char* id, const char* protocol, const char* mhz, const QVariantMap& changes = {}) {
    return changed({{"uid", id}, {"kind", "freq"}, {"protocol", protocol}, {"freqMhz", mhz}}, changes);
}

QVariantMap
with_profile(const char* uid) {
    return {{"decryptionMode", "profile"}, {"decryptionProfileUid", uid}};
}

QVariantMap
list_of(const QVariantList& entries, const QVariantMap& changes = {}) {
    return changed({{"uid", "list-1"}, {"name", "All"}, {"sourceType", "usb"}, {"entries", entries}}, changes);
}

/* The parts of the window that a scan starts with, over the same stores. */
struct Window {
    explicit Window(const Files& stored) : files(stored), starter(&prefs, &systems) {
        starter.setDecryptionProfiles(&profiles);
    }

    const Files& files;
    dsd_qt::AppPrefs prefs;
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::DecryptionProfilesModel profiles;
    dsd_qt::ScanListStarter starter;
};

QString
warnings_of(const QVariantMap& result) {
    const QStringList warnings = result.value("warnings").toStringList();
    return warnings.isEmpty() ? QString() : QStringLiteral(" / warns ") + known_answers::line_of(warnings);
}

/* Who mends the refusal @p result of a list, the sentence and the warnings before it. */
QString
refusal_of(const Window& window, const QVariantMap& result) {
    check(!result.value("ok").toBool() && result.value("args").toStringList().isEmpty());
    check(!result.value("error").toString().isEmpty());
    return window.files.told(result.value("category").toString() + QStringLiteral(": ")
                             + result.value("error").toString() + warnings_of(result));
}

/* What a start of @p list gives: its arguments, the file they name and the warnings, or its refusal. */
QString
start_answer(const Window& window, const QVariantMap& list) {
    const QVariantMap built = window.starter.build(list);
    if (!built.value("ok").toBool()) {
        return refusal_of(window, built);
    }
    QFile file(built.value("csvPath").toString());
    check(file.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(file.readAll()).replace(QLatin1Char('\n'), QLatin1Char('|'));
    return window.files.told(
        known_answers::line_of(known_answers::each_told(
            built.value("args").toStringList(), [&window](const QString& word) { return window.files.told(word); }))
        + QStringLiteral(" / ") + built.value("targetCount").toString() + QStringLiteral(" in ") + text
        + warnings_of(built));
}

/* The records of @p stored as the library has them. */
std::vector<dsd_library::Row>
rows_of(dsd_library::Store store, const QJsonArray& stored) {
    const QByteArray text = QJsonDocument(stored).toJson();
    return dsd_library::split_rows(store, text.constData(), static_cast<std::size_t>(text.size()), "").rows;
}

QString
told_note(const dsd_session::ScanNote& note) {
    const QString sentence = dsd_qt::session_sentence(note.message);
    return note.name.present ? dsd_qt::to_qstring(note.name.text) + QStringLiteral(": ") + sentence : sentence;
}

/* start_answer() of a program without the window, from the same records, when the file of the list is written to
   @p path. */
QString
library_answer(const Files& files, const QVariantMap& list, const QString& path) {
    const std::vector<dsd_library::Row> rows =
        rows_of(dsd_library::Store::ScanLists, {QJsonObject::fromVariantMap(list)});
    check(rows.size() == 1);
    const dsd_session::StartPrefs prefs;
    const dsd_library::ScanPlan plan =
        dsd_library::plan_scan(dsd_library::read_scan_list(rows.at(0).fields), rows.at(0).uid,
                               rows_of(dsd_library::Store::Systems, stored_systems(files)),
                               rows_of(dsd_library::Store::Profiles, stored_profiles(files)), prefs);
    QStringList warnings;
    for (const dsd_session::ScanNote& note : plan.warnings) {
        warnings << told_note(note);
    }
    const QString warns =
        warnings.isEmpty() ? QString() : QStringLiteral(" / warns ") + known_answers::line_of(warnings);
    QString refusal = told_note(plan.refusal);
    /* Nothing that could run comes with a refusal. */
    check(refusal.isEmpty() || (plan.csv.empty() && plan.targets_csv.empty() && plan.first_freq_mhz.empty()));
    dsd_session::ScanArgs built;
    if (refusal.isEmpty()) {
        built = dsd_session::build_scan(plan.list, {{dsd_qt::to_text(path)}, plan.first_freq_mhz, plan.tetra}, prefs);
        refusal = dsd_qt::session_sentence(built.refusal);
    }
    if (!refusal.isEmpty()) {
        return files.told(QStringLiteral("item: ") + refusal + warns);
    }
    check(QFileInfo(path).completeBaseName() == dsd_qt::to_qstring(plan.file_stem));
    QStringList args;
    for (const dsd_session::Text& argument : built.args) {
        args << files.told(dsd_qt::to_qstring(argument));
    }
    const QString text = QString::fromStdString(plan.csv);
    return files.told(known_answers::line_of(args) + QStringLiteral(" / ")
                      + QString::number(text.count(QLatin1Char('\n')) - 1) + QStringLiteral(" in ")
                      + QString(text).replace(QLatin1Char('\n'), QLatin1Char('|')) + warns);
}

/* Checks that a program without the window answers @p list as the window did, @p answer, when the file of the list is
   written to @p path. It may name the entry besides: that name, or empty. */
QString
expect_same(const Window& window, const QVariantMap& list, const QString& path, const QString& answer) {
    const QString other = library_answer(window.files, list, path);
    const QString item = QStringLiteral("item: ");
    const qsizetype added = other.size() - answer.size();
    if (answer.startsWith(item) && added > 2 && other.mid(item.size() + added - 2, 2) == QLatin1String(": ")
        && item + other.mid(item.size() + added) == answer) {
        return other.mid(item.size(), added - 2);
    }
    expect_text("without the window", 0, other, answer);
    return {};
}

/* Both programs start @p list alike. */
QString
both_answer(const Window& window, const QVariantMap& list) {
    const QString answer = start_answer(window, list);
    (void)expect_same(window, list,
                      dsd_qt::scan_list_csv_path(list.value("uid").toString(), list.value("name").toString(), 1),
                      answer);
    return answer;
}

/* Lists with more than one thing in them, in full. */
const char* const kStarts[] = {
    "--frontend none -i rtl:0:151M:30:0:72:0:2 --squelch-analog-default noise+10 -o pulse --tg-lockout-persist -t 2.0 "
    "--trunk-scan <data>/scan_lists/list-1/All.csv -G \"<files>/g h.csv\" --trunk-scan-dwell-ms 600000 "
    "--trunk-scan-activity-hold-ms 900 --no-scan-voice-only --no-scan-skip-silent --enc-lockout / 13 in "
    "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv,keys_dec_csv,p25_bandplan_csv,"
    "modulation,rtl_gain,label,options|s1,p25-trunk,151000000,<files>/c.csv,,,,,,<files>/b.csv,,30,\"Trunked %1\",-^ "
    "-G \"<files>/g h.csv\" -K \"<files>/h.csv\" -k \"<files>/d.csv\" --key-profile-ref "
    "ref-files|s2,p25-conventional,152000000,,,,,,,,cqpsk,,\"Simulcast\",-H "
    "0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D|s3,dmr-conventional,153000000,,,,,,,,,,\"Mapped "
    "'2'\",-k \"<files>/d.csv\" --dmr-tg-key-csv \"<files>/m.csv\" --dmr-force-algid 21 --key-profile-ref "
    "ref-map|s4,dmr-conventional,154000000,,,,,<files>/"
    "k.csv,,,,,\"Older\",|s5,nxdn-conventional,155000000,,,,,,,,,,\"Wide\",-1 "
    "0A0B|s6,nxdn48-conventional,156000000,,,,,,,,,,\"Narrow\",-R 17 --no-force-key --key-profile-ref "
    "ref-scrambler|s7,dpmr-conventional,157000000,,,,,,,,,,\"Scrambled\",-R 17 "
    "-4|s8,dstar-conventional,158000000,,,,,,,,,,\"Star\",|s9,ysf-conventional,159000000,,,,,,,,,,\"Fusion\",-G "
    "\"<files>/g "
    "h.csv\"|s10,m17-conventional,160000000,,,,,,,,,,\"Open\",|s12,tetra-dmo-conventional,162000000,,,,,,,,,,\"Direct "
    "mode\",--squelch -60|s13,nfm-conventional,163000000,,,,,,,,,,\"Ground\",--nfm-bandwidth-hz "
    "12500|s14,am-conventional,164000000,,,,,,,,,,\"Tower\",--squelch auto+12| / warns \"Trunked %1: the list's source "
    "aliases replace this system's source aliases.\" \"Direct mode: the saved squelch level runs as -60 dB in the scan "
    "list.\"",
    "--frontend none -i rtltcp:192.0.2.1:1234:451.0125M:30:0:48:0:2 --squelch-analog-default noise+10 -o pulse "
    "--tg-lockout-persist -t 2.0 --trunk-scan <data>/scan_lists/list-1/All.csv --src-csv <files>/names.csv "
    "--no-scan-voice-only --no-scan-skip-silent --enc-lockout / 7 in "
    "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv,keys_dec_csv,p25_bandplan_csv,"
    "modulation,rtl_gain,label,options|a,p25-conventional,451012500,,,,,,,,,,\"P25 · 451.0125 MHz\",-H "
    "0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D --key-profile-ref ref-aes|b,dmr-conventional,451012500,,,,,,,,,,\"DMR · 451.0125 "
    "MHz\",-b 012 --dmr-tg-key-clear -4 --key-profile-ref ref-basic|c,dmr-conventional,451025000,,,,,,,,,,\"Third\",-k "
    "\"<files>/d.csv\" --dmr-tg-key-csv \"<files>/m.csv\" --dmr-force-algid 21 --key-profile-ref "
    "ref-map|d,nxdn48-conventional,451037500,,,,,,,,,,\"NXDN48 · 451.0375 MHz\",--no-decryption-keys --no-force-key "
    "--key-profile-ref ref-none|e,dpmr-conventional,451050000,,,,,,,,,,\"dPMR · 451.05 MHz\",--no-decryption-keys "
    "--no-force-key|f,nfm-conventional,154430000,,,,,,,,,,\"NFM (analog) · 154.43 "
    "MHz\",|g,am-conventional,121500000,,300000,,,,,,,0,\"AM (analog) · 121.5 MHz\",|",
    "--frontend none -i airspy:153M:48:0:2 --squelch-analog-default noise+10 -o pulse --tg-lockout-persist -t 2.0 "
    "--trunk-scan <data>/scan_lists/list-1/All.csv --no-scan-voice-only --no-scan-skip-silent --enc-lockout / 3 in "
    "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv,keys_dec_csv,p25_bandplan_csv,"
    "modulation,rtl_gain,label,options|s3,dmr-conventional,153000000,,,,,,,,,,\"Mapped '2'\",-b 012 --dmr-tg-key-clear "
    "-4 --key-profile-ref ref-basic|s1,p25-trunk,151000000,<files>/c.csv,,,,,,<files>/b.csv,,30,\"Trunked %1\",-^ -G "
    "\"<files>/g h.csv\" --no-decryption-keys "
    "--no-force-key|s20b,dmr-conventional,170000000,,,,,,,,,,\"Vendor\",--dmr-tg-key-clear --no-decryption-keys "
    "--no-force-key| / warns \"Trunked %1: the list's source aliases replace this system's source aliases.\""};

QVariantList
started_lists(const Files& files) {
    const QVariantMap airspy{{"sourceType", "airspy"}};
    return {
        list_of({entry_of(1), entry_of(2), entry_of(3), entry_of(4), entry_of(5), entry_of(6), entry_of(7), entry_of(8),
                 entry_of(9), entry_of(10), entry_of(12), entry_of(13), entry_of(14)},
                {{"groupCsvPath", files.path("g h.csv")}, {"defaultDwellMs", 600000.0}, {"defaultHoldMs", 900}}),
        list_of(
            {frequency_of("a", "p25", "451.0125", with_profile("aes")),
             frequency_of("b", "dmr", "451.0125", with_profile("basic")),
             frequency_of("c", "dmr", "451.025", changed(with_profile("map"), {{"name", "Third"}})),
             frequency_of("d", "nxdn48", "451.0375", with_profile("none")),
             frequency_of("e", "dpmr", "451.05", {{"decryptionMode", "none"}}),
             frequency_of("f", "nfm", "154.43", with_profile("gone")),
             frequency_of("g", "am", "121.5", {{"dwellMs", 300000.0}, {"gainDb", 0}})},
            {{"sourceType", "rtltcp"}, {"host", "192.0.2.1"}, {"port", 1234}, {"srcCsvPath", files.path("names.csv")}}),
        list_of({entry_of(3, with_profile("basic")), entry_of(1, {{"decryptionMode", "none"}}),
                 entry_of(20, {{"enabled", false}}), entry_of(20, {{"decryptionMode", "none"}, {"uid", "s20b"}})},
                airspy)};
}

void
test_starts(const Files& files, const Window& window) {
    QStringList answers;
    for (const QVariant& list : started_lists(files)) {
        answers << both_answer(window, list.toMap());
    }
    known_answers::expect_table("starts", answers, kStarts);
}

constexpr char kExtraArguments[] =
    "item: Extras: This saved system has standalone Extra arguments. Remove them to use it in a manual list, or import "
    "a target CSV with supported switches in its options column.";
constexpr char kSessionKeys[] =
    "item: Keyed: M17 entries use the session's keys, never their own. Remove the key or decryption profile from this "
    "saved system, or set the key in the app's decoder options.";
constexpr char kAirspyRange[] =
    "item: A target at 10.000000 MHz is outside the 24 to 1700 MHz an Airspy tunes. Choose another receiver, or a "
    "frequency in that range.";
constexpr char kTetraRate[] =
    "item: This scan has TETRA DMO targets, which decode only at a bandwidth of 72 kHz. Set this list's bandwidth to "
    "72 kHz or App default, or remove the TETRA DMO targets. / warns \"Direct mode: the saved squelch level runs as "
    "-60 dB in the scan list.\"";

/* What a list alone is refused for, in full. */
const char* const kRefused[] = {
    "item: ProVoice: This decode mode cannot be used in a scan list.",
    kExtraArguments,
    "item: A CSV file is missing or unreadable. Select an existing imported CSV.",
    "item: Comma: CSV paths cannot contain comma, quote, CR or LF.",
    "item: Open this decryption profile and save it again.",
    "item: Vendor: Vendor keystream profiles require a standalone session; scan restoration is unavailable.",
    "item: The decryption profile is missing. Select another profile.",
    kSessionKeys,
    "item: A profile file is missing or cannot be read. Edit the profile and reselect its key source.",
    "item: Simulcast: The decryption profile protocol does not match this scan entry.",
    "item: Simulcast: The decryption profile protocol does not match this scan entry.",
    "item: The decryption profile is missing. Select another profile.",
    "item: Choose an inherited profile, a selected profile, or no keys for this entry.",
    "item: A saved system in this list no longer exists.",
    "item: Simulcast: Entry IDs must be unique letters, digits, underscores or hyphens (1..63).",
    "item: Simulcast: Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "item: 155.50 MHz: Duplicate target type and frequency.",
    "item: Enable at least one scan-list entry.",
    "item: Invalid scan-list ID.",
    "item: This scan list is a draft. Edit and save it before listening.",
    "item: Choose RTL USB, Airspy or RTL-TCP for the scan list.",
    "item: Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "item: CSV paths cannot contain comma, quote, CR or LF.",
    kAirspyRange,
    kTetraRate,
    "item: CSV paths cannot contain comma, quote, CR or LF.",
    "item: Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "item: Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "item: Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "item: Dwell and hold must be 250..600000 ms, or 0 to inherit.",
    "item: Choose either manual entries or an imported target CSV.",
    "item: A CSV file is missing or unreadable. Select an existing imported CSV.",
    "item: The selected target CSV is unavailable. Import it again or select another imported target CSV.",
    "item: The decryption profile is missing. Select another profile.",
    "item: A saved system in this list no longer exists.",
    "item: Enter a valid frequency in MHz."};

/* The entries that a program without the window names besides, each with its line above. */
const char* const kNamed[] = {"2 Lost",       "4 Again",           "6 Missing",         "8 Simulcast",
                              "11 Simulcast", "12 Simulcast",      "13 Entry number 1", "31 Lost",
                              "33 155.5 MHz", "34 Entry number 2", "35 Entry number 2"};

QVariantList
refused_lists(const Files& files) {
    const QVariantList one{entry_of(2)};
    const QString half = files.path("g,h") + QChar(0xD800) + QStringLiteral(".csv");
    return {list_of({entry_of(15)}),
            list_of({entry_of(16)}),
            list_of({entry_of(17)}),
            list_of({entry_of(18)}),
            list_of({entry_of(19)}),
            list_of({entry_of(20)}),
            list_of({entry_of(21)}),
            list_of({entry_of(11)}),
            list_of({entry_of(2, with_profile("gone"))}),
            list_of({entry_of(2, with_profile("vendor"))}),
            list_of({entry_of(2, with_profile("map"))}),
            list_of({entry_of(2, with_profile(""))}),
            list_of({entry_of(2, {{"decryptionMode", "other"}})}),
            list_of({entry_of(99)}),
            list_of({entry_of(2, {{"uid", "a\n"}})}),
            list_of({entry_of(2, {{"dwellMs", 249}})}),
            list_of({frequency_of("a", "p25", "155.5"), frequency_of("b", "p25", "155.50")}),
            list_of({}),
            list_of(one, {{"uid", "a b"}}),
            list_of(one, {{"isDraft", true}}),
            list_of(one, {{"sourceType", "udp"}}),
            list_of(one, {{"defaultDwellMs", 600001}}),
            list_of(one, {{"groupCsvPath", half}}),
            list_of({frequency_of("a", "p25", "10")}, {{"sourceType", "airspy"}}),
            list_of({entry_of(12)}, {{"bandwidthKhz", 48}}),
            list_of({}, {{"targetSource", "csv"}, {"targetsCsvPath", files.path("c.csv")}, {"srcCsvPath", half}}),
            list_of({}, {{"targetSource", "csv"}, {"targetsCsvPath", files.path("c.csv")}, {"defaultHoldMs", 1}}),
            list_of(one, {{"defaultDwellMs", 0.2}}),
            list_of(one, {{"defaultHoldMs", false}}),
            list_of({}, {{"targetSource", "csv"}, {"targetsCsvPath", files.path("c.csv")}, {"defaultDwellMs", true}}),
            list_of(one, {{"targetSource", "cvs"}}),
            list_of({entry_of(2), entry_of(17)}),
            list_of({}, {{"targetSource", "csv"}, {"targetsCsvPath", files.path("gone.csv")}}),
            list_of({entry_of(99, {{"enabled", false}}),
                     frequency_of("a", "p25", " 155.5 ", changed(with_profile("nobody"), {{"name", " "}}))}),
            list_of({entry_of(2), entry_of(99)}),
            list_of({entry_of(2), frequency_of("a", "p25", "")})};
}

void
test_refusals(const Files& files, const Window& window) {
    QStringList answers;
    QStringList named;
    for (const QVariant& value : refused_lists(files)) {
        const QVariantMap list = value.toMap();
        answers << refusal_of(window, window.starter.build(list));
        const QString name = expect_same(window, list, QString(), answers.last());
        if (!name.isEmpty()) {
            named << QString::number(answers.size() - 1) + QStringLiteral(" ") + name;
        }
        /* The editor's check says the same, but for a draft, which it saves. */
        const QVariantMap saved = window.starter.validateSaved(list);
        if (list.value("isDraft").toBool()) {
            check(saved.value("ok").toBool() && saved.value("error").toString().isEmpty());
        } else {
            expect_text("refusals by the editor", answers.size() - 1, refusal_of(window, saved), answers.last());
        }
    }
    known_answers::expect_table("refusals", answers, kRefused);
    known_answers::expect_table("names of refused entries", named, kNamed);
}

/* Every system and every protocol with every choice of keys. */
void
test_every_choice(const Window& window) {
    QVariantList choices{QVariantMap(), QVariantMap{{"decryptionMode", "none"}}};
    for (const char* uid : {"files", "map", "basic", "aes", "scrambler", "none", "vendor", "again", "gone", "nobody"}) {
        choices << with_profile(uid);
    }
    QStringList answers;
    for (const QVariant& choice : choices) {
        for (int system = 1; system <= window.systems.count(); ++system) {
            answers << both_answer(window, list_of({entry_of(system, choice.toMap())}));
        }
        for (const char* protocol :
             {"p25", "dmr", "nxdn", "nxdn48", "dpmr", "dstar", "ysf", "m17", "tetra_dmo", "nfm", "am", "", "edacs"}) {
            answers << both_answer(window, list_of({frequency_of("f", protocol, "155.5", choice.toMap())}));
        }
    }
    expect_answers("every choice of keys", answers, "0786ddebfb044927");
}

/* What the two programs could take in another order: of two systems that are refused the first in the order of the
   systems is told, and nothing is asked of an entry that is switched off. And what only warns: a width that the rate
   cannot filter. */
void
test_orders(const Window& window) {
    (void)both_answer(window, list_of({entry_of(21), entry_of(19)}));
    (void)both_answer(window,
                      list_of({entry_of(2), entry_of(3, changed(with_profile("nobody"), {{"enabled", false}}))}));
    (void)both_answer(window, list_of({entry_of(3), entry_of(3, changed(with_profile("basic"), {{"uid", "again"}}))}));
    check(
        both_answer(window, list_of({entry_of(13), entry_of(14)}, {{"bandwidthKhz", 8}})).contains("Skipped at every"));
}

/* What a list names from the current folder on, and through a link whose folder no row can name. */
void
test_relative_paths(const Files& files, const Window& window) {
    const QString before = QDir::currentPath();
    check(QDir::setCurrent(files.path("")) && QDir().mkpath(QStringLiteral("maps,old"))
          && QDir().mkpath(QStringLiteral("deep")));
    files.write("maps,old/r.csv", "a,b\n1,2\n");
    files.write("here.csv", "a,b\n1,2\n");
    QStringList names{QStringLiteral("here.csv"), QStringLiteral("./deep/../here.csv"), files.path("deep/../here.csv"),
                      QStringLiteral("maps,old/r.csv")};
    if (QFile::link(QStringLiteral("maps,old"), QStringLiteral("maps")) && QFileInfo(QStringLiteral("maps")).isDir()) {
        names << QStringLiteral("maps/r.csv");
    }
    for (const QString& name : std::as_const(names)) {
        const QString answer = both_answer(window, list_of({entry_of(2)}, {{"groupCsvPath", name}}));
        check(answer.startsWith(QLatin1String("item: ")) == name.startsWith(QLatin1String("maps,old")));
    }
    check(!both_answer(window, list_of({entry_of(2)}, {{"srcCsvPath", "here.csv"}})).contains("item: "));
    /* Without the half character it would be the file that is there. */
    const QString half = QStringLiteral("here") + QChar(0xD800) + QStringLiteral(".csv");
    check(both_answer(window, list_of({entry_of(2)}, {{"groupCsvPath", half}})).contains("missing or unreadable"));
    check(QDir::setCurrent(before));
}

/* ---- The table of protocols ---- */

/* The editor's list of protocols, in the order of its picker. */
const char* const kProtocols[] = {
    "{\"analog\":false,\"decodeFlag\":\"-ft\",\"id\":\"p25\",\"keys\":\"full\",\"label\":\"P25\",\"modulation\":true,"
    "\"profileProtocol\":\"p25\",\"trunking\":true,\"type\":\"p25-conventional\",\"widthHz\":12500}",
    "{\"analog\":false,\"decodeFlag\":\"-fs\",\"id\":\"dmr\",\"keys\":\"full\",\"label\":\"DMR\",\"modulation\":true,"
    "\"profileProtocol\":\"dmr\",\"trunking\":true,\"type\":\"dmr-conventional\",\"widthHz\":12500}",
    "{\"analog\":false,\"decodeFlag\":\"-fn\",\"id\":\"nxdn\",\"keys\":\"full\",\"label\":\"NXDN96\",\"modulation\":"
    "true,\"profileProtocol\":\"nxdn\",\"trunking\":true,\"type\":\"nxdn-conventional\",\"widthHz\":12500}",
    "{\"analog\":false,\"decodeFlag\":\"-fi\",\"id\":\"nxdn48\",\"keys\":\"full\",\"label\":\"NXDN48\",\"modulation\":"
    "true,\"profileProtocol\":\"nxdn\",\"trunking\":true,\"type\":\"nxdn48-conventional\",\"widthHz\":6250}",
    "{\"analog\":false,\"decodeFlag\":\"-fm\",\"id\":\"dpmr\",\"keys\":\"scrambler\",\"label\":\"dPMR\",\"modulation\":"
    "false,\"profileProtocol\":\"dpmr\",\"trunking\":false,\"type\":\"dpmr-conventional\",\"widthHz\":6250}",
    "{\"analog\":false,\"decodeFlag\":\"-fd\",\"id\":\"dstar\",\"keys\":\"none\",\"label\":\"D-STAR\",\"modulation\":"
    "false,\"profileProtocol\":\"\",\"trunking\":false,\"type\":\"dstar-conventional\",\"widthHz\":6250}",
    "{\"analog\":false,\"decodeFlag\":\"-fy\",\"id\":\"ysf\",\"keys\":\"none\",\"label\":\"YSF "
    "(C4FM)\",\"modulation\":false,\"profileProtocol\":\"\",\"trunking\":false,\"type\":\"ysf-conventional\","
    "\"widthHz\":12500}",
    "{\"analog\":false,\"decodeFlag\":\"-fz\",\"id\":\"m17\",\"keys\":\"session\",\"label\":\"M17\",\"modulation\":"
    "false,\"profileProtocol\":\"\",\"trunking\":false,\"type\":\"m17-conventional\",\"widthHz\":12500}",
    "{\"analog\":false,\"decodeFlag\":\"-fT\",\"id\":\"tetra_dmo\",\"keys\":\"none\",\"label\":\"TETRA "
    "DMO\",\"modulation\":false,\"profileProtocol\":\"\",\"trunking\":false,\"type\":\"tetra-dmo-conventional\","
    "\"widthHz\":25000}",
    "{\"analog\":true,\"decodeFlag\":\"-fA\",\"id\":\"nfm\",\"keys\":\"none\",\"label\":\"NFM "
    "(analog)\",\"modulation\":false,\"profileProtocol\":\"\",\"trunking\":false,\"type\":\"nfm-conventional\","
    "\"widthHz\":12500}",
    "{\"analog\":true,\"decodeFlag\":\"-fM\",\"id\":\"am\",\"keys\":\"none\",\"label\":\"AM "
    "(analog)\",\"modulation\":false,\"profileProtocol\":\"\",\"trunking\":false,\"type\":\"am-conventional\","
    "\"widthHz\":6000}"};

QString
json_of(const QVariantMap& map) {
    return QString::fromUtf8(QJsonDocument(QJsonObject::fromVariantMap(map)).toJson(QJsonDocument::Compact));
}

void
test_editor(void) {
    const dsd_qt::ScanListsModel lists;
    QStringList rows;
    for (const QVariant& value : lists.protocols()) {
        const QVariantMap protocol = value.toMap();
        rows << json_of(protocol);
        check(lists.protocolForFlag(protocol.value("decodeFlag").toString()) == protocol);
        check(lists.protocolForType(protocol.value("type").toString().toUpper()) == protocol);
    }
    known_answers::expect_table("protocols", rows, kProtocols);
    QStringList answers;
    for (const char* name : {"-ft",         "-f1",       "-f2",
                             " -mq  -^ ",   "-fm",       "-fM",
                             "-fT",         "-ft\n",     "",
                             "p25",         "p25-trunk", "P25-Trunk",
                             "dpmr-trunk",  "nxdn96",    "nxdn-conventional",
                             "tetra-dmo",   "tetra_dmo", "tetra-dmo-conventional",
                             "d-star",      "NFM",       "edacs-trunk",
                             "nxdn48-trunk"}) {
        const QString text = QString::fromLatin1(name);
        answers << QStringList{text.trimmed(),
                               lists.protocolForFlag(text).value("id").toString(),
                               lists.protocolForType(text).value("id").toString(),
                               dsd_qt::scan_entry_protocol_for_flag(text),
                               dsd_qt::scan_entry_protocol_label(text),
                               dsd_qt::scan_entry_type_label(text),
                               dsd_qt::scan_entry_system_label(text),
                               dsd_qt::scan_entry_name(QStringLiteral(" "), text, QStringLiteral(" 155.5 ")),
                               dsd_qt::scan_entry_name(QString(), text, QString()),
                               dsd_qt::scan_entry_name(QStringLiteral(" Site "), text, QStringLiteral("155.5"))}
                       .join(QLatin1Char('|'));
    }
    expect_answers("names of protocols", answers, "3dbcecf740371477");
}

/* The known frequencies at @p hz, each with how far from it is still found, which is half the width of its channel. */
QStringList
known_at(const dsd_qt::KnownFrequencyIndex& index, double hz) {
    QStringList out;
    for (const QVariant& value : index.lookup(hz, 200000)) {
        const QVariantMap match = value.toMap();
        int reach = 0;
        const auto still_known = [&index, &match, hz](int offset) {
            const QVariantList there = index.lookup(hz + offset, 200000);
            return there.contains(match);
        };
        while (reach <= 20000 && still_known(reach + 25)) {
            reach += 25;
        }
        out << match.value("name").toString() + QLatin1Char('|') + match.value("protocolLabel").toString()
                   + QLatin1Char('|') + match.value("source").toString() + QLatin1Char('|')
                   + match.value("targetId").toString() + QStringLiteral(" within %1").arg(reach);
    }
    out.sort(); // those of one frequency have no order of their own
    return out;
}

/* The channels of a map and the targets of a file, by every name a protocol has. */
void
test_known_frequencies(const Files& files) {
    static const char* const kModes[] = {"p25", "dmr", "nxdn96",    "nxdn48", "dpmr", "dstar",
                                         "ysf", "m17", "tetra-dmo", "nfm",    "am"};
    static const char* const kTypes[] = {"p25-trunk",         "p25-conventional",       "dmr-trunk",
                                         "dmr-conventional",  "nxdn-conventional",      "nxdn48-trunk",
                                         "dpmr-conventional", "dstar-conventional",     "ysf-conventional",
                                         "m17-conventional",  "tetra-dmo-conventional", "nfm-conventional",
                                         "am-conventional"};
    QList<double> places;
    const auto place = [&places](int number) {
        places << 400e6 + number * 1e6;
        return QByteArray::number(static_cast<qint64>(places.last()));
    };
    QByteArray map = "channel,frequency_hz,name,mode,options\n";
    int number = 0;
    for (const char* mode : kModes) {
        ++number;
        map += QByteArray::number(number) + ',' + place(number) + ",Channel " + mode + ',' + mode + ",\n";
    }
    map += "90," + place(90) + ",No mode,,\n"; // two calls of place() in one expression would have no order
    map += "91," + place(91) + ",Set,am,--am-bandwidth-hz 8000\n";
    files.write("modes.csv", map);
    QByteArray targets = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,label,options\n";
    number = 100;
    for (const char* type : kTypes) {
        ++number;
        targets += 't' + QByteArray::number(number) + ',' + type + ',' + place(number) + ",,,,," + type + ",\n";
    }
    files.write("targets.csv", targets);

    QJsonArray systems = stored_systems(files);
    systems.append(QJsonObject::fromVariantMap(
        {{"uid", uid_of(50)}, {"decodeFlag", "-fT"}, {"freqMhz", "390"}, {"chanCsvPath", files.path("modes.csv")}}));
    check(dsd_qt::json_store_save_array(QStringLiteral("saved_systems.json"), systems));
    QVariantList entries{entry_of(1), entry_of(12), entry_of(50), entry_of(6, {{"enabled", false}})};
    number = 200;
    dsd_qt::SavedSystemsModel systems_model;
    {
        const dsd_qt::ScanListsModel table;
        for (const QVariant& protocol : table.protocols()) {
            ++number;
            const QByteArray mhz = place(number).chopped(6);
            entries << frequency_of(('f' + QByteArray::number(number)).constData(),
                                    protocol.toMap().value("id").toByteArray().constData(), mhz.constData());
        }
    }
    const QVariantMap by_file{{"targetSource", "csv"},
                              {"targetsCsvPath", files.path("targets.csv")},
                              {"uid", "list-2"},
                              {"name", "File"},
                              {"entries", QVariantList()}};
    check(dsd_qt::json_store_save_array(
        QStringLiteral("scan_lists.json"),
        {QJsonObject::fromVariantMap(list_of(entries)), QJsonObject::fromVariantMap(list_of({}, by_file))}));
    dsd_qt::ScanListsModel lists;
    const dsd_qt::KnownFrequencyIndex index(&systems_model, &lists);
    for (int system = 1; system <= stored_systems(files).size(); ++system) {
        places << (150 + system) * 1e6;
    }
    places << 390e6;
    QStringList answers;
    for (const double hz : places) {
        answers << QString::number(hz / 1e6) + QStringLiteral(": ") + known_at(index, hz).join(QStringLiteral(" + "));
    }
    const QVariantMap session{{"path", files.path("targets.csv")}, {"uid", "list-2"}, {"name", "File"}};
    for (const QVariant& target : index.sessionTargets({session})) {
        answers << json_of(target.toMap());
    }
    expect_answers("known frequencies", answers, "e8c87d58558e9cce");
}

} // namespace

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-scan-start-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    qunsetenv("DSD_NEO_CONFIG");
    const Files files;
    check(dsd_qt::json_store_save_array(QStringLiteral("saved_systems.json"), stored_systems(files)));
    check(dsd_qt::json_store_save_array(QStringLiteral("decryption_profiles.json"), stored_profiles(files)));
    {
        const Window window(files);
        test_starts(files, window);
        test_refusals(files, window);
        test_every_choice(window);
        test_orders(window);
        test_relative_paths(files, window);
    }
    test_editor();
    test_known_frequencies(files);
    return known_answers::failures() == 0 ? 0 : 1;
}
