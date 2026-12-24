// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/core/analog_mode.h>
#include <dsd-neo/core/call_channel.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/tg_hold.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "call_view_internal.h"
#include "dmr_t3_view_internal.h"

/* The one field whose width is copied rather than shared: dsd_app_slot_call::name is
   sized to hold a CSV-imported group name whole, and the source is a bare char[200] with
   no constant of its own. Widening t_name without widening this would silently
   re-introduce the truncation DSD_APP_CALL_NAME_SIZE exists to prevent, in the Qt hero
   panel and the Android notification alike, with nothing failing. */
_Static_assert(sizeof(((Event_History*)0)->t_name) == DSD_APP_CALL_NAME_SIZE,
               "dsd_app_slot_call::name must match Event_History::t_name");
_Static_assert(sizeof(((Event_History*)0)->s_name) == DSD_APP_CALL_NAME_SIZE, "source label must fit the call view");
_Static_assert(sizeof(((Event_History*)0)->channel_label) == DSD_APP_CALL_CHANNEL_SIZE,
               "dsd_app_slot_call::channel must match Event_History::channel_label");

/**
 * @brief Whether the call reads as encrypted over the air, including DECRYPTABLE.
 *
 * Same definition the event ring stamps on history rows, so the live view and the call
 * log agree on which transmissions were encrypted. Disagreeing would let a decrypted
 * call play clear in one surface and hide under the log's ENC filter in another.
 */
static int
call_reads_encrypted(const dsd_call_snapshot* call) {
    return call->crypto == DSD_CALL_CRYPTO_ENCRYPTED || call->crypto == DSD_CALL_CRYPTO_ENCRYPTED_PENDING
           || call->crypto == DSD_CALL_CRYPTO_DECRYPTABLE;
}

/**
 * @brief Whether the epoch names no party: no target, source, texts or route texts.
 *
 * The field list mirrors dsd_call_state_snapshot_has_identity() (call_state.c),
 * route_text included: D-STAR, NXDN and YSF enrich the repeater pair, and a call whose
 * route decoded before its callsigns is a named transmission the canonical layer already
 * counts as one. That helper lives behind call_state_internal.h and cannot be called from
 * here, which is why this mirror exists -- but a mirror that drops a field reports idle
 * for calls the rest of the app is showing.
 */
static int
call_names_no_party(const dsd_call_snapshot* call) {
    return call->ota_target_id == 0U && call->policy_target_id == 0U && call->target_text[0] == '\0'
           && call->ota_source_id == 0U && call->source_text[0] == '\0' && call->route_text[0][0] == '\0'
           && call->route_text[1][0] == '\0';
}

/**
 * @brief Whether the epoch carries nothing that could name a transmission, by itself.
 *
 * The decoder opens one on a frame that synced far enough to be a frame and no further,
 * which happens routinely on a control channel and on noise while hunting. Rendered, it
 * becomes a call from talkgroup 0 by nobody -- and if a stale crypto header is still on
 * the slot, an encrypted one. A DMR one gets a second look in the view below: decoded voice
 * makes it a heard call (dsd_call_snapshot_anonymous_voice()).
 *
 * X2-TDMA and standalone ProVoice are the deliberate exception, matching
 * dsd_call_state_protocol_voice_is_anonymous(): those modes never parse voice into a
 * talkgroup or a source at all, so an identity-less voice epoch is the whole story the
 * protocol has. Suppressed, their transmissions would play audio and log history rows
 * while every status surface said nothing was happening.
 *
 * TETRA is exempt for another reason (issue #773): it never opens an epoch on a bare sync.
 * Its calls publish only from a CRC-checked carrier, and speech heard before any D-SETUP
 * named a party is published as a voice call with no identity -- a real transmission that
 * no PDU named, not noise. A direct mode call of security class DM-2-C, which encrypts
 * every identity (EN 300 396-3), publishes no party either.
 *
 * A played ProVoice or YSF file's call is judged by its reader's word instead: once a frame of it
 * has played (DSD_CALL_REPLAY_VOICE) it is a call, whoever it names, and before that it is none.
 */
static int
call_has_no_identity(const dsd_call_snapshot* call) {
    if (call->replay != 0U) {
        return (call->replay & DSD_CALL_REPLAY_VOICE) == 0U && call_names_no_party(call);
    }
    if (DSD_SYNC_IS_X2TDMA(call->protocol) || DSD_SYNC_IS_PROVOICE(call->protocol) || call->protocol == DSD_SYNC_ANALOG
        || DSD_SYNC_IS_TETRA(call->protocol)) {
        return 0;
    }
    return call_names_no_party(call);
}

/**
 * @brief Copy the CSV-imported group name staged on the slot's active history row.
 *
 * The staged row's target_id is stamped OTA-then-policy by the event layer, so it must be
 * compared against the same preference (the caller's resolved @p tg_id), not the OTA id
 * alone -- a policy-resolved talkgroup would never match otherwise. Nonzero required: a
 * text-only target's 0 would "match" a stale staged row.
 *
 * @return Non-zero when a name was written.
 */
static int
staged_group_name(const dsd_state* state, uint8_t slot, uint64_t tg_id, char* out, size_t out_size) {
    if (state->event_history_s == NULL || tg_id == 0U) {
        return 0;
    }
    const Event_History* staged = &state->event_history_s[slot].Event_History_Items[0];
    if (staged->t_name[0] == '\0' || staged->target_id != (uint32_t)tg_id) {
        return 0;
    }
    DSD_SNPRINTF(out, out_size, "%s", staged->t_name);
    return 1;
}

/**
 * @brief Copy the target label the event layer cached on an ended call's epoch (issue #773 B11).
 *
 * Once the call's row commits, the staged row no longer names it, so the ended-call hold reads the label cached on the
 * epoch when the row committed -- only for the numeric target it was cached for (target_label_id). A target whose text
 * names the call (dsd_call_target_text_is_name(): D-STAR, YSF and dPMR text, an M17 callsign) takes none; a numeric
 * target its text only spells (an NXDN Type-D "pp-iiii" group, issue #903) keeps its ID's label, as it does live.
 *
 * @return Non-zero when a name was written.
 */
static int
cached_group_name(const dsd_call_snapshot* call, uint64_t tg_id, char* out, size_t out_size) {
    if (call->phase != DSD_CALL_PHASE_ENDED || tg_id == 0U
        || dsd_call_target_text_is_name(call->protocol, tg_id, call->target_text) || call->target_label_id != tg_id
        || call->target_label[0] == '\0') {
        return 0;
    }
    DSD_SNPRINTF(out, out_size, "%s", call->target_label);
    return 1;
}

/* The event layer resolves source aliases before group-list exact labels. Reuse that
 * staged value only for the same nonzero source, so the previous caller cannot name
 * a new epoch. Once the row has committed (an ended call the view still holds), the
 * label the event layer cached on the epoch names it instead -- including a name a late
 * talker alias taught after the commit -- read as cached, never resolved per render.
 * Keep the OTA identity visible alongside the label in src_text; src_label carries the label
 * alone, for a surface that shows the id in a column of its own. */
static void
slot_source_text(const dsd_state* state, uint8_t slot, const dsd_call_snapshot* call, dsd_app_slot_call* out) {
    char identity[DSD_CALL_IDENTITY_TEXT_SIZE];
    if (call->source_text[0] != '\0') {
        DSD_SNPRINTF(identity, sizeof(identity), "%s", call->source_text);
    } else if (call->ota_source_id != 0U) {
        DSD_SNPRINTF(identity, sizeof(identity), "%llu", (unsigned long long)call->ota_source_id);
    } else if (dsd_call_state_format_home_source(call, identity, sizeof(identity))) {
        /* A roaming P25 radio named only by its home identity: shown, never labelled from a local list. */
    } else {
        /* No source decoded: no text, never "0", which would read as a radio numbered zero (issue #773). A label needs
           a nonzero source below, so src_label stays empty too. */
        return;
    }
    const Event_History* staged = state->event_history_s ? &state->event_history_s[slot].Event_History_Items[0] : NULL;
    const char* label = NULL;
    if (staged && call->ota_source_id != 0U && call->ota_source_id == staged->source_id && staged->s_name[0] != '\0') {
        label = staged->s_name;
    } else if (call->ota_source_id != 0U && call->source_label_id == call->ota_source_id
               && call->source_label[0] != '\0') {
        label = call->source_label;
    }
    if (label != NULL) {
        DSD_SNPRINTF(out->src_label, sizeof(out->src_label), "%s", label);
    }
    if (label != NULL && strcmp(label, identity) != 0) {
        DSD_SNPRINTF(out->src_text, sizeof(out->src_text), "%s (%s)", label, identity);
    } else {
        DSD_SNPRINTF(out->src_text, sizeof(out->src_text), "%s", identity);
    }
}

/**
 * @brief Copy the scan channel label staged on the slot's active history row.
 *
 * The event layer resolves the label once per epoch onto the same index-0 row
 * staged_group_name() reads, and clears that row when the epoch commits, so what is there
 * is this epoch's own and needs no identity check: a label says where the tuner sat,
 * which every call in the epoch shares. Left empty when the receiver is not scanning.
 */
static void
staged_channel_label(const dsd_state* state, uint8_t slot, char* out, size_t out_size) {
    if (state->event_history_s == NULL) {
        return;
    }
    const Event_History* staged = &state->event_history_s[slot].Event_History_Items[0];
    if (staged->channel_label[0] == '\0') {
        return;
    }
    DSD_SNPRINTF(out, out_size, "%s", staged->channel_label);
}

/**
 * @brief Fill @c channel, @c tg_label and @c name for a call the slot line is going to show.
 *
 * @c tg_label is the target's own label and is filled first, whatever headlines the call: a
 * surface that shows the service or channel name can still name the talkgroup beside it.
 *
 * The staged row outlives a call by design and must not caption the next one, which is
 * what the target_id comparison inside staged_group_name() guards; once an ended call's row
 * has committed, the label cached on its epoch names it (cached_group_name()). Below it, the order
 * the call history applies: a textual target is a name of its own; a bare talkgroup
 * number is not, so the scan channel the call was heard on names it -- the only name
 * encrypted traffic on a conventional list ever gets -- and the number stays in tg_text
 * for the subline.
 */
static void
slot_call_name(const dsd_state* state, uint8_t slot, const dsd_call_snapshot* call, dsd_app_slot_call* out) {
    staged_channel_label(state, slot, out->channel, sizeof(out->channel));
    /* The target's own label, whatever ends up headlining the call below. */
    if (!staged_group_name(state, slot, out->tg_id, out->tg_label, sizeof(out->tg_label))) {
        (void)cached_group_name(call, out->tg_id, out->tg_label, sizeof(out->tg_label));
    }
    /* Once the row has committed (an ended call the view still holds), the channel label the event layer cached on
       the call names it as it did on air (issue #782). */
    if (out->channel[0] == '\0' && call->channel_label_epoch != 0U && call->channel_label_epoch == call->epoch) {
        DSD_SNPRINTF(out->channel, sizeof(out->channel), "%s", call->channel_label);
    }
    DSD_SNPRINTF(out->service, sizeof(out->service), "%s", call->service_label);
    out->receive_identity = call->receive_identity;
    if (call->service_label[0]) {
        DSD_SNPRINTF(out->name, sizeof(out->name), "%s", call->service_label);
        return;
    }
    if (call->protocol == DSD_SYNC_ANALOG) {
        /* No channel: the mode the call was heard in names it, "Analog" on audio input where the mode is unknown. */
        const char* mode =
            dsd_analog_mode_known(call->analog_mode) ? dsd_analog_mode_name(call->analog_mode) : "Analog";
        DSD_SNPRINTF(out->name, sizeof(out->name), "%s", out->channel[0] ? out->channel : mode);
        return;
    }
    if (out->tg_label[0] != '\0') {
        DSD_SNPRINTF(out->name, sizeof(out->name), "%s", out->tg_label);
        return;
    }
    /* A target whose text names the call heads it; a numeric one (its text, if any, only spells the number) yields to
       the channel (dsd_call_target_text_is_name()). */
    const char* fallback =
        (!dsd_call_target_text_is_name(call->protocol, out->tg_id, call->target_text) && out->channel[0] != '\0')
            ? out->channel
            : out->tg_text;
    /* A played call whose file names no target has its history's name; the target stays empty. */
    if (fallback[0] == '\0' && call->replay != 0U) {
        fallback = dsd_call_played_fallback_name(call->protocol, call->kind == DSD_CALL_KIND_PRIVATE_VOICE);
    }
    DSD_SNPRINTF(out->name, sizeof(out->name), "%s", fallback);
}

/**
 * @brief The protocol's display name for @c protocol_label: the sync table's name, except where that names a frame type
 * or a protocol family rather than the protocol (X2-TDMA, ProVoice, EDACS, D-STAR, M17). Empty for analog, whose
 * channel names its call, for the generic digital sync (no protocol) and for no sync.
 */
static void
slot_protocol_label(int protocol, char* out, size_t out_size) {
    const char* label = dsd_synctype_to_string(protocol);
    if (DSD_SYNC_IS_X2TDMA(protocol)) {
        label = "X2-TDMA";
    } else if (DSD_SYNC_IS_PROVOICE(protocol)) {
        label = "ProVoice";
    } else if (DSD_SYNC_IS_EDACS_ONLY(protocol)) {
        label = "EDACS";
    } else if (DSD_SYNC_IS_DSTAR(protocol)) {
        label = "D-STAR";
    } else if (DSD_SYNC_IS_M17(protocol)) {
        label = "M17";
    } else if (protocol == DSD_SYNC_ANALOG || protocol == DSD_SYNC_DIGITAL || strcmp(label, "NONE") == 0
               || strcmp(label, "UNKNOWN") == 0) {
        label = "";
    }
    DSD_SNPRINTF(out, out_size, "%s", label);
}

int
dsd_app_call_line_state(int lookup, const dsd_call_snapshot* call, double now_m, double hold_s) {
    if (lookup <= 0 || call == NULL) {
        return DSD_APP_CALL_LINE_NONE;
    }
    if (dsd_app_call_withheld(call)) {
        return DSD_APP_CALL_LINE_IDLE;
    }
    if (call->phase == DSD_CALL_PHASE_ACTIVE) {
        return DSD_APP_CALL_LINE_ACTIVE;
    }
    if (call->phase != DSD_CALL_PHASE_ENDED) {
        return DSD_APP_CALL_LINE_IDLE;
    }
    /* Against the hold's end itself, the one sum the notification cache's deadline is (app_slot_call_view_expiry()), so
       the live line and the cached one can never round apart at the boundary. */
    return (now_m < call->ended_m + hold_s) ? DSD_APP_CALL_LINE_ENDED : DSD_APP_CALL_LINE_IDLE;
}

static uint32_t
call_action_refuse(int* why, int reason) {
    if (why != NULL) {
        *why = reason;
    }
    return 0U;
}

/* What Skip and Lock out share: an active call of a protocol with talkgroup actions, with a talkgroup number. */
static uint32_t
call_action_target(const dsd_call_snapshot* call, int* why) {
    if (call == NULL || call->phase != DSD_CALL_PHASE_ACTIVE) {
        return call_action_refuse(why, DSD_APP_CALL_ACTION_ENDED);
    }
    if (DSD_SYNC_IS_EDACS(call->protocol)) {
        return call_action_refuse(why, DSD_APP_CALL_ACTION_PROTOCOL);
    }
    /* An M17 target is its encoded destination callsign: a short callsign encodes to a small number that skipping or
       locking out would apply to the talkgroup of that number (and save it). */
    if (dsd_tg_protocol_names_by_callsign(call->protocol)) {
        return call_action_refuse(why, DSD_APP_CALL_ACTION_CALLSIGN);
    }
    /* The over-the-air target: the talkgroup every frontend shows. On a patched P25 call the policy target is only
       the member WG the grant matched, and acting on that member leaves the supergroup free to tune. */
    const uint64_t target = call->ota_target_id != 0U ? call->ota_target_id : call->policy_target_id;
    if (target == 0U || target > UINT32_MAX) {
        return call_action_refuse(why, DSD_APP_CALL_ACTION_NO_TALKGROUP);
    }
    if (why != NULL) {
        *why = DSD_APP_CALL_ACTION_OK;
    }
    return (uint32_t)target;
}

uint32_t
dsd_app_call_skip_target(const dsd_call_snapshot* call, int* why) {
    const uint32_t target = call_action_target(call, why);
    if (target != 0U && call->ota_source_id > UINT32_MAX) {
        return call_action_refuse(why, DSD_APP_CALL_ACTION_NO_TALKGROUP);
    }
    return target;
}

void
dsd_app_slot_call_from_file(dsd_app_slot_call* line) {
    if (line == NULL) {
        return;
    }
    line->hold_id = 0U;
    line->skip_target = 0U;
    line->lockout_target = 0U;
    if (line->state == DSD_APP_CALL_LINE_ACTIVE) {
        line->skip_refusal = (uint8_t)DSD_APP_CALL_ACTION_FILE;
        line->lockout_refusal = (uint8_t)DSD_APP_CALL_ACTION_FILE;
    }
}

uint32_t
dsd_app_call_lockout_target(const dsd_call_snapshot* call, int* why) {
    /* A private call's target is a radio. A lockout writes a talkgroup row, which would block the talkgroup with that
       number; a radio is blocked from the radio ID list instead (issue #773). */
    if (call != NULL && call->phase == DSD_CALL_PHASE_ACTIVE && !DSD_SYNC_IS_EDACS(call->protocol)
        && !dsd_tg_protocol_names_by_callsign(call->protocol) && call->kind == DSD_CALL_KIND_PRIVATE_VOICE) {
        return call_action_refuse(why, DSD_APP_CALL_ACTION_PRIVATE);
    }
    return call_action_target(call, why);
}

uint32_t
app_slot_call_elapsed_ms(double started_m, double ref_m) {
    const double elapsed = ref_m - started_m;
    const double elapsed_ms = (elapsed > 0.0) ? (elapsed * 1000.0) : 0.0;
    /* Saturating rather than a bare cast: converting a double whose value does not fit
       the destination is undefined behavior, not a wrap (C11 6.3.1.4), and UBSan's
       float-cast-overflow traps it. An ACTIVE epoch is held open by sync alone -- nothing
       ages one out -- so 49.7 days is reachable in principle on a long-lived session. */
    return (elapsed_ms >= (double)UINT32_MAX) ? UINT32_MAX : (uint32_t)elapsed_ms;
}

int
app_slot_call_expired(const dsd_app_slot_call_expiry* expiry, double now_m) {
    if (expiry == NULL || expiry->deadline_m <= 0.0) {
        return 0;
    }
    return expiry->inclusive ? now_m >= expiry->deadline_m : now_m > expiry->deadline_m;
}

void
dsd_app_slot_call_view(const dsd_state* state, uint8_t slot, double now_m, dsd_app_slot_call* out) {
    app_slot_call_view_expiry(state, slot, now_m, out, NULL);
}

/* The parties, the IDs the actions send, and what Hold, Skip and Lock out act on, from @p call. */
static void
slot_call_parties(const dsd_state* state, const dsd_call_snapshot* call, dsd_app_slot_call* out) {
    out->kind = (uint8_t)call->kind;
    slot_protocol_label(call->protocol, out->protocol_label, sizeof(out->protocol_label));
    /* A target that has not decoded has no text: "0" would read as a talkgroup numbered zero. */
    if (call->target_text[0] != '\0') {
        DSD_SNPRINTF(out->tg_text, sizeof(out->tg_text), "%s", call->target_text);
    } else if (call->ota_target_id != 0U) {
        DSD_SNPRINTF(out->tg_text, sizeof(out->tg_text), "%llu", (unsigned long long)call->ota_target_id);
    }
    out->src_id = call->ota_source_id;
    /* Same preference order the event layer uses: the OTA id when one decoded, the
       policy-resolved id otherwise. Text-only targets stay 0. */
    out->tg_id = (call->ota_target_id != 0U) ? call->ota_target_id : call->policy_target_id;
    /* What a Hold of this call sends, as TG_HOLD_TOGGLE and the terminal's hold keys choose it: the admitted target
       (a P25 patch call's member, not its shown supergroup), the caller of a private call whose callee is not known;
       never a callsign family's address or a number past 24 bits. */
    out->hold_id = dsd_tg_hold_id_of_snapshot(call, state->ea_mode);
    /* What Skip and Lock out act on, by the rule their handlers apply, so a frontend offers them only where they act. */
    int refusal = DSD_APP_CALL_ACTION_OK;
    out->skip_target = dsd_app_call_skip_target(call, &refusal);
    out->skip_refusal = (uint8_t)refusal;
    out->lockout_target = dsd_app_call_lockout_target(call, &refusal);
    out->lockout_refusal = (uint8_t)refusal;
}

/* When the shown line stops being shown: an ended line when its hold runs out, as dsd_app_call_line_state() reads it;
   an anonymous DMR line when its voice goes stale, strictly after the fresh window, as
   dsd_call_snapshot_anonymous_voice() reads it; otherwise none. */
static void
slot_call_deadline(const dsd_call_snapshot* call, int line, int anonymous_voice, dsd_app_slot_call_expiry* expiry) {
    if (expiry == NULL) {
        return;
    }
    if (line == DSD_APP_CALL_LINE_ENDED) {
        expiry->deadline_m = call->ended_m + DSD_APP_CALL_LINE_ENDED_HOLD_S;
        expiry->inclusive = 1U;
    } else if (anonymous_voice) {
        expiry->deadline_m = call->media_updated_m + DSD_CALL_ANONYMOUS_VOICE_FRESH_S;
        expiry->inclusive = 0U;
    }
}

void
app_slot_call_view_expiry(const dsd_state* state, uint8_t slot, double now_m, dsd_app_slot_call* out,
                          dsd_app_slot_call_expiry* expiry) {
    if (expiry != NULL) {
        expiry->deadline_m = 0.0;
        expiry->inclusive = 0U;
    }
    if (out == NULL) {
        return;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    out->state = DSD_APP_CALL_LINE_NONE;
    if (state == NULL) {
        return;
    }

    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof(call));
    const int line =
        dsd_app_call_line_state(dsd_call_state_get(state, slot, &call), &call, now_m, DSD_APP_CALL_LINE_ENDED_HOLD_S);
    out->state = line;
    if (line != DSD_APP_CALL_LINE_ACTIVE && line != DSD_APP_CALL_LINE_ENDED) {
        return;
    }

    /* An epoch with nothing in it is not a transmission anyone can be shown -- except a DMR call whose IDs could not be
       read (over-the-air encryption, a RAS call without the key, a missed header), while its voice is fresh: DMR voice
       reaches the vocoder only through the colour-code voice gate, and the vocoder marks the media, so that epoch is a
       heard transmission. Active only, and gone once the voice is stale: no ended hold, since nothing says which
       ended epoch the log keeps. */
    const int anonymous_voice =
        line == DSD_APP_CALL_LINE_ACTIVE && dsd_call_snapshot_anonymous_voice(&call, now_m) == 1;
    if (call_has_no_identity(&call) && !anonymous_voice) {
        out->state = DSD_APP_CALL_LINE_IDLE;
        return;
    }
    out->identityless = (call.protocol != DSD_SYNC_ANALOG && call_names_no_party(&call)) ? 1U : 0U;
    slot_call_parties(state, &call, out);

    /* The staged row is the event layer's (the P25 watchdog commits it from its own thread): read it under the
       history transaction. dsd_call_state_get() above takes the same lock itself, so not around that. */
    dsd_event_history_transaction transaction;
    dsd_event_history_transaction_begin((dsd_state*)state, &transaction);
    slot_source_text(state, slot, &call, out);
    slot_call_name(state, slot, &call, out);
    dsd_event_history_transaction_end(&transaction);

    out->emergency = call.emergency;
    out->priority = call.priority;
    out->has_service_metadata = call.has_service_metadata;

    out->enc = call_reads_encrypted(&call) ? 1U : 0U;
    if (out->enc) {
        out->algid = call.algid;
        out->kid = call.kid;
        out->alg_known = (uint8_t)(dsd_call_snapshot_shown_algorithm(&call, &out->shown_alg) != 0);
        out->kid_known = (uint8_t)(dsd_call_snapshot_key_id(&call, &out->shown_kid) != 0);
    }

    out->started_m = call.started_m;
    out->elapsed_ms =
        app_slot_call_elapsed_ms(call.started_m, (line == DSD_APP_CALL_LINE_ENDED) ? call.ended_m : now_m);
    slot_call_deadline(&call, line, anonymous_voice, expiry);
}

/* The earliest-starting ACTIVE line among those whose identityless flag is @p identityless, or -1. Strict comparison
   keeps the lowest index for exact ties and missing starts. */
static int
lead_among_active(const int* line_states, const double* started_m, const uint8_t* identityless, unsigned count,
                  int nameless) {
    int lead = -1;
    for (unsigned slot = 0; slot < count; slot++) {
        const int slot_nameless = identityless != NULL && identityless[slot] != 0U;
        if (line_states[slot] == DSD_APP_CALL_LINE_ACTIVE && slot_nameless == nameless
            && (lead < 0 || (started_m != NULL && started_m[slot] < started_m[lead]))) {
            lead = (int)slot;
        }
    }
    return lead;
}

int
dsd_app_lead_slot(const int* line_states, const double* started_m, const uint8_t* identityless, unsigned count) {
    if (line_states == NULL) {
        return -1;
    }
    /* Rank open epochs first, so an ended call never outranks a live one; among them, a named call before one that
       names no party. */
    int lead = lead_among_active(line_states, started_m, identityless, count, 0);
    if (lead < 0) {
        lead = lead_among_active(line_states, started_m, identityless, count, 1);
    }
    if (lead >= 0) {
        return lead;
    }
    for (unsigned slot = 0; slot < count; slot++) {
        if (line_states[slot] == DSD_APP_CALL_LINE_ENDED) {
            return (int)slot;
        }
    }
    return -1;
}

static long int
app_canonical_active_p25_freq(const dsd_call_state_snapshot* calls) {
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        const dsd_call_snapshot* call = &calls->slots[slot];
        if (call->phase == DSD_CALL_PHASE_ACTIVE && DSD_SYNC_IS_P25(call->protocol) && call->frequency_hz > 0) {
            return (long int)call->frequency_hz;
        }
    }
    return 0;
}

static int
app_extract_channel_token(const char* channel_str, char* tok, size_t tok_len) {
    const char* p = strstr(channel_str, "Ch:");
    if (!p || tok_len == 0) {
        return 0;
    }
    p += 3;
    while (*p == ' ') {
        p++;
    }
    size_t t = 0;
    while (*p && t + 1 < tok_len) {
        char c = *p;
        int is_hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
        if (!is_hex) {
            break;
        }
        tok[t++] = c;
        p++;
    }
    tok[t] = '\0';
    return t > 0;
}

static long int
app_lookup_trunk_chan_map(const dsd_state* state, const char* tok) {
    char* endp = NULL;
    long ch_hex = strtol(tok, &endp, 16);
    if (endp && *endp == '\0' && ch_hex > 0 && ch_hex < 65535) {
        long int freq = state->trunk_chan_map[ch_hex];
        if (freq != 0) {
            return freq;
        }
    }
    long ch_dec = strtol(tok, &endp, 10);
    if (endp && *endp == '\0' && ch_dec > 0 && ch_dec < 65535) {
        return state->trunk_chan_map[ch_dec];
    }
    return 0;
}

/* The frequency of the channel a DMR recent-activity row names, by the kind its grant gave it: a Tier III LPCN at the
   frequency DMR uses (the user's entry over the shared row: a hidden channel has none, whatever another protocol left
   there); any other (a Connect Plus LCN, a Capacity Plus LSN), the shared map row, which the user's Tier III channels
   never name. */
static long int
app_dmr_activity_channel_freq(const dsd_state* state, const dsd_call_observation* observation) {
    const uint32_t channel = observation->channel;
    if (channel == 0U || channel >= (uint32_t)DSD_TRUNK_CHAN_MAP_SIZE) {
        return 0;
    }
    if (observation->channel_kind == (uint8_t)DSD_CALL_CHANNEL_LPCN) {
        return dsd_app_dmr_t3_channel_hz(state, channel);
    }
    return state->trunk_chan_map[channel];
}

static long int
app_recent_activity_vc_freq(const dsd_state* state) {
    dsd_recent_activity_snapshot recent;
    if (dsd_recent_activity_copy_snapshot(state, &recent) <= 0) {
        return 0;
    }
    const uint64_t now_ms = (uint64_t)(dsd_decode_now_mono_s() * 1000.0);
    for (int i = 0; i < DSD_RECENT_ACTIVITY_COUNT; i++) {
        const dsd_recent_activity_entry* entry = &recent.entries[i];
        if (entry->updated_m_ms != 0U && now_ms >= entry->updated_m_ms
            && now_ms - entry->updated_m_ms > DSD_RECENT_ACTIVITY_TTL_MS) {
            continue;
        }
        if (entry->observation.frequency_hz > 0) {
            return (long int)entry->observation.frequency_hz;
        }
        /* A DMR row names its channel in the observation: a Tier III notice shows it in decimal, which the hex-first
           text lookup below would read as another channel (discussion #900 B11). No frequency for it is none. */
        if (DSD_SYNC_IS_DMR(entry->observation.protocol)) {
            const long int frequency = app_dmr_activity_channel_freq(state, &entry->observation);
            if (frequency != 0) {
                return frequency;
            }
            continue;
        }
        const char* activity = entry->notice;
        if (!activity || activity[0] == '\0') {
            continue;
        }
        char channel[8] = {0};
        if (!app_extract_channel_token(activity, channel, sizeof(channel))) {
            continue;
        }
        const long int frequency = app_lookup_trunk_chan_map(state, channel);
        if (frequency != 0) {
            return frequency;
        }
    }
    return 0;
}

long int
dsd_app_vc_freq(const dsd_state* state) {
    if (!state) {
        return 0;
    }
    dsd_call_state_snapshot calls;
    const int has_canonical = dsd_call_state_copy_snapshot(state, &calls) > 0;
    if (has_canonical) {
        const long int canonical_frequency = app_canonical_active_p25_freq(&calls);
        if (canonical_frequency != 0) {
            return canonical_frequency;
        }
    }
    if (state->trunk_vc_freq[0] != 0) {
        return state->trunk_vc_freq[0];
    }
    if (state->p25_vc_freq[0] != 0) {
        return state->p25_vc_freq[0];
    }
    return app_recent_activity_vc_freq(state);
}

long int
dsd_app_cc_freq(const dsd_state* state) {
    if (!state) {
        return 0;
    }
    return (state->trunk_cc_freq != 0) ? state->trunk_cc_freq : state->p25_cc_freq;
}
