// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Frontend → decoder app-command queue (bounded). */

#include <dsd-neo/app_control/analog_width_view.h>
#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/crc_policy_view.h>
#include <dsd-neo/app_control/history.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/receive_view.h>
#include <dsd-neo/app_control/recording_view.h>
#include <dsd-neo/app_control/rr_import_apply.h>
#include <dsd-neo/app_control/rtl_gain_view.h>
#include <dsd-neo/app_control/rx_tone_view.h>
#include <dsd-neo/app_control/scan_avoid_view.h>
#include <dsd-neo/app_control/scan_list_view.h>
#include <dsd-neo/app_control/scan_row_view.h>
#include <dsd-neo/app_control/shown_action.h>
#include <dsd-neo/app_control/squelch_view.h>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_input_switch.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/edacs_session.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/frontend_types.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/p25_patch_policy.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/tg_hold.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/real_if.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/signal_search.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/io/rigctl_client.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/nxdn/nxdn.h>
#include <dsd-neo/protocol/nxdn/nxdn_cc_hunt.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/tetra/tetra_trunk_sm.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/call_alert.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_load_guard.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/rigctl_passband.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/signal_search.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/stream_notice_hooks.h>
#include <dsd-neo/runtime/telemetry.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <dsd-neo/runtime/trunk_cc_candidates.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <errno.h>
#include <limits.h>
#include <sndfile.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "command_dispatch.h"
#include "command_files.h"
#include "commands_internal.h"
#include "dmr_channel_commands.h"
#include "key_commands.h"
#include "next_start_check.h"
#include "recording_view_internal.h"
#include "rr_apply_verdict.h"
#include "scan_avoid_view_internal.h"
#include "scan_list_results.h"
#include "scan_row_edit.h"
#include "services.h"
#include "snapshot_internal.h"

#define DSD_APP_CMD_Q_CAP 128

_Static_assert(sizeof(dsdneoUserConfig) <= sizeof(((struct dsd_app_command*)0)->data),
               "dsd_app_command payload too small for dsdneoUserConfig");
_Static_assert(sizeof(dsd_app_config_load_payload) <= sizeof(((struct dsd_app_command*)0)->data),
               "dsd_app_command payload too small for dsd_app_config_load_payload");
_Static_assert(sizeof(dsd_app_rr_apply_payload) <= sizeof(((struct dsd_app_command*)0)->data),
               "dsd_app_command payload too small for dsd_app_rr_apply_payload");
_Static_assert(sizeof(dsd_app_import_delete_payload) <= sizeof(((struct dsd_app_command*)0)->data),
               "dsd_app_command payload too small for dsd_app_import_delete_payload");
_Static_assert((int)DSD_APP_TG_ROW_EXACT == (int)DSD_TG_POLICY_ROW_EXACT
                   && (int)DSD_APP_TG_ROW_RANGE == (int)DSD_TG_POLICY_ROW_RANGE
                   && (int)DSD_APP_TG_ROW_PATTERN == (int)DSD_TG_POLICY_ROW_PATTERN,
               "talkgroup payload row kinds are the policy's");
_Static_assert(sizeof(((dsd_app_tg_row_payload*)0)->pattern) == sizeof(((dsd_tg_policy_row_key*)0)->pattern),
               "talkgroup payload pattern is a policy pattern");

static int cfg_note_put_backs_since(dsd_state* state, unsigned int* seen);

enum {
    UI_CMD_APPLY_UNHANDLED = 0,
    UI_CMD_APPLY_COMPLETED = 1,
    UI_CMD_APPLY_FAILED = 2,
    UI_CMD_APPLY_UNSUPPORTED = 3,
    UI_CMD_APPLY_INVALID_PAYLOAD = 4,
    UI_CMD_APPLY_RESTART_REQUIRED = 5,
};

static struct dsd_app_command g_q[DSD_APP_CMD_Q_CAP];
static size_t g_head = 0; // pop index
static int g_session_open = 0;
static uint64_t g_session_generation = 0;
static size_t g_tail = 0; // push index
static dsd_mutex_t g_mu;
static atomic_int g_mu_init = 0;
static atomic_int g_overflow = 0;
static atomic_int g_overflow_warn_gate = 0;
#ifdef DSD_NEO_TEST_HOOKS
/* Relaxed on purpose: observing this count must not publish the drain's writes
 * (a synchronizing counter would hide an unguarded store swap from TSan). */
static dsd_atomic_u64 g_test_policy_guard_waits;
/* The result of the last command the drain applied (UI_CMD_APPLY_*). Decoder thread only, as the drain is. */
static int g_test_last_result;
#endif
/* WP-D1: the last export completion is independent of transient decoder toasts.
 * Protected by g_mu; retained without a reader first having to arm publication. */
static dsd_app_tg_export_result g_tg_export_result;
/* The last DSD_APP_RESULT_HISTORY results, at sequence % DSD_APP_RESULT_HISTORY, for dsd_app_tg_export_results_since(). */
static dsd_app_tg_export_result g_tg_export_history[DSD_APP_RESULT_HISTORY];
_Static_assert(sizeof(g_tg_export_result.path) == sizeof(((dsd_opts*)0)->group_in_file),
               "retained export path must fit every accepted group-file path");

/* The last deletion of an import, answered, and whether one waits in the queue or runs. Protected by g_mu. */
static dsd_app_import_delete_result g_import_delete_result;
static int g_import_delete_waits;

/* 0 = uninitialized, 1 = initialization in flight, 2 = ready. The loser of the
 * first-call race must wait: taking a mutex another thread has not finished
 * initializing is undefined behavior. */
static void
ensure_mu_init(void) {
    if (atomic_load(&g_mu_init) == 2) {
        return;
    }
    int expected = 0;
    if (atomic_compare_exchange_strong(&g_mu_init, &expected, 1)) {
        (void)dsd_mutex_init(&g_mu);
        atomic_store(&g_mu_init, 2);
        return;
    }
    while (atomic_load(&g_mu_init) != 2) {
        dsd_thread_yield();
    }
}

uint64_t
dsd_app_command_session_generation(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    const uint64_t generation = g_session_open ? g_session_generation : 0;
    dsd_mutex_unlock(&g_mu);
    return generation;
}

int
dsd_app_tg_export_result_get(dsd_app_tg_export_result* out) {
    if (!out) {
        return 0;
    }
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    DSD_MEMCPY(out, &g_tg_export_result, sizeof(*out));
    dsd_mutex_unlock(&g_mu);
    return out->sequence != 0;
}

int
dsd_app_tg_export_results_since(uint64_t after_sequence, dsd_app_tg_export_result* out, int cap) {
    if (!out || cap <= 0) {
        return 0;
    }
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    const uint64_t newest = g_tg_export_result.sequence;
    uint64_t seq = after_sequence + 1U;
    if (newest >= (uint64_t)DSD_APP_RESULT_HISTORY && seq < newest - (uint64_t)DSD_APP_RESULT_HISTORY + 1U) {
        seq = newest - (uint64_t)DSD_APP_RESULT_HISTORY + 1U;
    }
    int n = 0;
    for (; seq != 0U && seq <= newest && n < cap; seq++) {
        const dsd_app_tg_export_result* r = &g_tg_export_history[seq % (uint64_t)DSD_APP_RESULT_HISTORY];
        if (r->sequence == seq) {
            DSD_MEMCPY(&out[n++], r, sizeof(*r));
        }
    }
    dsd_mutex_unlock(&g_mu);
    return n;
}

int
dsd_app_import_delete_result_get(dsd_app_import_delete_result* out) {
    if (!out) {
        return 0;
    }
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    *out = g_import_delete_result;
    dsd_mutex_unlock(&g_mu);
    return out->code != 0;
}

/* Answer the deletion @p cmd, which the next one may follow then. Every way a command leaves the queue comes here. */
static void
import_delete_answer_unlocked(const struct dsd_app_command* cmd, dsd_app_import_delete_code code, const char* text) {
    DSD_MEMCPY(&g_import_delete_result.request, cmd->data + offsetof(dsd_app_import_delete_payload, request),
               sizeof g_import_delete_result.request);
    g_import_delete_result.code = (int32_t)code;
    DSD_SNPRINTF(g_import_delete_result.text, sizeof g_import_delete_result.text, "%s", text);
    g_import_delete_waits = 0;
}

/* Answer @p cmd, which never ran, when it is a deletion. */
static void
import_delete_cancel_unlocked(const struct dsd_app_command* cmd) {
    if (cmd->id == DSD_APP_CMD_IMPORT_DELETE) {
        char text[DSD_APP_IMPORT_DELETE_TEXT_MAX];
        DSD_SNPRINTF(text, sizeof text, "The decoder dropped the request; %.18s was not deleted.",
                     (const char*)cmd->data + offsetof(dsd_app_import_delete_payload, name));
        import_delete_answer_unlocked(cmd, DSD_APP_IMPORT_DELETE_CANCELLED, text);
    }
}

static int ui_mode_tuning_commit_pending(void);

/* Called after dispatch, including envelope rejection, before erasing the queued
 * request. Publish only export fields; other command payloads may carry secrets. */
static void
tg_export_publish_result_unlocked(const struct dsd_app_command* cmd, int status, const dsd_state* state) {
    if (cmd->id != DSD_APP_CMD_TG_LIST_EXPORT) {
        return;
    }
    dsd_app_tg_export_result result = {0};
    const size_t context_offset = offsetof(dsd_app_tg_export_payload, policy_context);
    const size_t generation_offset = offsetof(dsd_app_tg_export_payload, policy_generation);
    const size_t path_offset = offsetof(dsd_app_tg_export_payload, path);
    if (cmd->n >= context_offset + sizeof result.policy_context) {
        DSD_MEMCPY(&result.policy_context, cmd->data + context_offset, sizeof result.policy_context);
    }
    if (cmd->n >= generation_offset + sizeof result.policy_generation) {
        DSD_MEMCPY(&result.policy_generation, cmd->data + generation_offset, sizeof result.policy_generation);
    }
    if (cmd->n > path_offset) {
        const char* path = (const char*)cmd->data + path_offset;
        const char* end = memchr(path, 0, cmd->n - path_offset);
        if (end && (size_t)(end - path) < sizeof result.path) {
            DSD_MEMCPY(result.path, path, (size_t)(end - path));
        }
    }
    result.success = status == UI_CMD_APPLY_COMPLETED;
    /* The tuning the export ran under (issue #903): moved since the run began, held by the operator, whose tunes mark
       the calls heard rather than move the generation, or a mode change still to settle on the front end, which moves
       it unless refused. An export that never ran ran under none. */
    result.tuning_moved = state == NULL || dsd_state_tuning_moved(state) || state->operator_tuned != 0U
                          || ui_mode_tuning_commit_pending();
    result.sequence = g_tg_export_result.sequence + 1U;
    // cppcheck-suppress knownConditionTrueFalse -- unsigned sequence wraps to zero at UINT64_MAX.
    if (result.sequence == 0) {
        result.sequence = 1;
    }
    g_tg_export_result = result;
    g_tg_export_history[result.sequence % (uint64_t)DSD_APP_RESULT_HISTORY] = result;
}

static void
tg_export_publish_result(const struct dsd_app_command* cmd, int status, const dsd_state* state) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    tg_export_publish_result_unlocked(cmd, status, state);
    dsd_mutex_unlock(&g_mu);
}

/* The id the recording view accounts command @p c under (issue #708): its own, which the view ignores unless it is a
   recording command, but a config apply's only when it carries a [recording] section, so a config that leaves
   recording alone leaves the view's command state alone. 0 for none. */
static int
recording_command_id(const struct dsd_app_command* c) {
    if (c->id != DSD_APP_CMD_CONFIG_APPLY) {
        return c->id;
    }
    int has_recording = 0;
    if (c->n >= sizeof(dsdneoUserConfig)) {
        DSD_MEMCPY(&has_recording, c->data + offsetof(dsdneoUserConfig, has_recording), sizeof has_recording);
    }
    return has_recording ? c->id : 0;
}

/* Whether the config apply being applied had its [recording] take effect (ui_cmd_handle_config_apply()); apply_cmd()
   clears it before every dispatch, so it never outlives one apply. Decoder thread only. */
static int g_config_recording_applied;

/* Whether the session's list owes its file a write (dsd_tg_policy_save_owed()), and when that is tried next, on the
   real-time clock: read by an input that waits (dsd_app_tg_save_due()), set on the decoder's thread. */
static atomic_int g_tg_save_owed;
static dsd_atomic_u64 g_tg_save_next_ms;

/* What a command with a retained result did, handed back along apply_cmd() for the drain to publish: scan_list for a
   DSD_APP_CMD_SCAN_LIST_SET (dsd_app_scan_list_set_code), dmr_channel for a DSD_APP_CMD_DMR_CHANNEL_SET
   (dsd_app_dmr_channel_set_code). Other commands leave both as apply_cmd() set them. refused is 1 for a command
   refused before its handler ran (ui_cmd_refuse()): a decryption request is then answered unavailable, and an export as
   one that never ran. */
typedef struct {
    int32_t scan_list;
    int32_t dmr_channel;
    int32_t refused;
} ui_cmd_result_codes;

void
dsd_app_command_session_set_open(int open) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    /* Lifecycle edges run on the decoder owner, serialized with command drain.
     * Admission and disposal share the producer lock: a racing late submission
     * is either erased here or rejected after the session closes. */
    while (g_head != g_tail) {
        tg_export_publish_result_unlocked(&g_q[g_head], UI_CMD_APPLY_FAILED, NULL);
        dsd_app_publish_decryption_result(&g_q[g_head], DSD_APP_KEY_CANCELLED);
        dsd_app_scan_list_publish_result(&g_q[g_head], DSD_APP_SCAN_LIST_SET_DROPPED, NULL);
        dsd_app_dmr_channel_publish_result(&g_q[g_head], DSD_APP_DMR_CHANNEL_SET_DROPPED, NULL);
        import_delete_cancel_unlocked(&g_q[g_head]);
        dsd_app_recording_command_resolved(recording_command_id(&g_q[g_head]), DSD_APP_RECORDING_COMMAND_DROPPED);
        dsd_managed_unreserve(g_q[g_head].files);
        DSD_SECURE_ZERO(&g_q[g_head], sizeof g_q[g_head]);
        g_head = (g_head + 1) % DSD_APP_CMD_Q_CAP;
    }
    if (open) {
        g_session_generation = g_session_generation == UINT64_MAX ? 1 : g_session_generation + 1;
        dsd_app_scan_list_note_session_open();
    }
    g_session_open = open != 0;
    atomic_store(&g_tg_save_owed, 0); /* what is owed when the session ends, the engine's clean-up makes up */
    atomic_store(&g_overflow_warn_gate, 0);
    dsd_mutex_unlock(&g_mu);
    dsd_managed_tidy();
}

// Dispatch commands via per-domain registries
static int
ui_cmd_dispatch(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    const struct dsd_app_command_reg* regs[] = {dsd_app_actions_audio,         dsd_app_actions_radio,
                                                dsd_app_actions_trunk,         dsd_app_actions_logging,
                                                dsd_app_actions_signal_search, NULL};
    for (int i = 0; regs[i] != NULL; ++i) {
        for (const struct dsd_app_command_reg* r = regs[i]; r && r->fn != NULL; ++r) {
            if (r->id == c->id) {
                return r->fn(opts, state, c);
            }
        }
    }
    return 0; // not handled
}

static inline int
q_is_full_unlocked(void) {
    return ((g_tail + 1) % DSD_APP_CMD_Q_CAP) == g_head;
}

static inline int
q_is_empty_unlocked(void) {
    return g_head == g_tail;
}

static const int k_ui_cmd_string_ids[] = {
    DSD_APP_CMD_EVENT_LOG_SET,
    DSD_APP_CMD_WAV_STATIC_OPEN,
    DSD_APP_CMD_WAV_RAW_OPEN,
    DSD_APP_CMD_DSP_OUT_SET,
    DSD_APP_CMD_SYMCAP_OPEN,
    DSD_APP_CMD_SYMBOL_IN_OPEN,
    DSD_APP_CMD_INPUT_WAV_SET,
    DSD_APP_CMD_INPUT_SYM_STREAM_SET,
    DSD_APP_CMD_PULSE_OUT_SET,
    DSD_APP_CMD_PULSE_IN_SET,
    DSD_APP_CMD_LRRP_SET_CUSTOM,
    DSD_APP_CMD_IMPORT_CHANNEL_MAP,
    DSD_APP_CMD_IMPORT_SRC_LIST,
    DSD_APP_CMD_IMPORT_GROUP_LIST,
    DSD_APP_CMD_IMPORT_KEYS_DEC,
    DSD_APP_CMD_IMPORT_KEYS_HEX,
    DSD_APP_CMD_KEY_TYT_AP_SET,
    DSD_APP_CMD_KEY_RETEVIS_RC2_SET,
    DSD_APP_CMD_KEY_TYT_EP_SET,
    DSD_APP_CMD_KEY_KEN_SCR_SET,
    DSD_APP_CMD_KEY_ANYTONE_BP_SET,
    DSD_APP_CMD_KEY_XOR_SET,
    DSD_APP_CMD_M17_USER_DATA_SET,
    DSD_APP_CMD_IMPORT_P25_BANDPLAN,
    DSD_APP_CMD_EXPORT_P25_BANDPLAN,
    DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD,
    DSD_APP_CMD_IMPORT_CHANNEL_MAP_RELOAD,
    DSD_APP_CMD_RTL_SET_DEV_SERIAL,
};

/* Setters where only the newest value matters, so a queued one may be overwritten
   in place rather than walked through. A list rather than a switch for the same
   reason k_ui_cmd_string_ids above is one: each entry costs a branch in a switch,
   and this set only grows.

   The last four are discrete choices rather than swept values, and are here on a
   narrower argument: a segmented control taken twice in a second should land on
   the second answer without the decoder rebuilding timing for the first one on
   the way. */
// Direct keys are deliberately absent: BASIC and RC4 update independent state,
// and even HEX can select different destinations by width. An ID-only overwrite
// would silently discard one requested key before its handler ever sees it.
static const int k_ui_cmd_coalescible_setter_ids[] = {
    DSD_APP_CMD_GAIN_SET,
    DSD_APP_CMD_AGAIN_SET,
    DSD_APP_CMD_INPUT_VOL_SET,
    DSD_APP_CMD_RTL_SET_FREQ,
    DSD_APP_CMD_MANUAL_TUNE,
    DSD_APP_CMD_RTL_SET_GAIN,
    DSD_APP_CMD_RTL_SET_PPM,
    DSD_APP_CMD_RTL_SET_BW,
    DSD_APP_CMD_RTL_SET_SQL_DB,
    DSD_APP_CMD_RTL_SET_SQL_SETTING,
    DSD_APP_CMD_RTL_SET_VOL_MULT,
    DSD_APP_CMD_HANGTIME_SET,
    DSD_APP_CMD_MOD_SET,
    DSD_APP_CMD_DECODE_MODE_SET,
    DSD_APP_CMD_TRUNK_SET,
    DSD_APP_CMD_SLOT_PREF_SET,
    DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET,
    DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET,
    DSD_APP_CMD_NFM_BANDWIDTH_SET,
    DSD_APP_CMD_AM_BANDWIDTH_SET,
};

static int
ui_cmd_is_coalescible_setter(int cmd_id) {
    for (size_t i = 0; i < sizeof k_ui_cmd_coalescible_setter_ids / sizeof k_ui_cmd_coalescible_setter_ids[0]; i++) {
        if (k_ui_cmd_coalescible_setter_ids[i] == cmd_id) {
            return 1;
        }
    }
    return 0;
}

static int
ui_cmd_is_string_payload_id(int cmd_id) {
    for (size_t i = 0; i < sizeof k_ui_cmd_string_ids / sizeof k_ui_cmd_string_ids[0]; i++) {
        if (k_ui_cmd_string_ids[i] == cmd_id) {
            return 1;
        }
    }
    return 0;
}

static struct dsd_app_command*
ui_cmd_find_pending_tail_unlocked(int cmd_id) {
    if (q_is_empty_unlocked()) {
        return NULL;
    }
    const size_t tail_idx = (g_tail + DSD_APP_CMD_Q_CAP - 1U) % DSD_APP_CMD_Q_CAP;
    return g_q[tail_idx].id == cmd_id ? &g_q[tail_idx] : NULL;
}

/* Whether a setter may overwrite the command queued at the tail (the same command). The squelch setting coalesces only
   with a request of the same mode: an AUTO request sets a margin and a LEVEL one a level that the other leaves alone,
   so replacing one with the other would drop what the first kept. */
static int
ui_cmd_coalesces_with(const struct dsd_app_command* pending, int cmd_id, const void* payload, size_t payload_sz) {
    if (!pending) {
        return 0;
    }
    if (cmd_id != DSD_APP_CMD_RTL_SET_SQL_SETTING) {
        return 1;
    }
    dsd_app_squelch_setting_payload queued;
    dsd_app_squelch_setting_payload next;
    if (!payload || pending->n != sizeof queued || payload_sz != sizeof next) {
        return 0;
    }
    DSD_MEMCPY(&queued, pending->data, sizeof queued);
    DSD_MEMCPY(&next, payload, sizeof next);
    return queued.mode == next.mode;
}

static void
ui_cmd_store_payload(struct dsd_app_command* c, int cmd_id, const void* payload, size_t payload_sz) {
    // Erase before overwrite, including coalescing to a shorter rejected payload.
    // Wiping all commands also covers legacy key setters and account credentials.
    DSD_SECURE_ZERO(c, sizeof(*c));
    size_t copy_sz = payload ? payload_sz : 0;
    if (copy_sz > sizeof c->data) {
        copy_sz = sizeof c->data;
    }
    c->id = cmd_id;
    c->n = copy_sz;
    c->payload_truncated = (payload_sz > copy_sz) ? 1U : 0U;
    if (copy_sz && payload) {
        DSD_MEMCPY(c->data, payload, copy_sz);
        if (c->payload_truncated && ui_cmd_is_string_payload_id(cmd_id)) {
            c->data[copy_sz - 1U] = '\0';
        }
    }
}

static void ui_set_toast(dsd_state* state, int ttl_s, const char* fmt, ...) DSD_ATTR_FORMAT(printf, 3, 4);

static void
ui_set_toast(dsd_state* state, int ttl_s, const char* fmt, ...) {
    if (!state || !fmt) {
        return;
    }
    if (ttl_s < 1) {
        ttl_s = 1;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)DSD_VSNPRINTF(state->ui_msg, sizeof state->ui_msg, fmt, ap);
    va_end(ap);
    dsd_state_toast_publish(state, dsd_realtime_time() + ttl_s);
}

/* A frequency in Hz as every tune toast names it: MHz to the Hz (issue #670). Returns @p out. */
static const char*
ui_toast_mhz(uint32_t hz, char* out, size_t out_size) {
    (void)dsd_freq_hz_mhz_text(hz, out, out_size);
    return out;
}

/* An input with fixed tuning (dsd_opts_input_has_fixed_tuning()) has no tuner a command can move: an I/Q replay plays
   the tuning its capture recorded and defers every other retune unseen (issue #575), and the program sending an I/Q
   stream picks its channel (issue #743). A tune, a tuner release or a rigctl peer asked of either would be reported as
   done and never land. Returns 1, with the input's reason toasted, while the input in force has fixed tuning; the
   caller fails the command. */
static int
ui_cmd_refuse_fixed_tuning(const dsd_opts* opts, dsd_state* state) {
    const char* why = svc_fixed_tuning_reason(opts);
    if (!why) {
        return 0;
    }
    ui_set_toast(state, 3, "%s", why);
    return 1;
}

/* A tuner control (gain, PPM, bias tee, device, the automatic ones) asked of an input with fixed tuning: a replay
   plays what was recorded and a stream's sending program runs the radio, so nothing here would apply it (issue #743).
   Returns 1, with the input's reason toasted (svc_fixed_tuner_reason()); the caller answers the command as
   unsupported. */
static int
ui_cmd_refuse_fixed_tuner_control(const dsd_opts* opts, dsd_state* state) {
    const char* why = svc_fixed_tuner_reason(opts);
    if (!why) {
        return 0;
    }
    ui_set_toast(state, 3, "%s", why);
    return 1;
}

static int
ui_reconfigure_output_for_input_policy(dsd_opts* opts, dsd_state* state) {
    if (dsd_audio_reconfigure_output_for_input_policy(opts) != 0) {
        ui_set_toast(state, 4, "Failed: audio output reconfigure");
        return -1;
    }
    return 0;
}

/* The decoder left its input. A tone heard on it does not describe the next one, so it goes now
   rather than when the detector next loses it (issue #522), and an I/Q replay's capture clock no
   longer times what the decoder reads, so decode time is the system's again (issue #572). The level
   the decoder held and its warning's cooldown go too (dsd_input_level_forget(), as an input switch
   drops them): the next input shows no reading until it measures a block, and warns at once. */
static void
ui_input_left_keep_level(dsd_opts* opts, dsd_state* state) {
    dsd_analog_rx_reset(state);
    dsd_engine_decode_clock_leave_replay(opts, state);
}

static void
ui_input_left(dsd_opts* opts, dsd_state* state) {
    ui_input_left_keep_level(opts, state);
    dsd_input_level_forget(state);
}

/* An input switch that ran ends a paused -Y scan, as a stop would: its timing and rows were the input left's. A switch
   refused, or rolled back to the input that ran, keeps it (issue #671). The caller holds the P25 SM tick guard. */
static void
ui_input_switch_ends_paused_scan(dsd_opts* opts, dsd_state* state) {
    if (state->lcn_scan_paused) {
        (void)svc_leave_channel_scan(opts, state);
        dsd_scan_keys_leave(state);
    }
}

/* The audio input changed: the old one is left (ui_input_left()), then the output follows the
   new input's policy. */
static int
ui_input_switched(dsd_opts* opts, dsd_state* state) {
    ui_input_left(opts, state);
    return ui_reconfigure_output_for_input_policy(opts, state);
}

static int ui_scan_goes_on(const dsd_opts* opts, const dsd_state* state);

/* Whether a menu input switch must not run (issue #634), with a toast saying why: the engine mode reads no input a
   switch would open (svc_input_switch_unsupported()), or a scan is in force, whose timing snapshots belong to the input
   that runs (a scan scope or -Y with rows, ui_scan_goes_on(), or --trunk-scan with targets). */
static int
ui_input_mode_refused(const dsd_opts* opts, dsd_state* state) {
    const char* why = svc_input_switch_unsupported(opts);
    if (why) {
        ui_set_toast(state, 4, "Unsupported: %s", why);
        return 1;
    }
    return 0;
}

static int
ui_input_switch_refused(const dsd_opts* opts, dsd_state* state) {
    if (ui_input_mode_refused(opts, state)) {
        return 1;
    }
    if (ui_scan_goes_on(opts, state) || (opts->trunk_scan_enabled == 1 && state->trunk_scan_target_count > 0U)) {
        ui_set_toast(state, 4, "Unsupported: stop the scan first");
        return 1;
    }
    return 0;
}

/* What an input switch did (a dsd_audio_input_switch_result), as the command's toast and status (issue #634). @p what
   names the kind of input, @p name the input. A switch that ran replaced the stream the decoder read, so the engine
   ends the reception before it decodes the new one (state->input_boundary). When the output then cannot follow the new
   input's policy, the new input stays and the output reconfigure's own toast says what failed. The caller holds the
   P25 SM tick guard, from the switch through the output reconfigure: the watchdog may flush audio into the stream a
   reconfigure closes. */
static int
ui_cmd_finish_input_switch(dsd_opts* opts, dsd_state* state, int rc, const char* what, const char* name) {
    switch (rc) {
        case DSD_AUDIO_INPUT_SWITCHED:
            dsd_engine_note_input_replaced(state);
            ui_input_switch_ends_paused_scan(opts, state);
            if (ui_input_switched(opts, state) != 0) {
                return UI_CMD_APPLY_FAILED;
            }
            ui_set_toast(state, 3, "Applied: %s -> %s", what, name);
            return UI_CMD_APPLY_COMPLETED;
        case DSD_AUDIO_INPUT_RESTARTED:
            dsd_engine_note_input_restored(state); // the stream was cut, the input is its own again (issue #903)
            ui_input_left(opts, state);
            ui_set_toast(state, 5, "Failed: %s -> %s; the UDP input before it was restarted", what, name);
            return UI_CMD_APPLY_FAILED;
        case DSD_AUDIO_INPUT_LOST:
            dsd_engine_note_input_replaced(state);
            ui_input_left(opts, state);
            /* The input it left is gone: a UDP endpoint that did not bind again, or an IF audio input the switch
               stopped (svc_switch_input_request(), issue #947), which choosing it again reopens. */
            if (opts->audio_in_type == AUDIO_IN_RTL) {
                /* The stopped input and its way back first: a long name would push them off the status line. */
                ui_set_toast(state, 5,
                             "Failed: the IF audio input stopped, choose it again to reopen it; %s -> %s did not open",
                             what, name);
            } else {
                ui_set_toast(state, 5, "Failed: %s -> %s; the UDP input before it did not bind again", what, name);
            }
            return UI_CMD_APPLY_FAILED;
        default: ui_set_toast(state, 4, "Failed: %s -> %s (see log)", what, name); return UI_CMD_APPLY_FAILED;
    }
}

static inline int
ui_rc_is_not_supported(int rc) {
    return rc == DSD_ERR_NOT_SUPPORTED;
}

static int
ui_cmd_apply_status_from_service_rc(int rc) {
    if (rc == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (rc == DSD_ERR_NOT_SUPPORTED) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    return UI_CMD_APPLY_FAILED;
}

static int
ui_cmd_apply_status_from_tune_rc(int rc) {
    if (rc == RTL_STREAM_TUNE_TIMEOUT) {
        /* The controller accepted the tune and will publish its terminal
         * result after the synchronous wait expires. Command completion here
         * means the request was accepted, not that hardware already moved. */
        return UI_CMD_APPLY_COMPLETED;
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

struct UiVisibilityToggleSpec {
    int cmd_id;
    size_t opts_offset;
};

static const struct UiVisibilityToggleSpec k_ui_visibility_toggle_specs[] = {
    {DSD_APP_CMD_UI_SHOW_DSP_PANEL_TOGGLE, offsetof(dsd_opts, frontend_display.show_dsp_panel)},
    {DSD_APP_CMD_UI_SHOW_P25_METRICS_TOGGLE, offsetof(dsd_opts, frontend_display.show_p25_metrics)},
    {DSD_APP_CMD_UI_SHOW_P25_AFFIL_TOGGLE, offsetof(dsd_opts, frontend_display.show_p25_affiliations)},
    {DSD_APP_CMD_UI_SHOW_P25_NEIGHBORS_TOGGLE, offsetof(dsd_opts, frontend_display.show_p25_neighbors)},
    {DSD_APP_CMD_UI_SHOW_P25_IDEN_TOGGLE, offsetof(dsd_opts, frontend_display.show_p25_iden_plan)},
    {DSD_APP_CMD_UI_SHOW_P25_CCC_TOGGLE, offsetof(dsd_opts, frontend_display.show_p25_cc_candidates)},
    {DSD_APP_CMD_UI_SHOW_CHANNELS_TOGGLE, offsetof(dsd_opts, frontend_display.show_channels)},
    {DSD_APP_CMD_UI_SHOW_P25_CALLSIGN_TOGGLE, offsetof(dsd_opts, frontend_display.show_p25_callsign_decode)},
    {DSD_APP_CMD_UI_SHOW_UNIT_ACTIVITY_TOGGLE, offsetof(dsd_opts, frontend_display.show_unit_activity)},
};

static int
ui_apply_visibility_toggle(dsd_opts* opts, int cmd_id) {
    for (size_t i = 0; i < (sizeof k_ui_visibility_toggle_specs / sizeof k_ui_visibility_toggle_specs[0]); ++i) {
        if (k_ui_visibility_toggle_specs[i].cmd_id == cmd_id) {
            uint8_t* field = (uint8_t*)((char*)opts + k_ui_visibility_toggle_specs[i].opts_offset);
            *field = *field ? 0 : 1;
            return 1;
        }
    }
    return 0;
}

static int
apply_cmd_ui_visibility(dsd_opts* opts, const struct dsd_app_command* c) {
    if (!opts || !c) {
        return 0;
    }
    return ui_apply_visibility_toggle(opts, c->id);
}

static int
ui_cmd_copy_payload_string(const struct dsd_app_command* c, char* out, size_t out_sz) {
    if (!c || !out || out_sz == 0 || c->n == 0) {
        return 0;
    }
    size_t n = (c->n < out_sz - 1) ? c->n : out_sz - 1;
    DSD_MEMCPY(out, c->data, n);
    out[n] = '\0';
    return 1;
}

/* A path payload, whole (issue #634): one that does not fit @p out, or that the queue cut short, would name another
   file than the one asked for, which an input switch would open, so it is refused. */
static int
ui_cmd_copy_payload_path(const struct dsd_app_command* c, char* out, size_t out_sz) {
    if (!c || !out || out_sz == 0 || c->n == 0 || c->payload_truncated) {
        return 0;
    }
    const char* end = (const char*)memchr(c->data, '\0', c->n);
    const size_t len = end ? (size_t)(end - (const char*)c->data) : c->n;
    if (len == 0 || len >= out_sz) {
        return 0;
    }
    DSD_MEMCPY(out, c->data, len);
    out[len] = '\0';
    return 1;
}

/* A device name payload, whole ("" names the default device): one that does not fit @p out, or that the queue cut short,
   would name another device than the one asked for, so it is refused. 1 with the name in @p out, else 0. */
static int
ui_cmd_copy_payload_device(const struct dsd_app_command* c, char* out, size_t out_sz) {
    if (!c || !out || out_sz == 0 || c->payload_truncated) {
        return 0;
    }
    const char* end = (const char*)memchr(c->data, '\0', c->n);
    const size_t len = end ? (size_t)(end - (const char*)c->data) : c->n;
    if (len >= out_sz) {
        return 0;
    }
    DSD_MEMCPY(out, c->data, len);
    out[len] = '\0';
    return 1;
}

typedef int (*dsd_app_command_handler_fn)(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c);

struct dsd_app_command_handler_entry {
    int cmd_id;
    dsd_app_command_handler_fn fn;
};

static int
ui_cmd_apply_handler_table(const struct dsd_app_command_handler_entry* entries, size_t count, dsd_opts* opts,
                           dsd_state* state, const struct dsd_app_command* c) {
    if (!entries || !c) {
        return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].cmd_id == c->id) {
            return entries[i].fn(opts, state, c);
        }
    }
    return 0;
}

static void
ui_cmd_reset_key_mute_state(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    state->key_profile_ref[0] = '\0';
    /* Key ownership stays live; only the mute decision updates configured defaults. */
    const int scoped = dsd_scan_mode_suspend(opts, state);
    dsd_key_apply_mute_policy(opts, state);
    if (scoped) {
        (void)dsd_scan_mode_resume(opts, state);
    }
    // Every direct key mutation funnels through here: invalidate the
    // encrypted-target lockout ledger so each locked target re-verifies once
    // against the new key material.
    dsd_enc_lockout_bump_key_epoch(state);
}

static int
apply_cmd_key_management_basic(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || !c) {
        return 0;
    }
    switch (c->id) {
        case DSD_APP_CMD_KEY_BASIC_SET: {
            if (c->n >= (int)sizeof(uint32_t)) {
                uint32_t v = 0;
                DSD_MEMCPY(&v, c->data, sizeof v);
                /* The key typed goes over the operator's own, never over a talkgroup's the autoload loaded. */
                dsd_dmr_tg_autoload_hand_back(state);
                state->K = v;
                state->basic_key_present = 1;
                DSD_SECURE_ZERO(&v, sizeof v);
                ui_cmd_reset_key_mute_state(opts, state);
            }
            return 1;
        }
        case DSD_APP_CMD_KEY_SCRAMBLER_SET: {
            if (c->n >= (int)sizeof(uint32_t)) {
                uint32_t v = 0;
                DSD_MEMCPY(&v, c->data, sizeof v);
                state->R = v;
                state->scalar_key_present[0] = 1;
                DSD_SECURE_ZERO(&v, sizeof v);
                ui_cmd_reset_key_mute_state(opts, state);
            }
            return 1;
        }
        case DSD_APP_CMD_KEY_RC4DES_SET: {
            if (c->n >= (int)sizeof(uint64_t)) {
                uint64_t v = 0;
                DSD_MEMCPY(&v, c->data, sizeof v);
                state->R = v;
                state->RR = v;
                state->scalar_key_present[0] = state->scalar_key_present[1] = 1;
                DSD_SECURE_ZERO(&v, sizeof v);
                ui_cmd_reset_key_mute_state(opts, state);
            }
            return 1;
        }
        default: return 0;
    }
}

static int
apply_cmd_key_hytera_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || !c || c->n < (int)(sizeof(uint64_t) * 5)) {
        return 0;
    }

    struct {
        uint64_t H, K1, K2, K3, K4;
    } p;

    DSD_MEMCPY(&p, c->data, sizeof p);
    dsd_dmr_tg_autoload_hand_back(state);
    state->H = p.H;
    state->K1 = p.K1;
    state->K2 = p.K2;
    state->K3 = p.K3;
    state->K4 = p.K4;
    if (state->K3 != 0ULL || state->K4 != 0ULL) {
        state->hytera_key_segments = 4U;
    } else if (state->K2 != 0ULL) {
        state->hytera_key_segments = 2U;
    } else {
        state->hytera_key_segments = 1U;
    }
    ui_cmd_reset_key_mute_state(opts, state);
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "Hytera key loaded (%s)",
                 (state->M == 1) ? "forced" : "not forced");
    dsd_state_toast_publish(state, dsd_realtime_time() + 5);
    DSD_SECURE_ZERO(&p, sizeof p);
    return 1;
}

static int
apply_cmd_key_aes_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || !c || c->n < (int)(sizeof(uint64_t) * 4)) {
        return 0;
    }

    struct {
        uint64_t K1, K2, K3, K4;
    } p;

    DSD_MEMCPY(&p, c->data, sizeof p);
    state->A1[0] = state->A1[1] = p.K1;
    state->A2[0] = state->A2[1] = p.K2;
    state->A3[0] = state->A3[1] = p.K3;
    state->A4[0] = state->A4[1] = p.K4;
    state->aes_key_loaded[0] = state->aes_key_loaded[1] = 1;
    state->aes_key_segments[0] = state->aes_key_segments[1] = 4U;
    for (int i = 0; i < 8; i++) {
        state->aes_key[i + 0] = (uint8_t)((p.K1 >> (56 - (i * 8))) & 0xFFU);
        state->aes_key[i + 8] = (uint8_t)((p.K2 >> (56 - (i * 8))) & 0xFFU);
        state->aes_key[i + 16] = (uint8_t)((p.K3 >> (56 - (i * 8))) & 0xFFU);
        state->aes_key[i + 24] = (uint8_t)((p.K4 >> (56 - (i * 8))) & 0xFFU);
    }
    dsd_dmr_tg_autoload_hand_back(state);
    state->H = 0ULL;
    state->K1 = 0ULL;
    state->K2 = 0ULL;
    state->K3 = 0ULL;
    state->K4 = 0ULL;
    state->hytera_key_segments = 0U;
    ui_cmd_reset_key_mute_state(opts, state);
    DSD_SECURE_ZERO(&p, sizeof p);
    return 1;
}

static int
apply_cmd_key_management_block_keys(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry entries[] = {
        {DSD_APP_CMD_KEY_HYTERA_SET, apply_cmd_key_hytera_set},
        {DSD_APP_CMD_KEY_AES_SET, apply_cmd_key_aes_set},
    };
    return ui_cmd_apply_handler_table(entries, sizeof entries / sizeof entries[0], opts, state, c);
}

enum {
    /* The longest stream-key value any of the six takes, in characters (the API's limits, docs/api.md). */
    UI_STREAM_KEY_TEXT_MAX = 255,
};

struct UiStreamKeyLoaderEntry {
    size_t max_len; /* characters, the NUL not counted */
    const char* name;
    int cmd_id;
    dsd_vendor_key_kind kind; /* its grammar, and the checked loader ui_stream_key_load() calls */
};

/* The six stream keys, named as their status lines and refusals name them. */
static const struct UiStreamKeyLoaderEntry k_ui_stream_keys[] = {
    {UI_STREAM_KEY_TEXT_MAX, "TYT AP keystream", DSD_APP_CMD_KEY_TYT_AP_SET, DSD_VENDOR_KEY_TYT_AP},
    {UI_STREAM_KEY_TEXT_MAX, "Retevis AP keystream", DSD_APP_CMD_KEY_RETEVIS_RC2_SET, DSD_VENDOR_KEY_RETEVIS_AP},
    {UI_STREAM_KEY_TEXT_MAX, "TYT EP keystream", DSD_APP_CMD_KEY_TYT_EP_SET, DSD_VENDOR_KEY_TYT_EP},
    {127U, "Kenwood scrambler keystream", DSD_APP_CMD_KEY_KEN_SCR_SET, DSD_VENDOR_KEY_KENWOOD},
    {127U, "Anytone BP keystream", DSD_APP_CMD_KEY_ANYTONE_BP_SET, DSD_VENDOR_KEY_ANYTONE_BP},
    {UI_STREAM_KEY_TEXT_MAX, "XOR keystream", DSD_APP_CMD_KEY_XOR_SET, DSD_VENDOR_KEY_STATIC},
};

static const struct UiStreamKeyLoaderEntry*
ui_stream_key_entry(int cmd_id) {
    for (size_t i = 0U; i < sizeof k_ui_stream_keys / sizeof k_ui_stream_keys[0]; i++) {
        if (k_ui_stream_keys[i].cmd_id == cmd_id) {
            return &k_ui_stream_keys[i];
        }
    }
    return NULL;
}

typedef enum {
    UI_STREAM_KEY_WHOLE = 0,
    UI_STREAM_KEY_EMPTY,
    UI_STREAM_KEY_TOO_LONG,
    UI_STREAM_KEY_MALFORMED,
} ui_stream_key_payload;

/* A stream key's payload is one whole value or nothing (issue #1037): not cut short by the queue (nor marked so), one
   character at least and @p max_len at most, one string, its first NUL the payload's last byte, and not blanks alone. A prefix of
   anything else would load a key nobody sent; an empty value would load an all-zero key or drop the one loaded. */
static ui_stream_key_payload
ui_stream_key_payload_check(const struct dsd_app_command* c, size_t max_len) {
    if (c->payload_truncated) {
        return UI_STREAM_KEY_MALFORMED;
    }
    if (c->n == 0U || (c->n == 1U && c->data[0] == '\0')) {
        return UI_STREAM_KEY_EMPTY;
    }
    if (c->n < 2U) {
        return UI_STREAM_KEY_MALFORMED; /* one character and no terminator */
    }
    if (c->n > max_len + 1U) {
        return UI_STREAM_KEY_TOO_LONG;
    }
    const void* nul = memchr(c->data, '\0', c->n);
    if (nul != (const void*)&c->data[c->n - 1U]) {
        return UI_STREAM_KEY_MALFORMED;
    }
    /* Blanks alone are no key: an empty value, which would load an all-zero key or drop the one loaded. */
    for (size_t i = 0U; i + 1U < c->n; i++) {
        if (!strchr(" \t\n\v\f\r", c->data[i])) {
            return UI_STREAM_KEY_WHOLE;
        }
    }
    return UI_STREAM_KEY_EMPTY;
}

/* The refusal's toast, which names the key and never the value. Returns UI_CMD_APPLY_INVALID_PAYLOAD. */
static int
ui_stream_key_refuse(dsd_state* state, const struct UiStreamKeyLoaderEntry* key, ui_stream_key_payload why) {
    if (why == UI_STREAM_KEY_TOO_LONG) {
        ui_set_toast(state, 5, "Refused: %s -> longer than %zu characters; key unchanged", key->name, key->max_len);
    } else {
        ui_set_toast(state, 5, "Refused: %s -> %s; key unchanged", key->name,
                     why == UI_STREAM_KEY_EMPTY ? "empty value" : "malformed request");
    }
    return UI_CMD_APPLY_INVALID_PAYLOAD;
}

/* Load @p text as @p key through its checked loader (issue #1037): whole or not at all, the key loaded before kept
   on any failure. DSD_KEY_LOAD_OK, _INVALID (the -S reason in *@p reason) or _NO_MEMORY (Retevis AP). */
static int
ui_stream_key_load(const struct UiStreamKeyLoaderEntry* key, dsd_state* state, const char* text, int show_keys,
                   int* reason) {
    *reason = 0;
    switch (key->kind) {
        case DSD_VENDOR_KEY_TYT_AP: return tyt_ap_pc4_key_load_checked(state, text, show_keys);
        case DSD_VENDOR_KEY_RETEVIS_AP: return retevis_rc2_key_load_checked(state, text, show_keys);
        case DSD_VENDOR_KEY_TYT_EP: return tyt_ep_aes_key_load_checked(state, text, show_keys);
        case DSD_VENDOR_KEY_KENWOOD: return ken_dmr_scrambler_key_load_checked(state, text, show_keys);
        case DSD_VENDOR_KEY_ANYTONE_BP: return anytone_bp_key_load_checked(state, text, show_keys);
        case DSD_VENDOR_KEY_STATIC: return straight_mod_xor_key_load_checked(state, text, show_keys, reason);
        default: return DSD_KEY_LOAD_INVALID;
    }
}

/* A whole value's outcome, toasted with the key's name and never its value: loaded (the lockout epoch bumped, and
   only then), refused by the key's grammar, or not loaded for want of memory. Neither failure touches the key in
   force or the epoch, and none of them resets the keyloader, the slot key IDs, the profile reference or the mute
   policy (ui_cmd_reset_key_mute_state() is the scalar keys'). @p was held the static keystream before the load: the
   toast says when another of its three keys took it over and turned it off (issue #991). */
static int
ui_stream_key_outcome(dsd_state* state, const struct UiStreamKeyLoaderEntry* key, int loaded, int reason,
                      dmr_static_ks_kind was) {
    if (loaded == DSD_KEY_LOAD_OK) {
        dsd_enc_lockout_bump_key_epoch(state);
        if (was != DMR_STATIC_KS_NONE && was != dmr_static_ks_mode(state)) {
            ui_set_toast(state, 5, "Applied: %s loaded, replacing the %s", key->name, dmr_static_ks_mode_name(was));
        } else {
            ui_set_toast(state, 3, "Applied: %s loaded", key->name);
        }
        return UI_CMD_APPLY_COMPLETED;
    }
    if (loaded == DSD_KEY_LOAD_NO_MEMORY) {
        ui_set_toast(state, 5, "Failed: %s not loaded (out of memory); key unchanged", key->name);
        return UI_CMD_APPLY_FAILED;
    }
    if (key->kind == DSD_VENDOR_KEY_STATIC) {
        ui_set_toast(state, 5, "Refused: %s -> %s; key unchanged", key->name, dsd_static_ks_reason_text(reason));
    } else {
        ui_set_toast(state, 5, "Refused: %s -> must be %s; key unchanged", key->name,
                     dsd_vendor_key_grammar_phrase(key->kind));
    }
    return UI_CMD_APPLY_INVALID_PAYLOAD;
}

static int
apply_cmd_key_management_stream_keys(const dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || !c) {
        return 0;
    }
    const struct UiStreamKeyLoaderEntry* key = ui_stream_key_entry(c->id);
    if (!key) {
        return 0;
    }
    const ui_stream_key_payload why = ui_stream_key_payload_check(c, key->max_len);
    if (why != UI_STREAM_KEY_WHOLE) {
        return ui_stream_key_refuse(state, key, why); /* no loader runs, and the key epoch stays */
    }
    char s[UI_STREAM_KEY_TEXT_MAX + 1] = {0};
    DSD_MEMCPY(s, c->data, c->n); /* n <= max_len + 1 <= sizeof s, its NUL included */
    int reason = 0;
    const dmr_static_ks_kind was = dmr_static_ks_mode(state);
    const int loaded = ui_stream_key_load(key, state, s, opts->show_keys, &reason);
    DSD_SECURE_ZERO(s, sizeof s);
    /* Every whole value gets its own outcome message, which replaces an earlier refusal on every frontend. */
    return ui_stream_key_outcome(state, key, loaded, reason, was);
}

/* A stream-key command the drain dropped for its empty payload (ui_cmd_payload_is_valid()) is refused as the handler
   refuses an empty value, toasted. Returns 1 for one of the six keys, else 0. */
static int
ui_stream_key_refuse_dropped(dsd_state* state, const struct dsd_app_command* c) {
    const struct UiStreamKeyLoaderEntry* key = ui_stream_key_entry(c->id);
    if (!key) {
        return 0;
    }
    (void)ui_stream_key_refuse(state, key, ui_stream_key_payload_check(c, key->max_len));
    return 1;
}

static int
apply_cmd_key_management_m17(dsd_state* state, const struct dsd_app_command* c) {
    if (!state || !c || c->id != DSD_APP_CMD_M17_USER_DATA_SET) {
        return 0;
    }
    if (c->n > 0) {
        size_t n = (c->n < sizeof(state->m17dat) - 1) ? c->n : sizeof(state->m17dat) - 1;
        DSD_MEMCPY(state->m17dat, c->data, n);
        state->m17dat[n] = '\0';
    }
    return 1;
}

static int
apply_cmd_key_management(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!c) {
        return 0;
    }
    /* Each group's result as it gave it: a stream key's refusal is an invalid payload, not a completion. */
    int r = apply_cmd_key_management_basic(opts, state, c);
    if (r) {
        return r;
    }
    r = apply_cmd_key_management_block_keys(opts, state, c);
    if (r) {
        return r;
    }
    r = apply_cmd_key_management_stream_keys(opts, state, c);
    if (r) {
        return r;
    }
    return apply_cmd_key_management_m17(state, c);
}

#ifdef USE_RADIO
static int
apply_dsp_op_cqpsk_toggle(const dsd_app_dsp_payload* p, const dsd_opts* opts) {
    if (!p || p->op != DSD_APP_DSP_OP_TOGGLE_CQ) {
        return 0;
    }
    svc_toggle_rtl_cqpsk(opts);
    return 1;
}

/* The I/Q controls and the CQPSK timing gain. The options hold the setting (issue #1072): a restart opens on it and the
   menu shows it (a save writes the two toggles); a running stream is asked for it too. The toggles flip the setting, not what the
   stream last published, which a stopped one leaves behind. */
static int
apply_dsp_op_iq_toggle(const dsd_app_dsp_payload* p, dsd_opts* opts, int running) {
    if (p->op == DSD_APP_DSP_OP_TOGGLE_IQBAL) {
        opts->rtl_iq_balance = opts->rtl_iq_balance ? 0 : 1;
        if (running) {
            rtl_stream_toggle_iq_balance(opts->rtl_iq_balance);
        }
        return 1;
    }
    if (p->op == DSD_APP_DSP_OP_IQ_DC_TOGGLE) {
        opts->rtl_iq_dc_block = opts->rtl_iq_dc_block ? 0 : 1;
        if (running) {
            rtl_stream_set_iq_dc(opts->rtl_iq_dc_block, -1);
        }
        return 1;
    }
    return 0;
}

/* @p value within @p lo and @p hi, in 64 bits: a value can be any int32 (the control API sends what its client asked
   for), and a step is added to one. */
static int
dsp_op_value(int64_t value, int lo, int hi) {
    return value < lo ? lo : (value > hi ? hi : (int)value);
}

static int
apply_dsp_op_iq_and_ted(const dsd_app_dsp_payload* p, dsd_opts* opts, const dsd_state* state) {
    if (!p || !opts) {
        return 0;
    }
    const int running = state && state->rtl_ctx;
    if (p->op == DSD_APP_DSP_OP_IQ_DC_K_DELTA || p->op == DSD_APP_DSP_OP_IQ_DC_K_SET) {
        const int from = p->op == DSD_APP_DSP_OP_IQ_DC_K_DELTA ? dsd_opts_iq_dc_shift(opts) : 0;
        opts->rtl_iq_dc_shift = dsp_op_value((int64_t)from + p->a, 6, 15);
        if (running) {
            rtl_stream_set_iq_dc(-1, opts->rtl_iq_dc_shift);
        }
        return 1;
    }
    if (p->op == DSD_APP_DSP_OP_TED_GAIN_SET) {
        opts->rtl_ted_gain = (float)dsp_op_value(p->a, 10, 500) * 0.001f;
        if (running) {
            rtl_stream_set_ted_gain(opts->rtl_ted_gain);
        }
        return 1;
    }
    return apply_dsp_op_iq_toggle(p, opts, running);
}

/* The tuner autogain toggle. Under --trunk-scan it flips the configured setting the scan puts back at every retune,
   not the stream's: each retune forces the supervisor off under a manual gain, so reading the stream there would always
   see Off and the toggle could never turn it off again. The stream changes only while the setting is in force. */
static int
apply_dsp_op_frontend_gain(const dsd_app_dsp_payload* p, const dsd_opts* opts, dsd_state* state) {
    if (!p) {
        return 0;
    }
    if (p->op == DSD_APP_DSP_OP_TUNER_AUTOGAIN_TOGGLE) {
        int configured = 0;
        /* The P25 watchdog's control-channel returns read the configured setting under the P25 SM tick guard, so the
           read, the change and the stream write it implies are one step under it. */
        p25_sm_tick_guard_enter();
        const int scan = opts && state && dsd_engine_trunk_scan_saved_tuner_autogain(state, &configured);
        if (scan) {
            const int on = configured ? 0 : 1;
            if (dsd_engine_trunk_scan_set_configured_autogain(opts, state, on) == 1) {
                /* The scan's setting, which lasts while the scan runs: not the operator's for later opens. */
                rtl_stream_enforce_tuner_autogain(on);
            }
        }
        p25_sm_tick_guard_leave();
        if (scan) {
            dsd_app_rtl_gain_view view;
            char notice[96];
            (void)dsd_app_rtl_gain_view_get(opts, state, &view);
            (void)dsd_app_rtl_autogain_view_edit_notice(&view, notice, sizeof notice);
            ui_set_toast(state, 3, "%s", notice);
            return 1;
        }
        int on = rtl_stream_get_tuner_autogain();
        rtl_stream_set_tuner_autogain(on ? 0 : 1);
        return 1;
    }
    return 0;
}

static void
apply_dsp_op(const dsd_app_dsp_payload* p, dsd_opts* opts, dsd_state* state) {
    if (!p) {
        return;
    }
    if (apply_dsp_op_cqpsk_toggle(p, opts)) {
        return;
    }
    if (apply_dsp_op_iq_and_ted(p, opts, state)) {
        return;
    }
    (void)apply_dsp_op_frontend_gain(p, opts, state);
}
#endif

static int
apply_cmd_runtime_toggles(dsd_opts* opts, const struct dsd_app_command* c) {
    if (!opts || !c) {
        return 0;
    }
    switch (c->id) {
        case DSD_APP_CMD_DMR_LE_TOGGLE: svc_toggle_dmr_le(opts); return 1;
        case DSD_APP_CMD_ALL_MUTES_TOGGLE: svc_toggle_all_mutes(opts); return 1;
        case DSD_APP_CMD_INV_X2_TOGGLE: svc_toggle_inv_x2(opts); return 1;
        case DSD_APP_CMD_INV_DMR_TOGGLE: svc_toggle_inv_dmr(opts); return 1;
        case DSD_APP_CMD_INV_DPMR_TOGGLE: svc_toggle_inv_dpmr(opts); return 1;
        case DSD_APP_CMD_INV_M17_TOGGLE: svc_toggle_inv_m17(opts); return 1;
        default: return 0;
    }
}

static int
ui_cmd_handle_wav_static_open(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            int rc = svc_open_static_wav(opts, state, path);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                ui_set_toast(state, 3, "Applied: Static WAV output -> %s", path);
            } else {
                ui_set_toast(state, 4, "Failed: Static WAV open -> %s", path);
            }
        }
    }
    return result;
}

static int
ui_cmd_handle_wav_raw_open(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            int rc = svc_open_raw_wav(opts, state, path);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                ui_set_toast(state, 3, "Applied: Raw WAV output -> %s", path);
            } else {
                ui_set_toast(state, 4, "Failed: Raw WAV open -> %s", path);
            }
        }
    }
    return result;
}

static int
ui_cmd_handle_dsp_out_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (c->n > 0) {
        char name[256] = {0};
        if (ui_cmd_copy_payload_string(c, name, sizeof name)) {
            int rc = svc_set_dsp_output_file(opts, name);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                ui_set_toast(state, 3, "Applied: DSP output -> %s", opts->dsp_out_file);
            } else {
                ui_set_toast(state, 4, "Failed: DSP output path invalid");
            }
        }
    }
    return result;
}

static int
apply_cmd_io_and_import_file_outputs_a(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_WAV_STATIC_OPEN, ui_cmd_handle_wav_static_open},
        {DSD_APP_CMD_WAV_RAW_OPEN, ui_cmd_handle_wav_raw_open},
        {DSD_APP_CMD_DSP_OUT_SET, ui_cmd_handle_dsp_out_set},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

static int
ui_cmd_handle_symcap_open(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            int rc = svc_open_symbol_out(opts, state, path);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                ui_set_toast(state, 3, "Applied: Symbol capture -> %s", path);
            } else {
                ui_set_toast(state, 4, "Failed: Symbol capture open -> %s", path);
            }
        }
    }
    return result;
}

/* The kind of input a path opens as (dsd_audio_path_input_kind()), for a toast. */
static const char*
ui_file_input_what(const char* path) {
    switch (dsd_audio_path_input_kind(path)) {
        case DSD_AUDIO_INPUT_SYMBOL_FLT: return "Symbol stream input";
        case DSD_AUDIO_INPUT_SYMBOL_BIN: return "Symbol input";
        default: return "WAV input";
    }
}

/* Input > Switch source > Symbol file, for a capture (.bin): replayed at symbol pace (issue #634). */
static int
ui_cmd_handle_symbol_in_open(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char path[sizeof opts->audio_in_dev];
    if (!state || c->n == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (!ui_cmd_copy_payload_path(c, path, sizeof path)) {
        ui_set_toast(state, 4, "Failed: the path is longer than %zu characters", sizeof path - 1U);
        return UI_CMD_APPLY_FAILED;
    }
    if (ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    p25_sm_tick_guard_enter();
    const int rc = svc_open_symbol_in(opts, state, path);
    const int result = ui_cmd_finish_input_switch(opts, state, rc, "Symbol input", path);
    p25_sm_tick_guard_leave();
    return result;
}

/* Input > Switch source > WAV / raw file: the file opens as `-i` opens it, so a saved config reopens the same kind
   (issue #634). */
static int
ui_cmd_handle_input_wav_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char path[sizeof opts->audio_in_dev];
    if (!state || c->n == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (!ui_cmd_copy_payload_path(c, path, sizeof path)) {
        ui_set_toast(state, 4, "Failed: the path is longer than %zu characters", sizeof path - 1U);
        return UI_CMD_APPLY_FAILED;
    }
    if (ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    p25_sm_tick_guard_enter();
    const int rc = svc_open_audio_file_in(opts, state, path);
    const int result = ui_cmd_finish_input_switch(opts, state, rc, ui_file_input_what(path), path);
    p25_sm_tick_guard_leave();
    return result;
}

/* Input > Switch source > Symbol file, for a float symbol stream (.raw, .sym). */
static int
ui_cmd_handle_input_sym_stream_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char path[sizeof opts->audio_in_dev];
    if (!state || c->n == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (!ui_cmd_copy_payload_path(c, path, sizeof path)) {
        ui_set_toast(state, 4, "Failed: the path is longer than %zu characters", sizeof path - 1U);
        return UI_CMD_APPLY_FAILED;
    }
    if (ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    p25_sm_tick_guard_enter();
    const int rc = svc_open_symbol_stream_in(opts, state, path);
    const int result = ui_cmd_finish_input_switch(opts, state, rc, "Symbol stream input", path);
    p25_sm_tick_guard_leave();
    return result;
}

/* Input > Switch source > Pulse: the default capture device. */
static int
ui_cmd_handle_input_set_pulse(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    p25_sm_tick_guard_enter();
    const int rc = svc_set_pulse_input(opts, state, "");
    const int result = ui_cmd_finish_input_switch(opts, state, rc, "Pulse input", "default device");
    p25_sm_tick_guard_leave();
    return result;
}

static int
apply_cmd_io_and_import_file_outputs_b(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_SYMCAP_OPEN, ui_cmd_handle_symcap_open},
        {DSD_APP_CMD_SYMBOL_IN_OPEN, ui_cmd_handle_symbol_in_open},
        {DSD_APP_CMD_INPUT_WAV_SET, ui_cmd_handle_input_wav_set},
        {DSD_APP_CMD_INPUT_SYM_STREAM_SET, ui_cmd_handle_input_sym_stream_set},
        {DSD_APP_CMD_INPUT_SET_PULSE, ui_cmd_handle_input_set_pulse},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

static int
ui_cmd_parse_host_port_payload(const struct dsd_app_command* c, char* host, size_t host_sz, int32_t* port) {
    if (!c || !host || host_sz == 0 || !port || c->n < (int)(256 + sizeof(int32_t))) {
        return 0;
    }
    DSD_MEMSET(host, 0, host_sz);
    DSD_MEMCPY(host, c->data, (host_sz > 255) ? 255 : (host_sz - 1));
    DSD_MEMCPY(port, c->data + 256, sizeof *port);
    return 1;
}

static int
ui_cmd_handle_udp_out_cfg(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char host[256] = {0};
    int32_t port = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_host_port_payload(c, host, sizeof host, &port)) {
        int rc = svc_udp_output_config(opts, state, host, port);
        if (rc == SVC_UDP_OUTPUT_M17_RECEIVER) {
            ui_set_toast(state, 4, "Failed: UDP output cannot change while decoding M17 UDP/IP frames");
            return UI_CMD_APPLY_FAILED;
        }
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "UDP output configured: %s:%d", host, (int)port);
        } else {
            ui_set_toast(state, 4, "Failed, output unchanged (see log): UDP output -> %s:%d", host, (int)port);
        }
    }
    return result;
}

/* A TCP audio connect to @p host:@p port, from the menu's host and port or the '8' key (issue #634). */
static int
ui_cmd_tcp_connect_audio(dsd_opts* opts, dsd_state* state, const char* host, int port) {
    if (ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    char endpoint[300];
    DSD_SNPRINTF(endpoint, sizeof endpoint, "%s:%d", host, port);
    p25_sm_tick_guard_enter();
    const int rc = svc_tcp_connect_audio(opts, state, host, port);
    const int result = ui_cmd_finish_input_switch(opts, state, rc, "TCP audio", endpoint);
    p25_sm_tick_guard_leave();
    return result;
}

static int
ui_cmd_handle_tcp_connect_audio_cfg(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char host[256] = {0};
    int32_t port = 0;
    if (!state || !ui_cmd_parse_host_port_payload(c, host, sizeof host, &port)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    return ui_cmd_tcp_connect_audio(opts, state, host, (int)port);
}

static int
ui_cmd_handle_rigctl_connect_cfg(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char host[256] = {0};
    int32_t port = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_host_port_payload(c, host, sizeof host, &port)) {
        /* A peer beside an I/Q replay or stream would take the trunking retunes the input defers (issue #743 B12). */
        if (ui_cmd_refuse_fixed_tuning(opts, state)) {
            return UI_CMD_APPLY_FAILED;
        }
        int rc = svc_rigctl_connect(opts, state, host, port);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            dmr_sm_note_receiver_unknown(dmr_sm_get_ctx()); // the new peer's radio may be tuned elsewhere
            ui_set_toast(state, 3, "Rigctl connected: %s:%d", host, (int)port);
        } else {
            ui_set_toast(state, 4, "Rigctl connect failed: %s:%d", host, (int)port);
        }
    }
    return result;
}

/* Input > Switch source > UDP audio: binds now (issue #634). */
static int
ui_cmd_handle_udp_input_cfg(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char bind[256] = {0};
    int32_t port = 0;
    if (!state || !ui_cmd_parse_host_port_payload(c, bind, sizeof bind, &port)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    char endpoint[300];
    DSD_SNPRINTF(endpoint, sizeof endpoint, "%s:%d", bind[0] ? bind : "127.0.0.1", (int)port);
    if (port < 1 || port > 65535) {
        ui_set_toast(state, 4, "Failed: UDP input port %d is out of range (1-65535)", (int)port);
        return UI_CMD_APPLY_FAILED;
    }
    if (ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    p25_sm_tick_guard_enter();
    const int rc = svc_udp_input_config(opts, state, bind, (int)port);
    const int result = ui_cmd_finish_input_switch(opts, state, rc, "UDP input", endpoint);
    p25_sm_tick_guard_leave();
    return result;
}

static int
apply_cmd_io_and_import_network(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_UDP_OUT_CFG, ui_cmd_handle_udp_out_cfg},
        {DSD_APP_CMD_TCP_CONNECT_AUDIO_CFG, ui_cmd_handle_tcp_connect_audio_cfg},
        {DSD_APP_CMD_RIGCTL_CONNECT_CFG, ui_cmd_handle_rigctl_connect_cfg},
        {DSD_APP_CMD_UDP_INPUT_CFG, ui_cmd_handle_udp_input_cfg},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

static int
ui_cmd_parse_i32_payload(const struct dsd_app_command* c, int32_t* out) {
    if (!c || !out || c->n < (int)sizeof(*out)) {
        return 0;
    }
    DSD_MEMCPY(out, c->data, sizeof *out);
    return 1;
}

static int
ui_cmd_parse_u32_payload(const struct dsd_app_command* c, uint32_t* out) {
    if (!c || !out || c->n < (int)sizeof(*out)) {
        return 0;
    }
    DSD_MEMCPY(out, c->data, sizeof *out);
    return 1;
}

static int
ui_cmd_parse_double_payload(const struct dsd_app_command* c, double* out) {
    if (!c || !out || c->n < (int)sizeof(*out)) {
        return 0;
    }
    DSD_MEMCPY(out, c->data, sizeof *out);
    return 1;
}

/* Put back the configured decoder settings @p back holds, except the row-scoped options that lead the snapshot
   (dsd_scan_settings: squelch, the tone policy, forcing, the voice gate and the rest up to the decoder set), which stay
   as @p now, the settings in force, has them. A command that goes back on a change it made (ui_revert_analog_entry(),
   ui_restore_receive_settings()) puts back what it switched, not policy it did not. @p back is overwritten. */
static void
ui_restore_settings_keeping_row_policy(dsd_opts* opts, dsd_state* state, dsd_scan_settings* back,
                                       const dsd_scan_settings* now) {
    DSD_MEMCPY(back, now, offsetof(dsd_scan_settings, frame_dstar));
    dsd_scan_settings_restore(back, opts, state);
}

/* Whether a scoped command that found the conventional scanner on (@p was_scanner) leaves the scan scope rather than
   resume it (apply_cmd_leave_scanner_scope()): the scanner is off once the command has run, and no trunk scan owns the
   tuner. The row the scope holds then never runs again, and the session goes back to its configured settings. A
   command that paused the scan (a frequency entry, a tuner release) already left the row, and a leave now would end
   the pause the scan waits in for a resume (issue #671). */
static int
ui_cmd_leaves_scanner_scope_with(const dsd_opts* opts, const dsd_state* state, int was_scanner, int scanner_mode) {
    return was_scanner && scanner_mode != 1 && opts->trunk_scan_enabled != 1 && !(state && state->lcn_scan_paused);
}

static int
ui_cmd_leaves_scanner_scope(const dsd_opts* opts, const dsd_state* state, int was_scanner) {
    return ui_cmd_leaves_scanner_scope_with(opts, state, was_scanner, opts->scanner_mode);
}

/* End every slot's call now and commit it (dsd_event_sync_slot()), its last render reading the carrier it was heard
   on, the analog call first (dsd_engine_end_calls()). */
static void
ui_end_calls(dsd_opts* opts, dsd_state* state) {
    dsd_engine_end_calls(opts, state, dsd_decode_now_mono_s(), DSD_CALL_END_EXPLICIT, 0);
}

/* Whether the command being applied holds the P25 SM tick guard (apply_cmd()): a replay re-plan from a mode change
   (decode_mode_replan_replay()) restarts the stream under it, and a change of the received identity
   (ui_rxid_guard_enter()) is made under it, each taking it only when the command does not. */
static int g_apply_cmd_guard_held;

/* The received identity (dsd_state::rx_id) changes under the P25 SM tick guard: the watchdog's releases end calls, which
   keep the record as it stood (dsd_call_snapshot::ended_rx_id), under it. Taken unless @p guard_held; returns whether it
   was, for ui_rxid_guard_leave(). */
static int
ui_rxid_guard_enter(int guard_held) {
    if (guard_held) {
        return 0;
    }
    p25_sm_tick_guard_enter();
    return 1;
}

static void
ui_rxid_guard_leave(int taken) {
    if (taken) {
        p25_sm_tick_guard_leave();
    }
}

/* What the receiver decodes with changed by the command being applied (dsd_state_note_tuning_change(), issue #903):
   under the P25 SM tick guard, which the call history's stamps read it under. */
static void
ui_note_tuning_change(dsd_state* state) {
    const int taken = ui_rxid_guard_enter(g_apply_cmd_guard_held);
    dsd_state_note_tuning_change(state);
    ui_rxid_guard_leave(taken);
}

/* A tune the user asked for while trunking keeps the decoder's trunking state (it is not a carrier boundary), but the
   identity received before it is no longer this carrier's (D4: any user move clears it): the record starts over, after
   the calls the move ended took theirs, and what the frame sync holds buffered from the channel left heads no frame.
   The P25 patch table follows ui_manual_move_patches() (@p same_system). The move reports to the tuning generation as
   @p why (issue #903): a return to the system's control channel or its own candidate hunt stays on the system, any
   other move does not. With @p returns the receiver goes to the control channel the trunking returns to, which is no move
   away from its site (dsd_rxid_restart()). Under the tick guard, which the caller holds when @p guard_held. */
static void ui_manual_move_patches(dsd_state* state, int same_system);

static void
ui_user_move_forgets_identity(dsd_state* state, int guard_held, int same_system, dsd_tuning_move why, int returns) {
    const int taken = ui_rxid_guard_enter(guard_held);
    dsd_state_note_tuning_move(state, why);
    if (returns) {
        dsd_rxid_restart(state);
    } else {
        dsd_rxid_reset(state);
    }
    dmr_ras_reset(state);
    ui_manual_move_patches(state, same_system);
    dsd_state_note_carrier_change(state);
    ui_rxid_guard_leave(taken);
}

/* ui_user_move_forgets_identity() for a move that can leave the network followed: anything but a return to, or a
   selection of, the control channel of the system already followed (@p same_system). The DMR Tier III channels the air
   taught there are not the next network's (dmr_t3_chan_network_changed(), discussion #900 F2); a Return-to-CC goes
   back to the same network and keeps them. */
static void
ui_user_move_leaves_network(dsd_opts* opts, dsd_state* state, int guard_held, int same_system, dsd_tuning_move why) {
    ui_user_move_forgets_identity(state, guard_held, same_system, why, 0);
    if (!same_system) {
        dmr_t3_chan_network_changed(opts, state);
    }
}

/* Whether a manual move to @p freq lands on the control channel of the P25 system the patch table belongs to (its
   p25_cc_freq, read before the move): a same-system move. */
static int
ui_move_is_same_p25_system(const dsd_state* state, long freq) {
    return freq > 0 && state->p25_cc_freq > 0 && freq == state->p25_cc_freq;
}

/* A manual move that runs no carrier boundary and the P25 patch table: a return to (or a selection of) the control
   channel of the table's own system (@p same_system: the Return-to-CC, the Lockout and Skip returns, a selection of
   that control channel) keeps the table and only breaks its listening clock's continuity, as a trunk move does; a
   move to any other carrier (a channel or candidate cycle, a selection of another control channel, a return to a
   control channel that is not the P25 system's) names no system, so the table goes as a user tune's carrier boundary
   empties it (dsd_engine_carrier_boundary()). The caller holds the P25 SM tick guard. */
static void
ui_manual_move_patches(dsd_state* state, int same_system) {
    if (same_system) {
        dsd_p25_patch_listen_break(state);
    } else {
        dsd_p25_patch_clear_all(state);
    }
}

/* The operator moved the receiver off its session (issue #671): an accepted frequency entry or tap-to-tune, never a P25
   control-channel selection, which keeps the session. Calls heard from here on are stamped with it at their first
   render (dsd_events.c), which may run under the P25 SM tick guard, so it is written under it; only a resume or a new
   session clears it. */
static void
ui_mark_operator_tuned(dsd_state* state) {
    const int taken = ui_rxid_guard_enter(g_apply_cmd_guard_held);
    state->operator_tuned = 1U;
    ui_rxid_guard_leave(taken);
}

/* The status line's message with @p note after it, for 5 s. The note is never cut: a message too long for both gives way
   to it, the note that the I/Q capture stopped first, and whole. */
static void
ui_toast_append_whole(dsd_state* state, const char* note) {
    static const char k_capture_stopped[] = "; I/Q capture stopped";
    char said[sizeof state->ui_msg];
    DSD_SNPRINTF(said, sizeof said, "%s", state->ui_msg);
    const size_t note_len = strlen(note);
    const size_t room = sizeof said - 1U > note_len ? sizeof said - 1U - note_len : 0U;
    char* capture = strstr(said, k_capture_stopped);
    if (strlen(said) > room && capture) {
        const char* rest = capture + sizeof k_capture_stopped - 1U;
        DSD_MEMMOVE(capture, rest, strlen(rest) + 1U);
    }
    const size_t len = strlen(said);
    ui_set_toast(state, 5, "%.*s%s", (int)(len < room ? len : room), said, note);
}

/* How a status message ends when the command left no radio input running (ui_say_input_loss()). */
static const char k_ui_input_loss[] = "; no radio input is running";

#ifdef USE_RADIO

/* The command running now has said on the status line, in words of its own, that it left no radio input running
   (ui_say_input_loss()). */
static int g_ui_input_loss_said;

/* A command that began with a radio input running (@p ran) and leaves none: its restart failed, and so did the start of
   the input it would put back (svc_rtl_restart_recovery_locked()), or it had none to put back. Every command that
   restarts the receiver comes here once it has run, so its failure, or what it did besides, is followed by the loss
   (issue #1174), unless it said so itself. */
static void
ui_say_input_loss(const dsd_opts* opts, dsd_state* state, int ran, uint32_t msg_seq_before) {
    if (!ran || g_ui_input_loss_said || state->rtl_ctx != NULL || opts->audio_in_type != AUDIO_IN_RTL) {
        return;
    }
    if (state->ui_msg_seq == msg_seq_before) {
        ui_set_toast(state, 5, "No radio input is running: the receiver did not start again (see log)");
        return;
    }
    ui_toast_append_whole(state, k_ui_input_loss);
}

/* Whether a radio input runs, for ui_say_input_loss(). */
static int
ui_radio_input_runs(const dsd_opts* opts, const dsd_state* state) {
    return opts && state && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx != NULL;
}

/* A rollback's toast: @p prefix and the reason @p why, and, when the restart of the input that ran turned the I/Q
   capture off to keep the recording (svc_rtl_restart_recovery_locked(), @p capture_stopped), a note of it if the whole
   fits the toast; the log says it either way. */
static void
ui_set_rollback_toast(dsd_state* state, const char* prefix, const char* why, int capture_stopped) {
    static const char k_capture_stopped[] = "; I/Q capture stopped";
    if (capture_stopped && strlen(prefix) + strlen(why) + sizeof k_capture_stopped <= sizeof state->ui_msg) {
        ui_set_toast(state, 5, "%s%s%s", prefix, why, k_capture_stopped);
    } else {
        ui_set_toast(state, 5, "%s%s", prefix, why);
    }
}

/* A failed command whose restart has no rollback after it (RTL_RESTART, RTL_SET_GAIN): "Failed: " and
   @p what for 4 s, as before; with the note of a capture the restart turned off before its start (issue #743 B16),
   which is the capture the command found on (@p capture_before) and that is off now, for the 5 s a rollback's note
   takes. */
static void
ui_set_failed_restart_toast(dsd_state* state, const dsd_opts* opts, int capture_before, const char* what) {
    if (capture_before && opts && !opts->iq_capture_requested) {
        ui_set_rollback_toast(state, "Failed: ", what, 1);
        return;
    }
    ui_set_toast(state, 4, "Failed: %s", what);
}

/* The receive input a stream start reads, as a change that rewrites it finds it (issue #578): the device string and
   input type, the rtl_tcp endpoint, the RTL-SDR's index or serial, the tuning and front-end settings a start copies, the Airspy
   and SoapySDR settings, and the digital resample policy. These are what Input > Switch source, a config's [input] and
   its hot restart write. @c running says whether that input worked: any input but an RTL-family one (PCM, which no
   switch closes), or an RTL-family one with a stream. A start that fails on the input that replaced it puts this one
   back (ui_restore_radio_input()), so the session never ends up without an input it had. @c stream_running says
   whether a radio stream ran then (state->rtl_ctx): the RTL-family input's own, or one running behind a PCM input,
   which a switch to PCM leaves running, recording. The start stops that stream either way, closing its I/Q capture,
   which the rollback accounts for even when it only puts PCM back. @c failure is the input failure the session had
   latched then, which the failed start can have replaced with its own and which comes back once this input runs again
   (svc_rtl_restart_recovery_locked()). @c iq_capture_requested is whether the I/Q capture was on then, for the
   rollback to tell a stop the change made (issue #743 B16); nothing puts it back. */
typedef struct {
    int running;
    int stream_running;
    int iq_capture_requested;
    dsd_audio_in_type audio_in_type;
    char audio_in_dev[sizeof(((dsd_opts*)0)->audio_in_dev)];
    int rtltcp_enabled;
    char rtltcp_hostname[sizeof(((dsd_opts*)0)->rtltcp_hostname)];
    int rtltcp_portno;
    int rtl_dev_index;
    char rtl_dev_serial[sizeof(((dsd_opts*)0)->rtl_dev_serial)];
    uint32_t rtlsdr_center_freq;
    int rtl_dsp_bw_khz;
    int rtl_dsp_bw_source;
    int rtl_gain_value;
    int rtlsdr_ppm_error;
    int rtl_auto_ppm;
    double rtl_squelch_level;
    int rtl_squelch_mode;
    int rtl_squelch_margin_db;
    /* Where the analog default stood, and the session's squelch beneath it (issue #899): an input put back puts back
       whether a spec it tried ended the default. */
    int squelch_default_state;
    double squelch_default_base_level;
    int squelch_default_base_mode;
    int squelch_default_base_margin_db;
    int rtl_volume_multiplier;
    int digital_resample_mode;
    dsd_airspy_config airspy;
    int airspy_config_error;
    char soapy_profile[sizeof(((dsd_opts*)0)->soapy_profile)];
    char soapy_stream_format[sizeof(((dsd_opts*)0)->soapy_stream_format)];
    char soapy_antenna[sizeof(((dsd_opts*)0)->soapy_antenna)];
    char soapy_clock[sizeof(((dsd_opts*)0)->soapy_clock)];
    char soapy_settings[sizeof(((dsd_opts*)0)->soapy_settings)];
    char soapy_gains[sizeof(((dsd_opts*)0)->soapy_gains)];
    int soapy_bandwidth_hz;
    double input_warn_db;
    int staged_file_sample_rate; /* of a file staged for later beside the radio */
    /* The IF settings the input ran (issue #947): a replay a config leaves running keeps them, and a restore puts them
       back. */
    dsd_real_if_settings real_if;
    dsd_input_failure_record failure;
    /* The frequency the receiver was tuned to (dsd_opts_tuned_freq_hz()): during a replay, the centre its capture
       recorded last. Read only to tell a carrier boundary (issue #575); nothing puts it back. */
    uint32_t tuned_freq_hz;
} ui_radio_input;

static void
ui_capture_radio_input(const dsd_opts* opts, const dsd_state* state, ui_radio_input* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    if (!opts) {
        return;
    }
    out->stream_running = state && state->rtl_ctx != NULL;
    out->running = opts->audio_in_type != AUDIO_IN_RTL || out->stream_running;
    out->iq_capture_requested = opts->iq_capture_requested;
    out->audio_in_type = opts->audio_in_type;
    DSD_MEMCPY(out->audio_in_dev, opts->audio_in_dev, sizeof out->audio_in_dev);
    out->rtltcp_enabled = opts->rtltcp_enabled;
    DSD_MEMCPY(out->rtltcp_hostname, opts->rtltcp_hostname, sizeof out->rtltcp_hostname);
    out->rtltcp_portno = opts->rtltcp_portno;
    out->rtl_dev_index = opts->rtl_dev_index;
    DSD_MEMCPY(out->rtl_dev_serial, opts->rtl_dev_serial, sizeof out->rtl_dev_serial);
    out->rtlsdr_center_freq = opts->rtlsdr_center_freq;
    out->tuned_freq_hz = dsd_opts_tuned_freq_hz(opts);
    out->rtl_dsp_bw_khz = opts->rtl_dsp_bw_khz;
    out->rtl_dsp_bw_source = opts->rtl_dsp_bw_source;
    out->rtl_gain_value = opts->rtl_gain_value;
    out->rtlsdr_ppm_error = opts->rtlsdr_ppm_error;
    out->rtl_auto_ppm = opts->rtl_auto_ppm;
    out->rtl_squelch_level = opts->rtl_squelch_level;
    out->rtl_squelch_mode = opts->rtl_squelch_mode;
    out->rtl_squelch_margin_db = opts->rtl_squelch_margin_db;
    out->squelch_default_state = opts->squelch_default_state;
    out->squelch_default_base_level = opts->squelch_default_base_level;
    out->squelch_default_base_mode = opts->squelch_default_base_mode;
    out->squelch_default_base_margin_db = opts->squelch_default_base_margin_db;
    out->rtl_volume_multiplier = opts->rtl_volume_multiplier;
    out->digital_resample_mode = opts->digital_resample_mode;
    out->airspy = opts->airspy;
    out->airspy_config_error = opts->airspy_config_error;
    DSD_MEMCPY(out->soapy_profile, opts->soapy_profile, sizeof out->soapy_profile);
    DSD_MEMCPY(out->soapy_stream_format, opts->soapy_stream_format, sizeof out->soapy_stream_format);
    DSD_MEMCPY(out->soapy_antenna, opts->soapy_antenna, sizeof out->soapy_antenna);
    DSD_MEMCPY(out->soapy_clock, opts->soapy_clock, sizeof out->soapy_clock);
    DSD_MEMCPY(out->soapy_settings, opts->soapy_settings, sizeof out->soapy_settings);
    DSD_MEMCPY(out->soapy_gains, opts->soapy_gains, sizeof out->soapy_gains);
    out->soapy_bandwidth_hz = opts->soapy_bandwidth_hz;
    out->input_warn_db = opts->input_warn_db;
    out->staged_file_sample_rate = opts->staged_file_sample_rate;
    out->real_if = opts->real_if;
    dsd_input_failure_get_record(&out->failure);
}

/* Put back the input @p in describes. The caller has it running again (svc_rtl_restart_recovery_locked()). */
static void
ui_restore_radio_input(dsd_opts* opts, const ui_radio_input* in) {
    opts->audio_in_type = in->audio_in_type;
    DSD_MEMCPY(opts->audio_in_dev, in->audio_in_dev, sizeof opts->audio_in_dev);
    opts->rtltcp_enabled = in->rtltcp_enabled;
    DSD_MEMCPY(opts->rtltcp_hostname, in->rtltcp_hostname, sizeof opts->rtltcp_hostname);
    opts->rtltcp_portno = in->rtltcp_portno;
    opts->rtl_dev_index = in->rtl_dev_index;
    DSD_MEMCPY(opts->rtl_dev_serial, in->rtl_dev_serial, sizeof opts->rtl_dev_serial);
    opts->rtlsdr_center_freq = in->rtlsdr_center_freq;
    dsd_opts_set_rtl_dsp_bw(opts, in->rtl_dsp_bw_khz, in->rtl_dsp_bw_source);
    opts->rtl_gain_value = in->rtl_gain_value;
    opts->rtlsdr_ppm_error = in->rtlsdr_ppm_error;
    opts->rtl_auto_ppm = in->rtl_auto_ppm;
    opts->rtl_squelch_level = in->rtl_squelch_level;
    opts->rtl_squelch_mode = in->rtl_squelch_mode;
    opts->rtl_squelch_margin_db = in->rtl_squelch_margin_db;
    opts->squelch_default_state = in->squelch_default_state;
    opts->squelch_default_base_level = in->squelch_default_base_level;
    opts->squelch_default_base_mode = in->squelch_default_base_mode;
    opts->squelch_default_base_margin_db = in->squelch_default_base_margin_db;
    opts->rtl_volume_multiplier = in->rtl_volume_multiplier;
    opts->digital_resample_mode = in->digital_resample_mode;
    opts->airspy = in->airspy;
    opts->airspy_config_error = in->airspy_config_error;
    DSD_MEMCPY(opts->soapy_profile, in->soapy_profile, sizeof opts->soapy_profile);
    DSD_MEMCPY(opts->soapy_stream_format, in->soapy_stream_format, sizeof opts->soapy_stream_format);
    DSD_MEMCPY(opts->soapy_antenna, in->soapy_antenna, sizeof opts->soapy_antenna);
    DSD_MEMCPY(opts->soapy_clock, in->soapy_clock, sizeof opts->soapy_clock);
    DSD_MEMCPY(opts->soapy_settings, in->soapy_settings, sizeof opts->soapy_settings);
    DSD_MEMCPY(opts->soapy_gains, in->soapy_gains, sizeof opts->soapy_gains);
    opts->soapy_bandwidth_hz = in->soapy_bandwidth_hz;
    opts->input_warn_db = in->input_warn_db;
    opts->staged_file_sample_rate = in->staged_file_sample_rate;
    opts->real_if = in->real_if;
}

/* Whether the config apply running over the input @p before holds ended the analog default (issue #899): its squelch
   keys are a squelch someone set, which a rollback of its input does not undo. */
static int
ui_cfg_ended_default(const dsd_opts* opts, const ui_radio_input* before) {
    return opts->squelch_default_state == DSD_SQUELCH_DEFAULT_ENDED
           && before->squelch_default_state != DSD_SQUELCH_DEFAULT_ENDED;
}

/* Put back the configured receive settings @p before holds, the ones a config's [mode], [demod] and [analog] set: the
   decoders, modulation, inversion and slot policy, the analog monitor and its kind, both configured analog widths,
   the output name and the symbol timing, and [analog]'s tone policy. The other row-scoped options that lead the
   snapshot stay as they are now: the sections that set them stay applied. The analog entry cannot do this for a
   config apply: it arms only on a running stream (ui_arm_analog_entry()) and keeps the widths in force
   (ui_revert_analog_entry()). */
static void
ui_restore_receive_settings(dsd_opts* opts, dsd_state* state, const dsd_scan_settings* before) {
    dsd_scan_settings now;
    dsd_scan_settings_capture(opts, state, &now);
    dsd_scan_settings back = *before;
    ui_restore_settings_keeping_row_policy(opts, state, &back, &now);
    opts->analog_tone_set = before->analog_tone_set;
    opts->receive = before->receive;
    opts->analog_tone_filter = before->analog_tone_filter;
}

/* What a config's [mode] sets that the decoder reads and the configured receive settings (dsd_scan_settings) do not
   hold (issue #578): the EDACS variant (edacs_ea and edacs_esk, which its EDACS/ProVoice preset clears) and the extra
   LRRP ports dmr_lrrp_ports lists and the compressed-UDP port links dmr_udp_comp_ports sets. */
typedef struct {
    int ea_mode;
    unsigned short esk_mask;
    int lrrp_extra_port_count;
    uint16_t lrrp_extra_ports[DSD_LRRP_EXTRA_PORT_MAX];
    uint16_t dmr_udp_comp_ports[DSD_UDP_COMP_PORT_MAP_ENTRIES];
} ui_cfg_mode_extras;

static void
ui_cfg_capture_mode_extras(const dsd_opts* opts, const dsd_state* state, ui_cfg_mode_extras* out) {
    out->ea_mode = state->ea_mode;
    out->esk_mask = state->esk_mask;
    out->lrrp_extra_port_count = opts->lrrp_extra_port_count;
    DSD_MEMCPY(out->lrrp_extra_ports, opts->lrrp_extra_ports, sizeof out->lrrp_extra_ports);
    DSD_MEMCPY(out->dmr_udp_comp_ports, opts->dmr_udp_comp_ports, sizeof out->dmr_udp_comp_ports);
}

static void
ui_cfg_restore_mode_extras(dsd_opts* opts, dsd_state* state, const ui_cfg_mode_extras* in) {
    state->ea_mode = in->ea_mode;
    state->esk_mask = in->esk_mask;
    opts->lrrp_extra_port_count = in->lrrp_extra_port_count;
    DSD_MEMCPY(opts->lrrp_extra_ports, in->lrrp_extra_ports, sizeof opts->lrrp_extra_ports);
    DSD_MEMCPY(opts->dmr_udp_comp_ports, in->dmr_udp_comp_ports, sizeof opts->dmr_udp_comp_ports);
}

/* What a config does to the running radio, decided before its staging writes the options (cfg_begin_radio_side(), issue
   #1174). */
typedef struct {
    int reopens;          /* it reopens the radio, or opens a stopped one (cfg_radio_reopen()) */
    int keeps_input;      /* its [input] keeps the input that runs (cfg_keeps_running_input()) */
    uint32_t peer_hz;     /* the frequency a rigctl peer is asked for first; 0: none */
    uint32_t peer_ran_hz; /* the one the peer had confirmed before; 0: unknown */
    uint64_t peer_moves;  /* the requests that may have moved a peer until then (RigctlFrequencyMoves()) */
} cfg_radio_decision;

/* What a config apply that reopens the running input puts back when the reopened stream does not start (issue #578):
   the input a start reads, the configured receive settings, and the rest of what [mode] sets that the decoder reads.
   Taken once the config has passed its checks, before it is applied: under a scan row, while the scope is suspended,
   so the receive settings are the configured ones. @c was_scanner says whether the conventional scanner ran then,
   which, with @c scanner_after, the scanner setting the config leaves (decided at the end of the apply, so the live
   flag still says what runs while the input is reopened: cfg_take_scan_owner()), decides whether the scope resumes
   (ui_cmd_leaves_scanner_scope()). @c open_settings_change says whether the config changes a setting the running radio
   reads only when it opens (cfg_changes_open_settings(), issue #1072), asked before the staging writes the options, and
   @c radio what the config does to the running radio (cfg_begin_radio_side(), issue #1174). */
typedef struct {
    ui_radio_input input;
    dsd_scan_settings receive;
    ui_cfg_mode_extras mode;
    int was_scanner;
    int scanner_after;
    int open_settings_change;
    cfg_radio_decision radio;
} ui_cfg_rollback;

static int cfg_changes_open_settings(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg);

static void
ui_cfg_capture_rollback(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg,
                        ui_cfg_rollback* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    ui_capture_radio_input(opts, state, &out->input);
    dsd_scan_settings_capture(opts, state, &out->receive);
    ui_cfg_capture_mode_extras(opts, state, &out->mode);
    out->was_scanner = opts->scanner_mode == 1;
    out->scanner_after = opts->scanner_mode;
    out->open_settings_change = cfg_changes_open_settings(opts, state, cfg);
}

/* The analog monitor the scan row on air runs once its suspended scope resumes (issue #578): the kind an nfm or am row
   runs, or the configured one a row that declares no mode inherits on an analog session, with the width of that kind
   in force then, the row's own (--nfm-bandwidth-hz, --am-bandwidth-hz) or else the configured one, which @p opts holds
   while the scope is suspended. Returns 0, with no kind or width, when no row's scope is suspended, when the command
   leaves that scope rather than resume it (a config that turns off the conventional scanner @p before says ran:
   ui_cmd_leaves_scanner_scope()), or when the row runs no monitor (a digital row, or one on a digital session: the
   resume asks the front end for a symbol profile, which takes no width). */
static int
ui_scan_row_resumed_monitor(const dsd_opts* opts, const dsd_state* state, const ui_cfg_rollback* before, int* kind,
                            int* width_hz) {
    if (!dsd_scan_mode_updating(state)
        || ui_cmd_leaves_scanner_scope_with(opts, state, before->was_scanner, before->scanner_after)) {
        return 0;
    }
    const dsd_scan_mode mode = dsd_scan_mode_row(state);
    if (dsd_scan_mode_is_analog(mode)) {
        *kind = dsd_scan_mode_analog_kind(mode);
    } else if (mode == DSD_SCAN_MODE_INHERIT && dsd_opts_is_analog_family(opts)) {
        *kind = opts->analog_demod;
    } else {
        return 0;
    }
    const int am = *kind == DSD_ANALOG_DEMOD_AM;
    const dsd_scan_option_values* row = dsd_scan_mode_row_options(state);
    if (row && (row->present & DSD_SCAN_OPT_BANDWIDTH) != 0U && (row->channel_bw_kind == DSD_ANALOG_DEMOD_AM) == am) {
        *width_hz = row->channel_bw_hz;
    } else {
        *width_hz = am ? opts->analog_am_bandwidth_hz : opts->analog_nfm_bandwidth_hz;
    }
    return 1;
}

/*
 * The end of a config apply's reopen of the running input (@p rc: what the reopened stream's start returned), issue
 * #578. A config apply never loses the input the session ran. When the start failed, refusing the analog width at the
 * rate the device delivered or failing for the device, the reason is taken while the options still describe the input
 * that failed (svc_describe_start_failure()). The reopened stream opens on the configured settings, under a scan row's
 * suspended scope too, so its start holds the configured analog width to the rate it delivers even while a digital row
 * runs, as every reopen holds it (the scan leaves back to that monitor). A start that worked there was therefore never
 * asked for the analog monitor the row puts back when the scope resumes, at the rate the new stream delivers (a
 * SoapySDR or Airspy device sets one no check could know up front): the stream is asked for it now
 * (svc_check_started_stream_analog()), and a stream that refuses it fails the reopen the same way, rather than leave
 * the decoder on the row's analog monitor over a front end that stays on the configured settings. Either way the
 * receive settings and the input @p before holds then go back, with the input's device settings and tuning, the input
 * that ran is running again, on the receive profile its stream ran (under a scan row, the row's, not the configured
 * settings the suspended scope's options hold, which the old rate need not run), without the I/Q capture and with the
 * input failure the session had latched before the apply (svc_rtl_restart_recovery_locked()), and the toast says why
 * ("Config not applied: ...", or "Config not applied; no input running: ..." when the input that ran did not start again
 * either). Returns -1 then, and the caller fails the apply. The rest of the config stays applied (its output, trunking,
 * logging, alerts, recording and DSP sections, the group list it imported). With no stream running before the apply
 * there is no input to put back: the config stays applied,
 * and the toast says why the input it opened did not start ("Config applied; no input running: ..."), returning -1 all
 * the same, failing the apply as a failed start fails Input > Switch source, or, when that input runs but refuses the
 * scan row, says so ("Config applied; the scan row cannot run: ...") and returns 1, which fails the apply with the new
 * input kept. Returns 0 when the reopened input runs everything asked of it. Caller holds the P25 SM tick guard.
 */
static int
ui_cfg_settle_reopen(dsd_opts* opts, dsd_state* state, int rc, const ui_cfg_rollback* before) {
    char why[128];
    if (rc == 0) {
        int kind = DSD_ANALOG_DEMOD_FM;
        int width_hz = 0;
        if (!ui_scan_row_resumed_monitor(opts, state, before, &kind, &width_hz)
            || svc_check_started_stream_analog(opts, kind, width_hz, why, sizeof why) == 0) {
            return 0;
        }
        if (!before->input.running) {
            ui_set_toast(state, 5, "Config applied; the scan row cannot run: %s", why);
            return 1;
        }
    } else {
        (void)svc_describe_start_failure(opts, why, sizeof why);
        if (!before->input.running) {
            ui_set_toast(state, 5, "Config applied; no input running: %s", why);
            return -1;
        }
    }
    /* An input put back puts back the analog default's standing with it, unless the config ended it: its squelch keys
       stay a squelch someone set, over the squelch the session had beneath the default (issue #899). */
    const int config_ended = ui_cfg_ended_default(opts, &before->input);
    ui_restore_receive_settings(opts, state, &before->receive);
    ui_cfg_restore_mode_extras(opts, state, &before->mode);
    ui_restore_radio_input(opts, &before->input);
    if (config_ended) {
        dsd_squelch_analog_default_end(opts);
    }
    int capture_stopped = 0;
    const char* prefix = "Config not applied: ";
    if (svc_rtl_restart_recovery_locked(opts, state, before->input.stream_running, before->input.iq_capture_requested,
                                        &before->input.failure, &capture_stopped)
        != 0) {
        prefix = "Config not applied; no input running: ";
        g_ui_input_loss_said = 1;
    }
    ui_set_rollback_toast(state, prefix, why, capture_stopped);
    return -1;
}

/* The save the RTL-SDR row leaves when it opens a remembered raw I/Q stream: its spec as the stream's [input] keys. */
static void
ui_next_start_rtl_row_iq_stream(dsdneoUserConfig* save, const char* destination) {
    dsd_iq_net_spec spec;
    if (dsd_iq_net_spec_parse(destination, &spec, NULL, 0U) != 0) {
        return;
    }
    save->has_input = 1;
    save->input_source = spec.kind == DSD_IQ_NET_KIND_UDP ? DSDCFG_INPUT_IQUDP : DSDCFG_INPUT_IQTCP;
    DSD_SNPRINTF(save->iq_host, sizeof save->iq_host, "%s", spec.host);
    save->iq_port = spec.port;
    DSD_SNPRINTF(save->iq_rate, sizeof save->iq_rate, "%u", spec.rate_hz);
    DSD_SNPRINTF(save->iq_format, sizeof save->iq_format, "%s", dsd_iq_net_format_name(spec.format));
    save->iq_freq[0] = '\0';
    if (spec.freq_hz != 0U) {
        DSD_SNPRINTF(save->iq_freq, sizeof save->iq_freq, "%u", spec.freq_hz);
    }
}

/* The save the RTL-SDR row leaves when it opens a remembered IF audio input (issue #947): its spec as the input's
   [input] keys. */
static void
ui_next_start_rtl_row_if_audio(dsdneoUserConfig* save, const char* destination) {
    dsd_if_audio_spec spec;
    if (dsd_if_audio_spec_parse(destination, &spec, NULL, 0U) != 0) {
        return;
    }
    save->has_input = 1;
    save->input_source = DSDCFG_INPUT_IFAUDIO;
    DSD_SNPRINTF(save->if_device, sizeof save->if_device, "%s", spec.device);
    save->if_device_is_set = 1;
    save->if_freq[0] = '\0';
    if (spec.freq_hz != 0U) {
        DSD_SNPRINTF(save->if_freq, sizeof save->if_freq, "%u", spec.freq_hz);
    }
    save->if_freq_is_set = 1;
}

/* The save the RTL-SDR row leaves when it opens a remembered fixed live stream (svc_rtl_row_destination(), issue #743):
   the stream as the input, by its kind (dsd_opts_audio_in_dev_fixed_stream_kind()), the rest as it stands. @p ctx is
   the row's destination (const char*). */
static void
ui_next_start_rtl_row_input(dsdneoUserConfig* save, const void* ctx) {
    const char* destination = (const char*)ctx;
    switch (dsd_opts_audio_in_dev_fixed_stream_kind(destination)) {
        case DSD_FIXED_STREAM_NONE: return;
        case DSD_FIXED_STREAM_IQ: ui_next_start_rtl_row_iq_stream(save, destination); return;
        case DSD_FIXED_STREAM_IF_AUDIO: ui_next_start_rtl_row_if_audio(save, destination); return;
    }
}

/* The RTL-SDR row reopens the radio a switch to PCM left, a fixed live stream included (a raw I/Q stream, issue #743),
   so a save it leaves must start (issue #671, D8): a stream beside trunking, the -Y scanner or a trunk scan is refused
   before anything changes, the rule on the status line. */
static int
ui_rtl_row_refused_for_next_start(const dsd_opts* opts, dsd_state* state, int cmd_id) {
    if (cmd_id != DSD_APP_CMD_RTL_ENABLE_INPUT) {
        return 0;
    }
    char destination[sizeof opts->audio_in_dev];
    svc_rtl_row_destination(opts, destination, sizeof destination);
    char why[256];
    if (!dsd_opts_audio_in_dev_is_fixed_stream_spec(destination)
        || svc_check_next_start(opts, state, ui_next_start_rtl_row_input, destination, why, sizeof why) == 0) {
        return 0;
    }
    LOG_WARN("Input not switched: %s.\n", why);
    why[strcspn(why, ";")] = '\0';
    ui_set_toast(state, 5, "Refused: %s", why);
    return 1;
}

/* Input > Switch source > RTL-SDR or > Airspy opens a device at the DSP bandwidth (an Airspy's capture rate stepped to
   it, issue #806), so an explicit analog width that bandwidth cannot filter is refused before the running input is torn
   down: the new stream's start would refuse it and leave none (issue #578). DSD_NEO_CHANNEL_LPF=0, which turns off the
   filter an explicit width or the AM default needs, is asked first. */
#ifdef USE_RADIO
/* The RTL-SDR row's way back to a remembered fixed live stream (issues #743, #947), checked before the input it leaves
   is closed: a connected rigctl peer would stay on beside it and give it a frequency the stream's own source (the
   sending program, the receiver) never tuned to, so the row is refused while rigctl is on; and a receiver's IF audio
   input whose IF band cannot carry the analog monitor the session runs at the DSP rate it is planned to
   (svc_if_audio_planned_band_refusal()), whose start would fail, is refused too. 1 when refused, with the toast set. */
static int
ui_rtl_row_fixed_stream_refused(const dsd_opts* opts, dsd_state* state, int cmd_id) {
    if (cmd_id != DSD_APP_CMD_RTL_ENABLE_INPUT) {
        return 0;
    }
    char destination[sizeof opts->audio_in_dev];
    svc_rtl_row_destination(opts, destination, sizeof destination);
    if (!dsd_opts_audio_in_dev_is_fixed_stream_spec(destination)) {
        return 0;
    }
    const dsd_fixed_stream_words* words =
        dsd_fixed_stream_words_of(dsd_opts_audio_in_dev_fixed_stream_kind(destination));
    if (opts->use_rigctl == 1) {
        ui_set_toast(state, 5, "Refused: rigctl tunes no %s (%s picks the channel); disconnect rigctl first",
                     words->name, words->picker);
        return 1;
    }
    if (!dsd_opts_audio_in_dev_is_if_audio_spec(destination) || !dsd_opts_is_analog_family(opts)) {
        return 0;
    }
    const int kind = opts->analog_demod == DSD_ANALOG_DEMOD_AM ? DSD_ANALOG_DEMOD_AM : DSD_ANALOG_DEMOD_FM;
    char why[256];
    if (!svc_if_audio_planned_band_refusal(opts, destination, kind,
                                           dsd_scan_mode_configured_analog_width(opts, state, kind),
                                           opts->rtl_dsp_bw_khz, opts->frame_tetra == 1, why, sizeof why)) {
        return 0;
    }
    ui_set_toast(state, 5, "Refused: %s", why);
    return 1;
}
#endif

static int
ui_cmd_rtl_enable_input_refused(const dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state) {
        return 0;
    }
    if (ui_rtl_row_refused_for_next_start(opts, state, c->id)) {
        return 1;
    }
#ifdef USE_RADIO
    if (ui_rtl_row_fixed_stream_refused(opts, state, c->id)) {
        return 1;
    }
#endif
    char why[128];
    const int check = c->id == DSD_APP_CMD_AIRSPY_ENABLE_INPUT
                          ? svc_check_airspy_input_analog_width(opts, state, why, sizeof why)
                          : svc_check_rtl_input_analog_width(opts, state, why, sizeof why);
    if (check == 0) {
        return 0;
    }
    ui_set_toast(state, 5, "Refused: %s", why);
    return 1;
}

/* Input > Switch source, or a DSP bandwidth change, whose start failed on the new input or settings (issue #578): a
   width the rate the device delivered cannot filter, or a device that did not open. The command never leaves the
   session without the input it had: the reason is taken while the options still describe the input that failed
   (svc_describe_start_failure(), into @p why), then the input that ran before (@p before) is put back and running
   again (svc_rtl_restart_recovery_locked(), which sets @p out_capture_stopped): a PCM input as it was (a switch never
   closed it; a radio stream that ran behind it, recording, stays stopped, and the capture with it), an RTL-family one
   started again without the I/Q capture that would write over its recording, and either with the input failure the
   session had latched before the change. It is the input that ran, so nothing is reset as for a new one
   (ui_input_switched()); under a scan row, the row's profile is asked of the restarted stream once the command has run
   (ui_publish_row_to_started_stream()). Caller holds the P25 SM tick guard. Returns 1 when the start refused its width,
   0 when it failed for another reason. */
static int
ui_radio_start_failed_locked(dsd_opts* opts, dsd_state* state, const ui_radio_input* before, char* why, size_t why_size,
                             int* out_capture_stopped) {
    *out_capture_stopped = 0;
    const int refused = svc_describe_start_failure(opts, why, why_size);
    if (before->running) {
        ui_restore_radio_input(opts, before);
        (void)svc_rtl_restart_recovery_locked(opts, state, before->stream_running, before->iq_capture_requested,
                                              &before->failure, out_capture_stopped);
    }
    return refused;
}

/* The rate the symbol timing is in under a PCM input, for the radio output's rescale to start from (issue #634); 0
   under the radio. */
static int
ui_pcm_timing_rate_hz(const dsd_opts* opts) {
    return opts->audio_in_type != AUDIO_IN_RTL ? dsd_opts_current_input_timing_rate(opts) : 0;
}

/* The device a Switch source radio row opens: the Airspy row's own spec, or for the RTL-SDR row the radio a switch to
   PCM left (issue #634), else an RTL-SDR (svc_rtl_row_destination()). */
static void
ui_radio_row_set_device(dsd_opts* opts, int cmd_id) {
    if (cmd_id == DSD_APP_CMD_AIRSPY_ENABLE_INPUT) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "airspy%s%s",
                     opts->airspy.serial[0] ? ":serial=" : "", opts->airspy.serial);
        opts->rtltcp_enabled = 0;
        opts->rtlsdr_ppm_error = 0; /* an Airspy takes no correction: the previous receiver's stays with it */
        return;
    }
    char destination[sizeof opts->audio_in_dev];
    svc_rtl_row_destination(opts, destination, sizeof destination);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", destination);
    /* The backend flag follows the device, as a config's input does: an Airspy run since cleared it, and the retune
       settling reads it (an rtl_tcp stream is buffered). */
    opts->rtltcp_enabled = dsd_opts_audio_in_dev_is_rtltcp_spec(destination) ? 1 : 0;
}

/* A radio row's stream replaced the input: the PCM input it replaced is closed, as an input switch closes the input it
   replaces (its file, or its UDP socket and receive thread with the port); the radio output's rescale starts from the
   rate the timing is in; and the engine ends the reception before it decodes the new stream. */
static void
ui_radio_row_took_over(dsd_opts* opts, dsd_state* state, int pcm_timing_rate_hz) {
    closeAudioInDevice(opts);
    if (pcm_timing_rate_hz > 0) {
        dsd_symbol_note_timing_rate(pcm_timing_rate_hz);
    }
    dsd_engine_note_input_replaced(state);
}

/* The RTL-SDR row reopens a receiver's IF audio input over a Pulse input (issue #947): the Pulse input may hold the same
   sound card, which some hosts open once, so it is closed before the IF input opens. Returns 1 when it was. */
static int
ui_release_pulse_for_if_audio(dsd_opts* opts, const ui_radio_input* before) {
    if (before->audio_in_type != AUDIO_IN_PULSE || !dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev)) {
        return 0;
    }
    closeAudioInput(opts);
    return 1;
}

/* A row whose IF audio input did not start, over the Pulse input it closed for it (ui_release_pulse_for_if_audio()),
   once the options describe that Pulse input again: it opens again. The audio it missed while closed is a gap, as a
   UDP input a failed switch restarted has (DSD_AUDIO_INPUT_RESTARTED): its staged samples go, and the engine ends the
   reception at a restored boundary before it decodes the reopened device. Returns 0, or -1 when it did not open, and
   no input runs, which the engine is told. */
static int
ui_restore_released_pulse(dsd_opts* opts, dsd_state* state) {
    if (opts->audio_in_type == AUDIO_IN_PULSE && openAudioInput(opts) == 0) {
        dsd_opts_reset_pcm_input_state(opts);
        dsd_engine_note_input_restored(state);
        return 0;
    }
    LOG_ERROR("The Pulse input did not open again after the IF audio input failed to start; no input runs.\n");
    dsd_engine_note_input_replaced(state);
    ui_input_left(opts, state);
    return -1;
}

/*
 * The input a radio row leaves for an I/Q replay (issue #743): the RTL-SDR row reopens the replay a switch to PCM left
 * (svc_rtl_row_destination()), and the replay session saves the input it ran until then, the last one a save could
 * describe, so leaving the replay and coming back never drops the [input] from the save. Its copy, in *@p out, is made
 * before the row switches, and checked (issue #1027 B27): an input whose value the config cannot hold whole (a -i path
 * past file_path's 1023 bytes, say) has no [input] the replay could save, so the row is refused naming the key, the
 * input running on, as it is when the copy cannot be allocated. 0, *@p out NULL when the row opens no replay or the
 * session already runs one; -1 when the row is refused (its toast set).
 */
static int
ui_input_left_for_replay(const dsd_opts* opts, dsd_state* state, int cmd_id, dsdneoUserConfig** out) {
    *out = NULL;
    if (cmd_id != DSD_APP_CMD_RTL_ENABLE_INPUT || dsd_opts_input_saves_loaded_input(opts)) {
        return 0;
    }
    char destination[sizeof opts->audio_in_dev];
    svc_rtl_row_destination(opts, destination, sizeof destination);
    if (!dsd_opts_audio_in_dev_saves_loaded_input(destination)) {
        return 0;
    }
    dsdneoUserConfig* left = (dsdneoUserConfig*)malloc(sizeof *left);
    if (!left) {
        LOG_WARN("Input: out of memory keeping the input before the replay; the input is left as it is.\n");
        ui_set_toast(state, 5, "Failed: RTL input -> out of memory; input unchanged");
        return -1;
    }
    dsd_snapshot_opts_to_user_config(opts, state, left);
    const char* key = dsd_user_config_unholdable_key(left);
    if (key != NULL) {
        LOG_WARN(
            "Input: the input before the replay has a %s longer than the config can hold whole, which a save of the "
            "replay could not write; the input is left as it is.\n",
            key);
        ui_set_toast(state, 5, "Refused: RTL input -> %s too long to save; input unchanged", key);
        DSD_SECURE_ZERO(left, sizeof *left);
        free(left);
        return -1;
    }
    *out = left;
    return 0;
}

/* The replay the row opened saves @p left (ui_input_left_for_replay()); a start that failed put the input back. */
static void
ui_keep_input_left_for_replay(const dsd_opts* opts, dsd_state* state, dsdneoUserConfig* left) {
    if (!left) {
        return;
    }
    if (dsd_opts_input_saves_loaded_input(opts) && dsd_user_config_retain_input(state, left) != 0) {
        LOG_WARN("Input: out of memory keeping the input before the replay; a save writes no [input].\n");
    }
    DSD_SECURE_ZERO(left, sizeof *left);
    free(left);
}

/* A radio row's stream took over: ui_input_switched(), but from a radio input (@p from_radio) the stream start has
   decided about the level and its warning's cooldown, which stay (dsd_engine_note_stream_source()). */
static int
ui_radio_row_input_switched(dsd_opts* opts, dsd_state* state, int from_radio) {
    if (!from_radio) {
        return ui_input_switched(opts, state);
    }
    ui_input_left_keep_level(opts, state);
    return ui_reconfigure_output_for_input_policy(opts, state);
}

/* Input > Switch source > RTL-SDR or Airspy. The watchdog reads the input, and may retune it, while it holds the P25 SM
   tick guard, so the switch holds that guard from the copy of the input it would put back, through its rewrite of the
   input and its start, and, when the start fails, on through putting back the input that ran and starting it again
   (issue #578): nothing the watchdog reads is read or written outside it, as a config apply's reopen holds it
   throughout. A copy taken before the guard could miss a retune the watchdog completed in between, which putting it
   back would undo while the trunking state follows the retune. A scan in force refuses the switch, as the PCM rows
   refuse it (ui_input_switch_refused(), issue #634): a running -Y scan, or a trunk scan's coordinator, paused or not.
   A paused -Y scan does not: a switch that runs stops it (ui_input_switch_ends_paused_scan()). */
/* A radio row whose destination (@p label, svc_radio_input_label()) did not start after it stopped the IF audio input
   (issue #947), for 5 s: the way back first, then why (@p why, which names the destination). A reason too long for
   the toast after the way back (a width refusal's fix) gives way to the input's name; the log holds the rest. */
static void
ui_set_if_audio_lost_toast(dsd_state* state, const char* label, const char* why) {
    static const char k_way_back[] = "Failed: the IF audio input stopped, choose it again to reopen it; ";
    if (sizeof k_way_back - 1U + strlen(why) < sizeof state->ui_msg) {
        ui_set_toast(state, 5, "%s%s", k_way_back, why);
    } else {
        ui_set_toast(state, 5, "%sthe %s input did not start (see log)", k_way_back, label);
    }
}

/* What a radio row's start did (ui_radio_row_start_locked()), for its toast. */
typedef struct {
    int rc;
    int failed;
    int refused;
    int capture_stopped;
    int output_failed;
    int pulse_lost;
    int if_audio_lost;
    /* The input the row tried, as its toast names it (svc_radio_input_label()), taken before a failed start puts the
       input that ran back. */
    const char* label;
    char why[128];
} ui_radio_row_outcome;

/* The radio row's start under the P25 SM tick guard: the device the row opens, a Pulse input closed first for an IF
   audio input (ui_release_pulse_for_if_audio()) and opened again when it does not start, the input that ran put back
   on a failure, and on success the PCM input it replaced closed and the output following the new input. */
static void
ui_radio_row_start_locked(dsd_opts* opts, dsd_state* state, int cmd_id, ui_radio_row_outcome* out) {
    /* From a radio input, the stream start decides whether the level and its warning's cooldown go: another dongle or
       device is another source, the one that runs reselected is not (dsd_engine_note_stream_source()). */
    const int from_radio = opts->audio_in_type == AUDIO_IN_RTL;
    ui_radio_input before;
    ui_capture_radio_input(opts, state, &before);
    /* A running IF audio input the row stops (issue #947) is not started again when the destination fails: as for a PCM
       destination (svc_switch_input_request()), no input runs, its row reopens it. */
    const int if_audio_ran = dsd_opts_input_is_if_audio(opts) && state->rtl_ctx != NULL;
    const int pcm_timing_rate_hz = ui_pcm_timing_rate_hz(opts);
    ui_radio_row_set_device(opts, cmd_id);
    out->label = svc_radio_input_label(opts);
    const int pulse_released = ui_release_pulse_for_if_audio(opts, &before);
    out->rc = svc_rtl_enable_input_locked(opts, state);
    out->failed = out->rc != 0 && !ui_rc_is_not_supported(out->rc);
    /* The failure the attempted open latched, for a Pulse input that then does not open again (below). */
    dsd_input_failure_record attempted;
    dsd_input_failure_get_record(&attempted);
    if (out->failed && if_audio_ran) {
        out->refused = svc_describe_start_failure(opts, out->why, sizeof out->why);
        ui_restore_radio_input(opts, &before); /* selected, stopped: the row names it, and choosing it reopens it */
        LOG_ERROR("Input switch: the new radio input did not start, and the IF audio input it replaced is stopped; no "
                  "input runs. Choose the IF audio input again to reopen it.\n");
        dsd_engine_note_input_replaced(state);
        ui_input_left(opts, state);
        out->if_audio_lost = 1;
    } else if (out->failed) {
        out->refused =
            ui_radio_start_failed_locked(opts, state, &before, out->why, sizeof out->why, &out->capture_stopped);
    } else if (out->rc != 0 && pulse_released) {
        ui_restore_radio_input(opts, &before);
    }
    if (out->rc != 0 && pulse_released) {
        /* The recovery put back the latch from before (the Pulse input ran, so nothing failed), which holds only if
           Pulse opens again. One that does not, and reports nothing of its own, leaves no input: the attempted open's
           failure goes back, unless anything wrote the latch since (issue #1027). */
        dsd_input_failure_record recovered;
        dsd_input_failure_get_record(&recovered);
        out->pulse_lost = ui_restore_released_pulse(opts, state) != 0;
        if (out->pulse_lost && out->failed) {
            (void)dsd_input_failure_restore_if_unchanged(recovered.generation, &attempted, 0, NULL);
        }
    } else if (out->rc == 0) {
        ui_radio_row_took_over(opts, state, pcm_timing_rate_hz);
        ui_input_switch_ends_paused_scan(opts, state);
        /* The output follows the new input under the guard too: the watchdog may flush audio into the stream a
           reconfigure closes (issue #634). */
        out->output_failed = ui_radio_row_input_switched(opts, state, from_radio) != 0;
    }
}

/* What a radio row's start (@p out) says, and the command's status. */
static int
ui_rtl_enable_input_result(dsd_state* state, const ui_radio_row_outcome* out) {
    int result = ui_cmd_apply_status_from_service_rc(out->rc);
    if (out->rc == 0) {
        if (!out->output_failed) {
            /* The input that opened, by its kind (issue #1027): an IF audio input, an I/Q stream or replay, a SoapySDR
               device or an rtl_tcp server, not "RTL" for all of them. */
            ui_set_toast(state, 3, "Applied: %s input enabled", out->label);
        } else {
            result = UI_CMD_APPLY_FAILED;
        }
    } else if (out->pulse_lost) {
        ui_set_toast(state, 5, "Failed: the IF audio input did not start, and the Pulse input did not open again");
    } else if (out->if_audio_lost) {
        ui_set_if_audio_lost_toast(state, out->label, out->why);
        g_ui_input_loss_said = 1;
    } else if (!out->failed) {
        ui_set_toast(state, 3, "Unsupported: active radio backend cannot enable RTL input");
    } else {
        ui_set_rollback_toast(state, out->refused ? "Refused: " : "Failed: ", out->why, out->capture_stopped);
    }
    return result;
}

static int
ui_cmd_handle_rtl_enable_input(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (opts && state && ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    if (ui_cmd_rtl_enable_input_refused(opts, state, c)) {
        return UI_CMD_APPLY_FAILED;
    }
    if (!opts || !state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    ui_radio_row_outcome out;
    DSD_MEMSET(&out, 0, sizeof out);
    dsdneoUserConfig* left_for_replay = NULL;
    if (ui_input_left_for_replay(opts, state, c->id, &left_for_replay) != 0) {
        return UI_CMD_APPLY_FAILED;
    }
    p25_sm_tick_guard_enter();
    ui_radio_row_start_locked(opts, state, c->id, &out);
    p25_sm_tick_guard_leave();
    ui_keep_input_left_for_replay(opts, state, left_for_replay);
    return ui_rtl_enable_input_result(state, &out);
}

/* Restart the radio input's stream, the toast naming the input by its kind (issue #1027). A restart asked while a PCM
   input is selected restarts nothing, so it is a no-op before anything is torn down: a radio stream running behind the
   PCM input, and its I/Q capture, run on (B15). */
static int
ui_cmd_handle_rtl_restart(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && opts && opts->audio_in_type != AUDIO_IN_RTL) {
        ui_set_toast(state, 3, "Restart skipped: PCM input selected");
        return result;
    }
    if (state) {
        const int capture_before = opts && opts->iq_capture_requested;
        const char* label = svc_radio_input_label(opts);
        int rc = svc_rtl_restart(opts, state);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "Applied: %s input restarted", label);
        } else if (ui_rc_is_not_supported(rc)) {
            ui_set_toast(state, 3, "Unsupported: active radio backend cannot restart stream");
        } else {
            char what[64];
            DSD_SNPRINTF(what, sizeof what, "%s input restart", label);
            ui_set_failed_restart_toast(state, opts, capture_before, what);
        }
    }
    return result;
}

/* The most of a serial a device change's toast names: the failure toast around it, with its note of a stopped I/Q
   capture, still fits the toast (ui_set_rollback_toast() drops the note otherwise). A longer serial is shown cut, with
   "..." in the room left; the log names it whole. */
enum { UI_RTL_TOAST_SERIAL_MAX = 48 };

_Static_assert(sizeof("Failed: RTL device -> serial  (see log); I/Q capture stopped") + UI_RTL_TOAST_SERIAL_MAX
                   <= sizeof(((dsd_state*)0)->ui_msg),
               "a device change's failure toast keeps its capture note");

/* The RTL-SDR a device change selects, as its toasts name it: "serial <sn>" or "index <n>". */
static void
ui_rtl_device_what(int index, const char* serial, char* out, size_t out_size) {
    if (serial && strlen(serial) > (size_t)UI_RTL_TOAST_SERIAL_MAX) {
        DSD_SNPRINTF(out, out_size, "serial %.*s...", UI_RTL_TOAST_SERIAL_MAX - 3, serial);
    } else if (serial && serial[0] != '\0') {
        DSD_SNPRINTF(out, out_size, "serial %s", serial);
    } else {
        DSD_SNPRINTF(out, out_size, "index %d", index < 0 ? 0 : index);
    }
}

/* RTL_SET_DEV and RTL_SET_DEV_SERIAL: svc_rtl_set_device(), which puts the dongle that ran back when the new one does
   not start; its toast says so with the note of an I/Q capture that restart turned off. */
static int
ui_rtl_set_device(dsd_opts* opts, dsd_state* state, int index, const char* serial) {
    if (ui_cmd_refuse_fixed_tuner_control(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    char what[DSD_RTL_SERIAL_MAX + 32];
    ui_rtl_device_what(index, serial, what, sizeof what);
    int capture_stopped = 0;
    const int rc = svc_rtl_set_device(opts, state, index, serial, &capture_stopped);
    if (rc == 0) {
        ui_set_toast(state, 3, "Applied: RTL device -> %s", what);
    } else if (ui_rc_is_not_supported(rc)) {
        ui_set_toast(state, 3, "Unsupported: this radio source has no RTL-SDR device to select");
    } else {
        char why[DSD_RTL_SERIAL_MAX + 64];
        DSD_SNPRINTF(why, sizeof why, "RTL device -> %s (see log)", what);
        ui_set_rollback_toast(state, "Failed: ", why, capture_stopped);
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
ui_cmd_handle_rtl_set_dev(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t v = 0;
    if (!state || !ui_cmd_parse_i32_payload(c, &v)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    return ui_rtl_set_device(opts, state, (int)v, NULL);
}

/* A serial, whole and as the rule allows (dsd_rtl_serial_is_valid()): one cut short or refused would name another
   dongle, so it changes nothing. The payload is the serial and its NUL, as the typed setter and the API send it: one
   with no NUL inside its declared length is framed wrong (the first bytes of a longer serial), refused before
   anything changes, never completed with a NUL here. A serial of digits stays a serial: the command says it is one. */
static int
ui_cmd_handle_rtl_set_dev_serial(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char serial[DSD_RTL_SERIAL_MAX + 1];
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (c->n == 0U || !memchr(c->data, '\0', c->n) || !ui_cmd_copy_payload_path(c, serial, sizeof serial)
        || !dsd_rtl_serial_is_valid(serial)) {
        ui_set_toast(state, 4, "Refused: not an RTL-SDR serial (up to %d printable characters, no ':' or '\"')",
                     DSD_RTL_SERIAL_MAX);
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    return ui_rtl_set_device(opts, state, opts->rtl_dev_index, serial);
}

static int
apply_cmd_io_and_import_rtl_a(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_AIRSPY_ENABLE_INPUT, ui_cmd_handle_rtl_enable_input},
        {DSD_APP_CMD_RTL_ENABLE_INPUT, ui_cmd_handle_rtl_enable_input},
        {DSD_APP_CMD_RTL_RESTART, ui_cmd_handle_rtl_restart},
        {DSD_APP_CMD_RTL_SET_DEV, ui_cmd_handle_rtl_set_dev},
        {DSD_APP_CMD_RTL_SET_DEV_SERIAL, ui_cmd_handle_rtl_set_dev_serial},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}
#endif /* USE_RADIO */

/* The frequency entry, on every build: a radio-off build tunes a rigctl peer with it (issue #671). */
static int cc_has_active_p25_context(const dsd_opts* opts, const dsd_state* state);

static int
manual_frequency_selects_p25_cc(const dsd_opts* opts, const dsd_state* state) {
    if (opts->trunk_enable != 1 || (opts->frame_p25p1 != 1 && opts->frame_p25p2 != 1)) {
        return 0;
    }
    /* Before any protocol is proven, the P25 startup control-channel hunt of -ft or Auto owns the receiver and no P25
       recovery would time a selected control channel out: the entry is an operator move, which restarts the hunt's
       window on the new frequency without declaring it the control channel (issue #703). */
    if (!dsd_trunk_p25_recovery_allowed(opts, state) && dsd_trunk_p25_cold_start_presumed(opts, state)
        && dsd_state_trunk_cold_start_eligible(opts, state)) {
        return 0;
    }
    if (cc_has_active_p25_context(opts, state)) {
        return 1;
    }
    if (state->synctype != DSD_SYNC_NONE || state->lastsynctype != DSD_SYNC_NONE) {
        return 0;
    }
    // A learned CC type survives P25 sync loss; noCarrier retires it after
    // another trunking protocol takes over. The shared frequency alone is not
    // P25 evidence, since DMR/NXDN/EDACS also use that anchor.
    if (state->p25_cc_freq > 0 && (state->p25_cc_is_tdma == 0 || state->p25_cc_is_tdma == 1)) {
        return 1;
    }
    const dsdneoUserDecodeMode mode = dsd_infer_decode_mode_preset_exact(opts);
    return mode == DSDCFG_MODE_P25P1 || mode == DSDCFG_MODE_P25P2;
}

static int
ui_cmd_handle_p25_cc_selection(dsd_opts* opts, dsd_state* state, uint32_t hz) {
    /* The selection stores a long trunk frequency and refuses one past the trunk ceiling; refused here first, a
       frequency past what a 32-bit long holds never reaches that conversion (issue #671). */
    if (hz > (uint32_t)DSD_TRUNK_FREQ_MAX_HZ) {
        ui_set_toast(state, 4, "Above 2147.483647 MHz, the trunking limit");
        return UI_CMD_APPLY_FAILED;
    }
    const int same_system = ui_move_is_same_p25_system(state, (long)hz); // before the selection stores it
    const dsd_trunk_tune_result result = p25_sm_select_control_channel(p25_sm_get_ctx(), opts, state, (long)hz);
    /* The selection stores and tunes this frequency as it is, so it names the one selected whatever the result. */
    char mhz[16];
    (void)ui_toast_mhz(hz, mhz, sizeof mhz);
    if (dsd_trunk_tune_result_is_ok(result)) {
        /* A new channel (issue #671): the selection dropped the modulation votes; the tone heard on the old one goes
           as the frequency entry's other branch drops it. */
        dsd_analog_rx_reset(state);
        /* the selection ended the calls left; only the system's own control channel keeps its tuning (issue #903) */
        ui_user_move_leaves_network(opts, state, g_apply_cmd_guard_held, same_system,
                                    same_system ? DSD_TUNING_MOVE_TRUNK_FOLLOW : DSD_TUNING_MOVE_OTHER);
        ui_set_toast(state, 3, "%s: P25 control channel -> %s MHz",
                     result == DSD_TRUNK_TUNE_RESULT_PENDING ? "Accepted (pending)" : "Applied", mhz);
        return UI_CMD_APPLY_COMPLETED;
    }
    ui_set_toast(state, 4, "%s: P25 control channel -> %s MHz",
                 result == DSD_TRUNK_TUNE_RESULT_DEFERRED ? "Deferred; retry" : "Failed", mhz);
    return UI_CMD_APPLY_FAILED;
}

#ifdef DSD_NEO_TEST_HOOKS
/* A test's stand-in for the frequency entry's tune leg (dsd_app_command_test_set_tune_leg()): portable, where a
   link-time wrap of the io/control tune is not. */
static svc_tune_leg_fn g_test_tune_leg;

void
dsd_app_command_test_set_tune_leg(int (*tune_leg)(dsd_opts* opts, dsd_state* state, uint32_t hz)) {
    g_test_tune_leg = tune_leg;
}
#endif

/* The frequency entry's tune, without the carrier boundary its caller runs (svc_rtl_tune_only()). */
static int
ui_cmd_tune_leg(dsd_opts* opts, dsd_state* state, uint32_t hz) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_test_tune_leg) {
        return g_test_tune_leg(opts, state, hz);
    }
#endif
    return svc_rtl_tune_only(opts, state, hz);
}

/* An accepted frequency entry pauses a running -Y scan, typed or untyped, and takes back a resume still waiting on its
   row (issue #671): the tune came first, so the row's calls ended under its label and keys, and the pause keeps the
   list, cursor, avoids and session edits for a resume. A spectrum tap and a Signal search start take back a pending
   resume the same way. Under the P25 SM tick guard, which none of these (not guarded commands) holds, so it is taken
   here. Returns 1 when it paused the scan. */
static int
ui_cmd_pause_channel_scan_after_tune(dsd_opts* opts, dsd_state* state) {
    if (!dsd_channel_scan_owns_tuner(opts, state)) {
        return 0;
    }
    p25_sm_tick_guard_enter();
    (void)svc_pause_channel_scan(opts, state, 0);
    p25_sm_tick_guard_leave();
    return 1;
}

/* A Signal search start over a -Y resume still waiting on its row (issue #671): the search takes the receiver from it,
   as a frequency entry does, and the scan stays paused. The start's commit hook (dsd_engine_signal_search_start_with_
   commit()), so only a start that goes on takes it back, past every check and everything the start can fail on, and
   before the start captures the settings the search puts back when it stops, so a typed row's staged tune and scopes
   never become them (issue #748 B13). A running -Y scan refuses the search instead, so only a pending resume is taken
   back. */
void
dsd_app_signal_search_take_back_scan_resume(dsd_opts* opts, dsd_state* state, void* user) {
    (void)user;
    if (opts && state && state->lcn_scan_resume_pending) {
        (void)ui_cmd_pause_channel_scan_after_tune(opts, state);
    }
}

/* A frequency payload the tuner cannot take, toasted: 0. Every other uint32_t reaches the tuner as it is, on every
   build (issue #671). Returns 1 with the command status in *status when the payload is refused. */
static int
ui_cmd_freq_payload_refused(dsd_state* state, uint32_t v, int* status) {
    if (v == 0) {
        ui_set_toast(state, 3, "Invalid frequency");
        *status = UI_CMD_APPLY_INVALID_PAYLOAD;
        return 1;
    }
    return 0;
}

/* The frequency entry's refusals, each toasted: a replay, a frequency out of range. A scan never refuses it: an
   accepted entry pauses the scan (issue #671). Returns 1 with the command status in *status when the entry is
   refused. */
static int
ui_cmd_rtl_set_freq_refused(const dsd_opts* opts, dsd_state* state, uint32_t v, int* status) {
    if (ui_cmd_refuse_fixed_tuning(opts, state)) {
        *status = UI_CMD_APPLY_FAILED;
        return 1;
    }
    return ui_cmd_freq_payload_refused(state, v, status);
}

#ifdef USE_RADIO
/* The toast a radio command's refusal leaves when the radio stream is unavailable (svc_radio_control_unavailable_text()).
   A build without radio support has no stream to be unavailable: a rigctl peer's refusal is the plain failure. */
static int
ui_cmd_radio_unavailable_toast(dsd_state* state, int rc) {
    const char* unavailable = svc_radio_control_unavailable_text(rc);
    if (!unavailable) {
        return 0;
    }
    ui_set_toast(state, 4, "Failed: %s", unavailable);
    return 1;
}
#endif

/* A success names @p applied, the frequency the controller applied (a coalesced request can land on another than
   @p v); a pending, deferred or failed tune names the one asked for. An accepted entry on the frequency of a row the
   scan cannot take (@p match, issue #644 D5) says why it stayed a plain tune. */
static void
ui_cmd_rtl_set_freq_toast(const dsd_opts* opts, dsd_state* state, int rc, uint32_t v, uint32_t applied, int scan_paused,
                          const dsd_scan_entry_match_t* match) {
    char mhz[16];
    if (rc == 0) {
        ui_set_toast(state, 3, "Applied: frequency -> %s MHz%s", ui_toast_mhz(applied, mhz, sizeof mhz),
                     scan_paused ? "; scan paused" : "");
        svc_scan_entry_toast_reason(opts, state, match);
    } else if (rc == RTL_STREAM_TUNE_TIMEOUT) {
        ui_set_toast(state, 3, "Accepted: frequency -> %s MHz (pending)%s", ui_toast_mhz(v, mhz, sizeof mhz),
                     scan_paused ? "; scan paused" : "");
        svc_scan_entry_toast_reason(opts, state, match);
    } else if (rc == RTL_STREAM_TUNE_DEFERRED) {
        ui_set_toast(state, 4, "Deferred; retry: frequency -> %s MHz", ui_toast_mhz(v, mhz, sizeof mhz));
    } else if (ui_rc_is_not_supported(rc)) {
        ui_set_toast(state, 3, "Unsupported: frequency control not available on active backend");
    } else {
#ifdef USE_RADIO
        if (ui_cmd_radio_unavailable_toast(state, rc)) {
            return;
        }
#endif
        ui_set_toast(state, 4, "Failed: frequency -> %s MHz", ui_toast_mhz(v, mhz, sizeof mhz));
    }
}

/* The entry's tune: over a running trunk scan, the tune and the scan's pause as one guarded step
   (svc_pause_trunk_scan_for_tune()); otherwise the tune, its carrier boundary, and a running -Y scan's pause. Every
   accepted entry is a new channel: the modulation votes the old one cast go with it (issue #671; a typed scan's pause
   drops them again with its acquisition reset), and the tone heard on it goes now, not when the analog tap next
   notices the stream moved (issue #522). Returns the tune's result, with *scan_paused set when the entry paused a
   scan. */
static int
ui_cmd_rtl_set_freq_tune(dsd_opts* opts, dsd_state* state, uint32_t v, int* scan_paused) {
    int rc;
    *scan_paused = 0;
    const int over_trunk_scan = dsd_trunk_scan_owns_tuner(opts, state);
    int trunk_scan_paused = 0;
    if (over_trunk_scan) {
        rc = svc_pause_trunk_scan_for_tune(opts, state, v, ui_cmd_tune_leg, &trunk_scan_paused);
    } else {
        rc = ui_cmd_tune_leg(opts, state, v);
    }
    if (rc != 0 && rc != RTL_STREAM_TUNE_TIMEOUT) {
        return rc;
    }
    if (over_trunk_scan) {
        *scan_paused = trunk_scan_paused;
    } else {
        /* The receiver moved: the carrier boundary runs before anything decodes the new carrier (issue #575), the
           operator's (operator_tuned is marked below). */
        svc_operator_tune_carrier_boundary(opts, state, 0);
    }
    dsd_frame_sync_reset_mod_state();
    dsd_analog_rx_reset(state);
    if (!over_trunk_scan) {
        *scan_paused = ui_cmd_pause_channel_scan_after_tune(opts, state);
    }
    ui_mark_operator_tuned(state);
    return rc;
}

/* A frequency typed by hand that is a row of the scan in force (issue #644 D1): the scan goes to that row and holds
   it, with the row's own settings, and the status line says what that came to. A go-to still waiting on its tune is
   accepted; a refused, deferred or unprepared one fails the command. */
static int
ui_cmd_rtl_set_freq_goto(dsd_opts* opts, dsd_state* state, const dsd_scan_entry_match_t* match) {
    const int result = svc_scan_goto_entry(opts, state, match);
    return result == DSD_SCAN_GOTO_HOLDING || result == DSD_SCAN_GOTO_PENDING ? UI_CMD_APPLY_COMPLETED
                                                                              : UI_CMD_APPLY_FAILED;
}

/* A frequency the operator entered. One that is a row of the scan in force sends the scan to that row and holds it
   there (issue #644). Any other wins over a running -Y scan or trunk scan, which pauses until `y` or
   DSD_APP_CMD_SCAN_RESUME resumes it, and over nothing else. A paused scan stays paused: a second entry only tunes.
   Under -T it selects a P25 control channel (#476). A tune refused or deferred changes nothing, the scan included. */
static int
ui_cmd_handle_rtl_set_freq(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    uint32_t v = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_u32_payload(c, &v)) {
        int refused_status = UI_CMD_APPLY_FAILED;
        if (ui_cmd_rtl_set_freq_refused(opts, state, v, &refused_status)) {
            return refused_status;
        }
        dsd_scan_entry_match_t match;
        if (dsd_engine_scan_entry_match(opts, state, v, &match)) {
            return ui_cmd_rtl_set_freq_goto(opts, state, &match);
        }
        /* A trunked target parked by a running trunk scan has trunking on: the scan's branch comes first. */
        if (!dsd_trunk_scan_owns_tuner(opts, state) && manual_frequency_selects_p25_cc(opts, state)) {
            return ui_cmd_handle_p25_cc_selection(opts, state, v);
        }
        int scan_paused = 0;
        const int rc = ui_cmd_rtl_set_freq_tune(opts, state, v, &scan_paused);
        const uint32_t applied = opts->rtlsdr_center_freq; /* io_control_set_freq() caches what a success applied */
        result = ui_cmd_apply_status_from_tune_rc(rc);
        ui_cmd_rtl_set_freq_toast(opts, state, rc, v, applied, scan_paused, &match);
    }
    return result;
}

#ifdef USE_RADIO
/* Defined further down with the manual-tuning helpers; tap-to-tune needs the
 * same call-state teardown the manual return-to-CC path uses. */
static void reset_call_tracking(dsd_opts* opts, dsd_state* state, int clear_trunk_vc);

/*
 * Live retune from a spectrum tap.
 *
 * Kept separate from ui_cmd_handle_rtl_set_freq() on purpose. That one is the
 * settings-menu tune, which selects a CC during P25 trunk following; here the
 * tune is a navigation gesture, so it (a) evaluates the tuner-ownership gate at drain
 * time on the authoritative live opts rather than trusting the frontend's
 * affordance, and (b) drops the stale auto-modulation votes and per-slot call
 * state that would otherwise slow or corrupt re-acquisition in decode mode
 * "auto".
 */
/* The tap's tune and, once it is accepted, its carrier boundary (issue #575): the operator's, whom the tap marks after
   the calls the boundary ended (issue #903). */
static int
ui_cmd_tap_tune(dsd_opts* opts, dsd_state* state, uint32_t hz) {
    const int rc = svc_rtl_tune_only(opts, state, hz);
    if (rc == 0 || rc == RTL_STREAM_TUNE_TIMEOUT) {
        svc_operator_tune_carrier_boundary(opts, state, 0);
    }
    return rc;
}

static int
ui_cmd_handle_manual_tune(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    uint32_t v = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (!state || !ui_cmd_parse_u32_payload(c, &v)) {
        return result;
    }
    /* Every refusal below is a failed command with its reason toasted, as the frequency entry's are
     * (ui_cmd_handle_rtl_set_freq()). The replay's comes ahead of the owner gates: their toasts point at a release,
     * which a replay refuses too. */
    if (ui_cmd_refuse_fixed_tuning(opts, state)) {
        return UI_CMD_APPLY_FAILED;
    }
    /* The trunk scan, the owner a release cannot clear (see apply_tuner_release):
     * dsd_trunk_scan_hook_tick() runs on every engine iteration and steps targets on
     * its own, so a tap accepted under it is undone within a dwell -- and it is the
     * owner engine_trunk_tuning_owner_active() actually gates dispatch on. It comes
     * first: a trunked target it parks on runs trunking, which is the target's, so the
     * refusal names the scan, not trunking (issue #644). A paused scan owns nothing:
     * the operator holds the tuner (issue #671). */
    if (dsd_trunk_scan_owns_tuner(opts, state)) {
        ui_set_toast(state, 3, "Trunk scan active: tap-to-tune disabled");
        return UI_CMD_APPLY_FAILED;
    }
    /* Either other automatic controller owns the tuner. Trunking parks on a control
     * channel; conventional scanner mode steps the channel map on its own once
     * trunk_hangtime expires (no_carrier_step_scanner_mode_if_needed()), so a
     * tap accepted under it would be silently undone seconds later — worse than
     * a refusal, because the toast would have claimed it worked. A -Y resume
     * still waiting on its row runs nothing yet: the tap takes it back, as a
     * frequency entry does, and the scan stays paused (issue #671). */
    if (opts->trunk_enable) {
        ui_set_toast(state, 3, "Trunking active: tap-to-tune disabled");
        return UI_CMD_APPLY_FAILED;
    }
    if (opts->scanner_mode) {
        ui_set_toast(state, 3, "Scanner active: tap-to-tune disabled");
        return UI_CMD_APPLY_FAILED;
    }
    if (ui_cmd_freq_payload_refused(state, v, &result)) {
        return result;
    }
    int rc = ui_cmd_tap_tune(opts, state, v);
    const uint32_t applied = opts->rtlsdr_center_freq; /* io_control_set_freq() caches what a success applied */
    result = ui_cmd_apply_status_from_tune_rc(rc);
    char mhz[16];
    if (rc == 0 || rc == RTL_STREAM_TUNE_TIMEOUT) {
        /* Only after the tune is accepted, matching how trunk_tuning.c and the
         * manual return-to-CC path order this — never on the failure path. */
        dsd_frame_sync_reset_mod_state();
        dsd_analog_rx_reset(state); // after the tune's carrier boundary (issue #575)
        /* A resume's row still in flight then commits nothing: the pause moved the scan session. */
        const int scan_paused = ui_cmd_pause_channel_scan_after_tune(opts, state);
        reset_call_tracking(opts, state, 1);
        ui_mark_operator_tuned(state); // after the calls the tap ended, which began under the session

        const char* paused_note = scan_paused ? "; scan paused" : "";
        if (rc == 0) {
            /* The frequency the controller applied, as the frequency entry's toast names it. */
            ui_set_toast(state, 3, "Applied: tuned -> %s MHz%s", ui_toast_mhz(applied, mhz, sizeof mhz), paused_note);
        } else {
            ui_set_toast(state, 3, "Accepted: tuned -> %s MHz (pending)%s", ui_toast_mhz(v, mhz, sizeof mhz),
                         paused_note);
        }
    } else if (rc == RTL_STREAM_TUNE_DEFERRED) {
        ui_set_toast(state, 4, "Deferred; retry: tune -> %s MHz", ui_toast_mhz(v, mhz, sizeof mhz));
    } else if (ui_rc_is_not_supported(rc)) {
        ui_set_toast(state, 3, "Unsupported: frequency control not available on active backend");
    } else if (!ui_cmd_radio_unavailable_toast(state, rc)) {
        ui_set_toast(state, 4, "Failed: tune -> %s MHz", ui_toast_mhz(v, mhz, sizeof mhz));
    }
    return result;
}

static int
ui_cmd_handle_rtl_set_gain(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t v = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_i32_payload(c, &v)) {
        if (ui_cmd_refuse_fixed_tuner_control(opts, state)) {
            return UI_CMD_APPLY_UNSUPPORTED;
        }
        const int capture_before = opts && opts->iq_capture_requested;
        int rc = svc_rtl_set_gain(opts, state, v);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            dsd_app_rtl_gain_view view;
            char notice[96];
            (void)dsd_app_rtl_gain_view_get(opts, state, &view);
            (void)dsd_app_rtl_gain_view_edit_notice(&view, notice, sizeof notice);
            ui_set_toast(state, 3, "%s", notice);
        } else if (ui_rc_is_not_supported(rc)) {
            ui_set_toast(state, 3, "Unsupported: gain control not available on active backend");
        } else if (!ui_cmd_radio_unavailable_toast(state, rc)) {
            char what[32];
            DSD_SNPRINTF(what, sizeof what, "RTL gain -> %d", (int)v);
            ui_set_failed_restart_toast(state, opts, capture_before, what);
        }
    }
    return result;
}

static int
ui_cmd_handle_rtl_set_ppm(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t v = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_i32_payload(c, &v)) {
        /* The correction applies later, on the controller; a receiver that cannot take it now refuses it here, so the
           toast never claims a change that will not land. A fixed source (an I/Q replay) never takes one. */
        if (ui_cmd_refuse_fixed_tuner_control(opts, state)) {
            return UI_CMD_APPLY_UNSUPPORTED;
        }
        const char* unavailable = svc_radio_control_unavailable_text(0);
        if (unavailable) {
            ui_set_toast(state, 4, "Failed: %s", unavailable);
            return UI_CMD_APPLY_FAILED;
        }
        int rc = rtl_stream_request_ppm(opts, v);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "Applied: RTL PPM -> %d", rtl_stream_get_requested_ppm(opts));
        } else if (ui_rc_is_not_supported(rc)) {
            ui_set_toast(state, 3, "Unsupported: PPM correction not available on active backend");
        } else {
            ui_set_toast(state, 4, "Failed: RTL PPM update");
        }
    }
    return result;
}

static int
ui_cmd_handle_airspy_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || c->n != sizeof(dsd_app_airspy_setting_payload)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_app_airspy_setting_payload edit;
    DSD_MEMCPY(&edit, c->data, sizeof edit);
    if (!memchr(edit.key, '\0', sizeof edit.key) || !memchr(edit.value, '\0', sizeof edit.value)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_airspy_config config = opts->airspy;
    if (dsd_airspy_config_set(&config, edit.key, edit.value) != 0) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    int capture_stopped = 0;
    const int rc = svc_airspy_apply(opts, state, &config, &capture_stopped);
    if (rc == 0) {
        ui_set_toast(state, 3, "Applied: Airspy setting");
    } else {
        /* A reopen whose start failed started the settings it replaced again without the I/Q capture (issue #578). */
        ui_set_rollback_toast(state, "Failed: ", "Airspy setting", capture_stopped);
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
apply_cmd_io_and_import_rtl_b(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_RTL_SET_FREQ, ui_cmd_handle_rtl_set_freq}, {DSD_APP_CMD_MANUAL_TUNE, ui_cmd_handle_manual_tune},
        {DSD_APP_CMD_AIRSPY_SET, ui_cmd_handle_airspy_set},     {DSD_APP_CMD_RTL_SET_GAIN, ui_cmd_handle_rtl_set_gain},
        {DSD_APP_CMD_RTL_SET_PPM, ui_cmd_handle_rtl_set_ppm},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

/* RTL_SET_BW. The bandwidth is held to the widths in use first (svc_rtl_set_bandwidth_locked()), refused with nothing
   changed; one it takes reopens the device, whose start can still fail (issue #578): a width the rate an Airspy or
   SoapySDR device delivers at the new bandwidth cannot filter, which nothing before the reopen knows, or a device
   that does not open. That start never leaves the session without the input it had: the bandwidth, and the input it
   ran, go back and start again (ui_radio_start_failed_locked()), and the toast says why ("Refused: " for a width,
   "Failed: " otherwise). The watchdog reads the input under the P25 SM tick guard, so the command holds it from the
   copy of the input it would put back through the reopen and any rollback, as Input > Switch source does. */
static int
ui_cmd_handle_rtl_set_bw(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t v = 0;
    if (!opts || !state || !ui_cmd_parse_i32_payload(c, &v)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    char why[128];
    int refused = 0;
    int capture_stopped = 0;
    p25_sm_tick_guard_enter();
    ui_radio_input before;
    ui_capture_radio_input(opts, state, &before);
    const int rc = svc_rtl_set_bandwidth_locked(opts, state, v, why, sizeof why);
    /* A bandwidth refused before anything changed says why; a start that failed has said nothing yet. */
    const int start_failed = rc != 0 && !ui_rc_is_not_supported(rc) && why[0] == '\0';
    if (start_failed) {
        refused = ui_radio_start_failed_locked(opts, state, &before, why, sizeof why, &capture_stopped);
        if (!before.running && dsd_opts_audio_in_dev_is_if_audio_spec(before.audio_in_dev)) {
            /* No input ran to put back (the IF audio input selected but stopped, issue #1027 B19): the bandwidth goes
               back still, so the session and its save keep the one its IF band was checked at. A stopped RTL-SDR keeps
               the new bandwidth for its next start, as before. */
            dsd_opts_set_rtl_dsp_bw(opts, before.rtl_dsp_bw_khz, before.rtl_dsp_bw_source);
        }
    }
    p25_sm_tick_guard_leave();

    if (rc == 0) {
        ui_set_toast(state, 3, "Applied: RTL DSP BW -> %d kHz", (int)opts->rtl_dsp_bw_khz);
    } else if (ui_rc_is_not_supported(rc)) {
        ui_set_toast(state, 3, "Unsupported: bandwidth control not available on active backend");
    } else if (start_failed) {
        ui_set_rollback_toast(state, refused ? "Refused: " : "Failed: ", why, capture_stopped);
    } else {
        ui_set_toast(state, 5, "Refused: %s", why);
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
ui_cmd_handle_rtl_set_vol_mult(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t v = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_i32_payload(c, &v)) {
        int rc = svc_rtl_set_volume_mult(opts, v);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "Applied: RTL monitor gain -> %dX", (int)opts->rtl_volume_multiplier);
        } else if (ui_rc_is_not_supported(rc)) {
            ui_set_toast(state, 3, "Unsupported: monitor gain not available on active backend");
        } else {
            ui_set_toast(state, 4, "Failed: RTL monitor gain update");
        }
    }
    return result;
}

static int
apply_cmd_io_and_import_rtl_c(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_RTL_SET_BW, ui_cmd_handle_rtl_set_bw},
        {DSD_APP_CMD_RTL_SET_VOL_MULT, ui_cmd_handle_rtl_set_vol_mult},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

static int
ui_cmd_handle_rtl_set_bias_tee(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t on = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_i32_payload(c, &on)) {
        if (ui_cmd_refuse_fixed_tuner_control(opts, state)) {
            return UI_CMD_APPLY_UNSUPPORTED;
        }
        int rc = svc_rtl_set_bias_tee(opts, state, on);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "Applied: RTL bias tee -> %s", on ? "On" : "Off");
        } else if (ui_rc_is_not_supported(rc)) {
            ui_set_toast(state, 3, "Unsupported: bias tee control not available on active backend");
        } else if (!ui_cmd_radio_unavailable_toast(state, rc)) {
            ui_set_toast(state, 4, "Failed: RTL bias tee update");
        }
    }
    return result;
}

static int
ui_cmd_handle_rtltcp_set_autotune(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t on = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_i32_payload(c, &on)) {
        if (ui_cmd_refuse_fixed_tuner_control(opts, state)) {
            return UI_CMD_APPLY_UNSUPPORTED;
        }
        int rc = svc_rtltcp_set_autotune(opts, state, on);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "Applied: RTL-TCP adaptive networking -> %s", on ? "On" : "Off");
        } else if (ui_rc_is_not_supported(rc)) {
            ui_set_toast(state, 3, "Unsupported: RTL-TCP autotune not available on active backend");
        } else {
            ui_set_toast(state, 4, "Failed: RTL-TCP adaptive networking update");
        }
    }
    return result;
}

static int
ui_cmd_handle_rtl_set_auto_ppm(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t on = 0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_i32_payload(c, &on)) {
        if (ui_cmd_refuse_fixed_tuner_control(opts, state)) {
            return UI_CMD_APPLY_UNSUPPORTED;
        }
        int rc = svc_rtl_set_auto_ppm(opts, state, on);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "Applied: Auto PPM -> %s", on ? "On" : "Off");
        } else if (ui_rc_is_not_supported(rc)) {
            ui_set_toast(state, 3, "Unsupported: Auto PPM not available on active backend");
        } else {
            ui_set_toast(state, 4, "Failed: Auto PPM update");
        }
    }
    return result;
}

static int
apply_cmd_io_and_import_rtl_d(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_RTL_SET_BIAS_TEE, ui_cmd_handle_rtl_set_bias_tee},
        {DSD_APP_CMD_RTLTCP_SET_AUTOTUNE, ui_cmd_handle_rtltcp_set_autotune},
        {DSD_APP_CMD_RTL_SET_AUTO_PPM, ui_cmd_handle_rtl_set_auto_ppm},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}
#endif

/* The squelch commands run on every input, so they sit outside the radio guard: audio input takes a level or the
   noise squelch (issue #628). */
/* The squelch edit's toast, for either command: the setting stored, and whether a scan row still wins. */
static void
ui_cmd_toast_squelch_edit(const dsd_opts* opts, dsd_state* state, int rc) {
    if (rc == 0) {
        dsd_app_squelch_view view;
        char notice[96];
        (void)dsd_app_squelch_view_get(opts, state, &view);
        (void)dsd_app_squelch_view_edit_notice(&view, notice, sizeof notice);
        /* The AM monitor runs a noise setting as auto (issue #899 D4): the edit says so, as the startup notice does. */
        ui_set_toast(state, 3, "%s%s", notice,
                     view.noise_as_auto && view.auto_resolution == DSD_SQUELCH_RESOLVED_AM_AUTO ? "; AM runs it as auto"
                                                                                                : "");
    } else if (rc == SVC_SQL_NOISE_NEEDS_FM) {
        /* Only on AM audio: a radio input's AM monitor runs it as auto (issue #899 D4), and auto needs a radio input
           too, so AM audio takes a level. */
        ui_set_toast(state, 4, "Refused: the noise squelch needs an FM channel; AM audio takes a level");
    } else if (rc == SVC_SQL_AUTO_NEEDS_RADIO) {
        ui_set_toast(state, 4, "Refused: the auto squelch needs a radio input; audio input takes a level or noise");
    } else if (ui_rc_is_not_supported(rc)) {
        ui_set_toast(state, 3, "Unsupported: squelch control not available on active backend");
    } else {
        ui_set_toast(state, 4, "Failed: squelch update");
    }
}

static int
ui_cmd_handle_rtl_set_sql_db(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    double d = 0.0;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && ui_cmd_parse_double_payload(c, &d)) {
        int rc = svc_rtl_set_sql_db(opts, state, d);
        result = ui_cmd_apply_status_from_service_rc(rc);
        /* Report the threshold that was stored rather than the number that was asked for: a request of 0 dB switches
           the squelch off, and echoing "0.0 dB" would describe a gate at full scale instead. The command edits the
           configured default, so when a scan row overrides the squelch the notice says the row still wins. */
        ui_cmd_toast_squelch_edit(opts, state, rc);
    }
    return result;
}

static int
ui_cmd_handle_rtl_set_sql_setting(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_squelch_setting_payload payload;
    if (!state || c->n != sizeof payload) {
        return UI_CMD_APPLY_COMPLETED;
    }
    DSD_MEMCPY(&payload, c->data, sizeof payload);
    dsd_squelch_setting setting;
    setting.mode = dsd_squelch_mode_or_level(payload.mode);
    setting.margin_db = payload.margin_db;
    setting.level = payload.level;
    const int rc = svc_rtl_set_sql_setting(opts, state, &setting);
    if (payload.request_id != 0U) {
        state->squelch_request_answered = payload.request_id;
        state->squelch_request_applied = rc == 0 ? 1U : 0U;
    }
    ui_cmd_toast_squelch_edit(opts, state, rc);
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
apply_cmd_io_and_import_squelch(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_RTL_SET_SQL_DB, ui_cmd_handle_rtl_set_sql_db},
        {DSD_APP_CMD_RTL_SET_SQL_SETTING, ui_cmd_handle_rtl_set_sql_setting},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

/* Whether the command runs under the P25 SM tick guard (apply_cmd()), which the services that ask a rigctl peer for a
   passband take otherwise (svc_rigctl_follow_passband(), issue #621). */
static int command_writes_policy_store(const struct dsd_app_command* c);

/* DSD_APP_CMD_RIGCTL_SET_MOD_BW: -B, asked of a rigctl peer at once while it is the passband the FM monitor on audio
   input asks for (svc_apply_rigctl_setmod_bw(), issue #621); a refusal puts the previous -B back. */
static int
ui_cmd_handle_rigctl_set_mod_bw(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t hz = 0;
    if (!state || !ui_cmd_parse_i32_payload(c, &hz)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    /* No rigctl peer runs beside a fixed live stream (an I/Q stream, issue #743): what feeds it sets the passband. A
       replay may run beside a peer its start connected. */
    if (dsd_opts_input_is_fixed_stream(opts) && ui_cmd_refuse_fixed_tuner_control(opts, state)) {
        return UI_CMD_APPLY_FAILED;
    }
    char why[96];
    if (svc_apply_rigctl_setmod_bw(opts, state, (int)hz, command_writes_policy_store(c), why, sizeof why) != 0) {
        ui_set_toast(state, 5, "Refused: %s", why);
        return UI_CMD_APPLY_FAILED;
    }
    ui_set_toast(state, 3, "Applied: Rigctl setmod BW -> %d Hz", opts->setmod_bw);
    return UI_CMD_APPLY_COMPLETED;
}

/* 0 releases the hold. A number past 24 bits is no talkgroup or radio ID any decoder reports (<dsd-neo/core/tg_hold.h>):
   it is refused and the hold already set is kept, so no entry point can narrow it into another ID. */
static int
ui_cmd_handle_tg_hold_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    uint32_t tg = 0;
    (void)opts;
    if (!state || !ui_cmd_parse_u32_payload(c, &tg)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (tg != 0U && !dsd_tg_hold_id_valid(tg)) {
        ui_set_toast(state, 4, "Refused: TG Hold %u is not a talkgroup or radio ID (1 to %u)", tg,
                     (unsigned)DSD_TG_HOLD_ID_MAX);
        return UI_CMD_APPLY_FAILED;
    }
    svc_set_tg_hold(state, tg);
    ui_set_toast(state, 3, "Applied: TG Hold -> %u", tg);
    return UI_CMD_APPLY_COMPLETED;
}

static int
ui_cmd_handle_hangtime_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    double s = 0.0;
    if (state && ui_cmd_parse_double_payload(c, &s)) {
        svc_set_hangtime(opts, s);
        if (!dsd_trunk_scan_owns_tuner(opts, state)) {
            // A followed DMR call's hangtime is the machine's (trunk-scan targets keep their own).
            dmr_sm_note_hangtime(dmr_sm_get_ctx(), opts);
        }
        ui_set_toast(state, 3, "Applied: Hangtime -> %.3f s", opts->trunk_hangtime);
    }
    return 1;
}

static int
ui_cmd_handle_slot_pref_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t p = 0;
    if (state && ui_cmd_parse_i32_payload(c, &p)) {
        svc_set_slot_pref(opts, p);
        const char* label = (opts->slot_preference == 0) ? "Slot 1" : (opts->slot_preference == 1) ? "Slot 2" : "Auto";
        ui_set_toast(state, 3, "Applied: Slot preference -> %s", label);
    }
    return 1;
}

static int
ui_cmd_handle_slots_onoff_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t m = 0;
    if (state && ui_cmd_parse_i32_payload(c, &m)) {
        svc_set_slots_onoff(opts, m);
        ui_set_toast(state, 3, "Applied: Slot mask -> %d", (opts->slot1_on ? 1 : 0) | (opts->slot2_on ? 2 : 0));
    }
    return 1;
}

static int
ui_cmd_handle_scan_voice_only_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t on = 0;
    if (state && ui_cmd_parse_i32_payload(c, &on)) {
        svc_set_scan_voice_only(opts, on);
        ui_set_toast(state, 3, "Applied: Voice-only scan -> %s", opts->scan_voice_only ? "On" : "Off");
    }
    return 1;
}

static int
ui_cmd_handle_scan_skip_silent_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t on = 0;
    if (opts && state && ui_cmd_parse_i32_payload(c, &on)) {
        const int was_on = opts->scan_skip_silent != 0;
        svc_set_scan_skip_silent(opts, on);
        const int now_on = opts->scan_skip_silent != 0;
        dsd_scan_quiet_setting_changed(state, !was_on && now_on, was_on != now_on);
        ui_set_toast(state, 3, "Applied: Silent channel skip -> %s", opts->scan_skip_silent ? "On" : "Off");
    }
    return 1;
}

static int
ui_cmd_handle_scan_voice_qualify_ms_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t ms = 0;
    if (state && ui_cmd_parse_i32_payload(c, &ms)) {
        svc_set_scan_voice_qualify_ms(opts, ms);
        ui_set_toast(state, 3, "Applied: Voice qualify -> %d ms", opts->scan_voice_qualify_ms);
    }
    return 1;
}

static int
ui_cmd_handle_scan_voice_hold_ms_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t ms = 0;
    if (state && ui_cmd_parse_i32_payload(c, &ms)) {
        svc_set_scan_voice_hold_ms(opts, ms);
        ui_set_toast(state, 3, "Applied: Voice hold -> %d ms", opts->scan_voice_hold_ms);
    }
    return 1;
}

/* DSD_APP_CMD_NFM_BANDWIDTH_SET (issue #525) and DSD_APP_CMD_AM_BANDWIDTH_SET (issue #524): the configured width of
   analog @p kind, held to the front end while the configured preset runs that kind and handed to a running monitor of
   it, or asked of a rigctl peer that demodulates audio input while the monitor of that kind runs (issue #621,
   svc_set_analog_bandwidth()); refused with the reason, changing nothing, otherwise. */
static int
ui_cmd_handle_analog_bandwidth_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, int kind) {
    int32_t hz = 0;
    if (!state || !ui_cmd_parse_i32_payload(c, &hz)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    char why[128];
    if (svc_set_analog_bandwidth(opts, state, kind, (int)hz, command_writes_policy_store(c), why, sizeof why) != 0) {
        ui_set_toast(state, 5, "Refused: %s", why);
        return UI_CMD_APPLY_FAILED;
    }
    /* The command edits the configured width of its kind: while a scan row sets its own, the notice says the row still
       wins. */
    char notice[96];
    (void)dsd_app_analog_width_edit_notice(opts, state, kind, notice, sizeof notice);
    ui_set_toast(state, 3, "%s", notice);
    return UI_CMD_APPLY_COMPLETED;
}

static int
ui_cmd_handle_nfm_bandwidth_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    return ui_cmd_handle_analog_bandwidth_set(opts, state, c, DSD_ANALOG_DEMOD_FM);
}

static int
ui_cmd_handle_am_bandwidth_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    return ui_cmd_handle_analog_bandwidth_set(opts, state, c, DSD_ANALOG_DEMOD_AM);
}

/* The prefix of a refused tone-filter edit's toast, before the parser's reason. */
#define UI_TONE_FILTER_REFUSED "Refused: tone filter: "

_Static_assert(sizeof(((dsd_app_tone_filter_payload*)0)->list) == (size_t)DSD_TONE_LIST_TEXT_MAX + 1U,
               "the tone-filter payload holds exactly the longest list the parser reads");
/* The tone-filter toasts land in dsd_state::ui_msg whole: an edit's notice, and a refusal with the longest reason. */
_Static_assert(sizeof(((dsd_state*)0)->ui_msg) >= (size_t)DSD_APP_TONE_FILTER_NOTICE_SIZE,
               "a tone-filter edit's notice fits the toast");
_Static_assert(sizeof(((dsd_state*)0)->ui_msg)
                   >= sizeof(UI_TONE_FILTER_REFUSED) - 1U + (size_t)DSD_TONE_LIST_ERROR_SIZE,
               "a tone-filter refusal fits the toast");

/* The policy a tone-filter edit sets, checked as dsd_tone_filter_check() checks it. An edit that keeps the list
   (keep_list, the terminal's Off) takes the configured list as it stands now, on the decoder thread, so an edit or a
   loaded config queued before it is what it keeps; with no list configured it is judged as an edit without one, which
   only off takes. Returns 0 with the policy's list in @p out, -1 with the reason in @p why. */
static int
ui_tone_filter_edit_policy(const dsd_opts* opts, const dsd_state* state, const dsd_app_tone_filter_payload* edit,
                           dsd_tone_set* out, char* why, size_t why_size) {
    if (!edit->keep_list) {
        return dsd_tone_filter_check((int)edit->mode, edit->list, out, why, why_size);
    }
    dsd_tone_set kept;
    DSD_MEMSET(&kept, 0, sizeof kept);
    dsd_scan_mode_configured_tone_policy(opts, state, NULL, &kept);
    if (dsd_tone_set_count(&kept) > 0 && dsd_tone_filter_mode_name((int)edit->mode) != NULL) {
        *out = kept;
        return 0;
    }
    return dsd_tone_filter_check((int)edit->mode, "", out, why, why_size);
}

/* DSD_APP_CMD_TONE_FILTER_SET (issue #527, the live tone-filter editor): the configured CTCSS/DCS receive policy, mode
   and list, checked by the list parser and refused with the reason (by entry number, never the text), changing nothing,
   when it fails. Like the squelch and width setters it edits the configured policy without suspending a scan row
   (dsd_scan_mode_set_configured_tone_policy()): a row's own tone options stay in force until it leaves, and the notice
   says so. The monitor's tap judges by the new policy from its next read of audio. */
static int
ui_cmd_handle_tone_filter_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || c->n != sizeof(dsd_app_tone_filter_payload)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_app_tone_filter_payload edit;
    DSD_MEMCPY(&edit, c->data, sizeof edit);
    if (!memchr(edit.list, '\0', sizeof edit.list) || (edit.keep_list != 0 && edit.keep_list != 1)
        || (edit.keep_list && edit.list[0] != '\0')) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_tone_set set;
    char why[DSD_TONE_LIST_ERROR_SIZE];
    if (ui_tone_filter_edit_policy(opts, state, &edit, &set, why, sizeof why) != 0) {
        ui_set_toast(state, 5, UI_TONE_FILTER_REFUSED "%s", why);
        return UI_CMD_APPLY_FAILED;
    }
    (void)dsd_scan_mode_set_configured_tone_policy(opts, state, (int)edit.mode, &set);
    char notice[DSD_APP_TONE_FILTER_NOTICE_SIZE];
    (void)dsd_app_tone_filter_edit_notice(opts, state, notice, sizeof notice);
    /* A tone name the new policy rejects is kept but never shows (issue #637). */
    dsd_app_receive_note_unreachable(opts, state, NULL, notice, sizeof notice);
    ui_set_toast(state, 3, "%s", notice);
    return UI_CMD_APPLY_COMPLETED;
}

static int
ui_cmd_handle_receive_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || c->n != sizeof(dsd_app_receive_payload)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_app_receive_payload edit;
    DSD_MEMCPY(&edit, c->data, sizeof edit);
    if (!memchr(edit.allow, '\0', sizeof edit.allow) || !memchr(edit.block, '\0', sizeof edit.block)
        || !memchr(edit.names, '\0', sizeof edit.names)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_receive_policy policy;
    dsd_scan_mode_configured_receive(opts, state, &policy);
    char why[160];
    if (dsd_receive_edit_parse(&policy, edit.kind, edit.enabled, edit.allow, edit.block, edit.names, why, sizeof why)) {
        ui_set_toast(state, 5, "Refused: %s", why);
        return UI_CMD_APPLY_FAILED;
    }
    dsd_scan_mode_set_configured_receive(opts, state, &policy);
    /* A name the new defaults reject is kept but never shows (issue #637). */
    char notice[DSD_APP_SCAN_ROW_NOTICE_SIZE] = "Receive defaults applied; channel overrides stay in force";
    dsd_app_receive_note_unreachable(opts, state, NULL, notice, sizeof notice);
    ui_set_toast(state, 3, "%s", notice);
    return UI_CMD_APPLY_COMPLETED;
}

/* A session edit of the scan row on air ("this channel", issue #518): scan_row_edit.c applies it and words the toast. */
static int
ui_cmd_handle_scan_row_edit(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char notice[DSD_APP_SCAN_ROW_NOTICE_SIZE];
    int ttl_s = 3;
    const int rc = dsd_app_apply_scan_row_edit(opts, state, c, notice, sizeof notice, &ttl_s);
    if (notice[0]) {
        ui_set_toast(state, ttl_s, "%s", notice);
    }
    if (rc == DSD_APP_SCAN_ROW_EDIT_BAD_PAYLOAD) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    return rc == DSD_APP_SCAN_ROW_EDIT_DONE ? UI_CMD_APPLY_COMPLETED : UI_CMD_APPLY_FAILED;
}

static int
apply_cmd_io_and_import_runtime_a(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_NFM_BANDWIDTH_SET, ui_cmd_handle_nfm_bandwidth_set},
        {DSD_APP_CMD_AM_BANDWIDTH_SET, ui_cmd_handle_am_bandwidth_set},
        {DSD_APP_CMD_TONE_FILTER_SET, ui_cmd_handle_tone_filter_set},
        {DSD_APP_CMD_RECEIVE_SET, ui_cmd_handle_receive_set},
        {DSD_APP_CMD_SCAN_ROW_EDIT, ui_cmd_handle_scan_row_edit},
        {DSD_APP_CMD_RIGCTL_SET_MOD_BW, ui_cmd_handle_rigctl_set_mod_bw},
        {DSD_APP_CMD_TG_HOLD_SET, ui_cmd_handle_tg_hold_set},
        {DSD_APP_CMD_HANGTIME_SET, ui_cmd_handle_hangtime_set},
        {DSD_APP_CMD_SLOT_PREF_SET, ui_cmd_handle_slot_pref_set},
        {DSD_APP_CMD_SLOTS_ONOFF_SET, ui_cmd_handle_slots_onoff_set},
        {DSD_APP_CMD_SCAN_VOICE_ONLY_SET, ui_cmd_handle_scan_voice_only_set},
        {DSD_APP_CMD_SCAN_SKIP_SILENT_SET, ui_cmd_handle_scan_skip_silent_set},
        {DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET, ui_cmd_handle_scan_voice_qualify_ms_set},
        {DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET, ui_cmd_handle_scan_voice_hold_ms_set},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

/* The output device command (the chooser, the menu's Pulse output entry, the API's pulse_out_set): the running output
   moves to the device, or plays on where it did when the device does not open (issue #1020). The outcome comes before
   the name, which can outrun the status line. */
static int
ui_cmd_handle_pulse_out_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!state || c->n == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    char name[DSD_AUDIO_DEVICE_NAME_MAX + 1] = {0};
    if (!ui_cmd_copy_payload_device(c, name, sizeof name)) {
        ui_set_toast(state, 4, "Failed: Pulse output name is longer than %d bytes", DSD_AUDIO_DEVICE_NAME_MAX);
        return UI_CMD_APPLY_FAILED;
    }
    const int rc = svc_set_pulse_output(opts, name);
    const char* shown = name[0] ? name : "default device";
    if (rc != 0) {
        ui_set_toast(state, 4, "Failed, output unchanged (see log): Pulse output -> %s", shown);
    } else if (opts->audio_out == 0) {
        ui_set_toast(state, 3, "Applied, output muted: Pulse output -> %s", shown);
    } else {
        ui_set_toast(state, 3, "Applied: Pulse output -> %s", shown);
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
apply_cmd_io_and_import_pulse_io(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !c) {
        return 0;
    }
    switch (c->id) {
        case DSD_APP_CMD_PULSE_OUT_SET: return ui_cmd_handle_pulse_out_set(opts, state, c);
        case DSD_APP_CMD_PULSE_IN_SET: {
            if (!state || c->n == 0) {
                return UI_CMD_APPLY_COMPLETED;
            }
            char name[DSD_AUDIO_DEVICE_NAME_MAX + 1] = {0};
            if (!ui_cmd_copy_payload_device(c, name, sizeof name)) {
                ui_set_toast(state, 4, "Failed: Pulse input name is longer than %d bytes", DSD_AUDIO_DEVICE_NAME_MAX);
                return UI_CMD_APPLY_FAILED;
            }
            if (ui_input_switch_refused(opts, state)) {
                return UI_CMD_APPLY_UNSUPPORTED;
            }
            p25_sm_tick_guard_enter();
            const int rc = svc_set_pulse_input(opts, state, name);
            const int result =
                ui_cmd_finish_input_switch(opts, state, rc, "Pulse input", name[0] ? name : "default device");
            p25_sm_tick_guard_leave();
            return result;
        }
        default: return 0;
    }
}

static int
ui_cmd_handle_lrrp_set_home(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state) {
        int rc = svc_lrrp_set_home(opts);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "Applied: LRRP output -> %s", opts->lrrp_out_file);
        } else {
            ui_set_toast(state, 4, "Failed: LRRP output (home)");
        }
    }
    return result;
}

static int
ui_cmd_handle_lrrp_set_dsdp(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    int result = UI_CMD_APPLY_COMPLETED;
    if (state) {
        int rc = svc_lrrp_set_dsdp(opts);
        result = ui_cmd_apply_status_from_service_rc(rc);
        if (rc == 0) {
            ui_set_toast(state, 3, "Applied: LRRP output -> %s", opts->lrrp_out_file);
        } else {
            ui_set_toast(state, 4, "Failed: LRRP output (DSDPlus)");
        }
    }
    return result;
}

static int
ui_cmd_handle_lrrp_set_custom(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            int rc = svc_lrrp_set_custom(opts, path);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                ui_set_toast(state, 3, "Applied: LRRP output -> %s", path);
            } else {
                ui_set_toast(state, 4, "Failed: LRRP output -> %s", path);
            }
        }
    }
    return result;
}

static int
ui_cmd_handle_lrrp_disable(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (state) {
        svc_lrrp_disable(opts);
        ui_set_toast(state, 3, "Applied: LRRP output disabled");
    }
    return 1;
}

static int
ui_cmd_handle_p25_p2_params_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    struct {
        uint64_t w;
        uint64_t s;
        uint64_t n;
    } p = {0};

    (void)opts;
    if (state && c->n >= (int)sizeof p) {
        DSD_MEMCPY(&p, c->data, sizeof p);
        svc_set_p2_params(state, p.w, p.s, p.n);
        ui_set_toast(state, 3, "Applied: P25 P2 params W:%llX S:%llX N:%llX", (unsigned long long)state->p2_wacn,
                     (unsigned long long)state->p2_sysid, (unsigned long long)state->p2_cc);
    }
    return 1;
}

static int
apply_cmd_io_and_import_lrrp_and_p2(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_LRRP_SET_HOME, ui_cmd_handle_lrrp_set_home},
        {DSD_APP_CMD_LRRP_SET_DSDP, ui_cmd_handle_lrrp_set_dsdp},
        {DSD_APP_CMD_LRRP_SET_CUSTOM, ui_cmd_handle_lrrp_set_custom},
        {DSD_APP_CMD_LRRP_DISABLE, ui_cmd_handle_lrrp_disable},
        {DSD_APP_CMD_P25_P2_PARAMS_SET, ui_cmd_handle_p25_p2_params_set},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

/* A channel map import, or a reload (@p reload) of the file in use: the same service, refusals and toasts. */
static int
channel_map_import_apply(dsd_opts* opts, dsd_state* state, const char* path, int reload) {
    int rc = svc_import_channel_map(opts, state, path);
    if (rc == 0) {
        dmr_sm_note_system_replaced(dmr_sm_get_ctx(), state); // another map may be another system than an XPT site
        ui_note_tuning_change(state);                         // the channels the receiver runs (issue #903)
    }
    char skipped[160];
    if (rc == 0 && svc_channel_map_refused_rows(opts, state, skipped, sizeof skipped) > 0) {
        /* The rows load; the ones the DSP rate cannot run are named with the import (issue #526). */
        ui_set_toast(state, 5, "%s; %s", reload ? "Reloaded" : "Imported", skipped);
    } else if (rc == 0) {
        ui_set_toast(state, 3, "Applied: Channel map %s -> %s", reload ? "reloaded" : "imported", path);
    } else if (rc != SVC_REFUSED_FOR_NEXT_START) { /* that refusal put its rule on the status line */
        ui_set_toast(state, 4, "Failed: Channel map %s -> %s", reload ? "reload" : "import", path);
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
ui_cmd_handle_import_channel_map(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            result = channel_map_import_apply(opts, state, path, 0);
        }
    }
    return result;
}

/* Whether @p live, a file of the session, is the file @p path that a frontend replaced. Where programs share their files
   that is asked of the file system, since each writes the path in its own way. Else the frontend has the path from the
   session, and only the same text is the same file. */
static int
reload_is_of(const char* live, const char* path) {
    return dsd_managed_current_mode() == DSD_MANAGED_SHARED ? dsd_path_user_names_file(live, path)
                                                            : strcmp(live, path) == 0;
}

/* The channel map's file again, only when the session's map is @p path (reload_is_of()): a frontend that
   replaced that file posts it whether or not the session still uses it, and the decision is taken here, against the
   live path. */
static int
ui_cmd_handle_import_channel_map_reload(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char path[sizeof(((dsd_opts*)0)->chan_in_file)];
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (!ui_cmd_copy_payload_path(c, path, sizeof path)) {
        ui_set_toast(state, 3, "Invalid channel map path");
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (!reload_is_of(opts->chan_in_file, path)) {
        LOG_INFO("NOTICE: Channel map %s not reloaded: the session does not use it.\n", path);
        return UI_CMD_APPLY_COMPLETED;
    }
    DSD_MEMCPY(path, opts->chan_in_file, sizeof path); /* as the session has it, which is what a save writes */
    return channel_map_import_apply(opts, state, path, 1);
}

static int
ui_cmd_handle_import_p25_bandplan(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            int rc = svc_import_p25_bandplan(opts, state, path);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                ui_note_tuning_change(state); // where the receiver finds the system's channels (issue #903)
                ui_set_toast(state, 3, "Applied: P25 band plan imported -> %s", path);
            } else if (rc != SVC_REFUSED_FOR_NEXT_START) { /* that refusal put its rule on the status line */
                ui_set_toast(state, 4, "Failed: P25 band plan import -> %s", path);
            }
        }
    }
    return result;
}

static int
// cppcheck-suppress constParameterCallback -- signature is fixed by the command handler table.
ui_cmd_handle_export_p25_bandplan(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            int rows = svc_export_p25_bandplan(opts, state, path);
            result = ui_cmd_apply_status_from_service_rc(rows > 0 ? 0 : -1);
            if (rows > 0) {
                ui_set_toast(state, 3, "Applied: %d P25 band plan row(s) exported -> %s", rows, path);
            } else {
                ui_set_toast(state, 4, "Failed: P25 band plan export -> %s", path);
            }
        }
    }
    return result;
}

/* Why a group list load changed nothing, as the end of a toast or log line. */
static const char*
group_list_refusal_text(svc_group_list_status status) {
    switch (status) {
        case SVC_GROUP_LIST_NOT_FOUND: return "file not found";
        case SVC_GROUP_LIST_UNREADABLE: return "file not readable";
        case SVC_GROUP_LIST_NO_MEMORY: return "out of memory";
        case SVC_GROUP_LIST_NO_USABLE_ROWS: return "no usable rows";
        default: return "invalid path";
    }
}

/* An import's (or reload's) feedback: the outcome and its counts in the toast, which ui_msg must hold; the path, and
   whether temporary avoids and call skips went with the old list, in the log. Each skipped row was logged as it was
   read. @p verb is "import" or "reload", @p done its past tense. */
static void
group_list_load_feedback(dsd_state* state, const char* verb, const char* done, const char* path,
                         const svc_group_list_result* r) {
    char skipped[32] = "";
    if (r->rows.skipped > 0u) {
        DSD_SNPRINTF(skipped, sizeof skipped, "%u skipped", r->rows.skipped);
    }
    if (r->status == SVC_GROUP_LIST_LOADED && r->rows.accepted == 0u) {
        // A file with no data rows at all: an empty list on purpose, which "0 rows" would read as a failed load.
        ui_set_toast(state, 3, "Applied: Group list %s -> empty list", done);
        LOG_INFO("NOTICE: Group list %s from %s: the file has no rows, so the list is empty%s.\n", done, path,
                 r->cleared_temporary ? "; temporary TG avoids and call skips cleared" : "");
        return;
    }
    if (r->status == SVC_GROUP_LIST_LOADED) {
        ui_set_toast(state, 3, "Applied: Group list %s -> %u %s%s%s", done, r->rows.accepted,
                     r->rows.accepted == 1u ? "row" : "rows", skipped[0] ? ", " : "", skipped);
        LOG_INFO("NOTICE: Group list %s from %s: %u rows loaded, %u skipped%s.\n", done, path, r->rows.accepted,
                 r->rows.skipped, r->cleared_temporary ? "; temporary TG avoids and call skips cleared" : "");
        return;
    }
    const char* why = group_list_refusal_text(r->status);
    const int show_skipped = r->status == SVC_GROUP_LIST_NO_USABLE_ROWS && skipped[0];
    ui_set_toast(state, 4, "Failed: Group list %s -> %s%s%s%s; list unchanged", verb, why, show_skipped ? " (" : "",
                 show_skipped ? skipped : "", show_skipped ? ")" : "");
    LOG_WARN("WARNING: Group list not %s from %s: %s; the list in use is unchanged.\n", done, path, why);
}

static int
ui_cmd_handle_import_group_list(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            svc_group_list_result loaded;
            int rc = svc_import_group_list(opts, state, path, &loaded);
            result = ui_cmd_apply_status_from_service_rc(rc);
            group_list_load_feedback(state, "import", "imported", path, &loaded);
        }
    }
    return result;
}

/*
 * The group list's file again (DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD). It runs while a -Y row's or trunk-scan target's
 * own list is set aside (apply_cmd_scoped()), so opts->group_in_file is the configured global file, never the row's:
 * the path is resolved here, on the decoder thread, never taken from a frontend's snapshot. With an expected path in
 * the payload it reloads only when that is the configured file (reload_is_of()); another file, or none, is a
 * no-op logged, so a frontend can post the file it replaced without knowing what the session uses. The import service
 * decides the rest, refusals and their feedback included.
 */
static int
ui_cmd_handle_import_group_list_reload(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    char expected[sizeof(((dsd_opts*)0)->group_in_file)] = "";
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (c->n > 0U && c->data[0] != 0U && !ui_cmd_copy_payload_path(c, expected, sizeof expected)) {
        ui_set_toast(state, 3, "Invalid group list path");
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (expected[0] && !reload_is_of(opts->group_in_file, expected)) {
        LOG_INFO("NOTICE: Group list %s not reloaded: the session does not use it.\n", expected);
        return UI_CMD_APPLY_COMPLETED;
    }
    if (!opts->group_in_file[0]) {
        ui_set_toast(state, 4, "Failed: Group list reload -> no group list file; import one first");
        return UI_CMD_APPLY_FAILED;
    }
    char path[sizeof(((dsd_opts*)0)->group_in_file)];
    DSD_MEMCPY(path, opts->group_in_file, sizeof path); /* the import writes opts->group_in_file from it */
    svc_group_list_result loaded;
    const int rc = svc_import_group_list(opts, state, path, &loaded);
    group_list_load_feedback(state, "reload", "reloaded", path, &loaded);
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
ui_cmd_handle_import_src_list(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            int rc = svc_import_src_list(opts, state, path);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                ui_set_toast(state, 3, "Applied: Source ID list imported -> %s", path);
            } else {
                ui_set_toast(state, 4, "Failed: Source ID list import -> %s", path);
            }
        }
    }
    return result;
}

static int
ui_cmd_handle_import_keys_dec(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            // A parked keyed row holds the foreground keyring: the import edits the globals underneath it, so it
            // survives the next hop, and only when it succeeds (the row is never reinstalled).
            int rc = svc_import_keys_dec(opts, state, path);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                dsd_enc_lockout_bump_key_epoch(state);
                ui_set_toast(state, 3, "Applied: Keys (DEC) imported -> %s", path);
            } else {
                ui_set_toast(state, 4, "Failed: Keys (DEC) import -> %s", path);
            }
        }
    }
    return result;
}

static int
ui_cmd_handle_import_keys_hex(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int result = UI_CMD_APPLY_COMPLETED;
    if (state && c->n > 0) {
        char path[1024] = {0};
        if (ui_cmd_copy_payload_string(c, path, sizeof path)) {
            int rc = svc_import_keys_hex(opts, state, path);
            result = ui_cmd_apply_status_from_service_rc(rc);
            if (rc == 0) {
                dsd_enc_lockout_bump_key_epoch(state);
                ui_set_toast(state, 3, "Applied: Keys (HEX) imported -> %s", path);
            } else {
                ui_set_toast(state, 4, "Failed: Keys (HEX) import -> %s", path);
            }
        }
    }
    return result;
}

static int
ui_cmd_handle_import_channel_map_clear(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const int rc = svc_clear_channel_map(opts, state);
    if (rc == 0) {
        ui_note_tuning_change(state); // the channels the receiver runs (issue #903)
        ui_set_toast(state, 3, "Applied: Channel map cleared");
    } else {
        ui_set_toast(state, 4, "Failed: Channel map clear");
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
ui_cmd_handle_import_group_list_clear(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const int rc = svc_clear_group_list(opts, state);
    if (rc == 0) {
        ui_set_toast(state, 3, "Applied: Group list cleared");
    } else {
        // Clearing allocates the empty list, so memory is all it can run out of.
        ui_set_toast(state, 4, "Failed: Group list clear -> out of memory; list unchanged");
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
ui_cmd_handle_import_src_list_clear(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const int rc = svc_clear_src_list(opts, state);
    if (rc == 0) {
        ui_set_toast(state, 3, "Applied: Source ID list cleared");
    } else {
        ui_set_toast(state, 4, "Failed: Source ID list clear");
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
ui_cmd_handle_import_keys_clear(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    dsd_scan_keys_suspend(state);
    const int rc = svc_clear_keys(opts, state);
    dsd_scan_keys_resume(state);
    if (rc == 0) {
        // The lockout ledger is keyed on the key epoch, so targets skipped for
        // want of a key have to be reconsidered against the empty keyring the
        // same way they are against a newly imported one.
        dsd_enc_lockout_bump_key_epoch(state);
        ui_set_toast(state, 3, "Applied: Keys cleared");
    } else {
        ui_set_toast(state, 4, "Failed: Keys clear");
    }
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
apply_cmd_io_and_import_imports(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_IMPORT_CHANNEL_MAP, ui_cmd_handle_import_channel_map},
        {DSD_APP_CMD_IMPORT_GROUP_LIST, ui_cmd_handle_import_group_list},
        {DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD, ui_cmd_handle_import_group_list_reload},
        {DSD_APP_CMD_IMPORT_CHANNEL_MAP_RELOAD, ui_cmd_handle_import_channel_map_reload},
        {DSD_APP_CMD_IMPORT_SRC_LIST, ui_cmd_handle_import_src_list},
        {DSD_APP_CMD_IMPORT_SRC_LIST_CLEAR, ui_cmd_handle_import_src_list_clear},
        {DSD_APP_CMD_IMPORT_KEYS_DEC, ui_cmd_handle_import_keys_dec},
        {DSD_APP_CMD_IMPORT_KEYS_HEX, ui_cmd_handle_import_keys_hex},
        {DSD_APP_CMD_IMPORT_CHANNEL_MAP_CLEAR, ui_cmd_handle_import_channel_map_clear},
        {DSD_APP_CMD_IMPORT_GROUP_LIST_CLEAR, ui_cmd_handle_import_group_list_clear},
        {DSD_APP_CMD_IMPORT_KEYS_CLEAR, ui_cmd_handle_import_keys_clear},
        {DSD_APP_CMD_IMPORT_P25_BANDPLAN, ui_cmd_handle_import_p25_bandplan},
        {DSD_APP_CMD_EXPORT_P25_BANDPLAN, ui_cmd_handle_export_p25_bandplan},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

#ifndef USE_RADIO
/* Without a radio backend the frequency entry still tunes a rigctl peer (issue #671), as the Input row offers. */
static int
apply_cmd_io_and_import_freq_entry(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_RTL_SET_FREQ, ui_cmd_handle_rtl_set_freq},
    };
    if (!opts || !c) {
        return 0;
    }
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}
#endif

static int
apply_cmd_io_and_import(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    /* Each group returns nonzero once it handled the command. */
    static const dsd_app_command_handler_fn k_groups[] = {
        apply_cmd_io_and_import_file_outputs_a, apply_cmd_io_and_import_file_outputs_b,
        apply_cmd_io_and_import_network,
#ifdef USE_RADIO
        apply_cmd_io_and_import_rtl_a,          apply_cmd_io_and_import_rtl_b,
        apply_cmd_io_and_import_rtl_c,          apply_cmd_io_and_import_rtl_d,
#else
        apply_cmd_io_and_import_freq_entry,
#endif
        apply_cmd_io_and_import_squelch,        apply_cmd_io_and_import_runtime_a,
        apply_cmd_io_and_import_pulse_io,       apply_cmd_io_and_import_lrrp_and_p2,
        apply_cmd_io_and_import_imports,
    };
    if (!opts || !c) {
        return 0;
    }
    for (size_t i = 0; i < sizeof k_groups / sizeof k_groups[0]; i++) {
        const int r = k_groups[i](opts, state, c);
        if (r) {
            return r;
        }
    }
    return 0;
}

#ifdef USE_RADIO
static int
apply_cmd_dsp(const struct dsd_app_command* c, dsd_opts* opts, dsd_state* state) {
    if (!c || c->id != DSD_APP_CMD_DSP_OP) {
        return 0;
    }
    dsd_app_dsp_payload p = {0};
    if (c->n >= (int)sizeof(dsd_app_dsp_payload)) {
        DSD_MEMCPY(&p, c->data, sizeof p);
    }
    if (opts && dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)
        && p.op == DSD_APP_DSP_OP_TUNER_AUTOGAIN_TOGGLE) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    /* A fixed source (an I/Q replay or stream) has no tuner gain to supervise: the toggle is refused, and never recorded
       as the operator's setting for the radio a later open runs (rtl_stream_set_tuner_autogain()). */
    if (p.op == DSD_APP_DSP_OP_TUNER_AUTOGAIN_TOGGLE && ui_cmd_refuse_fixed_tuner_control(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    apply_dsp_op(&p, opts, state);
    return 1;
}
#endif

/* Through the shared chain rather than a fourth copy of the same ternary: the retune and
   tune commands here have to name the control channel the status surfaces name. A TETRA
   follow goes back to the control channel it started from (tetra_sm_return_cc_hz()),
   whatever another cell decoded on the traffic carrier wrote to trunk_cc_freq since; the
   call view reads no protocol state, and a frontend snapshot carries none. */
static long
current_cc_freq(const dsd_state* state) {
    const long tetra_home = tetra_sm_return_cc_hz(state);
    return tetra_home > 0 ? tetra_home : dsd_app_cc_freq(state);
}

static void
reset_call_tracking(dsd_opts* opts, dsd_state* state, int clear_trunk_vc) {
    ui_end_calls(opts, state);
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc));
    (void)dsd_recent_activity_clear_all(state);
    dmr_reset_blocks(opts, state);
    state->payload_algid = state->payload_algidR = 0;
    state->payload_keyid = state->payload_keyidR = 0;
    state->payload_mi = state->payload_miR = state->payload_miP = state->payload_miN = 0;
    state->nxdn_payload_mi = 0;
    state->nxdn_iv_on_air = 0U;
    opts->trunk_is_tuned = 0;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = 0;
    if (clear_trunk_vc) {
        state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
    }
}

static int
current_demod_rate(const dsd_opts* opts, const dsd_state* state) {
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx) {
        int demod_rate = (int)rtl_stream_output_rate(state->rtl_ctx);
        if (demod_rate > 0) {
            return demod_rate;
        }
    }
#else
    (void)state;
#endif
    return dsd_opts_current_input_timing_rate(opts);
}

static int
cc_has_active_p25_context(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || (opts->frame_p25p1 != 1 && opts->frame_p25p2 != 1)) {
        return 0;
    }
    if (state->synctype != DSD_SYNC_NONE) {
        return DSD_SYNC_IS_P25(state->synctype) ? 1 : 0;
    }
    if (state->lastsynctype != DSD_SYNC_NONE) {
        return DSD_SYNC_IS_P25(state->lastsynctype) ? 1 : 0;
    }
    /* A P25 voice tune remains authoritative while frame sync is temporarily absent. */
    return opts->trunk_is_tuned == 1 && (state->p25_vc_freq[0] != 0 || state->p25_vc_freq[1] != 0);
}

static int
cc_symbol_rate(const dsd_opts* opts, const dsd_state* state, int fdma_only) {
    if (!cc_has_active_p25_context(opts, state)) {
        return 0;
    }
    if (state->p25_cc_is_tdma == 0) {
        return 4800;
    }
    if (!fdma_only && state->p25_cc_is_tdma == 1) {
        return 6000;
    }
    // Keep the retune profile-neutral unless the P25 CC type is known and allowed by the action.
    return 0;
}

static void
set_cc_symbol_timing(const dsd_opts* opts, dsd_state* state, int sym_rate) {
    if (sym_rate == 0) {
        return;
    }
    const int sps = dsd_opts_compute_sps_rate(opts, sym_rate, current_demod_rate(opts, state));
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), sym_rate);
    state->sps_hunt_idx = sym_rate == 6000 ? DSD_FRAME_SYNC_SPS_PROFILE_6000_4 : DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    state->sps_hunt_counter = 0;
}

#ifdef DSD_NEO_TEST_HOOKS
/* A test's stand-in for the manual retunes' io_control leg (dsd_app_command_test_set_manual_tune_leg()), the sibling of
   the frequency entry's: portable, where a link-time wrap of the io/control tune is not. */
static int (*g_test_manual_tune_leg)(dsd_opts* opts, const dsd_state* state, uint32_t hz, uint64_t* out_pending_id);

void
dsd_app_command_test_set_manual_tune_leg(int (*tune_leg)(dsd_opts* opts, const dsd_state* state, uint32_t hz,
                                                         uint64_t* out_pending_id)) {
    g_test_manual_tune_leg = tune_leg;
}
#endif

/* The io_control leg of request_manual_tune(): an RTL_STREAM_TUNE_* result, or -1 refused. @p out_pending_id (optional)
   receives the ID a timed-out RTL tune's completion will come under (io_control_set_freq_tagged()). */
static int
manual_tune_io_leg(dsd_opts* opts, dsd_state* state, uint32_t hz, uint64_t* out_pending_id) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_test_manual_tune_leg) {
        if (out_pending_id) {
            *out_pending_id = 0U;
        }
        return g_test_manual_tune_leg(opts, state, hz, out_pending_id);
    }
#endif
    return svc_io_control_tune(opts, state, hz, out_pending_id);
}

/* The receiver moved to another carrier under a manual tune (issue #522): with rigctl on PCM input nothing else reports
   this hop (io_control does not advance the trunk-tuning generation, and there is no RTL stream generation to move), so
   the tone heard on the old channel goes here; nor does anything else tell the NXDN control-channel hunt, whose
   attribution of the receiver it outdates. Nor does anything withdraw the proof that the carrier left was P25, which
   the CQPSK timing loop's post-lock gain follows: no tuning generation stales it, and under trunking no carrier
   boundary runs. */
static void
manual_tune_moved(const dsd_opts* opts, dsd_state* state) {
    dsd_analog_rx_reset(state);
    nxdn_cc_hunt_note_retune(opts, state);
    dsd_rtl_stream_metrics_hook_forget_p25_proof();
}

/* The io_control leg of request_manual_tune() to @p freq: its RTL_STREAM_TUNE_* result, or -1 for a frequency the
   tuner path cannot carry. @p tune_result becomes OK for an accepted tune (a timeout included) and DEFERRED for a
   deferred one, and stays as it was otherwise. With @p pending_id the leg is followed: a timeout's ID lands there (0
   for any other outcome). */
static int
request_manual_tune_io(dsd_opts* opts, dsd_state* state, long int freq, dsd_trunk_tune_result* tune_result,
                       uint64_t* pending_id) {
    /* Generic LCN actions and unknown CC types must not stage a P25 RTL profile. The trunk frequency is a long; one the
       tuner path cannot carry is refused as io_control_set_freq() refuses 0. */
    int carried = freq > 0;
#if LONG_MAX > UINT32_MAX
    carried = carried && freq <= (long)UINT32_MAX; /* only a 64-bit long reaches past it */
#endif
    const int result = carried ? manual_tune_io_leg(opts, state, (uint32_t)freq, pending_id) : -1;
    if (result != RTL_STREAM_TUNE_DEFERRED) {
        /* This tune now decides where the receiver goes, not a manual tune still pending (issue #671). It went past the
           engine's legacy legs, and runs no carrier boundary to tell them: whatever it came to, what they last sent no
           longer vouches for the receiver (issue #671), as the legacy RTL leg treats its own failure. A refusal (this
           leg is the one backend io_control selects) decides nothing about where the receiver goes, so a tune still
           waiting on its own stands, which the controller may still land or already did (issue #644). */
        if (result == RTL_STREAM_TUNE_OK || result == RTL_STREAM_TUNE_TIMEOUT) {
            dsd_engine_manual_tune_supersede(state);
        }
        dsd_engine_legacy_tune_caches_forget();
    } else {
        *tune_result = DSD_TRUNK_TUNE_RESULT_DEFERRED;
    }
    if (result == RTL_STREAM_TUNE_OK || result == RTL_STREAM_TUNE_TIMEOUT) {
        /* This leg has no correlated tune request to await, so an accepted
         * timeout (issued, not yet confirmed) is reported as complete; its
         * completion comes under @p pending_id. */
        *tune_result = DSD_TRUNK_TUNE_RESULT_OK;
    }
    if (pending_id && result != RTL_STREAM_TUNE_TIMEOUT) {
        *pending_id = 0U;
    }
    return result;
}

/* Whether the DMR machine judges an operator's manual move under trunking (manual_move_judge_before()): the DMR machine
   owns this trunking, or its owner is not known yet. The default mode decodes every protocol, and until the first
   CRC-valid DMR CSBK names the owner (dsd_state::trunk_recovery_protocol) no other judge runs on the io_control leg. A
   trunk scan's parked DMR target owns its own (dsd_trunk_dmr_recovery_allowed()). A run known to be P25 or NXDN makes
   no rigctl read for the machine: the engine's reading judges its moves there (manual_move_judge_kind()). */
static int
dmr_judges_manual_move(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || opts->trunk_enable != 1) {
        return 0;
    }
    if (opts->trunk_scan_enabled == 1) {
        return dsd_trunk_dmr_recovery_allowed(opts, state);
    }
    return opts->frame_dmr
           && (state->trunk_recovery_protocol == DSD_TRUNK_RECOVERY_DMR
               || state->trunk_recovery_protocol == DSD_TRUNK_RECOVERY_UNKNOWN);
}

/* @p out_result is the CC hook's result on the CC leg. On the io_control leg it is OK for an accepted tune (a timeout
   included), DEFERRED for a deferred one and FAILED otherwise, so a caller can tell a front end's refusal from a tune
   to retry (issue #666). @p out_pending_id (optional) is for a caller that follows a timed-out io_control tune to its
   completion (the channel walk, issue #644): it receives the ID the completion will come under, 0 for any other
   outcome, and the receiver is then not yet taken to have moved (manual_tune_moved() is the caller's, at the landing).
   Without it a timeout counts as a move, as the other manual retunes take it, and the engine follows it from here
   (dsd_engine_manual_tune_note_pending()). */
static int
request_manual_tune(dsd_opts* opts, dsd_state* state, long int freq, int p25_cc_symbol_rate, const char* action,
                    dsd_trunk_tune_result* out_result, uint64_t* out_request_id, uint64_t* out_pending_id) {
    int result = 0;
    int accepted = 0;
    uint64_t pending_id = 0U;
    dsd_trunk_tune_result tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    uint64_t request_id = 0U;
    if (p25_cc_symbol_rate != 0) {
        /* The operator's own tune: a walk still pending does not keep it waiting behind it (issue #644). Taken, it
           decides where the receiver goes, not the walk; refused with nothing moved, the walk stands (the engine's
           legs let go of it after a rigctl leg moved). */
        dsd_engine_manual_tune_walk_yields(1);
        const int ted_sps = dsd_opts_compute_sps_rate(opts, p25_cc_symbol_rate, current_demod_rate(opts, state));
        /* Judged once: by the caller where it judges the move itself (a carrier boundary with trunking off, the DMR
           machine where dmr_judges_manual_move() says: manual_move_judge_before()), else by the engine's tune hook. */
        const int caller_judges = opts->trunk_enable != 1 || dmr_judges_manual_move(opts, state);
        if (caller_judges) {
            dsd_trunk_tuning_caller_judges_begin();
        }
        tune_result = dsd_trunk_tuning_hook_tune_to_cc(opts, state, freq, ted_sps, &request_id);
        if (caller_judges) {
            dsd_trunk_tuning_caller_judges_end();
        }
        dsd_engine_manual_tune_walk_yields(0);
        result = (int)tune_result;
        accepted = dsd_trunk_tune_result_is_ok(tune_result);
        if (accepted) {
            dsd_engine_manual_tune_supersede(state);
        }
    } else {
        const uint32_t prior_hz = opts->rtlsdr_center_freq;
        result = request_manual_tune_io(opts, state, freq, &tune_result, &pending_id);
        accepted = result == RTL_STREAM_TUNE_OK || result == RTL_STREAM_TUNE_TIMEOUT;
        if (pending_id != 0U && !out_pending_id) {
            /* Followed as a typed frequency is (svc_rtl_tune_only()): a late failure puts the cached frequency back. */
            dsd_engine_manual_tune_note_pending(state, DSD_MANUAL_TUNE_ENTRY, pending_id, (uint32_t)freq, prior_hz, -1,
                                                0U, 0U);
            pending_id = 0U;
        }
    }
    if (out_result) {
        *out_result = tune_result;
    }
    if (out_request_id) {
        *out_request_id = request_id;
    }
    if (out_pending_id) {
        *out_pending_id = pending_id;
    }
    if (accepted) {
        if (pending_id == 0U) {
            manual_tune_moved(opts, state);
        }
        return 1;
    }
    LOG_WARN("WARNING: %s tune to %ld Hz was not accepted (result=%d); preserving decoder state\n",
             action ? action : "Manual", freq, result);
    return 0;
}

static void
mark_cc_sync(dsd_state* state, int include_monotonic) {
    state->last_cc_sync_time = dsd_decode_time();
    if (include_monotonic) {
        state->last_cc_sync_time_m = dsd_decode_now_mono_s();
    }
}

/* #506: the manual CC tunes below go straight to the tuner, bypassing p25_sm_release().
 * Hand the P25 SM its parked state, or it keeps judging every later grant as a
 * preemption of the assignment it was following. */
static void
hand_p25_sm_to_cc(dsd_opts* opts, dsd_state* state, dsd_trunk_tune_result tune_result, uint64_t request_id,
                  const char* source) {
    if (p25_sm_on_external_cc_tune(p25_sm_get_ctx(), opts, state, tune_result, request_id, source)) {
        return;
    }
    /* A decline hands the SM back to its own recovery: the tune was refused, or the
     * context is idle or uninitialized. It mutates nothing, so without a line here
     * "handed off" and "left alone" are indistinguishable in a field log. */
    LOG_DEBUG("P25 SM CC handoff declined (source=%s result=%d)\n", source ? source : "unknown", (int)tune_result);
}

/* The TETRA trunking state machine likewise, once a manual tune moved the receiver and the calls were ended
   (reset_call_tracking()): it lets go of the call it follows, which its next tick would otherwise release again with a
   return of its own, of a tune or return of its own still in flight (tetra_sm_owns_return(); a return in flight
   leaves it resting on the control channel, or IDLE when trunking was off as it was asked for), whose failure would
   otherwise put that call and its voice channel back onto the carrier the operator chose, and of a move to the main
   carrier (ACQUIRING), in flight or landed, whose late completion is then ignored. */
/* An operator move gives up a call the DMR machine followed, whose release clears the talkgroup policy's followed-call
   ledger: under the P25 SM tick guard, which the watchdog's releases write it under (talkgroup_policy.h). A DMR or
   NXDN trunk's manual retune runs unguarded (p25_sm_owns_trunk()), so the guard is taken here unless held. */
static void
dmr_sm_note_operator_move(dmr_sm_ctx_t* dmr, dsd_opts* opts, dsd_state* state) {
    const int take = !p25_sm_tick_guard_held_by_caller();
    if (take) {
        p25_sm_tick_guard_enter();
    }
    dmr_sm_cold_start_note_retune(dmr, opts, state);
    if (take) {
        p25_sm_tick_guard_leave();
    }
}

/* A manual return to the control channel is an operator move for the DMR machine that owns the trunk: a call it followed
   (a grant, a Capacity Plus status) is given up, and it listens where the receiver went for a full window. Left TUNED,
   the call's deadlines would return the receiver again later. With @p only_followed, a machine that is no longer TUNED
   (its own deadline already returned it) is left as it is. */
static void
hand_dmr_sm_over(dsd_opts* opts, dsd_state* state, int only_followed, long cc_freq, uint64_t request_id) {
    if (!dsd_trunk_dmr_recovery_allowed(opts, state)) {
        return;
    }
    dmr_sm_ctx_t* dmr = dmr_sm_get_ctx();
    if (only_followed && dmr_sm_get_state(dmr) != DMR_SM_TUNED) {
        return;
    }
    if (dsd_trunk_scan_owns_tuner(opts, state)) {
        /* The parked target's own context, which the coordinator restarts at each visit: an accepted return to its
           control channel restarts acquisition there, as the target's own release would. */
        // A park the coordinator still tracks keeps its request and deadline: the acquisition it starts follows.
        if (cc_freq > 0 && dmr->cc_tune_request_id == 0U) {
            dmr_sm_begin_cc_acquisition(dmr, opts, state, cc_freq, request_id);
        }
        return;
    }
    dmr_sm_note_operator_move(dmr, opts, state);
}

static void
hand_tetra_sm_over(const dsd_opts* opts, dsd_state* state) {
    if (tetra_sm_get_state(state) != TETRA_SM_IDLE || tetra_sm_owns_return(state)) {
        tetra_sm_on_external_cc_return(opts, state);
    }
}

/* A manual return to the control channel a TETRA follow started from (@p tetra_home, tetra_sm_return_cc_hz() read
   before the tune; 0 for none): the session's control channel is that one again, whatever another cell decoded on the
   traffic carrier wrote there, before the machine comes to rest on it. */
static void
hand_tetra_sm_home(const dsd_opts* opts, dsd_state* state, long tetra_home) {
    if (tetra_home > 0) {
        state->trunk_cc_freq = tetra_home;
    }
    hand_tetra_sm_over(opts, state);
}

/* Whether the P25 SM owns this trunk. When it does, the tune, the decoder resets and
 * the SM handoff run under the watchdog guard as one step, like every other CC
 * retune (p25_sm_select_control_channel(), the no-carrier return): a watchdog tick
 * in between would see a TUNED context with no tuned decoder and issue a second CC
 * return of its own. DMR and NXDN trunks keep their unguarded path. */
static int
p25_sm_owns_trunk(const dsd_opts* opts, const dsd_state* state) {
    return dsd_trunk_p25_recovery_allowed(opts, state);
}

/* Each manual retune runs its tune, its decoder resets and its SM handoff as one
 * guarded step, so a watchdog tick never observes the half-moved state in between. */
typedef int (*manual_retune_step_fn)(dsd_opts* opts, dsd_state* state, int p25_live);

static int
run_manual_retune_guarded(dsd_opts* opts, dsd_state* state, manual_retune_step_fn step) {
    const int p25_live = p25_sm_owns_trunk(opts, state);
    if (p25_live) {
        p25_sm_tick_guard_enter();
    }
    const int status = step(opts, state, p25_live);
    if (p25_live) {
        p25_sm_tick_guard_leave();
    }
    return status;
}

/* Who judges an operator's manual move under trunking for the DMR calls' privacy and voice hold, once:
   - MANUAL_JUDGE_DMR, where dmr_judges_manual_move() says: the DMR machine, from where it read the receiver before the
     tune (dmr_sm_receiver_frequency(); 0 unknown), through dmr_sm_note_operator_leave(), on either leg (the P25 hook
     leg marked as its caller's to judge by request_manual_tune());
   - MANUAL_JUDGE_ENGINE, under trunking another protocol owns (P25, NXDN) with DMR decoding on, on the io_control leg,
     which runs neither the engine's tune hook nor a carrier boundary: the engine's reading of the receiver before the
     tune (dsd_engine_receiver_frequency(), no rigctl round trip), through dmr_sm_note_foreign_operator_leave(). Under
     -fa DMR voice can play on both ends of such a move;
   - MANUAL_JUDGE_NONE otherwise: the P25 hook leg there is the engine's tune hook's to judge, a move with trunking off
     its carrier boundary's, and with DMR decoding off nothing reads the DMR calls' privacy. */
enum { MANUAL_JUDGE_NONE = 0, MANUAL_JUDGE_DMR, MANUAL_JUDGE_ENGINE };

typedef struct {
    int kind;
    long receiver_hz;
} manual_move_judge;

/* The judge of a move whose tune takes the P25 hook leg when @p hook_leg, else the io_control leg. */
static int
manual_move_judge_kind(const dsd_opts* opts, const dsd_state* state, int hook_leg) {
    if (dmr_judges_manual_move(opts, state)) {
        return MANUAL_JUDGE_DMR;
    }
    return (opts->trunk_enable == 1 && opts->frame_dmr && !hook_leg) ? MANUAL_JUDGE_ENGINE : MANUAL_JUDGE_NONE;
}

/* Before a move whose tune passes @p sym_rate to request_manual_tune() (0: the io_control leg). */
static manual_move_judge
manual_move_judge_before(const dsd_opts* opts, const dsd_state* state, int sym_rate) {
    manual_move_judge judge = {manual_move_judge_kind(opts, state, sym_rate != 0), 0L};
    if (judge.kind == MANUAL_JUDGE_DMR) {
        judge.receiver_hz = dmr_sm_receiver_frequency(opts);
    } else if (judge.kind == MANUAL_JUDGE_ENGINE) {
        judge.receiver_hz = (long)dsd_engine_receiver_frequency(opts, state);
    }
    return judge;
}

/* After the move ended the left calls (reset_call_tracking()): their rows keep the FID. */
static void
manual_move_judge_after(dsd_opts* opts, dsd_state* state, const manual_move_judge* judge, long freq) {
    if (judge->kind == MANUAL_JUDGE_DMR) {
        dmr_sm_note_operator_leave(opts, state, judge->receiver_hz, freq);
    } else if (judge->kind == MANUAL_JUDGE_ENGINE) {
        dmr_sm_note_foreign_operator_leave(state, judge->receiver_hz, freq);
    }
}

static int
apply_manual_return_to_cc_locked(dsd_opts* opts, dsd_state* state, int p25_live) {
    const long freq = current_cc_freq(state);
    const int same_system = ui_move_is_same_p25_system(state, freq);
    const long tetra_home = tetra_sm_return_cc_hz(state);
    const int sym_rate = cc_symbol_rate(opts, state, 0);
    dsd_trunk_tune_result tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    uint64_t request_id = 0U;
    const manual_move_judge judge = manual_move_judge_before(opts, state, sym_rate);
    if (!request_manual_tune(opts, state, freq, sym_rate, "Return-to-CC", &tune_result, &request_id, NULL)) {
        return UI_CMD_APPLY_FAILED;
    }
    reset_call_tracking(opts, state, 1);
    manual_move_judge_after(opts, state, &judge, freq);
    ui_user_move_forgets_identity(state, p25_live, same_system, DSD_TUNING_MOVE_TRUNK_FOLLOW, 1);
    mark_cc_sync(state, 1);
    set_cc_symbol_timing(opts, state, sym_rate);
    if (p25_live) {
        hand_p25_sm_to_cc(opts, state, tune_result, request_id, "return-to-cc");
    }
    hand_dmr_sm_over(opts, state, 0, freq, request_id);
    hand_tetra_sm_home(opts, state, tetra_home);
    LOG_INFO("User Activated Return to CC\n");
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_manual_return_to_cc(dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    /* A retune the user asked for, refused as a tap is (issue #575), ahead of the cases with nothing to return to, so a
       replay never reports it done. */
    if (ui_cmd_refuse_fixed_tuning(opts, state)) {
        return UI_CMD_APPLY_FAILED;
    }
    if (opts->trunk_enable != 1 || current_cc_freq(state) == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    return run_manual_retune_guarded(opts, state, apply_manual_return_to_cc_locked);
}

static int
apply_user_block_transition_locked(dsd_opts* opts, dsd_state* state, int p25_live, const char* tune_reason,
                                   const char* sm_source) {
    // The calls end below before the P25 Phase 2 playout drains: what it queued for them plays under the verdict the
    // block just set, taken while they are still active (issue #651).
    dsd_p25p2_playout_note_policy(opts, state);
    long cc_freq = 0;
    dsd_trunk_tune_result tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    uint64_t request_id = 0U;
    const int sym_rate = cc_symbol_rate(opts, state, 1);
    const long tetra_home = tetra_sm_return_cc_hz(state);
    int same_system = 0;
    const manual_move_judge judge = manual_move_judge_before(opts, state, sym_rate);
    if (opts->trunk_enable == 1) {
        cc_freq = current_cc_freq(state);
        same_system = ui_move_is_same_p25_system(state, cc_freq);
        if (cc_freq != 0
            && !request_manual_tune(opts, state, cc_freq, sym_rate, tune_reason, &tune_result, &request_id, NULL)) {
            return UI_CMD_APPLY_FAILED;
        }
    }
    if (cc_freq != 0) {
        /* A return, as the Return-to-CC is: the patch table follows ui_manual_move_patches(). */
        /* Under the tick guard, taken unless this thread holds it already (the command's or the P25 retune's hold). */
        const int taken = ui_rxid_guard_enter(p25_sm_tick_guard_held_by_caller());
        ui_manual_move_patches(state, same_system);
        ui_rxid_guard_leave(taken);
    }

    reset_call_tracking(opts, state, 1);
    if (cc_freq != 0) {
        /* The return left the blocked call's carrier: the no-carrier pass below forgets its privacy, but only the DMR
           machine's judgement holds the next carrier's voice. */
        manual_move_judge_after(opts, state, &judge, cc_freq);
        /* Before the no-carrier pass, which would tick a machine that still owns the return. */
        hand_tetra_sm_home(opts, state, tetra_home);
    }
    if (opts->trunk_enable == 1) {
        dsd_engine_no_carrier_locked(opts, state);
        state->trunk_cc_freq = cc_freq;
        if (cc_freq != 0) {
            hand_dmr_sm_over(opts, state, 1, cc_freq, request_id); // after the pass, which ticks a DMR owner whose
                                                                   // deadline returns it
        }
    }
    /* Wall clock only: the P25 handoff below stamps the monotonic CC sync from the
     * tune boundary itself, which is what its acquisition window is measured from. */
    mark_cc_sync(state, 0);
    set_cc_symbol_timing(opts, state, sym_rate);
    if (p25_live) {
        /* With no CC known nothing was tuned; tune_result is still FAILED and the
         * handoff declines, leaving the SM to its own stale-context recovery. */
        hand_p25_sm_to_cc(opts, state, tune_result, request_id, sm_source);
    }
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_lockout_decoder_transition_locked(dsd_opts* opts, dsd_state* state, int p25_live) {
    return apply_user_block_transition_locked(opts, state, p25_live, "Lockout return-to-CC", "user-lockout");
}

static int
apply_skip_decoder_transition_locked(dsd_opts* opts, dsd_state* state, int p25_live) {
    return apply_user_block_transition_locked(opts, state, p25_live, "Skip return-to-CC", "user-skip");
}

/* A trunked channel or candidate cycle moves the receiver without a carrier boundary, so it restarts a startup
   control-channel window itself (issue #703); with trunking off the carrier boundary did. Before any protocol owns the
   trunk the cycle runs unguarded (p25_live is 0), so the P25 note takes the tick guard here. */
static void
cycle_rearms_cold_start_window(dsd_opts* opts, dsd_state* state, int p25_live) {
    if (opts->trunk_enable != 1) {
        return;
    }
    if (!p25_live) {
        p25_sm_tick_guard_enter();
    }
    p25_sm_cold_start_note_retune(p25_sm_get_ctx(), opts, state);
    if (!p25_live) {
        p25_sm_tick_guard_leave();
    }
    dmr_sm_note_operator_move(dmr_sm_get_ctx(), opts, state);
    nxdn_cc_hunt_note_retune(opts, state);
}

/* The candidate leg of a cycle in direction @p dir (1 Next, -1 Previous; issue #666). */
static int
try_manual_candidate_cycle_locked(dsd_opts* opts, dsd_state* state, int p25_live, int dir) {
    long cand = 0;
    dsd_trunk_cc_candidates_cursor cursor;
    dsd_trunk_cc_candidates_checkpoint(state, &cursor);
    if (opts->p25_prefer_candidates != 1
        || !(dir < 0 ? p25_cc_prev_candidate(state, &cand) : p25_cc_next_candidate(state, &cand))) {
        return UI_CMD_APPLY_UNHANDLED;
    }
    const int sym_rate = cc_symbol_rate(opts, state, 0);
    dsd_trunk_tune_result tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    uint64_t request_id = 0U;
    const manual_move_judge judge = manual_move_judge_before(opts, state, sym_rate);
    if (!request_manual_tune(opts, state, cand, sym_rate, "Candidate cycle", &tune_result, &request_id, NULL)) {
        if (tune_result == DSD_TRUNK_TUNE_RESULT_DEFERRED) {
            /* Nothing was tuned, so nothing was tried: the next press picks the same candidate (issue #666). A
               refusal keeps it passed, as before. */
            dsd_trunk_cc_candidates_restore(state, &cursor);
        }
        return UI_CMD_APPLY_FAILED;
    }

    reset_call_tracking(opts, state, 0);
    if (opts->trunk_enable != 1) {
        /* With trunking off the candidate list is no system the receiver follows: the next entry is another carrier
           (issue #575). */
        svc_operator_carrier_boundary(opts, state, p25_live);
    } else {
        ui_user_move_leaves_network(opts, state, p25_live, 0, DSD_TUNING_MOVE_OWN_CC_HUNT);
        manual_move_judge_after(opts, state, &judge, cand);
    }
    hand_tetra_sm_over(opts, state);
    cycle_rearms_cold_start_window(opts, state, p25_live);
    LOG_INFO("Candidate Cycle: tuning to %.06lf MHz\n", (double)cand / 1000000);
    mark_cc_sync(state, 1);
    set_cc_symbol_timing(opts, state, sym_rate);
    if (p25_live) {
        hand_p25_sm_to_cc(opts, state, tune_result, request_id, "candidate-cycle");
    }
    return UI_CMD_APPLY_COMPLETED;
}

/* The row an untyped walk lands on (issue #666): from @p start, which is examined first, one row at a time in direction
   @p dir (1 forward, -1 back), wrapping, the first with a frequency that is not avoided and that begins its run of
   equal frequencies (row 0 always begins one). A run is one channel, so an avoided first row skips its run. One pass
   over the list at most; -1 for none. */
static int
lcn_cycle_pick(const dsd_state* state, int start, int dir) {
    const int count = state->lcn_freq_count;
    int row = start;
    for (int examined = 0; examined < count; examined++) {
        const long freq = *dsd_state_trunk_lcn_slot_const(state, row);
        if (freq != 0 && !dsd_state_trunk_lcn_avoid_get(state, (size_t)row)
            && (row == 0 || *dsd_state_trunk_lcn_slot_const(state, row - 1) != freq)) {
            return row;
        }
        row = (row + dir + count) % count;
    }
    return -1;
}

/* The cursor, the row heard and the retry after a walk in direction @p dir tuned @p row and the tune ended in
   @p result (issue #666): the walk's row rules (dsd_engine_channel_walk_note_outcome()), shared with the walk the -Y
   scan owns. A deferral changes nothing, so the next press tries the same row. */
static void
lcn_cycle_on_tune_outcome(dsd_state* state, int row, int dir, dsd_trunk_tune_result result) {
    if (result == DSD_TRUNK_TUNE_RESULT_DEFERRED) {
        return;
    }
    dsd_engine_channel_walk_note_outcome(state, row, dir, result == DSD_TRUNK_TUNE_RESULT_OK);
}

/* A walk off any scan (no -Y running) landed on @p freq for @p row (issue #644 B-2: only once the front end confirmed
   it): the calls end and what was received goes, the cursor and the row heard follow while @p row_current (the list
   and the row are still the ones walked; otherwise only the frequency stands), and a P25 SM that owns the trunk is
   handed back its control channel (@p tune_result, @p request_id from request_manual_tune()). Under trunking the move
   is judged as @p judge says (manual_move_judge_before()). Row keys take effect only under -Y
   (docs/csv-formats.md), so none apply here. */
static void
lcn_cycle_finish(dsd_opts* opts, dsd_state* state, int row, long freq, int p25_live, int row_current,
                 dsd_trunk_tune_result tune_result, uint64_t request_id, const manual_move_judge* judge) {
    reset_call_tracking(opts, state, 0);
    if (opts->trunk_enable != 1) {
        /* A conventional list's next channel is another carrier; a trunked system's channel list is the system's own
           (issue #575), but the user moved, so what was received before is not this channel's identity. */
        svc_operator_carrier_boundary(opts, state, p25_live);
    } else {
        ui_user_move_leaves_network(opts, state, p25_live, 0, DSD_TUNING_MOVE_OTHER);
        manual_move_judge_after(opts, state, judge, freq);
    }
    hand_tetra_sm_over(opts, state);
    cycle_rearms_cold_start_window(opts, state, p25_live);
    LOG_INFO("Channel Cycle: tuning to %.06lf MHz\n", (double)freq / 1000000);
    if (row_current) {
        lcn_cycle_on_tune_outcome(state, row, 1, DSD_TRUNK_TUNE_RESULT_OK);
    }
    mark_cc_sync(state, 1);
    if (p25_live) {
        hand_p25_sm_to_cc(opts, state, tune_result, request_id, "channel-cycle");
    }
}

/* Whether @p row of the list @p list_rev is still on @p freq, and no scan has taken the list since: a walk's late
   outcome names it only then. */
static int
lcn_cycle_row_still_current(const dsd_opts* opts, const dsd_state* state, int row, long freq, uint64_t list_rev) {
    return !dsd_channel_scan_owns_tuner(opts, state) && opts->trunk_scan_enabled != 1 && row >= 0
           && row < state->lcn_freq_count && state->lcn_list_rev == list_rev
           && *dsd_state_trunk_lcn_slot_const(state, row) == freq;
}

void
dsd_app_channel_walk_settled(dsd_opts* opts, dsd_state* state, int row, int dir, uint32_t requested_hz,
                             uint64_t list_rev, int landed, int move_judge, long move_from_hz) {
    if (!opts || !state) {
        return;
    }
    const long freq = (long)requested_hz;
    const int row_current = lcn_cycle_row_still_current(opts, state, row, freq, list_rev);
    if (!landed) {
        /* The front end refused the row late: passed or kept for a retry, as at a refusal in the press. */
        if (row_current) {
            lcn_cycle_on_tune_outcome(state, row, dir, DSD_TRUNK_TUNE_RESULT_FAILED);
        }
        return;
    }
    /* As the press runs it (run_manual_retune_guarded()): the move, its decoder resets and the SM handoff as one step
       under the watchdog's guard when the P25 SM owns the trunk. */
    const int p25_live = p25_sm_owns_trunk(opts, state);
    if (p25_live) {
        p25_sm_tick_guard_enter();
    }
    manual_tune_moved(opts, state);
    /* Judged as the press judged the move, from where it read the receiver before its tune (issue #834): the receiver
       may have reached the row by now, so reading it here would say nothing of where it was. */
    const manual_move_judge judge = {move_judge, move_from_hz};
    lcn_cycle_finish(opts, state, row, freq, p25_live, row_current, DSD_TRUNK_TUNE_RESULT_OK, 0U, &judge);
    if (p25_live) {
        p25_sm_tick_guard_leave();
    }
}

/* Where a backward untyped walk starts looking (issue #666): before the row a refused Previous left to retry, else
   before the row heard, taken back to the first row of its run of equal frequencies (a run is one channel; never
   across row 0), wrapping; with neither, at the last row. */
/* The first row of @p row's run of equal frequencies (a run is one channel; never across row 0); -1 stays -1. */
static int
lcn_run_first(const dsd_state* state, int row) {
    while (row > 0 && *dsd_state_trunk_lcn_slot_const(state, row - 1) == *dsd_state_trunk_lcn_slot_const(state, row)) {
        row--;
    }
    return row;
}

static int
lcn_cycle_back_start(const dsd_state* state) {
    const int count = state->lcn_freq_count;
    int anchor = dsd_state_lcn_back_retry_row(state);
    if (anchor < 0) {
        anchor = lcn_run_first(state, dsd_state_lcn_heard_row(state));
    }
    return anchor < 0 ? count - 1 : (anchor - 1 + count) % count;
}

/* Where a walk in direction @p dir starts looking (issue #666): forward at the cursor, back at lcn_cycle_back_start().
   While an earlier walk's tune, or the -Y timed step's, is still pending, from the row it went to instead, in this
   press's direction (issue #644): the cursor waits for that landing, so quick presses and key auto-repeat would
   otherwise pick the same row again; back, from the first row of its run. This press's tune supersedes the earlier one, whose record then settles
   nothing. */
static int
lcn_cycle_start(const dsd_state* state, int dir) {
    const int count = state->lcn_freq_count;
    const int pending_row = dsd_engine_manual_tune_pending_row(state, NULL);
    if (pending_row >= 0 && pending_row < count) {
        /* Back leaves the pending row's whole run, as from the row heard. */
        const int from = dir < 0 ? lcn_run_first(state, pending_row) : pending_row;
        return (from + dir + count) % count;
    }
    if (dir < 0) {
        return lcn_cycle_back_start(state);
    }
    return (state->lcn_freq_roll < 0 || state->lcn_freq_roll >= count) ? 0 : state->lcn_freq_roll;
}

/* The walk to @p row in direction @p dir off any scan (no -Y running; issue #644 B-2): one leg, the backend io_control
   selects. A tune that timed out is noted (DSD_MANUAL_TUNE_LCN_CYCLE) and settled by the engine's poll through
   dsd_app_channel_walk_settled(): the row, the call boundary and the handoffs wait for its landing. */
static int
lcn_cycle_walk_off_scan(dsd_opts* opts, dsd_state* state, int p25_live, int row, int dir) {
    const long freq = *dsd_state_trunk_lcn_slot(state, row);
    const uint32_t prior_hz = opts->rtlsdr_center_freq;
    dsd_trunk_tune_result tune_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    uint64_t request_id = 0U;
    uint64_t pending_id = 0U;
    const manual_move_judge judge = manual_move_judge_before(opts, state, 0);
    if (!request_manual_tune(opts, state, freq, 0, "Channel cycle", &tune_result, &request_id, &pending_id)) {
        lcn_cycle_on_tune_outcome(state, row, dir, tune_result);
        return UI_CMD_APPLY_FAILED;
    }
    if (pending_id != 0U) {
        dsd_engine_manual_tune_note_lcn_cycle(state, pending_id, (uint32_t)freq, prior_hz, row, dir, 0);
        /* Its late landing is judged as this press would judge it (dsd_app_channel_walk_settled()). */
        dsd_engine_manual_tune_note_walk_judge(pending_id, judge.kind, judge.receiver_hz);
        return UI_CMD_APPLY_COMPLETED;
    }
    lcn_cycle_finish(opts, state, row, freq, p25_live, 1, tune_result, request_id, &judge);
    return UI_CMD_APPLY_COMPLETED;
}

/* One untyped (or -T) list step in direction @p dir (1 Next, -1 Previous; issue #666). Forward starts at the cursor,
   whatever a refused Previous left to retry; back, at lcn_cycle_back_start(); and while an earlier walk's tune or the
   -Y timed step's is still pending, from that tune's row in this press's direction (lcn_cycle_start(), issue #644).
   The running untyped -Y scan owns its walk (dsd_engine_channel_scan_walk_row(): both front ends, the row and its keys
   on the confirmed landing); any other walk is lcn_cycle_walk_off_scan()'s. */
static int
apply_manual_lcn_cycle_untyped_dir_locked(dsd_opts* opts, dsd_state* state, int p25_live, int dir) {
    /* A press acts on the scan whatever it comes to, nowhere to land included: an entry waiting on its row's landing
       holds nothing when it lands (issue #644). The walk below cancels it too; this covers every way out. */
    dsd_engine_channel_scan_entry_supersede(state);
    const int count = state->lcn_freq_count;
    if (count <= 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (dir > 0) {
        dsd_state_lcn_back_retry_clear(state);
    }
    const int start = lcn_cycle_start(state, dir);
    const int row = lcn_cycle_pick(state, start, dir);
    if (row < 0) {
        /* Nowhere to land: the row heard, the keys and the calls stay. Forward, the cursor steps on, as it always has;
           back, nothing moves. */
        if (dir > 0) {
            state->lcn_freq_roll = start + 1 >= count ? 0 : start + 1;
        }
        return UI_CMD_APPLY_COMPLETED;
    }
    if (opts->scanner_mode != 1) {
        return lcn_cycle_walk_off_scan(opts, state, p25_live, row, dir);
    }
    LOG_INFO("Channel Cycle: tuning to %.06lf MHz\n", (double)*dsd_state_trunk_lcn_slot(state, row) / 1000000);
    const dsd_scan_walk_result walked = dsd_engine_channel_scan_walk_row(opts, state, row, dir);
    return walked == DSD_SCAN_WALK_LANDED || walked == DSD_SCAN_WALK_PENDING ? UI_CMD_APPLY_COMPLETED
                                                                             : UI_CMD_APPLY_FAILED;
}

/* A list step in direction @p dir: a typed -Y list's rows through the channel scan, any other list here. */
static int
apply_manual_lcn_cycle_dir_locked(dsd_opts* opts, dsd_state* state, int p25_live, int dir) {
    if (opts->scanner_mode == 1 && dsd_channel_modes_present(state)) {
        return dsd_engine_channel_scan_step_manual_dir(opts, state, dir) < 0 ? UI_CMD_APPLY_FAILED
                                                                             : UI_CMD_APPLY_COMPLETED;
    }
    return apply_manual_lcn_cycle_untyped_dir_locked(opts, state, p25_live, dir);
}

static int
apply_manual_lcn_cycle_locked(dsd_opts* opts, dsd_state* state, int p25_live) {
    return apply_manual_lcn_cycle_dir_locked(opts, state, p25_live, 1);
}

static int
apply_manual_lcn_cycle(dsd_opts* opts, dsd_state* state) {
    return run_manual_retune_guarded(opts, state, apply_manual_lcn_cycle_locked);
}

/* #506: both legs retune through the tuning hooks, past p25_sm_release(), exactly
 * like the lockout and the return-to-CC do. Without the handoff the SM stays TUNED on
 * the assignment it was following and refuses every later grant as a preemption of it.
 * @p dir is the cycle's direction: 1 Next, -1 Previous (issue #666). Next is a forward start whichever leg takes it, so
 * it drops the row a refused Previous left to retry before the leg is chosen: a candidate Next, which never reaches the
 * list walk's own clear, would otherwise leave that row for the next Previous on the list. */
static int
apply_manual_channel_cycle_dir_locked(dsd_opts* opts, dsd_state* state, int p25_live, int dir) {
    if (dir > 0) {
        dsd_state_lcn_back_retry_clear(state);
    }
    if (opts->scanner_mode == 1 && dsd_channel_modes_present(state)) {
        return apply_manual_lcn_cycle_dir_locked(opts, state, p25_live, dir);
    }
    const int candidate_status = try_manual_candidate_cycle_locked(opts, state, p25_live, dir);
    if (candidate_status != UI_CMD_APPLY_UNHANDLED) {
        return candidate_status;
    }
    return apply_manual_lcn_cycle_dir_locked(opts, state, p25_live, dir);
}

static int
apply_manual_channel_cycle_next_locked(dsd_opts* opts, dsd_state* state, int p25_live) {
    return apply_manual_channel_cycle_dir_locked(opts, state, p25_live, 1);
}

static int
apply_manual_channel_cycle_prev_locked(dsd_opts* opts, dsd_state* state, int p25_live) {
    return apply_manual_channel_cycle_dir_locked(opts, state, p25_live, -1);
}

static int
apply_manual_channel_cycle(dsd_opts* opts, dsd_state* state, int dir) {
    return run_manual_retune_guarded(
        opts, state, dir < 0 ? apply_manual_channel_cycle_prev_locked : apply_manual_channel_cycle_next_locked);
}

/* A raw I/Q stream source (issue #743): its spec and rate are checked as the network spec reads them. */
static int
cfg_is_iq_stream_source(const dsdneoUserConfig* cfg) {
    return cfg && cfg->has_input
           && (cfg->input_source == DSDCFG_INPUT_IQTCP || cfg->input_source == DSDCFG_INPUT_IQUDP);
}

/* A receiver's IF audio source (issue #947): its spec and IF settings are checked as its start reads them. */
static int
cfg_is_if_audio_source(const dsdneoUserConfig* cfg) {
    return cfg && cfg->has_input && cfg->input_source == DSDCFG_INPUT_IFAUDIO;
}

/* A fixed live stream source (issues #743, #947; a raw I/Q stream or a receiver's IF audio): an RTL-family input whose
   rate its source sets and whose channel DSD-neo cannot tune. */
static int
cfg_is_fixed_stream_source(const dsdneoUserConfig* cfg) {
    return dsd_user_config_fixed_stream_kind(cfg) != DSD_FIXED_STREAM_NONE;
}

#ifdef USE_RADIO

static int
cfg_uses_rtl_runtime(const dsdneoUserConfig* cfg) {
    if (!cfg || !cfg->has_input) {
        return 0;
    }
    return cfg->input_source == DSDCFG_INPUT_RTL || cfg->input_source == DSDCFG_INPUT_RTLTCP
           || cfg->input_source == DSDCFG_INPUT_SOAPY || cfg->input_source == DSDCFG_INPUT_AIRSPY
           || cfg_is_fixed_stream_source(cfg);
}

static void
apply_cfg_live_rtl_ppm_request(dsd_opts* opts, const dsdneoUserConfig* cfg, int old_audio_in_type) {
    /* A stream has no tuner to correct: its config's rtl_ppm is not applied (the sender tunes). Nor does an Airspy take
       a correction, one that a config naming another source without a device leaves running included. */
    if (!opts || old_audio_in_type != AUDIO_IN_RTL || opts->audio_in_type != AUDIO_IN_RTL || !cfg_uses_rtl_runtime(cfg)
        || !cfg->rtl_ppm_is_set || cfg_is_fixed_stream_source(cfg)
        || dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)) {
        return;
    }
    /* Config apply must mint a fresh request generation even when the input
     * device string is unchanged, otherwise same-value retries after a failed
     * apply are mistaken for stale state and never reach the controller.
     * Omitted rtl_ppm must preserve the live correction instead of clearing it
     * back to the config struct's zero-initialized default. */
    (void)rtl_stream_request_ppm(opts, cfg->rtl_ppm);
}

/* The squelch a config staged, handed to a receiver that keeps running: what its channel runs, the analog default
   where it belongs (issue #899), and under a scan row's suspended scope the row's over what the config left
   (svc_rtl_push_channel_squelch()), so no block of it runs under the config's bare value first. */
static void
apply_cfg_push_squelch(dsd_opts* opts, const dsd_state* state) {
    svc_rtl_push_channel_squelch(opts, state);
}

/* The DSP bandwidth request, squelch and monitor volume a radio [input] applies, a raw I/Q stream's included. */
static void
apply_cfg_rtl_receive(dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    /* An unsupported rtl_bw_khz runs at the 48 kHz default, as at startup and as the config check warns: the loader
       keeps any integer, and the stream builds its rate from the stored bandwidth. */
    if (cfg->rtl_bw_khz) {
        dsd_opts_set_rtl_dsp_bw(opts, dsd_analog_rtl_dsp_bw_or_default(cfg->rtl_bw_khz),
                                DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    }
    /* A config's squelch keys are a squelch someone chose (issue #899); without them the analog default comes back
       over the off this writes wherever it belongs (the drain's dsd_squelch_analog_default_sync()). */
    if (cfg->rtl_sql_is_set) {
        dsd_squelch_analog_default_end(opts);
    }
    /* rtl_sql is the same setting the CLI `sql` field carries, so it converts the
     * same way: negative is decibels, 0 is off. Storing the raw integer put a
     * -50 dB request in as a power of -50, which switches the squelch off.
     * Unlike the sibling keys below, 0 is a real value here rather than "key
     * omitted", so this applies unconditionally — as the startup loader does. */
    opts->rtl_squelch_level = dsd_squelch_level_from_sql((double)cfg->rtl_sql);
    /* The mode beside it: rtl_sql_mode = auto or noise puts rtl_sql_margin_db (over the learned floor, or of FM
       quieting) in force (issue #518 follow-up), the level kept beneath for a switch back. */
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    dsd_squelch_analog_default_note_written(opts);
    if (dsd_squelch_mode_is_dynamic(cfg->rtl_sql_mode)) {
        const dsd_squelch_setting dynamic = dsd_squelch_setting_dynamic(
            cfg->rtl_sql_mode, cfg->rtl_sql_margin_db > 0 ? cfg->rtl_sql_margin_db : DSD_SQUELCH_MARGIN_DEFAULT_DB);
        dsd_squelch_setting_store(opts, &dynamic);
    }
    apply_cfg_push_squelch(opts, state);
    if (cfg->rtl_volume) {
        opts->rtl_volume_multiplier = dsd_opts_rtl_volume_multiplier_or_default(cfg->rtl_volume);
    }
}

/* An [input] that names no source set the running input's squelch from its keys (issue #899): a radio receiver that
   keeps running hears the gate of its channel now, not at its next start. */
static void
apply_cfg_push_sourceless_squelch(dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    if (cfg->has_input && cfg->input_source == DSDCFG_INPUT_UNSET && cfg->rtl_sql_is_set
        && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx) {
        apply_cfg_push_squelch(opts, state);
    }
}

static void
apply_cfg_rtl_common(dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    if (cfg->rtl_freq[0]) {
        uint32_t hz = dsd_parse_freq_hz(cfg->rtl_freq);
        if (hz > 0) {
            opts->rtlsdr_center_freq = hz;
        }
    }
    apply_cfg_rtl_receive(opts, state, cfg);
    if (dsd_user_config_rtl_gain_is_set(cfg)) {
        opts->rtl_gain_value = cfg->rtl_gain;
    }
}

/* A config's gain under --trunk-scan is the configured gain the scan puts back at each switch, like a live edit: taken
   before the reopen, with the gain in force left at the parked target's own rtl_gain (@p before's) when it overrides,
   so the device reopens on the gain the target runs. Returns 1 with the configured gain it replaced in @p prev when
   it took the config's gain, for apply_cfg_settle_scan_gain(). Caller holds the P25 SM tick guard. */
static int
apply_cfg_stage_scan_gain(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const ui_cfg_rollback* before,
                          int* prev) {
    if (!dsd_user_config_rtl_gain_is_set(cfg) || opts->trunk_scan_enabled != 1
        || state->trunk_scan_target_count == 0U) {
        return 0;
    }
    *prev = state->trunk_scan_configured_gain;
    if (dsd_engine_trunk_scan_set_configured_gain(opts, state, cfg->rtl_gain) == 0) {
        opts->rtl_gain_value = before->input.rtl_gain_value;
    }
    return 1;
}

/* An apply that ui_cfg_settle_reopen() rolled back (@p settled -1 with an input running before, which it put back) puts
   back the configured gain apply_cfg_stage_scan_gain() replaced. An apply it kept -- the reopened input runs, or it
   started with none running before, refused the scan row (1) or failed (-1), and the config stays applied -- keeps
   the config's. Returns @p settled. */
static int
apply_cfg_settle_scan_gain(dsd_opts* opts, dsd_state* state, const ui_cfg_rollback* before, int staged, int prev,
                           int settled) {
    if (staged && settled < 0 && before->input.running) {
        (void)dsd_engine_trunk_scan_set_configured_gain(opts, state, prev);
    }
    return settled;
}

/* A config whose [input] spec is the running input's, or that builds none, reopens nothing for a new spec, but what the
   stream reads only when it opens still has to reach it. That is the gain the config names: a live gain edit does not
   rewrite the spec, and a SoapySDR spec carries no gain at all, so the spec alone cannot tell the gain changed. And it
   is the digital resample policy or a SoapySDR device setting it changes (ui_cfg_rollback::open_settings_change, issue
   #1072), which no spec carries. The gain is taken as a reopen takes it (under --trunk-scan as the configured gain, a
   parked target's own gain left in force), and the input restarts, once, when the gain in force or one of those
   settings changed, with a reopen's rollback. A gain the config does not name stays. An Airspy's gains are its own
   settings. Caller holds the P25 SM tick guard. */
static int
apply_cfg_rtl_same_channel_restart(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                                   const ui_cfg_rollback* before) {
    /* The input keeps the frequency and DSP bandwidth it runs: a scanner may own the frequency (a config saved on
       another channel must not detune it), and a new DSP rate would want the width checks a reopen gets
       (cfg_radio_reopen() calls this restart one at the running rate). A SoapySDR config's own frequency and
       bandwidth, which its spec cannot carry, wait for an [input] that reopens the device. */
    opts->rtlsdr_center_freq = before->input.rtlsdr_center_freq;
    dsd_opts_set_rtl_dsp_bw(opts, before->input.rtl_dsp_bw_khz, before->input.rtl_dsp_bw_source);
    /* An I/Q replay plays the gain its capture recorded (its open sets it), so a new gain reopens nothing: a restart
       would rewind the replay to its first sample and put decode time back on the system clock. A bandwidth request
       or a mode the replay's rate follows goes to its re-plan (apply_cfg_replay_replan()), which reopens it once,
       where it stopped (issue #701). A raw I/Q stream has no gain DSD-neo sets either (issue #743): its re-plan
       restarts it only for a new rate. */
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        opts->rtl_gain_value = before->input.rtl_gain_value;
        return 0;
    }
    int prev_gain = 0;
    int staged = 0;
    if (cfg_uses_rtl_runtime(cfg) && dsd_user_config_rtl_gain_is_set(cfg) && cfg->input_source != DSDCFG_INPUT_AIRSPY) {
        opts->rtl_gain_value = cfg->rtl_gain;
        staged = apply_cfg_stage_scan_gain(opts, state, cfg, before, &prev_gain);
    }
    /* Beside a running Airspy the gain an RTL-SDR source names waits for the next receiver (issue #1174). */
    if ((opts->rtl_gain_value == before->input.rtl_gain_value
         || dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev))
        && !before->open_settings_change) {
        return 0;
    }
    return apply_cfg_settle_scan_gain(opts, state, before, staged, prev_gain,
                                      ui_cfg_settle_reopen(opts, state, svc_rtl_restart_locked(opts, state), before));
}

/* A config's RTL-family [input] that builds a spec other than the RTL-family input's (@p before, the input the apply
   found) reopens the device with the config's tuning, or opens it when no stream ran. Returns what
   ui_cfg_settle_reopen() makes of the stream's start: -1 when it failed, or ran but refused the scan row on air (the
   running input put back, or none to put back), 1 when the input it opened with none running before refused that row,
   0 otherwise. */
static int
apply_cfg_rtl_hot_restart(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                          const ui_cfg_rollback* before) {
    if (!cfg_uses_rtl_runtime(cfg) || before->input.audio_in_type != AUDIO_IN_RTL
        || opts->audio_in_type != AUDIO_IN_RTL) {
        if (before->open_settings_change) {
            /* The squelch it staged goes with the open. */
            return apply_cfg_rtl_same_channel_restart(opts, state, cfg, before);
        }
        apply_cfg_push_sourceless_squelch(opts, state, cfg);
        return 0;
    }
    if (before->radio.keeps_input) {
        /* The input keeps running, so the receive settings the config staged reach it here, not through a start: the
           squelch goes to the demodulator's own copy, as apply_cfg_rtl_receive() hands it a reopened input's. A spec
           that carries no squelch (a raw I/Q stream's, a SoapySDR device's) builds the same spec whatever the config's
           rtl_sql, so a new squelch alone lands here. The monitor volume is read from the options as each block plays,
           and the DSP bandwidth request goes to the re-plan (apply_cfg_replay_replan()); a stream rate it could not
           plan was refused before anything was staged (cfg_check_fixed_stream_input()), and a restart, for a new rate,
           a new gain or a setting read at the open, opens with them. */
        const int rc = apply_cfg_rtl_same_channel_restart(opts, state, cfg, before);
        if (rc == 0) {
            apply_cfg_push_squelch(opts, state);
        }
        return rc;
    }

    if (cfg_is_fixed_stream_source(cfg)) {
        /* A fixed live stream (a raw I/Q stream, issue #743): no tuner keys, and the receiver is on its FREQ once it
           starts (dsd_engine_note_stream_source()). */
        apply_cfg_rtl_receive(opts, state, cfg);
        opts->rtltcp_enabled = 0;
    } else if (cfg->input_source == DSDCFG_INPUT_RTLTCP) {
        if (cfg->rtltcp_host[0]) {
            DSD_SNPRINTF(opts->rtltcp_hostname, sizeof opts->rtltcp_hostname, "%s", cfg->rtltcp_host);
        }
        if (cfg->rtltcp_port) {
            opts->rtltcp_portno = cfg->rtltcp_port;
        }
        apply_cfg_rtl_common(opts, state, cfg);
        opts->rtltcp_enabled = 1;
    } else { // DSDCFG_INPUT_RTL (its dongle is the spec's device field) or DSDCFG_INPUT_SOAPY
        apply_cfg_rtl_common(opts, state, cfg);
        opts->rtltcp_enabled = 0;
    }
    int prev_gain = 0;
    const int staged = apply_cfg_stage_scan_gain(opts, state, cfg, before, &prev_gain);
    return apply_cfg_settle_scan_gain(opts, state, before, staged, prev_gain,
                                      ui_cfg_settle_reopen(opts, state, svc_rtl_restart_locked(opts, state), before));
}
#endif

/* What a config's reopen of the running input did (issue #634): CFG_REOPEN_NOTHING when it reopened nothing, else the
   dsd_audio_input_switch_result of the reopen. A reopen goes through the input switch, so one that fails keeps the
   running input, and the input name the config wrote is put back. */
enum { CFG_REOPEN_NOTHING = -1 };

/* What became of the input when a config apply's reopen of it failed (issue #947), as flags: CFG_INPUT_OPENED (0)
   when none failed; CFG_INPUT_OLD_RUNS when the input that ran before runs on (kept, or a UDP input started again);
   CFG_INPUT_NONE_RUNS when it is lost (a UDP input that did not bind again). */
enum { CFG_INPUT_OPENED = 0, CFG_INPUT_OLD_RUNS = 1, CFG_INPUT_NONE_RUNS = 2 };

static int
apply_cfg_tcp_hot_restart(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const char* old_audio_in_dev,
                          int old_audio_in_type) {
    if (!cfg->has_input || cfg->input_source != DSDCFG_INPUT_TCP || old_audio_in_type != AUDIO_IN_TCP
        || strncmp(old_audio_in_dev, "tcp", 3) != 0 || strncmp(opts->audio_in_dev, "tcp", 3) != 0
        || strncmp(old_audio_in_dev, opts->audio_in_dev, sizeof opts->audio_in_dev) == 0) {
        return CFG_REOPEN_NOTHING;
    }

    char host[sizeof opts->tcp_hostname];
    DSD_SNPRINTF(host, sizeof host, "%s", cfg->tcp_host[0] ? cfg->tcp_host : opts->tcp_hostname);
    const int port = cfg->tcp_port ? cfg->tcp_port : opts->tcp_portno;
    const int rc = svc_tcp_connect_audio(opts, state, host, port);
    if (rc != DSD_AUDIO_INPUT_SWITCHED) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", old_audio_in_dev);
        LOG_ERROR("Config: failed to reconnect TCP audio %s:%d\n", host, port);
    }
    return rc;
}

static int
apply_cfg_udp_hot_restart(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const char* old_audio_in_dev,
                          int old_audio_in_type) {
    /* The same endpoint is left alone only while it runs: one a failed switch lost (no context) binds again. */
    if (!cfg->has_input || cfg->input_source != DSDCFG_INPUT_UDP || old_audio_in_type != AUDIO_IN_UDP
        || strncmp(old_audio_in_dev, "udp", 3) != 0 || strncmp(opts->audio_in_dev, "udp", 3) != 0
        || (strncmp(old_audio_in_dev, opts->audio_in_dev, sizeof opts->audio_in_dev) == 0 && opts->udp_in_ctx)) {
        return CFG_REOPEN_NOTHING;
    }

    /* The endpoint the config names, over the running one's; the running one stays in the options, for the switch to
       bind again should the new one not bind. */
    char bindaddr[sizeof opts->udp_in_bindaddr];
    DSD_SNPRINTF(bindaddr, sizeof bindaddr, "%s",
                 cfg->udp_addr[0] ? cfg->udp_addr : (opts->udp_in_bindaddr[0] ? opts->udp_in_bindaddr : "127.0.0.1"));
    const int port = cfg->udp_port ? cfg->udp_port : (opts->udp_in_portno ? opts->udp_in_portno : 7355);
    const int rc = svc_udp_input_config(opts, state, bindaddr, port);
    if (rc != DSD_AUDIO_INPUT_SWITCHED) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", old_audio_in_dev);
        LOG_ERROR("Config: failed to restart UDP input %s:%d\n", bindaddr, port);
    }
    return rc;
}

static void
rollback_cfg_file_hot_restart(dsd_opts* opts, dsd_state* state, const char* old_audio_in_dev, int old_audio_in_type,
                              int old_wav_sample_rate, int old_effective_input_rate, int failed_effective_input_rate) {
    if (!opts) {
        return;
    }

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", old_audio_in_dev);
    opts->audio_in_type = old_audio_in_type;
    dsd_opts_apply_input_sample_rate(opts, old_wav_sample_rate);

    if (state && failed_effective_input_rate != old_effective_input_rate) {
        dsd_state_rescale_symbol_timing(state, failed_effective_input_rate, old_effective_input_rate);
    }
}

/* What a config apply found, for its rate steps and cfg_settle_symbol_timing(): the input that ran, its rate, the mode,
   and the timing with the symbol rate it stands for. */
typedef struct {
    const char* input_dev;
    int input_type;
    int input_rate_hz;
    dsdneoUserDecodeMode decode_mode;
    int samples_per_symbol;
    int symbol_center;
    int jitter;
    int symbol_rate_hz;
} cfg_timing_before;

/* Taken at the start of an apply. @p old_input_dev is the apply's own copy of the input's name, filled by the caller. */
static cfg_timing_before
cfg_timing_capture(const dsd_opts* opts, const dsd_state* state, const char* old_input_dev) {
    const cfg_timing_before before = {old_input_dev,
                                      opts->audio_in_type,
                                      current_demod_rate(opts, state),
                                      dsd_infer_decode_mode_preset_exact(opts),
                                      state->samplesPerSymbol,
                                      state->symbolCenter,
                                      state->jitter,
                                      state->symbol_timing_symbol_rate_hz};
    return before;
}

/* The timing a config apply found, put back with its jitter and the symbol rate it stands for. A pair that could not
   run (no samples per symbol, a centre outside the symbol) is made one that can, as before. */
static void
restore_symbol_timing_snapshot(dsd_state* state, const cfg_timing_before* before) {
    if (!state) {
        return;
    }

    int restored_sps = before->samples_per_symbol > 0 ? before->samples_per_symbol : 10;
    int restored_center = before->symbol_center;
    if (restored_center < 0 || restored_center >= restored_sps) {
        restored_center = dsd_opts_symbol_center(restored_sps);
    }

    dsd_state_set_symbol_timing(state, restored_sps, restored_center, before->symbol_rate_hz);
    state->jitter = before->jitter;
}

/* A file config's rate staged for later file opens while the input that runs is no WAV, the live rate kept. A file
   reopen that failed (@p input_outcome not CFG_INPUT_OPENED) put back the staged rate it found (apply_cfg_note_reopen()):
   the refused config stages nothing. */
static void
restore_live_pcm_rate_after_staged_file_apply(dsd_opts* opts, const dsdneoUserConfig* cfg, int old_wav_sample_rate,
                                              int input_outcome) {
    if (!opts || !cfg || !cfg->has_input || cfg->input_source != DSDCFG_INPUT_FILE || !cfg->file_path[0]
        || input_outcome != CFG_INPUT_OPENED) {
        return;
    }
    if (opts->audio_in_type == AUDIO_IN_WAV) {
        return;
    }

    opts->staged_file_sample_rate = (cfg->file_sample_rate > 0) ? cfg->file_sample_rate : 48000;
    if (opts->wav_sample_rate != old_wav_sample_rate) {
        dsd_opts_apply_input_sample_rate(opts, old_wav_sample_rate);
    }
}

static int
audio_file_info_uses_container_metadata(const SF_INFO* info) {
    if (!info) {
        return 0;
    }

    int major_format = info->format & SF_FORMAT_TYPEMASK;
    return major_format != 0 && major_format != SF_FORMAT_RAW;
}

static int
cfg_file_runtime_should_apply(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    return opts && state && cfg && cfg->has_input && cfg->input_source == DSDCFG_INPUT_FILE && cfg->file_path[0];
}

static int
cfg_file_runtime_configured_rate(const dsd_opts* opts) {
    int configured_effective_input_rate = dsd_opts_effective_input_rate(opts);
    if (configured_effective_input_rate <= 0) {
        configured_effective_input_rate = 48000;
    }
    return configured_effective_input_rate;
}

static void
cfg_file_runtime_apply_wav_input(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                                 const cfg_timing_before* before, int configured_effective_input_rate) {
    if (strncmp(opts->audio_in_dev, cfg->file_path, sizeof opts->audio_in_dev) != 0) {
        restore_symbol_timing_snapshot(state, before);
        return;
    }

    const int raw_sample_rate = opts->wav_sample_rate;
    int active_sample_rate = opts->wav_sample_rate;
    if (audio_file_info_uses_container_metadata(opts->audio_in_file_info) && opts->audio_in_file_info->samplerate > 0) {
        active_sample_rate = opts->audio_in_file_info->samplerate;
    } else if (dsd_audio_path_is_rrc(opts->audio_in_dev)) {
        /* An M17 .rrc file runs at 48 kHz, as `-i` and the input switch run it; the configured rate stays the raw rate
           the next headerless file opens at (wav_header_replaced_rate). */
        active_sample_rate = DSD_AUDIO_RRC_SAMPLE_RATE_HZ;
    }
    if (active_sample_rate <= 0) {
        active_sample_rate = 48000;
    }
    if (opts->wav_sample_rate != active_sample_rate) {
        dsd_opts_apply_input_sample_rate(opts, active_sample_rate);
    }
    /* A header rate holds for this file only (issue #634). */
    opts->wav_header_replaced_rate =
        (raw_sample_rate > 0 && active_sample_rate != raw_sample_rate) ? raw_sample_rate : 0;

    int active_effective_input_rate = dsd_opts_effective_input_rate(opts);
    /* A [mode] without a decode key ran no preset (DSDCFG_MODE_UNSET): the session's own timing is rescaled. */
    if (cfg->has_mode
        && dsd_apply_decode_mode_symbol_timing(cfg->decode_mode, active_effective_input_rate, state) == 0) {
        dsd_audio_rescale_symbol_timing(state, active_effective_input_rate, active_effective_input_rate);
        return;
    }
    dsd_audio_rescale_symbol_timing(state, configured_effective_input_rate, active_effective_input_rate);
}

static void
cfg_file_runtime_apply_live_input(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                                  const cfg_timing_before* before) {
    int old_runtime_input_rate = before->input_rate_hz;
    if (old_runtime_input_rate <= 0) {
        old_runtime_input_rate = current_demod_rate(opts, state);
    }
    if (old_runtime_input_rate <= 0) {
        old_runtime_input_rate = 48000;
    }

    if (cfg->has_mode && dsd_apply_decode_mode_symbol_timing(cfg->decode_mode, old_runtime_input_rate, state) == 0) {
        return;
    }
    restore_symbol_timing_snapshot(state, before);
}

static void
apply_cfg_file_runtime_rate(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                            const cfg_timing_before* before) {
    if (!cfg_file_runtime_should_apply(opts, state, cfg)) {
        return;
    }

    const int configured_effective_input_rate = cfg_file_runtime_configured_rate(opts);
    if (opts->audio_in_type == AUDIO_IN_WAV) {
        cfg_file_runtime_apply_wav_input(opts, state, cfg, before, configured_effective_input_rate);
        return;
    }

    cfg_file_runtime_apply_live_input(opts, state, cfg, before);
}

static int
cfg_input_type_is_file(int type) {
    return type == AUDIO_IN_WAV || type == AUDIO_IN_SYMBOL_BIN || type == AUDIO_IN_SYMBOL_FLT;
}

/* Whether the input that ran before a config apply is the one that runs after it, at the same rate. A file input is
   known by its name. A live input (Pulse, TCP, UDP, stdin) that goes on while a file config stages a file for later
   has the staged file's name in audio_in_dev, not its own, so its kind and rate decide. */
static int
cfg_timing_input_went_on(const dsd_opts* opts, const cfg_timing_before* before, int rate_hz) {
    if (before->input_type != opts->audio_in_type || (before->input_rate_hz > 0 && before->input_rate_hz != rate_hz)) {
        return 0;
    }
    return !cfg_input_type_is_file(opts->audio_in_type)
           || strncmp(before->input_dev, opts->audio_in_dev, sizeof opts->audio_in_dev) == 0;
}

/* cfg_settle_symbol_timing() for a config that names a file input: the session's timing back whole when the apply
   changed nothing it depends on, otherwise what the steps wrote. @p mode_as_it_was: the config names a preset that
   leaves a single-rate mode as it was. */
static void
cfg_settle_file_config_timing(const dsd_opts* opts, dsd_state* state, const cfg_timing_before* before, int rate_hz,
                              int names_preset, int mode_as_it_was) {
    state->symbol_timing_rate_hz = rate_hz; /* whatever the steps wrote, it is the running input's */
    if (!cfg_timing_input_went_on(opts, before, rate_hz)) {
        return;
    }
    /* The steps' timing for a restated mode is the mode's own: a session that ran on another one is not put back. */
    if (names_preset && (!mode_as_it_was || state->samplesPerSymbol != before->samples_per_symbol)) {
        return;
    }
    restore_symbol_timing_snapshot(state, before);
}

/* The symbol timing once a config apply's input has settled (issue #1027), on a PCM input or a symbol capture.
   A config without a file input that names a decode preset: a single-rate mode the apply left as it was, on a session
   timed for it, keeps the session's timing; any other single-rate mode gets its own at the running rate; AUTO, TDMA
   or an analog preset keeps the session's.
   A config that names a file input is left as its rate steps left it (the stage's file rate,
   apply_cfg_file_runtime_rate()), with one exception: an apply that changed nothing the timing depends on puts the
   session's timing back whole, jitter included. The steps rescale for the config's file rate and apply a preset's
   timing without looking at what the apply changed: reloading a file config over its own session rounded DMR's 10
   samples per symbol to 9, and restating the mode beside a file staged for later lost the centre the slicer had
   moved to. "Nothing the timing depends on": the input that runs and its rate are the ones from before the apply
   (the same file loaded again, a file that was refused, a live input that goes on beside a staged file), and the
   config names no decode preset, or one that leaves a single-rate mode as it was with the steps' samples per symbol
   equal to the session's. No new timing is written here for a file config: a new mode, AUTO or TDMA, a changed input
   or rate are the steps' business as before (an exact timing at a new rate needs the symbol rate the session's
   rounded timing stands for, dsd_state::symbol_timing_symbol_rate_hz, which these steps do not use yet).
   A radio session is left as it is: its output times itself from the profile the receive-family code publishes. */
static void
cfg_settle_symbol_timing(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                         const cfg_timing_before* before) {
    apply_cfg_file_runtime_rate(opts, state, cfg, before);
    if (before->input_type == AUDIO_IN_RTL || opts->audio_in_type == AUDIO_IN_RTL) {
        return;
    }
    int rate_hz = dsd_opts_current_input_timing_rate(opts);
    if (rate_hz <= 0) {
        rate_hz = 48000;
    }
    const int old_rate_hz = before->input_rate_hz > 0 ? before->input_rate_hz : rate_hz;
    const int names_preset = cfg->has_mode && dsd_decode_mode_has_preset(cfg->decode_mode);
    const dsdneoUserDecodeMode mode = names_preset ? dsd_infer_decode_mode_preset_exact(opts) : DSDCFG_MODE_UNSET;
    const int own_rate = names_preset && dsd_decode_mode_has_own_symbol_rate(mode);
    if (cfg_file_runtime_should_apply(opts, state, cfg)) {
        cfg_settle_file_config_timing(opts, state, before, rate_hz, names_preset,
                                      own_rate && mode == before->decode_mode);
        return;
    }
    if (!names_preset) {
        state->symbol_timing_rate_hz = rate_hz;
        return;
    }
    if (own_rate) {
        (void)dsd_apply_decode_mode_symbol_timing(mode, rate_hz, state);
        if (mode != before->decode_mode || old_rate_hz != rate_hz
            || state->samplesPerSymbol != before->samples_per_symbol) {
            return;
        }
    }
    restore_symbol_timing_snapshot(state, before);
    /* The session's timing, at the rate it ran at: carried to the running rate, which the state records. */
    dsd_state_rescale_symbol_timing(state, old_rate_hz, rate_hz);
}

/* A running file input that a config moves to a symbol capture (.bin, .raw, .sym): opened by the input switch
   (dsd_audio_switch_input()), as a switch to it opens it, read as symbols. One that does not open leaves the running
   file, the config's input options put back (rollback_cfg_file_hot_restart()). */
static int
apply_cfg_symbol_file_reopen(dsd_opts* opts, dsd_state* state, const char* old_audio_in_dev, int old_audio_in_type,
                             int old_wav_sample_rate, int old_effective_input_rate,
                             int configured_effective_input_rate) {
    char path[sizeof opts->audio_in_dev];
    DSD_SNPRINTF(path, sizeof path, "%s", opts->audio_in_dev);
    dsd_audio_input_request req;
    DSD_MEMSET(&req, 0, sizeof req);
    req.kind = dsd_audio_path_input_kind(path);
    req.path = path;
    req.tcp_sockfd = DSD_INVALID_SOCKET;
    if (dsd_audio_switch_input(opts, state, &req) != DSD_AUDIO_INPUT_SWITCHED) {
        LOG_ERROR("Config: failed to open symbol file %s\n", path);
        rollback_cfg_file_hot_restart(opts, state, old_audio_in_dev, old_audio_in_type, old_wav_sample_rate,
                                      old_effective_input_rate, configured_effective_input_rate);
        return DSD_AUDIO_INPUT_KEPT;
    }
    return DSD_AUDIO_INPUT_SWITCHED;
}

/* The PCM file the options name opened into *@p file and *@p info, as `-i` opens it: an M17 .rrc file headerless at
   48 kHz whatever its first bytes, any other probed for a WAV header. 0, or -1 with the reason logged. */
static int
cfg_open_pcm_file_input(const dsd_opts* opts, SNDFILE** file, SF_INFO** info) {
    dsd_audio_file_refusal* why = (dsd_audio_file_refusal*)calloc(1, sizeof *why);
    const int open_rc =
        dsd_audio_path_is_rrc(opts->audio_in_dev)
            ? dsd_audio_open_raw_file_input_ex(opts->audio_in_dev, DSD_AUDIO_RRC_SAMPLE_RATE_HZ, file, info, why)
            : dsd_audio_open_mono_file_input_ex(opts->audio_in_dev, opts->wav_sample_rate, file, info, NULL, NULL, why);
    if (open_rc != 0 && why != NULL && why->reason[0] != '\0') {
        dsd_audio_log_file_refusal(why, "Config: ", "Config: ");
    } else if (open_rc != 0) {
        LOG_ERROR("Config: failed to open file input %s: %s\n", opts->audio_in_dev,
                  why != NULL ? why->error : "out of memory");
    }
    free(why);
    return open_rc != 0 ? -1 : 0;
}

/* A running file input of any kind: a PCM file, or a symbol capture an earlier load or a switch opened. */
static int
apply_cfg_file_hot_restart(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const char* old_audio_in_dev,
                           int old_audio_in_type, int old_wav_sample_rate, int old_effective_input_rate) {
    if (!cfg->has_input || cfg->input_source != DSDCFG_INPUT_FILE || !cfg_input_type_is_file(old_audio_in_type)
        || strncmp(old_audio_in_dev, opts->audio_in_dev, sizeof opts->audio_in_dev) == 0) {
        return CFG_REOPEN_NOTHING;
    }

    SNDFILE* new_audio_in_file = NULL;
    SF_INFO* new_audio_in_file_info = NULL;
    int configured_effective_input_rate = dsd_opts_effective_input_rate(opts);

    /* A pipe or device would block the decoder thread in its open until a writer turns up: startup (-i) only, as for
       a menu switch (issue #634). */
    /* A name starting with '-' is stdin or no input, never a file opened here (issue #1037); the apply refuses it
       before anything changes (cfg_live_file_path_refusal()), so this only guards that. */
    if (opts->audio_in_dev[0] == '-') {
        rollback_cfg_file_hot_restart(opts, state, old_audio_in_dev, old_audio_in_type, old_wav_sample_rate,
                                      old_effective_input_rate, configured_effective_input_rate);
        return DSD_AUDIO_INPUT_KEPT;
    }
    dsd_stat_t st;
    if (dsd_stat_path(opts->audio_in_dev, &st) != 0 || !dsd_stat_is_regular(&st)) {
        LOG_ERROR("Config: file input %s is not a regular file (a pipe or device can be given at startup with -i)\n",
                  opts->audio_in_dev);
        rollback_cfg_file_hot_restart(opts, state, old_audio_in_dev, old_audio_in_type, old_wav_sample_rate,
                                      old_effective_input_rate, configured_effective_input_rate);
        return DSD_AUDIO_INPUT_KEPT;
    }
    /* The input kind the path names, as `-i` and the input switch read it: a symbol capture (.bin, .raw, .sym) is
       read as symbols, never probed as audio; an M17 .rrc file is headerless audio at 48 kHz whatever its first bytes
       (its rate set by apply_cfg_file_runtime_rate()). */
    if (dsd_audio_path_input_kind(opts->audio_in_dev) != DSD_AUDIO_INPUT_PCM_FILE) {
        return apply_cfg_symbol_file_reopen(opts, state, old_audio_in_dev, old_audio_in_type, old_wav_sample_rate,
                                            old_effective_input_rate, configured_effective_input_rate);
    }
    if (cfg_open_pcm_file_input(opts, &new_audio_in_file, &new_audio_in_file_info) != 0) {
        rollback_cfg_file_hot_restart(opts, state, old_audio_in_dev, old_audio_in_type, old_wav_sample_rate,
                                      old_effective_input_rate, configured_effective_input_rate);
        return DSD_AUDIO_INPUT_KEPT;
    }

    if (opts->audio_in_file) {
        sf_close(opts->audio_in_file);
    }
    free(opts->audio_in_file_info);
    /* A running symbol capture closes once the new file is open, and its real-time replay pacing ends with it, as a
       switch away from it ends it. */
    if (old_audio_in_type != AUDIO_IN_WAV) {
        if (opts->symbolfile) {
            fclose(opts->symbolfile);
            opts->symbolfile = NULL;
        }
        state->use_throttle = 0;
        state->symbol_replay_next_deadline_ns = 0;
    }

    opts->audio_in_file = new_audio_in_file;
    opts->audio_in_file_info = new_audio_in_file_info;
    opts->audio_in_type = AUDIO_IN_WAV;
    dsd_opts_reset_pcm_input_state(opts);
    return DSD_AUDIO_INPUT_SWITCHED;
}

static int
apply_cfg_pulse_in_hot_restart(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                               const char* old_audio_in_dev, int old_audio_in_type) {
    if (!cfg->has_input || cfg->input_source != DSDCFG_INPUT_PULSE || old_audio_in_type != AUDIO_IN_PULSE
        || opts->audio_in_type != AUDIO_IN_PULSE) {
        return CFG_REOPEN_NOTHING;
    }
    if (strncmp(old_audio_in_dev, opts->audio_in_dev, sizeof opts->audio_in_dev) == 0
        && strncmp(old_audio_in_dev, "pulse", 5) == 0) {
        return CFG_REOPEN_NOTHING;
    }

    /* The device the spec names (everything after `pulse:`, as parse_audio_input_string() reads it), or the default. A
       name too long for the input is refused (svc_set_pulse_input() keeps the running input), never cut. */
    const char* device = "";
    if (strncmp(opts->audio_in_dev, "pulse", 5) == 0 && opts->audio_in_dev[5] == ':') {
        device = opts->audio_in_dev + 6;
    }
    char device_copy[sizeof opts->audio_in_dev];
    DSD_SNPRINTF(device_copy, sizeof device_copy, "%s", device);
    const int rc = svc_set_pulse_input(opts, state, device_copy);
    if (rc != DSD_AUDIO_INPUT_SWITCHED) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", old_audio_in_dev);
        LOG_ERROR("Config: failed to open PulseAudio input\n");
    }
    return rc;
}

/* The Pulse output a config names: the running output moves to it (dsd_audio_switch_output_device(), issue #1020).
   When it plays there already, only a stream the staged mode writes that is not open opens, beside the ones that play
   (an idempotent apply reopens nothing). A device or stream that does not open leaves the output as it was, the spec
   put back: -1, said on the status line, so the apply fails (the config's output is not in force). */
static int
apply_cfg_pulse_out_hot_restart(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                                const char* old_audio_out_dev, int old_audio_out_type) {
    if (!cfg->has_output || cfg->output_backend != DSDCFG_OUTPUT_PULSE || old_audio_out_type != 0
        || opts->audio_out_type != 0) {
        return 0;
    }
    /* The loader's copy of the name, held to the output's limit when the file was read; "" is the default device. */
    const char* device = cfg->pulse_output;
    const int same_device = strcmp(opts->pa_output_idx, device) == 0;
    if ((same_device ? dsd_audio_open_missing_output(opts, state) : dsd_audio_switch_output_device(opts, device))
        != 0) {
        DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", old_audio_out_dev);
        LOG_ERROR("Config: the PulseAudio output did not open; the output is unchanged\n");
        ui_set_toast(state, 5, "Config applied, audio output unchanged: the Pulse output did not open (see log)");
        return -1;
    }
    return 0;
}

/* An Airspy [input] over the session's Airspy, which it reopens only for what the running stream does not take
   (cfg_airspy_change_reopens() and what it reads at its open). Pure option logic, so the config check
   (cfg_radio_reopen()) reads it in every build. */
static int
cfg_is_running_airspy(const dsdneoUserConfig* cfg, const char* old_device, int old_type) {
    return cfg && cfg->has_input && cfg->input_source == DSDCFG_INPUT_AIRSPY && old_type == AUDIO_IN_RTL
           && dsd_opts_audio_in_dev_is_airspy_spec(old_device);
}

/* Whether a scan that has the tuner keeps it once @p cfg is applied: a trunk scan always, which no config stops, and a
   -Y scan unless the config's [trunking] turns it off. A paused scan has none. */
static int
cfg_scan_keeps_tuner(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    if (dsd_trunk_scan_owns_tuner(opts, state)) {
        return 1;
    }
    return dsd_channel_scan_owns_tuner(opts, state) && (!cfg->has_trunking || dsd_user_config_scanner_after(cfg, opts));
}

/* Whether @p cfg names a receiver DSD-neo tunes over a radio input, a replay or raw stream included. Pure option logic,
   in every build. */
static int
cfg_tunes_over_a_radio(const dsd_opts* opts, const dsdneoUserConfig* cfg) {
    if (opts->audio_in_type != AUDIO_IN_RTL || !cfg->has_input) {
        return 0;
    }
    return cfg->input_source == DSDCFG_INPUT_RTL || cfg->input_source == DSDCFG_INPUT_RTLTCP
           || cfg->input_source == DSDCFG_INPUT_SOAPY || cfg->input_source == DSDCFG_INPUT_AIRSPY;
}

/* Whether @p cfg's [input] keeps the radio input that runs (an Airspy's over an Airspy apart, cfg_radio_reopen()): it
   builds no spec, or the one the input was opened with. A live edit does not rewrite that text, so such a config does not
   undo one (apply_cfg_rtl_same_channel_restart() takes the gain it names). A stopped RTL-SDR or rtl_tcp receiver it names
   while a scan keeps the tuner opens, on the scan's row (issue #1174). */
static int
cfg_keeps_running_input(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    char spec[sizeof opts->audio_in_dev];
    if (dsd_user_config_radio_input_spec(cfg, opts, spec, sizeof spec) != 0) {
        return 1;
    }
    if ((cfg->input_source == DSDCFG_INPUT_RTL || cfg->input_source == DSDCFG_INPUT_RTLTCP) && state && !state->rtl_ctx
        && cfg_scan_keeps_tuner(opts, state, cfg)) {
        return 0;
    }
    return strncmp(spec, opts->audio_in_dev, sizeof opts->audio_in_dev) == 0;
}

/* The frequency @p cfg asks for, 0 for none: not one a scan keeps the tuner from, one that cannot be read, nor one
   beside an [input] that keeps the running input, which an Airspy's over an Airspy alone moves. */
static uint32_t
cfg_asked_frequency(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    if (!cfg_tunes_over_a_radio(opts, cfg) || cfg->rtl_freq[0] == '\0' || cfg_scan_keeps_tuner(opts, state, cfg)
        || (!cfg_is_running_airspy(cfg, opts->audio_in_dev, opts->audio_in_type)
            && cfg_keeps_running_input(opts, state, cfg))) {
        return 0U;
    }
    return dsd_parse_freq_hz(cfg->rtl_freq);
}

/* Whether a config changes what a running Airspy can refuse (issue #1174): its frequency, against the one the receiver
   is on, its gain or its bias tee. The device reopens for those, as an RTL-SDR does, so that a start that fails puts
   back all the config set on the receive side (ui_cfg_settle_reopen()). With a rigctl peer the frequency is the peer's
   (apply_cfg_rigctl_tune()). The squelch and the monitor volume, which nothing refuses, apply on the running stream. */
static int
cfg_airspy_change_reopens(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    if (!dsd_airspy_controls_equal(&opts->airspy, &cfg->airspy)) {
        return 1;
    }
#ifdef USE_RADIO
    const uint32_t hz = cfg_asked_frequency(opts, state, cfg);
    return opts->use_rigctl != 1 && hz != 0U && hz != svc_rtl_receiver_frequency(opts, state);
#else
    (void)state;
    return 0;
#endif
}

#ifdef USE_RADIO
/* What apply_cfg_radio_input_tuned() returns when the rigctl peer did not take the config's frequency: nothing of the
   config's receive side is in force then, whether an input ran or not. */
enum { CFG_RADIO_PEER_REFUSED = -2 };

/* A config beside a rigctl peer asks for another frequency than the peer confirmed (cfg_radio_decision::peer_hz): the
   peer is tuned to it before anything reopens, whichever radio the config names, and answers before this returns. One it
   does not confirm leaves the config unapplied: what the config set on the receive side goes back (@p before), with
   nothing restarted. An input that runs goes on, on the squelch the session has beneath the analog default when the
   config ended that. Returns 0, or CFG_RADIO_PEER_REFUSED. Caller holds the P25 SM tick guard. */
static int
apply_cfg_rigctl_tune(dsd_opts* opts, dsd_state* state, const ui_cfg_rollback* before) {
    if (before->radio.peer_hz == 0U) {
        return 0;
    }
    const uint32_t staged_hz = opts->rtlsdr_center_freq;
    opts->rtlsdr_center_freq = before->input.rtlsdr_center_freq;
    if (svc_rtl_tune_only(opts, state, before->radio.peer_hz) == 0) {
        opts->rtlsdr_center_freq = staged_hz;
        return 0;
    }
    const int config_ended = ui_cfg_ended_default(opts, &before->input);
    ui_restore_receive_settings(opts, state, &before->receive);
    ui_cfg_restore_mode_extras(opts, state, &before->mode);
    ui_restore_radio_input(opts, &before->input);
    if (config_ended) {
        dsd_squelch_analog_default_end(opts);
        svc_rtl_push_channel_squelch(opts, state);
    }
    ui_set_toast(state, 5, "Config not applied: the rigctl peer did not confirm the frequency");
    return CFG_RADIO_PEER_REFUSED;
}

/* The reopen after apply_cfg_rigctl_tune() failed, and the rollback put the input that ran back: the peer goes back to
   the frequency it had confirmed, or to the one the options name when that is not known. One that refuses is where the
   options then say, and the status line; one whose reply is lost is on either, which the status line says instead, and
   the options keep the old frequency: unconfirmed, the peer is asked again by the next config that names one. Beside a
   replay or raw stream put back the peer is not tuned (io_control_set_freq_tagged()): it stays, which the status line
   says. The message takes the place of the rollback's, so it says again that the I/Q capture stopped. When no input runs
   either, the status line keeps to that. Caller holds the P25 SM tick guard. */
static void
apply_cfg_rigctl_tune_back(dsd_opts* opts, dsd_state* state, const ui_cfg_rollback* before) {
    const uint32_t back_hz = before->radio.peer_ran_hz ? before->radio.peer_ran_hz : opts->rtlsdr_center_freq;
    if (before->radio.peer_hz == 0U || svc_rtl_tune_only(opts, state, back_hz) == 0) {
        return;
    }
    LOG_ERROR("Config: not applied, and the rigctl peer did not confirm going back to %u Hz.\n", back_hz);
    const uint32_t on_hz = dsd_engine_rigctl_peer_before_tune(opts);
    if (on_hz != 0U && !dsd_opts_input_has_fixed_tuning(opts)) {
        opts->rtlsdr_center_freq = on_hz;
    }
    if (!state->rtl_ctx) {
        return;
    }
    const int capture_stopped = before->input.iq_capture_requested && !opts->iq_capture_requested;
    if (on_hz != 0U) {
        char mhz[32];
        char where[64];
        DSD_SNPRINTF(where, sizeof where, "the rigctl peer stays on %s MHz", ui_toast_mhz(on_hz, mhz, sizeof mhz));
        ui_set_rollback_toast(state, "Config not applied (see log); ", where, capture_stopped);
    } else {
        ui_set_rollback_toast(state, "Config not applied (see log); ", "the rigctl peer's frequency is not known",
                              capture_stopped);
    }
}

/* An Airspy [input] over the session's Airspy (cfg_is_running_airspy()). Decided before the staging
   (cfg_radio_decision::reopens): the device reopens, where a start that fails puts back everything the config applied to
   the receive side (ui_cfg_settle_reopen()), or the stream runs on and takes the squelch the config left; the volume is
   read as each block plays. Returns as apply_cfg_radio_input_tuned(). */
static int
apply_cfg_airspy_input(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const ui_cfg_rollback* before) {
    const ui_radio_input* in = &before->input;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", in->audio_in_dev);
    if (!before->radio.reopens) {
        opts->airspy = cfg->airspy; /* what it changed is in no control the device runs (dsd_airspy_controls_equal()) */
        apply_cfg_push_squelch(opts, state);
        return 0;
    }
    opts->airspy = in->airspy;
    return ui_cfg_settle_reopen(opts, state, svc_airspy_reopen_locked(opts, state, &cfg->airspy), before);
}

/*
 * The RTL-family input a config's [input] reopens, @p before being the input the apply found. An Airspy source over the
 * session's Airspy has its own rule (apply_cfg_airspy_input()). An Airspy with no stream running opens there the same
 * way, where a start that fails has nothing to put back and says why. Any other RTL-family source reopens the input for
 * another one (apply_cfg_rtl_hot_restart(), with or without a stream running). A rigctl peer takes the config's frequency
 * first (apply_cfg_rigctl_tune()).
 * The configured PPM never outlives a rollback: an RTL-SDR or rtl_tcp reopen opens with the request made before it
 * (the spec carries the PPM, the options it opens with do not), which the rollback puts back with the input. An Airspy
 * takes none. Returns nonzero when a start failed or its stream refused the scan row on air (ui_cfg_settle_reopen(): -1
 * with the input put back, or none to put back; 1 with the input it opened kept, none having run before), or
 * CFG_RADIO_PEER_REFUSED, which fails the apply.
 */
static int
apply_cfg_radio_input_tuned(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                            const ui_cfg_rollback* before) {
    const ui_radio_input* in = &before->input;
    int rc = apply_cfg_rigctl_tune(opts, state, before);
    if (rc != 0) {
        return rc;
    }
    if (cfg_is_running_airspy(cfg, in->audio_in_dev, in->audio_in_type)) {
        rc = apply_cfg_airspy_input(opts, state, cfg, before);
    } else {
        apply_cfg_live_rtl_ppm_request(opts, cfg, in->audio_in_type);
        rc = apply_cfg_rtl_hot_restart(opts, state, cfg, before);
    }
    if (rc < 0 && in->running) {
        apply_cfg_rigctl_tune_back(opts, state, before);
    }
    return rc;
}

/* Whether the config apply that read @p carrier_seq, @p source_key and @p starts before it ran has left the carrier
   already: a source the config changed did, where the stream started (dsd_engine_note_stream_source()), moving
   state->carrier_seq. A reopen of the same source moves it too, with a stream gap that stays on the carrier (issue #743
   B19). */
static int
apply_cfg_left_carrier(const dsd_state* state, uint32_t carrier_seq, uint64_t source_key, unsigned int starts) {
    if (state->carrier_seq == carrier_seq) {
        return 0;
    }
    return state->carrier_source_key != source_key || svc_rtl_start_count() == starts;
}

/* Whether the config left the channel. A rigctl peer it asked (issue #1174) is judged by what the peer confirmed, as
   dsd_engine_note_rigctl_retune() judges it, not by the options, which need not name it: one that confirmed another
   frequency than before moved, and so did one whose reply was lost. From an unknown position any request it did not
   refuse counts, lost or confirmed (RigctlFrequencyMoves()). One the rollback brought back, or that refused, did not
   move. Any other input is judged by the options, a replay or raw stream put back included, which does not hear the
   peer. */
static int
apply_cfg_changed_channel(const dsd_opts* opts, const ui_cfg_rollback* before) {
    if (before->radio.peer_hz == 0U || dsd_opts_input_has_fixed_tuning(opts)) {
        return dsd_opts_tuned_freq_hz(opts) != before->input.tuned_freq_hz;
    }
    return dsd_engine_rigctl_peer_before_tune(opts) != before->radio.peer_ran_hz
           || (before->radio.peer_ran_hz == 0U && RigctlFrequencyMoves() != before->radio.peer_moves);
}

/* apply_cfg_radio_input_tuned(), then a radio input left on another frequency leaves its carrier (issue #575), unless
   the apply left it already (apply_cfg_left_carrier()). What is left is a reopen of the same source on the config's
   frequency, a rigctl peer that moved (apply_cfg_changed_channel()), or options that now name where another program moved the
   receiver, read as every frontend reads it (dsd_opts_tuned_freq_hz()): the input stays a radio input, so no input
   boundary or no-carrier pass ends the reception before the next carrier syncs. A start that failed put the old input
   back, and the same source reopened for a new gain stays on its carrier. A carrier left moves the tuning generation:
   no operator's tune marks the calls heard after it (issue #903). */
static int
apply_cfg_radio_input(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const ui_cfg_rollback* before) {
    const uint32_t carrier_seq = state->carrier_seq;
    const uint64_t source_key = state->carrier_source_key;
    const unsigned int starts = svc_rtl_start_count();
    const int rc = apply_cfg_radio_input_tuned(opts, state, cfg, before);
    int left = apply_cfg_left_carrier(state, carrier_seq, source_key, starts);
    if (!left && before->input.audio_in_type == AUDIO_IN_RTL && opts->audio_in_type == AUDIO_IN_RTL
        && apply_cfg_changed_channel(opts, before)) {
        svc_operator_carrier_boundary(opts, state, 1); // a config apply holds the guard
        left = 1;
    }
    if (left) {
        /* No operator's tune marks what is heard from here on (operator_tuned): the run's tuning moved (issue #903). */
        ui_note_tuning_change(state);
    }
    return rc;
}
#endif

#ifdef USE_RADIO
/* Put back what a config apply's replay re-plan found (@p ctx, the apply's ui_cfg_rollback): the receive settings and
   the rest of [mode], as a failed reopen puts them back (ui_cfg_settle_reopen()), and the requested DSP bandwidth. */
static void
apply_cfg_replay_restore(dsd_opts* opts, dsd_state* state, const void* ctx) {
    const ui_cfg_rollback* before = (const ui_cfg_rollback*)ctx;
    ui_restore_receive_settings(opts, state, &before->receive);
    ui_cfg_restore_mode_extras(opts, state, &before->mode);
    dsd_opts_set_rtl_dsp_bw(opts, before->input.rtl_dsp_bw_khz, before->input.rtl_dsp_bw_source);
    /* And the IF settings the input or the replay ran (issue #947) and its auto-PPM (issue #1072): the restore restarts it
       with those. */
    opts->real_if = before->input.real_if;
    opts->rtl_auto_ppm = before->input.rtl_auto_ppm;
    /* And what else of [input] the staging wrote, as ui_restore_radio_input() puts it back. */
    opts->rtl_volume_multiplier = before->input.rtl_volume_multiplier;
    opts->input_warn_db = before->input.input_warn_db;
    opts->staged_file_sample_rate = before->input.staged_file_sample_rate;
}

/* A config applied during an I/Q replay it leaves running (issue #701): its RTL-family [input]'s rtl_bw_khz is a
   bandwidth request the replay's rate follows, and its [mode] can need another rate (TETRA's), so the replay re-plans
   (svc_rtl_replay_replan_locked()) and reopens where it stopped. A raw I/Q stream it leaves running re-plans through a
   restart that reconnects (svc_fixed_stream_replan_locked(), issue #743). A plan no chain reaches, or a start that
   failed, puts the receive settings, [mode] and the bandwidth back with the replay running as before, and fails the
   apply with the reason, the rest of the config staying applied as a failed reopen leaves it; a start that left no
   stream at all takes the failed reopen's path (ui_cfg_settle_reopen()). Returns 0, or -1 when the apply fails. Caller
   holds the P25 SM tick guard. */
static int
apply_cfg_replay_replan(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const ui_cfg_rollback* before) {
    if (!dsd_opts_input_rate_is_fixed(opts) || !state->rtl_ctx
        || strncmp(before->input.audio_in_dev, opts->audio_in_dev, sizeof opts->audio_in_dev) != 0) {
        return 0;
    }
    if (cfg_uses_rtl_runtime(cfg) && cfg->rtl_bw_khz) {
        dsd_opts_set_rtl_dsp_bw(opts, dsd_analog_rtl_dsp_bw_or_default(cfg->rtl_bw_khz),
                                DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    }
    char why[192];
    /* A fixed live stream the config leaves running (a raw I/Q stream) re-plans through a restart that reconnects
       (issue #743). */
    const int replan = dsd_opts_input_is_fixed_stream(opts)
                           ? svc_fixed_stream_replan_locked(opts, state, "the config", apply_cfg_replay_restore, before,
                                                            NULL, why, sizeof why)
                           : svc_rtl_replay_replan_locked(opts, state, "the config", apply_cfg_replay_restore, before,
                                                          NULL, NULL, why, sizeof why);
    if (replan == SVC_REPLAY_REPLAN_REFUSED) {
        ui_set_rollback_toast(state, "Config not applied: ", why, 0);
        return -1;
    }
    if (replan == SVC_REPLAY_REPLAN_FAILED) {
        return ui_cfg_settle_reopen(opts, state, -1, before);
    }
    return 0;
}

/* An I/Q replay a config leaves running keeps converting with the IF settings it opened with (its --if-* options):
   nothing the config stages reaches the running options a later re-plan would open with (issue #947). A config naming
   IF keys is refused while a replay runs; the IF input its session saves changes only in the config the next start
   reads. */
static void
apply_cfg_keep_replay_if(dsd_opts* opts, const ui_cfg_rollback* rollback) {
    if (dsd_opts_input_is_iq_replay(opts)) {
        opts->real_if = rollback->input.real_if;
    }
}
#endif

/* A reopen that replaced the stream the decoder read (issue #634): the engine ends the reception before it decodes the
   new one. A reopen that restarted the running UDP input, or lost it, puts back the options the config wrote, so the
   received-tone check that compares them (cfg_forget_rx_tone_on_boundary()) would see no change: the boundary is
   taken here. A reopen that failed applied none of the config's input, so the file rate it staged for later file opens
   goes back to @p old_staged_file_sample_rate as well. Returns what became of the input when the reopen did not open
   the one the config names (the config's input is not applied): CFG_INPUT_OLD_RUNS, or CFG_INPUT_NONE_RUNS for a UDP
   input that did not bind again; else CFG_INPUT_OPENED. */
static int
apply_cfg_note_reopen(dsd_opts* opts, dsd_state* state, int rc, int old_staged_file_sample_rate) {
    if (rc == CFG_REOPEN_NOTHING) {
        return CFG_INPUT_OPENED;
    }
    if (rc != DSD_AUDIO_INPUT_SWITCHED) {
        opts->staged_file_sample_rate = old_staged_file_sample_rate;
    }
    if (rc == DSD_AUDIO_INPUT_KEPT) {
        return CFG_INPUT_OLD_RUNS;
    }
    if (rc == DSD_AUDIO_INPUT_RESTARTED) {
        dsd_engine_note_input_restored(state); // the UDP input back on its own endpoint (issue #903)
    } else {
        dsd_engine_note_input_replaced(state);
    }
    if (rc == DSD_AUDIO_INPUT_RESTARTED || rc == DSD_AUDIO_INPUT_LOST) {
        ui_input_left(opts, state);
    }
    if (rc == DSD_AUDIO_INPUT_LOST) {
        return CFG_INPUT_NONE_RUNS;
    }
    return rc == DSD_AUDIO_INPUT_SWITCHED ? CFG_INPUT_OPENED : CFG_INPUT_OLD_RUNS;
}

/* The input options a config apply found, before it wrote its own. */
typedef struct {
    const char* audio_in_dev;
    int audio_in_type;
    int wav_sample_rate;
    int effective_input_rate;
    int staged_file_sample_rate;
} cfg_input_before;

/* Returns CFG_INPUT_OPENED, or the flags of what became of the input when the PCM input the config names did not open
   (a TCP, UDP, file or Pulse reopen that failed: the input that ran before stays, or is lost). *@p output_rc is -1 when
   the Pulse output it names did not open (apply_cfg_pulse_out_hot_restart()), else 0. */
static int
apply_cfg_runtime_hot_switches(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                               const cfg_input_before* in, const char* old_audio_out_dev, int old_audio_out_type,
                               int* output_rc) {
    /* Tighten runtime behavior when applying configs mid-run by restarting
     * active backends whose configuration changed, while avoiding cross-backend
     * hot-switches. The running RTL-family input is reopened before these, by apply_cfg_radio_input(). */
    const int staged = in->staged_file_sample_rate;
    int failed = apply_cfg_note_reopen(
        opts, state, apply_cfg_tcp_hot_restart(opts, state, cfg, in->audio_in_dev, in->audio_in_type), staged);
    failed |= apply_cfg_note_reopen(
        opts, state, apply_cfg_udp_hot_restart(opts, state, cfg, in->audio_in_dev, in->audio_in_type), staged);
    failed |= apply_cfg_note_reopen(opts, state,
                                    apply_cfg_file_hot_restart(opts, state, cfg, in->audio_in_dev, in->audio_in_type,
                                                               in->wav_sample_rate, in->effective_input_rate),
                                    staged);
    failed |= apply_cfg_note_reopen(
        opts, state, apply_cfg_pulse_in_hot_restart(opts, state, cfg, in->audio_in_dev, in->audio_in_type), staged);
    *output_rc = apply_cfg_pulse_out_hot_restart(opts, state, cfg, old_audio_out_dev, old_audio_out_type);
    return failed;
}

/* A loaded file's apply (@p payload: the bytes of a dsd_app_config_load_payload, at any alignment) that carries no load
   ticket: it takes one, which holds the exit autosave from here, queued or not (issue #1024), and is submitted from an
   aligned copy that carries it. */
static int
app_command_submit_load_with_ticket(const void* payload) {
    dsd_app_config_load_payload* ticketed = (dsd_app_config_load_payload*)malloc(sizeof *ticketed);
    const uint64_t ticket = dsd_config_load_guard_begin();
    if (!ticketed) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    DSD_MEMCPY(ticketed, payload, sizeof *ticketed);
    ticketed->autosave.load_ticket = ticket;
    const int rc = dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, ticketed, sizeof *ticketed);
    DSD_SECURE_ZERO(ticketed, sizeof *ticketed);
    free(ticketed);
    return rc;
}

static int command_admit(int cmd_id, const void* payload, size_t payload_sz, dsd_managed_command* files);

int
dsd_app_command_submit(int cmd_id, const void* payload, size_t payload_sz) {
    /* A loaded file's apply without a load ticket takes one first (dsd_app_command_load_config()), whichever entry point
       submits it: it holds the exit autosave until it is adopted (issue #1024). */
    if (cmd_id == DSD_APP_CMD_CONFIG_APPLY && payload && payload_sz == sizeof(dsd_app_config_load_payload)) {
        uint64_t ticket = 0U;
        DSD_MEMCPY(&ticket,
                   (const unsigned char*)payload + offsetof(dsd_app_config_load_payload, autosave)
                       + offsetof(dsd_app_config_metadata_payload, load_ticket),
                   sizeof ticket);
        if (ticket == 0U) {
            return app_command_submit_load_with_ticket(payload);
        }
    }
    /* The one door for every producer: a managed file the command loads is protected before it is queued, and before the
       queue's lock is taken, since that can wait for another program (<dsd-neo/core/managed_share.h>). */
    dsd_managed_command* files = NULL;
    if (dsd_app_command_files_reserve(cmd_id, payload, payload_sz, &files) != 0) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    const int rc = command_admit(cmd_id, payload, payload_sz, files);
    if (rc != DSD_APP_COMMAND_SUBMIT_QUEUED) {
        dsd_managed_unreserve(files);
    }
    dsd_managed_tidy(); /* a rejected command's files, or an evicted one's */
    return rc;
}

/* Whether the open queue does not take a command. A list toggle never evicts: its caller learns at once that nothing is
   pending (issue #697), rather than another request losing its place to it. Nor does the deletion of an import, of
   which there is one at a time, whole. */
static int
command_refused_unlocked(int cmd_id, const void* payload, size_t payload_sz) {
    if (cmd_id != DSD_APP_CMD_IMPORT_DELETE) {
        return cmd_id == DSD_APP_CMD_SCAN_LIST_SET && q_is_full_unlocked();
    }
    return q_is_full_unlocked() || g_import_delete_waits || !payload
           || payload_sz != sizeof(dsd_app_import_delete_payload);
}

/* Queue the command with its files (NULL: none), unless the session is closed. They are the queue's only when it answers
   DSD_APP_COMMAND_SUBMIT_QUEUED. */
static int
command_admit(int cmd_id, const void* payload, size_t payload_sz, dsd_managed_command* files) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    /* Its files are protected for the session it was submitted to, not for one that began meanwhile. */
    if (!g_session_open || !dsd_managed_command_holds(files)) {
        dsd_mutex_unlock(&g_mu);
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    /* The decoder thread may sit in a read that never returns, so the queue is not drained to apply a quit. Raised
     * here, after admission, a late submission to a closed session has no effect, and an eviction below cannot take
     * the quit back. The command is still queued: its handler stores the same flag. */
    if (cmd_id == DSD_APP_CMD_QUIT && payload_sz == 0U) {
        dsd_exitflag_store(1);
    }
    if (ui_cmd_is_coalescible_setter(cmd_id)) {
        struct dsd_app_command* pending = ui_cmd_find_pending_tail_unlocked(cmd_id);
        if (ui_cmd_coalesces_with(pending, cmd_id, payload, payload_sz)) {
            ui_cmd_store_payload(pending, cmd_id, payload, payload_sz);
            dsd_mutex_unlock(&g_mu);
            return DSD_APP_COMMAND_SUBMIT_COALESCED;
        }
    }
    if (command_refused_unlocked(cmd_id, payload, payload_sz)) {
        dsd_mutex_unlock(&g_mu);
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    g_import_delete_waits |= cmd_id == DSD_APP_CMD_IMPORT_DELETE;
    if (q_is_full_unlocked()) {
        tg_export_publish_result_unlocked(&g_q[g_head], UI_CMD_APPLY_FAILED, NULL);
        dsd_app_publish_decryption_result(&g_q[g_head], DSD_APP_KEY_CANCELLED);
        dsd_app_scan_list_publish_result(&g_q[g_head], DSD_APP_SCAN_LIST_SET_DROPPED, NULL);
        dsd_app_dmr_channel_publish_result(&g_q[g_head], DSD_APP_DMR_CHANNEL_SET_DROPPED, NULL);
        import_delete_cancel_unlocked(&g_q[g_head]);
        dsd_app_recording_command_resolved(recording_command_id(&g_q[g_head]), DSD_APP_RECORDING_COMMAND_DROPPED);
        dsd_managed_unreserve(g_q[g_head].files);
        // Erase before advancing: the evicted slot is not the slot about to be
        // written, so clearing only the insertion slot leaves a discarded key alive.
        DSD_SECURE_ZERO(&g_q[g_head], sizeof(g_q[g_head]));
        // Drop the oldest command (advance head) and warn once per burst
        g_head = (g_head + 1) % DSD_APP_CMD_Q_CAP;
        atomic_fetch_add(&g_overflow, 1);
        if (atomic_exchange(&g_overflow_warn_gate, 1) == 0) {
            LOG_WARN("WARNING: app_command_queue: overflow; dropping oldest command(s).\n");
        }
    }
    struct dsd_app_command* c = &g_q[g_tail];
    ui_cmd_store_payload(c, cmd_id, payload, payload_sz);
    c->files = files;
    g_tail = (g_tail + 1) % DSD_APP_CMD_Q_CAP;
    dsd_app_recording_command_submitted(recording_command_id(c));
    dsd_mutex_unlock(&g_mu);
    return DSD_APP_COMMAND_SUBMIT_QUEUED;
}

static const int k_ui_cmd_action_ids[] = {
    DSD_APP_CMD_TOGGLE_MUTE,
    DSD_APP_CMD_TOGGLE_COMPACT,
    DSD_APP_CMD_HISTORY_CYCLE,
    DSD_APP_CMD_SLOT1_TOGGLE,
    DSD_APP_CMD_SLOT2_TOGGLE,
    DSD_APP_CMD_SLOT_PREF_CYCLE,
    DSD_APP_CMD_TRUNK_TOGGLE,
    DSD_APP_CMD_SCANNER_TOGGLE,
    DSD_APP_CMD_TUNER_RELEASE,
    DSD_APP_CMD_SCAN_HOLD_TOGGLE,
    DSD_APP_CMD_SCAN_AVOID,
    DSD_APP_CMD_SCAN_AVOID_CLEAR,
    DSD_APP_CMD_SCAN_RESUME,
    DSD_APP_CMD_PAYLOAD_TOGGLE,
    DSD_APP_CMD_P25_GA_TOGGLE,
    DSD_APP_CMD_LPF_TOGGLE,
    DSD_APP_CMD_HPF_TOGGLE,
    DSD_APP_CMD_PBF_TOGGLE,
    DSD_APP_CMD_HPF_D_TOGGLE,
    DSD_APP_CMD_AGGR_SYNC_TOGGLE,
    DSD_APP_CMD_CALL_ALERT_TOGGLE,
    DSD_APP_CMD_CONST_TOGGLE,
    DSD_APP_CMD_CONST_NORM_TOGGLE,
    DSD_APP_CMD_EYE_TOGGLE,
    DSD_APP_CMD_EYE_UNICODE_TOGGLE,
    DSD_APP_CMD_MOUSE_WHEEL_TOGGLE,
    DSD_APP_CMD_EYE_COLOR_TOGGLE,
    DSD_APP_CMD_FSK_HIST_TOGGLE,
    DSD_APP_CMD_SPECTRUM_TOGGLE,
    DSD_APP_CMD_INPUT_VOL_CYCLE,
    DSD_APP_CMD_EH_NEXT,
    DSD_APP_CMD_EH_PREV,
    DSD_APP_CMD_EH_TOGGLE_SLOT,
    DSD_APP_CMD_INVERT_TOGGLE,
    DSD_APP_CMD_MOD_TOGGLE,
    DSD_APP_CMD_DMR_RESET,
    DSD_APP_CMD_INPUT_MONITOR_TOGGLE,
    DSD_APP_CMD_COSINE_FILTER_TOGGLE,
    DSD_APP_CMD_TCP_CONNECT_AUDIO,
    DSD_APP_CMD_RIGCTL_CONNECT,
    DSD_APP_CMD_RETURN_CC,
    DSD_APP_CMD_CHANNEL_CYCLE,
    DSD_APP_CMD_CHANNEL_CYCLE_PREV,
    DSD_APP_CMD_SYMCAP_SAVE,
    DSD_APP_CMD_SYMCAP_STOP,
    DSD_APP_CMD_REPLAY_LAST,
    DSD_APP_CMD_WAV_START,
    DSD_APP_CMD_WAV_STOP,
    DSD_APP_CMD_WAV_TOGGLE,
    DSD_APP_CMD_STOP_PLAYBACK,
    DSD_APP_CMD_TRUNK_WLIST_TOGGLE,
    DSD_APP_CMD_TRUNK_PRIV_TOGGLE,
    DSD_APP_CMD_TRUNK_DATA_TOGGLE,
    DSD_APP_CMD_TRUNK_ENC_TOGGLE,
    DSD_APP_CMD_ENC_LOCKOUT_CLEAR,
    /* The frontend "None" selection unloads an imported CSV through these; a bridge
       submits them with dsd_app_command_action(), which admits only this list. */
    DSD_APP_CMD_IMPORT_CHANNEL_MAP_CLEAR,
    DSD_APP_CMD_IMPORT_GROUP_LIST_CLEAR,
    DSD_APP_CMD_IMPORT_KEYS_CLEAR,
    DSD_APP_CMD_IMPORT_SRC_LIST_CLEAR,
    /* With no path, the group list reload re-reads the configured file; with one, it is a string command. */
    DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD,
    DSD_APP_CMD_QUIT,
    DSD_APP_CMD_FORCE_PRIV_TOGGLE,
    DSD_APP_CMD_FORCE_RC4_TOGGLE,
    DSD_APP_CMD_TRUNK_GROUP_TOGGLE,
    DSD_APP_CMD_SIM_NOCAR,
    DSD_APP_CMD_MOD_P2_TOGGLE,
    DSD_APP_CMD_M17_TX_TOGGLE,
    DSD_APP_CMD_PROVOICE_ESK_TOGGLE,
    DSD_APP_CMD_PROVOICE_MODE_TOGGLE,
    DSD_APP_CMD_UI_MSG_CLEAR,
    DSD_APP_CMD_EH_RESET,
    DSD_APP_CMD_EVENT_LOG_DISABLE,
    DSD_APP_CMD_LCW_RETUNE_TOGGLE,
    DSD_APP_CMD_P25_CC_CAND_TOGGLE,
    DSD_APP_CMD_REVERSE_MUTE_TOGGLE,
    DSD_APP_CMD_DMR_LE_TOGGLE,
    DSD_APP_CMD_ALL_MUTES_TOGGLE,
    DSD_APP_CMD_INV_X2_TOGGLE,
    DSD_APP_CMD_INV_DMR_TOGGLE,
    DSD_APP_CMD_INV_DPMR_TOGGLE,
    DSD_APP_CMD_INV_M17_TOGGLE,
    DSD_APP_CMD_INPUT_SET_PULSE,
    DSD_APP_CMD_AIRSPY_ENABLE_INPUT,
    DSD_APP_CMD_RTL_ENABLE_INPUT,
    DSD_APP_CMD_RTL_RESTART,
    DSD_APP_CMD_LRRP_SET_HOME,
    DSD_APP_CMD_LRRP_SET_DSDP,
    DSD_APP_CMD_LRRP_DISABLE,
    DSD_APP_CMD_UI_SHOW_DSP_PANEL_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_METRICS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_AFFIL_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_NEIGHBORS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_IDEN_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_CCC_TOGGLE,
    DSD_APP_CMD_UI_SHOW_CHANNELS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_CALLSIGN_TOGGLE,
    DSD_APP_CMD_UI_SHOW_UNIT_ACTIVITY_TOGGLE,
    DSD_APP_CMD_RUNTIME_CONFIG_APPLY,
};

static const int k_ui_cmd_i32_ids[] = {
    DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET,
    DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET,
    DSD_APP_CMD_ANALOG_RECORD_MAX_GAP_SET,
    DSD_APP_CMD_ANALOG_RECORD_PREROLL_SET,
    /* Also an action: no payload flips Relaxed CRC, an int32_t sets it (ui_cmd_payload_is_valid()). */
    DSD_APP_CMD_AGGR_SYNC_TOGGLE,
    DSD_APP_CMD_FORCE_KEY_SET,
    DSD_APP_CMD_GAIN_DELTA,
    DSD_APP_CMD_AGAIN_DELTA,
    DSD_APP_CMD_SPEC_SIZE_DELTA,
    DSD_APP_CMD_PPM_DELTA,
    DSD_APP_CMD_RTL_SET_DEV,
    DSD_APP_CMD_RTL_SET_GAIN,
    DSD_APP_CMD_RTL_SET_PPM,
    DSD_APP_CMD_RTL_SET_BW,
    DSD_APP_CMD_RTL_SET_VOL_MULT,
    DSD_APP_CMD_RTL_SET_BIAS_TEE,
    DSD_APP_CMD_RTLTCP_SET_AUTOTUNE,
    DSD_APP_CMD_RTL_SET_AUTO_PPM,
    DSD_APP_CMD_RIGCTL_SET_MOD_BW,
    DSD_APP_CMD_SLOT_PREF_SET,
    DSD_APP_CMD_SLOTS_ONOFF_SET,
    DSD_APP_CMD_SCAN_VOICE_ONLY_SET,
    DSD_APP_CMD_SCAN_SKIP_SILENT_SET,
    DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET,
    DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET,
    DSD_APP_CMD_NFM_BANDWIDTH_SET,
    DSD_APP_CMD_AM_BANDWIDTH_SET,
    DSD_APP_CMD_INPUT_VOL_SET,
    DSD_APP_CMD_MOD_SET,
    DSD_APP_CMD_DECODE_MODE_SET,
    DSD_APP_CMD_TRUNK_SET,
};

static int
ui_cmd_id_in_list(int cmd_id, const int* ids, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (ids[i] == cmd_id) {
            return 1;
        }
    }
    return 0;
}

static int
ui_cmd_is_action_id(int cmd_id) {
    return ui_cmd_id_in_list(cmd_id, k_ui_cmd_action_ids, sizeof k_ui_cmd_action_ids / sizeof k_ui_cmd_action_ids[0]);
}

int
dsd_app_command_action(int cmd_id) {
    return ui_cmd_is_action_id(cmd_id) ? dsd_app_command_submit(cmd_id, NULL, 0U) : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_i32(int cmd_id, int32_t value) {
    return ui_cmd_id_in_list(cmd_id, k_ui_cmd_i32_ids, sizeof k_ui_cmd_i32_ids / sizeof k_ui_cmd_i32_ids[0])
               ? dsd_app_command_submit(cmd_id, &value, sizeof value)
               : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_u8(int cmd_id, uint8_t value) {
    switch (cmd_id) {
        case DSD_APP_CMD_TG_HOLD_TOGGLE:
        case DSD_APP_CMD_CALL_ALERT_EVENTS_SET:
        case DSD_APP_CMD_SKIP_SLOT:
        case DSD_APP_CMD_LOCKOUT_SLOT: return dsd_app_command_submit(cmd_id, &value, sizeof value);
        default: return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
}

int
dsd_app_command_set_u32(int cmd_id, uint32_t value) {
    switch (cmd_id) {
        case DSD_APP_CMD_RTL_SET_FREQ:
        case DSD_APP_CMD_MANUAL_TUNE:
        case DSD_APP_CMD_TG_HOLD_SET:
        case DSD_APP_CMD_KEY_BASIC_SET:
        case DSD_APP_CMD_KEY_SCRAMBLER_SET: return dsd_app_command_submit(cmd_id, &value, sizeof value);
        default: return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
}

int
dsd_app_command_set_u64(int cmd_id, uint64_t value) {
    if (cmd_id != DSD_APP_CMD_KEY_RC4DES_SET) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return dsd_app_command_submit(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_double(int cmd_id, double value) {
    switch (cmd_id) {
        case DSD_APP_CMD_GAIN_SET:
        case DSD_APP_CMD_AGAIN_SET:
        case DSD_APP_CMD_INPUT_WARN_DB_SET:
        case DSD_APP_CMD_RTL_SET_SQL_DB:
        case DSD_APP_CMD_HANGTIME_SET: return dsd_app_command_submit(cmd_id, &value, sizeof value);
        default: return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
}

int
dsd_app_command_set_float(int cmd_id, float value) {
    if (cmd_id != DSD_APP_CMD_CONST_GATE_DELTA) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return dsd_app_command_submit(cmd_id, &value, sizeof value);
}

int
dsd_app_command_set_string(int cmd_id, const char* value) {
    if (!value) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return ui_cmd_id_in_list(cmd_id, k_ui_cmd_string_ids, sizeof k_ui_cmd_string_ids / sizeof k_ui_cmd_string_ids[0])
               ? dsd_app_command_submit(cmd_id, value, strlen(value) + 1U)
               : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_endpoint(int cmd_id, const char* host, int32_t port) {
    if (!host) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    switch (cmd_id) {
        case DSD_APP_CMD_UDP_OUT_CFG:
        case DSD_APP_CMD_TCP_CONNECT_AUDIO_CFG:
        case DSD_APP_CMD_RIGCTL_CONNECT_CFG: {
            dsd_app_endpoint_payload payload = {0};
            DSD_SNPRINTF(payload.host, sizeof payload.host, "%s", host);
            payload.port = port;
            return dsd_app_command_submit(cmd_id, &payload, sizeof payload);
        }
        case DSD_APP_CMD_UDP_INPUT_CFG: {
            dsd_app_udp_input_payload payload = {0};
            DSD_SNPRINTF(payload.bind, sizeof payload.bind, "%s", host);
            payload.port = port;
            return dsd_app_command_submit(cmd_id, &payload, sizeof payload);
        }
        default: return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
}

int
dsd_app_command_set_p25_p2_params(const dsd_app_p25_p2_params_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_P25_P2_PARAMS_SET, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_tg_listen(const dsd_app_tg_listen_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_TG_LISTEN_SET, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_tg_listen_all(const dsd_app_tg_listen_all_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_TG_LISTEN_SET_ALL, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_hytera_key(const dsd_app_hytera_key_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_KEY_HYTERA_SET, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_aes_key(const dsd_app_aes_key_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_KEY_AES_SET, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_dsp_op(const dsd_app_dsp_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_DSP_OP, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_apply_config(const dsdneoUserConfig* config) {
    return config ? dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, config, sizeof *config)
                  : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_load_config(const dsd_app_config_load_payload* payload) {
    /* dsd_app_command_submit() takes a ticket for a loaded file's payload that has none (issue #1024). */
    return payload ? dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_config_metadata(const dsd_app_config_metadata_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_CONFIG_METADATA_SET, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_tone_filter(int32_t mode, const char* list) {
    dsd_app_tone_filter_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    payload.mode = mode;
    const char* text = list ? list : "";
    const size_t len = strlen(text);
    if (len >= sizeof payload.list) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    DSD_MEMCPY(payload.list, text, len);
    return dsd_app_command_submit(DSD_APP_CMD_TONE_FILTER_SET, &payload, sizeof payload);
}

int
dsd_app_command_scan_row_edit(const dsd_app_scan_row_edit_payload* payload) {
    if (!payload || memchr(payload->target_id, '\0', sizeof payload->target_id) == NULL
        || memchr(payload->tone_list, '\0', sizeof payload->tone_list) == NULL) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return dsd_app_command_submit(DSD_APP_CMD_SCAN_ROW_EDIT, payload, sizeof(*payload));
}

int
dsd_app_command_scan_avoid_remove(const dsd_app_scan_avoid_remove_payload* payload) {
    if (!payload || memchr(payload->target_id, '\0', sizeof payload->target_id) == NULL) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return dsd_app_command_submit(DSD_APP_CMD_SCAN_AVOID_REMOVE, payload, sizeof(*payload));
}

int
dsd_app_command_dmr_channel_set(const dsd_app_dmr_channel_set_payload* payload) {
    if (!payload) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return dsd_app_command_submit(DSD_APP_CMD_DMR_CHANNEL_SET, payload, sizeof(*payload));
}

int
dsd_app_command_call_action(int cmd_id, const dsd_app_call_action_payload* shown) {
    if (!shown || (cmd_id != DSD_APP_CMD_LOCKOUT_SLOT && cmd_id != DSD_APP_CMD_SKIP_SLOT)
        || memchr(shown->on_air.target_id, '\0', sizeof shown->on_air.target_id) == NULL) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return dsd_app_command_submit(cmd_id, shown, sizeof(*shown));
}

int
dsd_app_command_scan_action(int cmd_id, const dsd_app_scan_action_payload* shown) {
    if (!shown || (cmd_id != DSD_APP_CMD_SCAN_HOLD_TOGGLE && cmd_id != DSD_APP_CMD_SCAN_AVOID)
        || memchr(shown->on_air.target_id, '\0', sizeof shown->on_air.target_id) == NULL) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return dsd_app_command_submit(cmd_id, shown, sizeof(*shown));
}

int
dsd_app_command_scan_list_set(const dsd_app_scan_list_set_payload* payload) {
    if (!payload) {
        return DSD_APP_COMMAND_SUBMIT_REJECTED;
    }
    return dsd_app_command_submit(DSD_APP_CMD_SCAN_LIST_SET, payload, sizeof(*payload));
}

int
dsd_app_command_set_tone_filter_mode(int32_t mode) {
    dsd_app_tone_filter_payload payload;
    DSD_MEMSET(&payload, 0, sizeof payload);
    payload.mode = mode;
    payload.keep_list = 1;
    return dsd_app_command_submit(DSD_APP_CMD_TONE_FILTER_SET, &payload, sizeof payload);
}

int
dsd_app_command_set_rr_apply(const dsd_app_rr_apply_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_RR_APPLY_IMPORT, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_import_delete(const dsd_app_import_delete_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_IMPORT_DELETE, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

int
dsd_app_command_set_rr_account(const dsd_app_rr_account_payload* payload) {
    return payload ? dsd_app_command_submit(DSD_APP_CMD_RR_ACCOUNT_SET, payload, sizeof *payload)
                   : DSD_APP_COMMAND_SUBMIT_REJECTED;
}

static int
ui_cmd_payload_has_min_size(const struct dsd_app_command* c, size_t want) {
    return c != NULL && c->n >= want;
}

struct ui_cmd_payload_min_size_rule {
    int id;
    size_t min_size;
};

static const struct ui_cmd_payload_min_size_rule k_ui_cmd_payload_min_size_rules[] = {
    {DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET, sizeof(int32_t)},
    {DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET, sizeof(int32_t)},
    {DSD_APP_CMD_ANALOG_RECORD_MAX_GAP_SET, sizeof(int32_t)},
    {DSD_APP_CMD_ANALOG_RECORD_PREROLL_SET, sizeof(int32_t)},
    {DSD_APP_CMD_TG_SESSION_AVOID_CLEAR, sizeof(uint64_t)},
    {DSD_APP_CMD_TG_ROW_SET, sizeof(dsd_app_tg_row_payload)},
    {DSD_APP_CMD_TG_ROW_REMOVE, sizeof(dsd_app_tg_range_payload)},
    {DSD_APP_CMD_TG_LIST_EXPORT, offsetof(dsd_app_tg_export_payload, path) + 1U},
    {DSD_APP_CMD_TG_SELECTION_SET, sizeof(dsd_app_tg_selection_payload)},
    {DSD_APP_CMD_KEY_DIRECT_SET, sizeof(dsd_app_key_direct_payload)},
    {DSD_APP_CMD_DECRYPTION_APPLY, sizeof(dsd_app_decryption_payload)},
    {DSD_APP_CMD_SCAN_ROW_EDIT, sizeof(dsd_app_scan_row_edit_payload)},
    {DSD_APP_CMD_SCAN_AVOID_REMOVE, sizeof(dsd_app_scan_avoid_remove_payload)},
    {DSD_APP_CMD_SCAN_LIST_SET, sizeof(dsd_app_scan_list_set_payload)},
    {DSD_APP_CMD_DMR_CHANNEL_SET, sizeof(dsd_app_dmr_channel_set_payload)},
    {DSD_APP_CMD_RECEIVE_SET, sizeof(dsd_app_receive_payload)},
    {DSD_APP_CMD_FORCE_KEY_SET, sizeof(int32_t)},
    {DSD_APP_CMD_TG_HOLD_TOGGLE, sizeof(uint8_t)},
    {DSD_APP_CMD_CALL_ALERT_EVENTS_SET, sizeof(uint8_t)},
    {DSD_APP_CMD_RTL_SET_FREQ, sizeof(uint32_t)},
    {DSD_APP_CMD_MOD_SET, sizeof(int32_t)},
    {DSD_APP_CMD_DECODE_MODE_SET, sizeof(int32_t)},
    {DSD_APP_CMD_TRUNK_SET, sizeof(int32_t)},
    {DSD_APP_CMD_SCAN_VOICE_ONLY_SET, sizeof(int32_t)},
    {DSD_APP_CMD_SCAN_SKIP_SILENT_SET, sizeof(int32_t)},
    {DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET, sizeof(int32_t)},
    {DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET, sizeof(int32_t)},
    {DSD_APP_CMD_MANUAL_TUNE, sizeof(uint32_t)},
    {DSD_APP_CMD_TG_HOLD_SET, sizeof(uint32_t)},
    {DSD_APP_CMD_KEY_BASIC_SET, sizeof(uint32_t)},
    {DSD_APP_CMD_KEY_SCRAMBLER_SET, sizeof(uint32_t)},
    {DSD_APP_CMD_KEY_RC4DES_SET, sizeof(uint64_t)},
    {DSD_APP_CMD_GAIN_SET, sizeof(double)},
    {DSD_APP_CMD_AGAIN_SET, sizeof(double)},
    {DSD_APP_CMD_INPUT_WARN_DB_SET, sizeof(double)},
    {DSD_APP_CMD_RTL_SET_SQL_DB, sizeof(double)},
    {DSD_APP_CMD_RTL_SET_SQL_SETTING, sizeof(dsd_app_squelch_setting_payload)},
    {DSD_APP_CMD_HANGTIME_SET, sizeof(double)},
    {DSD_APP_CMD_CONST_GATE_DELTA, sizeof(float)},
    {DSD_APP_CMD_UDP_OUT_CFG, sizeof(dsd_app_endpoint_payload)},
    {DSD_APP_CMD_TCP_CONNECT_AUDIO_CFG, sizeof(dsd_app_endpoint_payload)},
    {DSD_APP_CMD_RIGCTL_CONNECT_CFG, sizeof(dsd_app_endpoint_payload)},
    {DSD_APP_CMD_UDP_INPUT_CFG, sizeof(dsd_app_udp_input_payload)},
    {DSD_APP_CMD_P25_P2_PARAMS_SET, sizeof(dsd_app_p25_p2_params_payload)},
    {DSD_APP_CMD_TG_LISTEN_SET, sizeof(dsd_app_tg_listen_payload)},
    {DSD_APP_CMD_TG_LISTEN_SET_ALL, sizeof(dsd_app_tg_listen_all_payload)},
    {DSD_APP_CMD_KEY_HYTERA_SET, sizeof(dsd_app_hytera_key_payload)},
    {DSD_APP_CMD_KEY_AES_SET, sizeof(dsd_app_aes_key_payload)},
    {DSD_APP_CMD_DSP_OP, sizeof(dsd_app_dsp_payload)},
    {DSD_APP_CMD_CONFIG_APPLY, sizeof(dsdneoUserConfig)},
    {DSD_APP_CMD_CONFIG_METADATA_SET, sizeof(dsd_app_config_metadata_payload)},
    {DSD_APP_CMD_SIGNAL_SEARCH_START, sizeof(dsd_signal_search_config)},
    {DSD_APP_CMD_SIGNAL_SEARCH_CONTROL, sizeof(dsd_signal_search_control)},
    {DSD_APP_CMD_RR_APPLY_IMPORT, sizeof(dsd_app_rr_apply_payload)},
    {DSD_APP_CMD_RR_ACCOUNT_SET, sizeof(dsd_app_rr_account_payload)},
};

static size_t
ui_cmd_payload_min_size_for_id(int cmd_id) {
    for (size_t i = 0; i < sizeof k_ui_cmd_payload_min_size_rules / sizeof k_ui_cmd_payload_min_size_rules[0]; i++) {
        if (k_ui_cmd_payload_min_size_rules[i].id == cmd_id) {
            return k_ui_cmd_payload_min_size_rules[i].min_size;
        }
    }
    return 0U;
}

/* The commands that take either their plain form (a slot, or nothing) or the target the frontend showed (issue #1086):
   whether @p c is one, with whether its size is one of the two forms in @p valid. A size between them would drop the
   target and act on whatever is on air. */
static int
ui_cmd_shown_action_form(const struct dsd_app_command* c, int* valid) {
    switch (c->id) {
        case DSD_APP_CMD_LOCKOUT_SLOT:
        case DSD_APP_CMD_SKIP_SLOT:
            *valid = c->n == sizeof(uint8_t) || c->n == sizeof(dsd_app_call_action_payload);
            return 1;
        case DSD_APP_CMD_SCAN_HOLD_TOGGLE:
        case DSD_APP_CMD_SCAN_AVOID: *valid = c->n == 0U || c->n == sizeof(dsd_app_scan_action_payload); return 1;
        default: return 0;
    }
}

static int
ui_cmd_payload_is_valid(const struct dsd_app_command* c) {
    if (!c) {
        return 0;
    }
    if (c->payload_truncated && !ui_cmd_is_string_payload_id(c->id)) {
        return 0;
    }
    int shown_form_valid = 0;
    if (ui_cmd_shown_action_form(c, &shown_form_valid)) {
        return shown_form_valid;
    }
    if (ui_cmd_is_action_id(c->id)) {
        return c->n == 0U || (c->id == DSD_APP_CMD_AGGR_SYNC_TOGGLE && ui_cmd_payload_has_min_size(c, sizeof(int32_t)))
               || c->id == DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD; /* an action or a string command */
    }
    if (ui_cmd_id_in_list(c->id, k_ui_cmd_i32_ids, sizeof k_ui_cmd_i32_ids / sizeof k_ui_cmd_i32_ids[0])) {
        return ui_cmd_payload_has_min_size(c, sizeof(int32_t));
    }
    if (ui_cmd_id_in_list(c->id, k_ui_cmd_string_ids, sizeof k_ui_cmd_string_ids / sizeof k_ui_cmd_string_ids[0])) {
        return c->n > 0U;
    }
    /* A config apply has two shapes, a config handed over or a loaded file's (issue #1024): a size between them would
       apply a file's load as a bare config, its autosave and its ticket lost. */
    if (c->id == DSD_APP_CMD_CONFIG_APPLY) {
        return c->n == sizeof(dsdneoUserConfig) || c->n == sizeof(dsd_app_config_load_payload);
    }
    /* Its ticket settles held loads: only the one shape (issue #1024). */
    if (c->id == DSD_APP_CMD_CONFIG_METADATA_SET) {
        return c->n == sizeof(dsd_app_config_metadata_payload);
    }
    const size_t min_size = ui_cmd_payload_min_size_for_id(c->id);
    return min_size == 0U || ui_cmd_payload_has_min_size(c, min_size);
}

static int
apply_cmd_basic_a(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    switch (c->id) {
        case DSD_APP_CMD_QUIT: dsd_exitflag_store(1); return 1;
        case DSD_APP_CMD_FORCE_PRIV_TOGGLE:
            if (!state) {
                return 1;
            }
            if (state->M == 1 || state->M == 0x21) {
                state->M = 0;
            } else {
                state->M = 1;
            }
            dsd_enc_lockout_bump_key_epoch(state);
            return 1;
        case DSD_APP_CMD_FORCE_RC4_TOGGLE:
            if (!state) {
                return 1;
            }
            if (state->M == 1 || state->M == 0x21) {
                state->M = 0;
            } else {
                state->M = 0x21;
            }
            dsd_enc_lockout_bump_key_epoch(state);
            return 1;
        case DSD_APP_CMD_TOGGLE_COMPACT:
            opts->frontend_terminal_display.terminal_compact = opts->frontend_terminal_display.terminal_compact ? 0 : 1;
            dsd_telemetry_request_redraw();
            return 1;
        case DSD_APP_CMD_HISTORY_CYCLE:
            (void)dsd_app_frontend_history_cycle_mode();
            dsd_telemetry_request_redraw();
            return 1;
        default: return 0;
    }
}

static int
apply_cmd_slot_controls(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    switch (c->id) {
        case DSD_APP_CMD_SLOT1_TOGGLE:
            if (!state) {
                return 1;
            }
            if (opts->slot1_on == 1) {
                opts->slot1_on = 0;
                if (opts->slot_preference == 0) {
                    opts->slot_preference = 2;
                }
                state->audio_out_float_buf_p = state->audio_out_float_buf + 100;
                state->audio_out_buf_p = state->audio_out_buf + 100;
                DSD_MEMSET(state->audio_out_float_buf, 0, 100 * sizeof(float));
                DSD_MEMSET(state->audio_out_buf, 0, 100 * sizeof(short));
                state->audio_out_idx2 = 0;
                state->audio_out_idx = 0;
            } else {
                opts->slot1_on = 1;
            }
            return 1;
        case DSD_APP_CMD_SLOT2_TOGGLE:
            if (!state) {
                return 1;
            }
            if (opts->slot2_on == 1) {
                opts->slot2_on = 0;
                opts->slot_preference = 0;
                state->audio_out_float_buf_pR = state->audio_out_float_bufR + 100;
                state->audio_out_buf_pR = state->audio_out_bufR + 100;
                DSD_MEMSET(state->audio_out_float_bufR, 0, 100 * sizeof(float));
                DSD_MEMSET(state->audio_out_bufR, 0, 100 * sizeof(short));
                state->audio_out_idx2R = 0;
                state->audio_out_idxR = 0;
            } else {
                opts->slot2_on = 1;
            }
            return 1;
        case DSD_APP_CMD_SLOT_PREF_CYCLE:
            if (opts->slot_preference == 0 || opts->slot_preference == 1) {
                opts->slot_preference++;
            } else {
                opts->slot_preference = 0;
            }
            return 1;
        default: return 0;
    }
}

static int
ui_cmd_handle_payload_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    opts->payload = opts->payload ? 0 : 1;
    return 1;
}

static int
ui_cmd_handle_p25_ga_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    opts->frontend_display.show_p25_group_affiliations = opts->frontend_display.show_p25_group_affiliations ? 0 : 1;
    if (state) {
        DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "P25 Group Affiliation: %s",
                     opts->frontend_display.show_p25_group_affiliations ? "On" : "Off");
        dsd_state_toast_publish(state, dsd_realtime_time() + 3);
    }
    return 1;
}

static int
ui_cmd_handle_lpf_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    opts->use_lpf = opts->use_lpf ? 0 : 1;
    return 1;
}

static int
ui_cmd_handle_hpf_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    opts->use_hpf = opts->use_hpf ? 0 : 1;
    return 1;
}

static int
ui_cmd_handle_pbf_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    opts->use_pbf = opts->use_pbf ? 0 : 1;
    return 1;
}

static int
ui_cmd_handle_hpf_d_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    opts->use_hpf_d = opts->use_hpf_d ? 0 : 1;
    return 1;
}

_Static_assert(sizeof(((dsd_state*)0)->ui_msg) >= (size_t)DSD_APP_CRC_POLICY_NOTICE_SIZE,
               "the relaxed CRC notice lands in dsd_state::ui_msg whole");

/* Relaxed CRC is one setting (dsd_opts_set_relaxed_crc()). The command runs against the configured baseline while a
   scan row is on air (command_updates_scan_mode()); a row's own -F or --strict-crc stays in force over the edit until
   the row leaves, and the toast says so. Without a payload it flips the setting (the terminal key and menu row); an
   int32_t payload sets it, so a frontend acting on a snapshot one command behind cannot turn it the wrong way. */
static int
ui_cmd_handle_aggr_sync_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int on = dsd_opts_relaxed_crc(opts) ? 0 : 1;
    if (c && c->n >= sizeof(int32_t)) {
        int32_t value = 0;
        DSD_MEMCPY(&value, c->data, sizeof value);
        on = value != 0 ? 1 : 0;
    }
    dsd_opts_set_relaxed_crc(opts, on);
    char notice[DSD_APP_CRC_POLICY_NOTICE_SIZE];
    if (dsd_app_crc_policy_edit_notice(opts, state, notice, sizeof notice) == 1) {
        ui_set_toast(state, 3, "%s", notice);
    }
    return 1;
}

static int
ui_cmd_handle_call_alert_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    uint8_t events = dsd_call_alert_mask_events(opts->call_alert_events);
    opts->call_alert_events = events;
    opts->call_alert = opts->call_alert ? 0 : (events ? 1 : 0);
    return 1;
}

static int
ui_cmd_handle_call_alert_events_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    uint8_t events = 0;
    if (c->n >= sizeof events) {
        DSD_MEMCPY(&events, c->data, sizeof events);
        events = dsd_call_alert_mask_events(events);
        opts->call_alert = events ? 1 : 0;
        opts->call_alert_events = events;
    }
    return 1;
}

static int
apply_cmd_payload_filters(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_PAYLOAD_TOGGLE, ui_cmd_handle_payload_toggle},
        {DSD_APP_CMD_P25_GA_TOGGLE, ui_cmd_handle_p25_ga_toggle},
        {DSD_APP_CMD_LPF_TOGGLE, ui_cmd_handle_lpf_toggle},
        {DSD_APP_CMD_HPF_TOGGLE, ui_cmd_handle_hpf_toggle},
        {DSD_APP_CMD_PBF_TOGGLE, ui_cmd_handle_pbf_toggle},
        {DSD_APP_CMD_HPF_D_TOGGLE, ui_cmd_handle_hpf_d_toggle},
        {DSD_APP_CMD_AGGR_SYNC_TOGGLE, ui_cmd_handle_aggr_sync_toggle},
        {DSD_APP_CMD_CALL_ALERT_TOGGLE, ui_cmd_handle_call_alert_toggle},
        {DSD_APP_CMD_CALL_ALERT_EVENTS_SET, ui_cmd_handle_call_alert_events_set},
    };
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

/* Visual aids are suppressed while compact view is active; surface a hint when
   a visualizer is switched on there so the key does not look dead. */
static void
ui_toast_visualizer_hidden_if_compact(const dsd_opts* opts, dsd_state* state, uint8_t view_on) {
    if (view_on && opts->frontend_terminal_display.terminal_compact == 1) {
        ui_set_toast(state, 3, "Visualizer hidden in compact view (c to exit)");
    }
}

static int
apply_cmd_constellation(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    switch (c->id) {
        case DSD_APP_CMD_CONST_TOGGLE:
            if (opts->audio_in_type == AUDIO_IN_RTL) {
                opts->frontend_display.constellation = opts->frontend_display.constellation ? 0 : 1;
                ui_toast_visualizer_hidden_if_compact(opts, state, opts->frontend_display.constellation);
            }
            return 1;
        case DSD_APP_CMD_CONST_NORM_TOGGLE:
            if (opts->audio_in_type == AUDIO_IN_RTL && opts->frontend_display.constellation == 1) {
                opts->frontend_display.const_norm_mode = (opts->frontend_display.const_norm_mode == 0) ? 1 : 0;
            }
            return 1;
        case DSD_APP_CMD_CONST_GATE_DELTA:
            if (opts->audio_in_type == AUDIO_IN_RTL && opts->frontend_display.constellation == 1) {
                float d = 0.0f;
                if (c->n >= (int)sizeof(float)) {
                    DSD_MEMCPY(&d, c->data, sizeof(float));
                }
                float* g = (opts->mod_qpsk == 1) ? &opts->frontend_display.const_gate_qpsk
                                                 : &opts->frontend_display.const_gate_other;
                *g += d;
                if (*g < 0.0f) {
                    *g = 0.0f;
                }
                if (*g > 0.90f) {
                    *g = 0.90f;
                }
            }
            return 1;
        default: return 0;
    }
}

static int
ui_cmd_handle_eye_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        opts->frontend_display.eye_view = opts->frontend_display.eye_view ? 0 : 1;
        ui_toast_visualizer_hidden_if_compact(opts, state, opts->frontend_display.eye_view);
    }
    return 1;
}

static int
ui_cmd_handle_eye_unicode_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    if (opts->audio_in_type == AUDIO_IN_RTL && opts->frontend_display.eye_view == 1) {
        opts->frontend_terminal_display.eye_unicode = opts->frontend_terminal_display.eye_unicode ? 0 : 1;
    }
    return 1;
}

/* Opt-in terminal wheel stepping (issue #666). The toast names the state because the setting changes nothing on screen
   until a -Y or --trunk-scan list runs. */
static int
ui_cmd_handle_mouse_wheel_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    opts->frontend_terminal_display.mouse_wheel = opts->frontend_terminal_display.mouse_wheel ? 0 : 1;
    ui_set_toast(state, 3, "Mouse wheel steps channels: %s",
                 opts->frontend_terminal_display.mouse_wheel ? "On" : "Off");
    return 1;
}

static int
ui_cmd_handle_eye_color_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    if (opts->audio_in_type == AUDIO_IN_RTL && opts->frontend_display.eye_view == 1) {
        opts->frontend_terminal_display.eye_color = opts->frontend_terminal_display.eye_color ? 0 : 1;
    }
    return 1;
}

static int
ui_cmd_handle_fsk_hist_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        opts->frontend_display.fsk_hist_view = opts->frontend_display.fsk_hist_view ? 0 : 1;
        ui_toast_visualizer_hidden_if_compact(opts, state, opts->frontend_display.fsk_hist_view);
    }
    return 1;
}

static int
ui_cmd_handle_spectrum_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        opts->frontend_display.spectrum_view = opts->frontend_display.spectrum_view ? 0 : 1;
        ui_toast_visualizer_hidden_if_compact(opts, state, opts->frontend_display.spectrum_view);
    }
    return 1;
}

static int
ui_cmd_handle_spec_size_delta(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t d = 0;
    (void)state;
    if (c->n >= (int)sizeof(int32_t)) {
        DSD_MEMCPY(&d, c->data, sizeof(int32_t));
    }
    if (opts->audio_in_type == AUDIO_IN_RTL && opts->frontend_display.spectrum_view == 1) {
        /* Keep toggle state normalized while applying size changes. */
        opts->frontend_display.spectrum_view = 1;
#ifdef USE_RADIO
        int n = rtl_stream_spectrum_get_size();
        /* In 64 bits: a delta can be any int32 (the control API sends what its client asked for). */
        int64_t want = (int64_t)n + d;
        if (want < 64) {
            want = 64;
        }
        if (want > 1024) {
            want = 1024;
        }
        if (want != n) {
            (void)rtl_stream_spectrum_set_size((int)want);
        }
#else
        (void)d;
#endif
    }
    return 1;
}

static int
apply_cmd_eye_spectrum(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_EYE_TOGGLE, ui_cmd_handle_eye_toggle},
        {DSD_APP_CMD_EYE_UNICODE_TOGGLE, ui_cmd_handle_eye_unicode_toggle},
        {DSD_APP_CMD_MOUSE_WHEEL_TOGGLE, ui_cmd_handle_mouse_wheel_toggle},
        {DSD_APP_CMD_EYE_COLOR_TOGGLE, ui_cmd_handle_eye_color_toggle},
        {DSD_APP_CMD_FSK_HIST_TOGGLE, ui_cmd_handle_fsk_hist_toggle},
        {DSD_APP_CMD_SPECTRUM_TOGGLE, ui_cmd_handle_spectrum_toggle},
        {DSD_APP_CMD_SPEC_SIZE_DELTA, ui_cmd_handle_spec_size_delta},
    };
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

/* A release with nothing to do: the tuner is already the operator's, nothing owns it, and a scan pause stands. */
static int
tuner_release_finds_pause(const dsd_opts* opts, const dsd_state* state) {
    return !dsd_trunk_scan_owns_tuner(opts, state) && opts->trunk_enable != 1
           && !dsd_channel_scan_owns_tuner(opts, state)
           && (state->lcn_scan_paused || dsd_engine_trunk_scan_paused(state));
}

/**
 * @brief Hand the tuner back to the operator: trunking off, and a running scan paused.
 *
 * Idempotent. A frontend only learns that *something* owns the tuner, not which,
 * so TRUNK_TOGGLE/SCANNER_TOGGLE cannot express "off" from there without guessing.
 *
 * A running -Y scan or trunk scan pauses where it is, no tune following (issue #671): it keeps its list, cursor,
 * avoids and session edits (a trunk scan its coordinator, targets and hold) for `y` or DSD_APP_CMD_SCAN_RESUME, and the
 * pause forgets what the carrier's decoders gathered under the scan's policy. Until then nothing retunes on its own:
 * a trunk scan cannot be released any other way, since clearing trunking under its coordinator would strand a target
 * in a followed call (B5). A scan already paused is left as it is. Every release of an owner hands the tuner to the
 * operator (dsd_state::operator_tuned).
 *
 * The call-state teardown is not optional and is not left to a following
 * MANUAL_TUNE: a release is frequently the whole request -- look around from
 * where we already are -- and then no tune ever runs it. Left set,
 * opts->trunk_is_tuned keeps update_dmr_bs_sync_times_if_tuned() stamping sync
 * times, which in turn suppresses the engine's stale-follow-state cleanup, and it
 * is also the flag whose zero state lets the decoder learn a control channel.
 *
 * No dsd_frame_sync_reset_mod_state() here: nothing retuned, so the modulation
 * votes still describe the signal actually being received.
 *
 * Refused during an I/Q replay (issue #575): it hands the tuner over to manual
 * tunes, which a replay refuses, so it would only stop the decoder following the
 * capture's trunking while the capture's recorded retunes went on.
 *
 * Apply-guarded: the caller holds the P25 SM tick guard, which nothing here takes again.
 */
static int
apply_tuner_release(dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (ui_cmd_refuse_fixed_tuning(opts, state)) {
        return UI_CMD_APPLY_FAILED;
    }
    if (tuner_release_finds_pause(opts, state)) {
        ui_set_toast(state, 3, "Automatic tuning paused");
        return UI_CMD_APPLY_COMPLETED;
    }
    int paused = 0;
    if (dsd_trunk_scan_owns_tuner(opts, state)) {
        paused = svc_pause_trunk_scan_in_place(opts, state) == 0;
        if (!paused && state->trunk_scan_target_count > 0U) {
            /* A coordinator that cannot pause (it names no target to leave) still holds the tuner: trunking stays,
               since clearing it under the coordinator would strand a target in a followed call (B5). */
            ui_set_toast(state, 3, "Trunk scan active: pause unavailable");
            return UI_CMD_APPLY_FAILED;
        }
    } else if (dsd_channel_scan_owns_tuner(opts, state)) {
        (void)svc_pause_channel_scan(opts, state, 1);
        paused = 1;
    }
    if (!paused) {
        if (opts->trunk_enable == 1) {
            state->operator_tuned = 1U;
        }
        opts->scanner_mode = 0;
        // Leaving -Y hands the foreground keyring back to the globals.
        if (opts->trunk_scan_enabled != 1) {
            (void)svc_leave_channel_scan(opts, state);
            dsd_scan_keys_leave(state);
        }
    }
    opts->trunk_enable = 0;
    reset_call_tracking(opts, state, 1);
    ui_set_toast(state, 3, paused ? "Automatic tuning paused" : "Automatic tuning stopped");
    return UI_CMD_APPLY_COMPLETED;
}

/**
 * @brief Answer a decode-mode request that needs no preset run, or decline to.
 *
 * Range-checked before the cast, not after. dsdneoUserDecodeMode is a packed enum
 * -- one byte -- so a value outside it does not stay outside it: 260 casts to 4,
 * which is DSDCFG_MODE_DMR, and the whole DMR preset would then run for a command
 * nobody could have meant. The payload is a plain int32 on the wire and
 * CommandBridge::setDecodeMode() passes it through unvalidated, so this is the only
 * place the two widths are reconciled.
 *
 * Idempotent for the reason ui_handle_mod_set() is: a chip re-asserts its own state
 * after a frame it did not cause, and DecodeChip taps whether or not it is already
 * selected. Applying a preset ends both call epochs, drops the auto-modulation
 * votes and releases the modulation locks -- so re-applying the mode already in
 * effect would cut a live call and revert an operator's QPSK pick on a tap that
 * asked for nothing to change. A single preset is compared through
 * dsd_infer_decode_mode_preset(), which is the same reading the control binds to, so
 * for it the skip and the selection cannot answer differently.
 *
 * AUTO is read exactly instead (dsd_infer_decode_mode_preset_exact()), so there the
 * two differ by design: AUTO is the lossy helper's catch-all for any frame set
 * matching no single preset, so a session with one protocol switched off answers
 * AUTO (its chip is lit) without being it, and "listen for everything" has to stay
 * able to widen such a set back out. A session already on the whole AUTO set (-fa,
 * and the default) is in Auto, and keeps its calls and modulation like any other.
 *
 * @param c        Command whose payload is already known to be wide enough.
 * @param out_mode Receives the requested mode whenever one could be read.
 * @return The verdict to answer with, its toast already posted, or
 *         UI_CMD_APPLY_UNHANDLED when @p out_mode is a mode still to apply.
 */
static int
decode_mode_set_early_verdict(const dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c,
                              dsdneoUserDecodeMode* out_mode) {
    int32_t requested = 0;
    DSD_MEMCPY(&requested, c->data, sizeof requested);
    if (requested < 0 || requested > (int32_t)DSDCFG_MODE_TETRA) {
        ui_set_toast(state, 4, "Decode mode not available");
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    *out_mode = (dsdneoUserDecodeMode)requested;
    if (!dsd_decode_mode_runs_on_input(*out_mode, opts)) {
        /* AM (issue #524) or TETRA on a PCM input: the audio arrives demodulated. */
        ui_set_toast(state, 5, "Refused: %s", dsd_decode_mode_needs_iq_text(*out_mode));
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    const dsdneoUserDecodeMode current =
        *out_mode == DSDCFG_MODE_AUTO ? dsd_infer_decode_mode_preset_exact(opts) : dsd_infer_decode_mode_preset(opts);
    if (current == *out_mode) {
        ui_set_toast(state, 3, "Decoding %s", dsd_decode_mode_display_name(*out_mode));
        return UI_CMD_APPLY_COMPLETED;
    }
    return UI_CMD_APPLY_UNHANDLED;
}

/*
 * A switch onto the analog monitor, or between its FM and AM kinds, the RTL front end has not taken yet
 * (DSD_APP_CMD_DECODE_MODE_SET, a config's [mode]): the configured decoder settings from before it and the ones it
 * left, and the kind it switched to. The explicit NFM width, or the AM width (its default included), it runs was held
 * to the demod rate before the switch committed, but a retune that moves the rate in between gets the front end to
 * refuse the analog profile, at once or where it lands, and stay on the digital family or the kind it ran. The decoder
 * then goes back to the settings it had rather than decode from a front end running something else, provided its
 * configured settings are still the ones the switch left; the row-scoped options (squelch, forcing, the voice gate) and
 * the channel widths (a width command made after the switch) stay as they are, since the switch did not set them.
 * Staged before such a command changes anything, armed once it has switched a running RTL session, and dropped once
 * the front end takes the switch (or a request after it). A switch made straight over one still armed (from the
 * settings that one left, before any command found it taken) keeps that one's settings from before: the front end's
 * requests are last-writer-wins, so while the earlier request was still queued it never ran the settings in between,
 * and going back to them would ask it for a profile of their own that the moved rate can refuse as well. The demod
 * thread can still have taken the earlier request after the last command asked, before the later one was queued, so
 * the settings each superseded switch left are kept too, by the analog kind they run (between): a refusal the front
 * end records as keeping that kind goes back to them (ui_analog_entry_rollback()).
 */
static dsd_scan_settings g_analog_entry_staged;

/* The follow state a trunking state machine shares with the engine, which ending the calls clears
   (reset_call_tracking()): whether a voice channel is followed, and its frequencies. */
typedef struct {
    int trunk_is_tuned;
    long p25_vc_freq[2];
    long trunk_vc_freq[2];
} ui_follow_state;

static ui_follow_state g_analog_entry_staged_follow;

/* The EDACS addressing (dsd_state::ea_mode, esk_mask), which every preset but EDACS/ProVoice's and Auto's leaves
   (dsd_stage_decode_mode_preset()) and no receive setting carries: a refused switch off an EDACS session puts it back
   with the settings, or the EDACS decoder reads no control channel message. */
typedef struct {
    int ea_mode;
    unsigned short esk_mask;
} ui_edacs_addressing;

static ui_edacs_addressing g_analog_entry_staged_edacs;

static ui_edacs_addressing
ui_edacs_addressing_of(const dsd_state* state) {
    const ui_edacs_addressing a = {state->ea_mode, state->esk_mask};
    return a;
}

static struct {
    int armed;
    int kind; /* the dsd_analog_demod the switch is onto */
    /* A mode change off TETRA waits for the switch to settle before it leaves TETRA (ui_commit_mode_change()). */
    int commit_tetra;
    /* A mode change waits for the switch to settle before it forgets the identity of a protocol it no longer decodes
       (ui_commit_mode_identity()). */
    int commit_identity;
    /* A mode change waits for the switch to settle before it moves the tuning generation (ui_commit_mode_tuning()),
       measured from what the receiver decoded before it (ui_decode_mode_key()). */
    int commit_tuning;
    uint32_t tuning_mode_before;
    dsd_scan_settings before;
    ui_follow_state before_follow;    /* the follow state before the switch, as `before` is its settings */
    ui_edacs_addressing before_edacs; /* and the EDACS addressing */
    dsd_scan_settings after;
    ui_edacs_addressing after_edacs;
    int has_between[2];                   /* by dsd_analog_demod */
    dsd_scan_settings between[2];         /* the settings the last superseded switch onto that kind left */
    ui_edacs_addressing between_edacs[2]; /* and the addressing */
} g_analog_entry;

static void
ui_stage_analog_entry(const dsd_opts* opts, const dsd_state* state) {
    dsd_scan_settings_capture(opts, state, &g_analog_entry_staged);
    ui_follow_state* const f = &g_analog_entry_staged_follow;
    f->trunk_is_tuned = opts->trunk_is_tuned;
    DSD_MEMCPY(f->p25_vc_freq, state->p25_vc_freq, sizeof f->p25_vc_freq);
    DSD_MEMCPY(f->trunk_vc_freq, state->trunk_vc_freq, sizeof f->trunk_vc_freq);
    g_analog_entry_staged_edacs = ui_edacs_addressing_of(state);
}

/*
 * A refused switch put a TETRA session back (ui_revert_analog_entry()), whose state the commit kept for it
 * (ui_commit_mode_change()): the switch, or the revert, ended the calls and with them cleared the follow state the
 * TETRA trunking state machine shares (reset_call_tracking()), and the machine's next tick would take that for another
 * owner releasing the receiver (a tuner hand-back) and drop the call without a tune, the receiver left on its traffic
 * channel. When the machine still follows the call -- nothing moved the receiver meanwhile, as a carrier boundary
 * abandons it -- the follow state from before the switch comes back with the session. Only a TETRA session: the other
 * modes' machines are not kept across a switch.
 */
static void
ui_restore_tetra_follow(dsd_opts* opts, dsd_state* state) {
    if (g_analog_entry.before.frame_tetra != 1 || opts->frame_tetra != 1 || !tetra_sm_followed(state, NULL)) {
        return;
    }
    const ui_follow_state* const f = &g_analog_entry.before_follow;
    opts->trunk_is_tuned = f->trunk_is_tuned;
    DSD_MEMCPY(state->p25_vc_freq, f->p25_vc_freq, sizeof state->p25_vc_freq);
    DSD_MEMCPY(state->trunk_vc_freq, f->trunk_vc_freq, sizeof state->trunk_vc_freq);
}

/* The configured channel widths of @p now over @p settings. */
static void
ui_analog_entry_keep_widths(dsd_scan_settings* settings, const dsd_scan_settings* now) {
    settings->analog_nfm_bandwidth_hz = now->analog_nfm_bandwidth_hz;
    settings->analog_am_bandwidth_hz = now->analog_am_bandwidth_hz;
}

/* The settings a command changes without asking the front end for a receive profile of its own (issue #582): the
   cosine filter (DSD_APP_CMD_COSINE_FILTER_TOGGLE), the inversions (DSD_APP_CMD_INVERT_TOGGLE, DSD_APP_CMD_INV_*_TOGGLE)
   and the input monitor (DSD_APP_CMD_INPUT_MONITOR_TOGGLE). Of @p now over @p settings, each one @p now holds other
   than @p since (every one, with @p since NULL). */
static void
ui_analog_entry_keep_unpublished(dsd_scan_settings* settings, const dsd_scan_settings* now,
                                 const dsd_scan_settings* since) {
#define UI_KEEP_UNPUBLISHED(field)                                                                                     \
    do {                                                                                                               \
        if (!since || now->field != since->field) {                                                                    \
            settings->field = now->field;                                                                              \
        }                                                                                                              \
    } while (0)
    UI_KEEP_UNPUBLISHED(use_cosine_filter);
    UI_KEEP_UNPUBLISHED(inverted_p2);
    UI_KEEP_UNPUBLISHED(inverted_x2tdma);
    UI_KEEP_UNPUBLISHED(inverted_dmr);
    UI_KEEP_UNPUBLISHED(inverted_dpmr);
    UI_KEEP_UNPUBLISHED(inverted_ysf);
    UI_KEEP_UNPUBLISHED(inverted_m17);
    UI_KEEP_UNPUBLISHED(monitor_input_audio);
#undef UI_KEEP_UNPUBLISHED
}

/* Whether the settings @p now (with a scan row's scope suspended) are still the ones the armed switch left, but for
   what moves without a switch of its own: the channel widths, which a width command sets on its own
   (DSD_APP_CMD_NFM_BANDWIDTH_SET), even in the same drain, and the settings no receive profile carries
   (ui_analog_entry_keep_unpublished()). Only then does a refusal of the switch put the settings from before it back
   (ui_revert_analog_entry()). dsd_scan_settings_equal() compares the width of the analog kind the switch left. */
static int
ui_analog_entry_unmoved(const dsd_scan_settings* now) {
    dsd_scan_settings after = g_analog_entry.after;
    ui_analog_entry_keep_widths(&after, now);
    ui_analog_entry_keep_unpublished(&after, now, NULL);
    return dsd_scan_settings_equal(now, &after, 0);
}

/*
 * The commit of a mode change (dsd_decode_mode_commit_tetra(): TETRA is left when the settings in force run no TETRA
 * decoder). A switch from TETRA onto the analog monitor, or between its kinds, stays armed until the front end takes or
 * refuses its request (ui_arm_analog_entry(), ui_settle_receive_requests()), and a refusal where the request lands
 * puts the session back on TETRA (ui_revert_analog_entry()), which has to find the TETRA state whole: its network,
 * call, encryption and codec context, which no setting carries. So while a switch from TETRA is armed with the
 * settings it left still in force, the commit waits for it to settle (ui_analog_entry_settled()); a command that moved
 * the settings on from it, onto another mode, commits at once.
 */
static void
ui_commit_mode_change(dsd_opts* opts, dsd_state* state) {
    if (g_analog_entry.armed && g_analog_entry.before.frame_tetra == 1) {
        dsd_scan_settings now;
        dsd_scan_settings_capture(opts, state, &now);
        if (ui_analog_entry_unmoved(&now)) {
            g_analog_entry.commit_tetra = 1;
            return;
        }
    }
    g_analog_entry.commit_tetra = 0;
    dsd_decode_mode_commit_tetra(opts, state);
}

/* The received identity of the settings in force (dsd_rxid_note_decoder_settings()): the active calls render first, so
   their rows take what the record holds of their carrier before a record of a protocol no longer decoded goes. */
static void
ui_forget_undecoded_identity(dsd_opts* opts, dsd_state* state) {
    if (state->rx_id.family == (uint8_t)DSD_RXID_FAMILY_NONE) {
        return;
    }
    dsd_event_sync_slot(opts, state, 0U);
    dsd_event_sync_slot(opts, state, 1U);
    const int taken = ui_rxid_guard_enter(g_apply_cmd_guard_held);
    dsd_rxid_note_decoder_settings(opts, state);
    ui_rxid_guard_leave(taken);
}

/*
 * The commit of a mode change for the received identity, once the calls it ends have ended (their rows froze the
 * identity at the end): a switch onto the analog monitor the front end has still to take or refuse waits for it to
 * settle (ui_analog_entry_settled()), so a refusal puts the session back with its identity; one that stands, or a
 * change of any other kind, forgets the identity of a protocol the settings no longer decode now.
 */
static void
ui_commit_mode_identity(dsd_opts* opts, dsd_state* state) {
    if (g_analog_entry.armed) {
        dsd_scan_settings now;
        dsd_scan_settings_capture(opts, state, &now);
        if (ui_analog_entry_unmoved(&now)) {
            g_analog_entry.commit_identity = 1;
            return;
        }
    }
    g_analog_entry.commit_identity = 0;
    ui_forget_undecoded_identity(opts, state);
}

/* What the receiver decodes with, as a mode change moves the tuning generation (issue #903): the decoders on, the analog
   monitor and its kind, and DMR's single slot, as the decode-mode presets set them. Two combinations no preset names
   differ too. */
static uint32_t
ui_decode_mode_key(const dsd_opts* opts) {
    const int analog = opts->analog_only && opts->monitor_input_audio;
    const int decoders[] = {
        opts->frame_dstar,
        opts->frame_x2tdma,
        opts->frame_p25p1,
        opts->frame_p25p2,
        opts->frame_nxdn48,
        opts->frame_nxdn96,
        opts->frame_dmr,
        opts->frame_dpmr,
        opts->frame_provoice,
        opts->frame_ysf,
        opts->frame_m17,
        opts->frame_tetra,
        analog,
        opts->frame_dmr && opts->dmr_mono == 1,
    };
    uint32_t key = 0U;
    for (size_t i = 0; i < sizeof decoders / sizeof decoders[0]; i++) {
        key |= (uint32_t)(decoders[i] != 0) << i;
    }
    if (analog) {
        key |= ((uint32_t)opts->analog_demod & 0xFFU) << 16U;
    }
    return key;
}

/* The mode change a command made has settled, or waits to (issue #903): the tuning generation moves when what the
   receiver decodes with (ui_decode_mode_key()) is not what it was before the change, @p mode_before. A change put back
   (a refusal, a rollback) ends on what it was and moves nothing. A switch onto the analog monitor the front end has
   still to take or refuse waits for it (ui_analog_entry_settled()); a later change measures from before the one still
   waiting. */
static void
ui_commit_mode_tuning(const dsd_opts* opts, dsd_state* state, uint32_t mode_before) {
    if (g_analog_entry.commit_tuning) {
        mode_before = g_analog_entry.tuning_mode_before;
    }
    if (g_analog_entry.armed) {
        dsd_scan_settings now;
        dsd_scan_settings_capture(opts, state, &now);
        if (ui_analog_entry_unmoved(&now)) {
            g_analog_entry.commit_tuning = 1;
            g_analog_entry.tuning_mode_before = mode_before;
            return;
        }
    }
    g_analog_entry.commit_tuning = 0;
    if (ui_decode_mode_key(opts) != mode_before) {
        ui_note_tuning_change(state);
    }
}

/* Whether a mode change waits for the front end before it moves the tuning generation (ui_commit_mode_tuning()). */
static int
ui_mode_tuning_commit_pending(void) {
    return g_analog_entry.commit_tuning;
}

/* The armed switch has settled (taken, refused or dropped): nothing can put the settings from before it back any more,
   so a mode change that waited for it commits now, on the settings it leaves in force (ui_commit_mode_change()). */
static void
ui_analog_entry_settled(dsd_opts* opts, dsd_state* state) {
    g_analog_entry.armed = 0;
    if (g_analog_entry.commit_tuning) {
        g_analog_entry.commit_tuning = 0;
        if (ui_decode_mode_key(opts) != g_analog_entry.tuning_mode_before) {
            ui_note_tuning_change(state);
        }
    }
    if (g_analog_entry.commit_tetra) {
        g_analog_entry.commit_tetra = 0;
        dsd_decode_mode_commit_tetra(opts, state);
    }
    if (g_analog_entry.commit_identity) {
        g_analog_entry.commit_identity = 0;
        ui_forget_undecoded_identity(opts, state);
    }
}

/* The configured options now run the analog family where they did not (@p was_analog_family), or another analog kind
   than @p was_kind: note the switch while a running RTL front end has it to make. One that supersedes a switch still
   armed keeps that switch's settings from before it (g_analog_entry). The channel widths are configuration a width
   command sets on its own, not part of a switch, as ui_revert_analog_entry() compares them: a width set between the
   two switches (dsd_scan_settings_equal() compares the width of the analog kind in force, issue #526) does not mean the
   settings moved on from the earlier one. */
static void
ui_arm_analog_entry(const dsd_opts* opts, const dsd_state* state, int was_analog_family, int was_kind) {
    if ((was_analog_family && was_kind == opts->analog_demod) || !dsd_opts_is_analog_family(opts)
        || opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        return;
    }
    dsd_scan_settings armed_after = g_analog_entry.after;
    ui_analog_entry_keep_widths(&armed_after, &g_analog_entry_staged);
    const int supersedes = g_analog_entry.armed && dsd_scan_settings_equal(&g_analog_entry_staged, &armed_after, 0);
    if (supersedes && dsd_analog_demod_is_valid(g_analog_entry.kind)) {
        g_analog_entry.between[g_analog_entry.kind] = g_analog_entry.after;
        g_analog_entry.between_edacs[g_analog_entry.kind] = g_analog_entry.after_edacs;
        g_analog_entry.has_between[g_analog_entry.kind] = 1;
    } else if (!supersedes) {
        g_analog_entry.before = g_analog_entry_staged;
        g_analog_entry.before_follow = g_analog_entry_staged_follow;
        g_analog_entry.before_edacs = g_analog_entry_staged_edacs;
        g_analog_entry.has_between[DSD_ANALOG_DEMOD_FM] = 0;
        g_analog_entry.has_between[DSD_ANALOG_DEMOD_AM] = 0;
    }
    dsd_scan_settings_capture(opts, state, &g_analog_entry.after);
    g_analog_entry.after_edacs = ui_edacs_addressing_of(state);
    g_analog_entry.kind = opts->analog_demod;
    g_analog_entry.armed = 1;
}

/* The width of each analog kind in force before a scoped command ran, taken before its suspend puts the configured
   ones in dsd_opts. */
typedef struct {
    int nfm_hz;
    int am_hz;
} ui_analog_widths;

/* The width of analog @p kind in @p before; -1 without one. */
static int
ui_analog_width_before(const ui_analog_widths* before, int kind) {
    if (!before) {
        return -1;
    }
    return (kind == DSD_ANALOG_DEMOD_AM) ? before->am_hz : before->nfm_hz;
}

/* Time the decoder, and the symbol profile it publishes next, for @p profile at @p rate_hz. */
static void
ui_time_profile(const dsd_opts* opts, dsd_state* state, dsd_decode_mode_profile profile, int rate_hz) {
    const int sps = dsd_opts_compute_sps_rate(opts, profile.symbol_rate_hz, rate_hz);
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), profile.symbol_rate_hz);
}

/* Time the decoder for @p profile at @p rate_hz and ask the front end for that profile (svc_publish_symbol_profile(),
   which times a switch out of the analog family for the rate it lands on instead). Returns the publish's result. */
static int
ui_publish_profile_timed(const dsd_opts* opts, dsd_state* state, dsd_decode_mode_profile profile, int rate_hz) {
    ui_time_profile(opts, state, profile, rate_hz);
    return svc_publish_symbol_profile(opts, state, profile);
}

/*
 * The rate a stream a command started runs the row's @p profile at once the publish that asks it for that profile lands
 * (issue #578): the resume's, for a command that suspended the scope, or the one right after a command that left it in
 * force (ui_publish_row_to_started_stream()). A reopen under a suspended scope opened on the configured settings, so
 * the rate it delivers now can be another family's or modulation's; a rollback's restart, and a stream a command that
 * left the scope in force started, opened on the row's settings, with the CQPSK state an open picks for them. The
 * request applies the row's own CQPSK state, whatever DSD_NEO_CQPSK says, over the output chain the stream opened on.
 * A CQPSK row's timing loop then runs at the demod rate the stream published at its start
 * (rtl_stream_get_request_rate_hz()), not at the resampled output of a stream that opened on the FSK discriminator or
 * the analog monitor. An FSK row's samples leave at the rate the discriminator runs the row's symbol rate at
 * (rtl_stream_output_rate_for_family()), which a stream that opened on CQPSK takes up as the row's profile lands.
 * Anything else (an analog row; the M17 encoder's analog front end) keeps the rate the stream delivers.
 *
 * The row's own CQPSK state is the one the publish asks for (dsd_scan_mode_cqpsk_explicit(), issue #583): the
 * decoder's, unless the row is a trunk-scan DMR or NXDN target, which runs CQPSK off whatever rf_mod a -mq lock left
 * it on. Such a target is asked for the FSK discriminator, and reads that rate, not the demod rate its decoder's
 * inherited CQPSK would pick: under DSD_NEO_CQPSK=0 a stream that opened on FSK, resampled to 48 kHz, would otherwise
 * run it at 48 kHz timed for the demod rate.
 *
 * A row the publish lands on the digital family's landing is timed there by the publish itself instead
 * (svc_publish_symbol_profile(), issue #583): a front end still on the analog family,
 * a row timed for that landing, or work outstanding that lands a family. The landing is where an open of the mode
 * would put it (the CQPSK family DSD_NEO_CQPSK names when set, unless the row is a trunk-scan target that makes its own
 * choice, dsd_scan_mode_cqpsk_explicit()), with an output chain designed for it, and the publish decides it once, times
 * the decoder for it and asks for that landing, so the timing here is only for a publish that lands none.
 */
static int
ui_started_stream_rate(const dsd_opts* opts, const dsd_state* state, dsd_decode_mode_profile profile) {
#ifdef USE_RADIO
    int row_cqpsk = 0;
    (void)dsd_scan_mode_cqpsk_explicit(opts, state, &row_cqpsk);
    if (opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx && opts->analog_only != 1 && opts->m17encoder != 1
        && profile.symbol_rate_hz > 0) {
        const int rate_hz =
            row_cqpsk ? rtl_stream_get_request_rate_hz()
                      : (int)rtl_stream_output_rate_for_family(DSD_RX_FAMILY_DIGITAL, 0, profile.symbol_rate_hz, 1);
        if (rate_hz > 0) {
            return rate_hz;
        }
    }
#else
    (void)profile;
#endif
    return current_demod_rate(opts, state);
}

/*
 * A stream a command started while a scan row's scope was in force, not suspended (issue #578): Input > Switch source,
 * a DSP bandwidth, an Airspy setting, a gain, a device index or an explicit restart that worked, or the restart of the
 * input that ran when one of those did not start. It opened on the options in force, the row's, but an open picks its
 * CQPSK state by its own rule, DSD_NEO_CQPSK's when set, else the QPSK flag of the options, not the CQPSK state the
 * decoder runs the row with (state->rf_mod), which the row's tune applied whatever DSD_NEO_CQPSK says: under
 * DSD_NEO_CQPSK=1 the stream would run a C4FM row on CQPSK, and under DSD_NEO_CQPSK=0 a CQPSK row on the FSK
 * discriminator, until another profile request. The row's effective profile is asked of it, as the resume asks it of a
 * stream a command that suspended the scope started (ui_resume_scope_and_publish()), and timed for the rate the stream
 * runs the row at (ui_started_stream_rate()), without ending the decoder's acquisition, and with nothing reset as for a
 * new input (ui_input_switched()). An analog row's profile is the monitor the stream opened on, whose width its start
 * held to the rate it runs, so the front end runs that monitor whatever the request's outcome.
 */
static void
ui_publish_row_to_started_stream(const dsd_opts* opts, dsd_state* state) {
    if (!dsd_scan_mode_configured_view(state)) {
        return;
    }
    const dsd_decode_mode_profile profile = dsd_scan_mode_effective_profile(opts, state);
    (void)ui_publish_profile_timed(opts, state, profile, ui_started_stream_rate(opts, state, profile));
}

/* The row's constraint back over the configured options a scoped update edited. When that changes the decoder, the
   acquisition it made ends and the front end is told the effective profile: @p out_changed says whether it did, and
   the result is that publish's (-1: the front end refused the analog profile at once). @p before holds the widths in
   force before the update (NULL: the caller changes no width). Only a row that takes the configured width has that
   width moved by the update, so the width before it was the configured one too, which the publish keeps for a refusal
   where it lands (svc_publish_symbol_profile_changing_width()). @p restarted says the update started a stream while
   the scope was suspended (a config apply's reopen, or the restart of the input a failed one replaced): that stream
   opened on the configured settings (the reopen) or on the row as it ran before the update (the restart), not on the
   row the resume puts back, so the row's profile is published to it even when the row compares unchanged and the
   decoder keeps its acquisition (issue #578). Changed or not, the row's profile is then timed for the rate that stream
   runs the row at (ui_started_stream_rate()), not with the timing the decoder kept from the old stream, nor the one the
   resume took from the rate the new stream delivers on the settings it opened on: a CQPSK row read at the stream's
   symbol-rate output has one sample per symbol, which is no timing for its symbol loop. */
static int
ui_resume_scope_and_publish(dsd_opts* opts, dsd_state* state, int* out_changed, const ui_analog_widths* before,
                            int restarted) {
    const int resuming = dsd_scan_mode_updating(state);
    *out_changed = dsd_scan_mode_resume(opts, state) ? 1 : 0;
    const int started_stream = restarted && resuming;
    if (!*out_changed && !started_stream) {
        return 0;
    }
    const dsd_decode_mode_profile profile = dsd_scan_mode_effective_profile(opts, state);
    int configured_before_hz = -1;
    if (*out_changed) {
        reset_call_tracking(opts, state, 1);
        dsd_frame_sync_reset_acquisition(opts, state, !dsd_trunk_scan_owns_tuner(opts, state));
        const int width_before = ui_analog_width_before(before, opts->analog_demod);
        if (width_before >= 0 && dsd_opts_analog_width_hz(opts) != width_before) {
            configured_before_hz = width_before;
        }
    }
    if (started_stream) {
        ui_time_profile(opts, state, profile, ui_started_stream_rate(opts, state, profile));
    }
    return svc_publish_symbol_profile_changing_width(opts, state, profile, configured_before_hz);
}

/*
 * The settings a refused switch goes back to: the ones from before it, unless the front end refused it where it landed
 * and recorded keeping the analog family on a kind those settings do not run (@p kept), having taken a switch this one
 * superseded before this one's request was queued: then the settings that switch left, for the kind it kept. NULL (a
 * refusal by the request, which recorded nothing): the ones from before.
 */
static const dsd_scan_settings*
ui_analog_entry_rollback(const svc_monitor_refusal* kept) {
    const dsd_scan_settings* before = &g_analog_entry.before;
    if (!kept || !kept->kept_analog || !dsd_analog_demod_is_valid(kept->kept_kind)
        || (before->analog_only == 1 && before->analog_demod == kept->kept_kind)
        || !g_analog_entry.has_between[kept->kept_kind]) {
        return before;
    }
    return &g_analog_entry.between[kept->kept_kind];
}

/*
 * The decoder is back on the analog kind the front end kept (@p kept): a width of that kind changed while the refused
 * switch was pending never reached it (the switch's request replaced the width's), so one the rate it runs at now
 * cannot filter goes back to the width it runs, and the republish asks it for what it runs; one the rate filters stays
 * and is asked for again, as a width change would be.
 */
static void
ui_hold_reverted_analog_width(dsd_opts* opts, const dsd_state* state, const svc_monitor_refusal* kept) {
    if (!kept || !kept->kept_analog || opts->analog_only != 1 || opts->analog_demod != kept->kept_kind) {
        return;
    }
    const int width_hz = dsd_app_analog_width_setting_hz(opts, kept->kept_kind);
    char why[128];
    if (width_hz != kept->kept_width_hz
        && svc_check_analog_bandwidth(opts, state, kept->kept_kind, width_hz, why, sizeof why) != 0) {
        (void)svc_store_analog_width_setting(opts, state, kept->kept_kind, kept->kept_width_hz);
    }
}

static int ui_settle_refused_scan_leave(dsd_opts* opts, dsd_state* state, const svc_monitor_refusal* refusal);

/*
 * A switch a refused scan leave put back (@p leave: what the front end kept when it refused the leave's return, issue
 * #578), whose own monitor request for the kind restored the front end refused at once, at the rate it publishes: that
 * request queued nothing, so the front end still runs what it kept, and the kind restored is reconciled as the leave's
 * own kind would be (ui_settle_refused_scan_leave()), its toast replacing the revert's to say what the monitor runs.
 */
static void
ui_settle_leave_revert_refused_at_once(dsd_opts* opts, dsd_state* state, const svc_monitor_refusal* leave) {
    svc_monitor_refusal refusal = *leave;
    refusal.kind = opts->analog_demod;
    refusal.width_hz = dsd_opts_analog_width_hz(opts);
    refusal.configured_before_hz = -1; /* the revert changed the kind, not the configured width of the one restored */
    refusal.superseded = 0;
    (void)ui_settle_refused_scan_leave(opts, state, &refusal);
}

/*
 * The front end refused the switch onto the analog monitor or onto its other kind (@p width_hz: the width of that kind
 * it refused, 0 for its default) and stayed digital, or on the kind it ran (@p kept: what it recorded keeping, for a
 * refusal where the request landed; NULL for one by the request): put the decoder back on the configured settings it
 * had before the switch, or on the ones the front end runs (ui_analog_entry_rollback(), ui_hold_reverted_analog_width()),
 * timed for the demod rate the front end runs now, under a scan row's scope as well, and say why. Returns 1 when it
 * did; 0 when no switch is armed, or the configured settings have moved on since (a later command published its own
 * profile). A later command that asks the front end for no receive profile (the cosine filter, an inversion or the input
 * monitor toggled, issue #582) has not moved them on: the decoder goes back all the same, keeping what it set, rather
 * than stay on a kind the front end does not run.
 *
 * A switch a refused scan leave puts back (@p kept carries the leave; the scan has stopped, so no scope is in force) is
 * part of that leave (issue #578): the rate a row's retune left can filter the kind restored no better than the one
 * the leave asked for, and the front end can still run the row's digital profile. The request for the kind restored
 * carries the leave on (svc_publish_symbol_profile_after_scan_leave()), so a refusal where it lands is reconciled as a
 * refused leave, and one at once is reconciled here the same way (ui_settle_leave_revert_refused_at_once()): the width
 * a monitor of that kind kept, else the kind's default, the toast saying what the monitor runs. The hold runs before
 * that request is made (a width of the kind restored changed while the switch was pending, which the rate cannot filter,
 * goes back to the one the front end runs), so the leave's rule only settles what the request, held or not, asked for.
 */
/* The EDACS addressing that goes back with @p rollback (ui_analog_entry_rollback()): the one from before the switch, or
   the one the superseded switch onto the kind the front end kept (@p kept) left. A command that set it since the
   switch stands. */
static void
ui_revert_analog_entry_addressing(dsd_state* state, const dsd_scan_settings* rollback,
                                  const svc_monitor_refusal* kept) {
    if (state->ea_mode != g_analog_entry.after_edacs.ea_mode
        || state->esk_mask != g_analog_entry.after_edacs.esk_mask) {
        return;
    }
    const ui_edacs_addressing* edacs = &g_analog_entry.before_edacs;
    if (rollback != &g_analog_entry.before && kept && dsd_analog_demod_is_valid(kept->kept_kind)) {
        edacs = &g_analog_entry.between_edacs[kept->kept_kind];
    }
    state->ea_mode = edacs->ea_mode;
    state->esk_mask = edacs->esk_mask;
}

static int
ui_revert_analog_entry(dsd_opts* opts, dsd_state* state, int width_hz, const svc_monitor_refusal* kept) {
    if (!g_analog_entry.armed) {
        return 0;
    }
    g_analog_entry.armed = 0;
    const int scoped = dsd_scan_mode_suspend(opts, state);
    dsd_scan_settings now;
    dsd_scan_settings_capture(opts, state, &now);
    /* A width set after the switch does not mean the settings moved on, and the revert keeps it. */
    const int reverted = ui_analog_entry_unmoved(&now);
    if (reverted) {
        svc_note_setting_put_back();
        const dsd_scan_settings* rollback = ui_analog_entry_rollback(kept);
        dsd_scan_settings back = *rollback;
        ui_revert_analog_entry_addressing(state, rollback, kept);
        ui_analog_entry_keep_widths(&back, &now);
        /* What such a command set since the switch stands; what the switch itself set goes back with it. */
        ui_analog_entry_keep_unpublished(&back, &now, &g_analog_entry.after);
        ui_restore_settings_keeping_row_policy(opts, state, &back, &now);
        ui_hold_reverted_analog_width(opts, state, kept);
        if (!opts->analog_only) {
            /* The snapshot timed the mode for the demod rate of its day, and the retune that got the switch refused
               can have moved that rate: timed again for the rate the front end runs now, with the profile the
               restored hunt index describes, as a change onto the mode would time it (decode_mode_republish()). The
               publish below hands the front end this timing, and a modulation lock keeps the SPS hunt from
               correcting a stale one. */
            const dsd_decode_mode_profile profile = dsd_scan_mode_effective_profile(opts, state);
            const int sps = dsd_opts_compute_sps_rate(opts, profile.symbol_rate_hz, current_demod_rate(opts, state));
            dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), profile.symbol_rate_hz);
        }
        /* The sink the restored mode writes to, as decode_mode_apply_value() opens it: a refused switch between FM and
           AM goes back to the analog monitor, which has no digital voice stream to open. */
        if (opts->analog_only) {
            (void)dsd_audio_ensure_analog_output(opts);
        } else {
            (void)dsd_audio_ensure_digital_output(opts, state);
        }
        dsd_symbol_analog_block_reset(state);
    }
    int changed = 0;
    if (scoped) {
        (void)ui_resume_scope_and_publish(opts, state, &changed, NULL, 0);
    }
    const int leave = kept && kept->scan_leave;
    int refused_at_once = 0;
    if (reverted && !scoped) {
        const dsd_decode_mode_profile profile = dsd_scan_mode_effective_profile(opts, state);
        if (leave) {
            refused_at_once = svc_publish_symbol_profile_after_scan_leave(opts, state, profile, -1) != 0;
        } else {
            (void)svc_publish_symbol_profile(opts, state, profile);
        }
        dsd_frame_sync_reset_acquisition(opts, state, !dsd_trunk_scan_owns_tuner(opts, state));
        reset_call_tracking(opts, state, 1);
    }
    if (reverted) {
        const int kind = g_analog_entry.kind;
        char why[128];
        svc_describe_analog_refusal(opts, kind, width_hz, why, sizeof why);
        ui_set_toast(state, 5, "Failed: %s -> %s",
                     dsd_decode_mode_display_name(kind == DSD_ANALOG_DEMOD_AM ? DSDCFG_MODE_AM : DSDCFG_MODE_ANALOG),
                     why);
    }
    if (refused_at_once) {
        ui_settle_leave_revert_refused_at_once(opts, state, kept);
    }
    if (reverted) {
        ui_restore_tetra_follow(opts, state);
    }
    /* A mode change off TETRA that waited for the switch finds the TETRA session back, or the settings moved on. */
    ui_analog_entry_settled(opts, state);
    return reverted;
}

/**
 * @brief Recompute symbol timing for @p mode at the live demod rate and publish it.
 *
 * Split out of apply_decode_mode_set() so the RadioReference apply can run it
 * again after it overrides the modulation: svc_publish_symbol_profile() reads
 * state->rf_mod, so a QPSK override applied after the preset needs a second
 * publish or the front end keeps the preset's demodulator and channel filter.
 */
static int
decode_mode_republish(const dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode) {
    /* The SPS hunt resumes from wherever the previous mode left it, and its next
       pass overwrites the timing computed here; the RTL front end likewise keeps
       the old mode's demodulator family and channel filter until told otherwise. */
    return ui_publish_profile_timed(opts, state, dsd_decode_mode_profile_for(mode), current_demod_rate(opts, state));
}

/*
 * Whether the front end would take the receive profile a change to @p mode publishes. An explicit NFM width, and the AM
 * width (its default included, since AM always runs its channel filter), is held to the DSP rate it will run at
 * wherever the session is (svc_check_analog_bandwidth()), under a scan row as well: the row's resume or leave requests
 * the analog profile with it, and a width the front end refused there would switch the decoder to Analog or AM only to
 * put it back (ui_revert_analog_entry()), or, for a typed row's leave, leave an analog decoder on a front end running
 * something else with nothing but a log line to say so. The unset NFM default, which no rate refuses, is asked about as
 * before (svc_check_mode_receive_profile()). @p why receives a reason for the toast when there is one beyond the front
 * end's log. @p nfm_hz and @p am_hz are the widths the mode keeps: the ones in force, or for a check made before a
 * scan leave (an RR import's preflight, issue #803) the configured ones the leave puts back.
 */
/* The unset NFM default Analog entry runs, held to the band of the IF audio input selected but stopped (issue #1027,
   svc_check_analog_bandwidth()); 0 for any other mode or input. */
static int
ui_check_mode_nfm_default(const dsd_opts* opts, const dsd_state* state, dsdneoUserDecodeMode mode, char* why,
                          size_t why_size) {
    if (mode != DSDCFG_MODE_ANALOG || opts->m17encoder == 1) {
        return 0;
    }
    return svc_check_analog_bandwidth(opts, state, DSD_ANALOG_DEMOD_FM, 0, why, why_size);
}

static int
ui_check_mode_receive_profile_widths(const dsd_opts* opts, const dsd_state* state, dsdneoUserDecodeMode mode,
                                     int nfm_hz, int am_hz, char* why, size_t why_size) {
    if (why && why_size > 0U) {
        why[0] = '\0';
    }
#ifdef USE_RADIO
    /* A running receiver's IF audio input keeps the DSP rate its start planned (issue #947): a mode that needs another
       (TETRA's) is refused before anything changes. An RR import never gets here over one (dsd_app_rr_receiver_verdict()
       refuses it). */
    if (svc_if_audio_replan_refused(opts, state, opts->rtl_dsp_bw_khz, mode == DSDCFG_MODE_TETRA, why, why_size)) {
        return -1;
    }
#endif
    /* The Analog preset selects NFM and AM the AM detector, each keeping the configured width of its kind
       (dsd_apply_decode_mode_preset()). */
    int kind = -1;
    int width_hz = 0;
    if (mode == DSDCFG_MODE_AM && opts->m17encoder != 1) {
        kind = DSD_ANALOG_DEMOD_AM;
        width_hz = am_hz;
    } else if (mode == DSDCFG_MODE_ANALOG && opts->m17encoder != 1 && nfm_hz > 0) {
        kind = DSD_ANALOG_DEMOD_FM;
        width_hz = nfm_hz;
    }
    if (kind < 0 && ui_check_mode_nfm_default(opts, state, mode, why, why_size) != 0) {
        return -1;
    }
    if (kind < 0) {
        return svc_check_mode_receive_profile_widths(opts, state, mode, nfm_hz, am_hz);
    }
#ifdef USE_RADIO
    /* A running replay the change re-plans (leaving TETRA's rate, issue #701) runs the width at the rate the request
       plans, not the one it runs. */
    const int replay_rate_hz =
        svc_replay_planned_rate_hz(opts, state, opts->rtl_dsp_bw_khz, opts->rtl_dsp_bw_source, 0, 1);
    if (replay_rate_hz > 0) {
        return svc_check_analog_bandwidth_at_rate(kind, width_hz, replay_rate_hz, why, why_size);
    }
#endif
    return svc_check_analog_bandwidth(opts, state, kind, width_hz, why, why_size);
}

static int
ui_check_mode_receive_profile(const dsd_opts* opts, const dsd_state* state, dsdneoUserDecodeMode mode, char* why,
                              size_t why_size) {
    return ui_check_mode_receive_profile_widths(opts, state, mode, opts->analog_nfm_bandwidth_hz,
                                                opts->analog_am_bandwidth_hz, why, why_size);
}

/* The analog monitor block the decoder has part-collected holds the old family's samples (a digital session collects
   its unsynced input there too, monitored or not), or on the monitor the old kind's (FM discriminator audio of an AM
   carrier, or the reverse): dropped when a mode change moved the decoder off them (@p was_analog, @p was_kind: the
   family and kind before it), so the first block the new family or kind plays does not start with them. */
static void
decode_mode_drop_old_analog_block(const dsd_opts* opts, dsd_state* state, int was_analog, int was_kind) {
    const int analog = opts->analog_only != 0;
    if (analog != was_analog || (analog && opts->analog_demod != was_kind)) {
        dsd_symbol_analog_block_reset(state);
    }
}

#ifdef USE_RADIO
/* What a mode change's replay or I/Q stream re-plan reopened at (decode_mode_replan_replay()), for its toast. */
typedef struct {
    int reopened;
    uint32_t dsp_rate_hz;
    int resampled;
    int stream; /* a fixed live stream (an I/Q stream, issue #743), which restarted at the rate, rather than a replay */
} decode_mode_replan;

/* What a mode change found (issue #701), for a refused re-plan to put every field the staged preset wrote back: the
   receive profile (dsd_scan_settings), the audio layout the session's sink was opened with and EDACS's mode and ESK
   mask, which presets also write and dsd_scan_settings leaves out, and the requested DSP bandwidth, which no preset
   sets but which the profile a refused re-plan puts back holds all the same. */
typedef struct {
    const dsd_scan_settings* settings;
    int audio_channels;
    int audio_rate;
    ui_cfg_mode_extras extras;
    int bw_khz;
    int bw_source;
} decode_mode_profile_before;

static void
decode_mode_restore_profile(dsd_opts* opts, dsd_state* state, const void* ctx) {
    const decode_mode_profile_before* before = (const decode_mode_profile_before*)ctx;
    svc_note_setting_put_back(); /* the mode the preset staged goes back (issue #1024) */
    dsd_scan_settings_restore(before->settings, opts, state);
    opts->pulse_digi_out_channels = before->audio_channels;
    opts->pulse_digi_rate_out = before->audio_rate;
    ui_cfg_restore_mode_extras(opts, state, &before->extras);
    dsd_opts_set_rtl_dsp_bw(opts, before->bw_khz, before->bw_source);
}

/*
 * A mode change during an I/Q replay (issue #701): a mode whose rate plan differs from the chain the replay runs (TETRA
 * needs a multiple of 18 kHz, and leaving it returns to the requested bandwidth's chain) reopens the replay at the new
 * chain where it stopped, before the mode publishes its profile at the new rate. A plan no chain reaches, or a start
 * that failed, puts the profile from before the preset back, the replay running as before, and fails the change with
 * the reason; a start that left no stream at all goes down the start-failure path every reopen takes
 * (ui_radio_start_failed_locked()). A raw I/Q stream re-plans the same way through a restart that reconnects (issue
 * #743, svc_fixed_stream_replan_locked()), its spec's plan asked before it stops. Returns UI_CMD_APPLY_UNHANDLED for
 * the change to go on, else its result.
 */
static int
decode_mode_replan_replay(dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode,
                          const decode_mode_profile_before* before, decode_mode_replan* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    if (!dsd_opts_input_rate_is_fixed(opts) || !state->rtl_ctx) {
        return UI_CMD_APPLY_UNHANDLED;
    }
    out->stream = dsd_opts_input_is_fixed_stream(opts);
    const int take_guard = !g_apply_cmd_guard_held;
    if (take_guard) {
        p25_sm_tick_guard_enter();
    }
    ui_radio_input input_before;
    ui_capture_radio_input(opts, state, &input_before);
    char reason[96];
    DSD_SNPRINTF(reason, sizeof reason, "the %s decoder", dsd_decode_mode_display_name(mode));
    char why[128];
    /* A fixed live stream re-plans through a restart that reconnects (issue #743): the twin of the replay's resume. */
    const int replan = out->stream
                           ? svc_fixed_stream_replan_locked(opts, state, reason, decode_mode_restore_profile, before,
                                                            &out->dsp_rate_hz, why, sizeof why)
                           : svc_rtl_replay_replan_locked(opts, state, reason, decode_mode_restore_profile, before,
                                                          &out->dsp_rate_hz, &out->resampled, why, sizeof why);
    int capture_stopped = 0;
    int refused = 0;
    if (replan == SVC_REPLAY_REPLAN_FAILED) {
        refused = ui_radio_start_failed_locked(opts, state, &input_before, why, sizeof why, &capture_stopped);
    }
    if (take_guard) {
        p25_sm_tick_guard_leave();
    }
    if (replan == SVC_REPLAY_REPLAN_KEPT) {
        return UI_CMD_APPLY_UNHANDLED;
    }
    if (replan == SVC_REPLAY_REPLAN_REOPENED) {
        out->reopened = 1;
        return UI_CMD_APPLY_UNHANDLED;
    }
    if (replan == SVC_REPLAY_REPLAN_FAILED) {
        ui_set_rollback_toast(state, refused ? "Refused: " : "Failed: ", why, capture_stopped);
        return UI_CMD_APPLY_FAILED;
    }
    /* Refused: TETRA's advice names the rate the replay keeps and that its capture resamples to no TETRA rate. */
    char brief[DSD_TETRA_RATE_ADVICE_BRIEF_MAX];
    if (mode == DSDCFG_MODE_TETRA && svc_tetra_rate_advice(opts, state, 1, brief, sizeof brief) == 1) {
        char advice[DSD_TETRA_RATE_ADVICE_MAX];
        (void)svc_tetra_rate_advice(opts, state, 0, advice, sizeof advice);
        LOG_WARN("WARNING: %s (%s).\n", advice, why);
        ui_set_toast(state, 8, "Failed: %s -> %s", dsd_decode_mode_display_name(mode), brief);
    } else {
        ui_set_toast(state, 5, "Failed: %s -> %s", dsd_decode_mode_display_name(mode), why);
    }
    return UI_CMD_APPLY_FAILED;
}
#endif

/* The toast a mode change that took posts. TETRA switched on where the DSP rate is no multiple of 18 kHz is kept, but
   decodes nothing until the rate changes, so the toast says so and the log names the fix in full
   (svc_tetra_rate_advice()). A replay the change reopened at another rate says so (issue #701). That note is also
   copied to @p note (when not NULL; "" for none), for a caller whose own toast replaces this one to carry it (an RR
   import, issue #803). */
static void
decode_mode_toast_applied(const dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode, int replay_reopened,
                          uint32_t replay_rate_hz, int replay_resampled, char* note, size_t note_size) {
    char text[DSD_TETRA_RATE_ADVICE_BRIEF_MAX];
    text[0] = '\0';
    int ttl_s = 3;
    if (replay_reopened && replay_rate_hz > 0U) {
        char rate[DSD_ANALOG_WIDTH_TEXT_MAX];
        (void)dsd_analog_width_format((int)replay_rate_hz, rate, sizeof rate);
        if (dsd_opts_input_is_fixed_stream(opts)) {
            const dsd_fixed_stream_words* words = dsd_opts_fixed_stream_words(opts);
            DSD_SNPRINTF(text, sizeof text, "%s %s at %s", words->name, words->restarted, rate);
        } else {
            DSD_SNPRINTF(text, sizeof text, "replay %s %s", replay_resampled ? "resampled to" : "runs at", rate);
        }
        ttl_s = 5;
    } else if (mode == DSDCFG_MODE_TETRA && svc_tetra_rate_advice(opts, state, 1, text, sizeof text) == 1) {
        char advice[DSD_TETRA_RATE_ADVICE_MAX];
        (void)svc_tetra_rate_advice(opts, state, 0, advice, sizeof advice);
        LOG_WARN("WARNING: %s.\n", advice);
        ttl_s = 8;
    }
    if (note && note_size > 0U) {
        DSD_SNPRINTF(note, note_size, "%s", text);
    }
    if (text[0] != '\0') {
        ui_set_toast(state, ttl_s, "Decoding %s: %s", dsd_decode_mode_display_name(mode), text);
    } else {
        ui_set_toast(state, ttl_s, "Decoding %s", dsd_decode_mode_display_name(mode));
    }
}

/* The analog default squelch (issue #899) follows what the session runs now, when @p changed: a command's decode switch,
   input change, scan leave or explicit edit, or a receive request the front end refused. The receiver's gate is
   written then, or when one is due (dsd_engine_receiver_gate_settle()); an idle drain, nothing changed and nothing
   due, runs no default policy and reads, resolves and writes nothing on a digital session. */
static void
ui_settle_squelch(dsd_opts* opts, const dsd_state* state, int changed) {
    if (!opts) {
        return;
    }
    if (changed) {
        (void)dsd_squelch_analog_default_sync(opts, state);
    }
    dsd_engine_receiver_gate_settle(opts, state, changed);
}

/* ui_settle_squelch() after a change: a command ran, or settings were put back. */
static void
ui_sync_analog_default_squelch(dsd_opts* opts, const dsd_state* state) {
    ui_settle_squelch(opts, state, 1);
}

/* Whether the front end takes the analog receive profile @p mode publishes (ui_check_mode_receive_profile()): 0, or
   -1 with a toast naming why not. */
static int
decode_mode_check_receive_profile(const dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode) {
    char why[128];
    if (ui_check_mode_receive_profile(opts, state, mode, why, sizeof why) == 0) {
        return 0;
    }
    if (why[0] != '\0') {
        ui_set_toast(state, 5, "Failed: %s -> %s", dsd_decode_mode_display_name(mode), why);
    } else {
        ui_set_toast(state, 4, "Failed: %s -> RTL front end refused its channel (see log)",
                     dsd_decode_mode_display_name(mode));
    }
    return -1;
}

/* Stage @p mode's CLI preset with the modulation locks released. 0, or -1 (locks put back, toast posted) for a mode
   that is not available. */
static int
decode_mode_stage_preset(dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode) {
    /* Released before the preset runs, not after. The presets skip their whole
       modulation block under mod_cli_lock (decode_mode_apply_dmr() and siblings),
       so on a session started with `-mq`/`-mg` the new protocol would keep the old
       modulation -- and svc_publish_symbol_profile() later reads state->rf_mod, so
       it would then ask the front end for that modulation's demodulator and channel
       filter at the new protocol's symbol rate, with the lock still on to stop the
       SPS hunt correcting it. Choosing a protocol here is a fresh answer to what is
       on this channel and outranks a `-m` flag from session start; this is the same
       release ui_apply_modulation() performs for the modulation control.

       Restored if the mode turns out to be unsupported, so a refused command
       changes nothing -- which is the contract the preset helper itself keeps. */
    const int mod_locks[3] = {opts->mod_cli_lock, opts->mod_p25p2_c4fm, opts->mod_p25p2_profile_lock};
    ui_stage_analog_entry(opts, state);
    opts->mod_p25p2_c4fm = 0;
    opts->mod_p25p2_profile_lock = 0;
    opts->mod_cli_lock = 0;
    /* Staged: the mode change's commit, once nothing can put the session back, leaves TETRA
       (dsd_stage_decode_mode_preset()). */
    if (dsd_stage_decode_mode_preset(mode, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) != 0) {
        opts->mod_cli_lock = mod_locks[0];
        opts->mod_p25p2_c4fm = mod_locks[1];
        opts->mod_p25p2_profile_lock = mod_locks[2];
        ui_set_toast(state, 4, "Decode mode not available");
        return -1;
    }
    return 0;
}

/* The session's sinks were opened for the mode it started in: an analog start has no digital voice stream and a
   digital one no raw monitor stream. Open whichever the new mode writes to, if it is missing. */
static void
decode_mode_ensure_output(dsd_opts* opts, const dsd_state* state) {
    if (opts->analog_only) {
        (void)dsd_audio_ensure_analog_output(opts);
    } else {
        (void)dsd_audio_ensure_digital_output(opts, state);
    }
}

/* decode_mode_apply_value_noted()'s mode change once it stands: what the session, the decoder's hunt and its calls
   carry over from the mode before (@p was_edacs_session, @p mode_before) is settled for the mode now in force. */
static void
decode_mode_settle_committed(dsd_opts* opts, dsd_state* state, int was_edacs_session, uint32_t mode_before) {
    /* A switch that makes the session an EDACS one gets the -8 override startup gives one (as the EA toggle does). */
    if (!was_edacs_session && dsd_edacs_session(opts, state)) {
        (void)dsd_edacs_session_trunked_monitor_off(opts, state);
    }
    /* Under a scan's scope too: the carrier proves again, under the mode now in force, that it is two-slot TDMA. */
    state->tdma_carrier = 0U;
    /* The decoder was hunting for a different protocol a moment ago: its
       modulation votes describe frames of the old kind, and any call open on the
       old protocol will never be closed by the new one. */
    if (!dsd_scan_mode_updating(state)) {
        dsd_frame_sync_reset_acquisition(opts, state, !dsd_trunk_scan_owns_tuner(opts, state));
        reset_call_tracking(opts, state, 1);
    }
    /* After the outgoing calls ended and froze their identity. */
    ui_commit_mode_identity(opts, state);
    ui_commit_mode_tuning(opts, state, mode_before); // what the receiver decodes with (issue #903)
}

/**
 * @brief Switch which protocols are decoded, mid-session.
 *
 * Goes through the same preset helper the CLI uses, so a mode chosen here means
 * exactly what the same mode means at startup rather than a second opinion about
 * which frame_* flags it implies.
 *
 * The CLI profile specifically, not the interactive one: only its AUTO re-enables
 * the whole frame set. The other profiles leave AUTO as a label because they run
 * against freshly defaulted options where everything is already on -- but this
 * command runs against options a previous single-protocol choice has already
 * narrowed, so "listen for everything" has to actually widen them again.
 *
 * Every preset also settles the modulation, which is why a panel offering both
 * reads modulation back from the engine rather than remembering what it asked for.
 *
 * Callers that already hold a dsdneoUserDecodeMode use this directly; it does no
 * payload decoding, so nothing has to synthesize a struct dsd_app_command to
 * reach it. @p note (may be NULL) receives what the applied toast adds after the
 * mode's name (decode_mode_toast_applied()).
 */
static int
decode_mode_apply_value_noted(dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode, char* note,
                              size_t note_size) {
    /* The presets also carry an audio layout, but the output stream was opened
       once at session start with the layout in force then (openAudioOutput()
       reads pulse_digi_out_channels/pulse_digi_rate_out and the backend fixes
       them for the life of the stream). Letting a preset change them here would
       have dsd_play_synthesized_voice() dispatch mono writes into a stereo
       stream for the rest of the session, so the session's own layout is kept.

       dmr_stereo is deliberately not in this pair, though the presets set it
       next to them. It selects two-slot decoding, not a stream shape: the DMR
       playback paths take the channel count separately and mix both slots down
       when it is 1 (playSynthesizedVoiceSS3), so a mono session that switches
       to DMR still hears both slots. Putting it back with the channel count would
       instead leave a DMR session on dmr_stereo == 0 with dmr_mono == 0, which no
       preset produces and which dmr_handle_voice() answers by running the MS
       bootstrap against BS voice and nothing at all against MS voice. */
    const int audio_channels = opts->pulse_digi_out_channels;
    const int audio_rate = opts->pulse_digi_rate_out;
#ifdef USE_RADIO
    /* A refused replay re-plan puts back everything the preset staged (decode_mode_restore_profile()). */
    decode_mode_profile_before replay_before = {&g_analog_entry_staged, audio_channels,         audio_rate, {0},
                                                opts->rtl_dsp_bw_khz,   opts->rtl_dsp_bw_source};
    ui_cfg_capture_mode_extras(opts, state, &replay_before.extras);
#endif
    const int was_analog = opts->analog_only != 0;
    const int was_analog_family = dsd_opts_is_analog_family(opts);
    const int was_kind = opts->analog_demod;
    const int was_edacs_session = dsd_edacs_session(opts, state);
    const uint32_t mode_before = ui_decode_mode_key(opts);
    /* Asked before anything changes: a front end that would refuse the analog receive profile the new mode publishes
       leaves the session in its mode, instead of an analog decoder on a front end running something else. */
    if (decode_mode_check_receive_profile(opts, state, mode) != 0) {
        return UI_CMD_APPLY_FAILED;
    }
    if (decode_mode_stage_preset(opts, state, mode) != 0) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    int replay_reopened = 0;
    uint32_t replay_rate_hz = 0U;
    int replay_resampled = 0;
#ifdef USE_RADIO
    /* A replay's rate follows the mode (issue #701): reopened at the chain the new mode plans before its profile is
       timed and published at that rate. */
    decode_mode_replan replan;
    const int replan_rc = decode_mode_replan_replay(opts, state, mode, &replay_before, &replan);
    if (replan_rc != UI_CMD_APPLY_UNHANDLED) {
        return replan_rc;
    }
    replay_reopened = replan.reopened;
    replay_rate_hz = replan.dsp_rate_hz;
    replay_resampled = replan.resampled;
#endif
    opts->pulse_digi_out_channels = audio_channels;
    opts->pulse_digi_rate_out = audio_rate;
    decode_mode_ensure_output(opts, state);
    decode_mode_drop_old_analog_block(opts, state, was_analog, was_kind);
    /* The analog default squelch (issue #899) follows the switch into the options; the switch's family request names
       the channel the decoder writes it for once it lands (svc_publish_symbol_profile()), so no block of the old family
       runs under it. A switch put back below gets the session's own again at the drain. */
    (void)dsd_squelch_analog_default_sync(opts, state);
    /* The presets write symbol timing for a 48 kHz input, and on an RTL front end
       the demod output rate is whatever the capture rate decimates to, so the
       timing has to be recomputed at the live rate or the decoder is put on the
       wrong symbol clock for the protocol it was just told to look for.

       Taken from the mode's steady-state profile rather than from the preset's
       starting timing, because the same profile decides the SPS hunt index and
       the channel filter published just below, and a mode running on one symbol
       clock with a hunt profile and a filter built for another is exactly what
       that costs. A switch onto the monitor, or between FM and AM, the front
       end refuses at once (a retune moved the demod rate since the check
       above) puts the decoder back as it was; one refused where it lands is
       put back by the next drain. */
    ui_arm_analog_entry(opts, state, was_analog_family, was_kind);
    const int put_back = decode_mode_republish(opts, state, mode) != 0
                         && ui_revert_analog_entry(opts, state, dsd_opts_analog_width_hz(opts), NULL);
    /* The mode change commits: one that stands leaves TETRA unless it is TETRA, once a switch the front end has still
       to take or refuse has settled, and one put back finds the TETRA session it left whole. */
    ui_commit_mode_change(opts, state);
    if (put_back) {
        ui_commit_mode_tuning(opts, state, mode_before); // put back: the decoders it left
        return UI_CMD_APPLY_FAILED;
    }
    decode_mode_settle_committed(opts, state, was_edacs_session, mode_before);
    decode_mode_toast_applied(opts, state, mode, replay_reopened, replay_rate_hz, replay_resampled, note, note_size);
    return UI_CMD_APPLY_COMPLETED;
}

static int
decode_mode_apply_value(dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode) {
    return decode_mode_apply_value_noted(opts, state, mode, NULL, 0U);
}

static int
apply_decode_mode_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!state || c->n < (int)sizeof(int32_t)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsdneoUserDecodeMode mode = DSDCFG_MODE_AUTO;
    const int early = decode_mode_set_early_verdict(opts, state, c, &mode);
    if (early != UI_CMD_APPLY_UNHANDLED) {
        return early;
    }
    return decode_mode_apply_value(opts, state, mode);
}

/* An import refused before its commit point: the reason in the toast and the log, nothing changed. */
static int
rr_apply_refuse(dsd_state* state, const char* why) {
    LOG_WARN("RR import not applied: %s.\n", why);
    ui_set_toast(state, 5, "Failed: RR import -> %s", why);
    return UI_CMD_APPLY_FAILED;
}

/* The session can take the import at all, and decode what it selects (dsd_app_rr_receiver_verdict(), issue #803), and
   it leaves a save that a trunk scan waiting for the next start can start with (issue #671). Same code the frontends'
   pre-check runs (dsd_app_rr_apply_block_reason()), here on the live options. */
static int
rr_apply_check_session(const dsd_opts* opts, dsd_state* state, const dsd_app_rr_apply_payload* p) {
    dsd_app_rr_receiver_facts facts;
    rr_apply_receiver_facts_fill(opts, p, p->has_group, p->has_chan, &facts);
    char why[256];
    if (dsd_app_rr_receiver_verdict(&facts, why, sizeof why) != 0) {
        return rr_apply_refuse(state, why);
    }
    if (rr_apply_next_start_refusal(opts, state, &facts, p->has_chan ? p->chan_path : NULL, why, sizeof why) != 0) {
        LOG_WARN("RR import not applied: %s.\n", why);
        why[strcspn(why, ";")] = '\0';
        ui_set_toast(state, 4, "Failed: RR import -> %s", why);
        return UI_CMD_APPLY_FAILED;
    }
    return UI_CMD_APPLY_COMPLETED;
}

/* The front end takes the receive profile the import's mode publishes (decode_mode_check_receive_profile()), asked of
   the session the import's scan leave leaves: the configured widths, not a -Y row's own. */
static int
rr_apply_check_receive_profile(const dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode) {
    char why[128];
    const int nfm_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_FM);
    const int am_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM);
    if (ui_check_mode_receive_profile_widths(opts, state, mode, nfm_hz, am_hz, why, sizeof why) == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    return rr_apply_refuse(state, why[0] != '\0' ? why : "the RTL front end refused the channel (see log)");
}

#ifdef USE_RADIO
/* Whether decode mode @p mode runs the analog monitor (dsd_opts_is_analog_family()), whose channel filter puts no
   ceiling on the rate a replay keeps (rtl_stream_replay_request::analog_family, issue #806). */
static int
cfg_mode_is_analog_family(const dsd_opts* opts, dsdneoUserDecodeMode mode) {
    return (mode == DSDCFG_MODE_ANALOG || mode == DSDCFG_MODE_AM) && opts->m17encoder != 1;
}

/* A fixed live stream, running or not, can run the mode (issue #743): the plan its start would make, from its source
   rate (a raw I/Q stream's spec). */
static int
rr_apply_check_fixed_stream(const dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode) {
    char why[192];
    if (dsd_input_dsp_stream_plan_check(opts->audio_in_dev, opts->rtl_dsp_bw_khz, mode == DSDCFG_MODE_TETRA, NULL, why,
                                        sizeof why)
        == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("%s: the %s decoder needs a rate chain this stream cannot run: %s.\n",
             dsd_opts_fixed_stream_words(opts)->name, dsd_decode_mode_display_name(mode), why);
    /* TETRA's refusal names the rate the stream keeps, as the replay's does; it fits the status line. */
    char brief[DSD_TETRA_RATE_ADVICE_BRIEF_MAX];
    if (mode == DSDCFG_MODE_TETRA && svc_tetra_rate_advice(opts, state, 1, brief, sizeof brief) == 1) {
        return rr_apply_refuse(state, brief);
    }
    return rr_apply_refuse(state, why);
}

/* A running I/Q replay can run the mode (issue #701): the re-plan the mode change makes, asked dry, so a capture no
   chain resamples to the mode's rate is refused before anything changes; a raw I/Q stream asks its spec's plan. TETRA's
   refusal names the rate the replay keeps, as the mode change's own does (decode_mode_replan_replay()). */
static int
rr_apply_check_replay(const dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode) {
    /* A stream's plan comes from its spec, so it is asked whether the stream runs or not. */
    if (dsd_opts_input_is_fixed_stream(opts)) {
        return rr_apply_check_fixed_stream(opts, state, mode);
    }
    if (!dsd_opts_input_is_iq_replay(opts) || !state->rtl_ctx) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const rtl_stream_replay_request req = {
        opts->rtl_dsp_bw_khz,
        opts->rtl_dsp_bw_source,
        mode == DSDCFG_MODE_TETRA ? 1 : 0,
        cfg_mode_is_analog_family(opts, mode),
    };
    char why[192];
    why[0] = '\0';
    if (rtl_stream_replay_replan_check_request(opts, &req, NULL, NULL, why, sizeof why) != RTL_STREAM_REPLAN_REFUSED) {
        return UI_CMD_APPLY_COMPLETED;
    }
    char brief[DSD_TETRA_RATE_ADVICE_BRIEF_MAX];
    if (mode == DSDCFG_MODE_TETRA && svc_tetra_rate_advice(opts, state, 1, brief, sizeof brief) == 1) {
        LOG_WARN("IQ replay: the TETRA decoder needs a rate chain this capture cannot run: %s.\n", why);
        return rr_apply_refuse(state, brief);
    }
    return rr_apply_refuse(state, why[0] != '\0' ? why : "this replay cannot run that mode");
}
#endif

/* Each CSV is read and has a row the import can use. */
static int
rr_apply_check_files(dsd_state* state, const dsd_app_rr_apply_payload* p) {
    dsd_csv_validation counts;
    DSD_MEMSET(&counts, 0, sizeof counts);
    if (p->has_chan && (dsd_csv_validate_chan_file(p->chan_path, &counts) != 0 || counts.accepted == 0U)) {
        ui_set_toast(state, 4, "Failed: RR import -> channel map unreadable");
        return UI_CMD_APPLY_FAILED;
    }
    DSD_MEMSET(&counts, 0, sizeof counts);
    if (p->has_group && (dsd_csv_validate_group_file(p->group_path, &counts) != 0 || counts.accepted == 0U)) {
        ui_set_toast(state, 4, "Failed: RR import -> group list unreadable");
        return UI_CMD_APPLY_FAILED;
    }
    return UI_CMD_APPLY_COMPLETED;
}

/**
 * @brief Everything that can refuse a RadioReference apply before it mutates anything: the import's commit point.
 *
 * Every deterministic check runs here, before the carrier boundary and the scan leave (issue #803): the payload's mode,
 * the receiver verdict and the next-start rule, the receive profile the mode publishes, a running replay's re-plan,
 * and each CSV. What can still fail after it (a replay reopen, a CSV gone between here and its load, a tune) is
 * reported as a partial apply, never as success.
 */
static int
rr_apply_preflight(const dsd_opts* opts, dsd_state* state, const dsd_app_rr_apply_payload* p) {
    /* <=, not <: DSDCFG_MODE_UNSET is 0 and is not a preset, so letting it through
       would run dsd_apply_decode_mode_preset() and republish a symbol profile for
       "no mode". Neither producer can emit it today; the guard is what keeps that
       true. */
    if (p->decode_mode <= (int32_t)DSDCFG_MODE_UNSET || p->decode_mode > (int32_t)DSDCFG_MODE_TETRA) {
        ui_set_toast(state, 4, "Failed: RR import -> decode mode");
        return UI_CMD_APPLY_FAILED;
    }
    const dsdneoUserDecodeMode mode = (dsdneoUserDecodeMode)p->decode_mode;
    int rc = rr_apply_check_session(opts, state, p);
    if (rc == UI_CMD_APPLY_COMPLETED) {
        rc = rr_apply_check_receive_profile(opts, state, mode);
    }
#ifdef USE_RADIO
    if (rc == UI_CMD_APPLY_COMPLETED) {
        rc = rr_apply_check_replay(opts, state, mode);
    }
#endif
    return rc == UI_CMD_APPLY_COMPLETED ? rr_apply_check_files(state, p) : rc;
}

/* decode_mode_apply_edacs_pv() resets both fields to 0, so the variant has to be
   restated after the preset. Values verified against the optarg[0] == 'h'/'H'/
   'e'/'E' branches of case 'f': in the args macro (grep state->esk_mask in
   src/runtime/cli/args.c): -fh/-fe leave 0, -fH/-fE set 0xA0. */
static void
rr_apply_edacs_variants(dsd_state* state, const dsd_app_rr_apply_payload* p, dsdneoUserDecodeMode mode) {
    if (mode != DSDCFG_MODE_EDACS_PV) {
        return;
    }
    state->ea_mode = p->edacs_ea ? 1 : 0;
    state->esk_mask = p->edacs_esk ? (unsigned short)0xA0 : (unsigned short)0;
}

/* The `-mq` block, including the two case 'm': prologue lines. mod_cli_lock is
   load-bearing: snapshot_demod_config() in src/runtime/config_user.cpp returns
   early without it, so Config->Save would emit no [demod] section at all. */
static void
rr_apply_simulcast(dsd_opts* opts, dsd_state* state, const dsd_app_rr_apply_payload* p) {
    if (!p->simulcast_qpsk) {
        return;
    }
    opts->mod_p25p2_c4fm = 0;
    opts->mod_p25p2_profile_lock = 0;
    opts->mod_c4fm = 0;
    opts->mod_qpsk = 1;
    opts->mod_gfsk = 0;
    state->rf_mod = 1;
    opts->mod_cli_lock = 1;
}

/* One automatic tuner owner at a time, mirroring ui_handle_trunk_set and
   ui_handle_scanner_toggle in src/app_control/actions/actions_trunk.c.
   opts->trunk_cli_seen is CLI provenance and is deliberately not touched -- the
   in-session action handlers do not touch it either. */
static void
rr_apply_tuner_owner(dsd_opts* opts, dsd_state* state, const dsd_app_rr_apply_payload* p) {
    if (!p) {
        return;
    }
    if (p->trunking) {
        opts->trunk_enable = 1;
        opts->scanner_mode = 0;
    } else if (p->scanner) {
        opts->scanner_mode = 1;
        opts->trunk_enable = 0;
    } else {
        opts->trunk_enable = 0;
        opts->scanner_mode = 0;
    }
    if (!p->scanner) {
        (void)svc_leave_channel_scan(opts, state);
        dsd_scan_keys_leave(state);
    }
}

enum { RR_APPLY_CHAN_FAILED = 1, RR_APPLY_GROUP_FAILED = 2 };

/* A half the import did not write CLEARS the live one rather than leaving it:
   this command re-points the session at a different system, and a stale channel
   map is not merely out of date, it resolves the new system's voice grants
   against the old system's frequencies and tunes off-system. chan_need == 2
   protocols (DMR Cap+/Con+/TIII) legitimately produce no channel map at all, so
   this is an ordinary outcome, not an edge case. services.h says the same thing
   about why the clear counterparts exist: "the previous file would otherwise
   stay live for the session". A channel map that fails to load clears the live one for the same reason (issue #900).
   Returns the halves that did not load: RR_APPLY_CHAN_FAILED and RR_APPLY_GROUP_FAILED, or 0. */
static int
rr_apply_files(dsd_opts* opts, dsd_state* state, const dsd_app_rr_apply_payload* p) {
    int failed = 0;
    if (p->has_chan) {
        if (svc_import_channel_map(opts, state, p->chan_path) != 0) {
            failed |= RR_APPLY_CHAN_FAILED;
            (void)svc_clear_channel_map(opts, state);
        }
    } else {
        (void)svc_clear_channel_map(opts, state);
    }
    if (p->has_group) {
        if (svc_import_group_list(opts, state, p->group_path, NULL) != 0) {
            failed |= RR_APPLY_GROUP_FAILED;
        }
    } else {
        (void)svc_clear_group_list(opts, state);
    }
    return failed;
}

/* What an import did and did not do after its commit point (rr_apply_preflight()), for a partial apply's toast: what
   failed, as phrases ("channel map not loaded"), and what was applied, as nouns ("mode"). */
#define RR_APPLY_OUTCOME_ITEMS 3U

typedef struct {
    const char* items[RR_APPLY_OUTCOME_ITEMS];
    size_t count;
} rr_apply_list;

typedef struct {
    rr_apply_list failed;
    rr_apply_list applied;
} rr_apply_outcome;

static void
rr_apply_list_add(rr_apply_list* list, const char* text) {
    if (list->count < RR_APPLY_OUTCOME_ITEMS) {
        list->items[list->count] = text;
        list->count++;
    }
}

/* @p list joined as a list is read: "a", "a and b", "a, b and c". */
static void
rr_apply_join(char* out, size_t out_size, const rr_apply_list* list) {
    out[0] = '\0';
    for (size_t i = 0; i < list->count && i < RR_APPLY_OUTCOME_ITEMS; i++) {
        const size_t used = strlen(out);
        const char* sep = ", ";
        if (i == 0U) {
            sep = "";
        } else if (i + 1U == list->count) {
            sep = " and ";
        }
        DSD_SNPRINTF(out + used, out_size - used, "%s%s", sep, list->items[i]);
    }
}

/* "Failed: RR import -> channel map not loaded; mode and talkgroups applied": a partial apply is never reported as
   success, and says what did take. @p category leads it ("Failed", or "Deferred; retry" when only the tune was
   deferred). */
static void
rr_apply_outcome_text(char* out, size_t out_size, const char* category, const rr_apply_outcome* outcome) {
    char failed[128];
    char applied[64];
    rr_apply_join(failed, sizeof failed, &outcome->failed);
    rr_apply_join(applied, sizeof applied, &outcome->applied);
    DSD_SNPRINTF(out, out_size, "%s: RR import -> %s; %s applied", category, failed,
                 applied[0] != '\0' ? applied : "nothing");
}

/* The files' half of an outcome: one phrase for what did not load, the rest among what was applied. */
static void
rr_apply_outcome_files(rr_apply_outcome* outcome, const dsd_app_rr_apply_payload* p, int files_failed) {
    const int chan_failed = (files_failed & RR_APPLY_CHAN_FAILED) != 0;
    const int group_failed = (files_failed & RR_APPLY_GROUP_FAILED) != 0;
    if (chan_failed && group_failed) {
        rr_apply_list_add(&outcome->failed, "channel map and talkgroups not loaded");
    } else if (chan_failed) {
        rr_apply_list_add(&outcome->failed, "channel map not loaded");
    } else if (group_failed) {
        rr_apply_list_add(&outcome->failed, "talkgroups not loaded");
    }
    if (p->has_chan && !chan_failed) {
        rr_apply_list_add(&outcome->applied, "channel map");
    }
    if (p->has_group && !group_failed) {
        rr_apply_list_add(&outcome->applied, "talkgroups");
    }
}

/* io_control_set_freq_tagged() is compiled unconditionally and dispatches rigctl
   (opts->use_rigctl == 1) and RTL (opts->audio_in_type == AUDIO_IN_RTL) itself,
   returning -1 when neither owns the tuner. 0 is applied and
   RTL_STREAM_TUNE_TIMEOUT is accepted-pending. A session that cannot retune
   (WAV, stdin, UDP, symbol file) is no failure: the preview already warned about
   it, and the import says nothing of a tune (rr_apply_tune()). It takes the payload's
   uint32_t as it is on every build (issue #671), so only 0 is no frequency. */
static int
rr_apply_tune_frequency_fits(const dsd_app_rr_apply_payload* p) {
    return p->tune_hz != 0U;
}

/* Whether the import moves the receiver to its system's channel: it carries a frequency the tuner takes, and the
   session owns a tuner (a radio input, or a connected rigctl peer). An I/Q replay retunes nothing, rigctl peer or not
   (issue #803): the capture decides the frequency, and the replay defers every live retune. */
static int
rr_apply_moves_the_receiver(const dsd_opts* opts, const dsd_app_rr_apply_payload* p) {
    return rr_apply_tune_frequency_fits(p) && dsd_opts_session_can_tune(opts, dsd_opts_rigctl_live(opts));
}

/* What the import's tune did (issue #803). */
typedef enum {
    RR_TUNE_NONE = 0, /* no tune asked, or no tuner to take one: nothing to say, as the preview warned */
    RR_TUNE_APPLIED,  /* the receiver is on the channel, or the tune was accepted with nothing to follow */
    RR_TUNE_PENDING,  /* the wait timed out: the manual-tune tracker follows it under pending_id */
    RR_TUNE_DEFERRED, /* the tuner was busy and queued nothing */
    RR_TUNE_FAILED,
} rr_apply_tune_outcome;

typedef struct {
    rr_apply_tune_outcome outcome;
    uint64_t pending_id;
    uint32_t prior_hz; /* the centre in force before the tune */
} rr_apply_tune_result;

/* The import's tune, through io_control_set_freq_tagged(). Only a request the tuner took decides where the receiver
   goes, so only that supersedes a manual tune still pending (issue #671): one applied or accepted. A refusal (an RTL
   request that failed, a rigctl refusal, an RTL input with no stream) and a deferral decide nothing, and an older
   pending tune keeps the receiver, which the controller may still land (issue #644). A timed-out request is noted
   once the import has posted its toast (rr_apply_report()). */
static rr_apply_tune_result
rr_apply_tune(dsd_opts* opts, dsd_state* state, const dsd_app_rr_apply_payload* p) {
    rr_apply_tune_result r = {RR_TUNE_NONE, 0U, opts->rtlsdr_center_freq};
    /* Before the RTL and rigctl alternatives io_control_set_freq_tagged() dispatches to: a replay's import would
       otherwise move a connected rigctl peer the replay does not hear (issue #803). */
    if (dsd_opts_input_has_fixed_tuning(opts) || !rr_apply_tune_frequency_fits(p)) {
        return r;
    }
    const int rc = svc_io_control_tune(opts, state, p->tune_hz, &r.pending_id);
    if (rc == RTL_STREAM_TUNE_DEFERRED) {
        r.outcome = RR_TUNE_DEFERRED;
        return r;
    }
    if (rc == RTL_STREAM_TUNE_TIMEOUT && r.pending_id != 0U) {
        r.outcome = RR_TUNE_PENDING;
        return r;
    }
    const int accepted = rc == RTL_STREAM_TUNE_OK || rc == RTL_STREAM_TUNE_TIMEOUT;
    if (accepted) {
        dsd_engine_manual_tune_supersede(state);
        r.outcome = RR_TUNE_APPLIED;
    } else if (rr_apply_moves_the_receiver(opts, p)) {
        r.outcome = RR_TUNE_FAILED;
    }
    return r;
}

/* The session was just re-pointed at a different system, so the old system's CC
   candidates and sync timestamps are wrong rather than merely stale. This is the
   DSD_APP_CMD_SIM_NOCAR field set WITHOUT noCarrier(): the call state is already
   ended by reset_call_tracking below, and noCarrier() would additionally unwind
   the audio path for a tune that was requested, not lost. */
static void
rr_apply_reacquire(dsd_opts* opts, dsd_state* state) {
    dsd_trunk_cc_candidates_reset(state);
    nxdn_cc_hunt_note_system_replaced(state);
    dmr_sm_note_system_replaced(dmr_sm_get_ctx(), state); // an XPT site the old system was is not the new one
    tetra_sm_forget_moves(state); // the main carriers the TETRA machine moved to were the old system's
    /* An owner the new decode mode no longer decodes proves nothing about the new system and would keep its startup
       hunt from running (P25 or DMR before an NXDN import, say). */
    if ((state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_P25 && !opts->frame_p25p1 && !opts->frame_p25p2)
        || (state->trunk_recovery_protocol == (int)DSD_TRUNK_RECOVERY_DMR && !opts->frame_dmr)) {
        state->trunk_recovery_protocol = (int)DSD_TRUNK_RECOVERY_UNKNOWN;
    }
    state->last_cc_sync_time = 0;
    state->last_vc_sync_time = 0;
    state->last_vc_sync_time_m = 0.0;
    if (!dsd_scan_mode_updating(state)) {
        dsd_frame_sync_reset_acquisition(opts, state, !dsd_trunk_scan_owns_tuner(opts, state));
        reset_call_tracking(opts, state, 1);
    }
}

/* The tuner owner an applied import names in its toast. */
static const char*
rr_apply_owner_text(const dsd_app_rr_apply_payload* p) {
    if (p->trunking) {
        return " +trunking";
    }
    return p->scanner ? " +scanner" : "";
}

/* The import's mode, after the commit point: the mode change posts its own toast when it fails (its reason: a replay
   reopen that failed, a front end that refused the profile where it landed), which is kept; one that posted none gets
   a toast saying the mode did not change. @p note receives what the mode change's applied toast added. */
static int
rr_apply_mode(dsd_opts* opts, dsd_state* state, dsdneoUserDecodeMode mode, char* note, size_t note_size) {
    state->ui_msg[0] = '\0';
    if (decode_mode_apply_value_noted(opts, state, mode, note, note_size) == UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (state->ui_msg[0] == '\0') {
        ui_set_toast(state, 5, "Failed: RR import -> %s not applied", dsd_decode_mode_display_name(mode));
    }
    return UI_CMD_APPLY_FAILED;
}

/* The tune's half of an outcome: a tune that failed or was deferred is among what failed, its phrase written to
   @p phrase, which the outcome then points at. */
static void
rr_apply_outcome_tune(rr_apply_outcome* outcome, rr_apply_tune_outcome tune, const char* mhz, char* phrase,
                      size_t phrase_size) {
    phrase[0] = '\0';
    if (tune == RR_TUNE_FAILED || tune == RR_TUNE_DEFERRED) {
        DSD_SNPRINTF(phrase, phrase_size, "tune to %s MHz %s", mhz,
                     tune == RR_TUNE_FAILED ? "failed" : "deferred (tuner busy)");
        rr_apply_list_add(&outcome->failed, phrase);
    }
}

/* The import's toast text: a partial apply's (@p category, what failed, what applied) or the applied one with the mode
   change's note or the reminder to save, then @p tune_tail ("tuning to X MHz") when the tune is still on its way. */
static void
rr_apply_toast_text(char* out, size_t out_size, const dsd_app_rr_apply_payload* p, dsdneoUserDecodeMode mode,
                    const rr_apply_outcome* outcome, const char* category, const char* note, const char* tune_tail) {
    if (outcome->failed.count != 0U) {
        rr_apply_outcome_text(out, out_size, category, outcome);
    } else {
        /* What the mode change had to say (a replay's new rate, TETRA's rate advice) outranks the reminder to save,
           which a tune still on its way takes the place of. */
        const char* tail = note;
        if (note[0] == '\0') {
            tail = tune_tail ? NULL : "save via Config menu";
        }
        DSD_SNPRINTF(out, out_size, "Applied: RR import (%s)%s%s%s", dsd_decode_mode_display_name(mode),
                     rr_apply_owner_text(p), tail ? "; " : "", tail ? tail : "");
    }
    const size_t used = strlen(out);
    if (tune_tail && used < out_size) {
        DSD_SNPRINTF(out + used, out_size - used, "; %s", tune_tail);
    }
}

/* A pending tune, noted once the import's toast naming it is up: what its late failure posts (the import's outcome
   with the tune among what failed) and what its landing posts (that toast with the tune landed). */
static void
rr_apply_note_pending_tune(dsd_state* state, const dsd_app_rr_apply_payload* p, dsdneoUserDecodeMode mode,
                           const rr_apply_tune_result* tune, int files_failed, const char* note) {
    char mhz[16];
    (void)ui_toast_mhz(p->tune_hz, mhz, sizeof mhz);
    char tune_failed[64];
    rr_apply_outcome outcome;
    DSD_MEMSET(&outcome, 0, sizeof outcome);
    rr_apply_outcome_tune(&outcome, RR_TUNE_FAILED, mhz, tune_failed, sizeof tune_failed);
    rr_apply_list_add(&outcome.applied, "mode");
    rr_apply_outcome_files(&outcome, p, files_failed);
    char failure_text[sizeof state->ui_msg];
    rr_apply_outcome_text(failure_text, sizeof failure_text, "Failed", &outcome);

    rr_apply_outcome landed;
    DSD_MEMSET(&landed, 0, sizeof landed);
    rr_apply_list_add(&landed.applied, "mode");
    rr_apply_outcome_files(&landed, p, files_failed);
    char tuned[48];
    DSD_SNPRINTF(tuned, sizeof tuned, "tuned to %s MHz", mhz);
    char landed_text[sizeof state->ui_msg];
    rr_apply_toast_text(landed_text, sizeof landed_text, p, mode, &landed, "Failed", note, tuned);
    dsd_engine_manual_tune_note_rr_import(state, tune->pending_id, p->tune_hz, tune->prior_hz, failure_text,
                                          landed_text);
}

/* The import's toast, after everything it changed, and its tune's follow-up. A tune that failed or was deferred, or a
   file that did not load, is a partial apply naming what took; otherwise the import applied. A tune still on its way
   is named in either, and noted so its outcome is reported (issue #803). */
static int
rr_apply_report(dsd_state* state, const dsd_app_rr_apply_payload* p, dsdneoUserDecodeMode mode, const char* note,
                int files_failed, const rr_apply_tune_result* tune) {
    char mhz[16];
    (void)ui_toast_mhz(p->tune_hz, mhz, sizeof mhz);
    char tune_phrase[64];
    rr_apply_outcome outcome;
    DSD_MEMSET(&outcome, 0, sizeof outcome);
    rr_apply_outcome_tune(&outcome, tune->outcome, mhz, tune_phrase, sizeof tune_phrase);
    rr_apply_list_add(&outcome.applied, "mode");
    rr_apply_outcome_files(&outcome, p, files_failed);
    const int partial = outcome.failed.count != 0U;
    const int pending = tune->outcome == RR_TUNE_PENDING;
    const int only_deferred = tune->outcome == RR_TUNE_DEFERRED && files_failed == 0;
    char tuning[48];
    DSD_SNPRINTF(tuning, sizeof tuning, "tuning to %s MHz", mhz);
    char text[sizeof state->ui_msg];
    rr_apply_toast_text(text, sizeof text, p, mode, &outcome, only_deferred ? "Deferred; retry" : "Failed", note,
                        pending ? tuning : NULL);
    if (partial) {
        LOG_WARN("%s\n", text);
    }
    /* A pending tune's toast stays up long enough for its outcome to replace it. */
    int ttl = partial ? 6 : 4;
    if (pending || note[0] != '\0') {
        ttl = 8;
    }
    ui_set_toast(state, ttl, "%s", text);
    if (pending) {
        rr_apply_note_pending_tune(state, p, mode, tune, files_failed, note);
    }
    return partial ? UI_CMD_APPLY_FAILED : UI_CMD_APPLY_COMPLETED;
}

/**
 * @brief Apply a finished RadioReference import to the live session.
 *
 * Runs decode_mode_apply_value() rather than apply_decode_mode_set(): the latter
 * short-circuits through decode_mode_set_early_verdict() whenever the session is
 * already in the target mode, which skips the preset, the SPS recompute and the
 * symbol-profile publish -- exactly what a refresh re-applying the same mode
 * needs to happen. It also avoids putting a second ~16 KB struct dsd_app_command
 * on the decoder thread's frame; the drain already holds one.
 */
static int
apply_rr_import(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || c->n < sizeof(dsd_app_rr_apply_payload)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_app_rr_apply_payload p;
    DSD_MEMCPY(&p, c->data, sizeof p);
    p.chan_path[sizeof p.chan_path - 1] = '\0';
    p.group_path[sizeof p.group_path - 1] = '\0';

    const int pre = rr_apply_preflight(opts, state, &p);
    if (pre != UI_CMD_APPLY_COMPLETED) {
        return pre;
    }
    /* The commit point: from here on the import changes the session, and what fails is reported as a partial apply. */
    const dsdneoUserDecodeMode mode = (dsdneoUserDecodeMode)p.decode_mode;
    ui_note_tuning_change(state); // the session is re-pointed at the imported system (issue #903)
    const int moves = rr_apply_moves_the_receiver(opts, &p);
    if (moves) {
        /* The import re-points the session at another system and tunes its channel: the carrier boundary runs first,
           while the calls of the system it leaves are still active, before anything below ends them
           (decode_mode_apply_value() -> reset_call_tracking()), so the followed channel's buffered audio plays under its
           talkgroup (issue #575). The import runs under the P25 SM tick guard. */
        svc_operator_carrier_boundary(opts, state, 1);
    }
    (void)svc_leave_channel_scan(opts, state);
    char note[DSD_TETRA_RATE_ADVICE_BRIEF_MAX];
    note[0] = '\0';
    if (rr_apply_mode(opts, state, mode, note, sizeof note) != UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_FAILED; // the previous mode and system stay, and so does what their network taught
    }
    if (!moves) {
        /* No tuner moves, but the system the mode change committed replaces the old one: the DMR network baseline and
           what the old network taught go, so the new system's first checked system code is no change of network. */
        dmr_t3_chan_network_changed(opts, state);
    }
    rr_apply_edacs_variants(state, &p, mode);
    if (mode == DSDCFG_MODE_EDACS_PV) {
        dsd_rxid_note_decoder_settings(opts, state); /* the EDACS addressing mode the import restated */
    }
    rr_apply_simulcast(opts, state, &p);
    opts->p25_prefer_candidates = p.p25_prefer_candidates ? (uint8_t)1 : (uint8_t)0;
    rr_apply_tuner_owner(opts, state, &p);
    const int files_failed = rr_apply_files(opts, state, &p);
    /* Unconditional, and after every write to state->rf_mod: svc_publish_symbol_profile()
       reads it, so the simulcast override needs a second publish, and a re-apply
       onto an already-matching mode needs the first one. */
    (void)decode_mode_republish(opts, state, mode);
    const rr_apply_tune_result tune = rr_apply_tune(opts, state, &p);
    rr_apply_reacquire(opts, state);
    return rr_apply_report(state, &p, mode, note, files_failed, &tune);
}

/* The UI thread never writes dsd_opts: the opts pointer a menu action receives
   alternates between the live struct and the read-only published snapshot, and
   the decoder thread republishes opts by whole-struct copy after every drained
   command. */
static int
apply_rr_account_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || c->n < sizeof(dsd_app_rr_account_payload)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_app_rr_account_payload account;
    DSD_MEMCPY(&account, c->data, sizeof account);
    account.username[sizeof account.username - 1] = '\0';
    account.app_key[sizeof account.app_key - 1] = '\0';
    DSD_SNPRINTF(opts->rr_username, sizeof opts->rr_username, "%s", account.username);
    DSD_SNPRINTF(opts->rr_app_key, sizeof opts->rr_app_key, "%s", account.app_key);
    /* Never echo either field: tools/check_secret_redaction.sh runs on every push
       and the credential policy in radioreference.h forbids it outright. */
    ui_set_toast(state, 3, "Applied: RadioReference account");
    return UI_CMD_APPLY_COMPLETED;
}

/* Delete a stored import (DSD_APP_CMD_IMPORT_DELETE). Here, on the decoder's thread, since only here it is known what
   the session uses, and nothing it is about to load can come in between. A list that is deleted under a session is made
   again by the next name it learns, with that one row and no sidecar. */
static int
apply_import_delete(const dsd_opts* opts, const dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_import_delete_payload p;
    DSD_MEMCPY(&p, c->data, sizeof p);
    p.name[sizeof p.name - 1] = '\0';
    p.group.path[sizeof p.group.path - 1] = '\0';
    p.chan.path[sizeof p.chan.path - 1] = '\0';
    char text[DSD_APP_IMPORT_DELETE_TEXT_MAX];
    int rc = -1;
    if (!opts || !state || svc_session_uses_file(opts, state, p.group.path)
        || svc_session_uses_file(opts, state, p.chan.path)) {
        /* The name cut so that the sentence fits the menu's two status rows. */
        DSD_SNPRINTF(text, sizeof text, "This session uses %.18s. Choose another system first, then delete it.",
                     p.name);
    } else {
        rc = dsd_app_import_delete(&p, text, sizeof text);
    }
    LOG_INFO("NOTICE: %s\n", text);
    /* Not the toast: the command after this one can put its own over it before a frontend has drawn a frame. */
    dsd_mutex_lock(&g_mu);
    import_delete_answer_unlocked(c, rc == 0 ? DSD_APP_IMPORT_DELETE_DONE : DSD_APP_IMPORT_DELETE_REFUSED, text);
    dsd_mutex_unlock(&g_mu);
    return ui_cmd_apply_status_from_service_rc(rc);
}

static int
apply_dmr_reset(dsd_state* state) {
    if (!state) {
        return 1;
    }
    state->dmr_rest_channel = -1;
    state->dmr_mfid = -1;
    DSD_SNPRINTF(state->dmr_branding_sub, sizeof state->dmr_branding_sub, "%s", "");
    DSD_SNPRINTF(state->dmr_branding, sizeof state->dmr_branding, "%s", "");
    DSD_SNPRINTF(state->dmr_site_parms, sizeof state->dmr_site_parms, "%s", "");
    state->nxdn_location_site_code = 0;
    state->nxdn_location_sys_code = 0;
    DSD_SNPRINTF(state->nxdn_location_category, sizeof state->nxdn_location_category, "%s", " ");
    state->nxdn_idas_system_id = 0;
    state->nxdn_idas_site_code = 0;
    state->nxdn_last_ran = -1;
    state->nxdn_ran = 0;
    dsd_nxdn_ca_reset(state);
    /* And what the received identity holds of them: the DMR trunking site, keeping the colour code the reset
       keeps, the DMR RAS evidence, and the NXDN location and IDAS site with the RAN. */
    {
        const int taken = ui_rxid_guard_enter(g_apply_cmd_guard_held);
        dsd_rxid_forget_system(state, DSD_RXID_FAMILY_DMR, 0);
        dmr_ras_reset(state);
        dsd_rxid_forget_system(state, DSD_RXID_FAMILY_NXDN, 1);
        ui_rxid_guard_leave(taken);
    }
    return 1;
}

static int
apply_cmd_trunk_controls(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    switch (c->id) {
        case DSD_APP_CMD_DMR_RESET: return apply_dmr_reset(state);
        case DSD_APP_CMD_TCP_CONNECT_AUDIO: {
            /* A copy: the switch rewrites tcp_hostname once it connects. */
            char host[sizeof opts->tcp_hostname];
            DSD_SNPRINTF(host, sizeof host, "%s", opts->tcp_hostname);
            return ui_cmd_tcp_connect_audio(opts, state, host, opts->tcp_portno);
        }
        case DSD_APP_CMD_RIGCTL_CONNECT: {
            /* The TCP input's host at the rigctl port, through the service the menu's connect takes too (issue #589).
               The toasts name the host asked for: a failed reconnect keeps the old one in rigctlhostname. Refused on an
               input with fixed tuning, as the menu's connect is. */
            if (ui_cmd_refuse_fixed_tuning(opts, state)) {
                return UI_CMD_APPLY_FAILED;
            }
            const int rc = svc_rigctl_connect(opts, state, opts->tcp_hostname, opts->rigctlportno);
            if (rc == 0) {
                dmr_sm_note_receiver_unknown(dmr_sm_get_ctx()); // the new peer's radio may be tuned elsewhere
                ui_set_toast(state, 3, "Rigctl connected: %s:%d", opts->tcp_hostname, opts->rigctlportno);
            } else {
                ui_set_toast(state, 4, "Rigctl connect failed: %s:%d", opts->tcp_hostname, opts->rigctlportno);
            }
            return ui_cmd_apply_status_from_service_rc(rc);
        }
        case DSD_APP_CMD_RETURN_CC: return apply_manual_return_to_cc(opts, state);
        case DSD_APP_CMD_TUNER_RELEASE: return apply_tuner_release(opts, state);
        case DSD_APP_CMD_DECODE_MODE_SET: return apply_decode_mode_set(opts, state, c);
        case DSD_APP_CMD_RR_APPLY_IMPORT: return apply_rr_import(opts, state, c);
        case DSD_APP_CMD_RR_ACCOUNT_SET: return apply_rr_account_set(opts, state, c);
        case DSD_APP_CMD_IMPORT_DELETE: return apply_import_delete(opts, state, c);
        case DSD_APP_CMD_SIM_NOCAR:
            if (!state) {
                return 1;
            }
            state->last_cc_sync_time = 0;
            state->last_vc_sync_time = 0;
            state->last_vc_sync_time_m = 0.0;
            noCarrier(opts, state);
            return 1;
        default: return 0;
    }
}

/* The talkgroup a Lock out of slot @p slot's call acts on (dsd_app_call_lockout_target()), or 0 with the reason in
   @p why; @p why is DSD_APP_CALL_ACTION_ENDED with no call at all. */
static uint32_t
apply_cmd_lockout_resolve_target(const dsd_state* state, uint8_t slot, int* why) {
    dsd_call_snapshot call;
    if (dsd_call_state_get(state, slot, &call) <= 0) {
        *why = DSD_APP_CALL_ACTION_ENDED;
        return 0U;
    }
    /* An EDACS call has no talkgroup lockout to apply (as Skip passes it by); another protocol's call is locked out
       whatever decoders are enabled beside it. */
    return dsd_app_call_lockout_target(&call, why);
}

static int
tg_listen_apply(dsd_state* state, uint32_t id_start, uint32_t id_end, int listen) {
    return dsd_tg_policy_set_mode(state, id_start, id_end, listen ? "A" : "B");
}

enum { TG_SAVE_RETRY_MS = 1000 };

int
dsd_app_tg_save_due(void) {
    return atomic_load(&g_tg_save_owed) != 0
           && dsd_realtime_mono_ms() >= dsd_atomic_u64_load_relaxed(&g_tg_save_next_ms);
}

static void
tg_save_note_owed(void) {
    dsd_atomic_u64_store_relaxed(&g_tg_save_next_ms, dsd_realtime_mono_ms() + TG_SAVE_RETRY_MS);
    atomic_store(&g_tg_save_owed, 1);
}

/* Says why the list in force was not saved to @p path, for the write result @p rc. Returns the toast, or NULL when
   nothing is lost: it was saved, or will be. */
static const char*
tg_save_say(dsd_state* state, const char* path, int rc) {
    static char k_refused[sizeof state->ui_msg]; /* the decoder's thread alone comes here */
    const char* refusal = NULL;
    switch (rc) {
        case 0: return NULL;
        case DSD_TG_POLICY_WRITE_OWED: tg_save_note_owed(); return NULL;
        case DSD_TG_POLICY_WRITE_INCOMPLETE:
            LOG_WARN("WARNING: Talkgroup change not saved to '%s': the group list loaded incomplete. Reload the list, "
                     "then make the change again.\n",
                     path);
            refusal = "Talkgroup change kept for this session only; group list incomplete, reload it";
            break;
        case DSD_TG_POLICY_WRITE_CHANGED:
            LOG_WARN("WARNING: Talkgroup change not saved to '%s': the file changed on disk since dsd-neo last read or "
                     "wrote it. Reload the list, then make the change again (the reload drops changes not saved).\n",
                     path);
            refusal = "Talkgroup change kept for this session only; group list changed on disk, reload it";
            break;
        case DSD_TG_POLICY_WRITE_REFUSED:
            LOG_WARN("WARNING: Talkgroup change not saved to '%s': the file is %s. Reload the list, or export it.\n",
                     path, dsd_managed_refusal());
            DSD_SNPRINTF(k_refused, sizeof k_refused, "Kept for this session only: the talkgroup list is %s",
                         dsd_managed_refusal());
            refusal = k_refused;
            break;
        case DSD_TG_POLICY_WRITE_HELD:
            refusal = "Kept for this session only: reload the talkgroup list, or export it to save its changes";
            break;
        default:
            LOG_WARN("WARNING: Talkgroup list changes could not be written to '%s'.\n", path);
            refusal = "Talkgroup change kept for this session only";
            break;
    }
    ui_set_toast(state, 4, "%s", refusal);
    return refusal;
}

/* One try to write what the session's list owes its file. What comes of it is said once; only a lock that is still busy
   leaves it owed. 1 when the change stays unsaved for good. */
static int
tg_save_make_up(dsd_state* state) {
    atomic_store(&g_tg_save_owed, 0);
    char path[sizeof(((dsd_opts*)0)->group_in_file)] = "";
    const char* owed = dsd_tg_policy_owed_path(state);
    if (owed) {
        DSD_SNPRINTF(path, sizeof path, "%s", owed);
    }
    return tg_save_say(state, path, dsd_tg_policy_save_owed(state)) != NULL;
}

/* Saves the list in force to its file. Returns the toast a refused save set (the change stays for the session), for
   a later toast of the same command to keep in view (tg_listen_release_blocked_calls()), or NULL when nothing was
   refused. */
static const char*
tg_listen_persist(const dsd_opts* opts, dsd_state* state) {
    if (dsd_scan_groups_row_active(state)) {
        return NULL;
    }
    return tg_save_say(state, opts->group_in_file, dsd_tg_policy_write_group_file(opts, state));
}

static int
tg_listen_row_is_editable(const dsd_tg_policy_entry* entry) {
    return entry->source != DSD_TG_POLICY_SOURCE_RUNTIME_ALIAS && strcmp(entry->mode, "D") != 0;
}

/* An active group call on @p target judged as its protocol admits it: every call by its target, and an NXDN Type-C call
 * whose target matches no row by its source's blocking row too (nxdn_held_call_policy_source(), as NXDN's grant and
 * held-call paths judge it). */
static int
tg_listen_evaluate_call(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call, uint32_t target,
                        dsd_tg_policy_decision* decision) {
    if (DSD_SYNC_IS_NXDN(call->protocol)) {
        const uint32_t source =
            nxdn_held_call_policy_source(opts, state, dsd_call_snapshot_transmission(call), call->ota_source_id);
        return dsd_tg_policy_evaluate_group_source_fallback(opts, state, target, source, 0, 0, decision);
    }
    return dsd_tg_policy_evaluate_group_call(opts, state, target, 0, 0, 0, decision);
}

/* Whether @p call is a P25 group call on a live patch's supergroup, judged through the patch resolver. */
static int
tg_listen_call_is_patched(const dsd_state* state, const dsd_call_snapshot* call) {
    return DSD_SYNC_IS_P25(call->protocol) && call->kind != DSD_CALL_KIND_PRIVATE_VOICE && call->ota_target_id != 0U
           && call->ota_target_id <= UINT32_MAX && dsd_p25_patch_sg_live(state, (uint32_t)call->ota_target_id);
}

/* An active group call judged as admission judges it now. A P25 call on a live patch's supergroup goes through the
 * patch resolver (the supergroup, then each current member), so a patch another listened member carries is kept;
 * a final block on the supergroup ends that resolution with the supergroup's decision. Any other call is judged on its
 * stored policy target (the member a past resolution chose) plus the supergroup's final blocks. */
static int
tg_listen_judge_call(const dsd_opts* opts, const dsd_state* state, const dsd_call_snapshot* call,
                     dsd_tg_policy_decision* decision) {
    if (tg_listen_call_is_patched(state, call)) {
        dsd_p25_patch_resolution resolution;
        if (dsd_p25_patch_resolve(opts, state, (uint32_t)call->ota_target_id, 0, 0, 0, DSD_P25_PATCH_RESOLVE_ADMIT,
                                  NULL, NULL, &resolution)
            != 0) {
            return -1;
        }
        *decision = resolution.decision;
        return 0;
    }
    const uint64_t target = call->policy_target_id ? call->policy_target_id : call->ota_target_id;
    if (!dsd_call_snapshot_target_is_known(call) || target > UINT32_MAX) {
        return -1;
    }
    if (tg_listen_evaluate_call(opts, state, call, (uint32_t)target, decision) != 0) {
        return -1;
    }
    if (call->ota_target_id <= UINT32_MAX) {
        (void)dsd_tg_policy_apply_ota_final_blocks(opts, state, (uint32_t)call->ota_target_id, (uint32_t)target, 0,
                                                   decision);
    }
    if (dsd_call_snapshot_is_edacs_all_call(call)) {
        /* Judged on group 0 without the allow list's refusal, as its admission and the audio gate judge it (issue
           #1009): a list that blocks 0 releases it and one that leaves 0 out does not. */
        dsd_tg_policy_lift_allow_list(decision);
    }
    return 0;
}

/* Only mode/allow-list denial can change as a result of a row edit. A mode row on a patch's supergroup releases it;
 * an allow-list miss there does not while a listed member carries the patch, since that is how patch-aware following
 * admits it. */
static unsigned int
tg_listen_blocked_slots(const dsd_opts* opts, const dsd_state* state) {
    unsigned int blocked = 0;
    for (unsigned int slot = 0; slot < 2U; ++slot) {
        dsd_call_snapshot call;
        if (dsd_call_state_get(state, slot, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
            || call.kind == DSD_CALL_KIND_PRIVATE_VOICE) {
            continue;
        }
        dsd_tg_policy_decision decision;
        if (tg_listen_judge_call(opts, state, &call, &decision) != 0) {
            continue;
        }
        if (decision.block_reasons & (DSD_TG_POLICY_BLOCK_MODE | DSD_TG_POLICY_BLOCK_ALLOWLIST)) {
            blocked |= 1U << slot;
        }
    }
    return blocked;
}

/* Returns the receiver to the control channel when a call in @p eligible_slots is blocked now. A failed return tune
   says so, after @p refusal (a refused save's toast, tg_listen_persist()) when the command had one, so that stays in
   view; returns UI_CMD_APPLY_FAILED then, else UI_CMD_APPLY_COMPLETED. */
static int
tg_listen_release_blocked_calls(dsd_opts* opts, dsd_state* state, unsigned int eligible_slots, const char* refusal) {
    if (!(tg_listen_blocked_slots(opts, state) & eligible_slots)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (apply_lockout_decoder_transition_locked(opts, state, p25_sm_owns_trunk(opts, state)) != UI_CMD_APPLY_FAILED) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (refusal) {
        ui_set_toast(state, 4, "%s; return-to-CC tune failed", refusal);
    } else {
        ui_set_toast(state, 4, "Talkgroup not tuned; return-to-CC tune failed");
    }
    return UI_CMD_APPLY_FAILED;
}

/* WP-D1: Every talkgroup edit checks the same pair: comparing only the generation
 * would allow a row from the previous scan target to address a different list. */
static int
tg_edit_check_version(dsd_state* state, uint64_t context, unsigned int generation) {
    // A learned alias or a session avoid since the capture moves the generation but no row the edit addresses.
    if (!dsd_tg_policy_edit_version_valid(state, context, generation)) {
        ui_set_toast(state, 3, "Talkgroup list changed: stale edit rejected");
        return UI_CMD_APPLY_FAILED;
    }
    return UI_CMD_APPLY_COMPLETED;
}

/* The row token a single-row payload carries (see dsd_app_tg_listen_payload). The pattern is copied as sent: an
 * unterminated one is refused by the policy editor, never cut. */
static dsd_tg_policy_row_key
tg_row_key(int32_t table_index, uint8_t kind, uint32_t id_start, uint32_t id_end, const char* pattern) {
    dsd_tg_policy_row_key key;
    DSD_MEMSET(&key, 0, sizeof key);
    key.table_index = table_index;
    key.kind = kind;
    key.id_start = id_start;
    key.id_end = id_end;
    DSD_MEMCPY(key.pattern, pattern, sizeof key.pattern);
    return key;
}

static int
tg_row_fields_valid(const dsd_app_tg_row_payload* p) {
    const uint32_t all = DSD_APP_TG_FIELD_LISTEN | DSD_APP_TG_FIELD_PRIORITY | DSD_APP_TG_FIELD_PREEMPT
                         | DSD_APP_TG_FIELD_NAME | DSD_APP_TG_FIELD_TAGS | DSD_APP_TG_FIELD_RECORD;
    return !(!p->fields || (p->fields & ~all)
             || ((p->fields & DSD_APP_TG_FIELD_LISTEN) && p->listen != 0 && p->listen != 1)
             || ((p->fields & DSD_APP_TG_FIELD_PREEMPT) && p->preempt != 0 && p->preempt != 1)
             || ((p->fields & DSD_APP_TG_FIELD_RECORD) && p->record > 1));
}

static int
apply_cmd_tg_row_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_tg_row_payload p;
    DSD_MEMCPY(&p, c->data, sizeof p);
    if (tg_edit_check_version(state, p.policy_context, p.policy_generation) != UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_FAILED;
    }
    if (!tg_row_fields_valid(&p)) {
        ui_set_toast(state, 3, "Invalid talkgroup fields");
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_tg_policy_entry values = {0};
    uint32_t mask = 0;
    if (p.fields & DSD_APP_TG_FIELD_LISTEN) {
        mask |= DSD_TG_POLICY_FIELD_LISTEN;
    }
    if (p.fields & DSD_APP_TG_FIELD_PRIORITY) {
        mask |= DSD_TG_POLICY_FIELD_PRIORITY;
    }
    if (p.fields & DSD_APP_TG_FIELD_PREEMPT) {
        mask |= DSD_TG_POLICY_FIELD_PREEMPT;
    }
    if (p.fields & DSD_APP_TG_FIELD_NAME) {
        mask |= DSD_TG_POLICY_FIELD_NAME;
    }
    if (p.fields & DSD_APP_TG_FIELD_TAGS) {
        mask |= DSD_TG_POLICY_FIELD_TAGS;
    }
    if (p.fields & DSD_APP_TG_FIELD_RECORD) {
        mask |= DSD_TG_POLICY_FIELD_RECORD; /* the policy applies it after a mode change in this edit */
    }
    DSD_SNPRINTF(values.mode, sizeof values.mode, "%s", p.listen ? "A" : "B");
    values.priority = p.priority;
    values.preempt = (uint8_t)p.preempt;
    values.record = p.record;
    DSD_MEMCPY(values.name, p.name, sizeof values.name);
    DSD_MEMCPY(values.tags, p.tags, sizeof values.tags);
    const unsigned int eligible_slots = ~tg_listen_blocked_slots(opts, state);
    const dsd_tg_policy_row_key key = tg_row_key(p.table_index, p.kind, p.id_start, p.id_end, p.pattern);
    const int rc = dsd_tg_policy_set_fields_key(state, p.policy_context, p.policy_generation, &key, &values, mask);
    if (rc != 0) {
        ui_set_toast(state, 3, "%s",
                     rc == 1 && p.table_index >= 0 ? "Talkgroup list changed: the row is no longer listed"
                                                   : "Talkgroup edit refused: invalid fields or alias row");
        return UI_CMD_APPLY_FAILED;
    }
    ui_set_toast(state, 3, "Applied: Talkgroup updated");
    const char* refusal = tg_listen_persist(opts, state);
    (void)tg_listen_release_blocked_calls(opts, state, eligible_slots, refusal);
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_cmd_tg_row_remove(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_tg_range_payload p;
    DSD_MEMCPY(&p, c->data, sizeof p);
    if (tg_edit_check_version(state, p.policy_context, p.policy_generation) != UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_FAILED;
    }
    const unsigned int eligible_slots = ~tg_listen_blocked_slots(opts, state);
    const dsd_tg_policy_row_key key = tg_row_key(p.table_index, p.kind, p.id_start, p.id_end, p.pattern);
    const int rc = dsd_tg_policy_remove_key(state, p.policy_context, p.policy_generation, &key);
    if (rc != 0) {
        ui_set_toast(state, 3, "%s",
                     rc == 1 && p.table_index >= 0 ? "Talkgroup list changed: the row is no longer listed"
                                                   : "Talkgroup remove refused: missing or alias row");
        return UI_CMD_APPLY_FAILED;
    }
    ui_set_toast(state, 3, "Applied: Talkgroup removed");
    const char* refusal = tg_listen_persist(opts, state);
    (void)tg_listen_release_blocked_calls(opts, state, eligible_slots, refusal);
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_cmd_tg_list_export(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    uint64_t context = 0;
    unsigned int generation = 0;
    /* Flexible member can precede tail padding; read fields without unaligned casts. */
    DSD_MEMCPY(&context, c->data + offsetof(dsd_app_tg_export_payload, policy_context), sizeof context);
    DSD_MEMCPY(&generation, c->data + offsetof(dsd_app_tg_export_payload, policy_generation), sizeof generation);
    if (tg_edit_check_version(state, context, generation) != UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_FAILED;
    }
    const char* path = (const char*)c->data + offsetof(dsd_app_tg_export_payload, path);
    const char* end = memchr(path, 0, c->n - offsetof(dsd_app_tg_export_payload, path));
    if (!opts || !end || end == path || (size_t)(end - path) >= sizeof opts->group_in_file) {
        ui_set_toast(state, 3, "Invalid export path");
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (dsd_scan_groups_row_active(state)) {
        ui_set_toast(state, 3, "Talkgroup export refused in scan-row context");
        return UI_CMD_APPLY_FAILED;
    }
    int own = 0;
    const int rc = dsd_tg_policy_export_group_file(path, state, &own);
    if (own != 0 && own != DSD_TG_POLICY_WRITE_OWED) {
        svc_note_group_list_unsaved(); // said behind the export's own answer
    }
    if (rc == DSD_TG_POLICY_WRITE_INCOMPLETE) {
        // The export would become the list's file, and the list is missing rows of the one it came from.
        ui_set_toast(state, 4, "Talkgroup export refused: group list incomplete; reload it");
        return UI_CMD_APPLY_FAILED;
    }
    if (rc == DSD_TG_POLICY_WRITE_CHANGED) {
        // Exporting over the list's own file would overwrite the edits made to it outside dsd-neo.
        LOG_WARN("WARNING: Talkgroup list not exported to '%s': the file changed on disk since dsd-neo last read or "
                 "wrote it. Reload the list, or export to another file.\n",
                 path);
        ui_set_toast(state, 4, "Talkgroup export refused: group list changed on disk; reload it");
        return UI_CMD_APPLY_FAILED;
    }
    if (rc == DSD_TG_POLICY_WRITE_REFUSED) {
        ui_set_toast(state, 4, "Talkgroup export refused: the file is %s", dsd_managed_refusal());
        return UI_CMD_APPLY_FAILED;
    }
    if (rc == DSD_TG_POLICY_WRITE_NOT_CHOSEN) {
        ui_set_toast(state, 4, "Talkgroup export refused: the file there is not the one you chose");
        return UI_CMD_APPLY_FAILED;
    }
    if (rc != 0) {
        ui_set_toast(state, 3, "Talkgroup export failed");
        return UI_CMD_APPLY_FAILED;
    }
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    ui_set_toast(state, 3, "Applied: Talkgroup list exported");
    return UI_CMD_APPLY_COMPLETED;
}

/* End WP-D1 talkgroup edit/export handlers. */

/* WP-D2: typed direct keys share CLI parsing and scan baseline ownership. */
static int
apply_cmd_key_direct(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_key_direct_payload p;
    DSD_MEMCPY(&p, c->data, sizeof p);
    dsd_key_type type;
    const char* shape;
    switch (p.key_type) {
        case DSD_APP_KEY_TYPE_BASIC:
            type = DSD_KEY_TYPE_BASIC;
            shape = "Expected decimal 0..255";
            break;
        case DSD_APP_KEY_TYPE_HEX:
            type = DSD_KEY_TYPE_HEX;
            shape = "Expected 10, 32, or 64 hex digits";
            break;
        case DSD_APP_KEY_TYPE_RC4:
            type = DSD_KEY_TYPE_RC4;
            shape = "Expected 1..16 hex digits";
            break;
        case DSD_APP_KEY_TYPE_SCRAMBLER:
            type = DSD_KEY_TYPE_SCRAMBLER;
            shape = "Expected decimal 0..32767";
            break;
        case DSD_APP_KEY_TYPE_M17_SCRAMBLER:
            type = DSD_KEY_TYPE_M17_SCRAMBLER;
            shape = "Expected a nonzero M17 seed with 2, 4, or 6 hex digits";
            break;
        case DSD_APP_KEY_TYPE_M17_AES:
            type = DSD_KEY_TYPE_M17_AES;
            shape = "Expected a nonzero M17 AES key with 32, 48, or 64 hex digits";
            break;
        default:
            DSD_SECURE_ZERO(&p, sizeof p);
            ui_set_toast(state, 3, "Invalid key type");
            return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_key_direct_result result = DSD_KEY_DIRECT_INVALID_ARGUMENT;
    if (memchr(p.value, 0, sizeof p.value)) {
        result = dsd_scan_keys_apply_direct(state, type, p.value);
        if (result == DSD_KEY_DIRECT_OK) {
            // A global edit must not change an active row's signalled KIDs or
            // loader. The common mute reset also serves unscoped direct edits.
            const int row_keyloader = state->keyloader;
            const int row_kid = state->payload_keyid;
            const int row_kid_right = state->payload_keyidR;
            char row_profile_ref[64];
            DSD_MEMCPY(row_profile_ref, state->key_profile_ref, sizeof(row_profile_ref));
            ui_cmd_reset_key_mute_state(opts, state);
            if (state->scan_keys_active_set) {
                state->keyloader = row_keyloader;
                state->payload_keyid = row_kid;
                state->payload_keyidR = row_kid_right;
                DSD_MEMCPY(state->key_profile_ref, row_profile_ref, sizeof(row_profile_ref));
            }
        }
    }
    DSD_SECURE_ZERO(&p, sizeof p);
    if (result != DSD_KEY_DIRECT_OK) {
        ui_set_toast(state, 3, "%s", shape);
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    ui_set_toast(state, 3, "Key applied");
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_cmd_force_key(dsd_state* state, const struct dsd_app_command* c) {
    int32_t mode;
    DSD_MEMCPY(&mode, c->data, sizeof mode);
    const int previous = state->M;
    if (dsd_key_apply_force(state, mode) != DSD_KEY_DIRECT_OK) {
        ui_set_toast(state, 3, "Expected force key mode 0, 1, or 2");
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (state->M != previous) {
        dsd_enc_lockout_bump_key_epoch(state);
    }
    return UI_CMD_APPLY_COMPLETED;
}

static int
parse_selection_uint(char** cursor, uint32_t* value, int final) {
    const char* at = *cursor;
    char* end = NULL;
    if (*at < '0' || *at > '9') {
        return 0;
    }
    errno = 0;
    const unsigned long long parsed = strtoull(at, &end, 10);
    if (errno || end == at || parsed > UINT32_MAX) {
        return 0;
    }
    if (final) {
        if (*end && strcmp(end, "\n") != 0 && strcmp(end, "\r\n") != 0) {
            return 0;
        }
    } else if (*end != ',') {
        return 0;
    }
    *value = (uint32_t)parsed;
    *cursor = end + (final ? 0 : 1);
    return 1;
}

/* The last field of a selection row: a pattern row's text up to the line end, empty on other rows. Its characters
 * are the policy's to judge. */
static int
parse_selection_pattern(const char* at, char* out, size_t cap) {
    const size_t n = strcspn(at, "\r\n");
    if (n >= cap || (at[n] && strcmp(at + n, "\n") != 0 && strcmp(at + n, "\r\n") != 0)) {
        return 0;
    }
    DSD_MEMCPY(out, at, n);
    out[n] = '\0';
    return 1;
}

/* The leading table_index field of a selection row (-1..INT32_MAX), with @p cursor left after its comma. */
static int
parse_selection_index(const char* line, int32_t* index_out, char** cursor) {
    char* at = NULL;
    errno = 0;
    const long long index = strtoll(line, &at, 10);
    if (errno || at == line || *at != ',' || index < -1 || index > INT32_MAX) {
        return 0;
    }
    *index_out = (int32_t)index;
    *cursor = at + 1;
    return 1;
}

/* One row: table_index,kind,start,end,pattern, or the older table_index,start,end (exact or range by its bounds). */
static int
parse_selection_line(const char* line, dsd_tg_policy_selection* entry) {
    char* at = NULL;
    size_t commas = 0;
    for (const char* c = line; *c; ++c) {
        commas += *c == ',';
    }
    int32_t index = 0;
    if ((commas != 2U && commas != 4U) || !parse_selection_index(line, &index, &at)) {
        return 0;
    }
    DSD_MEMSET(entry, 0, sizeof(*entry));
    entry->policy_index = index;
    if (commas == 2U) {
        if (!parse_selection_uint(&at, &entry->id_start, 0) || !parse_selection_uint(&at, &entry->id_end, 1)) {
            return 0;
        }
        entry->kind = entry->id_start != entry->id_end ? DSD_TG_POLICY_ROW_RANGE : DSD_TG_POLICY_ROW_EXACT;
        return 1;
    }
    uint32_t kind = 0;
    if (!parse_selection_uint(&at, &kind, 0) || kind > DSD_TG_POLICY_ROW_PATTERN
        || !parse_selection_uint(&at, &entry->id_start, 0) || !parse_selection_uint(&at, &entry->id_end, 0)) {
        return 0;
    }
    entry->kind = (uint8_t)kind;
    return parse_selection_pattern(at, entry->pattern, sizeof entry->pattern);
}

static int
read_tg_selection(FILE* file, dsd_tg_policy_selection* entries, size_t expected) {
    char line[128];
    size_t count = 0;
    while (fgets(line, sizeof(line), file)) {
        if (count >= expected || !parse_selection_line(line, &entries[count])) {
            return 0;
        }
        ++count;
    }
    return !ferror(file) && count == expected;
}

static int
apply_cmd_tg_selection(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* command) {
    dsd_app_tg_selection_payload p;
    DSD_MEMCPY(&p, command->data, sizeof(p));
    if (!p.count || p.count > 1000000U || !memchr(p.selection_path, 0, sizeof(p.selection_path))
        || (p.listening != 0 && p.listening != 1)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    FILE* file = dsd_fopen_existing_regular_file(p.selection_path, "rb");
    if (!file) {
        ui_set_toast(state, 4, "Could not read the captured talkgroup selection");
        return UI_CMD_APPLY_FAILED;
    }
    dsd_tg_policy_selection* entries = calloc(p.count, sizeof(*entries));
    if (!entries) {
        fclose(file);
        return UI_CMD_APPLY_FAILED;
    }
    const int valid = read_tg_selection(file, entries, p.count) && !dsd_exitflag_load();
    fclose(file);
    const int rc = valid ? dsd_tg_policy_set_listening_selection(state, p.policy_context, p.policy_generation, entries,
                                                                 p.count, p.listening)
                         : 1;
    free(entries);
    if (rc) {
        ui_set_toast(state, 4, "The talkgroup selection changed or could not be applied. Review it again.");
        return UI_CMD_APPLY_FAILED;
    }
    // Before the save, as every list edit does: a save that is refused replaces it with why.
    ui_set_toast(state, 4, "%u selected talkgroups %s", p.count, p.listening ? "listening" : "not tuned");
    const char* refusal = tg_listen_persist(opts, state);
    if (!p.listening) {
        (void)tg_listen_release_blocked_calls(opts, state, 3U, refusal);
    }
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_cmd_foundation(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)opts;
    switch (c->id) {
        case DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET: {
            int32_t persist = 0;
            DSD_MEMCPY(&persist, c->data, sizeof persist);
            if (persist != 0 && persist != 1) {
                return UI_CMD_APPLY_INVALID_PAYLOAD;
            }
            opts->persist_tg_lockouts = (uint8_t)persist;
            ui_set_toast(state, 3, "User TG lockouts: %s", persist ? "save to group list" : "session only");
            return UI_CMD_APPLY_COMPLETED;
        }
        case DSD_APP_CMD_TG_SESSION_AVOID_CLEAR: {
            uint64_t expected = 0;
            uint64_t current = 0;
            DSD_MEMCPY(&expected, c->data, sizeof expected);
            dsd_tg_policy_table_version(state, &current, NULL);
            if (current != expected) {
                ui_set_toast(state, 3, "Talkgroup list changed: temporary avoids were not cleared");
                return UI_CMD_APPLY_FAILED;
            }
            dsd_tg_policy_session_avoid_clear(state);
            dsd_tg_policy_call_skip_clear(state);
            ui_set_toast(state, 3, "Cleared temporary TG avoids in current list");
            return UI_CMD_APPLY_COMPLETED;
        }
        case DSD_APP_CMD_TG_ROW_SET: return apply_cmd_tg_row_set(opts, state, c);
        case DSD_APP_CMD_TG_SELECTION_SET: return apply_cmd_tg_selection(opts, state, c);
        case DSD_APP_CMD_TG_ROW_REMOVE: return apply_cmd_tg_row_remove(opts, state, c);
        case DSD_APP_CMD_TG_LIST_EXPORT: return apply_cmd_tg_list_export(opts, state, c);
        case DSD_APP_CMD_KEY_DIRECT_SET: return apply_cmd_key_direct(opts, state, c);
        case DSD_APP_CMD_DECRYPTION_APPLY: return dsd_app_apply_decryption(opts, state, c);
        case DSD_APP_CMD_FORCE_KEY_SET: return apply_cmd_force_key(state, c);
        default: return UI_CMD_APPLY_UNHANDLED;
    }
}

static int
apply_cmd_tg_listen_one(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_tg_listen_payload payload;
    DSD_MEMCPY(&payload, c->data, sizeof payload);
    if (payload.id_start > payload.id_end || payload.table_index < -1) {
        ui_set_toast(state, 3, "Invalid talkgroup range");
        return UI_CMD_APPLY_FAILED;
    }
    const int token = payload.table_index >= 0 || payload.kind == DSD_APP_TG_ROW_PATTERN;
    if ((token || payload.policy_context != 0U || payload.policy_generation != 0U)
        && tg_edit_check_version(state, payload.policy_context, payload.policy_generation) != UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_FAILED;
    }
    int rc = 0;
    if (token) {
        // The listed row the toggle was on: a duplicate or a pattern row is addressed by its token, not its bounds.
        dsd_tg_policy_entry values = {0};
        DSD_SNPRINTF(values.mode, sizeof values.mode, "%s", payload.listen ? "A" : "B");
        const dsd_tg_policy_row_key key =
            tg_row_key(payload.table_index, payload.kind, payload.id_start, payload.id_end, payload.pattern);
        rc = dsd_tg_policy_set_fields_key(state, payload.policy_context, payload.policy_generation, &key, &values,
                                          DSD_TG_POLICY_FIELD_LISTEN);
    } else {
        rc = tg_listen_apply(state, payload.id_start, payload.id_end, payload.listen);
    }
    if (rc == 1 && token) {
        ui_set_toast(state, 3, "Talkgroup list changed: the row is no longer listed");
        return UI_CMD_APPLY_FAILED;
    }
    if (rc == 1) {
        ui_set_toast(state, 3, "Range %u-%u is not on the list", (unsigned)payload.id_start, (unsigned)payload.id_end);
        return UI_CMD_APPLY_FAILED;
    }
    if (rc != 0) {
        LOG_WARN("WARNING: Could not update TG %u (rc=%d).\n", (unsigned)payload.id_start, rc);
        ui_set_toast(state, 4, "Could not update TG %u", (unsigned)payload.id_start);
        return UI_CMD_APPLY_FAILED;
    }
    const char* refusal = tg_listen_persist(opts, state);
    if (!payload.listen) {
        (void)tg_listen_release_blocked_calls(opts, state, 3U, refusal);
    }
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_cmd_tg_listen_all(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_tg_listen_all_payload payload;
    DSD_MEMCPY(&payload, c->data, sizeof payload);
    payload.tags[sizeof payload.tags - 1U] = '\0';
    size_t applied = 0;
    for (size_t i = 0; i < dsd_tg_policy_entry_count(state); ++i) {
        dsd_tg_policy_entry entry;
        if (!dsd_tg_policy_entry_at(state, i, &entry) || !tg_listen_row_is_editable(&entry)
            || (payload.tags[0] && strcmp(entry.tags, payload.tags) != 0)) {
            continue;
        }
        if (dsd_tg_policy_set_mode_at(state, i, payload.listen ? "A" : "B") == 0) {
            ++applied;
        }
    }
    ui_set_toast(state, 3, "%zu talkgroups %s", applied, payload.listen ? "listening" : "not tuned");
    const char* refusal = tg_listen_persist(opts, state);
    if (!payload.listen) {
        (void)tg_listen_release_blocked_calls(opts, state, 3U, refusal);
    }
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_cmd_tg_listen(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (c->id != DSD_APP_CMD_TG_LISTEN_SET && c->id != DSD_APP_CMD_TG_LISTEN_SET_ALL) {
        return 0;
    }
    if (!state) {
        return 1;
    }
    if (c->id == DSD_APP_CMD_TG_LISTEN_SET) {
        return apply_cmd_tg_listen_one(opts, state, c);
    }
    return apply_cmd_tg_listen_all(opts, state, c);
}

/* The lockout's toast and save; returns a refused save's toast (tg_listen_persist()), else NULL. */
static const char*
tg_lockout_report(const dsd_opts* opts, dsd_state* state, unsigned int tg) {
    const char* suffix = !opts->persist_tg_lockouts                                     ? " for this session"
                         : !opts->group_in_file[0] || dsd_scan_groups_row_active(state) ? " in current list (not saved)"
                                                                                        : "";
    ui_set_toast(state, 3, "TG %u locked out%s", tg, suffix);
    return opts->persist_tg_lockouts ? tg_listen_persist(opts, state) : NULL;
}

static void
slot_block_note_event(dsd_opts* opts, dsd_state* state, uint8_t slot, const char* text) {
    dsd_event_note_current_call(opts, state, slot == 0 ? 0U : 1U, text);
}

/* Whether @p place names a row or target. */
static int
scan_place_known(const dsd_app_scan_avoid_remove_payload* place) {
    return place->kind == DSD_APP_SCAN_AVOID_KIND_LCN || place->kind == DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN;
}

/* The live -Y row @p place, held against the receiver itself, which the options can be behind: a rigctl peer whose
   readback contradicted what it confirmed, or a radio another program tuned. On another frequency, or on none known, the
   row is not on air. */
static void
scan_place_check_receiver(const dsd_opts* opts, const dsd_state* state, dsd_app_scan_avoid_remove_payload* place) {
    if (place->kind == DSD_APP_SCAN_AVOID_KIND_LCN && (opts->use_rigctl == 1 || opts->audio_in_type == AUDIO_IN_RTL)
        && dsd_engine_receiver_frequency(opts, state) != place->frequency_hz) {
        place->kind = DSD_APP_SCAN_AVOID_KIND_UNKNOWN;
    }
}

/* Why a call action aimed at the call @p shown does not act on the one @p live names, with what it did not do. */
static void
call_action_refused_toast(dsd_state* state, const dsd_app_call_action_payload* shown,
                          const dsd_app_call_action_payload* live, const char* not_done) {
    const int slot = shown->slot + 1;
    if (shown->target == 0U) {
        ui_set_toast(state, 4, "A new call opened on slot %d: %s", slot, not_done);
        return;
    }
    const char* what = shown->private_call ? "Radio" : "TG";
    if (!dsd_app_shown_call_same_target(live, shown)) {
        ui_set_toast(state, 4, "%s %u is no longer on slot %d: %s", what, shown->target, slot, not_done);
    } else if (live->persist != shown->persist) {
        ui_set_toast(state, 4, "Save user TG lockouts was changed: %s %u %s", what, shown->target, not_done);
    } else {
        ui_set_toast(state, 4, "The channel or talkgroup list changed: %s %u %s", what, shown->target, not_done);
    }
}

/* Whether the talkgroup list in force is the one shown. The store is made at its first use, a talker alias learned on
   the call included: the list shown then had no identity yet and is this one, unless an edit has changed it since. */
static int
call_action_same_list(const dsd_state* state, const dsd_app_call_action_payload* shown,
                      const dsd_app_call_action_payload* live) {
    return live->policy_context == shown->policy_context
           || (shown->policy_context == 0U && dsd_tg_policy_edit_version_valid(state, 0U, 0U));
}

/* A Skip or Lock out that names the call its frontend showed (issue #1086), checked before anything changes: 0 to go on
   (the slot still holds that call, or the command is the plain slot form), UI_CMD_APPLY_COMPLETED when nothing the action
   acts on was shown and nothing is there, else UI_CMD_APPLY_FAILED or UI_CMD_APPLY_INVALID_PAYLOAD. */
static int
call_action_check_shown(const dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, const char* not_done) {
    dsd_app_call_action_payload shown;
    if (c->n != sizeof shown) {
        return 0;
    }
    DSD_MEMCPY(&shown, c->data, sizeof shown);
    if (shown.slot > 1U || !memchr(shown.on_air.target_id, '\0', sizeof shown.on_air.target_id)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_app_call_action_payload live;
    dsd_app_shown_call_action(opts, state, shown.slot, c->id, &live);
    scan_place_check_receiver(opts, state, &live.on_air);
    if (shown.target == 0U && live.target == 0U) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (dsd_app_shown_call_same_target(&live, &shown) && call_action_same_list(state, &shown, &live)
        && live.tuning_gen == shown.tuning_gen && live.operator_tune_gen == shown.operator_tune_gen
        && live.persist == shown.persist && dsd_app_shown_scan_same(&live.on_air, &shown.on_air)) {
        return 0;
    }
    call_action_refused_toast(state, &shown, &live, not_done);
    return UI_CMD_APPLY_FAILED;
}

/* The slot a Skip or Lock out names, in either payload form (ui_cmd_shown_action_form()). */
static uint8_t
call_action_slot(const struct dsd_app_command* c) {
    uint8_t slot = 0U;
    if (c->n == sizeof(dsd_app_call_action_payload)) {
        DSD_MEMCPY(&slot, c->data + offsetof(dsd_app_call_action_payload, slot), sizeof slot);
    } else if (c->n >= sizeof slot) {
        DSD_MEMCPY(&slot, c->data, sizeof slot);
    }
    return slot & 1U;
}

/* Said where the frontends would have said it (their Lock out is disabled with the same reason); no call, an ended one,
   and EDACS and ProVoice, whose frontends offer no lockout, stay silent. */
static void
lockout_no_target_toast(dsd_state* state, int why) {
    if (why == DSD_APP_CALL_ACTION_PRIVATE) {
        ui_set_toast(state, 4, "A private call has no talkgroup to lock out");
    } else if (why == DSD_APP_CALL_ACTION_NO_TALKGROUP) {
        ui_set_toast(state, 4, "Cannot lock out: the call has no talkgroup number");
    } else if (why == DSD_APP_CALL_ACTION_CALLSIGN) {
        ui_set_toast(state, 4, "Cannot lock out: the call is addressed by callsign");
    }
}

/* A lockout applied whose return to the control channel was refused. */
static void
lockout_return_failed(dsd_state* state, unsigned int tg, int temporary, const char* refusal) {
    LOG_WARN("WARNING: User lockout for TG %u was applied, but the return-to-CC cleanup tune was not accepted.\n", tg);
    if (refusal) { /* the refused save stays in view: the lockout holds for this session only */
        ui_set_toast(state, 4, "%s; return-to-CC tune failed", refusal);
    } else {
        ui_set_toast(state, 4, "TG %u locked out%s; return-to-CC tune failed", tg,
                     temporary ? " for this session" : "");
    }
}

static int
apply_cmd_lockout_slot(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!state) {
        return (c && c->id == DSD_APP_CMD_LOCKOUT_SLOT) ? 1 : 0;
    }
    if (c->id != DSD_APP_CMD_LOCKOUT_SLOT) {
        return 0;
    }
    const int shown_rc = call_action_check_shown(opts, state, c, "not locked out");
    if (shown_rc != 0 && shown_rc != UI_CMD_APPLY_COMPLETED) {
        return shown_rc;
    }
    const uint8_t slot = call_action_slot(c);
    int why = DSD_APP_CALL_ACTION_OK;
    int upsert_rc = 0;
    const uint32_t target = apply_cmd_lockout_resolve_target(state, slot, &why);
    if (target == 0U || shown_rc == UI_CMD_APPLY_COMPLETED) {
        /* A frontend that showed nothing to act on, a call the receive policy withholds included, acts on nothing. */
        if (target == 0U) {
            lockout_no_target_toast(state, why);
        }
        return 1;
    }
    const unsigned int tg = target;
    const int temporary = !opts->persist_tg_lockouts;
    upsert_rc = temporary ? dsd_tg_policy_session_avoid_add(state, target) : tg_listen_apply(state, target, target, 0);
    if (upsert_rc != 0) {
        LOG_WARN("WARNING: User lockout for TG %u could not be applied (rc=%d).\n", tg, upsert_rc);
        ui_set_toast(state, 4, "Could not lock out TG %u", tg);
        return UI_CMD_APPLY_FAILED;
    }

    char text[128];
    DSD_SNPRINTF(text, sizeof text, "Target: %u; has been locked out; %s.", tg,
                 temporary ? "Session Only" : "User Lock Out");
    slot_block_note_event(opts, state, slot, text);

    const char* refusal = tg_lockout_report(opts, state, tg);

    const int transition_status = apply_lockout_decoder_transition_locked(opts, state, p25_sm_owns_trunk(opts, state));
    if (transition_status == UI_CMD_APPLY_FAILED) {
        lockout_return_failed(state, tg, temporary, refusal);
    }
    return UI_CMD_APPLY_COMPLETED;
}

static int
apply_cmd_skip_slot(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (c->id != DSD_APP_CMD_SKIP_SLOT) {
        return UI_CMD_APPLY_UNHANDLED;
    }
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const int shown_rc = call_action_check_shown(opts, state, c, "not skipped");
    if (shown_rc != 0 && shown_rc != UI_CMD_APPLY_COMPLETED) {
        return shown_rc;
    }
    const uint8_t slot = call_action_slot(c);
    dsd_call_snapshot call;
    /* No call, an ended one, or an EDACS or ProVoice call (they have no call skip) is a no-op; a call with no talkgroup
       number, or one addressed by callsign, says why, as the frontends' disabled Skip does (dsd_app_call_skip_target()). */
    if (dsd_call_state_get(state, slot, &call) <= 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    int why = DSD_APP_CALL_ACTION_OK;
    const unsigned int tg = dsd_app_call_skip_target(&call, &why);
    if (tg == 0U) {
        if (why == DSD_APP_CALL_ACTION_NO_TALKGROUP) {
            ui_set_toast(state, 4, "Cannot skip: the call has no talkgroup number");
        } else if (why == DSD_APP_CALL_ACTION_CALLSIGN) {
            ui_set_toast(state, 4, "Cannot skip: the call is addressed by callsign");
        }
        return UI_CMD_APPLY_COMPLETED;
    }
    if (shown_rc == UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_COMPLETED; /* nothing to skip was shown: a call the receive policy withholds, say */
    }
    const int fallback = call.kind == DSD_CALL_KIND_PRIVATE_VOICE || !DSD_SYNC_IS_P25(call.protocol);
    const int arm_rc =
        dsd_tg_policy_call_skip_arm(state, tg, (uint32_t)call.ota_source_id, fallback, dsd_decode_now_mono_s());
    if (arm_rc != 0) {
        ui_set_toast(state, 4, "Could not skip TG %u", tg);
        return UI_CMD_APPLY_FAILED;
    }
    char text[128];
    DSD_SNPRINTF(text, sizeof text, "Target: %u; call skipped.", tg);
    slot_block_note_event(opts, state, slot, text);
    const int transition_status = apply_skip_decoder_transition_locked(opts, state, p25_sm_owns_trunk(opts, state));
    ui_set_toast(state, 3, "TG %u skipped", tg);
    if (transition_status == UI_CMD_APPLY_FAILED) {
        LOG_WARN("WARNING: TG %u was skipped, but the return-to-CC cleanup tune was not accepted.\n", tg);
        ui_set_toast(state, 4, "TG %u skipped; return-to-CC tune failed", tg);
    }
    return UI_CMD_APPLY_COMPLETED;
}

static void
apply_cmd_m17_tx_toggle(const dsd_opts* opts, dsd_state* state) {
    if (opts->m17encoder != 1) {
        return;
    }
    state->m17encoder_tx = (state->m17encoder_tx == 0) ? 1 : 0;
    if (state->m17encoder_tx == 0) {
        state->m17encoder_eot = 1;
    }
}

static void
apply_cmd_provoice_mode_toggle(dsd_opts* opts, dsd_state* state) {
    if (opts->frame_provoice != 1) {
        return;
    }
    /* The first toggle under plain Auto selects EDACS addressing (-1 -> 0), and with it an EDACS session: what session
       start gives one, the trunked UDP -8 override and the raw sink (or UDP port + 2), it gets now. */
    const int was_edacs_session = dsd_edacs_session(opts, state);
    /* The calls end before the mode changes, so their rows and recordings are named in the mode they were heard under
       (issue #1009). */
    ui_end_calls(opts, state);
    state->ea_mode = (state->ea_mode == 0) ? 1 : 0;
    if (!was_edacs_session && dsd_edacs_session(opts, state)) {
        (void)dsd_edacs_session_trunked_monitor_off(opts, state);
        (void)dsd_audio_ensure_analog_output(opts);
    }
    state->edacs_site_id = 0;
    state->edacs_lcn_count = 0;
    state->edacs_cc_lcn = 0;
    state->edacs_tuned_lcn = -1;
    state->p25_cc_freq = 0;
    state->trunk_cc_freq = 0;
    opts->trunk_is_tuned = 0;
    /* The site and control channel LCN the received identity holds were read under the other addressing mode; the
       calls ended above keep the site they ended with. */
    const int taken = ui_rxid_guard_enter(g_apply_cmd_guard_held);
    dsd_rxid_note_decoder_settings(opts, state);
    ui_rxid_guard_leave(taken);
}

static int
apply_cmd_provoice_m17(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    switch (c->id) {
        case DSD_APP_CMD_M17_TX_TOGGLE:
            if (!state) {
                return 1;
            }
            apply_cmd_m17_tx_toggle(opts, state);
            return 1;
        case DSD_APP_CMD_PROVOICE_ESK_TOGGLE:
            if (!state) {
                return 1;
            }
            if (opts->frame_provoice == 1) {
                state->esk_mask = (state->esk_mask == 0) ? 0xA0 : 0;
            }
            return 1;
        case DSD_APP_CMD_PROVOICE_MODE_TOGGLE:
            if (!state) {
                return 1;
            }
            apply_cmd_provoice_mode_toggle(opts, state);
            return 1;
        default: return 0;
    }
}

/*
 * On-the-fly scan controls (#380). Whichever scanner owns the tuner gets the command:
 * --trunk-scan hands it to the coordinator through the control hook, -Y acts on the
 * scan list here, and with neither running the command is accepted and declined with
 * a status message rather than left unhandled.
 */
static int
scan_control_tuner_present(const dsd_opts* opts) {
    return opts->use_rigctl == 1 || opts->audio_in_type == AUDIO_IN_RTL;
}

static void
apply_manual_scan_hold_toggle(dsd_state* state) {
    /* Over an entry (issue #644): one still waiting on its row's landing never holds it, and an entry hold loses its
       mark, so this toggle releases it as an ordinary hold. */
    dsd_engine_channel_scan_entry_cancel(state);
    state->lcn_scan_hold = state->lcn_scan_hold ? 0U : 1U;
    if (!state->lcn_scan_hold) {
        // The rotation left the dwell timer alone while held; give the row a full hangtime
        // now rather than hopping on the very next no-carrier pass.
        mark_cc_sync(state, 1);
        state->scan_visit_since_m = state->last_cc_sync_time_m;
        state->scan_visit_roll_seen = state->lcn_freq_roll;
        state->scan_visit_rearm_pending = 0U;
    }
    ui_set_toast(state, 3, "Scan hold %s", state->lcn_scan_hold ? "on" : "off");
}

/* `Y` while a -Y resume carries an entry still waiting on its row's tune (issue #644): the resume goes on, and lands
   with no hold, as `Y` off would leave it; the entry's hold is what `Y` toggled. A paused scan has no row on air to
   hold, so `Y` takes no ordinary hold here, and a resume with no entry is still refused as a paused scan's. */
static int
apply_scan_hold_cancels_a_resume_entry(dsd_state* state) {
    if (!state->lcn_scan_resume_pending || !dsd_engine_channel_scan_entry_pending(state)) {
        return 0;
    }
    dsd_engine_channel_scan_entry_cancel(state);
    ui_set_toast(state, 3, "%s", "Scan hold off");
    return 1;
}

/* An avoided -Y row's frequency as its avoid and put-back toasts show it (issue #672), after the row number the avoided
   channel list leads with (two rows can share a frequency): to the Hz, as every frequency is shown (issue #670), or
   "frequency unknown" for a placeholder, as the list says. A stored row is within the trunk ceiling, so a frequency
   fits the uint32_t text. */
static const char*
scan_avoid_lcn_toast_freq(uint64_t hz, char* out, size_t out_size) {
    if (hz > 0U && hz <= UINT32_MAX) {
        char mhz[16];
        DSD_SNPRINTF(out, out_size, "%s MHz", ui_toast_mhz((uint32_t)hz, mhz, sizeof mhz));
    } else {
        DSD_SNPRINTF(out, out_size, "%s", "frequency unknown");
    }
    return out;
}

/* The avoided -Y rows, exact, through the scan avoid view (issue #672 B6): lcn_avoid_count saturates at 65,535. */
static size_t
scan_avoid_lcn_total(const dsd_opts* opts, const dsd_state* state) {
    dsd_app_scan_avoid_summary summary;
    if (dsd_app_scan_avoid_summary_get(opts, state, &summary) != 0 || summary.kind != DSD_APP_SCAN_AVOID_KIND_LCN) {
        return 0U;
    }
    return summary.total;
}

/* Avoids the row the receiver is on (issue #666), not the one before the cursor: a placeholder the scan parked on, or a
   typed row whose tune failed or is still pending, moved the cursor while the receiver stayed. A row already avoided (a
   failed tune can leave the receiver on one) is left as it is, with no step (issue #672 B4). */
static void
apply_manual_scan_avoid(dsd_opts* opts, dsd_state* state) {
    /* Channels learned over the air are never scanned (issue #697), so with no channel map there is nothing to avoid. */
    if (!dsd_state_trunk_lcn_user_list_present(opts, state)) {
        ui_set_toast(state, 3, "No channel map: nothing to avoid");
        return;
    }
    const int row = dsd_engine_channel_scan_on_air_row(state);
    const long freq = row >= 0 ? *dsd_state_trunk_lcn_slot(state, row) : 0L;
    if (freq == 0) {
        ui_set_toast(state, 3, "No scan channel on air to avoid");
        return;
    }
    char mhz[32];
    (void)scan_avoid_lcn_toast_freq(freq > 0 ? (uint64_t)freq : 0U, mhz, sizeof mhz);
    if (dsd_state_trunk_lcn_avoid_get(state, (size_t)row)) {
        ui_set_toast(state, 3, "Already avoided: row %d (%s)", row + 1, mhz);
        return;
    }
    /* A row skipped at every visit for its width is not one to go to (issue #697). */
    if (dsd_engine_channel_scan_reachable_rows(opts, state) <= 1) {
        ui_set_toast(state, 3, "Cannot avoid the last usable scan channel");
        return;
    }
    if (dsd_state_trunk_lcn_avoid_set(state, (size_t)row, 1) != 0) {
        ui_set_toast(state, 3, "Failed: scan avoid out of memory");
        return;
    }
    ui_set_toast(state, 3, "Avoiding row %d (%s, %zu avoided)", row + 1, mhz, scan_avoid_lcn_total(opts, state));
    if (scan_control_tuner_present(opts)) {
        (void)apply_manual_lcn_cycle(opts, state);
    }
}

static void
apply_manual_scan_avoid_clear(const dsd_opts* opts, dsd_state* state) {
    const size_t cleared = scan_avoid_lcn_total(opts, state);
    (void)dsd_state_trunk_lcn_avoid_clear(state);
    ui_set_toast(state, 3, "Cleared %zu scan avoid%s", cleared, cleared == 1U ? "" : "s");
}

/* A scan control (hold, avoid, next, previous) asked of a paused scan, -Y or trunk scan (issue #671): the scan has no
   channel on air to act on until it resumes. The hold and the avoids stay as they were. Clear avoids and put back are
   flag edits a paused scan takes (issue #672 D3). */
static const char k_scan_paused_refusal[] = "Scan paused: resume it first";

/* Next or Previous channel with nothing to tune (issue #666): neither a radio input nor a rigctl peer
   (scan_control_tuner_present()). */
static const char k_channel_cycle_no_tuner[] = "No tuner to change channel: use a radio input or a rigctl peer";

/* A hold asked of a channel the scan is on its way off (issue #1086). */
static const char k_scan_hold_leaving[] = "The scan is leaving this channel: nothing held";

/* The toast for an op the coordinator answered. @p target names the target that was on air before the op
   (svc_trunk_scan_toast_name()). */
static void
trunk_scan_control_toast(dsd_state* state, int op, int rc, const char* target) {
    switch (op) {
        case DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE:
            if (rc >= 0) {
                ui_set_toast(state, 3, "Trunk scan hold %s", rc ? "on" : "off");
            }
            break;
        case DSD_TRUNK_SCAN_CONTROL_AVOID_ACTIVE:
            if (rc == DSD_TRUNK_SCAN_CONTROL_REFUSED) {
                ui_set_toast(state, 3, "Cannot avoid the last usable trunk scan target");
            } else if (rc == DSD_TRUNK_SCAN_CONTROL_ALREADY_AVOIDED) {
                /* The receiver fell back onto an avoided target; nothing changed (issue #672 B4). */
                ui_set_toast(state, 3, "Already avoided: target %s", target);
            } else {
                ui_set_toast(state, 3, "Avoiding target %s (%u avoided)", target,
                             (unsigned)state->trunk_scan_avoided_count);
            }
            break;
        case DSD_TRUNK_SCAN_CONTROL_AVOID_CLEAR:
            if (rc >= 0) {
                ui_set_toast(state, 3, "Cleared %d trunk scan avoid%s", rc, rc == 1 ? "" : "s");
            }
            break;
        case DSD_TRUNK_SCAN_CONTROL_ADVANCE:
        case DSD_TRUNK_SCAN_CONTROL_RETREAT:
            if (rc == DSD_TRUNK_SCAN_CONTROL_REFUSED) {
                ui_set_toast(state, 3, "Trunk scan has only one target");
            } else if (rc == 1) {
                /* Stayed: nothing else was eligible, no switch could be prepared, or every alternate failed and the
                   receiver fell back (issue #666). The coordinator does not say which, so neither does the toast. The
                   target is the one on air now, named as the avoid toasts name one (issue #672). */
                char stayed[DSD_TRUNK_SCAN_TOAST_NAME_SIZE];
                (void)svc_trunk_scan_toast_name(state->trunk_scan_active_ordinal, state->trunk_scan_active_label,
                                                state->trunk_scan_active_id, stayed, sizeof stayed);
                ui_set_toast(state, 3, "Staying on target %s", stayed);
            }
            break;
        default: break;
    }
}

/* Returns the command's status: failed for a paused scan's refusal (issue #671), completed otherwise. */
static int
apply_trunk_scan_control(dsd_opts* opts, dsd_state* state, int op) {
    char target[DSD_TRUNK_SCAN_TOAST_NAME_SIZE];
    (void)svc_trunk_scan_toast_name(state->trunk_scan_active_ordinal, state->trunk_scan_active_label,
                                    state->trunk_scan_active_id, target, sizeof target);
    const int rc = dsd_trunk_scan_hook_control(opts, state, op);
    if (rc == DSD_TRUNK_SCAN_CONTROL_BUSY) {
        ui_set_toast(state, 3, "Trunk scan busy; try again");
        return UI_CMD_APPLY_COMPLETED;
    }
    if (rc == DSD_TRUNK_SCAN_CONTROL_UNAVAILABLE) {
        ui_set_toast(state, 3, "Trunk scan is not running");
        return UI_CMD_APPLY_COMPLETED;
    }
    if (rc == DSD_TRUNK_SCAN_CONTROL_PAUSED) {
        ui_set_toast(state, 3, "%s", k_scan_paused_refusal);
        return UI_CMD_APPLY_FAILED;
    }
    if (op == DSD_TRUNK_SCAN_CONTROL_HOLD_ACTIVE) {
        ui_set_toast(state, 3, "%s", rc >= 0 ? "Trunk scan hold on" : k_scan_hold_leaving);
        return rc >= 0 ? UI_CMD_APPLY_COMPLETED : UI_CMD_APPLY_FAILED;
    }
    trunk_scan_control_toast(state, op, rc, target);
    return UI_CMD_APPLY_COMPLETED;
}

/* Put back, refused: the identity names nothing in this session's list (another session, map or row, or the other
   scanner's kind), so the frontend's list is out of date. */
static const char k_scan_avoid_remove_stale[] = "Scan list changed; nothing put back";

/* What a raw submission can carry, checked before anything indexes or narrows it (issue #672): a known kind, a
   terminated id, a row that can index, a trunk-scan session that can name one. */
static int
scan_avoid_remove_payload_valid(const dsd_app_scan_avoid_remove_payload* p) {
    if (!memchr(p->target_id, '\0', sizeof p->target_id)) {
        return 0;
    }
    if (p->kind == DSD_APP_SCAN_AVOID_KIND_LCN) {
        return p->row >= 0;
    }
    return p->kind == DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN && p->session != 0U;
}

/* A -Y row: the same instance, list, row and frequency, and still avoided; the flag alone changes (the drain's visit tick
   restarts the visit cap as it does for clear). */
static int
apply_scan_avoid_remove_lcn(const dsd_opts* opts, dsd_state* state, const dsd_app_scan_avoid_remove_payload* p) {
    const int match = dsd_app_scan_avoid_lcn_match(state, p);
    if (match == DSD_APP_SCAN_AVOID_MATCH_STALE) {
        ui_set_toast(state, 3, "%s", k_scan_avoid_remove_stale);
        return UI_CMD_APPLY_FAILED;
    }
    char mhz[32];
    (void)scan_avoid_lcn_toast_freq(p->frequency_hz, mhz, sizeof mhz);
    if (match == DSD_APP_SCAN_AVOID_MATCH_NOT_AVOIDED) {
        ui_set_toast(state, 3, "Already put back: row %d (%s)", p->row + 1, mhz);
        return UI_CMD_APPLY_FAILED;
    }
    if (dsd_state_trunk_lcn_avoid_set(state, (size_t)p->row, 0) != 0) {
        return UI_CMD_APPLY_FAILED;
    }
    ui_set_toast(state, 3, "Put back row %d (%s, %zu avoided)", p->row + 1, mhz, scan_avoid_lcn_total(opts, state));
    return UI_CMD_APPLY_COMPLETED;
}

/* A --trunk-scan target: the coordinator puts it back (dsd_trunk_scan_hook_unavoid()), paused or not. Its count is the
   coordinator's own (trunk_scan_avoided_count, which a failed list allocation leaves exact). */
static int
apply_scan_avoid_remove_trunk_scan(const dsd_opts* opts, dsd_state* state, const dsd_app_scan_avoid_remove_payload* p) {
    dsd_trunk_scan_target_name named;
    const int rc = dsd_trunk_scan_hook_unavoid(opts, state, p->session, p->target_id, &named);
    char target[DSD_TRUNK_SCAN_TOAST_NAME_SIZE];
    (void)svc_trunk_scan_toast_name(named.ordinal, named.label, p->target_id, target, sizeof target);
    switch (rc) {
        case DSD_TRUNK_SCAN_CONTROL_OK:
            ui_set_toast(state, 3, "Put back target %s (%u avoided)", target,
                         (unsigned)state->trunk_scan_avoided_count);
            return UI_CMD_APPLY_COMPLETED;
        case DSD_TRUNK_SCAN_CONTROL_NOT_AVOIDED: ui_set_toast(state, 3, "Already put back: target %s", target); break;
        case DSD_TRUNK_SCAN_CONTROL_UNAVAILABLE: ui_set_toast(state, 3, "Trunk scan is not running"); break;
        default: ui_set_toast(state, 3, "%s", k_scan_avoid_remove_stale); break;
    }
    return UI_CMD_APPLY_FAILED;
}

/* DSD_APP_CMD_SCAN_AVOID_REMOVE (issue #672): put one avoided entry back by its identity. A flag edit that never tunes,
   so a paused scan, a stopped -Y list, -T and an I/Q replay all take it; Signal search refuses it with the other
   receiver commands (command_allowed_during_search()). An LCN identity is refused while a trunk scan is configured and a
   trunk-scan identity without one. */
static int
apply_cmd_scan_avoid_remove(const dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_scan_avoid_remove_payload p;
    if (!state || c->n != sizeof p) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    DSD_MEMCPY(&p, c->data, sizeof p);
    if (!scan_avoid_remove_payload_valid(&p)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    const int trunk_scan = opts->trunk_scan_enabled == 1;
    if ((p.kind == DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN) != trunk_scan) {
        ui_set_toast(state, 3, "%s", k_scan_avoid_remove_stale);
        return UI_CMD_APPLY_FAILED;
    }
    return trunk_scan ? apply_scan_avoid_remove_trunk_scan(opts, state, &p)
                      : apply_scan_avoid_remove_lcn(opts, state, &p);
}

/* What a raw submission can carry (issue #697): a session that can name one, a list number or every list, and an on or
   off. A list past the scan's lists is the coordinator's to call stale. */
static int
scan_list_set_payload_valid(const dsd_app_scan_list_set_payload* p) {
    const int list_ok = p->list == DSD_APP_SCAN_LIST_ALL || (p->list >= 1 && p->list <= DSD_TRUNK_SCAN_MAX_LISTS);
    return p->session != 0U && list_ok && p->enabled <= 1U;
}

/* List @p list (1-based) as a toast names it: its number, and its name when it has one. */
static const char*
scan_list_toast_name(const dsd_state* state, int list, char* out, size_t out_size) {
    const char* name = state->trunk_scan_lists[list - 1].name;
    if (name[0] != '\0') {
        DSD_SNPRINTF(out, out_size, "Scan list %d (%s)", list, name);
    } else {
        DSD_SNPRINTF(out, out_size, "Scan list %d", list);
    }
    return out;
}

/* The lists the published state has on (bit N-1: list N), of the first @p count; how many into @p lists_on. */
static unsigned int
scan_lists_on_mask(const dsd_state* state, int count, int* lists_on) {
    unsigned int mask = 0U;
    *lists_on = 0;
    for (int l = 0; l < count; l++) {
        if (state->trunk_scan_lists[l].enabled) {
            mask |= 1U << l;
            (*lists_on)++;
        }
    }
    return mask;
}

/* A switch the coordinator made: what is on now, as its own log line counts it (the distinct targets in the lists that
   are on, avoided ones included: a target two of them hold counts once). */
static void
scan_list_switched_toast(dsd_state* state, int list, int enabled) {
    const int count = state->trunk_scan_list_count < DSD_TRUNK_SCAN_MAX_LISTS ? state->trunk_scan_list_count
                                                                              : DSD_TRUNK_SCAN_MAX_LISTS;
    int lists_on = 0;
    const unsigned int targets = dsd_app_scan_lists_targets_on(state, scan_lists_on_mask(state, count, &lists_on));
    const char* noun = targets == 1U ? "target" : "targets";
    if (list == DSD_APP_SCAN_LIST_ALL) {
        ui_set_toast(state, 3, "All scan lists on: %u %s", targets, noun);
        return;
    }
    char name[DSD_TRUNK_SCAN_LIST_NAME_SIZE + 24];
    ui_set_toast(state, 3, "%s %s: %d of %d lists on, %u %s", scan_list_toast_name(state, list, name, sizeof name),
                 enabled ? "on" : "off", lists_on, count, targets, noun);
}

/* The toast for a list toggle the coordinator answered, from its code alone, as every frontend shows it. */
static void
scan_list_set_toast(dsd_state* state, int code, int list, int enabled) {
    char name[DSD_TRUNK_SCAN_LIST_NAME_SIZE + 24];
    switch (code) {
        case DSD_APP_SCAN_LIST_SET_OK: scan_list_switched_toast(state, list, enabled); break;
        case DSD_APP_SCAN_LIST_SET_UNCHANGED:
            if (list == DSD_APP_SCAN_LIST_ALL) {
                ui_set_toast(state, 3, "All scan lists are on already");
            } else {
                ui_set_toast(state, 3, "%s is %s already", scan_list_toast_name(state, list, name, sizeof name),
                             enabled ? "on" : "off");
            }
            break;
        case DSD_APP_SCAN_LIST_SET_REFUSED_LAST:
            ui_set_toast(state, 3, "Nothing else to scan: switch on another list first");
            break;
        case DSD_APP_SCAN_LIST_SET_BUSY: ui_set_toast(state, 3, "Trunk scan busy; try again"); break;
        case DSD_APP_SCAN_LIST_SET_PAUSED: ui_set_toast(state, 3, "%s", k_scan_paused_refusal); break;
        case DSD_APP_SCAN_LIST_SET_STALE:
            ui_set_toast(state, 3, "%s", "Refused: the scan changed; nothing applied");
            break;
        default: ui_set_toast(state, 3, "Trunk scan is not running"); break;
    }
}

/* DSD_APP_CMD_SCAN_LIST_SET (issue #697): the coordinator switches the list (dsd_trunk_scan_hook_list_set(), which
   takes its own try of the P25 SM tick guard, so this command is not apply-guarded) and its answer goes to @p code,
   the retained result's (left as the caller set it for a payload refused here). A switch, or a list already as asked,
   completes; every refusal fails. */
static int
apply_cmd_scan_list_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, int32_t* code_out) {
    dsd_app_scan_list_set_payload p;
    if (!state || c->n != sizeof p) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    DSD_MEMCPY(&p, c->data, sizeof p);
    if (!scan_list_set_payload_valid(&p)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    /* No trunk scan runs on a fixed live stream (an I/Q stream, issue #743): the list a switch would turn on is one it
       cannot tune. */
    if (dsd_opts_input_is_fixed_stream(opts) && ui_cmd_refuse_fixed_tuning(opts, state)) {
        *code_out = DSD_APP_SCAN_LIST_SET_UNAVAILABLE;
        return UI_CMD_APPLY_FAILED;
    }
    const int code = dsd_trunk_scan_hook_list_set(opts, state, p.session, p.list, p.enabled, p.request);
    *code_out = code;
    scan_list_set_toast(state, code, p.list, p.enabled);
    return (code == DSD_APP_SCAN_LIST_SET_OK || code == DSD_APP_SCAN_LIST_SET_UNCHANGED) ? UI_CMD_APPLY_COMPLETED
                                                                                         : UI_CMD_APPLY_FAILED;
}

/* Whether a frequency entry made after the screen @p shown still waits on its channel, to hold it: a hold press made
   before it neither takes that hold back nor sets one of its own. */
static int
scan_entry_waits_since(const dsd_opts* opts, const dsd_state* state, const dsd_app_scan_action_payload* shown) {
    const int waits = opts->trunk_scan_enabled == 1 ? dsd_engine_trunk_scan_entry_pending(state)
                                                    : dsd_engine_channel_scan_entry_pending(state);
    return waits && shown->entry_seq != state->lcn_scan_entry_seq;
}

/* Whether a step or a tune moves the receiver now, one that landed but has not been settled yet included. */
static int
channel_scan_step_under_way(const dsd_state* state) {
    return dsd_engine_channel_scan_waiting(state) || dsd_engine_manual_tune_awaited() || svc_tune_in_progress();
}

/* Why there is no channel on air to hold: the receiver is on its way to one, or on none. */
static const char*
scan_hold_no_channel_text(const dsd_opts* opts, const dsd_state* state) {
    return opts->trunk_scan_enabled != 1 && channel_scan_step_under_way(state) ? k_scan_hold_leaving
                                                                               : "No scan channel on air to hold";
}

/* Whether a hold taken now would keep the -Y row on air (issue #1086): not while the scan owes it a departure or a
   commit, or has a step to another row under way, one whose tune landed but whose row has not committed included, which
   would carry the hold to that row. The trunk scan answers for itself (DSD_TRUNK_SCAN_CONTROL_HOLD_ACTIVE). */
static int
channel_scan_hold_would_keep(dsd_state* state) {
    if (channel_scan_step_under_way(state)) {
        return 0;
    }
    /* The engine answers for a hold in force, so it is asked with this one set. */
    const uint8_t held = state->lcn_scan_hold;
    state->lcn_scan_hold = 1U;
    const int keeps = dsd_engine_channel_scan_hold_keeps_row(state);
    state->lcn_scan_hold = held;
    return keeps;
}

/* @p place with a -Y row it records taken for known, whether or not the receiver was confirmed on it. */
static dsd_app_scan_avoid_remove_payload
scan_place_recorded(const dsd_app_scan_avoid_remove_payload* place) {
    dsd_app_scan_avoid_remove_payload row = *place;
    if (row.kind == DSD_APP_SCAN_AVOID_KIND_UNKNOWN && row.frequency_hz != 0U) {
        row.kind = DSD_APP_SCAN_AVOID_KIND_LCN;
    }
    return row;
}

/* Whether the press @p shown is about the channel on air now. A hold can always be let go where no one can say which
   channel it is on; a row the receiver is not confirmed on, shown or live, is still not another one. */
static int
scan_hold_is_of_shown(const dsd_app_scan_action_payload* shown, const dsd_app_scan_avoid_remove_payload* live) {
    if (shown->hold != 0U || scan_place_known(live)) {
        return dsd_app_shown_scan_same(&shown->on_air, live);
    }
    const dsd_app_scan_avoid_remove_payload row = scan_place_recorded(live);
    const dsd_app_scan_avoid_remove_payload seen = scan_place_recorded(&shown->on_air);
    return !scan_place_known(&row) || !scan_place_known(&seen) || dsd_app_shown_scan_same(&seen, &row);
}

/* A hold press that names what its frontend showed: 0 to toggle the hold, else the command's status. The hold asked for
   is set once: one that stands already stays, so a press for off never turns into a hold on another channel. A hold set
   on another channel since is not the one the press was to let go. */
static int
scan_hold_check_shown(const dsd_opts* opts, dsd_state* state, const dsd_app_scan_action_payload* shown,
                      const dsd_app_scan_avoid_remove_payload* live) {
    if (shown->hold != 0U && !scan_place_known(live)) {
        ui_set_toast(state, 3, "%s", scan_hold_no_channel_text(opts, state));
        return UI_CMD_APPLY_FAILED;
    }
    const int on_air = scan_hold_is_of_shown(shown, live);
    if (dsd_app_shown_scan_held(opts, state) == (shown->hold != 0U) && (on_air || shown->hold == 0U)) {
        ui_set_toast(state, 3, "%s hold is %s already", opts->trunk_scan_enabled == 1 ? "Trunk scan" : "Scan",
                     shown->hold ? "on" : "off");
        return UI_CMD_APPLY_COMPLETED;
    }
    if (!on_air || scan_entry_waits_since(opts, state, shown)) {
        ui_set_toast(state, 3, "%s", shown->hold ? "The scan moved on: nothing held" : "The scan moved on: hold kept");
        return UI_CMD_APPLY_FAILED;
    }
    if (shown->hold != 0U && opts->trunk_scan_enabled != 1 && !channel_scan_hold_would_keep(state)) {
        ui_set_toast(state, 3, "%s", k_scan_hold_leaving);
        return UI_CMD_APPLY_FAILED;
    }
    return 0;
}

/* A scan Hold or Avoid that names the channel its frontend showed on air (issue #1086), checked against a running scan
   before anything changes: 0 to go on, else the command's status. The plain form is not checked. */
static int
scan_action_check_shown(const dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, int op) {
    dsd_app_scan_action_payload shown;
    if (c->n != sizeof shown) {
        return 0;
    }
    DSD_MEMCPY(&shown, c->data, sizeof shown);
    dsd_app_scan_avoid_remove_payload live;
    dsd_app_shown_scan_on_air(opts, state, &live);
    scan_place_check_receiver(opts, state, &live);
    if (op == DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE) {
        return scan_hold_check_shown(opts, state, &shown, &live);
    }
    /* The avoid acts on the engine's row, which a landing not committed yet can move ahead of the row heard. */
    if (!scan_place_known(&live)) {
        ui_set_toast(state, 3, "No scan channel on air to avoid");
        return UI_CMD_APPLY_FAILED;
    }
    if (!dsd_app_shown_scan_same(&shown.on_air, &live)
        || (live.kind == DSD_APP_SCAN_AVOID_KIND_LCN && dsd_engine_channel_scan_on_air_row(state) != live.row)) {
        ui_set_toast(state, 3, "The scan moved on: nothing avoided");
        return UI_CMD_APPLY_FAILED;
    }
    return 0;
}

/* The fields of a scan Hold or Avoid's named form that the checks index or compare as text or flags. */
static int
scan_action_payload_valid(const struct dsd_app_command* c) {
    dsd_app_scan_action_payload p;
    if (c->n != sizeof p) {
        return 1;
    }
    DSD_MEMCPY(&p, c->data, sizeof p);
    return memchr(p.on_air.target_id, '\0', sizeof p.on_air.target_id) != NULL && p.hold <= 1U;
}

/* Whether a hold press may cancel the entry a paused scan's resume carries: the plain form, or one whose frontend showed
   that entry. One made before the entry is not about it. */
static int
scan_hold_press_saw_resume(const dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_scan_action_payload p;
    if (c->n != sizeof p) {
        return 1;
    }
    DSD_MEMCPY(&p, c->data, sizeof p);
    return p.entry_seq == state->lcn_scan_entry_seq;
}

/* The coordinator's op for a named hold press: a hold asked for goes to the one that refuses a target the scan is
   leaving, and never lets go of one that stands. */
static int
trunk_scan_op_for_shown(const struct dsd_app_command* c, int op) {
    dsd_app_scan_action_payload p;
    if (op != DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE || c->n != sizeof p) {
        return op;
    }
    DSD_MEMCPY(&p, c->data, sizeof p);
    return p.hold != 0U ? DSD_TRUNK_SCAN_CONTROL_HOLD_ACTIVE : op;
}

/* Hold or Avoid on the running -Y scan. */
static int
apply_channel_scan_hold_or_avoid(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, int op) {
    const int shown_rc = scan_action_check_shown(opts, state, c, op);
    if (shown_rc != 0) {
        return shown_rc;
    }
    if (op == DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE) {
        apply_manual_scan_hold_toggle(state);
    } else {
        apply_manual_scan_avoid(opts, state);
    }
    return 1;
}

/* Hold, Avoid and Clear with no trunk scan configured: the -Y scan's, or a list it left. */
static int
apply_channel_scan_control(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, int op) {
    /* Clear is a flag edit with no row on air to act on, taken whenever no trunk scan runs (issue #672 B1, D2/D3): a
       paused or stopped -Y list and -T keep their avoids, which the control-channel hunts skip. */
    if (op == DSD_TRUNK_SCAN_CONTROL_AVOID_CLEAR) {
        apply_manual_scan_avoid_clear(opts, state);
        return 1;
    }
    if (op == DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE && scan_hold_press_saw_resume(state, c)
        && apply_scan_hold_cancels_a_resume_entry(state)) {
        return 1;
    }
    if (state->lcn_scan_paused) {
        ui_set_toast(state, 3, "%s", k_scan_paused_refusal);
        return UI_CMD_APPLY_FAILED;
    }
    if (opts->scanner_mode != 1) {
        ui_set_toast(state, 3, "Not scanning: hold/avoid need -Y or --trunk-scan");
        return 1;
    }
    /* A -Y scan never starts on a fixed live stream (an I/Q stream, issue #743); were one to run, a hold released or a
       row avoided would step it to a row its receiver cannot reach. */
    if (dsd_opts_input_is_fixed_stream(opts) && ui_cmd_refuse_fixed_tuning(opts, state)) {
        return UI_CMD_APPLY_FAILED;
    }
    return apply_channel_scan_hold_or_avoid(opts, state, c, op);
}

static int
apply_cmd_scan_controls(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int op;
    switch (c->id) {
        case DSD_APP_CMD_SCAN_HOLD_TOGGLE: op = DSD_TRUNK_SCAN_CONTROL_HOLD_TOGGLE; break;
        case DSD_APP_CMD_SCAN_AVOID: op = DSD_TRUNK_SCAN_CONTROL_AVOID_ACTIVE; break;
        case DSD_APP_CMD_SCAN_AVOID_CLEAR: op = DSD_TRUNK_SCAN_CONTROL_AVOID_CLEAR; break;
        case DSD_APP_CMD_SCAN_AVOID_REMOVE: return apply_cmd_scan_avoid_remove(opts, state, c);
        default: return 0;
    }
    if (!state) {
        return 1;
    }
    if (!scan_action_payload_valid(c)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (opts->trunk_scan_enabled == 1) {
        /* A trunk scan that is not running answers for itself. */
        const int shown_rc = dsd_trunk_scan_owns_tuner(opts, state) ? scan_action_check_shown(opts, state, c, op) : 0;
        return shown_rc != 0 ? shown_rc : apply_trunk_scan_control(opts, state, trunk_scan_op_for_shown(c, op));
    }
    return apply_channel_scan_control(opts, state, c, op);
}

/* Next or Previous channel (CHANNEL_CYCLE, CHANNEL_CYCLE_PREV; issue #666): one step through the list the session
   runs, the same either way. */
static int
apply_cmd_channel_cycle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (c->id != DSD_APP_CMD_CHANNEL_CYCLE && c->id != DSD_APP_CMD_CHANNEL_CYCLE_PREV) {
        return 0;
    }
    if (!state) {
        return 1;
    }
    const int dir = c->id == DSD_APP_CMD_CHANNEL_CYCLE_PREV ? -1 : 1;
    // Every leg below is a retune the user asked for -- the next or previous target, -Y row, P25 candidate or LCN --
    // refused during an I/Q replay as a tap is (issue #575).
    if (ui_cmd_refuse_fixed_tuning(opts, state)) {
        return UI_CMD_APPLY_FAILED;
    }
    // Under --trunk-scan "next" and "previous" mean a target. Walking the parked target's own
    // LCN list here would retune under the coordinator's feet and be snapshotted as if
    // the target had moved itself.
    if (opts->trunk_scan_enabled == 1) {
        return apply_trunk_scan_control(opts, state,
                                        dir < 0 ? DSD_TRUNK_SCAN_CONTROL_RETREAT : DSD_TRUNK_SCAN_CONTROL_ADVANCE);
    }
    /* A paused -Y list's next row is the resume's to choose: a step now would tune a row with no scan running it. */
    if (state->lcn_scan_paused) {
        ui_set_toast(state, 3, "%s", k_scan_paused_refusal);
        return UI_CMD_APPLY_FAILED;
    }
    if (!scan_control_tuner_present(opts)) {
        /* Nothing here can move the receiver (issue #666): say so, and what can, rather than doing nothing. */
        ui_set_toast(state, 3, "%s", k_channel_cycle_no_tuner);
        return UI_CMD_APPLY_FAILED;
    }
    return apply_manual_channel_cycle(opts, state, dir);
}

static int
ui_cmd_handle_symcap_save(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    /* The opener arms automatic mode only for a capture whose header is on disk, and logs a failure itself; a capture
       the save closed stays what Replay last replays (issue #1023). */
    if (open_auto_symbol_out_file(opts, state) != 0) {
        ui_set_toast(state, 4, "Failed: Symbol capture save -> %s (see log)", opts->symbol_out_file);
        return UI_CMD_APPLY_FAILED;
    }
    if (state && state->event_history_s) {
        char event_str[2000] = {0};
        DSD_SNPRINTF(event_str, sizeof event_str, "DSD-neo Dibit Capture File Started: %s;", opts->symbol_out_file);
        (void)dsd_event_emit_system_notice(opts, state, 0U, event_str);
        dsd_event_sync_slot(opts, state, 0);
    }
    return UI_CMD_APPLY_COMPLETED;
}

static int
ui_cmd_handle_symcap_stop(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (opts->symbol_out_f) {
        /* The capture it closes is what Replay last replays (symbol_capture_last); the running input keeps its name
           (issue #634). */
        closeSymbolOutFile(opts, state);
        if (state && state->event_history_s) {
            char event_str[2000] = {0};
            DSD_SNPRINTF(event_str, sizeof event_str, "DSD-neo Dibit Capture File  Closed: %s;", opts->symbol_out_file);
            (void)dsd_event_emit_system_notice(opts, state, 0U, event_str);
            dsd_event_sync_slot(opts, state, 0);
        }
    }
    opts->symbol_out_file_is_auto = 0;
    return 1;
}

/* Replay last capture: the capture closed most recently this session (symbol_capture_last), replayed at symbol pace
   as Input > Switch source > Symbol file replays one (issue #634). */
static int
ui_cmd_handle_replay_last(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (opts->symbol_capture_last[0] == '\0') {
        ui_set_toast(state, 4, "Failed: no capture to replay");
        return UI_CMD_APPLY_FAILED;
    }
    if (ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    char path[sizeof opts->symbol_capture_last];
    DSD_SNPRINTF(path, sizeof path, "%s", opts->symbol_capture_last);
    p25_sm_tick_guard_enter();
    const int rc = svc_open_symbol_in(opts, state, path);
    const int result = ui_cmd_finish_input_switch(opts, state, rc, "Replay", path);
    p25_sm_tick_guard_leave();
    return result;
}

/* Per-call WAV start, stop and toggle (issue #708). A start with per-call recording on opens only a slot file that is
   missing, and fails without changing anything when one does not open (svc_enable_per_call_wav()); a stop closes a
   static WAV as one and publishes per-call files (svc_stop_wav_recording()). The toggle follows the mode, not the open
   files: per-call recording on, even with a slot whose file failed to open, stops. */
static int
ui_cmd_handle_wav_start(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    return ui_cmd_apply_status_from_service_rc(svc_enable_per_call_wav(opts, state));
}

static int
ui_cmd_handle_wav_stop(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    return ui_cmd_apply_status_from_service_rc(svc_stop_wav_recording(opts, state));
}

static int
ui_cmd_handle_wav_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (opts->dmr_stereo_wav == 1) {
        return ui_cmd_handle_wav_stop(opts, state, c);
    }
    return ui_cmd_handle_wav_start(opts, state, c);
}

/* Record only unknown talkgroups (issue #708): the talkgroup policy reads the switch on every record decision, so it
   holds from the next frame; a P25 Phase 2 call's queued frames take the new verdict before the tick guard is free
   (command_changes_call_verdict()). */
static int
ui_cmd_handle_record_unknown_only_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t on = 0;
    if (!ui_cmd_parse_i32_payload(c, &on) || (on != 0 && on != 1)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    opts->record_unknown_only = on;
    ui_set_toast(state, 3, "Applied: Record unknown talkgroups only -> %s", on ? "On" : "Off");
    return UI_CMD_APPLY_COMPLETED;
}

/* The analog pause hold (issues #756 and #667): the analog call reconciles a held call with the value on its
   next block or tick, so a change applies there (lowered below the pause so far, or turned off, it ends the call at its
   last audio). A value out of range is refused as typed, never clamped, as the CLI and INI refuse it. */
static int
ui_cmd_handle_analog_record_max_gap_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t ms = 0;
    if (!ui_cmd_parse_i32_payload(c, &ms)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (ms < 0 || ms > DSD_ANALOG_RECORD_MAX_GAP_MAX_MS) {
        ui_set_toast(state, 5, "Refused: Analog pause hold must be 0..%d ms, not %ld", DSD_ANALOG_RECORD_MAX_GAP_MAX_MS,
                     (long)ms);
        return UI_CMD_APPLY_FAILED;
    }
    opts->analog_record_max_gap_ms = (int)ms;
    if (ms > DSD_ANALOG_CARRIER_HANGOVER_MS) {
        ui_set_toast(state, 3, "Applied: Analog pause hold -> %d ms", (int)ms);
    } else {
        ui_set_toast(state, 3, "Applied: Analog pause hold -> Off");
    }
    return UI_CMD_APPLY_COMPLETED;
}

/* The NFM pre-roll (issue #668): unlike the max gap, the engine takes it here, not at its next block, and drops the
   audio it holds even for the value in force, so a change undone inside one drain (200 -> 0 -> 200) still starts the
   pre-roll afresh. A value out of range is refused as typed, never clamped, as the CLI and INI refuse it. */
static int
ui_cmd_handle_analog_record_preroll_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    int32_t ms = 0;
    if (!ui_cmd_parse_i32_payload(c, &ms)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (ms < 0 || ms > DSD_ANALOG_RECORD_PREROLL_MAX_MS) {
        ui_set_toast(state, 5, "Refused: NFM pre-roll must be 0..%d ms, not %ld", DSD_ANALOG_RECORD_PREROLL_MAX_MS,
                     (long)ms);
        return UI_CMD_APPLY_FAILED;
    }
    opts->analog_record_preroll_ms = (int)ms;
    dsd_engine_analog_call_preroll_changed(opts, state);
    if (ms > 0) {
        ui_set_toast(state, 3, "Applied: NFM pre-roll -> %d ms", (int)ms);
    } else {
        ui_set_toast(state, 3, "Applied: NFM pre-roll -> Off");
    }
    return UI_CMD_APPLY_COMPLETED;
}

/* Stop replay: a playback (a WAV or raw file, a symbol file) ends with a switch to the configured Pulse input (issue
   #634). The terminal reads its keys from stdin, so there is no switch to stdin. A Pulse input that does not open
   leaves the playback running, as any failed switch leaves the input it had. */
static int
ui_cmd_handle_stop_playback(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    if (!state) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (!svc_playback_running(opts)) {
        ui_set_toast(state, 3, "No playback to stop");
        return UI_CMD_APPLY_COMPLETED;
    }
    if (ui_input_switch_refused(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    p25_sm_tick_guard_enter();
    const int rc = svc_stop_playback(opts, state);
    const int result = ui_cmd_finish_input_switch(opts, state, rc, "Stop replay", "Pulse input");
    p25_sm_tick_guard_leave();
    return result;
}

static int
apply_cmd_capture_playback(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_SYMCAP_SAVE, ui_cmd_handle_symcap_save},
        {DSD_APP_CMD_SYMCAP_STOP, ui_cmd_handle_symcap_stop},
        {DSD_APP_CMD_REPLAY_LAST, ui_cmd_handle_replay_last},
        {DSD_APP_CMD_WAV_START, ui_cmd_handle_wav_start},
        {DSD_APP_CMD_WAV_STOP, ui_cmd_handle_wav_stop},
        {DSD_APP_CMD_WAV_TOGGLE, ui_cmd_handle_wav_toggle},
        {DSD_APP_CMD_STOP_PLAYBACK, ui_cmd_handle_stop_playback},
        {DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET, ui_cmd_handle_record_unknown_only_set},
        {DSD_APP_CMD_ANALOG_RECORD_MAX_GAP_SET, ui_cmd_handle_analog_record_max_gap_set},
        {DSD_APP_CMD_ANALOG_RECORD_PREROLL_SET, ui_cmd_handle_analog_record_preroll_set},
    };
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

static int
ui_cmd_handle_lcw_retune_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    svc_toggle_lcw_retune(opts);
    return 1;
}

static int
ui_cmd_handle_p25_cc_cand_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    opts->p25_prefer_candidates = opts->p25_prefer_candidates ? 0 : 1;
    return 1;
}

static int
ui_cmd_handle_reverse_mute_toggle(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)state;
    (void)c;
    svc_toggle_reverse_mute(opts);
    return 1;
}

/* The runtime config the menu re-parsed on its thread reaches the decoder's options here, on the decoder thread, which
   owns them. */
static int
ui_cmd_handle_runtime_config_apply(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)c;
    dsd_apply_runtime_config_to_opts(dsd_neo_get_config(), opts, state);
    return UI_CMD_APPLY_COMPLETED;
}

static int
ui_cmd_handle_config_metadata_set(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    (void)opts;
    if (!state || !c || c->n < sizeof(dsd_app_config_metadata_payload)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    dsd_app_config_metadata_payload payload;
    DSD_MEMCPY(&payload, c->data, sizeof payload);
    payload.path[sizeof payload.path - 1] = '\0';
    /* Autosave off for the session (a config applied in part, issue #947) stays off: a save writes the file it names,
       and only the path follows it. */
    state->config_autosave_enabled = (payload.autosave_enabled && !state->config_autosave_off_session) ? 1 : 0;
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", payload.path);
    state->config_autosave_path[sizeof state->config_autosave_path - 1] = '\0';
    /* A save wrote the session to this file: no load before it holds the exit autosave any more (issue #1024). */
    dsd_config_load_guard_settle(payload.load_ticket);
    return UI_CMD_APPLY_COMPLETED;
}

/* An rtl_serial the loader refused (rtl_serial_invalid) refuses a config whose [input] opens the RTL-SDR, or names no
   source (a patch the [input] a save writes takes), before anything changes: the input it names never opens index 0
   in place of the serial, as the next start refuses it too. A config handed over whole
   (dsd_app_command_apply_config()) never passed the loader, so its serial is checked here itself: unterminated, or
   one the rule refuses (dsd_rtl_serial_is_valid()), as the Airspy check does its settings. */
static int
cfg_rtl_selector_valid(const dsdneoUserConfig* cfg) {
    if (!cfg->has_input) {
        return 1;
    }
    if (!memchr(cfg->rtl_serial, '\0', sizeof cfg->rtl_serial)) {
        return 0;
    }
    if (cfg->input_source != DSDCFG_INPUT_RTL && cfg->input_source != DSDCFG_INPUT_UNSET) {
        return 1;
    }
    return !cfg->rtl_serial_invalid && (cfg->rtl_serial[0] == '\0' || dsd_rtl_serial_is_valid(cfg->rtl_serial));
}

/* The device names @p cfg carries, terminated in their fields: a config handed over whole
   (dsd_app_command_apply_config()) never passed the loader, which holds a name to DSD_AUDIO_DEVICE_NAME_MAX bytes and
   refuses a config naming a longer one (DSD_USER_CONFIG_DEVICE_NAME_REFUSED). 0 with the key's name in *@p field. */
static int
cfg_pulse_names_valid(const dsdneoUserConfig* cfg, const char** field) {
    if (cfg->has_input && !memchr(cfg->pulse_input, '\0', sizeof cfg->pulse_input)) {
        *field = "pulse_source";
        return 0;
    }
    /* The IF audio input's device and FREQ (issue #947), read within their bytes whatever the source. */
    if (cfg->has_input && !memchr(cfg->if_device, '\0', sizeof cfg->if_device)) {
        *field = "if_device";
        return 0;
    }
    if (cfg->has_input && !memchr(cfg->if_freq, '\0', sizeof cfg->if_freq)) {
        *field = "if_freq";
        return 0;
    }
    /* The digital resample policy (issue #947): read by name, so one with no end within its field is refused. */
    if (cfg->has_input && !memchr(cfg->digital_resample, '\0', sizeof cfg->digital_resample)) {
        *field = "digital_resample";
        return 0;
    }
    if (cfg->has_output && !memchr(cfg->pulse_output, '\0', sizeof cfg->pulse_output)) {
        *field = "pulse_sink";
        return 0;
    }
    return 1;
}

static int
cfg_airspy_settings_valid(const dsdneoUserConfig* cfg) {
    if (!cfg->has_input || cfg->input_source != DSDCFG_INPUT_AIRSPY) {
        return 1;
    }
    return !cfg->airspy_invalid && dsd_airspy_config_valid(&cfg->airspy);
}

/* A width of analog @p kind the front end refused after the change was committed (@p width_hz) is put back to match
   @p kept_hz, the width the front end kept, with the configured width from before the change @p configured_before_hz
   (-1: none) (svc_restore_analog_width()), and the toast says why. */
static void
ui_restore_refused_analog_width(dsd_opts* opts, dsd_state* state, int kind, int width_hz, int kept_hz,
                                int configured_before_hz) {
    svc_restore_analog_width(opts, state, kind, kept_hz, configured_before_hz);
    char why[128];
    svc_describe_analog_refusal(opts, kind, width_hz, why, sizeof why);
    ui_set_toast(state, 5, "Refused: %s", why);
}

/* Whether a scan still decides the front end after a scan leave: a scan row's scope in force or being updated, or the
   conventional scanner still on with rows to visit (a channel-map adopt or a RadioReference import that keeps it on),
   whose next row's tune decides what the front end runs. A refused leave is left to that tune (issue #578). */
static int
ui_scan_goes_on(const dsd_opts* opts, const dsd_state* state) {
    return dsd_scan_mode_configured_view(state) || dsd_scan_mode_updating(state)
           || (opts->scanner_mode == 1 && state->lcn_freq_count > 0);
}

/* Whether a scan leave's refused return to the monitor (@p refusal) is left to what came after it: a receive request
   queued after it, which superseded it and decides the front end (svc_monitor_refusal::superseded), or a scan that
   goes on, whose next row's tune decides it (ui_scan_goes_on()). Nothing is put back for such a refusal: neither the
   configured width, nor the mode a switch armed before the leave replaced, which stays armed. The drain asks this
   once, before anything else it does with a refusal (ui_settle_receive_requests()). */
static int
ui_scan_leave_left_to_later(const dsd_opts* opts, const dsd_state* state, const svc_monitor_refusal* refusal) {
    return refusal->scan_leave && (refusal->superseded || ui_scan_goes_on(opts, state));
}

/* Whether the options are still the ones a refused scan leave put back (@p refusal): the analog family, and the kind
   and configured width it asked for. */
static int
ui_scan_leave_options_stand(const dsd_opts* opts, const svc_monitor_refusal* refusal) {
    return dsd_opts_is_analog_family(opts) && opts->analog_demod == refusal->kind
           && dsd_app_analog_width_setting_hz(opts, refusal->kind) == refusal->width_hz;
}

/* A refused scan leave's front end off the monitor of the kind it asked for (@p refusal): the kind's default is asked
   for and stored as the configured width, with the request carrying the leave on, and 0 returned. When the default was
   what the front end refused (@p refusal's own width: the fallback of an earlier refusal, landing on a rate a retune
   moved again, or a change to the default made after the leave), or the rate refuses it now, nothing is asked, the
   configured width from before the default goes back where there is one, and -1 is returned. */
static int
ui_scan_leave_fall_back_to_default_now(dsd_opts* opts, dsd_state* state, const svc_monitor_refusal* refusal) {
    const int kind = refusal->kind;
    if (refusal->width_hz == 0) {
        if (refusal->configured_before_hz >= 0) {
            (void)svc_store_analog_width_setting(opts, state, kind, refusal->configured_before_hz);
        }
        return -1;
    }
    if (svc_check_analog_bandwidth(opts, state, kind, 0, NULL, 0U) != 0) {
        return -1;
    }
    /* Straight to the monitor request, as ui_revert_analog_entry() republishes: svc_publish_analog_bandwidth() would
       wait for a CQPSK a kept P25 row requested, which is what the default has to replace. */
    (void)svc_store_analog_width_setting(opts, state, kind, 0);
    if (svc_publish_symbol_profile_after_scan_leave(opts, state, dsd_scan_mode_effective_profile(opts, state),
                                                    refusal->width_hz)
        != 0) {
        (void)svc_store_analog_width_setting(opts, state, kind, refusal->width_hz);
        return -1;
    }
    return 0;
}

/* ui_scan_leave_fall_back_to_default_now(), counting a configured width it changed as a put-back (issue #1024). */
static int
ui_scan_leave_fall_back_to_default(dsd_opts* opts, dsd_state* state, const svc_monitor_refusal* refusal) {
    const int before_hz = dsd_scan_mode_configured_analog_width(opts, state, refusal->kind);
    const int rc = ui_scan_leave_fall_back_to_default_now(opts, state, refusal);
    if (dsd_scan_mode_configured_analog_width(opts, state, refusal->kind) != before_hz) {
        svc_note_setting_put_back();
    }
    return rc;
}

/*
 * A scan leave's return to the analog monitor the front end refused (issue #578), at once or where it landed
 * (@p refusal): a row's retune had moved the demod rate off the one the configured width was held to. The front end
 * kept its receive profile, and the decoder follows what it kept, "kept width, else default". Still on the monitor
 * output of the kind the leave asked for, the configured width takes the width that monitor runs, as after any refused
 * width change (svc_restore_analog_width()). Off it (a typed digital row's channel profile, which never touches the
 * width setting, another kind's monitor, or the digital family), the kind's default is requested and stored as the
 * configured width: the NFM default is never refused, and a default the rate refuses as well (AM's) changes nothing.
 * That request carries the leave on (svc_publish_symbol_profile_after_scan_leave()), so a default refused where it
 * lands (a retune in flight moved the rate again) comes back here as a refused default: nothing more is asked of the
 * front end, and the configured width goes back to the one from before the fallback. The toast says why either way,
 * naming the width the leave asked for. A switch between FM and AM armed under the row, which the leave's refusal put
 * back, is part of the leave: the request for the kind put back carries the leave on too, and one the front end refuses
 * at once or where it lands is settled here for that kind (ui_revert_analog_entry()), since the rate the row left can
 * filter its width no better. Only while the options are still the ones the leave put back (the analog family, that
 * kind, that width). A refusal left to what came after the leave never gets here
 * (ui_scan_leave_left_to_later(), which the drain asks first): a channel-map adopt or a RadioReference import that keeps
 * the scanner on gets its front end from the next row's tune, and is deliberately left to it, and a receive request
 * queued after the leave's, from anywhere (a CQPSK toggle made before the demod thread took the return), decides what
 * the front end runs, which asking for the default would undo (CQPSK off again); either way there is no request, the
 * configured width stays as it is and there is no toast, the stream having logged the refusal. Returns 1 when it acted.
 */
static int
ui_settle_refused_scan_leave(dsd_opts* opts, dsd_state* state, const svc_monitor_refusal* refusal) {
    const int kind = refusal->kind;
    if (!ui_scan_leave_options_stand(opts, refusal)) {
        return 0;
    }
    /* A refused default (the NFM default never is) was the fallback of a width refused before it, or a change to the
       default made after the leave: the width from before it is the one to name. */
    const int asked_hz = (refusal->width_hz == 0 && refusal->configured_before_hz > 0) ? refusal->configured_before_hz
                                                                                       : refusal->width_hz;
    int runs_hz = 0;
    if (refusal->kept_analog && refusal->kept_monitor && refusal->kept_kind == kind) {
        if (refusal->kept_width_hz == refusal->width_hz) {
            return 0; /* the monitor runs the configured width: nothing to reconcile */
        }
        runs_hz = refusal->kept_width_hz;
        svc_restore_analog_width(opts, state, kind, runs_hz, refusal->configured_before_hz);
    } else {
        runs_hz = ui_scan_leave_fall_back_to_default(opts, state, refusal);
    }
    char why[128];
    svc_describe_monitor_return_refusal(opts, kind, asked_hz, runs_hz, why, sizeof why);
    ui_set_toast(state, 5, "Refused: %s", why);
    return 1;
}

/* Hand a changed width of the analog kind in force to the running front end. One it refuses now (a retune moved the
   rate since the width was checked) is put back to @p previous_hz. Returns -1 then. */
static int
ui_publish_analog_bandwidth(dsd_opts* opts, dsd_state* state, int previous_hz) {
    const int kind = opts->analog_demod;
    if (svc_publish_analog_bandwidth(opts, state, kind, previous_hz) == 0) {
        return 0;
    }
    ui_restore_refused_analog_width(opts, state, kind, dsd_app_analog_width_setting_hz(opts, kind), previous_hz,
                                    previous_hz);
    return -1;
}

/* The analog kind the session runs once the config's [mode] is applied (dsd_analog_demod), or -1 when it does not run
   the analog family: decode = "analog" is NFM and decode = "am" AM. A [mode] whose decode value no preset implements
   (no decode key, DSDCFG_MODE_UNSET, or a C caller's value outside the enum) applies no preset: staging refuses it with
   nothing changed (dsd_decode_mode_has_preset()), so the session keeps its family and kind, as it does without a
   [mode]. The M17 encoder never runs it. */
static int
cfg_analog_kind_after(const dsd_opts* opts, const dsdneoUserConfig* cfg) {
    if (opts->m17encoder == 1) {
        return -1;
    }
    if (cfg->has_mode && dsd_decode_mode_has_preset(cfg->decode_mode)) {
        if (cfg->decode_mode == DSDCFG_MODE_AM) {
            return DSD_ANALOG_DEMOD_AM;
        }
        return cfg->decode_mode == DSDCFG_MODE_ANALOG ? DSD_ANALOG_DEMOD_FM : -1;
    }
    return opts->analog_only == 1 ? opts->analog_demod : -1;
}

/* The width of analog @p kind the session has once the config is applied: [analog] sets it (its loader keeps only
   in-range widths, and the apply treats anything else as the default), otherwise it stays. */
static int
cfg_analog_width_after(const dsd_opts* opts, const dsdneoUserConfig* cfg, int kind) {
    if (!cfg->has_analog) {
        return dsd_app_analog_width_setting_hz(opts, kind);
    }
    const int width_hz = (kind == DSD_ANALOG_DEMOD_AM) ? cfg->analog_am_bandwidth_hz : cfg->analog_nfm_bandwidth_hz;
    return dsd_analog_width_in_range(kind, width_hz) ? width_hz : 0;
}

/* The DSP bandwidth, in kHz, an RTL-SDR or rtl_tcp reopen runs at: the config's rtl_bw_khz, an unsupported one as the
   48 kHz default, or the session's when it gives none (apply_cfg_rtl_common()). */
static int
cfg_reopen_rtl_bw_khz(const dsd_opts* opts, const dsdneoUserConfig* cfg) {
    return cfg->rtl_bw_khz ? dsd_analog_rtl_dsp_bw_or_default(cfg->rtl_bw_khz) : opts->rtl_dsp_bw_khz;
}

/* How a config's [input] reopens the running input's device (apply_cfg_radio_input()). */
typedef enum {
    CFG_REOPEN_NONE = 0,        /* nothing reopens: the running device and its rate stay */
    CFG_REOPEN_AT_RTL_BW,       /* a live radio (RTL-SDR, rtl_tcp, SoapySDR or Airspy), at its DSP bandwidth */
    CFG_REOPEN_AT_RUNNING_RATE, /* the running device at the rate it runs now, on its channel: for a new gain, or a
                                   setting it reads only when it opens (cfg_changes_open_settings()) */
    CFG_REOPEN_AT_REPLAY_RATE,  /* a running I/Q replay the config leaves running, re-planned at the rate its new DSP
                                   bandwidth request or decode mode plans (cfg_replay_rate_hz(), issue #701) */
} cfg_reopen_kind;

/*
 * The DSP rate a running I/Q replay the config leaves running re-plans to (apply_cfg_replay_replan(), issue #701): for
 * the bandwidth request an RTL-family [input]'s rtl_bw_khz makes, and whether the [mode] runs TETRA. 0 when no replay
 * runs, the config keeps the chain it runs, or no chain reaches it (the apply's re-plan refuses that, with the
 * planner's reason).
 */
static int
cfg_replay_rate_hz(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
#ifdef USE_RADIO
    int bw_khz = opts->rtl_dsp_bw_khz;
    int bw_source = opts->rtl_dsp_bw_source;
    if (cfg_uses_rtl_runtime(cfg) && cfg->rtl_bw_khz) {
        bw_khz = dsd_analog_rtl_dsp_bw_or_default(cfg->rtl_bw_khz);
        bw_source = DSD_RTL_DSP_BW_SOURCE_EXPLICIT;
    }
    const int has_mode = cfg->has_mode && dsd_decode_mode_has_preset(cfg->decode_mode);
    const int frame_tetra = has_mode ? cfg->decode_mode == DSDCFG_MODE_TETRA : opts->frame_tetra == 1;
    const int analog_family =
        has_mode ? cfg_mode_is_analog_family(opts, cfg->decode_mode) : dsd_opts_is_analog_family(opts);
    return svc_replay_planned_rate_hz(opts, state, bw_khz, bw_source, frame_tetra, analog_family);
#else
    (void)opts;
    (void)state;
    (void)cfg;
    return 0;
#endif
}

/* A running I/Q replay the config leaves running reopens only when the config re-plans its rate (cfg_replay_rate_hz());
   a build without radio support runs no replay. */
static cfg_reopen_kind
cfg_replay_reopen(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
#ifdef USE_RADIO
    return cfg_replay_rate_hz(opts, state, cfg) > 0 ? CFG_REOPEN_AT_REPLAY_RATE : CFG_REOPEN_NONE;
#else
    (void)opts;
    (void)state;
    (void)cfg;
    return CFG_REOPEN_NONE;
#endif
}

/* Whether a config whose [input] spec is the running input's restarts it for its gain
   (apply_cfg_rtl_same_channel_restart()): it names a gain, the input is not an Airspy (whose gains are its own
   settings), and the gain it puts in force differs from the running one. Under --trunk-scan a parked target's own gain
   stays in force, so nothing restarts then. */
static int
cfg_gain_restarts_running_input(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    if (!cfg->has_input || !dsd_user_config_rtl_gain_is_set(cfg)
        || dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)
        || (cfg->input_source != DSDCFG_INPUT_RTL && cfg->input_source != DSDCFG_INPUT_RTLTCP
            && cfg->input_source != DSDCFG_INPUT_SOAPY)) {
        return 0;
    }
    if (state && opts->trunk_scan_enabled == 1 && state->trunk_scan_target_count > 0U
        && state->trunk_scan_gain_override) {
        return 0;
    }
    return cfg->rtl_gain != opts->rtl_gain_value;
}

/* Whether the config changes a setting the running radio reads only when it opens and no spec carries (issue #1072): the
   digital resample policy, whichever [input] names it, or a SoapySDR device setting; or finds an Airspy whose controls
   are not known to be the session's (dsd_opts::airspy_controls_unconfirmed, issue #1174), which an open programs, so that
   any config puts them right. Only a receiver DSD-neo tunes takes
   one through a restart: a stopped one opens with it at its next start, one running behind another input is left alone,
   and a fixed-rate stream refuses it (cfg_check_fixed_rate_resample()). */
static int
cfg_changes_open_settings(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    if (!state || !state->rtl_ctx || opts->audio_in_type != AUDIO_IN_RTL || dsd_opts_input_has_fixed_tuning(opts)) {
        return 0;
    }
    return dsd_user_config_digital_resample_after(cfg, opts->digital_resample_mode) != opts->digital_resample_mode
           || dsd_user_config_soapy_settings_change(cfg, opts)
           || (opts->airspy_controls_unconfirmed && dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev));
}

/*
 * A running RTL-family input (an RTL-SDR, rtl_tcp, SoapySDR or Airspy one) is reopened when the config's [input]
 * builds a radio input spec other than the one it runs (dsd_user_config_radio_input_spec()), at its DSP bandwidth:
 * a SoapySDR or Airspy device's capture rate is stepped to it exactly, as an RTL-SDR's lands on it (issue #806). An
 * Airspy source over a running Airspy reopens it for a setting the stream takes when it opens, and for what the device
 * can refuse (cfg_airspy_change_reopens()). The same spec (an rtl_tcp source without rtl_freq for the host and port
 * already in use, say) reopens nothing for itself, but the input restarts at the rate it runs for a new gain in force,
 * or a setting it reads only when it opens (cfg_changes_open_settings()). A reopen whose start fails anyway puts the
 * running input back (ui_cfg_settle_reopen()). A config apply never switches the input type, so the spec given to any
 * other input waits for the next start, which checks it (dsd_engine_setup_check_analog_width() for every live radio
 * spec, the stream start's own check for every radio input).
 */
static cfg_reopen_kind
cfg_radio_reopen(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return CFG_REOPEN_NONE;
    }
    if (cfg_is_running_airspy(cfg, opts->audio_in_dev, opts->audio_in_type)) {
        /* A new sample rate or serial, or a DSP bandwidth other than the stream opened with
           (svc_airspy_settings_reopen()), as the config applies it (apply_shared_radio_tuning_from_config()): a reopen
           runs at the new DSP bandwidth, which the live rate step lands the Airspy's capture rate on (issue #806), as
           does the open of an Airspy that is stopped. A reopen for the digital resample policy, a frequency or a control
           (cfg_airspy_change_reopens()) runs at the rate the Airspy runs now, which the running front end holds the
           configured width the stream opens on to, changed or not (issue #578). */
        const int next_bw_khz = dsd_analog_rtl_dsp_bw_or_default(cfg_reopen_rtl_bw_khz(opts, cfg));
        if ((state && !state->rtl_ctx)
            || svc_airspy_settings_reopen(&opts->airspy, &cfg->airspy, opts->rtl_dsp_bw_khz, next_bw_khz)) {
            return CFG_REOPEN_AT_RTL_BW;
        }
        return cfg_changes_open_settings(opts, state, cfg) || cfg_airspy_change_reopens(opts, state, cfg)
                   ? CFG_REOPEN_AT_RUNNING_RATE
                   : CFG_REOPEN_NONE;
    }
    /* A config that builds no spec (an [input] without rtl_freq, say) leaves the running one, as one that builds the
       same spec does: either way the input restarts for a new gain, or a setting it reads only when it opens, at the rate it runs
       (apply_cfg_rtl_same_channel_restart()). An I/Q replay never restarts for a gain: it reopens, where
       it stopped, only when the config re-plans its rate (apply_cfg_replay_replan()). */
    if (cfg_keeps_running_input(opts, state, cfg)) {
        /* A raw I/Q stream re-plans the same way, through a restart (issue #743). */
        if (dsd_opts_input_rate_is_fixed(opts)) {
            return cfg_replay_reopen(opts, state, cfg);
        }
        return cfg_gain_restarts_running_input(opts, state, cfg) || cfg_changes_open_settings(opts, state, cfg)
                   ? CFG_REOPEN_AT_RUNNING_RATE
                   : CFG_REOPEN_NONE;
    }
    return CFG_REOPEN_AT_RTL_BW;
}

/*
 * A width of analog @p kind the config leaves the analog monitor on (@p width_hz, 0 for the AM default), held to the
 * DSP rate it will run at. When the config reopens a live radio, that is the reopened device's DSP bandwidth
 * (@p reopen_bw_khz), whatever runs now; otherwise the running front end holds it, as DSD_APP_CMD_NFM_BANDWIDTH_SET and
 * DSD_APP_CMD_AM_BANDWIDTH_SET do. A refusal leaves the whole config unapplied, with a toast naming the width, the rate
 * and the fix.
 */
static int
cfg_check_analog_width(const dsd_opts* opts, dsd_state* state, int kind, int reopen_bw_khz, int reopen_rate_hz,
                       int width_hz) {
    char why[128];
    int rc = 0;
    if (reopen_rate_hz > 0) {
        rc = svc_check_analog_bandwidth_at_rate(kind, width_hz, reopen_rate_hz, why, sizeof why);
    } else if (reopen_bw_khz > 0) {
        rc = svc_check_analog_bandwidth_for_rtl_bw(kind, width_hz, reopen_bw_khz, why, sizeof why);
    } else {
        rc = svc_check_analog_bandwidth(opts, state, kind, width_hz, why, sizeof why);
    }
    if (rc == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    ui_set_toast(state, 5, "Config not applied: %s", why);
    return UI_CMD_APPLY_FAILED;
}

/* Whether the config turns a running conventional scanner off, so the command leaves the scan row's scope rather than
   resume it (ui_cmd_leaves_scanner_scope()), by the rule the apply stages the scanner by
   (dsd_user_config_scanner_after()). */
static int
cfg_leaves_scanner_scope(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    return ui_cmd_leaves_scanner_scope_with(opts, state, opts->scanner_mode == 1,
                                            dsd_user_config_scanner_after(cfg, opts));
}

/*
 * A config apply is scoped: while it runs, dsd_opts holds the configured options, but the stream a reopen starts runs
 * the scan row on air again once the scope resumes. An nfm or am row's own width (--nfm-bandwidth-hz or
 * --am-bandwidth-hz, issue #526) is therefore held to the rate a reopened device runs at, as RTL_SET_BW and Input >
 * Switch source hold it: a reopen that cannot filter it leaves the whole config unapplied, rather than the row refused
 * where it lands. A config that reopens nothing, or reopens the Airspy at the rate it runs, moves no rate, and one that
 * turns the conventional scanner off leaves the row's scope instead of resuming it (cfg_leaves_scanner_scope()), so
 * its row runs on no stream the config opens.
 */
static int
cfg_check_scan_row_width(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    const dsd_scan_option_values* row = dsd_scan_mode_row_options(state);
    if (!row || !(row->present & DSD_SCAN_OPT_BANDWIDTH) || row->channel_bw_hz <= 0
        || cfg_leaves_scanner_scope(opts, state, cfg)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const int kind = row->channel_bw_kind == DSD_ANALOG_DEMOD_AM ? DSD_ANALOG_DEMOD_AM : DSD_ANALOG_DEMOD_FM;
    const cfg_reopen_kind reopen = cfg_radio_reopen(opts, state, cfg);
    char why[128];
    int rc = 0;
    if (reopen == CFG_REOPEN_AT_RTL_BW) {
        rc = svc_check_analog_bandwidth_for_rtl_bw(kind, row->channel_bw_hz, cfg_reopen_rtl_bw_khz(opts, cfg), why,
                                                   sizeof why);
    } else if (reopen == CFG_REOPEN_AT_REPLAY_RATE) {
        rc = svc_check_analog_bandwidth_at_rate(kind, row->channel_bw_hz, cfg_replay_rate_hz(opts, state, cfg), why,
                                                sizeof why);
    }
    if (rc == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    ui_set_toast(state, 5, "Config not applied: %s", why);
    return UI_CMD_APPLY_FAILED;
}

/*
 * A width of analog @p kind that a DSP rate holds (an explicit width, or the AM default) and that the session runs once
 * the config is applied, held to the rate it will run at whenever the config changes the width, reopens a device under
 * it (cfg_radio_reopen()) or, with @p opens_anew, has the front end open on it anew, changed or not: at the DSP
 * bandwidth a reopened live radio runs at, an RTL-SDR, rtl_tcp, SoapySDR or Airspy one (issue #806), otherwise at the
 * running front end's rate, which a restart on the same channel keeps (CFG_REOPEN_AT_RUNNING_RATE, issue #578).
 */
static int
cfg_check_held_analog_width(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int kind, int width_hz,
                            int opens_anew) {
    const cfg_reopen_kind reopen = cfg_radio_reopen(opts, state, cfg);
    const int reopen_bw_khz = (reopen == CFG_REOPEN_AT_RTL_BW) ? cfg_reopen_rtl_bw_khz(opts, cfg) : 0;
    const int reopen_rate_hz = (reopen == CFG_REOPEN_AT_REPLAY_RATE) ? cfg_replay_rate_hz(opts, state, cfg) : 0;
    const int holds = width_hz != dsd_app_analog_width_setting_hz(opts, kind) || reopen_bw_khz > 0 || reopen_rate_hz > 0
                      || opens_anew;
    return holds ? cfg_check_analog_width(opts, state, kind, reopen_bw_khz, reopen_rate_hz, width_hz)
                 : UI_CMD_APPLY_COMPLETED;
}

/*
 * A session the config leaves on a preset that runs no FM -- a digital one, or AM (issue #524) -- still runs the
 * configured NFM width on the scan's nfm rows or targets without a width of their own (issue #526,
 * dsd_engine_scan_runs_configured_nfm_width()), and one it leaves on a preset that runs no AM the configured AM width
 * on the scan's am rows or targets without one (dsd_engine_scan_runs_configured_am_width(); the AM default is held as
 * its 6 kHz): each held to the rate as cfg_check_held_analog_width() holds a width. @p preset_kind is the analog kind
 * the config leaves the session on (cfg_analog_kind_after(), -1 for none), which holds its own width.
 */
static int
cfg_check_scan_widths(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int preset_kind) {
    for (int kind = DSD_ANALOG_DEMOD_FM; kind <= DSD_ANALOG_DEMOD_AM; kind++) {
        const int width_hz = cfg_analog_width_after(opts, cfg, kind);
        const int runs = kind == DSD_ANALOG_DEMOD_AM ? dsd_engine_scan_runs_configured_am_width(opts, state)
                                                     : dsd_engine_scan_runs_configured_nfm_width(opts, state);
        if (kind == preset_kind || !runs || (width_hz <= 0 && kind != DSD_ANALOG_DEMOD_AM)) {
            continue;
        }
        const int rc = cfg_check_held_analog_width(opts, state, cfg, kind, width_hz, 0);
        if (rc != UI_CMD_APPLY_COMPLETED) {
            return rc;
        }
    }
    return UI_CMD_APPLY_COMPLETED;
}

/*
 * Asked before anything changes, as DSD_APP_CMD_DECODE_MODE_SET asks. A config that leaves the analog monitor on an
 * explicit width, or on AM (whose default the rate holds too, since AM always runs its channel filter), is held to the
 * rate that width will run at (cfg_check_held_analog_width()), under a scan row too, as the width commands and
 * RTL_SET_BW hold it. So is one that leaves the session on another kind or none while the scan has an nfm or am row or
 * target that runs the configured width of its kind (issue #526, cfg_check_scan_widths()), and an nfm or am row's own
 * width on air (cfg_check_scan_row_width()). A config that
 * reopens a SoapySDR or Airspy device instead runs the width at the rate that device delivers, which neither the
 * running stream's rate nor rtl_bw_khz says: the reopened stream's start checks it there
 * (rtl_demod_finalize_analog_channel()), as it does for Input > Switch source > RTL-SDR over a SoapySDR input, and one
 * that refuses it puts the running input back and fails the apply (ui_cfg_settle_reopen(), issue #578). With the
 * unset NFM default, which no rate refuses, a [mode] that moves a running RTL session onto the monitor publishes the
 * analog receive profile (apply_cfg_receive_family_change()), and a front end that would refuse it (logged with the
 * reason) leaves the whole config unapplied, instead of an Analog decoder on a digital front end. [mode] decode = am on
 * a PCM input is not refused: no channel filter runs there, the config applies, and the session then runs the Analog
 * monitor, says why and turns autosave off (apply_cmd_fall_back_from_am_on_pcm()), as a start with that config does,
 * since a shared config must not break a PCM session.
 */
static int
cfg_check_receive_family(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    const int row_rc = cfg_check_scan_row_width(opts, state, cfg);
    if (row_rc != UI_CMD_APPLY_COMPLETED) {
        return row_rc;
    }
    const int kind = cfg_analog_kind_after(opts, cfg);
    const int scan_rc = cfg_check_scan_widths(opts, state, cfg, kind);
    if (kind < 0 || scan_rc != UI_CMD_APPLY_COMPLETED) {
        return scan_rc;
    }
    const int width_hz = cfg_analog_width_after(opts, cfg, kind);
    if (width_hz > 0 || kind == DSD_ANALOG_DEMOD_AM) {
        /* The front end opens on this width anew when the config moves the session onto the monitor or onto the kind,
           and when it restarts the running radio at its rate: that stream opens on the configured settings
           (the apply runs inside a scan row's suspended scope), at the rate it runs now, even where the config leaves
           the width as it was and a typed digital row on air runs none (issue #578). */
        const int opens_anew = !dsd_opts_is_analog_family(opts) || opts->analog_demod != kind
                               || cfg_radio_reopen(opts, state, cfg) == CFG_REOPEN_AT_RUNNING_RATE;
        return cfg_check_held_analog_width(opts, state, cfg, kind, width_hz, opens_anew);
    }
    if (!cfg->has_mode || opts->analog_only || opts->analog_nfm_bandwidth_hz != 0
        || svc_check_mode_receive_profile(opts, state, cfg->decode_mode) == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    ui_set_toast(state, 4, "Config not applied: RTL front end refused the %s channel (see log)",
                 dsd_decode_mode_display_name(cfg->decode_mode));
    return UI_CMD_APPLY_FAILED;
}

/* What a save would write once the config (@p ctx) is applied, in @p next (the save as it stands,
   svc_check_next_start()): the fields of the trunk-scan rules a config names replace those the session would save, as
   staging, the next-start hold (cfg_restore_lifecycle_owned()) and the owner settle (cfg_settle_scan_owner()) leave
   them. A path is named only when the config sets one; the trunk-scan lists as the config names them
   (dsd_user_config_compose_trunk_scan_lists()). A [trunking] names the tuner owner. */
static void
cfg_overlay_trunk_scan_fields(dsdneoUserConfig* next, const void* ctx) {
    const dsdneoUserConfig* cfg = (const dsdneoUserConfig*)ctx;
    if (cfg->has_trunk_scan) {
        next->trunk_scan_enabled = cfg->trunk_scan_enabled ? 1 : 0;
        /* Over the lists the save holds, those waiting for the next start included: a config naming lists_off alone
           keeps the paths an earlier apply left waiting (issue #697). */
        dsd_user_config_compose_trunk_scan_lists(cfg, next->trunk_scan_lists, &next->trunk_scan_list_count);
    }
    if (!cfg->has_trunking) {
        return;
    }
    if (cfg->trunk_chan_csv[0]) {
        DSD_SNPRINTF(next->trunk_chan_csv, sizeof next->trunk_chan_csv, "%s", cfg->trunk_chan_csv);
    }
    if (cfg->trunk_p25_bandplan_csv[0]) {
        DSD_SNPRINTF(next->trunk_p25_bandplan_csv, sizeof next->trunk_p25_bandplan_csv, "%s",
                     cfg->trunk_p25_bandplan_csv);
    }
    /* As staging (apply_trunking_config()) and the owner settle leave them: trunking on wins; else the scanner on runs
       with trunking off; else the scanner is off and trunking stays as it is. */
    if (cfg->trunk_enabled) {
        next->trunk_enabled = 1;
        next->trunk_scanner = 0;
    } else if (cfg->trunk_scanner) {
        next->trunk_enabled = 0;
        next->trunk_scanner = 1;
    } else {
        next->trunk_scanner = 0;
    }
}

/* The input a save writes once the config (@p ctx) is applied (issue #743, G3): the config's own [input] source where
   it sets the device (dsd_user_config_input_sets_device()), else the session's, which the save holds already. Only the
   source and a raw I/Q stream's fields are read by the rules. */
static void
cfg_overlay_input_fields(dsdneoUserConfig* next, const dsdneoUserConfig* cfg) {
    if (!dsd_user_config_input_sets_device(cfg)) {
        return;
    }
    next->has_input = 1;
    next->input_source = cfg->input_source;
    DSD_MEMCPY(next->iq_host, cfg->iq_host, sizeof next->iq_host);
    next->iq_port = cfg->iq_port;
    DSD_MEMCPY(next->iq_rate, cfg->iq_rate, sizeof next->iq_rate);
    DSD_MEMCPY(next->iq_format, cfg->iq_format, sizeof next->iq_format);
    DSD_MEMCPY(next->iq_freq, cfg->iq_freq, sizeof next->iq_freq);
}

/* The save a config apply leaves: its input (cfg_overlay_input_fields()) and its trunk-scan rule fields
   (cfg_overlay_trunk_scan_fields()) over the save as it stands. */
static void
cfg_overlay_next_start_fields(dsdneoUserConfig* next, const void* ctx) {
    cfg_overlay_input_fields(next, (const dsdneoUserConfig*)ctx);
    cfg_overlay_trunk_scan_fields(next, ctx);
}

/* A config that keeps a running fixed live stream (issues #743, #947, D5), naming no input that replaces it, and turns
   trunking, the -Y scanner or a trunk scan on is refused before anything changes, naming the key, as --validate-config
   and the next start refuse it: the stream cannot retune, and the owner settle (cfg_settle_scan_owner()) would leave
   them off while the command said it applied. The next-start check cannot see it: it judges the session's save, a
   snapshot that writes trunking and the scanners off beside a fixed stream's [input]
   (dsd_user_config_turn_off_beside_fixed_stream()), not what the running stream would be asked to do. */
static int
cfg_check_fixed_stream_kept(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    if (!dsd_opts_input_is_fixed_stream(opts) || dsd_user_config_input_sets_device(cfg)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const char* key = NULL;
    if (cfg->has_trunking && cfg->trunk_enabled) {
        key = "trunking.enabled";
    } else if (cfg->has_trunking && cfg->trunk_scanner) {
        key = "trunking.scanner";
    } else if (cfg->has_trunk_scan && cfg->trunk_scan_enabled) {
        key = "trunk_scan.enabled";
    }
    if (key == NULL) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const dsd_fixed_stream_words* words = dsd_opts_fixed_stream_words(opts);
    LOG_WARN("Config not applied: %s cannot be used with %s; it decodes only %s.\n", key, words->a_input,
             words->channel);
    ui_set_toast(state, 5, "Config not applied: %s cannot be used with %s", key, words->a_input);
    return UI_CMD_APPLY_FAILED;
}

/*
 * What a config apply leaves for the next start is saved (dsd_opts::next_start), so it must be a config the next start
 * runs (issue #671): one that would newly break a rule startup refuses a trunk scan by (a global channel map, P25 band
 * plan or -Y scanner beside it, or no target list; dsd_user_config_check_trunk_scan_startable(), the rules
 * --validate-config applies) is refused whole, before anything changes, with the rule's reason. A rule the session's
 * own save breaks already is the session's: a config that keeps it as it is, or fixes it, applies
 * (svc_check_next_start()). An I/Q stream input beside trunking, the -Y scanner or a trunk scan breaks one too (issue
 * #743, D8), so a config that names an [input] is judged as well, on the input it leaves (G3): an input-only switch to
 * a stream under trunking already on is refused, and one that leaves the stream while it turns trunking on applies.
 * During an I/Q replay whose saved [input] is a stream, a config that keeps the replay is judged on the save it leaves
 * (trunking and the scanners off beside the stream, as every save writes them, so the replay runs them), and one that
 * replaces the replay on what the session runs (app_check_next_start_input()).
 */
static int
cfg_check_next_start(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    if (!cfg->has_trunk_scan && !cfg->has_trunking && !cfg->has_input) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const int kept_rc = cfg_check_fixed_stream_kept(opts, state, cfg);
    if (kept_rc != UI_CMD_APPLY_COMPLETED) {
        return kept_rc;
    }
    char why[256];
    /* An [input] that sets the device replaces the running input, an I/Q replay included: it runs trunking and the
       scanners as the session runs them, which a replay's save hides beside a stream [input] it loaded. */
    if (app_check_next_start_input(opts, state, cfg_overlay_next_start_fields, cfg,
                                   dsd_user_config_input_sets_device(cfg), why, sizeof why)
        == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: %s.\n", why);
    /* The rule, without its advice, fits the status line; the log has both. */
    why[strcspn(why, ";")] = '\0';
    ui_set_toast(state, 5, "Config not applied: %s", why);
    return UI_CMD_APPLY_FAILED;
}

/* Whether the raw I/Q stream [input] @p input builds a spec, and its RATE a plan to the DSP target the config @p cfg
   leaves (the rtl_bw_khz of @p input, else the session's; TETRA when the [mode] of @p cfg or the session runs it); the
   parser's or planner's reason on the status line when not. */
static int
cfg_check_iq_stream_spec(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* input,
                         const dsdneoUserConfig* cfg) {
    char spec[sizeof opts->audio_in_dev];
    char why[192];
    const int bw_khz = input->rtl_bw_khz ? dsd_analog_rtl_dsp_bw_or_default(input->rtl_bw_khz) : opts->rtl_dsp_bw_khz;
    const int has_mode = cfg->has_mode && dsd_decode_mode_has_preset(cfg->decode_mode);
    const int tetra = has_mode ? cfg->decode_mode == DSDCFG_MODE_TETRA : opts->frame_tetra == 1;
    if (dsd_user_config_iq_stream_input_spec(input, spec, sizeof spec, why, sizeof why) == 0
        && dsd_input_dsp_stream_plan_check(spec, bw_khz, tetra, NULL, why, sizeof why) == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: %s.\n", why);
    ui_set_toast(state, 5, "Config not applied: %s", why);
    return UI_CMD_APPLY_FAILED;
}

/* Whether the IF audio [input] @p input builds a spec this build can run, with IF settings a sound card's 48 kHz can
   carry: the config's own IF settings where it names them, else @p fallback's (the running input's for a config
   applied to it, the next start's defaults for the [input] a session saves). With @p selects, the build must be able to
   run it too (selecting or opening it); an [input] a replay's session only keeps for its save opens nothing, so it is
   judged on its values alone. The reason on the status line when not, so nothing changes (issue #947). */
static int
cfg_check_if_audio_spec(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* input,
                        const dsd_real_if_settings* fallback, int selects) {
    char spec[sizeof opts->audio_in_dev];
    char why[256];
    const uint32_t if_hz = input->if_hz_is_set ? input->if_settings.if_hz : fallback->if_hz;
    const char* refusal = NULL;
    if (selects) {
#ifdef USE_RADIO
        refusal = dsd_if_audio_backend_refusal(dsd_audio_backend_name());
#else
        refusal = "it requires a build with radio pipeline support";
#endif
    }
    const dsd_real_if_status status = dsd_real_if_check(DSD_IF_AUDIO_RATE_HZ, if_hz);
    if (refusal) {
        DSD_SNPRINTF(why, sizeof why, "%s", refusal);
    } else if (dsd_user_config_if_audio_input_spec(input, spec, sizeof spec, why, sizeof why) != 0) {
        /* why holds the parser's reason */
    } else if (status != DSD_REAL_IF_OK) {
        DSD_SNPRINTF(why, sizeof why, "an IF of %u Hz at 48 kHz cannot be converted: %s", (unsigned)if_hz,
                     dsd_real_if_status_text(status));
    } else {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: %s.\n", why);
    ui_set_toast(state, 5, "Config not applied: %s", why);
    return UI_CMD_APPLY_FAILED;
}

/* Why a file input's @p path cannot be applied to a running session, or NULL: what a start refuses
   (dsd_user_config_file_path_refusal()), and stdin ('-'), which only a start reads (issue #1037). Value-free. */
static const char*
cfg_live_file_path_refusal(const char* path) {
    if (path != NULL && strcmp(path, "-") == 0) {
        return "file_path is '-' (stdin), which only a start can read";
    }
    return dsd_user_config_file_path_refusal(path);
}

/* The [input] a replay patch leaves the session saving (@p merged, from @p before), past the stream and IF checks with
   their own reasons (issue #1027): one no config can start (dsd_user_config_input_unstartable_reason(), a sourceless
   file_path naming an input over a saved file input among them), or one whose merge newly makes a refused device
   selector the one it opens (dsd_user_config_merged_selector_refused(), B26), is refused whole, as a loaded section's
   would be. */
static int
cfg_check_merged_input(dsd_state* state, const dsdneoUserConfig* before, const dsdneoUserConfig* merged) {
    char why[DSD_USER_CONFIG_INPUT_REASON_MAX];
    const char* key = dsd_user_config_merged_selector_refused(before, merged);
    if (key != NULL) {
        LOG_WARN("Config not applied: its [input] merges into the [input] the replay saves, whose %s was refused; "
                 "the merge would make the [input] open with it. Give a valid %s.\n",
                 key, key);
        ui_set_toast(state, 5, "Config not applied: [input] %s was refused (see log)", key);
        return UI_CMD_APPLY_FAILED;
    }
    if (dsd_user_config_input_unstartable_reason(merged, why, sizeof why) == NULL) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: the [input] the replay saves, with this patch merged in, could not start: %s.\n",
             why);
    why[strcspn(why, ";")] = '\0';
    ui_set_toast(state, 5, "Config not applied: [input] %s (see log)", why);
    return UI_CMD_APPLY_FAILED;
}

/* A patch's [input] merged into a saved input that is (or becomes) a file input (issue #1037): judged as a file input,
   as a loaded one is (cfg_live_file_path_refusal()), when the patch names a file_path or selects the file source. A
   patch that does neither (a threshold) is not judged on the file_path held. */
static int
cfg_check_retained_file_patch(dsd_state* state, const dsdneoUserConfig* cfg, const dsdneoUserConfig* merged) {
    const int names_file = cfg->file_path[0] != '\0' || cfg->input_source == DSDCFG_INPUT_FILE;
    if (!names_file || !merged->has_input || merged->input_source != DSDCFG_INPUT_FILE) {
        return UI_CMD_APPLY_COMPLETED;
    }
    const char* why = cfg_live_file_path_refusal(merged->file_path);
    if (why == NULL) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: [input] %s.\n", why);
    ui_set_toast(state, 5, "Config not applied: [input] file_path is no file a running session opens (see log)");
    return UI_CMD_APPLY_FAILED;
}

/* During an I/Q replay a patch's [input] (the control API's config_apply; @p loaded_file 0) that keeps the replay
   merges into the [input] the session saves (cfg_settle_retained_input()), so one that leaves that [input] a raw I/Q
   stream is judged on the stream it leaves, as the next start judges it. Before, a sourceless patch with a FORMAT no
   stream takes merged into a saved stream, and the save stopped the next start. One that leaves any [input] no config
   can start, or a refused device selector active, is refused too (cfg_check_merged_input()). A patch that names its
   own device replaces the replay, and with it the saved [input]. A loaded file's [input] is a whole section, judged as
   it is. */
static int
cfg_check_retained_stream_patch(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int loaded_file) {
    if (loaded_file || !cfg->has_input || !dsd_opts_input_saves_loaded_input(opts)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    dsdneoUserConfig* pair = (dsdneoUserConfig*)calloc(2, sizeof *pair);
    if (!pair) {
        ui_set_toast(state, 5, "Config not applied: out of memory");
        return UI_CMD_APPLY_FAILED;
    }
    dsdneoUserConfig* merged = &pair[0];
    dsdneoUserConfig* before = &pair[1];
    const int held = dsd_user_config_retained_input_patched(state, cfg, merged);
    int rc = held < 0 ? UI_CMD_APPLY_FAILED : UI_CMD_APPLY_COMPLETED;
    if (held < 0) {
        ui_set_toast(state, 5, "Config not applied: out of memory");
    } else if (held == 1 && cfg_is_iq_stream_source(merged)) {
        rc = cfg_check_iq_stream_spec(opts, state, merged, cfg);
    } else if (held == 1 && cfg_is_if_audio_source(merged)) {
        /* The [input] the session saves, judged as the next start reads it: on its own IF settings, else the
           defaults, never a running replay's --if-* overrides. */
        dsd_real_if_settings next_start;
        dsd_real_if_settings_default(&next_start);
        rc = cfg_check_if_audio_spec(opts, state, merged, &next_start, 0);
    } else if (held == 1) {
        rc = cfg_check_retained_file_patch(state, cfg, merged);
    }
    if (held == 1 && rc == UI_CMD_APPLY_COMPLETED && !dsd_user_config_input_sets_device(cfg)) {
        (void)dsd_user_config_retained_input(state, before);
        rc = cfg_check_merged_input(state, before, merged);
    }
    DSD_SECURE_ZERO(pair, 2U * sizeof *pair);
    free(pair);
    return rc;
}

static int cfg_check_if_audio_live_load(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg);

/* An IF audio [input] (issues #947, #1027): first what a restart could not cure either, a spec its keys do not build,
   an IF the sound card's 48 kHz cannot convert, or a build that cannot open it (cfg_check_if_audio_spec()), judged on
   its own IF settings, else the running IF input's while that is the input, else the next start's defaults, never a
   replay's --if-*; then the IF audio input's restart rule (cfg_check_if_audio_live_load()), which answers before a
   scan's remedy: stopping the scan would only lead to it. */
static int
cfg_check_if_audio_input(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    dsd_real_if_settings next_start;
    dsd_real_if_settings_default(&next_start);
    const dsd_real_if_settings* fallback = dsd_opts_input_is_if_audio(opts) ? &opts->real_if : &next_start;
    const int rc = cfg_check_if_audio_spec(opts, state, cfg, fallback, 1);
    return rc != UI_CMD_APPLY_COMPLETED ? rc : cfg_check_if_audio_live_load(opts, state, cfg);
}

/* A fixed live stream [input] (issues #743, #947): while a -Y scan or a trunk-scan coordinator decides the front end
   it is refused whole as the input rows refuse a switch (ui_input_switch_refused()): the stream could not carry on the
   scan the config would leave running. An IF audio [input] is judged first on its own rules (cfg_check_if_audio_input()).
   A raw I/Q stream [input] is refused before anything changes when its keys build no spec, or its RATE no plan takes to
   the DSP target the config leaves (cfg_check_iq_stream_spec()), with the parser's or planner's reason, as
   --validate-config and the next start refuse it; so is a replay patch that leaves the [input] the session saves such
   a stream (cfg_check_retained_stream_patch()). */
static int
cfg_check_fixed_stream_input(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int loaded_file) {
    if (!cfg_is_fixed_stream_source(cfg)) {
        return cfg_check_retained_stream_patch(opts, state, cfg, loaded_file);
    }
    if (cfg_is_if_audio_source(cfg)) {
        const int if_rc = cfg_check_if_audio_input(opts, state, cfg);
        if (if_rc != UI_CMD_APPLY_COMPLETED) {
            return if_rc;
        }
    }
    if (dsd_user_config_input_sets_device(cfg)
        && (ui_scan_goes_on(opts, state) || (opts->trunk_scan_enabled == 1 && state->trunk_scan_target_count > 0U))) {
        const dsd_fixed_stream_words* words =
            dsd_fixed_stream_words_of((dsd_fixed_stream_kind)dsd_user_config_fixed_stream_kind(cfg));
        LOG_WARN("Config not applied: %s cannot run a scan; stop the scan first.\n", words->a_input);
        ui_set_toast(state, 5, "Config not applied: stop the scan first");
        return UI_CMD_APPLY_FAILED;
    }
    return cfg_is_iq_stream_source(cfg) ? cfg_check_iq_stream_spec(opts, state, cfg, cfg) : UI_CMD_APPLY_COMPLETED;
}

/* The audio input a config's [input] names in place of the radio, or NULL when it names none: a PCM source with its
   device set (dsd_user_config_input_sets_device()). A radio source builds a radio spec, which reopens the receiver
   when it differs from the running one, or names nothing (an RTL-SDR source without rtl_freq: settings only). */
static const char*
cfg_pcm_input_label(const dsdneoUserConfig* cfg) {
    if (!dsd_user_config_input_sets_device(cfg)) {
        return NULL;
    }
    switch (cfg->input_source) {
        case DSDCFG_INPUT_PULSE: return "Pulse audio";
        case DSDCFG_INPUT_FILE: return "a file";
        case DSDCFG_INPUT_TCP: return "TCP audio";
        case DSDCFG_INPUT_UDP: return "UDP audio";
        default: return NULL;
    }
}

/* No input is staged over a running radio receiver (an RTL-SDR, rtl_tcp, Airspy or SoapySDR device, or an I/Q stream
   or replay): a config apply never switches the input type, so a PCM [input] would leave the options naming an input
   that does not run while the receiver runs on. Such a config is refused before anything changes, the receiver and its
   I/Q capture untouched; Switch source opens the input, or the config applies once the receiver is stopped. Configs
   for the running receiver, or for another radio input (which reopens it), apply as before. The check runs before the
   command does anything (config_refused_over_running_radio()): a scan scope suspended and resumed around a refusal
   puts back the row's polarity and ends the call tracking. A receiver's IF audio input is left to its own restart
   rule. */
static int
cfg_check_input_over_running_radio(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    const char* label = cfg_pcm_input_label(cfg);
    /* While the IF audio input is the input, running or stopped, its restart rule refuses every other source
       (cfg_check_if_audio_live_load(), issue #1027): this remedy would only lead to it. */
    if (!label || !state->rtl_ctx || opts->audio_in_type != AUDIO_IN_RTL || dsd_opts_input_is_if_audio(opts)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: its [input] selects %s while the radio runs; use Input > Switch source to open it, "
             "or stop the receiver, then load the config.\n",
             label);
    ui_set_toast(state, 5,
                 "Refused: this config selects %s while the radio runs; use Switch source, or stop the receiver first",
                 label);
    return UI_CMD_APPLY_FAILED;
}

/* The devices @p cfg selects by name, checked before anything changes: the RTL-SDR's serial (cfg_rtl_selector_valid())
   and the Pulse input and output names (cfg_pulse_names_valid()). UI_CMD_APPLY_COMPLETED, or UI_CMD_APPLY_FAILED with
   the toast saying why. */
static int
cfg_check_device_selectors(dsd_state* state, const dsdneoUserConfig* cfg) {
    /* A file input whose file_path is an input spec (issue #947: an I/Q replay, an I/Q stream or the IF audio input,
       its scheme in any case) is refused whole, as the start and --validate-config refuse it, before anything is
       staged: the session would otherwise save a file input no start opens. */
    const char* file_refusal =
        cfg->has_input && cfg->input_source == DSDCFG_INPUT_FILE ? cfg_live_file_path_refusal(cfg->file_path) : NULL;
    if (file_refusal != NULL) {
        LOG_WARN("Config not applied: [input] %s.\n", file_refusal);
        ui_set_toast(state, 5, "Config not applied: [input] file_path does not open as a file here (see log)");
        return UI_CMD_APPLY_FAILED;
    }
    if (!cfg_rtl_selector_valid(cfg)) {
        ui_set_toast(state, 5, "Config not applied: rtl_serial is not a serial an RTL-SDR can have (see log)");
        return UI_CMD_APPLY_FAILED;
    }
    const char* refused_field = NULL;
    if (!cfg_pulse_names_valid(cfg, &refused_field)) {
        LOG_WARN("Config not applied: its %s does not end within its field (a device name holds at most %d bytes); "
                 "nothing of the config applies.\n",
                 refused_field, DSD_AUDIO_DEVICE_NAME_MAX);
        ui_set_toast(state, 5, "Config not applied: %s was refused (see log)", refused_field);
        return UI_CMD_APPLY_FAILED;
    }
    return UI_CMD_APPLY_COMPLETED;
}

/* The IF keys of a config's [input] (issue #947), refused whole before anything stops or is retained: one outside an IF
   audio [input] (a loaded section that named one without source = "ifaudio", or a C caller's config flagging one
   beside another source; dsd_user_config_if_keys_refused_key()), and a flagged IF lane or orientation no INI text
   gives, which the converter would refuse at the open and a save would write as another
   (dsd_user_config_if_settings_refused_key()). */
static int
cfg_check_if_settings_values(dsd_state* state, const dsdneoUserConfig* cfg) {
    const char* if_key = dsd_user_config_if_keys_refused_key(cfg);
    if (if_key != NULL) {
        LOG_WARN("Config not applied: its [input] names %s, which needs source = \"ifaudio\" in the same section.\n",
                 if_key);
        ui_set_toast(state, 5, "Config not applied: [input] %s needs source = \"ifaudio\"", if_key);
        return UI_CMD_APPLY_FAILED;
    }
    if_key = dsd_user_config_if_settings_refused_key(cfg);
    if (if_key == NULL) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: its [input] %s is not a value a config can hold.\n", if_key);
    ui_set_toast(state, 5, "Config not applied: [input] %s was refused (see log)", if_key);
    return UI_CMD_APPLY_FAILED;
}

/* The IF audio spec a config leaves while one runs (@p running, parsed from the options), into @p out: the config's
   own spec for an ifaudio source, else the running one (no other [input] names an IF key:
   cfg_check_if_settings_values()). 0, or -1 when its keys build none (a refusal of its own reports it). */
static int
cfg_if_audio_spec_after(const dsdneoUserConfig* cfg, const dsd_if_audio_spec* running, dsd_if_audio_spec* out) {
    char text[DSD_IF_AUDIO_SPEC_TEXT_MAX];
    if (cfg->input_source == DSDCFG_INPUT_IFAUDIO) {
        return (dsd_user_config_if_audio_input_spec(cfg, text, sizeof text, NULL, 0U) == 0
                && dsd_if_audio_spec_parse(text, out, NULL, 0U) == 0)
                   ? 0
                   : -1;
    }
    *out = *running;
    return 0;
}

/* Whether a config moves a running IF audio input to another device or FREQ, or to another input (@p opts holds the
   running spec): a source other than ifaudio, or the device and FREQ it leaves (cfg_if_audio_spec_after()). */
static const char*
cfg_if_audio_input_change(const dsd_opts* opts, const dsdneoUserConfig* cfg) {
    if (!cfg->has_input) {
        return NULL;
    }
    if (cfg->input_source != DSDCFG_INPUT_UNSET && cfg->input_source != DSDCFG_INPUT_IFAUDIO) {
        /* Refused as named, even one that would leave the device (a file source with no file_path): a load that names
           another source is refused, whatever else it holds. */
        return "its [input] names another source";
    }
    dsd_if_audio_spec running;
    dsd_if_audio_spec after;
    if (dsd_if_audio_spec_parse(opts->audio_in_dev, &running, NULL, 0U) != 0
        || cfg_if_audio_spec_after(cfg, &running, &after) != 0 || after.freq_hz != running.freq_hz
        || strcmp(after.device, running.device) != 0) {
        return "its device or frequency (if_device, if_freq)";
    }
    return NULL;
}

/* An IF setting a config names other than the one the running IF audio input converts with, named in @p what. A config
   with no [input] names none: its old flags are not read. */
static const char*
cfg_if_settings_change(const dsd_opts* opts, const dsdneoUserConfig* cfg, char* what, size_t what_size) {
    if (!cfg->has_input) {
        return NULL;
    }
    if (cfg->if_hz_is_set && cfg->if_settings.if_hz != opts->real_if.if_hz) {
        DSD_SNPRINTF(what, what_size, "if_hz (%u Hz, running %u Hz)", (unsigned)cfg->if_settings.if_hz,
                     (unsigned)opts->real_if.if_hz);
        return what;
    }
    if (cfg->if_spectrum_is_set && cfg->if_settings.inverted != opts->real_if.inverted) {
        return "if_spectrum";
    }
    if (cfg->if_channel_is_set && cfg->if_settings.lane != opts->real_if.lane) {
        DSD_SNPRINTF(what, what_size, "if_channel (%s, running %s)",
                     dsd_real_if_settings_lane_name(cfg->if_settings.lane),
                     dsd_real_if_settings_lane_name(opts->real_if.lane));
        return what;
    }
    return NULL;
}

/* Whether a config moves the DSP plan an IF audio input runs (its rtl_bw_khz, TETRA's 72 kHz, or the digital resample
   policy, which the stream copies only when it is configured), which re-plans it through a reopen. Of the options the
   radio stream reads only at its configuration (rtl_demod_config.cpp), the decoder frames and the analog kind follow a
   running stream live (the receive profile a mode change publishes); these are the ones a config can change that do
   not. */
static int
cfg_if_audio_rate_changes(const dsd_opts* opts, const dsdneoUserConfig* cfg) {
    if (dsd_user_config_digital_resample_after(cfg, opts->digital_resample_mode) != opts->digital_resample_mode) {
        return 1;
    }
    /* The bandwidth staging takes (apply_cfg_replay_replan()): a source-less [input]'s rtl_bw_khz is not. */
#ifdef USE_RADIO
    const int staged_bw = cfg_uses_rtl_runtime(cfg) && cfg->rtl_bw_khz;
#else
    const int staged_bw = 0; /* no radio input to stage it for */
#endif
    const int bw_after = staged_bw ? dsd_analog_rtl_dsp_bw_or_default(cfg->rtl_bw_khz) : opts->rtl_dsp_bw_khz;
    const int has_mode = cfg->has_mode && dsd_decode_mode_has_preset(cfg->decode_mode);
    const int tetra_after = has_mode ? cfg->decode_mode == DSDCFG_MODE_TETRA : opts->frame_tetra == 1;
    return bw_after != opts->rtl_dsp_bw_khz
           || dsd_input_dsp_target_hz(bw_after, 1, 0, tetra_after)
                  != dsd_input_dsp_target_hz(opts->rtl_dsp_bw_khz, 1, 0, opts->frame_tetra == 1);
}

/* What a config loaded while an IF audio input is the input would change of it (issue #947, D5), named for the log in
   @p what: another input or source, another device or FREQ, an IF setting other than the running one, or a DSP rate
   that re-plans the input. NULL when it changes none of them. */
static const char*
cfg_if_audio_change(const dsd_opts* opts, const dsdneoUserConfig* cfg, char* what, size_t what_size) {
    const char* change = cfg_if_audio_input_change(opts, cfg);
    if (change == NULL) {
        change = cfg_if_settings_change(opts, cfg, what, what_size);
    }
    if (change == NULL && cfg_if_audio_rate_changes(opts, cfg)) {
        change = "its DSP plan (rtl_bw_khz, TETRA's 72 kHz, or digital_resample), which reopens it";
    }
    return change;
}

/* The analog monitor a config leaves an IF audio input on (issue #947): the kind and width staging leaves
   (cfg_analog_kind_after(), cfg_analog_width_after(): an [analog] section without the width resets it to the default),
   asked of the front end, which holds it to the IF band the running stream converts at the rate it runs
   (rtl_stream_check_analog_profile()), or with the input stopped held to that band at the rate it is planned to
   (svc_if_audio_planned_band_refusal(), issue #1027). Refused here, before any section applies, never after staging.
   0 when it fits or no analog monitor runs; -1 when refused (the log says why). */
#ifdef USE_RADIO
static int
cfg_if_audio_monitor_refused(const dsd_opts* opts, const dsd_state* state, const dsdneoUserConfig* cfg) {
    const int kind = cfg_analog_kind_after(opts, cfg);
    if (kind < 0) {
        return 0;
    }
    if (!state->rtl_ctx) {
        /* Selected but stopped (issue #1027): held to its band at the rate it is planned to, as the RTL-SDR row that
           reopens it holds it; a config changes neither the rate nor the IF here (cfg_if_audio_change()). */
        return svc_if_audio_planned_band_refusal(opts, opts->audio_in_dev, kind,
                                                 cfg_analog_width_after(opts, cfg, kind), opts->rtl_dsp_bw_khz, 0, NULL,
                                                 0U)
                   ? -1
                   : 0;
    }
    return rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, kind, cfg_analog_width_after(opts, cfg, kind)) == 0
               ? 0
               : -1;
}
#endif

/* A live config load never starts, stops or restarts a receiver's IF audio input (issue #947, D5): IF audio settings
   change only at a restart. While one is the input, a config that would change it (cfg_if_audio_change()) is refused
   whole, before anything changes, and so is one whose analog monitor (an explicit width, or the default an [analog]
   section without the width resets to) the running IF band cannot carry (cfg_if_audio_monitor_refused()); one that
   keeps its input, IF settings and rate applies, squelch included. While another input runs, a config that selects an
   IF audio input is refused the same way. The menu's input switch is not a config load. */
static int
cfg_check_if_audio_live_load(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    if (dsd_opts_input_is_if_audio(opts)) {
        char what[96];
        const char* change = cfg_if_audio_change(opts, cfg, what, sizeof what);
#ifdef USE_RADIO
        if (change == NULL && cfg_if_audio_monitor_refused(opts, state, cfg) != 0) {
            LOG_WARN("Config not applied: the IF audio input cannot carry its analog monitor (see above).\n");
            ui_set_toast(state, 5,
                         "Config not applied: the receiver's IF band cannot carry its analog width (see log)");
            return UI_CMD_APPLY_FAILED;
        }
#endif
        if (change == NULL) {
            return UI_CMD_APPLY_COMPLETED;
        }
        LOG_WARN("Config not applied: it changes the running IF audio input: %s. IF audio settings change only at a "
                 "restart; restart dsd-neo with this config.\n",
                 change);
        ui_set_toast(state, 5, "Refused: IF audio settings change only at a restart; restart dsd-neo with this config");
        return UI_CMD_APPLY_FAILED;
    }
    if (!cfg_is_if_audio_source(cfg)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: its [input] selects the IF audio input, which opens only at a restart; restart "
             "dsd-neo with this config.\n");
    ui_set_toast(state, 5, "Refused: the IF audio input opens only at a restart; restart dsd-neo with this config");
    return UI_CMD_APPLY_FAILED;
}

/* A live apply that names a digital resample policy other than the one a running fixed-rate stream runs (an I/Q replay
   or a raw I/Q stream it leaves running; the IF audio input's own rule refuses it first) is refused whole (issue
   #1027): the stream copies the policy only when it opens, so the policy takes effect at a restart. That holds when the
   config also moves the stream to another endpoint (review round 3); only a config that replaces the stream with a
   live radio takes it. One that names none keeps the running policy (apply_input_config()). */
static int
cfg_check_fixed_rate_resample(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
#ifdef USE_RADIO
    if (!state->rtl_ctx || opts->audio_in_type != AUDIO_IN_RTL || !dsd_opts_input_rate_is_fixed(opts)
        || dsd_user_config_digital_resample_after(cfg, opts->digital_resample_mode) == opts->digital_resample_mode
        || (cfg_radio_reopen(opts, state, cfg) == CFG_REOPEN_AT_RTL_BW && !cfg_is_fixed_stream_source(cfg))) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: it changes digital_resample, which the running replay or I/Q stream takes only when "
             "it opens; restart dsd-neo with this config.\n");
    ui_set_toast(state, 5, "Refused: digital_resample changes only at a restart; restart dsd-neo with this config");
    return UI_CMD_APPLY_FAILED;
#else
    (void)opts;
    (void)state;
    (void)cfg;
    return UI_CMD_APPLY_COMPLETED;
#endif
}

/* The [input] of @p cfg as the session would take it, checked before anything changes (issues #743, #947): its flagged
   IF values (cfg_check_if_settings_values()), a fixed live stream it names (cfg_check_fixed_stream_input()), the
   IF audio input's live-load rule (cfg_check_if_audio_live_load()) and the fixed-rate stream's resample policy
   (cfg_check_fixed_rate_resample()). */
static int
cfg_check_input_values(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int loaded_file) {
    if (cfg_check_if_settings_values(state, cfg) != UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_FAILED;
    }
    const int stream_rc = cfg_check_fixed_stream_input(opts, state, cfg, loaded_file);
    if (stream_rc != UI_CMD_APPLY_COMPLETED) {
        return stream_rc;
    }
    /* An IF audio [input]'s restart rule has answered already (cfg_check_if_audio_input()). */
    if (!cfg_is_if_audio_source(cfg)) {
        const int if_rc = cfg_check_if_audio_live_load(opts, state, cfg);
        if (if_rc != UI_CMD_APPLY_COMPLETED) {
            return if_rc;
        }
    }
    return cfg_check_fixed_rate_resample(opts, state, cfg);
}

/* Check that the config @p cfg applies, before anything changes. A group file it names in place of the session's is
   loaded here, not installed: @p groups receives it (one reference), for cfg_begin_apply() to install once the calls of
   a scan the config stops have ended under the list they were heard with. @p groups stays NULL otherwise, and on any
   refusal. @p loaded_file is set for a loaded file's config (a whole [input]), clear for a patch. */
/* A config that keeps a running receiver's IF audio input (issue #947) and leaves it a DSP plan its start did not plan
   (TETRA's 72 kHz, another rtl_bw_khz the staging would take) is refused before any section applies: the input keeps
   its rate until a restart (svc_if_audio_replan_refused()), and a refusal at the re-plan would come after the recording
   and other sections were staged. */
static int
cfg_check_if_audio_replan(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
#ifdef USE_RADIO
    if (!dsd_opts_input_is_if_audio(opts) || dsd_user_config_input_sets_device(cfg)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    /* The bandwidth and mode staging takes (apply_cfg_replay_replan(), the [mode] preset). */
    const int bw_khz = cfg_uses_rtl_runtime(cfg) && cfg->rtl_bw_khz ? dsd_analog_rtl_dsp_bw_or_default(cfg->rtl_bw_khz)
                                                                    : opts->rtl_dsp_bw_khz;
    const int tetra = (cfg->has_mode && dsd_decode_mode_has_preset(cfg->decode_mode))
                          ? cfg->decode_mode == DSDCFG_MODE_TETRA
                          : opts->frame_tetra == 1;
    char why[128];
    if (!svc_if_audio_replan_refused(opts, state, bw_khz, tetra, why, sizeof why)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: %s.\n", why);
    ui_set_toast(state, 5, "Config not applied: %s", why);
    return UI_CMD_APPLY_FAILED;
#else
    (void)opts;
    (void)state;
    (void)cfg;
    return UI_CMD_APPLY_COMPLETED;
#endif
}

/* A config's input checks before anything changes: its [input] values, the fixed live stream it names and the IF audio
   live-load rule (cfg_check_input_values()), then a DSP plan a running IF audio input it keeps cannot take
   (cfg_check_if_audio_replan(), which the live-load rule has answered first). */
static int
cfg_check_input_rules(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int loaded_file) {
    const int stream_rc = cfg_check_input_values(opts, state, cfg, loaded_file);
    if (stream_rc != UI_CMD_APPLY_COMPLETED) {
        return stream_rc;
    }
    return cfg_check_if_audio_replan(opts, state, cfg);
}

static int
cfg_prepare_runtime_apply(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int loaded_file,
                          dsd_tg_policy_store** groups) {
    if (!cfg_airspy_settings_valid(cfg)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (cfg_check_device_selectors(state, cfg) != UI_CMD_APPLY_COMPLETED) {
        return UI_CMD_APPLY_FAILED;
    }
    const int stream_rc = cfg_check_input_rules(opts, state, cfg, loaded_file);
    if (stream_rc != UI_CMD_APPLY_COMPLETED) {
        return stream_rc;
    }
    const int family_rc = cfg_check_receive_family(opts, state, cfg);
    if (family_rc != UI_CMD_APPLY_COMPLETED) {
        return family_rc;
    }
    /* Refused before any mutation: the conventional scanner and a trunk-scan
     * coordinator are exclusive tuner owners (same rule as the scanner toggle). */
    if (cfg->has_trunking && cfg->trunk_scanner && !cfg->trunk_enabled && opts->trunk_scan_enabled == 1) {
        ui_set_toast(state, 3, "Trunk scan active: conventional scanner unavailable");
        return UI_CMD_APPLY_FAILED;
    }
    const int next_start_rc = cfg_check_next_start(opts, state, cfg);
    if (next_start_rc != UI_CMD_APPLY_COMPLETED) {
        return next_start_rc;
    }
    if (!cfg->has_trunking || !cfg->trunk_group_csv[0]) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (!memchr(cfg->trunk_group_csv, 0, sizeof cfg->trunk_group_csv)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (strcmp(opts->group_in_file, cfg->trunk_group_csv) == 0) {
        return UI_CMD_APPLY_COMPLETED;
    }
    if (svc_load_group_list(opts, cfg->trunk_group_csv, groups, NULL) != 0) {
        ui_set_toast(state, 4, "Config not applied: group list could not be loaded");
        return UI_CMD_APPLY_FAILED;
    }
    return UI_CMD_APPLY_COMPLETED;
}

/* The settings whose lifecycle startup owns (cfg_restore_lifecycle_owned()), as the session ran them before a config
   was staged over them. */
typedef struct {
    dsd_frontend_kind frontend_kind;
    int trunk_scan_enabled;
    int trunk_scan_idle_dwell_ms;
    int trunk_scan_activity_hold_ms;
    dsd_trunk_scan_list_spec trunk_scan_lists[DSD_TRUNK_SCAN_MAX_LISTS];
    int trunk_scan_list_count;
    char chan_in_file[sizeof(((dsd_opts*)0)->chan_in_file)];
    char p25_bandplan_in_file[sizeof(((dsd_opts*)0)->p25_bandplan_in_file)];
} cfg_lifecycle_owned;

static void
cfg_capture_lifecycle_owned(const dsd_opts* opts, cfg_lifecycle_owned* out) {
    out->frontend_kind = opts->frontend_kind;
    out->trunk_scan_enabled = opts->trunk_scan_enabled;
    out->trunk_scan_idle_dwell_ms = opts->trunk_scan_idle_dwell_ms;
    out->trunk_scan_activity_hold_ms = opts->trunk_scan_activity_hold_ms;
    DSD_MEMCPY(out->trunk_scan_lists, opts->trunk_scan_lists, sizeof out->trunk_scan_lists);
    out->trunk_scan_list_count = opts->trunk_scan_list_count;
    DSD_SNPRINTF(out->chan_in_file, sizeof out->chan_in_file, "%s", opts->chan_in_file);
    DSD_SNPRINTF(out->p25_bandplan_in_file, sizeof out->p25_bandplan_in_file, "%s", opts->p25_bandplan_in_file);
}

/* What a config apply asked to change that only a restart puts in place (cfg_restore_lifecycle_owned(),
   cfg_note_restart_required()). */
enum {
    CFG_RESTART_FRONTEND = 1 << 0,
    CFG_RESTART_TRUNK_SCAN = 1 << 1,
    CFG_RESTART_TRUNK_SCAN_LIST = 1 << 2,
    CFG_RESTART_CHANNEL_MAP = 1 << 3,
    CFG_RESTART_BAND_PLAN = 1 << 4,
    CFG_RESTART_AIRSPY_INPUT = 1 << 5,
};

/* Put the path @p before back into @p live (@p size bytes), the running one, and keep the one the config set as @p next
   for the next start (bit @p bit of @p pending): every save writes it (dsd_opts_next_start). A config that names the
   running path again (@p named) drops what was waiting. Nonzero when the config had changed it. */
static int
cfg_defer_path(char* live, size_t size, const char* before, int named, uint32_t* pending, uint32_t bit, char* next) {
    const int changed = strcmp(live, before) != 0;
    if (changed) {
        DSD_SNPRINTF(next, size, "%s", live);
        *pending |= bit;
    } else if (named) {
        *pending &= ~bit;
    }
    DSD_SNPRINTF(live, size, "%s", before);
    return changed;
}

/* The same for the trunk-scan list spec (issue #697), deferred whole: paths and start states. What the config names is
   put over the spec a save would write, the one waiting for the next start when there is one, so a config naming
   lists_off alone keeps the paths an earlier apply left waiting; the running lists are put back. */
static int
cfg_defer_trunk_scan_lists(dsd_opts* opts, const dsdneoUserConfig* cfg, const cfg_lifecycle_owned* before) {
    DSD_MEMCPY(opts->trunk_scan_lists, before->trunk_scan_lists, sizeof opts->trunk_scan_lists);
    opts->trunk_scan_list_count = before->trunk_scan_list_count;
    if (!cfg->has_trunk_scan || !dsd_user_config_names_trunk_scan_lists(cfg)) {
        return 0; /* names none of them: what waits, waits */
    }
    /* Composed in place: the next-start copy is read only while its bit is set. */
    dsd_opts_next_start* next = &opts->next_start;
    if ((next->pending & DSD_NEXT_START_TRUNK_SCAN_TARGETS) == 0U) {
        DSD_MEMCPY(next->trunk_scan_lists, before->trunk_scan_lists, sizeof next->trunk_scan_lists);
        next->trunk_scan_list_count = before->trunk_scan_list_count;
    }
    dsd_user_config_compose_trunk_scan_lists(cfg, next->trunk_scan_lists, &next->trunk_scan_list_count);
    if (dsd_trunk_scan_lists_equal(next->trunk_scan_lists, next->trunk_scan_list_count, before->trunk_scan_lists,
                                   before->trunk_scan_list_count)) {
        next->pending &= ~DSD_NEXT_START_TRUNK_SCAN_TARGETS; /* names the running lists again */
        return 0;
    }
    next->pending |= DSD_NEXT_START_TRUNK_SCAN_TARGETS;
    return 1;
}

/* The same for a number. */
static int
cfg_defer_int(int* live, int before, int named, uint32_t* pending, uint32_t bit, int* next) {
    const int changed = *live != before;
    if (changed) {
        *next = *live;
        *pending |= bit;
    } else if (named) {
        *pending &= ~bit;
    }
    *live = before;
    return changed;
}

/*
 * Settings whose lifecycle startup owns. The frontend kind belongs to startup and
 * ui_start/ui_stop: runtime config/profile loads may carry persisted frontend
 * defaults, but flipping it live can strand an active frontend session before the
 * UI thread has a chance to shut it down. The trunk-scan coordinator is likewise
 * only installed at startup, and its flag must keep saying whether one is
 * installed: the scanner-exclusivity refusals and P25 recovery admission read it
 * (#554). The channel map is imported at startup only (a config apply copies its
 * path and nothing more), so another path would have the next save write a map the
 * session never ran while the decoder keeps the rows it loaded (issue #671). A running
 * coordinator also loaded its target list and resolved the list's dwell and hold
 * defaults at startup, and refused the global band plan then (each target names its
 * own), so under it those are the coordinator's too. All of them are put back after
 * the config is applied, and what the config set instead waits for the next start
 * (dsd_opts::next_start): every save writes it, so the restart the toast asks for runs
 * it. The CFG_RESTART_* mask returned names those the config asked to change, which
 * the caller reports as restart-required.
 */
static int
cfg_restore_lifecycle_owned(dsd_opts* opts, const dsdneoUserConfig* cfg, const cfg_lifecycle_owned* before) {
    dsd_opts_next_start* next = &opts->next_start;
    int changed = 0;
    /* Staging sets the frontend only with the section that carries it; the config names it either way. */
    int frontend = cfg->frontend_kind_is_set ? (int)cfg->frontend_kind : (int)before->frontend_kind;
    int next_frontend = (int)next->frontend_kind;
    if (cfg_defer_int(&frontend, (int)before->frontend_kind, cfg->frontend_kind_is_set, &next->pending,
                      DSD_NEXT_START_FRONTEND, &next_frontend)) {
        changed |= CFG_RESTART_FRONTEND;
    }
    opts->frontend_kind = (dsd_frontend_kind)frontend;
    next->frontend_kind = (dsd_frontend_kind)next_frontend;
    if (cfg_defer_int(&opts->trunk_scan_enabled, before->trunk_scan_enabled, cfg->has_trunk_scan, &next->pending,
                      DSD_NEXT_START_TRUNK_SCAN, &next->trunk_scan_enabled)) {
        changed |= CFG_RESTART_TRUNK_SCAN;
    }
    if (cfg_defer_path(opts->chan_in_file, sizeof opts->chan_in_file, before->chan_in_file,
                       cfg->has_trunking && cfg->trunk_chan_csv[0], &next->pending, DSD_NEXT_START_CHANNEL_MAP,
                       next->chan_in_file)) {
        changed |= CFG_RESTART_CHANNEL_MAP;
    }
    if (before->trunk_scan_enabled == 1) {
        int list_changed = cfg_defer_trunk_scan_lists(opts, cfg, before);
        list_changed |=
            cfg_defer_int(&opts->trunk_scan_idle_dwell_ms, before->trunk_scan_idle_dwell_ms, cfg->has_trunk_scan,
                          &next->pending, DSD_NEXT_START_TRUNK_SCAN_IDLE_DWELL, &next->trunk_scan_idle_dwell_ms);
        list_changed |=
            cfg_defer_int(&opts->trunk_scan_activity_hold_ms, before->trunk_scan_activity_hold_ms, cfg->has_trunk_scan,
                          &next->pending, DSD_NEXT_START_TRUNK_SCAN_ACTIVITY_HOLD, &next->trunk_scan_activity_hold_ms);
        changed |= list_changed ? CFG_RESTART_TRUNK_SCAN_LIST : 0;
        if (cfg_defer_path(opts->p25_bandplan_in_file, sizeof opts->p25_bandplan_in_file, before->p25_bandplan_in_file,
                           cfg->has_trunking && cfg->trunk_p25_bandplan_csv[0], &next->pending,
                           DSD_NEXT_START_BAND_PLAN, next->p25_bandplan_in_file)) {
            changed |= CFG_RESTART_BAND_PLAN;
        }
    }
    return changed;
}

/*
 * Say which settings of an applied config wait for a restart (@p causes, a CFG_RESTART_* mask), on the status line
 * every frontend shows: "Config applied; restart to use the new trunk scan list". Set before the rest
 * of the apply runs, so a rollback's toast replaces it (that apply fails); one that applies after all keeps it beside
 * whatever else it said (cfg_keep_restart_note()). The names go to @p names (@p size bytes), "" with no cause.
 */
static void
cfg_note_restart_required(dsd_state* state, int causes, char* names, size_t size) {
    static const struct {
        int cause;
        const char* name;
    } k_names[] = {
        {CFG_RESTART_FRONTEND, "frontend"},
        {CFG_RESTART_TRUNK_SCAN, "trunk scan setting"},
        {CFG_RESTART_TRUNK_SCAN_LIST, "trunk scan list"},
        {CFG_RESTART_CHANNEL_MAP, "channel map"},
        {CFG_RESTART_BAND_PLAN, "band plan"},
        {CFG_RESTART_AIRSPY_INPUT, "Airspy input"},
    };

    names[0] = '\0';
    size_t used = 0U;
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        if ((causes & k_names[i].cause) == 0 || used >= size) {
            continue;
        }
        const int n = DSD_SNPRINTF(names + used, size - used, "%s%s", used ? ", " : "", k_names[i].name);
        used += n > 0 ? (size_t)n : 0U;
    }
    if (used > 0U) {
        ui_set_toast(state, 5, "Config applied; restart to use the new %s", names);
    }
}

/*
 * A config apply that needs a restart and applied: the log says what waits. When something it ran said something else
 * on the status line after the restart note (a resume that stays paused, a refused width), both are kept, the restart
 * cause last; when both do not fit, the other message stays and points at the log, which has the restart cause.
 */
static void
cfg_keep_restart_note(dsd_state* state, const char* names) {
    /* Logged here, where the apply is known to have applied (a rollback returns before), and before any toast that
       points at the log. */
    LOG_INFO("Config applied; restart to use the new %s.\n", names);
    char note[sizeof state->ui_msg];
    DSD_SNPRINTF(note, sizeof note, "Config applied; restart to use the new %s", names);
    if (strcmp(state->ui_msg, note) == 0) {
        return;
    }
    char other[sizeof state->ui_msg];
    DSD_SNPRINTF(other, sizeof other, "%s", state->ui_msg);
    if (strlen(other) + strlen("; restart to use the new ") + strlen(names) < sizeof state->ui_msg) {
        ui_set_toast(state, 5, "%s; restart to use the new %s", other, names);
    } else {
        ui_set_toast(state, 5, "%s; restart needed (see log)", other);
    }
}

/* Who owns the tuner, as dsd_opts::trunk_enable and scanner_mode say (issue #671, F11). */
typedef struct {
    int trunk_enable;
    int scanner_mode;
} cfg_scan_owner;

/* Staging a [trunking] section writes the tuner owner it names into the live options. That owner is decided last
   (cfg_settle_scan_owner()), once the input and receive profile are reconciled, so nothing in between reads an owner
   half applied: a paused -Y scan flagged running with no row installed, or trunking on over a paused trunk scan's
   manual frequency. Returns the staged owner and puts @p before back. */
static cfg_scan_owner
cfg_take_scan_owner(dsd_opts* opts, const cfg_scan_owner* before) {
    const cfg_scan_owner staged = {opts->trunk_enable, opts->scanner_mode};
    opts->trunk_enable = before->trunk_enable;
    opts->scanner_mode = before->scanner_mode;
    return staged;
}

/* Under a trunk scan each target's type sets the live trunking flag while it is parked, so [trunking] enabled = true
   is the setting the coordinator puts back at shutdown and a save writes (B6), never the live flag: a paused scan
   stays untrunked on the operator's frequency. A false one leaves it, as staging leaves the live flag outside a scan.
   A coordinator is installed at startup only, so the flag says whether one runs. */
static void
cfg_store_configured_trunking(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    if (opts->trunk_scan_enabled == 1 && cfg->has_trunking && cfg->trunk_enabled) {
        (void)dsd_engine_trunk_scan_set_configured_trunk_enable(state, 1);
    }
}

/*
 * The last step of a config apply (F11): the tuner owner the config names (@p owner, cfg_take_scan_owner()) takes the
 * tuner. A trunk scan keeps it whatever the config says: the live flags stay as the coordinator set them. A -Y scan the
 * operator paused (issue #671) follows the rules a frontend's controls follow: a config without [trunking] keeps the
 * pause, and so does one whose input did not come up (@p applied 0: the session is back on the input it paused on);
 * trunking on or the scanner off stop it, and the owner the config names takes over; the scanner on resumes it, which
 * stays paused, with the reason on the status line, when no row can be tuned. Another channel map changes none of
 * this: it waits for a restart (cfg_restore_lifecycle_owned()). Otherwise the config's owner is the
 * session's: a running -Y scan the config turned off leaves its scope once the command has run
 * (ui_cmd_leaves_scanner_scope()). A fixed live stream (a raw I/Q stream) cannot retune (issue #743, D8): when the
 * input that runs at the end is one, the owner stays as cfg_take_scan_owner() put it back. A config naming a stream
 * beside trunking or the scanner is refused before anything changes (cfg_check_next_start()), so this holds for an
 * apply whose new input did not start and put the stream back (@p applied 0), which would otherwise leave trunking or a
 * -Y scan on over it. The caller holds the P25 SM tick guard (a guarded command).
 */
static void
cfg_settle_scan_owner(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const cfg_scan_owner* owner,
                      const cfg_lifecycle_owned* before, int applied) {
    if (before->trunk_scan_enabled == 1 || dsd_opts_input_is_fixed_stream(opts)) {
        return;
    }
    if (state->lcn_scan_paused) {
        if (!cfg->has_trunking || !applied) {
            return;
        }
        if (owner->scanner_mode == 1) {
            (void)svc_resume_channel_scan(opts, state);
            return;
        }
        (void)svc_leave_channel_scan(opts, state);
        dsd_scan_keys_leave(state);
    }
    if (owner->scanner_mode == 1 && opts->scanner_mode != 1) {
        /* The scanner turned on takes a walk off the scan still waiting on its tune as its own, as `y` does, and keeps
           a hold kept across the stop only where the receiver is (issue #644). */
        dsd_engine_channel_scan_config_start(opts, state);
    }
    opts->trunk_enable = owner->trunk_enable;
    opts->scanner_mode = owner->scanner_mode;
}

/*
 * A [mode] that moves a running session between the analog monitor and a digital decoder needs what
 * DSD_APP_CMD_DECODE_MODE_SET does for the same move: the sink the new family writes to, the part-collected analog
 * monitor block of the old family's samples dropped, and on an RTL front end the receive-family switch with symbol
 * timing at the live demod rate (decode_mode_republish()). Without it the front end stays on the old family's
 * demodulator. A [mode] that stays inside its family keeps the config-apply behaviour it had, except that a digital
 * mode writing raw audio (an EDACS session, or the -8 source monitor) gets the raw sink a session started in another
 * digital mode never opened, as DECODE_MODE_SET gives it (dsd_audio_ensure_digital_output() is idempotent), and that
 * the digital modes it configures are noted with an RTL front end, as DECODE_MODE_SET notes them
 * (svc_note_digital_decode_modes()): after a live switch onto the digital family they pick the FSK channel profile the
 * front end's CQPSK toggle returns to.
 */
/* The receive profile the configured options ask a front end for: whether it is the analog monitor, its kind, and the
   configured width of that kind (issue #524). */
typedef struct {
    int analog_only;
    int analog_kind;
    int width_hz;
} cfg_rx_profile;

static cfg_rx_profile
cfg_rx_profile_of(const dsd_opts* opts) {
    const cfg_rx_profile p = {opts->analog_only ? 1 : 0, opts->analog_demod, dsd_opts_analog_width_hz(opts)};
    return p;
}

/* Still on the analog monitor: a switch between FM and AM moves the front end onto the other kind between blocks, and
   one it refuses at once goes back to the mode the session had, as DECODE_MODE_SET's does, failing the apply (one
   refused where it lands is put back by the next drain); a new width of the kind in force is a width-only change, put
   back when the front end refuses it after all (a retune moved the rate since cfg_check_receive_family()). */
static int
apply_cfg_analog_profile_change(dsd_opts* opts, dsd_state* state, const cfg_rx_profile* before) {
    if (opts->m17encoder == 1) {
        return 0;
    }
    if (opts->analog_demod != before->analog_kind) {
        if (opts->audio_in_type != AUDIO_IN_RTL) {
            return 0;
        }
        /* The part-collected monitor block holds the old kind's audio, as decode_mode_apply_value() drops it. */
        dsd_symbol_analog_block_reset(state);
        /* The new kind's channel is its request's (issue #899), as DECODE_MODE_SET's. */
        (void)dsd_squelch_analog_default_sync(opts, state);
        ui_arm_analog_entry(opts, state, 1, before->analog_kind);
        return (decode_mode_republish(opts, state, dsd_infer_decode_mode_preset(opts)) != 0
                && ui_revert_analog_entry(opts, state, dsd_opts_analog_width_hz(opts), NULL))
                   ? -1
                   : 0;
    }
    return dsd_opts_analog_width_hz(opts) != before->width_hz
               ? ui_publish_analog_bandwidth(opts, state, before->width_hz)
               : 0;
}

static int
apply_cfg_receive_family_change(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg,
                                const cfg_rx_profile* before) {
    const int analog_only = opts->analog_only ? 1 : 0;
    const int old_analog_only = before->analog_only;
    int rc = 0;
    if (analog_only && old_analog_only) {
        rc = apply_cfg_analog_profile_change(opts, state, before);
    }
    if (!cfg->has_mode) {
        return rc;
    }
    if (analog_only == old_analog_only) {
        if (!analog_only && (dsd_edacs_session(opts, state) || opts->monitor_input_audio == 1)) {
            (void)dsd_audio_ensure_digital_output(opts, state);
        }
        svc_note_digital_decode_modes(opts, state);
        return rc;
    }
    if (analog_only) {
        (void)dsd_audio_ensure_analog_output(opts);
    } else {
        (void)dsd_audio_ensure_digital_output(opts, state);
    }
    dsd_symbol_analog_block_reset(state);
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        /* The new family's channel is the family request's (issue #899), as DECODE_MODE_SET's: the analog default onto
           the monitor, the session's own off it. */
        (void)dsd_squelch_analog_default_sync(opts, state);
        /* A switch onto the monitor the front end refuses at once goes back to the mode the session had, as
           DECODE_MODE_SET's does, and fails the apply; one refused where it lands is put back by the next drain. */
        ui_arm_analog_entry(opts, state, old_analog_only && opts->m17encoder != 1, before->analog_kind);
        if (decode_mode_republish(opts, state, cfg->decode_mode) != 0
            && ui_revert_analog_entry(opts, state, dsd_opts_analog_width_hz(opts), NULL)) {
            rc = -1;
        }
    }
    return rc;
}

/* Whether a config apply's new input, opened with no stream running before it, runs but refuses the scan row on air,
   which the apply reported ("Config applied; the scan row cannot run: ...": ui_cfg_settle_reopen() returned 1, issue
   #578). Set by the apply (ui_cfg_note_refused_row()) and taken, once the command has run, for the resume of the scope
   it ran under (ui_scope_stream_of()). */
static int g_cfg_row_refusal_reported;

#ifdef USE_RADIO
/* A config apply whose new input, with no stream running before it, runs but refuses the scan row on air
   (ui_cfg_settle_reopen() returned @p radio_rc 1): the input and the whole config stay, its [mode] and [analog] widths
   included, and the toast says the row cannot run. That stream opened on the config's receive side, so a switch onto
   the analog monitor, or between FM and AM, the config made (apply_cfg_receive_family_change()) has nothing left for
   the front end to refuse: it is dropped. The row's own refusal when the scope resumes is the one the toast reports, so
   it is noted for the resume (g_cfg_row_refusal_reported), which then puts back neither the mode the session had
   (ui_revert_analog_entry()) nor the width from before a config that set the one the row runs (issue #578). */
static void
ui_cfg_note_refused_row(dsd_opts* opts, dsd_state* state, int radio_rc) {
    if (radio_rc > 0) {
        ui_analog_entry_settled(opts, state);
        g_cfg_row_refusal_reported = 1;
    }
}
#endif

/* A config apply that moved the input is an input switch like the commands that make one
   (ui_input_left(): the tone heard before it goes, issue #522, and so does an I/Q replay's
   capture clock, issue #572; the input level too, except from one radio input to another, whose
   stream start decides), and one that changed the decode mode a decode-mode change, which
   forgets the tone too. Out of the analog monitor nothing else forgets it before the row can
   come back, since no monitor block need arrive in between. An unrelated settings change keeps
   it, including the mode every runtime apply restates. A decode-mode change also withdraws the
   proof that the carrier is P25 from the CQPSK timing loop, as the command's acquisition reset
   does (dsd_frame_sync_reset_acquisition()). */
static void
cfg_forget_rx_tone_on_boundary(dsd_opts* opts, dsd_state* state, int old_audio_in_type, const char* old_audio_in_dev,
                               dsdneoUserDecodeMode old_decode_mode) {
    if (opts->audio_in_type != old_audio_in_type
        || strncmp(old_audio_in_dev, opts->audio_in_dev, sizeof opts->audio_in_dev) != 0) {
        if (old_audio_in_type == AUDIO_IN_RTL && opts->audio_in_type == AUDIO_IN_RTL) {
            /* Radio to radio: the spec moves with the tuning and gain too. Whether the level and its warning's
               cooldown go is the stream start's to say, which tells another source from the same one
               (dsd_engine_note_stream_source()). */
            ui_input_left_keep_level(opts, state);
        } else {
            ui_input_left(opts, state);
        }
    } else if (dsd_infer_decode_mode_preset_exact(opts) != old_decode_mode) {
        dsd_analog_rx_reset(state);
        dsd_rtl_stream_metrics_hook_forget_p25_proof();
    }
}

/* The apply commits here, past everything before it that can put the session back: a [mode] that stands leaves TETRA
   unless it is TETRA, once a switch onto the monitor the front end has still to take or refuse has settled, and one
   put back (a reopen that failed, a switch onto the monitor refused at once) finds the TETRA session whole
   (dsd_stage_user_config_to_opts()). What the receiver decodes with then, against @p old_mode_key from before the apply,
   says whether the config moved the tuning (issue #903): one put back moved nothing. */
static void
cfg_commit_mode(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int old_edacs_session,
                uint32_t old_mode_key) {
    if (cfg->has_mode) {
        ui_commit_mode_change(opts, state);
    }
    /* A [mode], or an EDACS addressing mode the config set with or without one. */
    ui_commit_mode_identity(opts, state);
    ui_commit_mode_tuning(opts, state, old_mode_key);
    /* A config that leaves the session an EDACS one it was not (edacs_ea, with or without a decode key, an
       EDACS/ProVoice [mode]) gets what startup gives one, as the EA toggle does; read after any rollback put the receive
       side back. */
    if (!old_edacs_session && dsd_edacs_session(opts, state)) {
        (void)dsd_edacs_session_trunked_monitor_off(opts, state);
        /* And the raw sink (or UDP port + 2) its analog calls play on, which plain Auto did not open at start: a
           decode key's family change opened the sinks the mode writes already (apply_cfg_receive_family_change()). */
        if (!cfg->has_mode) {
            (void)dsd_audio_ensure_digital_output(opts, state);
        }
    }
}

/* The options a config's [recording] stages (issue #708), as the session ran them. */
typedef struct {
    int dmr_stereo_wav;
    int static_wav_file;
    char dir[sizeof(((dsd_opts*)0)->wav_out_dir)];
    char wav_out_file[sizeof(((dsd_opts*)0)->wav_out_file)];
    char raw_path[sizeof(((dsd_opts*)0)->wav_out_file_raw)];
    int preroll_ms;
} cfg_recording;

static void
cfg_recording_of(const dsd_opts* opts, cfg_recording* out) {
    out->dmr_stereo_wav = opts->dmr_stereo_wav;
    out->static_wav_file = opts->static_wav_file;
    DSD_SNPRINTF(out->dir, sizeof out->dir, "%s", opts->wav_out_dir);
    DSD_SNPRINTF(out->wav_out_file, sizeof out->wav_out_file, "%s", opts->wav_out_file);
    DSD_SNPRINTF(out->raw_path, sizeof out->raw_path, "%s", opts->wav_out_file_raw);
    out->preroll_ms = opts->analog_record_preroll_ms;
}

/*
 * A config's [recording] (issue #708): staging writes the mode, folder and paths it names and opens and closes nothing,
 * so what it staged becomes the target of the one recording transition (svc_recording_transition()), with the
 * session's options put back first. A component the config leaves as it was is left alone (a slot waiting to reopen
 * waits for its call end); a file that does not open changes nothing and fails the apply with a toast, the rest of the
 * config applied. Returns 0 or -1. The caller holds the P25 SM tick guard (a config apply writes the policy store).
 */
static int
apply_cfg_recording(dsd_opts* opts, dsd_state* state, const cfg_recording* before) {
    svc_recording_target target;
    svc_recording_current(opts, &target);
    opts->dmr_stereo_wav = before->dmr_stereo_wav;
    opts->static_wav_file = before->static_wav_file;
    DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", before->dir);
    DSD_SNPRINTF(opts->wav_out_file, sizeof opts->wav_out_file, "%s", before->wav_out_file);
    DSD_SNPRINTF(opts->wav_out_file_raw, sizeof opts->wav_out_file_raw, "%s", before->raw_path);
    /* A changed NFM pre-roll (issue #668) takes effect here, as its command does, whatever the transition does. */
    if (opts->analog_record_preroll_ms != before->preroll_ms) {
        dsd_engine_analog_call_preroll_changed(opts, state);
    }
    char failed[sizeof target.dir + 32];
    if (svc_recording_transition(opts, state, &target, failed, sizeof failed) != 0) {
        LOG_ERROR("Config: recording unchanged: did not open %s\n", failed);
        // The reason before the file: a long path is cut at the toast's end, never the words that say what failed.
        ui_set_toast(state, 5, "Config applied, recording unchanged: did not open %s", failed);
        return -1;
    }
    return 0;
}

/* The config apply command running now applied (cfg_settle_autosave(): kept, completed or waiting for a restart), and a
   loaded file's was adopted: cleared before each command runs, read once it has its final result
   (cfg_finish_config_command(), issue #1024). */
static int g_cfg_apply_applied;

/* Why the radio input of the config apply running now failed, as the status line said it, and the line's count then
   (issue #1174). What the apply does after it can say something of its own there (an output that did not open, a scan
   row put back): the radio's failure is the last word (cfg_say_radio_failure()). "" for none. */
static struct {
    char text[sizeof(((dsd_state*)0)->ui_msg)];
    uint32_t msg_seq;
} g_cfg_radio_failure;

static void
cfg_keep_radio_failure(const dsd_state* state) {
    DSD_SNPRINTF(g_cfg_radio_failure.text, sizeof g_cfg_radio_failure.text, "%s", state->ui_msg);
    g_cfg_radio_failure.msg_seq = state->ui_msg_seq;
}

static void
cfg_say_radio_failure(dsd_state* state) {
    if (g_cfg_radio_failure.text[0] != '\0' && state->ui_msg_seq != g_cfg_radio_failure.msg_seq) {
        ui_set_toast(state, 5, "%s", g_cfg_radio_failure.text);
        g_cfg_radio_failure.msg_seq = state->ui_msg_seq;
    }
}

/*
 * A config that changed the session but did not apply in full (issue #947): its input, its output, its recording or
 * its radio input failed, and the rest of it is in force, so the session runs a mix no file holds. The exit autosave
 * would write that mix into the session's autosave file, or, on a reload of that file, into the file just edited. So
 * autosave is off for the rest of the session, as a profile load turns it off: no later load, however it applies, and
 * no save turns it back on (cfg_adopt_loaded_autosave(), ui_cmd_handle_config_metadata_set()); a save still writes the
 * file it names. When this turns autosave off (it was on), the log says so once, with @p what the config left (the
 * input that runs, if any), and with @p say_on_status the status line says so after what the apply said there, the end
 * of a long message giving way to it: each failure that comes here with it has said on the status line what it was.
 * Returns whether it was on.
 */
/* The status line's message with @p note before it: a message that names a long path would push a note after it out of
   the rows a frontend shows. */
static void
cfg_toast_prepend_note(dsd_state* state, const char* note) {
    char said[sizeof state->ui_msg];
    DSD_SNPRINTF(said, sizeof said, "%s", state->ui_msg);
    ui_set_toast(state, 5, "%s%s", note, said);
}

static int
cfg_turn_autosave_off(dsd_state* state, const char* what, int say_on_status) {
    const int was_on = state->config_autosave_enabled != 0;
    state->config_autosave_enabled = 0;
    state->config_autosave_off_session = 1;
    if (!was_on) {
        return 0;
    }
    LOG_WARN("Config: autosave is off for the rest of this session: %s, and the rest of the config applied, a mix no "
             "config file holds. Save the config to keep this session's settings.\n",
             what);
    if (say_on_status) {
        ui_toast_append_whole(state, "; autosave off for this session");
    }
    return 1;
}

/*
 * The receiver refused a request and the decoder put a setting back (a mode or width the front end did not take, at once
 * or where the request landed, during a scan scope's resume or not). After a config file loaded this session that
 * setting may be one the file set, so the session no longer runs the file the exit autosave would write over (issue
 * #1024): autosave goes off for the session. Fail closed: no request says whose change it carries, so a refused manual
 * edit after a load counts too. The log says so; the status line keeps the receiver's own reason whole.
 */
static void
cfg_note_receiver_put_back(dsd_state* state) {
    if (!state || !state->config_file_loaded_session || state->config_autosave_off_session) {
        return;
    }
    if (!cfg_turn_autosave_off(state, "the receiver refused a setting after a config file loaded, and it was put back",
                               0)) {
        /* Off already (a profile load): it stays off now, which a later Save as would have turned back on. */
        LOG_WARN("Config: autosave stays off for the rest of this session: the receiver refused a setting after a "
                 "config file loaded, and it was put back.\n");
    }
    /* The frontends read snapshots: the autosave state goes out with the settings put back. */
    dsd_telemetry_publish_snapshot(state);
}

/* A drain's put-backs since @p seen (svc_setting_put_back_count()): any turns autosave off after a config file loaded
   (cfg_note_receiver_put_back()). Returns whether there were any. */
static int
cfg_note_put_backs_since(dsd_state* state, unsigned int* seen) {
    const unsigned int now = svc_setting_put_back_count();
    if (now == *seen) {
        return 0;
    }
    *seen = now;
    cfg_note_receiver_put_back(state);
    return 1;
}

/* The hold starting (@p held 1) or lifting, the frontend's notice of it (the log says it, with why:
   dsd_config_composition_judge()): one toast, after the message since the drain's last check when @p said (a command's
   own, or the receiver's refusal of a setting it put back). With autosave off only a save is refused, and the words say
   which. A lift while a config load that did not apply still holds the exit autosave (dsd_config_load_guard_held(), a
   hold of its own) says only that a save works again. */
static void
cfg_note_saved_composition(dsd_state* state, int held, int said) {
    const int autosave = state->config_autosave_enabled != 0;
    if (held) {
        if (said) {
            ui_toast_append_whole(state, autosave
                                             ? "; exit autosave held: the saved IF input cannot carry it (see log)"
                                             : "; a save is refused: the saved IF input cannot carry it (see log)");
        } else {
            ui_set_toast(state, 5, "%s: the replay's saved IF input cannot carry the analog width (see log)",
                         autosave ? "Exit autosave held" : "Config saves refused");
        }
        return;
    }
    const int load_held = autosave && dsd_config_load_guard_held();
    if (said) {
        ui_toast_append_whole(state, load_held  ? "; the config saves again (exit autosave still held, see log)"
                                     : autosave ? "; exit autosave resumes"
                                                : "; the config saves again");
    } else if (load_held) {
        ui_set_toast(state, 3,
                     "Config saves again: the saved config can be written again; exit autosave still held "
                     "(see log)");
    } else {
        ui_set_toast(state, 3, "%s: the saved config can be written again",
                     autosave ? "Exit autosave resumes" : "Config saves again");
    }
}

/*
 * The config an I/Q replay's session would save (issue #1027, D16): the [input] the replay keeps for its saves
 * (issue #947 keeps a loaded IF audio input there) beside the session's settings, dry-run through the save's own check
 * of that IF audio input's analog monitor (dsd_config_composition_judge(), which sets the hold and logs it). Nothing is
 * refused: the replay runs what it runs. While that config fails, the exit autosave is held (dsd_state::
 * config_composition, read by the engine's exit autosave beside the load guard, which it leaves alone), and a save
 * refuses it too. One toast says so when it starts, after the message given since @p msg_seq_before when @p follows
 * (a command's own, or a refusal the settle reported), and one when a later change makes the config whole again. The
 * run's start judges it first, with or without a frontend (dsd_config_composition_judge_start()); here after every
 * command (a config apply's kept [input] settled, a width, mode or bandwidth change, a departure from the replay) and
 * after a setting the receiver put back. A session off the replay saves its own [input]: no hold, silently.
 */
static int
cfg_judge_saved_composition(const dsd_opts* opts, dsd_state* state, int follows, uint32_t msg_seq_before) {
    if (!opts || !state) {
        return 0;
    }
    const int change = dsd_config_composition_judge(opts, state, NULL, 0U);
    if (change == DSD_CONFIG_COMPOSITION_CHANGE_HELD || change == DSD_CONFIG_COMPOSITION_CHANGE_LIFTED) {
        state->config_composition_unshown = 0;
        cfg_note_saved_composition(state, change == DSD_CONFIG_COMPOSITION_CHANGE_HELD,
                                   follows && state->ui_msg_seq != msg_seq_before);
        return 1;
    }
    if (change == DSD_CONFIG_COMPOSITION_CHANGE_LEFT) {
        state->config_composition_unshown = 0;
    }
    return 0;
}

static void ui_request_redraw_if_published(void);

/* A notice given outside a command (the first drain's, a put-back's): no command's publication follows it, so the
   frontends get it here, before a later message can replace it. */
static void
cfg_publish_composition_notice(const dsd_state* state) {
    dsd_telemetry_publish_snapshot(state);
    ui_request_redraw_if_published();
}

/* The first drain of a session: a start the engine judged held, which no notice has said yet, gets the frontend's one
   notice (the log said it at the start); a session no start judged (an embedder's) is judged here, once. Either notice
   is published at once. */
static void
cfg_judge_saved_composition_once(const dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return;
    }
    int noted = 0;
    if (state->config_composition == DSD_CONFIG_COMPOSITION_UNJUDGED) {
        noted = cfg_judge_saved_composition(opts, state, 0, 0U);
    } else if (state->config_composition_unshown) {
        state->config_composition_unshown = 0;
        if (state->config_composition == DSD_CONFIG_COMPOSITION_HELD) {
            cfg_note_saved_composition(state, 1, 0);
            noted = 1;
        }
    }
    if (noted) {
        cfg_publish_composition_notice(state);
    }
}

/* The status line's count now (0 with no state), for a later message to be told from the ones before it. */
static uint32_t
ui_msg_seq_now(const dsd_state* state) {
    return state ? state->ui_msg_seq : 0U;
}

/* The put-backs since @p seen (cfg_note_put_backs_since()); any may change the config a replay saves. A change of the
   hold follows the message the settle gave since @p msg_seq_before (the receiver's "Refused: ..."), never replaces it. */
static void
cfg_settle_put_backs(const dsd_opts* opts, dsd_state* state, unsigned int* seen, uint32_t msg_seq_before) {
    if (cfg_note_put_backs_since(state, seen) && cfg_judge_saved_composition(opts, state, 1, msg_seq_before)) {
        /* The receiver's refusal went out with the put-back; the note after it goes out now. */
        cfg_publish_composition_notice(state);
    }
}

/* What a failed reopen of a config's PCM input left (@p input_outcome, CFG_INPUT_*), as the log says it. */
static const char*
cfg_input_left_text(int input_outcome) {
    return (input_outcome & CFG_INPUT_NONE_RUNS) ? "its input did not open, and no input runs"
                                                 : "its input did not open, and the input that ran before runs on";
}

/* The result of a config apply that ran to its end. A failed output reconfigure, a width the front end refused after
   the check, or a recording file that did not open (@p failed_rc nonzero) leaves the config applied, and fails it: a
   failure is reported as one, with what waits for a restart beside it. A PCM input it names that did not open
   (@p input_outcome, CFG_INPUT_*; the log says why: a WAV of two channels, a file that is gone, a refused device)
   fails it too, everything else of it applied, and says so. Either turns autosave off for the session
   (cfg_turn_autosave_off()). With another failure beside the input's, its message says both failed (each logged with
   its reason), in place of the other's own message. The config is not taken back: its other settings are in force
   already (the decode mode, the recording). @p loaded: a file's load, else a config handed over. */
static int
cfg_apply_kept_result(dsd_state* state, int restart_causes, const char* restart_names, int failed_rc, int input_outcome,
                      int loaded) {
    if (input_outcome != CFG_INPUT_OPENED) {
        const char* verb = loaded ? "loaded" : "applied";
        const char* failed = (failed_rc != 0) ? "its input and other failed settings" : "its input, which did not open";
        /* Autosave turned off is said in place of what runs (the log has both): both do not fit beside a restart note. */
        const char* after = (input_outcome & CFG_INPUT_NONE_RUNS) ? "no input runs" : "previous input kept";
        if (cfg_turn_autosave_off(state, cfg_input_left_text(input_outcome), 0)) {
            after = "autosave off for this session";
        }
        ui_set_toast(state, 5, "Config %s except %s; %s (see log)", verb, failed, after);
        /* What waits for a restart is still staged: said beside it, and logged. */
        if (restart_causes != 0) {
            cfg_keep_restart_note(state, restart_names);
        }
        return UI_CMD_APPLY_FAILED;
    }
    if (restart_causes != 0) {
        cfg_keep_restart_note(state, restart_names);
    }
    if (failed_rc != 0) {
        cfg_turn_autosave_off(state, "a part of it did not apply (see above)", 1);
        return UI_CMD_APPLY_FAILED;
    }
    return (restart_causes != 0) ? UI_CMD_APPLY_RESTART_REQUIRED : UI_CMD_APPLY_COMPLETED;
}

/* A config that turns a running -Y list off, typed or untyped (the scanner off, or trunking on:
   dsd_user_config_scanner_after()), ends the list's calls here (issue #644): once cfg_prepare_runtime_apply() has found
   the config one that applies, so a refused config changes nothing, and before anything of the config is written: the
   group list it names (cfg_begin_apply() installs it next), then the staging's keys and policy and the scanner flag,
   after which the scope leave (apply_cmd_leave_scanner_scope()) would end them under the new config, named after no
   row. They end under the row heard and its keys, and under the groups they were heard with: an untyped list's (or a
   typed row's with none of its own) are the session's, still in force; a typed row's own were parked by the command
   for the configured list (apply_cmd_scoped()), so they are put back for the end and parked again. The row's decoder
   settings and receive options stay parked, which the end does not read.
   A config whose radio input then fails to start and rolls back (apply_cfg_radio_input()), or whose replay re-plan is
   refused (apply_cfg_replay_replan()), is reported not applied, but that puts back the input alone: the rest of the
   config stays, its [trunking] with it, so cfg_settle_scan_owner() still takes the scanner flag down and the scan
   stops (a paused list, whose calls this never ends, keeps its pause). The calls ending here match that outcome; no
   call is split. */
static void
cfg_end_calls_of_the_scan_it_stops(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    if (opts->scanner_mode != 1 || dsd_user_config_scanner_after(cfg, opts)) {
        return;
    }
    const int row_groups_before = dsd_scan_groups_row_active(state);
    dsd_scan_groups_resume(state);
    const int groups_put_back = !row_groups_before && dsd_scan_groups_row_active(state);
    (void)dsd_engine_channel_scan_end_running_calls(opts, state);
    if (groups_put_back) {
        (void)dsd_scan_groups_suspend(state);
    }
}

/* The first steps of a config apply, in this order: check that the config applies (a refused one changes nothing), end
   the calls of a -Y scan it stops under what they were heard with, then install the group list it names. Config loads
   already suspend scan-row groups, so that install replaces only the global list. */
static int
cfg_begin_apply(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, int loaded_file) {
    dsd_tg_policy_store* groups = NULL;
    const int prepare_rc = cfg_prepare_runtime_apply(opts, state, cfg, loaded_file, &groups);
    if (prepare_rc != UI_CMD_APPLY_COMPLETED) {
        return prepare_rc;
    }
    cfg_end_calls_of_the_scan_it_stops(opts, state, cfg);
    if (groups != NULL) {
        svc_install_group_list(opts, state, cfg->trunk_group_csv, groups);
        dsd_tg_policy_release(groups);
    }
    return UI_CMD_APPLY_COMPLETED;
}

/* A [mode] preset carries an audio layout too, but the session's output streams were opened with the layout in force
   then, which the backend fixes for their life: the session's layout (@p channels, @p rate_hz) is kept, as
   decode_mode_apply_value() keeps it for DSD_APP_CMD_DECODE_MODE_SET. Put back before anything opens or reopens an
   output (a changed output device, the input-policy reconfigure, the sink a family change opens), so every stream is
   opened with the layout the decoder writes. */
static void
cfg_keep_session_audio_layout(dsd_opts* opts, int channels, int rate_hz) {
    opts->pulse_digi_out_channels = channels;
    opts->pulse_digi_rate_out = rate_hz;
}

#ifdef USE_RADIO
/* Put in @p cfg, an apply's own copy, the frequency its input takes, before the staging reads it (issue #1174). While a
   scan keeps the tuner its row's stands, whatever receiver the config names (a save made on another row names that
   one): an input the config opens (@p keeps_input 0) opens on it, and an Airspy over an Airspy takes none. And an
   Airspy's that cannot be read, or is 0, keeps the frequency the running Airspy is on; a stopped Airspy opens on it, and
   its start refuses it. */
static void
cfg_settle_frequency(const dsd_opts* opts, const dsd_state* state, dsdneoUserConfig* cfg, int keeps_input) {
    if (!cfg_tunes_over_a_radio(opts, cfg) || cfg->rtl_freq[0] == '\0') {
        return;
    }
    const int over_airspy = cfg_is_running_airspy(cfg, opts->audio_in_dev, opts->audio_in_type);
    if (cfg_scan_keeps_tuner(opts, state, cfg)) {
        if (over_airspy) {
            cfg->rtl_freq[0] = '\0';
        } else if (!keeps_input && opts->rtlsdr_center_freq > 0U) {
            DSD_SNPRINTF(cfg->rtl_freq, sizeof cfg->rtl_freq, "%u", opts->rtlsdr_center_freq);
        }
    } else if (over_airspy && state->rtl_ctx && dsd_parse_freq_hz(cfg->rtl_freq) == 0U) {
        cfg->rtl_freq[0] = '\0';
    }
}

/* Before a config is staged: what it does to the running radio (cfg_radio_decision), a receiver it reopens starting from
   where it is tuned (issue #1072), what a rollback puts back, and the frequency its input takes. A config apply holds
   the P25 SM tick guard. */
static void
cfg_begin_radio_side(dsd_opts* opts, dsd_state* state, dsdneoUserConfig* cfg, ui_cfg_rollback* rollback) {
    cfg_radio_decision radio;
    DSD_MEMSET(&radio, 0, sizeof radio);
    radio.reopens = cfg_radio_reopen(opts, state, cfg) != CFG_REOPEN_NONE;
    radio.keeps_input = cfg_keeps_running_input(opts, state, cfg);
    if (opts->use_rigctl == 1) {
        const uint32_t hz = cfg_asked_frequency(opts, state, cfg);
        radio.peer_ran_hz = dsd_engine_rigctl_peer_before_tune(opts);
        radio.peer_hz = hz != radio.peer_ran_hz ? hz : 0U;
        radio.peer_moves = RigctlFrequencyMoves();
    }
    if (radio.reopens) {
        svc_rtl_adopt_receiver_frequency(opts, state);
    }
    ui_cfg_capture_rollback(opts, state, cfg, rollback);
    rollback->radio = radio;
    cfg_settle_frequency(opts, state, cfg, radio.keeps_input);
}

/* The radio input a config leaves: its [input], a replay's re-plan, and the front-end settings the stream that runs then
   takes with no restart. Whatever became of the input, the options hold them by now: a rollback has put its own back.
   Returns 0, or non-zero when the input did not run as the config asks (apply_cfg_radio_input()). */
static int
apply_cfg_radio_side(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg, const ui_cfg_rollback* before) {
    apply_cfg_keep_replay_if(opts, before); /* nothing before this reads the IF settings the staging wrote */
    int rc = apply_cfg_radio_input(opts, state, cfg, before);
    if (rc == 0) {
        rc = apply_cfg_replay_replan(opts, state, cfg, before);
    }
    svc_rtl_hand_over_front_end(opts, state);
    return rc;
}
#endif

/* Apply the config @p c carries; @p kept is set when the config stays applied, the outcomes a "Config applied" toast (or
   none) reports, and "Config ... except its input" (*@p input_outcome then not CFG_INPUT_OPENED): a "Config not
   applied: ..." refusal or rollback leaves it 0. */
static int
cfg_apply(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, int* kept, int* input_outcome) {
    dsdneoUserConfig cfg;
    char old_audio_in_dev[sizeof opts->audio_in_dev];
    char old_audio_out_dev[sizeof opts->audio_out_dev];
    DSD_SNPRINTF(old_audio_in_dev, sizeof old_audio_in_dev, "%s", opts->audio_in_dev);
    int old_audio_in_type = opts->audio_in_type;
    int old_audio_out_type = opts->audio_out_type;
    int old_wav_sample_rate = opts->wav_sample_rate;
    int old_effective_input_rate = dsd_opts_effective_input_rate(opts);
    const int old_staged_file_sample_rate = opts->staged_file_sample_rate;
    const cfg_timing_before timing_before = cfg_timing_capture(opts, state, old_audio_in_dev);
    const cfg_rx_profile old_rx = cfg_rx_profile_of(opts);
    const int old_audio_channels = opts->pulse_digi_out_channels;
    const int old_audio_rate = opts->pulse_digi_rate_out;
    const dsdneoUserDecodeMode old_decode_mode = dsd_infer_decode_mode_preset_exact(opts);
    const uint32_t old_mode_key = ui_decode_mode_key(opts);
    const int old_edacs_session = dsd_edacs_session(opts, state);

    DSD_SNPRINTF(old_audio_out_dev, sizeof old_audio_out_dev, "%s", opts->audio_out_dev);

    DSD_MEMCPY(&cfg, c->data, sizeof cfg);
    *input_outcome = CFG_INPUT_OPENED;
    const int prepare_rc = cfg_begin_apply(opts, state, &cfg, c->n >= sizeof(dsd_app_config_load_payload));
    if (prepare_rc != UI_CMD_APPLY_COMPLETED) {
        return prepare_rc;
    }
    cfg_lifecycle_owned lifecycle_before;
    cfg_capture_lifecycle_owned(opts, &lifecycle_before);
    const cfg_scan_owner owner_before = {opts->trunk_enable, opts->scanner_mode};
    ui_stage_analog_entry(opts, state);
#ifdef USE_RADIO
    ui_cfg_rollback rollback;
    cfg_begin_radio_side(opts, state, &cfg, &rollback);
#endif
    cfg_recording recording_before;
    cfg_recording_of(opts, &recording_before);
    const int journal_kept_uploads = dsd_rdio_journal_keeps_uploads(opts);
    dsd_stage_user_config_to_opts(&cfg, opts, state);
    (void)dsd_rdio_warn_journal_keeps_uploads(opts, journal_kept_uploads);
    const int recording_rc = apply_cfg_recording(opts, state, &recording_before);
    g_config_recording_applied = recording_rc == 0;
    cfg_keep_session_audio_layout(opts, old_audio_channels, old_audio_rate);
    /* One ordered transaction (issue #671, F11): the owner the config names is taken out, the lifecycle-owned settings
       go back, trunking under a trunk scan becomes its configured setting, the input and receive profile are
       reconciled, and the owner takes the tuner last. */
    const cfg_scan_owner owner = cfg_take_scan_owner(opts, &owner_before);
    int restart_causes = cfg_restore_lifecycle_owned(opts, &cfg, &lifecycle_before);
    if (cfg.has_input && cfg.input_source == DSDCFG_INPUT_AIRSPY && old_audio_in_type != AUDIO_IN_RTL) {
        restart_causes |= CFG_RESTART_AIRSPY_INPUT;
    }
    char restart_names[96];
    cfg_note_restart_required(state, restart_causes, restart_names, sizeof restart_names);
    cfg_store_configured_trunking(opts, state, &cfg);
#ifdef USE_RADIO
    rollback.scanner_after = owner.scanner_mode;
    /* A reopen whose start fails puts the receive side back (ui_cfg_settle_reopen()), so everything below sees the
       input, mode and widths the session ran, and publishes nothing for the settings the start refused; with no stream
       running before it there is nothing to put back, and no stream to publish to. */
    const int radio_rc = apply_cfg_radio_side(opts, state, &cfg, &rollback);
    if (radio_rc != 0) {
        cfg_keep_radio_failure(state);
    }
#endif
    const cfg_input_before input_before = {old_audio_in_dev, old_audio_in_type, old_wav_sample_rate,
                                           old_effective_input_rate, old_staged_file_sample_rate};
    int output_rc = 0;
    *input_outcome = apply_cfg_runtime_hot_switches(opts, state, &cfg, &input_before, old_audio_out_dev,
                                                    old_audio_out_type, &output_rc);
    restore_live_pcm_rate_after_staged_file_apply(opts, &cfg, old_wav_sample_rate, *input_outcome);
    cfg_settle_symbol_timing(opts, state, &cfg, &timing_before);
    cfg_forget_rx_tone_on_boundary(opts, state, old_audio_in_type, old_audio_in_dev, old_decode_mode);
    int reconfigure_rc = output_rc | ui_reconfigure_output_for_input_policy(opts, state);
    /* A width the front end refused after the check (put back, with a toast) fails the apply like a reconfigure. */
    reconfigure_rc |= apply_cfg_receive_family_change(opts, state, &cfg, &old_rx);
    cfg_commit_mode(opts, state, &cfg, old_edacs_session, old_mode_key);
#ifdef USE_RADIO
    ui_cfg_note_refused_row(opts, state, radio_rc);
    cfg_settle_scan_owner(opts, state, &cfg, &owner, &lifecycle_before, radio_rc == 0);
    if (radio_rc != 0) {
        cfg_say_radio_failure(state);
        /* With no input running before it there was none to put back: the config stays applied, and what it left for
           the next start with it (ui_cfg_settle_reopen()), so the toast and the log still say so. */
        if (!rollback.input.running && radio_rc != CFG_RADIO_PEER_REFUSED && restart_causes != 0) {
            cfg_keep_restart_note(state, restart_names);
        }
        cfg_turn_autosave_off(state, "its radio input did not run as it asks", 1); /* put back or not */
        cfg_keep_radio_failure(state);
        *kept = !rollback.input.running && radio_rc != CFG_RADIO_PEER_REFUSED;
        return UI_CMD_APPLY_FAILED;
    }
#else
    cfg_settle_scan_owner(opts, state, &cfg, &owner, &lifecycle_before, 1);
#endif
    *kept = 1;
    return cfg_apply_kept_result(state, restart_causes, restart_names, reconfigure_rc | recording_rc, *input_outcome,
                                 c->n >= sizeof(dsd_app_config_load_payload));
}

/*
 * A loaded file's apply (dsd_app_config_load_payload, issue #671): the autosave it brings is adopted only once the config
 * stays applied, decided here on the decoder thread, so a load the decoder refuses or rolls back leaves the autosave
 * where it was and the exit autosave never writes the session into the file that did not load. The status line then
 * says what loaded, unless the apply said something of its own.
 */
static void
cfg_adopt_loaded_autosave(dsd_state* state, const struct dsd_app_command* c, uint32_t msg_seq_before) {
    /* A plain config apply carries no autosave: only a load's payload has the fields after the config. */
    if (!state || !c || c->n < sizeof(dsd_app_config_load_payload)) {
        return;
    }
    /* The fields after the config, read field by field: the payload bytes carry no alignment. */
    dsd_app_config_metadata_payload autosave;
    char profile[sizeof(((dsd_app_config_load_payload*)0)->profile)];
    DSD_MEMCPY(&autosave, c->data + offsetof(dsd_app_config_load_payload, autosave), sizeof autosave);
    DSD_MEMCPY(profile, c->data + offsetof(dsd_app_config_load_payload, profile), sizeof profile);
    autosave.path[sizeof autosave.path - 1] = '\0';
    profile[sizeof profile - 1] = '\0';
    /* Autosave off for the session (cfg_turn_autosave_off()) stays off, and a load that would turn it on says so; the
       path follows the file loaded, which Save current writes. */
    const int held_off = autosave.autosave_enabled && state->config_autosave_off_session;
    state->config_autosave_enabled = (autosave.autosave_enabled && !held_off) ? 1 : 0;
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", autosave.path);
    state->config_file_loaded_session = 1; /* a receiver put-back from here may undo what it set (issue #1024) */
    /* The session runs the file it loaded: the loads before it no longer hold the exit autosave (issue #1024). A load
       made after it and refused already still holds it; the command's final message says so
       (cfg_finish_config_command()). */
    dsd_config_load_guard_settle(autosave.load_ticket);
    /* Every toast the apply set counted (dsd_state_toast_publish()), the same text set again within its second too. */
    if (state->ui_msg_seq != msg_seq_before) {
        return;
    }
    if (profile[0] != '\0') {
        char shown[sizeof profile];
        dsd_text_copy_for_display(shown, sizeof shown, profile); /* a section name the file holds (issue #1043) */
        ui_set_toast(state, 3, "Profile loaded: %s", shown);
    } else {
        ui_set_toast(state, 3, "Config loaded from %s%s", autosave.path,
                     held_off ? "; autosave off for this session" : "");
    }
}

/* What a waiting value is, as the status line names it. */
static const char*
cfg_next_start_name(uint32_t bit) {
    switch (bit) {
        case DSD_NEXT_START_TRUNK_SCAN: return "trunk scan";
        case DSD_NEXT_START_CHANNEL_MAP: return "channel map";
        case DSD_NEXT_START_BAND_PLAN: return "band plan";
        default: return "trunk scan list";
    }
}

/* Say a waiting value was dropped: after the apply's own message, without a restart note it may no longer be true
   (the log has that note), or briefly when the line has no room. */
static void
cfg_note_dropped_next_start(dsd_state* state, uint32_t bit) {
    char base[sizeof state->ui_msg];
    DSD_SNPRINTF(base, sizeof base, "%s", state->ui_msg);
    char* restart = strstr(base, "; restart");
    if (restart) {
        *restart = '\0';
    }
    const char* name = cfg_next_start_name(bit);
    if (strlen(base) + strlen("; the  waiting for a restart is dropped") + strlen(name) < sizeof state->ui_msg) {
        ui_set_toast(state, 5, "%s%sthe %s waiting for a restart is dropped", base, base[0] ? "; " : "", name);
    } else {
        ui_set_toast(state, 5, "%s; waiting %s dropped (see log)", base, name);
    }
}

/*
 * Whatever a config apply leaves, the save still starts (issue #671): what a rolled-back config puts back for the next
 * start meets the rest of that config, which stays (its tuner owner, a band plan off a coordinator), and a config kept
 * with no input running leaves a paused -Y scan paused, which a save writes as the scanner on. A rule the save now
 * newly breaks against @p before (the save before the apply) is closed by dropping the waiting values it combines,
 * the trunk-scan flag first, each logged once and named on the status line.
 */
static void
cfg_keep_next_start_startable(dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* before,
                              dsdneoUserConfig* after) {
    static const uint32_t k_drop_order[] = {
        DSD_NEXT_START_TRUNK_SCAN,
        DSD_NEXT_START_CHANNEL_MAP,
        DSD_NEXT_START_BAND_PLAN,
        DSD_NEXT_START_TRUNK_SCAN_TARGETS,
    };
    char why[256];
    dsd_snapshot_opts_to_user_config(opts, state, after);
    if (dsd_user_config_check_trunk_scan_startable(after, before, why, sizeof why) == 0) {
        return;
    }
    uint32_t first_dropped = 0U;
    for (size_t i = 0; i < sizeof k_drop_order / sizeof k_drop_order[0]; i++) {
        const uint32_t bit = k_drop_order[i];
        if ((opts->next_start.pending & bit) == 0U) {
            continue;
        }
        opts->next_start.pending &= ~bit;
        LOG_WARN("Config: the %s waiting for a restart is dropped: the next start would refuse it (%s).\n",
                 cfg_next_start_name(bit), why);
        if (first_dropped == 0U) {
            first_dropped = bit;
        }
        dsd_snapshot_opts_to_user_config(opts, state, after);
        if (dsd_user_config_check_trunk_scan_startable(after, before, why, sizeof why) == 0) {
            break;
        }
    }
    if (first_dropped != 0U) {
        cfg_note_dropped_next_start(state, first_dropped);
    }
}

/* The autosave after a config apply (@p rc its result): a load that applies brings its own
   (cfg_adopt_loaded_autosave()); one that fails leaves it where it was, or off for the session when it applied in part
   (cfg_apply() turned it off). */
static void
cfg_settle_autosave(dsd_state* state, const struct dsd_app_command* c, uint32_t msg_seq_before, int kept, int rc) {
    if (kept && (rc == UI_CMD_APPLY_COMPLETED || rc == UI_CMD_APPLY_RESTART_REQUIRED)) {
        g_cfg_apply_applied = 1;
        cfg_adopt_loaded_autosave(state, c, msg_seq_before);
    }
}

/* svc_setting_put_back_count() before the command running now (cfg_begin_config_command()). */
static unsigned int g_cfg_put_backs_before;

/* Before any command runs: nothing applied or put back yet. Returns the status line's count, which
   cfg_finish_config_command() compares. */
static uint32_t
cfg_begin_config_command(const dsd_state* state) {
    g_cfg_apply_applied = 0;
    g_cfg_put_backs_before = svc_setting_put_back_count();
    g_cfg_radio_failure.text[0] = '\0';
    return ui_msg_seq_now(state);
}

/*
 * A config apply's command has run whole (@p msg_seq_before the status line's count before it ran), issue #1024. One its
 * handler applied that then had a setting put back (svc_note_setting_put_back(): a rigctl peer that refused the width,
 * a scan row's resume the receiver refused) leaves the session on a mix no file holds: autosave off for the session,
 * as for a config applied in part. One applied while a later load, refused already, holds the exit autosave says so
 * after its own message. A loaded file that was not applied, refused anywhere (the handler, the checks before it,
 * Signal search, out of memory), keeps its ticket unsettled, which holds the exit autosave
 * (dsd_config_load_guard_held()); while autosave is on, the log and the status line say so, after the refusal's own
 * reason when the command gave one.
 */
static void
cfg_finish_config_command(dsd_state* state, const struct dsd_app_command* c, uint32_t msg_seq_before) {
    if (!state || !c || c->id != DSD_APP_CMD_CONFIG_APPLY) {
        return;
    }
    cfg_say_radio_failure(state); /* over what the scan row's resume said */
    if (g_cfg_apply_applied) {
        /* Put back after it applied (svc_note_setting_put_back()): a refusal that kept the config (a rigctl peer that
           refused a passband the config did not change) puts nothing back and leaves autosave as it is. A note goes
           with this command's own message, or with "Config applied" when it gave none: never with an earlier
           command's (issue #1027). */
        const int put_back = svc_setting_put_back_count() != g_cfg_put_backs_before;
        const int load_held = !put_back && state->config_autosave_enabled && dsd_config_load_guard_held();
        if ((put_back || load_held) && state->ui_msg_seq == msg_seq_before) {
            ui_set_toast(state, 3, "Config applied");
        }
        if (put_back) {
            cfg_turn_autosave_off(state, "a part of it was put back after it applied (see above)", 1);
        } else if (load_held) {
            /* A later load refused already still holds the exit autosave: the final message says so first, before the
               path it may name. */
            cfg_toast_prepend_note(state, "Exit autosave held (see log): ");
        }
        return;
    }
    if (c->n != sizeof(dsd_app_config_load_payload) || !state->config_autosave_enabled) {
        return;
    }
    char path[sizeof(((dsd_app_config_metadata_payload*)0)->path)];
    DSD_MEMCPY(path,
               c->data + offsetof(dsd_app_config_load_payload, autosave)
                   + offsetof(dsd_app_config_metadata_payload, path),
               sizeof path);
    path[sizeof path - 1U] = '\0';
    LOG_WARN("Config: %s did not load. The exit autosave is held, so no config file is written at exit, until a config "
             "file loads in full or Save as names a file.\n",
             path);
    if (state->ui_msg_seq != msg_seq_before) {
        ui_toast_append_whole(state, "; exit autosave held (see log)");
    } else {
        ui_set_toast(state, 5, "Config not applied; exit autosave held (see log)");
    }
}

/* Whether @p cfg's source reads auto_ppm (apply_input_rtl_auto_ppm()). */
static int
cfg_source_reads_auto_ppm(const dsdneoUserConfig* cfg) {
    return cfg->input_source == DSDCFG_INPUT_RTL || cfg->input_source == DSDCFG_INPUT_RTLTCP;
}

/* An applied [input] that names no digital resample policy, or no auto_ppm where its source reads one, left the running
   setting in force (a live apply keeps it). The section retained names it where nothing held does, so the save holds what
   runs (review round 3, issue #1072): a loaded file's replaces the one held whole, and so does a patch's when none is
   held; a patch merged into one that names a setting keeps that one's. */
static void
cfg_name_kept_settings(dsdneoUserConfig* applied, const dsd_opts* opts, const dsdneoUserConfig* held) {
    if (!held && applied->digital_resample[0] == '\0') {
        dsd_user_config_set_digital_resample(applied, opts->digital_resample_mode);
    }
    const int held_names_it = held && cfg_source_reads_auto_ppm(held) && dsd_user_config_auto_ppm_is_set(held);
    if (cfg_source_reads_auto_ppm(applied) && !dsd_user_config_auto_ppm_is_set(applied) && !held_names_it) {
        applied->rtl_auto_ppm = opts->rtl_auto_ppm ? 1 : 0;
        applied->rtl_auto_ppm_is_set = 1;
    }
}

/*
 * The [input] a replay session saves (issue #743), after an apply whose own [input] stays applied while the replay
 * keeps running: a loaded file's [input] is a whole section, which the session saves from now on; a patch (the control
 * API's config_apply, a payload built from dsd_user_config_init() and the keys given) merges only the keys it sets,
 * so one that names no source (an input_warn_db alone) keeps the source and endpoint the session saves. An apply
 * without an [input] leaves the retained one alone, a refused or rolled-back one never touched it, and an [input] no
 * config can start (a file input of an iqreplay: spec), or one a merge would leave with a refused device selector
 * active, is never retained (dsd_user_config_merge_retained_input_checked(); the checks before the change refuse it
 * first, issue #1027). One that left the replay drops it with every other departure (dsd_app_drain_cmds()). Returns -1
 * when the applied [input] was not retained (out of memory, or one of those): a save would write the one before, so
 * the caller treats the apply as one in part (issue #1024); 0 otherwise.
 */
static int
cfg_settle_retained_input(const dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, int kept) {
    int has_input = 0;
    DSD_MEMCPY(&has_input, c->data + offsetof(dsdneoUserConfig, has_input), sizeof has_input);
    if (!kept || !has_input || !dsd_opts_input_saves_loaded_input(opts)) {
        return 0;
    }
    /* The payload bytes carry no alignment: the config is read from an aligned copy. */
    dsdneoUserConfig* pair = (dsdneoUserConfig*)calloc(2, sizeof *pair);
    if (!pair) {
        LOG_WARN("Config: out of memory keeping the applied [input]; a save keeps the one before.\n");
        return -1;
    }
    dsdneoUserConfig* applied = &pair[0];
    DSD_MEMCPY(applied, c->data, sizeof *applied);
    /* Only a load's payload has the fields after the config (cfg_adopt_loaded_autosave()). */
    const int loaded_file = c->n >= sizeof(dsd_app_config_load_payload);
    const int merges = !loaded_file && dsd_user_config_retained_input(state, &pair[1]) == 1;
    cfg_name_kept_settings(applied, opts, merges ? &pair[1] : NULL);
    char why[DSD_USER_CONFIG_INPUT_REASON_MAX];
    const int retain_rc = loaded_file ? dsd_user_config_retain_input_checked(state, applied, why, sizeof why)
                                      : dsd_user_config_merge_retained_input_checked(state, applied, why, sizeof why);
    if (retain_rc == DSD_RETAIN_INPUT_NOMEM) {
        LOG_WARN("Config: out of memory keeping the applied [input]; a save keeps the one before.\n");
    } else if (retain_rc == DSD_RETAIN_INPUT_NOT_STARTABLE) {
        /* The checks before the change refuse every such [input] (cfg_check_retained_stream_patch()); one they missed
           fails the apply here rather than leaving the save on the [input] from before unsaid. */
        LOG_WARN("Config: the applied [input] is not kept for the replay's save, which keeps the one before: %s.\n",
                 why);
    }
    DSD_SECURE_ZERO(pair, 2U * sizeof *pair);
    free(pair);
    return retain_rc != DSD_RETAIN_INPUT_KEPT ? -1 : 0;
}

static int
ui_cmd_handle_config_apply(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!state || c->n < sizeof(dsdneoUserConfig)) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    const uint32_t msg_seq_before = state->ui_msg_seq;
    /* "Config not applied" leaves nothing for the next start either: a refusal has staged nothing, and a rollback puts
       back what it had left waiting (issue #671), so no save writes a config the session did not take. */
    dsd_opts_next_start* next_before = (dsd_opts_next_start*)malloc(sizeof *next_before);
    if (!next_before) {
        ui_set_toast(state, 5, "Config not applied: out of memory");
        return UI_CMD_APPLY_FAILED;
    }
    DSD_MEMCPY(next_before, &opts->next_start, sizeof *next_before);
    /* Only a config naming [trunking], [trunk_scan] or [input] moves what the next-start rules read: the trunk-scan
       rules, and an I/Q stream's beside trunking or a scan (issue #743). */
    int has_trunking = 0;
    int has_trunk_scan = 0;
    int has_input = 0;
    DSD_MEMCPY(&has_trunking, c->data + offsetof(dsdneoUserConfig, has_trunking), sizeof has_trunking);
    DSD_MEMCPY(&has_trunk_scan, c->data + offsetof(dsdneoUserConfig, has_trunk_scan), sizeof has_trunk_scan);
    DSD_MEMCPY(&has_input, c->data + offsetof(dsdneoUserConfig, has_input), sizeof has_input);
    dsdneoUserConfig* saves = NULL;
    if (has_trunking || has_trunk_scan || has_input) {
        saves = (dsdneoUserConfig*)calloc(2, sizeof *saves);
        if (!saves) {
            free(next_before);
            ui_set_toast(state, 5, "Config not applied: out of memory");
            return UI_CMD_APPLY_FAILED;
        }
        dsd_snapshot_opts_to_user_config(opts, state, &saves[0]);
    }
    int kept = 0;
    int input_outcome = CFG_INPUT_OPENED;
    const int skip_silent_was_on = opts->scan_skip_silent != 0;
    const int skip_silent_ms_was = opts->scan_skip_silent_ms;
    int rc = cfg_apply(opts, state, c, &kept, &input_outcome);
    if (cfg_settle_retained_input(opts, state, c, kept && input_outcome == CFG_INPUT_OPENED) != 0) {
        /* A replay's save would write the [input] from before: the session runs a mix no file holds (issue #1024). */
        ui_set_toast(state, 5, "Config applied except its [input] for the replay's save (see log)");
        cfg_turn_autosave_off(state, "its [input] could not be kept for the replay's save", 1);
        rc = UI_CMD_APPLY_FAILED;
    }
    /* An apply may write the skip-silent setting and whatever else a scan quiet check was measured under (#834). */
    const int skip_silent_now_on = opts->scan_skip_silent != 0;
    dsd_scan_quiet_setting_changed(state, !skip_silent_was_on && skip_silent_now_on,
                                   skip_silent_was_on != skip_silent_now_on
                                       || skip_silent_ms_was != opts->scan_skip_silent_ms);
    if (!kept) {
        DSD_MEMCPY(&opts->next_start, next_before, sizeof opts->next_start);
    }
    if (saves) {
        cfg_keep_next_start_startable(opts, state, &saves[0], &saves[1]);
        free(saves);
    }
    if (g_cfg_radio_failure.text[0] != '\0') {
        cfg_keep_radio_failure(state); /* with the notes the apply put after it */
    }
    cfg_settle_autosave(state, c, msg_seq_before, kept, rc);
    free(next_before);
    return rc;
}

static int
apply_cmd_misc_config(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    static const struct dsd_app_command_handler_entry k_handlers[] = {
        {DSD_APP_CMD_LCW_RETUNE_TOGGLE, ui_cmd_handle_lcw_retune_toggle},
        {DSD_APP_CMD_P25_CC_CAND_TOGGLE, ui_cmd_handle_p25_cc_cand_toggle},
        {DSD_APP_CMD_REVERSE_MUTE_TOGGLE, ui_cmd_handle_reverse_mute_toggle},
        {DSD_APP_CMD_CONFIG_APPLY, ui_cmd_handle_config_apply},
        {DSD_APP_CMD_CONFIG_METADATA_SET, ui_cmd_handle_config_metadata_set},
        {DSD_APP_CMD_RUNTIME_CONFIG_APPLY, ui_cmd_handle_runtime_config_apply},
    };
    return ui_cmd_apply_handler_table(k_handlers, sizeof k_handlers / sizeof k_handlers[0], opts, state, c);
}

static int
ui_cmd_dispatch_available(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
#ifdef USE_RADIO
    if (c->id == DSD_APP_CMD_PPM_DELTA && ui_cmd_refuse_fixed_tuner_control(opts, state)) {
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    if (c->id == DSD_APP_CMD_PPM_DELTA && ui_cmd_radio_unavailable_toast(state, 0)) {
        return UI_CMD_APPLY_FAILED;
    }
#endif
    return ui_cmd_dispatch(opts, state, c);
}

/* The commands whose code the drain retains as their result: a scan list toggle and a Tier III channel edit. */
static int
apply_cmd_with_retained_result(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c,
                               ui_cmd_result_codes* codes) {
    if (c->id == DSD_APP_CMD_SCAN_LIST_SET) {
        return apply_cmd_scan_list_set(opts, state, c, &codes->scan_list);
    }
    if (c->id == DSD_APP_CMD_DMR_CHANNEL_SET) {
        codes->dmr_channel = dsd_app_apply_dmr_channel_set(opts, state, c);
        if (codes->dmr_channel != DSD_APP_DMR_CHANNEL_SET_OK) {
            return UI_CMD_APPLY_FAILED;
        }
        ui_note_tuning_change(state); // the channels the receiver runs, as a channel map applied live (issue #903)
        return UI_CMD_APPLY_COMPLETED;
    }
    return UI_CMD_APPLY_UNHANDLED;
}

/* @p codes receives what a command with a retained result did; other commands leave it. */
static int
apply_cmd_unscoped(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, ui_cmd_result_codes* codes) {
    static const dsd_app_command_handler_fn k_command_groups[] = {
        apply_cmd_basic_a,          apply_cmd_slot_controls,  apply_cmd_payload_filters, apply_cmd_constellation,
        apply_cmd_eye_spectrum,     apply_cmd_trunk_controls, apply_cmd_lockout_slot,    apply_cmd_skip_slot,
        apply_cmd_tg_listen,        apply_cmd_provoice_m17,   apply_cmd_scan_controls,   apply_cmd_channel_cycle,
        apply_cmd_capture_playback, apply_cmd_misc_config,    apply_cmd_foundation,
    };
    if (!c) {
        return UI_CMD_APPLY_INVALID_PAYLOAD;
    }
    if (!opts) {
        if (c->id == DSD_APP_CMD_QUIT) {
            dsd_exitflag_store(1);
            return UI_CMD_APPLY_COMPLETED;
        }
        return UI_CMD_APPLY_UNSUPPORTED;
    }
    int r = ui_cmd_dispatch_available(opts, state, c);
    if (r) {
        return r;
    }
    r = apply_cmd_ui_visibility(opts, c);
    if (r) {
        return r;
    }
    r = apply_cmd_key_management(opts, state, c);
    if (r) {
        return r;
    }
    r = apply_cmd_runtime_toggles(opts, c);
    if (r) {
        return r;
    }
    r = apply_cmd_io_and_import(opts, state, c);
    if (r) {
        return r;
    }
#ifdef USE_RADIO
    r = apply_cmd_dsp(c, opts, state);
    if (r) {
        return r;
    }
#endif
    r = apply_cmd_with_retained_result(opts, state, c, codes);
    if (r) {
        return r;
    }
    for (size_t i = 0; i < (sizeof k_command_groups / sizeof k_command_groups[0]); ++i) {
        r = k_command_groups[i](opts, state, c);
        if (r) {
            return r;
        }
    }
    return UI_CMD_APPLY_UNSUPPORTED;
}

static int
command_updates_scan_mode(const struct dsd_app_command* c) {
    if (c && c->id == DSD_APP_CMD_DECRYPTION_APPLY && c->n == sizeof(dsd_app_decryption_payload)) {
        int32_t scope;
        uint32_t fields;
        DSD_MEMCPY(&scope, c->data + offsetof(dsd_app_decryption_payload, scope), sizeof(scope));
        DSD_MEMCPY(&fields, c->data + offsetof(dsd_app_decryption_payload, fields), sizeof(fields));
        return scope == DSD_APP_KEY_SCOPE_DEFAULTS
               && (fields & (DSD_APP_DECRYPTION_FORCE | DSD_APP_DECRYPTION_MATERIAL));
    }
    /* Commands that edit configuration in place run against the saved baseline.
     * Ownership changes (including RR import) release the scope before editing.
     * Live controls must continue to inspect the effective row, so suspending
     * every command and diffing afterward would change their behavior. */
    static const int commands[] = {
        DSD_APP_CMD_TG_LIST_EXPORT,
        DSD_APP_CMD_FORCE_KEY_SET,
        DSD_APP_CMD_ALL_MUTES_TOGGLE,
        DSD_APP_CMD_FORCE_PRIV_TOGGLE,
        DSD_APP_CMD_FORCE_RC4_TOGGLE,
        DSD_APP_CMD_AGGR_SYNC_TOGGLE,
        DSD_APP_CMD_TRUNK_DATA_TOGGLE,
        DSD_APP_CMD_TRUNK_ENC_TOGGLE,
        DSD_APP_CMD_P25_CC_CAND_TOGGLE,
        DSD_APP_CMD_SCAN_VOICE_ONLY_SET,
        DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET,
        DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET,
        /* DSD_APP_CMD_NFM_BANDWIDTH_SET and DSD_APP_CMD_AM_BANDWIDTH_SET are deliberately not here: like squelch, the
         * command edits the configured width (svc_set_analog_bandwidth(), through
         * dsd_scan_mode_set_configured_nfm_bandwidth() for NFM) instead of suspending and re-applying the row, which
         * would read the live acquisition the row has made as a change and end a followed call. An analog row's own
         * width of the edited kind (--nfm-bandwidth-hz or --am-bandwidth-hz, issue #526) stays in force over it.
         * DSD_APP_CMD_TONE_FILTER_SET (issue #527) is not here for the same reason: it edits the configured tone
         * policy through dsd_scan_mode_set_configured_tone_policy(), and an nfm row's own tone options stay in force
         * over it. */
        DSD_APP_CMD_IMPORT_GROUP_LIST,
        DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD,
        DSD_APP_CMD_IMPORT_GROUP_LIST_CLEAR,
        DSD_APP_CMD_DECODE_MODE_SET,
        DSD_APP_CMD_MOD_SET,
        DSD_APP_CMD_MOD_TOGGLE,
        DSD_APP_CMD_MOD_P2_TOGGLE,
        DSD_APP_CMD_INVERT_TOGGLE,
        DSD_APP_CMD_COSINE_FILTER_TOGGLE,
        DSD_APP_CMD_INV_X2_TOGGLE,
        DSD_APP_CMD_INV_DMR_TOGGLE,
        DSD_APP_CMD_INV_DPMR_TOGGLE,
        DSD_APP_CMD_INV_M17_TOGGLE,
        DSD_APP_CMD_INPUT_MONITOR_TOGGLE,
        DSD_APP_CMD_CONFIG_APPLY,
        /* Squelch is a row option (--squelch-db), but its commands stay unscoped. The setter
         * edits the configured default through dsd_scan_mode_set_configured_squelch(), which
         * touches no acquisition setting, so a squelch nudge can never read as a decoder change
         * that ends the call. AIRSPY_SET and the input enables rewrite no squelch, and a stream
         * they reopen has to start on the row's acquisition and threshold, the ones in force (its
         * CQPSK state, which an open picks by its own rule, follows: ui_publish_row_to_started_stream()). */
    };
    if (!c) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (commands[i] == c->id) {
            return 1;
        }
    }
    return 0;
}

/* Every free, publish or realloc of the live talkgroup policy store, and every
 * replacement of the radio list (its policy rows judge calls too), runs under
 * the P25 SM tick guard: the watchdog's release-time audio flush evaluates policy
 * under it (#554). The guard is not re-entrant. Nothing reached from these commands
 * may acquire it with p25_sm_tick_guard_enter(), run_manual_retune_guarded(),
 * svc_rtl_restart(), svc_airspy_apply() or noCarrier(); use the _locked forms.
 * TRUNK_SET and RTL_SET_FREQ deliberately use narrow brackets instead. */
static int
command_writes_policy_store(const struct dsd_app_command* c) {
    static const int commands[] = {
        DSD_APP_CMD_IMPORT_GROUP_LIST,
        DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD,
        DSD_APP_CMD_IMPORT_GROUP_LIST_CLEAR,
        DSD_APP_CMD_CONFIG_APPLY,
        DSD_APP_CMD_RR_APPLY_IMPORT,
        DSD_APP_CMD_IMPORT_CHANNEL_MAP,
        DSD_APP_CMD_IMPORT_CHANNEL_MAP_RELOAD,
        DSD_APP_CMD_IMPORT_CHANNEL_MAP_CLEAR,
        DSD_APP_CMD_TUNER_RELEASE,
        DSD_APP_CMD_SCANNER_TOGGLE,
        DSD_APP_CMD_SCAN_RESUME, /* the resume ends the manual session's calls and installs the scan's policy */
        DSD_APP_CMD_TG_LISTEN_SET,
        DSD_APP_CMD_TG_LISTEN_SET_ALL,
        DSD_APP_CMD_TG_ROW_SET,
        DSD_APP_CMD_TG_ROW_REMOVE,
        DSD_APP_CMD_TG_SELECTION_SET,
        DSD_APP_CMD_LOCKOUT_SLOT,
        DSD_APP_CMD_TG_SESSION_AVOID_CLEAR,
        DSD_APP_CMD_SKIP_SLOT,
        /* The radio list's policy rows judge calls as the group list's do. */
        DSD_APP_CMD_IMPORT_SRC_LIST,
        DSD_APP_CMD_IMPORT_SRC_LIST_CLEAR,
    };
    if (!c) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (commands[i] == c->id) {
            return 1;
        }
    }
    return 0;
}

/* A command that turned the conventional scanner off (ui_cmd_leaves_scanner_scope()) ends its scan. */
static void
apply_cmd_leave_scanner_scope(dsd_opts* opts, dsd_state* state, int guarded) {
    if (!guarded) {
        p25_sm_tick_guard_enter();
    }
    /* A suspended scope leaves the newly applied configuration in place. */
    (void)svc_leave_channel_scan(opts, state);
    dsd_scan_keys_leave(state);
    if (!guarded) {
        p25_sm_tick_guard_leave();
    }
}

/* What a scoped command did to the stream while the scan scope was suspended (issue #578). */
typedef enum {
    UI_SCOPE_STREAM_KEPT = 0,    /* started none */
    UI_SCOPE_STREAM_STARTED,     /* started one, which opened on other settings than the row's the resume puts back */
    UI_SCOPE_STREAM_REFUSES_ROW, /* started one that refuses the row on air, which the command reported */
} ui_scope_stream;

/* What the command that ran since svc_rtl_start_count() read @p starts_before did to the stream. Takes the note of a
   refused row a config apply left (g_cfg_row_refusal_reported), so that it goes with that command alone. */
static ui_scope_stream
ui_scope_stream_of(unsigned int starts_before) {
    const int row_refused = g_cfg_row_refusal_reported;
    g_cfg_row_refusal_reported = 0;
    if (svc_rtl_start_count() == starts_before) {
        return UI_SCOPE_STREAM_KEPT;
    }
    return row_refused ? UI_SCOPE_STREAM_REFUSES_ROW : UI_SCOPE_STREAM_STARTED;
}

/* The row's constraint back over the configured options a scoped command edited, and the front end told of what
   changed. A width the row runs on the analog family is an acquisition setting there (dsd_scan_settings_equal()), so a
   configured width it runs reaches the front end with the profile the resume publishes, which keeps the width from
   before the command for a refusal where it lands (ui_settle_receive_requests()); a digital row's front end
   takes no width, and a row that sets its own (issue #526) keeps it over the edit. Returns -1 when that was a switch
   onto the analog monitor, or between FM and AM, the front end refused at once, which puts the decoder back as it was
   and fails the command. A stream the command started meanwhile (@p stream) gets the row's profile either way
   (ui_resume_scope_and_publish()); one that refuses the row on air, as the command reported
   (UI_SCOPE_STREAM_REFUSES_ROW: a config apply with no stream before it, which keeps the input it opened and the whole
   config), refuses that profile for the reason the command's toast gives, not for a width or a switch the command
   made, so nothing is put back and the toast stands (issue #578). */
static int
apply_cmd_resume_scope(dsd_opts* opts, dsd_state* state, const ui_analog_widths* before, ui_scope_stream stream) {
    int changed = 0;
    if (ui_resume_scope_and_publish(opts, state, &changed, before, stream != UI_SCOPE_STREAM_KEPT) == 0
        || stream == UI_SCOPE_STREAM_REFUSES_ROW) {
        return 0;
    }
    /* Refused at once (a retune moved the demod rate since the command held the width to it): the front end kept its
       receive profile, so the decoder goes back to it, the mode it had before a switch onto the monitor or between FM
       and AM, or else the width the monitor kept. */
    if (ui_revert_analog_entry(opts, state, dsd_opts_analog_width_hz(opts), NULL)) {
        return -1;
    }
    const int kind = opts->analog_demod;
    const int before_hz = ui_analog_width_before(before, kind);
    const int width_hz = dsd_app_analog_width_setting_hz(opts, kind);
    if (width_hz != before_hz) {
        /* Only a row that takes the configured width has its width in force changed by a scoped command, so the width
           in force before it was the configured one as well. */
        ui_restore_refused_analog_width(opts, state, kind, width_hz, before_hz, before_hz);
    }
    return 0;
}

/* The decode mode a config apply's [mode] sets (@p c), or DSDCFG_MODE_UNSET for another command or a config without
   one. Read from the command's copy of the config, field by field, since its payload bytes carry no alignment. */
static dsdneoUserDecodeMode
apply_cmd_config_decode_mode(const struct dsd_app_command* c) {
    if (!c || c->id != DSD_APP_CMD_CONFIG_APPLY || c->n < sizeof(dsdneoUserConfig)) {
        return DSDCFG_MODE_UNSET;
    }
    int has_mode = 0;
    dsdneoUserDecodeMode mode = DSDCFG_MODE_UNSET;
    DSD_MEMCPY(&has_mode, c->data + offsetof(dsdneoUserConfig, has_mode), sizeof has_mode);
    DSD_MEMCPY(&mode, c->data + offsetof(dsdneoUserConfig, decode_mode), sizeof mode);
    return has_mode ? mode : DSDCFG_MODE_UNSET;
}

/*
 * AM runs only on an I/Q input (issue #524). A command that left the configured AM preset on a PCM input -- a live
 * input switch (Pulse, WAV, symbol, TCP or UDP audio), or a config that applied decode = am on one -- falls the session
 * back to the Analog monitor, as a start with a config's decode = am on PCM input does, and says why. Checked after
 * every command, so no input path can leave AM running on demodulated audio. The fallback is a decode-mode change of
 * the configured mode, made through the scope as DSD_APP_CMD_DECODE_MODE_SET makes one.
 *
 * After a config apply whose [mode] is decode = am (@p c), as after a start with one, autosave is turned off
 * (dsd_decode_mode_keep_saved_am()): that decode = am holds for the sessions that can run it, and autosave would write
 * the fallback over it in the file a Config > Load has just made the autosave target. Otherwise the fallback follows
 * the input: a live input switch, or a config that moves a running AM session's input onto PCM without a [mode] of
 * its own, is the operator moving the session there, and autosave keeps that input with the Analog monitor it runs.
 */
static void
apply_cmd_fall_back_from_am_on_pcm(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || dsd_scan_mode_configured_preset_exact(opts, state) != DSDCFG_MODE_AM
        || dsd_decode_mode_input_is_iq(opts)) {
        return;
    }
    const int scoped = dsd_scan_mode_suspend(opts, state);
    const int rc = decode_mode_apply_value(opts, state, DSDCFG_MODE_ANALOG);
    if (scoped) {
        int changed = 0;
        (void)ui_resume_scope_and_publish(opts, state, &changed, NULL, 0);
    }
    if (rc != UI_CMD_APPLY_COMPLETED) {
        return;
    }
    LOG_WARN("WARNING: %s. Decoding Analog on this input.\n", DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT);
    if (apply_cmd_config_decode_mode(c) == DSDCFG_MODE_AM && dsd_decode_mode_keep_saved_am(state)) {
        LOG_INFO("NOTICE: %s.\n", DSD_DECODE_MODE_KEEP_SAVED_AM_NOTICE);
        return;
    }
    ui_set_toast(state, 6, "Decoding Analog: %s", DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT);
}

/* Whether the last command left the configured TETRA preset on an input that cannot carry it, already said. */
static int g_tetra_on_pcm_noted;

/*
 * TETRA decodes from an I/Q radio input or a symbol capture only (dsd_decode_mode_runs_on_input()). A command that leaves
 * the configured TETRA preset on another (a live input switch to Pulse, a WAV file, TCP or UDP audio, or a config that
 * moves the input there) keeps the mode, which has no Analog to fall back to as AM has, but says once that nothing will
 * decode until the input changes. Checked after every command, like apply_cmd_fall_back_from_am_on_pcm().
 */
static void
apply_cmd_note_tetra_on_pcm(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || dsd_scan_mode_configured_preset_exact(opts, state) != DSDCFG_MODE_TETRA
        || dsd_decode_mode_runs_on_input(DSDCFG_MODE_TETRA, opts)) {
        g_tetra_on_pcm_noted = 0;
        return;
    }
    if (g_tetra_on_pcm_noted) {
        return;
    }
    g_tetra_on_pcm_noted = 1;
    LOG_WARN("WARNING: %s. Nothing decodes on this input.\n", DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT);
    ui_set_toast(state, 6, "TETRA decodes nothing here: it needs an I/Q radio input or a symbol capture");
}

/* The configured width of each analog kind (dsd_scan_mode_configured_analog_width()). */
static ui_analog_widths
ui_configured_analog_widths(const dsd_opts* opts, const dsd_state* state) {
    const ui_analog_widths widths = {dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_FM),
                                     dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_AM)};
    return widths;
}

/* A config apply that changed the configured width of an analog kind from @p configured_before, once it has made its
   requests (the scope's resume included): the change counts for a refusal where a later request of that kind lands, as
   a width command's change does, whether the apply asked the front end for that width or not (the kind not in force,
   the kind a switch in the same config leaves, one a scan row's own width shadows) (svc_note_analog_width_change()). */
static void
ui_note_config_width_changes(const dsd_opts* opts, const dsd_state* state, const ui_analog_widths* configured_before) {
    const ui_analog_widths now = ui_configured_analog_widths(opts, state);
    for (int kind = DSD_ANALOG_DEMOD_FM; kind <= DSD_ANALOG_DEMOD_AM; kind++) {
        const int before_hz = ui_analog_width_before(configured_before, kind);
        if (ui_analog_width_before(&now, kind) != before_hz) {
            svc_note_analog_width_change(opts, state, kind, before_hz);
        }
    }
}

/* The analog widths a command starts from (apply_cmd_scoped()). */
typedef struct {
    ui_analog_widths in_force;   /* taken before a suspend puts the configured ones in dsd_opts */
    int config_apply;            /* 1: a config apply, whose configured-width changes are noted */
    ui_analog_widths configured; /* the configured widths before a config apply */
} ui_cmd_widths_before;

static ui_cmd_widths_before
ui_cmd_widths_before_of(const dsd_opts* opts, const dsd_state* state, const struct dsd_app_command* c) {
    ui_cmd_widths_before before = {{0, 0}, 0, {0, 0}};
    if (!opts) {
        return before;
    }
    before.in_force.nfm_hz = opts->analog_nfm_bandwidth_hz;
    before.in_force.am_hz = opts->analog_am_bandwidth_hz;
    before.config_apply = c && c->id == DSD_APP_CMD_CONFIG_APPLY && state;
    if (before.config_apply) {
        before.configured = ui_configured_analog_widths(opts, state);
    }
    return before;
}

/* The row's constraint back after a command that suspended it (@p scoped) and maybe started a stream meanwhile
   (@p stream) (apply_cmd_resume_scope()), then, for a config apply, the configured widths it changed noted once every
   request it made is made (ui_note_config_width_changes()). Returns -1 when the resume failed. */
static int
apply_cmd_resume_and_note_widths(dsd_opts* opts, dsd_state* state, int scoped, ui_scope_stream stream,
                                 const ui_cmd_widths_before* before) {
    const int resume_failed = scoped && apply_cmd_resume_scope(opts, state, &before->in_force, stream) != 0;
    if (before->config_apply) {
        ui_note_config_width_changes(opts, state, &before->configured);
    }
    return resume_failed ? -1 : 0;
}

/* The configured CTCSS/DCS receive policy, and whether nothing in the session runs detection for it (issue #527). */
typedef struct {
    int mode;
    dsd_tone_set set;
    int unused; /* a list policy (allow or block) that nothing in the session can apply */
} ui_tone_filter_reach;

static ui_tone_filter_reach
ui_tone_filter_reach_of(const dsd_opts* opts, const dsd_state* state) {
    ui_tone_filter_reach reach;
    DSD_MEMSET(&reach, 0, sizeof reach);
    if (!opts || !state) {
        return reach;
    }
    dsd_scan_mode_configured_tone_policy(opts, state, &reach.mode, &reach.set);
    reach.unused = (reach.mode == DSD_TONE_FILTER_ALLOW || reach.mode == DSD_TONE_FILTER_BLOCK)
                   && !dsd_engine_scan_hears_tones(opts, state);
    return reach;
}

/*
 * A tone filter set while AM or a digital mode is active warns once (issue #527). The command line and a scan's start
 * say so for the session they begin; a command says so when it is what left the configured list policy where nothing
 * runs detection (dsd_engine_scan_hears_tones()): a loaded config that sets a policy there, or a decode-mode change, a
 * channel map or a scanner toggle that takes the FM monitor away from the policy in force. A command after which the
 * same policy is still unheard says nothing again.
 */
static void
ui_warn_tone_filter_unreached(const dsd_opts* opts, const dsd_state* state, const ui_tone_filter_reach* before) {
    const ui_tone_filter_reach after = ui_tone_filter_reach_of(opts, state);
    if (!after.unused
        || (before->unused && before->mode == after.mode && dsd_tone_set_same_signals(&before->set, &after.set))) {
        return;
    }
    (void)dsd_scan_mode_warn_tone_filter_unused(opts, state, 0);
}

/* A rigctl request as a toast names it: "NFM 12.5 kHz", "NFM at its own passband". */
static void
ui_rigctl_passband_text(const dsd_rigctl_passband* passband, char* out, size_t out_size) {
    char width[DSD_ANALOG_WIDTH_TEXT_MAX];
    const char* label = dsd_analog_demod_label(passband->kind);
    if (passband->bandwidth_hz > 0 && dsd_analog_width_format(passband->bandwidth_hz, width, sizeof width) == 0) {
        DSD_SNPRINTF(out, out_size, "%s %s", label, width);
    } else {
        DSD_SNPRINTF(out, out_size, "%s at its own passband", label);
    }
}

/*
 * After any command, a rigctl peer that demodulates audio input is asked for the passband the command left in force
 * when it changed it (issue #621, svc_rigctl_follow_passband(), with @p guarded the hold apply_cmd() took): a
 * decode-mode or input switch onto, off or between monitors, a map import, a config; a peer the command brought (a
 * first rigctl connect, a switch onto audio input) only for a width, as the start asks it. The width, -B and "this
 * channel" commands have asked already, and the peer's record skips a request it is known to run. A refusal, or a lost
 * reply, of a config apply's request puts back the configured width of the refused kind the config changed (from
 * @p widths_before; a config sets no -B), asks again for the passband the session then runs, since the peer may run
 * either, and fails the command with the rest of the config applied. Any other command's change stands, with a
 * warning, and so does a config apply's that leaves the monitor (a refused -B, which a tune sends best-effort). Returns
 * -1 when the command fails.
 */
static int
apply_cmd_follow_rigctl_passband(dsd_opts* opts, dsd_state* state, const svc_rigctl_session* before,
                                 const ui_cmd_widths_before* widths_before, int guarded) {
    if (svc_rigctl_follow_passband(opts, state, before, guarded) >= 0) {
        return 0;
    }
    const svc_rigctl_session refused = svc_rigctl_session_now(opts, state);
    char refused_text[48];
    ui_rigctl_passband_text(&refused.request, refused_text, sizeof refused_text);
    /* Undoing a monitor's passband with a digital mode's -B (FOLLOW) is best-effort, as a tune's -B is: the change
       stands, a config apply's included. */
    if (!widths_before->config_apply || refused.request.source == DSD_RIGCTL_PASSBAND_FOLLOW) {
        LOG_WARN("WARNING: The rigctl peer refused %s; the setting stands.\n", refused_text);
        ui_set_toast(state, 5, "Rigctl peer refused %s (see log)", refused_text);
        return 0;
    }
    const int kind = refused.request.kind;
    const int old_hz = ui_analog_width_before(&widths_before->configured, kind);
    if (old_hz == dsd_scan_mode_configured_analog_width(opts, state, kind)) {
        /* The config changed what runs (a mode or an input), not the width: nothing to put back. */
        LOG_WARN("WARNING: The rigctl peer refused %s after a config apply; the config stays applied.\n", refused_text);
        ui_set_toast(state, 5, "Config applied; the rigctl peer refused %s (see log)", refused_text);
        return -1;
    }
    (void)svc_store_analog_width_setting(opts, state, kind, old_hz);
    svc_note_setting_put_back();
    (void)svc_rigctl_follow_passband(opts, state, &refused, guarded);
    dsd_app_analog_width_view view;
    (void)dsd_app_analog_width_view_get(opts, state, NULL, &view);
    char setting[DSD_APP_ANALOG_WIDTH_TEXT_MAX];
    (void)dsd_app_analog_width_setting_text(&view, kind, old_hz, setting, sizeof setting);
    const char* label = dsd_analog_demod_label(kind);
    LOG_WARN("WARNING: The rigctl peer refused %s after a config apply; the %s width stays %s.\n", refused_text, label,
             setting);
    ui_set_toast(state, 5, "Config applied; the rigctl peer refused %s: the %s width stays %s", refused_text, label,
                 setting);
    return -1;
}

/* What a group list import, reload or clear finds before it runs (spec R3): whether the global list judges the active
   calls, which dsd_scan_groups_row_active() can say only before the suspend sets a -Y row's or trunk-scan target's own
   list aside, and which of them it blocks already. */
typedef struct {
    int global_list; /* the command changes the list that judges the calls */
    unsigned int blocked;
} ui_group_list_calls;

static int
command_replaces_group_list(const struct dsd_app_command* c) {
    return c
           && (c->id == DSD_APP_CMD_IMPORT_GROUP_LIST || c->id == DSD_APP_CMD_IMPORT_GROUP_LIST_RELOAD
               || c->id == DSD_APP_CMD_IMPORT_GROUP_LIST_CLEAR);
}

static ui_group_list_calls
ui_group_list_calls_before(const dsd_opts* opts, const dsd_state* state, const struct dsd_app_command* c) {
    ui_group_list_calls before = {0, 0U};
    before.global_list = command_replaces_group_list(c) && opts && state && !dsd_scan_groups_row_active(state);
    if (before.global_list) {
        before.blocked = tg_listen_blocked_slots(opts, state);
    }
    return before;
}

/* After the scopes resume, with the row's settings and list back in force, and still under the tick guard: a call the
   new global list blocks is released, as a row edit releases it. A row's or target's own list did not change, so its
   calls stay. A failed return tune is said after the command's own toast (whether the list applied comes first);
   returns -1 then. */
static int
ui_group_list_release_calls(dsd_opts* opts, dsd_state* state, const ui_group_list_calls* before) {
    if (!before->global_list) {
        return 0;
    }
    char outcome[sizeof state->ui_msg];
    DSD_SNPRINTF(outcome, sizeof outcome, "%s", state->ui_msg);
    return tg_listen_release_blocked_calls(opts, state, ~before->blocked, outcome[0] ? outcome : NULL)
                   == UI_CMD_APPLY_FAILED
               ? -1
               : 0;
}

static int
apply_cmd_scoped(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, int guarded,
                 ui_cmd_result_codes* codes) {
    /* Before the suspend, so it is the request the row in force made. */
    const svc_rigctl_session rigctl_before = svc_rigctl_session_now(opts, state);
    const int mode_update = command_updates_scan_mode(c);
    const int was_scanner = opts && opts->scanner_mode == 1;
    const ui_cmd_widths_before widths_before = ui_cmd_widths_before_of(opts, state, c);
    const ui_tone_filter_reach tone_before = ui_tone_filter_reach_of(opts, state);
    const ui_group_list_calls group_calls = ui_group_list_calls_before(opts, state, c);
    const int scoped = mode_update && opts && state && dsd_scan_mode_suspend(opts, state);
    const int group_update = command_replaces_group_list(c) || (c && c->id == DSD_APP_CMD_CONFIG_APPLY);
    const int groups_suspended = group_update && dsd_scan_groups_suspend(state);
    /* A stream the command starts while the scope is suspended opens on other settings than the row the resume puts
       back: a reopen on the configured ones, a rollback's restart on the row as it ran before (issue #578). One a
       command that leaves the scope in force starts opens on the row's settings with the CQPSK state an open picks,
       and is asked for the row's profile at once (ui_publish_row_to_started_stream()). */
    const unsigned int starts_before = svc_rtl_start_count();
    const int result = apply_cmd_unscoped(opts, state, c, codes);
    const ui_scope_stream stream = ui_scope_stream_of(starts_before);
    if (groups_suspended) {
        dsd_scan_groups_resume(state);
    }
    if (ui_cmd_leaves_scanner_scope(opts, state, was_scanner)) {
        apply_cmd_leave_scanner_scope(opts, state, guarded);
    }
    if (!scoped && stream != UI_SCOPE_STREAM_KEPT) {
        ui_publish_row_to_started_stream(opts, state);
    }
    if (apply_cmd_resume_and_note_widths(opts, state, scoped, stream, &widths_before) != 0) {
        return UI_CMD_APPLY_FAILED;
    }
    const int release_failed = ui_group_list_release_calls(opts, state, &group_calls) != 0;
    apply_cmd_fall_back_from_am_on_pcm(opts, state, c);
    apply_cmd_note_tetra_on_pcm(opts, state);
    const int rigctl_refused = apply_cmd_follow_rigctl_passband(opts, state, &rigctl_before, &widths_before, guarded);
    ui_warn_tone_filter_unreached(opts, state, &tone_before);
    return rigctl_refused || release_failed ? UI_CMD_APPLY_FAILED : result;
}

/* A command that can change what an active call may play or record: the talkgroup policy store, the hold, the allow
   list, the unknown-talkgroups-only record switch (issue #708), or the configured receive policy (issue #637), whose
   boundary ends calls, drains the playout and rotates the per-call WAVs as the watchdog's release does. */
static int
command_changes_call_verdict(const struct dsd_app_command* c) {
    return command_writes_policy_store(c)
           || (c
               && (c->id == DSD_APP_CMD_TG_HOLD_TOGGLE || c->id == DSD_APP_CMD_TG_HOLD_SET
                   || c->id == DSD_APP_CMD_TRUNK_WLIST_TOGGLE || c->id == DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET
                   || c->id == DSD_APP_CMD_RECEIVE_SET));
}

/* A command that changes what the P25 Phase 2 playout reads as it plays: a call's verdict, a slot switch (with the
   vocoder output buffers a slot switched off rewinds) or the slot preference. */
static int
command_feeds_playout(const struct dsd_app_command* c) {
    return command_changes_call_verdict(c)
           || (c
               && (c->id == DSD_APP_CMD_SLOT1_TOGGLE || c->id == DSD_APP_CMD_SLOT2_TOGGLE
                   || c->id == DSD_APP_CMD_SLOTS_ONOFF_SET || c->id == DSD_APP_CMD_SLOT_PREF_CYCLE
                   || c->id == DSD_APP_CMD_SLOT_PREF_SET));
}

/* A command that rewrites decoder-owned P25 trunking state the watchdog's TUNED tick reads: the hand-set Phase 2
   parameters, whose WACN/SYSID of another system resets the IDEN tables and empties the patch table through its owner
   rule (p25_update_system_identity(), dsd_p25_patch_note_system()) while the tick's patch re-resolution reads it. */
static int
command_changes_p25_system(const struct dsd_app_command* c) {
    return c && c->id == DSD_APP_CMD_P25_P2_PARAMS_SET;
}

/* A command that writes what the TUNED tick's patched-call re-resolution (p25_slot_refresh_patch()) reads through the
   talkgroup policy, besides what command_changes_call_verdict() covers (the policy store, the Hold, the allow list, the
   unknown-only record switch): the group, private, data and encrypted tune switches, the encryption lockout ledger, and
   the lockout's key epoch, which every key and decryption edit bumps (dsd_enc_lockout_bump_key_epoch()). */
static int
command_changes_tune_policy(const struct dsd_app_command* c) {
    static const int commands[] = {
        DSD_APP_CMD_TRUNK_GROUP_TOGGLE, DSD_APP_CMD_TRUNK_PRIV_TOGGLE, DSD_APP_CMD_TRUNK_DATA_TOGGLE,
        DSD_APP_CMD_TRUNK_ENC_TOGGLE,   DSD_APP_CMD_ENC_LOCKOUT_CLEAR, DSD_APP_CMD_KEY_BASIC_SET,
        DSD_APP_CMD_KEY_SCRAMBLER_SET,  DSD_APP_CMD_KEY_RC4DES_SET,    DSD_APP_CMD_KEY_HYTERA_SET,
        DSD_APP_CMD_KEY_AES_SET,        DSD_APP_CMD_KEY_TYT_AP_SET,    DSD_APP_CMD_KEY_RETEVIS_RC2_SET,
        DSD_APP_CMD_KEY_TYT_EP_SET,     DSD_APP_CMD_KEY_KEN_SCR_SET,   DSD_APP_CMD_KEY_ANYTONE_BP_SET,
        DSD_APP_CMD_KEY_XOR_SET,        DSD_APP_CMD_KEY_DIRECT_SET,    DSD_APP_CMD_DECRYPTION_APPLY,
        DSD_APP_CMD_IMPORT_KEYS_DEC,    DSD_APP_CMD_IMPORT_KEYS_HEX,   DSD_APP_CMD_IMPORT_KEYS_CLEAR,
    };
    if (!c) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (commands[i] == c->id) {
            return 1;
        }
    }
    return 0;
}

/* A command that writes an input of the watchdog's TUNED tick other than the playout's. */
static int
command_writes_tick_inputs(const struct dsd_app_command* c) {
    return command_changes_p25_system(c) || command_changes_tune_policy(c);
}

/* A command that opens, closes or publishes a per-call, static or raw WAV. The watchdog's release publishes and reopens
   the per-call WAVs through the event layer, and its playout drain writes the static WAV, both under the tick guard, so
   these commands take it too (issue #661). Commands that reach the WAVs only through the event layer hold its call-state
   lock, as the watchdog's event processing does. */
static int
command_touches_wav_outputs(const struct dsd_app_command* c) {
    return c
           && (c->id == DSD_APP_CMD_WAV_START || c->id == DSD_APP_CMD_WAV_STOP || c->id == DSD_APP_CMD_WAV_TOGGLE
               || c->id == DSD_APP_CMD_WAV_STATIC_OPEN || c->id == DSD_APP_CMD_WAV_RAW_OPEN);
}

/* Why a command is refused before its handler runs. */
typedef enum {
    UI_CMD_REFUSAL_NONE = 0,
    UI_CMD_REFUSAL_SEARCH,   /* Signal search owns the receiver */
    UI_CMD_REFUSAL_PLAYBACK, /* MBE files play (-r) */
} ui_cmd_refusal;

static int
command_allowed_during_search(const struct dsd_app_command* c) {
    switch (c->id) {
        case DSD_APP_CMD_SIGNAL_SEARCH_START:
        case DSD_APP_CMD_SIGNAL_SEARCH_CONTROL:
        case DSD_APP_CMD_QUIT:
        case DSD_APP_CMD_TOGGLE_MUTE:
        case DSD_APP_CMD_GAIN_SET:
        case DSD_APP_CMD_GAIN_DELTA:
        case DSD_APP_CMD_AGAIN_SET:
        case DSD_APP_CMD_AGAIN_DELTA:
        case DSD_APP_CMD_UI_MSG_CLEAR:
        case DSD_APP_CMD_RUNTIME_CONFIG_APPLY:
        /* Names the file the session autosaves to, no receiver setting: a Save as made during a search lands, and
           releases the loads it wrote over (issue #1024). */
        case DSD_APP_CMD_CONFIG_METADATA_SET:
        case DSD_APP_CMD_IMPORT_DELETE: return 1;
        default: return 0;
    }
}

/* The commands taken while MBE files play (-r). The file reader keeps a record's protocol, keys and call across its
   frames and the commands run between two of them, so only those that change none of these, and open no input or
   receiver, are listed; any other is refused, a new one too until it is added here. */
static const int k_playback_command_ids[] = {
    DSD_APP_CMD_QUIT,
    DSD_APP_CMD_TOGGLE_MUTE,
    DSD_APP_CMD_GAIN_SET,
    DSD_APP_CMD_GAIN_DELTA,
    DSD_APP_CMD_AGAIN_SET,
    DSD_APP_CMD_AGAIN_DELTA,
    DSD_APP_CMD_UI_MSG_CLEAR,
    DSD_APP_CMD_CONFIG_METADATA_SET,
    DSD_APP_CMD_RUNTIME_CONFIG_APPLY,
    DSD_APP_CMD_IMPORT_DELETE,
    DSD_APP_CMD_TOGGLE_COMPACT,
    DSD_APP_CMD_PAYLOAD_TOGGLE,
    DSD_APP_CMD_HISTORY_CYCLE,
    DSD_APP_CMD_EH_NEXT,
    DSD_APP_CMD_EH_PREV,
    DSD_APP_CMD_EH_TOGGLE_SLOT,
    DSD_APP_CMD_UI_SHOW_DSP_PANEL_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_METRICS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_AFFIL_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_NEIGHBORS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_IDEN_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_CCC_TOGGLE,
    DSD_APP_CMD_UI_SHOW_CHANNELS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_CALLSIGN_TOGGLE,
    DSD_APP_CMD_UI_SHOW_UNIT_ACTIVITY_TOGGLE,
};

static int
command_allowed_during_playback(const dsd_opts* opts, const struct dsd_app_command* c) {
    /* The null output (audio_out_type 9) plays nothing: an unmute would only say "Output: On". */
    if (c->id == DSD_APP_CMD_TOGGLE_MUTE && opts->audio_out_type == 9) {
        return 0;
    }
    return ui_cmd_id_in_list(c->id, k_playback_command_ids,
                             sizeof k_playback_command_ids / sizeof k_playback_command_ids[0]);
}

static int
command_during_playback(const dsd_opts* opts) {
    return opts && opts->playfiles == 1;
}

static ui_cmd_refusal
command_refusal(const dsd_opts* opts, const dsd_state* state, const struct dsd_app_command* c) {
    if (dsd_engine_signal_search_active(state) && !command_allowed_during_search(c)) {
        return UI_CMD_REFUSAL_SEARCH;
    }
    if (command_during_playback(opts) && !command_allowed_during_playback(opts, c)) {
        return UI_CMD_REFUSAL_PLAYBACK;
    }
    return UI_CMD_REFUSAL_NONE;
}

/* A tagged squelch request refused before its handler runs (command_refusal()) is answered as refused, as one its
   handler refuses is (ui_cmd_handle_rtl_set_sql_setting()), so the sender settles it from the state snapshot instead of
   waiting on a request it cannot tell from one still queued (issue #899). */
static void
ui_cmd_answer_refused_squelch_request(dsd_state* state, const struct dsd_app_command* c) {
    dsd_app_squelch_setting_payload payload;
    if (!state || c->id != DSD_APP_CMD_RTL_SET_SQL_SETTING || c->n != sizeof payload) {
        return;
    }
    DSD_MEMCPY(&payload, c->data, sizeof payload);
    if (payload.request_id != 0U) {
        state->squelch_request_answered = payload.request_id;
        state->squelch_request_applied = 0U;
    }
}

/* Refuse @p c before anything of it applies: the toast, and what every command with a retained result answers. A
   decryption request and an export are answered by the drain, which publishes theirs (ui_cmd_result_codes::refused). A
   loaded config keeps its ticket unsettled, so the exit autosave stays held (cfg_finish_config_command()). */
static int
ui_cmd_refuse(dsd_state* state, const struct dsd_app_command* c, ui_cmd_refusal why, ui_cmd_result_codes* codes) {
    const int search = why == UI_CMD_REFUSAL_SEARCH;
    ui_set_toast(state, 4, "%s",
                 search ? "Stop Signal search before changing receiver settings" : "Not available while files play");
    codes->scan_list = search ? DSD_APP_SCAN_LIST_SET_SEARCH : DSD_APP_SCAN_LIST_SET_UNAVAILABLE;
    codes->dmr_channel = search ? DSD_APP_DMR_CHANNEL_SET_SEARCH : DSD_APP_DMR_CHANNEL_SET_UNAVAILABLE;
    codes->refused = 1;
    dsd_app_recording_command_resolved(recording_command_id(c), DSD_APP_RECORDING_COMMAND_REFUSED);
    ui_cmd_answer_refused_squelch_request(state, c);
    return UI_CMD_APPLY_FAILED;
}

/* How an applied command left the queue, for the recording view (issue #708). A config apply's is its recording's: the
   rest of a config can fail or need a restart while its recording applied, or apply while its recording failed. */
static int
recording_command_outcome(const struct dsd_app_command* c, int result) {
    if (result == UI_CMD_APPLY_UNSUPPORTED) {
        return DSD_APP_RECORDING_COMMAND_REFUSED;
    }
    if (c->id == DSD_APP_CMD_CONFIG_APPLY) {
        return g_config_recording_applied ? DSD_APP_RECORDING_COMMAND_APPLIED : DSD_APP_RECORDING_COMMAND_FAILED;
    }
    return result == UI_CMD_APPLY_COMPLETED ? DSD_APP_RECORDING_COMMAND_APPLIED : DSD_APP_RECORDING_COMMAND_FAILED;
}

/* The chain a command may move (apply_cmd()): the decoder's, and on a running RTL front end the CQPSK state it was last
   asked for, which the DSP menu's CQPSK toggle moves alone (svc_toggle_rtl_cqpsk()). */
static dsd_frame_sync_chain
cmd_chain_of(const dsd_opts* opts, const dsd_state* state) {
    dsd_frame_sync_chain chain = {0, 0, -1};
    if (!state) {
        return chain;
    }
    chain.rf_mod = state->rf_mod;
    chain.sps_hunt_idx = state->sps_hunt_idx;
#ifdef USE_RADIO
    if (opts && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx) {
        chain.front_end_cqpsk = rtl_stream_requested_cqpsk();
    }
#else
    (void)opts;
#endif
    return chain;
}

/* A config that restarts or reopens the running radio (cfg_radio_reopen(), issue #1072) is refused whole while a tune is
   unanswered: a trunking state machine's, a scan row's or target's, or a manual one. The stop would drop the tune, and
   the start would open on whichever of the two channels the options name. So is one that asks for a frequency
   (cfg_asked_frequency(): not one a scan overrides, which moves nothing), even the tune's own target: the tune can still
   fail, and take the receiver and the options off it after the load (issue #1174). A tune is answered within moments, by
   the receiver or by its end, so the same config loads then. */
static int
cfg_check_no_tune_in_progress(const dsd_opts* opts, dsd_state* state, const dsdneoUserConfig* cfg) {
    if (!state->rtl_ctx || !svc_tune_in_progress()
        || (cfg_asked_frequency(opts, state, cfg) == 0U && cfg_radio_reopen(opts, state, cfg) == CFG_REOPEN_NONE)) {
        return UI_CMD_APPLY_COMPLETED;
    }
    LOG_WARN("Config not applied: it restarts or tunes the radio, which is still tuning; load it again.\n");
    ui_set_toast(state, 5, "Config not applied: a tune is in progress; load it again");
    return UI_CMD_APPLY_FAILED;
}

/* Whether @p c is a config apply refused for its [input] over a running radio (cfg_check_input_over_running_radio()),
   checked before the command changes anything: before the scan scope's suspend, the guards and the payload's own
   checks (a short payload is left to the handler's). The payload bytes carry no alignment: the config is read from an
   aligned copy. */
static int
config_refused_over_running_radio(const dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c) {
    if (!opts || !state || !c || c->id != DSD_APP_CMD_CONFIG_APPLY || c->n < sizeof(dsdneoUserConfig)) {
        return 0;
    }
    dsdneoUserConfig* cfg = (dsdneoUserConfig*)malloc(sizeof *cfg);
    if (!cfg) {
        ui_set_toast(state, 5, "Config not applied: out of memory");
        return 1;
    }
    DSD_MEMCPY(cfg, c->data, sizeof *cfg);
    /* And the refusals of its [input] that refuse the load whole (issue #947): a file_path that names an input, a
       flagged IF value no INI text gives, a fixed live stream it cannot run, a change to the running IF audio input, or
       a switch to one. Found after the suspend, they too ended the call a resumed row's polarity reset. */
    const int loaded_file = c->n >= sizeof(dsd_app_config_load_payload);
    const int refused = cfg_check_device_selectors(state, cfg) != UI_CMD_APPLY_COMPLETED
                        || cfg_check_if_settings_values(state, cfg) != UI_CMD_APPLY_COMPLETED
                        || cfg_check_input_over_running_radio(opts, state, cfg) != UI_CMD_APPLY_COMPLETED
                        || cfg_check_input_values(opts, state, cfg, loaded_file) != UI_CMD_APPLY_COMPLETED
                        || cfg_check_no_tune_in_progress(opts, state, cfg) != UI_CMD_APPLY_COMPLETED;
    DSD_SECURE_ZERO(cfg, sizeof *cfg);
    free(cfg);
    return refused;
}

#ifdef USE_RADIO
/* Note what the receiver runs, before the command suspends a scope, stages a mode or writes another input over it.
   Choosing an input lets go of what was followed and opens where the options say, the running one chosen again too. */
static void
command_hold_running_stream(const dsd_opts* opts, const dsd_state* state, const struct dsd_app_command* c) {
    if (c->id != DSD_APP_CMD_RTL_ENABLE_INPUT && c->id != DSD_APP_CMD_AIRSPY_ENABLE_INPUT) {
        svc_rtl_hold_running_stream(opts, state);
    }
}
#endif

/* @p codes receives what a DSD_APP_CMD_SCAN_LIST_SET (issue #697) or DSD_APP_CMD_DMR_CHANNEL_SET (discussion #900) did,
   for its retained result: SEARCH when Signal search refuses it, UNAVAILABLE when MBE playback does, the handler's
   answer once it ran, INVALID for anything that stops it before then. */
static int
apply_cmd(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* c, ui_cmd_result_codes* codes) {
    codes->scan_list = DSD_APP_SCAN_LIST_SET_INVALID;
    codes->dmr_channel = DSD_APP_DMR_CHANNEL_SET_INVALID;
    codes->refused = 0;
    const ui_cmd_refusal refusal = command_refusal(opts, state, c);
    if (refusal != UI_CMD_REFUSAL_NONE) {
        return ui_cmd_refuse(state, c, refusal, codes);
    }
    dsd_managed_command_runs(c->files);
    if (command_during_playback(opts)) {
        /* The handler alone. No listed command records, moves the receiver or edits a scan row's settings, and what
           follows a command below may change the mode for an input that playback never reads
           (apply_cmd_fall_back_from_am_on_pcm()). */
        return apply_cmd_unscoped(opts, state, c, codes);
    }
    if (config_refused_over_running_radio(opts, state, c)) {
        /* Resolved here, not through recording_command_outcome(): its config answer is the [recording] result this
           command never reached, which still holds the previous config's. */
        dsd_app_recording_command_resolved(recording_command_id(c), DSD_APP_RECORDING_COMMAND_FAILED);
        return UI_CMD_APPLY_FAILED;
    }

    /* What the P25 Phase 2 playout reads changes under the tick guard, which the watchdog's release holds from the
       verdict it takes before its return tune to the drain after it. A call's new verdict is taken before the guard is
       free again: what the playout queued for an active call plays under the verdict the command left, also when the
       call ends before the next emission (issue #651). */
    const int guarded = command_feeds_playout(c) || command_touches_wav_outputs(c) || command_writes_tick_inputs(c);
    if (guarded) {
        if (!p25_sm_tick_guard_try_enter()) {
#ifdef DSD_NEO_TEST_HOOKS
            (void)dsd_atomic_u64_fetch_add_relaxed(&g_test_policy_guard_waits, 1U);
#endif
            p25_sm_tick_guard_enter();
        }
    }
    g_apply_cmd_guard_held = guarded;
    g_config_recording_applied = 0;
    /* Every modulation or symbol profile change made outside the frame sync and the engine's tunes is a command's (the
       modulation controls, the DSP menu's CQPSK toggle, the P25p2 helper, a config's [demod] or [mode], an import, a
       scan scope's resume), and each writes the chain before or without publishing it, or moves the front end alone:
       compared across the whole command, so one that restates the chain in force, or a scoped one whose row puts the
       same chain back, keeps the P25 proof. */
    const dsd_frame_sync_chain chain_before = cmd_chain_of(opts, state);
#ifdef USE_RADIO
    command_hold_running_stream(opts, state, c);
#endif
    const int result = apply_cmd_scoped(opts, state, c, guarded, codes);
#ifdef USE_RADIO
    svc_rtl_release_running_stream();
#endif
    dsd_frame_sync_note_chain_change(chain_before, cmd_chain_of(opts, state));
    g_apply_cmd_guard_held = 0;
    if (guarded) {
        if (state && command_changes_call_verdict(c)) {
            dsd_p25p2_playout_note_policy(opts, state);
        }
        p25_sm_tick_guard_leave();
    }
    dsd_app_recording_command_resolved(recording_command_id(c), recording_command_outcome(c, result));
    return result;
}

/* A "this channel" width edit's request (not a scan leave's): its edit goes back, never the configured width (issue
 * #518). Returns 1 when the refusal was the edit's and is settled. */
static int
ui_settle_refused_row_edit(dsd_opts* opts, dsd_state* state, const svc_monitor_refusal* refusal) {
    char row_notice[DSD_APP_SCAN_ROW_NOTICE_SIZE];
    if (refusal->scan_leave
        || !dsd_app_scan_row_edit_settle_refusal(opts, state, refusal, row_notice, sizeof row_notice)) {
        return 0;
    }
    ui_set_toast(state, 5, "%s", row_notice);
    ui_sync_analog_default_squelch(opts, state);
    dsd_telemetry_publish_opts_snapshot(opts);
    dsd_telemetry_publish_snapshot(state);
    return 1;
}

/*
 * An analog monitor request the demod thread refused where it landed (a retune moved the demod rate after its width was
 * checked) is not in force, so the decoder follows what the front end kept, the toast says why, and frontends see it at
 * once: a front end still on the digital family never made the switch onto the monitor, and one still running the
 * other analog kind never made the switch between FM and AM, so the decoder goes back to the mode it had
 * (ui_revert_analog_entry()); one on the analog family of the kind asked for kept the width it ran, and the configured
 * width goes back to that one, as the stream recorded the setting (so of two requests queued back to back, the first
 * taken and the second refused, the first one's width stands, and an explicit 6000 Hz AM width stays explicit rather
 * than turning into the default it filters the same as). Under a scan row it goes back to the configured width the
 * front end ran, never to a row's own width (svc_restore_analog_width()): from before the refused change, or from
 * before the first of two the demod thread took together, the first replaced by the second in its queue.
 *
 * A scan leave's return to the monitor, refused at once or where it landed, or a request that carried it on
 * (svc_leave_channel_scan()), is reconciled as ui_settle_refused_scan_leave() says (issue #578), since a typed row may
 * have left the front end off the monitor with the width setting untouched, unless a request queued after it decides
 * the front end instead (svc_monitor_refusal::superseded), or the scan goes on (ui_scan_goes_on(): a channel-map adopt
 * or a RadioReference import that keeps the scanner on), whose next row's tune decides it. A switch onto the monitor or
 * between FM and AM armed before the leave goes back first (ui_revert_analog_entry()) when the front end kept the
 * digital family or the other kind, and is dropped when it kept the analog family of the kind asked for, but in neither
 * of those two cases, which are checked first, before anything else is done with the refusal
 * (ui_scan_leave_left_to_later()), whatever the front end kept: the old mode's profile would replace the later
 * request's (a CQPSK toggle made before the demod thread took the return), or go back on a return the scan has moved on
 * from, and dropping the switch would leave no mode to go back to. The switch then stays armed, since the later request
 * or the row's tune, which is no monitor request, did not make it either, and the next monitor request's outcome
 * settles it (dropped once one is taken, gone back when one is refused off the kind asked for), or a revert finds the
 * configured settings moved on and drops it. A switch the leave's refusal put back asks the front end for the kind it
 * restores with the leave carried on, so a refusal of that request, at once or where it lands, is reconciled for that
 * kind as the leave's own would be.
 *
 * A request the demod thread never took (SVC_MONITOR_REQUEST_SUPERSEDED: a later request replaced it in the stream's
 * queue, or a retune's receive family retired it, as a scan that goes on to an analog row does with a leave's return)
 * is neither taken nor refused: what replaced it decides the front end, nothing is reconciled, and a switch armed
 * before it stays armed for the next monitor request to settle, as for a scan leave left to later (issue #578).
 */
static void
ui_settle_receive_requests(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    svc_monitor_refusal refusal = {0};
    const int outcome = svc_take_monitor_request_outcome(opts, state, &refusal);
    if (outcome == SVC_MONITOR_REQUEST_TAKEN) {
        ui_analog_entry_settled(opts, state); /* the front end took the switch, or a request made after it */
        return;
    }
    /* Nothing outstanding, still pending, or superseded before the front end took it: an armed switch stays armed. */
    if (outcome != SVC_MONITOR_REQUEST_REFUSED) {
        return;
    }
    /* A scan leave's refusal that a later request superseded, or whose scan goes on, is left to that request or to the
       next row's tune before any branch below touches an armed switch, whatever the front end kept: going back would
       publish the old mode's profile over it, and dropping the switch would lose the mode to go back to. Neither is a
       monitor request (one would have taken the record over), so the front end has made the switch no more than
       before, and it stays armed. */
    if (ui_scan_leave_left_to_later(opts, state, &refusal)) {
        return;
    }
    if (ui_settle_refused_row_edit(opts, state, &refusal)) {
        return;
    }
    int changed = 0;
    if (!refusal.kept_analog || refusal.kept_kind != refusal.kind) {
        changed = ui_revert_analog_entry(opts, state, refusal.width_hz, &refusal);
        if (!changed && refusal.scan_leave) {
            changed = ui_settle_refused_scan_leave(opts, state, &refusal);
        }
    } else if (refusal.scan_leave) {
        ui_analog_entry_settled(opts, state); /* the front end runs the analog family of the kind the switch was onto */
        changed = ui_settle_refused_scan_leave(opts, state, &refusal);
    } else {
        ui_analog_entry_settled(opts, state);
        const int kept_hz = refusal.kept_width_hz;
        if (dsd_app_analog_width_setting_hz(opts, refusal.kind) == refusal.width_hz && kept_hz != refusal.width_hz) {
            /* The width has not changed again since. */
            ui_restore_refused_analog_width(opts, state, refusal.kind, refusal.width_hz, kept_hz,
                                            refusal.configured_before_hz);
            changed = 1;
        }
    }
    if (changed) {
        /* The settings put back run their squelch, the analog default where it belongs (issue #899), before the
           frontends see them. */
        ui_sync_analog_default_squelch(opts, state);
        dsd_telemetry_publish_opts_snapshot(opts);
        dsd_telemetry_publish_snapshot(state);
    }
}

/* Commands that can wait while a decoder holds one carrier in a loop of its own (issue #637): display and UI state,
   audio, keys and decryption, recording and exports, and front-end tweaks often dragged as sliders (RF gain, PPM,
   squelch level, volume). Every other command returns that decoder to the frame loop, so one this list misses costs at
   most a superframe of audio, never a stall behind the carrier. */
static const int k_deferred_commands[] = {
    /* Display and UI state. */
    DSD_APP_CMD_TOGGLE_COMPACT,
    DSD_APP_CMD_HISTORY_CYCLE,
    DSD_APP_CMD_PAYLOAD_TOGGLE,
    DSD_APP_CMD_P25_GA_TOGGLE,
    DSD_APP_CMD_CONST_TOGGLE,
    DSD_APP_CMD_CONST_NORM_TOGGLE,
    DSD_APP_CMD_CONST_GATE_DELTA,
    DSD_APP_CMD_EYE_TOGGLE,
    DSD_APP_CMD_EYE_UNICODE_TOGGLE,
    DSD_APP_CMD_MOUSE_WHEEL_TOGGLE,
    DSD_APP_CMD_EYE_COLOR_TOGGLE,
    DSD_APP_CMD_FSK_HIST_TOGGLE,
    DSD_APP_CMD_SPECTRUM_TOGGLE,
    DSD_APP_CMD_SPEC_SIZE_DELTA,
    DSD_APP_CMD_EH_NEXT,
    DSD_APP_CMD_EH_PREV,
    DSD_APP_CMD_EH_TOGGLE_SLOT,
    DSD_APP_CMD_EH_RESET,
    DSD_APP_CMD_UI_MSG_CLEAR,
    DSD_APP_CMD_UI_SHOW_DSP_PANEL_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_METRICS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_AFFIL_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_NEIGHBORS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_IDEN_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_CCC_TOGGLE,
    DSD_APP_CMD_UI_SHOW_CHANNELS_TOGGLE,
    DSD_APP_CMD_UI_SHOW_P25_CALLSIGN_TOGGLE,
    DSD_APP_CMD_UI_SHOW_UNIT_ACTIVITY_TOGGLE,
    DSD_APP_CMD_CALL_ALERT_TOGGLE,
    DSD_APP_CMD_CALL_ALERT_EVENTS_SET,
    DSD_APP_CMD_CONFIG_METADATA_SET,
    /* Audio. */
    DSD_APP_CMD_TOGGLE_MUTE,
    DSD_APP_CMD_REVERSE_MUTE_TOGGLE,
    DSD_APP_CMD_ALL_MUTES_TOGGLE,
    DSD_APP_CMD_SLOT1_TOGGLE,
    DSD_APP_CMD_SLOT2_TOGGLE,
    DSD_APP_CMD_SLOT_PREF_CYCLE,
    DSD_APP_CMD_SLOT_PREF_SET,
    DSD_APP_CMD_SLOTS_ONOFF_SET,
    DSD_APP_CMD_GAIN_DELTA,
    DSD_APP_CMD_AGAIN_DELTA,
    DSD_APP_CMD_GAIN_SET,
    DSD_APP_CMD_AGAIN_SET,
    DSD_APP_CMD_LPF_TOGGLE,
    DSD_APP_CMD_HPF_TOGGLE,
    DSD_APP_CMD_PBF_TOGGLE,
    DSD_APP_CMD_HPF_D_TOGGLE,
    DSD_APP_CMD_INPUT_VOL_CYCLE,
    DSD_APP_CMD_INPUT_VOL_SET,
    DSD_APP_CMD_INPUT_WARN_DB_SET,
    DSD_APP_CMD_INPUT_MONITOR_TOGGLE,
    DSD_APP_CMD_PULSE_OUT_SET,
    DSD_APP_CMD_UDP_OUT_CFG,
    /* Keys and decryption. */
    DSD_APP_CMD_KEY_BASIC_SET,
    DSD_APP_CMD_KEY_SCRAMBLER_SET,
    DSD_APP_CMD_KEY_RC4DES_SET,
    DSD_APP_CMD_KEY_HYTERA_SET,
    DSD_APP_CMD_KEY_AES_SET,
    DSD_APP_CMD_KEY_TYT_AP_SET,
    DSD_APP_CMD_KEY_RETEVIS_RC2_SET,
    DSD_APP_CMD_KEY_TYT_EP_SET,
    DSD_APP_CMD_KEY_KEN_SCR_SET,
    DSD_APP_CMD_KEY_ANYTONE_BP_SET,
    DSD_APP_CMD_KEY_XOR_SET,
    DSD_APP_CMD_KEY_DIRECT_SET,
    DSD_APP_CMD_FORCE_KEY_SET,
    DSD_APP_CMD_FORCE_PRIV_TOGGLE,
    DSD_APP_CMD_FORCE_RC4_TOGGLE,
    DSD_APP_CMD_DECRYPTION_APPLY,
    DSD_APP_CMD_IMPORT_KEYS_DEC,
    DSD_APP_CMD_IMPORT_KEYS_HEX,
    DSD_APP_CMD_IMPORT_KEYS_CLEAR,
    DSD_APP_CMD_DMR_LE_TOGGLE,
    DSD_APP_CMD_M17_USER_DATA_SET,
    DSD_APP_CMD_M17_TX_TOGGLE,
    /* Recording, logs and exports. */
    DSD_APP_CMD_WAV_START,
    DSD_APP_CMD_WAV_STOP,
    DSD_APP_CMD_WAV_TOGGLE,
    DSD_APP_CMD_WAV_STATIC_OPEN,
    DSD_APP_CMD_WAV_RAW_OPEN,
    DSD_APP_CMD_RECORD_UNKNOWN_ONLY_SET,
    DSD_APP_CMD_ANALOG_RECORD_MAX_GAP_SET,
    DSD_APP_CMD_ANALOG_RECORD_PREROLL_SET,
    DSD_APP_CMD_DSP_OUT_SET,
    DSD_APP_CMD_SYMCAP_SAVE,
    DSD_APP_CMD_SYMCAP_STOP,
    DSD_APP_CMD_SYMCAP_OPEN,
    DSD_APP_CMD_EVENT_LOG_DISABLE,
    DSD_APP_CMD_EVENT_LOG_SET,
    DSD_APP_CMD_LRRP_SET_HOME,
    DSD_APP_CMD_LRRP_SET_DSDP,
    DSD_APP_CMD_LRRP_SET_CUSTOM,
    DSD_APP_CMD_LRRP_DISABLE,
    DSD_APP_CMD_EXPORT_P25_BANDPLAN,
    DSD_APP_CMD_TG_LIST_EXPORT,
    DSD_APP_CMD_TG_LOCKOUT_PERSIST_SET,
    DSD_APP_CMD_IMPORT_SRC_LIST,
    DSD_APP_CMD_IMPORT_SRC_LIST_CLEAR,
    DSD_APP_CMD_RR_ACCOUNT_SET,
    DSD_APP_CMD_IMPORT_DELETE,
    /* Front-end tweaks. */
    DSD_APP_CMD_RTL_SET_GAIN,
    DSD_APP_CMD_RTL_SET_PPM,
    DSD_APP_CMD_PPM_DELTA,
    DSD_APP_CMD_RTL_SET_SQL_DB,
    DSD_APP_CMD_RTL_SET_SQL_SETTING,
    DSD_APP_CMD_RTL_SET_VOL_MULT,
    DSD_APP_CMD_RTL_SET_BIAS_TEE,
    DSD_APP_CMD_RTLTCP_SET_AUTOTUNE,
    DSD_APP_CMD_RTL_SET_AUTO_PPM,
    /* A runtime config re-parse (a terminal environment edit): the options fields it applies are read where used. */
    DSD_APP_CMD_RUNTIME_CONFIG_APPLY,
    /* A Tier III channel edit (discussion #900 F3) changes only the map: it takes effect from the next grant, and a
       call already followed keeps its carrier, so it waits for the carrier to end rather than finalize that call. */
    DSD_APP_CMD_DMR_CHANNEL_SET,
    /* Put back and clear (issue #672) are judged by their payload: command_scan_flag_edit_needs_frame_loop(). Avoid
       stays out: it steps the scan off the channel on air. */
};

/* The Airspy settings that are front-end tweaks; a device serial or a sample rate reopens the input. */
static const char* const k_deferred_airspy_keys[] = {
    "airspy_gain_mode", "airspy_linearity_gain", "airspy_sensitivity_gain", "airspy_lna_gain", "airspy_mixer_gain",
    "airspy_vga_gain",  "airspy_lna_agc",        "airspy_mixer_agc",        "airspy_bias_tee",
};

static int
command_airspy_setting_deferred(const struct dsd_app_command* c) {
    if (c->n != sizeof(dsd_app_airspy_setting_payload)) {
        return 0;
    }
    dsd_app_airspy_setting_payload edit;
    DSD_MEMCPY(&edit, c->data, sizeof(edit));
    edit.key[sizeof(edit.key) - 1U] = '\0';
    for (size_t i = 0; i < sizeof(k_deferred_airspy_keys) / sizeof(k_deferred_airspy_keys[0]); i++) {
        if (strcmp(edit.key, k_deferred_airspy_keys[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The DSP operations that tune the front end; the CQPSK toggle switches the demodulator. */
static int
command_dsp_op_deferred(const struct dsd_app_command* c) {
    if (c->n != sizeof(dsd_app_dsp_payload)) {
        return 0;
    }
    dsd_app_dsp_payload op;
    DSD_MEMCPY(&op, c->data, sizeof(op));
    return op.op == DSD_APP_DSP_OP_TOGGLE_IQBAL || op.op == DSD_APP_DSP_OP_IQ_DC_TOGGLE
           || op.op == DSD_APP_DSP_OP_IQ_DC_K_DELTA || op.op == DSD_APP_DSP_OP_IQ_DC_K_SET
           || op.op == DSD_APP_DSP_OP_TED_GAIN_SET || op.op == DSD_APP_DSP_OP_TUNER_AUTOGAIN_TOGGLE;
}

/* Whether the trunk-scan target on air of scan @p session owes a departure (issue #697): it is out of the rotation,
   every list holding it off or it the avoided fallback, so the receiver leaves as soon as another target can take it.
   A scan flag edit then starts or cancels that departure, so it cannot wait for the carrier to end: the coordinator's
   tick runs before the drain, and would leave a target a list switched back on (or a put back) was meant to keep, or
   hold the receiver on one a list switched on (or a put back) was meant to let go. Read from the decoder's own state,
   which the coordinator writes at every hop, switch and pause on its thread; a paused scan publishes neither mark. */
static int
scan_departure_owed(const dsd_state* state, uint32_t session) {
    return session != 0U && session == state->trunk_scan_session
           && (state->trunk_scan_active_list_off != 0U || state->trunk_scan_active_avoided != 0U);
}

/* The lists of this scan, capped at the most a scan has. */
static int
scan_list_count(const dsd_state* state) {
    return state->trunk_scan_list_count < DSD_TRUNK_SCAN_MAX_LISTS ? state->trunk_scan_list_count
                                                                   : DSD_TRUNK_SCAN_MAX_LISTS;
}

/* Whether list switch @p set is one the drain takes (scan_list_set_payload_valid()) and names this scan and one of its
   lists (or, switching on, every list). A payload the drain refuses as invalid (enabled 2, say) switches nothing. */
static int
scan_list_set_names_this_scan(const dsd_app_scan_list_set_payload* set, const dsd_state* state) {
    if (!scan_list_set_payload_valid(set) || set->session != state->trunk_scan_session) {
        return 0;
    }
    return (set->list >= 1 && set->list <= scan_list_count(state))
           || (set->list == DSD_APP_SCAN_LIST_ALL && set->enabled != 0U);
}

/* Whether switching off list @p set's list leaves the target on air of this scan (issue #697), with the lists in
   @p lists_on on: the list is one the scan has (checked before it is a bit), it is on, it holds that target
   (trunk_scan_active_lists, every list holding it), and no other list holding it is on. A target another list on holds
   stays on air, its call going on. A paused scan publishes no target on air, so nothing leaves it. */
static int
scan_list_set_leaves_on_air(const dsd_app_scan_list_set_payload* set, const dsd_state* state, unsigned int lists_on) {
    if (set->enabled != 0U || set->list == DSD_APP_SCAN_LIST_ALL || !scan_list_set_names_this_scan(set, state)) {
        return 0;
    }
    const unsigned int bit = 1U << (set->list - 1);
    const unsigned int held = state->trunk_scan_active_lists;
    return (lists_on & bit) != 0U && (held & bit) != 0U && (held & lists_on & ~bit) == 0U;
}

/* The lists @p lists_on, a switch of this scan queued earlier, would leave on once the drain applies @p set: its list on
   or off, or every list on. A switch the coordinator will refuse may still move the mark: that only lets a later switch
   take the frame loop sooner. */
static unsigned int
scan_list_set_lists_after(const dsd_app_scan_list_set_payload* set, const dsd_state* state, unsigned int lists_on) {
    if (!scan_list_set_names_this_scan(set, state)) {
        return lists_on;
    }
    if (set->list == DSD_APP_SCAN_LIST_ALL) {
        return (1U << scan_list_count(state)) - 1U;
    }
    const unsigned int bit = 1U << (set->list - 1);
    return set->enabled != 0U ? (lists_on | bit) : (lists_on & ~bit);
}

/* A trunk-scan list switch (issue #697) moves the receiver when it switches off the last list on that holds the target
   on air, which leaves that target at once, as avoid does, or when that target owes a departure (above). Any other
   switch, "all lists on" and one of a target's lists while another of them stays on included, edits flags and never
   retunes, so it waits for the carrier to end like put back and clear (issue #672). Judged against @p state, the
   asking decoder's own, so the answer is current and costs no walk of the targets, with the lists on as the switches
   of this scan queued before it leave them (@p lists_on, which this one then moves): "list 1 off" and then "list 2 off"
   leave a target lists 1 and 2 hold at the second, though neither alone does. A switch of the list on air that the
   coordinator then refuses as the last one to scan still takes the frame loop: telling that apart walks the targets.
   Without a state, or with a payload of the wrong size, it takes the frame loop; a payload of the right size that the
   drain then refuses (session 0, a list the scan does not have) is judged by its fields like any other, so it waits
   unless it names this scan while its target on air owes a departure. */
static int
command_scan_list_set_deferred(const struct dsd_app_command* c, const dsd_state* state, unsigned int* lists_on) {
    if (state == NULL || c->n != sizeof(dsd_app_scan_list_set_payload)) {
        return 0;
    }
    dsd_app_scan_list_set_payload set;
    DSD_MEMCPY(&set, c->data, sizeof(set));
    if (scan_departure_owed(state, set.session)) {
        return 0;
    }
    const int leaves = scan_list_set_leaves_on_air(&set, state, *lists_on);
    *lists_on = scan_list_set_lists_after(&set, state, *lists_on);
    return !leaves;
}

/* Put back and clear (issue #672) only edit avoid flags, so they wait for the carrier to end, unless this scan's
   target on air owes a departure the edit can start or cancel (scan_departure_owed()): a trunk-scan put back of this
   session, or a clear. A -Y put back, another session's, a malformed one, or any while no state is given keeps
   waiting. */
static int
command_scan_flag_edit_needs_frame_loop(const struct dsd_app_command* c, const dsd_state* state) {
    if (state == NULL) {
        return 0;
    }
    if (c->id == DSD_APP_CMD_SCAN_AVOID_CLEAR) {
        return scan_departure_owed(state, state->trunk_scan_session);
    }
    if (c->n != sizeof(dsd_app_scan_avoid_remove_payload)) {
        return 0;
    }
    dsd_app_scan_avoid_remove_payload put_back;
    DSD_MEMCPY(&put_back, c->data, sizeof(put_back));
    return put_back.kind == (uint32_t)DSD_APP_SCAN_AVOID_KIND_TRUNK_SCAN
           && scan_departure_owed(state, put_back.session);
}

/* Whether queued command @p c returns a decoder holding one carrier in a loop of its own to the frame loop; @p lists_on,
   the trunk-scan lists on as the commands queued before it leave them, follows a list switch. */
static int
command_needs_frame_loop(const struct dsd_app_command* c, const dsd_state* state, unsigned int* lists_on) {
    if (c->id == DSD_APP_CMD_AIRSPY_SET) {
        return !command_airspy_setting_deferred(c);
    }
    if (c->id == DSD_APP_CMD_DSP_OP) {
        return !command_dsp_op_deferred(c);
    }
    if (c->id == DSD_APP_CMD_SCAN_LIST_SET) {
        return !command_scan_list_set_deferred(c, state, lists_on);
    }
    if (c->id == DSD_APP_CMD_SCAN_AVOID_CLEAR || c->id == DSD_APP_CMD_SCAN_AVOID_REMOVE) {
        return command_scan_flag_edit_needs_frame_loop(c, state);
    }
    for (size_t i = 0; i < sizeof(k_deferred_commands) / sizeof(k_deferred_commands[0]); i++) {
        if (k_deferred_commands[i] == c->id) {
            return 0;
        }
    }
    return 1;
}

int
dsd_app_commands_need_frame_loop(const dsd_state* state) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    int needed = 0;
    int lists = 0;
    unsigned int lists_on = state != NULL ? scan_lists_on_mask(state, scan_list_count(state), &lists) : 0U;
    for (size_t i = g_head; i != g_tail && !needed; i = (i + 1) % DSD_APP_CMD_Q_CAP) {
        needed = command_needs_frame_loop(&g_q[i], state, &lists_on);
    }
    dsd_mutex_unlock(&g_mu);
    return needed;
}

int
dsd_app_commands_pending(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    const int pending = !q_is_empty_unlocked();
    dsd_mutex_unlock(&g_mu);
    return pending;
}

/* The stream notice the next drain shows (dsd_app_stream_notice_post()); DSD_STREAM_NOTICE_NONE for none. One slot: a
   notice is a fact about the stream now, so a newer one replaces one not yet shown. */
static atomic_int g_stream_notice = DSD_STREAM_NOTICE_NONE;

/* Why the I/Q capture stopped recording, for the toast that says so: none yet, a seal at a retune's rate change
   (DSD_STREAM_NOTICE_CAPTURE_STOPPED), or a stream restart (dsd_app_note_capture_stopped_at_restart()). */
enum {
    CAPTURE_STOPPED_NONE = 0,
    CAPTURE_STOPPED_RATE_CHANGED = 1,
    CAPTURE_STOPPED_RESTART = 2,
};

/* The I/Q capture stopped recording, in a slot of its own: it changes the options, so a newer stream notice must not
   replace it. */
static atomic_int g_capture_stopped_notice = CAPTURE_STOPPED_NONE;

void
dsd_app_stream_notice_post(int kind) {
    if (kind == DSD_STREAM_NOTICE_CAPTURE_STOPPED) {
        atomic_store(&g_capture_stopped_notice, CAPTURE_STOPPED_RATE_CHANGED);
        return;
    }
    atomic_store(&g_stream_notice, kind);
}

void
dsd_app_note_capture_stopped_at_restart(void) {
    atomic_store(&g_capture_stopped_notice, CAPTURE_STOPPED_RESTART);
}

void
dsd_app_stream_notice_clear(void) {
    atomic_store(&g_stream_notice, DSD_STREAM_NOTICE_NONE);
    atomic_store(&g_capture_stopped_notice, CAPTURE_STOPPED_NONE);
}

/* A restart that turned the I/Q capture off (issue #743 B16) did so for the command whose toast is showing ("Applied:
   RTL gain -> 20", a rollback's "Refused: ..."): the note goes on the end of that toast, as a rollback's does, so the
   command's answer and the capture's both stay on screen. Returns 1 when the toast showing says it (now, or already), or
   leaves no room for it and says that no radio input runs, which matters more (the log says the capture's); 0, changing
   nothing, when no toast is showing or the two do not fit: the caller shows the capture's own toast. */
static int
ui_toast_note_capture_stopped(dsd_state* state) {
    static const char k_note[] = "; I/Q capture stopped";
    const size_t len = strlen(state->ui_msg);
    if (len == 0U || state->ui_msg_expire <= dsd_realtime_time()) {
        return 0;
    }
    if (strstr(state->ui_msg, k_note) != NULL) {
        return 1;
    }
    if (len + sizeof k_note > sizeof state->ui_msg) {
        return strstr(state->ui_msg, k_ui_input_loss) != NULL;
    }
    char text[sizeof state->ui_msg];
    DSD_SNPRINTF(text, sizeof text, "%s%s", state->ui_msg, k_note);
    ui_set_toast(state, 5, "%s", text);
    return 1;
}

/* The stream's I/Q capture stopped recording at a retune that changed the device's sample rate (issue #806 X9): the
   file keeps what it recorded until then. The capture stays off for the rest of the session, so no later start writes
   over that file, and the options and the toast say so. The drain takes it before every command and the stream start
   before it opens (svc_rtl_start_locked()), so a retune a command made that sealed the capture never lets a later
   restart in the same drain reopen the file. A restart that turned the capture off itself (issue #743 B16) is said
   here too, once the command that restarted has set its own toast. */
void
dsd_app_take_capture_stopped(dsd_opts* opts, dsd_state* state) {
    if (!opts || atomic_load(&g_capture_stopped_notice) == CAPTURE_STOPPED_NONE) {
        return;
    }
    const int why = atomic_exchange(&g_capture_stopped_notice, CAPTURE_STOPPED_NONE);
    if (why == CAPTURE_STOPPED_NONE) {
        return;
    }
    opts->iq_capture_requested = 0;
    dsd_telemetry_publish_opts_snapshot(opts);
    if (state) {
        if (why != CAPTURE_STOPPED_RESTART || !ui_toast_note_capture_stopped(state)) {
            ui_set_toast(state, 5, "%s",
                         why == CAPTURE_STOPPED_RESTART
                             ? "I/Q capture stopped: the stream restarted; what was recorded is kept"
                             : "I/Q capture stopped: the device sample rate changed; what was recorded is kept");
        }
        dsd_telemetry_publish_snapshot(state);
    }
}

/* Show a posted stream notice as a toast. It is news, not a failure: nothing is latched, and the session goes on. A
   stopped capture's toast comes last, so it is the one left showing when both arrive at once. */
static void
ui_show_stream_notice(dsd_opts* opts, dsd_state* state) {
    if (!state) {
        return;
    }
    if (atomic_load(&g_stream_notice) != DSD_STREAM_NOTICE_NONE) {
        const int kind = atomic_exchange(&g_stream_notice, DSD_STREAM_NOTICE_NONE);
        if (kind == DSD_STREAM_NOTICE_USB_RECOVERED) {
            ui_set_toast(state, 5, "%s", "RTL-SDR stopped sending samples; reset and reopened");
            dsd_telemetry_publish_snapshot(state);
        }
    }
    dsd_app_take_capture_stopped(opts, state);
}

/* Ask the frontends to redraw once what the drain published has landed. A publication a watchdog tick put off asks at
   the retry that lands it instead, so the request is never spent on the snapshot from before it. */
static void
ui_request_redraw_if_published(void) {
    if (!dsd_app_telemetry_opts_snapshot_pending() && !dsd_app_telemetry_snapshot_pending()) {
        dsd_telemetry_request_redraw();
    }
}

/* A publication a watchdog tick put off (snapshot_internal.h) goes out at the next drain, which the decode loop runs
   every pass: a flag read while none is waiting. */
static void
ui_publish_deferred_snapshots(const dsd_opts* opts, const dsd_state* state) {
    const int opts_pending = dsd_app_telemetry_opts_snapshot_pending();
    const int state_pending = dsd_app_telemetry_snapshot_pending();
    if (opts_pending) {
        dsd_telemetry_publish_opts_snapshot(opts);
    }
    if (state_pending) {
        dsd_telemetry_publish_snapshot(state);
    }
    if (opts_pending || state_pending) {
        ui_request_redraw_if_published();
    }
}

/* A command that took the session off its I/Q replay leaves its input saveable again: the loaded config's [input] the
   replay saved goes (issue #743). */
static void
ui_forget_saved_input_off_replay(const dsd_opts* opts, dsd_state* state) {
    if (!dsd_opts_input_saves_loaded_input(opts)) {
        dsd_user_config_forget_retained_input(state);
    }
}

/* A command whose payload does not have its id's shape, dropped before any handler: each retained result is answered as
   invalid. A stream key's empty value is refused as its handler refuses one, toasted and published as an applied
   command is, so every frontend shows the refusal (issue #1037). Wipes @p cmd. */
static void
ui_cmd_drop_invalid(const dsd_opts* opts, dsd_state* state, struct dsd_app_command* cmd) {
    tg_export_publish_result(cmd, UI_CMD_APPLY_INVALID_PAYLOAD, NULL);
    dsd_app_publish_decryption_result(cmd, DSD_APP_KEY_INVALID);
    dsd_app_scan_list_publish_result(cmd, DSD_APP_SCAN_LIST_SET_INVALID, state);
    dsd_app_dmr_channel_publish_result(cmd, DSD_APP_DMR_CHANNEL_SET_INVALID, state);
    dsd_app_recording_command_resolved(recording_command_id(cmd), DSD_APP_RECORDING_COMMAND_FAILED);
    if (dsd_app_recording_command_tracked(recording_command_id(cmd))) {
        /* Its failure shows in the next view, as an applied command's outcome does. */
        dsd_telemetry_publish_opts_snapshot(opts);
    }
    if (ui_stream_key_refuse_dropped(state, cmd)) {
#ifdef DSD_NEO_TEST_HOOKS
        g_test_last_result = UI_CMD_APPLY_INVALID_PAYLOAD;
#endif
        dsd_telemetry_publish_opts_snapshot(opts);
        if (state) {
            dsd_telemetry_publish_snapshot(state);
        }
        ui_request_redraw_if_published();
    }
    DSD_SECURE_ZERO(cmd, sizeof *cmd);
}

/* Controls can change visits or hold state inside a long input wait: refresh the -Y gate and its publication before
   exposing the command. While MBE files play no scan runs, so there is no visit to time or show. */
static void
ui_tick_scan_after_command(const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state || opts->scanner_mode != 1 || opts->trunk_scan_enabled == 1 || command_during_playback(opts)) {
        return;
    }
    const double now_m = dsd_decode_now_mono_s();
    dsd_scan_voice_gate_tick(opts, state, 0, now_m);
    dsd_engine_scan_visit_tick(opts, state, now_m);
    dsd_engine_scan_y_timing_tick(opts, state, now_m, dsd_decode_now_realtime_s());
}

/* apply_cmd(), and what the status line adds when it left the session without its radio input (ui_say_input_loss()). */
static int
ui_apply_drained_cmd(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* cmd, ui_cmd_result_codes* codes,
                     uint32_t msg_seq_before) {
#ifdef USE_RADIO
    const int radio_ran = ui_radio_input_runs(opts, state);
    g_ui_input_loss_said = 0;
    const int result = apply_cmd(opts, state, cmd, codes);
    ui_say_input_loss(opts, state, radio_ran, msg_seq_before);
    return result;
#else
    (void)msg_seq_before;
    return apply_cmd(opts, state, cmd, codes);
#endif
}

/* A talkgroup change that stays unsaved, said with what the command said (@p msg_seq_before the status line's count
   before it): @p refused, which was said already, or a list that owed its file a write and was replaced by the
   command. */
static void
ui_say_unsaved_talkgroups(dsd_state* state, int refused, uint32_t msg_seq_before) {
    const int replaced = svc_take_group_list_unsaved();
    if (dsd_tg_policy_owed_path(state) == NULL) {
        atomic_store(&g_tg_save_owed, 0); /* the command dropped the list that owed, or nothing is owed */
    }
    if (!refused && !replaced) {
        return;
    }
    if (ui_msg_seq_now(state) != msg_seq_before) {
        ui_toast_append_whole(state, "; an earlier talkgroup change was not saved");
    } else if (replaced) {
        ui_set_toast(state, 5, "An earlier talkgroup change was not saved");
    }
}

/* A list that owes its file a write gets the last try before any command: one may replace the list, export it or clear
   it, by whatever way. 1 when it was refused for good. */
static int
ui_save_owed_talkgroups(dsd_state* state) {
    return atomic_load(&g_tg_save_owed) != 0 && tg_save_make_up(state);
}

/* dsd_app_command_watch(): the decoder thread's alone. */
static dsd_app_command_ran_fn g_command_ran;
static void* g_command_ran_user;

void
dsd_app_command_watch(dsd_app_command_ran_fn ran, void* user) {
    g_command_ran = ran;
    g_command_ran_user = user;
}

static void
ui_tell_watch(const dsd_opts* opts) {
    if (g_command_ran != NULL) {
        g_command_ran(opts, g_command_ran_user);
    }
}

int
dsd_app_drain_cmds(dsd_opts* opts, dsd_state* state) {
    int n_applied = 0;
    unsigned int put_backs_seen = svc_setting_put_back_count();
    ensure_mu_init();
    ui_publish_deferred_snapshots(opts, state);
    ui_show_stream_notice(opts, state);
    int refused = dsd_app_tg_save_due() && tg_save_make_up(state); /* the next command's message says it too */
    if (refused) {
        dsd_telemetry_publish_snapshot(state);
        ui_request_redraw_if_published();
    }
    svc_scan_entry_settle(state); /* an entry's late failure, or the hold its landing set (issue #644) */
    cfg_judge_saved_composition_once(opts, state); /* a start that already holds it (issue #1027) */
    for (;;) {
        /* Before each command, not only once per drain: the demod thread can take or refuse a receive request between
           two commands, and a switch between analog kinds or onto the monitor keeps the baseline of one still armed
           only while that one is unsettled (ui_arm_analog_entry()). */
        const uint32_t settle_seq_before = ui_msg_seq_now(state);
        ui_settle_receive_requests(opts, state);
        ui_settle_squelch(opts, state, 0);
        /* What the settle put back is no command's: counted before the command runs, so a load it adopts is not
           taken for undone by it (issue #1024). It may change the config a replay saves (issue #1027). */
        cfg_settle_put_backs(opts, state, &put_backs_seen, settle_seq_before);
        struct dsd_app_command cmd;
        int have = 0;
        dsd_mutex_lock(&g_mu);
        if (!q_is_empty_unlocked()) {
            cmd = g_q[g_head];
            DSD_SECURE_ZERO(&g_q[g_head], sizeof(g_q[g_head]));
            g_head = (g_head + 1) % DSD_APP_CMD_Q_CAP;
            have = 1;
        }
        // Reset overflow warning gate when queue has space again
        if (((g_tail + 1) % DSD_APP_CMD_Q_CAP) != g_head) {
            atomic_store(&g_overflow_warn_gate, 0);
        }
        dsd_mutex_unlock(&g_mu);
        if (!have) {
            break;
        }
        /* A command before this one may have sealed the capture (a retune changing the device rate): its stop takes
           effect before this command can start the stream again. */
        dsd_app_take_capture_stopped(opts, state);
        if (!ui_cmd_payload_is_valid(&cmd)) {
            dsd_managed_unreserve(cmd.files);
            ui_cmd_drop_invalid(opts, state, &cmd);
            dsd_managed_tidy();
            n_applied++;
            continue;
        }
        ui_cmd_result_codes codes = {DSD_APP_SCAN_LIST_SET_INVALID, DSD_APP_DMR_CHANNEL_SET_INVALID, 0};
        refused |= ui_save_owed_talkgroups(state);
        const uint32_t msg_seq_before = cfg_begin_config_command(state);
        /* The receiver hears the gate the command leaves once it has run, whole (issue #899). */
        dsd_engine_receiver_gate_hold(1);
        ui_tell_watch(NULL);
        const int result = ui_apply_drained_cmd(opts, state, &cmd, &codes, msg_seq_before);
        ui_tell_watch(opts);
        ui_say_unsaved_talkgroups(state, refused, msg_seq_before);
        refused = 0;
        dsd_engine_receiver_gate_hold(0);
        cfg_finish_config_command(state, &cmd, msg_seq_before);
        (void)cfg_note_put_backs_since(state, &put_backs_seen);
        ui_sync_analog_default_squelch(opts, state);
        ui_forget_saved_input_off_replay(opts, state);
        (void)cfg_judge_saved_composition(opts, state, 1, msg_seq_before); /* published with the command */
#ifdef DSD_NEO_TEST_HOOKS
        g_test_last_result = result;
#endif
        tg_export_publish_result(&cmd, result, codes.refused ? NULL : state);
        dsd_app_publish_decryption_result(&cmd, codes.refused ? DSD_APP_KEY_UNAVAILABLE : result);
        dsd_app_scan_list_publish_result(&cmd, codes.scan_list, state);
        dsd_app_dmr_channel_publish_result(&cmd, codes.dmr_channel, state);
        dsd_managed_unreserve(cmd.files);
        DSD_SECURE_ZERO(&cmd, sizeof cmd);
        dsd_managed_tidy();
        // After applying a command, publish updated snapshots so the UI can
        // render consistent opts/state without racing live structures.
        ui_tick_scan_after_command(opts, state);
        dsd_telemetry_publish_opts_snapshot(opts);
        if (state) {
            dsd_telemetry_publish_snapshot(state);
        }
        ui_request_redraw_if_published();
        n_applied++;
    }
    /* A list toggle dropped before a drain reaches it is answered with the lists as they stand now (issue #697). */
    if (n_applied > 0 && state) {
        dsd_app_scan_list_note_lists_seq(state->trunk_scan_lists_seq);
    }
    return n_applied;
}

#ifdef DSD_NEO_TEST_HOOKS
int
dsd_app_command_test_policy_guard_waits(void) {
    return (int)dsd_atomic_u64_load_relaxed(&g_test_policy_guard_waits);
}

int
dsd_app_command_test_last_failed(void) {
    return g_test_last_result == UI_CMD_APPLY_FAILED;
}

int
dsd_app_command_test_last_completed(void) {
    return g_test_last_result == UI_CMD_APPLY_COMPLETED;
}

int
dsd_app_command_test_last_invalid_payload(void) {
    return g_test_last_result == UI_CMD_APPLY_INVALID_PAYLOAD;
}

int
dsd_app_command_test_last_restart_required(void) {
    return g_test_last_result == UI_CMD_APPLY_RESTART_REQUIRED;
}

static int
command_bytes_zero(const void* storage, size_t size) {
    const unsigned char* bytes = storage;
    for (size_t i = 0; i < size; ++i) {
        if (bytes[i]) {
            return 0;
        }
    }
    return 1;
}

int
dsd_app_command_test_storage_cleared(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    int clear = 1;
    for (size_t i = g_tail; i != g_head; i = (i + 1) % DSD_APP_CMD_Q_CAP) {
        clear &= command_bytes_zero(&g_q[i], sizeof g_q[i]);
    }
    if (g_head == g_tail) {
        clear = command_bytes_zero(g_q, sizeof g_q);
    }
    dsd_mutex_unlock(&g_mu);
    return clear;
}

int
dsd_app_command_test_tail_padding_cleared(void) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    const struct dsd_app_command* c = &g_q[(g_tail + DSD_APP_CMD_Q_CAP - 1) % DSD_APP_CMD_Q_CAP];
    int clear = command_bytes_zero(c->data + c->n, sizeof c->data - c->n);
    dsd_mutex_unlock(&g_mu);
    return clear;
}

int
dsd_app_command_test_queue_marked_cut(int cmd_id, const void* payload, size_t payload_sz) {
    ensure_mu_init();
    dsd_mutex_lock(&g_mu);
    if (!g_session_open || q_is_full_unlocked() || payload_sz > sizeof g_q[g_tail].data) {
        dsd_mutex_unlock(&g_mu);
        return 0;
    }
    ui_cmd_store_payload(&g_q[g_tail], cmd_id, payload, payload_sz);
    g_q[g_tail].payload_truncated = 1U;
    g_tail = (g_tail + 1) % DSD_APP_CMD_Q_CAP;
    dsd_mutex_unlock(&g_mu);
    return 1;
}
#endif
