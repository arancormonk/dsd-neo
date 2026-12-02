// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_UI_QT_INPUT_LEVEL_READOUT_H_
#define DSD_NEO_SRC_UI_QT_INPUT_LEVEL_READOUT_H_

#include <dsd-neo/app_control/input_level_view.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <QString>
#include <QtGlobal>
#include <cstdint>

namespace dsd_qt {

/*
 * Issue #936: the receiver's input level as the Qt screens show it, built once per poll from the snapshot pair, the
 * stream level the metrics fetch already read, and the decoder run (app-control's input_level_view does the
 * deciding; this holds its observer and turns its answers into text).
 *
 * The live reading is the terminal's: a radio input's level from the stream, "No input" once it is stale; another
 * input's last measurement. The warning is the recent radio one the observer holds (dsd_app_input_level_recent_get()),
 * with whether it is still current.
 *
 * Speech: one event per change that a listener needs, numbered (`speechSeq`), with its words (`speech`): a warning
 * starting (none held when it was measured) or getting worse (HOT held when CLIP was measured), and the level coming
 * back ("RF level OK") only when a held warning ends on a fresh OK reading of the same run and stream. A warning ending
 * on no input, a LOW reading, another input or a stopped session says nothing, nor does a warning turning from current
 * to recent or a lesser one outlasting it. A HOT or CLIP reading the digital AGC set (dsd_input_level_warns(), issue
 * #963) is no warning: it says nothing, and a warning that ages out on one is not followed by "RF level OK" either,
 * since the reading is not OK; one that ages out on a fresh OK reading is, whatever the gain. A frontend speaks an
 * event when it arrives, or not at all.
 */
class InputLevelReadout {
  public:
    struct Value {
        /* "none", "noInput" or "reading" (dsd_app_input_level_presence). */
        QString state = QStringLiteral("none");
        /* "RF Level" or "Input Level". */
        QString label;
        /* "OK", "LOW", "HOT", "CLIP"; empty with no reading. */
        QString status;
        QString rms;
        QString peak;
        QString clip;
        /* The live status needs attention: HOT or CLIP that warns (dsd_input_level_warns()) on a radio input; CLIP,
           HOT or LOW as measured on another. */
        bool alert = false;
        /* The live advice (dsd_input_level_advice()), and what it is about: "rf" (the receiver's gain), "sender" (a
           raw I/Q stream's sending program), "recording" (an I/Q replay) or "source" (an audio input's volume). */
        QString advice;
        QString adviceKind;
        /* This run has had a reading: what the level rows wait for, so a run that reads no input shows none. */
        bool seen = false;

        /* The recent radio warning: "HOT" or "CLIP", empty with none. */
        QString warning;
        bool warningCurrent = false;
        QString warningClip;
        QString warningPeak;
        QString warningAdvice;
        QString warningAdviceKind;
        /* The full warning line (dsd_input_level_format_advisory_for()). */
        QString warningText;

        quint32 speechSeq = 0;
        QString speech;

        bool operator==(const Value& other) const;
        bool liveEquals(const Value& other) const;
        bool warningEquals(const Value& other) const;

        bool
        operator!=(const Value& other) const {
            return !(*this == other);
        }
    };

    /** @brief One poll: @p metrics_level is the raw stream level (dsd_frontend_metrics::input_level). */
    Value update(const dsd_opts* opts, const dsd_state* state, const dsd_input_level_snapshot* metrics_level,
                 uint32_t stream_session, uint64_t run, uint64_t now_ms);

    /** @brief Forget everything: the session ended. The speech count keeps counting. */
    void reset();

  private:
    static void fillLive(Value& out, const dsd_opts* opts, dsd_app_input_level_presence presence,
                         const dsd_input_level_snapshot& level);
    static void fillWarning(Value& out, const dsd_app_input_level_warning& warning);
    /* A warning @p level measured (HOT or CLIP that warns, not observed yet) into *@p measured, and what was held at
       its measurement time into *@p before; both left as they are otherwise. */
    void measuredWarning(const dsd_input_level_snapshot& level, dsd_input_level_status* measured,
                         dsd_input_level_status* before) const;
    /* The observer started over: forget what was said, and keep the rows when this run already had a radio reading. */
    void restart(Value& out, bool new_run_or_kind, bool radio);
    void fillSpeech(Value& out, const dsd_app_input_level_warning& warning, bool have_warning,
                    dsd_input_level_status measured, dsd_input_level_status before,
                    dsd_app_input_level_presence presence, const dsd_input_level_snapshot& level);

    dsd_app_input_level_recent m_recent{};
    bool m_seen = false;
    /* The status the last spoken warning had (UNKNOWN: none spoken, or it ended). */
    dsd_input_level_status m_spokenStatus = DSD_INPUT_LEVEL_UNKNOWN;
    quint32 m_speechSeq = 0;
    QString m_speech;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_INPUT_LEVEL_READOUT_H_ */
