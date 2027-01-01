// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "decoder_host_desktop.h"

#include <QCoreApplication>
#include <QList>
#include <QPointer>
#include <QString>
#include <QStringEncoder>
#include <QThread>
#include <Qt>
#include <QtGlobal>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <stddef.h>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics_log.h"
#include "notice_folder.h"
#include "quit_coordinator.h"
#include "recording_sessions.h"

namespace dsd_gui {

/* One session and the thread it runs on. */
class SessionThread : public QThread {
  public:
    SessionThread(std::vector<std::string> args, RunSource source, dsd_qt::RecordingHold hold)
        : m_args(std::move(args)), m_source(std::move(source)), m_hold(std::move(hold)) {
        setObjectName(QStringLiteral("dsd-neo-engine"));
        // As much as the command line's decoder has on its main thread; macOS gives a thread half a megabyte.
        setStackSize(8U * 1024U * 1024U);
    }

    ~SessionThread() override { wipe_args(m_args); } // of a thread that never ran

    SessionThread(const SessionThread&) = delete;
    SessionThread& operator=(const SessionThread&) = delete;

    EngineRun&
    session() {
        return m_session;
    }

  protected:
    void
    run() override {
        m_session.execute(std::move(m_args), m_source);
    }

  private:
    EngineRun m_session;
    std::vector<std::string> m_args;
    const RunSource m_source;
    const dsd_qt::RecordingHold m_hold; // its recording folder, until the last upload is through and this object goes
};

/* @p text in @p out, written there and nowhere else: an option can be a radio key, and @p out is what is wiped. */
static void
put_utf8(const QString& text, std::string& out) {
    QStringEncoder encoder(QStringEncoder::Utf8);
    out.resize(static_cast<size_t>(encoder.requiredSpace(text.size())));
    const char* end = encoder.appendToBuffer(out.data(), text);
    out.resize(static_cast<size_t>(end - out.data()));
}

DecoderHostDesktop::DecoderHostDesktop(QObject* parent) : dsd_qt::DecoderHost(parent) {}

DecoderHostDesktop::~DecoderHostDesktop() {
    m_saveStop.store(true); // it stops at its next piece, and keeps nothing
    if (m_save) {
        m_save->wait();
    }
    if (m_session) {
        m_session->session().requestStop(false);
        m_session->wait();
    }
}

QString
DecoderHostDesktop::noticeDirectory() const {
    return notice_folder(QCoreApplication::applicationDirPath());
}

QStringList
DecoderHostDesktop::receiverKinds() const {
    QStringList kinds;
#ifdef USE_RTLSDR
    kinds.append(QStringLiteral("usb"));
#endif
#ifdef USE_AIRSPY
    kinds.append(QStringLiteral("airspy"));
#endif
#ifdef USE_RADIO
    kinds.append(QStringLiteral("rtltcp")); // needs no driver, only what turns a radio's samples into a signal
#endif
    return kinds;
}

bool
DecoderHostDesktop::beginRecordingTransfer(const QStringList& paths, const QStringList& names,
                                           const QList<dsd_file_identity_t>& expected, const QString& reference,
                                           bool zip, const RecordingSelectionToken& token, int policy,
                                           const QList<qint64>& fileIds) {
    (void)names;
    (void)fileIds;
    if (documentTransfersAborted() || zip || policy != TransferPolicyRecordings || paths.size() != 1
        || expected.size() != 1) {
        readySave();
        return false;
    }
    if (m_save) {
        m_save->wait(); // it has told its end, which is why this one may begin: only its return is left
    }
    // A cancel may have come already, from what heard that this began: the save then stops before it writes.
    m_save.reset(QThread::create([this, path = paths.first(), file = expected.first(), reference, token] {
        QStringList missing;
        const int result = saveRecordingToLocalDocument(path, file, reference, token, &m_saveStop, missing);
        QMetaObject::invokeMethod(
            this, [this, result, missing, size = file.size] { endSave(result, missing, size); }, Qt::QueuedConnection);
    }));
    m_save->setObjectName(QStringLiteral("dsd-neo-save"));
    m_save->start();
    if (!m_save->isRunning() && !m_save->isFinished()) {
        m_save.reset(); // no thread could be made: no end would ever come
        readySave();
        return false;
    }
    return true;
}

void
DecoderHostDesktop::endSave(int result, const QStringList& missing, qint64 size) {
    if (result == TransferDone) {
        publishRecordingTransferProgress(size, size); // it was whole before the cancel reached it
    } else if (result == TransferFailed && m_saveCancelled) {
        result = TransferCancelled;
    }
    readySave(); // first: what hears of the end may begin the next
    finishRecordingTransfer(result, missing);
}

/* The next save starts with no word to stop. */
void
DecoderHostDesktop::readySave() {
    m_saveCancelled = false;
    m_saveStop.store(false);
}

void
DecoderHostDesktop::cancelRecordingTransfer() {
    if (recordingTransferActive()) {
        m_saveCancelled = true;
        m_saveStop.store(true);
    }
}

void
DecoderHostDesktop::abortDocumentTransfers() {
    m_saveStop.store(true); // for good: none begins after the base has noted it
    dsd_qt::DecoderHost::abortDocumentTransfers();
}

bool
DecoderHostDesktop::isRunning() const {
    return m_state == Running; // it decodes; a session that starts or ends is engineBusy()
}

bool
DecoderHostDesktop::engineBusy() const {
    return m_session != nullptr;
}

dsd_qt::DecoderHost::SessionState
DecoderHostDesktop::sessionState() const {
    return m_state;
}

QString
DecoderHostDesktop::statusText() const {
    switch (m_state) {
        case Starting: return tr("Starting");
        case Running: return tr("Listening");
        case Stopping: return tr("Stopping");
        case Failed: return tr("Failed");
        case Idle: break;
    }
    return tr("Idle");
}

QString
DecoderHostDesktop::failureText() const {
    if (m_state != Failed) {
        return {};
    }
    return m_result.error.empty()
               ? tr("The decoder could not be started.")
               : tr("The decoder stopped with an error: %1.").arg(QString::fromUtf8(m_result.error.c_str()));
}

int
DecoderHostDesktop::inputFailureKind() const {
    return m_result.failure.kind;
}

int
DecoderHostDesktop::inputFailureCode() const {
    return m_result.failure.native_code;
}

int
DecoderHostDesktop::terminalReason() const {
    return static_cast<int>(m_result.end);
}

bool
DecoderHostDesktop::takesStart() {
    const QPointer<DecoderHostDesktop> self(this);
    refresh();                                          // a session that has just ended makes room
    return self != nullptr && !m_closing && !m_session; // it can be deleted by what heard of that end
}

bool
DecoderHostDesktop::start(const QStringList& argv) {
    std::vector<std::string> args(static_cast<size_t>(argv.size()));
    for (size_t i = 0; i < args.size(); i++) {
        put_utf8(argv.at(static_cast<qsizetype>(i)), args[i]);
    }
    // On the library that the programs share no config file has a part in a start but one that is started itself.
    RunSource source;
    source.kind = dsd_library::source() == DSD_APP_LISTS_LIBRARY ? DSD_START_LIBRARY : DSD_START_TYPED;
    return begin(std::move(args), source);
}

bool
DecoderHostDesktop::startConfig(const std::string& path, const std::string& profile) {
    // The front end alone is the window's: the sound goes where the file says.
    return begin({"--frontend", "none"}, {DSD_START_LISTED_CONFIG, path, profile});
}

bool
DecoderHostDesktop::begin(std::vector<std::string> args, const RunSource& source) {
    dsd_qt::RecordingHold hold = takeSessionHold(); // first: what hears of an end may start a session of its own
    if (!takesStart()) {
        wipe_args(args);
        return false;
    }
    m_session = std::make_unique<SessionThread>(std::move(args), source, std::move(hold));
    m_sessionNumber++;
    // Queued: it is handled here, on the UI's thread, once the session's own thread is done.
    connect(m_session.get(), &QThread::finished, this, &DecoderHostDesktop::refresh, Qt::QueuedConnection);
    m_session->start();
    if (!m_session->isRunning() && !m_session->isFinished()) {
        // No thread could be made, and Qt says so nowhere else: no end would ever come.
        m_session.reset();
        RunStatus run;
        run.phase = RunPhase::Ended;
        run.end = RunEnd::Failed;
        run.error = "the system has no thread for the decoder";
        publish(Failed, run);
        return false;
    }
    publish(Starting, RunStatus()); // last: what hears it may do anything, to this object too
    return true;
}

void
DecoderHostDesktop::stop() {
    endSession(true);
}

void
DecoderHostDesktop::stopAfterUploads() {
    endSession(false);
}

void
DecoderHostDesktop::endSession(bool abandonUploads) {
    if (!m_session) {
        dismissFailure(); // a Retry stops what failed first, and starts again from Idle
        return;
    }
    // Its records are synced as they are written from here on, so a restart right after finds them (as on Android).
    dsd_qt::DiagnosticsLog::armStartupDiagnostics();
    m_session->session().requestStop(abandonUploads);
    refresh();
}

void
DecoderHostDesktop::dismissFailure() {
    if (latest() == Failed) {
        publish(Idle, RunStatus());
    }
}

void
DecoderHostDesktop::refresh() {
    if (!m_session) {
        return;
    }
    const RunStatus run = m_session->session().status();
    if (latest() == Starting && run.ran && (run.phase == RunPhase::Ended || run.stopRequested)) {
        // Told even when it is over by now: the UI hears each step of a session.
        const QPointer<DecoderHostDesktop> self(this);
        const quint64 session = m_sessionNumber;
        publish(Running, RunStatus());
        if (self == nullptr || !m_session || m_sessionNumber != session) {
            return; // what heard it deleted this object, or has seen to the end, and may have started another
        }
    }
    if (run.phase == RunPhase::Ended) {
        settle();
    } else if (run.stopRequested) {
        publish(Stopping, run);
    } else {
        publish(run.phase == RunPhase::Running ? Running : Starting, run);
    }
}

/* The session is over: its thread, which has nothing left to do but free what the session held, is joined, and only then
   does the UI hear of the end, so a start it makes at once finds the way free. */
void
DecoderHostDesktop::settle() {
    m_session->wait();
    const RunStatus run = m_session->session().status();
    m_session.reset();
    publish(run.end == RunEnd::Failed ? Failed : Idle, run);
}

/* The state the UI ends up with once it has heard of every change. */
dsd_qt::DecoderHost::SessionState
DecoderHostDesktop::latest() const {
    return m_changes.empty() ? m_state : m_changes.back().state;
}

static bool
same_result(const RunStatus& a, const RunStatus& b) {
    return a.end == b.end && a.failure.kind == b.failure.kind && a.failure.native_code == b.failure.native_code
           && a.error == b.error;
}

/* Tell of @p state and @p run after the changes before them. A slot may start or stop a session: what comes of that waits
   until all have heard of this. It may delete this object too, so nothing of it is read after a signal without asking. */
void
DecoderHostDesktop::publish(SessionState state, const RunStatus& run) {
    if (latest() == state && same_result(m_changes.empty() ? m_result : m_changes.back().run, run)) {
        return;
    }
    m_changes.push_back({state, run});
    if (m_telling) {
        return;
    }
    m_telling = true;
    const QPointer<DecoderHostDesktop> self(this);
    while (self != nullptr && !m_changes.empty()) {
        apply(Change(m_changes.front()));
        if (self != nullptr) {
            m_changes.erase(m_changes.begin());
        }
    }
    if (self != nullptr) {
        m_telling = false;
    }
}

void
DecoderHostDesktop::apply(const Change& change) {
    const bool resultChanged = !same_result(m_result, change.run);
    const bool stateChanged = m_state != change.state;
    const bool runningChanges = (m_state == Running) != (change.state == Running);
    m_result = change.run;
    m_state = change.state;
    const QPointer<DecoderHostDesktop> self(this);
    if (resultChanged) {
        Q_EMIT runResultChanged();
    }
    if (self == nullptr || !stateChanged) {
        return;
    }
    Q_EMIT statusTextChanged();
    if (self == nullptr) {
        return;
    }
    if (runningChanges) {
        Q_EMIT runningChanged(); // the base host passes it on as sessionStateChanged(), so the UI hears each change once
    } else {
        Q_EMIT sessionStateChanged();
    }
}

bool
DecoderHostDesktop::quitApp() {
    return m_quit != nullptr && m_quit->request();
}

bool
DecoderHostDesktop::closingSlowly() const {
    return m_quit != nullptr && m_quit->taking() == QuitCoordinator::Taking::TooLong;
}

void
DecoderHostDesktop::keepClosing() {
    if (m_quit != nullptr) {
        m_quit->keepWaiting();
    }
}

void
DecoderHostDesktop::closeNow() {
    if (m_quit != nullptr) {
        m_quit->quitNow();
    }
}

void
DecoderHostDesktop::setQuitCoordinator(QuitCoordinator* quit) {
    m_quit = quit;
    if (quit != nullptr) {
        connect(quit, &QuitCoordinator::takingChanged, this, &DecoderHost::closingSlowlyChanged);
    }
}

bool
DecoderHostDesktop::waitForEnd(int ms) {
    if (m_session && !m_session->wait(static_cast<unsigned long>(ms))) {
        return false;
    }
    refresh();
    return true;
}

RunStatus
DecoderHostDesktop::runForTest() const {
    return m_session ? m_session->session().status() : m_result;
}

void
DecoderHostDesktop::refuseStarts() {
    m_closing = true;
}

} // namespace dsd_gui
