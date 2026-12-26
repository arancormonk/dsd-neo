// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/dmr_t3_view.h>
#include <dsd-neo/app_control/history_tap.h>
#include <dsd-neo/app_control/notification_status.h>
#include <dsd-neo/app_control/position_view.h>
#include <dsd-neo/app_control/snapshot.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/p25_live_position.h>
#include <dsd-neo/core/position.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/unit_activity.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <stddef.h>
#include <stdint.h>
#include "dmr_t3_view_internal.h"
#include "position_ring.h"
#include "snapshot_internal.h"

static dsd_state g_pub;     // latest published by demod thread
static dsd_state g_consume; // last copied out for UI
// Deep-copied backing for pointer-backed members the UI dereferences.
static Event_History_I g_pub_eh[2];
static Event_History_I g_consume_eh[2];
static dsd_trunk_cc_candidates g_pub_cc_candidates;
static dsd_trunk_cc_candidates g_consume_cc_candidates;
static int g_have = 0;
static dsd_mutex_t g_mu;
static atomic_int g_mu_state = 0; /* 0=uninit, 1=initing, 2=init */
static unsigned long long g_pub_seq = 0;
static unsigned long long g_consume_seq = 0;
static uint64_t g_pub_eh_seq[2] = {0};
static uint64_t g_consume_eh_seq[2] = {0};
static uint64_t g_pub_eh_source_revision[2] = {0};
static const Event_History_I* g_pub_eh_source = NULL;
static int g_pub_eh_present = 0;
/* The position feed as last published (issue #800): fixed storage, filled by the publish hop only, read by any number
   of readers (dsd_app_position_copy_since()). The consumer hop does not copy it. */
static dsd_app_position_ring g_pub_pos;
/* The DMR Tier III channel record each snapshot carries (<dsd-neo/app_control/dmr_t3_view.h>, discussion #900), in its
   DSD_STATE_EXT_APP_DMR_T3_VIEW slot, and what the published one was filled from. */
static dsd_ui_dmr_t3_view g_pub_dmr_t3;
static dsd_ui_dmr_t3_view g_consume_dmr_t3;
static dsd_app_dmr_t3_view_mark g_pub_dmr_t3_mark;
/* A publication the P25 SM tick guard put off (dsd_app_telemetry_snapshot_pending()). */
static atomic_int g_pub_pending = 0;

/* What a snapshot holds of a store the copies below fill (issue #672): the source's state instance and revision it was
 * copied at, and whether the copy is whole -- the source's own copy was whole and this one allocated all it needed. A
 * zeroed (never copied) mark holds nothing, so the first copy always runs. */
typedef struct {
    uint64_t instance;
    uint64_t rev;
    uint8_t valid;
} ui_snapshot_store_mark;

/* One per snapshot. The LCN tail, names and avoid flags are copied at every hop and share one validity; the sparse
 * channel map and the trunk-scan avoid list are copied only when their (instance, revision) moved or the copy held is
 * not whole. unit_activity_valid: the unit activity ring the snapshot holds is its source's as of the last copy (the
 * ring keeps its own instance and revision, so its copy needs no mark beside it). */
typedef struct {
    uint8_t lcn_valid;
    uint8_t unit_activity_valid;
    ui_snapshot_store_mark chan_map;
    ui_snapshot_store_mark trunk_scan_avoids;
    ui_snapshot_store_mark trunk_scan_entry_reasons;
} ui_snapshot_marks;

static ui_snapshot_marks g_pub_marks;
static ui_snapshot_marks g_consume_marks;
/* The live decoder state holds the originals, whole by definition. */
static const ui_snapshot_marks k_live_marks = {
    .lcn_valid = 1U,
    .unit_activity_valid = 1U,
    .chan_map = {.valid = 1U},
    .trunk_scan_avoids = {.valid = 1U},
    .trunk_scan_entry_reasons = {.valid = 1U},
};
/* The consumer copy holds a store that is not whole: the next read copies again even with no new publication, so a
 * consumer-side allocation that failed recovers without waiting for the decoder to publish. */
static int g_consume_needs_retry = 0;
/* The session ended (dsd_app_snapshot_wipe_keys()): the consumer's next read wipes the key copies its buffer holds. */
static int g_consume_wipe_keys = 0;
/* The reader keeps no keys in its buffer for now (dsd_app_snapshot_consumer_withhold_keys()). */
static int g_consume_keys_withheld = 0;

#ifdef DSD_NEO_TEST_HOOKS
static dsd_app_snapshot_event_history_copy_counts g_eh_copy_counts;
static dsd_app_snapshot_dmr_t3_copy_counts g_dmr_t3_copy_counts;

static void
dmr_t3_count_copies(uint64_t* missing, uint64_t* rows, int copied) {
    *missing += (copied & DSD_APP_DMR_T3_VIEW_COPIED_MISSING) != 0 ? 1U : 0U;
    *rows += (copied & DSD_APP_DMR_T3_VIEW_COPIED_ROWS) != 0 ? 1U : 0U;
}

#define UI_SNAPSHOT_COUNT_SOURCE_COPY(slot)   g_eh_copy_counts.source_to_published[(slot)]++
#define UI_SNAPSHOT_COUNT_CONSUMER_COPY(slot) g_eh_copy_counts.published_to_consumer[(slot)]++
#define UI_SNAPSHOT_COUNT_DMR_T3_SOURCE_COPY(copied)                                                                   \
    dmr_t3_count_copies(&g_dmr_t3_copy_counts.source_to_published_missing,                                             \
                        &g_dmr_t3_copy_counts.source_to_published_rows, (copied))
#define UI_SNAPSHOT_COUNT_DMR_T3_CONSUMER_COPY(copied)                                                                 \
    dmr_t3_count_copies(&g_dmr_t3_copy_counts.published_to_consumer_missing,                                           \
                        &g_dmr_t3_copy_counts.published_to_consumer_rows, (copied))
#else
#define UI_SNAPSHOT_COUNT_SOURCE_COPY(slot)            ((void)(slot))
#define UI_SNAPSHOT_COUNT_CONSUMER_COPY(slot)          ((void)(slot))
#define UI_SNAPSHOT_COUNT_DMR_T3_SOURCE_COPY(copied)   ((void)(copied))
#define UI_SNAPSHOT_COUNT_DMR_T3_CONSUMER_COPY(copied) ((void)(copied))
#endif

#define UI_SNAPSHOT_FIELD_END(field) (offsetof(dsd_state, field) + sizeof(((dsd_state*)0)->field))
#define UI_SNAPSHOT_COPY_RANGE(dst, src, first, last)                                                                  \
    ui_snapshot_copy_range((dst), (src), offsetof(dsd_state, first), UI_SNAPSHOT_FIELD_END(last))

static void
ui_snapshot_copy_range(dsd_state* dst, const dsd_state* src, size_t begin, size_t end) {
    DSD_MEMCPY((char*)dst + begin, (const char*)src + begin, end - begin);
}

static void
ui_snapshot_copy_trunk_cc_candidates(dsd_state* dst, const dsd_state* src, dsd_trunk_cc_candidates* backing) {
    const dsd_trunk_cc_candidates* cc_candidates =
        (const dsd_trunk_cc_candidates*)src->state_ext[DSD_STATE_EXT_ENGINE_TRUNK_CC_CANDIDATES];
    if (cc_candidates == NULL) {
        DSD_MEMSET(backing, 0, sizeof(*backing));
        dst->state_ext[DSD_STATE_EXT_ENGINE_TRUNK_CC_CANDIDATES] = NULL;
        dst->state_ext_cleanup[DSD_STATE_EXT_ENGINE_TRUNK_CC_CANDIDATES] = NULL;
        return;
    }

    DSD_MEMCPY(backing, cc_candidates, sizeof(*backing));
    dst->state_ext[DSD_STATE_EXT_ENGINE_TRUNK_CC_CANDIDATES] = backing;
    dst->state_ext_cleanup[DSD_STATE_EXT_ENGINE_TRUNK_CC_CANDIDATES] = NULL;
}

static int
ui_snapshot_mark_current(const ui_snapshot_store_mark* mark, uint64_t instance, uint64_t rev) {
    return mark->valid && mark->instance == instance && mark->rev == rev;
}

static void
ui_snapshot_mark_set(ui_snapshot_store_mark* mark, uint64_t instance, uint64_t rev, int valid) {
    mark->instance = instance;
    mark->rev = rev;
    mark->valid = valid ? 1U : 0U;
}

/* Copied only when the map moved. initState() restarts trunk_chan_map_seq, so a later session's map can come back at
 * the sequence and count an earlier one's had: the state instance is part of the key, or the snapshot would keep the
 * old session's channels. The map is fixed-size inline storage, so the copy cannot fail: it returns 0, like the heap
 * copies below on success. */
static int
ui_snapshot_copy_trunk_chan_map(dsd_state* dst, ui_snapshot_store_mark* mark, const dsd_state* src, uint8_t src_valid) {
    if (ui_snapshot_mark_current(mark, src->state_instance, src->trunk_chan_map_seq)
        && dst->trunk_chan_map_used_count == src->trunk_chan_map_used_count) {
        return 0;
    }

    uint32_t old_count = dst->trunk_chan_map_used_count;
    if (old_count > DSD_TRUNK_CHAN_MAP_SIZE) {
        old_count = DSD_TRUNK_CHAN_MAP_SIZE;
    }
    for (uint32_t i = 0; i < old_count; i++) {
        const uint16_t channel = dst->trunk_chan_map_used[i];
        if (dsd_state_trunk_chan_tracked(channel)) {
            dst->trunk_chan_map[channel] = 0;
        }
        dst->trunk_chan_map_used[i] = 0;
    }
    dst->trunk_chan_map_used_count = 0;

    uint32_t count = src->trunk_chan_map_used_count;
    if (count > DSD_TRUNK_CHAN_MAP_SIZE) {
        count = DSD_TRUNK_CHAN_MAP_SIZE;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint16_t channel = src->trunk_chan_map_used[i];
        if (!dsd_state_trunk_chan_tracked(channel)) {
            continue;
        }
        const long int freq = src->trunk_chan_map[channel];
        if (freq == 0) {
            continue;
        }
        dst->trunk_chan_map[channel] = freq;
        dst->trunk_chan_map_used[dst->trunk_chan_map_used_count++] = channel;
    }
    dst->trunk_chan_map_seq = src->trunk_chan_map_seq;
    ui_snapshot_mark_set(mark, src->state_instance, src->trunk_chan_map_seq, src_valid);
    return 0;
}

/* The applied gain readouts (issue #518) ride the config_autosave_enabled..last_dibit range the terminal renders from;
 * the voice level's adaptation state is decoder-owned, in a state extension no range copies. */
_Static_assert(offsetof(dsd_state, aout_gain) >= offsetof(dsd_state, config_autosave_enabled)
                   && UI_SNAPSHOT_FIELD_END(aout_gainA) <= UI_SNAPSHOT_FIELD_END(last_dibit)
                   && offsetof(dsd_state, aout_gain) < offsetof(dsd_state, aout_gainR)
                   && offsetof(dsd_state, aout_gainR) < offsetof(dsd_state, aout_gainA),
               "the gain readouts must ride the config_autosave_enabled..last_dibit copy range");
/* The live P25 positions carry their call and talker, so they reach a frontend whole. */
_Static_assert(offsetof(dsd_state, p25_live_position) >= offsetof(dsd_state, dmr_alias_format)
                   && UI_SNAPSHOT_FIELD_END(p25_live_position) <= UI_SNAPSHOT_FIELD_END(DMRvcR),
               "p25_live_position must ride the dmr_alias_format..DMRvcR copy range");
/* The heap tail must stay outside every UI_SNAPSHOT_COPY_RANGE: a raw byte copy of the
 * pointer would alias the decoder's live buffer into g_pub/g_consume, and the next
 * reserve() on the snapshot would realloc the decoder's memory out from under it. */
_Static_assert(offsetof(dsd_state, trunk_lcn_freq_ext) >= UI_SNAPSHOT_FIELD_END(trunk_lcn_freq),
               "trunk_lcn_freq_ext must sit after the dibit_buf..trunk_lcn_freq copy range");
_Static_assert(UI_SNAPSHOT_FIELD_END(trunk_lcn_freq_ext_capacity) <= offsetof(dsd_state, audio_out_idx),
               "trunk_lcn_freq_ext must sit before the audio_out_idx..lastsample copy range");
/* ui_snapshot_copy_trunk_lcn_freq_ext() writes lcn_freq_count/lcn_freq_roll on its clamp
 * paths, so the range that carries them has to be copied first or the clamp is undone. */
_Static_assert(offsetof(dsd_state, lcn_freq_count) >= offsetof(dsd_state, p25_p2_active_slot)
                   && UI_SNAPSHOT_FIELD_END(lcn_freq_roll) <= UI_SNAPSHOT_FIELD_END(dstar_gps),
               "lcn_freq_count/roll must ride the range copied before the scan-list tail");
/* The scan-list position records (issue #666) name rows of that same list, so frontends read them beside it; a list the
 * clamp shortens makes a record past its end read as none (dsd_state_lcn_heard_row()). */
_Static_assert(offsetof(dsd_state, lcn_on_air_row) >= offsetof(dsd_state, p25_p2_active_slot)
                   && offsetof(dsd_state, lcn_on_air_row) < offsetof(dsd_state, lcn_back_retry_row)
                   && UI_SNAPSHOT_FIELD_END(lcn_back_retry_row) <= UI_SNAPSHOT_FIELD_END(dstar_gps),
               "the scan-list position records (lcn_on_air_row..lcn_back_retry_row) must ride the range that carries "
               "the list");
/* The per-row name store is a second heap allocation with the same hazard, and it sits
 * beside the tail so one pair of bounds covers both. */
_Static_assert(offsetof(dsd_state, trunk_lcn_name) >= UI_SNAPSHOT_FIELD_END(trunk_lcn_freq),
               "trunk_lcn_name must sit after the dibit_buf..trunk_lcn_freq copy range");
_Static_assert(UI_SNAPSHOT_FIELD_END(trunk_lcn_name_capacity) <= offsetof(dsd_state, audio_out_idx),
               "trunk_lcn_name must sit before the audio_out_idx..lastsample copy range");
/* The per-row avoid store is a third heap allocation with the same hazard. */
_Static_assert(offsetof(dsd_state, trunk_lcn_avoid) >= UI_SNAPSHOT_FIELD_END(trunk_lcn_freq),
               "trunk_lcn_avoid must sit after the dibit_buf..trunk_lcn_freq copy range");
_Static_assert(UI_SNAPSHOT_FIELD_END(trunk_lcn_avoid_capacity) <= offsetof(dsd_state, audio_out_idx),
               "trunk_lcn_avoid must sit before the audio_out_idx..lastsample copy range");
/* The per-row key store is a fourth heap allocation with the same hazard, and the scan
 * key swap state beside it is deliberately never deep-copied (key material). */
_Static_assert(offsetof(dsd_state, trunk_lcn_keys) >= UI_SNAPSHOT_FIELD_END(trunk_lcn_freq),
               "trunk_lcn_keys must sit after the dibit_buf..trunk_lcn_freq copy range");
_Static_assert(UI_SNAPSHOT_FIELD_END(scan_keys_active_set) <= offsetof(dsd_state, audio_out_idx),
               "trunk_lcn_keys..scan_keys_active_set must sit before the audio_out_idx..lastsample copy range");
/* The published trunk-scan avoid list (issue #672) is a fifth heap allocation with the same hazard. */
_Static_assert(offsetof(dsd_state, trunk_scan_avoids) >= UI_SNAPSHOT_FIELD_END(trunk_lcn_freq),
               "trunk_scan_avoids must sit after the dibit_buf..trunk_lcn_freq copy range");
_Static_assert(UI_SNAPSHOT_FIELD_END(trunk_scan_avoid_capacity) <= offsetof(dsd_state, audio_out_idx),
               "trunk_scan_avoids must sit before the audio_out_idx..lastsample copy range");
/* The trunk-scan entry reasons (issue #644) are a sixth heap allocation with the same hazard. */
_Static_assert(offsetof(dsd_state, trunk_scan_entry_reasons) >= UI_SNAPSHOT_FIELD_END(trunk_lcn_freq),
               "trunk_scan_entry_reasons must sit after the dibit_buf..trunk_lcn_freq copy range");
_Static_assert(UI_SNAPSHOT_FIELD_END(trunk_scan_entry_reason_capacity) <= offsetof(dsd_state, audio_out_idx),
               "trunk_scan_entry_reasons must sit before the audio_out_idx..lastsample copy range");
/* The trunk-scan publication and the scan hold/avoid scalars are plain inline bytes, so
 * unlike the stores above they want to be inside a copy range -- left out of one they
 * would silently never reach the UI. */
_Static_assert(offsetof(dsd_state, trunk_scan_active_id) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(scan_row_scope_seq) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "trunk_scan_active_id..scan_row_scope_seq must ride the vertex_ks_count..ui_msg range");
/* The toast's sequence (discussion #748) rides it beside the toast. */
_Static_assert(offsetof(dsd_state, ui_msg_seq) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(ui_msg_seq) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "ui_msg_seq must ride the vertex_ks_count..ui_msg range");
/* The avoid stores' identities, revisions and exact count (issue #672) ride the same range: a frontend keys its avoid
 * list on them. */
_Static_assert(offsetof(dsd_state, state_instance) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(trunk_scan_avoids_ok) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "state_instance..trunk_scan_avoids_ok must ride the vertex_ks_count..ui_msg range");
/* scan_avoids_complete rides it as well, and ui_snapshot_copy_render_state() lowers it after that range is copied. */
_Static_assert(offsetof(dsd_state, scan_avoids_complete) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(scan_avoids_complete) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "scan_avoids_complete must ride the vertex_ks_count..ui_msg range");
/* The -Y pause flags and operator_tuned (issue #671) sit beside the scan hold, inside that range: every frontend's scan
 * state reads them. */
_Static_assert(offsetof(dsd_state, lcn_scan_paused) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(lcn_scan_resume_pending) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq)
                   && offsetof(dsd_state, operator_tuned) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(operator_tuned) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq)
                   && offsetof(dsd_state, lcn_scan_entry_seq) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(lcn_scan_entry_seq) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq),
               "lcn_scan_paused, lcn_scan_resume_pending, lcn_scan_entry_seq and operator_tuned must ride the "
               "vertex_ks_count..ui_msg range");
/* So does the tuning generation (issue #903): the Talkgroups screen names no system once the tuning moved. */
_Static_assert(offsetof(dsd_state, tuning_gen) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(run_tuning_gen) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq)
                   && offsetof(dsd_state, operator_tune_gen) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(operator_tune_gen) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq),
               "tuning_gen, run_tuning_gen and operator_tune_gen must ride the vertex_ks_count..ui_msg range");
/* The entry holds (issue #644) sit beside the holds they mark, inside that range: every frontend's scan state and the
 * terminal's hold field read them. */
_Static_assert(offsetof(dsd_state, lcn_scan_entry_hold) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(lcn_scan_entry_hold) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq)
                   && offsetof(dsd_state, trunk_scan_entry_hold) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(trunk_scan_entry_hold) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq),
               "lcn_scan_entry_hold and trunk_scan_entry_hold must ride the vertex_ks_count..ui_msg range");
_Static_assert(offsetof(dsd_state, trunk_scan_paused) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(trunk_scan_paused) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq),
               "trunk_scan_paused must ride the vertex_ks_count..ui_msg range");
/* The trunk-scan lists (issue #697): the inline table, the list on air and every list holding its target, the rotation
 * counts and the distinct targets per set of lists every frontend's list readout and toggle rows read. */
_Static_assert(offsetof(dsd_state, trunk_scan_list_count) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(trunk_scan_lists) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq)
                   && offsetof(dsd_state, trunk_scan_membership_counts) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(trunk_scan_membership_counts) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq)
                   && offsetof(dsd_state, trunk_scan_active_list) >= offsetof(dsd_state, trunk_scan_active_id)
                   && offsetof(dsd_state, trunk_scan_active_list_off) >= offsetof(dsd_state, trunk_scan_active_id)
                   && offsetof(dsd_state, trunk_scan_active_lists) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(trunk_scan_active_lists) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq)
                   && offsetof(dsd_state, trunk_scan_rotation_ordinal) >= offsetof(dsd_state, trunk_scan_active_id)
                   && offsetof(dsd_state, trunk_scan_rotation_count) >= offsetof(dsd_state, trunk_scan_active_id)
                   && UI_SNAPSHOT_FIELD_END(trunk_scan_lists_seq) <= UI_SNAPSHOT_FIELD_END(scan_row_scope_seq),
               "the trunk-scan list publication must ride the vertex_ks_count..ui_msg range");
/* Voice-gated scan memory and the per-visit cap bookkeeping beside it ride the same range so the
 * status line sees the phase and the Scan Timing row sees the cap. */
_Static_assert(offsetof(dsd_state, scan_voice_gate_arrive_m) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(scan_visit_rearm_pending) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "scan_voice_gate_*/scan_visit_* must ride the vertex_ks_count..ui_msg range");
/* The scan timing publication is plain inline bytes beside the voice-gate memory, so like
 * them it has to be inside a copy range -- left out of one it would silently never reach
 * the UI. */
_Static_assert(offsetof(dsd_state, scan_timing) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(scan_timing) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "scan_timing must ride the vertex_ks_count..ui_msg range");
/* The received-tone publication (issue #522) reaches every frontend through the same range;
 * the detector state behind it stays in its state_ext slot, which is never copied. */
_Static_assert(offsetof(dsd_state, analog_rx) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(analog_rx) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "analog_rx must ride the vertex_ks_count..ui_msg range");
/* The dynamic squelch's status (issue #518 follow-up), the PCM noise squelch's state among it (issue #628), the EDACS
 * analog call bit (issue #625) and the answer to the last tagged squelch request (issue #899), reaches the frontends the
 * same way. */
_Static_assert(offsetof(dsd_state, squelch_auto_active) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(squelch_request_applied) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "the squelch_* status must ride the vertex_ks_count..ui_msg range");
/* The TETRA publication reaches every frontend through the same range; the decoder state behind it stays in its
 * state_ext slot, which is never copied. */
_Static_assert(offsetof(dsd_state, tetra_pub) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(tetra_pub) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "tetra_pub must ride the vertex_ks_count..ui_msg range");
_Static_assert(offsetof(dsd_state, rx_id) >= offsetof(dsd_state, vertex_ks_count)
                   && UI_SNAPSHOT_FIELD_END(rx_id) <= UI_SNAPSHOT_FIELD_END(ui_msg),
               "rx_id must ride the vertex_ks_count..ui_msg range");
/* Decoder bookkeeping the P25 watchdog's retunes write, which no frontend renders: it stays out of the copy. */
_Static_assert(offsetof(dsd_state, rx_id_trunk_tune_pending) >= UI_SNAPSHOT_FIELD_END(ui_msg),
               "rx_id_trunk_tune_pending must stay outside every snapshot copy range");

/* The Hytera OTA key and its presence flag are session key material no frontend renders: outside every range
 * ui_snapshot_copy_render_state() copies, so no snapshot holds either. */
#define UI_SNAPSHOT_OUTSIDE(field, first, last)                                                                        \
    (UI_SNAPSHOT_FIELD_END(field) <= offsetof(dsd_state, first)                                                        \
     || offsetof(dsd_state, field) >= UI_SNAPSHOT_FIELD_END(last))
#define UI_SNAPSHOT_OUTSIDE_ALL(field)                                                                                 \
    (UI_SNAPSHOT_OUTSIDE(field, dibit_buf, trunk_lcn_freq) && UI_SNAPSHOT_OUTSIDE(field, audio_out_idx, lastsample)    \
     && UI_SNAPSHOT_OUTSIDE(field, err_str, optind) && UI_SNAPSHOT_OUTSIDE(field, config_autosave_enabled, last_dibit) \
     && UI_SNAPSHOT_OUTSIDE(field, input_sample_buffer, directmode)                                                    \
     && UI_SNAPSHOT_OUTSIDE(field, dmr_alias_format, DMRvcR)                                                           \
     && UI_SNAPSHOT_OUTSIDE(field, octet_counter, p25_p2_audio_allowed)                                                \
     && UI_SNAPSHOT_OUTSIDE(field, p25_p2_active_slot, dstar_gps)                                                      \
     && UI_SNAPSHOT_OUTSIDE(field, m17_pbc_ct, straight_frame_step)                                                    \
     && UI_SNAPSHOT_OUTSIDE(field, vertex_ks_count, ui_msg))
_Static_assert(UI_SNAPSHOT_OUTSIDE_ALL(dmr_hytera_ota_key) && UI_SNAPSHOT_OUTSIDE_ALL(dmr_hytera_ota_key_present),
               "the Hytera OTA key must stay outside every snapshot copy range");
/* So is the key stream of an NXDN DES or AES call. */
_Static_assert(UI_SNAPSHOT_OUTSIDE_ALL(nxdn_session),
               "the NXDN cipher session must stay outside every snapshot copy range");

/* The embedded trunk_lcn_freq[] is a plain array copied by the byte ranges
 * above; the scan-list heap tail past it needs an explicit deep copy.
 * Runs after the range that carries lcn_freq_count/lcn_freq_roll so dst is
 * never left claiming more entries than its tail holds: on reserve failure the
 * count is clamped back to the embedded slots and the roll restarted, and -1
 * says the copy is short. */
static int
ui_snapshot_copy_trunk_lcn_freq_ext(dsd_state* dst, const dsd_state* src) {
    const int count = src->lcn_freq_count > 0 ? src->lcn_freq_count : 0;
    /* A protocol writer can shrink lcn_freq_count without touching lcn_freq_roll, so the
     * roll copied by the byte range above may point past the list the snapshot publishes.
     * Consumers index the list by roll, so make the pair consistent here. */
    if (dst->lcn_freq_roll > count) {
        dst->lcn_freq_roll = 0;
    }
    if (count <= DSD_TRUNK_LCN_EMBEDDED) {
        return 0;
    }
    const size_t ext_count = (size_t)count - (size_t)DSD_TRUNK_LCN_EMBEDDED;
    if (dsd_state_trunk_lcn_reserve(dst, (size_t)count) != 0) {
        dst->lcn_freq_count = DSD_TRUNK_LCN_EMBEDDED;
        dst->lcn_freq_roll = 0;
        return -1;
    }
    DSD_MEMCPY(dst->trunk_lcn_freq_ext, src->trunk_lcn_freq_ext, ext_count * sizeof(dst->trunk_lcn_freq_ext[0]));
    return 0;
}

/* The optional per-row names are a separate heap allocation and need their own deep copy.
 * Runs after the tail copy above so it reads the clamped lcn_freq_count and never publishes
 * a name for a row the snapshot does not carry; the store is shorter than the list whenever
 * only the leading rows were named, so the source capacity bounds it too. Returns -1 when
 * a failed reserve left the snapshot without names the source has. */
static int
ui_snapshot_copy_trunk_lcn_name(dsd_state* dst, const dsd_state* src) {
    const int count = dst->lcn_freq_count > 0 ? dst->lcn_freq_count : 0;
    size_t copy_count = (size_t)count;
    if (copy_count > src->trunk_lcn_name_capacity) {
        copy_count = src->trunk_lcn_name_capacity;
    }
    /* Nothing to publish: drop dst's store rather than leaving it, so a map the operator
     * cleared does not keep showing the names it used to have. */
    if (src->trunk_lcn_name == NULL || copy_count == 0) {
        dsd_state_trunk_lcn_name_free(dst);
        return 0;
    }
    if (dsd_state_trunk_lcn_name_reserve(dst, copy_count) != 0) {
        dsd_state_trunk_lcn_name_free(dst);
        return -1;
    }
    DSD_MEMCPY(dst->trunk_lcn_name, src->trunk_lcn_name, copy_count * sizeof(dst->trunk_lcn_name[0]));
    /* dst keeps whatever capacity a longer previous map grew it to, so clear the entries
     * past the copy: a reader that walks the store by capacity would otherwise find the
     * old map's names sitting past the end of the new one. */
    if (dst->trunk_lcn_name_capacity > copy_count) {
        DSD_MEMSET(dst->trunk_lcn_name[copy_count], 0,
                   (dst->trunk_lcn_name_capacity - copy_count) * sizeof(dst->trunk_lcn_name[0]));
    }
    return 0;
}

/* The session avoid flags are the third heap store beside the scan list. Same shape as the
 * name copy: bounded by the clamped count and the source capacity, dropped outright when
 * the source has none so a cleared map does not keep its old avoids in the snapshot. */
static int
ui_snapshot_copy_trunk_lcn_avoid(dsd_state* dst, const dsd_state* src) {
    const int count = dst->lcn_freq_count > 0 ? dst->lcn_freq_count : 0;
    size_t copy_count = (size_t)count;
    if (copy_count > src->trunk_lcn_avoid_capacity) {
        copy_count = src->trunk_lcn_avoid_capacity;
    }
    if (src->trunk_lcn_avoid == NULL || copy_count == 0) {
        dsd_state_trunk_lcn_avoid_free(dst);
        return 0;
    }
    if (dsd_state_trunk_lcn_avoid_reserve(dst, copy_count) != 0) {
        dsd_state_trunk_lcn_avoid_free(dst);
        return -1;
    }
    DSD_MEMCPY(dst->trunk_lcn_avoid, src->trunk_lcn_avoid, copy_count);
    if (dst->trunk_lcn_avoid_capacity > copy_count) {
        DSD_MEMSET(dst->trunk_lcn_avoid + copy_count, 0, dst->trunk_lcn_avoid_capacity - copy_count);
    }
    return 0;
}

/* The published trunk-scan avoid list changes only with trunk_scan_avoid_rev or a new state instance, so it is copied
 * only then, or while the copy held is not whole, into the destination's own store: a snapshot never aliases the
 * decoder's buffer, and a failed reserve leaves the copy empty rather than stale and returns -1. A skipped copy
 * returns 0: the store it keeps is whole. */
static int
ui_snapshot_copy_trunk_scan_avoids(dsd_state* dst, ui_snapshot_store_mark* mark, const dsd_state* src,
                                   uint8_t src_valid) {
    if (ui_snapshot_mark_current(mark, src->state_instance, src->trunk_scan_avoid_rev)) {
        return 0;
    }
    const int rc = dsd_state_trunk_scan_avoids_set(dst, src->trunk_scan_avoids, src->trunk_scan_avoid_count);
    ui_snapshot_mark_set(mark, src->state_instance, src->trunk_scan_avoid_rev, src_valid && rc == 0);
    return rc;
}

/* The published trunk-scan entry reasons (issue #644) change only with trunk_scan_entry_rev or a new state instance,
 * so they are copied as the avoid list is: only then, or while the copy held is not whole. */
static int
ui_snapshot_copy_trunk_scan_entry_reasons(dsd_state* dst, ui_snapshot_store_mark* mark, const dsd_state* src,
                                          uint8_t src_valid) {
    if (ui_snapshot_mark_current(mark, src->state_instance, src->trunk_scan_entry_rev)) {
        return 0;
    }
    const int rc =
        dsd_state_trunk_scan_entry_reasons_set(dst, src->trunk_scan_entry_reasons, src->trunk_scan_entry_reason_count);
    ui_snapshot_mark_set(mark, src->state_instance, src->trunk_scan_entry_rev, src_valid && rc == 0);
    return rc;
}

/* The scan-list stores beside the list (issue #672 B2): a copy that comes out short -- here, or at the hop before --
 * is marked not whole, so the snapshot's scan_avoids_complete says so instead of a short avoid list passing as whole. */
static void
ui_snapshot_copy_scan_lists(dsd_state* dst, ui_snapshot_marks* marks, const dsd_state* src,
                            const ui_snapshot_marks* src_marks) {
    const int tail_ok = ui_snapshot_copy_trunk_lcn_freq_ext(dst, src) == 0;
    const int names_ok = ui_snapshot_copy_trunk_lcn_name(dst, src) == 0;
    const int flags_ok = ui_snapshot_copy_trunk_lcn_avoid(dst, src) == 0;
    marks->lcn_valid = (src_marks->lcn_valid && tail_ok && names_ok && flags_ok) ? 1U : 0U;
    (void)ui_snapshot_copy_trunk_scan_avoids(dst, &marks->trunk_scan_avoids, src, src_marks->trunk_scan_avoids.valid);
    (void)ui_snapshot_copy_trunk_scan_entry_reasons(dst, &marks->trunk_scan_entry_reasons, src,
                                                    src_marks->trunk_scan_entry_reasons.valid);
}

/* The unit activity ring (<dsd-neo/core/unit_activity.h>), copied incrementally into the snapshot's own ring. A source
 * whose own copy failed is not copied on: the destination keeps the rows it holds, so a reader's cursor neither skips
 * nor goes back, and both copies are retried (the published one at the next publication, the consumer's at its next
 * read). */
static void
ui_snapshot_copy_unit_activity(dsd_state* dst, ui_snapshot_marks* marks, const dsd_state* src,
                               const ui_snapshot_marks* src_marks) {
    if (!src_marks->unit_activity_valid) {
        marks->unit_activity_valid = 0U;
        return;
    }
    marks->unit_activity_valid = dsd_unit_activity_copy_snapshot(dst, src) == 0 ? 1U : 0U;
}

static int
ui_snapshot_marks_whole(const ui_snapshot_marks* marks) {
    return marks->lcn_valid && marks->unit_activity_valid && marks->chan_map.valid && marks->trunk_scan_avoids.valid
           && marks->trunk_scan_entry_reasons.valid;
}

/* @p marks records what @p dst holds; @p src_marks what @p src holds (k_live_marks for the decoder's own state). */
static void
ui_snapshot_copy_render_state(dsd_state* dst, ui_snapshot_marks* marks, const dsd_state* src,
                              const ui_snapshot_marks* src_marks) {
    UI_SNAPSHOT_COPY_RANGE(dst, src, dibit_buf, trunk_lcn_freq);
    (void)ui_snapshot_copy_trunk_chan_map(dst, &marks->chan_map, src, src_marks->chan_map.valid);
    dst->keyloader = src->keyloader;
    DSD_MEMCPY(dst->key_profile_ref, src->key_profile_ref, sizeof(dst->key_profile_ref));
    dst->key_profile_ref[sizeof(dst->key_profile_ref) - 1U] = '\0';
    (void)dsd_tg_policy_copy_snapshot(dst, src);
    (void)dsd_source_alias_copy_snapshot(dst, src);
    ui_snapshot_copy_unit_activity(dst, marks, src, src_marks);

    UI_SNAPSHOT_COPY_RANGE(dst, src, audio_out_idx, lastsample);
    UI_SNAPSHOT_COPY_RANGE(dst, src, err_str, optind);
    /* Decoder-owned argv is private, and may outlive neither session nor playback. */
    dst->cli_argc_effective = 0;
    dst->cli_argv = NULL;
    UI_SNAPSHOT_COPY_RANGE(dst, src, config_autosave_enabled, last_dibit);

    UI_SNAPSHOT_COPY_RANGE(dst, src, input_sample_buffer, directmode);
    UI_SNAPSHOT_COPY_RANGE(dst, src, dmr_alias_format, DMRvcR);
    UI_SNAPSHOT_COPY_RANGE(dst, src, octet_counter, p25_p2_audio_allowed);
    UI_SNAPSHOT_COPY_RANGE(dst, src, p25_p2_active_slot, dstar_gps);
    ui_snapshot_copy_scan_lists(dst, marks, src, src_marks);
    UI_SNAPSHOT_COPY_RANGE(dst, src, m17_pbc_ct, straight_frame_step);
    UI_SNAPSHOT_COPY_RANGE(dst, src, vertex_ks_count, ui_msg);
    /* The symbol rate the copied samplesPerSymbol and symbolCenter stand for: it sits past the ranges, with the
     * decoder's other bookkeeping, and a snapshot's configured settings (dsd_app_snapshot_configured_mode()) carry
     * it with the pair. */
    dst->symbol_timing_symbol_rate_hz = src->symbol_timing_symbol_rate_hz;
    /* The range carried the source's flag (1 on a live state); a copy here that came out short takes it down, and a
     * later whole copy of a whole source puts it back. */
    dst->scan_avoids_complete =
        (src->scan_avoids_complete && marks->lcn_valid && marks->trunk_scan_avoids.valid) ? 1U : 0U;
}

/* The key material the copied ranges carry: the scalar and AES keys (as dsd_key_state_secure_wipe() wipes them on the
 * live state, the keyring, the TETRA air keys and the Hytera OTA key aside, which no range copies), the talkgroup
 * autoload's copies of them, the CSI key, the TYT Basic key, and the NXDN/dPMR working register (nxdn_payload_mi)
 * unless it holds an IV received over the air (nxdn_iv_on_air): a scrambled call loads it from the key (R) and runs the
 * scrambler on from there. */
static void
ui_snapshot_wipe_key_copies(dsd_state* snap) {
    DSD_SECURE_ZERO(snap->scalar_key_present, sizeof snap->scalar_key_present);
    snap->basic_key_present = 0;
    DSD_SECURE_ZERO(&snap->K, sizeof snap->K);
    DSD_SECURE_ZERO(&snap->K1, sizeof snap->K1);
    DSD_SECURE_ZERO(&snap->K2, sizeof snap->K2);
    DSD_SECURE_ZERO(&snap->K3, sizeof snap->K3);
    DSD_SECURE_ZERO(&snap->K4, sizeof snap->K4);
    DSD_SECURE_ZERO(&snap->R, sizeof snap->R);
    DSD_SECURE_ZERO(&snap->RR, sizeof snap->RR);
    DSD_SECURE_ZERO(&snap->H, sizeof snap->H);
    DSD_SECURE_ZERO(&snap->dmr_tg_autoload, sizeof snap->dmr_tg_autoload);
    DSD_SECURE_ZERO(snap->A1, sizeof snap->A1);
    DSD_SECURE_ZERO(snap->A2, sizeof snap->A2);
    DSD_SECURE_ZERO(snap->A3, sizeof snap->A3);
    DSD_SECURE_ZERO(snap->A4, sizeof snap->A4);
    DSD_SECURE_ZERO(snap->aes_key, sizeof snap->aes_key);
    DSD_SECURE_ZERO(snap->csi_ee_key, sizeof snap->csi_ee_key);
    DSD_SECURE_ZERO(&snap->tyt_bp_key, sizeof snap->tyt_bp_key);
    if (snap->nxdn_iv_on_air == 0U) {
        DSD_SECURE_ZERO(&snap->nxdn_payload_mi, sizeof snap->nxdn_payload_mi);
    }
}

static void
ensure_mu_init(void) {
    if (atomic_load(&g_mu_state) == 2) {
        return;
    }
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_mu_state, &expected, 1)) {
        (void)dsd_mutex_init(&g_mu);
        atomic_store(&g_mu_state, 2);
        return;
    }
    while (atomic_load(&g_mu_state) != 2) {
        dsd_thread_yield();
    }
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_app_snapshot_test_reset_event_history_copy_counts(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    DSD_MEMSET(&g_eh_copy_counts, 0, sizeof(g_eh_copy_counts));
    dsd_mutex_unlock(&g_mu);
}

void
dsd_app_snapshot_test_get_event_history_copy_counts(dsd_app_snapshot_event_history_copy_counts* counts) {
    if (counts == NULL) {
        return;
    }
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    *counts = g_eh_copy_counts;
    dsd_mutex_unlock(&g_mu);
}

void
dsd_app_snapshot_test_reset_dmr_t3_copy_counts(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    DSD_MEMSET(&g_dmr_t3_copy_counts, 0, sizeof(g_dmr_t3_copy_counts));
    dsd_mutex_unlock(&g_mu);
}

void
dsd_app_snapshot_test_get_dmr_t3_copy_counts(dsd_app_snapshot_dmr_t3_copy_counts* counts) {
    if (counts == NULL) {
        return;
    }
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    *counts = g_dmr_t3_copy_counts;
    dsd_mutex_unlock(&g_mu);
}

int
dsd_app_snapshot_test_consumer_needs_retry(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    const int retry = g_consume_needs_retry;
    dsd_mutex_unlock(&g_mu);
    return retry;
}
#endif

/* Whether the ring the decoder holds is another ring than the one the published copy came from. A restarted decoder's
 * ring can be allocated at the freed ring's address and reach the revision the copy holds, so the pointer and the
 * per-slot revision alone would skip the copy and keep the previous session's rows: the ring's identity
 * (Event_History_I::instance, drawn per initState()) is part of the key. */
static int
ui_snapshot_eh_ring_replaced(const Event_History_I* source) {
    return g_pub_eh_source != source || g_pub_eh[0].instance != source[0].instance
           || g_pub_eh[1].instance != source[1].instance;
}

/* A P25 live position of another reception than the decoder's now (a retune, another system named, a change of P25
 * phase) is not published. Only here, on the copy from the live state: the counters behind the reception generation
 * (rx_tune_seq, rx_phase_seq) are in no copy range, so a snapshot cannot tell its own, and the consumer copies what was
 * published. */
static void
ui_snapshot_drop_stale_positions(dsd_state* snap, const dsd_state* live) {
    const uint64_t rx_gen = dsd_state_reception_generation(live);
    for (size_t slot = 0; slot < 2U; slot++) {
        if (snap->p25_live_position[slot].rx_gen != rx_gen) {
            dsd_p25_live_position_clear(&snap->p25_live_position[slot]);
        }
    }
}

static void
ui_snapshot_publish(const dsd_state* state) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    ui_snapshot_copy_render_state(&g_pub, &g_pub_marks, state, &k_live_marks);
    ui_snapshot_drop_stale_positions(&g_pub, state);
    dsd_scan_mode_copy_snapshot(&g_pub, state);
    (void)dsd_user_config_copy_retained_input(&g_pub, state); /* a failure marks the snapshot unsavable */
    ui_snapshot_copy_trunk_cc_candidates(&g_pub, state, &g_pub_cc_candidates);
    UI_SNAPSHOT_COUNT_DMR_T3_SOURCE_COPY(dsd_app_dmr_t3_view_publish(&g_pub_dmr_t3, &g_pub_dmr_t3_mark, state));
    dsd_app_dmr_t3_view_attach(&g_pub, &g_pub_dmr_t3);
    // Clone canonical calls, recent activity, and history under the core transaction lock.
    if (state->event_history_s != NULL) {
        const int force_copy = !g_have || !g_pub_eh_present || ui_snapshot_eh_ring_replaced(state->event_history_s);
        uint8_t copied[2] = {0U, 0U};
        (void)dsd_event_state_copy_snapshot_incremental(&g_pub, state, g_pub_eh, g_pub_eh_source_revision, force_copy,
                                                        copied);
        for (size_t slot = 0; slot < 2U; slot++) {
            if (copied[slot]) {
                g_pub_eh_source_revision[slot] = g_pub_eh[slot].revision;
                g_pub_eh_seq[slot]++;
                UI_SNAPSHOT_COUNT_SOURCE_COPY(slot);
            }
        }
        g_pub_eh_source = state->event_history_s;
        g_pub_eh_present = 1;
        g_pub.event_history_s = g_pub_eh;
    } else {
        (void)dsd_call_state_copy_to_state(&g_pub, state);
        g_pub_eh_source = NULL;
        g_pub_eh_present = 0;
        g_pub.event_history_s = NULL;
    }
    dsd_app_position_ring_publish(&g_pub_pos, state);
    g_have = 1;
    g_pub_seq++;
    dsd_mutex_unlock(&g_mu);
    /* Outside this module's lock on purpose: the notification publisher takes its own,
       and nesting the two would put a lock-order edge between the snapshot path and a
       JNI poll. */
    dsd_app_notification_publish_state(state);
    dsd_app_telemetry_notify_state(state);
}

void
dsd_app_telemetry_publish_snapshot(const dsd_state* state) {
    if (!state) {
        return;
    }
    /* The P25 watchdog's tick writes the decoder state (calls, tuned frequencies, site tables, CC candidates) under the
       tick guard on its own thread, so every read of the live state here -- the copy, the notification and the
       observers -- holds it too, or a frontend renders a half-written tick. A tick in progress puts the publication off
       rather than stall the decoder for the rest of it (an RTL tune, a rigctl round trip): the next publish retries. */
    const dsd_app_publish_guard guard = dsd_app_publish_guard_try();
    if (guard == DSD_APP_PUBLISH_GUARD_BUSY) {
        atomic_store(&g_pub_pending, 1);
        return;
    }
    atomic_store(&g_pub_pending, 0);
    ui_snapshot_publish(state);
    dsd_app_publish_guard_leave(guard);
}

int
dsd_app_telemetry_snapshot_pending(void) {
    return atomic_load(&g_pub_pending);
}

void
dsd_app_snapshot_wipe_keys(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    ui_snapshot_wipe_key_copies(&g_pub);
    /* The consumer's buffer is read without the lock on its own thread (snapshot.h), so that thread wipes it, at its
       next read, which then copies the published state again. */
    g_consume_wipe_keys = 1;
    g_consume_needs_retry = 1;
    dsd_mutex_unlock(&g_mu);
}

void
dsd_app_snapshot_consumer_withhold_keys(int withhold) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    g_consume_keys_withheld = withhold != 0;
    if (g_consume_keys_withheld) {
        ui_snapshot_wipe_key_copies(&g_consume);
    }
    g_consume_needs_retry = 1;
    dsd_mutex_unlock(&g_mu);
}

void
dsd_app_snapshot_consumer_wipe_keys(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    ui_snapshot_wipe_key_copies(&g_consume);
    g_consume_wipe_keys = 0;
    g_consume_needs_retry = 1;
    dsd_mutex_unlock(&g_mu);
}

const dsd_state*
dsd_app_get_latest_snapshot(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    if (g_consume_wipe_keys) {
        ui_snapshot_wipe_key_copies(&g_consume);
        g_consume_wipe_keys = 0;
    }
    if (!g_have) {
        dsd_mutex_unlock(&g_mu);
        return NULL;
    }
    if (g_consume_seq != g_pub_seq || g_consume_needs_retry) {
        ui_snapshot_copy_render_state(&g_consume, &g_consume_marks, &g_pub, &g_pub_marks);
        dsd_scan_mode_copy_snapshot(&g_consume, &g_pub);
        const int retained_copied = dsd_user_config_copy_retained_input(&g_consume, &g_pub) == 0;
        ui_snapshot_copy_trunk_cc_candidates(&g_consume, &g_pub, &g_consume_cc_candidates);
        UI_SNAPSHOT_COUNT_DMR_T3_CONSUMER_COPY(dsd_app_dmr_t3_view_consume(&g_consume_dmr_t3, &g_pub_dmr_t3));
        dsd_app_dmr_t3_view_attach(&g_consume, &g_consume_dmr_t3);
        (void)dsd_call_state_copy_to_state(&g_consume, &g_pub);
        g_consume_seq = g_pub_seq;
        g_consume_needs_retry = !ui_snapshot_marks_whole(&g_consume_marks) || !retained_copied;
        if (g_consume_keys_withheld) {
            ui_snapshot_wipe_key_copies(&g_consume);
        }
    }
    // Deep copy event history only when the published history changed. g_pub_eh_seq counts this module's own copies
    // into g_pub_eh and never restarts, so unlike the decoder's revision it needs no ring identity beside it.
    if (g_pub.event_history_s != NULL) {
        for (size_t slot = 0; slot < 2U; slot++) {
            if (g_consume_eh_seq[slot] != g_pub_eh_seq[slot]) {
                DSD_MEMCPY(&g_consume_eh[slot], &g_pub_eh[slot], sizeof(Event_History_I));
                g_consume_eh_seq[slot] = g_pub_eh_seq[slot];
                UI_SNAPSHOT_COUNT_CONSUMER_COPY(slot);
            }
        }
        g_consume.event_history_s = g_consume_eh;
    } else {
        g_consume.event_history_s = NULL;
    }
    dsd_mutex_unlock(&g_mu);
    return &g_consume;
}

int
dsd_app_snapshot_history_ring_copy(int slot, Event_History_I* out, dsd_app_history_tap_cursor* cursor) {
    if (out == NULL || cursor == NULL || slot < 0 || slot > 1) {
        return -1;
    }
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    /* g_pub_eh only: the consumer's buffers and its per-slot sequence stay the frontend's own. */
    if (!g_have || g_pub.event_history_s == NULL) {
        dsd_mutex_unlock(&g_mu);
        return 0;
    }
    const Event_History_I* ring = &g_pub_eh[slot];
    if (cursor->read && cursor->instance == ring->instance && cursor->commit_rev == ring->commit_rev) {
        dsd_mutex_unlock(&g_mu);
        return 0;
    }
    DSD_MEMCPY(out, ring, sizeof(*out));
    cursor->instance = ring->instance;
    cursor->commit_rev = ring->commit_rev;
    cursor->read = 1;
    dsd_mutex_unlock(&g_mu);
    return 1;
}

int
dsd_app_snapshot_position_copy_since(uint64_t stream_id, uint64_t after_seq, dsd_position_fix* out, size_t cap,
                                     dsd_app_position_cursor* next) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    const int n = dsd_app_position_ring_read(&g_pub_pos, stream_id, after_seq, out, cap, next);
    dsd_mutex_unlock(&g_mu);
    return n;
}

#ifdef DSD_NEO_TEST_HOOKS
void
dsd_app_position_test_reset_copy_counts(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    dsd_app_position_ring_test_counts(NULL, 1);
    dsd_mutex_unlock(&g_mu);
}

void
dsd_app_position_test_get_copy_counts(dsd_app_position_copy_counts* counts) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    dsd_app_position_ring_test_counts(counts, 0);
    dsd_mutex_unlock(&g_mu);
}
#endif

void
dsd_app_snapshot_configured_mode(const dsd_opts* opts, const dsd_state* state, dsd_scan_settings* out) {
    dsd_scan_mode_configured(opts, state, out);
}
