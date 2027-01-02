// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "replay_store.h"

#include <QByteArray>
#include <QChar>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QSet>
#include <QStandardPaths>
#include <QVariant>
#include <QVariantList>
#include <Qt>
#include <algorithm>
#include <cerrno>
#include <iterator>
#include <limits>
#include <memory>
#include <utility>

#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/log.h>

#include "decoder_host.h"
#include "document_import_transport.h"
#include "import_names.h"
#include "import_service.h"
#include "iq_capture_name.h"
#include "json_store.h"
#include "platform_path.h"
#include "recording_store.h"
#include "saved_systems_model.h"
#include "shared_lists.h"
#include "shared_owners.h"

namespace dsd_qt {

namespace {

QString
manifest_name() {
    return QStringLiteral("replay_copies.json");
}

/* One copy the store made. */
struct ManifestEntry {
    QString path;
    bool kept = false;
};

/* The manifest's entries, or false when it cannot be read or holds anything but {absolute path, state} objects. */
bool
load_manifest(QList<ManifestEntry>* entries) {
    // Read without marking: the manifest is the store's own record, not a store a person keeps.
    const JsonStoreRead read = json_store_read(manifest_name());
    if (read.status == JsonStoreLoad::Unreadable) {
        return false;
    }
    const QJsonArray& array = read.array;
    for (const auto& value : array) {
        const QJsonObject object = value.toObject();
        const QString path = object.value(QStringLiteral("path")).toString();
        const QString state = object.value(QStringLiteral("state")).toString();
        if (!value.isObject() || !QDir::isAbsolutePath(path)
            || (state != QLatin1String("pending") && state != QLatin1String("kept"))) {
            return false;
        }
        entries->append({QDir::cleanPath(path), state == QLatin1String("kept")});
    }
    return true;
}

bool
save_manifest(const QList<ManifestEntry>& entries) {
    QJsonArray array;
    for (const ManifestEntry& entry : entries) {
        array.append(
            QJsonObject{{QStringLiteral("path"), entry.path},
                        {QStringLiteral("state"), entry.kept ? QStringLiteral("kept") : QStringLiteral("pending")}});
    }
    return json_store_save_array(manifest_name(), array);
}

/* Whether @p path lies in replaysRoot(): only such a path can be a copy this store made. */
bool
in_replays(const QString& path) {
    return !path.isEmpty()
           && QDir::cleanPath(path).startsWith(QDir::cleanPath(ReplayStore::replaysRoot()) + QLatin1Char('/'));
}

/* The index of the entry for @p path, or -1. */
qsizetype
entry_index(const QList<ManifestEntry>& entries, const QString& path) {
    for (qsizetype i = 0; i < entries.size(); i++) {
        if (ReplayStore::names({entries.at(i).path}, path)) {
            return i;
        }
    }
    return -1;
}

/* Set the copy at @p path kept or pending. True when it is so now or the manifest does not list it. */
bool
set_state(const QString& path, bool kept) {
    if (!in_replays(path)) {
        return true;
    }
    QList<ManifestEntry> entries;
    if (!load_manifest(&entries)) {
        return false;
    }
    const qsizetype found = entry_index(entries, path);
    if (found < 0 || entries.at(found).kept == kept) {
        return true;
    }
    entries[found].kept = kept;
    return save_manifest(entries);
}

/* The no-replace move out of staging that ReplayStore::Move describes. */
int
move_noreplace(const QString& staged, const QString& destination) {
    int sourceLeft = 0;
    if (dsd_rename_noreplace(staged.toUtf8().constData(), destination.toUtf8().constData(), &sourceLeft) == 0) {
        return 0;
    }
    return errno != 0 ? errno : EIO;
}

/*
 * Publish the staged copy @p staged into replaysRoot() under a free form of @p name, through @p moveCopy, and record it
 * pending. The entry is saved before the move: a crash between the two leaves a pending entry the startup reclaim
 * settles (deleting the copy, or dropping the entry when nothing was moved), never a copy the manifest does not list.
 * A move that fails drops the entry again.
 */
bool
publish_copy(const QString& staged, const QString& name, const ReplayStore::Move& moveCopy, QString* published) {
    QList<ManifestEntry> entries;
    if (!load_manifest(&entries)) {
        return false;
    }
    const QDir root(ReplayStore::replaysRoot());
    QSet<QString> skipped;
    for (int attempt = 0; attempt < ImportService::kPublishAttempts; attempt++) {
        const QString free = unique_import_destination(root, name, skipped);
        if (free.isEmpty()) {
            break;
        }
        const QString destination = QDir::cleanPath(free);
        // The name is free, so an entry still naming it is stale (a reclaim deleted the file and could not save the
        // list): keeping it would let adopt() mark the stale entry instead of this one.
        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [&destination](const ManifestEntry& entry) {
                                         return ReplayStore::names({entry.path}, destination);
                                     }),
                      entries.end());
        QList<ManifestEntry> recorded = entries;
        recorded.append({destination, false});
        if (!save_manifest(recorded)) {
            return false;
        }
        const int error = moveCopy(staged, destination);
        if (error == 0) {
            *published = destination;
            return true;
        }
        if (!save_manifest(entries)) {
            // The entry names a file the store did not move; the next reclaim drops it while the name stays free.
            LOG_WARN("The replay copies list could not be saved after a failed copy.\n");
            return false;
        }
        if (error != EEXIST) {
            break;
        }
        skipped.insert(root.absoluteFilePath(QFileInfo(destination).fileName()));
    }
    return false;
}

/*
 * Delete the pending copy at @p path for the reclaim. True when it is gone now (deleted, or already missing), so its
 * entry can go. Only a regular file directly in replaysRoot() is deleted, never through a link: anything else there is
 * not what this store made, so it and its entry stay.
 */
bool
delete_copy(const QString& path) {
    const QFileInfo info(path);
    if (!info.exists() && !info.isSymLink()) {
        return true;
    }
    if (!info.isFile() || info.isSymLink() || info.isJunction()
        || QDir::cleanPath(info.absolutePath()) != QDir::cleanPath(ReplayStore::replaysRoot())) {
        return false;
    }
    return QFile::remove(path);
}

QVariantMap
failure(const QString& error) {
    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}};
}

qint64
volume_free_bytes(const QString& folder) {
    return static_cast<qint64>(dsd_path_free_bytes(folder.toUtf8().constData()));
}

/*
 * The engine's class of the file at @p path, as openAudioInDevice() dispatches it (dsd_audio_path_input_kind(), and
 * .rrc for its 48 kHz rate): the first four characters after the last '.' of the WHOLE path, a folder's included, when
 * they are ".bin" (dibits), ".raw" or ".sym" (float symbols) or ".rrc"; "" for any other PCM.
 */
QString
path_input_class(const QString& path) {
    const qsizetype dot = path.lastIndexOf(QLatin1Char('.'));
    if (dot < 0) {
        return {};
    }
    QString extension = path.mid(dot, 4);
    for (const char* known : {".bin", ".raw", ".sym", ".rrc"}) {
        if (extension == QLatin1String(known)) {
            return extension;
        }
    }
    return {};
}

/*
 * The name a replay copy of a source of class @p sourceClass (path_input_class()) is stored under in replaysRoot(),
 * from its sanitized @p name, so the copy opens as its source did. The class can differ: a capture classed by a
 * folder (`caps.bin/plain`) is stored as a plain `plain`, and sanitizing can make or undo one (`x.bin.` loses its
 * trailing dot). The source's class, or ".pcm" for other PCM, is then added as the name's extension; so it is when the
 * sanitized name would read as an I/Q capture (`q.iq.` becomes `q.iq.pcm`).
 */
QString
stored_replay_name(const QString& name, const QString& sourceClass) {
    // Issue #940 (B6): sanitizing can make a capture's name of an ordinary file's ("q.iq." loses its dot); that copy
    // keeps its class with the extension added, as "x.bin." does, never a name a start refuses as a capture.
    if (path_input_class(QDir(ReplayStore::replaysRoot()).filePath(name)) == sourceClass && !is_iq_capture_name(name)) {
        return name;
    }
    return sanitized_import_name(name + (sourceClass.isEmpty() ? QStringLiteral(".pcm") : sourceClass), {});
}

/* The name a provider's document has as a file, for its class: its own name, else the pick's, after any slash. */
QString
provider_file_name(const QString& providerName, const QString& hint) {
    QString name = providerName.trimmed().isEmpty() ? hint : providerName;
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return name.mid(name.lastIndexOf(QLatin1Char('/')) + 1);
}

/*
 * A replay's stage, on the import worker: copy the document into the request's staging folder, at most what leaves
 * kReserveBytes free on the volume replaysRoot() is on (no cap when that cannot be read). On success the map carries
 * "staged", the copy's path, and "storeName", the name it is published under (stored_replay_name(): the class of
 * @p localSource, a local pick's file, or else of the provider's name), for the commit to publish.
 */
QVariantMap
stage_replay(const ImportJob& job, const QString& reference, const QString& hint, const QString& localSource,
             const ReplayStore::FreeSpace& freeSpace) {
    const QString root = ReplayStore::replaysRoot();
    if (!QDir().mkpath(root)) {
        auto result = failure(QStringLiteral("local"));
        result.insert(QStringLiteral("name"), sanitized_import_name(QString(), hint));
        return result;
    }
    const qint64 free = freeSpace(root);
    const qint64 budget =
        free < 0 ? std::numeric_limits<qint64>::max() : qMax<qint64>(0, free - ReplayStore::kReserveBytes);
    if (budget == 0) {
        // Not even the reserve is free: nothing fits, so the document is not opened at all.
        auto result = failure(QStringLiteral("too_large"));
        result.insert(QStringLiteral("neededBytes"), qint64{-1});
        result.insert(QStringLiteral("freeBytes"), free);
        result.insert(QStringLiteral("reserveBytes"), ReplayStore::kReserveBytes);
        result.insert(QStringLiteral("name"), sanitized_import_name(QString(), hint));
        return result;
    }
    const QString staged = QDir(job.stagingDir).filePath(QStringLiteral("replay"));
    const int code = job.transport->copy(job.id, reference, staged, budget);
    const ImportCopyProgress copy = job.transport->progress(job.id);
    QVariantMap result;
    switch (code) {
        case DecoderHost::DocumentCopied: {
            // A local pick (#830) keeps its file's class; a provider's document, its name's.
            const QString source = localSource.isEmpty() ? provider_file_name(copy.displayName, hint) : localSource;
            if (is_iq_capture_name(source)) {
                // Issue #940 (B6): only the provider's name says it is an I/Q capture; the staging folder goes with
                // the job, and nothing is published.
                result = failure(QStringLiteral("iq_capture"));
                result.insert(QStringLiteral("name"), sanitized_import_name(copy.displayName, hint));
                break;
            }
            const QString storeName =
                stored_replay_name(sanitized_import_name(copy.displayName, hint), path_input_class(source));
            if (is_iq_capture_name(storeName)) {
                // The name it would be stored under is checked too (fail closed): never published as a capture's.
                result = failure(QStringLiteral("iq_capture"));
                result.insert(QStringLiteral("name"), sanitized_import_name(copy.displayName, hint));
                break;
            }
            result = {{QStringLiteral("ok"), true},
                      {QStringLiteral("staged"), staged},
                      {QStringLiteral("storeName"), storeName}};
            break;
        }
        case DecoderHost::DocumentTooLarge:
            result = failure(QStringLiteral("too_large"));
            result.insert(QStringLiteral("neededBytes"),
                          copy.total >= 0 ? copy.total + ReplayStore::kReserveBytes : qint64{-1});
            result.insert(QStringLiteral("freeBytes"), free);
            result.insert(QStringLiteral("reserveBytes"), ReplayStore::kReserveBytes);
            break;
        case DecoderHost::DocumentLocalFailed:
            result = failure(QStringLiteral("local"));
            result.insert(QStringLiteral("noSpace"), copy.noSpace);
            break;
        case DecoderHost::DocumentCancelled: result = failure(QStringLiteral("cancelled")); break;
        default: result = failure(QStringLiteral("read")); break;
    }
    result.insert(QStringLiteral("name"), sanitized_import_name(copy.displayName, hint));
    return result;
}

/* A saved system keeping a replay in the OS cache, as the migration found it. */
struct CachedReplay {
    QString uid;
    QString filePath; // as the row names it
    QString source;   // the canonical cached file
};

/*
 * The migration's stage, on the import worker: copy each cached file into the request's staging folder through the
 * transport (a forced local copy), each at most what leaves kReserveBytes free. The map lists the copies made, as
 * {source, staged}; a file that does not copy is left for the next start.
 */
QVariantMap
stage_migration(const ImportJob& job, const QStringList& sources, const ReplayStore::FreeSpace& freeSpace) {
    QVariantList copies;
    const QString root = ReplayStore::replaysRoot();
    for (qsizetype i = 0; i < sources.size() && !job.cancelled() && QDir().mkpath(root); i++) {
        const qint64 free = freeSpace(root);
        const qint64 budget =
            free < 0 ? std::numeric_limits<qint64>::max() : qMax<qint64>(0, free - ReplayStore::kReserveBytes);
        const QString staged = QDir(job.stagingDir).filePath(QString::number(i));
        if (job.transport->copy(job.id, sources.at(i), staged, budget) == DecoderHost::DocumentCopied) {
            copies.append(QVariantMap{{QStringLiteral("source"), sources.at(i)}, {QStringLiteral("staged"), staged}});
        }
    }
    return {{QStringLiteral("copies"), copies}};
}

/*
 * The migration's commit, on the Qt thread: publish each copy pending, adopt it just before the save that points the
 * rows still naming its cached file at it, and release every adopted copy no row took. A crash before the adopt leaves
 * a pending copy nothing names, which the next start reclaims before it copies again.
 */
QList<SavedSystemsModel::FilePathMove>
commit_migration(SavedSystemsModel* systems, const QList<CachedReplay>& found, const QVariantMap& staged,
                 const ReplayStore::Move& moveCopy) {
    if (!own_lists_refusal().isEmpty()) {
        return {}; // no row could name a copy: the next start tries again
    }
    QMap<QString, QString> published; // cached file → its copy
    for (const QVariant& value : staged.value(QStringLiteral("copies")).toList()) {
        const QVariantMap copy = value.toMap();
        const QString source = copy.value(QStringLiteral("source")).toString();
        QString path;
        const QString name =
            stored_replay_name(sanitized_import_name(QFileInfo(source).fileName(), {}), path_input_class(source));
        if (!is_iq_capture_name(name)
            && publish_copy(copy.value(QStringLiteral("staged")).toString(), name, moveCopy, &path)) {
            published.insert(source, path);
        }
    }
    // Adopted before the save that names them; one that cannot be adopted stays pending, and its rows keep the cache.
    for (auto it = published.begin(); it != published.end();) {
        it = ReplayStore::adopt(it.value()) ? std::next(it) : published.erase(it);
    }
    QList<SavedSystemsModel::FilePathMove> moves;
    for (const CachedReplay& replay : found) {
        if (published.contains(replay.source)) {
            moves.append({replay.uid, replay.filePath, published.value(replay.source)});
        }
    }
    QStringList applied;
    if (!systems->moveFilePaths(moves, &applied)) {
        LOG_WARN("Saved systems could not be pointed at their replay copies; they keep the cached files.\n");
    }
    for (const QString& path : published) {
        if (!applied.contains(path) && !ReplayStore::release(path)) {
            LOG_WARN("An unused replay copy could not be marked unused; it is kept.\n");
        }
    }
    QList<SavedSystemsModel::FilePathMove> saved;
    for (const auto& move : moves) {
        if (applied.contains(move.to)) {
            saved.append(move);
        }
    }
    return saved;
}

} // namespace

ReplayStore::ReplayStore(DecoderHost* host, ImportService* imports, QObject* parent)
    : QObject(parent), m_host(host), m_imports(imports), m_freeSpace(&volume_free_bytes), m_move(&move_noreplace) {
    m_progressTimer.setInterval(kProgressIntervalMs);
    connect(&m_progressTimer, &QTimer::timeout, this, &ReplayStore::pollProgress);
}

// The service goes before this store at teardown; nothing here may reach it.
ReplayStore::~ReplayStore() = default;

QString
ReplayStore::replaysRoot() {
    return json_store_path(QStringLiteral("replays"));
}

QString
ReplayStore::manifestPath() {
    return json_store_path(manifest_name());
}

int
ReplayStore::beginReplayImport(const QString& reference, const QString& fileName) {
    cancelReplayImport();
    // Issue #830: where the host has DSD-neo's file browser, a local pick can be on a drive that goes away or in the
    // inbox the user clears, so it is copied like a document; elsewhere (the desktop) it is used where it is.
    const bool copiesLocal = m_host != nullptr && m_host->fileBrowserSupported();
    const QString localSource = local_document_path(reference);
    const QString local = copiesLocal ? QString() : localSource;
    if (is_iq_capture_name(localSource) || is_iq_capture_name(fileName)) {
        // Issue #940 (B6): a dsd-neo I/Q capture's data or sidecar is no recording a File source plays (-i would read
        // it as raw audio): refused by its name, before anything is copied. The selection the wizard had stays.
        QVariantMap refused = failure(QStringLiteral("iq_capture"));
        refused.insert(QStringLiteral("name"),
                       local.isEmpty() ? sanitized_import_name(QString(), fileName) : QFileInfo(local).fileName());
        const qint64 id = ImportService::newRequestId();
        answerQueued(id, refused);
        return static_cast<int>(id);
    }
    if (!local.isEmpty() || m_imports.isNull()) {
        const qint64 id = ImportService::newRequestId();
        QVariantMap result = failure(QStringLiteral("read"));
        if (!local.isEmpty()) {
            // A file the engine can open as it is: no copy, and nothing for the store to own.
            result = {{QStringLiteral("ok"), true},
                      {QStringLiteral("path"), QDir::cleanPath(local)},
                      {QStringLiteral("name"), QFileInfo(local).fileName()}};
        }
        if (!result.contains(QStringLiteral("name"))) {
            result.insert(QStringLiteral("name"), sanitized_import_name(QString(), fileName));
        }
        answerQueued(id, result);
        return static_cast<int>(id);
    }
    const FreeSpace freeSpace = m_freeSpace;
    const QString name = sanitized_import_name(QString(), fileName);
    QPointer<ReplayStore> self(this);
    const qint64 id = m_imports->submit(
        [reference, fileName, localSource, freeSpace](const ImportJob& job) {
            return stage_replay(job, reference, fileName, localSource, freeSpace);
        },
        [self, name](qint64 request, const QVariantMap& staged, bool cancelled) {
            if (self.isNull()) {
                return;
            }
            // Every answer names its document; a request whose stage never ran (no staging folder) has the pick's.
            QVariantMap named = staged;
            if (named.value(QStringLiteral("name")).toString().isEmpty()) {
                named.insert(QStringLiteral("name"), name);
            }
            self->commitImport(request, named, cancelled);
        });
    m_current = id;
    m_copyName = name;
    m_copyBytes = 0;
    m_copyTotal = -1;
    m_progressTimer.start();
    Q_EMIT progressChanged();
    return static_cast<int>(id);
}

void
ReplayStore::cancelReplayImport() {
    if (m_current == 0 || m_imports.isNull()) {
        return;
    }
    // The commit runs on this thread and has not run yet, so the outcome is settled now: the answer goes at once
    // rather than after a copy a provider may never let go of. The copy is still stopped where it can be.
    const qint64 id = m_current;
    pollProgress(); // the provider's name for the document, once the copy has it
    m_imports->cancel(id);
    m_dropped.insert(id);
    QVariantMap result = failure(QStringLiteral("cancelled"));
    result.insert(QStringLiteral("name"), m_copyName);
    endCopy(id);
    answerQueued(id, result);
}

bool
ReplayStore::copying() const {
    return m_current != 0;
}

QString
ReplayStore::copyName() const {
    return m_copyName;
}

qint64
ReplayStore::copyBytes() const {
    return m_copyBytes;
}

qint64
ReplayStore::copyTotal() const {
    return m_copyTotal;
}

bool
ReplayStore::adopt(const QString& path) {
    return set_state(path, true);
}

bool
ReplayStore::release(const QString& path) {
    return set_state(path, false);
}

namespace {

/* What the saved systems play. On the library that the programs share, it says so, and not the rows, which can show
   what was. */
class PlayedFiles {
  public:
    explicit PlayedFiles(const SavedSystemsModel& systems) : m_library(shared_recording_limit()) {
        if (m_library) {
            m_known = m_library->read() && m_library->look(&m_files);
        } else {
            m_named = systems.filePaths();
            m_known = own_systems_are_complete();
        }
    }

    bool
    known() const {
        return m_known;
    }

    /* Whether the copy at @p path is one of them. */
    bool
    have(const QString& path) const {
        dsd_file_object_t copy = {};
        if (!m_library) {
            return ReplayStore::names(m_named, path);
        }
        if (dsd_path_object(platform_path(path).constData(), &copy) != 0) {
            return errno != ENOENT && errno != ENOTDIR;
        }
        return m_library->keepsName(path) || std::any_of(m_files.cbegin(), m_files.cend(), [&copy](const auto& file) {
                   return dsd_file_object_same(&file, &copy) == 1;
               });
    }

    /* Removes the copy at @p path, if none of them became another one. @return False when neither this nor any other
       copy may go now. */
    bool
    removeOther(const QString& path, bool* gone) const {
        const std::shared_ptr<void> hold = m_library ? m_library->hold() : nullptr;
        if (m_library && !hold) {
            return false;
        }
        *gone = delete_copy(path);
        return true;
    }

  private:
    std::unique_ptr<RecordingLimitOwner> m_library; /* null on the window's own lists */
    QList<dsd_file_object_t> m_files;
    QStringList m_named;
    bool m_known = true;
};

} // namespace

void
ReplayStore::reclaim(const SavedSystemsModel& systems, bool systemsLoaded) {
    QList<ManifestEntry> entries;
    if (!load_manifest(&entries)) {
        // What it listed stays where it is (nothing proves the store made it); later copies are recorded again.
        const QString aside = manifestPath() + QStringLiteral(".bad");
        QFile::remove(aside);
        if (!QFile::rename(manifestPath(), aside)) {
            LOG_WARN("The replay copies list cannot be read or set aside; replay copies are kept.\n");
        }
        return;
    }
    if (!systemsLoaded || (m_host != nullptr && m_host->engineBusy())) {
        return;
    }
    const PlayedFiles played(systems);
    if (!played.known()) {
        return;
    }
    QList<ManifestEntry> left;
    bool go = true;
    for (const ManifestEntry& entry : entries) {
        bool gone = false;
        if (go && !entry.kept && !played.have(entry.path)) {
            go = played.removeOther(entry.path, &gone);
        }
        if (!gone) {
            left.append(entry);
        }
    }
    // A save that fails leaves entries for files that are gone; the next reclaim drops them.
    if (left.size() != entries.size() && !save_manifest(left)) {
        LOG_WARN("The replay copies list could not be saved after removing unused copies.\n");
    }
}

namespace {

/* The cached file saved system @p system replays from, canonical, when it is one to migrate out of @p cache; else "".
   Issue #940 (B6): an I/Q capture file is no replay: left as it is, so its start is refused by its name. A copy could
   be renamed past that check ("a.iq (2).json"). */
QString
cached_replay_source(const QVariantMap& system, const QString& cache) {
    const QString filePath = system.value(QStringLiteral("filePath")).toString();
    const QFileInfo original(filePath);
    const QString source = original.canonicalFilePath();
    const bool cached = system.value(QStringLiteral("sourceType")).toString() == QLatin1String("file")
                        && !source.isEmpty() && source.startsWith(cache + QLatin1Char('/')) && original.isFile();
    return cached && !is_iq_capture_name(source) && !is_iq_capture_name(filePath) ? source : QString();
}

} // namespace

void
ReplayStore::migrateCachedReplays(SavedSystemsModel* systems) {
    const QString cache =
        QFileInfo(QStandardPaths::writableLocation(QStandardPaths::CacheLocation)).canonicalFilePath();
    if (systems == nullptr || m_imports.isNull() || cache.isEmpty()) {
        return;
    }
    QList<CachedReplay> found;
    QStringList sources;
    for (int row = 0; row < systems->count(); row++) {
        const QVariantMap system = systems->get(row);
        const QString filePath = system.value(QStringLiteral("filePath")).toString();
        const QString source = cached_replay_source(system, cache);
        if (source.isEmpty()) {
            continue;
        }
        found.append({system.value(QStringLiteral("uid")).toString(), filePath, source});
        if (!sources.contains(source)) {
            sources.append(source);
        }
    }
    if (sources.isEmpty()) {
        return;
    }
    const FreeSpace freeSpace = m_freeSpace;
    const Move moveCopy = m_move;
    const QPointer<SavedSystemsModel> model(systems);
    const QPointer<ReplayStore> self(this);
    (void)m_imports->submit(
        [sources, freeSpace](const ImportJob& job) { return stage_migration(job, sources, freeSpace); },
        [model, self, found, moveCopy](qint64, const QVariantMap& staged, bool cancelled) {
            // Cancelled (the app is closing) or gone: nothing is published, and the next start tries again.
            if (!cancelled && !model.isNull()) {
                const auto moves = commit_migration(model.data(), found, staged, moveCopy);
                if (!self.isNull()) {
                    self->recordMigration(moves);
                }
            }
        });
}

void
ReplayStore::recordMigration(const QList<SavedSystemsModel::FilePathMove>& moves) {
    if (!moves.isEmpty()) {
        m_migrated.append(moves);
        Q_EMIT replaysMigrated();
    }
}

QString
ReplayStore::migratedPath(const QString& uid, const QString& path) const {
    using PathMove = SavedSystemsModel::FilePathMove;
    const auto moved = [&path](const PathMove& move) { return names({move.from}, path); };
    auto found = std::find_if(m_migrated.cbegin(), m_migrated.cend(),
                              [&uid, &moved](const PathMove& move) { return move.uid == uid && moved(move); });
    if (found == m_migrated.cend()) {
        found = std::find_if(m_migrated.cbegin(), m_migrated.cend(), moved);
    }
    return found != m_migrated.cend() ? found->to : path;
}

bool
ReplayStore::names(const QStringList& paths, const QString& path) {
    if (path.isEmpty()) {
        return false;
    }
    const QString clean = QDir::cleanPath(path);
    const QString canonical = QFileInfo(path).canonicalFilePath();
    return std::any_of(paths.cbegin(), paths.cend(), [&clean, &canonical](const QString& candidate) {
        return !candidate.isEmpty()
               && (QDir::cleanPath(candidate) == clean
                   || (!canonical.isEmpty() && QFileInfo(candidate).canonicalFilePath() == canonical));
    });
}

void
ReplayStore::setFreeSpace(FreeSpace freeSpace) {
    m_freeSpace = std::move(freeSpace);
}

void
ReplayStore::setMove(Move move) {
    m_move = std::move(move);
}

void
ReplayStore::commitImport(qint64 id, const QVariantMap& staged, bool cancelled) {
    if (m_dropped.remove(id)) {
        // Answered at its cancel: the staged copy is let go with its staging folder.
        return;
    }
    QVariantMap result = staged;
    const QString name = staged.value(QStringLiteral("name")).toString();
    if (cancelled) {
        result = failure(QStringLiteral("cancelled"));
        result.insert(QStringLiteral("name"), name);
    } else if (staged.value(QStringLiteral("ok")).toBool()) {
        // Recorded pending before QML sees it: a copy is never left unlisted, so a later start can reclaim it.
        QString path;
        const QString storeName = staged.value(QStringLiteral("storeName")).toString();
        result = publish_copy(staged.value(QStringLiteral("staged")).toString(), storeName.isEmpty() ? name : storeName,
                              m_move, &path)
                     ? QVariantMap{{QStringLiteral("ok"), true}, {QStringLiteral("path"), path}}
                     : failure(QStringLiteral("local"));
        result.insert(QStringLiteral("name"), name);
    }
    result.remove(QStringLiteral("staged"));
    result.remove(QStringLiteral("storeName"));
    endCopy(id);
    Q_EMIT replayImportFinished(static_cast<int>(id), result);
}

void
ReplayStore::answerQueued(qint64 id, const QVariantMap& result) {
    QMetaObject::invokeMethod(
        this, [this, id, result]() { Q_EMIT replayImportFinished(static_cast<int>(id), result); },
        Qt::QueuedConnection);
}

void
ReplayStore::pollProgress() {
    if (m_current == 0 || m_imports.isNull()) {
        return;
    }
    // Between copies, and once the stage ended, the service knows nothing: the last reading stands.
    const ImportCopyProgress progress = m_imports->progress(m_current);
    if (progress.bytes < 0) {
        return;
    }
    const QString name = progress.displayName.isEmpty() ? m_copyName : sanitized_import_name(progress.displayName, {});
    if (name == m_copyName && progress.bytes == m_copyBytes && progress.total == m_copyTotal) {
        return;
    }
    m_copyName = name;
    m_copyBytes = progress.bytes;
    m_copyTotal = progress.total;
    Q_EMIT progressChanged();
}

void
ReplayStore::endCopy(qint64 id) {
    if (id != m_current) {
        return;
    }
    m_current = 0;
    m_progressTimer.stop();
    Q_EMIT progressChanged();
}

} // namespace dsd_qt
