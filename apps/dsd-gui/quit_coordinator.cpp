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
QuitCoordinator::request(bool byUser) {
    if (m_taking != Taking::NotAsked) {
        return true;
    }
    setTaking(Taking::AMoment);
    m_steps.refuseStarts();
    m_steps.stopSession(byUser);
    if (!byUser) {
        m_steps
            .settle(); // whoever ends the app may not wait for the uploads: what the UI has is saved now, the rest later
    }
    m_poll.start();
    m_slow.start();
    return true;
}

void
QuitCoordinator::requestOrQuitNow(bool byUser) {
    if (m_taking == Taking::NotAsked) {
        (void)request(byUser);
    } else {
        quitNow();
    }
}

void
QuitCoordinator::saveNow() {
    m_steps.settle();
    m_steps.waitForSaves(kSessionSaveMs);
}

void
QuitCoordinator::endOfDesktopSession() {
    if (m_left) {
        return;
    }
    (void)request(false);
    const bool ended = m_steps.waitForEnd(kSessionEndMs);
    if (!m_settled) {
        m_settled = ended; // still sending uploads, it may have finished its last call by now
        m_steps.settle();
    }
    m_steps.waitForSaves(kSessionSaveMs);
    // The app is on its way out already: it is not asked again.
    m_left = true;
    m_poll.stop();
    m_slow.stop();
}

/* Each step waits for the one before: the session's last calls reach the UI's models only once it has ended. A step can
   lead to quitNow(), which settles and leaves; what is left to do here then does nothing. */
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
    m_left = true;
    m_poll.stop();
    m_slow.stop();
    m_steps.endWithin(kNowMs); // before anything that can wait
    if (!m_settled) {
        m_settled = true;
        m_steps.settle(); // what the UI has so far
    }
    m_steps.waitForSaves(kSessionSaveMs);
    m_steps.endNow();
}

void
QuitCoordinator::leave() {
    if (m_left) {
        return;
    }
    m_left = true;
    m_poll.stop();
    m_slow.stop();
    m_steps.quit();
}

void
QuitCoordinator::setTaking(Taking now) {
    if (m_taking != now) {
        m_taking = now;
        Q_EMIT takingChanged();
    }
}

} // namespace dsd_gui
