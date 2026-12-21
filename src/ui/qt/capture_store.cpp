// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "capture_store.h"

#include <QByteArray>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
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
#include <cstdio>
#include <dsd-neo/app_control/iq_capture_check.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <numeric>
#include <qflags.h>
#include <type_traits>
#include <utility>
#include "decoder_host.h"
#include "platform_path.h"
#include "realtime_clock.h"

namespace dsd_qt {

namespace {

constexpr int kMaxReserveTries = 64;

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
sidecar_pattern() {
    static const QRegularExpression pattern(QStringLiteral("^dsdneo_\\d{8}_\\d{6}Z\\.iq\\.json$"));
    return pattern;
}

qint64
volume_free_bytes(const QString& folder) {
    return static_cast<qint64>(dsd_path_free_bytes(platform_path(folder).constData()));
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
        if (!data && !sidecar) {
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
        const QRegularExpressionMatch match = folder_pattern().match(folderName);
        at = QDateTime::fromString(match.captured(1) + match.captured(2), QStringLiteral("yyyyMMddHHmmss"));
        at.setTimeZone(QTimeZone::UTC);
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

/* What a folder holding @p files is before its sidecar is read, or "" for an exact pair to inspect. */
QString
files_state(const FolderFiles& files) {
    const bool pair = files.data.size() == 1 && files.sidecars.size() == 1;
    const bool siblings =
        pair && files.sidecars.first().fileName() == files.data.first().fileName() + QStringLiteral(".json");
    if (files.unsafe || files.data.size() > 1 || files.sidecars.size() > 1 || (pair && !siblings)) {
        return QStringLiteral("malformed");
    }
    if (pair) {
        return {};
    }
    // One file or none: nothing was written (no files, or an empty data file alone), else a file is missing.
    const bool nothing = files.sidecars.isEmpty() && (files.data.isEmpty() || files.data.first().size() == 0);
    return nothing ? QStringLiteral("notStarted") : QStringLiteral("partial");
}

/* The row for capture folder @p folder of @p root. */
QVariantMap
folder_row(const QString& root, const QFileInfo& folder) {
    const FolderFiles files = folder_files(folder.filePath());
    const QFileInfoList all = files.data + files.sidecars;
    const qint64 bytes = std::accumulate(all.cbegin(), all.cend(), qint64{0},
                                         [](qint64 sum, const QFileInfo& file) { return sum + file.size(); });
    QVariantMap row{
        {QStringLiteral("id"), folder.fileName()}, {QStringLiteral("root"), root},
        {QStringLiteral("bytes"), bytes},          {QStringLiteral("startedMs"), started_ms("", folder.fileName())},
        {QStringLiteral("centerHz"), qint64{0}},   {QStringLiteral("durationMs"), qint64{0}},
        {QStringLiteral("other"), files.foreign}};
    const QString state = files_state(files);
    if (state.isEmpty()) {
        fill_inspected(row, files.data.first(), files.sidecars.first());
    } else {
        row.insert(QStringLiteral("state"), state);
    }
    return row;
}

/* Every capture folder in @p roots, newest first. */
QVariantList
list_rows(const QStringList& roots, qint64* used) {
    QVariantList rows;
    *used = 0;
    for (const QString& root : roots) {
        for (const QFileInfo& entry : QDir(root).entryInfoList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
            if (!folder_pattern().match(entry.fileName()).hasMatch() || !inside_root(entry, root)) {
                continue;
            }
            const QVariantMap row = folder_row(root, entry);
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

/* The highest folder serial any root holds, -1 for none. */
qint64
highest_serial(const QStringList& roots) {
    qint64 highest = -1;
    for (const QString& root : roots) {
        for (const QString& name : QDir(root).entryList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
            const QRegularExpressionMatch match = folder_pattern().match(name);
            if (match.hasMatch()) {
                highest = std::max(highest, match.captured(3).toLongLong());
            }
        }
    }
    return highest;
}

/* The next serial the counter holds: 0 when there is no counter yet, -1 when one is there but cannot be read (a serial
   handed out before would be given again). */
qint64
read_counter(const QString& stateDir) {
    const QString path = counter_path(stateDir);
    const QByteArray native = platform_path(path);
    if (dsd_path_exists_nofollow(native.constData()) == 0) {
        return 0;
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
    static const QRegularExpression shape(QStringLiteral("^\\d{1,18}$"));
    return closed && ok && value >= 0 && shape.match(digits).hasMatch() ? value : -1;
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
   even when the folder of a lower one was deleted since. */
QVariantMap
make_folder(const QString& root, const QString& stateDir, const QStringList& roots, qint64 nowMs) {
    const QDateTime at = QDateTime::fromMSecsSinceEpoch(nowMs, QTimeZone::UTC);
    const QString stamp = at.toString(QStringLiteral("yyyyMMdd-HHmmss"));
    const qint64 counted = read_counter(stateDir);
    if (counted < 0) {
        return reserve_failure(QStringLiteral("counter"));
    }
    qint64 serial = std::max(counted, highest_serial(roots) + 1);
    for (int tries = 0; tries < kMaxReserveTries; ++tries, ++serial) {
        const QString id = stamp + QStringLiteral("Z-") + QString::number(serial);
        if (!write_counter(stateDir, serial + 1)) {
            return reserve_failure(QStringLiteral("storage"));
        }
        if (QDir(root).mkdir(id)) {
            const QString dir = QDir(root).filePath(id);
            const QString data = QStringLiteral("dsdneo_%1Z.iq").arg(at.toString(QStringLiteral("yyyyMMdd_HHmmss")));
            return {{QStringLiteral("ok"), true},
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
reserve_capture(const QStringList& roots, const QString& stateDir, int maxMb, qint64 nowMs,
                const CaptureStore::FreeSpace& freeSpace) {
    const QString root = writable_root(roots);
    if (root.isEmpty() || maxMb <= 0 || !QDir().mkpath(root)) {
        return reserve_failure(QStringLiteral("storage"));
    }
    qint64 free = -1;
    qint64 need = 0;
    const QString refused = space_error(freeSpace, root, maxMb, &free, &need);
    if (!refused.isEmpty()) {
        QVariantMap result = reserve_failure(refused);
        result.insert(QStringLiteral("freeBytes"), free);
        result.insert(QStringLiteral("neededBytes"), need);
        return result;
    }
    QVariantMap result = make_folder(root, stateDir, roots, nowMs);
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
remove_folder(const QStringList& roots, const QString& id) {
    bool twice = false;
    const QString root = root_of(roots, id, &twice);
    if (root.isEmpty() || !folder_pattern().match(id).hasMatch()) {
        return QStringLiteral("missing");
    }
    if (twice) {
        return QStringLiteral("ambiguous");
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
    const QFileInfoList ordered = files.sidecars + files.data;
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
CaptureStore::captureRoots(const QStringList& recordingRoots) {
    QStringList roots;
    for (const QString& root : recordingRoots) {
        roots.append(QDir::cleanPath(QFileInfo(root).absolutePath() + QLatin1Char('/') + QLatin1String(kFolder)));
    }
    return roots;
}

CaptureStore::CaptureStore(const QStringList& recordingRoots, const QString& stateDir, QObject* parent)
    : QObject(parent), m_roots(captureRoots(recordingRoots)), m_stateDir(stateDir), m_freeSpace(volume_free_bytes),
      m_wall([]() { return realtimeMSecsSinceEpoch(); }),
      m_mono([]() { return static_cast<qint64>(dsd_realtime_mono_ms()); }), m_worker(new QObject) {
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread.setObjectName(QStringLiteral("capture-store"));
    m_thread.start();
    m_liveTimer.setInterval(kProgressIntervalMs);
    connect(&m_liveTimer, &QTimer::timeout, this, &CaptureStore::pollLive);
    startListing();
}

CaptureStore::~CaptureStore() {
    m_thread.quit();
    m_thread.wait();
}

QVariantList
CaptureStore::captures() const {
    // One pass: each row's protection comes from its own state, never another scan of the listing.
    const bool busy = hostBusy();
    const QString live = liveId();
    QVariantList rows;
    rows.reserve(m_rows.size());
    for (const QVariant& row : m_rows) {
        rows.append(overlaid(row.toMap(), busy, live));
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
    // The live file as last measured, over its size at the last listing.
    qint64 listedLive = 0;
    const QString live = liveId();
    for (const QVariant& row : m_rows) {
        if (!live.isEmpty() && row.toMap().value(QStringLiteral("id")).toString() == live) {
            listedLive = row.toMap().value(QStringLiteral("bytes")).toLongLong();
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
    // A capture this window did not start (the Activity was recreated): from the start its sidecar records.
    for (const QVariant& row : m_rows) {
        const QVariantMap map = row.toMap();
        const qint64 started = map.value(QStringLiteral("startedMs")).toLongLong();
        if (map.value(QStringLiteral("id")).toString() == liveId() && started > 0) {
            return std::max<qint64>(0, m_wall() - started);
        }
    }
    return std::max<qint64>(0, m_mono() - m_liveSince);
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
    const QPointer<CaptureStore> self(this);
    const QStringList roots = m_roots;
    const FreeSpace freeSpace = m_freeSpace;
    QMetaObject::invokeMethod(m_worker, [self, generation, roots, freeSpace]() {
        Listing listing;
        listing.rows = list_rows(roots, &listing.used);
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
    m_rows = listing.rows;
    m_used = listing.used;
    m_free = listing.free;
    m_away = listing.away;
    m_root = listing.root;
    m_listed = true;
    Q_EMIT capturesChanged();
    Q_EMIT usageChanged();
}

int
CaptureStore::reserve(int maxMb) {
    const int id = ++m_nextRequest;
    const QPointer<CaptureStore> self(this);
    const QStringList roots = m_roots;
    const QString stateDir = m_stateDir;
    const FreeSpace freeSpace = m_freeSpace;
    const qint64 now = m_wall();
    QMetaObject::invokeMethod(m_worker, [self, id, roots, stateDir, maxMb, now, freeSpace]() {
        const QVariantMap result = reserve_capture(roots, stateDir, maxMb, now, freeSpace);
        QMetaObject::invokeMethod(self, [self, id, result]() {
            if (self) {
                self->takeReservation(id, result);
            }
        });
    });
    return id;
}

void
CaptureStore::takeReservation(int id, const QVariantMap& result) {
    if (result.value(QStringLiteral("ok")).toBool()) {
        m_attempts.insert(result.value(QStringLiteral("id")).toString(),
                          Attempt{result.value(QStringLiteral("maxMb")).toInt(), false});
        startListing();
    }
    Q_EMIT reserveFinished(id, result);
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
    // A folder reserved for a start that has not recorded yet (a USB permission prompt can hold it, with no session
    // at all) is the start's until it records or lets the folder go (release()).
    if (reservationPending(id)) {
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
CaptureStore::remove(const QString& id) {
    const int request = ++m_nextRequest;
    const QPointer<CaptureStore> self(this);
    if (isProtected(id)) {
        const QVariantMap refused = reserve_failure(QStringLiteral("protected"));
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
    const QStringList roots = m_roots;
    QMetaObject::invokeMethod(m_worker, [self, request, roots, id]() {
        const QString error = remove_folder(roots, id);
        const QVariantMap result = error.isEmpty() ? QVariantMap{{QStringLiteral("ok"), true}} : reserve_failure(error);
        QMetaObject::invokeMethod(self, [self, request, result]() {
            if (self) {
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
    m_hostKnown = known;
    m_hostState = state;
    if (wasBusy != hostBusy()) {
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
    if (free >= 0) {
        m_free = free;
    }
    const qint64 now = m_mono();
    if (size != m_liveBytes || m_liveGrewAt == 0) {
        m_liveGrewAt = now;
    }
    m_liveBytes = size;
    // The writer can stop (a full disk, a failed write) with no word from the decoder: a file that has not grown for
    // kStallMs while it should is said to be saving nothing. At the limit it stops on purpose.
    const qint64 limit = liveLimitBytes();
    m_liveStalled = now - m_liveGrewAt >= kStallMs && !(limit > 0 && size >= limit);
    Q_EMIT liveChanged();
    Q_EMIT usageChanged();
}

QString
CaptureStore::liveId() const {
    if (m_livePath.isEmpty()) {
        return {};
    }
    const QFileInfo dir(QFileInfo(m_livePath).absolutePath());
    return m_roots.contains(QDir::cleanPath(dir.absolutePath())) ? dir.fileName() : QString();
}

QVariantMap
CaptureStore::overlaid(const QVariantMap& row, bool busy, const QString& live) const {
    QVariantMap shown = row;
    const QString id = row.value(QStringLiteral("id")).toString();
    const bool complete = row.value(QStringLiteral("state")).toString() == QLatin1String("complete");
    shown.insert(QStringLiteral("protected"), (!complete && busy) || reservationPending(id));
    if (!live.isEmpty() && id == live) {
        shown.insert(QStringLiteral("state"), QStringLiteral("recording"));
        shown.insert(QStringLiteral("bytes"), std::max(row.value(QStringLiteral("bytes")).toLongLong(), m_liveBytes));
    } else if (m_attempts.contains(id) && !complete) {
        // An attempt of this window: not recording yet, or ended inside its session and finished once it stops. One
        // its session already finalized (an in-session restart closes it) reads as what it is: complete.
        shown.insert(QStringLiteral("state"),
                     m_attempts.value(id).recorded ? QStringLiteral("ended") : QStringLiteral("pending"));
    }
    return shown;
}

} // namespace dsd_qt
