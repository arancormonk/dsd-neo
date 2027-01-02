// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests: the configuration backup archive (issue #580) - the typed path table, the snapshot, the export's
 * sanitizing, sealing with NFC passphrases, the restore-side validation and rebase of an untrusted archive - plus
 * DecoderHost's base document copies and json_store_root(). The stores come from the real models. Registered only
 * when the Qt frontend is enabled (DSD_ENABLE_QT_UI). */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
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
#include <QMetaType>
#include <QObject>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QUrl>
#include <QUuid>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtEndian>
#include <QtGlobal>
#include <atomic>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/signal_search.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/crypto/backup_seal.h>
#include <dsd-neo/runtime/git_ver.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/signal_search.h>
#include <functional>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <qanystringview.h>
#include <qsystemdetection.h>
#include <stdio.h>
#include <string>
#include <utility>
#include <vector>
#include "../test_support/qt_library_import.h"
#include "../test_support/qt_test_paths.h"
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "app_prefs.h"
#include "app_receiver.h"
#include "backup_apply_fs.h"
#include "backup_archive.h"
#include "backup_archive_rules.h"
#include "decode_mode_flag.h"
#include "decoder_host.h"
#include "decryption_profiles_model.h"
#include "document_import_transport.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "library_terminal.h"
#include "qt_fs_fixtures.h"
#include "qt_ui.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "signal_search_model.h"

namespace {

using dsd_qt::backup::BackupError;

int g_failures = 0;

/** The isolated data root's name starts with this, as main() sets the application name. */
constexpr char kRootMarker[] = "dsd-neo-backup-archive-";
// Issue #924 (gate r3 R21): the app receiver, as AppPrefs stores it (one compact JSON object).
constexpr char kReceiverChoice[] = R"({"airspy":{"bias_tee":"1","serial":"3A2B4C5D6E7F8091"},"kind":"airspy"})";

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

void
expect(const QString& what, bool ok) {
    expect(qUtf8Printable(what), ok);
}

/**
 * Whether this test may remove @p path: a clean absolute path equal to the isolated data root (unless
 * @p strictlyBelow) or below it, the root itself clean, absolute, not "/" and named for this test. Anything else, an
 * empty path (the working directory) above all, is refused and counted as a failure.
 */
bool
removable(const QString& path, bool strictlyBelow) {
    const QString base = dsd_qt::json_store_root();
    const bool baseOk = base.size() > 1 && QDir::isAbsolutePath(base) && QDir::cleanPath(base) == base
                        && base.contains(QLatin1String(kRootMarker));
    const bool pathOk = !path.isEmpty() && QDir::isAbsolutePath(path) && QDir::cleanPath(path) == path
                        && ((!strictlyBelow && path == base) || path.startsWith(base + QLatin1Char('/')));
    if (!(baseOk && pathOk)) {
        DSD_FPRINTF(stderr, "FAIL: only the isolated data root is removed: '%s'\n", qUtf8Printable(path));
        g_failures++;
    }
    return baseOk && pathOk;
}

/** The one way this test removes a directory tree (see removable()). */
void
remove_tree(const QString& path) {
    if (removable(path, false)) {
        QDir(path).removeRecursively();
    }
}

/** The one way this test removes a single file or symlink, never followed, strictly below the isolated root. */
void
remove_file(const QString& path) {
    if (removable(path, true)) {
        QFile::remove(path);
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
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

QByteArray
read_file(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QString
example(const char* name) {
    return QStringLiteral(DSD_NEO_TEST_EXAMPLES_DIR "/") + QLatin1String(name);
}

QString
sha256_hex(const QByteArray& bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

dsd_backup_kdf_params
test_kdf() {
    // The cheapest parameters a sealed backup may carry, so the suite stays quick.
    dsd_backup_kdf_params kdf{};
    kdf.log2_n = 14;
    kdf.r = 8;
    kdf.p = 1;
    return kdf;
}

/** Library paths and identities the real models produced. */
struct Fixture {
    QString groups, keys, bandplan, src, mapping, chan, chanRoot, targets, targetsRoot, updated, updatedRoot;
    QString systemUid, replayUid;
    QString pinned; // issue #801: listen/pinned as stored
};

QString
import_path(dsd_qt::ImportedFilesModel& library, const QString& source, const QString& name, const QString& type) {
    const QVariantMap result = dsd_test_import_named_and_wait(library, source, name, type);
    expect("fixture import succeeds", result.value("ok").toBool());
    return result.value("path").toString();
}

void
import_bundles(dsd_qt::ImportedFilesModel& library, Fixture& f) {
    QTemporaryDir source;
    expect("write channel bundle fixture",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(source.filePath("map.csv"), "tg_dec,keyid_hex\n123,02\n")
               && write_file(source.filePath("channels.csv"),
                             "channel,frequency_hz,mode,keys_hex_csv,options\n1,461000000,dmr,keys.csv,"
                             "--dmr-tg-key-csv 'map.csv'\n"));
    QVariantMap result = dsd_test_import_and_wait(library, source.filePath("channels.csv"), "chan");
    expect("channel bundle imports", result.value("ok").toBool());
    f.chan = result.value("path").toString();
    f.chanRoot = library.get(library.rowForPath(f.chan)).value("bundleRoot").toString();

    expect("write target bundle fixture",
           write_file(source.filePath("tkeys.csv"), "id,value\n01,ABCDEF0123\n")
               && write_file(source.filePath("tmap.csv"),
                             "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,tkeys.csv\n")
               && write_file(source.filePath("targets.csv"),
                             "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                             "one,p25-trunk,851012500,tmap.csv,250,,\n"));
    result = dsd_test_import_and_wait(library, source.filePath("targets.csv"), "trunkTargets");
    expect("target bundle imports", result.value("ok").toBool());
    f.targets = result.value("path").toString();
    f.targetsRoot = library.get(library.rowForPath(f.targets)).value("bundleRoot").toString();

    // A plain channel map later updated with companions keeps its file in imports/, beside its new bundle.
    expect("write plain channel map",
           write_file(source.filePath("plain.csv"), "channel,frequency_hz,mode\n1,461000000,dmr\n"));
    result = dsd_test_import_and_wait(library, source.filePath("plain.csv"), "chan");
    const int row = library.rowForPath(result.value("path").toString());
    result = dsd_test_import_and_wait(library, source.filePath("channels.csv"), "chan",
                                      library.get(row).value("path").toString());
    expect("plain channel map updated with companions", result.value("ok").toBool());
    f.updated = result.value("path").toString();
    f.updatedRoot = library.get(row).value("bundleRoot").toString();
    expect("updated map stays beside its bundle", !f.updatedRoot.isEmpty() && !f.updated.startsWith(f.updatedRoot + '/')
                                                      && f.updated.startsWith(dsd_qt::json_store_path("imports/")));
}

/* A directory where store @p name goes fails every save to it, whatever the permissions the test runs with. */
bool
block_store(const char* name) {
    const QString path = dsd_qt::json_store_path(QLatin1String(name));
    return QFile::rename(path, path + ".held") && QDir().mkdir(path);
}

bool
unblock_store(const char* name) {
    const QString path = dsd_qt::json_store_path(QLatin1String(name));
    return QDir().rmdir(path) && QFile::rename(path + ".held", path);
}

/* Issue #801: the library saves its index without a file that is gone before the startup cleanup clears what names
 * it, so a clear whose save fails is not in the next launch's pruned list. The next launch still clears it: every
 * library path whose file is gone is. A missing file outside the library is the user's own and stays named. */
void
test_startup_clears_missing_library_paths_twice() {
    const QStringList stores{"imported_files.json", "saved_systems.json", "scan_lists.json"};
    QMap<QString, QJsonArray> before;
    for (const QString& store : stores) {
        before.insert(store, dsd_qt::json_store_load_array(store));
    }
    const QString gone = dsd_qt::ImportedFilesModel::libraryRoot() + "/gone.csv";
    const QString kept = dsd_qt::ImportedFilesModel::libraryRoot() + "/kept.csv";
    const QString outside = dsd_qt::json_store_path("elsewhere/mine.csv");
    expect("write a library file", write_file(kept, "TG,Mode,Name\n1,D,Dispatch\n"));
    {
        dsd_qt::SavedSystemsModel systems;
        dsd_qt::ScanListsModel scans;
        expect("systems name the files",
               systems.add({{"name", "Gone"}, {"sourceType", "usb"}, {"groupCsvPath", gone}, {"srcCsvPath", kept}})
                   && systems.add({{"name", "Outside"}, {"sourceType", "usb"}, {"groupCsvPath", outside}}));
        expect("lists name the gone file",
               scans.add({{"name", "Fallback"}, {"groupCsvPath", gone}, {"srcCsvPath", kept}})
                   && scans.add({{"name", "Targets"}, {"targetSource", "csv"}, {"targetsCsvPath", gone}}));
    }
    expect(
        "the index names both library files",
        dsd_qt::json_store_save_array(
            "imported_files.json", QJsonArray{QJsonObject{{"name", "gone.csv"}, {"path", gone}, {"type", "group"}},
                                              QJsonObject{{"name", "kept.csv"}, {"path", kept}, {"type", "group"}}}));
    const auto first = [](const dsd_qt::SavedSystemsModel& systems) { return systems.get(systems.count() - 2); };
    const auto list = [](const dsd_qt::ScanListsModel& scans) { return scans.get(scans.count() - 1); };
    const auto fallback = [](const dsd_qt::ScanListsModel& scans) { return scans.get(scans.count() - 2); };
    {
        TestHost host;
        dsd_qt::ImportedFilesModel library(&host);
        dsd_qt::SavedSystemsModel systems;
        dsd_qt::ScanListsModel scans;
        expect("launch 1: stores blocked", block_store("saved_systems.json") && block_store("scan_lists.json"));
        dsd_qt::prune_missing_csv_paths(&library, &systems, &scans);
        expect("launch 1: the unsaved clears change nothing", first(systems).value("groupCsvPath") == gone
                                                                  && list(scans).value("targetsCsvPath") == gone
                                                                  && fallback(scans).value("groupCsvPath") == gone);
        expect("launch 1: stores unblocked", unblock_store("saved_systems.json") && unblock_store("scan_lists.json"));
    }
    expect("the index no longer names the gone file",
           !QJsonDocument(dsd_qt::json_store_load_array("imported_files.json")).toJson().contains("gone.csv"));
    {
        TestHost host;
        dsd_qt::ImportedFilesModel library(&host);
        dsd_qt::SavedSystemsModel systems;
        dsd_qt::ScanListsModel scans;
        dsd_qt::prune_missing_csv_paths(&library, &systems, &scans);
        expect("launch 2: the system's gone file is cleared", first(systems).value("groupCsvPath") == "");
        expect("launch 2: the list's gone file is cleared",
               list(scans).value("targetsCsvPath") == "" && list(scans).value("isDraft").toBool());
        expect("launch 2: the gone fallback file is cleared, and the list is no draft",
               fallback(scans).value("groupCsvPath") == "" && !fallback(scans).value("isDraft").toBool());
    }
    {
        const dsd_qt::SavedSystemsModel systems;
        const dsd_qt::ScanListsModel scans;
        expect("the clears are saved",
               first(systems).value("groupCsvPath") == "" && list(scans).value("targetsCsvPath") == "");
        expect("a library file that exists stays named",
               first(systems).value("srcCsvPath") == kept && fallback(scans).value("srcCsvPath") == kept);
        expect("the fallback clear is saved", fallback(scans).value("groupCsvPath") == "");
        expect("a missing file outside the library stays named",
               systems.get(systems.count() - 1).value("groupCsvPath") == outside);
    }
    remove_file(kept);
    for (const QString& store : stores) {
        expect("store restored", dsd_qt::json_store_save_array(store, before.value(store)));
    }
}

/* Issue #903 (B2): the launch that prunes a gone file knows whose it was. Each site that names a user's file as its
 * group list (an exported list, a list the user picked, an export a backup restore renamed) lets go of the file and
 * keeps its ids and avoid; a RadioReference file the library prunes still clears its site's provenance. */
void
test_startup_prune_keeps_a_user_file_site() {
    const QStringList stores{"imported_files.json", "saved_systems.json", "scan_lists.json"};
    QMap<QString, QJsonArray> before;
    for (const QString& store : stores) {
        before.insert(store, dsd_qt::json_store_load_array(store));
    }
    const QString root = dsd_qt::ImportedFilesModel::libraryRoot();
    // The site ids 3, 4 and 5 name these user files; 6 names the RadioReference one.
    const QStringList userFiles{root + "/talkgroups-00000000-0000-4000-8000-000000000903.csv", root + "/dispatch.csv",
                                root + "/talkgroups-00000000-0000-4000-8000-000000000904 (1).csv"};
    const QString generated = root + "/Metro group.csv";
    const auto site = [](int id, const QString& groupCsv) {
        return QVariantMap{{"name", "Metro"},     {"sourceType", "usb"}, {"freqMhz", "851.0125"},
                           {"decodeFlag", "-ft"}, {"rrSid", 12},         {"rrSiteId", id},
                           {"siteName", "North"}, {"avoidSite", true},   {"groupCsvPath", groupCsv}};
    };
    const auto kept = [](const QVariantMap& row, int id) {
        return row.value("rrSid").toInt() == 12 && row.value("rrSiteId").toInt() == id
               && row.value("avoidSite").toBool() && row.value("siteName") == "North";
    };
    QJsonArray index;
    {
        dsd_qt::SavedSystemsModel systems;
        for (int i = 0; i < userFiles.size(); ++i) {
            expect("user prune: a site names the user's file", systems.add(site(3 + i, userFiles.at(i))));
            index.append(QJsonObject{
                {"name", QFileInfo(userFiles.at(i)).fileName()}, {"path", userFiles.at(i)}, {"type", "group"}});
        }
        expect("user prune: a site names the RadioReference file", systems.add(site(6, generated)));
    }
    index.append(QJsonObject{{"name", "Metro group.csv"},
                             {"path", generated},
                             {"type", "group"},
                             {"origin", "radioreference"},
                             {"rrSid", 12}});
    expect("user prune: the index names every file", dsd_qt::json_store_save_array("imported_files.json", index));
    {
        TestHost host;
        dsd_qt::ImportedFilesModel library(&host);
        dsd_qt::SavedSystemsModel systems;
        dsd_qt::ScanListsModel scans;
        dsd_qt::prune_missing_csv_paths(&library, &systems, &scans);
        // The site naming file @p i of userFiles (the RadioReference one at userFiles.size()).
        const auto row = [&](int i) {
            return systems.get(systems.count() - static_cast<int>(userFiles.size()) - 1 + i);
        };
        for (int i = 0; i < userFiles.size(); ++i) {
            const QString name = QFileInfo(userFiles.at(i)).fileName();
            expect(qPrintable("user prune: lets go of " + name), row(i).value("groupCsvPath") == "");
            expect(qPrintable("user prune: keeps the site that named " + name), kept(row(i), 3 + i));
        }
        const QVariantMap cleared = row(static_cast<int>(userFiles.size()));
        expect("user prune: a pruned RadioReference file still ends its site",
               cleared.value("groupCsvPath") == "" && cleared.value("rrSid").toInt() == 0
                   && !cleared.value("avoidSite").toBool());
    }
    expect("user prune: the index lets every file go", dsd_qt::json_store_load_array("imported_files.json").isEmpty());
    for (const QString& store : stores) {
        expect("store restored", dsd_qt::json_store_save_array(store, before.value(store)));
    }
}

#ifndef _WIN32
/* Issue #828: a library file in a folder that cannot be searched is not known to be gone, so the startup cleanup
 * leaves every reference to it. Only a confirmed absence clears one. */
void
test_startup_keeps_paths_it_cannot_check() {
    if (geteuid() == 0) {
        DSD_FPRINTF(stderr, "note: running as root, the unsearchable-folder cleanup case is skipped\n");
        return;
    }
    const QStringList stores{"imported_files.json", "saved_systems.json", "scan_lists.json"};
    QMap<QString, QJsonArray> before;
    for (const QString& store : stores) {
        before.insert(store, dsd_qt::json_store_load_array(store));
    }
    const QString folder = dsd_qt::ImportedFilesModel::libraryRoot() + "/locked";
    const QString hidden = folder + "/hidden.csv";
    expect("write the hidden file", QDir().mkpath(folder) && write_file(hidden, "TG,Mode,Name\n1,D,Dispatch\n"));
    {
        dsd_qt::SavedSystemsModel systems;
        dsd_qt::ScanListsModel scans;
        expect("a system names it", systems.add({{"name", "Hidden"}, {"sourceType", "usb"}, {"groupCsvPath", hidden}}));
        expect("a list names it", scans.add({{"name", "Hidden"}, {"groupCsvPath", hidden}}));
    }
    expect("the index names it",
           dsd_qt::json_store_save_array(
               "imported_files.json",
               QJsonArray{QJsonObject{{"name", "hidden.csv"}, {"path", hidden}, {"type", "group"}}}));
    expect("the folder is locked", chmod(QFile::encodeName(folder).constData(), 0000) == 0);
    {
        TestHost host;
        dsd_qt::ImportedFilesModel library(&host);
        dsd_qt::SavedSystemsModel systems;
        dsd_qt::ScanListsModel scans;
        dsd_qt::prune_missing_csv_paths(&library, &systems, &scans);
        expect("the library keeps its row", library.rowCount() == 1);
        expect("the system still names it", systems.get(systems.count() - 1).value("groupCsvPath") == hidden);
        expect("the list still names it", scans.get(scans.count() - 1).value("groupCsvPath") == hidden);
    }
    expect("the folder is unlocked", chmod(QFile::encodeName(folder).constData(), 0700) == 0);
    remove_file(hidden);
    expect("the folder is removed", QDir().rmdir(folder));
    for (const QString& store : stores) {
        expect("store restored", dsd_qt::json_store_save_array(store, before.value(store)));
    }
}
#endif

/* Issue #801: the startup cleanup that takes a pinned system's row out of its RadioReference group (a library file the
 * row names is gone) moves the pin to the group's lead, as an edit out of the group does. That needs the pins built
 * before the cleanup runs, while they can still see the row's group. */
void
test_startup_cleanup_moves_a_system_pin_to_its_group() {
    const QStringList stores{"saved_systems.json", "scan_lists.json"};
    QMap<QString, QJsonArray> before;
    for (const QString& store : stores) {
        before.insert(store, dsd_qt::json_store_load_array(store));
    }
    const QString gone = dsd_qt::ImportedFilesModel::libraryRoot() + "/county-north.csv";
    QString north;
    QString south;
    {
        dsd_qt::SavedSystemsModel systems;
        const auto site = [&systems](const QString& name, int siteId, const QString& groupCsv) {
            expect("add a County site", systems.add({{"name", "County"},
                                                     {"freqMhz", QStringLiteral("851.%1").arg(siteId)},
                                                     {"rrSid", 7801},
                                                     {"rrSiteId", siteId},
                                                     {"siteName", name},
                                                     {"groupCsvPath", groupCsv}}));
            return systems.get(systems.count() - 1).value("uid").toString();
        };
        north = site("North", 1, gone);
        south = site("South", 2, QString());
        site("East", 3, QString());
    }
    dsd_qt::AppPrefs prefs;
    prefs.setPinned({QVariantMap{{"kind", "system"}, {"uid", north}}});
    {
        TestHost host;
        QObject owner;
        dsd_qt::ImportedFilesModel library(&host);
        dsd_qt::SavedSystemsModel systems;
        dsd_qt::ScanListsModel scans;
        expect("the startup cleanup builds the pins",
               dsd_qt::load_listen_pins(&prefs, &library, &systems, &scans, &owner) != nullptr);
        expect("the cleanup takes North out of its group",
               systems.get(systems.rowForUid(north)).value("groupCsvPath") == ""
                   && systems.siblingRows(systems.rowForUid(north)).isEmpty());
        const QVariantList pinned = prefs.pinned();
        expect("the system pin moves to the group's lead",
               pinned.size() == 1 && pinned.first().toMap().value("uid").toString() == south);
    }
    prefs.setPinned({});
    for (const QString& store : stores) {
        expect("store restored", dsd_qt::json_store_save_array(store, before.value(store)));
    }
}

/** Systems, scan lists, the library, profiles, ranges, avoids and settings, all through the production models. */
Fixture
populate(TestHost& host) {
    Fixture f;
    dsd_qt::ImportedFilesModel library(&host);
    f.groups = import_path(library, example("group.csv"), "group.csv", "group");
    f.keys = import_path(library, example("multi_key_hex.csv"), "keys.csv", "keysHex");
    f.bandplan = import_path(library, example("p25_bandplan.csv"), "bandplan.csv", "p25Bandplan");
    f.src = import_path(library, example("src.csv"), "src.csv", "src");
    f.mapping = import_path(library, example("dmr_tg_key_map.csv"), "map.csv", "dmrTgKeys");
    import_bundles(library, f);

    dsd_qt::SavedSystemsModel systems;
    expect("add trunked system", systems.add({{"name", "Metro"},
                                              {"sourceType", "usb"},
                                              {"freqMhz", "851.0125"},
                                              {"decodeFlag", "-ft"},
                                              {"trunking", true},
                                              {"chanCsvPath", f.chan},
                                              {"groupCsvPath", f.groups},
                                              {"keyCsvPath", f.keys},
                                              {"keyCsvHex", true},
                                              {"p25BandplanCsvPath", f.bandplan},
                                              {"srcCsvPath", f.src},
                                              {"extraArgs", "-Z"}}));
    expect("add replay system", systems.add({{"name", "Replay"},
                                             {"sourceType", "file"},
                                             {"filePath", dsd_qt::json_store_path("recordings/capture.wav")}}));
    f.systemUid = systems.get(0).value("uid").toString();
    f.replayUid = systems.get(1).value("uid").toString();

    dsd_qt::ScanListsModel scans;
    const QVariantList entries{QVariantMap{{"kind", "system"}, {"systemUid", f.systemUid}},
                               QVariantMap{{"kind", "freq"}, {"freqMhz", "462.5625"}, {"protocol", "nfm"}}};
    expect("add scan list",
           scans.add({{"name", "Patrol"}, {"groupCsvPath", f.groups}, {"srcCsvPath", f.src}, {"entries", entries}}));
    expect("add target scan list",
           scans.add({{"name", "Targets"}, {"targetSource", "csv"}, {"targetsCsvPath", f.targets}}));

    dsd_qt::DecryptionProfilesModel profiles;
    profiles.setReferences(&systems, &scans);
    QVariantMap saved = profiles.saveProfile({{"uid", "csv-keys"},
                                              {"label", "CSV keys"},
                                              {"protocol", "p25"},
                                              {"mode", "automatic"},
                                              {"keySource", "csv"},
                                              {"legacyCsvPath", f.keys},
                                              {"legacyCsvHex", true}});
    expect("save CSV profile", saved.value("ok").toBool());
    saved = profiles.saveProfile({{"uid", "dmr-map"},
                                  {"label", "DMR map"},
                                  {"protocol", "dmr"},
                                  {"mode", "automatic"},
                                  {"keySource", "csv"},
                                  {"legacyCsvPath", f.keys},
                                  {"legacyCsvHex", true},
                                  {"mappingCsvPath", f.mapping}});
    expect("save mapped profile", saved.value("ok").toBool());

    dsd_qt::SignalSearchModel search(&host, nullptr);
    QVariantMap range = search.defaultRange();
    range.insert("name", "Marine");
    expect("save search range", search.saveRange(-1, range).isEmpty());
    expect("avoid 156800000", dsd_app_signal_search_permanent_avoid(156800000U) >= DSD_APP_SEARCH_AVOID_ADDED);
    expect("avoid 162550000", dsd_app_signal_search_permanent_avoid(162550000U) >= DSD_APP_SEARCH_AVOID_ADDED);

    // Issue #801: shortcuts pinned to Listen name a system and a list by the UIDs a restore keeps.
    const QJsonArray pins{QJsonObject{{"kind", "system"}, {"uid", f.systemUid}},
                          QJsonObject{{"kind", "scan"}, {"uid", scans.get(0).value("uid").toString()}},
                          QJsonObject{{"kind", "search"}, {"uid", ""}}};
    f.pinned = QString::fromUtf8(QJsonDocument(pins).toJson(QJsonDocument::Compact));
    expect("write portable settings", dsd_qt::AppPrefs::replacePortable({{"decode/extraArgs", "-Z"},
                                                                         {"listen/pinned", f.pinned},
                                                                         {"rr/username", "scanner"},
                                                                         {"tuner/gainDb", "30"},
                                                                         {"explore/sourceType", "airspy"},
                                                                         {"search/sourceType", "rtltcp"},
                                                                         {"search/host", "10.0.2.2"},
                                                                         {"search/port", 1235},
                                                                         {"search/historyRows", 20000},
                                                                         {"search/historyDays", 30},
                                                                         {"receiver/choice", kReceiverChoice}}));
    // Issue #646: the Listen tab this device last showed, which stays on it.
    dsd_qt::AppPrefs().setListenSection("explore");
    dsd_qt::AppPrefs().setSystemsSort("nearest");
    // Issue #901: compact view, which stays on the device too.
    dsd_qt::AppPrefs().setCompactView(true);
    return f;
}

/** The archive split into its manifest and file bytes, so a case can forge one detail and reassemble it. */
struct Parts {
    QJsonObject manifest;
    QList<QByteArray> files;
};

Parts
split(const QByteArray& archive) {
    Parts parts;
    const quint32 length = qFromBigEndian<quint32>(archive.constData() + 4);
    parts.manifest = QJsonDocument::fromJson(archive.mid(8, static_cast<qsizetype>(length))).object();
    qsizetype offset = 8 + static_cast<qsizetype>(length);
    for (const auto& value : parts.manifest.value("files").toArray()) {
        const qsizetype size = static_cast<qsizetype>(value.toObject().value("size").toInteger());
        parts.files.append(archive.mid(offset, size));
        offset += size;
    }
    return parts;
}

QByteArray
assemble(const QJsonObject& manifest, const QList<QByteArray>& files) {
    const QByteArray json = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
    QByteArray out("DNBA");
    char length[4];
    qToBigEndian<quint32>(static_cast<quint32>(json.size()), length);
    out.append(length, 4);
    out.append(json);
    for (const auto& file : files) {
        out.append(file);
    }
    return out;
}

QByteArray
assemble(const Parts& parts) {
    return assemble(parts.manifest, parts.files);
}

/**
 * @p archive as a system whose data root is @p root wrote it before exports wrote one neutral root: @p root is its
 * source root, and every path below the old source root lies below @p rowsRoot (@p root when empty) instead.
 */
QByteArray
from_root(const QByteArray& archive, const QString& root, const QString& rowsRoot = QString()) {
    Parts parts = split(archive);
    const QString prefix = parts.manifest.value("sourceRoots").toArray().at(0).toString() + '/';
    const QString rows = (rowsRoot.isEmpty() ? root : rowsRoot) + '/';
    QJsonObject stores = parts.manifest.value("stores").toObject();
    for (const QString& store : stores.keys()) {
        const auto moved = [&](const dsd_qt::backup::TypedPathValue& v) {
            return v.value.startsWith(prefix) ? rows + v.value.mid(prefix.size()) : v.value;
        };
        stores.insert(store, dsd_qt::backup::map_typed_path_values(store, stores.value(store).toArray(), moved));
    }
    parts.manifest.insert("stores", stores);
    parts.manifest.insert("sourceRoots", QJsonArray{root});
    return assemble(parts);
}

void
add_file(Parts& parts, const QString& path, const QByteArray& bytes = QByteArray()) {
    QJsonArray files = parts.manifest.value("files").toArray();
    files.append(QJsonObject{{"path", path}, {"size", bytes.size()}, {"sha256", sha256_hex(bytes)}});
    parts.manifest.insert("files", files);
    parts.files.append(bytes);
}

void
with_store(Parts& parts, const char* store, const std::function<void(QJsonArray&)>& edit) {
    QJsonObject stores = parts.manifest.value("stores").toObject();
    QJsonArray rows = stores.value(QLatin1String(store)).toArray();
    edit(rows);
    stores.insert(QLatin1String(store), rows);
    parts.manifest.insert("stores", stores);
}

void
with_row(Parts& parts, const char* store, int row, const std::function<void(QJsonObject&)>& edit) {
    with_store(parts, store, [&](QJsonArray& rows) {
        QJsonObject object = rows.at(row).toObject();
        edit(object);
        rows.replace(row, object);
    });
}

int
row_where(const QJsonArray& rows, const char* key, const QString& value) {
    for (int i = 0; i < rows.size(); ++i) {
        if (rows.at(i).toObject().value(QLatin1String(key)).toString() == value) {
            return i;
        }
    }
    return -1;
}

QString
all_stores_json(const QMap<QString, QJsonArray>& stores) {
    QByteArray text;
    for (auto it = stores.cbegin(); it != stores.cend(); ++it) {
        text += QJsonDocument(it.value()).toJson(QJsonDocument::Compact);
    }
    return QString::fromUtf8(text);
}

dsd_qt::backup::BuildResult
build(const dsd_qt::backup::Snapshot& snapshot) {
    auto result = dsd_qt::backup::backup_build_archive(snapshot, nullptr);
    if (result.error != BackupError::None) {
        DSD_FPRINTF(stderr, "build failed: %s\n", qUtf8Printable(result.detail));
    }
    return result;
}

void
refuse(const char* what, const QByteArray& archive, BackupError expected, const char* area) {
    const auto parsed = dsd_qt::backup::backup_parse_archive(archive, dsd_qt::json_store_root());
    const bool ok =
        parsed.error == expected && parsed.detail.startsWith(QLatin1String(area)) && parsed.stores.isEmpty();
    if (!ok) {
        DSD_FPRINTF(stderr, "  %s: got %s \"%s\"\n", what,
                    qUtf8Printable(dsd_qt::backup::backup_error_name(parsed.error)), qUtf8Printable(parsed.detail));
    }
    expect(what, ok);
}

void
test_json_store_root() {
    const QString root = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    expect("json_store_root is the app data directory", dsd_qt::json_store_root() == root);
    expect("json_store_path builds on the root", dsd_qt::json_store_path("x/y.json") == root + "/x/y.json");
}

void
test_typed_path_table() {
    using dsd_qt::backup::PathKind;
    const QMap<QString, PathKind> want{{"saved_systems.json/chanCsvPath", PathKind::File},
                                       {"saved_systems.json/groupCsvPath", PathKind::File},
                                       {"saved_systems.json/keyCsvPath", PathKind::File},
                                       {"saved_systems.json/p25BandplanCsvPath", PathKind::File},
                                       {"saved_systems.json/srcCsvPath", PathKind::File},
                                       {"saved_systems.json/filePath", PathKind::Recording},
                                       {"scan_lists.json/groupCsvPath", PathKind::File},
                                       {"scan_lists.json/srcCsvPath", PathKind::File},
                                       {"scan_lists.json/targetsCsvPath", PathKind::File},
                                       {"imported_files.json/path", PathKind::File},
                                       {"imported_files.json/bundleRoot", PathKind::BundleRoot},
                                       {"decryption_profiles.json/legacyCsvPath", PathKind::File},
                                       {"decryption_profiles.json/mappingCsvPath", PathKind::File},
                                       {"decryption_profiles.json/vendorCsvPath", PathKind::File}};
    QMap<QString, PathKind> got;
    for (const auto& field : dsd_qt::backup::typed_path_fields()) {
        got.insert(QLatin1String(field.store) + '/' + QLatin1String(field.field), field.kind);
    }
    expect("typed path table is exactly the documented fields", got == want);
    expect("five stores in manifest order",
           dsd_qt::backup::backup_store_names()
               == QStringList({"saved_systems.json", "scan_lists.json", "imported_files.json",
                               "decryption_profiles.json", "signal-search-ranges.json"}));

    const QJsonArray rows{QJsonObject{{"name", "a"}, {"chanCsvPath", "/r/imports/a.csv"}, {"filePath", ""}},
                          QJsonValue(7), QJsonObject{{"groupCsvPath", 5}, {"keyCsvPath", "/r/imports/k.csv"}}};
    const auto values = dsd_qt::backup::typed_path_values("saved_systems.json", rows);
    expect("typed values skip empty, non-string and non-object entries",
           values.size() == 2 && values.at(0).row == 0 && QLatin1String(values.at(0).field.field) == "chanCsvPath"
               && values.at(1).row == 2 && values.at(1).value == "/r/imports/k.csv");
    const QJsonArray mapped = dsd_qt::backup::map_typed_path_values(
        "saved_systems.json", rows, [](const dsd_qt::backup::TypedPathValue& v) { return v.value.toUpper(); });
    expect("map rewrites typed values only", mapped.at(0).toObject().value("chanCsvPath") == "/R/IMPORTS/A.CSV"
                                                 && mapped.at(0).toObject().value("name") == "a"
                                                 && mapped.at(1) == QJsonValue(7)
                                                 && mapped.at(2).toObject().value("groupCsvPath") == 5
                                                 && mapped.at(2).toObject().value("keyCsvPath") == "/R/IMPORTS/K.CSV");
    expect("ranges have no typed paths",
           dsd_qt::backup::typed_path_values("signal-search-ranges.json", QJsonArray{QJsonObject{{"name", "/x"}}})
               .isEmpty());
}

QMap<QString, QJsonArray>
expected_after_export(const dsd_qt::backup::Snapshot& snapshot) {
    QMap<QString, QJsonArray> stores = snapshot.stores;
    QJsonArray profiles;
    for (const auto& value : stores.value("decryption_profiles.json")) {
        QJsonObject row = value.toObject();
        row.remove("compiled");
        row.remove("runtimeRef");
        row.remove("pastRuntimeRefs");
        profiles.append(row);
    }
    stores.insert("decryption_profiles.json", profiles);
    QJsonArray systems;
    for (const auto& value : stores.value("saved_systems.json")) {
        QJsonObject row = value.toObject();
        row.insert("filePath", "");
        systems.append(row);
    }
    stores.insert("saved_systems.json", systems);
    return stores;
}

void
check_round_trip_files(const dsd_qt::backup::ParseResult& parsed, const QByteArray& archive, const Fixture& f) {
    const QString root = dsd_qt::json_store_root();
    QSet<QString> paths;
    bool identical = !parsed.files.isEmpty();
    for (const auto& file : parsed.files) {
        paths.insert(root + '/' + file.path);
        const QByteArray bytes = archive.mid(file.offset, file.size);
        identical = identical && bytes == read_file(root + '/' + file.path) && sha256_hex(bytes) == file.sha256;
    }
    expect("carried file bytes are identical", identical);
    for (const QString& path : {f.groups, f.keys, f.bandplan, f.src, f.mapping, f.chan, f.targets, f.updated}) {
        expect("every library file is carried", paths.contains(path));
    }
    for (const QString& bundle : {f.chanRoot, f.targetsRoot, f.updatedRoot}) {
        QDirIterator it(bundle, QDir::Files, QDirIterator::Subdirectories);
        int seen = 0;
        while (it.hasNext()) {
            seen++;
            expect("every bundle file is carried", paths.contains(it.next()));
        }
        expect("bundles hold companions", seen >= 2);
    }
}

void
test_round_trip(const Fixture& f) {
    const auto snapshot = dsd_qt::backup::backup_take_snapshot();
    expect("snapshot root", snapshot.root == dsd_qt::json_store_root());
    expect("snapshot canonical root", snapshot.canonicalRoot == QFileInfo(snapshot.root).canonicalFilePath());
    expect("snapshot holds the five stores", snapshot.stores.keys().size() == 5);
    expect("snapshot portable settings", snapshot.prefs.value("rr/username").toString() == "scanner"
                                             && !snapshot.prefs.contains("ui/onboardingDone"));
    /* #1160: a saved RadioReference password is no setting, and no rr/ key may come to carry one. */
    expect("the RadioReference settings carried are the username and the key",
           dsd_qt::AppPrefs::portableKeys().filter(QStringLiteral("rr/"))
               == QStringList({QStringLiteral("rr/username"), QStringLiteral("rr/appKey")}));
    expect("the Listen tab stays on the device",
           dsd_qt::AppPrefs().listenSection() == "explore" && !snapshot.prefs.contains("listen/section"));
    expect("the saved-systems sort stays on the device",
           dsd_qt::AppPrefs().systemsSort() == "nearest" && !snapshot.prefs.contains("listen/systemsSort"));
    expect("compact view stays on the device",
           dsd_qt::AppPrefs().compactView() && !snapshot.prefs.contains("ui/compactView"));
    expect("snapshot avoids come from the in-memory list", snapshot.avoids == QList<quint32>({156800000U, 162550000U}));
    expect("snapshot app tag and time",
           snapshot.app == QString::fromUtf8(GIT_TAG) && snapshot.createdAt > 1700000000LL);

    const auto built = build(snapshot);
    expect("build succeeds", built.error == BackupError::None && built.archive.startsWith("DNBA"));
    const auto& s = built.summary;
    expect("export summary counts", s.systems == 2 && s.scanLists == 2 && s.libraryFiles == 8 && s.profiles == 2
                                        && s.ranges == 2 && s.avoids == 2);
    expect("export summary recordings and extra options",
           s.recordingsToChoose == 1 && s.systemsWithExtraArgs == 1 && s.appExtraArgs);
    expect("nothing left out of a clean export", s.notIncluded.isEmpty());

    int status = 0;
    const QByteArray sealed =
        dsd_qt::backup::backup_seal(built.archive, QStringLiteral("correct horse battery"), test_kdf(), &status);
    expect("seal succeeds", status == DSD_BACKUP_OK && sealed.startsWith("DSDNEOBK"));
    const QByteArray opened = dsd_qt::backup::backup_open(sealed, QStringLiteral("correct horse battery"), &status);
    expect("open returns the archive", status == DSD_BACKUP_OK && opened == built.archive);
    const QByteArray wrong = dsd_qt::backup::backup_open(sealed, QStringLiteral("correct horse batterY"), &status);
    expect("wrong passphrase is refused", wrong.isEmpty() && status == DSD_BACKUP_ERR_AUTH);

    const auto parsed = dsd_qt::backup::backup_parse_archive(opened, snapshot.root);
    expect("parse succeeds", parsed.error == BackupError::None);
    if (parsed.error != BackupError::None) {
        DSD_FPRINTF(stderr, "  parse: %s\n", qUtf8Printable(parsed.detail));
    }
    const auto want = expected_after_export(snapshot);
    for (const QString& store : dsd_qt::backup::backup_store_names()) {
        expect(qPrintable("store equal after rebase: " + store), parsed.stores.value(store) == want.value(store));
    }
    expect("profiles keep their definitions",
           parsed.stores.value("decryption_profiles.json").at(0).toObject().value("legacyCsvPath") == f.keys);
    expect("prefs equal", parsed.prefs == snapshot.prefs);
    expect("the remembered radios travel with the backup",
           parsed.prefs.value("explore/sourceType").toString() == "airspy"
               && parsed.prefs.value("search/sourceType").toString() == "rtltcp"
               && parsed.prefs.value("search/host").toString() == "10.0.2.2"
               && parsed.prefs.value("search/port").toInt() == 1235);
    expect("the detection history limits travel with the backup",
           parsed.prefs.value("search/historyRows").toInt() == 20000
               && parsed.prefs.value("search/historyDays").toInt() == 30);
    // Issue #924: the app receiver travels with the backup, its Airspy settings as the JSON text they were stored as.
    expect("the app receiver travels with the backup as the one text it is stored as",
           parsed.prefs.value("receiver/choice").toString() == QLatin1String(kReceiverChoice));
    expect("the pinned shortcuts travel with the backup",
           snapshot.prefs.value("listen/pinned").toString() == f.pinned
               && parsed.prefs.value("listen/pinned").toString() == f.pinned);
    expect("avoids equal", parsed.avoids == snapshot.avoids);
    check_round_trip_files(parsed, opened, f);
    const auto& p = parsed.summary;
    expect("restore summary counts", p.systems == 2 && p.scanLists == 2 && p.libraryFiles == 8 && p.profiles == 2
                                         && p.ranges == 2 && p.avoids == 2 && p.recordingsToChoose == 1
                                         && p.systemsWithExtraArgs == 1 && p.appExtraArgs);
    expect("restore summary origin", p.createdAt == snapshot.createdAt && p.app == snapshot.app);
    const QVariantMap map = dsd_qt::backup::summary_to_map(p);
    expect("summary map", map.value("systems").toInt() == 2 && map.value("appExtraArgs").toBool()
                              && map.value("app").toString() == snapshot.app && map.contains("notIncluded"));
}

/* Issue #803: a saved TETRA system, as a RadioReference import saves one - -fT, trunking, the system and site it came
 * from, its place, and no files of its own (TETRA needs no channel map, and an import may list no talkgroups) -
 * survives a backup and its restore unchanged, and counts as no extra options. The row is removed again so the later
 * cases see the fixture's two systems. */
void
test_saved_tetra_system_round_trip() {
    const QVariantMap tetra_place{
        {"states", QVariantList{QVariantMap{{"stid", 1001}, {"name", "Auckland"}}}},
        {"counties", QVariantList{QVariantMap{{"ctid", 4101}, {"stid", 1001}, {"name", "Auckland City"}}}},
        {"candidateStates", QVariantList{1001}}};
    dsd_qt::SavedSystemsModel systems;
    const int row = systems.rowCount();
    expect("add a saved TETRA system", systems.add({{"name", "Kordia KorKor"},
                                                    {"sourceType", "usb"},
                                                    {"freqMhz", "425.1375"},
                                                    {"decodeFlag", "-fT"},
                                                    {"trunking", true},
                                                    {"rrSid", 10880},
                                                    {"rrSiteId", 81234},
                                                    {"siteName", "Auckland"},
                                                    {"place", tetra_place}}));
    const QString uid = systems.get(row).value("uid").toString();

    const auto snapshot = dsd_qt::backup::backup_take_snapshot();
    const auto built = build(snapshot);
    expect("tetra backup: builds", built.error == BackupError::None);
    expect("tetra backup: counted, with no extra options",
           built.summary.systems == 3 && built.summary.systemsWithExtraArgs == 1);
    int status = 0;
    const QByteArray sealed =
        dsd_qt::backup::backup_seal(built.archive, QStringLiteral("kordia tetra"), test_kdf(), &status);
    expect("tetra backup: seals", status == DSD_BACKUP_OK && !sealed.isEmpty());
    const QByteArray opened = dsd_qt::backup::backup_open(sealed, QStringLiteral("kordia tetra"), &status);
    const auto parsed = dsd_qt::backup::backup_parse_archive(opened, snapshot.root);
    expect("tetra backup: the restore accepts it", status == DSD_BACKUP_OK && parsed.error == BackupError::None);

    const QJsonArray exported = expected_after_export(snapshot).value("saved_systems.json");
    const QJsonArray restoredRows = parsed.stores.value("saved_systems.json");
    const int exportedAt = row_where(exported, "uid", uid);
    const int restoredAt = row_where(restoredRows, "uid", uid);
    expect("tetra backup: the system is restored", exportedAt >= 0 && restoredAt >= 0);
    const QJsonObject restored = restoredRows.at(restoredAt).toObject();
    expect("tetra backup: the restored row is the saved one", restored == exported.at(exportedAt).toObject());
    expect("tetra backup: it still decodes TETRA and follows calls",
           restored.value("decodeFlag").toString() == "-fT" && restored.value("trunking").toBool());
    expect("tetra backup: it still names the RadioReference system and site",
           restored.value("rrSid").toInt() == 10880 && restored.value("rrSiteId").toInt() == 81234
               && restored.value("siteName").toString() == "Auckland");
    expect("tetra backup: it keeps its place",
           dsd_qt::SavedSystemsModel::validPlace(restored.value("place").toObject().toVariantMap()) == tetra_place);
    expect("tetra backup: it gained no files",
           restored.value("chanCsvPath").toString().isEmpty() && restored.value("groupCsvPath").toString().isEmpty());
    expect("tetra backup: restore summary counts it with no extra options",
           parsed.summary.systems == 3 && parsed.summary.systemsWithExtraArgs == 1);

    expect("tetra backup: the fixture is back to two systems", systems.remove(row) && systems.rowCount() == row);
}

void
test_foreign_root() {
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    // The production editor writes vendorCsvPath only for a vertex profile, whose CSV this suite does not carry;
    // give one row a library file there so every typed field takes part in the scan below.
    QJsonArray profiles = snapshot.stores.value("decryption_profiles.json");
    QJsonObject first = profiles.at(0).toObject();
    first.insert("vendorCsvPath", first.value("legacyCsvPath"));
    profiles.replace(0, first);
    snapshot.stores.insert("decryption_profiles.json", profiles);

    const auto built = build(snapshot);
    const QString target = QStringLiteral("/restore/elsewhere/files");
    const auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, target);
    expect("foreign root parses", parsed.error == BackupError::None);
    QSet<QString> seen;
    bool rebased = true;
    for (auto it = parsed.stores.cbegin(); it != parsed.stores.cend(); ++it) {
        for (const auto& value : dsd_qt::backup::typed_path_values(it.key(), it.value())) {
            seen.insert(it.key() + '/' + QLatin1String(value.field.field));
            rebased = rebased && value.value.startsWith(target + "/imports/");
        }
    }
    expect("every typed value is rebased onto the target", rebased);
    int fields = 0;
    for (const auto& field : dsd_qt::backup::typed_path_fields()) {
        if (field.kind != dsd_qt::backup::PathKind::Recording) {
            fields++;
            expect(qPrintable(QStringLiteral("typed field exercised: %1/%2").arg(field.store, field.field)),
                   seen.contains(QLatin1String(field.store) + '/' + QLatin1String(field.field)));
        }
    }
    expect("all thirteen non-recording fields are exercised", fields == 13);
    const QString text = all_stores_json(parsed.stores);
    expect("no store names the source root", !text.contains(snapshot.root) && !text.contains(snapshot.canonicalRoot));
}

/* A backup made on one system restores on every other: the data root it names is judged and stripped as the text it is,
 * whatever system reads it. A Windows root counts whatever the case of its letters, as Windows itself takes it. */
void
test_source_roots_of_other_systems(const QByteArray& archive) {
    const QString target = QStringLiteral("/restore/elsewhere/files");
    const auto want = dsd_qt::backup::backup_parse_archive(archive, target);
    expect("source roots: the archive itself parses", want.error == BackupError::None && !want.files.isEmpty());

    const QString windows = QStringLiteral("C:/Users/a/AppData/Roaming/dsd-neo/DSD-neo");
    const QString share = QStringLiteral("//server/profiles/a/AppData/Roaming/dsd-neo/DSD-neo");
    const QString home = QStringLiteral("/home/a/.local/share/dsd-neo/DSD-neo");
    const QList<QPair<QString, QString>> accepted{
        {windows, windows},
        {windows, "c:/users/A/appdata/roaming/dsd-neo/dsd-neo"},
        {"d:/x", "D:/x"},
        {share, share},
        {share, "//SERVER/Profiles/A/AppData/Roaming/dsd-neo/DSD-neo"},
        {home, home},
        {"/data/user/0/app/files", "/data/user/0/app/files"},
    };
    for (const auto& roots : accepted) {
        const auto parsed = dsd_qt::backup::backup_parse_archive(from_root(archive, roots.first, roots.second), target);
        expect(QStringLiteral("source root %1 with rows below %2: accepted").arg(roots.first, roots.second),
               parsed.error == BackupError::None && parsed.files.size() == want.files.size());
        expect(QStringLiteral("source root %1 with rows below %2: rebased").arg(roots.first, roots.second),
               !want.stores.isEmpty() && parsed.stores == want.stores);
    }

    // A root that is a link was written with its real path. Letters as they are written count first, for a folder on
    // Windows can tell them apart: here the second root lies below the first in other letters.
    Parts linked = split(from_root(archive, "C:/d/App"));
    linked.manifest.insert("sourceRoots", QJsonArray{"C:/d/App", "C:/d/app/imports"});
    const auto both = dsd_qt::backup::backup_parse_archive(assemble(linked), target);
    expect("source roots: the root as it is written goes before one in other letters",
           both.error == BackupError::None && both.stores == want.stores);

    // The case of a name tells two folders apart everywhere else, and a folder's name is never cut short.
    const char* outside = "typed:";
    refuse("a Linux root in other letters is another folder", from_root(archive, home, home.toUpper()),
           BackupError::Damaged, outside);
    refuse("a folder that starts like the Windows root", from_root(archive, windows, windows + "-old"),
           BackupError::Damaged, outside);
    refuse("another drive", from_root(archive, windows, "D" + windows.mid(1)), BackupError::Damaged, outside);

    for (const char* root :
         {"",       "x",         "C:",        "C:/",         "C:x",         "C:x/y",       "C:/x/",         "C://x",
          "C:/./x", "C:/x/../y", "C:/../x",   "C:/x/..",     "C:\\x",       "C:/x\\y",     "C:/x\ny",       "CC:/x",
          "1:/x",   "x/C:/y",    "/",         "//",          "/x/",         "/x//y",       "/x/./y",        "/x/../y",
          "/..",    "//server",  "//server/", "///server/x", "//server//x", "//server/x/", "//server/../x", "/x\ty"}) {
        refuse(qPrintable(QStringLiteral("source root \"%1\"").arg(QLatin1String(root))),
               from_root(archive, QLatin1String(root)), BackupError::Damaged, "manifest: malformed source roots");
    }
}

/** Whether a version from before the neutral root takes @p root: its validSourceRoot() condition, kept as it was. */
bool
older_reader_takes(const QString& root) {
    return QDir::isAbsolutePath(root) && QDir::cleanPath(root) == root && !root.endsWith(QLatin1Char('/'))
           && !dsd_qt::backup::detail::unsafe_text(root);
}

/* The export names no folder of this computer: its paths lie below one neutral root, which every older version takes
 * on every system (a Windows root is one such a version refuses elsewhere). */
void
test_export_writes_a_neutral_root() {
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    const QString dataRoot = snapshot.root;
    for (const QString& root : {dataRoot, QStringLiteral("/data/alias")}) {
        snapshot.root = root; // the second as a data root reached through a link: its real path is another
        const auto built = build(snapshot);
        expect("neutral root: the export passes its own check", built.error == BackupError::None);
        const Parts parts = split(built.archive);
        const QJsonArray roots = parts.manifest.value("sourceRoots").toArray();
        expect("neutral root: it is the only source root", roots == QJsonArray{"/dsd-neo"});
        expect("neutral root: an older version takes it",
               !roots.isEmpty() && older_reader_takes(roots.at(0).toString()));
        for (const QString& folder : {root, dataRoot, snapshot.canonicalRoot}) {
            expect("neutral root: the backup names no folder of this computer",
                   !built.archive.contains(folder.toUtf8()));
        }
        int values = 0, below = 0;
        const QJsonObject stores = parts.manifest.value("stores").toObject();
        for (const QString& store : stores.keys()) {
            for (const auto& value : dsd_qt::backup::typed_path_values(store, stores.value(store).toArray())) {
                values++;
                below += value.value.startsWith("/dsd-neo/imports/") ? 1 : 0;
            }
        }
        expect("neutral root: every path lies below it", values > 10 && below == values);
    }
#ifndef _WIN32
    expect("an older version refuses a Windows root here", !older_reader_takes("C:/Users/a/AppData/Roaming/dsd-neo"));
#endif
}

/* The stores that test_old_lists_keep_their_bytes() backs up. */
QMap<QString, QJsonArray>
fixed_stores(const QString& imports) {
    const auto id = [](int n) { return QStringLiteral("0a0b0c0d-0000-4000-8000-%1").arg(n, 12, 10, QLatin1Char('0')); };
    return {
        {"saved_systems.json", QJsonArray{QJsonObject{{"uid", id(1)},
                                                      {"name", "Site A"},
                                                      {"sourceType", "usb"},
                                                      {"freqMhz", "451.0125"},
                                                      {"decodeFlag", "-ft"},
                                                      {"chanCsvPath", imports + "/bundles/b1/map.csv"},
                                                      {"groupCsvPath", imports + "/groups.csv"},
                                                      {"srcCsvPath", imports + "/gone.csv"},
                                                      {"addedBy", "terminal"},
                                                      {"extraArgs", "-Z"}},
                                          QJsonObject{{"uid", id(2)},
                                                      {"name", "Replay"},
                                                      {"sourceType", "file"},
                                                      {"filePath", imports + "/capture.wav"}}}},
        {"scan_lists.json", QJsonArray{QJsonObject{{"uid", id(3)},
                                                   {"name", "Patrol"},
                                                   {"groupCsvPath", imports + "/own.csv"},
                                                   {"entries", QJsonArray{QJsonObject{{"uid", id(4)}}}}}}},
        {"imported_files.json",
         QJsonArray{
             QJsonObject{{"name", "map"},
                         {"path", imports + "/bundles/b1/map.csv"},
                         {"type", "chan"},
                         {"bundleRoot", imports + "/bundles/b1"}},
             QJsonObject{{"name", "dotted"},
                         {"path", imports + "/bundles/b.2/map.csv"},
                         {"type", "chan"},
                         {"bundleRoot", imports + "/bundles/b.2"}},
             QJsonObject{{"name", "groups"}, {"path", imports + "/groups.csv"}, {"type", "group"}, {"accepted", 1}},
             QJsonObject{{"name", "newer"}, {"path", imports + "/own.csv"}, {"type", "somethingNew"}},
             QJsonObject{{"name", "gone"}, {"path", imports + "/gone.csv"}, {"type", "src"}}}},
        {"decryption_profiles.json", QJsonArray{QJsonObject{{"uid", "p1"},
                                                            {"label", "Keys"},
                                                            {"legacyCsvPath", imports + "/groups.csv"},
                                                            {"compiled", QJsonObject{{"decryptionLegacy", true}}},
                                                            {"runtimeRef", "r1"}}}},
        {"signal-search-ranges.json", QJsonArray{}},
    };
}

/* What a program on its own lists backs up is the same to the last byte as it was before a backup could come from the
 * library: the digest is that of the archive which the code of then makes of the same lists. Android has only these. */
void
test_old_lists_keep_their_bytes() {
    const QStringList names = dsd_qt::backup::backup_store_names();
    QMap<QString, QJsonArray> before;
    for (const QString& store : names) {
        before.insert(store, dsd_qt::json_store_read(store).array);
    }
    const QVariantMap settings = dsd_qt::AppPrefs::readPortable();
    const QString imports = dsd_qt::json_store_path("imports");
    const QString map = imports + "/bundles/b1/map.csv";
    const QString dotted = imports + "/bundles/b.2/map.csv";
    const QMap<QString, QByteArray> files{
        // One file that the map reaches and one that it does not: more would be in the order the folder lists them.
        {map, "channel,frequency_hz,mode\n1,461000000,dmr\n"},
        {imports + "/bundles/b1/notes.csv.rr", "a companion of any name\n"},
        {dotted, "channel,frequency_hz,mode\n1,461000000,dmr\n"},
        {imports + "/groups.csv", "DEC,Mode,Name,Tag\n1,A,x,y\n"},
        {imports + "/own.csv", "DEC,Mode,Name,Tag\n2,A,x,y\n"},
    };
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        expect("old lists: a file is written", write_file(it.key(), it.value()));
    }
    const QMap<QString, QJsonArray> stores = fixed_stores(imports);
    for (const QString& store : names) {
        expect("old lists: a store is written", dsd_qt::json_store_save_array(store, stores.value(store)));
    }
    expect("old lists: the settings are written",
           dsd_qt::AppPrefs::replacePortable({{"decode/extraArgs", "-Z"},
                                              {"tuner/gainDb", 30},
                                              {"decode/hangtimeSec", 2.5},
                                              {"rr/username", "one,two"},
                                              {"receiver/choice", kReceiverChoice}}));

    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    snapshot.app = QStringLiteral("test");
    snapshot.createdAt = 1700000000;
    const auto built = build(snapshot);
    expect("old lists: the backup builds", built.error == BackupError::None);
    const QString digest = sha256_hex(built.archive);
    const bool same = digest == QLatin1String("3ede6d437523dfee30c653d76d0debe5b2182bd95eb0366916e84ced5ced63f0");
    if (!same) {
        DSD_FPRINTF(stderr, "  the archive has the digest %s:\n%s\n", qUtf8Printable(digest),
                    built.archive.mid(8).constData());
    }
    expect("old lists: the archive has the bytes it always had", same);

    for (const QString& store : names) {
        expect("old lists: store restored", dsd_qt::json_store_save_array(store, before.value(store)));
    }
    expect("old lists: settings restored", dsd_qt::AppPrefs::replacePortable(settings));
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        remove_file(it.key());
    }
    remove_tree(imports + "/bundles/b1");
    remove_tree(imports + "/bundles/b.2");
}

struct SanitizeSetup {
    QTemporaryDir outside;
    QString external, staged, deep, notOwned, absoluteMap;
};

void
prepare_sanitize(SanitizeSetup& setup, dsd_qt::backup::Snapshot& snapshot) {
    const QString root = snapshot.root;
    setup.external = setup.outside.filePath("external.csv");
    setup.staged = root + "/imports/.staged-abc.csv";
    setup.notOwned = root + "/imports/bundles/not owned";
    setup.absoluteMap = root + "/imports/absolute.csv";
    expect("write sanitize fixtures",
           write_file(setup.external, "DEC,Mode,Name,Tag\n1,A,x,y\n") && write_file(setup.staged, "x\n")
               && write_file(setup.notOwned + "/companion.csv", "x\n")
               && write_file(setup.absoluteMap, "channel,frequency_hz,mode,keys_hex_csv\n1,461000000,dmr,"
                                                    + setup.external.toUtf8() + "\n")
               && dsd_test_qt_symlink(setup.external, root + "/imports/linked.csv"));

    // A symlink whose target is itself a carried import: still a symlink, still not carried.
    QJsonArray scanLists = snapshot.stores.value("scan_lists.json");
    QJsonObject patrol = scanLists.at(0).toObject();
    expect("link to an import",
           dsd_test_qt_symlink(patrol.value("srcCsvPath").toString(), root + "/imports/internal-link.csv"));
    patrol.insert("srcCsvPath", root + "/imports/internal-link.csv");
    scanLists.replace(0, patrol);
    snapshot.stores.insert("scan_lists.json", scanLists);

    QJsonArray systems = snapshot.stores.value("saved_systems.json");
    QJsonObject metro = systems.at(0).toObject();
    metro.insert("chanCsvPath", root + "/imports/missing.csv");
    metro.insert("groupCsvPath", setup.external);
    metro.insert("keyCsvPath", root + "/imports/linked.csv");
    metro.insert("srcCsvPath", setup.staged);
    systems.replace(0, metro);
    snapshot.stores.insert("saved_systems.json", systems);

    QJsonArray library = snapshot.stores.value("imported_files.json");
    const int groupRow = row_where(library, "type", "group");
    QJsonObject groups = library.at(groupRow).toObject();
    groups.insert("bundleRoot", setup.notOwned);
    library.replace(groupRow, groups);
    QJsonObject gone = groups;
    gone.insert("path", root + "/imports/gone.csv");
    gone.insert("name", "gone.csv");
    gone.insert("bundleRoot", "");
    library.append(gone);
    QJsonObject absolute = groups;
    absolute.insert("path", setup.absoluteMap);
    absolute.insert("name", "absolute.csv");
    absolute.insert("type", "chan");
    absolute.insert("bundleRoot", "");
    library.append(absolute);
    snapshot.stores.insert("imported_files.json", library);
}

bool
lists(const QStringList& notIncluded, const QString& needle) {
    for (const auto& line : notIncluded) {
        if (line.contains(needle)) {
            return true;
        }
    }
    return false;
}

void
test_sanitize() {
    SanitizeSetup setup;
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    prepare_sanitize(setup, snapshot);
    const auto built = build(snapshot);
    expect("sanitized export succeeds", built.error == BackupError::None);
    const auto& missing = built.summary.notIncluded;
    expect("missing file listed", lists(missing, "Metro: missing.csv"));
    expect("external file listed", lists(missing, "Metro: external.csv"));
    expect("symlinked file listed", lists(missing, "Metro: linked.csv"));
    // #832: a file a value names is carried whatever it is called (this check once expected it left out).
    expect("a named .staged-* file is not listed", !lists(missing, ".staged-abc.csv"));
    expect("symlink to an import listed", lists(missing, "Patrol: internal-link.csv"));
    expect("dropped library row listed", lists(missing, "gone.csv"));
    expect("non-owned bundle listed", lists(missing, "group.csv: companion files"));
    expect("absolute channel-map reference listed", lists(missing, "absolute.csv: external.csv"));
    expect("replay recording counted", built.summary.recordingsToChoose == 1);
    expect("library keeps the rows it carries", built.summary.libraryFiles == 9);

    const auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, snapshot.root);
    expect("sanitized backup passes restore validation", parsed.error == BackupError::None);
    const QJsonObject metro = parsed.stores.value("saved_systems.json").at(0).toObject();
    expect("uncarried references are cleared",
           metro.value("chanCsvPath") == "" && metro.value("groupCsvPath") == "" && metro.value("keyCsvPath") == "");
    expect("a named .staged-* file keeps its reference", metro.value("srcCsvPath") == setup.staged);
    expect("carried references survive", !metro.value("p25BandplanCsvPath").toString().isEmpty());
    const QJsonArray library = parsed.stores.value("imported_files.json");
    expect("missing library row dropped", row_where(library, "name", "gone.csv") < 0);
    const QJsonObject groups = library.at(row_where(library, "type", "group")).toObject();
    expect("non-owned bundle root cleared, file carried alone",
           groups.value("bundleRoot") == "" && !groups.value("path").toString().isEmpty());
    bool bundleLeaked = false;
    bool stagedCarried = false;
    for (const auto& file : parsed.files) {
        bundleLeaked = bundleLeaked || file.path.contains("not owned");
        stagedCarried =
            stagedCarried
            || (file.path == "imports/.staged-abc.csv" && built.archive.mid(file.offset, file.size) == "x\n");
    }
    expect("non-owned bundle files are not carried", !bundleLeaked);
    expect("a named .staged-* file is carried with its bytes", stagedCarried);
    expect("recording cleared", parsed.stores.value("saved_systems.json").at(1).toObject().value("filePath") == "");
    expect("symlink to an import cleared",
           parsed.stores.value("scan_lists.json").at(0).toObject().value("srcCsvPath") == "");
    remove_file(snapshot.root + "/imports/linked.csv");
    remove_file(snapshot.root + "/imports/internal-link.csv");
    remove_file(setup.staged);
    remove_file(setup.absoluteMap);
    remove_tree(setup.notOwned);
}

/** The files test_carry_by_reference() imports or writes, by what each one shows. */
struct CarrySetup {
    QString reach, reachMap, reachKeys;    // a bundle whose map reaches a companion shaped like the helper's temp
    QString reachLeftover;                 // beside it, a leftover the map does not reach
    QString opaque, opaqueMap, opaqueTemp; // a bundle whose target list does not parse, and a temp-shaped file in it
    QString named;                         // a file shaped like the helper's temp that a scan list names
    QString check, temp, revision;         // real leftovers nothing references
    QString list, staged, stagedRoot;      // made by the library: a row's .import-list.tmp, a .staged-x.csv primary
};

/* The library's own imports: a talkgroup list named .import-list.tmp and a channel map picked as .staged-x.csv, which
 * becomes its bundle's primary (B3). */
void
import_leftover_names(TestHost& host, CarrySetup& setup) {
    QTemporaryDir source;
    expect("write the .staged-x.csv map",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(source.filePath(".staged-x.csv"),
                             "channel,frequency_hz,mode,keys_hex_csv\n1,461000000,dmr,keys.csv\n"));
    dsd_qt::ImportedFilesModel library(&host);
    setup.list = import_path(library, example("group.csv"), ".import-list.tmp", "group");
    const QVariantMap result = dsd_test_import_and_wait(library, source.filePath(".staged-x.csv"), "chan");
    expect(".staged-x.csv imports with its companion", result.value("ok").toBool());
    setup.staged = result.value("path").toString();
    setup.stagedRoot = library.get(library.rowForPath(setup.staged)).value("bundleRoot").toString();
    expect("the row keeps its .import-list.tmp name", QFileInfo(setup.list).fileName() == ".import-list.tmp");
    expect("the .staged-x.csv map is its bundle's primary",
           !setup.stagedRoot.isEmpty() && setup.staged == setup.stagedRoot + "/.staged-x.csv");
}

/* Files shaped like an import's leftovers: some a reference reaches, the rest unreferenced. */
void
write_leftover_shapes(const Fixture& f, CarrySetup& setup) {
    const QString root = dsd_qt::json_store_root();
    setup.reach = root + "/imports/bundles/reach";
    setup.reachMap = setup.reach + "/map.csv";
    setup.reachKeys = setup.reach + "/rev/keys.tmp.Ab12Cd";
    setup.reachLeftover = setup.reach + "/rev/0.csv.tmp.Q1w2E3";
    setup.opaque = root + "/imports/bundles/opaque";
    setup.opaqueMap = setup.opaque + "/targets.csv";
    setup.opaqueTemp = setup.opaque + "/rev/keys.tmp.Zx81Yw";
    setup.named = f.chanRoot + "/held.csv.tmp.Zz9Yy8";
    setup.check = f.targetsRoot + "/.bundle-check-AbCdEf.csv";
    setup.temp = f.targetsRoot + "/targets.csv.tmp.a1B2c3";
    setup.revision = f.chanRoot + "/.staged-" + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".csv";
    expect("write the leftover shapes",
           write_file(setup.reachMap, "channel,frequency_hz,mode,keys_hex_csv\n1,461000000,dmr,rev/keys.tmp.Ab12Cd\n")
               && write_file(setup.reachKeys, "keyid,value\n02,ABCDE\n")
               && write_file(setup.reachLeftover, "left over\n") && write_file(setup.opaqueMap, "not,a,target,list\n")
               && write_file(setup.opaqueTemp, "keyid,value\n02,ABCDE\n")
               && write_file(setup.named, "TG,Mode,Name\n1,A,Held\n") && write_file(setup.check, "check\n")
               && write_file(setup.temp, "temp\n") && write_file(setup.revision, "revision\n"));
}

/** The archive paths @p parsed carries. */
QSet<QString>
carried_paths(const dsd_qt::backup::ParseResult& parsed) {
    QSet<QString> paths;
    for (const auto& file : parsed.files) {
        paths.insert(dsd_qt::json_store_root() + '/' + file.path);
    }
    return paths;
}

/*
 * Issue #832 (I3, B3, B4): a backup carries a stored file by reference, whatever it is called. A library row's
 * .import-list.tmp, a .staged-x.csv bundle primary with its companions, a companion a map reaches and a file a scan
 * list names, both shaped like the helper's temp files, all round-trip. Exact leftovers nothing references stay out.
 */
void
test_carry_by_reference(TestHost& host, const Fixture& f) {
    const QJsonArray before = dsd_qt::json_store_load_array("imported_files.json");
    CarrySetup setup;
    import_leftover_names(host, setup);
    write_leftover_shapes(f, setup);
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    QJsonArray scanLists = snapshot.stores.value("scan_lists.json");
    QJsonObject patrol = scanLists.at(0).toObject();
    patrol.insert("groupCsvPath", setup.named);
    scanLists.replace(0, patrol);
    snapshot.stores.insert("scan_lists.json", scanLists);
    QJsonArray library = snapshot.stores.value("imported_files.json");
    library.append(
        QJsonObject{{"name", "reach.csv"}, {"path", setup.reachMap}, {"type", "chan"}, {"bundleRoot", setup.reach}});
    library.append(QJsonObject{
        {"name", "opaque.csv"}, {"path", setup.opaqueMap}, {"type", "trunkTargets"}, {"bundleRoot", setup.opaque}});
    snapshot.stores.insert("imported_files.json", library);

    const auto built = build(snapshot);
    const auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, snapshot.root);
    expect("the export carrying leftover shapes builds and parses",
           built.error == BackupError::None && parsed.error == BackupError::None);
    expect("nothing is left out", built.summary.notIncluded.isEmpty());
    const QSet<QString> paths = carried_paths(parsed);
    const QJsonArray out = parsed.stores.value("imported_files.json");
    expect("a row's .import-list.tmp round-trips",
           paths.contains(setup.list) && row_where(out, "path", setup.list) >= 0);
    const int stagedRow = row_where(out, "path", setup.staged);
    QDirIterator it(setup.stagedRoot, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    int companions = 0;
    while (it.hasNext()) {
        const QString file = it.next();
        companions += file != setup.staged ? 1 : 0;
        expect("every file of the .staged-x.csv bundle is carried", paths.contains(file));
    }
    expect("a .staged-x.csv primary round-trips with its bundle",
           stagedRow >= 0 && companions >= 1 && out.at(stagedRow).toObject().value("bundleRoot") == setup.stagedRoot);
    expect("a companion shaped like a temp file is carried when its map reaches it, a leftover beside it is not",
           paths.contains(setup.reachKeys) && !paths.contains(setup.reachLeftover));
    expect("a bundle whose target list does not parse carries every file", paths.contains(setup.opaqueTemp));
    expect("a file shaped like a temp file is carried when a value names it",
           paths.contains(setup.named)
               && parsed.stores.value("scan_lists.json").at(0).toObject().value("groupCsvPath") == setup.named);
    expect("unreferenced leftovers in a carried bundle are not",
           paths.contains(f.targets) && paths.contains(f.chan) && !paths.contains(setup.check)
               && !paths.contains(setup.temp) && !paths.contains(setup.revision));

    expect("restore the library store", dsd_qt::json_store_save_array("imported_files.json", before));
    for (const QString& file : {setup.list, setup.named, setup.check, setup.temp, setup.revision}) {
        remove_file(file);
    }
    remove_tree(setup.stagedRoot);
    remove_tree(setup.reach);
    remove_tree(setup.opaque);
}

/*
 * Gate r3: bundle B's stored map names a file in bundle A's older revision, shaped like the helper's temp file, that
 * A's own primary no longer reaches. The export carries it, and B's map validates once the archive's files are
 * written out as a restore stages them.
 */
void
test_carry_cross_bundle_reference() {
    const QJsonArray before = dsd_qt::json_store_load_array("imported_files.json");
    const QString root = dsd_qt::json_store_root();
    const QString a = root + "/imports/bundles/cross-a";
    const QString b = root + "/imports/bundles/cross-b";
    const QString aMap = a + "/map.csv";
    const QString aKeys = a + "/new/keys.csv";
    const QString oldKeys = a + "/old/keys.tmp.Ab12Cd";
    const QString bMap = b + "/map.csv";
    expect("write the cross-bundle files",
           write_file(aMap, "channel,frequency_hz,mode,keys_hex_csv\n1,461000000,dmr,new/keys.csv\n")
               && write_file(aKeys, "keyid,value\n02,ABCDE\n") && write_file(oldKeys, "keyid,value\n03,BCDEF\n")
               && write_file(bMap, "channel,frequency_hz,mode,keys_hex_csv\n2,462000000,dmr,"
                                   "../cross-a/old/keys.tmp.Ab12Cd\n"));
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    QJsonArray library = snapshot.stores.value("imported_files.json");
    library.append(QJsonObject{{"name", "a.csv"}, {"path", aMap}, {"type", "chan"}, {"bundleRoot", a}});
    library.append(QJsonObject{{"name", "b.csv"}, {"path", bMap}, {"type", "chan"}, {"bundleRoot", b}});
    snapshot.stores.insert("imported_files.json", library);

    const auto built = build(snapshot);
    const auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, snapshot.root);
    expect("the cross-bundle export builds and parses",
           built.error == BackupError::None && parsed.error == BackupError::None);
    expect("nothing is left out of the cross-bundle export", built.summary.notIncluded.isEmpty());
    expect("a file another bundle's map reaches is carried", carried_paths(parsed).contains(oldKeys));
    const QJsonArray out = parsed.stores.value("imported_files.json");
    const int bRow = row_where(out, "path", bMap);
    expect("bundle B keeps its row and root", bRow >= 0 && out.at(bRow).toObject().value("bundleRoot") == b);

    const QTemporaryDir staged;
    for (const auto& file : parsed.files) {
        expect("stage a carried file",
               write_file(staged.filePath(file.path), built.archive.mid(file.offset, file.size)));
    }
    const QString stagedMap = staged.filePath("imports/bundles/cross-b/map.csv");
    int accepted = 0;
    int skipped = 0;
    expect("bundle B's map restores with the key list it names",
           dsd_qt::ImportedFilesModel::validate(stagedMap, "chan", &accepted, &skipped) && accepted == 1);

    expect("restore the library store", dsd_qt::json_store_save_array("imported_files.json", before));
    remove_tree(a);
    remove_tree(b);
}

/* Stores a model would repair or prune as it loads them: the export repairs and prunes the same way, so the backup
 * still passes its own validation instead of refusing to export. */
void
test_export_repairs() {
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    QJsonArray systems = snapshot.stores.value("saved_systems.json");
    const QString firstUid = systems.at(0).toObject().value("uid").toString();
    QJsonObject braced = systems.at(0).toObject();
    braced.insert("uid", '{' + firstUid + '}');
    systems.replace(0, braced);
    QJsonObject twin = systems.at(1).toObject();
    twin.insert("uid", firstUid);
    systems.replace(1, twin);
    systems.append(7);
    snapshot.stores.insert("saved_systems.json", systems);

    QJsonArray scanLists = snapshot.stores.value("scan_lists.json");
    QJsonObject patrol = scanLists.at(0).toObject();
    QJsonArray entries = patrol.value("entries").toArray();
    QJsonObject second = entries.at(1).toObject();
    second.insert("uid", entries.at(0).toObject().value("uid"));
    entries.replace(1, second);
    entries.append("junk");
    patrol.insert("entries", entries);
    scanLists.replace(0, patrol);
    QJsonObject copy = scanLists.at(1).toObject();
    copy.insert("uid", patrol.value("uid"));
    scanLists.replace(1, copy);
    snapshot.stores.insert("scan_lists.json", scanLists);

    QJsonArray profiles = snapshot.stores.value("decryption_profiles.json");
    QJsonObject escaping = profiles.at(1).toObject();
    escaping.insert("uid", "../escape");
    profiles.append(escaping);
    profiles.append(profiles.at(0));
    snapshot.stores.insert("decryption_profiles.json", profiles);

    QJsonArray ranges = snapshot.stores.value("signal-search-ranges.json");
    QJsonObject broken = ranges.at(0).toObject();
    broken.insert("startMHz", "abc");
    ranges.append(broken);
    snapshot.stores.insert("signal-search-ranges.json", ranges);

    QJsonArray library = snapshot.stores.value("imported_files.json");
    QJsonObject unknown = library.at(0).toObject();
    unknown.insert("type", "exe");
    unknown.insert("name", "unknown-type.csv");
    library.append(unknown);
    library.append(library.at(0));
    // A row whose file sits in one bundle directory while it names another as its bundle keeps neither bundle.
    const QString stray = snapshot.root + "/imports/bundles/stray-bundle/x.csv";
    const QString other = snapshot.root + "/imports/bundles/other-bundle";
    expect("write stray bundle fixtures",
           write_file(stray, "DEC,Mode,Name,Tag\n1,A,x,y\n") && write_file(other + "/0.csv", "x\n"));
    QJsonObject mismatched = library.at(row_where(library, "type", "group")).toObject();
    mismatched.insert("path", stray);
    mismatched.insert("name", "mismatched.csv");
    mismatched.insert("bundleRoot", other);
    library.append(mismatched);
    snapshot.stores.insert("imported_files.json", library);
    snapshot.prefs.insert("tuner/ppm", QVariantList{1, 2});

    const auto built = build(snapshot);
    expect("repairable stores export", built.error == BackupError::None);
    const auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, snapshot.root);
    expect("repaired export parses", parsed.error == BackupError::None);
    const QJsonArray outSystems = parsed.stores.value("saved_systems.json");
    expect("systems keep every object row", outSystems.size() == 2);
    expect("a braced uid is stored brace-less", outSystems.at(0).toObject().value("uid") == firstUid);
    expect("a repeated system uid is replaced",
           outSystems.at(1).toObject().value("uid") != firstUid
               && !QUuid(outSystems.at(1).toObject().value("uid").toString()).isNull());
    const QJsonArray outLists = parsed.stores.value("scan_lists.json");
    expect("a repeated scan list uid is replaced",
           outLists.size() == 2 && outLists.at(0).toObject().value("uid") != outLists.at(1).toObject().value("uid"));
    const QJsonArray outEntries = outLists.at(0).toObject().value("entries").toArray();
    expect("scan entries repaired",
           outEntries.size() == 2
               && outEntries.at(0).toObject().value("uid") != outEntries.at(1).toObject().value("uid"));
    expect("profiles the loader drops are dropped", parsed.stores.value("decryption_profiles.json").size() == 2);
    expect("ranges the loader drops are dropped", parsed.stores.value("signal-search-ranges.json").size() == 2);
    expect("an unknown library type is left out",
           built.summary.libraryFiles == 9 && lists(built.summary.notIncluded, "unknown-type.csv"));
    expect("a non-scalar setting is left out", !parsed.prefs.contains("tuner/ppm"));
    const QJsonArray outLibrary = parsed.stores.value("imported_files.json");
    const int mismatchedRow = row_where(outLibrary, "name", "mismatched.csv");
    expect("a file outside its own bundle is carried without one",
           mismatchedRow >= 0 && outLibrary.at(mismatchedRow).toObject().value("bundleRoot") == ""
               && lists(built.summary.notIncluded, "mismatched.csv: companion files"));
    remove_tree(snapshot.root + "/imports/bundles/stray-bundle");
    remove_tree(other);
}

/* Issue #801: a scan list the load gave a UID (none stored) is saved with it, so a backup taken straight away carries
 * that UID rather than minting its own, and the next load keeps it too. */
void
test_repaired_scan_uid_survives_export() {
    const QString store = QStringLiteral("scan_lists.json");
    const QJsonArray before = dsd_qt::json_store_load_array(store);
    QJsonArray lists = before;
    lists.append(QJsonObject{{"name", "Hand edited"}, {"sourceType", "usb"}});
    expect("write a list with no uid", dsd_qt::json_store_save_array(store, lists));
    QString uid;
    {
        const dsd_qt::ScanListsModel scans;
        uid = scans.get(scans.count() - 1).value("uid").toString();
        expect("the load gives the list a uid", scans.uidsRepaired() && !uid.isEmpty());
    }
    const auto built = build(dsd_qt::backup::backup_take_snapshot());
    expect("the repaired store exports", built.error == BackupError::None);
    const auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, dsd_qt::json_store_root());
    const QJsonArray exported = parsed.stores.value("scan_lists.json");
    expect("the backup carries the uid the load gave",
           parsed.error == BackupError::None && exported.size() == lists.size()
               && exported.at(exported.size() - 1).toObject().value("uid").toString() == uid);
    {
        const dsd_qt::ScanListsModel scans;
        expect("the next load keeps it",
               !scans.uidsRepaired() && scans.get(scans.count() - 1).value("uid").toString() == uid);
    }
    expect("scan lists restored", dsd_qt::json_store_save_array(store, before));
}

/* Issue #924 (gate r3 R21): the app receiver travels as the one text it is stored as. A valid choice comes back exact,
 * a damaged one (a field of the wrong type, a truncated text, an empty text, a value that is no text at all) comes back
 * damaged, never as As saved or any receiver, and an absent one restores As saved; each re-read from the settings file
 * by a fresh reader, as the next launch reads it. */
void
test_receiver_choice_round_trips() {
    const QString name = QStringLiteral("receiver/choice");
    const QVariantMap before = dsd_qt::AppPrefs::readPortable();

    const struct {
        QVariant stored;
        bool present = false;
        bool damaged = false;
        const char* what = nullptr;
    } cases[] = {
        {QStringLiteral(R"({"kind":"rtltcp","host":"10.0.2.2","port":1235})"), true, false, "valid"},
        {QStringLiteral(R"({"kind":"usb","rtlSerial":55})"), true, true, "wrong type"},
        {QStringLiteral(R"({"kind":"airspy","airspy":{"serial":)"), true, true, "truncated JSON"},
        {QString(), true, true, "empty text"},
        {QVariant(), true, true, "@Invalid()"},
        {QVariant(QVariantMap{{QStringLiteral("kind"), QStringLiteral("usb")}}), true, true, "no text"},
        // Gate r4 K1: bytes are no text, even of valid JSON.
        {QVariant(QByteArray(R"({"kind":"usb"})")), true, true, "bytes of valid JSON"},
        {QVariant(), false, false, "absent"},
    };

    for (const auto& c : cases) {
        const QString what = QString::fromLatin1(c.what);
        {
            QSettings settings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
                               dsd_qt::AppPrefs::settingsApplication());
            if (c.present) {
                settings.setValue(name, c.stored);
            } else {
                settings.remove(name);
            }
            settings.sync();
        }
        const QVariantMap stored = dsd_qt::AppPrefs().appReceiver();
        expect(qPrintable(what + QStringLiteral(": read as the case says")),
               stored.value("damaged").toBool() == c.damaged);
        const auto built = build(dsd_qt::backup::backup_take_snapshot());
        const auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, dsd_qt::json_store_root());
        expect(qPrintable(what + QStringLiteral(": builds and parses")),
               built.error == BackupError::None && parsed.error == BackupError::None);
        expect(qPrintable(what + QStringLiteral(": carried as one text, or not at all")),
               parsed.prefs.contains(name) == c.present
                   && (!c.present || parsed.prefs.value(name).typeId() == QMetaType::QString));
        expect(qPrintable(what + QStringLiteral(": restored")), dsd_qt::AppPrefs::replacePortable(parsed.prefs));
        // A fresh reader of a copy of the settings file: nothing this process cached answers for it.
        const QString file =
            QSettings(QSettings::IniFormat, QSettings::UserScope, dsd_qt::AppPrefs::settingsOrganization(),
                      dsd_qt::AppPrefs::settingsApplication())
                .fileName();
        const QString copy = file + QStringLiteral(".reread.ini");
        QFile::remove(copy);
        expect(qPrintable(what + QStringLiteral(": copied")), QFile::copy(file, copy));
        const QSettings fresh(copy, QSettings::IniFormat);
        const QVariantMap restored =
            dsd_qt::app_receiver_from_stored(fresh.value(name).toString(), fresh.contains(name));
        expect(qPrintable(what + QStringLiteral(": as damaged, or as working, after the restore")),
               restored.value("damaged").toBool() == c.damaged && fresh.contains(name) == c.present);
        if (!c.damaged) {
            expect(qPrintable(what + QStringLiteral(": exact after the restore")),
                   restored == stored && dsd_qt::AppPrefs().appReceiver() == stored);
        }
        QFile::remove(copy);
    }
    expect("settings put back", dsd_qt::AppPrefs::replacePortable(before));
}

/* A row whose file lies in another row's bundle is dropped; the bundle it names of its own is not carried either, since
 * no kept row would claim it and a restore refuses files nothing claims. */
void
test_export_drops_foreign_bundle(const Fixture& f) {
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    const QString own = snapshot.root + "/imports/bundles/foreign-bundle";
    expect("write the foreign row's bundle", write_file(own + "/0.csv", "x\n"));
    QString companion;
    QDirIterator it(f.chanRoot, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        companion = path != f.chan ? path : companion;
    }
    QJsonArray library = snapshot.stores.value("imported_files.json");
    QJsonObject foreign = library.at(row_where(library, "type", "group")).toObject();
    foreign.insert("path", companion);
    foreign.insert("name", "foreign.csv");
    foreign.insert("bundleRoot", own);
    library.append(foreign);
    snapshot.stores.insert("imported_files.json", library);

    const auto built = build(snapshot);
    const auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, snapshot.root);
    expect("export with a foreign row succeeds", built.error == BackupError::None && parsed.error == BackupError::None);
    expect("the foreign row is dropped and listed",
           row_where(parsed.stores.value("imported_files.json"), "name", "foreign.csv") < 0
               && lists(built.summary.notIncluded, "Imported file foreign.csv"));
    bool carried = false;
    for (const auto& file : parsed.files) {
        carried = carried || file.path.startsWith("imports/bundles/foreign-bundle/");
    }
    expect("the dropped row's own bundle is not carried", !carried);
    remove_tree(own);
}

/* The export answers the same folded question: a row whose file sits in a case variant of another row's bundle is
 * dropped, and a row whose file sits in a case variant of its own bundle keeps no bundle. */
void
test_export_folded_bundle_paths(const Fixture& f) {
    const QString id = f.chanRoot.mid(f.chanRoot.lastIndexOf('/') + 1);
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    const QString variant = snapshot.root + "/imports/Bundles/" + id + "/x.csv";
    expect("write a file under a case variant of a bundle", write_file(variant, "DEC,Mode,Name,Tag\n1,A,x,y\n"));

    QJsonArray library = snapshot.stores.value("imported_files.json");
    QJsonObject beside = library.at(row_where(library, "type", "group")).toObject();
    beside.insert("path", variant);
    beside.insert("name", "variant.csv");
    beside.insert("bundleRoot", "");
    library.append(beside);
    auto besideSnapshot = snapshot;
    besideSnapshot.stores.insert("imported_files.json", library);
    auto built = build(besideSnapshot);
    auto parsed = dsd_qt::backup::backup_parse_archive(built.archive, snapshot.root);
    expect("export with a row beside a folded bundle succeeds",
           built.error == BackupError::None && parsed.error == BackupError::None);
    expect("a row in a case variant of another row's bundle is dropped",
           row_where(parsed.stores.value("imported_files.json"), "name", "variant.csv") < 0
               && lists(built.summary.notIncluded, "Imported file variant.csv"));

    library = snapshot.stores.value("imported_files.json");
    const int chanRow = row_where(library, "path", f.chan);
    QJsonObject chan = library.at(chanRow).toObject();
    const QString chanName = chan.value("name").toString();
    chan.insert("path", variant);
    library.replace(chanRow, chan);
    auto ownSnapshot = snapshot;
    ownSnapshot.stores.insert("imported_files.json", library);
    built = build(ownSnapshot);
    parsed = dsd_qt::backup::backup_parse_archive(built.archive, snapshot.root);
    expect("export with a file under a case variant of its own bundle succeeds",
           built.error == BackupError::None && parsed.error == BackupError::None);
    const QJsonArray outLibrary = parsed.stores.value("imported_files.json");
    // Where case does not tell names apart and the file's real path has the folder's own spelling (Windows, macOS), the
    // variant is the row's bundle after all, and is carried as that.
    const QString real = QFileInfo(variant).canonicalFilePath();
    const bool same = real == snapshot.canonicalRoot + "/imports/bundles/" + id + "/x.csv";
    const int outRow =
        row_where(outLibrary, "path", same ? snapshot.root + "/imports/bundles/" + id + "/x.csv" : variant);
    expect("that row is carried", outRow >= 0);
    expect("it keeps its bundle only when that is where the file is",
           outLibrary.at(outRow).toObject().value("bundleRoot").toString().isEmpty() != same
               && lists(built.summary.notIncluded, chanName + ": companion files") != same);
    // Where case does not tell names apart (Windows, macOS) the variant is the bundle itself: only the file goes, and the
    // folders only where they were made for it, which leaves them empty.
    remove_file(variant);
    QDir().rmdir(snapshot.root + "/imports/Bundles/" + id);
    QDir().rmdir(snapshot.root + "/imports/Bundles");
}

/* Issue #828: a store the backup carries that cannot be read now refuses the export by name, instead of going into
 * the backup as an empty list that its restore would write over the store. */
void
expect_refused(const QString& what, const QStringList& unreadable) {
    expect(what + ": the check before the passphrase names it",
           dsd_qt::backup::backup_unreadable_files() == unreadable);
    const auto snapshot = dsd_qt::backup::backup_take_snapshot();
    expect(what + ": the snapshot names what it could not read", snapshot.unreadable == unreadable);
    const auto built = dsd_qt::backup::backup_build_archive(snapshot, nullptr);
    expect(what + ": no backup is built", built.error == BackupError::Unreadable && built.archive.isEmpty()
                                              && built.detail.contains(unreadable.value(0)));
    expect(what + ": the error's name", dsd_qt::backup::backup_error_name(built.error) == "Unreadable");
}

/** The parsed backup of the current configuration; a failure is reported under @p what. */
dsd_qt::backup::ParseResult
expect_backed_up(const QString& what) {
    expect(what + ": the check before the passphrase passes", dsd_qt::backup::backup_unreadable_files().isEmpty());
    const auto snapshot = dsd_qt::backup::backup_take_snapshot();
    expect(what + ": nothing unreadable", snapshot.unreadable.isEmpty());
    const auto built = dsd_qt::backup::backup_build_archive(snapshot, nullptr);
    expect(what + ": the backup builds", built.error == BackupError::None);
    return dsd_qt::backup::backup_parse_archive(built.archive, snapshot.root);
}

void
test_unreadable_store_refuses_export() {
    for (const QString& store : dsd_qt::backup::backup_store_names()) {
        const QString what = "unreadable " + store;
        const QString path = dsd_qt::json_store_path(store);
        const QByteArray good = read_file(path);
        expect(what + ": damaged", write_file(path, "[{\"torn"));
        expect_refused(what, {store});
        // The snapshot only read it: once it reads again, a save replaces it in place and keeps nothing aside.
        expect(what + ": readable again", write_file(path, good));
        expect(what + ": saved", dsd_qt::json_store_save_array(store, dsd_qt::json_store_read(store).array));
        expect(what + ": the snapshot did not mark it", !QFileInfo::exists(path + ".unreadable-1"));
        expect(what + ": unchanged", read_file(path) == good);
        expect_backed_up(what);
    }

    // A missing store is an empty one, as before: nothing in it could be lost.
    const QString ranges = dsd_qt::json_store_path(QLatin1String(dsd_qt::backup::kSignalSearchRangesStore));
    const QByteArray rangesGood = read_file(ranges);
    expect("missing ranges: removed", QFile::remove(ranges));
    expect("missing ranges: backed up empty",
           expect_backed_up("missing ranges").stores.value("signal-search-ranges.json").isEmpty());
    expect("missing ranges: restored", write_file(ranges, rangesGood));

    // Kept aside earlier in this run: the clean file now at the path is what the backup carries.
    const QString lists = dsd_qt::json_store_path(QLatin1String(dsd_qt::backup::kScanListsStore));
    const QByteArray listsGood = read_file(lists);
    const QJsonArray listsRows = dsd_qt::json_store_read(QLatin1String(dsd_qt::backup::kScanListsStore)).array;
    expect("kept lists: damaged", write_file(lists, "[{\"torn"));
    expect("kept lists: loaded empty",
           dsd_qt::json_store_load_array(QLatin1String(dsd_qt::backup::kScanListsStore)).isEmpty());
    expect_refused("kept lists, still in place", {QLatin1String(dsd_qt::backup::kScanListsStore)});
    expect("kept lists: saved",
           dsd_qt::json_store_save_array(QLatin1String(dsd_qt::backup::kScanListsStore), listsRows));
    expect("kept lists: kept aside", read_file(lists + ".unreadable-1") == "[{\"torn");
    const auto parsed = expect_backed_up("kept lists");
    expect("kept lists: the backup carries the saved lists",
           parsed.stores.value("scan_lists.json").size() == listsRows.size());
    bool keptCarried = false;
    for (const auto& file : parsed.files) {
        keptCarried = keptCarried || file.path.contains(".unreadable-");
    }
    expect("kept lists: the kept file is not carried", !keptCarried);
    expect("kept lists: kept file removed", QFile::remove(lists + ".unreadable-1"));
    expect("kept lists: bytes back", write_file(lists, listsGood));
}

/* The permanent avoid list is backed up from memory, so its file's load state decides: refused while the file is
 * still in place unread, backed up once it is kept aside (the list in memory is then what the store saves). */
void
test_unreadable_avoids_refuse_export() {
    const QString base = dsd_qt::json_store_path("signal-search-history.v1");
    const QString avoids = dsd_qt::json_store_path(QLatin1String(dsd_qt::backup::kAvoidsFileName));
    const QByteArray good = read_file(avoids);
    expect("unreadable avoids: the fixture's file", !good.isEmpty());
    dsd_app_signal_search_store_close();
    expect("unreadable avoids: damaged", write_file(avoids, "{\"torn"));
    expect("unreadable avoids: reopened", dsd_app_signal_search_store_open(base.toUtf8().constData()) == 0);
    dsd_app_search_file_load load = DSD_APP_SEARCH_FILE_OK;
    dsd_app_signal_search_store_file_state(DSD_APP_SEARCH_STORE_AVOIDS, &load, nullptr, nullptr, 0);
    expect("unreadable avoids: the store reports it", load == DSD_APP_SEARCH_FILE_UNREADABLE);
    expect_refused("unreadable avoids", {QLatin1String(dsd_qt::backup::kAvoidsFileName)});

    // Every unreadable file in one refusal, stores in manifest order, then the avoid file.
    const QString systems = dsd_qt::json_store_path(QLatin1String(dsd_qt::backup::kSavedSystemsStore));
    const QByteArray systemsGood = read_file(systems);
    expect("unreadable systems and avoids: damaged", write_file(systems, "{"));
    expect_refused("unreadable systems and avoids",
                   {QLatin1String(dsd_qt::backup::kSavedSystemsStore), QLatin1String(dsd_qt::backup::kAvoidsFileName)});
    expect("unreadable systems and avoids: systems back", write_file(systems, systemsGood));

    expect("kept avoids: avoid 156800000",
           dsd_app_signal_search_permanent_avoid(156800000U) >= DSD_APP_SEARCH_AVOID_ADDED);
    expect("kept avoids: avoid 162550000",
           dsd_app_signal_search_permanent_avoid(162550000U) >= DSD_APP_SEARCH_AVOID_ADDED);
    dsd_app_signal_search_store_flush();
    dsd_app_signal_search_store_file_state(DSD_APP_SEARCH_STORE_AVOIDS, &load, nullptr, nullptr, 0);
    expect("kept avoids: kept aside",
           load == DSD_APP_SEARCH_FILE_KEPT && read_file(avoids + ".unreadable-1") == "{\"torn");
    const auto parsed = expect_backed_up("kept avoids");
    expect("kept avoids: the backup carries the list in memory",
           parsed.avoids == QList<quint32>({156800000U, 162550000U}));
    expect("kept avoids: kept file removed", QFile::remove(avoids + ".unreadable-1"));
}

void
test_build_caps_and_cancel() {
    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    std::atomic<bool> cancel{true};
    const auto cancelled = dsd_qt::backup::backup_build_archive(snapshot, &cancel);
    expect("cancelled build stops", cancelled.cancelled && cancelled.archive.isEmpty());

    QJsonArray ranges;
    for (int i = 0; i <= dsd_qt::backup::kMaxRowsPerStore; ++i) {
        ranges.append(snapshot.stores.value("signal-search-ranges.json").at(0));
    }
    auto many = snapshot;
    many.stores.insert("signal-search-ranges.json", ranges);
    expect("too many rows is too large",
           dsd_qt::backup::backup_build_archive(many, nullptr).error == BackupError::TooLarge);

    const QString big = snapshot.root + "/imports/big.csv";
    QFile file(big);
    expect("create oversized file", file.open(QIODevice::WriteOnly) && file.resize(dsd_qt::backup::kMaxFileBytes + 1));
    file.close();
    auto oversized = snapshot;
    QJsonArray systems = oversized.stores.value("saved_systems.json");
    QJsonObject metro = systems.at(0).toObject();
    metro.insert("groupCsvPath", big);
    systems.replace(0, metro);
    oversized.stores.insert("saved_systems.json", systems);
    expect("oversized file is too large",
           dsd_qt::backup::backup_build_archive(oversized, nullptr).error == BackupError::TooLarge);
    remove_file(big);
}

void
test_strip_compiled(const QByteArray& archive) {
    Parts parts = split(archive);
    with_row(parts, "decryption_profiles.json", 0, [](QJsonObject& row) {
        row.insert("compiled", QJsonObject{{"decryptionVendorArgs", QJsonArray{"-5", "forged"}}});
        row.insert("runtimeRef", "forged-reference");
        row.insert("pastRuntimeRefs", QJsonArray{"older"});
    });
    with_row(parts, "decryption_profiles.json", 1, [](QJsonObject& row) { row.insert("compiled", QJsonObject()); });
    const auto parsed = dsd_qt::backup::backup_parse_archive(assemble(parts), dsd_qt::json_store_root());
    expect("forged compiled archive parses", parsed.error == BackupError::None);
    bool stripped = true;
    for (const auto& value : parsed.stores.value("decryption_profiles.json")) {
        const QJsonObject row = value.toObject();
        stripped =
            stripped && !row.contains("compiled") && !row.contains("runtimeRef") && !row.contains("pastRuntimeRefs");
    }
    expect("restored profiles carry no compiled form or runtime references", stripped);

    // Loaded as restored, the profiles compile from their definitions; the forged vendor arguments never reach argv.
    const QString store = dsd_qt::json_store_path("decryption_profiles.json");
    const QByteArray original = read_file(store);
    expect("write restored profiles",
           dsd_qt::json_store_save_array("decryption_profiles.json", parsed.stores.value("decryption_profiles.json")));
    {
        dsd_qt::DecryptionProfilesModel loaded;
        QString error;
        const QVariantMap first = loaded.configuration("csv-keys", &error);
        expect("restored profile recompiles", error.isEmpty() && !first.value("keysHexCsvPath").toString().isEmpty());
        expect("forged vendor arguments are gone", !first.contains("decryptionVendorArgs"));
        const QVariantMap second = loaded.configuration("dmr-map", &error);
        expect("empty compiled map does not survive", error.isEmpty() && second.contains("dmrTgKeyCsvPath"));
    }
    expect("restore original profiles", write_file(store, original));
}

void
refuse_archive_layout(const QByteArray& archive) {
    for (const char* target : {"", "relative/files", "/data/files/", "/data/../files"}) {
        const auto parsed = dsd_qt::backup::backup_parse_archive(archive, QLatin1String(target));
        expect("a malformed target root is refused",
               parsed.error == BackupError::Io && parsed.detail.startsWith("target:") && parsed.stores.isEmpty());
    }
    refuse("short archive", "DNB", BackupError::Damaged, "archive:");
    QByteArray magic = archive;
    magic[0] = 'X';
    refuse("bad magic", magic, BackupError::Damaged, "archive:");
    refuse("manifest past the end", archive.left(12), BackupError::Damaged, "archive:");
    QByteArray huge("DNBA");
    char length[4];
    qToBigEndian<quint32>(static_cast<quint32>(dsd_qt::backup::kMaxManifestBytes + 1), length);
    huge.append(length, 4);
    huge.append(QByteArray(static_cast<qsizetype>(dsd_qt::backup::kMaxManifestBytes + 1), ' '));
    refuse("oversized manifest", huge, BackupError::TooLarge, "manifest:");
    const Parts parts = split(archive);
    refuse("manifest is not JSON", assemble(QJsonObject(), {}).replace("{}", "{x"), BackupError::Damaged, "manifest:");
    Parts forged = parts;
    forged.manifest.insert("format", "other-backup");
    refuse("foreign format", assemble(forged), BackupError::NotBackup, "manifest:");
    forged = parts;
    forged.manifest.insert("version", 2);
    refuse("newer version", assemble(forged), BackupError::NewerVersion, "manifest:");
    forged.manifest.insert("version", 0);
    refuse("version zero", assemble(forged), BackupError::Damaged, "manifest:");
    forged.manifest.insert("version", "1");
    refuse("string version", assemble(forged), BackupError::Damaged, "manifest:");
    forged = parts;
    forged.manifest.insert("sourceRoots", QJsonArray{"files"});
    refuse("relative source root", assemble(forged), BackupError::Damaged, "manifest:");
    forged.manifest.insert("sourceRoots", QJsonArray{"/"});
    refuse("filesystem root as source root", assemble(forged), BackupError::Damaged, "manifest:");
    forged.manifest.remove("sourceRoots");
    refuse("missing source roots", assemble(forged), BackupError::Damaged, "manifest:");
    forged = parts;
    forged.manifest.insert("createdAt", "yesterday");
    refuse("non-numeric creation time", assemble(forged), BackupError::Damaged, "manifest:");
    refuse("trailing byte", archive + 'x', BackupError::Damaged, "files:");
    refuse("truncated file bytes", archive.left(archive.size() - 1), BackupError::Damaged, "files:");
    QByteArray flipped = archive;
    flipped[flipped.size() - 1] = static_cast<char>(flipped.at(flipped.size() - 1) ^ 1);
    refuse("file hash mismatch", flipped, BackupError::Damaged, "files:");
}

void
refuse_file_table(const QByteArray& archive) {
    const Parts parts = split(archive);
    Parts many = parts;
    for (int i = static_cast<int>(parts.files.size()); i <= dsd_qt::backup::kMaxFiles; ++i) {
        add_file(many, QStringLiteral("imports/many/%1.csv").arg(i));
    }
    refuse("too many files", assemble(many), BackupError::TooLarge, "files:");
    Parts big = parts;
    QJsonArray files = big.manifest.value("files").toArray();
    QJsonObject first = files.at(0).toObject();
    first.insert("size", static_cast<double>(dsd_qt::backup::kMaxFileBytes + 1));
    files.replace(0, first);
    big.manifest.insert("files", files);
    refuse("oversized file", assemble(big), BackupError::TooLarge, "files:");
    Parts badHash = parts;
    files = badHash.manifest.value("files").toArray();
    first = files.at(0).toObject();
    first.insert("sha256", "ABC");
    files.replace(0, first);
    badHash.manifest.insert("files", files);
    refuse("malformed hash", assemble(badHash), BackupError::Damaged, "files:");

    const QList<QPair<const char*, QStringList>> paths{
        {"absolute path", {"/imports/a.csv"}},
        {"dot-dot component", {"imports/../a.csv"}},
        {"dot component", {"imports/./a.csv"}},
        {"empty component", {"imports//a.csv"}},
        {"empty path", {""}},
        {"backslash", {"imports\\a.csv"}},
        {"NUL", {QStringLiteral("imports/a") + QChar(0) + QStringLiteral(".csv")}},
        {"control character", {QStringLiteral("imports/a\x01.csv")}},
        {"too deep", {"imports/1/2/3/4/5/6.csv"}},
        {"outside imports", {"decryption/a.csv"}},
        {"imports itself", {"imports"}},
        {"exact duplicate", {"imports/dup.csv", "imports/dup.csv"}},
        {"case duplicate", {"imports/Dup.csv", "imports/dUP.csv"}},
        {"NFC duplicate",
         {QStringLiteral("imports/caf") + QChar(0x00E9) + ".csv",
          QStringLiteral("imports/cafe") + QChar(0x0301) + ".csv"}},
        {"file and directory", {"imports/x", "imports/x/y.csv"}},
        {"directory and file", {"imports/X/y.csv", "imports/x"}},
    };
    for (const auto& item : paths) {
        Parts forged = parts;
        for (const QString& path : item.second) {
            add_file(forged, path);
        }
        refuse(item.first, assemble(forged), BackupError::Damaged, "path:");
    }

    // #832: a name the app's imports once used for their temp files is a name like any other. This case was refused
    // as a "staging leftover"; a row that claims it now restores it.
    Parts staged = parts;
    const QString source = parts.manifest.value("sourceRoots").toArray().at(0).toString();
    add_file(staged, "imports/bundles/x/.staged-1.csv", "TG,Mode,Name\n1,A,x\n");
    with_store(staged, "imported_files.json", [&source](QJsonArray& rows) {
        rows.append(QJsonObject{{"name", ".staged-1.csv"},
                                {"path", source + "/imports/bundles/x/.staged-1.csv"},
                                {"type", "group"},
                                {"bundleRoot", source + "/imports/bundles/x"}});
    });
    const auto accepted = dsd_qt::backup::backup_parse_archive(assemble(staged), dsd_qt::json_store_root());
    const QJsonArray library = accepted.stores.value("imported_files.json");
    const int row = row_where(library, "name", ".staged-1.csv");
    expect("a carried .staged-* file is accepted with the row that claims it",
           accepted.error == BackupError::None && !accepted.files.isEmpty()
               && accepted.files.last().path == "imports/bundles/x/.staged-1.csv" && row >= 0
               && library.at(row).toObject().value("path")
                      == dsd_qt::json_store_root() + "/imports/bundles/x/.staged-1.csv");
}

void
refuse_store_shapes(const QByteArray& archive) {
    const Parts parts = split(archive);
    Parts forged = parts;
    QJsonObject stores = forged.manifest.value("stores").toObject();
    stores.insert("scan_lists.json", QJsonObject());
    forged.manifest.insert("stores", stores);
    refuse("store is not an array", assemble(forged), BackupError::Damaged, "store:");
    forged = parts;
    with_store(forged, "scan_lists.json", [](QJsonArray& rows) { rows.append(5); });
    refuse("row is not an object", assemble(forged), BackupError::Damaged, "store:");
    forged = parts;
    with_store(forged, "signal-search-ranges.json", [](QJsonArray& rows) {
        const QJsonValue row = rows.at(0);
        while (rows.size() <= dsd_qt::backup::kMaxRowsPerStore) {
            rows.append(row);
        }
    });
    refuse("too many rows", assemble(forged), BackupError::TooLarge, "store:");

    const auto setRow = [&](const char* store, int row, const char* key, const QJsonValue& value) {
        Parts edited = parts;
        with_row(edited, store, row, [&](QJsonObject& object) { object.insert(QLatin1String(key), value); });
        return assemble(edited);
    };
    const QString firstSystem = parts.manifest.value("stores")
                                    .toObject()
                                    .value("saved_systems.json")
                                    .toArray()
                                    .at(0)
                                    .toObject()
                                    .value("uid")
                                    .toString();
    refuse("system uid not a UUID", setRow("saved_systems.json", 0, "uid", "not-a-uuid"), BackupError::Damaged,
           "store:");
    refuse("system uid braced", setRow("saved_systems.json", 0, "uid", '{' + firstSystem + '}'), BackupError::Damaged,
           "store:");
    refuse("system uid missing", setRow("saved_systems.json", 0, "uid", QJsonValue()), BackupError::Damaged, "store:");
    refuse("duplicate system uid", setRow("saved_systems.json", 1, "uid", firstSystem), BackupError::Damaged, "store:");
    refuse("profile uid escapes its directory", setRow("decryption_profiles.json", 0, "uid", "../x"),
           BackupError::Damaged, "store:");
    refuse("duplicate profile uid", setRow("decryption_profiles.json", 1, "uid", "csv-keys"), BackupError::Damaged,
           "store:");
    const QString firstList = parts.manifest.value("stores")
                                  .toObject()
                                  .value("scan_lists.json")
                                  .toArray()
                                  .at(0)
                                  .toObject()
                                  .value("uid")
                                  .toString();
    refuse("duplicate scan list uid", setRow("scan_lists.json", 1, "uid", firstList), BackupError::Damaged, "store:");
    refuse("empty scan list uid", setRow("scan_lists.json", 0, "uid", ""), BackupError::Damaged, "store:");
    forged = parts;
    with_row(forged, "scan_lists.json", 0, [](QJsonObject& row) {
        QJsonArray entries = row.value("entries").toArray();
        QJsonObject second = entries.at(1).toObject();
        second.insert("uid", entries.at(0).toObject().value("uid"));
        entries.replace(1, second);
        row.insert("entries", entries);
    });
    refuse("duplicate scan entry uid", assemble(forged), BackupError::Damaged, "store:");
    refuse("scan entries not an array", setRow("scan_lists.json", 0, "entries", 3), BackupError::Damaged, "store:");
    refuse("unknown library type", setRow("imported_files.json", 0, "type", "exe"), BackupError::Damaged, "store:");
    forged = parts;
    with_store(forged, "imported_files.json", [](QJsonArray& rows) { rows.append(rows.at(0)); });
    refuse("duplicate library path", assemble(forged), BackupError::Damaged, "store:");
    refuse("range out of shape", setRow("signal-search-ranges.json", 0, "startMHz", "abc"), BackupError::Damaged,
           "store:");
}

void
refuse_prefs_and_avoids(const QByteArray& archive) {
    const Parts parts = split(archive);
    Parts forged = parts;
    forged.manifest.insert("prefs", QJsonArray());
    refuse("prefs not an object", assemble(forged), BackupError::Damaged, "prefs:");
    forged = parts;
    QJsonObject prefs = forged.manifest.value("prefs").toObject();
    prefs.insert("tuner/gainDb", QJsonArray{1});
    forged.manifest.insert("prefs", prefs);
    refuse("non-scalar setting", assemble(forged), BackupError::Damaged, "prefs:");
    forged = parts;
    prefs = forged.manifest.value("prefs").toObject();
    prefs.insert("ui/onboardingDone", true);
    prefs.insert("monitor/detailsExpanded", true);
    prefs.insert("listen/section", "scanLists");
    prefs.insert("ui/compactView", true);
    prefs.insert("evil/key", QJsonArray{1});
    // Issue #800 (spec 4.8): the map's keys are this device's; an edited backup that carries them restores none.
    prefs.insert("map/tilesEnabled", true);
    prefs.insert("map/tileUrl", "https://tiles.example.org/{z}/{x}/{y}.png?key=secret");
    prefs.insert("map/tileAttribution", "Example tiles");
    prefs.insert("map/viewport", "{\"latE7\":225000000,\"lonE7\":450000000,\"zoomE3\":12000}");
    prefs.insert("map/ageFilter", 900);
    forged.manifest.insert("prefs", prefs);
    const auto parsed = dsd_qt::backup::backup_parse_archive(assemble(forged), dsd_qt::json_store_root());
    expect("unknown and device-local settings are dropped",
           parsed.error == BackupError::None && !parsed.prefs.contains("ui/onboardingDone")
               && !parsed.prefs.contains("monitor/detailsExpanded") && !parsed.prefs.contains("listen/section")
               && !parsed.prefs.contains("ui/compactView") && !parsed.prefs.contains("evil/key")
               && parsed.prefs.value("rr/username") == "scanner");
    for (const char* key :
         {"map/tilesEnabled", "map/tileUrl", "map/tileAttribution", "map/viewport", "map/ageFilter"}) {
        expect(qPrintable(QStringLiteral("a backup's %1 is dropped").arg(QLatin1String(key))),
               !parsed.prefs.contains(QLatin1String(key)));
    }

    for (const auto& value : {QJsonValue(0), QJsonValue(-1), QJsonValue(4294967296.0), QJsonValue(1.5),
                              QJsonValue("156800000"), QJsonValue(QJsonArray())}) {
        forged = parts;
        forged.manifest.insert("avoids", QJsonArray{value});
        refuse("bad avoid frequency", assemble(forged), BackupError::Damaged, "avoids:");
    }
    QJsonArray many;
    for (int i = 1; i <= 1025; ++i) {
        many.append(i);
    }
    forged = parts;
    forged.manifest.insert("avoids", many);
    refuse("too many avoids", assemble(forged), BackupError::Damaged, "avoids:");
    forged.manifest.insert("avoids", QJsonArray{4294967295.0});
    expect("largest avoid frequency is kept",
           dsd_qt::backup::backup_parse_archive(assemble(forged), dsd_qt::json_store_root()).avoids
               == QList<quint32>({4294967295U}));
    // Issue #828: an edited backup's repeated avoid is kept once, in its first place, and counted once.
    forged.manifest.insert("avoids", QJsonArray{162550000, 156800000, 162550000});
    const auto repeated = dsd_qt::backup::backup_parse_archive(assemble(forged), dsd_qt::json_store_root());
    expect("a repeated avoid is kept once", repeated.error == BackupError::None
                                                && repeated.avoids == QList<quint32>({162550000U, 156800000U})
                                                && repeated.summary.avoids == 2);
    // The cap counts different frequencies, as the avoid store does: 1,024 of them and a repeat are taken.
    QJsonArray full;
    for (int i = 1; i <= DSD_SEARCH_MAX_AVOIDS; ++i) {
        full.append(i);
    }
    full.append(1);
    forged.manifest.insert("avoids", full);
    const auto capped = dsd_qt::backup::backup_parse_archive(assemble(forged), dsd_qt::json_store_root());
    expect("1,024 different avoids and a repeat are taken", capped.error == BackupError::None
                                                                && capped.avoids.size() == DSD_SEARCH_MAX_AVOIDS
                                                                && capped.summary.avoids == DSD_SEARCH_MAX_AVOIDS);
}

QByteArray
set_row(const Parts& parts, const char* store, int row, const char* key, const QJsonValue& value) {
    Parts edited = parts;
    with_row(edited, store, row, [&](QJsonObject& object) { object.insert(QLatin1String(key), value); });
    return assemble(edited);
}

/* Whether a file lies in a bundle is a clash question, answered on folded paths: imports/Bundles/<id>/ and
 * imports/bundleſ/<id>/ are imports/bundles/<id>/ on case-insensitive storage. */
void
refuse_folded_bundle_paths(const Parts& parts, const Fixture& f) {
    const QString root = dsd_qt::json_store_root();
    const QJsonArray library = parts.manifest.value("stores").toObject().value("imported_files.json").toArray();
    const int chanRow = row_where(library, "path", f.chan);
    const int groupRow = row_where(library, "path", f.groups);
    const QString id = f.chanRoot.mid(f.chanRoot.lastIndexOf('/') + 1);
    for (const QString& variant :
         {QStringLiteral("imports/Bundles/"), QStringLiteral("imports/bundle") + QChar(0x017F) + QLatin1Char('/')}) {
        const QString file = variant + id + "/x.csv";
        Parts beside = parts;
        add_file(beside, file, "DEC,Mode,Name,Tag\n1,A,x,y\n");
        with_row(beside, "imported_files.json", groupRow,
                 [&](QJsonObject& row) { row.insert("path", root + '/' + file); });
        refuse(qPrintable("row file in a folded variant of another row's bundle: " + variant), assemble(beside),
               BackupError::Damaged, "typed: a library file lies in another row's bundle");
    }
    // A row's own file under a case variant of its own root is outside that root on case-sensitive storage.
    const QString file = "imports/Bundles/" + id + "/x.csv";
    Parts own = parts;
    add_file(own, file, "x\n");
    with_row(own, "imported_files.json", chanRow, [&](QJsonObject& row) { row.insert("path", root + '/' + file); });
    refuse("own bundled file under a case variant of its root", assemble(own), BackupError::Damaged,
           "typed: a bundled file lies outside its row's bundle");
}

void
refuse_bundle_roots(const Parts& parts, const Fixture& f) {
    const QString root = dsd_qt::json_store_root();
    const QJsonArray library = parts.manifest.value("stores").toObject().value("imported_files.json").toArray();
    const int chanRow = row_where(library, "path", f.chan);
    const int groupRow = row_where(library, "path", f.groups);
    const int bandplanRow = row_where(library, "path", f.bandplan);
    const char* notOwned = "typed: a bundle root is not an owned bundle directory";
    refuse("bundle root is imports/bundles",
           set_row(parts, "imported_files.json", chanRow, "bundleRoot", root + "/imports/bundles"),
           BackupError::Damaged, notOwned);
    refuse("bundle root is imports", set_row(parts, "imported_files.json", chanRow, "bundleRoot", root + "/imports"),
           BackupError::Damaged, notOwned);
    refuse("bundle root is the data root", set_row(parts, "imported_files.json", chanRow, "bundleRoot", root),
           BackupError::Damaged, notOwned);
    refuse("bundle root name not owned",
           set_row(parts, "imported_files.json", chanRow, "bundleRoot", root + "/imports/bundles/not owned"),
           BackupError::Damaged, notOwned);
    // Roots that hold carried files and overlap no other row: only the owned-directory rule refuses them.
    Parts badName = parts;
    add_file(badName, "imports/bundles/bad name/0.csv", "x\n");
    with_row(badName, "imported_files.json", groupRow,
             [&](QJsonObject& row) { row.insert("bundleRoot", root + "/imports/bundles/bad name"); });
    refuse("bundle root with a non-owned name", assemble(badName), BackupError::Damaged, notOwned);
    Parts outside = parts;
    add_file(outside, "imports/sub/0.csv", "x\n");
    with_row(outside, "imported_files.json", groupRow,
             [&](QJsonObject& row) { row.insert("bundleRoot", root + "/imports/sub"); });
    refuse("bundle root outside imports/bundles", assemble(outside), BackupError::Damaged, notOwned);
    refuse("bundle root without carried files",
           set_row(parts, "imported_files.json", groupRow, "bundleRoot", root + "/imports/bundles/empty-root"),
           BackupError::Damaged, "typed: a bundle root holds no carried file");
    // On case-sensitive storage imports/bundles/ABC is not the directory holding imports/bundles/abc/0.csv.
    Parts caseRoot = parts;
    add_file(caseRoot, "imports/bundles/abc/0.csv", "x\n");
    with_row(caseRoot, "imported_files.json", groupRow,
             [&](QJsonObject& row) { row.insert("bundleRoot", root + "/imports/bundles/ABC"); });
    refuse("bundle root differing in case from its files", assemble(caseRoot), BackupError::Damaged,
           "typed: a bundle root holds no carried file");
    Parts spare = parts;
    add_file(spare, "imports/bundles/spare/0.csv", "x\n");
    with_row(spare, "imported_files.json", chanRow,
             [&](QJsonObject& row) { row.insert("bundleRoot", root + "/imports/bundles/spare"); });
    refuse("bundle root not holding its row's bundled file", assemble(spare), BackupError::Damaged,
           "typed: a bundled file lies outside its row's bundle");
    Parts overlap = parts;
    with_row(overlap, "imported_files.json", groupRow, [&](QJsonObject& row) { row.insert("bundleRoot", f.chanRoot); });
    refuse("two rows share a bundle root", assemble(overlap), BackupError::Damaged,
           "typed: two library rows share a bundle root");
    // Two roots that differ only by case hold distinct files, yet a case-insensitive filesystem merges them.
    Parts caseTwins = parts;
    add_file(caseTwins, "imports/bundles/caseroot/0.csv", "x\n");
    add_file(caseTwins, "imports/bundles/CASEROOT/1.csv", "y\n");
    with_row(caseTwins, "imported_files.json", groupRow,
             [&](QJsonObject& row) { row.insert("bundleRoot", root + "/imports/bundles/caseroot"); });
    with_row(caseTwins, "imported_files.json", bandplanRow,
             [&](QJsonObject& row) { row.insert("bundleRoot", root + "/imports/bundles/CASEROOT"); });
    refuse("two rows' bundle roots differ only by case", assemble(caseTwins), BackupError::Damaged,
           "typed: two library rows share a bundle root");
    // A row without a bundle of its own whose file lies in another row's bundle: removing that row would delete it.
    QString companion;
    for (const auto& value : parts.manifest.value("files").toArray()) {
        const QString path = root + '/' + value.toObject().value("path").toString();
        if (path.startsWith(f.chanRoot + '/') && path != f.chan) {
            companion = path;
        }
    }
    expect("channel bundle carries a companion", !companion.isEmpty());
    refuse("row file inside another row's bundle", set_row(parts, "imported_files.json", groupRow, "path", companion),
           BackupError::Damaged, "typed: a library file lies in another row's bundle");
    refuse_folded_bundle_paths(parts, f);
}

/* Every carried file must be one a later restore counts as configuration and replaces: named exactly by a path field
 * or inside a claimed bundle, as a case-sensitive filesystem lays it out. */
void
refuse_uncovered_files(const Parts& parts, const Fixture& f) {
    const QString root = dsd_qt::json_store_root();
    const char* uncovered = "typed: a carried file is named by no path field and lies in no bundle";
    Parts extra = parts;
    add_file(extra, "imports/extra.csv");
    refuse("a carried file nothing names", assemble(extra), BackupError::Damaged, uncovered);
    with_row(extra, "saved_systems.json", 0,
             [&](QJsonObject& row) { row.insert("srcCsvPath", root + "/imports/extra.csv"); });
    expect("the same file parses once a path field names it",
           dsd_qt::backup::backup_parse_archive(assemble(extra), root).error == BackupError::None);
    const QString chanBundle = f.chanRoot.mid(root.size() + 1);
    Parts inBundle = parts;
    add_file(inBundle, chanBundle + "/extra.csv");
    expect("a file inside a claimed bundle parses",
           dsd_qt::backup::backup_parse_archive(assemble(inBundle), root).error == BackupError::None);
    const QString upper = QStringLiteral("imports/bundles/") + chanBundle.mid(16).toUpper();
    expect("the bundle id has letters to fold", upper != chanBundle);
    Parts caseVariant = parts;
    add_file(caseVariant, upper + "/extra.csv");
    refuse("a file in a case variant of a claimed bundle", assemble(caseVariant), BackupError::Damaged, uncovered);
}

void
refuse_typed_paths(const QByteArray& archive, const Fixture& f) {
    const Parts parts = split(archive);
    const QString root = dsd_qt::json_store_root();
    const QJsonArray library = parts.manifest.value("stores").toObject().value("imported_files.json").toArray();
    const int groupRow = row_where(library, "path", f.groups);
    const auto setRow = [&](const char* store, int row, const char* key, const QJsonValue& value) {
        return set_row(parts, store, row, key, value);
    };
    refuse("system names a file outside the root", setRow("saved_systems.json", 0, "chanCsvPath", "/etc/passwd"),
           BackupError::Damaged, "typed:");
    refuse("system names an uncarried import",
           setRow("saved_systems.json", 0, "groupCsvPath", root + "/imports/other.csv"), BackupError::Damaged,
           "typed:");
    refuse("system names a carried file through ..",
           setRow("saved_systems.json", 0, "groupCsvPath", root + "/imports/x/../" + QFileInfo(f.groups).fileName()),
           BackupError::Damaged, "typed:");
    refuse("typed value is not a string", setRow("saved_systems.json", 0, "keyCsvPath", 5), BackupError::Damaged,
           "typed:");
    refuse("recording carried", setRow("saved_systems.json", 1, "filePath", root + "/imports/x.wav"),
           BackupError::Damaged, "typed:");
    refuse("scan list targets outside", setRow("scan_lists.json", 1, "targetsCsvPath", "/sdcard/targets.csv"),
           BackupError::Damaged, "typed:");
    refuse("profile key CSV outside imports",
           setRow("decryption_profiles.json", 0, "legacyCsvPath", root + "/decryption/x/keys.csv"),
           BackupError::Damaged, "typed:");
    refuse("profile mapping outside", setRow("decryption_profiles.json", 1, "mappingCsvPath", "/data/map.csv"),
           BackupError::Damaged, "typed:");
    refuse("profile vendor CSV outside", setRow("decryption_profiles.json", 0, "vendorCsvPath", "/data/vertex.csv"),
           BackupError::Damaged, "typed:");
    refuse("library row names an uncarried file", setRow("imported_files.json", groupRow, "path", root + "/x.csv"),
           BackupError::Damaged, "typed:");
    refuse("library row with an empty path", setRow("imported_files.json", groupRow, "path", ""), BackupError::Damaged,
           "typed: a library row names no file");
    refuse_bundle_roots(parts, f);
    refuse_uncovered_files(parts, f);
    Parts sourceRoot = parts;
    sourceRoot.manifest.insert("sourceRoots", QJsonArray{"/data/other"});
    const auto unrebased = dsd_qt::backup::backup_parse_archive(assemble(sourceRoot), "/restore/elsewhere/files");
    expect("values outside every source root are not rebased",
           unrebased.error == BackupError::Damaged && unrebased.detail.startsWith("typed:"));
    expect("the same archive rebases from its real roots",
           dsd_qt::backup::backup_parse_archive(assemble(parts), "/restore/elsewhere/files").error
               == BackupError::None);
}

/* Every decode flag the app's own producers write, taken from those producers wherever they are callable. */
QStringList
app_produced_decode_flags(TestHost& host) {
    // The wizard's decode chips (qml/Util.js DECODE_MODES), the older saves it still labels (LEGACY_DECODE_LABELS), the
    // "-f1 -mq" chip saved_systems_model.cpp migrates on load, and a scan list's frequency entries
    // (session_input_qt.cpp entry_system()): QML and file-local code a test cannot call, so listed here.
    QStringList flags{"",    "-ft", "-mq", "-fs", "-fi", "-fn", "-fm",    "-fd",
                      "-fy", "-fz", "-fT", "-fA", "-fM", "-f1", "-f1 -mq"};
    // The RadioReference generator, through the function the import calls, for every protocol and answer.
    for (int protocol = 0; protocol < DSD_RR_PROTO_UNSUPPORTED; ++protocol) {
        for (int bits = 0; bits < 8; ++bits) {
            const char* flag =
                dsd_rr_decode_flag(static_cast<dsd_rr_protocol>(protocol), bits & 1, (bits >> 1) & 1, (bits >> 2) & 1);
            if (flag != nullptr) {
                flags << QString::fromLatin1(flag);
            }
        }
    }
    // Signal search detections, through the model's own system builder.
    const dsd_qt::SignalSearchModel search(&host, nullptr);
    for (const char* protocol :
         {"P25", "DMR", "NXDN", "D-STAR", "NXDN48", "NXDN96", "dPMR", "M17", "YSF", "ProVoice"}) {
        flags << search.systemForHit({{"confirmed", true}, {"protocol", protocol}}, {}).value("decodeFlag").toString();
    }
    for (const bool am : {false, true}) {
        flags << search.systemForHit({{"confirmed", false}, {"am", am}}, {}).value("decodeFlag").toString();
    }
    flags.removeDuplicates();
    return flags;
}

/* A decode flag is split into the decoder's arguments like the extra arguments: one the app itself writes is a decode
 * choice, and one carrying any other token passes decoder options of its own (controller rulings R8, R10). */
void
test_decode_flag_standard(TestHost& host) {
    const QStringList produced = app_produced_decode_flags(host);
    for (const char* sample : {"-ft -^", "-mq -^", "-ft -Y", "-mq -Y", "-fs -Y", "-fh", "-fH", "-fe", "-fE", "-fp"}) {
        expect(qPrintable(QStringLiteral("producer writes '%1'").arg(QLatin1String(sample))),
               produced.contains(QLatin1String(sample)));
    }
    expect("the TETRA chip's -fT is standard",
           produced.contains(QLatin1String("-fT")) && dsd_qt::decode_flag_is_standard(QLatin1String("-fT")));
    for (const QString& flag : produced) {
        expect(qPrintable(QStringLiteral("app-produced flag is standard: '%1'").arg(flag)),
               dsd_qt::decode_flag_is_standard(flag) && dsd_qt::decode_flag_is_standard(" " + flag + "\t"));
        for (const char* extra : {"-w /sdcard/x.wav", "--rdio-api-key k", "-o pulse", "-Z"}) {
            const QString carrying = flag + QLatin1Char(' ') + QLatin1String(extra);
            expect(qPrintable(QStringLiteral("extra token counts: '%1'").arg(carrying)),
                   !dsd_qt::decode_flag_is_standard(carrying));
        }
    }
    for (const char* flag : {"-fx", "-f2", "-fq", "-fh344", "-f", "-ftt", "--fs", "-w", "-mqq", "-Y1", "^"}) {
        expect(qPrintable(QStringLiteral("unknown token counts: '%1'").arg(QLatin1String(flag))),
               !dsd_qt::decode_flag_is_standard(QLatin1String(flag)));
    }
}

void
test_decode_flag_counts(const QByteArray& archive) {
    const Parts parts = split(archive);
    const auto restored = [&](const QJsonValue& flag) {
        // Row 1 is the replay system, with no extra arguments of its own; row 0 has "-Z".
        return dsd_qt::backup::backup_parse_archive(set_row(parts, "saved_systems.json", 1, "decodeFlag", flag),
                                                    dsd_qt::json_store_root())
            .summary.systemsWithExtraArgs;
    };
    expect("an app-produced flag adds no extra options",
           restored("-fs") == 1 && restored("-mq") == 1 && restored("") == 1 && restored("-fs -Y") == 1
               && restored("-mq -^") == 1 && restored("-fE") == 1 && restored("-fT") == 1);
    expect("a flag carrying arguments counts", restored("-fs -w /sdcard/x.wav") == 2);
    expect("a flag carrying an unknown switch counts", restored("-fs -Y --rdio-api-key k") == 2);
    expect("an unmapped selector counts", restored("-fq") == 2);
    expect("a mapped selector no producer writes counts", restored("-fx") == 2 && restored("-f2") == 2);
    expect("a numeric flag counts as its text", restored(5) == 2);

    auto snapshot = dsd_qt::backup::backup_take_snapshot();
    QJsonArray systems = snapshot.stores.value("saved_systems.json");
    QJsonObject replay = systems.at(1).toObject();
    replay.insert("decodeFlag", "-ft --dmr-key 1");
    systems.replace(1, replay);
    snapshot.stores.insert("saved_systems.json", systems);
    const auto built = build(snapshot);
    expect("the export counts a decode flag carrying arguments",
           built.error == BackupError::None && built.summary.systemsWithExtraArgs == 2);
}

void
test_unknown_store_name() {
    QJsonArray rows{QJsonObject{{"uid", "a"}}};
    QString why;
    expect("an unknown store name is refused",
           !dsd_qt::backup::detail::validate_store("other.json", rows, &why) && !why.isEmpty());
}

void
test_passphrases() {
    using dsd_qt::backup::backup_passphrase_ok;
    const QString acute = QString(QChar(0x0301));
    expect("seven characters are too short", !backup_passphrase_ok("1234567"));
    expect("eight characters are enough", backup_passphrase_ok("12345678"));
    expect("NFD counts after composition", !backup_passphrase_ok("abcdef" + QStringLiteral("e") + acute));
    expect("composed character counts once", backup_passphrase_ok("abcdefg" + QStringLiteral("e") + acute));
    const QString emoji = QString::fromUcs4(U"\U0001F4FB");
    expect("a character of two UTF-16 units counts once",
           emoji.size() == 2 && !backup_passphrase_ok(emoji.repeated(7)) && backup_passphrase_ok(emoji.repeated(8)));
    const QString nfc = QStringLiteral("p") + QChar(0x00E4) + QStringLiteral("ssw") + QChar(0x00F6) + "rd-ok";
    const QString nfd = QStringLiteral("pa") + QChar(0x0308) + QStringLiteral("sswo") + QChar(0x0308) + "rd-ok";
    expect("NFC and NFD encode the same bytes",
           dsd_qt::backup::backup_passphrase_bytes(nfc) == dsd_qt::backup::backup_passphrase_bytes(nfd)
               && dsd_qt::backup::backup_passphrase_bytes(nfc) == nfc.toUtf8());
    // The normalized copy is wiped inside; the caller's string never is, whether normalized() shared it (already
    // NFC), built a new one (NFD) or the string is static data.
    const QString literal = QStringLiteral("static-passphrase");
    for (const QString& input : {nfc, nfd, literal}) {
        const QString before(input.constData(), input.size());
        const QByteArray bytes = dsd_qt::backup::backup_passphrase_bytes(input);
        const bool ok = backup_passphrase_ok(input);
        expect(qUtf8Printable(QStringLiteral("the caller's passphrase stays as it was: %1").arg(before)),
               input == before && ok && bytes == before.normalized(QString::NormalizationForm_C).toUtf8());
    }
    int status = -100;
    const QByteArray sealed = dsd_qt::backup::backup_seal("DNBA payload", nfc, test_kdf(), &status);
    expect("NFC seal", status == DSD_BACKUP_OK);
    expect("NFD opens an NFC seal",
           dsd_qt::backup::backup_open(sealed, nfd, &status) == "DNBA payload" && status == DSD_BACKUP_OK);
    expect("not a sealed backup",
           dsd_qt::backup::backup_open("plain text", nfc, &status).isEmpty() && status == DSD_BACKUP_ERR_NOT_BACKUP);

    using dsd_qt::backup::backup_error_from_seal_status;
    expect("status mapping", backup_error_from_seal_status(DSD_BACKUP_ERR_NOT_BACKUP) == BackupError::NotBackup
                                 && backup_error_from_seal_status(DSD_BACKUP_ERR_FORMAT) == BackupError::Damaged
                                 && backup_error_from_seal_status(DSD_BACKUP_ERR_VERSION) == BackupError::NewerVersion
                                 && backup_error_from_seal_status(DSD_BACKUP_ERR_AUTH) == BackupError::WrongPassphrase
                                 && backup_error_from_seal_status(DSD_BACKUP_ERR_TOO_LARGE) == BackupError::TooLarge
                                 && backup_error_from_seal_status(DSD_BACKUP_ERR_PARAMS) == BackupError::Damaged
                                 && backup_error_from_seal_status(DSD_BACKUP_ERR_INTERNAL) == BackupError::Io
                                 && backup_error_from_seal_status(DSD_BACKUP_OK) == BackupError::None);
    // A restore's open: past a parsed header, an argument or OpenSSL failure is this phone's, not the file's.
    using dsd_qt::backup::backup_error_from_open_status;
    expect("open status mapping",
           backup_error_from_open_status(DSD_BACKUP_ERR_INTERNAL) == BackupError::StagingFailed
               && backup_error_from_open_status(DSD_BACKUP_ERR_ARGS) == BackupError::StagingFailed
               && backup_error_from_open_status(DSD_BACKUP_ERR_AUTH) == BackupError::WrongPassphrase
               && backup_error_from_open_status(DSD_BACKUP_ERR_NOT_BACKUP) == BackupError::NotBackup
               && backup_error_from_open_status(DSD_BACKUP_ERR_FORMAT) == BackupError::Damaged
               && backup_error_from_open_status(DSD_BACKUP_ERR_VERSION) == BackupError::NewerVersion
               && backup_error_from_open_status(DSD_BACKUP_ERR_PARAMS) == BackupError::Damaged
               && backup_error_from_open_status(DSD_BACKUP_ERR_TOO_LARGE) == BackupError::TooLarge
               && backup_error_from_open_status(DSD_BACKUP_OK) == BackupError::None);
    expect("error names", dsd_qt::backup::backup_error_name(BackupError::WrongPassphrase) == "WrongPassphrase"
                              && dsd_qt::backup::backup_error_name(BackupError::SessionActive) == "SessionActive");
    expect("a file that changed during an export has its own name, not an I/O failure",
           dsd_qt::backup::backup_error_name(BackupError::SourceChanged) == "SourceChanged");
    expect("a restore this phone could not prepare has its own name, not an I/O failure",
           dsd_qt::backup::backup_error_name(BackupError::StagingFailed) == "StagingFailed");
}

/* @p sealed with the big-endian field at @p offset (@p bytes wide) set to @p value. */
QByteArray
with_header_field(QByteArray sealed, int offset, int bytes, quint64 value) {
    for (int i = 0; i < bytes; ++i) {
        sealed[offset + i] = static_cast<char>(value >> (8 * (bytes - 1 - i)));
    }
    return sealed;
}

/* What Restore says for @p sealed, by the passphrase it was sealed under. */
BackupError
restore_error(const QByteArray& sealed, const QString& passphrase) {
    int status = DSD_BACKUP_OK;
    dsd_qt::backup::backup_open(sealed, passphrase, &status);
    return dsd_qt::backup::backup_error_from_open_status(status);
}

/* B7: a file that starts like a backup is damaged, never "not a backup"; version 0 is damaged, never "newer". */
void
test_restore_names_damaged_backups() {
    const QString pass = QStringLiteral("correct horse battery");
    int status = -100;
    const QByteArray sealed = dsd_qt::backup::backup_seal("DNBA payload", pass, test_kdf(), &status);
    expect("seal a backup to damage", status == DSD_BACKUP_OK && sealed.startsWith("DSDNEOBK"));

    expect("an intact backup opens", restore_error(sealed, pass) == BackupError::None);
    expect("a backup one byte short is damaged",
           restore_error(sealed.left(sealed.size() - 1), pass) == BackupError::Damaged);
    expect("a backup cut inside its header is damaged", restore_error(sealed.left(20), pass) == BackupError::Damaged);
    expect("a backup one byte long is damaged", restore_error(sealed + 'x', pass) == BackupError::Damaged);
    expect("a version 0 backup is damaged",
           restore_error(with_header_field(sealed, 8, 2, 0), pass) == BackupError::Damaged);
    expect("a backup with reserved bytes set is damaged",
           restore_error(with_header_field(sealed, 56, 8, 1), pass) == BackupError::Damaged);
    expect("a version 2 backup is newer",
           restore_error(with_header_field(sealed, 8, 2, 2), pass) == BackupError::NewerVersion);
    const QByteArray csv = read_file(example("group.csv"));
    expect("CSV bytes are not a backup", !csv.isEmpty() && restore_error(csv, pass) == BackupError::NotBackup);
    expect("an empty file is not a backup", restore_error(QByteArray(), pass) == BackupError::NotBackup);
}

void
test_incoming_classification() {
    using dsd_qt::backup::classify_incoming;
    using dsd_qt::backup::IncomingKind;
    using dsd_qt::backup::kMaxSealedBytes;
    int status = -100;
    const QByteArray sealed =
        dsd_qt::backup::backup_seal("DNBA payload", QStringLiteral("correct horse battery"), test_kdf(), &status);
    expect("seal a backup to classify", status == DSD_BACKUP_OK);
    const qint64 size = sealed.size();
    const QByteArray header = sealed.left(DSD_BACKUP_HEADER_BYTES);
    const QByteArray csv = read_file(example("group.csv"));
    expect("read a CSV example", csv.size() > DSD_BACKUP_HEADER_BYTES);

    expect("a whole backup", classify_incoming(sealed, size) == IncomingKind::Backup);
    expect("a backup's header and length", classify_incoming(header, size) == IncomingKind::Backup);
    expect("a backup one byte short", classify_incoming(header, size - 1) == IncomingKind::DamagedBackup);
    expect("a backup one byte long", classify_incoming(header, size + 1) == IncomingKind::DamagedBackup);
    expect("a backup of unknown length", classify_incoming(header, -1) == IncomingKind::DamagedBackup);
    expect("a header cut short", classify_incoming(header.left(40), size) == IncomingKind::DamagedBackup);
    expect("the magic alone, length unknown", classify_incoming(header.left(8), -1) == IncomingKind::DamagedBackup);
    expect("version 0", classify_incoming(with_header_field(header, 8, 2, 0), size) == IncomingKind::DamagedBackup);
    expect("reserved bytes set",
           classify_incoming(with_header_field(header, 56, 8, 1), size) == IncomingKind::DamagedBackup);
    expect("unusable key parameters",
           classify_incoming(with_header_field(header, 11, 1, 30), size) == IncomingKind::DamagedBackup);

    const QByteArray newer = with_header_field(header, 8, 2, 2);
    expect("version 2", classify_incoming(newer, size) == IncomingKind::NewerBackup);
    expect("version 2 of unknown length", classify_incoming(newer, -1) == IncomingKind::NewerBackup);
    expect("version 2 over the cap, as Restore refuses it",
           classify_incoming(newer, kMaxSealedBytes + 1) == IncomingKind::TooLargeBackup);
    expect("version 2 at the cap", classify_incoming(newer, kMaxSealedBytes) == IncomingKind::NewerBackup);

    const QByteArray huge = with_header_field(header, 48, 8, quint64{DSD_BACKUP_MAX_PAYLOAD_BYTES} + 1U);
    expect("a payload over the cap", classify_incoming(huge, size) == IncomingKind::TooLargeBackup);
    expect("a payload over the cap, length unknown", classify_incoming(huge, -1) == IncomingKind::TooLargeBackup);
    expect("a file over the cap", classify_incoming(header, kMaxSealedBytes + 1) == IncomingKind::TooLargeBackup);
    expect("a damaged file over the cap",
           classify_incoming(with_header_field(header, 56, 8, 1), kMaxSealedBytes + 1) == IncomingKind::TooLargeBackup);

    expect("CSV bytes", classify_incoming(csv.left(DSD_BACKUP_HEADER_BYTES), csv.size()) == IncomingKind::NotBackup);
    expect("CSV bytes over the cap", classify_incoming(csv, kMaxSealedBytes + 1) == IncomingKind::NotBackup);
    expect("CSV bytes of unknown length", classify_incoming(csv, -1) == IncomingKind::NotBackup);
    expect("an empty file", classify_incoming(QByteArray(), 0) == IncomingKind::NotBackup);
    expect("seven magic bytes", classify_incoming(header.left(7), -1) == IncomingKind::NotBackup);

    using dsd_qt::backup::incoming_kind_name;
    expect("kind names", incoming_kind_name(IncomingKind::Backup) == "backup"
                             && incoming_kind_name(IncomingKind::NewerBackup) == "newerBackup"
                             && incoming_kind_name(IncomingKind::DamagedBackup) == "damagedBackup"
                             && incoming_kind_name(IncomingKind::TooLargeBackup) == "tooLargeBackup"
                             && incoming_kind_name(IncomingKind::NotBackup) == "other");
}

void
test_host_document_copies() {
    TestHost host;
    expect("base host cannot quit", !host.quitApp());
    expect("base host has no out-of-process engine", !host.engineBusy());
    // A picked document is read through the base document transport's local copy (#831), one request at a time.
    dsd_qt::DocumentImportTransport reads;
    QTemporaryDir dir;
    const QByteArray payload(1000, 'b');
    const QString source = dir.filePath("source.dsdbak");
    expect("write copy source", write_file(source, payload));

    const QString fromUrl = dir.filePath("from-url.bin");
    expect("file:// reference copies", reads.copy(1, QUrl::fromLocalFile(source).toString(), fromUrl, payload.size())
                                               == dsd_qt::DecoderHost::DocumentCopied
                                           && read_file(fromUrl) == payload);
    expect("copy is private", dsd_test_qt_owner_only(fromUrl));
    const QString fromPath = dir.filePath("from-path.bin");
    expect("plain path copies",
           reads.copy(1, source, fromPath, payload.size() + 5) == dsd_qt::DecoderHost::DocumentCopied
               && read_file(fromPath) == payload);
    const QString capped = dir.filePath("capped.bin");
    expect("one byte over the cap is too large",
           reads.copy(1, source, capped, payload.size() - 1) == dsd_qt::DecoderHost::DocumentTooLarge);
    expect("too large leaves no destination", !QFileInfo::exists(capped));
#ifdef Q_OS_LINUX
    // procfs reports no size, so only the cap counted while copying can refuse it.
    const QString proc = QStringLiteral("/proc/self/status");
    expect("procfs source reports no size", QFileInfo(proc).isFile() && QFileInfo(proc).size() == 0);
    const QString streamed = dir.filePath("streamed.bin");
    expect("the cap is counted while copying",
           reads.copy(1, proc, streamed, 16) == dsd_qt::DecoderHost::DocumentTooLarge);
    expect("a cap met while copying leaves no destination", !QFileInfo::exists(streamed));
    expect("an unsized source within the cap copies",
           reads.copy(1, proc, streamed, 1 << 20) == dsd_qt::DecoderHost::DocumentCopied
               && QFileInfo(streamed).size() > 16);
#endif
    const QString failed = dir.filePath("failed.bin");
    expect("missing source fails",
           reads.copy(1, dir.filePath("absent"), failed, 10) == dsd_qt::DecoderHost::DocumentFailed);
    expect("opaque reference fails", reads.copy(1, "content://x/y", failed, 10) == dsd_qt::DecoderHost::DocumentFailed);
    expect("failure leaves no destination", !QFileInfo::exists(failed));
    // A destination this device cannot write is its own failure, not the document's.
    const QString nowhere = dir.filePath("no-such-dir/copy.bin");
    expect("a destination that cannot be opened is a local failure",
           reads.copy(1, source, nowhere, payload.size()) == dsd_qt::DecoderHost::DocumentLocalFailed
               && !QFileInfo::exists(nowhere));
    const QString locked = dir.filePath("locked");
    expect("make the directory to lock", QDir().mkpath(locked));
    DsdTestDeniedAccess lock(locked, DsdTestDeniedAccess::Access::Write);
    expect("a locked directory", lock.applied());
    QFile probe(locked + "/probe");
    if (probe.open(QIODevice::WriteOnly)) {
        DSD_FPRINTF(stderr, "note: directory permissions are not enforced here; locked-destination case skipped\n");
    } else {
        expect("a destination in a directory it cannot write to is a local failure",
               reads.copy(1, source, locked + "/copy.bin", payload.size()) == dsd_qt::DecoderHost::DocumentLocalFailed
                   && !QFileInfo::exists(locked + "/copy.bin"));
    }
    expect("the directory is unlocked", lock.restore());

    const QString saved = dir.filePath("saved.dsdbak");
    expect("copy to a file:// document",
           host.copyFileToDocument(source, QUrl::fromLocalFile(saved).toString()) && read_file(saved) == payload);
    const QString plain = dir.filePath("plain.dsdbak");
    expect("copy to a plain path", host.copyFileToDocument(source, plain) && read_file(plain) == payload);
    const QString none = dir.filePath("none.dsdbak");
    expect("missing export fails", !host.copyFileToDocument(dir.filePath("absent"), none) && !QFileInfo::exists(none));
    expect("opaque document fails", !host.copyFileToDocument(source, "content://x/y"));
}

/** The terminal program knows each store and a waiting restore by its name, and makes no first library beside one. What
 *  the user of this computer has does not count. */
void
test_terminal_leaves_old_lists_to_the_window() {
    const QTemporaryDir dir;
    const auto asked = [&dir]() {
        const std::string config = dir.filePath(QStringLiteral("config")).toStdString();
        return dsd_library::sign_of_window(dir.path().toStdString(), config, {config}).reason;
    };
    expect("the terminal may make the first library beside no store", asked() == DSD_APP_LISTS_NO_REASON);
    for (const QString& store : dsd_qt::backup::backup_store_names()) {
        QFile file(dir.filePath(store));
        expect("a store is put there", file.open(QIODevice::WriteOnly));
        file.close();
        expect(qPrintable("the terminal knows " + store), asked() == DSD_APP_LISTS_WINDOW_STORES);
        expect("and it goes", file.remove());
    }
    expect("a restore is put there", QDir(dir.path()).mkdir(QLatin1String(dsd_qt::backup::detail::kPendingDirName)));
    expect("the terminal knows a waiting restore", asked() == DSD_APP_LISTS_RESTORE_WAITS);
}

} // namespace

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    /* Isolated, disposable storage - nothing this test writes may touch a real profile (same arrangement as
     * test_ui_qt_persistence). */
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QLatin1String(kRootMarker)
                                         + QString::number(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dataDir != dsd_qt::json_store_root()) {
        DSD_FPRINTF(stderr, "the data root is not the app data directory\n");
        return 1;
    }
    remove_tree(dataDir);
    QDir().mkpath(dataDir);

    test_json_store_root();
    test_typed_path_table();
    test_terminal_leaves_old_lists_to_the_window();
    test_unknown_store_name();
    test_passphrases();
    test_restore_names_damaged_backups();
    test_incoming_classification();
    test_host_document_copies();
    test_startup_clears_missing_library_paths_twice();
    test_startup_prune_keeps_a_user_file_site();
#ifndef _WIN32
    test_startup_keeps_paths_it_cannot_check();
#endif
    test_startup_cleanup_moves_a_system_pin_to_its_group();
    {
        TestHost host;
        const Fixture fixture = populate(host);
        test_round_trip(fixture);
        test_saved_tetra_system_round_trip();
        test_foreign_root();
        const auto base = dsd_qt::backup::backup_build_archive(dsd_qt::backup::backup_take_snapshot(), nullptr);
        expect("base archive builds", base.error == BackupError::None);
        expect("base archive parses",
               dsd_qt::backup::backup_parse_archive(base.archive, dataDir).error == BackupError::None);
        test_export_writes_a_neutral_root();
        test_source_roots_of_other_systems(base.archive);
        test_strip_compiled(base.archive);
        test_old_lists_keep_their_bytes();
        // The cases below forge rows that name files of this data root, which is what an older export wrote.
        const QByteArray local = from_root(base.archive, dataDir);
        expect("an older version's archive parses",
               dsd_qt::backup::backup_parse_archive(local, dataDir).error == BackupError::None);
        refuse_archive_layout(local);
        refuse_file_table(local);
        refuse_store_shapes(local);
        refuse_prefs_and_avoids(local);
        refuse_typed_paths(local, fixture);
        test_decode_flag_standard(host);
        test_decode_flag_counts(base.archive);
        test_export_repairs();
        test_repaired_scan_uid_survives_export();
        test_receiver_choice_round_trips();
        test_export_drops_foreign_bundle(fixture);
        test_export_folded_bundle_paths(fixture);
        test_build_caps_and_cancel();
        test_sanitize();
        test_carry_by_reference(host, fixture);
        test_carry_cross_bundle_reference();
        test_unreadable_store_refuses_export();
        test_unreadable_avoids_refuse_export();
    }
    dsd_app_signal_search_store_close();

    remove_tree(dataDir);
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "OK\n");
    return 0;
}
