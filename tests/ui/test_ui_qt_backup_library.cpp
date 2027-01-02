// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A backup made from the library that the programs share (backup_library.h): what is in it, that the restore of a program
 * on its own lists takes it, and what becomes of it when another real program changes something meanwhile. One case for
 * each argument; "--second <part> <folder> <word>" is how a case starts this program again. */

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
#include <QObject>
#include <QSet>
#include <QSettings>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantMap>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/import_record.h>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "../test_support/qt_test_paths.h"
#include "../test_support/second_process.h"
#include "../test_support/test_env.h"
#include "app_prefs.h"
#include "backup_apply.h"
#include "backup_model.h"
#include "decryption_profiles_model.h"
#include "first_library.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "platform_path.h"
#include "qt_fs_fixtures.h"
#include "record_table.h"
#include "recording_folder_host.h"
#include "recording_tidy_host.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "settings_path.h"
#include "withheld_file.h"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

using dsd_qt::platform_path;
using dsd_qt::backup::BackupError;
using dsd_qt::backup::BuildResult;
using dsd_qt::backup::ParseResult;
using dsd_qt::backup::Snapshot;

namespace {

void
expect(bool ok, const char* file, int line, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "%s:%d: %s\n", file, line, what);
        std::abort();
    }
}

#define CHECK(condition) expect(!!(condition), __FILE__, __LINE__, #condition)

constexpr const char* kSystem = "0a0b0c0d-0000-4000-8000-000000000001";
constexpr const char* kSecondSystem = "0a0b0c0d-0000-4000-8000-000000000002";
constexpr const char* kList = "0a0b0c0d-0000-4000-8000-000000000003";
/* Names the config folder in the path of a record. */
constexpr const char* kFolderVariable = "DSD_NEO_TEST_CONFIG_FOLDER";
constexpr const char* kPlainMap = "channel,frequency_hz,mode\n1,461000000,dmr\n";
constexpr const char* kGroups = "DEC,Mode,Name,Tag\n1,A,x,y\n";

int run(int argc, char** argv);

/* ---- The folders ---- */

std::string g_word; /* the second program's last argument */

/* The folder that both programs know, whose name comes from the environment in this system's own letters. */
QString
folder() {
    return QDir::fromNativeSeparators(QFile::decodeName(host_dir()));
}

QString
place(const QString& name) {
    return folder() + QLatin1Char('/') + name;
}

/* Not in ASCII alone, as a user's name need not be. */
QString
config(const QString& name = QString()) {
    return place(QString::fromUtf8("Eigene K\xC3\xB6nfig")) + (name.isEmpty() ? QString() : QLatin1Char('/') + name);
}

void
write(const QString& path, const QByteArray& bytes) {
    CHECK(QDir().mkpath(QFileInfo(path).absolutePath()));
    QFile file(path);
    CHECK(file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
}

QByteArray
bytes_of(const QString& path) {
    QFile file(path);
    CHECK(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

QByteArray
example(const char* name) {
    return bytes_of(QStringLiteral(DSD_NEO_TEST_EXAMPLES_DIR "/") + QLatin1String(name));
}

/* An import with its record below the config folder. */
void
put_import(const QString& name, const QByteArray& text, const QByteArray& record) {
    write(config(QStringLiteral("imports/") + name), text);
    write(config(QStringLiteral("imports/") + name + QStringLiteral(".rr")), record);
}

void
put_store(const char* name, const QJsonDocument& content) {
    write(config(QStringLiteral("library/") + QLatin1String(name)), content.toJson(QJsonDocument::Compact));
}

/* ---- The other program ---- */

bool
await_mark(const std::string& name) {
    return dsd_test_mark_await(host_dir(), name.c_str()) == 0;
}

void
set_mark(const std::string& name) {
    CHECK(dsd_test_mark_set(host_dir(), name.c_str()) == 0);
}

/* Another program. It is started before this one has threads or shares its files, which fork() would hand on, and does
 * its part when it is told to. */
class Second {
  public:
    Second(const char* part, std::string word) : m_word(std::move(word)) {
        const char* const args[] = {"--second", part, host_dir(), m_word.c_str(), nullptr};
        m_process = dsd_test_process_start(run, args);
        CHECK(m_process != nullptr);
    }

    /* Has it do its part, and waits until that is done. */
    void
    acts() const {
        set_mark(m_word);
        CHECK(await_mark(m_word + "-acted"));
    }

    void
    ends() {
        set_mark(m_word + "-end");
        CHECK(dsd_test_process_wait(std::exchange(m_process, nullptr)) == 0);
    }

  private:
    std::string m_word;
    dsd_test_process* m_process = nullptr;
};

int
done_until_the_end() {
    set_mark(g_word + "-acted");
    CHECK(await_mark(g_word + "-end"));
    return 0;
}

/* Puts @p text at the import @p name, over the one that is there. */
void
replace_import(const QString& name, const char* text, const char* shown) {
    const QByteArray path = platform_path(config(QStringLiteral("imports/") + name));
    dsd_app_import_entry entry;
    const bool there = dsd_app_import_read(path.constData(), &entry) == DSD_APP_IMPORT_VALID;
    dsd_import_record record = {};
    if (there) {
        record = entry.record;
    } else {
        DSD_SNPRINTF(record.rr.kind, sizeof record.rr.kind, "%s", "group");
    }
    dsd_import_record_set_name(&record, shown);
    const dsd_app_import_wanted wanted = {text, std::strlen(text), &record, nullptr};
    dsd_app_import_change* const change = dsd_app_import_change_new();
    CHECK(change != nullptr);
    CHECK(dsd_app_import_put_record(change, path.constData(), there ? &entry : nullptr, &wanted)
          == DSD_APP_IMPORT_CHANGE_DONE);
    CHECK(dsd_app_import_commit(change, nullptr) == DSD_APP_IMPORT_CHANGE_DONE);
    dsd_app_import_change_free(change);
}

void
remove_import(const QString& name) {
    const QByteArray path = platform_path(config(QStringLiteral("imports/") + name));
    dsd_app_import_entry entry;
    CHECK(dsd_app_import_read(path.constData(), &entry) == DSD_APP_IMPORT_VALID);
    dsd_app_import_change* const change = dsd_app_import_change_new();
    CHECK(change != nullptr && dsd_app_import_take_away_entry(change, &entry) == DSD_APP_IMPORT_CHANGE_DONE);
    CHECK(dsd_app_import_commit(change, nullptr) == DSD_APP_IMPORT_CHANGE_DONE);
    dsd_app_import_change_free(change);
}

int
as_terminal(const std::function<void()>& change) {
    CHECK(await_mark(g_word));
    CHECK(dsd_managed_share(platform_path(config()).constData(), "terminal program") == DSD_MANAGED_SHARED);
    change();
    return done_until_the_end();
}

int
part_change() {
    return as_terminal([]() {
        replace_import(QStringLiteral("groups.csv"), "DEC,Mode,Name,Tag\n9,A,changed,y\n",
                       ("changed by " + g_word).c_str());
    });
}

int
part_add() {
    return as_terminal([]() { replace_import(QStringLiteral("added.csv"), kGroups, "added"); });
}

int
part_remove() {
    return as_terminal([]() { remove_import(QStringLiteral("groups.csv")); });
}

/* Another version of the companion alone, beside the same map and record, which no program does but a hand can. */
int
part_companion() {
    CHECK(await_mark(g_word));
    write(config(QStringLiteral("imports/bundles/b1/keys.csv")), "keyid,value\n03,ABCDEF\n");
    return done_until_the_end();
}

int
part_add_system() {
    return as_terminal([]() {
        dsd_library::Library library(DSD_TEST_TURN_LIMIT_MS);
        CHECK(library.load() == dsd_library::Status::Ok);
        dsd_library::Row draft;
        draft.mark = library.mark();
        const std::string name = "\"Site B\"";
        draft.fields[u"name"].assign(name.begin(), name.end());
        CHECK(library.add(dsd_library::Store::Systems, draft).status == dsd_library::Status::Ok);
    });
}

int
part_hold_lock() {
    CHECK(await_mark(g_word));
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_file_lock_take(platform_path(config(QStringLiteral("library.lock"))).constData(), 0, 0U, &lock)
          == DSD_FILE_LOCK_OK);
    const int rc = done_until_the_end();
    dsd_file_lock_release(lock);
    return rc;
}

/* ---- This program ---- */

/* The window on the library, whose content the case has put there. */
void
start() {
    static int argc = 1;
    static char name[] = "backup-library";
    static char* argv[] = {name, nullptr};
    static const std::unique_ptr<QCoreApplication> app = std::make_unique<QCoreApplication>(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(
        QStringLiteral("dsd-neo-backup-library-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    CHECK(QDir().mkpath(dsd_qt::json_store_root()));
}

void
start_on_library() {
    start();
    const std::string folder = platform_path(config()).toStdString();
    dsd_library::StartRequest request;
    request.config_dir = folder;
    request.program = "window";
    CHECK(dsd_library::start(request, nullptr).source == DSD_APP_LISTS_LIBRARY);
    CHECK(dsd_managed_current_mode() == DSD_MANAGED_SHARED);
}

/* The library folder with its mark and its stores, for start() to find. */
void
make_library() {
    CHECK(QDir().mkpath(config(QStringLiteral("library"))) && QDir().mkpath(config(QStringLiteral("imports"))));
    for (const char* const store : {"saved_systems", "scan_lists", "decryption_profiles"}) {
        write(config(QStringLiteral("library/%1.json").arg(QLatin1String(store))), "[]");
    }
    write(config(QStringLiteral("library/settings.json")), "{}");
    write(config(QStringLiteral("library/mark")), "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d");
}

BuildResult
build(const Snapshot& snapshot, const std::function<void(const BuildResult&)>& built = {}) {
    BuildResult result = dsd_qt::backup::backup_build_archive(snapshot, nullptr, built);
    if (result.error != BackupError::None) {
        DSD_FPRINTF(stderr, "  build: %s: %s\n", qUtf8Printable(dsd_qt::backup::backup_error_name(result.error)),
                    qUtf8Printable(result.detail));
    }
    return result;
}

ParseResult
parse(const QByteArray& archive) {
    ParseResult parsed = dsd_qt::backup::backup_parse_archive(archive, QDir::rootPath() + QStringLiteral("restored"));
    if (parsed.error != BackupError::None) {
        DSD_FPRINTF(stderr, "  parse: %s\n", qUtf8Printable(parsed.detail));
    }
    CHECK(parsed.error == BackupError::None);
    return parsed;
}

QJsonObject
manifest_of(const QByteArray& archive) {
    const auto at = [&archive](int i) { return static_cast<int>(static_cast<unsigned char>(archive.at(4 + i))); };
    const int length = (at(0) << 24) | (at(1) << 16) | (at(2) << 8) | at(3);
    return QJsonDocument::fromJson(archive.mid(8, length)).object();
}

QJsonObject
row_named(const QJsonArray& rows, const QString& name) {
    QJsonObject found;
    for (const auto& row : rows) {
        if (row.toObject().value(QLatin1String("name")).toString() == name) {
            CHECK(found.isEmpty());
            found = row.toObject();
        }
    }
    return found;
}

QJsonArray
imports_of(const ParseResult& parsed) {
    return parsed.stores.value(QLatin1String(dsd_qt::backup::kImportedFilesStore));
}

QByteArray
bytes_in(const ParseResult& parsed, const QByteArray& archive, const QString& path) {
    for (const auto& file : parsed.files) {
        if (file.path == path) {
            return archive.mid(file.offset, file.size);
        }
    }
    return QByteArrayLiteral("(none)");
}

/* ---- What a library can have ---- */

struct KindCase {
    const char* kind;
    const char* type;
    const char* file;
    QByteArray text;
};

/* The seven kinds that have no companions. */
std::vector<KindCase>
plain_kinds() {
    return {{"group", "group", "groups.csv", example("group.csv")},
            {"iden", "p25Bandplan", "bandplan.csv", example("p25_bandplan.csv")},
            {"src", "src", "radios.csv", example("src.csv")},
            {"keysDec", "keysDec", "keys-dec.csv", example("multi_key.csv")},
            {"keysHex", "keysHex", "keys-hex.csv", example("multi_key_hex.csv")},
            {"vertex", "vertexKeys", "vertex.csv", "key_hex,keystream_spec\n1234567891,8:F0\n"},
            {"tgkeys", "dmrTgKeys", "tg-keys.csv", example("dmr_tg_key_map.csv")}};
}

constexpr const char* kFetchedRecord =
    "kind = chan\nsid = 7\nsite_ids = 11,12\npartial_enc_as_de = 0\nsystem_name = S\xC3\xBC"
    "d\nsite_label = Site A\nimported_at = 1700000000\nprotocol = dmr_tier3\n"
    "tune_hz = 451012500\ntrunking = 1\nscan_list = 0\nsimulcast = 0\nesk = 1\n"
    "encryption_policy = 1\nrows = 1 0\nname = S\xC3\xBC"
    "d \xE2\x80\x94 Site A chan.csv\n";

void
put_imports() {
    for (const KindCase& kind : plain_kinds()) {
        put_import(QLatin1String(kind.file), kind.text,
                   QByteArray("kind = ") + kind.kind + "\nsid = 0\nimported_at = 1600000000\n");
    }
    put_import(QStringLiteral("site chan.csv"), kPlainMap, kFetchedRecord);
    put_import(QStringLiteral("bundles/b1/map.csv"),
               "channel,frequency_hz,mode,keys_hex_csv\n1,461000000,dmr,keys.csv\n",
               "kind = chan\nsid = 0\nbundle = b1\nname = my map\nrows = 1 0\n");
    write(config(QStringLiteral("imports/bundles/b1/keys.csv")), "keyid,value\n02,ABCDE\n");
    put_import(
        QStringLiteral("bundles/b2/targets.csv"),
        "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\none,p25-trunk,851012500,tmap.csv,250,,\n",
        "kind = targets\nsid = 0\nbundle = b2\n");
    write(config(QStringLiteral("imports/bundles/b2/tmap.csv")), "channel,frequency,mode\n1,851012500,p25\n");
}

QString
import_path(const char* name) {
    return config(QStringLiteral("imports/")) + QLatin1String(name);
}

/* Every shared setting, each with another value than its default where the reader has one. */
QJsonObject
library_settings() {
    QJsonObject settings;
    int port = 1300;
    for (const QString& key : dsd_qt::AppPrefs::sharedKeys()) {
        settings.insert(key, key.endsWith(QLatin1String("/port")) ? QJsonValue(port++)
                                                                  : QJsonValue(QStringLiteral("of ") + key));
    }
    settings.insert(QStringLiteral("decode/relaxedCrc"), true);
    settings.insert(QStringLiteral("decode/hangtimeSec"), 2.5);
    settings.insert(QStringLiteral("tuner/gainDb"), 31);
    settings.insert(QStringLiteral("listen/lastStartedCompanions"), QJsonArray{kList});
    settings.insert(QStringLiteral("search/ranges"),
                    QJsonDocument::fromJson(R"([{"name":"Marine","startMHz":"156.000000","endMHz":"162.000000",
        "stepNum":25000,"stepDen":1,"bandwidth":12500,"digital":0,"gain":0,"sensitivity":10,"minimum":-60,"squelchMode":0,
        "squelchMargin":10,"squelchLevel":-60,"probe":3,"visit":0}])")
                        .array());
    return settings;
}

/* Nine kinds of imports, two of them with companions, and records that name each. */
void
put_all() {
    make_library();
    put_imports();
    const QString by_variable = QStringLiteral("$%1/imports/groups.csv").arg(QLatin1String(kFolderVariable));
    put_store("saved_systems.json",
              QJsonDocument(QJsonArray{QJsonObject{{"uid", kSystem},
                                                   {"name", "Site A"},
                                                   {"sourceType", "usb"},
                                                   {"freqMhz", "451.0125"},
                                                   {"decodeFlag", "-fs"},
                                                   {"trunking", true},
                                                   {"addedBy", "terminal"},
                                                   {"ofANewerVersion", QJsonObject{{"a", 1}}},
                                                   {"chanCsvPath", import_path("bundles/b1/map.csv")},
                                                   {"groupCsvPath", by_variable},
                                                   {"keyCsvPath", import_path("keys-hex.csv")},
                                                   {"keyCsvHex", true},
                                                   {"p25BandplanCsvPath", import_path("bandplan.csv")},
                                                   {"srcCsvPath", import_path("radios.csv")}},
                                       QJsonObject{{"uid", kSecondSystem},
                                                   {"name", "Capture"},
                                                   {"sourceType", "file"},
                                                   {"filePath", place(QStringLiteral("capture.wav"))},
                                                   {"groupCsvPath", place(QStringLiteral("elsewhere.csv"))}}}));
    put_store("scan_lists.json",
              QJsonDocument(QJsonArray{QJsonObject{{"uid", kList},
                                                   {"name", "Targets"},
                                                   {"targetSource", "csv"},
                                                   {"targetsCsvPath", import_path("bundles/b2/targets.csv")}}}));
    put_store("decryption_profiles.json",
              QJsonDocument(QJsonArray{QJsonObject{{"uid", "p1"},
                                                   {"label", "Map"},
                                                   {"protocol", "dmr"},
                                                   {"mode", "automatic"},
                                                   {"keySource", "csv"},
                                                   {"legacyCsvPath", import_path("keys-dec.csv")},
                                                   {"mappingCsvPath", import_path("tg-keys.csv")},
                                                   {"compiled", QJsonObject{{"keyCsvPath", config()}}},
                                                   {"runtimeRef", "r1"}},
                                       QJsonObject{{"uid", "p2"},
                                                   {"label", "Vendor"},
                                                   {"protocol", "dmr"},
                                                   {"mode", "vendor"},
                                                   {"vendorCsvPath", import_path("vertex.csv")}}}));
    put_store("settings.json", QJsonDocument(library_settings()));
    write(place(QStringLiteral("elsewhere.csv")), kGroups);
    CHECK(dsd_test_setenv(kFolderVariable, platform_path(config()).constData(), 1) == 0);
}

/* A map with a companion and a list. */
void
put_few() {
    make_library();
    put_import(QStringLiteral("groups.csv"), kGroups, "kind = group\nsid = 0\nname = first\n");
    put_import(QStringLiteral("bundles/b1/map.csv"),
               "channel,frequency_hz,mode,keys_hex_csv\n1,461000000,dmr,keys.csv\n",
               "kind = chan\nsid = 0\nbundle = b1\n");
    write(config(QStringLiteral("imports/bundles/b1/keys.csv")), "keyid,value\n02,ABCDE\n");
    put_store("saved_systems.json",
              QJsonDocument(QJsonArray{
                  QJsonObject{{"uid", kSystem}, {"name", "Site A"}, {"groupCsvPath", import_path("groups.csv")}}}));
}

/* The stores of the window alone, which a library has nothing to do with: one of them is damaged. */
void
put_old_stores() {
    write(dsd_qt::json_store_path(QStringLiteral("saved_systems.json")), "[{\"name\":\"Old\"}]");
    write(dsd_qt::json_store_path(QStringLiteral("scan_lists.json")), "[{");
    CHECK(dsd_qt::AppPrefs::replacePortable({{QStringLiteral("rr/username"), QStringLiteral("old")},
                                             {QStringLiteral("ui/appearance"), 1},
                                             {QStringLiteral("search/historyRows"), 20000}}));
}

/* ---- The cases: what is in a backup ---- */

/* Everything that names no folder of this computer. */
void
check_paths(const QByteArray& archive) {
    const QJsonObject manifest = manifest_of(archive);
    CHECK(manifest.value(QLatin1String("sourceRoots")).toArray() == QJsonArray{"/dsd-neo"});
    const QByteArray text = QJsonDocument(manifest).toJson();
    CHECK(!text.contains(config().toUtf8()) && !text.contains(folder().toUtf8()) && !text.contains(kFolderVariable));
    int paths = 0;
    const QJsonObject stores = manifest.value(QLatin1String("stores")).toObject();
    for (const QString& store : stores.keys()) {
        for (const auto& value : dsd_qt::backup::typed_path_values(store, stores.value(store).toArray())) {
            CHECK(value.value.startsWith(QLatin1String("/dsd-neo/imports/")));
            paths++;
        }
    }
    CHECK(paths == 10 + 2 + 9); // imports, their bundles, fields of records
}

void
check_imports(const ParseResult& parsed) {
    const QJsonArray rows = imports_of(parsed);
    CHECK(rows.size() == 10);
    QSet<QString> types;
    for (const auto& row : rows) {
        types.insert(row.toObject().value(QLatin1String("type")).toString());
    }
    const QStringList known = dsd_qt::ImportedFilesModel::knownTypes();
    CHECK(types == QSet<QString>(known.cbegin(), known.cend()));
    for (const KindCase& kind : plain_kinds()) {
        const QJsonObject row = row_named(rows, QLatin1String(kind.file));
        CHECK(row.value(QLatin1String("type")) == QLatin1String(kind.type));
        CHECK(row.value(QLatin1String("importedAt")) == 1600000000);
        CHECK(row.value(QLatin1String("accepted")).toInt() > 0); // counted now
        CHECK(row.value(QLatin1String("origin")) == QString() && !row.contains(QLatin1String("rrRecipe")));
    }
    const QJsonObject fetched = row_named(rows, QString::fromUtf8("S\xC3\xBC"
                                                                  "d \xE2\x80\x94 Site A chan.csv"));
    const QJsonObject wanted{{"name", fetched.value(QLatin1String("name"))},
                             {"path", fetched.value(QLatin1String("path"))},
                             {"type", "chan"},
                             {"importedAt", 1700000000},
                             {"accepted", 1},
                             {"skipped", 0},
                             {"origin", "radioreference"},
                             {"rrSid", 7},
                             {"rrKind", "chan"},
                             {"rrSiteIds", "11,12"},
                             {"rrPartialEnc", false},
                             {"rrEncryptionPolicy", 1},
                             {"bundleRoot", ""},
                             {"rrRecipe", QJsonObject{{"protocol", "dmr_tier3"},
                                                      {"tuneHz", 451012500},
                                                      {"trunking", true},
                                                      {"scanList", false},
                                                      {"simulcast", false},
                                                      {"esk", true},
                                                      {"systemName", QString::fromUtf8("S\xC3\xBC"
                                                                                       "d")},
                                                      {"siteLabel", "Site A"}}}};
    if (fetched != wanted) {
        DSD_FPRINTF(stderr, "  %s\n", QJsonDocument(fetched).toJson().constData());
    }
    CHECK(fetched == wanted);
    CHECK(fetched.value(QLatin1String("path")).toString().endsWith(QLatin1String("restored/imports/site chan.csv")));
    CHECK(row_named(rows, QStringLiteral("my map"))
              .value(QLatin1String("bundleRoot"))
              .toString()
              .endsWith(QLatin1String("/imports/bundles/b1")));
}

void
check_records(const ParseResult& parsed) {
    const QJsonArray systems = parsed.stores.value(QLatin1String(dsd_qt::backup::kSavedSystemsStore));
    const QJsonObject system = row_named(systems, QStringLiteral("Site A"));
    CHECK(systems.size() == 2 && system.value(QLatin1String("uid")) == QLatin1String(kSystem));
    CHECK(!system.contains(QLatin1String("addedBy")) && system.contains(QLatin1String("ofANewerVersion")));
    CHECK(
        system.value(QLatin1String("groupCsvPath")).toString().endsWith(QLatin1String("restored/imports/groups.csv")));
    const QJsonArray profiles = parsed.stores.value(QLatin1String(dsd_qt::backup::kDecryptionProfilesStore));
    CHECK(profiles.size() == 2 && !profiles.at(0).toObject().contains(QLatin1String("compiled")));
    CHECK(parsed.stores.value(QLatin1String(dsd_qt::backup::kScanListsStore)).size() == 1);
    CHECK(parsed.summary.notIncluded == QStringList{QStringLiteral("Capture: elsewhere.csv")});
}

/* The settings: 29 are the library's, and what the window has under their names is not looked at. */
void
check_settings(const ParseResult& parsed) {
    const QJsonObject stored = library_settings();
    const QStringList shared = dsd_qt::AppPrefs::sharedKeys();
    CHECK(shared.size() == 29);
    for (const QString& key : shared) {
        CHECK(QJsonValue::fromVariant(parsed.prefs.value(key)) == stored.value(key));
    }
    CHECK(parsed.prefs.value(QStringLiteral("ui/appearance")).toInt() == 1);
    CHECK(parsed.prefs.value(QStringLiteral("search/historyRows")).toInt() == 20000);
    CHECK(parsed.prefs.size() == 31);
    CHECK(row_named(parsed.stores.value(QLatin1String(dsd_qt::backup::kSignalSearchRangesStore)),
                    QStringLiteral("Marine"))
              .size()
          > 1);
}

int
case_whole() {
    put_all();
    start_on_library();
    put_old_stores();
    CHECK(dsd_qt::backup::backup_unreadable_files().isEmpty()); // the damaged one is nobody's now
    const Snapshot snapshot = dsd_qt::backup::backup_take_snapshot();
    CHECK(QFileInfo(snapshot.root).canonicalFilePath() == QFileInfo(config()).canonicalFilePath());
    const BuildResult built = build(snapshot);
    CHECK(built.error == BackupError::None);
    const ParseResult parsed = parse(built.archive);
    check_paths(built.archive);
    check_imports(parsed);
    check_records(parsed);
    check_settings(parsed);
    CHECK(parsed.files.size() == 12); // no record beside a file
    for (const auto& file : parsed.files) {
        CHECK(bytes_in(parsed, built.archive, file.path) == bytes_of(config(file.path)));
    }
    return 0;
}

/* The keys that AppPrefs has for shared are those that the library reads, but for the two that no backup has as a
 * setting. */
int
case_shared_keys() {
    QSet<QString> read;
    for (const auto& line : dsd_library::settings_table()) {
        read.insert(QString::fromStdU16String(line.key));
    }
    CHECK(read.remove(QStringLiteral("search/ranges")) && read.remove(QStringLiteral("listen/lastStartedCompanions")));
    const QStringList shared = dsd_qt::AppPrefs::sharedKeys();
    CHECK(read == QSet<QString>(shared.cbegin(), shared.cend()));
    const QStringList portable = dsd_qt::AppPrefs::portableKeys();
    CHECK(QSet<QString>(portable.cbegin(), portable.cend()).contains(read) && portable.size() == 40);
    return 0;
}

/* What the window gives to the first library: its shared settings, read there as here, and none of its own. */
int
case_settings_for_library() {
    start();
    dsd_qt::AppPrefs prefs;
    prefs.setLastStartedKind(QStringLiteral("scan"));
    prefs.setLastStartedUid(kList);
    prefs.setLastStartedCompanions({QStringLiteral("m"), QStringLiteral("n")});
    prefs.setHangtimeSec(3.5);
    prefs.setRelaxedCrc(true);
    prefs.setSkipEncrypted(false);
    prefs.setGainDb(17);
    prefs.setExtraArgs(QStringLiteral("-X \"a b\""));
    prefs.setRrUsername(QStringLiteral("somebody"));
    prefs.setMetricUnits(!prefs.metricUnits());
    dsd_library::Fields fields;
    CHECK(dsd_qt::settings_for_library(&fields));
    const dsd_library::StoredSettings read = dsd_library::read_settings(fields);
    CHECK(read.last_started_kind == u"scan" && read.last_started_uid == QString(kList).toStdU16String());
    CHECK(read.last_started_companions == std::vector<dsd_library::Text>({u"m", u"n"}));
    CHECK(read.hangtime_sec > 3.4 && read.hangtime_sec < 3.6 && read.relaxed_crc && !read.skip_encrypted);
    CHECK(read.gain_db == 17 && read.extra_args == u"-X \"a b\"" && read.rr_username == u"somebody");
    QStringList known = dsd_qt::AppPrefs::sharedKeys();
    known.append(QStringLiteral("listen/lastStartedCompanions"));
    CHECK(fields.size() == 9);
    for (const auto& field : fields) {
        CHECK(known.contains(QString::fromStdU16String(field.first)));
    }
    return 0;
}

/* A settings file that is there and cannot be read now is not one without settings. */
int
case_settings_unread() {
    start();
    const QTemporaryDir other; /* where no QSettings of this program has read yet */
    CHECK(other.isValid());
    const QString file = other.path() + QLatin1Char('/') + dsd_qt::AppPrefs::settingsOrganization() + QLatin1Char('/')
                         + dsd_qt::AppPrefs::settingsApplication() + QStringLiteral(".ini");
    write(file, "[tuner]\ngainDb=17\n");
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, other.path());
    if (dsd_test_withhold(platform_path(file).constData()) == 0) {
        DSD_FPRINTF(stderr, "NOT CHECKED: settings that cannot be read: this user may read every file\n");
        return 77;
    }
    dsd_library::Fields fields;
    const bool told = dsd_qt::settings_for_library(&fields);
    dsd_test_give_back();
    CHECK(!told && fields.empty());
    return 0;
}

/* The window's own lists become the first library when no restore waits, with its settings, and stay as they are. */
int
case_first_library() {
    start();
    const QString stored = dsd_qt::json_store_path(QStringLiteral("imports/groups.csv"));
    const QString store = dsd_qt::json_store_path(QStringLiteral("saved_systems.json"));
    const QByteArray systems =
        QJsonDocument(QJsonArray{QJsonObject{{"name", "Old"}, {"uid", kSystem}, {"groupCsvPath", stored}}}).toJson();
    write(stored, kGroups);
    write(store, systems);
    write(dsd_qt::json_store_path(QStringLiteral("imported_files.json")),
          QJsonDocument(QJsonArray{QJsonObject{{"path", stored}, {"name", "groups.csv"}, {"type", "group"}}}).toJson());
    dsd_qt::AppPrefs prefs;
    prefs.setGainDb(17);
    const QString settings = dsd_qt::settings_file_path(QSettings::IniFormat, dsd_qt::AppPrefs::settingsOrganization(),
                                                        dsd_qt::AppPrefs::settingsApplication());
    write(settings + QStringLiteral(".unreadable-1"), "?");
    dsd_library::WindowBrought brought;
    const std::string folder = platform_path(config()).toStdString();
    for (const auto waits : {dsd_qt::backup::ApplyOutcome::Deferred, dsd_qt::backup::ApplyOutcome::Stuck}) {
        CHECK(dsd_qt::first_library_request(folder, true, waits, true, false, &brought).may_make().reason
              == DSD_APP_LISTS_RESTORE_WAITS);
    }
    const auto request =
        dsd_qt::first_library_request(folder, true, dsd_qt::backup::ApplyOutcome::Applied, true, false, &brought);
    dsd_library::Library library;
    const dsd_library::Started started = dsd_library::start(request, &library);
    CHECK(started.source == DSD_APP_LISTS_LIBRARY && started.made == DSD_APP_LISTS_MADE);
    CHECK(brought.systems == 1 && brought.files == 1
          && dsd_library::read_settings(library.rows(dsd_library::Store::Settings).at(0).fields).gain_db == 17);
    CHECK(library.damage().unsets_limit && library.damage().all.at(0).kept == "dsd-neo-app.ini.unreadable-1");
    const auto rows = library.rows(dsd_library::Store::Systems);
    const QString path = QString::fromStdU16String(dsd_library::read_system(rows.at(0).fields).group_csv);
    /* macOS names a file with the marks of its letters on their own, where Qt puts both in one. */
    const QString imports = QFileInfo(config()).canonicalFilePath() + QStringLiteral("/imports/");
    CHECK(
        rows.size() == 1
        && path.normalized(QString::NormalizationForm_C).startsWith(imports.normalized(QString::NormalizationForm_C)));
    CHECK(bytes_of(path) == kGroups && bytes_of(stored) == kGroups && bytes_of(store) == systems);
    return 0;
}

/* What older versions refuse is not in the backup, and is named. */
int
case_older_readers() {
    make_library();
    put_import(QStringLiteral("groups.csv"), kGroups,
               "kind = group\nsid = 7\nencryption_policy = 9\npartial_enc_as_de = 1\n");
    put_import(QStringLiteral("newer.csv"), kGroups, "kind = other\nsid = 0\nname = Of a newer version\n");
    put_import(QStringLiteral("bundles/b.1/map.csv"), kPlainMap, "kind = chan\nsid = 0\nbundle = b.1\nname = dotted\n");
    put_import(QStringLiteral("names.csv"), kGroups,
               "kind = group\nsid = 7\nsystem_name = A\nprotocol = ofTomorrow\ntune_hz = 1\n");
    put_store("settings.json", QJsonDocument(QJsonObject{{"rr/username", QJsonArray{"a", "b"}},
                                                         {"receiver/choice", QJsonObject()},
                                                         {"of/tomorrow", 1},
                                                         {"tuner/ppm", 3}}));
    start_on_library();
    const BuildResult built = build(dsd_qt::backup::backup_take_snapshot());
    CHECK(built.error == BackupError::None);
    const ParseResult parsed = parse(built.archive);
    CHECK(parsed.summary.notIncluded
          == QStringList({QStringLiteral("dotted: companion files"), QStringLiteral("Imported file newer.csv")}));
    const QJsonArray rows = imports_of(parsed);
    CHECK(rows.size() == 3
          && row_named(rows, QStringLiteral("dotted")).value(QLatin1String("bundleRoot")) == QString());
    const QJsonObject groups = row_named(rows, QStringLiteral("groups.csv"));
    CHECK(groups.value(QLatin1String("rrPartialEnc")).toBool()
          && !groups.contains(QLatin1String("rrEncryptionPolicy")));
    CHECK(!row_named(rows, QStringLiteral("names.csv")).contains(QLatin1String("rrRecipe"))); // no known protocol
    CHECK(parsed.prefs
          == QVariantMap({{QStringLiteral("receiver/choice"), QString()}, {QStringLiteral("tuner/ppm"), 3}}));
    CHECK(!manifest_of(built.archive).value(QLatin1String("prefs")).toObject().contains(QLatin1String("of/tomorrow")));
    return 0;
}

int
case_linked_imports() {
    put_all();
    const QString imports = config(QStringLiteral("imports"));
    const QString real = place(QStringLiteral("on another disk"));
    CHECK(QDir().rename(imports, real));
    if (!dsd_test_qt_symlink(real, imports)) {
        return host_not_checked("links: none can be made here");
    }
    start_on_library();
    put_old_stores();
    const BuildResult built = build(dsd_qt::backup::backup_take_snapshot());
    CHECK(built.error == BackupError::None);
    const ParseResult parsed = parse(built.archive);
    check_paths(built.archive);
    check_imports(parsed);
    check_records(parsed);
    CHECK(parsed.files.size() == 12 && !QJsonDocument(manifest_of(built.archive)).toJson().contains("another disk"));
    return 0;
}

/* A file is found as those that open it find it, and what is said of one that is not carried is what the record says. */
int
case_paths() {
    make_library();
    const QString literal = QStringLiteral("$%1.csv").arg(QLatin1String(kFolderVariable));
    const QString hidden = QStringLiteral("$%1/").arg(QLatin1String(kFolderVariable));
    write(import_path("north.csv"), "as it is opened\n");
    write(config(QStringLiteral("imports/") + literal), "as it is written\n");
    write(import_path("target.csv"), kGroups);
    QStringList left_out{QStringLiteral("Site A: ") + hidden};
    if (dsd_test_qt_symlink(import_path("target.csv"), import_path("link.csv"))) {
        left_out.append(QStringLiteral("Site A: link.csv")); // which the decoder does not open
    }
    put_store("saved_systems.json", QJsonDocument(QJsonArray{QJsonObject{
                                        {"uid", kSystem},
                                        {"name", "Site A"},
                                        {"groupCsvPath", config(QStringLiteral("imports/") + literal)},
                                        {"keyCsvPath", hidden},
                                        {"srcCsvPath", left_out.size() > 1 ? import_path("link.csv") : QString()}}}));
    CHECK(dsd_test_setenv(kFolderVariable, "north", 1) == 0);
    start_on_library();
    const BuildResult built = build(dsd_qt::backup::backup_take_snapshot());
    CHECK(built.error == BackupError::None);
    const ParseResult parsed = parse(built.archive);
    CHECK(parsed.files.size() == 1
          && bytes_in(parsed, built.archive, QStringLiteral("imports/north.csv")) == "as it is opened\n");
    CHECK(parsed.summary.notIncluded == left_out);
    return 0;
}

/* The records of the imports are left out, also where a system names one, and nothing else because of its name or because
 * a link in the place of a record leads there. */
int
case_records() {
    put_few();
    write(config(QStringLiteral("imports/bundles/b1/revision/notes.rr")), "mine");
    QStringList left_out;
    if (dsd_test_qt_symlink(config(QStringLiteral("imports/bundles/b1/keys.csv")), import_path("broken.rr"))) {
        left_out.append(QStringLiteral("Imported file broken"));
    }
    left_out.append(QStringLiteral("Site A: groups.csv.rr"));
    put_store("saved_systems.json",
              QJsonDocument(QJsonArray{
                  QJsonObject{{"uid", kSystem}, {"name", "Site A"}, {"groupCsvPath", import_path("groups.csv.rr")}}}));
    start_on_library();
    const BuildResult built = build(dsd_qt::backup::backup_take_snapshot());
    CHECK(built.error == BackupError::None);
    const ParseResult parsed = parse(built.archive);
    CHECK(parsed.files.size() == 4 && parsed.summary.notIncluded == left_out);
    CHECK(bytes_in(parsed, built.archive, QStringLiteral("imports/bundles/b1/revision/notes.rr")) == "mine");
    CHECK(bytes_in(parsed, built.archive, QStringLiteral("imports/bundles/b1/keys.csv")).contains("ABCDE"));
    return 0;
}

/* A file in the place of the folder: there are no bundles, and the other imports can be listed. */
int
case_no_bundles() {
    make_library();
    put_import(QStringLiteral("groups.csv"), kGroups, "kind = group\nsid = 0\n");
    write(import_path("bundles"), "no folder");
    start_on_library();
    const BuildResult built = build(dsd_qt::backup::backup_take_snapshot());
    CHECK(built.error == BackupError::None && built.summary.libraryFiles == 1);
    return 0;
}

/* ---- The cases: the restore of a program on its own lists ---- */

constexpr const char* kArchive = "archive";

/* The second program of case_restored(), a phone say: today's restore, function by function, and the models that load
 * what it brought. */
int
part_restore() {
    CHECK(await_mark(g_word));
    start();
    CHECK(dsd_library::source() == DSD_APP_LISTS_OLD);
    const QString root = dsd_qt::json_store_root();
    const QByteArray archive = bytes_of(place(QLatin1String(kArchive)));
    const ParseResult parsed = dsd_qt::backup::backup_parse_archive(archive, root);
    CHECK(parsed.error == BackupError::None);
    const QString staging = dsd_qt::backup::staging_dir_for_job(QStringLiteral("job"));
    CHECK(staging == root + QStringLiteral("/restore-staging-job"));
    QString error;
    dsd_qt::backup::Summary staged;
    CHECK(dsd_qt::backup::stage_restore(root, parsed, archive, staging, &error, &staged));
    CHECK(staged.libraryFiles == 10); // each file passes the check of an import
    CHECK(dsd_qt::backup::promote_staging(staging) && dsd_qt::backup::commit_pending());
    CHECK(dsd_qt::backup::apply_pending_restore({}).outcome == dsd_qt::backup::ApplyOutcome::Applied);

    const dsd_qt::ImportedFilesModel library(nullptr);
    CHECK(library.rowCount() == 10);
    const dsd_qt::SavedSystemsModel systems;
    const dsd_qt::ScanListsModel lists;
    const dsd_qt::DecryptionProfilesModel profiles;
    CHECK(systems.rowCount() == 2 && lists.rowCount() == 1 && profiles.rowCount() == 2);
    const QString map = systems.get(0).value(QStringLiteral("chanCsvPath")).toString();
    CHECK(map == root + QStringLiteral("/imports/bundles/b1/map.csv") && QFileInfo::exists(map));
    CHECK(library.get(library.rowForPath(map)).value(QStringLiteral("bundleRoot"))
          == root + QStringLiteral("/imports/bundles/b1"));
    CHECK(QFileInfo::exists(root + QStringLiteral("/imports/bundles/b1/keys.csv")));
    CHECK(lists.get(0).value(QStringLiteral("targetsCsvPath")).toString()
          == root + QStringLiteral("/imports/bundles/b2/targets.csv"));
    CHECK(library.fromRadioReference(library.rowForPath(root + QStringLiteral("/imports/site chan.csv"))));
    CHECK(dsd_qt::AppPrefs().gainDb() == 31);
    return done_until_the_end();
}

/* Under tests/ui/second_window_check.py, for the second program has Qt as well. */
int
case_restored() {
    put_all();
    start_on_library();
    put_old_stores();
    const BuildResult built = build(dsd_qt::backup::backup_take_snapshot());
    CHECK(built.error == BackupError::None);
    write(place(QLatin1String(kArchive)), built.archive);
    DSD_FPRINTF(stdout, "second\trestore\tphone\t%s\n", platform_path(folder()).constData()); // as the script reads it
    CHECK(std::fflush(stdout) == 0);
    set_mark("phone");
    set_mark("phone-end");
    CHECK(await_mark("phone-result"));
    CHECK(bytes_of(place(QStringLiteral("phone-result"))) == "0");
    return 0;
}

/* ---- The cases: another program changes something ---- */

/* A backup in which @p other does its part, once before the first file is read and once after the last. What it comes to
 * is handed to @p check, which finds everything as it is then. */
void
changed_by(const char* part, const std::function<void(const ParseResult& parsed, const QByteArray& archive)>& check,
           bool late) {
    put_few();
    Second other(part, "other");
    start_on_library();
    const Snapshot snapshot = dsd_qt::backup::backup_take_snapshot();
    if (!late) {
        other.acts();
    }
    int builds = 0;
    const BuildResult built = build(snapshot, [&](const BuildResult&) {
        builds++;
        if (late && builds == 1) {
            other.acts();
        }
    });
    CHECK(built.error == BackupError::None && builds == 2);
    check(parse(built.archive), built.archive);
    other.ends();
}

template <bool Late>
int
case_changed() {
    changed_by(
        "change",
        [](const ParseResult& parsed, const QByteArray& archive) {
            // The name of the record and the bytes of the file are of one version.
            CHECK(row_named(imports_of(parsed), QStringLiteral("changed by other")).value(QLatin1String("type"))
                  == QLatin1String("group"));
            CHECK(bytes_in(parsed, archive, QStringLiteral("imports/groups.csv")).contains("changed"));
        },
        Late);
    return 0;
}

template <bool Late>
int
case_added() {
    changed_by(
        "add",
        [](const ParseResult& parsed, const QByteArray& archive) {
            CHECK(imports_of(parsed).size() == 3 && !row_named(imports_of(parsed), QStringLiteral("added")).isEmpty());
            CHECK(bytes_in(parsed, archive, QStringLiteral("imports/added.csv")) == kGroups);
        },
        Late);
    return 0;
}

template <bool Late>
int
case_removed() {
    changed_by(
        "remove",
        [](const ParseResult& parsed, const QByteArray&) {
            CHECK(imports_of(parsed).size() == 1);
            CHECK(parsed.summary.notIncluded == QStringList{QStringLiteral("Site A: groups.csv")});
        },
        Late);
    return 0;
}

int
case_companion() {
    changed_by(
        "companion",
        [](const ParseResult& parsed, const QByteArray& archive) {
            CHECK(bytes_in(parsed, archive, QStringLiteral("imports/bundles/b1/keys.csv")).contains("ABCDEF"));
        },
        true);
    return 0;
}

int
case_system_added() {
    changed_by(
        "add-system", [](const ParseResult& parsed, const QByteArray&) { CHECK(parsed.summary.systems == 2); }, true);
    return 0;
}

/* The third try is the last one. */
int
case_restless() {
    put_few();
    std::vector<Second> others;
    for (const char* word : {"one", "two", "three", "four", "five"}) {
        others.emplace_back("change", word);
    }
    start_on_library();
    std::size_t next = 0;
    int builds = 0;
    const BuildResult third = build(dsd_qt::backup::backup_take_snapshot(), [&](const BuildResult& result) {
        CHECK(result.archive.isDetached()); // nobody else has its bytes: wiping them leaves none behind
        if (++builds < 3) {
            others[next++].acts();
        }
    });
    CHECK(third.error == BackupError::None && builds == 3);
    CHECK(!row_named(imports_of(parse(third.archive)), QStringLiteral("changed by two")).isEmpty());

    builds = 0;
    const BuildResult never = build(dsd_qt::backup::backup_take_snapshot(), [&](const BuildResult&) {
        builds++;
        others[next++].acts();
    });
    CHECK(never.error == BackupError::SourceChanged && never.archive.isEmpty() && builds == 3 && next == others.size());
    for (Second& other : others) {
        other.ends();
    }
    return 0;
}

int
case_busy() {
    put_few();
    Second other("hold-lock", "other");
    start_on_library();
    other.acts();
    CHECK(dsd_qt::backup::backup_unreadable_files().isEmpty()); // busy is not unreadable
    const Snapshot snapshot = dsd_qt::backup::backup_take_snapshot();
    CHECK(snapshot.unreadable.isEmpty() && snapshot.stores.isEmpty());
    CHECK(build(snapshot).error == BackupError::SourceChanged);
    const std::atomic<bool> cancel{true};
    CHECK(dsd_qt::backup::backup_build_archive(snapshot, &cancel).cancelled); // before it waits for the lock again
    other.ends();
    const BuildResult built = build(snapshot);
    CHECK(built.error == BackupError::None && built.summary.systems == 1 && built.summary.libraryFiles == 2);
    return 0;
}

/* ---- The cases: what cannot be read ---- */

/* The check before the passphrase, the snapshot and the export all say @p names. */
void
expect_unreadable(const QStringList& names) {
    CHECK(dsd_qt::backup::backup_unreadable_files() == names);
    const Snapshot snapshot = dsd_qt::backup::backup_take_snapshot();
    CHECK(snapshot.unreadable == names);
    const BuildResult built = build(snapshot);
    CHECK(built.error == BackupError::Unreadable && built.unreadable == names && built.archive.isEmpty());
}

int
case_unreadable() {
    put_few();
    start_on_library();
    CHECK(build(dsd_qt::backup::backup_take_snapshot()).error == BackupError::None);
    put_store("scan_lists.json", QJsonDocument(QJsonObject()));
    write(config(QStringLiteral("library/settings.json")), "{\"rr/username\":");
    expect_unreadable({QStringLiteral("library/scan_lists.json"), QStringLiteral("library/settings.json")});
    CHECK(QFile::remove(config(QStringLiteral("library/scan_lists.json")))
          && QFile::remove(config(QStringLiteral("library/settings.json"))));
    expect_unreadable({QStringLiteral("library/scan_lists.json"), QStringLiteral("library/settings.json")});
    write(config(QStringLiteral("library/scan_lists.json")), "[]");
    write(config(QStringLiteral("library/settings.json")), "{}");
    CHECK(QDir().rename(config(QStringLiteral("imports")), config(QStringLiteral("moved"))));
    write(config(QStringLiteral("imports")), "no folder");
    expect_unreadable({QStringLiteral("imports")});
    CHECK(QFile::remove(config(QStringLiteral("imports")))
          && QDir().rename(config(QStringLiteral("moved")), config(QStringLiteral("imports"))));
    const Snapshot before = dsd_qt::backup::backup_take_snapshot();
    CHECK(QFile::rename(config(QStringLiteral("library/mark")), config(QStringLiteral("library/other"))));
    expect_unreadable({QStringLiteral("library")});
    // It became so after the snapshot: said by the build that reads it again.
    const BuildResult built = build(before);
    CHECK(built.error == BackupError::Unreadable && built.unreadable == QStringList{QStringLiteral("library")});
    return 0;
}

/* A number beyond a double, which the library keeps and Qt does not read: such a store is not an empty one. */
int
case_beyond_qt() {
    put_few();
    start_on_library();
    write(config(QStringLiteral("library/saved_systems.json")), "[{\"name\":\"Site A\",\"ofANewerVersion\":1e400}]");
    write(config(QStringLiteral("library/settings.json")), "{\"rr/username\":\"scanner\",\"ofANewerVersion\":1e400}");
    expect_unreadable({QStringLiteral("library/saved_systems.json"), QStringLiteral("library/settings.json")});
    return 0;
}

/* A folder in a bundle that cannot be listed, or lists names of which nobody can tell what they are: what is in it would be
 * missing without a word. Only the export goes there, not the window's thread. */
int
case_unlisted_folder() {
#ifdef Q_OS_WIN
    return host_not_checked("a folder that cannot be listed: that right cannot be given back for certain");
#else
    put_few();
    const QString revision = config(QStringLiteral("imports/bundles/b1/revision"));
    write(revision + QStringLiteral("/keys.csv"), "keyid,value\n02,ABCDE\n");
    start_on_library();
    const int held = open(platform_path(revision).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(held >= 0 && fchmod(held, 0300) == 0);
    const bool holds = QDir(revision).entryList(QDir::Files).isEmpty();
    for (const mode_t rights : {mode_t{0300}, mode_t{0600}}) {
        if (!holds) {
            break;
        }
        CHECK(fchmod(held, rights) == 0);
        const QStringList before = dsd_qt::backup::backup_unreadable_files();
        const Snapshot snapshot = dsd_qt::backup::backup_take_snapshot();
        const BuildResult refused = build(snapshot);
        CHECK(fchmod(held, 0700) == 0); // before anything can fail: the folder has to go
        CHECK(before.isEmpty() && snapshot.unreadable.isEmpty());
        CHECK(refused.error == BackupError::Unreadable && refused.unreadable == QStringList{QStringLiteral("imports")});
        const BuildResult built = build(snapshot);
        CHECK(built.error == BackupError::None && parse(built.archive).files.size() == 4);
    }
    CHECK(fchmod(held, 0700) == 0 && close(held) == 0);
    return holds ? 0 : host_not_checked("rights: this user can list every folder");
#endif
}

/* The export of the model, with the names of what it could not read. */
int
case_model() {
    put_few();
    start_on_library();
    dsd_qt::BackupModel model(nullptr, nullptr, nullptr, {});
    model.setKdfParams({14, 8, 1});
    QVariantMap result;
    QObject::connect(&model, &dsd_qt::BackupModel::exportPrepared, &model,
                     [&result](const QVariantMap& map) { result = map; });
    const auto prepare = [&]() {
        result.clear();
        model.prepareExport(QStringLiteral("correct horse battery"));
        CHECK(model.waitForJobs(DSD_TEST_TURN_LIMIT_MS));
        QCoreApplication::processEvents();
        return result;
    };
    CHECK(model.checkExport().value(QStringLiteral("ok")).toBool());
    CHECK(prepare().value(QStringLiteral("ok")).toBool());
    CHECK(result.value(QStringLiteral("summary")).toMap().value(QStringLiteral("libraryFiles")).toInt() == 2);
    write(config(QStringLiteral("library/saved_systems.json")), "[");
    const QStringList names{QStringLiteral("library/saved_systems.json")};
    CHECK(model.checkExport().value(QStringLiteral("unreadable")).toStringList() == names);
    CHECK(prepare().value(QStringLiteral("unreadable")).toStringList() == names);
    CHECK(result.value(QStringLiteral("error")) == QStringLiteral("Unreadable"));
    return 0;
}

/* ---- */

struct Named {
    const char* name;
    int (*run)();
};

const Named kCases[] = {
    {"whole", case_whole},
    {"shared_keys", case_shared_keys},
    {"settings_for_library", case_settings_for_library},
    {"settings_unread", case_settings_unread},
    {"first_library", case_first_library},
    {"older_readers", case_older_readers},
    {"linked_imports", case_linked_imports},
    {"paths", case_paths},
    {"records", case_records},
    {"no_bundles", case_no_bundles},
    {"restored", case_restored},
    {"changed_early", case_changed<false>},
    {"changed_late", case_changed<true>},
    {"added_early", case_added<false>},
    {"added_late", case_added<true>},
    {"removed_early", case_removed<false>},
    {"removed_late", case_removed<true>},
    {"companion", case_companion},
    {"system_added", case_system_added},
    {"restless", case_restless},
    {"busy", case_busy},
    {"unreadable", case_unreadable},
    {"beyond_qt", case_beyond_qt},
    {"unlisted_folder", case_unlisted_folder},
    {"model", case_model},
};

const Named kParts[] = {
    {"change", part_change},         {"add", part_add},
    {"remove", part_remove},         {"companion", part_companion},
    {"add-system", part_add_system}, {"hold-lock", part_hold_lock},
    {"restore", part_restore},
};

int
run(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "--second") == 0) {
        host_in(argv[3]);
        g_word = argv[4];
        for (const Named& part : kParts) {
            if (std::strcmp(argv[2], part.name) == 0) {
                return part.run();
            }
        }
        return 99;
    }
    for (const Named& test : kCases) {
        if (argc == 2 && std::strcmp(argv[1], test.name) == 0) {
            host_make();
            const int rc = host_has_locks() ? test.run() : host_not_checked("locks: this file system has none");
            tidy_host_leave(platform_path(config()).constData());
            host_remove(host_dir());
            return rc;
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}

} // namespace

int
main(int argc, char** argv) {
    return run(argc, argv);
}
