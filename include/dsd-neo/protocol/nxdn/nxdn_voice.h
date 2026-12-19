// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief NXDN voice decode entrypoint.
 *
 * Declares the voice handler implemented in `src/protocol/nxdn/nxdn_voice.c`.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_NXDN_NXDN_VOICE_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_NXDN_NXDN_VOICE_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Decodes the voice frames of an NXDN frame body @p dbuf (182 dibits) that LICH voice mode @p voice names
 * (1 the first half, 2 the second, 3 both; 0 none).
 *
 * @p bit_reliab holds 182 rows, one a dibit: [0] the confidence of its high bit, [1] of its low bit. With it each
 * frame decodes soft; NULL decodes hard.
 */
void nxdn_voice(dsd_opts* opts, dsd_state* state, int voice, uint8_t dbuf[182], const uint8_t (*bit_reliab)[2]);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_NXDN_NXDN_VOICE_H_ */
