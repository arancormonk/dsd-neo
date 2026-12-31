// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "backup_library.h"

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QSet>
#include <QSharedPointer>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "app_prefs.h"
#include "backup_archive.h"
#include "import_kinds.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "platform_path.h"

namespace dsd_qt {
namespace backup {

using dsd_library::Library;
using dsd_library::Row;
using dsd_library::Status;
using dsd_library::Store;

namespace {

struct StoreName {
    Store store = Store::Systems;
    const char* name = nullptr;
};

constexpr StoreName kStores[] = {{Store::Systems, kSavedSystemsStore},
                                 {Store::ScanLists, kScanListsStore},
                                 {Store::Profiles, kDecryptionProfilesStore},
                                 {Store::Settings, "settings.json"}};
constexpr std::size_t kStoreCount = sizeof kStores / sizeof kStores[0];

/* An import as it was seen. */
struct ImportLook {
    std::string path;
    dsd_app_import_state state = DSD_APP_IMPORT_NO_RECORD;
    dsd_app_import_seen seen = {};
};

enum class Outcome { Read, Busy, Failed };

} // namespace

struct LibraryLook {
    /* Kept, for the ids that it gave to records without one are the same when it reads them again. */
    Library library;
    std::string mark;
    std::array<std::vector<Row>, kStoreCount> rows;
    std::vector<ImportLook> imports;
    /* By their real paths. */
    QMap<QString, dsd_file_mark_t> bundleFiles;
    /* The real paths of the records beside the imports. */
    QSet<QString> records;
    /* All of it was read. */
    bool whole = false;
};

namespace {

/* ---- The look ---- */

bool
same_mark(const dsd_file_mark_t& a, const dsd_file_mark_t& b) {
    return a.object.kind == 0 ? b.object.kind == 0 : dsd_file_mark_same(&a, &b) == 1;
}

bool
same_object(const dsd_file_object_t& a, const dsd_file_object_t& b) {
    return a.kind == 0 ? b.kind == 0 : dsd_file_object_same(&a, &b) == 1;
}

bool
same_import(const ImportLook& a, const ImportLook& b) {
    return a.path == b.path && a.state == b.state && same_mark(a.seen.file, b.seen.file)
           && same_mark(a.seen.record, b.seen.record) && same_object(a.seen.bundle, b.seen.bundle);
}

bool
same_row(const Row& a, const Row& b) {
    return a.uid == b.uid && a.fields == b.fields;
}

int
add_name(const char* name, void* names) {
    static_cast<QStringList*>(names)->append(QString::fromUtf8(name));
    return 0;
}

/* What is at @p path, no link followed; OTHER for nothing. False when nobody can tell. */
bool
type_at(const QString& path, dsd_path_type* type) {
    *type = DSD_PATH_TYPE_OTHER;
    return dsd_path_type_nofollow(platform_path(path).constData(), type) >= 0;
}

/* Puts the regular files right in @p folder to @p files and its folders to @p folders. False when it cannot be told of a
 * name what it is. What went meanwhile is not there, which the next look shows. */
bool
look_into(const QString& folder, QMap<QString, dsd_file_mark_t>* files, QStringList* folders) {
    QStringList names;
    if (dsd_dir_list_all(platform_path(folder).constData(), add_name, &names) != 0) {
        return json_store_definitely_missing(folder);
    }
    return std::all_of(names.cbegin(), names.cend(), [&](const QString& name) {
        const QString path = folder + QLatin1Char('/') + name;
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        dsd_file_mark_t mark = {};
        const bool told = type_at(path, &type);
        if (type == DSD_PATH_TYPE_DIR) {
            folders->append(path);
        } else if (type == DSD_PATH_TYPE_FILE) {
            if (dsd_path_file_mark(platform_path(path).constData(), &mark) != 0) {
                return json_store_definitely_missing(path);
            }
            files->insert(path, mark);
        }
        return told;
    });
}

/* The files below `bundles` in @p imports, a real path, so theirs are too. Ends early when @p cancel is raised. False when
 * not all of them can be told. */
bool
walk_bundles(const QString& imports, const std::atomic<bool>* cancel, QMap<QString, dsd_file_mark_t>* files) {
    QStringList folders{imports + QStringLiteral("/bundles")};
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    if (imports.isEmpty()) {
        return true;
    }
    const bool told = type_at(folders.first(), &type);
    if (type != DSD_PATH_TYPE_DIR) {
        return told; // no import is looked for in what is no folder
    }
    while (!folders.isEmpty() && !detail::raised(cancel)) {
        if (!look_into(folders.takeLast(), files, &folders)) {
            return false;
        }
    }
    return true;
}

using ImportList = std::unique_ptr<dsd_app_import_list, void (*)(dsd_app_import_list*)>;

Outcome
read_imports(dsd_app_import_list* list, std::vector<ImportLook>* looks) {
    const dsd_app_imports_answer answer = dsd_app_import_list_read(list);
    std::transform(list->entries, list->entries + list->count + list->gone, std::back_inserter(*looks),
                   [](const dsd_app_import_entry& entry) { return ImportLook{entry.path, entry.state, entry.seen}; });
    return answer == DSD_APP_IMPORTS_READ   ? Outcome::Read
           : answer == DSD_APP_IMPORTS_BUSY ? Outcome::Busy
                                            : Outcome::Failed;
}

QString
config_folder() {
    return QDir::cleanPath(QDir::fromNativeSeparators(QString::fromUtf8(dsd_managed_config_dir())));
}

/* ---- The rows ---- */

/* How to start the system of @p rr; empty when it does not say. */
QJsonObject
recipe_of(const dsd_rr_provenance& rr) {
    const char* const protocol = dsd_rr_protocol_token(rr.recipe.protocol);
    if (rr.recipe.present == 0 || protocol == nullptr || rr.recipe.tune_hz < 1) {
        return {};
    }
    return {{QStringLiteral("protocol"), QString::fromLatin1(protocol)},
            {QStringLiteral("tuneHz"), static_cast<qint64>(rr.recipe.tune_hz)},
            {QStringLiteral("trunking"), rr.recipe.trunking != 0},
            {QStringLiteral("scanList"), rr.recipe.scan_list != 0},
            {QStringLiteral("simulcast"), rr.recipe.simulcast != 0},
            {QStringLiteral("esk"), rr.recipe.esk != 0},
            {QStringLiteral("systemName"), QString::fromUtf8(rr.system_name)},
            {QStringLiteral("siteLabel"), QString::fromUtf8(rr.site_label)}};
}

/* The row of imported_files.json for @p entry, an import of the config folder @p root. */
QJsonObject
index_row(const dsd_app_import_entry& entry, const QString& root) {
    const dsd_import_record& record = entry.record;
    const dsd_rr_provenance& rr = record.rr;
    const QString name = QString::fromUtf8(dsd_app_import_shown_name(&entry));
    if (entry.state != DSD_APP_IMPORT_VALID) {
        return {{QStringLiteral("name"), name}, {QStringLiteral("type"), QString()}};
    }
    const bool fetched = rr.sid > 0;
    const QString bundle = QString::fromLatin1(record.bundle);
    QJsonObject row{
        {QStringLiteral("name"), name},
        {QStringLiteral("path"), QDir::fromNativeSeparators(QString::fromUtf8(entry.path))},
        {QStringLiteral("type"), import_type_of(rr.kind)},
        {QStringLiteral("importedAt"), static_cast<qint64>(rr.imported_at)},
        {QStringLiteral("origin"), fetched ? QStringLiteral("radioreference") : QString()},
        {QStringLiteral("rrSid"), rr.sid},
        {QStringLiteral("rrKind"), fetched ? QString::fromLatin1(rr.kind) : QString()},
        {QStringLiteral("rrSiteIds"), QString::fromUtf8(rr.site_ids)},
        {QStringLiteral("rrPartialEnc"), rr.partial_enc_as_de != 0},
        {QStringLiteral("bundleRoot"),
         bundle.isEmpty() ? QString() : root + QStringLiteral("/imports/bundles/") + bundle},
    };
    if (record.counted != 0) {
        row.insert(QStringLiteral("accepted"), record.usable);
        row.insert(QStringLiteral("skipped"), record.malformed);
    }
    // An answer that only a newer version knows: older ones go by rrPartialEnc then.
    if (record.policy >= DSD_RR_TG_KEEP_ENABLED && record.policy <= DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL) {
        row.insert(QStringLiteral("rrEncryptionPolicy"), record.policy);
    }
    const QJsonObject recipe = recipe_of(rr);
    if (!recipe.isEmpty()) {
        row.insert(QStringLiteral("rrRecipe"), recipe);
    }
    return row;
}

QJsonArray
index_rows(const dsd_app_import_list& list, const QString& root) {
    QJsonArray rows;
    for (std::size_t i = 0; i < list.count; ++i) {
        rows.append(index_row(list.entries[i], root));
    }
    return rows;
}

/* The settings, or the records of another store, as Qt reads what the window would write. Null when it cannot: a number
 * beyond a double is kept by the library. */
QJsonDocument
document_of(Store store, const std::vector<Row>& rows) {
    const dsd_library::Json text = dsd_library::join_rows(store, rows);
    return QJsonDocument::fromJson(QByteArray::fromRawData(text.data(), static_cast<qsizetype>(text.size())));
}

QJsonArray
without_added_by(QJsonArray systems) {
    for (qsizetype i = 0; i < systems.size(); ++i) {
        QJsonObject system = systems.at(i).toObject();
        system.remove(QLatin1String("addedBy"));
        systems.replace(i, system);
    }
    return systems;
}

/* Puts the library's @p settings beside the window's own in @p prefs. One that is no single value reads as its default,
 * and is left out, which a restore takes for the same. */
void
take_settings(const QJsonObject& settings, QVariantMap* prefs) {
    for (const QString& key : AppPrefs::sharedKeys()) {
        prefs->remove(key);
        const QJsonValue value = settings.value(key);
        if (key == QLatin1String("receiver/choice") && settings.contains(key)) {
            // One that is no text is damaged, which is not the same as no choice (AppPrefs::readPortable()).
            prefs->insert(key, value.toString());
        } else if (value.isString() || value.isDouble() || value.isBool()) {
            prefs->insert(key, value.toVariant());
        }
    }
}

/* ---- Reading it all ---- */

using Documents = std::array<QJsonDocument, kStoreCount>;

/* Reads the library to @p look and to @p documents, and puts what of it cannot be read to @p unreadable. */
Outcome
look_at_library(LibraryLook* look, Documents* documents, QStringList* unreadable) {
    const Status status = look->library.load();
    if (status == Status::Busy) {
        return Outcome::Busy;
    }
    if (status != Status::Ok) {
        unreadable->append(QLatin1String(detail::kLibraryName));
        return Outcome::Failed;
    }
    look->mark = look->library.mark();
    for (std::size_t i = 0; i < kStoreCount; ++i) {
        look->rows[i] = look->library.rows(kStores[i].store);
        (*documents)[i] = document_of(kStores[i].store, look->rows[i]);
        if (look->library.state(kStores[i].store) != dsd_library::StoredRows::State::Whole
            || (*documents)[i].isNull()) {
            unreadable->append(QLatin1String(detail::kLibraryName) + QLatin1Char('/') + QLatin1String(kStores[i].name));
        }
    }
    return unreadable->isEmpty() ? Outcome::Read : Outcome::Failed;
}

} // namespace

namespace detail {

void
read_library(Snapshot* snapshot, const std::atomic<bool>* cancel) {
    const auto look = QSharedPointer<LibraryLook>::create();
    snapshot->library = look;
    Documents documents;
    const Outcome library = look_at_library(look.data(), &documents, &snapshot->unreadable);
    if (raised(cancel)) {
        return;
    }
    dsd_app_import_list entries = {};
    const ImportList list(&entries, &dsd_app_import_list_free);
    const Outcome imports = read_imports(&entries, &look->imports);
    if (imports == Outcome::Failed && !snapshot->unreadable.contains(QLatin1String(kLibraryName))) {
        snapshot->unreadable.append(QLatin1String(kImportsName));
    }
    if (library != Outcome::Read || imports != Outcome::Read) {
        return;
    }
    snapshot->root = config_folder();
    snapshot->canonicalRoot = QFileInfo(snapshot->root).canonicalFilePath();
    snapshot->canonicalImports = QFileInfo(snapshot->root + QStringLiteral("/imports")).canonicalFilePath();
    look->whole = true;
    for (std::size_t i = 0; i < kStoreCount; ++i) {
        const QJsonArray rows = documents[i].array();
        if (kStores[i].store != Store::Settings) {
            snapshot->stores.insert(QLatin1String(kStores[i].name),
                                    kStores[i].store == Store::Systems ? without_added_by(rows) : rows);
            continue;
        }
        const QJsonObject settings = documents[i].object();
        take_settings(settings, &snapshot->prefs);
        snapshot->stores.insert(QLatin1String(kSignalSearchRangesStore),
                                settings.value(QLatin1String("search/ranges")).toArray());
    }
    snapshot->stores.insert(QLatin1String(kImportedFilesStore), index_rows(entries, snapshot->root));
}

void
look_at_bundles(Snapshot* snapshot, const std::atomic<bool>* cancel) {
    LibraryLook& look = *snapshot->library;
    look.bundleFiles.clear();
    look.records.clear();
    for (const ImportLook& import : look.imports) {
        if (import.seen.record.object.kind != 0) { // else it is no regular file: a link's target is no record
            const QFileInfo record(QString::fromStdString(import.path) + QStringLiteral(".rr"));
            look.records.insert(record.canonicalFilePath());
        }
    }
    if (!walk_bundles(snapshot->canonicalImports, cancel, &look.bundleFiles)) {
        snapshot->unreadable.append(QLatin1String(kImportsName));
    }
}

bool
library_was_read(const Snapshot& snapshot) {
    return !snapshot.library.isNull() && snapshot.library->whole;
}

bool
library_is_unchanged(const Snapshot& snapshot, const std::atomic<bool>* cancel) {
    LibraryLook& then = *snapshot.library;
    LibraryLook now;
    dsd_app_import_list entries = {};
    const ImportList list(&entries, &dsd_app_import_list_free);
    if (raised(cancel) || then.library.load() != Status::Ok || then.library.mark() != then.mark || raised(cancel)
        || read_imports(&entries, &now.imports) != Outcome::Read) {
        return false;
    }
    for (std::size_t i = 0; i < kStoreCount; ++i) {
        const std::vector<Row>& rows = then.library.rows(kStores[i].store);
        if (then.library.state(kStores[i].store) != dsd_library::StoredRows::State::Whole
            || !std::equal(rows.begin(), rows.end(), then.rows[i].begin(), then.rows[i].end(), same_row)) {
            return false;
        }
    }
    QMap<QString, dsd_file_mark_t> files;
    return walk_bundles(snapshot.canonicalImports, cancel, &files) && !raised(cancel)
           && std::equal(now.imports.begin(), now.imports.end(), then.imports.begin(), then.imports.end(), same_import)
           && files.keys() == then.bundleFiles.keys()
           && std::equal(files.cbegin(), files.cend(), then.bundleFiles.cbegin(), same_mark);
}

void
count_import_rows(Snapshot* snapshot, const std::atomic<bool>* cancel) {
    QJsonArray& rows = snapshot->stores[QLatin1String(kImportedFilesStore)];
    for (qsizetype i = 0; i < rows.size() && !raised(cancel); ++i) {
        QJsonObject row = rows.at(i).toObject();
        const QString type = row.value(QLatin1String("type")).toString();
        const QString path = row.value(QLatin1String("path")).toString();
        if (type.isEmpty() || row.contains(QLatin1String("accepted")) || QFileInfo(path).size() > kMaxFileBytes) {
            continue;
        }
        int accepted = 0;
        int skipped = 0;
        if (!ImportedFilesModel::validate(path, type, &accepted, &skipped)) {
            accepted = 0;
            skipped = 1; // none of its type: the list of imports says "1 malformed" too
        }
        row.insert(QStringLiteral("accepted"), accepted);
        row.insert(QStringLiteral("skipped"), skipped);
        rows.replace(i, row);
    }
}

bool
is_import_record(const Snapshot& snapshot, const QString& canonical) {
    return !snapshot.library.isNull() && snapshot.library->records.contains(canonical);
}

QStringList
files_in_bundle(const Snapshot& snapshot, const QString& directory) {
    const QMap<QString, dsd_file_mark_t>& all = snapshot.library->bundleFiles;
    QStringList files;
    for (auto it = all.lowerBound(directory + QLatin1Char('/'));
         it != all.cend() && it.key().startsWith(directory + QLatin1Char('/')); ++it) {
        files.append(it.key());
    }
    return files;
}

QString
expanded_path(const QString& path) {
    char expanded[DSD_PATH_USER_READ_MAX] = "";
    return dsd_path_expand_user(platform_path(path).constData(), expanded, sizeof expanded) == 0
               ? QDir::fromNativeSeparators(QString::fromUtf8(expanded))
               : path;
}

} // namespace detail
} // namespace backup
} // namespace dsd_qt
