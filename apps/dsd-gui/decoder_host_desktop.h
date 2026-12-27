// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The decoder behind the desktop window: sessions that run inside this process, one at a time.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_DECODER_HOST_DESKTOP_H_
#define DSD_NEO_APPS_DSD_GUI_DECODER_HOST_DESKTOP_H_

#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>
#include <memory>

#include "decoder_host.h"
#include "engine_run.h"

namespace dsd_gui {

class SessionThread;

/**
 * Runs each session on a thread of its own and tells the UI how it stands. A session's thread is joined before the next
 * one starts and before the host goes, never left behind.
 *
 * Running means the session's input is open and it takes commands, so the UI needs no later signal
 * (signalsSessionInitialized() stays false).
 */
class DecoderHostDesktop : public dsd_qt::DecoderHost {
    Q_OBJECT

  public:
    explicit DecoderHostDesktop(QObject* parent = nullptr);
    /** Ends the session, if one runs, and waits for it. */
    ~DecoderHostDesktop() override;

    bool isRunning() const override;
    bool engineBusy() const override;
    SessionState sessionState() const override;
    QString statusText() const override;
    QString failureText() const override;
    int inputFailureKind() const override;
    int inputFailureCode() const override;
    int terminalReason() const override;

    /** Refused while a session has not ended yet, and once the app is closing. */
    bool start(const QStringList& argv) override;
    void stop() override;
    void dismissFailure() override;
    void refresh() override;
    bool quitApp() override;

    /** @brief What quitApp() asks; answers whether the app is closing. */
    void setQuitHandler(std::function<bool()> handler);

    /** @brief The app is closing: start nothing more. A session that runs is left to stop(). */
    void refuseStarts();

  private:
    void settle();
    void publish(SessionState state, const RunStatus& run);

    std::unique_ptr<SessionThread> m_session;
    std::function<bool()> m_quit;
    RunStatus m_result; // how the last session ended
    SessionState m_state = Idle;
    bool m_closing = false;
};

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_DECODER_HOST_DESKTOP_H_ */
