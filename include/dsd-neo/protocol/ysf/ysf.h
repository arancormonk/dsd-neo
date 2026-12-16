// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Yaesu System Fusion (YSF) protocol decode entrypoints.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_YSF_YSF_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_YSF_YSF_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Decode one YSF frame.
 *
 * @return 1 when this frame decoded: its FICH did (Golay corrected and the CRC-16 over the
 *         corrected bits held), or it failed and its payload was laid out on the fallback
 *         dt/fi, which a confirmed transmission's frame directly before it supplied, and
 *         still produces audio, which is a decode (#391). 0 otherwise: a FICH failure that
 *         lays nothing out (before the transmission confirmed, or off its frame chain:
 *         issue #1056) validated nothing, and the SPS hunt refuses it the dwell it would
 *         otherwise buy. The transmission's confirmation (dsd_state::ysf_fich_confirmed)
 *         is sticky and clears with the rest of the YSF state; this verdict is per frame.
 */
int processYSF(dsd_opts* opts, dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_YSF_YSF_H_ */
