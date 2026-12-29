// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Issue #940: the I/Q capture store. Folders reserved exclusively under a never-reused serial, the start-space check,
 * every listing state, protection (anything but a complete capture while a session runs), Delete, and the live progress
 * read. */

#include <QByteArray>
#include <QByteArrayView>
#include <QChar>
#include <QCoreApplication>
#include <QDate>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QRegularExpression>
#include <QSemaphore>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QTimeZone>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/iq_capture_check.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/platform/file_compat.h>
#include <functional>
#include <memory>
#include <qeventloop.h>
#include <qtenvironmentvariables.h>
#include <utility>
#include "capture_store.h"
#include "capture_zip.h"
#include "decoder_host.h"
#include "qt_fs_fixtures.h"
#include "qt_test_paths.h"

using dsd_qt::CaptureStore;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/* A precondition no case may run past: a removal or write aimed at an empty or unexpected path could reach the build or
   source tree, so the run stops at once. */
void
require(bool ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FATAL: %s\n", what);
        std::abort();
    }
}

/* Remove the folder at @p path only when it is a nonempty path strictly under the fixture's temporary root @p tmp. */
void
remove_tree_under(const QTemporaryDir& tmp, const QString& path) {
    const QString root = QDir::cleanPath(tmp.path());
    const QString target = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    require(tmp.isValid() && !path.isEmpty() && target.startsWith(root + QLatin1Char('/')),
            "a cleanup target under the fixture's temporary root");
    QDir(target).removeRecursively();
}

bool
wait_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 5000) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(1);
    }
    return true;
}

/* 2026-12-20 10:15:00 UTC. */
constexpr qint64 kNowMs = 1797761700000LL;

/* One store over two recording roots in a temporary folder (shared storage, then the app's own), with fake clocks and
 * free space. */
struct Rig {
    QTemporaryDir tmp;
    QString external;
    QString internal;
    QString state;
    // Read by the store's worker as the test thread sets it.
    std::atomic<qint64> free{8LL * 1024 * 1024 * 1024};
    std::atomic<qint64> mono{1000};
    std::atomic<qint64> wall{kNowMs};
    std::unique_ptr<CaptureStore> store;
    QMap<int, QVariantMap> removed;

    Rig() {
        require(tmp.isValid(), "the fixture's temporary folder");
        external = tmp.filePath(QStringLiteral("ext/files/Call recordings"));
        internal = tmp.filePath(QStringLiteral("int/files/Call recordings"));
        state = tmp.filePath(QStringLiteral("state"));
        QDir().mkpath(tmp.filePath(QStringLiteral("ext/files")));
        QDir().mkpath(tmp.filePath(QStringLiteral("int/files")));
        open();
    }

    void
    open() {
        store.reset();
        store = std::make_unique<CaptureStore>(QStringList{external, internal}, state);
        store->setFreeSpace([this](const QString&) { return free.load(); });
        store->setClocks([this]() { return wall.load(); }, [this]() { return mono.load(); });
        store->hostReport(true, 0);    // idle, unless a case says otherwise
        store->setSnapshotKnown(true); // the session's snapshot read, for a case that reports one running
        QObject::connect(store.get(), &CaptureStore::removeFinished,
                         [this](int id, const QVariantMap& result) { removed.insert(id, result); });
        expect("the store lists at start", wait_until([this]() { return store->listed(); }));
    }

    QString
    root(bool shared = true) const {
        return QFileInfo(shared ? external : internal).absolutePath() + QStringLiteral("/IQ-captures");
    }

    QVariantMap
    reserve(int maxMb = 1024) {
        return store->reserve(maxMb); // at once, on this thread
    }

    QVariantMap
    remove(const QString& id, QString root = QString()) {
        // The row's own root, as the screen passes it; the shared root for a folder not listed.
        for (const QVariant& entry : store->captures()) {
            if (root.isEmpty() && entry.toMap().value(QStringLiteral("id")).toString() == id) {
                root = entry.toMap().value(QStringLiteral("root")).toString();
            }
        }
        const int request = store->remove(id, root.isEmpty() ? this->root() : root);
        const bool deleting = store->deleting(); // what a closing app goes by
        expect("a delete is answered later", !removed.contains(request));
        expect("a delete is answered", wait_until([this, request]() { return removed.contains(request); }));
        expect("one that was done was under way until then",
               (deleting || !removed.value(request).value(QStringLiteral("ok")).toBool()) && !store->deleting());
        return removed.value(request);
    }

    QVariantMap
    row(const QString& id) {
        relist();
        for (const QVariant& entry : store->captures()) {
            if (entry.toMap().value(QStringLiteral("id")).toString() == id) {
                return entry.toMap();
            }
        }
        return {};
    }

    void
    relist() {
        int changes = 0;
        const auto connection =
            QObject::connect(store.get(), &CaptureStore::capturesChanged, [&changes]() { ++changes; });
        store->refresh();
        expect("a listing lands", wait_until([&changes]() { return changes > 0; }));
        QObject::disconnect(connection);
    }

    /* Take a folder away, as storage that goes. First a listing lands, so that none reads the folder meanwhile: Windows
       deletes nothing that is open. */
    void
    takeAway(const QString& path) {
        relist();
        remove_tree_under(tmp, path);
        expect("the folder went", !QFileInfo::exists(path));
    }
};

void
write_file(const QString& path, const QByteArray& bytes) {
    FILE* fp = dsd_fopen_private(QFile::encodeName(path).constData(), "wb");
    expect("a fixture file opens", fp != nullptr);
    if (fp == nullptr) {
        return;
    }
    const size_t wrote = bytes.isEmpty() ? 0U : fwrite(bytes.constData(), 1U, static_cast<size_t>(bytes.size()), fp);
    expect("a fixture file is written", fclose(fp) == 0 && wrote == static_cast<size_t>(bytes.size()));
}

/* Append @p bytes to @p path through the private regular-file open, every byte written and the file closed. */
void
append_file(const QString& path, const QByteArray& bytes) {
    FILE* fp = dsd_fopen_append_existing_regular(QFile::encodeName(path).constData());
    expect("a fixture file opens to append", fp != nullptr);
    if (fp == nullptr) {
        return;
    }
    const size_t wrote = fwrite(bytes.constData(), 1U, static_cast<size_t>(bytes.size()), fp);
    expect("a fixture file is appended", fclose(fp) == 0 && wrote == static_cast<size_t>(bytes.size()));
}

/* Rewrite the capture start the sidecar at @p path records to @p utc. */
void
set_started(const QString& path, const char* utc) {
    QFile file(path);
    expect("a sidecar to restamp opens", file.open(QIODevice::ReadOnly));
    QByteArray text = file.readAll();
    file.close();
    const QRegularExpression stamp(QStringLiteral("\"capture_started_utc\": \"[^\"]*\""));
    QString json = QString::fromUtf8(text);
    expect("it records a start", json.contains(stamp));
    json.replace(stamp, QStringLiteral("\"capture_started_utc\": \"%1\"").arg(QLatin1String(utc)));
    write_file(path, json.toUtf8());
}

/* Write a capture into reserved folder @p reservation with the real writer: @p bytes cu8 bytes, finalized unless
   @p finalize is false (then the writer's opening sidecar stays, saying 0 bytes). */
void
write_capture(const QVariantMap& reservation, size_t bytes, bool finalize = true) {
    require(reservation.value(QStringLiteral("ok")).toBool()
                && !reservation.value(QStringLiteral("path")).toString().isEmpty(),
            "a capture is written only into a folder that was reserved");
    const QByteArray data = reservation.value(QStringLiteral("path")).toString().toUtf8();
    const QByteArray meta = data + ".json";
    dsd_iq_capture_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    DSD_SNPRINTF(cfg.data_path, sizeof cfg.data_path, "%s", data.constData());
    DSD_SNPRINTF(cfg.metadata_path, sizeof cfg.metadata_path, "%s", meta.constData());
    cfg.format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg.capture_stage, sizeof cfg.capture_stage, "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = 1000U;
    cfg.center_frequency_hz = 460125000ULL;
    cfg.capture_center_frequency_hz = 460125000ULL;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 1U;
    cfg.post_downsample = 1U;
    cfg.demod_rate_hz = 1000U;
    cfg.combine_rotate_enabled = 1;
    cfg.muted_bytes_excluded = 1;
    cfg.queue_block_bytes = 4096U;
    cfg.queue_block_count = 4U;
    DSD_SNPRINTF(cfg.source_backend, sizeof cfg.source_backend, "%s", "rtl");
    DSD_SNPRINTF(cfg.source_args, sizeof cfg.source_args, "%s", "index=0");
    dsd_iq_capture_writer* writer = nullptr;
    char err[256] = {0};
    expect("the writer opens", dsd_iq_capture_open(&cfg, &writer, err, sizeof err) == DSD_IQ_OK);
    if (writer == nullptr) {
        return;
    }
    // The sidecar the writer opens with, before any sample: what a session killed mid-capture leaves.
    QFile opening(QString::fromUtf8(meta));
    const QByteArray provisional = opening.open(QIODevice::ReadOnly) ? opening.readAll() : QByteArray();
    opening.close();
    QByteArray samples(static_cast<int>(bytes), '\x80');
    expect("samples taken", dsd_iq_capture_submit(writer, samples.constData(), bytes) == DSD_IQ_OK);
    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof stats);
    dsd_iq_capture_close(writer, &stats);
    if (!finalize) {
        expect("the opening sidecar says 0 bytes", provisional.contains("\"data_bytes\": 0"));
        write_file(QString::fromUtf8(meta), provisional);
    }
}

QString
state_of(Rig& rig, const QString& id) {
    return rig.row(id).value(QStringLiteral("state")).toString();
}

/* A reservation makes its own folder in shared storage, named by the UTC time and a serial, with the data file the
   argv names; each later one gets the next serial, even after a delete or with the counter lost. */
void
test_reserve_names_and_serials() {
    Rig rig;
    const QVariantMap first = rig.reserve();
    expect("reserved", first.value(QStringLiteral("ok")).toBool());
    expect("named by UTC time and serial 0",
           first.value(QStringLiteral("id")).toString() == QStringLiteral("20261220-101500Z-0"));
    expect("in shared storage", QFileInfo(first.value(QStringLiteral("dir")).toString()).absolutePath() == rig.root());
    expect("the folder exists, empty", QDir(first.value(QStringLiteral("dir")).toString()).isEmpty());
    expect("the data file the argv names", QFileInfo(first.value(QStringLiteral("path")).toString()).fileName()
                                               == QStringLiteral("dsdneo_20261220_101500Z.iq"));
    const QVariantMap second = rig.reserve();
    expect("the next serial", second.value(QStringLiteral("id")).toString() == QStringLiteral("20261220-101500Z-1"));
    rig.store->release(first.value(QStringLiteral("id")).toString());
    rig.store->release(second.value(QStringLiteral("id")).toString());
    expect("a released empty folder deletes",
           rig.remove(second.value(QStringLiteral("id")).toString()).value(QStringLiteral("ok")).toBool());
    expect("a deleted number is never handed out again",
           rig.reserve().value(QStringLiteral("id")).toString() == QStringLiteral("20261220-101500Z-2"));
    QFile::remove(QDir(rig.state).filePath(QStringLiteral("capture_serial")));
    expect("a lost counter still passes every folder there",
           rig.reserve().value(QStringLiteral("id")).toString() == QStringLiteral("20261220-101500Z-3"));
}

/* A reservation reads no free space (admit() does, just before the host); with shared storage away the capture goes
   to the app's own storage, which is said. */
void
test_reserve_space_and_storage() {
    Rig rig;
    rig.free = -1;
    expect("unknown free space: reserved all the same", rig.reserve(256).value(QStringLiteral("ok")).toBool());
    rig.free = 8LL * 1024 * 1024 * 1024;
    rig.takeAway(rig.tmp.filePath(QStringLiteral("ext")));
    rig.relist();
    expect("shared storage away is said", rig.store->storageAway());
    const QVariantMap fallback = rig.reserve();
    expect("the capture goes to the app's own storage",
           QFileInfo(fallback.value(QStringLiteral("dir")).toString()).absolutePath() == rig.root(false));
}

/* One serial range (nine digits) for reading, reserving, listing and deleting: the last serial is reserved and listed,
   and the next reservation is refused before any folder is made. */
void
test_serial_exhaustion() {
    Rig rig;
    QDir().mkpath(rig.state);
    write_file(QDir(rig.state).filePath(QStringLiteral("capture_serial")), "999999999");
    const QVariantMap last = rig.reserve();
    expect("the last serial",
           last.value(QStringLiteral("id")).toString() == QStringLiteral("20261220-101500Z-999999999"));
    const QString id = last.value(QStringLiteral("id")).toString();
    expect("listed", state_of(rig, id) == QStringLiteral("pending"));
    const int before = QDir(rig.root()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size();
    expect("then exhausted", rig.reserve().value(QStringLiteral("error")).toString() == QStringLiteral("exhausted"));
    expect("no folder made", QDir(rig.root()).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size() == before);
    rig.store->release(id);
    expect("and deletable", rig.remove(id).value(QStringLiteral("ok")).toBool());
    write_file(QDir(rig.state).filePath(QStringLiteral("capture_serial")), "1000000001");
    expect("a counter past the range is unreadable",
           rig.reserve().value(QStringLiteral("error")).toString() == QStringLiteral("counter"));
}

/* Every state a folder can be in, as the list shows it. */
void
test_listing_states() {
    Rig rig;
    const QVariantMap complete = rig.reserve();
    write_capture(complete, 4000U);
    const QVariantMap interrupted = rig.reserve();
    write_capture(interrupted, 2000U, false);
    const QVariantMap empty = rig.reserve();
    const QVariantMap partial = rig.reserve();
    write_capture(partial, 2000U);
    QFile::remove(partial.value(QStringLiteral("path")).toString() + QStringLiteral(".json"));
    const QVariantMap malformed = rig.reserve();
    write_capture(malformed, 2000U);
    write_file(malformed.value(QStringLiteral("path")).toString() + QStringLiteral(".json"), "{not json");
    const QVariantMap emptyData = rig.reserve();
    write_file(emptyData.value(QStringLiteral("path")).toString(), QByteArray());
    for (const QVariantMap& r : {complete, interrupted, empty, partial, malformed, emptyData}) {
        rig.store->release(r.value(QStringLiteral("id")).toString());
    }
    const QVariantMap done = rig.row(complete.value(QStringLiteral("id")).toString());
    expect("a finalized capture is complete",
           done.value(QStringLiteral("state")).toString() == QStringLiteral("complete"));
    expect("its duration from its whole samples at its rate",
           done.value(QStringLiteral("durationMs")).toLongLong() == 2000);
    expect("its centre and start", done.value(QStringLiteral("centerHz")).toLongLong() == 460125000LL
                                       && done.value(QStringLiteral("startedMs")).toLongLong() > 0);
    expect("its size counts both files", done.value(QStringLiteral("bytes")).toLongLong() > 4000);
    expect("an unfinalized one is interrupted",
           state_of(rig, interrupted.value(QStringLiteral("id")).toString()) == QStringLiteral("interrupted"));
    expect("an empty folder did not start",
           state_of(rig, empty.value(QStringLiteral("id")).toString()) == QStringLiteral("notStarted"));
    expect("an empty data file alone did not start",
           state_of(rig, emptyData.value(QStringLiteral("id")).toString()) == QStringLiteral("notStarted"));
    expect("a missing sidecar is partial",
           state_of(rig, partial.value(QStringLiteral("id")).toString()) == QStringLiteral("partial"));
    expect("an unreadable sidecar is malformed",
           state_of(rig, malformed.value(QStringLiteral("id")).toString()) == QStringLiteral("malformed"));
    expect("nothing is deleted by listing",
           QDir(empty.value(QStringLiteral("dir")).toString()).exists()
               && QFileInfo::exists(emptyData.value(QStringLiteral("path")).toString()));
    expect("the used bytes count every file", rig.store->usedBytes() > 4000);
}

/* A pair is a capture only as exact siblings: a link in a capture's name, two data files, a sidecar for another name,
   or a folder that is a link are malformed or not listed; folders that are not the store's are left out. */
void
test_listing_refuses_links_and_strays() {
    Rig rig;
    const QVariantMap linked = rig.reserve();
    write_capture(linked, 2000U);
    const QString data = linked.value(QStringLiteral("path")).toString();
    QFile::remove(data);
    write_file(rig.tmp.filePath(QStringLiteral("elsewhere.iq")), QByteArray(2000, '\x80'));
    expect("a link stands in for the data",
           dsd_test_qt_symlink(rig.tmp.filePath(QStringLiteral("elsewhere.iq")), data));
    const QVariantMap two = rig.reserve();
    write_capture(two, 2000U);
    write_file(QDir(two.value(QStringLiteral("dir")).toString()).filePath(QStringLiteral("dsdneo_20261220_101501Z.iq")),
               "x");
    rig.store->release(linked.value(QStringLiteral("id")).toString());
    rig.store->release(two.value(QStringLiteral("id")).toString());
    QDir().mkpath(rig.root() + QStringLiteral("/holiday photos"));
    const QString linkedFolder = rig.root() + QStringLiteral("/20261220-101500Z-90");
    expect("a linked folder", dsd_test_qt_symlink(two.value(QStringLiteral("dir")).toString(), linkedFolder));
    expect("a link in the data's name is malformed",
           state_of(rig, linked.value(QStringLiteral("id")).toString()) == QStringLiteral("malformed"));
    expect("two data files are malformed",
           state_of(rig, two.value(QStringLiteral("id")).toString()) == QStringLiteral("malformed"));
    expect("a folder that is a link is not listed", rig.row(QStringLiteral("20261220-101500Z-90")).isEmpty());
    expect("only the store's folders are listed", rig.store->captures().size() == 2);
#ifdef Q_OS_WIN
    expect("the folder link is removed", QDir().rmdir(linkedFolder)); // the temporary folder's own removal leaves it
#endif
}

/* Delete removes the sidecar, the data and the folder. A complete capture can always be deleted; any other folder cannot
   while a session runs, starts or stops, or while the host's state is not known, whatever this store reserved; idle or
   failed, it can. A folder with anything else in it is left alone. */
void
test_delete_and_protection() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U, false);
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QVariantMap done = rig.reserve();
    write_capture(done, 2000U);
    const QString doneId = done.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    rig.store->release(doneId);
    rig.store->hostReport(false, 0);
    expect("host not known: everything is kept, complete too",
           rig.store->isProtected(id) && rig.store->isProtected(doneId));
    for (const int state : {1, 2, 3}) {
        rig.store->hostReport(true, state);
        rig.relist();
        expect("an unfinished capture is kept while a session may write it", rig.store->isProtected(id));
        expect("a complete one the session does not name never is", !rig.store->isProtected(doneId));
    }
    expect("its delete is refused",
           rig.remove(id).value(QStringLiteral("error")).toString() == QStringLiteral("protected"));
    expect("a complete capture deletes while listening",
           rig.remove(doneId).value(QStringLiteral("ok")).toBool()
               && !QFileInfo::exists(done.value(QStringLiteral("dir")).toString()));
    rig.store->hostReport(true, 4);
    rig.relist();
    expect("a failed session writes nothing", !rig.store->isProtected(id));
    rig.store->hostReport(true, 0);
    write_file(QDir(capture.value(QStringLiteral("dir")).toString()).filePath(QStringLiteral("notes.txt")), "mine");
    rig.relist();
    expect("a folder with other files is refused",
           rig.remove(id).value(QStringLiteral("error")).toString() == QStringLiteral("other"));
    QFile::remove(QDir(capture.value(QStringLiteral("dir")).toString()).filePath(QStringLiteral("notes.txt")));
    rig.relist();
    expect("deleted", rig.remove(id).value(QStringLiteral("ok")).toBool());
    expect("its folder and both files are gone", !QFileInfo::exists(capture.value(QStringLiteral("dir")).toString()));
    expect("an unknown capture is missing",
           rig.remove(QStringLiteral("20261220-101500Z-77")).value(QStringLiteral("error")).toString()
               == QStringLiteral("missing"));
}

/* The writer's own temporary sidecar (left when it was stopped while replacing it) is no foreign file: the capture
   lists and deletes with it; a file only like it stays foreign. */
void
test_writer_temp_files() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U, false);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    const QString dir = capture.value(QStringLiteral("dir")).toString();
    const QString temp = capture.value(QStringLiteral("path")).toString() + QStringLiteral(".json.tmp.Ab12Cd");
    write_file(temp, "{");
    expect("listed as the capture it is",
           state_of(rig, id) == QStringLiteral("interrupted") && !rig.row(id).value(QStringLiteral("other")).toBool());
    expect("deleted with it", rig.remove(id).value(QStringLiteral("ok")).toBool() && !QFileInfo::exists(dir));
    const QVariantMap other = rig.reserve();
    write_capture(other, 2000U);
    const QString otherId = other.value(QStringLiteral("id")).toString();
    rig.store->release(otherId);
    write_file(other.value(QStringLiteral("path")).toString() + QStringLiteral(".json.tmp.toolong1"), "{");
    rig.relist();
    expect("a name only like it is another file",
           rig.remove(otherId).value(QStringLiteral("error")).toString() == QStringLiteral("other"));
    // A temporary sidecar of another stem: the folder holds two captures' files, and Delete leaves them all.
    const QVariantMap mixed = rig.reserve();
    write_capture(mixed, 2000U);
    const QString mixedId = mixed.value(QStringLiteral("id")).toString();
    rig.store->release(mixedId);
    const QString stray =
        mixed.value(QStringLiteral("dir")).toString() + QStringLiteral("/dsdneo_20261220_101509Z.iq.json.tmp.Ab12Cd");
    write_file(stray, "{");
    rig.relist();
    expect("another stem's temp file: refused",
           rig.remove(mixedId).value(QStringLiteral("error")).toString() == QStringLiteral("ambiguous")
               && QFileInfo::exists(stray) && QFileInfo::exists(mixed.value(QStringLiteral("path")).toString()));
}

/* An unreadable live size is unknown: no size, and never "no samples are being saved". */
void
test_unreadable_live_size() {
    Rig rig;
    const QVariantMap capture = rig.reserve(256);
    const QString path = capture.value(QStringLiteral("path")).toString(); // never written: unreadable
    rig.store->setLivePath(path);
    // Live measures only (liveChanged; a listing emits usageChanged, never liveChanged): the clock moves after the
    // first one, so the stall window began before it.
    int measures = 0;
    QObject::connect(rig.store.get(), &CaptureStore::liveChanged, [&measures]() { ++measures; });
    rig.store->setWatching(true);
    expect("measured once", wait_until([&measures]() { return measures >= 1; }));
    rig.mono += CaptureStore::kStallMs * 2;
    const int before = measures;
    expect("measured again", wait_until([&measures, before]() { return measures >= before + 1; }));
    expect("unknown, not stalled", rig.store->liveBytes() == -1 && !rig.store->liveStalled());
}

/* An early end with no word from the decoder is marked on the capture's row; a reason that arrives replaces it, and a
   later bare mark never replaces a reason. */
void
test_early_end_marker() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QString path = capture.value(QStringLiteral("path")).toString();
    rig.store->release(id);
    rig.store->noteEndReason(path, QString());
    QVariantMap row = rig.row(id);
    expect("marked", row.value(QStringLiteral("endedEarly")).toBool()
                         && row.value(QStringLiteral("endNotice")).toString().isEmpty());
    rig.store->noteEndReason(path, QStringLiteral("I/Q capture stopped: the receiver restarted"));
    rig.store->noteEndReason(path, QString());
    expect("the reason replaces the mark and stays",
           rig.row(id).value(QStringLiteral("endNotice")).toString()
               == QStringLiteral("I/Q capture stopped: the receiver restarted"));
}

/* A sidecar longer than the app reads to check (a long session's many retunes) is not called damaged: unchecked. */
void
test_large_sidecar_unchecked() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    QFile sidecar(capture.value(QStringLiteral("path")).toString() + QStringLiteral(".json"));
    expect("the sidecar opens", sidecar.open(QIODevice::Append));
    sidecar.write(QByteArray(static_cast<int>(DSD_APP_IQ_CAPTURE_SIDECAR_MAX_BYTES), ' '));
    sidecar.close();
    expect("unchecked", state_of(rig, id) == QStringLiteral("unchecked"));
    expect("and deletes", rig.remove(id).value(QStringLiteral("ok")).toBool());
}

/* A reservation no session has recorded into yet (its start not under way, or ended before the snapshot named it, with
   the host idle) is its start's until it records or is released: Delete refuses it while idle too, saying so. */
void
test_pending_reservation_protected() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->hostReport(true, 0);
    rig.relist();
    expect("kept while idle", rig.store->isProtected(id) && rig.row(id).value(QStringLiteral("protected")).toBool());
    expect("its delete is refused, as starting",
           rig.remove(id).value(QStringLiteral("error")).toString() == QStringLiteral("starting")
               && QFileInfo::exists(capture.value(QStringLiteral("dir")).toString()));
    rig.store->release(id);
    rig.relist();
    expect("released: deletable", !rig.store->isProtected(id) && rig.remove(id).value(QStringLiteral("ok")).toBool());
}

/* A folder holding a second capture-named data file, or a sidecar naming another stem, is not one capture: Delete
   leaves every file. A partial capture (one file) still deletes. */
void
test_delete_refuses_ambiguous_folders() {
    Rig rig;
    const QVariantMap two = rig.reserve();
    write_capture(two, 2000U);
    const QString extra =
        QDir(two.value(QStringLiteral("dir")).toString()).filePath(QStringLiteral("dsdneo_20261220_101501Z.iq"));
    write_file(extra, "x");
    const QVariantMap stray = rig.reserve();
    const QString strayDir = stray.value(QStringLiteral("dir")).toString();
    write_file(QDir(strayDir).filePath(QStringLiteral("dsdneo_20261220_101500Z.iq")), "ab");
    write_file(QDir(strayDir).filePath(QStringLiteral("dsdneo_20261220_101509Z.iq.json")), "{}");
    const QVariantMap partial = rig.reserve();
    write_file(partial.value(QStringLiteral("path")).toString(), "abcd");
    for (const QVariantMap* folder : {&two, &stray, &partial}) {
        rig.store->release(folder->value(QStringLiteral("id")).toString()); // an earlier session's folders
    }
    rig.relist();
    const QString path = two.value(QStringLiteral("path")).toString();
    expect("two data files: refused",
           rig.remove(two.value(QStringLiteral("id")).toString()).value(QStringLiteral("error")).toString()
               == QStringLiteral("ambiguous"));
    expect("every file stays",
           QFileInfo::exists(extra) && QFileInfo::exists(path) && QFileInfo::exists(path + QStringLiteral(".json")));
    expect("a pair that are not siblings: refused",
           rig.remove(stray.value(QStringLiteral("id")).toString()).value(QStringLiteral("error")).toString()
               == QStringLiteral("ambiguous"));
    expect("a partial capture deletes",
           rig.remove(partial.value(QStringLiteral("id")).toString()).value(QStringLiteral("ok")).toBool());
}

/* A counter that is there but cannot be read refuses a reservation: a serial handed out before could be given again.
   A counter that is not there starts from the folders on disk. */
void
test_unreadable_counter_refuses() {
    Rig rig;
    expect("a first reservation", rig.reserve().value(QStringLiteral("ok")).toBool());
    const QString counter = QDir(rig.state).filePath(QStringLiteral("capture_serial"));
    write_file(counter, "garbage");
    expect("an unreadable counter refuses",
           rig.reserve().value(QStringLiteral("error")).toString() == QStringLiteral("counter"));
    QFile::remove(counter);
    write_file(rig.tmp.filePath(QStringLiteral("elsewhere")), "9");
    expect("a counter link", dsd_test_qt_symlink(rig.tmp.filePath(QStringLiteral("elsewhere")), counter));
    expect("a link is not a counter",
           rig.reserve().value(QStringLiteral("error")).toString() == QStringLiteral("counter"));
    QFile::remove(counter);
    expect("no counter: from the folders on disk",
           rig.reserve().value(QStringLiteral("id")).toString() == QStringLiteral("20261220-101500Z-1"));
}

/* This window's attempt reads pending until the snapshot names it, recording while it does, then ended (kept by the
   protection rule until the session stops) once the decoder ends it inside the session. */
void
test_attempt_states() {
    Rig rig;
    rig.store->hostReport(true, 2);
    const QVariantMap capture = rig.reserve();
    const QString id = capture.value(QStringLiteral("id")).toString();
    expect("reserved: pending", state_of(rig, id) == QStringLiteral("pending"));
    write_capture(capture, 2000U, false);
    rig.store->setLivePath(capture.value(QStringLiteral("path")).toString());
    expect("named: recording", state_of(rig, id) == QStringLiteral("recording"));
    rig.store->setLivePath(QString());
    expect("ended in its session: ended, never pending again", state_of(rig, id) == QStringLiteral("ended"));
    expect("and kept", rig.store->isProtected(id));
    rig.store->release(id);
    expect("released: the listing's state", state_of(rig, id) == QStringLiteral("interrupted"));
}

/* The check just before the host start: the reserved, still empty folder, and the space again. */
void
test_admit() {
    Rig rig;
    const QVariantMap capture = rig.reserve(512);
    const QString path = capture.value(QStringLiteral("path")).toString();
    expect("a fresh reservation is admitted", rig.store->admit(path, 512).isEmpty());
    /* The limit and the spare are both binary: 512 MiB plus 200 MiB is enough, a byte less is not. */
    rig.free = (512LL + 200LL) * 1024 * 1024;
    expect("the limit plus 200 MiB is admitted", rig.store->admit(path, 512).isEmpty());
    rig.free = (512LL + 200LL) * 1024 * 1024 - 1;
    expect("a byte under the limit plus 200 MiB refuses", rig.store->admit(path, 512) == QStringLiteral("space"));
    rig.free = 512LL * 1024 * 1024;
    expect("space that went meanwhile refuses", rig.store->admit(path, 512) == QStringLiteral("space"));
    rig.free = -1;
    expect("unknown space refuses", rig.store->admit(path, 512) == QStringLiteral("unknownSpace"));
    rig.free = 8LL * 1024 * 1024 * 1024;
    write_file(path, "x");
    expect("a folder something wrote into refuses", rig.store->admit(path, 512) == QStringLiteral("gone"));
    QFile::remove(path);
    rig.store->release(capture.value(QStringLiteral("id")).toString());
    expect("a released folder refuses", rig.store->admit(path, 512) == QStringLiteral("gone"));
    expect("a path outside the roots refuses",
           rig.store->admit(rig.tmp.filePath(QStringLiteral("x/dsdneo_x.iq")), 512) == QStringLiteral("gone"));
}

/* While a screen shows it, the live data file is measured every second; elapsed counts from when the snapshot named it;
   the limit is the attempt's. */
void
test_live_progress() {
    Rig rig;
    const QVariantMap capture = rig.reserve(256);
    const QString path = capture.value(QStringLiteral("path")).toString();
    write_file(path, QByteArray(1234, 'x'));
    rig.mono = 5000;
    rig.store->setLivePath(path);
    expect("no measure before a screen watches", rig.store->liveBytes() == -1);
    rig.store->setWatching(true);
    expect("measured", wait_until([&rig]() { return rig.store->liveBytes() == 1234; }));
    rig.mono = 7500;
    expect("elapsed since the snapshot named it", rig.store->liveElapsedMs() == 2500);
    expect("the attempt's limit", rig.store->liveLimitBytes() == 256LL * 1024 * 1024);
    write_file(path, QByteArray(4321, 'x'));
    expect("measured again within the interval", wait_until([&rig]() { return rig.store->liveBytes() == 4321; }));
    rig.store->setLivePath(QString());
    expect("no capture, no elapsed", rig.store->liveElapsedMs() == 0);
}

/* The measured growth reaches the usage total at once, with its own notice, without a new listing. */
void
test_live_usage() {
    Rig rig;
    const QVariantMap capture = rig.reserve(256);
    const QString path = capture.value(QStringLiteral("path")).toString();
    write_file(path, QByteArray(1000, 'x'));
    write_file(path + QStringLiteral(".json"), QByteArray(933, ' ')); // its sidecar, counted as listed
    rig.relist();
    const qint64 before = rig.store->usedBytes();
    int usage = 0;
    QObject::connect(rig.store.get(), &CaptureStore::usageChanged, [&usage]() { ++usage; });
    rig.store->setLivePath(path);
    rig.store->setWatching(true);
    expect("measured", wait_until([&rig]() { return rig.store->liveBytes() == 1000; }));
    rig.relist();
    const qint64 listed = rig.store->usedBytes();
    usage = 0;
    write_file(path, QByteArray(6000, 'x'));
    expect("grown", wait_until([&rig]() { return rig.store->liveBytes() == 6000; }));
    expect("the total counts the growth", rig.store->usedBytes() == listed + 5000 && listed == before);
    expect("and says so", usage > 0);
    rig.free = 3LL * 1024 * 1024 * 1024;
    expect("the free space is sampled with the size",
           wait_until([&rig]() { return rig.store->freeBytes() == 3LL * 1024 * 1024 * 1024; }));
    rig.free = -1;
    expect("an unreadable figure is shown as unknown", wait_until([&rig]() { return rig.store->freeBytes() == -1; }));
}

/* What a zero-byte data file beside a sidecar is: did not start only beside the provisional sidecar; beside a broken
   sidecar it is malformed, beside a finalized one naming bytes it is interrupted. */
void
test_zero_length_pairs() {
    Rig rig;
    const QVariantMap provisional = rig.reserve();
    write_capture(provisional, 2000U, false);
    write_file(provisional.value(QStringLiteral("path")).toString(), QByteArray());
    const QVariantMap broken = rig.reserve();
    write_capture(broken, 2000U);
    write_file(broken.value(QStringLiteral("path")).toString(), QByteArray());
    write_file(broken.value(QStringLiteral("path")).toString() + QStringLiteral(".json"), "{not json");
    const QVariantMap truncated = rig.reserve();
    write_capture(truncated, 2000U);
    write_file(truncated.value(QStringLiteral("path")).toString(), QByteArray());
    for (const QVariantMap& r : {provisional, broken, truncated}) {
        rig.store->release(r.value(QStringLiteral("id")).toString());
    }
    expect("provisional: did not start",
           state_of(rig, provisional.value(QStringLiteral("id")).toString()) == QStringLiteral("notStarted"));
    expect("broken: malformed",
           state_of(rig, broken.value(QStringLiteral("id")).toString()) == QStringLiteral("malformed"));
    expect("truncated: interrupted",
           state_of(rig, truncated.value(QStringLiteral("id")).toString()) == QStringLiteral("interrupted"));
}

/* A capture folder name in both storage roots names no one capture: Delete leaves both. */
void
test_duplicate_id_across_roots() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    QDir().mkpath(rig.root(false) + QLatin1Char('/') + id);
    write_file(rig.root(false) + QLatin1Char('/') + id + QStringLiteral("/dsdneo_20261220_101500Z.iq"), "ab");
    rig.relist();
    expect("both are listed", rig.store->captureCount() == 2);
    expect("Delete refuses the name",
           rig.remove(id).value(QStringLiteral("error")).toString() == QStringLiteral("ambiguous"));
    expect("both stay", QFileInfo::exists(capture.value(QStringLiteral("dir")).toString())
                            && QFileInfo::exists(rig.root(false) + QLatin1Char('/') + id));
}

/* A live file that stops growing for 5 seconds below its limit is said to save nothing; growth or the limit clears it.
 */
void
test_live_stall() {
    Rig rig;
    const QVariantMap capture = rig.reserve(256);
    const QString path = capture.value(QStringLiteral("path")).toString();
    write_file(path, QByteArray(1000, 'x'));
    rig.store->setLivePath(path);
    rig.store->setWatching(true);
    expect("measured", wait_until([&rig]() { return rig.store->liveBytes() == 1000; }));
    expect("not yet", !rig.store->liveStalled());
    rig.mono += CaptureStore::kStallMs;
    expect("5 s the same: saving nothing", wait_until([&rig]() { return rig.store->liveStalled(); }));
    write_file(path, QByteArray(2000, 'x'));
    expect("growing again", wait_until([&rig]() { return !rig.store->liveStalled(); }));
    rig.store->setSnapshotLimitBytes(2000);
    rig.mono += CaptureStore::kStallMs;
    int measures = 0;
    QObject::connect(rig.store.get(), &CaptureStore::usageChanged, [&measures]() { ++measures; });
    expect("measured twice more", wait_until([&measures]() { return measures >= 2; }));
    expect("at its limit it stops on purpose", !rig.store->liveStalled() && rig.store->liveLimitBytes() == 2000);
}

/* A capture the snapshot named only off (it ended before any snapshot showed it on) is no longer pending; one its
   session finalized is still not inspected until the attempt is let go and the session settled, then complete. */
void
test_attempt_named_off_and_finalized() {
    Rig rig;
    rig.store->hostReport(true, 2);
    const QVariantMap capture = rig.reserve();
    const QString id = capture.value(QStringLiteral("id")).toString();
    write_capture(capture, 2000U, false);
    rig.store->markRecorded(id);
    expect("ended, not pending", state_of(rig, id) == QStringLiteral("ended"));
    write_capture(capture, 2000U);
    expect("finalized inside its session: not inspected while it is the session's",
           state_of(rig, id) == QStringLiteral("ended") && rig.row(id).value(QStringLiteral("protected")).toBool());
    rig.store->release(id);
    rig.store->hostReport(true, 0);
    expect("its session settled: complete", state_of(rig, id) == QStringLiteral("complete"));
    expect("and deletable", !rig.row(id).value(QStringLiteral("protected")).toBool());
}

/* The session's own capture (the snapshot's path, on or already off, a recreated window's included) is never inspected
   while it is named: an adopted one the decoder ended lists as ended, not interrupted, until the session lets it go. */
void
test_session_capture_not_inspected() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U, false); // the writer's provisional sidecar: interrupted when inspected
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QString path = capture.value(QStringLiteral("path")).toString();
    rig.store->hostReport(true, 2);
    rig.open(); // a recreated window: no attempt of its own
    rig.store->hostReport(true, 2);
    rig.store->setSessionCapturePath(path);
    expect("named, off: ended", state_of(rig, id) == QStringLiteral("ended"));
    expect("kept", rig.row(id).value(QStringLiteral("protected")).toBool());
    expect("uninspected: no centre read", rig.row(id).value(QStringLiteral("centerHz")).toLongLong() == 0);
    rig.store->setLivePath(path);
    expect("named, on: recording", state_of(rig, id) == QStringLiteral("recording"));
    rig.store->setLivePath(QString());
    rig.store->setSessionCapturePath(QString());
    rig.store->hostReport(true, 0);
    expect("let go: inspected", state_of(rig, id) == QStringLiteral("interrupted"));
}

/* A reservation reads no folder: with no counter and no listing finished yet in this run it waits ("notReady"); a
   listing then counts the folders on disk, and the next serial follows the highest. */
void
test_reserve_without_counter_waits_for_a_listing() {
    Rig rig;
    QDir().mkpath(QDir(rig.root()).filePath(QStringLiteral("20261219-080000Z-41")));
    QFile::remove(QDir(rig.state).filePath(QStringLiteral("capture_serial")));
    CaptureStore early(QStringList{rig.external, rig.internal}, rig.state);
    early.setClocks([]() { return kNowMs; }, []() { return qint64{0}; });
    early.hostReport(true, 0);
    expect("before any listing: wait",
           early.reserve(256).value(QStringLiteral("error")).toString() == QStringLiteral("notReady"));
    expect("the listing lands", wait_until([&early]() { return early.listed(); }));
    expect("then the next serial after the highest on disk",
           early.reserve(256).value(QStringLiteral("id")).toString() == QStringLiteral("20261220-101500Z-42"));
}

/* At its limit the capture says so, with no length guessed from a clock: that waits for the finished sidecar. */
void
test_limit_reached() {
    Rig rig;
    const QVariantMap capture = rig.reserve(256);
    const QString path = capture.value(QStringLiteral("path")).toString();
    write_file(path, QByteArray(1000, 'x'));
    rig.store->setSnapshotLimitBytes(1000);
    rig.store->setLivePath(path);
    rig.store->setWatching(true);
    expect("measured", wait_until([&rig]() { return rig.store->liveBytes() == 1000; }));
    expect("at the limit", rig.store->liveLimitReached());
    // Kept against the capture when a later restart clears the live path, until its sidecar is read.
    rig.store->setSnapshotLimitBytes(0);
    rig.store->setLivePath(QString());
    rig.store->hostReport(true, 2);
    rig.store->setSessionCapturePath(path);
    rig.store->noteEndReason(path, QStringLiteral("I/Q capture stopped: the stream restarted"));
    expect(
        "the limit is kept",
        rig.store->limitReachedFor(path)
            && rig.row(capture.value(QStringLiteral("id")).toString()).value(QStringLiteral("limitReached")).toBool());
    rig.store->setSessionCapturePath(QString());
    rig.store->hostReport(true, 0);
    rig.store->setLivePath(path);
    rig.store->setSnapshotLimitBytes(2000);
    expect("below a larger limit: not reached", !rig.store->liveLimitReached());
}

/* A capture that leaves the snapshot (a restart, the session's end) is measured once against its limit, watched or
   not: one that filled reads limit reached; one short of it does not. No polling. */
void
test_limit_measured_when_it_ends() {
    Rig rig;
    const QVariantMap full = rig.reserve(256);
    const QString fullPath = full.value(QStringLiteral("path")).toString();
    write_file(fullPath, QByteArray(1000, 'x'));
    rig.store->setSnapshotLimitBytes(1000);
    rig.store->setLivePath(fullPath); // no screen watches: no poll
    expect("not measured while recording", rig.store->liveBytes() == -1);
    rig.store->setLivePath(QString());
    expect("measured once as it ended: at its limit",
           wait_until([&rig, &fullPath]() { return rig.store->limitReachedFor(fullPath); }));
    const QVariantMap shortOne = rig.reserve(256);
    const QString shortPath = shortOne.value(QStringLiteral("path")).toString();
    write_file(shortPath, QByteArray(999, 'x'));
    rig.store->setLivePath(shortPath);
    int changes = 0;
    const auto connection =
        QObject::connect(rig.store.get(), &CaptureStore::capturesChanged, [&changes]() { ++changes; });
    rig.store->setLivePath(QString());
    expect("a listing lands after", wait_until([&changes]() { return changes > 0; }));
    QObject::disconnect(connection);
    rig.relist();
    expect("short of it: not reached", !rig.store->limitReachedFor(shortPath));
}

/* The first listing of a recreated window inspects nothing until it knows which folder a session writes: the host's
   state, and while one runs, its options snapshot. It counts the serials meanwhile. */
void
test_first_listing_waits_for_ownership() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    QFile::remove(QDir(rig.state).filePath(QStringLiteral("capture_serial"))); // only a listing can count the serials
    std::atomic<int> inspected{0};
    CaptureStore fresh(QStringList{rig.external, rig.internal}, rig.state);
    fresh.setClocks([]() { return kNowMs; }, []() { return qint64{0}; });
    fresh.setBeforeInspect([&inspected]() { ++inspected; });
    // A listing after the hook is in (it replaces the constructor's, whose result is dropped): host not known.
    fresh.refresh();
    expect("the listing lands", wait_until([&fresh]() { return fresh.listingsLanded() == 1; }));
    expect("unknown host: nothing listed, nothing inspected",
           !fresh.listed() && fresh.captures().isEmpty() && inspected.load() == 0);
    expect("a delete is refused meanwhile", fresh.isProtected(id));
    fresh.hostReport(true, 2);
    fresh.refresh();
    expect("lands again", wait_until([&fresh]() { return fresh.listingsLanded() == 2; }));
    expect("running, snapshot not read: still nothing", !fresh.listed() && inspected.load() == 0);
    expect("the serials are counted from the folders all the same",
           fresh.reserve(256).value(QStringLiteral("id")).toString() == QStringLiteral("20261220-101500Z-1"));
    fresh.setSnapshotKnown(true);
    expect("then it lists", wait_until([&fresh]() { return fresh.listed(); }));
    expect("and inspects", inspected.load() > 0);
}

/* A reservation makes its folder only after invalidating every listing under way: one paused after listing a pair's
   files, just before inspecting them, stops there. */
void
test_reserve_stops_listings_first() {
    Rig rig;
    for (int i = 0; i < 2; ++i) {
        const QVariantMap done = rig.reserve();
        write_capture(done, 2000U);
        rig.store->release(done.value(QStringLiteral("id")).toString());
    }
    rig.relist();
    std::atomic<int> calls{0};
    QSemaphore paused;
    QSemaphore resume;
    rig.store->setBeforeInspect([&calls, &paused, &resume]() {
        if (calls.fetch_add(1) == 1) { // the check just before the first pair's inspection, its files listed
            paused.release();
            resume.acquire();
        }
    });
    rig.store->refresh();
    paused.acquire(); // the walk has listed a pair's files and waits before inspecting them
    const quint64 walking = rig.store->listingGeneration();
    bool staleAtMkdir = false;
    rig.store->setReserveHooks(
        [&rig, walking, &staleAtMkdir]() { staleAtMkdir = rig.store->listingGeneration() != walking; }, nullptr);
    rig.store->setBeforeInspect(nullptr);
    int landed = 0;
    const auto connection =
        QObject::connect(rig.store.get(), &CaptureStore::capturesChanged, [&landed]() { ++landed; });
    expect("reserved meanwhile", rig.reserve().value(QStringLiteral("ok")).toBool());
    expect("the paused listing was stale before the folder was made", staleAtMkdir);
    rig.store->setReserveHooks(nullptr, nullptr);
    resume.release();
    expect("the listing after it lands", wait_until([&landed]() { return landed > 0; }));
    QObject::disconnect(connection);
    expect("the paused walk inspected nothing", calls.load() == 2);
}

/* Delete goes to the row's own root: with that folder gone (its storage away) it is missing, and a folder of the same
   name in another root stays. */
void
test_delete_names_its_root() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    const QString other = rig.root(false) + QLatin1Char('/') + id;
    QDir().mkpath(other);
    write_file(other + QStringLiteral("/dsdneo_20261220_101500Z.iq"), "ab");
    rig.takeAway(capture.value(QStringLiteral("dir")).toString()); // the shared root's folder went
    expect("the named root's folder is missing",
           rig.remove(id, rig.root()).value(QStringLiteral("error")).toString() == QStringLiteral("missing"));
    expect("the other root's stays", QFileInfo::exists(other));
    expect("deleted from its own root",
           rig.remove(id, rig.root(false)).value(QStringLiteral("ok")).toBool() && !QFileInfo::exists(other));
}

/* The store's teardown stops a listing under way at its next pair: the wait is one pair's inspection, not the walk. */
void
test_teardown_stops_the_walk() {
    Rig rig;
    for (int i = 0; i < 3; ++i) {
        const QVariantMap done = rig.reserve();
        write_capture(done, 2000U);
        rig.store->release(done.value(QStringLiteral("id")).toString());
    }
    std::atomic<int> calls{0};
    QSemaphore paused;
    QSemaphore resume;
    auto doomed = std::make_unique<CaptureStore>(QStringList{rig.external, rig.internal}, rig.state);
    doomed->hostReport(true, 0);
    doomed->setBeforeInspect([&calls, &paused, &resume]() {
        if (calls.fetch_add(1) == 0) {
            paused.release();
            resume.acquire();
        }
    });
    // The walk resumes only once the destructor has invalidated it, before it waits for the worker.
    doomed->setReserveHooks(nullptr, [&resume]() { resume.release(); });
    doomed->refresh();
    paused.acquire();
    doomed.reset();
    expect("it stopped there", calls.load() == 1);
}

/* A serial-only walk (ownership not known) stops at once too: it is checked before each root and entry. */
void
test_teardown_stops_a_serial_walk() {
    Rig rig;
    for (int i = 0; i < 3; ++i) {
        rig.store->release(rig.reserve().value(QStringLiteral("id")).toString());
    }
    // Host unknown: nothing is inspected; the walk counts serials, and teardown stops it after the entry it is at.
    std::atomic<int> entries{0};
    QSemaphore paused;
    QSemaphore resume;
    auto doomed = std::make_unique<CaptureStore>(QStringList{rig.external, rig.internal}, rig.state);
    doomed->setBeforeEntry([&entries, &paused, &resume]() {
        if (entries.fetch_add(1) == 0) {
            paused.release();
            resume.acquire();
        }
    });
    doomed->setReserveHooks(nullptr, [&resume]() { resume.release(); });
    doomed->refresh();
    paused.acquire(); // the walk is at its first entry
    doomed.reset();
    expect("no later entry is read", entries.load() == 1);
}

/* The listing checks it is still the latest before each pair it inspects, not only before its walk: one a reservation
   replaced stops there, so a folder reserved meanwhile is never inspected under an old held list. */
void
test_stale_listing_stops_before_each_pair() {
    Rig rig;
    for (int i = 0; i < 3; ++i) {
        const QVariantMap done = rig.reserve();
        write_capture(done, 2000U);
        rig.store->release(done.value(QStringLiteral("id")).toString());
    }
    rig.relist();
    std::atomic<int> calls{0};
    QSemaphore paused;
    QSemaphore resume;
    rig.store->setBeforeInspect([&calls, &paused, &resume]() {
        if (calls.fetch_add(1) == 0) {
            paused.release();
            resume.acquire();
        }
    });
    rig.store->refresh();
    paused.acquire();                     // the walk is at its first pair
    rig.store->setBeforeInspect(nullptr); // the next listing runs freely
    int landed = 0;
    const auto connection =
        QObject::connect(rig.store.get(), &CaptureStore::capturesChanged, [&landed]() { ++landed; });
    rig.store->refresh(); // a later listing replaces it, queued behind the stale walk on the one worker
    resume.release();
    expect("the later listing lands", wait_until([&landed]() { return landed > 0; }));
    QObject::disconnect(connection);
    expect("the stale walk stopped at its first pair", calls.load() == 1);
    expect("and the later one listed every capture", rig.store->captures().size() == 3);
}

/* Delete and the row's protection read the session's ownership now, before a cached classification: a capture the
   snapshot names (an in-session restart finished it, so it listed complete) is kept at once. */
void
test_delete_reads_ownership_now() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    rig.relist();
    expect("listed complete", state_of(rig, id) == QStringLiteral("complete"));
    rig.store->hostReport(true, 2);
    rig.store->setSessionCapturePath(capture.value(QStringLiteral("path")).toString());
    expect("kept at once", rig.store->isProtected(id));
    bool shown = false;
    for (const QVariant& entry : rig.store->captures()) {
        shown = shown
                || (entry.toMap().value(QStringLiteral("id")).toString() == id
                    && entry.toMap().value(QStringLiteral("protected")).toBool());
    }
    expect("and its row shows it kept before any new listing", shown);
    const QVariantMap refused = rig.remove(id);
    expect("its delete is refused", refused.value(QStringLiteral("error")).toString() == QStringLiteral("protected")
                                        && QFileInfo::exists(capture.value(QStringLiteral("dir")).toString()));
}

/* The folder is IQ-captures now; one an earlier build made ("I-Q captures") is still listed and deletable, and new
   captures never go there. */
void
test_earlier_folder_name_listed() {
    Rig rig;
    const QString legacy = QFileInfo(rig.external).absolutePath() + QStringLiteral("/I-Q captures/20261219-080000Z-7");
    QDir().mkpath(legacy);
    write_file(legacy + QStringLiteral("/dsdneo_20261219_080000Z.iq"), "ab");
    rig.relist();
    const QVariantMap old = rig.row(QStringLiteral("20261219-080000Z-7"));
    expect("listed from the earlier folder",
           old.value(QStringLiteral("state")).toString() == QStringLiteral("partial"));
    const QVariantMap next = rig.reserve();
    // The components the store names carry no whitespace (the test's temporary parent may).
    const QString path = next.value(QStringLiteral("path")).toString();
    const QString generated = path.mid(path.indexOf(QStringLiteral("/IQ-captures/")) + 1);
    expect("a new capture goes to the new folder",
           path.contains(QStringLiteral("/IQ-captures/")) && !generated.contains(QLatin1Char(' ')));
    expect("numbered past the earlier one", next.value(QStringLiteral("id")).toString().endsWith(QStringLiteral("-8")));
    expect("the earlier one deletes",
           rig.remove(QStringLiteral("20261219-080000Z-7")).value(QStringLiteral("ok")).toBool()
               && !QFileInfo::exists(legacy));
}

/* The reason the recorder got for an in-session end stays on that capture's row for this run, after Stop too. */
void
test_end_reason_kept() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->noteEndReason(capture.value(QStringLiteral("path")).toString(),
                             QStringLiteral("I/Q capture stopped: the receiver restarted"));
    rig.store->release(id);
    expect("on its row", rig.row(id).value(QStringLiteral("endNotice")).toString()
                             == QStringLiteral("I/Q capture stopped: the receiver restarted"));
}

/* A folder's time is read as UTC from its fields, so a time that falls in a local daylight-saving gap stays put (the
   test runs under TZ=America/Chicago, where 2026-03-08 02:30 does not exist). */
void
test_folder_time_is_utc() {
    Rig rig;
    QDir().mkpath(rig.root() + QStringLiteral("/20260308-023000Z-3"));
    rig.relist();
    expect("02:30 UTC", rig.row(QStringLiteral("20260308-023000Z-3")).value(QStringLiteral("startedMs")).toLongLong()
                            == QDateTime(QDate(2026, 3, 8), QTime(2, 30), QTimeZone::UTC).toMSecsSinceEpoch());
}

/* A capture this window did not start has no elapsed time: its writer's start is in a sidecar not read while it records,
   and the folder's time is only the reservation's. */
void
test_adopted_elapsed() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U, false);
    const QString path = capture.value(QStringLiteral("path")).toString();
    rig.open(); // a recreated Activity: no attempt of its own
    rig.store->setLivePath(path);
    rig.relist();
    expect("unknown, never guessed", rig.store->liveElapsedMs() == -1);
}

/* The ZIP bound: every header, descriptor and stored-block header counted, exactly as the formula says. */
void
test_zip_bound() {
    const QString data = QStringLiteral("dsdneo_20261220_101500Z.iq");
    const QString meta = data + QStringLiteral(".json");
    // An empty entry: 30 + 46 headers, its name twice, two 17-byte extras, a 16-byte descriptor, one block and a tail.
    expect("one empty entry", dsd_qt::capture_zip_bytes({data}, {0}) == 22 + 30 + 46 + 2 * (26 + 17) + 16 + 5);
    expect("one block of data",
           dsd_qt::capture_zip_bytes({data}, {16384}) == 22 + 30 + 46 + 2 * (26 + 17) + 16 + 16384 + 10);
    expect("a started block counts",
           dsd_qt::capture_zip_bytes({data}, {16385}) == 22 + 30 + 46 + 2 * (26 + 17) + 16 + 16385 + 15);
    expect("the pair adds both entries",
           dsd_qt::capture_zip_bytes({data, meta}, {16384, 0})
               == dsd_qt::capture_zip_bytes({data}, {16384}) + dsd_qt::capture_zip_bytes({meta}, {0}) - 22);
    expect("lists that differ", dsd_qt::capture_zip_bytes({data, meta}, {1}) == -1);
    expect("a negative size", dsd_qt::capture_zip_bytes({data}, {-1}) == -1);
    expect("no entries is the end record", dsd_qt::capture_zip_bytes({}, {}) == 22);
    expect("a huge size never overflows", !dsd_qt::capture_zip_fits({data, meta}, {qint64{1} << 62, qint64{1} << 62}));
    // Above the measured need: 10,000,000 bytes took 1,691 bytes of headers and blocks in a real ZIP.
    expect("above what a real ZIP of 10 MB took", dsd_qt::capture_zip_bytes({data}, {10000000}) - 10000000 > 1691);
}

/* The largest data file whose pair (with @p sidecar bytes of description) still fits below the limit. */
qint64
largest_fitting(const QString& data, qint64 sidecar) {
    const QString meta = data + QStringLiteral(".json");
    qint64 low = 0;
    qint64 high = dsd_qt::kCaptureZipLimitBytes;
    while (low + 1 < high) {
        const qint64 mid = low + (high - low) / 2;
        if (dsd_qt::capture_zip_fits({data, meta}, {mid, sidecar})) {
            low = mid;
        } else {
            high = mid;
        }
    }
    return low;
}

/* @p path's device and inode as dsd_stat_path() reports them, apart from the store's own reader; both 0 where the
   platform reports no file index (st_ino 0), as the store keeps them. */
QPair<qint64, qint64>
stat_ids(const QString& path) {
    dsd_stat_t st{};
    if (dsd_stat_path(QFile::encodeName(path).constData(), &st) != 0 || st.st_ino == 0) {
        return {0, 0};
    }
    return {static_cast<qint64>(st.st_dev), static_cast<qint64>(st.st_ino)};
}

QString
error_of(const QVariantMap& selection) {
    return selection.value(QStringLiteral("error")).toString();
}

/* Save and Share select a complete pair of one root as it was listed, by both files' identities, and hold it from
   Delete until the transfer lets it go; anything else is refused with the reason. */
void
test_select_for_transfer() {
    // Before the rig: a listing still on the worker when the case ends may read it until the store is gone.
    std::atomic<int> later{0};
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 4000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QString data = capture.value(QStringLiteral("path")).toString();
    const QString meta = data + QStringLiteral(".json");
    const QString root = rig.root();
    rig.relist();
    expect("a reservation not yet released is protected",
           error_of(rig.store->selectForTransfer(root, id, true)) == QStringLiteral("protected"));
    rig.store->release(id);
    rig.relist();
    expect("another root's capture of that name is missing",
           error_of(rig.store->selectForTransfer(rig.root(false), id, true)) == QStringLiteral("missing"));
    const QVariantMap selection = rig.store->selectForTransfer(root, id, true);
    const int held = selection.value(QStringLiteral("selection")).toInt();
    expect("a complete capture is selected", held > 0);
    expect("with its root", selection.value(QStringLiteral("root")).toString() == root);
    expect("both files, data first",
           selection.value(QStringLiteral("paths")).toStringList() == QStringList({data, meta}));
    expect("named by their own names", selection.value(QStringLiteral("names")).toStringList()
                                           == QStringList({QFileInfo(data).fileName(), QFileInfo(meta).fileName()}));
    const QVariantList sizes = selection.value(QStringLiteral("sizes")).toList();
    expect("as listed: their sizes",
           sizes.size() == 2 && sizes.at(0).toLongLong() == 4000 && sizes.at(1).toLongLong() == QFileInfo(meta).size());
    dsd_qt::DecoderHost::CaptureTransferFiles kept;
    expect("and their times are kept for the host",
           rig.store->transferFiles(selection.value(QStringLiteral("selection")).toInt(), &kept)
               && kept.expected.size() == 2 && kept.expected.at(0).size == 4000);
    expect("the bytes the ZIP takes at most",
           selection.value(QStringLiteral("zipBytes")).toLongLong()
               == dsd_qt::capture_zip_bytes(selection.value(QStringLiteral("names")).toStringList(),
                                            {4000, QFileInfo(meta).size()}));
    expect("the host can tell it is held", rig.store->transferHeld(held, {data, meta}));
    expect("for those files only",
           !rig.store->transferHeld(held, {meta, data}) && !rig.store->transferHeld(held + 1, {data, meta}));
    expect("listed as being sent", rig.row(id).value(QStringLiteral("transferring")).toBool());
    expect("Delete waits for it, complete as it is", error_of(rig.remove(id)) == QStringLiteral("busy"));
    rig.store->releaseTransfer(held);
    rig.store->releaseTransfer(held); // a second release changes nothing
    expect("let go", !rig.store->transferHeld(held, {data, meta}));
    expect("no longer being sent", !rig.row(id).value(QStringLiteral("transferring")).toBool());

    // Changed since it was listed (the identity seam reports a later modification time, whatever the file system's
    // time resolution): refused, and the store lists again.
    rig.store->setFileIdentity([&later, data](const QString& path, CaptureStore::FileId* out) {
        const int rc = CaptureStore::readFileId(path, out);
        if (rc == 0 && path == data) {
            out->file.mtime_s += later.load();
        }
        return rc;
    });
    later = 1;
    // The refusal asks for the listing itself: its generation moves with no refresh() here, and that listing lands.
    const auto refusedAndRelisted = [&rig, &root, &id](const char* what) {
        const quint64 generation = rig.store->listingGeneration();
        const quint64 landed = rig.store->listingsLanded();
        expect(what, error_of(rig.store->selectForTransfer(root, id, true)) == QStringLiteral("changed"));
        expect("the refusal lists again", rig.store->listingGeneration() > generation);
        expect("and that listing lands", wait_until([&rig, landed]() { return rig.store->listingsLanded() > landed; }));
    };
    refusedAndRelisted("a data file rewritten since the listing");
    later = 0;
    rig.store->setFileIdentity(
        [](const QString& path, CaptureStore::FileId* out) { return CaptureStore::readFileId(path, out); });
    rig.relist();
    QFile::remove(meta);
    refusedAndRelisted("a sidecar gone since the listing");
    expect("the listing it asked for shows it partial",
           rig.store->captures().size() == 1
               && rig.store->captures().first().toMap().value(QStringLiteral("state")) == QStringLiteral("partial"));
    expect("a partial capture is not selected",
           error_of(rig.store->selectForTransfer(root, id, false)) == QStringLiteral("state"));
    expect("an unknown capture is missing",
           error_of(rig.store->selectForTransfer(root, QStringLiteral("20261220-101500Z-77"), true))
               == QStringLiteral("missing"));
}

/* Only a complete pair as the list shows it: the live capture, an interrupted one while a session runs, and one
   whose sidecar is too long to check are refused. */
void
test_select_refuses_what_is_not_complete() {
    Rig rig;
    const QVariantMap live = rig.reserve();
    write_capture(live, 2000U);
    const QString liveId = live.value(QStringLiteral("id")).toString();
    rig.store->markRecorded(liveId);
    rig.store->release(liveId);
    rig.store->setLivePath(live.value(QStringLiteral("path")).toString());
    rig.store->hostReport(true, 2);
    rig.relist();
    expect("the capture recording now is not selected",
           error_of(rig.store->selectForTransfer(rig.root(), liveId, false)) == QStringLiteral("state"));
    rig.store->setLivePath(QString());
    const QVariantMap cut = rig.reserve();
    write_capture(cut, 2000U, false);
    const QString cutId = cut.value(QStringLiteral("id")).toString();
    rig.store->release(cutId);
    rig.relist();
    expect("an interrupted capture while a session runs is protected",
           error_of(rig.store->selectForTransfer(rig.root(), cutId, false)) == QStringLiteral("protected"));
    rig.store->hostReport(true, 0);
    rig.relist();
    expect("and once idle it is still no complete pair",
           error_of(rig.store->selectForTransfer(rig.root(), cutId, false)) == QStringLiteral("state"));
    const QVariantMap large = rig.reserve();
    write_capture(large, 2000U);
    const QString largeId = large.value(QStringLiteral("id")).toString();
    rig.store->release(largeId);
    append_file(large.value(QStringLiteral("path")).toString() + QStringLiteral(".json"),
                QByteArray(static_cast<int>(DSD_APP_IQ_CAPTURE_SIDECAR_MAX_BYTES), ' '));
    rig.relist();
    expect("an unchecked sidecar is not selected",
           error_of(rig.store->selectForTransfer(rig.root(), largeId, false)) == QStringLiteral("state"));
}

/* A pair whose ZIP would reach 0xFFFFFFFF bytes is refused before any picker, at the exact boundary; sizes come from a
   synthetic identity, so no 4 GiB file is written. A share is not held to it. */
void
test_select_refuses_zip64() {
    std::atomic<qint64> reported{0}; // before the rig, which outlives no listing that reads it
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 4000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QString data = capture.value(QStringLiteral("path")).toString();
    rig.store->release(id);
    const qint64 sidecar = QFileInfo(data + QStringLiteral(".json")).size();
    const qint64 fits = largest_fitting(QFileInfo(data).fileName(), sidecar);
    expect("the boundary is just below 4 GiB",
           fits > (qint64{4} << 30) - (qint64{2} << 20) && fits < (qint64{4} << 30));
    reported = fits;
    rig.store->setFileIdentity([&reported, data](const QString& path, CaptureStore::FileId* out) {
        const int rc = CaptureStore::readFileId(path, out);
        if (rc == 0 && path == data) {
            out->file.size = reported.load();
        }
        return rc;
    });
    rig.relist();
    const QVariantMap ok = rig.store->selectForTransfer(rig.root(), id, true);
    expect("the largest pair that fits is selected", ok.value(QStringLiteral("selection")).toInt() > 0);
    expect("its bound is below the limit",
           ok.value(QStringLiteral("zipBytes")).toLongLong() < dsd_qt::kCaptureZipLimitBytes);
    rig.store->releaseTransfer(ok.value(QStringLiteral("selection")).toInt());
    reported = fits + 1;
    rig.relist();
    const QVariantMap refused = rig.store->selectForTransfer(rig.root(), id, true);
    expect("one byte more is refused", error_of(refused) == QStringLiteral("tooLarge"));
    expect("saying how large it would be",
           refused.value(QStringLiteral("zipBytes")).toLongLong() >= dsd_qt::kCaptureZipLimitBytes);
    const QVariantMap shared = rig.store->selectForTransfer(rig.root(), id, false);
    expect("a share sends the files as they are, whatever their size",
           shared.value(QStringLiteral("selection")).toInt() > 0);
    rig.store->releaseTransfer(shared.value(QStringLiteral("selection")).toInt());
}

/* A Delete marks its capture at once: Save and Share refuse it until the worker has removed it (or failed), so no
   selection can hold files a queued delete then takes. */
void
test_select_refuses_a_capture_being_deleted() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    rig.relist();
    const int request = rig.store->remove(id, rig.root());
    // Same turn: the worker's answer has not come back, and the row is still listed.
    expect("a capture whose delete is queued is not selected",
           error_of(rig.store->selectForTransfer(rig.root(), id, false)) == QStringLiteral("deleting"));
    expect("the delete lands", wait_until([&rig, request]() { return rig.removed.contains(request); })
                                   && rig.removed.value(request).value(QStringLiteral("ok")).toBool());
    rig.relist();
    expect("and the capture is gone",
           error_of(rig.store->selectForTransfer(rig.root(), id, false)) == QStringLiteral("missing"));
}

/* A transfer's protection is its own row's: an unfinished folder of the same name in the other root, listed first,
   does not refuse the complete capture while a session runs. */
void
test_select_uses_the_selected_rows_protection() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    QDir().mkpath(rig.root(false) + QLatin1Char('/') + id);
    QVariantMap copy = capture;
    copy.insert(QStringLiteral("path"), rig.root(false) + QLatin1Char('/') + id + QLatin1Char('/')
                                            + QFileInfo(capture.value(QStringLiteral("path")).toString()).fileName());
    write_capture(copy, 2000U, false);
    // Started later, explicitly: the copy is newer and listed first, whatever the clock said when both were written.
    set_started(copy.value(QStringLiteral("path")).toString() + QStringLiteral(".json"), "2099-01-01T00:00:00Z");
    rig.store->hostReport(true, 2);
    rig.relist();
    const QVariantList rows = rig.store->captures();
    expect("the unfinished copy is listed first",
           !rows.isEmpty() && rows.first().toMap().value(QStringLiteral("root")).toString() == rig.root(false));
    const QVariantMap selected = rig.store->selectForTransfer(rig.root(), id, false);
    expect("the complete capture of its own root is selected", selected.value(QStringLiteral("selection")).toInt() > 0);
    expect("the unfinished copy is protected",
           error_of(rig.store->selectForTransfer(rig.root(false), id, false)) == QStringLiteral("protected"));
}

/* A transfer that ended because a file went or changed reads storage again, so the list stops offering a pair that is
   not there; any other end only lets the pair go. */
void
test_transfer_end_lists_again_after_a_change() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    rig.relist();
    for (const int result : {static_cast<int>(dsd_qt::DecoderHost::TransferMissing),
                             static_cast<int>(dsd_qt::DecoderHost::TransferChanged),
                             static_cast<int>(dsd_qt::DecoderHost::TransferIncomplete),
                             static_cast<int>(dsd_qt::DecoderHost::TransferDone)}) {
        const QVariantMap selection = rig.store->selectForTransfer(rig.root(), id, false);
        const int held = selection.value(QStringLiteral("selection")).toInt();
        const QStringList paths = selection.value(QStringLiteral("paths")).toStringList();
        // A save that ended well took space on the volume: the free space is read again, nothing else.
        rig.free = 5LL * 1024 * 1024 * 1024 + result;
        const quint64 before = rig.store->listingGeneration();
        rig.store->transferEnded(held, result);
        const bool listed = rig.store->listingGeneration() != before;
        expect("the pair is let go", !rig.store->transferHeld(held, paths));
        if (result == dsd_qt::DecoderHost::TransferDone) {
            expect("a save that ended well lists nothing again", !listed);
            expect("and reads the free space again",
                   wait_until([&rig]() { return rig.store->freeBytes() == rig.free.load(); }));
        } else {
            expect("a file gone or changed, or a failed file left, lists again", listed);
        }
        rig.relist();
    }
}

/* A transfer's hold and a queued Delete belong to one root's capture: the same folder name complete in the other root
   is neither shown as being sent nor refused while it is. */
void
test_markers_are_per_root() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.store->release(id);
    QDir().mkpath(rig.root(false) + QLatin1Char('/') + id);
    QVariantMap copy = capture;
    copy.insert(QStringLiteral("path"), rig.root(false) + QLatin1Char('/') + id + QLatin1Char('/')
                                            + QFileInfo(capture.value(QStringLiteral("path")).toString()).fileName());
    write_capture(copy, 2000U);
    rig.relist();
    const int held = rig.store->selectForTransfer(rig.root(), id, false).value(QStringLiteral("selection")).toInt();
    expect("one root's capture is held", held > 0);
    for (const QVariant& value : rig.store->captures()) {
        const QVariantMap row = value.toMap();
        const bool shared = row.value(QStringLiteral("root")).toString() == rig.root();
        expect(shared ? "its own row is being sent" : "the other root's row is not",
               row.value(QStringLiteral("transferring")).toBool() == shared);
    }
    rig.store->releaseTransfer(held);
    const int request = rig.store->remove(id, rig.root());
    expect("a queued Delete in one root refuses that capture",
           error_of(rig.store->selectForTransfer(rig.root(), id, false)) == QStringLiteral("deleting"));
    const QVariantMap other = rig.store->selectForTransfer(rig.root(false), id, false);
    expect("and not the other root's", other.value(QStringLiteral("selection")).toInt() > 0);
    rig.store->releaseTransfer(other.value(QStringLiteral("selection")).toInt());
    expect("the delete is answered", wait_until([&rig, request]() { return rig.removed.contains(request); }));
}

/* A file replaced in place after the listing (same size, same time, another inode) is not the one inspected: refused.
   The selection carries the inspected device and inode on to the platform. */
void
test_select_refuses_a_file_replaced_in_place() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QString meta = capture.value(QStringLiteral("path")).toString() + QStringLiteral(".json");
    rig.store->release(id);
    rig.relist();
    const QVariantMap selection = rig.store->selectForTransfer(rig.root(), id, false);
    const QPair<qint64, qint64> data = stat_ids(capture.value(QStringLiteral("path")).toString());
    const QPair<qint64, qint64> sidecar = stat_ids(meta);
#ifdef Q_OS_WIN
    expect("the platform reports no file index", sidecar == qMakePair(qint64(0), qint64(0))); // capture_file_ids()
#else
    expect("the sidecar has a file index here", sidecar.second != 0);
#endif
    // Kept native under the selection id, never through QML: no 64-bit value is rounded on the way.
    expect("the selection names no device or inode", !selection.contains(QStringLiteral("inodes")));
    dsd_qt::DecoderHost::CaptureTransferFiles files;
    expect("the store hands the host both files' identities by selection id",
           rig.store->transferFiles(selection.value(QStringLiteral("selection")).toInt(), &files)
               && files.fileIds == QList<qint64>({data.first, data.second, sidecar.first, sidecar.second})
               && files.expected.size() == 2 && files.names.at(1) == QFileInfo(meta).fileName());
    rig.store->releaseTransfer(selection.value(QStringLiteral("selection")).toInt());
    // A test double of the file system says the sidecar is another file now: the same size and time, another inode.
    rig.store->setFileIdentity([meta](const QString& path, CaptureStore::FileId* out) {
        const int rc = CaptureStore::readFileId(path, out);
        if (rc == 0 && path == meta) {
            out->inode += 1; // the same size and time, another file
        }
        return rc;
    });
    expect("a sidecar replaced in place is refused",
           error_of(rig.store->selectForTransfer(rig.root(), id, false)) == QStringLiteral("changed"));
}

/* A sidecar replaced between the listing's two reads of its pair (before and after the replay reader's check) is not
   adopted: the row keeps no pair to select, though the replacement stays put afterwards. */
void
test_a_pair_replaced_during_its_inspection_is_refused() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QString meta = capture.value(QStringLiteral("path")).toString() + QStringLiteral(".json");
    rig.store->release(id);
    rig.relist();
    // From the second read of the sidecar on (the listing's read after the check, and every later one), another
    // inode: the same size and time, a stable replacement.
    const auto reads = std::make_shared<std::atomic<int>>(0);
    rig.store->setFileIdentity([meta, reads](const QString& path, CaptureStore::FileId* out) {
        const int rc = CaptureStore::readFileId(path, out);
        if (rc == 0 && path == meta && reads->fetch_add(1) >= 1) {
            out->inode += 1;
        }
        return rc;
    });
    rig.relist();
    expect("the listing read the sidecar twice", reads->load() >= 2);
    expect("a sidecar replaced during its inspection is refused",
           error_of(rig.store->selectForTransfer(rig.root(), id, false)) == QStringLiteral("changed"));
}

/* A held selection keeps each file's exact identity for the host: both times to the nanosecond, and a device and
   inode past the 53 bits a JavaScript number holds exactly. */
void
test_held_selection_keeps_exact_identities() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QString data = capture.value(QStringLiteral("path")).toString();
    rig.store->release(id);
    constexpr qint64 kDevice = (qint64{1} << 53) + 3;
    constexpr qint64 kDataInode = (qint64{1} << 62) + 1;
    constexpr qint64 kMetaInode = (qint64{1} << 62) + 3;
    // A test double of the file system: made-up times and ids, nothing captured by reference.
    rig.store->setFileIdentity([data](const QString& path, CaptureStore::FileId* out) {
        const int rc = CaptureStore::readFileId(path, out);
        if (rc == 0) {
            const bool isData = path == data;
            out->file.mtime_s = isData ? 1797761700 : 1797761701;
            out->file.mtime_ns = isData ? 123456789 : 987654321;
            out->device = kDevice;
            out->inode = isData ? kDataInode : kMetaInode;
        }
        return rc;
    });
    rig.relist();
    const QVariantMap selection = rig.store->selectForTransfer(rig.root(), id, false);
    dsd_qt::DecoderHost::CaptureTransferFiles files;
    expect("the selection is held",
           rig.store->transferFiles(selection.value(QStringLiteral("selection")).toInt(), &files)
               && files.expected.size() == 2);
    if (files.expected.size() == 2) {
        expect("the data file's time to the nanosecond", files.expected.at(0).size == 2000
                                                             && files.expected.at(0).mtime_s == 1797761700
                                                             && files.expected.at(0).mtime_ns == 123456789);
        expect("the sidecar's own time",
               files.expected.at(1).mtime_s == 1797761701 && files.expected.at(1).mtime_ns == 987654321);
    }
    expect("both devices and inodes exactly",
           files.fileIds == QList<qint64>({kDevice, kDataInode, kDevice, kMetaInode}));
    rig.store->releaseTransfer(selection.value(QStringLiteral("selection")).toInt());
}

/* A listing that changes a row, or lists it no more, says which; one that reads the same says nothing. */
void
test_relist_names_changed_rows() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    const QString data = capture.value(QStringLiteral("path")).toString();
    rig.store->release(id);
    rig.relist();
    QList<QPair<QString, QString>> changed;
    QObject::connect(rig.store.get(), &CaptureStore::rowChanged,
                     [&changed](const QString& root, const QString& row) { changed.append({root, row}); });
    rig.relist();
    expect("a listing that reads the same names no row", changed.isEmpty());
    // Another file in the sidecar's place, the same size and time: only its inode tells.
    rig.store->setFileIdentity([data](const QString& path, CaptureStore::FileId* out) {
        const int rc = CaptureStore::readFileId(path, out);
        if (rc == 0 && path != data) {
            out->inode += 1;
        }
        return rc;
    });
    rig.relist();
    expect("a pair replaced in place is named", changed == QList<QPair<QString, QString>>({{rig.root(), id}}));
    changed.clear();
    QFile::remove(data + QStringLiteral(".json"));
    rig.relist();
    expect("so is one whose state changed", changed == QList<QPair<QString, QString>>({{rig.root(), id}}));
    changed.clear();
    rig.takeAway(QFileInfo(data).absolutePath());
    rig.relist();
    expect("and one no longer listed", changed == QList<QPair<QString, QString>>({{rig.root(), id}}));
}

/* A free-space sample taken for a root the store has since left (shared storage gone) is not shown. */
void
test_free_sample_of_a_left_root_is_dropped() {
    Rig rig;
    const QString shared = QFileInfo(rig.external).absolutePath();
    rig.store->setFreeSpace([shared](const QString& path) { return path.startsWith(shared) ? 111 : 222; });
    rig.relist();
    expect("the shared root's figure", rig.store->freeBytes() == 111);
    rig.takeAway(QFileInfo(shared).absolutePath());
    const quint64 landed = rig.store->listingsLanded();
    // A listing queued first moves to the app's own root; the sample, queued behind it, is of the shared root.
    rig.store->refresh();
    rig.store->transferEnded(0, dsd_qt::DecoderHost::TransferDone);
    expect("the listing lands", wait_until([&rig, landed]() { return rig.store->listingsLanded() > landed; }));
    QElapsedTimer settle;
    settle.start();
    while (settle.elapsed() < 200) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    expect("on the app's own root", rig.store->rootPath() == rig.root(false));
    expect("its figure stays", rig.store->freeBytes() == 222);
}

/* The roots follow the recording roots: "IQ-captures" beside each "Call recordings" (and the earlier name). */
void
test_capture_roots() {
    const QString top = QDir::rootPath(); // "/", or a drive's
    const QStringList recording{top + QStringLiteral("ext/files/Call recordings"),
                                top + QStringLiteral("int/Call recordings")};
    expect("beside each recording root", CaptureStore::captureRoots(recording)
                                             == QStringList({top + QStringLiteral("ext/files/IQ-captures"),
                                                             top + QStringLiteral("int/IQ-captures")}));
    expect("the earlier name", CaptureStore::captureRoots(recording, CaptureStore::kLegacyFolder)
                                   == QStringList({top + QStringLiteral("ext/files/I-Q captures"),
                                                   top + QStringLiteral("int/I-Q captures")}));
}

} // namespace

int
main(int argc, char** argv) {
    // A zone with daylight saving, so a folder time in its spring-forward gap would move if read as local time.
    qputenv("TZ", "America/Chicago");
    QCoreApplication app(argc, argv);
    dsd_test_qt_isolate_paths();
    test_capture_roots();
    test_reserve_names_and_serials();
    test_reserve_space_and_storage();
    test_serial_exhaustion();
    test_listing_states();
    test_listing_refuses_links_and_strays();
    test_delete_and_protection();
    test_delete_refuses_ambiguous_folders();
    test_unreadable_counter_refuses();
    test_attempt_states();
    test_pending_reservation_protected();
    test_session_capture_not_inspected();
    test_reserve_without_counter_waits_for_a_listing();
    test_limit_reached();
    test_limit_measured_when_it_ends();
    test_first_listing_waits_for_ownership();
    test_reserve_stops_listings_first();
    test_delete_names_its_root();
    test_teardown_stops_the_walk();
    test_teardown_stops_a_serial_walk();
    test_writer_temp_files();
    test_unreadable_live_size();
    test_early_end_marker();
    test_stale_listing_stops_before_each_pair();
    test_delete_reads_ownership_now();
    test_earlier_folder_name_listed();
    test_end_reason_kept();
    test_folder_time_is_utc();
    test_large_sidecar_unchecked();
    test_admit();
    test_live_progress();
    test_live_usage();
    test_zero_length_pairs();
    test_duplicate_id_across_roots();
    test_live_stall();
    test_attempt_named_off_and_finalized();
    test_adopted_elapsed();
    test_zip_bound();
    test_select_for_transfer();
    test_select_refuses_what_is_not_complete();
    test_select_refuses_zip64();
    test_select_refuses_a_capture_being_deleted();
    test_select_uses_the_selected_rows_protection();
    test_transfer_end_lists_again_after_a_change();
    test_markers_are_per_root();
    test_select_refuses_a_file_replaced_in_place();
    test_held_selection_keeps_exact_identities();
    test_a_pair_replaced_during_its_inspection_is_refused();
    test_relist_names_changed_rows();
    test_free_sample_of_a_left_root_is_dropped();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "UI_QT_CAPTURE_STORE: %d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "UI_QT_CAPTURE_STORE: OK\n");
    return 0;
}
