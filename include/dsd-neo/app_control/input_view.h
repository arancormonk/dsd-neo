// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The radio input, trunking and sync a frontend shows: the session's, and none of the receiver's while it plays
 * MBE files.
 *
 * `-r` plays its files without a receiver, yet the input the command line or the config named stays in `dsd_opts`
 * (`audio_in_type`, `audio_in_dev`, `rtlsdr_center_freq`), which is what a save writes back. The core predicates
 * (dsd_opts_input_is_radio() and its siblings) read those options, so on their own they give a file a tuner and a
 * frequency. The trunking and scans the options configure stay there the same way, and none of them runs. Every surface
 * that shows a tuner reading or offers a tuner control asks these instead; nothing that decodes, opens an input or saves
 * settings does. The scan views (scan_state_view.h and its siblings) report no scan during playback themselves.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_INPUT_VIEW_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_INPUT_VIEW_H_

#include <dsd-neo/core/opts_fwd.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Return 1 while the session plays MBE files (`-r`), 0 otherwise and for NULL. */
int dsd_app_input_plays_files(const dsd_opts* opts);

/** @brief dsd_opts_input_is_radio() as a frontend shows it: 0 while the session plays MBE files. */
int dsd_app_input_is_radio(const dsd_opts* opts);

/** @brief dsd_opts_input_is_iq_replay() as a frontend shows it: 0 while the session plays MBE files. */
int dsd_app_input_is_iq_replay(const dsd_opts* opts);

/** @brief dsd_opts_radio_can_tune() as a frontend shows it: 0 while the session plays MBE files. */
int dsd_app_input_radio_can_tune(const dsd_opts* opts);

/** @brief dsd_opts_tuned_freq_hz() as a frontend shows it: 0 (none) while the session plays MBE files. */
uint32_t dsd_app_input_tuned_freq_hz(const dsd_opts* opts);

/** @brief Return 1 while trunking is on (`trunk_enable`); 0 while the session plays MBE files and for NULL. */
int dsd_app_input_trunking(const dsd_opts* opts);

/**
 * @brief The sync type a display shows as the one on air, held over the gaps between synced frames. One rule for the Qt
 * panel and the notification record, so they cannot disagree about when a session stops reading as locked.
 */
typedef struct {
    int type;      /**< The sync shown (DSD_SYNC_NONE for none). */
    double seen_m; /**< When it was last seen, real monotonic seconds. */
} dsd_app_shown_sync;

/** @brief Start over with no sync shown: a new session, or a new scan target. */
void dsd_app_shown_sync_reset(dsd_app_shown_sync* shown);

/**
 * @brief Take the decoder's sync of the moment.
 *
 * On a live input frame sync answers none whenever the current search found nothing, so the last sync stays shown for
 * DSD_APP_SYNC_HOLD_S. MBE playback has no carrier that fades and comes back: a file whose reader names no protocol (a
 * raw .amb or .imb) is not of the one played before it, so there the shown sync is the reader's at once.
 *
 * @param shown       The held sync; read and updated.
 * @param synctype    dsd_state::synctype.
 * @param plays_files Nonzero while the session plays MBE files (dsd_app_input_plays_files()).
 * @param now_m       Real monotonic seconds (dsd_realtime_mono_s()): the hold is display smoothing.
 */
void dsd_app_shown_sync_update(dsd_app_shown_sync* shown, int synctype, int plays_files, double now_m);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_INPUT_VIEW_H_ */
