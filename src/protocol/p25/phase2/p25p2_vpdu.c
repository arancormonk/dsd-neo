// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*-------------------------------------------------------------------------------
 * p25p2_vpdu.c
 * Phase 2 Variable PDU (and TSBK PDU) Handling
 *
 * LWVMOBILE
 * 2022-10 DSD-FME Florida Man Edition
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/embedded_alias.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/unit_activity_reason.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/protocol/p25/p25_callsign.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_crc.h>
#include <dsd-neo/protocol/p25/p25_crypto.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_vpdu.h>
#include <dsd-neo/protocol/p25/p25p2_mac_parse.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/signal_search_hooks.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "../p25_cc_update.h"
#include "../p25_dso.h"
#include "../p25_extended_function.h"
#include "../p25_heard_tg.h"
#include "../p25_search_site.h"
#include "../p25_trunk_sm_internal.h"
#include "../p25_unit_activity.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "p25p2_color_code.h"
#include "p25p2_frame_internal.h"
#include "p25p2_voice_home.h"

static inline void dsd_append(char* dst, size_t dstsz, const char* src);

#if defined(__GNUC__) || defined(__clang__)
#define VPDU_MAYBE_UNUSED __attribute__((unused))
#define VPDU_LABEL_UNUSED __attribute__((unused))
#else
#define VPDU_MAYBE_UNUSED
#define VPDU_LABEL_UNUSED
#endif

/** @brief Octets a MAC PDU actually carries. */
#define P25P2_MAC_OCTETS         24

/**
 * @brief Staging span for the MAC octets handed to the block handlers.
 *
 * Handlers address fields as MAC[N + len_a] with a fixed N and a len_a taken from the
 * received segment offset. Newer handlers bound that sum (see p25p2_vpdu_can_read), but
 * many of the older ones index raw, so a segment offset near the end of the PDU could
 * read past a bare 24-octet array. Staging into P25P2_MAC_OCTETS real octets followed by
 * a zero-filled tail keeps every such read in range and yields the absent-field value.
 * Well-formed PDUs never reach the tail.
 *
 * This is containment, not a substitute for bounding each handler; the remaining raw
 * MAC[N + len_a] sites still deserve an audit.
 */
#define P25P2_MAC_STAGING_OCTETS (P25P2_MAC_OCTETS * 2)

/* The label of a call's target as the call history names it (dsd_call_target_label_lookup(), issue #773 D4). */
static void
p25p2_vpdu_print_target_label(const dsd_state* state, dsd_call_kind kind, uint32_t id) {
    char name[DSD_SOURCE_ALIAS_NAME_MAX];
    if (id != 0U && dsd_call_target_label_lookup(state, kind, id, NULL, 0, name, sizeof(name))) {
        DSD_FPRINTF(stderr, " [%s]", name);
    }
}

/* The label of a call's source radio; a special address names no radio, so it has none (issue #1041). */
static void
p25p2_vpdu_print_source_label(const dsd_state* state, uint32_t id) {
    char name[DSD_SOURCE_ALIAS_NAME_MAX];
    if (p25_source_id_is_subscriber(id) && dsd_source_label_lookup(state, id, NULL, 0, name, sizeof(name))) {
        DSD_FPRINTF(stderr, " [%s]", name);
    }
}

/* " SRC: n" for an activity notice whose source is a radio, "" otherwise: a special address names none (issue #1041). */
static const char*
p25p2_vpdu_source_fragment(char* out, size_t out_size, int source) {
    out[0] = '\0';
    if (source > 0 && p25_source_id_is_subscriber((uint32_t)source)) {
        DSD_SNPRINTF(out, out_size, " SRC: %d", source);
    }
    return out;
}

static void p25p2_vpdu_publish_activityf(dsd_state* state, uint8_t index, dsd_call_kind kind, uint64_t target,
                                         uint64_t source, uint16_t channel, long int frequency,
                                         uint16_t service_options, const char* fmt, ...) DSD_ATTR_FORMAT(printf, 9, 10);

static void
p25p2_vpdu_publish_activityf(dsd_state* state, uint8_t index, dsd_call_kind kind, uint64_t target, uint64_t source,
                             uint16_t channel, long int frequency, uint16_t service_options, const char* fmt, ...) {
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    va_list ap;
    va_start(ap, fmt);
    DSD_VSNPRINTF(notice, sizeof notice, fmt, ap);
    va_end(ap);
    if (frequency == 0 && dsd_state_trunk_chan_valid(channel)) {
        frequency = state->trunk_chan_map[channel];
    }
    const dsd_call_observation observation = {
        .protocol = state->lastsynctype,
        .slot = index & 1U,
        .kind = kind,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
        .channel = channel,
        .frequency_hz = frequency,
        .service_options = service_options,
        .emergency = (service_options & 0x80U) != 0U,
        .has_service_metadata = 1U,
    };
    (void)dsd_recent_activity_publish(state, index, &observation, notice, 0U);
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int type;
    p25_mac_pdu_type pdu_type;
    unsigned long long int* mac;
    struct p25p2_mac_result* mac_res;
    int len_a;
    int len_b;
    int len_c;
    int slot;
    int skip_rest;
    int end_pdu;
    int iter_idx;
    int crc_ok; /* 0: a MAC_SIGNAL -F let through with a failed CRC (process_MAC_VPDU_crc()) */
    /* 1: one Phase 1 TSBK in MAC form; process_MAC_VPDU_bridged_p1() alone sets it. */
    int bridged_p1;
    /* 1 while the voice user being observed carries no source field by design (the telephone interconnect voice user,
       issue #1041): its call is not a radio's (dsd_call_observation::source_absent). */
    int voice_source_absent;
} p25p2_vpdu_ctx;

static int
p25p2_vpdu_voice_protocol(const dsd_state* state) {
    if (state && DSD_SYNC_IS_P25P2(state->synctype)) {
        return state->synctype;
    }
    if (state && DSD_SYNC_IS_P25P2(state->lastsynctype)) {
        return state->lastsynctype;
    }
    return DSD_SYNC_P25P2_POS;
}

/* The policy target of a voice user naming @p target, from @p current (the slot's call before the observation, NULL for
 * none) or the trunk state machine's slot. */
static uint64_t
p25p2_vpdu_voice_policy_target(const dsd_state* state, int slot, dsd_call_kind kind, uint64_t target,
                               const dsd_call_snapshot* current) {
    if (!state || kind != DSD_CALL_KIND_GROUP_VOICE || slot < 0 || slot > 1) {
        return target;
    }

    if (current && current->phase == DSD_CALL_PHASE_ACTIVE && current->ota_target_id == target
        && current->policy_target_id != 0U) {
        return current->policy_target_id;
    }

    const p25_sm_ctx_t* sm = p25_sm_get_ctx();
    if (sm && sm->slots[slot].ota_tg > 0 && (uint64_t)(uint32_t)sm->slots[slot].ota_tg == target
        && sm->slots[slot].target_id > 0) {
        return (uint64_t)(uint32_t)sm->slots[slot].target_id;
    }
    return target;
}

static int
p25p2_vpdu_is_encrypted_probe(const dsd_opts* opts, int service_options) {
    return service_options >= 0 && (service_options & 0x40) != 0 && opts && opts->trunk_enable == 1
           && opts->trunk_is_tuned == 1 && opts->trunk_tune_enc_calls == 0;
}

// Whether a voice-user block on this slot describes traffic this receiver is
// actually following. Independent of the outer PDU type: it answers "may we
// track this slot at all", not "is a transmission on the air right now".
static int
p25p2_vpdu_voice_is_addressable(const dsd_opts* opts, const dsd_state* state, int slot) {
    if (!state || state->p2_is_lcch == 1 || slot < 0 || slot > 1) {
        return 0;
    }
    if (!opts || opts->trunk_enable != 1) {
        return 1;
    }

    const p25_sm_ctx_t* sm = p25_sm_get_ctx();
    return opts->trunk_is_tuned == 1 && sm && sm->state == P25_SM_TUNED && sm->slots[slot].grant_active
           && !sm->slots[slot].data_call;
}

// Whether the outer PDU type makes this voice user positive evidence that a
// transmission is on the air. IDLE and HANGTIME carry voice-user messages that
// re-describe the call that just ended, so they must not drive a canonical
// epoch. Both reference decoders draw the line at exactly these two types:
// sdrtrunk routes IDLE/HANGTIME to continueState() instead of its traffic
// channel call update, and op25 drains audio for them while still decoding the
// embedded MAC messages.
static int
p25p2_vpdu_pdu_type_is_live_voice(p25_mac_pdu_type pdu_type) {
    return pdu_type != P25_MAC_PDU_IDLE && pdu_type != P25_MAC_PDU_HANGTIME;
}

static void
p25p2_vpdu_update_voice_crypto(dsd_state* state, int slot, int service_options, int began, int encrypted_probe) {
    if (service_options < 0 || encrypted_probe) {
        return;
    }
    if (began > 0) {
        p25_crypto_begin_voice_call(state, DSD_P25_CRYPTO_PHASE2, slot, service_options, 0);
        return;
    }
    if ((service_options & 0x40) != 0
        && (state->p25_crypto_state[slot] == DSD_P25_CRYPTO_UNKNOWN
            || state->p25_crypto_state[slot] == DSD_P25_CRYPTO_CLEAR)) {
        p25_crypto_mark_encrypted_pending(state, slot);
    }
}

// A live-typed voice user whose four-burst SACCH assembly straddled the
// accepted MAC_END_PTT still re-describes the ended transmission. Track the
// slot -- liveness and crypto classification -- without reopening a canonical
// epoch, which would commit the ended call's row a second time.
static int
p25p2_vpdu_voice_repeats_recent_end(dsd_opts* opts, dsd_state* state, int slot, uint64_t target,
                                    uint64_t subscriber_source, int service_options) {
    dsd_call_snapshot current = {0};
    if (dsd_call_state_get(state, (uint8_t)slot, &current) <= 0 || current.phase != DSD_CALL_PHASE_ENDED
        || !p25_sm_voice_user_repeats_recent_end(slot, (int)target, (int)subscriber_source, dsd_decode_now_mono_s())) {
        return 0;
    }
    p25p2_vpdu_update_voice_crypto(state, slot, service_options, 0,
                                   p25p2_vpdu_is_encrypted_probe(opts, service_options));
    dsd_p25_sm_logf(
        opts, "event=voice_observation_suppressed path=p2-vpdu reason=repeats-recent-end slot=%d tg=%llu src=%llu",
        slot, (unsigned long long)target, (unsigned long long)subscriber_source);
    return 1;
}

// Whether a voice user for @p slot names a group or private voice call this decoder can track.
static int
p25p2_vpdu_voice_observable(const dsd_opts* opts, const dsd_state* state, int slot, dsd_call_kind kind,
                            uint64_t target) {
    return state && slot >= 0 && slot <= 1 && target != 0U
           && (kind == DSD_CALL_KIND_GROUP_VOICE || kind == DSD_CALL_KIND_PRIVATE_VOICE)
           && p25p2_vpdu_voice_is_addressable(opts, state, slot);
}

/* What a voice user that observed the slot's call names beyond the observation: its home identity, bound to the
 * working address it carried, or that working address alone, which takes away a home an earlier talker's voice user
 * left on the call (p25p2_note_voice_home()); both only from a MAC whose CRC passed (the CRC/FEC publication rule). And
 * its identity for the trunk state machine's record. The identity tracking reads the source field as received: a
 * special address there is evidence (it names no radio, so the talker kept for display loses its verdict), never an
 * omitted field. An extended voice user naming its talker by a home SUID alone (Source Address 0) names no local radio
 * either: the working address the call keeps from an earlier talker loses its verdict, so no alias is learned for it. */
static void
p25p2_vpdu_note_voice_user(const dsd_opts* opts, dsd_state* state, int slot, dsd_call_kind kind, uint64_t target,
                           uint64_t source, const dsd_call_source_home* home, int crc_ok) {
    if (crc_ok) {
        const uint32_t working = p25_source_id_is_subscriber(source) ? (uint32_t)source : 0U;
        dsd_call_source_home bound = {0};
        if (home != NULL) {
            bound = *home;
            bound.source = working;
        }
        p25p2_note_voice_home(opts, state, slot, working, &bound);
    }
    const uint8_t home_only = (uint8_t)(home != NULL && home->valid != 0U && !p25_source_id_is_subscriber(source));
    p25_sm_note_call_identity(state, slot, (uint32_t)source, (uint32_t)target, kind == DSD_CALL_KIND_GROUP_VOICE,
                              crc_ok ? (uint8_t)P25_SM_IDENTITY_CHECKED_ALL : 0U, home_only);
    /* A source field of 0 names nobody, and a special address or a home alone withdrew the talker just above. */
    if (crc_ok && p25_source_id_is_subscriber(source)) {
        dsd_p25_l3h_alias_talker_named(opts, state, (uint8_t)slot, (uint32_t)source);
    }
}

/* A CRC-passed group voice user that observed the slot's call (dsd_call_state_observe() returned @p began >= 0) waits
 * for that call's traffic to prove its group (issue #903); the regroup evidence is the message's own (@p regroup). One
 * that continued an epoch already noted (@p before, the slot's call before the observation: observe returns 0 only
 * when the epoch stays) has nothing left to prove: a field check, no call lookup. */
static void
p25p2_vpdu_heard_voice_user(const p25p2_vpdu_ctx* ctx, int slot, dsd_call_kind kind, uint64_t target, int regroup,
                            int began, const dsd_call_snapshot* before) {
    if (began < 0 || !ctx->crc_ok || kind != DSD_CALL_KIND_GROUP_VOICE) {
        return;
    }
    if (began == 0 && before != NULL && before->heard_noted != 0U) {
        return;
    }
    p25p2_heard_tg_voice_user(ctx->state, (uint8_t)slot, (uint32_t)target, regroup);
}

/* What p25p2_vpdu_observe_voice() made of a voice user: nothing, the slot's call (observed, or tracked by a PDU type that
 * drives no epoch), or a repeat of the slot's recent end, which describes the ended call and is tracked only. */
enum { P25P2_VPDU_VOICE_NONE = 0, P25P2_VPDU_VOICE_TRACKED = 1, P25P2_VPDU_VOICE_REPEAT = 2 };

/* The call-store observation a voice user makes on @p slot: of @p kind for @p target from @p source (its working source
 * address; a special address names no talker), with service options @p service_options (negative: none), its policy
 * target read against the slot's call @p current (NULL: none). */
static void
p25p2_vpdu_voice_observation(const p25p2_vpdu_ctx* ctx, int slot, dsd_call_kind kind, uint64_t target, uint64_t source,
                             int service_options, const dsd_call_snapshot* current, dsd_call_observation* out) {
    const uint64_t subscriber_source = p25_source_id_is_subscriber(source) ? source : 0U;
    const uint16_t svc = service_options >= 0 ? (uint16_t)service_options : 0U;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->protocol = p25p2_vpdu_voice_protocol(ctx->state);
    out->slot = (uint8_t)slot;
    out->kind = kind;
    out->ota_target_id = target;
    out->policy_target_id = p25p2_vpdu_voice_policy_target(ctx->state, slot, kind, target, current);
    out->ota_source_id = subscriber_source;
    out->source_absent = (uint8_t)(ctx->voice_source_absent != 0 && subscriber_source == 0U);
    out->service_options = svc;
    out->emergency = (uint8_t)((svc & 0x80U) != 0U);
    out->priority = (uint8_t)(svc & 0x07U);
    out->has_service_metadata = (uint8_t)(service_options >= 0);
}

/* What a MAC_SIGNAL voice user is to the call its slot has open: nothing when the slot holds no open Phase 2 call of the
 * voice user's kind and target; that call when the call store's own identity rule takes the observation a live voice
 * user would make for it (dsd_call_snapshot_contradicted_by(), the rule by which an observation begins an epoch);
 * otherwise another call by that rule (a radio on a telephone call, another talker), which only casts doubt on the
 * open call's talker. */
enum { P25P2_VPDU_SIGNAL_IGNORED = 0, P25P2_VPDU_SIGNAL_DESCRIBES = 1, P25P2_VPDU_SIGNAL_CONTRADICTS = 2 };

static int
p25p2_vpdu_signal_voice_user_verdict(const p25p2_vpdu_ctx* ctx, int slot, dsd_call_kind kind, uint64_t target,
                                     uint64_t source, int service_options) {
    dsd_call_snapshot open = {0};
    if (dsd_call_state_get(ctx->state, (uint8_t)slot, &open) <= 0 || open.phase != DSD_CALL_PHASE_ACTIVE
        || !DSD_SYNC_IS_P25P2(open.protocol) || open.kind != kind || open.ota_target_id != target) {
        return P25P2_VPDU_SIGNAL_IGNORED;
    }
    dsd_call_observation observation;
    p25p2_vpdu_voice_observation(ctx, slot, kind, target, source, service_options, &open, &observation);
    /* The store's whole rule (dsd_call_state_observe()): the call heard under another reception is another call too,
       whatever the voice user names. */
    dsd_receive_identity received;
    dsd_receive_identity_current(ctx->state, observation.protocol, slot, &received);
    if (dsd_receive_identity_changed(&open.receive_identity, &received)) {
        return P25P2_VPDU_SIGNAL_CONTRADICTS;
    }
    return dsd_call_snapshot_contradicted_by(&open, &observation) ? P25P2_VPDU_SIGNAL_CONTRADICTS
                                                                  : P25P2_VPDU_SIGNAL_DESCRIBES;
}

/* Whether a voice user of @p kind for @p target from @p source, with service options @p service_options, observes slot
 * @p slot's call at all: the slot's voice is observable, no MAC Release earlier in this PDU ended its call (a voice user
 * after it names the ended call), and, in a MAC_SIGNAL, it describes the call the slot has open. A MAC_SIGNAL is no
 * voice channel PDU (BBAD-A 2.3), so its voice user is no evidence that voice is live: it may describe the call its slot
 * has open, as a live voice user would, but never opens one. One the call store would take for another call (another
 * talker, a radio on a telephone call) only withdraws the open call's talker; one of another target or kind, or with no
 * call open, leaves the slot alone, its classification and service options included. */
static int
p25p2_vpdu_voice_user_admitted(const p25p2_vpdu_ctx* ctx, int slot, dsd_call_kind kind, uint64_t target,
                               uint64_t source, int service_options) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_voice_observable(ctx->opts, state, slot, kind, target)
        || (state->p25_p2_pdu_released_slots & (1U << (slot & 1))) != 0U) {
        return 0;
    }
    if (ctx->pdu_type != P25_MAC_PDU_SIGNAL) {
        return 1;
    }
    const int verdict = p25p2_vpdu_signal_voice_user_verdict(ctx, slot, kind, target, source, service_options);
    if (verdict == P25P2_VPDU_SIGNAL_CONTRADICTS) {
        p25_sm_withdraw_call_source(state, slot, (uint32_t)target, kind == DSD_CALL_KIND_GROUP_VOICE);
    }
    return verdict == P25P2_VPDU_SIGNAL_DESCRIBES;
}

/* A voice user observes the slot's canonical call itself; the MAC's CRC verdict (@p ctx crc_ok) is the provenance of
 * the identity it names (spec 2.19, p25_sm_note_call_identity()). @p source is the message's working source address, a
 * local address in the extended forms too. @p home is an extended form's Source SUID (NULL for the other forms): the
 * radio's home identity, recorded on the call for display and alias matching only (an L3Harris site sends Source
 * Address 0 for a roaming radio, dsd_call_state_format_home_source()), never a local radio ID (issue #800). A
 * CRC-passed group voice user that observed the call waits for the transmission's traffic to prove its group (issue
 * #903, p25p2_heard_tg_voice_user()), a supergroup when it is a regroup voice user (@p regroup 1): the message's own
 * evidence, taken before its handler updates the patch table. Tracking-only returns (IDLE, HANGTIME, a repeat of a
 * recent end) prove nothing. */
static int
p25p2_vpdu_observe_voice(const p25p2_vpdu_ctx* ctx, int slot, dsd_call_kind kind, uint64_t target, uint64_t source,
                         const dsd_call_source_home* home, int service_options, int regroup) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_voice_user_admitted(ctx, slot, kind, target, source, service_options)) {
        return P25P2_VPDU_VOICE_NONE;
    }
    if (!p25p2_vpdu_pdu_type_is_live_voice(ctx->pdu_type)) {
        // Track the slot -- the caller's liveness timer and service options,
        // and the crypto classification below -- but do not begin or continue
        // a canonical epoch. Resurrecting the ended call here is what minted
        // the phantom identity-less rows after MAC_END_PTT. Keeping the
        // tracking separate from the epoch decision matters: the two were
        // previously bundled behind one boolean, which silently let the slot
        // liveness hold lapse during hangtime.
        p25p2_vpdu_update_voice_crypto(state, slot, service_options, 0,
                                       p25p2_vpdu_is_encrypted_probe(opts, service_options));
        return P25P2_VPDU_VOICE_TRACKED;
    }
    const uint64_t subscriber_source = p25_source_id_is_subscriber(source) ? source : 0U;
    if (p25p2_vpdu_voice_repeats_recent_end(opts, state, slot, target, subscriber_source, service_options)) {
        return P25P2_VPDU_VOICE_REPEAT;
    }
    dsd_call_snapshot before = {0};
    const int had_before = kind == DSD_CALL_KIND_GROUP_VOICE && dsd_call_state_get(state, (uint8_t)slot, &before) > 0;
    dsd_call_observation observation;
    p25p2_vpdu_voice_observation(ctx, slot, kind, target, source, service_options, had_before ? &before : NULL,
                                 &observation);
    const int began = dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE);
    if (began >= 0) {
        p25p2_vpdu_note_voice_user(ctx->opts, state, slot, kind, target, source, home, ctx->crc_ok);
    }
    p25p2_vpdu_heard_voice_user(ctx, slot, kind, target, regroup, began, had_before ? &before : NULL);
    const int encrypted_probe = p25p2_vpdu_is_encrypted_probe(opts, service_options);
    if (began > 0) {
        state->generic_talker_alias[slot][0] = '\0';
        dsd_p25_sm_logf(opts, "event=canonical_epoch_begin path=p2-vpdu slot=%d kind=%d tg=%llu src=%llu svc=%d", slot,
                        (int)kind, (unsigned long long)target, (unsigned long long)subscriber_source, service_options);
    }
    p25p2_vpdu_update_voice_crypto(state, slot, service_options, began, encrypted_probe);
    if (began >= 0 && opts) {
        dsd_event_sync_slot(opts, state, (uint8_t)slot);
    }
    if (began >= 0) {
        dsd_signal_search_note_call(state, (uint8_t)slot);
    }
    return began >= 0 ? P25P2_VPDU_VOICE_TRACKED : P25P2_VPDU_VOICE_NONE;
}

/* Whether a voice user's encrypted service options start the slot's crypto classification under encryption lockout: a
 * live voice user of the slot's call. A repeat of the slot's recent end describes the ended call: no new voice, so no
 * classification (one would hold the carrier the ended call left). */
static int
p25p2_vpdu_voice_enc_fallback_due(const p25p2_vpdu_ctx* ctx, int tracked_voice, int svc) {
    const dsd_opts* opts = ctx->opts;
    return tracked_voice == P25P2_VPDU_VOICE_TRACKED && p25p2_vpdu_pdu_type_is_live_voice(ctx->pdu_type)
           && (svc & 0x40) != 0 && opts->trunk_enable == 1 && opts->trunk_is_tuned == 1
           && opts->trunk_tune_enc_calls == 0;
}

static int
p25p2_sccb_matches_current_site(const dsd_state* state, int rfssid, int siteid) {
    if (!state) {
        return 0;
    }
    if (state->p2_rfssid != 0 && rfssid != (int)state->p2_rfssid) {
        return 0;
    }
    if (state->p2_siteid != 0 && siteid != (int)state->p2_siteid) {
        return 0;
    }
    return 1;
}

/*
 * Seed the low scan-list slots with secondary control channels announced for the current site.
 *
 * Only ever raises lcn_freq_count: an operator-supplied list is positional and may be far longer
 * than the three slots this touches, so assigning the count here would discard the rest of it.
 * Such a list is left alone entirely - a deliberate 0 placeholder holding an LCN position is not
 * a free slot.
 */
static void
p25p2_seed_secondary_lcn_fallback(const dsd_opts* opts, dsd_state* state, int rfssid, int siteid, const long* freqs,
                                  int count) {
    if (!state || !freqs || count <= 0 || !p25p2_sccb_matches_current_site(state, rfssid, siteid)) {
        return;
    }
    if (dsd_state_trunk_lcn_user_list_present(opts, state)) {
        return;
    }

    for (int i = 0; i < count && i < 2; i++) {
        long f = freqs[i];
        if (f <= 0) {
            continue;
        }

        int exists = 0;
        for (int slot = 0; slot < 3; slot++) {
            if (state->trunk_lcn_freq[slot] == f) {
                exists = 1;
                break;
            }
        }
        if (exists) {
            continue;
        }

        for (int slot = 1; slot < 3; slot++) {
            if (state->trunk_lcn_freq[slot] == 0) {
                (void)dsd_state_trunk_lcn_freq_write(state, slot, f);
                dsd_state_trunk_lcn_count_raise(state, slot + 1);
                break;
            }
        }
    }
}

static uint64_t
p25_mac_get_bits(const unsigned long long int MAC[24], int len_a, int start_bit, int bit_count) {
    uint64_t value = 0;
    for (int i = 0; i < bit_count; i++) {
        int bit = start_bit + i;
        int octet = 1 + len_a + (bit / 8);
        int shift = 7 - (bit % 8);
        value = (value << 1) | ((uint64_t)(MAC[octet] >> shift) & 0x1ULL);
    }
    return value;
}

static int
p25_is_leap_year(int year) {
    if ((year % 400) == 0) {
        return 1;
    }
    if ((year % 100) == 0) {
        return 0;
    }
    return (year % 4) == 0;
}

static int
p25_utc_fields_in_range(int year, int month, int day, int hours, int minutes, int seconds) {
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) {
        return 0;
    }
    if (hours < 0 || hours > 23 || minutes < 0 || minutes > 59 || seconds < 0 || seconds > 59) {
        return 0;
    }
    return 1;
}

static int
p25_utc_day_is_valid(int year, int month, int day) {
    static const int days_in_month[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int max_day = days_in_month[month - 1];
    if (month == 2 && p25_is_leap_year(year)) {
        max_day = 29;
    }
    return day <= max_day;
}

static int64_t
p25_days_from_civil_date(int year, int month, int day) {
    int64_t y = year;
    unsigned m = (unsigned)month;
    unsigned d = (unsigned)day;
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned mp = (m > 2) ? (m - 3U) : (m + 9U);
    unsigned doy = (153U * mp + 2U) / 5U + d - 1U;
    unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static time_t
p25_utc_time_from_local_fields(int year, int month, int day, int hours, int minutes, int seconds, int offset_minutes) {
    if (!p25_utc_fields_in_range(year, month, day, hours, minutes, seconds)) {
        return (time_t)-1;
    }
    if (!p25_utc_day_is_valid(year, month, day)) {
        return (time_t)-1;
    }

    int64_t days = p25_days_from_civil_date(year, month, day);
    int64_t total = days * 86400 + (int64_t)hours * 3600 + (int64_t)minutes * 60 + seconds;
    total -= (int64_t)offset_minutes * 60;
    return (time_t)total;
}

static int
p25p2_mac_policy_flag(int svc_bits, int policy_override, int bit) {
    if (policy_override >= 0) {
        return policy_override ? 1 : 0;
    }
    if (svc_bits < 0) {
        return 0;
    }
    return (svc_bits & bit) ? 1 : 0;
}

static p25_sm_grant_provenance_e
p25p2_grant_provenance(int is_update) {
    return is_update ? P25_SM_GRANT_PROVENANCE_UPDATE : P25_SM_GRANT_PROVENANCE_ASSIGNMENT;
}

/* Emit a compact JSON line for a P25 Phase 2 MAC PDU when enabled. */
static void
p25p2_emit_mac_json_if_enabled(const dsd_state* state, int xch_type, uint8_t mfid, uint8_t opcode, int slot, int len_b,
                               int len_c, const char* summary) {
    const dsdneoRuntimeConfig* rc = dsd_neo_get_config();
    if (!rc || !rc->pdu_json_enable) {
        return;
    }

    /* xch_type: 0 FACCH, 1 SACCH; prefer LCCH label when flagged */
    const char* xch = (state && state->p2_is_lcch) ? "LCCH" : (xch_type == 1 ? "SACCH" : "FACCH");

    /* Minimal summary sanitization (drop quotes) to keep JSON valid */
    char sum[80];
    sum[0] = '\0';
    if (summary && summary[0] != '\0') {
        int j = 0;
        for (int i = 0; summary[i] != '\0' && j < (int)sizeof(sum) - 1; i++) {
            char ch = summary[i];
            if (ch == '"') {
                continue;
            }
            sum[j++] = ch;
        }
        sum[j] = '\0';
    }

    time_t ts = dsd_decode_time();
    DSD_FPRINTF(stderr,
                "{\"ts\":%ld,\"proto\":\"p25\",\"mac\":1,\"xch\":\"%s\",\"mfid\":%u,\"op\":%u,\"slot\":%d,\"slot1\":%d,"
                "\"lenB\":%d,\"lenC\":%d,\"summary\":\"%s\"}\n",
                (long)ts, xch, (unsigned)mfid, (unsigned)opcode, slot, slot + 1, len_b, len_c, sum);
}

enum {
    /* L3Harris GPS (`AA A4 11`): opcode/MCO, MFID and length octets, then the body. The legacy form adds a leading
       0x80 octet. The length counts from the MCO octet (TIA-102.BBAD-A §3.36), so both forms declare 17. */
    P25P2_HARRIS_GPS_HEADER_OCTETS = 3,
    P25P2_HARRIS_GPS_SHIFTED_HEADER_OCTETS = 4,
    P25P2_HARRIS_GPS_MESSAGE_LEN = 17,
};

static void p25p2_vpdu_handle_harris_gps_location(p25p2_vpdu_ctx* ctx, int header_octets);

enum {
    P25P2_DISPATCH_NONE = 0,
    P25P2_DISPATCH_NORMAL = 1,
    // Tuned to another carrier: a grant or update heard on the voice channel for a call elsewhere. It reaches the SM
    // only as a preemption candidate (p25_sm_event_t.preempt_only), so the site's continuous updates for other calls
    // cannot restart the held call's timers.
    P25P2_DISPATCH_PREEMPT_ONLY = 2,
};

/* Every grant the MAC dispatch makes carries the MAC's CRC verdict on its identity (spec 2.19). A grant from a MAC
 * whose CRC failed (-F) still drives the follow, as -F documents, with its identity unchecked. */
static void
p25p2_vpdu_dispatch_grant_event(dsd_opts* opts, dsd_state* state, p25_sm_event_t* ev, int dispatch, int crc_ok) {
    ev->preempt_only = dispatch == P25P2_DISPATCH_PREEMPT_ONLY;
    ev->identity_checked = crc_ok ? (uint8_t)P25_SM_IDENTITY_CHECKED_ALL : 0U;
    p25_sm_event(p25_sm_get_ctx(), opts, state, ev);
}

static void
p25p2_mac_handle_indiv(const p25p2_vpdu_ctx* ctx, int channel, int svc_bits, int target, int source,
                       p25_sm_grant_provenance_e provenance, int policy_encrypted_override, int policy_data_override,
                       int dispatch, int source_nonlocal) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    dsd_tg_policy_decision decision;
    int enc_for_policy = 0;
    int data_for_policy = 0;
    if (!opts || !state) {
        return;
    }
    if (opts->trunk_enable != 1) {
        return;
    }
    enc_for_policy = p25p2_mac_policy_flag(svc_bits, policy_encrypted_override, 0x40);
    data_for_policy = p25p2_mac_policy_flag(svc_bits, policy_data_override, 0x10);
    // Apply private-call allow-list policy before letting the trunk state machine
    // convert encrypted/unknown voice grants into
    // silent key-classification probes when encryption lockout is enabled.
    if (!data_for_policy && opts->trunk_tune_enc_calls == 0) {
        enc_for_policy = 0;
    }
    if (dsd_tg_policy_evaluate_private_call(opts, state, p25_source_id_subscriber_or_zero((uint32_t)source),
                                            (uint32_t)target, enc_for_policy, data_for_policy, &decision)
            != 0
        || !decision.tune_allowed) {
        return;
    }
    if (policy_data_override > 0) {
        p25_sm_event_t ev = p25_sm_ev_indiv_data_grant(channel, 0, target, source, svc_bits);
        ev.source_nonlocal = (uint8_t)(source_nonlocal != 0);
        p25p2_vpdu_dispatch_grant_event(opts, state, &ev, dispatch, ctx->crc_ok);
    } else {
        p25_sm_event_t ev = provenance == P25_SM_GRANT_PROVENANCE_UPDATE
                                ? p25_sm_ev_indiv_grant_update(channel, 0, target, source, svc_bits)
                                : p25_sm_ev_indiv_grant(channel, 0, target, source, svc_bits);
        ev.source_nonlocal = (uint8_t)(source_nonlocal != 0);
        p25p2_vpdu_dispatch_grant_event(opts, state, &ev, dispatch, ctx->crc_ok);
    }
}

/* With trunking off, a grant update naming @p target, a call active on this carrier: its voice channel frequency, kept
   with that target for the call's own publication (p25_conventional_grant_note(), issue #575). */
static inline void
p25_set_playback_vc_freq(const dsd_opts* opts, dsd_state* state, uint32_t target, long int freq) {
    if (!opts || !state || opts->trunk_enable != 0) {
        return;
    }

    if (DSD_SYNC_IS_P25P1(state->synctype)) {
        state->p25_vc_freq[0] = freq;
    } else {
        state->p25_vc_freq[0] = state->p25_vc_freq[1] = freq;
    }
    p25_conventional_grant_note(state, target, freq);
}

static inline void
p25_set_mfid90_active_channel_single(dsd_state* state, int channel, int group, int service_options) {
    if (!state) {
        return;
    }
    char suffix[32];
    p25_format_chan_suffix(state, (uint16_t)channel, -1, suffix, sizeof(suffix));
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)group, 0U, (uint16_t)channel, 0,
                                 (uint16_t)service_options, "MFID90 Active Ch: %04X%s SG: %d; ", channel, suffix,
                                 group);
}

static inline void
p25_set_mfid90_active_channel_update(dsd_state* state, int channel1, int group1, int channel2, int group2) {
    if (!state) {
        return;
    }

    if (channel2 != channel1 && channel2 != 0 && channel2 != 0xFFFF) {
        char suffix1[32];
        char suffix2[32];
        p25_format_chan_suffix(state, (uint16_t)channel1, -1, suffix1, sizeof(suffix1));
        p25_format_chan_suffix(state, (uint16_t)channel2, -1, suffix2, sizeof(suffix2));
        p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)group1, 0U, (uint16_t)channel1, 0,
                                     0U, "MFID90 Active Ch: %04X%s SG: %d; Ch: %04X%s SG: %d; ", channel1, suffix1,
                                     group1, channel2, suffix2, group2);
    } else {
        p25_set_mfid90_active_channel_single(state, channel1, group1, 0);
        return;
    }
}

static void p25p2_vpdu_emit_json(const p25p2_vpdu_ctx* ctx);
static void p25p2_vpdu_lcch_signal_update(p25p2_vpdu_ctx* ctx);
static int p25p2_vpdu_validate_len_and_warn(const p25p2_vpdu_ctx* ctx);
static void p25p2_vpdu_dispatch_blocks(p25p2_vpdu_ctx* ctx);
static int p25p2_vpdu_select_segment(p25p2_vpdu_ctx* ctx, int index);
static int p25p2_vpdu_vendor_has_octets(const p25p2_vpdu_ctx* ctx, int first_octet, int count);

/* -F lets a MAC_SIGNAL that failed its CRC through for its grants and voice, but its system broadcasts change no
 * system state: the WACN/SYSID/NAC seed, the control channel, the site and LRA, the IDEN tables and their trust,
 * pending announcements, control channel candidates, the scan-list fallback, the neighbour list, the system services,
 * the system time and the protection parameters. */
static int
p25p2_vpdu_system_tables_writable(const p25p2_vpdu_ctx* ctx) {
    if (ctx->crc_ok) {
        return 1;
    }
    DSD_FPRINTF(stderr, " (CRC failed; not applied)");
    return 0;
}

/* Nor does it change the network tables kept about units and groups: a patch (no member added or deleted, no KEY
 * context, no create, cancel or supergroup refresh), a radio's registration or deregistration, or a group
 * affiliation. Each message still prints, with " (CRC failed; <what> not applied)". */
static int
p25p2_vpdu_network_table_writable(const p25p2_vpdu_ctx* ctx, const char* what) {
    if (ctx->crc_ok) {
        return 1;
    }
    DSD_FPRINTF(stderr, " (CRC failed; %s not applied)", what);
    return 0;
}

/* A regroup grant or update names its supergroups (@p sg2 0 when it names one): each row stays, as on a supergroup
   voice message, and its members do not. SG 0 names none. */
static void
p25p2_vpdu_note_regroup_grant(const p25p2_vpdu_ctx* ctx, int sg1, int sg2) {
    if ((sg1 == 0 && sg2 == 0) || !p25p2_vpdu_network_table_writable(ctx, "patch")) {
        return;
    }
    p25_patch_update(ctx->state, sg1, /*is_patch*/ 1, /*active*/ 1);
    p25_sm_note_regroup_grant(p25_sm_get_ctx(), sg1);
    if (sg2 != 0 && sg2 != sg1) {
        p25_patch_update(ctx->state, sg2, /*is_patch*/ 1, /*active*/ 1);
        p25_sm_note_regroup_grant(p25_sm_get_ctx(), sg2);
    }
}

static void
p25p2_vpdu_emit_json(const p25p2_vpdu_ctx* ctx) {
    uint8_t mfid = (uint8_t)ctx->mac[2];
    uint8_t opcode = (uint8_t)ctx->mac[1];
    // The tag names the outer MAC PDU type, which is a different namespace
    // from the inner MAC message opcode also emitted here: PDU type 3 is IDLE
    // while opcode 3 is Telephone Interconnect Voice Channel User. Deriving
    // the tag from mac[1] labelled every row by the first MAC message instead,
    // so a hangtime PDU carrying a Group Voice Channel User read as "PTT".
    const char* tag = NULL;
    switch (ctx->pdu_type) {
        case P25_MAC_PDU_SIGNAL: tag = "SIGNAL"; break;
        case P25_MAC_PDU_PTT: tag = "PTT"; break;
        case P25_MAC_PDU_END_PTT: tag = "END"; break;
        case P25_MAC_PDU_IDLE: tag = "IDLE"; break;
        case P25_MAC_PDU_ACTIVE: tag = "ACTIVE"; break;
        case P25_MAC_PDU_HANGTIME: tag = "HANGTIME"; break;
        default: tag = "MAC"; break;
    }
    p25p2_emit_mac_json_if_enabled(ctx->state, ctx->type, mfid, opcode, ctx->slot, ctx->len_b, ctx->len_c, tag);
}

static void
p25p2_vpdu_lcch_signal_update(p25p2_vpdu_ctx* ctx) {
    if (ctx->state->p2_is_lcch != 1) {
        return;
    }
    if (ctx->slot != 0) {
        return;
    }
    if (ctx->type == 0 || ctx->type == 1) {
        ctx->state->dmrburstL = 30;
    }
}

static int
p25p2_vpdu_seen_unknown_len(uint8_t mfid, uint8_t opcode) {
    static struct {
        uint8_t mfid;
        uint8_t opcode;
    } seen[32];

    static int seen_count = 0;
    for (int i = 0; i < seen_count; i++) {
        if (seen[i].mfid == mfid && seen[i].opcode == opcode) {
            return 1;
        }
    }
    if (seen_count < (int)(sizeof(seen) / sizeof(seen[0]))) {
        seen[seen_count].mfid = mfid;
        seen[seen_count].opcode = opcode;
        seen_count++;
    }
    return 0;
}

static int
p25p2_vpdu_validate_len_and_warn(const p25p2_vpdu_ctx* ctx) {
    if (ctx->len_b != 0) {
        return 1;
    }
    uint8_t mfid = (uint8_t)ctx->mac[2];
    uint8_t opcode = (uint8_t)ctx->mac[1];
    if (p25p2_vpdu_seen_unknown_len(mfid, opcode)) {
        return 0;
    }
    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr,
                "\n P25p2 MAC length unknown/unsupported: MFID=%02X OPCODE=%02X (len=0, MCO=%d). Please report.\n",
                mfid, opcode, (int)(ctx->mac[1] & 0x3F));
    DSD_FPRINTF(stderr, "%s", KNRM);
    return 0;
}

static int
p25p2_vpdu_channel_is_valid(int channel) {
    return channel != 0 && channel != 0xFFFF;
}

static int
p25p2_vpdu_mfid_is_standard(uint8_t mfid) {
    return mfid == 0x00u || mfid == 0x01u;
}

static int
p25p2_vpdu_opcode_is_vendor_partition(int opcode) {
    return opcode >= 0x80 && opcode <= 0xBF;
}

static int
p25p2_vpdu_has_cc_context(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 1) {
        return 0;
    }
    if (state->trunk_cc_freq > 0 || state->p2_is_lcch == 1 || DSD_SYNC_IS_P25P1(state->synctype)) {
        p25_sm_seed_cc_from_current_tuner_if_unknown(opts, state);
    }
    return state->p25_cc_freq != 0;
}

static int
p25p2_vpdu_current_carrier_matches(const dsd_opts* opts, const dsd_state* state, long int freq) {
    if (!opts || !state || freq == 0 || (opts->trunk_is_tuned == 0)) {
        return 0;
    }
    if (state->p25_vc_freq[0] == freq || state->p25_vc_freq[1] == freq || state->trunk_vc_freq[0] == freq
        || state->trunk_vc_freq[1] == freq) {
        return 1;
    }

    const p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    return (ctx && ctx->state == P25_SM_TUNED && ctx->vc_freq_hz == freq) ? 1 : 0;
}

static int
p25p2_vpdu_can_dispatch_grant(const dsd_opts* opts, dsd_state* state, long int freq) {
    if (freq == 0 || !p25p2_vpdu_has_cc_context(opts, state)) {
        return P25P2_DISPATCH_NONE;
    }
    if (opts->trunk_is_tuned == 0 || p25p2_vpdu_current_carrier_matches(opts, state, freq)) {
        return P25P2_DISPATCH_NORMAL;
    }
    return P25P2_DISPATCH_PREEMPT_ONLY;
}

static int
p25p2_vpdu_active_target_matches(const dsd_state* state, uint64_t target) {
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
            && call.ota_target_id == target) {
            return 1;
        }
    }
    return 0;
}

/* The provenance of an L3Harris GPS MAC: the MAC CRC verdict, and the slot's ACTIVE Phase 2 call's identity only when
 * its source, target and kind all came from checked messages under this reception (spec 2.19,
 * p25_sm_checked_call_identity()): a Phase 1 call still open on the slot names no Phase 2 report's sender. Otherwise
 * the report names no one. */
static void
p25p2_vpdu_harris_report_ctx(const p25p2_vpdu_ctx* ctx, dsd_gps_report_ctx* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->protocol = DSD_SYNC_IS_P25P2(ctx->state->lastsynctype) ? ctx->state->lastsynctype : DSD_SYNC_P25P2_POS;
    out->slot = (uint8_t)(ctx->slot & 1);
    out->pos_verified = (uint8_t)(ctx->crc_ok != 0);
    p25_sm_published_identity identity;
    if (p25_sm_checked_call_identity(ctx->state, ctx->slot & 1, out->protocol, &identity)) {
        out->call_epoch = identity.epoch;
        out->source_id = identity.source;
        out->target_id = identity.target;
        out->target_group = identity.is_group;
        out->source_verified = 1U;
    }
}

/* A channel's frequency, with the usual lines. A MAC whose CRC failed (-F) still resolves it, for the follow -F
   documents and for the print, but teaches the channel map no row: a data grant's channel, and a system broadcast's
   (RFSS and network status), which names it ahead of the "CRC failed; not applied" gate. */
static long int
p25p2_vpdu_channel_freq(const p25p2_vpdu_ctx* ctx, int channel) {
    return ctx->crc_ok ? process_channel_to_freq(ctx->opts, ctx->state, channel)
                       : process_channel_to_freq_unlearned(ctx->opts, ctx->state, channel, NULL);
}

static long int
p25p2_vpdu_data_grant_freq(const p25p2_vpdu_ctx* ctx, int channel) {
    return p25p2_vpdu_channel_freq(ctx, channel);
}

/* A channel a site broadcast names beside the one it announces (CH-R of an explicit form), or looks up itself before
   announcing it (a secondary control channel, for the LCN fallback): nothing is printed while it does not resolve,
   since the broadcast repeats and the announcement says so once (issue #1136), and no row is learned from a MAC whose
   CRC failed. */
static long int
p25p2_vpdu_broadcast_freq(const p25p2_vpdu_ctx* ctx, int channel) {
    return p25_broadcast_channel_freq(ctx->opts, ctx->state, channel, ctx->crc_ok != 0);
}

/* With trunking off, a data grant naming the target of a call active on this carrier: its data channel's frequency for
   display only (p25_vc_freq[]). It is no voice call's channel, so it is not kept with the target for a voice call's
   publication (p25_conventional_grant_note()): a data grant to a radio whose ID equals an active talkgroup's would
   otherwise give that voice call the data channel. */
static void
p25p2_vpdu_update_data_playback_if_match(const dsd_opts* opts, dsd_state* state, int target, long int freq) {
    if (!opts || opts->trunk_enable != 0 || !p25p2_vpdu_active_target_matches(state, (uint64_t)(uint32_t)target)) {
        return;
    }
    if (DSD_SYNC_IS_P25P1(state->synctype)) {
        state->p25_vc_freq[0] = freq;
    } else {
        state->p25_vc_freq[0] = state->p25_vc_freq[1] = freq;
    }
}

static void
p25p2_vpdu_update_playback_if_match(const dsd_opts* opts, dsd_state* state, int group, long int freq) {
    if (!opts || opts->trunk_enable != 0) {
        return;
    }
    if (p25p2_vpdu_active_target_matches(state, (uint64_t)(uint32_t)group)) {
        p25_set_playback_vc_freq(opts, state, (uint32_t)group, freq);
    }
}

static void
p25p2_vpdu_print_svc_payload(const dsd_opts* opts, int svc) {
    if (opts->payload != 1) {
        return;
    }
    if (svc & 0x20) {
        DSD_FPRINTF(stderr, " Duplex");
    }
    if (svc & 0x10) {
        DSD_FPRINTF(stderr, " Packet");
    } else {
        DSD_FPRINTF(stderr, " Circuit");
    }
    if (svc & 0x8) {
        DSD_FPRINTF(stderr, " R");
    }
    DSD_FPRINTF(stderr, " Priority %d", svc & 0x7);
}

static void
p25p2_vpdu_print_svc_with_slot_state(const dsd_opts* opts, dsd_state* state, int slot_idx, int svc,
                                     int set_packet_bit) {
    UNUSED3(state, slot_idx, set_packet_bit);
    if (svc & 0x80) {
        DSD_FPRINTF(stderr, " Emergency");
    }
    if (svc & 0x40) {
        DSD_FPRINTF(stderr, " Encrypted");
    }
    p25p2_vpdu_print_svc_payload(opts, svc);
}

static void
p25p2_vpdu_print_svc_no_state(const dsd_opts* opts, int svc) {
    if (svc & 0x80) {
        DSD_FPRINTF(stderr, " Emergency");
    }
    if (svc & 0x40) {
        DSD_FPRINTF(stderr, " Encrypted");
    }
    p25p2_vpdu_print_svc_payload(opts, svc);
}

// Per-slot service options feed p25p2_prepare_voice_crypto(), where an
// encrypted service bit flips the slot to ENCRYPTED_PENDING and, under
// encryption lockout, closes its audio gate. Only voice-channel-user MCOs,
// which describe the decode slot's own call, may store here: a channel-grant
// announcement heard in this carrier's MAC signaling describes a call on some
// other channel or slot, and writing its bits onto the decode slot mutes a
// clear call whenever an encrypted call is announced nearby. Grant service
// options reach classification through the SM grant event's svc_bits instead.
static void
p25p2_vpdu_store_slot_svc(dsd_state* state, int slot, int svc) {
    if ((slot & 1) == 0) {
        state->dmr_so = (uint16_t)svc;
    } else {
        state->dmr_soR = (uint16_t)svc;
    }
}

static int
p25p2_vpdu_u16(const unsigned long long int* mac, int idx) {
    return (int)((mac[idx] << 8) | mac[idx + 1]);
}

static int
p25p2_vpdu_u24(const unsigned long long int* mac, int idx) {
    return (int)((mac[idx] << 16) | (mac[idx + 1] << 8) | mac[idx + 2]);
}

/* The message is a Phase 1 TSBK the TSBK decoder handed over (process_MAC_VPDU_bridged_p1()), not a Phase 2 MAC
   message: TSBK octet n sits at MAC[n], and a handler reads the Phase 1 layout. The transport says so, never the
   octets: a native MAC header or a previous message's last octet can be 0x07 as well. */
static int
p25p2_vpdu_is_bridged_p1(const p25p2_vpdu_ctx* ctx) {
    return ctx != NULL && ctx->bridged_p1 != 0;
}

/* Where a message of this PDU was heard, for its unit activity row: a bridged TSBK is Phase 1 on no slot. A row comes
   only from a message whose CRC passed (p25_ua_origin::crc_ok). */
static p25_ua_origin
p25p2_vpdu_ua_origin(const p25p2_vpdu_ctx* ctx) {
    const int bridged = p25p2_vpdu_is_bridged_p1(ctx);
    const p25_ua_origin o = {
        .opts = ctx->opts,
        .state = ctx->state,
        .phase2 = (uint8_t)!bridged,
        .slot = (uint8_t)(bridged ? 0 : (ctx->slot & 1)),
        .crc_ok = (uint8_t)(ctx->crc_ok != 0),
    };
    return o;
}

/* A source unit with the home system of its SUID (WACN and System ID the message carries). */
static p25_ua_unit
p25p2_vpdu_ua_fq_unit(uint32_t id, int wacn, int sys) {
    const p25_ua_unit u = {id, {(uint32_t)wacn, (uint16_t)sys, id, 1U}, 0U, 0U};
    return u;
}

static p25_ua_unit
p25p2_vpdu_ua_unit(uint32_t id) {
    const p25_ua_unit u = {id, {0U, 0U, 0U, 0U}, 0U, 0U};
    return u;
}

/* The Data Service Options decode after a message's fields: " [Protected Packet NSAPI 2]". */
static void
p25p2_vpdu_print_dso(int dso) {
    char text[P25_DSO_TEXT_SIZE];
    p25_dso_describe(dso, text, sizeof text);
    DSD_FPRINTF(stderr, " [%s]", text);
}

static int
p25p2_vpdu_tdma_paging_count(const unsigned long long int* mac, int len_a) {
    return (int)((mac[2 + len_a] & 0x03U) + 1U);
}

/* The source SUID of an extended voice user (WACN 20 bits, System ID 12, unit ID 24) at MAC octet @p idx: the radio's
 * home identity, printed beside its working source address, which names it on this system. */
static void
p25p2_vpdu_print_source_suid(const unsigned long long int* mac, int idx) {
    const unsigned long long int suid = (mac[idx] << 48ULL) | (mac[idx + 1] << 40ULL) | (mac[idx + 2] << 32ULL)
                                        | (mac[idx + 3] << 24ULL) | (mac[idx + 4] << 16ULL) | (mac[idx + 5] << 8ULL)
                                        | mac[idx + 6];
    DSD_FPRINTF(stderr, "SUID: %08llX-%08llu; ", suid >> 24, suid & 0xFFFFFFULL);
}

/* The Source SUID of an extended voice user at MAC octet @p idx as the talker's home identity: valid only when its unit
 * ID names a radio (not 0, not a special address). */
static void
p25p2_vpdu_source_home(const unsigned long long int* mac, int idx, dsd_call_source_home* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    const uint32_t wacn =
        (uint32_t)(((mac[idx] & 0xFFU) << 12) | ((mac[idx + 1] & 0xFFU) << 4) | ((mac[idx + 2] & 0xF0U) >> 4));
    const uint32_t sysid = (uint32_t)(((mac[idx + 2] & 0x0FU) << 8) | (mac[idx + 3] & 0xFFU));
    const uint32_t unit =
        (uint32_t)(((mac[idx + 4] & 0xFFU) << 16) | ((mac[idx + 5] & 0xFFU) << 8) | (mac[idx + 6] & 0xFFU));
    if (!p25_source_id_is_subscriber(unit)) {
        return;
    }
    out->wacn = wacn;
    out->sysid = (uint16_t)sysid;
    out->unit = unit;
    out->valid = 1U;
}

static int
p25p2_vpdu_fqid_wacn(const unsigned long long int* mac, int idx) {
    return (int)((mac[idx] << 12) | (mac[idx + 1] << 4) | ((mac[idx + 2] & 0xF0) >> 4));
}

static int
p25p2_vpdu_fqid_sysid(const unsigned long long int* mac, int idx) {
    return (int)(((mac[idx + 2] & 0x0F) << 8) | mac[idx + 3]);
}

static void
p25p2_vpdu_set_active_group_single(dsd_state* state, int channel, int group, int service_options) {
    char suffix[32];
    p25_format_chan_suffix(state, (uint16_t)channel, -1, suffix, sizeof suffix);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)group, 0U, (uint16_t)channel, 0,
                                 (uint16_t)service_options, "Active Ch: %04X%s TG: %d; ", channel, suffix, group);
}

static void
p25p2_vpdu_set_active_group_pair(dsd_state* state, int channel1, int group1, int channel2, int group2) {
    if (channel2 != channel1 && p25p2_vpdu_channel_is_valid(channel2)) {
        char suffix1[32];
        char suffix2[32];
        p25_format_chan_suffix(state, (uint16_t)channel1, -1, suffix1, sizeof suffix1);
        p25_format_chan_suffix(state, (uint16_t)channel2, -1, suffix2, sizeof suffix2);
        p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)group1, 0U, (uint16_t)channel1, 0,
                                     0U, "Active Ch: %04X%s TG: %d; Ch: %04X%s TG: %d; ", channel1, suffix1, group1,
                                     channel2, suffix2, group2);
        return;
    }
    p25p2_vpdu_set_active_group_single(state, channel1, group1, 0);
}

static void
p25p2_vpdu_set_active_group_triple(dsd_state* state, int channel1, int group1, int channel2, int group2, int channel3,
                                   int group3) {
    char suffix1[32];
    char suffix2[32];
    char suffix3[32];
    p25_format_chan_suffix(state, (uint16_t)channel1, -1, suffix1, sizeof suffix1);
    p25_format_chan_suffix(state, (uint16_t)channel2, -1, suffix2, sizeof suffix2);
    p25_format_chan_suffix(state, (uint16_t)channel3, -1, suffix3, sizeof suffix3);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)group1, 0U, (uint16_t)channel1, 0, 0U,
                                 "Active Ch: %04X%s TG: %d; Ch: %04X%s TG: %d; Ch: %04X%s TG: %d; ", channel1, suffix1,
                                 group1, channel2, suffix2, group2, channel3, suffix3, group3);
}

typedef struct {
    int channel;
    int group;
    long int freq;
    int svc_bits;
} p25p2_vpdu_group_candidate;

typedef struct {
    int stop_on_tune;
    int crc_ok; /* the MAC's CRC verdict: 0 dispatches the candidates with unchecked identities */
} p25p2_vpdu_candidate_policy;

static int
p25p2_vpdu_try_group_candidate(dsd_opts* opts, dsd_state* state, const p25p2_vpdu_group_candidate* candidate,
                               const p25p2_vpdu_candidate_policy* policy) {
    int tuned = 0;
    int was_tuned = (opts && (opts->trunk_is_tuned != 0)) ? 1 : 0;
    const p25_sm_ctx_t* sm = p25_sm_get_ctx();
    const long was_vc_freq = sm ? sm->vc_freq_hz : 0;
    p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_GROUP_VOICE, (uint32_t)candidate->group);
    const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, candidate->freq);
    if (dispatch != P25P2_DISPATCH_NONE) {
        p25_sm_event_t ev =
            p25_sm_ev_group_grant_update(candidate->channel, 0, candidate->group, /*source*/ 0, candidate->svc_bits);
        p25p2_vpdu_dispatch_grant_event(opts, state, &ev, dispatch, policy->crc_ok);
        tuned = (policy->stop_on_tune && !was_tuned && opts && (opts->trunk_is_tuned != 0)) ? 1 : 0;
        // A candidate that took the receiver to another carrier -- a preemption -- ends the update: the rest were
        // ranked below it, and judging them against the call just taken would only restart its dwell.
        if (was_tuned && opts->trunk_is_tuned != 0 && sm && sm->vc_freq_hz != was_vc_freq) {
            tuned = 1;
        }
    }
    p25p2_vpdu_update_playback_if_match(opts, state, candidate->group, candidate->freq);
    return tuned;
}

#define P25P2_VPDU_MAX_GROUP_CANDIDATES 3

/* Whether candidate @p a goes before @p b: audible before silent probe, admitted before refused, the held talkgroup,
 * then higher priority. Ties keep the update's order (the insertion sort is stable). */
static int
p25p2_vpdu_candidate_outranks(const int* probes, const p25_sm_grant_rank_t* ranks, int a, int b) {
    if (probes[a] != probes[b]) {
        return probes[a] < probes[b];
    }
    if (ranks[a].tune_allowed != ranks[b].tune_allowed) {
        return ranks[a].tune_allowed > ranks[b].tune_allowed;
    }
    if (ranks[a].hold_match != ranks[b].hold_match) {
        return ranks[a].hold_match > ranks[b].hold_match;
    }
    return ranks[a].priority > ranks[b].priority;
}

static int
p25p2_vpdu_try_group_candidates(dsd_opts* opts, dsd_state* state, const p25p2_vpdu_group_candidate* candidates,
                                int candidate_count, const p25p2_vpdu_candidate_policy* policy) {
    if (!candidates || candidate_count <= 0 || !policy) {
        return 0;
    }

    // Silent probes are policy-admissible under encrypted-call lockout. Try
    // every audible candidate first so a probe cannot claim another carrier
    // and make a later clear grant in the same update undispatchable. Within
    // each class the held talkgroup goes first, then the highest priority, then
    // the order the update lists them: the first candidate dispatched can take
    // the receiver, and with it the dwell and cooldown a higher-priority one
    // listed later would have to wait out.
    int order[P25P2_VPDU_MAX_GROUP_CANDIDATES];
    p25_sm_grant_rank_t ranks[P25P2_VPDU_MAX_GROUP_CANDIDATES];
    int probes[P25P2_VPDU_MAX_GROUP_CANDIDATES];
    const int count =
        candidate_count < P25P2_VPDU_MAX_GROUP_CANDIDATES ? candidate_count : P25P2_VPDU_MAX_GROUP_CANDIDATES;
    for (int j = 0; j < count; j++) {
        p25_sm_event_t ev = p25_sm_ev_group_grant_update(candidates[j].channel, 0, candidates[j].group, /*source*/ 0,
                                                         candidates[j].svc_bits);
        if (!p25_sm_grant_candidate_rank(opts, state, &ev, &ranks[j])) {
            DSD_MEMSET(&ranks[j], 0, sizeof(ranks[j]));
        }
        probes[j] = p25_sm_grant_is_silent_probe(opts, state, candidates[j].group, candidates[j].svc_bits);
        order[j] = j;
    }
    for (int i = 1; i < count; i++) {
        const int cur = order[i];
        int k = i - 1;
        while (k >= 0 && p25p2_vpdu_candidate_outranks(probes, ranks, cur, order[k])) {
            order[k + 1] = order[k];
            k--;
        }
        order[k + 1] = cur;
    }
    for (int i = 0; i < count; i++) {
        if (p25p2_vpdu_try_group_candidate(opts, state, &candidates[order[i]], policy)) {
            return 1;
        }
    }
    return 0;
}

static void
p25p2_vpdu_gate_slot_audio(dsd_state* state, int slot) {
    state->p25_p2_audio_allowed[slot] = 0;
}

static double
p25p2_vpdu_cfg_mac_hold_s(double fallback) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg && cfg->p25_mac_hold_is_set) {
        return cfg->p25_mac_hold_s;
    }
    return fallback;
}

static double
p25p2_vpdu_cfg_voice_hold_s(double fallback) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg && cfg->p25_voice_hold_is_set) {
        return cfg->p25_voice_hold_s;
    }
    return fallback;
}

static double
p25p2_vpdu_cfg_vc_grace_s(double fallback) {
    const dsdneoRuntimeConfig* cfg = dsd_neo_get_config();
    if (cfg && cfg->p25_vc_grace_is_set) {
        return cfg->p25_vc_grace_s;
    }
    return fallback;
}

static double
p25p2_vpdu_elapsed_s(double mono_stamp, time_t wall_stamp, double nowm, double noww) {
    if (mono_stamp > 0.0) {
        return nowm - mono_stamp;
    }
    if (wall_stamp != 0) {
        return noww - (double)wall_stamp;
    }
    return 1e9;
}

static int
p25p2_vpdu_recent_voice_active(const dsd_state* state, double voice_hold_s) {
    double nowm = dsd_decode_now_mono_s();
    double noww = (double)dsd_decode_time();
    double dt = p25p2_vpdu_elapsed_s(state->last_vc_sync_time_m, state->last_vc_sync_time, nowm, noww);
    return dt <= voice_hold_s;
}

static int
p25p2_vpdu_other_slot_audio_with_history(const dsd_state* state, int slot, double mac_hold_s, double voice_hold_s) {
    int other_slot = slot ^ 1;
    double nowm = dsd_decode_now_mono_s();
    double noww = (double)dsd_decode_time();
    double dt_mac = p25p2_vpdu_elapsed_s(state->p25_p2_last_mac_active_m[other_slot],
                                         state->p25_p2_last_mac_active[other_slot], nowm, noww);
    int recent_voice = p25p2_vpdu_recent_voice_active(state, voice_hold_s);
    int recent_mac = (state->p25_p2_last_mac_active[other_slot] != 0 && dt_mac <= mac_hold_s) ? 1 : 0;
    return state->p25_p2_audio_allowed[other_slot] || recent_mac || recent_voice;
}

/* A Deny or Queued Response answers some unit's request (TIA-102.AABC-D §6.2.5 / §6.2.14: its Target Address is the
   unit that asked, never the talkgroup a grant names), and no field ties it to the assignment being followed. It is
   counted and shown, never acted on: the carrier stays, and the acquisition watchdog ends an assignment that never
   carries voice. A response whose MAC CRC failed (kept under -F) is not counted. */
static void
p25p2_vpdu_count_response(const p25p2_vpdu_ctx* ctx, int is_deny) {
    dsd_state* state = ctx->state;
    if (!ctx->opts || !ctx->crc_ok) {
        return;
    }
    if (is_deny) {
        state->p25_sm_deny_count++;
    } else {
        state->p25_sm_queued_count++;
    }
}

static int
p25p2_vpdu_force_release_after_grace(dsd_opts* opts, dsd_state* state, int slot) {
    double vc_grace = p25p2_vpdu_cfg_vc_grace_s(0.75);
    double nowm = dsd_decode_now_mono_s();
    double dt_since_tune = (state->p25_last_vc_tune_time_m > 0.0) ? (nowm - state->p25_last_vc_tune_time_m) : 1e9;
    if (dt_since_tune < vc_grace) {
        return 0;
    }
    state->p25_sm_force_release = 1;
    p25_sm_release_for_slot(p25_sm_get_ctx(), opts, state, "mac-release", slot);
    return 1;
}

static void
p25p2_vpdu_handle_group_voice_enc_fallback(dsd_opts* opts, dsd_state* state, int slot, int talkgroup) {
    if (p25_patch_tg_key_is_clear(state, talkgroup) || p25_patch_sg_key_is_clear(state, talkgroup)) {
        const int slot_idx = slot & 1;
        if (state->p25_crypto_state[slot_idx] != DSD_P25_CRYPTO_CLEAR) {
            p25_crypto_begin_voice_call(state, DSD_P25_CRYPTO_PHASE2, slot_idx, 0x40, 1);
        }
        return;
    }
    p25_sm_emit_crypto_pending(opts, state, slot & 1);
}

static long int
p25p2_vpdu_block07_print_entry(const dsd_opts* opts, dsd_state* state, int svc, int channel_t, int channel_r, int group,
                               int slot_idx) {
    long int freq_t = 0;
    DSD_FPRINTF(stderr, "\n  SVC [%02X] CHAN-T [%04X] CHAN-R [%04X] Group [%d][%04X]", svc, channel_t, channel_r, group,
                group);
    p25p2_vpdu_print_svc_with_slot_state(opts, state, slot_idx, svc, /*set_packet_bit*/ 0);
    freq_t = process_channel_to_freq(opts, state, channel_t);
    if (p25p2_vpdu_channel_is_valid(channel_r)) {
        (void)process_channel_to_freq(opts, state, channel_r);
    }
    return freq_t;
}

typedef struct {
    int svc;
    int reserved;
    int channelt;
    int channelr;
    int group;
    int source;
    int set_packet_bit;
    p25_sm_grant_provenance_e provenance;
    const char* label;
} p25p2_group_explicit_grant;

static void
p25p2_vpdu_handle_group_explicit_grant(const p25p2_vpdu_ctx* ctx, const p25p2_group_explicit_grant* grant) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    const int slot_idx = ctx->slot & 1;
    long int freq_t = 0;

    DSD_FPRINTF(stderr, "\n");
    p25p2_vpdu_print_svc_with_slot_state(opts, state, slot_idx, grant->svc, grant->set_packet_bit);
    DSD_FPRINTF(stderr, " %s", grant->label);
    DSD_FPRINTF(stderr, "\n  SVC [%02X]", grant->svc);
    if (grant->reserved >= 0) {
        DSD_FPRINTF(stderr, " RES [%02X]", grant->reserved);
    }
    DSD_FPRINTF(stderr, " CHAN-T [%04X] CHAN-R [%04X] Group [%d][%04X]", grant->channelt, grant->channelr, grant->group,
                grant->group);
    if (grant->source > 0) {
        DSD_FPRINTF(stderr, " Source [%d]", grant->source);
    }

    freq_t = process_channel_to_freq(opts, state, grant->channelt);
    if (p25p2_vpdu_channel_is_valid(grant->channelr)) {
        (void)process_channel_to_freq(opts, state, grant->channelr);
    }
    p25p2_vpdu_set_active_group_single(state, grant->channelt, grant->group, grant->svc);
    p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_GROUP_VOICE, (uint32_t)grant->group);

    const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, freq_t);
    if (dispatch != P25P2_DISPATCH_NONE) {
        p25_sm_event_t ev =
            grant->provenance == P25_SM_GRANT_PROVENANCE_UPDATE
                ? p25_sm_ev_group_grant_update(grant->channelt, 0, grant->group, grant->source, grant->svc)
                : p25_sm_ev_group_grant(grant->channelt, 0, grant->group, grant->source, grant->svc);
        p25p2_vpdu_dispatch_grant_event(opts, state, &ev, dispatch, ctx->crc_ok);
    }
    p25p2_vpdu_update_playback_if_match(opts, state, grant->group, freq_t);
}

static void
p25p2_vpdu_block07_try_candidates(const p25p2_vpdu_ctx* ctx, const p25p2_vpdu_group_candidate candidates[2]) {
    int loop = (candidates[0].channel == candidates[1].channel) ? 1 : 2;
    const p25p2_vpdu_candidate_policy policy = {.stop_on_tune = 0, .crc_ok = ctx->crc_ok};
    (void)p25p2_vpdu_try_group_candidates(ctx->opts, ctx->state, candidates, loop, &policy);
}

static void
p25p2_vpdu_block08_print_entry(const dsd_opts* opts, dsd_state* state, int index, int channel, int group, int svc,
                               long int* out_freq) {
    DSD_FPRINTF(stderr, "\n  Channel %d [%04X] Group %d [%d][%04X]", index, channel, index, group, group);
    p25p2_vpdu_print_svc_no_state(opts, svc);
    *out_freq = process_channel_to_freq(opts, state, channel);
}

static void
p25p2_vpdu_block08_try_candidates(const p25p2_vpdu_ctx* ctx, const int* channels, const int* groups,
                                  const long int* freqs, const int* svcs) {
    p25p2_vpdu_group_candidate candidates[3];
    for (int j = 0; j < 3; j++) {
        candidates[j] = (p25p2_vpdu_group_candidate){channels[j], groups[j], freqs[j], svcs[j]};
    }
    const p25p2_vpdu_candidate_policy policy = {.stop_on_tune = 1, .crc_ok = ctx->crc_ok};
    (void)p25p2_vpdu_try_group_candidates(ctx->opts, ctx->state, candidates, 3, &policy);
}

//MAC PDU 3-bit Opcodes BBAC (8.4.1) p 123:
//0 - reserved //1 - Mac PTT //2 - Mac End PTT //3 - Mac Idle //4 - Mac Active
//5 - reserved //6 - Mac Hangtime //7 - reserved //Mac PTT BBAC p80

//TODO: Check for Non standard MFIDs first MAC[1], then set len on the MAC[2] if
//the result from the len table is 0 (had to manually enter a few observed values from Harris)
static void
p25p2_vpdu_iter_block_01(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xA3 && MAC[2 + len_a] == 0x90) {
        int mfid = MAC[2 + len_a];
        UNUSED(mfid);
        int svc = MAC[4 + len_a];
        int channel = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
        int sgroup = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int src = (MAC[9 + len_a] << 16) | (MAC[10 + len_a] << 8) | MAC[11 + len_a];
        int slot_idx = slot & 1;
        long int freq = 0;
        DSD_FPRINTF(stderr, "\n MFID90 Group Regroup Channel Grant - Implicit");
        p25p2_vpdu_print_svc_with_slot_state(opts, state, slot_idx, svc, /*set_packet_bit*/ 1);
        DSD_FPRINTF(stderr, "\n  SVC [%02X] CHAN [%04X] Group [%d][%04X] Source [%d]", svc, channel, sgroup, sgroup,
                    src);
        freq = process_channel_to_freq(opts, state, channel);

        //add active channel to string for ncurses display
        p25_set_mfid90_active_channel_single(state, channel, sgroup, svc);

        p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_GROUP_VOICE, (uint32_t)sgroup);

        const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, freq);
        if (dispatch != P25P2_DISPATCH_NONE) {
            p25_sm_event_t ev = p25_sm_ev_group_grant(channel, 0, sgroup, src, svc);
            p25p2_vpdu_dispatch_grant_event(opts, state, &ev, dispatch, ctx->crc_ok);
        }
        // If playing back files, and we still want to see what freqs are in use in the ncurses terminal
        //might only want to do these on a grant update, and not a grant by itself?
        // Only for the group of a call active on this carrier, like every other trunking-off writer: a conventional
        // call takes p25_vc_freq as its own frequency (issue #575).
        p25p2_vpdu_update_playback_if_match(opts, state, sgroup, freq);
        p25p2_vpdu_note_regroup_grant(ctx, sgroup, 0);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_02(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xA4 && MAC[2 + len_a] == 0x90) {
        int mfid = MAC[2 + len_a];
        int svc = MAC[4 + len_a];
        int channel = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
        int channelr = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int sgroup = (MAC[9 + len_a] << 8) | MAC[10 + len_a];
        int src = (MAC[11 + len_a] << 16) | (MAC[12 + len_a] << 8) | MAC[13 + len_a];
        int slot_idx = slot & 1;
        long int freq = 0;
        UNUSED(mfid);
        DSD_FPRINTF(stderr, "\n MFID90 Group Regroup Channel Grant - Explicit");
        p25p2_vpdu_print_svc_with_slot_state(opts, state, slot_idx, svc, /*set_packet_bit*/ 1);
        DSD_FPRINTF(stderr, "\n  SVC [%02X] CHAN-T [%04X] CHAN-R [%04X] Group [%d][%04X] Source [%d]", svc, channel,
                    channelr, sgroup, sgroup, src);
        freq = process_channel_to_freq(opts, state, channel);
        if (p25p2_vpdu_channel_is_valid(channelr)) {
            (void)process_channel_to_freq(opts, state, channelr);
        }

        //add active channel to string for ncurses display
        p25_set_mfid90_active_channel_single(state, channel, sgroup, svc);

        p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_GROUP_VOICE, (uint32_t)sgroup);

        const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, freq);
        if (dispatch != P25P2_DISPATCH_NONE) {
            p25_sm_event_t ev = p25_sm_ev_group_grant(channel, 0, sgroup, src, svc);
            p25p2_vpdu_dispatch_grant_event(opts, state, &ev, dispatch, ctx->crc_ok);
        }
        // If playing back files, and we still want to see what freqs are in use in the ncurses terminal
        //might only want to do these on a grant update, and not a grant by itself?
        // Only for the group of a call active on this carrier, as for the implicit grant (issue #575).
        p25p2_vpdu_update_playback_if_match(opts, state, sgroup, freq);
        p25p2_vpdu_note_regroup_grant(ctx, sgroup, 0);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_03(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xA5 && MAC[2 + len_a] == 0x90) {
        int channel1 = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int group1 = (MAC[6 + len_a] << 8) | MAC[7 + len_a];
        int channel2 = (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        int group2 = (MAC[10 + len_a] << 8) | MAC[11 + len_a];
        long int freq1 = 0;
        long int freq2 = 0;

        DSD_FPRINTF(stderr, "\n MFID90 Group Regroup Channel Grant Update");
        DSD_FPRINTF(stderr, "\n  Channel 1 [%04X] Group 1 [%d][%04X]", channel1, group1, group1);
        freq1 = process_channel_to_freq(opts, state, channel1);
        const int names_second = channel2 != channel1 && p25p2_vpdu_channel_is_valid(channel2);
        if (names_second) {
            DSD_FPRINTF(stderr, "\n  Channel 2 [%04X] Group 2 [%d][%04X]", channel2, group2, group2);
            freq2 = process_channel_to_freq(opts, state, channel2);
        }

        p25_set_mfid90_active_channel_update(state, channel1, group1, channel2, group2);

        if (opts->trunk_tune_group_calls == 0) {
            ctx->skip_rest = 1;
        } else {
            const int loop = (channel1 == channel2) ? 1 : 2;
            const p25p2_vpdu_group_candidate candidates[2] = {{channel1, group1, freq1, P25_SM_SVC_UNKNOWN},
                                                              {channel2, group2, freq2, P25_SM_SVC_UNKNOWN}};
            const p25p2_vpdu_candidate_policy policy = {.stop_on_tune = 1, .crc_ok = ctx->crc_ok};
            (void)p25p2_vpdu_try_group_candidates(opts, state, candidates, loop, &policy);
        }
        // Group 2 is named only with a second channel of its own, as printed above.
        p25p2_vpdu_note_regroup_grant(ctx, group1, names_second ? group2 : 0);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_04(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x40) {
        int svc = MAC[2 + len_a];
        int channel = (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        int group = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
        int src = (MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        int slot_idx = slot & 1;
        long int freq = 0;

        DSD_FPRINTF(stderr, "\n");
        p25p2_vpdu_print_svc_with_slot_state(opts, state, slot_idx, svc, /*set_packet_bit*/ 1);
        DSD_FPRINTF(stderr, " Group Voice Channel Grant");
        DSD_FPRINTF(stderr, "\n  SVC [%02X] CHAN [%04X] Group [%d] Source [%d]", svc, channel, group, src);
        freq = process_channel_to_freq(opts, state, channel);
        p25p2_vpdu_set_active_group_single(state, channel, group, svc);
        p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_GROUP_VOICE, (uint32_t)group);

        const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, freq);
        if (dispatch != P25P2_DISPATCH_NONE) {
            p25_sm_event_t ev = p25_sm_ev_group_grant(channel, 0, group, src, svc);
            p25p2_vpdu_dispatch_grant_event(opts, state, &ev, dispatch, ctx->crc_ok);
        }
        p25p2_vpdu_update_playback_if_match(opts, state, group, freq);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_05(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x48 || MAC[1 + len_a] == 0x49 || MAC[1 + len_a] == 0xC8 || MAC[1 + len_a] == 0xC9) {
        int k = p25p2_vpdu_is_bridged_p1(ctx) ? 0 : 1;
        int svc = MAC[2 + len_a + k];
        int channel = (MAC[3 + len_a + k] << 8) | MAC[4 + len_a + k];
        int timer = (MAC[5 + len_a + k] << 8) | MAC[6 + len_a + k];
        uint32_t target = (uint32_t)((MAC[7 + len_a + k] << 16) | (MAC[8 + len_a + k] << 8) | MAC[9 + len_a + k]);
        int slot_idx = slot & 1;
        long int freq = 0;

        if (MAC[1 + len_a] & 0x80) {
            timer = (MAC[8 + len_a] << 8) | MAC[9 + len_a];
            target = (uint32_t)((MAC[10 + len_a] << 16) | (MAC[11 + len_a] << 8) | MAC[12 + len_a]);
        }

        DSD_FPRINTF(stderr, "\n");
        p25p2_vpdu_print_svc_with_slot_state(opts, state, slot_idx, svc, /*set_packet_bit*/ 1);
        DSD_FPRINTF(stderr, " Telephone Interconnect Voice Channel Grant");
        if (MAC[1 + len_a] & 0x01) {
            DSD_FPRINTF(stderr, " Update");
        }
        DSD_FPRINTF(stderr, (MAC[1 + len_a] & 0x80) ? " Explicit" : " Implicit");
        DSD_FPRINTF(stderr, "\n  CHAN: %04X; Timer: %f Seconds; Target: %d;", channel, (float)timer * 0.1f, target);
        freq = process_channel_to_freq(opts, state, channel);

        if (p25p2_vpdu_channel_is_valid(channel)) {
            char suffix[32];
            p25_format_chan_suffix(state, (uint16_t)channel, -1, suffix, sizeof suffix);
            p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, target, 0U, (uint16_t)channel, freq,
                                         (uint16_t)svc, "Active Tele Ch: %04X%s TGT: %u; ", channel, suffix, target);
        }

        p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_PRIVATE_VOICE, target);
        const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, freq);
        if (dispatch != P25P2_DISPATCH_NONE) {
            p25p2_mac_handle_indiv(ctx, channel, svc, (int)target, /*src*/ 0,
                                   p25p2_grant_provenance((MAC[1 + len_a] & 0x01) != 0),
                                   /*policy_encrypted*/ -1, /*policy_data*/ -1, dispatch, 0);
        }
        if (opts->trunk_enable == 0 && p25p2_vpdu_active_target_matches(state, target)) {
            p25_set_playback_vc_freq(opts, state, (uint32_t)target, freq);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_handle_unit_to_unit_grant_abbreviated(p25p2_vpdu_ctx* ctx, int opcode) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    const unsigned long long int* MAC = ctx->mac;
    int len_a = ctx->len_a;
    int channel = (MAC[2 + len_a] << 8) | MAC[3 + len_a];
    int target = (MAC[4 + len_a] << 16) | (MAC[5 + len_a] << 8) | MAC[6 + len_a];
    int source = (MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a];
    long int freq = 0;

    DSD_FPRINTF(stderr, "\n Unit to Unit Channel Grant");
    if (opcode == 0x46) {
        DSD_FPRINTF(stderr, " Update");
    }
    DSD_FPRINTF(stderr, "\n  CHAN: %04X; SRC: %d; TGT: %d; ", channel, source, target);
    freq = process_channel_to_freq(opts, state, channel);

    char suffix[32];
    p25_format_chan_suffix(state, (uint16_t)channel, -1, suffix, sizeof suffix);
    char src_text[24];
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, (uint64_t)target,
                                 p25_source_id_subscriber_or_zero((uint32_t)source), (uint16_t)channel, freq, 0U,
                                 "Active Ch: %04X%s TGT: %d%s; ", channel, suffix, target,
                                 p25p2_vpdu_source_fragment(src_text, sizeof src_text, source));

    if (opts->trunk_tune_private_calls == 0) {
        ctx->skip_rest = 1;
        return;
    }

    p25p2_vpdu_print_source_label(state, (uint32_t)source);
    if (source != target) {
        p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_PRIVATE_VOICE, (uint32_t)target);
    }

    const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, freq);
    if (dispatch != P25P2_DISPATCH_NONE) {
        int policy_encrypted = (opts->trunk_tune_enc_calls == 0) ? 1 : 0;
        p25p2_mac_handle_indiv(ctx, channel, P25_SM_SVC_UNKNOWN, target, source,
                               opcode == 0x46 ? P25_SM_GRANT_PROVENANCE_UPDATE : P25_SM_GRANT_PROVENANCE_ASSIGNMENT,
                               policy_encrypted, /*policy_data*/ 0, dispatch, 0);
    }
    p25p2_vpdu_update_playback_if_match(opts, state, target, freq);
}

static void
p25p2_vpdu_handle_unit_to_unit_grant_extended(p25p2_vpdu_ctx* ctx, int opcode) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    const unsigned long long int* MAC = ctx->mac;
    int len_a = ctx->len_a;
    int channelt = (MAC[2 + len_a] << 8) | MAC[3 + len_a];
    int channelr = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 6 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 6 + len_a);
    int source = p25p2_vpdu_u24(MAC, 10 + len_a);
    int target = p25p2_vpdu_u24(MAC, 13 + len_a);
    long int freq = 0;

    DSD_FPRINTF(stderr, "\n Unit to Unit Channel Grant %s Extended", opcode == 0xC6 ? "Update" : "Service");
    DSD_FPRINTF(stderr, "\n  CHAN-T: %04X; CHAN-R: %04X; SRC: %05X:%03X.%d; TGT: %d; ", channelt, channelr, source_wacn,
                source_sys, source, target);
    freq = process_channel_to_freq(opts, state, channelt);
    if (p25p2_vpdu_channel_is_valid(channelr)) {
        (void)process_channel_to_freq(opts, state, channelr);
    }

    char suffix[32];
    p25_format_chan_suffix(state, (uint16_t)channelt, -1, suffix, sizeof suffix);
    char src_text[24];
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, (uint64_t)target,
                                 p25_source_id_subscriber_or_zero((uint32_t)source), (uint16_t)channelt, freq, 0U,
                                 "Active Ch: %04X%s TGT: %d%s; ", channelt, suffix, target,
                                 p25p2_vpdu_source_fragment(src_text, sizeof src_text, source));

    if (opts->trunk_tune_private_calls == 0) {
        ctx->skip_rest = 1;
        return;
    }

    p25p2_vpdu_print_source_label(state, (uint32_t)source);
    if (source != target) {
        p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_PRIVATE_VOICE, (uint32_t)target);
    }

    const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, freq);
    if (dispatch != P25P2_DISPATCH_NONE) {
        int policy_encrypted = (opts->trunk_tune_enc_calls == 0) ? 1 : 0;
        p25p2_mac_handle_indiv(ctx, channelt, P25_SM_SVC_UNKNOWN, target, source,
                               opcode == 0xC6 ? P25_SM_GRANT_PROVENANCE_UPDATE : P25_SM_GRANT_PROVENANCE_ASSIGNMENT,
                               policy_encrypted, /*policy_data*/ 0, dispatch,
                               // The VCH form names the source by its home SUID alone (TIA-102.BBAD-A Fig 33, 44).
                               !p25_sm_suid_home_is_local(state, (uint32_t)source_wacn, (uint32_t)source_sys));
    }
    p25p2_vpdu_update_playback_if_match(opts, state, target, freq);
}

static void
p25p2_vpdu_iter_block_06(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    int len_a = ctx->len_a;
    int len_b = ctx->len_b;
    int i = ctx->iter_idx;
    int opcode = (int)MAC[1 + len_a];

    switch (opcode) {
        case 0x44:
        case 0x46: p25p2_vpdu_handle_unit_to_unit_grant_abbreviated(ctx, opcode); break;
        case 0xC4:
        case 0xC6: p25p2_vpdu_handle_unit_to_unit_grant_extended(ctx, opcode); break;
        default: break;
    }

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_07(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x25) {
        int svc1 = MAC[2 + len_a];
        int channelt1 = (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        int channelr1 = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
        int group1 = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int svc2 = MAC[9 + len_a];
        int channelt2 = (MAC[10 + len_a] << 8) | MAC[11 + len_a];
        int channelr2 = (MAC[12 + len_a] << 8) | MAC[13 + len_a];
        int group2 = (MAC[14 + len_a] << 8) | MAC[15 + len_a];
        long int freq1t = 0;
        long int freq1r = 0;
        long int freq2t = 0;
        UNUSED(freq1r);

        DSD_FPRINTF(stderr, "\n Group Voice Channel Grant Update Multiple - Explicit");
        freq1t = p25p2_vpdu_block07_print_entry(opts, state, svc1, channelt1, channelr1, group1, /*slot_idx*/ 0);
        freq2t = p25p2_vpdu_block07_print_entry(opts, state, svc2, channelt2, channelr2, group2, /*slot_idx*/ 1);

        {
            char suffix1[32];
            char suffix2[32];
            p25_format_chan_suffix(state, (uint16_t)channelt1, -1, suffix1, sizeof suffix1);
            p25_format_chan_suffix(state, (uint16_t)channelt2, -1, suffix2, sizeof suffix2);
            p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)group1, 0U,
                                         (uint16_t)channelt1, freq1t, (uint16_t)svc1,
                                         "Active Ch: %04X%s TG: %d; Ch: %04X%s TG: %d; ", channelt1, suffix1, group1,
                                         channelt2, suffix2, group2);
        }

        if (opts->trunk_tune_group_calls == 0) {
            ctx->skip_rest = 1;
            goto BLOCK_END;
        }
        p25p2_vpdu_group_candidate candidates[2] = {{channelt1, group1, freq1t, svc1},
                                                    {channelt2, group2, freq2t, svc2}};
        p25p2_vpdu_block07_try_candidates(ctx, candidates);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_08(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x05) {
        int so1 = MAC[2 + len_a];
        int channel1 = (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        int group1 = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
        int so2 = MAC[7 + len_a];
        int channel2 = (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        int group2 = (MAC[10 + len_a] << 8) | MAC[11 + len_a];
        int so3 = MAC[12 + len_a];
        int channel3 = (MAC[13 + len_a] << 8) | MAC[14 + len_a];
        int group3 = (MAC[15 + len_a] << 8) | MAC[16 + len_a];
        long int freq1 = 0;
        long int freq2 = 0;
        long int freq3 = 0;

        DSD_FPRINTF(stderr, "\n Group Voice Channel Grant Update Multiple - Implicit");
        p25p2_vpdu_block08_print_entry(opts, state, 1, channel1, group1, so1, &freq1);

        if (channel2 != channel1 && p25p2_vpdu_channel_is_valid(channel2)) {
            p25p2_vpdu_block08_print_entry(opts, state, 2, channel2, group2, so2, &freq2);
        }
        if (channel3 != channel2 && p25p2_vpdu_channel_is_valid(channel3)) {
            p25p2_vpdu_block08_print_entry(opts, state, 3, channel3, group3, so3, &freq3);
        }

        p25p2_vpdu_set_active_group_triple(state, channel1, group1, channel2, group2, channel3, group3);
        if (opts->trunk_tune_group_calls == 0) {
            ctx->skip_rest = 1;
            goto BLOCK_END;
        }
        const int channels[3] = {channel1, channel2, channel3};
        const int groups[3] = {group1, group2, group3};
        const long int freqs[3] = {freq1, freq2, freq3};
        const int svcs[3] = {so1, so2, so3};
        p25p2_vpdu_block08_try_candidates(ctx, channels, groups, freqs, svcs);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_09(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x42) {
        int channel1 = (MAC[2 + len_a] << 8) | MAC[3 + len_a];
        int group1 = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int channel2 = (MAC[6 + len_a] << 8) | MAC[7 + len_a];
        int group2 = (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        long int freq1 = 0;
        long int freq2 = 0;

        DSD_FPRINTF(stderr, "\n Group Voice Channel Grant Update - Implicit");
        DSD_FPRINTF(stderr, "\n  Channel 1 [%04X] Group 1 [%d][%04X]", channel1, group1, group1);
        freq1 = process_channel_to_freq(opts, state, channel1);
        if (channel2 != channel1 && p25p2_vpdu_channel_is_valid(channel2)) {
            DSD_FPRINTF(stderr, "\n  Channel 2 [%04X] Group 2 [%d][%04X]", channel2, group2, group2);
            freq2 = process_channel_to_freq(opts, state, channel2);
        }

        p25p2_vpdu_set_active_group_pair(state, channel1, group1, channel2, group2);
        if (opts->trunk_tune_group_calls == 0) {
            ctx->skip_rest = 1;
            goto BLOCK_END;
        }

        const int loop = (channel1 == channel2) ? 1 : 2;
        const p25p2_vpdu_group_candidate candidates[2] = {{channel1, group1, freq1, P25_SM_SVC_UNKNOWN},
                                                          {channel2, group2, freq2, P25_SM_SVC_UNKNOWN}};
        const p25p2_vpdu_candidate_policy policy = {.stop_on_tune = 1, .crc_ok = ctx->crc_ok};
        (void)p25p2_vpdu_try_group_candidates(opts, state, candidates, loop, &policy);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_10(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int i = ctx->iter_idx;
    UNUSED3(type, mac_res, len_c);

    if (MAC[1 + len_a] == 0x43) {
        int svc = MAC[2 + len_a];
        int reserved = MAC[3 + len_a];
        int channelt = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int channelr = (MAC[6 + len_a] << 8) | MAC[7 + len_a];
        int group = (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        const p25p2_group_explicit_grant grant = {
            .svc = svc,
            .reserved = reserved,
            .channelt = channelt,
            .channelr = channelr,
            .group = group,
            .source = 0,
            .set_packet_bit = 0,
            .provenance = P25_SM_GRANT_PROVENANCE_UPDATE,
            .label = "Group Voice Channel Grant Update - Explicit",
        };
        p25p2_vpdu_handle_group_explicit_grant(ctx, &grant);
    }

    if (MAC[1 + len_a] == 0xC0) {
        int svc = MAC[2 + len_a];
        int channelt = (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        int channelr = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
        int group = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int source = (MAC[9 + len_a] << 16) | (MAC[10 + len_a] << 8) | MAC[11 + len_a];
        const p25p2_group_explicit_grant grant = {
            .svc = svc,
            .reserved = -1,
            .channelt = channelt,
            .channelr = channelr,
            .group = group,
            .source = source,
            .set_packet_bit = 1,
            .provenance = P25_SM_GRANT_PROVENANCE_ASSIGNMENT,
            .label = "Group Voice Channel Grant - Explicit",
        };
        p25p2_vpdu_handle_group_explicit_grant(ctx, &grant);
    }

    if (MAC[1 + len_a] == 0xC3) {
        int svc = MAC[2 + len_a];
        int channelt = (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        int channelr = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
        int group = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        const p25p2_group_explicit_grant grant = {
            .svc = svc,
            .reserved = -1,
            .channelt = channelt,
            .channelr = channelr,
            .group = group,
            .source = 0,
            .set_packet_bit = 0,
            .provenance = P25_SM_GRANT_PROVENANCE_UPDATE,
            .label = "Group Voice Channel Grant Update - Explicit",
        };
        p25p2_vpdu_handle_group_explicit_grant(ctx, &grant);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_11(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x11) {
        int count = p25p2_vpdu_tdma_paging_count(MAC, len_a);
        DSD_FPRINTF(stderr, "\n TDMA Indirect Group Paging");
        DSD_FPRINTF(stderr, "\n  Count [%d]", count);
        for (int page = 0; page < count && page < 4; page++) {
            int tg = p25p2_vpdu_u16(MAC, 3 + len_a + (page * 2));
            DSD_FPRINTF(stderr, " TG%d [%d][%04X]", page + 1, tg, tg);
        }
    }

    /* SNDCP Data Channel Request (TIA-102.BBAD-A Fig. 128): octet 2 length, DSO 3, DAC 4-5, Source 6-8. A Phase 1
       TSBK 0x12 never reaches here (p25p2_vpdu_bridged_p1_raw_name()). */
    if (MAC[1 + len_a] == 0x52) {
        int dso = (int)MAC[3 + len_a];
        int dac = p25p2_vpdu_u16(MAC, 4 + len_a);
        int source = p25p2_vpdu_u24(MAC, 6 + len_a);
        DSD_FPRINTF(stderr, "\n SNDCP Data Channel Request");
        DSD_FPRINTF(stderr, "\n  DSO [%02X] DAC [%04X] Source [%d]", dso, dac, source);
        p25p2_vpdu_print_dso(dso);
    }

    /* SNDCP Data Channel Grant (TIA-102.BBAD-A Fig. 50; the bridged Phase 1 OSP 0x14 has the same layout): DSO octet
       2, CHAN-T 3-4, CHAN-R 5-6, Target 7-9. */
    if (MAC[1 + len_a] == 0x54) {
        DSD_FPRINTF(stderr, "\n SNDCP Data Channel Grant - Explicit");
        int dso = MAC[2 + len_a];
        int channelt = (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        int channelr = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
        int target = (MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        DSD_FPRINTF(stderr, "\n  DSO: %02X; CHAN-T: %04X; CHAN-R: %04X; Target: %d;", dso, channelt, channelr, target);
        p25p2_vpdu_print_dso(dso);

        p25p2_vpdu_print_target_label(state, DSD_CALL_KIND_DATA, (uint32_t)target);

        long int freq = p25p2_vpdu_data_grant_freq(ctx, channelt);

        /* The activity row and the trunking-off playback frequency are for the UI: only from a MAC whose CRC passed (a
           failed one -F let through still drives the follow below, with its identity unchecked). The row's service
           metadata is the DSO's E, P, D and M bits, which mean what they mean in Service Options (TIA-102.AABC-D
           §2.3.12); the NSAPI bits are not a priority. */
        if (ctx->crc_ok) {
            char suf_dat[32];
            p25_format_chan_suffix(state, (uint16_t)channelt, -1, suf_dat, sizeof suf_dat);
            p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, 0U, (uint16_t)channelt, freq,
                                         (uint16_t)(dso & 0xF0), "Active Data Ch: %04X%s TGT: %d; ", channelt, suf_dat,
                                         target);
        }

        /* NSAPI 0 names no packet data context: a radio sets it when it asks for access to set one up (TIA-102.AABC-D
           §2.3.12). The receiver does not leave the control channel for such a grant; what is sent on that channel is
           not heard. A tuning rule only: everything else here is done for it as for any data grant. */
        const int dispatch =
            (dso & P25_DSO_NSAPI_MASK) != 0 ? p25p2_vpdu_can_dispatch_grant(opts, state, freq) : P25P2_DISPATCH_NONE;
        if (dispatch != P25P2_DISPATCH_NONE) {
            /* The DSO's Protected bit says whether the data is encrypted (TIA-102.AABC-D §2.3.12): with encrypted
               tuning off, a clear data grant is still followed and a protected one is not. */
            const int policy_encrypted = (dso & P25_DSO_PROTECTED) ? 1 : 0;
            p25p2_mac_handle_indiv(ctx, channelt, P25_SM_SVC_UNKNOWN, (int)target, /*src*/ 0,
                                   P25_SM_GRANT_PROVENANCE_ASSIGNMENT, policy_encrypted, /*policy_data*/ 1, dispatch,
                                   0);
        }
        if (ctx->crc_ok) {
            p25p2_vpdu_update_data_playback_if_match(opts, state, target, freq);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_12(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x12) {
        int count = p25p2_vpdu_tdma_paging_count(MAC, len_a);
        int priority_bits = (int)MAC[2 + len_a];
        DSD_FPRINTF(stderr, "\n TDMA Individual Paging with Priority");
        DSD_FPRINTF(stderr, "\n  Count [%d]", count);
        for (int page = 0; page < count && page < 4; page++) {
            int target = p25p2_vpdu_u24(MAC, 3 + len_a + (page * 3));
            int priority = (priority_bits & (0x80 >> page)) ? 1 : 0;
            DSD_FPRINTF(stderr, " ID%d [%d] Priority [%d]", page + 1, target, priority);
        }
    }

    /* SNDCP Data Page Response (TIA-102.BBAD-A Fig. 129): octet 2 length, DSO 3, Answer Response 4, DAC 5-6, Source
       7-9. A Phase 1 TSBK 0x13 never reaches here (p25p2_vpdu_bridged_p1_raw_name()). */
    if (MAC[1 + len_a] == 0x53) {
        int dso = (int)MAC[3 + len_a];
        int response = (int)MAC[4 + len_a];
        int dac = p25p2_vpdu_u16(MAC, 5 + len_a);
        int source = p25p2_vpdu_u24(MAC, 7 + len_a);
        DSD_FPRINTF(stderr, "\n SNDCP Data Page Response");
        DSD_FPRINTF(stderr, "\n  DSO [%02X] Response [%02X] DAC [%04X] Source [%d]", dso, response, dac, source);
        p25p2_vpdu_print_dso(dso);
    }

    if (MAC[1 + len_a] == 0x55) {
        DSD_FPRINTF(stderr, "\n SNDCP Data Page Request ");
        int dso = MAC[2 + len_a];
        int dac = (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        int target = (MAC[5 + len_a] << 16) | (MAC[6 + len_a] << 8) | MAC[7 + len_a];
        // Phase 1 TSBK 0x15 has two reserved octets before these two (TIA-102.AABC-D §5.2.6)
        if (p25p2_vpdu_is_bridged_p1(ctx)) {
            dac = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
            target = (MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        }
        DSD_FPRINTF(stderr, "\n  DSO: %02X; DAC: %02X; Target: %d;", dso, dac, target);
        p25p2_vpdu_print_dso(dso);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

/* SNDCP Data Channel Announcement - Explicit (TIA-102.BBAD-A Fig. 52, TIA-102.AABC-D 5.2.7): octet 2 DSO, octet 3 AA
   (bit 7) and RA (bit 6), CHAN-T octets 4-5, CHAN-R octets 6-7, DAC octets 8-9. */
static void
p25p2_vpdu_sndcp_channel_announcement(const p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    const int dso = (int)MAC[2 + len_a];
    const int aa = (int)((MAC[3 + len_a] >> 7) & 1U);
    const int ra = (int)((MAC[3 + len_a] >> 6) & 1U);
    const int channelt = (int)((MAC[4 + len_a] << 8) | MAC[5 + len_a]);
    const int channelr = (int)((MAC[6 + len_a] << 8) | MAC[7 + len_a]);
    const int dac = (int)((MAC[8 + len_a] << 8) | MAC[9 + len_a]);
    DSD_FPRINTF(stderr, "\n SNDCP Data Channel Announcement ");
    DSD_FPRINTF(stderr, "\n  AA: %d; RA: %d; DSO: %02X; DAC: %04X; CHAN-T: %04X; CHAN-R: %04X;", aa, ra, dso, dac,
                channelt, channelr);
    p25p2_vpdu_print_dso(dso);
    /* The channel fields are valid only with AA set (TIA-102.AABC-D 5.2.7); 0x0000 is then IDEN 0 channel 0, and the
       resolver refuses the 0xFFFF sentinel itself. A failed CRC caches nothing. */
    if (aa && p25p2_vpdu_system_tables_writable(ctx)) {
        (void)process_channel_to_freq(ctx->opts, ctx->state, channelt);
        (void)process_channel_to_freq(ctx->opts, ctx->state, channelr);
    }
}

static void
p25p2_vpdu_iter_block_13(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    /* The TSBK form (TIA-102.AABC-D 5.2.7) arrives bridged as 0x56 with the Phase 2 layout; Phase 2 itself defines only
       the explicit 0xD6. */
    if (MAC[1 + len_a] == 0x56 && p25p2_vpdu_is_bridged_p1(ctx)) {
        p25p2_vpdu_sndcp_channel_announcement(ctx);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_14(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xD6) {
        p25p2_vpdu_sndcp_channel_announcement(ctx);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

/* Motorola Group Regroup Add (0x81) and Delete (0x89): opcode, MFID, a length octet that counts the whole message,
 * the SG, then the work groups, two octets each: (len - 5) / 2 complete pairs. A length shorter than that header or
 * running past the transport's MAC span (an oversized first segment) carries nothing; the SG is not even read. */
static int
p25p2_vpdu_moto_regroup_len(const p25p2_vpdu_ctx* ctx) {
    const int len = (int)(ctx->mac[3 + ctx->len_a] & 0x3F);
    const int room = ctx->mac_res->span - ctx->len_a;
    if (len < 5 || len > room) {
        DSD_FPRINTF(stderr, "  invalid: length %d (room %d)\n", len, room);
        return -1;
    }
    return len;
}

static void
p25p2_vpdu_handle_moto_regroup_add_delete(const p25p2_vpdu_ctx* ctx, int is_add) {
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;

    DSD_FPRINTF(stderr, "\n MFID90 (Moto) Group Regroup %s Command\n", is_add ? "Add" : "Delete");
    const int len = p25p2_vpdu_moto_regroup_len(ctx);
    if (len < 0) {
        return;
    }
    const int sg = p25p2_vpdu_u16(ctx->mac, 4 + len_a);
    DSD_FPRINTF(stderr, "  SG: %d", sg);
    const int apply = p25p2_vpdu_network_table_writable(ctx, "patch");

    const int pairs = (len - 5) / 2;
    int members = 0;
    for (int wi = 0; wi < pairs; wi++) {
        const int wg = p25p2_vpdu_u16(ctx->mac, 6 + len_a + (wi * 2));
        if (wg == 0) {
            continue;
        }
        DSD_FPRINTF(stderr, " WG%d: %d", wi + 1, wg);
        if (!apply) {
            continue;
        }
        if (is_add) {
            p25_patch_add_wgid(state, sg, wg);
        } else {
            p25_patch_remove_wgid(state, sg, wg);
        }
        members++;
    }
    DSD_FPRINTF(stderr, "\n");
    // An Add that names no member creates and refreshes nothing.
    if (is_add && members > 0) {
        p25_patch_update(state, sg, /*is_patch*/ 1, /*active*/ 1);
    }
}

static void
p25p2_vpdu_iter_block_17(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x83 && MAC[2 + len_a] == 0x90) {
        int svc = MAC[3 + len_a];
        int sg = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int channel = (MAC[6 + len_a] << 8) | MAC[7 + len_a];
        int slot_idx = slot & 1;
        DSD_FPRINTF(stderr, "\n MFID90 (Moto) Group Regroup Voice Channel Update\n");
        p25p2_vpdu_print_svc_with_slot_state(opts, state, slot_idx, svc, /*set_packet_bit*/ 1);
        DSD_FPRINTF(stderr, "  SVC [%02X] SG: %d CHAN [%04X]", svc, sg, channel);
        long int freq = process_channel_to_freq(opts, state, channel);
        char suf[32];
        p25_format_chan_suffix(state, (uint16_t)channel, -1, suf, sizeof suf);
        p25p2_vpdu_publish_activityf(state, (uint8_t)slot, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)sg, 0U,
                                     (uint16_t)channel, freq, (uint16_t)svc, "MFID90 GRG VCH Upd: %04X%s SG: %d; ",
                                     channel, suf, sg);
        DSD_FPRINTF(stderr, "\n");
        // Route through SM for tuning consideration
        const int dispatch = channel != 0 ? p25p2_vpdu_can_dispatch_grant(opts, state, freq) : P25P2_DISPATCH_NONE;
        if (dispatch != P25P2_DISPATCH_NONE) {
            p25_sm_event_t ev = p25_sm_ev_group_grant_update(channel, 0, sg, /*source*/ 0, svc);
            p25p2_vpdu_dispatch_grant_event(opts, state, &ev, dispatch, ctx->crc_ok);
        }
        p25p2_vpdu_note_regroup_grant(ctx, sg, 0);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_19(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x91 && MAC[2 + len_a] == 0x90) {
        uint8_t len = (uint8_t)MAC[3 + len_a]; //0x11, or 17 octets including opcode and mfid
        uint8_t mac_bits[24 * 8];
        DSD_MEMSET(mac_bits, 0, sizeof(mac_bits));
        uint8_t bytes[24];
        DSD_MEMSET(bytes, 0, sizeof(bytes));
        for (int bi = 0; bi < 24 && (len_a + bi) < 24; bi++) {
            bytes[bi] = (uint8_t)MAC[len_a + bi];
        }
        // len is an unvalidated over-the-air octet; bytes + 1 spans only sizeof(bytes) - 1 octets,
        // so a malformed length is truncated rather than trusted.
        dsd_unpack_bytes_to_bits_truncating(bytes + 1, sizeof(bytes) - 1U, mac_bits, sizeof(mac_bits), len);
        DSD_FPRINTF(stderr, "\n MFID90 (Moto) Talker Alias Header");
        // The voice slot the message describes: on SACCH that is the other slot (ctx->slot), not currentslot.
        apx_embedded_alias_header_phase2(opts, state, (uint8_t)slot, mac_bits);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_20(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x95 && MAC[2 + len_a] == 0x90) {
        uint8_t len = (uint8_t)MAC[3 + len_a]; //0x11, or 17 octets including opcode and mfid
        uint8_t mac_bits[24 * 8];
        DSD_MEMSET(mac_bits, 0, sizeof(mac_bits));
        uint8_t bytes[24];
        DSD_MEMSET(bytes, 0, sizeof(bytes));
        for (int bi = 0; bi < 24 && (len_a + bi) < 24; bi++) {
            bytes[bi] = (uint8_t)MAC[len_a + bi];
        }
        // len is an unvalidated over-the-air octet; bytes + 1 spans only sizeof(bytes) - 1 octets,
        // so a malformed length is truncated rather than trusted.
        dsd_unpack_bytes_to_bits_truncating(bytes + 1, sizeof(bytes) - 1U, mac_bits, sizeof(mac_bits), len);
        DSD_FPRINTF(stderr, "\n MFID90 (Moto) Talker Alias Blocks");
        apx_embedded_alias_blocks_phase2(opts, state, (uint8_t)slot, mac_bits);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_21(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x78) {
        int TWV = MAC[2 + len_a]; //TWUID Validity
        int SSA = (MAC[3 + len_a] << 16) | (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int SSS = (MAC[6 + len_a] << 16) | (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int RPL = MAC[9 + len_a];
        DSD_FPRINTF(stderr, "\n System Service Broadcast - Abbreviated \n");
        DSD_FPRINTF(stderr, "  TWV: %02X SSA: %06X; SSS: %06X; RPL: %02X", TWV, SSA, SSS, RPL);
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            p25_store_system_service_broadcast(state, (uint32_t)SSA, (uint32_t)SSS, (uint8_t)RPL);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_22(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x7A) {
        int lra = MAC[2 + len_a];
        int lsysid = ((MAC[3 + len_a] & 0xF) << 8) | MAC[4 + len_a];
        int rfssid = MAC[5 + len_a];
        int siteid = MAC[6 + len_a];
        int channel = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int sysclass = MAC[9 + len_a];
        DSD_FPRINTF(stderr, "\n RFSS Status Broadcast - Implicit \n");
        DSD_FPRINTF(stderr, "  LRA [%02X] SYSID [%03X] RFSS ID [%03d] SITE ID [%03d] CHAN [%04X] SSC [%02X] ", lra,
                    lsysid, rfssid, siteid, channel, sysclass);
        (void)p25p2_vpdu_channel_freq(ctx, channel);

        if (p25p2_vpdu_system_tables_writable(ctx)) {
            p25_store_site_lra(state, (uint8_t)lra);
            p25_store_site_network_active(state, (uint8_t)((MAC[3 + len_a] & 0x10U) != 0U));
            state->p2_siteid = siteid;
            state->p2_rfssid = rfssid;
            // Promote any matching IDENs to trusted on site identification
            p25_confirm_idens_for_current_site(state);
            p25_search_note_rfss(state, (uint16_t)lsysid, (uint8_t)rfssid, (uint8_t)siteid, (uint8_t)lra);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_23(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xFA) {
        int lra = MAC[2 + len_a];
        int lsysid = ((MAC[3 + len_a] & 0xF) << 8) | MAC[4 + len_a];
        int rfssid = MAC[5 + len_a];
        int siteid = MAC[6 + len_a];
        int channelt = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int channelr = (MAC[9 + len_a] << 8) | MAC[10 + len_a];
        int sysclass = MAC[11 + len_a];
        DSD_FPRINTF(stderr, "\n RFSS Status Broadcast - Explicit \n");
        DSD_FPRINTF(
            stderr,
            "  LRA [%02X] SYSID [%03X] RFSS ID [%03d] SITE ID [%03d]\n  CHAN-T [%04X] CHAN-R [%02X] SSC [%02X] ", lra,
            lsysid, rfssid, siteid, channelt, channelr, sysclass);
        (void)p25p2_vpdu_channel_freq(ctx, channelt);
        (void)p25p2_vpdu_channel_freq(ctx, channelr);

        if (p25p2_vpdu_system_tables_writable(ctx)) {
            p25_store_site_lra(state, (uint8_t)lra);
            p25_store_site_network_active(state, (uint8_t)((MAC[3 + len_a] & 0x10U) != 0U));
            state->p2_siteid = siteid;
            state->p2_rfssid = rfssid;
            p25_confirm_idens_for_current_site(state);
            p25_search_note_rfss(state, (uint16_t)lsysid, (uint8_t)rfssid, (uint8_t)siteid, (uint8_t)lra);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

/**
 * @brief Hex-dump MAC octets 4..len of a segment, bounded by the MAC array.
 *
 * Both len and len_a come from the wire, so the sum has to be checked against
 * P25P2_MAC_OCTETS rather than len alone.
 *
 * @return Index one past the last octet printed, for the caller's iterator.
 */
static int
p25p2_vpdu_dump_segment_octets(const unsigned long long int* MAC, int len_a, int len) {
    int i = 4;
    for (; i <= len && (i + len_a) < P25P2_MAC_OCTETS; i++) {
        DSD_FPRINTF(stderr, "%02llX", MAC[i + len_a]);
    }
    return i;
}

/* L3Harris "Talker" Alias (0xA8) of @p len octets. It carries no check of its own: text from a MAC that failed its CRC
 * (-F) would reach the event row, the learned policy and the group file. Nor is one longer than its MAC applied (an
 * oversized first segment): its last characters would be the transport's CRC, or nothing received. */
static void
p25p2_vpdu_harris_alias(const p25p2_vpdu_ctx* ctx, int len) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    DSD_FPRINTF(stderr, "\n MFID A4 (Harris); VCH %d;", ctx->slot);
    if (!ctx->crc_ok) {
        DSD_FPRINTF(stderr, " Talker Alias (CRC failed; not applied)");
        return;
    }
    if (len_a + len > ctx->mac_res->span) {
        DSD_FPRINTF(stderr, " Talker Alias (longer than its MAC; not applied)");
        return;
    }
    uint8_t bytes[24];
    DSD_MEMSET(bytes, 0, sizeof(bytes));
    for (int bi = 0; bi < 24 && (len_a + bi) < 24; bi++) {
        bytes[bi] = (uint8_t)MAC[len_a + bi];
    }
    // The decoder's len is the last readable index, not a count, so cap it at the
    // last element of bytes rather than at its size.
    const int16_t alias_last = (len > (int)(sizeof(bytes) - 1U)) ? (int16_t)(sizeof(bytes) - 1U) : (int16_t)len;
    l3h_embedded_alias_decode(ctx->opts, ctx->state, (uint8_t)ctx->slot, alias_last, bytes);
}

static void
p25p2_vpdu_iter_block_24(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] != 0xA0 && MAC[1 + len_a] != 0xAA && MAC[1 + len_a] != 0xAC && MAC[1 + len_a] != 0xB0
        && MAC[2 + len_a] == 0xA4) {
        // 6.2.36 Manufacturer Specific regarding octet 3 as len
        int len = MAC[3 + len_a] & 0x3F;

        //sanity check that we don't exceed the max MAC array size
        if (len > 24) {
            len = 24; //should never exceed this len, but just in case it does
        }

        if (MAC[1 + len_a] == 0xA8) {
            p25p2_vpdu_harris_alias(ctx, len);
        }

        else if (MAC[1 + len_a]
                 == 0x81) //speculative based on the EDACS message that is also flushed with all F hex values
        {
            DSD_FPRINTF(stderr, "\n MFID A4 (Harris) Group Regroup Bitmap: ");
            i = p25p2_vpdu_dump_segment_octets(MAC, len_a, len);
        }

        else {
            int res = MAC[3 + len_a] >> 6;
            DSD_FPRINTF(stderr, "\n MFID A4 (Harris); Res: %d; Len: %d; Opcode: %02llX; ", res, len,
                        MAC[1 + len_a] & 0x3F); //first two bits are the b0 and b1
            i = p25p2_vpdu_dump_segment_octets(MAC, len_a, len);
        }

        //assign here so we don't read an extra opcode value, like MAC Release on FL-DCC-1 (0x31 opcode)
        len_b = len;
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_25(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;

    // The legacy shifted L3Harris GPS form `80 AA A4 <len>`: the unexplained 0x80 octet stands where the opcode should
    // be, `AA` is the MCO octet the BBAD-A length counts from, A4 the MFID.
    if (MAC[len_a + 1] == 0x80 && MAC[len_a + 2] == 0xAA && MAC[len_a + 3] == 0xA4) {
        DSD_FPRINTF(stderr, "\n MFID A4 (Harris); Len: %d; Opcode: 80/AA;", (int)(MAC[len_a + 4] & 0x3F));
        p25p2_vpdu_handle_harris_gps_location(ctx, P25P2_HARRIS_GPS_SHIFTED_HEADER_OCTETS);
    }
}

static void
p25p2_vpdu_iter_block_26(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[len_a + 1] == 0xB5 && MAC[len_a + 2] == 0xD8) {
        uint8_t mfid = MAC[len_a + 2];
        uint16_t sc =
            (MAC[len_a + 4] << 8)
            + MAC[len_a + 5]; //its possible that not all bits in these two bytes are slots, similar to sync_bcst
        uint8_t len =
            MAC[len_a + 3] & 0x3F; //5 on this opcode (including opcode, mfid, len, and two bytes for slot count)

        //confirmed, this is the same as the sync_bcst slot counter value up to 8000 (0x1F40)
        sc &= 0x1FFF;

        DSD_FPRINTF(stderr, "\n MFID %02X (Tait); Len: %d; Micro Slot Counter: %04X;", mfid, len, sc);

        len_b = 5;
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_27(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[len_a + 1] != 0xB5 && MAC[len_a + 2] == 0xD8) {
        uint8_t mfid = MAC[len_a + 2];
        uint8_t len = MAC[len_a + 3] & 0x3F;
        DSD_FPRINTF(stderr, "\n MFID %02X (Tait); Len: %d; Opcode: %02llX;", mfid, len, MAC[len_a + 1]);

        //sanity check
        if (len > 24) {
            len = 24;
        }

        //dump entire payload
        DSD_FPRINTF(stderr, " Payload: ");
        // Clamping len alone is not enough: len_a is an over-the-air offset into MAC[24].
        for (i = 4; i < len && (i + len_a) < 24; i++) {
            DSD_FPRINTF(stderr, "%02llX", MAC[i + len_a]);
        }

        len_b = len;
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_28(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x70) {
        //NOTE: I've observed the minute value on Harris (Duke) does not work the same (rolls over every ~3 minutes)
        //as it does on a Moto system (actual minute value), may want to expose and check mm or mc bits (AABC-D Page 199-200)
        DSD_FPRINTF(stderr, "\n Synchronization Broadcast");
        int us = (MAC[3 + len_a] >> 3) & 0x1;  //synced or unsynced FDMA to TDMA
        int ist = (MAC[3 + len_a] >> 2) & 0x1; //IST bit tells us if time is realiable, synced to external source
        int mm = (MAC[3 + len_a] >> 1) & 0x1;  //Minute / Microslot Boundary Unlocked
        int mc = (((MAC[3 + len_a] >> 0) & 0x1) << 1) + (((MAC[4 + len_a] >> 7) & 0x1) << 0); //Minute Correction
        int vl = (MAC[4 + len_a] >> 6) & 0x1; //Local Time Offset if Valid
        int ltoff = (MAC[4 + len_a] & 0x3F);
        int year = MAC[5 + len_a] >> 1;
        int month = ((MAC[5 + len_a] & 0x1) << 3) | (MAC[6 + len_a] >> 5);
        int day = (MAC[6 + len_a] & 0x1F);
        int min = ((MAC[7 + len_a] & 0x7) << 3) | (MAC[8 + len_a] >> 5);
        int slots = ((MAC[8 + len_a] & 0x1F) << 8) | MAC[9 + len_a];
        int sign = (ltoff & 0x20) >> 5;
        float offhour = 0;

        if (opts->payload == 1) {
            DSD_FPRINTF(stderr, "\n");
            if (us) {
                DSD_FPRINTF(stderr, " Unsynchronized Slots;");
            }
            if (ist) {
                DSD_FPRINTF(stderr, " External System Time Sync;");
            }
            if (mm) {
                DSD_FPRINTF(stderr, " Minute / Microslots Boundary Unlocked;"); //just a rolling counter
            }
            if (mc) {
                DSD_FPRINTF(stderr, " Minute Correction: +%.01f ms;", (float)mc * 2.5f);
            }
            if (vl) {
                DSD_FPRINTF(stderr, " Local Time Offset Valid;");
            }
        }

        //calculate local time (on system) by looking at offset and subtracting 30 minutes increments, or divide by 2 for hourly
        if (sign == 1) {
            offhour = -((float)(ltoff & 0x1F) / 2.0f);
        } else {
            offhour = ((float)(ltoff & 0x1F) / 2.0f);
        }

        int seconds = slots / 135; //very rough estimation, but may be close enough for grins
        if (seconds > 59) {
            seconds = 59; //sanity check for rounding error
        }

        if (year != 0) // If time is synced in this PDU
        {
            int hour = MAC[7 + len_a] >> 3;
            DSD_FPRINTF(stderr, "\n  Date: 20%02d.%02d.%02d Time: %02d:%02d:%02d UTC", year, month, day, hour, min,
                        seconds);
            if (offhour != 0) { //&& vl == 1
                DSD_FPRINTF(stderr, "\n  Local Time Offset: %.01f Hours;", offhour);
            }
        }
        if (opts->payload == 1) {
            DSD_FPRINTF(stderr, "\n US: %d; IST: %d; MM: %d; MC: %d; VL: %d; Sync Slots: %d; ", us, ist, mm, mc, vl,
                        slots);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_29(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x74) {
        struct p25p2_iden_update up = {0};
        (void)p25p2_mac_decode_iden_vuhf(MAC, 2 + len_a, &up);
        int iden = up.iden;
        int bw_vu = up.bw_vu;
        int trans_off = up.trans_off;
        int chan_spac = up.chan_spac;
        long int base_freq = up.base_freq;

        // Validate that base_freq actually falls in VHF/UHF range (warning only)
        if (!p25_is_vhf_uhf_base_freq(base_freq)) {
            DSD_FPRINTF(stderr, "\n  WARNING: 0x74 IDEN_UP_VU base_freq %08lX outside VHF/UHF range", base_freq);
        }

        DSD_FPRINTF(stderr, "\n Identifier Update UHF/VHF\n");
        DSD_FPRINTF(stderr,
                    "  Channel Identifier [%01X] BW [%01X] Transmit Offset [%04X]\n  Channel Spacing [%03X] Base "
                    "Frequency [%08lX] [%09lld]",
                    iden, bw_vu, trans_off, chan_spac, base_freq, (long long)base_freq * 5);

        if (p25p2_vpdu_system_tables_writable(ctx)) {
            if (!dsd_p25_iden_params_usable(base_freq, chan_spac)) {
                DSD_FPRINTF(stderr, " (unusable; not applied)");
                goto BLOCK_END;
            }
            state->p25_chan_iden = iden;
            p25_invalidate_chan_map_for_iden(state, iden);

            // Write to FDMA IDEN entry
            p25_iden_entry_t* e = &state->p25_iden_fdma[iden];
            e->base_freq = base_freq;
            e->chan_type = 1; // FDMA default
            e->chan_spac = chan_spac;
            e->trans_off = trans_off;
            e->bw_vu = (uint8_t)bw_vu;
            e->flags = P25_IDEN_F_OFF_SPACING;
            e->trust = (state->p25_cc_freq != 0 && opts->trunk_is_tuned == 0) ? 2 : 1;
            e->populated = 1;
            e->wacn = state->p2_wacn;
            e->sysid = state->p2_sysid;
            e->rfss = state->p2_rfssid;
            e->site = state->p2_siteid;
            state->p25_chan_tdma_explicit[iden] |= 1; // bit0 = has FDMA/non-TDMA entry
            p25_resolve_pending_announcements(opts, state);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_30(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x7D) {
        struct p25p2_iden_update up = {0};
        (void)p25p2_mac_decode_iden_standard(MAC, 2 + len_a, &up);
        int iden = up.iden;
        long int base_freq = up.base_freq;
        int bw = up.bandwidth;
        int trans_off = up.trans_off;
        int chan_spac = up.chan_spac;

        DSD_FPRINTF(stderr, "\n Identifier Update (8.3.1.23)\n");
        DSD_FPRINTF(stderr,
                    "  Channel Identifier [%01X] BW [%01X] Transmit Offset [%04X]\n  Channel Spacing [%03X] Base "
                    "Frequency [%08lX] [%09lld]",
                    iden, bw, trans_off, chan_spac, base_freq, (long long)base_freq * 5);

        if (p25p2_vpdu_system_tables_writable(ctx)) {
            if (!dsd_p25_iden_params_usable(base_freq, chan_spac)) {
                DSD_FPRINTF(stderr, " (unusable; not applied)");
                goto BLOCK_END;
            }
            state->p25_chan_iden = iden;
            p25_invalidate_chan_map_for_iden(state, iden);

            // Write to FDMA IDEN entry
            p25_iden_entry_t* e = &state->p25_iden_fdma[iden];
            e->base_freq = base_freq;
            e->chan_type = 1; // FDMA default
            e->chan_spac = chan_spac;
            e->trans_off = trans_off;
            e->bw_vu = 0;
            e->flags = 0;
            e->trust = (state->p25_cc_freq != 0 && opts->trunk_is_tuned == 0) ? 2 : 1;
            e->populated = 1;
            e->wacn = state->p2_wacn;
            e->sysid = state->p2_sysid;
            e->rfss = state->p2_rfssid;
            e->site = state->p2_siteid;
            state->p25_chan_tdma_explicit[iden] |= 1; // bit0 = has FDMA/non-TDMA entry
            p25_resolve_pending_announcements(opts, state);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_31(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x73) {
        struct p25p2_iden_update up = {0};
        (void)p25p2_mac_decode_iden_tdma(MAC, 2 + len_a, &up);
        int iden = up.iden;
        int chan_type = up.chan_type;
        int trans_off = up.trans_off;
        int chan_spac = up.chan_spac;
        long int base_freq = up.base_freq;

        DSD_FPRINTF(stderr, "\n Identifier Update for TDMA - Abbreviated\n");
        DSD_FPRINTF(stderr,
                    "  Channel Identifier [%01X] Channel Type [%01X] Transmit Offset [%04X]\n  Channel Spacing [%03X] "
                    "Base Frequency [%08lX] [%09lld]",
                    iden, chan_type, trans_off, chan_spac, base_freq, (long long)base_freq * 5);

        if (p25p2_vpdu_system_tables_writable(ctx)) {
            if (!dsd_p25_iden_params_usable(base_freq, chan_spac)) {
                DSD_FPRINTF(stderr, " (unusable; not applied)");
                goto BLOCK_END;
            }
            state->p25_chan_iden = iden;
            p25_invalidate_chan_map_for_iden(state, iden);

            // Route by ChannelType using the shared slot denominator table; types 3-15 are TDMA.
            int is_tdma = p25_channel_type_is_tdma(chan_type);
            p25_iden_entry_t* e = is_tdma ? &state->p25_iden_tdma[iden] : &state->p25_iden_fdma[iden];
            e->base_freq = base_freq;
            e->chan_type = chan_type; // from MAC payload (4-bit)
            e->chan_spac = chan_spac;
            e->trans_off = trans_off;
            e->bw_vu = 0;
            e->flags = P25_IDEN_F_OFF_SPACING;
            e->trust = (state->p25_cc_freq != 0 && opts->trunk_is_tuned == 0) ? 2 : 1;
            e->populated = 1;
            e->wacn = state->p2_wacn;
            e->sysid = state->p2_sysid;
            e->rfss = state->p2_rfssid;
            e->site = state->p2_siteid;
            state->p25_chan_tdma_explicit[iden] |= is_tdma ? 2 : 1;
            if (is_tdma) {
                (void)dsd_state_p25_iden_reconcile(state, iden);
            }
            p25_resolve_pending_announcements(opts, state);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static int
p25p2_iden_other_system(const dsd_state* state, unsigned long long wacn, unsigned long long sysid) {
    return (state->p2_wacn != 0ULL || state->p2_sysid != 0ULL) && (state->p2_wacn != wacn || state->p2_sysid != sysid);
}

static void
p25p2_vpdu_iter_block_32(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xF3) {
        struct p25p2_iden_update up = {0};
        (void)p25p2_mac_decode_iden_tdma(MAC, 3 + len_a, &up);
        int iden = up.iden;
        int chan_type = up.chan_type;
        int trans_off = up.trans_off;
        int chan_spac = up.chan_spac;
        long int base_freq = up.base_freq;
        int lwacn = (MAC[11 + len_a] << 12) | (MAC[12 + len_a] << 4) | ((MAC[13 + len_a] & 0xF0) >> 4);
        int lsysid = ((MAC[13 + len_a] & 0xF) << 8) | MAC[14 + len_a];

        DSD_FPRINTF(stderr, "\n Identifier Update for TDMA - Extended\n");
        DSD_FPRINTF(stderr,
                    "  Channel Identifier [%01X] Channel Type [%01X] Transmit Offset [%04X]\n  Channel Spacing [%03X] "
                    "Base Frequency [%08lX] [%09lld]",
                    iden, chan_type, trans_off, chan_spac, base_freq, (long long)base_freq * 5);
        DSD_FPRINTF(stderr, "\n  WACN [%04X] SYSID [%04X]", lwacn, lsysid);

        if (p25p2_vpdu_system_tables_writable(ctx)) {
            if (!dsd_p25_iden_params_usable(base_freq, chan_spac)) {
                DSD_FPRINTF(stderr, " (unusable; not applied)");
                goto BLOCK_END;
            }
            if (p25p2_iden_other_system(state, (unsigned long long)lwacn, (unsigned long long)lsysid)) {
                DSD_FPRINTF(stderr, " (other system; not applied)");
                goto BLOCK_END;
            }
            state->p25_chan_iden = iden;
            p25_invalidate_chan_map_for_iden(state, iden);

            // Route by ChannelType using the shared slot denominator table; types 3-15 are TDMA.
            int is_tdma = p25_channel_type_is_tdma(chan_type);
            p25_iden_entry_t* e = is_tdma ? &state->p25_iden_tdma[iden] : &state->p25_iden_fdma[iden];
            e->base_freq = base_freq;
            e->chan_type = chan_type; // from MAC payload (4-bit)
            e->chan_spac = chan_spac;
            e->trans_off = trans_off;
            e->bw_vu = 0;
            e->flags = P25_IDEN_F_OFF_SPACING;
            e->trust = (state->p25_cc_freq != 0 && opts->trunk_is_tuned == 0
                        && state->p2_wacn == (unsigned long long)lwacn && state->p2_sysid == (unsigned long long)lsysid)
                           ? 2
                           : 1;
            e->populated = 1;
            e->wacn = (unsigned long long)lwacn;   // from extended payload
            e->sysid = (unsigned long long)lsysid; // from extended payload
            e->rfss = state->p2_rfssid;
            e->site = state->p2_siteid;
            state->p25_chan_tdma_explicit[iden] |= is_tdma ? 2 : 1;
            if (is_tdma) {
                (void)dsd_state_p25_iden_reconcile(state, iden);
            }
            p25_resolve_pending_announcements(opts, state);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_33(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xE9) {
        int rfssid = MAC[2 + len_a];
        int siteid = MAC[3 + len_a];
        int channelt = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int channelr = (MAC[6 + len_a] << 8) | MAC[7 + len_a];
        int sysclass = MAC[8 + len_a];

        // state->p2_is_lcch == 1
        DSD_FPRINTF(stderr, "\n Secondary Control Channel Broadcast - Explicit\n");
        DSD_FPRINTF(stderr, "  RFSS [%03d] SITE ID [%03d] CHAN-T [%04X] CHAN-R [%04X] SSC [%02X]", rfssid, siteid,
                    channelt, channelr, sysclass);

        (void)p25p2_vpdu_broadcast_freq(ctx, channelr);
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            (void)p25_announce_secondary_cc_channel(opts, state, (uint16_t)channelt, (uint8_t)rfssid, (uint8_t)siteid,
                                                    (uint8_t)sysclass);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_34(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x79) {
        int rfssid = MAC[2 + len_a];
        int siteid = MAC[3 + len_a];
        int channel1 = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int sysclass1 = MAC[6 + len_a];
        int channel2 = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int sysclass2 = MAC[9 + len_a];
        const int channel1_valid = p25_sccb_channel_set_valid((uint16_t)channel1, (uint8_t)sysclass1);
        /* A filler set repeating channel A adds nothing. */
        const int channel2_valid = p25_sccb_channel_set_valid((uint16_t)channel2, (uint8_t)sysclass2)
                                   && !(channel1_valid && channel2 == channel1);
        long int freq1 = 0;
        long int freq2 = 0;
        // state->p2_is_lcch == 1
        DSD_FPRINTF(stderr, "\n Secondary Control Channel Broadcast - Implicit\n");
        DSD_FPRINTF(stderr, "  RFSS[%03d] SITE ID [%03d] CHAN1 [%04X] SSC [%02X] CHAN2 [%04X] SSC [%02X]", rfssid,
                    siteid, channel1, sysclass1, channel2, sysclass2);

        /* For the LCN fallback below; the announcement reports a channel that does not resolve, once. */
        if (channel1_valid) {
            freq1 = p25p2_vpdu_broadcast_freq(ctx, channel1);
        }
        if (channel2_valid) {
            freq2 = p25p2_vpdu_broadcast_freq(ctx, channel2);
        }
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            p25_note_sccb_site(state, (uint8_t)rfssid, (uint8_t)siteid);
            if (channel1_valid) {
                (void)p25_announce_secondary_cc_channel(opts, state, (uint16_t)channel1, (uint8_t)rfssid,
                                                        (uint8_t)siteid, (uint8_t)sysclass1);
            }
            if (channel2_valid) {
                (void)p25_announce_secondary_cc_channel(opts, state, (uint16_t)channel2, (uint8_t)rfssid,
                                                        (uint8_t)siteid, (uint8_t)sysclass2);
            }
            const long scc_freqs[2] = {freq1, freq2}; /* 0 for a set not valid: the seeding skips it */

            // Place the CC freq in an empty low scan-list slot so rotating CCs can be hunted without a user LCN list
            p25p2_seed_secondary_lcn_fallback(opts, state, rfssid, siteid, scc_freqs, 2);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_35(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x80 && MAC[2 + len_a] == 0x90) {

        int svc = MAC[3 + len_a];
        int gr = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int src = (MAC[6 + len_a] << 16) | (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        DSD_FPRINTF(stderr, "\n VCH %d - Super Group %d SRC %d ", slot + 1, gr, src);
        p25p2_vpdu_print_svc_with_slot_state(opts, state, slot, svc, /*set_packet_bit*/ 0);
        DSD_FPRINTF(stderr, "MFID90 Group Regroup Voice");
        const int tracked_voice = p25p2_vpdu_observe_voice(ctx, slot, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)(uint32_t)gr,
                                                           (uint64_t)(uint32_t)src, NULL, svc, /*regroup*/ 1);
        if (tracked_voice) {
            p25p2_vpdu_store_slot_svc(state, slot, svc);
        }
        // Treat observed Super Group activity as an active patch (vendor-specific signaling may differ)
        if (p25p2_vpdu_network_table_writable(ctx, "patch")) {
            p25_patch_update(state, gr, /*is_patch*/ 1, /*active*/ 1);
        }

        if (p25p2_vpdu_voice_enc_fallback_due(ctx, tracked_voice, svc)) {
            p25p2_vpdu_handle_group_voice_enc_fallback(opts, state, slot, gr);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

/* Motorola Group Regroup Voice Channel User - Extended (MFID90 0xA0, 16 octets): opcode, MFID, length, service
 * options, the supergroup (octets 5-6), the Source Address, the talker's working address (7-9), then its Source SUID
 * (10-16: WACN 20 bits, System ID 12 bits, unit ID 24 bits), as the standard extended voice users carry them. Layout as
 * OP25 (tk_p25.py, op 0xa0 mfid 0x90: sg msg[4:6], sa msg[6:9], ssuid msg[9:16]) and SDRTrunk
 * (MotorolaGroupRegroupVoiceChannelUserExtended: SOURCE_ADDRESS octet 7, SOURCE_SUID_WACN octet 10, SOURCE_SUID_ID
 * octet 14) decode it. Its length octet (octet 3, low six bits, counting the whole message) is the only part of it
 * the decoder takes on trust: a message is handled only when it declares the 16 octets that layout has (or 0, which
 * leaves the opcode table's 16) and the segment and the transport hold all of them. Anything else (a shorter or
 * longer structure, one cut off by the span) names no group, source or home: its octets past the ones declared are
 * another message, the NAC, the CRC or padding, never checked call metadata. */
static int
p25p2_vpdu_moto_regroup_ext_complete(const p25p2_vpdu_ctx* ctx) {
    const unsigned int declared = (unsigned int)(ctx->mac[3 + ctx->len_a] & 0x3FU);
    return (declared == 16U || declared == 0U) && ctx->len_b >= 16 && ctx->len_a + 16 <= ctx->mac_res->span;
}

/* A complete 0xA0 (p25p2_vpdu_moto_regroup_ext_complete()) whose length octet declares the SUID itself: the opcode
 * table's 16 say nothing of what was sent. */
static int
p25p2_vpdu_moto_regroup_ext_suid_held(const p25p2_vpdu_ctx* ctx) {
    return p25p2_vpdu_moto_regroup_ext_complete(ctx) && (ctx->mac[3 + ctx->len_a] & 0x3FU) == 16U;
}

/* The 0xA0 voice user's Source SUID as the talker's home identity (p25p2_vpdu_source_home()); none when the segment
 * does not hold it. */
static void
p25p2_vpdu_moto_regroup_ext_home(const p25p2_vpdu_ctx* ctx, dsd_call_source_home* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    if (p25p2_vpdu_moto_regroup_ext_suid_held(ctx)) {
        p25p2_vpdu_source_home(ctx->mac, 10 + ctx->len_a, out);
    }
}

/* The 0xA0 voice user's Source SUID as printed: its own unit ID (octets 14-16), which is not the working address of
 * octets 7-9. */
static void
p25p2_vpdu_print_moto_regroup_ext_suid(const p25p2_vpdu_ctx* ctx) {
    if (!p25p2_vpdu_moto_regroup_ext_suid_held(ctx)) {
        return;
    }
    const int at = 10 + ctx->len_a;
    DSD_FPRINTF(stderr, " EXT - FQSUID: %05X:%03X.%u", (unsigned int)p25p2_vpdu_fqid_wacn(ctx->mac, at),
                (unsigned int)p25p2_vpdu_fqid_sysid(ctx->mac, at), (unsigned int)p25p2_vpdu_u24(ctx->mac, at + 4));
}

/* A complete Motorola 0xA0 voice user (p25p2_vpdu_moto_regroup_ext_complete()): the supergroup's call, its patch,
 * the talker's affiliation and home, as the standard extended voice users record them. */
static void
p25p2_vpdu_handle_moto_regroup_ext(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    const int slot = ctx->slot;
    /* Octets 5-6 the supergroup, 7-9 the talker's working address; its Source SUID follows
       (p25p2_vpdu_moto_regroup_ext_home()). */
    int svc = MAC[4 + len_a];
    int gr = (MAC[5 + len_a] << 8) | MAC[6 + len_a];
    int src = (MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a];
    dsd_call_source_home home = {0};
    p25p2_vpdu_moto_regroup_ext_home(ctx, &home);
    DSD_FPRINTF(stderr, "\n VCH %d - Super Group %d SRC %d ", slot + 1, gr, src);
    p25p2_vpdu_print_svc_with_slot_state(opts, state, slot, svc, /*set_packet_bit*/ 0);
    DSD_FPRINTF(stderr, "MFID90 Group Regroup Voice");
    const int tracked_voice = p25p2_vpdu_observe_voice(ctx, slot, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)(uint32_t)gr,
                                                       (uint64_t)(uint32_t)src, &home, svc, /*regroup*/ 1);
    if (tracked_voice) {
        p25p2_vpdu_store_slot_svc(state, slot, svc);
    }
    if (p25p2_vpdu_network_table_writable(ctx, "patch")) {
        p25_patch_update(state, gr, /*is_patch*/ 1, /*active*/ 1);
    }

    p25p2_vpdu_print_moto_regroup_ext_suid(ctx);

    // A failed-CRC PDU (-F) records no affiliation either; the patch note above already said so.
    if (ctx->crc_ok && src != 0 && gr != 0) {
        p25_ga_add(state, (uint32_t)src, (uint16_t)gr);
    }
    if (p25p2_vpdu_voice_enc_fallback_due(ctx, tracked_voice, svc)) {
        p25p2_vpdu_handle_group_voice_enc_fallback(opts, state, slot, gr);
    }
}

static void
p25p2_vpdu_iter_block_36(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xA0 && MAC[2 + len_a] == 0x90) {
        if (p25p2_vpdu_moto_regroup_ext_complete(ctx)) {
            p25p2_vpdu_handle_moto_regroup_ext(ctx);
        } else {
            DSD_FPRINTF(stderr, "\n MFID90 Group Regroup Voice: length %d not decoded", (int)(MAC[3 + len_a] & 0x3F));
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static int
p25p2_vpdu_harris_a4_msg_len(int len_b, int len_grg) {
    return (len_grg > 0 && len_grg < len_b) ? len_grg : len_b;
}

static void
p25p2_vpdu_print_harris_a4_options(int tga, int ssn) {
    DSD_FPRINTF(stderr, "\n MFID A4 (Harris) Group Regroup Explicit Encryption Command\n");
    DSD_FPRINTF(stderr, (tga & 0x4) ? " Simulselect" : " Patch");
    DSD_FPRINTF(stderr, (tga & 0x1) ? " Active;" : " Inactive;");
    DSD_FPRINTF(stderr, " SSN: %02d;", ssn);
}

static int
p25p2_vpdu_harris_a4_wgid_count(int msg_len) {
    int count = (msg_len >= 11) ? ((msg_len - 9) / 2) : 0;
    return (count > 4) ? 4 : count;
}

static int
p25p2_vpdu_harris_a4_wuid_count(int msg_len) {
    int count = (msg_len >= 11) ? ((msg_len - 8) / 3) : 0;
    return (count > 3) ? 3 : count;
}

/* Harris regroup members and KEY context: @p apply is 0 for a failed-CRC MAC_SIGNAL (-F), which prints them only. */
typedef struct {
    int is_patch;
    int active;
    int ssn;
    int apply;
} p25p2_vpdu_harris_grg_opts;

static void
p25p2_vpdu_handle_harris_a4_wgid(dsd_state* state, const unsigned long long int* mac, int len_a, int msg_len,
                                 const p25p2_vpdu_harris_grg_opts* grg) {
    int sg = (mac[5 + len_a] << 8) | mac[6 + len_a];
    int key = (mac[7 + len_a] << 8) | mac[8 + len_a];
    int alg = mac[9 + len_a];
    DSD_FPRINTF(stderr, " SG: %d; KEY ID: %04X; ALG: %02X;\n  ", sg, key, alg);
    if (grg->apply && !p25_patch_prepare_grg_update(state, sg, grg->is_patch, grg->active, grg->ssn)) {
        return;
    }

    int count = p25p2_vpdu_harris_a4_wgid_count(msg_len);
    for (int wi = 0; wi < count && (10 + len_a + (wi * 2) + 1) < 24; wi++) {
        int wgid = (mac[10 + len_a + (wi * 2)] << 8) | mac[11 + len_a + (wi * 2)];
        DSD_FPRINTF(stderr, "WGID: %d; ", wgid);
        if (grg->apply && wgid != 0) {
            p25_patch_add_wgid(state, sg, wgid);
        }
    }
    if (grg->apply) {
        p25_patch_set_kas(state, sg, key, alg, grg->ssn);
    }
}

static void
p25p2_vpdu_handle_harris_a4_wuid(dsd_state* state, const unsigned long long int* mac, int len_a, int msg_len,
                                 const p25p2_vpdu_harris_grg_opts* grg) {
    int sg = (mac[5 + len_a] << 8) | mac[6 + len_a];
    int key = (mac[7 + len_a] << 8) | mac[8 + len_a];
    DSD_FPRINTF(stderr, "  SG: %d KEY ID: %04X", sg, key);
    if (grg->apply && !p25_patch_prepare_grg_update(state, sg, grg->is_patch, grg->active, grg->ssn)) {
        return;
    }

    int count = p25p2_vpdu_harris_a4_wuid_count(msg_len);
    for (int wi = 0; wi < count && (9 + len_a + (wi * 3) + 2) < 24; wi++) {
        int wuid = (mac[9 + len_a + (wi * 3)] << 16) | (mac[10 + len_a + (wi * 3)] << 8) | mac[11 + len_a + (wi * 3)];
        DSD_FPRINTF(stderr, " WUID: %d;", wuid);
        if (grg->apply && wuid != 0) {
            p25_patch_add_wuid(state, sg, (uint32_t)wuid);
        }
    }
    if (grg->apply) {
        p25_patch_set_kas(state, sg, key, -1, grg->ssn);
    }
}

static void
p25p2_vpdu_handle_harris_a4_grg(const p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    const unsigned long long int* mac = ctx->mac;
    const int len_a = ctx->len_a;
    const int len_b = ctx->len_b;
    int len_grg = mac[3 + len_a] & 0x3F;
    int msg_len = p25p2_vpdu_harris_a4_msg_len(len_b, len_grg);
    int tga = mac[4 + len_a] >> 5;
    int ssn = mac[4 + len_a] & 0x1F;
    p25p2_vpdu_harris_grg_opts grg = {
        .is_patch = ((tga & 0x4) == 0) ? 1 : 0,
        .active = (tga & 0x1) ? 1 : 0,
        .ssn = ssn,
        .apply = 0,
    };

    p25p2_vpdu_print_harris_a4_options(tga, ssn);
    grg.apply = p25p2_vpdu_network_table_writable(ctx, "patch");
    if ((tga & 0x2) == 2) {
        p25p2_vpdu_handle_harris_a4_wgid(state, mac, len_a, msg_len, &grg);
    } else {
        p25p2_vpdu_handle_harris_a4_wuid(state, mac, len_a, msg_len, &grg);
    }
}

static void
p25p2_vpdu_iter_block_37(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xB0 && MAC[2 + len_a] == 0xA4) //&& MAC[2+len_a] == 0xA4
    {
        p25p2_vpdu_handle_harris_a4_grg(ctx);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

/* The Registration Value of a Unit Registration Response (TIA-102.AABC-D §6.2.21.1). */
static void
p25p2_vpdu_print_registration_value(int rv) {
    switch (rv) {
        case 0: DSD_FPRINTF(stderr, " REG_ACCEPT;"); break;
        case 1: DSD_FPRINTF(stderr, " REG_FAIL;"); break;     // the RFSS was unable to verify the registration
        case 2: DSD_FPRINTF(stderr, " REG_DENY;"); break;     // not allowed at this location
        default: DSD_FPRINTF(stderr, " REG_REFUSED;"); break; // WUID invalid; may re-register after a user stimulus
    }
}

static void
p25p2_vpdu_iter_block_38(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xEC && !p25p2_vpdu_is_bridged_p1(ctx)) {
        /* Unit Registration Response - Extended (TIA-102.BBAD-A §3.47 Fig 110, length 13): octet 2 the length, octet 3
           reserved bits 7-2 and RV bits 1-0, Source SUID octets 4-10 (WACN, System ID, Source ID), Source Address (the
           assigned address) octets 11-13. */
        int res = (MAC[3 + len_a] >> 2) & 0x3F;
        int RV = (MAC[3 + len_a] >> 0) & 0x3;
        int uwacn = (MAC[4 + len_a] << 12) | (MAC[5 + len_a] << 4) | ((MAC[6 + len_a] & 0xF0) >> 4);
        int usys = ((MAC[6 + len_a] & 0xF) << 8) | MAC[7 + len_a];
        int sid = p25p2_vpdu_u24(MAC, 8 + len_a);
        int src = p25p2_vpdu_u24(MAC, 11 + len_a);
        DSD_FPRINTF(stderr, "\n Unit Registration Response - WACN: %05X; SYS: %03X; SRC_ID: %d SRC: %d", uwacn, usys,
                    sid, src);
        if (res) {
            DSD_FPRINTF(stderr, " RES: %d;", res);
        }
        p25p2_vpdu_print_registration_value(RV);
        const p25_home_id home = {(uint32_t)uwacn, (uint16_t)usys, (uint32_t)sid, 1U};
        if (RV == 0 && p25p2_vpdu_network_table_writable(ctx, "registration")) {
            p25_aff_register_assigned(state, (uint32_t)src, &home, (uint32_t)state->p2_wacn, (uint16_t)state->p2_sysid);
        }
        DSD_FPRINTF(stderr, " - Extended;");
        const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
        p25_ua_registration_response(&origin, RV, &home, (uint32_t)src);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_handle_location_registration_response(const p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int k = 1; // vPDU offset
    if (p25p2_vpdu_is_bridged_p1(ctx)) {
        k = 0; // TSBK offset
    }

    int res = (MAC[2 + len_a + k] >> 2) & 0x3F;
    int rv = MAC[2 + len_a + k] & 0x3;
    int group = (MAC[3 + len_a + k] << 8) | MAC[4 + len_a + k];
    int rfss = MAC[5 + len_a + k];
    int site = MAC[6 + len_a + k];
    int target = (MAC[7 + len_a + k] << 16) | (MAC[8 + len_a + k] << 8) | MAC[9 + len_a + k];

    DSD_FPRINTF(stderr, "\n Location Registration Response");
    DSD_FPRINTF(stderr, "\n  GROUP: %d RFSS: %03d SITE: %03d TARGET: %d", group, rfss, site, target);
    if (res != 0) {
        DSD_FPRINTF(stderr, " RES: %d;", res);
    }

    switch (rv) {
        case 0:
            DSD_FPRINTF(stderr, " REG_ACCEPT;");
            if (p25p2_vpdu_network_table_writable(ctx, "registration")) {
                p25_aff_register(state, (uint32_t)target);
                p25_ga_add(state, (uint32_t)target, (uint16_t)group);
            }
            break;
        case 1: DSD_FPRINTF(stderr, " REG_FAIL;"); break;
        case 2: DSD_FPRINTF(stderr, " REG_DENY;"); break;
        case 3: DSD_FPRINTF(stderr, " REG_REFUSED;"); break;
        default: break;
    }
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    p25_ua_location_registration_response(&origin, rv, (uint32_t)target, (uint16_t)group);
}

static void
p25p2_vpdu_iter_block_39(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x6B) {
        p25p2_vpdu_handle_location_registration_response(ctx);
    }

    if (MAC[1 + len_a] == 0x6C) {
        /*
    			Unit Registration Response TSBK
    			P25 PDU Payload
    				[07][6C][01][EC][72][70][EC][72][70][EC][00][00]
    				[00][00][00][00][00][00][00][00][00][00][00][00]
    			*/
        /* RV octet bits 5-4, then the 12-bit System ID, Source ID and Source Address (TIA-102.AABC-D §6.2.21.1;
           TIA-102.BBAD-A §3.47 Fig 109 one octet later, after the length octet). The abbreviated form is used when
           the unit's home WACN is this site's, so its SUID is this WACN, that System ID and the Source ID. */
        int k = 1; //vPDU is one octet higher than TSBK
        if (p25p2_vpdu_is_bridged_p1(ctx)) {
            k = 0;
        }
        int res = (MAC[2 + len_a + k] >> 6) & 0x3;
        int RV = (MAC[2 + len_a + k] >> 4) & 0x3;
        int usys = ((MAC[2 + len_a + k] & 0xF) << 8) | MAC[3 + len_a + k];
        int sid = (MAC[4 + len_a + k] << 16) | (MAC[5 + len_a + k] << 8) | MAC[6 + len_a + k];
        int src = (MAC[7 + len_a + k] << 16) | (MAC[8 + len_a + k] << 8) | MAC[9 + len_a + k];
        DSD_FPRINTF(stderr, "\n Unit Registration Response - SYS: %03X SRC_ID: %d SRC: %d", usys, sid, src);
        if (res) {
            DSD_FPRINTF(stderr, " RES: %d;", res);
        }
        p25p2_vpdu_print_registration_value(RV);
        const p25_home_id home = {(uint32_t)state->p2_wacn, (uint16_t)usys, (uint32_t)sid, 1U};
        if (RV == 0 && p25p2_vpdu_network_table_writable(ctx, "registration")) {
            p25_aff_register_assigned(state, (uint32_t)src, &home, (uint32_t)state->p2_wacn, (uint16_t)state->p2_sysid);
        }
        /* The abbreviated form's home WACN is the site's: a home system only once the site's WACN is known. */
        const p25_home_id row_home = {home.wacn, home.sys, home.id, (uint8_t)(state->p2_wacn != 0ULL)};
        const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
        p25_ua_registration_response(&origin, RV, &row_home, (uint32_t)src);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_40(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x6D) {
        /* Unit Registration Command. Phase 2 (TIA-102.BBAD-A §3.32 Fig 81, length 7): Target ID octets 2-4,
           Source Address octets 5-7. Phase 1 TSBK 0x2D (TIA-102.AABC-D §6.2.20): octets 2-3 reserved, Target ID 4-6,
           Source Address 7-9. */
        const int k = p25p2_vpdu_is_bridged_p1(ctx) ? 2 : 0;
        int tgt = p25p2_vpdu_u24(MAC, 2 + len_a + k);
        int src = p25p2_vpdu_u24(MAC, 5 + len_a + k);
        DSD_FPRINTF(stderr, "\n Unit Registration Command - TGT: %d; SRC: %d;", tgt, src);
        const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
        p25_ua_registration_command(&origin, (uint32_t)tgt);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_41(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x6F || MAC[1 + len_a] == 0xEF) {
        /* The SUID the deregistration was for (TIA-102.BBAD-A §3.48 Fig 111; TIA-102.AABC-D §6.2.22), never the local
           address its registration assigned: the entry that address keys goes only while it is still this SUID's. */
        int src = (MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        int uwacn = (MAC[3 + len_a] << 12) | (MAC[4 + len_a] << 4) | ((MAC[5 + len_a] & 0xF0) >> 4);
        int usys = ((MAC[5 + len_a] & 0xF) << 8) | MAC[6 + len_a];
        DSD_FPRINTF(stderr, "\n Unit Deregistration Acknowlegement - WACN: %05X; SYS: %03X; SRC: %d", uwacn, usys, src);
        if (MAC[1 + len_a] == 0xEF) {
            DSD_FPRINTF(stderr, " - Extended;");
        }
        const p25_home_id home = {(uint32_t)uwacn, (uint16_t)usys, (uint32_t)src, 1U};
        /* The address the registration held, read before its entry goes. */
        uint32_t assigned = 0U;
        (void)p25_aff_assigned_for_home(state, &home, (uint32_t)state->p2_wacn, (uint16_t)state->p2_sysid, &assigned);
        if (p25p2_vpdu_network_table_writable(ctx, "registration")) {
            (void)p25_aff_deregister_home(state, &home, (uint32_t)state->p2_wacn, (uint16_t)state->p2_sysid);
        }
        const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
        p25_ua_deregistration_ack(&origin, &home, assigned);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_43(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x72 || MAC[1 + len_a] == 0xF2) {
        DSD_FPRINTF(stderr, "\n Authentication FNE Response;");
        if (MAC[1 + len_a] == 0xF2) {
            DSD_FPRINTF(stderr, " - Extended;");
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

/* An own-system MAC Release in a voice channel PDU (p25p2_vpdu_iter_block_44()): slot @p eslot's call ends, and the
 * carrier is released after the voice channel's grace when the companion slot does not hold it. */
static void
p25p2_vpdu_apply_mac_release(const p25p2_vpdu_ctx* ctx, int eslot) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    const double mac_hold = p25p2_vpdu_cfg_mac_hold_s(0.75);
    const double voice_hold = p25p2_vpdu_cfg_voice_hold_s(0.75);
    const uint8_t released_slot = (uint8_t)(eslot & 1);

    dsd_p25p2_flush_partial_audio_slot(opts, state, released_slot);
    p25p2_vpdu_gate_slot_audio(state, eslot);
    p25_sm_emit_mac_release(opts, state, released_slot, dsd_decode_now_mono_s());
    // The rest of this PDU (a later voice user, a MAC_ACTIVE's own start) must not reopen the call it ended.
    state->p25_p2_pdu_released_slots |= (uint8_t)(1U << released_slot);
    p25_crypto_reset_slot(state, released_slot);
    p25p2_ess_b_forget_slot(state, released_slot);
    // The companion holds the carrier by its audio history here, and by what the trunk machine knows of it: its voice,
    // an assignment it waits on, a classification in flight (its ACTIVE held under lockout, no history meanwhile).
    const int other_audio = p25p2_vpdu_other_slot_audio_with_history(state, eslot, mac_hold, voice_hold)
                            || p25_sm_slot_holds_carrier(state, (eslot & 1) ^ 1);
    if (!other_audio) {
        (void)p25p2_vpdu_force_release_after_grace(opts, state, released_slot);
    }
}

static void
p25p2_vpdu_iter_block_44(p25p2_vpdu_ctx* ctx) {
    const dsd_state* state = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x31) {
        int uf = (MAC[2 + len_a] >> 7) & 1;
        int ca = (MAC[2 + len_a] >> 6) & 1;
        int resr1 = MAC[2 + len_a] & 0x1F;
        int add = (MAC[3 + len_a] << 16) | (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        int resr2 = MAC[6 + len_a] >> 4;
        int cc = ((MAC[6 + len_a] & 0xF) << 8) | MAC[7 + len_a];

        DSD_FPRINTF(stderr, "\n MAC Release:  ");
        DSD_FPRINTF(stderr, uf ? "Forced; " : "Unforced; ");
        DSD_FPRINTF(stderr, ca ? "Audio Preemption; " : "Call Preemption; ");
        DSD_FPRINTF(stderr, "RES1: %d; ", resr1);
        DSD_FPRINTF(stderr, "RES2: %d; ", resr2);
        DSD_FPRINTF(stderr, "TGT: %d; ", add);
        DSD_FPRINTF(stderr, "CC: %03X; ", cc);

        // A MAC Release belongs to a voice channel's MAC_IDLE, MAC_ACTIVE or MAC_HANGTIME (TIA-102.BBAD-A: the outbound
        // SACCH of a voice channel): one in a MAC_SIGNAL, the LCCH's only PDU included, does nothing. One from another
        // system (p25p2_mac_color_code_foreign()) does nothing either; the rest of its PDU is judged on its own.
        if (ctx->pdu_type == P25_MAC_PDU_SIGNAL) {
            DSD_FPRINTF(stderr, "(not in a voice channel PDU) ");
        } else if (p25p2_mac_color_code_foreign(state, cc)) {
            DSD_FPRINTF(stderr, "(other system) ");
        } else {
            p25p2_vpdu_apply_mac_release(ctx, slot);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_45(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x1 || MAC[1 + len_a] == 0x21) {
        int svc = MAC[2 + len_a];
        int gr = (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        /* The source address is the talker's working address on this system, in the extended form (0x21) too; the
           SUID after it is the radio's home identity, recorded on the call apart from the source (issue #800). */
        int src = (MAC[5 + len_a] << 16) | (MAC[6 + len_a] << 8) | MAC[7 + len_a];
        dsd_call_source_home home = {0};
        int slot_idx = slot & 1;

        DSD_FPRINTF(stderr, "\n VCH %d - TG: %d; SRC: %d; ", slot + 1, gr, src);
        if (MAC[1 + len_a] == 0x21) {
            p25p2_vpdu_print_source_suid(MAC, 8 + len_a);
            p25p2_vpdu_source_home(MAC, 8 + len_a, &home);
        }

        p25p2_vpdu_print_svc_with_slot_state(opts, state, slot_idx, svc, /*set_packet_bit*/ 0);
        DSD_FPRINTF(stderr, " Group Voice");
        const int tracked_voice = p25p2_vpdu_observe_voice(ctx, slot, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)(uint32_t)gr,
                                                           (uint64_t)(uint32_t)src, &home, svc, /*regroup*/ 0);
        if (tracked_voice) {
            state->p25_p2_last_mac_active[slot] = dsd_decode_time();
            p25p2_vpdu_store_slot_svc(state, slot, svc);
        }
        DSD_FPRINTF(stderr, (MAC[1 + len_a] == 0x21) ? " - Extended " : " - Abbreviated ");

        if (p25p2_vpdu_voice_enc_fallback_due(ctx, tracked_voice, svc)) {
            p25p2_vpdu_handle_group_voice_enc_fallback(opts, state, slot, gr);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_46(p25p2_vpdu_ctx* ctx) {
    dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x2 || MAC[1 + len_a] == 0x22) {
        int svc = MAC[2 + len_a];
        int gr = (MAC[3 + len_a] << 16) | (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        /* As the group form: the working source address names the talker; the extended form's SUID is its home
           identity, recorded on the call apart from the source. */
        int src = (MAC[6 + len_a] << 16) | (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        dsd_call_source_home home = {0};

        DSD_FPRINTF(stderr, "\n VCH %d - TGT: %d; SRC %d; ", slot + 1, gr, src);
        if (MAC[1 + len_a] == 0x22) {
            p25p2_vpdu_print_source_suid(MAC, 9 + len_a);
            p25p2_vpdu_source_home(MAC, 9 + len_a, &home);
        }

        p25p2_vpdu_print_svc_no_state(opts, svc);
        DSD_FPRINTF(stderr, " Unit to Unit Voice");
        const int tracked_voice =
            p25p2_vpdu_observe_voice(ctx, slot, DSD_CALL_KIND_PRIVATE_VOICE, (uint64_t)(uint32_t)gr,
                                     (uint64_t)(uint32_t)src, &home, svc, /*regroup*/ 0);
        if (tracked_voice) {
            state->p25_p2_last_mac_active[slot] = dsd_decode_time();
            p25p2_vpdu_store_slot_svc(state, slot, svc);
        }

        if (p25p2_vpdu_voice_enc_fallback_due(ctx, tracked_voice, svc)) {
            p25_sm_emit_crypto_pending(opts, state, slot & 1);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

/* Only a network status that passed its CRC reaches here (p25p2_vpdu_system_tables_writable()). */
static void
p25p2_vpdu_apply_nsb_identity(dsd_state* state, int lwacn, int lsysid, int lcolorcode) {
    if (!state || (lwacn == 0 && lsysid == 0)) {
        return;
    }
    if (state->p2_hardset == 0
        && p25_update_system_identity(state, (unsigned long long)lwacn, (unsigned long long)lsysid)) {
        if (state->p2_cc != (unsigned long long)lcolorcode) {
            dsd_state_forget_p2_proof(state);
        }
        state->p2_cc = lcolorcode;
    }
    // A broadcast that passed its CRC naming the descrambler's NAC proves it on this carrier (issue #575).
    if (state->p2_cc == (unsigned long long)lcolorcode) {
        state->p2_cc_verified = 1U;
    }
    /* Whatever the seed: the NAC it carries is this carrier's (issue #802 B8). A hand-set seed (p2_hardset) stays the
       descrambler's, unproven while the broadcast names another NAC, and a Phase 2 call reads the broadcast's. Noted
       here too, so a seed change above never leaves the record cleared while the rest of the broadcast is handled;
       the caller notes it again for a broadcast whose control channel update was not taken, and a repeat is no new
       value. */
    (void)p25_search_note_proven_nac(state, (unsigned long long)lcolorcode);
}

static void
p25p2_vpdu_note_nsb_system_tdma(dsd_state* state) {
    if (state) {
        state->p25_sys_is_tdma = 1; // system carries Phase 2 voice (TDMA present)
    }
}

static void
p25p2_vpdu_accept_nsb_cc(const dsd_opts* opts, dsd_state* state, int lwacn, int lsysid, int lcolorcode, int seed_lcn0,
                         long previous_cc_hz, const char* reason) {
    const long neigh[1] = {state->p25_cc_freq};
    p25_cc_record_neighbor_frequencies(opts, state, neigh, 1);
    p25p2_vpdu_note_nsb_system_tdma(state);
    /* The broadcast names the control channel, not its access method: one heard on a TDMA voice channel's SACCH or
       FACCH may name an FDMA control channel (a site with an FDMA control channel may carry TDMA traffic channels,
       TIA-102.BBAC-A §2). Only an LCCH, a TDMA control channel itself, proves it (as p25_trunk_sm.c's CC seed), and
       only of the carrier it is heard on: one naming another carrier, or heard while a voice channel is followed,
       writes nothing (p25_sm_note_lcch_cc_tdma()). */
    if (state->p2_is_lcch == 1) {
        (void)p25_sm_note_lcch_cc_tdma(opts, state, state->p25_cc_freq, previous_cc_hz, reason);
    }

    // Only update system identity and potentially reset IDEN tables when values
    // are sane (non-zero) and we have a valid frequency mapping.
    p25p2_vpdu_apply_nsb_identity(state, lwacn, lsysid, lcolorcode);

    if (seed_lcn0 && !dsd_state_trunk_lcn_user_list_present(opts, state)
        && (state->trunk_lcn_freq[0] == 0 || state->trunk_lcn_freq[0] != state->p25_cc_freq)) {
        (void)dsd_state_trunk_lcn_freq_write(state, 0, state->p25_cc_freq);
    }
    p25_confirm_idens_for_current_site(state);
}

static void
p25p2_vpdu_log_rejected_nsb_cc(const char* label, long freq, int channel) {
    if (freq > 0) {
        DSD_FPRINTF(stderr, "\n  %s: ignoring CC update while voice-tuned (freq=%ld)", label, freq);
    } else {
        DSD_FPRINTF(stderr, "\n  %s: ignoring invalid channel->freq (CHAN-T=%04X)", label, channel);
    }
}

static void
p25p2_vpdu_iter_block_47(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x7B) {
        int lra = MAC[2 + len_a];
        int lwacn = (MAC[3 + len_a] << 12) | (MAC[4 + len_a] << 4) | ((MAC[5 + len_a] & 0xF0) >> 4);
        int lsysid = ((MAC[5 + len_a] & 0xF) << 8) | MAC[6 + len_a];
        int channel = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int sysclass = MAC[9 + len_a];
        int lcolorcode = ((MAC[10 + len_a] & 0xF) << 8) | MAC[11 + len_a];
        UNUSED(sysclass);
        DSD_FPRINTF(stderr, "\n Network Status Broadcast - Abbreviated \n");
        DSD_FPRINTF(stderr, "  LRA [%02X] WACN [%05X] SYSID [%03X] NAC [%03X] CHAN-T [%04X]", lra, lwacn, lsysid,
                    lcolorcode, channel);
        long int cc_freq = p25p2_vpdu_channel_freq(ctx, channel);
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            /* The checked broadcast names the system the patch table belongs to, whatever the seed or the tuning gate
               below. */
            (void)dsd_p25_patch_note_system(state, (uint32_t)lwacn, (uint16_t)lsysid);
            p25p2_vpdu_note_nsb_system_tdma(state);
            const long previous_cc_hz = state->p25_cc_freq;
            int accepted_cc = p25_cc_update_primary_from_network_status(opts, state, cc_freq);
            const int cc_metadata_allowed = accepted_cc || !p25_cc_update_is_voice_tuned(opts);
            if (cc_metadata_allowed) {
                p25p2_vpdu_apply_nsb_identity(state, lwacn, lsysid, lcolorcode);
                p25_store_site_lra(state, (uint8_t)lra);
            }
            if (accepted_cc) {
                p25p2_vpdu_accept_nsb_cc(opts, state, lwacn, lsysid, lcolorcode, 1, previous_cc_hz, "lcch-nsb");
            } else {
                p25p2_vpdu_log_rejected_nsb_cc("P25 NSB", cc_freq, channel);
            }
            /* The NAC first: another NAC drops the old system's parts, not this broadcast's. It proves this carrier's
               NAC whether or not the control channel update above was taken (a followed voice channel's broadcast),
               whatever seed is configured (issue #802 B8). */
            p25_search_note_network_nac(state, (uint16_t)lcolorcode);
            (void)p25_search_note_proven_nac(state, (unsigned long long)lcolorcode);
            p25_search_note_network(state, (uint32_t)lwacn, (uint16_t)lsysid, (uint8_t)lra);
            p25_search_note_p25p2_code(state, (uint32_t)lwacn, (uint16_t)lsysid, (uint16_t)lcolorcode,
                                       DSD_P25P2_CODE_P2_NETWORK);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_48(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xFB) {
        int lra = MAC[2 + len_a];
        int lwacn = (MAC[3 + len_a] << 12) | (MAC[4 + len_a] << 4) | ((MAC[5 + len_a] & 0xF0) >> 4);
        int lsysid = ((MAC[5 + len_a] & 0xF) << 8) | MAC[6 + len_a];
        int channelt = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int channelr = (MAC[9 + len_a] << 8) | MAC[10 + len_a];
        int sysclass = MAC[11 + len_a]; /* TIA-102.BBAD-A Fig. 68: after CHAN-R */
        int lcolorcode = ((MAC[12 + len_a] & 0xF) << 8) | MAC[13 + len_a];
        DSD_FPRINTF(stderr, "\n Network Status Broadcast - Extended \n");
        DSD_FPRINTF(stderr, "  LRA [%02X] WACN [%05X] SYSID [%03X] NAC [%03X] CHAN-T [%04X] CHAN-R [%04X] SSC [%02X]",
                    lra, lwacn, lsysid, lcolorcode, channelt, channelr, sysclass);
        long int nf1 = p25p2_vpdu_channel_freq(ctx, channelt);
        (void)p25p2_vpdu_channel_freq(ctx, channelr);
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            /* The checked broadcast names the system the patch table belongs to, whatever the seed or the tuning gate
               below. */
            (void)dsd_p25_patch_note_system(state, (uint32_t)lwacn, (uint16_t)lsysid);
            p25p2_vpdu_note_nsb_system_tdma(state);
            const long previous_cc_hz = state->p25_cc_freq;
            int accepted_cc = p25_cc_update_primary_from_network_status(opts, state, nf1);
            const int cc_metadata_allowed = accepted_cc || !p25_cc_update_is_voice_tuned(opts);
            if (cc_metadata_allowed) {
                p25p2_vpdu_apply_nsb_identity(state, lwacn, lsysid, lcolorcode);
                p25_store_site_lra(state, (uint8_t)lra);
            }
            if (accepted_cc) {
                p25p2_vpdu_accept_nsb_cc(opts, state, lwacn, lsysid, lcolorcode, 0, previous_cc_hz, "lcch-nsb-ext");
            } else {
                p25p2_vpdu_log_rejected_nsb_cc("P25 NSB-EXT", nf1, channelt);
            }
            /* The NAC first: another NAC drops the old system's parts, not this broadcast's. It proves this carrier's
               NAC whether or not the control channel update above was taken (a followed voice channel's broadcast),
               whatever seed is configured (issue #802 B8). */
            p25_search_note_network_nac(state, (uint16_t)lcolorcode);
            (void)p25_search_note_proven_nac(state, (unsigned long long)lcolorcode);
            p25_search_note_network(state, (uint32_t)lwacn, (uint16_t)lsysid, (uint8_t)lra);
            p25_search_note_p25p2_code(state, (uint32_t)lwacn, (uint16_t)lsysid, (uint16_t)lcolorcode,
                                       DSD_P25P2_CODE_P2_NETWORK);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_49(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x7C || (MAC[1 + len_a] == 0x7E && p25p2_vpdu_is_bridged_p1(ctx))) {
        /*
         * Preserve the current conflict split: bridged P1 TSBK 0x3E (MAC
         * 0x7E) is adjacency/uncoordinated band plan, while bridged 0x3F
         * (0x7F) is Protection Parameter Update. Older AABC-B tables conflict
         * with newer SDRTrunk/observed behavior; change only with current
         * AABC-E text or captures. The Adjacent Status Broadcast itself, the
         * Phase 2 0x7C and the TSBK 0x3C bridged as 0x7C, carries the
         * neighbor's System ID after the C/F/V/A flags (TIA-102.AABC-D Fig.
         * 6.2.2-1, TIA-102.BBAD-A 3.18); the bridged 0x7E is read without one,
         * as before.
         */
        int uncoordinated = (MAC[1 + len_a] == 0x7E);
        int lra = MAC[2 + len_a];
        int cfva = MAC[3 + len_a] >> 4;
        int lsysid = uncoordinated ? 0 : (((MAC[3 + len_a] & 0xF) << 8) | MAC[4 + len_a]);
        int rfssid = MAC[5 + len_a];
        int siteid = MAC[6 + len_a];
        int channelt = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int sysclass = MAC[9 + len_a];
        DSD_FPRINTF(stderr, "\n Adjacent Status Broadcast%s - Abbreviated\n",
                    uncoordinated ? " Uncoordinated Band Plan" : "");
        DSD_FPRINTF(stderr, "  LRA [%02X] RFSS[%03d] SITE [%03d] SYSID [%03X] CHAN-T [%04X] SSC [%02X]\n  ", lra,
                    rfssid, siteid, lsysid, channelt, sysclass);
        if (cfva & 0x8) {
            DSD_FPRINTF(stderr, " Conventional");
        }
        if (cfva & 0x4) {
            DSD_FPRINTF(stderr, " Failure Condition");
        }
        if (cfva & 0x2) {
            DSD_FPRINTF(stderr, " Up to Date (Correct)");
        } else {
            DSD_FPRINTF(stderr, " Last Known");
        }
        if (cfva & 0x1) {
            DSD_FPRINTF(stderr, " Valid RFSS Connection Active");
        }
        const p25_neighbor_channel_announcement_t announcement = {
            .channel = (uint16_t)channelt,
            .sysid = (uint16_t)lsysid,
            .rfss = (uint8_t)rfssid,
            .site = (uint8_t)siteid,
            .lra = (uint8_t)lra,
            .cfva = (uint8_t)cfva,
            .lra_valid = 1U,
            .cfva_valid = 1U,
        };
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            (void)p25_announce_neighbor_channel(opts, state, &announcement);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_50(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xFC) {
        int lra = MAC[2 + len_a];
        int cfva = MAC[3 + len_a] >> 4;
        int lsysid = ((MAC[3 + len_a] & 0xF) << 8) | MAC[4 + len_a];
        int rfssid = MAC[5 + len_a];
        int siteid = MAC[6 + len_a];
        int channelt = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int channelr = (MAC[9 + len_a] << 8) | MAC[10 + len_a];
        int sysclass = MAC[11 + len_a]; //need to re-check this
        DSD_FPRINTF(stderr, "\n Adjacent Status Broadcast - Extended\n");
        DSD_FPRINTF(stderr,
                    "  LRA [%02X] RFSS[%03d] SITE [%03d] SYSID [%03X] CHAN-T [%04X] CHAN-R [%04X] SSC [%02X]\n  ", lra,
                    rfssid, siteid, lsysid, channelt, channelr, sysclass);
        if (cfva & 0x8) {
            DSD_FPRINTF(stderr, " Conventional");
        }
        if (cfva & 0x4) {
            DSD_FPRINTF(stderr, " Failure Condition");
        }
        if (cfva & 0x2) {
            DSD_FPRINTF(stderr, " Up to Date (Correct)");
        } else {
            DSD_FPRINTF(stderr, " Last Known");
        }
        if (cfva & 0x1) {
            DSD_FPRINTF(stderr, " Valid RFSS Connection Active");
        }
        (void)p25p2_vpdu_broadcast_freq(ctx, channelr);
        const p25_neighbor_channel_announcement_t announcement = {
            .channel = (uint16_t)channelt,
            .sysid = (uint16_t)lsysid,
            .rfss = (uint8_t)rfssid,
            .site = (uint8_t)siteid,
            .lra = (uint8_t)lra,
            .cfva = (uint8_t)cfva,
            .lra_valid = 1U,
            .cfva_valid = 1U,
        };
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            (void)p25_announce_neighbor_channel(opts, state, &announcement);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_51(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0xFE) {
        /* TIA-102.BBAD-A Figure 55: octet 2 is Reserved and Length (15), so the LRA is octet 3 (issue #1136). */
        int lra = MAC[3 + len_a];
        int cfva = MAC[4 + len_a] >> 4;
        int lsysid = ((MAC[4 + len_a] & 0xF) << 8) | MAC[5 + len_a];
        int rfssid = MAC[6 + len_a];
        int siteid = MAC[7 + len_a];
        int channelt = (MAC[8 + len_a] << 8) | MAC[9 + len_a];
        int channelr = (MAC[10 + len_a] << 8) | MAC[11 + len_a];
        int sysclass = MAC[12 + len_a];
        int lwacn = (MAC[13 + len_a] << 12) | (MAC[14 + len_a] << 4) | ((MAC[15 + len_a] & 0xF0) >> 4);
        DSD_FPRINTF(stderr, "\n Adjacent Status Broadcast - Extended Explicit\n");
        DSD_FPRINTF(stderr,
                    "  LRA [%02X] RFSS[%03d] SITE [%03d] SYSID [%03X] CHAN-T [%04X] CHAN-R [%04X] SSC [%02X] WACN "
                    "[%05X]\n  ",
                    lra, rfssid, siteid, lsysid, channelt, channelr, sysclass, lwacn);
        if (cfva & 0x8) {
            DSD_FPRINTF(stderr, " Conventional");
        }
        if (cfva & 0x4) {
            DSD_FPRINTF(stderr, " Failure Condition");
        }
        if (cfva & 0x2) {
            DSD_FPRINTF(stderr, " Up to Date (Correct)");
        } else {
            DSD_FPRINTF(stderr, " Last Known");
        }
        if (cfva & 0x1) {
            DSD_FPRINTF(stderr, " Valid RFSS Connection Active");
        }
        (void)p25p2_vpdu_broadcast_freq(ctx, channelr);
        const p25_neighbor_channel_announcement_t announcement = {
            .channel = (uint16_t)channelt,
            .wacn = (uint32_t)lwacn,
            .sysid = (uint16_t)lsysid,
            .rfss = (uint8_t)rfssid,
            .site = (uint8_t)siteid,
            .lra = (uint8_t)lra,
            .cfva = (uint8_t)cfva,
            .wacn_valid = 1U,
            .lra_valid = 1U,
            .cfva_valid = 1U,
        };
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            (void)p25_announce_neighbor_channel(opts, state, &announcement);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_52(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x68) {
        int k = 1; // vPDU offset
        if (p25p2_vpdu_is_bridged_p1(ctx)) {
            k = 0; // TSBK offset
        }
        int lg = (MAC[2 + len_a + k] >> 7) & 0x1;
        int gav = MAC[2 + len_a + k] & 0x3;
        int aga = (MAC[3 + len_a + k] << 8) | MAC[4 + len_a + k];
        int ga = (MAC[5 + len_a + k] << 8) | MAC[6 + len_a + k];
        int ta = (MAC[7 + len_a + k] << 16) | (MAC[8 + len_a + k] << 8) | MAC[9 + len_a + k];
        DSD_FPRINTF(stderr, "\n Group Affiliation Response");
        DSD_FPRINTF(stderr, "\n  LG: %d GAV: %d AGA: %d GA: %d TA: %d", lg, gav, aga, ga, ta);
        // Track RID affiliation (TA is the target address / unit ID)
        if (gav == 0 && p25p2_vpdu_network_table_writable(ctx, "affiliation")) { // Accepted
            p25_aff_register(state, (uint32_t)ta);
            // Also track group affiliation (RID -> TG mapping)
            p25_ga_add(state, (uint32_t)ta, (uint32_t)ga);
        }
        const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
        p25_ua_group_affiliation_response(&origin, gav, (uint32_t)ta, (uint16_t)ga);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_53(p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts VPDU_MAYBE_UNUSED = ctx->opts;
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x64) {
        uint8_t class_id = (uint8_t)MAC[2 + len_a];
        uint8_t operand = (uint8_t)MAC[3 + len_a];
        uint32_t argument = (uint32_t)((MAC[4 + len_a] << 16) | (MAC[5 + len_a] << 8) | MAC[6 + len_a]);
        uint32_t target = (uint32_t)((MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a]);

        DSD_FPRINTF(stderr, "\n Extended Function Command - Abbreviated");
        DSD_FPRINTF(stderr, "\n  Class: %02X Operand: %02X Arg/Src: %06X Target: %u", class_id, operand, argument,
                    target);
        if (class_id == 0) {
            DSD_FPRINTF(stderr, " %s", p25_extended_function_class0_label(operand));
        } else {
            DSD_FPRINTF(stderr, " Other Command");
        }
        DSD_FPRINTF(stderr, ";");
        const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
        const p25_ua_ext_function function = {class_id, operand, argument, target, NULL};
        p25_ua_extended_function(&origin, &function);
    }

    /* The TSBK form alone: Phase 2 sends this message as 0xE9 and defines no 0x69. */
    if (MAC[1 + len_a] == 0x69 && p25p2_vpdu_is_bridged_p1(ctx)) {
        int rfssid = MAC[2 + len_a];
        int siteid = MAC[3 + len_a];
        int channelt = (MAC[4 + len_a] << 8) | MAC[5 + len_a];
        /* The TSBK form has a reserved octet 6 that the MAC form (0xE9) lacks (TIA-102.AABC-D Fig. 6.2.28-1). */
        int channelr = (MAC[7 + len_a] << 8) | MAC[8 + len_a];
        int sysclass = MAC[9 + len_a];
        DSD_FPRINTF(stderr, "\n Secondary Control Channel Broadcast - Explicit (from P1 TSBK)\n");
        DSD_FPRINTF(stderr, "  RFSS [%03d] SITE ID [%03d] CHAN-T [%04X] CHAN-R [%04X] SSC [%02X]", rfssid, siteid,
                    channelt, channelr, sysclass);
        /* For the LCN fallback below; the announcement reports a channel that does not resolve, once. */
        long int sccf = p25p2_vpdu_broadcast_freq(ctx, channelt);
        (void)p25p2_vpdu_broadcast_freq(ctx, channelr);
        if (p25p2_vpdu_system_tables_writable(ctx)) {
            // Add to CC candidate list for hunting
            if (sccf > 0) {
                p25p2_seed_secondary_lcn_fallback(opts, state, rfssid, siteid, &sccf, 1);
            }
            (void)p25_announce_secondary_cc_channel(opts, state, (uint16_t)channelt, (uint8_t)rfssid, (uint8_t)siteid,
                                                    (uint8_t)sysclass);
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_54(p25p2_vpdu_ctx* ctx) {
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x30 && MAC[2 + len_a] != 0xA4 && MAC[2 + len_a] != 0x90) {
        // Exclude MFID messages (0xA4 = Harris, 0x90 = Moto) which use same opcode
        int ta = (MAC[2 + len_a] << 16) | (MAC[3 + len_a] << 8) | MAC[4 + len_a];
        int rf = (MAC[5 + len_a] >> 4) & 0xF;
        int ber = MAC[5 + len_a] & 0xF;
        DSD_FPRINTF(stderr, "\n Power Control Signal Quality");
        DSD_FPRINTF(stderr, "\n  Target Address: %d RF: 0x%X BER: 0x%X", ta, rf, ber);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_55(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x7F && p25p2_vpdu_is_bridged_p1(ctx)) {
        int algid = (int)MAC[4 + len_a];
        int kid = (int)((MAC[5 + len_a] << 8) | MAC[6 + len_a]);
        int target = (int)((MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a]);

        const char* alg_name = p25_algid_name((uint8_t)algid);

        DSD_FPRINTF(stderr, "%s", KYEL);
        DSD_FPRINTF(stderr, "\n Protection Parameter Update");
        DSD_FPRINTF(stderr, "\n  ALGID [%02X]", algid);
        if (alg_name) {
            DSD_FPRINTF(stderr, " (%s)", alg_name);
        }
        DSD_FPRINTF(stderr, " KID [%04X]", kid);
        DSD_FPRINTF(stderr, " Target [%d]", target);
        DSD_FPRINTF(stderr, "%s", KNRM);

        if (p25p2_vpdu_system_tables_writable(ctx)) {
            state->p25_prot_algid = (uint8_t)algid;
            state->p25_prot_kid = (uint16_t)kid;
            state->p25_prot_valid = 1;
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static int
p25p2_vpdu_lto_offset_minutes(int valid, int sign, int magnitude) {
    if (!valid) {
        return 0;
    }
    return sign ? -magnitude : magnitude;
}

/* A Time and Date Announcement's fields (0x75): which parts are valid, the local date and time, and the local time
   offset's sign and magnitude in minutes. */
typedef struct {
    int vd, vt, vl;
    int year, month, day;
    int hours, minutes, seconds;
    int lto_sign, lto_mag;
} p25p2_vpdu_time_fields;

static void
p25p2_vpdu_parse_time(const unsigned long long int* MAC, int len_a, int bridged_p1, p25p2_vpdu_time_fields* f) {
    DSD_MEMSET(f, 0, sizeof(*f));
    f->vd = (int)p25_mac_get_bits(MAC, len_a, 8, 1);
    f->vt = (int)p25_mac_get_bits(MAC, len_a, 9, 1);
    f->vl = (int)p25_mac_get_bits(MAC, len_a, 10, 1);
    if (f->vd) {
        f->month = (int)p25_mac_get_bits(MAC, len_a, 24, 4);
        f->day = (int)p25_mac_get_bits(MAC, len_a, 28, 5);
        f->year = (int)p25_mac_get_bits(MAC, len_a, 33, 13);
    }
    if (f->vt) {
        f->hours = (int)p25_mac_get_bits(MAC, len_a, 48, 5);
        f->minutes = (int)p25_mac_get_bits(MAC, len_a, 53, 6);
        f->seconds = (int)p25_mac_get_bits(MAC, len_a, 59, 6);
    }
    if (f->vl) {
        if (bridged_p1) {
            int raw_lto = (int)p25_mac_get_bits(MAC, len_a, 12, 12);
            f->lto_sign = (raw_lto >> 11) & 0x1;
            f->lto_mag = raw_lto & 0x7FF;
        } else {
            f->lto_sign = (int)p25_mac_get_bits(MAC, len_a, 11, 1);
            f->lto_mag = (int)p25_mac_get_bits(MAC, len_a, 12, 12);
        }
    }
}

static void
p25p2_vpdu_print_time(const p25p2_vpdu_time_fields* f) {
    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, "\n Time and Date Announcement");
    DSD_FPRINTF(stderr, "\n  ");
    if (f->vd) {
        DSD_FPRINTF(stderr, "%04d-%02d-%02d ", f->year, f->month, f->day);
    }
    if (f->vt) {
        DSD_FPRINTF(stderr, "%02d:%02d:%02d ", f->hours, f->minutes, f->seconds);
    }
    if (f->vl) {
        int lto_total_minutes = f->lto_mag;
        int lto_hours = lto_total_minutes / 60;
        int lto_mins = lto_total_minutes % 60;
        DSD_FPRINTF(stderr, "UTC%c%02d:%02d", f->lto_sign ? '-' : '+', lto_hours, lto_mins);
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
p25p2_vpdu_iter_block_56(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x75) {
        p25p2_vpdu_time_fields f;
        p25p2_vpdu_parse_time(MAC, len_a, p25p2_vpdu_is_bridged_p1(ctx), &f);
        p25p2_vpdu_print_time(&f);

        const int offset_minutes = p25p2_vpdu_lto_offset_minutes(f.vl, f.lto_sign, f.lto_mag);
        const int writable = p25p2_vpdu_system_tables_writable(ctx);

        // Store UTC time_t if both date and time are valid.
        if (writable && f.vd && f.vt) {
            time_t t =
                p25_utc_time_from_local_fields(f.year, f.month, f.day, f.hours, f.minutes, f.seconds, offset_minutes);
            if (t != (time_t)-1) {
                state->p25_sys_time = t;
                state->p25_sys_time_valid = 1;
            }
        }

        if (writable && f.vl) {
            state->p25_sys_time_offset = (int16_t)offset_minutes;
            state->p25_sys_time_offset_valid = 1;
        }
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_iter_block_57(p25p2_vpdu_ctx* ctx) {
    dsd_state* state VPDU_MAYBE_UNUSED = ctx->state;
    int type = ctx->type;
    const unsigned long long int* MAC = ctx->mac;
    struct p25p2_mac_result mac_res VPDU_MAYBE_UNUSED = *ctx->mac_res;
    int len_a VPDU_MAYBE_UNUSED = ctx->len_a;
    int len_b = ctx->len_b;
    int len_c VPDU_MAYBE_UNUSED = ctx->len_c;
    int slot VPDU_MAYBE_UNUSED = ctx->slot;
    int i = ctx->iter_idx;
    UNUSED4(type, mac_res, len_c, slot);

    if (MAC[1 + len_a] == 0x61 || MAC[1 + len_a] == 0x67) {
        int is_deny = (MAC[1 + len_a] == 0x67);
        int has_addl_info = ((MAC[2 + len_a] & 0x80) != 0);
        int svc_type = (int)(MAC[2 + len_a] & 0x3F);
        int reason_code = (int)MAC[3 + len_a];
        int addl_info = (int)((MAC[4 + len_a] << 16) | (MAC[5 + len_a] << 8) | MAC[6 + len_a]);
        int target_addr = (int)((MAC[7 + len_a] << 16) | (MAC[8 + len_a] << 8) | MAC[9 + len_a]);

        const char* reason_str =
            dsd_ua_reason_text(is_deny ? DSD_UA_REASON_P25_DENY : DSD_UA_REASON_P25_QUEUED, (uint16_t)reason_code);

        DSD_FPRINTF(stderr, "\n %s Response", is_deny ? "Deny" : "Queued");
        DSD_FPRINTF(stderr, "\n  SVC [%02X] Reason [%s]", svc_type, reason_str);
        if (has_addl_info) {
            DSD_FPRINTF(stderr, " Addl [%06X]", addl_info);
        }
        DSD_FPRINTF(stderr, " Target [%d]", target_addr);

        if (has_addl_info) {
            p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target_addr, 0U, 0U, 0,
                                         (uint16_t)svc_type, "%s Target: %d Reason: %s Info: %06X; ",
                                         is_deny ? "DENY" : "QUEUED", target_addr, reason_str, addl_info);
        } else {
            p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target_addr, 0U, 0U, 0,
                                         (uint16_t)svc_type, "%s Target: %d Reason: %s; ", is_deny ? "DENY" : "QUEUED",
                                         target_addr, reason_str);
        }

        p25p2_vpdu_count_response(ctx, is_deny);
        const p25_ua_response response = {(uint8_t)is_deny,       (uint8_t)svc_type,   (uint8_t)reason_code,
                                          (uint8_t)has_addl_info, (uint32_t)addl_info, (uint32_t)target_addr};
        const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
        p25_ua_deny_queued(&origin, &response);
    }

    if (len_b < 0) {
        goto BLOCK_END;
    }
BLOCK_END:
    VPDU_LABEL_UNUSED;

    ctx->len_b = len_b;
    ctx->iter_idx = i;
}

static void
p25p2_vpdu_handle_group_voice_service_request(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int svc = (int)MAC[2 + len_a];
    int group = p25p2_vpdu_u16(MAC, 3 + len_a);
    int source = p25p2_vpdu_u24(MAC, 5 + len_a);

    DSD_FPRINTF(stderr, "\n Group Voice Service Request");
    DSD_FPRINTF(stderr, "\n  SVC [%02X] Group [%d][%04X] Source [%d]", svc, group, group, source);
    p25p2_vpdu_print_svc_no_state(ctx->opts, svc);
    p25p2_vpdu_print_target_label(ctx->state, DSD_CALL_KIND_GROUP_VOICE, (uint32_t)group);
    if (source != 0 && group != 0 && p25p2_vpdu_network_table_writable(ctx, "affiliation")) {
        p25_ga_add(ctx->state, (uint32_t)source, (uint16_t)group);
    }
}

static void
p25p2_vpdu_handle_unit_to_unit_answer_request(const p25p2_vpdu_ctx* ctx, int opcode) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int svc = (int)MAC[2 + len_a];
    int target = p25p2_vpdu_u24(MAC, 3 + len_a);

    DSD_FPRINTF(stderr, "\n Unit-to-Unit Answer Request");
    p25_ua_unit caller;
    if (p25p2_vpdu_is_bridged_p1(ctx)) {
        /* Phase 1 TSBK 0x05 (TIA-102.AABC-D §4.2.4.1 Fig 4.2.4-1): Service Options octet 2, octet 3 reserved, Target
           Address octets 4-6, Source ID octets 7-9. Phase 2 0x45 has no reserved octet (TIA-102.BBAD-A §3.10 Fig 36). */
        int source = p25p2_vpdu_u24(MAC, 7 + len_a);
        target = p25p2_vpdu_u24(MAC, 4 + len_a);
        caller = p25p2_vpdu_ua_unit((uint32_t)source);
        DSD_FPRINTF(stderr, " - Abbreviated");
        DSD_FPRINTF(stderr, "\n  SVC [%02X] Target [%d] Source [%d]", svc, target, source);
    } else if (opcode == 0xC5) {
        int src_wacn = p25p2_vpdu_fqid_wacn(MAC, 6 + len_a);
        int src_sys = p25p2_vpdu_fqid_sysid(MAC, 6 + len_a);
        int source = p25p2_vpdu_u24(MAC, 10 + len_a);
        caller = p25p2_vpdu_ua_fq_unit((uint32_t)source, src_wacn, src_sys);
        DSD_FPRINTF(stderr, " - Extended");
        DSD_FPRINTF(stderr, "\n  SVC [%02X] Target [%d] Source [%05X:%03X.%d]", svc, target, src_wacn, src_sys, source);
    } else {
        int source = p25p2_vpdu_u24(MAC, 6 + len_a);
        caller = p25p2_vpdu_ua_unit((uint32_t)source);
        DSD_FPRINTF(stderr, " - Abbreviated");
        DSD_FPRINTF(stderr, "\n  SVC [%02X] Target [%d] Source [%d]", svc, target, source);
    }
    p25p2_vpdu_print_svc_no_state(ctx->opts, svc);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    p25_ua_answer_request(&origin, (uint32_t)target, &caller, 1, (uint8_t)svc);
}

static void
p25p2_vpdu_handle_telephone_interconnect_answer_request(const p25p2_vpdu_ctx* ctx) {
    static const char hex[] = "0123456789ABCDEF";
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    char digits[11];
    int d = 0;

    for (int b = 2; b <= 6; b++) {
        digits[d++] = hex[(MAC[b + len_a] >> 4) & 0x0F];
        digits[d++] = hex[MAC[b + len_a] & 0x0F];
    }
    digits[d] = '\0';

    /* Ten BCD digits in octets 2-6 and a 24-bit Target Address in octets 7-9, on Phase 2 0x4A (TIA-102.BBAD-A
       §3.12 Fig 42, length 9) and Phase 1 TSBK 0x0A (TIA-102.AABC-D §4.2.7 Fig 4.2.7-1) alike. */
    int target = p25p2_vpdu_u24(MAC, 7 + len_a);
    DSD_FPRINTF(stderr, "\n Telephone Interconnect Answer Request");
    DSD_FPRINTF(stderr, "\n  Target [%d] Digits [%s]", target, digits);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    p25_ua_answer_request(&origin, (uint32_t)target, NULL, 0, 0U);
}

static void
p25p2_vpdu_handle_status_update_abbreviated(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    const int bridged_p1 = p25p2_vpdu_is_bridged_p1(ctx);
    /* The 16-bit Status field: User Status in its first octet, Unit Status in its second (TIA-102.AABC-D §2.3.29). */
    int user_status = (int)MAC[(bridged_p1 ? 2 : 3) + len_a];
    int unit_status = (int)MAC[(bridged_p1 ? 3 : 4) + len_a];
    int target = p25p2_vpdu_u24(MAC, (bridged_p1 ? 4 : 5) + len_a);
    int source = p25p2_vpdu_u24(MAC, (bridged_p1 ? 7 : 8) + len_a);

    DSD_FPRINTF(stderr, "\n Status Update - Abbreviated");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%d] User [%02X] Unit [%02X]", target, source, user_status,
                unit_status);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "STATUS Target: %d Source: %d User: %02X Unit: %02X; ", target, source, user_status,
                                 unit_status);
    const p25_ua_unit reporter = p25p2_vpdu_ua_unit((uint32_t)source);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    const p25_ua_unit recipient = p25p2_vpdu_ua_unit((uint32_t)target);
    p25_ua_status_update(&origin, (uint16_t)((user_status << 8) | unit_status), &recipient, &reporter);
}

static const char*
p25p2_vpdu_query_alert_label(int opcode) {
    switch (opcode) {
        case 0x5A:
        case 0xDA: return "Status Query";
        case 0x5F:
        case 0xDF: return "Call Alert";
        case 0x6A:
        case 0xEA: return "Group Affiliation Query";
        default: return "Query";
    }
}

/* A Status Query or Call Alert row (a Group Affiliation Query adds none: the plan's table has no row for it). */
static void
p25p2_vpdu_ua_query_or_alert(const p25p2_vpdu_ctx* ctx, int opcode, uint32_t target, p25_ua_unit source) {
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    const p25_ua_unit paged = p25p2_vpdu_ua_unit(target);
    if (opcode == 0x5A || opcode == 0xDA) {
        p25_ua_status_query(&origin, &paged, &source);
    } else if (opcode == 0x5F || opcode == 0xDF) {
        p25_ua_call_alert(&origin, &paged, &source);
    }
}

static void
p25p2_vpdu_handle_query_alert_affiliation_abbreviated(p25p2_vpdu_ctx* ctx, int opcode) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    const int bridged_p1 = p25p2_vpdu_is_bridged_p1(ctx);
    int target = p25p2_vpdu_u24(MAC, 2 + len_a);
    int source = p25p2_vpdu_u24(MAC, 5 + len_a);
    const char* label = p25p2_vpdu_query_alert_label(opcode);

    if (bridged_p1) {
        target = p25p2_vpdu_u24(MAC, 4 + len_a);
        source = p25p2_vpdu_u24(MAC, 7 + len_a);
    }

    DSD_FPRINTF(stderr, "\n %s - Abbreviated", label);
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%d]", target, source);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "%s Target: %d Source: %d; ", label, target, source);
    p25p2_vpdu_ua_query_or_alert(ctx, opcode, (uint32_t)target, p25p2_vpdu_ua_unit((uint32_t)source));
}

static void
p25p2_vpdu_handle_message_update_abbreviated(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    const int bridged_p1 = p25p2_vpdu_is_bridged_p1(ctx);
    int message = p25p2_vpdu_u16(MAC, (bridged_p1 ? 2 : 3) + len_a);
    int target = p25p2_vpdu_u24(MAC, (bridged_p1 ? 4 : 5) + len_a);
    int source = p25p2_vpdu_u24(MAC, (bridged_p1 ? 7 : 8) + len_a);

    DSD_FPRINTF(stderr, "\n Message Update - Abbreviated");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%d] Message [%04X]", target, source, message);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "MSG Target: %d Source: %d Message: %04X; ", target, source, message);
    const p25_ua_unit reporter = p25p2_vpdu_ua_unit((uint32_t)source);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    const p25_ua_unit recipient = p25p2_vpdu_ua_unit((uint32_t)target);
    p25_ua_message_update(&origin, (uint16_t)message, &recipient, &reporter);
}

static void
p25p2_vpdu_handle_ack_response_fne_abbreviated(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int has_addl_info = ((MAC[2 + len_a] & 0x80) != 0);
    int has_extended_addr = ((MAC[2 + len_a] & 0x40) != 0);
    int svc_type = (int)(MAC[2 + len_a] & 0x3F);
    int target = p25p2_vpdu_u24(MAC, 7 + len_a);

    DSD_FPRINTF(stderr, "\n Acknowledge Response FNE - Abbreviated");
    DSD_FPRINTF(stderr, "\n  Service [%02X] Target [%d]", svc_type, target);
    if (has_addl_info && has_extended_addr) {
        int target_wacn = (int)((MAC[3 + len_a] << 12) | (MAC[4 + len_a] << 4) | (MAC[5 + len_a] >> 4));
        int target_sys = (int)(((MAC[5 + len_a] & 0x0F) << 8) | MAC[6 + len_a]);
        DSD_FPRINTF(stderr, " FQTarget [%05X:%03X.%d]", target_wacn, target_sys, target);
    } else if (has_addl_info) {
        int source = p25p2_vpdu_u24(MAC, 4 + len_a);
        DSD_FPRINTF(stderr, " Source [%d]", source);
    }
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, 0U, 0U, 0, (uint16_t)svc_type,
                                 "ACK Target: %d Service: %02X; ", target, svc_type);
}

static void
p25p2_vpdu_handle_roaming_address_command(const p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    /* Phase 2 0x76 carries a length octet at octet 2 and its fields one octet later (TIA-102.BBAD-A §3.50 Fig 113)
       than Phase 1 TSBK 0x36 (TIA-102.AABC-D §6.2.25: Stack Operation octet 2, WACN and System ID octets 3-6, Target
       ID octets 7-9). */
    const int len_a = ctx->len_a;
    const int k = p25p2_vpdu_is_bridged_p1(ctx) ? 0 : 1;
    int stack_op = (int)MAC[2 + len_a + k];
    int target_wacn = p25p2_vpdu_fqid_wacn(MAC, 3 + len_a + k);
    int target_sys = p25p2_vpdu_fqid_sysid(MAC, 3 + len_a + k);
    int target = p25p2_vpdu_u24(MAC, 7 + len_a + k);

    DSD_FPRINTF(stderr, "\n Roaming Address Command");
    DSD_FPRINTF(stderr, "\n  StackOp [%02X] Target [%05X:%03X.%d]", stack_op, target_wacn, target_sys, target);
}

static void
p25p2_vpdu_handle_roaming_address_update(const p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int last = ((MAC[3 + len_a] & 0x80) != 0);
    int sequence = (int)(MAC[3 + len_a] & 0x0F);
    int target = p25p2_vpdu_u24(MAC, 4 + len_a);
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 7 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 7 + len_a);
    int source = p25p2_vpdu_u24(MAC, 11 + len_a);

    DSD_FPRINTF(stderr, "\n Roaming Address Update");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d] Seq [%d]%s", target, source_wacn, source_sys, source,
                sequence, last ? " Last" : "");
}

static void
p25p2_vpdu_handle_telephone_interconnect_voice_user(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int svc = (int)MAC[2 + len_a];
    int timer = p25p2_vpdu_u16(MAC, 3 + len_a);
    int target = p25p2_vpdu_u24(MAC, 5 + len_a);
    int slot_idx = ctx->slot & 1;

    DSD_FPRINTF(stderr, "\n Telephone Interconnect Voice Channel User");
    DSD_FPRINTF(stderr, "\n  SVC [%02X] Target [%d] Timer [%0.1fs]", svc, target, (double)timer / 10.0);
    p25p2_vpdu_print_svc_with_slot_state(ctx->opts, state, slot_idx, svc, /*set_packet_bit*/ 0);
    /* No source field (TIA-102.BBAD-A Telephone Interconnect Voice Channel User): the call is not a radio's, and the
       boundary falls at this first observation, before anything changes the radio's call (issue #1041). */
    ctx->voice_source_absent = 1;
    const int observed =
        p25p2_vpdu_observe_voice(ctx, slot_idx, DSD_CALL_KIND_PRIVATE_VOICE, (uint64_t)(uint32_t)target, 0U, NULL, svc,
                                 /*regroup*/ 0);
    ctx->voice_source_absent = 0;
    if (observed) {
        p25p2_vpdu_store_slot_svc(state, slot_idx, svc);
    }
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, (uint64_t)target, 0U, 0U, 0, (uint16_t)svc,
                                 "TELE Target: %d Timer: %.1fs; ", target, (double)timer / 10.0);
}

/* A Radio Unit Monitor Command - Abbreviated, from either layout: Target is the unit monitored, Source the unit that
   monitors (TIA-102.AABC-D §6.2.24.1). */
static void
p25p2_vpdu_report_radio_unit_monitor(const p25p2_vpdu_ctx* ctx, int target, int source, int transmit_time,
                                     int multiplier, int silent) {
    dsd_state* state = ctx->state;
    DSD_FPRINTF(stderr, "\n Radio Unit Monitor Command - Abbreviated");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%d] Time [%d] Mult [%d]%s", target, source, transmit_time, multiplier,
                silent ? " Silent" : "");
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "RUM Target: %d Source: %d Time: %d Mult: %d%s; ", target, source, transmit_time,
                                 multiplier, silent ? " Silent" : "");
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    const p25_ua_unit monitor = p25p2_vpdu_ua_unit((uint32_t)source);
    p25_ua_radio_unit_monitor(&origin, (uint32_t)target, &monitor, 0, 0U);
}

static void
p25p2_vpdu_handle_radio_unit_monitor_abbreviated(const p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int transmit_time = (int)MAC[3 + len_a];
    int silent = ((MAC[4 + len_a] & 0x80U) != 0U);
    int multiplier = (int)(MAC[4 + len_a] & 0x03U);
    int target = p25p2_vpdu_u24(MAC, 5 + len_a);
    int source = p25p2_vpdu_u24(MAC, 8 + len_a);
    p25p2_vpdu_report_radio_unit_monitor(ctx, target, source, transmit_time, multiplier, silent);
}

/* Phase 1 TSBK 0x1D Radio Unit Monitor Command (TIA-102.AABC-D §6.2.24.1 Fig 6.2.24-1): TX Time octet 2, SM bit 7 and
   TX Multiplier bits 1-0 of octet 3, Source Address octets 4-6 (the unit that monitors), Target Address octets 7-9
   (the unit monitored). Its Phase 2 opcode 0x5D is the obsolete form (TIA-102.BBAD-A Fig 82). */
static void
p25p2_vpdu_handle_radio_unit_monitor_p1(const p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int transmit_time = (int)MAC[2 + len_a];
    int silent = ((MAC[3 + len_a] & 0x80U) != 0U);
    int multiplier = (int)(MAC[3 + len_a] & 0x03U);
    int source = p25p2_vpdu_u24(MAC, 4 + len_a);
    int target = p25p2_vpdu_u24(MAC, 7 + len_a);
    p25p2_vpdu_report_radio_unit_monitor(ctx, target, source, transmit_time, multiplier, silent);
}

static void
p25p2_vpdu_handle_radio_unit_monitor_obsolete(const p25p2_vpdu_ctx* ctx) {
    if (p25p2_vpdu_is_bridged_p1(ctx)) {
        p25p2_vpdu_handle_radio_unit_monitor_p1(ctx);
        return;
    }
    DSD_FPRINTF(stderr, "\n Radio Unit Monitor Command - Obsolete");
}

/* Phase 1 TSBK 0x2E Authentication Command (TIA-102.AABC-D §6.2.3 Fig 6.2.3-1, obsolete there): octet 2 reserved, the
   target's SUID in octets 3-9 (WACN, System ID, Target ID). It asks the target to start authenticating; Phase 2 has no
   message on its MAC opcode 0x6E. */
static void
p25p2_vpdu_handle_authentication_command_p1(const p25p2_vpdu_ctx* ctx) {
    if (!p25p2_vpdu_is_bridged_p1(ctx)) {
        return;
    }
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int target_wacn = p25p2_vpdu_fqid_wacn(MAC, 3 + len_a);
    int target_sys = p25p2_vpdu_fqid_sysid(MAC, 3 + len_a);
    int target = p25p2_vpdu_u24(MAC, 7 + len_a);

    DSD_FPRINTF(stderr, "\n Authentication Command (obsolete)");
    DSD_FPRINTF(stderr, "\n  Target [%05X:%03X.%d]", target_wacn, target_sys, target);
    const p25_ua_unit unit = p25p2_vpdu_ua_fq_unit((uint32_t)target, target_wacn, target_sys);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    p25_ua_authentication_command(&origin, &unit);
}

static void
p25p2_vpdu_handle_radio_unit_monitor_enhanced_abbreviated(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int target = p25p2_vpdu_u24(MAC, 2 + len_a);
    int group = p25p2_vpdu_u16(MAC, 5 + len_a);
    int source = p25p2_vpdu_u24(MAC, 7 + len_a);
    int silent = ((MAC[10 + len_a] & 0x80U) != 0U);
    int talkgroup_mode = ((MAC[10 + len_a] & 0x40U) != 0U);
    int transmit_time = (int)MAC[11 + len_a];
    int key_id = p25p2_vpdu_u16(MAC, 12 + len_a);
    int algid = (int)MAC[14 + len_a];
    int monitor = talkgroup_mode ? group : source;

    DSD_FPRINTF(stderr, "\n Radio Unit Monitor Enhanced Command - Abbreviated");
    DSD_FPRINTF(stderr, "\n  Target [%d] %s [%d] Time [%d] ALG [%02X] KID [%04X]%s", target,
                talkgroup_mode ? "Group" : "Source", monitor, transmit_time, algid, key_id, silent ? " Silent" : "");
    p25p2_vpdu_publish_activityf(
        state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, talkgroup_mode ? 0U : (uint64_t)source, 0U, 0, 0U,
        "RUM-E Target: %d %s: %d Time: %d ALG: %02X KID: %04X%s; ", target, talkgroup_mode ? "TG" : "RID", monitor,
        transmit_time, algid, key_id, silent ? " Silent" : "");
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    const p25_ua_unit monitoring = p25p2_vpdu_ua_unit((uint32_t)source);
    p25_ua_radio_unit_monitor(&origin, (uint32_t)target, &monitoring, talkgroup_mode, (uint16_t)group);
}

static void
p25p2_vpdu_handle_radio_unit_monitor_extended_vch(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int transmit_time = (int)MAC[3 + len_a];
    int silent = ((MAC[4 + len_a] & 0x80U) != 0U);
    int multiplier = (int)(MAC[4 + len_a] & 0x03U);
    int target = p25p2_vpdu_u24(MAC, 5 + len_a);
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 8 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 8 + len_a);
    int source = p25p2_vpdu_u24(MAC, 12 + len_a);

    DSD_FPRINTF(stderr, "\n Radio Unit Monitor Command - Extended VCH");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d] Time [%d] Mult [%d]%s", target, source_wacn, source_sys,
                source, transmit_time, multiplier, silent ? " Silent" : "");
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "RUM-X Target: %d Source: %d Time: %d Mult: %d%s; ", target, source, transmit_time,
                                 multiplier, silent ? " Silent" : "");
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    const p25_ua_unit monitor = p25p2_vpdu_ua_fq_unit((uint32_t)source, source_wacn, source_sys);
    p25_ua_radio_unit_monitor(&origin, (uint32_t)target, &monitor, 0, 0U);
}

static void
p25p2_vpdu_handle_status_update_extended_vch(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    /* User Status, then Unit Status (TIA-102.AABC-D §2.3.29; TIA-102.BBAD-A §3.41 Fig 92). */
    int user_status = (int)MAC[3 + len_a];
    int unit_status = (int)MAC[4 + len_a];
    int target = p25p2_vpdu_u24(MAC, 5 + len_a);
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 8 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 8 + len_a);
    int source = p25p2_vpdu_u24(MAC, 12 + len_a);

    DSD_FPRINTF(stderr, "\n Status Update - Extended VCH");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d] User [%02X] Unit [%02X]", target, source_wacn,
                source_sys, source, user_status, unit_status);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "STATUS-X Target: %d Source: %d User: %02X Unit: %02X; ", target, source, user_status,
                                 unit_status);
    const p25_ua_unit reporter = p25p2_vpdu_ua_fq_unit((uint32_t)source, source_wacn, source_sys);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    const p25_ua_unit recipient = p25p2_vpdu_ua_unit((uint32_t)target);
    p25_ua_status_update(&origin, (uint16_t)((user_status << 8) | unit_status), &recipient, &reporter);
}

static void
p25p2_vpdu_handle_status_query_alert_affiliation_extended_vch(p25p2_vpdu_ctx* ctx, int opcode) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    const char* label = p25p2_vpdu_query_alert_label(opcode);
    int target = p25p2_vpdu_u24(MAC, 2 + len_a);
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 5 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 5 + len_a);
    int source = p25p2_vpdu_u24(MAC, 9 + len_a);

    DSD_FPRINTF(stderr, "\n %s - Extended VCH", label);
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d]", target, source_wacn, source_sys, source);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "%s-X Target: %d Source: %d; ", label, target, source);
    p25p2_vpdu_ua_query_or_alert(ctx, opcode, (uint32_t)target,
                                 p25p2_vpdu_ua_fq_unit((uint32_t)source, source_wacn, source_sys));
}

static void
p25p2_vpdu_handle_message_update_extended_vch(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int message = p25p2_vpdu_u16(MAC, 3 + len_a);
    int target = p25p2_vpdu_u24(MAC, 5 + len_a);
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 8 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 8 + len_a);
    int source = p25p2_vpdu_u24(MAC, 12 + len_a);

    DSD_FPRINTF(stderr, "\n Message Update - Extended VCH");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d] Message [%04X]", target, source_wacn, source_sys, source,
                message);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "MSG-X Target: %d Source: %d Message: %04X; ", target, source, message);
    const p25_ua_unit reporter = p25p2_vpdu_ua_fq_unit((uint32_t)source, source_wacn, source_sys);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    const p25_ua_unit recipient = p25p2_vpdu_ua_unit((uint32_t)target);
    p25_ua_message_update(&origin, (uint16_t)message, &recipient, &reporter);
}

static void
p25p2_vpdu_handle_extended_function_extended_vch(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int function = p25p2_vpdu_u16(MAC, 3 + len_a);
    int class_id = (function >> 8) & 0xFF;
    int operand = function & 0xFF;
    int argument = p25p2_vpdu_u24(MAC, 5 + len_a);
    int target = p25p2_vpdu_u24(MAC, 8 + len_a);
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 11 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 11 + len_a);
    int source = p25p2_vpdu_u24(MAC, 15 + len_a);

    DSD_FPRINTF(stderr, "\n Extended Function Command - Extended VCH");
    DSD_FPRINTF(stderr, "\n  Class [%02X] Operand [%02X] Arg [%06X] Target [%d] Source [%05X:%03X.%d]", class_id,
                operand, argument, target, source_wacn, source_sys, source);
    if (class_id == 0) {
        DSD_FPRINTF(stderr, " %s", p25_extended_function_class0_label((uint8_t)operand));
    }
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0, 0U,
                                 "EXTFUNC-X Target: %d Source: %d Function: %04X Arg: %06X; ", target, source, function,
                                 argument);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    /* A command's argument is the Source Address / ID (TIA-102.AABC-D Table 2.3.15-1): the Source SUID names that unit
       when its ID is the argument's. An acknowledgement's argument is the radio acknowledging, which no text ties to
       the Source SUID. */
    const p25_home_id source_home = {(uint32_t)source_wacn, (uint16_t)source_sys, (uint32_t)source, 1U};
    const int command = (operand & 0x80) == 0;
    const p25_ua_ext_function f = {(uint8_t)class_id, (uint8_t)operand, (uint32_t)argument, (uint32_t)target,
                                   command && source == argument ? &source_home : NULL};
    p25_ua_extended_function(&origin, &f);
}

static void
p25p2_vpdu_handle_extended_function_extended_lcch(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int function = p25p2_vpdu_u16(MAC, 3 + len_a);
    int class_id = (function >> 8) & 0xFF;
    int operand = function & 0xFF;
    int argument = p25p2_vpdu_u24(MAC, 5 + len_a);
    int target = p25p2_vpdu_u24(MAC, 8 + len_a);
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 11 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 11 + len_a);

    DSD_FPRINTF(stderr, "\n Extended Function Command - Extended LCCH");
    DSD_FPRINTF(stderr, "\n  Class [%02X] Operand [%02X] Arg [%06X] Target [%d] Source [%05X:%03X]", class_id, operand,
                argument, target, source_wacn, source_sys);
    if (class_id == 0) {
        DSD_FPRINTF(stderr, " %s", p25_extended_function_class0_label((uint8_t)operand));
    }
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, 0U, 0U, 0, 0U,
                                 "EXTFUNC-L Target: %d Source: %05X:%03X Function: %04X Arg: %06X; ", target,
                                 source_wacn, source_sys, function, argument);
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    /* The LCCH form carries a Source WACN and System ID but no Source ID, and no text ties them to the argument's unit:
       the argument gets no home (the print shows them). */
    const p25_ua_ext_function f = {(uint8_t)class_id, (uint8_t)operand, (uint32_t)argument, (uint32_t)target, NULL};
    p25_ua_extended_function(&origin, &f);
}

static void
p25p2_vpdu_handle_group_affiliation_response_extended(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int local = ((MAC[3 + len_a] & 0x80U) != 0U);
    int response = (int)(MAC[3 + len_a] & 0x03U);
    int announcement_group = p25p2_vpdu_u16(MAC, 4 + len_a);
    int group = p25p2_vpdu_u16(MAC, 6 + len_a);
    int source_wacn = p25p2_vpdu_fqid_wacn(MAC, 8 + len_a);
    int source_sys = p25p2_vpdu_fqid_sysid(MAC, 8 + len_a);
    int source_gid = p25p2_vpdu_u16(MAC, 12 + len_a);
    int target = p25p2_vpdu_u24(MAC, 14 + len_a);

    DSD_FPRINTF(stderr, "\n Group Affiliation Response - Extended");
    DSD_FPRINTF(stderr, "\n  LG [%d] Response [%d] AGA [%d] GA [%d] SourceGID [%05X:%03X.%d] Target [%d]", local,
                response, announcement_group, group, source_wacn, source_sys, source_gid, target);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, 0U, 0U, 0, 0U,
                                 "AFF-X Target: %d GA: %d AGA: %d Response: %d; ", target, group, announcement_group,
                                 response);

    if (response == 0 && p25p2_vpdu_network_table_writable(ctx, "affiliation")) {
        p25_aff_register(state, (uint32_t)target);
        p25_ga_add(state, (uint32_t)target, (uint16_t)group);
    }
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    p25_ua_group_affiliation_response(&origin, response, (uint32_t)target, (uint16_t)group);
}

static int
p25p2_vpdu_dispatch_block_58_primary(p25p2_vpdu_ctx* ctx, int opcode) {
    switch (opcode) {
        case 0x03: p25p2_vpdu_handle_telephone_interconnect_voice_user(ctx); break;
        case 0x41: p25p2_vpdu_handle_group_voice_service_request(ctx); break;
        case 0x45: p25p2_vpdu_handle_unit_to_unit_answer_request(ctx, opcode); break;
        case 0x4A: p25p2_vpdu_handle_telephone_interconnect_answer_request(ctx); break;
        case 0x4C: p25p2_vpdu_handle_radio_unit_monitor_abbreviated(ctx); break;
        case 0x58: p25p2_vpdu_handle_status_update_abbreviated(ctx); break;
        case 0x5D: p25p2_vpdu_handle_radio_unit_monitor_obsolete(ctx); break;
        case 0x5E: p25p2_vpdu_handle_radio_unit_monitor_enhanced_abbreviated(ctx); break;
        default: return 0;
    }
    return 1;
}

static int
p25p2_vpdu_dispatch_block_58_secondary(p25p2_vpdu_ctx* ctx, int opcode) {
    switch (opcode) {
        case 0x5A:
        case 0x5F:
        case 0x6A: p25p2_vpdu_handle_query_alert_affiliation_abbreviated(ctx, opcode); break;
        case 0x5C: p25p2_vpdu_handle_message_update_abbreviated(ctx); break;
        case 0x60: p25p2_vpdu_handle_ack_response_fne_abbreviated(ctx); break;
        case 0x6E: p25p2_vpdu_handle_authentication_command_p1(ctx); break;
        case 0x76: p25p2_vpdu_handle_roaming_address_command(ctx); break;
        case 0x77: p25p2_vpdu_handle_roaming_address_update(ctx); break;
        default: return 0;
    }
    return 1;
}

static int
p25p2_vpdu_dispatch_block_58_extended(p25p2_vpdu_ctx* ctx, int opcode) {
    switch (opcode) {
        case 0xC5: p25p2_vpdu_handle_unit_to_unit_answer_request(ctx, opcode); break;
        case 0xCC: p25p2_vpdu_handle_radio_unit_monitor_extended_vch(ctx); break;
        case 0xD8: p25p2_vpdu_handle_status_update_extended_vch(ctx); break;
        case 0xDA:
        case 0xDF:
        case 0xEA: p25p2_vpdu_handle_status_query_alert_affiliation_extended_vch(ctx, opcode); break;
        case 0xDC: p25p2_vpdu_handle_message_update_extended_vch(ctx); break;
        case 0xE4: p25p2_vpdu_handle_extended_function_extended_vch(ctx); break;
        case 0xE5: p25p2_vpdu_handle_extended_function_extended_lcch(ctx); break;
        case 0xE8: p25p2_vpdu_handle_group_affiliation_response_extended(ctx); break;
        default: return 0;
    }
    return 1;
}

static void
p25p2_vpdu_iter_block_58(p25p2_vpdu_ctx* ctx) {
    int opcode = (int)ctx->mac[1 + ctx->len_a];

    if (!p25p2_vpdu_dispatch_block_58_primary(ctx, opcode) && !p25p2_vpdu_dispatch_block_58_secondary(ctx, opcode)) {
        (void)p25p2_vpdu_dispatch_block_58_extended(ctx, opcode);
    }
}

static void
p25p2_vpdu_handle_motorola_queued_deny(p25p2_vpdu_ctx* ctx, int is_deny) {
    dsd_state* state = ctx->state;
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int has_addl_info = ((MAC[4 + len_a] & 0x80) != 0);
    int svc_type = (int)(MAC[4 + len_a] & 0x3F);
    int reason_code = (int)MAC[5 + len_a];
    int addl_info = p25p2_vpdu_u24(MAC, 6 + len_a);
    int target_addr = p25p2_vpdu_u24(MAC, 9 + len_a);
    const char* reason_str =
        dsd_ua_reason_text(is_deny ? DSD_UA_REASON_P25_DENY : DSD_UA_REASON_P25_QUEUED, (uint16_t)reason_code);

    DSD_FPRINTF(stderr, "\n Motorola %s Response", is_deny ? "Deny" : "Queued");
    DSD_FPRINTF(stderr, "\n  SVC [%02X] Reason [%s]", svc_type, reason_str);
    if (has_addl_info) {
        DSD_FPRINTF(stderr, " Addl [%06X]", addl_info);
        p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target_addr, 0U, 0U, 0,
                                     (uint16_t)svc_type, "MOT %s Target: %d Reason: %s Info: %06X; ",
                                     is_deny ? "DENY" : "QUEUED", target_addr, reason_str, addl_info);
    } else {
        p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target_addr, 0U, 0U, 0,
                                     (uint16_t)svc_type, "MOT %s Target: %d Reason: %s; ", is_deny ? "DENY" : "QUEUED",
                                     target_addr, reason_str);
    }
    DSD_FPRINTF(stderr, " Target [%d]", target_addr);

    p25p2_vpdu_count_response(ctx, is_deny);
    const p25_ua_response response = {(uint8_t)is_deny,       (uint8_t)svc_type,   (uint8_t)reason_code,
                                      (uint8_t)has_addl_info, (uint32_t)addl_info, (uint32_t)target_addr};
    const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
    p25_ua_deny_queued(&origin, &response);
}

static void
p25p2_vpdu_handle_motorola_ack_response(p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    dsd_state* state = ctx->state;
    const int len_a = ctx->len_a;
    int svc_type = (int)(MAC[4 + len_a] & 0x3F);
    int source = p25p2_vpdu_u24(MAC, 5 + len_a);
    int target = p25p2_vpdu_u24(MAC, 8 + len_a);

    DSD_FPRINTF(stderr, "\n Motorola Acknowledge Response");
    DSD_FPRINTF(stderr, "\n  Service [%02X] Source [%d] Target [%d]", svc_type, source, target);
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source, 0U, 0,
                                 (uint16_t)svc_type, "MOT ACK Target: %d Source: %d Service: %02X; ", target, source,
                                 svc_type);
}

static void
p25p2_vpdu_handle_motorola_regroup_extended_function(const p25p2_vpdu_ctx* ctx) {
    const unsigned long long int* MAC = ctx->mac;
    const int len_a = ctx->len_a;
    int function = p25p2_vpdu_u16(MAC, 4 + len_a);
    int class_id = (function >> 8) & 0xFF;
    int operand = function & 0xFF;
    int argument = p25p2_vpdu_u24(MAC, 6 + len_a);
    int target = p25p2_vpdu_u24(MAC, 9 + len_a);

    DSD_FPRINTF(stderr, "\n Motorola Group Regroup Extended Function Command");
    DSD_FPRINTF(stderr, "\n  Class [%02X] Operand [%02X] Arg [%06X] Target [%d]", class_id, operand, argument, target);
    if (class_id == 0) {
        DSD_FPRINTF(stderr, " %s", p25_extended_function_class0_label((uint8_t)operand));
        const p25_ua_origin origin = p25p2_vpdu_ua_origin(ctx);
        const p25_ua_ext_function f = {(uint8_t)class_id, (uint8_t)operand, (uint32_t)argument, (uint32_t)target, NULL};
        p25_ua_extended_function(&origin, &f);
    } else if (class_id == 0x02 && operand == 0x00) {
        int sg = argument & 0xFFFF;
        DSD_FPRINTF(stderr, " Create Supergroup");
        if (sg != 0 && p25p2_vpdu_network_table_writable(ctx, "patch")) {
            p25_patch_prepare_grg_update(ctx->state, sg, /*is_patch*/ 1, /*active*/ 1, /*ssn*/ -1);
            if (target != 0) {
                p25_patch_add_wuid(ctx->state, sg, (uint32_t)target);
            }
        }
    } else if (class_id == 0x02 && operand == 0x01) {
        int sg = argument & 0xFFFF;
        DSD_FPRINTF(stderr, " Cancel Supergroup");
        if (sg != 0 && p25p2_vpdu_network_table_writable(ctx, "patch")) {
            p25_patch_clear_sg(ctx->state, sg);
        }
    }
}

static void
p25p2_vpdu_handle_motorola_tdma_data_channel(p25p2_vpdu_ctx* ctx) {
    static const int channel_offsets[] = {5, 8, 11, 14};
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    int printed = 0;

    DSD_FPRINTF(stderr, "\n Motorola TDMA Data Channel");
    for (int c = 0; c < (int)(sizeof(channel_offsets) / sizeof(channel_offsets[0])); c++) {
        if (!p25p2_vpdu_vendor_has_octets(ctx, channel_offsets[c], 2)) {
            continue;
        }
        int channel = p25p2_vpdu_u16(ctx->mac, channel_offsets[c] + ctx->len_a);
        if (!p25p2_vpdu_channel_is_valid(channel)) {
            continue;
        }
        long int freq = process_channel_to_freq(opts, state, channel);
        DSD_FPRINTF(stderr, "%s CH%d [%04X]", printed ? "" : "\n ", c + 1, channel);
        if (freq > 0) {
            DSD_FPRINTF(stderr, " [%09ld]", freq);
        }
        printed = 1;
    }
    if (!printed) {
        DSD_FPRINTF(stderr, " Not Active");
    }
}

static int
p25p2_vpdu_vendor_has_octets(const p25p2_vpdu_ctx* ctx, int first_octet, int count) {
    if (!ctx || first_octet < 1 || count < 1) {
        return 0;
    }
    if (ctx->len_b < first_octet + count - 1) {
        return 0;
    }
    return (ctx->len_a + first_octet + count - 1) < 24;
}

static void
p25p2_vpdu_append_radio_id(char* radios, size_t radios_cap, int* radio_count, int radio) {
    char piece[32];
    DSD_SNPRINTF(piece, sizeof piece, "%s%d", (*radio_count > 0) ? ", " : "", radio);
    dsd_append(radios, radios_cap, piece);
    (*radio_count)++;
}

static void
p25p2_vpdu_collect_motorola_radio(const p25p2_vpdu_ctx* ctx, int first_octet, char* radios, size_t radios_cap,
                                  int* radio_count) {
    if (!p25p2_vpdu_vendor_has_octets(ctx, first_octet, 3)) {
        return;
    }
    p25p2_vpdu_append_radio_id(radios, radios_cap, radio_count, p25p2_vpdu_u24(ctx->mac, ctx->len_a + first_octet));
}

static void
p25p2_vpdu_handle_motorola_active_group_radios(p25p2_vpdu_ctx* ctx, int opcode) {
    dsd_state* state = ctx->state;
    char radios[128] = {0};
    int radio_count = 0;
    int status = -1;

    if (opcode == 0x82) {
        p25p2_vpdu_collect_motorola_radio(ctx, 5, radios, sizeof radios, &radio_count);
        p25p2_vpdu_collect_motorola_radio(ctx, 8, radios, sizeof radios, &radio_count);
        p25p2_vpdu_collect_motorola_radio(ctx, 12, radios, sizeof radios, &radio_count);
        p25p2_vpdu_collect_motorola_radio(ctx, 15, radios, sizeof radios, &radio_count);
    } else {
        if (p25p2_vpdu_vendor_has_octets(ctx, 4, 1)) {
            status = (int)ctx->mac[ctx->len_a + 4];
        }
        p25p2_vpdu_collect_motorola_radio(ctx, 6, radios, sizeof radios, &radio_count);
        p25p2_vpdu_collect_motorola_radio(ctx, 9, radios, sizeof radios, &radio_count);
        p25p2_vpdu_collect_motorola_radio(ctx, 13, radios, sizeof radios, &radio_count);
        p25p2_vpdu_collect_motorola_radio(ctx, 16, radios, sizeof radios, &radio_count);
    }

    if (radio_count == 0) {
        DSD_SNPRINTF(radios, sizeof radios, "%s", "NONE");
    }

    DSD_FPRINTF(stderr, "\n Motorola %d Active Group Radios", opcode);
    if (status >= 0) {
        DSD_FPRINTF(stderr, "\n  Status [%02X] Radios [%s]", status, radios);
        p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, 0U, 0U, 0U, 0, 0U,
                                     "MOT AGR %d Status: %02X Radios: %s; ", opcode, status, radios);
    } else {
        DSD_FPRINTF(stderr, "\n  Radios [%s]", radios);
        p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, 0U, 0U, 0U, 0, 0U, "MOT AGR %d Radios: %s; ",
                                     opcode, radios);
    }
}

static void
p25p2_vpdu_handle_motorola_active_group_marker(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    char raw[32] = {0};
    char piece[8];
    int len = ctx->len_b;

    if (len <= 0 || len > 8) {
        len = 3;
    }
    for (int octet = 1; octet <= len && (ctx->len_a + octet) < 24; octet++) {
        DSD_SNPRINTF(piece, sizeof piece, "%02llX", ctx->mac[ctx->len_a + octet] & 0xFFULL);
        dsd_append(raw, sizeof raw, piece);
    }

    DSD_FPRINTF(stderr, "\n Motorola Active Group Radios Feature Active");
    if (raw[0] != '\0') {
        DSD_FPRINTF(stderr, " MSG [%s]", raw);
    }
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, 0U, 0U, 0U, 0, 0U, "MOT AGR Feature Active: %s; ", raw);
}

/* Whether the segment holds the whole L3Harris GPS message: the length octet (after @p header_octets - 1 header
 * octets) declares the 17 octets counted from the MCO octet, the parsed segment has them all, and the transport carries
 * them (a first segment's own length may claim more than the span). Body octet 13, Part B octet 8 (T, E, quality,
 * satellites), is the segment's last octet. */
static int
p25p2_vpdu_harris_gps_complete(const p25p2_vpdu_ctx* ctx, int header_octets) {
    const int needed = header_octets + DSD_HARRIS_GPS_BODY_OCTETS;
    const int declared = (int)(ctx->mac[ctx->len_a + header_octets] & 0x3FU);
    return declared == P25P2_HARRIS_GPS_MESSAGE_LEN && ctx->len_b >= needed
           && ctx->len_a + needed <= ctx->mac_res->span;
}

/* The L3Harris GPS update: `AA A4 11` (@p header_octets 3, 17 octets) or the legacy shifted `80 AA A4 11` (4, 18
 * octets), each followed by the 14-octet body, Part A octets 2-8 then Part B octets 2-8 (TIA-102.AABF-D-1 §7.3.35-36).
 * Decoded only from a MAC whose CRC passed and a segment that holds all of it. */
static void
p25p2_vpdu_handle_harris_gps_location(p25p2_vpdu_ctx* ctx, int header_octets) {
    // A position from a MAC that failed its CRC (-F) would reach the event row and the location files.
    if (!ctx->crc_ok) {
        DSD_FPRINTF(stderr, "\n L3Harris GPS Location (CRC failed; not applied)");
        return;
    }
    if (!p25p2_vpdu_harris_gps_complete(ctx, header_octets)) {
        DSD_FPRINTF(stderr, "\n L3Harris GPS Location invalid: incomplete message");
        return;
    }

    uint8_t body[DSD_HARRIS_GPS_BODY_OCTETS];
    for (int i = 0; i < DSD_HARRIS_GPS_BODY_OCTETS; i++) {
        body[i] = (uint8_t)(ctx->mac[ctx->len_a + header_octets + 1 + i] & 0xFFU);
    }

    DSD_FPRINTF(stderr, "\n L3Harris GPS Location");
    dsd_gps_report_ctx report;
    p25p2_vpdu_harris_report_ctx(ctx, &report);
    (void)nmea_harris(ctx->opts, ctx->state, body, &report);
}

static void
p25p2_vpdu_handle_harris_data_channel_grant(p25p2_vpdu_ctx* ctx, int opcode) {
    const dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    int channel = p25p2_vpdu_u16(ctx->mac, 5 + ctx->len_a);
    int target = p25p2_vpdu_u24(ctx->mac, 7 + ctx->len_a);
    int source = (opcode == 0xAC) ? p25p2_vpdu_u24(ctx->mac, 10 + ctx->len_a) : 0;
    long int freq = p25p2_vpdu_data_grant_freq(ctx, channel);
    char suffix[32];

    DSD_FPRINTF(stderr, "\n L3Harris %s Data Channel Grant", opcode == 0xAC ? "Unit-to-Unit" : "Private");
    DSD_FPRINTF(stderr, "\n  CHAN [%04X] Target [%d]", channel, target);
    if (source != 0) {
        DSD_FPRINTF(stderr, " Source [%d]", source);
    }

    /* As the SNDCP data grant: the activity row and the playback frequency only from a MAC whose CRC passed. */
    p25_format_chan_suffix(state, (uint16_t)channel, -1, suffix, sizeof suffix);
    if (ctx->crc_ok && p25_source_id_is_subscriber((uint32_t)source)) {
        p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, (uint64_t)source,
                                     (uint16_t)channel, freq, 0U, "Harris Data Ch: %04X%s TGT: %d SRC: %d; ", channel,
                                     suffix, target, source);
    } else if (ctx->crc_ok) {
        p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_DATA, (uint64_t)target, 0U, (uint16_t)channel, freq, 0U,
                                     "Harris Data Ch: %04X%s TGT: %d; ", channel, suffix, target);
    }

    const int dispatch = p25p2_vpdu_can_dispatch_grant(opts, state, freq);
    if (dispatch != P25P2_DISPATCH_NONE) {
        int policy_encrypted = (opts->trunk_tune_enc_calls == 0) ? 1 : 0;
        p25p2_mac_handle_indiv(ctx, channel, P25_SM_SVC_UNKNOWN, target, source, P25_SM_GRANT_PROVENANCE_ASSIGNMENT,
                               policy_encrypted, /*policy_data*/ 1, dispatch, 0);
    }
    if (ctx->crc_ok) {
        p25p2_vpdu_update_data_playback_if_match(opts, state, target, freq);
    }
}

static void
p25p2_vpdu_handle_standard_group_regroup_voice_user_abbreviated(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    const unsigned long long int* mac = ctx->mac;
    int slot = ctx->slot & 1;
    int supergroup = p25p2_vpdu_u16(mac, 3 + ctx->len_a);
    int source = p25p2_vpdu_u24(mac, 5 + ctx->len_a);

    if (ctx->len_b < 7) {
        return;
    }

    DSD_FPRINTF(stderr, "\n VCH %d - Super Group %d SRC %d Standard Group Regroup Voice", slot + 1, supergroup, source);

    if (supergroup != 0) {
        if (p25p2_vpdu_network_table_writable(ctx, "patch")) {
            p25_patch_update(state, supergroup, /*is_patch*/ 1, /*active*/ 1);
        }
        if (p25p2_vpdu_observe_voice(ctx, slot, DSD_CALL_KIND_GROUP_VOICE, (uint64_t)(uint32_t)supergroup,
                                     (uint64_t)(uint32_t)source, NULL, -1, /*regroup*/ 1)) {
            state->p25_p2_last_mac_active[slot] = dsd_decode_time();
            state->p25_p2_last_mac_active_m[slot] = dsd_decode_now_mono_s();
        }
    }
}

static void
p25p2_vpdu_decode_motorola_bsi_text(const p25p2_vpdu_ctx* ctx, char out[9]) {
    const unsigned long long int* mac = ctx->mac;
    int first = ctx->len_a + 4;
    uint64_t packed = 0;

    out[0] = '\0';
    if (first < 0 || first + 5 >= 24) {
        return;
    }

    for (int i = 0; i < 6; i++) {
        packed = (packed << 8) | (uint64_t)(mac[first + i] & 0xFFULL);
    }

    int pos = 0;
    for (int shift = 42; shift >= 0 && pos < 8; shift -= 6) {
        uint8_t ch = (uint8_t)((packed >> shift) & 0x3FU);
        if (ch != 0x00U) {
            out[pos++] = (char)(ch + 43U);
        }
    }
    out[pos] = '\0';
}

static void
p25p2_vpdu_handle_motorola_bsi(const p25p2_vpdu_ctx* ctx) {
    const dsd_opts* opts = ctx->opts;
    const dsd_state* state = ctx->state;
    int len_a = ctx->len_a;
    char bsi[9];

    p25p2_vpdu_decode_motorola_bsi_text(ctx, bsi);

    DSD_FPRINTF(stderr, "\n MFID90 (Moto) System Broadcast (BSI)\n");
    if (bsi[0] != '\0') {
        DSD_FPRINTF(stderr, "  BSI [%s]", bsi);
    }
    DSD_FPRINTF(stderr, "  Data:");
    for (int bi = 3; bi <= 9 && (bi + len_a) < 24; bi++) {
        DSD_FPRINTF(stderr, " %02llX", ctx->mac[bi + len_a] & 0xFFULL);
    }
    if (opts->frontend_display.show_p25_callsign_decode && (state->p2_wacn != 0 || state->p2_sysid != 0)) {
        char callsign[7];
        p25_wacn_sysid_to_callsign((uint32_t)state->p2_wacn, (uint16_t)state->p2_sysid, callsign);
        if (callsign[0] != '\0') {
            DSD_FPRINTF(stderr, " [%s]", callsign);
        }
    }
    DSD_FPRINTF(stderr, "\n");
}

static void
p25p2_vpdu_dispatch_motorola_vendor(p25p2_vpdu_ctx* ctx, int opcode) {
    switch (opcode) {
        case 0x82:
        case 0x8F: p25p2_vpdu_handle_motorola_active_group_radios(ctx, opcode); break;
        case 0x85: p25p2_vpdu_handle_motorola_bsi(ctx); break;
        case 0xBF: p25p2_vpdu_handle_motorola_active_group_marker(ctx); break;
        case 0xA6: p25p2_vpdu_handle_motorola_queued_deny(ctx, /*is_deny*/ 0); break;
        case 0xA7: p25p2_vpdu_handle_motorola_queued_deny(ctx, /*is_deny*/ 1); break;
        case 0xA8: p25p2_vpdu_handle_motorola_ack_response(ctx); break;
        case 0x81: p25p2_vpdu_handle_moto_regroup_add_delete(ctx, /*is_add*/ 1); break;
        case 0x84: p25p2_vpdu_handle_motorola_regroup_extended_function(ctx); break;
        case 0x89: p25p2_vpdu_handle_moto_regroup_add_delete(ctx, /*is_add*/ 0); break;
        case 0x8B: p25p2_vpdu_handle_motorola_tdma_data_channel(ctx); break;
        default: break;
    }
}

static void
p25p2_vpdu_dispatch_harris_vendor(p25p2_vpdu_ctx* ctx, int opcode) {
    switch (opcode) {
        case 0xA0:
        case 0xAC: p25p2_vpdu_handle_harris_data_channel_grant(ctx, opcode); break;
        case 0xAA: p25p2_vpdu_handle_harris_gps_location(ctx, P25P2_HARRIS_GPS_HEADER_OCTETS); break;
        default: break;
    }
}

static void
p25p2_vpdu_iter_block_59(p25p2_vpdu_ctx* ctx) {
    int opcode = (int)ctx->mac[1 + ctx->len_a];
    int mfid = (int)ctx->mac[2 + ctx->len_a];

    if (opcode == 0x90 && p25p2_vpdu_mfid_is_standard((uint8_t)mfid)) {
        p25p2_vpdu_handle_standard_group_regroup_voice_user_abbreviated(ctx);
        return;
    }

    if (mfid == 0x90 && p25p2_vpdu_opcode_is_vendor_partition(opcode)) {
        p25p2_vpdu_dispatch_motorola_vendor(ctx, opcode);
        return;
    }

    if (mfid == 0xA4 && p25p2_vpdu_opcode_is_vendor_partition(opcode)) {
        p25p2_vpdu_dispatch_harris_vendor(ctx, opcode);
    }
}

static int
p25p2_vpdu_is_standard_multifragment_base(int opcode) {
    switch (opcode) {
        case 0x71:
        case 0xF1:
        case 0xC7:
        case 0xCB:
        case 0xCD:
        case 0xCE:
        case 0xCF:
        case 0xD9:
        case 0xDB:
        case 0xDE:
        case 0xE0: return 1;
        default: return 0;
    }
}

static int
p25p2_vpdu_is_null_avoid_zero_bias(int opcode) {
    return opcode == 0x08;
}

enum {
    /* The Multi-Fragment CRC-16 closes a multi-fragment message: its last two data octets (TIA-102.BBAD-A §4.7). */
    P25P2_MULTIFRAG_CRC_OCTETS = 2,
};

/* The assembly of the LCCH on the current burst's logical channel. Its fragments come in consecutive bursts of that
   channel (TIA-102.BBAD-A §3), so it is kept per logical channel, not per the voice slot a SACCH's MAC names; the frame
   decoder ends it when a burst of that channel is lost, fails or is no LCCH (p25p2_frame.c). A dual LCCH, whose
   fragments alternate between the channels, is not followed: it needs the LCCH stream position the I-ISCH's LCH type
   bits give, which the ISCH decoder does not read (issue #874). */
static p25_mac_fragment_state_t*
p25p2_vpdu_frag_for_ctx(const p25p2_vpdu_ctx* ctx) {
    if (!ctx || !ctx->state) {
        return NULL;
    }
    return &ctx->state->p25_mac_frag[ctx->state->currentslot & 1];
}

static void
p25p2_vpdu_frag_clear(p25_mac_fragment_state_t* frag) {
    if (!frag) {
        return;
    }
    DSD_MEMSET(frag, 0, sizeof(*frag));
}

/* The message's octets, from Data Length (index 0) up to its Multi-Fragment CRC-16, which no handler reads as a
   field. */
static int
p25p2_vpdu_frag_payload_octets(const p25_mac_fragment_state_t* frag) {
    return frag ? (int)frag->collected - P25P2_MULTIFRAG_CRC_OCTETS : 0;
}

static int
p25p2_vpdu_frag_u8(const p25p2_vpdu_ctx* ctx, int idx) {
    const p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
    if (!frag || idx < 0 || idx >= p25p2_vpdu_frag_payload_octets(frag)) {
        return 0;
    }
    return (int)frag->data[idx];
}

static int
p25p2_vpdu_frag_u16(const p25p2_vpdu_ctx* ctx, int idx) {
    return (p25p2_vpdu_frag_u8(ctx, idx) << 8) | p25p2_vpdu_frag_u8(ctx, idx + 1);
}

static int
p25p2_vpdu_frag_u24(const p25p2_vpdu_ctx* ctx, int idx) {
    return (p25p2_vpdu_frag_u8(ctx, idx) << 16) | (p25p2_vpdu_frag_u8(ctx, idx + 1) << 8)
           | p25p2_vpdu_frag_u8(ctx, idx + 2);
}

static int
p25p2_vpdu_frag_fqid_wacn(const p25p2_vpdu_ctx* ctx, int idx) {
    return (p25p2_vpdu_frag_u8(ctx, idx) << 12) | (p25p2_vpdu_frag_u8(ctx, idx + 1) << 4)
           | ((p25p2_vpdu_frag_u8(ctx, idx + 2) & 0xF0) >> 4);
}

static int
p25p2_vpdu_frag_fqid_sysid(const p25p2_vpdu_ctx* ctx, int idx) {
    return ((p25p2_vpdu_frag_u8(ctx, idx + 2) & 0x0F) << 8) | p25p2_vpdu_frag_u8(ctx, idx + 3);
}

static int
p25p2_vpdu_frag_explicit_channel(const p25p2_vpdu_ctx* ctx, int idx) {
    int band = (p25p2_vpdu_frag_u8(ctx, idx) >> 4) & 0x0F;
    int number = ((p25p2_vpdu_frag_u8(ctx, idx) & 0x0F) << 8) | p25p2_vpdu_frag_u8(ctx, idx + 1);
    return (band << 12) | number;
}

static int
p25p2_vpdu_frag_has(const p25p2_vpdu_ctx* ctx, int count) {
    const p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
    return frag && count >= 0 && p25p2_vpdu_frag_payload_octets(frag) >= count;
}

static void p25p2_vpdu_multifrag_set_active(dsd_state* state, const char* fmt, ...) DSD_ATTR_FORMAT(printf, 2, 3);

static void
p25p2_vpdu_multifrag_set_active(dsd_state* state, const char* fmt, ...) {
    va_list ap;
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    if (!state || !fmt) {
        return;
    }
    va_start(ap, fmt);
    DSD_VSNPRINTF(notice, sizeof notice, fmt, ap);
    va_end(ap);
    const dsd_call_observation observation = dsd_call_observation_data(state->lastsynctype, 0U, 0U, 0U);
    (void)dsd_recent_activity_publish(state, 0U, &observation, notice, 0U);
}

static void
p25p2_vpdu_handle_multifrag_authentication_demand(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 16)) {
        const p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0x%02X invalid: short authentication demand",
                    (unsigned)(frag ? frag->opcode : 0U));
        return;
    }

    int target = p25p2_vpdu_frag_u24(ctx, 1);
    int target_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 4);
    int target_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 4);
    int target_id = p25p2_vpdu_frag_u24(ctx, 8);

    DSD_FPRINTF(stderr, "\n Authentication Demand - Multi-Fragment Complete");
    DSD_FPRINTF(stderr, "\n  Target [%d] SUID [%05X:%03X.%d] Seed [%02X%02X%02X%02X%02X]", target, target_wacn,
                target_sys, target_id, p25p2_vpdu_frag_u8(ctx, 11), p25p2_vpdu_frag_u8(ctx, 12),
                p25p2_vpdu_frag_u8(ctx, 13), p25p2_vpdu_frag_u8(ctx, 14), p25p2_vpdu_frag_u8(ctx, 15));
    if (p25p2_vpdu_frag_has(ctx, 26)) {
        DSD_FPRINTF(stderr, " Challenge [%02X%02X%02X%02X%02X]", p25p2_vpdu_frag_u8(ctx, 21),
                    p25p2_vpdu_frag_u8(ctx, 22), p25p2_vpdu_frag_u8(ctx, 23), p25p2_vpdu_frag_u8(ctx, 24),
                    p25p2_vpdu_frag_u8(ctx, 25));
    }
    p25p2_vpdu_multifrag_set_active(state, "AUTH-L Target: %d SUID: %05X:%03X.%d; ", target, target_wacn, target_sys,
                                    target_id);
}

static void
p25p2_vpdu_handle_multifrag_unit_to_unit_grant(p25p2_vpdu_ctx* ctx, int is_service_grant) {
    dsd_opts* opts = ctx->opts;
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 19)) {
        const p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0x%02X invalid: short unit-to-unit grant",
                    (unsigned)(frag ? frag->opcode : 0U));
        return;
    }

    int svc = p25p2_vpdu_frag_u8(ctx, 1);
    int source = p25p2_vpdu_frag_u24(ctx, 2);
    int source_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 5);
    int source_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 5);
    int channelt = p25p2_vpdu_frag_explicit_channel(ctx, 12);
    int channelr = p25p2_vpdu_frag_explicit_channel(ctx, 14);
    int target = p25p2_vpdu_frag_u24(ctx, 16);
    long int freq = 0;
    char suffix[32];

    DSD_FPRINTF(stderr, "\n Unit-to-Unit Voice Channel Grant%s - Extended LCCH Complete",
                is_service_grant ? "" : " Update");
    p25p2_vpdu_print_svc_no_state(opts, svc);
    DSD_FPRINTF(stderr, "\n  SVC [%02X] CHAN-T [%04X] CHAN-R [%04X] Target [%d] Source [%05X:%03X.%d/%d]", svc,
                channelt, channelr, target, source_wacn, source_sys, p25p2_vpdu_frag_u24(ctx, 9), source);

    freq = process_channel_to_freq(opts, state, channelt);
    if (p25p2_vpdu_channel_is_valid(channelr)) {
        (void)process_channel_to_freq(opts, state, channelr);
    }
    p25_format_chan_suffix(state, (uint16_t)channelt, -1, suffix, sizeof suffix);
    char src_text[24];
    p25p2_vpdu_publish_activityf(state, 0U, DSD_CALL_KIND_PRIVATE_VOICE, (uint64_t)target,
                                 p25_source_id_subscriber_or_zero((uint32_t)source), (uint16_t)channelt, freq,
                                 (uint16_t)svc, "%s Active Ch: %04X%s TGT: %d%s; ",
                                 is_service_grant ? "UU-SVC-L" : "UU-UP-L", channelt, suffix, target,
                                 p25p2_vpdu_source_fragment(src_text, sizeof src_text, source));

    const int dispatch =
        opts->trunk_tune_private_calls ? p25p2_vpdu_can_dispatch_grant(opts, state, freq) : P25P2_DISPATCH_NONE;
    if (dispatch != P25P2_DISPATCH_NONE) {
        p25p2_mac_handle_indiv(ctx, channelt, svc, target, source,
                               is_service_grant ? P25_SM_GRANT_PROVENANCE_ASSIGNMENT : P25_SM_GRANT_PROVENANCE_UPDATE,
                               /*policy_encrypted*/ -1, /*policy_data*/ -1, dispatch, 0);
    }
}

static void
p25p2_vpdu_handle_multifrag_call_alert(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 16)) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0xCB invalid: short call alert");
        return;
    }

    int source = p25p2_vpdu_frag_u24(ctx, 1);
    int source_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 4);
    int source_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 4);
    int target = p25p2_vpdu_frag_u24(ctx, 11);
    DSD_FPRINTF(stderr, "\n Call Alert - Extended LCCH Complete");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d/%d]", target, source_wacn, source_sys,
                p25p2_vpdu_frag_u24(ctx, 8), source);
    p25p2_vpdu_multifrag_set_active(state, "CALL-L Target: %d Source: %d; ", target, source);
}

static void
p25p2_vpdu_handle_multifrag_radio_unit_monitor(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 16)) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0xCD invalid: short radio unit monitor");
        return;
    }

    int transmit_time = p25p2_vpdu_frag_u8(ctx, 1);
    int silent = ((p25p2_vpdu_frag_u8(ctx, 2) & 0x80) != 0);
    int multiplier = p25p2_vpdu_frag_u8(ctx, 2) & 0x03;
    int target = p25p2_vpdu_frag_u24(ctx, 3);
    int source_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 6);
    int source_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 6);
    int source = p25p2_vpdu_frag_u24(ctx, 13);
    DSD_FPRINTF(stderr, "\n Radio Unit Monitor Command - Extended LCCH Complete");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d] Time [%d] Mult [%d]%s", target, source_wacn, source_sys,
                source, transmit_time, multiplier, silent ? " Silent" : "");
    p25p2_vpdu_multifrag_set_active(state, "RUM-L Target: %d Source: %d Time: %d Mult: %d%s; ", target, source,
                                    transmit_time, multiplier, silent ? " Silent" : "");
}

static void
p25p2_vpdu_handle_multifrag_message_update(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 16)) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0xCE invalid: short message update");
        return;
    }

    int message = p25p2_vpdu_frag_u16(ctx, 1);
    int target = p25p2_vpdu_frag_u24(ctx, 3);
    int source_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 6);
    int source_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 6);
    int source = p25p2_vpdu_frag_u24(ctx, 13);
    DSD_FPRINTF(stderr, "\n Message Update - Extended LCCH Complete");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d] Message [%04X]", target, source_wacn, source_sys, source,
                message);
    p25p2_vpdu_multifrag_set_active(state, "MSG-L Target: %d Source: %d Message: %04X; ", target, source, message);
}

static void
p25p2_vpdu_handle_multifrag_status_update(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 16)) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0xD9 invalid: short status update");
        return;
    }

    /* User Status, then Unit Status (TIA-102.AABC-D §2.3.29). */
    int user_status = p25p2_vpdu_frag_u8(ctx, 1);
    int unit_status = p25p2_vpdu_frag_u8(ctx, 2);
    int target = p25p2_vpdu_frag_u24(ctx, 3);
    int source_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 6);
    int source_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 6);
    int source = p25p2_vpdu_frag_u24(ctx, 13);
    DSD_FPRINTF(stderr, "\n Status Update - Extended LCCH Complete");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d] User [%02X] Unit [%02X]", target, source_wacn,
                source_sys, source, user_status, unit_status);
    p25p2_vpdu_multifrag_set_active(state, "STATUS-L Target: %d Source: %d User: %02X Unit: %02X; ", target, source,
                                    user_status, unit_status);
}

static void
p25p2_vpdu_handle_multifrag_status_query(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 16)) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0xDB invalid: short status query");
        return;
    }

    int target = p25p2_vpdu_frag_u24(ctx, 1);
    int source_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 4);
    int source_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 4);
    int source = p25p2_vpdu_frag_u24(ctx, 11);
    DSD_FPRINTF(stderr, "\n Status Query - Extended LCCH Complete");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d/%d]", target, source_wacn, source_sys,
                p25p2_vpdu_frag_u24(ctx, 8), source);
    p25p2_vpdu_multifrag_set_active(state, "STATUSQ-L Target: %d Source: %d; ", target, source);
}

static void
p25p2_vpdu_handle_multifrag_radio_unit_monitor_enhanced(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 19)) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0xDE invalid: short enhanced radio unit monitor");
        return;
    }

    int target = p25p2_vpdu_frag_u24(ctx, 1);
    int source_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 4);
    int source_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 4);
    int source_suid = p25p2_vpdu_frag_u24(ctx, 8);
    int silent = ((p25p2_vpdu_frag_u8(ctx, 11) & 0x80) != 0);
    int talkgroup_mode = ((p25p2_vpdu_frag_u8(ctx, 11) & 0x40) != 0);
    int transmit_time = p25p2_vpdu_frag_u8(ctx, 12);
    int key_id = p25p2_vpdu_frag_u16(ctx, 13);
    int algid = p25p2_vpdu_frag_u8(ctx, 15);
    int source = p25p2_vpdu_frag_u24(ctx, 16);
    DSD_FPRINTF(stderr, "\n Radio Unit Monitor Enhanced Command - Extended Complete");
    DSD_FPRINTF(stderr, "\n  Target [%d] Source [%05X:%03X.%d/%d] Time [%d] ALG [%02X] KID [%04X]%s%s", target,
                source_wacn, source_sys, source_suid, source, transmit_time, algid, key_id, silent ? " Silent" : "",
                talkgroup_mode ? " TG" : "");
    p25p2_vpdu_multifrag_set_active(state, "RUM-E-L Target: %d Source: %d Time: %d Alg: %02X Key: %04X%s%s; ", target,
                                    source, transmit_time, algid, key_id, silent ? " Silent" : "",
                                    talkgroup_mode ? " TG" : "");
}

static void
p25p2_vpdu_handle_multifrag_ack_response(p25p2_vpdu_ctx* ctx) {
    dsd_state* state = ctx->state;
    if (!p25p2_vpdu_frag_has(ctx, 22)) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment 0xE0 invalid: short acknowledge response");
        return;
    }

    int service_type = p25p2_vpdu_frag_u8(ctx, 1) & 0x3F;
    int source_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 2);
    int source_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 2);
    int source_suid = p25p2_vpdu_frag_u24(ctx, 6);
    int target_wacn = p25p2_vpdu_frag_fqid_wacn(ctx, 9);
    int target_sys = p25p2_vpdu_frag_fqid_sysid(ctx, 9);
    int target_suid = p25p2_vpdu_frag_u24(ctx, 13);
    int source = p25p2_vpdu_frag_u24(ctx, 16);
    int target = p25p2_vpdu_frag_u24(ctx, 19);
    DSD_FPRINTF(stderr, "\n Acknowledge Response FNE - Extended Complete");
    DSD_FPRINTF(stderr, "\n  Service [%02X] Target [%05X:%03X.%d/%d] Source [%05X:%03X.%d/%d]", service_type,
                target_wacn, target_sys, target_suid, target, source_wacn, source_sys, source_suid, source);
    p25p2_vpdu_multifrag_set_active(state, "ACK-L Target: %d Source: %d Service: %02X; ", target, source, service_type);
}

static void
p25p2_vpdu_handle_completed_multifragment(p25p2_vpdu_ctx* ctx) {
    const p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
    int opcode = frag ? (int)frag->opcode : 0;

    DSD_FPRINTF(stderr, "\n MAC Multi-Fragment Complete Opcode [%02X] DataLen [%d] Collected [%d]", opcode,
                frag ? (int)frag->data_len : 0, frag ? (int)frag->collected : 0);

    switch (opcode) {
        case 0x71:
        case 0xF1: p25p2_vpdu_handle_multifrag_authentication_demand(ctx); break;
        case 0xC7: p25p2_vpdu_handle_multifrag_unit_to_unit_grant(ctx, /*is_service_grant*/ 0); break;
        case 0xCB: p25p2_vpdu_handle_multifrag_call_alert(ctx); break;
        case 0xCD: p25p2_vpdu_handle_multifrag_radio_unit_monitor(ctx); break;
        case 0xCE: p25p2_vpdu_handle_multifrag_message_update(ctx); break;
        case 0xCF: p25p2_vpdu_handle_multifrag_unit_to_unit_grant(ctx, /*is_service_grant*/ 1); break;
        case 0xD9: p25p2_vpdu_handle_multifrag_status_update(ctx); break;
        case 0xDB: p25p2_vpdu_handle_multifrag_status_query(ctx); break;
        case 0xDE: p25p2_vpdu_handle_multifrag_radio_unit_monitor_enhanced(ctx); break;
        case 0xE0: p25p2_vpdu_handle_multifrag_ack_response(ctx); break;
        default: break;
    }
}

/* Whether the complete message's Multi-Fragment CRC-16 checks (TIA-102.BBAD-A §4.7): G(x) = x^16 + x^12 + x^5 + 1,
   inverted, the LCCH MAC PDU's CRC-16 (ComputeCrcCCITT16b()), over every data octet before it. Those are each
   fragment's PDU Contents less its B1/B2/MCO and Length octets, exactly what the assembly keeps. */
static int
p25p2_vpdu_frag_crc_ok(const p25_mac_fragment_state_t* frag) {
    uint8_t bits[(DSD_P25_MAC_FRAGMENT_MAX_OCTETS - P25P2_MULTIFRAG_CRC_OCTETS) * 8];
    const int covered = p25p2_vpdu_frag_payload_octets(frag);
    if (!frag || covered < 1 || (int)frag->collected != (int)frag->data_len) {
        return 0;
    }
    for (int i = 0; i < covered; i++) {
        for (int b = 0; b < 8; b++) {
            bits[(i * 8) + b] = (uint8_t)((frag->data[i] >> (7 - b)) & 1U);
        }
    }
    const uint16_t sent = (uint16_t)((frag->data[covered] << 8) | frag->data[covered + 1]);
    return ComputeCrcCCITT16b(bits, (unsigned int)(covered * 8)) == sent;
}

/* A message whose last fragment arrived decodes only when its Multi-Fragment CRC-16 checks: otherwise nothing past
   this note prints, publishes or changes state. The assembly ends either way. */
static void
p25p2_vpdu_finish_multifragment(p25p2_vpdu_ctx* ctx, p25_mac_fragment_state_t* frag) {
    if (p25p2_vpdu_frag_crc_ok(frag)) {
        p25p2_vpdu_handle_completed_multifragment(ctx);
    } else {
        DSD_FPRINTF(stderr,
                    "\n MAC Multi-Fragment Opcode [%02X] DataLen [%d]: Multi-Fragment CRC-16 failed; not decoded",
                    (unsigned)frag->opcode, (int)frag->data_len);
    }
    p25p2_vpdu_frag_clear(frag);
}

static int
p25p2_vpdu_frag_append(p25_mac_fragment_state_t* frag, const unsigned long long int* mac, int start, int len) {
    int count = len - 2;
    if (!frag || !mac || start < 0 || len < 3 || start + len > 24) {
        return 0;
    }
    int remaining = (int)frag->data_len - (int)frag->collected;
    if (remaining <= 0) {
        return 0;
    }
    if (count > remaining) {
        count = remaining;
    }

    for (int i = 0; i < count; i++) {
        frag->data[frag->collected++] = (uint8_t)(mac[start + 2 + i] & 0xFFU);
    }
    return 1;
}

static int
p25p2_vpdu_consume_multifragment_base(p25p2_vpdu_ctx* ctx, int opcode) {
    p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
    const unsigned long long int* mac = ctx->mac;
    int start = 1 + ctx->len_a;
    int len = ctx->len_b;
    int data_len = (start + 2 < 24) ? (int)(mac[start + 2] & 0xFFU) : 0;

    p25p2_vpdu_frag_clear(frag);
    if (len < 3 || data_len <= 0) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment base 0x%02X invalid length len=%d data=%d", opcode, len, data_len);
        return 1;
    }

    if (!frag) {
        return 1;
    }
    frag->active = 1;
    frag->opcode = (uint8_t)opcode;
    frag->data_len = (uint8_t)data_len;
    frag->collected = 0;
    if (!p25p2_vpdu_frag_append(frag, mac, start, len)) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment base 0x%02X invalid payload length len=%d", opcode, len);
        p25p2_vpdu_frag_clear(frag);
        return 1;
    }

    DSD_FPRINTF(stderr, "\n MAC Multi-Fragment Base Opcode [%02X] DataLen [%d] Collected [%d]", opcode,
                (int)frag->data_len, (int)frag->collected);
    if ((int)frag->collected >= (int)frag->data_len) {
        p25p2_vpdu_finish_multifragment(ctx, frag);
    }
    return 1;
}

static int
p25p2_vpdu_consume_multifragment_continuation(p25p2_vpdu_ctx* ctx) {
    p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
    const unsigned long long int* mac = ctx->mac;
    int start = 1 + ctx->len_a;
    int len = ctx->len_b;

    if (!frag || !frag->active) {
        DSD_FPRINTF(stderr, "\n MAC Multi-Fragment Continuation ignored: no active base");
        return 1;
    }
    if (!p25p2_vpdu_frag_append(frag, mac, start, len)) {
        DSD_FPRINTF(stderr, "\n MAC Multi-Fragment Continuation invalid length len=%d", len);
        p25p2_vpdu_frag_clear(frag);
        return 1;
    }

    DSD_FPRINTF(stderr, "\n MAC Multi-Fragment Continuation Opcode [%02X] DataLen [%d] Collected [%d]",
                (int)frag->opcode, (int)frag->data_len, (int)frag->collected);
    if ((int)frag->collected >= (int)frag->data_len) {
        p25p2_vpdu_finish_multifragment(ctx, frag);
    }
    return 1;
}

/* Whether a base or continuation fragment may join an assembly. Multi-fragment messages are only available on the
   LCCH (TIA-102.BBAD-A §3): a fragment heard on a FACCH or SACCH is dropped. So is one whose MAC PDU failed its CRC-16
   (-F lets the PDU through; p25p2_vpdu_note_lcch_pdu() has ended the assembly), and one of a superframe whose slot
   parity is unknown, which could join the other logical channel's assembly. */
static int
p25p2_vpdu_fragment_admitted(const p25p2_vpdu_ctx* ctx, int opcode) {
    const char* why = NULL;
    if (ctx->state->p2_is_lcch != 1) {
        why = "not on an LCCH";
    } else if (!ctx->crc_ok) {
        why = "CRC failed";
    } else if (p25p2_window_slot_unproven()) {
        why = "unaligned superframe";
    }
    if (why != NULL) {
        DSD_FPRINTF(stderr, "\n MAC multi-fragment [%02X] dropped: %s", opcode, why);
        return 0;
    }
    return 1;
}

/* An LCCH MAC PDU whose CRC-16 failed (-F lets it through) is a burst of the LCCH's stream that cannot be trusted:
   whatever it holds, the assembly it would continue ends. */
static void
p25p2_vpdu_note_lcch_pdu(const p25p2_vpdu_ctx* ctx) {
    if (ctx->state->p2_is_lcch != 1 || ctx->crc_ok) {
        return;
    }
    p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
    if (frag && frag->active) {
        DSD_FPRINTF(stderr, "\n MAC Multi-Fragment assembly cleared: LCCH CRC failed");
        p25p2_vpdu_frag_clear(frag);
    }
}

static int
p25p2_vpdu_consume_fragment_segment(p25p2_vpdu_ctx* ctx) {
    int opcode = (int)ctx->mac[1 + ctx->len_a];
    if (p25p2_vpdu_is_standard_multifragment_base(opcode) || opcode == 0x10) {
        if (!p25p2_vpdu_fragment_admitted(ctx, opcode)) {
            return 1;
        }
        return opcode == 0x10 ? p25p2_vpdu_consume_multifragment_continuation(ctx)
                              : p25p2_vpdu_consume_multifragment_base(ctx, opcode);
    }
    if (p25p2_vpdu_is_null_avoid_zero_bias(opcode)) {
        return 1;
    }
    if (opcode == 0x00 && ctx->iter_idx > 0) {
        return 1;
    }
    /* Another message in the LCCH's burst: the multi-fragment message is not continued there. A FACCH or SACCH is no
       burst of the LCCH's stream and leaves its assembly alone. */
    p25_mac_fragment_state_t* frag = p25p2_vpdu_frag_for_ctx(ctx);
    if (ctx->state->p2_is_lcch == 1 && frag && frag->active) {
        DSD_FPRINTF(stderr, "\n MAC Multi-Fragment assembly cleared by non-fragment opcode [%02X]", opcode);
        p25p2_vpdu_frag_clear(frag);
    }
    return 0;
}

static void
p25p2_vpdu_dispatch_blocks(p25p2_vpdu_ctx* ctx) {
    typedef void (*p25p2_vpdu_handler_fn)(p25p2_vpdu_ctx*);
    static const p25p2_vpdu_handler_fn handlers[] = {
        p25p2_vpdu_iter_block_01, p25p2_vpdu_iter_block_02, p25p2_vpdu_iter_block_03, p25p2_vpdu_iter_block_04,
        p25p2_vpdu_iter_block_05, p25p2_vpdu_iter_block_06, p25p2_vpdu_iter_block_07, p25p2_vpdu_iter_block_08,
        p25p2_vpdu_iter_block_09, p25p2_vpdu_iter_block_10, p25p2_vpdu_iter_block_11, p25p2_vpdu_iter_block_12,
        p25p2_vpdu_iter_block_13, p25p2_vpdu_iter_block_14, p25p2_vpdu_iter_block_17, p25p2_vpdu_iter_block_19,
        p25p2_vpdu_iter_block_20, p25p2_vpdu_iter_block_21, p25p2_vpdu_iter_block_22, p25p2_vpdu_iter_block_23,
        p25p2_vpdu_iter_block_24, p25p2_vpdu_iter_block_25, p25p2_vpdu_iter_block_26, p25p2_vpdu_iter_block_27,
        p25p2_vpdu_iter_block_28, p25p2_vpdu_iter_block_29, p25p2_vpdu_iter_block_30, p25p2_vpdu_iter_block_31,
        p25p2_vpdu_iter_block_32, p25p2_vpdu_iter_block_33, p25p2_vpdu_iter_block_34, p25p2_vpdu_iter_block_35,
        p25p2_vpdu_iter_block_36, p25p2_vpdu_iter_block_37, p25p2_vpdu_iter_block_38, p25p2_vpdu_iter_block_39,
        p25p2_vpdu_iter_block_40, p25p2_vpdu_iter_block_41, p25p2_vpdu_iter_block_43, p25p2_vpdu_iter_block_44,
        p25p2_vpdu_iter_block_45, p25p2_vpdu_iter_block_46, p25p2_vpdu_iter_block_47, p25p2_vpdu_iter_block_48,
        p25p2_vpdu_iter_block_49, p25p2_vpdu_iter_block_50, p25p2_vpdu_iter_block_51, p25p2_vpdu_iter_block_52,
        p25p2_vpdu_iter_block_53, p25p2_vpdu_iter_block_54, p25p2_vpdu_iter_block_55, p25p2_vpdu_iter_block_56,
        p25p2_vpdu_iter_block_57, p25p2_vpdu_iter_block_58, p25p2_vpdu_iter_block_59,
    };
    const size_t handler_count = sizeof(handlers) / sizeof(handlers[0]);
    for (size_t h = 0; h < handler_count; h++) {
        if (ctx->end_pdu || ctx->skip_rest) {
            return;
        }
        handlers[h](ctx);
    }
}

static int
p25p2_vpdu_select_segment(p25p2_vpdu_ctx* ctx, int index) {
    if (!ctx || !ctx->mac_res) {
        return 0;
    }
    // The segments the result holds: never more than its array, whatever the count says.
    const int count =
        ctx->mac_res->segment_count < P25P2_MAC_MAX_SEGMENTS ? ctx->mac_res->segment_count : P25P2_MAC_MAX_SEGMENTS;
    if (index < 0 || index >= count) {
        return 0;
    }
    // A segment offset must address a real octet; handlers add fixed field offsets to it.
    if (ctx->mac_res->segments[index].offset < 0 || ctx->mac_res->segments[index].offset >= P25P2_MAC_OCTETS) {
        return 0;
    }
    ctx->len_a = ctx->mac_res->segments[index].offset;
    ctx->len_b = ctx->mac_res->segments[index].length;
    ctx->len_c = (index + 1 < count) ? ctx->mac_res->segments[index + 1].length : 0;
    return ctx->len_b > 0;
}

static void
p25p2_vpdu_print_payload(const dsd_opts* opts, const unsigned long long int mac[24]) {
    if (opts->payload != 1 || mac[1] == 0) {
        return;
    }

    DSD_FPRINTF(stderr, "%s", KCYN);
    DSD_FPRINTF(stderr, "\n P25 PDU Payload\n  ");
    for (int bi = 0; bi < 24; bi++) {
        DSD_FPRINTF(stderr, "[%02llX]", mac[bi]);
        if (bi == 11) {
            DSD_FPRINTF(stderr, "\n  ");
        }
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

enum {
    /* A Phase 1 TSBK in MAC form is one message of 9 octets, MAC[1..9]: the opcode and TSBK octets 2-9. */
    P25P2_VPDU_BRIDGED_P1_LEN = 9,
};

/* A Phase 1 TSBK opcode with no single-block layout, while its Phase 2 opcode has a handler: that handler would read a
   Phase 2 layout (and octets past the TSBK) the TSBK does not carry, and could write its fields to the network tables,
   so its octets print raw instead. TIA-102.AABC-D's OSP list has 0x01 and 0x0C reserved and 0x12 / 0x13 obsolete, and
   defines 0x1E (§6.2.34), 0x31 (§6.2.30) and 0x37 (§6.2.26) as multi-block messages only. NULL for every other
   opcode. */
static const char*
p25p2_vpdu_bridged_p1_raw_name(int opcode) {
    switch (opcode) {
        case 0x41:
        case 0x4C: return "Reserved opcode";
        case 0x52: return "Group Data Channel Announcement (obsolete)";
        case 0x53: return "Group Data Channel Announcement - Explicit (obsolete)";
        case 0x5E: return "Radio Unit Monitor Enhanced Command";
        case 0x71: return "Authentication Demand";
        case 0x77: return "Roaming Address Update";
        default: return NULL;
    }
}

static int
p25p2_vpdu_print_bridged_p1_raw(const p25p2_vpdu_ctx* ctx) {
    const int opcode = (int)ctx->mac[1];
    const char* name = p25p2_vpdu_bridged_p1_raw_name(opcode);
    if (name == NULL) {
        return 0;
    }
    DSD_FPRINTF(stderr, "\n Phase 1 TSBK %02X %s - not decoded\n  Octets 2-9 [", opcode & 0x3F, name);
    for (int bi = 2; bi <= P25P2_VPDU_BRIDGED_P1_LEN; bi++) {
        DSD_FPRINTF(stderr, "%s%02llX", bi > 2 ? " " : "", ctx->mac[bi]);
    }
    DSD_FPRINTF(stderr, "]");
    return 1;
}

static void
p25p2_vpdu_dispatch_segment(p25p2_vpdu_ctx* ctx) {
    if (p25p2_vpdu_is_bridged_p1(ctx)) {
        /* One TSBK is never a piece of a Phase 2 multi-fragment message: it neither starts, continues, ends nor
           clears an assembly. */
        if (!p25p2_vpdu_print_bridged_p1_raw(ctx)) {
            p25p2_vpdu_dispatch_blocks(ctx);
        }
        return;
    }
    if (!p25p2_vpdu_consume_fragment_segment(ctx)) {
        p25p2_vpdu_dispatch_blocks(ctx);
    }
}

static void
p25p2_vpdu_run(p25p2_vpdu_ctx* ctx) {
    p25p2_vpdu_emit_json(ctx);
    p25p2_vpdu_lcch_signal_update(ctx);
    p25p2_vpdu_note_lcch_pdu(ctx);
    if (!p25p2_vpdu_validate_len_and_warn(ctx)) {
        ctx->end_pdu = 1;
    }

    const p25p2_retune_token token = p25p2_retune_token_now();
    for (int segment_idx = 0; !ctx->end_pdu && segment_idx < ctx->mac_res->segment_count; segment_idx++) {
        ctx->skip_rest = 0;
        ctx->iter_idx = segment_idx;
        if (!p25p2_vpdu_select_segment(ctx, segment_idx)) {
            break;
        }
        p25p2_vpdu_dispatch_segment(ctx);
        // A segment that retuned (a grant, a return to the control channel) left this channel: the PDU's later
        // segments describe the one left, so none of them may act on the new assignment (issue #651).
        if (p25p2_retune_token_changed(&token)) {
            break;
        }
    }

    ctx->state->p2_is_lcch = 0;
    p25p2_vpdu_print_payload(ctx->opts, ctx->mac);
}

void
process_MAC_VPDU(dsd_opts* opts, dsd_state* state, int type, p25_mac_pdu_type pdu_type,
                 unsigned long long int mac[24]) {
    process_MAC_VPDU_crc(opts, state, type, pdu_type, mac, 1);
}

void
process_MAC_VPDU_crc(dsd_opts* opts, dsd_state* state, int type, p25_mac_pdu_type pdu_type,
                     unsigned long long int mac[24], int crc_ok) {
    state->p25_p2_pdu_released_slots = 0U;
    unsigned long long int mac_octets[P25P2_MAC_STAGING_OCTETS] = {0};
    for (int bi = 0; bi < P25P2_MAC_OCTETS; bi++) {
        mac_octets[bi] = mac[bi] & 0xFFu;
    }
    const unsigned long long int* MAC = mac_octets;
    // Handle variable content MAC PDUs. Keep the outer PDU type distinct from
    // the SACCH/FACCH transport so voice-user blocks retain their provenance.

    //b values - 0 = Unique TDMA Message,  1 Phase 1 OSP/ISP abbreviated
    // 2 = Manufacturer Message, 3 Phase 1 OSP/ISP extended/explicit

    struct p25p2_mac_result mac_res;
    if (p25p2_mac_parse_span(type, p25p2_mac_span(type, state->p2_is_lcch == 1), MAC, &mac_res) != 0) {
        return;
    }
    const int initial_len_a = (mac_res.segment_count > 0) ? mac_res.segments[0].offset : 0;
    const int initial_len_b = (mac_res.segment_count > 0) ? mac_res.segments[0].length : 0;
    const int initial_len_c =
        (mac_res.segment_count > 1) ? mac_res.segments[1].length : ((mac_res.segment_count == 0) ? mac_res.span : 0);

    p25p2_vpdu_ctx ctx = {
        .opts = opts,
        .state = state,
        .type = type,
        .pdu_type = pdu_type,
        .mac = mac_octets,
        .mac_res = &mac_res,
        .len_a = initial_len_a,
        .len_b = initial_len_b,
        .len_c = initial_len_c,
        .slot = (type == 1) ? p25_sacch_to_voice_slot(state->currentslot) : state->currentslot,
        .skip_rest = 0,
        .end_pdu = 0,
        .iter_idx = 0,
        .crc_ok = crc_ok != 0,
        .bridged_p1 = 0,
    };
    p25p2_vpdu_run(&ctx);
}

void
process_MAC_VPDU_bridged_p1(dsd_opts* opts, dsd_state* state, unsigned long long int mac[24]) {
    /* The TSBK's octets and nothing else: a handler reading past them finds zeros, never stale or foreign octets. */
    unsigned long long int mac_octets[P25P2_MAC_STAGING_OCTETS] = {0};
    for (int bi = 0; bi <= P25P2_VPDU_BRIDGED_P1_LEN; bi++) {
        mac_octets[bi] = mac[bi] & 0xFFu;
    }

    /* One message, MAC[1..9]: a TSBK is a single bounded structure (TIA-102.AABC-D), so the Phase 2 length table,
       which would split a short opcode's trailing octets off as a second message, does not apply. */
    struct p25p2_mac_result mac_res;
    DSD_MEMSET(&mac_res, 0, sizeof(mac_res));
    mac_res.type = 0;
    mac_res.span = P25P2_VPDU_BRIDGED_P1_LEN;
    mac_res.opcode = (uint8_t)mac_octets[1];
    mac_res.segment_count = 1;
    mac_res.segments[0].offset = 0;
    mac_res.segments[0].length = P25P2_VPDU_BRIDGED_P1_LEN;

    p25p2_vpdu_ctx ctx = {
        .opts = opts,
        .state = state,
        .type = 0,
        .pdu_type = P25_MAC_PDU_SIGNAL,
        .mac = mac_octets,
        .mac_res = &mac_res,
        .len_a = 0,
        .len_b = P25P2_VPDU_BRIDGED_P1_LEN,
        .len_c = 0,
        .slot = state->currentslot,
        .skip_rest = 0,
        .end_pdu = 0,
        .iter_idx = 0,
        .crc_ok = 1, /* the TSBK decoder dispatches only blocks that passed their CRC (p25p1_tsbk.c) */
        .bridged_p1 = 1,
    };
    p25p2_vpdu_run(&ctx);
}

// Local bounded append helper (reused pattern across modules)
static inline void
dsd_append(char* dst, size_t dstsz, const char* src) {
    if (!dst || !src || dstsz == 0) {
        return;
    }
    size_t len = strlen(dst);
    if (len >= dstsz) {
        return;
    }
    DSD_SNPRINTF(dst + len, dstsz - len, "%s", src);
}
