// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The advice for a DSP rate too narrow for the FSK decoders that run.
 *
 * A 12.5 kHz channel needs more of the spectrum than a DSP bandwidth under 16 kHz keeps, and DMR and P25 Phase 2 more
 * than 16 kHz does. Resampling the decoder's input (digital_resample) cannot bring back what the bandwidth cut off. The
 * stream start logs the advice and the terminal shows it while such a stream runs.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_FSK_BANDWIDTH_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_FSK_BANDWIDTH_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/platform/platform.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief What a DSP rate is for the FSK decoders in force (dsd_fsk_bandwidth_advice()). */
typedef enum DSD_ATTR_PACKED {
    DSD_FSK_BANDWIDTH_OK = 0,
    DSD_FSK_BANDWIDTH_TOO_NARROW, /**< under 16 kHz with a decoder for a 12.5 kHz (or wider) channel */
    DSD_FSK_BANDWIDTH_MARGINAL    /**< under 24 kHz with DMR or P25 Phase 2 */
} dsd_fsk_bandwidth_verdict;

/** @brief Buffer size that holds every dsd_fsk_bandwidth_advice() text untruncated. */
#define DSD_FSK_BANDWIDTH_ADVICE_MAX 128

/**
 * @brief Say when an FSK stream's DSP rate is too narrow for the decoders in force, and what to set.
 *
 * NXDN48, dPMR and D-STAR use 6.25 kHz channels and get no advice on their own. The caller knows that the stream runs
 * the FSK discriminator: CQPSK and TETRA have advice of their own (rtl_demod_warn_symbol_timing(),
 * dsd_tetra_dsp_rate_advice()), and an analog channel its width rules.
 *
 * @param opts     Decoder options; NULL gets no advice.
 * @param rate_hz  The DSP rate the stream runs at, in Hz; 0 or less is not known yet and gets none.
 * @param brief    Nonzero for the text that fits a row of an 80-column terminal. It names the DSP rate that runs, which
 *                 an I/Q replay takes from its capture, and the DSP-BW setting to change, which the receiver row shows.
 * @param out      Receives the advice, or an empty string when there is none. May be NULL for the verdict alone.
 * @param out_size Size of @p out; DSD_FSK_BANDWIDTH_ADVICE_MAX holds every text.
 */
dsd_fsk_bandwidth_verdict dsd_fsk_bandwidth_advice(const dsd_opts* opts, int rate_hz, int brief, char* out,
                                                   size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_FSK_BANDWIDTH_H_ */
