// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
#include <QByteArray>
#include <QChar>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThreadPool> // IWYU pragma: keep -- the constructor makes, and on a throw destroys, the transfer worker.
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>
#include <stdint.h>
#include <utility>
#include "decoder_host.h"
#include "decoder_host_android.h"
#include "diagnostics_log.h"
#include "local_device_state.h"
#include "location_record.h"
#include "run_status.h"
#include "session_state_map.h"
#include "start_status.h"

namespace dsd_android {
namespace {
QString
phase_text(SessionPhase phase) {
    switch (phase) {
        case kSessionStarting: return QStringLiteral("Starting…");
        case kSessionRunning: return QStringLiteral("Decoding");
        case kSessionStopping: return QStringLiteral("Stopping…");
        case kSessionFailed: return QStringLiteral("Start failed");
        default: return QStringLiteral("Idle");
    }
}

/**
 * A new start attempt's id (#782): increasing for the life of the process, which DecoderService's record of retired
 * attempts shares, so a host recreated with the Activity never reuses an id. Qt thread only.
 */
uint64_t
next_attempt_id() {
    static uint64_t last = 0;
    return ++last;
}

/** receiverHealth()'s source for a record's ReceiverSource. */
QString
receiver_source_name(int source) {
    switch (source) {
        case kReceiverRtl: return QStringLiteral("usb");
        case kReceiverAirspy: return QStringLiteral("airspy");
        default: return QString();
    }
}

} // namespace

DecoderHostAndroid::~DecoderHostAndroid() {
    endFileBrowser();
    closeRecordingWork();
}

bool
DecoderHostAndroid::isRunning() const {
    return m_running;
}

QString
DecoderHostAndroid::statusText() const {
    return m_status;
}

dsd_qt::DecoderHost::SessionState
DecoderHostAndroid::sessionState() const {
    return static_cast<SessionState>(m_published_phase);
}

QString
DecoderHostAndroid::failureText() const {
    return m_failure;
}

bool
DecoderHostAndroid::localDeviceReady() const {
    return m_usb.ready;
}

bool
DecoderHostAndroid::deviceErrorApplies() const {
    if (m_device_error == 0 || !m_usb.ready || m_usb.source != m_device_error_source) {
        return false;
    }
    // #782: the connection the session took. A blank or shared serial cannot tell two dongles apart, and a
    // replacement connection to the same dongle is a fresh one: the error is shown only while that connection is
    // the ready one.
    if (m_device_error_connection != 0) {
        return m_usb.connection == m_device_error_connection && m_usb.device == m_device_error_device
               && m_usb.epoch == m_device_error_epoch;
    }
    return m_usb.serial == m_device_error_serial;
}

QString
DecoderHostAndroid::localDeviceStatus() const {
    // WP-D5: only a native claim error may suggest another app owns the device.
    if (m_usb.failureKind == NoDeviceFailure && deviceErrorApplies()) {
        if (m_device_error == -6) {
            return tr("Android could not claim %1. It may be held by another SDR app, or the OTG port may be "
                      "under-powered — try a powered hub.")
                .arg(m_usb.name);
        }
        return tr("Android could not open or claim %1 (code %2).").arg(m_usb.name, QString::number(m_device_error));
    }
    return m_usb.text;
}

int
DecoderHostAndroid::localDeviceFailureKind() const {
    // libusb's BUSY value survives librtlsdr's claim failure; other native codes
    // remain in the terminal result for diagnostics without guessing a cause.
    if (m_usb.failureKind != NoDeviceFailure || !m_usb.ready) {
        return m_usb.failureKind;
    }
    if (!deviceErrorApplies()) {
        return NoDeviceFailure;
    }
    return m_device_error == -6 ? DeviceBusy : DeviceOpenFailed;
}

void
DecoderHostAndroid::setStatus(const QString& text) {
    if (m_status == text) {
        return;
    }
    m_status = text;
    Q_EMIT statusTextChanged();
}

void
DecoderHostAndroid::setSessionPhase(SessionPhase phase, const QString& reason) {
    QString failure = reason;
    if (phase == kSessionFailed) {
        /* A reason the host produced itself wins: the service never saw that attempt,
         * so its own record would be stale. */
        failure = reason.isEmpty() ? m_failure : reason;
        if (failure.isEmpty()) {
            failure = serviceFailureText();
        }
        if (failure.isEmpty()) {
            failure = QStringLiteral("The decoder could not be started. Check the input settings.");
        }
    }

    // #786: a switch's stop ends with the Stopping it began.
    if (phase != kSessionStopping) {
        m_switch_stop = false;
    }
    if (phase == m_published_phase && failure == m_failure) {
        return;
    }
    m_published_phase = phase;
    m_failure = std::move(failure);
    Q_EMIT sessionStateChanged();
}

bool
DecoderHostAndroid::recordOfOtherAttempt(const QJsonObject& status) const {
    // Records before #782 name no attempt; a host that has started none (a recreated Activity, a dismissed attempt)
    // follows whatever the service runs.
    if (m_attempt == 0 || !status.contains(QStringLiteral("attemptId"))) {
        return false;
    }
    return static_cast<uint64_t>(status.value(QStringLiteral("attemptId")).toInteger()) != m_attempt;
}

void
DecoderHostAndroid::foldRunResult(const QJsonObject& status, uint64_t session, RunReason reason) {
    const int input_failure = status.value(QStringLiteral("inputFailure")).toInt();
    const int input_error = status.value(QStringLiteral("inputError")).toInt();
    // A record that could not be read says nothing about the last session's receiver.
    if (!status.isEmpty()) {
        m_health_session = session;
        m_end_cause = status.value(QStringLiteral("endCause")).toInt();
        m_receiver_source = status.value(QStringLiteral("receiverSource")).toInt();
        // An ending a previous host (an Activity since recreated) acknowledged stays acknowledged here.
        m_health_cleared_session =
            qMax(m_health_cleared_session,
                 static_cast<uint64_t>(status.value(QStringLiteral("endingAcknowledged")).toInteger()));
    }
    const bool health_changed = updateReceiverHealth();
    if (m_input_failure != input_failure || m_input_error != input_error || m_terminal_reason != reason
        || health_changed) {
        m_input_failure = input_failure;
        m_input_error = input_error;
        m_terminal_reason = reason;
        Q_EMIT runResultChanged();
    }
}

void
DecoderHostAndroid::adoptFirstRecord(const QByteArray& service_state, uint64_t session) {
    m_initialized_session = session;
    if (service_state == "IDLE") {
        m_adopted_idle_session = session;
    }
}

void
DecoderHostAndroid::foldAttemptOutcome(const QJsonObject& status) {
    const auto record_attempt = static_cast<uint64_t>(status.value(QStringLiteral("attemptId")).toInteger());
    if (m_attempt == 0 || record_attempt != m_attempt) {
        return;
    }
    // The service's own failure of the attempt on screen, before its configure (#782). Older records never set one.
    const AttemptFailureKind service_kind =
        attempt_failure_from_wire(status.value(QStringLiteral("failureKind")).toString().toUtf8().constData());
    if (!m_attempt_failed && service_kind != kAttemptNone) {
        setAttemptFailure(service_kind, status.value(QStringLiteral("lastError")).toString());
    }
    // #786: a user stop superseded the attempt on screen, which ends unrun and is no failure. Set before the phase is
    // published, so the Idle it goes back to already reads as superseded. A failure's handler can dismiss the attempt.
    if (m_attempt == record_attempt && status.value(QStringLiteral("superseded")).toBool()) {
        setStartSuperseded(true);
    }
}

SessionPhase
DecoderHostAndroid::foldPhase(const QJsonObject& status, const QByteArray& service_state, bool running,
                              uint64_t session, RunReason reason, uint64_t now_ms) {
    SessionPhase phase = status.isEmpty() ? m_phase.update(service_state.constData(), running, now_ms)
                                          : m_phase.update(service_state.constData(), running, session, reason, now_ms);
    if (noteStartExpiry(service_state, now_ms)) {
        phase = m_phase.phase();
    }
    foldAttemptOutcome(status);
    // #647: the receiver ended this session; it is winding down, whatever the service still says.
    const int end_cause = status.value(QStringLiteral("endCause")).toInt();
    if (!status.isEmpty() && (end_cause == kEndDetached || end_cause == kEndReceiverFailed)
        && status.value(QStringLiteral("receiverSource")).toInt() != kReceiverNone
        && m_phase.note_receiver_end(session)) {
        phase = m_phase.phase();
    }
    return phase;
}

void
DecoderHostAndroid::foldDeviceError(const QJsonObject& status, uint64_t session, bool adopted_idle) {
    m_device_error_session = session;
    const int device_error =
        adopted_idle || session == m_retried_device_session ? 0 : status.value(QStringLiteral("deviceError")).toInt();
    bool device_changed = m_device_error != device_error;
    m_device_error = device_error;
    if (device_error != 0 && (device_changed || m_device_error_owner != session)) {
        // B11: the error belongs to the session's receiver, which is the connection ready while it ran.
        const QString source = receiver_source_name(status.value(QStringLiteral("receiverSource")).toInt());
        m_device_error_owner = session;
        m_device_error_source = source.isEmpty() ? m_usb.source : source;
        m_device_error_serial = m_usb.source == m_device_error_source ? m_usb.serial : QString();
        // #782: the connection the session took, from its own record; a result arriving after a replacement
        // connection keeps naming the old one.
        m_device_error_device = status.value(QStringLiteral("usbDevice")).toString();
        m_device_error_epoch = status.value(QStringLiteral("usbEpoch")).toInteger();
        m_device_error_connection = status.value(QStringLiteral("usbConnection")).toInteger();
        device_changed = true;
    }
    if (device_changed) {
        Q_EMIT localDeviceChanged();
    }
}

void
DecoderHostAndroid::applyLifecycleStatus(const QJsonObject& status, bool running) {
    const bool first_poll = !m_primed;
    if (running != m_running) {
        m_running = running;
        Q_EMIT runningChanged();
    }

    const uint64_t session = static_cast<uint64_t>(status.value(QStringLiteral("sessionId")).toInteger());
    /* A record that could not be read names no service state. With the engine running it is not IDLE: the engine's
     * run opens and closes the call recording journal (#708), and the recording store may rewrite a folder's journal
     * only once the session reads inactive. */
    const QString fallback = status.isEmpty() && running ? QStringLiteral("RUNNING") : QStringLiteral("IDLE");
    const QByteArray name = status.value(QStringLiteral("state")).toString(fallback).toUtf8();
    const uint64_t now_ms = readRealtimeMs();
    /* Gate r5 L1: a record of another attempt than the current one (one this host retired or superseded, or the
     * previous session's while the start waits) is none of the current attempt's start, run or end. It leaves the
     * phase, the run result, the receiver health and device error, and the published state as they are; only the
     * current start's grace goes on (SessionPhaseTracker::update_other_attempt()). */
    if (!first_poll && recordOfOtherAttempt(status)) {
        (void)m_phase.update_other_attempt(name.constData(), now_ms);
        (void)noteStartExpiry(name, now_ms);
        publishPhase(m_phase.phase(), m_failure);
        m_primed = true;
        return;
    }

    const auto reason = static_cast<RunReason>(status.value(QStringLiteral("reason")).toInt());
    foldRunResult(status, session, reason);
    if (first_poll) {
        adoptFirstRecord(name, session);
    }
    const SessionPhase phase = foldPhase(status, name, running, session, reason, now_ms);
    const bool adopted_idle = session != 0 && session == m_adopted_idle_session;
    foldDeviceError(status, session, adopted_idle);
    if (!first_poll && status.value(QStringLiteral("initialized")).toBool() && session > m_initialized_session) {
        m_initialized_session = session;
        Q_EMIT sessionInitialized();
    }
    publishPhase(phase, first_poll || adopted_idle ? QString() : status.value(QStringLiteral("lastError")).toString());
    if (m_phase.take_stop_expired()) {
        hostDiagnostic(QStringLiteral("Stop was not acknowledged by the decoder service within 2 s; showing the "
                                      "session as running again"));
    }

    // Attachment delivery can synchronously call start() through QML.
    m_primed = true;
    if (first_poll) {
        Q_EMIT sessionStateKnownChanged();
    }
}

bool
DecoderHostAndroid::noteStartExpiry(const QByteArray& service_state, uint64_t now_ms) {
    uint64_t waited_ms = 0;
    if (!m_phase.take_start_expired(&waited_ms)) {
        return false;
    }
    hostDiagnostic(QStringLiteral("Start was not delivered to the decoder service within %1 ms (service state %2)")
                       .arg(waited_ms)
                       .arg(QString::fromUtf8(service_state)));
    // The expiry was computed from the record read above; the retirement answers for now, under the lock the
    // service decides each start with. Only an attempt that can no longer run is reported as undelivered.
    if (platformRetireAttempts(m_attempt)) {
        hostDiagnostic(QStringLiteral("Start attempt %1 was taken by the decoder service after all").arg(m_attempt));
        m_phase.note_start_taken(now_ms);
    } else if (m_roam_attempt != 0 && m_roam_attempt == m_attempt && roamSuperseded(m_roam_expectation)) {
        /* #786: a roam's START a user stop or leaving the foreground superseded that the service turned away
         * unrecorded (it found the service busy): never "did not respond". The attempt is dropped as a won retirement
         * is, and the session on screen winds down to Idle with startSuperseded(). */
        hostDiagnostic(QStringLiteral("Start attempt %1 was superseded before the service took it").arg(m_attempt));
        m_roam_attempt = 0;
        m_attempt = 0;
        m_phase.note_attempt_retired(now_ms);
        setStartSuperseded(true);
    } else {
        setAttemptFailure(kAttemptUndelivered, QStringLiteral("The decoder service did not respond to the start"));
    }
    return true;
}

void
DecoderHostAndroid::publishPhase(SessionPhase phase, const QString& reason) {
    if (m_attempt_failed) {
        // The attempt's own failure outranks every record: they are older sessions', or say less.
        setSessionPhase(kSessionFailed, m_attempt_failure_text);
        setStatus(phase_text(kSessionFailed));
    } else {
        setSessionPhase(phase, reason);
        setStatus(phase_text(phase));
    }
}

bool
DecoderHostAndroid::updateReceiverHealth() {
    QVariantMap health = healthyReceiver();
    const bool acknowledged = m_health_session == 0 || m_health_session <= m_health_cleared_session;
    const QString state = m_end_cause == kEndDetached         ? QStringLiteral("lost")
                          : m_end_cause == kEndReceiverFailed ? QStringLiteral("failed")
                                                              : QString();
    // An ending with no local receiver (a detach during an rtl_tcp session) is no receiver's: nothing to name.
    if (!acknowledged && !state.isEmpty() && m_receiver_source != kReceiverNone) {
        health = {{QStringLiteral("state"), state},
                  {QStringLiteral("source"), receiver_source_name(m_receiver_source)},
                  {QStringLiteral("session"), static_cast<qlonglong>(m_health_session)}};
    }
    if (health == m_receiver_health) {
        return false;
    }
    m_receiver_health = health;
    return true;
}

void
DecoderHostAndroid::clearReceiverHealth(uint64_t session) {
    if (session > m_health_cleared_session) {
        m_health_cleared_session = session;
        platformAcknowledgeReceiverEnding(session);
    }
    if (updateReceiverHealth()) {
        Q_EMIT runResultChanged();
    }
}

void
DecoderHostAndroid::acknowledgeReceiverEnding() {
    // Like the WP-D5 claim error: while the ended session still winds down its notice stays (the Monitor's LOST).
    if (!sessionActive() && m_receiver_health.value(QStringLiteral("state")).toString() != QStringLiteral("ok")) {
        const uint64_t ended = m_health_session;
        // A stream failure ends its run Failed, and that failure is this same ending: it is retired with the notice,
        // as stop() acknowledges a failure, or Listen would show a second card for one session. The failure goes
        // first, so the notice never gives way to the failure's own text in between.
        if (m_phase.phase() == kSessionFailed) {
            const QJsonObject status = readLifecycleStatus();
            if (static_cast<uint64_t>(status.value(QStringLiteral("sessionId")).toInteger()) == ended) {
                (void)acknowledgeFailure(status);
            }
        }
        clearReceiverHealth(ended);
    }
}

bool
DecoderHostAndroid::acknowledgeFailure(const QJsonObject& status) {
    const auto name = status.value(QStringLiteral("state")).toString().toUtf8();
    const auto session = static_cast<uint64_t>(status.value(QStringLiteral("sessionId")).toInteger());
    if (status.isEmpty() || !m_phase.acknowledge_failure(session, name.constData())) {
        return false;
    }
    m_adopted_idle_session = session;
    setSessionPhase(kSessionIdle);
    setStatus(phase_text(kSessionIdle));
    return true;
}

void
DecoderHostAndroid::setAttemptFailure(int kind, const QString& text) {
    const bool changed = !m_attempt_failed || m_attempt_failure_kind != kind;
    m_attempt_failed = true;
    m_attempt_failure_kind = kind;
    m_attempt_failure_text = text.isEmpty() ? QStringLiteral("The decoder could not be started.") : text;
    if (changed) {
        Q_EMIT runResultChanged();
    }
    setSessionPhase(kSessionFailed, m_attempt_failure_text);
    setStatus(phase_text(kSessionFailed));
}

void
DecoderHostAndroid::dismissAttemptFailure() {
    (void)platformRetireAttempts(m_attempt);
    m_attempt = 0;
    const bool was_failed = m_attempt_failed;
    const int kind = m_attempt_failure_kind;
    m_attempt_failed = false;
    m_attempt_failure_kind = 0;
    m_attempt_failure_text.clear();
    if (was_failed) {
        Q_EMIT runResultChanged();
    }
    // The tracker went on following the service underneath. A failure of its own (the expired grace, the attempt's
    // failed record) goes with the attempt's, as stop() acknowledges any failure; otherwise its phase is published.
    if (m_phase.phase() == kSessionFailed) {
        const QJsonObject status = readLifecycleStatus();
        if (acknowledgeFailure(status)) {
            return;
        }
        // An undelivered start the service took after all is still being given up: the retirement cancels it. Not
        // the expiry's stale failure, nor "Starting…" for a session that never runs, until its terminal record.
        if (kind == kAttemptUndelivered && !status.isEmpty()
            && status.value(QStringLiteral("state")).toString() != QStringLiteral("IDLE")) {
            m_phase.note_attempt_retired(readRealtimeMs());
        }
    }
    setSessionPhase(m_phase.phase());
    setStatus(phase_text(m_phase.phase()));
}

void
DecoderHostAndroid::dismissFailure() {
    if (m_attempt_failed) {
        dismissAttemptFailure();
        return;
    }
    // A failure the service reported: the attempt behind it is over, and retiring it only makes sure.
    if (m_attempt != 0 && !sessionActive()) {
        (void)platformRetireAttempts(m_attempt);
    }
}

void
DecoderHostAndroid::stop() {
    stopSession(false);
}

void
DecoderHostAndroid::stopForSwitch() {
    stopSession(true);
}

void
DecoderHostAndroid::stopSession(bool forSwitch) {
    // The attempt's own failure is acknowledged like any failure: nothing of it runs that a stop could end.
    if (m_attempt_failed) {
        dismissAttemptFailure();
        return;
    }
    if (m_phase.phase() == kSessionFailed && acknowledgeFailure(readLifecycleStatus())) {
        return;
    }
    /* #718: answer the tap now. The service reports STOPPING only after it has handled the intent and a later poll
     * has read it, and until then the button would sit enabled and unchanged. The tracker holds Stopping over the
     * attempt's records until its terminal one, so a poll in between cannot flip it back. */
    if (m_phase.note_stop_requested(readRealtimeMs())) {
        m_switch_stop = forSwitch;
        setSessionPhase(m_phase.phase());
        setStatus(phase_text(m_phase.phase()));
    } else if (!forSwitch && switchStopping()) {
        /* #786: the user's Stop during a switch's stop (its uploads can take minutes): sent as the user's, so the
         * service drops what is left and counts it, and the roam sees the generation move and starts nothing. */
        m_switch_stop = false;
        Q_EMIT sessionStateChanged();
    }
    requestServiceStop(forSwitch);
}

bool
DecoderHostAndroid::refuseStart(uint64_t attempt, const QByteArray& service_state) {
    hostDiagnostic(QStringLiteral("Start attempt %1 refused: the decoder service is %2")
                       .arg(attempt)
                       .arg(QString::fromUtf8(service_state)));
    // A run on screen, starting or running, stays as it is: the refusal is this start's, not that run's failure.
    if (m_published_phase == kSessionStarting || m_published_phase == kSessionRunning) {
        return false;
    }
    m_attempt = attempt;
    clearAttemptFailure();
    setAttemptFailure(kAttemptPreviousStopping, QStringLiteral("A previous session is still stopping"));
    return false;
}

bool
DecoderHostAndroid::start(const QStringList& argv) {
    return startAttempt(argv, false, RoamExpectation());
}

bool
DecoderHostAndroid::startWithStopExpectation(const QStringList& argv, qint64 expectedStopGeneration,
                                             qint64 expectedForegroundEpoch) {
    return startAttempt(argv, true, RoamExpectation{expectedStopGeneration, expectedForegroundEpoch});
}

bool
DecoderHostAndroid::roamSuperseded(RoamExpectation expectation) {
    return platformUserStopGeneration() != expectation.stopGeneration
           || platformForegroundEpoch() != expectation.foregroundEpoch;
}

bool
DecoderHostAndroid::refuseUnexpectedStart(RoamExpectation expectation) {
    /* #786: an expectation of a value the host could not read. "No expectation" would start over a user stop, or
     * after the app left the foreground. */
    if (expectation.stopGeneration < 0 || expectation.foregroundEpoch < 0) {
        hostDiagnostic(QStringLiteral("Start refused: its stop generation or foreground epoch could not be read"));
        // A run on screen stays as it is, as for refuseStart(): the refusal is this start's.
        if (m_published_phase != kSessionStarting && m_published_phase != kSessionRunning) {
            clearAttemptFailure();
            setAttemptFailure(0, stopGenerationUnreadableText());
        }
        return true;
    }
    /* A user stop or leaving the foreground since the expectation was read wins at once (a read that failed counts as
     * one); the service checks again where it decides the start, for one that comes after this read. Superseded is no
     * failure: nothing is published but the flag. */
    if (roamSuperseded(expectation)) {
        hostDiagnostic(
            QStringLiteral("Start refused: a user stop or leaving the foreground came after its expectations (%1, %2)")
                .arg(expectation.stopGeneration)
                .arg(expectation.foregroundEpoch));
        setStartSuperseded(true);
        return true;
    }
    return false;
}

bool
DecoderHostAndroid::refuseHandover(uint64_t attempt, int status, bool roam, RoamExpectation expectation,
                                   const SessionPhaseTracker& before) {
    hostDiagnostic(
        QStringLiteral("Start attempt %1 was not handed to the decoder service (status %2)").arg(attempt).arg(status));
    /* #786: Android refuses a foreground service start from the background, so a roam's START asked for as the app
     * left the foreground is refused: it was superseded, as the service would have found it, and nothing failed. */
    if (roam && roamSuperseded(expectation)) {
        hostDiagnostic(QStringLiteral("Start attempt %1 was superseded as it was handed over").arg(attempt));
        m_phase = before;
        m_attempt = 0;
        publishPhase(m_phase.phase(), QString());
        setStartSuperseded(true);
        return false;
    }
    return failStart(startRefusalText(status));
}

bool
DecoderHostAndroid::startAttempt(const QStringList& argv, bool expects, RoamExpectation expectation) {
    setStartSuperseded(false);
    // Whatever this start comes to, an earlier roam's attempt is no longer the one retireRoamAttempt() may retire.
    m_roam_attempt = 0;
    if (!m_primed) {
        refresh();
    }
    if (expects && refuseUnexpectedStart(expectation)) {
        return false;
    }
    const uint64_t attempt = next_attempt_id();
    /* #782: before the service state is read, so no earlier attempt (one whose grace ran out, or one a host before
     * this one asked for) can be taken by the service once this one is asked for, whatever the read says. Only from a
     * settled screen: a start that reaches here while one is on its way (an entry point no guard covers) must not
     * cancel that one before the service state is read, as it can be refused for it below; accepted, it supersedes
     * that one then. */
    const bool settled = m_published_phase == kSessionIdle || m_published_phase == kSessionFailed;
    if (settled) {
        (void)platformRetireAttempts(attempt - 1);
    }
    /* Clears the previous attempt's reason; setSessionPhase publishes that. */
    const QJsonObject status = readLifecycleStatus();
    const auto last_session = static_cast<uint64_t>(status.value(QStringLiteral("sessionId")).toInteger());
    const QByteArray service_state = status.value(QStringLiteral("state")).toString(QStringLiteral("IDLE")).toUtf8();
    const SessionPhaseTracker before = m_phase;
    if (!m_phase.note_start_requested(last_session, service_state.constData(), readRealtimeMs())) {
        return refuseStart(attempt, service_state);
    }
    /* Accepted while one was on its way: the service reads IDLE, so that one's START is not delivered yet. This one
     * supersedes it, or it would run under a host that follows this one, and this one would be refused for it. */
    if (!settled) {
        (void)platformRetireAttempts(attempt - 1);
        /* Gate r5 L1: the service may have taken that one between the read and the retirement. One still STARTING is
         * cancelled once its configure returns, and this one's START is handled after it. One already RUNNING (or
         * past it) runs on, and this one's START would only be rejected as busy: it is refused here, and the run on
         * screen goes on as that attempt's, followed as before the request. */
        const QByteArray now_state =
            readLifecycleStatus().value(QStringLiteral("state")).toString(QStringLiteral("IDLE")).toUtf8();
        if (now_state == "RUNNING" || now_state == "STOPPING") {
            m_phase = before;
            return refuseStart(attempt, now_state);
        }
    }
    m_attempt = attempt;
    clearAttemptFailure();
    m_initialized_session = last_session;
    // The new session replaces the last one, and with it any receiver ending, seen yet or not.
    clearReceiverHealth(qMax(last_session, m_health_session));

    const RoamExpectation sent = expects ? expectation : RoamExpectation();
    const int handover = platformStartDecoder(argv, attempt, sent.stopGeneration, sent.foregroundEpoch);
    if (handover != kStartHandedOver) {
        return refuseHandover(attempt, handover, expects, expectation, before);
    }
    if (expects) {
        m_roam_attempt = attempt;
        m_roam_expectation = expectation;
    }

    setSessionPhase(m_phase.phase());
    setStatus(QStringLiteral("Starting…"));
    return true;
}

QString
DecoderHostAndroid::startRefusalText(int status) {
    switch (status) {
        case kStartNoContext: return QStringLiteral("No Android context");
        case kStartBadArguments: return QStringLiteral("Could not marshal arguments");
        case kStartNotAllowed:
            return tr("Android did not let DSD-neo start listening while it was in the background. Open DSD-neo and "
                      "try again.");
        case kStartIllegalState: return tr("Android would not let DSD-neo start listening just now. Try again.");
        case kStartSecurity:
            return tr("Android did not let DSD-neo start listening because a permission it needs is missing.");
        case kStartNoService: return tr("Android could not find the part of DSD-neo that listens.");
        case kStartUnexpected: return tr("Android could not start DSD-neo listening. Try again.");
        case kStartCallFailed: return tr("DSD-neo could not ask Android to start listening.");
        // A status this build does not know; the host diagnostic names it.
        default: return tr("Android did not let DSD-neo start listening. Try again.");
    }
}

void
DecoderHostAndroid::setStartSuperseded(bool superseded) {
    if (m_start_superseded != superseded) {
        m_start_superseded = superseded;
        Q_EMIT startSupersededChanged();
    }
}

bool
DecoderHostAndroid::retireRoamAttempt() {
    // Only a start with an expectation that was handed over can be on its way: a refused one never was, and any later
    // start retired it already.
    const uint64_t attempt = m_roam_attempt;
    if (attempt == 0) {
        return true;
    }
    if (platformRetireAttempts(attempt)) {
        return false;
    }
    /* Won: the attempt never runs. Like a dismissed undelivered start, a start on screen winds down: Stopping until a
     * record says Idle (the cancelled end of one the service was configuring, or the previous session's IDLE for one
     * never delivered, which no record of its own follows). The host follows no attempt any more, so neither the
     * start grace nor a record of the retired attempt can bring a failure back. */
    hostDiagnostic(QStringLiteral("Start attempt %1 retired before it ran").arg(attempt));
    m_roam_attempt = 0;
    if (attempt == m_attempt) {
        m_attempt = 0;
        if (!m_attempt_failed && m_phase.phase() == kSessionStarting) {
            m_phase.note_attempt_retired(readRealtimeMs());
            publishPhase(m_phase.phase(), QString());
        }
    }
    return true;
}

qint64
DecoderHostAndroid::userStopGeneration() const {
    return platformUserStopGeneration();
}

qint64
DecoderHostAndroid::foregroundEpoch() const {
    return platformForegroundEpoch();
}

void
DecoderHostAndroid::startLocationStream() {
    platformStartLocationStream();
    m_location_stream = true;
    m_location_stream_last.clear();
}

void
DecoderHostAndroid::stopLocationStream() {
    m_location_stream = false;
    // The last record holds the last fix's coordinates: none are kept once roaming no longer runs.
    m_location_stream_last.clear();
    platformStopLocationStream();
}

void
DecoderHostAndroid::refreshLocationStream() {
    const QString text = platformPollLocationStream();
    if (text.isEmpty()) {
        // Stopped, here or by the Activity leaving the foreground: the next record is news, whatever it says.
        m_location_stream_last.clear();
        return;
    }
    QVariantMap update;
    if (!location_stream_update(QJsonDocument::fromJson(text.toUtf8()).object(), static_cast<qint64>(readRealtimeMs()),
                                &update)) {
        return;
    }
    // fixAtMs is worked out again at every poll, from an age in whole milliseconds; the fix is the same one.
    QVariantMap compared = update;
    compared.remove(QStringLiteral("fixAtMs"));
    if (compared == m_location_stream_last) {
        return;
    }
    m_location_stream_last = compared;
    Q_EMIT locationStreamUpdate(update);
}

void
DecoderHostAndroid::clearAttemptFailure() {
    if (m_attempt_failed) {
        m_attempt_failed = false;
        m_attempt_failure_kind = 0;
        m_attempt_failure_text.clear();
        Q_EMIT runResultChanged();
    }
}

bool
DecoderHostAndroid::failStart(const QString& reason) {
    m_phase.note_start_failed();
    /* The attempt's own failure, with no kind the UI words: the previous session's input failure is not this one's. */
    setAttemptFailure(0, reason);
    setStatus(reason);
    return false;
}

void
DecoderHostAndroid::requestLocalDeviceAccess() {
    // WP-D5: keep the service's run result intact, but acknowledge its old USB
    // diagnostic so Retry can reacquire access and the next Play can claim again.
    if (!sessionActive() && m_device_error) {
        m_retried_device_session = m_device_error_session;
        m_device_error = 0;
        Q_EMIT localDeviceChanged();
    }
    acknowledgeReceiverEnding();
    platformRequestAccess();
}

void
DecoderHostAndroid::requestLocalDeviceAccessForSource(const QString& source, const QString& serial) {
    noteAttempt(source, dsd_qt::DiagnosticsLog::AttemptStage::UsbAccess);
    acknowledgeReceiverEnding();
    platformRequestAccessForSource(source, serial);
}

void
DecoderHostAndroid::deliverAttachment(const QString& taken) {
    if (taken.isEmpty()) {
        return;
    }
    // A device name holds no ':', so a third field is the serial, whatever it holds itself.
    const qsizetype kind_end = taken.indexOf(QLatin1Char(':'));
    const qsizetype name_end = kind_end < 0 ? -1 : taken.indexOf(QLatin1Char(':'), kind_end + 1);
    m_attached_serial = name_end < 0 ? QString() : taken.mid(name_end + 1);
    Q_EMIT localDeviceAttached(name_end < 0 ? taken : taken.left(name_end));
}

bool
DecoderHostAndroid::engineBusy() const {
    /* The engine first: it only runs while the service is out of IDLE, so an IDLE read after a clear atomic means
     * nothing was starting or running at that read. The other order could miss a start that began between the two. */
    const bool running = readEngineRunning();
    return engine_busy(readServiceState().constData(), running);
}

void
DecoderHostAndroid::refresh() {
    refreshPresentation();
    refreshLocation();
    const bool running = readEngineRunning();
    const auto status = readLifecycleStatus();
    applyLifecycleStatus(status, running);
    refreshLocalDevice();
    refreshPlayback();
    refreshRecordingTransfer();
    refreshRecordingShares();
    refreshDocumentPicks();
    refreshIncomingDocuments();
    refreshFileBrowser();
    // Last: a roaming slot sees this tick's session state, and anything it starts or stops comes after the tick.
    if (m_location_stream) {
        refreshLocationStream();
    }
}
} // namespace dsd_android
