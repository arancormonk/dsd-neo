// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/app_control/shown_action.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <stdint.h>
#include <string.h>

/* Whether the receiver is on @p hz as far as the options say. A rigctl peer is where it last confirmed; one that has
   confirmed nothing, or whose last answer was lost, may be anywhere, so on no row. A session that tunes nothing has only
   the row's word. */
static int
shown_receiver_is_on(const dsd_opts* opts, uint64_t hz) {
    if (opts->use_rigctl == 1) {
        return opts->rigctl_sent_freq_hz == hz;
    }
    return opts->audio_in_type != AUDIO_IN_RTL || opts->rtlsdr_center_freq == 0U || opts->rtlsdr_center_freq == hz;
}

void
dsd_app_shown_scan_on_air(const dsd_opts* opts, const dsd_state* state, dsd_app_scan_avoid_remove_payload* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!opts || !state || dsd_app_input_plays_files(opts)) {
        return;
    }
    if (opts->trunk_scan_enabled == 1) {
        if (!dsd_trunk_scan_owns_tuner(opts, state)) {
            return;
        }
        out->kind = DSD_APP_SCAN_AVOID_KIND_UNKNOWN;
        if (state->trunk_scan_active_id[0] != '\0') {
            out->kind = DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN;
            out->session = state->trunk_scan_session;
            DSD_SNPRINTF(out->target_id, sizeof out->target_id, "%s", state->trunk_scan_active_id);
        }
        return;
    }
    /* With no list of the user's own -Y steps nowhere: the receiver stays where it was put, on no scan's row. */
    if (opts->scanner_mode != 1 || !dsd_state_trunk_lcn_user_list_present(opts, state)) {
        return;
    }
    const int row = dsd_state_lcn_heard_row(state);
    const long hz = row >= 0 ? *dsd_state_trunk_lcn_slot_const(state, row) : 0L;
    out->kind = DSD_APP_SCAN_AVOID_KIND_UNKNOWN;
    if (hz <= 0) {
        return;
    }
    /* The row stays named where the receiver is not known to be on it: a hold on it is still not another row's. */
    if (shown_receiver_is_on(opts, (uint64_t)hz)) {
        out->kind = DSD_APP_SCAN_AVOID_KIND_LCN;
    }
    out->instance = state->state_instance;
    out->list_rev = state->lcn_list_rev;
    out->frequency_hz = (uint64_t)hz;
    out->row = row;
}

int
dsd_app_shown_scan_same(const dsd_app_scan_avoid_remove_payload* a, const dsd_app_scan_avoid_remove_payload* b) {
    if (a->kind != b->kind) {
        return 0;
    }
    switch (a->kind) {
        case DSD_APP_SCAN_AVOID_KIND_NONE: return 1;
        case DSD_APP_SCAN_AVOID_KIND_LCN:
            return a->instance == b->instance && a->list_rev == b->list_rev && a->row == b->row
                   && a->frequency_hz == b->frequency_hz;
        case DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN:
            return a->session == b->session && strncmp(a->target_id, b->target_id, sizeof a->target_id) == 0;
        default: return 0;
    }
}

int
dsd_app_shown_call_same_target(const dsd_app_call_action_payload* a, const dsd_app_call_action_payload* b) {
    return a->target == b->target && a->private_call == b->private_call && a->data_call == b->data_call
           && a->protocol_family == b->protocol_family
           && strncmp(a->nxdn_target, b->nxdn_target, sizeof a->nxdn_target) == 0;
}

/* The family the call store judges two observations by, with P25 Phase 1 and Phase 2 one: a Phase 2 call can be opened
   from a Phase 1 control channel's grant. */
static int
shown_protocol_family(int protocol) {
    return dsd_call_state_protocol_family(DSD_SYNC_IS_P25(protocol) ? DSD_SYNC_P25P1_POS : protocol);
}

void
dsd_app_shown_call_action(const dsd_opts* opts, const dsd_state* state, uint8_t slot, int cmd_id,
                          dsd_app_call_action_payload* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->slot = slot;
    if (!opts || !state) {
        return;
    }
    const int lockout = cmd_id == DSD_APP_CMD_LOCKOUT_SLOT;
    out->persist = (lockout && opts->persist_tg_lockouts) ? 1U : 0U;
    dsd_call_snapshot call;
    if (dsd_app_input_plays_files(opts) || dsd_call_state_get(state, slot, &call) <= 0
        || dsd_app_call_withheld(&call)) {
        return;
    }
    out->target = lockout ? dsd_app_call_lockout_target(&call, NULL) : dsd_app_call_skip_target(&call, NULL);
    if (out->target == 0U) {
        return;
    }
    out->private_call = call.kind == DSD_CALL_KIND_PRIVATE_VOICE ? 1U : 0U;
    out->data_call = call.kind == DSD_CALL_KIND_DATA ? 1U : 0U;
    out->tuning_gen = state->tuning_gen;
    out->operator_tune_gen = state->operator_tune_gen;
    out->protocol_family = shown_protocol_family(call.protocol);
    if (DSD_SYNC_IS_NXDN(call.protocol)) {
        DSD_SNPRINTF(out->nxdn_target, sizeof out->nxdn_target, "%.*s", (int)sizeof out->nxdn_target - 1,
                     call.target_text);
    }
    dsd_tg_policy_table_version(state, &out->policy_context, NULL);
    dsd_app_shown_scan_on_air(opts, state, &out->on_air);
}

int
dsd_app_shown_scan_held(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state) {
        return 0;
    }
    return opts->trunk_scan_enabled == 1 ? state->trunk_scan_hold != 0U : state->lcn_scan_hold != 0U;
}

void
dsd_app_shown_scan_action(const dsd_opts* opts, const dsd_state* state, dsd_app_scan_action_payload* out) {
    DSD_MEMSET(out, 0, sizeof(*out));
    dsd_app_shown_scan_on_air(opts, state, &out->on_air);
    out->hold = dsd_app_shown_scan_held(opts, state) ? 0U : 1U;
    out->entry_seq = state ? state->lcn_scan_entry_seq : 0U;
}
