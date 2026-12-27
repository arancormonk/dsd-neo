// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*-------------------------------------------------------------------------------
 * p25_lcw.c
 * P25p1 Link Control Word Decoding
 *
 * LWVMOBILE
 * 2023-05 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>

#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/embedded_alias.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/p25_patch_policy.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/position_attribution.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/protocol/p25/p25_callsign.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_lcw.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <dsd-neo/runtime/unicode.h>
#include <stdint.h>
#include <stdio.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25_cc_update.h"
#include "p25_heard_tg.h"
#include "p25_trunk_sm_internal.h"
#include "p25_unit_activity.h"
#include "phase1/p25p1_current_call.h"
#include "phase1/p25p1_sidext.h"

static void
p25_lcw_publish_activity(dsd_state* state, uint8_t index, dsd_call_kind kind, uint64_t target, uint64_t source,
                         uint16_t channel, const char* notice) {
    dsd_call_observation observation = {
        .protocol = state->lastsynctype,
        .slot = index & 1U,
        .kind = kind,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
        .channel = channel,
        .frequency_hz = dsd_state_trunk_chan_valid(channel) ? state->trunk_chan_map[channel] : 0,
    };
    (void)dsd_recent_activity_publish(state, index, &observation, notice, 0U);
}

static inline int
p25_lcw_signed_offset_units(int sign_bit, int raw_offset) {
    return sign_bit ? raw_offset : -raw_offset;
}

static void
p25_lcw_store_fdma_iden(const dsd_opts* opts, dsd_state* state, int iden, long int base_freq, int chan_spac,
                        int trans_off, uint8_t bw_vu, uint8_t flags) {
    if (!state || iden < 0 || iden >= 16) {
        return;
    }
    if (!dsd_p25_iden_params_usable(base_freq, chan_spac)) {
        DSD_FPRINTF(stderr, " (unusable; not applied)");
        return;
    }
    if (dsd_state_p25_iden_tdma_applies(state, iden)) {
        DSD_FPRINTF(stderr, "; TDMA identifier, kept");
        return;
    }

    p25_invalidate_chan_map_for_iden(state, iden);

    p25_iden_entry_t* e = &state->p25_iden_fdma[iden];
    const int provenance_applies =
        (e->wacn == 0ULL && e->sysid == 0ULL) || (e->wacn == state->p2_wacn && e->sysid == state->p2_sysid);
    if (!e->populated || (e->flags & P25_IDEN_F_UNTYPED) || !provenance_applies) {
        flags |= P25_IDEN_F_UNTYPED;
        e->chan_type = 1;
    }
    e->flags = flags;
    e->base_freq = base_freq;
    e->chan_spac = chan_spac;
    e->trans_off = trans_off;
    e->bw_vu = bw_vu;
    e->trust = (state->p25_cc_freq != 0 && opts && opts->trunk_is_tuned == 0) ? 2 : 1;
    e->populated = 1;
    e->wacn = state->p2_wacn;
    e->sysid = state->p2_sysid;
    e->rfss = state->p2_rfssid;
    e->site = state->p2_siteid;
    state->p25_chan_tdma_explicit[iden] |= 1;
    p25_resolve_pending_announcements(opts, state);
}

//new p25_lcw function here -- TIA-102.AABF-D LCW Format Messages (if anybody wants to fill the rest out)
typedef struct p25_lcw_ctx {
    dsd_opts* opts;
    dsd_state* state;
    uint8_t* bits;
    uint8_t lc_format;
    uint8_t lc_opcode;
    uint8_t lc_mfid;
    uint8_t lc_svcopt;
    uint8_t lc_pf;
    uint8_t lc_sf;
    uint8_t allow_voice_start;
    uint8_t lc_hard; /* the link control passed a hard RS decode (not a soft-erasure retry; spec 2.20) */
    /* The voice user names its source field as a checked literal 0 (p25_lcw_voice_user_source_zero(), issue #1036). */
    uint8_t source_zero_checked;
    /* 1 for a voice user that carries no source field by design (LCO $06, issue #1041): p25_sm_event_t::source_absent. */
    uint8_t source_absent;
    int is_standard_mfid;
    const dsd_event_closing_call* closing; /* the call the TDULC carrying this LC ended; NULL otherwise */
    uint64_t ended_epoch;                  /* TDULC: the call it ended, or whose end it repeats (0: none) */
    const dsd_p25p1_unit_place* entry;     /* where the LDU1 carrying this LC was entered; NULL otherwise */
    dsd_p25p1_sidext_request sidext;       /* the Source ID Extension request this LC took (issue #1062) */
} p25_lcw_ctx;

/* Whether a site or system broadcast, or a unit message, in this link control is applied: only one that passed a hard
   RS decode is (the CRC/FEC rule; link control has no CRC of its own). One recovered by the soft-erasure retry, which
   passes far more random input than a hard decode, still prints its fields, and says after them that nothing was kept:
   no neighbor or parked announcement (issue #1136), site, system, identifier, channel map row, service or activity row.
   Call it after the fields are printed and before the first lookup or store. */
static int
p25_lcw_checked(const p25_lcw_ctx* ctx) {
    if (ctx->lc_hard) {
        return 1;
    }
    DSD_FPRINTF(stderr, " (%s; not applied)", ctx->state->p25_p1_lcw_soft ? "soft decode" : "FEC failed");
    return 0;
}

typedef void (*p25_lcw_handler_fn)(p25_lcw_ctx* ctx);

typedef struct p25_lcw_handler_entry {
    uint8_t key;
    p25_lcw_handler_fn fn;
} p25_lcw_handler_entry;

/* The first bit of the service options octet (TIA-102.AABF-D §7.3): octet 2 in $00, $03, $44, $46 and $4A (§7.3.29:
 * octet 1 is Reserved and S there), octet 1 in the Unit to Unit Answer Request $45 (§7.3.5: octet 2 is Reserved and
 * S). A format without the octet reads octet 2, which only the unknown format's printout shows. */
static int
p25_lcw_service_options_bit(uint8_t lc_format) {
    return lc_format == 0x45 ? 8 : 16;
}

static int
p25_lcw_format_has_service_options(uint8_t lc_format) {
    switch (lc_format) {
        case 0x4A:
        case 0x46:
        case 0x45:
        case 0x44:
        case 0x03:
        case 0x00: return 1;
        default: return 0;
    }
}

static void
p25_lcw_print_service_options(const p25_lcw_ctx* ctx) {
    if (ctx->lc_svcopt & 0x80) {
        DSD_FPRINTF(stderr, " Emergency");
    }
    if (ctx->lc_svcopt & 0x40) {
        DSD_FPRINTF(stderr, " Encrypted");
    }

    if (ctx->opts->payload == 1) {
        if (ctx->lc_svcopt & 0x20) {
            DSD_FPRINTF(stderr, " Duplex");
        }
        if (ctx->lc_svcopt & 0x10) {
            DSD_FPRINTF(stderr, " Packet");
        } else {
            DSD_FPRINTF(stderr, " Circuit");
        }
        if (ctx->lc_svcopt & 0x8) {
            DSD_FPRINTF(stderr, " R");
        }
        DSD_FPRINTF(stderr, " Priority %d", ctx->lc_svcopt & 0x7);
    }
}

static void
p25_lcw_mark_encrypted_voice_pending(p25_lcw_ctx* ctx, int talkgroup, int allow_regroup_clear_override) {
    if (!ctx || !ctx->opts || !ctx->state || (ctx->lc_svcopt & 0x40) == 0) {
        return;
    }
    if (allow_regroup_clear_override && talkgroup > 0
        && (p25_patch_tg_key_is_clear(ctx->state, talkgroup) || p25_patch_sg_key_is_clear(ctx->state, talkgroup))) {
        // An identity-bearing follow-up starts a clean crypto epoch and closes
        // its media gate. KEY=0 is already authoritative clear classification,
        // so reopen the Phase 1 gate immediately for this transmission.
        ctx->state->p25_p2_audio_allowed[0] = 1;
        return;
    }
    p25_sm_emit_crypto_pending(ctx->opts, ctx->state, 0);
}

/* The call a GPS link control belongs to (issue #800, spec N2): from a TDULC, only the call that TDULC ended, captured
 * just before its end (p25p1_tdulc.c); from an LDU1, slot 0's ACTIVE Phase 1 call. Never an ended call otherwise. */
typedef struct {
    dsd_position_attribution_call view;    /* open 0: no call */
    const dsd_event_closing_call* closing; /* the terminator's closing call when bound to it */
} p25_lcw_gps_call;

static void
p25_lcw_gps_call_get(const p25_lcw_ctx* ctx, p25_lcw_gps_call* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!ctx->allow_voice_start) {
        /* A TDULC binds its call only when it ended the call it captured (ctx->ended_epoch is that call's). A TDULC the
           trunk state machine declined to end (a header opened the call, no voice frame followed) leaves its call
           open, and its link control is not shown to be that call's: no call, and no fallback to the open one. A
           repeat of the end captures nothing. */
        if (ctx->ended_epoch != 0U && ctx->closing != NULL && ctx->closing->epoch == ctx->ended_epoch
            && dsd_position_attribution_call_from_closing(ctx->closing, &out->view)) {
            out->closing = ctx->closing;
        }
        return;
    }
    /* Only a P25 Phase 1 call: another protocol's call still open on the slot is not the one this link control
       rides on. */
    if (!dsd_position_attribution_call_from_slot(ctx->state, 0U, &out->view)
        || !DSD_SYNC_IS_P25P1(out->view.protocol)) {
        DSD_MEMSET(&out->view, 0, sizeof(out->view));
    }
}

/* The P25 Phase 1 call a link control naming a full SUID speaks for: slot 0's open call (an LDU1), or the call the
 * TDULC carrying it ended (ctx->ended_epoch). */
static int
p25_lcw_suid_call(const p25_lcw_ctx* ctx, dsd_call_snapshot* call) {
    if (ctx->allow_voice_start) {
        /* Slot 0's open call, or, between a sync loss and the reacquire that may follow, the call the loss ended: a
           reacquire continues its transmission (issue #1062). */
        return p25p1_current_call(ctx->state, call)
               || (p25p1_open_or_ended_call(ctx->state, call) && call->phase == DSD_CALL_PHASE_ENDED
                   && dsd_call_snapshot_may_reacquire(call, dsd_decode_now_mono_s()));
    }
    /* A TDULC that ended no call speaks for none, not for a call left open (issue #1062). */
    return ctx->ended_epoch != 0U && dsd_call_state_get(ctx->state, 0U, call) > 0 && call->epoch == ctx->ended_epoch
           && DSD_SYNC_IS_P25P1(call->protocol);
}

/* Whether the transmission this link control speaks for (p25_lcw_suid_call()) has its talker in doubt
 * (dsd_state::p25_p1_doubt_transmission): nothing is assembled from parts on it. */
static int
p25_lcw_talker_in_doubt(const p25_lcw_ctx* ctx) {
    dsd_call_snapshot call;
    return ctx->state->p25_p1_doubt_transmission != 0U && p25_lcw_suid_call(ctx, &call)
           && dsd_call_snapshot_transmission(&call) == ctx->state->p25_p1_doubt_transmission;
}

/* Whether slot 0's P25 Phase 1 call, open or the ended one it retains, has its talker in doubt: the Motorola alias
 * assembler binds a header or block to that retained call even from a TDULC that ended none. */
static int
p25_lcw_retained_call_in_doubt(const p25_lcw_ctx* ctx) {
    dsd_call_snapshot call;
    return ctx->state->p25_p1_doubt_transmission != 0U && p25p1_open_or_ended_call(ctx->state, &call)
           && dsd_call_snapshot_transmission(&call) == ctx->state->p25_p1_doubt_transmission;
}

/* The voice-user evidence (issue #800, spec 2.2): p25_p1_lc_attribution, the record of who a later GPS link control
 * of the call names. A hard-decoded voice user naming a radio by a complete local address records it once the call
 * (the one p25_lcw_gps_call_get() names: from a TDULC the call it ended, from an LDU1 slot 0's ACTIVE Phase 1 call) carries exactly
 * this target and source. Fail closed: any other voice user takes the record away unless it only repeats the record's
 * own source by a soft decode. That is one naming a special address in its source field (p25_source_id_is_subscriber():
 * no radio), a source that is not a complete local address (@p source_local 0: the Source ID Extension Required flag,
 * or LCO $4A), another radio by a soft decode, or a radio the call does not hold, whether or not the call keeps its
 * earlier talker for display. A source of 0 with @p source_local omits the field and leaves the record, as the trunk
 * state machine reads it. */
static void
p25_lcw_note_checked_identity(p25_lcw_ctx* ctx, uint32_t target, uint32_t source, uint8_t group, int source_local) {
    dsd_position_attribution* evidence = &ctx->state->p25_p1_lc_attribution;
    /* A transmission whose talker is in doubt names no sender for a position (issue #1062). */
    if (p25_lcw_talker_in_doubt(ctx)) {
        dsd_position_attribution_clear(evidence);
        return;
    }
    if (source == 0U && source_local) {
        return;
    }
    const int names_radio = source_local && p25_source_id_is_subscriber(source);
    if (names_radio && ctx->lc_hard) {
        p25_lcw_gps_call call;
        p25_lcw_gps_call_get(ctx, &call);
        if (call.view.open && call.view.target == (uint64_t)target
            && dsd_position_attribution_learn(ctx->state, &call.view, source, target, group,
                                              DSD_POSITION_ATTRIBUTION_BIND_EPOCH, evidence)) {
            return;
        }
    } else if (names_radio && evidence->call_epoch != 0U && source == evidence->source) {
        return;
    }
    dsd_position_attribution_clear(evidence);
}

/* A link control reaches the trunk state machine with its identity checked only when it was hard-decoded (spec 2.20); a
 * soft-erasure retry also succeeds, but its identity stays unchecked. The identity it names reaches the
 * trunk state machine with the verdict of that decode (spec 2.19), and a source that is not a complete local address
 * (@p source_local 0: Source ID Extension Required, LCO $4A) as p25_sm_event_t::source_nonlocal, never checked. */
static int
p25_lcw_emit_voice_user(p25_lcw_ctx* ctx, int tg, int dst, uint32_t source, int is_group, int source_local) {
    p25_sm_event_t ev = p25_sm_ev_active_call(0, tg, dst, (int)source, is_group, ctx->lc_svcopt);
    ev.identity_checked = ctx->lc_hard ? P25_SM_IDENTITY_CHECKED_ALL : 0U;
    ev.source_nonlocal = (uint8_t)(source_local ? 0U : 1U);
    ev.source_zero_checked = ctx->source_zero_checked;
    ev.source_absent = ctx->source_absent;
    return p25_sm_emit_voice_start(ctx->opts, ctx->state, &ev);
}

/* Whether a standard voice user names its source field as a checked literal 0 (issue #1036): the complete format $00
 * (Group Voice Channel User, S=0) or $03 (Unit to Unit Voice Channel User), so PF=0 and SF=0 with an explicit MFID $00
 * (TIA-102.AABF-D §§7.3.1, 7.3.3), from a hard RS decode (lc_hard), with a nonzero target and the field 0. "No unit"
 * as the field reads (AABF-D §8): the trunk state machine's conventional publication alone may give it to the call
 * (p25_sm_event_t::source_zero_checked). The caller has already ruled out S=1. */
static uint8_t
p25_lcw_voice_user_source_zero(const p25_lcw_ctx* ctx, uint32_t target, uint32_t source) {
    return (uint8_t)((ctx->lc_format == 0x00U || ctx->lc_format == 0x03U) && ctx->lc_mfid == 0x00U && ctx->lc_pf == 0U
                     && ctx->lc_sf == 0U && ctx->lc_hard != 0U && target != 0U && source == 0U);
}

/* Whether @p call, slot 0's open Phase 1 call after a voice user's accepted start (NULL: none), is the voice user's own:
 * of its @p kind, with its nonzero @p target. A start the trunk state machine accepted may still publish no call (a
 * conventional voice user naming target 0 publishes none), leaving another call open. */
static int
p25_lcw_call_is_voice_users(const dsd_call_snapshot* call, dsd_call_kind kind, uint32_t target) {
    return call != NULL && target != 0U && call->kind == kind && call->ota_target_id == (uint64_t)target;
}

/* Whether this link control's S bit is the one TIA-102.AABF-D defines (§7.3.1, §7.3.29): a standard format with
 * explicit MFID $00, an implicit-MFID format (SF=1), or Motorola's LCGRGR (MFID $90), which copies $00's layout. MFID
 * $01, which the standard dispatch also takes, defines no S bit. */
static int
p25_lcw_defines_source_extension(const p25_lcw_ctx* ctx) {
    return ctx->lc_sf == 1U || ctx->lc_mfid == 0x00U || ctx->lc_mfid == 0x90U;
}

/* The radio a voice user that left its own call @p call open names, for comparing how it was named (issue #1062): its
 * source when that names a radio; with no source (working address 0) but needing a Source ID Extension, the radio the
 * call kept, which it now names as another system's; otherwise none. Only a link control whose S bit is defined
 * (p25_lcw_defines_source_extension()) says how it named it. */
static uint32_t
p25_lcw_voice_user_names(const p25_lcw_ctx* ctx, const dsd_call_snapshot* call, uint32_t source, int source_local) {
    if (!p25_lcw_defines_source_extension(ctx)) {
        return 0U;
    }
    if (p25_source_id_is_subscriber(source)) {
        return source;
    }
    if (source == 0U && !source_local && call->ota_source_id <= UINT32_MAX
        && p25_source_id_is_subscriber(call->ota_source_id)) {
        return (uint32_t)call->ota_source_id;
    }
    return 0U;
}

/* Records that the radio @p named was last named on the transmission of @p call as a local address (@p local 1) or as
 * one needing a Source ID Extension (0); returns whether the transmission's earlier voice users named it the other way,
 * which makes it another radio with the same number. */
static int
p25_lcw_note_locality(dsd_state* state, const dsd_call_snapshot* call, uint32_t named, uint8_t local) {
    const uint64_t transmission = dsd_call_snapshot_transmission(call);
    const int flipped = state->p25_p1_voice_user_source == named
                        && state->p25_p1_voice_user_transmission == transmission
                        && state->p25_p1_voice_user_local != local;
    state->p25_p1_voice_user_source = named;
    state->p25_p1_voice_user_transmission = transmission;
    state->p25_p1_voice_user_local = local;
    return flipped;
}

/* The call transmission @p transmission showed two radios under one call (dsd_state::p25_p1_doubt_transmission, issue
 * #1062): its live position and what is being assembled from parts go (an L3Harris GPS Part A waiting for its Part B,
 * L3Harris alias fragments, Motorola alias blocks), and for the rest of the transmission nothing more is. */
static void
p25_lcw_doubt_talker(dsd_state* state, const dsd_call_snapshot* call) {
    const uint64_t transmission = dsd_call_snapshot_transmission(call);
    if (transmission == 0U) {
        return;
    }
    state->p25_p1_doubt_transmission = transmission;
    /* Fail closed for attribution: the call is marked (dsd_call_snapshot::source_doubted, carried through a sync-loss
       reacquire), so no alias is learned and no position attributed for its talker whatever later voice users, grant
       repeats or a reacquire say; the talker loses its checked verdict and its voice-user evidence now. */
    (void)dsd_call_state_note_source_doubt(state, 0U, call->epoch, 1);
    dsd_position_attribution_clear(&state->p25_p1_lc_attribution);
    if ((call->kind == DSD_CALL_KIND_GROUP_VOICE || call->kind == DSD_CALL_KIND_PRIVATE_VOICE)
        && call->ota_target_id != 0U && call->ota_target_id <= UINT32_MAX) {
        p25_sm_withdraw_call_source(state, 0, (uint32_t)call->ota_target_id, call->kind == DSD_CALL_KIND_GROUP_VOICE);
    }
    dsd_p25_live_position_clear(&state->p25_live_position[0]);
    DSD_MEMSET(&state->p25_p1_harris_part_a, 0, sizeof(state->p25_p1_harris_part_a));
    dsd_p25_l3h_alias_break(state, 0U);
    dsd_p25_l3h_alias_forget_talker(state, 0U);
    DSD_MEMSET(&state->p25_apx_alias_rx[0], 0, sizeof(state->p25_apx_alias_rx[0]));
    p25p1_forget_soft_id_alias(state);
}

/* How the voice user that left its own call @p call open named its radio (issue #1062): the radio's locality
 * (p25_lcw_note_locality()). Returns whether the same number was named the other way before on the transmission. Only
 * a link control whose S bit is defined says it (p25_lcw_voice_user_names()). */
static int
p25_lcw_note_voice_user_naming(const p25_lcw_ctx* ctx, const dsd_call_snapshot* call, uint32_t source,
                               int source_local) {
    dsd_state* state = ctx->state;
    const uint32_t named = p25_lcw_voice_user_names(ctx, call, source, source_local);
    return named != 0U && p25_lcw_note_locality(state, call, named, (uint8_t)(source_local != 0));
}

/* The same number switched between a local address and one needing a Source ID Extension on @p call: another radio,
 * though the call goes on (issue #1062). The transmission's talker is in doubt (p25_lcw_doubt_talker()), and the alias
 * staged on the call's history row goes, as the live alias does. */
static void
p25_lcw_forget_other_radio(const p25_lcw_ctx* ctx, const dsd_call_snapshot* call) {
    p25_lcw_doubt_talker(ctx->state, call);
    (void)dsd_event_withdraw_alias(ctx->opts, ctx->state, 0U, DSD_SYNC_P25P1_POS, call->epoch);
}

/* A talker alias belongs to its call. The voice user repeats in every LDU1 of a transmission while the alias is sent
 * in pieces across the superframes after it, so a voice user that goes on with (@p accepted) the open call the alias
 * was published for, under the reception it was published under (dsd_state::generic_talker_alias_epoch, _rx_gen),
 * naming that call's own talker the way the call's earlier voice users did, keeps it: dropping it at every LDU1 made the
 * alias flash on and off. Anything else drops it: a new call or talker, a start the trunk state machine declined, a
 * TDULC, another system named on the carrier, no source or a special address (a telephone interconnect, a dispatcher),
 * the same number switching between a local address and one needing a Source ID Extension (another system's radio),
 * an alias from an earlier call or set outside call enrichment. Only a voice user whose start left its own call open
 * (@p kind, @p target: p25_lcw_call_is_voice_users()) records how it named its source, or compares it with the call's
 * earlier voice users: one that published no call says nothing of the call that is open. */
static void
p25_lcw_drop_alias_unless_continued(const p25_lcw_ctx* ctx, const dsd_call_snapshot* call, int accepted,
                                    uint32_t source, int source_local, dsd_call_kind kind, uint32_t target) {
    dsd_state* state = ctx->state;
    const int open = call != NULL;
    const int own = accepted && p25_lcw_call_is_voice_users(call, kind, target);
    const uint64_t rx_gen = dsd_state_reception_generation(state);
    const int locality_flipped = own && p25_lcw_note_voice_user_naming(ctx, call, source, source_local);
    if (!accepted || !open || !p25_source_id_is_subscriber(source) || locality_flipped || call->ota_source_id != source
        || call->epoch != state->generic_talker_alias_epoch[0] || state->generic_talker_alias_rx_gen[0] != rx_gen) {
        state->generic_talker_alias[0][0] = '\0';
    }
    if (locality_flipped) {
        p25_lcw_forget_other_radio(ctx, call);
    }
    if (own && ctx->lc_hard && source_local && p25_source_id_is_subscriber(source)) {
        dsd_p25_l3h_alias_talker_named(ctx->opts, state, 0U, source);
    }
}

/* Whether the encrypted service option of a voice user whose start was accepted speaks for slot 0: under a trunk
 * assignment the tuned channel's traffic is the assignment's; otherwise only when the start left the voice user's own
 * call open. A start that published none must not mark the crypto of another call that is open pending, which mutes
 * it (issue #1062). */
static int
p25_lcw_start_speaks_for_slot(const dsd_call_snapshot* call, dsd_call_kind kind, uint32_t target) {
    return p25_sm_get_ctx()->state == P25_SM_TUNED || p25_lcw_call_is_voice_users(call, kind, target);
}

/* Whether @p call has no source a Source ID Extension could replace: none at all, neither a checked literal 0 (issue
 * #1036) nor a call that has no source field by design (issue #1041), either of which a source would end. Under a trunk
 * assignment the assignment must have none either: one it kept (a grant's talker, or one held across a fade) is the
 * call's talker as far as the trunk state machine knows, and the extension never replaces it; and an assignment that is
 * a telephone call (whose mark the canonical call may have lost to a fade) has no talker to fill. */
static int
p25_lcw_call_source_fillable(const dsd_call_snapshot* call) {
    const p25_sm_ctx_t* sm = p25_sm_get_ctx();
    if (sm->state == P25_SM_TUNED && (sm->slots[0].src != 0 || sm->slots[0].source_absent != 0U)) {
        return 0;
    }
    return call->ota_source_id == 0U && call->source_zero_checked == 0U && call->source_absent == 0U;
}

/* A voice user that requires a Source ID Extension (TIA-102.AABF-D §7.3.1 S=1, §7.3.29; @p source_local 0) asks for it
 * (dsd_state::p25_p1_sidext) when the extension could tell anything: decoded hard from an LDU1 whose stream still holds,
 * its accepted start left its own call (@p call) open with no source. Any other voice user asks for nothing; the
 * request this link control took was dropped on its way in. */
static void
p25_lcw_request_source_extension(const p25_lcw_ctx* ctx, const dsd_call_snapshot* call, dsd_call_kind kind,
                                 uint32_t target, uint32_t source, int source_local) {
    /* Only a voice user that named no source (working address 0, "unassigned or unknown") leaves one to fill: a special
       address is no radio, and no extension names one for it. */
    if (source_local || source != 0U || ctx->entry == NULL || !ctx->lc_hard || !p25_lcw_defines_source_extension(ctx)
        || !p25_lcw_call_is_voice_users(call, kind, target) || !p25_lcw_call_source_fillable(call)
        || !p25p1_sidext_stream_holds(ctx->state, ctx->entry)) {
        return;
    }
    dsd_p25p1_sidext_request* req = &ctx->state->p25_p1_sidext;
    req->call_epoch = call->epoch;
    req->target = target;
    req->kind = (uint8_t)kind;
    req->ldu2_seen = 0U;
    req->place = *ctx->entry;
}

static int
p25_lcw_accept_private_voice_user(p25_lcw_ctx* ctx, uint32_t target, uint32_t source, int source_local) {
    ctx->state->dmr_so = ctx->lc_svcopt;

    const int accepted =
        ctx->allow_voice_start && p25_lcw_emit_voice_user(ctx, 0, (int)target, source, 0, source_local);
    dsd_call_snapshot call;
    const int open = p25p1_current_call(ctx->state, &call);
    p25_lcw_drop_alias_unless_continued(ctx, open ? &call : NULL, accepted, source, source_local,
                                        DSD_CALL_KIND_PRIVATE_VOICE, target);
    if (!accepted) {
        return 0;
    }
    p25_lcw_request_source_extension(ctx, open ? &call : NULL, DSD_CALL_KIND_PRIVATE_VOICE, target, source,
                                     source_local);
    if (p25_lcw_start_speaks_for_slot(open ? &call : NULL, DSD_CALL_KIND_PRIVATE_VOICE, target)) {
        p25_lcw_mark_encrypted_voice_pending(ctx, 0, 0);
    }
    return 1;
}

/* A group voice user, standard (LCO 0x00) or a Motorola patched supergroup (LCGRGR, @p regroup 1): record its service
 * options and note the affiliation, then start the voice, dropping the previous talker's alias unless the call goes on
 * (p25_lcw_drop_alias_unless_continued()). A rejected start (or a TDULC, which starts none) returns before the LC's
 * encrypted service option marks the crypto pending. An accepted one from a hard RS decode proves the group of the
 * call it started or continued (issue #903): the LDU1's own checked link control for this transmission, a supergroup
 * when it is a regroup voice user. A soft-erasure retry proves nothing: it still starts the voice, but notes no
 * affiliation (issue #1136), and its voice start reaches the trunk state machine unchecked, which then records none
 * either. */
static int
p25_lcw_accept_group_voice_user(p25_lcw_ctx* ctx, uint16_t group, uint32_t source, int source_local, int regroup) {
    ctx->state->dmr_so = ctx->lc_svcopt;

    /* A local radio's affiliation: not from a soft decode, and not for a source that names no local radio (one a
       Source ID Extension qualifies is another system's unit). */
    if (source != 0 && group != 0 && ctx->lc_hard && source_local) {
        p25_ga_add(ctx->state, (uint32_t)source, (uint16_t)group);
    }

    const int accepted = ctx->allow_voice_start && p25_lcw_emit_voice_user(ctx, group, 0, source, 1, source_local);
    dsd_call_snapshot call;
    const int open = p25p1_current_call(ctx->state, &call);
    p25_lcw_drop_alias_unless_continued(ctx, open ? &call : NULL, accepted, source, source_local,
                                        DSD_CALL_KIND_GROUP_VOICE, group);
    if (!accepted) {
        return 0;
    }
    if (open && ctx->lc_hard) {
        p25_heard_tg_note(ctx->opts, ctx->state, 0U, &call, group, regroup);
    }
    p25_lcw_request_source_extension(ctx, open ? &call : NULL, DSD_CALL_KIND_GROUP_VOICE, group, source, source_local);
    if (p25_lcw_start_speaks_for_slot(open ? &call : NULL, DSD_CALL_KIND_GROUP_VOICE, group)) {
        p25_lcw_mark_encrypted_voice_pending(ctx, group, 1);
    }
    return 1;
}

static void
p25_lcw_handle_format_00(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Group Voice Channel User");
    uint8_t res = (uint8_t)convert_bits_into_output(&ctx->bits[24], 7);
    /* S, Source ID Extension Required (TIA-102.AABF-D §7.3.1): octet 3 bit 0. */
    uint8_t explicit_src = ctx->bits[31];
    uint16_t group = (uint16_t)convert_bits_into_output(&ctx->bits[32], 16);
    uint32_t source = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " - Group %d Source %d", group, source);
    UNUSED(res);

    ctx->source_zero_checked = explicit_src == 0U ? p25_lcw_voice_user_source_zero(ctx, group, source) : 0U;
    /* A local address only where the S bit is defined: MFID $01 says nothing of it, so its source is never checked. */
    const int source_local = explicit_src == 0U && p25_lcw_defines_source_extension(ctx);
    (void)p25_lcw_accept_group_voice_user(ctx, group, source, source_local, 0);
    p25_lcw_note_checked_identity(ctx, group, source, 1U, source_local);
}

static void
p25_lcw_handle_format_03(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Unit to Unit Voice Channel User");
    uint32_t target = (uint32_t)convert_bits_into_output(&ctx->bits[24], 24);
    uint32_t source = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " - Target %d Source %d", target, source);

    ctx->source_zero_checked = p25_lcw_voice_user_source_zero(ctx, target, source);
    /* TIA-102.AABF-D §7.3.3 defines the format with MFID $00; under MFID $01 its source is never checked. */
    const int source_local = p25_lcw_defines_source_extension(ctx);
    (void)p25_lcw_accept_private_voice_user(ctx, target, source, source_local);
    p25_lcw_note_checked_identity(ctx, target, source, 0U, source_local);
}

static void p25_lcw_offer_preemption(p25_lcw_ctx* ctx, const uint16_t* channels, const uint16_t* groups,
                                     const int* svcs, int count);

static void
p25_lcw_handle_format_42(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Group Voice Channel Update - ");
    uint16_t channel1 = (uint16_t)convert_bits_into_output(&ctx->bits[8], 16);
    uint16_t group1 = (uint16_t)convert_bits_into_output(&ctx->bits[24], 16);
    uint16_t channel2 = (uint16_t)convert_bits_into_output(&ctx->bits[40], 16);
    uint16_t group2 = (uint16_t)convert_bits_into_output(&ctx->bits[56], 16);

    if (channel1 && group1) {
        DSD_FPRINTF(stderr, "Ch: %04X TG: %d; ", channel1, group1);
        char suf[32];
        p25_format_chan_suffix(ctx->state, channel1, -1, suf, sizeof suf);
        char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
        DSD_SNPRINTF(notice, sizeof notice, "Active Ch: %04X%s TG: %d; ", channel1, suf, group1);
        p25_lcw_publish_activity(ctx->state, 0U, DSD_CALL_KIND_GROUP_VOICE, group1, 0U, channel1, notice);
    } else {
        (void)dsd_recent_activity_clear(ctx->state, 0U);
    }

    if (channel2 && group2 && group1 != group2) {
        DSD_FPRINTF(stderr, "Ch: %04X TG: %d; ", channel2, group2);
        char suf[32];
        p25_format_chan_suffix(ctx->state, channel2, -1, suf, sizeof suf);
        char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
        DSD_SNPRINTF(notice, sizeof notice, "Active Ch: %04X%s TG: %d; ", channel2, suf, group2);
        p25_lcw_publish_activity(ctx->state, 1U, DSD_CALL_KIND_GROUP_VOICE, group2, 0U, channel2, notice);
    } else {
        (void)dsd_recent_activity_clear(ctx->state, 1U);
    }

    // The format carries no service options: octets 1-2 are channel 1, not the generic decoder's svcopt.
    const uint16_t channels[2] = {channel1, channel2};
    const uint16_t groups[2] = {group1, group1 != group2 ? group2 : 0U};
    const int svcs[2] = {P25_SM_SVC_UNKNOWN, P25_SM_SVC_UNKNOWN};
    p25_lcw_offer_preemption(ctx, channels, groups, svcs, 2);
}

static int
p25_lcw_trunk_cc_ready_for_grant(p25_lcw_ctx* ctx) {
    if (ctx->opts->trunk_enable != 1) {
        return 0;
    }
    return ctx->state->p25_cc_freq != 0 || ctx->state->trunk_cc_freq > 0;
}

/* Calls an FDMA voice channel announces in progress elsewhere (0x42, 0x44 without -j, Motorola LCGRGU). They reach
 * the trunking SM only as preemption candidates (p25_sm_event_t.preempt_only): a talkgroup whose policy asks to
 * preempt may take the receiver from a lower-priority call, and every other announcement leaves the SM untouched.
 * Several are offered audible before silent probe (as on Phase 2), then held talkgroup first, then highest priority,
 * and the first to take the receiver ends the offer. */
/* Whether candidate @p b goes before @p a: audible before silent probe, admitted first, then the held talkgroup, then
 * the higher priority. */
static int
p25_lcw_outranks(const p25_sm_grant_rank_t* b, int b_probe, const p25_sm_grant_rank_t* a, int a_probe) {
    if (b_probe != a_probe) {
        return b_probe < a_probe;
    }
    if (b->tune_allowed != a->tune_allowed) {
        return b->tune_allowed > a->tune_allowed;
    }
    if (b->hold_match != a->hold_match) {
        return b->hold_match > a->hold_match;
    }
    return b->priority > a->priority;
}

static void
p25_lcw_offer_preemption(p25_lcw_ctx* ctx, const uint16_t* channels, const uint16_t* groups, const int* svcs,
                         int count) {
    p25_sm_event_t events[2];
    p25_sm_grant_rank_t ranks[2];
    int probes[2];
    int order[2];
    int n = 0;
    if (!p25_lcw_trunk_cc_ready_for_grant(ctx) || ctx->opts->trunk_tune_group_calls != 1) {
        return;
    }
    for (int i = 0; i < count && n < 2; i++) {
        if (channels[i] == 0U || groups[i] == 0U) {
            continue;
        }
        events[n] = p25_sm_ev_group_grant_update(channels[i], 0, groups[i], 0, svcs[i]);
        events[n].preempt_only = 1;
        // The link control's own fields, checked only when it passed a hard RS decode (spec 2.20).
        events[n].identity_checked = ctx->lc_hard ? P25_SM_IDENTITY_CHECKED_ALL : 0U;
        if (!p25_sm_grant_candidate_rank(ctx->opts, ctx->state, &events[n], &ranks[n])) {
            DSD_MEMSET(&ranks[n], 0, sizeof(ranks[n]));
        }
        probes[n] = p25_sm_grant_is_silent_probe(ctx->opts, ctx->state, groups[i], svcs[i]);
        order[n] = n;
        n++;
    }
    if (n == 2 && p25_lcw_outranks(&ranks[1], probes[1], &ranks[0], probes[0])) {
        order[0] = 1;
        order[1] = 0;
    }
    p25_sm_ctx_t* sm = p25_sm_get_ctx();
    for (int i = 0; i < n; i++) {
        const long held_freq = sm->vc_freq_hz;
        p25_sm_event(sm, ctx->opts, ctx->state, &events[order[i]]);
        if (sm->vc_freq_hz != held_freq) {
            break;
        }
    }
}

/* The RFSS Status LCs (0x63, 0x68) name the site and its LRA but carry no network-active flag (TIA-102.AABF-D 7.3.16,
   7.3.27), so they drop the one held: the decoder shows none until a TSBK or MAC broadcast supplies it. */
static void
p25_lcw_store_current_site_status(p25_lcw_ctx* ctx, uint8_t lra, uint8_t rfssid, uint8_t siteid) {
    if (!ctx || !ctx->state) {
        return;
    }
    p25_store_site_lra(ctx->state, lra);
    ctx->state->p25_site_network_active_valid = 0;
    ctx->state->p2_rfssid = rfssid;
    ctx->state->p2_siteid = siteid;
    p25_confirm_idens_for_current_site(ctx->state);
}

static void
p25_lcw_update_primary_control_channel(p25_lcw_ctx* ctx, uint32_t wacn, uint16_t sysid, uint16_t channel, int seed_lcn0,
                                       const char* label) {
    if (!ctx || !ctx->state) {
        return;
    }

    /* The network status names the system the patch table belongs to, whatever the seed or the tuning gate below. */
    (void)dsd_p25_patch_note_system(ctx->state, wacn, sysid);
    long int cc_freq = process_channel_to_freq(ctx->opts, ctx->state, channel);
    int accepted_cc = p25_cc_update_primary_from_network_status(ctx->opts, ctx->state, cc_freq);
    const int metadata_allowed = accepted_cc || !p25_cc_update_is_voice_tuned(ctx->opts);
    if (metadata_allowed) {
        if (ctx->state->p2_hardset == 0) {
            (void)p25_update_system_identity(ctx->state, (unsigned long long)wacn, (unsigned long long)sysid);
        }
        p25_sm_set_cc_modulation(ctx->opts, ctx->state, 0, "lcw-net-sts", cc_freq);
    }
    if (accepted_cc) {
        const long neigh[1] = {ctx->state->p25_cc_freq};
        p25_cc_record_neighbor_frequencies(ctx->opts, ctx->state, neigh, 1);
        if (seed_lcn0 && !dsd_state_trunk_lcn_user_list_present(ctx->opts, ctx->state)
            && (ctx->state->trunk_lcn_freq[0] == 0 || ctx->state->trunk_lcn_freq[0] != ctx->state->p25_cc_freq)) {
            (void)dsd_state_trunk_lcn_freq_write(ctx->state, 0, ctx->state->p25_cc_freq);
        }
        p25_confirm_idens_for_current_site(ctx->state);
    } else if (cc_freq > 0) {
        DSD_FPRINTF(stderr, "\n  %s: ignoring CC update while voice-tuned (freq=%ld)", label, cc_freq);
    } else {
        DSD_FPRINTF(stderr, "\n  %s: ignoring invalid channel->freq (CHAN-T=%04X)", label, channel);
    }
}

/* Whether Hold rules the update out before the trunk state machine judges it: a Hold on neither its group nor a current
   member of the patch that group is the supergroup of. Membership only: whether a held member's patch grant is
   followed (its encryption lockout, a clear-grant reprobe) is the state machine's patch-aware evaluation to decide. */
static int
p25_lcw_format_44_hold_blocks_grant(const p25_lcw_ctx* ctx, uint16_t group) {
    const uint32_t hold = ctx->state->tg_hold;
    return hold != 0U && hold != group && !dsd_p25_patch_is_current_member(ctx->state, group, hold);
}

static void
p25_lcw_warn_format_44_retune_disabled(p25_lcw_ctx* ctx) {
    if (ctx->state->p25_lcw_retune_disabled_warned != 0) {
        return;
    }
    ctx->state->p25_lcw_retune_disabled_warned = 1;
    DSD_FPRINTF(stderr,
                " [WARN: P25 LCW explicit retune is disabled; 0x44 grants may not be followed. Enable it from the "
                "terminal menu.] ");
}

static void
p25_lcw_handle_format_44_trunking(p25_lcw_ctx* ctx, uint16_t channel, uint16_t group) {
    if (!p25_lcw_trunk_cc_ready_for_grant(ctx)) {
        return;
    }
    if (ctx->opts->p25_lcw_retune == 0) {
        p25_lcw_warn_format_44_retune_disabled(ctx);
        // -j only governs following explicit updates; a preempting talkgroup announced this way still preempts.
        const uint16_t channels[1] = {channel};
        const uint16_t groups[1] = {group};
        const int svcs[1] = {ctx->lc_svcopt};
        p25_lcw_offer_preemption(ctx, channels, groups, svcs, 1);
        return;
    }
    if (ctx->opts->p25_lcw_retune == 1 && ctx->opts->trunk_tune_group_calls == 1
        && !p25_lcw_format_44_hold_blocks_grant(ctx, group)) {
        p25_sm_event_t ev = p25_sm_ev_group_grant_update(channel, 0, group, 0, ctx->lc_svcopt);
        ev.identity_checked =
            ctx->lc_hard ? P25_SM_IDENTITY_CHECKED_ALL : 0U; // the RS-decoded link control's own fields
        p25_sm_event(p25_sm_get_ctx(), ctx->opts, ctx->state, &ev);
    }
}

static void
p25_lcw_handle_format_44(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Group Voice Channel Update %s Explicit", dsd_unicode_or_ascii("–", "-"));
    uint16_t group1 = (uint16_t)convert_bits_into_output(&ctx->bits[24], 16);
    uint16_t channelt = (uint16_t)convert_bits_into_output(&ctx->bits[40], 16);
    uint16_t channelr = (uint16_t)convert_bits_into_output(&ctx->bits[56], 16);
    DSD_FPRINTF(stderr, "Ch: %04X TG: %d; ", channelt, group1);
    UNUSED(channelr);

    p25_lcw_handle_format_44_trunking(ctx, channelt, group1);

    char suf[32];
    p25_format_chan_suffix(ctx->state, channelt, -1, suf, sizeof suf);
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    DSD_SNPRINTF(notice, sizeof notice, "Active Ch: %04X%s TG: %d; ", channelt, suf, group1);
    p25_lcw_publish_activity(ctx->state, 0U, DSD_CALL_KIND_GROUP_VOICE, group1, 0U, channelt, notice);
}

static void
p25_lcw_handle_format_45(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Unit to Unit Answer Request");
}

static void
p25_lcw_handle_format_46(p25_lcw_ctx* ctx) {
    uint16_t timer = (uint16_t)convert_bits_into_output(&ctx->bits[32], 16);
    uint32_t target = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " Telephone Interconnect Voice Channel User - Target %d Timer %.1fs", target,
                (double)timer / 10.0);

    /* One Source/Target Address (TIA-102.AABF-D §7.3.6, §7.4): read as the target, the radio on the call; the other
       party is the telephone network, which has no address. The call has no source, and never inherits one. */
    ctx->source_absent = 1U;
    int identity_accepted = p25_lcw_accept_private_voice_user(ctx, target, 0, 1);
    ctx->source_absent = 0U;
    if (ctx->allow_voice_start && !identity_accepted) {
        return;
    }
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    DSD_SNPRINTF(notice, sizeof notice, "TELE Target: %d Timer: %.1fs; ", target, (double)timer / 10.0);
    p25_lcw_publish_activity(ctx->state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, target, 0U, 0U, notice);
}

static void
p25_lcw_handle_format_47(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Telephone Interconnect Answer Request");
}

/* Whether the Source ID Extension $49 now decoding answers the request this link control took (issue #1062): the next
 * link control after the voice user that required it, so the LDU1 one superframe after that voice user's, read hard on
 * the same stream with the LDU2 between them, still on the voice user's call (@p call), which still has no source. The
 * full SUID names a radio of a known system: WACN, System ID and unit all set, the unit no special address. */
static int
p25_lcw_source_extension_pairs(const p25_lcw_ctx* ctx, uint32_t wacn, uint16_t sysid, uint32_t src,
                               dsd_call_snapshot* call) {
    const dsd_p25p1_sidext_request* req = &ctx->sidext;
    if (req->call_epoch == 0U || req->ldu2_seen == 0U || ctx->entry == NULL || !ctx->lc_hard || wacn == 0U
        || sysid == 0U || !p25_source_id_is_subscriber(src)) {
        return 0;
    }
    if (!p25p1_sidext_place_follows(&req->place, ctx->entry, 2U) || !p25p1_sidext_stream_holds(ctx->state, ctx->entry)
        || !p25p1_current_call(ctx->state, call)) {
        return 0;
    }
    return call->epoch == req->call_epoch && (uint8_t)call->kind == req->kind && call->ota_target_id == req->target
           && p25_lcw_call_source_fillable(call);
}

/* A Source ID Extension answering its voice user gives that call, which had no source, the talker's unit ID: the same
 * call, a source that is not a local address and is never checked (as the voice user that asked for it named it), the
 * trunk assignment's absent source filled the same way. It never replaces a source or splits a call. */
static void
p25_lcw_fill_call_source(const p25_lcw_ctx* ctx, const dsd_call_snapshot* call, uint32_t src) {
    /* No service options, emergency flag or priority: the $49 carries none, and the call keeps its own. */
    const dsd_call_observation observation = {
        .protocol = call->protocol,
        .slot = 0U,
        .kind = call->kind,
        .ota_target_id = call->ota_target_id,
        .policy_target_id = call->policy_target_id,
        .ota_source_id = src,
        .channel = call->channel,
        .frequency_hz = call->frequency_hz,
    };
    (void)dsd_call_state_observe(ctx->state, &observation, DSD_CALL_BOUNDARY_CONTINUE);
    /* A home unit ID is never a checked local radio: no grant repeat naming the number makes it learnable. */
    (void)dsd_call_state_note_source_doubt(ctx->state, 0U, call->epoch, 1);
    /* The radio is named as another system's: a later voice user naming the number as a local address is another radio
       (p25_lcw_drop_alias_unless_continued()). */
    (void)p25_lcw_note_locality(ctx->state, call, src, 0U);
    if (call->ota_target_id <= UINT32_MAX) {
        p25_sm_note_call_identity(ctx->state, 0, src, (uint32_t)call->ota_target_id,
                                  call->kind == DSD_CALL_KIND_GROUP_VOICE, 0U, 1U);
    }
    dsd_event_sync_slot(ctx->opts, ctx->state, 0U);
    dsd_signal_search_note_call(ctx->state, 0U);
}

/* The full SUID a Source ID Extension shows on the call it rides on (issue #1062; a TDULC's only on the call it ended).
 * It is the talker's own only when it filled the call (@p paired, recorded as the transmission's), or when it repeats
 * exactly the full SUID that filled the call. Any other naming a subscriber unit, whatever home it gives (an
 * incomplete one included), shows a second radio: the transmission's talker is in doubt (p25_lcw_doubt_talker()). One
 * naming no radio (unit 0, a special address) says nothing. */
static void
p25_lcw_note_extension_suid(const p25_lcw_ctx* ctx, uint32_t wacn, uint16_t sysid, uint32_t unit, int paired) {
    dsd_state* state = ctx->state;
    dsd_call_snapshot call;
    if (!p25_source_id_is_subscriber(unit) || !p25_lcw_suid_call(ctx, &call)) {
        return;
    }
    const uint64_t transmission = dsd_call_snapshot_transmission(&call);
    if (paired) {
        state->p25_p1_suid_transmission = transmission;
        state->p25_p1_suid_wacn = wacn;
        state->p25_p1_suid_sysid = sysid;
        state->p25_p1_suid_unit = unit;
        return;
    }
    const int repeats_fill = state->p25_p1_suid_transmission == transmission && state->p25_p1_suid_wacn == wacn
                             && state->p25_p1_suid_sysid == sysid && state->p25_p1_suid_unit == unit;
    if (!repeats_fill) {
        p25_lcw_doubt_talker(state, &call);
    }
}

/* Source ID Extension (TIA-102.AABF-D §7.3.32). It names the talker of the voice user that required it, and nothing else:
 * one after a status update, a message update, an extended function command or a voice user it did not answer leaves
 * every call as it is (issue #1062); one showing a second radio puts the transmission's talker in doubt. */
static void
p25_lcw_handle_format_49(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Source ID Extension -");
    uint32_t wacn = (uint32_t)convert_bits_into_output(&ctx->bits[16], 20);
    uint16_t sysid = (uint16_t)convert_bits_into_output(&ctx->bits[36], 12);
    uint32_t src = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " Full SUID: WACN %05X SYSID %03X SRC %d", wacn, sysid, src);
    if (wacn != 0) {
        ctx->state->p25_src_nid = wacn;
    }
    dsd_call_snapshot call;
    const int paired = p25_lcw_source_extension_pairs(ctx, wacn, sysid, src, &call);
    if (paired) {
        p25_lcw_fill_call_source(ctx, &call, src);
    }
    p25_lcw_note_extension_suid(ctx, wacn, sysid, src, paired);
}

/* Tait's Subscriber FQ-SUID (MFID $D8 format $01), a full SUID whose meaning and timing no public document gives: it
 * never names the call's talker and never corroborates it (issue #1062). The call it rides on (open, or the one its
 * TDULC ended) keeps its source for display, and the transmission's talker is in doubt (p25_lcw_doubt_talker()). */
static void
p25_lcw_note_tait_fq_suid(const p25_lcw_ctx* ctx) {
    dsd_call_snapshot call;
    /* An anonymous call (an ESS's or the vocoder's, no voice user yet) is doubted too: a voice user that specializes
       it keeps its epoch. p25_lcw_doubt_talker() touches the trunk assignment only for a call of its kind and target. */
    if (p25_lcw_suid_call(ctx, &call)) {
        p25_lcw_doubt_talker(ctx->state, &call);
    }
}

static void
p25_lcw_handle_format_4a(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Unit to Unit Voice Channel User %s Extended", dsd_unicode_or_ascii("–", "-"));
    uint32_t target = (uint32_t)convert_bits_into_output(&ctx->bits[24], 24);
    uint32_t src = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, "TGT: %d; SRC: %d; ", target, src);
    /* The Source ID is not a complete local address: S is always 1 (TIA-102.AABF-D §7.3.29). It is the talker's home
       unit ID, never a checked local radio, whatever a grant repeat naming the same number says (issue #1062). */
    if (p25_lcw_accept_private_voice_user(ctx, target, src, 0) && p25_source_id_is_subscriber(src)) {
        dsd_call_snapshot call;
        const int open = p25p1_current_call(ctx->state, &call);
        if (p25_lcw_call_is_voice_users(open ? &call : NULL, DSD_CALL_KIND_PRIVATE_VOICE, target)
            && call.ota_source_id == (uint64_t)src) {
            (void)dsd_call_state_note_source_doubt(ctx->state, 0U, call.epoch, 1);
        }
    }
    p25_lcw_note_checked_identity(ctx, target, src, 0U, 0);
}

/* Group Affiliation Query (TIA-102.AABF-D §7.3.9): octets 1-2 reserved, Target Address octets 3-5, Source Address
   octets 6-8. It asks the target to report its affiliation and names no group, so no affiliation is learned from it. */
static void
p25_lcw_handle_format_50(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Group Affiliation Query");
    uint32_t target = (uint32_t)convert_bits_into_output(&ctx->bits[24], 24);
    uint32_t source = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " - TGT %u SRC %u", target, source);
}

static void
p25_lcw_handle_format_51(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Unit Registration Command");
}

static void
p25_lcw_handle_format_52(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Unit Authentication Command - OBSOLETE");
}

static void
p25_lcw_handle_format_53(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Status Query");
}

static void
p25_lcw_handle_format_54(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Status Update");
}

/* Message Update (TIA-102.AABF-D §7.3.19) and Message Update - Source ID Extension Required (§7.3.31, LCO 27): the
   16-bit Message octets 1-2, Target Address octets 3-5, Source Address (Source ID) octets 6-8. The link control word
   reached here only after its FEC corrected it (p25p1_ldu1.c, p25p1_tdulc.c), so its message is a unit activity row.
   The extension form's Source ID is qualified by the Source ID Extension (LCO 9) that follows it: it is no local
   address, and with no home system yet the row keeps it nonlocal (never named from the local lists). */
static void
p25_lcw_print_message_update(const p25_lcw_ctx* ctx, const dsd_opts* opts, dsd_state* state, const uint8_t* bits,
                             uint8_t source_nonlocal) {
    uint16_t message = (uint16_t)convert_bits_into_output(&bits[8], 16);
    uint32_t target = (uint32_t)convert_bits_into_output(&bits[24], 24);
    uint32_t source = (uint32_t)convert_bits_into_output(&bits[48], 24);
    DSD_FPRINTF(stderr, " - MSG %04X TGT %u SRC %u", message, target, source);
    /* Only a hard decode makes a row, as a message whose CRC failed makes none. */
    const p25_ua_origin origin = {opts, state, 0U, 0U, (uint8_t)p25_lcw_checked(ctx)};
    const p25_ua_unit reporter = {source, {0U, 0U, 0U, 0U}, 0U, source_nonlocal};
    const p25_ua_unit recipient = {target, {0U, 0U, 0U, 0U}, 0U, 0U};
    p25_ua_message_update(&origin, message, &recipient, &reporter);
}

static void
p25_lcw_handle_format_55(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Message Update");
    p25_lcw_print_message_update(ctx, ctx->opts, ctx->state, &ctx->bits[0], 0U);
}

static void
p25_lcw_handle_format_5b(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Message Update %s Source ID Extension Required", dsd_unicode_or_ascii("–", "-"));
    p25_lcw_print_message_update(ctx, ctx->opts, ctx->state, &ctx->bits[0], 1U);
}

static void
p25_lcw_handle_format_56(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Call Alert");
}

static void
p25_lcw_handle_format_57(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Extended Function Command");
}

static void
p25_lcw_handle_format_58(p25_lcw_ctx* ctx) {
    uint8_t iden = (uint8_t)convert_bits_into_output(&ctx->bits[8], 4);
    int bw = (int)convert_bits_into_output(&ctx->bits[12], 9);
    int sign = ctx->bits[21] & 1;
    int tx_raw = (int)convert_bits_into_output(&ctx->bits[22], 8);
    int chan_spac = (int)convert_bits_into_output(&ctx->bits[30], 10);
    uint32_t base = (uint32_t)convert_bits_into_output(&ctx->bits[40], 32);
    int trans_off = p25_lcw_signed_offset_units(sign, tx_raw);
    DSD_FPRINTF(stderr, " Channel Identifier Update; Iden: %X; BW: %X; TX Offset: %d; Spacing: %X; Base: %lld;", iden,
                bw, trans_off, chan_spac, (long long)base * 5LL);
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    p25_lcw_store_fdma_iden(ctx->opts, ctx->state, iden, (long int)base, chan_spac, trans_off, 0, 0);
}

static void
p25_lcw_handle_format_59(p25_lcw_ctx* ctx) {
    uint8_t iden = (uint8_t)convert_bits_into_output(&ctx->bits[8], 4);
    uint8_t bw_vu = (uint8_t)convert_bits_into_output(&ctx->bits[12], 4);
    int sign = ctx->bits[16] & 1;
    int tx_raw = (int)convert_bits_into_output(&ctx->bits[17], 13);
    int chan_spac = (int)convert_bits_into_output(&ctx->bits[30], 10);
    uint32_t base = (uint32_t)convert_bits_into_output(&ctx->bits[40], 32);
    int trans_off = p25_lcw_signed_offset_units(sign, tx_raw);
    DSD_FPRINTF(stderr, " Channel Identifier Update VU; Iden: %X; BW: %X; TX Offset: %d; Spacing: %X; Base: %lld;",
                iden, bw_vu, trans_off, chan_spac, (long long)base * 5LL);
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    p25_lcw_store_fdma_iden(ctx->opts, ctx->state, iden, (long int)base, chan_spac, trans_off, bw_vu,
                            P25_IDEN_F_OFF_SPACING);
}

static void
p25_lcw_handle_format_5a(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Status Update %s Source ID Extension Required", dsd_unicode_or_ascii("–", "-"));
}

static void
p25_lcw_handle_format_5c(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Extended Function Command %s Source ID Extension Required", dsd_unicode_or_ascii("–", "-"));
}

static void
p25_lcw_handle_format_60(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " System Service Broadcast");
    uint8_t request_priority = (uint8_t)convert_bits_into_output(&ctx->bits[20], 4);
    uint32_t available = (uint32_t)convert_bits_into_output(&ctx->bits[24], 24);
    uint32_t supported = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " RPL [%X] SSA [%06X] SSS [%06X]", request_priority, available, supported);
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    p25_store_system_service_broadcast(ctx->state, available, supported, request_priority);
}

static void
p25_lcw_handle_format_61(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Secondary Control Channel Broadcast");
    uint8_t rfssid = (uint8_t)convert_bits_into_output(&ctx->bits[8], 8);
    uint8_t siteid = (uint8_t)convert_bits_into_output(&ctx->bits[16], 8);
    uint16_t channel_a = (uint16_t)convert_bits_into_output(&ctx->bits[24], 16);
    uint8_t ssc_a = (uint8_t)convert_bits_into_output(&ctx->bits[40], 8);
    uint16_t channel_b = (uint16_t)convert_bits_into_output(&ctx->bits[48], 16);
    uint8_t ssc_b = (uint8_t)convert_bits_into_output(&ctx->bits[64], 8);
    DSD_FPRINTF(stderr, " - RFSS %d Site %d CH A %04X SSC %02X CH B %04X SSC %02X", rfssid, siteid, channel_a, ssc_a,
                channel_b, ssc_b);
    /* A secondary control channel is a hunt candidate: only a hard RS decode names one (the CRC/FEC rule). */
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    p25_note_sccb_site(ctx->state, rfssid, siteid);
    const int valid_a = p25_sccb_channel_set_valid(channel_a, ssc_a);
    if (valid_a) {
        (void)p25_announce_secondary_cc_channel(ctx->opts, ctx->state, channel_a, rfssid, siteid, ssc_a);
    }
    /* A filler set repeating channel A adds nothing. */
    if (p25_sccb_channel_set_valid(channel_b, ssc_b) && !(valid_a && channel_b == channel_a)) {
        (void)p25_announce_secondary_cc_channel(ctx->opts, ctx->state, channel_b, rfssid, siteid, ssc_b);
    }
}

static void
p25_lcw_handle_format_62(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Adjacent Site Status Broadcast");
    uint8_t lra = (uint8_t)convert_bits_into_output(&ctx->bits[8], 8);
    uint8_t cfva = (uint8_t)convert_bits_into_output(&ctx->bits[16], 4);
    uint16_t sysid = (uint16_t)convert_bits_into_output(&ctx->bits[20], 12);
    uint8_t rfssid = (uint8_t)convert_bits_into_output(&ctx->bits[32], 8);
    uint8_t siteid = (uint8_t)convert_bits_into_output(&ctx->bits[40], 8);
    uint16_t channel = (uint16_t)convert_bits_into_output(&ctx->bits[48], 16);
    uint8_t ssc = (uint8_t)convert_bits_into_output(&ctx->bits[64], 8);
    DSD_FPRINTF(stderr, " - LRA %02X SYS %03X RFSS %d Site %d CH %04X SSC %02X", lra, sysid, rfssid, siteid, channel,
                ssc);
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    const p25_neighbor_channel_announcement_t announcement = {
        .channel = channel,
        .sysid = sysid,
        .rfss = rfssid,
        .site = siteid,
        .lra = lra,
        .cfva = cfva,
        .lra_valid = 1U,
        .cfva_valid = 1U,
    };
    (void)p25_announce_neighbor_channel(ctx->opts, ctx->state, &announcement);
}

static void
p25_lcw_handle_format_63(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " RFSS Status Broadcast");
    uint8_t lra = (uint8_t)convert_bits_into_output(&ctx->bits[8], 8);
    /* Octet 2 bits 7-4 are Reserved (TIA-102.AABF-D 7.3.16): unlike the TSBK form, the LC carries no A flag. */
    uint16_t sysid = (uint16_t)convert_bits_into_output(&ctx->bits[20], 12);
    uint8_t rfssid = (uint8_t)convert_bits_into_output(&ctx->bits[32], 8);
    uint8_t siteid = (uint8_t)convert_bits_into_output(&ctx->bits[40], 8);
    uint16_t channel = (uint16_t)convert_bits_into_output(&ctx->bits[48], 16);
    uint8_t ssc = (uint8_t)convert_bits_into_output(&ctx->bits[64], 8);
    DSD_FPRINTF(stderr, " - LRA %02X SYS %03X RFSS %d Site %d CH %04X SSC %02X", lra, sysid, rfssid, siteid, channel,
                ssc);
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    (void)process_channel_to_freq(ctx->opts, ctx->state, channel);
    p25_lcw_store_current_site_status(ctx, lra, rfssid, siteid);
}

static void
p25_lcw_handle_format_64(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Network Status Broadcast");
    uint32_t wacn = (uint32_t)convert_bits_into_output(&ctx->bits[16], 20);
    uint16_t sysid = (uint16_t)convert_bits_into_output(&ctx->bits[36], 12);
    uint16_t channel = (uint16_t)convert_bits_into_output(&ctx->bits[48], 16);
    uint8_t ssc = (uint8_t)convert_bits_into_output(&ctx->bits[64], 8);
    DSD_FPRINTF(stderr, " - WACN %05X SYS %03X CH %04X SSC %02X", wacn, sysid, channel, ssc);
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    p25_lcw_update_primary_control_channel(ctx, wacn, sysid, channel, 1, "P25 LCW NET_STS");
}

static void
p25_lcw_handle_format_65(p25_lcw_ctx* ctx) {
    uint8_t algid = (uint8_t)convert_bits_into_output(&ctx->bits[24], 8);
    uint16_t kid = (uint16_t)convert_bits_into_output(&ctx->bits[32], 16);
    uint32_t target = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);

    const char* alg_name = p25_algid_name(algid);

    DSD_FPRINTF(stderr, " Protection Parameter Broadcast");
    DSD_FPRINTF(stderr, "\n  ALGID [%02X]", algid);
    if (alg_name) {
        DSD_FPRINTF(stderr, " (%s)", alg_name);
    }
    DSD_FPRINTF(stderr, " KID [%04X] Target [%d]", kid, target);
    if (!p25_lcw_checked(ctx)) {
        return;
    }

    ctx->state->p25_prot_algid = algid;
    ctx->state->p25_prot_kid = kid;
    ctx->state->p25_prot_valid = 1;
}

static void
p25_lcw_handle_format_66(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Secondary Control Channel Broadcast %s Explicit (LCSCBX)", dsd_unicode_or_ascii("–", "-"));
    uint8_t rfssid = (uint8_t)convert_bits_into_output(&ctx->bits[8], 8);
    uint8_t siteid = (uint8_t)convert_bits_into_output(&ctx->bits[16], 8);
    uint16_t channelt = (uint16_t)convert_bits_into_output(&ctx->bits[24], 16);
    uint16_t channelr = (uint16_t)convert_bits_into_output(&ctx->bits[40], 16);
    uint8_t ssc = (uint8_t)convert_bits_into_output(&ctx->bits[56], 8);
    DSD_FPRINTF(stderr, " - RFSS %d Site %d CH-T %04X CH-R %04X SSC %02X", rfssid, siteid, channelt, channelr, ssc);
    if (p25_lcw_checked(ctx)) { // as LCSCB's (format 0x61): nothing of a soft decode is learned, CH-R's row included
        (void)p25_broadcast_channel_freq(ctx->opts, ctx->state, channelr, 1); // CH-T's line speaks for the broadcast
        (void)p25_announce_secondary_cc_channel(ctx->opts, ctx->state, channelt, rfssid, siteid, ssc);
    }
}

static void
p25_lcw_handle_format_67(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Adjacent Site Status (LCASBX)");
    uint8_t lra = (uint8_t)convert_bits_into_output(&ctx->bits[8], 8);
    uint16_t channelt = (uint16_t)convert_bits_into_output(&ctx->bits[16], 16);
    uint8_t rfssid = (uint8_t)convert_bits_into_output(&ctx->bits[32], 8);
    uint8_t siteid = (uint8_t)convert_bits_into_output(&ctx->bits[40], 8);
    uint16_t channelr = (uint16_t)convert_bits_into_output(&ctx->bits[48], 16);
    /* Octet 8 is the C/F/V/A flags and reserved bits, not a service class (TIA-102.AABF-D 7.3.25). */
    uint8_t cfva = (uint8_t)convert_bits_into_output(&ctx->bits[64], 4);
    DSD_FPRINTF(stderr, " - LRA %02X RFSS %d Site %d CH-T %04X CH-R %04X", lra, rfssid, siteid, channelt, channelr);
    char cfva_text[96];
    if (p25_format_adjacent_cfva(cfva, cfva_text, sizeof cfva_text) > 0U) {
        DSD_FPRINTF(stderr, " %s", cfva_text);
    }
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    (void)p25_broadcast_channel_freq(ctx->opts, ctx->state, channelr, 1); // CH-T's line speaks for the broadcast
    uint16_t sysid = (uint16_t)ctx->state->p2_sysid;
    const p25_neighbor_channel_announcement_t announcement = {
        .channel = channelt,
        .sysid = sysid,
        .rfss = rfssid,
        .site = siteid,
        .lra = lra,
        .cfva = cfva,
        .lra_valid = 1U,
        .cfva_valid = 1U,
    };
    (void)p25_announce_neighbor_channel(ctx->opts, ctx->state, &announcement);
}

static void
p25_lcw_handle_format_68(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " RFSS Status Broadcast %s Explicit (LCRSBX)", dsd_unicode_or_ascii("–", "-"));
    uint8_t lra = (uint8_t)convert_bits_into_output(&ctx->bits[8], 8);
    uint16_t channelr = (uint16_t)convert_bits_into_output(&ctx->bits[16], 16);
    uint8_t rfssid = (uint8_t)convert_bits_into_output(&ctx->bits[32], 8);
    uint8_t siteid = (uint8_t)convert_bits_into_output(&ctx->bits[40], 8);
    uint16_t channelt = (uint16_t)convert_bits_into_output(&ctx->bits[48], 16);
    uint8_t ssc = (uint8_t)convert_bits_into_output(&ctx->bits[64], 8);
    DSD_FPRINTF(stderr, " - LRA %02X RFSS %d Site %d CH-T %04X CH-R %04X SSC %02X", lra, rfssid, siteid, channelt,
                channelr, ssc);
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    (void)process_channel_to_freq(ctx->opts, ctx->state, channelt);
    (void)process_channel_to_freq(ctx->opts, ctx->state, channelr);
    p25_lcw_store_current_site_status(ctx, lra, rfssid, siteid);
}

static void
p25_lcw_handle_format_69(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Network Status Broadcast %s Explicit (LCNSBX)", dsd_unicode_or_ascii("–", "-"));
    uint32_t wacn = (uint32_t)convert_bits_into_output(&ctx->bits[8], 20);
    uint16_t sysid = (uint16_t)convert_bits_into_output(&ctx->bits[28], 12);
    uint16_t channelt = (uint16_t)convert_bits_into_output(&ctx->bits[40], 16);
    uint16_t channelr = (uint16_t)convert_bits_into_output(&ctx->bits[56], 16);
    DSD_FPRINTF(stderr, " - WACN %05X SYS %03X CH-T %04X CH-R %04X", wacn, sysid, channelt, channelr);
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    (void)process_channel_to_freq(ctx->opts, ctx->state, channelr);
    p25_lcw_update_primary_control_channel(ctx, wacn, sysid, channelt, 1, "P25 LCW NET_STS-EX");
}

/* Conventional Fallback (TIA-102.AABF-D §7.3.34: LCO 42, SF=0, MFID $00, format $2A). The SF=1 form ($6A, implicit
 * MFID) is not in §7.3.34; it was decoded before the standard form and is kept as it was. */
static void
p25_lcw_handle_conventional_fallback(p25_lcw_ctx* ctx) {
    UNUSED(ctx);
    DSD_FPRINTF(stderr, " Conventional Fallback");
}

/* Whether this Call Termination, naming @p address, is for the call its TDULC just ended: read by a hard Reed-Solomon
 * decode in the standard format (SF 1, TIA-102.AABF-D 7.3.8), speaking for the call the TDULC ended or whose end it
 * repeats back to back (ended_epoch, which only a TDULC carries), with the call store still holding that call ended
 * and the address that call's checked source (dsd_call_state_source_learnable()). Fills @p call with that call. */
static int
p25_lcw_call_termination_for_ended_call(const p25_lcw_ctx* ctx, uint32_t address, dsd_call_snapshot* call) {
    if (!ctx->lc_hard || ctx->lc_sf != 1U || !p25p1_open_or_ended_call(ctx->state, call)
        || call->phase != DSD_CALL_PHASE_ENDED || call->epoch != ctx->ended_epoch) {
        return 0;
    }
    return call->ota_source_id == (uint64_t)address && dsd_call_state_source_learnable(ctx->state, call);
}

static void
p25_lcw_handle_call_termination(p25_lcw_ctx* ctx) {
    uint32_t tgt = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " Call Termination; TGT: %d;", tgt);
    DSD_MEMSET(ctx->state->dmr_pdu_sf[0], 0, sizeof(ctx->state->dmr_pdu_sf[0]));
    if (tgt == 0x000000U || tgt == 0xFFFFFDU || tgt == 0xFFFFFFU) {
        p25_sm_release(p25_sm_get_ctx(), ctx->opts, ctx->state, "lcw-network-release");
        return;
    }
    // The site released the channel for the call that just ended, naming that call's talker: leave it, unless a call
    // is live or awaited on it, or the channel's assignment names another call by now. Anything else ends the
    // transmission only.
    dsd_call_snapshot ended = {0};
    if (p25_lcw_call_termination_for_ended_call(ctx, tgt, &ended)
        && p25_sm_release_on_call_termination(ctx->opts, ctx->state, ended.ota_target_id,
                                              ended.kind == DSD_CALL_KIND_GROUP_VOICE)) {
        return;
    }
    p25_sm_emit_end(ctx->opts, ctx->state, 0);
}

static int
p25_lcw_dispatch_standard_format(p25_lcw_ctx* ctx) {
    static const p25_lcw_handler_entry handlers[] = {
        {0x00, p25_lcw_handle_format_00},
        {0x03, p25_lcw_handle_format_03},
        {0x42, p25_lcw_handle_format_42},
        {0x44, p25_lcw_handle_format_44},
        {0x45, p25_lcw_handle_format_45},
        {0x46, p25_lcw_handle_format_46},
        {0x47, p25_lcw_handle_format_47},
        {0x49, p25_lcw_handle_format_49},
        {0x4A, p25_lcw_handle_format_4a},
        {0x50, p25_lcw_handle_format_50},
        {0x51, p25_lcw_handle_format_51},
        {0x52, p25_lcw_handle_format_52},
        {0x53, p25_lcw_handle_format_53},
        {0x54, p25_lcw_handle_format_54},
        {0x55, p25_lcw_handle_format_55},
        {0x56, p25_lcw_handle_format_56},
        {0x57, p25_lcw_handle_format_57},
        {0x58, p25_lcw_handle_format_58},
        {0x59, p25_lcw_handle_format_59},
        {0x5A, p25_lcw_handle_format_5a},
        {0x5B, p25_lcw_handle_format_5b},
        {0x5C, p25_lcw_handle_format_5c},
        {0x60, p25_lcw_handle_format_60},
        {0x61, p25_lcw_handle_format_61},
        {0x62, p25_lcw_handle_format_62},
        {0x63, p25_lcw_handle_format_63},
        {0x64, p25_lcw_handle_format_64},
        {0x65, p25_lcw_handle_format_65},
        {0x66, p25_lcw_handle_format_66},
        {0x67, p25_lcw_handle_format_67},
        {0x68, p25_lcw_handle_format_68},
        {0x69, p25_lcw_handle_format_69},
        {0x6A, p25_lcw_handle_conventional_fallback},
    };

    for (size_t i = 0; i < (sizeof(handlers) / sizeof(handlers[0])); i++) {
        if (handlers[i].key == ctx->lc_format) {
            handlers[i].fn(ctx);
            return 1;
        }
    }

    if (ctx->lc_format == 0x2A && ctx->lc_mfid == 0x00) {
        p25_lcw_handle_conventional_fallback(ctx);
        return 1;
    }

    if (ctx->lc_opcode == 0x0F) {
        p25_lcw_handle_call_termination(ctx);
        return 1;
    }

    return 0;
}

static void
p25_lcw_handle_unknown_standard(const p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Unknown Format %02X MFID %02X SVC %02X", ctx->lc_format, ctx->lc_mfid, ctx->lc_svcopt);
}

/* The call's source as the Part A pairing compares it: 0 when none fits 32 bits. */
static uint32_t
p25_lcw_gps_call_source(const p25_lcw_gps_call* call) {
    return call->view.source <= UINT32_MAX ? (uint32_t)call->view.source : 0U;
}

/* A GPS report's provenance (spec 2.2): the position is checked when its link control(s) passed a hard RS decode
 * (@p pos_verified); the source, target and group flag by the attribution rule from the evidence a hard-decoded
 * voice-user link control of this call gave (p25_lcw_note_checked_identity(), dsd_position_attribution_grant()), and
 * only while no other checked message of the call withdrew that talker: the trunk state machine's record of the call
 * (a repeated grant naming a special address or another source, for one) is the one record every P25 message updates,
 * so its withdrawal revokes this evidence too (p25_sm_call_source_withdrawn(), issue #800, fail closed). */
static void
p25_lcw_gps_report_ctx(const p25_lcw_ctx* ctx, const p25_lcw_gps_call* call, int pos_verified,
                       const dsd_position_origin* origin, dsd_gps_report_ctx* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->origin = origin;
    out->call_epoch = call->view.epoch;
    out->closing = call->closing;
    out->source_id = p25_lcw_gps_call_source(call);
    out->protocol = DSD_SYNC_IS_P25P1(ctx->state->lastsynctype) ? ctx->state->lastsynctype : DSD_SYNC_P25P1_POS;
    out->slot = 0U;
    out->pos_verified = pos_verified ? 1U : 0U;
    /* A TDULC's report bound to no call (p25_lcw_gps_call_get()) has no history row: falling back to the slot's
       ACTIVE call would put it on a call that TDULC did not end. */
    out->no_call_row = (uint8_t)(!ctx->allow_voice_start && !call->view.open);
    dsd_position_attribution granted;
    if (dsd_position_attribution_grant(ctx->state, &ctx->state->p25_p1_lc_attribution, &call->view, out->protocol,
                                       &granted)
        && !p25_sm_call_source_withdrawn(ctx->state, 0, call->view.epoch, granted.source)) {
        out->source_verified = 1U;
        out->target_id = granted.target;
        out->target_group = granted.group;
    }
}

static void
p25_lcw_handle_mfid90_opcode_06(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " MFID90 (Moto)");
    p25_lcw_gps_call call;
    p25_lcw_gps_call_get(ctx, &call);
    dsd_gps_report_ctx report;
    p25_lcw_gps_report_ctx(ctx, &call, ctx->lc_hard, NULL, &report);
    (void)apx_embedded_gps(ctx->opts, ctx->state, ctx->bits, &report);
}

static void
p25_lcw_handle_mfid90_opcode_00(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " MFID90 (Moto) Group Regroup Channel User (LCGRGR)");
    uint32_t sg = (uint32_t)convert_bits_into_output(&ctx->bits[32], 16);
    uint32_t src = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " SG: %d; SRC: %d;", sg, src);
    if (ctx->bits[16] == 1) {
        DSD_FPRINTF(stderr, " Res;");
    }
    if (ctx->bits[17] == 1) {
        DSD_FPRINTF(stderr, " ENC;");
    }
    if (ctx->bits[31] == 1) {
        DSD_FPRINTF(stderr, " EXT;");
    }
    // The layout is the standard Group Voice Channel User's, with the supergroup for the group. Only a hard RS decode
    // names a supergroup to the patch table; a soft one still starts the voice (issue #1136).
    if (ctx->lc_hard) {
        p25_patch_update(ctx->state, (int)sg, 1, 1);
    }
    (void)p25_lcw_accept_group_voice_user(ctx, (uint16_t)sg, src, ctx->bits[31] == 0U, 1);
    p25_lcw_note_checked_identity(ctx, sg, src, 1U, ctx->bits[31] == 0U);
}

static void
p25_lcw_handle_mfid90_opcode_01(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " MFID90 (Moto) Group Regroup Channel Update (LCGRGU)");
    uint32_t sg = (uint32_t)convert_bits_into_output(&ctx->bits[24], 16);
    uint32_t ch = (uint32_t)convert_bits_into_output(&ctx->bits[56], 16);
    DSD_FPRINTF(stderr, " SG: %d; CH: %04X;", sg, ch);
    if (ctx->bits[16] == 1) {
        DSD_FPRINTF(stderr, " Res;");
    }
    if (ctx->bits[17] == 1) {
        DSD_FPRINTF(stderr, " ENC;");
    }

    if (sg != 0U && ch != 0U) {
        char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
        DSD_SNPRINTF(notice, sizeof notice, "Regroup Ch: %04X SG: %u; ", (unsigned)ch, (unsigned)sg);
        p25_lcw_publish_activity(ctx->state, 0U, DSD_CALL_KIND_GROUP_VOICE, sg, 0U, (uint16_t)ch, notice);
        const uint16_t channels[1] = {(uint16_t)ch};
        const uint16_t groups[1] = {(uint16_t)sg};
        const int svcs[1] = {P25_SM_SVC_UNKNOWN};
        p25_lcw_offer_preemption(ctx, channels, groups, svcs, 1);
        if (ctx->lc_hard) {
            /* A hard-decoded update names its supergroup to an assignment it took (spec 2.20). */
            p25_sm_note_regroup_grant(p25_sm_get_ctx(), (int)sg);
        }
    } else {
        (void)dsd_recent_activity_clear(ctx->state, 0U);
    }
}

static void
p25_lcw_handle_mfid90_opcode_02(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " MFID90 (Moto) Failsoft");
    DSD_FPRINTF(stderr, " Data:");
    for (int bi = 16; bi + 8 <= 72; bi += 8) {
        uint8_t b = (uint8_t)convert_bits_into_output(&ctx->bits[bi], 8);
        DSD_FPRINTF(stderr, " %02X", b);
    }
}

/* The members of a regroup Add or Delete are printed first; the patch table changes only from a hard RS decode
   (p25_lcw_checked(), issue #1136): a soft Delete naming the supergroup would otherwise end the whole patch. */
static void
p25_lcw_handle_mfid90_opcode_03(p25_lcw_ctx* ctx) {
    uint32_t sg = (uint32_t)convert_bits_into_output(&ctx->bits[16], 16);
    uint32_t ga1 = (uint32_t)convert_bits_into_output(&ctx->bits[32], 16);
    uint32_t ga2 = (uint32_t)convert_bits_into_output(&ctx->bits[48], 16);
    const int add1 = ga1 != 0 && ga1 != sg;
    const int add2 = ga2 != 0 && ga2 != sg;
    DSD_FPRINTF(stderr, " MFID90 (Moto) Group Regroup Add");
    DSD_FPRINTF(stderr, " SG: %u;", (unsigned)sg);
    if (add1) {
        DSD_FPRINTF(stderr, " GA1: %u;", (unsigned)ga1);
    }
    if (add2) {
        DSD_FPRINTF(stderr, " GA2: %u;", (unsigned)ga2);
    }
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    if (add1) {
        p25_patch_add_wgid(ctx->state, (int)sg, (int)ga1);
    }
    if (add2) {
        p25_patch_add_wgid(ctx->state, (int)sg, (int)ga2);
    }
}

static void
p25_lcw_handle_mfid90_opcode_04(p25_lcw_ctx* ctx) {
    uint32_t sg = (uint32_t)convert_bits_into_output(&ctx->bits[16], 16);
    uint32_t ga1 = (uint32_t)convert_bits_into_output(&ctx->bits[32], 16);
    uint32_t ga2 = (uint32_t)convert_bits_into_output(&ctx->bits[48], 16);
    DSD_FPRINTF(stderr, " MFID90 (Moto) Group Regroup Delete");
    DSD_FPRINTF(stderr, " SG: %u;", (unsigned)sg);
    if (ga1 != 0) {
        DSD_FPRINTF(stderr, " GA1: %u;", (unsigned)ga1);
    }
    if (ga2 != 0) {
        DSD_FPRINTF(stderr, " GA2: %u;", (unsigned)ga2);
    }
    if (!p25_lcw_checked(ctx)) {
        return;
    }
    // A Delete that lists the SG itself ends the whole patch (p25_patch_remove_wgid()).
    if (ga1 != 0) {
        p25_patch_remove_wgid(ctx->state, (int)sg, (int)ga1);
    }
    if (ga2 != 0) {
        p25_patch_remove_wgid(ctx->state, (int)sg, (int)ga2);
    }
}

static void
p25_lcw_handle_mfid90_opcode_05(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " MFID90 (Moto) System Information (BSI)");
    DSD_FPRINTF(stderr, " Data:");
    for (int bi = 16; bi + 8 <= 72; bi += 8) {
        uint8_t b = (uint8_t)convert_bits_into_output(&ctx->bits[bi], 8);
        DSD_FPRINTF(stderr, " %02X", b);
    }
    if (ctx->opts->frontend_display.show_p25_callsign_decode
        && (ctx->state->p2_wacn != 0 || ctx->state->p2_sysid != 0)) {
        char callsign[7];
        p25_wacn_sysid_to_callsign((uint32_t)ctx->state->p2_wacn, (uint16_t)ctx->state->p2_sysid, callsign);
        DSD_FPRINTF(stderr, " [%s]", callsign);
    }
}

/* The P25 Phase 1 call this link control speaks for, into @p call: from an LDU1, only the open call, since a new
 * transmission's first LDU1 decodes before its own call opens and the ended one is the previous transmission's; from a
 * TDULC, which ends its call before its link control is read, also the call it ended or whose end it repeats
 * (p25_lcw_from_tdulc()), never an older ended call the slot still holds. */
static int
p25_lcw_call(const p25_lcw_ctx* ctx, dsd_call_snapshot* call) {
    if (p25p1_current_call(ctx->state, call)) {
        return 1;
    }
    return !ctx->allow_voice_start && ctx->ended_epoch != 0U && p25p1_open_or_ended_call(ctx->state, call)
           && call->epoch == ctx->ended_epoch;
}

static void
p25_lcw_handle_mfid90_opcode_0f(p25_lcw_ctx* ctx) {
    uint32_t src = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " MFID90 (Moto) Talker EOT; SRC: %d;", src);
    DSD_MEMSET(ctx->state->dmr_pdu_sf[0], 0, sizeof(ctx->state->dmr_pdu_sf[0]));
    dsd_call_snapshot call;
    const int target = p25_lcw_call(ctx, &call) ? (int)call.ota_target_id : 0;
    p25_sm_emit_end_call_at(ctx->opts, ctx->state, 0, target, (int)src, dsd_decode_now_mono_s());
}

static void
p25_lcw_handle_mfid90_opcode_0a(p25_lcw_ctx* ctx) {
    uint16_t group = (uint16_t)convert_bits_into_output(&ctx->bits[32], 16);
    uint32_t source = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
    DSD_FPRINTF(stderr, " MFID90 (Moto) Emergency Alarm Activation");
    DSD_FPRINTF(stderr, " Group: %u Source: %u;", group, source);
    DSD_FPRINTF(stderr, " %s** EMERGENCY **%s", KRED, KYEL);
}

static void
p25_lcw_handle_mfid90_opcode_15(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " MFID90 (Moto) Talker Alias Header");
    if (p25_lcw_retained_call_in_doubt(ctx)) {
        DSD_MEMSET(&ctx->state->p25_apx_alias_rx[0], 0, sizeof(ctx->state->p25_apx_alias_rx[0]));
        DSD_FPRINTF(stderr, " (talker in doubt; not assembled)");
        return;
    }
    apx_embedded_alias_header_phase1(ctx->opts, ctx->state, 0, ctx->bits);
}

static void
p25_lcw_handle_mfid90_opcode_17(p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " MFID90 (Moto) Talker Alias Blocks");
    if (p25_lcw_retained_call_in_doubt(ctx)) {
        DSD_MEMSET(&ctx->state->p25_apx_alias_rx[0], 0, sizeof(ctx->state->p25_apx_alias_rx[0]));
        DSD_FPRINTF(stderr, " (talker in doubt; not assembled)");
        return;
    }
    apx_embedded_alias_blocks_phase1(ctx->opts, ctx->state, 0, ctx->bits);
}

static int
p25_lcw_dispatch_mfid90(p25_lcw_ctx* ctx) {
    static const p25_lcw_handler_entry handlers[] = {
        {0x00, p25_lcw_handle_mfid90_opcode_00}, {0x01, p25_lcw_handle_mfid90_opcode_01},
        {0x02, p25_lcw_handle_mfid90_opcode_02}, {0x03, p25_lcw_handle_mfid90_opcode_03},
        {0x04, p25_lcw_handle_mfid90_opcode_04}, {0x05, p25_lcw_handle_mfid90_opcode_05},
        {0x06, p25_lcw_handle_mfid90_opcode_06}, {0x0A, p25_lcw_handle_mfid90_opcode_0a},
        {0x0F, p25_lcw_handle_mfid90_opcode_0f}, {0x15, p25_lcw_handle_mfid90_opcode_15},
        {0x17, p25_lcw_handle_mfid90_opcode_17},
    };

    for (size_t i = 0; i < (sizeof(handlers) / sizeof(handlers[0])); i++) {
        if (handlers[i].key == ctx->lc_opcode) {
            handlers[i].fn(ctx);
            return 1;
        }
    }
    return 0;
}

/* Longest wait between an L3Harris GPS Part A and its Part B on the decode clock. The halves ride in successive link
 * controls (an LDU1 every 360 ms); the window allows a few lost between them. */
#define P25_HARRIS_GPS_PAIR_WINDOW_MS 2000U

static void
p25_lcw_harris_gps_part_a(p25_lcw_ctx* ctx, uint8_t even) {
    DSD_FPRINTF(stderr, " MFIDA4 (Harris) GPS Update Part A");
    if (p25_lcw_talker_in_doubt(ctx)) {
        DSD_MEMSET(&ctx->state->p25_p1_harris_part_a, 0, sizeof(ctx->state->p25_p1_harris_part_a));
        DSD_FPRINTF(stderr, " (talker in doubt; not paired)");
        return;
    }
    p25_lcw_gps_call call;
    p25_lcw_gps_call_get(ctx, &call);
    p25_p1_harris_gps_part_a* a = &ctx->state->p25_p1_harris_part_a;
    DSD_MEMSET(a, 0, sizeof(*a));
    for (size_t i = 0; i < sizeof(a->octets); i++) {
        a->octets[i] = (uint8_t)convert_bits_into_output(&ctx->bits[16U + (8U * i)], 8);
    }
    a->even = even;
    a->hard = ctx->lc_hard;
    a->source = p25_lcw_gps_call_source(&call);
    a->epoch = call.view.epoch;
    a->stored_mono_ms = dsd_decode_now_mono_ms();
    dsd_position_origin_capture(ctx->opts, ctx->state, &a->origin);
    a->valid = 1U;
}

/* Why the pending Part A @p a cannot pair with a Part B of @p even parity heard on @p call; NULL when it can. */
static const char*
p25_lcw_harris_gps_unpaired(const dsd_state* state, const p25_p1_harris_gps_part_a* a, const p25_lcw_gps_call* call,
                            uint8_t even) {
    if (!a->valid) {
        return "Missing GPS Part A";
    }
    // Both halves must come from one transmission of one source (spec 2.2): with no call open, nothing binds them.
    if (a->epoch == 0U) {
        return "GPS Part A outside a call";
    }
    if (a->even != even) {
        return "GPS Part A of another update";
    }
    if (a->epoch != call->view.epoch || a->source != p25_lcw_gps_call_source(call)) {
        return "GPS Part A of another call";
    }
    /* Heard on another reception (a retune, another system or a change of P25 phase since, issue #800): a call left
       open across it is not shown to be the one the Part B rides on. */
    if (!dsd_position_origin_matches(state, &a->origin)) {
        return "GPS Part A of another reception";
    }
    const uint64_t now_ms = dsd_decode_now_mono_ms();
    if (now_ms < a->stored_mono_ms || now_ms - a->stored_mono_ms > P25_HARRIS_GPS_PAIR_WINDOW_MS) {
        return "GPS Part A expired";
    }
    return NULL;
}

static void
p25_lcw_harris_gps_part_b(p25_lcw_ctx* ctx, uint8_t even) {
    DSD_FPRINTF(stderr, " MFIDA4 (Harris) GPS Update Part B");
    // The pending Part A is used or dropped here, whatever the outcome.
    const p25_p1_harris_gps_part_a a = ctx->state->p25_p1_harris_part_a;
    DSD_MEMSET(&ctx->state->p25_p1_harris_part_a, 0, sizeof(ctx->state->p25_p1_harris_part_a));
    if (p25_lcw_talker_in_doubt(ctx)) {
        DSD_FPRINTF(stderr, " (talker in doubt; not paired)");
        return;
    }
    p25_lcw_gps_call call;
    p25_lcw_gps_call_get(ctx, &call);
    const char* unpaired = p25_lcw_harris_gps_unpaired(ctx->state, &a, &call, even);
    if (unpaired != NULL) {
        DSD_FPRINTF(stderr, " %s", unpaired);
        return;
    }
    uint8_t body[DSD_HARRIS_GPS_BODY_OCTETS];
    DSD_MEMCPY(body, a.octets, sizeof(a.octets));
    for (size_t i = 0; i < 7U; i++) {
        body[7U + i] = (uint8_t)convert_bits_into_output(&ctx->bits[16U + (8U * i)], 8);
    }
    dsd_gps_report_ctx report;
    p25_lcw_gps_report_ctx(ctx, &call, a.hard && ctx->lc_hard, &a.origin, &report);
    (void)nmea_harris(ctx->opts, ctx->state, body, &report);
}

/* One L3Harris alias block, joined only to blocks of its own transmission (issue #1102). A terminator speaks for the
 * call it ended or for none (p25_lcw_call()), and its first block opens no alias: nothing of its transmission follows.
 * An LDU1's with no call open belongs to a transmission not named yet, never to the ended call's blocks. */
static void
p25_lcw_harris_alias_block(const p25_lcw_ctx* ctx) {
    dsd_call_snapshot call;
    const int own = p25_lcw_call(ctx, &call);
    const int terminator = !ctx->allow_voice_start;
    if (terminator && (!own || ctx->lc_opcode == 0x32)) {
        dsd_p25_l3h_alias_break(ctx->state, 0U);
        return;
    }
    if (!own && ctx->state->p25_l3h_alias_phase1[0].transmission != 0U) {
        dsd_p25_l3h_alias_break(ctx->state, 0U);
    }
    l3h_embedded_alias_blocks_phase1(ctx->opts, ctx->state, 0, ctx->bits);
}

static int
p25_lcw_dispatch_mfid_a4(p25_lcw_ctx* ctx) {
    if (ctx->lc_opcode > 0x31 && ctx->lc_opcode < 0x36) {
        DSD_FPRINTF(stderr, " MFIDA4 (Harris) Talker Alias Blocks");
        if (p25_lcw_talker_in_doubt(ctx)) {
            DSD_MEMSET(&ctx->state->p25_l3h_alias_phase1[0], 0, sizeof(ctx->state->p25_l3h_alias_phase1[0]));
            DSD_FPRINTF(stderr, " (talker in doubt; not assembled)");
            return 1;
        }
        /* The blocks have no check of their own: a soft decode is not assembled, and what was being assembled goes,
           so a later hard block cannot join an older header (issue #1136). */
        if (!p25_lcw_checked(ctx)) {
            DSD_MEMSET(&ctx->state->p25_l3h_alias_phase1[0], 0, sizeof(ctx->state->p25_l3h_alias_phase1[0]));
            return 1;
        }
        p25_lcw_harris_alias_block(ctx);
        return 1;
    }

    // L3Harris GPS update (TIA-102.AABF-D-1 §7.3.35-36): LCO 42/43 for odd-numbered updates, 44/45 for even ones.
    if (ctx->lc_opcode == 0x2A || ctx->lc_opcode == 0x2C) {
        p25_lcw_harris_gps_part_a(ctx, (uint8_t)(ctx->lc_opcode == 0x2C));
        return 1;
    }

    if (ctx->lc_opcode == 0x2B || ctx->lc_opcode == 0x2D) {
        p25_lcw_harris_gps_part_b(ctx, (uint8_t)(ctx->lc_opcode == 0x2D));
        return 1;
    }

    if (ctx->lc_format == 0x0A) {
        uint32_t unk = (uint32_t)convert_bits_into_output(&ctx->bits[16], 8);
        uint32_t src = (uint32_t)convert_bits_into_output(&ctx->bits[24], 24);
        uint32_t tgt = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
        DSD_FPRINTF(stderr, " MFIDA4 (Harris) 0x0A Data/Return-to-Control Indication; UNK: %02X; SRC: %u; TGT: %u;",
                    (unsigned)unk, (unsigned)src, (unsigned)tgt);
        return 1;
    }

    return 0;
}

/* A Tait talker alias's eight 7-bit characters, printed as tait_iso7_embedded_alias_decode() prints them. */
static void
p25_lcw_print_tait_alias(const p25_lcw_ctx* ctx) {
    for (int i = 0; i < 8; i++) {
        DSD_FPRINTF(stderr, "%c", (char)convert_bits_into_output(&ctx->bits[16 + (i * 7)], 7));
    }
}

static int
p25_lcw_dispatch_mfid_d8(p25_lcw_ctx* ctx) {
    if (ctx->lc_format == 0x00) {
        DSD_FPRINTF(stderr, " MFIDD8 (Tait) Talker Alias: ");
        if (p25_lcw_talker_in_doubt(ctx)) {
            DSD_FPRINTF(stderr, "(talker in doubt; not shown)");
            return 1;
        }
        /* The alias has no check of its own: a soft decode's text is shown, never learned or put on the call. */
        if (!ctx->lc_hard) {
            p25_lcw_print_tait_alias(ctx);
            (void)p25_lcw_checked(ctx);
            return 1;
        }
        tait_iso7_embedded_alias_decode(ctx->opts, ctx->state, 0, 8, ctx->bits);
        return 1;
    }
    if (ctx->lc_format == 0x01) {
        uint32_t wacn = (uint32_t)convert_bits_into_output(&ctx->bits[16], 20);
        uint16_t sysid = (uint16_t)convert_bits_into_output(&ctx->bits[36], 12);
        uint32_t src = (uint32_t)convert_bits_into_output(&ctx->bits[48], 24);
        DSD_FPRINTF(stderr, " MFIDD8 (Tait) Subscriber FQ-SUID: %05X.%03X.%d", wacn, sysid, src);
        if (wacn != 0) {
            ctx->state->p25_src_nid = wacn;
        }
        p25_lcw_note_tait_fq_suid(ctx);
        return 1;
    }
    return 0;
}

static int
p25_lcw_dispatch_vendor_format(p25_lcw_ctx* ctx) {
    if (ctx->lc_mfid == 0x90) {
        return p25_lcw_dispatch_mfid90(ctx);
    }
    if (ctx->lc_mfid == 0xA4) {
        return p25_lcw_dispatch_mfid_a4(ctx);
    }
    if (ctx->lc_mfid == 0xD8) {
        return p25_lcw_dispatch_mfid_d8(ctx);
    }
    return 0;
}

static void
p25_lcw_handle_unknown_vendor(const p25_lcw_ctx* ctx) {
    DSD_FPRINTF(stderr, " Unknown Format %02X MFID %02X ", ctx->lc_format, ctx->lc_mfid);
    if (ctx->lc_mfid == 0x90) {
        DSD_FPRINTF(stderr, "(Moto)");
    } else if (ctx->lc_mfid == 0xA4) {
        DSD_FPRINTF(stderr, "(Harris)");
    } else if (ctx->lc_mfid == 0xD8) {
        DSD_FPRINTF(stderr, "(Tait)");
    }
}

static void
p25_lcw_decode(dsd_opts* opts, dsd_state* state, uint8_t lcw_bits[], uint8_t irrecoverable_errors,
               uint8_t allow_voice_start, const dsd_event_closing_call* closing, uint64_t ended_epoch,
               const dsd_p25p1_unit_place* entry) {
    if (opts == NULL || state == NULL || lcw_bits == NULL) {
        return;
    }

    p25_lcw_ctx ctx;
    DSD_MEMSET(&ctx, 0, sizeof(ctx));
    ctx.opts = opts;
    ctx.state = state;
    ctx.bits = lcw_bits;
    ctx.lc_format = (uint8_t)convert_bits_into_output(&lcw_bits[0], 8);
    ctx.lc_opcode = (uint8_t)convert_bits_into_output(&lcw_bits[2], 6);
    ctx.lc_mfid = (uint8_t)convert_bits_into_output(&lcw_bits[8], 8);
    ctx.lc_svcopt = (uint8_t)convert_bits_into_output(&lcw_bits[p25_lcw_service_options_bit(ctx.lc_format)], 8);
    ctx.lc_pf = lcw_bits[0];
    ctx.lc_sf = lcw_bits[1];
    ctx.allow_voice_start = allow_voice_start;
    /* Checked only from a hard RS decode that corrected every error: not a soft-erasure retry (spec 2.20), and not a
       caller's uncorrectable verdict (the CRC/FEC publication rule). */
    ctx.lc_hard = (uint8_t)(state->p25_p1_lcw_soft == 0U && irrecoverable_errors == 0U);
    ctx.closing = closing;
    ctx.ended_epoch = ended_epoch;
    /* The Source ID Extension is the next link control after its request: this one, whatever it is, takes the request
       (issue #1062). */
    ctx.entry = allow_voice_start ? entry : NULL;
    ctx.sidext = state->p25_p1_sidext;
    dsd_state_p25p1_sidext_clear(state);
    ctx.is_standard_mfid = (ctx.lc_sf == 1) || ctx.lc_mfid == 0 || ctx.lc_mfid == 1;

    if (ctx.lc_pf == 1) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, " LCW Protected ");
        DSD_FPRINTF(stderr, "%s", KNRM);
    }

    if (ctx.lc_pf == 0) {
        if (opts->payload == 1) {
            DSD_FPRINTF(stderr, " LCW");
        }

        if (ctx.is_standard_mfid) {
            if (p25_lcw_format_has_service_options(ctx.lc_format)) {
                p25_lcw_print_service_options(&ctx);
            }
            if (!p25_lcw_dispatch_standard_format(&ctx)) {
                p25_lcw_handle_unknown_standard(&ctx);
            }
        } else if (!p25_lcw_dispatch_vendor_format(&ctx)) {
            p25_lcw_handle_unknown_vendor(&ctx);
        }
    }

    DSD_FPRINTF(stderr, "\n");
}

void
p25_lcw(dsd_opts* opts, dsd_state* state, uint8_t lcw_bits[], uint8_t irrecoverable_errors) {
    p25_lcw_decode(opts, state, lcw_bits, irrecoverable_errors, 1, NULL, 0U, NULL);
}

void
p25_lcw_at(dsd_opts* opts, dsd_state* state, uint8_t lcw_bits[], uint8_t irrecoverable_errors,
           const dsd_p25p1_unit_place* entry) {
    p25_lcw_decode(opts, state, lcw_bits, irrecoverable_errors, 1, NULL, 0U, entry);
}

void
p25_lcw_from_tdulc(dsd_opts* opts, dsd_state* state, uint8_t lcw_bits[], uint8_t irrecoverable_errors,
                   const dsd_event_closing_call* closing, uint64_t ended_epoch) {
    p25_lcw_decode(opts, state, lcw_bits, irrecoverable_errors, 0, closing, ended_epoch, NULL);
}
