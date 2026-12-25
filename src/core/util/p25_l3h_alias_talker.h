// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Whose the P25 L3Harris talker aliases of a slot's call are (dsd_state::p25_l3h_alias_talker). */
#ifndef DSD_NEO_SRC_CORE_UTIL_P25_L3H_ALIAS_TALKER_H_
#define DSD_NEO_SRC_CORE_UTIL_P25_L3H_ALIAS_TALKER_H_

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <stdint.h>

/* Whether the call's talker was named after an alias began. */
enum {
    L3H_ALIAS_NOBODYS = -1,  /* never to be learned (p25_l3h_alias_phase1_state_t::named) */
    L3H_ALIAS_NOT_NAMED = 0, /* no: a Phase 1 alias that no voice user came into */
    L3H_ALIAS_NAMED = 1,     /* yes */
    L3H_ALIAS_WAITS = 2,     /* not yet: a whole Phase 2 alias, until a message names the talker */
};

/* The group or radio @p call is for, as a learned alias's row names it. */
uint32_t dsd_p25_l3h_alias_call_target(const dsd_call_snapshot* call);

/* Whether fragment set @p rx belongs to the transmission of @p call, the slot's call now (issue #1102): two calls of
 * the same source and group are two transmissions, and may be two radios'. A set no ACTIVE call has claimed yet (its
 * block 0 came before the call was observed) is claimed by the first one. What a withheld call says is never learned. */
int dsd_p25_l3h_alias_claim_fragments(p25_l3h_alias_phase1_state_t* rx, const dsd_call_snapshot* call);

/* An L3Harris alias heard for @p call: shown on it, unless the call's talker already has another one, and learned once
 * it is known to be the talker's (p25_l3h_alias_talker_t). @p complete 0: a Phase 1 alias whose later blocks are still
 * to come. @p named: L3H_ALIAS_*. Returns 1 when nothing more is to be done with it:
 * it was, or its source cannot be (never for a source that is no checked local address: a roaming radio named by its
 * home identity, dsd_call_state_source_learnable()). */
int dsd_p25_l3h_alias_apply(const dsd_opts* opts, dsd_state* state, uint8_t slot_idx, const dsd_call_snapshot* call,
                            const char* alias, int complete, int named);

#endif
