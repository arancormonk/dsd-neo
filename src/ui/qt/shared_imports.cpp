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
#include <QLatin1String>
#include <QMap>
#include <QRegularExpression>
#include <QThreadPool>
#include <QVariant>
#include <Qt>
#include <QtGlobal>
#include <algorithm>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <qflags.h>
#include <utility>

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/library.h>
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
#include "realtime_clock.h"
#include "teardown_trace.h"

namespace dsd_qt {

namespace {

using dsd_library::Library;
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

/* What only the worker uses. */
struct SharedImports::Worker {
    Folders folders;
    bool read_once = false;
    QHash<QString, Counts> counts;
    Library library;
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

QVariantMap
put_import(Library* library, const SharedPut& what) {
    if (what.turn->cancelled()) {
        return refused(QStringLiteral("cancelled"));
    }
    QVariantMap result = what.there ? put_at(what, QByteArray(what.there->entry.path)) : put_new(library, what);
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

QString
SharedImports::readError() {
    return tr("The imported files could not be read. Nothing was changed.");
}

QString
SharedImports::changedText() {
    return tr("This file changed meanwhile. Look at it again.");
}

} // namespace dsd_qt
