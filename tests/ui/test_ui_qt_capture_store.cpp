// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Issue #940: the I/Q capture store. Folders reserved exclusively under a never-reused serial, the start-space check,
 * every listing state, protection (the live capture, an attempt's reservation, an earlier run's), Delete, and the live
 * progress read. */

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QTimeZone>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <cstdio>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/iq_types.h>
#include <functional>
#include <memory>
#include "capture_store.h"
#include "qt_test_paths.h"

using dsd_qt::CaptureStore;

namespace {

int g_failures = 0;

void
expect(const char* what, bool ok) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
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
    qint64 free = 8LL * 1024 * 1024 * 1024;
    qint64 mono = 1000;
    std::unique_ptr<CaptureStore> store;
    QMap<int, QVariantMap> reserved;
    QMap<int, QVariantMap> removed;

    Rig() {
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
        store->setFreeSpace([this](const QString&) { return free; });
        store->setClocks([]() { return kNowMs; }, [this]() { return mono; });
        QObject::connect(store.get(), &CaptureStore::reserveFinished,
                         [this](int id, const QVariantMap& result) { reserved.insert(id, result); });
        QObject::connect(store.get(), &CaptureStore::removeFinished,
                         [this](int id, const QVariantMap& result) { removed.insert(id, result); });
        expect("the store lists at start", wait_until([this]() { return store->listed(); }));
    }

    QString
    root(bool shared = true) const {
        return QFileInfo(shared ? external : internal).absolutePath() + QStringLiteral("/I-Q captures");
    }

    QVariantMap
    reserve(int maxMb = 1024) {
        const int id = store->reserve(maxMb);
        expect("a reservation is answered", wait_until([this, id]() { return reserved.contains(id); }));
        return reserved.value(id);
    }

    QVariantMap
    remove(const QString& id) {
        const int request = store->remove(id);
        expect("a delete is answered later", !removed.contains(request));
        expect("a delete is answered", wait_until([this, request]() { return removed.contains(request); }));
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
};

void
write_file(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    expect("a fixture file is written", file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
}

/* Write a capture into reserved folder @p reservation with the real writer: @p bytes cu8 bytes, finalized unless
   @p finalize is false (then the writer's opening sidecar stays, saying 0 bytes). */
void
write_capture(const QVariantMap& reservation, size_t bytes, bool finalize = true) {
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

/* Free space below the limit plus 200 MB refuses, saying both; free space that cannot be read refuses too. With shared
   storage away the capture goes to the app's own storage, which is said. */
void
test_reserve_space_and_storage() {
    Rig rig;
    rig.free = 1024LL * 1024 * 1024 + CaptureStore::kSpareBytes - 1;
    QVariantMap refused = rig.reserve(1024);
    expect("one byte short refuses", refused.value(QStringLiteral("error")).toString() == QStringLiteral("space"));
    expect("saying what was needed",
           refused.value(QStringLiteral("neededBytes")).toLongLong() == 1024LL * 1024 * 1024 + CaptureStore::kSpareBytes
               && refused.value(QStringLiteral("freeBytes")).toLongLong() == rig.free);
    expect("a smaller limit fits", rig.reserve(512).value(QStringLiteral("ok")).toBool());
    rig.free = -1;
    expect("unknown free space refuses",
           rig.reserve(256).value(QStringLiteral("error")).toString() == QStringLiteral("unknownSpace"));
    rig.free = 8LL * 1024 * 1024 * 1024;
    QDir(rig.tmp.filePath(QStringLiteral("ext"))).removeRecursively();
    rig.relist();
    expect("shared storage away is said", rig.store->storageAway());
    const QVariantMap fallback = rig.reserve();
    expect("the capture goes to the app's own storage",
           QFileInfo(fallback.value(QStringLiteral("dir")).toString()).absolutePath() == rig.root(false));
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
    expect("a link stands in for the data", QFile::link(rig.tmp.filePath(QStringLiteral("elsewhere.iq")), data));
    const QVariantMap two = rig.reserve();
    write_capture(two, 2000U);
    write_file(QDir(two.value(QStringLiteral("dir")).toString()).filePath(QStringLiteral("dsdneo_20261220_101501Z.iq")),
               "x");
    rig.store->release(linked.value(QStringLiteral("id")).toString());
    rig.store->release(two.value(QStringLiteral("id")).toString());
    QDir().mkpath(rig.root() + QStringLiteral("/holiday photos"));
    expect("a linked folder", QFile::link(two.value(QStringLiteral("dir")).toString(),
                                          rig.root() + QStringLiteral("/20261220-101500Z-90")));
    expect("a link in the data's name is malformed",
           state_of(rig, linked.value(QStringLiteral("id")).toString()) == QStringLiteral("malformed"));
    expect("two data files are malformed",
           state_of(rig, two.value(QStringLiteral("id")).toString()) == QStringLiteral("malformed"));
    expect("a folder that is a link is not listed", rig.row(QStringLiteral("20261220-101500Z-90")).isEmpty());
    expect("only the store's folders are listed", rig.store->captures().size() == 2);
}

/* Delete removes the sidecar, the data and the folder; it is refused while the capture is recording or reserved, for
   a folder with anything else in it, and for one not listed. */
void
test_delete_and_protection() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    write_capture(capture, 2000U);
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.relist();
    expect("a reserved capture is protected", rig.store->isProtected(id));
    expect("and listed pending", state_of(rig, id) == QStringLiteral("pending"));
    expect("its delete is refused",
           rig.remove(id).value(QStringLiteral("error")).toString() == QStringLiteral("protected"));
    rig.store->setLivePath(capture.value(QStringLiteral("path")).toString());
    rig.store->release(id);
    expect("the live capture is protected", rig.store->isProtected(id));
    expect("and listed recording", state_of(rig, id) == QStringLiteral("recording"));
    expect("its delete is refused too",
           rig.remove(id).value(QStringLiteral("error")).toString() == QStringLiteral("protected"));
    rig.store->setLivePath(QString());
    expect("no longer protected", !rig.store->isProtected(id));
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

/* A reservation survives the store: a recreated Activity's store protects it until the host is known to be idle, and
   a host still unknown or active keeps it. */
void
test_reservations_survive_recreation() {
    Rig rig;
    const QVariantMap capture = rig.reserve();
    const QString id = capture.value(QStringLiteral("id")).toString();
    rig.open();
    expect("an earlier run's reservation is protected", rig.store->isProtected(id));
    rig.store->hostReport(false, false);
    expect("an unknown host keeps it", rig.store->isProtected(id));
    rig.store->hostReport(true, true);
    expect("an active host keeps it", rig.store->isProtected(id));
    rig.open();
    expect("still written down", rig.store->isProtected(id));
    rig.store->hostReport(true, false);
    expect("an idle host lets it go", !rig.store->isProtected(id));
    rig.open();
    expect("for good", !rig.store->isProtected(id));
}

/* The check just before the host start: the reserved, still empty folder, and the space again. */
void
test_admit() {
    Rig rig;
    const QVariantMap capture = rig.reserve(512);
    const QString path = capture.value(QStringLiteral("path")).toString();
    expect("a fresh reservation is admitted", rig.store->admit(path, 512).isEmpty());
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

/* The roots follow the recording roots: "I-Q captures" beside each "Call recordings". */
void
test_capture_roots() {
    expect("beside each recording root",
           CaptureStore::captureRoots(
               {QStringLiteral("/ext/files/Call recordings"), QStringLiteral("/int/Call recordings")})
               == QStringList({QStringLiteral("/ext/files/I-Q captures"), QStringLiteral("/int/I-Q captures")}));
}

} // namespace

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    dsd_test_qt_isolate_paths();
    test_capture_roots();
    test_reserve_names_and_serials();
    test_reserve_space_and_storage();
    test_listing_states();
    test_listing_refuses_links_and_strays();
    test_delete_and_protection();
    test_reservations_survive_recreation();
    test_admit();
    test_live_progress();
    if (g_failures != 0) {
        std::fprintf(stderr, "UI_QT_CAPTURE_STORE: %d failure(s)\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "UI_QT_CAPTURE_STORE: OK\n");
    return 0;
}
