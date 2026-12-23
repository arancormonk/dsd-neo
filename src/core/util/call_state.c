// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/call_channel.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/heard_talkgroup.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/received_identity_site.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/tetra_publication.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/receive_policy.h>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/platform/posix_compat.h>
#include "call_state_internal.h"
#include "dsd-neo/core/sync_patterns.h"

_Static_assert(offsetof(dsd_call_state_ext, mutex) == 0U,
               "event-history transactions require the call-state mutex at offset zero");

static dsd_mutex_t g_call_state_alloc_mutex;
static atomic_int g_call_state_alloc_mutex_state = 0; /* 0=uninit, 1=initing, 2=init */

#ifdef DSD_NEO_TEST_HOOKS
static long g_call_state_alloc_fail_after = -1;
static long g_call_state_alloc_calls = 0;
/* Whole-call snapshots dsd_call_state_get() copied out. */
static atomic_int g_call_state_snapshot_copies = 0;
#endif

static void
call_state_alloc_mutex_init(void) {
    if (atomic_load(&g_call_state_alloc_mutex_state) == 2) {
        return;
    }
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_call_state_alloc_mutex_state, &expected, 1)) {
        (void)dsd_mutex_init(&g_call_state_alloc_mutex);
        atomic_store(&g_call_state_alloc_mutex_state, 2);
        return;
    }
    while (atomic_load(&g_call_state_alloc_mutex_state) != 2) {
        dsd_thread_yield();
    }
}

static void*
call_state_calloc(size_t count, size_t size) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_call_state_alloc_fail_after >= 0 && g_call_state_alloc_calls >= g_call_state_alloc_fail_after) {
        return NULL;
    }
    g_call_state_alloc_calls++;
#endif
    return calloc(count, size);
}

static void
call_state_ext_cleanup(void* opaque) {
    dsd_call_state_ext* ext = (dsd_call_state_ext*)opaque;
    if (!ext) {
        return;
    }
    (void)dsd_mutex_destroy(&ext->mutex);
    free(ext);
}

static dsd_call_state_ext*
call_state_ext_allocate(void) {
    dsd_call_state_ext* ext = (dsd_call_state_ext*)call_state_calloc(1U, sizeof(*ext));
    if (!ext) {
        return NULL;
    }
    if (dsd_mutex_init(&ext->mutex) != 0) {
        free(ext);
        return NULL;
    }
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        ext->calls.slots[slot].slot = (uint8_t)slot;
        ext->calls.slots[slot].phase = DSD_CALL_PHASE_IDLE;
        ext->calls.slots[slot].protocol = DSD_SYNC_NONE;
    }
    return ext;
}

_Static_assert(sizeof(((dsd_state*)0)->call_epoch_floor) == sizeof(((dsd_call_state_ext*)0)->epoch_sequence),
               "one epoch floor per call-state slot");

/* Raise the state's epoch floor (dsd_state::call_epoch_floor) to the extension's sequence: every write of the
 * sequence goes through here, so a later extension of this state never gives out an epoch this one gave. */
static void
call_state_note_epoch_floor(dsd_state* state, const dsd_call_state_ext* ext) {
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        if (state->call_epoch_floor[slot] < ext->epoch_sequence[slot]) {
            state->call_epoch_floor[slot] = ext->epoch_sequence[slot];
        }
    }
}

/* The extension, created when @p create and missing. A created one goes on from the state's epoch floor, so its
 * epochs never repeat one an earlier extension of this state gave (another engine run on a reused state): a record a
 * protocol keyed to an old call epoch or transmission matches no new call. A restore or a copy into it (another
 * state's calls and epoch sequence) then raises the state's floor with the sequence it brings. */
static dsd_call_state_ext*
call_state_ext_obtain(dsd_state* state, int create) {
    if (!state) {
        return NULL;
    }
    dsd_call_state_ext* ext = DSD_STATE_EXT_GET_AS(dsd_call_state_ext, state, DSD_STATE_EXT_CORE_CALL_STATE);
    if (ext || !create) {
        return ext;
    }

    call_state_alloc_mutex_init();
    (void)dsd_mutex_lock(&g_call_state_alloc_mutex);
    ext = DSD_STATE_EXT_GET_AS(dsd_call_state_ext, state, DSD_STATE_EXT_CORE_CALL_STATE);
    if (!ext) {
        ext = call_state_ext_allocate();
        if (ext) {
            DSD_MEMCPY(ext->epoch_sequence, state->call_epoch_floor, sizeof(ext->epoch_sequence));
        }
        if (ext && dsd_state_ext_set(state, DSD_STATE_EXT_CORE_CALL_STATE, ext, call_state_ext_cleanup) != 0) {
            call_state_ext_cleanup(ext);
            ext = NULL;
        }
    }
    (void)dsd_mutex_unlock(&g_call_state_alloc_mutex);
    return ext;
}

dsd_call_state_ext*
dsd_call_state_ext_get(dsd_state* state, int create) {
    return call_state_ext_obtain(state, create);
}

const dsd_call_state_ext*
dsd_call_state_ext_peek(const dsd_state* state) {
    return state ? (const dsd_call_state_ext*)dsd_state_ext_get_const(state, DSD_STATE_EXT_CORE_CALL_STATE) : NULL;
}

void
dsd_call_state_ext_lock(const dsd_call_state_ext* ext) {
    if (ext) {
        (void)dsd_mutex_lock((dsd_mutex_t*)&ext->mutex);
    }
}

void
dsd_call_state_ext_unlock(const dsd_call_state_ext* ext) {
    if (ext) {
        (void)dsd_mutex_unlock((dsd_mutex_t*)&ext->mutex);
    }
}

int
dsd_call_state_ensure(dsd_state* state) {
    return dsd_call_state_ext_get(state, 1) != NULL ? 1 : 0;
}

// The fallback deliberately matches the resolution of the clock every caller supplies. Endpoints
// that pass observed_m all derive it from dsd_decode_now_mono_s(), so truncating the fallback to
// whole milliseconds would let an end stamped at ns precision compare as later than a reopen that
// really followed it -- and call_state_reacquires_ended_epoch() would reject a legitimate
// reacquisition that landed inside the same millisecond.
static double
call_state_observed_m(double observed_m) {
    return observed_m > 0.0 ? observed_m : dsd_decode_now_mono_s();
}

static uint64_t
call_state_next_nonzero(uint64_t value) {
    value++;
    return value == 0U ? 1U : value;
}

static uint64_t
call_state_effective_target_observation(const dsd_call_observation* observation) {
    return observation->ota_target_id != 0U ? observation->ota_target_id : observation->policy_target_id;
}

static uint64_t
call_state_effective_target_snapshot(const dsd_call_snapshot* snapshot) {
    return snapshot->ota_target_id != 0U ? snapshot->ota_target_id : snapshot->policy_target_id;
}

int
dsd_call_state_protocol_family(int protocol) {
    if (DSD_SYNC_IS_P25P1(protocol)) {
        return 1;
    }
    if (DSD_SYNC_IS_P25P2(protocol)) {
        return 2;
    }
    if (DSD_SYNC_IS_X2TDMA(protocol)) {
        return 3;
    }
    if (DSD_SYNC_IS_DSTAR(protocol)) {
        return 4;
    }
    if (DSD_SYNC_IS_M17(protocol)) {
        return 5;
    }
    if (DSD_SYNC_IS_DMR(protocol)) {
        return 6;
    }
    if (DSD_SYNC_IS_EDACS(protocol)) {
        return 7;
    }
    if (DSD_SYNC_IS_DPMR(protocol)) {
        return 8;
    }
    if (DSD_SYNC_IS_NXDN(protocol)) {
        return 9;
    }
    if (DSD_SYNC_IS_YSF(protocol)) {
        return 10;
    }
    if (DSD_SYNC_IS_TETRA(protocol)) {
        return 11;
    }
    return protocol == DSD_SYNC_NONE ? 0 : 1000 + protocol;
}

static void
call_state_normalize_text(char dst[DSD_CALL_IDENTITY_TEXT_SIZE], const char* src) {
    size_t out = 0U;
    int pending_space = 0;
    DSD_MEMSET(dst, 0, DSD_CALL_IDENTITY_TEXT_SIZE);
    if (!src) {
        return;
    }
    while (*src != '\0' && dsd_ascii_isspace((unsigned char)*src)) {
        src++;
    }
    for (; *src != '\0'; src++) {
        unsigned char ch = (unsigned char)*src;
        if (dsd_ascii_isspace(ch)) {
            pending_space = out != 0U;
            continue;
        }
        if (pending_space && out + 1U < DSD_CALL_IDENTITY_TEXT_SIZE) {
            dst[out++] = ' ';
        }
        pending_space = 0;
        if (out + 1U < DSD_CALL_IDENTITY_TEXT_SIZE) {
            dst[out++] = (ch < 0x20U || ch == 0x7FU) ? '_' : (char)ch;
        }
    }
    dst[out] = '\0';
}

void
dsd_call_state_normalize_identity_text(char* dst, const char* src) {
    call_state_normalize_text(dst, src);
}

static int
call_state_known_text_changed(const char* current, const char* incoming) {
    char normalized[DSD_CALL_IDENTITY_TEXT_SIZE];
    call_state_normalize_text(normalized, incoming);
    return current[0] != '\0' && normalized[0] != '\0' && strcmp(current, normalized) != 0;
}

static int
call_state_kind_changed(dsd_call_kind old_kind, dsd_call_kind new_kind) {
    if (old_kind == DSD_CALL_KIND_UNKNOWN || new_kind == DSD_CALL_KIND_UNKNOWN) {
        return 0;
    }
    if ((old_kind == DSD_CALL_KIND_VOICE || new_kind == DSD_CALL_KIND_VOICE)
        && (old_kind == DSD_CALL_KIND_VOICE || old_kind == DSD_CALL_KIND_GROUP_VOICE
            || old_kind == DSD_CALL_KIND_PRIVATE_VOICE)
        && (new_kind == DSD_CALL_KIND_VOICE || new_kind == DSD_CALL_KIND_GROUP_VOICE
            || new_kind == DSD_CALL_KIND_PRIVATE_VOICE)) {
        return 0;
    }
    return old_kind != new_kind;
}

static int
call_state_kind_is_voice(dsd_call_kind kind) {
    return kind == DSD_CALL_KIND_VOICE || kind == DSD_CALL_KIND_GROUP_VOICE || kind == DSD_CALL_KIND_PRIVATE_VOICE;
}

static int
call_state_text_is_known(const char* text) {
    char normalized[DSD_CALL_IDENTITY_TEXT_SIZE];
    call_state_normalize_text(normalized, text);
    return normalized[0] != '\0';
}

static int
call_state_snapshot_is_provisional_voice(const dsd_call_snapshot* current) {
    return current->phase == DSD_CALL_PHASE_ACTIVE && current->kind == DSD_CALL_KIND_VOICE
           && call_state_effective_target_snapshot(current) == 0U && current->ota_source_id == 0U
           && current->source_text[0] == '\0' && current->target_text[0] == '\0' && current->route_text[0][0] == '\0'
           && current->route_text[1][0] == '\0';
}

static int
call_state_observation_has_identity(const dsd_call_observation* observation) {
    return call_state_effective_target_observation(observation) != 0U || observation->ota_source_id != 0U
           || call_state_text_is_known(observation->source_text) || call_state_text_is_known(observation->target_text)
           || call_state_text_is_known(observation->route_text[0])
           || call_state_text_is_known(observation->route_text[1]);
}

static int
call_state_begin_specializes_provisional_voice(const dsd_call_snapshot* current,
                                               const dsd_call_observation* observation, dsd_call_boundary boundary) {
    if (boundary != DSD_CALL_BOUNDARY_BEGIN || !call_state_snapshot_is_provisional_voice(current)
        || !call_state_kind_is_voice(observation->kind) || !call_state_observation_has_identity(observation)) {
        return 0;
    }
    if (current->protocol == DSD_SYNC_NONE || observation->protocol == DSD_SYNC_NONE) {
        return 1;
    }
    return dsd_call_state_protocol_family(current->protocol) == dsd_call_state_protocol_family(observation->protocol);
}

// A target known only by number and one known only by text are two calls: no protocol names one call's target each
// way in turn (an NXDN DCR call's "JPN DCR" after a named NXDN call, or a named call after it; issue #903). A target
// either side does not know at all is no change.
static int
call_state_target_forms_differ(uint64_t old_target, const char* old_text, uint64_t new_target, const char* new_text) {
    const int old_named = call_state_text_is_known(old_text);
    const int new_named = call_state_text_is_known(new_text);
    if (old_target != 0U && !old_named) {
        return new_target == 0U && new_named;
    }
    return old_target == 0U && old_named && new_target != 0U && !new_named;
}

// An NXDN DCR call names no party by number, only its text identity "JPN DCR" (issue #903): a call that knows a party by
// number, its source alone included (an IDAS INFO3's talker, a VCALL to the null destination), is another call, each
// way. A call that names no party at all (a provisional voice call) is no change: it takes DCR's name.
static int
call_state_dcr_meets_numbered_party(const dsd_call_snapshot* current, const dsd_call_observation* observation,
                                    uint64_t old_target, uint64_t new_target) {
    const int old_dcr = dsd_call_is_nxdn_dcr(current->protocol, old_target, current->target_text);
    const int new_dcr = dsd_call_is_nxdn_dcr(observation->protocol, new_target, observation->target_text);
    const int old_numbered = old_target != 0U || current->ota_source_id != 0U;
    const int new_numbered = new_target != 0U || observation->ota_source_id != 0U;
    return (old_dcr && new_numbered) || (new_dcr && old_numbered);
}

// Whether the observation's target contradicts the call's: two numeric targets that differ, a target known only by
// number against one known only by text (call_state_target_forms_differ()), or DCR's text identity against a numbered
// party (call_state_dcr_meets_numbered_party()).
static int
call_state_target_contradicts(const dsd_call_snapshot* current, const dsd_call_observation* observation) {
    const uint64_t old_target = call_state_effective_target_snapshot(current);
    const uint64_t new_target = call_state_effective_target_observation(observation);
    if (old_target != 0U && new_target != 0U && old_target != new_target) {
        return 1;
    }
    return call_state_target_forms_differ(old_target, current->target_text, new_target, observation->target_text)
           || call_state_dcr_meets_numbered_party(current, observation, old_target, new_target);
}

// A source checked as the literal 0 (issue #1036) is an identity in this one comparison: against a nonzero source,
// either way round, it names another talker, as two different nonzero sources do. A source of 0 that was not checked
// names nobody and changes nothing.
static int
call_state_checked_zero_meets_radio(const dsd_call_snapshot* current, const dsd_call_observation* observation) {
    const int current_zero = current->source_zero_checked != 0U && current->ota_source_id == 0U;
    const int observed_zero = observation->source_zero_checked != 0U && observation->ota_source_id == 0U;
    return (current_zero && observation->ota_source_id != 0U) || (observed_zero && current->ota_source_id != 0U);
}

// A call that carries no source field by design (issue #1041: a P25 telephone interconnect call) is a talker of its own in
// this one comparison: against a nonzero source or a checked 0, either way round, it names another call.
static int
call_state_source_absent_meets_talker(const dsd_call_snapshot* current, const dsd_call_observation* observation) {
    const int current_absent = current->source_absent != 0U && current->ota_source_id == 0U;
    const int observed_absent = observation->source_absent != 0U && observation->ota_source_id == 0U;
    const int current_talker = current->ota_source_id != 0U || current->source_zero_checked != 0U;
    const int observed_talker = observation->ota_source_id != 0U || observation->source_zero_checked != 0U;
    return (current_absent && observed_talker) || (observed_absent && current_talker);
}

// The call type an EDACS grant's or channel update's service options state (group, individual, all-call, test); 0 for
// an observation or a call that is not described by one, such as the vocoder's media mark.
static uint32_t
call_state_edacs_call_type(uint8_t has_service_metadata, uint16_t service_options) {
    const uint32_t types = (uint32_t)(EDACS_IS_GROUP | EDACS_IS_INDIVIDUAL | EDACS_IS_ALL_CALL | EDACS_IS_TEST_CALL);
    return has_service_metadata != 0U ? (uint32_t)service_options & types : 0U;
}

// EDACS (issue #1009). Every grant and channel update states its call's type and target in full, so between two of them
// a type that differs is another call, and so is a target that differs, 0 included: 0 is an all-call's lack of one and
// a group ID like any other. An analog call and a ProVoice one are two calls whatever described them: one call never
// changes its voice mode. A missing source, which a standard group update does not carry, stays no change.
static int
call_state_edacs_names_another_call(const dsd_call_snapshot* current, const dsd_call_observation* observation) {
    if (!DSD_SYNC_IS_EDACS(current->protocol) || !DSD_SYNC_IS_EDACS(observation->protocol)) {
        return 0;
    }
    if (DSD_SYNC_IS_EDACS_ONLY(current->protocol) != DSD_SYNC_IS_EDACS_ONLY(observation->protocol)) {
        return 1;
    }
    const uint32_t old_type = call_state_edacs_call_type(current->has_service_metadata, current->service_options);
    const uint32_t new_type =
        call_state_edacs_call_type(observation->has_service_metadata, observation->service_options);
    if (old_type == 0U || new_type == 0U) {
        return 0;
    }
    return old_type != new_type
           || call_state_effective_target_snapshot(current) != call_state_effective_target_observation(observation);
}

// True when the observation names a different call than the one the slot holds.
// An absent field on either side is not a change: protocols fill identity in
// over several bursts, and a partial re-description must not fork the epoch.
// EDACS grants are the exception: they describe their call in full (call_state_edacs_names_another_call()).
static int
call_state_observation_changes_identity(const dsd_call_snapshot* current, const dsd_call_observation* observation) {
    if (current->protocol != DSD_SYNC_NONE && observation->protocol != DSD_SYNC_NONE
        && dsd_call_state_protocol_family(current->protocol) != dsd_call_state_protocol_family(observation->protocol)) {
        return 1;
    }
    if (call_state_target_contradicts(current, observation)
        || call_state_edacs_names_another_call(current, observation)) {
        return 1;
    }
    if (call_state_kind_changed(current->kind, observation->kind)) {
        return 1;
    }
    if (current->ota_source_id != 0U && observation->ota_source_id != 0U
        && current->ota_source_id != observation->ota_source_id) {
        return 1;
    }
    if (call_state_checked_zero_meets_radio(current, observation)
        || call_state_source_absent_meets_talker(current, observation)) {
        return 1;
    }
    // Route text is compared here rather than only where reacquisition consults it: both
    // call_state_observation_has_identity() and dsd_call_state_snapshot_has_identity() already count
    // it as identity, so leaving it out made it the one anchor no contradiction could ever reject.
    // A route-only D-STAR or YSF snapshot would then match every later observation. Like the other
    // text fields it only reports a contradiction when both sides are known, so a repeater pair
    // that has not decoded yet -- or one reset to spaces, which normalizes to empty -- is not a
    // change.
    return call_state_known_text_changed(current->source_text, observation->source_text)
           || call_state_known_text_changed(current->target_text, observation->target_text)
           || call_state_known_text_changed(current->route_text[0], observation->route_text[0])
           || call_state_known_text_changed(current->route_text[1], observation->route_text[1]);
}

static int
call_state_observation_begins_epoch(const dsd_call_snapshot* current, const dsd_call_observation* observation,
                                    dsd_call_boundary boundary) {
    if (current->phase != DSD_CALL_PHASE_ACTIVE) {
        return 1;
    }
    // An explicit BEGIN is positive per-transmission evidence (a PTT, a grant, a
    // voice header) and always opens an epoch. Callers that repeat a header for
    // the transmission already running must observe a CONTINUE instead.
    if (boundary == DSD_CALL_BOUNDARY_BEGIN
        && !call_state_begin_specializes_provisional_voice(current, observation, boundary)) {
        return 1;
    }
    return call_state_observation_changes_identity(current, observation);
}

/*
 * Seconds after a sync-loss end within which the next epoch describing the same call is
 * treated as that transmission being reacquired rather than a new one.
 *
 * This is a backstop, not the discriminator: DSD_CALL_END_SYNC_LOSS plus an unchanged identity
 * carry the decision, and the window only bounds a pathological gap. The anchor already sits
 * after the no-sync timeout (~1800 symbols, dsd_frame_sync.c -- about 0.4 s at 4800 sym/s), so
 * the tolerated air gap is effectively that timeout plus this window.
 *
 * Residual and accepted: an operator who un-keys during the fade and re-keys the same TG/SRC
 * inside the window coalesces. That end really was a sync loss and the identity really does
 * match, so time is the only discriminator left; the short window keeps it rare.
 *
 * Measured on the decode clock: every non-zero observed_m in the tree comes from
 * dsd_decode_now_mono_s(), and callers that pass 0.0 get the same read through
 * call_state_observed_m(). Live, that is the platform monotonic clock. Under --iq-replay it is
 * the capture's clock, run sample by sample as the decoder reaches each one, so the window
 * measures air time whatever the replay pacing (issue #572). Keep every stamp this window
 * compares on that one clock rather than introducing a second one here.
 *
 * The constant itself is DSD_CALL_REACQUIRE_GAP_S in <dsd-neo/core/call_state.h>; the event layer
 * needs it to know how long to hold a VOICE_END alert open.
 */

// True when the slot names a call concretely enough for "the same call" to mean anything.
// call_state_observation_changes_identity() only reports a *contradiction*, so a snapshot that
// never learned an identity is compatible with every observation; reacquisition needs a positive
// anchor or it would coalesce two unrelated transmissions. Exported through
// call_state_internal.h: the event layer keys its drop-identity-less-voice-rows decision on the
// same notion of "named a call", and a private mirror of the field list would silently diverge.
int
dsd_call_state_snapshot_has_identity(const dsd_call_snapshot* current) {
    if (current == NULL) {
        return 0;
    }
    return call_state_effective_target_snapshot(current) != 0U || current->ota_source_id != 0U
           || call_state_text_is_known(current->source_text) || call_state_text_is_known(current->target_text)
           || call_state_text_is_known(current->route_text[0]) || call_state_text_is_known(current->route_text[1]);
}

// Protocol capability, kept in the canonical layer so the event layer never grows its own
// per-protocol knowledge: these modes never parse their voice traffic into a talkgroup or
// source, so an identity-less voice epoch is the protocol's whole story -- that the channel
// carried voice -- not a decode failure. A protocol added here keeps its all-zero rows;
// everywhere else an identity-less voice epoch must earn its row another way. (EDACS-trunked
// ProVoice rows carry AFS/LID strings and never present as identity-less; the entry only
// matters for the standalone mode.)
int
dsd_call_state_protocol_voice_is_anonymous(int protocol) {
    return DSD_SYNC_IS_X2TDMA(protocol) || DSD_SYNC_IS_PROVOICE(protocol) || protocol == DSD_SYNC_ANALOG;
}

// Protocol capability, kept beside voice_is_anonymous for the same reason. The question this
// answers is not "does the mode define an end marker" but "can the decoder be relied on to see
// one", because the event layer's media-plus-terminator vouch deletes an audible identity-less
// reception whenever the answer is no.
//
// D-STAR's end pattern is sent once, with no check to protect it: the decoder ends the call on it
// when it arrives within a few wrong bits (dstar.c), and otherwise the epoch ends by sync loss or
// an engine teardown. M17, YSF and NXDN define an end too, but each sends it exactly once, in the
// burst most likely to be the one the fade ate, and behind a check that drops it when the burst is
// damaged: an M17 EOT only ends the call with a valid CRC, a YSF tail only with err == 0 on the
// FICH, and an NXDN release rides a single SACCH. A transmitter that drops carrier a frame early, or one
// damaged tail burst, leaves a perfectly audible reception with no end marker to show. DMR and
// P25 stay on the strict side: their end signaling repeats across the hangtime, so a missed
// terminator is a decode failure rather than the normal case, and dPMR's FS3 end frame is a
// sync-correlator match rather than a CRC-gated payload.
//
// For the lenient modes a sync-loss end is the closest thing to positive end evidence they can
// produce, so it has to count -- the cost is that their stray-sync noise epochs keep a row,
// which is the recoverable direction of the trade.
int
dsd_call_state_protocol_voice_has_terminator(int protocol) {
    return !DSD_SYNC_IS_DSTAR(protocol) && !DSD_SYNC_IS_M17(protocol) && !DSD_SYNC_IS_YSF(protocol)
           && !DSD_SYNC_IS_NXDN(protocol);
}

// Exported through call_state.h: the event layer's decision to hold a VOICE_END alert open, and a
// reacquire-hook owner's decision about whether the state its end path is tearing down may still
// be healed back, key on the same notion of "may still be reacquired". A private mirror of the
// reason list would silently diverge when a reason is added.
int
dsd_call_state_end_reason_is_recoverable(uint8_t end_reason) {
    return end_reason == (uint8_t)DSD_CALL_END_SYNC_LOSS || end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR;
}

// Exported through call_state_internal.h: the event layer's keep-or-drop verdict for identity-less
// voice rows keys on the same notion of "positively ended over the air", and a private mirror of
// the reason list would silently diverge when a reason is added.
int
dsd_call_state_end_reason_is_terminator(uint8_t end_reason) {
    return end_reason == (uint8_t)DSD_CALL_END_TERMINATOR || end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR;
}

// Exported through call_state_internal.h: the event layer holds a VOICE_END alert open for
// exactly as long as the end may still be reacquired, so the deadline must be selected by the
// same reason-keyed rule reacquisition itself applies below -- a second copy of the selection
// would drift the two windows apart.
double
dsd_call_state_end_reason_reacquire_gap_s(uint8_t end_reason) {
    return end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR ? DSD_CALL_TERMINATOR_HEAL_GAP_S
                                                                     : DSD_CALL_REACQUIRE_GAP_S;
}

// Exported through call_state.h: the call view, the quality readout and the notification's expiry show an
// identity-less DMR call by the same rule; a mirror of it would let the three disagree about when the call is over.
int
dsd_call_snapshot_anonymous_voice(const dsd_call_snapshot* call, double now_m) {
    if (call == NULL || call->phase != DSD_CALL_PHASE_ACTIVE || !DSD_SYNC_IS_DMR(call->protocol)
        || call->media_updated_m <= 0.0 || dsd_call_state_snapshot_has_identity(call)) {
        return 0;
    }
    /* Against the deadline itself, the one sum the notification cache compares too (call_view.c), so the two can never
       round apart at a boundary. */
    return now_m <= call->media_updated_m + DSD_CALL_ANONYMOUS_VOICE_FRESH_S ? 1 : -1;
}

int
dsd_call_snapshot_contradicted_by(const dsd_call_snapshot* call, const dsd_call_observation* observation) {
    return call != NULL && observation != NULL && call_state_observation_changes_identity(call, observation);
}

// Whether the ended epoch may still be reacquired, whatever reopens it: a recoverable end of a call that names a
// call, within its reason's heal window. call_state_reacquires_ended_epoch() adds what the reopening observation
// must satisfy.
int
dsd_call_snapshot_may_reacquire(const dsd_call_snapshot* call, double now_m) {
    if (call == NULL || call->phase != DSD_CALL_PHASE_ENDED
        || !dsd_call_state_end_reason_is_recoverable(call->end_reason)) {
        return 0;
    }
    // The ending epoch must name a call. Without this an identity-less provisional epoch -- the
    // shape mark_vocoder_call_media() opens before any header decodes -- matches everything, and
    // the next unrelated call on the slot would be folded into its row.
    if (!dsd_call_state_snapshot_has_identity(call)) {
        return 0;
    }
    // The heal window after an unverified terminator is much tighter than the sync-loss window:
    // the mis-typed voice burst it exists for is followed by the transmission's next voice frame
    // within a burst or two, while a real end followed by a fast re-key whose headers fail to
    // decode can put a new transmission's first identity-less media mark on the slot well inside
    // the sync-loss window -- and folding that in would hand the new call the terminated call's
    // identity and crypto.
    const double gap = dsd_call_state_end_reason_reacquire_gap_s(call->end_reason);
    return call->ended_m > 0.0 && now_m >= call->ended_m && (now_m - call->ended_m) <= gap;
}

// Whether the ending call @p previous could have been heard on the system and site @p live (dsd_state::rx_id) names:
// the record it retained (dsd_call_snapshot::reacquire_rx_id), with its channel's kind, against the live record with
// the reopening observation's channel kind (dsd_call_record_site_compatible(); an identity-less side fits). A reopen
// under another system's identity would seed that system's call with this one's channel, frequency, crypto and
// transmission, and a channel the reopened epoch inherits is never replaced (call_state_apply_channel()).
static int
call_state_reacquire_site_fits(const dsd_call_snapshot* previous, const dsd_received_identity* live,
                               const dsd_call_observation* observation) {
    const uint8_t previous_kind = previous->channel != 0U ? previous->channel_kind : (uint8_t)DSD_CALL_CHANNEL_NONE;
    const uint8_t observed_kind =
        observation->channel != 0U ? observation->channel_kind : (uint8_t)DSD_CALL_CHANNEL_NONE;
    return dsd_call_record_site_compatible(&previous->reacquire_rx_id, previous_kind, live, observed_kind);
}

// True when this observation reopens an epoch that a recoverable end closed moments ago while
// describing the same call -- one transmission the decoder lost and regained, not two
// transmissions. The boundary token is deliberately not consulted: the paths that reopen
// mid-transmission (the vocoder's per-frame media mark, a DMR Voice LC Header arriving after the
// gap, M17's stream mark, the P25p1 ESS ensure-call) all pass BEGIN, while P25 Phase 2 and the
// other re-announcing protocols pass CONTINUE. Both must arm.
static int
call_state_reacquires_ended_epoch(const dsd_call_snapshot* current, const dsd_call_observation* observation,
                                  const dsd_received_identity* live, double now_m) {
    if (!dsd_call_snapshot_may_reacquire(current, now_m)) {
        return 0;
    }
    // An unverified terminator was positive -- if fallible -- evidence the transmission ended,
    // so only identity-less continuations may reopen its epoch: the vocoder's per-frame media
    // mark that heals a voice burst mis-typed as a terminator arrives within one burst and
    // carries no identity. An identity-bearing observation after such an end is the next
    // transmission's header, and folding it in would merge a genuine second PTT on the same
    // TG/SRC into the terminated call's row. A sync-loss end carries no end evidence at all, so
    // there the identity-bearing reopen (a DMR Voice LC Header arriving after the gap, M17's
    // stream mark) stays a reacquisition.
    if (current->end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR
        && call_state_observation_has_identity(observation)) {
        return 0;
    }
    return !call_state_observation_changes_identity(current, observation)
           && call_state_reacquire_site_fits(current, live, observation);
}

// Whether only a checked message of the epoch itself may give a call of @p protocol its numeric identity (issue #890):
// a dPMR call's numbers are the Communications_Start header's that opened it, and a reacquired epoch heard none, so a
// headerless reopen (a new transmission from the same radio whose header was missed looks the same) does not inherit
// them. Its texts still carry, for display.
static int
call_state_numbers_need_own_header(int protocol) {
    return DSD_SYNC_IS_DPMR(protocol);
}

// Carry the ending call's identity and metadata into the reopened epoch. Without this the UI and
// the staged history row blank out across the gap and have to relearn everything the previous
// segment already decoded. A family whose numbers only its own epoch's header may name keeps them
// out (call_state_numbers_need_own_header()), so no reader of the reopened epoch, the event layer
// included, sees them as this reception's.
static void
call_state_seed_reacquired_snapshot(dsd_call_snapshot* snapshot, const dsd_call_snapshot* previous) {
    if (!call_state_numbers_need_own_header(previous->protocol)) {
        snapshot->ota_source_id = previous->ota_source_id;
        snapshot->source_zero_checked = previous->source_zero_checked;
        snapshot->source_absent = previous->source_absent;
        snapshot->ota_target_id = previous->ota_target_id;
        snapshot->source_doubted = previous->source_doubted; // the same transmission (issue #1062)
        snapshot->policy_target_id = previous->policy_target_id;
    }
    DSD_MEMCPY(snapshot->source_text, previous->source_text, sizeof(snapshot->source_text));
    DSD_MEMCPY(snapshot->target_text, previous->target_text, sizeof(snapshot->target_text));
    DSD_MEMCPY(snapshot->route_text, previous->route_text, sizeof(snapshot->route_text));
    snapshot->source_home = previous->source_home;
    snapshot->kind = previous->kind;
    snapshot->protocol = previous->protocol;
    snapshot->channel = previous->channel;
    snapshot->channel_kind = previous->channel_kind;
    snapshot->analog_mode = previous->analog_mode;
    snapshot->frequency_hz = previous->frequency_hz;
    snapshot->reacquire_rx_id = previous->reacquire_rx_id;
    snapshot->crypto = previous->crypto;
    snapshot->algid = previous->algid;
    snapshot->kid = previous->kid;
    snapshot->mi = previous->mi;
    // The reacquired segment is the transmission whose crypto was received, so it keeps what was received with it.
    snapshot->crypto_received = previous->crypto_received;
    snapshot->crypto_restored = (previous->algid != 0U || previous->kid != 0U) ? 1U : 0U;
    snapshot->enc_received = previous->enc_received;
    snapshot->received_algid = previous->received_algid;
    snapshot->received_kid = previous->received_kid;
    snapshot->kid_evidence = previous->kid_evidence;
    snapshot->evidence_alg = previous->evidence_alg;
    snapshot->evidence_kid = previous->evidence_kid;
    snapshot->vendor_key = previous->vendor_key;
    snapshot->vendor_key_epoch = previous->vendor_key_epoch;
    snapshot->crypto_reevaluate = previous->crypto_reevaluate;
    snapshot->service_options = previous->service_options;
    snapshot->has_service_metadata = previous->has_service_metadata;
    snapshot->identity_unread = previous->identity_unread;
    snapshot->emergency = previous->emergency;
    snapshot->priority = previous->priority;
    snapshot->media_started_m = previous->media_started_m;
    snapshot->media_updated_m = previous->media_updated_m;
    snapshot->checked_media_started_m = previous->checked_media_started_m;
    snapshot->checked_media_updated_m = previous->checked_media_updated_m;
    snapshot->checked_media_origin = previous->checked_media_origin;
    snapshot->checked_media_tetra_direct = previous->checked_media_tetra_direct;
    // The reopened epoch continues the ending one's transmission, so state bound to that call stays bound to it.
    snapshot->transmission_epoch = dsd_call_snapshot_transmission(previous);
    // audio_permitted and started_m are deliberately not carried: the reacquired segment
    // re-earns audio from the next crypto update exactly as it does today, and started_m stays
    // the reopen instant so per-segment durations remain the segment's own. The media clocks do
    // carry because a recoverable reopen is still part of the same logical transmission.
}

// A protocol whose end path tears down live decoder state it needs back on a heal (the DMR
// terminator reset clearing the slot's crypto) installs this hook and restores its own fields.
// The canonical layer only reports that a heal happened and hands over the ending snapshot; what
// was cleared and what is safe to put back is protocol knowledge and stays in the protocol.
// Written once from the decode path before the first heal can occur, read on the same thread.
static dsd_call_state_reacquire_hook g_call_state_reacquire_hook = NULL;

void
dsd_call_state_set_reacquire_hook(dsd_call_state_reacquire_hook hook) {
    g_call_state_reacquire_hook = hook;
}

static void
call_state_apply_text(char dst[DSD_CALL_IDENTITY_TEXT_SIZE], const char* src) {
    char normalized[DSD_CALL_IDENTITY_TEXT_SIZE];
    call_state_normalize_text(normalized, src);
    if (normalized[0] != '\0') {
        DSD_MEMCPY(dst, normalized, sizeof(normalized));
    }
}

/* A channel and its kind arrive together and are fill-only once named in a kind (a DMR call's channel is the one the
   grant or move that tuned its follow named): a later channel never replaces it, and none (0) never clears it. A
   channel of no kind (another protocol's) is replaced as observed. */
static void
call_state_apply_channel(dsd_call_snapshot* snapshot, const dsd_call_observation* observation) {
    if (observation->channel == 0U || snapshot->channel_kind != (uint8_t)DSD_CALL_CHANNEL_NONE) {
        return;
    }
    snapshot->channel = observation->channel;
    snapshot->channel_kind = observation->channel_kind;
}

/* Whether record @p id names something a reopen is compared on: a site part, or a DMR trunking system by its rest LSN
   or free LCN alone. */
static int
call_state_rx_id_names_site(const dsd_received_identity* id) {
    return !dsd_rxid_site_empty(id)
           || (id->family == (uint8_t)DSD_RXID_FAMILY_DMR
               && (id->valid & (DSD_RXID_DMR_REST_LSN | DSD_RXID_DMR_XPT_FREE_LCN)) != 0U);
}

/* Refresh the record a reopen is compared with (dsd_call_snapshot::reacquire_rx_id) from @p live while it is still the
   call's. A reacquired epoch, seeded with the ending one's, keeps it while the live record names nothing (a record a
   cross-family sync or a reset wiped), and takes the live one once that names a site the reopen was found to fit. */
static void
call_state_retain_rx_id(dsd_call_snapshot* snapshot, const dsd_received_identity* live) {
    if (live->epoch != snapshot->rx_id_epoch) {
        return;
    }
    if (call_state_rx_id_names_site(live) || !call_state_rx_id_names_site(&snapshot->reacquire_rx_id)) {
        snapshot->reacquire_rx_id = *live;
    }
}

/* The marks a source of 0 can carry: a checked literal 0 (issue #1036) and no source field by design (issue #1041). */
static void
call_state_apply_source_marks(dsd_call_snapshot* snapshot, const dsd_call_observation* observation) {
    if (observation->ota_source_id != 0U || snapshot->ota_source_id != 0U) {
        return;
    }
    // Only on a call with no source: one with a nonzero source would have begun a new epoch for it
    // (call_state_checked_zero_meets_radio()).
    if (observation->source_zero_checked != 0U) {
        snapshot->source_zero_checked = 1U;
    }
    // Likewise only on a call with no checked 0 (call_state_source_absent_meets_talker()).
    if (observation->source_absent != 0U && snapshot->source_zero_checked == 0U) {
        snapshot->source_absent = 1U;
    }
}

static void
call_state_apply_observation(dsd_call_snapshot* snapshot, const dsd_call_observation* observation) {
    if (observation->protocol != DSD_SYNC_NONE) {
        snapshot->protocol = observation->protocol;
    }
    if (observation->kind != DSD_CALL_KIND_UNKNOWN
        && !(observation->kind == DSD_CALL_KIND_VOICE
             && (snapshot->kind == DSD_CALL_KIND_GROUP_VOICE || snapshot->kind == DSD_CALL_KIND_PRIVATE_VOICE))) {
        snapshot->kind = observation->kind;
    }
    if (observation->ota_target_id != 0U) {
        snapshot->ota_target_id = observation->ota_target_id;
    }
    if (observation->policy_target_id != 0U) {
        snapshot->policy_target_id = observation->policy_target_id;
    }
    if (observation->ota_source_id != 0U) {
        snapshot->ota_source_id = observation->ota_source_id;
    }
    call_state_apply_text(snapshot->source_text, observation->source_text);
    call_state_apply_text(snapshot->target_text, observation->target_text);
    call_state_apply_text(snapshot->route_text[0], observation->route_text[0]);
    call_state_apply_text(snapshot->route_text[1], observation->route_text[1]);
    call_state_apply_channel(snapshot, observation);
    if (observation->frequency_hz != 0) {
        snapshot->frequency_hz = observation->frequency_hz;
    }
    if (observation->has_service_metadata != 0U) {
        snapshot->service_options = observation->service_options;
        snapshot->emergency = observation->emergency;
        snapshot->priority = observation->priority;
        snapshot->has_service_metadata = 1U;
    }
    if (observation->identity_unread != 0U) {
        snapshot->identity_unread = 1U;
    }
    snapshot->replay |= observation->replay;
    call_state_apply_source_marks(snapshot, observation);
}

/* Voice-error windows belong to a call, including late-entry epochs opened by
 * the vocoder. Keep capacity, but clear the slot before its first voice frame;
 * an identity specialization within the same epoch must keep its samples. */
static void
call_state_reset_voice_errors(dsd_state* state, uint8_t slot) {
    if (slot == 0) {
        DSD_MEMSET(state->p25_p1_voice_err_hist, 0, sizeof(state->p25_p1_voice_err_hist));
        state->p25_p1_voice_err_hist_count = 0;
        state->p25_p1_voice_err_hist_pos = 0;
        state->p25_p1_voice_err_hist_sum = 0;
    }
    DSD_MEMSET(state->p25_p2_voice_err_hist[slot], 0, sizeof(state->p25_p2_voice_err_hist[slot]));
    state->p25_p2_voice_err_hist_count[slot] = 0;
    state->p25_p2_voice_err_hist_pos[slot] = 0;
    state->p25_p2_voice_err_hist_sum[slot] = 0;
}

/* The receive identity @p observation is heard with: a BEGIN's seed (issue #667), else what the receiver publishes now. */
static void
call_state_observed_identity(const dsd_state* state, const dsd_call_observation* observation, uint8_t slot,
                             dsd_call_boundary boundary, dsd_receive_identity* out) {
    if (boundary == DSD_CALL_BOUNDARY_BEGIN && observation->has_receive_seed != 0U) {
        *out = observation->receive_seed;
        return;
    }
    dsd_receive_identity_current(state, observation->protocol, slot, out);
}

int
dsd_call_state_observe(dsd_state* state, const dsd_call_observation* observation, dsd_call_boundary boundary) {
    if (!state || !observation || observation->slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return -1;
    }
    // Indexed through this bounded copy: re-reading observation->slot after the calls below loses the bound for GCC.
    const uint8_t slot = observation->slot;
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 1);
    if (!ext) {
        return -1;
    }
    dsd_call_state_ext_lock(ext);
    ext->observation_seq[slot]++;
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    const double now_m = call_state_observed_m(observation->observed_m);
    dsd_receive_identity received;
    call_state_observed_identity(state, observation, slot, boundary, &received);
    const int service_changed = dsd_receive_identity_changed(&snapshot->receive_identity, &received);
    const int begins_epoch = service_changed || call_state_observation_begins_epoch(snapshot, observation, boundary);
    // Evaluated before the memset below: the ending snapshot is the comparison target.
    const int reacquires_ended_epoch =
        begins_epoch && !service_changed
        && call_state_reacquires_ended_epoch(snapshot, observation, &state->rx_id, now_m);
    // Copied out of the locked region for the reacquire hook: the hook runs protocol code and
    // must not execute under the canonical lock. Every read is dominated by the begins_epoch
    // assignment below (reacquires_ended_epoch implies begins_epoch), so no zeroing is needed.
    dsd_call_snapshot previous;
    /* A call heard, begun or going on, for the -Y no-check status of the stay it is heard on (issue #834): a step the
       radio refused begins a stay without moving the carrier, and the call left going on explains it. */
    state->scan_y_call_seq++;
    if (begins_epoch) {
        call_state_reset_voice_errors(state, slot);
        previous = *snapshot;
        DSD_MEMSET(snapshot, 0, sizeof(*snapshot));
        ext->epoch_sequence[slot] = call_state_next_nonzero(ext->epoch_sequence[slot]);
        call_state_note_epoch_floor(state, ext);
        snapshot->epoch = ext->epoch_sequence[slot];
        snapshot->transmission_epoch = snapshot->epoch;
        snapshot->slot = slot;
        snapshot->protocol = DSD_SYNC_NONE;
        snapshot->crypto = DSD_CALL_CRYPTO_UNKNOWN;
        snapshot->started_m = now_m;
        if (observation->start_wall > 0.0) {
            snapshot->start_wall = observation->start_wall;
        }
        snapshot->rx_id_epoch = state->rx_id.epoch;
        snapshot->rx_gen = dsd_state_reception_generation(state);
        if (reacquires_ended_epoch) {
            call_state_seed_reacquired_snapshot(snapshot, &previous);
            snapshot->crc_invalid = previous.crc_invalid;
            ext->events[slot].reacquired_epoch = snapshot->epoch;
            // Which epoch was reopened. Whether a history row may actually be merged is the event
            // layer's call -- it pairs this against the epoch its committed row belongs to -- but
            // the identity seeding and the suppressed START above are canonical either way.
            ext->events[slot].reacquired_from_epoch = previous.epoch;
        }
        // reacquired_epoch is deliberately not cleared here. It is compared against the epoch it
        // names, and epoch ids only increase, so a stale value can never match a later epoch.
        // Clearing it would disarm a reacquisition whose staged row is still waiting to flush,
        // and that row would then be committed a second time.
        ext->events[slot].ended_committed = 0U;
        ext->events[slot].notice_epoch = 0U;
        ext->events[slot].notice_target_id = 0U;
        ext->events[slot].notice_kind = DSD_CALL_KIND_UNKNOWN;
        ext->events[slot].notice_handled = 0U;
        if (reacquires_ended_epoch) {
            /* The reopened call keeps the service its IDs and crypto were seeded from (issue #637): a code decoded later
               that differs ends it rather than relabelling it, as on any active call. */
            snapshot->receive_identity = previous.receive_identity;
            dsd_receive_identity_merge(&snapshot->receive_identity, &received);
        } else {
            snapshot->receive_identity = received;
            /* The demodulator the call is heard through is the one its first observation names (issue #667). */
            snapshot->analog_mode = observation->analog_mode;
        }
    } else {
        dsd_receive_identity_merge(&snapshot->receive_identity, &received);
    }
    snapshot->phase = DSD_CALL_PHASE_ACTIVE;
    call_state_apply_observation(snapshot, observation);
    call_state_retain_rx_id(snapshot, &state->rx_id);
    snapshot->crc_invalid |= state->event_crc_invalid[slot];
    snapshot->updated_m = now_m;
    snapshot->ended_m = 0.0;
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
    if (reacquires_ended_epoch && g_call_state_reacquire_hook != NULL) {
        g_call_state_reacquire_hook(state, slot, &previous);
    }
    return begins_epoch;
}

/* The protocol that owns a call's crypto and identity updates: the store's family, with P25 Phase 1 and Phase 2 one
   (a Phase 2 voice channel's call can be opened from a Phase 1 control channel's grant). */
static int
call_state_update_owner(int protocol) {
    return dsd_call_state_protocol_family(DSD_SYNC_IS_P25(protocol) ? DSD_SYNC_P25P1_POS : protocol);
}

// Exported through call_state_internal.h: the event layer's row enrichment checks by the same rule.
int
dsd_call_state_update_is_protocols(const dsd_call_snapshot* snapshot, int protocol) {
    return snapshot->protocol != DSD_SYNC_NONE
           && call_state_update_owner(snapshot->protocol) == call_state_update_owner(protocol);
}

static int
call_state_crypto_target_accepts(const dsd_call_snapshot* snapshot, int protocol, int include_ended) {
    if (snapshot->epoch == 0U || !dsd_call_state_update_is_protocols(snapshot, protocol)) {
        return 0;
    }
    if (snapshot->phase == DSD_CALL_PHASE_ACTIVE) {
        return 1;
    }
    return include_ended && snapshot->phase == DSD_CALL_PHASE_ENDED;
}

// Whether @p update receives a field the snapshot does not already hold as received with that value.
static int
call_state_crypto_receives_new(const dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update) {
    const int alg =
        (update->received & DSD_CALL_CRYPTO_RX_ALG) != 0U
        && ((snapshot->crypto_received & DSD_CALL_CRYPTO_RX_ALG) == 0U || snapshot->received_algid != update->algid);
    const int kid =
        (update->received & DSD_CALL_CRYPTO_RX_KID) != 0U
        && ((snapshot->crypto_received & DSD_CALL_CRYPTO_RX_KID) == 0U || snapshot->received_kid != update->kid);
    return alg || kid;
}

// The checked encryption indication @p update leaves the snapshot holding.
static uint8_t
call_state_enc_received_after(const dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update) {
    if (update->enc_observed == DSD_CALL_ENC_OBSERVED_ENCRYPTED) {
        return 1U;
    }
    if (update->enc_observed == DSD_CALL_ENC_OBSERVED_CLEAR) {
        return 0U;
    }
    return snapshot->enc_received;
}

// The received bits @p update withdraws: those it contradicts and does not receive anew, that the snapshot holds.
static uint8_t
call_state_crypto_withdraws(const dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update) {
    return (uint8_t)(update->contradicted & (uint8_t)~update->received & snapshot->crypto_received);
}

// Whether @p update's algid, kid and mi are this epoch's to publish: not live values a replaced call left behind, and
// not the cleared live values of a reacquired epoch that still holds the crypto it was restored with. Checked signalling
// that contradicts what was received replaces restored values: its cleared ones are what the call now says.
static int
call_state_crypto_update_owns_values(const dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update) {
    if (update->carried) {
        return 0;
    }
    if (update->contradicted != 0U) {
        return 1;
    }
    return !(snapshot->crypto_restored && update->received == 0U && update->algid == 0U && update->kid == 0U);
}

/* The key ID evidence @p update leaves the snapshot holding (issue #995), into @p kind / @p alg / @p kid. A carried
   update names none; one naming none keeps the snapshot's unless it contradicts a received key ID. */
static void
call_state_kid_evidence_after(const dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update, uint8_t* kind,
                              uint8_t* alg, uint16_t* kid) {
    *kind = snapshot->kid_evidence;
    *alg = snapshot->evidence_alg;
    *kid = snapshot->evidence_kid;
    if (update->carried) {
        return;
    }
    if (update->kid_evidence == (uint8_t)DSD_CALL_KID_EVIDENCE_WITHDRAWN) {
        *kind = (uint8_t)DSD_CALL_KID_EVIDENCE_NONE;
        *alg = 0U;
        *kid = 0U;
        return;
    }
    if (update->kid_evidence != (uint8_t)DSD_CALL_KID_EVIDENCE_NONE) {
        *kind = update->kid_evidence;
        *alg = update->evidence_alg;
        *kid = update->evidence_kid;
        return;
    }
    if ((update->received & DSD_CALL_CRYPTO_RX_KID) != 0U) {
        *kind = (uint8_t)DSD_CALL_KID_EVIDENCE_RECEIVED;
        *alg = update->algid;
        *kid = update->kid;
        return;
    }
    if ((update->contradicted & DSD_CALL_CRYPTO_RX_KID) != 0U) {
        *kind = (uint8_t)DSD_CALL_KID_EVIDENCE_NONE;
        *alg = 0U;
        *kid = 0U;
    }
}

static int
call_state_kid_evidence_differs(const dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update) {
    uint8_t kind = 0U;
    uint8_t alg = 0U;
    uint16_t kid = 0U;
    call_state_kid_evidence_after(snapshot, update, &kind, &alg, &kid);
    return kind != snapshot->kid_evidence || alg != snapshot->evidence_alg || kid != snapshot->evidence_kid;
}

/* The key generation a vendor key verdict is recorded under: the current one while @p vendor_key names a vendor key. */
static uint64_t
call_state_vendor_key_epoch(const dsd_state* state, uint8_t vendor_key) {
    return vendor_key != (uint8_t)DSD_CALL_VENDOR_KEY_NONE ? state->enc_lockout_key_epoch : 0U;
}

/* Whether @p update changes what the call is observed to carry (classification, values, audio, received fields): what
   moves its activity time (updated_m), which scan holds read. */
static int
call_state_crypto_observation_differs(const dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update) {
    const int owns = call_state_crypto_update_owns_values(snapshot, update);
    return snapshot->crypto != update->classification
           || (owns && (snapshot->algid != update->algid || snapshot->kid != update->kid || snapshot->mi != update->mi))
           || snapshot->audio_permitted != (update->audio_permitted ? 1U : 0U)
           || call_state_crypto_receives_new(snapshot, update) || call_state_crypto_withdraws(snapshot, update) != 0U
           || call_state_enc_received_after(snapshot, update) != snapshot->enc_received;
}

/* Whether @p update changes only what displays read (key ID evidence, vendor key verdict, the reevaluation mark): the
   record and its revision change, the call's activity time does not (issue #995). */
static int
call_state_crypto_display_differs(const dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update) {
    return call_state_kid_evidence_differs(snapshot, update) || snapshot->vendor_key != update->vendor_key
           || snapshot->crypto_reevaluate != 0U;
}

// Received values are sticky for the epoch: only an update that received a field replaces it, so a forced, inferred
// or cleared live value republished later changes algid/kid and leaves what the air carried alone. Checked signalling
// that contradicts a received field (dsd_call_crypto_update::contradicted) withdraws it.
static void
call_state_apply_received_crypto(dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update) {
    const uint8_t withdrawn = call_state_crypto_withdraws(snapshot, update);
    if ((withdrawn & DSD_CALL_CRYPTO_RX_ALG) != 0U) {
        snapshot->received_algid = 0U;
    }
    if ((withdrawn & DSD_CALL_CRYPTO_RX_KID) != 0U) {
        snapshot->received_kid = 0U;
    }
    snapshot->crypto_received &= (uint8_t)~withdrawn;
    if ((update->received & DSD_CALL_CRYPTO_RX_ALG) != 0U) {
        snapshot->received_algid = update->algid;
        snapshot->crypto_received |= (uint8_t)DSD_CALL_CRYPTO_RX_ALG;
    }
    if ((update->received & DSD_CALL_CRYPTO_RX_KID) != 0U) {
        snapshot->received_kid = update->kid;
        snapshot->crypto_received |= (uint8_t)DSD_CALL_CRYPTO_RX_KID;
    }
}

/* Write @p update into @p snapshot: classification, the values it owns, audio, the checked encryption indication, key ID
   evidence, the vendor key verdict (recorded under @p vendor_key_epoch) and, unless carried, the received fields. */
static void
call_state_apply_crypto_update(dsd_call_snapshot* snapshot, const dsd_call_crypto_update* update,
                               uint64_t vendor_key_epoch) {
    snapshot->crypto = update->classification;
    if (call_state_crypto_update_owns_values(snapshot, update)) {
        snapshot->algid = update->algid;
        snapshot->kid = update->kid;
        snapshot->mi = update->mi;
        snapshot->crypto_restored = 0U;
    }
    snapshot->audio_permitted = update->audio_permitted ? 1U : 0U;
    // The new call's own checked indication, whatever values it carries.
    snapshot->enc_received = call_state_enc_received_after(snapshot, update);
    call_state_kid_evidence_after(snapshot, update, &snapshot->kid_evidence, &snapshot->evidence_alg,
                                  &snapshot->evidence_kid);
    snapshot->vendor_key = update->vendor_key;
    snapshot->vendor_key_epoch = vendor_key_epoch;
    snapshot->crypto_reevaluate = 0U; // the classification is this update's
    if (!update->carried) {
        call_state_apply_received_crypto(snapshot, update);
    }
}

static int
call_state_update_crypto(dsd_state* state, uint8_t slot, int protocol, const dsd_call_crypto_update* update,
                         int include_ended) {
    if (!state || !update || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return -1;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (!call_state_crypto_target_accepts(snapshot, protocol, include_ended)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    // Provenance bits accumulate: an update that adds none (a clean repeat, or RAS on a call already marked RAS)
    // changes nothing, but a failure arriving on a RAS-only call still has to land.
    const uint8_t crc_invalid = state->event_crc_invalid[slot];
    const uint64_t vendor_key_epoch = call_state_vendor_key_epoch(state, update->vendor_key);
    const int observed = call_state_crypto_observation_differs(snapshot, update)
                         || (uint8_t)(crc_invalid & ~snapshot->crc_invalid) != 0U;
    if (!observed && !call_state_crypto_display_differs(snapshot, update)
        && snapshot->vendor_key_epoch == vendor_key_epoch) {
        // A retained ended call is re-described by every carrier repeat.
        // Bumping the revision for an identical snapshot makes consumers that
        // poll on revision churn once per repeat for no observable change.
        dsd_call_state_ext_unlock(ext);
        return 1;
    }
    call_state_apply_crypto_update(snapshot, update, vendor_key_epoch);
    snapshot->crc_invalid |= crc_invalid;
    if (observed && snapshot->phase == DSD_CALL_PHASE_ACTIVE) {
        snapshot->updated_m = call_state_observed_m(update->observed_m);
    }
    // An ended call keeps the updated_m it had when it ended: moving it past
    // ended_m would make a finished call look freshly updated to consumers
    // that order by recency.
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

static int
key_selection_equal(const dsd_call_key_selection* a, const dsd_call_key_selection* b) {
    return a->valid == b->valid && a->key_epoch == b->key_epoch && a->source == b->source
           && a->signaled_id == b->signaled_id && a->effective_id == b->effective_id && a->available == b->available
           && a->fallback == b->fallback && a->algorithm == b->algorithm && strcmp(a->profile_ref, b->profile_ref) == 0;
}

static int
key_selection_values_valid(dsd_call_key_source source, int available, int fallback) {
    return (unsigned int)source <= DSD_CALL_KEY_DEFAULT && available >= -1 && available <= 1 && fallback >= 0
           && fallback <= DSD_CALL_KEY_FALLBACK_UNKNOWN_ALGORITHM;
}

int
dsd_call_state_note_key_selection(dsd_state* state, uint8_t slot, int protocol, uint64_t epoch,
                                  dsd_call_key_source source, int signaled_id, int effective_id, int available,
                                  int fallback) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE || !epoch
        || !key_selection_values_valid(source, available, fallback)) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_key_selection selection;
    DSD_MEMSET(&selection, 0, sizeof(selection));
    selection.valid = 1;
    selection.key_epoch = state->enc_lockout_key_epoch;
    selection.source = (uint8_t)source;
    selection.signaled_id = (uint16_t)signaled_id;
    selection.effective_id = effective_id;
    selection.available = (int8_t)available;
    selection.fallback = (uint8_t)fallback;
    DSD_MEMCPY(selection.profile_ref, state->key_profile_ref, sizeof(selection.profile_ref));
    selection.profile_ref[sizeof(selection.profile_ref) - 1U] = '\0';
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    if (call->epoch != epoch || call->phase == DSD_CALL_PHASE_IDLE
        || !dsd_call_state_update_is_protocols(call, protocol)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    selection.algorithm = call->algid;
    if (!key_selection_equal(&call->key_selection, &selection) || call->crypto_reevaluate != 0U) {
        call->key_selection = selection;
        call->crypto_reevaluate = 0U;
        call->revision = call_state_next_nonzero(call->revision);
        ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    }
    dsd_call_state_ext_unlock(ext);
    return 1;
}

/* Forget the crypto values a replaced transmission could have published into @p snapshot: ALG ID, key id, MI, received
   fields, the restored mark, the received encryption indication, the key ID evidence, the vendor key verdict and the
   key selection (issue #995): none of them is the new call's. */
static void
call_state_clear_crypto_values(dsd_call_snapshot* snapshot) {
    snapshot->kid_evidence = (uint8_t)DSD_CALL_KID_EVIDENCE_NONE;
    snapshot->evidence_alg = 0U;
    snapshot->evidence_kid = 0U;
    snapshot->vendor_key = (uint8_t)DSD_CALL_VENDOR_KEY_NONE;
    snapshot->vendor_key_epoch = 0U;
    snapshot->crypto_reevaluate = 0U;
    DSD_MEMSET(&snapshot->key_selection, 0, sizeof(snapshot->key_selection));
    snapshot->algid = 0U;
    snapshot->kid = 0U;
    snapshot->mi = 0U;
    snapshot->crypto_received = 0U;
    snapshot->received_algid = 0U;
    snapshot->received_kid = 0U;
    snapshot->crypto_restored = 0U;
    snapshot->enc_received = 0U;
}

/* Whether @p snapshot holds no crypto values a replaced transmission could have published into it. */
static int
call_state_crypto_values_empty(const dsd_call_snapshot* snapshot) {
    return snapshot->algid == 0U && snapshot->kid == 0U && snapshot->mi == 0U && snapshot->crypto_received == 0U
           && snapshot->received_algid == 0U && snapshot->received_kid == 0U && snapshot->crypto_restored == 0U
           && snapshot->enc_received == 0U && snapshot->kid_evidence == (uint8_t)DSD_CALL_KID_EVIDENCE_NONE
           && snapshot->evidence_alg == 0U && snapshot->evidence_kid == 0U
           && snapshot->vendor_key == (uint8_t)DSD_CALL_VENDOR_KEY_NONE && snapshot->vendor_key_epoch == 0U
           && snapshot->key_selection.valid == 0U && snapshot->crypto_reevaluate == 0U;
}

int
dsd_call_state_forget_crypto_values(dsd_state* state, uint8_t slot, int protocol) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0; /* no call has opened in any slot yet: no active epoch */
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch == 0U || snapshot->phase != DSD_CALL_PHASE_ACTIVE
        || !dsd_call_state_update_is_protocols(snapshot, protocol) || call_state_crypto_values_empty(snapshot)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    call_state_clear_crypto_values(snapshot);
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

/* Whether @p snapshot holds nothing a message describing another call could have published into it: no class beyond
   generic voice, no service metadata, no crypto classification, audio permission or values. */
static int
call_state_description_empty(const dsd_call_snapshot* snapshot) {
    return snapshot->kind != DSD_CALL_KIND_GROUP_VOICE && snapshot->kind != DSD_CALL_KIND_PRIVATE_VOICE
           && snapshot->has_service_metadata == 0U && snapshot->service_options == 0U && snapshot->emergency == 0U
           && snapshot->priority == 0U && snapshot->crypto == DSD_CALL_CRYPTO_UNKNOWN && snapshot->audio_permitted == 0U
           && call_state_crypto_values_empty(snapshot);
}

int
dsd_call_state_forget_call_description(dsd_state* state, uint8_t slot, int protocol) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0; /* no call has opened in any slot yet: no active epoch */
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch == 0U || snapshot->phase != DSD_CALL_PHASE_ACTIVE
        || !dsd_call_state_update_is_protocols(snapshot, protocol) || call_state_description_empty(snapshot)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    if (snapshot->kind == DSD_CALL_KIND_GROUP_VOICE || snapshot->kind == DSD_CALL_KIND_PRIVATE_VOICE) {
        snapshot->kind = DSD_CALL_KIND_VOICE;
    }
    snapshot->service_options = 0U;
    snapshot->emergency = 0U;
    snapshot->priority = 0U;
    snapshot->has_service_metadata = 0U;
    snapshot->crypto = DSD_CALL_CRYPTO_UNKNOWN;
    snapshot->audio_permitted = 0U;
    call_state_clear_crypto_values(snapshot);
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

/* Record @p kind / @p alg / @p kid as @p snapshot's key ID evidence (dsd_call_state_note_kid_evidence()): WITHDRAWN
   clears it; a message naming a cipher retires a vendor key verdict. Returns whether the snapshot changed. */
static int
call_state_note_kid_evidence(dsd_call_snapshot* snapshot, dsd_call_kid_evidence kind, uint8_t alg, uint16_t kid) {
    const int withdrawn = kind == DSD_CALL_KID_EVIDENCE_WITHDRAWN;
    const uint8_t next_kind = withdrawn ? (uint8_t)DSD_CALL_KID_EVIDENCE_NONE : (uint8_t)kind;
    const uint8_t next_alg = withdrawn ? 0U : alg;
    const uint16_t next_kid = withdrawn ? 0U : kid;
    const int retire_vendor = !withdrawn && snapshot->vendor_key != (uint8_t)DSD_CALL_VENDOR_KEY_NONE;
    if (snapshot->kid_evidence == next_kind && snapshot->evidence_alg == next_alg && snapshot->evidence_kid == next_kid
        && !retire_vendor) {
        return 0;
    }
    snapshot->kid_evidence = next_kind;
    snapshot->evidence_alg = next_alg;
    snapshot->evidence_kid = next_kid;
    if (retire_vendor) {
        snapshot->vendor_key = (uint8_t)DSD_CALL_VENDOR_KEY_NONE;
        snapshot->vendor_key_epoch = 0U;
        snapshot->crypto_reevaluate = 1U;
    }
    return 1;
}

static int
call_state_kid_evidence_kind_valid(dsd_call_kid_evidence kind) {
    return kind != DSD_CALL_KID_EVIDENCE_NONE && (unsigned int)kind <= (unsigned int)DSD_CALL_KID_EVIDENCE_WITHDRAWN;
}

int
dsd_call_state_note_kid_evidence(dsd_state* state, uint8_t slot, int protocol, uint64_t epoch,
                                 dsd_call_kid_evidence kind, uint8_t alg, uint16_t kid) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE || epoch == 0U
        || !call_state_kid_evidence_kind_valid(kind)) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch != epoch || snapshot->phase != DSD_CALL_PHASE_ACTIVE
        || !dsd_call_state_update_is_protocols(snapshot, protocol)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    if (call_state_note_kid_evidence(snapshot, kind, alg, kid)) {
        // Not an observation of the call: the slot's revision stays (see the declaration), the store's moves.
        ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    }
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_update_crypto(dsd_state* state, uint8_t slot, int protocol, const dsd_call_crypto_update* update) {
    return call_state_update_crypto(state, slot, protocol, update, 0);
}

int
dsd_call_state_update_retained_crypto(dsd_state* state, uint8_t slot, int protocol,
                                      const dsd_call_crypto_update* update) {
    return call_state_update_crypto(state, slot, protocol, update, 1);
}

int
dsd_call_state_update_media(dsd_state* state, uint8_t slot, int media_active, double observed_m) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return -1;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch == 0U || snapshot->phase != DSD_CALL_PHASE_ACTIVE) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    const double now_m = call_state_observed_m(observed_m);
    snapshot->media_active = media_active ? 1U : 0U;
    snapshot->updated_m = now_m;
    if (media_active) {
        if (snapshot->media_started_m <= 0.0) {
            snapshot->media_started_m = now_m;
        }
        snapshot->media_updated_m = now_m;
        /* The admitted call's media, heard on the -Y stay it plays on (issue #834): a stay a refused step began with
           the call going on and no observation since. */
        state->scan_y_call_seq++;
    }
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

/* The protocol a frame's media counts for: P25 Phase 1 and Phase 2 are one protocol, as for crypto updates. */
static int
call_state_media_family(int protocol) {
    return DSD_SYNC_IS_P25P2(protocol) ? dsd_call_state_protocol_family(DSD_SYNC_P25P1_POS)
                                       : dsd_call_state_protocol_family(protocol);
}

static int
call_state_note_checked_media(dsd_state* state, uint8_t slot, int protocol, uint8_t tetra_direct, double observed_m) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE) {
        return -1;
    }
    dsd_scan_observation_origin origin;
    if (!dsd_state_scan_observation_origin(state, &origin)) {
        return 0; /* the frame was cut: none of it is any visit's */
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return -1;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch == 0U || snapshot->phase != DSD_CALL_PHASE_ACTIVE
        || call_state_media_family(snapshot->protocol) != call_state_media_family(protocol)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    const double now_m = call_state_observed_m(observed_m);
    if (snapshot->checked_media_started_m <= 0.0 || snapshot->checked_media_origin.visit != origin.visit
        || snapshot->checked_media_origin.carrier_seq != origin.carrier_seq
        || snapshot->checked_media_tetra_direct != tetra_direct) {
        /* Checked media of another visit, carrier or TETRA mode is no part of this span. */
        snapshot->checked_media_started_m = now_m;
        snapshot->checked_media_origin = origin;
        snapshot->checked_media_tetra_direct = tetra_direct;
    }
    snapshot->checked_media_updated_m = now_m;
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_note_checked_media(dsd_state* state, uint8_t slot, int protocol, double observed_m) {
    return call_state_note_checked_media(state, slot, protocol, 0U, observed_m);
}

int
dsd_call_state_note_checked_media_tetra(dsd_state* state, uint8_t slot, int direct, double observed_m) {
    return call_state_note_checked_media(state, slot, DSD_SYNC_TETRA_NDB_POS, direct ? 1U : 0U, observed_m);
}

/* The system and site the call's carrier had named when the call ended, while the reception is still the one the call
   began on: the same reception generation (dsd_state_reception_generation()), so not reset or replaced since, and no
   retune or change of P25 phase in between, which keep the record's epoch (issue #800, fail closed).
   Otherwise none: a row that never read its reception keeps an unknown one under the call's own generation, never the
   scope of the reception the receiver is on now. */
static void
call_state_capture_ended_identity(const dsd_state* state, dsd_call_snapshot* snapshot) {
    if (dsd_state_reception_generation(state) == snapshot->rx_gen) {
        snapshot->ended_rx_id = state->rx_id;
    } else {
        DSD_MEMSET(&snapshot->ended_rx_id, 0, sizeof(snapshot->ended_rx_id));
    }
    call_state_retain_rx_id(snapshot, &state->rx_id);
    const uint8_t mode = state->tetra_pub.mode;
    snapshot->ended_tetra_direct = (DSD_SYNC_IS_TETRA(snapshot->protocol) && mode >= DSD_TETRA_MODE_DMO_DIRECT
                                    && mode <= DSD_TETRA_MODE_DMO_REPEATER_GATEWAY)
                                       ? 1U
                                       : 0U;
}

/* Whether an end for @p reason, decoded by @p own_protocol's decoder (DSD_SYNC_NONE: by none named) and naming a call
   of @p own_kind, is the call's own terminator: a verified one, of the call's own protocol, of a kind that does not
   contradict the call's (call_state_kind_changed()) (dsd_call_snapshot::own_terminator, issue #888). */
static uint8_t
call_state_own_terminator(const dsd_call_snapshot* snapshot, dsd_call_end_reason reason, int own_protocol,
                          dsd_call_kind own_kind) {
    return reason == DSD_CALL_END_TERMINATOR && own_protocol != DSD_SYNC_NONE
                   && dsd_call_state_protocol_family(snapshot->protocol) == dsd_call_state_protocol_family(own_protocol)
                   && !call_state_kind_changed(snapshot->kind, own_kind)
               ? 1U
               : 0U;
}

static int
call_state_end(dsd_state* state, uint8_t slot, double observed_m, dsd_call_end_reason reason, int own_protocol,
               dsd_call_kind own_kind) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return -1;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    // Ending an already-ended epoch is a no-op, so the repeated noCarrier() calls
    // that fire while unsynced do not re-stamp ended_m: the reacquisition gap
    // stays anchored at the first end.
    if (snapshot->epoch == 0U || snapshot->phase != DSD_CALL_PHASE_ACTIVE) {
        // One exception: positive evidence that the transmission is over, arriving after a
        // recoverable end, must be able to retract the reacquisition permission that end
        // granted. The fade is often the last thing heard before the terminator that explains
        // it, so without this a second PTT on the same identity inside the gap folds into the
        // terminated call's row. Two strengths of evidence qualify: a verified terminator or an
        // EXPLICIT teardown retracts either recoverable reason, and a second unverified
        // terminator corroborates an unverified-terminator end -- two independently mis-typed
        // bursts in a row is not a plausible fade. An unverified terminator alone never
        // tightens a sync-loss end: it is the same fallible evidence the recoverable end exists
        // to distrust, and trusting it there would split a faded transmission in two and
        // release its held VOICE_END early. Only tightening toward a final reason is allowed --
        // TERMINATOR where the evidence was a terminator (verified, or corroborated by repeat),
        // EXPLICIT for a teardown -- and ended_m is deliberately left alone: the reason
        // changes, the moment the transmission stopped does not.
        const int retracts = (reason == DSD_CALL_END_EXPLICIT || reason == DSD_CALL_END_TERMINATOR)
                             && dsd_call_state_end_reason_is_recoverable(snapshot->end_reason);
        const int corroborates = reason == DSD_CALL_END_UNVERIFIED_TERMINATOR
                                 && snapshot->end_reason == (uint8_t)DSD_CALL_END_UNVERIFIED_TERMINATOR;
        if (snapshot->epoch != 0U && snapshot->phase == DSD_CALL_PHASE_ENDED && (retracts || corroborates)) {
            snapshot->end_reason = (reason == DSD_CALL_END_TERMINATOR || corroborates)
                                       ? (uint8_t)DSD_CALL_END_TERMINATOR
                                       : (uint8_t)DSD_CALL_END_EXPLICIT;
            snapshot->own_terminator = call_state_own_terminator(snapshot, reason, own_protocol, own_kind);
            snapshot->revision = call_state_next_nonzero(snapshot->revision);
            ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
            dsd_call_state_ext_unlock(ext);
            return 1;
        }
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    snapshot->phase = DSD_CALL_PHASE_ENDED;
    call_state_capture_ended_identity(state, snapshot);
    snapshot->end_reason = (uint8_t)reason;
    snapshot->own_terminator = call_state_own_terminator(snapshot, reason, own_protocol, own_kind);
    snapshot->media_active = 0U;
    snapshot->audio_permitted = 0U;
    snapshot->ended_m = call_state_observed_m(observed_m);
    snapshot->updated_m = snapshot->ended_m;
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_end_ex(dsd_state* state, uint8_t slot, double observed_m, dsd_call_end_reason reason) {
    return call_state_end(state, slot, observed_m, reason, DSD_SYNC_NONE, DSD_CALL_KIND_UNKNOWN);
}

int
dsd_call_state_end_own_terminator(dsd_state* state, uint8_t slot, double observed_m, int protocol, dsd_call_kind kind) {
    if (protocol == DSD_SYNC_NONE) {
        return -1;
    }
    return call_state_end(state, slot, observed_m, DSD_CALL_END_TERMINATOR, protocol, kind);
}

int
dsd_call_state_end(dsd_state* state, uint8_t slot, double observed_m) {
    return dsd_call_state_end_ex(state, slot, observed_m, DSD_CALL_END_EXPLICIT);
}

int
dsd_call_state_get(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out) {
    if (!state || !out || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return -1;
    }
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    *out = ext->calls.slots[slot];
    dsd_call_state_ext_unlock(ext);
#ifdef DSD_NEO_TEST_HOOKS
    atomic_fetch_add(&g_call_state_snapshot_copies, 1);
#endif
    return out->epoch != 0U ? 1 : 0;
}

uint32_t
dsd_call_state_observation_seq(const dsd_state* state, uint8_t slot) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return 0U;
    }
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (!ext) {
        return 0U;
    }
    dsd_call_state_ext_lock(ext);
    const uint32_t seq = ext->observation_seq[slot];
    dsd_call_state_ext_unlock(ext);
    return seq;
}

int
dsd_call_state_get_revision(const dsd_state* state, uint8_t slot, uint64_t* epoch, uint64_t* revision) {
    if (!state || !epoch || !revision || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return -1;
    }
    *epoch = 0U;
    *revision = 0U;
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    *epoch = ext->calls.slots[slot].epoch;
    *revision = ext->calls.slots[slot].revision;
    dsd_call_state_ext_unlock(ext);
    return *epoch != 0U ? 1 : 0;
}

int
dsd_call_state_copy_snapshot(const dsd_state* state, dsd_call_state_snapshot* out) {
    if (!state || !out) {
        return -1;
    }
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (!ext) {
        DSD_MEMSET(out, 0, sizeof(*out));
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    *out = ext->calls;
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_restore_snapshot(dsd_state* state, const dsd_call_state_snapshot* snapshot) {
    if (!state || !snapshot) {
        return -1;
    }
    dsd_call_state_ext* ext = call_state_ext_obtain(state, 1); // a restore: the snapshot carries its epoch sequence
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    ext->calls = *snapshot;
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        if (ext->epoch_sequence[slot] < snapshot->slots[slot].epoch) {
            ext->epoch_sequence[slot] = snapshot->slots[slot].epoch;
        }
    }
    call_state_note_epoch_floor(state, ext);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_context_copy_snapshot(const dsd_state* state, dsd_call_context_snapshot* out) {
    if (!state || !out) {
        return -1;
    }
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (!ext) {
        DSD_MEMSET(out, 0, sizeof(*out));
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    out->calls = ext->calls;
    out->recent = ext->recent;
    DSD_MEMCPY(out->events, ext->events, sizeof(out->events));
    dsd_call_state_ext_unlock(ext);
    return 1;
}

void
dsd_call_state_invalidate_event_lifecycle(dsd_call_event_lifecycle* lifecycle) {
    if (lifecycle == NULL) {
        return;
    }
    lifecycle->committed_seq = 0U;
    lifecycle->committed_epoch = 0U;
    lifecycle->committed_valid = 0U;
    lifecycle->reacquired_epoch = 0U;
    lifecycle->reacquired_from_epoch = 0U;
    // A held VOICE_END describes a row that is going away. Firing it later would beep the end of
    // a transmission the operator can no longer see.
    lifecycle->end_alert_pending = 0U;
    lifecycle->end_alert_due_m = 0.0;
    // Same for a held keep-or-drop verdict: the staged row it was waiting to resolve is gone.
    lifecycle->drop_hold_pending = 0U;
    lifecycle->drop_hold_due_m = 0.0;
    // Both halves of the env pair go, matching the epoch-change path in dsd_events.c. A row staged
    // directly by a protocol never passes through the renderer, so a surviving staged_env would be
    // promoted into committed_env when that row commits and a later merge would re-render against
    // a decoder context from before this invalidation.
    DSD_MEMSET(&lifecycle->staged_env, 0, sizeof(lifecycle->staged_env));
    DSD_MEMSET(&lifecycle->committed_env, 0, sizeof(lifecycle->committed_env));
}

uint64_t
dsd_call_state_pending_row_epoch(const dsd_state* state, uint8_t slot) {
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (!ext || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return 0U;
    }
    dsd_call_state_ext_lock(ext);
    const uint64_t epoch = dsd_call_state_pending_row_epoch_locked(ext, slot);
    dsd_call_state_ext_unlock(ext);
    return epoch;
}

uint64_t
dsd_call_state_pending_row_epoch_locked(const dsd_call_state_ext* ext, uint8_t slot) {
    if (!ext || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return 0U;
    }
    const dsd_call_event_lifecycle* lifecycle = &ext->events[slot];
    return lifecycle->ended_committed ? 0U : lifecycle->epoch;
}

int
dsd_call_context_restore_snapshot(dsd_state* state, const dsd_call_context_snapshot* snapshot) {
    if (!state || !snapshot) {
        return -1;
    }
    dsd_call_state_ext* ext = call_state_ext_obtain(state, 1); // a restore: the snapshot carries its epoch sequence
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    ext->calls = snapshot->calls;
    ext->recent = snapshot->recent;
    DSD_MEMCPY(ext->events, snapshot->events, sizeof(ext->events));
    for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        if (ext->epoch_sequence[slot] < snapshot->calls.slots[slot].epoch) {
            ext->epoch_sequence[slot] = snapshot->calls.slots[slot].epoch;
        }
        // The lifecycle is saved and restored per trunk-scan target while the event history
        // itself is global, so a commit reference -- or a VOICE_END held on the global monotonic
        // clock -- carried across a hop would describe one target's row while the other target is
        // running. Invalidate rather than relocate.
        dsd_call_state_invalidate_event_lifecycle(&ext->events[slot]);
        // Clearing the commit reference blocks the row merge but not the rest of reacquisition:
        // the monotonic clock is global, so a slot saved mid-fade would still satisfy the gap
        // test on the new target and suppress the first call's VOICE_START alert while seeding
        // it with the old target's identity. A restored end is a hop, never a resumable fade.
        // This lives on the call snapshot rather than the lifecycle, so it stays here. A teardown is no terminator, so
        // the mark of the call's own one goes with the reason it replaces (issue #888).
        if (ext->calls.slots[slot].phase == DSD_CALL_PHASE_ENDED) {
            ext->calls.slots[slot].end_reason = (uint8_t)DSD_CALL_END_EXPLICIT;
            ext->calls.slots[slot].own_terminator = 0U;
        }
    }
    call_state_note_epoch_floor(state, ext);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_note_source_verdict(dsd_state* state, uint8_t slot, uint64_t epoch, uint32_t source, int checked,
                                   uint64_t rx_gen) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || epoch == 0U) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch != epoch) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    snapshot->source_checked = (uint8_t)(checked != 0 && source != 0U);
    snapshot->source_checked_id = source;
    snapshot->source_checked_rx_gen = rx_gen;
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_note_source_doubt(dsd_state* state, uint8_t slot, uint64_t epoch, int doubted) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || epoch == 0U) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch != epoch) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    snapshot->source_doubted = (uint8_t)(doubted != 0);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_source_learnable(const dsd_state* state, const dsd_call_snapshot* call) {
    if (!state || !call || call->ota_source_id == 0U || call->ota_source_id > UINT32_MAX) {
        return 0;
    }
    if (!DSD_SYNC_IS_P25(call->protocol)) {
        return 1;
    }
    return call->source_doubted == 0U && call->source_checked != 0U
           && call->source_checked_id == (uint32_t)call->ota_source_id
           && call->source_checked_rx_gen == dsd_state_reception_generation(state);
}

static int
call_state_source_home_equal(const dsd_call_source_home* a, const dsd_call_source_home* b) {
    return a->unit == b->unit && a->wacn == b->wacn && a->sysid == b->sysid;
}

int
dsd_call_state_note_source_home(dsd_state* state, uint8_t slot, int protocol, const dsd_call_source_home* home,
                                int* replaced) {
    if (replaced) {
        *replaced = 0;
    }
    if (!state || !home || home->valid == 0U || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch == 0U || snapshot->phase != DSD_CALL_PHASE_ACTIVE
        || !dsd_call_state_update_is_protocols(snapshot, protocol)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    if (snapshot->source_home.valid != 0U && call_state_source_home_equal(&snapshot->source_home, home)) {
        /* The same radio, now perhaps with a working address: the home is bound to the one it was named with last. A
           repeat that names no working address keeps the one the radio was named with, which it does not contradict. */
        if (home->source != 0U) {
            snapshot->source_home.source = home->source;
        }
        dsd_call_state_ext_unlock(ext);
        return 1;
    }
    if (replaced) {
        *replaced = snapshot->source_home.valid != 0U;
    }
    snapshot->source_home = *home;
    snapshot->source_home.withdrawn = 0U;
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_note_source_address(dsd_state* state, uint8_t slot, int protocol, uint32_t source, int* dropped) {
    if (dropped) {
        *dropped = 0;
    }
    if (!state || source == 0U || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->epoch == 0U || snapshot->phase != DSD_CALL_PHASE_ACTIVE
        || !dsd_call_state_update_is_protocols(snapshot, protocol)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    /* A home named with another working address, or with none, is an earlier talker's: the observation that brought
       this one fills an absent working address without a new epoch, so the call would go on naming that radio. */
    if (snapshot->source_home.valid != 0U && snapshot->source_home.source != source) {
        DSD_MEMSET(&snapshot->source_home, 0, sizeof(snapshot->source_home));
        snapshot->source_home.withdrawn = 1U;
        snapshot->revision = call_state_next_nonzero(snapshot->revision);
        ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
        if (dropped) {
            *dropped = 1;
        }
    }
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_format_home_source(const dsd_call_snapshot* call, char* out, size_t out_size) {
    if (!out || out_size == 0U) {
        return 0;
    }
    out[0] = '\0';
    if (!call || !DSD_SYNC_IS_P25(call->protocol) || call->ota_source_id != 0U || call->source_home.valid == 0U) {
        return 0;
    }
    const int written = DSD_SNPRINTF(out, out_size, "%u@%03X", (unsigned int)call->source_home.unit,
                                     (unsigned int)call->source_home.sysid);
    if (written < 0 || (size_t)written >= out_size) {
        /* A cut identity could read as a local radio's ID: none rather than part of one. */
        out[0] = '\0';
        return 0;
    }
    return 1;
}

int
dsd_call_state_enrich_text(dsd_state* state, uint8_t slot, int protocol, uint64_t epoch, const char* source_text,
                           const char* target_text, const char* route0_text, const char* route1_text,
                           double observed_m) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || protocol == DSD_SYNC_NONE || epoch == 0U) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    if (snapshot->phase != DSD_CALL_PHASE_ACTIVE || snapshot->epoch != epoch
        || !dsd_call_state_update_is_protocols(snapshot, protocol)) {
        dsd_call_state_ext_unlock(ext);
        return 0;
    }
    call_state_apply_text(snapshot->source_text, source_text);
    call_state_apply_text(snapshot->target_text, target_text);
    call_state_apply_text(snapshot->route_text[0], route0_text);
    call_state_apply_text(snapshot->route_text[1], route1_text);
    snapshot->updated_m = call_state_observed_m(observed_m);
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_call_state_update_policy_target(dsd_state* state, uint8_t slot, uint64_t epoch, uint64_t policy_target) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || epoch == 0U || policy_target == 0U) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    int changed = 0;
    if (snapshot->phase == DSD_CALL_PHASE_ACTIVE && snapshot->epoch == epoch
        && snapshot->policy_target_id != policy_target) {
        snapshot->policy_target_id = policy_target;
        snapshot->revision = call_state_next_nonzero(snapshot->revision);
        ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
        changed = 1;
    }
    dsd_call_state_ext_unlock(ext);
    return changed;
}

/* Write @p call's verified talkgroup proof (issue #903) into the epoch's own history rows: the staged row while the
   slot's lifecycle has opened the epoch and not yet committed its end, and the row the epoch already committed, when
   it lacks one (a revision: commit_rev moves, so a mirror of the committed rows reads it). A row of another epoch is
   never touched. Rendering copies the proof into the staged row too; writing it here keeps a commit that runs before
   the next render (the epoch-change path commits the staged row as it stands) from losing it. Caller holds the
   call-state mutex. */
static void
call_state_stamp_verified_rows(dsd_state* state, const dsd_call_state_ext* ext, uint8_t slot,
                               const dsd_call_snapshot* call) {
    if (state->event_history_s == NULL) {
        return;
    }
    Event_History_I* ring = &state->event_history_s[slot];
    const dsd_call_event_lifecycle* lifecycle = &ext->events[slot];
    int changed = 0;
    /* Whether the input is live now (issue #903): the input in force as the proof arrived, and, when the epoch's own
       staged row was rendered since its last commit, that row's live-input latch, which every render ANDs with the
       input then. A staged row no render built yet (a commit just cleared it) says nothing either way. A proof noted
       while the input is not live closes the staged row's latch too, so a commit after a switch back to a live input
       (with no render between) still reads it shut; a render that begins the row ANDs it with the call's verdict. */
    uint8_t live_now = call->heard_live_input;
    if (lifecycle->epoch == call->epoch && !lifecycle->ended_committed) {
        Event_History* staged = &ring->Event_History_Items[0];
        staged->heard_variant = call->heard_variant;
        staged->heard_id = call->heard_id;
        if (staged->channel_label_resolved != 0U) {
            live_now = (uint8_t)(live_now != 0U && staged->live_input != 0U);
        }
        staged->live_input = (uint8_t)(staged->live_input != 0U && live_now != 0U);
        changed = 1;
    }
    const uint8_t index =
        lifecycle->committed_epoch == call->epoch ? dsd_call_event_committed_row_index(ring, lifecycle) : (uint8_t)0U;
    /* Always none here: heard_noted lets one note per epoch through, so a committed row is never re-proved. */
    if (index != 0U && ring->Event_History_Items[index].heard_variant == (uint8_t)DSD_HEARD_TG_NONE) {
        Event_History* committed = &ring->Event_History_Items[index];
        committed->heard_variant = call->heard_variant;
        committed->heard_id = call->heard_id;
        /* A proof noted while the input is not live clears the row's live input: fail closed. */
        committed->live_input = (uint8_t)(committed->live_input != 0U && live_now != 0U);
        ring->commit_rev++;
        changed = 1;
    }
    if (changed) {
        dsd_event_history_mark_dirty(ring);
    }
}

/* Whether the receive policy in force lets @p call's traffic prove a talkgroup of the system (issue #903): an
   access-code filter (DCC, RAN, NAC) admits the code its carrier is decoded with now, for the call's protocol and
   slot, which must still be the service the call was received with. A filter still checking (no code verified yet)
   admits nothing yet, and a code the filter rejects is traffic of another system. The slot filter is not asked: it
   picks a timeslot of the same system, as a talkgroup avoid picks a talkgroup. Protocols with no access-code filter
   (TETRA among them) are always admitted, as is everything with no filter on. Caller holds the call-state mutex. */
static int
call_state_receive_code_admits(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call,
                               uint8_t slot) {
    if (!dsd_receive_filters_enabled(opts)) {
        return 1;
    }
    dsd_receive_identity live;
    dsd_receive_identity_current(state, call->protocol, slot, &live);
    if (dsd_receive_identity_changed(&call->receive_identity, &live)) {
        return 0;
    }
    live.slot = 0U;
    live.slot_pending = 0U;
    return dsd_receive_identity_admitted(opts, &live);
}

void
dsd_call_state_note_verified_target(const dsd_opts* opts, dsd_state* state, uint8_t slot, uint64_t transmission_epoch,
                                    const dsd_heard_tg_input* in) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT || transmission_epoch == 0U || !in) {
        return;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* snapshot = &ext->calls.slots[slot];
    /* Traffic the receive filters do not admit proves nothing and leaves the epoch unclassified, so a checked message
       once its code is verified and admitted can still prove it. */
    if (snapshot->phase != DSD_CALL_PHASE_ACTIVE || snapshot->heard_noted != 0U
        || dsd_call_snapshot_transmission(snapshot) != transmission_epoch
        || !call_state_receive_code_admits(opts, state, snapshot, slot)) {
        dsd_call_state_ext_unlock(ext);
        return;
    }
    /* Classified here, once per epoch, and frozen: a later checked message, a render or a rebuilt staged row only
       reads the result. */
    snapshot->heard_noted = 1U;
    if (dsd_heard_tg_ordinary(in)) {
        snapshot->heard_variant = (uint8_t)in->variant;
        snapshot->heard_id = in->id;
        snapshot->heard_live_input = (uint8_t)dsd_opts_input_is_live(opts);
        call_state_stamp_verified_rows(state, ext, slot, snapshot);
    }
    snapshot->revision = call_state_next_nonzero(snapshot->revision);
    ext->calls.revision = call_state_next_nonzero(ext->calls.revision);
    dsd_call_state_ext_unlock(ext);
}

static int
recent_activity_index_valid(uint8_t index) {
    return index < DSD_RECENT_ACTIVITY_COUNT;
}

static void
recent_activity_copy_text(char* dst, size_t dst_size, const char* text) {
    if (!text) {
        dst[0] = '\0';
        return;
    }
    DSD_SNPRINTF(dst, dst_size, "%s", text);
}

int
dsd_recent_activity_publish(dsd_state* state, uint8_t index, const dsd_call_observation* observation,
                            const char* notice, uint64_t observed_m_ms) {
    if (!state || !recent_activity_index_valid(index) || (!observation && (!notice || notice[0] == '\0'))) {
        return -1;
    }
    const uint64_t now_ms = observed_m_ms != 0U ? observed_m_ms : dsd_decode_now_mono_ms();
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 1);
    if (!ext) {
        return -1;
    }
    dsd_call_state_ext_lock(ext);
    dsd_recent_activity_entry* entry = &ext->recent.entries[index];
    DSD_MEMSET(entry, 0, sizeof(*entry));
    if (observation) {
        entry->observation = *observation;
        call_state_normalize_text(entry->observation.source_text, observation->source_text);
        call_state_normalize_text(entry->observation.target_text, observation->target_text);
        call_state_normalize_text(entry->observation.route_text[0], observation->route_text[0]);
        call_state_normalize_text(entry->observation.route_text[1], observation->route_text[1]);
    }
    recent_activity_copy_text(entry->notice, sizeof(entry->notice), notice);
    entry->updated_m_ms = now_ms;
    ext->recent.revision = call_state_next_nonzero(ext->recent.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_recent_activity_clear(dsd_state* state, uint8_t index) {
    if (!state || !recent_activity_index_valid(index)) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    DSD_MEMSET(&ext->recent.entries[index], 0, sizeof(ext->recent.entries[index]));
    ext->recent.revision = call_state_next_nonzero(ext->recent.revision);
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_recent_activity_clear_all(dsd_state* state) {
    if (!state) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 1);
    if (ext) {
        dsd_call_state_ext_lock(ext);
        DSD_MEMSET(&ext->recent.entries, 0, sizeof(ext->recent.entries));
        ext->recent.revision = call_state_next_nonzero(ext->recent.revision);
        dsd_call_state_ext_unlock(ext);
        return 1;
    }
    return 0;
}

int
dsd_recent_activity_copy_snapshot(const dsd_state* state, dsd_recent_activity_snapshot* out) {
    if (!state || !out) {
        return -1;
    }
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (!ext) {
        DSD_MEMSET(out, 0, sizeof(*out));
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    *out = ext->recent;
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_recent_activity_restore_snapshot(dsd_state* state, const dsd_recent_activity_snapshot* snapshot) {
    if (!state || !snapshot) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 1);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    ext->recent = *snapshot;
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_recent_activity_expire(dsd_state* state, uint64_t now_m_ms, uint64_t ttl_ms) {
    if (!state) {
        return -1;
    }
    const uint64_t now_ms = now_m_ms != 0U ? now_m_ms : dsd_decode_now_mono_ms();
    const uint64_t max_age_ms = ttl_ms != 0U ? ttl_ms : DSD_RECENT_ACTIVITY_TTL_MS;
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    int expired = 0;
    dsd_call_state_ext_lock(ext);
    for (int i = 0; i < DSD_RECENT_ACTIVITY_COUNT; i++) {
        dsd_recent_activity_entry* entry = &ext->recent.entries[i];
        if (entry->updated_m_ms == 0U || now_ms < entry->updated_m_ms || now_ms - entry->updated_m_ms <= max_age_ms) {
            continue;
        }
        DSD_MEMSET(entry, 0, sizeof(*entry));
        expired++;
    }
    if (expired > 0) {
        ext->recent.revision = call_state_next_nonzero(ext->recent.revision);
    }
    dsd_call_state_ext_unlock(ext);
    return expired;
}

int
dsd_recent_activity_save(const dsd_state* state, uint8_t index, dsd_recent_activity_transaction* transaction) {
    if (!state || !transaction || !recent_activity_index_valid(index)) {
        return -1;
    }
    DSD_MEMSET(transaction, 0, sizeof(*transaction));
    transaction->valid = 1U;
    transaction->index = index;
    const dsd_call_state_ext* ext = dsd_call_state_ext_peek(state);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    transaction->entry = ext->recent.entries[index];
    dsd_call_state_ext_unlock(ext);
    return 1;
}

int
dsd_recent_activity_restore(dsd_state* state, const dsd_recent_activity_transaction* transaction) {
    if (!state || !transaction || !transaction->valid || !recent_activity_index_valid(transaction->index)) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (ext) {
        dsd_call_state_ext_lock(ext);
        ext->recent.entries[transaction->index] = transaction->entry;
        ext->recent.revision = call_state_next_nonzero(ext->recent.revision);
        dsd_call_state_ext_unlock(ext);
        return 1;
    }
    return 0;
}

int
dsd_call_state_copy_to_state(dsd_state* dst, const dsd_state* src) {
    if (!dst || !src) {
        return -1;
    }
    const dsd_call_state_ext* src_ext = dsd_call_state_ext_peek(src);
    if (!src_ext) {
        (void)dsd_state_ext_set(dst, DSD_STATE_EXT_CORE_CALL_STATE, NULL, NULL);
        return 0;
    }
    dsd_call_state_snapshot calls;
    dsd_recent_activity_snapshot recent;
    dsd_call_event_lifecycle events[DSD_CALL_STATE_SLOT_COUNT];
    uint64_t epoch_sequence[DSD_CALL_STATE_SLOT_COUNT];
    dsd_call_state_ext_lock(src_ext);
    calls = src_ext->calls;
    recent = src_ext->recent;
    DSD_MEMCPY(events, src_ext->events, sizeof(events));
    DSD_MEMCPY(epoch_sequence, src_ext->epoch_sequence, sizeof(epoch_sequence));
    dsd_call_state_ext_unlock(src_ext);

    // The copy carries the source's epoch sequence: no restart, so the destination's records keyed to it stand.
    dsd_call_state_ext* dst_ext = call_state_ext_obtain(dst, 1);
    if (!dst_ext) {
        (void)dsd_state_ext_set(dst, DSD_STATE_EXT_CORE_CALL_STATE, NULL, NULL);
        return -1;
    }
    dsd_call_state_ext_lock(dst_ext);
    dst_ext->calls = calls;
    dst_ext->recent = recent;
    DSD_MEMCPY(dst_ext->events, events, sizeof(events));
    DSD_MEMCPY(dst_ext->epoch_sequence, epoch_sequence, sizeof(epoch_sequence));
    call_state_note_epoch_floor(dst, dst_ext);
    dsd_call_state_ext_unlock(dst_ext);
    return 1;
}

#ifdef DSD_NEO_TEST_HOOKS
long
dsd_call_state_test_snapshot_copies(void) {
    return (long)atomic_load(&g_call_state_snapshot_copies);
}

void
dsd_call_state_test_alloc_reset(void) {
    g_call_state_alloc_calls = 0;
    g_call_state_alloc_fail_after = -1;
}

void
dsd_call_state_test_alloc_fail_after(long fail_after) {
    g_call_state_alloc_calls = 0;
    g_call_state_alloc_fail_after = fail_after;
}

int
dsd_call_state_test_set_epoch(dsd_state* state, uint8_t slot, uint64_t epoch) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return -1;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return 0;
    }
    dsd_call_state_ext_lock(ext);
    ext->calls.slots[slot].epoch = epoch;
    ext->calls.slots[slot].transmission_epoch = epoch;
    ext->epoch_sequence[slot] = epoch;
    call_state_note_epoch_floor(state, ext);
    dsd_call_state_ext_unlock(ext);
    return 1;
}
#endif

int
dsd_call_state_admitted_call_active(const dsd_opts* opts, const dsd_state* state, double now_m, double window_s) {
    for (int slot = 0; state && slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, (uint8_t)slot, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
            && now_m - call.updated_m < window_s && dsd_receive_allows(opts, state, call.protocol, slot)) {
            return 1;
        }
    }
    return 0;
}

void
dsd_call_state_refresh_receive(const dsd_opts* opts, dsd_state* state, uint8_t slot) {
    if (!opts || !state || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return;
    }
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    if (!ext) {
        return;
    }
    dsd_call_state_ext_lock(ext);
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    if (call->phase == DSD_CALL_PHASE_ACTIVE) {
        dsd_receive_identity identity;
        dsd_receive_identity_current(state, call->protocol, slot, &identity);
        if (dsd_receive_identity_changed(&call->receive_identity, &identity)) {
            if (call->protocol == DSD_SYNC_ANALOG) {
                /* An analog call's tone change is its own lifecycle's boundary (dsd_engine_analog_call_block()), which
                   closes its per-call recording against the call's row before that row is committed (issue #637).
                   Until then the call keeps the identity it began with, a BEGIN's seed included, and is named by it
                   (issue #667). */
                DSD_SNPRINTF(call->service_label, sizeof(call->service_label), "%s",
                             dsd_receive_service_name(&opts->receive.names, &call->receive_identity));
                dsd_call_state_ext_unlock(ext);
                return;
            }
            dsd_call_state_ext_unlock(ext);
            (void)dsd_call_state_end_ex(state, slot, 0.0, DSD_CALL_END_EXPLICIT);
            return;
        }
        call->receive_verdict = (uint8_t)dsd_receive_policy_match(&opts->receive, &identity);
        if (!dsd_receive_identity_changed(&call->receive_identity, &identity)) {
            dsd_receive_identity_merge(&call->receive_identity, &identity);
            DSD_SNPRINTF(call->service_label, sizeof(call->service_label), "%s",
                         dsd_receive_service_name(&opts->receive.names, &call->receive_identity));
        }
    }
    dsd_call_state_ext_unlock(ext);
}
