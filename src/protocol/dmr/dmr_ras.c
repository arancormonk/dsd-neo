// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief RAS (Restricted Access to System) on the DMR carrier: two signature bursts confirm it.
 *
 * A RAS system computes the CRC of its control and data bursts over a secret as well, so they fail the standard check;
 * the burst handler recognises one by its signature (dmr_ras_signature(): reserved bits set, a BPTC codeword within
 * the unique decoding radius, the standard check failed). One such burst can be noise; two on the same carrier confirm
 * that the carrier uses RAS, which the received identity shows (DSD_RXID_DMR_RAS). A signature burst whose keyed check
 * matched the default access key (dmr_ras_mac.h) counts the same, but only one that did not is what -F alone decodes:
 * the carrier's first such burst is kept beside the count (dsd_state::dmr_ras_unverified, DSD_RXID_DMR_RAS_UNVERIFIED),
 * and the advice to turn on -F rests on it. The evidence belongs to the carrier, so every carrier change clears it with the
 * indicator (dmr_ras_reset()).
 *
 * The same signatures, counted apart from that and only from base-station bursts, are the carrier's numbering
 * evidence (dmr_ras_numbering_evidence): the on-air RAS signature is Motorola's, and Capacity Max carriers show it, so
 * two of them let a checked serving-site message recognise its Tier III network as Capacity Max
 * (dmr_ras_numbering_recognise(), dmr_tiii_site.h). An observed heuristic, not a documented rule; the general RAS state
 * never reads this count, and clearing it never touches that state.
 *
 * The evidence is bound to the identity it was gathered under (a signature stamps the binding now), and every checked
 * Tier III code follows it there (dmr_ras_numbering_follows_site() before its note, dmr_ras_numbering_note_site()
 * after): the binding moves to the code's network and the epoch the note leaves only when nothing moved the epoch since
 * it was last stamped, the record held nothing contrary and the code names the bound network or none was bound yet;
 * any other checked code clears the evidence. So another site of the network keeps the count, and a return to the
 * network after another system came between never finds the old count.
 *
 * The evidence is bound to the stream timeline too (dsd_state::symbol_clock_epoch): a looped replay's next pass repeats
 * the same recorded bursts, so a signature on another timeline starts the count again at 1, and neither the recognition
 * nor a site note's re-stamp takes a count gathered on another one. A flush or a scan step moves the timeline as well.
 * The general RAS state keeps its own count across these.
 */

#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <stddef.h>
#include <stdint.h>

#include "dmr_tiii_site.h"

/* Signature bursts that confirm RAS on the carrier, and that the numbering evidence needs. */
#define DMR_RAS_CONFIRM_SIGNATURES 2U

/* Whether the burst being handled was read whole from this carrier: a burst of no carrier (read across a carrier
   boundary, or cut by an input interruption) is no evidence. */
static int
dmr_ras_burst_on_carrier(const dsd_state* state) {
    return state->input_interrupted == 0
           && !(state->frame_dispatch_active && dsd_state_frame_read_lost(state, state->frame_dispatch_carrier_seq));
}

/* A signature burst, @p verified when its keyed check matched the default access key. The count and the unverified
   observation share the one guard: a burst of no carrier is neither. */
static void
dmr_ras_note(dsd_state* state, int verified) {
    if (state == NULL || !dmr_ras_burst_on_carrier(state)) {
        return;
    }
    if (state->dmr_ras_signatures < DMR_RAS_CONFIRM_SIGNATURES) {
        state->dmr_ras_signatures++;
    }
    if (!verified) {
        state->dmr_ras_unverified = 1U;
    }
    if (state->dmr_ras_signatures >= DMR_RAS_CONFIRM_SIGNATURES) {
        /* Every signature after the confirmation notes it again: a record another family's frame replaced shows it
           once this carrier's next one arrives, the unverified part with it once one was heard. */
        if (state->dmr_ras_unverified != 0U) {
            dsd_rxid_note_dmr_ras_unverified(state);
        } else {
            dsd_rxid_note_dmr_ras(state);
        }
    }
}

void
dmr_ras_note_signature(dsd_state* state) {
    dmr_ras_note(state, 0);
}

void
dmr_ras_note_verified_signature(dsd_state* state) {
    dmr_ras_note(state, 1);
}

int
dmr_ras_confirmed(const dsd_state* state) {
    return state != NULL && state->dmr_ras_signatures >= DMR_RAS_CONFIRM_SIGNATURES;
}

int
dmr_ras_unverified_confirmed(const dsd_state* state) {
    return dmr_ras_confirmed(state) && state->dmr_ras_unverified != 0U;
}

void
dmr_ras_reset(dsd_state* state) {
    if (state == NULL) {
        return;
    }
    state->dmr_ras_signatures = 0U;
    state->dmr_ras_unverified = 0U;
    dmr_ras_numbering_reset(state);
    dsd_rxid_forget_dmr_ras(state);
}

void
dmr_ras_note_color_code(dsd_state* state, unsigned int color_code) {
    /* 16 is "not decoded" (a carrier boundary leaves it): the first code a carrier sends changes nothing. */
    if (state != NULL && state->dmr_color_code <= 15U && state->dmr_color_code != color_code) {
        dmr_ras_reset(state);
    }
}

/* What numbering evidence gathered now is bound to: the reception, the stream timeline, and the received identity's
   Tier III network and epoch. */
static void
dmr_ras_numbering_binding_now(const dsd_state* state, dmr_ras_numbering_evidence* now) {
    DSD_MEMSET(now, 0, sizeof(*now));
    now->has_net = (uint8_t)dsd_rxid_dmr_t3_network(state, &now->model, &now->net);
    now->epoch = state->rx_id.epoch;
    now->carrier_seq = state->carrier_seq;
    now->clock_epoch = state->symbol_clock_epoch;
}

/* Whether evidence gathered under @p held still belongs to the identity @p now names: the same reception and stream
   timeline, and the network it named, another site of it included (a network is Tier III's, so the trunking system is
   the same too). Evidence gathered while the record named no network belongs to the same identity (epoch) only: another
   trunking system, protocol or access code since moved the epoch, while the first Tier III code noted in it, the
   record's first network, keeps it. */
static int
dmr_ras_numbering_binding_holds(const dmr_ras_numbering_evidence* held, const dmr_ras_numbering_evidence* now) {
    if (held->carrier_seq != now->carrier_seq || held->clock_epoch != now->clock_epoch) {
        return 0;
    }
    if (held->has_net) {
        return now->has_net && now->model == held->model && now->net == held->net;
    }
    return held->epoch == now->epoch;
}

void
dmr_ras_note_numbering_signature(dsd_state* state) {
    if (state == NULL || !dmr_ras_burst_on_carrier(state)) {
        return;
    }
    /* The burst is noted before its CACH is handed over (dmr_cach()), so the stream timeline the last CACH was handed
       over on is the one the burst before this one ended on. A move since then (a flush, a looped replay's wrap, a scan
       step) may lie inside this burst, whose dibits may then come from two passes: it counts for nothing, fail-closed,
       and the evidence held starts over. */
    if (state->dmr_cach_epoch != state->symbol_clock_epoch) {
        dmr_ras_numbering_reset(state);
        return;
    }
    dmr_ras_numbering_evidence now;
    dmr_ras_numbering_binding_now(state, &now);
    dmr_ras_numbering_evidence* const held = &state->dmr_ras_numbering;
    uint8_t count = 0U;
    if (held->signatures != 0U && dmr_ras_numbering_binding_holds(held, &now)) {
        count = held->signatures;
    }
    *held = now; /* the binding follows the identity: a network named since, a site change within it */
    held->signatures = (uint8_t)(count < DMR_RAS_CONFIRM_SIGNATURES ? count + 1U : count);
}

void
dmr_ras_numbering_reset(dsd_state* state) {
    if (state != NULL) {
        DSD_MEMSET(&state->dmr_ras_numbering, 0, sizeof(state->dmr_ras_numbering));
    }
}

int
dmr_ras_numbering_follows_site(const dsd_state* state, uint16_t syscode) {
    if (state == NULL) {
        return 0;
    }
    const dmr_ras_numbering_evidence* const held = &state->dmr_ras_numbering;
    if (held->signatures == 0U || held->carrier_seq != state->carrier_seq
        || held->clock_epoch != state->symbol_clock_epoch || held->epoch != state->rx_id.epoch) {
        return 0;
    }
    const dmr_tiii_code code = dmr_tiii_decode_syscode(syscode);
    if (held->has_net && (held->model != code.model || held->net != code.net)) {
        return 0;
    }
    return !dsd_rxid_dmr_t3_capmax_contradicted(state, code.model, code.net);
}

void
dmr_ras_numbering_note_site(dsd_state* state, int follows, uint16_t syscode) {
    if (state == NULL) {
        return;
    }
    if (!follows) {
        dmr_ras_numbering_reset(state);
        return;
    }
    const dmr_tiii_code code = dmr_tiii_decode_syscode(syscode);
    dmr_ras_numbering_evidence* const held = &state->dmr_ras_numbering;
    held->has_net = 1U;
    held->model = code.model;
    held->net = code.net;
    held->epoch = state->rx_id.epoch;
}

int
dmr_ras_numbering_recognise(dsd_state* state, uint16_t syscode) {
    if (state == NULL || state->dmr_ras_numbering.signatures == 0U) {
        return 0;
    }
    const dmr_tiii_code code = dmr_tiii_decode_syscode(syscode);
    if (dsd_rxid_dmr_t3_capmax_contradicted(state, code.model, code.net)) {
        /* Another trunking system or network on the record: the evidence pairs with none of it. */
        dmr_ras_numbering_reset(state);
        return 0;
    }
    dmr_ras_numbering_evidence now;
    dmr_ras_numbering_binding_now(state, &now);
    if (!dmr_ras_numbering_binding_holds(&state->dmr_ras_numbering, &now)) {
        /* Gathered under another identity (another protocol came between, the record forgot the network it named):
           it never pairs with this one or a later one. */
        dmr_ras_numbering_reset(state);
        return 0;
    }
    if (state->dmr_ras_numbering.signatures < DMR_RAS_CONFIRM_SIGNATURES) {
        return 0;
    }
    dsd_rxid_note_dmr_t3_capmax_unchecked(state, code.model, code.net);
    return dsd_rxid_dmr_t3_is_capmax(state, code.model, code.net);
}
