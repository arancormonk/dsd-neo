// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "shown_action_stub.h"
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/shown_action.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>
#include <stdint.h>

void
dsd_app_shown_call_action(const dsd_opts* opts, const dsd_state* state, uint8_t slot, int cmd_id,
                          dsd_app_call_action_payload* out) {
    (void)cmd_id;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->slot = slot;
    out->target = state ? state->tg_hold : 0U;
    out->persist = opts ? opts->persist_tg_lockouts : 0U;
}

void
dsd_app_shown_scan_action(const dsd_opts* opts, const dsd_state* state, dsd_app_scan_action_payload* out) {
    (void)opts;
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!state) {
        return;
    }
    out->on_air.kind = DSD_APP_SCAN_AVOID_KIND_LCN;
    out->on_air.row = state->lcn_freq_roll;
    out->hold = state->lcn_scan_hold ? 0U : 1U;
}

dsd_app_call_action_payload
shown_action_stub_call(const unsigned char* data, size_t n) {
    dsd_app_call_action_payload p;
    DSD_MEMSET(&p, 0, sizeof p);
    if (n == sizeof p) {
        DSD_MEMCPY(&p, data, sizeof p);
    }
    return p;
}

dsd_app_scan_action_payload
shown_action_stub_scan(const unsigned char* data, size_t n) {
    dsd_app_scan_action_payload p;
    DSD_MEMSET(&p, 0, sizeof p);
    if (n == sizeof p) {
        DSD_MEMCPY(&p, data, sizeof p);
    }
    return p;
}
