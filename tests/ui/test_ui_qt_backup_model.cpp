// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests: the backup screens' model (issue #580). A configuration the real models build is exported through the
 * model (built and sealed on its worker, saved into a document), inspected and staged from that document, committed,
 * and applied the way the next start applies it; fresh models then load the same rows and files. Also covered: the
 * session and engine guards, quitting once, a host that cannot quit (restorePending), discarding with both failure
 * meanings, every error a restore reports, busy refusals, cancelled exports and inspections (on the worker and after
 * it finished) confined to their own files, the startup outcome from the apply and from the result file, the sweep at
 * construction, that the passphrase is written nowhere, that idle is announced only once a job's outcome is in place,
 * that teardown stops a document copy instead of waiting for it, that a restore an earlier start left committed shows
 * as waiting (and one whose apply is part-way through cannot be discarded), and that the QML tests' stand-in carries
 * the model's exact surface. #831 B4: the restore's read runs on the import worker, so its cancel frees the next
 * restore, its copy waits in the job's cache file for the inspection, and with no import worker it is refused; the
 * teardown aborts a held save, leaves a stuck read and save behind in bounded time, and drops a save that never
 * started. The log lines the libraries print are captured and checked, so a clean run prints only "OK"; this test's
 * own FAIL and note lines are printed as they happen. Registered only when the Qt frontend is enabled
 * (DSD_ENABLE_QT_UI). */

#include <QByteArray>
#include <QByteArrayView>
#include <QChar>
#include <QCoreApplication>
#include <QDate>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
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
#include <QMetaMethod>
#include <QMetaProperty>
#include <QMetaType>
#include <QObject>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <Qt>
#include <QtGlobal>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <dsd-neo/app_control/signal_search.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/crypto/backup_seal.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/signal_search.h>
#include <functional>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <memory>
#include <mutex>
#include <qflags.h>
#include <qsystemdetection.h>
#include <qtenvironmentvariables.h>
#include <set>
#include <stdint.h>
#include <stdio.h>
#include <thread>
#include <utility>
#include <vector>
#include "../test_support/qt_library_import.h"
#include "../test_support/qt_test_paths.h"
#include "../test_support/test_support.h"
#include "app_prefs.h"
#include "backup_apply.h"
#include "backup_model.h"
#include "decoder_host.h"
#include "decryption_profiles_model.h"
#include "document_import_transport.h"
#include "import_service.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "qml_backup_recorder.h"
#include "qt_fs_fixtures.h"
#include "realtime_clock.h"
#include "saved_systems_model.h"
#include "scan_lists_model.h"
#include "signal_search_model.h"
#include "teardown_trace_capture.h"

namespace {

using dsd_qt::BackupModel;
using dsd_qt::backup::ApplyOutcome;
using dsd_qt::backup::ApplyResult;

/* Under a sanitizer stderr stays as it is: a report must reach it even when it ends the process. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define BACKUP_MODEL_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define BACKUP_MODEL_TEST_SANITIZED 1
#endif
#endif

constexpr char kPass[] = "correct horse battery";
constexpr char kRootMarker[] = "dsd-neo-backup-model-";
constexpr char kResultFile[] = "backup-restore-result.json";

int g_failures = 0;
/** "backup: a job did not stop within ..." warnings: the teardowns that left a job behind. */
std::atomic<int> g_leftBehind{0};
QtMessageHandler g_previousHandler = nullptr;
/** Set once a wait times out: later waits only check, so a broken model fails in seconds, not hours. */
bool g_stalled = false;
/**
 * The real stderr while quietly() captures it, else -1. This test's own lines go straight there, so a step that
 * crashes or hangs still shows every FAIL and note it printed before.
 */
int g_realStderr = -1;

/** Print one line of this test's own (a FAIL or a note) where it is seen at once, captured or not. */
void
say(const QByteArray& line) {
    if (g_realStderr >= 0) {
        const QByteArray text = line + '\n';
        (void)dsd_write(g_realStderr, text.constData(), static_cast<size_t>(text.size()));
    } else {
        DSD_FPRINTF(stderr, "%s\n", line.constData());
    }
}

/** Counts the teardown's left-behind warning, which the tests check, and passes every other message on. */
void
count_left_behind(QtMsgType type, const QMessageLogContext& context, const QString& message) {
    if (type == QtWarningMsg && message.startsWith(QLatin1String("backup: a job did not stop within "))) {
        ++g_leftBehind;
        return;
    }
    if (g_previousHandler != nullptr) {
        g_previousHandler(type, context, message);
    } else {
        DSD_FPRINTF(stderr, "%s\n", qUtf8Printable(message));
    }
}

void
expect(const char* what, bool ok) {
    if (!ok) {
        say(QByteArray("FAIL: ") + what);
        g_failures++;
    }
}

void
expect(const QString& what, bool ok) {
    expect(qUtf8Printable(what), ok);
}

/**
 * The document transport behind the restore's reads (on the import worker) and the export's saves (on the model's
 * worker): the base local copies, behind a gate the test sets. closeGate() holds every copy until openGate();
 * holdNext() holds only the next copies, until their request is cancelled (a provider read that never returns by
 * itself). A cancel or the host's abort releases a held copy, unless the transport is stubborn (a provider that ignores
 * both), when only release() or openGate() does. holdWrites() holds saves the same way.
 */
class GatedTransport : public dsd_qt::DocumentImportTransport {
  public:
    /** When set, copy() answers it (after the gate) without copying anything. */
    std::atomic<int> forcedCopy{-1};

    int
    copy(qint64 request, const QString& reference, const QString& destPath, qint64 maxBytes) override {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            const bool pinned = m_holdNext > 0;
            if (pinned) {
                --m_holdNext;
            }
            const int generation = m_aborts;
            ++m_arrived;
            m_changed.notify_all();
            m_changed.wait(lock, [&]() {
                return (!pinned && m_open) || (m_stubborn ? m_released : m_cancelled.count(request) != 0)
                       || (!m_stubborn && m_aborts != generation);
            });
            if (!m_stubborn && m_aborts != generation) {
                return dsd_qt::DecoderHost::DocumentFailed;
            }
        }
        const int forced = forcedCopy.load();
        if (forced >= 0) {
            return forced;
        }
        if (stubborn()) {
            return copyIgnoringStops(request, reference, destPath, maxBytes);
        }
        return DocumentImportTransport::copy(request, reference, destPath, maxBytes);
    }

    void
    cancel(qint64 request) override {
        DocumentImportTransport::cancel(request);
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_cancelled.insert(request);
        }
        m_changed.notify_all();
    }

    bool
    writeFromFile(const QString& path, const QString& reference) override {
        bool aborted = false;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            const int generation = m_aborts;
            ++m_writes;
            m_changed.notify_all();
            m_changed.wait(lock, [&]() { return !m_holdWrites || (m_stubborn ? m_released : m_aborts != generation); });
            aborted = !m_stubborn && m_aborts != generation;
        }
        const bool written = !aborted && DocumentImportTransport::writeFromFile(path, reference);
        endWrite();
        return written;
    }

    /** The copies a stubborn provider finished after their cancel: each destination, and whether it was there then. */
    QList<QPair<QString, bool>>
    lateCopies() {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_lateCopies;
    }

    /** Keeps each save destination the model gives up before writing it (#829). */
    void
    discardWrite(const QString& reference) override {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_discarded.append(reference);
    }

    /** The destinations discarded since the last call, which forgets them. */
    QStringList
    takeDiscarded() {
        const std::lock_guard<std::mutex> lock(m_mutex);
        QStringList taken;
        taken.swap(m_discarded);
        return taken;
    }

    /** The host's abort, which lasts only for the copies and saves held now: one transport serves every test. */
    void
    failHeld() {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            ++m_aborts;
        }
        m_changed.notify_all();
    }

    void
    closeGate() {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_open = false;
        m_arrived = 0;
    }

    void
    openGate() {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_open = true;
        }
        m_changed.notify_all();
    }

    /** Hold the next @p count copies until their request is cancelled. */
    void
    holdNext(int count) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_holdNext = count;
        m_arrived = 0;
    }

    void
    holdWrites(bool on) {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_holdWrites = on;
            m_writes = 0;
            m_writesEnded = 0;
        }
        m_changed.notify_all();
    }

    /** Held copies and saves ignore cancels and aborts until release() (or, for a copy, openGate()). */
    void
    setStubborn(bool on) {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_stubborn = on;
            m_released = false;
        }
        m_changed.notify_all();
    }

    void
    release() {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_released = true;
        }
        m_changed.notify_all();
    }

    /** Wait until @p count copies have reached the gate. */
    bool
    waitArrived(int count) {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_changed.wait_for(lock, std::chrono::seconds(g_stalled ? 0 : 20),
                                  [this, count]() { return m_arrived >= count; });
    }

    /** The saves ended since holdWrites(); waits up to a deadline for @p count of them. */
    int
    writesEnded(int count) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_changed.wait_for(lock, std::chrono::seconds(g_stalled ? 0 : 20),
                           [this, count]() { return m_writesEnded >= count; });
        return m_writesEnded;
    }

    /** The saves started since holdWrites(); waits up to a deadline for @p count of them when @p count > 0. */
    int
    writes(int count = 0) {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (count > 0) {
            m_changed.wait_for(lock, std::chrono::seconds(g_stalled ? 0 : 20),
                               [this, count]() { return m_writes >= count; });
        }
        return m_writes;
    }

  private:
    bool
    stubborn() {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_stubborn;
    }

    /*
     * The copy a provider that ignored the cancel finishes anyway: the production local copy, under a request of its
     * own that nobody cancelled, so the destination really is written.
     */
    int
    copyIgnoringStops(qint64 request, const QString& reference, const QString& destPath, qint64 maxBytes) {
        const qint64 own = -request;
        const int copied = DocumentImportTransport::copy(own, reference, destPath, maxBytes);
        DocumentImportTransport::forget(own);
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cancelled.count(request) != 0) {
            m_lateCopies.append({destPath, QFileInfo::exists(destPath)});
        }
        return copied;
    }

    void
    endWrite() {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            ++m_writesEnded;
        }
        m_changed.notify_all();
    }

    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_open = true;
    int m_holdNext = 0;
    bool m_holdWrites = false;
    bool m_stubborn = false;
    bool m_released = false;
    int m_arrived = 0;
    int m_writes = 0;
    int m_writesEnded = 0;
    int m_aborts = 0;
    std::set<qint64> m_cancelled;
    QList<QPair<QString, bool>> m_lateCopies;
    QStringList m_discarded;
};

/** The transport every model in this test writes through, and the import worker every restore reads on. */
std::shared_ptr<GatedTransport> g_transport;
dsd_qt::ImportService* g_imports = nullptr;

/** A host whose session state, engine check and quit the test sets. Its abort fails the transport's held copies. */
class FakeHost : public dsd_qt::DecoderHost {
  public:
    int quitCalls = 0;
    bool busyEngine = false;

    bool
    isRunning() const override {
        return m_state == Running;
    }

    QString
    statusText() const override {
        return QString();
    }

    bool
    start(const QStringList& argv) override {
        (void)argv;
        return false;
    }

    void
    stop() override {}

    SessionState
    sessionState() const override {
        return m_state;
    }

    void
    setState(SessionState state) {
        m_state = state;
        Q_EMIT sessionStateChanged();
    }

    bool
    quitApp() override {
        ++quitCalls;
        return true;
    }

    bool
    engineBusy() const override {
        return busyEngine;
    }

    /**
     * Fails the transfers held now. Not the base: one host and one transport serve every test, and the base host's
     * abort lasts for the process (the base host's own abort is tested on hosts of its own).
     */
    void
    abortDocumentTransfers() override {
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            ++m_aborts;
        }
        m_changed.notify_all();
        g_transport->failHeld();
    }

    int
    aborts() const {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_aborts;
    }

    /** Wait until the abort count is past @p before (or a deadline passes). */
    bool
    waitForAbort(int before) const {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_changed.wait_for(lock, std::chrono::seconds(g_stalled ? 0 : 20),
                                  [this, before]() { return m_aborts != before; });
    }

  private:
    SessionState m_state = Idle;
    mutable std::mutex m_mutex;
    mutable std::condition_variable m_changed;
    int m_aborts = 0;
};

/** A host with the base quitApp(), which cannot close the app. */
class StayingHost : public dsd_qt::DecoderHost {
  public:
    bool
    isRunning() const override {
        return false;
    }

    QString
    statusText() const override {
        return QString();
    }

    bool
    start(const QStringList& argv) override {
        (void)argv;
        return false;
    }

    void
    stop() override {}
};

/** Every result the model reports. */
struct Results {
    QList<QVariantMap> prepared, finished, inspected;
    int busyChanges = 0, allowedChanges = 0, pendingChanges = 0, cancellableChanges = 0, outcomeChanges = 0,
        flowChanges = 0;

    explicit Results(BackupModel& model) {
        QObject::connect(&model, &BackupModel::exportPrepared, [this](const QVariantMap& r) { prepared.append(r); });
        QObject::connect(&model, &BackupModel::exportFinished, [this](const QVariantMap& r) { finished.append(r); });
        QObject::connect(&model, &BackupModel::inspectFinished, [this](const QVariantMap& r) { inspected.append(r); });
        QObject::connect(&model, &BackupModel::busyChanged, [this]() { ++busyChanges; });
        QObject::connect(&model, &BackupModel::restoreAllowedChanged, [this]() { ++allowedChanges; });
        QObject::connect(&model, &BackupModel::restorePendingChanged, [this]() { ++pendingChanges; });
        QObject::connect(&model, &BackupModel::restoreCancellableChanged, [this]() { ++cancellableChanges; });
        QObject::connect(&model, &BackupModel::startupOutcomeChanged, [this]() { ++outcomeChanges; });
        QObject::connect(&model, &BackupModel::flowActiveChanged, [this]() { ++flowChanges; });
    }

    int
    total() const {
        return static_cast<int>(prepared.size() + finished.size() + inspected.size());
    }
};

/** Run the event loop until @p done or a generous deadline. */
bool
pump_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!g_stalled && !done() && timer.elapsed() < 60000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    }
    QCoreApplication::processEvents();
    if (!done() && !g_stalled) {
        g_stalled = true;
        expect("a wait timed out; later waits only check", false);
    }
    return done();
}

/** Signals one waiting thread once, and lets it wait for that. */
struct Latch {
    std::mutex mutex;
    std::condition_variable changed;
    bool set = false;

    void
    open() {
        {
            const std::lock_guard<std::mutex> lock(mutex);
            set = true;
        }
        changed.notify_all();
    }

    bool
    isOpen() {
        const std::lock_guard<std::mutex> lock(mutex);
        return set;
    }

    /** Wait until open() or @p seconds pass; whether it was opened. */
    bool
    wait(int seconds) {
        std::unique_lock<std::mutex> lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(seconds), [this]() { return set; });
    }
};

/** Let every document read commit and every queued job finish on the worker, then deliver what it posted. */
void
settle(BackupModel& model) {
    expect("the import worker answers its reads", pump_until([]() { return !g_imports->busy(); }));
    expect("the worker finishes its jobs", model.waitForJobs(60000));
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents();
}

/**
 * Let a restore's document read commit, delivering only the import worker's queued calls (none of the model's), then
 * let every job finish on the model's worker: their results stay queued for the event loop.
 */
bool
finish_on_worker(BackupModel& model) {
    QElapsedTimer timer;
    timer.start();
    while (g_imports->busy() && timer.elapsed() < 60000) {
        QCoreApplication::sendPostedEvents(g_imports, QEvent::MetaCall);
        QThread::msleep(1);
    }
    return !g_imports->busy() && model.waitForJobs(60000);
}

#ifndef BACKUP_MODEL_TEST_SANITIZED
/** "Backup restore applied at start" lines seen, one per apply. */
int g_appliedLines = 0;

/**
 * Whether @p line is one the libraries print while this test runs: a key file loaded, a restore applied, a staging
 * refused for want of a directory (test_errors() makes the data root read-only).
 */
bool
expected_log_line(const QByteArray& line) {
    static const QRegularExpression loaded(
        QStringLiteral("^NOTICE: Loaded \\d+ of \\d+ entries \\(hex file\\) from '.*'\\.$"));
    if (line == "Backup restore applied at start") {
        ++g_appliedLines;
        return true;
    }
    if (line == "Backup restore could not be staged: no staging directory") {
        return true;
    }
    return loaded.match(QString::fromUtf8(line)).hasMatch();
}
#endif

/**
 * Run @p body with stderr captured. The log lines it expects are dropped and any other line fails the test; this
 * test's own lines (FAIL, note) bypass the capture (say()), so none waits on the step finishing. Where the platform
 * allows, the capture file is unlinked while still open, so a step that crashes leaves none behind.
 */
void
quietly(const std::function<void()>& body) {
#ifdef BACKUP_MODEL_TEST_SANITIZED
    body();
#else
    dsd_test_capture_stderr capture;
    if (dsd_test_capture_stderr_begin(&capture, "backup_model_log") != 0) {
        expect("stderr is captured", false);
        body();
        return;
    }
    const QString path = QString::fromUtf8(capture.path);
    QFile log(path);
    const bool readable = log.open(QIODevice::ReadOnly);
#ifdef Q_OS_UNIX
    QFile::remove(path); // the open descriptors keep it readable
#endif
    g_realStderr = capture.saved_fd;
    body();
    g_realStderr = -1;
    (void)dsd_test_capture_stderr_end(&capture);
    const QByteArray text = readable ? log.readAll() : QByteArray();
    log.close();
    QFile::remove(path);
    expect("the captured log is read", readable);
    for (const QByteArray& line : text.split('\n')) {
        if (line.isEmpty() || expected_log_line(line)) {
            continue;
        }
        if (line.startsWith("FAIL: ") || line.startsWith("note: ")) {
            say(line);
        } else {
            say("FAIL: unexpected output: " + line);
            g_failures++;
        }
    }
#endif
}

dsd_backup_kdf_params
fast_kdf() {
    dsd_backup_kdf_params kdf{};
    kdf.log2_n = 14;
    kdf.r = 8;
    kdf.p = 1;
    return kdf;
}

QString
example(const char* name) {
    return QStringLiteral(DSD_NEO_TEST_EXAMPLES_DIR "/") + QLatin1String(name);
}

QString
root() {
    return dsd_qt::json_store_root();
}

QString
at(const QString& relative) {
    return root() + QLatin1Char('/') + relative;
}

QString
cache_dir() {
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/backup");
}

bool
write_file(const QString& path, const QByteArray& contents) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

QByteArray
read_file(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool
guarded(const QString& path, bool strictlyBelow) {
    const QString base = root();
    const bool baseOk = base.size() > 1 && QDir::isAbsolutePath(base) && QDir::cleanPath(base) == base
                        && base.contains(QLatin1String(kRootMarker));
    const bool pathOk = !path.isEmpty() && QDir::isAbsolutePath(path) && QDir::cleanPath(path) == path
                        && ((!strictlyBelow && path == base) || path.startsWith(base + QLatin1Char('/')));
    if (!(baseOk && pathOk)) {
        expect(QStringLiteral("only the isolated data root is removed: '%1'").arg(path), false);
    }
    return baseOk && pathOk;
}

/** The one way this test removes a directory tree: a clean absolute path equal to or below the isolated data root. */
void
remove_tree(const QString& path) {
    if (guarded(path, false)) {
        QDir(path).removeRecursively();
    }
}

/** Entries of the export cache folder. */
QStringList
cache_entries() {
    return QDir(cache_dir()).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
}

/** Staging directories left in the data root. */
QStringList
staging_dirs() {
    return QDir(root()).entryList({QStringLiteral("restore-staging-*")},
                                  QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
}

/* ---- the configuration ---- */

QString
import_path(dsd_qt::ImportedFilesModel& library, const QString& source, const QString& name, const QString& type) {
    const QVariantMap result = dsd_test_import_named_and_wait(library, source, name, type);
    expect("fixture import succeeds", result.value("ok").toBool());
    return result.value("path").toString();
}

struct Library {
    QString groups, keys, chan, targets;
};

Library
import_library(FakeHost& host) {
    Library lib;
    dsd_qt::ImportedFilesModel library(&host);
    lib.groups = import_path(library, example("group.csv"), "group.csv", "group");
    lib.keys = import_path(library, example("multi_key_hex.csv"), "keys.csv", "keysHex");
    QTemporaryDir source;
    expect("write channel bundle fixture",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(source.filePath("map.csv"), "tg_dec,keyid_hex\n123,02\n")
               && write_file(source.filePath("channels.csv"),
                             "channel,frequency_hz,mode,keys_hex_csv,options\n1,461000000,dmr,keys.csv,"
                             "--dmr-tg-key-csv 'map.csv'\n"));
    QVariantMap result = dsd_test_import_and_wait(library, source.filePath("channels.csv"), "chan");
    expect("channel bundle imports", result.value("ok").toBool());
    lib.chan = result.value("path").toString();
    expect("write target bundle fixture",
           write_file(source.filePath("tkeys.csv"), "id,value\n01,ABCDEF0123\n")
               && write_file(source.filePath("tmap.csv"),
                             "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,tkeys.csv\n")
               && write_file(source.filePath("targets.csv"),
                             "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                             "one,p25-trunk,851012500,tmap.csv,250,,\n"));
    result = dsd_test_import_and_wait(library, source.filePath("targets.csv"), "trunkTargets");
    expect("target bundle imports", result.value("ok").toBool());
    lib.targets = result.value("path").toString();
    return lib;
}

/** A profile whose keys the model compiles into decryption/<uid>/. */
QVariantMap
managed_profile(const QString& uid) {
    const QVariantMap key{{"uid", uid + "-key"},
                          {"label", "Dispatch"},
                          {"keyId", 17},
                          {"kind", "aes128"},
                          {"material", "00112233445566778899aabbccddeeff"}};
    return {{"uid", uid}, {"label", uid}, {"protocol", "p25"}, {"mode", "automatic"}, {"keys", QVariantList{key}}};
}

/** The configuration a backup is made of, built by the real models in an empty data root. */
void
build_configuration(FakeHost& host) {
    const Library lib = import_library(host);
    dsd_qt::SavedSystemsModel systems;
    expect("add trunked system", systems.add({{"name", "Metro"},
                                              {"sourceType", "usb"},
                                              {"freqMhz", "851.0125"},
                                              {"decodeFlag", "-ft"},
                                              {"trunking", true},
                                              {"chanCsvPath", lib.chan},
                                              {"groupCsvPath", lib.groups},
                                              {"keyCsvPath", lib.keys},
                                              {"keyCsvHex", true}}));
    expect("add replay system",
           systems.add({{"name", "Replay"}, {"sourceType", "file"}, {"filePath", at("recordings/capture.wav")}}));
    const QString systemUid = systems.get(0).value("uid").toString();
    dsd_qt::ScanListsModel scans;
    expect("add scan list",
           scans.add({{"name", "Patrol"},
                      {"groupCsvPath", lib.groups},
                      {"entries", QVariantList{QVariantMap{{"kind", "system"}, {"systemUid", systemUid}}}}}));
    expect("add target scan list",
           scans.add({{"name", "Targets"}, {"targetSource", "csv"}, {"targetsCsvPath", lib.targets}}));
    dsd_qt::DecryptionProfilesModel profiles;
    profiles.setReferences(&systems, &scans);
    expect("save CSV profile", profiles
                                   .saveProfile({{"uid", "csv-keys"},
                                                 {"label", "CSV keys"},
                                                 {"protocol", "p25"},
                                                 {"mode", "automatic"},
                                                 {"keySource", "csv"},
                                                 {"legacyCsvPath", lib.keys},
                                                 {"legacyCsvHex", true}})
                                   .value("ok")
                                   .toBool());
    expect("save managed-key profile", profiles.saveProfile(managed_profile("managed")).value("ok").toBool());
    {
        dsd_qt::SignalSearchModel search(&host, nullptr);
        QVariantMap range = search.defaultRange();
        range.insert("name", "Marine");
        expect("save search range", search.saveRange(-1, range).isEmpty() && search.ranges().size() == 2);
        expect("avoid 156800000", dsd_app_signal_search_permanent_avoid(156800000U) >= DSD_APP_SEARCH_AVOID_ADDED);
        expect("avoid 162550000", dsd_app_signal_search_permanent_avoid(162550000U) >= DSD_APP_SEARCH_AVOID_ADDED);
    }
    // A gain past the range Settings edits (an older build stored any number): a backup carries it as stored.
    expect("write settings", dsd_qt::AppPrefs::replacePortable(
                                 {{"decode/extraArgs", "-Z"}, {"rr/username", "scanner"}, {"tuner/gainDb", "60"}}));
}

/** What fresh models load from the data root, plus the files, the settings and the avoid list. */
struct Captured {
    QVariantList systems, scans, library, profiles, ranges;
    QMap<QString, QByteArray> files;
    QVariantMap prefs;
    std::vector<uint32_t> avoids;
};

Captured
capture(FakeHost& host) {
    Captured c;
    dsd_qt::ImportedFilesModel library(&host);
    for (int i = 0; i < library.rowCount(); ++i) {
        c.library.append(library.get(i));
    }
    dsd_qt::SavedSystemsModel systems;
    for (int i = 0; i < systems.rowCount(); ++i) {
        c.systems.append(systems.get(i));
    }
    dsd_qt::ScanListsModel scans;
    for (int i = 0; i < scans.rowCount(); ++i) {
        c.scans.append(scans.get(i));
    }
    dsd_qt::DecryptionProfilesModel profiles;
    for (const QVariant& entry : profiles.entries()) {
        QVariantMap row = entry.toMap();
        row.remove("runtimeRef"); // issued again at every load of a stored row without one
        c.profiles.append(row);
    }
    dsd_qt::SignalSearchModel search(&host, nullptr);
    c.ranges = search.ranges();
    c.avoids.resize(DSD_SEARCH_MAX_AVOIDS);
    c.avoids.resize(dsd_app_signal_search_avoids_get(c.avoids.data(), c.avoids.size()));
    QDirIterator it(at("imports"), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        c.files.insert(path, read_file(path));
    }
    c.prefs = dsd_qt::AppPrefs::readPortable();
    return c;
}

/** Everything a restore replaces is gone, as on a phone the app was just installed on. */
void
wipe_configuration() {
    dsd_app_signal_search_store_close();
    remove_tree(root());
    QDir().mkpath(root());
    expect("clear settings", dsd_qt::AppPrefs::replacePortable({}));
}

/* ---- export ---- */

/** Export the current configuration into @p document through the model; the exportPrepared result. */
QVariantMap
export_to(FakeHost& host, const QString& document) {
    BackupModel model(&host, g_imports, g_transport, {});
    model.setKdfParams(fast_kdf());
    Results results(model);
    model.prepareExport(kPass);
    expect("export prepares", pump_until([&]() { return results.prepared.size() == 1; }));
    const QVariantMap prepared = results.prepared.value(0);
    model.saveExport(QUrl::fromLocalFile(document).toString());
    expect("export saves", pump_until([&]() { return results.finished.size() == 1; })
                               && results.finished.value(0).value("ok").toBool());
    return prepared;
}

void
test_export(FakeHost& host, const QString& document) {
    BackupModel model(&host, g_imports, g_transport, {});
    model.setKdfParams(fast_kdf());
    Results results(model);
    expect("nothing is busy at first", !model.busy() && model.restoreAllowed() && !model.restorePending());
    expect("the minimum passphrase length", model.minPassphraseLength() == 8);
    expect("no last result at first", model.lastResult().isEmpty());
    model.prepareExport(kPass);
    expect("busy while preparing", model.busy() && !model.restoreAllowed() && results.busyChanges == 1);
    expect("nothing is reported synchronously", results.total() == 0);
    expect("the export is prepared", pump_until([&]() { return results.prepared.size() == 1; }));
    const QVariantMap prepared = results.prepared.value(0);
    const QVariantMap summary = prepared.value("summary").toMap();
    expect("the export succeeded", prepared.value("ok").toBool() && prepared.value("error").toString().isEmpty());
    expect("the export counts the configuration",
           summary.value("systems").toInt() == 2 && summary.value("scanLists").toInt() == 2
               && summary.value("libraryFiles").toInt() == 4 && summary.value("profiles").toInt() == 2
               && summary.value("ranges").toInt() == 2 && summary.value("avoids").toInt() == 2
               && summary.value("recordingsToChoose").toInt() == 1 && summary.value("appExtraArgs").toBool());
    expect("the export lists what it left out",
           prepared.value("notIncluded").toStringList() == summary.value("notIncluded").toStringList());
    expect("the export read every file",
           prepared.contains("unreadable") && prepared.value("unreadable").toStringList().isEmpty());
    expect("idle once prepared", !model.busy() && model.restoreAllowed());
    expect("a prepared export is no card result", model.lastResult().isEmpty());
    const QStringList temp = cache_entries();
    expect("one sealed file waits in the cache",
           temp.size() == 1 && temp.value(0).endsWith(".dsdbak")
               && read_file(cache_dir() + "/" + temp.value(0)).startsWith("DSDNEOBK"));
    expect("the sealed file is private", dsd_test_qt_owner_only(cache_dir() + "/" + temp.value(0)));

    model.saveExport(QUrl::fromLocalFile(document).toString());
    expect("busy while saving", model.busy());
    model.cancel();
    expect("saving is not cancellable", model.busy());
    expect("the export is saved", pump_until([&]() { return results.finished.size() == 1; }));
    const QVariantMap finished = results.finished.value(0);
    expect("the save succeeded", finished.value("ok").toBool() && finished.value("error").toString().isEmpty());
    expect("the save carries the export's summary and omissions",
           finished.value("summary").toMap().value("systems").toInt() == 2
               && finished.value("notIncluded") == prepared.value("notIncluded"));
    expect("the document holds the sealed backup", read_file(document).startsWith("DSDNEOBK"));
    expect("the cache file is gone", cache_entries().isEmpty());
    expect("the card shows the save",
           model.lastResult().value("action") == "saveExport" && model.lastResult().value("ok").toBool());
    expect("a save that ran left its document to the transport's write", g_transport->takeDiscarded().isEmpty());
    model.saveExport(QUrl::fromLocalFile(document).toString());
    expect("nothing is left to save", pump_until([&]() { return results.finished.size() == 2; })
                                          && !results.finished.value(1).value("ok").toBool()
                                          && results.finished.value(1).value("error") == "Io");
    expect("a save refused with nothing prepared hands its document back (#829)",
           g_transport->takeDiscarded() == QStringList{QUrl::fromLocalFile(document).toString()});
}

/* ---- restore ---- */

QVariantMap
inspect(BackupModel& model, Results& results, const QString& document, const QString& passphrase = kPass) {
    const int before = static_cast<int>(results.inspected.size());
    model.inspectRestore(document, passphrase);
    expect("the inspection reports", pump_until([&]() { return results.inspected.size() == before + 1; }));
    return results.inspected.value(before);
}

void
test_round_trip(FakeHost& host, const QString& document, const Captured& before) {
    wipe_configuration();
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        const QVariantMap inspected = inspect(model, results, document);
        const QVariantMap summary = inspected.value("summary").toMap();
        expect("the backup inspects", inspected.value("ok").toBool() && inspected.value("error").toString().isEmpty());
        expect("the inspection counts the backup",
               summary.value("systems").toInt() == 2 && summary.value("scanLists").toInt() == 2
                   && summary.value("libraryFiles").toInt() == 4 && summary.value("profiles").toInt() == 2
                   && summary.value("ranges").toInt() == 2 && summary.value("recordingsToChoose").toInt() == 1
                   && summary.value("appExtraArgs").toBool() && summary.value("createdAt").toLongLong() > 0
                   && !summary.value("app").toString().isEmpty() && summary.contains("systemsWithExtraArgs")
                   && summary.contains("notIncluded"));
        expect("the card shows the inspection", model.lastResult().value("action") == "inspectRestore");
        expect("the backup waits unconfirmed",
               dsd_qt::backup::pending_exists() && !dsd_qt::backup::pending_committed());
        expect("no staging directory or cache file is left", staging_dirs().isEmpty() && cache_entries().isEmpty());
        expect("nothing live changed before the commit", !QFileInfo::exists(at("saved_systems.json")));
        const QVariantMap commit = model.commitRestore();
        expect("the commit closes the app", commit.value("ok").toBool() && commit.value("quitting").toBool()
                                                && commit.value("error").toString().isEmpty());
        expect("quitApp is called once", host.quitCalls == 1);
        expect("the restore is confirmed and waits", dsd_qt::backup::pending_committed() && model.restorePending());
        expect("a confirmed restore can be cancelled until it applies",
               model.restoreCancellable() && results.cancellableChanges == 1);
    }
    // Issue #899: a squelch default chosen on this device before the restore, which the backup does not carry.
    dsd_qt::AppPrefs().setSquelch(QStringLiteral("auto+20"));
    // The next start.
    const ApplyResult applied = dsd_qt::backup::apply_pending_restore({});
    expect("the restore applies at the next start", applied.outcome == ApplyOutcome::Applied);
    const Captured after = capture(host);
    expect("library rows are identical", after.library == before.library);
    QVariantList systems = before.systems;
    QVariantMap replay = systems.value(1).toMap();
    replay.insert("filePath", QString()); // a backup never carries recordings
    systems.replace(1, replay);
    expect("saved systems are identical but the recording", after.systems == systems);
    expect("scan lists are identical", after.scans == before.scans);
    expect("profiles are identical", after.profiles == before.profiles);
    expect("profiles are compiled again", QFileInfo(at("decryption/managed")).isDir());
    expect("search ranges are identical", after.ranges == before.ranges);
    expect("the avoid list is identical", after.avoids == before.avoids);
    expect("files are byte-identical", after.files == before.files && after.files.size() >= 4);
    expect("settings are identical", after.prefs == before.prefs);
    expect("a restored out-of-range gain keeps its stored value and reads as 49 dB",
           after.prefs.value("tuner/gainDb").toString() == "60" && dsd_qt::AppPrefs().gainDb() == 49);
    expect("a backup with no squelch default (an older one) restores Noise +10 over the device's choice",
           !after.prefs.contains("radio/squelch") && dsd_qt::AppPrefs().squelch() == QStringLiteral("noise+10"));
    dsd_app_signal_search_store_close();

    // The outcome card, from the apply in this process and from the result file at a later start.
    {
        BackupModel model(&host, g_imports, g_transport, applied);
        const QVariantMap outcome = model.startupOutcome();
        expect("the outcome of this start's apply", outcome.value("kind") == "applied"
                                                        && outcome.value("systems").toInt() == 2
                                                        && outcome.value("recordingsToChoose").toInt() == 1
                                                        && outcome.value("message").toString().isEmpty());
    }
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        expect("the outcome read from the result file",
               model.startupOutcome().value("kind") == "applied"
                   && model.startupOutcome().value("libraryFiles").toInt() == 4);
        model.acknowledgeStartupOutcome();
        expect("acknowledging clears the outcome and the file",
               model.startupOutcome().value("kind").toString().isEmpty() && results.outcomeChanges == 1
                   && !QFileInfo::exists(at(kResultFile)));
    }
    {
        BackupModel model(&host, g_imports, g_transport, {});
        expect("an acknowledged outcome stays gone",
               model.startupOutcome().value("kind").toString().isEmpty() && model.startupOutcome().contains("kind"));
    }
}

void
test_session_guards(FakeHost& host, const QString& document) {
    BackupModel model(&host, g_imports, g_transport, {});
    model.setKdfParams(fast_kdf());
    Results results(model);

    host.setState(dsd_qt::DecoderHost::Running);
    expect("no restore while listening", !model.restoreAllowed() && results.allowedChanges == 1);
    QVariantMap inspected = inspect(model, results, document);
    expect("inspecting is refused while a session runs",
           !inspected.value("ok").toBool() && inspected.value("error") == "SessionActive");
    expect("a refused inspection stages nothing",
           !dsd_qt::backup::pending_exists() && staging_dirs().isEmpty() && !model.busy());

    model.prepareExport(kPass);
    expect("exporting works during a session", pump_until([&]() { return results.prepared.size() == 1; })
                                                   && results.prepared.value(0).value("ok").toBool());
    model.discardExport();
    expect("a discarded export leaves no file", cache_entries().isEmpty());

    host.setState(dsd_qt::DecoderHost::Idle);
    expect("restore allowed once idle", model.restoreAllowed() && results.allowedChanges == 2);
    inspected = inspect(model, results, document);
    expect("the backup inspects when idle", inspected.value("ok").toBool());

    const int quits = host.quitCalls;
    // A refused commit keeps the staged restore, unconfirmed, for the screen to retry or the user to cancel.
    const auto kept = [&model]() {
        return dsd_qt::backup::pending_exists() && !dsd_qt::backup::pending_committed() && !model.restorePending();
    };
    host.setState(dsd_qt::DecoderHost::Starting);
    QVariantMap commit = model.commitRestore();
    expect("commit refused once a session starts", !commit.value("ok").toBool() && !commit.value("quitting").toBool()
                                                       && commit.value("error") == "SessionActive" && kept());
    host.setState(dsd_qt::DecoderHost::Stopping);
    commit = model.commitRestore();
    expect("commit refused while a session is still stopping",
           !commit.value("ok").toBool() && commit.value("error") == "SessionActive" && kept());
    host.setState(dsd_qt::DecoderHost::Idle);
    host.busyEngine = true;
    commit = model.commitRestore();
    expect("commit refused while the engine is busy",
           !commit.value("ok").toBool() && commit.value("error") == "SessionActive" && kept());
    expect("no quit for a refused commit", host.quitCalls == quits);
    host.busyEngine = false;
    commit = model.commitRestore();
    expect("commit succeeds when idle",
           commit.value("ok").toBool() && commit.value("quitting").toBool() && dsd_qt::backup::pending_committed());
    commit = model.commitRestore();
    expect("quitApp is asked once",
           commit.value("ok").toBool() && commit.value("quitting").toBool() && host.quitCalls == quits + 1);
    expect("clean up the committed restore", dsd_qt::backup::discard_pending());
}

void
test_staying_host(const QString& document) {
    StayingHost host;
    BackupModel model(&host, g_imports, g_transport, {});
    Results results(model);
    expect("the backup inspects", inspect(model, results, document).value("ok").toBool());
    const QVariantMap commit = model.commitRestore();
    expect("a host that cannot quit keeps the app open", commit.value("ok").toBool()
                                                             && !commit.value("quitting").toBool()
                                                             && commit.value("error").toString().isEmpty());
    expect("the restore waits for a reopen",
           model.restorePending() && results.pendingChanges == 1 && dsd_qt::backup::pending_committed());

    model.inspectRestore(document, kPass);
    expect("a waiting restore starts no inspection", !model.busy());
    const QVariantMap again =
        pump_until([&]() { return results.inspected.size() == 2; }) ? results.inspected.value(1) : QVariantMap();
    expect("a waiting restore refuses another inspection",
           !again.value("ok").toBool() && again.value("error") == "RestorePending" && staging_dirs().isEmpty()
               && dsd_qt::backup::pending_committed());

    const QVariantMap discarded = model.discardRestore();
    expect("discarding removes it", discarded.value("ok").toBool() && discarded.value("discarded").toBool()
                                        && discarded.value("error").toString().isEmpty());
    expect("nothing waits any more",
           !model.restorePending() && results.pendingChanges == 2 && !dsd_qt::backup::pending_exists());
}

/** Whether this process is refused writes into a read-only directory (not, as root). */
bool
permissions_enforced(const QString& dir) {
    DsdTestDeniedAccess readOnly(dir, DsdTestDeniedAccess::Access::Write);
    expect("a folder is made read-only", readOnly.applied());
    QFile probe(dir + "/probe");
    const bool refused = !probe.open(QIODevice::WriteOnly);
    probe.close();
    expect("the folder is writable again", readOnly.restore());
    QFile::remove(dir + "/probe");
    return refused;
}

void
test_discard_failures(const QString& document) {
    StayingHost host;
    BackupModel model(&host, g_imports, g_transport, {});
    Results results(model);
    expect("the backup inspects", inspect(model, results, document).value("ok").toBool());
    expect("commit", model.commitRestore().value("ok").toBool() && model.restorePending());
    const QString pending = at("restore-pending");
    if (!permissions_enforced(pending)) {
        say("note: directory permissions are not enforced; discard failures skipped");
        expect("clean up", dsd_qt::backup::discard_pending());
        return;
    }

    DsdTestDeniedAccess pendingLock(pending, DsdTestDeniedAccess::Access::Write);
    QVariantMap discarded = model.discardRestore();
    expect("the restore's folder is locked and unlocked", pendingLock.applied() && pendingLock.restore());
    expect("a marker that stays: nothing was removed and the restore still applies",
           !discarded.value("ok").toBool() && !discarded.value("discarded").toBool() && discarded.value("error") == "Io"
               && model.restorePending() && dsd_qt::backup::pending_committed());

    DsdTestDeniedAccess filesLock(pending + "/files", DsdTestDeniedAccess::Access::Write);
    discarded = model.discardRestore();
    expect("the restore's files are locked and unlocked", filesLock.applied() && filesLock.restore());
    expect("files that stay: the restore is discarded but not fully removed",
           !discarded.value("ok").toBool() && discarded.value("discarded").toBool() && discarded.value("error") == "Io"
               && !model.restorePending() && dsd_qt::backup::pending_exists() && !dsd_qt::backup::pending_committed());
    expect("clean up", dsd_qt::backup::discard_pending() && !dsd_qt::backup::pending_exists());
}

/** @p sealed with the header byte at @p offset set to @p value. */
QByteArray
with_header_byte(QByteArray sealed, int offset, char value) {
    expect("the sealed backup is long enough to edit", offset < sealed.size());
    if (offset < sealed.size()) {
        sealed[offset] = value;
    }
    return sealed;
}

void
test_errors(FakeHost& host, const QString& document, const QString& scratch) {
    BackupModel model(&host, g_imports, g_transport, {});
    model.setKdfParams(fast_kdf());
    Results results(model);
    const QByteArray sealed = read_file(document);

    struct Case {
        const char* name;
        QString document;
        QString passphrase;
        const char* error;
    };

    const QString bad = scratch + "/bad.dsdbak";
    const QString large = scratch + "/large.dsdbak";
    {
        QFile file(large);
        expect("write an oversized document",
               file.open(QIODevice::WriteOnly) && file.resize(dsd_qt::backup::kMaxSealedBytes + 1));
    }
    const QList<Case> cases{
        {"wrong passphrase", document, "a wrong passphrase", "WrongPassphrase"},
        {"too short to be the passphrase", document, "short", "WrongPassphrase"},
        {"empty passphrase", document, "", "WrongPassphrase"},
        {"not a backup", example("group.csv"), kPass, "NotBackup"},
        {"oversized document", large, kPass, "TooLarge"},
        {"missing document", scratch + "/missing.dsdbak", kPass, "Io"},
        {"newer format", bad, kPass, "NewerVersion"},
        {"format version 0", bad, kPass, "Damaged"},
        {"cut one byte short", bad, kPass, "Damaged"},
        {"unusable key parameters", bad, kPass, "Damaged"},
        {"tampered ciphertext", bad, kPass, "WrongPassphrase"},
    };
    for (const Case& c : cases) {
        if (QString(c.name) == "newer format") {
            expect("write a newer format", write_file(bad, with_header_byte(sealed, 9, 2)));
        } else if (QString(c.name) == "format version 0") {
            expect("write format version 0", write_file(bad, with_header_byte(sealed, 9, 0)));
        } else if (QString(c.name) == "cut one byte short") {
            expect("write a cut backup", write_file(bad, sealed.left(sealed.size() - 1)));
        } else if (QString(c.name) == "unusable key parameters") {
            expect("write bad key parameters", write_file(bad, with_header_byte(sealed, 11, 30)));
        } else if (QString(c.name) == "tampered ciphertext") {
            expect(
                "write tampered ciphertext",
                write_file(bad, with_header_byte(sealed, 70,
                                                 static_cast<char>((sealed.size() > 70 ? sealed.at(70) : 0) ^ 0x01))));
        }
        const QVariantMap result = inspect(model, results, c.document, c.passphrase);
        expect(QStringLiteral("%1 → %2 (got %3)").arg(c.name, c.error, result.value("error").toString()),
               !result.value("ok").toBool() && result.value("error") == c.error);
        expect(QStringLiteral("%1 leaves nothing").arg(c.name), !model.busy() && !dsd_qt::backup::pending_exists()
                                                                    && staging_dirs().isEmpty()
                                                                    && cache_entries().isEmpty());
    }

    // This phone, not the document: no place to copy it to, or to stage it in, a copy it could not write or read
    // back, is StagingFailed, never the document read failure (Io) the screen blames the file for.
    const struct {
        int copy;
        const char* error;
        const char* what;
    } copies[] = {
        {dsd_qt::DecoderHost::DocumentLocalFailed, "StagingFailed", "a copy this phone could not write"},
        {dsd_qt::DecoderHost::DocumentCopied, "StagingFailed", "a copy reported but not readable back"},
        {dsd_qt::DecoderHost::DocumentFailed, "Io", "a document that could not be read"},
    };

    for (const auto& c : copies) {
        g_transport->forcedCopy.store(c.copy);
        const QVariantMap copied = inspect(model, results, document);
        g_transport->forcedCopy.store(-1);
        expect(QStringLiteral("%1 → %2 (got %3)").arg(c.what, c.error, copied.value("error").toString()),
               !copied.value("ok").toBool() && copied.value("error") == c.error);
    }
    const QString cache = cache_dir();
    expect("the cache folder is the isolated one", cache.contains(QLatin1String(kRootMarker)));
    if (cache.contains(QLatin1String(kRootMarker))) {
        expect("a file where the cache folder goes", QDir(cache).removeRecursively() && write_file(cache, "x"));
        QVariantMap blocked = inspect(model, results, document);
        expect("no cache folder → StagingFailed",
               !blocked.value("ok").toBool() && blocked.value("error") == "StagingFailed");
        expect("remove the blocking file", QFile::remove(cache) && QDir().mkpath(cache));
    }
    const QString dataRoot = root();
    DsdTestDeniedAccess readOnly(dataRoot, DsdTestDeniedAccess::Access::Write);
    expect("the data root is made read-only", readOnly.applied());
    QFile probe(dataRoot + "/probe");
    if (probe.open(QIODevice::WriteOnly)) {
        probe.close();
        expect("the data root is writable again", readOnly.restore());
        QFile::remove(probe.fileName());
        say("note: directory permissions are not enforced; staging failure case skipped");
    } else {
        const QVariantMap unstaged = inspect(model, results, document);
        expect("a data root staging cannot write to → StagingFailed",
               !unstaged.value("ok").toBool() && unstaged.value("error") == "StagingFailed");
    }
    expect("the data root is writable again", readOnly.restore());
    expect("a staging failure leaves nothing", staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());

    model.setFreeBytes([](const QString&) { return qint64{1024}; });
    QVariantMap result = inspect(model, results, document);
    expect("short storage → NoSpace", !result.value("ok").toBool() && result.value("error") == "NoSpace"
                                          && staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());
    model.setFreeBytes([](const QString&) { return qint64{-1}; });
    result = inspect(model, results, document);
    expect("unknown free space is no shortage", result.value("ok").toBool());
    expect("the card shows the last inspection",
           model.lastResult().value("action") == "inspectRestore" && model.lastResult().value("ok").toBool());
    expect("clean up", model.discardRestore().value("ok").toBool());

    model.prepareExport("seven77");
    expect("a short export passphrase is refused",
           pump_until([&]() { return results.prepared.size() == 1; })
               && results.prepared.value(0).value("error") == "PassphraseTooShort" && cache_entries().isEmpty());
    expect("the card shows the refusal", model.lastResult().value("action") == "prepareExport"
                                             && model.lastResult().value("error") == "PassphraseTooShort");
}

void
test_busy_refusals(FakeHost& host, const QString& document) {
    BackupModel model(&host, g_imports, g_transport, {});
    model.setKdfParams(fast_kdf());
    Results results(model);
    g_transport->closeGate();
    model.inspectRestore(document, kPass);
    expect("the inspection holds at the copy", g_transport->waitArrived(1));
    expect("busy: no restore allowed", model.busy() && !model.restoreAllowed());
    model.prepareExport(kPass);
    (void)g_transport->takeDiscarded();
    model.saveExport(QStringLiteral("/nonexistent"));
    expect("a save refused while busy hands its document back (#829)",
           g_transport->takeDiscarded() == QStringList{QStringLiteral("/nonexistent")});
    model.inspectRestore(document, kPass);
    const QVariantMap commit = model.commitRestore();
    expect("commit refused while busy", !commit.value("ok").toBool() && commit.value("error") == "Busy");
    expect("refusals arrive after the call returns", results.total() == 0);
    expect("refusals are queued", pump_until([&]() { return results.total() == 3; }));
    expect("each refusal says Busy", results.prepared.value(0).value("error") == "Busy"
                                         && results.finished.value(0).value("error") == "Busy"
                                         && results.inspected.value(0).value("error") == "Busy");
    expect("the running job is untouched", model.busy());
    g_transport->openGate();
    expect("the held inspection finishes", pump_until([&]() { return results.inspected.size() == 2; })
                                               && results.inspected.value(1).value("ok").toBool());
    expect("clean up", model.discardRestore().value("ok").toBool());
}

void
test_cancelled_export(FakeHost& host, const QString& document) {
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.setKdfParams(fast_kdf());
        Results results(model);
        model.prepareExport(kPass);
        expect("the export finishes on the worker", model.waitForJobs(60000));
        expect("its file exists before its result arrives", cache_entries().size() == 1);
        model.cancel();
        expect("cancelling frees the model", !model.busy() && model.restoreAllowed());
        settle(model);
        expect("a cancelled export's late result is dropped", results.total() == 0);
        expect("a cancelled export leaves no file", cache_entries().isEmpty());
    }
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.setKdfParams(fast_kdf());
        Results results(model);
        g_transport->closeGate();
        model.inspectRestore(document, kPass);
        expect("the inspection holds at the copy", g_transport->waitArrived(1));
        model.cancel();
        model.prepareExport(kPass); // its read is on the import worker, so this runs at once
        model.cancel();
        g_transport->openGate();
        settle(model);
        expect("cancelled jobs report nothing", results.total() == 0);
        expect("cancelled jobs leave nothing",
               cache_entries().isEmpty() && staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());
    }
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.setKdfParams(fast_kdf());
        Results results(model);
        model.prepareExport(kPass);
        model.cancel();
        settle(model);
        expect("an export cancelled at once reports nothing and leaves nothing",
               results.total() == 0 && cache_entries().isEmpty());
        model.prepareExport(kPass);
        expect("an export after a cancelled one", pump_until([&]() { return results.prepared.size() == 1; })
                                                      && results.prepared.value(0).value("ok").toBool());
        model.prepareExport(kPass);
        expect("a second export", pump_until([&]() { return results.prepared.size() == 2; }));
        expect("a new export replaces the unsaved one", cache_entries().size() == 1);
        model.discardExport();
        expect("discarding at the picker removes the file", cache_entries().isEmpty());
        model.prepareExport(kPass);
        expect("an export left unsaved",
               pump_until([&]() { return results.prepared.size() == 3; }) && cache_entries().size() == 1);
    }
    expect("the model removes an unsaved export when it goes", cache_entries().isEmpty());
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.setKdfParams(fast_kdf());
        model.prepareExport(kPass);
        expect("an export finishes on the worker", model.waitForJobs(60000) && cache_entries().size() == 1);
    }
    expect("going with a finished export's result undelivered leaves no file", cache_entries().isEmpty());
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.setKdfParams(fast_kdf());
        model.prepareExport(kPass);
        expect("an export finishes on the worker", model.waitForJobs(60000) && cache_entries().size() == 1);
        model.cancel();
    }
    expect("going with a cancelled export's result undelivered leaves no file", cache_entries().isEmpty());
}

/** The pending restore's staged summary. */
QVariantMap
pending_summary() {
    return QJsonDocument::fromJson(read_file(at("restore-pending/manifest.json")))
        .object()
        .value("summary")
        .toObject()
        .toVariantMap();
}

void
test_cancelled_inspect(FakeHost& host, const QString& older, const QString& newer) {
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        model.inspectRestore(older, kPass);
        expect("the inspection finishes on the worker", finish_on_worker(model));
        expect("its staging exists before its result arrives", staging_dirs().size() == 1);
        model.cancel();
        settle(model);
        expect("a cancelled inspection's late result is dropped", results.total() == 0);
        expect("it removes only its own staging", staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());
    }
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        model.inspectRestore(older, kPass);
        expect("the older inspection finishes on the worker", finish_on_worker(model));
        model.cancel();
        model.inspectRestore(newer, kPass);
        expect("the newer inspection finishes on the worker", finish_on_worker(model));
        expect("both stagings exist", staging_dirs().size() == 2);
        settle(model);
        expect("only the newer inspection reports",
               results.inspected.size() == 1 && results.inspected.value(0).value("ok").toBool()
                   && results.inspected.value(0).value("summary").toMap().value("systems").toInt() == 2);
        expect("the newer staging is the pending restore", dsd_qt::backup::pending_exists()
                                                               && pending_summary().value("systems").toInt() == 2
                                                               && staging_dirs().isEmpty());
        expect("clean up", model.discardRestore().value("ok").toBool());
    }
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        g_transport->closeGate();
        model.inspectRestore(older, kPass);
        expect("the older inspection holds at the copy", g_transport->waitArrived(1));
        model.cancel();
        model.inspectRestore(newer, kPass);
        expect("the newer inspection is busy", model.busy());
        g_transport->openGate();
        settle(model);
        expect("a job cancelled on the worker reports nothing",
               results.inspected.size() == 1 && results.inspected.value(0).value("ok").toBool());
        expect("the newer restore is pending and nothing else is left", pending_summary().value("systems").toInt() == 2
                                                                            && staging_dirs().isEmpty()
                                                                            && cache_entries().isEmpty());
        expect("clean up", model.discardRestore().value("ok").toBool());
    }
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        g_transport->closeGate();
        model.inspectRestore(older, kPass);
        expect("the inspection holds at the copy", g_transport->waitArrived(1));
        const QVariantMap discarded = model.discardRestore();
        expect("discarding cancels an inspection that would stage", discarded.value("ok").toBool() && !model.busy());
        g_transport->openGate();
        settle(model);
        expect("the discarded inspection stages nothing",
               results.total() == 0 && staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());
    }
}

/*
 * #831 B4: Cancel during the document read answers at once, and the next restore runs. The held read ends only on its
 * cancel (a provider read that never returns by itself); before the fix the cancel could not reach it, so the next
 * restore queued behind it on the model's worker and never reported.
 */
void
test_cancel_during_read(FakeHost& host, const QString& document) {
    BackupModel model(&host, g_imports, g_transport, {});
    Results results(model);
    g_transport->holdNext(1);
    model.inspectRestore(document, kPass);
    expect("the read holds", g_transport->waitArrived(1));
    model.cancel();
    expect("the cancel answers at once", !model.busy() && model.restoreAllowed());
    const QVariantMap next = inspect(model, results, document);
    expect("the next restore runs", next.value("ok").toBool() && results.inspected.size() == 1);
    expect("clean up", model.discardRestore().value("ok").toBool());
    expect("the cancelled read leaves nothing",
           pump_until([]() { return !g_imports->busy(); }) && cache_entries().isEmpty() && staging_dirs().isEmpty());
}

/*
 * #831 B4: the restore's copy is in the job's own cache file, with the document's bytes, once the read's commit has
 * returned, and stays there until the inspection reads it (the inspection is held on purpose). The cache and the data
 * root are separate folders here; both are on the test's one temporary volume, so this cannot tell a copy staged and
 * moved across from one written in place: what it guards is the job file outliving the commit.
 */
void
test_job_file_outlives_the_read(FakeHost& host, const QString& document) {
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    const QByteArray cacheHome = qgetenv("XDG_CACHE_HOME");
    QTemporaryDir separate;
    expect("a separate cache folder", separate.isValid() && qputenv("XDG_CACHE_HOME", separate.path().toUtf8()));
    expect("the cache is on a root of its own",
           cache_dir().startsWith(separate.path() + "/") && !root().startsWith(separate.path() + "/"));
#endif
    Latch held;
    Latch released;
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        model.setInspectionHold([&]() {
            held.open();
            released.wait(60);
        });
        model.inspectRestore(document, kPass);
        expect("the read commits", pump_until([]() { return !g_imports->busy(); }));
        expect("the inspection holds before it reads the copy", held.wait(20));
        const QStringList copies = cache_entries();
        expect("the job's copy waits in the cache",
               copies.size() == 1 && copies.value(0).endsWith(".in")
                   && read_file(cache_dir() + "/" + copies.value(0)) == read_file(document));
        released.open();
        expect("the inspection reads it", pump_until([&]() { return results.inspected.size() == 1; })
                                              && results.inspected.value(0).value("ok").toBool());
        expect("and removes it", cache_entries().isEmpty());
        expect("clean up", model.discardRestore().value("ok").toBool());
    }
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    qputenv("XDG_CACHE_HOME", cacheHome);
#endif
}

/* #831 B4: with the import worker gone (the app is closing) an inspection is refused, as a read that cannot run. */
void
test_import_worker_gone(FakeHost& host, const QString& document) {
    auto imports = std::make_unique<dsd_qt::ImportService>(g_transport);
    BackupModel model(&host, imports.get(), g_transport, {});
    Results results(model);
    imports.reset();
    const QVariantMap refused = inspect(model, results, document);
    expect("no import worker: the inspection is refused (Io)",
           !refused.value("ok").toBool() && refused.value("error") == "Io" && !model.busy());
    expect("no import worker: nothing is left", cache_entries().isEmpty() && staging_dirs().isEmpty());
}

void
test_teardown_with_undelivered_inspections(FakeHost& host, const QString& document) {
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.inspectRestore(document, kPass);
        expect("an inspection finishes on the worker", finish_on_worker(model) && staging_dirs().size() == 1);
    }
    expect("going with a finished inspection's result undelivered leaves no staging",
           staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.inspectRestore(document, kPass);
        expect("an inspection finishes on the worker", finish_on_worker(model) && staging_dirs().size() == 1);
        model.cancel();
    }
    expect("going with a cancelled inspection's result undelivered leaves no staging",
           staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());
}

/** A backup sealed under a passphrase shorter than today's minimum still opens with it. */
void
test_short_real_passphrase(FakeHost& host, const QString& scratch) {
    auto built = dsd_qt::backup::backup_build_archive(dsd_qt::backup::backup_take_snapshot(), nullptr);
    int status = -100;
    const QByteArray sealed = dsd_qt::backup::backup_seal(built.archive, "short7", fast_kdf(), &status);
    DSD_SECURE_ZERO(built.archive.data(), static_cast<size_t>(built.archive.size()));
    const QString document = scratch + "/short.dsdbak";
    expect("seal under a short passphrase", status == DSD_BACKUP_OK && write_file(document, sealed));
    BackupModel model(&host, g_imports, g_transport, {});
    Results results(model);
    const QVariantMap wrong = inspect(model, results, document, "short8");
    expect("another short passphrase is wrong", wrong.value("error") == "WrongPassphrase");
    const QVariantMap opened = inspect(model, results, document, "short7");
    expect("the backup's own short passphrase opens it", opened.value("ok").toBool());
    expect("clean up", model.discardRestore().value("ok").toBool());
}

/* Issue #828: a store that cannot be read refuses the export by name: at the check the screen runs before it asks for
 * a passphrase, and again when the export reads the store, for a file that became unreadable in between. Nothing is
 * sealed or left in the cache. */
void
test_unreadable_store_refuses(FakeHost& host) {
    const QString lists = at("scan_lists.json");
    const QByteArray good = read_file(lists);
    BackupModel model(&host, g_imports, g_transport, {});
    model.setKdfParams(fast_kdf());
    Results results(model);
    expect("unreadable lists: the check passes while it reads", model.checkExport().value("ok").toBool());
    expect("unreadable lists: a passing check is no card result", model.lastResult().isEmpty());
    expect("unreadable lists: damaged", !good.isEmpty() && write_file(lists, "[{\"torn"));
    const QVariantMap checked = model.checkExport();
    expect("unreadable lists: the check names it",
           !checked.value("ok").toBool() && checked.value("error") == "Unreadable"
               && checked.value("unreadable").userType() == QMetaType::QStringList
               && checked.value("unreadable").toStringList() == QStringList{"scan_lists.json"});
    expect("unreadable lists: the card shows the check's refusal",
           model.lastResult().value("action") == "prepareExport" && model.lastResult().value("error") == "Unreadable");
    expect("unreadable lists: the check starts nothing", !model.busy() && cache_entries().isEmpty());
    // Damaged after the screen's check passed: the export reads it again.
    model.prepareExport(kPass);
    expect("unreadable lists: reported", pump_until([&]() { return results.prepared.size() == 1; }));
    const QVariantMap refused = results.prepared.value(0);
    expect("unreadable lists: refused by name",
           !refused.value("ok").toBool() && refused.value("error") == "Unreadable"
               && refused.value("unreadable").toStringList() == QStringList{"scan_lists.json"});
    expect("unreadable lists: the names are a string list",
           refused.value("unreadable").userType() == QMetaType::QStringList);
    expect("unreadable lists: no summary", refused.value("summary").toMap().isEmpty());
    expect("unreadable lists: nothing sealed", cache_entries().isEmpty() && !model.busy());
    expect("unreadable lists: the card shows it",
           model.lastResult().value("action") == "prepareExport" && model.lastResult().value("error") == "Unreadable");
    expect("unreadable lists: readable again", write_file(lists, good));
    expect("unreadable lists: the check passes again", model.checkExport().value("ok").toBool());
    model.prepareExport(kPass);
    expect("unreadable lists: then exported",
           pump_until([&]() { return results.prepared.size() == 2; }) && results.prepared.value(1).value("ok").toBool()
               && results.prepared.value(1).value("unreadable").toStringList().isEmpty());
    model.discardExport();
}

/** Whoever reacts to busy turning false sees the job's outcome already in place. */
void
test_idle_after_outcome(FakeHost& host, const QString& document, const QString& scratch) {
    BackupModel model(&host, g_imports, g_transport, {});
    model.setKdfParams(fast_kdf());
    Results results(model);

    // What was in place each time busy turned false: the card's result and whether a restore is pending.
    struct Idle {
        QVariantMap lastResult;
        bool pending = false;
    };

    QList<Idle> idles;
    bool saveOnIdle = false;
    QObject::connect(&model, &BackupModel::busyChanged, [&]() {
        if (model.busy()) {
            return;
        }
        idles.append({model.lastResult(), dsd_qt::backup::pending_exists()});
        if (saveOnIdle) {
            // A flow that opens the save picker as soon as busy drops can save straight away.
            saveOnIdle = false;
            model.saveExport(QUrl::fromLocalFile(scratch + "/idle.dsdbak").toString());
        }
    });

    const QVariantMap inspected = inspect(model, results, document);
    expect("an inspection is staged", inspected.value("ok").toBool());
    expect("one idle, with the inspection's restore pending and on the card",
           idles.size() == 1 && idles.value(0).pending && idles.value(0).lastResult.value("action") == "inspectRestore"
               && idles.value(0).lastResult.value("ok").toBool());

    idles.clear();
    saveOnIdle = true;
    model.prepareExport(kPass);
    expect("an export prepared and saved from the idle handler",
           pump_until([&]() { return results.finished.size() == 1; }) && results.finished.value(0).value("ok").toBool()
               && results.prepared.size() == 1 && results.prepared.value(0).value("ok").toBool());
    expect("one idle per step, the save's showing it on the card",
           idles.size() == 2 && idles.value(1).lastResult.value("action") == "saveExport"
               && idles.value(1).lastResult.value("ok").toBool());
    expect("the saved export is in its document", read_file(scratch + "/idle.dsdbak").startsWith("DSDNEOBK"));

    g_transport->closeGate();
    model.inspectRestore(document, kPass);
    expect("an inspection holds at the copy", g_transport->waitArrived(1));
    idles.clear();
    const QVariantMap discarded = model.discardRestore();
    expect("discarding cancels it and removes the pending restore", discarded.value("ok").toBool());
    expect("one idle, with the pending restore already gone", idles.size() == 1 && !idles.value(0).pending);
    g_transport->openGate();
    settle(model);
}

/** #782: the Android app's teardown times this destructor, which waits for its worker pool. */
void
test_destructor_marks_its_teardown_stage(FakeHost& host) {
    TeardownCapture::lines().clear();
    { BackupModel model(&host, g_imports, g_transport, {}); }
    expect("no teardown marker while markers are off", TeardownCapture::lines().isEmpty());
    {
        const TeardownCapture capture;
        { BackupModel model(&host, g_imports, g_transport, {}); }
        expect("~BackupModel marks its teardown stage",
               TeardownCapture::lines()
                   == QStringList({QStringLiteral("teardown: ~BackupModel started"),
                                   QStringLiteral("teardown: ~BackupModel took 7 ms")}));
    }
}

/** The model's teardown stops a copy a document provider holds instead of waiting for it. */
void
test_teardown_stops_a_held_copy(FakeHost& host, const QString& document) {
    const int before = host.aborts();
    {
        BackupModel idle(&host, g_imports, g_transport, {});
        (void)idle;
    }
    expect("an idle model's teardown leaves the host's copies alone", host.aborts() == before);
    g_transport->closeGate();
    const int aborts = host.aborts();
    std::mutex mutex;
    std::condition_variable changed;
    bool ended = false;
    std::thread safety;
    QElapsedTimer timer;
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.inspectRestore(document, kPass);
        expect("the inspection holds inside the copy", g_transport->waitArrived(1));
        // Opens the gate after a while, so a teardown that waits for the copy still ends this test.
        safety = std::thread([&]() {
            std::unique_lock<std::mutex> lock(mutex);
            if (!changed.wait_for(lock, std::chrono::seconds(5), [&]() { return ended; })) {
                g_transport->openGate();
            }
        });
        timer.start();
    }
    const qint64 elapsed = timer.elapsed();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        ended = true;
    }
    changed.notify_all();
    safety.join();
    g_transport->openGate();
    expect("the model asks the host to stop its copies", host.aborts() == aborts + 1);
    expect(QStringLiteral("teardown does not wait for the held copy (%1 ms)").arg(elapsed), elapsed < 2000);
    expect("an aborted inspection leaves nothing", pump_until([]() { return !g_imports->busy(); })
                                                       && staging_dirs().isEmpty() && cache_entries().isEmpty()
                                                       && !dsd_qt::backup::pending_exists());
}

/*
 * #831 B4: a stuck read and a stuck save (a provider that ignores cancel and abort) cannot hold the app's close. The
 * read runs on the import worker, which the model never waits for; the save holds the model's own worker, which the
 * model waits for only ImportService::kStopWaitMs, then leaves behind. Both end later without the model (the sanitizer
 * builds check that they touch nothing of it): the read writes its copy anyway, which is removed, and the save writes
 * its document, then removes its own export file. Before the fix the teardown waited for the save with no bound; the
 * safety thread releases it after 15 s, so that shows as a failed bound, not a hang.
 */
void
test_teardown_leaves_stuck_transfers(FakeHost& host, const QString& document, const QString& scratch) {
    g_transport->setStubborn(true);
    const QString saved = scratch + "/stuck.dsdbak";
    const int warnings = g_leftBehind.load();
    QString exported;
    Latch ended;
    std::thread safety;
    QElapsedTimer timer;
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.setKdfParams(fast_kdf());
        Results results(model);
        g_transport->holdNext(1);
        model.inspectRestore(document, kPass);
        expect("stuck: the read holds", g_transport->waitArrived(1));
        model.cancel();
        expect("stuck: the cancel answers at once", !model.busy());
        model.prepareExport(kPass);
        expect("stuck: an export prepares beside the stuck read", pump_until([&]() {
                                                                      return results.prepared.size() == 1;
                                                                  }) && results.prepared.value(0).value("ok").toBool());
        exported = cache_dir() + "/" + cache_entries().filter(QStringLiteral(".dsdbak")).value(0);
        g_transport->holdWrites(true);
        model.saveExport(QUrl::fromLocalFile(saved).toString());
        expect("stuck: the save holds", g_transport->writes(1) == 1);
        safety = std::thread([&]() {
            if (!ended.wait(15)) {
                g_transport->release();
            }
        });
        timer.start();
    }
    const qint64 elapsed = timer.elapsed();
    ended.open();
    safety.join();
    // The upper bound only proves the wait is bounded: a loaded or sanitized runner can be slow to wake.
    expect(QStringLiteral("stuck: teardown waits about kStopWaitMs for the save, then returns (%1 ms)").arg(elapsed),
           elapsed >= dsd_qt::ImportService::kStopWaitMs - 100
               && elapsed < qint64{dsd_qt::ImportService::kStopWaitMs} * 4);
    expect("stuck: the teardown says it left a job behind", g_leftBehind.load() == warnings + 1);
    expect("stuck: the read is still running", g_imports->busy());
    expect("stuck: the save still owns its export file", QFileInfo::exists(exported));
    g_transport->release();
    expect("stuck: the left-behind save ends", g_transport->writesEnded(1) == 1);
    expect("stuck: and writes its document", read_file(saved).startsWith("DSDNEOBK"));
    expect("stuck: and removes its export file", pump_until([&]() { return !QFileInfo::exists(exported); }));
    expect("stuck: the left-behind read ends", pump_until([]() { return !g_imports->busy(); }));
    const QList<QPair<QString, bool>> late = g_transport->lateCopies();
    expect("stuck: the read wrote its copy after the cancel",
           late.size() == 1 && late.value(0).second && late.value(0).first.endsWith(".in"));
    expect("stuck: and its copy is removed", !late.isEmpty() && !QFileInfo::exists(late.value(0).first));
    expect("stuck: nothing is left",
           cache_entries().isEmpty() && staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());
    QFile::remove(saved);
    g_transport->holdWrites(false);
    g_transport->setStubborn(false);
}

/*
 * #831 B4: the teardown's abort stops a save a provider holds (one that honours the abort), so the model returns at
 * once, not after ImportService::kStopWaitMs, and leaves nothing behind: no document, no export file, no worker.
 */
void
test_teardown_aborts_a_held_save(FakeHost& host, const QString& scratch) {
    const QString saved = scratch + "/aborted.dsdbak";
    const int warnings = g_leftBehind.load();
    const int aborts = host.aborts();
    QString exported;
    QElapsedTimer timer;
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.setKdfParams(fast_kdf());
        Results results(model);
        model.prepareExport(kPass);
        expect("held save: the export prepares", pump_until([&]() { return results.prepared.size() == 1; })
                                                     && results.prepared.value(0).value("ok").toBool());
        exported = cache_dir() + "/" + cache_entries().filter(QStringLiteral(".dsdbak")).value(0);
        g_transport->holdWrites(true);
        model.saveExport(QUrl::fromLocalFile(saved).toString());
        expect("held save: the save holds", g_transport->writes(1) == 1);
        timer.start();
    }
    const qint64 elapsed = timer.elapsed();
    expect("held save: the teardown aborts it", host.aborts() == aborts + 1 && g_transport->writesEnded(1) == 1);
    expect(QStringLiteral("held save: teardown returns well within kStopWaitMs (%1 ms)").arg(elapsed),
           elapsed < dsd_qt::ImportService::kStopWaitMs / 2);
    expect("held save: no job is left behind", g_leftBehind.load() == warnings);
    expect("held save: no document is written, and its export file goes",
           !QFileInfo::exists(saved) && !QFileInfo::exists(exported));
    g_transport->holdWrites(false);
}

/*
 * #831 B4: a save queued behind a running job when the model goes never starts: teardown removes its source and
 * discards its destination (a Download-folder row, #829), as nothing will write it. Before the fix the teardown waited
 * for every queued job, so the save ran.
 */
void
test_teardown_drops_an_unstarted_save(FakeHost& host, const QString& document, const QString& scratch) {
    const QString saved = scratch + "/never.dsdbak";
    const QString reference = QUrl::fromLocalFile(saved).toString();
    const int aborts = host.aborts();
    Latch held;
    QString exported;
    (void)g_transport->takeDiscarded();
    g_transport->holdWrites(false);
    {
        BackupModel model(&host, g_imports, g_transport, {});
        model.setKdfParams(fast_kdf());
        Results results(model);
        model.prepareExport(kPass);
        expect("unstarted: the export prepares", pump_until([&]() { return results.prepared.size() == 1; })
                                                     && results.prepared.value(0).value("ok").toBool());
        exported = cache_dir() + "/" + cache_entries().filter(QStringLiteral(".dsdbak")).value(0);
        // The inspection holds on the worker until the teardown's abort.
        model.setInspectionHold([&]() {
            held.open();
            host.waitForAbort(aborts);
        });
        model.inspectRestore(document, kPass);
        expect("unstarted: an inspection holds on the worker", pump_until([&]() { return held.isOpen(); }));
        model.cancel();
        model.saveExport(reference);
        expect("unstarted: the save waits behind it", model.busy() && g_transport->writes() == 0);
    }
    expect("unstarted: the save never ran", g_transport->writes() == 0 && !QFileInfo::exists(saved));
    expect("unstarted: its source is gone", !QFileInfo::exists(exported));
    expect("unstarted: its destination is discarded", g_transport->takeDiscarded() == QStringList{reference});
    expect("unstarted: nothing is left",
           cache_entries().isEmpty() && staging_dirs().isEmpty() && !dsd_qt::backup::pending_exists());
}

#ifdef Q_OS_LINUX
/** How far the process has read into the open file @p path (its descriptor's offset), or -1 when it is not open. */
qint64
open_file_offset(const QString& path) {
    const QStringList fds = QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::AllEntries | QDir::System);
    for (const QString& fd : fds) {
        if (QFileInfo(QStringLiteral("/proc/self/fd/") + fd).symLinkTarget() != path) {
            continue;
        }
        const QByteArray info = read_file(QStringLiteral("/proc/self/fdinfo/") + fd);
        for (const QByteArray& line : info.split('\n')) {
            if (line.startsWith("pos:")) {
                return line.mid(4).trimmed().toLongLong();
            }
        }
    }
    return -1;
}

/** Run @p copy on a thread, abort @p host once it has read 1 MiB of @p source, and check what is left. */
void
abort_mid_stream(const QString& what, StayingHost& host, const QString& source, const QString& destination,
                 const std::function<bool()>& copy) {
    std::atomic<int> copied{-1};
    std::thread worker([&]() { copied.store(copy() ? 1 : 0); });
    QElapsedTimer timer;
    timer.start();
    qint64 offset = -1;
    while (copied.load() < 0 && (offset = open_file_offset(source)) < (1 << 20) && timer.elapsed() < 30000) {}
    const bool midStream = copied.load() < 0 && offset >= (1 << 20);
    host.abortDocumentTransfers();
    worker.join();
    expect(what + ": aborted while copying", midStream);
    expect(what + ": the copy fails", copied.load() == 0);
    expect(what + ": no destination is left",
           !QFileInfo::exists(destination)
               && QDir(QFileInfo(destination).path())
                      .entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)
                      .isEmpty());
}
#endif

/** The base host's abort stops a copy in the middle, leaves nothing behind, and lasts. */
void
test_base_host_abort(const QString& scratch) {
#ifdef Q_OS_LINUX
    const QString source = QFileInfo(scratch).canonicalFilePath() + "/big.bin";
    {
        QFile file(source);
        expect("write a large sparse source", file.open(QIODevice::WriteOnly) && file.resize(2LL << 30));
    }
    QDir().mkpath(scratch + "/out1");
    QDir().mkpath(scratch + "/out2");
    StayingHost toDocument;
    const QString document = scratch + "/out1/backup.dsdbak";
    abort_mid_stream("copy into a document", toDocument, source, document,
                     [&]() { return toDocument.copyFileToDocument(source, document); });
    // The backup's save goes through the host's document transport (#831), which the host's abort reaches too.
    StayingHost saver;
    const std::shared_ptr<dsd_qt::DocumentImportTransport> saves = saver.importTransport();
    const QString saved = scratch + "/out2/backup.dsdbak";
    abort_mid_stream("a save through the transport", saver, source, saved,
                     [&]() { return saves->writeFromFile(source, saved); });
    expect("write a small source", write_file(scratch + "/small.bin", "small"));
    expect("an aborted host copies nothing afterwards",
           !toDocument.copyFileToDocument(scratch + "/small.bin", scratch + "/out1/later")
               && !saves->writeFromFile(scratch + "/small.bin", scratch + "/out2/later")
               && !QFileInfo::exists(scratch + "/out1/later") && !QFileInfo::exists(scratch + "/out2/later"));
    StayingHost fresh;
    expect("another host still copies", fresh.copyFileToDocument(scratch + "/small.bin", scratch + "/out1/fresh")
                                            && read_file(scratch + "/out1/fresh") == "small");
    QFile::remove(source);
#else
    (void)scratch;
#endif
}

void
write_result_file(const QString& outcome, const QString& reason, int systems) {
    const QJsonObject file{{"outcome", outcome}, {"reason", reason}, {"summary", QJsonObject{{"systems", systems}}}};
    expect("write a result file", write_file(at(kResultFile), QJsonDocument(file).toJson()));
}

void
test_startup_outcome(FakeHost& host, const QString& document) {
    write_result_file("stuck", "Restore couldn't finish. Free up storage and reopen DSD-neo", 3);
    {
        BackupModel model(&host, g_imports, g_transport, {});
        const QVariantMap outcome = model.startupOutcome();
        expect("a stuck outcome from the file",
               outcome.value("kind") == "stuck" && outcome.value("systems").toInt() == 3
                   && outcome.value("message") == "Restore couldn't finish. Free up storage and reopen DSD-neo");
    }
    {
        ApplyResult failed;
        failed.outcome = ApplyOutcome::Failed;
        failed.reason = "Nothing was changed";
        BackupModel model(&host, g_imports, g_transport, failed);
        expect("this start's outcome wins over an older file",
               model.startupOutcome().value("kind") == "failed"
                   && model.startupOutcome().value("message") == "Nothing was changed");
        model.acknowledgeStartupOutcome();
        expect("acknowledging removes the older file too", !QFileInfo::exists(at(kResultFile)));
    }
    write_result_file("bogus", "x", 1);
    {
        BackupModel model(&host, g_imports, g_transport, {});
        expect("an unknown outcome in the file shows nothing",
               model.startupOutcome().value("kind").toString().isEmpty());
        model.acknowledgeStartupOutcome();
    }
    {
        // A committed restore the busy engine deferred.
        StayingHost staying;
        BackupModel committer(&staying, g_imports, g_transport, {});
        Results results(committer);
        expect("inspect", inspect(committer, results, document).value("ok").toBool());
        expect("commit", committer.commitRestore().value("ok").toBool());
    }
    ApplyResult deferred;
    deferred.outcome = ApplyOutcome::Deferred;
    deferred.reason = "The decoder was busy, so the restore waits for the next start";
    deferred.summary = {{"systems", 2}, {"recordingsToChoose", 1}};
    BackupModel model(&host, g_imports, g_transport, deferred);
    Results results(model);
    expect("a deferred outcome", model.startupOutcome().value("kind") == "deferred"
                                     && model.startupOutcome().value("message") == deferred.reason
                                     && model.startupOutcome().value("recordingsToChoose").toInt() == 1);
    expect("a deferred restore waits", model.restorePending());
    const QVariantMap discarded = model.discardDeferredRestore();
    expect("the deferred restore is discarded", discarded.value("ok").toBool() && discarded.value("discarded").toBool()
                                                    && !dsd_qt::backup::pending_exists() && !model.restorePending());
    expect("and its card is gone",
           model.startupOutcome().value("kind").toString().isEmpty() && results.outcomeChanges == 1);
}

/** Inspect @p document and commit it through a host that cannot quit, as a start that deferred it would leave it. */
void
commit_document(const QString& document) {
    StayingHost staying;
    BackupModel model(&staying, g_imports, g_transport, {});
    Results results(model);
    expect("the backup inspects", inspect(model, results, document).value("ok").toBool());
    BackupModel unconfirmed(&staying, g_imports, g_transport, {});
    expect("an unconfirmed restore does not wait", !unconfirmed.restorePending());
    expect("the restore commits", model.commitRestore().value("ok").toBool());
}

void
test_pending_at_start(const QString& document) {
    StayingHost host;
    {
        BackupModel model(&host, g_imports, g_transport, {});
        expect("nothing waits, so nothing can be cancelled", !model.restorePending() && !model.restoreCancellable());
    }
    commit_document(document);
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        expect("a restore an earlier start left committed waits from the start", model.restorePending());
        expect("and can be cancelled", model.restoreCancellable());
        const QVariantMap discarded = model.discardRestore();
        expect("discarding it clears it", discarded.value("ok").toBool() && discarded.value("discarded").toBool()
                                              && !model.restorePending() && results.pendingChanges == 1
                                              && !dsd_qt::backup::pending_exists());
        expect("and nothing is left to cancel", !model.restoreCancellable() && results.cancellableChanges == 1);
    }

    // The apply got as far as a complete journal, then stopped (stuck, or deferred on resuming it).
    commit_document(document);
    const QString journal = at("restore-pending/journal/COMPLETE");
    expect("mark the journal complete", write_file(journal, QByteArray()));
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        expect("an apply part-way through waits", model.restorePending());
        expect("an apply part-way through is not offered for cancelling", !model.restoreCancellable());
        const QVariantMap refused = model.discardRestore();
        expect("an apply part-way through cannot be discarded, and says so",
               !refused.value("ok").toBool() && !refused.value("discarded").toBool()
                   && refused.value("error") == "RestoreInProgress" && model.restorePending()
                   && results.pendingChanges == 0 && dsd_qt::backup::pending_committed());
        expect("its deferred card discards nothing either",
               model.discardDeferredRestore().value("error") == "RestoreInProgress" && model.restorePending());
        expect("still not cancellable, and nothing announced",
               !model.restoreCancellable() && results.cancellableChanges == 0);
    }
    expect("clean up",
           QFile::remove(journal) && dsd_qt::backup::discard_pending() && !dsd_qt::backup::pending_exists());
}

/**
 * A library file this phone cannot read leaves its row out of the restore, not the whole backup: the inspection counts
 * and lists it for the confirmation, and so does the outcome of the start that applies it.
 */
void
test_unreadable_library_row(FakeHost& host, const QString& scratch) {
    wipe_configuration();
    build_configuration(host);
    QString targets, name;
    for (const auto& value : dsd_qt::json_store_load_array("imported_files.json")) {
        if (value.toObject().value("type") == "trunkTargets") {
            targets = value.toObject().value("path").toString();
            name = value.toObject().value("name").toString();
        }
    }
    expect("break the target list on disk", !targets.isEmpty() && write_file(targets, "not,a,target,list\n"));
    const QString document = scratch + "/unreadable.dsdbak";
    expect("the export carries it as it is", export_to(host, document).value("ok").toBool());
    wipe_configuration();
    const QString line = name + ": couldn't be read on this phone";
    {
        BackupModel model(&host, g_imports, g_transport, {});
        Results results(model);
        const QVariantMap inspected = inspect(model, results, document);
        const QVariantMap summary = inspected.value("summary").toMap();
        expect("a backup with an unreadable library file still inspects", inspected.value("ok").toBool());
        expect("the inspection leaves the row out and says so",
               summary.value("libraryFiles").toInt() == 3
                   && summary.value("notIncluded").toStringList().contains(line));
        expect("the restore commits", model.commitRestore().value("ok").toBool());
    }
    const ApplyResult applied = dsd_qt::backup::apply_pending_restore({});
    expect("the rest applies", applied.outcome == ApplyOutcome::Applied);
    BackupModel model(&host, g_imports, g_transport, applied);
    const QVariantMap outcome = model.startupOutcome();
    expect("the start that applies it lists it too",
           outcome.value("libraryFiles").toInt() == 3 && outcome.value("notIncluded").toStringList().contains(line));
    model.acknowledgeStartupOutcome();
    dsd_app_signal_search_store_close();
}

/** Properties (type, name, notify), invokables and signals (return type and signature) a meta-object adds. */
QStringList
qml_surface(const QMetaObject& meta) {
    QStringList surface;
    for (int i = meta.propertyOffset(); i < meta.propertyCount(); ++i) {
        const QMetaProperty property = meta.property(i);
        surface.append(QStringLiteral("property %1 %2 %3%4")
                           .arg(QLatin1String(property.typeName()), QLatin1String(property.name()),
                                property.isWritable() ? QStringLiteral("writable ") : QString(),
                                property.hasNotifySignal()
                                    ? QStringLiteral("notify %1").arg(QLatin1String(property.notifySignal().name()))
                                    : QStringLiteral("constant")));
    }
    for (int i = meta.methodOffset(); i < meta.methodCount(); ++i) {
        const QMetaMethod method = meta.method(i);
        const bool signal = method.methodType() == QMetaMethod::Signal;
        if (!signal && method.methodType() != QMetaMethod::Method) {
            continue; // slots are the model's own plumbing
        }
        surface.append(QStringLiteral("%1 %2 %3")
                           .arg(signal ? QStringLiteral("signal") : QStringLiteral("invokable"),
                                QLatin1String(method.typeName()), QLatin1String(method.methodSignature())));
    }
    surface.sort();
    return surface;
}

void
test_recorder_parity() {
    const QStringList model = qml_surface(BackupModel::staticMetaObject);
    const QStringList recorder = qml_surface(BackupRecorder::staticMetaObject);
    expect("the model publishes a QML surface", model.size() > 20);
    for (const QString& entry : model) {
        expect(QStringLiteral("the QML tests' backup stand-in has: %1").arg(entry), recorder.contains(entry));
    }
    for (const QString& entry : recorder) {
        expect(QStringLiteral("the model has the stand-in's: %1").arg(entry), model.contains(entry));
    }
}

void
test_sweep(FakeHost& host) {
    expect("write leftovers", write_file(cache_dir() + "/old.dsdbak", "x") && write_file(cache_dir() + "/old.in", "y")
                                  && write_file(at("restore-staging-old/files/imports/a.csv"), "z"));
    expect("write a pending restore", write_file(at("restore-pending/manifest.json"), "{}"));
    {
        BackupModel model(&host, g_imports, g_transport, {});
        expect("construction sweeps leftover exports and stagings",
               cache_entries().isEmpty() && staging_dirs().isEmpty());
        expect("a pending restore is not a leftover", dsd_qt::backup::pending_exists());
    }
    expect("clean up", dsd_qt::backup::discard_pending());
    expect("a non-staging directory is never discarded as staging",
           !dsd_qt::backup::discard_staging(at("restore-pending")) && !dsd_qt::backup::discard_staging(root()));
    expect("write a staging dir", write_file(at("restore-staging-x/a"), "z"));
    expect("a staging dir is discarded", dsd_qt::backup::discard_staging(at("restore-staging-x"))
                                             && staging_dirs().isEmpty()
                                             && dsd_qt::backup::discard_staging(at("restore-staging-x")));
}

void
test_small_things(FakeHost& host) {
    BackupModel model(&host, g_imports, g_transport, {});
    Results results(model);
    const QString name = model.suggestedFileName();
    expect("the suggested name",
           name == QStringLiteral("dsd-neo-backup-%1.dsdbak").arg(dsd_qt::realtimeCurrentDate().toString(Qt::ISODate))
               && QRegularExpression("^dsd-neo-backup-\\d{4}-\\d{2}-\\d{2}\\.dsdbak$").match(name).hasMatch());
    model.setFlowActive(true);
    model.setFlowActive(true);
    expect("flow active", model.flowActive() && results.flowChanges == 1);
    model.setFlowActive(false);
    expect("flow inactive", !model.flowActive() && results.flowChanges == 2);
}

/** Whether any file below @p dir holds @p needle. */
bool
any_file_holds(const QString& dir, const QByteArray& needle) {
    QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        if (read_file(it.next()).contains(needle)) {
            return true;
        }
    }
    return false;
}

void
test_passphrase_written_nowhere(const QString& scratch) {
    // Every folder the app keeps files in here: its settings' (which holds the others where the environment names them,
    // on Linux) and the ones the platform gives it.
    const QSettings settings(QSettings::IniFormat, QSettings::UserScope, QCoreApplication::organizationName(),
                             QCoreApplication::applicationName());
    QStringList dirs{QDir::cleanPath(QFileInfo(settings.fileName()).absolutePath() + "/.."), scratch};
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    expect("the settings' folder is the isolated one", dirs.first() == qEnvironmentVariable("XDG_DATA_HOME"));
#endif
    for (const auto location : {QStandardPaths::AppDataLocation, QStandardPaths::AppLocalDataLocation,
                                QStandardPaths::AppConfigLocation, QStandardPaths::CacheLocation}) {
        dirs.append(QStandardPaths::writableLocation(location));
    }
    expect("the data root holds the configuration", QFileInfo(at("saved_systems.json")).isFile());
    const QString passphrase = QString::fromLatin1(kPass);
    const QByteArray utf16(reinterpret_cast<const char*>(passphrase.utf16()), passphrase.size() * 2);
    for (const QString& dir : std::as_const(dirs)) {
        expect(QStringLiteral("the passphrase is written nowhere under %1").arg(dir),
               !dir.isEmpty() && !any_file_holds(dir, QByteArray(kPass)) && !any_file_holds(dir, utf16));
    }
}

} // namespace

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QLatin1String(kRootMarker)
                                         + QString::number(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (dataDir != root()) {
        DSD_FPRINTF(stderr, "the data root is not the app data directory\n");
        return 1;
    }
    remove_tree(dataDir);
    QDir().mkpath(dataDir);

    g_previousHandler = qInstallMessageHandler(count_left_behind);
    g_transport = std::make_shared<GatedTransport>();
    {
        auto imports = std::make_unique<dsd_qt::ImportService>(g_transport);
        g_imports = imports.get();
        FakeHost host;
        QTemporaryDir scratch;
        const QString full = scratch.filePath("full.dsdbak");
        const QString older = scratch.filePath("older.dsdbak");
        Captured before;
        quietly([&]() {
            build_configuration(host);
            before = capture(host);
        });
        quietly([&]() { test_export(host, full); });
        quietly([&]() {
            dsd_qt::SavedSystemsModel systems;
            expect("drop a system", systems.remove(1) && systems.rowCount() == 1);
            expect("export the older configuration",
                   export_to(host, older).value("summary").toMap().value("systems").toInt() == 1);
        });
        quietly([&]() { test_round_trip(host, full, before); });
        quietly([&]() { test_session_guards(host, full); });
        quietly([&]() { test_staying_host(full); });
        quietly([&]() { test_discard_failures(full); });
        quietly([&]() { test_errors(host, full, scratch.path()); });
        quietly([&]() { test_short_real_passphrase(host, scratch.path()); });
        quietly([&]() { test_unreadable_store_refuses(host); });
        quietly([&]() { test_busy_refusals(host, full); });
        quietly([&]() { test_cancelled_export(host, full); });
        quietly([&]() { test_cancelled_inspect(host, older, full); });
        quietly([&]() { test_cancel_during_read(host, full); });
        quietly([&]() { test_job_file_outlives_the_read(host, full); });
        quietly([&]() { test_import_worker_gone(host, full); });
        quietly([&]() { test_teardown_with_undelivered_inspections(host, full); });
        quietly([&]() { test_idle_after_outcome(host, full, scratch.path()); });
        quietly([&]() { test_teardown_stops_a_held_copy(host, full); });
        quietly([&]() { test_teardown_leaves_stuck_transfers(host, full, scratch.path()); });
        quietly([&]() { test_teardown_aborts_a_held_save(host, scratch.path()); });
        quietly([&]() { test_teardown_drops_an_unstarted_save(host, full, scratch.path()); });
        quietly([&]() { test_destructor_marks_its_teardown_stage(host); });
        quietly([&]() { test_base_host_abort(scratch.path()); });
        quietly([&]() { test_startup_outcome(host, full); });
        quietly([&]() { test_pending_at_start(full); });
        quietly([&]() { test_unreadable_library_row(host, scratch.path()); });
        quietly([&]() { test_recorder_parity(); });
        quietly([&]() { test_sweep(host); });
        quietly([&]() { test_small_things(host); });
        test_passphrase_written_nowhere(scratch.path());
        g_imports = nullptr;
    }
    dsd_app_signal_search_store_close();
#ifndef BACKUP_MODEL_TEST_SANITIZED
    expect("each of the two applies logs once", g_appliedLines == 2);
#endif

    remove_tree(dataDir);
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "OK\n");
    return 0;
}
