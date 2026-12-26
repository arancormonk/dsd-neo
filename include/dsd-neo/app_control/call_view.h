// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Frontend-neutral decisions about what a per-slot call line should say.
 *
 * The canonical call state keeps an ended epoch on the slot indefinitely -- the
 * reacquisition window, the terminator heal and the history layer all read it after
 * the transmission is over, and nothing ages it out. A status surface wants the
 * opposite: it is about what is on the air now, so it has to decide for itself when a
 * retained epoch stops being news. This is that decision, shared so the Qt panel, the
 * Android notification, the API call feed and the terminal's TETRA call block cannot drift
 * apart. The terminal's P25/DMR slot rows read the call-state snapshot themselves: they mix
 * the call with per-slot decoder state (burst type, payload crypto, embedded GPS).
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_CALL_VIEW_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_CALL_VIEW_H_

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief What a slot line is reporting. */
enum {
    DSD_APP_CALL_LINE_NONE = 0, /**< Nothing has ever been observed on this slot. */
    DSD_APP_CALL_LINE_IDLE,     /**< Quiet: never active, or ended long enough ago. */
    DSD_APP_CALL_LINE_ACTIVE,   /**< A call epoch is open. */
    DSD_APP_CALL_LINE_ENDED,    /**< A call ended within the hold window. */
};

/**
 * @brief Seconds an ended epoch stays on the slot line before it reads as idle.
 *
 * Long enough to catch the end of a call glanced at a moment late, short enough that a
 * quiet channel does not keep advertising a transmission that finished minutes ago.
 *
 * Derived from DSD_RECENT_ACTIVITY_TTL_MS rather than restated as its own literal: the
 * two decay windows have to agree, and a second literal is a promise the compiler cannot
 * keep -- retuning the recent-activity TTL would silently leave the slot line holding an
 * ended call past the point the frequency behind it expired.
 */
#define DSD_APP_CALL_LINE_ENDED_HOLD_S ((double)DSD_RECENT_ACTIVITY_TTL_MS / 1000.0)

/**
 * @brief Seconds a sync label survives a frame that found none.
 *
 * getFrameSync() re-stamps @c state->synctype every engine iteration and answers NONE
 * whenever the current search window found nothing, which on a control channel is most of
 * them. Sampled raw, the protocol label blinks on and off between polls.
 *
 * Shared for the same reason the ended hold is: the Qt panel and the Android notification
 * both decay this field, and a second literal is a promise the compiler cannot keep --
 * retuning one would leave the two surfaces disagreeing about when a session stops
 * reading as locked.
 */
#define DSD_APP_SYNC_HOLD_S            3.0

enum {
    /**
     * @brief Size of @ref dsd_app_slot_call::name.
     *
     * Its own constant rather than DSD_CALL_IDENTITY_TEXT_SIZE, because the two fields
     * are copied from differently sized sources: @c name comes from a CSV import, held
     * in @c Event_History::t_name as a @c char[200], while @c tg_text and the source identity
     * come from the canonical call state's @c char[DSD_CALL_IDENTITY_TEXT_SIZE] fields.
     * Sizing @c name like the other two silently cut a long talkgroup alias down to 63
     * characters on its way to the hero panel.
     */
    DSD_APP_CALL_NAME_SIZE = 200,
    /** Source label plus OTA callsign/ID in parentheses, including the terminator. */
    DSD_APP_CALL_SOURCE_SIZE = DSD_APP_CALL_NAME_SIZE + DSD_CALL_IDENTITY_TEXT_SIZE + 3,
    /**
     * Width of @c channel: the scan channel label the event layer stamps on history rows
     * (@c Event_History::channel_label, sized by @c DSD_CHANNEL_LABEL_SIZE in core). Copied
     * here for the same reason as @c DSD_APP_CALL_NAME_SIZE and pinned by a static assert.
     */
    DSD_APP_CALL_CHANNEL_SIZE = 64,
    /** Width of @c protocol_label: the longest protocol name it holds ("ProVoice"), plus room and a NUL. */
    DSD_APP_CALL_PROTOCOL_SIZE = 16,
};

/**
 * @brief Display-ready identity for one slot.
 *
 * Crypto is carried as @c algid / @c kid rather than as formatted text: each frontend
 * words it differently, and a formatted string here would force one wording on all.
 */
typedef struct {
    int state; /**< One of the DSD_APP_CALL_LINE_* values. */
    /**
     * What to headline the call as, in the order the call history uses: the CSV-imported
     * group name staged for this talkgroup, else a textual target, else the scan channel
     * the call was heard on (@c channel), else @c tg_text. A group call of which only the source
     * is known, and a played one that names no target, has its protocol's name (dsd_call_unnamed_name()). An analog call
     * has no target: its service label, else
     * @c channel, else the mode it was heard in, "NFM" or "AM", or "Analog" when the mode is unknown (audio input).
     */
    char name[DSD_APP_CALL_NAME_SIZE];
    /**
     * The target as decoded: its text, else the OTA id in decimal. Empty when neither decoded -- never "0", which
     * would read as a talkgroup numbered zero.
     */
    char tg_text[DSD_CALL_IDENTITY_TEXT_SIZE];
    /**
     * The target's own label: the talkgroup's (a private call's: the target radio's) as the event layer staged it for
     * this call, or cached it on the ended epoch. Independent of @c name, which a service label or the scan channel can
     * headline instead. Empty when no row names the target.
     */
    char tg_label[DSD_APP_CALL_NAME_SIZE];
    /**
     * Resolved source label with the OTA identity, or the OTA identity alone. Empty when no source decoded -- never
     * "0", which would read as a radio numbered zero.
     */
    char src_text[DSD_APP_CALL_SOURCE_SIZE];
    /** The source radio's label alone, without its id (see @c src_text). Empty when none names it. */
    char src_label[DSD_SOURCE_ALIAS_NAME_MAX];
    /**
     * The scan channel the epoch was heard on: the @c -Y row name or the trunk-scan target
     * id, as staged on the slot's active history row. Empty when the receiver is not
     * scanning. Carried separately from @c name so a surface can show it beside a call
     * that has a name of its own.
     */
    char channel[DSD_APP_CALL_CHANNEL_SIZE];
    char service[DSD_SERVICE_LABEL_SIZE];
    /**
     * The protocol's display name ("TETRA", "ProVoice", "X2-TDMA", "P25p2", "DMR", ...), what a surface headlines a call
     * no party named with ("TETRA call"). Empty for analog, whose channel names its call, and on other lines.
     */
    char protocol_label[DSD_APP_CALL_PROTOCOL_SIZE];
    dsd_receive_identity receive_identity;
    uint64_t tg_id;      /**< OTA target when one decoded, else the policy-resolved id. */
    uint64_t src_id;     /**< OTA source id; 0 when none decoded. */
    double started_m;    /**< Exact monotonic epoch start for ACTIVE and ENDED lines; 0 on other lines. */
    uint32_t elapsed_ms; /**< Since the epoch started; frozen at the end for ENDED. */
    uint32_t hold_id; /**< What a Hold of this call sends (dsd_tg_hold_id_of_snapshot(), not of @c tg_id); 0: none. */
    uint32_t skip_target; /**< The talkgroup a Skip of this call skips (dsd_app_call_skip_target()); 0: none. */
    uint32_t
        lockout_target; /**< The talkgroup a Lock out of this call locks out (dsd_app_call_lockout_target()); 0: none. */
    uint8_t skip_refusal; /**< Why @c skip_target is 0: a dsd_app_call_action_refusal; 0 on a line with no call. */
    uint8_t
        lockout_refusal; /**< Why @c lockout_target is 0: a dsd_app_call_action_refusal; 0 on a line with no call. */
    /** The call's working ALG ID and key id as the record holds them (raw: an API reports them as they are). A display
        shows @c shown_kid and @c shown_alg only where @c kid_known / @c alg_known say they name one (issue #995). */
    uint16_t kid;
    uint8_t algid;
    /** 1 when the call's own messages named its key ID (dsd_call_snapshot_key_id()), which is then @c shown_kid. */
    uint8_t kid_known;
    /** 1 when the call names an algorithm to show (dsd_call_snapshot_shown_algorithm()), which is then @c shown_alg. */
    uint8_t alg_known;
    /** The algorithm to show: the one the message naming the key ID named, else the algorithm in use (issue #1063). */
    uint8_t shown_alg;
    uint16_t shown_kid;
    uint8_t kind; /**< dsd_call_kind of the call: a frontend words a private call or speech of no known kind apart. */
    uint8_t emergency;
    uint8_t priority;
    uint8_t has_service_metadata; /**< Distinguishes an observed zero from unknown service metadata. */
    uint8_t enc;                  /**< Non-zero when the call reads as encrypted over the air. */
    /**
     * 1 for a shown line that names no party (no target, source or texts): a DMR call whose IDs could not be read while
     * its voice is fresh, and X2-TDMA, ProVoice and TETRA calls shown on their own exemptions. 0 for an analog call,
     * which its channel or mode names, and on other lines. dsd_app_lead_slot() ranks such a call after a named one.
     */
    uint8_t identityless;
} dsd_app_slot_call;

/**
 * @brief Why a call offers no Skip or Lock out (dsd_app_call_skip_target(), dsd_app_call_lockout_target()).
 *
 * The values are what the Qt frontend's slotNSkipRefusal and slotNLockoutRefusal carry to QML: keep them stable.
 */
typedef enum {
    DSD_APP_CALL_ACTION_OK = 0,           /**< The action can act on the call. */
    DSD_APP_CALL_ACTION_ENDED = 1,        /**< No call is active: an ended call or none. */
    DSD_APP_CALL_ACTION_PROTOCOL = 2,     /**< EDACS and ProVoice have no skip and no lockout. */
    DSD_APP_CALL_ACTION_NO_TALKGROUP = 3, /**< The call has no talkgroup number (or none within 32 bits). */
    DSD_APP_CALL_ACTION_PRIVATE = 4,      /**< Lock out only: a private call's target is a radio, not a talkgroup. */
    DSD_APP_CALL_ACTION_CALLSIGN = 5,     /**< Addressed by callsign (M17, D-STAR, YSF): its number is no talkgroup. */
    DSD_APP_CALL_ACTION_FILE = 6, /**< The call plays from a file (-r), where the decoder takes no such action. */
} dsd_app_call_action_refusal;

/**
 * @brief The talkgroup a Skip of @p call acts on, or 0 with the reason in @p why (may be NULL).
 *
 * The decoder's Skip handler and every frontend's Skip button decide by this, so a button is offered exactly when the
 * command can act. The ACTIVE call's target, over the air when one decoded, else the policy's, 1..UINT32_MAX, with a
 * source within 32 bits; never a callsign family's address (dsd_tg_protocol_names_by_callsign()), which a short
 * callsign can encode to a number that is also a talkgroup's. A NULL @p call reads as no call (DSD_APP_CALL_ACTION_ENDED).
 */
uint32_t dsd_app_call_skip_target(const dsd_call_snapshot* call, int* why);

/**
 * @brief Offer no Hold, Skip or Lock out of the call on @p line, which plays from a file (dsd_app_input_plays_files()):
 * the targets go to 0 and an open call's refusals to DSD_APP_CALL_ACTION_FILE.
 */
void dsd_app_slot_call_from_file(dsd_app_slot_call* line);

/**
 * @brief The talkgroup a Lock out (Avoid TG) of @p call acts on, or 0 with the reason in @p why (may be NULL).
 *
 * As dsd_app_call_skip_target(), without the source condition, and refusing a private call, whose target is a radio
 * (DSD_APP_CALL_ACTION_PRIVATE).
 */
uint32_t dsd_app_call_lockout_target(const dsd_call_snapshot* call, int* why);

/**
 * @brief Whether the receive policy withholds @p call from every display (issue #637): its filters reject the call, or
 * are still checking the code it carries.
 *
 * The line reads such a call as idle (dsd_app_call_line_state()). A frontend that reads a canonical snapshot itself asks
 * this before it shows any of it: a withheld call names no party, key or policy anywhere.
 */
static inline int
dsd_app_call_withheld(const dsd_call_snapshot* call) {
    return (call != NULL
            && (call->receive_verdict == DSD_RECEIVE_CHECKING || call->receive_verdict == DSD_RECEIVE_REJECTED))
               ? 1
               : 0;
}

/**
 * @brief Fold a call-state lookup into what the line should show.
 *
 * @param lookup Result of dsd_call_state_get(); <= 0 means no epoch on the slot.
 * @param call   The snapshot it filled in. Only read when @p lookup is positive.
 * @param now_m  Decode-clock monotonic seconds (dsd_decode_now_mono_s()), the clock call_state stamps
 *               @c ended_m from.
 * @param hold_s How long an ended epoch is held; see @ref DSD_APP_CALL_LINE_ENDED_HOLD_S.
 *
 * A negative age -- an end stamped a hair ahead of the poll -- counts as fresh rather
 * than as an expiry, which is what the comparison would say for age zero too.
 */
int dsd_app_call_line_state(int lookup, const dsd_call_snapshot* call, double now_m, double hold_s);

/**
 * @brief Fill @p out with the display-ready identity for @p slot.
 *
 * Zeroes @p out first, so a slot with nothing on it yields DSD_APP_CALL_LINE_NONE and
 * empty text. Safe with a NULL @p state; a NULL @p out is a no-op.
 */
void dsd_app_slot_call_view(const dsd_state* state, uint8_t slot, double now_m, dsd_app_slot_call* out);

/**
 * @brief Which slot's call should headline a surface with room for only one.
 *
 * The Qt hero panel and the Android notification each show a single call and each has
 * to answer this. Stated once per frontend it is a rule that drifts -- and it did: two
 * surfaces reading the same record named different units on a TDMA system with both
 * slots up, which is routine on DMR and P25 Phase 2.
 *
 * An ACTIVE line outranks an ENDED one. Among ACTIVE lines a named one outranks one
 * that names no party (below); within each of those two classes the earliest exact
 * epoch start wins, keeping the headline while later calls open on other slots, and
 * exact ties and a NULL @p started_m fall back to the lowest index. Among ENDED lines
 * the lowest index wins, regardless of start time.
 *
 * Compare the exact start, not truncated elapsed milliseconds: starts less than a
 * millisecond apart can alternate between tied and distinct elapsed values as readers
 * sample them. A remembered lead can also diverge when a slower reader misses an
 * end/restart gap. Exact starts give every reader the same order at any sampling instant;
 * epoch ids cannot order slots because each slot has its own counter.
 *
 * A named ACTIVE line outranks one that names no party (@p identityless, dsd_app_slot_call::identityless): a DMR
 * call whose IDs could not be read, shown while its voice is fresh, never takes the headline from a call the user can
 * act on by name, whatever their starts (with a NULL @p started_m too); among lines that name no party the earliest
 * start, then the lowest index, wins in the same way.
 *
 * An identity-less epoch dsd_app_slot_call_view() does not show (one with no decoded voice, a stale one) reads IDLE.
 * If it gains identity late, its line becomes ACTIVE with its true, earlier start and takes the headline once. It is
 * the earlier transmission, and this late-identity takeover is accepted.
 *
 * Takes parallel arrays because the Qt model keeps a slot struct of its own.
 *
 * @param line_states  Array of @p count DSD_APP_CALL_LINE_* values, indexed by slot.
 * @param started_m    Parallel exact epoch starts in monotonic seconds, or NULL.
 * @param identityless Parallel dsd_app_slot_call::identityless flags, or NULL: every line named.
 * @param count        Number of entries in each supplied array.
 * @return Index of the headline slot, or -1 when no slot has anything to show and when
 *         @p line_states is NULL.
 */
int dsd_app_lead_slot(const int* line_states, const double* started_m, const uint8_t* identityless, unsigned count);

/**
 * @brief The voice-channel frequency in Hz, or 0 when none resolves.
 *
 * Four sources in precedence order: an active P25 call epoch carrying its own frequency,
 * then @c trunk_vc_freq[0], then @c p25_vc_freq[0], then the newest live recent-activity
 * entry -- either its own frequency or a "Ch:" token resolved through @c trunk_chan_map.
 *
 * The tuner centre is deliberately not in this chain. On a trunked system a retune moves
 * the centre out from under the call, so it is not a proxy for the voice channel.
 */
long int dsd_app_vc_freq(const dsd_state* state);

/**
 * @brief The control-channel frequency in Hz, or 0 when none is known.
 *
 * A different value from @ref dsd_app_vc_freq: on a tuned trunked system the decoder is
 * sitting on the voice channel while the control channel is where it will return.
 */
long int dsd_app_cc_freq(const dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_CALL_VIEW_H_ */
