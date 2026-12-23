// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "input_level_readout.h"

#include <dsd-neo/app_control/input_level_view.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/number_text.h>

#include <QCoreApplication>

namespace dsd_qt {

namespace {

int
severity(dsd_input_level_status status) {
    switch (status) {
        case DSD_INPUT_LEVEL_HOT: return 1;
        case DSD_INPUT_LEVEL_CLIPPING: return 2;
        default: return 0;
    }
}

QString
numberText(double value) {
    char text[32];
    (void)dsd_number_text(text, sizeof text, value, 0, 1, 0);
    return QString::fromUtf8(text);
}

QString
adviceKind(const dsd_input_level_snapshot& level, bool replay) {
    if (replay) {
        return QStringLiteral("recording");
    }
    if (level.source == DSD_INPUT_LEVEL_SOURCE_NET_IQ) {
        return QStringLiteral("sender");
    }
    return dsd_input_level_source_is_rf(level.source) ? QStringLiteral("rf") : QStringLiteral("source");
}

QString
adviceText(const dsd_input_level_snapshot& level, bool replay) {
    const char* advice = dsd_input_level_advice(&level, replay ? 1 : 0);
    return advice ? QString::fromUtf8(advice) : QString();
}

/* The warning as a listener hears it: the words, not the readings, so a changing clip percentage says nothing new. */
QString
warningSpeech(const dsd_app_input_level_warning& warning) {
    const QString advice = warning.advice ? QString::fromUtf8(warning.advice) : QString();
    if (warning.level.status == DSD_INPUT_LEVEL_CLIPPING) {
        return QCoreApplication::translate("MetricsModel", "RF level clipping, %1").arg(advice);
    }
    return QCoreApplication::translate("MetricsModel", "RF level near full scale, %1").arg(advice);
}

} // namespace

bool
InputLevelReadout::Value::liveEquals(const Value& other) const {
    return state == other.state && label == other.label && status == other.status && rms == other.rms
           && peak == other.peak && clip == other.clip && alert == other.alert && advice == other.advice
           && adviceKind == other.adviceKind && seen == other.seen;
}

bool
InputLevelReadout::Value::warningEquals(const Value& other) const {
    return warning == other.warning && warningCurrent == other.warningCurrent && warningClip == other.warningClip
           && warningPeak == other.warningPeak && warningAdvice == other.warningAdvice
           && warningAdviceKind == other.warningAdviceKind && warningText == other.warningText;
}

bool
InputLevelReadout::Value::operator==(const Value& other) const {
    return liveEquals(other) && warningEquals(other) && speechSeq == other.speechSeq && speech == other.speech;
}

void
InputLevelReadout::reset() {
    dsd_app_input_level_recent_reset(&m_recent);
    m_seen = false;
    m_spokenStatus = DSD_INPUT_LEVEL_UNKNOWN;
    m_speech.clear();
    /* The count goes on, so a frontend never takes a later event for one it already handled. */
    ++m_speechSeq;
}

void
InputLevelReadout::fillLive(Value& out, const dsd_opts* opts, dsd_app_input_level_presence presence,
                            const dsd_input_level_snapshot& level) {
    const bool radio = dsd_app_input_is_radio(opts) != 0;
    if (presence == DSD_APP_INPUT_LEVEL_NO_INPUT) {
        out.state = QStringLiteral("noInput");
        out.label = QString::fromUtf8(dsd_input_level_display_label(DSD_INPUT_LEVEL_SOURCE_RTL_CU8));
        return;
    }
    if (presence != DSD_APP_INPUT_LEVEL_READING) {
        return;
    }
    /* The reading's own flag (issue #936): the replay reader sets it, so the advice never pairs a live receiver's
       samples with a replay's options, or the other way round, while an options snapshot lags a switch. */
    const bool replay = radio && level.replay != 0U;
    out.state = QStringLiteral("reading");
    out.label = QString::fromUtf8(dsd_input_level_display_label(level.source));
    out.status = QString::fromUtf8(dsd_input_level_status_label(level.status));
    out.rms = numberText(level.rms_dbfs);
    out.peak = numberText(level.peak_dbfs);
    out.clip = numberText(level.clip_pct);
    /* A HOT or CLIP reading the digital AGC set reads as measured, with no alert and no advice (issue #963). */
    out.alert = radio ? dsd_app_input_level_radio_warns(&level) != 0
                      : (level.status == DSD_INPUT_LEVEL_LOW || dsd_app_input_level_radio_warns(&level) != 0);
    out.advice = adviceText(level, replay);
    out.adviceKind = out.advice.isEmpty() ? QString() : adviceKind(level, replay);
}

void
InputLevelReadout::fillWarning(Value& out, const dsd_app_input_level_warning& warning) {
    const bool replay = warning.replay != 0U;
    out.warning = QString::fromUtf8(dsd_input_level_status_label(warning.level.status));
    out.warningCurrent = warning.current != 0U;
    out.warningClip = numberText(warning.level.clip_pct);
    out.warningPeak = numberText(warning.level.peak_dbfs);
    out.warningAdvice = warning.advice ? QString::fromUtf8(warning.advice) : QString();
    out.warningAdviceKind = adviceKind(warning.level, replay);
    out.warningText = QString::fromUtf8(warning.advisory);
}

void
InputLevelReadout::fillSpeech(Value& out, const dsd_app_input_level_warning& warning, bool have_warning,
                              dsd_input_level_status measured, dsd_input_level_status before,
                              dsd_app_input_level_presence presence, const dsd_input_level_snapshot& level) {
    const dsd_input_level_status held = have_warning ? warning.level.status : DSD_INPUT_LEVEL_UNKNOWN;
    if (measured != DSD_INPUT_LEVEL_UNKNOWN && severity(measured) > severity(before)) {
        /* A warning measured now that is worse than what was held at the moment it was measured: a new episode
           (nothing was held then) or a worsening. Judged at its measurement time, not this poll's, so a warning that
           renewed the hold just before it expired is no new episode, and one that came back after a lesser one
           outlasted it is a worsening, however late the poll. */
        ++m_speechSeq;
        m_speech = warningSpeech(warning);
        m_spokenStatus = held;
    } else if (held == DSD_INPUT_LEVEL_UNKNOWN && m_spokenStatus != DSD_INPUT_LEVEL_UNKNOWN) {
        /* The episode ended. Only a fresh OK reading says the level came back. */
        if (presence == DSD_APP_INPUT_LEVEL_READING && level.status == DSD_INPUT_LEVEL_OK) {
            ++m_speechSeq;
            m_speech = QCoreApplication::translate("MetricsModel", "RF level OK");
        }
        m_spokenStatus = DSD_INPUT_LEVEL_UNKNOWN;
    } else if (held != DSD_INPUT_LEVEL_UNKNOWN) {
        /* Still held (a lesser warning may outlast the worse one): nothing new to say. */
        m_spokenStatus = held;
    }
    out.speechSeq = m_speechSeq;
    out.speech = m_speech;
}

void
InputLevelReadout::measuredWarning(const dsd_input_level_snapshot& level, dsd_input_level_status* measured,
                                   dsd_input_level_status* before) const {
    /* Only a reading that warns moves the speech: one the digital AGC set says nothing (issue #963). */
    if (!dsd_app_input_level_radio_warns(&level) || !dsd_app_input_level_recent_is_new(&m_recent, &level)) {
        return;
    }
    *measured = level.status;
    dsd_app_input_level_warning then{};
    if (dsd_app_input_level_recent_get(&m_recent, level.updated_ms, &then) == 1) {
        *before = then.level.status;
    }
}

void
InputLevelReadout::restart(Value& out, bool new_run_or_kind, bool radio) {
    if (new_run_or_kind) {
        m_seen = false;
    }
    m_spokenStatus = DSD_INPUT_LEVEL_UNKNOWN;
    ++m_speechSeq;
    m_speech.clear();
    out.speechSeq = m_speechSeq;
    if (m_seen && radio) {
        /* The rows stay, saying no reading yet, rather than vanish for this poll and move what is below them. */
        out.seen = true;
        out.state = QStringLiteral("noInput");
        out.label = QString::fromUtf8(dsd_input_level_display_label(DSD_INPUT_LEVEL_SOURCE_RTL_CU8));
    }
}

InputLevelReadout::Value
InputLevelReadout::update(const dsd_opts* opts, const dsd_state* state, const dsd_input_level_snapshot* metrics_level,
                          uint32_t stream_session, uint64_t run, uint64_t now_ms) {
    Value out;
    dsd_input_level_snapshot level{};
    const dsd_app_input_level_presence presence =
        dsd_app_input_level_present(opts, state, metrics_level, now_ms, &level);
    const bool radio = dsd_app_input_is_radio(opts) != 0;

    dsd_app_input_level_identity identity{};
    identity.run = run;
    identity.stream_session = stream_session;
    identity.radio = radio ? 1U : 0U;
    /* A warning this poll measures, and what was held at the moment it was measured, taken before it is observed. */
    dsd_input_level_status measured = DSD_INPUT_LEVEL_UNKNOWN;
    dsd_input_level_status before = DSD_INPUT_LEVEL_UNKNOWN;
    if (radio && presence == DSD_APP_INPUT_LEVEL_READING) {
        measuredWarning(level, &measured, &before);
    }
    /* Only a radio input's readings are observed (the warning is the receiver's). A new identity starts over, and its
       first poll is dropped: it may pair one input's options with the other's samples. A new stream of the same run
       and kind (a restart for a gain change, one that failed) keeps "this run has had a reading", so its rows show "No
       recent samples" rather than vanish. */
    const dsd_app_input_level_identity previous = m_recent.identity;
    const bool had_identity = m_recent.have_identity != 0U;
    const int restarted =
        dsd_app_input_level_recent_observe(&m_recent, &identity, radio ? presence : DSD_APP_INPUT_LEVEL_NONE, &level);
    if (restarted == 1) {
        restart(out, !had_identity || previous.run != identity.run || previous.radio != identity.radio, radio);
        return out;
    }
    if (presence == DSD_APP_INPUT_LEVEL_READING) {
        m_seen = true;
    }
    out.seen = m_seen;
    fillLive(out, opts, presence, level);

    dsd_app_input_level_warning warning{};
    const bool have_warning = radio && dsd_app_input_level_recent_get(&m_recent, now_ms, &warning) == 1;
    if (have_warning) {
        fillWarning(out, warning);
    }
    fillSpeech(out, warning, have_warning, measured, before, presence, level);
    return out;
}

} // namespace dsd_qt
