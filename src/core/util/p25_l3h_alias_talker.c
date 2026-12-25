// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "p25_l3h_alias_talker.h"
#include <dsd-neo/core/alias_learn.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/embedded_alias.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void
l3h_alias_append_policy_row(const dsd_opts* opts, dsd_state* state, uint32_t tsrc, uint32_t ttg, const char* alias) {
    char metadata[160];
    DSD_SNPRINTF(metadata, sizeof(metadata), "TG:%d,SYS:%03llX,RFSS:%lld,SITE:%lld,Harris", ttg, state->p2_sysid,
                 state->p2_rfssid, state->p2_siteid);
    (void)dsd_alias_learn_radio(opts, state, NULL, tsrc, alias, metadata);
}

int
dsd_p25_l3h_alias_claim_fragments(p25_l3h_alias_phase1_state_t* rx, const dsd_call_snapshot* call) {
    const uint64_t transmission = dsd_call_snapshot_transmission(call);
    if (rx->transmission == 0U && call->phase == DSD_CALL_PHASE_ACTIVE) {
        rx->transmission = transmission;
    }
    if (dsd_call_snapshot_withheld(call)) {
        rx->named = L3H_ALIAS_NOBODYS;
    }
    return rx->transmission == 0U || rx->transmission == transmission;
}

/* The slot's record of whose the L3Harris aliases of @p call are, started anew for another transmission, source or
 * reception (one call can go on when its carrier names another system). */
static p25_l3h_alias_talker_t*
l3h_alias_talker_for(dsd_state* state, uint8_t slot_idx, const dsd_call_snapshot* call) {
    p25_l3h_alias_talker_t* rec = &state->p25_l3h_alias_talker[slot_idx];
    const uint64_t transmission = dsd_call_snapshot_transmission(call);
    const uint64_t rx_gen = dsd_state_reception_generation(state);
    if (rec->transmission != transmission || rec->rx_gen != rx_gen || (uint64_t)rec->source != call->ota_source_id) {
        DSD_MEMSET(rec, 0, sizeof(*rec));
        rec->transmission = transmission;
        rec->rx_gen = rx_gen;
        rec->source = (uint32_t)call->ota_source_id;
    }
    return rec;
}

uint32_t
dsd_p25_l3h_alias_call_target(const dsd_call_snapshot* call) {
    const uint64_t target = call->policy_target_id != 0U ? call->policy_target_id : call->ota_target_id;
    return target <= UINT32_MAX ? (uint32_t)target : 0U;
}

static void
l3h_alias_learn(const dsd_opts* opts, dsd_state* state, const dsd_call_snapshot* call, const char* alias) {
    // The Duke Energy system may relay two src values, may be a good idea to pick one and stick with it
    l3h_alias_append_policy_row(opts, state, (uint32_t)call->ota_source_id, dsd_p25_l3h_alias_call_target(call), alias);
}

/* A whole alias: the talker's when the talker was named after it began, or waiting for that; whatever it is, the one that
 * waited before it is superseded. */
static void
l3h_alias_note_heard(p25_l3h_alias_talker_t* rec, const char* alias, int named) {
    rec->pending[0] = '\0';
    if (named == L3H_ALIAS_NAMED) {
        DSD_SNPRINTF(rec->confirmed, sizeof(rec->confirmed), "%s", alias);
    } else if (named == L3H_ALIAS_WAITS) {
        DSD_SNPRINTF(rec->pending, sizeof(rec->pending), "%s", alias);
    }
}

/* Whether the receive policy withholds @p call, as it stands now: a call that just opened has no verdict of its own yet. */
static int
l3h_alias_call_withheld(const dsd_opts* opts, const dsd_state* state, uint8_t slot_idx, const dsd_call_snapshot* call) {
    return dsd_call_snapshot_withheld(call)
           || (opts != NULL && !dsd_receive_allows(opts, state, call->protocol, slot_idx));
}

int
dsd_p25_l3h_alias_apply(const dsd_opts* opts, dsd_state* state, uint8_t slot_idx, const dsd_call_snapshot* call,
                        const char* alias, int complete, int named) {
    p25_l3h_alias_talker_t* rec = l3h_alias_talker_for(state, slot_idx, call);
    const int withheld = l3h_alias_call_withheld(opts, state, slot_idx, call);
    const int learnable = !withheld && dsd_call_state_source_learnable(state, call);
    if (rec->confirmed[0] == '\0' && complete) {
        l3h_alias_note_heard(rec, alias, learnable ? named : L3H_ALIAS_NOBODYS);
    }
    if (rec->confirmed[0] == '\0') {
        (void)dsd_event_enrich_alias_ex(opts, state, slot_idx, DSD_SYNC_P25P1_POS, call->epoch, alias);
        return complete && !withheld && (named == L3H_ALIAS_NOBODYS || !learnable);
    }
    /* A Phase 1 alias whose later blocks are still to come is the call's when it begins like it. */
    const int same = complete ? strcmp(rec->confirmed, alias) == 0 : strncmp(rec->confirmed, alias, strlen(alias)) == 0;
    if (!same) {
        DSD_FPRINTF(stderr, " (not the talker's alias; not applied)");
        return 0;
    }
    if (complete && learnable && named != L3H_ALIAS_NOBODYS) {
        l3h_alias_learn(opts, state, call, rec->confirmed);
    }
    (void)dsd_event_enrich_alias_ex(opts, state, slot_idx, DSD_SYNC_P25P1_POS, call->epoch, rec->confirmed);
    return complete && !withheld;
}

/* A checked voice user of @p call names its talker: the Phase 1 blocks heard for that source since their block 0 are
 * the talker's, and blocks heard for another radio go. */
static void
l3h_alias_phase1_note_named(dsd_state* state, uint8_t slot, const dsd_call_snapshot* call) {
    p25_l3h_alias_phase1_state_t* rx = &state->p25_l3h_alias_phase1[slot];
    if ((rx->mask & 0x01U) == 0U) {
        return;
    }
    if ((uint64_t)rx->src != call->ota_source_id || !dsd_p25_l3h_alias_claim_fragments(rx, call)) {
        DSD_MEMSET(rx, 0, sizeof(*rx));
    } else if (rx->named == L3H_ALIAS_NOT_NAMED) {
        rx->named = L3H_ALIAS_NAMED;
    }
}

void
dsd_p25_l3h_alias_talker_named(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint32_t source) {
    if (!state || slot > 1U) {
        return;
    }
    char* const pending = state->p25_l3h_alias_talker[slot].pending;
    char alias[sizeof(state->p25_l3h_alias_talker[slot].pending)];
    DSD_MEMCPY(alias, pending, sizeof(alias));
    dsd_call_snapshot call;
    if (source == 0U || dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_P25(call.protocol) || call.ota_source_id != (uint64_t)source) {
        pending[0] = '\0';
        return;
    }
    l3h_alias_phase1_note_named(state, slot, &call);
    (void)l3h_alias_talker_for(state, slot, &call); /* an alias that waited in another call or reception goes */
    const int waited = pending[0] != '\0';
    pending[0] = '\0';
    if (waited) {
        (void)dsd_p25_l3h_alias_apply(opts, state, slot, &call, alias, /*complete*/ 1, L3H_ALIAS_NAMED);
    }
}
