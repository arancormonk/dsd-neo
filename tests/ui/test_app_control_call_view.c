// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Shared slot-call display decision, independent of any frontend.
 */

#include <assert.h>
#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/dmr_t3_view.h>
#include <dsd-neo/core/analog_mode.h>
#include <dsd-neo/core/call_channel.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/app_control/call_view_internal.h"
#include "../../src/core/util/call_state_internal.h"

static dsd_state*
make_state(void) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    assert(state != NULL);
    assert(dsd_call_state_ensure(state) > 0);
    return state;
}

/* Counterpart to make_state(): dsd_call_state_ensure() hangs a ~17 KB call-state
   block off the extension table, so freeing the dsd_state alone leaks it. */
static void
destroy_state(dsd_state* state) {
    if (!state) {
        return;
    }
    dsd_state_ext_free_all(state);
    free(state->event_history_s);
    free(state);
}

static void
observe_group_call(dsd_state* state, uint8_t slot, uint64_t target, uint64_t source, double now_m) {
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, slot, source, target);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = now_m;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
}

/* Like make_state(), but also attaches a two-slot event history array so
   staged_group_name() has something to read instead of always taking its
   NULL-history early return. */
static dsd_state*
make_state_with_history(Event_History_I** history_out) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    assert(state != NULL);
    assert(dsd_call_state_ensure(state) > 0);
    Event_History_I* history = (Event_History_I*)calloc(DSD_CALL_STATE_SLOT_COUNT, sizeof(Event_History_I));
    assert(history != NULL);
    state->event_history_s = history;
    *history_out = history;
    return state;
}

/* Stage a CSV-imported group name on the slot's active (index 0) history row,
   the same row staged_group_name() reads. */
static void
stage_group_name(Event_History_I* history, uint8_t slot, uint32_t target_id, const char* name) {
    Event_History* item = &history[slot].Event_History_Items[0];
    item->target_id = target_id;
    DSD_SNPRINTF(item->t_name, sizeof(item->t_name), "%s", name);
}

/* Stage the scan channel the slot's active epoch was heard on: the event layer
   resolves it once per epoch onto the same index-0 row. */
static void
stage_channel_label(Event_History_I* history, uint8_t slot, const char* label) {
    Event_History* item = &history[slot].Event_History_Items[0];
    DSD_SNPRINTF(item->channel_label, sizeof(item->channel_label), "%s", label);
}

static void
test_idle_slot_reports_none(void) {
    dsd_state* state = make_state();
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_NONE);
    assert(view.tg_text[0] == '\0');
    destroy_state(state);
}

static void
test_active_call_reports_identity(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(view.tg_text, "51023") == 0);
    assert(strcmp(view.src_text, "1234567") == 0);
    /* No CSV group name staged, so the name falls back to the talkgroup text. */
    assert(strcmp(view.name, "51023") == 0);
    assert(view.tg_id == 51023U);
    assert(view.enc == 0U);
    assert(view.started_m == 10.0);
    assert(view.elapsed_ms >= 1900U && view.elapsed_ms <= 2100U);
    destroy_state(state);
}

/* hold_id is what a frontend's Hold sends: the call's ID when a hold can name it. An M17 call's target is its 48-bit
   callsign address, which a frontend's 32-bit hold command used to cut to an unrelated low ID; a number past 24 bits
   is no talkgroup or radio ID. Both give 0, while tg_id keeps the number for display. */
static void
test_hold_id_names_only_holdable_ids(void) {
    static const struct {
        uint64_t target;
        int protocol;
        uint32_t hold_id;
    } cases[] = {
        {51023U, DSD_SYNC_DMR_BS_VOICE_POS, 51023U},
        {0xFFFFFFU, DSD_SYNC_DMR_BS_VOICE_POS, 0xFFFFFFU},
        {0x1000000U, DSD_SYNC_DMR_BS_VOICE_POS, 0U},
        {0x9ABCDEF01234ULL, DSD_SYNC_M17_LSF_POS, 0U},
        {7U, DSD_SYNC_M17_LSF_POS, 0U},
        {1234U, DSD_SYNC_P25P1_POS, 1234U},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(cases[i].protocol, 0U, 99U, cases[i].target);
        observation.kind = DSD_CALL_KIND_GROUP_VOICE;
        observation.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        assert(view.tg_id == cases[i].target);
        assert(view.hold_id == cases[i].hold_id);
        destroy_state(state);
    }
}

/* hold_id is the choice every live-call Hold makes (dsd_tg_hold_id_of_snapshot()): a private call whose callee is not
   known yet is held by its caller; a call admitted for its policy target (a P25 patch call admitted for member 100 of
   supergroup 200) is held by that target, while tg_id keeps showing the over-the-air supergroup. */
static void
test_hold_id_follows_the_admitted_identity(void) {
    dsd_state* state = make_state();
    dsd_call_observation private_call = dsd_call_observation_data(DSD_SYNC_NXDN_POS, 0U, 4242U, 0U);
    private_call.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    private_call.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &private_call, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(view.tg_id == 0U);
    assert(view.hold_id == 4242U);
    destroy_state(state);

    state = make_state();
    dsd_call_observation patch = dsd_call_observation_data(DSD_SYNC_P25P1_POS, 0U, 77U, 200U);
    patch.kind = DSD_CALL_KIND_GROUP_VOICE;
    patch.policy_target_id = 100U;
    patch.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &patch, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(view.tg_id == 200U);
    assert(view.hold_id == 100U);
    destroy_state(state);

    /* A ProVoice group call with no target offers no hold: not its source (the audio gate judges a group call by its
       target, so that hold muted the very call), and an EDACS all-call, published so, matches no Hold at all. */
    for (int all_call = 0; all_call <= 1; all_call++) {
        state = make_state();
        dsd_call_observation provoice = dsd_call_observation_data(DSD_SYNC_PROVOICE_POS, 0U, 1010U, 0U);
        provoice.kind = DSD_CALL_KIND_GROUP_VOICE;
        provoice.service_options = (uint16_t)(EDACS_IS_VOICE | EDACS_IS_DIGITAL | (all_call ? EDACS_IS_ALL_CALL : 0));
        provoice.has_service_metadata = 1U;
        provoice.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &provoice, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        assert(view.hold_id == 0U);
        destroy_state(state);
    }
}

static void
test_tg_id_falls_back_to_policy_target_id(void) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 0U, 0U);
    observation.ota_source_id = 1234U;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.policy_target_id = 654321U;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    /* No OTA target ever decoded, so tg_id falls back to the policy-resolved id
       instead of staying 0. */
    assert(view.tg_id == 654321U);
    /* tg_text stays the OTA display text: policy resolution feeds tg_id/name lookups, and with no OTA target decoded
       the text is empty, never "0" (issue #773). */
    assert(view.tg_text[0] == '\0');
    /* A known target is no unnamed call (issue #1085): a client has the number to show. */
    assert(view.name[0] == '\0');
    /* Skip and Lock out act on the same policy-resolved talkgroup when no OTA target decoded (issue #1036 D5). */
    assert(view.skip_target == 654321U && view.skip_refusal == DSD_APP_CALL_ACTION_OK);
    assert(view.lockout_target == 654321U && view.lockout_refusal == DSD_APP_CALL_ACTION_OK);
    destroy_state(state);
}

static void
test_target_text_used_verbatim(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 0U, 0U, 10.0);

    dsd_call_snapshot snapshot;
    assert(dsd_call_state_get(state, 0U, &snapshot) == 1);
    assert(
        dsd_call_state_enrich_text(state, 0U, snapshot.protocol, snapshot.epoch, NULL, "DISPATCH-1", NULL, NULL, 10.05)
        == 1);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    /* Text identity alone -- no numeric target ever decoded -- is enough to
       keep the call from reading idle, and is used verbatim over the (zero)
       numeric fallback. */
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(view.tg_text, "DISPATCH-1") == 0);
    assert(strcmp(view.name, "DISPATCH-1") == 0);
    destroy_state(state);
}

static void
test_source_text_used_verbatim(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 0U, 0U, 10.0);

    dsd_call_snapshot snapshot;
    assert(dsd_call_state_get(state, 0U, &snapshot) == 1);
    assert(dsd_call_state_enrich_text(state, 0U, snapshot.protocol, snapshot.epoch, "N0CALL", NULL, NULL, NULL, 10.05)
           == 1);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(view.src_text, "N0CALL") == 0);
    destroy_state(state);
}

/* A roaming P25 radio named only by its home SUID (no working address) reads as `unit@system`, with no label and
   no source ID; a working address, once named, takes precedence. */
static void
test_roaming_home_identity_shown(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 4660U, 0U, 10.0);
    const dsd_call_source_home home = {.wacn = 0xABCDEU, .sysid = 0x2A7U, .unit = 1234567U, .valid = 1U};
    assert(dsd_call_state_note_source_home(state, 0U, DSD_SYNC_P25P2_POS, &home, NULL) == 1);
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.src_text, "1234567@2A7") == 0);
    assert(view.src_label[0] == '\0');
    assert(view.src_id == 0U);

    dsd_call_observation working = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 3002U, 4660U);
    working.kind = DSD_CALL_KIND_GROUP_VOICE;
    working.observed_m = 12.5;
    assert(dsd_call_state_observe(state, &working, DSD_CALL_BOUNDARY_CONTINUE) == 0);
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(strcmp(view.src_text, "3002") == 0);
    assert(view.src_id == 3002U);
    destroy_state(state);
}

static void
test_ended_call_holds_then_expires(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);
    assert(dsd_call_state_end_ex(state, 0U, 12.0, DSD_CALL_END_TERMINATOR) > 0);

    dsd_app_slot_call held;
    dsd_app_slot_call_view(state, 0U, 13.0, &held);
    assert(held.state == DSD_APP_CALL_LINE_ENDED);
    assert(held.started_m == 10.0);
    /* Elapsed freezes at the end, it does not keep counting. */
    assert(held.elapsed_ms >= 1900U && held.elapsed_ms <= 2100U);

    dsd_app_slot_call expired;
    dsd_app_slot_call_view(state, 0U, 12.0 + DSD_APP_CALL_LINE_ENDED_HOLD_S + 0.5, &expired);
    assert(expired.state == DSD_APP_CALL_LINE_IDLE);
    destroy_state(state);
}

static void
test_identityless_epoch_reads_idle(void) {
    dsd_state* state = make_state();
    /* A frame that synced far enough to be a frame and no further. */
    observe_group_call(state, 0U, 0U, 0U, 10.0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_IDLE);
    destroy_state(state);
}

/* Whether @p got is within a nanosecond of @p want: timestamps compared with an explicit tolerance; the exact
   inclusive and exclusive boundaries are checked through app_slot_call_expired() and the predicate. */
static int
near_s(double got, double want) {
    return got > want - 1e-9 && got < want + 1e-9;
}

/* A DMR call no identity names whose voice the vocoder decoded (an over-the-air-encrypted call, a missed header): the
   vocoder's identity-less epoch with media. */
static void
observe_anonymous_dmr(dsd_state* state, int protocol, uint8_t slot, double start_m, double media_m) {
    dsd_call_observation observation = dsd_call_observation_data(protocol, slot, 0U, 0U);
    observation.kind = DSD_CALL_KIND_VOICE;
    observation.observed_m = start_m;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    if (media_m > 0.0) {
        assert(dsd_call_state_update_media(state, slot, 1, media_m) == 1);
    }
}

/* Issue #1036: such a call is shown while its voice is fresh -- no party, no "0", the protocol for a headline -- and
   reads idle once its last voice frame is more than DSD_CALL_ANONYMOUS_VOICE_FRESH_S old, and with no ended hold
   whatever ended it. On both base-station slots and in direct mode. */
/* Issue #1085: a live call of which only the source is known has no target to name it: its protocol does, as in the
   history. A private one has no name here: every surface words it by its kind (issue #773). */
static void
test_source_only_call_is_named_by_its_protocol(void) {
    static const struct {
        int protocol;
        dsd_call_kind kind;
        const char* name;
    } cases[] = {
        {DSD_SYNC_NXDN_POS, DSD_CALL_KIND_GROUP_VOICE, "NXDN call"},
        {DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_VOICE, "DMR call"},
        {DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_PRIVATE_VOICE, ""},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation call;
        DSD_MEMSET(&call, 0, sizeof call);
        call.protocol = cases[i].protocol;
        call.kind = cases[i].kind;
        call.ota_source_id = 1234U;
        call.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE && view.identityless == 0U && view.tg_text[0] == '\0');
        assert(strcmp(view.name, cases[i].name) == 0);
        destroy_state(state);
    }
}

static void
test_anonymous_dmr_voice_shows_while_fresh(void) {
    const double tick = 1.0 / 512.0;

    static const struct {
        int protocol;
        uint8_t slot;
    } cases[] = {
        {DSD_SYNC_DMR_BS_VOICE_POS, 0U},
        {DSD_SYNC_DMR_BS_VOICE_POS, 1U},
        {DSD_SYNC_DMR_MS_VOICE, 0U},
    };

    static const dsd_call_end_reason ends[] = {DSD_CALL_END_SYNC_LOSS, DSD_CALL_END_UNVERIFIED_TERMINATOR,
                                               DSD_CALL_END_EXPLICIT, DSD_CALL_END_TERMINATOR};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        observe_anonymous_dmr(state, cases[i].protocol, cases[i].slot, 10.0, 10.5);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, cases[i].slot, 10.75, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        assert(view.tg_text[0] == '\0' && view.src_text[0] == '\0' && view.name[0] == '\0');
        assert(strcmp(view.protocol_label, "DMR") == 0);
        assert(view.kind == DSD_CALL_KIND_VOICE);
        assert(view.tg_id == 0U && view.src_id == 0U && view.hold_id == 0U);
        assert(view.identityless == 1U);
        assert(view.skip_target == 0U && view.skip_refusal == DSD_APP_CALL_ACTION_NO_TALKGROUP);
        assert(view.lockout_target == 0U && view.lockout_refusal == DSD_APP_CALL_ACTION_NO_TALKGROUP);
        assert(near_s(view.started_m, 10.0) && view.elapsed_ms == 750U);
        dsd_app_slot_call_view(state, cases[i].slot, 10.5 + DSD_CALL_ANONYMOUS_VOICE_FRESH_S, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        dsd_app_slot_call_view(state, cases[i].slot, 10.5 + DSD_CALL_ANONYMOUS_VOICE_FRESH_S + tick, &view);
        assert(view.state == DSD_APP_CALL_LINE_IDLE);
        assert(view.tg_text[0] == '\0' && view.protocol_label[0] == '\0' && view.identityless == 0U);
        /* Fresh again with the next voice frame. */
        assert(dsd_call_state_update_media(state, cases[i].slot, 1, 11.5) == 1);
        dsd_app_slot_call_view(state, cases[i].slot, 11.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        destroy_state(state);
    }
    for (size_t e = 0; e < sizeof ends / sizeof ends[0]; e++) {
        dsd_state* state = make_state();
        observe_anonymous_dmr(state, DSD_SYNC_DMR_BS_VOICE_POS, 0U, 10.0, 10.5);
        assert(dsd_call_state_end_ex(state, 0U, 10.5, ends[e]) > 0);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_IDLE);
        destroy_state(state);
    }
}

/* What stays idle as before: a DMR epoch the vocoder never decoded voice on, and another protocol's identity-less voice
   (NXDN, P25), fresh or not. */
static void
test_anonymous_voice_needs_dmr_media(void) {
    dsd_state* state = make_state();
    observe_anonymous_dmr(state, DSD_SYNC_DMR_BS_VOICE_POS, 0U, 10.0, 0.0);
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.1, &view);
    assert(view.state == DSD_APP_CALL_LINE_IDLE);
    destroy_state(state);
    static const int others[] = {DSD_SYNC_NXDN_POS, DSD_SYNC_P25P1_POS, DSD_SYNC_DPMR_FS1_POS};
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        state = make_state();
        observe_anonymous_dmr(state, others[i], 0U, 10.0, 10.0);
        dsd_app_slot_call_view(state, 0U, 10.1, &view);
        assert(view.state == DSD_APP_CALL_LINE_IDLE);
        destroy_state(state);
    }
}

/* identityless marks a shown line naming no party: the fresh DMR call above, and the X2-TDMA, ProVoice and TETRA
   calls shown on their own exemptions; a named call and an analog call (named by its channel or mode) read 0. */
/* A recording that names no one is shown while it is the call, once a frame of it has played, however long ago its last
   one was; before that it reads idle, as a YSF call that names no one does on air. A live ProVoice one is shown. */
static void
test_played_anonymous_call_shows_once_heard(void) {
    static const struct {
        int protocol;
        uint8_t replay;
        int state;
        const char* name;
    } cases[] = {
        {DSD_SYNC_YSF_POS, 0U, DSD_APP_CALL_LINE_IDLE, ""},
        {DSD_SYNC_YSF_POS, DSD_CALL_REPLAY_PLAYED, DSD_APP_CALL_LINE_IDLE, ""},
        {DSD_SYNC_YSF_POS, DSD_CALL_REPLAY_PLAYED | DSD_CALL_REPLAY_VOICE, DSD_APP_CALL_LINE_ACTIVE, "YSF call"},
        {DSD_SYNC_PROVOICE_POS, 0U, DSD_APP_CALL_LINE_ACTIVE, ""},
        {DSD_SYNC_PROVOICE_POS, DSD_CALL_REPLAY_PLAYED, DSD_APP_CALL_LINE_IDLE, ""},
        {DSD_SYNC_PROVOICE_POS, DSD_CALL_REPLAY_PLAYED | DSD_CALL_REPLAY_VOICE, DSD_APP_CALL_LINE_ACTIVE,
         "ProVoice call"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(cases[i].protocol, 0U, 0U, 0U);
        observation.kind = DSD_CALL_KIND_VOICE;
        observation.replay = cases[i].replay;
        observation.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 20.0, &view);
        assert(view.state == cases[i].state);
        assert(view.identityless == (view.state == DSD_APP_CALL_LINE_ACTIVE ? 1U : 0U));
        assert(strcmp(view.name, cases[i].name) == 0);
        destroy_state(state);
    }
}

/* A recording with a source and no target has the name its history row has, on air as after it; its target stays empty.
   A target the file names is its name, and a live call of which only the source is known is named the same way (issue
   #1085). */
static void
test_played_call_with_no_target_has_its_historys_name(void) {
    static const struct {
        int protocol;
        dsd_call_kind kind;
        uint8_t replay;
        uint32_t target;
        const char* name;
    } cases[] = {
        {DSD_SYNC_YSF_POS, DSD_CALL_KIND_VOICE, DSD_CALL_REPLAY_PLAYED | DSD_CALL_REPLAY_VOICE, 0U, "YSF call"},
        {DSD_SYNC_PROVOICE_POS, DSD_CALL_KIND_GROUP_VOICE, DSD_CALL_REPLAY_PLAYED, 0U, "ProVoice call"},
        {DSD_SYNC_PROVOICE_POS, DSD_CALL_KIND_PRIVATE_VOICE, DSD_CALL_REPLAY_PLAYED, 0U, "Private call"},
        {DSD_SYNC_PROVOICE_POS, DSD_CALL_KIND_GROUP_VOICE, DSD_CALL_REPLAY_PLAYED, 1234U, "1234"},
        {DSD_SYNC_PROVOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 0U, 0U, "ProVoice call"},
        {DSD_SYNC_YSF_POS, DSD_CALL_KIND_VOICE, 0U, 0U, "YSF call"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(cases[i].protocol, 0U, 0U, cases[i].target);
        observation.kind = cases[i].kind;
        observation.replay = cases[i].replay;
        observation.observed_m = 10.0;
        DSD_SNPRINTF(observation.source_text, sizeof(observation.source_text), "%s", "N0CALL");
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        for (int ended = 0; ended <= 1; ended++) {
            if (ended) {
                assert(dsd_call_state_end(state, 0U, 11.0) == 1);
            }
            dsd_app_slot_call view;
            dsd_app_slot_call_view(state, 0U, 11.0, &view);
            assert(view.state == (ended ? DSD_APP_CALL_LINE_ENDED : DSD_APP_CALL_LINE_ACTIVE));
            assert(strcmp(view.name, cases[i].name) == 0);
            assert(strcmp(view.src_text, "N0CALL") == 0 && view.identityless == 0U);
            assert(view.tg_id == cases[i].target && (view.tg_text[0] == '\0') == (cases[i].target == 0U));
            assert(view.tg_label[0] == '\0');
        }
        destroy_state(state);
    }
}

static void
test_identityless_marks_lines_naming_no_party(void) {
    static const struct {
        uint64_t target;
        int protocol;
        uint8_t identityless;
    } cases[] = {
        {0U, DSD_SYNC_X2TDMA_VOICE_POS, 1U}, {0U, DSD_SYNC_PROVOICE_POS, 1U},        {0U, DSD_SYNC_TETRA_NDB_POS, 1U},
        {0U, DSD_SYNC_ANALOG, 0U},           {4101U, DSD_SYNC_DMR_BS_VOICE_POS, 0U},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(cases[i].protocol, 0U, 0U, cases[i].target);
        observation.kind = cases[i].target != 0U ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_VOICE;
        observation.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        assert(view.identityless == cases[i].identityless);
        destroy_state(state);
    }
}

/* The deadlines the notification cache keeps (call_view_internal.h): none on a line that waits on nothing (no call, an
   idle line, an active named call), the fresh window's end for an anonymous DMR line, gone strictly after it, and the
   hold's end for an ended line, gone at it. */
static void
test_view_expiry_deadlines(void) {
    dsd_app_slot_call view;
    dsd_app_slot_call_expiry expiry = {.deadline_m = 99.0, .inclusive = 1U};
    dsd_state* state = make_state();
    app_slot_call_view_expiry(state, 0U, 10.0, &view, &expiry);
    assert(view.state == DSD_APP_CALL_LINE_NONE && near_s(expiry.deadline_m, 0.0)
           && !app_slot_call_expired(&expiry, 1e9));
    expiry.deadline_m = 99.0;
    app_slot_call_view_expiry(NULL, 0U, 10.0, &view, &expiry);
    assert(near_s(expiry.deadline_m, 0.0));

    observe_anonymous_dmr(state, DSD_SYNC_DMR_BS_VOICE_POS, 0U, 10.0, 10.5);
    app_slot_call_view_expiry(state, 0U, 10.5, &view, &expiry);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(near_s(expiry.deadline_m, 10.5 + DSD_CALL_ANONYMOUS_VOICE_FRESH_S) && expiry.inclusive == 0U);
    assert(!app_slot_call_expired(&expiry, expiry.deadline_m));
    assert(app_slot_call_expired(&expiry, expiry.deadline_m + 1.0 / 512.0));
    expiry.deadline_m = 99.0;
    app_slot_call_view_expiry(state, 0U, 20.0, &view, &expiry); /* stale: idle, nothing to wait on */
    assert(view.state == DSD_APP_CALL_LINE_IDLE && near_s(expiry.deadline_m, 0.0));

    observe_group_call(state, 1U, 4101U, 7001U, 10.0);
    app_slot_call_view_expiry(state, 1U, 10.5, &view, &expiry);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE && near_s(expiry.deadline_m, 0.0));
    assert(dsd_call_state_end_ex(state, 1U, 11.0, DSD_CALL_END_TERMINATOR) > 0);
    app_slot_call_view_expiry(state, 1U, 11.0, &view, &expiry);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    assert(near_s(expiry.deadline_m, 11.0 + DSD_APP_CALL_LINE_ENDED_HOLD_S) && expiry.inclusive == 1U);
    assert(!app_slot_call_expired(&expiry, expiry.deadline_m - 1.0 / 512.0));
    assert(app_slot_call_expired(&expiry, expiry.deadline_m));
    assert(!app_slot_call_expired(NULL, 1e9));
    destroy_state(state);
}

static void
test_route_text_leg0_confers_identity(void) {
    dsd_state* state = make_state();
    /* Same identity-less baseline as test_identityless_epoch_reads_idle(): no
       numeric ids, no source/target text. Without the enrichment below this
       reads idle. */
    observe_group_call(state, 0U, 0U, 0U, 10.0);

    dsd_call_snapshot snapshot;
    assert(dsd_call_state_get(state, 0U, &snapshot) == 1);
    /* D-STAR/NXDN/YSF can decode the first repeater leg before either callsign;
       that alone must count as a named transmission, matching
       dsd_call_state_snapshot_has_identity(). */
    assert(dsd_call_state_enrich_text(state, 0U, snapshot.protocol, snapshot.epoch, NULL, NULL, "RPT1 GATEWAY", NULL,
                                      10.05)
           == 1);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    destroy_state(state);
}

static void
test_route_text_leg1_confers_identity(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 0U, 0U, 10.0);

    dsd_call_snapshot snapshot;
    assert(dsd_call_state_get(state, 0U, &snapshot) == 1);
    /* Same as leg0, but only the second repeater leg decoded. Either leg alone
       must be enough -- call_has_no_identity() ANDs both being empty. */
    assert(dsd_call_state_enrich_text(state, 0U, snapshot.protocol, snapshot.epoch, NULL, NULL, NULL, "RPT2 GATEWAY",
                                      10.05)
           == 1);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    destroy_state(state);
}

static void
test_x2tdma_identityless_epoch_still_shows(void) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_X2TDMA_VOICE_POS, 0U, 0U, 0U);
    observation.kind = DSD_CALL_KIND_VOICE;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    /* X2-TDMA never parses voice into a talkgroup, so an identity-less epoch is
       the whole story the protocol has. Suppressing it would hide real traffic. */
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    destroy_state(state);
}

/* The other half of call_has_no_identity()'s protocol exception. Only the X2-TDMA arm was
   covered, so deleting DSD_SYNC_IS_PROVOICE() from that test left the whole suite green
   while every standalone ProVoice transmission read IDLE on the terminal, the Qt hero
   panel and the Android notification at once -- with audio playing and history rows being
   written the whole time. */
static void
test_provoice_identityless_epoch_still_shows(void) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_PROVOICE_POS, 0U, 0U, 0U);
    observation.kind = DSD_CALL_KIND_VOICE;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    destroy_state(state);
}

/* A numeric source and nothing else is identity enough. Every other case here gives the
   call a target as well, so the ota_source_id conjunct in call_has_no_identity() was
   unpinned: dropping it suppressed unit-to-unit traffic -- NXDN, dPMR and DMR private
   calls, where the source routinely decodes before any target does -- on all three
   surfaces, with nothing failing. */
static void
test_source_id_alone_confers_identity(void) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_NXDN_POS, 0U, 4242U, 0U);
    observation.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(view.src_text, "4242") == 0);
    destroy_state(state);
}

static void
test_encrypted_call_carries_alg_and_kid(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);

    dsd_call_crypto_update crypto;
    DSD_MEMSET(&crypto, 0, sizeof(crypto));
    crypto.classification = DSD_CALL_CRYPTO_ENCRYPTED;
    crypto.algid = 0x84U;
    crypto.kid = 0x0101U;
    crypto.observed_m = 10.1;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) > 0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 11.0, &view);
    assert(view.enc == 1U);
    assert(view.algid == 0x84U);
    assert(view.kid == 0x0101U);
    destroy_state(state);
}

/* call_reads_encrypted() treats ENCRYPTED, ENCRYPTED_PENDING and DECRYPTABLE as
   equally "encrypted over the air" -- the same three-way definition the event
   ring stamps on history rows. Exercised for all three so a regression that
   narrows the check to plain ENCRYPTED fails here. */
static void
test_crypto_classification_reads_encrypted(dsd_call_crypto_state classification) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);

    dsd_call_crypto_update crypto;
    DSD_MEMSET(&crypto, 0, sizeof(crypto));
    crypto.classification = classification;
    crypto.algid = 0xAAU;
    crypto.kid = 0x2222U;
    crypto.observed_m = 10.1;
    assert(dsd_call_state_update_crypto(state, 0U, DSD_SYNC_P25P2_POS, &crypto) > 0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 11.0, &view);
    assert(view.enc == 1U);
    assert(view.algid == 0xAAU);
    assert(view.kid == 0x2222U);
    destroy_state(state);
}

static void
test_staged_group_name_used_when_target_matches(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);
    stage_group_name(history, 0U, 51023U, "Metro Fire Dispatch");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(view.name, "Metro Fire Dispatch") == 0);
    /* The staged name replaces the display name; it does not touch tg_text. */
    assert(strcmp(view.tg_text, "51023") == 0);
    destroy_state(state);
}

static void
test_staged_group_name_ignored_for_other_talkgroup(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);
    /* Staged row describes a previous call on a different talkgroup and must
       not caption this one -- the guarantee staged_group_name()'s doc comment
       makes, and the most valuable case here: a broken target_id comparison
       would let a stale name bleed into the next call. */
    stage_group_name(history, 0U, 99999U, "Old Talkgroup");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "51023") == 0);
    destroy_state(state);
}

static void
test_staged_channel_label_names_a_call_with_no_name_of_its_own(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    /* Talkgroup 0 by unit 1: the shape encrypted traffic on a conventional scan
       list takes, and the one the hero used to caption "0". */
    observe_group_call(state, 0U, 0U, 1U, 10.0);
    stage_channel_label(history, 0U, "Fire Dispatch");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(view.channel, "Fire Dispatch") == 0);
    assert(strcmp(view.name, "Fire Dispatch") == 0);
    /* The channel names the call; it does not pose as its talkgroup, and no talkgroup decoded reads as none. */
    assert(view.tg_text[0] == '\0');
    destroy_state(state);
}

static void
test_staged_group_name_beats_channel_label(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);
    stage_group_name(history, 0U, 51023U, "Metro Fire Dispatch");
    stage_channel_label(history, 0U, "Fire Dispatch");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "Metro Fire Dispatch") == 0);
    /* The channel still rides alongside, for a surface that shows both. */
    assert(strcmp(view.channel, "Fire Dispatch") == 0);
    destroy_state(state);
}

static void
test_target_text_beats_channel_label(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 0U, 0U, 10.0);

    dsd_call_snapshot snapshot;
    assert(dsd_call_state_get(state, 0U, &snapshot) == 1);
    assert(
        dsd_call_state_enrich_text(state, 0U, snapshot.protocol, snapshot.epoch, NULL, "DISPATCH-1", NULL, NULL, 10.05)
        == 1);
    stage_channel_label(history, 0U, "Fire Dispatch");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "DISPATCH-1") == 0);
    assert(strcmp(view.channel, "Fire Dispatch") == 0);
    destroy_state(state);
}

static void
test_channel_label_names_an_unlisted_numeric_talkgroup(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);
    stage_channel_label(history, 0U, "Fire Dispatch");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    /* Same rule the call history applies: with no CSV name and no textual
       target, the channel is the name the operator recognises, and the
       talkgroup number stays in tg_text for the subline. */
    assert(strcmp(view.name, "Fire Dispatch") == 0);
    assert(strcmp(view.tg_text, "51023") == 0);
    destroy_state(state);
}

static void
test_channel_label_does_not_confer_identity(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    /* A frame that synced and no further: a label says where the tuner sat,
       not that anyone transmitted, so the epoch still reads idle. */
    observe_group_call(state, 0U, 0U, 0U, 10.0);
    stage_channel_label(history, 0U, "Fire Dispatch");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_IDLE);
    assert(view.channel[0] == '\0');
    assert(view.name[0] == '\0');
    destroy_state(state);
}

/* Issue #637: the service a receive-policy name gives the call names it on every frontend (the Qt hero and Android
   notification read this view), ahead of its channel, which the view keeps as where it was heard. */
static void
test_service_name_names_the_call_and_keeps_its_channel(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    assert(dsd_receive_names_parse("--nac-name 293=Hospital", &opts.receive.names, NULL, 0) == 0);
    state->p2_cc = 0x293;
    state->p2_cc_verified = 1U;
    state->p2_proven_nac = 0x293;
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);
    stage_group_name(history, 0U, 51023U, "Fire Ops");
    stage_channel_label(history, 0U, "Fire Dispatch");
    dsd_call_state_refresh_receive(&opts, state, 0U);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(view.name, "Hospital") == 0);
    assert(strcmp(view.service, "Hospital") == 0);
    assert(strcmp(view.channel, "Fire Dispatch") == 0);
    assert(strcmp(view.tg_text, "51023") == 0);
    destroy_state(state);
}

/* An analog call no name labels is named by the channel it was heard on, else by the mode it was heard in (issue #667):
   "NFM" or "AM" as the demodulator ran, "Analog" on audio input, where the mode is unknown. An AM call shows live as an
   NFM call does, and neither carries a protocol label: its channel or mode names it. */
static void
test_unnamed_analog_call_is_named_by_its_channel_else_its_mode(void) {
    static const struct {
        uint8_t mode;
        const char* name;
    } cases[] = {
        {DSD_ANALOG_MODE_NFM, "NFM"},
        {DSD_ANALOG_MODE_AM, "AM"},
        {DSD_ANALOG_MODE_UNKNOWN, "Analog"},
        {0xFFU, "Analog"}, /* a value no mode has */
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        Event_History_I* history = NULL;
        dsd_state* state = make_state_with_history(&history);
        dsd_call_observation observation = {.protocol = DSD_SYNC_ANALOG, .slot = 0, .kind = DSD_CALL_KIND_VOICE};
        observation.analog_mode = cases[i].mode;
        observation.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        if (strcmp(view.name, cases[i].name) != 0) {
            DSD_FPRINTF(stderr, "analog mode %u: name '%s', want '%s'\n", (unsigned)cases[i].mode, view.name,
                        cases[i].name);
            assert(0);
        }
        assert(view.service[0] == '\0' && view.protocol_label[0] == '\0' && view.tg_text[0] == '\0');
        /* A channel names the call whatever its mode. */
        stage_channel_label(history, 0U, "20R Local");
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(strcmp(view.name, "20R Local") == 0 && strcmp(view.channel, "20R Local") == 0);
        assert(view.protocol_label[0] == '\0');
        /* The ended call keeps its mode's name through the hold. */
        stage_channel_label(history, 0U, "");
        assert(dsd_call_state_end(state, 0U, 11.0) > 0);
        dsd_app_slot_call_view(state, 0U, 11.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ENDED && strcmp(view.name, cases[i].name) == 0);
        destroy_state(state);
    }
}

static void
test_staged_group_name_ignored_when_empty(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);
    /* target_id matches, but the row's t_name was never populated (no CSV
       import staged one). */
    history[0].Event_History_Items[0].target_id = 51023U;

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "51023") == 0);
    destroy_state(state);
}

static void
test_staged_group_name_respects_slot(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);
    /* Same talkgroup id staged on the *other* slot must not caption slot 0:
       a regression that dropped the slot index from staged_group_name()'s
       lookup would pass every other test in this file. */
    stage_group_name(history, 1U, 51023U, "Wrong Slot");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "51023") == 0);
    destroy_state(state);
}

/* The CSV group name is the only field here whose source is wider than the canonical
   call state's identity text: Event_History::t_name is a char[200], while target_text
   and source_text are char[DSD_CALL_IDENTITY_TEXT_SIZE]. Sizing name like the latter
   two truncated long aliases -- the Qt monitor's heroName -- at 63 characters, and no
   test noticed because every other staged-name case here uses a short name. */
static void
test_staged_group_name_longer_than_identity_text_survives(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);

    /* 199 characters: exactly what t_name can hold, and what a CSV import can stage. */
    char alias[200];
    DSD_MEMSET(alias, 'A', sizeof(alias) - 1U);
    alias[sizeof(alias) - 1U] = '\0';
    /* Distinct tail, so a truncation cannot pass by matching a prefix. */
    DSD_MEMCPY(alias + 190, "TAILEND", 7U);
    stage_group_name(history, 0U, 51023U, alias);
    assert(strlen(history[0].Event_History_Items[0].t_name) == 199U);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strlen(view.name) == 199U);
    assert(strcmp(view.name, alias) == 0);
    destroy_state(state);
}

static void
test_call_line_state_boundaries(void) {
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof(call));

    /* A non-positive lookup means no epoch on the slot at all. */
    assert(dsd_app_call_line_state(0, &call, 10.0, 3.0) == DSD_APP_CALL_LINE_NONE);

    call.phase = DSD_CALL_PHASE_ACTIVE;
    assert(dsd_app_call_line_state(1, &call, 10.0, 3.0) == DSD_APP_CALL_LINE_ACTIVE);

    call.phase = DSD_CALL_PHASE_IDLE;
    assert(dsd_app_call_line_state(1, &call, 10.0, 3.0) == DSD_APP_CALL_LINE_IDLE);

    call.phase = DSD_CALL_PHASE_ENDED;
    call.ended_m = 10.0;
    assert(dsd_app_call_line_state(1, &call, 12.0, 3.0) == DSD_APP_CALL_LINE_ENDED);
    /* Exactly at hold_s the comparison is strict less-than, not less-or-equal,
       so equality already reads idle rather than getting one extra tick of
       grace. */
    assert(dsd_app_call_line_state(1, &call, 13.0, 3.0) == DSD_APP_CALL_LINE_IDLE);
    assert(dsd_app_call_line_state(1, &call, 14.0, 3.0) == DSD_APP_CALL_LINE_IDLE);
    /* An end stamped a hair ahead of the poll counts as fresh, not as an expiry. */
    assert(dsd_app_call_line_state(1, &call, 9.9, 3.0) == DSD_APP_CALL_LINE_ENDED);
}

static void
test_null_arguments_are_safe(void) {
    dsd_app_slot_call view;
    dsd_app_slot_call_view(NULL, 0U, 10.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_NONE);
    dsd_app_slot_call_view(NULL, 0U, 10.0, NULL);
}

static void
test_seconds_truncation_matches_qt_adapter(void) {
    /* Qt renders whole seconds as (int)(elapsed_ms / 1000). Pin the boundaries so the
       adapter's integer division cannot drift from the old (int)elapsed_seconds. */
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 51023U, 1234567U, 10.0);

    dsd_app_slot_call just_under;
    dsd_app_slot_call_view(state, 0U, 12.999, &just_under);
    assert(just_under.elapsed_ms / 1000U == 2U);

    dsd_app_slot_call just_over;
    dsd_app_slot_call_view(state, 0U, 13.001, &just_over);
    assert(just_over.elapsed_ms / 1000U == 3U);
    destroy_state(state);
}

static void
test_vc_freq_prefers_canonical_active_p25_call(void) {
    dsd_state* state = make_state();
    state->trunk_vc_freq[0] = 852012500L;

    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0U, 1234567U, 51023U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.frequency_hz = 851012500;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    /* Step 1 of the chain wins over the trunk_vc_freq fallback. */
    assert(dsd_app_vc_freq(state) == 851012500L);
    destroy_state(state);
}

static void
test_vc_freq_falls_back_through_the_chain(void) {
    dsd_state* state = make_state();
    assert(dsd_app_vc_freq(state) == 0L);

    state->p25_vc_freq[0] = 853012500L;
    assert(dsd_app_vc_freq(state) == 853012500L);

    /* trunk_vc_freq outranks p25_vc_freq. */
    state->trunk_vc_freq[0] = 852012500L;
    assert(dsd_app_vc_freq(state) == 852012500L);
    destroy_state(state);
}

/* A group grant's activity row on @p channel; a DMR one names a Tier III LPCN, as a Tier III grant's does. */
static void
publish_activity(dsd_state* state, int protocol, uint16_t channel, const char* notice) {
    dsd_call_observation observation = dsd_call_observation_data(protocol, 0U, 2002U, 1234U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.channel = channel;
    observation.channel_kind =
        DSD_SYNC_IS_DMR(protocol) && channel != 0U ? (uint8_t)DSD_CALL_CHANNEL_LPCN : (uint8_t)DSD_CALL_CHANNEL_NONE;
    observation.frequency_hz = 0;
    assert(dsd_recent_activity_publish(state, 0U, &observation, notice, 0U) > 0);
}

/* Discussion #900 B11: a Tier III notice names its channel in decimal, so its text read back as hex would name another
   channel ("12" as 0x12 is channel 18). The lookup takes the observation's channel, and with no frequency for it
   there is none: never another channel's. */
static void
test_vc_freq_tier3_uses_the_observed_channel(void) {
    dsd_state* state = make_state();
    state->trunk_chan_map[18] = 451225000L;
    publish_activity(state, DSD_SYNC_DMR_BS_DATA_POS, 12U, "Active Group Ch: 12 (TDMA S1) TG: 1234; ");
    assert(dsd_app_vc_freq(state) == 0L);

    state->trunk_chan_map[12] = 451150000L;
    assert(dsd_app_vc_freq(state) == 451150000L);

    /* An unresolved channel (0) names no frequency either. */
    publish_activity(state, DSD_SYNC_DMR_BS_DATA_POS, 0U, "Active Group Ch: 0 (TDMA S1) TG: 1234; ");
    state->trunk_chan_map[0] = 451000000L;
    assert(dsd_app_vc_freq(state) == 0L);
    destroy_state(state);
}

/* On a snapshot, a Tier III observation's channel reads the frequency DMR uses (the view's
   channel_hz: the user's entry over the shared row), so a hidden channel whose shared row another protocol filled names
   none. On a carrier naming another system (a Connect Plus LCN) the shared row decides, and so it does with no
   record. */
static void
test_vc_freq_tier3_reads_the_view_channel(void) {
    dsd_state* state = make_state();
    static dsd_ui_dmr_t3_view view;
    DSD_MEMSET(&view, 0, sizeof view);
    view.present = 1U;
    state->state_ext[DSD_STATE_EXT_APP_DMR_T3_VIEW] = &view;
    state->trunk_chan_map[12] = 451150000L; /* another protocol's row under the user's hidden channel */
    publish_activity(state, DSD_SYNC_DMR_BS_DATA_POS, 12U, "Active Group Ch: 12 (TDMA S1) TG: 1234; ");
    assert(dsd_app_vc_freq(state) == 0L);
    view.channel_hz[12] = 451137500L; /* set by the user */
    assert(dsd_app_vc_freq(state) == 451137500L);
    view.other_system_here = 1U;
    assert(dsd_app_vc_freq(state) == 451150000L);
    view.other_system_here = 0U;
    view.present = 0U;
    assert(dsd_app_vc_freq(state) == 451150000L);
    state->state_ext[DSD_STATE_EXT_APP_DMR_T3_VIEW] = NULL;
    destroy_state(state);
}

/* P25 notices keep their hex iden-channel text, and the text lookup stays. */
static void
test_vc_freq_p25_notice_reads_hex(void) {
    dsd_state* state = make_state();
    state->trunk_chan_map[0x100A] = 851012500L;
    publish_activity(state, DSD_SYNC_P25P1_POS, 0U, "Active Data Ch: 100A TGT: 21001; ");
    assert(dsd_app_vc_freq(state) == 851012500L);
    destroy_state(state);
}

static void
test_cc_freq_prefers_trunk_over_p25(void) {
    dsd_state* state = make_state();
    assert(dsd_app_cc_freq(state) == 0L);

    state->p25_cc_freq = 851512500L;
    assert(dsd_app_cc_freq(state) == 851512500L);

    state->trunk_cc_freq = 851612500L;
    assert(dsd_app_cc_freq(state) == 851612500L);
    destroy_state(state);
}

static void
test_freq_helpers_are_null_safe(void) {
    assert(dsd_app_vc_freq(NULL) == 0L);
    assert(dsd_app_cc_freq(NULL) == 0L);
}

/* The headline rule the Qt hero panel and the Android notification share. Both once
   answered this for themselves and disagreed: on a TDMA system with both slots up the
   panel headlined slot 1 while the notification headlined whichever call started later,
   so the same record named different units on the two surfaces. */
static void
test_lead_slot_prefers_earliest_active_then_lowest_ended(void) {
    const double first_earlier[2] = {1.0, 5.0};
    const double second_earlier[2] = {5.0, 1.0};
    const double equal[2] = {1.0, 1.0};
    const int none[2] = {DSD_APP_CALL_LINE_NONE, DSD_APP_CALL_LINE_IDLE};
    assert(dsd_app_lead_slot(none, second_earlier, NULL, 2U) == -1);

    const int second_only[2] = {DSD_APP_CALL_LINE_IDLE, DSD_APP_CALL_LINE_ACTIVE};
    assert(dsd_app_lead_slot(second_only, first_earlier, NULL, 2U) == 1);

    /* An open epoch outranks a merely-ended one even on the higher slot: the ended hold
       keeps slot 0 renderable for seconds after its call finished, and headlining it
       would bury the transmission actually on the air. */
    const int ended_over_active[2] = {DSD_APP_CALL_LINE_ENDED, DSD_APP_CALL_LINE_ACTIVE};
    assert(dsd_app_lead_slot(ended_over_active, first_earlier, NULL, 2U) == 1);

    /* The earliest active epoch keeps the headline; exact ties and missing starts
       retain the lowest-index fallback. Ended calls still use only slot order. */
    const int both_active[2] = {DSD_APP_CALL_LINE_ACTIVE, DSD_APP_CALL_LINE_ACTIVE};
    assert(dsd_app_lead_slot(both_active, second_earlier, NULL, 2U) == 1);
    assert(dsd_app_lead_slot(both_active, first_earlier, NULL, 2U) == 0);
    assert(dsd_app_lead_slot(both_active, equal, NULL, 2U) == 0);
    assert(dsd_app_lead_slot(both_active, NULL, NULL, 2U) == 0);
    const int both_ended[2] = {DSD_APP_CALL_LINE_ENDED, DSD_APP_CALL_LINE_ENDED};
    assert(dsd_app_lead_slot(both_ended, second_earlier, NULL, 2U) == 0);

    assert(dsd_app_lead_slot(NULL, second_earlier, NULL, 2U) == -1);
    assert(dsd_app_lead_slot(both_active, second_earlier, NULL, 0U) == -1);
}

/* Skip and Lock out offer themselves exactly where their handlers act (dsd_app_call_skip_target(),
   dsd_app_call_lockout_target()): the active call's talkgroup, within 32 bits; nothing, with the reason, for an ended
   call, an EDACS or ProVoice call, a call with no talkgroup number, and (Lock out) a private call. The view carries
   both, so a frontend disables the button and says why. */
typedef struct {
    const char* tag;
    int protocol;
    dsd_call_kind kind;
    uint64_t target;
    uint64_t source;
    int ended;
    uint32_t skip_target;
    int skip_refusal;
    uint32_t lockout_target;
    int lockout_refusal;
} action_target_case;

static void
check_action_target_case(const action_target_case* c) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(c->protocol, 0U, c->source, c->target);
    observation.kind = c->kind;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    if (c->ended) {
        assert(dsd_call_state_end_ex(state, 0U, 10.2, DSD_CALL_END_TERMINATOR) > 0);
    }
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    int why = -1;
    if (dsd_app_call_skip_target(&call, &why) != c->skip_target || why != c->skip_refusal) {
        DSD_FPRINTF(stderr, "%s: skip %d\n", c->tag, why);
        assert(0);
    }
    why = -1;
    if (dsd_app_call_lockout_target(&call, &why) != c->lockout_target || why != c->lockout_refusal) {
        DSD_FPRINTF(stderr, "%s: lockout %d\n", c->tag, why);
        assert(0);
    }
    assert(dsd_app_call_skip_target(&call, NULL) == c->skip_target);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == (c->ended ? DSD_APP_CALL_LINE_ENDED : DSD_APP_CALL_LINE_ACTIVE));
    assert(view.skip_target == c->skip_target && view.skip_refusal == c->skip_refusal);
    assert(view.lockout_target == c->lockout_target && view.lockout_refusal == c->lockout_refusal);
    destroy_state(state);
}

/* D-STAR and YSF address a call by callsign text alone: no number for Skip or Lock out to act on, and the callsign
   reason, not the no-talkgroup one. */
/* Issue #1093: a call that plays from a file offers no Hold, Skip or Lock out, and says why while it is open. */
static void
test_file_call_offers_no_actions(void) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_DMR_BS_VOICE_POS, 0U, 66U, 55U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.hold_id == 55U && view.skip_target == 55U && view.lockout_target == 55U);
    dsd_app_slot_call_from_file(&view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE && view.tg_id == 55U);
    assert(view.hold_id == 0U && view.skip_target == 0U && view.lockout_target == 0U);
    assert(view.skip_refusal == DSD_APP_CALL_ACTION_FILE && view.lockout_refusal == DSD_APP_CALL_ACTION_FILE);
    /* An ended call keeps its own reason, and a line with no call has none. */
    assert(dsd_call_state_end(state, 0U, 11.0) > 0);
    dsd_app_slot_call_view(state, 0U, 11.5, &view);
    dsd_app_slot_call_from_file(&view);
    assert(view.skip_refusal == DSD_APP_CALL_ACTION_ENDED && view.lockout_refusal == DSD_APP_CALL_ACTION_ENDED);
    dsd_app_slot_call_from_file(NULL);
    destroy_state(state);
}

static void
test_callsign_text_calls_refuse_skip_and_lockout(void) {
    static const int protocols[] = {DSD_SYNC_DSTAR_VOICE_POS, DSD_SYNC_YSF_POS};
    for (size_t i = 0; i < sizeof protocols / sizeof protocols[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(protocols[i], 0U, 0U, 0U);
        observation.kind = DSD_CALL_KIND_GROUP_VOICE;
        DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "%s", "CQCQCQ");
        DSD_SNPRINTF(observation.source_text, sizeof(observation.source_text), "%s", "KC1ABC");
        observation.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_call_snapshot call;
        assert(dsd_call_state_get(state, 0U, &call) == 1);
        int why = -1;
        assert(dsd_app_call_skip_target(&call, &why) == 0U && why == DSD_APP_CALL_ACTION_CALLSIGN);
        why = -1;
        assert(dsd_app_call_lockout_target(&call, &why) == 0U && why == DSD_APP_CALL_ACTION_CALLSIGN);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        assert(view.skip_target == 0U && view.skip_refusal == DSD_APP_CALL_ACTION_CALLSIGN);
        assert(view.lockout_target == 0U && view.lockout_refusal == DSD_APP_CALL_ACTION_CALLSIGN);
        destroy_state(state);
    }
}

static void
test_action_targets_name_what_skip_and_lockout_act_on(void) {
    enum {
        OK = DSD_APP_CALL_ACTION_OK,
        ENDED = DSD_APP_CALL_ACTION_ENDED,
        PROTOCOL = DSD_APP_CALL_ACTION_PROTOCOL,
        NO_TG = DSD_APP_CALL_ACTION_NO_TALKGROUP,
        PRIVATE = DSD_APP_CALL_ACTION_PRIVATE,
        CALLSIGN = DSD_APP_CALL_ACTION_CALLSIGN,
    };

    static const action_target_case cases[] = {
        {"group", DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 4001U, 77U, 0, 4001U, OK, 4001U, OK},
        {"private", DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_PRIVATE_VOICE, 4002U, 77U, 0, 4002U, OK, 0U, PRIVATE},
        {"ended", DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 4003U, 77U, 1, 0U, ENDED, 0U, ENDED},
        {"edacs", DSD_SYNC_EDACS_POS, DSD_CALL_KIND_GROUP_VOICE, 654U, 77U, 0, 0U, PROTOCOL, 0U, PROTOCOL},
        {"provoice", DSD_SYNC_PROVOICE_POS, DSD_CALL_KIND_VOICE, 0U, 0U, 0, 0U, PROTOCOL, 0U, PROTOCOL},
        {"no talkgroup", DSD_SYNC_X2TDMA_VOICE_POS, DSD_CALL_KIND_VOICE, 0U, 0U, 0, 0U, NO_TG, 0U, NO_TG},
        {"over 32 bits", DSD_SYNC_P25P1_POS, DSD_CALL_KIND_GROUP_VOICE, UINT64_C(0x100000000), 77U, 0, 0U, NO_TG, 0U,
         NO_TG},
        /* A short callsign's encoded address is a small number, which is also a talkgroup's. */
        {"m17 short", DSD_SYNC_M17_LSF_POS, DSD_CALL_KIND_GROUP_VOICE, 100U, 77U, 0, 0U, CALLSIGN, 0U, CALLSIGN},
        {"m17 wide", DSD_SYNC_M17_LSF_POS, DSD_CALL_KIND_GROUP_VOICE, UINT64_C(0x2A5B6C7D8E9F), UINT64_C(0x123456789AB),
         0, 0U, CALLSIGN, 0U, CALLSIGN},
        {"m17 private", DSD_SYNC_M17_LSF_POS, DSD_CALL_KIND_PRIVATE_VOICE, 100U, 77U, 0, 0U, CALLSIGN, 0U, CALLSIGN},
        {"source over 32 bits", DSD_SYNC_P25P1_POS, DSD_CALL_KIND_GROUP_VOICE, 4004U, UINT64_C(0x100000000), 0, 0U,
         NO_TG, 4004U, OK},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        check_action_target_case(&cases[i]);
    }
    int why = -1;
    assert(dsd_app_call_skip_target(NULL, &why) == 0U && why == DSD_APP_CALL_ACTION_ENDED);
    why = -1;
    assert(dsd_app_call_lockout_target(NULL, &why) == 0U && why == DSD_APP_CALL_ACTION_ENDED);

    /* A line with no call carries no targets and no reason. */
    dsd_state* state = make_state();
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.0, &view);
    assert(view.skip_target == 0U && view.skip_refusal == OK && view.lockout_target == 0U
           && view.lockout_refusal == OK);
    destroy_state(state);
}

/* A named active call outranks one no party named, whatever their starts; among calls no party named, the earlier start
   leads; exact ties go to the lower slot. The views carry the flag the rank reads. */
/* The live line, the quality predicate and the notification cache decide a boundary by one comparison against one
   deadline sum, so they agree at every sample, including where an age computed by subtraction rounds past the window
   (a deadline across a power of two: media at 1023.996 s read at 1024.496 s, an end at 1021.004 s read at 1024.004 s). */
static void
test_live_and_cached_boundaries_agree(void) {
    static const double reads[] = {1024.496 - 1e-6, 1024.496, 1024.496 + 1e-6};
    dsd_state* state = make_state();
    observe_anonymous_dmr(state, DSD_SYNC_DMR_BS_VOICE_POS, 0U, 1023.5, 1023.996);
    dsd_app_slot_call view;
    dsd_app_slot_call_expiry expiry;
    app_slot_call_view_expiry(state, 0U, 1024.0, &view, &expiry);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    for (size_t i = 0; i < sizeof reads / sizeof reads[0]; i++) {
        dsd_app_slot_call_view(state, 0U, reads[i], &view);
        const int live = view.state == DSD_APP_CALL_LINE_ACTIVE;
        assert(live == !app_slot_call_expired(&expiry, reads[i]));
        assert(live == (dsd_call_snapshot_anonymous_voice(&call, reads[i]) == 1));
    }
    destroy_state(state);

    static const double ended_reads[] = {1024.004 - 1e-6, 1024.004, 1024.004 + 1e-6};
    state = make_state();
    observe_group_call(state, 0U, 4101U, 7001U, 1020.0);
    assert(dsd_call_state_end_ex(state, 0U, 1021.004, DSD_CALL_END_TERMINATOR) > 0);
    app_slot_call_view_expiry(state, 0U, 1021.5, &view, &expiry);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    for (size_t i = 0; i < sizeof ended_reads / sizeof ended_reads[0]; i++) {
        dsd_app_slot_call_view(state, 0U, ended_reads[i], &view);
        assert((view.state == DSD_APP_CALL_LINE_ENDED) == !app_slot_call_expired(&expiry, ended_reads[i]));
    }
    destroy_state(state);
}

static void
test_lead_slot_ranks_named_calls_before_identityless(void) {
    const int both_active[2] = {DSD_APP_CALL_LINE_ACTIVE, DSD_APP_CALL_LINE_ACTIVE};
    const double first_earlier[2] = {1.0, 5.0};
    const double second_earlier[2] = {5.0, 1.0};
    const double equal[2] = {1.0, 1.0};
    const uint8_t first_anonymous[2] = {1U, 0U};
    const uint8_t both_anonymous[2] = {1U, 1U};
    assert(dsd_app_lead_slot(both_active, first_earlier, first_anonymous, 2U) == 1);
    assert(dsd_app_lead_slot(both_active, second_earlier, both_anonymous, 2U) == 1);
    assert(dsd_app_lead_slot(both_active, first_earlier, both_anonymous, 2U) == 0);
    assert(dsd_app_lead_slot(both_active, equal, both_anonymous, 2U) == 0);
    const int first_only[2] = {DSD_APP_CALL_LINE_ACTIVE, DSD_APP_CALL_LINE_IDLE};
    assert(dsd_app_lead_slot(first_only, first_earlier, first_anonymous, 2U) == 0);
    /* An identity-less active call still outranks an ended named one. */
    const int active_over_ended[2] = {DSD_APP_CALL_LINE_ACTIVE, DSD_APP_CALL_LINE_ENDED};
    assert(dsd_app_lead_slot(active_over_ended, first_earlier, first_anonymous, 2U) == 0);

    dsd_state* state = make_state();
    observe_anonymous_dmr(state, DSD_SYNC_DMR_BS_VOICE_POS, 0U, 1.0, 5.25);
    observe_group_call(state, 1U, 4102U, 7001U, 5.0);
    int line_states[2];
    double started[2];
    uint8_t identityless[2];
    for (uint8_t slot = 0; slot < 2U; slot++) {
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, slot, 5.5, &view);
        line_states[slot] = view.state;
        started[slot] = view.started_m;
        identityless[slot] = view.identityless;
    }
    assert(line_states[0] == DSD_APP_CALL_LINE_ACTIVE && line_states[1] == DSD_APP_CALL_LINE_ACTIVE);
    assert(dsd_app_lead_slot(line_states, started, identityless, 2U) == 1);
    destroy_state(state);
}

static void
test_lead_slot_submillisecond_starts_stay_ordered_across_samples(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 1U, 1202U, 4242U, 100.0000);
    observe_group_call(state, 0U, 1201U, 4241U, 100.0004);
    const double samples[3] = {100.0016, 100.0022, 100.0026};
    const uint32_t elapsed[3][2] = {{1U, 1U}, {1U, 2U}, {2U, 2U}};
    for (int sample = 0; sample < 3; sample++) {
        int line_states[DSD_CALL_STATE_SLOT_COUNT];
        double started[DSD_CALL_STATE_SLOT_COUNT];
        for (int slot = 0; slot < DSD_CALL_STATE_SLOT_COUNT; slot++) {
            dsd_app_slot_call view;
            dsd_app_slot_call_view(state, (uint8_t)slot, samples[sample], &view);
            assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
            assert(view.elapsed_ms == elapsed[sample][slot]);
            line_states[slot] = view.state;
            started[slot] = view.started_m;
        }
        /* Rounded elapsed values tie, separate, then tie again; the exact starts
           preserve the same headline at every sampling instant. */
        assert(started[0] == 100.0004);
        assert(started[1] == 100.0000);
        assert(dsd_app_lead_slot(line_states, started, NULL, DSD_CALL_STATE_SLOT_COUNT) == 1);
    }
    destroy_state(state);
}

static void
test_lead_slot_late_identity_uses_original_start(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 0U, 0U, 1.0);
    observe_group_call(state, 1U, 1202U, 4242U, 5.0);

    dsd_app_slot_call first;
    dsd_app_slot_call second;
    dsd_app_slot_call_view(state, 0U, 6.0, &first);
    dsd_app_slot_call_view(state, 1U, 6.0, &second);
    assert(first.state == DSD_APP_CALL_LINE_IDLE);
    assert(second.state == DSD_APP_CALL_LINE_ACTIVE);
    int line_states[2] = {first.state, second.state};
    double started[2] = {first.started_m, second.started_m};
    assert(dsd_app_lead_slot(line_states, started, NULL, 2U) == 1);

    dsd_call_snapshot call;
    assert(dsd_call_state_get(state, 0U, &call) == 1);
    assert(dsd_call_state_enrich_text(state, 0U, call.protocol, call.epoch, NULL, "Earlier call", NULL, NULL, 6.0)
           == 1);
    dsd_app_slot_call_view(state, 0U, 6.5, &first);
    dsd_app_slot_call_view(state, 1U, 6.5, &second);
    assert(first.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(first.tg_text, "Earlier call") == 0);
    assert(first.started_m == 1.0);
    assert(second.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(second.started_m == 5.0);
    line_states[0] = first.state;
    line_states[1] = second.state;
    started[0] = first.started_m;
    started[1] = second.started_m;
    assert(dsd_app_lead_slot(line_states, started, NULL, 2U) == 0);
    destroy_state(state);
}

static void
test_source_labels_keep_identity(void) {
    Event_History_I* history;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 1201U, 1201U, 100.0);
    Event_History* item = &history[0].Event_History_Items[0];
    item->source_id = 1201U;
    stage_group_name(history, 0U, 1201U, "Talkgroup 1201");
    DSD_SNPRINTF(item->s_name, sizeof(item->s_name), "%s", "Radio 1201");
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 101.0, &view);
    assert(strcmp(view.name, "Talkgroup 1201") == 0);
    assert(strcmp(view.src_text, "Radio 1201 (1201)") == 0);
    /* No truncated aliases, including a staged label wider than an OTA callsign. */
    DSD_MEMSET(item->s_name, 'A', sizeof(item->s_name) - 1U);
    dsd_app_slot_call_view(state, 0U, 101.0, &view);
    assert(strlen(view.src_text) == strlen(item->s_name) + strlen(" (1201)"));
    item->source_id = 1202U;
    dsd_app_slot_call_view(state, 0U, 101.0, &view);
    assert(strcmp(view.src_text, "1201") == 0);
    destroy_state(state);
}

/* Stand in for the event layer's commit: cache @p label for @p target_id on the slot's call (issue #773 B11). */
static void
cache_target_label(dsd_state* state, uint8_t slot, uint64_t target_id, const char* label) {
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    assert(ext != NULL);
    dsd_call_snapshot* call = &ext->calls.slots[slot];
    DSD_SNPRINTF(call->target_label, sizeof(call->target_label), "%s", label);
    call->target_label_id = target_id;
}

/* B11: once the row commits the staged row no longer names the call, so the ended hold names the group from the label
 * the event layer cached on the epoch -- only for the target it was cached for, and never over a textual target. */
static void
test_ended_hold_keeps_target_name(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 950U, 42U, 10.0);
    stage_group_name(history, 0U, 950U, "Fireground");
    assert(dsd_call_state_end_ex(state, 0U, 12.0, DSD_CALL_END_TERMINATOR) > 0);
    /* The row commits: index 0 is cleared, the label stays on the epoch. */
    DSD_MEMSET(&history[0].Event_History_Items[0], 0, sizeof(history[0].Event_History_Items[0]));
    cache_target_label(state, 0U, 950U, "Fireground");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 12.0 + DSD_APP_CALL_LINE_ENDED_HOLD_S - 0.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    assert(strcmp(view.name, "Fireground") == 0);
    assert(strcmp(view.tg_text, "950") == 0);

    /* A label cached for another target never names this call. */
    cache_target_label(state, 0U, 951U, "Elsewhere");
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(strcmp(view.name, "950") == 0);

    /* A newer staged row for this target still wins over the cache. */
    cache_target_label(state, 0U, 950U, "Fireground");
    stage_group_name(history, 0U, 950U, "Renamed");
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(strcmp(view.name, "Renamed") == 0);
    destroy_state(state);

    /* A textual target keeps its text over a numeric label. */
    state = make_state_with_history(&history);
    observe_group_call(state, 0U, 0U, 0U, 10.0);
    dsd_call_snapshot snapshot;
    assert(dsd_call_state_get(state, 0U, &snapshot) == 1);
    assert(
        dsd_call_state_enrich_text(state, 0U, snapshot.protocol, snapshot.epoch, "N0CALL", "KD9ABC", NULL, NULL, 10.05)
        == 1);
    assert(dsd_call_state_end_ex(state, 0U, 12.0, DSD_CALL_END_TERMINATOR) > 0);
    cache_target_label(state, 0U, 0U, "Numeric");
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    assert(strcmp(view.name, "KD9ABC") == 0);
    assert(view.tg_label[0] == '\0');
    destroy_state(state);

    /* A numeric target shown as text (an NXDN Type-D group, 11-bit ID 5 under prefix 3, "03-0005", issue #903) keeps
       the label cached for its ID: the text shows the prefix, the ID still names the group. */
    state = make_state_with_history(&history);
    dsd_call_observation type_d = dsd_call_observation_data(DSD_SYNC_NXDN_POS, 0U, 100U, 5U);
    type_d.kind = DSD_CALL_KIND_GROUP_VOICE;
    type_d.policy_target_id = 5U;
    type_d.observed_m = 10.0;
    DSD_SNPRINTF(type_d.target_text, sizeof(type_d.target_text), "%s", "03-0005");
    DSD_SNPRINTF(type_d.source_text, sizeof(type_d.source_text), "%s", "03-0100");
    assert(dsd_call_state_observe(state, &type_d, DSD_CALL_BOUNDARY_BEGIN) > 0);
    stage_group_name(history, 0U, 5U, "Fireground");
    assert(dsd_call_state_end_ex(state, 0U, 12.0, DSD_CALL_END_TERMINATOR) > 0);
    DSD_MEMSET(&history[0].Event_History_Items[0], 0, sizeof(history[0].Event_History_Items[0]));
    cache_target_label(state, 0U, 5U, "Fireground");
    dsd_app_slot_call_view(state, 0U, 12.0 + DSD_APP_CALL_LINE_ENDED_HOLD_S - 0.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    assert(strcmp(view.tg_text, "03-0005") == 0);
    assert(strcmp(view.tg_label, "Fireground") == 0);
    assert(strcmp(view.name, "Fireground") == 0);
    /* Still only for the ID it was cached for. */
    cache_target_label(state, 0U, 6U, "Elsewhere");
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(view.tg_label[0] == '\0');
    assert(strcmp(view.name, "03-0005") == 0);
    destroy_state(state);
}

/* Issue #903: an NXDN Type-D group's "pp-iiii" text only spells its numeric target, so it ranks as a bare number does
 * (dsd_call_target_text_is_name()): its list name, else the channel it was heard on, else the text; the text stays its
 * tg_text. A text target (no numeric target) and an M17 callsign keep naming their calls over the channel. */
static void
observe_text_call(dsd_state* state, int protocol, uint64_t target, const char* text) {
    dsd_call_observation observation = dsd_call_observation_data(protocol, 0U, 100U, target);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.policy_target_id = DSD_SYNC_IS_M17(protocol) ? 0U : target;
    observation.observed_m = 10.0;
    DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "%s", text);
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
}

static void
test_type_d_text_yields_to_names(void) {
    Event_History_I* history = NULL;
    dsd_app_slot_call view;

    /* No list name, a named channel: the channel names it. */
    dsd_state* state = make_state_with_history(&history);
    observe_text_call(state, DSD_SYNC_NXDN_POS, 5U, "03-0005");
    stage_channel_label(history, 0U, "Fire Dispatch");
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "Fire Dispatch") == 0);
    assert(strcmp(view.tg_text, "03-0005") == 0);
    /* With a list name for ID 5: the list name. */
    stage_group_name(history, 0U, 5U, "Metro Fire");
    stage_channel_label(history, 0U, "Fire Dispatch");
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "Metro Fire") == 0);
    destroy_state(state);

    /* Neither: the text. */
    state = make_state_with_history(&history);
    observe_text_call(state, DSD_SYNC_NXDN_POS, 5U, "03-0005");
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "03-0005") == 0);
    destroy_state(state);

    /* A text-only target and an M17 callsign (a numeric address beside it) still name the call over the channel. */
    state = make_state_with_history(&history);
    observe_text_call(state, DSD_SYNC_DSTAR_HD_POS, 0U, "CQCQCQ");
    stage_channel_label(history, 0U, "Fire Dispatch");
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "CQCQCQ") == 0);
    destroy_state(state);
    state = make_state_with_history(&history);
    observe_text_call(state, DSD_SYNC_M17_STR_POS, 123456U, "N0CALL");
    stage_channel_label(history, 0U, "Fire Dispatch");
    dsd_app_slot_call_view(state, 0U, 12.0, &view);
    assert(strcmp(view.name, "N0CALL") == 0);
    /* Nor does its ended hold take a label cached for the address. */
    assert(dsd_call_state_end_ex(state, 0U, 12.5, DSD_CALL_END_TERMINATOR) > 0);
    DSD_MEMSET(&history[0].Event_History_Items[0], 0, sizeof(history[0].Event_History_Items[0]));
    cache_target_label(state, 0U, 123456U, "Numeric");
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    assert(strcmp(view.name, "N0CALL") == 0);
    destroy_state(state);
}

/* Issue #903: a confirmed DCR call names no party but publishes the text identity "JPN DCR": shown as a call under that
 * name, where a bare NXDN sync's identity-less provisional epoch stays idle. */
static void
test_dcr_call_is_shown_by_name(void) {
    for (int dcr = 0; dcr <= 1; dcr++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_NXDN_POS, 0U, 0U, 0U);
        observation.kind = DSD_CALL_KIND_VOICE;
        observation.observed_m = 10.0;
        if (dcr) {
            DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "%s", DSD_CALL_NXDN_DCR_TARGET_TEXT);
        }
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == (dcr ? DSD_APP_CALL_LINE_ACTIVE : DSD_APP_CALL_LINE_IDLE));
        if (dcr) {
            assert(strcmp(view.name, "JPN DCR") == 0);
            assert(view.tg_id == 0U);
        }
        destroy_state(state);
    }
}

/* Issue #1009: an EDACS all-call names no talkgroup, so its own text heads it on every live surface, on air and in the
 * ended hold, over the channel it is heard on. */
static void
test_edacs_all_call_is_shown_by_name(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_PROVOICE_POS, 0U, 1010U, 0U);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.service_options = EDACS_IS_VOICE | EDACS_IS_DIGITAL | EDACS_IS_ALL_CALL;
    observation.has_service_metadata = 1U;
    observation.observed_m = 10.0;
    DSD_SNPRINTF(observation.target_text, sizeof(observation.target_text), "%s", DSD_CALL_EDACS_ALL_CALL_TARGET_TEXT);
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    stage_channel_label(history, 0U, "Fire Dispatch");
    for (int ended = 0; ended <= 1; ended++) {
        if (ended) {
            assert(dsd_call_state_end(state, 0U, 11.0) == 1);
        }
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 11.0, &view);
        assert(view.state == (ended ? DSD_APP_CALL_LINE_ENDED : DSD_APP_CALL_LINE_ACTIVE));
        assert(strcmp(view.name, "All call") == 0 && strcmp(view.tg_text, "All call") == 0);
        assert(strcmp(view.channel, "Fire Dispatch") == 0);
        assert(view.tg_id == 0U && view.hold_id == 0U && view.src_id == 1010U);
        assert(view.kind == DSD_CALL_KIND_GROUP_VOICE);
    }
    destroy_state(state);
}

/* Issue #773: the view carries the call's kind for a frontend to word it (a private call is not a talkgroup). */
static void
test_view_carries_call_kind(void) {
    static const struct {
        int protocol;
        dsd_call_kind kind;
    } cases[] = {
        {DSD_SYNC_P25P1_POS, DSD_CALL_KIND_GROUP_VOICE},       {DSD_SYNC_NXDN_POS, DSD_CALL_KIND_PRIVATE_VOICE},
        {DSD_SYNC_DMR_BS_DATA_POS, DSD_CALL_KIND_DATA},        {DSD_SYNC_TETRA_NDB_POS, DSD_CALL_KIND_VOICE},
        {DSD_SYNC_TETRA_NDB_POS, DSD_CALL_KIND_PRIVATE_VOICE},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(cases[i].protocol, 0U, 7001U, 4001U);
        observation.kind = cases[i].kind;
        observation.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        assert(view.kind == (uint8_t)cases[i].kind);
        destroy_state(state);
    }
}

/* Issue #773: the radio's id and its label alone, beside the combined src_text, from the staged row while it names
 * this source and from the label cached on the ended epoch after it commits. */
static void
test_source_id_and_label_split(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 100601U, 100702U, 10.0);
    Event_History* item = &history[0].Event_History_Items[0];
    item->source_id = 100702U;
    DSD_SNPRINTF(item->s_name, sizeof item->s_name, "%s", "Engine 21");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 11.0, &view);
    assert(view.src_id == 100702U);
    assert(strcmp(view.src_label, "Engine 21") == 0);
    assert(strcmp(view.src_text, "Engine 21 (100702)") == 0);

    /* A staged label for another radio never names this one. */
    item->source_id = 100703U;
    dsd_app_slot_call_view(state, 0U, 11.0, &view);
    assert(view.src_id == 100702U);
    assert(view.src_label[0] == '\0');
    assert(strcmp(view.src_text, "100702") == 0);

    /* After the commit: the label cached on the epoch for this source. */
    assert(dsd_call_state_end_ex(state, 0U, 12.0, DSD_CALL_END_TERMINATOR) > 0);
    DSD_MEMSET(item, 0, sizeof *item);
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    assert(ext != NULL);
    DSD_SNPRINTF(ext->calls.slots[0].source_label, sizeof ext->calls.slots[0].source_label, "%s", "Engine 21");
    ext->calls.slots[0].source_label_id = 100702U;
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    assert(strcmp(view.src_label, "Engine 21") == 0);
    destroy_state(state);
}

/* Issue #773: tg_label is the target's own label, whatever headlines the call -- a service label, the scan channel, or
 * (once the row has committed) the label cached on the ended epoch; empty for a target no row names. */
static void
test_target_label_independent_of_headline(void) {
    Event_History_I* history = NULL;
    dsd_state* state = make_state_with_history(&history);
    observe_group_call(state, 0U, 100601U, 100702U, 10.0);
    stage_group_name(history, 0U, 100601U, "Fire Dispatch");
    stage_channel_label(history, 0U, "North site");
    dsd_call_state_ext* ext = dsd_call_state_ext_get(state, 0);
    assert(ext != NULL);
    DSD_SNPRINTF(ext->calls.slots[0].service_label, sizeof ext->calls.slots[0].service_label, "%s", "Hospital");

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 11.0, &view);
    assert(strcmp(view.name, "Hospital") == 0);
    assert(strcmp(view.tg_label, "Fire Dispatch") == 0);

    /* No service label: the group name headlines, and tg_label still names the talkgroup. */
    ext->calls.slots[0].service_label[0] = '\0';
    dsd_app_slot_call_view(state, 0U, 11.0, &view);
    assert(strcmp(view.name, "Fire Dispatch") == 0);
    assert(strcmp(view.tg_label, "Fire Dispatch") == 0);

    /* A staged name for another talkgroup: the channel headlines, and the target has no label. */
    stage_group_name(history, 0U, 100602U, "Elsewhere");
    dsd_app_slot_call_view(state, 0U, 11.0, &view);
    assert(strcmp(view.name, "North site") == 0);
    assert(view.tg_label[0] == '\0');

    /* Ended and committed: the cached label names the target. */
    assert(dsd_call_state_end_ex(state, 0U, 12.0, DSD_CALL_END_TERMINATOR) > 0);
    DSD_MEMSET(&history[0].Event_History_Items[0], 0, sizeof(history[0].Event_History_Items[0]));
    cache_target_label(state, 0U, 100601U, "Fire Dispatch");
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    assert(strcmp(view.tg_label, "Fire Dispatch") == 0);
    destroy_state(state);

    /* A private call: the target radio's label, as the event layer stages it. */
    state = make_state_with_history(&history);
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_TETRA_NDB_POS, 0U, 100702U, 2001U);
    observation.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    stage_group_name(history, 0U, 2001U, "Dispatcher 7");
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.kind == (uint8_t)DSD_CALL_KIND_PRIVATE_VOICE);
    assert(strcmp(view.tg_label, "Dispatcher 7") == 0);
    destroy_state(state);
}

/* Issue #773: a call whose target has not decoded (a private call heard source-first) has no target text: empty, never
 * "0", while the source names it. */
static void
test_unknown_numeric_target_has_no_text(void) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_NXDN_POS, 0U, 4242U, 0U);
    observation.kind = DSD_CALL_KIND_PRIVATE_VOICE;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(view.tg_text[0] == '\0');
    assert(view.tg_id == 0U);
    assert(view.name[0] == '\0');
    assert(view.src_id == 4242U);
    destroy_state(state);
}

/* Issue #773: TETRA publishes a call only on a CRC-proven carrier, and speech before a D-SETUP names nobody. That
 * identity-less voice epoch is a real transmission: ACTIVE while it runs, ENDED through the hold -- not IDLE. */
static void
test_tetra_identityless_epoch_still_shows(void) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_TETRA_NDB_POS, 0U, 0U, 0U);
    observation.kind = DSD_CALL_KIND_VOICE;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);

    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(view.kind == (uint8_t)DSD_CALL_KIND_VOICE);
    assert(view.tg_text[0] == '\0');
    assert(view.tg_label[0] == '\0' && view.src_label[0] == '\0' && view.src_id == 0U);

    assert(dsd_call_state_end_ex(state, 0U, 12.0, DSD_CALL_END_TERMINATOR) > 0);
    dsd_app_slot_call_view(state, 0U, 13.0, &view);
    assert(view.state == DSD_APP_CALL_LINE_ENDED);
    destroy_state(state);

    /* The inverted sync is TETRA too. */
    state = make_state();
    observation.protocol = DSD_SYNC_TETRA_NDB_NEG;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    destroy_state(state);
}

/* Issue #773: the protocol's display name, which headlines a call no party named ("TETRA call", "ProVoice call",
 * "X2-TDMA call"). The sync table's frame-type and family names (X2TDMA VOICE, EDACS/PV, DSTAR, M17 PKT) are spelled as
 * the protocol; analog has none, its channel names its call, and the generic digital sync names no protocol. */
static void
test_protocol_label(void) {
    static const struct {
        int protocol;
        const char* label;
    } cases[] = {
        {DSD_SYNC_TETRA_NDB_POS, "TETRA"},
        {DSD_SYNC_TETRA_NDB_NEG, "TETRA"},
        {DSD_SYNC_X2TDMA_VOICE_POS, "X2-TDMA"},
        {DSD_SYNC_X2TDMA_DATA_NEG, "X2-TDMA"},
        {DSD_SYNC_PROVOICE_POS, "ProVoice"},
        {DSD_SYNC_PROVOICE_NEG, "ProVoice"},
        {DSD_SYNC_P25P2_POS, "P25p2"},
        {DSD_SYNC_DMR_BS_VOICE_POS, "DMR"},
        {DSD_SYNC_NXDN_POS, "NXDN"},
        {DSD_SYNC_EDACS_POS, "EDACS"},
        {DSD_SYNC_EDACS_NEG, "EDACS"},
        {DSD_SYNC_DSTAR_VOICE_POS, "D-STAR"},
        {DSD_SYNC_DSTAR_HD_NEG, "D-STAR"},
        {DSD_SYNC_M17_STR_POS, "M17"},
        {DSD_SYNC_M17_PKT_NEG, "M17"},
        {DSD_SYNC_DIGITAL, ""},
        {DSD_SYNC_ANALOG, ""},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_state* state = make_state();
        dsd_call_observation observation = dsd_call_observation_data(cases[i].protocol, 0U, 0U, 0U);
        observation.kind = DSD_CALL_KIND_VOICE;
        if (cases[i].protocol != DSD_SYNC_ANALOG && !DSD_SYNC_IS_TETRA(cases[i].protocol)
            && !DSD_SYNC_IS_X2TDMA(cases[i].protocol) && !DSD_SYNC_IS_PROVOICE(cases[i].protocol)) {
            observation.ota_target_id = 101U; /* named, or the view reads idle */
        }
        observation.observed_m = 10.0;
        assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
        dsd_app_slot_call view;
        dsd_app_slot_call_view(state, 0U, 10.5, &view);
        assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
        if (strcmp(view.protocol_label, cases[i].label) != 0) {
            DSD_FPRINTF(stderr, "protocol %d: '%s', want '%s'\n", cases[i].protocol, view.protocol_label,
                        cases[i].label);
            assert(0);
        }
        destroy_state(state);
    }

    /* Nothing on the slot: no label. */
    dsd_state* state = make_state();
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.protocol_label[0] == '\0');
    destroy_state(state);
}

/* Issue #773: a source that never decoded has no text -- empty, never "0", which would read as a radio numbered zero --
 * like the target's. */
static void
test_unknown_source_has_no_text(void) {
    dsd_state* state = make_state();
    observe_group_call(state, 0U, 51023U, 0U, 10.0);
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(strcmp(view.tg_text, "51023") == 0);
    assert(view.src_text[0] == '\0' && view.src_label[0] == '\0' && view.src_id == 0U);
    destroy_state(state);

    /* An identity-less TETRA voice epoch: neither party has text. */
    state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_TETRA_NDB_POS, 0U, 0U, 0U);
    observation.kind = DSD_CALL_KIND_VOICE;
    observation.observed_m = 10.0;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_slot_call_view(state, 0U, 10.5, &view);
    assert(view.state == DSD_APP_CALL_LINE_ACTIVE);
    assert(view.tg_text[0] == '\0' && view.src_text[0] == '\0');
    destroy_state(state);
}

static void
test_service_metadata(void) {
    dsd_state* state = make_state();
    dsd_call_observation observation = dsd_call_observation_data(DSD_SYNC_P25P2_POS, 0, 123, 456);
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.has_service_metadata = 1;
    observation.emergency = 1;
    observation.priority = 3;
    observation.observed_m = 100;
    assert(dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_app_slot_call view;
    dsd_app_slot_call_view(state, 0, 101, &view);
    assert(view.has_service_metadata == 1);
    assert(view.emergency == 1);
    assert(view.priority == 3);
    dsd_app_slot_call_view(NULL, 0, 101, &view);
    assert(view.has_service_metadata == 0 && view.emergency == 0 && view.priority == 0);
    destroy_state(state);
}

int
main(void) {
    test_service_metadata();
    test_protocol_label();
    test_unknown_source_has_no_text();
    test_view_carries_call_kind();
    test_source_id_and_label_split();
    test_target_label_independent_of_headline();
    test_type_d_text_yields_to_names();
    test_dcr_call_is_shown_by_name();
    test_edacs_all_call_is_shown_by_name();
    test_unknown_numeric_target_has_no_text();
    test_tetra_identityless_epoch_still_shows();
    test_source_labels_keep_identity();
    test_ended_hold_keeps_target_name();
    test_idle_slot_reports_none();
    test_active_call_reports_identity();
    test_tg_id_falls_back_to_policy_target_id();
    test_hold_id_names_only_holdable_ids();
    test_hold_id_follows_the_admitted_identity();
    test_target_text_used_verbatim();
    test_source_text_used_verbatim();
    test_roaming_home_identity_shown();
    test_ended_call_holds_then_expires();
    test_identityless_epoch_reads_idle();
    test_route_text_leg0_confers_identity();
    test_route_text_leg1_confers_identity();
    test_x2tdma_identityless_epoch_still_shows();
    test_provoice_identityless_epoch_still_shows();
    test_source_id_alone_confers_identity();
    test_encrypted_call_carries_alg_and_kid();
    test_crypto_classification_reads_encrypted(DSD_CALL_CRYPTO_ENCRYPTED_PENDING);
    test_crypto_classification_reads_encrypted(DSD_CALL_CRYPTO_DECRYPTABLE);
    test_staged_group_name_used_when_target_matches();
    test_staged_group_name_ignored_for_other_talkgroup();
    test_staged_group_name_ignored_when_empty();
    test_service_name_names_the_call_and_keeps_its_channel();
    test_unnamed_analog_call_is_named_by_its_channel_else_its_mode();
    test_staged_channel_label_names_a_call_with_no_name_of_its_own();
    test_staged_group_name_beats_channel_label();
    test_target_text_beats_channel_label();
    test_channel_label_names_an_unlisted_numeric_talkgroup();
    test_channel_label_does_not_confer_identity();
    test_staged_group_name_respects_slot();
    test_staged_group_name_longer_than_identity_text_survives();
    test_call_line_state_boundaries();
    test_null_arguments_are_safe();
    test_seconds_truncation_matches_qt_adapter();
    test_vc_freq_prefers_canonical_active_p25_call();
    test_vc_freq_falls_back_through_the_chain();
    test_vc_freq_tier3_uses_the_observed_channel();
    test_vc_freq_p25_notice_reads_hex();
    test_vc_freq_tier3_reads_the_view_channel();
    test_cc_freq_prefers_trunk_over_p25();
    test_freq_helpers_are_null_safe();
    test_lead_slot_prefers_earliest_active_then_lowest_ended();
    test_lead_slot_submillisecond_starts_stay_ordered_across_samples();
    test_lead_slot_late_identity_uses_original_start();
    test_action_targets_name_what_skip_and_lockout_act_on();
    test_callsign_text_calls_refuse_skip_and_lockout();
    test_file_call_offers_no_actions();
    test_source_only_call_is_named_by_its_protocol();
    test_anonymous_dmr_voice_shows_while_fresh();
    test_anonymous_voice_needs_dmr_media();
    test_identityless_marks_lines_naming_no_party();
    test_played_anonymous_call_shows_once_heard();
    test_played_call_with_no_target_has_its_historys_name();
    test_view_expiry_deadlines();
    test_lead_slot_ranks_named_calls_before_identityless();
    test_live_and_cached_boundaries_agree();
    printf("APP_CONTROL_CALL_VIEW ok\n");
    return 0;
}
