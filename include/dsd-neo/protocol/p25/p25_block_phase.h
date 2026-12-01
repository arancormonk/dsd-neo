// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file
 * @brief The phase of the checked P25 control block being dispatched.
 */
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_BLOCK_PHASE_H
#define DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_BLOCK_PHASE_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The phase the checked control block this thread is dispatching was decoded in (DSD_P25_CC_PHASE_*: FDMA for a
 * CRC-good TSBK or outbound MBT, TDMA for an RS- and CRC-good LCCH burst), so an ambiguous IDEN (FDMA and TDMA entries
 * for one identifier) resolves by the phase the message arrived in, whatever the stored control-channel type holds.
 * DSD_P25_CC_PHASE_NONE outside such a dispatch, and on any other thread. A Phase 1 LCW names none: it proves the phase
 * of the voice carrier it is heard on, not of the control channel it advertises, so it resolves by the sync and the
 * stored type as before.
 */
int p25_block_phase(void);

/**
 * @brief Name @p phase for one dispatch on this thread (anything but FDMA or TDMA names none).
 * @return The phase in force before, for p25_block_phase_leave(); nested scopes restore what they found.
 */
int p25_block_phase_enter(int phase);
void p25_block_phase_leave(int outer);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_BLOCK_PHASE_H */
