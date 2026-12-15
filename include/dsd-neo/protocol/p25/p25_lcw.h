// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief P25 Link Control Word (LCW) decoder interfaces.
 *
 * Declares the LCW decoder entrypoint implemented in the P25 protocol library
 * as a standalone API.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_LCW_H_
#define DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_LCW_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dsd_event_closing_call;
struct dsd_p25p1_unit_place;

/**
 * Decode an LCW carried by an active-call data unit such as LDU1.
 *
 * @p irrecoverable_errors is the RS decode's verdict: a nonzero count leaves
 * everything the link control names unchecked (no checked identity, no
 * checked position; issue #800), as a soft-erasure retry does.
 */
void p25_lcw(dsd_opts* opts, dsd_state* state, uint8_t lcw_bits[], uint8_t irrecoverable_errors);

/**
 * p25_lcw() for the link control of the LDU1 whose decoder was entered at @p entry
 * (dsd_state_p25p1_unit_place_now()). Only such a link control asks for a Source ID Extension or answers a request:
 * the extension is the next link control after a voice user that requires one, so it pairs only from the LDU1 one
 * superframe after the request's, read on the same stream with the LDU2 between them (issue #1062). Every link control
 * takes the waiting request, whether it answers it or not. A NULL @p entry decodes as p25_lcw().
 */
void p25_lcw_at(dsd_opts* opts, dsd_state* state, uint8_t lcw_bits[], uint8_t irrecoverable_errors,
                const struct dsd_p25p1_unit_place* entry);

/**
 * Decode an LCW carried by a TDULC terminator.
 *
 * Voice-user metadata is retained, but cannot emit a new voice-start event
 * after the terminator has ended the current transmission. @p closing is the
 * call open before the terminator's end ran, captured
 * (dsd_event_capture_closing_call()) just before it: a GPS link control in the
 * terminator belongs to that call only when the terminator ended it (its epoch
 * is @p ended_epoch), and otherwise to no call, not even one still open (issue
 * #800, spec N2). NULL when none was captured. The link control's other
 * talker lookups speak for the open P25 Phase 1 call, or for the ended one
 * whose epoch is @p ended_epoch: the call this TDULC ended, or the one the
 * TDULC it repeats ended (0: none). An older ended call the slot still holds is
 * not its call. @p irrecoverable_errors is the RS verdict, as for p25_lcw(). A TDULC ends the wait for a Source ID
 * Extension, and its own extension pairs with nothing: the call it would name has ended (issue #1062).
 */
void p25_lcw_from_tdulc(dsd_opts* opts, dsd_state* state, uint8_t lcw_bits[], uint8_t irrecoverable_errors,
                        const struct dsd_event_closing_call* closing, uint64_t ended_epoch);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_PROTOCOL_P25_P25_LCW_H_ */
