// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "decoder_host_desktop.h"

#include <QList>
#include <QPointer>
#include <QString>
#include <QStringEncoder>
#include <QThread>
#include <Qt>
#include <stddef.h>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics_log.h"
#include "quit_coordinator.h"

namespace dsd_gui {

/* One session and the thread it runs on. */
class SessionThread : public QThread {
  public:
    explicit SessionThread(std::vector<std::string> args) : m_args(std::move(args)) {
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
        m_session.execute(std::move(m_args));
    }

  private:
    EngineRun m_session;
    std::vector<std::string> m_args;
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
    if (m_session) {
        m_session->session().requestStop(false);
        m_session->wait();
    }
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
DecoderHostDesktop::start(const QStringList& argv) {
    const QPointer<DecoderHostDesktop> self(this);
    refresh(); // a session that has just ended makes room
    if (self == nullptr) {
        return false; // deleted by what heard of that end
    }
    if (m_closing || m_session) {
        return false;
    }
    std::vector<std::string> args(static_cast<size_t>(argv.size()));
    for (size_t i = 0; i < args.size(); i++) {
        put_utf8(argv.at(static_cast<qsizetype>(i)), args[i]);
    }
    m_session = std::make_unique<SessionThread>(std::move(args));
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
        (void)publish(Failed, run);
        return false;
    }
    (void)publish(Starting, RunStatus()); // last: what hears it may do anything, to this object too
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
    if (m_state == Failed) {
        (void)publish(Idle, RunStatus());
    }
}

void
DecoderHostDesktop::refresh() {
    if (!m_session) {
        return;
    }
    if (m_telling) {
        // Asked by what hears of a state: the next one waits until all have heard of this.
        QMetaObject::invokeMethod(this, &DecoderHostDesktop::refresh, Qt::QueuedConnection);
        return;
    }
    RunStatus run = m_session->session().status();
    if (m_state == Starting && run.ran) {
        // Told even when it is over by now: the UI hears each step of a session.
        if (!publish(Running, RunStatus())) {
            return; // what heard it changed the session, or this object
        }
        run = m_session->session().status();
    }
    if (run.phase == RunPhase::Ended) {
        settle();
    } else if (run.stopRequested) {
        (void)publish(Stopping, run);
    } else {
        (void)publish(run.phase == RunPhase::Running ? Running : Starting, run);
    }
}

/* The session is over: its thread, which has nothing left to do but free what the session held, is joined, and only then
   does the UI hear of the end, so a start it makes at once finds the way free. */
void
DecoderHostDesktop::settle() {
    m_session->wait();
    const RunStatus run = m_session->session().status();
    m_session.reset();
    (void)publish(run.end == RunEnd::Failed ? Failed : Idle, run);
}

/* Take on @p state and @p run, then tell. A slot may start or stop a session, or delete this object, so everything is in
   place before the first signal. A change made by one tells all that is still untold, and the rest of these signals are
   void. Whether this change is still the last one, and the object there. */
bool
DecoderHostDesktop::publish(SessionState state, const RunStatus& run) {
    const bool resultChanged = m_result.end != run.end || m_result.failure.kind != run.failure.kind
                               || m_result.failure.native_code != run.failure.native_code
                               || m_result.error != run.error;
    m_result = run;
    m_state = state;
    if (!resultChanged && m_told == state && m_toldText == state) {
        return true;
    }
    const quint64 change = ++m_change;
    const QPointer<DecoderHostDesktop> self(this);
    m_telling = true;
    if (resultChanged) {
        Q_EMIT runResultChanged();
    }
    const auto isLast = [&self, change] { return self != nullptr && self->m_change == change; };
    if (isLast() && m_toldText != state) {
        m_toldText = state;
        Q_EMIT statusTextChanged();
    }
    if (isLast() && m_told != state) {
        const bool runningIsNews = (m_told == Running) != (state == Running);
        m_told = state;
        if (runningIsNews) {
            Q_EMIT runningChanged(); // the base host passes it on as sessionStateChanged(): each change is heard once
        } else {
            Q_EMIT sessionStateChanged();
        }
    }
    if (isLast()) {
        m_telling = false;
        return true;
    }
    return false; // the later change ends the telling, unless the object is gone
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
