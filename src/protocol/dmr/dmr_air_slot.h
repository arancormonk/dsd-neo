// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The over-the-air slot a DMR packet-data diagnostic names. */
#ifndef DSD_NEO_PROTOCOL_DMR_AIR_SLOT_H
#define DSD_NEO_PROTOCOL_DMR_AIR_SLOT_H

#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/state.h>
#include <stdint.h>

#include "dsd-neo/core/state_fwd.h"

/* "Slot 1 - " or "Slot 2 - " when the reception proves which over-the-air slot lane @p lane carries
   (dsd_receive_identity_current()), else "": the single-slot decoder carries either slot on its one lane, and an inbound
   (MS-sourced) burst names none. Only the label: the slot's state stays indexed by the lane. */
static inline const char*
dmr_air_slot_prefix(const dsd_state* state, uint8_t lane) {
    dsd_receive_identity heard;
    dsd_receive_identity_current(state, state->lastsynctype, (int)(lane & 1U), &heard);
    if (heard.slot == 1U) {
        return "Slot 1 - ";
    }
    if (heard.slot == 2U) {
        return "Slot 2 - ";
    }
    return "";
}

#endif
