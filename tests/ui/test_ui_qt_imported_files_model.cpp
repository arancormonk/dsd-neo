// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Unit tests: the Qt frontend's imported-files layer — the ImportedFilesModel library the wizard and imports screen
 * share: imports copied and checked on the import worker (unique names, atomic replace, bundles) and committed on the
 * Qt thread. Registered only when the Qt frontend is enabled (DSD_ENABLE_QT_UI), since these link Qt. */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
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
#include <QObject>
#ifdef _WIN32
#include <QProcess>
#endif
#include <QRegularExpression>
#include <QSet>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdio.h>
#include <thread>
#include <utility>
#include "../test_support/qt_library_start.h"
#include "../test_support/qt_test_paths.h"
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/inotify.h>
#include <sys/types.h>
#endif

#include <cerrno>
#include <cstdlib>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/crypto/backup_seal.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/scan_options.h>
#include <functional>
#include <initializer_list> // IWYU pragma: keep -- braced range-for lists require this header.
#include <qflags.h>
#include <stdint.h>
extern "C" {
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/platform/timing.h>
#include "managed_file_test_support.h"
}
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include "backup_archive.h"
#include "csv_bundle_import.h"
#include "decoder_host.h"
#include "document_import_transport.h"
#include "import_service.h"
#include "imported_files_model.h"
#include "json_store.h"
#include "platform_path.h"
#include "qt_fs_fixtures.h"
#include "saved_systems_model.h"
#include "shared_imports_probe.h"
#include "shared_lists.h"

/* The library's sources are built to call these for dsd_rename_noreplace(), dsd_path_file_mark() and
 * dsd_file_lock_take() (tests/CMakeLists.txt): a move that happens and is reported as failed, as a network folder can,
 * staged files that cannot be looked at, and a file system without locks. */
#undef dsd_rename_noreplace
#undef dsd_file_lock_take
#undef dsd_path_file_mark
extern "C" int dsd_rename_noreplace(const char* from, const char* to, int* out_source_left);
extern "C" int dsd_path_file_mark(const char* path, dsd_file_mark_t* out);
extern "C" dsd_file_lock_status dsd_file_lock_take(const char* path, int shared, uint64_t deadline_ns,
                                                   dsd_file_lock** out);

static std::atomic<bool> g_moves_reported_failed{false};
static std::atomic<bool> g_staging_unseen{false};
/* What happens right after a move, given its new path (Qt thread only). */
static std::function<void(const QString&)> g_after_move;

extern "C" int
import_test_rename_noreplace(const char* from, const char* to, int* out_source_left) {
    const int rc = dsd_rename_noreplace(from, to, out_source_left);
    if (rc == 0 && g_after_move) {
        g_after_move(QString::fromUtf8(to));
    }
    if (rc == 0 && g_moves_reported_failed) {
        errno = EIO;
        return -1;
    }
    return rc;
}

/* The file system has no locks. */
static bool g_no_locks = false;

extern "C" dsd_file_lock_status
import_test_file_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out) {
    if (g_no_locks) {
        *out = nullptr;
        errno = ENOTSUP;
        return DSD_FILE_LOCK_UNSUPPORTED;
    }
    return dsd_file_lock_take(path, shared, deadline_ns, out);
}

extern "C" int
import_test_path_file_mark(const char* path, dsd_file_mark_t* out) {
    if (g_staging_unseen
        && QString::fromUtf8(path).startsWith(dsd_qt::ImportService::stagingRoot() + QLatin1Char('/'))) {
        *out = dsd_file_mark_t{};
        errno = EIO;
        return -1;
    }
    return dsd_path_file_mark(path, out);
}

namespace {

int g_failures = 0;

/* Rounds of 50 ms the waits below give a worker thread, a minute in all: on a busy machine it can wait seconds for its
 * turn, and a wait ends as soon as the answer is there. */
constexpr int kWaits = 1200;

void
expect(const char* what, bool ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

/* What a test host's import copies see, shared with the import worker that runs them (hence the lock). */
struct TestDocuments {
    std::mutex lock;
    /* A fake provider's documents: reference -> local file. */
    QMap<QString, QString> files;
    /* Every reference a copy was asked for, in order. */
    QStringList references;
    /* Android's URI contract: a scheme-less reference is refused. */
    bool urisOnly = false;
    /* Fault injection: a copy of this reference writes half the document and then fails, as a read error would. */
    QString failHalfway;
    /* Fault injection: before the copy of this reference, a folder is put where each target list's primary goes in
       the request's mirror, so its rewrite cannot write the destination. */
    QString blockPrimary;
    /* Fault injection: a copy of this reference ignores its cancel, as a provider blocked in a read would: it waits
       until stuckReleased, then copies the whole document. */
    QString stuck;
    bool stuckRunning = false;
    bool stuckReleased = false;
    std::condition_variable stuckChanged;
    /* Every request a cancel reached, in order. */
    QList<qint64> cancels;
    /* Fault injection: a copy of a reference ending in this leaves a copy nobody may read (but root), as long as the
       lock on it is held. */
    QString unreadableCopy;
    std::unique_ptr<DsdTestDeniedAccess> unreadableLock;
};

/* A content provider's documents for the import copies: a reference the test names maps to a local file. */
class TestTransport : public dsd_qt::DocumentImportTransport {
  public:
    explicit TestTransport(std::shared_ptr<TestDocuments> documents) : m_documents(std::move(documents)) {}

    int
    copy(qint64 request, const QString& reference, const QString& destPath, qint64 maxBytes) override {
        QString mapped;
        bool refused = false;
        bool halfway = false;
        bool stuck = false;
        bool unreadable = false;
        {
            const std::lock_guard<std::mutex> guard(m_documents->lock);
            m_documents->references.append(reference);
            // A drive letter is no scheme ("C:/keys.csv").
            refused = m_documents->urisOnly && (QUrl(reference).scheme().isEmpty() || QDir::isAbsolutePath(reference));
            mapped = m_documents->files.value(reference, reference);
            halfway = !m_documents->failHalfway.isEmpty() && reference == m_documents->failHalfway;
            stuck = !m_documents->stuck.isEmpty() && reference == m_documents->stuck;
            unreadable = !m_documents->unreadableCopy.isEmpty() && reference.endsWith(m_documents->unreadableCopy);
            if (!m_documents->blockPrimary.isEmpty() && reference == m_documents->blockPrimary) {
                blockPrimaries(destPath);
            }
        }
        if (refused) {
            return dsd_qt::DecoderHost::DocumentFailed;
        }
        if (stuck) {
            waitUntilReleased();
            return QFile::copy(dsd_qt::local_document_path(mapped), destPath) ? dsd_qt::DecoderHost::DocumentCopied
                                                                              : dsd_qt::DecoderHost::DocumentFailed;
        }
        if (halfway) {
            // The valid first half lands where the copy goes, then the read fails.
            QFile source(dsd_qt::local_document_path(mapped));
            QFile out(destPath);
            if (source.open(QIODevice::ReadOnly) && out.open(QIODevice::WriteOnly)) {
                out.write(source.read(source.size() / 2));
            }
            return dsd_qt::DecoderHost::DocumentFailed;
        }
        const int rc = DocumentImportTransport::copy(request, mapped, destPath, maxBytes);
        if (unreadable && rc == dsd_qt::DecoderHost::DocumentCopied) {
            const std::lock_guard<std::mutex> guard(m_documents->lock);
            m_documents->unreadableLock =
                std::make_unique<DsdTestDeniedAccess>(destPath, DsdTestDeniedAccess::Access::Read);
        }
        return rc;
    }

    /* #831: a probe reads the mapped document through the base transport, and can be stuck as a copy can. */
    int
    probe(qint64 request, const QString& reference, dsd_qt::ImportProbe* out, qint64 maxCount) override {
        QString mapped;
        bool stuck = false;
        {
            const std::lock_guard<std::mutex> guard(m_documents->lock);
            m_documents->references.append(reference);
            mapped = m_documents->files.value(reference, reference);
            stuck = !m_documents->stuck.isEmpty() && reference == m_documents->stuck;
        }
        if (stuck) {
            waitUntilReleased();
        }
        return DocumentImportTransport::probe(request, mapped, out, maxCount);
    }

    void
    cancel(qint64 request) override {
        {
            const std::lock_guard<std::mutex> guard(m_documents->lock);
            m_documents->cancels.append(request);
        }
        DocumentImportTransport::cancel(request);
    }

  private:
    void
    waitUntilReleased() {
        std::unique_lock<std::mutex> guard(m_documents->lock);
        m_documents->stuckRunning = true;
        m_documents->stuckChanged.notify_all();
        m_documents->stuckChanged.wait(guard, [this]() { return m_documents->stuckReleased; });
        m_documents->stuckRunning = false;
    }

    /* destPath is <staging>/in/<n>; the mirror is <staging>/lib. */
    static void
    blockPrimaries(const QString& destPath) {
        const QDir bundles(QFileInfo(destPath).dir().absoluteFilePath(QStringLiteral("../lib/bundles")));
        for (const QString& root : bundles.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            QDir(bundles.filePath(root)).mkpath(QStringLiteral("targets.csv/blocked"));
        }
    }

    std::shared_ptr<TestDocuments> m_documents;
};

/* The fake documents as the tests read and change them. */
class DocumentMap {
  public:
    explicit DocumentMap(std::shared_ptr<TestDocuments> documents) : m_documents(std::move(documents)) {}

    void
    insert(const QString& reference, const QString& file) {
        const std::lock_guard<std::mutex> guard(m_documents->lock);
        m_documents->files.insert(reference, file);
    }

  private:
    std::shared_ptr<TestDocuments> m_documents;
};

/* The copy that ignores its cancel, as the tests set it, wait for it and let it go. */
class StuckCopy {
  public:
    explicit StuckCopy(std::shared_ptr<TestDocuments> documents) : m_documents(std::move(documents)) {}

    StuckCopy(const StuckCopy&) = delete;
    StuckCopy& operator=(const StuckCopy&) = delete;

    /* A copy left stuck goes on, so the import worker can end. */
    ~StuckCopy() { release(); }

    void
    set(const QString& reference) {
        const std::lock_guard<std::mutex> guard(m_documents->lock);
        m_documents->stuck = reference;
        m_documents->stuckReleased = false;
    }

    /* Whether the copy is stuck now, once it has started (waiting up to 5 s for it). */
    bool
    waitRunning() {
        std::unique_lock<std::mutex> guard(m_documents->lock);
        return m_documents->stuckChanged.wait_for(guard, std::chrono::seconds(5),
                                                  [this]() { return m_documents->stuckRunning; });
    }

    bool
    running() const {
        const std::lock_guard<std::mutex> guard(m_documents->lock);
        return m_documents->stuckRunning;
    }

    void
    release() {
        {
            const std::lock_guard<std::mutex> guard(m_documents->lock);
            m_documents->stuckReleased = true;
        }
        m_documents->stuckChanged.notify_all();
    }

  private:
    std::shared_ptr<TestDocuments> m_documents;
};

/* The references the copies were asked for, as the tests read and clear them. */
class ReferenceLog {
  public:
    explicit ReferenceLog(std::shared_ptr<TestDocuments> documents) : m_documents(std::move(documents)) {}

    void
    clear() {
        const std::lock_guard<std::mutex> guard(m_documents->lock);
        m_documents->references.clear();
    }

    bool
    operator==(const QStringList& expected) const {
        const std::lock_guard<std::mutex> guard(m_documents->lock);
        return m_documents->references == expected;
    }

  private:
    std::shared_ptr<TestDocuments> m_documents;
};

class TestHost : public dsd_qt::DecoderHost {
  public:
    bool running = false;
    // A session state other than isRunning()'s Running/Idle (Starting), and whether the host knows it yet.
    int phase = -1;
    bool known = true;

    SessionState
    sessionState() const override {
        return phase >= 0 ? static_cast<SessionState>(phase) : DecoderHost::sessionState();
    }

    bool
    sessionStateKnown() const override {
        return known;
    }

    /* Whether the host has DSD-neo's file browser (#830), which confines the companions a CSV finds by path. */
    bool browser = false;
    // The live answer, apart from the cached phase: Android's reads Idle until its first refresh().
    bool engine = false;
    std::shared_ptr<TestDocuments> shared = std::make_shared<TestDocuments>();
    DocumentMap documents{shared};

    std::shared_ptr<dsd_qt::DocumentImportTransport>
    importTransport() const override {
        return keepImportTransport(std::make_shared<TestTransport>(shared));
    }

    bool
    isRunning() const override {
        return running;
    }

    bool
    engineBusy() const override {
        return engine;
    }

    bool
    fileBrowserSupported() const override {
        return browser;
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

// Model Android's URI contract before resolving fake SAF documents. The desktop
// importer also accepts bare paths and would otherwise hide a missing file://.
class UriTestHost : public TestHost {
  public:
    ReferenceLog references{shared};

    UriTestHost() { shared->urisOnly = true; }
};

bool
write_file(const QString& path, const QByteArray& contents) {
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    file.write(contents);
    return true;
}

/* A fixture file created owner-only, as the decoder's own files are. */
bool
write_private_file(const QString& path, const QByteArray& contents) {
    FILE* fp = dsd_fopen_private(path.toUtf8().constData(), "wb");
    if (fp == nullptr) {
        return false;
    }
    const bool written = contents.isEmpty()
                         || fwrite(contents.constData(), 1, static_cast<size_t>(contents.size()), fp)
                                == static_cast<size_t>(contents.size());
    return fclose(fp) == 0 && written;
}

QByteArray
read_file(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QByteArray();
    }
    return file.readAll();
}

QVariantMap
waitForImport(QSignalSpy& spy, int id) {
    const auto answers = [&spy, id]() {
        QList<QVariantMap> found;
        for (const auto& arguments : spy) {
            if (arguments.at(0).toInt() == id) {
                found.append(arguments.at(1).toMap());
            }
        }
        return found;
    };
    for (int waits = 0; waits < kWaits && answers().isEmpty(); waits++) {
        spy.wait(50);
    }
    QCoreApplication::processEvents();
    const auto found = answers();
    expect("an import is answered exactly once", found.size() == 1);
    return found.value(0);
}

QVariantMap
importAndWait(dsd_qt::ImportedFilesModel& model, const QString& reference, const QString& fileName, const QString& type,
              const QString& replacePath = QString(), const QVariantMap& companions = QVariantMap()) {
    QSignalSpy spy(&model, &dsd_qt::ImportedFilesModel::importFinished);
    const int id = model.beginImport(reference, fileName, type, companions, replacePath);
    expect("an import has an id", id > 0);
    return waitForImport(spy, id);
}

/* The stored path of library row @p row, or one naming no row (a replace of it is refused as "changed"). */
QString
rowPath(const dsd_qt::ImportedFilesModel& model, int row) {
    return row >= 0 && row < model.rowCount() ? model.get(row).value(QStringLiteral("path")).toString()
                                              : QStringLiteral("/no such row");
}

/* Replace library row @p row with a pick through the async import, and wait for its answer. */
QVariantMap
replaceAndWait(dsd_qt::ImportedFilesModel& model, int row, const QString& reference, const QString& fileName,
               const QVariantMap& companions = QVariantMap()) {
    const QString type = model.get(row).value(QStringLiteral("type")).toString();
    return importAndWait(model, reference, fileName, type, rowPath(model, row), companions);
}

void
test_imported_files_model(void) {
    /* Fresh app-data tree: the imports directory is shared state, and copies
     * left by earlier tests would unique-ify this test's names. */
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    TestHost host;
    QTemporaryDir sourceDir;
    expect("model source dir created", sourceDir.isValid());

    const QString groupSrc = sourceDir.filePath(QStringLiteral("county.csv"));
    expect("group source written", write_file(groupSrc, "TG,Mode,Name\n101,D,Dispatch\n102,D,Fire\nbogus,D,Bad\n"));
    const QString chanSrc = sourceDir.filePath(QStringLiteral("chan.csv"));
    expect("chan source written", write_file(chanSrc, "channel,freq\n1,851000000\n"));
    const QString emptySrc = sourceDir.filePath(QStringLiteral("header_only.csv"));
    expect("empty source written", write_file(emptySrc, "TG,Mode,Name\n"));

    QString storedGroupPath;
    {
        dsd_qt::ImportedFilesModel model(&host);
        expect("model starts empty", model.rowCount() == 0);

        const QVariantMap imported = importAndWait(model, QUrl::fromLocalFile(groupSrc).toString(),
                                                   QStringLiteral("county.csv"), QStringLiteral("group"));
        expect("group import ok", imported.value(QStringLiteral("ok")).toBool());
        expect("group import counts accepted", imported.value(QStringLiteral("accepted")).toInt() == 2);
        expect("group import counts skipped", imported.value(QStringLiteral("skipped")).toInt() == 1);
        expect("group import has no error", imported.value(QStringLiteral("error")).toString().isEmpty());
        storedGroupPath = imported.value(QStringLiteral("path")).toString();
        expect("group import stores a path", !storedGroupPath.isEmpty() && QFile::exists(storedGroupPath));
        expect("group import adds a row", model.rowCount() == 1);

        const QVariantMap chan = importAndWait(model, QUrl::fromLocalFile(chanSrc).toString(),
                                               QStringLiteral("chan.csv"), QStringLiteral("chan"));
        expect("chan import ok", chan.value(QStringLiteral("ok")).toBool());
        expect("chan import counts accepted", chan.value(QStringLiteral("accepted")).toInt() == 1);

        /* A parseable file with zero usable rows is kept — recoverable via
         * update — but flagged so the UI can warn instead of silently storing
         * a talkgroup list that names nothing. */
        const QVariantMap empty = importAndWait(model, QUrl::fromLocalFile(emptySrc).toString(),
                                                QStringLiteral("header_only.csv"), QStringLiteral("group"));
        expect("empty import kept", empty.value(QStringLiteral("ok")).toBool());
        expect("empty import flagged", empty.value(QStringLiteral("error")).toString() == QStringLiteral("empty"));
        expect("empty import accepted zero", empty.value(QStringLiteral("accepted")).toInt() == 0);

        const QVariantMap bad = importAndWait(model, QUrl::fromLocalFile(sourceDir.filePath("absent.csv")).toString(),
                                              QStringLiteral("absent.csv"), QStringLiteral("group"));
        expect("unreadable import rejected", !bad.value(QStringLiteral("ok")).toBool());
        expect("unreadable import adds no row", model.rowCount() == 3);

        const QVariantList groups = model.entriesForType(QStringLiteral("group"));
        expect("type filter finds group rows", groups.size() == 2);
        const QVariantList chans = model.entriesForType(QStringLiteral("chan"));
        expect("type filter finds chan row",
               chans.size() == 1
                   && chans.at(0).toMap().value(QStringLiteral("name")).toString() == QStringLiteral("chan.csv"));

        expect("rowForPath finds the stored file", model.rowForPath(storedGroupPath) == 0);
        expect("rowForPath misses unknown path", model.rowForPath(QStringLiteral("/nope.csv")) == -1);
    }

    {
        /* Fresh instance: the library must reload from disk. */
        dsd_qt::ImportedFilesModel model(&host);
        expect("library persists across instances", model.rowCount() == 3);
        const QVariantMap row = model.get(0);
        expect("persisted row keeps name",
               row.value(QStringLiteral("name")).toString() == QStringLiteral("county.csv"));
        expect("persisted row keeps type", row.value(QStringLiteral("type")).toString() == QStringLiteral("group"));
        expect("persisted row keeps counts", row.value(QStringLiteral("accepted")).toInt() == 2);

        /* Update in place: the stored path must not change, the counts must. */
        const QString updatedSrc = sourceDir.filePath(QStringLiteral("updated.csv"));
        expect("updated source written",
               write_file(updatedSrc, "TG,Mode,Name\n201,D,PD\n202,D,FD\n203,D,EMS\n204,D,DPW\n"));
        const QVariantMap updated =
            replaceAndWait(model, 0, QUrl::fromLocalFile(updatedSrc).toString(), QStringLiteral("updated.csv"));
        expect("update ok", updated.value(QStringLiteral("ok")).toBool());
        expect("update keeps the stored path", updated.value(QStringLiteral("path")).toString() == storedGroupPath);
        expect("update refreshes counts", model.get(0).value(QStringLiteral("accepted")).toInt() == 4);

        /* Remove deletes the stored file with the row. */
        const QString chanPath = model.get(1).value(QStringLiteral("path")).toString();
        model.remove(1);
        expect("remove drops the row", model.rowCount() == 2);
        expect("remove deletes the file", !QFile::exists(chanPath));
    }

    {
        /* A stored file deleted behind the app's back must not survive as a
         * ghost row pointing nowhere. */
        expect("stored group file removable", QFile::remove(storedGroupPath));
        dsd_qt::ImportedFilesModel model(&host);
        expect("load drops rows for missing files", model.rowCount() == 1);
        expect("survivor is the header-only row",
               model.get(0).value(QStringLiteral("name")).toString() == QStringLiteral("header_only.csv"));

        /* Pruning the row is only half the repair: a saved system still holding
         * that path builds a `-G <missing>` argv and fails to start with a parse
         * error naming the input settings, not the file. The owner reconciles
         * that, so the path has to survive the prune long enough to be handed
         * over — and exactly once, or a later caller would re-clear a path some
         * system had legitimately re-selected. */
        const QStringList pruned = model.takePrunedPaths();
        expect("prune reports the vanished path", pruned == QStringList{storedGroupPath});
        expect("prune is reported only once", model.takePrunedPaths().isEmpty());
    }

    {
        /* Nothing missing: no reconciliation for the owner to do. */
        dsd_qt::ImportedFilesModel model(&host);
        expect("a clean load prunes nothing", model.takePrunedPaths().isEmpty());
    }
}

/*
 * A replace swaps the row's stored file. Validating only after the replace
 * would have no rollback: a re-pick of a file that is not parseable as this row's
 * type would clobber a working CSV, leave the row advertising stale counts, and
 * hand every saved system pointing at that path an unusable -G/-C.
 */
void
test_update_rejects_invalid_pick(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    TestHost host;
    QTemporaryDir sourceDir;
    expect("update-guard source dir created", sourceDir.isValid());

    const QByteArray good = "TG,Mode,Name\n101,A,Dispatch\n102,A,Fire\n";
    const QString groupSrc = sourceDir.filePath(QStringLiteral("group.csv"));
    expect("update-guard group written", write_file(groupSrc, good));

    dsd_qt::ImportedFilesModel model(&host);
    const QVariantMap imported = importAndWait(model, QUrl::fromLocalFile(groupSrc).toString(),
                                               QStringLiteral("group.csv"), QStringLiteral("group"));
    expect("update-guard import ok", imported.value(QStringLiteral("ok")).toBool());
    const QString storedPath = imported.value(QStringLiteral("path")).toString();
    expect("update-guard stored copy matches", read_file(storedPath) == good);

    /* A directory is not a readable regular file, so the row's type validator
     * cannot parse it. */
    const QString unreadable = sourceDir.filePath(QStringLiteral("a-directory"));
    expect("update-guard directory created", QDir().mkpath(unreadable));

    const int before = model.get(0).value(QStringLiteral("accepted")).toInt();
    const QVariantMap rejected =
        replaceAndWait(model, 0, QUrl::fromLocalFile(unreadable).toString(), QStringLiteral("group.csv"));
    expect("invalid pick rejected", !rejected.value(QStringLiteral("ok")).toBool());
    expect("invalid pick leaves the stored file byte-identical", read_file(storedPath) == good);
    expect("invalid pick leaves the row's counts alone",
           model.get(0).value(QStringLiteral("accepted")).toInt() == before);
    expect("invalid pick adds no row", model.rowCount() == 1);

    /* The staging copy must not survive as an orphan either. */
    const QDir importsDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)
                          + QStringLiteral("/imports"));
    expect("invalid pick strands no staging copy",
           importsDir.entryList(QDir::Files | QDir::NoDotAndDotDot).size() == 1);
}

/*
 * Issue #829: an update names its row by the stored path it had when the pick
 * was asked for. A row removed while the picker was up shifts the later rows'
 * indexes, so an index would replace the next file instead; the path either
 * finds the row that was asked for or refuses with "changed" (#832: the
 * replace runs through beginImport()).
 */
void
test_replace_by_stored_path(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    TestHost host;
    const QTemporaryDir sourceDir;
    expect("replace-by-path source dir created", sourceDir.isValid());
    dsd_qt::ImportedFilesModel model(&host);
    QStringList stored;
    QList<QByteArray> bytes;
    for (int i = 0; i < 3; i++) {
        const QByteArray body = QStringLiteral("TG,Mode,Name\n%1,A,Group %1\n").arg(101 + i).toUtf8();
        const QString source = sourceDir.filePath(QStringLiteral("group-%1.csv").arg(i));
        expect("replace-by-path source written", write_file(source, body));
        const QVariantMap imported = importAndWait(model, QUrl::fromLocalFile(source).toString(),
                                                   QStringLiteral("group-%1.csv").arg(i), QStringLiteral("group"));
        expect("replace-by-path import ok", imported.value(QStringLiteral("ok")).toBool());
        stored.append(imported.value(QStringLiteral("path")).toString());
        bytes.append(body);
    }
    const QByteArray replacement = "TG,Mode,Name\n201,A,Replacement\n202,A,Second\n";
    const QString pick = sourceDir.filePath(QStringLiteral("replacement.csv"));
    expect("replace-by-path pick written", write_file(pick, replacement));
    const QString reference = QUrl::fromLocalFile(pick).toString();

    /* The second file's update was asked for; the first goes while the picker is up. */
    expect("replace-by-path first row removed", model.remove(0));
    QVariantMap result =
        importAndWait(model, reference, QStringLiteral("replacement.csv"), QStringLiteral("group"), stored.at(1));
    expect("replace-by-path replaces the row asked for", result.value(QStringLiteral("ok")).toBool());
    expect("replace-by-path keeps the stored path", result.value(QStringLiteral("path")).toString() == stored.at(1));
    expect("replace-by-path wrote the pick", read_file(stored.at(1)) == replacement);
    expect("replace-by-path leaves the next file alone", read_file(stored.at(2)) == bytes.at(2));
    expect("replace-by-path adds no row", model.rowCount() == 2);

    /* The row asked for goes while the picker is up: nothing is replaced. */
    expect("replace-by-path asked-for row removed", model.remove(model.rowForPath(stored.at(1))));
    result = importAndWait(model, reference, QStringLiteral("replacement.csv"), QStringLiteral("group"), stored.at(1));
    expect("replace-by-path refuses a removed row", !result.value(QStringLiteral("ok")).toBool());
    expect("replace-by-path says it changed", result.value(QStringLiteral("error")).toString() == "changed");
    expect("replace-by-path explains",
           result.value(QStringLiteral("detail")).toString() == "That file changed while you were picking. Try again.");
    expect("replace-by-path refusal leaves the other file alone", read_file(stored.at(2)) == bytes.at(2));
    expect("replace-by-path refusal adds no row", model.rowCount() == 1);

    /* No path names no row: the model takes an empty path for a new import, so the flow refuses an update whose row
       had no path before it asks the model (tst_csv_import_flow covers it). */
    while (model.rowCount() > 0) {
        model.remove(0);
    }
}

/*
 * Pins the ORDER of the replace flows, which the case above cannot: an
 * unreadable source fails at the copy, so it would look the same whether the
 * validation ran before or after the stored file was replaced.
 *
 * The validator is stricter than the copier -- it refuses a type it does not
 * recognise, and it opens with O_NOFOLLOW and requires a regular file, none of
 * which QFile cares about -- so a source can copy cleanly and still be rejected.
 * A row carrying a type this build does not know is the portable way to build
 * that: a store written by a newer version, opened by an older one. Validate
 * after replacing and the working CSV is already gone, the row still advertises
 * its old counts, and every saved system pointing at that path now has an
 * unusable -G/-C.
 */
void
test_replace_validates_before_touching_the_stored_file(void) {
    TestHost host;
    QTemporaryDir sourceDir;
    expect("order-guard source dir created", sourceDir.isValid());

    const QByteArray kept = "TG,Mode,Name\n101,A,Keep me\n";
    const QByteArray replacement = "TG,Mode,Name\n201,A,Should not land\n202,A,Nor this\n";
    const QString replacementSrc = sourceDir.filePath(QStringLiteral("replacement.csv"));
    expect("order-guard replacement written", write_file(replacementSrc, replacement));

    for (int pass = 0; pass < 2; pass++) {
        const bool viaRefresh = (pass == 0);
        QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

        const QString importsDir =
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/imports");
        expect("order-guard imports dir created", QDir().mkpath(importsDir));
        const QString storedPath = importsDir + QStringLiteral("/kept.csv");
        expect("order-guard stored file written", write_file(storedPath, kept));

        QJsonObject row;
        row.insert(QStringLiteral("name"), QStringLiteral("kept.csv"));
        row.insert(QStringLiteral("path"), storedPath);
        row.insert(QStringLiteral("type"), QStringLiteral("futureType"));
        row.insert(QStringLiteral("importedAt"), 1700000000LL);
        row.insert(QStringLiteral("accepted"), 7);
        row.insert(QStringLiteral("skipped"), 0);
        QJsonArray array;
        array.append(row);
        dsd_qt::json_store_save_array(QStringLiteral("imported_files.json"), array);

        dsd_qt::ImportedFilesModel model(&host);
        expect("order-guard row loaded", model.rowCount() == 1);

        const QVariantMap result = viaRefresh ? model.refreshGeneratedFile(0, replacementSrc)
                                              : replaceAndWait(model, 0, QUrl::fromLocalFile(replacementSrc).toString(),
                                                               QStringLiteral("replacement.csv"));
        expect(viaRefresh ? "refresh rejects an unvalidatable replacement"
                          : "update rejects an unvalidatable replacement",
               !result.value(QStringLiteral("ok")).toBool());
        expect(viaRefresh ? "refresh leaves the stored file byte-identical"
                          : "update leaves the stored file byte-identical",
               read_file(storedPath) == kept);
        expect(viaRefresh ? "refresh leaves the row's counts alone" : "update leaves the row's counts alone",
               model.get(0).value(QStringLiteral("accepted")).toInt() == 7);
        expect(viaRefresh ? "refresh strands no staging copy" : "update strands no staging copy",
               QDir(importsDir).entryList(QDir::Files | QDir::NoDotAndDotDot).size() == 1);
    }
}

/*
 * Generated files: the RadioReference flow writes a staging file itself and hands
 * it over by path, so it never touches the picker. Provenance rides along so the
 * imports screen can offer "Refresh from RadioReference" on exactly those rows.
 */
void
test_generated_import_and_refresh(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    TestHost host;
    QTemporaryDir stagingDir;
    expect("staging dir created", stagingDir.isValid());

    const QByteArray first = "DEC,Mode,Name (generated from RadioReference)\n101,A,Dispatch\n102,DE,Encrypted\n";
    const QString stagedPath = stagingDir.filePath(QStringLiteral("group.csv"));
    expect("staged group written", write_file(stagedPath, first));

    QVariantMap origin;
    origin.insert(QStringLiteral("origin"), QStringLiteral("radioreference"));
    origin.insert(QStringLiteral("rrSid"), 6673);
    /* The whole selection, so a refresh can reproduce it: a conventional import
     * selects several repeaters, and only siteId identifies one — the RF site
     * number repeats within a system. */
    origin.insert(QStringLiteral("rrSiteIds"), QStringLiteral("4001,4002,4003"));
    origin.insert(QStringLiteral("rrKind"), QStringLiteral("group"));
    /* Deliberately the non-default answer, so a refresh that substituted the UI
     * default would be visible. */
    origin.insert(QStringLiteral("rrPartialEnc"), false);

    QString storedPath;
    {
        dsd_qt::ImportedFilesModel model(&host);
        const QVariantMap result =
            model.importGeneratedFile(stagedPath, QStringLiteral("SARA group.csv"), QStringLiteral("group"), origin);
        expect("generated import ok", result.value(QStringLiteral("ok")).toBool());
        expect("generated import counts rows", result.value(QStringLiteral("accepted")).toInt() == 2);
        expect("generated import has no error", result.value(QStringLiteral("error")).toString().isEmpty());
        storedPath = result.value(QStringLiteral("path")).toString();
        expect("generated import stores a copy", !storedPath.isEmpty() && read_file(storedPath) == first);
        expect("generated import adds a row", model.rowCount() == 1);

        const QVariantMap row = model.get(0);
        expect("provenance origin recorded",
               row.value(QStringLiteral("origin")).toString() == QStringLiteral("radioreference"));
        expect("provenance sid recorded", row.value(QStringLiteral("rrSid")).toInt() == 6673);
        expect("provenance kind recorded", row.value(QStringLiteral("rrKind")).toString() == QStringLiteral("group"));
        /* The database siteId, not the RF site number: two RR rows can share a
         * number, so only this identifies the site a refresh re-fetches. */
        expect("provenance site ids recorded",
               row.value(QStringLiteral("rrSiteIds")).toString() == QStringLiteral("4001,4002,4003"));
        expect("generated import keeps its type",
               row.value(QStringLiteral("type")).toString() == QStringLiteral("group"));

        /* A picked file carries no provenance, so the refresh action must not
         * offer itself on one. */
        QTemporaryDir pickDir;
        const QString pickSrc = pickDir.filePath(QStringLiteral("picked.csv"));
        expect("picked source written", write_file(pickSrc, "TG,Mode,Name\n1,A,One\n"));
        const QVariantMap picked = importAndWait(model, QUrl::fromLocalFile(pickSrc).toString(),
                                                 QStringLiteral("picked.csv"), QStringLiteral("group"));
        expect("picked import ok", picked.value(QStringLiteral("ok")).toBool());
        expect("picked row has no origin", model.get(1).value(QStringLiteral("origin")).toString().isEmpty());
        expect("picked row has no sid", model.get(1).value(QStringLiteral("rrSid")).toInt() == 0);
    }

    {
        /* Provenance has to survive the JSON round trip, or the refresh button
         * disappears the moment the app restarts. */
        dsd_qt::ImportedFilesModel model(&host);
        expect("provenance persists across instances",
               model.get(0).value(QStringLiteral("origin")).toString() == QStringLiteral("radioreference"));
        expect("persisted sid", model.get(0).value(QStringLiteral("rrSid")).toInt() == 6673);
        expect("persisted site list",
               model.get(0).value(QStringLiteral("rrSiteIds")).toString() == QStringLiteral("4001,4002,4003"));

        /* Refresh: same path, new content, re-validated counts. */
        const QByteArray second =
            "DEC,Mode,Name (generated from RadioReference)\n101,A,Dispatch\n102,DE,Encrypted\n103,A,Third\n";
        const QString refreshSrc = stagingDir.filePath(QStringLiteral("group2.csv"));
        expect("refresh source written", write_file(refreshSrc, second));

        const QVariantMap refreshed = model.refreshGeneratedFile(0, refreshSrc);
        expect("refresh ok", refreshed.value(QStringLiteral("ok")).toBool());
        expect("refresh preserves the stored path", refreshed.value(QStringLiteral("path")).toString() == storedPath);
        expect("refresh rewrites the stored file", read_file(storedPath) == second);
        expect("refresh re-validates", model.get(0).value(QStringLiteral("accepted")).toInt() == 3);
        expect("refresh keeps provenance",
               model.get(0).value(QStringLiteral("rrSid")).toInt() == 6673
                   && model.get(0).value(QStringLiteral("rrKind")).toString() == QStringLiteral("group"));

        /* A refresh whose staging file is unusable — a fault page, a truncated
         * body — must leave the working copy exactly as it was. */
        const QString badSrc = stagingDir.filePath(QStringLiteral("a-directory"));
        expect("refresh-guard directory created", QDir().mkpath(badSrc));
        const QVariantMap failed = model.refreshGeneratedFile(0, badSrc);
        expect("bad refresh rejected", !failed.value(QStringLiteral("ok")).toBool());
        expect("bad refresh leaves the stored file byte-identical", read_file(storedPath) == second);
        expect("bad refresh leaves the counts alone", model.get(0).value(QStringLiteral("accepted")).toInt() == 3);

        expect("refresh rejects an out-of-range row",
               !model.refreshGeneratedFile(99, refreshSrc).value(QStringLiteral("ok")).toBool());
        expect("refresh rejects a negative row",
               !model.refreshGeneratedFile(-1, refreshSrc).value(QStringLiteral("ok")).toBool());

        /* The partial-encryption answer the import was given is provenance too:
         * without it a refresh regenerates with the UI default and silently
         * re-marks every partly-encrypted talkgroup DE, which blocks tuning. */
        expect("partial-enc answer recorded", !model.get(0).value(QStringLiteral("rrPartialEnc")).toBool());
    }

    {
        /* A user re-picking their own file over a generated row makes the bytes
         * theirs. Keeping the provenance would leave "Refresh from
         * RadioReference" on offer for a file it would then overwrite. */
        dsd_qt::ImportedFilesModel model(&host);
        const QString ownSrc = stagingDir.filePath(QStringLiteral("mine.csv"));
        expect("own source written", write_file(ownSrc, "DEC,Mode,Name\n501,A,Mine\n"));

        const QVariantMap updated =
            replaceAndWait(model, 0, QUrl::fromLocalFile(ownSrc).toString(), QStringLiteral("mine.csv"));
        expect("re-pick ok", updated.value(QStringLiteral("ok")).toBool());
        expect("re-pick drops the origin", model.get(0).value(QStringLiteral("origin")).toString().isEmpty());
        expect("re-pick drops the sid", model.get(0).value(QStringLiteral("rrSid")).toInt() == 0);
        expect("re-pick drops the site ids", model.get(0).value(QStringLiteral("rrSiteIds")).toString().isEmpty());
        expect("re-pick drops the kind", model.get(0).value(QStringLiteral("rrKind")).toString().isEmpty());
    }
}

/*
 * The P25 band plan kind (#567): a band plan CSV validates and is stored under
 * "p25Bandplan", and a channel map picked as that kind parses to no usable
 * rows — it is kept and flagged "empty" like every other zero-row file, so the
 * screens warn instead of quietly storing a file the decoder will ignore.
 */
void
test_p25_bandplan_kind(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    TestHost host;
    QTemporaryDir sourceDir;
    expect("bandplan source dir created", sourceDir.isValid());

    const QString planSrc = sourceDir.filePath(QStringLiteral("bandplan.csv"));
    expect("bandplan source written",
           write_file(planSrc, "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid\n"
                               "0,851006250,6250,1,-45000000,12500,,\n"));
    const QString chanSrc = sourceDir.filePath(QStringLiteral("chan.csv"));
    expect("bandplan chan source written", write_file(chanSrc, "channel,freq\n1,851000000\n"));

    dsd_qt::ImportedFilesModel model(&host);
    const QVariantMap plan = importAndWait(model, QUrl::fromLocalFile(planSrc).toString(),
                                           QStringLiteral("bandplan.csv"), QStringLiteral("p25Bandplan"));
    expect("bandplan import ok", plan.value(QStringLiteral("ok")).toBool());
    expect("bandplan import has no error", plan.value(QStringLiteral("error")).toString().isEmpty());
    expect("bandplan import counts the iden row", plan.value(QStringLiteral("accepted")).toInt() == 1);
    expect("bandplan import stores its kind",
           plan.value(QStringLiteral("type")).toString() == QStringLiteral("p25Bandplan"));

    const QVariantList plans = model.entriesForType(QStringLiteral("p25Bandplan"));
    expect("type filter finds the bandplan row", plans.size() == 1);
    expect("bandplan is not offered as a channel map", model.entriesForType(QStringLiteral("chan")).isEmpty());

    /* A channel map is `number,number`; the band plan importer wants eight
     * columns and accepts none of its rows. */
    const QVariantMap wrong = importAndWait(model, QUrl::fromLocalFile(chanSrc).toString(), QStringLiteral("chan.csv"),
                                            QStringLiteral("p25Bandplan"));
    expect("chan map as bandplan is kept", wrong.value(QStringLiteral("ok")).toBool());
    expect("chan map as bandplan is flagged empty",
           wrong.value(QStringLiteral("error")).toString() == QStringLiteral("empty"));
    expect("chan map as bandplan accepts nothing", wrong.value(QStringLiteral("accepted")).toInt() == 0);

    while (model.rowCount() > 0) {
        model.remove(0);
    }
}

void
test_src_kind(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    TestHost host;
    QTemporaryDir sourceDir;
    expect("src source dir created", sourceDir.isValid());

    const QString srcPath = sourceDir.filePath(QStringLiteral("src.csv"));
    expect("src source written", write_file(srcPath, "id,name,tags\n"
                                                     "1201,Engine 21,Fire\n2000-2099,Dispatch,Ops\n"));
    const QString emptyPath = sourceDir.filePath(QStringLiteral("empty.csv"));
    expect("empty source written", write_file(emptyPath, "id,name,tags\n"));

    dsd_qt::ImportedFilesModel model(&host);
    const QVariantMap result =
        importAndWait(model, QUrl::fromLocalFile(srcPath).toString(), QStringLiteral("src.csv"), QStringLiteral("src"));
    expect("src import ok", result.value(QStringLiteral("ok")).toBool());
    expect("src import has no error", result.value(QStringLiteral("error")).toString().isEmpty());
    expect("src import counts exact and range rows", result.value(QStringLiteral("accepted")).toInt() == 2);
    expect("src import stores its kind", result.value(QStringLiteral("type")).toString() == QStringLiteral("src"));

    const QVariantList entries = model.entriesForType(QStringLiteral("src"));
    expect("type filter finds the src row", entries.size() == 1);
    expect("src is not offered as talkgroups", model.entriesForType(QStringLiteral("group")).isEmpty());

    // A header-only source list is retained with an empty warning.
    const QVariantMap wrong = importAndWait(model, QUrl::fromLocalFile(emptyPath).toString(),
                                            QStringLiteral("empty.csv"), QStringLiteral("src"));
    expect("header-only file as src is kept", wrong.value(QStringLiteral("ok")).toBool());
    expect("header-only file as src is flagged empty",
           wrong.value(QStringLiteral("error")).toString() == QStringLiteral("empty"));
    expect("header-only file as src accepts nothing", wrong.value(QStringLiteral("accepted")).toInt() == 0);

    while (model.rowCount() > 0) {
        model.remove(0);
    }
}

/*
 * Stores written before provenance existed must load unchanged. rowFromMap reads
 * through QVariantMap::value, which default-constructs a missing key, so this
 * holds by construction — but only a test keeps it that way.
 */
void
test_legacy_store_without_provenance(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    TestHost host;
    const QString importsDir =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/imports");
    expect("legacy imports dir created", QDir().mkpath(importsDir));
    const QString legacyPath = importsDir + QStringLiteral("/legacy.csv");
    expect("legacy file written", write_file(legacyPath, "TG,Mode,Name\n1,A,One\n"));

    QJsonObject legacy;
    legacy.insert(QStringLiteral("name"), QStringLiteral("legacy.csv"));
    legacy.insert(QStringLiteral("path"), legacyPath);
    legacy.insert(QStringLiteral("type"), QStringLiteral("group"));
    legacy.insert(QStringLiteral("importedAt"), 1700000000LL);
    legacy.insert(QStringLiteral("accepted"), 1);
    legacy.insert(QStringLiteral("skipped"), 0);
    QJsonArray array;
    array.append(legacy);
    dsd_qt::json_store_save_array(QStringLiteral("imported_files.json"), array);

    dsd_qt::ImportedFilesModel model(&host);
    expect("legacy store loads", model.rowCount() == 1);
    const QVariantMap row = model.get(0);
    expect("legacy row keeps its name", row.value(QStringLiteral("name")).toString() == QStringLiteral("legacy.csv"));
    expect("legacy row keeps its counts", row.value(QStringLiteral("accepted")).toInt() == 1);
    expect("legacy row defaults origin to empty", row.value(QStringLiteral("origin")).toString().isEmpty());
    expect("legacy row defaults sid to zero", row.value(QStringLiteral("rrSid")).toInt() == 0);
    expect("legacy row defaults kind to empty", row.value(QStringLiteral("rrKind")).toString().isEmpty());
    expect("legacy row defaults the site list to empty", row.value(QStringLiteral("rrSiteIds")).toString().isEmpty());
    expect("legacy row is not prunable", model.takePrunedPaths().isEmpty());
}

/* A restored store whose whole numbers are past int's range (a backup keeps a large JSON number as a 64-bit integer):
 * each reads as the field's default, as an absent key does, never as its low 32 bits. Main read 12 accepted, 3
 * skipped, RadioReference system 6673 and encryption policy 0. */
void
test_store_past_int_range(void) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();

    TestHost host;
    const QString importsDir =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/imports");
    expect("oversized imports dir created", QDir().mkpath(importsDir));
    const QString path = importsDir + QStringLiteral("/restored.csv");
    expect("oversized file written", write_file(path, "TG,Mode,Name\n1,A,One\n"));

    const qint64 past = qint64(1) << 32;
    QJsonObject restored;
    restored.insert(QStringLiteral("name"), QStringLiteral("restored.csv"));
    restored.insert(QStringLiteral("path"), path);
    restored.insert(QStringLiteral("type"), QStringLiteral("group"));
    restored.insert(QStringLiteral("importedAt"), 1700000000LL);
    restored.insert(QStringLiteral("accepted"), past + 12);
    restored.insert(QStringLiteral("skipped"), past + 3);
    restored.insert(QStringLiteral("origin"), QStringLiteral("radioreference"));
    restored.insert(QStringLiteral("rrSid"), past + 6673);
    restored.insert(QStringLiteral("rrEncryptionPolicy"), past);
    QJsonArray array;
    array.append(restored);
    dsd_qt::json_store_save_array(QStringLiteral("imported_files.json"), array);

    const dsd_qt::ImportedFilesModel model(&host);
    expect("oversized store loads", model.rowCount() == 1);
    const QVariantMap row = model.get(0);
    expect("oversized counts read as 0",
           row.value(QStringLiteral("accepted")).toInt() == 0 && row.value(QStringLiteral("skipped")).toInt() == 0);
    expect("an oversized sid reads as none", row.value(QStringLiteral("rrSid")).toInt() == 0);
    expect("an oversized policy reads as the default", row.value(QStringLiteral("rrEncryptionPolicy")).toInt() == 3);
}

/* Issue #828: a library index that could not be read loads empty, and the next import keeps it byte for byte instead
 * of writing over it. */
void
test_unreadable_index_is_kept() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    const QTemporaryDir sourceDir;
    const QString source = sourceDir.filePath(QStringLiteral("county.csv"));
    expect("unreadable index: source written", write_file(source, "TG,Mode,Name\n101,D,Dispatch\n"));
    const QString index = dsd_qt::json_store_path(QStringLiteral("imported_files.json"));
    const QByteArray junk("[{\"name\":\"county.csv\"");
    expect("unreadable index: fixture", QDir().mkpath(QFileInfo(index).absolutePath()) && write_file(index, junk));
    dsd_qt::ImportedFilesModel model(&host);
    expect("unreadable index: loads empty", model.rowCount() == 0 && model.takePrunedPaths().isEmpty());
    expect("unreadable index: nothing moves at load", read_file(index) == junk);
    const QVariantMap imported = importAndWait(model, QUrl::fromLocalFile(source).toString(),
                                               QStringLiteral("county.csv"), QStringLiteral("group"));
    expect("unreadable index: the import saves", imported.value(QStringLiteral("ok")).toBool());
    expect("unreadable index: kept byte for byte", read_file(index + QStringLiteral(".unreadable-1")) == junk);
    expect("unreadable index: the new index has the import",
           dsd_qt::json_store_load_array(QStringLiteral("imported_files.json")).size() == 1);
}

#ifndef _WIN32 // Windows looks a file up without asking for its folder's permission
/* Issue #828: a stored copy in a folder that cannot be searched is not known to be gone. Its row stays and is not
 * handed on for its references to be cleared; only a confirmed absence prunes it. */
void
test_unsearchable_copy_is_not_pruned() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    const QString folder =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/locked");
    const QString path = folder + QStringLiteral("/county.csv");
    expect("unsearchable: folder", QDir().mkpath(folder) && write_file(path, "TG,Mode,Name\n1,D,One\n"));
    QJsonObject row;
    row.insert(QStringLiteral("name"), QStringLiteral("county.csv"));
    row.insert(QStringLiteral("path"), path);
    row.insert(QStringLiteral("type"), QStringLiteral("group"));
    expect("unsearchable: index", dsd_qt::json_store_save_array(QStringLiteral("imported_files.json"), {row}));
    const QString index = dsd_qt::json_store_path(QStringLiteral("imported_files.json"));
    const QByteArray stored = read_file(index);
    if (geteuid() == 0) {
        DSD_FPRINTF(stderr, "note: running as root, the unsearchable-folder case is skipped\n");
    } else {
        expect("unsearchable: locked", chmod(QFile::encodeName(folder).constData(), 0000) == 0);
        {
            dsd_qt::ImportedFilesModel model(&host);
            expect("unsearchable: the row stays", model.rowCount() == 1 && model.takePrunedPaths().isEmpty());
        }
        expect("unsearchable: unlocked", chmod(QFile::encodeName(folder).constData(), 0700) == 0);
        expect("unsearchable: the index is not rewritten", read_file(index) == stored);
    }
    expect("unsearchable: the copy is removed", QFile::remove(path));
    dsd_qt::ImportedFilesModel model(&host);
    expect("unsearchable: a confirmed absence prunes",
           model.rowCount() == 0 && model.takePrunedPaths() == QStringList{path});
}
#endif

void
test_export_registration_in_place() {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const int before = model.count();
    const QString path = model.newTalkgroupListPath();
    expect("generated path is unique", path != model.newTalkgroupListPath());
    expect("destination is not registered before completion", model.count() == before && !QFile::exists(path));
    expect("missing export cannot be registered", !model.registerTalkgroupList(path));
    const QByteArray csv("id,mode,name,priority,preempt\n42,A,Dispatch,50,1\n");
    expect("write canonical export", write_file(path, csv));
    expect("register existing export", model.registerTalkgroupList(path));
    expect("same path and bytes retained", model.get(model.rowForPath(path)).value("path").toString() == path
                                               && read_file(path) == csv && model.count() == before + 1);
    expect("register completion only once", model.registerTalkgroupList(path) && model.count() == before + 1);
    QTemporaryDir outside;
    const QString external = outside.filePath("external.csv");
    expect("write outside fixture", write_file(external, csv));
    expect("outside path refused without deleting it",
           !model.registerTalkgroupList(external) && QFile::exists(external));
    model.remove(model.rowForPath(path));
}

/* Issue #748: groupListCounts() reads the file as it is now, where a library row's counts are from its import, and
 * reads a file outside the library the same way. */
void
test_group_list_counts_read_the_file_now() {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString path = model.newTalkgroupListPath();
    const auto counts = [&model](const QString& file) {
        const QVariantMap map = model.groupListCounts(file);
        return QStringLiteral("%1 %2 %3")
            .arg(map.value("ok").toBool() ? QStringLiteral("ok") : QStringLiteral("unread"))
            .arg(map.value("accepted").toInt())
            .arg(map.value("skipped").toInt());
    };
    expect("write the list", write_file(path, QByteArray("id,mode,name\n1001,A,Dispatch\n1002,A,Fire\n")));
    expect("register the list", model.registerTalkgroupList(path));
    expect("rows counted", counts(path) == QStringLiteral("ok 2 0"));
    expect("emptied in place", write_file(path, QByteArray("id,mode,name\n")));
    expect("an emptied list has none, whatever its import counted",
           counts(path) == QStringLiteral("ok 0 0")
               && model.get(model.rowForPath(path)).value("accepted").toInt() == 2);
    expect("a ';' list", write_file(path, QByteArray("id;mode;name\n1001;A;Dispatch\n")));
    expect("rows it cannot use are skipped", counts(path) == QStringLiteral("ok 0 1"));
    const QTemporaryDir outside;
    const QString external = outside.filePath("external.csv");
    expect("write outside fixture", write_file(external, QByteArray("id,mode,name\n1001,A,Dispatch\n")));
    expect("a file outside the library is read too", counts(external) == QStringLiteral("ok 1 0"));
    expect("an outside ';' list", write_file(external, QByteArray("id;mode;name\n1001;A;Dispatch\n")));
    expect("an outside list's unusable rows are skipped", counts(external) == QStringLiteral("ok 0 1"));
    expect("file removed", QFile::remove(path));
    expect("a missing file is not read", counts(path) == QStringLiteral("unread 0 0"));
    expect("no path is not read", counts(QString()) == QStringLiteral("unread 0 0"));
    model.remove(model.rowForPath(path));
}

/* The decoder's side of a session using a row's group file: its own list, loaded from that file. */
struct DecoderList {
    dsd_opts* opts = static_cast<dsd_opts*>(calloc(1, sizeof(dsd_opts)));
    dsd_state* state = static_cast<dsd_state*>(calloc(1, sizeof(dsd_state)));

    explicit DecoderList(const QString& path) {
        if (opts != nullptr && state != nullptr) {
            DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path.toUtf8().constData());
            loaded = dsd_tg_policy_reload_group_file(opts, state) == 0;
        }
    }

    ~DecoderList() {
        if (state != nullptr) {
            dsd_state_ext_free_all(state);
        }
        free(state);
        free(opts);
    }

    DecoderList(const DecoderList&) = delete;
    DecoderList& operator=(const DecoderList&) = delete;

    int
    save() {
        return dsd_tg_policy_write_group_file(opts, state);
    }

    int
    appendAlias(uint32_t id) {
        dsd_tg_policy_entry alias;
        if (dsd_tg_policy_make_exact_entry(id, "D", "Learned", DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS, &alias) != 0
            || dsd_tg_policy_learn_exact(state, &alias) != DSD_TG_POLICY_LEARN_ADDED) {
            return -100;
        }
        return dsd_tg_policy_append_group_file_row(opts, state, &alias, "");
    }

    bool loaded = false;
};

/* Imports refuses to remove any talkgroup list or channel map while a session runs (#962): the decoder keeps writing its
 * list, a scan keeps other targets' lists to come back to, and a removed one would be recreated outside the library.
 * Other kinds stay removable. Update from file still replaces the session's list in place for it to reload (discussion
 * #748), its talkgroup edits still land, and once the session stops the files can go. */
void
test_session_files_kept_while_listening() {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir fixtures;
    const auto groups = fixtures.filePath("session-groups.csv");
    const auto map = fixtures.filePath("session-map.csv");
    const auto other = fixtures.filePath("other-groups.csv");
    const auto aliases = fixtures.filePath("aliases.csv");
    const auto update = fixtures.filePath("update.csv");
    expect("in use: fixtures",
           write_file(groups, "id,mode,name\n123,A,Dispatch\n") && write_file(map, "channel,frequency\n1,851012500\n")
               && write_file(other, "id,mode,name\n789,A,Other\n") && write_file(aliases, "id,name\n1001,Unit 1\n")
               && write_file(update, "id,mode,name\n456,A,Picked\n"));
    const QString groupPath = importAndWait(model, groups, "session-groups.csv", "group").value("path").toString();
    const QString chanPath = importAndWait(model, map, "session-map.csv", "chan").value("path").toString();
    const QString otherPath = importAndWait(model, other, "other-groups.csv", "group").value("path").toString();
    const QString aliasPath = importAndWait(model, aliases, "aliases.csv", "src").value("path").toString();
    expect("in use: an alias list imports", !aliasPath.isEmpty());
    DecoderList decoder(groupPath);
    expect("in use: the decoder loads its list", decoder.loaded);
    host.running = true;

    const int groupRow = model.rowForPath(groupPath);
    expect("in use: talkgroup lists and channel maps are held",
           model.usedBySession(groupRow) && model.usedBySession(model.rowForPath(chanPath))
               && model.usedBySession(model.rowForPath(otherPath)));
    expect("in use: the talkgroup list cannot be removed", !model.canRemove(groupRow) && !model.remove(groupRow));
    expect("in use: nor the channel map",
           !model.canRemove(model.rowForPath(chanPath)) && !model.remove(model.rowForPath(chanPath)));
    expect("in use: nor another list, which a scan target could come back to",
           !model.canRemove(model.rowForPath(otherPath)));
    expect("in use: another kind can go",
           aliasPath.isEmpty()
               || (!model.usedBySession(model.rowForPath(aliasPath)) && model.canRemove(model.rowForPath(aliasPath))));
    const QVariantMap replaced = importAndWait(model, update, "update.csv", "group", groupPath);
    expect("in use: an update from a picked file replaces it in place",
           replaced.value("ok").toBool() && replaced.value("path").toString() == groupPath
               && read_file(groupPath).contains("456,A,Picked"));
    expect("in use: the session reloads the update", dsd_tg_policy_reload_group_file(decoder.opts, decoder.state) == 0);

    // The session's talkgroup edit lands in the file, which is still the library's.
    expect("in use: the decoder changes a talkgroup", dsd_tg_policy_set_mode(decoder.state, 456, 456, "B") == 0);
    expect("in use: and writes its list", decoder.save() == 0);
    expect("in use: the file and its row stay",
           QFile::exists(groupPath) && model.rowForPath(groupPath) >= 0 && read_file(groupPath).contains("456,B"));
    expect("in use: the channel map stays", QFile::exists(chanPath) && model.rowForPath(chanPath) >= 0);

    // A session coming up, or one the host does not know the state of yet, holds them too.
    host.running = false;
    host.phase = dsd_qt::DecoderHost::Starting;
    expect("starting: a talkgroup list is held", !model.canRemove(model.rowForPath(otherPath)));
    // A file an import adopted moments ago is named by nothing yet: an import that fails after it takes it back even
    // while a session starts.
    const QVariantMap adopted = model.importGeneratedFile(other, "Adopted groups.csv", "group", QVariantMap());
    const QString adoptedPath = adopted.value("path").toString();
    expect("starting: the just-adopted file is held from the user", !model.canRemove(model.rowForPath(adoptedPath)));
    expect("starting: the import takes it back",
           model.takeBackAdopted({adoptedPath}) && model.rowForPath(adoptedPath) < 0 && !QFile::exists(adoptedPath));
    host.phase = -1;
    host.known = false;
    expect("unknown: a talkgroup list is held", !model.canRemove(model.rowForPath(otherPath)));
    host.known = true;
    // The screen already reads Failed while the service still stops (Android): the live answer holds them too.
    host.phase = dsd_qt::DecoderHost::Failed;
    host.engine = true;
    expect("stopping behind Failed: a talkgroup list is held", !model.canRemove(model.rowForPath(otherPath)));
    host.engine = false;
    host.phase = -1;

    // Add sites reuses a list only while it is a regular file it can open: never a link left at its path.
    expect("readable: a library list", model.rowFileReadable(otherPath));
    const QString moved = otherPath + QStringLiteral(".moved");
    expect("readable: moved aside", QFile::rename(otherPath, moved));
    const bool linked = dsd_test_qt_symlink(moved, otherPath);
    expect("readable: a link at the path is not reused", linked && !model.rowFileReadable(otherPath));
    expect("readable: put back", (!linked || QFile::remove(otherPath)) && QFile::rename(moved, otherPath));

    // Stopped: the files are the library's alone again.
    expect("stopped: the list can go", model.canRemove(model.rowForPath(groupPath)));
    for (const QString& path : {groupPath, chanPath, otherPath, aliasPath}) {
        if (!path.isEmpty()) {
            expect("stopped: removed", model.remove(model.rowForPath(path)));
        }
    }
}

/* Wait, two seconds at most, until another thread is blocked on the managed-file lock or @p done is set. */
void
wait_for_lock_waiter(const std::atomic<bool>& done) {
    for (int i = 0; i < 2000 && dsd_managed_file_test_waiters() < 1 && !done.load(); i++) {
        dsd_sleep_ms(1);
    }
}

struct CheckedRace {
    std::atomic<bool> atChecked{false};
    std::atomic<bool> qtDone{false};
};

// The races the managed-file hook drives (the hook takes no context pointer).
std::unique_ptr<CheckedRace> g_checked_race;

void
race_at_checked(dsd_managed_file_step step) {
    CheckedRace* race = g_checked_race.get();
    if (race != nullptr && step == DSD_MANAGED_FILE_STEP_CHECKED && !race->atChecked.exchange(true)) {
        wait_for_lock_waiter(race->qtDone);
    }
}

/* Discussion #748 follow-up R4: an "Update from file" (and a RadioReference refresh) of the session's group file
 * cannot land between the decoder's check of the file and its rewrite. The decoder saves on a worker and stops at
 * its checked point; the update starts then, and its move (#832: on the Qt thread, after the import worker staged
 * the copy) must wait for the save, and lands on top. The decoder's next save then refuses to write over the update
 * until the list is reloaded. */
void
test_update_waits_for_decoder_rewrite(bool viaRefresh) {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir fixtures;
    const auto original = fixtures.filePath("original.csv");
    const auto replacement = fixtures.filePath("replacement.csv");
    const QByteArray update("id,mode,name\n123,A,Original\n456,A,Added\n");
    expect("race fixture", write_file(original, "id,mode,name\n123,A,Original\n") && write_file(replacement, update));
    const auto path = importAndWait(model, original, "race.csv", "group").value("path").toString();
    const int row = model.rowForPath(path);
    DecoderList decoder(path);
    expect("race decoder load", row >= 0 && decoder.loaded);
    if (row < 0 || !decoder.loaded) {
        return;
    }
    expect("race decoder lockout", dsd_tg_policy_set_mode(decoder.state, 123, 123, "B") == 0);

    g_checked_race = std::make_unique<CheckedRace>();
    CheckedRace& race = *g_checked_race;
    int saved = -100;
    dsd_managed_file_test_set_hook(race_at_checked);
    std::thread saver([&decoder, &saved] { saved = decoder.save(); });
    for (int i = 0; i < 2000 && !race.atChecked.load(); i++) {
        dsd_sleep_ms(1);
    }
    const QVariantMap result =
        viaRefresh ? model.refreshGeneratedFile(row, replacement)
                   : importAndWait(model, QUrl::fromLocalFile(replacement).toString(), "update.csv", "group", path);
    race.qtDone = true;
    saver.join();
    dsd_managed_file_test_set_hook(nullptr);
    expect("race decoder reached its checked point", race.atChecked.load());
    expect("race decoder saved", saved == 0);
    expect(viaRefresh ? "race refresh applied" : "race update applied", result.value("ok").toBool());
    expect(viaRefresh ? "race refresh is on disk" : "race update is on disk", read_file(path) == update);
    expect("race next save refuses the unreloaded update", decoder.save() == 2);
    expect("race update stays", read_file(path) == update);
    model.remove(model.rowForPath(path));
    g_checked_race.reset();
}

// Whether a replacement reached its installed point, for the hook below (the hook takes no context pointer).
std::atomic<bool> g_update_installed{false};

void
note_installed(dsd_managed_file_step step) {
    if (step == DSD_MANAGED_FILE_STEP_INSTALLED) {
        g_update_installed = true;
    }
}

/* The move of an update or RadioReference refresh is its last step (#832), so a failure before it, here the library
 * index that cannot be saved, leaves the file as it was: nothing was installed, so nothing is rolled back over a
 * newer file, and a decoder alias append after the failure lands and its next save goes through (R4). */
void
test_failed_update_leaves_the_file(bool viaRefresh) {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir fixtures;
    const auto original = fixtures.filePath("original.csv");
    const auto replacement = fixtures.filePath("replacement.csv");
    const QByteArray before("id,mode,name\n123,A,Original\n");
    expect("failed update fixture",
           write_file(original, before) && write_file(replacement, "id,mode,name\n321,B,Replacement\n"));
    const auto path = importAndWait(model, original, "rollback.csv", "group").value("path").toString();
    const int row = model.rowForPath(path);
    auto decoderOwner = std::make_unique<DecoderList>(path);
    DecoderList& decoder = *decoderOwner;
    expect("failed update decoder load", row >= 0 && decoder.loaded);
    if (row < 0 || !decoder.loaded) {
        return;
    }
    const auto store = dsd_qt::json_store_path("imported_files.json");
    expect("failed update move metadata store", QFile::rename(store, store + ".held"));
    expect("failed update block metadata write", QDir().mkdir(store));
    g_update_installed = false;
    dsd_managed_file_test_set_hook(note_installed);
    const QVariantMap result = viaRefresh ? model.refreshGeneratedFile(row, replacement)
                                          : importAndWait(model, QUrl::fromLocalFile(replacement).toString(),
                                                          "replacement.csv", "group", path);
    dsd_managed_file_test_set_hook(nullptr);
    expect("failed update unblock metadata write", QDir().rmdir(store) && QFile::rename(store + ".held", store));
    expect("failed update reports failure", !result.value("ok").toBool());
    expect("failed update installed nothing", !g_update_installed.load());
    expect("failed update keeps the file", read_file(path) == before);
    expect("failed update alias appended", decoder.appendAlias(789) == 0);
#ifdef _WIN32
    const QByteArray lineEnd("\r\n"); // the decoder writes the list as the platform's text
#else
    const QByteArray lineEnd("\n");
#endif
    expect("failed update alias landed", read_file(path) == before + "789,D,Learned" + lineEnd);
    expect("failed update decoder save after both", decoder.save() == 0);
    model.remove(model.rowForPath(path));
}

/* A RadioReference library file updated with the user's own bytes no longer describes the site the saved systems
 * naming it came from. They let go of it once the bytes are there, or may be: an update that fails (its file open
 * elsewhere on Windows, a folder that cannot be written) leaves the file and costs them nothing. When their own save
 * fails after it, the update stands and its result says so (`sitesKept`). A RadioReference refresh keeps the site, and
 * so does an update of a file that never came from RadioReference (the site's own key list): it says nothing about the
 * site. */
void
test_user_replace_lets_go_after_the_move() {
    TestHost host;
    dsd_qt::SavedSystemsModel systems;
    while (systems.count() > 0 && systems.remove(0)) {}
    QTemporaryDir fixtures;
    const auto original = fixtures.filePath("original.csv");
    const auto replacement = fixtures.filePath("replacement.csv");
    const auto keys = fixtures.filePath("keys.csv");
    const auto newKeys = fixtures.filePath("new-keys.csv");
    const QByteArray before("id,mode,name\n123,A,Original\n");
    const QByteArray after("id,mode,name\n321,B,Replacement\n");
    expect("lets go: fixtures", write_file(original, before) && write_file(replacement, after)
                                    && write_file(keys, "id,value\n1,12345\n")
                                    && write_file(newKeys, "id,value\n2,67890\n"));
    QString path;
    QString keyPath;
    {
        dsd_qt::ImportedFilesModel library(&host);
        const QVariantMap origin{{"origin", "radioreference"}, {"rrSid", 12}, {"rrSiteIds", "3"}, {"rrKind", "group"}};
        path = library.importGeneratedFile(original, "SARA group.csv", "group", origin).value("path").toString();
        keyPath = importAndWait(library, keys, "keys.csv", "keysDec").value("path").toString();
    }
    expect("lets go: library files", !path.isEmpty() && !keyPath.isEmpty());
    const QVariantMap place{{"states", QVariantList{QVariantMap{{"stid", 19}, {"name", "Iowa"}}}}};
    const QVariantMap site{{"name", "SARA — North"}, {"rrSid", 12},      {"rrSiteId", 3},      {"siteName", "North"},
                           {"siteLat", 41.6},        {"siteLon", -91.6}, {"hasSitePos", true}, {"groupCsvPath", path},
                           {"keyCsvPath", keyPath},  {"place", place}};
    expect("lets go: a grouped site names both files", systems.add(site) && systems.setAvoidSite(0, true));
    const auto grouped = [&systems]() {
        const QVariantMap row = systems.get(0);
        return row.value("rrSid").toInt() == 12 && row.value("rrSiteId").toInt() == 3 && row.value("avoidSite").toBool()
               && row.value("siteName") == "North" && row.value("hasSitePos").toBool()
               && !row.value("place").toMap().isEmpty();
    };
    const auto cleared = [&systems, &path]() {
        const QVariantMap row = systems.get(0);
        return row.value("rrSid").toInt() == 0 && row.value("rrSiteId").toInt() == 0
               && row.value("siteName").toString().isEmpty() && !row.value("hasSitePos").toBool()
               && row.value("place").toMap().isEmpty() && row.value("groupCsvPath") == path;
    };
    const auto letGo = [&systems](const QString& stored) { return systems.invalidatePathProvenance(stored); };
    const QString url = QUrl::fromLocalFile(replacement).toString();
    const auto importedAgain = [&](dsd_qt::ImportedFilesModel& library) {
        const QVariantMap origin{{"origin", "radioreference"}, {"rrSid", 12}, {"rrSiteIds", "3"}, {"rrKind", "group"}};
        library.remove(library.rowForPath(path));
        dsd_qt::ImportedFilesModel again(&host);
        expect("lets go: imported again",
               again.importGeneratedFile(original, "SARA group.csv", "group", origin).value("path") == path);
        expect("lets go: the site once more", systems.update(0, site) && systems.setAvoidSite(0, true) && grouped());
    };

    {
        // A RadioReference refresh is trusted: the rows keep their site.
        dsd_qt::ImportedFilesModel library(&host);
        library.setAfterUserReplace(letGo);
        expect("lets go: a refresh lands",
               library.refreshGeneratedFile(library.rowForPath(path), original).value("ok").toBool());
        expect("lets go: a refresh keeps the rows' site", grouped());
    }
    {
        // A file the user picked says nothing about the site: updating the site's keys keeps it grouped.
        dsd_qt::ImportedFilesModel library(&host);
        library.setAfterUserReplace(letGo);
        const QVariantMap updated = replaceAndWait(library, library.rowForPath(keyPath),
                                                   QUrl::fromLocalFile(newKeys).toString(), "new-keys.csv");
        expect("lets go: a key list update lands", updated.value("ok").toBool());
        expect("lets go: a key list update keeps the site", grouped());
    }
    {
        dsd_qt::ImportedFilesModel library(&host);
        library.setAfterUserReplace(letGo);
        const QString store = dsd_qt::json_store_path("saved_systems.json");
        expect("lets go: systems store blocked", QFile::rename(store, store + ".held") && QDir().mkdir(store));
        const QVariantMap updated = replaceAndWait(library, library.rowForPath(path), url, "replacement.csv");
        expect("lets go: systems store unblocked", QDir().rmdir(store) && QFile::rename(store + ".held", store));
        expect("lets go: a failed let-go does not refuse the update",
               updated.value("ok").toBool() && read_file(path) == after);
        expect("lets go: the result says the systems keep their site", updated.value("sitesKept").toBool());
        expect("lets go: the file is the user's own all the same",
               library.get(library.rowForPath(path)).value("origin") == "");
        expect("lets go: the rows keep their site", grouped());
        importedAgain(library);
    }
    {
        // The index cannot be saved: nothing was moved, so nothing is asked.
        dsd_qt::ImportedFilesModel library(&host);
        int calls = 0;
        library.setAfterUserReplace([&calls](const QString&) { return ++calls > 0; });
        const QString store = dsd_qt::json_store_path("imported_files.json");
        expect("lets go: index blocked", QFile::rename(store, store + ".held") && QDir().mkdir(store));
        const QVariantMap refused = replaceAndWait(library, library.rowForPath(path), url, "replacement.csv");
        expect("lets go: index unblocked", QDir().rmdir(store) && QFile::rename(store + ".held", store));
        expect("lets go: an unsaved index refuses the update",
               refused.value("error") == "save" && read_file(path) == before);
        expect("lets go: an unsaved index asks nothing of the rows", calls == 0);
    }
    {
        dsd_qt::ImportedFilesModel library(&host);
        library.setAfterUserReplace(letGo);
        library.setReplaceFile([](const QString&, const QString&) {
            errno = EIO;
            return -1;
        });
        const QVariantMap failed = replaceAndWait(library, library.rowForPath(path), url, "replacement.csv");
        expect("lets go: a failed install is reported", failed.value("error") == "local");
        expect("lets go: the file keeps its bytes after a failed install", read_file(path) == before);
        expect("lets go: the library keeps its provenance after a failed install",
               library.get(library.rowForPath(path)).value("origin") == "radioreference");
        expect("lets go: a failed install costs the rows nothing", grouped());
        dsd_qt::SavedSystemsModel reloaded;
        expect("lets go: nor after a restart",
               reloaded.get(0).value("rrSiteId").toInt() == 3 && reloaded.get(0).value("avoidSite").toBool());
    }
    {
        // The install fails, and the index cannot be put back either: the old bytes are there, so the row goes on
        // saying so, the next save of the index writes that, and a later update still ends the site.
        const QString index = dsd_qt::json_store_path("imported_files.json");
        {
            dsd_qt::ImportedFilesModel library(&host);
            library.setAfterUserReplace(letGo);
            library.setReplaceFile([&index](const QString&, const QString&) {
                expect("lets go: index blocked at the move",
                       QFile::rename(index, index + ".held") && QDir().mkdir(index));
                errno = EIO;
                return -1;
            });
            const QVariantMap failed = replaceAndWait(library, library.rowForPath(path), url, "replacement.csv");
            expect("lets go: index unblocked after the move",
                   QDir().rmdir(index) && QFile::rename(index + ".held", index));
            expect("lets go: an index that cannot be put back is reported",
                   failed.value("error") == "save" && !failed.value("detail").toString().isEmpty());
            const QVariantMap row = library.get(library.rowForPath(path));
            expect("lets go: the row says what the file still is", read_file(path) == before
                                                                       && row.value("origin") == "radioreference"
                                                                       && row.value("accepted").toInt() == 1);
            expect("lets go: and the systems keep their site", grouped());
            expect("lets go: another change saves the index",
                   importAndWait(library, original, "another.csv", "group").value("ok").toBool());
        }
        dsd_qt::ImportedFilesModel library(&host);
        expect("lets go: with the row as the file is",
               library.get(library.rowForPath(path)).value("origin") == "radioreference");
        library.setAfterUserReplace(letGo);
        expect("lets go: a later update ends the site",
               replaceAndWait(library, library.rowForPath(path), url, "replacement.csv").value("ok").toBool()
                   && cleared());
        importedAgain(library);
    }
    {
        // The install happened and was reported as failed (possible on a network folder): the file is the user's own by
        // then, and must not go on as RadioReference's, whose refresh would write over it.
        dsd_qt::ImportedFilesModel library(&host);
        library.setAfterUserReplace(letGo);
        library.setReplaceFile([](const QString& staged, const QString& stored) {
            const int rc = dsd_replace_file_with_temp(staged.toUtf8().constData(), stored.toUtf8().constData());
            errno = EIO;
            return rc == 0 ? -1 : rc;
        });
        const QVariantMap updated = replaceAndWait(library, library.rowForPath(path), url, "replacement.csv");
        expect("lets go: an install reported as failed lands",
               updated.value("ok").toBool() && read_file(path) == after);
        expect("lets go: its file is the user's own", library.get(library.rowForPath(path)).value("origin") == "");
        expect("lets go: and its rows let go of the site", cleared());
        importedAgain(library);
    }
    for (const bool systemsSave : {true, false}) {
        // It happened, was reported as failed, and cannot be told any more: someone else's file is there by then.
        dsd_qt::ImportedFilesModel library(&host);
        library.setAfterUserReplace(letGo);
        library.setReplaceFile([](const QString& staged, const QString& stored) {
            const bool done = dsd_replace_file_with_temp(staged.toUtf8().constData(), stored.toUtf8().constData()) == 0
                              && write_file(stored, "id,mode,name\n1,A,Theirs\n");
            errno = done ? EIO : EINVAL;
            return -1;
        });
        const QString store = dsd_qt::json_store_path("saved_systems.json");
        expect("lets go: systems store blocked for an untold one",
               systemsSave || (QFile::rename(store, store + ".held") && QDir().mkdir(store)));
        const QVariantMap untold = replaceAndWait(library, library.rowForPath(path), url, "replacement.csv");
        expect("lets go: systems store unblocked after it",
               systemsSave || (QDir().rmdir(store) && QFile::rename(store + ".held", store)));
        expect("lets go: an install that cannot be told is reported",
               untold.value("error") == "untold"
                   && untold.value("detail").toString().startsWith(QFileInfo(path).fileName() + " may or may not"));
        expect("lets go: the rows let go when nobody can tell, unless they cannot be saved",
               systemsSave ? cleared() : grouped());
        expect("lets go: and the report says when they could not be",
               untold.value("detail").toString().contains("The systems that use it could not be saved.")
                   == !systemsSave);
        expect("lets go: its file does not go on as RadioReference's",
               library.get(library.rowForPath(path)).value("origin") == "");
        dsd_qt::ImportedFilesModel reloaded(&host);
        expect("lets go: nor after a restart", reloaded.get(reloaded.rowForPath(path)).value("origin") == "");
        importedAgain(library);
    }
    {
        // Without a look at the staged file no outcome could be told, so nothing is begun.
        dsd_qt::ImportedFilesModel library(&host);
        library.setAfterUserReplace(letGo);
        g_staging_unseen = true;
        const QVariantMap refused = replaceAndWait(library, library.rowForPath(path), url, "replacement.csv");
        g_staging_unseen = false;
        expect("lets go: an unseen staged file is refused", refused.value("error") == "local");
        expect("lets go: with the file and the rows as they were",
               read_file(path) == before && grouped()
                   && library.get(library.rowForPath(path)).value("origin") == "radioreference");
    }
    {
        dsd_qt::ImportedFilesModel library(&host);
        bool movedFirst = false;
        library.setAfterUserReplace([&](const QString& stored) {
            movedFirst = stored == path && read_file(stored) == after && grouped();
            return letGo(stored);
        });
        const QVariantMap updated = replaceAndWait(library, library.rowForPath(path), url, "replacement.csv");
        expect("lets go: an update lands", updated.value("ok").toBool() && read_file(path) == after);
        expect("lets go: the file was there before the rows let go", movedFirst);
        expect("lets go: with nothing more to say", !updated.contains("sitesKept"));
        expect("lets go: and the rows let go of the site", cleared());
        expect("lets go: the file is the user's own now", library.get(library.rowForPath(path)).value("origin") == "");
        int calls = 0;
        library.setAfterUserReplace([&calls](const QString&) { return ++calls > 0; });
        expect("lets go: a second update",
               replaceAndWait(library, library.rowForPath(path), QUrl::fromLocalFile(original).toString(), "again.csv")
                   .value("ok")
                   .toBool());
        expect("lets go: the user's own file asks nothing of the rows", calls == 0);
        library.remove(library.rowForPath(path));
        library.remove(library.rowForPath(keyPath));
    }
    while (systems.count() > 0 && systems.remove(0)) {}
}

void
test_metadata_failure_keeps_file() {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir fixtures;
    const auto original = fixtures.filePath("original.csv");
    const auto replacement = fixtures.filePath("replacement.csv");
    const QByteArray before("id,mode,name\n123,A,Original\n");
    expect("metadata fixture", write_file(original, before));
    expect("metadata replacement", write_file(replacement, "id,mode,name\n321,B,Replacement\n"));
    const auto imported = importAndWait(model, original, "atomic.csv", "group");
    expect("metadata baseline import", imported.value("ok").toBool());
    const auto path = imported.value("path").toString();
    const int row = model.rowForPath(path);
    if (row < 0) {
        return;
    }
    const auto store = dsd_qt::json_store_path("imported_files.json");
    expect("move metadata store", QFile::rename(store, store + ".held"));
    expect("block metadata write", QDir().mkdir(store));
    expect("update reports metadata failure",
           !replaceAndWait(model, row, replacement, "replacement.csv").value("ok").toBool());
    expect("metadata failure preserves original bytes", read_file(path) == before);
    expect("metadata failure preserves counts", model.get(row).value("accepted").toInt() == 1);
    expect("unblock metadata write", QDir().rmdir(store) && QFile::rename(store + ".held", store));
    model.remove(row);
}

/* Issue #801: removal deletes the file before the row, and each step can run again. A file that will not delete keeps
 * its row, in memory and in the index; an index that will not save after the file went keeps the row too, and the
 * next call finishes the removal. */
void
test_remove_finishes_on_retry() {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir fixtures;
    const auto source = fixtures.filePath("talkgroups.csv");
    expect("removal fixture", write_file(source, "id,mode,name\n123,A,Dispatch\n"));
    const auto path = importAndWait(model, source, "removal.csv", "group").value("path").toString();
    const auto store = dsd_qt::json_store_path("imported_files.json");
    const auto indexed = [&store, &path]() { return read_file(store).contains(QFileInfo(path).fileName().toUtf8()); };
    const int count = model.count();
    // A non-empty directory where the file was: nothing deletes it as a file.
    expect("hold the stored file", QFile::rename(path, path + ".held"));
    expect("block the file delete", QDir().mkpath(path + "/inside"));
    expect("an undeletable file is reported", !model.remove(model.rowForPath(path)));
    expect("an undeletable file keeps its row", model.count() == count && model.rowForPath(path) >= 0 && indexed());
    expect("unblock the file delete", QDir(path).removeRecursively() && QFile::rename(path + ".held", path));
    // The file goes, then the index save fails.
    expect("move the index", QFile::rename(store, store + ".held"));
    expect("block the index save", QDir().mkdir(store));
    expect("an unsaved index is reported", !model.remove(model.rowForPath(path)));
    expect("the file went first", !QFile::exists(path));
    expect("an unsaved index keeps the row", model.count() == count && model.rowForPath(path) >= 0);
    expect("unblock the index save", QDir().rmdir(store) && QFile::rename(store + ".held", store));
    expect("the retry finishes", model.remove(model.rowForPath(path)));
    expect("the row is gone", model.count() == count - 1 && model.rowForPath(path) < 0 && !indexed());
}

/*
 * Issue #832: imports copy and check on the import worker and answer through importFinished(), once per id, queued.
 */

/* The answer to import @p id that @p spy caught: waits for it, and expects exactly one. */
QString
importsDirPath() {
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/imports");
}

/* Whether every request folder is gone; the worker removes each once its commit returned, so this waits a little. */
bool
stagingEmpty() {
    const auto empty = []() {
        return QDir(dsd_qt::ImportService::stagingRoot()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty();
    };
    for (int waits = 0; waits < kWaits && !empty(); waits++) {
        QThread::msleep(20);
    }
    return empty();
}

int
storedFileCount() {
    return static_cast<int>(QDir(importsDirPath()).entryList(QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot).size());
}

/* The accepted count the index on disk records for @p path; -1 when no row names it. */
int
indexedAccepted(const QString& path) {
    for (const auto& value : dsd_qt::json_store_load_array(QStringLiteral("imported_files.json"))) {
        const QJsonObject row = value.toObject();
        if (row.value(QStringLiteral("path")).toString() == path) {
            return row.value(QStringLiteral("accepted")).toInt();
        }
    }
    return -1;
}

/* Put a directory where the index is, so it cannot be saved; undo with unblockIndex(). */
bool
blockIndex() {
    const QString store = dsd_qt::json_store_path(QStringLiteral("imported_files.json"));
    if (!QFile::exists(store) && !write_file(store, "[]")) {
        return false;
    }
    return QFile::rename(store, store + QStringLiteral(".held")) && QDir().mkdir(store);
}

bool
unblockIndex() {
    const QString store = dsd_qt::json_store_path(QStringLiteral("imported_files.json"));
    return QDir().rmdir(store) && QFile::rename(store + QStringLiteral(".held"), store);
}

/* The library folder's read-only state, from makeImportsReadOnly() to makeImportsWritable(). */
std::unique_ptr<DsdTestDeniedAccess> g_importsLock;

/* Make the library folder read-only; false when this system still lets its owner add a file there (root). */
bool
makeImportsReadOnly() {
    const QString dir = importsDirPath();
    g_importsLock = std::make_unique<DsdTestDeniedAccess>(dir, DsdTestDeniedAccess::Access::Write);
    expect("the library folder is made read-only", g_importsLock->applied());
    QFile probe(dir + QStringLiteral("/probe"));
    if (probe.open(QIODevice::WriteOnly)) {
        probe.close();
        probe.remove();
        return false;
    }
    return true;
}

void
makeImportsWritable() {
    expect("the library folder is writable again", g_importsLock != nullptr && g_importsLock->restore());
    g_importsLock.reset();
}

/* A removal whose index save failed leaves its row naming a path whose file is gone. An import of the same name
 * before the retry must take another path: two rows sharing one file would let the retry delete the new file. */
void
test_publish_avoids_indexed_paths() {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    // One document name in two folders: a picked file keeps the name its provider gives it.
    QTemporaryDir fixtures;
    QTemporaryDir others;
    const auto first = fixtures.filePath("reserved.csv");
    const auto second = others.filePath("reserved.csv");
    const QByteArray secondBytes("id,mode,name\n456,A,Second\n");
    expect("reserved: fixtures", write_file(first, "id,mode,name\n123,A,First\n") && write_file(second, secondBytes));
    const auto path = importAndWait(model, first, "reserved.csv", "group").value("path").toString();
    expect("reserved: block the index", blockIndex());
    expect("reserved: an unsaved removal is reported", !model.remove(model.rowForPath(path)));
    expect("reserved: unblock the index", unblockIndex());
    expect("reserved: the old row still names the path", model.rowForPath(path) >= 0 && !QFile::exists(path));
    const QVariantMap again = importAndWait(model, second, "reserved.csv", "group");
    const QString newPath = again.value("path").toString();
    expect("reserved: the same name imports", again.value("ok").toBool());
    expect("reserved: under a path no row names", newPath != path && !newPath.isEmpty());
    expect("reserved: the old path holds nothing", !QFile::exists(path));
    expect("reserved: the new file holds its bytes", read_file(newPath) == secondBytes);
    expect("reserved: the retry finishes", model.remove(model.rowForPath(path)));
    expect("reserved: the new row and file stay", model.rowForPath(newPath) >= 0 && read_file(newPath) == secondBytes);
    model.remove(model.rowForPath(newPath));
}

void
test_async_import_outcomes() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QString groups = source.filePath("county.csv");
    expect("async group fixture", write_file(groups, "TG,Mode,Name\n101,D,Dispatch\n102,D,Fire\nbogus,D,Bad\n"));

    QSignalSpy importing(&model, &dsd_qt::ImportedFilesModel::importingChanged);
    QSignalSpy entries(&model, &dsd_qt::ImportedFilesModel::entriesChanged);
    QSignalSpy finished(&model, &dsd_qt::ImportedFilesModel::importFinished);
    const int revision = model.revision();
    const int id = model.beginImport(QUrl::fromLocalFile(groups).toString(), "county.csv", "group", {}, QString());
    expect("an import in progress is reported", model.importing() && importing.size() == 1);
    expect("an import is answered later, never inside beginImport()", finished.isEmpty() && model.count() == 0);
    const QVariantMap ok = waitForImport(finished, id);
    expect("async import succeeds", ok.value("ok").toBool() && ok.value("error").toString().isEmpty());
    expect("async import counts its rows", ok.value("accepted").toInt() == 2 && ok.value("skipped").toInt() == 1);
    expect("async import keeps the provider's name", ok.value("name") == "county.csv" && ok.value("type") == "group"
                                                         && ok.value("path") == importsDirPath() + "/county.csv");
    expect("async import stores the bytes", read_file(ok.value("path").toString()) == read_file(groups));
    expect("async import adds and saves a row", model.count() == 1 && model.rowForPath(ok.value("path").toString()) == 0
                                                    && indexedAccepted(ok.value("path").toString()) == 2);
    expect("an ended import is reported", !model.importing() && importing.size() == 2);
    expect("an added row changes the library revision", entries.size() == 1 && model.revision() != revision);

    const QString header = source.filePath("header.csv");
    expect("async empty fixture", write_file(header, "TG,Mode,Name\n"));
    const QVariantMap empty = importAndWait(model, header, "header.csv", "group");
    expect("a file with no usable row is kept and flagged",
           empty.value("ok").toBool() && empty.value("error") == "empty" && model.count() == 2);

    const QString large = source.filePath("large.csv");
    QFile oversized(large);
    expect("async oversized fixture", oversized.open(QIODevice::WriteOnly) && oversized.resize(32LL * 1024 * 1024 + 1));
    oversized.close();
    const QVariantMap tooLarge = importAndWait(model, large, "large.csv", "group");
    expect("a file over 32 MiB is refused with the limit",
           !tooLarge.value("ok").toBool() && tooLarge.value("error") == "too_large"
               && tooLarge.value("limitBytes").toLongLong() == 32LL * 1024 * 1024
               && tooLarge.value("name") == "large.csv");

    const QVariantMap unreadable = importAndWait(model, source.filePath("absent.csv"), "absent.csv", "group");
    expect("a missing document is a read failure",
           !unreadable.value("ok").toBool() && unreadable.value("error") == "read");

    // A file where the staging root belongs: no request folder can be made, so nothing can be copied locally.
    const QString staging = dsd_qt::ImportService::stagingRoot();
    // Once the worker has removed the earlier requests' folders: a removal still running would race this one.
    expect("block the staging root",
           stagingEmpty() && QDir(staging).removeRecursively() && write_file(staging, "not a folder"));
    const QVariantMap local = importAndWait(model, groups, "county.csv", "group");
    expect("a copy this device cannot write is a local failure",
           !local.value("ok").toBool() && local.value("error") == "local");
    expect("unblock the staging root", QFile::remove(staging));

    const QString badMap = source.filePath("tg-keys.csv");
    expect("async format fixture", write_file(badMap, "not a talkgroup row\n"));
    const QVariantMap format = importAndWait(model, badMap, "tg-keys.csv", "dmrTgKeys");
    expect("a file its type cannot parse is a format failure with its detail",
           !format.value("ok").toBool() && format.value("error") == "format" && format.contains("detail"));
    // The parser's own reason, naming the file as the user knows it, never the staging copy.
    const QString why = format.value("detail").toString();
    expect("a format failure says why the parser refused the file",
           why.contains("tg-keys.csv") && why.contains("no mappings") && !why.contains(staging) && why.at(0).isUpper());
    const QString badMode = source.filePath("bad-mode.csv");
    expect("bad mode fixture", write_file(badMode, "channel,frequency,mode\n1,851012500,warp\n"));
    const QString mode = importAndWait(model, badMode, "bad-mode.csv", "chan").value("detail").toString();
    expect("a channel map's reason names its row and the bad mode",
           mode.startsWith("Channel map file 'bad-mode.csv' row 2: invalid mode") && !mode.contains(staging));
    const QVariantMap unknown = importAndWait(model, groups, "county.csv", "futureType");
    expect("an unknown type is refused through the same answer",
           !unknown.value("ok").toBool() && unknown.value("error") == "format");
    expect("no failure adds a row or leaves a file", model.count() == 2 && storedFileCount() == 2);

    QSignalSpy pair(&model, &dsd_qt::ImportedFilesModel::importFinished);
    const int cancelled = model.beginImport(groups, "county.csv", "group", {}, QString());
    model.cancelImport(cancelled);
    const int after = model.beginImport(groups, "county.csv", "group", {}, QString());
    const QVariantMap cancel = waitForImport(pair, cancelled);
    expect("a cancelled import answers cancelled",
           !cancel.value("ok").toBool() && cancel.value("error") == "cancelled" && cancel.value("type") == "group");
    const QVariantMap next = waitForImport(pair, after);
    expect("an import after a cancel succeeds", next.value("ok").toBool() && model.count() == 3);
    expect("the cancelled copy left nothing", storedFileCount() == 3);

    QSignalSpy twice(&model, &dsd_qt::ImportedFilesModel::importFinished);
    const int first = model.beginImport(header, "header.csv", "group", {}, QString());
    const int second = model.beginImport(header, "header.csv", "group", {}, QString());
    const QVariantMap one = waitForImport(twice, first);
    const QVariantMap two = waitForImport(twice, second);
    expect("the same document picked twice gets two ids", first != second);
    expect("the same document picked twice gets two names",
           one.value("ok").toBool() && two.value("ok").toBool() && one.value("path") != two.value("path")
               && QFileInfo(two.value("path").toString()).fileName() == "header (3).csv");
    expect("both copies are listed", model.count() == 5 && twice.size() == 2);

    // Two different documents with the same name (two agencies both ship a "dup.csv"): both are kept.
    QTemporaryDir agencies;
    const QString dupA = agencies.filePath("a/dup.csv");
    const QString dupB = agencies.filePath("b/dup.csv");
    expect("same-name fixtures", QDir(agencies.path()).mkpath("a") && QDir(agencies.path()).mkpath("b")
                                     && write_file(dupA, "TG,Mode,Name\n101,D,Dispatch\n")
                                     && write_file(dupB, "TG,Mode,Name\n201,D,PD\n202,D,FD\n"));
    const QVariantMap dupOne = importAndWait(model, dupA, "dup.csv", "group");
    const QVariantMap dupTwo = importAndWait(model, dupB, "dup.csv", "group");
    const QString dupOnePath = dupOne.value("path").toString();
    const QString dupTwoPath = dupTwo.value("path").toString();
    expect("two documents of one name are both kept, at distinct paths",
           dupOne.value("ok").toBool() && dupTwo.value("ok").toBool() && model.count() == 7 && dupOnePath != dupTwoPath
               && model.rowForPath(dupOnePath) >= 0 && model.rowForPath(dupTwoPath) >= 0);
    expect("the second leaves the first document's bytes as they were",
           read_file(dupOnePath) == "TG,Mode,Name\n101,D,Dispatch\n"
               && read_file(dupTwoPath) == "TG,Mode,Name\n201,D,PD\n202,D,FD\n");

    while (model.count() > 0) {
        model.remove(0);
    }
}

/* A replace commits only over the row it began against: a refresh, a remove and re-add, or a new type in between makes
 * it stale, and the file keeps what the change in between wrote. */
void
test_async_replace_stale() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QString groups = source.filePath("groups.csv");
    const QByteArray refreshed("TG,Mode,Name\n7,D,Refreshed\n");
    const QString refresh = source.filePath("refresh.csv");
    const QString repick = source.filePath("repick.csv");
    expect("stale fixtures", write_file(groups, "TG,Mode,Name\n1,D,One\n") && write_file(refresh, refreshed)
                                 && write_file(repick, "TG,Mode,Name\n2,D,Two\n3,D,Three\n"));
    const QString stored = importAndWait(model, groups, "groups.csv", "group").value("path").toString();

    QSignalSpy spy(&model, &dsd_qt::ImportedFilesModel::importFinished);
    int id = model.beginImport(repick, "repick.csv", "group", {}, stored);
    expect("refresh between begin and commit",
           model.refreshGeneratedFile(model.rowForPath(stored), refresh).value("ok").toBool());
    QVariantMap result = waitForImport(spy, id);
    expect("a replace after a refresh is stale", !result.value("ok").toBool() && result.value("error") == "stale");
    expect("a stale replace keeps the refreshed bytes", read_file(stored) == refreshed);
    expect("a stale replace keeps the refreshed counts", model.get(model.rowForPath(stored)).value("accepted") == 1);

    id = model.beginImport(repick, "repick.csv", "group", {}, stored);
    expect("remove between begin and commit", model.remove(model.rowForPath(stored)));
    expect("re-add at the same path", importAndWait(model, groups, "groups.csv", "group").value("path") == stored);
    result = waitForImport(spy, id);
    expect("a replace after a remove and re-add is stale", result.value("error") == "stale");
    expect("the re-added file stays", read_file(stored) == read_file(groups));

    id = model.beginImport(repick, "repick.csv", "group", {}, stored);
    expect("remove before a new type", model.remove(model.rowForPath(stored)));
    expect("re-add as another type", importAndWait(model, groups, "groups.csv", "src").value("path") == stored);
    result = waitForImport(spy, id);
    expect("a replace after a type change is stale", result.value("error") == "stale");
    expect("the re-typed row stays", model.get(model.rowForPath(stored)).value("type") == "src");

    const QVariantMap missing = importAndWait(model, repick, "repick.csv", "group", stored + ".gone");
    expect("a replace of no row is refused as changed (#829)",
           missing.value("error") == "changed"
               && missing.value("detail") == "That file changed while you were picking. Try again.");
    const QVariantMap wrongType = importAndWait(model, repick, "repick.csv", "group", stored);
    expect("a replace as another type is refused", wrongType.value("error") == "path");
    expect("refusals change nothing", model.count() == 1 && read_file(stored) == read_file(groups));
    model.remove(model.rowForPath(stored));
}

/* Issue #832 (B11) and #748: the running engine reads a target list, so replacing one is refused while the decoder
 * runs: at the start and again at the commit. A talkgroup list is replaced while it runs: its move takes the
 * managed-file lock the engine's own writes take, and the Imports screen asks the session to reload it. */
void
test_group_replace_busy() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QString groups = source.filePath("groups.csv");
    const QString repick = source.filePath("repick.csv");
    const QString targets = source.filePath("targets.csv");
    const QString retarget = source.filePath("retarget.csv");
    const QByteArray header("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n");
    const QByteArray keptTargets = header + "one,p25-conventional,851500000,,,,\n";
    expect("busy fixtures",
           write_file(groups, "TG,Mode,Name\n1,D,One\n") && write_file(repick, "TG,Mode,Name\n2,D,Two\n3,D,Three\n")
               && write_file(targets, keptTargets)
               && write_file(retarget,
                             header + "one,p25-conventional,851500000,,,,\n" + "two,p25-conventional,852500000,,,,\n"));
    const QString storedGroups = importAndWait(model, groups, "groups.csv", "group").value("path").toString();
    const QString storedTargets = importAndWait(model, targets, "targets.csv", "trunkTargets").value("path").toString();
    const int groupRow = model.rowForPath(storedGroups);
    const int targetRow = model.rowForPath(storedTargets);
    expect("busy rows", groupRow >= 0 && targetRow >= 0);

    host.running = true;
    const QVariantMap group = importAndWait(model, repick, "repick.csv", "group", storedGroups);
    expect("a group replace runs while decoding",
           group.value("ok").toBool() && group.value("path") == storedGroups
               && model.get(model.rowForPath(storedGroups)).value("accepted") == 2);

    const QVariantMap atStart = importAndWait(model, retarget, "retarget.csv", "trunkTargets", storedTargets);
    expect("a target replace is refused at the start while decoding",
           atStart.value("error") == "busy"
               && atStart.value("detail") == "Stop the decoder before replacing target files.");
    expect("a refused replace keeps the file", read_file(storedTargets) == keptTargets);

    host.running = false;
    QSignalSpy spy(&model, &dsd_qt::ImportedFilesModel::importFinished);
    const int id = model.beginImport(retarget, "retarget.csv", "trunkTargets", {}, storedTargets);
    host.running = true;
    const QVariantMap atCommit = waitForImport(spy, id);
    expect("a target replace is refused at the commit once decoding started", atCommit.value("error") == "busy");
    expect("a replace refused at the commit keeps the file", read_file(storedTargets) == keptTargets);

    host.running = false;
    const QVariantMap stopped = importAndWait(model, retarget, "retarget.csv", "trunkTargets", storedTargets);
    expect("a target replace runs once the decoder stopped",
           stopped.value("ok").toBool() && stopped.value("path") == storedTargets);
    model.remove(model.rowForPath(storedTargets));
    model.remove(model.rowForPath(storedGroups));
}

/* The replace order: the index is saved first, then the file moves over the old one. Either step failing leaves the
 * old index and the old bytes. */
void
test_replace_failures() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QString groups = source.filePath("groups.csv");
    const QString repick = source.filePath("repick.csv");
    const QByteArray kept("TG,Mode,Name\n1,D,One\n");
    expect("replace failure fixtures",
           write_file(groups, kept) && write_file(repick, "TG,Mode,Name\n2,D,Two\n3,D,Three\n"));
    const QString stored = importAndWait(model, groups, "groups.csv", "group").value("path").toString();
    const int row = model.rowForPath(stored);

    expect("block the index", blockIndex());
    const QVariantMap unsaved = importAndWait(model, repick, "repick.csv", "group", stored);
    expect("unblock the index", unblockIndex());
    expect("an index that will not save fails the replace", unsaved.value("error") == "save");
    expect("an unsaved replace keeps the old bytes and counts",
           read_file(stored) == kept && model.get(row).value("accepted") == 1 && indexedAccepted(stored) == 1);

    QSignalSpy entries(&model, &dsd_qt::ImportedFilesModel::entriesChanged);
    if (makeImportsReadOnly()) {
        const QVariantMap unpublished = importAndWait(model, repick, "repick.csv", "group", stored);
        expect("a file that will not move fails the replace", unpublished.value("error") == "local");
        expect("an unpublished replace puts the old index back", indexedAccepted(stored) == 1);
        expect("an unpublished replace keeps the old bytes and counts",
               read_file(stored) == kept && model.get(row).value("accepted") == 1 && entries.isEmpty());

        // A RadioReference refresh shares the order and its rollback (B6).
        const QVariantMap refreshed = model.refreshGeneratedFile(row, repick);
        expect("a refresh whose file will not move fails", refreshed.value("error") == "local");
        expect("a failed refresh puts the old index back and keeps the bytes",
               indexedAccepted(stored) == 1 && read_file(stored) == kept && model.get(row).value("accepted") == 1);
        makeImportsWritable();
    } else {
        makeImportsWritable();
        DSD_FPRINTF(stderr, "SKIP: this system lets the owner write a read-only folder\n");
    }
    const QVariantMap replaced = importAndWait(model, repick, "repick.csv", "group", stored);
    expect("the replace succeeds once both can be written",
           replaced.value("ok").toBool() && indexedAccepted(stored) == 2 && read_file(stored) == read_file(repick));
    model.remove(row);
}

/* Issue #1037 S6: a key file with data rows none of which loads is a file the decoder refuses, so the library does not
   take it, as a new import or as the replacement of a key file it holds (the old bytes and counts stay). A header-only
   key file is still taken, with no rows. */
void
test_key_file_without_usable_row() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QString good = source.filePath("keys.csv");
    const QString holes = source.filePath("holes.csv");
    const QString bad = source.filePath("bad.csv");
    const QString header = source.filePath("header.csv");
    const QByteArray kept("id,value\n1A,0123456789\n");
    expect("unusable key fixtures",
           write_private_file(good, kept) && write_private_file(holes, "id,value\n1A,,AA\n1B,BB,,CC\n")
               && write_private_file(bad, "id,value\n5,,70\nxyz,70\n") && write_private_file(header, "id,value\n"));

    int accepted = -1;
    int skipped = -1;
    expect("validate refuses a hex key file with no usable row",
           !dsd_qt::ImportedFilesModel::validate(holes, "keysHex", &accepted, &skipped));
    expect("validate refuses a decimal key file with no usable row",
           !dsd_qt::ImportedFilesModel::validate(bad, "keysDec", &accepted, &skipped));
    expect("validate takes a header-only key file",
           dsd_qt::ImportedFilesModel::validate(header, "keysHex", &accepted, &skipped) && accepted == 0);

    const QVariantMap refused = importAndWait(model, holes, "holes.csv", "keysHex");
    expect("an import with no usable key row fails as a format error",
           !refused.value("ok").toBool() && refused.value("error") == "format" && model.rowCount() == 0);
    const QVariantMap empty = importAndWait(model, header, "header.csv", "keysDec");
    expect("a header-only key file imports with no rows", empty.value("ok").toBool() && empty.value("accepted") == 0);
    model.remove(model.rowForPath(empty.value("path").toString()));

    const QString stored = importAndWait(model, good, "keys.csv", "keysHex").value("path").toString();
    const int row = model.rowForPath(stored);
    expect("a key file to replace", row >= 0 && model.get(row).value("accepted") == 1);
    const QVariantMap replaced = importAndWait(model, holes, "holes.csv", "keysHex", stored);
    expect("a replacement with no usable key row fails", !replaced.value("ok").toBool());
    expect("the refused replacement keeps the old bytes and counts",
           read_file(stored) == kept && model.get(row).value("accepted") == 1);
    model.remove(row);
}

/* Issue #832 (B8): a list the export flow is told was added must still be listed after a restart. */
void
test_register_unsaved_export() {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const int before = model.count();
    const QString stored = model.newTalkgroupListPath();
    expect("unsaved export fixture", write_file(stored, "id,mode,name,priority,preempt\n42,A,Dispatch,50,1\n"));
    expect("block the index for registration", blockIndex());
    const bool registered = model.registerTalkgroupList(stored);
    expect("unblock the index after registration", unblockIndex());
    expect("an export the index cannot record is not registered", !registered);
    expect("an unrecorded export adds no row", model.count() == before && model.rowForPath(stored) < 0);
    expect("an unrecorded export keeps the engine's file", QFile::exists(stored));
    expect("a later registration records it", model.registerTalkgroupList(stored) && model.count() == before + 1);
    model.remove(model.rowForPath(stored));
}

/* Issue #903 (S1): an export's name is held only while its Save request lasts. A release (the request ended with no row
 * for it) gives it back, and so does a registration: from then on the library row holds the name. */
void
test_export_reservations_released() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QByteArray csv("TG,Mode,Name\n1,D,One\n");
    const auto importNamed = [&](const QString& reserved) {
        const QString name = QFileInfo(reserved).fileName();
        const QString picked = source.filePath(name);
        if (!write_file(picked, csv)) {
            return QString();
        }
        return importAndWait(model, picked, name, "group").value("path").toString();
    };

    const QString refused = model.newTalkgroupListPath();
    model.releaseTalkgroupListPath(refused);
    expect("a released export name can be imported again", importNamed(refused) == refused);
    model.remove(model.rowForPath(refused));

    const QString exported = model.newTalkgroupListPath();
    expect("released: export written", write_file(exported, "id,mode,name\n42,A,Dispatch\n"));
    expect("released: export registered", model.registerTalkgroupList(exported));
    expect("released: the row goes with its file",
           model.remove(model.rowForPath(exported)) && !QFile::exists(exported));
    expect("a registered export no longer holds its name", importNamed(exported) == exported);
    model.remove(model.rowForPath(exported));

    const QString held = model.newTalkgroupListPath();
    expect("an export not yet answered keeps its name", importNamed(held) != held && !QFile::exists(held));
    while (model.count() > 0) {
        model.remove(0);
    }
}

/* Issue #903 (B2, r3 13): a file's origin follows it to its removal. fromRadioReference() is the one rule a removal and
 * an in-place update share; a load that prunes a vanished file names the user's own files apart. */
void
test_file_origin_through_removal() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    const QTemporaryDir fixtures;
    const QString generated = fixtures.filePath("generated.csv");
    expect("origin: fixture", write_file(generated, "id,mode,name\n123,A,Original\n"));
    QString radioReference;
    QString exported;
    {
        dsd_qt::ImportedFilesModel model(&host);
        const QVariantMap origin{{"origin", "radioreference"}, {"rrSid", 12}, {"rrSiteIds", "3"}, {"rrKind", "group"}};
        radioReference =
            model.importGeneratedFile(generated, "Metro group.csv", "group", origin).value("path").toString();
        exported = model.newTalkgroupListPath();
        expect("origin: export written", write_file(exported, "id,mode,name\n42,A,Dispatch\n"));
        expect("origin: export registered", model.registerTalkgroupList(exported));
        expect("origin: a RadioReference file", model.fromRadioReference(model.rowForPath(radioReference)));
        expect("origin: an exported list is the user's", !model.fromRadioReference(model.rowForPath(exported)));
        expect("origin: no row is no RadioReference file",
               !model.fromRadioReference(-1) && !model.fromRadioReference(99));
        int calls = 0;
        model.setAfterUserReplace([&calls](const QString&) { return ++calls > 0; });
        const QString replacement = fixtures.filePath("replacement.csv");
        expect("origin: replacement fixture", write_file(replacement, "id,mode,name\n43,A,Tactical\n"));
        expect("origin: the user's list updated in place",
               replaceAndWait(model, model.rowForPath(exported), QUrl::fromLocalFile(replacement).toString(),
                              "replacement.csv")
                   .value("ok")
                   .toBool());
        expect("origin: updating the user's own list asks nothing of the systems naming it", calls == 0);
    }
    expect("origin: both files vanish", QFile::remove(radioReference) && QFile::remove(exported));
    {
        dsd_qt::ImportedFilesModel model(&host);
        const QStringList pruned = model.takePrunedPaths();
        expect("origin: both pruned", pruned.contains(radioReference) && pruned.contains(exported));
        expect("origin: only the export is the user's",
               model.prunedUserFile(exported) && !model.prunedUserFile(radioReference));
        expect("origin: a path no pruned row held is no user's file",
               !model.prunedUserFile(fixtures.filePath("x.csv")));
    }
    dsd_qt::ImportedFilesModel model(&host);
    expect("origin: the prune is saved at once", model.takePrunedPaths().isEmpty() && !model.prunedUserFile(exported));
}

/* Issue #832 (B7): the screens list entriesForType() again on entriesChanged, so a replace or a refresh that keeps the
 * count still announces itself. */
void
test_entries_changed_on_replace() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QString groups = source.filePath("groups.csv");
    const QString repick = source.filePath("repick.csv");
    expect("entries fixtures",
           write_file(groups, "TG,Mode,Name\n1,D,One\n") && write_file(repick, "TG,Mode,Name\n2,D,Two\n3,D,Three\n"));
    const QString map = source.filePath("map.csv");
    const QString remap = source.filePath("remap.csv");
    expect("map fixtures", write_file(map, "channel,frequency\n1,851012500\n")
                               && write_file(remap, "channel,frequency\n1,851012500\n2,852012500\n"));
    const QString storedMap = importAndWait(model, map, "map.csv", "chan").value("path").toString();
    const QString stored = importAndWait(model, groups, "groups.csv", "group").value("path").toString();
    const int row = model.rowForPath(stored);
    QSignalSpy entries(&model, &dsd_qt::ImportedFilesModel::entriesChanged);
    QSignalSpy counts(&model, &dsd_qt::ImportedFilesModel::countChanged);

    int revision = model.revision();
    expect("plain replace", replaceAndWait(model, row, repick, "repick.csv").value("ok").toBool());
    expect("a plain replace announces the change", entries.size() == 1 && model.revision() != revision);
    revision = model.revision();
    expect("refresh", model.refreshGeneratedFile(row, groups).value("ok").toBool());
    expect("a refresh announces the change", entries.size() == 2 && model.revision() != revision);
    revision = model.revision();
    expect("async replace", importAndWait(model, repick, "repick.csv", "group", stored).value("ok").toBool());
    expect("an async replace announces the change", entries.size() == 3 && model.revision() != revision);
    revision = model.revision();
    const QVariantMap rebuilt = importAndWait(model, remap, "remap.csv", "chan", storedMap);
    expect("a channel map's bundle replace announces the change",
           rebuilt.value("ok").toBool() && rebuilt.value("accepted").toInt() == 2 && entries.size() == 4
               && model.revision() != revision);
    // The screens list entriesForType() by the revision now; a replace never moves the count (#832 B7).
    expect("a replace keeps the count, so it does not announce one", counts.isEmpty());
    expect("remove", model.remove(row));
    expect("a remove announces both", entries.size() == 5 && counts.size() == 1);
}

/* Nothing in the library is swept by name: a stored file shaped like the old Android staging names survives imports
 * that succeed and fail. And no import takes a name the talkgroup export handed out. */
void
test_stored_names_kept() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QByteArray mine("TG,Mode,Name\n9,D,Mine\n");
    const QString stored = importsDirPath() + "/.import-x.tmp";
    expect("stored dot file fixture", QDir().mkpath(importsDirPath()) && write_file(stored, mine));
    const QString groups = source.filePath("groups.csv");
    expect("names fixture", write_file(groups, "TG,Mode,Name\n1,D,One\n"));
    const QString added = importAndWait(model, groups, "groups.csv", "group").value("path").toString();
    expect("a stored .import file survives a successful import", read_file(stored) == mine && !added.isEmpty());
    const QVariantMap failed = importAndWait(model, source.filePath("absent.csv"), "absent.csv", "group");
    expect("a stored .import file survives a failed import", !failed.value("ok").toBool() && read_file(stored) == mine);

    const QString reserved = model.newTalkgroupListPath();
    const QString sameName = source.filePath(QFileInfo(reserved).fileName());
    expect("reserved name fixture", write_file(sameName, "TG,Mode,Name\n1,D,One\n"));
    const QVariantMap result = importAndWait(model, sameName, QFileInfo(reserved).fileName(), "group");
    expect("an import skips a name the export handed out",
           result.value("ok").toBool() && result.value("path") != reserved && !QFile::exists(reserved)
               && QFileInfo(result.value("path").toString()).fileName()
                      == QFileInfo(reserved).completeBaseName() + " (2).csv");
    while (model.count() > 0) {
        model.remove(0);
    }
    QFile::remove(stored);
}

/*
 * Issue #832: channel maps and target lists build with their companions on the import worker, in a mirror of the
 * library inside the request's staging folder, within a 64 MiB budget, and move into the library at the commit.
 */

/* Wait until @p service has staged and committed every request queued so far (revision cleanups included). */
void
waitForWorker(dsd_qt::ImportService& service) {
    for (int waits = 0; waits < 200 && service.busy(); waits++) {
        QSignalSpy spy(&service, &dsd_qt::ImportService::busyChanged);
        spy.wait(50);
    }
    QCoreApplication::processEvents();
    expect("the import worker finishes its requests", !service.busy());
}

QStringList
revisionsOf(const QString& root) {
    return QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
}

QStringList
journal() {
    bool ok = false;
    const QStringList entries = dsd_qt::ImportService::journalEntries(&ok);
    expect("the commit journal reads", ok);
    return entries;
}

/* Nothing but the stored files and the bundles folder in the library: no staging or check file is left there. */
bool
libraryHoldsOnly(const QStringList& names) {
    QStringList found = QDir(importsDirPath()).entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot);
    found.removeAll(QStringLiteral("bundles"));
    found.sort();
    QStringList expected = names;
    expected.sort();
    return found == expected;
}

/* The companion a stored channel map's first row names in its column @p column, as a path. */
QString
firstCompanion(const QString& map, int column) {
    const QString relative = QString::fromUtf8(read_file(map)).split('\n').value(1).split(',').value(column);
    return QDir::cleanPath(QFileInfo(map).dir().filePath(relative));
}

void
test_async_channel_bundles() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    QTemporaryDir source;
    const QByteArray keys("keyid,value\n02,ABCDE\n");
    const QString plain = source.filePath("plain.csv");
    const QString bundled = source.filePath("bundled.csv");
    expect("channel bundle fixtures",
           write_file(source.filePath("keys.csv"), keys)
               && write_file(plain, "channel,frequency,mode\n1,851012500,p25\n")
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));

    // A new bundle: the primary in a new root under its own name, the companion in a revision beside it.
    QVariantMap result = importAndWait(model, bundled, "bundled.csv", "chan");
    const QString stored = result.value("path").toString();
    const QString root = model.get(model.rowForPath(stored)).value("bundleRoot").toString();
    expect("a new channel bundle imports on the worker", result.value("ok").toBool() && result.value("accepted") == 1);
    expect("its primary lies in its own root under the document's name",
           QFileInfo(stored).absolutePath() == root && QFileInfo(stored).fileName() == "bundled.csv"
               && QFileInfo(root).absolutePath() == importsDirPath() + "/bundles");
    expect("its companion lies in the root's one revision", revisionsOf(root).size() == 1
                                                                && read_file(firstCompanion(stored, 3)) == keys
                                                                && firstCompanion(stored, 3).startsWith(root + '/'));
    waitForWorker(service);
    expect("the commit leaves no journal entry, staging or stray file",
           journal().isEmpty() && stagingEmpty() && libraryHoldsOnly({}));

    // A plain map gains a bundle: it keeps its place and names the companion in a new root.
    const QString loose = importAndWait(model, plain, "plain.csv", "chan").value("path").toString();
    expect("a map without companions is a plain file",
           QFileInfo(loose).absolutePath() == importsDirPath()
               && model.get(model.rowForPath(loose)).value("bundleRoot") == QString());
    result = importAndWait(model, bundled, "bundled.csv", "chan", loose);
    const QString gained = model.get(model.rowForPath(loose)).value("bundleRoot").toString();
    expect("a plain map gains a bundle and keeps its path",
           result.value("ok").toBool() && result.value("path") == loose && !gained.isEmpty() && gained != root);
    expect("the plain map names its companion in the new root",
           read_file(loose).contains("bundles/" + QFileInfo(gained).fileName().toUtf8() + '/')
               && read_file(firstCompanion(loose, 3)) == keys);
    expect("the gained bundle's map still loads", model.channelProfiles(model.rowForPath(loose)).value("ok").toBool());

    // An existing bundle is replaced: same root, a new revision, the old one reclaimed once the worker runs (B5).
    const QStringList before = revisionsOf(root);
    const QByteArray newKeys("keyid,value\n02,12345\n");
    expect("replacement companion", write_file(source.filePath("keys.csv"), newKeys));
    result = importAndWait(model, bundled, "bundled.csv", "chan", stored);
    expect("an existing channel bundle is replaced in place",
           result.value("ok").toBool() && result.value("path") == stored
               && model.get(model.rowForPath(stored)).value("bundleRoot") == root
               && read_file(firstCompanion(stored, 3)) == newKeys);
    waitForWorker(service);
    expect("the replaced channel revision is reclaimed (B5)",
           revisionsOf(root).size() == 1 && revisionsOf(root) != before);

    // A replace whose map names no companion keeps the root, and the revisions the map no longer reaches go.
    result = importAndWait(model, plain, "plain.csv", "chan", stored);
    expect("a replace without companions keeps the stored path and root",
           result.value("ok").toBool() && read_file(stored) == read_file(plain)
               && model.get(model.rowForPath(stored)).value("bundleRoot") == root);
    waitForWorker(service);
    expect("a map that names no companion keeps no revision", revisionsOf(root).isEmpty());
    expect("no replace leaves a check file or staging", libraryHoldsOnly({"plain.csv"}) && stagingEmpty());
    while (model.count() > 0) {
        model.remove(0);
    }
}

/* A replace whose move fails and whose rollback cannot be saved either: the index on disk holds the new state, but the
 * stored bytes are the old ones, so the rows in memory stay as they were and the next save of the index writes them. The
 * answer is "save" with a detail, and a bundle's new revision stays journaled for the next start to settle. */
void
test_replace_double_failure() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    QTemporaryDir source;
    const QString groups = source.filePath("groups.csv");
    const QString repick = source.filePath("repick.csv");
    const QString bundled = source.filePath("bundled.csv");
    const QByteArray kept("TG,Mode,Name\n1,D,One\n");
    const QByteArray map("channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n");
    expect("double failure fixtures",
           write_file(groups, kept) && write_file(repick, "TG,Mode,Name\n2,D,Two\n3,D,Three\n")
               && write_file(bundled, map) && write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n"));
    const QString stored = importAndWait(model, groups, "groups.csv", "group").value("path").toString();
    const QString storedMap = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
    const QString root = model.get(model.rowForPath(storedMap)).value("bundleRoot").toString();
    waitForWorker(service);
    const QStringList revisions = revisionsOf(root);
    const QByteArray mapBytes = read_file(storedMap);

    // The move fails after the index saved, and the index can no longer be written for the rollback.
    bool blocked = false;
    model.setReplaceFile([&blocked](const QString&, const QString&) {
        blocked = blockIndex();
        errno = EACCES;
        return -1;
    });
    QSignalSpy entries(&model, &dsd_qt::ImportedFilesModel::entriesChanged);
    const QVariantMap single = importAndWait(model, repick, "repick.csv", "group", stored);
    expect("the index was blocked between the save and the rollback", blocked && unblockIndex());
    expect("a replace whose rollback cannot be saved answers save with a detail",
           single.value("error") == "save" && !single.value("detail").toString().isEmpty());
    expect("the rows in memory say what the file is, whatever the index on disk says",
           model.get(model.rowForPath(stored)).value("accepted") == 1 && indexedAccepted(stored) == 2
               && entries.isEmpty());
    expect("the stored file keeps its old bytes", read_file(stored) == kept);

    blocked = false;
    expect("replacement companion", write_file(source.filePath("keys.csv"), "keyid,value\n02,12345\n"));
    const QVariantMap bundle = importAndWait(model, bundled, "bundled.csv", "chan", storedMap);
    expect("the index was blocked for the bundle's rollback", blocked && unblockIndex());
    expect("a bundle replace whose rollback cannot be saved answers save", bundle.value("error") == "save");
    expect("the next save of the index put the first row right", indexedAccepted(stored) == 1);
    const QStringList now = revisionsOf(root);
    QStringList added = now;
    for (const QString& revision : revisions) {
        added.removeAll(revision);
    }
    expect("the new revision is made and the old one kept", added.size() == 1 && now.size() == revisions.size() + 1);
    expect("the new revision stays journaled for the next start",
           added.size() == 1 && journal().contains(QDir::cleanPath(root + '/' + added.value(0))));
    expect("the bundle's primary keeps its old bytes", read_file(storedMap) == mapBytes);
    waitForWorker(service);
    while (model.count() > 0) {
        model.remove(0);
    }
}

/* New files whose moves into the library are reported as failed although they happened: a single file, and a bundle with
 * its companion. They are found where they were put, so they get their rows, and no file is left that no row names. */
void
test_new_file_move_reported_as_failed() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    QTemporaryDir source;
    const QByteArray keys("keyid,value\n02,ABCDE\n");
    const QString groups = source.filePath("groups.csv");
    const QString bundled = source.filePath("bundled.csv");
    expect("lost reply fixtures",
           write_file(groups, "TG,Mode,Name\n1,D,One\n") && write_file(source.filePath("keys.csv"), keys)
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));
    g_moves_reported_failed = true;
    const QVariantMap single = importAndWait(model, groups, "groups.csv", "group");
    const QVariantMap bundle = importAndWait(model, bundled, "bundled.csv", "chan");
    g_moves_reported_failed = false;
    expect("lost reply: the file is imported",
           single.value("ok").toBool() && read_file(single.value("path").toString()) == read_file(groups));
    expect("lost reply: under its own name, once", libraryHoldsOnly({"groups.csv"}));
    const QString map = bundle.value("path").toString();
    expect("lost reply: the bundle is imported", bundle.value("ok").toBool() && QFileInfo::exists(map));
    expect("lost reply: with its companion", !map.isEmpty() && read_file(firstCompanion(map, 3)) == keys);
    expect("lost reply: two rows", model.count() == 2);
    waitForWorker(service);
    while (model.count() > 0) {
        model.remove(0);
    }

    // The same, and by the time it is looked at the file is another: the user is told where to look.
    g_moves_reported_failed = true;
    g_after_move = [](const QString& path) { write_file(path, "mine\n"); };
    const QVariantMap untold = importAndWait(model, groups, "groups.csv", "group");
    g_after_move = nullptr;
    expect("untold: said so", untold.value("error") == "untold"
                                  && untold.value("detail").toString().startsWith("groups.csv may or may not"));
    expect("untold: no row", model.count() == 0 && libraryHoldsOnly({"groups.csv"}));
    expect("untold: the file stays",
           read_file(importsDirPath() + "/groups.csv") == "mine\n" && QFile::remove(importsDirPath() + "/groups.csv"));

    // A staged file that cannot be looked at is not moved: nothing could tell what became of it.
    g_staging_unseen = true;
    const QVariantMap unseen = importAndWait(model, groups, "groups.csv", "group");
    g_staging_unseen = false;
    g_moves_reported_failed = false;
    expect("unseen: refused", unseen.value("error") == "local");
    expect("unseen: nothing in the library", model.count() == 0 && libraryHoldsOnly({}));
    waitForWorker(service);
}

/* What a refresh finds at the stored path when it was read through: replaced by @p g_twin, a file of the same size and
 * time. Windows replaces no file that is open, and there the read stands. */
QString g_twin;
QString g_twin_target;
bool g_twin_placed = false;

void
place_twin(dsd_managed_file_step step) {
    if (step == DSD_MANAGED_FILE_STEP_READ && !g_twin.isEmpty()) {
        g_twin_placed =
            dsd_replace_file_with_temp(g_twin.toUtf8().constData(), g_twin_target.toUtf8().constData()) == 0;
        g_twin.clear();
        g_staging_unseen = true; // a refusal is certain, whatever can be seen of the staged file by then
    }
}

/* The stored file is written to once it was read through. */
void
append_when_read(dsd_managed_file_step step) {
    if (step == DSD_MANAGED_FILE_STEP_READ) {
        QFile file(g_twin_target);
        g_twin_placed = file.open(QIODevice::Append) && file.write("9,A,Mine\n") > 0;
    }
}

void
test_refresh_finds_a_twin() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel library(&host);
    QTemporaryDir source;
    const QByteArray theirs("id,mode,name\n123,B,Original\n");
    const QString original = source.filePath("original.csv");
    const QString refreshed = source.filePath("refreshed.csv");
    expect("twin fixtures", write_file(original, "id,mode,name\n123,A,Original\n")
                                && write_file(refreshed, "id,mode,name\n321,A,Refreshed\n"));
    const QVariantMap origin{{"origin", "radioreference"}, {"rrSid", 12}, {"rrSiteIds", "3"}, {"rrKind", "group"}};
    const QString path =
        library.importGeneratedFile(original, "Twin group.csv", "group", origin).value("path").toString();
    g_twin = path + QStringLiteral(".twin");
    g_twin_target = path;
    expect("twin made", write_file(g_twin, theirs));
    {
        QFile twin(g_twin);
        expect("twin has the stored file's time",
               twin.open(QIODevice::ReadWrite)
                   && twin.setFileTime(QFileInfo(path).lastModified(), QFileDevice::FileModificationTime));
    }
    {
        // Both to a whole millisecond, as Qt sets a time: a file system may keep more of the first one.
        QFile stored(path);
        expect("the stored file has it too",
               stored.open(QIODevice::ReadWrite)
                   && stored.setFileTime(QFileInfo(g_twin).lastModified(), QFileDevice::FileModificationTime));
    }
    dsd_file_identity_t a{};
    dsd_file_identity_t b{};
    expect("twin: the same size and time", dsd_path_file_identity(path.toUtf8().constData(), &a) == 0
                                               && dsd_path_file_identity(g_twin.toUtf8().constData(), &b) == 0
                                               && dsd_file_identity_equal(&a, &b) != 0);
    const QVariantMap seen = library.refreshSnapshot(library.rowForPath(path));
    dsd_managed_file_test_set_hook(place_twin);
    const QVariantMap result = library.refreshGeneratedFile(seen, refreshed);
    dsd_managed_file_test_set_hook(nullptr);
    g_staging_unseen = false;
#ifndef _WIN32
    expect("twin placed", g_twin_placed);
#endif
    expect("twin: the refresh is refused", !g_twin_placed || result.value("error") == "changed");
    expect("twin: the file put there stays", read_file(path) == (g_twin_placed ? theirs : read_file(refreshed)));
    expect("twin: the index is as it was",
           !g_twin_placed
               || library.refreshSnapshot(library.rowForPath(path)).value("revision") == seen.value("revision"));
    QFile::remove(path + QStringLiteral(".twin"));

    const QVariantMap again = library.refreshSnapshot(library.rowForPath(path));
    const QByteArray held = read_file(path);
    dsd_managed_file_test_set_hook(append_when_read);
    const QVariantMap appended = library.refreshGeneratedFile(again, refreshed);
    dsd_managed_file_test_set_hook(nullptr);
    expect("appended: made", g_twin_placed);
    expect("appended: the refresh is refused", appended.value("error") == "changed");
    expect("appended: the edit stays", read_file(path) == held + "9,A,Mine\n");
    library.remove(library.rowForPath(path));
}

/* A copy that ignores its cancel (a provider blocked in a read): Cancel is answered at once, exactly once; the copy
 * publishes nothing when it returns, and the next import waits behind it, then runs. */
void
test_cancel_does_not_wait_for_the_copy() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    QTemporaryDir source;
    const QString groups = source.filePath("county.csv");
    expect("stuck copy fixture", write_file(groups, "TG,Mode,Name\n101,D,Dispatch\n"));
    const QString reference = QStringLiteral("content://stuck/document/county.csv");
    host.documents.insert(reference, groups);
    StuckCopy stuck(host.shared);
    stuck.set(reference);

    QSignalSpy finished(&model, &dsd_qt::ImportedFilesModel::importFinished);
    const auto answers = [&finished](int id) {
        int count = 0;
        for (const auto& arguments : finished) {
            count += arguments.at(0).toInt() == id ? 1 : 0;
        }
        return count;
    };
    const int id = model.beginImport(reference, "county.csv", "group", {}, QString());
    expect("the copy is stuck", stuck.waitRunning());
    model.cancelImport(id);
    expect("a cancel is answered later, never inside the call", finished.isEmpty());
    expect("a cancelled import is no longer pending", !model.importing());
    const QVariantMap cancel = waitForImport(finished, id);
    expect("a stuck copy's cancel is answered at once", cancel.value("error") == "cancelled"
                                                            && cancel.value("type") == "group"
                                                            && cancel.value("name") == "county.csv");
    expect("while the copy is still stuck", stuck.running() && service.busy());
    model.cancelImport(id);

    const int next = model.beginImport(QUrl::fromLocalFile(groups).toString(), "county.csv", "group", {}, QString());
    finished.wait(200);
    expect("the next import waits behind the stuck copy", answers(next) == 0 && model.importing());
    stuck.release();
    const QVariantMap after = waitForImport(finished, next);
    expect("the next import runs once the copy returns", after.value("ok").toBool());
    waitForWorker(service);
    expect("the cancelled import is answered exactly once", answers(id) == 1);
    expect("the stuck copy publishes nothing when it returns", model.count() == 1 && storedFileCount() == 1);
    expect("its staging goes", stagingEmpty());
    model.remove(0);
}

/* Every answer documentInspected() gave probe @p id so far. */
QList<QVariantMap>
inspections(const QSignalSpy& spy, int id) {
    QList<QVariantMap> found;
    for (const auto& arguments : spy) {
        if (arguments.at(0).toInt() == id) {
            found.append(arguments.at(1).toMap());
        }
    }
    return found;
}

/* inspectDocument(@p reference)'s one answer, waited for. */
QVariantMap
inspectAndWait(dsd_qt::ImportedFilesModel& model, const QString& reference) {
    QSignalSpy spy(&model, &dsd_qt::ImportedFilesModel::documentInspected);
    const int id = model.inspectDocument(reference);
    expect("a probe has an id", id > 0);
    expect("a probe is answered later, never inside the call", spy.isEmpty());
    for (int waits = 0; waits < 200 && inspections(spy, id).isEmpty(); waits++) {
        spy.wait(50);
    }
    QCoreApplication::processEvents();
    const QList<QVariantMap> found = inspections(spy, id);
    expect("a probe is answered exactly once", found.size() == 1);
    return found.value(0);
}

/* A sealed backup of @p payload, with the cheapest parameters a backup may carry. */
QByteArray
sealedBackup(const QByteArray& payload) {
    dsd_backup_kdf_params kdf{};
    kdf.log2_n = 14;
    kdf.r = 8;
    kdf.p = 1;
    QByteArray sealed(static_cast<qsizetype>(dsd_backup_sealed_size(static_cast<size_t>(payload.size()))), '\0');
    size_t length = 0;
    const QByteArray pass("correct horse battery");
    const int status =
        dsd_backup_seal(reinterpret_cast<const uint8_t*>(pass.constData()), static_cast<size_t>(pass.size()), &kdf,
                        reinterpret_cast<const uint8_t*>(payload.constData()), static_cast<size_t>(payload.size()),
                        reinterpret_cast<uint8_t*>(sealed.data()), static_cast<size_t>(sealed.size()), &length);
    expect("a backup is sealed", status == DSD_BACKUP_OK && length == static_cast<size_t>(sealed.size()));
    return sealed;
}

/*
 * #831: a document opened from another app is told apart before anything is asked: a backup, a newer, damaged or
 * too large one, any other document, or one that cannot be read; with the provider's name. Probes are not imports.
 */
void
test_inspect_document() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    QSignalSpy importing(&model, &dsd_qt::ImportedFilesModel::importingChanged);
    QSignalSpy imported(&model, &dsd_qt::ImportedFilesModel::importFinished);
    QTemporaryDir dir;
    const QByteArray sealed = sealedBackup("DNBA payload");
    const auto document = [&dir, &host](const QString& name, const QByteArray& bytes) {
        const QString path = dir.filePath(name);
        expect("a probe fixture is written", write_file(path, bytes));
        const QString reference = QStringLiteral("content://provider/document/") + name;
        host.documents.insert(reference, path);
        return reference;
    };

    struct Case {
        QString name;
        QByteArray bytes;
        const char* kind;
    };

    QByteArray newer = sealed;
    newer[9] = 2; // the header's version, big-endian at 8
    const QList<Case> cases = {
        {QStringLiteral("app.dsdbak"), sealed, "backup"},
        {QStringLiteral("newer.dsdbak"), newer, "newerBackup"},
        {QStringLiteral("cut.dsdbak"), sealed.left(sealed.size() - 1), "damagedBackup"},
        {QStringLiteral("talkgroups.csv"), "TG,Mode,Name\n101,D,Dispatch\n", "other"},
        {QStringLiteral("empty.csv"), QByteArray(), "other"},
    };
    for (const Case& c : cases) {
        const QVariantMap answer = inspectAndWait(model, document(c.name, c.bytes));
        expect(c.kind, answer.value("kind").toString() == QLatin1String(c.kind) && answer.value("name") == c.name);
    }

    /* One byte over the cap a restore reads: the probe counts to the cap + 1 and calls it too large. */
    const QString bigPath = dir.filePath(QStringLiteral("big.dsdbak"));
    {
        QFile big(bigPath);
        expect("a large backup fixture", big.open(QIODevice::WriteOnly) && big.write(sealed.left(64)) == 64
                                             && big.resize(dsd_qt::backup::kMaxSealedBytes + 1));
    }
    host.documents.insert(QStringLiteral("content://provider/document/big"), bigPath);
    expect("a backup over the cap is too large",
           inspectAndWait(model, QStringLiteral("content://provider/document/big")).value("kind") == "tooLargeBackup");
    QFile::remove(bigPath);

    const QVariantMap missing = inspectAndWait(model, QStringLiteral("content://provider/document/gone"));
    expect("a document that cannot be read is unreadable", missing.value("kind") == "unreadable");

    expect("a probe is never an import", importing.isEmpty() && !model.importing() && imported.isEmpty());
    waitForWorker(service);
    expect("probes leave nothing behind", stagingEmpty() && storedFileCount() == 0 && model.count() == 0);

    /* With no import worker every probe is unreadable, answered later as any other. */
    dsd_qt::ImportedFilesModel orphan(&host, static_cast<dsd_qt::ImportService*>(nullptr));
    expect("a probe without a worker is unreadable",
           inspectAndWait(orphan, QStringLiteral("content://provider/document/app.dsdbak")).value("kind")
               == "unreadable");
}

/*
 * #831: Cancel is answered at once, exactly once, without waiting for a read a provider holds; the read's late result
 * is dropped. A cancel never reaches an import, nor an import's cancel a probe. A model destroyed with a probe in
 * flight tells the read to stop and answers nothing.
 */
void
test_cancel_inspect() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    auto model = std::make_unique<dsd_qt::ImportedFilesModel>(&host, &service);
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("app.dsdbak"));
    expect("a stuck probe fixture", write_file(path, sealedBackup("DNBA payload")));
    const QString reference = QStringLiteral("content://stuck/document/app.dsdbak");
    host.documents.insert(reference, path);
    StuckCopy stuck(host.shared);
    stuck.set(reference);

    QSignalSpy inspected(model.get(), &dsd_qt::ImportedFilesModel::documentInspected);
    QSignalSpy imported(model.get(), &dsd_qt::ImportedFilesModel::importFinished);
    const int id = model->inspectDocument(reference);
    expect("the probe is stuck", stuck.waitRunning());
    model->cancelImport(id);
    QCoreApplication::processEvents();
    expect("an import's cancel never reaches a probe", inspected.isEmpty() && imported.isEmpty());
    model->cancelInspect(id);
    expect("a cancel is answered later, never inside the call", inspected.isEmpty());
    for (int waits = 0; waits < kWaits && inspections(inspected, id).isEmpty(); waits++) {
        inspected.wait(50);
    }
    expect("a stuck probe's cancel is answered at once",
           inspections(inspected, id).size() == 1 && inspections(inspected, id).value(0).value("kind") == "cancelled"
               && stuck.running());
    expect("and reaches the read", host.shared->cancels.contains(id));
    model->cancelInspect(id);
    stuck.release();
    waitForWorker(service);
    expect("the probe is answered exactly once", inspections(inspected, id).size() == 1);

    /* Destroyed mid-probe: the read is told to stop, and its result reaches no one. */
    stuck.set(reference);
    QSignalSpy late(model.get(), &dsd_qt::ImportedFilesModel::documentInspected);
    const int orphaned = model->inspectDocument(reference);
    expect("the second probe is stuck", stuck.waitRunning());
    model.reset();
    expect("a model destroyed mid-probe cancels its read", host.shared->cancels.contains(orphaned));
    stuck.release();
    waitForWorker(service);
    expect("and answers nothing", late.isEmpty());
}

/* A companion the map names only after the first answer: the import asks for it, and a retry with it succeeds. */
void
test_async_companion_retry() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QString channels = source.filePath("channels.csv");
    const QString keys = source.filePath("chosen.csv");
    expect("retry fixtures", write_file(channels, "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,keys.csv\n")
                                 && write_file(keys, "id,value\n1,12345\n"));
    host.documents.insert("content://channels", channels);
    const QVariantMap asked = importAndWait(model, "content://channels", "Map.csv", "chan");
    const QString slot = asked.value("required").toStringList().value(0);
    expect("a document with no sibling access asks for its companion",
           asked.value("error") == "companions" && !slot.isEmpty()
               && asked.value("requiredDetails").toMap().value(slot).toMap().contains("candidates"));
    expect("asking adds nothing", model.count() == 0 && revisionsOf(importsDirPath() + "/bundles").isEmpty());
    const QVariantMap retried =
        importAndWait(model, "content://channels", "Map.csv", "chan", QString(), {{slot, keys}});
    expect("the retry with the companion imports",
           retried.value("ok").toBool() && model.count() == 1
               && read_file(firstCompanion(retried.value("path").toString(), 3)) == read_file(keys));
    model.remove(0);
}

/* A target list whose channel map names its own companion: both land in the target list's one revision. */
void
test_async_nested_target_bundle() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    QTemporaryDir source;
    const QString targets = source.filePath("targets.csv");
    expect(
        "nested fixtures",
        write_file(source.filePath("key.csv"), "id,value\n01,ABCDEF0123\n")
            && write_file(source.filePath("map.csv"), "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,key.csv\n")
            && write_file(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                   "one,p25-trunk,851012500,map.csv,250,,\n"));
    QVariantMap result = importAndWait(model, targets, "Mine.csv", "trunkTargets");
    const QString path = result.value("path").toString();
    const QString root = model.get(model.rowForPath(path)).value("bundleRoot").toString();
    expect("a nested target bundle imports on the worker",
           result.value("ok").toBool() && result.value("accepted") == 1 && QFileInfo(path).fileName() == "targets.csv");
    expect("the target row keeps the document's name",
           model.get(model.rowForPath(path)).value("name") == "targets.csv");
    const QStringList revisions = revisionsOf(root);
    expect("the map and its companion share the one revision",
           revisions.size() == 1 && QDir(root + '/' + revisions.value(0)).entryList(QDir::Files).size() == 2);
    expect("the stored bundle validates on its own",
           dsd_app_trunk_scan_validate_bundle(path.toUtf8().constData(), nullptr, nullptr, nullptr, 0) == 0);
    result = importAndWait(model, targets, "Mine.csv", "trunkTargets", path);
    waitForWorker(service);
    expect("a replaced target revision is reclaimed",
           result.value("ok").toBool() && revisionsOf(root).size() == 1 && revisionsOf(root) != revisions);
    model.remove(model.rowForPath(path));
}

/* The lock between two programs fails (DSD_MANAGED_BROKEN), so that the window could make no library: it goes on with its index and changes nothing that
 * is there. In a run of its own: that lasts for the process. Files that are shared are UI_QT_SHARED_IMPORTS's. */
void
test_broken_lock_changes_nothing() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    QTemporaryDir source;
    const QByteArray before("id,mode,name\n123,A,Original\n");
    expect("broken lock fixtures", write_file(source.filePath("a.csv"), before)
                                       && write_file(source.filePath("b.csv"), "id,mode,name\n321,B,Replacement\n"));
    const QVariantMap origin{{"origin", "radioreference"}, {"rrSid", 12}, {"rrSiteIds", "3"}, {"rrKind", "group"}};
    const QString list =
        model.importGeneratedFile(source.filePath("a.csv"), "site.csv", "group", origin).value("path").toString();
    const QString config = QFileInfo(dsd_qt::ImportedFilesModel::libraryRoot()).absolutePath();
    expect("the lock is a folder", !list.isEmpty() && QDir().mkpath(config + "/library.lock"));
    expect("the lock is broken",
           dsd_managed_share(config.toUtf8().constData(), "desktop window") == DSD_MANAGED_BROKEN);
    const QString store = dsd_qt::json_store_path("imported_files.json");
    const QByteArray index = read_file(store);
    // A time that no writing gives it.
    const QDateTime longAgo = QDateTime::fromSecsSinceEpoch(1000000000);
    QFile stored(store);
    expect("the index's time is set back",
           stored.open(QIODevice::ReadWrite) && stored.setFileTime(longAgo, QFileDevice::FileModificationTime));
    stored.close();
    int asked = 0;
    model.setAfterUserReplace([&asked](const QString&) { return ++asked > 0; });
    const auto refused = [](const QVariantMap& result) {
        return !result.value("ok").toBool() && result.value("error") == "busy"
               && result.value("detail").toString().startsWith("The file is ");
    };
    expect("no update", refused(importAndWait(model, source.filePath("b.csv"), "b.csv", "group", list)));
    expect("no refresh", refused(model.refreshGeneratedFile(model.rowForPath(list), source.filePath("b.csv"))));
    expect("no removal", !model.remove(model.rowForPath(list)) && !model.takeBackAdopted({list}));
    expect("the file, its row and what names it are as they were",
           read_file(list) == before && read_file(store) == index && asked == 0
               && model.fromRadioReference(model.rowForPath(list)));
    expect("the index was not written", QFileInfo(store).lastModified() == longAgo);
    const dsd_qt::ImportedFilesModel again(&host, &service);
    expect("a new list is the index's too", !again.shared() && again.isListed() && again.count() == 1
                                                && again.fromRadioReference(0) && read_file(store) == index);
}

/* The window wanted to make the first library, for which it has to share, and could not: it works on its own lists, and its
 * own imports go on as ever. With @p locks the files are shared all the same, else there can be none
 * (DSD_MANAGED_NO_LOCKS). In a run of its own. */
void
test_own_lists_after_sharing(bool locks) {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    QTemporaryDir source;
    const QString config = source.filePath("config");
    const QString theirs = config + "/imports/theirs.csv";
    const QByteArray record("kind = group\nsid = 0\n");
    expect("no locks fixtures", QDir().mkpath(config + "/imports") && write_file(theirs, "id,mode,name\n1,A,One\n")
                                    && write_file(theirs + ".rr", record)
                                    && write_file(source.filePath("a.csv"), "id,mode,name\n123,A,Original\n")
                                    && write_file(source.filePath("b.csv"), "id,mode,name\n321,B,Replacement\n"));
    g_no_locks = !locks;
    expect("the files are shared, or there are no locks",
           dsd_managed_share(config.toUtf8().constData(), "desktop window")
               == (locks ? DSD_MANAGED_SHARED : DSD_MANAGED_NO_LOCKS));
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    expect("the list is the index's, and known at once", !model.shared() && model.isListed() && model.count() == 0);
    const QString list = importAndWait(model, source.filePath("a.csv"), "a.csv", "group").value("path").toString();
    expect("an import goes to the window's own folder", list.startsWith(dsd_qt::ImportedFilesModel::libraryRoot() + '/')
                                                            && !list.startsWith(config)
                                                            && !QFile::exists(list + ".rr"));
    expect("it is updated", importAndWait(model, source.filePath("b.csv"), "b.csv", "group", list).value("ok").toBool()
                                && read_file(list).contains("Replacement"));
    expect("and removed", model.remove(model.rowForPath(list)) && !QFile::exists(list) && model.count() == 0);
    expect("what the other program would share is as it was",
           read_file(theirs + ".rr") == record
               && QDir(config + "/imports").entryList(QDir::Files, QDir::Name)
                      == QStringList({"theirs.csv", "theirs.csv.rr"}));
    if (locks) {
        dsd_test_leave_library(config);
    }
}

/* Nobody can tell which lists this run may work on, as while another program is making the library: it has no imports, and
 * touches neither its own nor the shared ones. In a run of its own. */
void
test_no_lists_no_imports() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    const QTemporaryDir source;
    const QString config = source.filePath("config");
    const QByteArray rows("id,mode,name\n123,A,Original\n");
    expect("no lists fixtures", QDir().mkpath(config) && write_file(source.filePath("a.csv"), rows));
    QString list;
    QString left;
    {
        dsd_qt::ImportedFilesModel own(&host, &service);
        list = importAndWait(own, source.filePath("a.csv"), "a.csv", "group").value("path").toString();
        left = dsd_qt::ImportedFilesModel::libraryRoot() + "/left.csv";
        expect("what a stopped import left", write_file(left, rows) && dsd_qt::ImportService::journalAdd({left}));
    }
    const QString index = dsd_qt::json_store_path("imported_files.json");
    const QByteArray before = read_file(index);

    dsd_file_lock* lock = nullptr;
    const QByteArray takeover = QDir::toNativeSeparators(config + "/library.takeover.lock").toUtf8();
    expect("another program is making a library",
           dsd_file_lock_take(takeover.constData(), 0, dsd_realtime_mono_ns() + 20000000000ULL, &lock)
               == DSD_FILE_LOCK_OK);
    expect("no lists", !dsd_test_start_on_library(config) && dsd_library::source() == DSD_APP_LISTS_NONE);
    dsd_file_lock_release(lock);
    // A program can share its files all the same.
    expect("the files are shared",
           dsd_managed_share(config.toUtf8().constData(), "desktop window") == DSD_MANAGED_SHARED
               && QDir().mkpath(config + "/imports") && write_file(config + "/imports/theirs.csv", rows)
               && write_file(config + "/imports/theirs.csv.rr", "kind = group\nsid = 0\n"));

    dsd_qt::ImportedFilesModel model(&host, &service);
    QEventLoop loop;
    QObject::connect(&model, &dsd_qt::ImportedFilesModel::readStateChanged, &loop, [&] {
        if (!model.readError().isEmpty()) {
            loop.quit();
        }
    });
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    loop.exec();
    expect("no imports, which is said", model.count() == 0 && !model.readError().isEmpty());
    expect("none is taken in", !importAndWait(model, source.filePath("a.csv"), "b.csv", "group").value("ok").toBool()
                                   && model.newTalkgroupListPath().isEmpty()
                                   && dsd_qt::ImportedFilesModel::libraryRoot().isEmpty());
    bool known = false;
    expect("its own are as they were", read_file(index) == before && read_file(list) == rows && read_file(left) == rows
                                           && dsd_qt::ImportService::journalEntries(&known) == QStringList{left});
    expect("and nothing is new in the shared folder", QDir(config + "/imports").entryList(QDir::Files, QDir::Name)
                                                          == QStringList({"theirs.csv", "theirs.csv.rr"}));
    // By now the library is there, which this run did not begin with: its systems are none, and none goes in.
    expect("the library was made",
           QDir().mkpath(config + "/library") && write_file(config + "/library/mark", QByteArray(32, 'a'))
               && write_file(config + "/library/saved_systems.json", "[{\"name\":\"Theirs\"}]"));
    dsd_qt::SavedSystemsModel systems;
    dsd_qt::SharedLists::instance()->readAgain();
    expect("no systems", systems.count() == 0 && !systems.storeLoaded() && !systems.add({{"name", "Mine"}})
                             && !systems.lastSave().value("text").toString().isEmpty()
                             && read_file(config + "/library/saved_systems.json") == "[{\"name\":\"Theirs\"}]");
    dsd_test_leave_library(config);
}

/* Each copy of a bundle is at most 32 MiB and all of them together at most 64 MiB; a failed copy is a read failure,
   and never imports the part of the document it did read (B9). */
void
test_async_bundle_limits_and_failures() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const auto sparse = [&source](const QString& name, qint64 size) {
        QFile file(source.filePath(name));
        expect("sparse companion", file.open(QIODevice::WriteOnly) && file.resize(size));
    };
    sparse("a.csv", 30LL * 1024 * 1024);
    sparse("b.csv", 30LL * 1024 * 1024);
    sparse("c.csv", 30LL * 1024 * 1024);
    sparse("huge.csv", 32LL * 1024 * 1024 + 1);
    const QString three = source.filePath("three.csv");
    const QString huge = source.filePath("huge-map.csv");
    expect("limit fixtures",
           write_file(three, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,a.csv\n"
                             "2,851025000,p25,b.csv\n3,851037500,p25,c.csv\n")
               && write_file(huge, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,huge.csv\n"));
    QVariantMap result = importAndWait(model, three, "three.csv", "chan");
    expect("a bundle over 64 MiB in all is too large, with the bundle's limit",
           result.value("error") == "too_large" && result.value("limitBytes").toLongLong() == 64LL * 1024 * 1024);
    result = importAndWait(model, huge, "huge-map.csv", "chan");
    expect("a companion over 32 MiB is too large, with the file limit and its name",
           result.value("error") == "too_large" && result.value("limitBytes").toLongLong() == 32LL * 1024 * 1024
               && result.value("name") == "huge.csv");
    // Only 4 MiB of the bundle's budget is left when huge.csv comes, but it is over the file limit on its own.
    const QString late = source.filePath("late-huge.csv");
    expect("late huge fixture", write_file(late, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,a.csv\n"
                                                 "2,851025000,p25,b.csv\n3,851037500,p25,huge.csv\n"));
    result = importAndWait(model, late, "late-huge.csv", "chan");
    expect("a companion over 32 MiB is too large with the file limit, whatever the bundle has left",
           result.value("error") == "too_large" && result.value("limitBytes").toLongLong() == 32LL * 1024 * 1024
               && result.value("name") == "huge.csv");

    const QString keyed = source.filePath("keyed.csv");
    expect("read fixture", write_file(keyed, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,gone.csv\n"));
    result =
        importAndWait(model, keyed, "keyed.csv", "chan", QString(), {{"gone.csv", source.filePath("missing.csv")}});
    expect("a companion that cannot be read is a read failure", result.value("error") == "read");

    // The transport writes the valid first half of the map, then fails as a read error does.
    const QString longMap = source.filePath("long.csv");
    QByteArray rows("channel,frequency,mode\n");
    for (int i = 1; i <= 40; i++) {
        rows += QByteArray::number(i) + ",851012500,p25\n";
    }
    expect("partial read fixture", write_file(longMap, rows));
    {
        const std::lock_guard<std::mutex> guard(host.shared->lock);
        host.shared->failHalfway = QUrl::fromLocalFile(longMap).toString();
    }
    result = importAndWait(model, longMap, "long.csv", "chan");
    expect("a read that fails part way is a read failure, never its valid part (B9)",
           result.value("error") == "read" && !result.value("ok").toBool());
    {
        const std::lock_guard<std::mutex> guard(host.shared->lock);
        host.shared->failHalfway.clear();
    }
    expect("no failed bundle adds a row or a file",
           model.count() == 0 && libraryHoldsOnly({}) && revisionsOf(importsDirPath() + "/bundles").isEmpty());
}

/* A target list whose rewrite cannot write its destination is this device's failure, not a format error (B9). */
void
test_async_target_write_failure() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QTemporaryDir source;
    const QString targets = source.filePath("targets.csv");
    expect("write failure fixture",
           write_file(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                               "one,dmr-conventional,461000000,,,,\n"));
    {
        const std::lock_guard<std::mutex> guard(host.shared->lock);
        host.shared->blockPrimary = QUrl::fromLocalFile(targets).toString();
    }
    const QVariantMap result = importAndWait(model, targets, "targets.csv", "trunkTargets");
    expect("a rewrite that cannot write its destination is local, not format",
           result.value("error") == "local" && model.count() == 0);
}

/* Startup cleanup (B5): a channel map's revisions its primary no longer reaches go, unless a typed path field names a
   file in one or the decoder runs; one it reaches stays. */
void
test_startup_revision_cleanup() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    QTemporaryDir source;
    const QString bundled = source.filePath("bundled.csv");
    expect("startup fixtures",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));
    // One worker for every library this test opens.
    dsd_qt::ImportService service(host.importTransport());
    QString root;
    QString reached;
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        const QString stored = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
        root = model.get(model.rowForPath(stored)).value("bundleRoot").toString();
        reached = revisionsOf(root).value(0);
    }
    const QString orphan = root + "/33333333-3333-3333-3333-333333333333";
    const QString named = root + "/44444444-4444-4444-4444-444444444444";
    expect("orphan revisions", QDir().mkpath(orphan) && QDir().mkpath(named) && write_file(orphan + "/0.csv", "x\n")
                                   && write_file(named + "/0.csv", "id,value\n1,1\n"));
    // A saved system names a file in one of them.
    expect(
        "a typed path names a revision file",
        dsd_qt::json_store_save_array("saved_systems.json", QJsonArray{QJsonObject{{"keyCsvPath", named + "/0.csv"}}}));

    host.running = true;
    {
        const dsd_qt::ImportedFilesModel model(&host, &service);
        waitForWorker(service);
        expect("nothing is reclaimed while the decoder runs", QFileInfo::exists(orphan));
    }
    host.running = false;
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        waitForWorker(service);
        expect("an unreached channel revision is reclaimed at startup (B5)", !QFileInfo::exists(orphan));
        expect("the revision the map reaches stays", QFileInfo::exists(root + '/' + reached));
        expect("a revision holding a file a saved system names stays", QFileInfo::exists(named + "/0.csv"));
        model.remove(0);
    }
    QFile::remove(dsd_qt::json_store_path("saved_systems.json"));
}

/* Gate r3: with the terminal output in ASCII (DSD_FORCE_ASCII) and app data under a non-ASCII folder, a parser's
   reason still names the file by the name the user picked it by, never by its altered staging path. */
void
test_reason_under_ascii_logging() {
    const QString name = QCoreApplication::applicationName();
    QCoreApplication::setApplicationName(name + QString::fromUtf8("-caf\xC3\xA9"));
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir(dataDir).removeRecursively();
    expect("force ASCII logging", dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_FORCE_ASCII", "1") == 0);
    {
        TestHost host;
        dsd_qt::ImportedFilesModel model(&host);
        const QTemporaryDir source;
        const QString badMode = source.filePath("bad-mode.csv");
        expect("ASCII reason fixture", write_file(badMode, "channel,frequency,mode\n1,851012500,warp\n"));
        const QString why = importAndWait(model, badMode, "bad-mode.csv", "chan").value("detail").toString();
        expect("an ASCII log still maps the reason to the picked name",
               why.startsWith("Channel map file 'bad-mode.csv' row 2: invalid mode")
                   && !why.contains("import-staging"));
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
    QDir(dataDir).removeRecursively();
    QCoreApplication::setApplicationName(name);
}

/* A model built while the cached phase still reads Idle but the host's live answer says a decoder starts or runs (an
   Android UI recreated beside its running service): neither the revision cleanup nor journal recovery deletes
   anything, and the journal keeps its entries until a start that finds the decoder stopped. */
void
test_startup_cleanup_asks_the_live_engine() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    const QTemporaryDir source;
    const QString bundled = source.filePath("bundled.csv");
    expect("live-engine fixtures",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));
    dsd_qt::ImportService service(host.importTransport());
    QString root;
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        const QString stored = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
        root = model.get(model.rowForPath(stored)).value("bundleRoot").toString();
    }
    const QString orphan = root + "/99999999-9999-9999-9999-999999999999";
    const QString unsaved = importsDirPath() + "/bundles/aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa";
    expect("live-engine leftovers", QDir().mkpath(orphan) && write_file(orphan + "/0.csv", "x\n")
                                        && QDir().mkpath(unsaved) && write_file(unsaved + "/0.csv", "x\n")
                                        && dsd_qt::ImportService::journalAdd({unsaved}));

    host.running = false;
    host.engine = true;
    {
        const dsd_qt::ImportedFilesModel model(&host, &service);
        waitForWorker(service);
        expect("the startup cleanup asks the live engine, not the cached phase", QFileInfo::exists(orphan + "/0.csv"));
        expect("journal recovery asks the live engine too", QFileInfo::exists(unsaved + "/0.csv"));
        expect("the journal keeps its entries for the next start", journal() == QStringList{unsaved});
    }
    host.engine = false;
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        waitForWorker(service);
        expect("a start that finds the decoder stopped reclaims the revision", !QFileInfo::exists(orphan));
        expect("and settles the journal", !QFileInfo::exists(unsaved) && journal().isEmpty());
        model.remove(0);
    }
}

/* One generated file for importGeneratedFiles(): @p source adopted as @p fileName, from RadioReference system 7101. */
QVariantMap
generatedEntry(const QString& source, const QString& fileName, const QString& type) {
    return {{"sourcePath", source},
            {"fileName", fileName},
            {"type", type},
            {"origin", QVariantMap{{"origin", "radioreference"}, {"rrSid", 7101}, {"rrKind", type}}}};
}

/* Whether the index on disk names any of @p paths. */
bool
anyIndexed(const QStringList& paths) {
    for (const QString& path : paths) {
        if (indexedAccepted(path) >= 0) {
            return true;
        }
    }
    return false;
}

/* A batch adopt publishes every file and saves the index once, all or none: a failure at any file or at the save
 * removes what the call published, and a file its cleanup cannot remove is journaled for the next load to remove. */
void
test_generated_batch_adopt() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    QTemporaryDir source;
    const QString group = source.filePath("group.csv");
    const QString chanA = source.filePath("chan-a.csv");
    const QString chanB = source.filePath("chan-b.csv");
    const QByteArray groupBytes("DEC,Mode,Name\n101,A,Dispatch\n");
    const QByteArray chanABytes("channel,frequency\n1,851012500\n");
    const QByteArray chanBBytes("channel,frequency\n1,852012500\n");
    expect("batch: fixtures",
           write_file(group, groupBytes) && write_file(chanA, chanABytes) && write_file(chanB, chanBBytes));
    dsd_qt::ImportedFilesModel model(&host);
    const int before = storedFileCount();

    // Success: one row per file, in order, and every file in the index.
    const QVariantMap ok = model.importGeneratedFiles({generatedEntry(group, "Batch group.csv", "group"),
                                                       generatedEntry(chanA, "Batch chan.csv", "chan"),
                                                       generatedEntry(chanB, "Batch chan.csv", "chan")});
    const QStringList paths = ok.value("paths").toStringList();
    const QVariantList rows = ok.value("rows").toList();
    expect("batch: adopted", ok.value("ok").toBool() && paths.size() == 3 && rows.size() == 3);
    expect("batch: rows in order", rows.value(0).toMap().value("path") == paths.value(0)
                                       && rows.value(1).toMap().value("type") == "chan"
                                       && rows.value(2).toMap().value("path") == paths.value(2));
    expect("batch: a name taken in the batch moves on", paths.value(1) != paths.value(2));
    expect("batch: bytes", read_file(paths.value(0)) == groupBytes && read_file(paths.value(1)) == chanABytes
                               && read_file(paths.value(2)) == chanBBytes);
    expect("batch: listed with provenance",
           model.count() == 3 && model.get(model.rowForPath(paths.value(0))).value("rrSid") == 7101);
    expect("batch: indexed", indexedAccepted(paths.value(0)) == 1 && indexedAccepted(paths.value(2)) == 1);
    expect("batch: a listed batch leaves nothing journaled", journal().isEmpty());

    // The app stops after a file was published and before the index listed it: the file was journaled before the move,
    // so the next load removes it.
    {
        // Beside the library, as the app stages: a file is published by a move, which never crosses volumes.
        QTemporaryDir staging(dsd_qt::json_store_path(QStringLiteral("batch-XXXXXX")));
        const QString staged = staging.filePath("staged.csv");
        expect("batch: staged copy", write_file(staged, chanABytes));
        QString orphan;
        const QDir library(dsd_qt::ImportedFilesModel::libraryRoot());
        expect("batch: published with the journal",
               dsd_qt::ImportService::publish(staged, library, QStringLiteral("Orphan chan.csv"), QSet<QString>(),
                                              &orphan, true));
        expect("batch: journaled before any index lists it",
               QFile::exists(orphan) && journal().contains(QDir::cleanPath(QFileInfo(orphan).absoluteFilePath())));
        const dsd_qt::ImportedFilesModel reloaded(&host);
        expect("batch: the next load removes the unlisted file", !QFile::exists(orphan) && journal().isEmpty());
    }

    // A file that fails after the first was published: nothing listed, nothing left.
    const int rowsBefore = model.count();
    const QVariantMap missing =
        model.importGeneratedFiles({generatedEntry(group, "Late group.csv", "group"),
                                    generatedEntry(source.filePath("gone.csv"), "Late chan.csv", "chan")});
    expect("batch: a later file's failure fails the batch",
           !missing.value("ok").toBool() && missing.value("error") == "read");
    expect("batch: its cleanup finished", !missing.value("cleanupFailed").toBool());
    expect("batch: nothing listed", model.count() == rowsBefore && storedFileCount() == before + 3);

    // The one index save fails: every published file goes.
    expect("batch: block the index", blockIndex());
    const QVariantMap unsaved = model.importGeneratedFiles(
        {generatedEntry(group, "Unsaved group.csv", "group"), generatedEntry(chanA, "Unsaved chan.csv", "chan")});
    expect("batch: unblock the index", unblockIndex());
    expect("batch: an unsaved index fails the batch",
           !unsaved.value("ok").toBool() && unsaved.value("error") == "save");
    expect("batch: and takes back its files",
           !unsaved.value("cleanupFailed").toBool() && model.count() == rowsBefore && storedFileCount() == before + 3);

    // The cleanup cannot remove a file: reported, journaled, and gone at the next load.
    QStringList refused;

    // Someone changes the first file of a batch, right after its own move or while the second goes in, and the index cannot
    // be saved: only the second is taken back, now and at the next start. A link that leads nowhere is a change too.
    struct Change {
        int at; // after this many moves
        bool link;
    };

    for (const Change change : {Change{1, false}, Change{2, false}, Change{1, true}}) {
        QStringList moves;
        g_after_move = [&moves, &source, change](const QString& path) {
            moves.append(path);
            if (moves.size() == change.at) {
                const QString& first = moves.at(0);
                expect("batch: changed",
                       change.link ? QFile::remove(first) && dsd_test_qt_symlink(source.filePath("nowhere.csv"), first)
                                   : write_file(first, "mine\n"));
            }
        };
        expect("batch: block the index for a changed file", blockIndex());
        const QVariantMap changed = model.importGeneratedFiles(
            {generatedEntry(group, "Changed group.csv", "group"), generatedEntry(group, "Same group.csv", "group")});
        g_after_move = nullptr;
        expect("batch: unblock the index for a changed file", unblockIndex());
        expect("batch: refused with a changed file", changed.value("error") == "save" && moves.size() == 2);
        expect("batch: what was put there stays",
               change.link ? QFileInfo(moves.value(0)).isSymLink() : read_file(moves.value(0)) == "mine\n");
        expect("batch: the other is gone", !QFile::exists(moves.value(1)));
        expect("batch: neither is journaled", journal().isEmpty());
        QFile::remove(moves.value(0));
    }

    model.setRemoveFile([&refused](const QString& path) {
        refused.append(path);
        return false;
    });
    expect("batch: block the index again", blockIndex());
    const QVariantMap stuck = model.importGeneratedFiles({generatedEntry(group, "Stuck group.csv", "group")});
    expect("batch: unblock the index again", unblockIndex());
    expect("batch: a failed cleanup is reported", !stuck.value("ok").toBool() && stuck.value("cleanupFailed").toBool());
    const QString leftover = refused.value(0);
    expect("batch: the leftover is on disk, unlisted, and journaled",
           refused.size() == 1 && QFile::exists(leftover) && model.rowForPath(leftover) < 0 && !anyIndexed({leftover})
               && journal().contains(leftover));
    {
        const dsd_qt::ImportedFilesModel reloaded(&host);
        expect("batch: the next load removes the leftover", !QFile::exists(leftover) && journal().isEmpty());
        expect("batch: and keeps the adopted files",
               reloaded.count() == rowsBefore && read_file(paths.value(0)) == groupBytes);
    }
    expect("batch: the published files survive", anyIndexed(paths));
    for (const QString& path : paths) {
        model.remove(model.rowForPath(path));
    }
}

/* #962: taking back a failed Add sites' files saves the index once and notifies once, whatever their number. A file
 * that will not go keeps its row; an index that will not save keeps every row, with the files already gone, until a
 * retry finishes it (issue #801's order: files before rows). */
void
test_take_back_in_one_save() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    QTemporaryDir source;
    const QString chan = source.filePath("chan.csv");
    expect("take back: fixture", write_file(chan, "channel,frequency\n1,851012500\n"));
    dsd_qt::ImportedFilesModel model(&host);
    QVariantList entries;
    for (int i = 0; i < 5; i++) {
        entries.append(generatedEntry(chan, QStringLiteral("Take back %1.csv").arg(i), "chan"));
    }
    const QStringList paths = model.importGeneratedFiles(entries).value("paths").toStringList();
    expect("take back: five adopted", paths.size() == 5);
    if (paths.size() != 5) {
        return;
    }
    const int count = model.count();
    const QString& stuck = paths.at(2);
    // Each removal looks at the index on disk first: a file removed earlier in the call that the index no longer
    // lists means the index was saved between files.
    QStringList removed;
    bool savedBetween = false;
    model.setRemoveFile([&stuck, &removed, &savedBetween](const QString& path) {
        for (const QString& earlier : std::as_const(removed)) {
            savedBetween = savedBetween || indexedAccepted(earlier) < 0;
        }
        if (path == stuck || !(QFile::remove(path) || !QFile::exists(path))) {
            return false;
        }
        removed.append(path);
        return true;
    });
    QSignalSpy counted(&model, &dsd_qt::ImportedFilesModel::countChanged);
    QSignalSpy entriesSpy(&model, &dsd_qt::ImportedFilesModel::entriesChanged);
    const QStringList first{paths.at(0), paths.at(1), paths.at(2)};
    expect("take back: a file that will not go is reported", !model.takeBackAdopted(first));
    expect("take back: no index save between files", !savedBetween);
    expect("take back: one change notice for the rows that went", counted.count() == 1 && entriesSpy.count() == 1);
    expect("take back: the two removable files and rows are gone",
           !QFile::exists(paths.at(0)) && !QFile::exists(paths.at(1)) && model.rowForPath(paths.at(0)) < 0
               && model.rowForPath(paths.at(1)) < 0 && model.count() == count - 2);
    expect("take back: the stuck file keeps its row, on disk too",
           QFile::exists(stuck) && model.rowForPath(stuck) >= 0 && indexedAccepted(stuck) >= 0
               && indexedAccepted(paths.at(0)) < 0 && indexedAccepted(paths.at(1)) < 0);

    // An index that will not save: the files go first, every row stays listed, nothing is announced.
    counted.clear();
    entriesSpy.clear();
    const auto store = dsd_qt::json_store_path("imported_files.json");
    expect("take back: move the index", QFile::rename(store, store + ".held"));
    expect("take back: block the index save", QDir().mkdir(store));
    const QStringList rest{paths.at(3), paths.at(4)};
    expect("take back: an unsaved index is reported", !model.takeBackAdopted(rest));
    expect("take back: the files went first", !QFile::exists(paths.at(3)) && !QFile::exists(paths.at(4)));
    expect("take back: every row stays listed",
           model.rowForPath(paths.at(3)) >= 0 && model.rowForPath(paths.at(4)) >= 0 && model.count() == count - 2);
    expect("take back: nothing is announced", counted.isEmpty() && entriesSpy.isEmpty());
    expect("take back: unblock the index save", QDir().rmdir(store) && QFile::rename(store + ".held", store));
    expect("take back: the retry finishes", model.takeBackAdopted(rest));
    expect("take back: the retry announces once", counted.count() == 1 && entriesSpy.count() == 1);
    expect("take back: those rows are gone", model.rowForPath(paths.at(3)) < 0 && model.rowForPath(paths.at(4)) < 0
                                                 && model.count() == count - 4 && indexedAccepted(paths.at(3)) < 0);
}

/* The commit journal after a crash: the next load removes the journaled directories the index does not reference and
   keeps the ones it does; a journal that cannot be read deletes nothing. */
void
test_journal_recovery() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    QTemporaryDir source;
    const QString bundled = source.filePath("bundled.csv");
    expect("journal fixtures",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));
    // One worker for every library this test opens.
    dsd_qt::ImportService service(host.importTransport());
    QString stored;
    QString root;
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        stored = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
        root = model.get(model.rowForPath(stored)).value("bundleRoot").toString();
    }
    const QString reached = root + '/' + revisionsOf(root).value(0);
    const QString bundles = importsDirPath() + "/bundles";
    // Stopped after the journal entry of a new bundle: its root is filled but no row names it.
    const QString unsaved = bundles + "/55555555-5555-5555-5555-555555555555";
    // Stopped after the index save of a replace: the root is the row's, the revision not yet what the map reaches.
    const QString unpublished = root + "/66666666-6666-6666-6666-666666666666";
    // Not provably the app's: outside bundles/, and a name a commit never makes.
    const QString outside = importsDirPath() + "/kept-folder";
    const QString oddName = bundles + "/not.an.owned.name";
    for (const QString& dir : {unsaved + "/77777777-7777-7777-7777-777777777777", unpublished, outside, oddName}) {
        expect("journaled directory", QDir().mkpath(dir) && write_file(dir + "/0.csv", "x\n"));
    }
    expect("journal the crash's directories",
           dsd_qt::ImportService::journalAdd({unsaved, unpublished, root, reached, outside, oddName}));
    {
        const dsd_qt::ImportedFilesModel model(&host, &service);
        expect("a journaled root no row names is removed", !QFileInfo::exists(unsaved));
        expect("a journaled revision the primary does not reach is removed", !QFileInfo::exists(unpublished));
        expect("a journaled root a row names is kept", QFileInfo::exists(stored) && QFileInfo::exists(root));
        expect("a journaled revision the primary reaches is kept", QFileInfo::exists(reached + "/0.csv"));
        expect("a journaled directory the app cannot prove its own is kept",
               QFileInfo::exists(outside + "/0.csv") && QFileInfo::exists(oddName + "/0.csv"));
        expect("the journal is settled", journal().isEmpty());
    }

    // A journal that cannot be read proves nothing: nothing goes, it is set aside, and a fresh one starts.
    const QString again = bundles + "/88888888-8888-8888-8888-888888888888";
    expect("unproven directory", QDir().mkpath(again) && write_file(again + "/0.csv", "x\n"));
    const QByteArray damaged = "[\"" + again.toUtf8() + "\",";
    expect("damage the journal", write_file(dsd_qt::ImportService::journalPath(), damaged));
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        expect("an unreadable journal deletes nothing", QFileInfo::exists(again + "/0.csv"));
        expect("an unreadable journal is set aside",
               read_file(dsd_qt::ImportService::journalPath() + ".bad") == damaged && journal().isEmpty());
        expect("later commits journal again", dsd_qt::ImportService::journalAdd({again})
                                                  && journal() == QStringList{again}
                                                  && dsd_qt::ImportService::journalRemove({again}));
        model.remove(model.rowForPath(stored));
    }
    QDir(outside).removeRecursively();
    QDir(oddName).removeRecursively();
    QDir(again).removeRecursively();
}

/* A journal entry that outlived its replace (its removal failed) names a revision a later replace left behind, and a
   saved system names a file in it: recovery keeps it, as the revision cleanup does. A store that cannot be read
   deletes nothing and keeps the journal for the next start. */
void
test_journal_recovery_keeps_named_revisions() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    const QTemporaryDir source;
    const QString bundled = source.filePath("bundled.csv");
    expect("named journal fixtures",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));
    dsd_qt::ImportService service(host.importTransport());
    QString stored;
    QString root;
    QString older;
    QString keys;
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        stored = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
        root = model.get(model.rowForPath(stored)).value("bundleRoot").toString();
        older = root + '/' + revisionsOf(root).value(0);
        keys = firstCompanion(stored, 3);
        waitForWorker(service);
        // The commit's journal entry could not be removed; a saved system then picks the stored key list.
        expect("the replaced revision's entry outlives its commit", dsd_qt::ImportService::journalAdd({older}));
        expect("a saved system names the older revision's key list",
               dsd_qt::json_store_save_array("saved_systems.json",
                                             QJsonArray{QJsonObject{{"uid", "s1"}, {"keyCsvPath", keys}}}));
        expect("later replace",
               write_file(source.filePath("keys.csv"), "keyid,value\n02,12345\n")
                   && importAndWait(model, bundled, "bundled.csv", "chan", stored).value("ok").toBool());
        waitForWorker(service);
        expect("the map now reaches a new revision", !firstCompanion(stored, 3).startsWith(older + '/'));
    }
    const QString unnamed = root + "/99999999-9999-9999-9999-999999999999";
    expect("an unnamed journaled revision", QDir().mkpath(unnamed) && write_file(unnamed + "/0.csv", "x\n")
                                                && dsd_qt::ImportService::journalAdd({unnamed}));
    {
        const dsd_qt::ImportedFilesModel model(&host, &service);
        expect("recovery keeps a journaled revision a saved system names a file in", QFileInfo::exists(keys));
        expect("recovery still removes a journaled revision nothing names", !QFileInfo::exists(unnamed));
        expect("the journal is settled", journal().isEmpty());
        // Its startup cleanup lists the root's revisions: it must finish before the next fixture puts one back.
        waitForWorker(service);
    }

    // An unreadable saved_systems.json may name anything: recovery deletes nothing and keeps the entries.
    expect("an unnamed journaled revision again", QDir().mkpath(unnamed) && write_file(unnamed + "/0.csv", "x\n")
                                                      && dsd_qt::ImportService::journalAdd({unnamed}));
    expect("damage saved_systems.json", write_file(dsd_qt::json_store_path("saved_systems.json"), "{not json"));
    {
        const dsd_qt::ImportedFilesModel model(&host, &service);
        expect("an unreadable store deletes nothing", QFileInfo::exists(unnamed + "/0.csv") && QFileInfo::exists(keys));
        expect("an unreadable store keeps the journal for the next start", journal() == QStringList{unnamed});
        waitForWorker(service);
    }
    QFile::remove(dsd_qt::json_store_path("saved_systems.json"));
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        expect("a readable store settles the kept entry", !QFileInfo::exists(unnamed) && journal().isEmpty());
        model.remove(model.rowForPath(stored));
        waitForWorker(service);
    }
}

/* Whether the channel map @p map, a plain stored row, still loads, and the hex key list its first row names by -K
   still exists and validates. */
bool
plainMapValidates(const QString& map, const QString& keys) {
    dsd_csv_validation stats{};
    return dsd_csv_validate_chan_file(map.toUtf8().constData(), &stats) == 0 && QFileInfo::exists(keys)
           && dsd_csv_validate_key_file_hex(keys.toUtf8().constData(), &stats) == 0;
}

/* Another library row's CSV may need a file in a bundle's older revision (a library an older app version wrote, or a
   restore): a plain map's option cell, and a target list's channel map, name bundle A's first key list. The cleanup
   after A's replace, the startup cleanup and journal recovery all keep that revision while a row needs it, and still
   remove what nothing needs; a stored CSV that cannot be parsed deletes nothing. */
void
test_cleanup_keeps_revisions_other_rows_reach() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    const QTemporaryDir source;
    const QString bundled = source.filePath("bundled.csv");
    const QString plain = source.filePath("plain.csv");
    const QString targets = source.filePath("targets.csv");
    expect(
        "cross-row fixtures",
        write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
            && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n")
            && write_file(plain, "channel,frequency,mode\n1,851012500,p25\n")
            && write_file(source.filePath("key.csv"), "id,value\n01,ABCDEF0123\n")
            && write_file(source.filePath("map.csv"), "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,key.csv\n")
            && write_file(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                   "one,p25-trunk,851012500,map.csv,250,,\n"));
    dsd_qt::ImportService service(host.importTransport());
    QString a;
    QString b;
    QString t;
    QString root;
    QString keys;
    QByteArray mapB;
    const auto targetValidates = [&t] {
        return dsd_app_trunk_scan_validate_bundle(t.toUtf8().constData(), nullptr, nullptr, nullptr, 0) == 0;
    };
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        a = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
        b = importAndWait(model, plain, "plain.csv", "chan").value("path").toString();
        t = importAndWait(model, targets, "targets.csv", "trunkTargets").value("path").toString();
        waitForWorker(service);
        root = model.get(model.rowForPath(a)).value("bundleRoot").toString();
        keys = firstCompanion(a, 3);
        const QString nested = firstCompanion(t, 3);
        // B's option cell and T's channel map name A's key list where it is stored now.
        mapB = "channel,frequency,mode,options\n1,851012500,p25,-K "
               + QFileInfo(b).dir().relativeFilePath(keys).toUtf8() + "\n";
        expect("other rows name A's key list",
               !root.isEmpty() && keys.startsWith(root + '/') && write_file(b, mapB)
                   && write_file(nested, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,"
                                             + QFileInfo(nested).dir().relativeFilePath(keys).toUtf8() + "\n"));
        expect("both rows validate", plainMapValidates(b, keys) && targetValidates());
        // While the decoder runs a replace reclaims nothing, so the startup cleanup below meets A's older revision.
        write_file(source.filePath("keys.csv"), "keyid,value\n02,12345\n");
        host.running = true;
        expect("A is replaced while the decoder runs",
               importAndWait(model, bundled, "bundled.csv", "chan", a).value("ok").toBool());
        host.running = false;
        waitForWorker(service);
        expect("A's map now reaches a new revision", !firstCompanion(a, 3).startsWith(QFileInfo(keys).absolutePath()));
    }
    const QString older = QFileInfo(keys).absolutePath();
    const QString orphan = root + "/33333333-3333-3333-3333-333333333333";
    expect("an orphan revision", QDir().mkpath(orphan) && write_file(orphan + "/0.csv", "x\n"));
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        waitForWorker(service);
        expect("the startup cleanup removes a revision nothing needs", !QFileInfo::exists(orphan));
        expect("the startup cleanup keeps a revision other rows need", plainMapValidates(b, keys) && targetValidates());
        const QString middle = QFileInfo(firstCompanion(a, 3)).absolutePath();
        expect("A is replaced again", importAndWait(model, bundled, "bundled.csv", "chan", a).value("ok").toBool());
        waitForWorker(service);
        expect("the cleanup after a replace removes the revision A left", !QFileInfo::exists(middle));
        expect("the cleanup after a replace keeps a revision other rows need",
               plainMapValidates(b, keys) && targetValidates());
    }

    // Journal recovery: the older revision's entry outlived its commit, beside one nothing needs.
    const QString unnamed = root + "/99999999-9999-9999-9999-999999999999";
    expect("journaled revisions", QDir().mkpath(unnamed) && write_file(unnamed + "/0.csv", "x\n")
                                      && dsd_qt::ImportService::journalAdd({older, unnamed}));
    {
        const dsd_qt::ImportedFilesModel model(&host, &service);
        expect("recovery keeps a journaled revision other rows need", plainMapValidates(b, keys) && targetValidates());
        expect("recovery removes a journaled revision nothing needs", !QFileInfo::exists(unnamed));
        expect("recovery settles the journal", journal().isEmpty());
        waitForWorker(service);
    }

    // A stored CSV that cannot be parsed (a repeated column) may need anything: neither recovery nor a cleanup deletes
    // a thing.
    expect("unparsed fixtures", QDir().mkpath(orphan) && write_file(orphan + "/0.csv", "x\n") && QDir().mkpath(unnamed)
                                    && write_file(unnamed + "/0.csv", "x\n")
                                    && dsd_qt::ImportService::journalAdd({unnamed})
                                    && write_file(b, "channel,frequency,mode,options,options\n"));
    {
        const dsd_qt::ImportedFilesModel model(&host, &service);
        expect("an unparsed row keeps the journal for the next start", journal() == QStringList{unnamed});
        waitForWorker(service);
        expect("an unparsed row deletes nothing",
               QFileInfo::exists(orphan + "/0.csv") && QFileInfo::exists(unnamed + "/0.csv") && targetValidates());
    }
    expect("B parses again", write_file(b, mapB));
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        waitForWorker(service);
        expect("once every row parses, what nothing needs goes",
               !QFileInfo::exists(orphan) && !QFileInfo::exists(unnamed) && journal().isEmpty());
        expect("and what other rows need stays", plainMapValidates(b, keys) && targetValidates());
        model.remove(model.rowForPath(t));
        model.remove(model.rowForPath(b));
        model.remove(model.rowForPath(a));
        waitForWorker(service);
    }
}

#ifdef _WIN32
/* Make @p junction a junction to the folder @p target. */
bool
make_junction(const QString& target, const QString& junction) {
    QProcess mklink;
    mklink.setProgram(QStringLiteral("cmd.exe"));
    mklink.setNativeArguments(QStringLiteral("/c mklink /J \"%1\" \"%2\"")
                                  .arg(QDir::toNativeSeparators(junction), QDir::toNativeSeparators(target)));
    mklink.start();
    return mklink.waitForFinished() && mklink.exitCode() == 0 && QFileInfo(junction).isJunction();
}
#endif

/* Removing a bundle removes the links inside it, never what they name (on Windows a junction and a symbolic link). */
void
test_bundle_removal_follows_no_link() {
    TestHost host;
    const QTemporaryDir source;
    const QTemporaryDir outside;
    const QString kept = outside.filePath("kept.txt");
    const QString bundled = source.filePath("bundled.csv");
    expect("bundle link fixtures",
           write_file(kept, "mine\n") && write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));
    dsd_qt::ImportedFilesModel model(&host);
    const QString stored = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
    const QString root = model.get(model.rowForPath(stored)).value("bundleRoot").toString();
    expect("a bundle to link in", !root.isEmpty());
    if (root.isEmpty()) {
        return;
    }
    expect("a folder link in the bundle", dsd_test_qt_symlink(outside.path(), root + "/linked"));
#ifdef _WIN32
    expect("a junction in the bundle", make_junction(outside.path(), root + "/joined"));
#endif
    expect("the bundle's row is removed", model.remove(model.rowForPath(stored)));
    expect("the bundle goes with its links", !QFileInfo::exists(root));
    expect("what the links name stays", read_file(kept) == "mine\n");
}

/* A saved system that names a revision's file in another case still keeps it, where case does not tell names apart. */
void
test_cleanup_matches_other_case() {
    const QString data = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir(data).removeRecursively();
    TestHost host;
    const QTemporaryDir source;
    const QString bundled = source.filePath("bundled.csv");
    expect("other-case fixtures",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    const QString stored = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
    waitForWorker(service);
    const QString root = model.get(model.rowForPath(stored)).value("bundleRoot").toString();
    expect("the other-case bundle is stored", !root.isEmpty());
    if (root.isEmpty()) {
        return; // the paths below would start at "/"
    }
    const QString named = root + "/44444444-4444-4444-4444-444444444444";
    const QString file = named + "/0.csv";
    expect("a revision", QDir().mkpath(named) && write_file(file, "id,value\n1,1\n"));
    if (QFileInfo::exists(file.toUpper())) {
        expect("a saved system names it in another case",
               dsd_qt::json_store_save_array("saved_systems.json",
                                             QJsonArray{QJsonObject{{"keyCsvPath", file.toUpper()}}}));
        expect("the bundle is replaced",
               importAndWait(model, bundled, "bundled.csv", "chan", stored).value("ok").toBool());
        waitForWorker(service);
        expect("the cleanup keeps what another case names", QFileInfo::exists(file));
        QFile::remove(dsd_qt::json_store_path("saved_systems.json"));
    }
    model.remove(model.rowForPath(stored));
    waitForWorker(service);
}

/* A reference spelled through a link to the library (as /data/data is to /data/user/0 on Android) still keeps its file:
   a stored map's option cell and a saved system's key list name A's revisions through a symlinked alias of imports/.
   The cleanup after a replace, the startup cleanup and journal recovery compare canonical paths. */
void
test_cleanup_matches_linked_spellings() {
    const QString data = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir(data).removeRecursively();
    TestHost host;
    const QTemporaryDir source;
    const QString bundled = source.filePath("bundled.csv");
    const QString plain = source.filePath("plain.csv");
    expect("linked fixtures",
           write_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n")
               && write_file(bundled, "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n")
               && write_file(plain, "channel,frequency,mode\n1,851012500,p25\n"));
    dsd_qt::ImportService service(host.importTransport());
    const QString alias = data + "/linked-imports";
    QString a;
    QString b;
    QString linkedKeys;
    QString orphan;
    QString named;
    QString older;
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        a = importAndWait(model, bundled, "bundled.csv", "chan").value("path").toString();
        b = importAndWait(model, plain, "plain.csv", "chan").value("path").toString();
        waitForWorker(service);
        const QString root = model.get(model.rowForPath(a)).value("bundleRoot").toString();
        const QString keys = firstCompanion(a, 3);
        older = QFileInfo(keys).absolutePath();
        orphan = root + "/33333333-3333-3333-3333-333333333333";
        named = root + "/44444444-4444-4444-4444-444444444444";
        const auto linked = [&alias](const QString& path) { return alias + path.mid(importsDirPath().size()); };
        linkedKeys = linked(keys);
        expect("a linked alias of the library", keys.startsWith(importsDirPath() + '/')
                                                    && dsd_test_qt_symlink(importsDirPath(), alias)
                                                    && QFileInfo::exists(linkedKeys));
        expect("B and a saved system name A's revisions through the alias",
               write_file(b, "channel,frequency,mode,options\n1,851012500,p25,-K \"" + linkedKeys.toUtf8() + "\"\n")
                   && QDir().mkpath(orphan) && write_file(orphan + "/0.csv", "x\n") && QDir().mkpath(named)
                   && write_file(named + "/0.csv", "id,value\n1,1\n")
                   && dsd_qt::json_store_save_array("saved_systems.json",
                                                    QJsonArray{QJsonObject{{"keyCsvPath", linked(named + "/0.csv")}}}));
        write_file(source.filePath("keys.csv"), "keyid,value\n02,12345\n");
        expect("A is replaced", importAndWait(model, bundled, "bundled.csv", "chan", a).value("ok").toBool());
        waitForWorker(service);
        expect("the cleanup after a replace removes a revision nothing needs", !QFileInfo::exists(orphan));
        expect("the cleanup after a replace keeps what a linked spelling names",
               plainMapValidates(b, linkedKeys) && QFileInfo::exists(named + "/0.csv"));
    }
    {
        const dsd_qt::ImportedFilesModel model(&host, &service);
        waitForWorker(service);
        expect("the startup cleanup keeps what a linked spelling names",
               plainMapValidates(b, linkedKeys) && QFileInfo::exists(named + "/0.csv"));
    }
    expect("journaled revisions named through the alias", dsd_qt::ImportService::journalAdd({older, named}));
    {
        dsd_qt::ImportedFilesModel model(&host, &service);
        expect("recovery keeps what a linked spelling names",
               plainMapValidates(b, linkedKeys) && QFileInfo::exists(named + "/0.csv") && journal().isEmpty());
        waitForWorker(service);
        model.remove(model.rowForPath(b));
        model.remove(model.rowForPath(a));
        waitForWorker(service);
    }
    QFile::remove(dsd_qt::json_store_path("saved_systems.json"));
#ifdef _WIN32
    expect("the alias is removed", QDir().rmdir(alias)); // a link to a folder goes as a folder there
#else
    expect("the alias is removed", QFile::remove(alias));
#endif
}

} // namespace

/* Issue #526: the channel-map review carries an analog row's own channel width in Hz -- an nfm row's
   --nfm-bandwidth-hz, an am row's --am-bandwidth-hz -- and nothing for a row that inherits the configured width or a
   digital row. */
static void
test_channel_review_bandwidth() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QFile file(source.filePath("nfm.csv"));
    const QByteArray bytes =
        "channel,frequency_hz,mode,options\n1,154430000,nfm,--nfm-bandwidth-hz 12500\n"
        "2,155100000,nfm,--squelch auto+8\n3,461000000,dmr,\n4,118300000,am,--am-bandwidth-hz 8333\n"
        "5,121500000,AM,\n6,154800000,nfm,--squelch noise+11\n";
    expect("write nfm map", file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
    file.close();
    const auto result = importAndWait(model, source.filePath("nfm.csv"), "Nfm.csv", "chan");
    expect("nfm map imports", result.value("ok").toBool());
    const int row = model.rowForPath(result.value("path").toString());
    if (row < 0) {
        return;
    }
    const auto review = model.channelProfiles(row);
    const auto rows = review.value("rows").toList();
    expect("nfm map review", review.value("ok").toBool() && rows.size() == 6);
    if (rows.size() == 6) {
        expect("reports the row's own width", rows[0].toMap().value("bandwidthHz").toInt() == 12500);
        expect("an inheriting nfm row carries none", !rows[1].toMap().value("bandwidthHz").isValid());
        expect("a digital row carries none", !rows[2].toMap().value("bandwidthHz").isValid());
        expect("the nfm row names its mode", rows[0].toMap().value("mode") == "nfm");
        expect("reports the am row's own width",
               rows[3].toMap().value("bandwidthHz").toInt() == 8333 && rows[3].toMap().value("mode") == "am");
        expect("an inheriting am row carries none, in the canonical spelling",
               !rows[4].toMap().value("bandwidthHz").isValid() && rows[4].toMap().value("mode") == "am");
        /* Issue #518 follow-up: a row's own auto squelch reaches the review as its margin; a level carries none. */
        expect("reports the row's own auto squelch",
               rows[1].toMap().value("squelchMarginDb").toInt() == 8 && rows[1].toMap().value("squelchDb").isValid());
        expect("a row without an auto squelch carries no margin", !rows[0].toMap().value("squelchMarginDb").isValid());
        expect("an auto squelch is not the noise squelch", !rows[1].toMap().value("squelchNoise").toBool());
        expect("reports the row's own noise squelch", rows[5].toMap().value("squelchMarginDb").toInt() == 11
                                                          && rows[5].toMap().value("squelchNoise").toBool());
    }
    model.remove(row);
}

/* Issue #527: the channel-map review carries an nfm row's own tone policy (its dsd_tone_filter_mode and its list as
   displayed), and nothing for a row that runs the configured policy -- an am row, which cannot set one, included. */
static void
test_channel_review_tone_filter() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    QFile file(source.filePath("tone.csv"));
    const QByteArray bytes = "channel,frequency_hz,mode,options\n1,154430000,nfm,--tone-allow 100.0/D023N\n"
                             "2,155475000,nfm,--tone-block=67\n3,155520000,nfm,--no-tone-filter\n"
                             "4,155535000,nfm,\n5,118300000,am,\n6,461000000,dmr,\n";
    expect("write tone map", file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
    file.close();
    const auto result = importAndWait(model, source.filePath("tone.csv"), "Tone.csv", "chan");
    expect("tone map imports", result.value("ok").toBool());
    const int row = model.rowForPath(result.value("path").toString());
    if (row < 0) {
        return;
    }
    const auto review = model.channelProfiles(row);
    const auto rows = review.value("rows").toList();
    expect("tone map review", review.value("ok").toBool() && rows.size() == 6);
    if (rows.size() == 6) {
        expect("reports the row's allow list", rows[0].toMap().value("toneFilter").toInt() == DSD_TONE_FILTER_ALLOW
                                                   && rows[0].toMap().value("toneList") == "100.0 Hz/D023N");
        expect("reports the row's block list", rows[1].toMap().value("toneFilter").toInt() == DSD_TONE_FILTER_BLOCK
                                                   && rows[1].toMap().value("toneList") == "67.0 Hz");
        expect("reports the row's own off", rows[2].toMap().value("toneFilter").isValid()
                                                && rows[2].toMap().value("toneFilter").toInt() == DSD_TONE_FILTER_OFF
                                                && rows[2].toMap().value("toneList").toString().isEmpty());
        for (int i = 3; i < 6; ++i) {
            expect("a row without its own policy carries none",
                   !rows[i].toMap().value("toneFilter").isValid()
                       && rows[i].toMap().value("toneList").toString().isEmpty());
        }
    }
    model.remove(row);
}

static void
test_channel_bundle() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const auto write = [&](const QString& name, const QByteArray& bytes) {
        QFile file(source.filePath(name));
        expect("write bundle fixture", file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
        return source.filePath(name);
    };
    const QString keys = write("keys.csv", "keyid,value\n02,ABCDE\n");
    const QString map = write("map.csv", "tg_dec,keyid_hex\n123,02\n");
    const QString channels =
        write("channels.csv",
              "channel,frequency_hz,mode,keys_hex_csv,options\n1,461000000,dmr,keys.csv,--dmr-tg-key-csv 'map.csv' "
              "--squelch-db -60\n");
    auto result = importAndWait(model, channels, "Bundle.csv", "chan");
    expect("bundle imports with local companions", result.value("ok").toBool());
    const QString stored = result.value("path").toString();
    const int row = model.rowForPath(stored);
    expect("bundle registered", row >= 0);
    if (row < 0) {
        return;
    }
    const QString root = model.get(row).value("bundleRoot").toString();
    expect("bundle has private ownership", !root.isEmpty());
    const auto review = model.channelProfiles(row);
    const auto profileRows = review.value("rows").toList();
    expect("bundle row review succeeds", review.value("ok").toBool() && profileRows.size() == 1);
    if (!profileRows.isEmpty()) {
        const auto profile = profileRows.first().toMap();
        expect("row review identifies collection and mapping",
               profile.value("keySource").toInt() == 2 && profile.value("mappings").toInt() == 1);
        /* #521: the row's own squelch reaches the review; an inheriting row carries none. */
        expect("row review reports the row squelch", profile.value("squelchDb").toInt() == -60);
        expect("a level squelch carries no auto margin", !profile.value("squelchMarginDb").isValid());
        expect("row review never contains key material",
               !QJsonDocument::fromVariant(profile).toJson().contains("ABCDE"));
    }
    QFile primary(stored);
    expect("open stored bundle", primary.open(QIODevice::ReadOnly));
    const QByteArray original = primary.readAll();
    primary.close();
    expect("companion paths rewritten", original.contains("/0.csv") && original.contains("/1.csv"));
    QFile::remove(keys);
    QFile::remove(map);
    result = importAndWait(model, channels, "Bundle.csv", "chan", rowPath(model, row), QVariantMap());
    expect("missing companions are requested",
           !result.value("ok").toBool() && result.value("error").toString() == "companions");
    expect("missing update keeps previous file", primary.open(QIODevice::ReadOnly) && primary.readAll() == original);
    primary.close();
    const QString replacementKey = write("replacement.csv", "keyid,value\n02,12345\n");
    const QString badMap = write("invalid.csv", "tg_dec,keyid_hex\ninvalid,02\n");
    result = importAndWait(model, channels, "Bundle.csv", "chan", rowPath(model, row),
                           {{"keys.csv", replacementKey}, {"map.csv", badMap}});
    expect("invalid companion rejects whole update", !result.value("ok").toBool());
    // The parser's reason names the companion by the file the user picked, never by its staging copy.
    const QString why = result.value("detail").toString();
    expect("an invalid companion's reason names the picked file",
           why.contains("invalid.csv") && !why.contains("import-staging"));
    expect("failed update keeps previous bundle", primary.open(QIODevice::ReadOnly) && primary.readAll() == original);
    primary.close();
    model.remove(row);
    expect("removing bundle frees companions", !QDir(root).exists());
}

/* Issue #637: a spreadsheet saves an options cell holding a double quote wrapped in double quotes, each quote inside
   doubled. The bundle import finds the companion the loader reads in it and rewrites it in place, leaving a cell the
   channel-map loader still takes, with its service name intact. */
static void
test_channel_bundle_quoted_options() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const auto write = [&](const QString& name, const QByteArray& bytes) {
        QFile file(source.filePath(name));
        expect("write quoted bundle fixture", file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size());
        return source.filePath(name);
    };
    (void)write("my keys.csv", "keyid,value\n02,ABCDE\n");
    const QByteArray text = "channel,frequency_hz,mode,options\n"
                            "1,464125000,dmr,\"--dcc-name \"\"7=St Mary's\"\" -K \"\"my keys.csv\"\"\"\n";
    const QString channels = write("quoted.csv", text);
    expect("quoted cell names its companion",
           dsd_qt::csv_companion_references(QString::fromUtf8(text)) == QStringList{"my keys.csv"});
    const auto result = importAndWait(model, channels, "Quoted.csv", "chan");
    expect("quoted bundle imports", result.value("ok").toBool());
    const QString stored = result.value("path").toString();
    const int row = model.rowForPath(stored);
    expect("quoted bundle registered", row >= 0);
    if (row < 0) {
        return;
    }
    QFile primary(stored);
    expect("open stored quoted bundle", primary.open(QIODevice::ReadOnly));
    const QByteArray rewritten = primary.readAll();
    primary.close();
    expect("the cell keeps its quoting and service name", rewritten.contains(",\"--dcc-name \"\"7=St Mary's\"\" -K ")
                                                              && !rewritten.contains("my keys.csv")
                                                              && rewritten.trimmed().endsWith("\""));
    dsd_csv_validation stats{};
    expect("the rewritten map still loads", dsd_csv_validate_chan_file(stored.toUtf8().constData(), &stats) == 0
                                                && stats.accepted == 1 && stats.skipped == 0);
    model.remove(row);
}

/* Issue #1037 B4: the bundle import judges a channel map's options cells as the loader does. The options column is the
   one the loader's header rules find (a quoted "options" header is a column it ignores), and each cell there, quoted by
   a spreadsheet or not, goes through the loader's file visitor on its own text before any companion is looked for. A
   cell the visitor refuses refuses the import as a format error naming the row and the option, never the value, and
   no companion is asked for; the cell is never read another way (unquoted, `--key-profile-ref ""site -F""` would be
   the reference "site" and -F). Cells the loader takes, with companions, still import. */
/* A service name holding "-K=" before a direct key, a reference and a switch (synthetic values). */
static const char kNamedKeyCell[] = "--dcc-name \"7=X -K=\" -b 42 --key-profile-ref=site_1 \"-F\"";

static void
test_channel_bundle_judges_options_cells_as_the_loader() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    expect("write the companion", write_private_file(source.filePath("keys.csv"), "keyid,value\n02,ABCDE\n"));
    expect("write the group companion",
           write_private_file(source.filePath("groups.csv"), "TG,Mode,Name\n101,D,Dispatch\n"));
    const QString header = "channel,frequency_hz,mode,options\n";
    const QString refusedQuoted = header + "1,464125000,dmr,\"--key-profile-ref \"\"site -F\"\" -K keys.csv\"\n";
    /* A quoted cell the loader refuses names no companion, never read another way (backup inspection reads it too). */
    expect("a refused quoted cell names no companion", dsd_qt::csv_companion_references(refusedQuoted).isEmpty());
    /* A refusal after a file operand was already read still names no companion. */
    expect("a cell refused after its -K names no companion",
           dsd_qt::csv_companion_references(header + "1,464125000,dmr,-K keys.csv --key-profile-ref=-x\n").isEmpty());
    expect("a service name holding -K= names no companion",
           dsd_qt::csv_companion_references(header + "1,464125000,dmr,--dcc-name \"7=X -K=foo.csv\"\n").isEmpty());
    expect("only a real file operand is a companion",
           dsd_qt::csv_companion_references(header + "1,464125000,dmr," + kNamedKeyCell + " -G groups.csv\n")
               == QStringList{QStringLiteral("groups.csv")});
    static const char k_ref_reason[] =
        "row 2: --key-profile-ref: expects 1 to 63 letters, digits, '_' or '-', not starting with '-'";

    const struct {
        const char* what;
        QString text;
        const char* reason; /* nullptr: imported */
    } cases[] = {
        /* its row refuses the map before row 3's missing companion is asked for */
        {"a quoted cell whose reference holds a space", refusedQuoted + "2,464100000,dmr,-K missing.csv\n",
         k_ref_reason},
        {"a quoted cell whose reference holds a '.'", header + "1,464125000,dmr,\"--key-profile-ref site.b\"\n",
         k_ref_reason},
        {"a quoted cell missing an option's value", header + "1,464125000,dmr,\"--squelch-db\"\n",
         "row 2: --squelch-db: requires a valid argument"},
        /* its row refuses the map before row 3's missing companion is asked for */
        {"an unquoted cell whose reference starts with '-'",
         header
             + "1,464125000,dmr,--dcc-name \"7=X -K=\" --key-profile-ref=-x \"-F\"\n2,464100000,dmr,-K missing.csv\n",
         k_ref_reason},
        /* an empty file operand is one the loader refuses: no blank companion is asked for */
        {"an empty file operand", header + "1,464125000,dmr,--dmr-tg-key-csv=\n",
         "row 2: --dmr-tg-key-csv: invalid value"},
        /* the loader trims ASCII white space only: a U+00A0 after the reference is part of it, and refuses it before
           the missing companion is asked for */
        {"a reference followed by a no-break space",
         header + "1,464125000,dmr,-K missing.csv --key-profile-ref site" + QChar(0x00A0) + "\n", k_ref_reason},
        /* both rows are notes in a column the loader ignores: no companion is asked for */
        {"a quoted header the loader ignores",
         "channel,frequency_hz,mode,\"options\"\n1,464125000,dmr,\"Call Dispatch\"\n2,464100000,dmr,-K missing.csv\n",
         nullptr},
        /* a "-K=" inside a quoted service name is no file operand: the loader needs no companion, none is asked for */
        {"a service name holding -K=", header + "1,464125000,dmr,--dcc-name \"7=X -K=foo.csv\"\n", nullptr},
        {"a service name holding -K= before a key, a reference and a switch",
         header + "1,464125000,dmr," + kNamedKeyCell + "\n", nullptr},
        {"the same with a companion", header + "1,464125000,dmr," + kNamedKeyCell + " -G groups.csv\n", nullptr},
        {"a quoted cell with a reference and a companion",
         header + "1,464125000,dmr,\"--key-profile-ref \"\"site-A_1\"\" -K keys.csv\"\n", nullptr},
        {"an unquoted cell with a reference and a companion",
         header + "1,464125000,dmr,--key-profile-ref=site-A_1 -K keys.csv\n", nullptr},
    };

    int n = 0;
    for (const auto& c : cases) {
        const QString name = QStringLiteral("map%1.csv").arg(n++);
        expect("write the map", write_private_file(source.filePath(name), c.text.toUtf8()));
        const int before = model.count();
        const auto result = importAndWait(model, source.filePath(name), name, "chan");
        const QString detail = result.value("detail").toString();
        if (c.reason != nullptr) {
            expect(c.what, !result.value("ok").toBool() && result.value("error") == "format"
                               && result.value("required").toStringList().isEmpty() && model.count() == before
                               && detail.startsWith("Channel map file '") && detail.endsWith(QLatin1String(c.reason))
                               && !detail.contains("site") && !detail.contains("7=X"));
            continue;
        }
        const int row = model.rowForPath(result.value("path").toString());
        expect(c.what, result.value("ok").toBool() && row >= 0 && result.value("required").toStringList().isEmpty());
        if (c.text.contains(QLatin1String(kNamedKeyCell))) {
            /* the rewrite replaces the file operand alone: the name, the key, the reference and the switch stay */
            const QByteArray stored = read_file(result.value("path").toString());
            expect("the rest of the cell stays as written",
                   stored.contains(QByteArray(",") + kNamedKeyCell) && !stored.contains("groups.csv"));
        }
        if (row >= 0) {
            model.remove(row);
        }
    }
    /* A key column's path is the loader's too: a U+00A0 after it names another file, never keys.csv. */
    const QString spaced =
        "channel,frequency_hz,mode,keys_hex_csv\n1,464125000,dmr,keys.csv" + QString(QChar(0x00A0)) + "\n";
    expect("write the spaced map", write_private_file(source.filePath("spaced.csv"), spaced.toUtf8()));
    const int before = model.count();
    const auto spacedResult = importAndWait(model, source.filePath("spaced.csv"), "spaced.csv", "chan");
    expect("a key path followed by a no-break space is not keys.csv",
           !spacedResult.value("ok").toBool() && model.count() == before);

    /* A file name that begins with U+FEFF is that name to the loader: the companion is that file, never k.csv. */
    const QString bomName = QString(QChar(0xFEFF)) + QStringLiteral("k.csv");
    expect("write k.csv", write_private_file(source.filePath("k.csv"), "keyid,value\n02,ABCDE\n"));
    expect("write the U+FEFF file", write_private_file(source.filePath(bomName), "keyid,value\n03,12345\n"));
    const QString bomMap = header + "1,464125000,dmr,-K " + bomName + " --key-profile-ref=alpha\n";
    expect("the U+FEFF name is the companion", dsd_qt::csv_companion_references(bomMap) == QStringList{bomName});
    expect("write the U+FEFF map", write_private_file(source.filePath("bom.csv"), bomMap.toUtf8()));
    const auto bomResult = importAndWait(model, source.filePath("bom.csv"), "bom.csv", "chan");
    const QString stored = bomResult.value("path").toString();
    const QByteArray storedMap = read_file(stored);
    const qsizetype at = storedMap.indexOf("-K ");
    const QByteArray operand = at < 0 ? QByteArray() : storedMap.mid(at + 3).split(' ').value(0);
    const QString companion = QFileInfo(stored).dir().filePath(QString::fromUtf8(operand));
    expect("the bundle holds the U+FEFF file, not k.csv",
           bomResult.value("ok").toBool() && read_file(companion) == "keyid,value\n03,12345\n");
    const int bomRow = model.rowForPath(stored);
    if (bomRow >= 0) {
        model.remove(bomRow);
    }
    // QTemporaryDir cannot remove a name Qt's text drops a leading U+FEFF from: the folder would be left behind.
    expect("remove the U+FEFF file", dsd_remove_file(dsd_qt::platform_path(source.filePath(bomName)).constData()) == 0);

    /* Issue #1111: an operand holding a variable names the file the decoder's expansions find, which the import cannot
       know for certain: it is asked for, never looked up, neither in the folder the variable names nor in a folder
       literally named "$DSD_B4_DIR" beside the map. */
    QTemporaryDir elsewhere;
    expect("write the expanded companion",
           elsewhere.isValid() && write_private_file(elsewhere.filePath("keys.csv"), "keyid,value\n04,23456\n"));
    expect("a folder literally named $DSD_B4_DIR", QDir(source.path()).mkpath("$DSD_B4_DIR"));
    expect("write the literal folder's keys.csv",
           write_private_file(source.filePath("$DSD_B4_DIR/keys.csv"), "keyid,value\n05,34567\n"));
    expect("set DSD_B4_DIR",
           dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_B4_DIR", elsewhere.path().toUtf8().constData()) == 0);
    const QString varMap = header + "1,464125000,dmr,\"-K\" $DSD_B4_DIR/keys.csv --key-profile-ref=alpha\n";
    expect("write the variable map", write_private_file(source.filePath("var.csv"), varMap.toUtf8()));
    const int beforeVar = model.count();
    const auto varResult = importAndWait(model, source.filePath("var.csv"), "var.csv", "chan");
    (void)dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_B4_DIR", nullptr);
    expect("a companion named through a variable is asked for",
           !varResult.value("ok").toBool() && varResult.value("error") == "companions"
               && varResult.value("required").toStringList().size() == 1 && model.count() == beforeVar);

#if defined(__linux__)
    /* A file name that is not UTF-8 (a raw 0xE9) cannot be carried through the app's text: the map is refused, naming
       the row and the option, and nothing is bundled, never the distinct file whose name holds U+FFFD. */
    const QByteArray rawName = QByteArray("k\xE9.csv");
    const QByteArray rawPath = QFile::encodeName(source.path()) + "/" + rawName;
    FILE* raw = dsd_fopen_private(rawPath.constData(), "wb");
    expect("write the raw-named file", raw != nullptr && fputs("keyid,value\n06,45678\n", raw) >= 0);
    if (raw != nullptr) {
        (void)fclose(raw);
    }
    expect("write the U+FFFD file",
           write_private_file(source.filePath(QStringLiteral("k") + QChar(0xFFFD) + QStringLiteral(".csv")),
                              "keyid,value\n07,56789\n"));
    const QByteArray rawMap = header.toUtf8() + "1,464125000,dmr,-K " + rawName + "\n";
    expect("write the raw map", write_private_file(source.filePath("raw.csv"), rawMap));
    const int beforeRaw = model.count();
    const auto rawResult = importAndWait(model, source.filePath("raw.csv"), "raw.csv", "chan");
    expect("a file name that is not UTF-8 refuses the map",
           !rawResult.value("ok").toBool() && rawResult.value("error") == "format"
               && rawResult.value("required").toStringList().isEmpty() && model.count() == beforeRaw
               && rawResult.value("detail").toString().endsWith(
                   QLatin1String("row 2: -K: the file name is not UTF-8 text")));
    // QTemporaryDir cannot remove a name Qt's text cannot hold: the folder would be left behind.
    expect("remove the raw-named file", dsd_remove_file(rawPath.constData()) == 0);
#endif
}

static void
test_target_bundle() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportService service(host.importTransport());
    dsd_qt::ImportedFilesModel model(&host, &service);
    expect("nested fixture directory", QDir(source.path()).mkpath("sub"));
    const auto write = [&](const QString& name, const QByteArray& text) {
        const auto path = source.filePath(name);
        expect("write target fixture", write_file(path, text));
        return path;
    };
    const auto channels = write(
        "map, one.csv",
        "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,sub/key.csv\n-1,851012500,p25,unused-missing.csv\n");
    const auto keys = write("sub/key.csv", "id,value\n01,ABCDEF0123\n");
    const auto groups = write("groups file.csv", "id,mode,name\n123,A,Dispatch\n");
    const auto dmr = write("dmr.csv", "tg_dec,keyid_hex\n123,01\n");
    const auto band = write("band.csv", "iden,base_hz,spacing_hz\n0,851000000,12500\n");
    const QByteArray header = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,OPTIONS,modulation,rtl_"
                              "gain,p25_bandplan_csv\r\n";
    const QByteArray csv = header
                           + "site 1,p25-trunk,851012500,\"map, one.csv\",,,\"note, keep\",--enc-follow "
                             "--scan-max-visit-ms 20000 --squelch-db -60,auto,0,band.csv\r\n"
                             "plant,dmr-conventional,461112500,,250,1200,private,-H 0123456789 --no-force-key -G "
                             "\"groups file.csv\" --dmr-tg-key-csv='dmr.csv',gfsk,18,\r\n";
    const auto targets = write("targets.csv", csv);
    auto result = importAndWait(model, targets, "Targets.csv", "trunkTargets");
    expect("target bundle imports", result.value("ok").toBool());
    if (!result.value("ok").toBool()) {
        DSD_FPRINTF(stderr, "%s\n", qPrintable(result.value("detail").toString()));
        return;
    }
    const QString path = result.value("path").toString();
    const int row = model.rowForPath(path);
    expect("target count", result.value("accepted").toInt() == 2);
    const auto preview = model.targetPreview(path);
    const auto rows = preview.value("rows").toList();
    expect("target preview", preview.value("ok").toBool() && rows.size() == 2);
    if (rows.size() == 2) {
        expect("preserves id and omitted timing",
               rows[0].toMap().value("id") == "site 1" && rows[0].toMap().value("dwellMs").toInt() == -1);
        expect("preserves explicit auto and timing",
               rows[0].toMap().value("modulation") == "auto" && rows[1].toMap().value("dwellMs").toInt() == 250);
        /* #521: a target's own squelch previews as dB; one that inherits previews as nothing. */
        expect("previews the target squelch", rows[0].toMap().value("squelchDb").toInt() == -60);
        expect("an inheriting target previews no squelch", !rows[1].toMap().value("squelchDb").isValid());
    }
    expect("preview contains no keys", !QJsonDocument::fromVariant(preview).toJson().contains("0123456789"));
    expect("metadata contains no keys",
           !read_file(dsd_qt::json_store_path("imported_files.json")).contains("0123456789"));
    const auto original = read_file(path);
    expect("notes and CRLF preserved", original.contains("\"note, keep\"") && original.contains("\r\n"));
    expect("private target file", dsd_test_qt_owner_only(path));
    dsd_trunk_scan_target_list parsed{};
    char error[512] = {};
    expect("rewritten file parses",
           dsd_trunk_scan_load_targets_csv(path.toUtf8().constData(), nullptr, &parsed, error, sizeof error) == 0);
    if (parsed.count == 2) {
        expect("scoped visit limit retained", parsed.targets[0].row_options.max_visit_ms == 20000);
        expect("explicit no force retained", (parsed.targets[1].row_options.present & DSD_SCAN_OPT_FORCE)
                                                 && parsed.targets[1].row_options.force == 0);
    }
    dsd_trunk_scan_target_list_reset(&parsed);
    host.running = true;
    expect("active replacement refused",
           !importAndWait(model, targets, "Targets.csv", "trunkTargets", rowPath(model, row), QVariantMap())
                .value("ok")
                .toBool());
    expect("active removal refused", !model.remove(row));
    host.running = false;
    write_file(band, "iden,base_hz,spacing_hz\n");
    result = importAndWait(model, targets, "Targets.csv", "trunkTargets", rowPath(model, row), QVariantMap());
    expect("empty bandplan rejects replacement",
           !result.value("ok").toBool() && result.value("detail").toString().contains("p25_bandplan_csv"));
    expect("rejected replacement preserves bytes", read_file(path) == original);
    write_file(band, "iden,base_hz,spacing_hz\n0,851000000,12500\n");
    result = importAndWait(model, targets, "Targets.csv", "trunkTargets", rowPath(model, row), QVariantMap());
    expect("replacement keeps stable path", result.value("ok").toBool() && result.value("path") == path);
    const QString root = model.get(row).value("bundleRoot").toString();
    waitForWorker(service);
    expect("old revisions reclaimed", QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size() == 1);

    // SAF references convey no sibling access, even when our host can copy them.
    host.documents.insert("content://targets", targets);
    result = importAndWait(model, "content://targets", "Android.csv", "trunkTargets");
    expect("SAF asks for companions", result.value("error") == "companions");
    host.documents.insert("content://channels", channels);
    const QVariantMap sources{
        {"map, one.csv", "content://channels"}, {"groups file.csv", groups}, {"dmr.csv", dmr}, {"band.csv", band}};
    QVariantMap selected;
    const auto labels = result.value("requiredLabels").toMap();
    for (auto i = labels.cbegin(); i != labels.cend(); ++i) {
        selected[i.key()] = sources.value(i.value().toString());
    }
    result = importAndWait(model, "content://targets", "Android.csv", "trunkTargets", QString(), selected);
    const auto nestedLabels = result.value("requiredLabels").toMap();
    expect("nested SAF reference has context",
           nestedLabels.values().contains(QStringLiteral("map, one.csv → sub/key.csv")));
    for (auto i = nestedLabels.cbegin(); i != nestedLabels.cend(); ++i) {
        if (i.value() == QStringLiteral("map, one.csv → sub/key.csv")) {
            selected[i.key()] = keys;
        }
    }
    result = importAndWait(model, "content://targets", "Android.csv", "trunkTargets", QString(), selected);
    expect("complete SAF bundle imports", result.value("ok").toBool());
    const QString androidPath = result.value("path").toString();

    // A retained channel map may refer to a leaf in another revision. GC must
    // follow the map, not assume every reachable file shares its directory.
    dsd_trunk_scan_target_list relocated{};
    expect("inspect revision fixture",
           dsd_trunk_scan_load_targets_csv(path.toUtf8().constData(), nullptr, &relocated, error, sizeof error) == 0);
    QString movedLeaf;
    const QString leafRevision = root + "/11111111-1111-1111-1111-111111111111";
    const QString orphanRevision = root + "/22222222-2222-2222-2222-222222222222";
    if (relocated.count > 0) {
        const QString storedMap = QString::fromUtf8(relocated.targets[0].chan_csv);
        QByteArray mapBytes = read_file(storedMap);
        const QByteArray leafName = mapBytes.split('\n').value(1).split(',').last();
        const QString oldLeaf = QFileInfo(storedMap).dir().filePath(QString::fromUtf8(leafName));
        expect("create revision fixture", QDir().mkpath(leafRevision) && QDir().mkpath(orphanRevision));
        movedLeaf = leafRevision + "/key.csv";
        expect("move nested leaf", QFile::rename(oldLeaf, movedLeaf));
        mapBytes.replace(',' + leafName + '\n', ",../11111111-1111-1111-1111-111111111111/key.csv\n");
        expect("rewrite cross-revision map", write_file(storedMap, mapBytes));
    }
    dsd_trunk_scan_target_list_reset(&relocated);
    QDir(source.path()).removeRecursively();
    int count = 0;
    uint32_t first = 0;
    expect("bundle outlives original documents",
           dsd_app_trunk_scan_validate_bundle(path.toUtf8().constData(), &count, &first, error, sizeof error) == 0
               && count == 2 && first == 851012500);
    dsd_qt::ImportedFilesModel reloaded(&host, &service);
    waitForWorker(service);
    expect("GC retains transitive dependencies", !movedLeaf.isEmpty() && QFile::exists(movedLeaf));
    expect("GC removes unreachable revisions", !QDir(orphanRevision).exists());
    expect("target import survives restart",
           reloaded.rowForPath(path) >= 0 && reloaded.targetPreview(path).value("ok").toBool());
    model.remove(model.rowForPath(androidPath));
    model.remove(model.rowForPath(path));
}

// Library metadata is advisory: only a visible selection may bind a companion.
static void
test_library_companions() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    UriTestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    const QString channel = source.filePath("map.csv");
    const QString keys = source.filePath("keys.csv");
    const QString targets = source.filePath("targets.csv");
    expect("library channel fixture", write_file(channel, "channel,frequency,mode\n1,851012500,p25\n"));
    expect("library key fixture", write_file(keys, "id,value\n1,12345\n"));
    expect("library target fixture",
           write_file(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_dec_csv\none,p25-"
                               "trunk,851012500,map.csv,,,,keys.csv\n"));
    const auto map = importAndWait(model, QUrl::fromLocalFile(channel).toString(), "map.csv", "chan");
    const auto hex = importAndWait(model, QUrl::fromLocalFile(keys).toString(), "keys.csv", "keysHex");
    const QString mapPath = map.value("path").toString();
    const QString hexPath = hex.value("path").toString();
    host.documents.insert("content://targets", targets);
    const auto before = read_file(dsd_qt::json_store_path("imported_files.json"));
    auto pending = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets");
    expect("library does not auto-link", pending.value("error") == "companions");
    const auto details = pending.value("requiredDetails").toMap();
    QString mapKey, keyKey;
    for (auto i = details.cbegin(); i != details.cend(); ++i) {
        const auto detail = i.value().toMap();
        if (detail.value("type") == "chan") {
            mapKey = i.key();
            expect("channel candidate uses stored path", detail.value("preselected") == mapPath);
            expect("channel candidate typed", detail.value("candidates").toList().size() == 1);
        } else if (detail.value("type") == "keysDec") {
            keyKey = i.key();
            expect("hex excluded from decimal candidates", detail.value("candidates").toList().isEmpty());
            expect("hex mismatch surfaced", detail.value("warning").toString().contains("expects decimal keys"));
        }
    }
    expect("typed requirements available", !mapKey.isEmpty() && !keyKey.isEmpty());
    expect("cancelled discovery leaves metadata unchanged",
           read_file(dsd_qt::json_store_path("imported_files.json")) == before);
    expect("cancelled discovery leaves library unchanged", model.count() == 2 && QFile::exists(mapPath));
    expect("cancelled discovery leaves no staged revision",
           QDir(dsd_qt::json_store_path("imports/bundles")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).isEmpty());
    auto rejected = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets", QString(),
                                  {{mapKey, mapPath}, {keyKey, hexPath}});
    expect("explicit library key type mismatch refused",
           rejected.value("error") == "companions" && rejected.value("required").toStringList() == QStringList{keyKey});
    expect("target mismatch explains actual and expected kinds inline",
           rejected.value("requiredDetails")
               .toMap()
               .value(keyKey)
               .toMap()
               .value("warning")
               .toString()
               .contains("keys.csv is a hex key file; this bundle expects decimal keys"));
    const auto dec = importAndWait(model, QUrl::fromLocalFile(keys).toString(), "decimal.csv", "keysDec");
    host.references.clear();
    const auto imported = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets", QString(),
                                        {{mapKey, mapPath}, {keyKey, dec.value("path")}});
    expect("library selections feed stager", imported.value("ok").toBool());
    expect("library channel and trunk leaf reach host as file URLs",
           host.references
               == QStringList{"content://targets", QUrl::fromLocalFile(mapPath).toString(),
                              QUrl::fromLocalFile(dec.value("path").toString()).toString()});
    const QString stored = imported.value("path").toString();
    const auto original = read_file(stored);
    const int row = model.rowForPath(stored);
    rejected = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets", rowPath(model, row),
                             {{mapKey, mapPath}, {keyKey, hexPath}});
    expect("rejected library replacement preserves target",
           !rejected.value("ok").toBool() && read_file(stored) == original);
    expect("original documents removed", QDir(source.path()).removeRecursively());
    expect("library-owned source removable independently", model.remove(model.rowForPath(mapPath)));
    expect("bundle owns independent private copies",
           dsd_app_trunk_scan_validate_bundle(stored.toUtf8().constData(), nullptr, nullptr, nullptr, 0) == 0);
}

static void
test_library_candidate_ranking() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    const QString channels = source.filePath("map.csv");
    const QString keys = source.filePath("keys.csv");
    expect("ranking channel", write_file(channels, "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,keys.csv\n"));
    expect("ranking keys", write_file(keys, "id,value\n1,12345\n"));
    // A nested SAF map keeps its opaque identity and typed leaf requirement.
    const QString targets = source.filePath("targets.csv");
    expect("ranking target",
           write_file(
               targets,
               "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\none,p25-trunk,851012500,map.csv,,,\n"));
    host.documents.insert("content://targets", targets);
    host.documents.insert("content://map", channels);
    auto result = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets");
    const QString slot = result.value("required").toStringList().value(0);
    const auto dec = importAndWait(model, keys, "keys.csv", "keysDec");
    importAndWait(model, keys, "another.csv", "keysDec");
    importAndWait(model, keys, "keys.csv", "keysHex");
    result =
        importAndWait(model, "content://targets", "Targets.csv", "trunkTargets", QString(), {{slot, "content://map"}});
    const auto details = result.value("requiredDetails").toMap();
    const auto missing = result.value("required").toStringList();
    expect("nested requirement offered", missing.size() == 1);
    const auto detail = details.value(missing.value(0)).toMap();
    expect("nested role retained", detail.value("type") == "keysDec");
    const auto candidates = detail.value("candidates").toList();
    expect("only role-compatible choices", candidates.size() == 2);
    expect("basename ranks first",
           !candidates.isEmpty() && candidates.first().toMap().value("path") == dec.value("path"));
    expect("multiple candidates never preselected", detail.value("preselected").toString().isEmpty());
    expect("nested label remains contextual",
           result.value("requiredLabels").toMap().values().contains(QStringLiteral("map.csv → keys.csv")));
}

static void
test_duplicate_library_names() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    // A pick is stored under its own name: the map and the key file are both picked as same.csv.
    const QString channels = source.filePath("map/same.csv");
    const QString keys = source.filePath("keys/same.csv");
    expect("duplicate keys fixture", QDir(source.path()).mkpath("map") && QDir(source.path()).mkpath("keys")
                                         && write_file(keys, "id,value\n1,12345\n")
                                         && write_file(source.filePath("map/leaf.csv"), "id,value\n1,12345\n"));
    expect("duplicate channels fixture",
           write_file(channels, "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,leaf.csv\n"));
    // Bundle primaries live under distinct roots, so equal library basenames
    // really occur even though plain library imports uniquify their paths.
    const auto first = importAndWait(model, channels, "same.csv", "chan");
    const auto second = importAndWait(model, channels, "same.csv", "chan");
    const auto hex = importAndWait(model, keys, "same.csv", "keysHex");
    expect("duplicate named bundles imported", first.value("ok").toBool() && second.value("ok").toBool());
    const QString targets = source.filePath("targets.csv");
    expect("duplicate target fixture",
           write_file(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv\n"
                               "one,p25-trunk,851012500,same.csv,,,,same.csv\n"));
    host.documents.insert("content://targets", targets);
    const auto result = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets");
    const auto details = result.value("requiredDetails").toMap();
    expect("same path different roles have distinct slots", result.value("required").toStringList().size() == 2);
    for (auto i = details.cbegin(); i != details.cend(); ++i) {
        const auto detail = i.value().toMap();
        const auto candidates = detail.value("candidates").toList();
        if (detail.value("type") == "chan") {
            expect("equal channel basenames both offered", candidates.size() == 2);
            expect("ambiguous names not preselected", detail.value("preselected").toString().isEmpty());
            expect("ambiguous names surfaced", detail.value("warning").toString().contains("Several imported files"));
        } else {
            expect("key role excludes both same-named channels", candidates.size() == 1);
            expect("key role uses correct private path", detail.value("preselected") == hex.value("path"));
        }
    }
}

static void
test_library_warning_display_names() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    const QString keys = source.filePath("keys.csv");
    const QString channels = source.filePath("channels.csv");
    expect("warning keys fixture", write_file(keys, "id,value\n1,12345\n"));
    expect("warning channels fixture",
           write_file(channels, "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,missing/shared.csv\n"));
    const auto dec = importAndWait(model, keys, "shared.csv", "keysDec");
    const auto hex = importAndWait(model, keys, "stored-hex.csv", "keysHex");
    // Persist a display name that differs from the private filename.
    auto rows = dsd_qt::json_store_load_array("imported_files.json");
    auto row = rows.at(model.rowForPath(hex.value("path").toString())).toObject();
    row.insert("name", "shared.csv");
    rows.replace(model.rowForPath(hex.value("path").toString()), row);
    expect("warning display name saved", dsd_qt::json_store_save_array("imported_files.json", rows));
    dsd_qt::ImportedFilesModel reloaded(&host);
    // A file can disappear after the model has loaded its library metadata.
    expect("same-kind stored file removed", QFile::remove(dec.value("path").toString()));
    const auto pending = importAndWait(reloaded, channels, "Map.csv", "chan");
    const auto slot = pending.value("required").toStringList().value(0);
    const QString warning = "shared.csv is a hex key file; this bundle expects decimal keys";
    expect("missing same-kind file adds no blank warning",
           pending.value("requiredDetails").toMap().value(slot).toMap().value("warning") == warning);
    const auto rejected = importAndWait(reloaded, channels, "Map.csv", "chan", QString(), {{slot, hex.value("path")}});
    expect("picked mismatch uses the library display name once",
           rejected.value("requiredDetails").toMap().value(slot).toMap().value("warning") == warning);
}

static void
test_channel_companion_roles() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    UriTestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    const QString channels = source.filePath("channels.csv");
    // A pick is stored under its own name.
    const QString decimal = source.filePath("decimal.csv");
    const QString keys = source.filePath("hex.csv");
    expect("channel role keys", write_file(decimal, "id,value\n1,12345\n") && write_file(keys, "id,value\n1,12345\n"));
    const auto dec = importAndWait(model, QUrl::fromLocalFile(decimal).toString(), "decimal.csv", "keysDec");
    const auto hex = importAndWait(model, QUrl::fromLocalFile(keys).toString(), "hex.csv", "keysHex");
    expect("channel role fixture",
           write_file(channels,
                      "channel,frequency,mode,options\n1,851012500,p25,-k same.csv\n2,852012500,p25,-K same.csv\n"));
    host.documents.insert("content://channels", channels);
    const auto pending = importAndWait(model, "content://channels", "Map.csv", "chan");
    const auto details = pending.value("requiredDetails").toMap();
    expect("channel roles get separate slots", pending.value("required").toStringList().size() == 2);
    QVariantMap selected;
    for (auto i = details.cbegin(); i != details.cend(); ++i) {
        selected.insert(i.key(), i.value().toMap().value("type") == "keysDec" ? dec.value("path") : hex.value("path"));
    }
    host.references.clear();
    const auto imported = importAndWait(model, "content://channels", "Map.csv", "chan", QString(), selected);
    expect("channel role selections import", imported.value("ok").toBool());
    expect("library channel companions reach host as file URLs",
           host.references
               == QStringList{"content://channels", QUrl::fromLocalFile(dec.value("path").toString()).toString(),
                              QUrl::fromLocalFile(hex.value("path").toString()).toString()});
    expect("channel role copies remain separate",
           read_file(imported.value("path").toString()).contains("/0.csv")
               && read_file(imported.value("path").toString()).contains("/1.csv"));
    for (auto i = selected.begin(); i != selected.end(); ++i) {
        i.value() = hex.value("path");
    }
    const auto rejected = importAndWait(model, "content://channels", "Map.csv", "chan", QString(), selected);
    const auto missing = rejected.value("required").toStringList();
    expect("channel type mismatch requests only the wrong slot",
           rejected.value("error") == "companions" && missing.size() == 1);
    expect("channel mismatch explains actual and expected kinds inline",
           rejected.value("requiredDetails")
               .toMap()
               .value(missing.value(0))
               .toMap()
               .value("warning")
               .toString()
               .contains("hex.csv is a hex key file; this bundle expects decimal keys"));
}

static void
test_channel_companion_uri_forms() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    UriTestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    const QString channels = source.filePath("channels.csv");
    const QString keyCsvPath = source.filePath("keys # 100%.csv");
    expect("URI channel fixture",
           write_file(channels, "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,missing.csv\n"));
    expect("URI key fixture", write_file(keyCsvPath, "id,value\n1,12345\n"));
    expect("URI host rejects scheme-less input",
           importAndWait(model, keyCsvPath, "keys.csv", "keysDec").value("error") == "read" && model.rowCount() == 0);
    const QString fileUri = QUrl::fromLocalFile(keyCsvPath).toString(QUrl::FullyEncoded);
    const QString contentUri = "content://test.documents/document/keys%3A1?version=2";
    host.documents.insert("content://channels", channels);
    host.documents.insert(contentUri, keyCsvPath);
    const auto pending = importAndWait(model, "content://channels", "Map.csv", "chan");
    const QString slot = pending.value("required").toStringList().value(0);
    expect("URI channel requirement", !slot.isEmpty());
    for (const auto& selected : {keyCsvPath, fileUri, contentUri}) {
        host.references.clear();
        const auto imported =
            importAndWait(model, "content://channels", "Map.csv", "chan", QString(), {{slot, selected}});
        expect("channel companion URI form imports", imported.value("ok").toBool());
        const QString expected = selected == keyCsvPath ? QUrl::fromLocalFile(keyCsvPath).toString() : selected;
        expect("channel normalizes paths and preserves existing URIs",
               host.references == QStringList{"content://channels", expected});
        const QString path = imported.value("path").toString();
        const auto relative = QString::fromUtf8(read_file(path)).split('\n').value(1).split(',').value(3);
        expect("channel URI copy retains bytes",
               read_file(QFileInfo(path).dir().filePath(relative)) == read_file(keyCsvPath));
    }
}

static void
test_nested_companion_uri_forms() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    UriTestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    const QString targets = source.filePath("targets.csv");
    const QString channels = source.filePath("map # 100%.csv");
    const QString keyCsvPath = source.filePath("keys # 100%.csv");
    expect("nested URI target fixture",
           write_file(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                               "one,p25-trunk,851012500,map.csv,,,\n"));
    expect("nested URI channel fixture",
           write_file(channels, "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,missing.csv\n"));
    expect("nested URI key fixture", write_file(keyCsvPath, "id,value\n1,12345\n"));
    const QString channelUri = QUrl::fromLocalFile(channels).toString(QUrl::FullyEncoded);
    const QString keyUri = QUrl::fromLocalFile(keyCsvPath).toString(QUrl::FullyEncoded);
    const QString contentMap = "content://test.documents/document/map%3A1?version=2";
    const QString contentKeys = "content://test.documents/document/keys%3A1?version=2";
    host.documents.insert("content://targets", targets);
    host.documents.insert(contentMap, channels);
    host.documents.insert(contentKeys, keyCsvPath);
    const auto pending = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets");
    const QString mapSlot = pending.value("required").toStringList().value(0);
    expect("nested URI map requirement", !mapSlot.isEmpty());
    const QStringList mapForms{channels, channelUri, contentMap};
    const QStringList keyForms{keyCsvPath, keyUri, contentKeys};
    for (int i = 0; i < mapForms.size(); ++i) {
        const auto nested = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets", QString(),
                                          {{mapSlot, mapForms[i]}});
        const auto missing = nested.value("required").toStringList();
        expect("nested URI leaf requirement", nested.value("error") == "companions" && missing.size() == 1);
        const auto identity = QJsonDocument::fromJson(missing.value(0).toUtf8()).array();
        expect("nested identity retains original selection",
               identity == QJsonArray{mapForms[i], "missing.csv", "keysDec"});
        host.references.clear();
        const auto imported = importAndWait(model, "content://targets", "Targets.csv", "trunkTargets", QString(),
                                            {{mapSlot, mapForms[i]}, {missing.value(0), keyForms[i]}});
        expect("nested companion URI forms import", imported.value("ok").toBool());
        expect("nested copies normalize paths and preserve existing URIs",
               host.references
                   == QStringList{"content://targets", i == 0 ? QUrl::fromLocalFile(channels).toString() : mapForms[i],
                                  i == 0 ? QUrl::fromLocalFile(keyCsvPath).toString() : keyForms[i]});
        expect("nested URI bundle validates",
               dsd_app_trunk_scan_validate_bundle(imported.value("path").toString().toUtf8().constData(), nullptr,
                                                  nullptr, nullptr, 0)
                   == 0);
    }
}

static void
test_target_primary_collision(const char* label, const QByteArray& csv, const QString& companion,
                              const QByteArray& companionBytes) {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString targets = source.filePath("targets.csv");
    expect("write collision primary", write_file(targets, csv));
    expect("write collision companion", write_file(source.filePath(companion), companionBytes));
    const auto imported = importAndWait(model, targets, "Targets.csv", "trunkTargets");
    expect("collision baseline imports", imported.value("ok").toBool());
    expect("collision baseline target count", imported.value("accepted").toInt() == 1);
    const QString path = imported.value("path").toString();
    const int row = model.rowForPath(path);
    expect("collision baseline registered", row >= 0);
    if (row < 0) {
        return;
    }
    const QByteArray original = read_file(path);
    const QString root = model.get(row).value("bundleRoot").toString();
    const QStringList revisions = QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    expect("collision baseline has one revision", revisions.size() == 1);
    const QString revision = QDir(root).filePath(revisions.value(0));
    const QString storedCompanion = revision + "/0.csv";
    expect("collision baseline companion stored", read_file(storedCompanion) == companionBytes);

    QByteArray replacement = csv;
    replacement.replace(companion.toUtf8(), "targets.csv");
    const QString update = source.filePath("replacement.csv");
    expect("write colliding replacement", write_file(update, replacement));
    // SAF supplies only the selected document, with no local sibling access.
    host.documents.insert("content://replacement", update);
    const auto result = importAndWait(model, "content://replacement", "Replacement.csv", "trunkTargets",
                                      rowPath(model, row), QVariantMap());
    expect(label, !result.value("ok").toBool());
    expect("collision requests companions", result.value("error").toString() == "companions");
    expect("collision reports missing reference", !result.value("required").toStringList().isEmpty());
    expect("collision preserves stored primary", read_file(path) == original);
    expect("collision preserves previous revision", QDir(revision).exists());
    expect("collision preserves previous companion", QFileInfo(storedCompanion).isFile());
    expect("collision preserves companion bytes", read_file(storedCompanion) == companionBytes);
    model.remove(row);
}

static void
test_target_channel_primary_collision() {
    test_target_primary_collision("chan_csv must not bind to stored primary",
                                  "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                  "one,p25-trunk,851012500,map.csv,,,\n",
                                  "map.csv", "channel,frequency,mode\n1,851012500,p25\n");
}

static void
test_target_key_primary_collision() {
    test_target_primary_collision("-K must not bind to stored primary",
                                  "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                                  "one,p25-conventional,851012500,,,,,-K keys.csv\n",
                                  "keys.csv", "id,value\n01,ABCDEF0123\n");
}

static QString
stored_target_channel(const QString& path) {
    dsd_trunk_scan_target_list parsed{};
    char error[512] = {};
    expect("detached target parses",
           dsd_trunk_scan_load_targets_csv(path.toUtf8().constData(), nullptr, &parsed, error, sizeof error) == 0);
    expect("detached target count", parsed.count == 1);
    const QString channel = parsed.count == 1 ? QString::fromUtf8(parsed.targets[0].chan_csv) : QString();
    dsd_trunk_scan_target_list_reset(&parsed);
    return channel;
}

static void
test_target_detached_copy() {
    QTemporaryDir source;
    QTemporaryDir detached;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QByteArray keys = "id,value\n01,ABCDEF0123\n";
    const QString targets = source.filePath("targets.csv");
    expect("write detached keys", write_file(source.filePath("keys.csv"), keys));
    expect("write detached channel map",
           write_file(source.filePath("map.csv"), "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n"));
    expect("write detached targets",
           write_file(targets, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                               "one,p25-trunk,851012500,map.csv,250,,\n"));
    const auto imported = importAndWait(model, targets, "Targets.csv", "trunkTargets");
    expect("detached baseline imports", imported.value("ok").toBool());
    const QString path = imported.value("path").toString();
    const int row = model.rowForPath(path);
    expect("detached baseline registered", row >= 0);
    if (row < 0) {
        return;
    }
    const QString root = model.get(row).value("bundleRoot").toString();
    const QString originalMap = stored_target_channel(path);
    const QByteArray original = read_file(path);
    expect("stored primary names revision map",
           original.contains(QDir(root).relativeFilePath(originalMap).toUtf8()) && original.contains("/0.csv"));
    expect("stored map names nested key", read_file(originalMap).contains(",1.csv\n"));
    const QString copy = detached.filePath("edited.csv");
    expect("copy primary outside bundle", QFile::copy(path, copy));
    expect("detached directory is outside bundle", !copy.startsWith(root + '/'));
    QByteArray edited = read_file(copy);
    edited.replace(",250,", ",450,");
    expect("detached edit changes dwell", edited != original && edited.contains(",450,"));
    expect("write detached edit", write_file(copy, edited));
    expect("remove original sources", QDir(source.path()).removeRecursively());

    const auto result = importAndWait(model, copy, "Edited.csv", "trunkTargets", rowPath(model, row), QVariantMap());
    expect("detached replacement reuses companions", result.value("ok").toBool());
    expect("detached replacement keeps primary path", result.value("path").toString() == path);
    expect("detached replacement retains dwell edit", read_file(path).contains(",450,"));
    int count = 0;
    char error[512] = {};
    expect("detached replacement bundle validates",
           dsd_app_trunk_scan_validate_bundle(path.toUtf8().constData(), &count, nullptr, error, sizeof error) == 0);
    expect("detached replacement validated count", count == 1);
    const QString storedMap = stored_target_channel(path);
    expect("detached replacement channel remains reachable", QFileInfo(storedMap).isFile());
    const QByteArray keyName = read_file(storedMap).split('\n').value(1).split(',').last();
    const QString storedKey = QFileInfo(storedMap).dir().filePath(QString::fromUtf8(keyName));
    expect("detached replacement nested key remains reachable", QFileInfo(storedKey).isFile());
    expect("detached replacement preserves nested key bytes", read_file(storedKey) == keys);
    model.remove(row);
}

namespace {

/* A session override of the environment variable @p name for one scope; the name reads as it did once it goes. */
class SessionEnv {
  public:
    SessionEnv(const char* name, const char* value) : m_name(name) {
        char before[4096];
        const char* old = dsd_env_read(name, before, sizeof before);
        m_had = old != nullptr;
        if (m_had) {
            m_old = old;
        }
        m_set = dsd_env_set(DSD_ENV_LAYER_SESSION, name, value) == 0;
    }

    SessionEnv(const SessionEnv&) = delete;
    SessionEnv& operator=(const SessionEnv&) = delete;

    ~SessionEnv() { (void)dsd_env_set(DSD_ENV_LAYER_SESSION, m_name, m_had ? m_old.constData() : nullptr); }

    bool
    set() const {
        return m_set;
    }

  private:
    const char* m_name;
    QByteArray m_old;
    bool m_had = false;
    bool m_set = false;
};

#if defined(__linux__)
/* Counts the opens of a set of files from now on (inotify IN_OPEN), so a test can tell how often a file was opened.
   Closes are watched too: inotify merges an event with an identical one still queued, so opens with no close between
   them would count once. */
class OpenWatch {
  public:
    explicit OpenWatch(const QStringList& paths) : m_fd(inotify_init1(IN_NONBLOCK | IN_CLOEXEC)) {
        m_ok = m_fd >= 0;
        for (const QString& path : paths) {
            m_ok = m_ok && inotify_add_watch(m_fd, QFile::encodeName(path).constData(), IN_OPEN | IN_CLOSE) >= 0;
        }
    }

    OpenWatch(const OpenWatch&) = delete;
    OpenWatch& operator=(const OpenWatch&) = delete;

    ~OpenWatch() {
        if (m_fd >= 0) {
            (void)close(m_fd);
        }
    }

    bool
    valid() const {
        return m_ok;
    }

    /* The opens seen since the last call. */
    int
    opens() {
        int count = 0;
        alignas(struct inotify_event) char events[4096];
        ssize_t got = 0;
        while ((got = read(m_fd, events, sizeof events)) > 0) {
            for (qsizetype at = 0; at < got;) {
                struct inotify_event event;
                DSD_MEMCPY(&event, events + at, sizeof event);
                count += (event.mask & IN_OPEN) != 0 ? 1 : 0;
                at += static_cast<qsizetype>(sizeof event) + static_cast<qsizetype>(event.len);
            }
        }
        return count;
    }

  private:
    int m_fd = -1;
    bool m_ok = false;
};
#endif

} // namespace

/* The labels (the paths as the CSV writes them) of the companions @p result still asks for. */
static QStringList
requiredLabels(const QVariantMap& result) {
    QStringList labels;
    const QVariantMap names = result.value("requiredLabels").toMap();
    for (const QString& key : result.value("required").toStringList()) {
        labels.append(names.value(key).toString());
    }
    labels.sort();
    return labels;
}

/* Issue #830: where the host browses the whole device, a CSV finds companions by path only inside its own folder
   tree, by a relative name, as a regular file whose real path stays there; the rest stay required on the sheet. An
   explicit choice is taken wherever it is, and a host without the browser finds every file it names, as before. */
static void
test_confined_companion_lookup() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    const QTemporaryDir tmp;
    const QString folder = tmp.filePath("browse/lists");
    const QString elsewhere = tmp.filePath("elsewhere");
    expect("confinement folders", QDir().mkpath(folder + "/sub") && QDir().mkpath(elsewhere));
    const QByteArray keys = "id,value\n1,12345\n";
    const QString outsideAbsolute = elsewhere + "/abs.csv";
    const QString insideAbsolute = folder + "/inside.csv";
    bool fixtures = write_file(folder + "/groups.csv", keys) && write_file(folder + "/sub/keys.csv", keys)
                    && write_file(tmp.filePath("browse/outside.csv"), keys) && write_file(outsideAbsolute, keys)
                    && write_file(insideAbsolute, keys) && write_file(elsewhere + "/target.csv", keys)
                    && write_file(folder + "/sub/real.csv", keys);
    QString csv = "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,groups.csv\n2,851025000,p25,sub/keys.csv\n"
                  "3,851037500,p25,../outside.csv\n4,851050000,p25,"
                  + outsideAbsolute + "\n5,851062500,p25," + insideAbsolute + "\n";
    QStringList confinedOut = {QStringLiteral("../outside.csv"), outsideAbsolute, insideAbsolute};
    fixtures = fixtures && dsd_test_qt_symlink(elsewhere + "/target.csv", folder + "/link.csv")
               && dsd_test_qt_symlink(folder + "/sub/real.csv", folder + "/inlink.csv");
    csv += "6,851075000,p25,link.csv\n7,851087500,p25,inlink.csv\n";
    // A link is never looked up (issue #1111), even one that stays in the tree.
    confinedOut.append(QStringLiteral("link.csv"));
    confinedOut.append(QStringLiteral("inlink.csv"));
    confinedOut.sort();
    const QString primary = folder + "/chan.csv";
    expect("confinement fixtures", fixtures && write_file(primary, csv.toUtf8()));

    TestHost host;
    host.browser = true;
    dsd_qt::ImportedFilesModel model(&host);
#if defined(__linux__)
    // Confinement comes before any open: a file out of the tree is never opened by the lookup (issue #1111).
    OpenWatch outOfTree({outsideAbsolute, insideAbsolute, tmp.filePath("browse/outside.csv")});
    expect("watch the files out of the tree", outOfTree.valid());
#endif
    QVariantMap result = importAndWait(model, QUrl::fromLocalFile(primary).toString(), "chan.csv", "chan");
    expect("confined: the companions out of the CSV's tree stay required",
           result.value("error") == "companions" && requiredLabels(result) == confinedOut);
#if defined(__linux__)
    expect("confined: no file out of the tree is opened before it is chosen", outOfTree.opens() == 0);
#endif
    // An explicit choice outside the tree is the user's: taken as it is.
    QVariantMap chosen;
    for (const QString& key : result.value("required").toStringList()) {
        chosen.insert(key, outsideAbsolute);
    }
    result = importAndWait(model, QUrl::fromLocalFile(primary).toString(), "chan.csv", "chan", QString(), chosen);
    expect("confined: explicit choices outside are used", result.value("ok").toBool());
    const int stored = model.rowForPath(result.value("path").toString());

    // A target list's nested channel map: its companions stay in the target list's tree too.
    expect("nested fixtures",
           write_file(tmp.filePath("browse/x.csv"), "id,value\n01,ABCDEF0123\n")
               && write_file(folder + "/hk.csv", "id,value\n01,ABCDEF0123\n")
               && write_file(folder + "/nested.csv",
                             "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,../x.csv\n2,851025000,p25,hk.csv\n")
               && write_file(folder + "/targets.csv", "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                                      "one,p25-trunk,851012500,nested.csv,250,,\n"));
    result =
        importAndWait(model, QUrl::fromLocalFile(folder + "/targets.csv").toString(), "targets.csv", "trunkTargets");
    const QStringList nested = requiredLabels(result);
    expect("confined: a nested map's escape stays required, its neighbour is found",
           result.value("error") == "companions" && nested.size() == 1 && nested.value(0).endsWith("→ ../x.csv"));
    expect("contained target fixtures",
           write_file(folder + "/map2.csv", "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,hk.csv\n")
               && write_file(folder + "/targets2.csv", "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                                       "one,p25-trunk,851012500,map2.csv,250,,\n"));
    result =
        importAndWait(model, QUrl::fromLocalFile(folder + "/targets2.csv").toString(), "targets2.csv", "trunkTargets");
    expect("confined: a target list inside its tree imports", result.value("ok").toBool());
    const QString storedTargets = result.value("path").toString();
    const QString detachedTargets = tmp.filePath("detached-targets.csv");
    expect("detached target copy", QFile::copy(storedTargets, detachedTargets));
    host.documents.insert("content://detached-targets", detachedTargets);
    result = importAndWait(model, "content://detached-targets", "targets2.csv", "trunkTargets", storedTargets);
    expect("confined: a stored target revision's own companions are found", result.value("ok").toBool());

    // A stored revision's update from a document with no folder: only names inside the bundle's root are found.
    const QString document = tmp.filePath("update.csv");
    expect("update fixture", write_file(document, "channel,frequency,mode,keys_dec_csv\n1,851012500,p25,"
                                                      + outsideAbsolute.toUtf8() + "\n"));
    host.documents.insert("content://update", document);
    result = importAndWait(model, "content://update", "chan.csv", "chan", rowPath(model, stored));
    expect("confined: a stored revision's update naming a file outside its root asks for it",
           result.value("error") == "companions" && requiredLabels(result) == QStringList{outsideAbsolute});
    const QString detached = tmp.filePath("detached.csv");
    expect("detached copy", QFile::copy(rowPath(model, stored), detached));
    host.documents.insert("content://detached", detached);
    result = importAndWait(model, "content://detached", "chan.csv", "chan", rowPath(model, stored));
    expect("confined: a stored revision's own companions are found", result.value("ok").toBool());

    // Without the browser (the desktop) every file the CSV names is found, as before.
    host.browser = false;
    result = importAndWait(model, QUrl::fromLocalFile(primary).toString(), "chan.csv", "chan");
    expect("unconfined: every companion but the links is found",
           result.value("error") == "companions"
               && requiredLabels(result) == QStringList{QStringLiteral("inlink.csv"), QStringLiteral("link.csv")});
    result =
        importAndWait(model, QUrl::fromLocalFile(folder + "/targets.csv").toString(), "targets.csv", "trunkTargets");
    expect("unconfined: a nested map's companions are found", result.value("ok").toBool());
    result = importAndWait(model, "content://update", "chan.csv", "chan", rowPath(model, stored));
    expect("unconfined: a stored revision's update finds a file outside its root", result.value("ok").toBool());
    while (model.rowCount() > 0) {
        model.remove(0);
    }
}

/* Issue #1111: two distinct key files (synthetic values), the one a test expects to be copied and a decoy beside it. */
static const char kKeysRead[] = "keyid,value\n01,1111111111\n";
static const char kKeysDecoy[] = "keyid,value\n02,2222222222\n";
static const char kGroupList[] = "TG,Mode,Name\n101,D,Dispatch\n";

/* The bytes of the file the stored map @p stored names where @p marker ends (its operand runs to a space, comma, double
   quote or line end), read beside the map; empty when there is none. */
static QByteArray
companion_after(const QString& stored, const QByteArray& marker) {
    const QByteArray map = read_file(stored);
    const qsizetype at = map.indexOf(marker);
    if (at < 0) {
        return {};
    }
    const qsizetype begin = at + marker.size();
    qsizetype end = begin;
    while (end < map.size() && !QByteArray(" ,\"\r\n").contains(map.at(end))) {
        ++end;
    }
    return end == begin ? QByteArray()
                        : read_file(QFileInfo(stored).dir().filePath(QString::fromUtf8(map.mid(begin, end - begin))));
}

/* Whether this process may read @p path (root may, whatever the file's permissions say). */
static bool
opens(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly);
}

/* Whether @p result asked for exactly the companions labelled @p labels and imported nothing. */
static bool
asked_for(const QVariantMap& result, QStringList labels) {
    labels.sort();
    return !result.value("ok").toBool() && result.value("error") == "companions" && requiredLabels(result) == labels;
}

/* Whether @p result refused the document as a format error whose detail ends with @p reason. */
static bool
refused_with(const QVariantMap& result, const QString& reason) {
    return !result.value("ok").toBool() && result.value("error") == "format"
           && result.value("required").toStringList().isEmpty() && result.value("detail").toString().endsWith(reason);
}

/* Write @p text as @p name in @p dir and import it as a file of @p type. */
static QVariantMap
import_named(dsd_qt::ImportedFilesModel& model, const QString& dir, const QString& name, const QByteArray& text,
             const QString& type = QStringLiteral("chan")) {
    expect("write the imported file", write_private_file(QDir(dir).filePath(name), text));
    return importAndWait(model, QDir(dir).filePath(name), name, type);
}

static void
remove_imported(dsd_qt::ImportedFilesModel& model, const QVariantMap& result) {
    const int row = model.rowForPath(result.value("path").toString());
    if (row >= 0) {
        model.remove(row);
    }
}

/* A folder under @p root whose path is exactly @p length bytes long as the decoder reads it (platform_path(): a
   non-ASCII temporary folder counts in encoded bytes), in components of at most 255 bytes; empty when the host cannot
   make one that long. */
static QString
folder_of_length(const QString& root, qsizetype length) {
    QString folder = root;
    while (dsd_qt::platform_path(folder).size() < length) {
        const qsizetype left = length - dsd_qt::platform_path(folder).size() - 1;
        folder += QLatin1Char('/') + QString(left > 255 ? 200 : left, QLatin1Char('d'));
    }
    expect("the folder's length", dsd_qt::platform_path(folder).size() == length);
    return QDir().mkpath(folder) ? folder : QString();
}

/* A file name of @p length bytes ending in ".csv". */
static QString
name_of_length(qsizetype length) {
    return QString(length - 4, QLatin1Char('n')) + QStringLiteral(".csv");
}

static const char kMapHeader[] = "channel,frequency_hz,mode,options\n";
static const char kTargetHeader[] = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n";

/* Issue #1111: the decoder expands `$NAME` and a `~` component in a companion's name, and again in the path it joins
   from the map's folder, so the file it reads is certain only when neither holds one. Such a companion is asked for,
   never looked up; a plain name in a plain folder is still found. */
static void
test_companion_lookup_markers() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString dir = source.path();
    const QByteArray header(kMapHeader);

    // A name whose variable holds another: the decoder reads name.csv, never the literal file a single pass names.
    QVariantMap result;
    {
        const SessionEnv fileVariable("T1111_FILE", "$T1111_NAME.csv");
        const SessionEnv nameVariable("T1111_NAME", "name");
        expect("set the variables", fileVariable.set() && nameVariable.set());
        expect("write the two files", write_private_file(source.filePath("name.csv"), kKeysRead)
                                          && write_private_file(source.filePath("$T1111_NAME.csv"), kKeysDecoy));
        result = import_named(model, dir, "nested.csv", header + "1,464125000,dmr,-K $T1111_FILE\n");
        expect("a name holding $ is asked for", asked_for(result, {"$T1111_FILE"}));
        expect("write the nested fixtures",
               write_private_file(source.filePath("vmap.csv"), "channel,frequency,mode,options\n"
                                                               "1,851012500,p25,-K $T1111_FILE\n"));
        result = import_named(model, dir, "vtargets.csv",
                              QByteArray(kTargetHeader) + "one,p25-trunk,851012500,vmap.csv,250,,\n", "trunkTargets");
        expect("a nested map's name holding $ is asked for", asked_for(result, {"vmap.csv → $T1111_FILE"}));
    }

    // A plain non-ASCII name is found, copied byte for byte (one rule on every platform: UTF-8 in and out). Cyrillic
    // letters that no Unicode normalization changes, so the name is the same bytes on every file system.
    const QString plainName = QStringLiteral("\u043a\u043b\u044e\u0447.csv");
    expect("write the non-ASCII file", write_private_file(source.filePath(plainName), kKeysRead));
    result = import_named(model, dir, "plain.csv", header + "1,464125000,dmr,-K " + plainName.toUtf8() + "\n");
    expect("a plain non-ASCII name is found",
           result.value("ok").toBool() && companion_after(result.value("path").toString(), "-K ") == kKeysRead);
    remove_imported(model, result);
#ifdef Q_OS_DARWIN
    // macOS names files in decomposed form: a composed name the map writes is not the bytes the copy would read, so it
    // is asked for.
    const QString composed = QStringLiteral("caf\u00e9.csv");
    expect("write the composed file", write_private_file(source.filePath(composed), kKeysRead));
    result = import_named(model, dir, "composed.csv", header + "1,464125000,dmr,-K " + composed.toUtf8() + "\n");
    expect("a composed name on macOS is asked for", asked_for(result, {composed}));
#endif

    // A map in a folder whose path the decoder's second expansion reads: every companion is asked for.
    QStringList markedFolders = {QStringLiteral("$T1111_DIR"), QStringLiteral("~"), QStringLiteral("a/~/b")};
#ifndef _WIN32 // a backslash separates folders there
    markedFolders << QStringLiteral("x\\~") << QStringLiteral("x\\~\\y");
#endif
    for (const QString& folder : markedFolders) {
        const QString at = source.filePath(folder);
        expect("the marked folder", QDir().mkpath(at) && write_private_file(at + "/keys.csv", kKeysRead));
        result = import_named(model, at, "map.csv", header + "1,464125000,dmr,-K keys.csv\n");
        expect(qPrintable("a map in the folder " + folder + " asks for its companion"),
               asked_for(result, {"keys.csv"}));
    }

    // A name with a `~` component: asked for, even where ~ is the folder that holds it.
    QTemporaryDir home;
    {
        const SessionEnv homeVariable("HOME", home.path().toUtf8().constData());
        expect("the home folder",
               home.isValid() && write_private_file(home.filePath("keys.csv"), kKeysRead) && homeVariable.set());
        expect("a literal ~ folder",
               QDir(dir).mkpath("sub/~") && write_private_file(source.filePath("sub/~/k.csv"), kKeysRead));
        result = import_named(model, dir, "home.csv",
                              header + "1,464125000,dmr,-K ~/keys.csv\n2,464100000,dmr,-K sub/~/k.csv\n");
        expect("names with a ~ component are asked for", asked_for(result, {"sub/~/k.csv", "~/keys.csv"}));
    }
    {
        // With a relative home "h" the decoder reads sub/~/k.csv as sub/h/k.csv, which is there: still asked for.
        const SessionEnv homeVariable("HOME", "h");
        expect("the file the interior ~ names", homeVariable.set() && QDir(dir).mkpath("sub/h")
                                                    && write_private_file(source.filePath("sub/h/k.csv"), kKeysRead));
        result = import_named(model, dir, "inner.csv", header + "1,464125000,dmr,-K sub/~/k.csv\n");
        expect("an interior ~ component is asked for", asked_for(result, {"sub/~/k.csv"}));
    }

    // A ~ inside a component is no home folder: short names stay automatic.
    const QString shortName = source.filePath("RUNNER~1");
    expect("a short-name folder", QDir().mkpath(shortName) && write_private_file(shortName + "/keys~1.csv", kKeysRead));
    result = import_named(model, shortName, "map.csv", header + "1,464125000,dmr,-K keys~1.csv\n");
    expect("short names are found",
           result.value("ok").toBool() && companion_after(result.value("path").toString(), "-K ") == kKeysRead);
    remove_imported(model, result);

    // A path the copy would read back as another (Qt reads "///tmp/k.csv" as no local file): asked for.
    const QString keys = source.filePath("keys.csv");
    expect("write keys.csv", write_private_file(keys, kKeysRead));
    const QString slashes = "//" + keys;
    // Quoted, so a temporary folder with a space in its name is one operand too.
    result = import_named(model, dir, "slashes.csv", header + "1,464125000,dmr,-K \"" + slashes.toUtf8() + "\"\n");
    expect("a path the copy reads back as another is asked for", asked_for(result, {slashes}));

    // A key cell is the loader's text, quotes and all: "keys.csv" names a file with quotes in its name.
    result = import_named(model, dir, "quoted.csv",
                          "channel,frequency_hz,mode,keys_hex_csv\n1,464125000,dmr,\"keys.csv\"\n");
    expect("a quoted key cell names the quoted file", asked_for(result, {"\"keys.csv\""}));
    remove_imported(model, result);
}

/* Issue #1111: a companion path longer than the decoder's field takes is asked for: 1023 bytes for -G, and for a
   target row's own files. */
/* The field sizes the lookup holds a target list's own files and a channel map's -G and -K to, as the inspector reports
   them: checked on short paths, so on every host, whatever paths its file system takes. */
static void
check_companion_field_sizes(const QString& dir) {
    char error[256] = {};
    QList<size_t> sizes;
    const dsd_app_scan_csv_callbacks callbacks{nullptr,
                                               [](const dsd_app_scan_csv_reference* ref, void* context) {
                                                   static_cast<QList<size_t>*>(context)->append(ref->path_capacity);
                                               },
                                               &sizes, nullptr};
    expect("write the short documents",
           write_private_file(QDir(dir).filePath("short-targets.csv"),
                              QByteArray(kTargetHeader) + "one,p25-trunk,851012500,m.csv,250,,\n")
               && write_private_file(QDir(dir).filePath("short-map.csv"),
                                     QByteArray(kMapHeader) + "1,464125000,dmr,-G g.csv -K k.csv\n"));
    expect("inspect the short target list",
           dsd_app_scan_csv_inspect(dsd_qt::platform_path(QDir(dir).filePath("short-targets.csv")).constData(), nullptr,
                                    0, &callbacks, error, sizeof error)
               == 0);
    expect("inspect the short map",
           dsd_app_scan_csv_inspect(dsd_qt::platform_path(QDir(dir).filePath("short-map.csv")).constData(), nullptr, 1,
                                    &callbacks, error, sizeof error)
               == 0);
    expect("a target's chan_csv and a map's -G fit 1023 bytes, a map's -K 2047",
           sizes == QList<size_t>{1024U, 1024U, 2048U});
}

/* Issue #1111: a companion path longer than the decoder's field takes is asked for: 1023 bytes for -G, and for a
   target row's own files. A host whose paths stop short of 1024 bytes (macOS) or far shorter (Windows without long
   paths) skips the cases it cannot make on disk; the field sizes are checked on short paths everywhere. */
static void
test_companion_lookup_limits() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    check_companion_field_sizes(source.path());
    const QString deep = folder_of_length(source.path(), 990);
    const QString fits = name_of_length(1023 - 991);
    const QString over = name_of_length(1024 - 991);
    const bool fitsMade = !deep.isEmpty() && write_private_file(deep + '/' + fits, kGroupList);
    const bool overMade = fitsMade && write_private_file(deep + '/' + over, kGroupList);
    if (fitsMade) {
        auto result =
            import_named(model, deep, "g.csv", QByteArray(kMapHeader) + "1,464125000,dmr,-G " + fits.toUtf8() + "\n");
        expect("a -G path of 1023 bytes is found", result.value("ok").toBool());
        remove_imported(model, result);
    }
    if (overMade) {
        const auto result =
            import_named(model, deep, "g.csv", QByteArray(kMapHeader) + "1,464125000,dmr,-G " + over.toUtf8() + "\n");
        expect("a -G path of 1024 bytes is asked for", asked_for(result, {over}));
    }

    const QByteArray plainMap = "channel,frequency,mode\n1,851012500,p25\n";
    if (fitsMade) {
        expect("write the 1023-byte map", write_private_file(deep + '/' + fits, plainMap));
        const auto result = import_named(
            model, deep, "t.csv", QByteArray(kTargetHeader) + "one,p25-trunk,851012500," + fits.toUtf8() + ",250,,\n",
            "trunkTargets");
        expect("a target's chan_csv of 1023 bytes is found", result.value("ok").toBool());
        remove_imported(model, result);
    }
    if (overMade) {
        expect("write the 1024-byte map", write_private_file(deep + '/' + over, plainMap));
        const auto result = import_named(
            model, deep, "t.csv", QByteArray(kTargetHeader) + "one,p25-trunk,851012500," + over.toUtf8() + ",250,,\n",
            "trunkTargets");
        expect("a target's chan_csv of 1024 bytes is asked for", asked_for(result, {over}));
    }
}

/* Issue #1111: the decoder never opens a link at a companion's own name, so the import does not look one up: it asks,
   and never falls back to a same-named file of the bundle it replaces. */
static void
test_companion_links() {
    QTemporaryDir source;
    QTemporaryDir elsewhere;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString dir = source.path();
    const QByteArray header(kMapHeader);
    expect("link fixtures", write_private_file(source.filePath("real.csv"), kKeysRead)
                                && dsd_test_qt_symlink(source.filePath("real.csv"), source.filePath("link.csv")));
    auto result = import_named(model, dir, "linked.csv", header + "1,464125000,dmr,-K link.csv\n");
    expect("a link is asked for", asked_for(result, {"link.csv"}));

    // Replacing a stored map: a link beside the new map is asked for, never the stored bundle's own keys.csv.
    expect("write keys.csv", write_private_file(source.filePath("keys.csv"), kKeysRead));
    result = import_named(model, dir, "stored.csv", header + "1,464125000,dmr,-K keys.csv\n");
    const int row = model.rowForPath(result.value("path").toString());
    expect("the stored map", result.value("ok").toBool() && row >= 0);
    const QString root = row >= 0 ? model.get(row).value("bundleRoot").toString() : QString();
    expect("a same-named file in the stored bundle",
           !root.isEmpty() && write_private_file(root + "/keys.csv", kKeysDecoy));
    QTemporaryDir update;
    expect("the update's link",
           write_private_file(elsewhere.filePath("other.csv"), kKeysRead)
               && dsd_test_qt_symlink(elsewhere.filePath("other.csv"), update.filePath("keys.csv"))
               && write_private_file(update.filePath("stored.csv"), header + "1,464125000,dmr,-K keys.csv\n"));
    result = importAndWait(model, update.filePath("stored.csv"), "stored.csv", "chan", rowPath(model, row));
    expect("a refused link never falls back to the stored bundle's file", asked_for(result, {"keys.csv"}));
    // The same link once its target is gone: a dangling link is still there, never absent, so still asked for.
    expect("remove the link's target", QFile::remove(elsewhere.filePath("other.csv")));
    result = importAndWait(model, update.filePath("stored.csv"), "stored.csv", "chan", rowPath(model, row));
    expect("a dangling link never falls back to the stored bundle's file", asked_for(result, {"keys.csv"}));

    // A regular file the decoder's opener cannot read (no read permission): asked for, never a failed copy, and never
    // the stored bundle's own keys.csv. Root reads any file, so this runs only as another user.
    QTemporaryDir locked;
    const QString lockedKeys = locked.filePath("keys.csv");
    expect("a companion to lock", write_private_file(lockedKeys, kKeysRead));
    DsdTestDeniedAccess keysLock(lockedKeys, DsdTestDeniedAccess::Access::Read);
    expect("an unreadable companion", keysLock.applied());
    if (!opens(lockedKeys)) {
        expect("the map that names it",
               write_private_file(locked.filePath("stored.csv"), header + "1,464125000,dmr,-K keys.csv\n"));
        result = importAndWait(model, locked.filePath("stored.csv"), "stored.csv", "chan", rowPath(model, row));
        expect("an unreadable companion is asked for, never the stored bundle's file", asked_for(result, {"keys.csv"}));
    }
    keysLock.restore();
    if (row >= 0) {
        model.remove(row);
    }

    // A detached copy of a stored target list whose revision file is a link: asked for, never the stored revision.
    expect("target fixtures",
           write_private_file(source.filePath("map.csv"), "channel,frequency,mode\n1,851012500,p25\n"));
    result = import_named(model, dir, "targets.csv",
                          QByteArray(kTargetHeader) + "one,p25-trunk,851012500,map.csv,250,,\n", "trunkTargets");
    const QString stored = result.value("path").toString();
    const int targetRow = model.rowForPath(stored);
    expect("the stored target list", result.value("ok").toBool() && targetRow >= 0);
    const QString revisionFile = QFileInfo(stored).dir().relativeFilePath(stored_target_channel(stored));
    QTemporaryDir detached;
    expect("a detached copy whose revision file is a link",
           QFile::copy(stored, detached.filePath("targets.csv"))
               && QDir(detached.path()).mkpath(QFileInfo(revisionFile).path())
               && dsd_test_qt_symlink(stored_target_channel(stored), detached.filePath(revisionFile)));
    result = importAndWait(model, detached.filePath("targets.csv"), "targets.csv", "trunkTargets", stored);
    expect("a linked revision file is asked for", asked_for(result, {revisionFile}));
    if (targetRow >= 0) {
        model.remove(targetRow);
    }
}

/* Issue #1111: an options or key-file cell that is not UTF-8 refuses the map (the app holds those names as text); a
   map's other bytes, its line ends and the white space around a rewritten name stay exactly as written; a key cell on
   a row the loader skips is not asked for. */
#if defined(__linux__)
/* Issue #1111: a nested map that names the same companion on many rows is looked up once, not once a row: the file is
   opened once by the lookup and once by its copy, and every row still names the copy. */
static void
test_companion_lookup_once_per_name() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString dir = source.path();
    QByteArray map = "channel,frequency,mode,options\n";
    for (int i = 0; i < 1000; ++i) {
        map += QByteArray::number(i + 1) + ',' + QByteArray::number(851012500 + i * 12500) + ",p25,-G groups.csv\n";
    }
    expect("write the repeating map and its group list",
           write_private_file(source.filePath("rmap.csv"), map)
               && write_private_file(source.filePath("groups.csv"), kGroupList));
    OpenWatch groups({source.filePath("groups.csv")});
    expect("watch the group list", groups.valid());
    dsd_qt::csv_bundle_test_reset_held_references();
    const auto result =
        import_named(model, dir, "rtargets.csv", QByteArray(kTargetHeader) + "one,p25-trunk,851012500,rmap.csv,250,,\n",
                     "trunkTargets");
    const int opens = groups.opens();
    if (opens != 2) {
        DSD_FPRINTF(stderr, "group list opened %d times\n", opens);
    }
    expect("a name repeated on every row is looked up once", result.value("ok").toBool() && opens == 2);
    expect("a name repeated on every row is held once", dsd_qt::csv_bundle_test_peak_document_references() == 1);
    const QString storedMap = stored_target_channel(result.value("path").toString());
    const QByteArray stored = read_file(storedMap);
    expect("every row names the copy", stored.count("-G ") == 1000 && !stored.contains("groups.csv")
                                           && companion_after(storedMap, "-G ") == kGroupList);
    remove_imported(model, result);

    // The same map imported on its own: its companions are looked up once each too.
    const auto standalone = importAndWait(model, source.filePath("rmap.csv"), "rmap.csv", "chan");
    expect("a standalone map's repeated name is looked up once",
           standalone.value("ok").toBool() && groups.opens() == 2);
    remove_imported(model, standalone);
}

/* Issue #1111: two channel maps of a target list that each name groups.csv beside them: one opener probe of the file
   and one copy, though each map keeps its own requirement. */
static void
test_companion_probe_once_per_path() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    expect("write the sibling maps",
           write_private_file(source.filePath("groups.csv"), kGroupList)
               && write_private_file(source.filePath("m1.csv"), "channel,frequency,mode,options\n"
                                                                "1,851012500,p25,-G groups.csv\n")
               && write_private_file(source.filePath("m2.csv"), "channel,frequency,mode,options\n"
                                                                "1,852012500,p25,-G groups.csv\n"));
    OpenWatch groups({source.filePath("groups.csv")});
    expect("watch the group list", groups.valid());
    const auto result = import_named(model, source.path(), "siblings.csv",
                                     QByteArray(kTargetHeader) + "one,p25-trunk,851012500,m1.csv,250,,\n"
                                         + "two,p25-trunk,852012500,m2.csv,250,,\n",
                                     "trunkTargets");
    const int opens = groups.opens();
    if (opens != 2) {
        DSD_FPRINTF(stderr, "group list opened %d times\n", opens);
    }
    expect("sibling maps probe their shared file once", result.value("ok").toBool() && opens == 2);
    remove_imported(model, result);
}
#endif

/* Issue #1111: one channel map named by three targets (once by its full path, which joins to the same reference), whose
   key file is a link and so asked for: the map is read and copied once, and the import asks for the key file, never
   running out of its copy budget by fetching the map again for each target. */
static void
test_awaiting_document_fetched_once() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const bool linked = write_private_file(source.filePath("real.csv"), "keyid,value\n1,12345\n")
                        && dsd_test_qt_symlink(source.filePath("real.csv"), source.filePath("keys.csv"));
    expect("write the shared map",
           linked
               && write_private_file(source.filePath("map.csv"), "channel,frequency,mode,keys_dec_csv\n"
                                                                 "1,851012500,p25,keys.csv\n"));
    const auto result = import_named(model, source.path(), "three.csv",
                                     QByteArray(kTargetHeader) + "one,p25-trunk,851012500,map.csv,250,,\n"
                                         + "two,p25-trunk,852012500," + source.filePath("map.csv").toUtf8() + ",250,,\n"
                                         + "three,p25-trunk,853012500,map.csv,250,,\n",
                                     "trunkTargets");
    qsizetype copies = 0;
    {
        const std::lock_guard<std::mutex> guard(host.shared->lock);
        copies = std::count_if(host.shared->references.cbegin(), host.shared->references.cend(),
                               [](const QString& reference) { return reference.endsWith(QLatin1String("/map.csv")); });
    }
    expect("the shared map's key file is asked for", asked_for(result, {"map.csv → keys.csv"}));
    expect("the shared map is copied once", copies == 1);
}

/* Issue #1111: two targets that share a decimal key file, and a hex key file picked for it from the library: the pick is
   refused with its explanation, however many rows name the file. */
/* Decision 2 (issue #1111): a nested map is its exact spelling. Through m.csv its -G name joins to 1023 bytes and is
   found; through ./m.csv the same name joins to 1025 bytes, over the decoder's field, and is asked for, whichever row
   comes first. */
static void
test_map_spellings_judged_on_their_own() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString deep = folder_of_length(source.path(), 990);
    const QString group = name_of_length(1023 - 991);
    if (deep.isEmpty() || !write_private_file(deep + '/' + group, kGroupList)) {
        return; // a host whose paths stop short of 1023 bytes; the field sizes are checked on short paths elsewhere
    }
    expect("write the map", write_private_file(deep + "/m.csv", "channel,frequency,mode,options\n1,851012500,p25,-G "
                                                                    + group.toUtf8() + "\n"));
    const QByteArray plain = "one,p25-trunk,851012500,m.csv,250,,\n";
    const QByteArray dotted = "two,p25-trunk,852012500,./m.csv,250,,\n";
    for (const QByteArray& rows : {plain + dotted, dotted + plain}) {
        const auto result = import_named(model, deep, "t.csv", QByteArray(kTargetHeader) + rows, "trunkTargets");
        expect("each spelling of a map is judged on its own", asked_for(result, {"./m.csv → " + group}));
    }
}

#if defined(__linux__)
/* Decision 2 (issue #1111): two folders whose native names differ (a raw 0xE9 and U+FFFD), reached through ASCII links,
   each hold their own m.csv: each target gets its own map, though Qt's text would read both real paths as one. */
static void
test_alias_folders_keep_their_own_maps() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QByteArray root = QFile::encodeName(source.path());
    const QByteArray rawDir = root + "/d\xE9";
    const QString textDir = source.filePath(QStringLiteral("d") + QChar(0xFFFD));
    const QByteArray rawMap = "channel,frequency,mode\n1,851012500,p25\n";
    const QByteArray textMap = "channel,frequency,mode\n1,851025000,p25\n";
    FILE* fp = nullptr;
    const bool made = dsd_mkdir(rawDir.constData(), 0700) == 0
                      && (fp = dsd_fopen_private((rawDir + "/m.csv").constData(), "wb")) != nullptr;
    bool wrote = made && fputs(rawMap.constData(), fp) >= 0;
    if (fp != nullptr) {
        (void)fclose(fp);
    }
    FILE* key = wrote ? dsd_fopen_private((rawDir + "/k.csv").constData(), "wb") : nullptr;
    wrote = key != nullptr && fputs(kKeysRead, key) >= 0;
    if (key != nullptr) {
        (void)fclose(key);
    }
    expect("the two folders and their links", wrote && QDir().mkpath(textDir)
                                                  && write_private_file(textDir + "/m.csv", textMap)
                                                  && write_private_file(textDir + "/k.csv", kKeysDecoy)
                                                  && symlink(rawDir.constData(), (root + "/a1").constData()) == 0
                                                  && dsd_test_qt_symlink(textDir, source.filePath("a2")));
    const auto result = import_named(model, source.path(), "aliases.csv",
                                     QByteArray(kTargetHeader) + "one,p25-trunk,851012500,a1/m.csv,250,,\n"
                                         + "two,p25-trunk,852012500,a2/m.csv,250,,\n",
                                     "trunkTargets");
    dsd_trunk_scan_target_list parsed{};
    char error[512] = {};
    const QString stored = result.value("path").toString();
    const bool loaded =
        result.value("ok").toBool()
        && dsd_trunk_scan_load_targets_csv(stored.toUtf8().constData(), nullptr, &parsed, error, sizeof error) == 0
        && parsed.count == 2;
    expect("each target gets its own map", loaded && read_file(QString::fromUtf8(parsed.targets[0].chan_csv)) == rawMap
                                               && read_file(QString::fromUtf8(parsed.targets[1].chan_csv)) == textMap);
    dsd_trunk_scan_target_list_reset(&parsed);
    remove_imported(model, result);

    // The same for key files: each target gets its own.
    const auto keys = import_named(model, source.path(), "alias-keys.csv",
                                   "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv\n"
                                   "one,dmr-conventional,461000000,,1500,1200,,a1/k.csv\n"
                                   "two,dmr-conventional,461100000,,1500,1200,,a2/k.csv\n",
                                   "trunkTargets");
    dsd_trunk_scan_target_list keyed{};
    const bool keyedLoaded = keys.value("ok").toBool()
                             && dsd_trunk_scan_load_targets_csv(keys.value("path").toString().toUtf8().constData(),
                                                                nullptr, &keyed, error, sizeof error)
                                    == 0
                             && keyed.count == 2;
    expect("each target gets its own key file",
           keyedLoaded && read_file(QString::fromUtf8(keyed.targets[0].keys_hex_csv)) == kKeysRead
               && read_file(QString::fromUtf8(keyed.targets[1].keys_hex_csv)) == kKeysDecoy);
    dsd_trunk_scan_target_list_reset(&keyed);
    remove_imported(model, keys);
    // QTemporaryDir cannot remove a name Qt's text cannot hold: the folder would be left behind.
    expect("remove the raw-named folder", dsd_remove_file((rawDir + "/m.csv").constData()) == 0
                                              && dsd_remove_file((rawDir + "/k.csv").constData()) == 0
                                              && rmdir(rawDir.constData()) == 0);
}

/* Issue #1111: a standalone map naming keys.csv once as -k and once as -K: one opener probe of the file, and one copy
   for each role. */
static void
test_standalone_roles_probe_once() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    expect("write the key file", write_private_file(source.filePath("keys.csv"), "keyid,value\n01,12345\n"));
    OpenWatch keys({source.filePath("keys.csv")});
    expect("watch the key file", keys.valid());
    const auto result =
        import_named(model, source.path(), "roles.csv",
                     QByteArray(kMapHeader) + "1,464125000,dmr,-k keys.csv\n" + "2,464100000,dmr,-K keys.csv\n");
    const int opens = keys.opens();
    if (opens != 3) {
        DSD_FPRINTF(stderr, "key file opened %d times\n", opens);
    }
    expect("two roles probe one file once", result.value("ok").toBool() && opens == 3);
    remove_imported(model, result);
}
#endif

/* Issue #1111: when the options-cell visitor fails (its memory running out) on a cell it read before, at any later pass
   (the companions, the rewrite's count or its writing), the import stops as this device's failure: no map is stored
   with a name left unrewritten or larger than its count. */
static void
test_failed_cell_read_stops_the_import() {
    QTemporaryDir source;
    QTemporaryDir elsewhere;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString group = elsewhere.filePath("g.csv");
    expect("write the group list", write_private_file(group, kGroupList));
    // A spreadsheet-quoted cell, its operand quoted inside it (doubled), so a folder with a space is one operand.
    const QByteArray map = QByteArray(kMapHeader) + "1,464125000,dmr,\"-G \"\"" + group.toUtf8() + "\"\"\"\n";
    for (int call = 1; call <= 3; ++call) {
        const int before = model.count();
        dsd_qt::csv_bundle_test_fail_options_visit(call);
        const auto result = import_named(model, source.path(), "fail.csv", map);
        dsd_qt::csv_bundle_test_fail_options_visit(-1);
        expect(qPrintable(QStringLiteral("a visitor failure at pass %1 stops the import").arg(call)),
               !result.value("ok").toBool() && result.value("error") == "local" && model.count() == before);
    }
    const auto result = import_named(model, source.path(), "fail.csv", map);
    expect("the same map imports once the visitor reads it",
           result.value("ok").toBool() && companion_after(result.value("path").toString(), "-G ") == kGroupList);
    remove_imported(model, result);
}

/* Issue #1111: an unreadable regular file a standalone map names as -k and as -K: the decoder opener probes it once,
   and each role is asked for. Root reads any file, so this runs only as another user. */
static void
test_refused_probe_made_once() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString locked = source.filePath("locked.csv");
    expect("an unreadable key file", write_private_file(locked, "keyid,value\n01,12345\n"));
    DsdTestDeniedAccess lock(locked, DsdTestDeniedAccess::Access::Read);
    expect("the key file is made unreadable", lock.applied());
    if (opens(locked)) {
        return;
    }
    dsd_qt::csv_bundle_test_reset_held_references();
    const auto result =
        import_named(model, source.path(), "locked-roles.csv",
                     QByteArray(kMapHeader) + "1,464125000,dmr,-k locked.csv\n" + "2,464100000,dmr,-K locked.csv\n");
    expect("each role of an unreadable file is asked for", asked_for(result, {"locked.csv", "locked.csv"}));
    expect("an unreadable file is probed once", dsd_qt::csv_bundle_test_opener_probes() == 1);
}

static void
test_wrong_kind_pick_on_repeated_reference() {
    QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).removeRecursively();
    TestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    expect("write the hex key file", write_private_file(source.filePath("other.csv"), "id,value\n1,12345\n"));
    const auto hex =
        importAndWait(model, QUrl::fromLocalFile(source.filePath("other.csv")).toString(), "other.csv", "keysHex");
    expect("write the targets",
           write_private_file(source.filePath("targets.csv"),
                              "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_dec_csv\n"
                              "a,dmr-conventional,461000000,,1500,1200,,dk.csv\n"
                              "b,dmr-conventional,461100000,,1500,1200,,dk.csv\n"));
    const auto pending = importAndWait(model, source.filePath("targets.csv"), "targets.csv", "trunkTargets");
    const QString slot = pending.value("required").toStringList().value(0);
    expect("the shared key file is asked for once", pending.value("required").toStringList().size() == 1);
    const auto rejected = importAndWait(model, source.filePath("targets.csv"), "targets.csv", "trunkTargets", QString(),
                                        {{slot, hex.value("path")}});
    expect("a wrong-kind pick for a repeated reference is explained",
           rejected.value("required").toStringList() == QStringList{slot}
               && rejected.value("requiredDetails")
                      .toMap()
                      .value(slot)
                      .toMap()
                      .value("warning")
                      .toString()
                      .contains("other.csv is a hex key file; this bundle expects decimal keys"));
}

static void
test_companion_cells_and_bytes() {
    QTemporaryDir source;
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const QString dir = source.path();
    const QByteArray header(kMapHeader);
    expect("write keys.csv", write_private_file(source.filePath("keys.csv"), kKeysRead));

    auto result = import_named(model, dir, "dcc.csv", header + "1,464125000,dmr,--dcc-name 7=\xE9 \"-K\" keys.csv\n");
    expect("an options cell that is not UTF-8 refuses the map",
           refused_with(result, QStringLiteral("row 2: options: the cell is not UTF-8 text")));

    result = import_named(model, dir, "name.csv",
                          "channel,frequency_hz,name,mode,options\n1,464125000,Caf\xE9,dmr,-K keys.csv\n");
    expect("another column's bytes stay as written",
           result.value("ok").toBool()
               && read_file(result.value("path").toString()).contains("\n1,464125000,Caf\xE9,dmr,-K "));
    remove_imported(model, result);

    result = import_named(model, dir, "crlf.csv",
                          "channel,frequency_hz,mode,keys_hex_csv\r\n1,464125000,dmr,  keys.csv  \r\n"
                          "2,464100000,dmr,keys.csv\r\n");
    const QByteArray crlf = read_file(result.value("path").toString());
    const QRegularExpression padded(
        QStringLiteral("^channel,frequency_hz,mode,keys_hex_csv\r\n1,464125000,dmr,  "
                       "[0-9a-f-]{36}/0\\.csv  \r\n2,464100000,dmr,[0-9a-f-]{36}/0\\.csv\r\n$"));
    expect("a rewrite keeps the white space around the name and the CRLF",
           result.value("ok").toBool() && padded.match(QString::fromUtf8(crlf)).hasMatch());
    remove_imported(model, result);

    result = import_named(model, dir, "slotless.csv",
                          "channel,frequency_hz,mode,keys_hex_csv\n1,464125000,dmr,keys.csv\n"
                          "-1,464100000,dmr,missing.csv\n");
    expect("a key cell the loader skips is not asked for",
           result.value("ok").toBool()
               && read_file(result.value("path").toString()).endsWith("\n-1,464100000,dmr,missing.csv\n"));
    remove_imported(model, result);
    result = import_named(model, dir, "slotopt.csv", header + "1,464125000,dmr,\n-1,464100000,dmr,-K keys.csv\n");
    expect("an options cell on a row with no slot is still read",
           result.value("ok").toBool() && companion_after(result.value("path").toString(), "-K ") == kKeysRead);
    remove_imported(model, result);

    // A map nested in a target list is judged by the same reader: its refused cell is named as the loader says it.
    expect("write the refused nested map",
           write_private_file(source.filePath("refmap.csv"), "channel,frequency,mode,options\n"
                                                             "1,851012500,p25,-K keys.csv --key-profile-ref=-x\n"));
    result = import_named(model, dir, "refnested.csv",
                          QByteArray(kTargetHeader) + "one,p25-trunk,851012500,refmap.csv,250,,\n", "trunkTargets");
    expect(
        "a nested map's refused cell is named as the loader says it",
        refused_with(result, QStringLiteral("Channel map file 'refmap.csv' row 2: --key-profile-ref: expects 1 to 63 "
                                            "letters, digits, '_' or '-', not starting with '-'")));

    // A map naming the same two files on 30,000 rows asks for those two, holding one row's references at a time (the
    // counter proves the bound; a larger map only makes the run slower under sanitizers).
    QByteArray repeated = "channel,frequency_hz,keys_hex_csv,keys_dec_csv\n";
    for (int i = 0; i < 30000; ++i) {
        repeated += "1,461000000,a,b\n";
    }
    dsd_qt::csv_bundle_test_reset_held_references();
    result = import_named(model, dir, "repeated.csv", repeated);
    expect("a map repeating two names asks for the two", asked_for(result, {"a", "b"}));
    expect("the import holds one row's references at a time", dsd_qt::csv_bundle_test_peak_held_references() == 2);

    // A row with no slot but an options cell merges its key cell into the options: the loader opens that file.
    result = import_named(model, dir, "slotkey.csv",
                          "channel,frequency_hz,mode,keys_hex_csv,options\n1,464125000,dmr,,\n"
                          "-1,464100000,dmr,keys.csv,-F\n");
    expect("a key cell beside options on a row with no slot is read",
           result.value("ok").toBool()
               && companion_after(result.value("path").toString(), "\n-1,464100000,dmr,") == kKeysRead);
    remove_imported(model, result);

    // The backup notice reads the same cells: a slotless row's key cell names nothing, its options cell does.
    expect("a slotless key cell names no companion",
           dsd_qt::csv_companion_references("channel,frequency_hz,mode,keys_hex_csv\n-1,464100000,dmr,/k/abs.csv\n")
               .isEmpty());
    expect("a slotless options cell names its companion",
           dsd_qt::csv_companion_references(QString::fromUtf8(header) + "-1,464100000,dmr,-K /k/abs.csv\n")
               == QStringList{QStringLiteral("/k/abs.csv")});

    // A target row with options takes no key file from a key cell of white space: nothing is asked for.
    result = import_named(model, dir, "blank.csv",
                          "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options,keys_hex_csv\n"
                          "conv,dmr-conventional,461000000,,1500,1200,,-F,\"   \"\n",
                          "trunkTargets");
    expect("a blank key cell beside options asks for nothing", result.value("ok").toBool());
    remove_imported(model, result);

    // A nested map whose copy cannot be read stops the import as this device's failure, before its cells or references
    // are read (as a standalone map's does). Root reads any file, so this runs only as another user.
    const QString probe = source.filePath("probe.csv");
    expect("write the read probe", write_private_file(probe, "x\n"));
    DsdTestDeniedAccess probeLock(probe, DsdTestDeniedAccess::Access::Read);
    const bool denied = probeLock.applied() && !opens(probe);
    probeLock.restore();
    if (denied) {
        expect(
            "write the unreadable nested map",
            write_private_file(source.filePath("unreadmap.csv"),
                               "channel,frequency,mode,options\n1,851012500,p25,-K missing.csv --dcc-name 7=\xE9\n"));
        {
            const std::lock_guard<std::mutex> guard(host.shared->lock);
            host.shared->unreadableCopy = QStringLiteral("/unreadmap.csv");
        }
        result =
            import_named(model, dir, "unread.csv",
                         QByteArray(kTargetHeader) + "one,p25-trunk,851012500,unreadmap.csv,250,,\n", "trunkTargets");
        expect("a nested map whose copy cannot be read is a local failure",
               !result.value("ok").toBool() && result.value("error") == "local"
                   && result.value("required").toStringList().isEmpty());
        const std::lock_guard<std::mutex> guard(host.shared->lock);
        host.shared->unreadableCopy.clear();
        host.shared->unreadableLock.reset();
    }

#if defined(__linux__)
    // File names that are not UTF-8 (a raw 0xE9), each with a decoy whose name holds U+FFFD beside it.
    const QByteArray raw = QFile::encodeName(dir) + "/k\xE9.csv";
    FILE* fp = dsd_fopen_private(raw.constData(), "wb");
    expect("write the raw-named file", fp != nullptr && fputs(kKeysRead, fp) >= 0);
    if (fp != nullptr) {
        (void)fclose(fp);
    }
    expect("write the decoys",
           write_private_file(source.filePath(QStringLiteral("k") + QChar(0xFFFD) + QStringLiteral(".csv")), kKeysDecoy)
               && write_private_file(source.filePath(QStringLiteral("m") + QChar(0xFFFD) + QStringLiteral(".csv")),
                                     "channel,frequency,mode\n1,851012500,p25\n"));
    result =
        import_named(model, dir, "rawkey.csv", "channel,frequency_hz,mode,keys_hex_csv\n1,464125000,dmr,k\xE9.csv\n");
    expect("a key cell that is not UTF-8 refuses the map",
           refused_with(result, QStringLiteral("row 2: keys_hex_csv: the file name is not UTF-8 text")));
    expect("write the nested map",
           write_private_file(source.filePath("rawmap.csv"),
                              "channel,frequency,mode,options\n1,851012500,p25,-K k\xE9.csv\n"));
    result = import_named(model, dir, "rawnested.csv",
                          QByteArray(kTargetHeader) + "one,p25-trunk,851012500,rawmap.csv,250,,\n", "trunkTargets");
    expect("a nested map's name that is not UTF-8 refuses the list",
           refused_with(result,
                        QStringLiteral("Channel map file 'rawmap.csv' row 2: -K: the file name is not UTF-8 text")));
    result = import_named(model, dir, "rawtarget.csv",
                          QByteArray(kTargetHeader) + "one,p25-trunk,851012500,m\xE9.csv,250,,\n", "trunkTargets");
    expect("a target row's name that is not UTF-8 refuses the list",
           refused_with(result, QStringLiteral("row 2: chan_csv: the file name is not UTF-8 text"))
               && result.value("detail").toString().startsWith(QStringLiteral("Target list '")));
    // QTemporaryDir cannot remove a name Qt's text cannot hold: the folder would be left behind.
    expect("remove the raw-named file", dsd_remove_file(raw.constData()) == 0);
#endif
}

static void
test_target_errors_and_opaque_columns() {
    TestHost host;
    QTemporaryDir source;
    dsd_qt::ImportedFilesModel model(&host);
    const int before = model.count();
    const QByteArray header = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes";
    const QByteArray row = "target,dmr-conventional,461000000,,,,";
    const QString path = source.filePath("targets.csv");
    const QByteArray secret = "REDACTION-SENTINEL-NOT-HEX";
    for (const auto& column : {QByteArray("options"), QByteArray("single_key_hex")}) {
        const auto value = column == "options" ? "-H " + secret : secret;
        expect("write bad-key fixture", write_file(path, header + ',' + column + '\n' + row + ',' + value + '\n'));
        const auto result = importAndWait(model, path, "Targets.csv", "trunkTargets");
        expect("bad-key import fails atomically", !result.value("ok").toBool() && model.count() == before);
        const auto detail = result.value("detail").toString();
        expect("bad-key error provides row without key",
               detail.contains("row 2") && !detail.contains(QString::fromUtf8(secret)));
    }
    // A channel map the target list names that its parser refuses: the reason never shows a staging path.
    expect("write bad channel companion",
           write_file(source.filePath("bad-chan.csv"), "channel,frequency_hz,mode\n1,461000000,warp\n")
               && write_file(path, "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,"
                                   "notes\nscan,dmr-trunk,461000000,bad-chan.csv,,,\n"));
    const QString badChan = importAndWait(model, path, "Targets.csv", "trunkTargets").value("detail").toString();
    expect("a refused companion's reason names no staging path",
           badChan.contains("chan_csv companion") && !badChan.contains("import-staging"));
    expect("write opaque optional column", write_file(path, header + ",chan_csv\n" + row + ",unused-missing.csv\n"));
    const auto result = importAndWait(model, path, "Opaque.csv", "trunkTargets");
    expect("optional chan_csv remains opaque", result.value("ok").toBool());
    const QString stored = result.value("path").toString();
    expect("opaque bytes preserved", read_file(stored).endsWith(",unused-missing.csv\n"));
    model.remove(model.rowForPath(stored));
}

static dsd_trunk_tune_result
acceptTune(dsd_opts*, dsd_state*, long int, int, uint64_t) {
    return DSD_TRUNK_TUNE_RESULT_OK;
}

static void
test_example_targets() {
    TestHost host;
    dsd_qt::ImportedFilesModel model(&host);
    const auto result = importAndWait(model, QStringLiteral(DSD_NEO_TEST_EXAMPLES_DIR "/trunk_scan_targets.csv"),
                                      "Examples.csv", "trunkTargets");
    expect("shipped example imports all targets",
           result.value("ok").toBool() && result.value("accepted").toInt() == 17);
    if (!result.value("ok").toBool()) {
        return;
    }
    const QString path = result.value("path").toString();
    const auto rows = model.targetPreview(path).value("rows").toList();
    /* Issue #526: the analog nfm-conventional and am-conventional targets preview with their canonical types and their
       own channel widths and squelch, which the import's copy keeps; a digital target carries no width. */
    expect("shipped row order retained",
           rows.size() == 17 && rows[0].toMap().value("id") == "county-p25"
               && rows[7].toMap().value("id") == "field-nxdn48" && rows[8].toMap().value("id") == "fire-nfm"
               && rows[8].toMap().value("type") == "nfm-conventional" && rows[9].toMap().value("id") == "tower-am"
               && rows[9].toMap().value("type") == "am-conventional" && rows[10].toMap().value("id") == "Mall"
               && rows[11].toMap().value("id") == "20R Local");
    /* Issue #890: one target of each simplex digital type, after them, with its canonical type and no width. */
    const QStringList simplexTypes{"ysf-conventional", "dstar-conventional", "dpmr-conventional", "m17-conventional",
                                   "tetra-dmo-conventional"};
    for (int i = 0; i < simplexTypes.size() && rows.size() == 17; ++i) {
        const QVariantMap row = rows[12 + i].toMap();
        expect("previews a simplex target with its type and no width",
               row.value("type") == simplexTypes[i] && !row.value("bandwidthHz").isValid());
    }
    if (rows.size() == 17) {
        expect("previews the nfm target's own width", rows[8].toMap().value("bandwidthHz").toInt() == 12500);
        expect("previews the am target's own width and auto squelch",
               rows[9].toMap().value("bandwidthHz").toInt() == 8333
                   && rows[9].toMap().value("squelchMarginDb").toInt() == 6);
        expect("an analog target previews no modulation", rows[9].toMap().value("modulation").toString().isEmpty());
        expect("a digital target previews no width", !rows[0].toMap().value("bandwidthHz").isValid());
        /* Issue #527: the nfm target's own tone policy previews as its mode and displayed list; the am and digital
           targets run the configured one. */
        expect("previews the nfm target's own tone policy",
               rows[8].toMap().value("toneFilter").toInt() == DSD_TONE_FILTER_ALLOW
                   && rows[8].toMap().value("toneList") == "156.7 Hz/D023N");
        expect("the am and digital targets carry no tone policy",
               !rows[9].toMap().value("toneFilter").isValid() && !rows[0].toMap().value("toneFilter").isValid());
        /* Issue #637: the reporter's shared-frequency rows preview their naming rules and the NFM row's tone list. */
        expect("the shared DMR row previews its names", !rows[10].toMap().value("receiveSummary").toString().isEmpty());
        expect("the shared NFM row previews its tones and name",
               rows[11].toMap().value("toneList") == "97.4 Hz/141.3 Hz"
                   && !rows[11].toMap().value("receiveSummary").toString().isEmpty());
    }
    auto* opts = static_cast<dsd_opts*>(std::calloc(1, sizeof(dsd_opts)));
    auto* state = static_cast<dsd_state*>(std::calloc(1, sizeof(dsd_state)));
    expect("allocate example engine state", opts && state);
    if (!opts || !state) {
        std::free(opts);
        std::free(state);
        return;
    }
    opts->trunk_scan_enabled = 1;
    opts->use_rigctl = 1;
    /* No rigctl peer: the retune fails as it does without one. A zeroed socket field would be descriptor 0, and a
       retune would write its command to stdin and then wait on stdin for the reply. */
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->rtl_dsp_bw_khz = 48;
    opts->scan_max_visit_ms = 40000;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s",
                 path.toUtf8().constData());
    opts->trunk_scan_list_count = 1;
    dsd_trunk_tuning_hooks hooks{};
    hooks.tune_to_freq_request = acceptTune;
    hooks.tune_to_cc_request = acceptTune;
    dsd_trunk_tuning_hooks_set(hooks);
    char error[512] = {};
    const bool initialized = dsd_engine_trunk_scan_init(opts, state, error, sizeof error) == 0;
    expect("imported example initializes", initialized);
    if (initialized) {
        expect("engine owns all seventeen imported targets", dsd_engine_trunk_scan_target_count(state) == 17);
        expect("first target visit limit applies", opts->scan_max_visit_ms == 20000);
        expect("advance imported target",
               dsd_engine_trunk_scan_control(opts, state, DSD_TRUNK_SCAN_CONTROL_ADVANCE) == 0);
        expect("next target inherits baseline limit", opts->scan_max_visit_ms == 40000);
    }
    dsd_engine_trunk_scan_shutdown(opts, state);
    dsd_trunk_tuning_hooks_set({});
    dsd_trunk_scan_hooks_set(nullptr);
    dsd_state_trunk_lcn_free(state);
    dsd_state_ext_free_all(state);
    DSD_SECURE_ZERO(state, sizeof *state);
    std::free(state);
    std::free(opts);
    model.remove(model.rowForPath(path));
}

/* Issue #829: a host without a picker answers every request "unsupported", but only after the request returned, so a
   caller that stores the id first sees the answer; each request gets a larger id. */
static void
test_document_picker_defaults() {
    TestHost host;
    expect("desktop has no document picker", !host.documentPickerSupported());
    QList<qint64> unavailableIds;
    QStringList reasons;
    int otherAnswers = 0;
    QObject::connect(&host, &dsd_qt::DecoderHost::documentPickUnavailable, &host,
                     [&unavailableIds, &reasons](qint64 id, const QString& reason) {
                         unavailableIds.append(id);
                         reasons.append(reason);
                     });
    QObject::connect(&host, &dsd_qt::DecoderHost::documentPicked, &host,
                     [&otherAnswers](qint64, const QString&, const QString&, bool) { otherAnswers++; });
    QObject::connect(&host, &dsd_qt::DecoderHost::documentPickCancelled, &host,
                     [&otherAnswers](qint64) { otherAnswers++; });

    const qint64 openId = host.requestOpenDocument();
    expect("first request id is 1", openId == 1);
    expect("no answer before the open request returns", unavailableIds.isEmpty());
    const qint64 saveId =
        host.requestSaveDocument(QStringLiteral("dsd-neo-backup.dsdbak"), QStringLiteral("application/octet-stream"));
    expect("save request id is larger", saveId > openId);
    expect("no answer before the save request returns", unavailableIds.isEmpty());
    QCoreApplication::processEvents();
    expect("each request answered once, in order, with its own id", unavailableIds == QList<qint64>({openId, saveId}));
    expect("answered unsupported",
           reasons == QStringList({QStringLiteral("unsupported"), QStringLiteral("unsupported")}));
    expect("no pick or cancel answer", otherAnswers == 0);

    host.cancelDocumentRequest(saveId);
    host.discardPendingDownload(QStringLiteral("content://media/external/downloads/1"));
    expect("no saved name on a host without Downloads",
           host.savedDocumentName(QStringLiteral("content://media/external/downloads/1")).isEmpty());
    const qint64 nextId = host.requestOpenDocument();
    expect("ids keep rising after a cancel", nextId > saveId);
    QCoreApplication::processEvents();
    expect("the later request is answered too", unavailableIds.size() == 3 && unavailableIds.last() == nextId);

    /* Cancelled before its answer ran: no answer follows, and the request after it still gets its own. */
    const qint64 cancelledId = host.requestSaveDocument(QStringLiteral("a.zip"), QStringLiteral("application/zip"));
    host.cancelDocumentRequest(cancelledId);
    const qint64 keptId = host.requestOpenDocument();
    QCoreApplication::processEvents();
    expect("a request cancelled before its answer gets none",
           unavailableIds.size() == 4 && !unavailableIds.contains(cancelledId) && unavailableIds.last() == keptId);
    expect("the property publishes the capability",
           host.property("documentPickerSupported").isValid() && !host.property("documentPickerSupported").toBool());
}

namespace {
/* A host that offers documents as a platform's poll does (#831). */
class OfferingHost : public TestHost {
  public:
    using dsd_qt::DecoderHost::offerIncomingDocument;
};
} // namespace

/* Issue #831: one incoming document waits at a time, a newer one replacing one not taken, and is taken once. The base
   host never offers one, and has no picker request pending. */
static void
test_incoming_document_slot() {
    OfferingHost host;
    int changes = 0;
    QObject::connect(&host, &dsd_qt::DecoderHost::incomingDocumentChanged, &host, [&changes] { changes++; });
    expect("nothing waits at first",
           !host.incomingDocumentPending() && !host.property("incomingDocumentPending").toBool());
    expect("no picker request pending on the base host",
           !host.documentRequestPending() && host.property("documentRequestPending").isValid());
    expect("an empty take is empty", host.takeIncomingDocument().isEmpty());
    expect("an empty take tells nothing", changes == 0);
    host.offerIncomingDocument(QString());
    expect("an empty reference is no document", changes == 0 && !host.incomingDocumentPending());

    // A mixed-case authority and escapes, which must come back as they were (never through QUrl).
    const QString first = QStringLiteral("content://com.Example.Provider/document/primary%3ADownload%2Fa%20b.csv");
    const QString second = QStringLiteral("content://com.Other.Files/tree/x/document/b.dsdbak");
    host.offerIncomingDocument(first);
    expect("an offer waits and is told", host.incomingDocumentPending() && changes == 1);
    host.offerIncomingDocument(second);
    expect("a newer offer is told", changes == 2 && host.property("incomingDocumentPending").toBool());
    expect("the newer document replaces the one not taken", host.takeIncomingDocument() == second);
    expect("a take empties the slot and is told", !host.incomingDocumentPending() && changes == 3);
    expect("it is taken once", host.takeIncomingDocument().isEmpty() && changes == 3);
    host.offerIncomingDocument(first);
    expect("a later offer comes back as it was sent", host.takeIncomingDocument() == first && changes == 5);
    (void)host.requestOpenDocument();
    expect("a refused request is not pending", !host.documentRequestPending());
    QCoreApplication::processEvents();
}

namespace {

/* Every file browser answer a host gave, in order, as {signal, id, result}; an access outcome is {outcome}. */
struct FileAnswers {
    QVariantList answers;

    explicit FileAnswers(dsd_qt::DecoderHost& host) {
        QObject::connect(&host, &dsd_qt::DecoderHost::fileRootsListed, &host,
                         [this](qint64 id, const QVariantMap& result) { note("roots", id, result); });
        QObject::connect(&host, &dsd_qt::DecoderHost::folderListed, &host,
                         [this](qint64 id, const QVariantMap& result) { note("folder", id, result); });
        QObject::connect(&host, &dsd_qt::DecoderHost::fileHandoffChecked, &host,
                         [this](qint64 id, const QVariantMap& result) { note("handoff", id, result); });
        QObject::connect(
            &host, &dsd_qt::DecoderHost::fileAccessRequestDone, &host,
            [this](qint64 id, const QString& outcome) { note("access", id, {{QStringLiteral("outcome"), outcome}}); });
    }

    void
    note(const char* signal, qint64 id, const QVariantMap& result) {
        answers.append(QVariantMap{{QStringLiteral("signal"), QString::fromLatin1(signal)},
                                   {QStringLiteral("id"), id},
                                   {QStringLiteral("result"), result}});
    }

    /* How many answers request @p id got. */
    int
    count(qint64 id) const {
        int n = 0;
        for (const QVariant& answer : answers) {
            n += answer.toMap().value(QStringLiteral("id")).toLongLong() == id ? 1 : 0;
        }
        return n;
    }

    /* Whether request @p id got exactly one answer, on @p signal, with @p result. */
    bool
    once(qint64 id, const char* signal, const QVariantMap& result) const {
        if (count(id) != 1) {
            return false;
        }
        for (const QVariant& answer : answers) {
            const QVariantMap entry = answer.toMap();
            if (entry.value(QStringLiteral("id")).toLongLong() == id) {
                return entry.value(QStringLiteral("signal")).toString() == QLatin1String(signal)
                       && entry.value(QStringLiteral("result")).toMap() == result;
            }
        }
        return false;
    }
};

QVariantMap
status_map(const char* status) {
    return {{QStringLiteral("status"), QString::fromLatin1(status)}};
}

/* Every roots answer has the roots' shape, a failure's too: no generation and no roots. */
QVariantMap
roots_map(const char* status) {
    return {{QStringLiteral("status"), QString::fromLatin1(status)},
            {QStringLiteral("generation"), qint64(0)},
            {QStringLiteral("roots"), QVariantList()}};
}

} // namespace

/* Issue #830: a host without a file browser opens sessions and answers every request "unsupported", queued and once;
   cancel, session close and a superseding listing turn a pending answer into "cancelled". */
static void
test_file_browser_defaults() {
    TestHost host;
    expect("the base host has no file browser", !host.fileBrowserSupported());
    expect("the property publishes the browser capability",
           host.property("fileBrowserSupported").isValid() && !host.property("fileBrowserSupported").toBool());
    const QVariantMap access{{QStringLiteral("declared"), false},
                             {QStringLiteral("granted"), false},
                             {QStringLiteral("route"), QStringLiteral("none")},
                             {QStringLiteral("apiLevel"), 0},
                             {QStringLiteral("rootsGeneration"), 0}};
    expect("the base host declares no file access", host.fileAccess() == access);
    expect("the property publishes the file access", host.property("fileAccess").toMap() == access);
    host.refreshFileAccess();
    expect("a refresh changes nothing on the base host", host.fileAccess() == access);
    FileAnswers answers(host);
    int accessChanges = 0;
    QObject::connect(&host, &dsd_qt::DecoderHost::fileAccessChanged, &host, [&accessChanges] { accessChanges++; });

    const qint64 s = host.openFileBrowserSession();
    expect("a session id is positive", s > 0);
    const qint64 r = host.requestFileRoots(s);
    const qint64 l = host.requestFolderListing(
        s, QStringLiteral("inbox"), 1, QStringLiteral("/x"),
        {{QStringLiteral("kind"), QStringLiteral("csv")}, {QStringLiteral("showAll"), false}});
    const qint64 p = host.requestMorePage(s, 7, 500);
    const qint64 h = host.requestFileHandoff(s, QStringLiteral("inbox"), 1, QStringLiteral("file:///x/a.csv"));
    const qint64 a = host.requestFileAccess(s);
    expect("each file request id is larger than the last", r > s && l > r && p > l && h > p && a > h);
    expect("no file answer before the requests return", answers.answers.isEmpty());
    expect("a second access request joins the live one", host.requestFileAccess(s) == a);
    QCoreApplication::processEvents();
    const QVariantMap unsupportedRoots{{QStringLiteral("status"), QStringLiteral("unsupported")},
                                       {QStringLiteral("generation"), 0},
                                       {QStringLiteral("roots"), QVariantList()}};
    expect("roots answered unsupported once", answers.once(r, "roots", unsupportedRoots));
    expect("the listing the page superseded is cancelled once", answers.once(l, "folder", status_map("cancelled")));
    expect("the page answered unsupported once", answers.once(p, "folder", status_map("unsupported")));
    expect("the hand-off answered unsupported once",
           answers.once(h, "handoff",
                        {{QStringLiteral("ok"), false}, {QStringLiteral("reason"), QStringLiteral("unsupported")}}));
    expect("the access request answered unsupported once",
           answers.once(a, "access", {{QStringLiteral("outcome"), QStringLiteral("unsupported")}}));
    expect("five answers in all", answers.answers.size() == 5);
    QCoreApplication::processEvents();
    expect("nothing answers twice", answers.answers.size() == 5);
    expect("the access request ends once answered: the next one is new", host.requestFileAccess(s) > a);
    QCoreApplication::processEvents();

    /* Cancelled before its answer ran: one "cancelled", never the "unsupported" it had queued. */
    answers.answers.clear();
    const qint64 x = host.requestFileRoots(s);
    host.cancelFileRequest(x);
    host.cancelFileRequest(x);
    const qint64 accessX = host.requestFileAccess(s);
    host.cancelFileRequest(accessX);
    expect("an access request cancelled is not joined", host.requestFileAccess(s) > accessX);
    QCoreApplication::processEvents();
    expect("a cancelled request is answered cancelled once", answers.once(x, "roots", roots_map("cancelled")));
    expect("a cancelled access request is answered cancelled once",
           answers.once(accessX, "access", {{QStringLiteral("outcome"), QStringLiteral("cancelled")}}));
    host.cancelFileRequest(x);
    host.cancelFileRequest(999999);
    QCoreApplication::processEvents();
    expect("cancelling an answered or unknown id answers nothing", answers.count(x) == 1 && answers.count(999999) == 0);

    /* An access request from a closed or unknown session never joins the pending one: it gets its own id, cancelled,
       and the pending request keeps its answer. */
    answers.answers.clear();
    const qint64 pending = host.requestFileAccess(s);
    const qint64 gone = host.openFileBrowserSession();
    host.closeFileBrowserSession(gone);
    const qint64 fromClosed = host.requestFileAccess(gone);
    const qint64 fromUnknown = host.requestFileAccess(-1);
    expect("an access request from a closed or unknown session is its own",
           fromClosed > pending && fromUnknown > fromClosed && host.requestFileAccess(s) == pending);
    QCoreApplication::processEvents();
    expect("the pending access request keeps its own answer",
           answers.once(pending, "access", {{QStringLiteral("outcome"), QStringLiteral("unsupported")}}));
    expect("an access request from a closed or unknown session is cancelled",
           answers.once(fromClosed, "access", {{QStringLiteral("outcome"), QStringLiteral("cancelled")}})
               && answers.once(fromUnknown, "access", {{QStringLiteral("outcome"), QStringLiteral("cancelled")}}));

    /* Closing the session cancels its live requests, and a request naming it afterwards is cancelled. */
    answers.answers.clear();
    const qint64 other = host.openFileBrowserSession();
    const qint64 kept = host.requestFileRoots(other);
    const qint64 first = host.requestFileRoots(s);
    const qint64 second = host.requestFileHandoff(s, QStringLiteral("saved"), 2, QStringLiteral("content://x/1"));
    host.closeFileBrowserSession(s);
    const qint64 late = host.requestFolderListing(s, QStringLiteral("inbox"), 1, QStringLiteral("/x"), {});
    const qint64 unknown = host.requestFileRoots(other + 1000);
    QCoreApplication::processEvents();
    expect(
        "closing a session cancels each live request once",
        answers.once(first, "roots", roots_map("cancelled"))
            && answers.once(second, "handoff",
                            {{QStringLiteral("ok"), false}, {QStringLiteral("reason"), QStringLiteral("cancelled")}}));
    expect("a request for a closed session is cancelled", answers.once(late, "folder", status_map("cancelled")));
    expect("a request for an unknown session is cancelled", answers.once(unknown, "roots", roots_map("cancelled")));
    expect("another session's request keeps its own answer", answers.once(kept, "roots", unsupportedRoots));
    host.closeFileBrowserSession(other);
    QCoreApplication::processEvents();
    expect("closing a session with nothing live answers nothing", answers.answers.size() == 5);
    expect("file access never changed on the base host", accessChanges == 0);
}

namespace {

/* A host whose file requests stay live until settled, as a platform host's do until its record comes: the protected
   helpers under test, and the retirements it is told of. */
class LiveFileHost : public TestHost {
  public:
    using DecoderHost::FileRequestKind;
    QList<qint64> retired;

    qint64
    begin(qint64 sessionId, FileRequestKind kind) {
        return beginFileRequest(sessionId, kind);
    }

    bool
    live(qint64 id) const {
        return fileRequestLive(id);
    }

    bool
    settle(qint64 id, const QVariantMap& result) {
        return settleFileRequest(id, result);
    }

    void
    settleLater(qint64 id, const QVariantMap& result) {
        settleFileRequestLater(id, result);
    }

    qint64
    liveAccess() const {
        return liveFileAccessRequest();
    }

  protected:
    void
    fileRequestRetired(qint64 requestId) override {
        retired.append(requestId);
    }
};

} // namespace

/* Issue #830: the helpers a platform host answers through. A cancel, a session close and a superseding listing retire
   a live request once (fileRequestRetired()) and make a late record a drop (settleFileRequest() false); one access
   request is live app-wide, and only an open session joins it. */
static void
test_file_browser_live_requests() {
    using Kind = LiveFileHost::FileRequestKind;
    LiveFileHost host;
    FileAnswers answers(host);
    const QVariantMap ok = status_map("ok");
    const qint64 s = host.openFileBrowserSession();

    const qint64 r = host.begin(s, Kind::Roots);
    expect("a begun request is live", host.live(r));
    host.cancelFileRequest(r);
    expect("a live cancel is retired once", host.retired == QList<qint64>({r}) && !host.live(r));
    expect("a record after the cancel is dropped", !host.settle(r, ok));
    host.cancelFileRequest(r);
    expect("a second cancel retires nothing more", host.retired.size() == 1);

    const qint64 l = host.begin(s, Kind::Listing);
    const qint64 p = host.begin(s, Kind::Page);
    expect("a page retires the session's live listing", host.retired == QList<qint64>({r, l}) && host.live(p));
    expect("a record for the superseded listing is dropped", !host.settle(l, ok));
    expect("the live page is answered now", host.settle(p, ok) && answers.once(p, "folder", ok));
    expect("a page answers only once", !host.settle(p, ok));

    const qint64 h = host.begin(s, Kind::Handoff);
    const qint64 a = host.begin(s, Kind::Access);
    expect("the access request is the one live", host.liveAccess() == a);
    expect("a second access begin joins it", host.begin(s, Kind::Access) == a && host.live(a));
    const qint64 gone = host.openFileBrowserSession();
    host.closeFileBrowserSession(gone);
    const qint64 fromClosed = host.begin(gone, Kind::Access);
    const qint64 fromUnknown = host.begin(-1, Kind::Access);
    expect("an access begin from a closed or unknown session is its own and not live",
           fromClosed > gone && fromUnknown > fromClosed && !host.live(fromClosed) && !host.live(fromUnknown));
    expect("and leaves the live access request alone", host.liveAccess() == a && host.live(a));
    expect("a request for a session not open is never retired on the platform", host.retired.size() == 2);

    host.closeFileBrowserSession(s);
    expect("closing the session retires each live request once",
           host.retired == QList<qint64>({r, l, h, a}) && !host.live(h) && !host.live(a));
    expect("records after the close are dropped",
           !host.settle(h, ok) && !host.settle(a, {{QStringLiteral("outcome"), QStringLiteral("granted")}}));
    expect("no access request is live after the close", host.liveAccess() == 0);

    /* A queued answer is not live: a cancel turns it into "cancelled" without a platform retirement. */
    const qint64 s3 = host.openFileBrowserSession();
    const qint64 q = host.begin(s3, Kind::Roots);
    host.settleLater(q, ok);
    expect("a request with a queued answer is not live", !host.live(q) && !host.settle(q, ok));
    host.cancelFileRequest(q);
    expect("cancelling a queued answer retires nothing on the platform", host.retired.size() == 4);
    const qint64 a2 = host.begin(s3, Kind::Access);
    expect("a new access request after the close", a2 > q && host.liveAccess() == a2);
    expect("an access record settles it now",
           host.settle(a2, {{QStringLiteral("outcome"), QStringLiteral("granted")}})
               && answers.once(a2, "access", {{QStringLiteral("outcome"), QStringLiteral("granted")}})
               && host.liveAccess() == 0);

    QCoreApplication::processEvents();
    const QVariantMap cancelled = status_map("cancelled");
    expect("each retired request is answered cancelled once",
           answers.once(r, "roots", roots_map("cancelled")) && answers.once(l, "folder", cancelled)
               && answers.once(h, "handoff",
                               {{QStringLiteral("ok"), false}, {QStringLiteral("reason"), QStringLiteral("cancelled")}})
               && answers.once(a, "access", {{QStringLiteral("outcome"), QStringLiteral("cancelled")}}));
    expect("requests for a session not open are answered cancelled",
           answers.once(fromClosed, "access", {{QStringLiteral("outcome"), QStringLiteral("cancelled")}})
               && answers.once(fromUnknown, "access", {{QStringLiteral("outcome"), QStringLiteral("cancelled")}}));
    expect("a queued answer cancelled before it ran is cancelled once",
           answers.once(q, "roots", roots_map("cancelled")));
    expect("the settled page is not answered again", answers.count(p) == 1);
    expect("nine answers in all", answers.answers.size() == 9);
}

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    /* Isolated, disposable storage — nothing this test writes may touch a real
     * profile (same arrangement as test_ui_qt_persistence). */
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    // Short: a map here names another bundle's file through "../..", and Windows takes at most 259 characters.
    QCoreApplication::setApplicationName(QStringLiteral("imported-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir(dataDir).removeRecursively();

    if (argc == 2) {
        const bool needs_locks = qstrcmp(argv[1], "--own-lists") == 0 || qstrcmp(argv[1], "--no-lists") == 0;
        const QTemporaryDir probe;
        if (needs_locks && shared_imports_has_locks(QDir::toNativeSeparators(probe.path()).toUtf8().constData()) == 0) {
            return shared_imports_not_checked("lists of the programs: this file system has no locks");
        }
        if (qstrcmp(argv[1], "--no-locks") == 0) {
            test_own_lists_after_sharing(false);
        } else if (qstrcmp(argv[1], "--own-lists") == 0) {
            test_own_lists_after_sharing(true);
        } else if (qstrcmp(argv[1], "--no-lists") == 0) {
            test_no_lists_no_imports();
        } else {
            test_broken_lock_changes_nothing();
        }
        QDir(dataDir).removeRecursively();
        return g_failures == 0 ? 0 : 1;
    }

    {
        TestHost host;
        expect("desktop has no location/share capability", !host.locationSupported() && !host.shareSupported());
        expect("desktop has no local device failure", host.localDeviceFailureKind() == 0);
        bool answered = false;
        QObject::connect(&host, &dsd_qt::DecoderHost::locationResult, &host,
                         [&answered](qint64 id, bool fixOk, double, double, double, qint64, bool geocodeOk,
                                     const QString&, const QString&, const QString& error) {
                             answered = id == 42 && !fixOk && !geocodeOk && !error.isEmpty();
                         });
        host.requestCurrentLocation(42);
        expect("unsupported location answers with same request id", answered);
        host.cancelLocationRequest(42);
        host.shareDiagnostics("content", "title");
        host.hostDiagnostic("test lifecycle line");
        expect("initialization signal is available", host.metaObject()->indexOfSignal("sessionInitialized()") >= 0);
    }
    test_metadata_failure_keeps_file();
    test_user_replace_lets_go_after_the_move();
    test_new_file_move_reported_as_failed();
    test_refresh_finds_a_twin();
    test_update_waits_for_decoder_rewrite(false);
    test_update_waits_for_decoder_rewrite(true);
    test_failed_update_leaves_the_file(false);
    test_failed_update_leaves_the_file(true);
    test_remove_finishes_on_retry();
    test_session_files_kept_while_listening();
    test_publish_avoids_indexed_paths();
    test_async_import_outcomes();
    test_async_replace_stale();
    test_group_replace_busy();
    test_replace_failures();
    test_key_file_without_usable_row();
    test_replace_double_failure();
    test_cancel_does_not_wait_for_the_copy();
    test_inspect_document();
    test_cancel_inspect();
    test_register_unsaved_export();
    test_export_reservations_released();
    test_file_origin_through_removal();
    test_entries_changed_on_replace();
    test_stored_names_kept();
    test_async_channel_bundles();
    test_async_companion_retry();
    test_async_nested_target_bundle();
    test_async_bundle_limits_and_failures();
    test_async_target_write_failure();
    test_startup_revision_cleanup();
    test_startup_cleanup_asks_the_live_engine();
    test_reason_under_ascii_logging();
    test_journal_recovery();
    test_generated_batch_adopt();
    test_take_back_in_one_save();
    test_journal_recovery_keeps_named_revisions();
    test_cleanup_keeps_revisions_other_rows_reach();
    test_cleanup_matches_linked_spellings();
    test_bundle_removal_follows_no_link();
    test_cleanup_matches_other_case();
    test_channel_bundle();
    test_channel_bundle_quoted_options();
    test_channel_bundle_judges_options_cells_as_the_loader();
    test_channel_review_bandwidth();
    test_channel_review_tone_filter();
    test_target_bundle();
    test_library_companions();
    test_library_candidate_ranking();
    test_duplicate_library_names();
    test_library_warning_display_names();
    test_channel_companion_roles();
    test_channel_companion_uri_forms();
    test_nested_companion_uri_forms();
    test_target_channel_primary_collision();
    test_target_key_primary_collision();
    test_target_detached_copy();
    test_confined_companion_lookup();
    test_companion_lookup_markers();
    test_companion_lookup_limits();
    test_companion_links();
#if defined(__linux__)
    test_companion_lookup_once_per_name();
    test_companion_probe_once_per_path();
#endif
    test_awaiting_document_fetched_once();
    test_map_spellings_judged_on_their_own();
#if defined(__linux__)
    test_alias_folders_keep_their_own_maps();
    test_standalone_roles_probe_once();
#endif
    test_wrong_kind_pick_on_repeated_reference();
    test_failed_cell_read_stops_the_import();
    test_refused_probe_made_once();
    test_companion_cells_and_bytes();
    test_target_errors_and_opaque_columns();
    test_example_targets();
    test_export_registration_in_place();
    test_document_picker_defaults();
    test_incoming_document_slot();
    test_file_browser_defaults();
    test_file_browser_live_requests();
    test_group_list_counts_read_the_file_now();
    test_imported_files_model();
    test_update_rejects_invalid_pick();
    test_replace_by_stored_path();
    test_replace_validates_before_touching_the_stored_file();
    test_generated_import_and_refresh();
    test_p25_bandplan_kind();
    test_src_kind();
    test_legacy_store_without_provenance();
    test_store_past_int_range();
    test_unreadable_index_is_kept();
#ifndef _WIN32
    test_unsearchable_copy_is_not_pruned();
#endif

    QDir(dataDir).removeRecursively();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "OK\n");
    return 0;
}
