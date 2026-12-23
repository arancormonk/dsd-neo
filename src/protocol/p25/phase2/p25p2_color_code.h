// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#ifndef DSD_NEO_SRC_PROTOCOL_P25_PHASE2_P25P2_COLOR_CODE_H_
#define DSD_NEO_SRC_PROTOCOL_P25_PHASE2_P25P2_COLOR_CODE_H_

#include <dsd-neo/core/state.h>
#include <dsd-neo/protocol/p25/p25p1_nid_verdict.h>
#include <stddef.h>
#include "dsd-neo/core/state_fwd.h"

/* Whether the MAC PDU being dispatched names another system by the color code @p color_code its MAC_END_PTT or MAC
 * Release carries (TIA-102.BBAD-A 4.10: co-channel rejection by an invalid color code in MAC PDUs that are not
 * scrambled). Only an unscrambled PDU is judged, since scrambling rejects a co-channel burst by itself, and only against
 * a proven reference: p2_cc while p2_cc_verified holds and p2_cc is usable. A color code of 0x000 or 0xFFF names none. */
static inline int
p25p2_mac_color_code_foreign(const dsd_state* state, int color_code) {
    return state != NULL && state->p2_mac_scrambled == 0U && state->p2_cc_verified != 0U && state->p2_cc >= 0x001ULL
           && state->p2_cc <= 0xFFEULL && p25p1_nid_nac_usable(color_code)
           && (unsigned long long)color_code != state->p2_cc;
}

#endif /* DSD_NEO_SRC_PROTOCOL_P25_PHASE2_P25P2_COLOR_CODE_H_ */
