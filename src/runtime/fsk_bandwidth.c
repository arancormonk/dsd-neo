// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The advice for a DSP rate too narrow for the FSK decoders that run; see <dsd-neo/runtime/fsk_bandwidth.h>.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/fsk_bandwidth.h>
#include <stddef.h>
#include "dsd-neo/core/opts_fwd.h"

/* The lowest DSP rates a 12.5 kHz channel, and DMR and P25 Phase 2, get no advice at. */
#define FSK_BANDWIDTH_12K5_MIN_HZ 16000
#define FSK_BANDWIDTH_TDMA_MIN_HZ 24000

static int
fsk_bandwidth_decodes_12k5(const dsd_opts* opts) {
    return opts->frame_p25p1 == 1 || opts->frame_p25p2 == 1 || opts->frame_provoice == 1 || opts->frame_dmr == 1
           || opts->frame_nxdn96 == 1 || opts->frame_x2tdma == 1 || opts->frame_ysf == 1 || opts->frame_m17 == 1;
}

static dsd_fsk_bandwidth_verdict
fsk_bandwidth_verdict_for(const dsd_opts* opts, int rate_hz) {
    if (!opts || rate_hz <= 0) {
        return DSD_FSK_BANDWIDTH_OK;
    }
    if (rate_hz < FSK_BANDWIDTH_12K5_MIN_HZ && fsk_bandwidth_decodes_12k5(opts)) {
        return DSD_FSK_BANDWIDTH_TOO_NARROW;
    }
    if (rate_hz < FSK_BANDWIDTH_TDMA_MIN_HZ && (opts->frame_dmr == 1 || opts->frame_p25p2 == 1)) {
        return DSD_FSK_BANDWIDTH_MARGINAL;
    }
    return DSD_FSK_BANDWIDTH_OK;
}

dsd_fsk_bandwidth_verdict
dsd_fsk_bandwidth_advice(const dsd_opts* opts, int rate_hz, int brief, char* out, size_t out_size) {
    const dsd_fsk_bandwidth_verdict verdict = fsk_bandwidth_verdict_for(opts, rate_hz);
    if (!out || out_size == 0U) {
        return verdict;
    }
    out[0] = '\0';
    /* Not rounded: a replay at 23,750 Hz must not read as the 24 kHz it is told to use. */
    char rate_text[32];
    if (verdict == DSD_FSK_BANDWIDTH_OK || dsd_analog_width_format(rate_hz, rate_text, sizeof rate_text) != 0) {
        return verdict;
    }
    if (verdict == DSD_FSK_BANDWIDTH_TOO_NARROW) {
        DSD_SNPRINTF(out, out_size,
                     brief ? "DSP rate %s is too narrow for 12.5 kHz channels; use DSP-BW 24 or 48"
                           : "A %s DSP bandwidth is too narrow for 12.5 kHz digital channels; use 24 or 48 kHz",
                     rate_text);
    } else {
        DSD_SNPRINTF(out, out_size,
                     brief ? "DSP rate %s is marginal for DMR and P25 Phase 2; use DSP-BW 24 or 48"
                           : "A %s DSP bandwidth is marginal for DMR and P25 Phase 2; use 24 or 48 kHz for more "
                             "reliable decoding",
                     rate_text);
    }
    return verdict;
}
