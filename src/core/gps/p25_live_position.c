// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/**
 * @file
 * @brief The live position of a P25 voice call (<dsd-neo/core/p25_live_position.h>).
 */
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/gps.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <stddef.h>
#include <stdint.h>
#include "dsd-neo/core/state_fwd.h"

/* The call a report belongs to, into @p call: the one its terminator ended (which the slot retains), the ACTIVE one it
 * names, or the slot's ACTIVE one. Returns 0 when the slot holds no such call. */
static int
live_position_report_call(const dsd_state* state, uint8_t slot, const dsd_gps_report_ctx* ctx,
                          dsd_call_snapshot* call) {
    if (ctx->no_call_row || dsd_call_state_get(state, slot, call) <= 0 || call->epoch == 0U) {
        return 0;
    }
    if (ctx->closing != NULL && ctx->closing->valid) {
        return call->epoch == ctx->closing->epoch;
    }
    return call->phase == DSD_CALL_PHASE_ACTIVE && (ctx->call_epoch == 0U || call->epoch == ctx->call_epoch);
}

/* Whether @p call is a voice call of the report's own P25 phase: a call of the other phase still open on the slot is
 * not the one the report was sent on. */
static int
live_position_call_carries(const dsd_call_snapshot* call, int report_protocol) {
    const int voice = call->kind == DSD_CALL_KIND_VOICE || call->kind == DSD_CALL_KIND_GROUP_VOICE
                      || call->kind == DSD_CALL_KIND_PRIVATE_VOICE;
    return voice && DSD_SYNC_IS_P25(call->protocol)
           && dsd_sync_protocol_class(call->protocol) == dsd_sync_protocol_class(report_protocol);
}

/* Whether the call's talker is the report's sender: the source the report's context checked, or, for a sender nobody
 * checked, a call that names no talker and withdrew none, where the text says nothing of who sent it. */
static int
live_position_sender_fits(const dsd_call_snapshot* call, const dsd_gps_report_ctx* ctx) {
    if (ctx->source_verified == 1U) {
        return ctx->source_id != 0U && call->ota_source_id == (uint64_t)ctx->source_id;
    }
    return call->ota_source_id == 0U && call->source_home.valid == 0U && call->source_home.withdrawn == 0U
           && call->source_doubted == 0U;
}

int
dsd_p25_live_position_bind(dsd_state* state, const dsd_gps_report_ctx* ctx, const char* text) {
    if (!state || !ctx || !text) {
        return 0;
    }
    const uint8_t slot = ctx->slot >= 1U ? 1U : 0U;
    dsd_call_snapshot call;
    if (!live_position_report_call(state, slot, ctx, &call) || !live_position_call_carries(&call, ctx->protocol)
        || !live_position_sender_fits(&call, ctx)) {
        return 0;
    }
    dsd_p25_live_position* const position = &state->p25_live_position[slot];
    dsd_p25_live_position_clear(position);
    position->call_epoch = call.epoch;
    position->rx_gen = dsd_state_reception_generation(state);
    position->source = call.ota_source_id;
    position->source_doubted = call.source_doubted;
    if (call.source_home.valid != 0U) {
        position->home_valid = 1U;
        position->home_wacn = call.source_home.wacn;
        position->home_unit = call.source_home.unit;
        position->home_sysid = call.source_home.sysid;
    }
    DSD_SNPRINTF(position->text, sizeof position->text, "%s", text);
    return 1;
}

/* Whether @p call still names the talker @p position was published under. A home the call gained since is that same
 * radio's only when it was named with the same working address. */
static int
live_position_same_talker(const dsd_p25_live_position* position, const dsd_call_snapshot* call) {
    if (call->ota_source_id != position->source || call->source_doubted != position->source_doubted) {
        return 0;
    }
    const dsd_call_source_home* const home = &call->source_home;
    if (position->home_valid != 0U) {
        return home->valid != 0U && home->wacn == position->home_wacn && home->unit == position->home_unit
               && home->sysid == position->home_sysid;
    }
    return home->valid == 0U || (position->source != 0U && (uint64_t)home->source == position->source);
}

const char*
dsd_live_position_text(const dsd_state* state, uint8_t slot) {
    if (!state || slot >= DSD_CALL_STATE_SLOT_COUNT) {
        return "";
    }
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0 || call.epoch == 0U || !DSD_SYNC_IS_P25(call.protocol)) {
        return state->dmr_embedded_gps[slot];
    }
    const dsd_p25_live_position* const position = &state->p25_live_position[slot];
    return position->call_epoch == call.epoch && live_position_same_talker(position, &call) ? position->text : "";
}
