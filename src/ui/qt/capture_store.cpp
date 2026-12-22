// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "capture_store.h"

#include <QByteArray>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QIODevice>
#include <QLatin1Char>
#include <QLatin1String>
#include <QMap>
#include <QPointer>
#include <QRegularExpression>
#include <QSaveFile>
#include <QString>
#include <QStringList>
#include <QTimeZone>
#include <QVariant>
#include <Qt>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <dsd-neo/app_control/iq_capture_check.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <numeric>
#include <qflags.h>
#include <stdint.h>
#include <type_traits>
#include <utility>
#include "capture_file_ids.h"
#include "capture_zip.h"
#include "decoder_host.h"
#include "platform_path.h"
#include "realtime_clock.h"

namespace dsd_qt {

namespace {

constexpr int kMaxReserveTries = 64;
/* The highest folder serial: the folder grammar's nine digits, which reading, reserving, listing and deleting share. */
constexpr qint64 kMaxSerial = 999999999LL;

const QRegularExpression&
folder_pattern() {
    static const QRegularExpression pattern(QStringLiteral("^(\\d{8})-(\\d{6})Z-(\\d{1,9})$"));
    return pattern;
}

const QRegularExpression&
data_pattern() {
    static const QRegularExpression pattern(QStringLiteral("^dsdneo_\\d{8}_\\d{6}Z\\.iq$"));
    return pattern;
}

const QRegularExpression&
temp_pattern() {
    static const QRegularExpression pattern(
        QStringLiteral("^dsdneo_\\d{8}_\\d{6}Z\\.iq\\.json\\.tmp\\.[A-Za-z0-9]{6}$"));
    return pattern;
}

const QRegularExpression&
sidecar_pattern() {
    static const QRegularExpression pattern(QStringLiteral("^dsdneo_\\d{8}_\\d{6}Z\\.iq\\.json$"));
    return pattern;
}

qint64
volume_free_bytes(const QString& folder) {
    return static_cast<qint64>(dsd_path_free_bytes(platform_path(folder).constData()));
}

int
path_identity(const QString& path, CaptureStore::FileId* out) {
    return CaptureStore::readFileId(path, out);
}

/* Both of @p paths' identities, as @p identity reads them: false when either is no regular file. */
bool
read_pair(const CaptureStore::FileIdentity& identity, const QStringList& paths, QList<CaptureStore::FileId>* out) {
    out->clear();
    for (const QString& path : paths) {
        CaptureStore::FileId file;
        if (identity(path, &file) != 0) {
            return false;
        }
        out->append(file);
    }
    return true;
}

bool
same_pair(const QList<CaptureStore::FileId>& a, const QList<CaptureStore::FileId>& b) {
    return a.size() == b.size()
           && std::equal(
               a.cbegin(), a.cend(), b.cbegin(), [](const CaptureStore::FileId& x, const CaptureStore::FileId& y) {
                   return dsd_file_identity_equal(&x.file, &y.file) != 0 && x.device == y.device && x.inode == y.inode;
               });
}

/* The rows of @p before (root and id) that @p after lists otherwise, its inspected identities included, or not at all. */
QList<QPair<QString, QString>>
changed_rows(const QVariantList& before, const QVariantList& after) {
    QHash<QPair<QString, QString>, QVariantMap> now;
    for (const QVariant& value : after) {
        const QVariantMap row = value.toMap();
        now.insert({row.value(QStringLiteral("root")).toString(), row.value(QStringLiteral("id")).toString()}, row);
    }
    QList<QPair<QString, QString>> changed;
    for (const QVariant& value : before) {
        const QVariantMap row = value.toMap();
        const QPair<QString, QString> key{row.value(QStringLiteral("root")).toString(),
                                          row.value(QStringLiteral("id")).toString()};
        const auto it = now.constFind(key);
        if (it == now.cend() || it.value() != row) {
            changed.append(key);
        }
    }
    return changed;
}

QVariantList
identity_list(const QList<CaptureStore::FileId>& files) {
    QVariantList list;
    for (const CaptureStore::FileId& id : files) {
        // One item each: append() of a list would add its items.
        list.append(QVariant(QVariantList{static_cast<qint64>(id.file.size), static_cast<qint64>(id.file.mtime_s),
                                          static_cast<int>(id.file.mtime_ns), id.device, id.inode}));
    }
    return list;
}

/* @p files (identity_list()) as identities, or empty when one is not five numbers. */
QList<CaptureStore::FileId>
identities_of(const QVariantList& files) {
    QList<CaptureStore::FileId> out;
    for (const QVariant& value : files) {
        const QVariantList fields = value.toList();
        if (fields.size() != 5) {
            return {};
        }
        CaptureStore::FileId id;
        id.file.kind = 1;
        id.file.size = fields.at(0).toLongLong();
        id.file.mtime_s = fields.at(1).toLongLong();
        id.file.mtime_ns = static_cast<int32_t>(fields.at(2).toInt());
        id.device = fields.at(3).toLongLong();
        id.inode = fields.at(4).toLongLong();
        out.append(id);
    }
    return out;
}

/* The key a per-capture marker (a queued delete) is kept under: its root and its folder's name. */
QString
marker_key(const QString& root, const QString& id) {
    return root + QLatin1Char('\n') + id;
}

QString
counter_path(const QString& stateDir) {
    return QDir(stateDir).filePath(QStringLiteral("capture_serial"));
}

/* The root the next capture goes in: the first whose storage is there (its parent folder exists). The last, in the
   app's own storage, is always usable. "" with no roots. */
QString
writable_root(const QStringList& roots) {
    for (qsizetype i = 0; i < roots.size(); ++i) {
        const bool last = i + 1 == roots.size();
        if (last || QFileInfo(roots.at(i)).absoluteDir().exists()) {
            return roots.at(i);
        }
    }
    return {};
}

/* Shared storage (any root before the last) is away: its parent folder is not there. */
bool
storage_away(const QStringList& roots) {
    for (qsizetype i = 0; i + 1 < roots.size(); ++i) {
        if (!QFileInfo(roots.at(i)).absoluteDir().exists()) {
            return true;
        }
    }
    return false;
}

/* A real folder (no link, no junction) directly inside @p root, as their canonical paths say. */
bool
inside_root(const QFileInfo& entry, const QString& root) {
    if (entry.isSymLink() || entry.isJunction()) {
        return false;
    }
    const QString canonicalRoot = QFileInfo(root).canonicalFilePath();
    const QString canonical = entry.canonicalFilePath();
    return !canonicalRoot.isEmpty() && !canonical.isEmpty() && QFileInfo(canonical).absolutePath() == canonicalRoot;
}

QFileInfoList
entries_of(const QString& dir) {
    return QDir(dir).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDir::Name);
}

/* What a capture folder holds: its capture files, by kind, and whether anything else (or a capture name that is no
   regular file) is there. */
struct FolderFiles {
    QFileInfoList data;
    QFileInfoList sidecars;
    /* The writer's own temporary sidecars (`<data>.json.tmp.XXXXXX`, regular files), left when it was stopped while
       replacing its sidecar: no foreign file, removed with the capture. */
    QFileInfoList temps;
    bool unsafe = false;
    bool foreign = false;
};

FolderFiles
folder_files(const QString& dir) {
    FolderFiles files;
    for (const QFileInfo& entry : entries_of(dir)) {
        const QString name = entry.fileName();
        const bool data = data_pattern().match(name).hasMatch();
        const bool sidecar = sidecar_pattern().match(name).hasMatch();
        const bool regular = entry.isFile() && !entry.isSymLink() && !entry.isJunction();
        if (!data && !sidecar && regular && temp_pattern().match(name).hasMatch()) {
            files.temps.append(entry);
        } else if (!data && !sidecar) {
            files.foreign = true;
        } else if (!regular) {
            files.unsafe = true;
        } else {
            (data ? files.data : files.sidecars).append(entry);
        }
    }
    return files;
}

qint64
started_ms(const char* utc, const QString& folderName) {
    QDateTime at = QDateTime::fromString(QString::fromUtf8(utc), Qt::ISODate);
    if (!at.isValid()) {
        // Built in UTC from its fields: parsed as local time first, a time in a daylight-saving gap would move.
        const QRegularExpressionMatch match = folder_pattern().match(folderName);
        const QDate date = QDate::fromString(match.captured(1), QStringLiteral("yyyyMMdd"));
        const QTime time = QTime::fromString(match.captured(2), QStringLiteral("HHmmss"));
        at = date.isValid() && time.isValid() ? QDateTime(date, time, QTimeZone::UTC) : QDateTime();
    }
    return at.isValid() ? at.toMSecsSinceEpoch() : 0;
}

QString
state_name(dsd_app_iq_capture_state state) {
    switch (state) {
        case DSD_APP_IQ_CAPTURE_COMPLETE: return QStringLiteral("complete");
        case DSD_APP_IQ_CAPTURE_INTERRUPTED: return QStringLiteral("interrupted");
        case DSD_APP_IQ_CAPTURE_UNCHECKED: return QStringLiteral("unchecked");
        case DSD_APP_IQ_CAPTURE_MALFORMED:
        default: return QStringLiteral("malformed");
    }
}

/* @p row with what the replay reader found of the pair @p data and @p sidecar. */
void
fill_inspected(QVariantMap& row, const QFileInfo& data, const QFileInfo& sidecar) {
    dsd_app_iq_capture_info info{};
    const QByteArray name = data.fileName().toUtf8();
    if (dsd_app_iq_capture_inspect(platform_path(sidecar.filePath()).constData(), name.constData(),
                                   DSD_APP_IQ_CAPTURE_SIDECAR_MAX_BYTES, &info)
        != 0) {
        info.state = DSD_APP_IQ_CAPTURE_MALFORMED;
    }
    // Nothing recorded: a zero-byte data file beside the provisional sidecar the writer opens with. A broken sidecar, or
    // a finalized one naming bytes the file lacks, keeps the inspector's state.
    const bool empty = data.size() == 0 && info.state == DSD_APP_IQ_CAPTURE_INTERRUPTED && info.data_bytes == 0;
    row.insert(QStringLiteral("state"), empty ? QStringLiteral("notStarted") : state_name(info.state));
    row.insert(QStringLiteral("startedMs"), started_ms(info.started_utc, row.value(QStringLiteral("id")).toString()));
    row.insert(QStringLiteral("centerHz"), static_cast<qint64>(info.center_frequency_hz));
    const qint64 samples = info.sample_bytes > 0 ? static_cast<qint64>(info.effective_bytes / info.sample_bytes) : 0;
    row.insert(QStringLiteral("durationMs"),
               info.sample_rate_hz > 0 ? samples * 1000 / static_cast<qint64>(info.sample_rate_hz) : qint64{0});
    row.insert(QStringLiteral("sampleRateHz"), static_cast<qint64>(info.sample_rate_hz));
    row.insert(QStringLiteral("sampleBytes"), static_cast<qint64>(info.sample_bytes));
    row.insert(QStringLiteral("format"), QString::fromUtf8(info.sample_format));
    row.insert(QStringLiteral("endReason"), QString::fromUtf8(info.end_reason));
    row.insert(QStringLiteral("limitReached"), info.size_limit_reached != 0);
    row.insert(QStringLiteral("captureDrops"), static_cast<qint64>(info.capture_drops));
    row.insert(QStringLiteral("ringDrops"), static_cast<qint64>(info.input_ring_drops));
}

/* Whether a temporary sidecar of @p files has a stem other than the capture's (its data file's, else its sidecar's,
   else the first temporary file's). */
bool
temps_of_another_stem(const FolderFiles& files) {
    const auto stemOf = [](const QFileInfo& temp) {
        return temp.fileName().left(temp.fileName().indexOf(QStringLiteral(".json.tmp.")));
    };
    QString stem = !files.data.isEmpty()       ? files.data.first().fileName()
                   : !files.sidecars.isEmpty() ? files.sidecars.first().fileName().chopped(5) // ".json"
                                               : QString();
    if (stem.isEmpty() && !files.temps.isEmpty()) {
        stem = stemOf(files.temps.first());
    }
    return std::any_of(files.temps.cbegin(), files.temps.cend(),
                       [&stem, &stemOf](const QFileInfo& temp) { return stemOf(temp) != stem; });
}

/* What a folder holding @p files is before its sidecar is read, or "" for an exact pair to inspect. */
QString
files_state(const FolderFiles& files) {
    const bool pair = files.data.size() == 1 && files.sidecars.size() == 1;
    const bool siblings =
        pair && files.sidecars.first().fileName() == files.data.first().fileName() + QStringLiteral(".json");
    if (files.unsafe || files.data.size() > 1 || files.sidecars.size() > 1 || (pair && !siblings)) {
        return QStringLiteral("malformed");
    }
    // A temporary sidecar belongs to the capture only by the capture's own data stem: one of another stem makes the
    // folder hold more than one capture's files.
    if (temps_of_another_stem(files)) {
        return QStringLiteral("malformed");
    }
    if (pair) {
        return {};
    }
    // One file or none: nothing was written (no files, or an empty data file alone), else a file is missing.
    const bool nothing = files.sidecars.isEmpty() && (files.data.isEmpty() || files.data.first().size() == 0);
    return nothing ? QStringLiteral("notStarted") : QStringLiteral("partial");
}

/* @p row's pair as Save and Share select it: its paths and both identities, read before and after the replay reader's
   check, kept only for a complete pair neither of whose files changed meanwhile. */
void
fill_inspected_pair(QVariantMap& row, const QFileInfo& data, const QFileInfo& sidecar,
                    const CaptureStore::FileIdentity& identity) {
    const QStringList paths{data.filePath(), sidecar.filePath()};
    QList<CaptureStore::FileId> before;
    QList<CaptureStore::FileId> after;
    const bool read = read_pair(identity, paths, &before);
    fill_inspected(row, data, sidecar);
    if (read && row.value(QStringLiteral("state")).toString() == QLatin1String("complete")
        && read_pair(identity, paths, &after) && same_pair(before, after)) {
        row.insert(QStringLiteral("pairPaths"), paths);
        row.insert(QStringLiteral("pairFiles"), identity_list(after));
    }
}

/* The row for capture folder @p folder of @p root; a @p held folder (one a session may still write) is not inspected:
   its state is the store's overlay. */
QVariantMap
folder_row(const QString& root, const QFileInfo& folder, bool held, const std::function<bool()>& current,
           const CaptureStore::FileIdentity& identity) {
    const FolderFiles files = folder_files(folder.filePath());
    const QFileInfoList all = files.data + files.sidecars;
    const qint64 bytes = std::accumulate(all.cbegin(), all.cend(), qint64{0},
                                         [](qint64 sum, const QFileInfo& file) { return sum + file.size(); });
    QVariantMap row{{QStringLiteral("id"), folder.fileName()},
                    {QStringLiteral("root"), root},
                    {QStringLiteral("bytes"), bytes},
                    {QStringLiteral("startedMs"), started_ms("", folder.fileName())},
                    {QStringLiteral("dataBytes"), files.data.isEmpty() ? qint64{0} : files.data.first().size()},
                    {QStringLiteral("centerHz"), qint64{0}},
                    {QStringLiteral("durationMs"), qint64{0}},
                    {QStringLiteral("other"), files.foreign}};
    const QString state = held ? QStringLiteral("held") : files_state(files);
    if (state.isEmpty()) {
        // Enumerating its files took time: a reservation may have replaced this listing since.
        if (!current()) {
            return {};
        }
        fill_inspected_pair(row, files.data.first(), files.sidecars.first(), identity);
    } else {
        row.insert(QStringLiteral("state"), state);
    }
    return row;
}

/* Whether the listing this walk belongs to is still the latest asked for. */
using StillCurrent = std::function<bool()>;

/* Every capture folder in @p roots, newest first, those named in @p held uninspected; @p highest the highest folder
   serial seen (-1 for none). Without @p inspect only the serials are counted (no row). A walk @p current says is
   stale stops before the next pair it would inspect: its result is dropped. */
QVariantList
list_rows(const QStringList& roots, const QStringList& held, bool inspect, const StillCurrent& fresh,
          const StillCurrent& current, const std::function<void()>& entryHook,
          const CaptureStore::FileIdentity& identity, qint64* used, qint64* highest) {
    QVariantList rows;
    *used = 0;
    *highest = -1;
    for (const QString& root : roots) {
        // Checked before each root and each entry, inspecting or not, and read one entry at a time: a stale walk (a
        // teardown, a later listing) stops at once, whatever the folders' number.
        if (!fresh()) {
            return {};
        }
        QDirIterator folders(root, QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot);
        while (folders.hasNext()) {
            folders.next();
            if (entryHook) {
                entryHook();
            }
            if (!fresh()) {
                return {};
            }
            const QFileInfo entry = folders.fileInfo();
            const QRegularExpressionMatch match = folder_pattern().match(entry.fileName());
            if (match.hasMatch()) {
                *highest = std::max(*highest, match.captured(3).toLongLong());
            }
            if (!inspect || !match.hasMatch() || !inside_root(entry, root)) {
                continue;
            }
            if (!current()) {
                return {}; // a later listing replaced this one, with what it holds since
            }
            const QVariantMap row = folder_row(root, entry, held.contains(entry.fileName()), current, identity);
            if (row.isEmpty()) {
                return {};
            }
            *used += row.value(QStringLiteral("bytes")).toLongLong();
            rows.append(row);
        }
    }
    std::sort(rows.begin(), rows.end(), [](const QVariant& a, const QVariant& b) {
        const QVariantMap left = a.toMap();
        const QVariantMap right = b.toMap();
        const qint64 l = left.value(QStringLiteral("startedMs")).toLongLong();
        const qint64 r = right.value(QStringLiteral("startedMs")).toLongLong();
        return l != r ? l > r
                      : left.value(QStringLiteral("id")).toString() > right.value(QStringLiteral("id")).toString();
    });
    return rows;
}

/* The next serial the counter holds: -2 when there is no counter yet, -1 when one is there but cannot be read (a
   serial handed out before would be given again). */
qint64
read_counter(const QString& stateDir) {
    const QString path = counter_path(stateDir);
    const QByteArray native = platform_path(path);
    if (dsd_path_exists_nofollow(native.constData()) == 0) {
        return -2;
    }
    FILE* fp = dsd_fopen_existing_regular_file(native.constData(), "rb");
    if (fp == nullptr) {
        return -1;
    }
    char text[32] = {0};
    const size_t got = fread(text, 1U, sizeof text - 1U, fp);
    const bool closed = fclose(fp) == 0;
    bool ok = false;
    const QString digits = QString::fromLatin1(text, static_cast<qsizetype>(got));
    const qint64 value = digits.toLongLong(&ok);
    // The next serial: at most one past the highest a folder can carry (then every serial is used).
    static const QRegularExpression shape(QStringLiteral("^\\d{1,10}$"));
    return closed && ok && value >= 0 && value <= kMaxSerial + 1 && shape.match(digits).hasMatch() ? value : -1;
}

bool
write_counter(const QString& stateDir, qint64 next) {
    QDir().mkpath(stateDir);
    QSaveFile file(counter_path(stateDir));
    return file.open(QIODevice::WriteOnly) && file.write(QByteArray::number(next)) > 0 && file.commit();
}

QVariantMap
reserve_failure(const QString& error) {
    return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}};
}

/* Make the capture folder: the next serial, written down before its folder is made, so no number is handed out twice
   even when the folder of a lower one was deleted since. No folder is enumerated here: @p highest is the highest
   serial a listing saw (-1 for none), and with no counter yet it is needed (@p listed), else the reservation waits. */
QVariantMap
make_folder(const QString& root, const QString& stateDir, qint64 highest, bool listed, qint64 nowMs) {
    const QDateTime at = QDateTime::fromMSecsSinceEpoch(nowMs, QTimeZone::UTC);
    const QString stamp = at.toString(QStringLiteral("yyyyMMdd-HHmmss"));
    const qint64 counted = read_counter(stateDir);
    if (counted == -1) {
        return reserve_failure(QStringLiteral("counter"));
    }
    if (counted == -2 && !listed) {
        return reserve_failure(QStringLiteral("notReady")); // the folders on disk are not counted yet
    }
    qint64 serial = std::max(std::max<qint64>(counted, 0), highest + 1);
    for (int tries = 0; tries < kMaxReserveTries; ++tries, ++serial) {
        if (serial > kMaxSerial) {
            return reserve_failure(QStringLiteral("exhausted")); // a folder no listing would read
        }
        const QString id = stamp + QStringLiteral("Z-") + QString::number(serial);
        if (!write_counter(stateDir, serial + 1)) {
            return reserve_failure(QStringLiteral("storage"));
        }
        if (QDir(root).mkdir(id)) {
            const QString dir = QDir(root).filePath(id);
            const QString data = QStringLiteral("dsdneo_%1Z.iq").arg(at.toString(QStringLiteral("yyyyMMdd_HHmmss")));
            return {{QStringLiteral("ok"), true},
                    {QStringLiteral("serial"), serial},
                    {QStringLiteral("id"), id},
                    {QStringLiteral("dir"), dir},
                    {QStringLiteral("path"), QDir(dir).filePath(data)}};
        }
        if (!QFileInfo::exists(QDir(root).filePath(id))) {
            return reserve_failure(QStringLiteral("storage"));
        }
    }
    return reserve_failure(QStringLiteral("storage"));
}

/* The space check a capture of @p maxMb MiB into @p folder passes: "" or the error. */
QString
space_error(const CaptureStore::FreeSpace& freeSpace, const QString& folder, int maxMb, qint64* free, qint64* need) {
    *need = static_cast<qint64>(maxMb) * CaptureStore::kBytesPerMib + CaptureStore::kSpareBytes;
    *free = freeSpace(folder);
    if (*free < 0) {
        return QStringLiteral("unknownSpace");
    }
    return *free < *need ? QStringLiteral("space") : QString();
}

QVariantMap
reserve_capture(const QStringList& roots, const QString& stateDir, int maxMb, qint64 highest, bool listed,
                qint64 nowMs) {
    const QString root = writable_root(roots);
    if (root.isEmpty() || maxMb <= 0 || !QDir().mkpath(root)) {
        return reserve_failure(QStringLiteral("storage"));
    }
    QVariantMap result = make_folder(root, stateDir, highest, listed, nowMs);
    result.insert(QStringLiteral("maxMb"), maxMb);
    return result;
}

/* The root that holds capture folder @p id (a link counts): "" for none, and @p twice set when more than one root
   holds that name (a folder copied back over USB, say), which then names no one capture. */
QString
root_of(const QStringList& roots, const QString& id, bool* twice) {
    QString found;
    *twice = false;
    for (const QString& root : roots) {
        const QFileInfo folder(QDir(root).filePath(id));
        if (folder.exists() || folder.isSymLink()) {
            *twice = *twice || !found.isEmpty();
            found = found.isEmpty() ? root : found;
        }
    }
    return found;
}

QString
remove_folder(const QStringList& roots, const QString& id, const QString& chosen) {
    bool twice = false;
    const QString found = root_of(roots, id, &twice);
    if (twice) {
        return QStringLiteral("ambiguous");
    }
    // Only the folder the row named: one that went (its storage away) is missing, never another root's of that name.
    const QString root = QDir::cleanPath(chosen);
    const QFileInfo named(QDir(root).filePath(id));
    if (found.isEmpty() || QDir::cleanPath(found) != root || !roots.contains(root)
        || !folder_pattern().match(id).hasMatch() || !(named.exists() || named.isSymLink())) {
        return QStringLiteral("missing");
    }
    const QFileInfo folder(QDir(root).filePath(id));
    if (!folder.isDir() || !inside_root(folder, root)) {
        return QStringLiteral("other");
    }
    const FolderFiles files = folder_files(folder.filePath());
    if (files.foreign || files.unsafe) {
        return QStringLiteral("other");
    }
    // More than one capture's files, or a pair that are not siblings: which two are "the capture" is not known.
    if (files_state(files) == QLatin1String("malformed")) {
        return QStringLiteral("ambiguous");
    }
    // The sidecar first: a data file left alone reads as partial, never as a capture whose description is wrong.
    const QFileInfoList ordered = files.sidecars + files.temps + files.data;
    const bool kept = std::any_of(ordered.cbegin(), ordered.cend(),
                                  [](const QFileInfo& file) { return !QFile::remove(file.filePath()); });
    return !kept && QDir(root).rmdir(id) ? QString() : QStringLiteral("failed");
}

qint64
file_size(const QString& path) {
    const QFileInfo info(path);
    return info.isFile() && !info.isSymLink() ? info.size() : -1;
}

} // namespace

QStringList
CaptureStore::captureRoots(const QStringList& recordingRoots, const char* folder) {
    QStringList roots;
    for (const QString& root : recordingRoots) {
        roots.append(QDir::cleanPath(QFileInfo(root).absolutePath() + QLatin1Char('/') + QLatin1String(folder)));
    }
    return roots;
}

CaptureStore::CaptureStore(const QStringList& recordingRoots, const QString& stateDir, QObject* parent)
    : QObject(parent), m_roots(captureRoots(recordingRoots)),
      m_listRoots(m_roots + captureRoots(recordingRoots, kLegacyFolder)), m_stateDir(stateDir),
      m_freeSpace(volume_free_bytes), m_identity(path_identity), m_wall([]() { return realtimeMSecsSinceEpoch(); }),
      m_mono([]() { return static_cast<qint64>(dsd_realtime_mono_ms()); }), m_worker(new QObject),
      m_latestListing(std::make_shared<std::atomic<quint64>>(0)) {
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread.setObjectName(QStringLiteral("capture-store"));
    m_thread.start();
    m_liveTimer.setInterval(kProgressIntervalMs);
    connect(&m_liveTimer, &QTimer::timeout, this, &CaptureStore::pollLive);
    startListing();
}

CaptureStore::~CaptureStore() {
    // A listing under way stops at its next pair (list_rows() checks the generation before each one), so the wait is
    // bounded by one pair's inspection: one sidecar of at most DSD_APP_IQ_CAPTURE_SIDECAR_MAX_BYTES and its replay
    // open. A queued one does not start.
    m_latestListing->store(++m_generation);
    if (m_onTeardown) {
        m_onTeardown();
    }
    m_thread.quit();
    m_thread.wait();
}

QVariantList
CaptureStore::captures() const {
    // One pass: ownership and the held folders are read once, and each row's protection comes from its own state.
    const bool busy = hostBusy();
    const bool known = ownershipKnown();
    const QString live = liveId();
    const QStringList held = heldIds();
    QVariantList rows;
    rows.reserve(m_rows.size());
    for (const QVariant& row : m_rows) {
        rows.append(overlaid(row.toMap(), busy, known, held, live));
    }
    return rows;
}

int
CaptureStore::captureCount() const {
    return static_cast<int>(m_rows.size());
}

bool
CaptureStore::listed() const {
    return m_listed;
}

qint64
CaptureStore::usedBytes() const {
    // The live data file as last measured, over its size at the last listing (the sidecar stays counted as listed).
    qint64 listedLive = 0;
    const QString live = liveId();
    for (const QVariant& row : m_rows) {
        if (!live.isEmpty() && row.toMap().value(QStringLiteral("id")).toString() == live) {
            listedLive = row.toMap().value(QStringLiteral("dataBytes")).toLongLong();
        }
    }
    return m_used + std::max<qint64>(0, m_liveBytes - listedLive);
}

qint64
CaptureStore::freeBytes() const {
    return m_free;
}

bool
CaptureStore::storageAway() const {
    return m_away;
}

QString
CaptureStore::rootPath() const {
    return m_root;
}

bool
CaptureStore::watching() const {
    return m_watching;
}

void
CaptureStore::setWatching(bool on) {
    if (m_watching == on) {
        return;
    }
    m_watching = on;
    if (on && !m_livePath.isEmpty()) {
        m_liveTimer.start();
        pollLive();
    } else {
        m_liveTimer.stop();
    }
    Q_EMIT watchingChanged();
}

QString
CaptureStore::livePath() const {
    return m_livePath;
}

void
CaptureStore::setLivePath(const QString& path) {
    if (m_livePath == path) {
        return;
    }
    // The capture that leaves (a restart inside the session, or the session's end) is measured once: at its limit,
    // that is why it holds no more, whether or not a screen was watching when it filled.
    measureEnded(m_livePath, liveLimitBytes());
    m_livePath = path;
    m_liveBytes = -1;
    m_liveSince = m_mono();
    m_liveGrewAt = 0;
    m_liveStalled = false;
    const auto attempt = m_attempts.find(liveId());
    if (attempt != m_attempts.end()) {
        attempt->recorded = true;
    }
    if (m_watching && !path.isEmpty()) {
        m_liveTimer.start();
        pollLive();
    } else {
        m_liveTimer.stop();
    }
    Q_EMIT liveChanged();
    // A capture began or ended: its row's state moves, and an ended one is final now or soon.
    refresh();
}

qint64
CaptureStore::liveBytes() const {
    return m_liveBytes;
}

qint64
CaptureStore::liveElapsedMs() const {
    if (m_livePath.isEmpty()) {
        return 0;
    }
    if (m_attempts.contains(liveId())) {
        return std::max<qint64>(0, m_mono() - m_liveSince);
    }
    // A capture this window did not start (the Activity was recreated): its writer's start is in a sidecar that is not
    // read while the session may write it, and the folder's time is only its reservation. Unknown, never a guess.
    return -1;
}

bool
CaptureStore::liveStalled() const {
    return m_liveStalled;
}

void
CaptureStore::setSnapshotLimitBytes(qint64 bytes) {
    if (m_snapshotLimit == bytes) {
        return;
    }
    m_snapshotLimit = bytes;
    Q_EMIT liveChanged();
}

qint64
CaptureStore::snapshotLimitBytes() const {
    return m_snapshotLimit;
}

qint64
CaptureStore::liveLimitBytes() const {
    // The decoder's own limit, as its options snapshot says, survives a recreated Activity; else the attempt's.
    return m_snapshotLimit > 0 ? m_snapshotLimit : static_cast<qint64>(m_attempts.value(liveId()).maxMb) * kBytesPerMib;
}

void
CaptureStore::refresh() {
    startListing();
}

void
CaptureStore::startListing() {
    const quint64 generation = ++m_generation;
    m_latestListing->store(generation);
    const std::shared_ptr<std::atomic<quint64>> latest = m_latestListing;
    const QPointer<CaptureStore> self(this);
    const QStringList roots = m_roots;
    const QStringList listRoots = m_listRoots;
    const QStringList held = heldIds();
    // Nothing is inspected before it is known which folder a session may write: the host's state, and while a session
    // runs, its options snapshot's capture path (a recreated window learns both after it starts).
    const bool inspect = ownershipKnown();
    const FreeSpace freeSpace = m_freeSpace;
    const BeforeInspect before = m_beforeInspect;
    const FileIdentity identity = m_identity;
    const std::function<void()> entry = m_beforeEntry;
    QMetaObject::invokeMethod(m_worker, [self, generation, latest, roots, listRoots, held, inspect, freeSpace, before,
                                         entry, identity]() {
        const StillCurrent fresh = [&latest, generation]() { return latest->load() == generation; };
        const StillCurrent current = [&latest, generation, &before]() {
            if (before) {
                before();
            }
            return latest->load() == generation;
        };
        if (latest->load() != generation) {
            return; // a later listing is queued behind this one: only that one scans
        }
        Listing listing;
        listing.inspected = inspect;
        listing.rows =
            list_rows(listRoots, held, inspect, fresh, current, entry, identity, &listing.used, &listing.highest);
        listing.root = writable_root(roots);
        listing.away = storage_away(roots);
        listing.free =
            listing.root.isEmpty()
                ? -1
                : freeSpace(QFileInfo::exists(listing.root) ? listing.root : QFileInfo(listing.root).absolutePath());
        QMetaObject::invokeMethod(self, [self, generation, listing]() {
            if (self) {
                self->takeListing(generation, listing);
            }
        });
    });
}

void
CaptureStore::takeListing(quint64 generation, const Listing& listing) {
    if (generation != m_generation) {
        return; // a later listing is on its way
    }
    m_highestSerial = std::max(m_highestSerial, listing.highest);
    m_serialsCounted = true;
    ++m_landed;
    if (!listing.inspected) {
        return; // serials only: the rows wait for the session's ownership
    }
    const QList<QPair<QString, QString>> changed = changed_rows(m_rows, listing.rows);
    m_rows = listing.rows;
    m_used = listing.used;
    m_free = listing.free;
    m_away = listing.away;
    m_root = listing.root;
    m_listed = true;
    Q_EMIT capturesChanged();
    Q_EMIT usageChanged();
    for (const QPair<QString, QString>& row : changed) {
        Q_EMIT rowChanged(row.first, row.second);
    }
}

QVariantMap
CaptureStore::reserve(int maxMb) {
    // No listing begun before this folder exists may inspect it: each checks the generation before a pair.
    m_latestListing->store(++m_generation);
    if (m_beforeMkdir) {
        m_beforeMkdir();
    }
    const QVariantMap result = reserve_capture(m_roots, m_stateDir, maxMb, m_highestSerial, m_serialsCounted, m_wall());
    if (result.value(QStringLiteral("ok")).toBool()) {
        m_highestSerial = std::max(m_highestSerial, result.value(QStringLiteral("serial")).toLongLong());
        m_attempts.insert(result.value(QStringLiteral("id")).toString(), Attempt{maxMb, false});
    }
    startListing(); // the one the invalidation replaced, with this folder held
    return result;
}

void
CaptureStore::markRecorded(const QString& id) {
    const auto attempt = m_attempts.find(id);
    if (attempt == m_attempts.end() || attempt->recorded) {
        return;
    }
    attempt->recorded = true;
    startListing();
}

void
CaptureStore::release(const QString& id) {
    if (m_attempts.remove(id) == 0) {
        return;
    }
    Q_EMIT liveChanged();
    startListing();
}

bool
CaptureStore::hostBusy() const {
    return !m_hostKnown || (m_hostState != DecoderHost::Idle && m_hostState != DecoderHost::Failed);
}

bool
CaptureStore::reservationPending(const QString& id) const {
    const auto attempt = m_attempts.constFind(id);
    return attempt != m_attempts.cend() && !attempt->recorded;
}

bool
CaptureStore::isProtected(const QString& id) const {
    // Read now, before any cached classification: the session's own capture, every reservation not yet let go, and
    // anything while it is not known which folder a session writes.
    if (!ownershipKnown() || heldIds().contains(id)) {
        return true;
    }
    // A finished capture is never written to again. Anything else may be the folder a session running now (or one
    // started before this window, which it cannot know about) writes into: kept while any session runs or starts.
    // One scan for one id; captures() takes each row's from its own state.
    for (const QVariant& row : m_rows) {
        const QVariantMap map = row.toMap();
        if (map.value(QStringLiteral("id")).toString() == id) {
            return map.value(QStringLiteral("state")).toString() != QLatin1String("complete") && hostBusy();
        }
    }
    return hostBusy();
}

int
CaptureStore::remove(const QString& id, const QString& root) {
    const int request = ++m_nextRequest;
    const QPointer<CaptureStore> self(this);
    if (isProtected(id) || transferring(root, id)) {
        // A capture being saved or shared is kept until that ends, complete or not.
        const QVariantMap refused = reserve_failure(reservationPending(id) ? QStringLiteral("starting")
                                                    : isProtected(id)      ? QStringLiteral("protected")
                                                                           : QStringLiteral("busy"));
        QMetaObject::invokeMethod(
            this,
            [self, request, refused]() {
                if (self) {
                    Q_EMIT self->removeFinished(request, refused);
                }
            },
            Qt::QueuedConnection);
        return request;
    }
    const QStringList roots = m_listRoots;
    // Marked now, on this thread: Save and Share refuse it until the worker has answered.
    m_deleting.insert(marker_key(root, id));
    QMetaObject::invokeMethod(m_worker, [self, request, roots, id, root]() {
        const QString error = remove_folder(roots, id, root);
        const QVariantMap result = error.isEmpty() ? QVariantMap{{QStringLiteral("ok"), true}} : reserve_failure(error);
        QMetaObject::invokeMethod(self, [self, request, result, id, root]() {
            if (self) {
                self->m_deleting.remove(marker_key(root, id));
                self->startListing();
                Q_EMIT self->removeFinished(request, result);
            }
        });
    });
    return request;
}

QString
CaptureStore::admit(const QString& path, int maxMb) const {
    const QFileInfo dir(QFileInfo(path).absolutePath());
    const QString root = dir.absolutePath();
    const bool known = m_roots.contains(QDir::cleanPath(root)) && m_attempts.contains(dir.fileName());
    if (!known || !dir.isDir() || !inside_root(dir, root) || !entries_of(dir.filePath()).isEmpty()) {
        return QStringLiteral("gone");
    }
    qint64 free = -1;
    qint64 need = 0;
    return space_error(m_freeSpace, dir.filePath(), maxMb, &free, &need);
}

void
CaptureStore::hostReport(bool known, int state) {
    const bool wasBusy = hostBusy();
    const bool wasKnown = ownershipKnown();
    m_hostKnown = known;
    m_hostState = state;
    if (wasBusy != hostBusy() || wasKnown != ownershipKnown()) {
        // What can be deleted moved; a session that ended has finalized what it wrote.
        startListing();
    }
}

void
CaptureStore::setFreeSpace(FreeSpace freeSpace) {
    m_freeSpace = std::move(freeSpace);
}

void
CaptureStore::setClocks(WallClock wall, MonoClock mono) {
    m_wall = std::move(wall);
    m_mono = std::move(mono);
}

int
CaptureStore::readFileId(const QString& path, FileId* out) {
    *out = FileId{};
    const QByteArray native = platform_path(path);
    if (dsd_path_file_identity(native.constData(), &out->file) != 0) {
        return -1;
    }
    CaptureFileIds ids;
    if (capture_file_ids(path, &ids) != 0) {
        return -1;
    }
    out->device = ids.device;
    out->inode = ids.inode;
    return 0;
}

void
CaptureStore::setFileIdentity(FileIdentity identity) {
    m_identity = std::move(identity);
}

QVariantMap
CaptureStore::listedRow(const QString& root, const QString& id) const {
    for (const QVariant& value : m_rows) {
        const QVariantMap row = value.toMap();
        if (row.value(QStringLiteral("id")).toString() == id && row.value(QStringLiteral("root")).toString() == root) {
            return row;
        }
    }
    return {};
}

bool
CaptureStore::transferring(const QString& root, const QString& id) const {
    return std::any_of(m_transfers.cbegin(), m_transfers.cend(), [&root, &id](const Held& held) {
        return held.id == id && (root.isEmpty() || held.root == root);
    });
}

bool
CaptureStore::deleting(const QString& root, const QString& id) const {
    return m_deleting.contains(marker_key(root, id)) || m_deleting.contains(marker_key(QString(), id));
}

QVariantMap
CaptureStore::selectForTransfer(const QString& root, const QString& id, bool zip) {
    const QVariantMap row = listedRow(root, id);
    if (row.isEmpty()) {
        return reserve_failure(QStringLiteral("missing"));
    }
    if (deleting(root, id)) {
        return reserve_failure(QStringLiteral("deleting"));
    }
    // That row's own protection (never another root's row of the same name), then its state as the list shows it: a
    // complete pair that is not the live capture nor an attempt of this window.
    if (rowProtected(row)) {
        return reserve_failure(QStringLiteral("protected"));
    }
    const QVariantMap shown = overlaid(row, hostBusy(), ownershipKnown(), heldIds(), liveId());
    if (shown.value(QStringLiteral("state")).toString() != QLatin1String("complete")) {
        return reserve_failure(QStringLiteral("state"));
    }
    const QStringList paths = row.value(QStringLiteral("pairPaths")).toStringList();
    const QList<FileId> asListed = identities_of(row.value(QStringLiteral("pairFiles")).toList());
    QList<FileId> now;
    if (paths.size() != 2 || asListed.size() != 2 || !read_pair(m_identity, paths, &now) || !same_pair(asListed, now)) {
        refresh(); // what the list shows is not what is there now
        return reserve_failure(QStringLiteral("changed"));
    }
    const QStringList names{QFileInfo(paths.at(0)).fileName(), QFileInfo(paths.at(1)).fileName()};
    const QList<qint64> sizes{now.at(0).file.size, now.at(1).file.size};
    const qint64 zipBytes = capture_zip_bytes(names, sizes);
    if (zip && !capture_zip_fits(names, sizes)) {
        QVariantMap refused = reserve_failure(QStringLiteral("tooLarge"));
        refused.insert(QStringLiteral("zipBytes"), zipBytes);
        return refused;
    }
    const int selection = ++m_nextRequest;
    m_transfers.insert(selection, Held{root, id, paths, now});
    Q_EMIT capturesChanged();
    return {{QStringLiteral("selection"), selection},
            {QStringLiteral("id"), id},
            {QStringLiteral("root"), root},
            {QStringLiteral("paths"), paths},
            {QStringLiteral("names"), names},
            {QStringLiteral("sizes"), QVariantList{sizes.at(0), sizes.at(1)}},
            {QStringLiteral("bytes"), sizes.at(0) + sizes.at(1)},
            {QStringLiteral("zipBytes"), zipBytes}};
}

void
CaptureStore::releaseTransfer(int selection) {
    if (m_transfers.remove(selection) > 0) {
        Q_EMIT capturesChanged();
    }
}

bool
CaptureStore::rowProtected(const QVariantMap& row) const {
    const QString id = row.value(QStringLiteral("id")).toString();
    const QString state = row.value(QStringLiteral("state")).toString();
    // isProtected()'s rules, read off this row: ownership unknown, a folder a reservation or the session holds, one not
    // inspected while held, or one that is not complete while a session runs.
    return !ownershipKnown() || heldIds().contains(id) || state == QLatin1String("held")
           || (state != QLatin1String("complete") && hostBusy());
}

void
CaptureStore::transferEnded(int selection, int result) {
    releaseTransfer(selection);
    // Incomplete too: the provider kept the failed file, and a file gone or changed may be why the save failed.
    if (result == DecoderHost::TransferMissing || result == DecoderHost::TransferChanged
        || result == DecoderHost::TransferIncomplete) {
        refresh();
    } else if (result == DecoderHost::TransferDone) {
        sampleFree(); // a ZIP saved on this volume took its space: the figure shown moves, with no listing
    }
}

void
CaptureStore::sampleFree() {
    const QPointer<CaptureStore> self(this);
    const FreeSpace freeSpace = m_freeSpace;
    const QString root = m_root;
    QMetaObject::invokeMethod(m_worker, [self, root, freeSpace]() {
        const qint64 free =
            root.isEmpty() ? -1 : freeSpace(QFileInfo::exists(root) ? root : QFileInfo(root).absolutePath());
        QMetaObject::invokeMethod(self, [self, root, free]() {
            // A listing that moved to another root since gave its own figure.
            if (self && self->m_root == root) {
                self->m_free = free;
                Q_EMIT self->usageChanged();
            }
        });
    });
}

bool
CaptureStore::transferFiles(int selection, DecoderHost::CaptureTransferFiles* out) const {
    const auto it = m_transfers.constFind(selection);
    if (it == m_transfers.cend() || it->paths.size() != 2 || it->files.size() != 2) {
        return false;
    }
    *out = DecoderHost::CaptureTransferFiles{};
    out->paths = it->paths;
    for (qsizetype i = 0; i < it->paths.size(); ++i) {
        out->names.append(QFileInfo(it->paths.at(i)).fileName());
        out->expected.append(it->files.at(i).file);
        out->fileIds.append(it->files.at(i).device);
        out->fileIds.append(it->files.at(i).inode);
    }
    return true;
}

bool
CaptureStore::transferHeld(int selection, const QStringList& paths) const {
    const auto it = m_transfers.constFind(selection);
    return it != m_transfers.cend() && !paths.isEmpty() && it->paths == paths;
}

void
CaptureStore::pollLive() {
    const QString path = m_livePath;
    if (path.isEmpty()) {
        return;
    }
    const QPointer<CaptureStore> self(this);
    const FreeSpace freeSpace = m_freeSpace;
    // Where the next capture goes, as the last listing found it: its free space falls as the capture grows (the same
    // volume, as a rule), so it is sampled with the size.
    const QString root = m_root;
    QMetaObject::invokeMethod(m_worker, [self, path, root, freeSpace]() {
        const qint64 size = file_size(path);
        const qint64 free =
            root.isEmpty() ? -1 : freeSpace(QFileInfo::exists(root) ? root : QFileInfo(root).absolutePath());
        QMetaObject::invokeMethod(self, [self, path, size, free]() {
            if (self && self->m_livePath == path) {
                self->takeLiveSize(size, free);
            }
        });
    });
}

void
CaptureStore::takeLiveSize(qint64 size, qint64 free) {
    m_free = free; // an unreadable figure (-1) is shown as unknown, never as the last one read
    const qint64 now = m_mono();
    // An unreadable size is unknown: no measure, and the stall window starts again from the next one read.
    if (size < 0 || size != m_liveBytes || m_liveGrewAt == 0) {
        m_liveGrewAt = now;
    }
    m_liveBytes = size;
    // The writer can stop (a full disk, a failed write) with no word from the decoder: a file that has not grown for
    // kStallMs while it should is said to be saving nothing. At the limit it stops on purpose.
    const qint64 limit = liveLimitBytes();
    m_liveStalled = size >= 0 && now - m_liveGrewAt >= kStallMs && !(limit > 0 && size >= limit);
    // Kept against the capture: a later restart clears the live path, and the folder is not read until it settles.
    if (limit > 0 && size >= limit && !liveId().isEmpty() && !m_limitsReached.contains(liveId())) {
        m_limitsReached.insert(liveId());
        Q_EMIT capturesChanged();
    }
    Q_EMIT liveChanged();
    Q_EMIT usageChanged();
}

QString
CaptureStore::folderIdOf(const QString& path) const {
    if (path.isEmpty()) {
        return {};
    }
    const QFileInfo dir(QFileInfo(path).absolutePath());
    return m_listRoots.contains(QDir::cleanPath(dir.absolutePath())) ? dir.fileName() : QString();
}

QString
CaptureStore::liveId() const {
    return folderIdOf(m_livePath);
}

QStringList
CaptureStore::heldIds() const {
    QStringList held = m_attempts.keys();
    const QString session = folderIdOf(m_sessionCapturePath);
    if (!session.isEmpty() && !held.contains(session)) {
        held.append(session);
    }
    return held;
}

bool
CaptureStore::ownershipKnown() const {
    return m_hostKnown && (!hostBusy() || m_snapshotKnown);
}

bool
CaptureStore::snapshotKnown() const {
    return m_snapshotKnown;
}

void
CaptureStore::setSnapshotKnown(bool known) {
    if (m_snapshotKnown == known) {
        return;
    }
    m_snapshotKnown = known;
    Q_EMIT liveChanged();
    startListing();
}

void
CaptureStore::noteEndReason(const QString& path, const QString& reason) {
    const QString id = folderIdOf(path);
    // An empty reason marks an early end with no word from the decoder (its notice expired): it never replaces one.
    if (id.isEmpty() || (m_endNotices.contains(id) && (reason.isEmpty() || m_endNotices.value(id) == reason))) {
        return;
    }
    m_endNotices.insert(id, reason);
    Q_EMIT capturesChanged();
}

void
CaptureStore::setReserveHooks(std::function<void()> beforeMkdir, std::function<void()> onTeardown) {
    m_beforeMkdir = std::move(beforeMkdir);
    m_onTeardown = std::move(onTeardown);
}

void
CaptureStore::measureEnded(const QString& path, qint64 limit) {
    const QString id = folderIdOf(path);
    if (id.isEmpty() || limit <= 0 || m_limitsReached.contains(id)) {
        return;
    }
    const QPointer<CaptureStore> self(this);
    QMetaObject::invokeMethod(m_worker, [self, path, id, limit]() {
        // The writer stops at its limit truncated to whole samples; a limit is whole MiB, a multiple of every sample
        // size, so a capture that filled holds exactly its limit.
        const bool full = file_size(path) >= limit;
        QMetaObject::invokeMethod(self, [self, id, full]() {
            if (self && full && !self->m_limitsReached.contains(id)) {
                self->m_limitsReached.insert(id);
                Q_EMIT self->capturesChanged();
                Q_EMIT self->liveChanged();
            }
        });
    });
}

bool
CaptureStore::limitReachedFor(const QString& path) const {
    return m_limitsReached.contains(folderIdOf(path));
}

void
CaptureStore::setBeforeEntry(std::function<void()> before) {
    m_beforeEntry = std::move(before);
}

quint64
CaptureStore::listingGeneration() const {
    return m_latestListing->load();
}

void
CaptureStore::setBeforeInspect(BeforeInspect before) {
    m_beforeInspect = std::move(before);
}

quint64
CaptureStore::listingsLanded() const {
    return m_landed;
}

QString
CaptureStore::sessionCapturePath() const {
    return m_sessionCapturePath;
}

void
CaptureStore::setSessionCapturePath(const QString& path) {
    if (m_sessionCapturePath == path) {
        return;
    }
    m_sessionCapturePath = path;
    Q_EMIT liveChanged();
    // Named: listed uninspected from now; let go (the session settled): inspected again.
    startListing();
}

bool
CaptureStore::liveLimitReached() const {
    const qint64 limit = liveLimitBytes();
    return !m_livePath.isEmpty() && limit > 0 && m_liveBytes >= limit;
}

QVariantMap
CaptureStore::overlaid(const QVariantMap& row, bool busy, bool known, const QStringList& heldNow,
                       const QString& live) const {
    QVariantMap shown = row;
    const QString id = row.value(QStringLiteral("id")).toString();
    const bool complete = row.value(QStringLiteral("state")).toString() == QLatin1String("complete");
    const bool held = row.value(QStringLiteral("state")).toString() == QLatin1String("held");
    shown.insert(QStringLiteral("protected"), !known || held || heldNow.contains(id) || (!complete && busy));
    shown.insert(QStringLiteral("transferring"), transferring(row.value(QStringLiteral("root")).toString(), id));
    if (m_limitsReached.contains(id)) {
        shown.insert(QStringLiteral("limitReached"), true);
    }
    const auto ended = m_endNotices.constFind(id);
    if (ended != m_endNotices.cend()) {
        shown.insert(QStringLiteral("endedEarly"), true);
        shown.insert(QStringLiteral("endNotice"), ended.value());
    }
    if (!live.isEmpty() && id == live) {
        shown.insert(QStringLiteral("state"), QStringLiteral("recording"));
        shown.insert(QStringLiteral("bytes"), std::max(row.value(QStringLiteral("bytes")).toLongLong(), m_liveBytes));
    } else if (held) {
        // Not inspected while its session may write it: reserved and not recording yet, or ended inside its session
        // (the snapshot names it, off), finished once the session stops.
        shown.insert(QStringLiteral("state"),
                     reservationPending(id) ? QStringLiteral("pending") : QStringLiteral("ended"));
    }
    return shown;
}

} // namespace dsd_qt
