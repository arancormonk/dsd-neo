// SPDX-License-Identifier: GPL-3.0-or-later
#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJSEngine>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/protocol/nxdn/nxdn_lfsr.h>
#include <dsd-neo/runtime/log.h>
#include <qflags.h>
#include <utility>
#include "../test_support/qt_test_paths.h"
#include "decoder_host.h"
#include "decryption_profiles_model.h"
#include "json_store.h"
#include "qt_fs_fixtures.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "session_args.h"
#include "session_input_qt.h"

static void
expect(bool condition, int line) {
    if (!condition) {
        std::fprintf(stderr, "Decryption profile regression failed at line %d\n", line);
        std::abort();
    }
}

#define check(condition) expect(!!(condition), __LINE__)

void
LFSRN(const char*, char*, dsd_state*) {}

/* A legacy ProVoice (-fp) or dPMR (-fm) system's key migrates as a mixed profile, so a key of any type stays usable.
   Read as dPMR, a ProVoice key of any type but the dPMR scrambler failed the profile's own validation and stopped the
   migration of every later system. */
static void
test_unprofiled_legacy_migration(dsd_qt::DecryptionProfilesModel& profiles, dsd_qt::SavedSystemsModel& systems,
                                 const QString& secret) {
    for (const char* flag : {"-fp", "-fm"}) {
        check(systems.add({{"name", QStringLiteral("Legacy %1").arg(QLatin1String(flag))},
                           {"sourceType", "rtltcp"},
                           {"host", "127.0.0.1"},
                           {"port", 1234},
                           {"freqMhz", "856.0"},
                           {"decodeFlag", flag},
                           {"encKeyType", "hex"},
                           {"encKeyValue", secret},
                           {"encForceKey", 0}}));
        const QString uid = systems.get(systems.count() - 1).value("uid").toString();
        const int migrated = profiles.count();
        check(profiles.migrateLegacySystems());
        check(profiles.count() == migrated + 1
              && systems.getByUid(uid).value("decryptionProfileUid").toString() == uid);
        check(profiles.get(uid).value("protocol").toString() == "mixed");
        QString error;
        check(profiles.configuration(uid, &error).value("encKeyValue").toString() == secret && error.isEmpty());
    }
}

/* The protocol dsd_session::profile_compatible() expects for @p flags: the one profile protocol it accepts, or mixed
   when it accepts every one. */
static QString
session_expected_protocol(const QString& flags) {
    QStringList accepted;
    for (const char* protocol : {"p25", "dmr", "nxdn", "dpmr", "m17", "dstar", "ysf"}) {
        if (dsd_session::profile_compatible(
                dsd_qt::system_input({{"decryptionProtocol", protocol}, {"decodeFlag", flags}}))) {
            accepted << QLatin1String(protocol);
        }
    }
    return accepted.size() == 7 ? QStringLiteral("mixed") : accepted.value(0);
}

/* Util.decryptionProtocol() steers the QML editor and selector; dsd_session::profile_compatible() decides at start.
   They must read ProVoice (-fp) and dPMR (-fm) alike: both mixed, ProVoice because no profile protocol describes it,
   dPMR because an NXDN profile's scrambler also serves it. */
static void
test_qml_and_session_protocols_agree() {
    QFile file(QStringLiteral(DSD_QML_UI_DIR "/Util.js"));
    check(file.open(QIODevice::ReadOnly));
    QString source = QString::fromUtf8(file.readAll());
    source.remove(QStringLiteral(".pragma library"));
    QJSEngine engine;
    engine.installExtensions(QJSEngine::TranslationExtension);
    check(!engine.evaluate(source, file.fileName()).isError());
    QJSValue decryptionProtocol = engine.globalObject().property(QStringLiteral("decryptionProtocol"));
    check(decryptionProtocol.isCallable());
    for (const char* flag : {"-fp", "-fm"}) {
        const QString qml = decryptionProtocol.call({QJSValue(QLatin1String(flag))}).toString();
        check(qml == "mixed" && session_expected_protocol(QLatin1String(flag)) == qml);
    }
    // The cross-check itself tells protocols apart.
    check(decryptionProtocol.call({QJSValue(QStringLiteral("-fs"))}).toString() == "dmr"
          && session_expected_protocol(QStringLiteral("-fs")) == "dmr");
    // -mq is the P25 Simulcast preset: both read it as P25, so a DMR-only profile is refused at start.
    check(decryptionProtocol.call({QJSValue(QStringLiteral("-mq"))}).toString() == "p25"
          && session_expected_protocol(QStringLiteral("-mq")) == "p25");
}

/* Issue #526: an analog (nfm or am) scan entry keeps the decryption choice the editor hides on it, but it uses no
   profile, so a profile only analog entries still name counts no use and can be removed: a frequency entry on the am
   protocol and a saved -fM system entry here. A digital entry naming it still holds it. */
static void
test_analog_scan_entries_hold_no_profile(dsd_qt::DecryptionProfilesModel& profiles, dsd_qt::SavedSystemsModel& systems,
                                         dsd_qt::ScanListsModel& scans, const QVariantMap& key) {
    check(profiles
              .saveProfile({{"uid", "profile-analog"},
                            {"label", "Hidden on analog"},
                            {"protocol", "p25"},
                            {"mode", "automatic"},
                            {"keys", QVariantList{key}}})
              .value("ok")
              .toBool());
    check(systems.add({{"name", "Tower"},
                       {"sourceType", "rtltcp"},
                       {"host", "127.0.0.1"},
                       {"port", 1234},
                       {"freqMhz", "118.3"},
                       {"decodeFlag", "-fM"}}));
    const QString towerUid = systems.get(systems.count() - 1).value("uid").toString();
    const auto named = [](QVariantMap entry) {
        entry.insert("decryptionMode", "profile");
        entry.insert("decryptionProfileUid", "profile-analog");
        return entry;
    };
    const QVariantList analog{named({{"kind", "freq"}, {"protocol", "am"}, {"freqMhz", "118.3"}}),
                              named({{"kind", "freq"}, {"protocol", "nfm"}, {"freqMhz", "154.43"}}),
                              named({{"kind", "system"}, {"systemUid", towerUid}})};
    check(scans.add({{"name", "Mixed"}, {"entries", analog}}));
    const int list = scans.count() - 1;
    check(profiles.useCount("profile-analog") == 0);

    QVariantList mixed = analog;
    mixed << named({{"kind", "freq"}, {"protocol", "p25"}, {"freqMhz", "851.0125"}});
    check(scans.update(list, {{"entries", mixed}}));
    check(profiles.useCount("profile-analog") == 1);
    check(!profiles.removeProfile("profile-analog").value("ok").toBool());

    check(scans.update(list, {{"entries", analog}}));
    check(profiles.removeProfile("profile-analog").value("ok").toBool());
    check(scans.remove(list));
}

/* Issue #890: the scan entry editor offers a decryption choice only where the row takes keys (the key matrix): YSF,
   D-STAR, TETRA DMO decrypt nothing and M17 runs the session's keys, so a profile those entries still name, a saved
   TETRA system's entry among them, counts no use and can be removed. dPMR takes its scrambler key from a profile, so a
   dPMR entry naming one holds it. */
static void
test_simplex_scan_entries_hold_no_profile(dsd_qt::DecryptionProfilesModel& profiles, dsd_qt::SavedSystemsModel& systems,
                                          dsd_qt::ScanListsModel& scans) {
    check(profiles
              .saveProfile({{"uid", "profile-simplex"},
                            {"label", "Hidden on simplex"},
                            {"protocol", "dpmr"},
                            {"mode", "direct"},
                            {"directType", "scrambler"},
                            {"directValue", "17"}})
              .value("ok")
              .toBool());
    check(systems.add({{"name", "DMO"},
                       {"sourceType", "rtltcp"},
                       {"host", "127.0.0.1"},
                       {"port", 1234},
                       {"freqMhz", "430.5"},
                       {"decodeFlag", "-fT"}}));
    const QString dmoUid = systems.get(systems.count() - 1).value("uid").toString();
    const auto named = [](QVariantMap entry) {
        entry.insert("decryptionMode", "profile");
        entry.insert("decryptionProfileUid", "profile-simplex");
        return entry;
    };
    QVariantList hidden;
    for (const char* protocol : {"ysf", "dstar", "m17", "tetra_dmo"}) {
        hidden << named({{"kind", "freq"}, {"protocol", protocol}, {"freqMhz", "430.1"}});
    }
    hidden << named({{"kind", "system"}, {"systemUid", dmoUid}});
    check(scans.add({{"name", "Simplex"}, {"entries", hidden}}));
    const int list = scans.count() - 1;
    check(profiles.useCount("profile-simplex") == 0);
    QVariantList withDpmr = hidden;
    withDpmr << named({{"kind", "freq"}, {"protocol", "dpmr"}, {"freqMhz", "446.1"}});
    check(scans.update(list, {{"entries", withDpmr}}));
    check(profiles.useCount("profile-simplex") == 1);
    check(!profiles.removeProfile("profile-simplex").value("ok").toBool());
    check(scans.update(list, {{"entries", hidden}}));
    check(profiles.removeProfile("profile-simplex").value("ok").toBool());
    check(scans.remove(list));
    check(systems.remove(systems.count() - 1));
}

static QByteArray
storeBytes() {
    QFile file(dsd_qt::json_store_path("decryption_profiles.json"));
    check(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

static void
seedStore(const QJsonArray& rows) {
    check(dsd_qt::json_store_save_array(QStringLiteral("decryption_profiles.json"), rows));
}

static QStringList
compiledFiles() {
    QStringList files;
    QDirIterator it(dsd_qt::json_store_path("decryption"), QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        files << it.next();
    }
    files.sort();
    return files;
}

static QJsonObject
storedRow(const QString& uid) {
    for (const auto& value : QJsonDocument::fromJson(storeBytes()).array()) {
        if (value.toObject().value("uid").toString() == uid) {
            return value.toObject();
        }
    }
    return {};
}

static const char kResaveError[] = "Open this decryption profile and save it again.";

/* A fixture file created owner-only, as the decoder's own files are. */
static bool
writePrivate(const QString& path, const QByteArray& bytes) {
    FILE* fp = dsd_fopen_private(path.toUtf8().constData(), "wb");
    if (fp == nullptr) {
        return false;
    }
    const bool written = bytes.isEmpty()
                         || std::fwrite(bytes.constData(), 1, static_cast<size_t>(bytes.size()), fp)
                                == static_cast<size_t>(bytes.size());
    return std::fclose(fp) == 0 && written;
}

/* Warnings the model logs, kept by the process-lifetime log tap main() installs. */
static QStringList&
warnings() {
    static QStringList captured;
    return captured;
}

static void
captureWarning(dsd_neo_log_level_t level, const char* text, void*) {
    if (level == LOG_LEVEL_WARN) {
        warnings().append(QString::fromUtf8(text));
    }
}

static int
warningsContaining(const QString& text) {
    return static_cast<int>(std::count_if(warnings().cbegin(), warnings().cend(),
                                          [&text](const QString& warning) { return warning.contains(text); }));
}

static QStringList
filesUnder(const QString& uid) {
    QStringList files = compiledFiles();
    const QString prefix = dsd_qt::json_store_path("decryption/" + uid + "/");
    files.erase(
        std::remove_if(files.begin(), files.end(), [&prefix](const QString& file) { return !file.startsWith(prefix); }),
        files.end());
    return files;
}

/* Rows saveProfile() wrote carry their compiled form: loading them compiles nothing and writes nothing. */
static void
test_compiled_rows_load_unchanged() {
    const QByteArray before = storeBytes();
    const QStringList files = compiledFiles();
    check(!before.isEmpty() && !files.isEmpty());
    dsd_qt::DecryptionProfilesModel loaded;
    check(loaded.count() > 0);
    check(storeBytes() == before && compiledFiles() == files);
}

/* Issue #580: a restored store carries profile definitions only. Loading compiles each through the editor's own
   validation into fresh files under decryption/<uid>/ and persists the compiled form with a runtime reference; a row
   that cannot compile (its key CSV did not come back) stays uncompiled and refuses to start. A row that already has a
   compiled form is kept as stored. */
static void
test_definitions_compile_at_load(const QString& secret) {
    const QJsonObject compiledRow = storedRow("profile-a");
    check(compiledRow.value("compiled").isObject());
    const QJsonObject key{
        {"uid", "key-r"}, {"label", "Dispatch"}, {"keyId", 17}, {"kind", "aes128"}, {"material", secret}};
    seedStore({compiledRow,
               QJsonObject{{"uid", "restored-direct"},
                           {"label", "Restored direct"},
                           {"protocol", "p25"},
                           {"mode", "direct"},
                           {"force", 0},
                           {"directType", "hex"},
                           {"directValue", secret}},
               QJsonObject{{"uid", "restored-managed"},
                           {"label", "Restored managed"},
                           {"protocol", "p25"},
                           {"mode", "automatic"},
                           {"force", 0},
                           {"keySource", "managed"},
                           {"keys", QJsonArray{key}}},
               QJsonObject{{"uid", "restored-vendor"},
                           {"label", "Restored vendor"},
                           {"protocol", "dmr"},
                           {"mode", "vendor"},
                           {"vendorType", "tytEp"},
                           {"vendorValue", secret},
                           {"runtimeRef", "kept-reference"},
                           {"compiled", QJsonArray{"-5", "forged"}}},
               QJsonObject{{"uid", "restored-csv"},
                           {"label", "Restored CSV"},
                           {"protocol", "p25"},
                           {"mode", "automatic"},
                           {"keySource", "csv"},
                           {"legacyCsvPath", dsd_qt::json_store_path("imports/absent.csv")}},
               /* Its key collection is written before its talkgroup overrides are refused (DMR only). */
               QJsonObject{{"uid", "restored-mapped"},
                           {"label", "Restored mapped"},
                           {"protocol", "p25"},
                           {"mode", "automatic"},
                           {"keySource", "managed"},
                           {"keys", QJsonArray{key}},
                           {"mappings", QJsonArray{QJsonObject{{"talkgroup", 100}, {"keyId", 17}}}}}});
    warnings().clear();
    dsd_qt::DecryptionProfilesModel loaded;
    check(loaded.count() == 6);
    check(storedRow("profile-a") == compiledRow);
    check(warningsContaining("could not be compiled") == 2 && warningsContaining("restored-csv") == 1
          && warningsContaining("restored-mapped") == 1);
    check(warningsContaining(secret) == 0 && warningsContaining(secret.left(16)) == 0);

    QString error;
    const auto direct = loaded.configuration("restored-direct", &error);
    check(error.isEmpty() && direct.value("encKeyType").toString() == "hex"
          && direct.value("encKeyValue").toString() == secret);
    const QJsonObject directRow = storedRow("restored-direct");
    const QString directRef = directRow.value("runtimeRef").toString();
    check(!directRef.isEmpty() && directRow.value("compiled").isObject());
    check(directRow.value("compiled").toObject().value("decryptionProfileRef").toString() == directRef);
    check(direct.value("decryptionProfileRef").toString() == directRef);

    const auto managed = loaded.configuration("restored-managed", &error);
    check(error.isEmpty());
    const QString hexPath = managed.value("keysHexCsvPath").toString();
    check(hexPath.startsWith(dsd_qt::json_store_path("decryption/restored-managed/")) && QFile::exists(hexPath));
    dsd_key_set keys = {};
    check(dsd_key_set_load_csv(&keys, hexPath.toUtf8().constData(), nullptr, 0) == 0);
    check(keys.count == 2 && keys.entries[0].index == 17 && keys.entries[1].index == 17 + 0x101);
    dsd_key_set_free(&keys);
    const QJsonObject managedRow = storedRow("restored-managed");
    const QString managedRef = managedRow.value("runtimeRef").toString();
    check(!managedRef.isEmpty() && managedRef != directRef);
    check(managedRow.value("compiled").toObject().value("keysHexCsvPath").toString() == hexPath);
    check(loaded.forRuntimeReference(managedRef).value("uid").toString() == "restored-managed");

    const auto vendor = loaded.configuration("restored-vendor", &error);
    check(error.isEmpty());
    check(vendor.value("decryptionVendorArgs").toStringList()
          == (QStringList{"-5", secret.left(16) + ' ' + secret.mid(16)}));
    check(storedRow("restored-vendor").value("runtimeRef").toString() == "kept-reference");
    check(vendor.value("decryptionProfileRef").toString() == "kept-reference");

    check(loaded.configuration("restored-csv", &error).isEmpty() && error == kResaveError);
    const QJsonObject csvRow = storedRow("restored-csv");
    check(!csvRow.contains("compiled") && !csvRow.contains("runtimeRef"));
    check(loaded.get("restored-csv").value("label").toString() == "Restored CSV");

    check(loaded.configuration("restored-mapped", &error).isEmpty() && error == kResaveError);
    check(!storedRow("restored-mapped").contains("compiled") && filesUnder("restored-mapped").isEmpty());

    /* The persisted compiled forms are used as stored the next time: nothing is compiled again. */
    const QByteArray persisted = storeBytes();
    const QStringList files = compiledFiles();
    dsd_qt::DecryptionProfilesModel reopened;
    check(storeBytes() == persisted && compiledFiles() == files);
    check(reopened.configuration("restored-managed", &error) == managed && error.isEmpty());
    check(reopened.configuration("restored-csv", &error).isEmpty() && error == kResaveError);
}

/* Issue #1037 (B13, B14, S14, T6, T7): a static keystream spec is checked as the decoder reads it, its refusal naming
   the -S reason; a NUL in it is refused before it reaches C (which would read only the part before it), and so is a
   Vertex path that is empty or holds a NUL or another control character, before anything opens it. A refused save
   keeps the stored profile. */
static void
test_static_and_vertex_vendor_values(dsd_qt::DecryptionProfilesModel& profiles, const QString& vertexCsv) {
    const QString uid = "vendor-static";
    QVariantMap saved = profiles.saveProfile({{"uid", uid},
                                              {"label", "Static"},
                                              {"protocol", "dmr"},
                                              {"mode", "vendor"},
                                              {"vendorType", "static"},
                                              {"vendorValue", " 8:F0:2:3 "}});
    check(saved.value("ok").toBool());
    QString error;
    const auto kept = profiles.configuration(uid, &error);
    check(error.isEmpty() && kept.value("decryptionVendorArgs").toStringList() == (QStringList{"-S", "8:F0:2:3"}));

    const QString nul = QStringLiteral("8:F0") + QChar(u'\0') + QStringLiteral(":3");
    const QString longSpec = QStringLiteral("8:F0") + QString(506, QLatin1Char(' ')) + QStringLiteral(":5");

    const struct {
        QString value;
        QString says;
    } refused[] = {
        {"8::AA:3", "Static keystream: a ':' field is empty (format bits:hex[:offset[:step]])."},
        {"8:AA:", "Static keystream: a ':' field is empty (format bits:hex[:offset[:step]])."},
        {"49:123456789ABC80::3", "Static keystream: a ':' field is empty (format bits:hex[:offset[:step]])."},
        {nul, "Static keystream: remove the NUL character."},
        {longSpec, "Static keystream: longer than 511 characters (format bits:hex[:offset[:step]])."},
        {"Hello", "Static keystream: must be bits:hex[:offset[:step]]."},
        {"8:GG", "Static keystream: invalid hex bytes for keystream (format bits:hex[:offset[:step]])."},
    };

    check(longSpec.size() == 512);
    for (const auto& row : refused) {
        saved = profiles.saveProfile({{"uid", uid}, {"vendorType", "static"}, {"vendorValue", row.value}});
        check(!saved.value("ok").toBool() && saved.value("error").toString() == row.says);
        check(profiles.configuration(uid, &error) == kept);
    }

    const QString vertexUid = "vendor-vertex";
    saved = profiles.saveProfile({{"uid", vertexUid},
                                  {"label", "Vertex"},
                                  {"protocol", "dmr"},
                                  {"mode", "vendor"},
                                  {"vendorType", "vertex"},
                                  {"vendorCsvPath", vertexCsv}});
    check(saved.value("ok").toBool());
    const auto vertex = profiles.configuration(vertexUid, &error);
    check(vertex.value("decryptionVendorArgs").toStringList() == (QStringList{"--dmr-vertex-ks-csv", vertexCsv}));

    const struct {
        QString path;
        QString says;
    } paths[] = {
        {"", "Select the Vertex keystream CSV."},
        {vertexCsv + QChar(u'\0') + "x",
         "The Vertex keystream CSV path has a control character. Reselect it in Imported files."},
        {vertexCsv + "\n", "The Vertex keystream CSV path has a control character. Reselect it in Imported files."},
        {vertexCsv + QChar(0x7F),
         "The Vertex keystream CSV path has a control character. Reselect it in Imported files."},
    };

    for (const auto& row : paths) {
        saved = profiles.saveProfile({{"uid", vertexUid}, {"vendorType", "vertex"}, {"vendorCsvPath", row.path}});
        check(!saved.value("ok").toBool() && saved.value("error").toString() == row.says);
        check(profiles.configuration(vertexUid, &error) == vertex);
    }
    check(profiles.removeProfile(uid).value("ok").toBool() && profiles.removeProfile(vertexUid).value("ok").toBool());
}

/* A restored definition (no compiled form) whose static spec holds a NUL, or whose Vertex path does, is not compiled:
   it asks to be saved again, and the warning names the reason, never the value. */
static void
test_vendor_definitions_refused_at_load(const QString& vertexCsv) {
    const QString nul = QStringLiteral("8:F0") + QChar(u'\0') + QStringLiteral(":3");
    seedStore({QJsonObject{{"uid", "restored-static"},
                           {"label", "Restored static"},
                           {"protocol", "dmr"},
                           {"mode", "vendor"},
                           {"force", 0},
                           {"vendorType", "static"},
                           {"vendorValue", nul}},
               QJsonObject{{"uid", "restored-static-empty"},
                           {"label", "Restored static empty field"},
                           {"protocol", "dmr"},
                           {"mode", "vendor"},
                           {"force", 0},
                           {"vendorType", "static"},
                           {"vendorValue", "8::F0:3"}},
               QJsonObject{{"uid", "restored-vertex"},
                           {"label", "Restored Vertex"},
                           {"protocol", "dmr"},
                           {"mode", "vendor"},
                           {"force", 0},
                           {"vendorType", "vertex"},
                           {"vendorCsvPath", vertexCsv + QChar(u'\0') + "x"}}});
    warnings().clear();
    dsd_qt::DecryptionProfilesModel loaded;
    check(loaded.count() == 3);
    QString error;
    for (const char* uid : {"restored-static", "restored-static-empty", "restored-vertex"}) {
        check(loaded.configuration(uid, &error).isEmpty() && error == kResaveError);
        check(!storedRow(uid).contains("compiled"));
    }
    check(warningsContaining("remove the NUL character") == 1 && warningsContaining("a ':' field is empty") == 1
          && warningsContaining("control character") == 1);
    check(warningsContaining("8:F0") == 0 && warningsContaining("8::F0") == 0);
}

static const char kUnusableKeyCsv[] = "The attached key CSV is not a valid key file. Replace it in Imported files.";

/* The attached key CSV fixtures: data rows none of which loads (hex, decimal), only a header, one good row of two. */
static void
writeAttachedKeyCsvs(const QString& dir) {
    check(writePrivate(dir + "/unusable-hex.csv", "id,value\n1A,,BB\n")
          && writePrivate(dir + "/unusable-dec.csv", "id,value\n5,,70\nxyz,70\n")
          && writePrivate(dir + "/header.csv", "id,value\n")
          && writePrivate(dir + "/mixed.csv", "id,value\n1A,,BB\n2B,11\n"));
}

/* Issue #1037 S6: an attached key CSV with data rows none of which loads is a file the decoder refuses, so a profile
   naming it is not saved (the stored profile stays); one with only a header, or with one usable row, still is. */
static void
test_attached_key_csv_without_usable_row(dsd_qt::DecryptionProfilesModel& profiles, const QString& dir) {
    writeAttachedKeyCsvs(dir);
    const QString uid = "attached-csv";
    QVariantMap saved = profiles.saveProfile({{"uid", uid},
                                              {"label", "Attached"},
                                              {"protocol", "p25"},
                                              {"mode", "automatic"},
                                              {"keySource", "csv"},
                                              {"legacyCsvPath", dir + "/mixed.csv"},
                                              {"legacyCsvHex", true}});
    check(saved.value("ok").toBool());
    QString error;
    const auto kept = profiles.configuration(uid, &error);
    check(error.isEmpty() && kept.value("keysHexCsvPath").toString() == dir + "/mixed.csv");

    const struct {
        const char* file;
        bool hex;
    } refused[] = {{"/unusable-hex.csv", true}, {"/unusable-dec.csv", false}};

    for (const auto& row : refused) {
        saved = profiles.saveProfile({{"uid", uid}, {"legacyCsvPath", dir + row.file}, {"legacyCsvHex", row.hex}});
        check(!saved.value("ok").toBool() && saved.value("error").toString() == kUnusableKeyCsv);
        check(profiles.configuration(uid, &error) == kept);
    }

    saved = profiles.saveProfile({{"uid", uid}, {"legacyCsvPath", dir + "/header.csv"}, {"legacyCsvHex", false}});
    check(saved.value("ok").toBool());
    check(profiles.configuration(uid, &error).value("keysDecCsvPath").toString() == dir + "/header.csv");
    check(profiles.removeProfile(uid).value("ok").toBool());
}

/* A restored definition attached to such a key CSV is not compiled: it asks to be saved again, and the warning gives
   the reason. One attached to a file with a usable row compiles. */
static void
test_attached_key_csv_definitions_at_load(const QString& dir) {
    writeAttachedKeyCsvs(dir);
    const auto attached = [&dir](const char* uid, const char* file, bool hex) {
        return QJsonObject{{"uid", uid}, {"label", uid},       {"protocol", "p25"},           {"mode", "automatic"},
                           {"force", 0}, {"keySource", "csv"}, {"legacyCsvPath", dir + file}, {"legacyCsvHex", hex}};
    };
    seedStore({attached("restored-unusable-hex", "/unusable-hex.csv", true),
               attached("restored-unusable-dec", "/unusable-dec.csv", false),
               attached("restored-mixed", "/mixed.csv", true)});
    warnings().clear();
    dsd_qt::DecryptionProfilesModel loaded;
    check(loaded.count() == 3);
    QString error;
    for (const char* uid : {"restored-unusable-hex", "restored-unusable-dec"}) {
        check(loaded.configuration(uid, &error).isEmpty() && error == kResaveError);
        check(!storedRow(uid).contains("compiled"));
    }
    check(warningsContaining(kUnusableKeyCsv) == 2);
    check(loaded.configuration("restored-mixed", &error).value("keysHexCsvPath").toString() == dir + "/mixed.csv"
          && error.isEmpty());
}

/* A legacy system attached to a key CSV the loader refuses stays as it was (no profile, its CSV still attached), and
   the migration goes on to the next system, whose direct key migrates; the refusal is reported (false, and a warning
   naming the system and the reason, never material). The next start tries it again. */
static void
test_legacy_migration_continues_past_refused_csv(dsd_qt::DecryptionProfilesModel& profiles,
                                                 dsd_qt::SavedSystemsModel& systems, const QString& dir,
                                                 const QString& secret) {
    writeAttachedKeyCsvs(dir);
    const auto legacy = [](const char* name) {
        return QVariantMap{{"name", name},       {"sourceType", "rtltcp"}, {"host", "127.0.0.1"}, {"port", 1234},
                           {"freqMhz", "851.5"}, {"decodeFlag", "-ft"},    {"encForceKey", 0}};
    };
    QVariantMap refused = legacy("Refused CSV");
    refused.insert("keyCsvPath", dir + "/unusable-hex.csv");
    refused.insert("keyCsvHex", true);
    QVariantMap direct = legacy("Direct key");
    direct.insert("encKeyType", "hex");
    direct.insert("encKeyValue", secret);
    check(systems.add(refused) && systems.add(direct));
    const int refusedRow = systems.count() - 2;
    const QString refusedUid = systems.get(refusedRow).value("uid").toString();
    const QString directUid = systems.get(refusedRow + 1).value("uid").toString();
    const int before = profiles.count();

    dsd_neo_log_set_tap(captureWarning, nullptr);
    warnings().clear();
    check(!profiles.migrateLegacySystems());
    check(profiles.count() == before + 1 && profiles.get(refusedUid).isEmpty());
    const auto kept = systems.getByUid(refusedUid);
    check(kept.value("decryptionProfileUid").toString().isEmpty()
          && kept.value("keyCsvPath").toString() == dir + "/unusable-hex.csv");
    check(systems.getByUid(directUid).value("decryptionProfileUid").toString() == directUid);
    QString error;
    check(profiles.configuration(directUid, &error).value("encKeyValue").toString() == secret && error.isEmpty());
    check(warningsContaining(refusedUid) == 1 && warningsContaining(kUnusableKeyCsv) == 1
          && warningsContaining(secret) == 0);

    /* Tried again, it is refused again and changes nothing; once it is gone the migration has nothing left. */
    check(!profiles.migrateLegacySystems() && profiles.count() == before + 1);
    check(systems.remove(refusedRow) && profiles.migrateLegacySystems());
}

/* A profile that has a system's id is not the system's own when it holds other keys: the system keeps decoding with the
   key it had, in a profile of its own, and the other profile stays as it is. */
static void
test_legacy_migration_beside_another_profile(dsd_qt::DecryptionProfilesModel& profiles,
                                             dsd_qt::SavedSystemsModel& systems) {
    const auto add = [&systems](const char* name, const char* key) {
        check(systems.add({{"name", name},
                           {"sourceType", "rtltcp"},
                           {"host", "127.0.0.1"},
                           {"port", 1234},
                           {"freqMhz", "851.5"},
                           {"decodeFlag", "-fs"},
                           {"encKeyType", "basic"},
                           {"encKeyValue", key},
                           {"encForceKey", 0}}));
        return systems.get(systems.count() - 1).value("uid").toString();
    };
    const auto keyOf = [&profiles](const QString& profile) {
        QString error;
        const auto live = profiles.configuration(profile, &error);
        check(error.isEmpty());
        return live.value("encKeyValue").toString();
    };
    const auto profileOf = [&systems](const QString& uid) {
        return systems.getByUid(uid).value("decryptionProfileUid").toString();
    };

    const auto saves = [&profiles](const QVariantMap& draft) {
        check(profiles.saveProfile(draft).value("ok").toBool());
    };
    /* What the move makes of a system with @p key, and what differs from that in @p change. */
    const auto made = [](const QString& uid, const char* key, const QVariantMap& change = {}) {
        QVariantMap draft{{"uid", uid},         {"label", "Other"},   {"protocol", "dmr"},
                          {"legacy", true},     {"mode", "direct"},   {"directType", "basic"},
                          {"directValue", key}, {"keySource", "csv"}, {"legacyCsvPath", ""},
                          {"force", -1}};
        for (auto it = change.cbegin(); it != change.cend(); ++it) {
            draft.insert(it.key(), it.value());
        }
        return draft;
    };

    /* It differs in one thing each time, the key alone first. */
    const QList<QVariantMap> others{{{"directValue", "99"}},
                                    {{"legacy", false}},
                                    {{"force", 1}},
                                    {{"protocol", "mixed"}},
                                    {{"mode", "none"}},
                                    {{"keySource", "managed"}},
                                    {{"mappings", QVariantList{QVariantMap{{"talkgroup", 101}, {"keyId", 7}}}}}};
    for (const QVariantMap& other : others) {
        const QString uid = add("Own key", "17");
        saves(made(uid, "17", other));
        const QVariantMap before = profiles.get(uid);
        const int count = profiles.count();
        check(profiles.migrateLegacySystems() && profiles.count() == count + 1);
        check(profileOf(uid) == uid + "-2" && keyOf(uid + "-2") == "17" && systems.keyValueForUid(uid).isEmpty());
        check(profiles.get(uid) == before);
        check(profiles.migrateLegacySystems() && profiles.count() == count + 1);
    }

    /* The window ended after the profile was saved and before the system was: the next start takes that profile, with
       the system's id or with the one beside a stranger. Another system's is not taken, though it holds the same. */
    const QString stopped = add("Stopped", "21");
    const QString beside = add("Stopped beside another", "21");
    const QString third = add("Third", "21");
    saves(made(stopped, "21"));
    saves(made(beside, "99"));
    saves(made(beside + "-2", "21"));
    saves(made(third, "99"));
    saves(made(third + "-2", "98"));
    const int count = profiles.count();
    check(profiles.migrateLegacySystems() && profiles.count() == count + 1);
    check(profileOf(stopped) == stopped && profileOf(beside) == beside + "-2" && profileOf(third) == third + "-3");
    check(keyOf(third + "-3") == "21" && keyOf(third + "-2") == "98" && keyOf(third) == "99");

    /* Its key file went before that start, so no start could use the profile: the system keeps what it has. */
    const QTemporaryDir dir;
    const QString csv = dir.filePath("keys.csv");
    QFile file(csv);
    check(file.open(QIODevice::WriteOnly) && file.write("keyid_dec,key_dec\n1,17\n") > 0);
    file.close();
    const QString gone = add("File gone", "");
    const int row = systems.count() - 1;
    check(systems.update(row, {{"encKeyType", ""}, {"keyCsvPath", csv}}));
    saves(made(gone, "", {{"mode", "automatic"}, {"directType", ""}, {"legacyCsvPath", csv}}));
    check(QFile::remove(csv));
    check(!profiles.migrateLegacySystems() && profileOf(gone).isEmpty());
    check(systems.getByUid(gone).value("keyCsvPath").toString() == csv && systems.remove(row));
}

/* Issue #1037: restored definitions attached to one key CSV judge it once per format in one load, whatever it holds;
   each save judges it afresh. */
static void
test_attached_key_csv_judged_once_per_load(const QString& dir) {
    writeAttachedKeyCsvs(dir);
    const auto attached = [&dir](const char* uid, const char* file, bool hex) {
        return QJsonObject{{"uid", uid}, {"label", uid},       {"protocol", "p25"},           {"mode", "automatic"},
                           {"force", 0}, {"keySource", "csv"}, {"legacyCsvPath", dir + file}, {"legacyCsvHex", hex}};
    };
    seedStore({attached("shared-1", "/mixed.csv", true), attached("shared-2", "/mixed.csv", true),
               attached("shared-3", "/mixed.csv", true), attached("shared-dec", "/mixed.csv", false),
               attached("refused-1", "/unusable-hex.csv", true), attached("refused-2", "/unusable-hex.csv", true)});
    const int start = dsd_qt::DecryptionProfilesModel::keyFileAdmissionsForTest();
    dsd_qt::DecryptionProfilesModel loaded;
    check(dsd_qt::DecryptionProfilesModel::keyFileAdmissionsForTest() - start == 3);
    QString error;
    for (const char* uid : {"shared-1", "shared-2", "shared-3"}) {
        check(loaded.configuration(uid, &error).value("keysHexCsvPath").toString() == dir + "/mixed.csv"
              && error.isEmpty());
    }
    for (const char* uid : {"shared-dec", "refused-1", "refused-2"}) {
        check(loaded.configuration(uid, &error).isEmpty() && error == kResaveError);
    }
    const int saved = dsd_qt::DecryptionProfilesModel::keyFileAdmissionsForTest();
    check(loaded.saveProfile({{"uid", "shared-1"}, {"label", "again"}}).value("ok").toBool());
    check(loaded.saveProfile({{"uid", "shared-2"}, {"label", "again"}}).value("ok").toBool());
    check(dsd_qt::DecryptionProfilesModel::keyFileAdmissionsForTest() - saved == 2);
}

/* A compiled form that cannot be persisted is not used: its files are removed and the row stays uncompiled in memory
   and on disk, so the next load tries again. The data directory is made read only so the store cannot be replaced
   while the profile directory stays writable. */
static void
test_load_compile_persist_failure(const QString& secret) {
    const QJsonObject key{
        {"uid", "key-p"}, {"label", "Dispatch"}, {"keyId", 18}, {"kind", "aes128"}, {"material", secret}};
    seedStore({QJsonObject{{"uid", "unsaved-managed"},
                           {"label", "Unsaved managed"},
                           {"protocol", "p25"},
                           {"mode", "automatic"},
                           {"keySource", "managed"},
                           {"keys", QJsonArray{key}}}});
    const QByteArray before = storeBytes();
    check(QDir().mkpath(dsd_qt::json_store_path("decryption")));
    const QStringList files = compiledFiles();
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    DsdTestDeniedAccess readOnly(directory, DsdTestDeniedAccess::Access::Write);
    check(readOnly.applied());
    QString error;
    /* Root (or CAP_DAC_OVERRIDE) writes through the mode bits: probe before relying on them. */
    QFile probe(directory + "/write-probe");
    if (probe.open(QIODevice::WriteOnly)) {
        probe.close();
        check(readOnly.restore() && probe.remove());
        std::fputs("SKIP: the read-only data directory is still writable; load persist-failure checks skipped\n",
                   stderr);
    } else {
        warnings().clear();
        {
            dsd_qt::DecryptionProfilesModel loaded;
            check(readOnly.restore());
            check(loaded.count() == 1);
            check(loaded.configuration("unsaved-managed", &error).isEmpty() && error == kResaveError);
        }
        check(warningsContaining("could not be persisted") == 1 && warningsContaining(secret) == 0);
        check(storeBytes() == before && compiledFiles() == files);
    }
    dsd_qt::DecryptionProfilesModel retried;
    check(retried.configuration("unsaved-managed", &error)
              .value("keysHexCsvPath")
              .toString()
              .startsWith(dsd_qt::json_store_path("decryption/unsaved-managed/")));
    check(error.isEmpty() && storedRow("unsaved-managed").value("compiled").isObject());
}

/* Everything below @p dir, for checking that nothing was written there. */
static QStringList
entriesBelow(const QString& dir) {
    QStringList entries;
    QDirIterator it(dir, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        entries << it.next();
    }
    return entries;
}

/* Removes the link @p link to a folder, never the folder: Windows removes such a link as a folder, not as a file. */
static bool
removeFolderLink(const QString& link) {
#ifdef _WIN32
    return QFileInfo(link).isSymLink() && QDir().rmdir(link);
#else
    return QFile::remove(link);
#endif
}

/* Issue #580: key files are written in the clear, so a compile (at load or on save) never writes through a symlinked
   decryption/ or decryption/<uid>/: it is refused, nothing lands at the link's target, and the profile asks to be saved
   again. With the links gone the same row compiles. */
static void
test_compile_refuses_linked_directories(const QString& secret) {
    const QJsonObject key{
        {"uid", "key-l"}, {"label", "Dispatch"}, {"keyId", 19}, {"kind", "aes128"}, {"material", secret}};
    const QJsonObject row{{"uid", "linked-managed"}, {"label", "Linked managed"}, {"protocol", "p25"},
                          {"mode", "automatic"},     {"keySource", "managed"},    {"keys", QJsonArray{key}}};
    const QString decryption = dsd_qt::json_store_path("decryption");
    const QString aside = decryption + ".aside";
    check(QDir().mkpath(decryption) && QFile::rename(decryption, aside));
    QTemporaryDir outside;
    check(outside.isValid());
    const QString linkedUid = decryption + "/linked-managed";
    const QString linkedSave = decryption + "/linked-saved";

    // decryption/ itself a link, then decryption/<uid>/.
    for (const bool linkTop : {true, false}) {
        if (linkTop) {
            check(dsd_test_qt_symlink(outside.path(), decryption));
        } else {
            check(QDir().mkdir(decryption) && dsd_test_qt_symlink(outside.path(), linkedUid)
                  && dsd_test_qt_symlink(outside.path(), linkedSave));
        }
        seedStore({row});
        {
            dsd_qt::DecryptionProfilesModel loaded;
            QString error;
            check(loaded.configuration("linked-managed", &error).isEmpty() && error == kResaveError);
            check(!storedRow("linked-managed").contains("compiled"));
            const QVariantMap saved = loaded.saveProfile({{"uid", "linked-saved"},
                                                          {"label", "Linked saved"},
                                                          {"protocol", "p25"},
                                                          {"mode", "automatic"},
                                                          {"keys", QVariantList{key.toVariantMap()}}});
            check(!saved.value("ok").toBool());
        }
        check(entriesBelow(outside.path()).isEmpty()); // nothing written through the link
        if (linkTop) {
            check(removeFolderLink(decryption));
        } else {
            check(removeFolderLink(linkedUid) && removeFolderLink(linkedSave) && QDir().rmdir(decryption));
        }
    }
    check(QFile::rename(aside, decryption));
    dsd_qt::DecryptionProfilesModel unlinked;
    QString error;
    check(unlinked.configuration("linked-managed", &error)
              .value("keysHexCsvPath")
              .toString()
              .startsWith(dsd_qt::json_store_path("decryption/linked-managed/"))
          && error.isEmpty());
}

/* Removing a profile whose decryption/<uid>/ is a link leaves what the link names alone. */
static void
test_remove_follows_no_link(const QString& secret) {
    const QVariantMap key{
        {"uid", "key-r"}, {"label", "Dispatch"}, {"keyId", 20}, {"kind", "aes128"}, {"material", secret}};
    dsd_qt::DecryptionProfilesModel profiles;
    const auto save = [&profiles, &key] {
        return profiles
            .saveProfile({{"uid", "linked-removed"},
                          {"label", "Linked removed"},
                          {"protocol", "p25"},
                          {"mode", "automatic"},
                          {"keys", QVariantList{key}}})
            .value("ok")
            .toBool();
    };
    const QString folder = dsd_qt::json_store_path("decryption/linked-removed");
    check(save() && QFileInfo(folder).isDir());
    check(profiles.removeProfile("linked-removed").value("ok").toBool() && !QFileInfo::exists(folder));

    QTemporaryDir outside;
    const QString kept = outside.filePath("kept.txt");
    check(outside.isValid() && writePrivate(kept, "mine\n"));
    check(save() && QDir(folder).removeRecursively() && dsd_test_qt_symlink(outside.path(), folder));
    check(profiles.removeProfile("linked-removed").value("ok").toBool());
    check(QFileInfo::exists(kept));
    check(removeFolderLink(folder));
}

static QString
hexDigits(int count, char first = '1') {
    QString text;
    for (int i = 0; i < count; ++i) {
        text += QLatin1Char(i % 2 ? 'A' : first);
    }
    return text;
}

/* The words of a 64-digit key, as the hex importer stores them. */
static const unsigned long long kAes256Words[] = {0x0123456789ABCDEFULL, 0x0ULL, 0xFEDCBA9876543210ULL,
                                                  0x1122334455667788ULL};
static const char kAes256Key[] = "0123456789ABCDEF0000000000000000FEDCBA98765432101122334455667788";

/* The same key as a reporter pastes it: 0X prefix, byte-spaced with a no-break space, dash and colon groups. */
static QString
groupedAes256Key() {
    const QString plain = QLatin1String(kAes256Key);
    QString grouped = QStringLiteral("0X");
    for (int at = 0; at < plain.size(); at += 2) {
        if (at) {
            grouped += at % 16 == 0 ? QChar(0x00A0) : at % 8 == 0 ? QChar('-') : at % 4 == 0 ? QChar(':') : QChar(' ');
        }
        grouped += plain.mid(at, 2).toLower();
    }
    return grouped;
}

/* Load @p path through the decoder's own hex key importer and report whether key ID @p id holds @p words. */
static bool
importsAes256(const QString& path, quint32 id) {
    auto* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    check(state != nullptr);
    dsd_csv_validation stats = {};
    const bool imported = csvKeyImportHexPath(path.toUtf8().constData(), 0, state, &stats) == 0;
    static const quint32 offsets[] = {0, 0x101, 0x201, 0x301};
    bool words = imported && stats.accepted == 1;
    for (int i = 0; i < 4; ++i) {
        words = words && state->rkey_array[id + offsets[i]] == kAes256Words[i]
                && state->rkey_array_loaded[id + offsets[i]] == 1U;
    }
    dsd_state_ext_free_all(state);
    std::free(state);
    return words;
}

/* The editor's format list comes from the model: ids as before, labels with the width each takes. */
static void
test_key_kinds(const dsd_qt::DecryptionProfilesModel& profiles) {
    const auto ids = [&profiles](const char* protocol) {
        QStringList result;
        for (const auto& value : profiles.keyKinds(QLatin1String(protocol))) {
            result << value.toMap().value("id").toString();
        }
        return result;
    };
    check(ids("p25") == (QStringList{"scalar", "aes128", "aes256", "tdea"}));
    check(ids("dmr") == (QStringList{"scalar", "aes128", "aes256", "basic"}));
    check(ids("nxdn") == (QStringList{"scalar", "aes256", "scrambler"}));
    check(ids("mixed") == (QStringList{"scalar", "aes128", "aes256", "tdea", "basic", "scrambler"}));
    QStringList labels;
    for (const auto& value : profiles.keyKinds("mixed")) {
        labels << value.toMap().value("label").toString();
    }
    check(labels
          == (QStringList{QString::fromUtf8("DES / RC4 / ADP · up to 16 hex digits"),
                          QString::fromUtf8("AES-128 · 32 hex digits"), QString::fromUtf8("AES-256 · 64 hex digits"),
                          QString::fromUtf8("Triple DES · 48 hex digits"), QString::fromUtf8("Basic Privacy · 0–255"),
                          QString::fromUtf8("Scrambler · 0–32767")}));
}

/* keyEntryError() runs the checks saving runs for the edited key, against the other draft rows, and judges blank
   material on what the key keeps (an unsaved row's own material, else the stored one) without returning it. */
static void
test_key_entry_errors(dsd_qt::DecryptionProfilesModel& profiles) {
    const QString wide = QStringLiteral("112233445566"); // 48 bits: too wide for a legacy destination import
    check(profiles
              .saveProfile({{"uid", "entry-p25"},
                            {"label", "Entry P25"},
                            {"protocol", "p25"},
                            {"mode", "automatic"},
                            {"keys", QVariantList{QVariantMap{{"uid", "key-dispatch"},
                                                              {"label", "Dispatch"},
                                                              {"keyId", 1},
                                                              {"kind", "aes256"},
                                                              {"material", QLatin1String(kAes256Key)}},
                                                  QVariantMap{{"uid", "key-patrol"},
                                                              {"label", "Patrol"},
                                                              {"keyId", 0x20},
                                                              {"kind", "scalar"},
                                                              {"material", "1122334455"}}}}})
              .value("ok")
              .toBool());
    check(profiles
              .saveProfile({{"uid", "entry-mixed"},
                            {"label", "Entry mixed"},
                            {"protocol", "mixed"},
                            {"mode", "automatic"},
                            {"keys", QVariantList{QVariantMap{{"uid", "key-wide"},
                                                              {"label", "Wide"},
                                                              {"keyId", 0x30},
                                                              {"kind", "scalar"},
                                                              {"material", wide}},
                                                  QVariantMap{{"uid", "key-narrow"},
                                                              {"label", "Narrow"},
                                                              {"keyId", 0x31},
                                                              {"kind", "scalar"},
                                                              {"material", "1122334455"}}}}})
              .value("ok")
              .toBool());
    const QVariantList p25Rows = profiles.get("entry-p25").value("keys").toList();
    const QVariantList mixedRows = profiles.get("entry-mixed").value("keys").toList();
    check(p25Rows.size() == 2 && !p25Rows[0].toMap().contains("material"));
    QStringList answers;
    const auto error = [&](const QString& profile, const QVariantList& rows, int index, QVariantMap entry) {
        if (!entry.contains("label")) {
            entry.insert("label", "Edited");
        }
        const QString text = profiles.keyEntryError(profile, rows, index, entry);
        answers << text;
        return text;
    };
    const auto fresh = [](const char* protocol, const char* kind, const QVariant& keyId, const QString& material) {
        QVariantMap entry{
            {"uid", "key-fresh"}, {"protocol", protocol}, {"kind", kind}, {"lookup", "id"}, {"keyId", keyId}};
        if (!material.isNull()) {
            entry.insert("material", material);
        }
        return entry;
    };
    const QString none;
    // Material shape, with counts.
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "40", none)) == "Enter the key material.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "40", "XYZ"))
          == "Key material is hex: use only 0-9 and A-F.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "40", hexDigits(63)))
          == "AES-256 needs 64 hex digits; 63 entered.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes128", "40", hexDigits(31)))
          == "AES-128 needs 32 hex digits; 31 entered.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "tdea", "40", hexDigits(47)))
          == "Triple DES needs 48 hex digits; 47 entered.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "scalar", "40", hexDigits(17)))
          == "DES / RC4 / ADP takes up to 16 hex digits; 17 entered.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "40", hexDigits(64))).isEmpty());
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "40", groupedAes256Key())).isEmpty());
    // A wide key on the default format names the format it fits, where the protocol has it.
    check(error("entry-p25", p25Rows, -1, fresh("p25", "scalar", "40", hexDigits(64)))
          == "64 hex digits is an AES-256 key. Choose AES-256.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "scalar", "40", hexDigits(48)))
          == "48 hex digits is a Triple DES key. Choose Triple DES.");
    check(error("entry-p25", p25Rows, -1, fresh("nxdn", "scalar", "40", hexDigits(32)))
          == "DES / RC4 / ADP takes up to 16 hex digits; 32 entered.");
    check(error("entry-p25", p25Rows, -1, fresh("dmr", "basic", "40", "256"))
          == QString::fromUtf8("Basic Privacy keys are decimal 0–255."));
    check(error("entry-p25", p25Rows, -1, fresh("dmr", "basic", "40", "255")).isEmpty());
    check(error("entry-p25", p25Rows, -1, fresh("nxdn", "scrambler", "40", "32768"))
          == QString::fromUtf8("Scrambler keys are decimal 0–32767."));
    check(error("entry-p25", p25Rows, -1, fresh("dmr", "tdea", "40", hexDigits(48)))
          == "Triple DES keys are not available for this profile protocol.");
    // Key IDs per protocol and lookup, typed or as a number.
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "", hexDigits(64))) == "Enter a key ID.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "G1", hexDigits(64)))
          == "Key IDs are hex digits: use only 0-9 and A-F.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "10000", hexDigits(64)))
          == "Key IDs are hex 0 to FFFF.");
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", "FFFF", hexDigits(64))).isEmpty());
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes256", 0x10000, hexDigits(64)))
          == "Key IDs are hex 0 to FFFF.");
    check(error("entry-p25", p25Rows, -1, fresh("dmr", "aes256", "100", hexDigits(64)))
          == "DMR key IDs are hex 0 to FF.");
    check(error("entry-p25", p25Rows, -1, fresh("dmr", "aes256", "FF", hexDigits(64))).isEmpty());
    const auto destination = [&fresh](const char* protocol, const char* kind, const QVariant& id,
                                      const QString& material) {
        auto entry = fresh(protocol, kind, id, material);
        entry.insert("lookup", "destination");
        return entry;
    };
    check(error("entry-p25", p25Rows, -1, destination("p25", "scalar", "1234", "1234"))
          == "P25 selects keys by the received key ID; destination lookup is not available.");
    check(error("entry-mixed", mixedRows, -1, destination("mixed", "scalar", "0", "1234"))
          == "Destination IDs are decimal 1 to 16777215.");
    check(error("entry-mixed", mixedRows, -1, destination("mixed", "scalar", "16777216", "1234"))
          == "Destination IDs are decimal 1 to 16777215.");
    check(error("entry-mixed", mixedRows, -1, destination("mixed", "scalar", "1A", "1234"))
          == "Destination IDs are decimal digits.");
    check(error("entry-mixed", mixedRows, -1, destination("mixed", "scalar", "16777215", "1234")).isEmpty());
    check(error("entry-mixed", mixedRows, -1, destination("mixed", "aes128", "1234", hexDigits(32)))
          == "Destination lookup supports scalar legacy keys only.");
    const QString fortyBits = "Legacy destination lookup takes keys of at most 40 bits (10 hex digits).";
    check(error("entry-mixed", mixedRows, -1, destination("mixed", "scalar", "1234", wide)) == fortyBits);
    check(error("entry-mixed", mixedRows, -1, destination("mixed", "scalar", "1234", "1122334455")).isEmpty());
    // A stored key switched to destination lookup with blank material is judged on the material it keeps.
    const auto edit = [](const QVariantList& rows, int index, const QVariantMap& fields) {
        QVariantMap entry = rows[index].toMap();
        entry.remove("configured");
        for (auto i = fields.cbegin(); i != fields.cend(); ++i) {
            entry.insert(i.key(), i.value());
        }
        return entry;
    };
    check(error("entry-mixed", mixedRows, 0, edit(mixedRows, 0, {{"lookup", "destination"}, {"keyId", "12345"}}))
          == fortyBits);
    check(error("entry-mixed", mixedRows, 1, edit(mixedRows, 1, {{"lookup", "destination"}, {"keyId", "12345"}}))
              .isEmpty());
    // Shared keyring cells and references, with the edited row left out.
    const QString shared = "Uses the same keyring cells as key \"Dispatch\" (ID 1). Keys wider than 16 hex digits also "
                           "take ID+101, ID+201 and ID+301 in turn.";
    check(error("entry-p25", p25Rows, -1, fresh("p25", "scalar", "102", "1234")) == shared);
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes128", "101", hexDigits(32))) == shared);
    check(error("entry-p25", p25Rows, -1, fresh("p25", "aes128", "100", hexDigits(32))).isEmpty());
    check(error("entry-p25", p25Rows, 0, edit(p25Rows, 0, {{"keyId", "1"}})).isEmpty());
    check(error("entry-p25", p25Rows, 1, edit(p25Rows, 1, {{"keyId", "302"}})) == shared);
    auto duplicate = fresh("p25", "scalar", "50", "1234");
    duplicate.insert("uid", "key-patrol");
    check(error("entry-p25", p25Rows, -1, duplicate) == "Key references must be unique.");
    // A format change needs replacement material; the same format keeps it.
    check(error("entry-p25", p25Rows, 0, edit(p25Rows, 0, {{"kind", "aes128"}}))
          == "Enter replacement material when changing the key format.");
    check(
        error("entry-p25", p25Rows, 0, edit(p25Rows, 0, {{"kind", "aes128"}, {"material", hexDigits(32)}})).isEmpty());
    check(error("entry-p25", p25Rows, 0, edit(p25Rows, 0, {{"label", "Renamed"}})).isEmpty());
    // An unsaved key carries its own material in the draft row: later edits are judged on that, again and again.
    QVariantList draft = p25Rows;
    draft << QVariantMap{{"uid", "key-unsaved"}, {"label", "Unsaved"}, {"keyId", 0x40},
                         {"kind", "aes256"},     {"lookup", "id"},     {"material", hexDigits(64)}};
    check(
        error("entry-p25", draft, 2, edit(draft, 2, {{"label", "Unsaved again"}, {"material", QString()}})).isEmpty());
    draft[2] = edit(draft, 2, {{"label", "Unsaved again"}});
    check(error("entry-p25", draft, 2, edit(draft, 2, {{"material", QString()}})).isEmpty());
    check(error("entry-p25", draft, 2, edit(draft, 2, {{"kind", "scalar"}, {"material", QString()}}))
          == "Enter replacement material when changing the key format.");
    check(error("entry-p25", draft, 2, edit(draft, 2, {{"kind", "scalar"}, {"material", "ABCD"}})).isEmpty());
    // ... and its cells count against a new key.
    check(error("entry-p25", draft, -1, fresh("p25", "scalar", "141", "1234"))
          == "Uses the same keyring cells as key \"Unsaved again\" (ID 40). Keys wider than 16 hex digits also take "
             "ID+101, ID+201 and ID+301 in turn.");
    // A draft row with neither its own nor stored material needs some.
    QVariantMap bare = draft[2].toMap();
    bare.remove("material");
    bare.insert("uid", "key-bare");
    draft[2] = bare;
    check(error("entry-p25", draft, 2, edit(draft, 2, {})) == "Enter the key material.");
    // No answer carries material.
    for (const auto& answer : answers) {
        check(!answer.contains(QLatin1String(kAes256Key).left(16)) && !answer.contains(wide)
              && !answer.contains("1122334455") && !answer.contains(hexDigits(16)));
    }
}

/* Saving refuses blank material on a changed format (stored material would be read with the new format's meaning),
   keeps it on an unchanged one, and names the key in every key error. */
static void
test_key_format_change_and_named_errors(dsd_qt::DecryptionProfilesModel& profiles) {
    const QVariantMap stored{
        {"uid", "key-ten"}, {"label", "Ten"}, {"keyId", 0x10}, {"kind", "scalar"}, {"material", "10"}};
    check(profiles
              .saveProfile({{"uid", "format-change"},
                            {"label", "Format change"},
                            {"protocol", "mixed"},
                            {"mode", "automatic"},
                            {"keys", QVariantList{stored}}})
              .value("ok")
              .toBool());
    QString error;
    const auto before = profiles.configuration("format-change", &error);
    check(error.isEmpty());
    QVariantMap basic = profiles.get("format-change").value("keys").toList().value(0).toMap();
    basic.insert("kind", "basic");
    auto saved = profiles.saveProfile({{"uid", "format-change"}, {"keys", QVariantList{basic}}});
    check(!saved.value("ok").toBool()
          && saved.value("error").toString()
                 == "Key \"Ten\" (ID 10): Enter replacement material when changing the key format.");
    check(profiles.configuration("format-change", &error) == before);
    QVariantMap renamed = profiles.get("format-change").value("keys").toList().value(0).toMap();
    renamed.insert("label", "Ten renamed");
    check(profiles.saveProfile({{"uid", "format-change"}, {"keys", QVariantList{renamed}}}).value("ok").toBool());
    dsd_key_set keys = {};
    const QString hexPath = profiles.configuration("format-change", &error).value("keysHexCsvPath").toString();
    check(error.isEmpty() && dsd_key_set_load_csv(&keys, hexPath.toUtf8().constData(), nullptr, 0) == 0);
    check(keys.count == 1 && keys.entries[0].index == 0x10 && keys.entries[0].value == 0x10);
    dsd_key_set_free(&keys);
    basic.insert("material", "73");
    check(profiles.saveProfile({{"uid", "format-change"}, {"keys", QVariantList{basic}}}).value("ok").toBool());

    const auto saveError = [&profiles](const QVariantMap& key) {
        return profiles
            .saveProfile({{"uid", "named-errors"},
                          {"label", "Named errors"},
                          {"protocol", "p25"},
                          {"mode", "automatic"},
                          {"keys", QVariantList{key}}})
            .value("error")
            .toString();
    };
    check(saveError({{"uid", "key-short"},
                     {"label", "Dispatch"},
                     {"keyId", 1},
                     {"kind", "aes256"},
                     {"material", hexDigits(63)}})
          == "Key \"Dispatch\" (ID 1): AES-256 needs 64 hex digits; 63 entered.");
    check(saveError({{"uid", "key-short"}, {"keyId", 0x1A}, {"kind", "scalar"}, {"material", hexDigits(64)}})
          == "Key ID 1A: 64 hex digits is an AES-256 key. Choose AES-256.");
    check(saveError({{"uid", "key-short"},
                     {"label", "Dispatch"},
                     {"keyId", 0x10000},
                     {"kind", "aes256"},
                     {"material", hexDigits(64)}})
          == "Key \"Dispatch\" (ID 10000): Key IDs are hex 0 to FFFF.");
    check(profiles.get("named-errors").isEmpty());
}

/* A profile's hex material drops every Unicode space, '-' and ':' grouping and a 0x/0X prefix; vendor grammars keep
   their own rules, the direct-key protocol rule is session_args', and configuration() hands out normalised material. */
static void
test_hex_normalisation(dsd_qt::DecryptionProfilesModel& profiles) {
    // Vendor grammars are untouched (baseline): grouping they never took stays refused, their own forms still work.
    QString dashed = QLatin1String(kAes256Key).left(32);
    dashed.insert(8, '-');
    check(!profiles
               .saveProfile({{"uid", "vendor-grouped"},
                             {"label", "Vendor grouped"},
                             {"protocol", "dmr"},
                             {"mode", "vendor"},
                             {"vendorType", "tytEp"},
                             {"vendorValue", dashed}})
               .value("ok")
               .toBool());
    check(!profiles
               .saveProfile({{"uid", "vendor-grouped"},
                             {"label", "Vendor grouped"},
                             {"protocol", "dmr"},
                             {"mode", "vendor"},
                             {"vendorType", "kenwood"},
                             {"vendorValue", "1-2"}})
               .value("ok")
               .toBool());
    check(profiles
              .saveProfile({{"uid", "vendor-grouped"},
                            {"label", "Vendor grouped"},
                            {"protocol", "dmr"},
                            {"mode", "vendor"},
                            {"vendorType", "tytEp"},
                            {"vendorValue", " 0x" + QString::fromLatin1(kAes256Key).left(32).toLower() + " "}})
              .value("ok")
              .toBool());
    QString error;
    check(profiles.configuration("vendor-grouped", &error).value("decryptionVendorArgs").toStringList()
          == (QStringList{"-5", QLatin1String(kAes256Key).left(16) + ' ' + QLatin1String(kAes256Key).mid(16, 16)}));

    const auto direct = [&profiles](const char* uid, const char* protocol, const QString& value) {
        return profiles.saveProfile({{"uid", uid},
                                     {"label", uid},
                                     {"protocol", protocol},
                                     {"mode", "direct"},
                                     {"directType", "hex"},
                                     {"directValue", value}});
    };
    check(direct("direct-nxdn", "nxdn", groupedAes256Key()).value("ok").toBool());
    const auto refused = direct("direct-p25-short", "p25", "12 34-56:78 90");
    check(!refused.value("ok").toBool() && refused.value("error").toString() == "P25 AES needs 32 or 64 hex digits.");

    // configuration() hands the session and a live apply the material as the decoder takes it; the stored row keeps
    // what was typed.
    check(direct("direct-p25", "p25", groupedAes256Key()).value("ok").toBool());
    const auto config = profiles.configuration("direct-p25", &error);
    check(error.isEmpty() && config.value("encKeyType").toString() == "hex"
          && config.value("encKeyValue").toString() == QLatin1String(kAes256Key));
    check(storedRow("direct-p25").value("directValue").toString() == groupedAes256Key());
    check(profiles
              .saveProfile({{"uid", "direct-basic"},
                            {"label", "Direct basic"},
                            {"protocol", "dmr"},
                            {"mode", "direct"},
                            {"directType", "basic"},
                            {"directValue", " 73 "}})
              .value("ok")
              .toBool());
    check(profiles.configuration("direct-basic", &error).value("encKeyValue").toString() == "73");
}

/* A P25 AES-256 managed key compiles to a hex collection the decoder's own importer files under its key ID and the
   three AES segment cells, for key ID 0 and a non-decimal ID, from grouped material too. */
static void
test_aes256_profile_imports(dsd_qt::DecryptionProfilesModel& profiles) {
    for (const quint32 id : {0U, 0xBEEFU}) {
        const QString uid = QStringLiteral("aes256-%1").arg(id, 0, 16);
        check(profiles
                  .saveProfile({{"uid", uid},
                                {"label", "AES-256"},
                                {"protocol", "p25"},
                                {"mode", "automatic"},
                                {"keys", QVariantList{QVariantMap{{"uid", "key-aes256"},
                                                                  {"label", "Dispatch"},
                                                                  {"keyId", id},
                                                                  {"kind", "aes256"},
                                                                  {"lookup", "id"},
                                                                  {"material", groupedAes256Key()}}}}})
                  .value("ok")
                  .toBool());
        QString error;
        const QString path = profiles.configuration(uid, &error).value("keysHexCsvPath").toString();
        check(error.isEmpty() && importsAes256(path, id));
    }
}

/* Issue #580 restore: an AES-256 profile definition (grouped material) compiles at load into a collection the
   importer reads back whole. */
static void
test_aes256_definition_compiles_at_load() {
    const QJsonObject key{{"uid", "key-restored"}, {"label", "Dispatch"}, {"keyId", 0x2A},
                          {"kind", "aes256"},      {"lookup", "id"},      {"material", groupedAes256Key()}};
    seedStore({QJsonObject{{"uid", "restored-aes256"},
                           {"label", "Restored AES-256"},
                           {"protocol", "p25"},
                           {"mode", "automatic"},
                           {"force", 0},
                           {"keySource", "managed"},
                           {"keys", QJsonArray{key}}}});
    dsd_qt::DecryptionProfilesModel loaded;
    QString error;
    const QString path = loaded.configuration("restored-aes256", &error).value("keysHexCsvPath").toString();
    check(error.isEmpty() && storedRow("restored-aes256").value("compiled").isObject() && importsAes256(path, 0x2A));
}

/* A restored profile whose key ID or force is past its type's range (a backup keeps a large JSON number as a 64-bit
   integer) fails its check rather than compile with the low 32 bits: key ID 2A, force 1. */
static void
test_definitions_past_int_range() {
    const qint64 past = qint64(1) << 32;
    const QJsonObject key{{"uid", "key-oversized"}, {"label", "Dispatch"}, {"keyId", past + 0x2A},
                          {"kind", "aes256"},       {"lookup", "id"},      {"material", groupedAes256Key()}};
    QJsonObject valid = key;
    valid.insert("keyId", 0x2A);
    seedStore({QJsonObject{{"uid", "oversized-key"},
                           {"label", "Oversized key"},
                           {"protocol", "p25"},
                           {"mode", "automatic"},
                           {"force", 0},
                           {"keySource", "managed"},
                           {"keys", QJsonArray{key}}},
               QJsonObject{{"uid", "oversized-force"},
                           {"label", "Oversized force"},
                           {"protocol", "p25"},
                           {"mode", "automatic"},
                           {"force", past + 1},
                           {"keySource", "managed"},
                           {"keys", QJsonArray{valid}}}});
    const dsd_qt::DecryptionProfilesModel loaded;
    for (const char* uid : {"oversized-key", "oversized-force"}) {
        QString error;
        loaded.configuration(uid, &error);
        check(!error.isEmpty());
        check(!storedRow(uid).value("compiled").isObject());
    }
}

/* Issue #828: a profiles file that could not be read loads empty and is logged, and the first save keeps it byte for
   byte, logging the name it was kept as, instead of writing over every profile in it. */
static void
test_unreadable_store_is_kept() {
    const QString path = dsd_qt::json_store_path("decryption_profiles.json");
    const QByteArray junk("[{\"uid\":\"lost\",");
    {
        QFile broken(path);
        check(broken.open(QIODevice::WriteOnly | QIODevice::Truncate) && broken.write(junk) == junk.size());
    }
    dsd_qt::DecryptionProfilesModel loaded;
    check(loaded.get("lost").isEmpty() && storeBytes() == junk);
    check(warningsContaining("decryption_profiles.json could not be read (") == 1);
    check(loaded.saveProfile({{"uid", "after-loss"}, {"label", "New"}, {"protocol", "p25"}, {"mode", "automatic"}})
              .value("ok")
              .toBool());
    QFile kept(path + ".unreadable-1");
    check(kept.open(QIODevice::ReadOnly) && kept.readAll() == junk);
    check(warningsContaining("It was kept as decryption_profiles.json.unreadable-1") == 1);
    check(storedRow("after-loss").value("label").toString() == "New");
    check(kept.remove());
}

/* The P25 Simulcast preset (-mq) migrates a legacy key as a P25 profile, and a non-legacy profile of another
   protocol is refused at start for it. */
static void
test_simulcast_preset_is_p25(dsd_qt::DecryptionProfilesModel& profiles, dsd_qt::SavedSystemsModel& systems) {
    check(systems.add({{"name", "Simulcast"},
                       {"sourceType", "rtltcp"},
                       {"host", "127.0.0.1"},
                       {"port", 1234},
                       {"freqMhz", "851.0125"},
                       {"decodeFlag", "-mq"},
                       {"encKeyType", "hex"},
                       {"encKeyValue", QLatin1String(kAes256Key)},
                       {"encForceKey", 0}}));
    const int index = systems.count() - 1;
    const QString uid = systems.get(index).value("uid").toString();
    check(profiles.migrateLegacySystems());
    check(profiles.get(uid).value("protocol").toString() == "p25");
    check(
        !dsd_session::profile_compatible(dsd_qt::system_input({{"decryptionProtocol", "dmr"}, {"decodeFlag", "-mq"}})));
    check(
        dsd_session::profile_compatible(dsd_qt::system_input({{"decryptionProtocol", "p25"}, {"decodeFlag", "-mq"}})));
    check(profiles
              .saveProfile({{"uid", "dmr-only"},
                            {"label", "DMR only"},
                            {"protocol", "dmr"},
                            {"mode", "direct"},
                            {"directType", "basic"},
                            {"directValue", "7"}})
              .value("ok")
              .toBool());
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);
    builder.setDecryptionProfiles(&profiles);
    QVariantMap system = systems.get(index);
    check(builder.build(system).value("ok").toBool());
    system.insert("decryptionProfileUid", "dmr-only");
    const auto refused = builder.build(system);
    check(!refused.value("ok").toBool() && refused.value("error").toString() == "encryption");
    // The mismatch is named as such, not as a key type to choose, and the start screen reads it as the profile's.
    const QString mismatch =
        QStringLiteral("The decryption profile is for another protocol. Choose a profile for this system's protocol.");
    check(refused.value("errorText").toString() == mismatch && refused.value("profileError").toString() == mismatch);
    check(builder.savedRowError(system) == mismatch);
}

namespace {
/* A host that records whether a start reached it. */
class StartHost : public dsd_qt::DecoderHost {
  public:
    bool started = false;

    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return {};
    }

    bool
    start(const QStringList&) override {
        started = true;
        return true;
    }

    void
    stop() override {}
};
} // namespace

/* A saved system whose decryption profile cannot be used is refused with the profile's own sentence (its key file is
   gone, the profile is gone), in "profileError" beside the encryption error the start screen maps; the row check of
   Add sites and the wizard shows that sentence. A key refusal that is not the profile's carries none. */
static void
test_profile_refusal_reaches_start(dsd_qt::DecryptionProfilesModel& profiles, dsd_qt::SavedSystemsModel& systems) {
    const QVariantMap key{{"uid", "key-gone"},
                          {"label", "Gone"},
                          {"keyId", 5},
                          {"kind", "aes128"},
                          {"material", "00112233445566778899AABBCCDDEEFF"}};
    check(profiles
              .saveProfile({{"uid", "file-gone"},
                            {"label", "File gone"},
                            {"protocol", "p25"},
                            {"mode", "automatic"},
                            {"keys", QVariantList{key}}})
              .value("ok")
              .toBool());
    QString error;
    const QString keys = profiles.configuration("file-gone", &error).value("keysHexCsvPath").toString();
    check(error.isEmpty() && !keys.isEmpty() && QFile::remove(keys));
    const QString fileGone =
        QStringLiteral("A profile file is missing or cannot be read. Edit the profile and reselect its key source.");
    const QVariantMap system{{"uid", "00000000-0000-4000-8000-00000000f11e"},
                             {"name", "Profiled"},
                             {"sourceType", "rtltcp"},
                             {"host", "127.0.0.1"},
                             {"port", 1234},
                             {"freqMhz", "851.5"},
                             {"decodeFlag", "-ft"},
                             {"decryptionProfileUid", "file-gone"}};
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);
    builder.setDecryptionProfiles(&profiles);
    check(builder.savedRowError(system) == fileGone);
    const QVariantMap built = builder.build(system);
    check(!built.value("ok").toBool() && built.value("error").toString() == "encryption"
          && built.value("category").toString() == "item" && built.value("profileError").toString() == fileGone);
    StartHost host;
    const QVariantMap started = builder.start(system, &host, QStringLiteral("saved"));
    check(!started.value("ok").toBool() && !started.value("started").toBool() && !host.started);
    check(started.value("error").toString() == "encryption" && started.value("category").toString() == "item"
          && started.value("profileError").toString() == fileGone);

    QVariantMap gone = system;
    gone.insert("decryptionProfileUid", "no-such-profile");
    check(builder.build(gone).value("profileError").toString()
          == "The decryption profile is missing. Select another profile.");
    check(builder.savedRowError(gone) == "The decryption profile is missing. Select another profile.");

    QVariantMap direct = system;
    direct.remove("decryptionProfileUid");
    direct.insert("encKeyType", "basic");
    direct.insert("encKeyValue", "999");
    const QVariantMap keyRefused = builder.build(direct);
    check(!keyRefused.value("ok").toBool() && keyRefused.value("error").toString() == "encryption"
          && !keyRefused.contains("profileError"));
    check(builder.build(direct).value("errorText").toString() == "Enter a basic key from 0 to 255.");
}

/* Issue #1037 B4 (rule Q, T4, S14): a stored row whose runtime reference or compiled reference is no reference
   (1 to 63 letters, digits, '_' or '-', not starting with '-') is not usable: configuration() asks for the profile to
   be saved again, whatever persistence does, and the stored row keeps its definition and that reference until a user
   save gives it a fresh one. A definition-only row with such a reference is not compiled; one with none gets a fresh
   reference. A U+0000 inside a reference is judged on the whole text, never on the part before it. A start of a
   system that uses such a row shows the profile's sentence. */
static QJsonObject
withRef(QJsonObject row, const QString& runtimeRef, const QString& compiledRef) {
    row.insert("runtimeRef", runtimeRef);
    QJsonObject compiled = row.value("compiled").toObject();
    compiled.insert("decryptionProfileRef", compiledRef);
    row.insert("compiled", compiled);
    return row;
}

static void
test_stored_references_outside_the_grammar(dsd_qt::SavedSystemsModel& systems) {
    seedStore({});
    QJsonObject none;
    {
        dsd_qt::DecryptionProfilesModel model;
        check(model.saveProfile({{"uid", "ref-template"}, {"label", "Template"}, {"protocol", "p25"}, {"mode", "none"}})
                  .value("ok")
                  .toBool());
        none = storedRow("ref-template");
    }
    const QString good = none.value("runtimeRef").toString();
    check(!good.isEmpty() && none.value("compiled").toObject().value("decryptionProfileRef").toString() == good);
    const QString nul = QStringLiteral("ab") + QChar(0) + QStringLiteral("-x");
    const auto named = [&none](const char* uid) {
        QJsonObject row = none;
        row.insert("uid", uid);
        row.insert("label", uid);
        return row;
    };
    QJsonObject definitionBad = named("def-bad");
    definitionBad.remove("compiled");
    definitionBad.insert("runtimeRef", "-SENTINEL");
    QJsonObject definitionNul = named("def-nul");
    definitionNul.remove("compiled");
    definitionNul.insert("runtimeRef", nul);
    QJsonObject definitionEmpty = named("def-empty"); /* supplied, and empty: no reference */
    definitionEmpty.remove("compiled");
    definitionEmpty.insert("runtimeRef", "");
    QJsonObject definitionAbsent = named("def-absent");
    definitionAbsent.remove("compiled");
    definitionAbsent.remove("runtimeRef");
    const QJsonArray rows{named("ref-ok"),
                          withRef(named("ref-runtime"), "-SENTINEL", good),
                          withRef(named("ref-compiled"), good, "--print-config"),
                          withRef(named("ref-empty"), good, ""),
                          withRef(named("ref-nul"), nul, nul),
                          withRef(named("ref-long"), good, QString(64, QLatin1Char('a'))),
                          definitionBad,
                          definitionNul,
                          definitionEmpty,
                          definitionAbsent};
    seedStore(rows);
    static const char* const refused[] = {"ref-runtime", "ref-compiled", "ref-empty", "ref-nul",
                                          "ref-long",    "def-bad",      "def-nul",   "def-empty"};
    QByteArray afterLoad;
    for (int construction = 0; construction < 2; ++construction) {
        dsd_qt::DecryptionProfilesModel loaded;
        check(loaded.count() == rows.size());
        QString error;
        check(!loaded.configuration("ref-ok", &error).isEmpty() && error.isEmpty());
        const QString fresh = loaded.configuration("def-absent", &error).value("decryptionProfileRef").toString();
        check(error.isEmpty() && !fresh.isEmpty() && fresh != good
              && storedRow("def-absent").value("runtimeRef") == fresh);
        for (const char* uid : refused) {
            check(loaded.configuration(uid, &error).isEmpty() && error == kResaveError);
            /* the stored row keeps its definition and its reference as written */
            QJsonObject want;
            for (const auto& value : rows) {
                if (value.toObject().value("uid").toString() == QLatin1String(uid)) {
                    want = value.toObject();
                }
            }
            check(storedRow(uid) == want);
        }
        if (construction == 0) {
            afterLoad = storeBytes();
        } else {
            check(storeBytes() == afterLoad); /* nothing compiled again, nothing rewritten */
        }
    }

    /* A start of a system that uses one says the profile's sentence, not the decoder's. */
    dsd_qt::DecryptionProfilesModel loaded;
    const QVariantMap system{{"uid", "00000000-0000-4000-8000-0000000b4a11"},
                             {"name", "Referenced"},
                             {"sourceType", "rtltcp"},
                             {"host", "127.0.0.1"},
                             {"port", 1234},
                             {"freqMhz", "851.5"},
                             {"decodeFlag", "-ft"},
                             {"decryptionProfileUid", "def-bad"}};
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);
    builder.setDecryptionProfiles(&loaded);
    const QVariantMap built = builder.build(system);
    check(!built.value("ok").toBool() && built.value("error").toString() == "encryption"
          && built.value("profileError").toString() == kResaveError);
    check(!QJsonDocument::fromVariant(built).toJson().contains("SENTINEL"));

    /* A user save issues a fresh reference, and the row is usable again. */
    check(loaded.saveProfile({{"uid", "ref-runtime"}, {"label", "Saved again"}}).value("ok").toBool());
    QString error;
    const QString saved = loaded.configuration("ref-runtime", &error).value("decryptionProfileRef").toString();
    check(error.isEmpty() && !saved.isEmpty() && saved != "-SENTINEL"
          && storedRow("ref-runtime").value("runtimeRef").toString() == saved);
    check(loaded.saveProfile({{"uid", "def-nul"}, {"label", "Saved again"}}).value("ok").toBool());
    check(!loaded.configuration("def-nul", &error).isEmpty() && error.isEmpty());

    /* The refusal does not depend on persistence: a load that cannot persist what it compiled still refuses. */
    seedStore(QJsonArray{withRef(named("ref-runtime"), "-SENTINEL", good), definitionAbsent});
    const QString directory = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    DsdTestDeniedAccess readOnly(directory, DsdTestDeniedAccess::Access::Write);
    check(readOnly.applied());
    const QString probe = directory + "/write-probe";
    if (writePrivate(probe, QByteArray())) {
        check(readOnly.restore() && QFile::remove(probe));
        std::fputs("SKIP: the read-only data directory is still writable; reference persist-failure check skipped\n",
                   stderr);
    } else {
        dsd_qt::DecryptionProfilesModel unpersisted;
        check(readOnly.restore());
        check(unpersisted.configuration("ref-runtime", &error).isEmpty() && error == kResaveError);
    }
}

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    dsd_test_qt_isolate_paths();
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::ScanListsModel scans;
    dsd_qt::DecryptionProfilesModel profiles;
    profiles.setReferences(&systems, &scans);
    const QString secret = QStringLiteral("1234567890ABCDEF1122334455667788");
    const QVariantMap entry{
        {"uid", "key-a"}, {"label", "Dispatch"}, {"keyId", 17}, {"kind", "aes128"}, {"material", secret}};
    auto saved = profiles.saveProfile({{"uid", "profile-a"},
                                       {"label", "System A"},
                                       {"protocol", "p25"},
                                       {"mode", "automatic"},
                                       {"keys", QVariantList{entry}}});
    check(saved.value("ok").toBool());
    QString error;
    const auto config = profiles.configuration("profile-a", &error);
    check(error.isEmpty());
    const QByteArray metadata = QJsonDocument::fromVariant(profiles.get("profile-a")).toJson();
    check(!metadata.contains(secret.toUtf8()) && !metadata.contains("material"));
    dsd_key_set keys = {};
    check(dsd_key_set_load_csv(&keys, config.value("keysHexCsvPath").toString().toUtf8().constData(), nullptr, 0) == 0);
    check(keys.count == 2 && keys.entries[0].index == 17 && keys.entries[1].index == 17 + 0x101);
    dsd_key_set_free(&keys);
    const QVariantMap collision{
        {"uid", "key-b"}, {"label", "Other"}, {"keyId", 17 + 0x101}, {"kind", "scalar"}, {"material", "1234"}};
    saved = profiles.saveProfile({{"uid", "profile-a"}, {"keys", QVariantList{entry, collision}}});
    check(!saved.value("ok").toBool());
    check(profiles.get("profile-a").value("keyCount").toInt() == 1);
    check(profiles.configuration("profile-a", &error) == config);

    systems.add({{"name", "Legacy"},
                 {"sourceType", "rtltcp"},
                 {"host", "127.0.0.1"},
                 {"port", 1234},
                 {"freqMhz", "851.5"},
                 {"decodeFlag", "-ft"},
                 {"encKeyType", "hex"},
                 {"encKeyValue", secret},
                 {"encForceKey", 0}});
    const QString systemUid = systems.get(0).value("uid").toString();
    check(profiles.migrateLegacySystems());
    check(systems.get(0).value("decryptionProfileUid").toString() == systemUid);
    check(systems.keyValueForUid(systemUid).isEmpty());
    check(profiles.configuration(systemUid, &error).value("encKeyValue").toString() == secret);
    const int migratedCount = profiles.count();
    check(profiles.migrateLegacySystems() && profiles.count() == migratedCount);
    test_unprofiled_legacy_migration(profiles, systems, secret);
    test_legacy_migration_beside_another_profile(profiles, systems);
    {
        // Closed before the next save: Windows does not replace a file that is open.
        QFile store(dsd_qt::json_store_path("saved_systems.json"));
        check(store.open(QIODevice::ReadOnly) && !store.readAll().contains(secret.toUtf8()));
    }
    check(!profiles.removeProfile(systemUid).value("ok").toBool());
    dsd_qt::SessionArgsBuilder builder(nullptr);
    builder.setSavedSystems(&systems);
    builder.setDecryptionProfiles(&profiles);
    check(builder.build(systems.get(0)).value("ok").toBool());
    check(!QJsonDocument::fromVariant(builder.build(systems.get(0))).toJson().contains(secret.toUtf8()));

    const QString file = dsd_qt::json_store_path("decryption_profiles.json");
    check(QFile::rename(file, file + ".saved"));
    check(QDir().mkdir(file));
    saved = profiles.saveProfile({{"uid", "profile-a"}, {"label", "Failed rename"}});
    check(!saved.value("ok").toBool() && profiles.get("profile-a").value("label").toString() == "System A");
    check(profiles.configuration("profile-a", &error) == config);
    check(QDir().rmdir(file) && QFile::rename(file + ".saved", file));
    dsd_qt::DecryptionProfilesModel reopened;
    check(reopened.count() == profiles.count());
    check(reopened.configuration(systemUid, &error).value("encKeyValue").toString() == secret);
    saved = profiles.saveProfile({{"uid", "vendor-test"},
                                  {"label", "Vendor"},
                                  {"protocol", "dmr"},
                                  {"mode", "vendor"},
                                  {"vendorType", "tytEp"},
                                  {"vendorValue", secret}});
    check(saved.value("ok").toBool());
    const auto vendor = profiles.configuration("vendor-test", &error);
    check(vendor.value("decryptionVendorArgs").toStringList()
          == (QStringList{"-5", secret.left(16) + ' ' + secret.mid(16)}));
    check(!QJsonDocument::fromVariant(profiles.get("vendor-test")).toJson().contains(secret.left(16).toUtf8()));
    check(!profiles.saveProfile({{"uid", "vendor-test"}, {"vendorType", "csi"}}).value("ok").toBool());
    check(!profiles.saveProfile({{"uid", "vendor-test"}, {"vendorType", "kenwood"}, {"vendorValue", "32768"}})
               .value("ok")
               .toBool());
    check(profiles.configuration("vendor-test", &error) == vendor);
    check(
        !dsd_session::profile_compatible(dsd_qt::system_input({{"decryptionProtocol", "m17"}, {"decodeFlag", "-fs"}})));
    check(
        dsd_session::profile_compatible(dsd_qt::system_input({{"decryptionProtocol", "dmr"}, {"decodeFlag", "-fs"}})));
    /* ProVoice (-fp) has no profile protocol: it is not dPMR, so it takes any profile; dPMR (-fm) also takes an NXDN
       profile's scrambler. */
    check(
        dsd_session::profile_compatible(dsd_qt::system_input({{"decryptionProtocol", "nxdn"}, {"decodeFlag", "-fp"}})));
    check(
        dsd_session::profile_compatible(dsd_qt::system_input({{"decryptionProtocol", "nxdn"}, {"decodeFlag", "-fm"}})));
    test_qml_and_session_protocols_agree();
    test_key_kinds(profiles);
    test_key_entry_errors(profiles);
    test_key_format_change_and_named_errors(profiles);
    test_hex_normalisation(profiles);
    QTemporaryDir fixtureDir;
    const QString vertexCsv = fixtureDir.filePath("vertex.csv");
    check(fixtureDir.isValid() && writePrivate(vertexCsv, "key_hex,keystream_spec\n1,8:AA\n"));
    test_static_and_vertex_vendor_values(profiles, vertexCsv);
    test_attached_key_csv_without_usable_row(profiles, fixtureDir.path());
    test_legacy_migration_continues_past_refused_csv(profiles, systems, fixtureDir.path(), secret);
    test_aes256_profile_imports(profiles);
    test_simulcast_preset_is_p25(profiles, systems);
    test_profile_refusal_reaches_start(profiles, systems);
    test_analog_scan_entries_hold_no_profile(profiles, systems, scans, entry);
    test_simplex_scan_entries_hold_no_profile(profiles, systems, scans);
    dsd_neo_log_set_tap(captureWarning, nullptr);
    test_compiled_rows_load_unchanged();
    test_definitions_compile_at_load(secret);
    test_load_compile_persist_failure(secret);
    test_compile_refuses_linked_directories(secret);
    test_remove_follows_no_link(secret);
    test_aes256_definition_compiles_at_load();
    test_definitions_past_int_range();
    test_unreadable_store_is_kept();
    test_vendor_definitions_refused_at_load(vertexCsv);
    test_attached_key_csv_definitions_at_load(fixtureDir.path());
    test_attached_key_csv_judged_once_per_load(fixtureDir.path());
    test_stored_references_outside_the_grammar(systems);
    return 0;
}
