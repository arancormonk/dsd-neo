// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Issue #1086: Skip, Lock out, scan Hold and scan Avoid act on what the frontend showed, or refuse, through the real
 * command queue. A frontend's payload is built from the state as it stood at the press; the state then moves on before
 * the drain, as the decoder does. No tuner is configured, so an accepted action changes the policy or the flags alone. */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/app_control/shown_action.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/app_control/commands_internal.h"
#include "../../src/engine/manual_tune_pending.h"
#include "../../src/engine/scan_landing.h"
#include "test_support.h"

static int g_failures;
static const char* g_case = "";

static void
check_at(int ok, const char* what, int line) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL %s, line %d: %s\n", g_case, line, what);
        g_failures++;
    }
}

#define CHECK(cond) check_at((cond) ? 1 : 0, #cond, __LINE__)

static void
check_message(const dsd_state* state, const char* want, int line) {
    if (strcmp(state->ui_msg, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL %s, line %d: message \"%s\", want \"%s\"\n", g_case, line, state->ui_msg, want);
        g_failures++;
    }
}

#define CHECK_MESSAGE(state, want) check_message(state, want, __LINE__)

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    char path[DSD_TEST_PATH_MAX];
} fixture;

static const char k_group_csv[] = "id,mode,name\n100,A,Dispatch\n200,A,EMS\n";

static void
fixture_open(fixture* f, const char* name) {
    g_case = name;
    DSD_MEMSET(f, 0, sizeof *f);
    f->opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    f->state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!f->opts || !f->state) {
        abort();
    }
    initOpts(f->opts);
    initState(f->state);
    f->opts->audio_out_type = 9;
    f->opts->persist_tg_lockouts = 1U;
    const int fd = dsd_test_mkstemp(f->path, sizeof f->path, "dsd_shown_action");
    if (fd < 0) {
        abort();
    }
    dsd_close(fd);
    FILE* file = dsd_fopen_private(f->path, "wb");
    if (!file) {
        abort();
    }
    CHECK(fwrite(k_group_csv, 1U, sizeof k_group_csv - 1U, file) == sizeof k_group_csv - 1U);
    CHECK(fclose(file) == 0);
    DSD_SNPRINTF(f->opts->group_in_file, sizeof f->opts->group_in_file, "%s", f->path);
    CHECK(dsd_tg_policy_reload_group_file(f->opts, f->state) == 0);
    dsd_app_frontend_runtime_start(f->opts, f->state);
}

static void
fixture_close(fixture* f) {
    dsd_app_frontend_runtime_stop();
    dsd_trunk_scan_hooks_set(NULL);
    freeState(f->state);
    free(f->state);
    free(f->opts);
    CHECK(remove(f->path) == 0);
}

static void
check_file(const fixture* f, const char* want, int line) {
    char got[256] = {0};
    /* Production writes the list as text, so its lines end in CRLF on Windows: read as text. */
    FILE* file = dsd_fopen_existing_regular_file(f->path, "r");
    if (!file) {
        check_at(0, "the group file opens", line);
        return;
    }
    const size_t n = fread(got, 1U, sizeof got - 1U, file);
    got[n] = '\0';
    (void)fclose(file);
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "FAIL %s, line %d: group file \"%s\", want \"%s\"\n", g_case, line, got, want);
        g_failures++;
    }
}

#define CHECK_FILE(f, want) check_file(f, want, __LINE__)

typedef struct {
    int protocol;
    dsd_call_kind kind;
    uint32_t target;
    uint32_t source;
    uint8_t slot;
} heard;

static void
hear(const fixture* f, heard call) {
    dsd_call_observation o;
    DSD_MEMSET(&o, 0, sizeof o);
    o.protocol = call.protocol;
    o.slot = call.slot;
    o.kind = call.kind;
    o.ota_target_id = call.target;
    o.policy_target_id = call.target;
    o.ota_source_id = call.source;
    o.observed_m = dsd_decode_now_mono_s();
    CHECK(dsd_call_state_observe(f->state, &o, DSD_CALL_BOUNDARY_BEGIN) == 1);
}

static heard
group_call(uint32_t target) {
    const heard call = {DSD_SYNC_P25P1_POS, DSD_CALL_KIND_GROUP_VOICE, target, 11U, 0U};
    return call;
}

static dsd_app_call_action_payload
shown_call(const fixture* f, int cmd) {
    dsd_app_call_action_payload shown;
    dsd_app_shown_call_action(f->opts, f->state, 0U, cmd, &shown);
    return shown;
}

/* Sends @p shown as pressed and lets the decoder take it. */
static void
act(const fixture* f, int cmd, const dsd_app_call_action_payload* shown) {
    f->state->ui_msg[0] = '\0';
    CHECK(dsd_app_command_call_action(cmd, shown) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    CHECK(dsd_app_drain_cmds(f->opts, f->state) == 1);
}

static int
blocked(const fixture* f, uint32_t tg) {
    dsd_tg_policy_lookup lookup;
    return dsd_tg_policy_lookup_id(f->state, tg, &lookup) == 0 && strcmp(lookup.entry.mode, "B") == 0;
}

static int
skipped(const fixture* f, uint32_t tg) {
    return dsd_tg_policy_call_skip_active(f->state, tg, dsd_decode_now_mono_s());
}

static int
call_active(const fixture* f) {
    dsd_call_snapshot call;
    return dsd_call_state_get(f->state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
}

/* The issue's scenario: lockouts are saved, TG 100 is on the screen, and TG 200 opens before the command is taken. */
static void
test_a_call_that_opened_since_is_left_alone(void) {
    fixture f;
    fixture_open(&f, "a call that opened since");
    hear(&f, group_call(100U));
    const dsd_app_call_action_payload lockout = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    const dsd_app_call_action_payload skip = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
    CHECK(lockout.target == 100U && skip.target == 100U);
    hear(&f, group_call(200U));
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &lockout);
    CHECK_MESSAGE(f.state, "TG 100 is no longer on slot 1: not locked out");
    CHECK(!blocked(&f, 100U) && !blocked(&f, 200U));
    CHECK_FILE(&f, k_group_csv);
    act(&f, DSD_APP_CMD_SKIP_SLOT, &skip);
    CHECK_MESSAGE(f.state, "TG 100 is no longer on slot 1: not skipped");
    CHECK(!skipped(&f, 100U) && !skipped(&f, 200U));
    CHECK(call_active(&f));
    /* The slot alone still acts on whatever is there. */
    CHECK(dsd_app_command_set_u8(DSD_APP_CMD_LOCKOUT_SLOT, 0U) > 0);
    CHECK(dsd_app_drain_cmds(f.opts, f.state) == 1);
    CHECK(blocked(&f, 200U));
    fixture_close(&f);
}

/* The next transmission on the talkgroup shown is the call shown, whoever talks. */
static void
test_a_new_talker_on_the_same_talkgroup(void) {
    fixture f;
    fixture_open(&f, "a new talker");
    hear(&f, group_call(100U));
    dsd_app_call_action_payload shown = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
    heard next = group_call(100U);
    next.source = 12U;
    hear(&f, next);
    act(&f, DSD_APP_CMD_SKIP_SLOT, &shown);
    CHECK(skipped(&f, 100U));
    hear(&f, group_call(100U));
    shown = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    /* A Phase 2 channel's call on the talkgroup a Phase 1 control channel granted is that call. */
    next.protocol = DSD_SYNC_P25P2_POS;
    hear(&f, next);
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
    CHECK_MESSAGE(f.state, "TG 100 locked out");
    CHECK(blocked(&f, 100U));
    CHECK_FILE(&f, "id,mode,name\n100,B,Dispatch\n200,A,EMS\n");
    fixture_close(&f);
}

/* Each part of the identity refuses alone. */
static void
test_each_field_refuses_alone(void) {
    fixture f;
    fixture_open(&f, "each field");
    const heard private_call = {DSD_SYNC_P25P1_POS, DSD_CALL_KIND_PRIVATE_VOICE, 100U, 11U, 0U};
    const heard dmr_call = {DSD_SYNC_DMR_BS_VOICE_POS, DSD_CALL_KIND_GROUP_VOICE, 100U, 11U, 0U};
    hear(&f, group_call(100U));
    const dsd_app_call_action_payload skip = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
    const dsd_app_call_action_payload lockout = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);

    hear(&f, private_call);
    act(&f, DSD_APP_CMD_SKIP_SLOT, &skip);
    CHECK_MESSAGE(f.state, "TG 100 is no longer on slot 1: not skipped");
    const dsd_app_call_action_payload skip_private = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
    hear(&f, dmr_call);
    act(&f, DSD_APP_CMD_SKIP_SLOT, &skip_private);
    CHECK_MESSAGE(f.state, "Radio 100 is no longer on slot 1: not skipped");
    act(&f, DSD_APP_CMD_SKIP_SLOT, &skip);
    CHECK_MESSAGE(f.state, "TG 100 is no longer on slot 1: not skipped");

    hear(&f, group_call(100U));
    dsd_app_call_action_payload other = lockout;
    other.policy_context++;
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &other);
    CHECK_MESSAGE(f.state, "The channel or talkgroup list changed: TG 100 not locked out");
    other = lockout;
    other.on_air.kind = DSD_APP_SCAN_AVOID_KIND_LCN;
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &other);
    CHECK_MESSAGE(f.state, "The channel or talkgroup list changed: TG 100 not locked out");
    CHECK(!skipped(&f, 100U) && !blocked(&f, 100U));
    CHECK_FILE(&f, k_group_csv);

    CHECK(dsd_call_state_end_ex(f.state, 0U, 0.0, DSD_CALL_END_EXPLICIT) > 0);
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &lockout);
    CHECK_MESSAGE(f.state, "TG 100 is no longer on slot 1: not locked out");
    CHECK(!blocked(&f, 100U));
    fixture_close(&f);
}

/* An NXDN Type-D number leaves out the prefix that tells two talkgroups apart, and a list row stands for both. */
static void
test_nxdn_prefixes_are_two_targets(void) {
    fixture f;
    fixture_open(&f, "NXDN prefixes");
    dsd_call_observation o;
    DSD_MEMSET(&o, 0, sizeof o);
    o.protocol = DSD_SYNC_NXDN_POS;
    o.kind = DSD_CALL_KIND_GROUP_VOICE;
    o.ota_target_id = 100U;
    o.policy_target_id = 100U;
    DSD_SNPRINTF(o.target_text, sizeof o.target_text, "%s", "03-0100");
    o.observed_m = dsd_decode_now_mono_s();
    CHECK(dsd_call_state_observe(f.state, &o, DSD_CALL_BOUNDARY_BEGIN) == 1);
    const dsd_app_call_action_payload shown = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    DSD_SNPRINTF(o.target_text, sizeof o.target_text, "%s", "07-0100");
    CHECK(dsd_call_state_observe(f.state, &o, DSD_CALL_BOUNDARY_BEGIN) == 1);
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
    CHECK_MESSAGE(f.state, "TG 100 is no longer on slot 1: not locked out");
    CHECK(!blocked(&f, 100U));
    CHECK_FILE(&f, k_group_csv);
    DSD_SNPRINTF(o.target_text, sizeof o.target_text, "%s", "03-0100");
    CHECK(dsd_call_state_observe(f.state, &o, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_app_call_action_payload plain = shown;
    plain.nxdn_target[0] = '\0'; /* a whole 16-bit address, not a Type-D one with its prefix unread */
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &plain);
    CHECK(!blocked(&f, 100U));
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
    CHECK(blocked(&f, 100U));
    fixture_close(&f);
}

/* Data to a number and a group call to it are two calls, and so are two systems' calls to one number. -Y with no list of
   its own is no scan: the calls heard there are acted on as on any channel. */
static void
test_data_another_system_and_a_mapless_scan(void) {
    fixture f;
    fixture_open(&f, "data, system, no map");
    heard data = group_call(100U);
    data.kind = DSD_CALL_KIND_DATA;
    hear(&f, data);
    dsd_app_call_action_payload shown = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    hear(&f, group_call(100U));
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
    CHECK(shown.target == 100U && !blocked(&f, 100U));
    shown = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    f.state->tuning_gen++;
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
    CHECK(!blocked(&f, 100U));
    /* A trunk follow is the same system; the operator's own tune can be to another. */
    shown = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    dsd_state_note_tuning_move(f.state, DSD_TUNING_MOVE_OPERATOR);
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
    CHECK_MESSAGE(f.state, "The channel or talkgroup list changed: TG 100 not locked out");
    CHECK(!blocked(&f, 100U));
    shown = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
    dsd_state_note_tuning_move(f.state, DSD_TUNING_MOVE_TRUNK_FOLLOW);
    act(&f, DSD_APP_CMD_SKIP_SLOT, &shown);
    CHECK_MESSAGE(f.state, "TG 100 skipped");
    CHECK_FILE(&f, k_group_csv);
    f.opts->scanner_mode = 1;
    hear(&f, group_call(200U)); /* the last one is skipped */
    shown = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
    CHECK(shown.on_air.kind == DSD_APP_SCAN_AVOID_KIND_NONE);
    act(&f, DSD_APP_CMD_SKIP_SLOT, &shown);
    CHECK_MESSAGE(f.state, "TG 200 skipped");
    fixture_close(&f);
}

/* A temporary avoid is never saved, nor a lockout to save kept for the session, whatever another client sets first. */
static void
test_the_save_setting_shown_is_the_one_used(void) {
    fixture f;
    fixture_open(&f, "the save setting");
    hear(&f, group_call(100U));
    for (int32_t shown_persist = 0; shown_persist <= 1; shown_persist++) {
        f.opts->persist_tg_lockouts = (uint8_t)shown_persist;
        const dsd_app_call_action_payload shown = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
        CHECK(shown.persist == (uint8_t)shown_persist);
        CHECK(dsd_app_command_set_i32(DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET, !shown_persist) > 0);
        CHECK(dsd_app_command_call_action(DSD_APP_CMD_LOCKOUT_SLOT, &shown) > 0);
        CHECK(dsd_app_drain_cmds(f.opts, f.state) == 2);
        CHECK_MESSAGE(f.state, "Save user TG lockouts was changed: TG 100 not locked out");
        CHECK(!blocked(&f, 100U) && !dsd_tg_policy_session_avoid_contains(f.state, 100U));
        CHECK_FILE(&f, k_group_csv);
    }
    fixture_close(&f);
}

/* The receive policy is still checking slot 0's Phase 2 call (@p rejected 0), or rejects it. */
static void
withhold(const fixture* f, int rejected) {
    char error[160];
    CHECK(dsd_receive_edit_parse(&f->opts->receive, DSD_RECEIVE_NAC, 1, rejected ? "" : "293", rejected ? "293" : "",
                                 "", error, sizeof error)
          == 0);
    f->state->p2_cc = 0x293;
    f->state->p2_cc_verified = rejected ? 1 : 0;
    f->state->p2_proven_nac = rejected ? 0x293 : -1;
    dsd_call_state_refresh_receive(f->opts, f->state, 0U);
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    CHECK(dsd_call_state_get(f->state, 0U, &call) == 1);
    CHECK(call.receive_verdict == (rejected ? DSD_RECEIVE_REJECTED : DSD_RECEIVE_CHECKING));
}

/* A slot shown empty names nothing, so a call that opens there, or one the receive filters withhold from every display,
   is not acted on; a call shown that cannot be locked out says why, as the plain form does. */
static void
test_nothing_shown_acts_on_nothing(void) {
    fixture f;
    fixture_open(&f, "nothing shown");
    const dsd_app_call_action_payload empty = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    CHECK(empty.target == 0U);
    hear(&f, group_call(200U));
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &empty);
    CHECK_MESSAGE(f.state, "A new call opened on slot 1: not locked out");
    CHECK(!blocked(&f, 200U));

    for (int rejected = 0; rejected <= 1; rejected++) {
        heard withheld = group_call(200U);
        withheld.protocol = DSD_SYNC_P25P2_POS;
        hear(&f, withheld);
        withhold(&f, rejected);
        const dsd_app_call_action_payload lockout = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
        const dsd_app_call_action_payload skip = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
        CHECK(lockout.target == 0U && skip.target == 0U);
        act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &lockout);
        act(&f, DSD_APP_CMD_SKIP_SLOT, &skip);
        CHECK(!blocked(&f, 200U) && !skipped(&f, 200U));
    }
    CHECK_FILE(&f, k_group_csv);
    DSD_MEMSET(&f.opts->receive, 0, sizeof f.opts->receive);

    const heard private_call = {DSD_SYNC_P25P1_POS, DSD_CALL_KIND_PRIVATE_VOICE, 300U, 11U, 0U};
    hear(&f, private_call);
    const dsd_app_call_action_payload shown = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
    CHECK_MESSAGE(f.state, "A private call has no talkgroup to lock out");
    fixture_close(&f);
}

/* Neither form is taken for the other: a size between them would lose the target and act on what is there. */
static void
test_payload_shapes(void) {
    fixture f;
    fixture_open(&f, "payload shapes");
    hear(&f, group_call(100U));
    dsd_app_call_action_payload shown = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    const size_t sizes[] = {0U, 2U, sizeof shown - 1U};
    for (size_t i = 0U; i < sizeof sizes / sizeof sizes[0]; i++) {
        (void)dsd_app_command_submit(DSD_APP_CMD_LOCKOUT_SLOT, &shown, sizes[i]);
        (void)dsd_app_command_submit(DSD_APP_CMD_SKIP_SLOT, &shown, sizes[i]);
        (void)dsd_app_drain_cmds(f.opts, f.state);
        CHECK(!blocked(&f, 100U) && !skipped(&f, 100U));
    }
    CHECK(dsd_app_command_call_action(DSD_APP_CMD_LOCKOUT_SLOT, NULL) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    CHECK(dsd_app_command_call_action(DSD_APP_CMD_TG_HOLD_TOGGLE, &shown) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    shown.slot = 2U;
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &shown);
    CHECK(!blocked(&f, 100U));
    shown.slot = 0U;
    DSD_MEMSET(shown.on_air.target_id, 'x', sizeof shown.on_air.target_id);
    CHECK(dsd_app_command_call_action(DSD_APP_CMD_LOCKOUT_SLOT, &shown) == DSD_APP_COMMAND_SUBMIT_REJECTED);
    CHECK(dsd_app_command_submit(DSD_APP_CMD_LOCKOUT_SLOT, &shown, sizeof shown) > 0);
    (void)dsd_app_drain_cmds(f.opts, f.state);
    CHECK(!blocked(&f, 100U));
    fixture_close(&f);
}

/* --- the scan ----------------------------------------------------------------------------------------------------- */

static void
start_channel_scan(const fixture* f) {
    f->opts->scanner_mode = 1;
    DSD_SNPRINTF(f->opts->chan_in_file, sizeof f->opts->chan_in_file, "%s", "scan.csv");
    f->state->lcn_freq_count = 3;
    for (int i = 0; i < 3; i++) {
        f->state->trunk_lcn_freq[i] = 851012500L + 1000000L * i;
    }
}

static dsd_app_scan_action_payload
shown_scan(const fixture* f) {
    dsd_app_scan_action_payload shown;
    dsd_app_shown_scan_action(f->opts, f->state, &shown);
    return shown;
}

static void
act_scan(const fixture* f, int cmd, const dsd_app_scan_action_payload* shown) {
    f->state->ui_msg[0] = '\0';
    CHECK(dsd_app_command_scan_action(cmd, shown) == DSD_APP_COMMAND_SUBMIT_QUEUED);
    CHECK(dsd_app_drain_cmds(f->opts, f->state) == 1);
}

static void
test_channel_scan(void) {
    fixture f;
    fixture_open(&f, "channel scan");
    start_channel_scan(&f);
    /* No row heard yet: nothing to name, and nothing to act on. */
    dsd_app_scan_action_payload none = shown_scan(&f);
    CHECK(none.on_air.kind == DSD_APP_SCAN_AVOID_KIND_UNKNOWN && none.hold == 1U);
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &none);
    CHECK_MESSAGE(f.state, "No scan channel on air to avoid");
    CHECK(f.state->lcn_avoid_count == 0U);
    /* A hold then would keep the scan from ever reaching its first row. */
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &none);
    CHECK_MESSAGE(f.state, "No scan channel on air to hold");
    CHECK(f.state->lcn_scan_hold == 0U);

    dsd_state_lcn_on_air_note(f.state, 0);
    const dsd_app_scan_action_payload on_first = shown_scan(&f);
    CHECK(on_first.on_air.kind == DSD_APP_SCAN_AVOID_KIND_LCN && on_first.on_air.row == 0);
    dsd_state_lcn_on_air_note(f.state, 1);
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &on_first);
    CHECK_MESSAGE(f.state, "The scan moved on: nothing avoided");
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &none);
    CHECK_MESSAGE(f.state, "The scan moved on: nothing avoided");
    CHECK(f.state->lcn_avoid_count == 0U);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &on_first);
    CHECK_MESSAGE(f.state, "The scan moved on: nothing held");
    CHECK(f.state->lcn_scan_hold == 0U);

    /* A hold asked for is set once, and one press never does the other's work. */
    dsd_app_scan_action_payload shown = shown_scan(&f);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "Scan hold on");
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "Scan hold is on already");
    CHECK(f.state->lcn_scan_hold == 1U);
    shown = shown_scan(&f);
    CHECK(shown.hold == 0U);
    f.state->lcn_scan_hold = 0U; /* another client let go first */
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "Scan hold is off already");
    CHECK(f.state->lcn_scan_hold == 0U);

    /* A hold set on another channel since is not the one the press was to let go, an entry's included; nor is one a
       terminal that has drawn nothing yet would name. */
    f.state->lcn_scan_hold = 1U;
    shown = shown_scan(&f);
    CHECK(shown.hold == 0U && shown.on_air.row == 1);
    dsd_state_lcn_on_air_note(f.state, 0);
    f.state->lcn_scan_entry_hold = 1U;
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "The scan moved on: hold kept");
    dsd_app_scan_action_payload nothing_drawn;
    DSD_MEMSET(&nothing_drawn, 0, sizeof nothing_drawn);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &nothing_drawn);
    CHECK(f.state->lcn_scan_hold == 1U && f.state->lcn_scan_entry_hold == 1U);
    dsd_state_lcn_on_air_note(f.state, 1);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "Scan hold off");
    CHECK(f.state->lcn_scan_hold == 0U && f.state->lcn_scan_entry_hold == 0U);

    /* A step whose tune has landed, its row not committed yet: the row heard is still the one before, and a hold taken
       now would land with the new one. */
    shown = shown_scan(&f);
    dsd_engine_manual_tune_note_lcn_cycle(f.state, 77U, 853012500U, 852012500U, 2, 1, 1);
    dsd_engine_manual_tune_completion(77U, 0);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "The scan is leaving this channel: nothing held");
    CHECK(f.state->lcn_scan_hold == 0U);
    dsd_engine_manual_tune_supersede(f.state);
    (void)dsd_engine_manual_tune_poll(f.opts, f.state);

    /* A row the scan already owes a departure is not one a hold keeps. */
    shown = shown_scan(&f);
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &shown);
    CHECK(dsd_state_trunk_lcn_avoid_get(f.state, 1U) == 1);
    CHECK(dsd_engine_channel_scan_on_departing_row(f.state));
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "The scan is leaving this channel: nothing held");
    CHECK(f.state->lcn_scan_hold == 0U);

    /* A list replaced since names another row in the same place. */
    dsd_state_lcn_on_air_note(f.state, 2);
    shown = shown_scan(&f);
    f.state->lcn_list_rev = dsd_state_rev_next();
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &shown);
    CHECK_MESSAGE(f.state, "The scan moved on: nothing avoided");
    CHECK(dsd_state_trunk_lcn_avoid_get(f.state, 2U) == 0);

    /* What the decoder cannot read changes nothing, where the same press well formed would. */
    shown = shown_scan(&f);
    shown.hold = 2U;
    (void)dsd_app_command_submit(DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown, sizeof shown);
    shown.hold = 1U;
    (void)dsd_app_command_submit(DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown, sizeof shown - 1U);
    (void)dsd_app_command_submit(DSD_APP_CMD_SCAN_AVOID, &shown, sizeof shown - 1U);
    (void)dsd_app_drain_cmds(f.opts, f.state);
    CHECK(f.state->lcn_scan_hold == 0U && f.state->lcn_avoid_count == 1U);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK(f.state->lcn_scan_hold == 1U);
    fixture_close(&f);
}

/* A frequency entry on its way to another channel, over a hold on this one: a press made before it lets go of nothing, so
   the entry still holds where it lands. A scan whose receiver a manual tune left elsewhere has no channel to hold. */
static void
test_an_entry_under_way_and_a_receiver_elsewhere(void) {
    fixture f;
    fixture_open(&f, "an entry under way");
    start_channel_scan(&f);
    dsd_state_lcn_on_air_note(f.state, 0);
    f.state->lcn_scan_hold = 1U;
    const dsd_app_scan_action_payload before = shown_scan(&f);
    dsd_engine_scan_entry_intent_set(f.state, 1, 0U);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &before);
    CHECK_MESSAGE(f.state, "The scan moved on: hold kept");
    CHECK(f.state->lcn_scan_hold == 1U && dsd_engine_channel_scan_entry_pending(f.state));
    const dsd_app_scan_action_payload after = shown_scan(&f);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &after);
    CHECK_MESSAGE(f.state, "Scan hold off");
    CHECK(f.state->lcn_scan_hold == 0U && !dsd_engine_channel_scan_entry_pending(f.state));

    f.opts->use_rigctl = 1;
    f.opts->rigctl_sent_freq_hz = 460012500U;
    dsd_app_scan_action_payload shown = shown_scan(&f);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "No scan channel on air to hold");
    CHECK(f.state->lcn_scan_hold == 0U);
    CHECK(shown.on_air.kind == DSD_APP_SCAN_AVOID_KIND_UNKNOWN);
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &after);
    CHECK_MESSAGE(f.state, "No scan channel on air to avoid");
    CHECK(f.state->lcn_avoid_count == 0U);
    /* The same talkgroup heard there is not the call heard on the row. */
    f.opts->rigctl_sent_freq_hz = 851012500U;
    hear(&f, group_call(100U));
    const dsd_app_call_action_payload on_row = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    f.opts->rigctl_sent_freq_hz = 460012500U;
    hear(&f, group_call(100U));
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &on_row);
    CHECK_MESSAGE(f.state, "The channel or talkgroup list changed: TG 100 not locked out");
    CHECK(!blocked(&f, 100U));
    /* A peer that has confirmed nothing, or whose answer was lost, may be anywhere. */
    f.opts->rigctl_sent_freq_hz = 0U;
    CHECK(shown_scan(&f).on_air.kind == DSD_APP_SCAN_AVOID_KIND_UNKNOWN);
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &on_row);
    CHECK(!blocked(&f, 100U));
    /* Nor is one place no one can name another: the call shown there may not be this one. A hold is still let go. */
    const dsd_app_call_action_payload nowhere = shown_call(&f, DSD_APP_CMD_LOCKOUT_SLOT);
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &nowhere);
    CHECK(nowhere.target == 100U && !blocked(&f, 100U));
    f.state->lcn_scan_hold = 1U;
    shown = shown_scan(&f);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK(f.state->lcn_scan_hold == 0U);
    /* A radio's centre says it as the peer's frequency does. */
    f.opts->use_rigctl = 0;
    f.opts->audio_in_type = AUDIO_IN_RTL;
    f.opts->rtlsdr_center_freq = 460012500U;
    CHECK(shown_scan(&f).on_air.kind == DSD_APP_SCAN_AVOID_KIND_UNKNOWN);
    f.opts->rtlsdr_center_freq = 851012500U;
    shown = shown_scan(&f);
    CHECK(shown.on_air.kind == DSD_APP_SCAN_AVOID_KIND_LCN && shown.on_air.row == 0);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "Scan hold on");
    CHECK(f.state->lcn_scan_hold == 1U);
    /* The options can still name the row after a readback found the peer elsewhere, which only the decoder knows: this
       peer's connection confirms nothing. The hold can be let go, and nothing else is done. */
    f.opts->audio_in_type = AUDIO_IN_PULSE;
    f.opts->use_rigctl = 1;
    f.opts->rigctl_sent_freq_hz = 851012500U;
    shown = shown_scan(&f);
    CHECK(shown.on_air.kind == DSD_APP_SCAN_AVOID_KIND_LCN && shown.hold == 0U);
    act(&f, DSD_APP_CMD_LOCKOUT_SLOT, &on_row);
    CHECK(!blocked(&f, 100U));
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &shown);
    CHECK_MESSAGE(f.state, "No scan channel on air to avoid");
    CHECK(f.state->lcn_avoid_count == 0U);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK(f.state->lcn_scan_hold == 0U);
    /* Not one the recorded row says is on another channel, confirmed or not. */
    f.state->lcn_scan_hold = 1U;
    dsd_state_lcn_on_air_note(f.state, 1);
    f.opts->rigctl_sent_freq_hz = 852012500U;
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "The scan moved on: hold kept");
    CHECK(f.state->lcn_scan_hold == 1U);
    /* Nor when the options say themselves that the receiver is not known to be there, as a lost reply leaves them. */
    f.opts->rigctl_sent_freq_hz = 0U;
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "The scan moved on: hold kept");
    CHECK(f.state->lcn_scan_hold == 1U);
    const dsd_app_scan_action_payload unconfirmed = shown_scan(&f);
    CHECK(unconfirmed.on_air.kind == DSD_APP_SCAN_AVOID_KIND_UNKNOWN);
    dsd_state_lcn_on_air_note(f.state, 0);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &unconfirmed);
    CHECK_MESSAGE(f.state, "The scan moved on: hold kept");
    dsd_state_lcn_on_air_note(f.state, 1);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &unconfirmed);
    CHECK_MESSAGE(f.state, "Scan hold off");
    CHECK(f.state->lcn_scan_hold == 0U);
    shown.hold = 1U;
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &shown);
    CHECK_MESSAGE(f.state, "No scan channel on air to hold");
    CHECK(f.state->lcn_scan_hold == 0U);
    f.opts->use_rigctl = 0;
    fixture_close(&f);
}

/* With no group list the policy store is made at its first use: a call shown before then is still in that list, and an
   edit since is a change. */
static void
test_a_list_made_since(void) {
    fixture f;
    fixture_open(&f, "a list made since");
    CHECK(dsd_state_ext_set(f.state, DSD_STATE_EXT_CORE_TG_POLICY, NULL, NULL) == 0);
    hear(&f, group_call(100U));
    dsd_app_call_action_payload shown = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
    CHECK(shown.policy_context == 0U);
    CHECK(dsd_tg_policy_call_skip_arm(f.state, 900U, 0U, 1, dsd_decode_now_mono_s()) == 0);
    CHECK(shown_call(&f, DSD_APP_CMD_SKIP_SLOT).policy_context != 0U);
    act(&f, DSD_APP_CMD_SKIP_SLOT, &shown);
    CHECK_MESSAGE(f.state, "TG 100 skipped");
    CHECK(skipped(&f, 100U));
    fixture_close(&f);

    fixture_open(&f, "a loaded list has an identity");
    hear(&f, group_call(100U));
    shown = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);
    shown.policy_context = 0U;
    act(&f, DSD_APP_CMD_SKIP_SLOT, &shown);
    CHECK_MESSAGE(f.state, "The channel or talkgroup list changed: TG 100 not skipped");
    fixture_close(&f);
}

/* A paused scan whose resume waits on a row's tune, for a frequency entry that will hold the row: a hold press takes
   that back only when it was made with that entry on the screen. */
static void
test_a_pending_resume(void) {
    fixture f;
    fixture_open(&f, "a pending resume");
    start_channel_scan(&f);
    dsd_state_lcn_on_air_note(f.state, 0);
    const dsd_app_scan_action_payload running = shown_scan(&f);
    f.opts->scanner_mode = 0;
    f.state->lcn_scan_paused = 1U;
    const dsd_app_scan_action_payload paused = shown_scan(&f);
    f.state->lcn_scan_resume_pending = 1U;
    dsd_engine_scan_entry_intent_set(f.state, 1, 0U);
    const dsd_app_scan_action_payload first = shown_scan(&f);
    CHECK(first.entry_seq != paused.entry_seq && paused.entry_seq == running.entry_seq);
    /* Naming the entry's tune leaves it the entry it was. */
    dsd_engine_scan_entry_intent_bind(f.state, 1, 5U);
    CHECK(shown_scan(&f).entry_seq == first.entry_seq);
    dsd_engine_scan_entry_intent_set(f.state, 2, 0U);
    const dsd_app_scan_action_payload* const stale[] = {&running, &paused, &first};
    for (size_t i = 0U; i < sizeof stale / sizeof stale[0]; i++) {
        act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, stale[i]);
        CHECK_MESSAGE(f.state, "Scan paused: resume it first");
        CHECK(dsd_engine_channel_scan_entry_pending(f.state));
    }
    const dsd_app_scan_action_payload second = shown_scan(&f);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &second);
    CHECK_MESSAGE(f.state, "Scan hold off");
    CHECK(!dsd_engine_channel_scan_entry_pending(f.state));
    fixture_close(&f);
}

static int g_control_calls;
static int g_control_op;
static int g_control_leaving; /* the coordinator owes the target a departure only it knows of */

static int
fake_control(dsd_opts* opts, dsd_state* state, int op) {
    (void)opts;
    g_control_calls++;
    g_control_op = op;
    if (op == DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE) {
        state->trunk_scan_hold = state->trunk_scan_hold ? 0U : 1U;
        return state->trunk_scan_hold;
    }
    if (op == DSD_TRUNK_SCAN_CONTROL_HOLD_ACTIVE) {
        if (g_control_leaving) {
            return DSD_TRUNK_SCAN_CONTROL_REFUSED;
        }
        state->trunk_scan_hold = 1U;
        return 1;
    }
    return DSD_TRUNK_SCAN_CONTROL_OK;
}

static void
test_trunk_scan(void) {
    fixture f;
    fixture_open(&f, "trunk scan");
    dsd_trunk_scan_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.control = fake_control;
    dsd_trunk_scan_hooks_set(&hooks);
    f.opts->trunk_scan_enabled = 1;
    f.state->trunk_scan_session = 7U;
    f.state->trunk_scan_target_count = 2U;
    DSD_SNPRINTF(f.state->trunk_scan_active_id, sizeof f.state->trunk_scan_active_id, "%s", "site-a");
    const dsd_app_scan_action_payload on_a = shown_scan(&f);
    CHECK(on_a.on_air.kind == DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN && on_a.on_air.session == 7U);
    hear(&f, group_call(100U));
    const dsd_app_call_action_payload call_on_a = shown_call(&f, DSD_APP_CMD_SKIP_SLOT);

    DSD_SNPRINTF(f.state->trunk_scan_active_id, sizeof f.state->trunk_scan_active_id, "%s", "site-b");
    g_control_calls = 0;
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &on_a);
    CHECK_MESSAGE(f.state, "The scan moved on: nothing avoided");
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &on_a);
    CHECK_MESSAGE(f.state, "The scan moved on: nothing held");
    CHECK(g_control_calls == 0);
    /* The same talkgroup number on another target is another call. */
    act(&f, DSD_APP_CMD_SKIP_SLOT, &call_on_a);
    CHECK_MESSAGE(f.state, "The channel or talkgroup list changed: TG 100 not skipped");
    CHECK(!skipped(&f, 100U));

    dsd_app_scan_action_payload on_b = shown_scan(&f);
    act_scan(&f, DSD_APP_CMD_SCAN_AVOID, &on_b);
    CHECK(g_control_calls == 1 && g_control_op == DSD_TRUNK_SCAN_CONTROL_AVOID_ACTIVE);
    g_control_leaving = 1;
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &on_b);
    CHECK_MESSAGE(f.state, "The scan is leaving this channel: nothing held");
    CHECK(f.state->trunk_scan_hold == 0U);
    g_control_leaving = 0;
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &on_b);
    CHECK(f.state->trunk_scan_hold == 1U);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &on_b);
    CHECK_MESSAGE(f.state, "Trunk scan hold is on already");
    CHECK(f.state->trunk_scan_hold == 1U);
    on_b = shown_scan(&f);
    act_scan(&f, DSD_APP_CMD_SCAN_HOLD_TOGGLE, &on_b);
    CHECK(f.state->trunk_scan_hold == 0U);
    fixture_close(&f);
}

int
main(void) {
    test_a_call_that_opened_since_is_left_alone();
    test_a_new_talker_on_the_same_talkgroup();
    test_each_field_refuses_alone();
    test_nxdn_prefixes_are_two_targets();
    test_data_another_system_and_a_mapless_scan();
    test_the_save_setting_shown_is_the_one_used();
    test_nothing_shown_acts_on_nothing();
    test_payload_shapes();
    test_channel_scan();
    test_an_entry_under_way_and_a_receiver_elsewhere();
    test_a_list_made_since();
    test_a_pending_resume();
    test_trunk_scan();
    if (g_failures == 0) {
        printf("APP_SHOWN_ACTION: ok\n");
    }
    return g_failures == 0 ? 0 : 1;
}
