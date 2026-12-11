// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/runtime/wav_replay_fit.h>

#include <stddef.h>

#ifdef USE_RADIO
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/digital_channel.h>
#include <stdint.h>
#include <string.h>

/* Whether the replay reads @p path as a metadata sidecar (a name ending ".json", in any case, as the replay's open
   tells them apart): it reads such a file whole, so no suggestion is made for one. */
static int
wav_replay_reads_as_sidecar(const char* path) {
    const size_t len = strlen(path);
    return len >= 5U && dsd_strcasecmp(path + len - 5U, ".json") == 0;
}

/* Whether the replay's open (metadata and validation, no data stream) takes @p path as @p opts says, and the rate
   chain the plain command plans runs: `--iq-replay PATH` with no mode or bandwidth given plans for the default DSP
   rate (dsd_input_dsp_target_hz() with no request; a WAV records no bandwidth), its complex rate held to a digital
   channel's (DSD_DIGITAL_CHANNEL_MAX_RATE_HZ), as the replay's stream plans it. A file only TETRA's 72 kHz plan runs
   gets no suggestion: the command printed would be refused. */
static int
wav_replay_opens(const char* path, const dsd_iq_replay_open_opts* opts) {
    dsd_iq_replay_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    if (dsd_iq_replay_open_with(path, opts, &cfg, NULL, NULL, 0U) != DSD_IQ_OK) {
        return 0;
    }
    const uint32_t target_hz = dsd_input_dsp_target_hz(DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ, 0, 0, 0);
    dsd_iq_replay_rate_plan plan;
    const int plans =
        dsd_iq_replay_plan_rate(&cfg, target_hz, 0U, 0, (uint32_t)DSD_DIGITAL_CHANNEL_MAX_RATE_HZ, &plan, NULL, 0U)
        == DSD_IQ_OK;
    dsd_iq_replay_config_clear(&cfg);
    return plans;
}
#endif

dsd_wav_replay_fit_result
dsd_wav_replay_fit(const char* path) {
    dsd_wav_replay_fit_result fit = {0, 0};
    if (path == NULL || path[0] == '\0') {
        return fit;
    }
#ifdef USE_RADIO
    if (!dsd_opts_iqreplay_path_fits(strlen(path)) || wav_replay_reads_as_sidecar(path)) {
        return fit;
    }
    fit.as_iq = wav_replay_opens(path, NULL);
    if (fit.as_iq) {
        dsd_iq_replay_open_opts if_opts;
        DSD_MEMSET(&if_opts, 0, sizeof if_opts);
        if_opts.real_if = 1;
        dsd_real_if_settings_default(&if_opts.if_settings);
        fit.as_if = wav_replay_opens(path, &if_opts);
    }
#endif
    return fit;
}
