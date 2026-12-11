// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Whether a WAV that `-i` cannot read would replay as I/Q or as a receiver's IF (issue #947).
 *
 * `-i` reads one-channel audio. When it refuses a WAV of another layout, its message suggests a replay only when that
 * replay's own reader accepts the file: core asks here, and this asks the replay (`--iq-replay`), which lives in IO.
 */
#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_WAV_REPLAY_FIT_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_WAV_REPLAY_FIT_H_

#ifdef __cplusplus
extern "C" {
#endif

/** Which replays would open a WAV (dsd_wav_replay_fit()). */
typedef struct {
    int as_iq; /**< 1 when `--iq-replay PATH` runs it: it opens as I/Q and plans the default rate */
    int as_if; /**< 1 when as_iq is and `--iq-replay PATH --iq-replay-if` (default IF settings) runs it too */
} dsd_wav_replay_fit_result;

/**
 * @brief Ask the replay's own reader whether it would open @p path, as I/Q and as a receiver's IF (each check as the
 * replay's open makes it, without reading any samples), and whether the rate chain the plain command plans (the
 * default DSP rate, no mode given) runs for it. Both are 0 in a build without radio support, which has no replay, for a
 * NULL or empty path, for a path too long for `--iq-replay` (dsd_opts_iqreplay_path_fits()), and for a path the replay
 * reads as a JSON sidecar (a name ending ".json"), which it would read whole.
 */
dsd_wav_replay_fit_result dsd_wav_replay_fit(const char* path);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_WAV_REPLAY_FIT_H_ */
