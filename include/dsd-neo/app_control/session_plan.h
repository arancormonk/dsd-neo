// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the typed options of a start may hold: the decode flag, a system's own extra options and the app's.
 *
 * Options are read as the decoder reads its command line, so another option's value is never taken for an option
 * ("-c -7" does not name a folder), and nothing after a "--" that is no value counts.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_SESSION_PLAN_H
#define DSD_NEO_APP_CONTROL_SESSION_PLAN_H

#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <vector>

namespace dsd_session {

/* ---- One field of options ---- */

/** @brief Whether @p options shows no key, writes each short option alone and holds no start on one scan target. */
bool extra_safe(const Text& options);

/** @brief extra_safe(), and nothing that a scan list decides itself: its targets, input, decode mode or scan switches. */
bool scan_extra_safe(const Text& options);

/** @brief Whether @p options would change how the decoder reads what comes after them: a "--" that is no option's value,
 * or an option at the end that still waits for its value. */
bool extra_incomplete(const Text& options);

/** @brief Why @p options conflict with the app's call recording: CallRecordingOption for the folder, the journal or the
 * deletion of recordings, CallRecordingStaticWav for a -w while @p record_calls is on, CallRecordingNoStorage for a -P
 * with @p no_storage; else None. */
SessionArgsError recording_extra_error(const Text& options, bool record_calls, bool no_storage);

/** @brief WindowOption when @p options take what a desktop window decides, or print something and end; else None. */
SessionArgsError window_extra_error(const Text& options);

/** @brief IqCaptureOption when @p options say where an I/Q capture goes or how large it gets; else None. */
SessionArgsError capture_extra_error(const Text& options);

/** @brief Whether the app's @p extra_args set the longest pause in an analog call recording themselves. */
bool extra_sets_pause_hold(const Text& extra_args);

/** @brief Whether the app's @p extra_args set how much an NFM call recording starts early themselves. */
bool extra_sets_preroll(const Text& extra_args);

/** @brief The app's @p extra_args as a scan starts with them, one space between the words. */
Text scan_extras(const Text& extra_args);

/* ---- The options of a whole start, @p app_extra_args being the app's ---- */

/** @brief Which typed field of @p system chooses the receiver, so that a receiver of @p kind ("usb", "rtltcp", "airspy")
 * written into the system would not be the one opened: ReceiverChosenDecode, ReceiverChosenExtras or
 * ReceiverChosenAppExtras; None when the choice is free. An option that two fields make together is the extra options'. */
MessageId receiver_option_conflict(const SystemInput& system, const Text& kind, const Text& app_extra_args);

/** @brief Why the app receiver, whose options come after every typed one, would not be the one opened: a
 * ReceiverOption* refusal for a field that chooses an input of another sort (-r, --iq-replay, -fU, -fB, -fP), a
 * ReceiverArgs* one for a field that keeps later options from being read; else None. */
SessionArgsError app_receiver_options_error(const SystemInput& system, const Text& app_extra_args);

/** @brief Why a start of @p system, its receiver already the one it would open, cannot record I/Q: it is no radio, an
 * option is typed, or the decode flag is none of capture_decode_flags(); None when it can. */
MessageId capture_route_error(const SystemInput& system, const Text& app_extra_args);

/** @brief The decode flags a start that records I/Q takes: those the mode picker writes. */
std::vector<Text> capture_decode_flags();

/* ---- The bandwidth a decode flag needs. @p system_khz is the system's own, 0 or less for none, and @p app_khz the
   app's. ---- */

/** @brief The DSP bandwidth in kHz a system runs at (dsp_bandwidth_khz()): its own, else 72 for TETRA, else the app's. */
int effective_bandwidth_khz(const Text& decode_flag, const Text& source, int system_khz, int app_khz);

/** @brief TetraRate when @p decode_flag is TETRA's and @p source would not run at a rate that decodes it; else None. */
SessionArgsError tetra_rate_error(const Text& decode_flag, const Text& source, int system_khz, int app_khz);

/** @brief AmBandwidth when the bandwidth of @p source cannot hold the AM channel; else None. */
SessionArgsError am_bandwidth_error(const Text& source, int system_khz, int app_khz);

} // namespace dsd_session

#endif /* DSD_NEO_APP_CONTROL_SESSION_PLAN_H */
