// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "decoder_host_desktop.h"

#include <QByteArray>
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
    publish(Starting, RunStatus());
    m_session->start();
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
        publish(Idle, RunStatus());
    }
}

void
DecoderHostDesktop::refresh() {
    if (!m_session) {
        return;
    }
    if (m_state == Starting && m_session->session().status().ran) {
        // Told even when it is over by now: the UI hears each step of a session.
        publish(Running, RunStatus());
        if (!m_session) {
            return; // what heard it stopped the session, which has ended
        }
    }
    const RunStatus run = m_session->session().status();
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

void
DecoderHostDesktop::publish(SessionState state, const RunStatus& run) {
    const bool resultChanged = m_result.end != run.end || m_result.failure.kind != run.failure.kind
                               || m_result.failure.native_code != run.failure.native_code
                               || m_result.error != run.error;
    m_result = run;
    if (resultChanged) {
        Q_EMIT runResultChanged();
    }
    if (m_state == state) {
        return;
    }
    const bool wasActive = m_state == Starting || m_state == Running || m_state == Stopping;
    m_state = state;
    Q_EMIT statusTextChanged();
    if (wasActive != (state == Starting || state == Running || state == Stopping)) {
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

void
DecoderHostDesktop::refuseStarts() {
    m_closing = true;
}

} // namespace dsd_gui
