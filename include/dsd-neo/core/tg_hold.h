// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file
 * @brief Which numbers a talkgroup hold (`dsd_state::tg_hold`) can name.
 *
 * A hold names a numeric talkgroup or radio ID. Every such ID a decoder reports fits 24 bits: P25 talkgroups and patch
 * groups 16 and units 24, DMR 24, TETRA SSI 24, dPMR 24, NXDN 16, EDACS 11-bit groups and 14-bit radios (standard) or
 * 16 and 20 bits (EA). Every writer of the hold (the command queue, the CLI, the terminal prompt, the frontends) takes
 * only a value in that range, so a number past it is refused where it is entered, never narrowed into another ID.
 *
 * The callsign families (M17, D-STAR, YSF) address calls by callsign. M17 publishes its 48-bit encoded destination
 * as the call's target, which is an address, not an ID a hold can match, so a call of those families offers no hold.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_TG_HOLD_H_
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_TG_HOLD_H_

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The largest ID a hold names (24 bits). */
#define DSD_TG_HOLD_ID_MAX 0xFFFFFFU

/** Whether @p id can be held: 1..DSD_TG_HOLD_ID_MAX. 0 is "no hold", never an ID. */
static inline int
dsd_tg_hold_id_valid(uint64_t id) {
    return id != 0U && id <= DSD_TG_HOLD_ID_MAX;
}

/**
 * @brief Whether a call heard by sync type @p protocol is addressed by callsign (M17, D-STAR, YSF): its number, if it
 * has one, is an address (M17's encoded destination), never a talkgroup or radio ID that a hold, a skip or a lockout
 * can name.
 */
static inline int
dsd_tg_protocol_names_by_callsign(int protocol) {
    return DSD_SYNC_IS_M17(protocol) || DSD_SYNC_IS_DSTAR(protocol) || DSD_SYNC_IS_YSF(protocol);
}

/**
 * @brief The ID that holds a call heard by sync type @p protocol with the number @p id, or 0 when it cannot be held.
 *
 * 0 for a callsign family (dsd_tg_protocol_names_by_callsign()), whatever the number, and for a number
 * dsd_tg_hold_id_valid() refuses.
 */
static inline uint32_t
dsd_tg_hold_id_of_call(int protocol, uint64_t id) {
    if (dsd_tg_protocol_names_by_callsign(protocol) || !dsd_tg_hold_id_valid(id)) {
        return 0U;
    }
    return (uint32_t)id;
}

/**
 * @brief The ID a Hold of @p call sends, or 0 when no hold can name it: the one choice of every Hold that takes a live
 * call (TG_HOLD_TOGGLE, the terminal's hold keys, the frontends' slot views).
 *
 * The call's admitted talkgroup or radio (its policy target, the over-the-air target standing in: a P25 patch call is
 * held by the member it was admitted for, as the policy judges it). With no target known, a private call's caller (the
 * policy holds a private call by either party); any other call without a target gives 0 (a standard ProVoice call's
 * source was once held, which the audio gate, judging a group call by its target, then muted). A target that is known
 * but cannot be held (a callsign address, a number past 24 bits) gives 0, never the source, and an EDACS all-call
 * gives 0. @p ea_mode is dsd_state::ea_mode, kept for the callers.
 */
static inline uint32_t
dsd_tg_hold_id_of_snapshot(const dsd_call_snapshot* call, int ea_mode) {
    if (!call) {
        return 0U;
    }
    /* An EDACS all-call (ProVoice digital or EDACS analog, flagged in its service options) names no talkgroup and
       matches no Hold, so it offers none: neither its sender nor a target a previous grant on the channel left in
       the call's state. The flag is EDACS's own, so it is read on EDACS calls only. */
    if (DSD_SYNC_IS_EDACS(call->protocol) && call->has_service_metadata != 0U
        && (call->service_options & EDACS_IS_ALL_CALL) != 0U) {
        return 0U;
    }
    const uint64_t target = call->policy_target_id != 0U ? call->policy_target_id : call->ota_target_id;
    if (target != 0U) {
        return dsd_tg_hold_id_of_call(call->protocol, target);
    }
    /* A private call's caller: the policy holds a private call by either party. Never another call's source: the
       audio gate judges a group call by its target alone, so a Hold on its source would mute the very call. */
    if (call->kind == DSD_CALL_KIND_PRIVATE_VOICE) {
        return dsd_tg_hold_id_of_call(call->protocol, call->ota_source_id);
    }
    (void)ea_mode;
    return 0U;
}

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_TG_HOLD_H_ */
