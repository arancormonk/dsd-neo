// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Holds use_profile() of stored_record.h to what the window makes of the same stored text.
 *
 * The text goes through DecryptionProfilesModel, as the content of its file, and through the library. What a start, a
 * scan entry and a running session get of each profile has to be the same, and so has each refusal: the start is
 * SessionArgsBuilder's, the entry is what ScanListStarter hands the session plan, and the running session's request is
 * the payload that CommandBridge submits, which this program takes instead of the command queue.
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
#include <QRegularExpression>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <cstring>
#include <iterator>
#include <map>
#include <qtenvironmentvariables.h>
#include <stdio.h>
#include <string>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>

#include "../test_support/qt_fs_fixtures.h"
#include "../test_support/qt_test_paths.h"
#include "command_bridge.h"
#include "decryption_profiles_model.h"
#include "json_store.h"
#include "known_answers.h"
#include "session_args.h"
#include "session_input_qt.h"
#include "stored_record_cases.h"

namespace {

int g_submissions = 0;
dsd_app_decryption_payload g_payload;
/* What the window has given since the last part of the test. */
QStringList g_answers;

} // namespace

/* The build gives this and CommandBridge's call of it another name than the command queue's. */
int
dsd_app_command_submit(int cmd_id, const void* payload, size_t payload_sz) {
    if (cmd_id != DSD_APP_CMD_DECRYPTION_APPLY || payload_sz != sizeof g_payload) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    ++g_submissions;
    DSD_MEMCPY(&g_payload, payload, sizeof g_payload);
    return 1;
}

namespace {

using namespace stored_record_test;
using dsd_library::LiveProfile;
using dsd_library::ProfileRefusal;
using dsd_library::Row;
using dsd_library::Store;
using dsd_qt::DecryptionProfilesModel;
using dsd_session::SystemInput;

constexpr const char* kFile = "decryption_profiles.json";

/* The window's sentence for a refusal. */
QString
sentence(ProfileRefusal refusal) {
    switch (refusal) {
        case ProfileRefusal::Missing:
            return QStringLiteral("The decryption profile is missing. Select another profile.");
        case ProfileRefusal::SaveAgain: return QStringLiteral("Open this decryption profile and save it again.");
        case ProfileRefusal::KeyFile:
            return QStringLiteral("A profile file is missing. Edit the profile and reselect its key source.");
        case ProfileRefusal::None:
        default: return QString();
    }
}

/* What both sides make of the file as it is now, the case @p case_name. The window compiles a record that never was as it
   loads it, and stores it; one that will not compile stays. */
struct Loaded {
    explicit Loaded(const char* case_name) : name(case_name) {}

    const char* name;
    DecryptionProfilesModel window;
    std::vector<Row> ours = split(Store::Profiles, read_store(kFile)); // after the window has loaded it
};

/* Where a failure is: the case and the profile. Never the record, which holds keys. */
QString
place(const Loaded& loaded, const QString& uid) {
    return QStringLiteral("(%1, profile \"%2\")").arg(QLatin1String(loaded.name), uid);
}

/* Names the facts that differ, without their values. */
void
expect_same_at(int line, const Facts& ours, const Facts& windows, const char* what, const QString& where) {
    if (ours != windows) {
        const QStringList names =
            ours.size() == windows.size() ? differing(ours, windows) : QStringList{QStringLiteral("one side has none")};
        fail_at(line, what, where + QLatin1Char(' ') + names.join(QLatin1String(", ")));
    }
}

QVariantMap
configuration(const Loaded& loaded, const QString& uid) {
    QString error;
    return loaded.window.configuration(uid, &error);
}

/* The files a profile can name. */
struct KeyFiles {
    QTemporaryDir folder;

    QString
    path(const char* name) const {
        return folder.filePath(QString::fromUtf8(name));
    }

    bool
    write(const char* name, const QByteArray& text) const {
        QFile file(path(name));
        return file.open(QIODevice::WriteOnly) && file.write(text) == text.size();
    }
};

/* @p facts on one line. */
QString
line_of(const Facts& facts) {
    QStringList words;
    for (auto fact = facts.cbegin(); fact != facts.cend(); ++fact) {
        words << fact.key() + QLatin1Char('=') + fact.value();
    }
    return words.join(QLatin1Char(' '));
}

/* @p text with the folders of this run, and the ids it made up, by a name of their own. */
QString
told(const KeyFiles& files, QString text) {
    static const QRegularExpression made_up(QStringLiteral("[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}"));
    text.replace(files.folder.path(), QLatin1String("<files>"));
    text.replace(dsd_qt::json_store_root(), QLatin1String("<data>"));
    return text.replace(made_up, QLatin1String("<uuid>"));
}

/* Holds what the window has given to @p checksum. */
void
expect_known(const char* part, const KeyFiles& files, const char* checksum) {
    QStringList answers;
    for (const QString& answer : g_answers) {
        answers << told(files, answer);
    }
    known_answers::expect_answers(part, answers, checksum);
    g_answers.clear();
}

/* ---- A running session ---- */

Facts
payload_facts() {
    const auto text = [](const char* bytes) { return fact(QString::fromUtf8(bytes)); };
    const bool forced = (g_payload.fields & DSD_APP_DECRYPTION_FORCE) != 0;
    return {{QStringLiteral("fields"), QString::number(g_payload.fields)},
            {QStringLiteral("source"), QString::number(g_payload.source)},
            {QStringLiteral("type"), QString::number(g_payload.key_type)},
            {QStringLiteral("force"), forced ? QString::number(g_payload.force) : QStringLiteral("none")},
            {QStringLiteral("value"), text(g_payload.value)},
            {QStringLiteral("hex"), text(g_payload.keys_hex)},
            {QStringLiteral("dec"), text(g_payload.keys_dec)},
            {QStringLiteral("map"), text(g_payload.map_file)},
            {QStringLiteral("profile"), text(g_payload.profile_ref)}};
}

/* The same of what the library gives; none when a text does not fit its place in the payload. */
Facts
request_facts(const SystemInput& system, const LiveProfile& live) {
    static const QStringList types{QStringLiteral("basic"),        QStringLiteral("hex"),
                                   QStringLiteral("rc4"),          QStringLiteral("scrambler"),
                                   QStringLiteral("m17Scrambler"), QStringLiteral("m17Aes")};
    bool fits = true;
    const auto text = [&fits](const dsd_session::Text& value, std::size_t capacity) {
        const QByteArray bytes = dsd_qt::to_qstring(value).toUtf8();
        fits = fits && !bytes.contains('\0') && static_cast<std::size_t>(bytes.size()) < capacity;
        return fact(QString::fromUtf8(bytes));
    };
    const unsigned fields = static_cast<unsigned>(DSD_APP_DECRYPTION_MATERIAL)
                            | static_cast<unsigned>(DSD_APP_DECRYPTION_MAP)
                            | (live.force.valid ? static_cast<unsigned>(DSD_APP_DECRYPTION_FORCE) : 0U);
    const Facts out{{QStringLiteral("fields"), QString::number(fields)},
                    {QStringLiteral("source"), QString::number(live.source)},
                    {QStringLiteral("type"), QString::number(types.indexOf(dsd_qt::to_qstring(system.key_type)))},
                    {QStringLiteral("force"), fact(live.force)},
                    {QStringLiteral("value"), text(system.key_value, sizeof g_payload.value)},
                    {QStringLiteral("hex"), text(system.profile.keys_hex_csv, sizeof g_payload.keys_hex)},
                    {QStringLiteral("dec"), text(system.profile.keys_dec_csv, sizeof g_payload.keys_dec)},
                    {QStringLiteral("map"), text(system.profile.dmr_tg_key_csv, sizeof g_payload.map_file)},
                    {QStringLiteral("profile"), text(system.profile.reference, sizeof g_payload.profile_ref)}};
    return fits ? out : Facts();
}

ProfileRefusal
check_live(const Loaded& loaded, dsd_qt::CommandBridge* bridge, const QString& uid) {
    SystemInput system;
    LiveProfile live;
    const ProfileRefusal refusal = dsd_library::use_profile(loaded.ours, dsd_qt::to_text(uid), &system, &live);
    const bool vendor = refusal == ProfileRefusal::None && live.vendor;
    const QString expected =
        vendor ? QStringLiteral("Vendor keystream profiles require Stop and a new standalone session.")
               : sentence(refusal);

    g_submissions = 0;
    const QVariantMap result = bridge->applyDecryptionProfile(uid, DSD_APP_KEY_SCOPE_DEFAULTS,
                                                              {{QStringLiteral("session"), QStringLiteral("77")}});
    const QString error = result.value(QStringLiteral("error")).toString();
    g_answers << QStringLiteral("live ") + (g_submissions == 0 ? error : line_of(payload_facts()));
    EXPECT(error == expected, "a running session's refusal",
           place(loaded, uid) + QStringLiteral(": \"%1\" against the window's \"%2\"").arg(expected, error));
    if (refusal == ProfileRefusal::None && !vendor) {
        expect_same_at(__LINE__, request_facts(system, live), g_submissions == 1 ? payload_facts() : Facts(),
                       "a running session's request", place(loaded, uid));
    } else {
        EXPECT(g_submissions == 0, "a refused profile is not sent", place(loaded, uid));
    }
    return refusal;
}

/* ---- A start ---- */

/* Systems that use a profile: with nothing, as each preset, and with keys of their own. */
const std::vector<QVariantMap>&
systems() {
    static const std::vector<QVariantMap> out = [] {
        std::vector<QVariantMap> maps{QVariantMap()};
        for (const char* flag : {"-ft", "-fs", "-fi", "-fz", "-fd", ""}) {
            maps.push_back({{QStringLiteral("sourceType"), QStringLiteral("usb")},
                            {QStringLiteral("name"), QStringLiteral("Site A")},
                            {QStringLiteral("freqMhz"), QStringLiteral("851.0125")},
                            {QStringLiteral("decodeFlag"), QLatin1String(flag)}});
        }
        QVariantMap keys = maps.back();
        keys.insert(QStringLiteral("encKeyType"), QStringLiteral("basic"));
        keys.insert(QStringLiteral("encKeyValue"), QStringLiteral("12"));
        keys.insert(QStringLiteral("encForceKey"), 2);
        keys.insert(QStringLiteral("keyCsvPath"), QStringLiteral("own.csv"));
        keys.insert(QStringLiteral("keyCsvHex"), true);
        maps.push_back(keys);
        return maps;
    }();
    return out;
}

QVariantMap
merged(QVariantMap system, const QVariantMap& fields) {
    for (auto field = fields.cbegin(); field != fields.cend(); ++field) {
        system.insert(field.key(), field.value());
    }
    return system;
}

void
check_start(Loaded& loaded, const QVariantMap& base, const QString& uid) {
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setDecryptionProfiles(&loaded.window);
    QVariantMap system = base;
    system.insert(QStringLiteral("decryptionProfileUid"), uid);
    dsd_qt::SessionArgsError error = dsd_qt::SessionArgsError::None;
    QString profile_error;
    const QStringList window_args = builder.startCandidate(system, QString(), &error, &profile_error);

    g_answers << QStringLiteral("start %1 ").arg(static_cast<int>(error))
                     + (profile_error.isEmpty() ? known_answers::line_of(window_args) : profile_error);

    SystemInput ours = dsd_qt::system_input(base);
    const ProfileRefusal refusal = dsd_library::use_profile(loaded.ours, dsd_qt::to_text(uid), &ours);
    EXPECT(profile_error == sentence(refusal), "a start's refusal",
           place(loaded, uid) + QStringLiteral(": ") + profile_error);
    if (refusal != ProfileRefusal::None) {
        EXPECT(window_args.isEmpty() && error == dsd_qt::SessionArgsError::KeyType, "a refused start",
               place(loaded, uid));
        expect_same_at(__LINE__, input_facts(ours), input_facts(dsd_qt::system_input(base)),
                       "a refused profile's system", place(loaded, uid));
        return;
    }
    const dsd_session::StartArgs built = dsd_session::build_start(ours, dsd_session::StartPrefs());
    QStringList args;
    for (const dsd_session::Text& arg : built.args) {
        args.append(dsd_qt::to_qstring(arg));
    }
    EXPECT(args == window_args && built.refusal.error == error, "a start's arguments", place(loaded, uid));
    ours.profile.mode.clear(); // a start does not ask for it, and the window's leaves it out
    expect_same_at(__LINE__, input_facts(ours),
                   input_facts(dsd_qt::system_input(merged(base, configuration(loaded, uid)))), "a start's input",
                   place(loaded, uid));
}

/* ---- A scan entry ---- */

SystemInput
entry_system(const QVariantMap& entry, const QVariantMap& system) {
    const dsd_session::ScanTargetsInput targets =
        dsd_qt::scan_targets_input({{QStringLiteral("entries"), QVariantList{entry}}}, QVariantList{system});
    EXPECT(targets.entries.size() == 1, "one entry");
    return targets.entries.at(0).system;
}

/* An entry for a system that has profile @p own, or none, and for a frequency; the entry chooses @p uid. */
void
check_entries(const Loaded& loaded, QVariantMap base, const QString& own, const QString& uid) {
    base.insert(QStringLiteral("uid"), QStringLiteral("system-one"));
    const QVariantMap of_system{{QStringLiteral("kind"), QStringLiteral("system")},
                                {QStringLiteral("systemUid"), QStringLiteral("system-one")}};
    const QVariantMap of_frequency{{QStringLiteral("kind"), QStringLiteral("freq")},
                                   {QStringLiteral("protocol"), QStringLiteral("dmr")},
                                   {QStringLiteral("freqMhz"), QStringLiteral("451.0125")}};
    for (const QVariantMap& entry : {of_system, of_frequency}) {
        SystemInput ours = entry_system(entry, base);
        QVariantMap system = base;
        if (!own.isEmpty() && entry == of_system) {
            system = merged(base, configuration(loaded, own));
            (void)dsd_library::use_profile(loaded.ours, dsd_qt::to_text(own), &ours);
            expect_same_at(__LINE__, input_facts(ours), input_facts(entry_system(entry, system)),
                           "an entry with its system's profile", place(loaded, own));
        }
        if (dsd_library::use_profile(loaded.ours, dsd_qt::to_text(uid), &ours) != ProfileRefusal::None) {
            continue; // the scan is refused with configuration()'s sentence, as a start is
        }
        QVariantMap chosen = entry;
        chosen.insert(QStringLiteral("decryptionConfiguration"), configuration(loaded, uid));
        g_answers << QStringLiteral("entry ") + line_of(input_facts(entry_system(chosen, system)));
        expect_same_at(__LINE__, input_facts(ours), input_facts(entry_system(chosen, system)),
                       "an entry with a profile", place(loaded, uid));
    }
}

/* ---- Files ---- */

/* The compiled form is an object in the record @p row. */
bool
is_compiled(const Row& row) {
    const auto field = row.fields.find(u"compiled");
    return field != row.fields.end() && !field->second.empty() && field->second.front() == '{';
}

/* Compares every use of each id in @p uids with the file @p text in both, the case @p name. Gives each one's refusal. */
std::vector<ProfileRefusal>
check_file(const char* name, const QByteArray& text, const QStringList& uids) {
    write_store(kFile, text);
    Loaded loaded(name);
    const std::vector<Row> stored = split(Store::Profiles, text);
    dsd_qt::CommandBridge bridge;
    bridge.setDecryptionProfiles(&loaded.window);

    std::vector<ProfileRefusal> out;
    QString before;
    for (const QString& uid : uids) {
        const ProfileRefusal refusal = check_live(loaded, &bridge, uid);
        for (const QVariantMap& system : systems()) {
            if (!uid.isEmpty()) { // a system without an id has no profile
                check_start(loaded, system, uid);
            }
            check_entries(loaded, system, before, uid);
        }
        /* Before the window has compiled it, the record as it is asks to be saved. */
        const dsd_session::Text id = dsd_qt::to_text(uid);
        const auto row = std::find_if(stored.begin(), stored.end(), [&id](const Row& r) { return r.uid == id; });
        if (!id.empty() && row != stored.end()) {
            SystemInput system;
            const ProfileRefusal as_stored = dsd_library::use_profile(stored, id, &system);
            EXPECT(as_stored == (is_compiled(*row) ? refusal : ProfileRefusal::SaveAgain), "a record as it is stored",
                   place(loaded, uid));
        }
        out.push_back(refusal);
        before = refusal == ProfileRefusal::None ? uid : before;
    }
    return out;
}

/* ---- Profiles the window compiles ---- */

/* @p text as a JSON text. */
QByteArray
json_text(const QString& text) {
    const QByteArray list = QJsonDocument(QJsonArray{text}).toJson(QJsonDocument::Compact);
    return list.mid(1, list.size() - 2);
}

/* Collects definitions as a restored setup has them: without a compiled form. */
class Definitions {
  public:
    void
    add(const char* protocol, const char* mode, const QVariantMap& fields) {
        static const int kForces[] = {-1, 0, 1, 33, 255};
        QVariantMap row = fields;
        row.insert(QStringLiteral("uid"), QStringLiteral("profile-%1").arg(m_rows.size()));
        row.insert(QStringLiteral("protocol"), QLatin1String(protocol));
        row.insert(QStringLiteral("mode"), QLatin1String(mode));
        row.insert(QStringLiteral("force"), kForces[static_cast<std::size_t>(m_rows.size()) % std::size(kForces)]);
        m_uids.append(row.value(QStringLiteral("uid")).toString());
        m_rows.append(QJsonObject::fromVariantMap(row));
    }

    QByteArray
    text() const {
        return QJsonDocument(m_rows).toJson(QJsonDocument::Compact);
    }

    const QStringList&
    uids() const {
        return m_uids;
    }

  private:
    QJsonArray m_rows;
    QStringList m_uids;
};

/* Made-up key material for a managed key of @p kind. */
QString
material(const QString& kind) {
    static const QMap<QString, QString> values{
        {QStringLiteral("scalar"), QStringLiteral("0A 0A-0B0B0C")},
        {QStringLiteral("aes128"), QStringLiteral("0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D")},
        {QStringLiteral("aes256"), QStringLiteral("0A0A0B0B0C0C0D0D").repeated(4)},
        {QStringLiteral("tdea"), QStringLiteral("0A0A0B0B0C0C0D0D").repeated(3)},
        {QStringLiteral("basic"), QStringLiteral("12")},
        {QStringLiteral("scrambler"), QStringLiteral("1234")}};
    return values.value(kind);
}

void
add_managed(const DecryptionProfilesModel& editor, const char* protocol, Definitions* out) {
    for (const QVariant& known : editor.keyKinds(QLatin1String(protocol))) {
        const QString kind = known.toMap().value(QStringLiteral("id")).toString();
        const QVariantMap by_id{{QStringLiteral("uid"), QStringLiteral("key-one")},
                                {QStringLiteral("kind"), kind},
                                {QStringLiteral("keyId"), 17},
                                {QStringLiteral("material"), material(kind)}};
        QVariantMap by_destination = by_id;
        by_destination.insert(QStringLiteral("uid"), QStringLiteral("key-two"));
        by_destination.insert(QStringLiteral("lookup"), QStringLiteral("destination"));
        by_destination.insert(QStringLiteral("keyId"), 1234);
        const bool destination = std::strcmp(protocol, "p25") != 0 && material(kind).size() < 32;
        /* Only a profile made from older key fields has a key list under some protocols. */
        const QVariantMap fields{{QStringLiteral("legacy"), true},
                                 {QStringLiteral("keySource"), QStringLiteral("managed")}};
        out->add(protocol, "automatic", merged(fields, {{QStringLiteral("keys"), QVariantList{by_id}}}));
        if (destination) {
            out->add(protocol, "automatic", merged(fields, {{QStringLiteral("keys"), QVariantList{by_destination}}}));
            out->add(protocol, "automatic",
                     merged(fields, {{QStringLiteral("keys"), QVariantList{by_id, by_destination}}}));
        }
    }
}

void
add_direct(const DecryptionProfilesModel& editor, const char* protocol, Definitions* out) {
    static const QMap<QString, QStringList> values{
        {QStringLiteral("basic"), {QStringLiteral("12"), QStringLiteral(" 012\n")}},
        {QStringLiteral("scrambler"), {QStringLiteral("1234"), QStringLiteral("\t01234 ")}},
        {QStringLiteral("rc4"), {QStringLiteral("0A0A0B0B0C"), QStringLiteral("0x0a:0a:0b:0b:0c")}},
        {QStringLiteral("hex"),
         {QStringLiteral("0a0A0b0B0c"),
          QStringLiteral(" 0X0a0a0b0b-0c0c0d0d\u00a0") + QStringLiteral("0A0A0B0B0C0C0D0D").repeated(3)}},
        {QStringLiteral("m17Scrambler"), {QStringLiteral("0A"), QStringLiteral("0x0a-0b-0c")}},
        {QStringLiteral("m17Aes"), {QStringLiteral("0a0a0b0b0c0c0d0d").repeated(2)}}};
    for (const QVariant& known : editor.directTypes(QLatin1String(protocol))) {
        const QString type = known.toMap().value(QStringLiteral("id")).toString();
        for (const QString& value : values.value(type)) {
            out->add(protocol, "direct",
                     {{QStringLiteral("legacy"), true}, // which any width of a key goes with
                      {QStringLiteral("directType"), type},
                      {QStringLiteral("directValue"), value}});
        }
    }
}

void
add_vendor(const char* protocol, const KeyFiles& files, Definitions* out) {
    const QString half = QStringLiteral("0a0a0b0b0c0c0d0d");
    const std::vector<std::pair<const char*, QString>> values{{"tytBp", QStringLiteral("0x0a0b")},
                                                              {"tytPc4", half.repeated(2)},
                                                              {"tytEp", half.repeated(2)},
                                                              {"retevis", half.repeated(4)},
                                                              {"baofeng", half.repeated(2)},
                                                              {"csi", half + QStringLiteral("0a")},
                                                              {"kenwood", QStringLiteral(" 1234 ")},
                                                              {"anytone", QStringLiteral("0A0B")},
                                                              {"static", QStringLiteral(" 8:F0:2:3 ")}};
    for (const auto& value : values) {
        out->add(protocol, "vendor",
                 {{QStringLiteral("vendorType"), QLatin1String(value.first)},
                  {QStringLiteral("vendorValue"), value.second}});
    }
    out->add(protocol, "vendor",
             {{QStringLiteral("vendorType"), QStringLiteral("vertex")},
              {QStringLiteral("vendorCsvPath"), files.path("vertex.csv")}});
}

/* What a start on a DMR system and a running session get of each DMR profile of check_compiled_profiles(), in full. */
const char* const kUses[] = {
    "[start] --dmr-tg-key-clear --no-decryption-keys --no-force-key --key-profile-ref <uuid> [end] | dec=\"\" fields=7 "
    "force=0 hex=\"\" map=\"\" profile=\"<uuid>\" source=0 type=-1 value=\"\"",
    "[start] -K <data>/decryption/profile-12/<uuid>.hex.csv --dmr-tg-key-clear -4 --key-profile-ref <uuid> [end] | "
    "dec=\"\" fields=7 force=1 hex=\"<data>/decryption/profile-12/<uuid>.hex.csv\" map=\"\" profile=\"<uuid>\" "
    "source=1 type=-1 value=\"\"",
    "[start] -k <data>/decryption/profile-13/<uuid>.dec.csv --dmr-tg-key-clear --dmr-force-algid 21 --key-profile-ref "
    "<uuid> [end] | dec=\"<data>/decryption/profile-13/<uuid>.dec.csv\" fields=7 force=33 hex=\"\" map=\"\" "
    "profile=\"<uuid>\" source=1 type=-1 value=\"\"",
    "[start] -K <data>/decryption/profile-14/<uuid>.hex.csv -k <data>/decryption/profile-14/<uuid>.dec.csv "
    "--dmr-tg-key-clear --dmr-force-algid ff --key-profile-ref <uuid> [end] | "
    "dec=\"<data>/decryption/profile-14/<uuid>.dec.csv\" fields=7 force=255 "
    "hex=\"<data>/decryption/profile-14/<uuid>.hex.csv\" map=\"\" profile=\"<uuid>\" source=1 type=-1 value=\"\"",
    "[start] -K <data>/decryption/profile-15/<uuid>.hex.csv --dmr-tg-key-clear --key-profile-ref <uuid> [end] | "
    "dec=\"\" fields=3 force=none hex=\"<data>/decryption/profile-15/<uuid>.hex.csv\" map=\"\" profile=\"<uuid>\" "
    "source=1 type=-1 value=\"\"",
    "[start] -K <data>/decryption/profile-16/<uuid>.hex.csv --dmr-tg-key-clear --no-force-key --key-profile-ref <uuid> "
    "[end] | dec=\"\" fields=7 force=0 hex=\"<data>/decryption/profile-16/<uuid>.hex.csv\" map=\"\" profile=\"<uuid>\" "
    "source=1 type=-1 value=\"\"",
    "[start] -K <data>/decryption/profile-17/<uuid>.hex.csv --dmr-tg-key-clear -4 --key-profile-ref <uuid> [end] | "
    "dec=\"\" fields=7 force=1 hex=\"<data>/decryption/profile-17/<uuid>.hex.csv\" map=\"\" profile=\"<uuid>\" "
    "source=1 type=-1 value=\"\"",
    "[start] -k <data>/decryption/profile-18/<uuid>.dec.csv --dmr-tg-key-clear --dmr-force-algid 21 --key-profile-ref "
    "<uuid> [end] | dec=\"<data>/decryption/profile-18/<uuid>.dec.csv\" fields=7 force=33 hex=\"\" map=\"\" "
    "profile=\"<uuid>\" source=1 type=-1 value=\"\"",
    "[start] -K <data>/decryption/profile-19/<uuid>.hex.csv -k <data>/decryption/profile-19/<uuid>.dec.csv "
    "--dmr-tg-key-clear --dmr-force-algid ff --key-profile-ref <uuid> [end] | "
    "dec=\"<data>/decryption/profile-19/<uuid>.dec.csv\" fields=7 force=255 "
    "hex=\"<data>/decryption/profile-19/<uuid>.hex.csv\" map=\"\" profile=\"<uuid>\" source=1 type=-1 value=\"\"",
    "[start] --dmr-tg-key-clear -b 12 --key-profile-ref <uuid> [end] | dec=\"\" fields=3 force=none hex=\"\" map=\"\" "
    "profile=\"<uuid>\" source=2 type=0 value=\"12\"",
    "[start] --dmr-tg-key-clear --no-force-key -b 012 --key-profile-ref <uuid> [end] | dec=\"\" fields=7 force=0 "
    "hex=\"\" map=\"\" profile=\"<uuid>\" source=2 type=0 value=\"012\"",
    "[start] --dmr-tg-key-clear -4 -1 0A0A0B0B0C --key-profile-ref <uuid> [end] | dec=\"\" fields=7 force=1 hex=\"\" "
    "map=\"\" profile=\"<uuid>\" source=2 type=2 value=\"0A0A0B0B0C\"",
    "[start] --dmr-tg-key-clear --dmr-force-algid 21 -1 0A0A0B0B0C --key-profile-ref <uuid> [end] | dec=\"\" fields=7 "
    "force=33 hex=\"\" map=\"\" profile=\"<uuid>\" source=2 type=2 value=\"0A0A0B0B0C\"",
    "[start] --dmr-tg-key-clear --dmr-force-algid ff -H 0A0A0B0B0C --key-profile-ref <uuid> [end] | dec=\"\" fields=7 "
    "force=255 hex=\"\" map=\"\" profile=\"<uuid>\" source=2 type=1 value=\"0A0A0B0B0C\"",
    "[start] --dmr-tg-key-clear -H 0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D --key-profile-ref "
    "<uuid> [end] | dec=\"\" fields=3 force=none hex=\"\" map=\"\" profile=\"<uuid>\" source=2 type=1 "
    "value=\"0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D\"",
    "[start] -k <files>/dec.csv --dmr-tg-key-clear --no-force-key --key-profile-ref <uuid> [end] | "
    "dec=\"<files>/dec.csv\" fields=7 force=0 hex=\"\" map=\"\" profile=\"<uuid>\" source=1 type=-1 value=\"\"",
    "[start] -K <files>/hex.csv --dmr-tg-key-clear -4 --key-profile-ref <uuid> [end] | dec=\"\" fields=7 force=1 "
    "hex=\"<files>/hex.csv\" map=\"\" profile=\"<uuid>\" source=1 type=-1 value=\"\"",
    "[start] --dmr-tg-key-clear --dmr-force-algid ff -2 0A0B --key-profile-ref <uuid> [end] | Vendor keystream "
    "profiles require Stop and a new standalone session.",
    "[start] --dmr-tg-key-clear -! 0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D --key-profile-ref <uuid> [end] | Vendor keystream "
    "profiles require Stop and a new standalone session.",
    "[start] --dmr-tg-key-clear --no-force-key -5 \"0A0A0B0B0C0C0D0D 0A0A0B0B0C0C0D0D\" --key-profile-ref <uuid> [end] "
    "| Vendor keystream profiles require Stop and a new standalone session.",
    "[start] --dmr-tg-key-clear -4 -@ 0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D "
    "--key-profile-ref <uuid> [end] | Vendor keystream profiles require Stop and a new standalone session.",
    "[start] --dmr-tg-key-clear --dmr-force-algid 21 --dmr-baofeng-pc5 0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D "
    "--key-profile-ref <uuid> [end] | Vendor keystream profiles require Stop and a new standalone session.",
    "[start] --dmr-tg-key-clear --dmr-force-algid ff --dmr-csi-ee72 0A0A0B0B0C0C0D0D0A --key-profile-ref <uuid> [end] "
    "| Vendor keystream profiles require Stop and a new standalone session.",
    "[start] --dmr-tg-key-clear -9 1234 --key-profile-ref <uuid> [end] | Vendor keystream profiles require Stop and a "
    "new standalone session.",
    "[start] --dmr-tg-key-clear --no-force-key -A 0A0B --key-profile-ref <uuid> [end] | Vendor keystream profiles "
    "require Stop and a new standalone session.",
    "[start] --dmr-tg-key-clear -4 -S 8:F0:2:3 --key-profile-ref <uuid> [end] | Vendor keystream profiles require Stop "
    "and a new standalone session.",
    "[start] --dmr-tg-key-clear --dmr-force-algid 21 --dmr-vertex-ks-csv <files>/vertex.csv --key-profile-ref <uuid> "
    "[end] | Vendor keystream profiles require Stop and a new standalone session.",
    "[start] --dmr-tg-key-csv <data>/decryption/profile-124/<uuid>.map.csv --no-decryption-keys --dmr-force-algid ff "
    "--key-profile-ref <uuid> [end] | dec=\"\" fields=7 force=255 hex=\"\" "
    "map=\"<data>/decryption/profile-124/<uuid>.map.csv\" profile=\"<uuid>\" source=1 type=-1 value=\"\"",
    "[start] --dmr-tg-key-csv <files>/map.csv --no-decryption-keys --key-profile-ref <uuid> [end] | dec=\"\" fields=3 "
    "force=none hex=\"\" map=\"<files>/map.csv\" profile=\"<uuid>\" source=1 type=-1 value=\"\"",
    "[start] -K <files>/hex.csv --dmr-tg-key-csv <files>/map.csv --no-force-key --key-profile-ref <uuid> [end] | "
    "dec=\"\" fields=7 force=0 hex=\"<files>/hex.csv\" map=\"<files>/map.csv\" profile=\"<uuid>\" source=1 type=-1 "
    "value=\"\""};

void
check_known_uses(const KeyFiles& files, const Definitions& all) {
    DecryptionProfilesModel window; // over the file that check_file() left
    dsd_qt::SessionArgsBuilder builder(nullptr);
    dsd_qt::CommandBridge bridge;
    bridge.setDecryptionProfiles(&window);
    builder.setDecryptionProfiles(&window);
    QStringList answers;
    for (const QString& uid : all.uids()) {
        if (window.get(uid).value(QStringLiteral("protocol")).toString() != QLatin1String("dmr")) {
            continue;
        }
        g_submissions = 0;
        const QVariantMap live = bridge.applyDecryptionProfile(uid, DSD_APP_KEY_SCOPE_DEFAULTS,
                                                               {{QStringLiteral("session"), QStringLiteral("77")}});
        QVariantMap system = systems().at(2); // the DMR one
        system.insert(QStringLiteral("decryptionProfileUid"), uid);
        dsd_qt::SessionArgsError error = dsd_qt::SessionArgsError::None;
        QString profile_error;
        const QStringList args = builder.startCandidate(system, QString(), &error, &profile_error);
        EXPECT(error == dsd_qt::SessionArgsError::None && profile_error.isEmpty(), "a start with a profile", uid);
        QString answer = known_answers::line_of(args) + QStringLiteral(" | ");
        answer.replace(QLatin1String("--frontend none -i rtl:0:851.0125M:30:0:48:0:2 --squelch-analog-default noise+10 "
                                     "-o pulse"),
                       QLatin1String("[start]"));
        answer.replace(QLatin1String("-fs --tg-lockout-persist --enc-lockout -t 2.0"), QLatin1String("[end]"));
        answer += g_submissions == 0 ? live.value(QStringLiteral("error")).toString() : line_of(payload_facts());
        answers << told(files, answer);
    }
    known_answers::expect_table("uses", answers, kUses);
}

void
check_compiled_profiles(const KeyFiles& files) {
    write_store(kFile, "[]");
    const DecryptionProfilesModel editor;
    Definitions all;
    for (const char* protocol : {"p25", "dmr", "nxdn", "dpmr", "m17", "mixed", "dstar", "ysf"}) {
        all.add(protocol, "none", {});
        add_managed(editor, protocol, &all);
        add_direct(editor, protocol, &all);
        for (const bool hex : {false, true}) {
            all.add(protocol, "automatic",
                    {{QStringLiteral("legacy"), true},
                     {QStringLiteral("legacyCsvPath"), files.path(hex ? "hex.csv" : "dec.csv")},
                     {QStringLiteral("legacyCsvHex"), hex}});
        }
    }
    add_vendor("dmr", files, &all);
    add_vendor("mixed", files, &all);
    const QVariantMap override_row{{QStringLiteral("talkgroup"), 100}, {QStringLiteral("keyId"), 17}};
    all.add("dmr", "automatic", {{QStringLiteral("mappings"), QVariantList{override_row}}});
    all.add("dmr", "automatic", {{QStringLiteral("mappingCsvPath"), files.path("map.csv")}});
    all.add("dmr", "automatic",
            {{QStringLiteral("mappingCsvPath"), files.path("map.csv")},
             {QStringLiteral("legacyCsvPath"), files.path("hex.csv")},
             {QStringLiteral("legacyCsvHex"), true}});
    all.add("p25", "automatic", {});

    const std::vector<ProfileRefusal> refusals = check_file("compiled by the window", all.text(), all.uids());
    expect_known("profiles that the window compiles", files, "3381135a36d41e81");
    check_known_uses(files, all);
    EXPECT(refusals.size() > 80, "many kinds of profile");
    for (std::size_t i = 0; i < refusals.size(); ++i) {
        EXPECT(refusals[i] == ProfileRefusal::None, "a profile that is right can be used",
               all.uids().at(static_cast<qsizetype>(i)));
    }
}

/* ---- Refusals ---- */

/* Every combination of what can be wrong with a profile, for each use of it. */
void
check_refusals(const KeyFiles& files) {
    QStringList rows;
    QStringList uids{QStringLiteral("nobody"), QString(), QStringLiteral("not an id")};
    std::vector<ProfileRefusal> expected(3, ProfileRefusal::Missing);
    for (const char* const mode : {"automatic", "vendor", "direct"}) {
        for (const char* const reference : {"\"ref-a\"", "\"-ref\"", "\"\"", "null", "\"r\\u0000\"", "12"}) {
            for (const char* const compiled_reference : {"\"ref-b\"", "\"a b\"", "[]", "5"}) {
                for (const char* const file : {"hex.csv", "gone.csv"}) {
                    const QString uid = QStringLiteral("p%1").arg(rows.size());
                    const QString path = QString::fromUtf8(json_text(files.path(file)));
                    rows.append(QStringLiteral(R"({"uid":"%1","mode":"%2","directValue":"0a 0a","runtimeRef":%3,)")
                                    .arg(uid, QLatin1String(mode), QLatin1String(reference))
                                + QStringLiteral(R"("compiled":{"decryptionProfileRef":%1,"encKeyType":"hex",)")
                                      .arg(QLatin1String(compiled_reference))
                                + QStringLiteral(R"("decryptionSelectionMode":"%1","keysDecCsvPath":%2}})")
                                      .arg(QLatin1String(mode), path));
                    uids.append(uid);
                    const bool usable = (reference[1] == 'r' && reference[2] == 'e') || reference[0] == '1';
                    const bool usable_compiled = compiled_reference[1] == 'r' || compiled_reference[0] == '5';
                    expected.push_back(!usable || !usable_compiled ? ProfileRefusal::SaveAgain
                                       : file[0] == 'g'            ? ProfileRefusal::KeyFile
                                                                   : ProfileRefusal::None);
                }
            }
        }
    }
    /* A compiled form of another type, with a definition that does not compile. */
    for (const char* const compiled : {"null", "5", "\"x\"", "[]", "[{\"decryptionProfileRef\":\"r\"}]", "true"}) {
        const QString uid = QStringLiteral("p%1").arg(rows.size());
        rows.append(QStringLiteral(R"({"uid":"%1","mode":"direct","protocol":"p25","runtimeRef":"r","compiled":%2})")
                        .arg(uid, QLatin1String(compiled)));
        uids.append(uid);
        expected.push_back(ProfileRefusal::SaveAgain);
    }
    rows.append(QStringLiteral(R"({"runtimeRef":"r","compiled":{"decryptionProfileRef":"r"}})"));
    rows.append(QStringLiteral(R"({"uid":"not an id","runtimeRef":"r","compiled":{"decryptionProfileRef":"r"}})"));
    EXPECT(check_file("refusals", "[" + rows.join(QLatin1Char(',')).toUtf8() + "]", uids) == expected,
           "each refusal in its order");

    /* Two profiles of one id: the first counts, whichever that is. */
    const QByteArray good = R"({"uid":"one","runtimeRef":"ref-a","compiled":{"decryptionProfileRef":"ref-a"}})";
    const QByteArray other = R"({"uid":"one","runtimeRef":"ref-b","compiled":{"decryptionProfileRef":"ref-b"}})";
    const QByteArray bad = R"({"uid":"one","runtimeRef":"","compiled":{"decryptionProfileRef":"ref-c"}})";
    const QStringList one{QStringLiteral("one")};
    using Refusals = std::vector<ProfileRefusal>;
    EXPECT(check_file("two of one id", "[" + good + "," + other + "]", one) == Refusals{ProfileRefusal::None},
           "the first of two");
    EXPECT(check_file("two of one id", "[" + other + "," + good + "]", one) == Refusals{ProfileRefusal::None},
           "the other first");
    EXPECT(check_file("two of one id", "[" + good + "," + bad + "]", one) == Refusals{ProfileRefusal::None},
           "a bad one second");
    EXPECT(check_file("two of one id", "[" + bad + "," + good + "]", one) == Refusals{ProfileRefusal::SaveAgain},
           "a bad one first");
    EXPECT(check_file("a number as the id",
                      R"([{"uid":1e-5,"runtimeRef":1e-7,"compiled":{"decryptionProfileRef":true}}])",
                      {QStringLiteral("1e-05")})
               == Refusals{ProfileRefusal::None},
           "an id that is a number");
}

/* What is a file that can be read, link or not. */
void
check_key_files(const KeyFiles& files) {
    const QString target = files.path("hex.csv");
    EXPECT(files.write("denied.csv", "x") && files.write("empty.csv", ""), "more files");
    const char* const accents = "Zo\xC3\xAB \xF0\x9F\x98\x80.csv";
    EXPECT(files.write(accents, "x"), "a name past ASCII");
    const DsdTestDeniedAccess denied(files.path("denied.csv"), DsdTestDeniedAccess::Access::Read);
    std::vector<std::pair<QString, bool>> paths{{target, true},
                                                {files.path("empty.csv"), true},
                                                {files.path(accents), true},
                                                {files.folder.path(), false},
                                                {files.path("gone.csv"), false},
                                                {files.path("hex.csv/under"), false},
                                                {target + QChar(0), false},
                                                {files.path(" "), false}};
    /* Where the window answers otherwise: half of a surrogate pair is dropped from a name on macOS, so it finds another
       file, and a link is a file by itself on Windows, wherever it leads. */
    const QString broken_name = target + QChar(0xD800);
    EXPECT(!dsd_library::is_readable_file(broken_name.toStdU16String()), "a name that is none");
#ifndef Q_OS_DARWIN
    paths.emplace_back(broken_name, false);
#endif
    /* A privileged account reads what is denied, and on Windows the window does not look at the access list. */
    const QFileInfo denied_file(files.path("denied.csv"));
    paths.emplace_back(denied_file.filePath(), denied_file.isFile() && denied_file.isReadable());
    const bool links = dsd_test_qt_symlink(target, files.path("link.csv"));
    if (links) {
        EXPECT(dsd_test_qt_symlink(files.path("link.csv"), files.path("link-to-link.csv"))
                   && dsd_test_qt_symlink(files.path("gone.csv"), files.path("dangling.csv"))
                   && dsd_test_qt_symlink(files.folder.path(), files.path("folder-link")),
               "more links");
        paths.insert(paths.end(), {{files.path("link.csv"), true},
                                   {files.path("link-to-link.csv"), true},
                                   {files.path("folder-link"), false}});
        const QString dangling = files.path("dangling.csv");
        EXPECT(!dsd_library::is_readable_file(dangling.toStdU16String()), "a link to nowhere");
#ifndef Q_OS_WIN
        paths.emplace_back(dangling, false);
#endif
    } else {
        DSD_FPRINTF(stderr, "this account may not make symbolic links: key files behind a link are left out\n");
    }
    QJsonArray rows;
    QStringList uids;
    std::vector<ProfileRefusal> expected;
    const auto add = [&](const char* key, const QString& path, bool readable) {
        uids.append(QStringLiteral("p%1").arg(rows.size()));
        rows.append(QJsonObject{
            {QStringLiteral("uid"), uids.back()},
            {QStringLiteral("runtimeRef"), QStringLiteral("ref")},
            {QStringLiteral("compiled"), QJsonObject{{QStringLiteral("decryptionProfileRef"), QStringLiteral("ref")},
                                                     {QLatin1String(key), path}}}});
        expected.push_back(readable ? ProfileRefusal::None : ProfileRefusal::KeyFile);
    };
    for (const char* const key : {"keysHexCsvPath", "keysDecCsvPath", "dmrTgKeyCsvPath"}) {
        for (const auto& path : paths) {
            add(key, path.first, path.second);
        }
        /* A key file of the older kind is not asked for. */
        add("keyCsvPath", files.path("gone.csv"), true);
    }
    const std::vector<ProfileRefusal> refusals =
        check_file("key files", QJsonDocument(rows).toJson(QJsonDocument::Compact), uids);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        EXPECT(refusals.at(i) == expected[i], "what is a key file", QStringLiteral("(key files, profile %1)").arg(i));
    }
    /* A link to a folder goes before the folder: Windows removes it as a folder, and not what it names. */
    const QString folder_link = files.path("folder-link");
    EXPECT(!links || QFile::remove(folder_link) || QDir().rmdir(folder_link), "the link to a folder is removed");
}

/* The format of a key file of the older kind: a compiled form that has one replaces the system's, with a file or not. */
void
check_key_format() {
    QByteArrayList rows;
    QStringList uids;
    for (const char* const file : {"", ",\"keyCsvPath\":\"\"", ",\"keyCsvPath\":\"older.csv\""}) {
        for (const char* const format : {"", ",\"keyCsvHex\":true", ",\"keyCsvHex\":false", ",\"keyCsvHex\":null"}) {
            const QByteArray uid = "p" + QByteArray::number(rows.size());
            rows.append(R"({"uid":")" + uid + R"(","runtimeRef":"r","compiled":{"decryptionProfileRef":"r")" + file
                        + format + "}}");
            uids.append(QString::fromUtf8(uid));
        }
    }
    EXPECT(check_file("key file format", "[" + rows.join(',') + "]", uids)
               == std::vector<ProfileRefusal>(static_cast<std::size_t>(rows.size()), ProfileRefusal::None),
           "a key file's format refuses nothing");
}

/* ---- Any stored text ---- */

/* What a compiled form holds, with values that another program or an older version could have left. */
const std::vector<FieldCases>&
compiled_fields(const KeyFiles& files) {
    static const std::vector<QByteArray> paths{json_text(files.path("hex.csv")), json_text(files.path("gone.csv"))};
    static const std::vector<const char*> file{"\"\"", "\"\"", "\"\"", paths[0].constData(), paths[1].constData()};
    static const std::vector<FieldCases> fields{
        {"encKeyType",
         {"\"\"", "\"basic\"", "\"hex\"", "\"rc4\"", "\"scrambler\"", "\"m17Scrambler\"", "\"m17Aes\""},
         {"\"other\""}},
        {"encKeyValue", {"\"\""}, {"\"0A0A\"", "\"12\"", "12"}},
        {"encForceKey", {"0"}, {"1", "2", "\"1\""}},
        {"keyCsvPath", {"\"\""}, {"\"older.csv\""}},
        {"keyCsvHex", {"true", "false"}},
        {"keysHexCsvPath", file},
        {"keysDecCsvPath", file},
        {"dmrTgKeyCsvPath", file},
        {"dmrTgKeyClear", {"true", "false"}},
        {"decryptionClearKeys", {"true", "false"}},
        {"decryptionProfileRef", {"\"ref-a\"", "\"0a0b\""}, {"\"-r\"", "\"r\\ud800\"", "\"r\\u0000\""}},
        {"decryptionSelectionMode", {"\"none\"", "\"vendor\"", "\"direct\"", "\"automatic\""}},
        {"decryptionProtocol", {"\"p25\"", "\"dmr\"", "\"nxdn\"", "\"m17\"", "\"mixed\""}},
        {"decryptionLegacy", {"true", "false"}},
        {"decryptionVendorArgs",
         {"[\"-2\",\"0A0B\"]", "[]", "[\"-5\",\"0A0A0B0B0C0C0D0D 0A0A0B0B0C0C0D0D\"]"},
         {"[1,true,null,[1],{\"a\":1},0.5]"},
         false,
         true}};
    return fields;
}

const std::vector<FieldCases>&
record_fields() {
    static const std::vector<FieldCases> fields{
        {"label", {"\"One\"", "\"\""}},
        {"protocol", {"\"p25\"", "\"dmr\"", "\"mixed\""}},
        {"mode", {"\"direct\"", "\"none\"", "\"vendor\"", "\"automatic\""}},
        {"force", {"0", "-1", "33"}},
        {"legacy", {"true", "false"}},
        {"directType", {"\"hex\"", "\"basic\""}},
        {"runtimeRef", {"\"ref-a\"", "\"0a0b\""}, {"\"-r\"", "\"r\\ud800\"", "\"a b\""}},
        {"schemaVersion", {"1"}}};
    return fields;
}

void
check_generated(const KeyFiles& files) {
    static const std::vector<const char*> typed{"\"0a0A 0b-0B:0c0C\"",
                                                "\"0X0a0a0b0b0c\"",
                                                "\" 12 \"",
                                                "\"\\u00a012\\u2003\"",
                                                "\"0x\"",
                                                "\"\\ufb000a\"",
                                                "\"12\\u0000\"",
                                                "\"\"",
                                                "12",
                                                "true",
                                                "null",
                                                "[\"12\"]",
                                                "1.5"};
    /* No number beyond int, not even in a text: check_known_differences(). */
    static const std::vector<const char*> forces{"-1",   "0",     "1",      "33",   "255",    "31",   "256",
                                                 "-5",   "0.6",   "-0.6",   "2.5",  "\"33\"", "\"\"", "\"x\"",
                                                 "null", "false", "\"-1\"", "true", "[1]",    "{}",   "\" 1 \""};
    Random random(1240);
    int used = 0;
    int refused = 0;
    for (int file = 0; file < 60; ++file) {
        QByteArrayList rows;
        QStringList uids;
        for (int i = 0; i < 20; ++i) {
            const QByteArray uid = "p" + QByteArray::number(i);
            QByteArray record = record_text(random, record_fields(), '"' + uid + '"');
            record.chop(1);
            if (random.percent(90)) {
                const std::size_t at = random.below(typed.size());
                record += QByteArray(",\"directValue\":") + typed[at];
            }
            if (random.percent(95)) {
                QByteArray compiled = record_text(random, compiled_fields(files), QByteArray());
                compiled.chop(1);
                const std::size_t at = random.below(forces.size() + 1);
                if (at < forces.size()) {
                    compiled += QByteArray(compiled.size() > 1 ? "," : "") + "\"decryptionForce\":" + forces[at];
                }
                record += ",\"compiled\":" + compiled + '}';
            }
            rows.append(record + '}');
            uids.append(QString::fromUtf8(uid));
        }
        for (const ProfileRefusal refusal : check_file("generated", "[" + rows.join(',') + "]", uids)) {
            (refusal == ProfileRefusal::None ? used : refused) += 1;
        }
    }
    EXPECT(used > 100 && refused > 100, "generated profiles are used and refused",
           QString::number(used) + QLatin1Char(' ') + QString::number(refused));
}

/* Where the library reads a record otherwise than the window. The window never writes one of these. */
void
check_known_differences() {
    const auto load = [](const QByteArray& fields, const QByteArray& compiled, const QByteArray& uid = "one") {
        const QByteArray text = R"([{"uid":")" + uid + R"(","runtimeRef":"r",)" + fields
                                + R"("compiled":{"decryptionProfileRef":"r")" + compiled + "}}]";
        write_store(kFile, text);
        return split(Store::Profiles, text);
    };
    const QString one = QStringLiteral("one");
    SystemInput system;
    LiveProfile live;

    /* A letter past ASCII in a hexadecimal key, which is no key for either, stays as it is typed. */
    std::vector<Row> rows = load(R"("mode":"direct","directValue":"\u00e9a",)", R"(,"encKeyType":"hex")");
    EXPECT(dsd_library::use_profile(rows, u"one", &system) == ProfileRefusal::None, "a letter past ASCII");
    EXPECT(system.key_value == dsd_session::Text({0xE9, u'A'}), "ours");
    EXPECT(DecryptionProfilesModel().configuration(one, nullptr).value(QStringLiteral("encKeyValue")).toString()
               == QStringLiteral("\u00c9A"),
           "the window's");

    /* So does half of a surrogate pair, which Qt can make a character of its own of. */
    rows = load(R"("mode":"direct","directValue":"0a\ud8000b",)", R"(,"encKeyType":"hex")");
    EXPECT(dsd_library::use_profile(rows, u"one", &system) == ProfileRefusal::None, "half of a surrogate pair");
    EXPECT(system.key_value == dsd_session::Text({u'0', u'A', 0xD800, u'0', u'B'}), "ours");
    EXPECT(!dsd_qt::session_args_key_valid(
               QStringLiteral("hex"),
               DecryptionProfilesModel().configuration(one, nullptr).value(QStringLiteral("encKeyValue")).toString()),
           "the window's is no key");

    /* A forcing that no int holds is none; the window sends its low half. */
    rows = load("", R"(,"decryptionForce":4294967297)");
    EXPECT(dsd_library::use_profile(rows, u"one", &system, &live) == ProfileRefusal::None, "a wide forcing");
    EXPECT(live.force.valid && live.force.value == 0, "ours", fact(live.force));
    EXPECT(DecryptionProfilesModel().configuration(one, nullptr).value(QStringLiteral("decryptionForce")).toInt() == 1,
           "the window's");

    /* A text is no list of arguments; Qt makes a list of one. */
    rows = load("", R"(,"decryptionVendorArgs":"-5")");
    EXPECT(dsd_library::use_profile(rows, u"one", &system) == ProfileRefusal::None, "a text for the arguments");
    EXPECT(system.profile.vendor_args.empty(), "ours");
    EXPECT(DecryptionProfilesModel()
                   .configuration(one, nullptr)
                   .value(QStringLiteral("decryptionVendorArgs"))
                   .toStringList()
               == QStringList{QStringLiteral("-5")},
           "the window's");

    /* A compiled form gives keys alone; the window lets it replace any field of the system. */
    rows = load("", R"(,"freqMhz":"852")");
    system.tuner.freq_mhz = u"851";
    EXPECT(dsd_library::use_profile(rows, u"one", &system) == ProfileRefusal::None, "a field that is no key");
    EXPECT(system.tuner.freq_mhz == u"851", "ours");
    EXPECT(DecryptionProfilesModel().configuration(one, nullptr).contains(QStringLiteral("freqMhz")), "the window's");

    /* An id with a line feed at its end is none; the window's expression takes it. */
    rows = load("", "", R"(one\n)");
    EXPECT(dsd_library::use_profile(rows, u"one\n", &system) == ProfileRefusal::Missing, "an id with a line feed");
    EXPECT(!DecryptionProfilesModel().configuration(QStringLiteral("one\n"), nullptr).isEmpty(), "the window's");
}

} // namespace

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-stored-profile-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    qunsetenv("DSD_NEO_CONFIG");
    const KeyFiles files;
    EXPECT(files.write("hex.csv", "keyid,value0\n1,0A0A0B0B0C\n") && files.write("dec.csv", "keyid,value\n1,1234\n")
               && files.write("map.csv", "tg_dec,keyid_hex\n100,11\n")
               && files.write("vertex.csv", "key_hex,keystream_spec\n1,8:AA\n"),
           "the key files");
    check_compiled_profiles(files);
    check_refusals(files);
    expect_known("refused profiles", files, "92f4b5df153efe62");
    check_key_files(files);
    g_answers.clear(); // which files can be read is the platform's to say, and is expected there
    check_key_format();
    expect_known("the format of a key file", files, "cadafa502d2bbac7");
    check_generated(files);
    expect_known("generated profiles", files, "59ebc2c016353589");
    check_known_differences();
    return failures() + known_answers::failures() == 0 ? 0 : 1;
}
