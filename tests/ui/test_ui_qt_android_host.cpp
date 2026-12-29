// SPDX-License-Identifier: GPL-3.0-or-later
#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPair>
#include <QSemaphore>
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
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <thread>
#include <utility>
#include "../../android/decoder_host_android.h"
#include "../../android/document_pick_record.h"
#include "../../android/document_probe_record.h"
#include "../../android/local_device_state.h"
#include "../../android/location_record.h"
#include "../../android/run_status.h"
#include "../../android/session_state_map.h"
#include "../../android/start_status.h"
#include "capture_file_ids.h"
#include "capture_zip.h"
#include "decoder_host.h"
#include "decoder_host_test_hooks.h"
#include "diagnostics_log.h"
#include "document_import_transport.h"
#include "document_save_transport.h"
#include "dsd-neo/platform/file_compat.h"
#include "recording_journal.h"
#include "recording_store.h"

static QJsonObject&
retained_record() {
    static QJsonObject value;
    return value;
}

static QByteArray&
service_state() {
    static QByteArray value = "IDLE";
    return value;
}

namespace {
/* The platform's backup save: it records each call, and answers as the test arranged. */
struct PlatformCopies {
    int calls = 0;
    QString reference;
    QString sourcePath;
    bool saves = true;
    bool holdsResolver = true;
    int aborts = 0; // DocumentCopies.abort(): the process-wide platform abort
};
} // namespace

static PlatformCopies&
platform() {
    static PlatformCopies value;
    return value;
}

namespace {
/* The platform's import copies (#832): each call recorded, and the answers the test arranged. */
struct PlatformImports {
    int copies = 0;
    qint64 request = -1;
    QString reference;
    QString destPath;
    qint64 maxBytes = -1;
    bool destExisted = false;
    int answer = dsd_qt::DecoderHost::DocumentCopied;
    bool writesDest = true; // As the Kotlin side's rename does on a copy.
    QList<qint64> cancelled;
    QList<qint64> forgotten;
    qint64 bytes = -1;
    qint64 total = -1;
    QString name;
    bool noSpace = false;
    /* #831: the probes, and the record each answers. */
    int probes = 0;
    qint64 probeRequest = -1;
    QString probeReference;
    qint64 probeMaxCount = -1;
    QString probeRecord = QStringLiteral("0;-1;4142;probed.csv");
};
} // namespace

static PlatformImports&
imports() {
    static PlatformImports value;
    return value;
}

namespace {
/* The platform's call recording transport (#708): RecordingShare, RecordingPlayback and RecordingExport as the test
 * arranged them. The transfer runs on the host's worker thread; a held one waits for the test or its own cancel. */
struct PlatformRecordings {
    // The transfer: its id, progress and cancel; the worker's signals to the test (entered, returned) and the test's
    // release of a held call.
    std::atomic<qint64> transferId{0};
    std::atomic<qint64> progress{-1};
    std::atomic<qint64> cancelled{0};
    QSemaphore entered;
    QSemaphore released;
    QSemaphore returned;
    // Playback and roots, read and written on the GUI thread only.
    QStringList roots;
    QString played;
    QStringList commands;
    QString status;
    // What the transfer saw, and its answer: guarded by mutex (a std::mutex, which TSan sees).
    QStringList paths;
    QStringList names;
    QList<dsd_file_identity_t> expected;
    QString reference;
    int policy = -1;
    QList<qint64> fileIds;
    QList<qint64> captureFileIds;
    QStringList answer = {QStringLiteral("0")};
    // #940: the capture shares the host asked for (GUI thread), with what each named, and the answers not yet given.
    QStringList capturePaths;
    QList<dsd_file_identity_t> captureExpected;
    QString captureTitle;
    int captureShares = 0;
    bool captureShareAsked = true;
    QList<std::function<void(bool)>> captureAnswers;
    // Shares: what the worker's share saw (under mutex), and the failures it left queued (GUI thread).
    QString sharedPath;
    QString sharedTitle;
    bool shareOnWorker = false;
    QStringList shareFailures;
    std::mutex mutex;
    int plays = 0;
    int nextGeneration = 0;
    int statusReads = 0;
    // #909: the arrays the last array play handed over, its count, and the recheck list takeRecheck() hands out once.
    dsd_android::DecoderHostAndroid::PlaybackRequest request;
    int arrayPlays = 0;
    QStringList recheck;
    int rechecks = 0;
    qint64 recheckSerial = -1; // RecordingPlayback.recheckSerial(); -1: not readable (#909)
    std::atomic<int> transfers{0};
    std::atomic<int> shares{0};
    int canShares = 0;
    std::atomic<int> cleans{0};
    std::atomic<bool> cleanOnWorker{false};
    std::atomic<int> diagnosticsCleans{0};
    std::atomic<bool> diagnosticsCleanOnWorker{false};
    bool zip = false;
    bool onWorker = false;
    bool canShareAnswer = true;
    bool shareAnswer = true;
    std::atomic<bool> hold{false};
    // A held call that ignores its cancel, as a write blocked on a provider's pipe does.
    std::atomic<bool> ignoresCancel{false};
};
} // namespace

static PlatformRecordings&
recordings() {
    static PlatformRecordings value;
    return value;
}

namespace {
/* The platform's document picker (#829): the requests the host made, whether the platform takes them, and the records
 * DocumentPicker.pollResult() hands out, oldest first. */
struct PlatformPicker {
    QList<qint64> opened;
    QStringList saved;
    QList<qint64> cancelled;
    QStringList records;
    bool takes = true;
};
} // namespace

static PlatformPicker&
picker() {
    static PlatformPicker value;
    return value;
}

/* IncomingDocuments' mailbox (#831), as take() hands it out: the URI waiting, once. */
static QString&
incoming_mailbox() {
    static QString value;
    return value;
}

namespace {
/* DownloadsSave (#829): the rows the host discards, from any thread, and the names of the rows it published. */
struct PlatformDownloads {
    std::mutex mutex;
    QStringList discarded;
    QMap<QString, QString> published;
};
} // namespace

static PlatformDownloads&
downloads() {
    static PlatformDownloads value;
    return value;
}

/* The rows discarded since the last call, which forgets them. */
static QStringList
take_discarded() {
    PlatformDownloads& d = downloads();
    const std::lock_guard<std::mutex> lock(d.mutex);
    QStringList taken;
    taken.swap(d.discarded);
    return taken;
}

namespace {
/* FileBrowser (#830): each call the host made, as one line, in order; whether it takes requests (and whether Qt's
 * context is an activity, which requestAccess() needs); the records pollRecord() hands out, oldest first; and the
 * access state with the flag takeAccessRefresh() drains. */
struct PlatformFileBrowser {
    QStringList calls;
    QStringList records;
    bool takes = true;
    bool activity = true;
    QString accessState;
    bool accessRefresh = false;
    int accessReads = 0;
    // When set, handing out the next record first installs this access state and raises the flag, as FileBrowser
    // does when a grant lands on the Android main thread between the host's take and its poll.
    QString grantWithNextRecord;
};
} // namespace

static PlatformFileBrowser&
fileBrowser() {
    static PlatformFileBrowser value;
    return value;
}

/* What the platform's transfer last saw, and the answer it gives, under its lock. */
template <class F>
static auto
with_transfer(F f) {
    PlatformRecordings& r = recordings();
    const std::lock_guard<std::mutex> lock(r.mutex);
    return f(r);
}

static void
reset_recordings() {
    PlatformRecordings& r = recordings();
    r.roots.clear();
    r.plays = 0;
    r.nextGeneration = 0;
    r.played.clear();
    r.commands.clear();
    r.status.clear();
    r.statusReads = 0;
    r.request = {};
    r.arrayPlays = 0;
    r.recheck.clear();
    r.rechecks = 0;
    r.recheckSerial = -1;
    r.transfers = 0;
    r.transferId = 0;
    r.paths.clear();
    r.names.clear();
    r.reference.clear();
    r.policy = -1;
    r.capturePaths.clear();
    r.captureExpected.clear();
    r.captureTitle.clear();
    r.captureShares = 0;
    r.captureShareAsked = true;
    r.captureAnswers.clear();
    r.zip = false;
    r.onWorker = false;
    r.answer = {QStringLiteral("0")};
    r.hold = false;
    r.progress = -1;
    r.cancelled = 0;
    r.shares = 0;
    r.canShares = 0;
    r.canShareAnswer = true;
    r.shareAnswer = true;
    r.sharedPath.clear();
    r.sharedTitle.clear();
    r.shareOnWorker = false;
    r.shareFailures.clear();
    r.ignoresCancel = false;
}

static bool running;
static int serviceStops;
// The published phase when the stop intent was dispatched, and the host's real-time clock (#718).
static int phaseAtStopDispatch = -1;
static uint64_t nowMs;
static int hostDiagnostics;
static QString lastHostDiagnostic;
// Every host refresh reads the lifecycle record and refreshes presentation and the local device.
static int lifecycleReads;
static int hostRefreshes;
// The platform's start intents and USB access requests the host dispatched.
static int startDispatches;
static int accessRequests;
// #782: the attempt each start intent carried, why the next dispatch fails ("" hands it over), and the service's side
// of DecoderService.retireAttempts(): each call's bound, the lifecycle reads made before it, and its answer.
static uint64_t lastStartAttempt;
// #786: what the next dispatch answers (DecoderService.startDecoder()'s status, or the host's own), and the expected
// stop generation the last handed-over one carried.
static int startDispatchStatus = dsd_android::kStartHandedOver;
static qint64 lastStartExpectation;
static qint64 lastStartEpochExpectation;
// #786: runs as a START is handed over, before its status: what the platform does meanwhile.
static std::function<void()> startDispatchHook;
static QList<uint64_t> retirements;
static int lifecycleReadsAtRetire;
static bool serviceTookAttempt;

// When not empty, the record the service publishes once the retirement returns (gate r5 L1): what happened to the
// service between the host's lifecycle read and its retirement. Its answer is then the service's own rule, taken when
// the record's attempt is the bound and was not cancelled, and the hook is used once. Made on first use, as
// usb_record(): a QJsonObject's constructor may throw.
static QJsonObject&
record_at_retire() {
    static QJsonObject value;
    return value;
}

namespace {
/* #786: the roaming platform calls, each read or call counted, and the answers the test arranged. */
struct PlatformRoaming {
    qint64 stopGeneration = 0;
    qint64 epoch = 0;
    int generationReads = 0;
    int epochReads = 0;
    int switchStops = 0;
    int streamStarts = 0;
    int streamStops = 0;
    int streamPolls = 0;
    QString streamRecord; // LocationStream.pollStream(): empty is null
    QList<qint64> permissionRequests;
    int appSettingsOpens = 0;
    int locationSettingsOpens = 0;
};
} // namespace

static PlatformRoaming&
roaming() {
    static PlatformRoaming value;
    return value;
}

// UsbSourceManager.deviceStatus(), which the host's local-device refresh applies.
static QJsonObject&
usb_record() {
    static QJsonObject value;
    return value;
}

// UsbSourceManager.takeAttachment(): the attach edge the next refresh takes, then empty, as the broker's is taken once.
static QString&
taken_attachment() {
    static QString value;
    return value;
}

// Only platform transport is replaced. The real Android host's refresh, stop,
// phase publication and failureText getter are compiled by this desktop target.
namespace dsd_android {
// As the real constructor (decoder_host_android.cpp) does, less its platform calls: the file browser's start (over the
// FileBrowser stub) and the share copies' clean.
DecoderHostAndroid::DecoderHostAndroid(QObject* parent) : DecoderHost(parent) {
    startFileBrowser();
    startRecordingShareClean();
    followApplicationState();
}

QJsonObject
DecoderHostAndroid::readLifecycleStatus() const {
    ++lifecycleReads;
    return retained_record();
}

bool
DecoderHostAndroid::readEngineRunning() {
    return running;
}

uint64_t
DecoderHostAndroid::readRealtimeMs() {
    return nowMs;
}

QByteArray
DecoderHostAndroid::readServiceState() {
    return service_state();
}

QString
DecoderHostAndroid::serviceFailureText() const {
    return retained_record().value("lastError").toString();
}

void
DecoderHostAndroid::requestServiceStop(bool forSwitch) {
    ++serviceStops;
    roaming().switchStops += forSwitch ? 1 : 0;
    phaseAtStopDispatch = static_cast<int>(sessionState());
}

qint64
DecoderHostAndroid::platformUserStopGeneration() {
    ++roaming().generationReads;
    return roaming().stopGeneration;
}

qint64
DecoderHostAndroid::platformForegroundEpoch() {
    ++roaming().epochReads;
    return roaming().epoch;
}

void
DecoderHostAndroid::platformStartLocationStream() {
    ++roaming().streamStarts;
}

void
DecoderHostAndroid::platformStopLocationStream() {
    ++roaming().streamStops;
}

QString
DecoderHostAndroid::platformPollLocationStream() {
    ++roaming().streamPolls;
    return roaming().streamRecord;
}

void
DecoderHostAndroid::requestRoamingPermission(qint64 requestId) {
    roaming().permissionRequests.append(requestId);
}

void
DecoderHostAndroid::openAppLocationSettings() {
    ++roaming().appSettingsOpens;
}

void
DecoderHostAndroid::openLocationSourceSettings() {
    ++roaming().locationSettingsOpens;
}

void
DecoderHostAndroid::refreshPresentation() {
    ++hostRefreshes;
}

qreal
DecoderHostAndroid::fontPixelSize(qreal sp) const {
    return sp;
}

void
DecoderHostAndroid::setDarkAppearance(bool) {}

void
DecoderHostAndroid::requestNotificationPermission() {}

void
DecoderHostAndroid::refreshLocation() {}

void
DecoderHostAndroid::refreshLocalDevice() {
    ++hostRefreshes;
    m_usb.apply(*this, usb_record());
    deliverAttachment(std::exchange(taken_attachment(), QString()));
}

void
DecoderHostAndroid::requestCurrentLocation(qint64) {}

void
DecoderHostAndroid::requestSiteLocation(qint64) {}

void
DecoderHostAndroid::requestPreciseLocation(qint64) {}

void
DecoderHostAndroid::requestQuietLocation(qint64) {}

QString
DecoderHostAndroid::locationAccess() const {
    return QStringLiteral("none");
}

void
DecoderHostAndroid::cancelLocationRequest(qint64) {}

void
DecoderHostAndroid::hostDiagnostic(const QString& line) {
    ++hostDiagnostics;
    lastHostDiagnostic = line;
}

void
DecoderHostAndroid::shareDiagnostics(const QString&, const QString&) {}

int
DecoderHostAndroid::platformStartDecoder(const QStringList&, uint64_t attempt, qint64 expectedStopGeneration,
                                         qint64 expectedForegroundEpoch) {
    /* #786: what Android does when the app left the foreground as the START was asked for. */
    if (startDispatchHook) {
        startDispatchHook();
    }
    if (startDispatchStatus != kStartHandedOver) {
        return startDispatchStatus;
    }
    ++startDispatches;
    lastStartAttempt = attempt;
    lastStartExpectation = expectedStopGeneration;
    lastStartEpochExpectation = expectedForegroundEpoch;
    return kStartHandedOver;
}

bool
DecoderHostAndroid::platformRetireAttempts(uint64_t through) {
    retirements.append(through);
    lifecycleReadsAtRetire = lifecycleReads;
    if (!record_at_retire().isEmpty()) {
        retained_record() = record_at_retire();
        record_at_retire() = QJsonObject();
        /* DecoderService.retireAttempts(): one still STARTING is cancelled, one past it (RUNNING) is taken. */
        return static_cast<uint64_t>(retained_record().value(QStringLiteral("attemptId")).toInteger()) == through
               && retained_record().value(QStringLiteral("state")).toString() != QStringLiteral("STARTING");
    }
    return serviceTookAttempt;
}

void
DecoderHostAndroid::noteAttempt(const QString&, dsd_qt::DiagnosticsLog::AttemptStage) {}

bool
DecoderHostAndroid::moveToBackground() {
    return false;
}

void
DecoderHostAndroid::platformRequestAccess() {
    ++accessRequests;
}

void
DecoderHostAndroid::platformRequestAccessForSource(const QString&, const QString&) {
    ++accessRequests;
}

/* The service keeps the mark in the record it publishes, as DecoderService.lifecycleStatus() does. */
void
DecoderHostAndroid::platformAcknowledgeReceiverEnding(uint64_t session) {
    QJsonObject& record = retained_record();
    record.insert(QStringLiteral("endingAcknowledged"),
                  qMax(static_cast<qint64>(session), record.value(QStringLiteral("endingAcknowledged")).toInteger()));
}

void
DecoderHostAndroid::noteStartAttempt(const QString&) {}

void
DecoderHostAndroid::setScreenPolicy(int, int) {}

bool
DecoderHostAndroid::quitApp() {
    return false;
}

bool
DecoderHostAndroid::platformHoldsResolver() {
    return platform().holdsResolver;
}

bool
DecoderHostAndroid::platformCopyFileToDocument(const QString& sourcePath, const QString& reference) {
    PlatformCopies& copies = platform();
    ++copies.calls;
    copies.sourcePath = sourcePath;
    copies.reference = reference;
    return copies.saves;
}

int
DecoderHostAndroid::platformCopyImportDocument(qint64 request, const QString& reference, const QString& destPath,
                                               qint64 maxBytes) {
    PlatformImports& i = imports();
    ++i.copies;
    i.request = request;
    i.reference = reference;
    i.destPath = destPath;
    i.maxBytes = maxBytes;
    i.destExisted = QFileInfo::exists(destPath);
    if (i.writesDest) {
        QFile out(destPath);
        if (out.open(QIODevice::WriteOnly)) {
            out.write("imported");
        }
    }
    return i.answer;
}

void
DecoderHostAndroid::platformCancelImport(qint64 request) {
    imports().cancelled.append(request);
}

void
DecoderHostAndroid::platformImportProgress(qint64, qint64& bytes, qint64& total) {
    bytes = imports().bytes;
    total = imports().total;
}

QString
DecoderHostAndroid::platformImportName(qint64) {
    return imports().name;
}

bool
DecoderHostAndroid::platformImportNoSpace(qint64) {
    return imports().noSpace;
}

void
DecoderHostAndroid::platformForgetImport(qint64 request) {
    imports().forgotten.append(request);
}

QString
DecoderHostAndroid::platformProbeImportDocument(qint64 request, const QString& reference, qint64 maxCount) {
    PlatformImports& i = imports();
    ++i.probes;
    i.probeRequest = request;
    i.probeReference = reference;
    i.probeMaxCount = maxCount;
    return i.probeRecord;
}

void
DecoderHostAndroid::platformAbortDocumentCopies() {
    ++platform().aborts;
}

QStringList
DecoderHostAndroid::platformRecordingRoots() {
    return recordings().roots;
}

int
DecoderHostAndroid::platformPlayRecording(const QString& path) {
    PlatformRecordings& r = recordings();
    ++r.plays;
    r.played = path;
    return r.nextGeneration;
}

void
DecoderHostAndroid::platformPausePlayback() {
    recordings().commands.append(QStringLiteral("pause"));
}

void
DecoderHostAndroid::platformResumePlayback() {
    recordings().commands.append(QStringLiteral("resume"));
}

int
DecoderHostAndroid::platformPlayRecordings(const PlaybackRequest& request) {
    PlatformRecordings& r = recordings();
    ++r.arrayPlays;
    r.request = request;
    return r.nextGeneration;
}

void
DecoderHostAndroid::platformNextPlayback() {
    recordings().commands.append(QStringLiteral("next"));
}

void
DecoderHostAndroid::platformPreviousPlayback() {
    recordings().commands.append(QStringLiteral("previous"));
}

void
DecoderHostAndroid::platformSeekPlaybackFor(qint64 token, qint64 positionMs) {
    recordings().commands.append(QStringLiteral("seekFor %1 %2").arg(token).arg(positionMs));
}

void
DecoderHostAndroid::platformPausePlaybackFor(qint64 token) {
    recordings().commands.append(QStringLiteral("pauseFor %1").arg(token));
}

void
DecoderHostAndroid::platformResumePlaybackFor(qint64 token) {
    recordings().commands.append(QStringLiteral("resumeFor %1").arg(token));
}

void
DecoderHostAndroid::platformStopPlaybackGeneration(int generation) {
    recordings().commands.append(QStringLiteral("stopGeneration %1").arg(generation));
}

qint64
DecoderHostAndroid::platformRecordingRecheckSerial() {
    return recordings().recheckSerial;
}

QStringList
DecoderHostAndroid::platformTakeRecordingRecheck() {
    PlatformRecordings& r = recordings();
    ++r.rechecks;
    return std::exchange(r.recheck, QStringList());
}

void
DecoderHostAndroid::platformStopPlayback() {
    recordings().commands.append(QStringLiteral("stop"));
}

QString
DecoderHostAndroid::platformPlaybackStatus() {
    ++recordings().statusReads;
    return recordings().status;
}

QStringList
DecoderHostAndroid::platformTransferRecordings(qint64 id, const QStringList& paths, const QStringList& names,
                                               const QList<dsd_file_identity_t>& expected, const QString& reference,
                                               bool zip, int policy, const QList<qint64>& fileIds) {
    PlatformRecordings& r = recordings();
    {
        const std::lock_guard<std::mutex> lock(r.mutex);
        r.policy = policy;
        r.fileIds = fileIds;
        r.paths = paths;
        r.names = names;
        r.expected = expected;
        r.reference = reference;
        r.zip = zip;
        r.onWorker = QThread::currentThread() != QCoreApplication::instance()->thread();
    }
    r.transferId = id;
    ++r.transfers;
    r.entered.release();
    // A bounded number of waits, so a host that never cancels fails its checks instead of hanging the test. No test waits
    // for that end: it is five seconds away, or sixteen where a timer ticks every 15.6 ms (Windows).
    for (int waits = 0;
         r.hold && (r.ignoresCancel || r.cancelled.load() != id) && waits < 1000 && !r.released.tryAcquire(1, 5);
         ++waits) {}
    QStringList answer;
    {
        const std::lock_guard<std::mutex> lock(r.mutex);
        answer = r.answer;
    }
    r.returned.release();
    return answer;
}

qint64
DecoderHostAndroid::platformRecordingTransferProgress(qint64 id) {
    return id == recordings().transferId.load() ? recordings().progress.load() : -1;
}

void
DecoderHostAndroid::platformCancelRecordingTransfer(qint64 id) {
    recordings().cancelled = id;
}

bool
DecoderHostAndroid::platformCanShareRecording(const QString&) {
    PlatformRecordings& r = recordings();
    ++r.canShares;
    return r.canShareAnswer;
}

bool
DecoderHostAndroid::platformShareRecording(const QString& path, const QString& title) {
    PlatformRecordings& r = recordings();
    bool answer = false;
    {
        const std::lock_guard<std::mutex> lock(r.mutex);
        r.sharedPath = path;
        r.sharedTitle = title;
        r.shareOnWorker = QThread::currentThread() != QCoreApplication::instance()->thread();
        answer = r.shareAnswer;
    }
    ++r.shares;
    return answer;
}

bool
DecoderHostAndroid::platformShareCapture(const QStringList& paths, const QList<dsd_file_identity_t>& expected,
                                         const QList<qint64>& fileIds, const QString& title, QObject*,
                                         std::function<void(bool)> done) {
    PlatformRecordings& r = recordings();
    ++r.captureShares;
    r.capturePaths = paths;
    r.captureExpected = expected;
    r.captureFileIds = fileIds;
    r.captureTitle = title;
    if (r.captureShareAsked) {
        r.captureAnswers.append(std::move(done));
    }
    return r.captureShareAsked;
}

void
DecoderHostAndroid::platformCleanRecordingShares() {
    PlatformRecordings& r = recordings();
    r.cleanOnWorker = QThread::currentThread() != QCoreApplication::instance()->thread();
    ++r.cleans;
}

void
DecoderHostAndroid::platformCleanDiagnosticsShares() {
    PlatformRecordings& r = recordings();
    r.diagnosticsCleanOnWorker = QThread::currentThread() != QCoreApplication::instance()->thread();
    ++r.diagnosticsCleans;
}

QString
DecoderHostAndroid::platformTakeRecordingShareFailure() {
    QStringList& waiting = recordings().shareFailures;
    return waiting.isEmpty() ? QString() : waiting.takeFirst();
}

bool
DecoderHostAndroid::platformOpenDocument(qint64 id) {
    picker().opened.append(id);
    return picker().takes;
}

bool
DecoderHostAndroid::platformSaveDocument(qint64 id, const QString& suggestedName, const QString& mimeType) {
    picker().saved.append(QString::number(id) + QLatin1Char(' ') + suggestedName + QLatin1Char(' ') + mimeType);
    return picker().takes;
}

void
DecoderHostAndroid::platformCancelDocument(qint64 id) {
    picker().cancelled.append(id);
}

QString
DecoderHostAndroid::platformPollDocumentPick() {
    QStringList& records = picker().records;
    return records.isEmpty() ? QString() : records.takeFirst();
}

QString
DecoderHostAndroid::platformTakeIncomingDocument() {
    QString uri;
    uri.swap(incoming_mailbox());
    return uri;
}

QString
DecoderHostAndroid::platformSavedDocumentName(const QString& reference) {
    PlatformDownloads& d = downloads();
    const std::lock_guard<std::mutex> lock(d.mutex);
    return d.published.value(reference);
}

void
DecoderHostAndroid::platformDiscardPendingDownload(const QString& reference) {
    PlatformDownloads& d = downloads();
    const std::lock_guard<std::mutex> lock(d.mutex);
    d.discarded.append(reference);
}

/* FileBrowser's calls, joined rather than arg()ed: a path's or reference's own %XX escapes are not placeholders. */
void
DecoderHostAndroid::platformStartFileBrowser() {
    fileBrowser().calls.append(QStringLiteral("start"));
}

QString
DecoderHostAndroid::platformFileAccessState() {
    ++fileBrowser().accessReads;
    return fileBrowser().accessState;
}

bool
DecoderHostAndroid::platformTakeFileAccessRefresh() {
    return std::exchange(fileBrowser().accessRefresh, false);
}

bool
DecoderHostAndroid::platformListRoots(qint64 id, qint64 session) {
    fileBrowser().calls.append(QStringLiteral("roots %1 %2").arg(id).arg(session));
    return fileBrowser().takes;
}

bool
DecoderHostAndroid::platformListFolder(qint64 id, qint64 session, const QString& rootKey, qint64 generation,
                                       const QString& path, const QString& kind, bool showAll) {
    fileBrowser().calls.append(QStringLiteral("folder %1 %2 ").arg(id).arg(session) + rootKey + QLatin1Char(' ')
                               + QString::number(generation) + QLatin1Char(' ') + path + QLatin1Char(' ') + kind
                               + (showAll ? QStringLiteral(" all") : QStringLiteral(" filtered")));
    return fileBrowser().takes;
}

bool
DecoderHostAndroid::platformListMore(qint64 id, qint64 session, qint64 snapshot, int offset) {
    fileBrowser().calls.append(QStringLiteral("more %1 %2 %3 %4").arg(id).arg(session).arg(snapshot).arg(offset));
    return fileBrowser().takes;
}

bool
DecoderHostAndroid::platformCheckHandoff(qint64 id, qint64 session, const QString& rootKey, qint64 generation,
                                         const QString& reference) {
    fileBrowser().calls.append(QStringLiteral("handoff %1 %2 ").arg(id).arg(session) + rootKey + QLatin1Char(' ')
                               + QString::number(generation) + QLatin1Char(' ') + reference);
    return fileBrowser().takes;
}

bool
DecoderHostAndroid::platformRequestFileAccess(qint64 id) {
    // As the shim: without an activity context FileBrowser is never asked.
    if (!fileBrowser().activity) {
        return false;
    }
    fileBrowser().calls.append(QStringLiteral("access %1").arg(id));
    return fileBrowser().takes;
}

void
DecoderHostAndroid::platformCancelFileRequest(qint64 id) {
    fileBrowser().calls.append(QStringLiteral("cancel %1").arg(id));
}

void
DecoderHostAndroid::platformCloseFileSession(qint64 session) {
    fileBrowser().calls.append(QStringLiteral("close %1").arg(session));
}

QString
DecoderHostAndroid::platformPollFileBrowser() {
    PlatformFileBrowser& browser = fileBrowser();
    if (browser.records.isEmpty()) {
        return QString();
    }
    if (!browser.grantWithNextRecord.isEmpty()) {
        browser.accessState = std::exchange(browser.grantWithNextRecord, QString());
        browser.accessRefresh = true;
    }
    return browser.records.takeFirst();
}

/* The sign-in form's calls out are JNI only (decoder_host_android.cpp); the way a fill comes back in is real. */
void
DecoderHostAndroid::signInAutofillBegin(int) {}

void
DecoderHostAndroid::signInAutofillField(int, int, const QRect&, bool, bool, const QString&) {}

void
DecoderHostAndroid::signInAutofillRequest(int, int, const QRect&) {}

void
DecoderHostAndroid::signInAutofillCommit(int, const QString&, const QString&) {}

void
DecoderHostAndroid::signInAutofillEnd(int) {}

/* So are the saved password's (#1160), and the way its answers come back in is real as well. */
bool
DecoderHostAndroid::savedPasswordSupported() const {
    return false;
}

bool
DecoderHostAndroid::savedPasswordExists() const {
    return false;
}

void
DecoderHostAndroid::loadSavedPassword(int, const QString&) {}

void
DecoderHostAndroid::savePassword(int, const QString&, const QString&) {}

bool
DecoderHostAndroid::forgetSavedPassword() {
    return true;
}
} // namespace dsd_android

static int failures;

static void
check(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", why);
        ++failures;
    }
}

/*
 * A restore must not replace the configuration under an engine (#580). engineBusy() asks the service and the engine
 * atomic directly: ui_load asks before the host's first poll, when the published phase still says Idle, and a refresh
 * would deliver a pending USB attachment, which can start a session.
 */
static void
check_engine_busy() {
    using dsd_android::DecoderHostAndroid;

    struct Case {
        const char* state;
        bool engine;
        bool busy;
        const char* why;
    };

    static const Case kCases[] = {
        {"STARTING", false, true, "a service still configuring the engine is busy"},
        {"RUNNING", false, true, "a running service whose engine has not entered its loop is busy"},
        {"RUNNING", true, true, "a running engine is busy"},
        {"STOPPING", false, true, "a stopping service is busy"},
        {"IDLE", true, true, "an engine still running under an idle service is busy"},
        {"IDLE", false, false, "an idle service with no engine is idle"},
        {"", false, true, "a service state that could not be read counts as busy"},
    };
    DecoderHostAndroid host;
    lifecycleReads = 0;
    hostRefreshes = 0;
    for (const Case& c : kCases) {
        service_state() = c.state;
        running = c.engine;
        check(host.engineBusy() == c.busy, c.why);
    }
    check(lifecycleReads == 0 && hostRefreshes == 0, "asking whether the engine is busy never refreshes the host");
    check(host.sessionState() == dsd_qt::DecoderHost::Idle, "asking whether the engine is busy publishes no phase");
    check(dsd_android::engine_busy(nullptr, false), "a failed service state read counts as busy");
    service_state() = "IDLE";
    running = false;
}

/* #786 B2: every start status but a handover is the attempt's own failure, worded for the user; a handover starts. */
static void
check_start_status_mapping() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;

    struct Case {
        int status;
        const char* text;
    };

    static const Case kCases[] = {
        {kStartCallFailed, "DSD-neo could not ask Android to start listening."},
        {kStartNotAllowed, "Android did not let DSD-neo start listening while it was in the background. Open DSD-neo "
                           "and try again."},
        {kStartIllegalState, "Android would not let DSD-neo start listening just now. Try again."},
        {kStartSecurity, "Android did not let DSD-neo start listening because a permission it needs is missing."},
        {kStartNoService, "Android could not find the part of DSD-neo that listens."},
        {kStartUnexpected, "Android could not start DSD-neo listening. Try again."},
        {7, "Android did not let DSD-neo start listening. Try again."},
        {kStartNoContext, "No Android context"},
        {kStartBadArguments, "Could not marshal arguments"},
    };
    QStringList texts;
    for (const Case& c : kCases) {
        DecoderHostAndroid host;
        startDispatches = 0;
        nowMs = 500000;
        retained_record() = {{"sessionId", 130}, {"state", "IDLE"}};
        running = false;
        host.refresh();
        startDispatchStatus = c.status;
        const bool started = host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")});
        startDispatchStatus = kStartHandedOver;
        check(!started && startDispatches == 0, "a start that was not handed over fails at once");
        check(host.sessionState() == DecoderHost::Failed && host.failureText() == QString::fromUtf8(c.text),
              "it shows the status's own text");
        check(host.inputFailureKind() == 0 && !host.startSuperseded(), "with no kind the UI words, and no supersede");
        check(lastHostDiagnostic.endsWith(QStringLiteral("(status %1)").arg(c.status)), "the status is logged");
        texts.append(host.failureText());
        host.stop();
        check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(), "Dismiss clears it");
        check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")})
                  && host.sessionState() == DecoderHost::Starting && startDispatches == 1,
              "a handover starts");
    }
    texts.removeDuplicates();
    check(texts.size() == static_cast<qsizetype>(sizeof(kCases) / sizeof(kCases[0])), "each status has its own text");
    retained_record() = QJsonObject();
}

/* #786: a start with an expectation carries it to the service and is superseded, never failed, by a user stop since
 * the expectation was read: at once when the host reads it moved, later when the service's record says so. */
static void
check_start_expectation() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    const QStringList argv{QStringLiteral("-i"), QStringLiteral("rtl:0")};
    DecoderHostAndroid host;
    int supersededSignals = 0;
    QObject::connect(&host, &DecoderHost::startSupersededChanged, [&supersededSignals] { ++supersededSignals; });
    qint64 session = 140;
    /* The service ends the attempt the host follows, cancelled, in a session of its own. */
    const auto endAttempt = [&host, &session] {
        retained_record() = {{"sessionId", ++session},
                             {"state", "IDLE"},
                             {"reason", kRunCancelled},
                             {"attemptId", static_cast<qint64>(lastStartAttempt)}};
        nowMs += 250;
        host.refresh();
        check(host.sessionState() == DecoderHost::Idle, "the attempt ends");
    };
    retirements.clear();
    serviceTookAttempt = false;
    startDispatches = 0;
    nowMs = 600000;
    roaming().stopGeneration = 5;
    retained_record() = {{"sessionId", session}, {"state", "IDLE"}};
    running = false;
    host.refresh();

    int reads = roaming().generationReads;
    check(host.start(argv) && lastStartExpectation == -1 && lastStartEpochExpectation == -1,
          "a manual start carries no expectation");
    check(roaming().generationReads == reads, "and reads no stop generation");
    endAttempt();
    /* A negative expectation is a read that failed, never "no expectation": a start error, with nothing sent. */
    int dispatchedBefore = startDispatches;
    check(!host.startWithStopExpectation(argv, -7, 0), "a negative expectation is refused");
    check(startDispatches == dispatchedBefore && roaming().generationReads == reads && !host.startSuperseded(),
          "before anything reaches the service, and not as a supersede");
    check(host.sessionState() == DecoderHost::Failed
              && host.failureText() == DecoderHost::stopGenerationUnreadableText() && host.inputFailureKind() == 0,
          "it shows its start error");
    host.stop();
    check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(), "Dismiss clears it");

    /* A generation read that fails at the start is a user stop: fail-safe. */
    roaming().stopGeneration = -1;
    dispatchedBefore = startDispatches;
    check(!host.startWithStopExpectation(argv, 5, 0) && host.startSuperseded() && startDispatches == dispatchedBefore,
          "a start whose generation cannot be read is superseded");
    check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(), "and is no failure");
    roaming().stopGeneration = 5;
    reads = roaming().generationReads;

    check(host.startWithStopExpectation(argv, 5, 0), "a start whose generation still holds is handed over");
    check(lastStartExpectation == 5 && lastStartEpochExpectation == 0 && roaming().generationReads == reads + 1,
          "it carries its expectations, read against the generation once");
    check(host.sessionState() == DecoderHost::Starting && !host.startSuperseded(), "it starts");
    endAttempt();
    check(!host.startSuperseded(), "a cancelled end alone is not superseded");

    /* A user stop after Qt's read: the host refuses the start itself. */
    supersededSignals = 0;
    roaming().stopGeneration = 6;
    const int dispatched = startDispatches;
    const int retired = retirements.size();
    check(!host.startWithStopExpectation(argv, 5, 0), "a start a user stop superseded is refused");
    check(startDispatches == dispatched && retirements.size() == retired, "nothing reaches the service");
    check(host.startSuperseded() && supersededSignals == 1, "it reads superseded, announced once");
    check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty() && host.inputFailureKind() == 0,
          "and is no failure");
    check(host.start(argv) && !host.startSuperseded() && supersededSignals == 2, "the next start clears it");
    endAttempt();

    /* A user stop the service saw first: its record of the attempt says superseded, set before the Idle edge. */
    check(host.startWithStopExpectation(argv, 6, 0), "a start handed over");
    const uint64_t attempt = lastStartAttempt;
    bool supersededAtIdle = false;
    const auto edge = QObject::connect(&host, &DecoderHost::sessionStateChanged, [&host, &supersededAtIdle] {
        if (host.sessionState() == DecoderHost::Idle) {
            supersededAtIdle = host.startSuperseded();
        }
    });
    const QJsonObject superseded = {{"sessionId", ++session},
                                    {"state", "IDLE"},
                                    {"reason", kRunCancelled},
                                    {"attemptId", static_cast<qint64>(attempt)},
                                    {"superseded", true}};
    retained_record() = superseded;
    nowMs += 250;
    host.refresh();
    QObject::disconnect(edge);
    check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty() && host.inputFailureKind() == 0,
          "the superseded attempt ends idle, with no failure");
    check(host.startSuperseded() && supersededAtIdle, "and reads superseded by the time it is idle");
    nowMs += 3000;
    host.refresh();
    check(host.sessionState() == DecoderHost::Idle && host.startSuperseded(), "and stays so");

    /* Another attempt's superseded record is none of this one's. */
    check(host.startWithStopExpectation(argv, 6, 0), "another start");
    nowMs += 250;
    host.refresh();
    check(!host.startSuperseded() && host.sessionState() == DecoderHost::Starting,
          "the old attempt's superseded record leaves the new start alone");
    endAttempt();
    roaming().stopGeneration = 0;
    retained_record() = QJsonObject();
}

/* #786: a roam the user cancelled retires its start. A retirement that wins (undelivered or configuring) leaves the
 * session stopped with no failure, however long after; one that lost (it runs) leaves the run on screen. */
static void
check_roam_attempt_retirement() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    const QStringList argv{QStringLiteral("-i"), QStringLiteral("rtl:0")};
    roaming().stopGeneration = 3;
    {
        DecoderHostAndroid host;
        retirements.clear();
        check(host.retireRoamAttempt() && retirements.isEmpty(), "with no roam start there is nothing that could run");
    }
    for (const bool configuring : {false, true}) {
        DecoderHostAndroid host;
        retirements.clear();
        serviceTookAttempt = false;
        nowMs = 700000;
        // The previous session's record names its own attempt, as every record since #782 does.
        retained_record() = {{"sessionId", 150}, {"state", "IDLE"}, {"attemptId", qint64(1)}};
        running = false;
        host.refresh();
        check(host.startWithStopExpectation(argv, 3, 0), "the roam start is handed over");
        const uint64_t attempt = lastStartAttempt;
        if (configuring) {
            retained_record() = {
                {"sessionId", 151}, {"state", "STARTING"}, {"reason", kRunPending}, {"attemptId", (qint64)attempt}};
            nowMs += 250;
            host.refresh();
        }
        check(host.retireRoamAttempt(), "a retirement before the commit wins");
        check(!retirements.isEmpty() && retirements.last() == attempt, "it retires the roam's attempt");
        check(host.sessionState() == DecoderHost::Stopping, "the start winds down");
        if (configuring) {
            nowMs += 250;
            host.refresh();
            check(host.sessionState() == DecoderHost::Stopping, "while the service still configures it");
            retained_record() = {
                {"sessionId", 151}, {"state", "IDLE"}, {"reason", kRunCancelled}, {"attemptId", (qint64)attempt}};
        }
        nowMs += 250;
        host.refresh();
        check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(), "to Idle");
        nowMs += 5000;
        host.refresh();
        check(host.sessionState() == DecoderHost::Idle && host.inputFailureKind() == 0 && host.failureText().isEmpty(),
              "and no start grace brings a failure back");
        check(host.retireRoamAttempt() && retirements.size() == 2, "a second call has nothing left to retire");
    }
    {
        DecoderHostAndroid host;
        retirements.clear();
        nowMs = 710000;
        retained_record() = {{"sessionId", 160}, {"state", "IDLE"}};
        running = false;
        host.refresh();
        check(host.startWithStopExpectation(argv, 3, 0), "a roam start");
        const uint64_t attempt = lastStartAttempt;
        retained_record() = {
            {"sessionId", 161}, {"state", "RUNNING"}, {"reason", kRunPending}, {"attemptId", (qint64)attempt}};
        running = true;
        nowMs += 250;
        host.refresh();
        serviceTookAttempt = true;
        check(!host.retireRoamAttempt(), "a retirement after the commit loses");
        serviceTookAttempt = false;
        check(host.sessionState() == DecoderHost::Running, "and the run stays on screen");

        /* A manual start replaces the roam's: nothing of the roam is left to retire. */
        host.stop();
        retained_record() = {{"sessionId", 161}, {"state", "IDLE"}, {"reason", kRunCancelled}};
        running = false;
        host.refresh();
        check(host.start(argv), "a manual start");
        const int calls = retirements.size();
        check(host.retireRoamAttempt() && retirements.size() == calls, "leaves no roam start to retire");

        /* A roam start that ran, then a later roam start refused before it began: the finished one is not retired. */
        retained_record() = {{"sessionId", 162},
                             {"state", "IDLE"},
                             {"reason", kRunCancelled},
                             {"attemptId", static_cast<qint64>(lastStartAttempt)}};
        host.refresh();
        check(host.startWithStopExpectation(argv, 3, 0), "another roam start");
        retained_record() = {{"sessionId", 163},
                             {"state", "RUNNING"},
                             {"reason", kRunPending},
                             {"attemptId", static_cast<qint64>(lastStartAttempt)}};
        running = true;
        host.refresh();
        host.stopForSwitch();
        retained_record() = {{"sessionId", 163},
                             {"state", "IDLE"},
                             {"reason", kRunCancelled},
                             {"attemptId", static_cast<qint64>(lastStartAttempt)}};
        running = false;
        host.refresh();
        roaming().stopGeneration = 4;
        check(!host.startWithStopExpectation(argv, 3, 0) && host.startSuperseded(),
              "the next roam start is superseded");
        const int before = retirements.size();
        serviceTookAttempt = true;
        check(host.retireRoamAttempt() && retirements.size() == before,
              "and a retirement after it finds no stale roam attempt to call committed");
        serviceTookAttempt = false;
        roaming().stopGeneration = 3;
    }
    roaming().stopGeneration = 0;
    retained_record() = QJsonObject();
    running = false;
}

/* #786: a roam's START the service turned away unrecorded (it found the service busy; DecoderService rejects a
 * superseded START silently then) settles as the user's stop when its start grace runs out, never as undelivered. A
 * START whose generation still holds keeps the undelivered failure. */
static void
check_busy_superseded_start() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    const QStringList argv{QStringLiteral("-i"), QStringLiteral("rtl:0")};
    /* 0: nothing moved; 1: a user stop; 2: the app left the foreground. */
    for (const int moved : {1, 2, 0}) {
        const bool stopped = moved != 0;
        DecoderHostAndroid host;
        retirements.clear();
        serviceTookAttempt = false;
        roaming().stopGeneration = 8;
        roaming().epoch = 3;
        nowMs = 730000;
        retained_record() = {{"sessionId", 200}, {"state", "IDLE"}, {"attemptId", qint64(1)}};
        running = false;
        host.refresh();
        check(host.startWithStopExpectation(argv, 8, 3), "the roam start is handed over");
        if (moved == 1) {
            roaming().stopGeneration = 9;
        } else if (moved == 2) {
            roaming().epoch = 4;
        }
        for (uint64_t waited = 250; waited <= 2000; waited += 250) {
            nowMs = 730000 + waited;
            host.refresh();
        }
        if (stopped) {
            check(host.inputFailureKind() == 0 && host.failureText().isEmpty() && host.startSuperseded(),
                  "a superseded start the service never recorded is the user's stop, not undelivered");
            check(host.sessionState() == DecoderHost::Idle || host.sessionState() == DecoderHost::Stopping,
                  "and it winds down");
            nowMs += 250;
            host.refresh();
            check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty() && host.startSuperseded(),
                  "to Idle");
            nowMs += 5000;
            host.refresh();
            check(host.sessionState() == DecoderHost::Idle && host.inputFailureKind() == 0, "and stays there");
        } else {
            check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptUndelivered
                      && !host.startSuperseded(),
                  "one whose generation held is still undelivered");
        }
    }
    roaming().stopGeneration = 0;
    roaming().epoch = 0;
    retained_record() = QJsonObject();
}

/* #786 r2: a roam's start is fenced on the foreground epoch as on the stop generation. Moved before the handover: it is
 * refused superseded, nothing sent; a negative one is a start error. Moved as Android refuses the START (it refuses a
 * foreground service start from the background): superseded too, never the refusal's failure card. A refusal with
 * nothing moved is the failure it always was. */
static void
check_roam_foreground_fence() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    const QStringList argv{QStringLiteral("-i"), QStringLiteral("rtl:0")};
    DecoderHostAndroid host;
    nowMs = 740000;
    roaming().stopGeneration = 2;
    roaming().epoch = 6;
    retained_record() = {{"sessionId", 210}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    const int sent = startDispatches;
    check(!host.startWithStopExpectation(argv, 2, -1) && startDispatches == sent && !host.startSuperseded()
              && host.sessionState() == DecoderHost::Failed
              && host.failureText() == DecoderHost::stopGenerationUnreadableText(),
          "fence: an unreadable epoch is a start error, nothing sent");
    host.stop();
    check(!host.startWithStopExpectation(argv, 2, 5) && startDispatches == sent && host.startSuperseded()
              && host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(),
          "fence: the epoch moved since the switch: superseded, nothing sent, no failure");
    check(host.startWithStopExpectation(argv, 2, 6) && lastStartEpochExpectation == 6 && !host.startSuperseded(),
          "fence: the epoch the switch was decided in goes with the START");
    retained_record() = {{"sessionId", 211},
                         {"state", "IDLE"},
                         {"reason", kRunCancelled},
                         {"attemptId", static_cast<qint64>(lastStartAttempt)}};
    nowMs += 250;
    host.refresh();
    /* 0: nothing moved; 1: the app left the foreground; 2: a user stop, as the START was refused. */
    for (const int moved : {1, 2, 0}) {
        startDispatchStatus = kStartNotAllowed;
        startDispatchHook = [moved] {
            if (moved == 1) {
                roaming().epoch = 7;
            } else if (moved == 2) {
                roaming().stopGeneration = 3;
            }
        };
        const bool started = host.startWithStopExpectation(argv, 2, 6);
        startDispatchStatus = kStartHandedOver;
        startDispatchHook = nullptr;
        if (moved != 0) {
            check(!started && host.startSuperseded() && host.sessionState() == DecoderHost::Idle
                      && host.failureText().isEmpty() && host.inputFailureKind() == 0,
                  "fence: refused after the app left the foreground or a user stop: superseded, no failure card");
            nowMs += 2500;
            host.refresh();
            check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(), "fence: and stays idle");
            roaming().epoch = 6;
            roaming().stopGeneration = 2;
        } else {
            check(!started && !host.startSuperseded() && host.sessionState() == DecoderHost::Failed
                      && !host.failureText().isEmpty(),
                  "fence: a refusal with nothing moved is still the start's failure");
            host.stop();
        }
    }
    roaming().stopGeneration = 0;
    roaming().epoch = 0;
    retained_record() = QJsonObject();
}

/* #786 r2: a poll can read the native record of a configure that failed before the service decided the start
 * (STARTING, RUN_FAILED). When the service then ends it cancelled (superseded, or the host's retirement), that end is
 * the verdict: Idle, no failure. A start nobody cancelled still fails. */
static void
check_cancel_outranks_native_failure() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    const QStringList argv{QStringLiteral("-i"), QStringLiteral("rtl:0")};
    /* 0: superseded; 1: cancelled (retired); 2: failed. */
    for (const int end : {0, 1, 2}) {
        DecoderHostAndroid host;
        nowMs = 750000;
        roaming().stopGeneration = 1;
        retained_record() = {{"sessionId", 220}, {"state", "IDLE"}};
        running = false;
        host.refresh();
        check(host.startWithStopExpectation(argv, 1, 0), "replay: the roam start is handed over");
        const auto attempt = static_cast<qint64>(lastStartAttempt);
        retained_record() = {{"sessionId", 221},
                             {"state", "STARTING"},
                             {"reason", kRunFailed},
                             {"lastError", "Decoder run failed (-1)"},
                             {"attemptId", attempt}};
        nowMs += 250;
        host.refresh();
        retained_record() = {{"sessionId", 221},
                             {"state", "IDLE"},
                             {"reason", end == 2 ? kRunFailed : kRunCancelled},
                             {"lastError", end == 2 ? "resource-9" : ""},
                             {"attemptId", attempt},
                             {"superseded", end == 0}};
        nowMs += 250;
        host.refresh();
        if (end == 2) {
            check(host.sessionState() == DecoderHost::Failed && !host.failureText().isEmpty(),
                  "replay: a start nobody cancelled fails");
        } else {
            check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty()
                      && host.startSuperseded() == (end == 0),
                  "replay: the service's cancelled end outranks the native failure seen before it");
            nowMs += 3000;
            host.refresh();
            check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(), "replay: and stays idle");
        }
    }
    roaming().stopGeneration = 0;
    retained_record() = QJsonObject();
}

/* #786: a roaming switch is a stop the user did not ask for: the switch call, with stop()'s Stopping at once. */
static void
check_stop_for_switch() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    nowMs = 720000;
    retained_record() = {{"sessionId", 170}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    retained_record() = {{"sessionId", 171}, {"state", "RUNNING"}, {"reason", kRunPending}};
    running = true;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "a run");
    serviceStops = 0;
    roaming().switchStops = 0;
    host.stopForSwitch();
    check(serviceStops == 1 && roaming().switchStops == 1, "the switch stop goes to the service as a switch");
    check(host.sessionState() == DecoderHost::Stopping && phaseAtStopDispatch == DecoderHost::Stopping,
          "and Stopping shows before it is sent");
    check(host.switchStopping(), "the Stopping is the switch's");
    /* Its uploads can keep the service STOPPING for minutes: the user's Stop is still taken through it. */
    retained_record() = {{"sessionId", 171}, {"state", "STOPPING"}, {"reason", kRunPending}};
    host.refresh();
    check(host.sessionState() == DecoderHost::Stopping && host.switchStopping(), "through the switch's drain");
    int changes = 0;
    QObject::connect(&host, &DecoderHost::sessionStateChanged, &host, [&changes] { ++changes; });
    host.stop();
    check(serviceStops == 2 && roaming().switchStops == 1, "the user's Stop during it is sent, as the user's");
    check(host.sessionState() == DecoderHost::Stopping && !host.switchStopping() && changes == 1,
          "and the Stopping on screen is the user's now");
    retained_record() = {{"sessionId", 171}, {"state", "IDLE"}, {"reason", kRunCancelled}};
    running = false;
    host.refresh();
    check(host.sessionState() == DecoderHost::Idle && !host.switchStopping(), "the stop ends");

    /* An ordinary user stop is no switch's: switchStopping() stays false through it. */
    retained_record() = {{"sessionId", 172}, {"state", "RUNNING"}, {"reason", kRunPending}};
    running = true;
    host.refresh();
    host.stop();
    check(host.sessionState() == DecoderHost::Stopping && !host.switchStopping(), "a user stop is not a switch's");

    /* A switch's stop the service never acknowledged shows the run again, and a later Stopping that is no stop's (the
     * receiver ended) is not the switch's. */
    retained_record() = {{"sessionId", 172}, {"state", "IDLE"}, {"reason", kRunCancelled}};
    running = false;
    host.refresh();
    retained_record() = {{"sessionId", 173}, {"state", "RUNNING"}, {"reason", kRunPending}};
    running = true;
    host.refresh();
    host.stopForSwitch();
    check(host.switchStopping(), "a second switch");
    for (int waited = 250; waited <= 2500; waited += 250) {
        nowMs = 720000 + static_cast<uint64_t>(waited);
        host.refresh();
    }
    check(host.sessionState() == DecoderHost::Running && !host.switchStopping(), "its stop expired");
    retained_record() = {{"sessionId", 173},
                         {"state", "RUNNING"},
                         {"reason", kRunPending},
                         {"endCause", kEndDetached},
                         {"receiverSource", kReceiverRtl}};
    host.refresh();
    check(host.sessionState() == DecoderHost::Stopping && !host.switchStopping(),
          "a receiver ending later is not the switch's stop");
    serviceStops = 0;
    roaming().switchStops = 0;
    retained_record() = QJsonObject();
    running = false;
}

/* #786: the stop generation and the foreground epoch are read from the platform at each call, never from a poll. */
static void
check_roaming_reads() {
    dsd_android::DecoderHostAndroid host;
    retained_record() = {{"sessionId", 180}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    const int generationReads = roaming().generationReads;
    const int epochReads = roaming().epochReads;
    host.refresh();
    check(roaming().generationReads == generationReads && roaming().epochReads == epochReads, "a poll reads neither");
    roaming().stopGeneration = 11;
    roaming().epoch = 4;
    check(host.userStopGeneration() == 11 && host.foregroundEpoch() == 4, "each call reads the platform");
    roaming().stopGeneration = 12;
    roaming().epoch = 5;
    check(host.userStopGeneration() == 12 && host.foregroundEpoch() == 5, "with no poll in between");
    check(roaming().generationReads == generationReads + 2 && roaming().epochReads == epochReads + 2,
          "one platform read per call");
    roaming().stopGeneration = -1;
    check(host.userStopGeneration() == -1, "a failed read is negative");
    roaming().stopGeneration = 0;
    roaming().epoch = 0;
    retained_record() = QJsonObject();
}

/* #786: LocationStream's record, polled on refresh() while the feed is started, reaches the UI once per change, its
 * age turned into a time on the host's monotonic clock; a record that does not read is ignored. */
static void
check_location_stream() {
    dsd_android::DecoderHostAndroid host;
    QList<QVariantMap> updates;
    QObject::connect(&host, &dsd_qt::DecoderHost::locationStreamUpdate,
                     [&updates](const QVariantMap& record) { updates.append(record); });
    roaming() = PlatformRoaming();
    const QString fix = QStringLiteral("{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\","
                                       "\"elapsedRealtimeNanos\":987654321012345,\"lat\":10.0,\"lon\":20.0,"
                                       "\"accuracyM\":8.5,\"ageMs\":%1}");
    roaming().streamRecord = fix.arg(1500);
    nowMs = 800000;
    retained_record() = {{"sessionId", 190}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    check(roaming().streamPolls == 0 && updates.isEmpty(), "the feed is not polled before it is started");

    host.startLocationStream();
    check(roaming().streamStarts == 1, "starting it starts LocationStream");
    host.refresh();
    check(roaming().streamPolls == 1 && updates.size() == 1, "a poll reports its record");
    const QVariantMap first = updates.value(0);
    check(first.value("generation").toLongLong() == 2 && first.value("state").toString() == QStringLiteral("ok")
              && first.value("hasFix").toBool() && first.value("provider").toString() == QStringLiteral("gps")
              && first.value("measurementNs").toLongLong() == 987654321012345LL,
          "with its generation, state and the fix's identity");
    check(qAbs(first.value("lat").toDouble() - 10.0) < 1e-9 && qAbs(first.value("lon").toDouble() - 20.0) < 1e-9
              && qAbs(first.value("accuracyM").toDouble() - 8.5) < 1e-9,
          "and its position and accuracy");
    check(first.value("fixAtMs").toLongLong() == 800000 - 1500, "fixAtMs is the poll's monotonic time less the age");

    nowMs = 800250;
    roaming().streamRecord = fix.arg(1750);
    host.refresh();
    check(updates.size() == 1, "the same fix polled again, older, is no news");

    const QStringList malformed = {
        QStringLiteral("not json"),
        QStringLiteral("{\"state\":\"ok\"}"),
        QStringLiteral("{\"generation\":\"2\",\"state\":\"ok\"}"),
        QStringLiteral("{\"generation\":2.5,\"state\":\"ok\"}"),
        QStringLiteral("{\"generation\":-1,\"state\":\"ok\"}"),
        QStringLiteral("{\"generation\":2,\"state\":\"lost\"}"),
        QStringLiteral("{\"generation\":2}"),
        QStringLiteral("{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\"}"),
        QStringLiteral("{\"generation\":2,\"state\":\"ok\",\"provider\":\"\",\"elapsedRealtimeNanos\":5,\"lat\":10.0,"
                       "\"lon\":20.0,\"accuracyM\":8.5,\"ageMs\":1}"),
        QStringLiteral(
            "{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":0,\"lat\":10.0,"
            "\"lon\":20.0,\"accuracyM\":8.5,\"ageMs\":1}"),
        QStringLiteral("{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":\"5\","
                       "\"lat\":10.0,\"lon\":20.0,\"accuracyM\":8.5,\"ageMs\":1}"),
        QStringLiteral(
            "{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":5,\"lat\":90.5,"
            "\"lon\":20.0,\"accuracyM\":8.5,\"ageMs\":1}"),
        QStringLiteral(
            "{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":5,\"lat\":10.0,"
            "\"lon\":-180.5,\"accuracyM\":8.5,\"ageMs\":1}"),
        QStringLiteral(
            "{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":5,\"lat\":10.0,"
            "\"lon\":20.0,\"accuracyM\":0,\"ageMs\":1}"),
        QStringLiteral(
            "{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":5,\"lat\":10.0,"
            "\"lon\":20.0,\"accuracyM\":-3.0,\"ageMs\":1}"),
        QStringLiteral(
            "{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":5,\"lat\":10.0,"
            "\"lon\":20.0,\"accuracyM\":8.5,\"ageMs\":1.5}"),
        QStringLiteral(
            "{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":5,\"lat\":10.0,"
            "\"lon\":20.0,\"accuracyM\":8.5}"),
        QStringLiteral(
            "{\"generation\":2,\"state\":\"ok\",\"provider\":\"gps\",\"elapsedRealtimeNanos\":5,\"lat\":10.0,"
            "\"lon\":20.0,\"accuracyM\":null,\"ageMs\":1}"),
    };
    for (const QString& record : malformed) {
        roaming().streamRecord = record;
        nowMs += 250;
        host.refresh();
        QVariantMap ignored;
        check(!dsd_android::location_stream_update(QJsonDocument::fromJson(record.toUtf8()).object(), 0, &ignored)
                  && ignored.isEmpty(),
              "a record that does not read is refused");
    }
    check(updates.size() == 1, "and none reaches the UI");
    roaming().streamRecord = fix.arg(2000);
    nowMs += 250;
    host.refresh();
    check(updates.size() == 1, "nor does one in between make the same fix news");

    roaming().streamRecord = fix.arg(10).replace(QStringLiteral("987654321012345"), QStringLiteral("987664321012345"));
    host.refresh();
    check(updates.size() == 2 && updates.last().value("measurementNs").toLongLong() == 987664321012345LL
              && updates.last().value("fixAtMs").toLongLong() == static_cast<qint64>(nowMs) - 10,
          "a new fix is news");

    roaming().streamRecord = QStringLiteral("{\"generation\":2,\"state\":\"locationOff\"}");
    host.refresh();
    check(updates.size() == 3 && updates.last().value("state").toString() == QStringLiteral("locationOff")
              && !updates.last().value("hasFix").toBool() && !updates.last().contains(QStringLiteral("provider"))
              && !updates.last().contains(QStringLiteral("fixAtMs")),
          "a state with no fix is news, with no fix fields");
    roaming().streamRecord = QStringLiteral("{\"generation\":2,\"state\":\"locationOff\",\"provider\":null,"
                                            "\"lat\":null}");
    host.refresh();
    check(updates.size() == 3, "null fix fields are no fix");

    /* Stopped by the Activity: the poll answers null, and the next record is news whatever it says. */
    const QString off = roaming().streamRecord;
    roaming().streamRecord.clear();
    host.refresh();
    roaming().streamRecord = off;
    host.refresh();
    check(updates.size() == 4, "after a null poll the same record is reported again");

    host.stopLocationStream();
    const int polls = roaming().streamPolls;
    host.refresh();
    check(roaming().streamStops == 1 && roaming().streamPolls == polls, "a stopped feed is not polled");
    host.startLocationStream();
    host.refresh();
    check(roaming().streamStarts == 2 && updates.size() == 5, "a feed started again reports its record again");

    /* The update comes after the tick's session record is applied: a slot sees this tick's phase. */
    int phaseAtUpdate = -1;
    const auto seen = QObject::connect(
        &host, &dsd_qt::DecoderHost::locationStreamUpdate,
        [&host, &phaseAtUpdate](const QVariantMap&) { phaseAtUpdate = static_cast<int>(host.sessionState()); });
    retained_record() = {{"sessionId", 191}, {"state", "RUNNING"}, {"reason", dsd_android::kRunPending}};
    running = true;
    roaming().streamRecord = fix.arg(5);
    host.refresh();
    QObject::disconnect(seen);
    check(updates.size() == 6 && phaseAtUpdate == dsd_qt::DecoderHost::Running,
          "the update's slot sees the session the same tick published");
    check(host.holdsStreamRecord(), "a running feed keeps its last record to compare the next one with");
    running = false;
    host.stopLocationStream();
    check(!host.holdsStreamRecord(), "a stopped feed keeps no record, so no coordinates");
    roaming() = PlatformRoaming();
    retained_record() = QJsonObject();
}

/*
 * #782: a location prompt Android closed unanswered comes back as a "cancelled" record. It must reach the UI as
 * locationCancelled, never as a locationResult, which the RadioReference lookup and the site chooser would show as a
 * failed lookup.
 */
static void
check_location_record() {
    dsd_android::DecoderHostAndroid host;
    QList<qint64> cancels;
    QList<QString> results;
    QObject::connect(&host, &dsd_qt::DecoderHost::locationCancelled, &host,
                     [&cancels](qint64 id) { cancels.append(id); });
    QObject::connect(&host, &dsd_qt::DecoderHost::locationResult, &host,
                     [&results](qint64 id, bool fixOk, double, double, double, qint64, bool geocodeOk,
                                const QString& postal, const QString&, const QString& error) {
                         results.append(QString::number(id) + (fixOk ? QStringLiteral(" 1 ") : QStringLiteral(" 0 "))
                                        + (geocodeOk ? QStringLiteral("1 ") : QStringLiteral("0 ")) + postal
                                        + QLatin1Char(' ') + error);
                     });

    dsd_android::deliver_location_record(host, QJsonObject());
    check(cancels.isEmpty() && results.isEmpty(), "no record pending delivers nothing");

    QJsonObject cancelled{{QStringLiteral("id"), 7},
                          {QStringLiteral("fixOk"), false},
                          {QStringLiteral("geocodeOk"), false},
                          {QStringLiteral("postalCode"), QString()},
                          {QStringLiteral("countryCode"), QString()},
                          {QStringLiteral("error"), QString()},
                          {QStringLiteral("cancelled"), true}};
    dsd_android::deliver_location_record(host, cancelled);
    check(cancels == QList<qint64>{7}, "a cancelled record delivers locationCancelled with its id");
    check(results.isEmpty(), "a cancelled record is never delivered as a failed lookup");

    QJsonObject denied = cancelled;
    denied.insert(QStringLiteral("id"), 8);
    denied.insert(QStringLiteral("cancelled"), false);
    denied.insert(QStringLiteral("error"), QStringLiteral("Location permission denied; use Browse."));
    dsd_android::deliver_location_record(host, denied);
    QJsonObject fix{{QStringLiteral("id"), 9},
                    {QStringLiteral("fixOk"), true},
                    {QStringLiteral("geocodeOk"), true},
                    {QStringLiteral("postalCode"), QStringLiteral("52401")},
                    {QStringLiteral("countryCode"), QStringLiteral("US")},
                    {QStringLiteral("error"), QString()}};
    dsd_android::deliver_location_record(host, fix);
    check(cancels == QList<qint64>{7}, "a denial or a fix is not a cancel");
    check(results
              == QList<QString>{QStringLiteral("8 0 0  Location permission denied; use Browse."),
                                QStringLiteral("9 1 1 52401 ")},
          "a denial and a fix, and a record with no cancelled field, are delivered as results");
}

namespace {
/* The Android host, keeping the Download-folder rows it is asked to discard (#829). */
class PickerHost : public dsd_android::DecoderHostAndroid {
  public:
    PickerHost() {
        QObject::connect(this, &DecoderHost::documentPicked, this,
                         [this](qint64 id, const QString& reference, const QString& name, bool inDownloads) {
                             // Joined, not arg()ed: a reference's own %XX escapes are not placeholders.
                             answers.append(QStringLiteral("picked ") + QString::number(id) + QLatin1Char(' ')
                                            + reference + QLatin1Char(' ') + name
                                            + (inDownloads ? QStringLiteral(" 1") : QStringLiteral(" 0")));
                         });
        QObject::connect(this, &DecoderHost::documentPickCancelled, this,
                         [this](qint64 id) { answers.append(QStringLiteral("cancelled %1").arg(id)); });
        QObject::connect(this, &DecoderHost::documentPickUnavailable, this, [this](qint64 id, const QString& reason) {
            answers.append(QStringLiteral("unavailable %1 %2").arg(id).arg(reason));
        });
    }

    void
    discardPendingDownload(const QString& reference) override {
        discarded.append(reference);
    }

    QStringList answers;
    QStringList discarded;
};

// The issue's reference: a mixed-case authority and escapes, which must reach the signal unchanged (#829 B1).
QString
picked_uri() {
    return QStringLiteral("content://com.Example.Provider/document/primary%3ADownload%2Fa%20b.csv");
}

// A Download-folder row.
QString
row_uri() {
    return QStringLiteral("content://media/external/downloads/42");
}

QString
picked_record(qint64 id, const QString& uri, bool downloads) {
    return QStringLiteral(R"({"id":%1,"kind":"picked","uri":"%2","name":"a b.csv","downloads":%3})")
        .arg(id)
        .arg(uri, downloads ? QStringLiteral("true") : QStringLiteral("false"));
}
} // namespace

/*
 * #829: a DocumentPicker record answers the live request only, once; a record for any other request is dropped, and a
 * Download-folder row in one is discarded, as nothing will write it. Malformed records and unknown kinds change
 * nothing.
 */
static void
check_document_pick_record() {
    PickerHost host;
    qint64 live = 5;
    // Android's org.json escapes '/' as "\/"; the reference still arrives as it was.
    dsd_android::deliver_document_pick_record(
        host, live, picked_record(5, picked_uri().replace(QLatin1Char('/'), QStringLiteral("\\/")), false));
    check(host.answers == QStringList{QStringLiteral("picked 5 ") + picked_uri() + QStringLiteral(" a b.csv 0")},
          "the live request's pick reaches documentPicked with its reference unchanged");
    check(live == 0, "an answered request is no longer live");
    dsd_android::deliver_document_pick_record(host, live, picked_record(5, picked_uri(), false));
    check(host.answers.size() == 1, "a request is answered once");

    live = 6;
    for (const QString& junk :
         {QStringLiteral("{"), QString(), QStringLiteral("[]"), QStringLiteral(R"({"id":6,"kind":"maybe"})"),
          QStringLiteral(R"({"id":"6","kind":"cancelled"})"), QStringLiteral(R"({"id":6.5,"kind":"cancelled"})"),
          QStringLiteral(R"({"kind":"cancelled"})"),
          QStringLiteral(R"({"id":6,"kind":"picked","name":"x","downloads":false})"),
          QStringLiteral(R"({"id":6,"kind":"picked","uri":"content://x/y","name":"x"})"),
          QStringLiteral(R"({"id":6,"kind":"unavailable"})")}) {
        dsd_android::deliver_document_pick_record(host, live, junk);
    }
    check(host.answers.size() == 1 && live == 6 && host.discarded.isEmpty(),
          "malformed records and unknown kinds change nothing");

    dsd_android::deliver_document_pick_record(host, live, picked_record(4, row_uri(), true));
    dsd_android::deliver_document_pick_record(host, live, picked_record(4, picked_uri(), false));
    dsd_android::deliver_document_pick_record(host, live, QStringLiteral(R"({"id":4,"kind":"cancelled"})"));
    check(host.answers.size() == 1 && live == 6, "another request's records are dropped");
    check(host.discarded == QStringList{row_uri()}, "a dropped Download-folder row is discarded, and nothing else");

    dsd_android::deliver_document_pick_record(host, live,
                                              QStringLiteral(R"({"id":6,"kind":"unavailable","reason":"noPicker"})"));
    live = 7;
    dsd_android::deliver_document_pick_record(host, live, QStringLiteral(R"({"id":7,"kind":"cancelled"})"));
    live = 8;
    dsd_android::deliver_document_pick_record(host, live, picked_record(8, row_uri(), true));
    check(host.answers
              == QStringList{QStringLiteral("picked 5 ") + picked_uri() + QStringLiteral(" a b.csv 0"),
                             QStringLiteral("unavailable 6 noPicker"), QStringLiteral("cancelled 7"),
                             QStringLiteral("picked 8 ") + row_uri() + QStringLiteral(" a b.csv 1")},
          "unavailable, cancelled and a Download-folder pick reach their signals");
    dsd_android::deliver_document_pick_record(host, live, picked_record(8, row_uri(), true));
    check(host.discarded == QStringList({row_uri(), row_uri()}),
          "with no request live, a Download-folder row is discarded");
}

/*
 * #829: the Android host's requests. Every answer comes after the request returned: DocumentPicker's records through
 * refresh(), in order, and the host's own (a replaced request, a platform that could not take one) queued.
 */
static void
check_document_requests() {
    picker() = PlatformPicker();
    PickerHost host;
    check(host.documentPickerSupported() && host.property("documentPickerSupported").toBool(),
          "QML asks the Android host for documents");

    const qint64 open = host.requestOpenDocument();
    const qint64 save = host.requestSaveDocument(QStringLiteral("calls.zip"), QStringLiteral("application/zip"));
    check(open > 0 && save > open, "each request takes a new id");
    check(picker().opened == QList<qint64>{open}
              && picker().saved == QStringList{QString::number(save) + QStringLiteral(" calls.zip application/zip")},
          "both requests reach the platform with their id, name and type");
    check(host.answers.isEmpty(), "nothing is answered inside a request");
    check(picker().cancelled == QList<qint64>{open}, "the replaced request is cancelled on the platform too");
    QCoreApplication::processEvents();
    check(host.answers == QStringList{QStringLiteral("cancelled %1").arg(open)},
          "the replaced request is answered cancelled, queued");
    picker().cancelled.clear();

    picker().records =
        QStringList{QStringLiteral(R"({"id":%1,"kind":"cancelled"})").arg(open), picked_record(save, row_uri(), true),
                    QStringLiteral(R"({"id":%1,"kind":"unavailable","reason":"failed"})").arg(save)};
    host.refresh();
    check(picker().records.isEmpty(), "refresh() reads every record waiting");
    check(host.answers
              == QStringList{QStringLiteral("cancelled %1").arg(open),
                             QStringLiteral("picked %1 ").arg(save) + row_uri() + QStringLiteral(" a b.csv 1")},
          "the live request's first record answers it; the replaced request's own cancel is not a second answer");
    check(host.discarded.isEmpty(), "an answered row is the flow's to write");

    host.answers.clear();
    const qint64 cancelled = host.requestOpenDocument();
    host.cancelDocumentRequest(cancelled + 1);
    host.cancelDocumentRequest(cancelled);
    host.cancelDocumentRequest(cancelled);
    check(picker().cancelled == QList<qint64>{cancelled}, "only the live request's cancel reaches the platform");
    picker().records = QStringList{picked_record(cancelled, row_uri(), true)};
    host.refresh();
    QCoreApplication::processEvents();
    check(host.answers.isEmpty() && host.discarded == QStringList{row_uri()},
          "a cancelled request is never answered, and its Download-folder row is discarded");

    /* Without an activity context (or a JNI call that failed) nothing will answer: "failed", queued. One replaced
     * before that answer runs gets only the cancel. */
    picker().takes = false;
    const qint64 refused = host.requestOpenDocument();
    check(host.answers.isEmpty(), "a refusal is not answered inside the request");
    QCoreApplication::processEvents();
    check(host.answers == QStringList{QStringLiteral("unavailable %1 failed").arg(refused)},
          "a request the platform could not take is unavailable(\"failed\")");
    host.answers.clear();
    const qint64 replaced =
        host.requestSaveDocument(QStringLiteral("a.dsdbak"), QStringLiteral("application/octet-stream"));
    picker().takes = true;
    const qint64 latest = host.requestOpenDocument();
    QCoreApplication::processEvents();
    check(host.answers == QStringList{QStringLiteral("cancelled %1").arg(replaced)},
          "a refused request replaced before its answer ran is answered once, cancelled");
    picker().records = QStringList{QStringLiteral(R"({"id":%1,"kind":"unavailable","reason":"noPicker"})").arg(latest)};
    host.refresh();
    check(host.answers.last() == QStringLiteral("unavailable %1 noPicker").arg(latest),
          "the newer request is answered");

    /* A request the platform took, replaced by one it could not take: the platform still learns that the first one
     * went, so both sides agree that nothing it may still answer is live. */
    host.answers.clear();
    picker().cancelled.clear();
    const qint64 taken = host.requestOpenDocument();
    picker().takes = false;
    const qint64 untaken = host.requestOpenDocument();
    picker().takes = true;
    check(picker().cancelled == QList<qint64>{taken},
          "a request replaced by a refused one is cancelled on the platform");
    QCoreApplication::processEvents();
    check(host.answers
              == QStringList{QStringLiteral("cancelled %1").arg(taken),
                             QStringLiteral("unavailable %1 failed").arg(untaken)},
          "the replaced request is cancelled and the refused one unavailable, each once");
}

/*
 * #829: a flow that asks again from inside an answer ("Choose another file", a retry) does so during refresh()'s
 * drain. The new request stays live, and its own record later in the same drain answers it.
 */
static void
check_document_reentrant_drain() {
    picker() = PlatformPicker();
    PickerHost host;
    const qint64 first = host.requestOpenDocument();
    qint64 again = 0;
    QObject::connect(&host, &dsd_qt::DecoderHost::documentPickCancelled, &host, [&host, &again, first](qint64 id) {
        if (id == first && again == 0) {
            again = host.requestOpenDocument();
        }
    });
    // Ids go up by one, so the record for the request the slot will make can wait in the same drain.
    picker().records = QStringList{QStringLiteral(R"({"id":%1,"kind":"cancelled"})").arg(first),
                                   picked_record(first + 1, picked_uri(), false)};
    host.refresh();
    check(again == first + 1 && picker().opened == QList<qint64>({first, again}),
          "the answer's slot made a new request inside the drain");
    check(host.answers
              == QStringList{QStringLiteral("cancelled %1").arg(first),
                             QStringLiteral("picked %1 ").arg(again) + picked_uri() + QStringLiteral(" a b.csv 0")},
          "the new request stays live and its record later in the same drain answers it");
    QCoreApplication::processEvents();
    check(host.answers.size() == 2, "nothing else is answered afterwards");
}

/*
 * #831: a document another app opened with this one waits in IncomingDocuments until refresh() takes it into the
 * host's slot, before the signal, so a slot that runs refresh() again finds none and it arrives once.
 */
static void
check_incoming_document_poll() {
    incoming_mailbox().clear();
    PickerHost host;
    int changes = 0;
    QStringList taken;
    bool reentered = false;
    bool mailboxEmptyAtSignal = false;
    QObject::connect(&host, &dsd_qt::DecoderHost::incomingDocumentChanged, &host, [&] {
        if (++changes == 1) {
            mailboxEmptyAtSignal = incoming_mailbox().isEmpty();
        }
        if (!reentered) {
            reentered = true;
            host.refresh();
            taken.append(host.takeIncomingDocument());
        }
    });
    host.refresh();
    check(changes == 0 && !host.incomingDocumentPending(), "an empty mailbox offers nothing and tells nothing");

    incoming_mailbox() = picked_uri();
    host.refresh();
    check(mailboxEmptyAtSignal, "the document is taken from the mailbox before the signal");
    check(taken == QStringList{picked_uri()}, "the slot takes the document as it was sent");
    check(changes == 2, "one offer and one take: the re-entered refresh() delivers nothing again");
    check(!host.incomingDocumentPending() && !host.property("incomingDocumentPending").toBool(), "none waits");
    host.refresh();
    check(changes == 2 && host.takeIncomingDocument().isEmpty(), "a later refresh() has nothing to offer");

    /* Two deliveries between polls reach the mailbox as the newer one; two polls before a take keep the newer. */
    reentered = true;
    incoming_mailbox() = row_uri();
    host.refresh();
    incoming_mailbox() = picked_uri();
    host.refresh();
    check(changes == 4 && host.property("incomingDocumentPending").toBool(), "each offer is told");
    check(host.takeIncomingDocument() == picked_uri() && changes == 5, "the newer document replaces one not taken");
}

/*
 * #831: a take between two polls returns the document that reached IncomingDocuments since the last one, not the
 * older one the slot held, and that newer one is not offered again after it.
 */
static void
check_incoming_document_take_prefers_newer() {
    incoming_mailbox().clear();
    PickerHost host;
    int changes = 0;
    QStringList taken;
    QObject::connect(&host, &dsd_qt::DecoderHost::incomingDocumentChanged, &host, [&] {
        ++changes;
        if (host.incomingDocumentPending()) {
            return;
        }
        /* A slot that takes again, or polls, from inside the take's signal finds nothing. */
        taken.append(host.takeIncomingDocument());
        host.refresh();
    });
    incoming_mailbox() = row_uri();
    host.refresh();
    check(changes == 1 && host.incomingDocumentPending(), "the older document waits in the slot");
    incoming_mailbox() = picked_uri();
    check(host.takeIncomingDocument() == picked_uri(), "the take returns the newer document");
    check(incoming_mailbox().isEmpty(), "the take empties the mailbox");
    check(changes == 2 && taken == QStringList{QString()}, "one signal for the take; a take inside it finds none");
    check(!host.incomingDocumentPending(), "the older document is gone");
    host.refresh();
    check(changes == 2 && host.takeIncomingDocument().isEmpty(), "the newer document is not offered again");

    /* With the slot empty, a take still returns one the mailbox holds. */
    incoming_mailbox() = row_uri();
    check(host.takeIncomingDocument() == row_uri() && incoming_mailbox().isEmpty(), "a take reaches the mailbox");
}

/* #831: documentRequestPending follows the live request, told after the answer that ends it. */
static void
check_document_request_pending() {
    picker() = PlatformPicker();
    PickerHost host;
    QStringList seen;
    qsizetype openedAtNotify = -1;
    QObject::connect(&host, &dsd_qt::DecoderHost::documentRequestChanged, &host, [&] {
        openedAtNotify = picker().opened.size();
        seen.append(host.property("documentRequestPending").toBool() ? QStringLiteral("pending")
                                                                     : QStringLiteral("idle"));
    });
    QObject::connect(&host, &dsd_qt::DecoderHost::documentPicked, &host,
                     [&](qint64, const QString&, const QString&, bool) { seen.append(QStringLiteral("answer")); });
    QObject::connect(&host, &dsd_qt::DecoderHost::documentPickUnavailable, &host,
                     [&](qint64, const QString&) { seen.append(QStringLiteral("answer")); });
    check(!host.documentRequestPending(), "no request is pending at first");

    const qint64 open = host.requestOpenDocument();
    check(seen == QStringList{QStringLiteral("pending")}, "a request starts pending");
    check(openedAtNotify == 1, "the start is told once the platform call returned, not inside it");
    const qint64 save = host.requestSaveDocument(QStringLiteral("a.zip"), QStringLiteral("application/zip"));
    QCoreApplication::processEvents();
    check(seen.size() == 1 && host.documentRequestPending(), "a replacing request stays pending");
    picker().records = QStringList{picked_record(open, picked_uri(), false), picked_record(save, picked_uri(), false)};
    host.refresh();
    check(seen == QStringList({QStringLiteral("pending"), QStringLiteral("answer"), QStringLiteral("idle")}),
          "an answer ends it, the change told after the answer; the replaced request's record changes nothing");

    seen.clear();
    const qint64 cancelled = host.requestOpenDocument();
    host.cancelDocumentRequest(cancelled + 1);
    check(seen == QStringList{QStringLiteral("pending")}, "another id's cancel changes nothing");
    host.cancelDocumentRequest(cancelled);
    check(seen == QStringList({QStringLiteral("pending"), QStringLiteral("idle")}) && !host.documentRequestPending(),
          "a cancel ends it");

    seen.clear();
    picker().takes = false;
    host.requestOpenDocument();
    picker().takes = true;
    QCoreApplication::processEvents();
    check(seen == QStringList({QStringLiteral("pending"), QStringLiteral("answer"), QStringLiteral("idle")}),
          "a request the platform could not take ends with its queued answer");

    /* A slot that asks again from inside an answer tells its own request, and nothing follows the answer. */
    seen.clear();
    const qint64 first = host.requestOpenDocument();
    QObject::connect(&host, &dsd_qt::DecoderHost::documentPickCancelled, &host, [&host, first](qint64 id) {
        if (id == first) {
            host.requestOpenDocument();
        }
    });
    picker().records = QStringList{QStringLiteral(R"({"id":%1,"kind":"cancelled"})").arg(first)};
    host.refresh();
    check(seen == QStringList({QStringLiteral("pending"), QStringLiteral("pending")}) && host.documentRequestPending(),
          "a request made inside the answer is pending, and the answer's end tells nothing after it");
}

static QByteArray
read_file(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

static void
write_file(const QString& path, const QByteArray& bytes) {
    FILE* fp = dsd_fopen_private(QFile::encodeName(path).constData(), "wb");
    check(fp != nullptr, "a fixture file opens");
    if (fp == nullptr) {
        return;
    }
    const size_t wrote = bytes.isEmpty() ? 0U : fwrite(bytes.constData(), 1U, static_cast<size_t>(bytes.size()), fp);
    const bool closed = fclose(fp) == 0;
    check(wrote == static_cast<size_t>(bytes.size()) && closed, "a fixture file is written and closed");
}

/*
 * The import copies' transport (#832): a content URI goes to the platform's import copy with its request id, a copy
 * counts only with its file in place and an unknown answer is a failure; any other reference takes the base
 * transport's local copy.
 */
static void
check_import_dispatch() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    const QTemporaryDir dir;
    check(dir.isValid(), "a scratch directory exists");
    const QString source = dir.filePath(QStringLiteral("talkgroups.csv"));
    const QString dest = dir.filePath(QStringLiteral("staged.csv"));
    const QString content = QStringLiteral("content://com.example.documents/document/primary%3Atalkgroups.csv");
    write_file(source, "1,a\n");
    DecoderHostAndroid host;
    const std::shared_ptr<dsd_qt::DocumentImportTransport> transport = host.importTransport();
    check(transport != nullptr, "the Android host hands out an import transport");

    platform() = PlatformCopies();
    imports() = PlatformImports();
    check(transport->copy(41, content, dest, 77) == DecoderHost::DocumentCopied && read_file(dest) == "imported",
          "a content URI is imported by the platform");
    check(imports().copies == 1 && imports().request == 41 && imports().reference == content
              && imports().destPath == dest && imports().maxBytes == 77,
          "the platform's import copy gets the request id and the copy's arguments");
    check(platform().calls == 0, "an import never takes the backup's platform save");

    imports() = PlatformImports();
    imports().bytes = 512;
    imports().total = 2048;
    imports().name = QStringLiteral("Talkgroups.csv");
    imports().noSpace = true;
    const dsd_qt::ImportCopyProgress shown = transport->progress(41);
    check(shown.bytes == 512 && shown.total == 2048 && shown.displayName == QStringLiteral("Talkgroups.csv")
              && shown.noSpace,
          "a content request's progress is the platform's");

    QFile::remove(dest);
    imports() = PlatformImports();
    check(transport->copy(42, QUrl::fromLocalFile(source).toString(), dest, 77) == DecoderHost::DocumentCopied
              && read_file(dest) == "1,a\n" && imports().copies == 0,
          "a file URL takes the base transport's local copy");
    check(transport->progress(42).displayName == QStringLiteral("talkgroups.csv") && transport->progress(42).total == 4,
          "a local request's progress is the base transport's");

    /* A file already at the destination must not pass for this copy. */
    write_file(dest, "stale");
    imports() = PlatformImports();
    imports().writesDest = false;
    check(transport->copy(43, content, dest, 77) == DecoderHost::DocumentLocalFailed,
          "a copy reported without its file (a failed JNI call reads as 0) is the app's failure");
    check(!imports().destExisted && !QFileInfo::exists(dest),
          "a stale destination is removed before the platform copies");

    struct Answer {
        int platform;
        int result;
        const char* why;
    };

    static const Answer kAnswers[] = {
        {DecoderHost::DocumentTooLarge, DecoderHost::DocumentTooLarge, "too large passes through"},
        {DecoderHost::DocumentFailed, DecoderHost::DocumentFailed, "a failure passes through"},
        {DecoderHost::DocumentLocalFailed, DecoderHost::DocumentLocalFailed, "this device's failure passes through"},
        {DecoderHost::DocumentCancelled, DecoderHost::DocumentCancelled, "a cancelled import copy passes through"},
        {5, DecoderHost::DocumentFailed, "an unknown answer is a failure"},
        {-1, DecoderHost::DocumentFailed, "a negative answer is a failure"},
    };
    for (const Answer& answer : kAnswers) {
        QFile::remove(dest);
        imports() = PlatformImports();
        imports().answer = answer.platform;
        imports().writesDest = false;
        check(transport->copy(44, content, dest, 77) == answer.result, answer.why);
    }

    QDir(dir.path()).mkpath(QStringLiteral("busy/inner"));
    imports() = PlatformImports();
    check(transport->copy(45, content, dir.filePath(QStringLiteral("busy")), 77) == DecoderHost::DocumentLocalFailed
              && transport->copy(45, content, QString(), 77) == DecoderHost::DocumentFailed
              && transport->copy(45, content, dest, -1) == DecoderHost::DocumentFailed && imports().copies == 0,
          "a destination that cannot be cleared, an empty one or a negative cap never reaches the platform");
    platform().holdsResolver = false;
    check(transport->copy(45, content, dest, 77) == DecoderHost::DocumentLocalFailed && imports().copies == 0,
          "an import without a held ContentResolver is the app's failure");
    platform() = PlatformCopies();

    /* A cancel and a forget reach both sides: a request's later copies may be local or the platform's. */
    imports() = PlatformImports();
    transport->cancel(46);
    check(imports().cancelled == QList<qint64>{46}, "a cancel reaches the platform's import copies");
    check(transport->copy(46, source, dir.filePath(QStringLiteral("local.csv")), 77) == DecoderHost::DocumentCancelled,
          "and the base transport's");
    transport->forget(46);
    check(imports().forgotten == QList<qint64>{46}, "a forget reaches the platform's import copies");
    check(transport->copy(46, source, dir.filePath(QStringLiteral("local.csv")), 77) == DecoderHost::DocumentCopied,
          "and the base transport's");

    /* The backup's save (#831): a content URI goes to the platform (check_download_discards() checks its rows), any
     * other reference takes the base transport's save. */
    (void)take_discarded();
    platform() = PlatformCopies();
    check(transport->writeFromFile(source, content) && platform().calls == 1 && platform().sourcePath == source
              && platform().reference == content,
          "a content URI saves through the platform");
    platform() = PlatformCopies();
    const QString saved = dir.filePath(QStringLiteral("saved.csv"));
    check(transport->writeFromFile(source, QUrl::fromLocalFile(saved).toString()) && read_file(saved) == "1,a\n"
              && platform().calls == 0 && take_discarded().isEmpty(),
          "a file URL takes the base transport's save");
    transport->discardWrite(content);
    check(take_discarded() == QStringList{content}, "a save never started discards its row");

    host.abortDocumentTransfers();
    QFile::remove(dest);
    imports() = PlatformImports();
    check(transport->copy(47, content, dest, 77) == DecoderHost::DocumentFailed && imports().copies == 0,
          "after the host's abort no import reaches the platform");
    platform() = PlatformCopies();
    check(!transport->writeFromFile(source, content) && platform().calls == 0
              && take_discarded() == QStringList{content},
          "nor a save, whose row is discarded");
    check(host.importTransport()->copy(48, content, dest, 77) == DecoderHost::DocumentFailed && imports().copies == 0,
          "and a transport handed out after it starts aborted");
}

/*
 * #831: a content URI's probe goes to the platform with its request id and cap, and its record gives the result: the
 * name always, the header and length only for a whole probe; a record that does not read, or an unknown code, is a
 * failure. Any other reference takes the base transport's probe.
 */
static void
check_probe_dispatch() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    const QTemporaryDir dir;
    check(dir.isValid(), "a scratch directory exists");
    const QString source = dir.filePath(QStringLiteral("talkgroups.csv"));
    const QString content = QStringLiteral("content://com.example.documents/document/primary%3Atalkgroups.csv");
    write_file(source, "1,a\n");
    DecoderHostAndroid host;
    const std::shared_ptr<dsd_qt::DocumentImportTransport> transport = host.importTransport();
    platform() = PlatformCopies();
    imports() = PlatformImports();

    dsd_qt::ImportProbe probe;
    imports().probeRecord = QStringLiteral("0;1000;4453444e454f424b00;Backup;1.dsdbak");
    check(transport->probe(51, content, &probe, 999) == DecoderHost::DocumentCopied,
          "a content URI is probed by the platform");
    check(imports().probes == 1 && imports().probeRequest == 51 && imports().probeReference == content
              && imports().probeMaxCount == 999,
          "the platform's probe gets the request id, the reference and the cap");
    check(probe.header == QByteArray("DSDNEOBK\0", 9) && probe.total == 1000
              && probe.displayName == QStringLiteral("Backup;1.dsdbak"),
          "the record gives the header, the length and the name, verbatim");

    struct Answer {
        const char* record;
        int result;
        const char* name;
        const char* why;
    };

    static const Answer kAnswers[] = {
        {"2;-1;;broken.csv", DecoderHost::DocumentFailed, "broken.csv", "a failure names the document"},
        {"4;-1;;", DecoderHost::DocumentCancelled, "", "a cancelled probe passes through"},
        {"1;-1;;", DecoderHost::DocumentFailed, "", "a code a probe never answers is a failure"},
        {"", DecoderHost::DocumentFailed, "", "an empty record (a failed JNI call) is a failure"},
        {"0;-1;zz;x", DecoderHost::DocumentFailed, "", "a record that does not read is a failure"},
    };
    for (const Answer& answer : kAnswers) {
        imports() = PlatformImports();
        imports().probeRecord = QString::fromUtf8(answer.record);
        probe = dsd_qt::ImportProbe();
        probe.total = 7;
        check(transport->probe(52, content, &probe, 999) == answer.result && probe.header.isEmpty() && probe.total == -1
                  && probe.displayName == QString::fromUtf8(answer.name),
              answer.why);
    }

    imports() = PlatformImports();
    check(transport->probe(53, QUrl::fromLocalFile(source).toString(), &probe, 999) == DecoderHost::DocumentCopied
              && probe.header == "1,a\n" && probe.displayName == QStringLiteral("talkgroups.csv")
              && imports().probes == 0,
          "a file URL takes the base transport's probe");
    check(transport->probe(54, content, nullptr, 999) == DecoderHost::DocumentFailed
              && transport->probe(54, content, &probe, -1) == DecoderHost::DocumentFailed && imports().probes == 0,
          "no result or a negative cap never reaches the platform");
    platform().holdsResolver = false;
    check(transport->probe(54, content, &probe, 999) == DecoderHost::DocumentFailed && imports().probes == 0,
          "a probe without a held ContentResolver fails");
    platform() = PlatformCopies();

    /* A probe's request is the import copies' request: its cancel and forget reach the platform's table. */
    transport->cancel(55);
    transport->forget(55);
    check(imports().cancelled == QList<qint64>{55} && imports().forgotten == QList<qint64>{55},
          "a probe's cancel and forget reach the platform");

    host.abortDocumentTransfers();
    check(transport->probe(56, content, &probe, 999) == DecoderHost::DocumentFailed && imports().probes == 0,
          "after the host's abort no probe reaches the platform");
}

/* #831: the probe record's reader takes only a whole record, the name last and verbatim. */
static void
check_probe_record() {
    using dsd_android::DocumentProbeRecord;
    using dsd_android::parse_document_probe_record;
    DocumentProbeRecord record;
    check(parse_document_probe_record(QStringLiteral("0;-1;;"), &record) && record.code == 0 && record.total == -1
              && record.header.isEmpty() && record.name.isEmpty(),
          "an empty header and name read");
    check(parse_document_probe_record(QStringLiteral("0;67108865;4453444E454f42;a;b;c"), &record)
              && record.total == 67108865 && record.header == QByteArray("DSDNEOB")
              && record.name == QStringLiteral("a;b;c"),
          "hex of either case, a large length and a name holding ';' read");
    check(parse_document_probe_record(QStringLiteral("4;-1;;n\u00e9e \U0001F4C1.csv"), &record)
              && record.name == QStringLiteral("n\u00e9e \U0001F4C1.csv"),
          "a name outside ASCII reads verbatim");
    const QString hex64 = QString(128, QLatin1Char('a'));
    check(parse_document_probe_record(QStringLiteral("0;64;") + hex64 + QStringLiteral(";x"), &record)
              && record.header.size() == dsd_qt::kProbeHeaderBytes,
          "a whole header reads");

    record = DocumentProbeRecord();
    record.code = 9;
    const QString kRefused[] = {
        QString(),
        QStringLiteral("0;-1;"),
        QStringLiteral("0;-1"),
        QStringLiteral(";-1;;"),
        QStringLiteral("-1;-1;;"),
        QStringLiteral("+0;-1;;"),
        QStringLiteral(" 0;-1;;"),
        QStringLiteral("0;-2;;"),
        QStringLiteral("0; 5;;"),
        QStringLiteral("0;5x;;"),
        QStringLiteral("0;1234567890123456789;;"),
        QStringLiteral("99999999999;-1;;"),
        QStringLiteral("0;-1;abc;"),
        QStringLiteral("0;-1;zz;"),
        QStringLiteral("0;-1;44 53;"),
        QStringLiteral("0;3;44534e45;"),
        QStringLiteral("0;99;") + hex64 + QStringLiteral("aa;"),
    };
    for (const QString& refused : kRefused) {
        check(!parse_document_probe_record(refused, &record), qPrintable(QStringLiteral("refused: ") + refused));
    }
    check(record.code == 9, "a refused record leaves the result untouched");
    check(!parse_document_probe_record(QStringLiteral("0;-1;;"), nullptr), "no result refuses");
}

/*
 * The export saves' transport (#826): a content URI goes to the platform's save in exactly the order the backup's save
 * takes, a Download-folder row is discarded whenever the platform never wrote it, and any other reference takes the
 * base transport's local copy. Its abort raises the platform's process-wide abort too.
 */
static void
check_save_transport_dispatch() {
    using dsd_android::DecoderHostAndroid;
    const QTemporaryDir dir;
    check(dir.isValid(), "a scratch directory exists");
    const QString source = dir.filePath(QStringLiteral("detections.csv"));
    const QString content = QStringLiteral("content://com.example.documents/document/primary%3Adetections.csv");
    write_file(source, "a,b\r\n");
    (void)take_discarded();
    std::shared_ptr<dsd_qt::DocumentSaveTransport> transport;
    {
        DecoderHostAndroid host;
        transport = host.saveTransport();
    }
    check(transport != nullptr && !transport->aborted(), "the Android host hands out a save transport");

    platform() = PlatformCopies();
    check(transport->save(source, content) && platform().calls == 1 && platform().sourcePath == source
              && platform().reference == content && take_discarded().isEmpty(),
          "a content URI saves through the platform, which settles its row, after the host is gone");
    platform().saves = false;
    check(!transport->save(source, content) && platform().calls == 2 && take_discarded() == QStringList{content},
          "a failed platform save discards its row");
    platform() = PlatformCopies();
    platform().holdsResolver = false;
    check(!transport->save(source, content) && platform().calls == 0 && take_discarded() == QStringList{content},
          "a save without a held ContentResolver discards its row and never reaches the platform");

    platform() = PlatformCopies();
    const QString file = dir.filePath(QStringLiteral("saved.csv"));
    check(transport->save(source, QUrl::fromLocalFile(file).toString()) && read_file(file) == "a,b\r\n"
              && platform().calls == 0 && take_discarded().isEmpty(),
          "a file URL takes the base transport's local copy");
    transport->discardPendingDownload(content);
    check(take_discarded() == QStringList{content} && platform().aborts == 0,
          "a discard goes to DownloadsSave, and raises no abort");

    transport->abort();
    check(transport->aborted() && platform().aborts == 1, "the transport's abort raises the platform's abort");
    check(!transport->save(source, content) && platform().calls == 0 && take_discarded() == QStringList{content},
          "an aborted save discards its row and never reaches the platform");
    QFile::remove(file);
    check(!transport->save(source, QUrl::fromLocalFile(file).toString()) && !QFileInfo::exists(file),
          "an aborted transport's local save writes nothing");

    /* The host's teardown abort reaches every transport it handed out, and one handed out after it starts aborted. */
    DecoderHostAndroid host;
    const std::shared_ptr<dsd_qt::DocumentSaveTransport> earlier = host.saveTransport();
    platform() = PlatformCopies();
    host.abortDocumentTransfers();
    /* Two platform aborts: the host's own, then the one the handed-out transport raises. */
    check(earlier->aborted() && platform().aborts == 2, "the host's abort aborts the transports it handed out");
    const std::shared_ptr<dsd_qt::DocumentSaveTransport> later = host.saveTransport();
    check(later->aborted(), "a transport handed out after the abort starts aborted");
    check(!later->save(source, content) && platform().calls == 0 && take_discarded() == QStringList{content},
          "and never reaches the platform");
    platform() = PlatformCopies();
}

/* #708: the host knows its session state only after its first poll of the service; the call recording store holds
 * every journal until then. The known signal comes once, after the polled phase is published, so a session that kept
 * running while the UI was recreated is seen as running when the store hears of it. */
static void
check_session_state_known_after_first_poll() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    int known = 0;
    bool activeWhenKnown = false;
    QObject::connect(&host, &DecoderHost::sessionStateKnownChanged, [&]() {
        ++known;
        activeWhenKnown = host.sessionStateKnown() && host.sessionActive();
    });
    check(!host.sessionStateKnown() && host.sessionState() == DecoderHost::Idle,
          "before its first poll the host does not know its state");
    nowMs = 20000;
    retained_record() = {{"sessionId", 70}, {"state", "RUNNING"}, {"reason", dsd_android::kRunPending}};
    running = true;
    host.refresh();
    check(host.sessionStateKnown() && known == 1 && activeWhenKnown,
          "the first poll makes it known, once, with the running session already published");
    nowMs += 250;
    host.refresh();
    check(known == 1, "later polls do not announce it again");
    retained_record() = {{"sessionId", 70}, {"state", "IDLE"}, {"reason", dsd_android::kRunCancelled}};
    running = false;
    nowMs += 250;
    host.refresh();
}

/* #718: Stop listening shows Stopping the moment it is tapped, before the service has seen the intent, and holds it
 * through the RUNNING polls that arrive until the service reports STOPPING. */
static void
check_stop_publishes_stopping() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    int changes = 0;
    QObject::connect(&host, &DecoderHost::sessionStateChanged, [&changes]() { ++changes; });
    serviceStops = 0;
    hostDiagnostics = 0;
    nowMs = 10000;
    retained_record() = {{"sessionId", 60}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    retained_record() = {{"sessionId", 61}, {"state", "RUNNING"}, {"reason", dsd_android::kRunPending}};
    running = true;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "the session runs before the stop");

    changes = 0;
    phaseAtStopDispatch = -1;
    host.stop();
    check(serviceStops == 1, "the stop intent is dispatched");
    check(phaseAtStopDispatch == DecoderHost::Stopping, "Stopping is published before the intent is dispatched");
    check(host.sessionState() == DecoderHost::Stopping && host.transitioning() && changes == 1,
          "the stop publishes Stopping at once");
    check(host.statusText() == QStringLiteral("Stopping…"), "the status reads Stopping");
    for (int poll = 1; poll <= 4; ++poll) {
        nowMs = 10000 + 250 * poll;
        host.refresh();
        check(host.sessionState() == DecoderHost::Stopping, "RUNNING polls before the service sees the stop hold");
    }
    retained_record() = {{"sessionId", 61}, {"state", "STOPPING"}, {"reason", dsd_android::kRunPending}};
    nowMs += 250;
    host.refresh();
    check(host.sessionState() == DecoderHost::Stopping, "service STOPPING holds");
    retained_record() = {{"sessionId", 61}, {"state", "IDLE"}, {"reason", dsd_android::kRunCancelled}};
    running = false;
    nowMs += 250;
    host.refresh();
    check(host.sessionState() == DecoderHost::Idle && !host.transitioning(), "the terminal record publishes Idle");
    check(hostDiagnostics == 0, "a delivered stop logs nothing");

    /* A stop the service never saw: two seconds of RUNNING give the user a working Stop button back. */
    retained_record() = {{"sessionId", 62}, {"state", "RUNNING"}, {"reason", dsd_android::kRunPending}};
    running = true;
    nowMs = 20000;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "the next session runs");
    host.stop();
    check(host.sessionState() == DecoderHost::Stopping, "the second stop publishes Stopping");
    nowMs = 21999;
    host.refresh();
    check(host.sessionState() == DecoderHost::Stopping && hostDiagnostics == 0, "the grace holds Stopping");
    nowMs = 22000;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running && host.statusText() == QStringLiteral("Decoding"),
          "a stop unanswered for 2 s republishes Running");
    check(hostDiagnostics == 1 && !lastHostDiagnostic.isEmpty(), "the lost stop is logged once");
    nowMs = 22250;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running && hostDiagnostics == 1, "Running stays without more logging");
    check(serviceStops == 2, "each stop dispatched one intent");

    /* Nothing to stop: Idle publishes nothing new. */
    retained_record() = {{"sessionId", 62}, {"state", "IDLE"}, {"reason", dsd_android::kRunCancelled}};
    running = false;
    host.refresh();
    changes = 0;
    host.stop();
    check(host.sessionState() == DecoderHost::Idle && changes == 0, "a stop from Idle publishes no phase");
    retained_record() = QJsonObject();
    serviceStops = 0;
}

/*
 * #708: the call recording store may rewrite a folder's journal only while no decoder can be writing it, which it
 * learns from the session reading inactive. The engine's run opens the journal and closes it before nativeRun returns,
 * and the service reports IDLE only after that (pinned by the session state test). A record that could not be read
 * names no state: while the engine runs it must not read as IDLE.
 */
static void
check_unreadable_record_keeps_the_session() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    // Each time the session went from active to inactive: what the recording store hears as its end.
    int ended = 0;
    bool active = false;
    QObject::connect(&host, &DecoderHost::sessionStateChanged, [&]() {
        ended += active && !host.sessionActive() ? 1 : 0;
        active = host.sessionActive();
    });
    nowMs = 40000;
    retained_record() = {{"sessionId", 90}, {"state", "RUNNING"}, {"reason", dsd_android::kRunPending}};
    running = true;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "the session runs");
    retained_record() = QJsonObject();
    for (int poll = 0; poll < 3; ++poll) {
        nowMs += 250;
        host.refresh();
        check(host.sessionActive() && ended == 0, "an unreadable record while the engine runs keeps the session");
    }
    running = false;
    nowMs += 250;
    host.refresh();
    check(host.sessionState() == DecoderHost::Idle && ended == 1,
          "once the engine has returned (its journal closed), an unreadable record reads Idle");

    /* The first poll of a UI recreated over a running session: known, and active. */
    DecoderHostAndroid recreated;
    running = true;
    recreated.refresh();
    check(recreated.sessionStateKnown() && recreated.sessionActive(),
          "a first poll that cannot read the record while the engine runs knows the session as active");
    running = false;
}

static QString
temp_recording(const QTemporaryDir& dir, const char* name, const QByteArray& bytes) {
    const QString path = dir.filePath(QString::fromLatin1(name));
    write_file(path, bytes);
    return path;
}

/* #708 D1: the roots are the platform's, shared storage first; the base host's when it names none. */
static void
check_recording_roots() {
    dsd_android::DecoderHostAndroid host;
    reset_recordings();
    recordings().roots = {QStringLiteral("/storage/emulated/0/Android/data/app/files/Call recordings"),
                          QStringLiteral("/data/user/0/app/files/Call recordings")};
    check(host.recordingRoots() == recordings().roots, "the platform's roots, in its order");
    recordings().roots.clear();
    const QStringList fallback = host.recordingRoots();
    check(fallback.size() == 1 && fallback.first().endsWith(QStringLiteral("/Call recordings")),
          "the base host's root when the platform names none");
}

namespace {
/* One RecordingPlayback.status() record (#909), as RecordingPlayer.Status.record() writes it: an open item by default. */
struct StatusFields {
    int generation = 0;
    int state = dsd_qt::DecoderHost::PlaybackPlaying;
    qint64 position = 0;
    qint64 duration = 60000;
    QString error;
    int item = 0;
    qint64 token = 1;
    int call = 0;
    int calls = 1;
    int part = 1;
    int parts = 1;
    int gap = 0;
    int interrupted = 0;
    int canSeek = 1;
    QString paused;
    QString ended;
    int skipped = 0;
    int serial = 0;
    int refusals = 0;
    int skipCall = -1;
    int skipCount = 0;
    int seeksLanded = 0;
    int canNext = 0;

    QString
    text() const {
        QStringList f;
        for (const qint64 n : {static_cast<qint64>(generation), static_cast<qint64>(state), position, duration}) {
            f.append(QString::number(n));
        }
        f.append(error);
        for (const qint64 n : {static_cast<qint64>(item), token, static_cast<qint64>(call), static_cast<qint64>(calls),
                               static_cast<qint64>(part), static_cast<qint64>(parts), static_cast<qint64>(gap),
                               static_cast<qint64>(interrupted), static_cast<qint64>(canSeek)}) {
            f.append(QString::number(n));
        }
        f.append(paused);
        f.append(ended);
        f.append(QString::number(skipped));
        f.append(QString::number(serial));
        for (const int n : {refusals, skipCall, skipCount, seeksLanded, canNext}) {
            f.append(QString::number(n));
        }
        return f.join(QLatin1Char('\t'));
    }
};

/* The record of play @p generation with nothing open, as one that ended reads: @p state, its @p ended reason. */
StatusFields
ended_record(int generation, int state, const QString& ended, const QString& error = QString()) {
    StatusFields f;
    f.generation = generation;
    f.state = state;
    f.ended = ended;
    f.error = error;
    f.canSeek = 0;
    return f;
}

/* Counts the host's playback signals. */
struct PlaybackSignals {
    int changed = 0;
    int moved = 0;
    QStringList missing;

    explicit PlaybackSignals(dsd_qt::DecoderHost& host) {
        QObject::connect(&host, &dsd_qt::DecoderHost::playbackChanged, [this]() { ++changed; });
        QObject::connect(&host, &dsd_qt::DecoderHost::playbackPositionChanged, [this]() { ++moved; });
        QObject::connect(&host, &dsd_qt::DecoderHost::recordingFilesMissing,
                         [this](const QStringList& paths) { missing += paths; });
    }
};

/* A playlist item map, as CallHistoryPlaylist builds one. */
QVariantMap
playlist_item(const QString& path, int call, int part, int parts, const QString& key) {
    return {{QStringLiteral("path"), path},
            {QStringLiteral("size"), qint64{1000} + call},
            {QStringLiteral("mtimeSec"), qint64{1754714000} + part},
            {QStringLiteral("mtimeNanos"), 500 + part},
            {QStringLiteral("call"), call},
            {QStringLiteral("partOrdinal"), part},
            {QStringLiteral("partCount"), parts},
            {QStringLiteral("title"), QStringLiteral("TG %1").arg(call)},
            {QStringLiteral("line"), QStringLiteral("2026-11-25 12:0%1").arg(call)},
            {QStringLiteral("key"), key}};
}

/* Three items: call 0's parts 2 and 3 of 3 (part 1 away), then call 1's only part. */
QVariantList
three_items() {
    return {playlist_item(QStringLiteral("/r/a2.wav"), 0, 2, 3, QStringLiteral("uid-a")),
            playlist_item(QStringLiteral("/r/a3.wav"), 0, 3, 3, QStringLiteral("uid-a")),
            playlist_item(QStringLiteral("/r/b1.wav"), 1, 1, 1, QStringLiteral("uid-b"))};
}
} // namespace

/* #708 D6/D10: the player's status reaches the host through its poll, for the play it opened only. */
static void
check_recording_playback() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    const QTemporaryDir dir;
    const QString a = temp_recording(dir, "a.wav", "RIFF");
    DecoderHostAndroid host;
    PlaybackSignals seen(host);
    reset_recordings();
    PlatformRecordings& r = recordings();
    check(host.playbackSupported() && host.property("playbackSupported").toBool(), "the Android host plays");
    // #909: Android's keyboard top is the platform's own word only once a reading says it can read the keyboard; this
    // host reads none, so Qt's input method stays the fallback (UI_QT_DISPLAY_SCALE covers the reading).
    check(!host.property("reportsKeyboard").toBool(), "#909: no keyboard reading yet: no word of the host's own");

    r.nextGeneration = 7;
    check(host.playRecordingOwned(a) == 7, "a sheet's play answers its generation");
    check(host.playbackSize() == -1, "a single recording's play names its file by path alone");
    check(r.plays == 1 && r.played == a && r.arrayPlays == 0, "a single play reaches the platform's player by path");
    check(host.playbackState() == DecoderHost::PlaybackPreparing && host.playbackPath() == a
              && host.playbackGeneration() == 7 && host.playbackMode() == DecoderHost::PlaybackSingle
              && host.playbackHoldPath() == a,
          "and reads Preparing under it, its file held");
    StatusFields f;
    f.generation = 6;
    f.position = 900;
    r.status = f.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackPreparing, "an earlier play's record is not this one's");
    r.status = QStringLiteral("7\tnot a state\t0\t0\t");
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackPreparing, "a record that cannot be read says nothing");
    f.generation = 7;
    f.position = 1500;
    f.token = 11;
    StatusFields starting = f;
    starting.state = DecoderHost::PlaybackStarting;
    r.status = starting.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackStarting && host.playbackHoldPath() == a
              && host.playbackCanSeek(),
          "#909 R49: a start not yet acknowledged keeps the play open: its file held, seek allowed");
    StatusFields unknown = starting;
    unknown.state = DecoderHost::PlaybackStarting + 1;
    unknown.position = 1700;
    r.status = unknown.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackStarting && host.playbackPositionMs() == 1500
              && host.playbackHoldPath() == a,
          "a state past Starting is no record: the reading and the held file stay");
    r.status = f.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackPlaying && host.playbackPositionMs() == 1500
              && host.playbackDurationMs() == 60000 && host.playbackToken() == 11 && host.playbackPath() == a
              && host.playbackCanSeek(),
          "the play's record is published");

    host.pausePlayback();
    host.resumePlayback();
    host.seekPlayback(90000);
    check(r.commands
              == QStringList({QStringLiteral("pause"), QStringLiteral("resume"), QStringLiteral("seekFor 11 90000")}),
          "pause, resume and seek reach the player, the seek for the recording open");
    check(host.playbackPositionMs() == 1500, "a seek shows nothing itself: the player's next record says where it is");

    StatusFields end = f;
    end.state = DecoderHost::PlaybackStopped;
    end.position = 60000;
    end.canSeek = 0;
    end.ended = QStringLiteral("finished");
    r.status = end.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackStopped && host.playbackPath() == a
              && host.playbackPositionMs() == 60000 && host.playbackEndedReason() == QStringLiteral("finished")
              && host.playbackHoldPath().isEmpty(),
          "a play that ended reads Stopped at its end, its path kept and its file let go");
    const int reads = r.statusReads;
    host.refresh();
    host.pausePlayback();
    check(r.statusReads == reads && r.commands.size() == 3, "an ended play is polled and steered no more");

    r.nextGeneration = 8;
    host.playRecording(a);
    check(host.playbackPartOrdinal() == 1 && host.playbackPartCount() == 1,
          "#909 M5: a legacy single play reads part 1 of 1, as the player's first record will");
    r.status = ended_record(8, DecoderHost::PlaybackFailed, QStringLiteral("failed"), QStringLiteral("missing")).text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackFailed && host.playbackError() == QStringLiteral("missing")
              && host.playbackPath() == a && seen.missing == QStringList({a}),
          "a file the player found gone fails as missing and is reported");

    r.nextGeneration = 9;
    host.playRecording(a);
    r.commands.clear();
    host.stopPlayback();
    check(r.commands == QStringList({QStringLiteral("stop")}) && host.playbackState() == DecoderHost::PlaybackStopped
              && host.playbackPath().isEmpty() && host.playbackGeneration() == 0,
          "a stop reaches the player and reads Stopped with no path and no play");
    f.generation = 9;
    r.status = f.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackStopped, "a stopped play's late record is not published");

    // #909 (R43): a playlist open, its items held, then a sheet's play the platform cannot take: it replaces the
    // playlist, whose items go with it.
    r.nextGeneration = 8;
    check(host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history")) == 8
              && host.playbackItemsHeld() == 3,
          "a playlist holds its items");
    r.nextGeneration = 0;
    r.commands.clear();
    check(host.playRecordingOwned(a) == 0, "a play the platform cannot take answers no generation");
    check(host.playbackState() == DecoderHost::PlaybackFailed && host.playbackError() == QStringLiteral("failed"),
          "and fails");
    check(host.playbackItemsHeld() == 0, "the playlist it replaced lets its items go");
    check(r.commands == QStringList({QStringLiteral("stop")}),
          "and stops what plays first, as the base host's failures do");

    r.commands.clear();
    const QString gone = dir.filePath(QStringLiteral("gone.wav"));
    host.playRecording(gone);
    check(r.commands == QStringList({QStringLiteral("stop")}) && r.plays == 4,
          "a missing file played by path stops what plays and never reaches the player");
    check(host.playbackError() == QStringLiteral("missing") && host.playbackPath() == gone,
          "and fails as missing, as before");

    /* A sheet's own play of a file that is gone is refused before it is taken: a playlist playing plays on. */
    r.nextGeneration = 10;
    check(host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history")) == 10,
          "a playlist plays");
    r.commands.clear();
    seen.missing.clear();
    const int changes = seen.changed;
    const int plays = r.plays + r.arrayPlays;
    check(host.playRecordingOwned(gone) == 0, "a missing file answers no generation");
    check(r.commands.isEmpty() && r.plays + r.arrayPlays == plays, "it stops nothing and never reaches the player");
    check(host.playbackGeneration() == 10 && host.playbackState() == DecoderHost::PlaybackPreparing
              && host.playbackMode() == DecoderHost::PlaybackPlaylist && seen.changed == changes,
          "the playlist plays on, and nothing is published");
    check(seen.missing == QStringList({gone}), "the store is asked to look again");

    /* The file goes between the sheet's check and its start (the storage limit's worker): the one check stands, so the
     * play is taken and the platform's player finds it gone; nothing stops the playlist first or reads Failed. */
    const QString going = temp_recording(dir, "going.wav", "RIFF");
    r.commands.clear();
    seen.missing.clear();
    dsd_qt::decoder_host_test_after_recording_check([](const QString& path) { QFile::remove(path); });
    r.nextGeneration = 11;
    const int owned = host.playRecordingOwned(going);
    dsd_qt::decoder_host_test_after_recording_check({});
    check(!QFileInfo::exists(going), "the file went after its check");
    check(owned == 11 && r.commands.isEmpty() && r.played == going,
          "a file gone after the check: the play is taken, and nothing is stopped first");
    check(host.playbackGeneration() == 11 && host.playbackState() == DecoderHost::PlaybackPreparing
              && host.playbackError().isEmpty() && seen.missing.isEmpty(),
          "and it never reads Failed missing from a second check");
}

/* #909: a playlist's items reach RecordingPlayback.play() as its arrays, and only a play it can take does. */
static void
check_playlist_arrays() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    reset_recordings();
    PlatformRecordings& r = recordings();
    r.nextGeneration = 21;
    r.recheck = {QStringLiteral("/r/old.wav")};
    PlaybackSignals seen(host);
    check(host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history")) == 21,
          "an accepted playlist answers its generation");
    const DecoderHostAndroid::PlaybackRequest& q = r.request;
    check(r.arrayPlays == 1 && r.plays == 0 && q.mode == DecoderHost::PlaybackPlaylist && q.start == 0,
          "it reaches the player as one array play, from its first item");
    check(
        q.paths == QStringList({QStringLiteral("/r/a2.wav"), QStringLiteral("/r/a3.wav"), QStringLiteral("/r/b1.wav")})
            && q.sizes == QList<qint64>({1000, 1000, 1001})
            && q.mtimeSecs == QList<qint64>({1754714002, 1754714003, 1754714001})
            && q.mtimeNanos == QList<int>({502, 503, 501}) && q.calls == QList<int>({0, 0, 1})
            && q.partOrdinals == QList<int>({2, 3, 1}) && q.partCounts == QList<int>({3, 3, 1}),
        "each item's identity, call and part, in order");
    check(q.titles == QStringList({QStringLiteral("TG 0"), QStringLiteral("TG 0"), QStringLiteral("TG 1")})
              && q.lines.at(2) == QStringLiteral("2026-11-25 12:01")
              && q.keys == QStringList({QStringLiteral("uid-a"), QStringLiteral("uid-a"), QStringLiteral("uid-b")}),
          "and its title, line and key");
    check(host.playbackGeneration() == 21 && host.playbackState() == DecoderHost::PlaybackPreparing
              && host.playbackMode() == DecoderHost::PlaybackPlaylist
              && host.playbackOrigin() == QStringLiteral("history")
              && host.playbackPath() == QStringLiteral("/r/a2.wav") && host.playbackTitle() == QStringLiteral("TG 0")
              && host.playbackKey() == QStringLiteral("uid-a") && host.playbackCallIndex() == 0
              && host.playbackCallCount() == 2 && host.playbackPartOrdinal() == 2 && host.playbackPartCount() == 3
              && host.playbackToken() == 0 && !host.playbackCanSeek(),
          "it reads Preparing at its first item at once, as call 1 of 2, part 2 of 3");
    check(host.playbackSize() == 1000 && host.playbackMtimeSec() == 1754714002 && host.playbackMtimeNanos() == 502
              && host.property("playbackSize").toLongLong() == 1000,
          "with the identity the play listed for it");
    check(host.playbackHoldPath().isEmpty(), "a playlist holds no file in the store");
    check(r.rechecks == 1 && seen.missing == QStringList({QStringLiteral("/r/old.wav")}),
          "the recheck list goes to the store with the play");

    // Refused before it reaches the player: nothing changes.
    const auto refused = [&](const QVariantList& items, int mode, const char* why) {
        const int plays = r.arrayPlays;
        const int changed = seen.changed;
        check(host.playRecordings(items, mode, QStringLiteral("history")) == 0 && r.arrayPlays == plays
                  && seen.changed == changed && host.playbackGeneration() == 21,
              why);
    };
    QVariantList items = three_items();
    refused({}, DecoderHost::PlaybackPlaylist, "no items is refused");
    refused(items, 3, "a mode that is none is refused");
    QVariantMap pathless = items.at(1).toMap();
    pathless.remove(QStringLiteral("path"));
    refused({items.at(0), pathless}, DecoderHost::PlaybackPlaylist, "an item with no path is refused");
    QVariantMap hole = items.at(2).toMap();
    hole.insert(QStringLiteral("call"), 2);
    refused({items.at(0), hole}, DecoderHost::PlaybackPlaylist, "a hole in the calls is refused");
    refused({items.at(2)}, DecoderHost::PlaybackPlaylist, "calls that start past 0 are refused");
    refused({items.at(2), items.at(0)}, DecoderHost::PlaybackPlaylist, "calls going back are refused");
    refused(items, DecoderHost::PlaybackParts, "parts of two calls are refused");
    refused({items.at(0), items.at(1)}, DecoderHost::PlaybackSingle, "a single play of two items is refused");
    // #909 R63: a part numbered outside its count is refused before the platform sees it, as the player would refuse
    // it only after replacing what plays.
    for (const auto& numbering : {std::pair<int, int>{0, 1}, std::pair<int, int>{3, 2}, std::pair<int, int>{1, 0}}) {
        QVariantMap outside = items.at(0).toMap();
        outside.insert(QStringLiteral("partOrdinal"), numbering.first);
        outside.insert(QStringLiteral("partCount"), numbering.second);
        refused({outside}, DecoderHost::PlaybackPlaylist, "a part outside its call's count is refused");
    }
    QVariantMap wordy = items.at(0).toMap();
    wordy.insert(QStringLiteral("partOrdinal"), QStringLiteral("first"));
    refused({wordy}, DecoderHost::PlaybackPlaylist, "a part ordinal that is no number is refused");
    // R80: each integer is read whole and in 64 bits before it is narrowed: 2^32 (which toInt() reads as 0), as a
    // number and as text, a fraction and text with junk after its digits are refused, the play open left playing.
    for (const char* field : {"call", "partOrdinal", "partCount", "mtimeNanos"}) {
        const QVariant tooWide[] = {QVariant(qint64{4294967296}), QVariant(QStringLiteral("4294967296"))};
        for (const QVariant& wide : tooWide) {
            QVariantMap item = items.at(0).toMap();
            item.insert(QString::fromLatin1(field), wide);
            refused({item}, DecoderHost::PlaybackPlaylist, "an integer past 32 bits is refused, not narrowed");
        }
    }
    for (const char* field : {"call", "partOrdinal", "partCount", "mtimeNanos", "mtimeSec", "size"}) {
        // M1: text with a NUL inside is refused too, never read as the number before the NUL.
        const QString nul = QStringLiteral("1") + QChar(0) + QStringLiteral("x");
        const QVariant malformed[] = {QVariant(1.5), QVariant(QStringLiteral("1x")), QVariant(QStringLiteral(" 1")),
                                      QVariant(nul)};
        for (const QVariant& odd : malformed) {
            QVariantMap item = items.at(0).toMap();
            item.insert(QString::fromLatin1(field), odd);
            refused({item}, DecoderHost::PlaybackPlaylist, "a fraction or text with junk is refused");
        }
    }
    QVariantMap wholeForms = items.at(0).toMap();
    wholeForms.insert(QStringLiteral("partOrdinal"), 1.0);
    wholeForms.insert(QStringLiteral("size"), QStringLiteral("96044"));
    r.nextGeneration = 21;
    check(host.playRecordings({wholeForms}, DecoderHost::PlaybackPlaylist, QStringLiteral("history")) == 21
              && r.request.partOrdinals == QList<int>{1} && r.request.sizes == QList<qint64>{96044},
          "#909 R80: a whole double and decimal text are taken, as the numbers they are");
    // #909: the store lists every recording's identity, so a queued item without one is malformed, refused before the
    // platform sees it; the play now open (21) plays on.
    for (const int mode : {int{DecoderHost::PlaybackParts}, int{DecoderHost::PlaybackPlaylist}}) {
        for (const char* field : {"size", "mtimeSec", "mtimeNanos"}) {
            QVariantMap bare = items.at(1).toMap();
            bare.remove(QString::fromLatin1(field));
            refused({items.at(0), bare}, mode, "a queued item without its identity is refused");
        }
        QVariantMap negative = items.at(1).toMap();
        negative.insert(QStringLiteral("size"), qint64{-1});
        refused({items.at(0), negative}, mode, "a queued item with a negative size is refused");
        QVariantMap word = items.at(1).toMap();
        word.insert(QStringLiteral("mtimeSec"), QStringLiteral("soon"));
        refused({items.at(0), word}, mode, "a queued item whose identity is no number is refused");
        // R75: nanoseconds no file identity has.
        for (const int nanos : {-1, 1000000000}) {
            QVariantMap impossible = items.at(1).toMap();
            impossible.insert(QStringLiteral("mtimeNanos"), nanos);
            refused({items.at(0), impossible}, mode, "a queued item with impossible nanoseconds is refused");
        }
    }
    r.nextGeneration = 22;
    check(host.playRecordings({items.at(0), items.at(1)}, DecoderHost::PlaybackParts, QString()) == 22,
          "a sheet's parts of one call are taken");
    check(host.playbackMode() == DecoderHost::PlaybackParts && host.playbackHoldPath().isEmpty()
              && r.request.mode == DecoderHost::PlaybackParts,
          "as parts, holding no file");
    r.nextGeneration = 23;
    const QVariantMap byPath{{QStringLiteral("path"), QStringLiteral("/r/one.wav")}};
    check(host.playRecordings({byPath}, DecoderHost::PlaybackSingle, QString()) == 23
              && r.request.sizes == QList<qint64>{-1},
          "a single item names its file by path alone, no identity needed");
    check(r.request.calls == QList<int>{0} && r.request.partOrdinals == QList<int>{1}
              && r.request.partCounts == QList<int>{1} && r.request.mtimeSecs == QList<qint64>{0}
              && r.request.mtimeNanos == QList<int>{0},
          "#909 R63: as part 1 of 1 of call 0, as the player's Item(path) is");
    // M4: a key holding no value is missing to the check and the request alike: a part 1 of 1, of call 0.
    r.nextGeneration = 24;
    QVariantMap valueless = byPath;
    for (const char* key : {"partOrdinal", "partCount", "call", "size", "mtimeSec", "mtimeNanos"}) {
        valueless.insert(QString::fromLatin1(key), QVariant());
    }
    check(host.playRecordings({valueless}, DecoderHost::PlaybackSingle, QString()) == 24
              && r.request.partOrdinals == QList<int>{1} && r.request.partCounts == QList<int>{1}
              && r.request.calls == QList<int>{0} && r.request.sizes == QList<qint64>{-1},
          "#909 M4: keys holding no value read as absent, as the check read them");
}

/* #909: one record publishes every reading at once, its item's path, title and key from the play's own items. */
static void
check_playlist_record() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    reset_recordings();
    PlatformRecordings& r = recordings();
    r.nextGeneration = 30;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    PlaybackSignals seen(host);
    StatusFields f;
    f.generation = 30;
    f.item = 2;
    f.token = 41;
    f.call = 1;
    f.calls = 2;
    f.part = 1;
    f.parts = 1;
    f.position = 1200;
    f.duration = 31000;
    f.skipped = 1;
    f.serial = 0;
    r.status = f.text();
    host.refresh();
    check(seen.changed == 1 && seen.moved == 1, "one record is one change, and one move");
    check(host.playbackPath() == QStringLiteral("/r/b1.wav") && host.playbackTitle() == QStringLiteral("TG 1")
              && host.playbackKey() == QStringLiteral("uid-b") && host.playbackToken() == 41
              && host.playbackCallIndex() == 1 && host.playbackCallCount() == 2 && host.playbackPartOrdinal() == 1
              && host.playbackPartCount() == 1 && host.playbackSkipped() == 1 && host.playbackCanSeek()
              && host.playbackState() == DecoderHost::PlaybackPlaying && host.playbackPositionMs() == 1200
              && host.playbackDurationMs() == 31000,
          "the item the record names, from the play's items");
    check(host.playbackSize() == 1001 && host.playbackMtimeSec() == 1754714001 && host.playbackMtimeNanos() == 501,
          "and the identity the play listed for it");

    // A position tick: one read, one parse, a move and no change; the recheck list is not asked.
    const int reads = r.statusReads;
    const int rechecks = r.rechecks;
    f.position = 1450;
    r.status = f.text();
    host.refresh();
    check(r.statusReads == reads + 1 && r.rechecks == rechecks && seen.changed == 1 && seen.moved == 2
              && host.playbackPositionMs() == 1450,
          "a position tick moves the position only");

    f.gap = 1;
    f.canSeek = 0;
    f.position = 31000;
    r.status = f.text();
    host.refresh();
    check(host.playbackGap() && !host.playbackCanSeek() && seen.changed == 2, "the gap is published");
    f.gap = 0;
    f.state = DecoderHost::PlaybackPaused;
    f.interrupted = 1;
    r.status = f.text();
    host.refresh();
    check(host.playbackInterrupted() && host.playbackState() == DecoderHost::PlaybackPaused,
          "an interruption is published");
    f.interrupted = 0;
    f.paused = QStringLiteral("unavailable");
    r.status = f.text();
    host.refresh();
    check(host.playbackPausedReason() == QStringLiteral("unavailable") && host.playbackError().isEmpty(),
          "a resume refused the audio reads paused, unavailable, with no error");
    // Refused again: the same reading but for the refusal count, which is news on its own.
    const int refusedChanges = seen.changed;
    f.refusals = 1;
    r.status = f.text();
    host.refresh();
    check(host.playbackRefusals() == 1 && seen.changed == refusedChanges + 1,
          "a refusal read again moves the count, published as a change");
    f.skipCall = 1;
    f.skipCount = 2;
    r.status = f.text();
    host.refresh();
    check(host.playbackSkipNoticeCall() == 1 && host.playbackSkipNoticeCount() == 2
              && host.property("playbackSkipNoticeCall").toInt() == 1 && seen.changed == refusedChanges + 2,
          "the skip notice's call and count are published");
    f.skipCall = -1;
    f.skipCount = 0;
    r.status = f.text();
    host.refresh();
    f.seeksLanded = 1;
    r.status = f.text();
    host.refresh();
    check(host.playbackSeeksLanded() == 1 && host.property("playbackSeeksLanded").toInt() == 1
              && seen.changed == refusedChanges + 4,
          "#909 R56: a landing the player confirmed is counted and published as a change");
    f.seeksLanded = 0;
    r.status = f.text() + QStringLiteral("\t0");
    host.refresh();
    check(host.playbackSeeksLanded() == 1, "a record with a field too many is no record");
    f.seeksLanded = 1;
    f.canNext = 1;
    r.status = f.text();
    host.refresh();
    check(host.playbackCanNext() && host.property("playbackCanNext").toBool() && seen.changed == refusedChanges + 5,
          "#909: Next as the player offers it is published, as a change");
    const qint64 kept = host.playbackPositionMs();
    const qint64 position = f.position;
    f.canNext = 2;
    f.position = kept + 7000; // a record taken would move the position
    r.status = f.text();
    host.refresh();
    check(host.playbackCanNext() && host.playbackPositionMs() == kept,
          "a can-next flag that is neither 0 nor 1 is no record: nothing of it is taken");
    f.position = position;
    f.canNext = 0;
    r.status = f.text();
    host.refresh();
    check(!host.playbackCanNext(), "no Next offered: none published");
    const qint64 shownBefore = host.playbackPositionMs();
    // Every number read whole: a state field with trailing data, a NUL or a leading space is no record, so a
    // "4" prefix (Failed) never closes a play still running.
    for (const QString& state : {QStringLiteral("4x"), QStringLiteral("4") + QChar(0), QStringLiteral(" 4")}) {
        QStringList fields = f.text().split(QLatin1Char('\t'));
        fields[1] = state;
        r.status = fields.join(QLatin1Char('\t'));
        host.refresh();
        check(host.playbackState() != DecoderHost::PlaybackFailed && host.playbackGeneration() == f.generation
                  && host.playbackPositionMs() == shownBefore,
              "#909: a state field not wholly a number is no record, the play left open");
    }

    f.item = 3;
    f.paused.clear();
    r.status = f.text();
    host.refresh();
    check(host.playbackPausedReason() == QStringLiteral("unavailable"),
          "a record naming no item of the play is not its");
    f.item = -1;
    f.state = DecoderHost::PlaybackPreparing;
    r.status = f.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackPreparing && host.playbackPath() == QStringLiteral("/r/b1.wav"),
          "a record naming none keeps the item shown");
    // Each malformed record would show something new (Playing, another position, the gap) were it read.
    StatusFields bad = f;
    bad.state = DecoderHost::PlaybackPlaying;
    bad.position = 7777;
    bad.gap = 1;
    const int changed = seen.changed;
    const int moved = seen.moved;
    const auto unread = [&](const QString& record, const char* why) {
        r.status = record;
        host.refresh();
        check(seen.changed == changed && seen.moved == moved && host.playbackState() == DecoderHost::PlaybackPreparing
                  && host.playbackPositionMs() != 7777 && !host.playbackGap(),
              why);
    };
    unread(bad.text() + QStringLiteral("\t0"), "a record with a field too many says nothing");
    unread(bad.text().replace(QStringLiteral("\t-1\t"), QStringLiteral("\tx\t")),
           "a record with a number that is none says nothing");
    bad.gap = 2;
    unread(bad.text(), "a record with a flag that is neither 0 nor 1 says nothing");
    // A reason the player never writes, though lower-case letters, is no record: each field has its own codes.
    bad.gap = 1;
    StatusFields code = bad;
    code.state = DecoderHost::PlaybackStopped;
    code.ended = QStringLiteral("finishedd");
    unread(code.text(), "an ended reason the player never writes says nothing");
    code.ended = QStringLiteral("user");
    unread(code.text(), "nor a paused reason in the ended field");
    code = bad;
    code.paused = QStringLiteral("finished");
    unread(code.text(), "nor an ended reason in the paused field");
    code = bad;
    code.paused = QStringLiteral("phonecall");
    unread(code.text(), "nor an unknown paused reason");
    code = bad;
    code.state = DecoderHost::PlaybackFailed;
    code.error = QStringLiteral("unsupported");
    unread(code.text(), "nor an error the player never writes");
    // #909 (R49): 5 is a start asked for and not yet made; a state past it is still no record.
    code = bad;
    code.state = DecoderHost::PlaybackStarting + 1;
    unread(code.text(), "nor a state the player never writes");
    StatusFields good = bad;
    good.paused = QStringLiteral("noisy");
    r.status = good.text();
    host.refresh();
    check(host.playbackPausedReason() == QStringLiteral("noisy") && host.playbackGap(), "a known reason is read");
    StatusFields starting = good;
    starting.state = DecoderHost::PlaybackStarting;
    starting.gap = 0;
    starting.paused.clear();
    r.status = starting.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackStarting && host.property("playbackState").toInt() == 5
              && host.playbackGeneration() == f.generation,
          "a starting record is read as starting, its play still open");
}

/* #909: a play that ended from the platform (a notification Stop, its end, a failure) keeps its last reading under
 * its generation, and nothing is read while no play is open. */
static void
check_playlist_terminal_record() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    reset_recordings();
    PlatformRecordings& r = recordings();
    for (int poll = 0; poll < 3; ++poll) {
        host.refresh();
    }
    check(r.statusReads == 0, "no status is read before the first play");
    r.nextGeneration = 40;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    check(host.playbackItemsHeld() == 3, "an open play keeps its items for its readings");
    StatusFields stopped = ended_record(40, DecoderHost::PlaybackStopped, QStringLiteral("stopped"));
    stopped.item = 1;
    stopped.call = 0;
    stopped.calls = 2;
    r.status = stopped.text();
    host.refresh();
    check(host.playbackGeneration() == 40 && host.playbackState() == DecoderHost::PlaybackStopped
              && host.playbackEndedReason() == QStringLiteral("stopped")
              && host.playbackPath() == QStringLiteral("/r/a3.wav"),
          "a Stop from the notification ends the play, its last reading kept under its generation");
    // #909 (R43): the terminal poll lets the items go; the reading published keeps what its item named.
    check(host.playbackItemsHeld() == 0, "the ended play's items are let go");
    check(host.playbackTitle() == QStringLiteral("TG 0") && host.playbackKey() == QStringLiteral("uid-a")
              && host.playbackSize() == 1000 && host.playbackMtimeSec() == 1754714003 && host.playbackCallCount() == 2,
          "and the published reading is unchanged");
    const int reads = r.statusReads;
    for (int poll = 0; poll < 3; ++poll) {
        host.refresh();
    }
    check(r.statusReads == reads && host.playbackPath() == QStringLiteral("/r/a3.wav"),
          "an ended play is read no more, its reading kept");
    r.commands.clear();
    host.stopPlaybackGeneration(40);
    host.nextPlayback();
    host.pausePlaybackFor(1);
    check(r.commands.isEmpty() && host.playbackEndedReason() == QStringLiteral("stopped"),
          "and nothing is sent for it any more");

    r.nextGeneration = 41;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    StatusFields unplayable =
        ended_record(41, DecoderHost::PlaybackFailed, QStringLiteral("unplayable"), QStringLiteral("failed"));
    unplayable.skipped = 3;
    r.status = unplayable.text();
    host.refresh();
    check(host.playbackGeneration() == 41 && host.playbackState() == DecoderHost::PlaybackFailed
              && host.playbackError() == QStringLiteral("failed")
              && host.playbackEndedReason() == QStringLiteral("unplayable") && host.playbackSkipped() == 3,
          "a playlist nothing of which could play ends failed, unplayable");

    r.nextGeneration = 42;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    r.commands.clear();
    host.stopPlaybackGeneration(41);
    check(r.commands.isEmpty() && host.playbackGeneration() == 42 && host.playbackItemsHeld() == 3,
          "a stop for another play leaves this one alone");
    host.stopPlaybackGeneration(42);
    check(r.commands == QStringList({QStringLiteral("stopGeneration 42")}) && host.playbackGeneration() == 0
              && host.playbackState() == DecoderHost::PlaybackStopped && host.playbackPath().isEmpty()
              && host.playbackItemsHeld() == 0,
          "the bar's stop names its play, and closes it, its items let go");
    const int after = r.statusReads;
    host.refresh();
    check(r.statusReads == after, "and nothing is read once it is closed");
}

/* #909: the paths the player found gone or changed reach the store when the serial moves, on every return to the
 * foreground and with every play, each once. */
static void
check_playlist_recheck() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    reset_recordings();
    PlatformRecordings& r = recordings();
    PlaybackSignals seen(host);
    r.nextGeneration = 50;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    check(r.rechecks == 1 && seen.missing.isEmpty(), "a play takes the list, empty here");
    StatusFields f;
    f.generation = 50;
    f.serial = 3;
    r.status = f.text();
    host.refresh();
    check(r.rechecks == 2, "the first record's serial is news");
    host.refresh();
    check(r.rechecks == 2, "the same serial again is not");
    r.recheck = {QStringLiteral("/r/a2.wav")};
    f.serial = 4;
    f.item = 1;
    f.skipped = 1;
    r.status = f.text();
    host.refresh();
    check(r.rechecks == 3 && seen.missing == QStringList({QStringLiteral("/r/a2.wav")}),
          "a moved serial hands the store the path found gone");

    // Parts: a part gone ends the play as missing, and its path comes through the list, not from the reading.
    r.nextGeneration = 51;
    const QVariantList items = three_items();
    (void)host.playRecordings({items.at(0), items.at(1)}, DecoderHost::PlaybackParts, QString());
    seen.missing.clear();
    StatusFields gone =
        ended_record(51, DecoderHost::PlaybackFailed, QStringLiteral("failed"), QStringLiteral("missing"));
    gone.serial = 4;
    r.status = gone.text();
    host.refresh();
    check(host.playbackError() == QStringLiteral("missing") && seen.missing.isEmpty(),
          "a part gone is not reported from the reading");

    // The play over (its terminal record taken, nothing open), a late Gone (its last item's open, past its
    // timeout, found the file gone) moves the list's serial: the next poll hands it to the store, without reading the
    // ended play's record or reopening it.
    {
        const int readsAfterEnd = r.statusReads;
        const int rechecksAfterEnd = r.rechecks;
        r.recheckSerial = 4;
        host.refresh();
        check(r.rechecks == rechecksAfterEnd, "a poll with no play open: the serial the end left is not news");
        r.recheck = {QStringLiteral("/r/late.wav")};
        r.recheckSerial = 5;
        seen.missing.clear();
        host.refresh();
        check(seen.missing == QStringList({QStringLiteral("/r/late.wav")}) && r.statusReads == readsAfterEnd
                  && host.playbackError() == QStringLiteral("missing"),
              "#909: a late recheck after the end reaches the store at the next poll, the end left as it was");
        host.refresh();
        check(r.rechecks == rechecksAfterEnd + 1, "the same serial again is not news");
        r.recheckSerial = -1;
        seen.missing.clear();
    }

    // Away and back: read at once, and the list taken even with no play open.
    const int reads = r.statusReads;
    const int rechecks = r.rechecks;
    host.noteApplicationState(Qt::ApplicationActive);
    check(r.statusReads == reads && r.rechecks == rechecks, "an Active with no leave first is nothing new");
    host.noteApplicationState(Qt::ApplicationInactive);
    host.noteApplicationState(Qt::ApplicationSuspended);
    r.recheck = {QStringLiteral("/r/a3.wav")};
    host.noteApplicationState(Qt::ApplicationActive);
    check(r.statusReads == reads && r.rechecks == rechecks + 1
              && seen.missing == QStringList({QStringLiteral("/r/a3.wav")}),
          "back in the foreground with no play open: the list is taken, the status not read");

    r.nextGeneration = 52;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    StatusFields finished = ended_record(52, DecoderHost::PlaybackStopped, QStringLiteral("finished"));
    finished.serial = 4;
    r.status = finished.text();
    host.noteApplicationState(Qt::ApplicationHidden);
    const int before = r.rechecks;
    host.noteApplicationState(Qt::ApplicationActive);
    check(host.playbackEndedReason() == QStringLiteral("finished") && host.playbackGeneration() == 52
              && r.rechecks == before + 1,
          "back in the foreground with a play open: its end is read at once, and the list taken");

    // R51: Inactive is a leave too (split screen: visible, not active). The play finishes between polls; back to
    // Active, the end is read and published at once, before the bar can say its waiting start.
    r.nextGeneration = 53;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    StatusFields playingNow;
    playingNow.generation = 53;
    playingNow.item = 0;
    playingNow.token = 9;
    r.status = playingNow.text();
    host.refresh();
    check(host.playbackState() == DecoderHost::PlaybackPlaying, "the playlist plays");
    host.noteApplicationState(Qt::ApplicationInactive);
    r.status = ended_record(53, DecoderHost::PlaybackStopped, QStringLiteral("finished")).text();
    const int readsBefore = r.statusReads;
    host.noteApplicationState(Qt::ApplicationActive);
    check(r.statusReads == readsBefore + 1 && host.playbackEndedReason() == QStringLiteral("finished"),
          "Inactive then Active: the end is read at once");
    const int idle = r.statusReads;
    host.noteApplicationState(Qt::ApplicationInactive);
    host.noteApplicationState(Qt::ApplicationActive);
    check(r.statusReads == idle, "and with no play open no status is read");
}

/* #909: item commands carry the play token of the gesture; one for another recording is dropped, shown nowhere. */
static void
check_playlist_commands() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    reset_recordings();
    PlatformRecordings& r = recordings();
    r.nextGeneration = 60;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    r.commands.clear();
    host.seekPlaybackFor(0, 100);
    host.pausePlaybackFor(0);
    check(r.commands.isEmpty(), "before the first record no recording is open to steer");
    StatusFields f;
    f.generation = 60;
    f.token = 71;
    f.position = 500;
    r.status = f.text();
    host.refresh();
    PlaybackSignals seen(host);
    host.seekPlaybackFor(70, 9000);
    host.pausePlaybackFor(70);
    host.resumePlaybackFor(72);
    check(r.commands.isEmpty() && host.playbackPositionMs() == 500 && seen.moved == 0,
          "a stale token's commands are dropped, with no position shown");
    host.seekPlaybackFor(71, 9000);
    host.pausePlaybackFor(71);
    host.resumePlaybackFor(71);
    check(r.commands
              == QStringList(
                  {QStringLiteral("seekFor 71 9000"), QStringLiteral("pauseFor 71"), QStringLiteral("resumeFor 71")}),
          "the current token's reach the player");
    // The token is the one the last poll read: the player may be on the next recording by now and drop the seek, so the
    // host shows nothing of it, and only the player's record moves the position.
    check(host.playbackPositionMs() == 500 && seen.moved == 0 && seen.changed == 0, "a seek shows nothing itself");
    f.position = 9000;
    r.status = f.text();
    host.refresh();
    check(host.playbackPositionMs() == 9000 && seen.moved == 1 && seen.changed == 0,
          "the player's record shows where it landed");
    f.position = 500;
    f.canSeek = 0;
    r.status = f.text();
    host.refresh();
    r.commands.clear();
    host.seekPlaybackFor(71, 20000);
    check(r.commands == QStringList({QStringLiteral("seekFor 71 20000")}) && host.playbackPositionMs() == 500,
          "a seek where none moves it is sent, never shown");
    r.commands.clear();
    host.nextPlayback();
    host.previousPlayback();
    host.pausePlayback();
    host.resumePlayback();
    check(r.commands
              == QStringList({QStringLiteral("next"), QStringLiteral("previous"), QStringLiteral("pause"),
                              QStringLiteral("resume")}),
          "the bar's queue-wide commands reach the player");

    const QTemporaryDir dir;
    r.nextGeneration = 61;
    host.playRecording(temp_recording(dir, "one.wav", "RIFF"));
    r.commands.clear();
    host.nextPlayback();
    host.previousPlayback();
    check(r.commands.isEmpty(), "a single recording has no next or previous");
}

/* #909 replacement point: a refused play leaves what plays playing; an accepted one has replaced it, and owns every
 * failure after, even one at its start. */
static void
check_playlist_replacement() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    reset_recordings();
    PlatformRecordings& r = recordings();
    r.nextGeneration = 80;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    StatusFields f;
    f.generation = 80;
    f.token = 90;
    r.status = f.text();
    host.refresh();
    r.commands.clear();
    r.nextGeneration = 0;
    check(host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history")) == 0,
          "a play the player refuses before taking it answers 0");
    check(r.commands.isEmpty() && host.playbackGeneration() == 80 && host.playbackToken() == 90
              && host.playbackState() == DecoderHost::PlaybackPlaying,
          "and what plays plays on, its readings untouched");
    host.refresh();
    check(host.playbackGeneration() == 80 && host.playbackState() == DecoderHost::PlaybackPlaying,
          "and is still polled");

    r.nextGeneration = 81;
    check(host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history")) == 81,
          "an accepted play answers its generation");
    check(host.playbackGeneration() == 81 && host.playbackState() == DecoderHost::PlaybackPreparing
              && host.playbackToken() == 0,
          "and has replaced what played");
    host.refresh();
    check(host.playbackGeneration() == 81 && host.playbackState() == DecoderHost::PlaybackPreparing,
          "the replaced play's late record is not published");
    r.status = ended_record(81, DecoderHost::PlaybackFailed, QStringLiteral("start"), QStringLiteral("failed")).text();
    host.refresh();
    check(host.playbackGeneration() == 81 && host.playbackState() == DecoderHost::PlaybackFailed
              && host.playbackEndedReason() == QStringLiteral("start"),
          "a service that would not start ends the new play, under its own generation");

    r.nextGeneration = 82;
    (void)host.playRecordings(three_items(), DecoderHost::PlaybackPlaylist, QStringLiteral("history"));
    f.generation = 82;
    f.state = DecoderHost::PlaybackPreparing;
    r.status = f.text();
    host.refresh();
    r.status =
        ended_record(82, DecoderHost::PlaybackFailed, QStringLiteral("failed"), QStringLiteral("unavailable")).text();
    host.refresh();
    check(host.playbackGeneration() == 82 && host.playbackError() == QStringLiteral("unavailable")
              && host.playbackEndedReason() == QStringLiteral("failed"),
          "a focus refused at its start ends the new play, and the old one is not brought back");
}

/* @p selection with each of its files as the store selects them (sizes, mtimeSecs, mtimeNanos), read now; zeros for
 * one already gone. */
static QVariantMap
selected(QVariantMap selection) {
    QVariantList sizes;
    QVariantList secs;
    QVariantList nanos;
    for (const QString& path : selection.value(QStringLiteral("paths")).toStringList()) {
        dsd_file_identity_t file{};
        (void)dsd_path_file_identity(path.toUtf8().constData(), &file);
        sizes.append(static_cast<qint64>(file.size));
        secs.append(static_cast<qint64>(file.mtime_s));
        nanos.append(static_cast<int>(file.mtime_ns));
    }
    selection.insert(QStringLiteral("sizes"), sizes);
    selection.insert(QStringLiteral("mtimeSecs"), secs);
    selection.insert(QStringLiteral("mtimeNanos"), nanos);
    return selection;
}

/* Pump the GUI thread until the host's transfer ends, for at most about five seconds. */
static bool
wait_for(const std::function<bool()>& done) {
    for (int i = 0; i < 1000 && !done(); ++i) {
        QCoreApplication::processEvents();
        QThread::msleep(5);
    }
    return done();
}

/* #708 D9: exports and saves run on the host's worker, count what is there, and report their end on the GUI thread. */
static void
check_recording_transfers() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    const QTemporaryDir dir;
    const QString a = temp_recording(dir, "a.wav", QByteArray(100, 'a'));
    const QString b = temp_recording(dir, "b.wav", QByteArray(250, 'b'));
    const QString gone = dir.filePath(QStringLiteral("gone.wav"));
    const QString document = QStringLiteral("content://com.example.documents/document/calls.zip");
    reset_recordings();
    PlatformRecordings& r = recordings();
    DecoderHostAndroid host;
    check(host.recordingExportSupported(), "the Android host exports ZIPs");
    QList<QList<int>> finished;
    QStringList reported;
    QObject::connect(
        &host, &DecoderHost::recordingTransferFinished,
        [&finished](int selection, int result, int missing) { finished.append({selection, result, missing}); });
    QObject::connect(&host, &DecoderHost::recordingFilesMissing,
                     [&reported](const QStringList& paths) { reported += paths; });

    r.hold = true;
    const QVariantMap selection = {{"selection", 5},
                                   {"paths", QStringList({a, gone, b})},
                                   {"names", QStringList({"S/a.wav", "S/gone.wav", "S/b.wav"})},
                                   {"bytes", 999}};
    check(host.exportRecordings(selected(selection), document), "an export begins");
    check(r.entered.tryAcquire(1, 5000), "the export reaches the platform");
    check(with_transfer([](const PlatformRecordings& seen) { return seen.onWorker; }),
          "on the transfer worker, not the GUI thread");
    check(with_transfer([&](const PlatformRecordings& seen) {
              return seen.paths == QStringList({a, b}) && seen.names == QStringList({"S/a.wav", "S/b.wav"}) && seen.zip
                     && seen.reference == document;
          }),
          "with the files that are there, named in order");
    check(wait_for([&host]() { return host.recordingTransferTotalBytes() == 350; }),
          "its total is what the worker counted");
    r.progress = 120;
    host.refresh();
    check(host.recordingTransferActive() && host.recordingTransferBytes() == 120, "a poll publishes its progress");
    // The held platform call returns once it sees its own cancel, as RecordingExport's does.
    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("2")}; });
    host.cancelRecordingTransfer();
    check(r.cancelled.load() == r.transferId.load(), "a cancel names the running transfer");
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "the export ends");
    check(finished.value(0) == QList<int>({5, DecoderHost::TransferCancelled, 1}) && reported == QStringList({gone}),
          "cancelled, the file found gone counted and reported");
    check(!host.recordingTransferActive(), "and nothing runs");
    r.hold = false;

    // A save is the same transfer of one file, not zipped; the platform's own finds come back too.
    finished.clear();
    reported.clear();
    with_transfer(
        [](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("0"), QStringLiteral("/vanished.wav")}; });
    const qint64 first = r.transferId.load();
    check(host.saveRecording(selected({{"selection", 6}, {"paths", QStringList({b})}, {"bytes", 250}}), document),
          "a save begins");
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "the save ends");
    check(with_transfer([&](const PlatformRecordings& seen) {
              return !seen.zip && seen.paths == QStringList({b}) && seen.names.isEmpty();
          }) && r.transferId.load() > first,
          "a save is one file, not zipped, under a new id");
    check(finished.value(0) == QList<int>({6, DecoderHost::TransferDone, 1})
              && reported == QStringList({"/vanished.wav"}),
          "done, with what the platform found gone");

    // Nothing there: the platform is never asked.
    finished.clear();
    const int transfers = r.transfers.load();
    host.saveRecording(selected({{"selection", 7}, {"paths", QStringList({gone})}}), document);
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "a save of a gone file ends");
    check(finished.value(0) == QList<int>({7, DecoderHost::TransferMissing, 1}) && r.transfers.load() == transfers,
          "as missing, without the platform");

    // #902: a file that is not the one selected (here written to since) stops the whole transfer before the platform
    // is asked, and is reported so the store looks at it again; the files go to the platform as selected.
    finished.clear();
    reported.clear();
    const int asked = r.transfers.load();
    const QVariantMap changedSelection =
        selected({{"selection", 11}, {"paths", QStringList({a, b})}, {"names", QStringList({"S/a.wav", "S/b.wav"})}});
    write_file(b, QByteArray(260, 'c'));
    host.exportRecordings(changedSelection, document);
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "an export of a changed file ends");
    check(finished.value(0).value(1) == DecoderHost::TransferChanged && r.transfers.load() == asked
              && reported == QStringList({b}),
          "as changed, without the platform, the changed file looked at again");
    write_file(b, QByteArray(250, 'b')); // b as the later cases read it
    finished.clear();
    with_transfer(
        [](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("6"), QStringLiteral("/x.wav")}; });
    host.exportRecordings(
        selected({{"selection", 12}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}}), document);
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "an export the platform found changed ends");
    check(finished.value(0).value(1) == DecoderHost::TransferChanged
              && with_transfer([&](const PlatformRecordings& seen) {
                     return seen.expected.size() == 1 && seen.expected.first().size == 100;
                 }),
          "the platform's changed answer passes through, and it was handed the file as selected");
    // #902: the selection's token goes with the transfer. Stale before the worker reads a file (the store read storage
    // again meanwhile): changed, the platform never asked. While RecordingExport runs, the JNI check answers from the
    // running transfer's token, and nothing once it ended.
    auto reads = std::make_shared<std::atomic<quint64>>(0U);
    host.setRecordingSelectionCheck([reads](int, DecoderHost::RecordingSelectionToken* token) {
        *token = DecoderHost::RecordingSelectionToken(reads, reads->load());
        return true;
    });
    r.hold = true;
    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("0")}; });
    finished.clear();
    while (r.entered.tryAcquire(1, 0)) {} // earlier transfers' entries, not waited on
    check(
        host.exportRecordings(
            selected({{"selection", 14}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}}), document),
        "an export with a token begins");
    check(r.entered.tryAcquire(1, 5000), "it reaches the platform");
    const qint64 transfer = r.transferId.load();
    const bool standsWhileRunning = DecoderHostAndroid::recordingSelectionCurrent(transfer);
    reads->fetch_add(1U);
    const bool staleOnceRead = !DecoderHostAndroid::recordingSelectionCurrent(transfer);
    r.released.release();
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "it ends");
    r.hold = false;
    check(standsWhileRunning && staleOnceRead && !DecoderHostAndroid::recordingSelectionCurrent(transfer),
          "the JNI check answers from the running transfer's token, and for nothing once it ended");
    finished.clear();
    const int beforeStale = r.transfers.load();
    host.setRecordingSelectionCheck([reads](int, DecoderHost::RecordingSelectionToken* token) {
        *token = DecoderHost::RecordingSelectionToken(reads, reads->load() - 1U); // read again since
        return true;
    });
    host.exportRecordings(
        selected({{"selection", 15}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}}), document);
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "an export whose token went stale ends");
    check(finished.value(0) == QList<int>({15, DecoderHost::TransferChanged, 0}) && r.transfers.load() == beforeStale,
          "as changed, naming no file, without the platform");
    host.setRecordingSelectionCheck({});

    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("0")}; });
    finished.clear();
    host.exportRecordings({{"selection", 13}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}},
                          document);
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "an export with no selected files ends");
    check(finished.value(0).value(1) == DecoderHost::TransferFailed, "and fails: nothing says what to read");

    // An answer the host cannot read fails.
    for (const QStringList& answer : {QStringList(), QStringList({QStringLiteral("x")}), QStringList({"9"})}) {
        finished.clear();
        with_transfer([&answer](PlatformRecordings& seen) { return seen.answer = answer; });
        host.exportRecordings(
            selected({{"selection", 8}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}}), document);
        check(wait_for([&finished]() { return !finished.isEmpty(); }), "the export ends");
        check(finished.value(0).value(1) == DecoderHost::TransferFailed, "an answer that cannot be read fails");
    }

    // A file URL: the base host's copy, still off the GUI thread; no ZIP goes there.
    finished.clear();
    const QString copy = dir.filePath(QStringLiteral("copy.wav"));
    host.saveRecording(selected({{"selection", 9}, {"paths", QStringList({b})}}), QUrl::fromLocalFile(copy).toString());
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "a save to a file ends");
    check(finished.value(0) == QList<int>({9, DecoderHost::TransferDone, 0}) && read_file(copy) == QByteArray(250, 'b'),
          "a save to a file URL copies the recording");
    finished.clear();
    host.exportRecordings(
        selected({{"selection", 10}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}}),
        QUrl::fromLocalFile(dir.filePath(QStringLiteral("x.zip"))).toString());
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "a ZIP to a file ends");
    check(finished.value(0).value(1) == DecoderHost::TransferFailed, "a ZIP goes only into a platform document");

    // Earlier transfers released these without a test waiting on them.
    const auto drain = [&r]() {
        (void)r.entered.tryAcquire(r.entered.available());
        (void)r.returned.tryAcquire(r.returned.available());
    };
    // A host that goes away mid-transfer cancels it and waits for its worker.
    drain();
    {
        DecoderHostAndroid leaving;
        r.hold = true;
        with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("2")}; });
        leaving.exportRecordings(
            selected({{"selection", 11}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}}), document);
        check(r.entered.tryAcquire(1, 5000), "the leaving host's export runs");
    }
    check(r.cancelled.load() == r.transferId.load(), "a host destroyed mid-transfer cancels it first");
    check(r.returned.tryAcquire(1, 5000), "and its job returned before the host was gone");

    // A file URL's copy in flight when its host goes: the job copies on its own abort flag, never through the host,
    // so the host goes within its bound and the document is whole or absent, never partial.
    {
        constexpr qsizetype kBigBytes = qsizetype{32} * 1024 * 1024;
        const QString big = temp_recording(dir, "big.wav", QByteArray(kBigBytes, 'x'));
        const QString dest = dir.filePath(QStringLiteral("big-copy.wav"));
        hostDiagnostics = 0;
        {
            DecoderHostAndroid going;
            going.saveRecording(selected({{"selection", 12}, {"paths", QStringList({big})}}),
                                QUrl::fromLocalFile(dest).toString());
        }
        check(hostDiagnostics == 0, "a host whose file copy runs goes within its bound");
        check(!QFileInfo::exists(dest) || QFileInfo(dest).size() == kBigBytes,
              "and the file copy is whole or not there");
    }

    drain();
    // A job blocked where a cancel cannot reach (a provider's pipe): the host waits a bounded time, says so, and goes;
    // the job finishes later, once the pipe lets it, and touches nothing of it.
    {
        hostDiagnostics = 0;
        r.ignoresCancel = true;
        DecoderHostAndroid stuck;
        stuck.exportRecordings(
            selected({{"selection", 13}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}}), document);
        check(r.entered.tryAcquire(1, 5000), "the stuck host's export runs");
    }
    check(hostDiagnostics == 1 && lastHostDiagnostic.contains(QStringLiteral("did not stop")),
          "a host whose transfer would not stop goes after its bound, and logs it");
    check(r.returned.available() == 0, "the job is still blocked when its host is gone");
    r.released.release();
    check(r.returned.tryAcquire(1, 10000), "the abandoned job returns once nothing blocks it");
    QCoreApplication::processEvents();
    r.ignoresCancel = false;
    r.hold = false;

    // After the teardown abort nothing begins.
    finished.clear();
    host.abortDocumentTransfers();
    const int before = r.transfers.load();
    check(
        !host.exportRecordings(
            selected({{"selection", 12}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}}), document),
        "an export after the abort does not begin");
    check(wait_for([&finished]() { return !finished.isEmpty(); }), "and still ends");
    check(finished.value(0).value(1) == DecoderHost::TransferFailed && r.transfers.load() == before,
          "failed, without the platform");
}

/* #940: an I/Q capture pair as the capture store selects it, in @p dir: data and sidecar, each with its own name. */
static QVariantMap
capture_selection(const QTemporaryDir& dir, int selection) {
    const QString data = dir.filePath(QStringLiteral("dsdneo_20261220_101500Z.iq"));
    QVariantMap made =
        selected({{"selection", selection},
                  {"paths", QStringList({data, data + QStringLiteral(".json")})},
                  {"names", QStringList({"dsdneo_20261220_101500Z.iq", "dsdneo_20261220_101500Z.iq.json"})}});
    // The device and inode the capture store inspected, read here by dsd_stat_path() apart from the host's own reader
    // (both 0 where the platform reports no file index, as the store keeps them).
    QVariantList ids;
    for (const QString& path : made.value(QStringLiteral("paths")).toStringList()) {
        dsd_stat_t st{};
        const bool indexed = dsd_stat_path(QFile::encodeName(path).constData(), &st) == 0 && st.st_ino != 0;
        ids.append(indexed ? static_cast<qint64>(st.st_dev) : qint64{0});
        ids.append(indexed ? static_cast<qint64>(st.st_ino) : qint64{0});
    }
    made.insert(QStringLiteral("fileIds"), ids);
    return made;
}

/* #940: the selections a test's capture store holds, by id, as the host reads them (setCaptureSelectionLookup()). */
static QMap<int, QVariantMap>&
held_captures() {
    static QMap<int, QVariantMap> held;
    return held;
}

/* @p selection held by the test's capture store, and handed back for the host's call. */
static QVariantMap
hold(const QVariantMap& selection) {
    held_captures().insert(selection.value(QStringLiteral("selection")).toInt(), selection);
    return selection;
}

/* What the test's capture store answers the host for @p held: its files, sizes and times, devices and inodes. */
static bool
held_files(const QVariantMap& held, dsd_qt::DecoderHost::CaptureTransferFiles* out) {
    out->paths = held.value(QStringLiteral("paths")).toStringList();
    out->names = held.value(QStringLiteral("names")).toStringList();
    const QVariantList sizes = held.value(QStringLiteral("sizes")).toList();
    const QVariantList secs = held.value(QStringLiteral("mtimeSecs")).toList();
    const QVariantList nanos = held.value(QStringLiteral("mtimeNanos")).toList();
    out->expected.clear();
    for (qsizetype i = 0; i < sizes.size() && i < secs.size() && i < nanos.size(); ++i) {
        dsd_file_identity_t file{};
        file.kind = 1;
        file.size = sizes.at(i).toLongLong();
        file.mtime_s = secs.at(i).toLongLong();
        file.mtime_ns = static_cast<int32_t>(nanos.at(i).toInt());
        out->expected.append(file);
    }
    out->fileIds.clear();
    for (const QVariant& id : held.value(QStringLiteral("fileIds")).toList()) {
        out->fileIds.append(id.toLongLong());
    }
    return true;
}

/* The lookup a host is given: selections in [@p first, @p last) the test holds. */
static std::function<bool(int, dsd_qt::DecoderHost::CaptureTransferFiles*)>
held_lookup(int first, int last) {
    return [first, last](int selection, dsd_qt::DecoderHost::CaptureTransferFiles* out) {
        return selection >= first && selection < last && held_captures().contains(selection)
               && held_files(held_captures().value(selection), out);
    };
}

/* #940: a capture's Save is the one transfer call recordings use too, under the capture pair policy: refused unless
 * the capture store holds the pair, refused before the platform when either file is gone or changed or the ZIP would
 * need Zip64, and its end told as a capture's, never to the recording store. */
static void
check_capture_transfers() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    const QTemporaryDir dir;
    const QString data = temp_recording(dir, "dsdneo_20261220_101500Z.iq", QByteArray(4000, '\x80'));
    const QString meta = temp_recording(dir, "dsdneo_20261220_101500Z.iq.json", QByteArray("{\"v\": 1}"));
    const QString document = QStringLiteral("content://com.example.documents/document/capture.zip");
    reset_recordings();
    PlatformRecordings& r = recordings();
    DecoderHostAndroid host;
    QList<QList<int>> captures;
    QList<QList<int>> calls;
    QStringList reported;
    QObject::connect(&host, &DecoderHost::captureTransferFinished,
                     [&captures](int selection, int result) { captures.append({selection, result}); });
    QObject::connect(&host, &DecoderHost::recordingTransferFinished,
                     [&calls](int selection, int result, int missing) { calls.append({selection, result, missing}); });
    QObject::connect(&host, &DecoderHost::recordingFilesMissing,
                     [&reported](const QStringList& paths) { reported += paths; });
    const auto ended = [&captures](int selection, int result) {
        return wait_for([&captures]() { return !captures.isEmpty(); })
               && captures.takeFirst() == QList<int>({selection, result});
    };

    const int asked = r.transfers.load();
    check(!host.saveCapture(hold(capture_selection(dir, 21)), document),
          "no capture is saved without the store's check");
    check(ended(21, DecoderHost::TransferFailed) && r.transfers.load() == asked, "it fails, the platform never asked");
    host.setCaptureSelectionLookup(held_lookup(21, 40));
    QVariantMap renamed = capture_selection(dir, 22);
    renamed.insert(QStringLiteral("names"), QStringList({"capture.iq", "capture.iq.json"}));
    check(!host.saveCapture(hold(renamed), document) && ended(22, DecoderHost::TransferFailed),
          "entries are named as their files are, nothing else");
    check(!host.saveCapture(hold(capture_selection(dir, 41)), document) && ended(41, DecoderHost::TransferFailed),
          "a selection the store does not hold fails");

    // The Zip64 boundary, from the selection's own sizes: one byte past the largest pair that fits is refused before
    // the platform; the largest that fits goes on to the files, where its made-up size reads as changed.
    const QStringList names = capture_selection(dir, 23).value(QStringLiteral("names")).toStringList();
    qint64 fits = 0;
    for (qint64 step = qint64{1} << 32; step > 0; step /= 2) {
        if (dsd_qt::capture_zip_fits(names, {fits + step, 8})) {
            fits += step;
        }
    }
    (void)take_discarded();
    const auto sized = [&dir](int selection, qint64 size) {
        QVariantMap made = capture_selection(dir, selection);
        made.insert(QStringLiteral("sizes"), QVariantList({size, qint64{8}}));
        return made;
    };
    check(!host.saveCapture(hold(sized(23, fits + 1)), document) && ended(23, DecoderHost::TransferTooLarge),
          "a ZIP that would need Zip64 is refused");
    check(r.transfers.load() == asked && take_discarded() == QStringList({document}),
          "before the platform, its Download-folder row discarded");
    check(host.saveCapture(hold(sized(24, fits)), document) && ended(24, DecoderHost::TransferChanged),
          "the largest that fits is not refused for its size");

    // A save the platform runs: both files, the pair policy, and the shared transfer domain.
    r.hold = true;
    while (r.entered.tryAcquire(1, 0)) {}
    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("2")}; });
    check(host.saveCapture(hold(capture_selection(dir, 25)), document), "a capture save begins");
    check(r.entered.tryAcquire(1, 5000), "it reaches the platform");
    check(with_transfer([&](const PlatformRecordings& seen) {
              return seen.paths == QStringList({data, meta}) && seen.names == names && seen.zip
                     && seen.policy == DecoderHost::TransferPolicyCapturePair && seen.onWorker
                     && seen.fileIds.size() == 4;
          }),
          "both files under their names, as one ZIP, under the pair policy, on the worker, with their inspected ids");
    check(host.recordingTransferActive() && wait_for([&host]() { return host.recordingTransferTotalBytes() == 4008; }),
          "it is the running transfer, counting both files");
    check(!host.saveCapture(hold(capture_selection(dir, 26)), document) && ended(26, DecoderHost::TransferBusy),
          "a second capture save waits for no one: busy");
    check(!host.exportRecordings(
              selected({{"selection", 5}, {"paths", QStringList({data})}, {"names", QStringList({"S/a.wav"})}}),
              document),
          "a call recording export is refused while a capture saves");
    check(wait_for([&calls]() { return !calls.isEmpty(); })
              && calls.takeFirst() == QList<int>({5, DecoderHost::TransferBusy, 0}),
          "busy: one transfer at a time across both");
    const qint64 saving = r.transferId.load();
    host.cancelRecordingTransfer();
    check(saving > 0 && r.cancelled.load() == saving, "Cancel names the capture save the platform runs");
    check(ended(25, DecoderHost::TransferCancelled), "Cancel ends the capture save");
    check(calls.isEmpty() && reported.isEmpty() && !host.recordingTransferActive(),
          "as a capture's: the recording store hears nothing");
    r.hold = false;

    // The platform's own answers: TooLarge passes through for a pair only.
    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("7")}; });
    check(host.saveCapture(hold(capture_selection(dir, 27)), document) && ended(27, DecoderHost::TransferTooLarge),
          "RecordingExport's Zip64 stop passes through");
    host.exportRecordings(
        selected({{"selection", 6}, {"paths", QStringList({data})}, {"names", QStringList({"S/a.wav"})}}), document);
    check(wait_for([&calls]() { return !calls.isEmpty(); })
              && calls.takeFirst().value(1) == DecoderHost::TransferFailed,
          "a call recording export never answers TooLarge");
    // Incomplete (a written document the provider would not delete) passes through for a pair only, too.
    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("8")}; });
    check(host.saveCapture(hold(capture_selection(dir, 37)), document) && ended(37, DecoderHost::TransferIncomplete),
          "RecordingExport's incomplete document passes through");
    host.exportRecordings(
        selected({{"selection", 7}, {"paths", QStringList({data})}, {"names", QStringList({"S/a.wav"})}}), document);
    check(wait_for([&calls]() { return !calls.isEmpty(); })
              && calls.takeFirst().value(1) == DecoderHost::TransferFailed,
          "a call recording export never answers Incomplete");
    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("0")}; });
    // Only the selection's id comes from QML: the files and their identities are the store's.
    (void)hold(capture_selection(dir, 28));
    check(host.saveCapture(QVariantMap{{"selection", 28}}, document) && ended(28, DecoderHost::TransferDone),
          "a save by its selection id alone");

    // Before the platform is asked: the second entry gone, or the first changed, fails the whole save.
    const QVariantMap before = capture_selection(dir, 29);
    const int beforeMissing = r.transfers.load();
    QFile::remove(meta);
    check(host.saveCapture(hold(before), document) && ended(29, DecoderHost::TransferMissing),
          "a sidecar gone before the platform fails the save as missing");
    check(r.transfers.load() == beforeMissing && reported.isEmpty(), "the platform never asked, the store not told");
    write_file(meta, QByteArray("{\"v\": 1}"));
    // The data file gone, the sidecar there: missing, not compared with another file's identity.
    const QVariantMap first = capture_selection(dir, 36);
    const QByteArray samples = read_file(data);
    QFile::remove(data);
    check(host.saveCapture(hold(first), document) && ended(36, DecoderHost::TransferMissing)
              && r.transfers.load() == beforeMissing,
          "a data file gone before the platform fails the save as missing");
    write_file(data, samples);
    const QVariantMap again = capture_selection(dir, 30);
    write_file(data, QByteArray(4001, '\x80'));
    check(host.saveCapture(hold(again), document) && ended(30, DecoderHost::TransferChanged)
              && r.transfers.load() == beforeMissing,
          "a data file changed before the platform fails the save as changed");
    // The data file changed and the sidecar gone: missing, whichever file is looked at first.
    write_file(data, samples);
    const QVariantMap both = capture_selection(dir, 38);
    write_file(data, QByteArray(4001, '\x80'));
    QFile::remove(meta);
    check(host.saveCapture(hold(both), document) && ended(38, DecoderHost::TransferMissing)
              && r.transfers.load() == beforeMissing,
          "a data file changed and a sidecar gone fail the save as missing");
    write_file(data, samples);
    write_file(meta, QByteArray("{\"v\": 1}"));
    // The sidecar replaced since the store inspected it: the same size and time, another inode, as a test double of
    // the file system's ids says on every platform.
    const QVariantMap inspected = capture_selection(dir, 35);
    dsd_android::decoder_host_android_test_capture_file_ids([meta](const QString& path, dsd_qt::CaptureFileIds* out) {
        const int rc = dsd_qt::capture_file_ids(path, out);
        if (rc == 0 && path == meta) {
            out->inode += 1;
        }
        return rc;
    });
    const bool refused = host.saveCapture(hold(inspected), document) && ended(35, DecoderHost::TransferChanged)
                         && r.transfers.load() == beforeMissing;
    dsd_android::decoder_host_android_test_capture_file_ids({});
    check(refused, "a sidecar replaced in place since its inspection fails the save before the platform");
}

/* #940: a capture's Share asks the platform with both files as selected and answers once, when the platform does;
 * refused, it answers at once. */
static void
check_capture_share() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    const QTemporaryDir dir;
    const QString data = temp_recording(dir, "dsdneo_20261220_101500Z.iq", QByteArray(4000, '\x80'));
    const QString meta = temp_recording(dir, "dsdneo_20261220_101500Z.iq.json", QByteArray("{}"));
    reset_recordings();
    PlatformRecordings& r = recordings();
    DecoderHostAndroid host;
    check(host.shareSupported(), "the Android host shares");
    QList<QPair<int, bool>> shares;
    QObject::connect(&host, &DecoderHost::captureShareFinished,
                     [&shares](int selection, bool shared) { shares.append({selection, shared}); });
    check(!host.shareCapture(hold(capture_selection(dir, 31)), QStringLiteral("I/Q capture")),
          "no capture is shared without the store's check");
    check(wait_for([&shares]() { return !shares.isEmpty(); }) && shares.takeFirst() == qMakePair(31, false)
              && r.captureShares == 0,
          "answered at once, the platform never asked");
    host.setCaptureSelectionLookup(held_lookup(32, 100));
    check(host.shareCapture(hold(capture_selection(dir, 32)), QStringLiteral("I/Q capture")), "a share is asked");
    check(r.captureShares == 1 && r.capturePaths == QStringList({data, meta}) && r.captureExpected.size() == 2
              && r.captureExpected.at(0).size == 4000 && r.captureFileIds.size() == 4
              && r.captureTitle == QStringLiteral("I/Q capture"),
          "with both files as selected, their inspected devices and inodes too");
    QCoreApplication::processEvents();
    check(shares.isEmpty(), "no answer before the platform's");
    r.captureAnswers.takeFirst()(true);
    check(wait_for([&shares]() { return !shares.isEmpty(); }) && shares.takeFirst() == qMakePair(32, true),
          "the platform's answer, once");
    r.captureShareAsked = false;
    check(!host.shareCapture(hold(capture_selection(dir, 33)), QStringLiteral("I/Q capture")),
          "a platform not reached");
    check(wait_for([&shares]() { return !shares.isEmpty(); }) && shares.takeFirst() == qMakePair(33, false),
          "answers false at once");
    r.captureShareAsked = true;
    host.abortDocumentTransfers();
    const int asked = r.captureShares;
    check(!host.shareCapture(hold(capture_selection(dir, 34)), QStringLiteral("I/Q capture"))
              && r.captureShares == asked,
          "nothing is shared after the teardown abort");
}

/*
 * #829: the Android host names a Download-folder row from DownloadsSave's memory, and hands it a row to discard at
 * every exit of a save, export or backup save that never reached the platform's write, which settles the row itself.
 */
static void
check_download_discards() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    const QTemporaryDir dir;
    const QString a = temp_recording(dir, "a.wav", QByteArray(100, 'a'));
    const QString row = row_uri();
    const QString other = row + QStringLiteral("3");
    reset_recordings();
    (void)take_discarded();
    PlatformRecordings& r = recordings();
    DecoderHostAndroid host;
    QList<int> results;
    QObject::connect(&host, &DecoderHost::recordingTransferFinished,
                     [&results](int, int result, int) { results.append(result); });
    const QVariantMap save = {{"selection", 3}, {"paths", QStringList({a})}};
    const QVariantMap exported = {{"selection", 4}, {"paths", QStringList({a})}, {"names", QStringList({"S/a.wav"})}};
    // The next transfer end, in order.
    const auto ended = [&results](int result) {
        return wait_for([&results]() { return !results.isEmpty(); }) && results.takeFirst() == result;
    };

    {
        PlatformDownloads& d = downloads();
        const std::lock_guard<std::mutex> lock(d.mutex);
        d.published.insert(row, QStringLiteral("calls (1).zip"));
    }
    check(host.savedDocumentName(row) == QStringLiteral("calls (1).zip") && host.savedDocumentName(other).isEmpty(),
          "a saved row's name is DownloadsSave's");
    host.discardPendingDownload(row);
    check(take_discarded() == QStringList{row}, "a discard goes to DownloadsSave");

    /* The backup's save (#831), through the document transport, which settles a row without the host: the platform
     * settles a row it was asked to write; a call that failed may not have. */
    const std::shared_ptr<dsd_qt::DocumentImportTransport> backupSaves = host.importTransport();
    platform() = PlatformCopies();
    check(backupSaves->writeFromFile(a, row) && take_discarded().isEmpty(), "a written save leaves its row to settle");
    platform().saves = false;
    check(!backupSaves->writeFromFile(a, row) && take_discarded() == QStringList{row},
          "a failed save discards its row");
    platform() = PlatformCopies();
    platform().holdsResolver = false;
    check(!backupSaves->writeFromFile(a, row) && platform().calls == 0 && take_discarded() == QStringList{row},
          "a save without a resolver discards its row");
    platform() = PlatformCopies();

    // Recordings: an answer the platform gave settled the row; every other exit discards it.
    check(host.saveRecording(selected(save), row) && ended(DecoderHost::TransferDone) && take_discarded().isEmpty(),
          "a saved recording leaves its row to the platform");
    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("1")}; });
    check(host.exportRecordings(selected(exported), row) && ended(DecoderHost::TransferFailed)
              && take_discarded().isEmpty(),
          "a failure the platform answered settled the row there");
    with_transfer([](PlatformRecordings& seen) { return seen.answer = QStringList(); });
    check(host.exportRecordings(selected(exported), row) && ended(DecoderHost::TransferFailed)
              && take_discarded() == QStringList{row},
          "a transfer with no answer (a failed JNI call) discards its row");
    with_transfer([](PlatformRecordings& seen) { return seen.answer = {QStringLiteral("0")}; });
    const int transfers = r.transfers.load();
    check(host.saveRecording(
              selected({{"selection", 5}, {"paths", QStringList({dir.filePath(QStringLiteral("gone.wav"))})}}), row)
              && ended(DecoderHost::TransferMissing) && r.transfers.load() == transfers
              && take_discarded() == QStringList{row},
          "a transfer with every recording gone never writes, and discards its row");
    const QString file = QUrl::fromLocalFile(dir.filePath(QStringLiteral("x.zip"))).toString();
    check(host.exportRecordings(selected(exported), file) && ended(DecoderHost::TransferFailed)
              && take_discarded() == QStringList{file},
          "a ZIP refused for a file reference is discarded too");
    check(!host.saveRecording(selected({{"selection", 6}, {"paths", QStringList()}}), row)
              && ended(DecoderHost::TransferFailed) && take_discarded() == QStringList{row},
          "an empty selection is refused and discards its row");

    // Busy: the running transfer keeps its own row; the refused one goes.
    r.hold = true;
    check(host.exportRecordings(selected(exported), row) && r.entered.tryAcquire(1, 5000), "a transfer runs");
    check(!host.saveRecording(selected(save), other) && take_discarded() == QStringList{other},
          "a transfer refused while another runs discards its row only");
    host.cancelRecordingTransfer();
    check(ended(DecoderHost::TransferBusy) && ended(DecoderHost::TransferDone), "the refusal, then the running end");
    r.hold = false;
    (void)r.returned.tryAcquire(r.returned.available());

    host.abortDocumentTransfers();
    check(!host.exportRecordings(selected(exported), row) && ended(DecoderHost::TransferFailed)
              && take_discarded() == QStringList{row},
          "a transfer after the teardown abort discards its row");
    check(!backupSaves->writeFromFile(a, row) && take_discarded() == QStringList{row},
          "a backup save after the teardown abort discards its row");
}

/* #708: a share reaches the platform only for a recording the store manages that is there. Its copy (G2: a stable copy,
 * which retention cannot take from the app it went to) is made on the transfer worker, never the GUI thread. */
static void
check_recording_share() {
    using dsd_android::DecoderHostAndroid;
    const QTemporaryDir dir;
    const QString a = temp_recording(dir, "a.wav", "RIFF");
    reset_recordings();
    recordings().cleans = 0;
    recordings().diagnosticsCleans = 0;
    DecoderHostAndroid host;
    check(wait_for([]() { return recordings().cleans.load() == 1; }) && recordings().cleanOnWorker.load(),
          "a host cleans old share copies once, at its start, on the transfer worker");
    // Issue #800, D10: the diagnostics share copies too, so an older build's copy does not wait for the next share.
    check(wait_for([]() { return recordings().diagnosticsCleans.load() == 1; })
              && recordings().diagnosticsCleanOnWorker.load(),
          "a host cleans old diagnostics share copies once, at its start, on the transfer worker");
    host.setRecordingIndex([&a](const QString& path) { return path == a; });
    // The store's hold for the share's copy; 0 for one it refuses (not available now).
    std::atomic<bool> holdRefused{false};
    host.setRecordingHold([&holdRefused](const QString&) { return holdRefused.load() ? 0 : 1; }, [](int) {});
    const auto shared = [](const QString& path, const QString& title) {
        return with_transfer([&path, &title](const PlatformRecordings& r) {
            return r.sharedPath == path && r.sharedTitle == title && r.shareOnWorker;
        });
    };
    check(host.shareRecording(a, QStringLiteral("Call recording")) && wait_for([]() {
              return recordings().shares.load() == 1;
          }) && shared(a, QStringLiteral("Call recording")),
          "an indexed recording is shared through the platform, copied on the transfer worker");
    holdRefused = true;
    check(!host.shareRecording(a, QStringLiteral("Call recording")) && recordings().shares.load() == 1,
          "#909: a recording the store will not hold is not shared, nothing staged");
    holdRefused = false;
    recordings().canShareAnswer = false;
    check(!host.shareRecording(a, QStringLiteral("Call recording")), "the platform's refusal is the answer");
    recordings().canShareAnswer = true;
    check(!host.shareRecording(dir.filePath(QStringLiteral("other.wav")), QStringLiteral("x"))
              && recordings().canShares == 3 && recordings().shares.load() == 1,
          "a path the store does not manage never reaches the platform");

    // A share the platform took can still fail on its way; the next refresh reports it. One whose file is gone (here
    // b.wav, never made) is reported missing as well, so the store looks again; one whose file is there is not.
    QStringList failed;
    QStringList gone;
    QObject::connect(&host, &dsd_qt::DecoderHost::recordingShareFailed,
                     [&failed](const QString& path) { failed.append(path); });
    QObject::connect(&host, &dsd_qt::DecoderHost::recordingFilesMissing,
                     [&gone](const QStringList& paths) { gone += paths; });
    recordings().shareFailures = {a, dir.filePath(QStringLiteral("b.wav"))};
    host.refresh();
    check(failed == QStringList({a, dir.filePath(QStringLiteral("b.wav"))}), "each late share failure is reported");
    check(gone == QStringList({dir.filePath(QStringLiteral("b.wav"))}), "and the one whose file is gone is missing");
    host.refresh();
    check(failed.size() == 2 && gone.size() == 1, "once");

    // A worker that could not ask the platform at all (no RecordingShare to queue the failure) reports it itself.
    recordings().shareAnswer = false;
    check(host.shareRecording(a, QStringLiteral("Call recording"))
              && wait_for([&failed]() { return failed.size() == 3; }) && failed.last() == a && gone.size() == 1,
          "a share the worker could not hand to the platform is a failure");
}

/* A recording of @p bytes published into @p folder's journal, as the decoder writes it; returns its path. */
static QString
published_recording(const QString& folder, const QString& id, const QString& name, qint64 start, qint64 bytes) {
    const QString path = folder + QLatin1Char('/') + name;
    write_file(path, QByteArray(bytes, 'w'));
    dsd_qt::RecordingJournalRecord record;
    record.t = start + 5;
    record.id = id;
    record.file = name;
    record.start = start;
    record.durationMs = 4000;
    record.rate = 8000;
    QFile journal(folder + QStringLiteral("/recordings.jsonl"));
    const QByteArray line = dsd_qt::recording_journal_publish_line(record);
    check(journal.open(QIODevice::WriteOnly | QIODevice::Append) && journal.write(line) == line.size(),
          "a recording is journaled");
    return path;
}

/* #708: a share queued behind a running export holds its recording in the store until its copy is made, so the storage
 * limit cannot take the file before the copy; the hold goes when the copy is made, when it fails, and when the host goes
 * with the share still queued. Each recording is over the 1 MB limit, which applies once the share is queued. */
static void
check_queued_share_holds_its_recording() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::RecordingStore;
    const QTemporaryDir dir;
    const QString folder = dir.filePath(QStringLiteral("Call recordings/County (1a2b3c4d)"));
    check(QDir().mkpath(folder), "a recording folder is made");
    write_file(folder + QStringLiteral("/folder.json"),
               R"({"uid":"1a2b3c4d-0000-4000-8000-00000000000a","kind":"saved","name":"County"})"
               "\n");

    const QString document = QStringLiteral("content://com.example.documents/document/calls.zip");
    reset_recordings();
    PlatformRecordings& r = recordings();
    (void)r.entered.tryAcquire(r.entered.available());
    (void)r.returned.tryAcquire(r.returned.available());
    (void)r.released.tryAcquire(r.released.available());

    RecordingStore store;
    store.setRoots({dir.filePath(QStringLiteral("Call recordings"))});
    store.setTimingForTest(3600000, 3600000);
    store.hostSessionReport(true, false, false);
    store.setLimitMb(0);
    store.start();
    // The export that holds the worker is of a small recording of its own, newer than every case's, so the limit never
    // takes it: a host serving the store transfers only a selection the store made (selectionCurrent()).
    const QString otherId = QStringLiteral("00000000000000AB-1");
    (void)published_recording(folder, otherId, QStringLiteral("other.wav"), 1754800000, qint64{4});
    // Each case: a recording under no limit, an export holding the worker, the share queued behind it, then the limit.
    int next = 1;
    const auto queue_share = [&](DecoderHostAndroid& host) {
        // This test writes the journal as the decoder would, but outside a session, which is what keeps the store from
        // compacting a journal the decoder is writing. So it lets the store's pass in progress end first: the previous
        // case's limit removal is followed in the same pass by a compaction that writes the journal anew and renames
        // the copy over it, and a line appended meanwhile is lost. On a filesystem where the copy's fdatasync() takes
        // a while (btrfs) the next case's line landed in that window.
        store.waitForPassForTest();
        const QString path =
            published_recording(folder, QStringLiteral("00000000000000AA-%1").arg(next),
                                QStringLiteral("c%1.wav").arg(next), 1754705000 + next, qint64{1200000});
        ++next;
        store.setLimitMb(0);
        store.waitForPassForTest();
        check(store.isIndexedPath(path), "the recording is indexed");
        check(wait_for([&host]() { return !host.recordingTransferActive(); }), "no transfer runs yet");
        r.hold = true;
        (void)r.released.tryAcquire(r.released.available());
        check(host.exportRecordings(store.selectRecordings({otherId}), document),
              "an export holds the transfer worker");
        check(r.entered.tryAcquire(1, 5000), "the export reaches the platform");
        const int shares = r.shares.load();
        check(host.shareRecording(path, QStringLiteral("Call recording")), "the share is queued behind it");
        store.setLimitMb(1);
        store.waitForPassForTest();
        check(QFileInfo::exists(path) && r.shares.load() == shares,
              "over the limit, the queued share's recording stays");
        return path;
    };
    const auto end_export = [&r]() { r.released.release(); };

    {
        DecoderHostAndroid host;
        recording_store_serve_host(&store, &host);
        QStringList failed;
        QObject::connect(&host, &dsd_qt::DecoderHost::recordingShareFailed,
                         [&failed](const QString& path) { failed.append(path); });

        const QString staged = queue_share(host);
        end_export();
        check(wait_for([&r]() { return r.shares.load() == 1; })
                  && with_transfer([&staged](const PlatformRecordings& seen) { return seen.sharedPath == staged; }),
              "the share's copy is made once the export ends");
        check(wait_for([&staged]() { return !QFileInfo::exists(staged); }),
              "and the hold goes with it: the limit takes the recording");

        r.shareAnswer = false;
        const QString refused = queue_share(host);
        end_export();
        check(wait_for([&failed, &refused]() { return failed.contains(refused); }), "a copy that fails is reported");
        check(wait_for([&refused]() { return !QFileInfo::exists(refused); }), "and its hold goes too");
        r.shareAnswer = true;
        r.hold = false;
    }
    {
        // The host goes with the share still queued: its hold goes with the host, whatever the job does after.
        auto leaving = std::make_unique<DecoderHostAndroid>();
        recording_store_serve_host(&store, leaving.get());
        const QString queued = queue_share(*leaving);
        leaving.reset(); // its cancel ends the export, then the queued share runs
        r.hold = false;
        check(wait_for([&queued]() { return !QFileInfo::exists(queued); }), "a host that goes lets its shares go");
    }
}

static QString
health_state(const dsd_android::DecoderHostAndroid& host) {
    return host.receiverHealth().value(QStringLiteral("state")).toString();
}

/* A lifecycle record of @p session as DecoderService.lifecycleStatus() writes it. */
static QJsonObject
lifecycle_record(int session, const char* state, int reason, int end_cause, int receiver_source) {
    return {{"sessionId", session},
            {"state", state},
            {"reason", reason},
            {"endCause", end_cause},
            {"receiverSource", receiver_source}};
}

/* #647: why a session's receiver ended, scoped to that session. A receiver ending moves the phase to Stopping at once
 * and holds it through the session's cleanup (the rdio upload drain), however long, until its terminal record. */
static void
check_receiver_health() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    int results = 0;
    QObject::connect(&host, &DecoderHost::runResultChanged, [&results]() { ++results; });
    hostDiagnostics = 0;
    accessRequests = 0;
    startDispatches = 0;
    nowMs = 50000;
    retained_record() = {{"sessionId", 80}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    check(health_state(host) == QStringLiteral("ok")
              && host.property("receiverHealth").toMap().value(QStringLiteral("state")) == QStringLiteral("ok"),
          "a host with no ending reads healthy, and QML reads it");

    /* An unplug in session 81: the detach broadcast's stop latched "detached" while the engine still drains. */
    retained_record() = lifecycle_record(81, "RUNNING", kRunPending, kEndNone, kReceiverRtl);
    running = true;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running && health_state(host) == QStringLiteral("ok"),
          "a healthy session runs");
    results = 0;
    retained_record() = lifecycle_record(81, "RUNNING", kRunPending, kEndDetached, kReceiverRtl);
    host.refresh();
    const QVariantMap lost = host.receiverHealth();
    check(lost.value(QStringLiteral("state")) == QStringLiteral("lost")
              && lost.value(QStringLiteral("source")) == QStringLiteral("usb")
              && lost.value(QStringLiteral("session")).toLongLong() == 81,
          "a detach reads lost, with the session's receiver and id");
    check(results == 1, "the ending is published once");
    check(host.sessionState() == DecoderHost::Stopping, "the ending moves the phase to Stopping at once");
    for (int poll = 1; poll <= 120 && host.sessionState() == DecoderHost::Stopping; ++poll) {
        nowMs = 50000 + 250 * poll;
        host.refresh();
    }
    check(host.sessionState() == DecoderHost::Stopping && hostDiagnostics == 0,
          "30 s of cleanup hold Stopping, with no stop expiry");
    check(results == 1, "polls of the same ending publish nothing new");

    /* An access request while the ended session still winds down keeps its notice (the Monitor's LOST). */
    host.requestLocalDeviceAccessForSource(QStringLiteral("usb"));
    host.requestLocalDeviceAccess();
    host.refresh();
    check(accessRequests == 2 && health_state(host) == QStringLiteral("lost") && results == 1
              && host.sessionState() == DecoderHost::Stopping,
          "an access request during the hold keeps the notice until the session ends");

    /* Stop now during the hold still reaches the service; the phase and notice do not move. (That the native latch
     * keeps "detached" after it is IO_RTL_RUN_RESULT's "detach then Stop now stays a detach".) */
    const int stopsBefore = serviceStops;
    host.stop();
    check(serviceStops == stopsBefore + 1, "Stop now during the hold dispatches the user's stop");
    check(health_state(host) == QStringLiteral("lost") && host.sessionState() == DecoderHost::Stopping,
          "a host Stop during the hold changes nothing on screen");
    retained_record() = lifecycle_record(81, "IDLE", kRunCancelled, kEndDetached, kReceiverRtl);
    running = false;
    host.refresh();
    check(host.sessionState() == DecoderHost::Idle && health_state(host) == QStringLiteral("lost"),
          "the terminal record ends the hold and keeps the notice");

    /* After an Activity recreation a fresh host still shows the retained session's ending. */
    {
        DecoderHostAndroid recreated;
        recreated.refresh();
        check(health_state(recreated) == QStringLiteral("lost") && recreated.sessionState() == DecoderHost::Idle,
              "a recreated UI shows the ended session's notice");
    }

    /* A new access request acknowledges it, and the same retained record stays acknowledged. */
    results = 0;
    host.requestLocalDeviceAccessForSource(QStringLiteral("usb"));
    check(health_state(host) == QStringLiteral("ok") && accessRequests == 3 && results == 1,
          "an access request after the session ended clears the notice");
    host.refresh();
    check(health_state(host) == QStringLiteral("ok") && results == 1, "the retained record stays acknowledged");

    /* The acknowledgement outlives the Activity: a host recreated over the same retained record starts from it, so the
     * Listen pill does not read LOST over a receiver that is connected again. */
    {
        DecoderHostAndroid recreated;
        recreated.refresh();
        check(health_state(recreated) == QStringLiteral("ok") && recreated.sessionState() == DecoderHost::Idle,
              "a recreated UI does not show an ending the previous one acknowledged");
    }

    /* An Airspy's stream failure in session 82; start() clears it, and the old record stays cleared. */
    retained_record() = lifecycle_record(82, "RUNNING", kRunPending, kEndReceiverFailed, kReceiverAirspy);
    running = true;
    host.refresh();
    const QVariantMap failed = host.receiverHealth();
    check(failed.value(QStringLiteral("state")) == QStringLiteral("failed")
              && failed.value(QStringLiteral("source")) == QStringLiteral("airspy")
              && failed.value(QStringLiteral("session")).toLongLong() == 82,
          "a committed receiver failure reads failed");
    check(host.sessionState() == DecoderHost::Stopping, "a receiver failure holds Stopping too");

    /* A start refused while the session still stops keeps the notice. */
    check(!host.start({}) && health_state(host) == QStringLiteral("failed") && startDispatches == 0,
          "a refused start keeps the notice");
    retained_record() = lifecycle_record(82, "IDLE", kRunCompleted, kEndReceiverFailed, kReceiverAirspy);
    running = false;
    host.refresh();
    /* #782: the refusal is the attempt's failure, and stands past the stopped session's end until a dismissal or the
     * next start; the notice, which Main words ahead of it, stays with it. */
    check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptPreviousStopping
              && health_state(host) == QStringLiteral("failed"),
          "the failed receiver's notice survives the terminal record");
    check(host.start({}) && startDispatches == 1, "a start is dispatched");
    check(health_state(host) == QStringLiteral("ok"), "start() clears the notice");
    host.refresh();
    check(health_state(host) == QStringLiteral("ok") && host.sessionState() == DecoderHost::Starting,
          "the previous session's record stays cleared while the start is in flight");

    /* The user's Stop, then an unplug during cleanup: the native latch keeps the user's cause, so no notice. */
    retained_record() = lifecycle_record(83, "RUNNING", kRunPending, kEndNone, kReceiverRtl);
    running = true;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "the next session runs");
    host.stop();
    for (const char* state : {"RUNNING", "STOPPING"}) {
        retained_record() = lifecycle_record(83, state, kRunPending, kEndUser, kReceiverRtl);
        host.refresh();
        check(health_state(host) == QStringLiteral("ok") && host.sessionState() == DecoderHost::Stopping,
              "a user stop shows no receiver notice");
    }
    retained_record() = lifecycle_record(83, "IDLE", kRunCancelled, kEndUser, kReceiverRtl);
    running = false;
    host.refresh();
    check(health_state(host) == QStringLiteral("ok") && host.sessionState() == DecoderHost::Idle,
          "a user stop ends Idle and healthy");
    retained_record() = lifecycle_record(84, "IDLE", kRunCancelled, kEndLifecycle, kReceiverRtl);
    host.refresh();
    check(health_state(host) == QStringLiteral("ok"), "a lifecycle stop shows no receiver notice");

    /* An access request while a session runs healthy acknowledges nothing it has not shown. */
    const int before = accessRequests;
    retained_record() = lifecycle_record(85, "RUNNING", kRunPending, kEndNone, kReceiverRtl);
    running = true;
    host.refresh();
    host.requestLocalDeviceAccess();
    check(accessRequests == before + 1, "the access request is dispatched");
    retained_record() = lifecycle_record(85, "RUNNING", kRunPending, kEndDetached, kReceiverRtl);
    host.refresh();
    check(health_state(host) == QStringLiteral("lost") && host.sessionState() == DecoderHost::Stopping,
          "a later unplug of that session still shows");
    retained_record() = lifecycle_record(85, "IDLE", kRunCancelled, kEndDetached, kReceiverRtl);
    running = false;
    host.refresh();

    /* A detach that stopped a session with no local receiver (rtl_tcp) names no receiver: no notice and no hold. */
    retained_record() = lifecycle_record(86, "RUNNING", kRunPending, kEndNone, kReceiverNone);
    running = true;
    host.refresh();
    for (const int cause : {kEndDetached, kEndReceiverFailed}) {
        retained_record() = lifecycle_record(86, "RUNNING", kRunPending, cause, kReceiverNone);
        host.refresh();
        check(health_state(host) == QStringLiteral("ok") && host.sessionState() == DecoderHost::Running,
              "an ending without a local receiver shows no notice and holds nothing");
    }
    retained_record() = lifecycle_record(86, "IDLE", kRunCancelled, kEndDetached, kReceiverNone);
    running = false;
    host.refresh();
    check(health_state(host) == QStringLiteral("ok") && host.sessionState() == DecoderHost::Idle, "and ends healthy");

    /* A stream failure ends its run Failed, with the run's own error text. Acknowledging the receiver's ending, by
     * any access request, retires that failure too: one ended session is one notice, never a second failure card. */
    const auto fail_by_receiver = [](int session) {
        QJsonObject record = lifecycle_record(session, "IDLE", kRunFailed, kEndReceiverFailed, kReceiverRtl);
        record.insert("lastError", "Decoder run failed (1); the receiver stopped sending samples");
        return record;
    };
    retained_record() = lifecycle_record(87, "RUNNING", kRunPending, kEndReceiverFailed, kReceiverRtl);
    running = true;
    host.refresh();
    retained_record() = fail_by_receiver(87);
    running = false;
    host.refresh();
    check(host.sessionState() == DecoderHost::Failed && !host.failureText().isEmpty()
              && health_state(host) == QStringLiteral("failed"),
          "a receiver's stream failure ends Failed, with its notice");
    const int stopsBeforeAck = serviceStops;
    for (const bool forSource : {false, true}) {
        if (forSource) {
            retained_record() = lifecycle_record(88, "RUNNING", kRunPending, kEndReceiverFailed, kReceiverRtl);
            running = true;
            host.refresh();
            retained_record() = fail_by_receiver(88);
            running = false;
            host.refresh();
            check(host.sessionState() == DecoderHost::Failed, "the next stream failure ends Failed");
        }
        int phases = 0;
        bool noticeKept = true;
        const auto watch = QObject::connect(&host, &DecoderHost::sessionStateChanged, [&]() {
            ++phases;
            // The failure is retired while the notice still stands, so its text is never shown alone.
            noticeKept = noticeKept && health_state(host) != QStringLiteral("ok");
        });
        if (forSource) {
            host.requestLocalDeviceAccessForSource(QStringLiteral("usb"));
        } else {
            host.requestLocalDeviceAccess();
        }
        QObject::disconnect(watch);
        check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty()
                  && health_state(host) == QStringLiteral("ok"),
              "acknowledging the ending retires the session's failure with it");
        check(phases == 1 && noticeKept, "the failure goes first, while the notice still stands");
        host.refresh();
        check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty()
                  && health_state(host) == QStringLiteral("ok"),
              "the retained Failed record stays acknowledged");
    }
    check(serviceStops == stopsBeforeAck, "acknowledging stops nothing");

    /* A UI recreated while the session still ran, which then fails: the same holds with no attempt of its own. (A UI
     * recreated after the failure adopts the record as Idle, so it has no failure to retire.) */
    retained_record() = lifecycle_record(89, "RUNNING", kRunPending, kEndNone, kReceiverRtl);
    running = true;
    host.refresh();
    {
        DecoderHostAndroid recreated;
        recreated.refresh();
        check(recreated.sessionState() == DecoderHost::Running, "a recreated UI adopts the running session");
        retained_record() = lifecycle_record(89, "RUNNING", kRunPending, kEndReceiverFailed, kReceiverRtl);
        recreated.refresh();
        retained_record() = fail_by_receiver(89);
        running = false;
        recreated.refresh();
        check(recreated.sessionState() == DecoderHost::Failed && health_state(recreated) == QStringLiteral("failed"),
              "the recreated UI shows the failed session's notice");
        recreated.requestLocalDeviceAccessForSource(QStringLiteral("usb"));
        check(recreated.sessionState() == DecoderHost::Idle && recreated.failureText().isEmpty()
                  && health_state(recreated) == QStringLiteral("ok"),
              "a recreated Reconnect leaves no second card behind");
    }

    /* A Failed session its receiver did not end keeps its failure: Retry only asks for access (WP-D5). */
    retained_record() = lifecycle_record(90, "RUNNING", kRunPending, kEndNone, kReceiverRtl);
    running = true;
    host.refresh();
    QJsonObject openFailed = lifecycle_record(90, "IDLE", kRunFailed, kEndNone, kReceiverRtl);
    openFailed.insert("lastError", "Radio open failed");
    retained_record() = std::move(openFailed);
    running = false;
    host.refresh();
    host.requestLocalDeviceAccess();
    check(host.sessionState() == DecoderHost::Failed && host.failureText() == QStringLiteral("Radio open failed")
              && health_state(host) == QStringLiteral("ok"),
          "an access request leaves another failure in place");

    retained_record() = QJsonObject();
    serviceStops = 0;
    hostDiagnostics = 0;
}

/*
 * #924: the attach edge's serial, when the broker could read it, is the host's attachedDeviceSerial reading while
 * localDeviceAttached() is handled; the signal keeps carrying "<kind>:<device name>". An edge without one reads empty.
 */
static void
check_attachment_serial() {
    using dsd_android::DecoderHostAndroid;
    DecoderHostAndroid host;
    check(host.attachedDeviceSerial().isEmpty(), "nothing attached, no serial");
    QStringList delivered;
    QStringList serials;
    QObject::connect(&host, &dsd_qt::DecoderHost::localDeviceAttached, [&](const QString& attachment) {
        delivered.append(attachment);
        serials.append(host.attachedDeviceSerial());
    });
    host.refresh();
    check(delivered.isEmpty(), "no edge, no signal");
    taken_attachment() = QStringLiteral("usb:/dev/bus/usb/001/002:00000001");
    host.refresh();
    taken_attachment() = QStringLiteral("airspy:/dev/bus/usb/001/003");
    host.refresh();
    taken_attachment() = QStringLiteral("usb:/dev/bus/usb/001/004:a:b");
    host.refresh();
    check(delivered
              == QStringList({QStringLiteral("usb:/dev/bus/usb/001/002"), QStringLiteral("airspy:/dev/bus/usb/001/003"),
                              QStringLiteral("usb:/dev/bus/usb/001/004")}),
          "the signal carries the kind and the device name only");
    check(serials == QStringList({QStringLiteral("00000001"), QString(), QStringLiteral("a:b")}),
          "each edge's own serial while it is handled, the rest of the edge whole");
    host.refresh();
    check(delivered.size() == 3 && host.attachedDeviceSerial() == QStringLiteral("a:b"),
          "a poll with no edge leaves the last edge's reading");
    taken_attachment() = QString();
}

/* B11: a native claim error belongs to the receiver its session used, and shows only while that receiver is ready. */
static void
check_claim_error_scope() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    const QJsonObject airspy{
        {"ready", true}, {"source", "airspy"}, {"serial", "A1"}, {"name", "Airspy"}, {"text", "Ready: Airspy"}};
    DecoderHostAndroid host;
    usb_record() = airspy;
    retained_record() = {{"sessionId", 90}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    retained_record() = lifecycle_record(91, "RUNNING", kRunPending, kEndNone, kReceiverAirspy);
    running = true;
    host.refresh();
    QJsonObject failed = lifecycle_record(91, "IDLE", kRunFailed, kEndNone, kReceiverAirspy);
    failed.insert("deviceError", -6);
    failed.insert("lastError", "Decoder run failed (1); USB open/claim error -6");
    retained_record() = std::move(failed);
    running = false;
    host.refresh();
    check(host.localDeviceFailureKind() == DecoderHost::DeviceBusy
              && host.localDeviceStatus().contains(QStringLiteral("could not claim Airspy")),
          "an Airspy session's claim error shows for that Airspy");

    usb_record() = {
        {"ready", true}, {"source", "usb"}, {"serial", "R1"}, {"name", "RTL-SDR"}, {"text", "Ready: RTL-SDR"}};
    host.refresh();
    check(host.localDeviceFailureKind() == DecoderHost::NoDeviceFailure
              && host.localDeviceStatus() == QStringLiteral("Ready: RTL-SDR"),
          "an Airspy session's claim error never shows for a later RTL-SDR");
    QJsonObject other = airspy;
    other.insert("serial", "A2");
    usb_record() = std::move(other);
    host.refresh();
    check(host.localDeviceFailureKind() == DecoderHost::NoDeviceFailure
              && host.localDeviceStatus() == QStringLiteral("Ready: Airspy"),
          "nor for another Airspy");
    usb_record() = airspy;
    host.refresh();
    check(host.localDeviceFailureKind() == DecoderHost::DeviceBusy, "the claim error shows again for its own Airspy");

    usb_record() = QJsonObject();
    retained_record() = QJsonObject();
}

/* A device whose name holds "%1" is named as written in an open/claim error: the code is filled in once. */
static void
check_claim_error_names_device_as_written() {
    using dsd_android::DecoderHostAndroid;
    using namespace dsd_android;
    const QJsonObject airspy{
        {"ready", true}, {"source", "airspy"}, {"serial", "A9"}, {"name", "Airspy%1"}, {"text", "Ready: Airspy%1"}};
    DecoderHostAndroid host;
    usb_record() = airspy;
    retained_record() = {{"sessionId", 92}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    retained_record() = lifecycle_record(93, "RUNNING", kRunPending, kEndNone, kReceiverAirspy);
    running = true;
    host.refresh();
    QJsonObject failed = lifecycle_record(93, "IDLE", kRunFailed, kEndNone, kReceiverAirspy);
    failed.insert("deviceError", -3);
    failed.insert("lastError", "Decoder run failed (1); USB open/claim error -3");
    retained_record() = std::move(failed);
    running = false;
    host.refresh();
    check(host.localDeviceStatus() == QStringLiteral("Android could not open or claim Airspy%1 (code -3)."),
          "the device is named as written");
    usb_record() = QJsonObject();
    retained_record() = QJsonObject();
}

/* A broker record of a ready RTL-SDR connection: its attachment (device name, attach epoch) and connection number. */
static QJsonObject
rtl_connection(const char* device, qint64 epoch, qint64 connection, const char* serial) {
    return {{"ready", true},     {"source", "usb"},          {"serial", serial},
            {"name", "RTL-SDR"}, {"text", "Ready: RTL-SDR"}, {"device", device},
            {"epoch", epoch},    {"connection", connection}};
}

/* A failed RTL-SDR session's terminal record, naming the connection the session took. */
static QJsonObject
claim_failure(int session, const char* device, qint64 epoch, qint64 connection) {
    using namespace dsd_android;
    QJsonObject failed = lifecycle_record(session, "IDLE", kRunFailed, kEndNone, kReceiverRtl);
    failed.insert("deviceError", -6);
    failed.insert("lastError", "Decoder run failed (1); USB open/claim error -6");
    failed.insert("usbDevice", device);
    failed.insert("usbEpoch", epoch);
    failed.insert("usbConnection", connection);
    return failed;
}

/* #782: a session's claim error belongs to the connection that session took, not to whatever shares its kind and
 * serial: two dongles with the same (or no) serial, and a replacement connection to the same dongle, never show it. */
static void
check_claim_error_connection() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    const char* kA = "/dev/bus/usb/001/002";
    const char* kB = "/dev/bus/usb/001/003";
    for (const char* serial : {"00000001", ""}) {
        DecoderHostAndroid host;
        usb_record() = rtl_connection(kA, 1, 1, serial);
        retained_record() = {{"sessionId", 120}, {"state", "IDLE"}};
        running = false;
        host.refresh();
        retained_record() = claim_failure(121, kA, 1, 1);
        host.refresh();
        check(host.localDeviceFailureKind() == DecoderHost::DeviceBusy, "the claim error shows for its own dongle");
        // Another dongle of the same kind, with the same serial or none, is connected instead.
        usb_record() = rtl_connection(kB, 2, 2, serial);
        host.refresh();
        check(host.localDeviceFailureKind() == DecoderHost::NoDeviceFailure
                  && host.localDeviceStatus() == QStringLiteral("Ready: RTL-SDR"),
              *serial ? "a dongle with the same serial never shows another's claim error"
                      : "a dongle with no serial never shows another's claim error");
        usb_record() = rtl_connection(kA, 1, 1, serial);
        host.refresh();
        check(host.localDeviceFailureKind() == DecoderHost::DeviceBusy, "it shows again for its own connection");
    }

    /* The session's terminal result arrives after the next start reopened the same dongle (a new connection): it
     * concerns the connection the session took, which is gone. */
    DecoderHostAndroid host;
    usb_record() = rtl_connection(kA, 1, 3, "00000001");
    retained_record() = {{"sessionId", 130}, {"state", "IDLE"}};
    host.refresh();
    QJsonObject run = lifecycle_record(131, "RUNNING", kRunPending, kEndNone, kReceiverRtl);
    run.insert("usbDevice", kA);
    run.insert("usbEpoch", 1);
    run.insert("usbConnection", 3);
    retained_record() = std::move(run);
    running = true;
    host.refresh();
    usb_record() = rtl_connection(kA, 1, 4, "00000001");
    retained_record() = claim_failure(131, kA, 1, 3);
    running = false;
    host.refresh();
    check(host.localDeviceFailureKind() == DecoderHost::NoDeviceFailure
              && host.localDeviceStatus() == QStringLiteral("Ready: RTL-SDR"),
          "a late result never lands on the replacement connection");

    usb_record() = QJsonObject();
    retained_record() = QJsonObject();
}

/* #782: the service's own failure of a start that could not take its USB receiver: the attempt's kind and text reach
 * QML, and the broker's record, now not ready, says what the receiver needs. */
static void
check_receiver_take_failures() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;

    struct Case {
        const char* wire;
        const char* text;
        const char* broker_kind;
        int kind;
        int pill;
    };

    const Case cases[] = {
        {"usb_gone", "The USB receiver is no longer connected", "detached", kAttemptUsbGone,
         DecoderHost::DeviceDetached},
        {"usb_permission", "The USB receiver needs permission again", "permission", kAttemptUsbPermission,
         DecoderHost::DevicePermission},
        {"usb_open_failed", "The USB receiver could not be reopened", "open_failed", kAttemptUsbOpenFailed,
         DecoderHost::DeviceOpenFailed},
        {"previous_stopping", "A previous session is still stopping", "", kAttemptPreviousStopping, -1},
        /* A start naming an RTL-SDR serial: the service's own text, which Main.qml leads with. */
        {"usb_serial_duplicate", "2 RTL-SDRs have serial 00000001, so the app cannot tell which one to open.",
         "refused", kAttemptUsbSerialDuplicate, DecoderHost::NoDeviceFailure},
        {"usb_serial_missing", "No RTL-SDR with serial 00000003 is plugged in.", "detached", kAttemptUsbSerialMissing,
         DecoderHost::DeviceDetached},
        /* #1037: arguments refused before any take; the receiver is as it was. */
        {"configuration", "The decoder arguments were refused: --frame-log needs a value, but an option follows it.",
         "", kAttemptConfiguration, -1},
    };
    for (const Case& c : cases) {
        DecoderHostAndroid host;
        usb_record() = rtl_connection("/dev/bus/usb/001/002", 1, 1, "00000001");
        retained_record() = {{"sessionId", 140}, {"state", "IDLE"}, {"reason", kRunCompleted}};
        running = false;
        host.refresh();
        check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the start is dispatched");
        retained_record() = {{"sessionId", 141},      {"state", "IDLE"},
                             {"reason", kRunFailed},  {"attemptId", (qint64)lastStartAttempt},
                             {"failureKind", c.wire}, {"lastError", c.text}};
        if (c.pill >= 0) {
            usb_record() = {{"ready", false}, {"source", ""}, {"text", "Device detached"}, {"kind", c.broker_kind}};
        }
        host.refresh();
        check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == c.kind
                  && host.inputFailureCode() == 0 && host.failureText() == QLatin1String(c.text),
              "the service's take failure is the attempt's failure, with its kind and text");
        if (c.pill >= 0) {
            check(!host.localDeviceReady() && host.localDeviceFailureKind() == c.pill,
                  "the broker reads not ready, with what the receiver needs");
        }
        host.dismissFailure();
    }
    usb_record() = QJsonObject();
    retained_record() = QJsonObject();
}

/* The USB record's outstanding access request reaches QML through the host (#647 WP3). */
static void
check_request_record() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    DecoderHostAndroid host;
    int changes = 0;
    QObject::connect(&host, &DecoderHost::localDeviceChanged, [&changes]() { ++changes; });
    host.refresh();
    check(!host.localDeviceRequestPending() && host.localDeviceRequestedSource().isEmpty(),
          "no request before the record names one");
    usb_record() = {{"ready", false},
                    {"text", "Waiting for permission"},
                    {"pending", true},
                    {"requestedSource", "airspy"},
                    {"requestedSerial", "A1"}};
    changes = 0;
    host.refresh();
    check(host.localDeviceRequestPending() && host.localDeviceRequestedSource() == QStringLiteral("airspy")
              && changes == 1,
          "a pending request is published once");
    check(host.property("localDeviceRequestPending").toBool()
              && host.property("localDeviceRequestedSource").toString() == QStringLiteral("airspy"),
          "QML reads the pending request");
    host.refresh();
    check(changes == 1, "the same record publishes nothing new");
    usb_record().insert("pending", false);
    host.refresh();
    check(!host.localDeviceRequestPending() && changes == 2, "the answered request is published");
    usb_record() = QJsonObject();
}

/* #782: the last session failed on the network; the next start, a USB one, never reaches the service. Its card must
 * say the start was not delivered, never the old session's network failure, however often the old record is read. */
static void
check_undelivered_start_after_network_failure() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    hostDiagnostics = 0;
    serviceStops = 0;
    startDispatches = 0;
    retirements.clear();
    serviceTookAttempt = false;
    nowMs = 100000;
    retained_record() = {{"sessionId", 90}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    retained_record() = {{"sessionId", 91}, {"state", "RUNNING"}, {"reason", kRunPending}};
    running = true;
    host.refresh();
    const QJsonObject network_failure = {{"sessionId", 91},      {"state", "IDLE"},
                                         {"reason", kRunFailed}, {"lastError", "Decoder run failed (1)"},
                                         {"inputFailure", 1},    {"inputError", 111}};
    retained_record() = network_failure;
    running = false;
    host.refresh();
    check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == 1,
          "the network session failed with its kind");

    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the USB start is dispatched");
    check(startDispatches == 1, "one start intent");
    for (uint64_t waited = 250; waited < 2000; waited += 250) {
        nowMs = 100000 + waited;
        host.refresh();
        check(host.sessionState() == DecoderHost::Starting, "the start waits out its grace");
    }
    check(hostDiagnostics == 0, "nothing is logged under the grace");
    nowMs = 102000;
    host.refresh();
    check(host.sessionState() == DecoderHost::Failed, "an undelivered start fails after 2 s");
    check(host.inputFailureKind() == kAttemptUndelivered && host.inputFailureCode() == 0,
          "the failure is the undelivered start's, not the old network failure");
    check(host.failureText() == QStringLiteral("The decoder service did not respond to the start"),
          "the failure text is the undelivered start's");
    check(hostDiagnostics == 1
              && lastHostDiagnostic
                     == QStringLiteral(
                         "Start was not delivered to the decoder service within 2000 ms (service state IDLE)"),
          "the expiry is logged with its wait and the service state");
    for (int poll = 1; poll <= 8; ++poll) {
        nowMs = 102000 + 250 * poll;
        host.refresh();
        check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptUndelivered
                  && host.inputFailureCode() == 0,
              "later polls of the old record never bring the network failure back");
    }
    check(retirements.size() == 2 && retirements.last() == lastStartAttempt,
          "the expiry retired the attempt it gave up on");
    host.stop();
    check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(), "Dismiss acknowledges it");
    check(serviceStops == 0, "acknowledging an undelivered start stops nothing");
    retained_record() = QJsonObject();
}

/* #782: a start refused because the previous session is still stopping says so, and keeps saying so. */
static void
check_refused_start() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    serviceStops = 0;
    startDispatches = 0;
    nowMs = 200000;
    retained_record() = {{"sessionId", 70}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    /* The service is stopping a session whose receiver failed; the UI has not polled it yet. */
    const QJsonObject stopping = {
        {"sessionId", 71}, {"state", "STOPPING"}, {"reason", kRunPending}, {"inputFailure", 1}, {"inputError", 111}};
    retained_record() = stopping;
    check(!host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the start is refused");
    check(startDispatches == 0, "a refused start dispatches nothing");
    check(host.sessionState() == DecoderHost::Failed, "the refusal is a failure on screen");
    check(host.inputFailureKind() == kAttemptPreviousStopping && host.inputFailureCode() == 0,
          "the refusal has its own kind");
    check(host.failureText() == QStringLiteral("A previous session is still stopping"), "and its own text");
    for (int poll = 1; poll <= 4; ++poll) {
        nowMs = 200000 + 250 * poll;
        host.refresh();
        check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptPreviousStopping,
              "polls of the stopping session keep the refusal");
    }
    retained_record() = {{"sessionId", 71}, {"state", "IDLE"}, {"reason", kRunCancelled}};
    host.refresh();
    check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptPreviousStopping,
          "the stopped session's end keeps the refusal until it is dismissed");
    host.stop();
    check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty() && host.inputFailureKind() == 0,
          "Retry or Dismiss clears it");
    check(serviceStops == 0, "clearing the refusal stops nothing");
    check(lastHostDiagnostic.startsWith(QStringLiteral("Start attempt "))
              && lastHostDiagnostic.endsWith(QStringLiteral(" refused: the decoder service is STOPPING")),
          "the refusal is logged with the service state");
    retained_record() = QJsonObject();
}

/* #782: every start carries a new attempt id, and retires every earlier attempt before the service state is read. */
static void
check_attempt_identity() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    int results = 0;
    QObject::connect(&host, &DecoderHost::runResultChanged, [&results]() { ++results; });
    hostDiagnostics = 0;
    serviceStops = 0;
    startDispatches = 0;
    retirements.clear();
    serviceTookAttempt = false;
    nowMs = 300000;
    retained_record() = {{"sessionId", 100}, {"state", "IDLE"}};
    running = false;
    host.refresh();

    const int reads = lifecycleReads;
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the first start is dispatched");
    const uint64_t first = lastStartAttempt;
    check(first != 0 && retirements == QList<uint64_t>{first - 1}, "a start retires every attempt before it");
    check(lifecycleReadsAtRetire == reads, "before it reads the service state");
    /* The service took it after all: the IDLE record the expiry came from was older than the retirement. */
    serviceTookAttempt = true;
    nowMs = 302000;
    host.refresh();
    check(host.sessionState() == DecoderHost::Starting && host.failureText().isEmpty() && host.inputFailureKind() == 0,
          "an attempt the service took is no failure");
    check(lastHostDiagnostic
              == QStringLiteral("Start attempt %1 was taken by the decoder service after all").arg(first),
          "the late take is logged");
    retained_record() = {
        {"sessionId", 101}, {"state", "RUNNING"}, {"reason", kRunPending}, {"attemptId", (qint64)first}};
    running = true;
    nowMs = 302250;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "and it runs");

    /* The service fails the next attempt before its configure, with a kind of its own. */
    retained_record() = {
        {"sessionId", 101}, {"state", "IDLE"}, {"reason", kRunCompleted}, {"attemptId", (qint64)first}};
    running = false;
    host.refresh();
    serviceTookAttempt = false;
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the second start is dispatched");
    const uint64_t second = lastStartAttempt;
    check(second > first && retirements.last() == second - 1, "the second start supersedes the first");
    const QJsonObject gone = {{"sessionId", 102},          {"state", "IDLE"},
                              {"reason", kRunFailed},      {"attemptId", (qint64)second},
                              {"failureKind", "usb_gone"}, {"lastError", "USB receiver gone"}};
    retained_record() = gone;
    results = 0;
    host.refresh();
    check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptUsbGone
              && host.failureText() == QStringLiteral("USB receiver gone") && results > 0,
          "the service's failure kind for this attempt is published");
    QJsonObject other = gone;
    other.insert(QStringLiteral("attemptId"), static_cast<qint64>(second + 7));
    other.insert(QStringLiteral("failureKind"), QStringLiteral("usb_permission"));
    retained_record() = std::move(other);
    host.refresh();
    check(host.inputFailureKind() == kAttemptUsbGone, "another attempt's failure kind replaces nothing");
    retained_record() = gone;
    const int before_dismiss = retirements.size();
    host.dismissFailure();
    check(retirements.size() == before_dismiss + 1 && retirements.last() == second, "a dismissal retires the attempt");
    check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty() && host.inputFailureKind() == 0,
          "and clears its failure");
    host.refresh();
    check(host.sessionState() == DecoderHost::Idle && host.inputFailureKind() == 0,
          "the dismissed attempt's record does not bring it back");

    /* A start the host could not hand over: no kind, and not the old session's. */
    retained_record() = {
        {"sessionId", 103}, {"state", "IDLE"}, {"reason", kRunFailed}, {"inputFailure", 1}, {"inputError", 111}};
    host.refresh();
    host.stop();
    startDispatchStatus = kStartNoContext;
    check(!host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "an undispatchable start fails");
    startDispatchStatus = kStartHandedOver;
    check(host.sessionState() == DecoderHost::Failed && host.failureText() == QStringLiteral("No Android context")
              && host.inputFailureKind() == 0 && host.inputFailureCode() == 0,
          "with its own text and no kind");
    host.refresh();
    check(host.inputFailureKind() == 0 && host.failureText() == QStringLiteral("No Android context"),
          "the old record's network failure stays out");

    /* Dismissing a failure the service reported retires the attempt and leaves the failure as it was. */
    host.stop();
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "a third start");
    const uint64_t third = lastStartAttempt;
    retained_record() = {{"sessionId", 104},  {"state", "IDLE"},  {"reason", kRunFailed},
                         {"inputFailure", 7}, {"inputError", -6}, {"attemptId", (qint64)third}};
    host.refresh();
    check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == 7 && host.inputFailureCode() == -6,
          "a receiver that could not be opened reaches the card as a device failure");
    host.dismissFailure();
    check(retirements.last() == third && host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == 7,
          "a dismissal leaves a run's own failure to the card");
    check(serviceStops == 0, "nothing here stops the service");
    retained_record() = QJsonObject();
    serviceStops = 0;
}

/* #782 (Task 4 minor 1): the grace ran out on a start the service took after all, so the retirement cancels it while it
 * configures. Dismissing or retrying the undelivered start then shows the attempt winding down, never the expiry's
 * stale failure or "Starting…" for a session that will not run, until its cancelled end. */
static void
check_dismissed_undelivered_start_winds_down() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    for (const bool retry : {false, true}) {
        DecoderHostAndroid host;
        serviceStops = 0;
        retirements.clear();
        serviceTookAttempt = false;
        nowMs = 400000;
        retained_record() = {{"sessionId", 120}, {"state", "IDLE"}};
        running = false;
        host.refresh();
        check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the start is dispatched");
        const uint64_t attempt = lastStartAttempt;
        nowMs = 402000;
        host.refresh();
        check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptUndelivered,
              "the expired start is undelivered");
        /* The service took it between the IDLE record and the retirement, which cancels it. */
        retained_record() = {
            {"sessionId", 121}, {"state", "STARTING"}, {"reason", kRunPending}, {"attemptId", (qint64)attempt}};
        if (retry) {
            host.stop();
        } else {
            host.dismissFailure();
        }
        check(host.sessionState() == DecoderHost::Stopping && host.inputFailureKind() == 0,
              "a dismissed undelivered start the service still holds winds down");
        check(serviceStops == 0, "dismissing it sends no stop: the retirement cancels it");
        nowMs = 402250;
        host.refresh();
        check(host.sessionState() == DecoderHost::Stopping, "its configuring record is no start on screen");
        retained_record() = {
            {"sessionId", 121}, {"state", "IDLE"}, {"reason", kRunCancelled}, {"attemptId", (qint64)attempt}};
        nowMs = 402500;
        host.refresh();
        check(host.sessionState() == DecoderHost::Idle && host.failureText().isEmpty(), "its cancelled end is idle");
    }
    retained_record() = QJsonObject();
}

/* #782 (Task 4 minors 2 and 3): a start refused while another is on screen, starting or running, through an entry
 * point no QML guard covers, neither retires that attempt nor publishes its refusal over it, and the attempt on screen
 * is still the one the host follows. */
static void
check_refused_start_leaves_the_run_on_screen() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    serviceStops = 0;
    serviceTookAttempt = false;
    nowMs = 500000;
    retained_record() = {{"sessionId", 130}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the first start is dispatched");
    const uint64_t first = lastStartAttempt;
    retained_record() = {
        {"sessionId", 131}, {"state", "STARTING"}, {"reason", kRunPending}, {"attemptId", (qint64)first}};
    nowMs = 500250;
    host.refresh();
    check(host.sessionState() == DecoderHost::Starting, "the first start is starting");
    retirements.clear();
    check(!host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "a second start is refused");
    check(retirements.isEmpty(), "a refused start retires nothing while another is starting");
    check(host.sessionState() == DecoderHost::Starting && host.inputFailureKind() == 0 && host.failureText().isEmpty(),
          "the refusal is not published over a starting run");
    /* The attempt on screen is still the one followed: a failure its record names before its configure is its own. */
    retained_record() = {{"sessionId", 131},           {"state", "IDLE"},           {"reason", kRunFailed},
                         {"attemptId", (qint64)first}, {"failureKind", "usb_gone"}, {"lastError", "USB receiver gone"}};
    host.refresh();
    check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptUsbGone,
          "the starting attempt keeps its own failure");

    host.stop();
    retirements.clear();
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "a start from a settled screen");
    const uint64_t second = lastStartAttempt;
    check(retirements == QList<uint64_t>{second - 1}, "a start from a settled screen supersedes every earlier one");
    retained_record() = {
        {"sessionId", 132}, {"state", "RUNNING"}, {"reason", kRunPending}, {"attemptId", (qint64)second}};
    running = true;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "it runs");
    retirements.clear();
    check(!host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "a start while it runs is refused");
    check(retirements.isEmpty(), "a refused start retires nothing while another runs");
    check(host.sessionState() == DecoderHost::Running && host.inputFailureKind() == 0 && host.failureText().isEmpty(),
          "the refusal is not published over a running run");
    running = false;
    check(serviceStops == 0, "nothing here stops the service");
    retained_record() = QJsonObject();
}

/* Re-review N1: a start accepted while one is on its way (published Starting, its START not delivered yet, so the
 * service still reads IDLE) supersedes that one once the service state accepted it, never before. Otherwise both
 * STARTs arrive, the first runs, and this one's grace expires as undelivered under a host that follows it. */
static void
check_accepted_start_supersedes_the_one_on_its_way() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    serviceStops = 0;
    serviceTookAttempt = false;
    nowMs = 600000;
    retained_record() = {{"sessionId", 140}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the first start is dispatched");
    const uint64_t first = lastStartAttempt;
    nowMs = 600250;
    host.refresh();
    check(host.sessionState() == DecoderHost::Starting, "it is on its way, its START not delivered");
    retirements.clear();
    const int reads = lifecycleReads;
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}),
          "a start while one is on its way is accepted while the service is idle");
    const uint64_t second = lastStartAttempt;
    check(second > first && retirements == QList<uint64_t>{second - 1},
          "an accepted start supersedes the one on its way");
    check(lifecycleReadsAtRetire > reads, "once the service state accepted it");
    retained_record() = {
        {"sessionId", 141}, {"state", "RUNNING"}, {"reason", kRunPending}, {"attemptId", (qint64)second}};
    running = true;
    nowMs = 600500;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running && host.inputFailureKind() == 0,
          "the superseding start is the one followed");
    running = false;
    check(serviceStops == 0, "nothing here stops the service");
    retained_record() = QJsonObject();
}

/* Gate r5 L1: a second start supersedes the first while that one is on its way, and the service takes the first
 * between the host's lifecycle read and its retirement, which cancels it while it configures. The first's records
 * (STARTING, then its cancelled end, a newer session than the read) are not the second's: the second keeps Starting
 * and its grace, and either its own records drive the phase or its grace runs out and retires it. */
static void
check_superseded_attempt_never_drives_the_phase() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    for (const bool delivered : {false, true}) {
        DecoderHostAndroid host;
        hostDiagnostics = 0;
        serviceStops = 0;
        startDispatches = 0;
        serviceTookAttempt = false;
        nowMs = 700000;
        retained_record() = {{"sessionId", 150}, {"state", "IDLE"}};
        running = false;
        host.refresh();
        check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the first start is dispatched");
        const uint64_t first = lastStartAttempt;
        nowMs = 700250;
        host.refresh();
        check(host.sessionState() == DecoderHost::Starting, "the first start is on its way");

        retirements.clear();
        record_at_retire() = {
            {"sessionId", 151}, {"state", "STARTING"}, {"reason", kRunPending}, {"attemptId", (qint64)first}};
        nowMs = 700500;
        check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}),
              "the second start is accepted: the first is cancelled while it configures");
        const uint64_t second = lastStartAttempt;
        check(second > first && startDispatches == 2 && retirements == QList<uint64_t>{first},
              "the second start is dispatched and supersedes the first");

        nowMs = 700750;
        host.refresh();
        check(host.sessionState() == DecoderHost::Starting && host.failureText().isEmpty(),
              "the superseded attempt's STARTING record leaves the second start Starting");
        retained_record() = {
            {"sessionId", 151}, {"state", "IDLE"}, {"reason", kRunCancelled}, {"attemptId", (qint64)first}};
        nowMs = 701000;
        host.refresh();
        check(host.sessionState() == DecoderHost::Starting && host.failureText().isEmpty()
                  && host.inputFailureKind() == 0,
              "the superseded attempt's cancelled end is not the second start's end");
        check(host.statusText() == QStringLiteral("Starting…"), "the status still reads Starting");

        if (!delivered) {
            /* The second START is still on its way: its grace runs out and retires it, so it never runs later. */
            for (uint64_t at = 701250; at < 702750; at += 250) {
                nowMs = at;
                host.refresh();
                check(host.sessionState() == DecoderHost::Starting,
                      "the grace runs from the superseded attempt's last STARTING record, which the second START "
                      "waits behind");
            }
            check(hostDiagnostics == 0, "nothing is logged under the grace");
            nowMs = 702750;
            host.refresh();
            check(host.sessionState() == DecoderHost::Failed && host.inputFailureKind() == kAttemptUndelivered,
                  "the delayed second start times out as undelivered");
            check(retirements.last() == second, "and is retired, so it can never start later");
            check(lastHostDiagnostic
                      == QStringLiteral(
                          "Start was not delivered to the decoder service within 2250 ms (service state IDLE)"),
                  "the expiry logs the wait since the request");
            host.stop();
            check(host.sessionState() == DecoderHost::Idle && serviceStops == 0, "Dismiss acknowledges it");
        } else {
            /* The second START arrives once the first is cancelled: its own records drive the phase. */
            retained_record() = {
                {"sessionId", 152}, {"state", "STARTING"}, {"reason", kRunPending}, {"attemptId", (qint64)second}};
            nowMs = 701250;
            host.refresh();
            check(host.sessionState() == DecoderHost::Starting, "the second start's STARTING record is followed");
            retained_record() = {
                {"sessionId", 152}, {"state", "RUNNING"}, {"reason", kRunPending}, {"attemptId", (qint64)second}};
            running = true;
            nowMs = 701500;
            host.refresh();
            check(host.sessionState() == DecoderHost::Running && host.statusText() == QStringLiteral("Decoding"),
                  "the second start's RUNNING record publishes Running");
            retained_record() = {{"sessionId", 152},           {"state", "IDLE"},
                                 {"reason", kRunFailed},       {"lastError", "Radio open failed"},
                                 {"inputFailure", 1},          {"inputError", 111},
                                 {"attemptId", (qint64)second}};
            running = false;
            nowMs = 701750;
            host.refresh();
            check(host.sessionState() == DecoderHost::Failed
                      && host.failureText() == QStringLiteral("Radio open failed") && host.inputFailureKind() == 1,
                  "the second start's own terminal record publishes its failure");
            host.stop();
        }
        check(serviceStops == 0, "nothing here stops the service");
    }
    retained_record() = QJsonObject();
}

/* Gate r5 L1: records of a retired attempt, whatever they say, leave the current start's phase, grace, run result
 * and receiver health untouched; the current attempt's own records still drive them. */
static void
check_retired_attempt_records_are_ignored() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    int results = 0;
    int initialized = 0;
    QObject::connect(&host, &DecoderHost::runResultChanged, [&results]() { ++results; });
    int devices = 0;
    QObject::connect(&host, &DecoderHost::sessionInitialized, [&initialized]() { ++initialized; });
    QObject::connect(&host, &DecoderHost::localDeviceChanged, [&devices]() { ++devices; });
    serviceStops = 0;
    serviceTookAttempt = false;
    nowMs = 800000;
    retained_record() = {{"sessionId", 160}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the first start is dispatched");
    const uint64_t first = lastStartAttempt;
    nowMs = 800250;
    host.refresh();
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "a second start supersedes it");
    const uint64_t second = lastStartAttempt;
    check(retirements.last() == first, "the first is retired");

    results = 0;
    devices = 0;
    retained_record() = {{"sessionId", 161},    {"state", "RUNNING"},        {"reason", kRunPending},
                         {"initialized", true}, {"endCause", kEndDetached},  {"receiverSource", kReceiverRtl},
                         {"deviceError", -6},   {"attemptId", (qint64)first}};
    running = true;
    nowMs = 800500;
    host.refresh();
    check(host.sessionState() == DecoderHost::Starting, "a retired attempt's RUNNING record is not the start's run");
    check(host.receiverHealth().value(QStringLiteral("state")).toString() != QStringLiteral("lost") && initialized == 0
              && devices == 0,
          "nor its receiver ending, device error or initialization");
    retained_record() = {
        {"sessionId", 161},  {"state", "IDLE"},   {"reason", kRunFailed},      {"lastError", "Decoder run failed (1)"},
        {"inputFailure", 1}, {"inputError", 111}, {"attemptId", (qint64)first}};
    running = false;
    nowMs = 800750;
    host.refresh();
    check(host.sessionState() == DecoderHost::Starting && host.failureText().isEmpty(),
          "a retired attempt's terminal record is not the start's end");
    check(host.inputFailureKind() == 0 && host.inputFailureCode() == 0 && host.terminalReason() != kRunFailed
              && results == 0,
          "nor its run result");

    retained_record() = {
        {"sessionId", 162}, {"state", "RUNNING"}, {"reason", kRunPending}, {"attemptId", (qint64)second}};
    running = true;
    nowMs = 801000;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "the current attempt's record drives the phase");
    retained_record() = {{"sessionId", 162},
                         {"state", "IDLE"},
                         {"reason", kRunCompleted},
                         {"endCause", kEndDetached},
                         {"receiverSource", kReceiverRtl},
                         {"attemptId", (qint64)second}};
    running = false;
    nowMs = 801250;
    host.refresh();
    check(host.sessionState() == DecoderHost::Idle && host.terminalReason() == kRunCompleted,
          "and its terminal record ends it");
    check(host.receiverHealth().value(QStringLiteral("state")).toString() == QStringLiteral("lost"),
          "with its own receiver ending");
    check(serviceStops == 0, "nothing here stops the service");
    retained_record() = QJsonObject();
}

/* Gate r5 L1: the attempt on its way was taken past the point a retirement can cancel it, between the read that
 * accepted a second start and that start's retirement of it: it runs. The second START would only be rejected as
 * busy, so the second start is refused, and the run on screen is the first, whose records drive the phase. */
static void
check_superseded_attempt_that_ran_keeps_the_screen() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;
    using namespace dsd_android;
    DecoderHostAndroid host;
    serviceStops = 0;
    startDispatches = 0;
    serviceTookAttempt = false;
    nowMs = 900000;
    retained_record() = {{"sessionId", 170}, {"state", "IDLE"}};
    running = false;
    host.refresh();
    check(host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}), "the first start is dispatched");
    const uint64_t first = lastStartAttempt;
    nowMs = 900250;
    host.refresh();
    retirements.clear();
    record_at_retire() = {
        {"sessionId", 171}, {"state", "RUNNING"}, {"reason", kRunPending}, {"attemptId", (qint64)first}};
    running = true;
    check(!host.start(QStringList{QStringLiteral("-i"), QStringLiteral("rtl:0")}),
          "a start whose predecessor ran meanwhile is refused");
    check(startDispatches == 1 && retirements == QList<uint64_t>{first}, "it dispatches nothing");
    check(host.sessionState() == DecoderHost::Starting && host.failureText().isEmpty() && host.inputFailureKind() == 0,
          "and publishes no refusal over the starting run");
    check(lastHostDiagnostic.endsWith(QStringLiteral(" refused: the decoder service is RUNNING")),
          "the refusal is logged with the service state");
    nowMs = 900500;
    host.refresh();
    check(host.sessionState() == DecoderHost::Running, "the first attempt's run is the one on screen");
    retained_record() = {
        {"sessionId", 171}, {"state", "IDLE"}, {"reason", kRunCompleted}, {"attemptId", (qint64)first}};
    running = false;
    nowMs = 900750;
    host.refresh();
    check(host.sessionState() == DecoderHost::Idle, "and its end ends it");
    check(serviceStops == 0, "nothing here stops the service");
    retained_record() = QJsonObject();
}

namespace {
/* What a host's fill sink received, and on which thread. */
struct SignInFills {
    int calls = 0;
    int token = 0;
    bool hasUsername = false;
    bool hasPassword = false;
    QString username;
    QString password;
    bool onGuiThread = false;

    void
    sinkInto(dsd_android::DecoderHostAndroid& host) {
        host.setSignInFillSink(
            [this](int fillToken, bool hasUser, const QString& user, bool hasPass, const QString& pass) {
                ++calls;
                token = fillToken;
                hasUsername = hasUser;
                hasPassword = hasPass;
                username = user;
                password = pass;
                onGuiThread = QThread::currentThread() == QCoreApplication::instance()->thread();
            });
    }
};

/* As nativeSignInFilled() does, from a thread of its own (the Android main thread); true when it left both empty. */
bool
post_fill_from_another_thread(int token, bool hasUser, const QString& user, bool hasPass, const QString& pass) {
    bool emptied = false;
    std::thread poster([&]() {
        QString username = user;
        QString password = pass;
        dsd_android::DecoderHostAndroid::postSignInFill(token, hasUser, username, hasPass, password);
        emptied = username.isEmpty() && password.isEmpty();
    });
    poster.join();
    return emptied;
}
} // namespace

/*
 * A password manager's fill reaches the Qt thread's relay through the newest live host, queued: never on the Android
 * main thread, never on a host that went, and the strings handed over are taken from the caller.
 */
static void
check_sign_in_fill_reaches_the_live_host() {
    using dsd_android::DecoderHostAndroid;
    check(post_fill_from_another_thread(3, true, QStringLiteral("alice"), true, QStringLiteral("s3cret")),
          "a fill with no host is taken and dropped");
    QCoreApplication::processEvents();

    DecoderHostAndroid host;
    check(host.signInAutofillSupported(), "Android offers the sign-in form, so the relay samples and settles for it");
    SignInFills fills;
    fills.sinkInto(host);
    check(post_fill_from_another_thread(7, true, QStringLiteral("alice"), true, QStringLiteral("s3cret")),
          "the poster's strings are taken, not copied");
    check(fills.calls == 0, "a fill is queued, not run on the posting thread");
    QCoreApplication::processEvents();
    check(fills.calls == 1 && fills.onGuiThread, "it reaches the sink once, on the GUI thread");
    check(fills.token == 7 && fills.hasUsername && fills.hasPassword, "with its token and what it filled");
    check(fills.username == QStringLiteral("alice") && fills.password == QStringLiteral("s3cret"),
          "and the values filled");

    post_fill_from_another_thread(8, false, QString(), true, QStringLiteral("only"));
    QCoreApplication::processEvents();
    check(fills.calls == 2 && fills.token == 8 && !fills.hasUsername && fills.hasPassword
              && fills.password == QStringLiteral("only"),
          "a password-only fill says so");

    {
        DecoderHostAndroid newer;
        SignInFills newest;
        newest.sinkInto(newer);
        post_fill_from_another_thread(9, true, QStringLiteral("bob"), false, QString());
        QCoreApplication::processEvents();
        check(newest.calls == 1 && newest.username == QStringLiteral("bob"), "the newest host takes a fill");
        check(fills.calls == 2, "and only it");
        post_fill_from_another_thread(10, true, QStringLiteral("carol"), false, QString());
        /* Gone before the queued call runs: it goes with the host, unrun. */
    }
    QCoreApplication::processEvents();
    check(fills.calls == 2, "a fill queued to a host that went is dropped");
    post_fill_from_another_thread(11, true, QStringLiteral("dave"), false, QString());
    QCoreApplication::processEvents();
    check(fills.calls == 3 && fills.token == 11, "once the newer host goes, the older one takes fills again");
    host.setSignInFillSink(nullptr);
}

/* An answer about the saved password (#1160) takes a fill's way in: queued to the newest live host's GUI thread. */
static void
check_saved_password_answers_reach_the_live_host() {
    using dsd_android::DecoderHostAndroid;
    using dsd_qt::DecoderHost;

    struct Answers {
        int calls = 0;
        int request = 0;
        int outcome = 0;
        QString password;
        bool onGuiThread = false;
    } answers;

    const auto post = [](int request, int outcome, const QString& text) {
        bool emptied = false;
        std::thread poster([&]() {
            QString password = text;
            DecoderHostAndroid::postSavedPassword(request, outcome, password);
            emptied = password.isEmpty();
        });
        poster.join();
        return emptied;
    };
    check(post(1, DecoderHost::SavedPasswordLoaded, QStringLiteral("s3cret")), "an answer with no host is dropped");
    QCoreApplication::processEvents();

    DecoderHostAndroid host;
    host.setSavedPasswordSink([&answers](int request, int outcome, const QString& password) {
        ++answers.calls;
        answers.request = request;
        answers.outcome = outcome;
        answers.password = QString(password.constData(), password.size());
        answers.onGuiThread = QThread::currentThread() == QCoreApplication::instance()->thread();
    });
    check(post(2, DecoderHost::SavedPasswordLoaded, QStringLiteral("s3cret")), "the poster's password is taken");
    check(answers.calls == 0, "an answer is queued, not run on the store's thread");
    QCoreApplication::processEvents();
    check(answers.calls == 1 && answers.onGuiThread && answers.request == 2
              && answers.outcome == DecoderHost::SavedPasswordLoaded && answers.password == QStringLiteral("s3cret"),
          "it reaches the sink once, whole, on the GUI thread");
    {
        DecoderHostAndroid newer;
        post(3, DecoderHost::SavedPasswordSaved, QString());
        /* Gone before the queued call runs: it goes with the host, unrun. */
    }
    QCoreApplication::processEvents();
    check(answers.calls == 1, "an answer queued to a host that went is dropped");
    host.setSavedPasswordSink(nullptr);
    post(4, DecoderHost::SavedPasswordSaved, QString());
    QCoreApplication::processEvents();
    check(answers.calls == 1, "and so is one with no sink");
}

namespace {
/* The Android host, keeping each file browser answer (#830) with its signal, id and map; it counts access changes. */
class FileHost : public dsd_android::DecoderHostAndroid {
  public:
    struct Answer {
        QString signal;
        qint64 id;
        QVariantMap result;
    };

    FileHost() {
        QObject::connect(this, &DecoderHost::fileRootsListed, this, [this](qint64 id, const QVariantMap& result) {
            answers.append({QStringLiteral("roots"), id, result});
        });
        QObject::connect(this, &DecoderHost::folderListed, this, [this](qint64 id, const QVariantMap& result) {
            answers.append({QStringLiteral("folder"), id, result});
        });
        QObject::connect(this, &DecoderHost::fileHandoffChecked, this, [this](qint64 id, const QVariantMap& result) {
            answers.append({QStringLiteral("handoff"), id, result});
        });
        QObject::connect(this, &DecoderHost::fileAccessRequestDone, this, [this](qint64 id, const QString& outcome) {
            answers.append({QStringLiteral("access"), id, {{QStringLiteral("outcome"), outcome}}});
        });
        QObject::connect(this, &DecoderHost::fileAccessChanged, this, [this] { ++accessChanges; });
    }

    /* Each answer as "<signal> <id> <status>", the status being a hand-off's reason ("ok" when it is) or an outcome. */
    QStringList
    lines() const {
        QStringList out;
        for (const Answer& answer : answers) {
            QString word = answer.result.value(QStringLiteral("status")).toString();
            if (answer.signal == QLatin1String("handoff")) {
                word = answer.result.value(QStringLiteral("ok")).toBool()
                           ? QStringLiteral("ok")
                           : answer.result.value(QStringLiteral("reason")).toString();
            } else if (answer.signal == QLatin1String("access")) {
                word = answer.result.value(QStringLiteral("outcome")).toString();
            }
            out.append(answer.signal + QLatin1Char(' ') + QString::number(answer.id) + QLatin1Char(' ') + word);
        }
        return out;
    }

    QList<Answer> answers;
    int accessChanges = 0;
};

QString
answer_line(const char* signal, qint64 id, const char* status) {
    return QLatin1String(signal) + QLatin1Char(' ') + QString::number(id) + QLatin1Char(' ') + QLatin1String(status);
}

// A name with a space, '#' and '%', as FileListing lists it: the reference encodes each once (#830).
QString
listed_reference() {
    return QStringLiteral("file:///storage/emulated/0/Download/a%20b%231%25.csv");
}

/* One FileBrowser.pollRecord() record, as org.json writes it: @p fields are the members after id and kind. */
QString
file_record(qint64 id, const char* kind, const QString& fields) {
    return QStringLiteral(R"({"id":)") + QString::number(id) + QStringLiteral(R"(,"kind":")") + QLatin1String(kind)
           + QLatin1Char('"') + (fields.isEmpty() ? QString() : QLatin1Char(',') + fields) + QLatin1Char('}');
}

const char* const kRootJson = R"({"key":"removable:6187-25A8","kind":"removable","title":"USB drive",)"
                              R"("path":"/mnt/media_rw/6187-25A8","state":"needsRestart","detail":"mounted"})";
const char* const kFolderJson = R"({"name":"Lists","path":"/storage/emulated/0/Download/Lists","reference":"",)"
                                R"("dir":true,"size":0,"modifiedMs":0})";

QString
roots_record(qint64 id) {
    return file_record(id, "roots",
                       QStringLiteral(R"("status":"ok","generation":4,"roots":[)") + QLatin1String(kRootJson)
                           + QLatin1Char(']'));
}

QString
entry_json() {
    return QStringLiteral(R"({"name":"a b#1%.csv","path":"/storage/emulated/0/Download/a b#1%.csv","reference":")")
           + listed_reference() + QStringLiteral(R"(","dir":false,"size":4200000,"modifiedMs":1762646400000})");
}

QString
listing_record(qint64 id) {
    return file_record(id, "listing",
                       QStringLiteral(R"("status":"ok","snapshot":12,"offset":0,"entries":[)")
                           + QLatin1String(kFolderJson) + QLatin1Char(',') + entry_json()
                           + QStringLiteral(R"(],"more":true,"hiddenByFilter":3,"hiddenByName":2)"));
}

QString
status_record(qint64 id, const char* status) {
    return file_record(id, "listing", QStringLiteral(R"("status":")") + QLatin1String(status) + QLatin1Char('"'));
}

QString
handoff_record(qint64 id) {
    return file_record(id, "handoff",
                       QStringLiteral(R"("ok":true,"reference":")") + listed_reference()
                           + QStringLiteral(R"(","name":"a b#1%.csv","reason":"")"));
}

QString
access_record(qint64 id, const char* outcome) {
    return file_record(id, "access", QStringLiteral(R"("outcome":")") + QLatin1String(outcome) + QLatin1Char('"'));
}

QVariantMap
csv_filter(bool showAll) {
    return {{QStringLiteral("kind"), QStringLiteral("csv")}, {QStringLiteral("showAll"), showAll}};
}

/* The maps the records above answer with: the record's fields, typed, less id and kind. */
QVariantMap
expected_roots() {
    const QVariantMap root{{QStringLiteral("key"), QStringLiteral("removable:6187-25A8")},
                           {QStringLiteral("kind"), QStringLiteral("removable")},
                           {QStringLiteral("title"), QStringLiteral("USB drive")},
                           {QStringLiteral("path"), QStringLiteral("/mnt/media_rw/6187-25A8")},
                           {QStringLiteral("state"), QStringLiteral("needsRestart")},
                           {QStringLiteral("detail"), QStringLiteral("mounted")}};
    return {{QStringLiteral("status"), QStringLiteral("ok")},
            {QStringLiteral("generation"), qint64(4)},
            {QStringLiteral("roots"), QVariantList{root}}};
}

QVariantMap
expected_listing() {
    const QVariantMap folder{{QStringLiteral("name"), QStringLiteral("Lists")},
                             {QStringLiteral("path"), QStringLiteral("/storage/emulated/0/Download/Lists")},
                             {QStringLiteral("reference"), QString()},
                             {QStringLiteral("dir"), true},
                             {QStringLiteral("size"), qint64(0)},
                             {QStringLiteral("modifiedMs"), qint64(0)}};
    const QVariantMap file{{QStringLiteral("name"), QStringLiteral("a b#1%.csv")},
                           {QStringLiteral("path"), QStringLiteral("/storage/emulated/0/Download/a b#1%.csv")},
                           {QStringLiteral("reference"), listed_reference()},
                           {QStringLiteral("dir"), false},
                           {QStringLiteral("size"), qint64(4200000)},
                           {QStringLiteral("modifiedMs"), qint64(1762646400000)}};
    return {{QStringLiteral("status"), QStringLiteral("ok")},
            {QStringLiteral("snapshot"), qint64(12)},
            {QStringLiteral("offset"), qint64(0)},
            {QStringLiteral("entries"), QVariantList{folder, file}},
            {QStringLiteral("more"), true},
            {QStringLiteral("hiddenByFilter"), qint64(3)},
            {QStringLiteral("hiddenByName"), qint64(2)}};
}

QVariantMap
expected_handoff() {
    return {{QStringLiteral("ok"), true},
            {QStringLiteral("reference"), listed_reference()},
            {QStringLiteral("name"), QStringLiteral("a b#1%.csv")},
            {QStringLiteral("reason"), QString()}};
}

/* Records naming no request: no id, or one that is not a whole number above 0. They are ignored. */
QStringList
unidentified_file_records(qint64 handoff) {
    return {
        QStringLiteral("{"),
        QStringLiteral("[]"),
        QStringLiteral("null"),
        handoff_record(handoff).replace(QStringLiteral(R"("id":)") + QString::number(handoff),
                                        QStringLiteral(R"("id":")") + QString::number(handoff) + QLatin1Char('"')),
        handoff_record(handoff).replace(QStringLiteral(R"("id":)") + QString::number(handoff),
                                        QStringLiteral(R"("id":)") + QString::number(handoff) + QStringLiteral(".5")),
        handoff_record(handoff).replace(QStringLiteral(R"("id":)") + QString::number(handoff),
                                        QStringLiteral(R"("id":0)")),
        handoff_record(handoff).replace(QStringLiteral(R"("id":)") + QString::number(handoff),
                                        QStringLiteral(R"("id":-)") + QString::number(handoff)),
    };
}

/*
 * Records for live requests @p handoff, @p listing, @p roots and @p access that are malformed or of another kind,
 * each with the line its request is answered with: "failed", as FileBrowser can no longer answer it.
 */
QList<QPair<QString, QString>>
malformed_file_records(qint64 handoff, qint64 listing, qint64 roots, qint64 access) {
    const QString root = QLatin1String(kRootJson);
    const QString h = answer_line("handoff", handoff, "failed");
    const QString l = answer_line("folder", listing, "failed");
    const QString r = answer_line("roots", roots, "failed");
    const QString a = answer_line("access", access, "failed");
    return {
        {file_record(handoff, "picked", QStringLiteral(R"("uri":"content://x/y","name":"x","downloads":false)")), h},
        {file_record(handoff, "access", QStringLiteral(R"("outcome":"granted")")), h},
        {file_record(listing, "roots", QStringLiteral(R"("status":"ok","generation":4,"roots":[])")), l},
        {file_record(roots, "listing", QStringLiteral(R"("status":"busy")")), r},
        {file_record(access, "handoff", QStringLiteral(R"("ok":false,"reference":"","name":"","reason":"busy")")), a},
        {handoff_record(handoff).replace(QStringLiteral(R"("ok":true)"), QStringLiteral(R"("ok":"true")")), h},
        {handoff_record(handoff).replace(QStringLiteral(R"(,"name":"a b#1%.csv")"), QString()), h},
        {file_record(listing, "listing", QStringLiteral(R"("snapshot":12)")), l},
        {file_record(listing, "listing", QStringLiteral(R"("status":"")")), l},
        {file_record(listing, "listing",
                     QStringLiteral(R"("status":"ok","snapshot":12,"offset":0,"more":false,)"
                                    R"("hiddenByFilter":0,"hiddenByName":0)")),
         l},
        {listing_record(listing).replace(QStringLiteral(R"(,"hiddenByName":2)"), QString()), l},
        {listing_record(listing).replace(QStringLiteral(R"("more":true)"), QStringLiteral(R"("more":"no")")), l},
        {listing_record(listing).replace(QStringLiteral(R"("dir":true,)"), QString()), l},
        {listing_record(listing).replace(QStringLiteral(R"("size":4200000)"), QStringLiteral(R"("size":4200000.5)")),
         l},
        {listing_record(listing).replace(QStringLiteral(R"("offset":0)"), QStringLiteral(R"("offset":0.5)")), l},
        {listing_record(listing).replace(QStringLiteral(R"("snapshot":12)"), QStringLiteral(R"("snapshot":12.5)")), l},
        {roots_record(roots).replace(QStringLiteral(R"("generation":4)"), QStringLiteral(R"("generation":4.5)")), r},
        {file_record(roots, "roots", QStringLiteral(R"("status":"ok","roots":[)") + root + QLatin1Char(']')), r},
        {roots_record(roots).replace(QStringLiteral(R"("title":"USB drive")"), QStringLiteral(R"("title":7)")), r},
        {file_record(roots, "roots", QStringLiteral(R"("status":"ok","generation":4,"roots":{})")), r},
        {file_record(access, "access", QStringLiteral(R"("outcome":"")")), a},
        {file_record(access, "access", QStringLiteral(R"("outcome":1)")), a},
    };
}
} // namespace

/*
 * #830: each request reaches FileBrowser with its arguments and the host's id, and nothing answers inside the call.
 * refresh() drains FileBrowser's records in order; a record answers its live request once, with the record's fields as
 * the map. A request the platform could not take is answered "failed", queued.
 */
static void
check_file_browser_requests() {
    fileBrowser() = PlatformFileBrowser();
    FileHost host;
    check(host.fileBrowserSupported() && host.property("fileBrowserSupported").toBool(),
          "QML finds the Android host's file browser");
    check(fileBrowser().calls == QStringList{QStringLiteral("start")}, "the host starts FileBrowser once, when made");
    fileBrowser().calls.clear();
    const qint64 s = host.openFileBrowserSession();
    const qint64 t = host.openFileBrowserSession();
    const qint64 roots = host.requestFileRoots(s);
    const qint64 listing =
        host.requestFolderListing(s, QStringLiteral("removable:6187-25A8"), 4,
                                  QStringLiteral("/mnt/media_rw/6187-25A8/Lists"), csv_filter(false));
    const qint64 handoff = host.requestFileHandoff(t, QStringLiteral("storage"), 4, listed_reference());
    const qint64 page = host.requestMorePage(t, 12, 500);
    const qint64 access = host.requestFileAccess(s);
    check(t > s && roots > t && listing > roots && handoff > listing && page > handoff && access > page,
          "each request takes a new id");
    check(fileBrowser().calls
              == QStringList{QStringLiteral("roots %1 %2").arg(roots).arg(s),
                             QStringLiteral("folder %1 %2 removable:6187-25A8 4 /mnt/media_rw/6187-25A8/Lists csv "
                                            "filtered")
                                 .arg(listing)
                                 .arg(s),
                             QStringLiteral("handoff %1 %2 storage 4 ").arg(handoff).arg(t) + listed_reference(),
                             QStringLiteral("more %1 %2 12 500").arg(page).arg(t),
                             QStringLiteral("access %1").arg(access)},
          "each request reaches FileBrowser with its arguments and the host's id");
    check(host.answers.isEmpty(), "nothing is answered inside a request");
    QCoreApplication::processEvents();
    check(host.answers.isEmpty(), "nothing answers a request the platform took but its record");

    // Written in another order than asked: the records' order is the answers' order.
    fileBrowser().records = QStringList{access_record(access, "settingsOpened"), handoff_record(handoff),
                                        status_record(page, "expired"), roots_record(roots), listing_record(listing)};
    host.refresh();
    check(fileBrowser().records.isEmpty(), "refresh() reads every record waiting");
    check(host.lines()
              == QStringList{answer_line("access", access, "settingsOpened"), answer_line("handoff", handoff, "ok"),
                             answer_line("folder", page, "expired"), answer_line("roots", roots, "ok"),
                             answer_line("folder", listing, "ok")},
          "the records answer their requests in the order FileBrowser wrote them");
    if (host.answers.size() == 5) {
        check(host.answers.at(1).result == expected_handoff(),
              "a hand-off answer is the record's fields: the reference as listed, the name never decoded");
        check(host.answers.at(2).result == QVariantMap{{QStringLiteral("status"), QStringLiteral("expired")}},
              "a page that is not ok carries its status only");
        check(host.answers.at(3).result == expected_roots(), "a roots answer is the record's fields, typed");
        check(host.answers.at(4).result == expected_listing(), "a listing answer is the record's fields, typed");
    }
    fileBrowser().records = QStringList{access_record(access, "granted"), handoff_record(handoff), listing_record(page),
                                        roots_record(roots), status_record(listing, "gone")};
    host.refresh();
    QCoreApplication::processEvents();
    check(host.answers.size() == 5, "a request is answered once; later records for it are dropped");

    // A record naming no request is ignored: the request stays live and its own record still answers it.
    host.answers.clear();
    const qint64 handoff2 = host.requestFileHandoff(s, QStringLiteral("inbox"), 4, listed_reference());
    fileBrowser().records = unidentified_file_records(handoff2);
    host.refresh();
    QCoreApplication::processEvents();
    check(host.answers.isEmpty(), "a record with no readable id is ignored");
    fileBrowser().records = QStringList{handoff_record(handoff2)};
    host.refresh();
    check(host.lines() == QStringList{answer_line("handoff", handoff2, "ok")},
          "its request stays live and its own record answers it");

    /* A record for a live request that is malformed or of another kind settles that request "failed", at once and
     * once, so it is never left waiting; each such record, alone, against requests of their own. */
    const int malformed = malformed_file_records(0, 0, 0, 0).size();
    for (int i = 0; i < malformed; ++i) {
        host.answers.clear();
        const qint64 handoff3 = host.requestFileHandoff(s, QStringLiteral("inbox"), 4, listed_reference());
        const qint64 listing3 = host.requestFolderListing(t, QStringLiteral("inbox"), 4, QString(), csv_filter(true));
        const qint64 roots3 = host.requestFileRoots(t);
        const qint64 access3 = host.requestFileAccess(s);
        const QPair<QString, QString> bad = malformed_file_records(handoff3, listing3, roots3, access3).at(i);
        fileBrowser().records = QStringList{bad.first};
        host.refresh();
        check(host.lines() == QStringList{bad.second},
              qPrintable(QStringLiteral("a malformed record for a live request answers it failed: ") + bad.first));
        fileBrowser().records = QStringList{handoff_record(handoff3), listing_record(listing3), roots_record(roots3),
                                            access_record(access3, "granted")};
        host.refresh();
        QCoreApplication::processEvents();
        check(host.answers.size() == 4, "the failed request takes no later record; the others answer once");
        host.cancelFileRequest(handoff3);
        host.cancelFileRequest(listing3);
        host.cancelFileRequest(roots3);
        host.cancelFileRequest(access3);
        QCoreApplication::processEvents();
    }

    // FileBrowser could not take it (not started, a malformed reference, a JNI call that failed): "failed", queued.
    host.answers.clear();
    fileBrowser().calls.clear();
    fileBrowser().takes = false;
    const qint64 failedRoots = host.requestFileRoots(s);
    const qint64 failedListing = host.requestFolderListing(s, QStringLiteral("inbox"), 4, QString(), csv_filter(false));
    const qint64 failedHandoff = host.requestFileHandoff(t, QStringLiteral("inbox"), 4, listed_reference());
    const qint64 failedPage = host.requestMorePage(t, 12, 500);
    const qint64 failedAccess = host.requestFileAccess(t);
    fileBrowser().takes = true;
    check(host.answers.isEmpty(), "a refusal is not answered inside the request");
    QCoreApplication::processEvents();
    check(
        host.lines()
            == QStringList{answer_line("roots", failedRoots, "failed"), answer_line("folder", failedListing, "failed"),
                           answer_line("handoff", failedHandoff, "failed"), answer_line("folder", failedPage, "failed"),
                           answer_line("access", failedAccess, "failed")},
        "a request FileBrowser could not take is answered failed, queued");
    check(!host.answers.isEmpty()
              && host.answers.first().result
                     == QVariantMap{{QStringLiteral("status"), QStringLiteral("failed")},
                                    {QStringLiteral("generation"), qint64(0)},
                                    {QStringLiteral("roots"), QVariantList()}},
          "a failed roots request has no roots");
    check(host.answers.size() == 5
              && host.answers.at(3).result == QVariantMap{{QStringLiteral("status"), QStringLiteral("failed")}},
          "a failed page carries its status only");
    fileBrowser().records =
        QStringList{roots_record(failedRoots), listing_record(failedListing), handoff_record(failedHandoff),
                    listing_record(failedPage), access_record(failedAccess, "granted")};
    host.refresh();
    check(host.answers.size() == 5, "a failed request takes no record");
    check(fileBrowser().calls.filter(QStringLiteral("cancel")).isEmpty(),
          "a request the platform never took is never cancelled there");

    // A flow that asks again from inside an answer (Refresh, a retry) does so during the drain.
    FileHost again;
    const qint64 session = again.openFileBrowserSession();
    const qint64 first = again.requestFileRoots(session);
    qint64 second = 0;
    QObject::connect(&again, &dsd_qt::DecoderHost::fileRootsListed, &again,
                     [&again, &second, first, session](qint64 id, const QVariantMap&) {
                         if (id == first && second == 0) {
                             second = again.requestFileRoots(session);
                         }
                     });
    // Ids go up by one, so the record for the request the slot will make can wait in the same drain.
    fileBrowser().records = QStringList{roots_record(first), roots_record(first + 1)};
    again.refresh();
    check(second == first + 1
              && again.lines() == QStringList{answer_line("roots", first, "ok"), answer_line("roots", second, "ok")},
          "a request made from an answer during the drain is answered by its record later in the same drain");
}

/*
 * #830: a cancel, a session close and a superseding listing retire a request at once: it is answered "cancelled",
 * queued, FileBrowser is told once, and a record that still comes for it is dropped. A request naming a closed session
 * never reaches FileBrowser.
 */
static void
check_file_browser_retirement() {
    fileBrowser() = PlatformFileBrowser();
    FileHost host;
    const qint64 s = host.openFileBrowserSession();
    const qint64 cancelled = host.requestFolderListing(s, QStringLiteral("inbox"), 4, QString(), csv_filter(false));
    fileBrowser().calls.clear();
    host.cancelFileRequest(cancelled);
    host.cancelFileRequest(cancelled);
    check(fileBrowser().calls == QStringList{QStringLiteral("cancel %1").arg(cancelled)},
          "a cancel reaches FileBrowser at once, once");
    check(host.answers.isEmpty(), "a cancel is not answered inside the call");
    QCoreApplication::processEvents();
    check(host.lines() == QStringList{answer_line("folder", cancelled, "cancelled")},
          "a cancelled request is answered cancelled, queued");
    fileBrowser().records = QStringList{listing_record(cancelled)};
    host.refresh();
    QCoreApplication::processEvents();
    check(host.answers.size() == 1, "a cancelled request's record is dropped");

    // One listing or page per session: a newer one supersedes it, on the platform first.
    host.answers.clear();
    fileBrowser().calls.clear();
    const qint64 older = host.requestFolderListing(s, QStringLiteral("inbox"), 4, QString(), csv_filter(false));
    const qint64 newer =
        host.requestFolderListing(s, QStringLiteral("inbox"), 4, QStringLiteral("/x"), csv_filter(true));
    const qint64 page = host.requestMorePage(s, 12, 500);
    const qint64 other = host.openFileBrowserSession();
    const qint64 elsewhere = host.requestFolderListing(other, QStringLiteral("inbox"), 4, QString(), csv_filter(false));
    check(fileBrowser().calls
              == QStringList{QStringLiteral("folder %1 %2 inbox 4  csv filtered").arg(older).arg(s),
                             QStringLiteral("cancel %1").arg(older),
                             QStringLiteral("folder %1 %2 inbox 4 /x csv all").arg(newer).arg(s),
                             QStringLiteral("cancel %1").arg(newer),
                             QStringLiteral("more %1 %2 12 500").arg(page).arg(s),
                             QStringLiteral("folder %1 %2 inbox 4  csv filtered").arg(elsewhere).arg(other)},
          "a newer listing or page cancels the session's older one on the platform, and another session's stays");
    QCoreApplication::processEvents();
    fileBrowser().records =
        QStringList{listing_record(older), listing_record(newer), listing_record(page), status_record(elsewhere, "ok")};
    host.refresh();
    check(host.lines()
              == QStringList{answer_line("folder", older, "cancelled"), answer_line("folder", newer, "cancelled"),
                             answer_line("folder", page, "ok"), answer_line("folder", elsewhere, "failed")},
          "each superseded listing is answered cancelled once, only the live page's record answers it, and the other "
          "session's listing, sent a malformed ok record, is answered failed");

    // Closing a session retires each of its requests, the access request too, then closes it on the platform.
    host.answers.clear();
    const qint64 closing = host.openFileBrowserSession();
    const qint64 roots = host.requestFileRoots(closing);
    const qint64 handoff = host.requestFileHandoff(closing, QStringLiteral("inbox"), 4, listed_reference());
    const qint64 access = host.requestFileAccess(closing);
    const qint64 listing = host.requestFolderListing(closing, QStringLiteral("inbox"), 4, QString(), csv_filter(false));
    fileBrowser().calls.clear();
    host.closeFileBrowserSession(closing);
    check(fileBrowser().calls
              == QStringList{QStringLiteral("cancel %1").arg(roots), QStringLiteral("cancel %1").arg(handoff),
                             QStringLiteral("cancel %1").arg(access), QStringLiteral("cancel %1").arg(listing),
                             QStringLiteral("close %1").arg(closing)},
          "closing a session cancels each of its requests on the platform once, then closes it there");
    check(host.answers.isEmpty(), "a close is not answered inside the call");
    QCoreApplication::processEvents();
    check(host.lines()
              == QStringList{answer_line("roots", roots, "cancelled"), answer_line("handoff", handoff, "cancelled"),
                             answer_line("access", access, "cancelled"), answer_line("folder", listing, "cancelled")},
          "each live request of the closed session is answered cancelled once");
    fileBrowser().records = QStringList{roots_record(roots), handoff_record(handoff), access_record(access, "granted"),
                                        listing_record(listing)};
    host.refresh();
    QCoreApplication::processEvents();
    check(host.answers.size() == 4, "the closed session's records are dropped");

    fileBrowser().calls.clear();
    const qint64 late = host.requestFileRoots(closing);
    const qint64 lateAccess = host.requestFileAccess(closing);
    check(fileBrowser().calls.isEmpty(), "a request naming a closed session never reaches FileBrowser");
    QCoreApplication::processEvents();
    check(host.lines().mid(4)
              == QStringList{answer_line("roots", late, "cancelled"), answer_line("access", lateAccess, "cancelled")},
          "and is answered cancelled");
}

/*
 * #830: one storage access request app-wide. A second call returns the live one; FileBrowser's outcome settles it; a
 * cancel answers "cancelled"; without an activity context it is "failed".
 */
static void
check_file_access_requests() {
    fileBrowser() = PlatformFileBrowser();
    FileHost host;
    fileBrowser().calls.clear();
    const qint64 s = host.openFileBrowserSession();
    const qint64 access = host.requestFileAccess(s);
    check(host.requestFileAccess(s) == access
              && fileBrowser().calls == QStringList{QStringLiteral("access %1").arg(access)},
          "a second access request returns the live one and asks the platform once");
    fileBrowser().records = QStringList{access_record(access, "settingsOpened")};
    host.refresh();
    check(host.lines() == QStringList{answer_line("access", access, "settingsOpened")},
          "FileBrowser's settingsOpened answers it");

    const qint64 next = host.requestFileAccess(s);
    check(next != access && fileBrowser().calls.last() == QStringLiteral("access %1").arg(next),
          "once answered, the next access request is a new one");
    host.cancelFileRequest(next);
    check(fileBrowser().calls.last() == QStringLiteral("cancel %1").arg(next), "its cancel reaches FileBrowser");
    QCoreApplication::processEvents();
    check(host.lines().last() == answer_line("access", next, "cancelled"), "a cancelled access request is cancelled");
    fileBrowser().records = QStringList{access_record(next, "granted")};
    host.refresh();
    check(host.answers.size() == 2, "a cancelled launch's late answer is dropped");

    fileBrowser().activity = false;
    fileBrowser().calls.clear();
    const qint64 noActivity = host.requestFileAccess(s);
    fileBrowser().activity = true;
    check(fileBrowser().calls.isEmpty(), "without an activity context FileBrowser is not asked");
    QCoreApplication::processEvents();
    check(host.lines().last() == answer_line("access", noActivity, "failed"),
          "an access request with no activity context is failed");

    /* FileBrowser raises the refresh flag and then writes the answer, both on the Android main thread: a grant can land
     * after the drain's first take and before its poll. The answer still finds fileAccess() granted. */
    fileBrowser().accessState =
        QStringLiteral(R"({"declared":true,"granted":false,"route":"permission","apiLevel":29,"rootsGeneration":0})");
    host.refreshFileAccess();
    const qint64 grant = host.requestFileAccess(s);
    bool grantedAtAnswer = false;
    QObject::connect(&host, &dsd_qt::DecoderHost::fileAccessRequestDone, &host,
                     [&host, &grantedAtAnswer, grant](qint64 id, const QString&) {
                         if (id == grant) {
                             grantedAtAnswer = host.fileAccess().value(QStringLiteral("granted")).toBool();
                         }
                     });
    fileBrowser().records = QStringList{access_record(grant, "granted")};
    fileBrowser().grantWithNextRecord =
        QStringLiteral(R"({"declared":true,"granted":true,"route":"permission","apiLevel":29,"rootsGeneration":1})");
    host.refresh();
    check(host.lines().last() == answer_line("access", grant, "granted") && grantedAtAnswer,
          "a granted answer finds fileAccess() granted although the grant came after the drain began");
}

/*
 * #830: the access answer's re-read of fileAccess() emits fileAccessChanged() before the answer settles, and the browser
 * answers that at once by cancelling its roots request and asking again. The answer must not hold a place in the live
 * requests across that: here the slot grows them past a rehash, so a place held from before points nowhere. The answer
 * still settles once, and the cancelled request is answered once, cancelled.
 */
static void
check_access_answer_survives_request_changes() {
    fileBrowser() = PlatformFileBrowser();
    FileHost host;
    fileBrowser().accessState =
        QStringLiteral(R"({"declared":true,"granted":false,"route":"permission","apiLevel":29,"rootsGeneration":0})");
    host.refreshFileAccess();
    const qint64 s = host.openFileBrowserSession();
    const qint64 roots = host.requestFileRoots(s);
    const qint64 access = host.requestFileAccess(s);
    QList<qint64> asked;
    QObject::connect(&host, &dsd_qt::DecoderHost::fileAccessChanged, &host, [&host, &asked, roots, s] {
        if (!asked.isEmpty()) {
            return;
        }
        host.cancelFileRequest(roots);
        for (int i = 0; i < 200; ++i) {
            asked.append(host.requestFileRoots(s));
        }
    });
    fileBrowser().records = QStringList{access_record(access, "granted")};
    fileBrowser().grantWithNextRecord =
        QStringLiteral(R"({"declared":true,"granted":true,"route":"permission","apiLevel":29,"rootsGeneration":1})");
    host.refresh();
    check(asked.size() == 200, "the grant's re-read ran the browser's slot before the answer settled");
    check(host.lines() == QStringList{answer_line("access", access, "granted")}, "the access answer settles once");
    QCoreApplication::processEvents();
    check(host.lines().size() == 2 && host.lines().last() == answer_line("roots", roots, "cancelled"),
          "the roots request the slot cancelled is answered cancelled, once");
    QStringList records;
    for (const qint64 id : asked) {
        records.append(roots_record(id));
    }
    fileBrowser().records = records;
    host.refresh();
    check(host.answers.size() == 202, "each request the slot made is still live and answered by its record");
    // An access answer whose request the slot itself retires is not settled a second time.
    host.answers.clear();
    fileBrowser().accessState =
        QStringLiteral(R"({"declared":true,"granted":false,"route":"permission","apiLevel":29,"rootsGeneration":2})");
    host.refreshFileAccess();
    const qint64 retired = host.requestFileAccess(s);
    QObject::connect(&host, &dsd_qt::DecoderHost::fileAccessChanged, &host,
                     [&host, retired] { host.cancelFileRequest(retired); });
    fileBrowser().records = QStringList{access_record(retired, "granted")};
    fileBrowser().grantWithNextRecord =
        QStringLiteral(R"({"declared":true,"granted":true,"route":"permission","apiLevel":29,"rootsGeneration":3})");
    host.refresh();
    QCoreApplication::processEvents();
    check(host.lines() == QStringList{answer_line("access", retired, "cancelled")},
          "an access request the slot cancelled is answered cancelled only");
}

static QVariantMap
access_reading(bool declared, bool granted, const char* route, int apiLevel, qint64 generation) {
    return {{QStringLiteral("declared"), declared},
            {QStringLiteral("granted"), granted},
            {QStringLiteral("route"), QLatin1String(route)},
            {QStringLiteral("apiLevel"), apiLevel},
            {QStringLiteral("rootsGeneration"), generation}};
}

/*
 * #830: refresh() reads FileBrowser.accessState() only when takeAccessRefresh() says it may have changed (a resume, a
 * volume change, a permission answer); refreshFileAccess() reads it at once. fileAccessChanged() follows a change only,
 * and a malformed state keeps the last reading.
 */
static void
check_file_access_state() {
    fileBrowser() = PlatformFileBrowser();
    const QVariantMap none = access_reading(false, false, "none", 0, 0);
    {
        const FileHost unread;
        check(fileBrowser().accessReads == 1 && unread.fileAccess() == none
                  && unread.property("fileAccess").toMap() == none,
              "the constructor reads the access state; a malformed first reading leaves the base reading");
    }
    fileBrowser().accessState =
        QStringLiteral(R"({"declared":true,"granted":false,"route":"settings","apiLevel":36,"rootsGeneration":1})");
    FileHost host;
    const QVariantMap before = access_reading(true, false, "settings", 36, 1);
    check(fileBrowser().accessReads == 2 && host.fileAccess() == before
              && host.property("fileAccess").toMap() == before,
          "a new host has FileBrowser's reading from the start");
    host.refresh();
    check(fileBrowser().accessReads == 2 && host.accessChanges == 0,
          "refresh() reads the access state only when FileBrowser says it may have changed");
    fileBrowser().accessRefresh = true;
    host.refresh();
    check(!fileBrowser().accessRefresh && fileBrowser().accessReads == 3, "refresh() takes the flag and reads once");
    check(host.accessChanges == 0, "an unchanged reading emits nothing");
    fileBrowser().accessState =
        QStringLiteral(R"({"declared":true,"granted":false,"route":"settings","apiLevel":36,"rootsGeneration":2})");
    fileBrowser().accessRefresh = true;
    host.refresh();
    check(fileBrowser().accessReads == 4 && host.accessChanges == 1
              && host.fileAccess() == access_reading(true, false, "settings", 36, 2),
          "a new reading is published with one fileAccessChanged()");

    fileBrowser().accessState =
        QStringLiteral(R"({"declared":true,"granted":true,"route":"settings","apiLevel":36,"rootsGeneration":2})");
    host.refreshFileAccess();
    const QVariantMap granted = access_reading(true, true, "settings", 36, 2);
    check(fileBrowser().accessReads == 5 && host.accessChanges == 2 && host.fileAccess() == granted,
          "refreshFileAccess() reads at once");
    host.refreshFileAccess();
    check(host.accessChanges == 2, "and emits nothing when it is unchanged");

    for (const char* junk :
         {"", "{", "[]", R"({"declared":"true","granted":true,"route":"settings","apiLevel":36,"rootsGeneration":2})",
          R"({"declared":true,"route":"settings","apiLevel":36,"rootsGeneration":2})",
          R"({"declared":true,"granted":true,"route":"everything","apiLevel":36,"rootsGeneration":2})",
          R"({"declared":true,"granted":true,"route":"settings","apiLevel":"36","rootsGeneration":2})",
          R"({"declared":true,"granted":true,"route":"settings","apiLevel":-1,"rootsGeneration":2})",
          R"({"declared":true,"granted":true,"route":"settings","apiLevel":36})",
          R"({"declared":true,"granted":true,"route":"settings","apiLevel":36,"rootsGeneration":2.5})"}) {
        fileBrowser().accessState = QLatin1String(junk);
        host.refreshFileAccess();
    }
    check(host.accessChanges == 2 && host.fileAccess() == granted, "a malformed access state keeps the last reading");

    fileBrowser().accessState =
        QStringLiteral(R"({"declared":true,"granted":false,"route":"permission","apiLevel":29,"rootsGeneration":0})");
    host.refreshFileAccess();
    check(host.accessChanges == 3 && host.fileAccess() == access_reading(true, false, "permission", 29, 0),
          "an Android 10 reading is read as it is");
}

/*
 * #830: FileBrowser is the process's, while request ids are each host's and start again in a new one. A host that goes
 * cancels its live requests in FileBrowser and closes its open sessions there; the next host discards what is left
 * waiting, so an old host's record never answers the new host's request with the same id.
 */
static void
check_file_browser_host_end() {
    fileBrowser() = PlatformFileBrowser();
    qint64 oldRoots = 0;
    qint64 oldAccess = 0;
    qint64 oldListing = 0;
    {
        FileHost old;
        const qint64 s = old.openFileBrowserSession();
        old.closeFileBrowserSession(old.openFileBrowserSession());
        oldRoots = old.requestFileRoots(s);
        oldAccess = old.requestFileAccess(s);
        oldListing = old.requestFolderListing(s, QStringLiteral("inbox"), 4, QString(), csv_filter(false));
        fileBrowser().calls.clear();
        fileBrowser().records = QStringList{roots_record(oldRoots)}; // answered, never polled
    }
    check(fileBrowser().calls
              == QStringList{QStringLiteral("cancel %1").arg(oldRoots), QStringLiteral("cancel %1").arg(oldAccess),
                             QStringLiteral("cancel %1").arg(oldListing), QStringLiteral("close %1").arg(oldRoots - 2)},
          "a host that goes cancels each live request in FileBrowser and closes its open sessions there");
    // What FileBrowser writes for those cancels.
    fileBrowser().records << status_record(oldListing, "cancelled") << access_record(oldAccess, "cancelled");

    FileHost fresh;
    check(fileBrowser().records.isEmpty(), "a new host discards the records a host before it left");
    const qint64 s = fresh.openFileBrowserSession();
    fresh.closeFileBrowserSession(fresh.openFileBrowserSession());
    const qint64 roots = fresh.requestFileRoots(s);
    const qint64 access = fresh.requestFileAccess(s);
    check(roots == oldRoots && access == oldAccess, "the new host's ids repeat the old host's");
    fresh.refresh();
    QCoreApplication::processEvents();
    check(fresh.answers.isEmpty(), "no record of the old host answers the new host's requests");
    fileBrowser().records = QStringList{roots_record(roots), access_record(access, "noRoute")};
    fresh.refresh();
    check(fresh.lines() == QStringList{answer_line("roots", roots, "ok"), answer_line("access", access, "noRoute")},
          "the new host's own records answer them");
}

/*
 * #830: a picked file's reference is FileListing's percent-encoded file URI, and the import, restore and replay paths
 * turn it back into the exact path, decoded once (a name that itself holds "%20" keeps it).
 */
static void
check_file_reference_round_trip() {
    check(dsd_qt::local_document_path(listed_reference()) == QStringLiteral("/storage/emulated/0/Download/a b#1%.csv"),
          "a listed reference names the exact file");
    check(dsd_qt::local_document_path(QStringLiteral("file:///storage/emulated/0/Download/map%2520v2.csv"))
              == QStringLiteral("/storage/emulated/0/Download/map%20v2.csv"),
          "a name that looks percent-encoded is decoded once only");
}

int
main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace dsd_android;
    check_engine_busy();
    check_location_record();
    check_location_stream();
    check_roaming_reads();
    check_start_status_mapping();
    check_start_expectation();
    check_roam_attempt_retirement();
    check_busy_superseded_start();
    check_roam_foreground_fence();
    check_cancel_outranks_native_failure();
    check_stop_for_switch();
    check_document_pick_record();
    check_document_requests();
    check_document_reentrant_drain();
    check_incoming_document_poll();
    check_incoming_document_take_prefers_newer();
    check_document_request_pending();
    check_import_dispatch();
    check_probe_dispatch();
    check_probe_record();
    check_save_transport_dispatch();
    check_stop_publishes_stopping();
    check_session_state_known_after_first_poll();
    check_receiver_health();
    check_claim_error_scope();
    check_attachment_serial();
    check_claim_error_names_device_as_written();
    check_claim_error_connection();
    check_receiver_take_failures();
    check_request_record();
    check_undelivered_start_after_network_failure();
    check_refused_start();
    check_attempt_identity();
    check_dismissed_undelivered_start_winds_down();
    check_refused_start_leaves_the_run_on_screen();
    check_accepted_start_supersedes_the_one_on_its_way();
    check_superseded_attempt_never_drives_the_phase();
    check_retired_attempt_records_are_ignored();
    check_superseded_attempt_that_ran_keeps_the_screen();
    check_unreadable_record_keeps_the_session();
    check_recording_roots();
    check_recording_playback();
    check_playlist_arrays();
    check_playlist_record();
    check_playlist_terminal_record();
    check_playlist_recheck();
    check_playlist_commands();
    check_playlist_replacement();
    check_recording_transfers();
    check_download_discards();
    check_recording_share();
    check_capture_transfers();
    check_capture_share();
    check_queued_share_holds_its_recording();
    check_sign_in_fill_reaches_the_live_host();
    check_saved_password_answers_reach_the_live_host();
    check_file_browser_requests();
    check_file_browser_retirement();
    check_file_access_requests();
    check_file_access_state();
    check_file_browser_host_end();
    check_file_reference_round_trip();
    check_access_answer_survives_request_changes();
    DecoderHostAndroid host;
    /* Settings shows the Screen rows only where the host applies them (#574). */
    check(host.screenPolicySupported(), "the Android host applies the screen policy");
    check(host.property("screenPolicySupported").toBool(), "QML reads the screen policy support");
    retained_record() = {{"sessionId", 40}, {"state", "IDLE"}};
    host.refresh();
    for (const int session : {41, 42}) {
        retained_record() = {{"sessionId", session}, {"state", "RUNNING"}, {"reason", kRunPending}};
        running = true;
        host.refresh();
        check(host.sessionState() == dsd_qt::DecoderHost::Running, "new session reaches Running");
        retained_record() = {{"sessionId", session}, {"state", "IDLE"},
                             {"reason", kRunFailed}, {"lastError", "Radio open failed"},
                             {"inputFailure", 1},    {"inputError", 111}};
        running = false;
        host.refresh();
        check(host.inputFailureKind() == 1 && host.inputFailureCode() == 111,
              "structured network error survives terminal lifecycle record");
        check(host.sessionState() == dsd_qt::DecoderHost::Failed && !host.failureText().isEmpty(),
              "new session failure remains visible");
        host.stop();
        check(host.sessionState() == dsd_qt::DecoderHost::Idle && host.failureText().isEmpty(),
              "failure acknowledgement clears phase and text");
        for (int poll = 0; poll < 4; ++poll) {
            host.refresh();
            check(host.sessionState() == dsd_qt::DecoderHost::Idle && host.failureText().isEmpty(),
                  "acknowledged failure stays absent across retained polls");
        }
    }
    check(serviceStops == 0, "inactive failed sessions are acknowledged locally");
    return failures ? 1 : 0;
}
