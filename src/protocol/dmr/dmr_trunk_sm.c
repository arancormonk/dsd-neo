// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 *
 * DMR Tier III trunking state machine - event-driven, tick-based.
 */

#include <dsd-neo/core/call_channel.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include "dmr_slot_reset.h"
#include "dmr_vcrypt.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

void dmr_reset_blocks(dsd_opts* opts, dsd_state* state);

#define DMR_CC_PROBE_GRACE_S  2.0
#define DMR_CC_TUNE_TIMEOUT_S 5.0
/* How recent a slot's last accepted voice must be for a voice sync to hold a followed call: about three superframes. */
#define DMR_VOICE_EVIDENCE_S  1.0
/* How long a failed rigctl frequency read is not repeated (real time: the read itself is what blocks). */
#define DMR_RX_QUERY_RETRY_S  2.0
/* How old a rigctl reading a parked XPT site's return rests on may be (real time): the rig's own knob announces no move. */
#define DMR_RX_REREAD_S       5.0
/* How long after its last accepted voice a slot's voice still counts as live: DMR voice frames are ~60 ms apart. */
#define DMR_VOICE_STALE_S     0.2

/* Follows so far (dmr_sm_follow_count()): not in the context, which starts over within a voice reader's reception. */
static uint32_t s_follows;

/* ============================================================================
 * Per-slot call identity
 * ============================================================================ */

static void
dmr_sm_slot_identity_clear(dmr_sm_slot_ctx_t* slot) {
    slot->target = 0U;
    slot->source = 0U;
    slot->kind = (uint8_t)DSD_CALL_KIND_UNKNOWN;
    slot->prov = (uint8_t)DMR_SM_ID_NONE;
    slot->judged_group = 0U;
    slot->data_call = 0U;
    slot->crc_flags = 0U;
    slot->channel = 0;
    slot->channel_kind = (uint8_t)DSD_CALL_CHANNEL_NONE;
    slot->channel_crc_flags = 0U;
    slot->carrier_hz = 0;
    slot->follow_m = 0.0;
    slot->call_epoch = 0U;
    slot->call_floor = 0U;
    slot->call_seen_m = 0.0;
    slot->gap = 0U;
}

static void
dmr_sm_slots_reset(dmr_sm_ctx_t* ctx) {
    for (int s = 0; s < 2; s++) {
        ctx->slots[s].voice_active = 0;
        ctx->slots[s].last_active_m = 0.0;
        dmr_sm_slot_identity_clear(&ctx->slots[s]);
    }
    ctx->vc_acquire_slots = 0;
    ctx->vc_cleared_slots = 0;
    ctx->vc_reacquire_m = 0.0;
}

/* A follow takes the carrier the slots' records belong to. One that leaves the carrier the receiver was on (@p leaves)
   starts afresh; one that adopts the carrier the receiver is already on (@p carrier_hz) keeps that carrier's calls as
   they are, their records (identity, binding, follow time) and voice timers alike, so a resident call followed in place
   goes on as the same call. A record of another carrier is dropped either way. */
static void
dmr_sm_slots_take_carrier(dmr_sm_ctx_t* ctx, long carrier_hz, int leaves) {
    if (leaves) {
        dmr_sm_slots_reset(ctx);
        return;
    }
    for (int s = 0; s < 2; s++) {
        if (ctx->slots[s].carrier_hz != carrier_hz) {
            dmr_sm_slot_identity_clear(&ctx->slots[s]);
        }
    }
    ctx->vc_acquire_slots = 0;
    ctx->vc_cleared_slots = 0;
    ctx->vc_reacquire_m = 0.0;
}

/* Whether the record names a call: one whose identity is known, and not a call that is over (gap). */
static int
dmr_sm_slot_identity_known(const dmr_sm_slot_ctx_t* slot) {
    return slot->kind != (uint8_t)DSD_CALL_KIND_UNKNOWN && slot->prov != (uint8_t)DMR_SM_ID_NONE && !slot->gap;
}

/* A fresh identity in @p slot (no call bound yet: dmr_sm_slot_name() binds it), followed since @p follow_m. */
static void
dmr_sm_slot_identity_set(dmr_sm_slot_ctx_t* slot, dsd_call_kind kind, uint32_t target, uint32_t source,
                         int judged_group, int data_call, dmr_sm_identity_prov_e prov, int channel, long carrier_hz,
                         double follow_m) {
    dmr_sm_slot_identity_clear(slot);
    slot->follow_m = follow_m;
    slot->target = target;
    slot->source = source;
    slot->kind = (uint8_t)kind;
    slot->prov = (uint8_t)prov;
    slot->judged_group = (uint8_t)(judged_group != 0);
    slot->data_call = (uint8_t)(data_call != 0);
    slot->channel = channel;
    slot->carrier_hz = carrier_hz;
}

/* The followed slot's call is no longer the one the followed grant named: the grant's identity stands for nothing on
   the carrier any more (no fallback for the slot, no publication into the call there). */
static void
dmr_sm_drop_grant_identity(dmr_sm_ctx_t* ctx, int slot) {
    if (ctx->state == DMR_SM_TUNED && slot == ctx->vc_slot) {
        ctx->vc_identity_known = 0;
        ctx->vc_identity_published = 1;
    }
}

/* Whether the record's call is a carrier the machine follows (TUNED there): its gaps are the conversation's. */
static int
dmr_sm_slot_on_followed_carrier(const dmr_sm_ctx_t* ctx, const dmr_sm_slot_ctx_t* rec) {
    return ctx->state == DMR_SM_TUNED && rec->carrier_hz > 0 && rec->carrier_hz == ctx->vc_freq_hz;
}

/* The bound call @p call is the record's: it holds while active, and once ended only on the followed carrier within
   the hangtime (a conversation is held in its gaps); a resident call's identity ends with it. */
static void
dmr_sm_slot_identity_track(dmr_sm_ctx_t* ctx, int s, const dsd_call_snapshot* call, double now_m) {
    dmr_sm_slot_ctx_t* rec = &ctx->slots[s];
    if (rec->gap) {
        return;
    }
    if (call->phase == DSD_CALL_PHASE_ACTIVE) {
        rec->call_seen_m = now_m;
        return;
    }
    if (call->ended_m > 0.0) {
        rec->call_seen_m = call->ended_m;
    }
    if (dmr_sm_slot_on_followed_carrier(ctx, rec) && (now_m - rec->call_seen_m) < ctx->hangtime_s) {
        return;
    }
    dmr_sm_slot_identity_clear(rec);
    dmr_sm_drop_grant_identity(ctx, s);
}

/* What names one call on a slot: its policy class, its kind (voice or data), and its talkgroup, or for a private call
   its two parties. */
typedef struct {
    uint8_t group;
    uint8_t data;
    uint32_t target;
    uint32_t source;
} dmr_sm_call_key_t;

static dmr_sm_call_key_t
dmr_sm_record_key(const dmr_sm_slot_ctx_t* rec) {
    const dmr_sm_call_key_t key = {
        .group = (uint8_t)(rec->judged_group != 0U),
        .data = (uint8_t)(rec->data_call != 0U),
        .target = rec->target,
        .source = rec->source,
    };
    return key;
}

/* Whether @p a and @p b name one call: the same class and kind (a data call and a voice call to one radio are two
   calls), and the same talkgroup, or for a private call the same two parties (either way round: the reply of the
   call). The rule an in-place repeat (dmr_sm_grant_names_call()), a kept follow time (dmr_sm_slot_name()) and a
   binding (dmr_sm_call_names_other()) share. */
static int
dmr_sm_call_keys_match(const dmr_sm_call_key_t* a, const dmr_sm_call_key_t* b) {
    if (a->group != b->group || a->data != b->data) {
        return 0;
    }
    if (a->group) {
        return a->target == b->target;
    }
    return (a->target == b->target && a->source == b->source) || (a->target == b->source && a->source == b->target);
}

/* Whether a canonical private call to @p target from @p source (0: not known yet) names another pair than @p named:
   its target is neither party, or its source, once both are known, is not the other one. */
static int
dmr_sm_call_names_other_pair(uint64_t target, uint64_t source, const dmr_sm_slot_ctx_t* named) {
    uint64_t other = 0U;
    if (target == named->target) {
        other = named->source;
    } else if (target == named->source) {
        other = named->target;
    } else {
        return 1;
    }
    return source != 0U && other != 0U && source != other;
}

/* Whether canonical call @p call names another call than @p named (dmr_sm_call_keys_match(), what the call does not
   name yet left open): another class (a group call for a private one, or the reverse: a talkgroup and a unit may share
   a number), another media (voice, late-entry voice of no class included, for a data one, or the reverse), another
   talkgroup, or for a private call another pair. A call that names nothing yet names no other call. */
static int
dmr_sm_call_names_other(const dsd_call_snapshot* call, const dmr_sm_slot_ctx_t* named) {
    // Late-entry voice without an LC (DSD_CALL_KIND_VOICE, mark_vocoder_call_media()) is voice of either class.
    const int voice = call->kind == DSD_CALL_KIND_GROUP_VOICE || call->kind == DSD_CALL_KIND_PRIVATE_VOICE
                      || call->kind == DSD_CALL_KIND_VOICE;
    if ((call->kind == DSD_CALL_KIND_GROUP_VOICE && !named->judged_group)
        || (call->kind == DSD_CALL_KIND_PRIVATE_VOICE && named->judged_group)
        || (call->kind == DSD_CALL_KIND_DATA && !named->data_call) || (voice && named->data_call)) {
        return 1;
    }
    const uint64_t target = call->policy_target_id != 0U ? call->policy_target_id : call->ota_target_id;
    if (target == 0U) {
        return 0;
    }
    if (named->judged_group) {
        return target != named->target;
    }
    return dmr_sm_call_names_other_pair(target, call->ota_source_id, named);
}

/* Bind @p slot's identity to the canonical call it names, and let it go when that call is over. An identity awaiting
   its call binds to the first one to begin on the slot after it was named (a resumed older call is not it) that names
   no other call (dmr_sm_call_names_other(): a data grant's never binds a voice call, late-entry voice included, nor
   one of another address class or pair). Another
   call on the slot ends the identity; on the followed carrier, one that began within the hangtime of the named call
   leaves a gap record (unknown) whose renaming as the same call keeps the follow time. A new call never inherits the
   identity, and the followed grant's identity no longer stands for the slot either. */
static void
dmr_sm_slot_identity_refresh(dmr_sm_ctx_t* ctx, const dsd_state* state, int s, double now_m) {
    dmr_sm_slot_ctx_t* rec = &ctx->slots[s];
    if (!state || rec->prov == (uint8_t)DMR_SM_ID_NONE || (rec->kind == (uint8_t)DSD_CALL_KIND_UNKNOWN && !rec->gap)) {
        return;
    }
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof(call));
    const int have = dsd_call_state_get(state, (uint8_t)s, &call) > 0;
    const uint64_t current = have ? dsd_call_snapshot_transmission(&call) : 0U;
    if (rec->call_epoch == 0U) {
        if (current <= rec->call_floor || dmr_sm_call_names_other(&call, rec)) {
            return; // still awaiting its call: a later one, and one that is not another call (another kind or name)
        }
        rec->call_epoch = current;
        rec->call_seen_m = now_m;
    }
    if (current != 0U && current == rec->call_epoch) {
        dmr_sm_slot_identity_track(ctx, s, &call, now_m);
        return;
    }
    const int continues = !rec->gap && current != 0U && dmr_sm_slot_on_followed_carrier(ctx, rec)
                          && (call.started_m - rec->call_seen_m) < ctx->hangtime_s;
    if (continues) {
        rec->gap = 1U;
        rec->call_epoch = current;
    } else {
        dmr_sm_slot_identity_clear(rec);
    }
    dmr_sm_drop_grant_identity(ctx, s);
}

/* Whether a checked LC names the call on the slot of @p carrier_hz now: its identity outranks any status there, for as
   long as that call lasts. */
static int
dmr_sm_slot_lc_names_call(const dmr_sm_slot_ctx_t* rec, long carrier_hz) {
    return dmr_sm_slot_identity_known(rec) && rec->prov == (uint8_t)DMR_SM_ID_LC && rec->carrier_hz == carrier_hz;
}

static void
dmr_sm_slot_identities_refresh(dmr_sm_ctx_t* ctx, const dsd_state* state, double now_m) {
    for (int s = 0; s < 2; s++) {
        dmr_sm_slot_identity_refresh(ctx, state, s, now_m);
    }
}

/* The canonical call on slot @p s that @p named names now, its transmission (0: none yet, in @p floor the slot's epoch,
   after which its call is to begin). @p force: a checked LC, which names the call it was just published on. Otherwise
   the slot's active call when it names that target (or nothing yet), and on the followed carrier only one that began
   since the receiver arrived there (t_carrier_m: a carrier adopted in place has no call from elsewhere). */
static uint64_t
dmr_sm_slot_call_for(const dmr_sm_ctx_t* ctx, const dsd_state* state, int s, const dmr_sm_slot_ctx_t* named, int force,
                     uint64_t* floor) {
    dsd_call_snapshot call;
    *floor = 0U;
    if (!state || dsd_call_state_get(state, (uint8_t)s, &call) <= 0) {
        return 0U;
    }
    *floor = call.epoch;
    if (call.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0U;
    }
    if (force) {
        return dsd_call_snapshot_transmission(&call);
    }
    if (dmr_sm_slot_on_followed_carrier(ctx, named) && call.started_m < ctx->t_carrier_m) {
        return 0U; // a call heard before the follow tune is not this carrier's
    }
    if (dmr_sm_call_names_other(&call, named)) {
        return 0U;
    }
    return dsd_call_snapshot_transmission(&call);
}

/* Whether the slot's call @p epoch (a transmission) ended but may still be reacquired at @p now_m, by the canonical
   layer's own rule and its end reason's own window (dsd_call_snapshot_may_reacquire()): the call a heal reopens keeps
   that transmission, so a record bound to it stays bound rather than awaiting a later call, which the healed call could
   never be. */
static int
dmr_sm_slot_call_may_heal(const dsd_state* state, int s, uint64_t epoch, double now_m) {
    dsd_call_snapshot call;
    if (!state || epoch == 0U || dsd_call_state_get(state, (uint8_t)s, &call) <= 0) {
        return 0;
    }
    return dsd_call_snapshot_transmission(&call) == epoch && dsd_call_snapshot_may_reacquire(&call, now_m);
}

/* Whether record @p rec describes the call @p named does: one call by dmr_sm_call_keys_match() (class, media, and
   talkgroup or pair) on the same carrier. */
static int
dmr_sm_slot_names_same_call(const dmr_sm_slot_ctx_t* rec, const dmr_sm_slot_ctx_t* named) {
    const dmr_sm_call_key_t rec_key = dmr_sm_record_key(rec);
    const dmr_sm_call_key_t named_key = dmr_sm_record_key(named);
    return rec->prov != (uint8_t)DMR_SM_ID_NONE && rec->carrier_hz == named->carrier_hz
           && dmr_sm_call_keys_match(&rec_key, &named_key);
}

/* Name the call on slot @p s (@p named, from dmr_sm_slot_identity_set()) and bind it to its canonical call. The same
   call named again (dmr_sm_slot_names_same_call(); a gap record only for the very call that followed it)
   keeps its follow time and binding, so dwell runs from the conversation's first follow; another call starts at its
   own. Named again while its call is faded but may still heal (dmr_sm_slot_call_may_heal()), it keeps that binding. */
static void
dmr_sm_slot_name(dmr_sm_ctx_t* ctx, const dsd_state* state, int s, const dmr_sm_slot_ctx_t* named, int force,
                 double now_m) {
    dmr_sm_slot_identity_refresh(ctx, state, s, now_m);
    dmr_sm_slot_ctx_t* rec = &ctx->slots[s];
    uint64_t floor = 0U;
    const uint64_t bound = dmr_sm_slot_call_for(ctx, state, s, named, force, &floor);
    const int raw = dmr_sm_slot_names_same_call(rec, named);
    const int same =
        raw && (rec->gap ? (bound != 0U && bound == rec->call_epoch) : rec->kind != (uint8_t)DSD_CALL_KIND_UNKNOWN);
    const dmr_sm_slot_ctx_t prev = *rec;
    dmr_sm_slot_identity_set(rec, (dsd_call_kind)named->kind, named->target, named->source, named->judged_group,
                             named->data_call, (dmr_sm_identity_prov_e)named->prov, named->channel, named->carrier_hz,
                             same ? prev.follow_m : named->follow_m);
    rec->crc_flags = named->crc_flags; // the naming's own provenance: every field above is the naming's
    rec->channel_kind = named->channel_kind;
    rec->channel_crc_flags = named->channel_crc_flags;
    if (bound != 0U) {
        rec->call_epoch = bound;
        rec->call_seen_m = now_m;
    } else if (same && !prev.gap && dmr_sm_slot_call_may_heal(state, s, prev.call_epoch, now_m)) {
        rec->call_epoch = prev.call_epoch; // its faded call, which a reacquisition continues
        rec->call_floor = prev.call_floor;
        rec->call_seen_m = prev.call_seen_m;
    } else {
        // Awaiting its call: the same call announced again before its voice keeps waiting for the call it awaited.
        rec->call_floor = (same && !prev.gap && prev.call_epoch == 0U) ? prev.call_floor : floor;
    }
}

/* The policy's verdict on a slot's call, judged as it was judged when followed. */
static int
dmr_sm_slot_identity_decision(const dsd_opts* opts, const dsd_state* state, const dmr_sm_slot_ctx_t* slot,
                              dsd_tg_policy_decision* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    const int rc =
        slot->judged_group
            ? dsd_tg_policy_evaluate_group_call(opts, state, slot->target, slot->source, 0, slot->data_call, out)
            : dsd_tg_policy_evaluate_private_call(opts, state, slot->source, slot->target, 0, slot->data_call, out);
    return rc == 0;
}

static int dmr_sm_grant_identity(const dmr_sm_ctx_t* ctx, dmr_sm_slot_ctx_t* out);
static int dmr_sm_grant_publishable(const dsd_state* state, int slot, int leaves);
static long dmr_sm_attributed_receiver(const dmr_sm_ctx_t* ctx, const dsd_opts* opts);
static int dmr_sm_acquire_slots(const dmr_sm_ctx_t* ctx);

/* ============================================================================
 * Internal Helpers
 * ============================================================================ */

static void
sm_log(const dsd_opts* opts, const char* tag) {
    if (opts && opts->trunk_enable == 1 && opts->verbose > 1 && tag) {
        DSD_FPRINTF(stderr, "\n[DMR SM] %s\n", tag);
    }
}

static int
sm_status_log_enabled(const dsd_opts* opts) {
    return opts && opts->trunk_enable == 1 && opts->verbose > 0;
}

static void
sm_recovery_log(const dsd_opts* opts, const char* tag) {
    if (sm_status_log_enabled(opts)) {
        DSD_FPRINTF(stderr, "\n[DMR SM] %s\n", tag);
    }
}

static long
resolve_freq(const dsd_state* state, long freq_hz, int lpcn) {
    if (freq_hz > 0) {
        return freq_hz;
    }
    if (state && lpcn > 0 && lpcn < 0xFFFF) {
        return state->trunk_chan_map[lpcn];
    }
    return 0;
}

/* Whether the receiver is on the control channel, as @p ctx knows it: a control channel is known and the receiver
   either follows one call on the control channel's own carrier (a composite control channel's payload, followed in
   place), or follows no call (trunk_is_tuned 0) on a carrier that is the control channel's where it is known
   (dmr_sm_attributed_receiver()): a hunt's probe and an operator's move keep the control channel as the anchor to
   return to while the receiver listens elsewhere. */
static int
dmr_sm_ctx_on_control_channel(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || state->trunk_cc_freq == 0) {
        return 0;
    }
    if (opts->trunk_is_tuned != 0) {
        return dmr_sm_follows(ctx, state->trunk_cc_freq);
    }
    const long receiver = ctx ? dmr_sm_attributed_receiver(ctx, opts) : 0;
    return receiver <= 0 || receiver == state->trunk_cc_freq;
}

/* Whether @p lpcn's channel-map frequency may be acted on: always on the control channel
   (dmr_sm_ctx_on_control_channel()); off it, unless the mapping was learned off the control channel and is still
   unconfirmed (dmr_lcn_trust 1). A mapping the operator imported or the heuristic filled in (0) or one learned or
   confirmed on the control channel (2) is usable anywhere. */
static int
lpcn_is_trusted(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, int lpcn) {
    if (!state || lpcn <= 0 || lpcn >= 0x1000) {
        return 1;
    }
    return state->dmr_lcn_trust[lpcn] != 1U || dmr_sm_ctx_on_control_channel(ctx, opts, state);
}

/* The carrier grant @p ev names: its explicit frequency, else its LPCN's mapped frequency where that mapping may be
   acted on (lpcn_is_trusted()); 0 when it names none. An untrusted mapping names no carrier, so the grant neither
   tunes (dmr_sm_resolve_tunable_grant()) nor reassigns the followed slot (dmr_sm_end_changed_assignment()). */
static long
dmr_sm_grant_freq(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, const dmr_sm_event_t* ev) {
    if (ev->freq_hz <= 0 && ev->lpcn > 0 && !lpcn_is_trusted(ctx, opts, state, ev->lpcn)) {
        return 0;
    }
    return resolve_freq(state, ev->freq_hz, ev->lpcn);
}

static void
set_state(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dmr_sm_state_e new_state, const char* reason) {
    if (!ctx || ctx->state == new_state) {
        return;
    }
    dmr_sm_state_e old = ctx->state;
    ctx->state = new_state;
    ctx->cc_window_lost = 0; // only tick_on_cc()'s own transition marks it, after this
    if (new_state != DMR_SM_IDLE && !ctx->cold_start_hunt) {
        ctx->cold_start_armed_m = 0.0; // only an IDLE machine keeps a startup window (issue #703)
    }

    if (sm_status_log_enabled(opts)) {
        DSD_FPRINTF(stderr, "\n[DMR SM] %s -> %s (%s)\n", dmr_sm_state_name(old), dmr_sm_state_name(new_state),
                    reason ? reason : "");
    }
}

/* The carrier judgement a tracked tune waited on (dmr_sm_note_tracked_carrier_tune()), now that its request is
   settled: @p landed says whether the receiver may have left (the tune landed, or the machine gave it up unresolved, as
   at its deadline, when it may still land), else the backend reported it failed and the receiver stayed, which leaves
   nothing. Either way the judgement is spent. */
static void
dmr_sm_leave_judgement_settle(dmr_sm_ctx_t* ctx, dsd_state* state, int landed) {
    if (ctx->cc_leave_request_id == 0U) {
        return;
    }
    const long receiver_hz = ctx->cc_leave_from_hz;
    const long freq_hz = ctx->cc_leave_to_hz;
    ctx->cc_leave_request_id = 0U;
    ctx->cc_leave_from_hz = 0;
    ctx->cc_leave_to_hz = 0;
    if (landed && state) {
        dmr_sm_note_carrier_tune(state, receiver_hz, freq_hz);
    }
}

/* A judgement whose request the machine stops tracking without resolving it (a follow replaced it, a park, a new
   tracked tune): settled by what the request says now, a pending one as landed. */
static void
dmr_sm_leave_judgement_abandon(dmr_sm_ctx_t* ctx, dsd_state* state) {
    if (ctx->cc_leave_request_id == 0U) {
        return;
    }
    const dsd_trunk_tune_result result = dsd_trunk_tuning_request_status(ctx->cc_leave_request_id, NULL);
    dmr_sm_leave_judgement_settle(ctx, state, result != DSD_TRUNK_TUNE_RESULT_FAILED);
}

/* Resolve completion before accepting any heartbeat. A successful backend tune
 * is an acquisition boundary, not decoded control-channel evidence. The carrier judgement the request carries is
 * settled with it (dmr_sm_leave_judgement_settle()). */
static int
dmr_cc_resolve_pending(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, double now_m) {
    if (ctx->cc_tune_request_id == 0U) {
        return 1;
    }
    double completed_m = 0.0;
    dsd_trunk_tune_result result = dsd_trunk_tuning_request_status(ctx->cc_tune_request_id, &completed_m);
    int expired = 0;
    if (result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        if (now_m < ctx->cc_tune_deadline_m) {
            return 0;
        }
        /* Keep frames gated until a replacement tune succeeds. Late completion
         * cannot resurrect the expired request. */
        dsd_trunk_tuning_request_publish(ctx->cc_tune_request_id, DSD_TRUNK_TUNE_RESULT_FAILED);
        result = dsd_trunk_tuning_request_status(ctx->cc_tune_request_id, &completed_m);
        sm_recovery_log(opts, "cc-tune-timeout");
        expired = 1; /* the backend may still land it: the receiver may have left */
    }
    if (ctx->cc_leave_request_id == ctx->cc_tune_request_id) {
        dmr_sm_leave_judgement_settle(ctx, state, expired || result == DSD_TRUNK_TUNE_RESULT_OK);
    }
    ctx->cc_tune_request_id = 0U;
    if (result == DSD_TRUNK_TUNE_RESULT_OK) {
        ctx->cc_acquire_start_m = completed_m > 0.0 ? completed_m : now_m;
        ctx->cc_rx_freq_hz = ctx->cc_probe_freq_hz;
        ctx->cc_rx_generation = dsd_trunk_tuning_generation();
        return 1;
    }
    ctx->cc_acquiring = 0;
    ctx->cc_retry_after_m = now_m + 2.0;
    set_state(ctx, opts, DMR_SM_HUNTING, "cc-tune-failed");
    return 0;
}

void
dmr_sm_begin_cc_acquisition(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, long freq_hz,
                            uint64_t request_id) {
    if (!ctx || !state || freq_hz <= 0) {
        return;
    }
    const int site_without_cc = ctx->site_without_cc; // the same system: what it identified itself as stays
    /* A carrier judgement this acquisition's own request carries (dmr_sm_note_tracked_carrier_tune()) waits on it; any
       other is settled by its own request first. */
    const int keep_leave = request_id != 0U && ctx->cc_leave_request_id == request_id;
    const long leave_from_hz = ctx->cc_leave_from_hz;
    const long leave_to_hz = ctx->cc_leave_to_hz;
    if (!keep_leave) {
        dmr_sm_leave_judgement_abandon(ctx, state);
    }
    dmr_sm_init_ctx(ctx, opts, state);
    ctx->site_without_cc = site_without_cc;
    state->dmr_xpt_parked = (uint8_t)(site_without_cc != 0); // a trunk-scan target's own
    if (keep_leave) {
        ctx->cc_leave_request_id = request_id;
        ctx->cc_leave_from_hz = leave_from_hz;
        ctx->cc_leave_to_hz = leave_to_hz;
    }
    ctx->cc_freq_hz = freq_hz;
    ctx->cc_probe_freq_hz = freq_hz;
    ctx->cc_acquiring = 1;
    ctx->cc_acquire_start_m = dsd_decode_now_mono_s();
    ctx->cc_tune_request_id = request_id;
    ctx->cc_tune_deadline_m = ctx->cc_acquire_start_m + DMR_CC_TUNE_TIMEOUT_S;
    ctx->state = DMR_SM_ON_CC;
    if (request_id == 0U) {
        ctx->cc_rx_freq_hz = freq_hz;
        ctx->cc_rx_generation = dsd_trunk_tuning_generation();
    }
    (void)dmr_cc_resolve_pending(ctx, opts, state, ctx->cc_acquire_start_m);
}

/* Whether the receiver is still on the carrier read as @p hz under tuning generation @p generation. An unknown reading on
   either side is told by the generation: no tune was made since. */
static int
dmr_sm_still_on(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, long hz, uint64_t generation) {
    const long receiver_hz = dmr_sm_attributed_receiver(ctx, opts);
    return hz > 0 && receiver_hz > 0 ? hz == receiver_hz : generation == dsd_trunk_tuning_generation();
}

static void
dmr_sm_note_heard_voice(dmr_sm_ctx_t* ctx, const dsd_opts* opts, double heard_m) {
    if (heard_m >= ctx->heard_voice_m) {
        ctx->heard_voice_m = heard_m;
        ctx->heard_voice_hz = dmr_sm_attributed_receiver(ctx, opts);
        ctx->heard_voice_generation = dsd_trunk_tuning_generation();
    }
}

/* The slot's active canonical call as a transmission a heal keeps, 0 for none. */
static uint64_t
dmr_sm_active_transmission(const dsd_state* state, int slot) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
               ? dsd_call_snapshot_transmission(&call)
               : 0U;
}

/* A checked voice LC named the call on @p slot of the carrier the receiver is parked on (dmr_sm_parked_call_t); on a
   followed carrier there is none. */
static void
dmr_sm_note_parked_lc(dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, int slot, int is_group,
                      uint32_t target, uint32_t source) {
    dmr_sm_parked_call_t* call = &ctx->parked_call[slot];
    if (ctx->state == DMR_SM_TUNED) {
        DSD_MEMSET(call, 0, sizeof(*call));
        return;
    }
    const uint64_t transmission = dmr_sm_active_transmission(state, slot);
    const double now_m = dsd_decode_now_mono_s();
    if (call->target != target || call->is_group != is_group || call->transmission != transmission) {
        call->since_m = now_m;
        DSD_MEMSET(&call->received, 0, sizeof(call->received));
    }
    dsd_receive_identity received;
    dsd_receive_identity_current(state, DSD_SYNC_DMR_BS_VOICE_POS, slot, &received);
    dsd_receive_identity_merge(&call->received, &received);
    call->target = target;
    call->source = source;
    call->is_group = (uint8_t)is_group;
    call->transmission = transmission;
    call->carrier_hz = dmr_sm_attributed_receiver(ctx, opts);
    call->generation = dsd_trunk_tuning_generation();
    call->lc_m = now_m;
}

static void
dmr_sm_note_parked_voice(dmr_sm_ctx_t* ctx, const dsd_state* state, int slot, double heard_m) {
    dmr_sm_parked_call_t* call = &ctx->parked_call[slot];
    const uint64_t transmission = dmr_sm_active_transmission(state, slot);
    if (transmission == 0U && call->target != 0U && call->transmission != 0U) {
        call->unbound_voice_m = heard_m;
        return;
    }
    call->voice_m = heard_m;
    call->voice_transmission = transmission;
    call->unbound_voice_m = 0.0;
}

/* Voice that waited for its call (dmr_sm_parked_call_t::unbound_voice_m) goes to the one active now. */
static void
dmr_sm_bind_parked_voice(dmr_sm_ctx_t* ctx, const dsd_state* state) {
    for (int s = 0; s < 2; s++) {
        if (ctx->parked_call[s].unbound_voice_m > 0.0 && dmr_sm_active_transmission(state, s) != 0U) {
            dmr_sm_note_parked_voice(ctx, state, s, ctx->parked_call[s].unbound_voice_m);
        }
    }
}

/* The slot identity a parked call's record names, for the policies. */
static void
dmr_sm_parked_call_identity(const dmr_sm_parked_call_t* call, long carrier_hz, dmr_sm_slot_ctx_t* out) {
    dmr_sm_slot_identity_set(out, call->is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE,
                             call->target, call->source, call->is_group, 0, DMR_SM_ID_LC, 0, carrier_hz, call->since_m);
}

/* Whether slot @p s's parked call is wanted and within its time: a hangtime from its last accepted voice, or before its
   first the two seconds a call's setup may take while its transmission is active. The policies are asked now: a Hold or
   a lockout set during the call counts. A call refused only because the radio list blocks its talker is still the call
   heard there: it holds the receiver, muted by the media gates. */
static int
dmr_sm_parked_call_wanted(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, int s, double now_m) {
    const dmr_sm_parked_call_t* call = &ctx->parked_call[s];
    if (call->target == 0U || !dmr_sm_still_on(ctx, opts, call->carrier_hz, call->generation)) {
        return 0;
    }
    const double tail_s = ctx->hangtime_s > DMR_VOICE_STALE_S ? ctx->hangtime_s : DMR_VOICE_STALE_S;
    const double voice_m = call->voice_transmission == call->transmission ? call->voice_m : 0.0; // its own alone
    const int in_time = voice_m > 0.0 ? now_m - voice_m <= tail_s
                                      : now_m - call->lc_m <= DMR_CAPPLUS_SEED_WINDOW_S
                                            && call->transmission == dmr_sm_active_transmission(state, s);
    dsd_receive_identity here;
    dsd_receive_identity_current(state, DSD_SYNC_DMR_BS_VOICE_POS, s, &here);
    if (!in_time || !dsd_receive_identity_admitted(opts, &call->received)
        || dsd_receive_identity_changed(&call->received, &here)) { // another colour code is another repeater
        return 0;
    }
    dmr_sm_slot_ctx_t id;
    dmr_sm_parked_call_identity(call, call->carrier_hz, &id);
    dsd_tg_policy_decision decision;
    return dmr_sm_slot_identity_decision(opts, state, &id, &decision)
           && (decision.tune_allowed || dsd_tg_policy_decision_only_radio_blocks(&decision));
}

/* Whether the machine's follow is the one the receiver is on: a voice channel is tuned, and it is this one. Every
   accepted voice-channel tune names its frequency in the shared trunk_vc_freq and p25_vc_freq and every return clears
   them, whichever machine made it, so a follow another machine's tune or return took the receiver from is told apart by
   them (a frequency neither names tells nothing). Both must name another: with trunking off a DMR grant writes the first
   for display and tunes nothing. */
static int
dmr_sm_ctx_follow_current(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    return ctx->state == DMR_SM_TUNED && opts->trunk_is_tuned == 1
           && (ctx->vc_freq_hz <= 0 || state->trunk_vc_freq[0] == 0 || state->trunk_vc_freq[0] == ctx->vc_freq_hz
               || state->p25_vc_freq[0] == ctx->vc_freq_hz);
}

static int
dmr_sm_ctx_foreign_follow(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    return opts->trunk_enable == 1 && opts->trunk_is_tuned == 1 && !dmr_sm_ctx_follow_current(ctx, opts, state);
}

static void
dmr_sm_forget_parked_voice(dmr_sm_ctx_t* ctx) {
    ctx->heard_voice_m = 0.0;
    ctx->heard_voice_hz = 0;
    DSD_MEMSET(ctx->parked_call, 0, sizeof(ctx->parked_call));
    ctx->parked_voice_from_m = dsd_decode_now_mono_s();
}

/* The follow another machine's tune ended (dmr_sm_retire_superseded_follow()): only this machine's own record of it
   goes. The calls, the tuner and the shared voice-channel fields are the other machine's. */
static void
dmr_sm_ctx_retire_superseded(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || ctx->state != DMR_SM_TUNED || dmr_sm_ctx_follow_current(ctx, opts, state)) {
        return;
    }
    const double tuned_m = ctx->t_tune_m;
    const double system_from_m = ctx->parked_voice_from_m; // a system replaced since is a later line
    dmr_sm_slots_reset(ctx);
    ctx->vc_freq_hz = 0;
    ctx->vc_lpcn = 0;
    ctx->vc_channel_kind = (uint8_t)DSD_CALL_CHANNEL_NONE;
    ctx->vc_tg = ctx->vc_dst = ctx->vc_src = 0;
    ctx->vc_slot = -1;
    ctx->vc_identity_known = 0;
    ctx->vc_status_follow = ctx->vc_status_grant = 0;
    ctx->t_tune_m = ctx->t_carrier_m = ctx->t_voice_m = 0.0;
    ctx->receive_check_started_m = 0.0;
    ctx->receive_check_freq_hz = 0;
    /* What was heard before this follow is over; a PI heard since the receiver came back is the parked channel's. */
    dmr_sm_forget_parked_voice(ctx);
    ctx->parked_voice_from_m = system_from_m > tuned_m ? system_from_m : tuned_m;
    ctx->cc_rx_freq_hz = 0;
    ctx->cc_rx_generation = 0U;
    ctx->t_cc_sync_m = dsd_decode_now_mono_s();
    state->trunk_sm_force_release = 0; // a release of this follow the tuner deferred: not the next follow's
    set_state(ctx, opts, DMR_SM_ON_CC, "follow-superseded");
}

dsd_trunk_tune_result
dmr_sm_return_to_cc(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, long freq_hz) {
    if (!ctx || !opts || !state || freq_hz <= 0) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    const long previous_cc = state->trunk_cc_freq;
    const long previous_p25_cc = state->p25_cc_freq;
    /* The shared return helper prefers the P25 alias. DMR supplies its own
     * destination and must not inherit that alias or its symbol profile. */
    state->p25_cc_freq = 0;
    state->trunk_cc_freq = freq_hz;
    uint64_t request_id = 0U;
    const dsd_trunk_tune_result result = dsd_trunk_tuning_hook_return_to_cc(opts, state, &request_id);
    if (!dsd_trunk_tune_result_is_ok(result)) {
        state->p25_cc_freq = previous_p25_cc;
        state->trunk_cc_freq = previous_cc;
        sm_recovery_log(opts, "cc-return-deferred-or-failed");
        return result;
    }
    state->is_con_plus = 0;
    set_state(ctx, opts, DMR_SM_ON_CC, "cc-return");
    dmr_sm_begin_cc_acquisition(ctx, opts, state, freq_hz, request_id);
    return result;
}

/* A rigctl read is a network round trip: one per tuning generation, until an operator move drops it, and a peer that
   stopped answering is asked again only after a while, since each read can block for its timeout. */
static long
dmr_cc_rigctl_frequency(const dsd_opts* opts, dmr_sm_ctx_t* ctx, uint64_t generation, int use_cache) {
    if (!ctx) {
        return dsd_rigctl_query_hook_get_current_freq_hz(opts);
    }
    if (use_cache && ctx->rx_seen_hz > 0 && ctx->rx_seen_generation == generation) {
        return ctx->rx_seen_hz;
    }
    if (ctx->rx_query_retry_m > 0.0 && dsd_realtime_mono_s() < ctx->rx_query_retry_m) {
        return 0;
    }
    const long freq = dsd_rigctl_query_hook_get_current_freq_hz(opts);
    if (freq > 0) {
        ctx->rx_seen_hz = freq;
        ctx->rx_seen_generation = generation;
        ctx->rx_query_retry_m = 0.0;
        ctx->rx_read_m = dsd_realtime_mono_s();
    } else {
        ctx->rx_query_retry_m = dsd_realtime_mono_s() + DMR_RX_QUERY_RETRY_S;
    }
    return freq;
}

static long
dmr_cc_current_frequency(const dsd_opts* opts, dmr_sm_ctx_t* ctx) {
    const uint64_t generation = dsd_trunk_tuning_generation();
    if (ctx && ctx->cc_rx_freq_hz > 0 && ctx->cc_rx_generation == generation) {
        return ctx->cc_rx_freq_hz;
    }
    if (opts->use_rigctl == 1) {
        return dmr_cc_rigctl_frequency(opts, ctx, generation, 1);
    }
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        return (long)opts->rtlsdr_center_freq;
    }
    /* Fixed audio/file inputs have no tuner query. Their seeded/probed channel
     * remains the only available frequency attribution. */
    if (!ctx) {
        return 0;
    }
    return ctx->cc_probe_freq_hz != 0 ? ctx->cc_probe_freq_hz : ctx->cc_freq_hz;
}

/* Where the receiver is now as the machine knows it: the carrier it follows, else the one it listens on (0: unknown).
   Read before a follow's tune, it says whether the follow leaves that carrier. */
static long
dmr_sm_ctx_receiver_frequency(dmr_sm_ctx_t* ctx, const dsd_opts* opts) {
    /* A rigctl readback contradicted the frequency last sent (the rig was moved with its own controls): wherever the
       machine last put the receiver, it is unknown now, which every judge counts as a leave. A client that cannot say
       just now (busy) leaves the attribution as it was. */
    if (opts->use_rigctl == 1 && dsd_rigctl_query_hook_sent_freq_unconfirmed(opts) == 1) {
        return 0;
    }
    if (ctx->state == DMR_SM_TUNED && ctx->vc_freq_hz > 0) {
        return ctx->vc_freq_hz;
    }
    return dmr_cc_current_frequency(opts, ctx);
}

/* Where the machine last put the receiver, without asking the tuner (0: unknown): the carrier it follows, else the one
   a tune of this generation put it on, else, on a rigctl peer, the frequency it last confirmed on this connection
   (dsd_opts::rigctl_sent_freq_hz, which every rigctl leg sets once the peer took it; 0 after a connect), else the RTL
   centre. For a probe or settle, which runs on the hunt's cadence and must not add a rigctl round trip; read before
   its tune. */
static long
dmr_sm_attributed_receiver(const dmr_sm_ctx_t* ctx, const dsd_opts* opts) {
    if (ctx->state == DMR_SM_TUNED && ctx->vc_freq_hz > 0) {
        return ctx->vc_freq_hz;
    }
    if (ctx->cc_rx_freq_hz > 0 && ctx->cc_rx_generation == dsd_trunk_tuning_generation()) {
        return ctx->cc_rx_freq_hz;
    }
    if (opts->use_rigctl == 1) {
        return (long)opts->rigctl_sent_freq_hz;
    }
    return opts->audio_in_type == AUDIO_IN_RTL ? (long)opts->rtlsdr_center_freq : 0;
}

/* Whether a follow to @p freq_hz leaves the carrier the receiver was on before its tune (@p receiver_hz; unknown counts
   as leaving). */
static int
dmr_sm_follow_leaves(long receiver_hz, long freq_hz) {
    return receiver_hz <= 0 || receiver_hz != freq_hz;
}

/* Where the tuner itself says it is, for a settle tune: never the attribution a tune in question may have left, nor a
   cached reading, but still with the back-off after a failed rigctl read. 0 for an input with no tuner query. */
static long
dmr_cc_tuner_frequency(const dsd_opts* opts, dmr_sm_ctx_t* ctx) {
    if (opts->use_rigctl == 1) {
        return dmr_cc_rigctl_frequency(opts, ctx, dsd_trunk_tuning_generation(), 0);
    }
    return opts->audio_in_type == AUDIO_IN_RTL ? (long)opts->rtlsdr_center_freq : 0;
}

static long
dmr_cc_anchor(const dmr_sm_ctx_t* ctx, const dsd_state* state) {
    return ctx->cc_freq_hz > 0 ? ctx->cc_freq_hz : state->trunk_cc_freq;
}

/* Whether the control-channel window still runs: a probe's two seconds from its completion, or the grace from the last
   control on a channel being listened to, either running from validated DMR content (the colour-code gate) instead
   when that is later. Sync alone, which noise can produce, never holds it. A window never stamped is not running. */
static int
dmr_cc_window_open(const dmr_sm_ctx_t* ctx, const dsd_state* state, double now_m) {
    double since = ctx->cc_acquiring ? ctx->cc_acquire_start_m : ctx->t_cc_sync_m;
    if (since <= 0.0) {
        return 0;
    }
    if (state && state->dmr_confidence_lock_m > since) {
        since = state->dmr_confidence_lock_m;
    }
    return (now_m - since) <= (ctx->cc_acquiring ? DMR_CC_PROBE_GRACE_S : ctx->cc_grace_s);
}

/* ----------------------------------------------------------------------------
 * Startup control-channel hunt (issue #703)
 *
 * A single-system session whose start frequency yields no validated control within cc_grace_s walks its channel map
 * with the ordinary hunt. Decoder thread only, like every DMR tick.
 * ---------------------------------------------------------------------------- */

static void
dmr_sm_cold_start_clear(dmr_sm_ctx_t* ctx) {
    ctx->cold_start_armed_m = 0.0;
    ctx->cold_start_hunt = 0;
    ctx->cold_start_park_pending = 0;
}

/* Whether this machine may run the startup hunt: an eligible session with no owner yet, or one DMR owns whose validated
   content named the protocol without confirming a control channel here (a data preamble, a Capacity Plus status
   naming a rest channel the map lacks, a traffic channel). A Hytera XPT site has no control channel to find. */
static int
dmr_sm_hunt_eligible(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (ctx->site_without_cc) {
        return 0;
    }
    if (dsd_state_trunk_cold_start_eligible(opts, state)) {
        return 1;
    }
    return state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_DMR && !ctx->cc_confirmed
           && dsd_state_trunk_dmr_hunt_eligible(opts, state);
}

/* The window runs from the later of its opening and the last DMR content that passed its colour-code gate: validated
   traffic means the frequency is not dead, even when it carries no control channel (a Hytera XPT call). */
static int
dmr_sm_cold_start_window_expired(const dmr_sm_ctx_t* ctx, const dsd_state* state, double now_m) {
    double start_m = ctx->cold_start_armed_m;
    if (state->dmr_confidence_lock_m > start_m) {
        start_m = state->dmr_confidence_lock_m;
    }
    return (now_m - start_m) > ctx->cc_grace_s;
}

/* Leave the startup hunt for IDLE, dropping the probe's attribution: only once the tuning layer is settled, or when
   trunking or the input went away, or where validated control named an owner. */
static void
dmr_sm_cold_start_park_now(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int keep_window,
                           const char* reason) {
    const double armed_m = ctx->cold_start_armed_m;
    dmr_sm_leave_judgement_abandon(ctx, state);
    ctx->cc_tune_request_id = 0U;
    ctx->cc_acquiring = 0;
    ctx->cc_probe_freq_hz = 0;
    ctx->cc_rx_freq_hz = 0;
    ctx->cc_retry_after_m = 0.0;
    dmr_sm_cold_start_clear(ctx);
    if (keep_window) {
        ctx->cold_start_armed_m = armed_m;
    }
    sm_recovery_log(opts, reason);
    set_state(ctx, opts, DMR_SM_IDLE, reason);
}

/* One step toward a settled tuning layer: a probe in flight is resolved here (never replaced by a new probe), any other
   tune in flight (one the machine does not track) is waited for, and only a failure is replaced, by a settle tune to
   the frequency the tuner reports, whose success makes radio and options agree and retires every older failure. A
   settle tune is tracked like a probe, its deadline included: one the backend never answers is failed at the deadline,
   as a probe is, and replaced. The machine never disowns or completes a request. 1 while the layer is not settled yet,
   0 once nothing gates frames. */
static int
dmr_sm_settle_step(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (ctx->cc_tune_request_id != 0U) {
        (void)dmr_cc_resolve_pending(ctx, opts, state, now_m);
        if (ctx->cc_tune_request_id != 0U) {
            return 1;
        }
    }
    const uint64_t newest = dsd_trunk_tuning_pending_request();
    if (newest != 0U) {
        if (dsd_trunk_tuning_request_status(newest, NULL) == DSD_TRUNK_TUNE_RESULT_PENDING) {
            return 1;
        }
        const long freq = dmr_cc_tuner_frequency(opts, ctx);
        /* On a rigctl peer the settle tunes it to the frequency it just reported, the receiver's own: that reading is
           where it is. */
        const long receiver = opts->use_rigctl == 1 ? freq : dmr_sm_attributed_receiver(ctx, opts);
        const long alias_before = state->trunk_cc_freq;
        uint64_t request_id = 0U;
        const dsd_trunk_tune_result result =
            freq > 0 ? dmr_sm_tune_to_cc(opts, state, freq, &request_id) : DSD_TRUNK_TUNE_RESULT_FAILED;
        state->trunk_cc_freq = alias_before;
        if (dsd_trunk_tune_result_is_ok(result)) {
            dmr_sm_note_tracked_carrier_tune(ctx, state, result, request_id, receiver, freq);
            ctx->cc_probe_freq_hz = freq; // its attribution goes with the settle
            ctx->cc_tune_request_id = request_id;
            ctx->cc_tune_deadline_m = now_m + DMR_CC_TUNE_TIMEOUT_S;
        }
        sm_recovery_log(opts, "settle-tune");
        return 1;
    }
    return 0;
}

/* A startup hunt parks once settled (dmr_sm_settle_step()). */
static void
dmr_sm_cold_start_settle(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, int keep_window,
                         const char* reason) {
    ctx->cold_start_park_pending = keep_window ? 1 : 2;
    if (dmr_sm_settle_step(ctx, opts, state, now_m)) {
        return;
    }
    dmr_sm_cold_start_park_now(ctx, opts, state, keep_window, reason);
}

/* After an operator move: the tuning layer settles first, a failure the move left being replaced by a settle tune to
   where the receiver now is, since a manual tune is not correlated and its success retires nothing. The new
   frequency's listening window runs from the move, or from the settle's completion when frames stayed gated past it.
   1 while unsettled: nothing else may run. */
static int
dmr_sm_settle_after_move(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (!ctx->cc_tune_superseded) {
        return 0;
    }
    if (dmr_sm_settle_step(ctx, opts, state, now_m)) {
        ctx->cc_settle_waited = 1;
        return 1;
    }
    // Frames flowed from the move, or only from now: the tune they waited for may be one no request here tracks.
    ctx->t_cc_sync_m = ctx->cc_settle_waited ? now_m : ctx->cc_moved_m;
    ctx->cc_tune_superseded = 0;
    ctx->cc_settle_waited = 0;
    ctx->cc_acquiring = 0;
    ctx->cc_retry_after_m = 0.0;
    set_state(ctx, opts, DMR_SM_ON_CC, "operator-move-settled");
    return 0;
}

/* Whether a startup hunt goes on probing; otherwise it is ended, parked, or settling toward a park. At a probe
   decision point (@p decision) an unexpired window parks it too. */
static int
dmr_sm_cold_start_gate(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, int decision) {
    const int owner_named = state->trunk_recovery_protocol != (int)DSD_TRUNK_RECOVERY_UNKNOWN
                            && (state->trunk_recovery_protocol != (int)DSD_TRUNK_RECOVERY_DMR || ctx->site_without_cc);
    if (owner_named) {
        // Another protocol's validated control named the owner, or a Hytera XPT site identified itself: the hunt ends
        // where it is, as an XPT site is followed. DMR content that named DMR without confirming a control channel
        // here (a confirmation clears the hunt in dmr_cc_note_activity_ctx()) does not end it. A grant it followed
        // stands: only the startup bookkeeping ends.
        if (ctx->state == DMR_SM_TUNED) {
            dmr_sm_cold_start_clear(ctx);
            sm_recovery_log(opts, "cold-start-owner-named");
        } else {
            dmr_sm_cold_start_park_now(ctx, opts, state, 0, "cold-start-owner-named");
        }
        return 0;
    }
    if (opts->trunk_enable != 1 || state->input_boundary != 0) {
        // The tuning layer retires failures once no tune owner is active, and the engine resets its requests when the
        // input is replaced: nothing is left for this hunt to settle.
        dmr_sm_cold_start_park_now(ctx, opts, state, 0, "cold-start-trunking-or-input-left");
        return 0;
    }
    if ((ctx->state == DMR_SM_TUNED || opts->trunk_is_tuned == 1) && !dmr_sm_hunt_eligible(ctx, opts, state)) {
        // A call the hunt followed (a grant, a Capacity Plus status) once DMR content named DMR stands: only the
        // startup bookkeeping ends, and the call's own deadlines return it.
        dmr_sm_cold_start_clear(ctx);
        sm_recovery_log(opts, "cold-start-call-followed");
        return 0;
    }
    if (!dmr_sm_hunt_eligible(ctx, opts, state) || !dsd_trunk_dmr_recovery_allowed(opts, state)) {
        dmr_sm_cold_start_settle(ctx, opts, state, now_m, 0, "cold-start-not-admitted");
        return 0;
    }
    if (ctx->cold_start_park_pending != 0) {
        dmr_sm_cold_start_settle(ctx, opts, state, now_m, ctx->cold_start_park_pending == 1,
                                 "cold-start-operator-move");
        return 0;
    }
    if (decision && !dmr_sm_cold_start_window_expired(ctx, state, now_m)) {
        dmr_sm_cold_start_settle(ctx, opts, state, now_m, 1, "cold-start-window");
        return 0;
    }
    return 1;
}

static dmr_sm_ctx_t*
dmr_cc_activity_context(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 1 || opts->trunk_is_tuned == 1) {
        return NULL;
    }
    if (opts->trunk_scan_enabled && !dsd_trunk_scan_hook_dmr_ctx()) {
        return NULL;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    if (!dmr_cc_resolve_pending(ctx, opts, state, dsd_decode_now_mono_s())) {
        return NULL;
    }
    return ctx;
}

static void
dmr_cc_note_monitor_frequency(const dsd_opts* opts, dsd_state* state, long freq_hz) {
    const long current = dmr_cc_current_frequency(opts, NULL);
    if (current > 0 && (freq_hz <= 0 || freq_hz == current)) {
        state->trunk_cc_freq = current;
    }
}

static void
dmr_cc_note_activity_ctx(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, long freq_hz) {
    const long current = dmr_cc_current_frequency(opts, ctx);
    if (current <= 0 || (freq_hz > 0 && freq_hz != current)
        || (ctx->cc_acquiring && current != ctx->cc_probe_freq_hz)) {
        return;
    }
    ctx->cc_freq_hz = current;
    ctx->cc_probe_freq_hz = current;
    ctx->cc_rx_freq_hz = current;
    ctx->cc_rx_generation = dsd_trunk_tuning_generation();
    const int acquired = !ctx->cc_confirmed || ctx->cc_acquiring;
    dmr_sm_cold_start_clear(ctx); // validated control on this frequency ends any startup hunt (issue #703)
    ctx->cc_confirmed = 1;
    ctx->cc_acquiring = 0;
    ctx->cc_retry_after_m = 0.0;
    ctx->t_cc_sync_m = dsd_decode_now_mono_s();
    state->trunk_cc_freq = current;
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = ctx->t_cc_sync_m;
    dsd_trunk_recovery_note_protocol(state, DSD_TRUNK_RECOVERY_DMR);
    if (acquired && ctx->state == DMR_SM_ON_CC) {
        sm_recovery_log(opts, "decoded-cc");
    }
    set_state(ctx, opts, DMR_SM_ON_CC, "decoded-cc");
}

void
dmr_sm_note_cc_activity(const dsd_opts* opts, dsd_state* state, long freq_hz) {
    if (opts && state && opts->trunk_enable != 1 && opts->trunk_is_tuned == 0) {
        /* Preserve decoded CC attribution in monitor mode without starting a
         * trunk state machine or giving it permission to retune. */
        dmr_cc_note_monitor_frequency(opts, state, freq_hz);
        return;
    }
    dmr_sm_ctx_t* ctx = dmr_cc_activity_context(opts, state);
    if (!ctx || ctx->site_without_cc) {
        return; // a parked XPT site has none: a message that proves another system ended the rule before this
    }
    dmr_cc_note_activity_ctx(ctx, opts, state, freq_hz);
}

static void
dmr_cc_note_heartbeat_ctx(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
    if (!ctx || !opts || !state || opts->trunk_is_tuned == 1 || !ctx->cc_confirmed || ctx->cc_acquiring
        || !dmr_cc_resolve_pending(ctx, opts, state, dsd_decode_now_mono_s())) {
        return;
    }
    /* A heartbeat is in the decode hot path. Attribute it to the completed
     * tuning boundary, without a blocking rigctl round trip per CSBK. */
    if (ctx->cc_rx_freq_hz == ctx->cc_freq_hz && dsd_trunk_tuning_frame_is_current(ctx->cc_rx_generation)) {
        ctx->t_cc_sync_m = dsd_decode_now_mono_s();
        set_state(ctx, opts, DMR_SM_ON_CC, "cc-heartbeat");
    }
}

void
dmr_sm_note_cc_heartbeat(const dsd_opts* opts, dsd_state* state) {
    dmr_sm_ctx_t* ctx = dmr_cc_activity_context(opts, state);
    dmr_cc_note_heartbeat_ctx(ctx, opts, state);
}

static int
dmr_cc_map_has_frequency(const dsd_state* state, long freq) {
    for (int i = 0; i < state->lcn_freq_count; ++i) {
        if (*dsd_state_trunk_lcn_slot_const(state, i) == freq && !dsd_state_trunk_lcn_avoid_get(state, (size_t)i)) {
            return 1;
        }
    }
    return 0;
}

static long
dmr_cc_next_mapped_candidate(dmr_sm_ctx_t* ctx, const dsd_state* state) {
    int probe_listed = 0;
    for (int tries = 0; tries < state->lcn_freq_count; ++tries) {
        if (ctx->cc_hunt_index >= state->lcn_freq_count || ctx->cc_hunt_index < 0) {
            ctx->cc_hunt_index = 0;
        }
        const int index = ctx->cc_hunt_index++;
        const long freq = *dsd_state_trunk_lcn_slot_const(state, index);
        if (freq <= 0 || dsd_state_trunk_lcn_avoid_get(state, (size_t)index)) {
            continue;
        }
        if (freq == ctx->cc_probe_freq_hz) {
            probe_listed = 1;
            continue;
        }
        /* Adjacent LSNs often name the same RF channel. */
        while (ctx->cc_hunt_index < state->lcn_freq_count
               && *dsd_state_trunk_lcn_slot_const(state, ctx->cc_hunt_index) == freq) {
            ++ctx->cc_hunt_index;
        }
        return freq;
    }
    /* No eligible alternative: keep listening without a retune on a row the radio is on. One whose tune never completed
       (a failed or expired probe) is probed again, since only a success retires the failure that gates every frame. */
    if (probe_listed
        && (ctx->cc_rx_freq_hz != ctx->cc_probe_freq_hz || !dsd_trunk_tuning_frame_is_current(ctx->cc_rx_generation))) {
        return ctx->cc_probe_freq_hz;
    }
    return 0;
}

static long
dmr_cc_next_candidate(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
    /* A startup hunt has no confirmed control channel to revisit: the shared alias a DMR message on an earlier probe
       staged (dmr_cspdu_init_cc_anchor()) names a frequency that carried no control. */
    const long anchor = ctx->cc_freq_hz > 0 ? ctx->cc_freq_hz : (ctx->cold_start_hunt ? 0 : state->trunk_cc_freq);
    if (ctx->site_without_cc) {
        return anchor; // XPT: only the frequency it parks on, retried while a failed return gates frames
    }
    const char* scan_map = dsd_trunk_scan_hook_active_chan_csv(state);
    const int user_list = opts->chan_in_file[0] != '\0' || (scan_map && scan_map[0] != '\0');
    if (user_list && state->lcn_freq_count > 0) {
        /* Revisit the anchor between alternate probes so a recovered marginal
         * CC does not wait for the whole map. Respect session avoids here too. */
        if (ctx->cc_probe_freq_hz != anchor && anchor > 0 && dmr_cc_map_has_frequency(state, anchor)) {
            return anchor;
        }
        return dmr_cc_next_mapped_candidate(ctx, state);
    }
    if (ctx->cc_probe_freq_hz != anchor && anchor > 0) {
        return anchor;
    }
    long candidate = 0;
    if (dsd_trunk_cc_candidates_next(state, dsd_decode_now_mono_s(), DSD_TRUNK_CC_CANDIDATE_CURRENT_SITE, &candidate)) {
        return candidate;
    }
    return anchor;
}

static void
dmr_cc_hunt(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (!dsd_trunk_dmr_recovery_allowed(opts, state) || opts->trunk_is_tuned == 1 || ctx->cc_retry_after_m > now_m) {
        return;
    }
    if (ctx->cold_start_hunt && !dmr_sm_cold_start_gate(ctx, opts, state, now_m, 1)) {
        return;
    }
    if (ctx->cc_window_lost && dmr_cc_window_open(ctx, state, now_m)) {
        // Validated content arrived after the window ran out: the window it holds is open again, and the frequency is
        // not left mid-transmission.
        set_state(ctx, opts, DMR_SM_ON_CC, "content-hold");
        return;
    }
    ctx->cc_window_lost = 0;
    ctx->cc_retry_after_m = now_m + 2.0;
    /* A probe is a forward start, as Next is, so it drops the row a refused Previous left to retry on the channel map,
       whatever its tune does (issue #666). */
    dsd_state_lcn_back_retry_clear(state);
    const int hunt_index = ctx->cc_hunt_index;
    dsd_trunk_cc_candidates_cursor candidates;
    dsd_trunk_cc_candidates_checkpoint(state, &candidates);
    const long freq = dmr_cc_next_candidate(ctx, opts, state);
    if (freq <= 0) {
        return;
    }
    if (freq == ctx->cc_rx_freq_hz && dsd_trunk_tuning_frame_is_current(ctx->cc_rx_generation)) {
        /* No alternate candidate: keep listening without resetting demodulation
         * every acquisition window. Only decoded control evidence confirms it. */
        ctx->cc_probe_freq_hz = freq;
        ctx->cc_acquiring = 1;
        ctx->cc_acquire_start_m = now_m;
        set_state(ctx, opts, DMR_SM_ON_CC, "cc-listen");
        return;
    }
    const long anchor = state->trunk_cc_freq;
    const long receiver = dmr_sm_attributed_receiver(ctx, opts);
    uint64_t request_id = 0U;
    const dsd_trunk_tune_result result = dmr_sm_tune_to_cc(opts, state, freq, &request_id);
    /* The shared tune helper stages a CC frequency for legacy callers. DMR
     * probes retain their return destination until a control message proves it. */
    state->trunk_cc_freq = anchor;
    if (!dsd_trunk_tune_result_is_ok(result)) {
        if (result == DSD_TRUNK_TUNE_RESULT_DEFERRED) {
            /* No retune was scheduled, so the next probe retries this pick (trunk_tuning_hooks.h, issue #666); a
               refusal keeps it passed. */
            ctx->cc_hunt_index = hunt_index;
            dsd_trunk_cc_candidates_restore(state, &candidates);
        }
        sm_recovery_log(opts, "cc-probe-deferred-or-failed");
        return;
    }
    dmr_sm_note_tracked_carrier_tune(ctx, state, result, request_id, receiver, freq);
    ctx->cc_probe_freq_hz = freq;
    ctx->cc_acquiring = 1;
    ctx->cc_acquire_start_m = dsd_decode_now_mono_s();
    ctx->cc_tune_request_id = request_id;
    ctx->cc_tune_deadline_m = ctx->cc_acquire_start_m + DMR_CC_TUNE_TIMEOUT_S;
    set_state(ctx, opts, DMR_SM_ON_CC, "cc-probe");
    (void)dmr_cc_resolve_pending(ctx, opts, state, ctx->cc_acquire_start_m);
    if (sm_status_log_enabled(opts)) {
        DSD_FPRINTF(stderr, "\n[DMR SM] CC probe %.6lf MHz; acquisition %.2f s\n", (double)freq / 1000000.0,
                    DMR_CC_PROBE_GRACE_S);
    }
}

static void
dmr_sm_tick_idle_cold_start(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (!dmr_sm_hunt_eligible(ctx, opts, state)) {
        ctx->cold_start_armed_m = 0.0;
        return;
    }
    if (ctx->cold_start_armed_m <= 0.0) {
        ctx->cold_start_armed_m = now_m;
        return;
    }
    if (!dmr_sm_cold_start_window_expired(ctx, state, now_m)) {
        return;
    }
    ctx->cold_start_hunt = 1;
    ctx->cc_retry_after_m = 0.0;
    sm_recovery_log(opts, "cold-start-hunt");
    set_state(ctx, opts, DMR_SM_HUNTING, "cold-start");
    dmr_cc_hunt(ctx, opts, state, now_m);
}

/* ============================================================================
 * Release to CC
 * ============================================================================ */

/* The receiver left the carrier whose calls the slots carried: end each one (EXPLICIT, as a retune's teardown; a
   recoverable end is made final, since nothing there can resume) and synchronize its row. */
static void
dmr_sm_end_left_calls(dsd_opts* opts, dsd_state* state) {
    const double ended_m = dsd_decode_now_mono_s();
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; ++slot) {
        if (dsd_call_state_end_ex(state, (uint8_t)slot, ended_m, DSD_CALL_END_EXPLICIT) > 0) {
            dsd_event_sync_slot(opts, state, (uint8_t)slot);
        }
    }
}

/* What a DMR tune that left a carrier forgets of the left calls' decryption, as the release does
   (dsd_engine_release_tuned_call_state()): both slots' ALG, key ID and MI, and each slot's MI chain. A rigctl tune the
   peer confirmed to another frequency starts a new symbol timeline (dsd_engine_note_rigctl_retune()), but the left
   call's crypto is the call's, not the timeline's: without this a trusted chain would step the left call's MI on and
   decrypt the next carrier's frames before their own PI or LC with it. DMR's own tunes and an operator's manual move the machine judges reach this
   (dmr_sm_note_operator_leave(), whose caller gates it on DMR owning the trunk or the owner not being known yet). With
   the owner unknown a P25 or NXDN carrier can be the one left; the move's own reset of the call tracking already
   cleared these shared fields there, so clearing them again takes nothing from it. */
static void
dmr_sm_forget_left_crypto(dsd_state* state) {
    state->payload_algid = 0;
    state->payload_algidR = 0;
    state->payload_keyid = 0;
    state->payload_keyidR = 0;
    state->payload_mi = 0;
    state->payload_miR = 0;
    state->payload_miP = 0;
    state->payload_miN = 0;
    dmr_vcrypt_forget(state, 0U);
    dmr_vcrypt_forget(state, 1U);
}

/* A follow or a status follow took the receiver off the carrier whose calls the slots carried. Nothing of those
   calls says how the next carrier's are encrypted: their privacy bit and talkgroup keys go first
   (dmr_forget_call_decryption()), then the calls end, so their final rows keep the FID their vendor annotations render
   by, then the FID (dmr_forget_call_privacy()), their ALG, key ID and MI and each slot's MI chain
   (dmr_sm_forget_left_crypto()). Until each slot's call there says whether it is encrypted, its voice is held
   (dmr_enc_class_hold()). The machine alone judges that the receiver left (a follow of the carrier it is on, a
   composite control channel's payload, keeps its calls and their privacy), whatever the tuner reads. */
static void
dmr_sm_leave_carrier(dsd_opts* opts, dsd_state* state) {
    dmr_forget_call_decryption(state);
    dmr_sm_end_left_calls(opts, state);
    dmr_forget_call_privacy(state);
    dmr_sm_forget_left_crypto(state);
    dmr_enc_class_hold(state);
}

/* A follow's tune still in flight (an RTL tune past the controller's wait, issue #834) has not left the carrier yet, and
   may never: the left calls end now, as the machine moves on, but what they say of their encryption is judged once
   @p request_id resolves (dmr_sm_resolve_tracked_tune(), dmr_sm_leave_judgement_settle()), and a tune that fails takes
   nothing from them. Called after the follow's own bookkeeping, which settles any earlier judgement. */
static void
dmr_sm_leave_carrier_once_landed(dmr_sm_ctx_t* ctx, uint64_t request_id, long receiver_hz, long freq_hz) {
    ctx->cc_leave_request_id = request_id;
    ctx->cc_leave_from_hz = receiver_hz;
    ctx->cc_leave_to_hz = freq_hz;
}

/* Whether a follow's tune that @p result answered, under @p request_id, waits to land before its carrier is judged. */
static int
dmr_sm_follow_tune_in_flight(dsd_trunk_tune_result result, uint64_t request_id) {
    return result == DSD_TRUNK_TUNE_RESULT_PENDING && request_id != 0U;
}

void
dmr_sm_note_carrier_tune(dsd_state* state, long receiver_hz, long freq_hz) {
    if (state && dmr_sm_follow_leaves(receiver_hz, freq_hz)) {
        dmr_forget_call_decryption(state);
        dmr_sm_forget_left_crypto(state);
        dmr_enc_class_hold(state);
    }
}

void
dmr_sm_note_tracked_carrier_tune(dmr_sm_ctx_t* ctx, dsd_state* state, dsd_trunk_tune_result result, uint64_t request_id,
                                 long receiver_hz, long freq_hz) {
    if (!ctx || !state) {
        return;
    }
    dmr_sm_leave_judgement_abandon(ctx, state);
    if (result == DSD_TRUNK_TUNE_RESULT_PENDING && request_id != 0U) {
        if (dmr_sm_follow_leaves(receiver_hz, freq_hz)) {
            ctx->cc_leave_request_id = request_id;
            ctx->cc_leave_from_hz = receiver_hz;
            ctx->cc_leave_to_hz = freq_hz;
        }
        return;
    }
    dmr_sm_note_carrier_tune(state, receiver_hz, freq_hz);
}

void
dmr_sm_resolve_tracked_tune(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    if (ctx->cc_leave_request_id == 0U) {
        return;
    }
    if (ctx->cc_leave_request_id == ctx->cc_tune_request_id) {
        (void)dmr_cc_resolve_pending(ctx, opts, state, dsd_decode_now_mono_s());
        return;
    }
    if (dsd_trunk_tuning_request_status(ctx->cc_leave_request_id, NULL) != DSD_TRUNK_TUNE_RESULT_PENDING) {
        dmr_sm_leave_judgement_abandon(ctx, state);
    }
}

void
dmr_sm_note_operator_leave(dsd_opts* opts, dsd_state* state, long receiver_hz, long freq_hz) {
    if (opts && state && dmr_sm_follow_leaves(receiver_hz, freq_hz)) {
        dmr_sm_leave_carrier(opts, state);
    }
}

void
dmr_sm_note_foreign_operator_leave(dsd_state* state, long receiver_hz, long freq_hz) {
    if (state && dmr_sm_follow_leaves(receiver_hz, freq_hz)) {
        dmr_forget_call_privacy(state);
        dmr_enc_class_hold(state);
    }
}

static void
dmr_sm_release_without_cc(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (state) {
        dmr_sm_end_left_calls(opts, state);
        state->is_con_plus = 0;
        state->p25_vc_freq[0] = state->p25_vc_freq[1] = 0;
        dmr_reset_blocks(opts, state);
    }
    ctx->cc_acquiring = 0;
    ctx->cc_confirmed = 0;
    dmr_sm_leave_judgement_abandon(ctx, state);
    ctx->cc_tune_request_id = 0U;
}

/* The teardown every release shares, once the destination of the tuner is settled. `cc_returned`
 * says whether a control-channel tune is following this release: when none is -- no CC to return
 * to, or a caller that owns the tuner and is moving it itself -- the call rows and DMR block
 * state have to be cleared here, because nothing downstream will do it. */
static void
dmr_sm_clear_released_carrier(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int cc_returned, int count_release,
                              dmr_sm_state_e next_state, const char* reason) {
    dmr_sm_slots_reset(ctx);

    ctx->vc_freq_hz = 0;
    ctx->vc_lpcn = 0;
    ctx->vc_channel_kind = (uint8_t)DSD_CALL_CHANNEL_NONE;
    ctx->vc_tg = 0;
    ctx->vc_dst = 0;
    ctx->vc_src = 0;
    ctx->vc_slot = -1;
    ctx->vc_is_group = 0;
    ctx->vc_identity_published = 0;
    ctx->vc_status_follow = 0;
    ctx->vc_status_grant = 0;
    ctx->vc_identity_known = 0;
    ctx->vc_data_call = 0;
    ctx->vc_media_known = 0;
    ctx->vc_media_heard = 0;
    ctx->vc_crc_flags = 0;
    ctx->t_tune_m = 0.0;
    ctx->t_carrier_m = 0.0;
    ctx->t_voice_m = 0.0;
    ctx->receive_check_started_m = 0.0;
    ctx->receive_check_freq_hz = 0;

    if (opts) {
        opts->trunk_is_tuned = 0;
    }
    if (state) {
        // The calls the machine held are gone: nothing is left for a later candidate to preempt (talkgroup policy
        // ledger; every caller holds the P25 SM tick guard).
        (void)dsd_tg_policy_clear_active_call(state, -1);
        state->trunk_vc_freq[0] = 0;
        state->trunk_vc_freq[1] = 0;
        state->dmr_mono_slot = 0;
        if (count_release) {
            state->p25_sm_release_count++;
        }
    }

    if (!cc_returned) {
        dmr_sm_release_without_cc(ctx, opts, state);
    }
    set_state(ctx, opts, next_state, reason);
}

/* Where a release returns: the control channel, or for a call a Capacity Plus status followed, the rest channel
   announced last, by a status or a voice LC, as the no-carrier return reads it (no_carrier_select_control_channel()). */
static long
dmr_sm_release_destination(const dmr_sm_ctx_t* ctx, const dsd_state* state) {
    if (!state) {
        return ctx->cc_freq_hz;
    }
    if (ctx->vc_status_follow && state->dmr_rest_channel >= 1 && state->dmr_rest_channel <= 16
        && state->trunk_chan_map[state->dmr_rest_channel] > 0) {
        return state->trunk_chan_map[state->dmr_rest_channel];
    }
    return state->trunk_cc_freq > 0 ? state->trunk_cc_freq : ctx->cc_freq_hz;
}

static void
do_release(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason) {
    int had_force_release = 0;
    if (!ctx) {
        return;
    }

    if (state) {
        had_force_release = (state->trunk_sm_force_release != 0) ? 1 : 0;
        state->trunk_sm_force_release = 0;
    }

    sm_log(opts, reason);

    const long cc = dmr_sm_release_destination(ctx, state);
    dsd_trunk_tune_result tune_result = cc > 0 ? dmr_sm_return_to_cc(ctx, opts, state, cc) : DSD_TRUNK_TUNE_RESULT_OK;
    if (!dsd_trunk_tune_result_is_ok(tune_result)) {
        sm_log(opts, "release-tune-deferred");
        if (state && had_force_release) {
            state->trunk_sm_force_release = 1;
        }
        return;
    }

    dmr_sm_clear_released_carrier(ctx, opts, state, cc > 0, 1, cc > 0 ? DMR_SM_ON_CC : DMR_SM_HUNTING, reason);
}

void
dmr_sm_abandon_carrier(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const char* reason) {
    if (!ctx) {
        return;
    }
    const int had_carrier = ctx->state == DMR_SM_TUNED || (opts && opts->trunk_is_tuned == 1);
    if (state) {
        /* The teardown the latch asks for is happening right here; left armed, the next tick
         * would try its own release, and that one tunes back to a control channel -- against a
         * caller that is already moving the tuner. */
        state->trunk_sm_force_release = 0;
    }
    sm_log(opts, reason);
    /* Where an ordinary release would return survives the teardown (issue #637): a call a Capacity Plus status followed
     * returns to the rest channel announced last, which a voice LC may be the only one to have named, so the caller's
     * fallback park and the target's revisit land there rather than on a rest channel the system has left. */
    if (state && ctx->vc_status_follow) {
        const long destination = dmr_sm_release_destination(ctx, state);
        if (destination > 0) {
            state->p25_cc_freq = 0;
            state->trunk_cc_freq = destination;
        }
    }
    /* ON_CC, not HUNTING: nothing about this release says the control channel was lost, and a
     * revisit expects to find the target resting exactly where an ordinary release leaves it. */
    dmr_sm_clear_released_carrier(ctx, opts, state, 0, had_carrier, DMR_SM_ON_CC, reason ? reason : "abandon-carrier");
}

typedef enum {
    DMR_SM_RESOLVE_REFUSED = 0,
    DMR_SM_RESOLVE_TUNABLE = 1,
    DMR_SM_RESOLVE_SAME_FREQ = 2, // the machine already follows that carrier
} dmr_sm_resolve_e;

static dmr_sm_resolve_e
dmr_sm_resolve_tunable_grant(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state,
                             const dmr_sm_event_t* ev, long* out_freq) {
    if (opts->trunk_enable != 1 || state->trunk_cc_freq == 0 || ctx->cc_tune_request_id != 0U) {
        return DMR_SM_RESOLVE_REFUSED;
    }

    if (!dsd_receive_grant_allows(opts, DSD_SYNC_DMR_BS_VOICE_POS, ev->slot)) {
        return DMR_SM_RESOLVE_REFUSED;
    }
    const long freq = dmr_sm_grant_freq(ctx, opts, state, ev);
    if (freq <= 0) {
        if (resolve_freq(state, ev->freq_hz, ev->lpcn) > 0 && sm_status_log_enabled(opts)) {
            DSD_FPRINTF(stderr, "\n  DMR SM: block tune LPCN=%d (untrusted off-CC)\n", ev->lpcn);
        } else {
            sm_log(opts, "grant-no-freq");
        }
        return DMR_SM_RESOLVE_REFUSED;
    }
    if (dsd_receive_carriers_rejects(&ctx->receive_carriers, opts, freq)) {
        /* The channel's colour code was verified before and the receive policy rejects it: following the grant would
           only hold the receiver for the acquisition window again (issue #637). */
        sm_log(opts, "grant-receive-rejected");
        return DMR_SM_RESOLVE_REFUSED;
    }

    *out_freq = freq;
    if (ctx->state == DMR_SM_TUNED && ctx->vc_freq_hz == freq) {
        sm_log(opts, "grant-same-freq");
        return DMR_SM_RESOLVE_SAME_FREQ;
    }
    return DMR_SM_RESOLVE_TUNABLE;
}

/* ============================================================================
 * Event Handlers
 * ============================================================================ */

/* A voice sync on @p slot; @p accepted: its burst supplied accepted voice (dmr_sm_voice_evidence_m()), which alone
   binds a slotless follow to the slot. */
static void
update_voice_sync_state(dmr_sm_ctx_t* ctx, dsd_state* state, int slot, int accepted, double now_m) {
    if (!state) {
        return;
    }

    state->last_vc_sync_time_m = now_m;
    if (ctx->state == DMR_SM_TUNED && ctx->vc_slot < 0 && accepted) {
        ctx->vc_slot = slot;
        state->dmr_mono_slot = slot;
        /* A slotless grant's call is the one its first accepted voice is on: its identity, followed since the tune. */
        dmr_sm_slot_ctx_t grant;
        if (!dmr_sm_slot_identity_known(&ctx->slots[slot]) && dmr_sm_grant_identity(ctx, &grant)) {
            dmr_sm_slot_name(ctx, state, slot, &grant, 0, now_m);
        }
    }
}

/* ============================================================================
 * Capacity Plus channel-status identity
 * ============================================================================ */

static uint8_t
dmr_sm_lsn_kind(int lsn) {
    return lsn > 0 ? (uint8_t)DSD_CALL_CHANNEL_LSN : (uint8_t)DSD_CALL_CHANNEL_NONE;
}

/* A channel status (Cap+, XPT) on a slot whose call a checked LC names on @p freq_hz: the LC's identity wins over any
   status while that call lasts, but the slot's LSN @p lsn is the carrier's whatever call is on it, so the LC's record,
   when it names no channel (its LC names none), takes it with the status's provenance @p crc_flags (fill-only).
   Returns whether a checked LC names the call. */
static int
dmr_sm_status_fill_lc_record(dmr_sm_slot_ctx_t* rec, long freq_hz, int lsn, uint8_t crc_flags) {
    if (!dmr_sm_slot_lc_names_call(rec, freq_hz)) {
        return 0;
    }
    if (rec->channel == 0) {
        rec->channel = lsn;
        rec->channel_kind = dmr_sm_lsn_kind(lsn);
        rec->channel_crc_flags = crc_flags;
    }
    return 1;
}

void
dmr_sm_capplus_seed_arm(dmr_sm_ctx_t* ctx, const dsd_state* state, int slot, uint32_t tg, int lsn, long freq_hz,
                        uint32_t receiver_hz, uint8_t crc_flags, uint64_t generation_before_tune) {
    if (!ctx || !ctx->initialized || slot < 0 || slot > 1) {
        return;
    }
    dmr_sm_capplus_seed_t* seed = &ctx->capplus_seed[slot];
    DSD_MEMSET(seed, 0, sizeof(*seed));
    if (tg == 0U || freq_hz <= 0) {
        return;
    }
    seed->armed = 1;
    seed->tg = tg;
    seed->lsn = lsn;
    seed->freq_hz = freq_hz;
    seed->receiver_hz = receiver_hz;
    seed->crc_flags = crc_flags;
    seed->armed_m = dsd_decode_now_mono_s();
    // A tune accepted as PENDING completes later, so the generation read after the request may or may not include it
    // yet. Read before, the completion this seed belongs to is exactly the next one.
    seed->generation = generation_before_tune + 1U;
    /* The slot's identity on the followed carrier, unless a checked LC already named the call there: what preemption
       compares a candidate against before any voice LC decodes. */
    dmr_sm_slot_identity_refresh(ctx, state, slot, seed->armed_m);
    if (!dmr_sm_status_fill_lc_record(&ctx->slots[slot], freq_hz, lsn, crc_flags)) {
        dmr_sm_slot_ctx_t named;
        dmr_sm_slot_identity_set(&named, DSD_CALL_KIND_GROUP_VOICE, tg, 0U, 1, 0, DMR_SM_ID_SEED, lsn, freq_hz,
                                 seed->armed_m);
        named.channel_kind = (uint8_t)DSD_CALL_CHANNEL_LSN;
        named.channel_crc_flags = crc_flags;
        named.crc_flags = crc_flags;
        dmr_sm_slot_name(ctx, state, slot, &named, 0, seed->armed_m);
    }
    /* A seeded slot of the followed carrier holds its acquisition, even once a later status leaves it unknown. */
    if (ctx->state == DMR_SM_TUNED && ctx->vc_status_follow && ctx->vc_freq_hz == freq_hz) {
        ctx->vc_acquire_slots |= 1 << slot;
    }
}

void
dmr_sm_status_identity_reconcile(dmr_sm_ctx_t* ctx, const dsd_state* state, int slot, int lsn, uint32_t tg, int active,
                                 uint8_t crc_flags) {
    if (!ctx || slot < 0 || slot > 1 || (tg == 0U && !active) || ctx->state != DMR_SM_TUNED || !ctx->vc_status_follow) {
        return;
    }
    const double now_m = dsd_decode_now_mono_s();
    dmr_sm_slot_identity_refresh(ctx, state, slot, now_m);
    dmr_sm_slot_ctx_t* rec = &ctx->slots[slot];
    /* A seed's identity for this LSN, one whose call is over (gap: an LC's authority ends with the call it named), or
       none at all (an identity that expired with its call while the companion slot kept the carrier, or a slot no
       seed named): the status names the slot's call. A current checked LC's or grant's identity stands. */
    const int has_identity = rec->prov != (uint8_t)DMR_SM_ID_NONE;
    if (has_identity
        && ((rec->prov != (uint8_t)DMR_SM_ID_SEED && !rec->gap) || (rec->channel != 0 && rec->channel != lsn)
            || rec->carrier_hz != ctx->vc_freq_hz)) {
        (void)dmr_sm_status_fill_lc_record(rec, ctx->vc_freq_hz, lsn, crc_flags); // as for XPT
        return;
    }
    if (tg == 0U) {
        /* A call the status names by no group (a private or data call): its identity is unknown. The record stays a
           seed's for this LSN on the followed carrier (one that had no identity takes it), so a later group status
           names the slot again; the slot's activity is untouched. */
        dmr_sm_slot_identity_clear(rec);
        rec->prov = (uint8_t)DMR_SM_ID_SEED;
        rec->channel = lsn;
        rec->channel_kind = (uint8_t)DSD_CALL_CHANNEL_LSN;
        rec->channel_crc_flags = crc_flags;
        rec->carrier_hz = ctx->vc_freq_hz;
        return;
    }
    dmr_sm_slot_ctx_t named;
    dmr_sm_slot_identity_set(&named, DSD_CALL_KIND_GROUP_VOICE, tg, 0U, 1, 0, DMR_SM_ID_SEED, lsn, ctx->vc_freq_hz,
                             now_m);
    named.channel_kind = (uint8_t)DSD_CALL_CHANNEL_LSN;
    named.channel_crc_flags = crc_flags;
    named.crc_flags = crc_flags;
    dmr_sm_slot_name(ctx, state, slot, &named, 0, now_m);
}

/* The followed channel is the LSN @p lsn a status gives the followed slot, whatever call it names there. The status's
   CRC provenance (@p crc_flags, DSD_CRC_*) is ORed into the followed call's flags, never replacing them: a status names
   a group and channel, not the talker, so it never makes earlier unverified evidence (a RAS grant's talker) read as
   verified. */
static void
dmr_sm_vc_channel_from_status(dmr_sm_ctx_t* ctx, int lsn, uint8_t crc_flags) {
    ctx->vc_crc_flags = (uint8_t)(ctx->vc_crc_flags | crc_flags);
    ctx->vc_lpcn = lsn > 0 ? lsn : 0;
    ctx->vc_channel_kind = dmr_sm_lsn_kind(lsn);
}

/* A status naming the followed slot, whose call a checked LC names (dmr_sm_status_fill_lc_record()): the LC's parties
   and binding stand, but the status's LSN @p lsn is still the followed call's pending channel. Both the followed
   channel (dmr_sm_vc_channel_from_status()) and the LC record's channel, which the first voice publishes
   (dmr_sm_publish_slot_channel(), fill-only), take it, with @p crc_flags ORed into their flags. */
static void
dmr_sm_lc_record_channel_from_status(dmr_sm_ctx_t* ctx, dmr_sm_slot_ctx_t* rec, int lsn, uint8_t crc_flags) {
    dmr_sm_vc_channel_from_status(ctx, lsn, crc_flags);
    rec->channel = ctx->vc_lpcn;
    rec->channel_kind = ctx->vc_channel_kind;
    rec->channel_crc_flags = (uint8_t)(rec->channel_crc_flags | crc_flags);
}

/* The followed grant's identity names group @p tg on LSN @p lsn (a status named the followed slot's call): kept when it
   already does, its talker included. A new identity has no talker, and names voice (a channel status names voice
   calls). Either way the followed channel is the status's LSN (dmr_sm_vc_channel_from_status()): a status naming the
   same group on another LSN moves the call's channel, and its CRC flags (@p crc_flags) are ORed into the followed
   call's, so the voice sync, which publishes the identity later outside that burst's scope, keeps every unverified mark
   the evidence carried. */
static void
dmr_sm_vc_identity_group(dmr_sm_ctx_t* ctx, uint32_t tg, int lsn, uint8_t crc_flags) {
    dmr_sm_vc_channel_from_status(ctx, lsn, crc_flags);
    if (ctx->vc_identity_known && ctx->vc_is_group && (uint32_t)ctx->vc_tg == tg) {
        return;
    }
    ctx->vc_tg = (int)tg;
    ctx->vc_dst = 0;
    ctx->vc_src = 0;
    ctx->vc_is_group = 1;
    ctx->vc_data_call = 0;
    ctx->vc_media_known = 1;
    ctx->vc_identity_known = 1;
}

void
dmr_sm_status_slot_reconcile(dmr_sm_ctx_t* ctx, const dsd_state* state, int slot, int lsn, long freq_hz, uint32_t tg,
                             int active) {
    if (!ctx || slot < 0 || slot > 1 || (tg == 0U && !active) || ctx->state != DMR_SM_TUNED || freq_hz <= 0
        || freq_hz != ctx->vc_freq_hz) {
        return;
    }
    const double now_m = dsd_decode_now_mono_s();
    dmr_sm_slot_identity_refresh(ctx, state, slot, now_m);
    dmr_sm_slot_ctx_t* rec = &ctx->slots[slot];
    const uint8_t status_crc = state ? state->event_crc_invalid[state->currentslot & 1] : 0U; // the burst's scope
    const int followed_slot = slot == ctx->vc_slot;
    if (dmr_sm_status_fill_lc_record(rec, freq_hz, lsn, status_crc)) {
        if (followed_slot) {
            dmr_sm_lc_record_channel_from_status(ctx, rec, lsn, status_crc);
        }
        return; // a checked LC's identity wins over any status, while the call it named lasts
    }
    if (tg == 0U) {
        /* A call the status names by no radio ID (a private call): its identity is unknown. Neither the slot's record
           nor, on the followed slot, the grant's identity names it any longer, and the voice LC publishes it. The
           status's LSN is still the followed call's channel, which that LC takes (dmr_sm_lc_channel()). */
        dmr_sm_slot_identity_clear(rec);
        if (followed_slot) {
            ctx->vc_identity_known = 0;
            ctx->vc_identity_published = 1;
            dmr_sm_vc_channel_from_status(ctx, lsn, status_crc);
        }
        return;
    }
    dmr_sm_slot_ctx_t named;
    dmr_sm_slot_identity_set(&named, DSD_CALL_KIND_GROUP_VOICE, tg, 0U, 1, 0, DMR_SM_ID_GRANT, lsn, freq_hz, now_m);
    named.channel_kind = dmr_sm_lsn_kind(lsn);
    named.channel_crc_flags = status_crc;
    named.crc_flags = status_crc;
    dmr_sm_slot_name(ctx, state, slot, &named, 0, now_m);
    if (followed_slot) {
        dmr_sm_vc_identity_group(ctx, tg, lsn, status_crc); // reconciled from inside the status burst's CRC scope
    }
}

void
dmr_sm_capplus_seed_clear(dmr_sm_ctx_t* ctx, int slot) {
    if (!ctx) {
        return;
    }
    for (int s = 0; s < 2; s++) {
        if (slot < 0 || slot == s) {
            DSD_MEMSET(&ctx->capplus_seed[s], 0, sizeof(ctx->capplus_seed[s]));
        }
    }
}

void
dmr_sm_capplus_seed_reconcile(dmr_sm_ctx_t* ctx, int slot, int lsn, uint32_t tg) {
    if (!ctx || slot < 0 || slot > 1) {
        return;
    }
    const dmr_sm_capplus_seed_t* seed = &ctx->capplus_seed[slot];
    if (seed->armed && seed->lsn == lsn && seed->tg != tg) {
        dmr_sm_capplus_seed_clear(ctx, slot);
    }
}

/* Whether the seed still describes the carrier the decoder is on. Neither check alone suffices: a manual retune moves
 * the receiver without a tuning generation (request_manual_tune() goes straight to io_control), and a trunk-scan
 * rotation can come back to the same frequency for another target. -1: never will, drop it; 0: not yet (the tune is
 * still completing); 1: current. */
static int
dmr_sm_capplus_seed_current(const dmr_sm_capplus_seed_t* seed, const dsd_opts* opts, double now_m) {
    if (now_m - seed->armed_m > DMR_CAPPLUS_SEED_WINDOW_S || now_m < seed->armed_m) {
        return -1;
    }
    const uint64_t generation = dsd_trunk_tuning_generation();
    if (generation < seed->generation) {
        return 0;
    }
    if (!dsd_trunk_tuning_frame_is_current(seed->generation)) {
        return -1;
    }
    return (opts->rtlsdr_center_freq == seed->receiver_hz) ? 1 : -1;
}

// The vocoder's identity-less epoch for this transmission: DMR, opened since @p since (an older one would be a call
// from before the follow tune), and named by nothing yet.
static int
dmr_sm_capplus_call_is_unnamed_since(const dsd_call_snapshot* call, double since) {
    return DSD_SYNC_IS_DMR(call->protocol) && call->started_m >= since && call->ota_target_id == 0U
           && call->policy_target_id == 0U && call->ota_source_id == 0U && call->target_text[0] == '\0'
           && call->source_text[0] == '\0';
}

/* Since when a call on the seed's carrier can be the one its status names: one opened after the status, but on a
 * carrier the status follow adopted in place (the receiver was already there: t_carrier_m 0) any call there, as no call
 * on it is from another carrier. */
static double
dmr_sm_capplus_seed_since(const dmr_sm_ctx_t* ctx, const dmr_sm_capplus_seed_t* seed) {
    const int adopted = ctx->state == DMR_SM_TUNED && ctx->vc_status_follow && ctx->t_carrier_m <= 0.0
                        && ctx->vc_freq_hz == seed->freq_hz;
    return adopted ? 0.0 : seed->armed_m;
}

/* Name the slot's call from the channel status that sent Cap+ here, only while no voice LC has. The vocoder opens an
 * identity-less epoch on the first voice frame; this specializes that epoch and nothing else (on an adopted carrier,
 * the identity-less call already on the air, which nothing names yet). It never opens one (a
 * superframe later the slot either carries such an epoch or an LC has named the call), never contradicts an LC, and
 * never reopens an ended call, which the canonical layer may still heal. One use, whatever the outcome: once the slot
 * has a named or a seeded call, the status has said all it can. */
static void
dmr_sm_capplus_seed_apply(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, double now_m) {
    const dmr_sm_capplus_seed_t* seed = &ctx->capplus_seed[slot];
    if (!seed->armed || !opts || !state) {
        return;
    }
    // Single-slot decoding folds both slots' LCs onto slot 0, so a per-slot status cannot be matched to it.
    const int single_slot = state->dmr_ms_mode == 1 || (opts->dmr_mono == 1 && state->dmr_stereo == 0);
    const int current = single_slot ? -1 : dmr_sm_capplus_seed_current(seed, opts, now_m);
    if (current < 0) {
        dmr_sm_capplus_seed_clear(ctx, slot);
        return;
    }
    if (current == 0) {
        return;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return;
    }
    const dmr_sm_capplus_seed_t used = *seed;
    dmr_sm_capplus_seed_clear(ctx, slot);
    if (!dmr_sm_capplus_call_is_unnamed_since(&call, dmr_sm_capplus_seed_since(ctx, &used))) {
        return;
    }
    const dsd_call_observation observation = {
        .protocol = call.protocol,
        .slot = (uint8_t)slot,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = used.tg,
        .policy_target_id = used.tg,
        .channel = (uint32_t)used.lsn,
        .channel_kind = (uint8_t)DSD_CALL_CHANNEL_LSN,
        .frequency_hz = used.freq_hz,
        .observed_m = now_m,
    };
    const uint8_t saved_crc_invalid = state->event_crc_invalid[slot];
    state->event_crc_invalid[slot] = (uint8_t)(saved_crc_invalid | used.crc_flags);
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE);
    dsd_event_sync_slot(opts, state, (uint8_t)slot);
    state->event_crc_invalid[slot] = saved_crc_invalid;
}

/* The time of the slot's last accepted voice when it may hold a followed call: the slot's voice gate is open, and its
   own voice passed the colour-code gate since the follow tune and within DMR_VOICE_EVIDENCE_S. 0 otherwise: a voice
   sync alone (a burst whose EMB the gate rejected, or carried over from the carrier the call was granted on) never
   holds a call. */
static double
dmr_sm_voice_evidence_m(const dmr_sm_ctx_t* ctx, const dsd_state* state, int slot, double now_m) {
    if (!state || slot < 0 || slot > 1 || !state->dmr_confidence_voice_open[slot]) {
        return 0.0;
    }
    const double evidence_m = state->dmr_confidence_voice_m[slot];
    if (evidence_m <= 0.0 || evidence_m < ctx->t_tune_m || (now_m - evidence_m) > DMR_VOICE_EVIDENCE_S) {
        return 0.0;
    }
    return evidence_m;
}

/* The call timers run from the slot's accepted voice and only ever move forward within a call. */
static void
dmr_sm_note_voice_evidence(dmr_sm_ctx_t* ctx, const dsd_state* state, int slot, double now_m) {
    const double evidence_m = dmr_sm_voice_evidence_m(ctx, state, slot, now_m);
    if (evidence_m <= 0.0) {
        return;
    }
    ctx->slots[slot].voice_active = 1;
    if (ctx->state == DMR_SM_TUNED && slot == ctx->vc_slot && !ctx->vc_data_call) {
        ctx->vc_media_heard = 1; // a voice grant's first voice
    }
    if (evidence_m > ctx->slots[slot].last_active_m) {
        ctx->slots[slot].last_active_m = evidence_m;
    }
    if (evidence_m > ctx->t_voice_m) {
        ctx->t_voice_m = evidence_m;
    }
}

/* Whether the slot record @p rec names its call's own channel on the followed carrier, and with what provenance
   (@p crc_flags): an LSN (Cap+, XPT: the slot's own, which a status or the grant gave it), or the followed grant's
   carrier-wide channel (a Tier III LPCN names the physical channel, both timeslots, TS 102 361-4 §7.1.1.1.1.1.1; a
   Connect Plus LCN the repeater), which carries the grant's provenance too. */
static int
dmr_sm_slot_channel_publishable(const dmr_sm_ctx_t* ctx, const dmr_sm_slot_ctx_t* rec, uint8_t* crc_flags) {
    if (ctx->state != DMR_SM_TUNED || rec->channel <= 0 || rec->carrier_hz != ctx->vc_freq_hz || rec->call_epoch == 0U
        || !dmr_sm_slot_identity_known(rec)) {
        return 0;
    }
    *crc_flags = rec->channel_crc_flags;
    if (rec->channel_kind == (uint8_t)DSD_CALL_CHANNEL_LSN) {
        return 1;
    }
    const int carrier_wide =
        rec->channel_kind == (uint8_t)DSD_CALL_CHANNEL_LPCN || rec->channel_kind == (uint8_t)DSD_CALL_CHANNEL_LCN;
    *crc_flags = (uint8_t)(*crc_flags | ctx->vc_crc_flags);
    return carrier_wide && rec->channel == ctx->vc_lpcn && rec->channel_kind == ctx->vc_channel_kind;
}

/* The slot record's channel (dmr_sm_slot_channel_publishable()) given to the call on @p slot of the followed carrier
   the record is bound to (the companion slot's voice LC names none, and only the followed slot's call is published from
   the grant), with the channel's provenance, while that call names no channel (fill-only). */
static void
dmr_sm_publish_slot_channel(const dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot, double now_m) {
    const dmr_sm_slot_ctx_t* rec = &ctx->slots[slot];
    uint8_t channel_crc = 0U;
    if (!state || !dmr_sm_slot_channel_publishable(ctx, rec, &channel_crc)) {
        return;
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.channel != 0U || dsd_call_snapshot_transmission(&call) != rec->call_epoch) {
        return;
    }
    const dsd_call_observation observation = {
        .protocol = call.protocol,
        .slot = (uint8_t)slot,
        .channel = (uint32_t)rec->channel,
        .channel_kind = rec->channel_kind,
        .observed_m = now_m,
    };
    const uint8_t saved_crc_invalid = state->event_crc_invalid[slot];
    state->event_crc_invalid[slot] = (uint8_t)(saved_crc_invalid | channel_crc);
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE);
    dsd_event_sync_slot(opts, state, (uint8_t)slot);
    state->event_crc_invalid[slot] = saved_crc_invalid;
}

/* Whether a checked LC names the call on slot @p s of the followed carrier and its record is bound to that slot's active
   call: the call is published already as the LC named it, its talker included. */
static int
dmr_sm_slot_lc_holds_call(const dmr_sm_ctx_t* ctx, const dsd_state* state, int s) {
    const dmr_sm_slot_ctx_t* rec = &ctx->slots[s];
    dsd_call_snapshot call;
    if (!dmr_sm_slot_lc_names_call(rec, ctx->vc_freq_hz) || rec->call_epoch == 0U
        || dsd_call_state_get(state, (uint8_t)s, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE) {
        return 0;
    }
    return dsd_call_snapshot_transmission(&call) == rec->call_epoch;
}

/* The followed grant's identity, published at its first accepted voice on its slot (a slotless grant's once accepted
   voice bound it there, update_voice_sync_state(); before that on no slot) with the grant's provenance (vc_crc_flags,
   which vouches for its channel too), while the slot's call names nothing yet (dmr_sm_grant_publishable()). Never over
   a checked LC that holds the slot's call (dmr_sm_slot_lc_holds_call()) or a call a voice LC named since the grant (its
   header comes before the first voice sync): that call is published already as itself, and the grant's identity never
   renames or splits it; an in-place grant naming that call (dmr_sm_grant_reconcile_in_place()) renames the followed
   call for P_CLEAR only. Never for a data grant (vc_data_call): voice on its slot is another call, which stays as the
   voice itself names it (anonymous without an LC). Either way that voice is the slot's first, so the one-shot is
   spent: a later in-place grant republishes only where it names the followed slot anew
   (dmr_sm_followed_slot_take_grant()). A sync whose burst supplied no accepted voice (@p accepted 0: the confidence
   gate has not corroborated it, dmrBSBootstrap() emits the sync first) names nothing and spends nothing: the
   publication waits for voice that was heard. */
static void
dmr_sm_publish_grant_identity(dmr_sm_ctx_t* ctx, dsd_state* state, int s, int accepted, double now_m) {
    if (!state || !accepted || ctx->state != DMR_SM_TUNED || ctx->vc_identity_published != 0 || ctx->vc_slot != s) {
        return;
    }
    if (ctx->vc_data_call || dmr_sm_slot_lc_holds_call(ctx, state, s) || !dmr_sm_grant_publishable(state, s, 0)) {
        ctx->vc_identity_published = 1;
        return;
    }
    int protocol = DSD_SYNC_IS_DMR(state->synctype) ? state->synctype : state->lastsynctype;
    if (!DSD_SYNC_IS_DMR(protocol)) {
        protocol = DSD_SYNC_DMR_BS_VOICE_POS;
    }
    const uint64_t target = (uint64_t)(ctx->vc_is_group ? ctx->vc_tg : ctx->vc_dst);
    const dsd_call_observation observation = {
        .protocol = protocol,
        .slot = (uint8_t)s,
        .kind = ctx->vc_is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = (uint64_t)ctx->vc_src,
        .channel = (uint32_t)ctx->vc_lpcn,
        .channel_kind = ctx->vc_channel_kind,
        .frequency_hz = ctx->vc_freq_hz,
        .observed_m = now_m,
    };
    const uint8_t saved_crc_invalid = state->event_crc_invalid[s];
    state->event_crc_invalid[s] = (uint8_t)(saved_crc_invalid | ctx->vc_crc_flags);
    const int observed = dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE);
    state->event_crc_invalid[s] = saved_crc_invalid;
    if (observed >= 0) {
        ctx->vc_identity_published = 1;
    }
}

/* Whether a voice sync is on another machine's call. A follow such a call ended is dropped first: voice heard once the
   receiver is back belongs to the parked channel, never to the grant followed before. */
static int
dmr_sm_voice_is_foreign(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 1) {
        return 0;
    }
    dmr_sm_ctx_retire_superseded(ctx, opts, state);
    return dmr_sm_ctx_foreign_follow(ctx, opts, state);
}

static void
handle_voice_sync(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx) {
        return;
    }

    if (dmr_sm_voice_is_foreign(ctx, opts, state)) {
        return;
    }
    double now_m = dsd_decode_now_mono_s();
    int s = (slot >= 0 && slot <= 1) ? slot : 0;

    /* Every sync, the receive policy's rejected ones included, sees the slot's accepted voice: a grant is published only
       on voice the gate accepted since this slot's previous sync (the burst just read), never on voice an earlier sync
       already handled (a bare sync within DMR_VOICE_EVIDENCE_S of it), filtered or not. */
    const double evidence_m = dmr_sm_voice_evidence_m(ctx, state, s, now_m);
    const int accepted = evidence_m > 0.0;
    const int fresh = accepted && evidence_m > ctx->vc_voice_seen_m[s];
    ctx->vc_voice_seen_m[s] = accepted ? evidence_m : ctx->vc_voice_seen_m[s];
    if (!dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_VOICE_POS, s)) {
        return;
    }
    /* A slotless follow binds to this voice's slot only when the burst supplied accepted voice (a sync alone, before or
       without its EMB's colour-code check, binds nothing), and binds first, so that same voice is the grant's first
       voice (vc_media_heard), not only the next one. */
    update_voice_sync_state(ctx, state, s, accepted, now_m);
    dmr_sm_note_voice_evidence(ctx, state, s, now_m);
    if (fresh) {
        dmr_sm_note_heard_voice(ctx, opts, evidence_m);
        dmr_sm_note_parked_voice(ctx, state, s, evidence_m);
    }
    dmr_sm_publish_grant_identity(ctx, state, s, fresh, now_m);
    dmr_sm_capplus_seed_apply(ctx, opts, state, s, now_m);
    // Bind the slot's identity to the call this voice is on (the publication above may just have opened it).
    dmr_sm_slot_identity_refresh(ctx, state, s, now_m);
    dmr_sm_publish_slot_channel(ctx, opts, state, s, now_m);

    sm_log(opts, "voice-sync");
}

static void
handle_data_sync(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx || !opts) {
        return;
    }

    if (opts->trunk_tune_data_calls != 1) {
        return;
    }

    double now_m = dsd_decode_now_mono_s();
    int s = (slot >= 0 && slot <= 1) ? slot : 0;

    if (!dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_DATA_POS, s)) {
        return;
    }
    // Accepted data a followed call carries is activity, as accepted voice is: a zero hangtime holds while it flows.
    // Only a data grant's slot takes it as its own media, though: a voice grant still awaits its first voice.
    if (ctx->state == DMR_SM_TUNED && s == ctx->vc_slot && ctx->vc_data_call) {
        ctx->vc_media_heard = 1;
    }
    ctx->slots[s].voice_active = 1;
    ctx->slots[s].last_active_m = now_m;
    ctx->t_voice_m = now_m;

    if (state) {
        state->last_vc_sync_time_m = now_m;
    }

    sm_log(opts, "data-sync");
}

static void
tick_on_cc(dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, double now_m) {
    if (!ctx->cc_acquiring && ctx->t_cc_sync_m <= 0.0) {
        ctx->t_cc_sync_m = now_m; // a carrier left without one (an abandoned call) still gets a window
        return;
    }
    if (dmr_cc_window_open(ctx, state, now_m)) {
        return;
    }
    if (ctx->site_without_cc && ctx->cc_rx_freq_hz > 0 && ctx->cc_rx_freq_hz == dmr_cc_anchor(ctx, state)
        && dsd_trunk_tuning_frame_is_current(ctx->cc_rx_generation)) {
        ctx->t_cc_sync_m = now_m; // XPT, already listening where it parks: nothing to hunt for
        ctx->cc_acquiring = 0;
        return;
    }
    set_state(ctx, opts, DMR_SM_HUNTING, "cc-lost");
    ctx->cc_window_lost = 1;
}

/* Whether the slot's voice is live: active, and its last accepted voice no older than DMR_VOICE_STALE_S. */
static int
dmr_sm_slot_voice_live(const dmr_sm_ctx_t* ctx, int slot, double now_m) {
    const dmr_sm_slot_ctx_t* s = &ctx->slots[slot];
    return s->voice_active && (s->last_active_m <= 0.0 || (now_m - s->last_active_m) <= DMR_VOICE_STALE_S);
}

static void
clear_stale_voice_slots(dmr_sm_ctx_t* ctx, double now_m) {
    for (int s = 0; s < 2; s++) {
        if (ctx->slots[s].voice_active && !dmr_sm_slot_voice_live(ctx, s, now_m)) {
            ctx->slots[s].voice_active = 0;
        }
    }
}

static int
has_voice_activity(const dmr_sm_ctx_t* ctx) {
    return ctx->slots[0].voice_active || ctx->slots[1].voice_active;
}

static int
grant_timeout_expired(const dmr_sm_ctx_t* ctx, double now_m, double grant_timeout) {
    if (ctx->t_tune_m <= 0.0) {
        return 0;
    }
    // A cleared slot regranted in place acquires its new call from the regrant (vc_reacquire_m).
    const double start_m = ctx->vc_reacquire_m > ctx->t_tune_m ? ctx->vc_reacquire_m : ctx->t_tune_m;
    return (now_m - start_m) >= grant_timeout;
}

/* Receive admission on the voice channel at @p freq the receiver is on (issue #637), whether a followed grant or a
   CSBK path (Cap+, Connect Plus) tuned it: the colour code verified there is remembered, and a carrier no slot of which
   the policy admits is released once its acquisition window closes. A new channel starts a window of its own; repeated
   grants to the same one cannot extend it. Returns 1 while nothing on the carrier is admitted. */
static int
dmr_sm_receive_check(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, long freq, double now_m,
                     double grant_timeout) {
    if (freq != ctx->receive_check_freq_hz) {
        ctx->receive_check_freq_hz = freq;
        ctx->receive_check_started_m = 0.0;
        /* Its codes are its own only when its tune forgot the control channel's (dsd_engine_update_vc_tune_state()
           does): decided at the tune, not now. */
        ctx->receive_codes_fresh = state && freq != 0 && state->receive_codes_fresh_freq == freq;
    }
    if (ctx->receive_codes_fresh) {
        dsd_receive_carriers_note(&ctx->receive_carriers, state, DSD_SYNC_DMR_BS_VOICE_POS, freq);
    }
    int admitted = 0;
    for (int slot = 0; slot < 2; slot++) {
        if (dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_VOICE_POS, slot)) {
            admitted = 1;
        } else {
            ctx->slots[slot].voice_active = 0;
        }
    }
    if (admitted) {
        ctx->receive_check_started_m = 0.0;
        return 0;
    }
    if (ctx->receive_check_started_m <= 0.0) {
        ctx->receive_check_started_m = now_m;
    }
    if (now_m - ctx->receive_check_started_m >= grant_timeout) {
        ctx->receive_check_started_m = 0.0;
        do_release(ctx, opts, state, "receive-filter");
    }
    return 1;
}

/* The carrier's activity since the follow (t_voice_m) that a slot the receive policy admits now carried (0: none). A
   slot a receive edit rejected holds nothing, its hangtime tail included, as in the busy view (dmr_sm_tuned_members()):
   with one rejected, the tail runs from the last activity since the follow of a slot still admitted, never from the
   rejected slot's, heard while it was admitted. */
static double
dmr_sm_admitted_activity_m(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (ctx->t_voice_m <= 0.0) {
        return 0.0;
    }
    double latest_m = 0.0;
    int rejected = 0;
    for (int s = 0; s < 2; s++) {
        const double active_m = ctx->slots[s].last_active_m;
        if (!dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_VOICE_POS, s)) {
            rejected = 1;
        } else if (active_m >= ctx->t_tune_m && active_m > latest_m) {
            latest_m = active_m;
        }
    }
    if (!rejected) {
        return ctx->t_voice_m;
    }
    return latest_m < ctx->t_voice_m ? latest_m : ctx->t_voice_m;
}

static int
dmr_sm_any_slot_admitted(const dsd_opts* opts, const dsd_state* state) {
    for (int slot = 0; slot < 2; slot++) {
        if (dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_VOICE_POS, slot)) {
            return 1;
        }
    }
    return 0;
}

/* Why a TUNED machine keeps its carrier at @p now_m, without side effects: the rule tick_tuned() applies, shared with
   the busy view (dmr_sm_describe_held_calls()). Live voice on an admitted slot holds whatever the hangtime; then, once
   there was activity since the follow, the hangtime tail from the last activity on a slot the receive policy admits now
   (dmr_sm_admitted_activity_m()); before any voice, or with only rejected activity since, acquisition for @p acquire_s
   from the tune. A carrier no slot
   of which the receive policy admits is held while its receive check runs (the colour code still unknown), but not
   once the code verified there is rejected. */
typedef enum {
    DMR_SM_HOLD_NONE = 0,
    DMR_SM_HOLD_LIVE,
    DMR_SM_HOLD_TAIL,
    DMR_SM_HOLD_ACQUIRING,
} dmr_sm_hold_e;

/* Whether a P_CLEAR retired the acquisition's every slot (vc_cleared_slots): nothing is left to acquire. */
static int
dmr_sm_acquisition_emptied(const dmr_sm_ctx_t* ctx) {
    return ctx->vc_cleared_slots != 0 && dmr_sm_acquire_slots(ctx) == 0;
}

/* Before any admitted activity: acquisition for @p acquire_s from the tune, unless nothing is left to acquire
   (dmr_sm_acquisition_emptied()). */
static dmr_sm_hold_e
dmr_sm_acquisition_retention(const dmr_sm_ctx_t* ctx, double now_m, double acquire_s) {
    if (dmr_sm_acquisition_emptied(ctx)) {
        return DMR_SM_HOLD_NONE;
    }
    return grant_timeout_expired(ctx, now_m, acquire_s) ? DMR_SM_HOLD_NONE : DMR_SM_HOLD_ACQUIRING;
}

static dmr_sm_hold_e
dmr_sm_tuned_retention(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, double now_m,
                       double hangtime, double grant_timeout, double acquire_s) {
    if (state && state->trunk_sm_force_release != 0) {
        return DMR_SM_HOLD_NONE;
    }
    if (!dmr_sm_any_slot_admitted(opts, state)) {
        // No admitted slot carries activity to retain: an emptied acquisition holds nothing either.
        if (dsd_receive_carriers_rejects(&ctx->receive_carriers, opts, ctx->vc_freq_hz)
            || dmr_sm_acquisition_emptied(ctx)) {
            return DMR_SM_HOLD_NONE;
        }
        if (ctx->receive_check_freq_hz == ctx->vc_freq_hz && ctx->receive_check_started_m > 0.0
            && now_m - ctx->receive_check_started_m >= grant_timeout) {
            return DMR_SM_HOLD_NONE;
        }
        return DMR_SM_HOLD_ACQUIRING;
    }
    for (int s = 0; s < 2; s++) {
        if (dmr_sm_slot_voice_live(ctx, s, now_m) && dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_VOICE_POS, s)) {
            return DMR_SM_HOLD_LIVE;
        }
    }
    const double active_m = dmr_sm_admitted_activity_m(ctx, opts, state);
    if (active_m > 0.0) {
        return (now_m - active_m) >= hangtime ? DMR_SM_HOLD_NONE : DMR_SM_HOLD_TAIL;
    }
    return dmr_sm_acquisition_retention(ctx, now_m, acquire_s);
}

static void
tick_tuned(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m, double hangtime, double grant_timeout) {
    if (state && state->trunk_sm_force_release != 0) {
        do_release(ctx, opts, state, "release-forced");
        return;
    }
    /* With no slot admitted there is no admitted activity to retain: a carrier whose acquisition a P_CLEAR emptied
       returns now, never waiting out the receive check. */
    if (!dmr_sm_any_slot_admitted(opts, state) && dmr_sm_acquisition_emptied(ctx)) {
        do_release(ctx, opts, state, "acquisition-cleared");
        return;
    }
    if (dmr_sm_receive_check(ctx, opts, state, ctx->vc_freq_hz, now_m, grant_timeout)) {
        return;
    }
    clear_stale_voice_slots(ctx, now_m);

    if (has_voice_activity(ctx)) {
        /* Each active slot's activity is the time of its last accepted voice (handle_voice_sync()). Activity from
           before the follow (a companion call heard on a carrier adopted in place, whose voice timers the follow
           keeps) holds the carrier while it is live, but is no evidence for the followed grant: it never ends that
           grant's acquisition. */
        for (int s = 0; s < 2; s++) {
            if (ctx->slots[s].voice_active && ctx->slots[s].last_active_m >= ctx->t_tune_m
                && ctx->slots[s].last_active_m > ctx->t_voice_m) {
                ctx->t_voice_m = ctx->slots[s].last_active_m;
            }
        }
        return;
    }

    if (dmr_sm_tuned_retention(ctx, opts, state, now_m, hangtime, grant_timeout, grant_timeout) == DMR_SM_HOLD_NONE) {
        do_release(ctx, opts, state, ctx->t_voice_m > 0.0 ? "hangtime-expired" : "grant-timeout");
    }
}

/* A release of slot @p s alone (a standard P_CLEAR that forces nothing, applied to its own slot): the system ended that
   slot's call, not the carrier's. Its liveness ends (its own hangtime tail stays, under the retention rule), and so
   does everything that would still name a later transmission there: its record, its Capacity Plus seed and its share
   of a status acquisition, its place in the carrier's acquisition (vc_cleared_slots), and on the followed slot (either
   slot before a slotless grant's first voice) the followed grant's identity (never published into a later call there
   whose header was missed, dmr_sm_publish_grant_identity()) and its acquisition (vc_media_heard: it no longer holds
   the slot in the busy view). The companion slot's call, activity and hangtime, and mono playout, are not touched. */
static void
dmr_sm_release_slot(dmr_sm_ctx_t* ctx, int s) {
    ctx->slots[s].voice_active = 0;
    dmr_sm_slot_identity_clear(&ctx->slots[s]);
    dmr_sm_capplus_seed_clear(ctx, s);
    ctx->vc_acquire_slots &= ~(1 << s);
    ctx->vc_cleared_slots |= 1 << s;
    if (s == ctx->vc_slot) {
        dmr_sm_drop_grant_identity(ctx, s);
        ctx->vc_media_heard = 1;
        /* Nor is its media any later call's: a grant of either media may name the slot anew
           (dmr_sm_grant_replaces_followed()). */
        ctx->vc_media_known = 0;
        ctx->vc_data_call = 0;
    } else if (ctx->vc_slot < 0 && ctx->state == DMR_SM_TUNED) {
        /* A slotless grant's clear (dmr_sm_follows_slot() matched it on either slot before its first voice): its
           identity and media are never any later transmission's on the cleared slot. The companion's acquisition and
           call are not touched. */
        ctx->vc_identity_known = 0;
        ctx->vc_identity_published = 1;
        ctx->vc_media_known = 0;
        ctx->vc_data_call = 0;
    }
}

static void
handle_release(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int slot) {
    if (!ctx) {
        return;
    }

    if (ctx->state != DMR_SM_TUNED) {
        return;
    }

    if (state && state->trunk_sm_force_release != 0) {
        /* The cleared slot is retired first: a return the tuner defers or refuses leaves the machine tuned (the latch
           retries it), and voice heard there before the retry must not be published as the cleared grant's call. */
        if (slot >= 0 && slot <= 1) {
            dmr_sm_release_slot(ctx, slot);
        }
        do_release(ctx, opts, state, "release-forced");
        return;
    }

    if (slot < 0 || slot > 1) {
        // Clear both slots for channel-wide release
        ctx->slots[0].voice_active = 0;
        ctx->slots[1].voice_active = 0;
        sm_log(opts, "release-requested");
        return;
    }
    /* Nothing is released here beyond the slot: the carrier stays while the retention rule holds it (the companion's
       live call or the hangtime tail), as the next tick judges. */
    dmr_sm_release_slot(ctx, slot);
    sm_log(opts, "release-requested");
}

/* ============================================================================
 * Busy view, hold-or-preempt gate and grant submission
 *
 * Decoder thread, under the P25 SM tick guard (frame dispatch and the DMR tick hold it): the followed-call ledger these
 * write is the talkgroup policy's, whose contract requires that guard.
 * ============================================================================ */

/* How long a followed carrier's acquisition before its first voice holds the receiver against other candidates: the
   grant timeout, but a carrier a channel status selected (Capacity Plus, XPT) keeps today's status window. */
static double
dmr_sm_acquire_window(const dmr_sm_ctx_t* ctx) {
    if ((ctx->vc_status_follow || ctx->vc_status_grant) && ctx->grant_timeout_s > DMR_CAPPLUS_SEED_WINDOW_S) {
        return DMR_CAPPLUS_SEED_WINDOW_S;
    }
    return ctx->grant_timeout_s;
}

/* The grant's own identity, for a held slot whose record names nothing yet (a slotless grant before its voice). */
static int
dmr_sm_grant_identity(const dmr_sm_ctx_t* ctx, dmr_sm_slot_ctx_t* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!ctx->vc_identity_known || ctx->vc_status_follow) {
        return 0;
    }
    const uint32_t target = (uint32_t)(ctx->vc_is_group ? ctx->vc_tg : ctx->vc_dst);
    if (target == 0U) {
        return 0;
    }
    const dsd_call_kind kind = ctx->vc_data_call  ? DSD_CALL_KIND_DATA
                               : ctx->vc_is_group ? DSD_CALL_KIND_GROUP_VOICE
                                                  : DSD_CALL_KIND_PRIVATE_VOICE;
    dmr_sm_slot_identity_set(out, kind, target, (uint32_t)ctx->vc_src, ctx->vc_is_group, ctx->vc_data_call,
                             DMR_SM_ID_GRANT, ctx->vc_lpcn, ctx->vc_freq_hz, ctx->t_tune_m);
    out->channel_kind = ctx->vc_channel_kind;
    out->channel_crc_flags = ctx->vc_crc_flags;
    out->crc_flags = ctx->vc_crc_flags;
    return 1;
}

/* Describe one held call into the ledger (slot -1: both). Returns its fresh decision's Hold match. */
static int
dmr_sm_describe_identity(const dsd_opts* opts, dsd_state* state, const dmr_sm_slot_ctx_t* id, long carrier_hz, int slot,
                         double now_m) {
    dsd_tg_policy_decision decision;
    if (!dmr_sm_slot_identity_decision(opts, state, id, &decision)) {
        (void)dsd_tg_policy_clear_active_call(state, slot);
        return 0;
    }
    const dsd_tg_policy_call_route route = {
        .target_id = id->target,
        .source_id = id->source,
        .freq_hz = carrier_hz,
        .channel = id->channel,
        .slot = slot,
        .requires_tuner_retune = 0,
    };
    if (dsd_tg_policy_describe_followed_call(state, &route, &decision, id->follow_m, now_m) != 0) {
        (void)dsd_tg_policy_clear_active_call(state, slot);
    }
    return decision.tg_hold_match;
}

/* Before any voice, the slots a TUNED carrier's acquisition is for: the grant's slot (a slotless grant: each slot the
   following status selected or seeded, known identity or not, and each slot named on the carrier, else none, the
   grant's identity then standing for the carrier), whatever the receive policy admits. A slot a P_CLEAR retired since
   the follow (vc_cleared_slots) is none of them. */
static int
dmr_sm_acquire_slots(const dmr_sm_ctx_t* ctx) {
    if (ctx->vc_slot >= 0 && ctx->vc_slot <= 1) {
        return (1 << ctx->vc_slot) & ~ctx->vc_cleared_slots;
    }
    int acquiring = ctx->vc_acquire_slots & 0x3;
    for (int s = 0; s < 2; s++) {
        if (dmr_sm_slot_identity_known(&ctx->slots[s]) && ctx->slots[s].carrier_hz == ctx->vc_freq_hz) {
            acquiring |= 1 << s;
        }
    }
    return acquiring & ~ctx->vc_cleared_slots;
}

/* The acquisition's slots (dmr_sm_acquire_slots()) that hold the carrier: each only on a slot the receive policy's slot
   filter admits (a seed, or the grant's own slot, on a rejected slot never holds the receiver). The slot alone is
   judged (dsd_receive_grant_allows()): a slot whose colour code is still being checked is held while the check runs. */
static int
dmr_sm_acquire_members(const dmr_sm_ctx_t* ctx, const dsd_opts* opts) {
    const int acquiring = dmr_sm_acquire_slots(ctx);
    int members = 0;
    for (int s = 0; s < 2; s++) {
        if ((acquiring & (1 << s)) && dsd_receive_grant_allows(opts, DSD_SYNC_DMR_BS_VOICE_POS, s)) {
            members |= 1 << s;
        }
    }
    return members;
}

/* Whether a TUNED carrier the retention rule keeps (@p hold) holds no call against other candidates: a hangtime tail no
   admitted slot is in is only rejected traffic's, and an acquisition whose every slot the slot filter rejects (a
   receive edit after the follow) is not for anything the receiver may hear, so the grant's identity never stands for
   it. An acquisition with no slot yet (a slotless grant before its voice) is held by the grant's identity. */
static int
dmr_sm_tuned_holds_nothing(const dmr_sm_ctx_t* ctx, dmr_sm_hold_e hold, int members) {
    if (hold == DMR_SM_HOLD_NONE) {
        return 1;
    }
    if (members != 0) {
        return 0;
    }
    /* A P_CLEAR's released slot holds no acquisition either (vc_cleared_slots): the cleared grant never stands for the
       carrier. */
    return hold == DMR_SM_HOLD_TAIL
           || (hold == DMR_SM_HOLD_ACQUIRING && (dmr_sm_acquire_slots(ctx) != 0 || (ctx->vc_cleared_slots & 0x3) != 0));
}

/* Whether the followed grant's own slot still awaits its own media since the follow (its first voice for a voice grant,
   its first data for a data grant: vc_media_heard), within its acquisition window. Voice on the companion slot ends the
   carrier's acquisition (the retention rule), not the grant's, nor does a data burst on a voice grant's slot: its call,
   not yet on the air, still holds the carrier against other candidates. */
static int
dmr_sm_followed_slot_acquiring(const dmr_sm_ctx_t* ctx, double now_m) {
    if (ctx->vc_slot < 0 || ctx->vc_slot > 1) {
        return 0;
    }
    return !ctx->vc_media_heard && !grant_timeout_expired(ctx, now_m, dmr_sm_acquire_window(ctx));
}

/* TUNED: which slots hold a call. Live voice or the slot's own hangtime tail, on a slot the receive policy admits (as for
   the receive hold: rejected media never holds the receiver, its tail included); before any voice, and on the followed
   slot until its own first voice (dmr_sm_followed_slot_acquiring()), the acquisition's slots
   (dmr_sm_acquire_members()). */
static int
dmr_sm_tuned_members(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, double now_m,
                     dmr_sm_hold_e hold) {
    int members = 0;
    for (int s = 0; s < 2; s++) {
        const dmr_sm_slot_ctx_t* slot = &ctx->slots[s];
        if (!dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_VOICE_POS, s)) {
            continue;
        }
        const int live = dmr_sm_slot_voice_live(ctx, s, now_m);
        const int tail = slot->last_active_m > 0.0 && (now_m - slot->last_active_m) < ctx->hangtime_s;
        if (live || tail) {
            members |= 1 << s;
        }
    }
    if (hold == DMR_SM_HOLD_ACQUIRING || dmr_sm_followed_slot_acquiring(ctx, now_m)) {
        members |= dmr_sm_acquire_members(ctx, opts);
    }
    return members;
}

/* The slots whose call, heard on the carrier the receiver is parked on, holds it: a wanted one (dmr_sm_parked_call_wanted())
   still on the air. An unknown, blocked or receive-rejected call never makes it busy, nor does data. */
static int
dmr_sm_resident_members(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, double now_m) {
    int members = 0;
    for (int s = 0; s < 2; s++) {
        if (ctx->parked_call[s].transmission == dmr_sm_active_transmission(state, s)
            && dmr_sm_parked_call_wanted(ctx, opts, state, s, now_m)) {
            members |= 1 << s;
        }
    }
    return members;
}

/* DMR mono (-fr) plays one slot: on a parked XPT channel, where no follow names it, that of the wanted call on the air
   there. A slot whose own such call goes on keeps it; the site's end gives the default back (dmr_sm_land_site()). */
static void
dmr_sm_select_parked_mono_slot(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state) {
    if (!ctx->site_without_cc || ctx->state == DMR_SM_TUNED) {
        return;
    }
    const int members = dmr_sm_resident_members(ctx, opts, state, dsd_decode_now_mono_s());
    const int slot = state->dmr_mono_slot == 1 ? 1 : 0;
    if (!(members & (1 << slot)) && (members & (1 << (slot ^ 1)))) {
        state->dmr_mono_slot = slot ^ 1;
    }
}

/* Whether identity @p id is a data grant's still awaiting its call while slot @p s carries an active transmission: that
   transmission is not the grant's (dmr_sm_slot_identity_refresh() binds the grant's own), so the grant never describes
   it (its identity, priority or follow time); the slot's call is unknown. */
static int
dmr_sm_data_grant_not_slot_call(const dsd_state* state, int s, const dmr_sm_slot_ctx_t* id) {
    dsd_call_snapshot call;
    return id->data_call && id->call_epoch == 0U && dsd_call_state_get(state, (uint8_t)s, &call) > 0
           && call.phase == DSD_CALL_PHASE_ACTIVE;
}

/* Whether the active call on slot @p s is on the Hold talkgroup, judged from the canonical call alone (its class,
   target and talker, published from checked content), never from a slot record: for a slot whose identity is unknown
   to preemption (dmr_sm_data_grant_not_slot_call()), whose call still holds the receiver by Hold. Only an ACTIVE DMR
   call claims Hold: a record another protocol left active claims none. A missed voice terminator can keep a Hold call
   protected until its call record times out (fail-closed: the playing call is never pulled away). */
static int
dmr_sm_active_call_holds_hold(const dsd_opts* opts, const dsd_state* state, int s) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, (uint8_t)s, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_DMR(call.protocol)) {
        return 0;
    }
    const int group = call.kind == DSD_CALL_KIND_GROUP_VOICE;
    const uint64_t target = call.policy_target_id != 0U ? call.policy_target_id : call.ota_target_id;
    if ((!group && call.kind != DSD_CALL_KIND_PRIVATE_VOICE) || target == 0U || target > UINT32_MAX
        || call.ota_source_id > UINT32_MAX) {
        return 0;
    }
    dmr_sm_slot_ctx_t voice;
    dmr_sm_slot_identity_set(&voice, call.kind, (uint32_t)target, (uint32_t)call.ota_source_id, group, 0, DMR_SM_ID_LC,
                             0, 0, 0.0);
    dsd_tg_policy_decision decision;
    return dmr_sm_slot_identity_decision(opts, state, &voice, &decision) && decision.tg_hold_match;
}

/* The identity slot @p s's call holds the carrier with (@p out): on a parked one its record's, which a loss of its signal
   leaves standing, else the slot's record on @p carrier_hz, else the followed grant's. 0 when nothing names it. */
static int
dmr_sm_member_identity(const dmr_sm_ctx_t* ctx, int s, long carrier_hz, dmr_sm_slot_ctx_t* out) {
    if (ctx->state != DMR_SM_TUNED) {
        dmr_sm_parked_call_identity(&ctx->parked_call[s], carrier_hz, out);
        return out->target != 0U;
    }
    *out = ctx->slots[s];
    return (dmr_sm_slot_identity_known(out) && out->carrier_hz == carrier_hz)
           || (s == ctx->vc_slot && dmr_sm_grant_identity(ctx, out));
}

/* Describe each slot of @p members that holds a call to the preemption ledger by its identity (the slot's record on the
   held carrier, else the followed grant's); a slot that holds none, or one whose identity is unknown, is cleared. An
   unbound data grant never stands for the slot's active transmission (dmr_sm_data_grant_not_slot_call()): that call is
   unknown, without the grant's priority or dwell, but an active DMR voice call there on the Hold talkgroup still holds
   by Hold (dmr_sm_active_call_holds_hold()). */
static void
dmr_sm_describe_member_slots(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, double now_m, int members,
                             dmr_sm_busy_view_t* out) {
    for (int s = 0; s < 2; s++) {
        if (!(members & (1 << s))) {
            (void)dsd_tg_policy_clear_active_call(state, s);
            continue;
        }
        dmr_sm_slot_ctx_t id;
        const int named = dmr_sm_member_identity(ctx, s, out->carrier_hz, &id);
        if (!named || dmr_sm_data_grant_not_slot_call(state, s, &id)) {
            out->unknown_identity = 1;
            (void)dsd_tg_policy_clear_active_call(state, s);
            if (named && dmr_sm_active_call_holds_hold(opts, state, s)) {
                out->holds_hold_target = 1;
            }
            continue;
        }
        if (dmr_sm_describe_identity(opts, state, &id, out->carrier_hz, s, now_m)) {
            out->holds_hold_target = 1;
        }
    }
}

int
dmr_sm_describe_held_calls(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, double now_m,
                           dmr_sm_busy_view_t* out) {
    if (!out) {
        return 0;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!ctx || !opts || !state) {
        return 0;
    }
    dmr_sm_slot_identities_refresh(ctx, state, now_m);
    int members = 0;
    if (ctx->state == DMR_SM_TUNED) {
        out->carrier_hz = ctx->vc_freq_hz;
        const dmr_sm_hold_e hold = dmr_sm_tuned_retention(ctx, opts, state, now_m, ctx->hangtime_s,
                                                          ctx->grant_timeout_s, dmr_sm_acquire_window(ctx));
        if (hold != DMR_SM_HOLD_NONE) {
            members = dmr_sm_tuned_members(ctx, opts, state, now_m, hold);
        }
        out->held = !dmr_sm_tuned_holds_nothing(ctx, hold, members);
    } else {
        out->carrier_hz = dmr_cc_current_frequency(opts, ctx);
        if (out->carrier_hz > 0) {
            members = dmr_sm_resident_members(ctx, opts, state, now_m);
            out->held = members != 0;
            out->resident = out->held;
        }
    }
    if (!out->held) {
        (void)dsd_tg_policy_clear_active_call(state, -1);
        return 0;
    }
    out->members = members;
    if (members == 0) {
        // Held before any slot carries a call (a slotless grant's acquisition, a pending receive check): the grant's
        // own identity stands for the carrier.
        dmr_sm_slot_ctx_t grant;
        if (dmr_sm_grant_identity(ctx, &grant)) {
            out->members = 0x3;
            out->holds_hold_target = dmr_sm_describe_identity(opts, state, &grant, out->carrier_hz, -1, now_m);
        } else {
            out->unknown_identity = 1;
            (void)dsd_tg_policy_clear_active_call(state, -1);
        }
        return 1;
    }
    dmr_sm_describe_member_slots(ctx, opts, state, now_m, members, out);
    return 1;
}

dmr_sm_displace_e
dmr_sm_may_displace(const dmr_sm_busy_view_t* view, const dsd_opts* opts, const dsd_state* state,
                    const dsd_tg_policy_call_route* candidate, const dsd_tg_policy_decision* decision, int policy_valid,
                    int identity_known, double now_m) {
    if (!view || !candidate || !decision || !policy_valid || !decision->tune_allowed) {
        return DMR_SM_DISPLACE_NONE;
    }
    if (decision->tg_hold_match && !view->holds_hold_target) {
        return DMR_SM_DISPLACE_HOLD;
    }
    if (identity_known && !view->unknown_identity
        && dsd_tg_policy_should_preempt(opts, state, candidate, decision, now_m)) {
        return DMR_SM_DISPLACE_PREEMPT;
    }
    return DMR_SM_DISPLACE_NONE;
}

void
dmr_sm_policy_note_follow(dsd_state* state, const dsd_tg_policy_call_route* route,
                          const dsd_tg_policy_decision* decision, int preempted, double now_m) {
    if (!state) {
        return;
    }
    (void)dsd_tg_policy_clear_active_call(state, -1);
    if (route && decision) {
        (void)dsd_tg_policy_note_active_call(state, route, decision, now_m);
    }
    if (preempted) {
        (void)dsd_tg_policy_commit_preemption(state, now_m);
    }
}

/* Whether the grant names its call. An event built without the CSBK classification (kind UNKNOWN, zero-initialized)
   names it as before; only a status placeholder (XPT private) says it does not. */
static int
dmr_sm_event_identity_known(const dmr_sm_event_t* ev) {
    return ev->identity_known || ev->kind == DSD_CALL_KIND_UNKNOWN;
}

static dsd_call_kind
dmr_sm_event_kind(const dmr_sm_event_t* ev) {
    if (ev->kind != DSD_CALL_KIND_UNKNOWN) {
        return ev->kind;
    }
    return ev->is_group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
}

/* Whether grant @p ev names the call @p id describes on @p carrier_hz: the same policy class and media (a data grant
   names no voice call, nor a voice grant a data call, whatever their numbers), and the same talkgroup, or for a private
   call the same two parties (either way round: the reply of the call). */
static int
dmr_sm_grant_names_call(const dmr_sm_event_t* ev, uint32_t target, const dmr_sm_slot_ctx_t* id, long carrier_hz) {
    if (!dmr_sm_slot_identity_known(id) || id->carrier_hz != carrier_hz) {
        return 0;
    }
    const dmr_sm_call_key_t id_key = dmr_sm_record_key(id);
    const dmr_sm_call_key_t ev_key = {
        .group = (uint8_t)(ev->is_group != 0),
        .data = (uint8_t)(dmr_sm_event_kind(ev) == DSD_CALL_KIND_DATA),
        .target = target,
        .source = (uint32_t)ev->src,
    };
    return dmr_sm_call_keys_match(&id_key, &ev_key);
}

/* The followed grant names its call: the followed slot's record takes its identity, and the preemption ledger holds the
   call (a takeover by preemption commits its cooldown); a placeholder leaves both to the voice LC. */
static void
dmr_sm_grant_note_identity(dmr_sm_ctx_t* ctx, dsd_state* state, const dmr_sm_event_t* ev, dsd_call_kind kind,
                           int identity_known, long freq, dmr_sm_displace_e displace, double now_m) {
    const uint32_t target = (uint32_t)(ev->is_group ? ev->tg : ev->dst);
    /* A carrier adopted in place: the slot's record that names the granted call already (a resident call's, its LC's
       identity, binding and follow time) stays as it is. */
    if (ctx->vc_slot >= 0 && identity_known && target != 0U
        && !dmr_sm_grant_names_call(ev, target, &ctx->slots[ctx->vc_slot], freq)) {
        dmr_sm_slot_ctx_t named;
        dmr_sm_slot_identity_set(&named, kind, target, (uint32_t)ev->src, ev->is_group, ctx->vc_data_call,
                                 DMR_SM_ID_GRANT, ev->lpcn, freq, now_m);
        named.channel_kind = ev->channel_kind;
        named.channel_crc_flags = ctx->vc_crc_flags;
        named.crc_flags = ctx->vc_crc_flags; // the followed grant's (dmr_sm_take_grant())
        dmr_sm_slot_name(ctx, state, ctx->vc_slot, &named, 0, now_m);
    }
    if (ev->policy_valid && identity_known) {
        const dsd_tg_policy_call_route route = {
            .target_id = target,
            .source_id = (uint32_t)ev->src,
            .freq_hz = freq,
            .channel = ev->lpcn,
            .slot = ctx->vc_slot,
            .requires_tuner_retune = 0,
        };
        dmr_sm_policy_note_follow(state, &route, &ev->policy, displace == DMR_SM_DISPLACE_PREEMPT, now_m);
    } else {
        dmr_sm_policy_note_follow(state, NULL, NULL, 0, now_m);
    }
}

/* Whether the followed grant's identity is published into the call its first voice is on (@p leaves: the follow leaves
   the carrier the receiver was on, whose calls it ended, so that call is the grant's own). A carrier adopted in place
   may already carry a call on a slot the grant may land on (its slot; either, slotless): one that names a call is
   published already as itself (the granted call on the air, or another one), and publishing the grant's identity into
   it would rename or split it; an identity-less one the grant names, as on a carrier newly followed. */
static int
dmr_sm_grant_publishable(const dsd_state* state, int slot, int leaves) {
    if (leaves) {
        return 1;
    }
    for (int s = 0; s < 2; s++) {
        dsd_call_snapshot call;
        if ((slot < 0 || slot == s) && dsd_call_state_get(state, (uint8_t)s, &call) > 0
            && call.phase == DSD_CALL_PHASE_ACTIVE && (call.policy_target_id != 0U || call.ota_target_id != 0U)) {
            return 0;
        }
    }
    return 1;
}

/* The machine's voice-channel context is the followed grant's: its carrier, identity and acquisition timers. */
static void
dmr_sm_take_grant(dmr_sm_ctx_t* ctx, dsd_state* state, const dmr_sm_event_t* ev, long freq, int leaves, double now_m) {
    const int identity_known = dmr_sm_event_identity_known(ev);
    ctx->vc_freq_hz = freq;
    ctx->vc_lpcn = ev->lpcn;
    ctx->vc_channel_kind = ev->channel_kind;
    ctx->vc_tg = ev->tg;
    ctx->vc_dst = ev->dst;
    ctx->vc_src = ev->src;
    ctx->vc_slot = (ev->slot >= 0 && ev->slot <= 1) ? ev->slot : -1;
    ctx->vc_follow_slot = ctx->vc_slot;
    ctx->vc_is_group = ev->is_group != 0;
    ctx->vc_identity_known = identity_known;
    ctx->vc_voice_seen_m[0] = 0.0;
    ctx->vc_voice_seen_m[1] = 0.0;
    ctx->vc_data_call = dmr_sm_event_kind(ev) == DSD_CALL_KIND_DATA;
    ctx->vc_media_known = 1;
    ctx->vc_media_heard = 0;
    // A placeholder names no call: the voice LC will, through the canonical layer.
    ctx->vc_identity_published = (identity_known && dmr_sm_grant_publishable(state, ctx->vc_slot, leaves)) ? 0 : 1;
    ctx->vc_status_follow = 0;
    ctx->vc_status_grant = ev->origin == DMR_SM_ORIGIN_STATUS;
    // Grants are dispatched synchronously from inside the CSBK/MBC burst's CRC scope.
    ctx->vc_crc_flags = state->event_crc_invalid[state->currentslot & 1];
    ctx->t_tune_m = now_m;
    ctx->t_carrier_m = leaves ? now_m : 0.0;
    s_follows++;
    ctx->t_voice_m = 0.0;
    ctx->cc_acquiring = 0;
    dmr_sm_leave_judgement_abandon(ctx, state);
    ctx->cc_tune_request_id = 0U;
    ctx->cc_tune_superseded = 0; // a call followed since an operator move ends that move's listening window
    state->dmr_mono_slot = ctx->vc_slot;
}

/* Tune to an accepted grant's carrier and make its call the machine's. */
static dmr_sm_grant_result_e
dmr_sm_follow_grant(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const dmr_sm_event_t* ev, long freq,
                    dmr_sm_displace_e displace) {
    /* A validated grant on a completed probe proves where to return, even
     * before the next ALOHA/system-parameters message arrives. */
    if (ctx->cc_acquiring && !ctx->site_without_cc && opts->trunk_is_tuned == 0
        && dsd_trunk_tuning_frame_is_current(ctx->cc_rx_generation)) {
        dmr_cc_note_activity_ctx(ctx, opts, state, ctx->cc_probe_freq_hz);
    }
    double now_m = dsd_decode_now_mono_s();
    const long receiver_hz = dmr_sm_ctx_receiver_frequency(ctx, opts);
    const int leaves = dmr_sm_follow_leaves(receiver_hz, freq);

    uint64_t request_id = 0U;
    dsd_trunk_tune_result tune_result = dmr_sm_tune_to_freq(opts, state, freq, &request_id); // no TED SPS override
    if (!dsd_trunk_tune_result_is_ok(tune_result)) {
        sm_log(opts, "grant-tune-deferred");
        return DMR_SM_GRANT_DEFERRED;
    }

    /* The calls of the carrier left behind (a held call a takeover displaced, a resident call) are over here: none of
       them may stay active beside the call followed now. A grant for the carrier the receiver is on (a composite
       control channel's own payload) leaves nothing: its calls, the granted one included, go on as they were. A tune
       still in flight ends them now and leaves the rest of the judgement to its landing. */
    const int in_flight = leaves && dmr_sm_follow_tune_in_flight(tune_result, request_id);
    if (in_flight) {
        dmr_sm_end_left_calls(opts, state);
    } else if (leaves) {
        dmr_sm_leave_carrier(opts, state);
    }
    dmr_sm_take_grant(ctx, state, ev, freq, leaves, now_m);
    if (in_flight) {
        dmr_sm_leave_carrier_once_landed(ctx, request_id, receiver_hz, freq);
    }
    dmr_sm_slots_take_carrier(ctx, freq, leaves);
    dmr_sm_grant_note_identity(ctx, state, ev, dmr_sm_event_kind(ev), dmr_sm_event_identity_known(ev), freq, displace,
                               now_m);

    if (leaves) {
        dmr_reset_blocks(opts, state);
    }

    state->last_t3_tune_time_m = now_m;
    state->p25_sm_tune_count++;

    if (sm_status_log_enabled(opts)) {
        DSD_FPRINTF(stderr, "\n  DMR SM: Tune VC freq=%.6lf MHz\n", (double)freq / 1000000.0);
    }

    set_state(ctx, opts, DMR_SM_TUNED, displace == DMR_SM_DISPLACE_NONE ? "grant" : "grant-takeover");
    return DMR_SM_GRANT_FOLLOWED;
}

/* Whether grant @p ev on @p freq may take the receiver, and how (@p displace): one on the held carrier, or while nothing
   is held (nor the caller's window says so), always; one on another carrier only by a displacement. */
static int
dmr_sm_grant_displacement(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, const dmr_sm_event_t* ev,
                          long freq, dmr_sm_displace_e* displace) {
    const double now_m = dsd_decode_now_mono_s();
    dmr_sm_busy_view_t view;
    (void)dmr_sm_describe_held_calls(ctx, opts, state, now_m, &view);
    if (freq != view.carrier_hz && (view.held || ev->caller_busy)) {
        const dsd_tg_policy_call_route candidate = {
            .target_id = (uint32_t)(ev->is_group ? ev->tg : ev->dst),
            .source_id = (uint32_t)ev->src,
            .freq_hz = freq,
            .channel = ev->lpcn,
            .slot = (ev->slot >= 0 && ev->slot <= 1) ? ev->slot : -1,
            .requires_tuner_retune = 1,
        };
        *displace = dmr_sm_may_displace(&view, opts, state, &candidate, &ev->policy, ev->policy_valid,
                                        dmr_sm_event_identity_known(ev), now_m);
        if (*displace == DMR_SM_DISPLACE_NONE) {
            return 0;
        }
    }
    return 1;
}

/* The followed call's channel and its evidence become in-place grant @p ev's (discussion #900): the channel it names, or
   unknown (0) when it names none (an absolute grant's CdefParms CHAN 0), with this announcement's CRC provenance (read
   inside its CSBK/MBC burst's scope, as dmr_sm_take_grant() reads it), never the replaced grant's channel kept under
   the new grant's provenance. Independent of the grant identity: a grant naming the call a checked LC holds on the
   slot changes only this and the P_CLEAR addresses, leaving the identity a later grant is compared with
   (dmr_sm_grant_replaces_followed()) as it was. */
static void
dmr_sm_followed_channel_from_grant(dmr_sm_ctx_t* ctx, const dsd_state* state, const dmr_sm_event_t* ev) {
    ctx->vc_lpcn = ev->lpcn > 0 ? ev->lpcn : 0;
    ctx->vc_channel_kind = ev->lpcn > 0 ? ev->channel_kind : (uint8_t)DSD_CALL_CHANNEL_NONE;
    ctx->vc_crc_flags = state->event_crc_invalid[state->currentslot & 1];
}

/* The followed slot's grant identity becomes in-place grant @p ev's (dmr_sm_grant_reconcile_in_place()). */
static void
dmr_sm_followed_slot_take_grant(dmr_sm_ctx_t* ctx, const dsd_state* state, const dmr_sm_event_t* ev, int data_call) {
    ctx->vc_tg = ev->tg;
    ctx->vc_dst = ev->dst;
    ctx->vc_src = ev->src;
    ctx->vc_is_group = ev->is_group != 0;
    ctx->vc_data_call = data_call;
    ctx->vc_media_known = 1;
    ctx->vc_identity_known = 1;
    /* The new identity's channel and provenance are this announcement's: the voice sync publishes them together. */
    dmr_sm_followed_channel_from_grant(ctx, state, ev);
    /* A grant naming the followed slot anew (an adopted companion's unnamed call) is published into that call at its
       next voice sync while the call still names nothing, as a grant followed in place is (dmr_sm_take_grant()). */
    if (ev->origin == DMR_SM_ORIGIN_GRANT) {
        ctx->vc_identity_published = dmr_sm_grant_publishable(state, ev->slot, 0) ? 0 : 1;
    }
}

/* A grant naming a call on slot @p s, which a P_CLEAR retired since the follow (vc_cleared_slots), spends that clear:
   the slot is acquired again, and on the followed slot the new assignment's acquisition (its first media,
   vc_media_heard, within a window from now, vc_reacquire_m) starts afresh, as a follow's does. A slot no clear retired
   keeps its acquisition (a repeat never restarts it). */
static void
dmr_sm_slot_regranted(dmr_sm_ctx_t* ctx, int s) {
    if ((ctx->vc_cleared_slots & (1 << s)) == 0) {
        return;
    }
    ctx->vc_cleared_slots &= ~(1 << s);
    if (s == ctx->vc_slot) {
        ctx->vc_media_heard = 0;
        ctx->vc_reacquire_m = dsd_decode_now_mono_s();
    }
}

/* Whether in-place grant @p ev, naming @p target, names a slot's call: a slotted grant whose target is no
   placeholder. */
static int
dmr_sm_in_place_grant_names_slot(const dmr_sm_event_t* ev, uint32_t target) {
    return ev->slot >= 0 && ev->slot <= 1 && target != 0U && dmr_sm_event_identity_known(ev);
}

/* A grant for the carrier already followed (IN_PLACE) names the call its slot carries now. Another call there (a new
   assignment of the slot: another target, policy class or media, dmr_sm_grant_names_call()) takes the slot's record
   with its follow time now, so preemption compares a candidate with it and its dwell runs from the assignment; on the
   followed slot only a channel status, or a grant while neither the slot's record nor the followed grant names a call,
   names the grant identity anew (any other grant naming another call there ends the assignment instead,
   dmr_sm_end_changed_assignment()). A repeat of the call the slot names, or of the grant the machine followed there, keeps the record and its follow time.
   On the followed slot while the followed grant names no call (an adopted companion), a grant repeating the call the
   slot's record names names the grant identity too, as a first naming does. The grant identity named anew takes the
   announcement's channel and provenance with it. A slotless grant, or one whose target is a placeholder, names no slot's call. A channel status (Cap+, XPT) replaces
   only a seed or grant identity, never the call a checked LC named on that carrier (as
   dmr_sm_status_slot_reconcile()). */
static void
dmr_sm_grant_reconcile_in_place(dmr_sm_ctx_t* ctx, const dsd_state* state, const dmr_sm_event_t* ev, long freq) {
    const uint32_t target = (uint32_t)(ev->is_group ? ev->tg : ev->dst);
    if (!dmr_sm_in_place_grant_names_slot(ev, target)) {
        return;
    }
    const dmr_sm_slot_ctx_t* rec = &ctx->slots[ev->slot];
    if (ev->origin == DMR_SM_ORIGIN_STATUS && dmr_sm_slot_lc_names_call(rec, freq)) {
        return;
    }
    dmr_sm_slot_ctx_t grant;
    const int followed_slot = ev->slot == ctx->vc_slot;
    const int grant_known = followed_slot && dmr_sm_grant_identity(ctx, &grant);
    if (grant_known && dmr_sm_grant_names_call(ev, target, &grant, freq)) {
        return; // a repeat of the followed grant changes nothing: its record, dwell, channel and publication stay
    }
    const dsd_call_kind kind = dmr_sm_event_kind(ev);
    const int data_call = kind == DSD_CALL_KIND_DATA;
    if (dmr_sm_grant_names_call(ev, target, rec, freq)) {
        dmr_sm_slot_regranted(ctx, ev->slot);
        /* The slot's record names this call already (a checked LC's, or a grant heard there before the slot was
           adopted for a retired one): the record and its follow time stay, and only a grant naming the followed slot
           while the followed grant names no call goes on to name it below. On the followed slot the grant gives the
           followed call its channel and provenance (discussion #900); the followed grant's identity stays for
           comparison (dmr_sm_grant_replaces_followed()) and for a P_CLEAR, but it is never published into a later
           transmission there under this grant's evidence: its pending publication is spent. */
        if (!followed_slot || grant_known || ev->origin != DMR_SM_ORIGIN_GRANT) {
            if (followed_slot) {
                dmr_sm_followed_channel_from_grant(ctx, state, ev);
                ctx->vc_identity_published = 1;
            }
            return;
        }
    } else {
        const double now_m = dsd_decode_now_mono_s();
        dmr_sm_slot_ctx_t named;
        dmr_sm_slot_identity_set(&named, kind, target, (uint32_t)ev->src, ev->is_group, data_call, DMR_SM_ID_GRANT,
                                 ev->lpcn, freq, now_m);
        named.channel_kind = ev->channel_kind;
        named.channel_crc_flags = state->event_crc_invalid[state->currentslot & 1]; // this announcement's burst scope
        named.crc_flags = named.channel_crc_flags;
        dmr_sm_slot_name(ctx, state, ev->slot, &named, 0, now_m);
        dmr_sm_slot_regranted(ctx, ev->slot);
    }
    if (followed_slot) {
        dmr_sm_followed_slot_take_grant(ctx, state, ev, data_call);
    }
}

/* Whether grant @p ev, on @p freq, is a grant (not a channel status nor a placeholder) for the followed slot of the
   followed carrier. */
static int
dmr_sm_grant_for_followed_slot(const dmr_sm_ctx_t* ctx, const dmr_sm_event_t* ev, long freq) {
    return ctx->state == DMR_SM_TUNED && ctx->vc_slot >= 0 && ev->slot == ctx->vc_slot && freq == ctx->vc_freq_hz
           && ev->origin != DMR_SM_ORIGIN_STATUS && dmr_sm_event_identity_known(ev);
}

/* Whether grant @p ev, for the followed slot of the followed carrier @p freq, names another call than the one that
   slot carries or is followed for. A grant naming the call the slot's record names (dmr_sm_grant_names_call(): its
   address class and media, and its talkgroup or, for a private call, its pair either way round) names that call, whatever the followed grant's media was: a
   call a checked LC opened there since the follow (a voice call on a slot followed for data) goes on. Otherwise another
   media than the followed assignment's (a data grant for a slot followed for voice, or the reverse; an adopted
   companion's unknown media is none, vc_media_known), or, where the slot's record or the followed grant names a call,
   another target or address class than both (a repeat of the followed grant is the same call). A channel status (it
   reconciles the slot instead), a slotless grant and a placeholder name no other call. */
static int
dmr_sm_grant_replaces_followed(const dmr_sm_ctx_t* ctx, const dmr_sm_event_t* ev, long freq) {
    if (!dmr_sm_grant_for_followed_slot(ctx, ev, freq) || ctx->vc_slot > 1) {
        return 0;
    }
    const uint32_t target = (uint32_t)(ev->is_group ? ev->tg : ev->dst);
    const dmr_sm_slot_ctx_t* rec = &ctx->slots[ctx->vc_slot];
    const int rec_known = dmr_sm_slot_identity_known(rec) && rec->carrier_hz == freq;
    if (rec_known && target != 0U && dmr_sm_grant_names_call(ev, target, rec, freq)) {
        return 0;
    }
    if (ctx->vc_media_known && (dmr_sm_event_kind(ev) == DSD_CALL_KIND_DATA) != (ctx->vc_data_call != 0)) {
        return 1;
    }
    if (target == 0U) {
        return 0;
    }
    dmr_sm_slot_ctx_t grant;
    const int grant_known = dmr_sm_grant_identity(ctx, &grant);
    if (!rec_known && !grant_known) {
        return 0;
    }
    return !(grant_known && dmr_sm_grant_names_call(ev, target, &grant, freq));
}

/* The followed slot @p s's assignment ended (dmr_sm_end_changed_assignment()): the slot is left as a fresh call there
   finds it, and the companion slot, whose call may keep the receiver, is not touched. The slot's call ends (EXPLICIT,
   with an event sync), its voice timers, record, Capacity Plus seed and preemption-ledger entry are cleared, the grant
   identity stands for nothing, and its crypto (privacy state, key selection, MI chain), talker metadata and packet
   assembly are reset with its voice held until its next call says how it is encrypted (dmr_slot_retire()). */
static void
dmr_sm_retire_slot(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, int s, double now_m) {
    if (dsd_call_state_end_ex(state, (uint8_t)s, now_m, DSD_CALL_END_EXPLICIT) > 0) {
        dsd_event_sync_slot(opts, state, (uint8_t)s);
    }
    ctx->slots[s].voice_active = 0;
    ctx->slots[s].last_active_m = 0.0;
    dmr_sm_slot_identity_clear(&ctx->slots[s]);
    dmr_sm_capplus_seed_clear(ctx, s);
    (void)dsd_tg_policy_clear_active_call(state, s);
    dmr_sm_drop_grant_identity(ctx, s);
    dmr_slot_retire(state, (uint8_t)s);
}

uint32_t
dmr_sm_follow_count(void) {
    return s_follows;
}

/* Slot @p s's call is over for good, and nothing of it is left in the decoder's state; the machine's own is the caller's. */
static void
dmr_sm_end_slot_call(dsd_opts* opts, dsd_state* state, int s, double now_m) {
    /* A call a sync loss ended, which the next voice could reopen, is final now too. */
    if (dsd_call_state_end_ex(state, (uint8_t)s, now_m, DSD_CALL_END_EXPLICIT) > 0) {
        dsd_event_sync_slot(opts, state, (uint8_t)s);
    }
    (void)dsd_tg_policy_clear_active_call(state, s);
    dmr_slot_retire(state, (uint8_t)s);
}

/* Nothing of the carrier left took what the follow announced while its tune was in flight: no accepted voice, data or checked LC, and
   the grant still waits for its first voice. */
static int
dmr_sm_follow_is_untouched(const dmr_sm_ctx_t* ctx) {
    for (int s = 0; s < 2; s++) {
        if (ctx->slots[s].call_epoch != 0U || ctx->slots[s].prov == (uint8_t)DMR_SM_ID_LC) {
            return 0;
        }
    }
    return ctx->t_voice_m <= 0.0 && !ctx->vc_media_heard && !(ctx->vc_identity_known && ctx->vc_identity_published);
}

/* The followed carrier was not heard yet, whatever was before its tune landed: its hangtime starts with its own voice, a slot's
   record waits for a call after the last one there, a slotless follow takes the slot its own voice is on, and no slot was cleared. */
static void
dmr_sm_follow_hears_anew(dmr_sm_ctx_t* ctx, dsd_state* state) {
    for (int s = 0; s < 2; s++) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, (uint8_t)s, &call) > 0) {
            ctx->slots[s].call_floor = dsd_call_snapshot_transmission(&call);
        }
        ctx->slots[s].last_active_m = 0.0;
        ctx->vc_voice_seen_m[s] = 0.0;
    }
    ctx->t_voice_m = 0.0;
    ctx->vc_media_heard = 0;
    ctx->vc_cleared_slots = 0;
    ctx->vc_reacquire_m = 0.0;
    ctx->vc_slot = ctx->vc_follow_slot;
    state->dmr_mono_slot = ctx->vc_slot;
}

/* No follow ended the reception, or the carrier left took what it announced: nothing the followed grant or the status announced
   for it (identity, channel, media, seeds) speaks of its calls. What was heard stays: the
   follow's hangtime runs from it. */
static void
dmr_sm_forget_follow_announcement(dmr_sm_ctx_t* ctx) {
    for (int s = 0; s < 2; s++) {
        dmr_sm_slot_identity_clear(&ctx->slots[s]);
        dmr_sm_capplus_seed_clear(ctx, s);
    }
    if (ctx->state != DMR_SM_TUNED) {
        return;
    }
    ctx->vc_identity_known = 0;
    ctx->vc_identity_published = 1;
    ctx->vc_media_known = 0;
    ctx->vc_data_call = 0;
    ctx->vc_lpcn = 0;
    ctx->vc_channel_kind = (uint8_t)DSD_CALL_CHANNEL_NONE;
    ctx->vc_crc_flags = 0;
}

void
dmr_sm_note_reception_end(dsd_opts* opts, dsd_state* state, int followed_since, int receiver_left) {
    if (!opts || !state) {
        return;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    const double now_m = dsd_decode_now_mono_s();
    for (int s = 0; s < 2; s++) {
        dsd_call_snapshot call;
        if (!receiver_left && dsd_call_state_get(state, (uint8_t)s, &call) > 0 && !DSD_SYNC_IS_DMR(call.protocol)
            && (call.phase == DSD_CALL_PHASE_ACTIVE || dsd_call_snapshot_may_reacquire(&call, now_m))) {
            dmr_enc_class_hold_slot(state, (uint8_t)s);
            continue;
        }
        dmr_sm_end_slot_call(opts, state, s, now_m);
        ctx->slots[s].voice_active = 0;
    }
    if (!followed_since || !dmr_sm_follow_is_untouched(ctx)) {
        dmr_sm_forget_follow_announcement(ctx);
    }
    if (followed_since) {
        dmr_sm_follow_hears_anew(ctx, state);
    }
}

/* The followed call's channel once the companion slot, @p rec its record, is adopted for a retired slot: a Tier III
   LPCN or a Connect Plus LCN names the carrier, both slots, and stays with its provenance; an LSN (Cap+, XPT) is the
   retired slot's alone, so the companion's own channel replaces it where its record names one on this carrier, and
   otherwise none is left, with no provenance (dmr_sm_lc_channel() then gives the companion's LC no channel). */
static void
dmr_sm_adopt_companion_channel(dmr_sm_ctx_t* ctx, const dmr_sm_slot_ctx_t* rec) {
    if (ctx->vc_channel_kind == (uint8_t)DSD_CALL_CHANNEL_LPCN
        || ctx->vc_channel_kind == (uint8_t)DSD_CALL_CHANNEL_LCN) {
        return;
    }
    if (rec->carrier_hz == ctx->vc_freq_hz && rec->channel > 0 && rec->channel_kind != (uint8_t)DSD_CALL_CHANNEL_NONE) {
        ctx->vc_lpcn = rec->channel;
        ctx->vc_channel_kind = rec->channel_kind;
        ctx->vc_crc_flags = rec->channel_crc_flags;
        return;
    }
    ctx->vc_lpcn = 0;
    ctx->vc_channel_kind = (uint8_t)DSD_CALL_CHANNEL_NONE;
    ctx->vc_crc_flags = 0U;
}

/* A checked grant for the followed slot that names another call (dmr_sm_grant_replaces_followed()) ends that slot's
   assignment, whether the receiver would follow the grant or not (a call-type switch, data following off, a policy or
   receive gate refusing it): the slot's call ends, its record and preemption-ledger entry are cleared and the grant
   identity stands for nothing. The receiver stays on the carrier only for the companion slot's call, while it holds
   the carrier by the retention rule (live voice or its hangtime tail; the retired grant's acquisition holds nothing):
   that slot becomes the followed one. Otherwise the follow ends as a release does, back to the control channel, where
   a repeated grant is followed as any grant is; a return the tuner refuses is asked again at the next tick (the
   force-release latch). Returns 1 when the grant ended the assignment. */
static int
dmr_sm_end_changed_assignment(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const dmr_sm_event_t* ev) {
    if (!dmr_sm_grant_replaces_followed(ctx, ev, dmr_sm_grant_freq(ctx, opts, state, ev))) {
        return 0;
    }
    const int s = ctx->vc_slot;
    const int companion = s ^ 1;
    const double now_m = dsd_decode_now_mono_s();
    dmr_sm_retire_slot(ctx, opts, state, s, now_m);
    ctx->t_voice_m = ctx->slots[companion].last_active_m; // the carrier's activity is the companion's alone now
    const dmr_sm_hold_e hold =
        dmr_sm_tuned_retention(ctx, opts, state, now_m, ctx->hangtime_s, ctx->grant_timeout_s, 0.0);
    if (hold != DMR_SM_HOLD_LIVE && hold != DMR_SM_HOLD_TAIL) {
        state->trunk_sm_force_release = 1;
        do_release(ctx, opts, state, "grant-replaces-followed");
        return 1;
    }
    sm_log(opts, "grant-replaces-followed");
    const dmr_sm_slot_ctx_t* rec = &ctx->slots[companion];
    ctx->vc_slot = companion;
    /* The companion's media is its record's, which a grant, status or LC named; with no identity there it is unknown
       (its voice or data activity alone names no media), and no grant's media contradicts it. */
    ctx->vc_media_known = dmr_sm_slot_identity_known(rec);
    ctx->vc_data_call = ctx->vc_media_known && rec->data_call;
    ctx->vc_media_heard = 1; // the companion's call is on the air: no acquisition is pending for it
    dmr_sm_adopt_companion_channel(ctx, rec);
    state->dmr_mono_slot = companion;
    return 1;
}

/* Whether @p ev names an origin the machine knows (dmr_sm_origin_e): an event of any other (the retired C_MOVE value
   among them) is refused whole, so it never ends, reconciles or follows an assignment. */
static int
dmr_sm_event_origin_known(const dmr_sm_event_t* ev) {
    return ev->origin == DMR_SM_ORIGIN_GRANT || ev->origin == DMR_SM_ORIGIN_STATUS;
}

/* Whether a grant may touch the machine's calls or the tuner: not under another machine's follow, and while an XPT site's
   parking stands only its own channel statuses (a grant that proves another system ended that parking before it got
   here). */
static int
dmr_sm_grant_may_steer(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state,
                       const dmr_sm_event_t* ev) {
    return !dmr_sm_ctx_foreign_follow(ctx, opts, state)
           && (!ctx->site_without_cc || ev->origin == DMR_SM_ORIGIN_STATUS);
}

static dmr_sm_grant_result_e
dmr_sm_submit_grant_ctx(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const dmr_sm_event_t* ev) {
    if (!ctx || !ev || !opts || !state) {
        return DMR_SM_GRANT_REFUSED;
    }
    if (!dmr_sm_event_origin_known(ev)) {
        sm_log(opts, "grant-origin-unknown");
        return DMR_SM_GRANT_REFUSED;
    }
    if (!dmr_sm_grant_may_steer(ctx, opts, state, ev)) {
        sm_log(opts, "grant-not-this-site");
        return DMR_SM_GRANT_REFUSED; // it ends nothing and takes nothing
    }
    dsd_trunk_recovery_note_protocol(state, DSD_TRUNK_RECOVERY_DMR);
    // The slots' identities as of their canonical calls now: an in-place grant matches the calls they name.
    dmr_sm_slot_identities_refresh(ctx, state, dsd_decode_now_mono_s());

    /* Before any admission: a grant naming another call on the followed slot ends its assignment whatever becomes of
       the grant. The grant itself is not followed; its repeat is, as any grant is (in place for the slot of a carrier kept for its
       companion, else from the control channel, with its own tune, acquisition window, channel, provenance and call). */
    if (dmr_sm_end_changed_assignment(ctx, opts, state, ev)) {
        return DMR_SM_GRANT_REFUSED;
    }

    if (ev->policy_valid && !ev->policy.tune_allowed) {
        sm_log(opts, "grant-policy-blocked");
        return DMR_SM_GRANT_REFUSED;
    }

    long freq = 0;
    const dmr_sm_resolve_e resolved = dmr_sm_resolve_tunable_grant(ctx, opts, state, ev, &freq);
    if (resolved == DMR_SM_RESOLVE_REFUSED) {
        return DMR_SM_GRANT_REFUSED;
    }
    if (resolved == DMR_SM_RESOLVE_SAME_FREQ) {
        dmr_sm_grant_reconcile_in_place(ctx, state, ev, freq);
        return DMR_SM_GRANT_IN_PLACE;
    }

    /* The receiver holds a call (or the caller's own window says so): a candidate on another carrier takes it only by
       Hold over a non-held call or by preemption. One on the held carrier is followed as before. */
    dmr_sm_displace_e displace = DMR_SM_DISPLACE_NONE;
    if (!dmr_sm_grant_displacement(ctx, opts, state, ev, freq, &displace)) {
        sm_log(opts, "grant-busy");
        return DMR_SM_GRANT_BUSY;
    }
    return dmr_sm_follow_grant(ctx, opts, state, ev, freq, displace);
}

static void
handle_grant(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const dmr_sm_event_t* ev) {
    (void)dmr_sm_submit_grant_ctx(ctx, opts, state, ev);
}

int
dmr_sm_note_grant_assignment(dsd_opts* opts, dsd_state* state, const dmr_sm_event_t* ev) {
    if (!opts || !state || !ev || opts->trunk_enable != 1 || !dmr_sm_event_origin_known(ev)) {
        return 0;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    if (!ctx->initialized || !dmr_sm_grant_may_steer(ctx, opts, state, ev)) {
        return 0;
    }
    // The slots' identities as of their canonical calls now, as dmr_sm_submit_grant() compares them.
    dmr_sm_slot_identities_refresh(ctx, state, dsd_decode_now_mono_s());
    return dmr_sm_end_changed_assignment(ctx, opts, state, ev);
}

dmr_sm_grant_result_e
dmr_sm_submit_grant(dsd_opts* opts, dsd_state* state, const dmr_sm_event_t* ev) {
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    if (!ctx->initialized) {
        dmr_sm_init_ctx(ctx, opts, state);
    }
    return dmr_sm_submit_grant_ctx(ctx, opts, state, ev);
}

/* The channel an LC's naming of @p slot on @p carrier_hz carries in @p named (its channel, kind and their provenance),
   as the voice LC names none: the slot's record's on that carrier, else on the followed carrier the followed call's
   where it is the slot's too (a Tier III LPCN or a Connect Plus LCN is the carrier's, both slots share it; an LSN is
   the followed slot's alone, the companion's is another), with the grant's provenance, else none. */
static void
dmr_sm_lc_channel(const dmr_sm_ctx_t* ctx, int slot, long carrier_hz, dmr_sm_slot_ctx_t* named) {
    const dmr_sm_slot_ctx_t* rec = &ctx->slots[slot];
    if (rec->carrier_hz == carrier_hz) {
        named->channel = rec->channel;
        named->channel_kind = rec->channel_kind;
        named->channel_crc_flags = rec->channel_crc_flags;
        return;
    }
    const int carrier_wide = ctx->vc_channel_kind != (uint8_t)DSD_CALL_CHANNEL_LSN;
    if (ctx->state != DMR_SM_TUNED || !(carrier_wide || ctx->vc_slot < 0 || ctx->vc_slot == slot)) {
        named->channel = 0;
        named->channel_kind = (uint8_t)DSD_CALL_CHANNEL_NONE;
        named->channel_crc_flags = 0U;
        return;
    }
    named->channel = ctx->vc_lpcn;
    named->channel_kind = ctx->vc_channel_kind;
    named->channel_crc_flags = ctx->vc_crc_flags;
}

void
dmr_sm_note_lc_identity(const dsd_opts* opts, dsd_state* state, int slot, dsd_call_kind kind, uint32_t target,
                        uint32_t source) {
    if (!opts || !state || opts->trunk_enable != 1 || slot < 0 || slot > 1 || target == 0U) {
        return;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    if (!ctx->initialized) {
        return;
    }
    if (dmr_sm_ctx_foreign_follow(ctx, opts, state)) {
        return; // the call is another machine's carrier's
    }
    dmr_sm_ctx_retire_superseded(ctx, opts, state);
    if (dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_VOICE_POS, slot)) {
        dmr_sm_note_heard_voice(ctx, opts, dsd_decode_now_mono_s()); // the call's setup, before its first voice
    }
    dmr_sm_bind_parked_voice(ctx, state);
    dmr_sm_note_parked_lc(ctx, opts, state, slot, kind != DSD_CALL_KIND_PRIVATE_VOICE, target, source);
    dmr_sm_select_parked_mono_slot(ctx, opts, state);
    long carrier_hz = 0;
    if (ctx->state == DMR_SM_TUNED) {
        carrier_hz = ctx->vc_freq_hz;
    } else {
        carrier_hz = dmr_cc_current_frequency(opts, ctx);
    }
    if (carrier_hz <= 0) {
        return;
    }
    const double now_m = dsd_decode_now_mono_s();
    dmr_sm_slot_identity_refresh(ctx, state, slot, now_m);
    const int group = kind != DSD_CALL_KIND_PRIVATE_VOICE;
    /* Published right after the canonical call took the LC: the identity is that call's. */
    dmr_sm_slot_ctx_t named;
    dmr_sm_slot_identity_set(&named, group ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE, target, source,
                             group, 0, DMR_SM_ID_LC, 0, carrier_hz, now_m);
    dmr_sm_lc_channel(ctx, slot, carrier_hz, &named);
    // The LC's scope, as the canonical call took it: a RAS-accepted LC under -F names the call unverified.
    named.crc_flags = state->event_crc_invalid[slot & 1];
    dmr_sm_slot_name(ctx, state, slot, &named, 1, now_m);
}

/* ============================================================================
 * Public API - Core State Machine
 * ============================================================================ */

const char*
dmr_sm_state_name(dmr_sm_state_e state) {
    switch (state) {
        case DMR_SM_IDLE: return "IDLE";
        case DMR_SM_ON_CC: return "ON_CC";
        case DMR_SM_TUNED: return "TUNED";
        case DMR_SM_HUNTING: return "HUNT";
        default: return "?";
    }
}

void
dmr_sm_init_ctx(dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (!ctx) {
        return;
    }

    DSD_MEMSET(ctx, 0, sizeof(*ctx));
    ctx->vc_slot = -1;

    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();

    ctx->hangtime_s = 2.0;
    ctx->grant_timeout_s = 4.0;
    ctx->cc_grace_s = 6.0;

    // Honor user hangtime setting, including zero for immediate release
    if (opts && opts->trunk_hangtime >= 0.0) {
        ctx->hangtime_s = opts->trunk_hangtime;
    }

    if (cfg && cfg->dmr_hangtime_is_set) {
        ctx->hangtime_s = cfg->dmr_hangtime_s;
    }
    if (cfg && cfg->dmr_grant_timeout_is_set) {
        ctx->grant_timeout_s = cfg->dmr_grant_timeout_s;
    }

    if (state && state->trunk_cc_freq != 0) {
        ctx->state = DMR_SM_ON_CC;
        ctx->t_cc_sync_m = dsd_decode_now_mono_s();
        ctx->cc_freq_hz = state->trunk_cc_freq;
        ctx->cc_probe_freq_hz = state->trunk_cc_freq;
    } else {
        ctx->state = DMR_SM_IDLE;
    }

    ctx->initialized = 1;
}

void
dmr_sm_event(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, const dmr_sm_event_t* ev) {
    if (!ctx || !ev) {
        return;
    }

    if (!ctx->initialized) {
        dmr_sm_init_ctx(ctx, opts, state);
    }

    switch (ev->type) {
        case DMR_SM_EV_GRANT: handle_grant(ctx, opts, state, ev); break;
        case DMR_SM_EV_VOICE_SYNC: handle_voice_sync(ctx, opts, state, ev->slot); break;
        case DMR_SM_EV_DATA_SYNC: handle_data_sync(ctx, opts, state, ev->slot); break;
        case DMR_SM_EV_RELEASE: handle_release(ctx, opts, state, ev->slot); break;
        case DMR_SM_EV_CC_SYNC: dmr_cc_note_heartbeat_ctx(ctx, opts, state); break;
        case DMR_SM_EV_SYNC_LOST: break;
    }
}

/* A machine the ownership gate does not admit: a startup hunt it may no longer run settles and parks here, where the
   decoder still ticks it, and an armed window is dropped (issue #703). */
static void
dmr_sm_tick_not_admitted(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (!ctx->initialized) {
        return;
    }
    if (opts && state && ctx->cold_start_hunt) {
        (void)dmr_sm_cold_start_gate(ctx, opts, state, dsd_decode_now_mono_s(), 0);
    } else {
        ctx->cold_start_armed_m = 0.0;
    }
}

/* Whether the tick's per-state work may run: a startup hunt's gate, an operator move's settle and a tracked tune's
   resolution come first. */
static int
dmr_sm_tick_ready(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    if (ctx->cold_start_hunt && !dmr_sm_cold_start_gate(ctx, opts, state, now_m, 0)) {
        return 0;
    }
    if (dmr_sm_settle_after_move(ctx, opts, state, now_m)) {
        return 0;
    }
    return dmr_cc_resolve_pending(ctx, opts, state, now_m);
}

/* The tick of the state the machine is in, once nothing comes before it. */
static void
dmr_sm_tick_state(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state, double now_m) {
    switch (ctx->state) {
        case DMR_SM_IDLE: dmr_sm_tick_idle_cold_start(ctx, opts, state, now_m); break;
        case DMR_SM_ON_CC: tick_on_cc(ctx, opts, state, now_m); break;
        case DMR_SM_TUNED: tick_tuned(ctx, opts, state, now_m, ctx->hangtime_s, ctx->grant_timeout_s); break;
        case DMR_SM_HUNTING: dmr_cc_hunt(ctx, opts, state, now_m); break;
    }
}

void
dmr_sm_tick_ctx(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (!ctx) {
        return;
    }
    /* Another machine's call has the receiver: this one's deadlines never take it back, and a follow it had is over,
       whoever owns recovery now. A follow whose tuned flag was cleared (a skip or a lockout ends the call first) is still
       this machine's to return. */
    if (opts && state && ctx->initialized && dmr_sm_ctx_foreign_follow(ctx, opts, state)) {
        dmr_sm_ctx_retire_superseded(ctx, opts, state);
        return;
    }
    if (!opts || !state || !dsd_trunk_dmr_recovery_allowed(opts, state)) {
        dmr_sm_tick_not_admitted(ctx, opts, state);
        return;
    }

    if (!ctx->initialized) {
        dmr_sm_init_ctx(ctx, opts, state);
    }

    const double now_m = dsd_decode_now_mono_s();
    if (!dmr_sm_tick_ready(ctx, opts, state, now_m)) {
        return;
    }
    dmr_sm_slot_identities_refresh(ctx, state, now_m);
    dmr_sm_bind_parked_voice(ctx, state);
    dmr_sm_select_parked_mono_slot(ctx, opts, state);
    if (dmr_sm_resident_call(ctx, opts, state)) {
        return; // no probe leaves a wanted call heard on the parked channel, its hangtime included
    }
    dmr_sm_tick_state(ctx, opts, state, now_m);
}

void
dmr_sm_cold_start_note_retune(dmr_sm_ctx_t* ctx, dsd_opts* opts, dsd_state* state) {
    if (!ctx || !ctx->initialized) {
        return;
    }
    const double now_m = dsd_decode_now_mono_s();
    // Wherever the receiver went, it is not where the machine last saw it.
    ctx->rx_seen_hz = 0;
    ctx->rx_seen_generation = 0U;
    ctx->rx_query_retry_m = 0.0;
    dmr_sm_forget_parked_voice(ctx);
    if (ctx->cold_start_hunt) {
        // Parks keeping a window that runs from the move, once settled; the probe is not where the receiver is.
        ctx->cold_start_armed_m = now_m;
        ctx->cold_start_park_pending = 1;
        ctx->cc_probe_freq_hz = 0;
        ctx->cc_rx_freq_hz = 0;
        return;
    }
    if (ctx->state == DMR_SM_IDLE) {
        if (ctx->cold_start_armed_m > 0.0) {
            ctx->cold_start_armed_m = now_m;
        }
        return;
    }
    if (opts && opts->trunk_scan_enabled == 1) {
        return; // trunk scan moves the receiver itself and restarts each target it parks
    }
    if (ctx->state == DMR_SM_TUNED && opts && state) {
        dmr_sm_abandon_carrier(ctx, opts, state, "operator-move"); // the call stays on the frequency left
    }
    dmr_sm_slots_reset(ctx); // calls heard where the receiver was are not on the new frequency
    /* Listen on the new frequency for a full window: no receiver attribution (a heartbeat or a status there names it
       anew), no probe, and a tune still in flight or failed settles first (dmr_sm_settle_after_move()). The confirmed
       control channel stays the anchor the window's expiry returns to. */
    ctx->cc_rx_freq_hz = 0;
    ctx->cc_rx_generation = 0U;
    ctx->cc_probe_freq_hz = 0;
    ctx->cc_acquiring = 0;
    ctx->cc_acquire_start_m = 0.0;
    ctx->cc_retry_after_m = 0.0;
    ctx->cc_moved_m = now_m;
    ctx->t_cc_sync_m = now_m;
    ctx->cc_tune_superseded = 1;
    ctx->cc_settle_waited = 0;
    set_state(ctx, opts, DMR_SM_ON_CC, "operator-move");
}

/* Where an XPT message was heard: read anew from a rigctl peer, whose own knob announces no move, when the site changed
   (@p same_site 0) or the last reading is DMR_RX_REREAD_S old. A read that fails leaves the record of the same site standing.
   Found elsewhere, the calls heard before are the other channel's (decided limit: one heard there since the knob was
   turned is known again from its next LC). */
static long
dmr_sm_landing_frequency(dmr_sm_ctx_t* ctx, const dsd_opts* opts, int same_site) {
    const double last_read_m = ctx->rx_read_m;
    const long recorded_hz = dmr_cc_current_frequency(opts, ctx);
    if (opts->use_rigctl != 1 || ctx->rx_read_m > last_read_m
        || (same_site && dsd_realtime_mono_s() - ctx->rx_read_m < DMR_RX_REREAD_S)) {
        return recorded_hz;
    }
    const long read_hz = dmr_cc_rigctl_frequency(opts, ctx, dsd_trunk_tuning_generation(), 0);
    if (read_hz == recorded_hz || (read_hz <= 0 && same_site)) {
        return recorded_hz;
    }
    if (read_hz <= 0) {
        ctx->rx_seen_hz = 0; // another site, and nothing says where: not the last one's channel
        ctx->rx_seen_generation = 0U;
    }
    ctx->cc_rx_freq_hz = 0; // where a tune put the receiver, which the reading (rx_seen_hz) replaces
    ctx->cc_rx_generation = 0U;
    dmr_sm_forget_parked_voice(ctx);
    return read_hz > 0 ? read_hz : 0;
}

/* The return moves to @p freq (0: none): the shared one a trunk-scan revisit and a call's release go to, and with
   @p anchor the machine's own. */
static void
dmr_sm_move_return(dmr_sm_ctx_t* ctx, dsd_state* state, long freq, int anchor) {
    ctx->cc_freq_hz = anchor ? freq : 0;
    state->trunk_cc_freq = freq;
    if (state->p25_cc_freq != freq) {
        state->p25_cc_freq = 0; // the alias every shared return prefers: an earlier owner's, elsewhere
    }
}

/* The machine lands on the frequency a system-naming message was heard on (@p without_cc: an XPT site's): its return,
   unconfirmed, with a fresh listening window. A machine at rest (IDLE) or in a startup hunt keeps its state, holds no
   receiver attribution, and once the site has a control channel somewhere no unconfirmed anchor to revisit. A tuner that
   cannot say where it is leaves no return at all, never the one of the channel left. */
static void
dmr_sm_land_site(dmr_sm_ctx_t* ctx, const dsd_opts* opts, dsd_state* state, int without_cc) {
    const long freq = dmr_sm_landing_frequency(ctx, opts, ctx->site_without_cc == without_cc);
    const int at_rest = ctx->state == DMR_SM_IDLE || ctx->cold_start_hunt;
    const double now_m = dsd_decode_now_mono_s();
    ctx->site_without_cc = without_cc;
    state->dmr_xpt_parked = (uint8_t)(without_cc != 0);
    ctx->cc_confirmed = 0;
    if (!without_cc) {
        state->dmr_mono_slot = 0; // no parked call's any more (dmr_sm_select_parked_mono_slot())
    }
    if (freq > 0 || opts->use_rigctl == 1 || opts->audio_in_type == AUDIO_IN_RTL) {
        dmr_sm_move_return(ctx, state, freq > 0 ? freq : 0, without_cc || !at_rest);
    }
    if (at_rest) {
        if (ctx->state == DMR_SM_IDLE && ctx->cold_start_armed_m > 0.0) {
            ctx->cold_start_armed_m = now_m;
        }
        return;
    }
    if (freq > 0) {
        ctx->cc_probe_freq_hz = freq;
        ctx->cc_rx_freq_hz = freq;
        ctx->cc_rx_generation = dsd_trunk_tuning_generation();
    }
    ctx->cc_acquiring = 0;
    ctx->cc_window_lost = 0;
    ctx->cc_retry_after_m = 0.0;
    ctx->cc_tune_superseded = 0;
    ctx->cc_settle_waited = 0;
    ctx->t_cc_sync_m = now_m;
    set_state(ctx, opts, DMR_SM_ON_CC, without_cc ? "site-without-cc" : "site-replaced");
}

void
dmr_sm_note_site_system(const dsd_opts* opts, dsd_state* state, uint8_t trunk) {
    if (!opts || !state || trunk == (uint8_t)DSD_RXID_DMR_TRUNK_NONE) {
        return;
    }
    const int xpt = trunk == (uint8_t)DSD_RXID_DMR_TRUNK_XPT;
    if (opts->trunk_enable != 1) {
        if (xpt && opts->trunk_is_tuned == 0) {
            dmr_cc_note_monitor_frequency(opts, state, 0); // the channel shown, as any control message's
        }
        return;
    }
    dmr_sm_ctx_t* ctx = dmr_cc_activity_context(opts, state);
    if (!ctx) {
        return;
    }
    if (!ctx->initialized) {
        dmr_sm_init_ctx(ctx, opts, state);
    }
    dmr_sm_ctx_retire_superseded(ctx, opts, state);
    if (xpt || ctx->site_without_cc) {
        dsd_trunk_recovery_note_protocol(state, DSD_TRUNK_RECOVERY_DMR);
        dmr_sm_land_site(ctx, opts, state, xpt);
    }
}

void
dmr_sm_note_system_replaced(dmr_sm_ctx_t* ctx, dsd_state* state) {
    if (!ctx) {
        return;
    }
    dmr_sm_forget_parked_voice(ctx); // the old system's calls hold nothing for the new one
    if (!ctx->site_without_cc) {
        return;
    }
    if (state && ctx->state != DMR_SM_TUNED) {
        state->dmr_mono_slot = 0; // as at a site's end on the air (dmr_sm_land_site())
    }
    const long parked_hz = ctx->cc_freq_hz;
    if (ctx->cc_tune_request_id == 0U) {
        ctx->cc_acquiring = 0; // a finished return to the old parking is no probe of the new system
        ctx->cc_probe_freq_hz = 0;
    }
    dmr_sm_note_receiver_unknown(ctx); // a rigctl peer may have been turned by hand since it was read
    ctx->site_without_cc = 0;
    ctx->cc_freq_hz = 0;
    ctx->t_cc_sync_m = dsd_decode_now_mono_s();
    /* Another owner's own control channel, validated since, may be the same frequency: that return stays. */
    if (state) {
        state->dmr_xpt_parked = 0U;
    }
    if (!state || parked_hz <= 0
        || (state->trunk_recovery_protocol != (int)DSD_TRUNK_RECOVERY_DMR
            && state->trunk_recovery_protocol != (int)DSD_TRUNK_RECOVERY_UNKNOWN)) {
        return;
    }
    if (state->trunk_cc_freq == parked_hz) {
        state->trunk_cc_freq = 0;
    }
    if (state->p25_cc_freq == parked_hz) {
        state->p25_cc_freq = 0;
    }
}

int
dmr_sm_control_message_steers(const dsd_opts* opts, const dsd_state* state) {
    const dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    return opts && state
           && (opts->trunk_enable != 1 || (!ctx->site_without_cc && !dmr_sm_ctx_foreign_follow(ctx, opts, state)));
}

int
dmr_sm_return_not_its_own(const dsd_opts* opts, const dsd_state* state) {
    const dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    return opts && state && opts->trunk_scan_enabled != 1 && ctx->state == DMR_SM_IDLE && !ctx->cold_start_hunt
           && ctx->cc_freq_hz == 0 && state->trunk_cc_freq != 0 && state->p25_cc_freq == 0;
}

int
dmr_sm_control_move_allowed(const dsd_opts* opts, const dsd_state* state) {
    return dmr_sm_control_message_steers(opts, state) && !dmr_sm_resident_call(dmr_sm_get_ctx(), opts, state);
}

int
dmr_sm_xpt_message_steers(const dsd_opts* opts, const dsd_state* state) {
    const dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    return opts && state && opts->trunk_enable == 1 && ctx->site_without_cc
           && (opts->trunk_is_tuned != 1 || dmr_sm_ctx_follow_current(ctx, opts, state));
}

int
dmr_sm_foreign_follow(const dsd_opts* opts, const dsd_state* state) {
    return opts && state && dmr_sm_ctx_foreign_follow(dmr_sm_get_ctx(), opts, state);
}

void
dmr_sm_retire_superseded_follow(const dsd_opts* opts, dsd_state* state) {
    dmr_sm_ctx_retire_superseded(dmr_sm_get_ctx(), opts, state);
}

/* Whether slot @p s holds a PI header still waiting for its call (dmr_pi_precall_fresh()), checked by the standard or by
   its vendor, no older than @p window_s and heard on this carrier. */
static int
dmr_sm_pi_waits(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state, int s, double now_m,
                double window_s) {
    const double held_m = state->dmr_pi_precall_m[s];
    if (state->dmr_pi_precall_rx[s] == 0U && state->dmr_pi_precall_ev[s] == (uint8_t)DSD_CALL_KID_EVIDENCE_NONE) {
        return 0;
    }
    return held_m > 0.0 && held_m >= ctx->parked_voice_from_m && now_m - held_m <= window_s
           && dsd_receive_allows(opts, state, DSD_SYNC_DMR_BS_VOICE_POS, s);
}

int
dmr_sm_voice_heard(const dsd_opts* opts, const dsd_state* state, double window_s) {
    if (!opts || !state || (opts->trunk_scan_enabled == 1 && !dsd_trunk_scan_hook_dmr_ctx())) {
        return 0;
    }
    const double now_m = dsd_decode_now_mono_s();
    const dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    if (ctx->heard_voice_m > 0.0 && now_m - ctx->heard_voice_m <= window_s
        && dmr_sm_still_on(ctx, opts, ctx->heard_voice_hz, ctx->heard_voice_generation)) {
        return 1;
    }
    const double pi_window_s = window_s < DMR_PI_PRECALL_HOLD_S ? window_s : DMR_PI_PRECALL_HOLD_S;
    return dmr_sm_pi_waits(ctx, opts, state, 0, now_m, pi_window_s)
           || dmr_sm_pi_waits(ctx, opts, state, 1, now_m, pi_window_s);
}

int
dmr_sm_parked_voice_held(const dsd_opts* opts, const dsd_state* state) {
    const dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    return opts && state && opts->trunk_enable == 1 && opts->trunk_is_tuned != 1 && ctx->state != DMR_SM_TUNED
           && dmr_sm_voice_heard(opts, state, ctx->hangtime_s);
}

int
dmr_sm_resident_call(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (!ctx || !opts || !state || ctx->state == DMR_SM_TUNED) {
        return 0;
    }
    const double now_m = dsd_decode_now_mono_s();
    return dmr_sm_parked_call_wanted(ctx, opts, state, 0, now_m)
           || dmr_sm_parked_call_wanted(ctx, opts, state, 1, now_m);
}

long
dmr_sm_listening_frequency(const dsd_opts* opts) {
    return opts ? dmr_cc_current_frequency(opts, dmr_sm_get_ctx()) : 0;
}

void
dmr_sm_note_hangtime(dmr_sm_ctx_t* ctx, const dsd_opts* opts) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (!ctx || !opts || (cfg && cfg->dmr_hangtime_is_set) || opts->trunk_hangtime < 0.0) {
        return;
    }
    ctx->hangtime_s = opts->trunk_hangtime;
}

void
dmr_sm_note_receiver_unknown(dmr_sm_ctx_t* ctx) {
    if (ctx) {
        ctx->cc_rx_freq_hz = 0;
        ctx->cc_rx_generation = 0U;
        ctx->rx_seen_hz = 0;
        ctx->rx_seen_generation = 0U;
        ctx->rx_query_retry_m = 0.0;
    }
}

int
dmr_sm_receiver_on(const dsd_opts* opts, long freq_hz) {
    if (!opts || freq_hz <= 0) {
        return 0;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    if (ctx->cc_tune_request_id != 0U && ctx->cc_probe_freq_hz == freq_hz) {
        return 1;
    }
    return dmr_cc_current_frequency(opts, ctx) == freq_hz;
}

int
dmr_sm_follows(const dmr_sm_ctx_t* ctx, long freq_hz) {
    return ctx && freq_hz > 0 && ctx->state == DMR_SM_TUNED && ctx->vc_freq_hz == freq_hz;
}

int
dmr_sm_follows_call(const dmr_sm_ctx_t* ctx) {
    return ctx && ctx->state == DMR_SM_TUNED;
}

int
dmr_sm_follows_slot(const dmr_sm_ctx_t* ctx, int slot) {
    return ctx && ctx->state == DMR_SM_TUNED && slot >= 0 && slot <= 1 && (ctx->vc_slot < 0 || ctx->vc_slot == slot);
}

/* The followed call a P_CLEAR is matched to: the followed grant's own identity (dmr_sm_grant_identity(), the one a later
   grant for the slot is compared with), and only while it names a call. Fail closed: once nothing stands for it (its
   call ended and another began on the slot, a companion was adopted for a retired slot, a status follow), no addressed
   clear matches, and the call ends on its terminator, timeout or hangtime. Either party of a private call matches. */
int
dmr_sm_names_followed_call(const dmr_sm_ctx_t* ctx, int slot, int is_group, uint32_t target) {
    dmr_sm_slot_ctx_t grant;
    if (!dmr_sm_follows_slot(ctx, slot) || target == 0U || !dmr_sm_grant_identity(ctx, &grant)) {
        return 0;
    }
    if (is_group) {
        return grant.judged_group && grant.target == target;
    }
    return !grant.judged_group && (grant.target == target || grant.source == target);
}

int
dmr_sm_on_control_channel(const dsd_opts* opts, const dsd_state* state) {
    return dmr_sm_ctx_on_control_channel(dmr_sm_get_ctx(), opts, state);
}

long
dmr_sm_receiver_frequency(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return dmr_sm_ctx_receiver_frequency(dmr_sm_get_ctx(), opts);
}

void
dmr_sm_note_status_follow(dsd_opts* opts, dsd_state* state, long freq_hz, int slot, long receiver_hz,
                          dsd_trunk_tune_result result, uint64_t request_id) {
    if (!opts || !state || freq_hz <= 0) {
        return;
    }
    dmr_sm_ctx_t* ctx = dmr_sm_get_ctx();
    /* As dmr_sm_follow_grant(): the carrier left behind keeps no active call, and a status follow of the carrier the
       receiver is on (the rest channel it parks on) keeps that carrier's calls and their identities. A tune still in
       flight ends them now and leaves the rest of the judgement to its landing. */
    const int leaves = dmr_sm_follow_leaves(receiver_hz, freq_hz);
    const int in_flight = leaves && dmr_sm_follow_tune_in_flight(result, request_id);
    if (in_flight) {
        dmr_sm_end_left_calls(opts, state);
    } else if (leaves) {
        dmr_sm_leave_carrier(opts, state);
    }
    /* As handle_grant() after its tune: the call's voice deadlines and its return are the machine's. Its identity is
       the channel status's, which the Capacity Plus seed publishes. */
    ctx->vc_freq_hz = freq_hz;
    ctx->vc_lpcn = 0;
    ctx->vc_channel_kind = (uint8_t)DSD_CALL_CHANNEL_NONE;
    ctx->vc_tg = 0;
    ctx->vc_dst = 0;
    ctx->vc_src = 0;
    ctx->vc_slot = -1;
    ctx->vc_follow_slot = -1;
    ctx->vc_is_group = 1;
    ctx->vc_identity_published = 1;
    ctx->vc_status_follow = 1;
    ctx->vc_crc_flags = 0;
    ctx->t_tune_m = dsd_decode_now_mono_s();
    ctx->t_carrier_m = leaves ? ctx->t_tune_m : 0.0;
    s_follows++;
    ctx->t_voice_m = 0.0;
    ctx->cc_acquiring = 0;
    dmr_sm_leave_judgement_abandon(ctx, state);
    ctx->cc_tune_request_id = 0U;
    ctx->cc_tune_superseded = 0; // a call followed since an operator move ends that move's listening window
    if (in_flight) {
        dmr_sm_leave_carrier_once_landed(ctx, request_id, receiver_hz, freq_hz);
    }
    ctx->vc_status_grant = 0;
    ctx->vc_identity_known = 0;
    ctx->vc_data_call = 0;
    ctx->vc_media_known = 1; // a channel status names voice calls
    ctx->vc_media_heard = 0; // none yet, whatever the follow before this one heard
    // The slots' identities are the status's seeds (dmr_sm_capplus_seed_arm()), or a kept carrier's own.
    dmr_sm_slots_take_carrier(ctx, freq_hz, leaves);
    if (slot >= 0 && slot <= 1) {
        ctx->vc_acquire_slots = 1 << slot; // the selected LSN's call, a private one (no seed) included
    }
    set_state(ctx, opts, DMR_SM_TUNED, "status-follow");
}

int
dmr_sm_cold_start_active(const dmr_sm_ctx_t* ctx) {
    return ctx && (ctx->cold_start_hunt || ctx->cold_start_armed_m > 0.0);
}

int
dmr_sm_cold_start_due(const dmr_sm_ctx_t* ctx, const dsd_opts* opts, const dsd_state* state) {
    if (dmr_sm_cold_start_active(ctx)) {
        return 1;
    }
    return ctx && opts && state && ctx->state == DMR_SM_IDLE && dsd_trunk_dmr_recovery_allowed(opts, state)
           && dmr_sm_hunt_eligible(ctx, opts, state);
}

/* ============================================================================
 * Global Singleton
 * ============================================================================ */

static dmr_sm_ctx_t g_dmr_sm_ctx;
static int g_dmr_sm_initialized = 0;

dmr_sm_ctx_t*
dmr_sm_get_ctx(void) {
    dmr_sm_ctx_t* scan_ctx = (dmr_sm_ctx_t*)dsd_trunk_scan_hook_dmr_ctx();
    if (scan_ctx) {
        return scan_ctx;
    }
    if (!g_dmr_sm_initialized) {
        dmr_sm_init_ctx(&g_dmr_sm_ctx, NULL, NULL);
        g_dmr_sm_initialized = 1;
    }
    return &g_dmr_sm_ctx;
}

/* ============================================================================
 * Convenience Emit Functions
 * ============================================================================ */

void
dmr_sm_emit_voice_sync(dsd_opts* opts, dsd_state* state, int slot) {
    dmr_sm_event_t ev = dmr_sm_ev_voice_sync(slot);
    dmr_sm_event(dmr_sm_get_ctx(), opts, state, &ev);
}

void
dmr_sm_emit_data_sync(dsd_opts* opts, dsd_state* state, int slot) {
    dmr_sm_event_t ev = dmr_sm_ev_data_sync(slot);
    dmr_sm_event(dmr_sm_get_ctx(), opts, state, &ev);
}

void
dmr_sm_emit_release(dsd_opts* opts, dsd_state* state, int slot) {
    dmr_sm_event_t ev = dmr_sm_ev_release(slot);
    dmr_sm_event(dmr_sm_get_ctx(), opts, state, &ev);
}

void
dmr_sm_emit_group_grant(dsd_opts* opts, dsd_state* state, long freq_hz, int lpcn, int tg, int src) {
    dmr_sm_emit_group_grant_slot(opts, state, freq_hz, lpcn, -1, tg, src);
}

void
dmr_sm_emit_group_grant_slot(dsd_opts* opts, dsd_state* state, long freq_hz, int lpcn, int slot, int tg, int src) {
    dmr_sm_event_t ev = dmr_sm_ev_group_grant(freq_hz, lpcn, tg, src);
    ev.slot = (slot >= 0 && slot <= 1) ? slot : -1;
    dmr_sm_event(dmr_sm_get_ctx(), opts, state, &ev);
}

void
dmr_sm_emit_indiv_grant(dsd_opts* opts, dsd_state* state, long freq_hz, int lpcn, int dst, int src) {
    dmr_sm_emit_indiv_grant_slot(opts, state, freq_hz, lpcn, -1, dst, src);
}

void
dmr_sm_emit_indiv_grant_slot(dsd_opts* opts, dsd_state* state, long freq_hz, int lpcn, int slot, int dst, int src) {
    dmr_sm_event_t ev = dmr_sm_ev_indiv_grant(freq_hz, lpcn, dst, src);
    ev.slot = (slot >= 0 && slot <= 1) ? slot : -1;
    dmr_sm_event(dmr_sm_get_ctx(), opts, state, &ev);
}

void
dmr_sm_init(const dsd_opts* opts, const dsd_state* state) {
    // Reset global flag to allow re-initialization with real opts/state.
    // This ensures user configuration (e.g., trunk_hangtime) is applied
    // even if the singleton was previously auto-initialized with NULLs.
    g_dmr_sm_initialized = 0;
    dmr_sm_init_ctx(dmr_sm_get_ctx(), opts, state);
}

/* ============================================================================
 * Neighbor/CC Candidate Management
 * ============================================================================ */

void
dmr_sm_on_neighbor_update(const dsd_opts* opts, dsd_state* state, const long* freqs, int count) {
    if (!opts || !state || !freqs || count <= 0 || opts->trunk_enable != 1 || dmr_sm_foreign_follow(opts, state)) {
        return;
    }

    for (int i = 0; i < count; i++) {
        long f = freqs[i];
        if (f == 0 || f == state->trunk_cc_freq) {
            continue;
        }
        (void)dsd_trunk_cc_candidates_add(state, f, 1, DSD_TRUNK_CC_CANDIDATE_CURRENT_SITE);
    }
}
