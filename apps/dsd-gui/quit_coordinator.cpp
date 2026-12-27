// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "quit_coordinator.h"

#include <utility>

namespace dsd_gui {

QuitCoordinator::QuitCoordinator(QuitSteps steps, int slowMs, QObject* parent)
    : QObject(parent), m_steps(std::move(steps)) {
    m_poll.setInterval(kPollMs);
    m_slow.setInterval(slowMs);
    m_slow.setSingleShot(true);
    connect(&m_poll, &QTimer::timeout, this, &QuitCoordinator::look);
    connect(&m_slow, &QTimer::timeout, this, [this] { setTaking(Taking::TooLong); });
}

bool
QuitCoordinator::request() {
    if (m_taking != Taking::NotAsked) {
        return true;
    }
    setTaking(Taking::AMoment);
    m_steps.refuseStarts();
    m_steps.stopSession();
    m_poll.start();
    m_slow.start();
    return true;
}

void
QuitCoordinator::requestOrQuitNow() {
    if (m_taking == Taking::NotAsked) {
        (void)request();
    } else {
        quitNow();
    }
}

void
QuitCoordinator::endOfDesktopSession() {
    (void)request();
    if (!m_left && m_steps.waitForEnd(kSessionEndMs)) {
        look();
    }
}

/* Each step waits for the one before: the session's last calls reach the UI's models only once it has ended. */
void
QuitCoordinator::look() {
    if (m_left || m_steps.sessionRuns()) {
        return;
    }
    if (!m_settled) {
        m_settled = true;
        m_steps.settle();
    }
    if (!m_steps.filesBusy()) {
        leave();
    }
}

void
QuitCoordinator::keepWaiting() {
    if (m_taking == Taking::TooLong && !m_left) {
        setTaking(Taking::AMoment);
        m_slow.start();
    }
}

void
QuitCoordinator::quitNow() {
    if (m_taking == Taking::NotAsked || m_left) {
        return;
    }
    if (!m_settled) {
        m_settled = true;
        m_steps.settle(); // what the UI has so far
    }
    leave();
}

void
QuitCoordinator::leave() {
    m_left = true;
    m_poll.stop();
    m_slow.stop();
    m_steps.quit();
}

void
QuitCoordinator::setTaking(Taking taking) {
    if (m_taking != taking) {
        m_taking = taking;
        Q_EMIT takingChanged();
    }
}

} // namespace dsd_gui
