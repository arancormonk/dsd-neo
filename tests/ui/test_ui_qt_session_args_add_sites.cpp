// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests (issue #962): Add sites, SavedSystemsModel::addSitesLike(), and the start check a row about to be saved is
 * held to, SessionArgsBuilder::savedRowError(). The rows built from a group's lead row (what they take from it and what
 * they never do, as saved and in the argv a start builds), the retained private key, the decryption profile, the lead
 * gone or regrouped, refused site ids, a row the start check refuses and a failed save (nothing saved in either), and
 * the check itself on the row's own receiver, never the app receiver. Called from test_ui_qt_session_args.cpp's
 * main. */

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <dsd-neo/app_control/session_message.h>
#include <stdio.h>
#include <utility>
#include "app_prefs.h"
#include "decryption_profile_provider.h"
#include "json_store.h"
#include "saved_systems_model.h"
#include "session_args.h"
#include "test_ui_qt_session_args_add_sites.h"

#include "dsd-neo/core/safe_api.h"

using dsd_qt::SavedSystemsModel;
using dsd_qt::session_args_build;
using dsd_qt::SessionArgPrefs;
using dsd_qt::SessionArgsBuilder;
using dsd_qt::SessionArgsError;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

const int kSid = 4321;
const char* const kSecret = "0A1B2C3D4E";

/* A decryption profile for P25 that forces its key: the start passes -4 for it. */
class Profiles : public dsd_qt::DecryptionProfileProvider {
  public:
    QVariantMap
    configuration(const QString& uid, QString* error, dsd_library::LiveProfile* /*live*/) const override {
        if (error != nullptr) {
            error->clear();
        }
        if (uid == QLatin1String("profile-p25")) {
            return {{"decryptionProtocol", "p25"}, {"decryptionForce", 1}};
        }
        if (error != nullptr) {
            *error = QStringLiteral("missing");
        }
        return {};
    }
};

void
empty(SavedSystemsModel& model) {
    while (model.count() > 0 && model.remove(0)) {}
}

/* The lead row of a P25 site group on an RTL-SDR by serial, with every field a new site copies set. */
QVariantMap
lead_system() {
    return {{"name", QStringLiteral("Metro — North")},
            {"sourceType", "usb"},
            {"rtlSerial", "00000101"},
            {"freqMhz", "851.0125"},
            {"decodeFlag", "-ft"},
            {"trunking", true},
            {"gainDb", 28},
            {"ppm", "3"},
            {"hangtime", "1.5"},
            {"bandwidthKhz", 48},
            {"biasTee", 0},
            {"extraArgs", ""},
            {"rememberTalkgroups", false},
            {"chanCsvPath", "/lists/north chan.csv"},
            {"groupCsvPath", "/lists/metro group.csv"},
            {"keyCsvPath", "/lists/keys.csv"},
            {"keyCsvHex", true},
            {"encForceKey", 1},
            {"p25BandplanCsvPath", "/lists/bandplan.csv"},
            {"srcCsvPath", "/lists/aliases.csv"},
            {"rrSid", kSid},
            {"rrSiteId", 11},
            {"siteName", "North"},
            {"siteLat", 40.1},
            {"siteLon", -90.2},
            {"hasSitePos", true},
            {"place", QVariantMap{{"counties", QVariantList{QVariantMap{{"ctid", 70}}}}}}};
}

/* One site as an import gives it, with keys the model must ignore. */
QVariantMap
site(int id, const QString& name, const QString& flag) {
    return {{"freqMhz", "852.5"},
            {"decodeFlag", flag},
            {"trunking", true},
            {"chanCsvPath", QStringLiteral("/lists/%1 chan.csv").arg(name)},
            {"groupCsvPath", "/lists/metro group.csv"},
            {"rrSid", kSid},
            {"rrSiteId", id},
            {"siteName", name},
            {"siteLat", 40.5},
            {"siteLon", -90.5},
            {"hasSitePos", true},
            {"place", QVariantMap{{"counties", QVariantList{QVariantMap{{"ctid", 71}}}}}},
            // Never taken from a site:
            {"name", "Injected"},
            {"uid", "00000000-0000-4000-8000-000000000001"},
            {"extraArgs", "-fs"},
            {"encKeyValue", "FFFFFFFFFF"},
            {"avoidSite", true},
            {"radioSettings", QVariantMap{{"squelch", "auto+9"}}}};
}

/* The model's start check through @p builder, recording each map it was handed in @p seen. */
void
wire_check(SavedSystemsModel& model, const SessionArgsBuilder& builder, QVariantList* seen = nullptr) {
    model.setSavedRowCheck([&builder, seen](const QVariantMap& system) {
        if (seen != nullptr) {
            seen->append(system);
        }
        return builder.savedRowError(system);
    });
}

QString
argv_text(const QVariantMap& system) {
    SessionArgsError error = SessionArgsError::None;
    return session_args_build(system, SessionArgPrefs(), &error).join(QLatin1Char('\n'));
}

bool
argv_has(const QStringList& args, const char* option, const QString& value) {
    const qsizetype at = args.indexOf(QString::fromLatin1(option));
    return at >= 0 && args.value(at + 1) == value;
}

/* The fields a new row takes from its lead. */
const QStringList&
copied_fields() {
    static const QStringList fields{"sourceType",
                                    "host",
                                    "port",
                                    "filePath",
                                    "rtlSerial",
                                    "airspy",
                                    "gainDb",
                                    "ppm",
                                    "hangtime",
                                    "bandwidthKhz",
                                    "biasTee",
                                    "extraArgs",
                                    "rememberTalkgroups",
                                    "keyCsvPath",
                                    "keyCsvHex",
                                    "encKeyType",
                                    "encForceKey",
                                    "decryptionProfileUid",
                                    "p25BandplanCsvPath",
                                    "srcCsvPath"};
    return fields;
}

/* New row @p added, saved from @p from beside @p lead: what it took from each, and what it never took. */
void
check_copied_row(const QVariantMap& added, const QVariantMap& lead, const QVariantMap& from) {
    for (const QString& field : copied_fields()) {
        expect(qPrintable(QStringLiteral("copy: %1 from the lead").arg(field)),
               added.value(field) == lead.value(field));
    }
    expect("copy: a fresh uid", !added.value("uid").toString().isEmpty() && added.value("uid") != lead.value("uid"));
    expect("copy: never avoid or recency", !added.value("avoidSite").toBool() && added.value("lastHeard") == 0);
    expect("copy: never channels or radio controls",
           added.value("dmrChannels").toList().isEmpty() && added.value("radioSettings").toMap().isEmpty());
    expect("copy: named after the group and its site",
           added.value("name") == QStringLiteral("Metro — ") + from.value("siteName").toString());
    for (const char* field : {"freqMhz", "decodeFlag", "trunking", "chanCsvPath", "groupCsvPath", "rrSid", "rrSiteId",
                              "siteName", "siteLat", "siteLon", "hasSitePos"}) {
        expect(qPrintable(QStringLiteral("copy: %1 from the site").arg(QLatin1String(field))),
               added.value(field).toString() == from.value(field).toString());
    }
    expect("copy: the site's place",
           added.value("place").toMap() == SavedSystemsModel::validPlace(from.value("place")));
}

/* The argv a start of new row @p added builds, from site @p from: the lead's receiver, files and force key, the
   site's maps and decode flag, and none of the lead's radio controls or Tier III channels. */
void
check_copied_argv(const QVariantMap& added, const QVariantMap& from) {
    const QStringList args = argv_text(added).split(QLatin1Char('\n'));
    expect("copy argv: the lead's receiver and tuner",
           args.join(' ').contains(QStringLiteral("rtl:serial=00000101:852.5M:28:3:48")));
    expect("copy argv: the site's channel map", argv_has(args, "-C", from.value("chanCsvPath").toString()));
    expect("copy argv: the group list", argv_has(args, "-G", QStringLiteral("/lists/metro group.csv")));
    expect("copy argv: the key list", argv_has(args, "-K", QStringLiteral("/lists/keys.csv")));
    expect("copy argv: the band plan", argv_has(args, "--p25-bandplan", QStringLiteral("/lists/bandplan.csv")));
    expect("copy argv: the aliases", argv_has(args, "--src-csv", QStringLiteral("/lists/aliases.csv")));
    expect("copy argv: the force key", args.contains("-4"));
    expect("copy argv: the site's decode flag, trunked",
           args.contains(from.value("decodeFlag").toString()) && args.contains("-T"));
    expect("copy argv: no radio controls", !args.contains("-mq") && !args.contains("--squelch"));
    expect("copy argv: no site's extra options or channels",
           !args.contains("-fs") && !args.contains("--dmr-chan-overrides"));
}

/* The lead row of the copy case: radio controls, Tier III channels, recency and avoid of its own, none of which a new
   site takes. */
QString
add_copy_lead(SavedSystemsModel& model) {
    expect("copy: the lead is added", model.add(lead_system()));
    const QString leadUid = model.get(0).value("uid").toString();
    expect("copy: the lead's radio controls",
           model.updateRadioSettings(leadUid, {{"squelch", "auto+6"}, {"modulation", "1"}}));
    expect("copy: the lead's Tier III channels",
           model.update(0, {{"dmrChannels", QVariantList{QVariantMap{{"lpcn", 5}, {"hz", 451000000}}}}}));
    model.touch(0);
    expect("copy: the lead avoided", model.setAvoidSite(0, true));
    const QStringList leadArgs = argv_text(model.get(0)).split(QLatin1Char('\n'));
    expect("copy: the lead's own start passes its radio controls",
           leadArgs.contains("-mq") && argv_has(leadArgs, "--squelch", QStringLiteral("auto+6")));
    expect("copy: the lead keeps its site", model.get(0).value("rrSiteId").toInt() == 11);
    return leadUid;
}

/* What every new row takes from the lead, as saved and in its argv, and what it never takes. */
void
test_copied_fields() {
    SavedSystemsModel model;
    empty(model);
    SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&model);
    wire_check(model, builder);
    const QString leadUid = add_copy_lead(model);
    const QVariantMap lead = model.get(0);
    const QVariantList sites{site(12, "South", "-ft"), site(13, "East", "-f1")};
    const QVariantMap result = model.addSitesLike(leadUid, model.groupKey(0), model.receiverIdentity(0), sites);
    expect("copy: added", result.value("ok").toBool() && result.value("first").toInt() == 1
                              && result.value("count").toInt() == 2 && model.count() == 3);
    for (int row = 1; row <= 2; ++row) {
        check_copied_row(model.get(row), lead, sites.at(row - 1).toMap());
        check_copied_argv(model.get(row), sites.at(row - 1).toMap());
        expect("copy: on the lead's card", model.groupKey(row) == model.groupKey(0));
    }
    expect("copy: remember talkgroups as the lead (no start option)",
           !model.get(1).value("rememberTalkgroups").toBool() && !lead.value("rememberTalkgroups").toBool());
    expect("copy: the group has three sites", model.siblingRows(0).size() == 3 && model.siteCount(2) == 3);
    expect("copy: no key on rows of a keyless lead",
           model.keyValueForUid(model.get(1).value("uid").toString()).isEmpty());
    empty(model);
}

/* A lead holding a private key passes it to the new rows inside C++; nothing returned to QML carries it. */
void
test_private_key_lead() {
    SavedSystemsModel model;
    empty(model);
    SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&model);
    QVariantList seen;
    wire_check(model, builder, &seen);
    QVariantMap keyed = lead_system();
    keyed.remove("keyCsvPath");
    keyed.insert("encKeyType", "rc4");
    keyed.insert("encKeyValue", QString::fromLatin1(kSecret));
    expect("key: the lead is added", model.add(keyed));
    const QString leadUid = model.get(0).value("uid").toString();
    const QVariantMap result =
        model.addSitesLike(leadUid, model.groupKey(0), model.receiverIdentity(0), {site(12, "South", "-ft")});
    expect("key: added", result.value("ok").toBool() && model.count() == 2);
    const QString uid = model.get(1).value("uid").toString();
    expect("key: the new row holds the lead's key",
           model.keyValueForUid(uid) == QString::fromLatin1(kSecret) && model.get(1).value("encKeyType") == "rc4");
    expect("key: the check judged the row with its key",
           seen.size() == 1 && seen.at(0).toMap().value("encKeyValue") == QString::fromLatin1(kSecret));
    expect("key: neither the result nor the row's map carries it",
           !QJsonDocument::fromVariant(result).toJson().contains(kSecret)
               && !QJsonDocument::fromVariant(model.get(1)).toJson().contains(kSecret));
    QVariantMap started = model.get(1);
    started.insert("encKeyValue", model.keyValueForUid(uid));
    SessionArgsError error = SessionArgsError::None;
    const QStringList args = session_args_build(started, SessionArgPrefs(), &error);
    expect("key: its start passes the key", error == SessionArgsError::None && argv_has(args, "-1", kSecret));
    expect("key: a site's own key value is never taken",
           !QJsonDocument::fromVariant(args).toJson().contains("FFFFFFFFFF"));

    // The wizard's batch check takes a retained key from the row it names.
    QVariantMap draft = model.get(1);
    draft.remove("uid");
    expect("key: a keyless draft of a typed key is refused", !builder.savedRowError(draft).isEmpty());
    expect("key: with its key source it would start", builder.savedRowError(draft, leadUid).isEmpty());
    empty(model);
}

/* A lead with a decryption profile: the new rows name it, and a site whose decode flag the profile does not fit is
   refused, with nothing saved. */
void
test_profile_lead() {
    SavedSystemsModel model;
    empty(model);
    Profiles profiles;
    SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&model);
    builder.setDecryptionProfiles(&profiles);
    wire_check(model, builder);
    QVariantMap profiled = lead_system();
    profiled.remove("keyCsvPath");
    profiled.insert("decryptionProfileUid", "profile-p25");
    expect("profile: the lead is added", model.add(profiled));
    const QString leadUid = model.get(0).value("uid").toString();
    const QString key = model.groupKey(0);
    const QString receiver = model.receiverIdentity(0);
    QVariantMap refused =
        model.addSitesLike(leadUid, key, receiver, {site(12, "South", "-ft"), site(14, "Harbor", "-fs")});
    expect("profile: a DMR site under a P25 profile is refused",
           !refused.value("ok").toBool() && refused.value("error") == "start-refused"
               && refused.value("site") == "Harbor" && refused.value("message").toString().startsWith("Harbor"));
    expect("profile: the refusal names the protocol mismatch, not a key type to choose",
           refused.value("message").toString().contains(
               "The decryption profile is for another protocol. Choose a profile for this system's protocol.")
               && !refused.value("message").toString().contains("Choose one encryption key type."));
    expect("profile: and nothing is saved", model.count() == 1);
    const QVariantMap result = model.addSitesLike(leadUid, key, receiver, {site(12, "South", "-ft")});
    expect("profile: a P25 site is added", result.value("ok").toBool() && model.count() == 2
                                               && model.get(1).value("decryptionProfileUid") == "profile-p25");
    QVariantMap resolved = model.get(1);
    resolved.insert("decryptionProtocol", "p25");
    resolved.insert("decryptionForce", 1);
    expect("profile: its start forces the profile's key", argv_text(resolved).split('\n').contains("-4"));
    empty(model);
}

/* The lead gone, regrouped or moved to another receiver, and site ids that do not belong. */
void
test_refusals() {
    SavedSystemsModel model;
    empty(model);
    SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&model);
    wire_check(model, builder);
    expect("refuse: the lead is added", model.add(lead_system()));
    // A site of the system on another receiver is a site of this card.
    QVariantMap elsewhere = lead_system();
    elsewhere.insert("sourceType", "rtltcp");
    elsewhere.insert("host", "10.0.2.2");
    elsewhere.insert("port", 1234);
    elsewhere.insert("rrSiteId", 12);
    expect("refuse: a site on another receiver", model.add(elsewhere));
    const QString leadUid = model.get(0).value("uid").toString();
    const QString key = model.groupKey(0);
    const QString receiver = model.receiverIdentity(0);
    const auto error = [&](const QVariantList& sites) {
        return model.addSitesLike(leadUid, key, receiver, sites).value("error").toString();
    };
    QVariantMap foreign = site(15, "Far", "-ft");
    foreign.insert("rrSid", kSid + 1);
    expect("refuse: no sites", error({}) == "invalid-site");
    expect("refuse: a zero id", error({site(0, "Zero", "-ft")}) == "invalid-site");
    expect("refuse: a negative id", error({site(-3, "Below", "-ft")}) == "invalid-site");
    expect("refuse: a repeated id", error({site(15, "One", "-ft"), site(15, "Two", "-ft")}) == "invalid-site");
    expect("refuse: another system's site", error({site(16, "Near", "-ft"), foreign}) == "invalid-site");
    expect("refuse: no map", error({QStringLiteral("site")}) == "invalid-site");
    const QVariantMap saved =
        model.addSitesLike(leadUid, key, receiver, {site(16, "Near", "-ft"), site(11, "North", "-ft")});
    expect("refuse: a site already in the group, named",
           saved.value("error") == "already-saved" && saved.value("site") == "North"
               && saved.value("message") == QStringLiteral("North is already saved on this card."));
    expect("refuse: nothing saved", model.count() == 2);
    const QVariantMap other = model.addSitesLike(leadUid, key, receiver, {site(12, "South", "-ft")});
    expect("refuse: a site saved on the card on another receiver is already saved",
           other.value("error") == "already-saved" && other.value("site") == "South" && model.count() == 2);
    expect("refuse: a stale group key",
           model.addSitesLike(leadUid, key + "x", receiver, {site(17, "West", "-ft")}).value("error")
               == "lead-changed");
    expect("refuse: a stale receiver",
           model.addSitesLike(leadUid, key, receiver + "x", {site(17, "West", "-ft")}).value("error")
               == "lead-changed");
    expect("refuse: the lead moved to another dongle", model.update(0, {{"rtlSerial", "00000202"}}));
    expect("refuse: on the same card", model.groupKey(0) == key && model.receiverIdentity(0) != receiver);
    expect("refuse: a lead on another receiver than the one read is refused",
           model.addSitesLike(leadUid, key, receiver, {site(17, "West", "-ft")}).value("error") == "lead-changed"
               && model.count() == 2);
    expect("refuse: read again, its receiver adds",
           model.addSitesLike(leadUid, key, model.receiverIdentity(0), {site(17, "West", "-ft")}).value("ok").toBool()
               && model.get(2).value("rtlSerial") == "00000202" && model.count() == 3);
    expect("refuse: the lead removed", model.remove(0));
    const QVariantMap gone = model.addSitesLike(leadUid, key, receiver, {site(18, "Bay", "-ft")});
    expect("refuse: a removed lead is refused",
           gone.value("error") == "lead-changed" && !gone.value("message").toString().isEmpty() && model.count() == 2);
    empty(model);
}

/* A row the start check refuses saves nothing, nor does a model with no check, nor a failed save. */
void
test_nothing_saved() {
    SavedSystemsModel model;
    empty(model);
    SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&model);
    QVariantMap audio = lead_system();
    audio.insert("sourceType", "udp");
    audio.insert("port", 7355);
    audio.insert("decodeFlag", "-fs");
    audio.remove("keyCsvPath");
    expect("none: an audio lead is added", model.add(audio));
    const QString leadUid = model.get(0).value("uid").toString();
    const QString key = model.groupKey(0);
    const QString receiver = model.receiverIdentity(0);
    const QVariantMap unchecked = model.addSitesLike(leadUid, key, receiver, {site(12, "South", "-fs")});
    expect("none: without a start check nothing is added",
           unchecked.value("error") == "start-refused" && model.count() == 1);
    wire_check(model, builder);
    const QVariantMap tetra =
        model.addSitesLike(leadUid, key, receiver, {site(12, "South", "-fs"), site(13, "East", "-fT")});
    expect("none: a TETRA site on audio is refused, named, with the start's reason",
           tetra.value("error") == "start-refused" && tetra.value("site") == "East"
               && tetra.value("message").toString().contains(
                   dsd_qt::session_args_error_text(SessionArgsError::TetraNeedsIq)));
    expect("none: and nothing is saved", model.count() == 1);

    const QString store = dsd_qt::json_store_path(QStringLiteral("saved_systems.json"));
    expect("none: store blocked", QFile::rename(store, store + ".saved") && QDir().mkpath(store));
    const QVariantMap failed = model.addSitesLike(leadUid, key, receiver, {site(12, "South", "-fs")});
    expect("none: a failed save says so", failed.value("error") == "not-saved" && model.count() == 1);
    expect("none: store unblocked", QDir().rmdir(store) && QFile::rename(store + ".saved", store));
    {
        SavedSystemsModel reloaded;
        expect("none: nothing reached the disk", reloaded.count() == 1);
    }
    expect("none: the retry adds",
           model.addSitesLike(leadUid, key, receiver, {site(12, "South", "-fs")}).value("ok").toBool());
    empty(model);
}

/* The rows keep the lead's receiver whatever the app receiver is, and the lead's extra options, a -f in them included,
   which the start then passes after the site's decode flag. */
void
test_app_receiver_and_extras() {
    dsd_qt::AppPrefs prefs;
    SavedSystemsModel model;
    empty(model);
    SessionArgsBuilder builder(&prefs);
    builder.setSavedSystems(&model);
    wire_check(model, builder);
    expect("receiver: the app receiver is stored",
           prefs.setAppReceiver({{"kind", "rtltcp"}, {"host", "10.0.2.2"}, {"port", 1235}}));
    QVariantMap extras = lead_system();
    extras.insert("extraArgs", "-fs");
    expect("receiver: the lead is added", model.add(extras));
    const QString leadUid = model.get(0).value("uid").toString();
    expect("receiver: added",
           model.addSitesLike(leadUid, model.groupKey(0), model.receiverIdentity(0), {site(12, "South", "-ft")})
               .value("ok")
               .toBool());
    const QVariantMap added = model.get(1);
    expect("receiver: the row keeps the lead's receiver",
           added.value("sourceType") == "usb" && added.value("rtlSerial") == "00000101" && added.value("host") == ""
               && model.groupKey(1) == model.groupKey(0));
    const QStringList args = argv_text(added).split('\n');
    expect("extras: copied, after the site's decode flag",
           added.value("extraArgs") == "-fs" && args.lastIndexOf("-fs") > args.indexOf("-ft"));
    QSettings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
              dsd_qt::AppPrefs::settingsApplication())
        .remove(QStringLiteral("receiver/choice"));
    empty(model);
}

/* The start check, as saved: an audio TETRA row, a symbol file, and a row on another receiver than the app's. */
void
test_saved_row_error() {
    dsd_qt::AppPrefs prefs;
    SessionArgsBuilder builder(&prefs);
    const QVariantMap audio{{"sourceType", "udp"}, {"port", 7355}, {"decodeFlag", "-fT"}};
    expect("check: TETRA on audio is refused",
           builder.savedRowError(audio) == dsd_qt::session_args_error_text(SessionArgsError::TetraNeedsIq));
    const QVariantMap symbols{{"sourceType", "file"}, {"filePath", "/captures/site-a.bin"}, {"decodeFlag", "-fT"}};
    expect("check: TETRA on a symbol file starts", builder.savedRowError(symbols).isEmpty());

    const QVariantMap high{{"sourceType", "airspy"}, {"freqMhz", "1800"}, {"decodeFlag", "-ft"}};
    const QVariantMap low{{"sourceType", "usb"}, {"freqMhz", "10.0"}, {"decodeFlag", "-ft"}};
    expect("check: an Airspy row past its range is refused", !builder.savedRowError(high).isEmpty());
    expect("check: a USB row at 10 MHz starts", builder.savedRowError(low).isEmpty());
    expect("check: an RTL-SDR app receiver", prefs.setAppReceiver({{"kind", "usb"}}));
    expect("check: a start on it would pass the Airspy row", builder.build(high).value("ok").toBool());
    expect("check: as saved, the row is still refused", !builder.savedRowError(high).isEmpty());
    expect("check: an Airspy app receiver", prefs.setAppReceiver({{"kind", "airspy"}, {"airspy", QVariantMap()}}));
    expect("check: a start on it would refuse the USB row", !builder.build(low).value("ok").toBool());
    expect("check: as saved, the USB row starts", builder.savedRowError(low).isEmpty());
    QVariantMap marked = builder.withAppReceiver(low);
    expect("check: a map the app receiver replaced", marked.value("appReceiver").toBool());
    marked.insert("sourceType", "usb");
    marked.remove("airspy");
    expect("check: is read as its own fields", builder.savedRowError(marked).isEmpty());
    QSettings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
              dsd_qt::AppPrefs::settingsApplication())
        .remove(QStringLiteral("receiver/choice"));
}

/* siteGroupKey() and siteGroupTitle(): a row's group and the title its lead gives it. */
void
test_group_key_and_title() {
    SavedSystemsModel model;
    empty(model);
    expect("group: the lead", model.add(lead_system()));
    QVariantMap sibling = lead_system();
    sibling.insert("rrSiteId", 12);
    sibling.insert("siteName", "South");
    sibling.insert("name", QStringLiteral("Other — South"));
    expect("group: a sibling", model.add(sibling));
    expect("group: an ungrouped row", model.add({{"name", "Loose"}, {"sourceType", "usb"}, {"freqMhz", "851.0"}}));
    expect("group: the key", !model.siteGroupKey(0).isEmpty() && model.siteGroupKey(1) == model.groupKey(0));
    expect("group: the lead's title for every site",
           model.siteGroupTitle(0) == "Metro" && model.siteGroupTitle(1) == "Metro");
    expect("group: none for an ungrouped row", model.siteGroupKey(2).isEmpty() && model.siteGroupTitle(2).isEmpty());
    expect("group: none out of range", model.siteGroupKey(3).isEmpty() && model.siteGroupTitle(-1).isEmpty());
    empty(model);
}

} // namespace

int
session_args_add_sites_tests(void) {
    test_copied_fields();
    test_private_key_lead();
    test_profile_lead();
    test_refusals();
    test_nothing_saved();
    test_app_receiver_and_extras();
    test_saved_row_error();
    test_group_key_and_title();
    return g_failures;
}
