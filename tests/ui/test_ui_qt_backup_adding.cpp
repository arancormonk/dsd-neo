// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A backup as the app makes one, staged as a restore stages it, and read for the library (read_backup()). A second one
 * is made after a phone has restored the first: its models have read every record, written it in their own form and made
 * the decryption profiles ready. Nothing in it is new to a library that has the first, and the other way round; one
 * field that was edited is. */

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QJsonDocument>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <cstddef>
#include <dsd-neo/app_control/library_backup.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <map>
#include <memory>
#include <stdio.h>
#include <string>
#include <utility>
#include <vector>
#include "../test_support/qt_library_import.h"
#include "../test_support/qt_test_paths.h"
#include "app_prefs.h"
#include "backup_apply.h"
#include "backup_content.h"
#include "backup_plan.h"
#include "decoder_host.h"
#include "decryption_profiles_model.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "record_table.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "stored_json.h"

namespace {

using dsd_library::Adding;
using dsd_library::AddPlan;
using dsd_library::Store;
using dsd_qt::backup::BackupError;

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

class TestHost : public dsd_qt::DecoderHost {
  public:
    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return QString();
    }

    bool
    start(const QStringList& argv) override {
        (void)argv;
        return false;
    }

    void
    stop() override {}
};

bool
write_file(const QString& path, const QByteArray& contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

QString
example(const char* name) {
    return QStringLiteral(DSD_NEO_TEST_EXAMPLES_DIR "/") + QLatin1String(name);
}

QString
import_path(dsd_qt::ImportedFilesModel& library, const QString& source, const QString& name, const QString& type) {
    const QVariantMap result = dsd_test_import_named_and_wait(library, source, name, type);
    expect("a file is imported", result.value("ok").toBool());
    return result.value("path").toString();
}

/* Three systems, two scan lists and four decryption profiles with most of what each can have, and seven files. */
void
make_library(TestHost& host) {
    dsd_qt::ImportedFilesModel library(&host);
    const QString groups = import_path(library, example("group.csv"), "group.csv", "group");
    const QString keys = import_path(library, example("multi_key_hex.csv"), "keys.csv", "keysHex");
    const QString src = import_path(library, example("src.csv"), "src.csv", "src");
    const QString mapping = import_path(library, example("dmr_tg_key_map.csv"), "map.csv", "dmrTgKeys");
    (void)import_path(library, example("p25_bandplan.csv"), "nobody names it.csv", "p25Bandplan");
    QTemporaryDir source;
    expect("the bundle is written",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(source.filePath("channels.csv"),
                             "channel,frequency_hz,mode,keys_hex_csv\n1,461000000,dmr,keys.csv\n")
               && write_file(source.filePath("tkeys.csv"), "id,value\n01,ABCDEF0123\n")
               && write_file(source.filePath("tmap.csv"),
                             "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,tkeys.csv\n")
               && write_file(source.filePath("targets.csv"),
                             "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                             "one,p25-trunk,851012500,tmap.csv,250,,\n"));
    const QString channels =
        dsd_test_import_and_wait(library, source.filePath("channels.csv"), "chan").value("path").toString();
    const QString targets =
        dsd_test_import_and_wait(library, source.filePath("targets.csv"), "trunkTargets").value("path").toString();
    expect("the bundles are imported", !channels.isEmpty() && !targets.isEmpty());

    dsd_qt::SavedSystemsModel systems;
    expect("systems are added",
           systems.add({{"name", "Trunked"},
                        {"sourceType", "usb"},
                        {"freqMhz", "851.0125"},
                        {"decodeFlag", "-ft"},
                        {"trunking", true},
                        {"chanCsvPath", channels},
                        {"groupCsvPath", groups},
                        {"srcCsvPath", src},
                        {"gainDb", 22},
                        {"bandwidthKhz", 24},
                        {"hangtime", "1.5"},
                        {"biasTee", 1},
                        {"decryptionProfileUid", "csv-keys"},
                        {"rrSid", 7},
                        {"rrSiteId", 9},
                        {"siteName", "Site 9"},
                        {"siteLat", 10.5},
                        {"siteLon", -20.25},
                        {"hasSitePos", true},
                        {"rrSiteFreqsHz", QVariantList{851012500, 851512500}}})
               && systems.add({{"name", "Network"},
                               {"sourceType", "rtltcp"},
                               {"host", "receiver"},
                               {"port", 1234},
                               {"freqMhz", "462.5"},
                               {"decodeFlag", "-fs"},
                               {"encKeyType", "basic"},
                               {"encKeyValue", "12"},
                               {"rememberTalkgroups", false},
                               {"dmrChannels", QVariantList{QVariantMap{{"lpcn", 1}, {"hz", 462500000}}}}})
               && systems.add({{"name", "Replay"}, {"sourceType", "file"}, {"filePath", "/nowhere/capture.wav"}}));
    const QString uid = systems.get(0).value("uid").toString();

    dsd_qt::ScanListsModel scans;
    const QVariantList entries{
        QVariantMap{{"kind", "system"}, {"systemUid", uid}, {"decryptionMode", "none"}},
        QVariantMap{{"kind", "freq"},
                    {"freqMhz", "462.5625"},
                    {"protocol", "dmr"},
                    {"dwellMs", 300},
                    {"decryptionMode", "profile"},
                    {"decryptionProfileUid", "direct"}},
        QVariantMap{{"kind", "freq"}, {"freqMhz", "462.6"}, {"protocol", "nfm"}, {"enabled", false}}};
    expect(
        "scan lists are added",
        scans.add(
            {{"name", "Entries"}, {"groupCsvPath", groups}, {"skipSilent", true}, {"gainDb", 12}, {"entries", entries}})
            && scans.add({{"name", "Targets"}, {"targetSource", "csv"}, {"targetsCsvPath", targets}}));

    dsd_qt::DecryptionProfilesModel profiles;
    const QVariantMap key{{"uid", "k"},
                          {"label", "a"},
                          {"keyId", 17},
                          {"kind", "aes128"},
                          {"material", "00112233445566778899aabbccddeeff"}};
    const std::vector<QVariantMap> drafts = {{{"uid", "csv-keys"},
                                              {"label", "CSV"},
                                              {"protocol", "p25"},
                                              {"mode", "automatic"},
                                              {"keySource", "csv"},
                                              {"legacyCsvPath", keys},
                                              {"legacyCsvHex", true}},
                                             {{"uid", "managed"},
                                              {"label", "Managed"},
                                              {"protocol", "p25"},
                                              {"mode", "automatic"},
                                              {"keys", QVariantList{key}}},
                                             {{"uid", "direct"},
                                              {"label", "Direct"},
                                              {"protocol", "dmr"},
                                              {"mode", "direct"},
                                              {"directType", "basic"},
                                              {"directValue", "17"},
                                              {"force", 1}},
                                             {{"uid", "map"},
                                              {"label", "Map"},
                                              {"protocol", "dmr"},
                                              {"mode", "automatic"},
                                              {"keySource", "csv"},
                                              {"legacyCsvPath", keys},
                                              {"legacyCsvHex", true},
                                              {"mappingCsvPath", mapping}}};
    for (const QVariantMap& draft : drafts) {
        expect("a profile is saved", profiles.saveProfile(draft).value("ok").toBool());
    }
}

/* The archive of what is in the stores now. */
QByteArray
make_backup() {
    const auto built = dsd_qt::backup::backup_build_archive(dsd_qt::backup::backup_take_snapshot(), nullptr);
    expect("a backup is built", built.error == BackupError::None);
    return built.archive;
}

/* @p archive as a restore stages it, read for the library. */
std::shared_ptr<const dsd_library::Backup>
read_staged(const QByteArray& archive, const char* job) {
    const QString root = dsd_qt::json_store_root();
    const auto parsed = dsd_qt::backup::backup_parse_archive(archive, root);
    const QString folder = dsd_qt::backup::staging_dir_for_job(QLatin1String(job));
    QString error;
    expect("the backup is staged",
           parsed.error == BackupError::None
               && dsd_qt::backup::stage_restore(root, parsed, archive, folder, &error, nullptr, nullptr));
    auto out = dsd_library::read_backup(folder.toStdString(), root.toStdString());
    expect("the staged backup is read", out != nullptr);
    return out;
}

/* Has a phone restore @p archive, whose files are there already, and lets each model write what it makes of a record. */
void
use_on_phone(const QByteArray& archive) {
    const auto parsed = dsd_qt::backup::backup_parse_archive(archive, dsd_qt::json_store_root());
    for (auto it = parsed.stores.cbegin(); it != parsed.stores.cend(); ++it) {
        expect("a store is restored",
               write_file(dsd_qt::json_store_path(it.key()), QJsonDocument(it.value()).toJson()));
    }
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel scans;
    dsd_qt::DecryptionProfilesModel profiles; /* makes them ready, and saves that */
    profiles.setReferences(&systems, &scans);
    for (int i = 0; i < systems.count(); ++i) {
        const QVariantMap row = systems.get(i);
        expect("a system is edited and put back", systems.update(i, {{"name", "x"}}) && systems.update(i, row));
    }
    for (int i = 0; i < scans.count(); ++i) {
        const QVariantMap row = scans.get(i);
        expect("a scan list is edited and put back", scans.update(i, {{"name", "x"}}) && scans.update(i, row));
    }
    for (const char* const uid : {"csv-keys", "managed", "direct", "map"}) {
        expect("a profile is saved again",
               profiles.saveProfile({{"uid", uid}, {"label", profiles.get(uid).value("label")}}).value("ok").toBool());
    }
}

/* Says what adding @p backup to @p here would bring, if that is not @p systems, @p lists, @p profiles and @p files. */
void
expect_added(const char* what, const dsd_library::Backup& backup, const dsd_library::Backup& here, std::size_t systems,
             std::size_t lists, std::size_t profiles, std::size_t files) {
    const Adding adding = dsd_library::work_out(backup.holding, here.holding);
    const AddPlan& told = adding.told;
    const bool ok = AddPlan::added(told.systems) == systems && AddPlan::added(told.scan_lists) == lists
                    && AddPlan::added(told.profiles) == profiles && AddPlan::added(told.files) == files;
    expect(what, ok);
    if (!ok) {
        DSD_FPRINTF(stderr, "  %zu systems, %zu lists, %zu profiles, %zu files\n", AddPlan::added(told.systems),
                    AddPlan::added(told.scan_lists), AddPlan::added(told.profiles), AddPlan::added(told.files));
    }
}

} // namespace

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-backup-adding-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    QDir().mkpath(dsd_qt::json_store_root());

    TestHost host;
    make_library(host);
    expect("settings are saved", dsd_qt::AppPrefs::replacePortable(
                                     {{"tuner/gainDb", 12}, {"radio/squelch", "auto+10"}, {"ui/appearance", "dark"}}));
    const QByteArray first = make_backup();
    const auto before = read_staged(first, "first");
    use_on_phone(first);
    const auto after = read_staged(make_backup(), "second");
    if (before && after) {
        expect("everything is in the backup",
               before->holding.of(Store::Systems).size() == 3 && before->holding.of(Store::ScanLists).size() == 2
                   && before->holding.of(Store::Profiles).size() == 4 && before->holding.imports.size() == 7);
        /* Those that the programs share, and no other, in the window's table and in the library's. */
        const dsd_library::Fields wanted = {{u"radio/squelch", dsd_library::text_json(u"auto+10")},
                                            {u"tuner/gainDb", dsd_library::whole_json(12)}};
        expect("a replacement has the settings", before->settings == wanted);
        for (const QString& key : dsd_qt::AppPrefs::portableKeys()) {
            const bool known = find_row(dsd_library::settings_table(), key.toStdU16String()) != nullptr;
            expect(qPrintable("the library knows what is shared: " + key),
                   known == dsd_qt::AppPrefs::sharedKeys().contains(key));
        }
        expect_added("a phone's backup brings nothing new", *after, *before, 0, 0, 0, 0);
        expect_added("and has all of the first one", *before, *after, 0, 0, 0, 0);
        expect_added("to nothing it brings everything", *after, dsd_library::Backup(), 3, 2, 4, 7);
    }
    /* A key: the profile, and the scan list that uses it. */
    dsd_qt::DecryptionProfilesModel profiles;
    expect("a key is changed", profiles.saveProfile({{"uid", "direct"}, {"directValue", "18"}}).value("ok").toBool());
    const auto changed = read_staged(make_backup(), "third");
    if (before && changed) {
        expect_added("a changed key is another version", *changed, *before, 0, 1, 1, 0); /* its files are free here */
    }
    if (g_failures == 0) {
        DSD_FPRINTF(stderr, "all backup adding tests passed\n");
    }
    return g_failures == 0 ? 0 : 1;
}
