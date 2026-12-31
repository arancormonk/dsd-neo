// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shared_imports.h"

#include <QChar>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QLatin1String>
#include <QMap>
#include <QRegularExpression>
#include <QSet>
#include <QThreadPool>
#include <QVariant>
#include <Qt>
#include <QtGlobal>
#include <algorithm>
#include <cstdio>
#include <iterator>
#include <map>
#include <mutex>
#include <qflags.h>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_hold.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/radioreference_generate.h>

#include "abandoned_workers.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "realtime_clock.h"
#include "teardown_trace.h"

namespace dsd_qt {

namespace {

using dsd_library::FileUser;
using dsd_library::Library;
using dsd_library::Removed;
using dsd_library::Row;
using dsd_library::Status;
using dsd_library::Store;
using dsd_library::StoredRows;

/* A folder changed this long before it was looked at can have changed again since without another time: some file
   systems count in steps of two seconds. */
constexpr qint64 kTimeStepMs = 3000;
/* Another program can take a free name before a change goes in. */
constexpr int kNameTries = 4;
constexpr quint64 kSlotWaitNs = 250ULL * 1000000ULL;

struct KindName {
    const char* kind;
    const char* type;
};

/* A record's kinds and the library's types. */
constexpr KindName kKinds[] = {{"group", "group"},       {"chan", "chan"},        {"iden", "p25Bandplan"},
                               {"src", "src"},           {"keysDec", "keysDec"},  {"keysHex", "keysHex"},
                               {"vertex", "vertexKeys"}, {"tgkeys", "dmrTgKeys"}, {"targets", "trunkTargets"}};

QString
type_of(const char* kind) {
    const auto* const found = std::find_if(std::begin(kKinds), std::end(kKinds),
                                           [kind](const KindName& name) { return qstrcmp(name.kind, kind) == 0; });
    return found != std::end(kKinds) ? QString::fromLatin1(found->type) : QString();
}

const char*
kind_of(const QString& type) {
    const auto* const found = std::find_if(std::begin(kKinds), std::end(kKinds),
                                           [&type](const KindName& name) { return type == QLatin1String(name.type); });
    return found != std::end(kKinds) ? found->kind : "";
}

bool
same_mark(const dsd_file_mark_t& a, const dsd_file_mark_t& b) {
    return a.object.kind == 0 ? b.object.kind == 0 : dsd_file_mark_same(&a, &b) == 1;
}

QVariantMap
refused(const QString& error, const QString& detail = QString()) {
    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}, {QStringLiteral("detail"), detail}};
}

/* Why this program may not change a file now, from the last call that said so on this thread. Its own session holds
 * back a target list alone (commit()). */
QVariantMap
not_now() {
    if (dsd_managed_refused_by_own() != 0) {
        return refused(QStringLiteral("busy"),
                       ImportedFilesModel::tr("Stop the decoder before replacing target files."));
    }
    const QString why = QString::fromUtf8(dsd_managed_refusal());
    return why.isEmpty() ? refused(QStringLiteral("local"))
                         : refused(QStringLiteral("busy"), ImportedFilesModel::tr("The file is %1.").arg(why));
}

/* ---- The list ---- */

/* The folders an import can be put into or taken from, each with its time. */
struct Folders {
    QStringList looks;
    /* Each is old enough that a change since would show. */
    bool settled = true;
};

void
add_folder(const QString& path, qint64 now, Folders* out) {
    const QFileInfo folder(path);
    const qint64 changed = folder.exists() ? folder.lastModified().toMSecsSinceEpoch() : -1;
    out->looks.append(path + QLatin1Char('\n') + QString::number(changed));
    out->settled = out->settled && changed < now - kTimeStepMs;
}

Folders
look_at_folders() {
    Folders out;
    const qint64 now = realtimeMSecsSinceEpoch();
    const QString bundles = ImportedFilesModel::libraryRoot() + QStringLiteral("/bundles");
    add_folder(ImportedFilesModel::libraryRoot(), now, &out);
    add_folder(bundles, now, &out);
    for (const QString& name : QDir(bundles).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot, QDir::Name)) {
        add_folder(bundles + QLatin1Char('/') + name, now, &out);
    }
    return out;
}

/* How many rows a file without that in its record has, read as its type. */
struct Counts {
    dsd_file_mark_t file = {};
    QString type;
    int accepted = 0;
    int skipped = 0;
};

} // namespace

struct SharedUsers {
    SharedImportRef import;
    /** The library that was asked, and who names the import there. */
    std::string mark;
    std::vector<FileUser> users;
};

/* What only the worker uses. */
struct SharedImports::Worker {
    Folders folders;
    bool read_once = false;
    QHash<QString, Counts> counts;
    Library library;
    /* What a command to the session is about, until that has a hold of its own. */
    std::map<int, dsd_managed_command*> holds;
    int last_hold = 0;

    void
    end_hold(int id) {
        const auto found = holds.find(id);
        if (found != holds.end()) {
            dsd_app_import_hold_end(found->second);
            holds.erase(found);
        }
    }

    void
    end_holds() {
        while (!holds.empty()) {
            end_hold(holds.begin()->first);
        }
    }
};

/* The way back to the Qt thread; outlives this. */
struct SharedImports::Link {
    std::mutex lock;
    SharedImports* owner = nullptr; // guarded by lock; cleared by the destructor
};

namespace {

std::shared_ptr<SharedImport>
import_of(const dsd_app_import_entry& entry) {
    auto out = std::make_shared<SharedImport>();
    out->entry = entry;
    out->path = QDir::fromNativeSeparators(QString::fromUtf8(entry.path));
    out->key = shared_import_key(out->path);
    out->name = QString::fromUtf8(dsd_app_import_shown_name(&entry));
    out->type = out->readable() ? type_of(entry.record.rr.kind) : QString();
    out->mark = shared_import_mark(entry.seen);
    out->accepted = entry.record.usable;
    out->skipped = entry.record.malformed;
    return out;
}

/* Whether what is in the file @p path can be read now. Its rights alone do not tell on every system. */
bool
is_read(const char* path) {
    FILE* const file = dsd_fopen_existing_regular_file(path, "rb");
    const bool read = file != nullptr && (fgetc(file) != EOF || ferror(file) == 0);
    if (file != nullptr) {
        (void)fclose(file);
    }
    return read;
}

/* Reads how many rows the file of @p import has. Not known when it cannot be read, or is another one by now than the
 * one that was listed, which had the type. */
Counts
count_file(const SharedImport& import) {
    Counts out;
    out.file = import.entry.seen.file;
    out.type = import.type;
    if (!ImportedFilesModel::validate(import.path, import.type, &out.accepted, &out.skipped)) {
        out.accepted = is_read(import.entry.path) ? 0 : -1;
        out.skipped = 1;
    }
    dsd_file_mark_t now = {};
    if (out.accepted < 0 || dsd_path_file_mark(import.entry.path, &now) != 0 || !same_mark(now, out.file)) {
        out.accepted = -1;
        out.skipped = 0;
    }
    return out;
}

/* Counts the rows of @p import, unless its record says them or the same file was counted before. What nobody knows now
 * is asked again the next time. */
void
count_rows(SharedImport* import, const QHash<QString, Counts>& before, QHash<QString, Counts>* counts) {
    if (!import->readable() || import->entry.record.counted != 0) {
        return;
    }
    Counts now = before.value(import->path);
    if (now.type != import->type || !same_mark(now.file, import->entry.seen.file)) {
        now = count_file(*import);
    }
    import->accepted = now.accepted;
    import->skipped = now.skipped;
    if (now.accepted >= 0) {
        counts->insert(import->path, now);
    }
}

/* Reads the list. @p folders and @p read_once say what was read last. */
SharedListing
read_list(bool always, Folders* folders, bool* read_once, QHash<QString, Counts>* counts) {
    SharedListing out;
    /* Before the list, so that what changes while it is read shows the next time. */
    const Folders now = look_at_folders();
    if (!always && *read_once && folders->settled && now.looks == folders->looks) {
        out.answer = SharedListing::Answer::Unchanged;
        return out;
    }
    dsd_app_import_list list = {};
    const dsd_app_imports_answer answer = dsd_app_import_list_read(&list);
    *read_once = answer == DSD_APP_IMPORTS_READ;
    if (answer != DSD_APP_IMPORTS_READ) {
        out.answer = answer == DSD_APP_IMPORTS_BUSY ? SharedListing::Answer::Busy : SharedListing::Answer::Failed;
        return out;
    }
    *folders = now;
    QHash<QString, Counts> counted;
    for (size_t i = 0; i < list.count; i++) {
        const std::shared_ptr<SharedImport> import = import_of(list.entries[i]);
        count_rows(import.get(), *counts, &counted);
        folders->settled = folders->settled && import->accepted >= 0; // else no tick would ask again
        out.imports.append(import);
    }
    *counts = std::move(counted);
    dsd_app_import_list_free(&list);
    out.answer = SharedListing::Answer::Read;
    return out;
}

/* ---- One file put in ---- */

/* Where what could not be put back is, to follow a sentence; empty when nothing was there. */
QString
kept_text(const dsd_app_import_left& left) {
    return left.count == 0U || left.kept[0] == '\0'
               ? QString()
               : QLatin1Char(' ')
                     + SharedImports::tr("What was there before is in %1.")
                           .arg(QDir::toNativeSeparators(QString::fromUtf8(left.kept)));
}

using Names = std::unique_ptr<dsd_app_import_names, decltype(&dsd_app_import_names_free)>;
using Change = std::unique_ptr<dsd_app_import_change, decltype(&dsd_app_import_change_free)>;

/* Hands @p names every file that somebody has: the library's, which is read now, and @p reserved. Empty, or why no name
   can be given. A damaged store gives what could be read of it: its other records are lost to every start as well. */
QVariantMap
add_taken(Library* library, const QStringList& reserved, dsd_app_import_names* names) {
    const Status loaded = library->load();
    if (loaded != Status::Absent) {
        bool known = loaded == Status::Ok;
        for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
            known = known && library->state(store) != StoredRows::State::CannotRead;
        }
        if (!known) {
            return refused(
                QStringLiteral("busy"),
                SharedImports::tr("The saved systems, scan lists and decryption profiles could not be read, so "
                                  "nothing was imported. Try again."));
        }
        if (library->add_names(names) == Status::Failed) {
            return refused(QStringLiteral("local"));
        }
    }
    const bool noted = std::all_of(reserved.begin(), reserved.end(), [names](const QString& path) {
        return dsd_app_import_names_add(names, QDir::toNativeSeparators(path).toUtf8().constData()) == 0;
    });
    return noted ? QVariantMap() : refused(QStringLiteral("local"));
}

/* How many numbers like " (2)" @p stem ends in. */
int
numbers_at_end(QString stem) {
    static const QRegularExpression number(QStringLiteral(" \\([0-9]+\\)$"));
    int count = 0;
    for (QRegularExpressionMatch found = number.match(stem); found.hasMatch(); found = number.match(stem)) {
        stem.truncate(found.capturedStart());
        count++;
    }
    return count;
}

/* The name of @p wanted as it goes into the record of a file called @p leaf: with the number that one got, so that two
   files of one name are told apart. A number that was asked for is none, unless it was cut off. */
QString
shown_name(const QString& wanted, const QString& leaf) {
    const qsizetype dot = leaf.lastIndexOf(QLatin1Char('.'));
    const QString stem = dot > 0 ? leaf.left(dot) : leaf;
    const qsizetype end = wanted.lastIndexOf(QLatin1Char('.'));
    const QString before = end > 0 ? wanted.left(end) : wanted;
    const int asked = wanted.toUtf8().size() > DSD_APP_IMPORT_NAME_MAX ? 0 : numbers_at_end(before);
    return numbers_at_end(stem) > asked
               ? before + stem.mid(stem.lastIndexOf(QStringLiteral(" ("))) + wanted.mid(before.size())
               : wanted;
}

dsd_import_record
record_of(const SharedPut& what, const QString& name) {
    dsd_import_record record = {};
    DSD_SNPRINTF(record.rr.kind, sizeof record.rr.kind, "%s", kind_of(what.type));
    /* The window's index takes a file without an answer for this one. */
    record.policy = DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL;
    record.rr.partial_enc_as_de = 1;
    record.counted = 1;
    record.usable = what.accepted;
    record.malformed = what.skipped;
    dsd_import_record_set_name(&record, name.toUtf8().constData());
    return record;
}

/* Whether the record of @p path alone could not be put back, so that the file itself is the one of before. */
bool
is_record_alone(const dsd_app_import_left& left, const QByteArray& path) {
    return left.count == 1 && path + ".rr" == left.path;
}

/* What is said of a change that put @p what in at @p path, called @p name, and ended with @p outcome. What could not be
 * put back comes first, whatever ended it; of a new import a record alone is nothing, the next one goes over it. */
QVariantMap
answer_of(dsd_app_import_outcome outcome, const dsd_app_import_left& left, const SharedPut& what,
          const QByteArray& path, const QString& name) {
    if (left.count > 0 && !is_record_alone(left, path)) {
        const QString text =
            what.there ? ImportedFilesModel::tr("%1 may or may not have been replaced: look at it before you use it.")
                       : SharedImports::tr("%1 may or may not have been imported: look at it before you use it.");
        return refused(QStringLiteral("untold"), text.arg(name) + kept_text(left));
    }
    if (left.count > 0 && what.there) {
        return refused(QStringLiteral("untold"),
                       SharedImports::tr(
                           "%1 was not replaced, but its details could not be put back: look at it before you use it.")
                               .arg(name)
                           + kept_text(left));
    }
    switch (outcome) {
        case DSD_APP_IMPORT_CHANGE_DONE: return {{QStringLiteral("ok"), true}};
        case DSD_APP_IMPORT_CHANGE_NOT_NOW: return not_now();
        case DSD_APP_IMPORT_CHANGE_CHANGED: return refused(QStringLiteral("changed"), SharedImports::changedText());
        case DSD_APP_IMPORT_CHANGE_TAKEN: return refused(QStringLiteral("taken"));
        default: break;
    }
    return refused(QStringLiteral("local"));
}

/* Commits @p change. A target list goes in only while no session uses it, this program's own included, which is asked
 * with the lock held: a session that starts waits for that lock. */
dsd_app_import_outcome
commit(dsd_app_import_change* change, const SharedPut& what, dsd_app_import_left* left) {
    if (!what.there || what.type != QLatin1String("trunkTargets")) {
        return dsd_app_import_commit(change, left);
    }
    dsd_file_lock* taken = nullptr;
    const dsd_managed_status locked = dsd_managed_lock(0, dsd_realtime_mono_ns() + kSlotWaitNs, &taken);
    const std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)> lock(taken, dsd_file_lock_release);
    return locked == DSD_MANAGED_OK ? dsd_app_import_commit_locked(change, left) : DSD_APP_IMPORT_CHANGE_NOT_NOW;
}

/* The record that was left at @p path when its file went, for a new import to go over; NULL for none. A file that comes
   there meanwhile is not taken for it. */
const dsd_app_import_entry*
left_record(const QByteArray& path, dsd_app_import_entry* entry) {
    return dsd_app_import_read(path.constData(), entry) == DSD_APP_IMPORT_FILE_GONE ? entry : nullptr;
}

/* One change that puts @p what in at @p path. */
QVariantMap
put_at(const SharedPut& what, const QByteArray& path) {
    dsd_app_import_entry gone = {};
    const dsd_app_import_entry* const there = what.there ? &what.there->entry : left_record(path, &gone);
    const QString leaf = QFileInfo(QDir::fromNativeSeparators(QString::fromUtf8(path))).fileName();
    const QString name = what.there ? what.there->name : shown_name(what.name, leaf);
    const dsd_import_record record = record_of(what, name);
    const dsd_app_import_wanted wanted = {what.text.constData(), static_cast<size_t>(what.text.size()), &record,
                                          nullptr};
    if (dsd_managed_take_slot(dsd_realtime_mono_ns() + kSlotWaitNs) == 0) {
        return not_now();
    }
    const Change change(dsd_app_import_change_new(), dsd_app_import_change_free);
    if (!change) {
        return not_now();
    }
    dsd_app_import_left left = {};
    dsd_app_import_outcome outcome = dsd_app_import_put_record(change.get(), path.constData(), there, &wanted);
    if (outcome == DSD_APP_IMPORT_CHANGE_DONE) {
        if (!what.turn->begin()) {
            return refused(QStringLiteral("cancelled"));
        }
        outcome = commit(change.get(), what, &left);
    }
    dsd_app_import_seen installed = {};
    QVariantMap result = answer_of(outcome, left, what, path, name);
    if (dsd_app_import_installed(change.get(), path.constData(), &installed) == 0) {
        result.insert(QStringLiteral("mark"), shared_import_mark(installed));
    }
    // Whether the new file is there, or may be: not when the record alone is unsure.
    result.insert(QStringLiteral("mayBeNew"),
                  outcome == DSD_APP_IMPORT_CHANGE_DONE || (left.count > 0 && !is_record_alone(left, path)));
    result.insert(QStringLiteral("path"), QDir::fromNativeSeparators(QString::fromUtf8(path)));
    result.insert(QStringLiteral("name"), name);
    return result;
}

/* A new import under a free name. */
QVariantMap
put_new(Library* library, const SharedPut& what) {
    QVariantMap result;
    for (int tries = 0; tries < kNameTries; tries++) {
        dsd_app_import_names* read = nullptr;
        if (dsd_app_import_names_read(&read) != DSD_APP_IMPORTS_READ) {
            return refused(QStringLiteral("busy"), SharedImports::readError());
        }
        const Names names(read, dsd_app_import_names_free);
        QVariantMap trouble = add_taken(library, what.reserved, names.get());
        char path[DSD_APP_IMPORT_PATH_MAX];
        if (!trouble.isEmpty()) {
            return trouble;
        }
        if (dsd_app_import_names_file(names.get(), what.name.toUtf8().constData(), 0, path) != 0) {
            return refused(QStringLiteral("local"));
        }
        result = put_at(what, QByteArray(path));
        if (result.value(QStringLiteral("error")).toString() != QLatin1String("taken")) {
            break;
        }
    }
    return result;
}

/* ---- What names an import ---- */

dsd_library::Json
json_of(const char* text) {
    return dsd_library::Json(text, text + qstrlen(text));
}

/* The change that ends the site of @p system: what the library's removal of a file from RadioReference takes. */
dsd_library::Fields
ended_site(const Row& system) {
    static const std::pair<const char16_t*, const char*> ended[] = {
        {u"rrSid", "0"},   {u"rrSiteId", "0"}, {u"avoidSite", "false"},  {u"siteName", "\"\""},   {u"siteLat", "0"},
        {u"siteLon", "0"}, {u"place", "{}"},   {u"hasSitePos", "false"}, {u"rrSiteFreqsHz", "[]"}};
    dsd_library::Fields out;
    for (const auto& field : ended) {
        if (system.fields.count(field.first) != 0) {
            out[field.first] = json_of(field.second);
        }
    }
    return out;
}

/* What the library answers to @p ask. Another program that is saving at the same moment is no news the first time. */
template <class Ask>
Removed
asked_twice(const Ask& ask) {
    Removed answer = ask();
    return answer.status == Status::Busy ? ask() : answer;
}

/* The saved systems whose site ends when their file is another one, as they were before that. */
struct EndingSites {
    std::vector<Row> systems;
    /* Nobody else can be one. */
    bool all = true;
};

/* The saved systems that name @p import in a field, before anything is put over it: whoever names that path later can
   mean another import. */
EndingSites
sites_of(Library* library, const dsd_app_import_entry& import) {
    EndingSites out;
    const std::vector<dsd_app_import_entry> files(1, import);
    const Removed asked = asked_twice([&]() { return library->users_of(files); });
    if (asked.status != Status::Ok) {
        out.all = asked.status == Status::Absent;
        return out;
    }
    for (const FileUser& user : asked.users) {
        if (user.store != Store::Systems || !user.through.empty()) {
            continue;
        }
        const Row* const row = user.file.empty() ? nullptr : library->find(Store::Systems, user.uid);
        if (row == nullptr) {
            out.all = false; // it cannot be told which file it names
        } else if (out.systems.empty() || out.systems.back().uid != user.uid) {
            out.systems.push_back(*row);
        }
    }
    return out;
}

/* Has @p system let go of what came with its old file. One that is gone since is done. False when another program
 * changed its site or one of its files meanwhile, which clash with this, or it cannot be saved: it stays as it is. */
bool
end_site(Library* library, const Row& system) {
    const Status saved = library->save(Store::Systems, system, ended_site(system)).status;
    return saved == Status::Ok || saved == Status::Deleted;
}

QVariantMap
put_import(Library* library, const SharedPut& what) {
    if (what.turn->cancelled()) {
        return refused(QStringLiteral("cancelled"));
    }
    const EndingSites sites =
        what.there && what.there->entry.record.rr.sid > 0 ? sites_of(library, what.there->entry) : EndingSites();
    QVariantMap result = what.there ? put_at(what, QByteArray(what.there->entry.path)) : put_new(library, what);
    bool ended = true;
    if (result.value(QStringLiteral("mayBeNew")).toBool()) {
        ended = sites.all;
        for (const Row& system : sites.systems) {
            ended = end_site(library, system) && ended;
        }
    }
    if (!ended && result.value(QStringLiteral("ok")).toBool()) {
        result.insert(QStringLiteral("sitesKept"), true);
    } else if (!ended) {
        result.insert(QStringLiteral("detail"), result.value(QStringLiteral("detail")).toString() + QLatin1Char(' ')
                                                    + ImportedFilesModel::sitesKeptText());
    }
    if (result.value(QStringLiteral("ok")).toBool()) {
        result.insert(QStringLiteral("error"), what.accepted == 0 ? QStringLiteral("empty") : QString());
        result.insert(QStringLiteral("accepted"), what.accepted);
        result.insert(QStringLiteral("skipped"), what.skipped);
    } else if (!result.contains(QStringLiteral("name"))) {
        result.insert(QStringLiteral("name"), what.name);
    }
    result.insert(QStringLiteral("type"), what.type);
    return result;
}

/* ---- An import that goes ---- */

/* The text in the field @p key of @p row; empty for none. */
QString
text_in(const Row& row, const char16_t* key) {
    const auto field = row.fields.find(key);
    if (field == row.fields.end()) {
        return {};
    }
    const QByteArray json(field->second.data(), static_cast<qsizetype>(field->second.size()));
    return QJsonDocument::fromJson('[' + json + ']').array().at(0).toString();
}

/* The record of @p user. A profile can have no id, and is told by none then. */
const Row*
record_of(const Library& library, const FileUser& user) {
    return user.uid.empty() ? nullptr : library.find(user.store, user.uid);
}

/* What the record of @p user is called. The library notes that with the reference: a profile can have no id, and two
 * can have one. */
QString
name_of(const FileUser& user) {
    if (!user.name.empty()) {
        return QString::fromStdString(user.name);
    }
    return user.store == Store::Systems     ? SharedImports::tr("a saved system")
           : user.store == Store::ScanLists ? SharedImports::tr("a scan list")
                                            : SharedImports::tr("a decryption profile");
}

/* Why @p user, called @p name, cannot let go of a file; empty when it can, or is a profile that has it in a field. */
QString
held_by(const FileUser& user, const QString& name) {
    if (user.can_let_go) {
        return {};
    }
    if (user.file.empty()) {
        return SharedImports::tr("It cannot be told which file %1 uses. Choose its files again first.").arg(name);
    }
    if (!user.through.empty()) {
        dsd_app_import_entry list = {};
        (void)dsd_app_import_read(user.through.c_str(), &list);
        return SharedImports::tr("%1 uses it through %2. Update or remove %2 first.")
            .arg(name, QString::fromUtf8(dsd_app_import_shown_name(&list)));
    }
    return user.store == Store::Profiles ? QString()
                                         : SharedImports::tr("Used by %1. Choose another file there first.").arg(name);
}

/* Who is named in a question, by what becomes of them. */
struct Said {
    QStringList systems;
    QStringList lists;
    QStringList fallback;
    QStringList profiles;
    QStringList held;
    QStringList added;
};

/* Where @p user, who can let go or is a profile, is named. */
QStringList&
place_of(const FileUser& user, Said* said) {
    if (user.store == Store::Systems) {
        return said->systems;
    }
    if (user.store == Store::Profiles) {
        return said->profiles;
    }
    return user.key == u"targetsCsvPath" ? said->lists : said->fallback;
}

/* Whether the question that named @p before did not name @p user, for this file and with all that it loses. */
bool
is_new(const FileUser& user, const std::vector<FileUser>& before) {
    return std::none_of(before.begin(), before.end(), [&user](const FileUser& other) {
        const bool same = user.store == other.store && user.uid == other.uid && user.key == other.key;
        return same && user.file == other.file && user.through == other.through && user.ends_site == other.ends_site;
    });
}

/* Counts the systems among @p users that stop being a site in @p sites, and those that only lose the place they have
 * from RadioReference in @p places. */
void
count_sites(const Library& library, const std::vector<FileUser>& users, int* sites, int* places) {
    std::set<dsd_library::Text> counted;
    for (const FileUser& user : users) {
        const Row* const row = user.ends_site ? record_of(library, user) : nullptr;
        if (row == nullptr || !counted.insert(user.uid).second) {
            continue;
        }
        const dsd_library::StoredSystem system = dsd_library::read_system(row->fields);
        *sites += system.is_site() ? 1 : 0;
        *places += !system.is_site() && system.place != dsd_library::StoredSystem().place ? 1 : 0;
    }
}

/* The question about @p import, whose users @p asked names. Who has the file in two fields is named once. @p before is
   the question that was agreed to, null for the first one: those it did not name come first. */
SharedAnswer
question(const Library& library, const SharedImportRef& import, const Removed& asked,
         const std::vector<FileUser>* before) {
    std::vector<FileUser> users = asked.users;
    const auto is_added = [before](const FileUser& user) { return before != nullptr && is_new(user, *before); };
    const auto added_end = std::stable_partition(users.begin(), users.end(), is_added);
    Said said;
    std::set<std::tuple<const QStringList*, dsd_library::Text, QString>> named;
    for (auto user = users.begin(); user != users.end(); ++user) {
        const QString name = name_of(*user);
        const QString why = held_by(*user, name);
        QStringList& place = why.isEmpty() ? place_of(*user, &said) : said.held;
        if (user < added_end && !said.added.contains(name)) {
            said.added.append(name);
        }
        if (why.isEmpty() ? named.emplace(&place, user->uid, name).second : !place.contains(why)) {
            place.append(why.isEmpty() ? name : why);
        }
    }
    int sites = 0;
    int places = 0;
    count_sites(library, users, &sites, &places);
    SharedAnswer out;
    out.answer = {{QStringLiteral("state"), QStringLiteral("ask")},
                  {QStringLiteral("name"), import->name},
                  {QStringLiteral("path"), import->path},
                  {QStringLiteral("systems"), said.systems},
                  {QStringLiteral("sites"), sites},
                  {QStringLiteral("places"), places},
                  {QStringLiteral("lists"), said.lists},
                  {QStringLiteral("fallbackLists"), said.fallback},
                  {QStringLiteral("profiles"), said.profiles},
                  {QStringLiteral("held"), said.held},
                  {QStringLiteral("again"), before != nullptr},
                  {QStringLiteral("new"), said.added}};
    out.users = std::make_shared<SharedUsers>(SharedUsers{import, asked.mark, asked.users});
    return out;
}

SharedAnswer
not_removed(const QString& message) {
    SharedAnswer out;
    out.answer = {{QStringLiteral("state"), QStringLiteral("refused")}, {QStringLiteral("message"), message}};
    return out;
}

/* Whether a removal changed something, or may have, and did not take all of it away. */
bool
is_unfinished(const Removed& said) {
    return said.status == Status::MaybeSaved || (said.status == Status::Ok && !said.files.empty())
           || (said.status == Status::Failed && (said.let_go || said.left.count > 0U));
}

/* Why nothing was removed, or not all, when @p said is about neither a session nor who names the file. */
QString
trouble_text(const Removed& said) {
    switch (said.status) {
        case Status::FileChanged: return SharedImports::changedText();
        case Status::Busy:
            return SharedImports::tr("Another program is saving at the moment, so nothing was removed. Try again.");
        case Status::ReadOnly:
            return SharedImports::tr("The saved systems, scan lists and decryption profiles cannot be changed now, so "
                                     "nothing was removed. Try again.");
        case Status::Ok:
        case Status::Failed:
        case Status::MaybeSaved: break;
        default:
            return SharedImports::tr("The saved systems, scan lists and decryption profiles could not be read, so "
                                     "nothing was removed. Try again.");
    }
    if (!is_unfinished(said)) {
        return SharedImports::tr("The file could not be removed. Nothing was changed. Try again.");
    }
    return SharedImports::tr("The file was not fully removed. Look at Imported files again.") + kept_text(said.left);
}

SharedAnswer
ask_about(Library* library, const SharedImportRef& import) {
    const std::vector<dsd_app_import_entry> files(1, import->entry);
    const Removed asked = asked_twice([&]() { return library->users_of(files); });
    return asked.status == Status::Ok ? question(*library, import, asked, nullptr) : not_removed(trouble_text(asked));
}

SharedAnswer
remove_import(Library* library, const SharedUsers& agreed) {
    const std::vector<dsd_app_import_entry> files(1, agreed.import->entry);
    const Removed removed = asked_twice([&]() { return library->remove_files(agreed.mark, files, agreed.users); });
    if (removed.status == Status::InUse && removed.users.empty()) { // a session: the refusal itself says whose
        return not_removed(
            dsd_managed_refused_by_own() != 0
                ? SharedImports::tr("Stop listening to remove this file.")
                : ImportedFilesModel::tr("The file is %1.").arg(QString::fromUtf8(dsd_managed_refusal())));
    }
    if (removed.status == Status::InUse) {
        return question(*library, agreed.import, removed, &agreed.users);
    }
    if (removed.status == Status::OtherLibrary) {
        SharedAnswer out = ask_about(library, agreed.import);
        out.answer.insert(QStringLiteral("otherLibrary"), true);
        return out;
    }
    if (removed.status != Status::Ok || is_unfinished(removed)) {
        SharedAnswer out = not_removed(trouble_text(removed));
        out.changed = is_unfinished(removed);
        return out;
    }
    SharedAnswer out;
    out.changed = true;
    out.answer = {{QStringLiteral("state"), QStringLiteral("removed")}};
    return out;
}

/* ---- After the start ---- */

/* Imports that are gone, each once. */
struct Gone {
    QSet<QString> keys;
    std::vector<dsd_app_import_entry> entries;
};

/* Whether the import called @p key lies in a bundle of which something is there, or may be. */
bool
is_in_bundle_there(const QString& key) {
    static const QString bundles = QStringLiteral("imports/bundles/");
    return key.startsWith(bundles, Qt::CaseInsensitive)
           && !json_store_definitely_missing(ImportedFilesModel::libraryRoot() + QStringLiteral("/bundles/")
                                             + key.mid(bundles.size()).section(QLatin1Char('/'), 0, 0));
}

void
add_gone(const dsd_app_import_entry& entry, Gone* gone) {
    const QString key = shared_import_key(QString::fromUtf8(entry.path));
    if (!key.isEmpty() && !gone->keys.contains(key) && entry.seen.bundle.kind == 0 && !is_in_bundle_there(key)) {
        gone->keys.insert(key);
        gone->entries.push_back(entry);
    }
}

/* Adds the import that a record names with @p file when its file is certainly gone. */
void
add_named(const QString& file, Gone* gone) {
    char opened[DSD_APP_IMPORT_PATH_MAX];
    dsd_app_import_entry entry = {};
    if (file.isEmpty() || dsd_path_expand_user(file.toUtf8().constData(), opened, sizeof opened) != 0) {
        return;
    }
    const dsd_app_import_state state = dsd_app_import_read(opened, &entry);
    if (state == DSD_APP_IMPORT_FILE_GONE
        || (state == DSD_APP_IMPORT_NO_RECORD && json_store_definitely_missing(QString::fromUtf8(opened)))) {
        add_gone(entry, gone);
    }
}

/* The imports whose files are gone and that a record of the library names, as far as the stores could be read. */
Gone
find_gone(const Library& library) {
    static const std::pair<Store, std::vector<const char16_t*>> fields[] = {
        {Store::Systems, {u"chanCsvPath", u"groupCsvPath", u"keyCsvPath", u"p25BandplanCsvPath", u"srcCsvPath"}},
        {Store::ScanLists, {u"targetsCsvPath", u"groupCsvPath", u"srcCsvPath"}},
        {Store::Profiles, {u"legacyCsvPath", u"mappingCsvPath", u"vendorCsvPath"}}};
    Gone gone;
    for (const auto& store : fields) {
        for (const Row& row : library.rows(store.first)) {
            for (const char16_t* const key : store.second) {
                add_named(text_in(row, key), &gone);
            }
        }
    }
    return gone;
}

/* SharedImports::cleanUp(). The library refuses what cannot be told or would be held by somebody. */
void
clean_up(Library* library) {
    Status cleared = library->load();
    const Gone gone = find_gone(*library);
    if (cleared == Status::Ok && !gone.entries.empty()) {
        const Removed asked = asked_twice([&]() { return library->users_of(gone.entries); });
        cleared = asked.status != Status::Ok ? asked.status
                                             : library->remove_files(asked.mark, gone.entries, asked.users).status;
    }
    if (cleared == Status::Ok) {
        cleared = library->remove_left_records();
    }
    if (cleared != Status::Ok && cleared != Status::Absent) {
        LOG_WARN("Imports: what names files that are gone was not cleared; tried again at the next start\n");
    }
}

/* ---- A file for the session ---- */

/* SharedImports::hold(), with its number, 0 for none, and why not. */
std::pair<int, QString>
hold_file(const dsd_app_import_entry& entry, std::map<int, dsd_managed_command*>* holds, int* last) {
    const dsd_app_import_use use = {entry.path, &entry.seen};
    dsd_managed_command* hold = nullptr;
    const dsd_app_import_hold_outcome outcome = dsd_app_import_hold(&use, 1U, &hold);
    if (outcome == DSD_APP_IMPORT_HOLD_CHANGED) {
        return {0, SharedImports::changedText()};
    }
    if (outcome != DSD_APP_IMPORT_HELD) {
        const QString why = QString::fromUtf8(dsd_managed_refusal());
        return {0, why.isEmpty() ? SharedImports::tr("The file could not be sent to the session. Try again.")
                                 : ImportedFilesModel::tr("The file is %1.").arg(why)};
    }
    if (hold != nullptr) {
        holds->emplace(++*last, hold);
    }
    return {hold != nullptr ? *last : 0, QString()};
}

/* ---- A record for a file that is there ---- */

/* Writes @p text to the new file @p path. */
bool
write_record(const QByteArray& path, const QByteArray& text) {
    FILE* file = dsd_fopen_private(path.constData(), "wbx");
    if (file == nullptr) {
        return false;
    }
    const auto size = static_cast<size_t>(text.size());
    const bool written =
        fwrite(text.constData(), 1U, size, file) == size && fflush(file) == 0 && dsd_fsync(dsd_fileno(file)) == 0;
    return fclose(file) == 0 && written;
}

/* The record beside the talkgroup list @p path, which the decoder wrote and may add names to: it stays as it is. It has
 * to be the file that was read, which is asked with the claim and the mutex: a list that went is not described. */
bool
describe_list(const QString& path) {
    SharedPut what;
    what.type = QStringLiteral("group");
    const QByteArray file = QDir::toNativeSeparators(path).toUtf8();
    dsd_file_mark_t mark = {};
    char text[DSD_IMPORT_RECORD_TEXT_MAX];
    char folder[DSD_APP_IMPORT_PATH_MAX];
    if (dsd_managed_place_of(file.constData(), 0) != DSD_MANAGED_IMPORT
        || dsd_path_file_mark(file.constData(), &mark) != 0
        || !ImportedFilesModel::validate(path, what.type, &what.accepted, &what.skipped)) {
        return false;
    }
    const dsd_import_record record = record_of(what, QString());
    if (dsd_import_record_text(&record, text, sizeof text) != 0
        || dsd_managed_take_slot(dsd_realtime_mono_ns() + kSlotWaitNs) == 0
        || dsd_managed_staging_dir(folder, sizeof folder) != 0) {
        return false;
    }
    const QByteArray staged = QByteArray(folder) + "/record";
    const char* const paths[] = {file.constData()};
    dsd_file_lock* claim = nullptr;
    bool done = false;
    if (write_record(staged, QByteArray(text)) && dsd_managed_claim(paths, 1U, &claim) == DSD_MANAGED_OK) {
        dsd_file_object_t nothing = {};
        dsd_file_mark_t now = {};
        dsd_managed_file_lock();
        done = dsd_path_file_mark(file.constData(), &now) == 0 && dsd_file_object_same(&now.object, &mark.object) == 1
               && dsd_managed_replace(staged.constData(), (file + ".rr").constData(), &nothing) == 0;
        dsd_managed_file_unlock();
        dsd_file_lock_release(claim);
    }
    if (dsd_remove_tree(folder) != 0) {
        LOG_WARN("Imports: %s could not be removed\n", folder);
    }
    return done;
}

} // namespace

bool
same_shared_import(const SharedImport& a, const SharedImport& b) {
    const dsd_app_import_seen& one = a.entry.seen;
    const dsd_app_import_seen& other = b.entry.seen;
    const bool bundle =
        one.bundle.kind == 0 ? other.bundle.kind == 0 : dsd_file_object_same(&one.bundle, &other.bundle) == 1;
    return a.entry.state == b.entry.state && bundle && a.mark == b.mark;
}

QString
shared_import_mark(const dsd_app_import_seen& seen) {
    QStringList parts;
    for (const dsd_file_mark_t* const mark : {&seen.file, &seen.record}) {
        const dsd_file_object_t& object = mark->object;
        const QByteArray id(reinterpret_cast<const char*>(object.id), sizeof object.id);
        parts << QString::number(object.kind) << QString::number(object.volume) << QString::fromLatin1(id.toHex())
              << QString::number(mark->identity.size) << QString::number(mark->identity.mtime_s)
              << QString::number(mark->identity.mtime_ns);
    }
    return parts.join(QLatin1Char(' '));
}

QString
shared_import_mark_at(const QString& path) {
    dsd_app_import_seen now = {};
    const QByteArray native = QDir::toNativeSeparators(path).toUtf8();
    return dsd_app_import_look(native.constData(), nullptr, &now) == 0 ? shared_import_mark(now) : QString();
}

QString
shared_import_key(const QString& path) {
    char opened[DSD_APP_IMPORT_PATH_MAX];
    char name[2 * DSD_APP_IMPORT_PATH_MAX];
    if (path.isEmpty() || dsd_path_expand_user(path.toUtf8().constData(), opened, sizeof opened) != 0
        || dsd_managed_import_name(opened, name, sizeof name) != DSD_MANAGED_IMPORT) {
        return {};
    }
    return QString::fromUtf8(name);
}

SharedImportRef
shared_import_at(const QString& path) {
    char opened[DSD_APP_IMPORT_PATH_MAX];
    dsd_app_import_entry entry = {};
    if (path.isEmpty() || dsd_path_expand_user(path.toUtf8().constData(), opened, sizeof opened) != 0) {
        return nullptr;
    }
    const dsd_app_import_state state = dsd_app_import_read(opened, &entry);
    return state == DSD_APP_IMPORT_VALID || state == DSD_APP_IMPORT_UNREADABLE ? import_of(entry) : nullptr;
}

SharedImports::SharedImports(QObject* parent)
    : QObject(parent), m_worker(std::make_shared<Worker>()), m_link(std::make_shared<Link>()),
      m_pool(std::make_unique<QThreadPool>()) {
    m_link->owner = this;
    // One: what is asked for later sees what was asked for before.
    m_pool->setMaxThreadCount(1);
}

SharedImports::~SharedImports() {
    const TeardownStage stage("~SharedImports");
    {
        const std::lock_guard<std::mutex> lock(m_link->lock);
        m_link->owner = nullptr;
    }
    m_pool->clear();
    m_pool->start([worker = m_worker]() { worker->end_holds(); });
    if (!m_pool->waitForDone(kStopWaitMs)) {
        qWarning("shared imports: a folder did not answer within %d ms; it is left behind as the app closes",
                 kStopWaitMs);
        abandon_worker(m_pool.release());
    }
}

template <class Job, class Done>
void
SharedImports::run(Job job, Done done) {
    m_pool->start([worker = m_worker, link = m_link, job = std::move(job), done = std::move(done)]() {
        const auto answer = job(worker.get());
        const std::lock_guard<std::mutex> lock(link->lock);
        if (link->owner != nullptr) {
            QMetaObject::invokeMethod(link->owner, [done, answer]() { done(answer); }, Qt::QueuedConnection);
        }
    });
}

void
SharedImports::read(bool always, Listed done) {
    run([always](Worker* worker) { return read_list(always, &worker->folders, &worker->read_once, &worker->counts); },
        std::move(done));
}

void
SharedImports::put(const SharedPut& what, Changed done) {
    run(
        [what](Worker* worker) {
            const QVariantMap result = put_import(&worker->library, what);
            return std::make_pair(result, read_list(true, &worker->folders, &worker->read_once, &worker->counts));
        },
        [done = std::move(done)](const std::pair<QVariantMap, SharedListing>& answer) {
            done(answer.first, answer.second);
        });
}

void
SharedImports::describe(const QString& path, Changed done) {
    run(
        [path](Worker* worker) {
            const QVariantMap result{{QStringLiteral("ok"), describe_list(path)}, {QStringLiteral("path"), path}};
            return std::make_pair(result, read_list(true, &worker->folders, &worker->read_once, &worker->counts));
        },
        [done = std::move(done)](const std::pair<QVariantMap, SharedListing>& answer) {
            done(answer.first, answer.second);
        });
}

void
SharedImports::besideForTest(const std::function<void()>& job) {
    run(
        [job](Worker* /*worker*/) {
            job();
            return true;
        },
        [](bool) {});
}

QString
SharedImports::outdatedText() {
    return tr("The list of imported files could not be read again and may be out of date.");
}

void
SharedImports::ask(const SharedImportRef& import, Answered done) {
    run([import](Worker* worker) { return ask_about(&worker->library, import); }, std::move(done));
}

void
SharedImports::remove(const SharedUsersRef& agreed, Answered done) {
    run([agreed](Worker* worker) { return remove_import(&worker->library, *agreed); }, std::move(done));
}

void
SharedImports::cleanUp(Tidied done) {
    run(
        [](Worker* worker) {
            const SharedListing now = read_list(true, &worker->folders, &worker->read_once, &worker->counts);
            const bool known = now.answer == SharedListing::Answer::Read; // else nobody knows what is gone
            if (known) {
                clean_up(&worker->library);
            }
            return known;
        },
        std::move(done));
}

void
SharedImports::hold(const SharedImportRef& import, Held done) {
    run([import](Worker* worker) { return hold_file(import->entry, &worker->holds, &worker->last_hold); },
        [this, done = std::move(done)](const std::pair<int, QString>& held) {
            done(held.second);
            if (held.first != 0) {
                run(
                    [id = held.first](Worker* worker) {
                        worker->end_hold(id);
                        return true;
                    },
                    [](bool) {});
            }
        });
}

QString
SharedImports::readError() {
    return tr("The imported files could not be read. Nothing was changed.");
}

QString
SharedImports::changedText() {
    return tr("This file changed meanwhile. Look at it again.");
}

} // namespace dsd_qt
