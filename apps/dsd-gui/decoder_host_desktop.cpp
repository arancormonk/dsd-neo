// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "decoder_host_desktop.h"

#include <QByteArray>
#include <QPointer>
#include <QThread>
#include <algorithm>
#include <dsd-neo/runtime/log.h>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics_log.h"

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

DecoderHostDesktop::DecoderHostDesktop(QObject* parent) : dsd_qt::DecoderHost(parent) {}

DecoderHostDesktop::~DecoderHostDesktop() {
    if (m_session) {
        m_session->session().requestStop(false);
        m_session->wait();
    }
}

bool
DecoderHostDesktop::isRunning() const {
    return m_session != nullptr;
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
    refresh(); // a session that has just ended makes room
    if (m_closing || m_session) {
        return false;
    }
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argv.size()));
    std::transform(argv.begin(), argv.end(), std::back_inserter(args),
                   [](const QString& arg) { return arg.toStdString(); });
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
    if (!m_session) {
        return;
    }
    // Its records are synced as they are written from here on, so a restart right after finds them (as on Android).
    dsd_qt::DiagnosticsLog::armStartupDiagnostics();
    m_session->session().requestStop(true);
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
   place before the first signal, and a change made by one makes the rest of these signals void: it sent its own. Whether
   this change is still the last one, and the object there. */
bool
DecoderHostDesktop::publish(SessionState state, const RunStatus& run) {
    const bool resultChanged = m_result.end != run.end || m_result.failure.kind != run.failure.kind
                               || m_result.failure.native_code != run.failure.native_code
                               || m_result.error != run.error;
    const bool stateChanged = m_state != state;
    if (!resultChanged && !stateChanged) {
        return true;
    }
    const auto active = [](SessionState s) { return s == Starting || s == Running || s == Stopping; };
    const bool activeChanged = active(m_state) != active(state);
    m_result = run;
    m_state = state;
    const quint64 change = ++m_change;
    const QPointer<DecoderHostDesktop> self(this);
    const auto isLast = [&self, change] { return self != nullptr && self->m_change == change; };
    if (resultChanged) {
        Q_EMIT runResultChanged();
    }
    if (!stateChanged) {
        return isLast();
    }
    if (isLast()) {
        Q_EMIT statusTextChanged();
    }
    if (isLast() && activeChanged) {
        Q_EMIT runningChanged(); // the base host passes it on as sessionStateChanged(), so the UI hears each change once
    } else if (isLast()) {
        Q_EMIT sessionStateChanged();
    }
    return isLast();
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

void
DecoderHostDesktop::refuseStarts() {
    m_closing = true;
}

} // namespace dsd_gui
