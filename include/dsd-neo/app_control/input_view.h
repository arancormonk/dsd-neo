// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The radio input a frontend shows: the session's, and none while it plays MBE files.
 *
 * `-r` plays its files without a receiver, yet the input the command line or the config named stays in `dsd_opts`
 * (`audio_in_type`, `audio_in_dev`, `rtlsdr_center_freq`), which is what a save writes back. The core predicates
 * (dsd_opts_input_is_radio() and its siblings) read those options, so on their own they give a file a tuner and a
 * frequency. Every surface that shows a tuner reading or offers a tuner control asks these instead; nothing that
 * decodes, opens an input or saves settings does.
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

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_INPUT_VIEW_H_ */
