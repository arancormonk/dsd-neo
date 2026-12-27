// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Regression coverage for trunk retune edge cases:
 * - protocol-agnostic return-to-CC must retune when only trunk_enable is set
 * - non-P25 trunking must not apply P25-only CC symbol/modulation overrides
 * - RTL P25 voice/CC retunes must queue demod profile changes until the
 *   controller reaches the hardware retune boundary
 * - a -Y row that runs the analog family queues the configured analog
 *   profile for its retune, never a symbol profile
 * - a rigctl scan tune asks the peer for the row's demodulator and passband
 */

#include <assert.h>
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/receive.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/rigctl_client.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/protocol/dmr/dmr.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/platform/sockets.h"
#include "dsd-neo/platform/threading.h"
#include "dsd-neo/platform/timing.h"
#include "dsd-neo/runtime/trunk_tuning_hooks.h"
#include "manual_tune_pending.h"
#include "scan_analog_internal.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

/*
 * Local stubs for trunk_tuning.c dependencies.
 * Keep behavior minimal and deterministic for regression coverage.
 */
static int g_setfreq_calls = 0;
static long int g_last_setfreq_hz = 0;
static bool g_setfreq_result = true;
static bool g_setmod_result = true;
static int g_setmod_calls = 0;
static int g_setmod_kind = -1;
static int g_setmod_bw = 0;

/* Which rigctl modulation call a tune or restore made: a session request, a scan row's own, or the scan's restore. */
enum { SETMOD_SESSION = 0, SETMOD_ROW = 1, SETMOD_RESTORE = 2 };

static int g_setmod_call = -1;
/* The demodulator the fake peer last accepted (CachedModulationKind()). */
static int g_peer_kind = DSD_ANALOG_DEMOD_FM;
/* RevertModulation(): how often a failed tune asked, what it asked to put back, and whether the peer accepts. */
static int g_revert_calls = 0;
static int g_revert_kind = -2;
static bool g_revert_result = true;
static const dsd_scan_option_values* g_tuning_row_options = NULL;
static int g_frame_sync_reset_calls = 0;
static int g_sps_hunt_restart_calls = 0;
static int g_p25p2_frame_reset_calls = 0;
static int g_rtl_tune_result = RTL_STREAM_TUNE_OK;
static uint32_t g_rtl_last_applied_freq = 0U;
static int g_rtl_cqpsk_enable = 0;
static int g_rtl_symbol_rate_hz = 4800;
static int g_rtl_symbol_levels = 4;
static int g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
static int g_rtl_ted_sps = 5;
/* The output rate the stub stream reports, and the one a landed retune moves it to (0: it keeps the rate), as
 * digital_resample does between a C4FM control channel and a CQPSK voice channel. */
static uint32_t g_rtl_output_rate_hz = 48000U;
static uint32_t g_rtl_landing_output_rate_hz = 0U;
static int g_drain_audio_calls = 0;
static int g_rtl_tune_calls = 0;
static int g_forget_codes_calls = 0;
static int g_analog_call_end_calls = 0;

/* The conventional NFM call's end, which a tuned release runs first (issue #637). */
void
dsd_engine_analog_call_end(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_analog_call_end_calls++;
}

/* The engine's carrier-code reset and the receive policy's filter switch, as trunk_tuning.c calls them (issue #637). */
void
dsd_engine_forget_carrier_codes(dsd_state* state) {
    (void)state;
    g_forget_codes_calls++;
}

static int g_forget_code_values_calls = 0;

void
dsd_engine_forget_carrier_code_values(dsd_state* state) {
    (void)state;
    g_forget_code_values_calls++;
}

int
dsd_receive_filters_enabled(const dsd_opts* opts) {
    return opts && opts->receive.filters[DSD_RECEIVE_NAC].enabled;
}

#ifdef USE_RADIO
static int g_rtl_tagged_tune_calls = 0;
static uint64_t g_rtl_last_request_id = 0U;
#endif
static int g_rtl_pending_active = 0;
#ifdef USE_RADIO
static int g_rtl_external_landings = 0;       /* rtl_stream_apply_pending_retune_profile_for_target() calls */
static int g_rtl_external_landing_moved = -1; /* the last one's peer_moved */
#endif
static int g_rtl_pending_cqpsk = -1;
static int g_rtl_pending_symbol_rate_hz = 0;
static int g_rtl_pending_symbol_levels = 0;
static int g_rtl_pending_channel_profile = -1;
static int g_rtl_pending_ted_sps = 0;
#ifdef USE_RADIO
static int g_rtl_pending_tuner_gain_is_set = 0;
static int g_rtl_pending_tuner_gain_tenth_db = 0;
static int g_rtl_pending_tuner_gain_is_auto = 0;
static int g_rtl_pending_tuner_autogain_is_set = 0;
static int g_rtl_pending_tuner_autogain_on = 0;
#endif
static uint32_t g_rtl_pending_target_freq_hz = 0;
static int g_rtl_analog_prepare_calls = 0;
#ifdef USE_RADIO
static int g_rtl_analog_prepare_rc = 0;
static rtl_stream_retune_analog_profile g_rtl_analog_prepared;
static uint32_t g_rtl_analog_prepared_target_hz = 0U;
#endif
/* What the stub stream answers for whether outstanding work lands a family (issue #583), and the cqpsk_explicit
 * argument of the last digital-family output-rate query (-1: none). */
static int g_rtl_family_landing_after_pending = 0;
#ifdef USE_RADIO
static int g_rtl_rate_for_family_explicit = -1;
#endif
/* How often that answer was read, and 1 to have the analog work it reports fail right after the next read, so any later
 * read answers 0 (issue #583). */
#ifdef USE_RADIO
static int g_rtl_after_pending_reads = 0;
#endif
static int g_rtl_after_pending_fails_after_read = 0;
#ifdef USE_RADIO
/* The output rate the stub predicts for the digital family's landing. */
static int g_rtl_digital_family_rate_hz = 48000;
#endif
/* The complex rate the stub's front end runs at (rtl_stream_get_complex_rate_hz(), issue #806). */
static int g_rtl_complex_rate_hz = 48000;
/* Whether the scan row the retune is for was timed for the digital family's landing, until a preparation spends it
 * (dsd_scan_mode_take_timed_digital_family(), issue #583). No row by default. */
static int g_scan_row_timed_digital_family = 0;
static size_t g_trunk_scan_target_count = 0;
/* The class part of the parked trunk-scan target's landing (dsd_engine_trunk_scan_active_class_landing(), issue #890),
 * as the coordinator would give it: a symbol rate of 0 is none. */
static dsd_trunk_scan_landing g_trunk_scan_active_landing;
static int g_trunk_scan_saved_autogain_is_set = 0;
static int g_trunk_scan_saved_autogain_on = 0;
static int g_trunk_scan_active_p25_cqpsk_is_set = 0;
static int g_trunk_scan_active_p25_cqpsk_enable = 0;
static int g_trunk_scan_active_p25_target = 0;
static int g_trunk_scan_active_p25_class = 0;
static int g_runtime_config_is_set = 0;

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_call_state_end_ex(dsd_state* state, uint8_t slot, double observed_m, dsd_call_end_reason reason) {
    (void)state;
    (void)slot;
    (void)observed_m;
    (void)reason;
    return 0;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_call_state_end(dsd_state* state, uint8_t slot, double observed_m) {
    return dsd_call_state_end_ex(state, slot, observed_m, DSD_CALL_END_EXPLICIT);
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_sync_slot(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

/* The close of the recordings no call owns at a departure (issue #809 B4); CORE_WAV_JOURNAL pins what it does. */
static int g_orphan_flush_calls = 0;

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_event_flush_orphan_recordings(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_orphan_flush_calls++;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_recent_activity_clear_all(dsd_state* state) {
    (void)state;
    return 0;
}

static int g_tune_generation_advance_calls = 0;
static uint64_t g_tune_request_next = 0U;
static uint64_t g_tune_request_pending = 0U;
/* The request last completed, and how. */
static uint64_t g_tune_request_done = 0U;
static dsd_trunk_tune_result g_tune_request_done_result = DSD_TRUNK_TUNE_RESULT_FAILED;
static dsdneoRuntimeConfig g_runtime_config;

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_reset_blocks(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dmr_forget_call_privacy(dsd_state* state) {
    dmr_forget_call_decryption(state);
    state->dmr_fid = state->dmr_fidR = 0U;
}

void
dmr_forget_call_decryption(dsd_state* state) {
    state->dmr_so = state->dmr_soR = 0U;
    for (int idx = 0; idx < 2; idx++) {
        state->dmr_le_vendor[idx] = 0U;
        state->dmr_pi_precall_rx[idx] = 0U;
        state->dmr_pi_precall_algid[idx] = 0U;
        state->dmr_pi_precall_kid[idx] = 0U;
        state->dmr_pi_precall_m[idx] = 0.0;
        state->dmr_crypto_inherited[idx] = 0U;
    }
}

void
dmr_enc_class_hold(dsd_state* state) {
    state->dmr_enc_class_held[0] = state->dmr_enc_class_held[1] = 1U;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_frame_sync_reset_mod_state(void) {
    g_frame_sync_reset_calls++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_frame_sync_note_chain_change(dsd_frame_sync_chain before, dsd_frame_sync_chain after) {
    (void)before;
    (void)after;
}

/* dsd_frame_sync_p25p1_mod_compare_end_for_tune() is the real one (src/dsp/frame_sync_p25p1_compare.c); the CQPSK
 * dwell it arms lives in frame sync. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
frame_sync_qpsk_dwell_set(int armed) {
    (void)armed;
}

/* The frame sync's chain step (dsd_frame_sync.c), which a reconciled notice runs to put the decoder back on the chain
 * the tune set: the decoder's modulation, as the real one sets it with the front end. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
frame_sync_p25p1_set_chain(const dsd_opts* opts, dsd_state* state, int chain) {
    (void)opts;
    state->rf_mod = chain;
}

/* Mirrors the real helper in src/dsp/dsd_frame_sync.c so the assertions below read the
 * behavior rather than the stub. */
void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_frame_sync_sps_hunt_restart_dwell(dsd_state* state) {
    g_sps_hunt_restart_calls++;
    if (!state) {
        return;
    }
    state->sps_hunt_counter = 0;
    state->sps_hunt_symbolcnt_mark = state->symbolcnt;
    state->sps_hunt_counter_at_entry = 0;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_p2_frame_reset(void) {
    g_p25p2_frame_reset_calls++;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_in_tick(void) {
    return 0;
}

/* The P25 SM tick guard as the received identity's drop sees it: whether the tuning thread holds it. */
static int g_tick_guard_held = 0;
static unsigned int g_tick_guard_enters = 0U;

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_tick_guard_held_by_caller(void) {
    return g_tick_guard_held;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_tick_guard_enter(void) {
    assert(!g_tick_guard_held); /* not re-entrant */
    g_tick_guard_held = 1;
    g_tick_guard_enters++;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_tick_guard_leave(void) {
    assert(g_tick_guard_held);
    g_tick_guard_held = 0;
}

/* Whether the P25 machine hunts a control channel (a startup or recovery probe): read under the tick guard. */
static int g_p25_hunt_in_flight = 0;

p25_sm_ctx_t*
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_get_ctx(void) {
    return NULL;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
p25_sm_hunt_probe_in_flight(const p25_sm_ctx_t* ctx) {
    (void)ctx;
    assert(g_tick_guard_held);
    return g_p25_hunt_in_flight;
}

/* From runtime/trunk_tuning_hooks.c: a tune its caller judges (dsd_trunk_tuning_caller_judges_begin()), as the real
   one counts it on this thread. */
static int g_caller_judges_depth = 0;

void
dsd_trunk_tuning_caller_judges_begin(void) {
    g_caller_judges_depth++;
}

void
dsd_trunk_tuning_caller_judges_end(void) {
    if (g_caller_judges_depth > 0) {
        g_caller_judges_depth--;
    }
}

int
dsd_trunk_tuning_caller_judges(void) {
    return g_caller_judges_depth > 0;
}

/* From runtime/trunk_tuning_hooks.c: a tune to a new channel (dsd_trunk_tuning_new_channel_begin(), issue #899), as the
   real one counts it on this thread. */
static int g_new_channel_depth = 0;

void
dsd_trunk_tuning_new_channel_begin(void) {
    g_new_channel_depth++;
}

void
dsd_trunk_tuning_new_channel_end(void) {
    if (g_new_channel_depth > 0) {
        g_new_channel_depth--;
    }
}

int
dsd_trunk_tuning_new_channel(void) {
    return g_new_channel_depth > 0;
}

/* From runtime/trunk_tuning_hooks.c: the P25 control-channel phase a tune is for (dsd_trunk_tuning_p25_cc_phase_push()),
   as the real one holds it on this thread. */
static int g_p25_cc_phase = DSD_P25_CC_PHASE_NONE;

int
dsd_trunk_tuning_p25_cc_phase_push(int phase) {
    const int previous = g_p25_cc_phase;
    g_p25_cc_phase = (phase == DSD_P25_CC_PHASE_FDMA || phase == DSD_P25_CC_PHASE_TDMA) ? phase : DSD_P25_CC_PHASE_NONE;
    return previous;
}

void
dsd_trunk_tuning_p25_cc_phase_pop(int previous) {
    g_p25_cc_phase = previous;
}

int
dsd_trunk_tuning_p25_cc_phase(void) {
    return g_p25_cc_phase;
}

/* The real rule (RUNTIME_TRUNK_TUNING_HOOKS pins it), over this file's phase. */
int
dsd_trunk_tuning_p25_cc_lands_tdma(const dsd_opts* opts, const dsd_state* state) {
    if (g_p25_cc_phase != DSD_P25_CC_PHASE_NONE) {
        return g_p25_cc_phase == DSD_P25_CC_PHASE_TDMA;
    }
    if (state->p25_cc_is_tdma == 0 || state->p25_cc_is_tdma == 1) {
        return state->p25_cc_is_tdma;
    }
    return opts->frame_p25p2 == 1 && opts->frame_p25p1 != 1;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_trunk_tuning_generation_advance(void) {
    g_tune_generation_advance_calls++;
}

uint64_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_trunk_tuning_request_begin(void) {
    g_tune_request_pending = ++g_tune_request_next;
    return g_tune_request_pending;
}

uint64_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_trunk_tuning_pending_request(void) {
    return g_tune_request_pending;
}

dsd_trunk_tune_result
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_trunk_tuning_request_status(uint64_t request_id, double* out_completed_m) {
    if (out_completed_m) {
        *out_completed_m = 0.0;
    }
    if (request_id != 0U && request_id == g_tune_request_done) {
        return g_tune_request_done_result;
    }
    return request_id != 0U && request_id == g_tune_request_pending ? DSD_TRUNK_TUNE_RESULT_PENDING
                                                                    : DSD_TRUNK_TUNE_RESULT_FAILED;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_trunk_tuning_request_complete(uint64_t request_id, dsd_trunk_tune_result result) {
    if (request_id == 0U || request_id != g_tune_request_pending || result == DSD_TRUNK_TUNE_RESULT_PENDING) {
        return;
    }
    g_tune_request_pending = 0U;
    g_tune_request_done = request_id;
    g_tune_request_done_result = result;
    if (result == DSD_TRUNK_TUNE_RESULT_OK) {
        dsd_trunk_tuning_generation_advance();
    }
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_trunk_tuning_request_mark_ready(uint64_t request_id) {
    (void)request_id;
}

void
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_drain_audio_output(dsd_opts* opts) {
    (void)opts;
    g_drain_audio_calls++;
}

size_t
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_engine_trunk_scan_target_count(const dsd_state* state) {
    (void)state;
    return g_trunk_scan_target_count;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_engine_trunk_scan_saved_tuner_autogain(const dsd_state* state, int* out_on) {
    (void)state;
    if (out_on) {
        *out_on = g_trunk_scan_saved_autogain_on;
    }
    return g_trunk_scan_saved_autogain_is_set;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_engine_trunk_scan_active_class_landing(const dsd_state* state, dsd_trunk_scan_landing* out) {
    (void)state;
    if (out) {
        *out = g_trunk_scan_active_landing;
    }
    return g_trunk_scan_active_landing.symbol_rate_hz > 0 ? 1 : 0;
}

#ifdef USE_RADIO
/* Only the radio cases park a target. */
/* Park a target of class @p mode, whose landing runs @p symbol_rate_hz over @p levels on the CQPSK chain (@p cqpsk) or
 * the FSK discriminator, with @p channel_profile: the class facts the coordinator resolves
 * (dsd_trunk_scan_type_landing()). A rate of 0 parks nothing. */
static void
park_landing(dsd_scan_mode mode, int symbol_rate_hz, int levels, int cqpsk, int channel_profile) {
    DSD_MEMSET(&g_trunk_scan_active_landing, 0, sizeof(g_trunk_scan_active_landing));
    if (symbol_rate_hz <= 0) {
        return;
    }
    g_trunk_scan_active_landing.mode = mode;
    g_trunk_scan_active_landing.symbol_rate_hz = symbol_rate_hz;
    g_trunk_scan_active_landing.levels = levels;
    g_trunk_scan_active_landing.cqpsk = cqpsk;
    g_trunk_scan_active_landing.rf_mod = cqpsk ? 1 : 2;
    g_trunk_scan_active_landing.channel_profile = channel_profile;
}

/* A parked four-level GFSK target at @p symbol_rate_hz: DMR or NXDN96 at 4800 sym/s in 12.5 kHz, NXDN48 at 2400 in
 * 6.25 kHz; 0 parks nothing. */
static void
park_gfsk(int symbol_rate_hz) {
    park_landing(symbol_rate_hz == 2400 ? DSD_SCAN_MODE_NXDN48 : DSD_SCAN_MODE_DMR, symbol_rate_hz, 4, 0,
                 symbol_rate_hz == 2400 ? RTL_STREAM_CHANNEL_PROFILE_6K25 : RTL_STREAM_CHANNEL_PROFILE_12K5);
}
#endif

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_engine_trunk_scan_active_p25_cqpsk_request(const dsd_state* state, int* out_enable) {
    (void)state;
    if (!out_enable || !g_trunk_scan_active_p25_cqpsk_is_set) {
        return 0;
    }
    *out_enable = g_trunk_scan_active_p25_cqpsk_enable ? 1 : 0;
    return 1;
}

int
// NOLINTNEXTLINE(misc-use-internal-linkage)
dsd_engine_trunk_scan_active_is_p25_class(const dsd_state* state) {
    (void)state;
    return g_trunk_scan_active_p25_class || g_trunk_scan_active_p25_target;
}

/* The frequency the stand-in peer last confirmed: every stand-in failure is a complete refusal, which leaves it. */
static uint32_t g_setfreq_confirmed_hz;

/* Frequency requests the stand-in peer took, as the client counts them (RigctlFrequencyMoves()). */
static uint64_t g_rigctl_moves;

bool
SetFreq(dsd_socket_t sockfd, long int freq) {
    (void)sockfd;
    g_setfreq_calls++;
    g_last_setfreq_hz = freq;
    if (g_setfreq_result) {
        if (g_setfreq_confirmed_hz != (uint32_t)freq) {
            g_rigctl_moves++;
        }
        g_setfreq_confirmed_hz = (uint32_t)freq;
    }
    return g_setfreq_result;
}

uint32_t
RigctlConfirmedFreq(dsd_socket_t sockfd) {
    (void)sockfd;
    return g_setfreq_confirmed_hz;
}

uint64_t
RigctlFrequencyMoves(void) {
    return g_rigctl_moves;
}

/* Records the demodulator and passband each tune asks the rigctl peer for, and through which call (issue #526). */
static bool
record_setmod(int call, int kind, int bandwidth) {
    g_setmod_calls++;
    g_setmod_call = call;
    g_setmod_kind = kind;
    g_setmod_bw = bandwidth;
    if (g_setmod_result) {
        g_peer_kind = kind;
    }
    return g_setmod_result;
}

bool
SetModulationKind(dsd_socket_t sockfd, int kind, int bandwidth) {
    (void)sockfd;
    return record_setmod(SETMOD_SESSION, kind, bandwidth);
}

bool
SetScanRowModulation(dsd_socket_t sockfd, int kind, int bandwidth) {
    (void)sockfd;
    return record_setmod(SETMOD_ROW, kind, bandwidth);
}

/* Whether the last restore asked for a passband this client sets on the session (issue #621). */
static int g_restore_session_passband = -1;

bool
RestoreScanModulation(dsd_socket_t sockfd, int kind, int bandwidth, bool session_passband) {
    (void)sockfd;
    g_restore_session_passband = session_passband ? 1 : 0;
    return record_setmod(SETMOD_RESTORE, kind, bandwidth);
}

int
CachedModulationKind(dsd_socket_t sockfd) {
    (void)sockfd;
    return g_peer_kind;
}

dsd_rigctl_modulation
CachedModulation(dsd_socket_t sockfd) {
    (void)sockfd;
    const dsd_rigctl_modulation now = {g_peer_kind, 0};
    return now;
}

bool
RevertModulation(dsd_socket_t sockfd, dsd_rigctl_modulation before) {
    (void)sockfd;
    g_revert_calls++;
    g_revert_kind = before.kind;
    if (g_revert_result) {
        g_peer_kind = before.kind;
    }
    return g_revert_result;
}

/* The row options a rigctl tune reads a row's own passband from (issue #526): none unless a test installs some. */
const dsd_scan_option_values*
dsd_engine_scan_tuning_row_options(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_tuning_row_options;
}

/* The options of the row whose scope is in force, which a live edit's rigctl request reads (issue #518): none unless a
   test installs some. */
static const dsd_scan_option_values* g_scope_row_options = NULL;

const dsd_scan_option_values*
dsd_scan_mode_row_options(const dsd_state* state) {
    (void)state;
    return g_scope_row_options;
}

/* Issue #621: whether a request is the session's, as the scan scope says (dsd_scan_mode_rigctl_request_is_session()),
   the state it was asked about (a sentinel until it is asked), and the marks the session's requests leave. */
static int g_session_request = 0;
static int g_session_request_asked = 0;
static const dsd_state* g_session_request_state = NULL;
static int g_mark_calls = 0;
static int g_mark_kind = -1;

int
dsd_scan_mode_rigctl_request_is_session(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    g_session_request_asked++;
    g_session_request_state = state;
    return g_session_request;
}

void
RigctlMarkSessionPassband(dsd_socket_t sockfd, int kind) {
    (void)sockfd;
    g_mark_calls++;
    g_mark_kind = kind;
}

/* Issue #621: whether the configured -Y list is typed (dsd_channel_modes_present()), which the rigctl legs weigh
   (dsd_channel_modes_rigctl_request_is_session(), built in) to tell a typed list's requests, a scan's before its first
   row's scope is entered, from an untyped list's, the session's. */
static int g_channel_modes_present = 0;

int
dsd_channel_modes_present(const dsd_state* state) {
    (void)state;
    return g_channel_modes_present;
}

int
dsd_analog_width_default_hz(int kind) {
    return kind == DSD_ANALOG_DEMOD_AM ? DSD_ANALOG_AM_WIDTH_DEFAULT_HZ : DSD_ANALOG_NFM_WIDTH_DEFAULT_HZ;
}

const char*
dsd_analog_demod_label(int kind) {
    return kind == DSD_ANALOG_DEMOD_AM ? "AM" : "NFM";
}

uint32_t
rtl_stream_output_rate(const RtlSdrContext* ctx) {
    (void)ctx;
    return g_rtl_output_rate_hz;
}

static void
apply_pending_retune_profile(uint32_t target_freq_hz) {
    if (!g_rtl_pending_active) {
        return;
    }
    if (g_rtl_pending_target_freq_hz != 0) {
        if (target_freq_hz == 0 || g_rtl_pending_target_freq_hz != target_freq_hz) {
            return;
        }
    }
    if (g_rtl_pending_cqpsk >= 0) {
        g_rtl_cqpsk_enable = g_rtl_pending_cqpsk ? 1 : 0;
    }
    if (g_rtl_pending_symbol_rate_hz > 0 && (g_rtl_pending_symbol_levels == 2 || g_rtl_pending_symbol_levels == 4)) {
        g_rtl_symbol_rate_hz = g_rtl_pending_symbol_rate_hz;
        g_rtl_symbol_levels = g_rtl_pending_symbol_levels;
        g_rtl_channel_profile = g_rtl_pending_channel_profile;
    }
    if (g_rtl_pending_ted_sps > 0) {
        g_rtl_ted_sps = g_rtl_pending_ted_sps;
    }
    if (g_rtl_landing_output_rate_hz != 0U) {
        g_rtl_output_rate_hz = g_rtl_landing_output_rate_hz;
    }
    g_rtl_pending_active = 0;
    g_rtl_pending_target_freq_hz = 0;
}

int
rtl_stream_tune(RtlSdrContext* ctx, uint32_t center_freq_hz) {
    (void)ctx;
    g_rtl_tune_calls++;
    if (g_rtl_tune_result == RTL_STREAM_TUNE_OK) {
        apply_pending_retune_profile(center_freq_hz);
    }
    return g_rtl_tune_result;
}

#ifdef USE_RADIO
/* Owner tunes supersede a manual tune still pending (issue #671). */
static int g_manual_tune_supersedes;
static int g_manual_tune_owner_takeovers;

void
dsd_engine_manual_tune_supersede(dsd_state* state) {
    (void)state;
    g_manual_tune_supersedes++;
}

/* An owner tune marks itself as its owner's continuation before it supersedes (issue #803). */
void
dsd_engine_manual_tune_owner_takes_over(void) {
    g_manual_tune_owner_takeovers++;
}
#endif

/* No manual tune is ever noted here (dsd_engine_tuner_free_for_protocol()). */
int
dsd_engine_manual_tune_noted(void) {
    return 0;
}

/* No walk is ever noted here either (dsd_engine_trunk_tune_to_freq_request() and its siblings). */
int
dsd_engine_manual_tune_operator_walk_noted(void) {
    return 0;
}

#ifdef USE_RADIO
int
rtl_stream_tune_tagged(RtlSdrContext* ctx, uint32_t center_freq_hz, uint64_t request_id) {
    g_rtl_tagged_tune_calls++;
    g_rtl_last_request_id = request_id;
    return rtl_stream_tune(ctx, center_freq_hz);
}
#endif

int
rtl_stream_get_last_applied_freq(uint32_t* out_freq_hz) {
    if (g_rtl_last_applied_freq == 0U) {
        return -1;
    }
    *out_freq_hz = g_rtl_last_applied_freq;
    return 0;
}

void
rtl_stream_toggle_cqpsk(int onoff) {
    g_rtl_cqpsk_enable = onoff ? 1 : 0;
    if (g_rtl_cqpsk_enable) {
        g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    }
}

int
rtl_stream_get_cqpsk_status(int* cqpsk_enable, int* cqpsk_timing_active) {
    if (cqpsk_enable) {
        *cqpsk_enable = g_rtl_cqpsk_enable;
    }
    if (cqpsk_timing_active) {
        *cqpsk_timing_active = g_rtl_cqpsk_enable ? 1 : 0;
    }
    return 0;
}

/* Issue #890: the stream's receive requests (dsd_engine_scan_tetra_chain_settled_other()): none queued, so what the
   stream publishes is settled. */
uint32_t
rtl_stream_receive_request_seq(void) {
    return 0U;
}

int
rtl_stream_receive_request_outcome(uint32_t seq) {
    (void)seq;
    return RTL_STREAM_RX_REQUEST_SETTLED;
}

/* Issue #890: the CQPSK choice of the row last timed (scan_mode.c), none in this fixture: the decoder's rf_mod
   decides. */
int
dsd_scan_mode_timed_cqpsk(const dsd_state* state, int* out_cqpsk) {
    (void)state;
    (void)out_cqpsk;
    return 0;
}

int
rtl_stream_get_symbol_profile_full(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = g_rtl_symbol_rate_hz;
    }
    if (out_levels) {
        *out_levels = g_rtl_symbol_levels;
    }
    if (out_channel_profile) {
        *out_channel_profile = g_rtl_channel_profile;
    }
    return 0;
}

int
rtl_stream_set_symbol_profile(int symbol_rate_hz, int levels, int channel_profile) {
    g_rtl_symbol_rate_hz = symbol_rate_hz;
    g_rtl_symbol_levels = levels;
    g_rtl_channel_profile = channel_profile;
    return 0;
}

#ifdef USE_RADIO
void
rtl_stream_prepare_retune_profile_for_target_with_gain(uint32_t target_freq_hz, int cqpsk_enable, int symbol_rate_hz,
                                                       int levels, int channel_profile, int ted_sps,
                                                       const rtl_stream_retune_gain_profile* gain_profile) {
    g_rtl_pending_cqpsk = cqpsk_enable;
    g_rtl_pending_symbol_rate_hz = symbol_rate_hz;
    g_rtl_pending_symbol_levels = levels;
    g_rtl_pending_channel_profile = channel_profile;
    g_rtl_pending_ted_sps = ted_sps;
    g_rtl_pending_tuner_gain_is_set = gain_profile ? gain_profile->tuner_gain_is_set : 0;
    g_rtl_pending_tuner_gain_tenth_db = gain_profile ? gain_profile->tuner_gain_tenth_db : 0;
    g_rtl_pending_tuner_gain_is_auto = gain_profile ? gain_profile->tuner_gain_is_auto : 0;
    g_rtl_pending_tuner_autogain_is_set = gain_profile ? gain_profile->tuner_autogain_is_set : 0;
    g_rtl_pending_tuner_autogain_on = gain_profile ? gain_profile->tuner_autogain_on : 0;
    g_rtl_pending_target_freq_hz = target_freq_hz;
    g_rtl_pending_active = 1;
}

/* Records the analog profile attached to a target's retune; the receive family is the stream's, which this regression
   does not model, so nothing else changes. */
int
rtl_stream_prepare_retune_analog_profile_for_target(uint32_t target_freq_hz,
                                                    const rtl_stream_retune_analog_profile* analog) {
    g_rtl_analog_prepare_calls++;
    if (!analog || g_rtl_analog_prepare_rc != 0) {
        return -1;
    }
    g_rtl_analog_prepared = *analog;
    g_rtl_analog_prepared_target_hz = target_freq_hz;
    return 0;
}

void
rtl_stream_apply_pending_retune_profile_for_target(uint32_t target_freq_hz, int peer_moved) {
    g_rtl_external_landings++;
    g_rtl_external_landing_moved = peer_moved;
    apply_pending_retune_profile(target_freq_hz);
}

/* The scan retunes marked a new channel (issue #899), the target the last was marked for, and whether a profile was
   queued there already, as it must be: a store after it would replace the whole profile, mark and all. An unmark after
   the tune returned (a profile it never took) is counted apart. */
static uint32_t g_rtl_retune_channel_hz;
static int g_rtl_retune_channels;
static int g_rtl_retune_channel_over_profile;
static int g_rtl_retune_channel_unnamed;

void
rtl_stream_prepare_retune_new_channel_for_target(uint32_t target_freq_hz, int new_channel) {
    if (!new_channel) {
        g_rtl_retune_channel_unnamed++;
        return;
    }
    g_rtl_retune_channel_hz = target_freq_hz;
    g_rtl_retune_channels++;
    g_rtl_retune_channel_over_profile = g_rtl_pending_active && g_rtl_pending_target_freq_hz == target_freq_hz;
}

/* Issue #899: the retunes the engine marked a digital decode's, and whether the last one marked the profile queued for its
   target. */
static int g_rtl_retune_digital_marks;
static int g_rtl_retune_digital_over_profile;

void
rtl_stream_prepare_retune_digital_decode_for_target(uint32_t target_freq_hz) {
    g_rtl_retune_digital_marks++;
    g_rtl_retune_digital_over_profile = g_rtl_pending_active && g_rtl_pending_target_freq_hz == target_freq_hz;
}
#endif

void
rtl_stream_clear_pending_retune_profile(void) {
    g_rtl_pending_active = 0;
    g_rtl_pending_target_freq_hz = 0;
#ifdef USE_RADIO
    g_rtl_pending_tuner_gain_is_set = 0;
    g_rtl_pending_tuner_gain_tenth_db = 0;
    g_rtl_pending_tuner_gain_is_auto = 0;
    g_rtl_pending_tuner_autogain_is_set = 0;
    g_rtl_pending_tuner_autogain_on = 0;
#endif
}

int
rtl_stream_get_ted_sps(void) {
    return g_rtl_ted_sps;
}

void
rtl_stream_set_ted_sps(int sps) {
    g_rtl_ted_sps = sps;
}

/* The scanner's receive-family side (issue #526): these fixtures tune on a digital front end, which never reads the
 * analog profile back; an analog row's retune attaches its family through the recording stub above. */
int
rtl_stream_get_analog_profile(int* out_kind, int* out_width_hz, int* out_lpf_on) {
    if (out_kind) {
        *out_kind = 0;
    }
    if (out_width_hz) {
        *out_width_hz = 0;
    }
    if (out_lpf_on) {
        *out_lpf_on = 0;
    }
    return 0;
}

int
rtl_stream_analog_family_active(void) {
    return 0;
}

/* Nothing outstanding lands a family either (issue #583), so these retunes attach no family, unless a case puts the
 * front end behind an analog target. */
/* Runs inside a tune, as the decoder thread would run meanwhile beside a watchdog tune (NULL: nothing). */
static void (*g_mid_tune)(void);

int
rtl_stream_family_landing_after_pending(void) {
    if (g_mid_tune) {
        g_mid_tune();
    }
#ifdef USE_RADIO
    g_rtl_after_pending_reads++;
#endif
    const int answer = g_rtl_family_landing_after_pending;
    if (g_rtl_after_pending_fails_after_read) {
        g_rtl_after_pending_fails_after_read = 0;
        g_rtl_family_landing_after_pending = 0;
    }
    return answer;
}

#ifdef USE_RADIO
unsigned int
rtl_stream_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz, int cqpsk_explicit) {
    (void)cqpsk_enable;
    (void)symbol_rate_hz;
    if (family == DSD_RX_FAMILY_DIGITAL) {
        g_rtl_rate_for_family_explicit = cqpsk_explicit;
        return (unsigned int)g_rtl_digital_family_rate_hz;
    }
    return 48000U;
}
#endif

int
rtl_stream_get_request_rate_hz(void) {
    return 48000;
}

/* No retune here arms a mute, so the input has nothing to come back from. */
int
rtl_stream_input_listening_since_ns(uint64_t* out_ns) {
    (void)out_ns;
    return 0;
}

int
rtl_stream_get_complex_rate_hz(void) {
    return g_rtl_complex_rate_hz;
}

uint32_t
rtl_stream_live_family_request_count(void) {
    return 0U;
}

uint32_t
rtl_stream_familyless_retune_supersedes(void) {
    return 0U;
}

void
rtl_stream_supersede_familyless_retunes(void) {}

int
dsd_analog_width_check(int kind, int width_hz, int rate_hz, char* err, size_t err_size) {
    (void)kind;
    (void)width_hz;
    (void)rate_hz;
    if (err && err_size > 0U) {
        err[0] = '\0';
    }
    return 0;
}

int
dsd_scan_mode_configured_digital(const dsd_opts* opts, const dsd_state* state) {
    (void)state;
    return opts && !(opts->analog_only == 1 && opts->m17encoder != 1);
}

int
dsd_scan_mode_timed_digital_family(const dsd_state* state) {
    (void)state;
    return g_scan_row_timed_digital_family;
}

int
dsd_scan_mode_take_timed_digital_family(const dsd_state* state) {
    (void)state;
    const int timed = g_scan_row_timed_digital_family;
    g_scan_row_timed_digital_family = 0;
    return timed;
}

/* Model the queued profile request as an immediate apply (the real demod
 * thread consumes it between blocks with the same ordering). */
int
rtl_stream_request_demod_profile(int cqpsk_enable, int symbol_rate_hz, int levels, int channel_profile, int ted_sps) {
    if (symbol_rate_hz > 0 && levels != 2 && levels != 4) {
        return -1;
    }
    if (cqpsk_enable >= 0) {
        rtl_stream_toggle_cqpsk(cqpsk_enable);
    }
    if (ted_sps > 0) {
        rtl_stream_set_ted_sps(ted_sps);
    }
    if (symbol_rate_hz > 0) {
        (void)rtl_stream_set_symbol_profile(symbol_rate_hz, levels, channel_profile);
    }
    return 0;
}

void
dsd_neo_config_init(void) {}

const dsdneoRuntimeConfig*
dsd_neo_get_config(void) {
    return g_runtime_config_is_set ? &g_runtime_config : NULL;
}

#ifdef USE_RADIO
/* Issue #890 B3: a parked simplex target's retune queues the chain its landing profile names, whatever chain the
 * target before it left on the front end and whatever rf_mod a -m lock leaves the decoder on: YSF and M17 4800 sym/s
 * over four levels in 12.5 kHz, D-STAR 4800 over two levels in 6.25 kHz (after an NXDN48 target's 2400/4 chain), dPMR
 * 2400/4 in 6.25 kHz, TETRA DMO 18000/4 on CQPSK with its own filter, and DMR after TETRA back on the FSK
 * discriminator. The TED is timed for the 72 kHz complex rate the front end runs at (TETRA: 4 samples per symbol). With
 * the digital family attached (after an analog target), each says the CQPSK state is its own. */
static void
test_simplex_targets_queue_their_landing_chain(dsd_opts* opts, dsd_state* state) {
    static const struct {
        dsd_scan_mode mode;
        int rate;
        int levels;
        int cqpsk;
        int profile;
        int rf_mod;
    } targets[] = {
        {DSD_SCAN_MODE_NXDN48, 2400, 4, 0, RTL_STREAM_CHANNEL_PROFILE_6K25, 2},
        {DSD_SCAN_MODE_DSTAR, 4800, 2, 0, RTL_STREAM_CHANNEL_PROFILE_6K25, 2},
        {DSD_SCAN_MODE_YSF, 4800, 4, 0, RTL_STREAM_CHANNEL_PROFILE_12K5, 0},
        {DSD_SCAN_MODE_M17, 4800, 4, 0, RTL_STREAM_CHANNEL_PROFILE_12K5, 1},
        {DSD_SCAN_MODE_DPMR, 2400, 4, 0, RTL_STREAM_CHANNEL_PROFILE_6K25, 0},
        {DSD_SCAN_MODE_TETRA_DMO, 18000, 4, 1, RTL_STREAM_CHANNEL_PROFILE_TETRA, 1},
        {DSD_SCAN_MODE_DMR, 4800, 4, 0, RTL_STREAM_CHANNEL_PROFILE_12K5, 2},
        {DSD_SCAN_MODE_TETRA_DMO, 18000, 4, 1, RTL_STREAM_CHANNEL_PROFILE_TETRA, 0},
    };

    const int complex_before = g_rtl_complex_rate_hz;
    for (int after_analog = 0; after_analog <= 1; after_analog++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->audio_in_type = AUDIO_IN_RTL;
        opts->trunk_scan_enabled = 1;
        state->rtl_ctx = (RtlSdrContext*)state;
        g_trunk_scan_target_count = 2;
        g_trunk_scan_active_p25_target = 0;
        g_rtl_complex_rate_hz = 72000;
        g_rtl_tune_result = RTL_STREAM_TUNE_OK;
        g_rtl_family_landing_after_pending = after_analog;
        /* The previous target's chain: P25 CQPSK. */
        g_rtl_cqpsk_enable = 1;
        g_rtl_symbol_rate_hz = 4800;
        g_rtl_symbol_levels = 4;
        g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
        for (size_t i = 0; i < sizeof targets / sizeof targets[0]; i++) {
            park_landing(targets[i].mode, targets[i].rate, targets[i].levels, targets[i].cqpsk, targets[i].profile);
            state->rf_mod = targets[i].rf_mod;
            g_rtl_pending_active = 0;
            g_rtl_analog_prepare_calls = 0;
            DSD_MEMSET(&g_rtl_analog_prepared, 0, sizeof(g_rtl_analog_prepared));
            const int decoder_sps = dsd_opts_compute_sps_rate(opts, targets[i].rate, 48000);
            assert(dsd_engine_scan_tune_to_freq(opts, state, 145500000 + (long)i * 25000, decoder_sps, 1, NULL)
                   == DSD_TRUNK_TUNE_RESULT_OK);
            if (g_rtl_cqpsk_enable != targets[i].cqpsk || g_rtl_symbol_rate_hz != targets[i].rate
                || g_rtl_symbol_levels != targets[i].levels || g_rtl_channel_profile != targets[i].profile
                || g_rtl_ted_sps != dsd_opts_compute_sps_rate(opts, targets[i].rate, 72000)
                || state->rf_mod != targets[i].rf_mod) {
                DSD_FPRINTF(stderr, "landing %zu (class %d): cqpsk %d rate %d levels %d profile %d ted %d rf_mod %d\n",
                            i, (int)targets[i].mode, g_rtl_cqpsk_enable, g_rtl_symbol_rate_hz, g_rtl_symbol_levels,
                            g_rtl_channel_profile, g_rtl_ted_sps, state->rf_mod);
                assert(0);
            }
            if (after_analog) {
                assert(g_rtl_analog_prepare_calls == 1 && g_rtl_analog_prepared.family == DSD_RX_FAMILY_DIGITAL
                       && g_rtl_analog_prepared.cqpsk_explicit == 1);
            } else {
                assert(g_rtl_analog_prepare_calls == 0);
            }
        }
        assert(g_rtl_ted_sps == 4); /* TETRA at 72 kHz */
    }
    park_landing(DSD_SCAN_MODE_INHERIT, 0, 0, 0, 0);
    g_trunk_scan_target_count = 0;
    g_rtl_family_landing_after_pending = 0;
    g_rtl_complex_rate_hz = complex_before;
    rtl_stream_clear_pending_retune_profile();
}

/* Issue #583 item 3 through the trunked path: a p25-trunk target's control-channel tune after an analog target, with
 * DSD_NEO_CQPSK forcing CQPSK off and the target asking for CQPSK. Its retune attaches the digital family, and says the
 * CQPSK request queued with it is the target's own, so the stream lands it on CQPSK as it would after a digital
 * target. Without a modulation of its own the request is left to the stream and the family says nothing; a DMR target
 * (the GFSK chain, CQPSK off) always says so. Its TED is timed for the complex rate the front end runs at, not for the
 * family's landing output rate (issue #806), so the TED asks no landing prediction. */
static void
test_trunked_targets_after_an_analog_target_keep_their_cqpsk(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(&g_runtime_config, 0, sizeof(g_runtime_config));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_is_tdma = 0;
    g_runtime_config_is_set = 1;
    g_runtime_config.cqpsk_is_set = 1;
    g_runtime_config.cqpsk_enable = 0;
    g_trunk_scan_active_p25_target = 1;
    g_trunk_scan_active_p25_cqpsk_is_set = 1;
    g_trunk_scan_active_p25_cqpsk_enable = 1;
    g_rtl_family_landing_after_pending = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_pending_active = 0;
    g_rtl_analog_prepare_calls = 0;
    DSD_MEMSET(&g_rtl_analog_prepared, 0, sizeof(g_rtl_analog_prepared));
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 853250000, 5, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 1);
    assert(g_rtl_analog_prepare_calls == 1);
    assert(g_rtl_analog_prepared.family == DSD_RX_FAMILY_DIGITAL);
    assert(g_rtl_analog_prepared_target_hz == 853250000U);
    assert(g_rtl_analog_prepared.cqpsk_explicit == 1);

    /* No modulation of its own: the override decides where it lands. */
    g_trunk_scan_active_p25_cqpsk_is_set = 0;
    g_rtl_analog_prepare_calls = 0;
    DSD_MEMSET(&g_rtl_analog_prepared, 0, sizeof(g_rtl_analog_prepared));
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 853500000, 5, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_analog_prepare_calls == 1);
    assert(g_rtl_analog_prepared.family == DSD_RX_FAMILY_DIGITAL);
    assert(g_rtl_analog_prepared.cqpsk_explicit == 0);

    /* A DMR trunk target under DSD_NEO_CQPSK=1: the GFSK chain's CQPSK off stands. */
    g_runtime_config.cqpsk_enable = 1;
    g_trunk_scan_active_p25_target = 0;
    park_gfsk(4800);
    g_trunk_scan_target_count = 1;
    g_rtl_rate_for_family_explicit = -1;
    g_rtl_analog_prepare_calls = 0;
    DSD_MEMSET(&g_rtl_analog_prepared, 0, sizeof(g_rtl_analog_prepared));
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461750000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_analog_prepare_calls == 1);
    assert(g_rtl_analog_prepared.family == DSD_RX_FAMILY_DIGITAL);
    assert(g_rtl_analog_prepared.cqpsk_explicit == 1);
    assert(g_rtl_rate_for_family_explicit == -1);
    assert(g_rtl_ted_sps == dsd_opts_compute_sps_rate(opts, 4800, g_rtl_complex_rate_hz));

    park_gfsk(0);
    g_trunk_scan_target_count = 0;
    g_rtl_family_landing_after_pending = 0;
    g_runtime_config_is_set = 0;
    g_trunk_scan_active_p25_cqpsk_is_set = 0;
    rtl_stream_clear_pending_retune_profile();
}

/* The decision the decoder published, as one read sees it (dsd_frame_sync_p25p1_read_decision()): the chain a
 * comparison in flight leads on (-1 for none), and the learned modulation. */
static int
published_leading(void) {
    dsd_p25p1_decision d;
    dsd_frame_sync_p25p1_read_decision(&d);
    return d.running ? d.learned : -1;
}

static int
published_learned(void) {
    dsd_p25p1_decision d;
    dsd_frame_sync_p25p1_read_decision(&d);
    return d.learned;
}

/* A P25p1 chain comparison (dsd_p25p1_mod_compare) is in the other chain's pass, with rf_mod and the learned modulation
 * on that chain, when a tune comes. */
static void
seed_chain_comparison_in_trial(dsd_opts* opts, dsd_state* state, int incumbent, uint32_t incumbent_read,
                               uint32_t trial_read) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->frame_p25p1 = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_is_tdma = 0;
    state->p25_p2_active_slot = -1;
    state->lastsynctype = 0;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    state->p25_p1_mod_compare.phase = 2;
    state->p25_p1_mod_compare.incumbent_rf_mod = incumbent;
    state->p25_p1_mod_compare.incumbent_read = incumbent_read;
    state->p25_p1_mod_compare.trial_read = trial_read;
    state->p25_p1_mod_probe_active = 1;
    state->rf_mod = !incumbent;
    state->p25_p1_validated_rf_mod = !incumbent;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_pending_active = 0;
    g_rtl_pending_cqpsk = -1;
    g_rtl_pending_channel_profile = -1;
    /* As every step of the decoder's comparison does. */
    dsd_frame_sync_p25p1_mod_compare_publish(state);
}

/* A grant or a control-channel tune that comes while the chain comparison is in the other chain's pass lands on the
 * chain leading so far, not on the one the pass happens to be trying: a CQPSK incumbent that read an LSM control
 * channel whole but one faded TSBK must not hand a grant decoded on the C4FM trial a C4FM voice channel. */
static void
test_chain_comparison_in_flight_tunes_on_the_leading_chain(dsd_opts* opts, dsd_state* state) {
    /* The decoder thread's tunes: a grant a frame decoded, a command, the no-carrier pass. */
    dsd_engine_set_decoder_thread(1);
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 268);
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(state->rf_mod == 1 && state->p25_p1_validated_rf_mod == 1);
    assert(state->p25_p1_mod_compare.phase == 0 && state->p25_p1_mod_compare.verdict_valid == 0);
    assert(state->p25_p1_mod_probe_active == 0);
    rtl_stream_clear_pending_retune_profile();

    /* The other chain leads: it is the one the voice channel gets. */
    seed_chain_comparison_in_trial(opts, state, 0, 402, 1206);
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 1 && state->rf_mod == 1);
    assert(state->p25_p1_mod_compare.phase == 0);
    rtl_stream_clear_pending_retune_profile();

    /* A control-channel tune (a hunt probe, a return) restores the leading chain as the learned modulation too. */
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 134);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(state->rf_mod == 1 && state->p25_p1_mod_compare.phase == 0);
    rtl_stream_clear_pending_retune_profile();

    /* A Phase 2 grant during the comparison: the voice channel is TDMA, which is CQPSK whatever chain the control
     * channel's comparison leads on, and the grant named its slot and set the modulation before asking for the tune.
     * The tune keeps the grant's CQPSK; only the learned P25p1 modulation goes back to the leading C4FM chain. */
    seed_chain_comparison_in_trial(opts, state, 0, 1206, 268);
    state->p25_p2_active_slot = 0;
    state->p25_vc_cqpsk_override = -1;
    state->rf_mod = 1;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 8, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 1 && state->rf_mod == 1);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(state->p25_p1_validated_rf_mod == 0);
    assert(state->p25_p1_mod_compare.phase == 0 && state->p25_p1_mod_probe_active == 0);
    rtl_stream_clear_pending_retune_profile();

    /* A tune that fails or is deferred moves nothing: the comparison goes on in the pass it was in, on the chain the
     * front end is re-requested on, rather than ending with the decoder on the leader and the front end on the trial
     * chain. */
    seed_chain_comparison_in_trial(opts, state, 0, 1206, 268);
    g_rtl_cqpsk_enable = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(state->p25_p1_mod_compare.phase == 2 && state->p25_p1_mod_probe_active == 1);
    assert(state->rf_mod == 1 && state->p25_p1_validated_rf_mod == 1);
    assert(g_rtl_cqpsk_enable == 1);
    rtl_stream_clear_pending_retune_profile();
    seed_chain_comparison_in_trial(opts, state, 0, 1206, 268);
    g_rtl_cqpsk_enable = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_DEFERRED;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_DEFERRED);
    assert(state->p25_p1_mod_compare.phase == 2 && state->rf_mod == 1 && state->p25_p1_validated_rf_mod == 1);
    assert(g_rtl_cqpsk_enable == 1);
    rtl_stream_clear_pending_retune_profile();

    /* A CQPSK probe with no comparison running: an accepted grant tune retires it, so the trial's handback cannot
     * switch the voice channel the grant chose; a tune that fails moves nothing and keeps it. */
    seed_chain_comparison_in_trial(opts, state, 1, 0, 0);
    state->p25_p1_mod_compare.phase = 0;
    state->rf_mod = 1;
    state->p25_p1_validated_rf_mod = 1;
    dsd_frame_sync_p25p1_mod_compare_publish(state);
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->p25_p1_mod_probe_active == 0 && state->rf_mod == 1);
    rtl_stream_clear_pending_retune_profile();
    seed_chain_comparison_in_trial(opts, state, 1, 0, 0);
    state->p25_p1_mod_compare.phase = 0;
    state->rf_mod = 1;
    dsd_frame_sync_p25p1_mod_compare_publish(state);
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(state->p25_p1_mod_probe_active == 1);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rtl_stream_clear_pending_retune_profile();

    /* A return with no control channel to go to retunes nothing, so the comparison goes on too. */
    seed_chain_comparison_in_trial(opts, state, 0, 1206, 268);
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->p25_p1_mod_compare.phase == 2 && state->rf_mod == 1);
    /* So does one with trunking off and a control channel known, and the control channel's timing is not applied
       under it: that would put rf_mod on the CQPSK incumbent the learned modulation still names while the front end
       stays on the C4FM trial, and restart the dwell the comparison refunds. */
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 0);
    opts->trunk_enable = 0;
    state->p25_cc_freq = 851000000;
    state->p25_p1_validated_rf_mod = 1;
    state->sps_hunt_counter = 1234;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->p25_p1_mod_compare.phase == 2);
    assert(state->rf_mod == 0);
    assert(state->sps_hunt_counter == 1234);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    dsd_frame_sync_p25p1_mod_compare_end_for_tune(state);
    dsd_engine_set_decoder_thread(1);
}

/* The decoder thread owns the chain comparison and runs it in the hunt, outside the P25 SM tick guard, while the P25
 * watchdog's tick tunes on its own thread (a recovery's control-channel candidate, a return). Such a tune leaves the
 * comparison alone: it lands on the chain the decoder published as leading, and the decoder thread ends the
 * comparison at its next frame sync step, which applies the tune. */
static void
test_chain_comparison_watchdog_tune_leaves_it_to_the_decoder(dsd_opts* opts, dsd_state* state) {
    static dsd_p25p1_mod_compare before;
    dsd_engine_set_decoder_thread(0); /* the watchdog's thread */
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);

    /* A CQPSK incumbent in front, the C4FM trial on the demodulator. */
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 268);
    state->p25_p1_mod_compare.seen_symbolcnt = 77U;
    before = state->p25_p1_mod_compare;
    assert(published_leading() == 1);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(memcmp(&state->p25_p1_mod_compare, &before, sizeof before) == 0);
    assert(state->p25_p1_mod_probe_active == 1 && state->p25_p1_validated_rf_mod == 0);
    assert(g_rtl_cqpsk_enable == 1 && g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(state->rf_mod == 1);
    assert(dsd_frame_sync_off_thread_tune_pending());
    rtl_stream_clear_pending_retune_profile();
    /* The decoder thread applies it: the comparison ends on the leading chain, with no verdict. */
    dsd_engine_set_decoder_thread(1);
    assert(dsd_frame_sync_apply_off_thread_tunes(opts, state) == 1);
    assert(state->p25_p1_mod_compare.phase == 0 && state->p25_p1_mod_probe_active == 0);
    assert(state->p25_p1_mod_compare.verdict_valid == 0 && state->p25_p1_validated_rf_mod == 1);
    assert(published_leading() == -1 && !dsd_frame_sync_off_thread_tune_pending());
    dsd_engine_set_decoder_thread(0);

    /* The decoder's comparison moves on while the tune was made: a C4FM trial frame since puts C4FM in front. The
     * comparison ends on the chain the tune chose all the same, which the front end now runs, so the CQPSK hold the
     * learned modulation keeps is the tune's. */
    seed_chain_comparison_in_trial(opts, state, 1, 268, 268);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 1 && state->rf_mod == 1);
    rtl_stream_clear_pending_retune_profile();
    dsd_engine_set_decoder_thread(1);
    state->p25_p1_mod_compare.trial_read += 134U;
    dsd_frame_sync_p25p1_mod_compare_publish(state);
    assert(published_leading() == 0);
    assert(dsd_frame_sync_apply_off_thread_tunes(opts, state) == 1);
    assert(state->p25_p1_mod_compare.phase == 0 && state->p25_p1_validated_rf_mod == 1);
    assert(published_learned() == 1);
    /* Two tunes before the decoder's next step: the later one's chain. */
    dsd_engine_set_decoder_thread(0);
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 268);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    rtl_stream_clear_pending_retune_profile();
    dsd_engine_set_decoder_thread(1);
    state->p25_p1_mod_compare.incumbent_read = 0U;
    state->p25_p1_mod_compare.trial_read = 1206U;
    dsd_frame_sync_p25p1_mod_compare_publish(state);
    dsd_engine_set_decoder_thread(0);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852012500, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 0 && state->rf_mod == 0);
    rtl_stream_clear_pending_retune_profile();
    dsd_engine_set_decoder_thread(1);
    state->p25_p1_mod_compare.incumbent_read = 1206U;
    state->p25_p1_mod_compare.trial_read = 0U;
    assert(dsd_frame_sync_apply_off_thread_tunes(opts, state) == 1);
    assert(state->p25_p1_validated_rf_mod == 0);
    dsd_engine_set_decoder_thread(0);

    /* A voice-channel tune from that thread lands on the leading chain too. */
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 268);
    before = state->p25_p1_mod_compare;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(memcmp(&state->p25_p1_mod_compare, &before, sizeof before) == 0);
    assert(g_rtl_cqpsk_enable == 1 && state->rf_mod == 1);
    rtl_stream_clear_pending_retune_profile();
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);

    /* One that fails moves nothing and notes nothing: the decoder's modulation goes back to the trial chain. */
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 268);
    before = state->p25_p1_mod_compare;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(memcmp(&state->p25_p1_mod_compare, &before, sizeof before) == 0);
    assert(state->rf_mod == 0 && !dsd_frame_sync_off_thread_tune_pending());
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rtl_stream_clear_pending_retune_profile();
    dsd_frame_sync_p25p1_mod_compare_end_for_tune(state);
    dsd_engine_set_decoder_thread(1);
}

/* The decoder thread's next trial frame, counted while a watchdog tune runs: C4FM, the trial chain, goes in front. */
static dsd_state* g_mid_tune_state;

static void
decoder_counts_a_c4fm_trial_frame(void) {
    g_mid_tune_state->p25_p1_mod_compare.trial_read += 2000U;
    dsd_frame_sync_p25p1_mod_compare_publish(g_mid_tune_state);
}

/*
 * An off-thread tune makes one coherent read of the decision the decoder publishes and uses it for both the chain it
 * tunes and its notice, and the decoder reconciles every notice whatever its comparison did since:
 *  - a decision that moves on during the tune does not split it: the control channel and the notice take the read the
 *    tune began with;
 *  - a comparison the tune captured that settles before the notice is reconciled ends with the learned modulation on
 *    the chain the tune set, and its verdict, measured on the carrier the tune left, dropped;
 *  - a run boundary seeds the decision from the new session, so a watchdog tune before its first NID reads nothing
 *    learned, and drops the notices of the session before.
 */
static void
test_off_thread_tune_reads_the_decision_once(dsd_opts* opts, dsd_state* state) {
    dsd_engine_set_decoder_thread(1);
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);

    /* CQPSK leads when the tune begins; C4FM by the time it picks the control channel's chain. */
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 268);
    g_mid_tune_state = state;
    g_mid_tune = decoder_counts_a_c4fm_trial_frame;
    dsd_engine_set_decoder_thread(0);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    g_mid_tune = NULL;
    assert(g_rtl_cqpsk_enable == 1 && g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(state->rf_mod == 1);
    rtl_stream_clear_pending_retune_profile();
    dsd_engine_set_decoder_thread(1);
    assert(dsd_frame_sync_apply_off_thread_tunes(opts, state) == 1);
    assert(state->p25_p1_mod_compare.phase == 0 && state->p25_p1_validated_rf_mod == 1 && published_learned() == 1);

    /* The tune captures a comparison C4FM leads; the decoder settles it on CQPSK, with a verdict, before reconciling
     * the notice. The learned modulation goes to the chain the tune set and the verdict goes. */
    seed_chain_comparison_in_trial(opts, state, 1, 268, 1206);
    dsd_engine_set_decoder_thread(0);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 0 && state->rf_mod == 0);
    rtl_stream_clear_pending_retune_profile();
    dsd_engine_set_decoder_thread(1);
    state->p25_p1_mod_compare.phase = 0;
    state->p25_p1_mod_probe_active = 0;
    state->p25_p1_validated_rf_mod = 1;
    state->p25_p1_mod_compare.verdict_valid = 1;
    state->p25_p1_mod_compare.verdict_rf_mod = 1;
    dsd_frame_sync_p25p1_mod_compare_publish(state);
    assert(dsd_frame_sync_apply_off_thread_tunes(opts, state) == 1);
    assert(state->p25_p1_validated_rf_mod == 0 && state->p25_p1_mod_compare.verdict_valid == 0);
    assert(published_learned() == 0);

    /* A session that learned CQPSK and left a notice ends; a fresh one starts. */
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 268);
    dsd_frame_sync_p25p1_mod_compare_end_for_tune(state);
    assert(published_learned() == 1);
    dsd_engine_set_decoder_thread(0);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    rtl_stream_clear_pending_retune_profile();
    dsd_engine_set_decoder_thread(1);
    seed_chain_comparison_in_trial(opts, state, 1, 0, 0);
    state->p25_p1_mod_compare.phase = 0;
    state->p25_p1_mod_probe_active = 0;
    state->p25_p1_validated_rf_mod = -1;
    state->rf_mod = 0;
    dsd_frame_sync_off_thread_tunes_reset(state);
    assert(dsd_frame_sync_apply_off_thread_tunes(opts, state) == 0 && published_learned() == -1);
    dsd_engine_set_decoder_thread(0);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 0 && state->rf_mod == 0);
    rtl_stream_clear_pending_retune_profile();
    dsd_engine_set_decoder_thread(1);
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
}

/* The two threads at once, as the watchdog's tick and the decoder's hunt run: the watchdog's tunes, and the decoder's
 * comparison steps and its application of those tunes, touch the comparison only on the decoder thread, and the
 * decoder's chain steps run under the tick guard the tunes run under (run under ThreadSanitizer to check it). */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} retune_race_ctx;

/* The P25 SM tick guard on a mutex, re-entrant as the engine installs it for the frame sync's chain steps. */
static dsd_mutex_t g_race_guard;
static _Thread_local int g_race_guard_held;

static int
race_guard_enter(void) {
    if (g_race_guard_held) {
        return 0;
    }
    (void)dsd_mutex_lock(&g_race_guard);
    g_race_guard_held = 1;
    return 1;
}

static void
race_guard_leave(void) {
    g_race_guard_held = 0;
    (void)dsd_mutex_unlock(&g_race_guard);
}

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    retune_race_watchdog(void* arg) {
    const retune_race_ctx* ctx = (const retune_race_ctx*)arg;
    for (int i = 0; i < 200; i++) {
        /* p25_sm_try_tick(): the tick, and the tunes it makes, run under the guard. */
        const int taken = race_guard_enter();
        (void)dsd_engine_trunk_tune_to_cc_request(ctx->opts, ctx->state, 852000000 + (i & 1) * 12500, 10, 0U);
        if (taken) {
            race_guard_leave();
        }
    }
    DSD_THREAD_RETURN;
}

static void
test_chain_comparison_watchdog_tunes_race_the_hunt(dsd_opts* opts, dsd_state* state) {
    seed_chain_comparison_in_trial(opts, state, 1, 1206, 268);
    dsd_engine_set_decoder_thread(1);
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    assert(dsd_mutex_init(&g_race_guard) == 0);
    dsd_frame_sync_hooks_set(
        &(dsd_frame_sync_hooks){.tick_guard_enter = race_guard_enter, .tick_guard_leave = race_guard_leave});
    retune_race_ctx ctx = {opts, state};
    dsd_thread_t watchdog;
    assert(dsd_thread_create(&watchdog, retune_race_watchdog, &ctx) == 0);
    dsd_p25p1_mod_compare* cmp = &state->p25_p1_mod_compare;
    for (int i = 0; i < 20000; i++) {
        if (cmp->phase == 0) {
            cmp->phase = 2;
            cmp->incumbent_rf_mod = 1;
            cmp->incumbent_read = 1206U;
            cmp->trial_read = 0U;
            state->p25_p1_mod_probe_active = 1;
        }
        cmp->seen_symbolcnt++;
        cmp->trial_read += 134U;
        dsd_frame_sync_p25p1_mod_compare_publish(state);
        (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    }
    assert(dsd_thread_join(watchdog) == 0);
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    dsd_frame_sync_hooks_set(NULL);
    (void)dsd_mutex_destroy(&g_race_guard);
    dsd_frame_sync_p25p1_mod_compare_end_for_tune(state);
    dsd_engine_set_decoder_thread(1);
    rtl_stream_clear_pending_retune_profile();
}

/* A trunk retune leaves the carrier as a carrier boundary does: the frame sync's NXDN96 lock and hits and its M17 join
 * words go with it, so neither the lock's flywheel nor a word the carrier left sent pairs with the carrier reached. An
 * NXDN DISC returns through dsd_engine_trunk_tune_to_cc_request() with no boundary of its own; a grant tunes through
 * dsd_engine_trunk_tune_to_freq_request(). The watchdog's leave them to the decoder thread's next frame sync step. */
static void
seed_sync_join_histories(dsd_state* state) {
    state->nxdn96_sync.lock_type = (uint8_t)DSD_SYNC_NXDN_NEG;
    state->nxdn96_sync.lock_symbolcnt = 4000U;
    state->nxdn96_sync.hits.kind[0] = (uint8_t)DSD_SYNC_NXDN_NEG;
    state->m17_join_hits.kind[0] = 1U;
    state->m17_join_hits.next = 1U;
}

static int
sync_join_histories_empty(const dsd_state* state) {
    return state->nxdn96_sync.lock_type == 0U && state->nxdn96_sync.hits.kind[0] == 0U
           && state->m17_join_hits.kind[0] == 0U && state->m17_join_hits.next == 0U;
}

static void
test_trunk_retune_forgets_sync_join_histories(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 2;
    state->p25_p2_active_slot = -1;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    dsd_engine_set_decoder_thread(1);
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);

    seed_sync_join_histories(state);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461750000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(sync_join_histories_empty(state));
    seed_sync_join_histories(state);
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 461762500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(sync_join_histories_empty(state));
    /* A tune that fails left nothing. */
    seed_sync_join_histories(state);
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461775000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(state->nxdn96_sync.lock_type == (uint8_t)DSD_SYNC_NXDN_NEG);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;

    /* Off the decoder thread the histories wait for it. */
    dsd_engine_set_decoder_thread(0);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461787500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->nxdn96_sync.lock_type == (uint8_t)DSD_SYNC_NXDN_NEG);
    dsd_engine_set_decoder_thread(1);
    assert(dsd_frame_sync_apply_off_thread_tunes(opts, state) == 1);
    assert(sync_join_histories_empty(state));
    dsd_engine_set_decoder_thread(1);
    rtl_stream_clear_pending_retune_profile();
}

/* Issue #583, one landing-family decision per retune preparation: a DMR control-channel tune outside a scan (no scan
 * row's timing for it to follow) asks the stream once whether the analog family runs, or the work outstanding lands a
 * family. An analog retune is outstanding at that read and fails right after it: the digital family attached follows
 * that one answer, where a second read would attach none.
 *
 * Issue #806 (X11): the GFSK chain's TED is the front end's own timing, for the complex rate it runs at, whatever
 * output rate the family lands on or the stream runs now. An Airspy at a 12 kHz DSP bandwidth runs DMR's 4800 sym/s at
 * 2.5 samples per symbol, and digital_resample auto resamples its output to 48 kHz: a TED timed for 48 kHz (10) would
 * replace the discriminator's own (3) and the SNR bias paired with the complex rate. */
static void
test_gfsk_retune_decides_its_family_once(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(&g_runtime_config, 0, sizeof(g_runtime_config));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 2;
    g_rtl_family_landing_after_pending = 1;
    g_rtl_after_pending_fails_after_read = 1;
    g_rtl_after_pending_reads = 0;
    g_rtl_digital_family_rate_hz = 48000;
    g_rtl_complex_rate_hz = 12000;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_pending_active = 0;
    g_rtl_analog_prepare_calls = 0;
    DSD_MEMSET(&g_rtl_analog_prepared, 0, sizeof(g_rtl_analog_prepared));
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461750000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_ted_sps == dsd_opts_compute_sps_rate(opts, 4800, 12000));
    assert(g_rtl_analog_prepare_calls == 1 && g_rtl_analog_prepared.family == DSD_RX_FAMILY_DIGITAL);
    assert(g_rtl_after_pending_reads == 1);

    /* A scan row timed for the digital family's landing decides for its retune, whatever the stream answers by then
       (the analog work it saw has failed since): the family follows the row's timing, and the stream is not asked. The
       preparation spends the decision, so the next retune, which no timing of the row preceded, asks the stream again,
       which answers 0 now: it attaches nothing. The TED stays timed for the complex rate either way. */
    g_scan_row_timed_digital_family = 1;
    g_rtl_after_pending_reads = 0;
    g_rtl_analog_prepare_calls = 0;
    DSD_MEMSET(&g_rtl_analog_prepared, 0, sizeof(g_rtl_analog_prepared));
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461762500, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_ted_sps == dsd_opts_compute_sps_rate(opts, 4800, 12000));
    assert(g_rtl_analog_prepare_calls == 1 && g_rtl_analog_prepared.family == DSD_RX_FAMILY_DIGITAL);
    assert(g_rtl_after_pending_reads == 0 && g_scan_row_timed_digital_family == 0);
    g_rtl_analog_prepare_calls = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461775000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_ted_sps == dsd_opts_compute_sps_rate(opts, 4800, 12000));
    assert(g_rtl_analog_prepare_calls == 0 && g_rtl_after_pending_reads == 1);

    /* An analog configured mode spends the row's decision too, and attaches nothing. */
    opts->analog_only = 1;
    g_scan_row_timed_digital_family = 1;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461787500, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_analog_prepare_calls == 0 && g_scan_row_timed_digital_family == 0);
    opts->analog_only = 0;

    g_rtl_digital_family_rate_hz = 48000;
    g_rtl_complex_rate_hz = 48000;
    g_rtl_family_landing_after_pending = 0;
    g_rtl_after_pending_fails_after_read = 0;
    rtl_stream_clear_pending_retune_profile();
}
#endif

static void
test_backend_tune_updates_center_freq_cache(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
#ifdef USE_RADIO
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    opts->rtlsdr_center_freq = 111111100U;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 456318750, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(opts->rtlsdr_center_freq == 456318750U);

    opts->rtlsdr_center_freq = 111111100U;
    g_rtl_last_applied_freq = 456331250U;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 456318750, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(opts->rtlsdr_center_freq == 456331250U);
    g_rtl_last_applied_freq = 0U;

    opts->rtlsdr_center_freq = 111111100U;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    int supersedes = g_manual_tune_supersedes;
    int takeovers = g_manual_tune_owner_takeovers;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 456318750, 10, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(opts->rtlsdr_center_freq == 111111100U);
    /* A refusal decides nothing about where the receiver goes: a manual tune still pending stands (issue #644). */
    assert(g_manual_tune_supersedes == supersedes);
    assert(g_manual_tune_owner_takeovers == takeovers);

    /* A deferred tune never reached the controller: a manual tune still pending keeps the receiver. */
    g_rtl_tune_result = RTL_STREAM_TUNE_DEFERRED;
    supersedes = g_manual_tune_supersedes;
    takeovers = g_manual_tune_owner_takeovers;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 456318750, 10, 0U) == DSD_TRUNK_TUNE_RESULT_DEFERRED);
    assert(opts->rtlsdr_center_freq == 111111100U);
    assert(g_manual_tune_supersedes == supersedes);
    assert(g_manual_tune_owner_takeovers == takeovers);

    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 456318750, 10, UINT64_C(0x10))
           == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(opts->rtlsdr_center_freq == 456318750U);
    assert(g_manual_tune_supersedes == supersedes + 1);
    rtl_stream_clear_pending_retune_profile();

    /* A failure leaves the receiver where the controller last applied: the target a timed-out manual tune cached, which
       this owner tune superseded (and may have coalesced over), goes (issue #671). */
    opts->rtlsdr_center_freq = 456318750U;
    g_rtl_last_applied_freq = 451000000U;
    g_rtl_tune_result = RTL_STREAM_TUNE_FAILED;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 457000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    if (opts->rtlsdr_center_freq != 451000000U) {
        DSD_FPRINTF(stderr, "owner tune failure: cached centre %u Hz (want 451000000 Hz)\n", opts->rtlsdr_center_freq);
    }
    assert(opts->rtlsdr_center_freq == 451000000U);
    g_rtl_last_applied_freq = 0U;
    rtl_stream_clear_pending_retune_profile();

    opts->rtlsdr_center_freq = 111111100U;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_retune_channels = 0;
    g_rtl_retune_channel_unnamed = 0;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 461556250, 20, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(opts->rtlsdr_center_freq == 461556250U);
    assert(g_rtl_retune_channels == 0 && g_rtl_retune_channel_unnamed == 0);
    /* Issue #899: a scan row's retune is marked a new channel (a -Y row's or a trunk-scan target's), attached over the
       profile its preparation queued and bound to the row's frequency; once the tune returns, a profile it never took is
       marked no more. It carries no gate: the receiver starts an analog channel closed and the decoder opens it. */
    g_rtl_pending_active = 0;
    g_rtl_retune_digital_marks = 0;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 461556250, 20, 1, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_retune_channels == 1 && g_rtl_retune_channel_hz == 461556250U);
    assert(g_rtl_retune_channel_over_profile == 1 && g_rtl_retune_channel_unnamed == 1);
    /* Round 8: the digital row's symbol profile is marked a digital decode's, over the profile its preparation queued, so
       only it (never a frame-sync hunt's request) may take an analog family's monitor away. */
    assert(g_rtl_retune_digital_marks == 1 && g_rtl_retune_digital_over_profile == 1);
    /* Issue #899: a control-channel tune marked a new channel (a trunk-scan park, which switches targets) is
       marked over the profile its preparation queued, as a conventional row's retune is, so the outgoing target's gate
       does not run on it; a trunk machine's own tune to its control channel stays unmarked. */
    g_rtl_pending_active = 0;
    g_rtl_retune_channels = 0;
    g_rtl_retune_channel_unnamed = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_retune_channels == 0 && g_rtl_retune_channel_unnamed == 0);
    g_rtl_pending_active = 0;
    dsd_trunk_tuning_new_channel_begin();
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852012500, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_new_channel_end();
    assert(!dsd_trunk_tuning_new_channel());
    assert(g_rtl_retune_channels == 1 && g_rtl_retune_channel_hz == 852012500U);
    assert(g_rtl_retune_channel_over_profile == 1 && g_rtl_retune_channel_unnamed == 1);
    rtl_stream_clear_pending_retune_profile();

    /* A conventional P25 target selects the P25 chain without enabling a trunk SM. */
    g_trunk_scan_active_p25_class = 1;
    g_trunk_scan_target_count = 1;
    opts->trunk_enable = 0;
    state->rf_mod = 0;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 2400;
    g_rtl_symbol_levels = 2;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_6K25;
    g_rtl_pending_active = 0;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 853000000, 10, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_symbol_levels == 4);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    g_trunk_scan_active_p25_class = 0;
    g_trunk_scan_target_count = 0;

    /* A conventional scan's tune with a rigctl peer beside the radio (issue #644): once the peer moved, an RTL leg that
       is deferred, as one refused, leaves a manual tune still pending deciding nothing. */
    opts->scanner_mode = 1;
    opts->trunk_scan_enabled = 0;
    opts->use_rigctl = 1;
    g_setfreq_result = true;
    for (int refused = 0; refused <= 1; refused++) {
        g_rtl_tune_result = refused ? RTL_STREAM_TUNE_FAILED : RTL_STREAM_TUNE_DEFERRED;
        supersedes = g_manual_tune_supersedes;
        assert(dsd_engine_scan_tune_to_freq(opts, state, 462000000 + refused * 12500, 20, 0, NULL)
               == (refused ? DSD_TRUNK_TUNE_RESULT_FAILED : DSD_TRUNK_TUNE_RESULT_DEFERRED));
        if (g_manual_tune_supersedes != supersedes + 1) {
            DSD_FPRINTF(stderr, "moved %s: %d supersedes (want 1)\n", refused ? "refusal" : "deferral",
                        g_manual_tune_supersedes - supersedes);
        }
        assert(g_manual_tune_supersedes == supersedes + 1);
    }
    opts->scanner_mode = 0;
    opts->use_rigctl = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    rtl_stream_clear_pending_retune_profile();
#endif
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rtlsdr_center_freq = 111111100U;
    g_setfreq_result = true;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 451000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(opts->rtlsdr_center_freq == 451000000U);
    /* A trunking tune the peer accepted is the frequency last sent (issue #671), which the terminal's row shows. */
    assert(opts->rigctl_sent_freq_hz == 451000000U);
    opts->rtlsdr_center_freq = 111111100U;
    g_setfreq_result = false;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 461000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(opts->rtlsdr_center_freq == 111111100U);
    assert(opts->rigctl_sent_freq_hz == 451000000U);
    g_setfreq_result = true;
    free(state);
    free(opts);
}

#ifdef USE_RADIO
/* A rigctl peer that tunes an RTL input: the stream's landing hears whether the peer moved, so a repeated tune to the
 * frequency the peer last confirmed keeps the stream's output and the decoder's cached symbols, while a tune after
 * another leg moved the peer (the legacy direct return to the control channel, which lands nothing), even away and back
 * to the same frequency (a manual tune), flushes them. */
static void
test_rigctl_rtl_landing_says_whether_the_peer_moved(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 1;
    g_setfreq_result = true;
    const int landings = g_rtl_external_landings;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_external_landings == landings + 1);
    assert(g_rtl_external_landing_moved == 1);
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_external_landings == landings + 2);
    assert(g_rtl_external_landing_moved == 0);
    opts->rigctl_sent_freq_hz = 851000000U; /* another leg moved the peer */
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_external_landings == landings + 3);
    assert(g_rtl_external_landing_moved == 1);
    /* A manual tune away and back with no landing between: the peer ends on the frequency it was last sent, but the
       stream may still hold samples from the channel it visited. */
    g_rigctl_moves += 2U;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_external_landings == landings + 4);
    assert(g_rtl_external_landing_moved == 1);
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_external_landing_moved == 0);
    rtl_stream_clear_pending_retune_profile();
    free(state);
    free(opts);
}
#endif

/* Every tuner backend carries the frequency as uint32_t, so where long is 64-bit a trunk tune past 4294967295 Hz would
 * wrap to an unrelated channel (4294967296 + 851000000 lands on 851000000). The voice, control-channel and scan
 * entry points all fail it before rigctl or the RTL stream is asked, and the cached centre stays where it was;
 * 4294967295 Hz itself still tunes. */
static void
test_backend_tune_refuses_past_the_tuner_limit(void) {
#if LONG_MAX > 4294967295L
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    const long int past = 5145967296L;

    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rtlsdr_center_freq = 111111100U;
    g_setfreq_result = true;
    const int setfreq_before = g_setfreq_calls;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, past, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, past, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_scan_tune_to_freq(opts, state, past, 0, 0, NULL) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(g_setfreq_calls == setfreq_before);
    assert(opts->rtlsdr_center_freq == 111111100U);
    assert(opts->trunk_is_tuned == 0);
    assert(state->trunk_vc_freq[0] == 0);

#ifdef USE_RADIO
    opts->use_rigctl = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_last_applied_freq = 0U;
    const int rtl_before = g_rtl_tune_calls;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, past, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, past, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_scan_tune_to_freq(opts, state, past, 0, 0, NULL) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(g_rtl_tune_calls == rtl_before);
    assert(opts->rtlsdr_center_freq == 111111100U);

    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 4294967295L, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_tune_calls == rtl_before + 1);
    assert(opts->rtlsdr_center_freq == 4294967295U);
    rtl_stream_clear_pending_retune_profile();
#endif
    free(state);
    free(opts);
#endif
}

/* One of the four public tune entries, by number, for test_fixed_tuning_refused_at_every_tune_entry(). */
static dsd_trunk_tune_result
tune_entry(int entry, dsd_opts* opts, dsd_state* state, uint64_t* scan_request) {
    switch (entry) {
        case 0: return dsd_engine_trunk_tune_to_freq_request(opts, state, 852000000, 10, 0U);
        case 1: return dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U);
        case 2: return dsd_engine_return_to_cc_request(opts, state, 0U);
        default: return dsd_engine_scan_tune_to_freq(opts, state, 852000000, 10, 0, scan_request);
    }
}

/*
 * Issue #1037: the I/Q replay's refusal of a tune is a diagnostic. After a decoded line left open (the P25 channel map
 * line ends in "MHz" with no newline) it starts a line of its own, where it used to run into the frequency. Run first:
 * the notice is said at most once a second, and this is the first.
 */
static void
test_iq_replay_tune_notice_starts_its_own_line(void) {
    static const char kOpen[] = "  P25 FREQ: map ch=0x00AB -> 853.137500 MHz";
    static const char kWant[] =
        "  P25 FREQ: map ch=0x00AB -> 853.137500 MHz\nNOTICE: Retune ignored during IQ replay.\n";
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:capture.iq.json");
    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "iq_replay_tune_notice") == 0);
    DSD_FPRINTF(stderr, "%s", kOpen);
    const dsd_trunk_tune_result got = dsd_engine_trunk_tune_to_freq_request(opts, state, 852000000, 10, 0U);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    char err[1024];
    assert(dsd_test_capture_stderr_read(&cap, err, sizeof err) == 0);
    if (got != DSD_TRUNK_TUNE_RESULT_DEFERRED || strcmp(err, kWant) != 0) {
        DSD_FPRINTF(stderr, "IQ replay tune notice: result %d, \"%s\"\n", (int)got, err);
    }
    assert(got == DSD_TRUNK_TUNE_RESULT_DEFERRED);
    assert(strcmp(err, kWant) == 0);
    free(state);
    free(opts);
}

/*
 * Issue #947: the notice a tune of a fixed live stream logs names it through its words (dsd_fixed_stream_words_of());
 * for the I/Q stream it is the whole line it printed before. Run second: the notice is said at most once a second, so
 * this waits out the second the replay notice above began.
 */
static void
test_fixed_stream_tune_notice_keeps_the_iq_stream_wording(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    dsd_sleep_ms(1100U);
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqtcp:127.0.0.1:5000:240k:cs16");
    dsd_test_capture_stderr cap;
    assert(dsd_test_capture_stderr_begin(&cap, "fixed_stream_tune_notice") == 0);
    const dsd_trunk_tune_result got = dsd_engine_trunk_tune_to_freq_request(opts, state, 852000000, 10, 0U);
    (void)fflush(stderr);
    assert(dsd_test_capture_stderr_end(&cap) == 0);
    char err[1024];
    assert(dsd_test_capture_stderr_read(&cap, err, sizeof err) == 0);
    if (got != DSD_TRUNK_TUNE_RESULT_FAILED
        || strcmp(err, "NOTICE: Retune ignored on the I/Q stream: the sending program picks the channel.\n") != 0) {
        DSD_FPRINTF(stderr, "fixed stream tune notice: result %d, \"%s\"\n", (int)got, err);
    }
    assert(got == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(strcmp(err, "NOTICE: Retune ignored on the I/Q stream: the sending program picks the channel.\n") == 0);
    free(state);
    free(opts);
}

/*
 * Issue #743 B12: an input with fixed tuning (an I/Q replay, an I/Q stream over TCP or UDP) is refused at each public
 * tune entry before anything changes, with a rigctl peer connected beside it: a replay answers DEFERRED, so the
 * trunking machines retry it as any deferral, and a stream FAILED. The peer used to take the tune and move a radio the
 * session does not hear while the replay went on playing its capture. Neither the peer nor the RTL stream is asked, no
 * retune profile is queued, no audio drained, no request ID begun (the scan tune hands back none), the cached centre
 * and the frequency last sent stay, the voice channel is not released, and the scan row's timed digital family is not
 * spent.
 */
static void
test_fixed_tuning_refused_at_every_tune_entry(void) {
    static const struct {
        const char* dev;
        dsd_trunk_tune_result want;
    } inputs[] = {
        {"iqreplay:capture.iq.json", DSD_TRUNK_TUNE_RESULT_DEFERRED},
        {"iqtcp:127.0.0.1:5000:240k:cs16", DSD_TRUNK_TUNE_RESULT_FAILED},
        {"iqudp:0.0.0.0:5000:240k:cu8", DSD_TRUNK_TUNE_RESULT_FAILED},
    };

    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        for (int entry = 0; entry < 4; entry++) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            DSD_MEMSET(state, 0, sizeof(*state));
            opts->audio_in_type = AUDIO_IN_RTL;
            DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", inputs[i].dev);
            opts->use_rigctl = 1;
            opts->rigctl_sockfd = 5;
            opts->trunk_enable = 1;
            opts->trunk_is_tuned = 1;
            opts->rtlsdr_center_freq = 853000000U;
            opts->rigctl_sent_freq_hz = 853000000U;
            state->rtl_ctx = (RtlSdrContext*)state;
            state->p25_cc_freq = 851000000;
            state->trunk_cc_freq = 851000000;
            state->p25_vc_freq[0] = 853000000;
            g_setfreq_result = true;
            g_rtl_tune_result = RTL_STREAM_TUNE_OK;
            rtl_stream_clear_pending_retune_profile();
            g_scan_row_timed_digital_family = 1;
            const int setfreq_before = g_setfreq_calls;
            const int setmod_before = g_setmod_calls;
            const int rtl_before = g_rtl_tune_calls;
            const int analog_before = g_rtl_analog_prepare_calls;
            const int drain_before = g_drain_audio_calls;
            const uint64_t request_before = g_tune_request_next;
            uint64_t scan_request = UINT64_C(77);

            const dsd_trunk_tune_result got = tune_entry(entry, opts, state, &scan_request);
            if (got != inputs[i].want || g_setfreq_calls != setfreq_before) {
                DSD_FPRINTF(stderr, "%s, entry %d: result %d, %d peer tunes (want %d, none)\n", inputs[i].dev, entry,
                            (int)got, g_setfreq_calls - setfreq_before, (int)inputs[i].want);
            }
            assert(got == inputs[i].want);
            assert(g_setfreq_calls == setfreq_before);
            assert(g_setmod_calls == setmod_before);
            assert(g_rtl_tune_calls == rtl_before);
            assert(g_rtl_pending_active == 0);
            assert(g_rtl_analog_prepare_calls == analog_before);
            assert(g_drain_audio_calls == drain_before);
            assert(g_tune_request_next == request_before);
            assert(entry != 3 || scan_request == 0U);
            assert(opts->rtlsdr_center_freq == 853000000U);
            assert(opts->rigctl_sent_freq_hz == 853000000U);
            assert(opts->trunk_is_tuned == 1);
            assert(state->p25_vc_freq[0] == 853000000);
            assert(state->trunk_cc_freq == 851000000);
            assert(g_scan_row_timed_digital_family == 1);
        }
    }
    g_scan_row_timed_digital_family = 0;
    free(state);
    free(opts);
}

#ifdef USE_RADIO
/* A -Y row tuned with the RTL front end set up for @p freq_hz from the AM monitor's WIDE channel, with nothing queued
   for its retune unless @p stale_symbol_profile queues a P25 C4FM symbol profile for the same target first. Returns the
   tune's result; @p tune_calls receives how many times the backend was asked to tune. */
static dsd_trunk_tune_result
tune_scan_row(dsd_opts* opts, dsd_state* state, long int freq_hz, int stale_symbol_profile, int* tune_calls) {
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_WIDE;
    rtl_stream_clear_pending_retune_profile();
    if (stale_symbol_profile) {
        rtl_stream_prepare_retune_profile_for_target_with_gain((uint32_t)freq_hz, 0, 4800, 4,
                                                               RTL_STREAM_CHANNEL_PROFILE_P25_C4FM, 10, NULL);
    }
    g_rtl_analog_prepare_calls = 0;
    DSD_MEMSET(&g_rtl_analog_prepared, 0, sizeof(g_rtl_analog_prepared));
    g_rtl_analog_prepared_target_hz = 0U;
    const int calls_before = g_rtl_tune_calls;
    const dsd_trunk_tune_result result = dsd_engine_scan_tune_to_freq(opts, state, freq_hz, 10, 0, NULL);
    *tune_calls = g_rtl_tune_calls - calls_before;
    return result;
}

/*
 * A -Y row whose settings run the analog family (a blank row on an -fM or -fA session keeps the configured mode) has
 * no symbol clock (issue #524). Its retune queues the configured analog profile for the target, the kind and width
 * with 0 for the default, and no symbol profile: one would put a digital channel filter on the monitor, and on AM read
 * the carrier with the FM discriminator. A symbol profile already queued for the target does not ride along. A
 * refused analog profile fails the tune before the backend moves (the scan skips the row, issue #526), dropping what
 * was queued for it. A typed digital row on the same session queues its symbol profile as before.
 */
static void
test_analog_scan_row_queues_analog_profile(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    opts->analog_am_bandwidth_hz = 10000;
    state->rtl_ctx = (RtlSdrContext*)state;
    int tuned = 0;

    assert(tune_scan_row(opts, state, 118100000, 0, &tuned) == DSD_TRUNK_TUNE_RESULT_OK && tuned == 1);
    assert(g_rtl_analog_prepare_calls == 1);
    assert(g_rtl_analog_prepared_target_hz == 118100000U);
    assert(g_rtl_analog_prepared.family == DSD_RX_FAMILY_ANALOG);
    assert(g_rtl_analog_prepared.kind == DSD_ANALOG_DEMOD_AM);
    assert(g_rtl_analog_prepared.width_hz == 10000);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_WIDE);
    assert(g_rtl_symbol_rate_hz == 4800 && g_rtl_cqpsk_enable == 0);

    assert(tune_scan_row(opts, state, 118100000, 1, &tuned) == DSD_TRUNK_TUNE_RESULT_OK && tuned == 1);
    assert(g_rtl_analog_prepare_calls == 1);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_WIDE);

    g_rtl_analog_prepare_rc = -1;
    assert(tune_scan_row(opts, state, 118100000, 1, &tuned) == DSD_TRUNK_TUNE_RESULT_FAILED && tuned == 0);
    assert(g_rtl_analog_prepare_calls == 1);
    assert(g_rtl_pending_active == 0);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_WIDE);
    g_rtl_analog_prepare_rc = 0;

    /* -fA at the unset NFM default. */
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    assert(tune_scan_row(opts, state, 146520000, 0, &tuned) == DSD_TRUNK_TUNE_RESULT_OK && tuned == 1);
    assert(g_rtl_analog_prepare_calls == 1);
    assert(g_rtl_analog_prepared.kind == DSD_ANALOG_DEMOD_FM);
    assert(g_rtl_analog_prepared.width_hz == 0);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_WIDE);

    /* A typed DMR row: the row's settings are digital. */
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->frame_dmr = 1;
    assert(tune_scan_row(opts, state, 146520000, 0, &tuned) == DSD_TRUNK_TUNE_RESULT_OK && tuned == 1);
    assert(g_rtl_analog_prepare_calls == 0);
    assert(g_rtl_channel_profile != RTL_STREAM_CHANNEL_PROFILE_WIDE);

    rtl_stream_clear_pending_retune_profile();
    free(state);
    free(opts);
}
#endif

/* A rigctl scan tune of @p freq_hz with the peer answering @p peer_accepts; the frequency is asked for only after the
   modulation, so @p moved receives whether it was. */
static dsd_trunk_tune_result
tune_rigctl_row(dsd_opts* opts, dsd_state* state, long int freq_hz, bool peer_accepts, int* moved) {
    g_setmod_result = peer_accepts;
    g_setmod_calls = 0;
    g_setmod_kind = -1;
    g_setmod_bw = -1;
    g_setmod_call = -1;
    g_revert_calls = 0;
    g_revert_kind = -2;
    const int setfreq_before = g_setfreq_calls;
    const dsd_trunk_tune_result result = dsd_engine_scan_tune_to_freq(opts, state, freq_hz, 0, 0, NULL);
    *moved = g_setfreq_calls - setfreq_before;
    g_setmod_result = true;
    return result;
}

/*
 * Issue #526: a rigctl peer demodulates PCM-input scans, so each scan tune asks it for the demodulator and passband the
 * row runs. An am row (the AM monitor) asks for AM at the AM width in force -- its own or the configured one, the 6 kHz
 * default when none is set -- and an nfm row asks for FM at its own --nfm-bandwidth-hz, else at the configured NFM
 * width (issue #621). Each is a width (SetScanRowModulation(), which reads the peer's own passband first so the scan
 * can put it back): a peer that refuses fails the tune before the frequency moves, so the scanner takes its usual
 * row-tune failure path. An nfm row with neither asks for FM at -B through the same capturing call, best-effort, as -B
 * always was at a tune: a refusal still tunes. Without -B it asks for the peer's own passband as a plain request; a
 * digital row asks for FM at -B through the capturing call too (issue #621: on audio input the peer's FM passband is
 * what the row is heard through), best-effort as before.
 */
static void
test_rigctl_scan_rows_set_the_peer_demodulator(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->scanner_mode = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    opts->analog_am_bandwidth_hz = 8333;
    opts->analog_nfm_bandwidth_hz = 20000;
    opts->setmod_bw = 0;
    int moved = 0;

    /* An am row: AM at the width it runs, else the AM default. */
    assert(tune_rigctl_row(opts, state, 118300000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_calls == 1 && g_setmod_kind == DSD_ANALOG_DEMOD_AM && g_setmod_bw == 8333);
    assert(g_setmod_call == SETMOD_ROW);
    assert(g_last_setfreq_hz == 118300000 && opts->rtlsdr_center_freq == 118300000U);
    opts->analog_am_bandwidth_hz = 0;
    assert(tune_rigctl_row(opts, state, 121500000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_AM && g_setmod_bw == DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    /* A peer that cannot demodulate AM fails the row's tune, and the frequency never moves. */
    assert(tune_rigctl_row(opts, state, 119100000, false, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 0);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_AM && opts->rtlsdr_center_freq == 121500000U);

    /* An nfm row with its own width hands the peer that width as the FM passband, and fails the same way. */
    static dsd_scan_option_values row;
    DSD_MEMSET(&row, 0, sizeof row);
    row.present = DSD_SCAN_OPT_BANDWIDTH;
    row.channel_bw_hz = 12500;
    row.channel_bw_kind = DSD_ANALOG_DEMOD_FM;
    g_tuning_row_options = &row;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 12500;
    assert(tune_rigctl_row(opts, state, 154430000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 12500 && g_setmod_call == SETMOD_ROW);
    assert(tune_rigctl_row(opts, state, 155475000, false, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 0);

    /* Issue #621: an nfm row without one asks for the configured NFM width, as an am row asks for the configured AM
       width: the passband this client sets on the FM monitor the peer demodulates, read first so it can be put back
       (SetScanRowModulation()). A refusal fails the tune as the row's own width does. */
    g_tuning_row_options = NULL;
    opts->analog_nfm_bandwidth_hz = 20000;
    assert(tune_rigctl_row(opts, state, 155475000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 20000 && g_setmod_call == SETMOD_ROW);
    assert(tune_rigctl_row(opts, state, 155500000, false, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 0);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 20000 && g_setmod_call == SETMOD_ROW);

    /* Without a configured width, -B stands in: it is a passband this client sets on the FM monitor, so it goes
       through the same capturing call (a later return to the peer's own then sends the passband read, not 0), but it
       stays best-effort, as -B always was at a tune: a refusal still tunes. */
    opts->analog_nfm_bandwidth_hz = 0;
    opts->setmod_bw = 12500;
    assert(tune_rigctl_row(opts, state, 155525000, false, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 12500 && g_setmod_call == SETMOD_ROW);

    /* Neither: the peer's own passband, sent as a session request (an undo of what this client set, else nothing),
       and a refusal does not keep the row from tuning. */
    opts->setmod_bw = 0;
    assert(tune_rigctl_row(opts, state, 155550000, false, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 0 && g_setmod_call == SETMOD_SESSION);

    /* A digital row asks for FM at -B, best-effort, through the capturing call: on audio input -B is the passband the
       peer demodulates the row through, so the peer's own is read before it is overwritten (issue #621). */
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->frame_dmr = 1;
    opts->setmod_bw = 7000;
    assert(tune_rigctl_row(opts, state, 461000000, false, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 7000 && g_setmod_call == SETMOD_ROW);
    /* A row's width only means something on its own analog row. */
    g_tuning_row_options = &row;
    assert(tune_rigctl_row(opts, state, 461012500, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 7000 && g_setmod_call == SETMOD_ROW);
    g_tuning_row_options = NULL;
    /* Without -B a digital row asks for the peer's own passband as a plain request (an undo, or nothing). */
    opts->setmod_bw = 0;
    assert(tune_rigctl_row(opts, state, 461025000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 0 && g_setmod_call == SETMOD_SESSION);
    free(state);
    free(opts);
}

/*
 * Issue #526: a row that sets nothing of its own asks the peer for FM at -B best-effort, unless the peer is still on
 * the AM an am row put it on (CachedModulationKind()). A peer that then refuses FM would give the next row AM audio,
 * so that tune fails before the frequency moves, as a row's own refused request does, and the scanner takes its usual
 * row-tune failure path. Once the peer is back on FM, a refused passband tunes again.
 */
static void
test_rigctl_refused_return_from_am_fails_the_tune(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->scanner_mode = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    opts->setmod_bw = 0;
    g_peer_kind = DSD_ANALOG_DEMOD_FM;
    int moved = 0;

    assert(tune_rigctl_row(opts, state, 118300000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_peer_kind == DSD_ANALOG_DEMOD_AM);

    /* A digital row after it: the peer refuses FM, so the row is not tuned. */
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->frame_dmr = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    assert(tune_rigctl_row(opts, state, 461000000, false, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 0);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 0 && g_setmod_call == SETMOD_SESSION);
    assert(opts->rtlsdr_center_freq == 118300000U);
    /* ...nor an nfm row without a width of its own, and -B changes nothing: it is sent through the capturing call
       (issue #621), best-effort, and still fails the tune while the peer may be on AM. */
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->frame_dmr = 0;
    opts->setmod_bw = 12500;
    assert(tune_rigctl_row(opts, state, 155475000, false, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 0);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 12500 && g_setmod_call == SETMOD_ROW);

    /* Back on FM, a refused passband stays best-effort. */
    assert(tune_rigctl_row(opts, state, 155475000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_peer_kind == DSD_ANALOG_DEMOD_FM);
    assert(tune_rigctl_row(opts, state, 155500000, false, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(opts->rtlsdr_center_freq == 155500000U);

    /* A peer that may run either demodulator (a request for AM whose reply was lost) and refuses FM fails the tune the
       same way, digital row or nfm row, until it accepts FM again. */
    g_peer_kind = DSD_RIGCTL_KIND_UNKNOWN;
    assert(tune_rigctl_row(opts, state, 155525000, false, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 0);
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->frame_dmr = 1;
    assert(tune_rigctl_row(opts, state, 461000000, false, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 0);
    assert(opts->rtlsdr_center_freq == 155500000U);
    assert(tune_rigctl_row(opts, state, 461000000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_peer_kind == DSD_ANALOG_DEMOD_FM);
    free(state);
    free(opts);
}

/*
 * Issue #526: a rigctl tune that fails leaves the row on air where it was, so what its modulation request changed on
 * the peer is put back (RevertModulation(), with what CachedModulation() read before the request): an am row's AM
 * accepted before the peer refused its frequency would otherwise have the nfm row still on air heard through AM. A
 * refused row request asks for the same, since the own-passband read before it may have switched the peer. A tune that
 * lands puts nothing back.
 */
static void
test_rigctl_failed_tune_puts_back_the_peer_modulation(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->scanner_mode = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->setmod_bw = 0;
    g_peer_kind = DSD_ANALOG_DEMOD_FM;
    int moved = 0;

    /* An nfm row on air. */
    assert(tune_rigctl_row(opts, state, 155475000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_revert_calls == 0);

    /* An am row whose AM the peer takes and whose frequency it refuses: the peer goes back to FM. */
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    g_setfreq_result = false;
    assert(tune_rigctl_row(opts, state, 118300000, true, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 1);
    g_setfreq_result = true;
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_AM && g_setmod_call == SETMOD_ROW);
    assert(g_revert_calls == 1 && g_revert_kind == DSD_ANALOG_DEMOD_FM);
    assert(g_peer_kind == DSD_ANALOG_DEMOD_FM && opts->rtlsdr_center_freq == 155475000U);

    /* An am row whose width the peer refuses asks for the same, and the frequency never moves. */
    assert(tune_rigctl_row(opts, state, 118300000, false, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 0);
    assert(g_revert_calls == 1 && g_revert_kind == DSD_ANALOG_DEMOD_FM);

    /* A peer that cannot be put back fails the tune all the same. */
    g_setfreq_result = false;
    g_revert_result = false;
    assert(tune_rigctl_row(opts, state, 118300000, true, &moved) == DSD_TRUNK_TUNE_RESULT_FAILED && moved == 1);
    g_setfreq_result = true;
    g_revert_result = true;
    assert(g_revert_calls == 1 && g_peer_kind == DSD_ANALOG_DEMOD_AM);

    /* The am row that lands puts nothing back. */
    assert(tune_rigctl_row(opts, state, 118300000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_revert_calls == 0 && g_peer_kind == DSD_ANALOG_DEMOD_AM);
    free(state);
    free(opts);
}

/*
 * Issue #518: a live "this channel" width edit asks the peer for what the row on air runs now
 * (dsd_engine_scan_rigctl_apply_modulation()): the row's own passband, or once the row follows the default again the
 * configured NFM width, -B standing in while that is unset (issue #621). The row is the one whose scope is in force,
 * never a -Y tune staged since (one that failed leaves another row staged while this one stays on air). Unlike a
 * tune's best-effort -B, a refusal of any of these requests fails the edit, which then goes back rather than read as
 * applied while the peer keeps the row's passband -- though the peer is still on FM. With no peer, or on an input
 * whose audio the peer does not demodulate (an RTL-family, symbol or null input), there is nothing to ask.
 */
static void
test_rigctl_live_edit_apply_is_strict(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->scanner_mode = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->setmod_bw = 12500;
    g_peer_kind = DSD_ANALOG_DEMOD_FM;
    /* Static: the stubs hold these by address after this frame's statements run. */
    static dsd_scan_option_values on_air;
    DSD_MEMSET(&on_air, 0, sizeof on_air);
    on_air.present = DSD_SCAN_OPT_BANDWIDTH;
    on_air.channel_bw_hz = 16000;
    on_air.channel_bw_kind = DSD_ANALOG_DEMOD_FM;
    static dsd_scan_option_values staged;
    staged = on_air;
    staged.channel_bw_hz = 25000;
    g_scope_row_options = &on_air;
    g_tuning_row_options = &staged;
    g_setmod_result = true;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_setmod_call == SETMOD_ROW && g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 16000);
    g_setmod_result = false;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 0);
    /* Following the default again: -B standing in for the unset NFM width, sent through the capturing call (issue
       #621) and refused while the peer stays on FM, fails the edit all the same. */
    g_scope_row_options = NULL;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 0);
    assert(g_setmod_call == SETMOD_ROW && g_setmod_bw == 12500 && g_peer_kind == DSD_ANALOG_DEMOD_FM);
    g_setmod_result = true;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    /* Issue #621: with a configured NFM width, the default the row follows is that width. */
    opts->analog_nfm_bandwidth_hz = 20000;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_setmod_call == SETMOD_ROW && g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 20000);
    g_setmod_result = false;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 0);
    g_setmod_result = true;
    /* Neither: the peer's own passband, strictly too. */
    opts->analog_nfm_bandwidth_hz = 0;
    opts->setmod_bw = 0;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_setmod_call == SETMOD_SESSION && g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 0);
    opts->audio_in_type = AUDIO_IN_RTL;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == -1);
    /* Symbol and null inputs carry no audio the peer demodulates: nothing to ask either. */
    opts->audio_in_type = AUDIO_IN_SYMBOL_BIN;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == -1);
    opts->audio_in_type = AUDIO_IN_NULL;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == -1);
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 0;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == -1);
    assert(dsd_engine_scan_rigctl_apply_modulation(NULL, state) == -1);
    g_tuning_row_options = NULL;
    free(state);
    free(opts);
}

/*
 * Issue #526: once a scanner has left its rows, the rigctl peer goes back to what the restored settings ask for -- FM
 * at -B, the peer's own passband without it -- through RestoreScanModulation(), which first sends back each passband a
 * row changed, since no later tune outside a scan would undo an am row's AM. The restore is best-effort, and a session
 * without rigctl asks nothing.
 */
static void
test_rigctl_restore_after_a_scan(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->frame_dmr = 1;
    opts->setmod_bw = 0;
    g_setmod_calls = 0;
    g_setmod_result = false;
    dsd_engine_scan_rigctl_restore(opts, state);
    assert(g_setmod_calls == 1 && g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 0);
    assert(g_setmod_call == SETMOD_RESTORE && g_restore_session_passband == 0);
    /* A digital session's -B on audio input is a passband the peer is heard through (issue #621): the restore keeps the
       reading of the peer's own taken for it, so the session's later return sends that back rather than 0. */
    opts->setmod_bw = 12500;
    dsd_engine_scan_rigctl_restore(opts, state);
    assert(g_setmod_calls == 2 && g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 12500);
    assert(g_setmod_call == SETMOD_RESTORE && g_restore_session_passband == 1);
    g_setmod_result = true;

    /* Issue #621: a session on the FM monitor asks for the configured NFM width, a passband this client sets, so the
       restore keeps the peer's own passband read for that demodulator (a later clear sends it back, not 0); so does -B
       standing in for it. The peer's own passband is no passband this client sets. */
    opts->frame_dmr = 0;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 20000;
    dsd_engine_scan_rigctl_restore(opts, state);
    assert(g_setmod_calls == 3 && g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 20000);
    assert(g_setmod_call == SETMOD_RESTORE && g_restore_session_passband == 1);
    opts->analog_nfm_bandwidth_hz = 0;
    dsd_engine_scan_rigctl_restore(opts, state);
    assert(g_setmod_calls == 4 && g_setmod_bw == 12500 && g_restore_session_passband == 1);
    opts->setmod_bw = 0;
    dsd_engine_scan_rigctl_restore(opts, state);
    assert(g_setmod_calls == 5 && g_setmod_bw == 0 && g_restore_session_passband == 0);
    /* The AM monitor: its width, the 6 kHz default when none is set. */
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    dsd_engine_scan_rigctl_restore(opts, state);
    assert(g_setmod_calls == 6 && g_setmod_kind == DSD_ANALOG_DEMOD_AM);
    assert(g_setmod_bw == DSD_ANALOG_AM_WIDTH_DEFAULT_HZ && g_restore_session_passband == 1);
    /* On a radio input the peer only follows the frequency: FM at -B, whatever width is configured, and nothing is
       read or kept for it. */
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 12500;
    opts->setmod_bw = 7000;
    opts->audio_in_type = AUDIO_IN_RTL;
    dsd_engine_scan_rigctl_restore(opts, state);
    assert(g_setmod_calls == 7 && g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 7000);
    assert(g_restore_session_passband == 0);
    opts->audio_in_type = AUDIO_IN_PULSE;

    opts->use_rigctl = 0;
    dsd_engine_scan_rigctl_restore(opts, state);
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    dsd_engine_scan_rigctl_restore(opts, state);
    dsd_engine_scan_rigctl_restore(NULL, state);
    assert(g_setmod_calls == 7);
    /* Socket 0 is a socket. */
    opts->rigctl_sockfd = 0;
    dsd_engine_scan_rigctl_restore(opts, state);
    assert(g_setmod_calls == 8 && g_setmod_bw == 12500 && g_restore_session_passband == 1);
    free(state);
    free(opts);
}

/*
 * Issue #621: a session that starts on the analog monitor of audio input with a rigctl peer asks the peer for the width
 * it runs (dsd_engine_rigctl_ask_session_passband(), at start and on a rigctl reconnect): the configured NFM or AM
 * width, the AM default when none is set, through the capturing call. Best-effort: a refusal only says so. A session
 * without an explicit NFM width asks nothing at start (-B or the peer's own, as before), nor does one whose audio the
 * peer does not demodulate, nor one without a live peer.
 */
static void
test_rigctl_session_passband_asked_at_start(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    assert(opts);
    opts->audio_in_type = AUDIO_IN_TCP;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 12500;
    opts->setmod_bw = 7000;
    g_setmod_calls = 0;
    g_setmod_call = -1;
    g_setmod_result = true;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    assert(g_setmod_calls == 1 && g_setmod_call == SETMOD_ROW);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 12500);
    /* A refusal is said, and nothing else happens. */
    g_setmod_result = false;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    assert(g_setmod_calls == 2);
    g_setmod_result = true;
    /* The AM monitor asks for its width, the default included. */
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    assert(g_setmod_calls == 3 && g_setmod_call == SETMOD_ROW && g_setmod_kind == DSD_ANALOG_DEMOD_AM);
    assert(g_setmod_bw == DSD_ANALOG_AM_WIDTH_DEFAULT_HZ);
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;

    /* -B alone, or the peer's own: nothing, as before. */
    opts->analog_nfm_bandwidth_hz = 0;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    opts->setmod_bw = 0;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    assert(g_setmod_calls == 3);
    opts->analog_nfm_bandwidth_hz = 12500;
    /* A digital session. */
    opts->analog_only = 0;
    opts->frame_dmr = 1;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    opts->analog_only = 1;
    opts->frame_dmr = 0;
    /* Inputs whose audio the peer does not demodulate. */
    static const int other[] = {AUDIO_IN_RTL, AUDIO_IN_SYMBOL_BIN, AUDIO_IN_SYMBOL_FLT, AUDIO_IN_NULL};
    for (size_t i = 0; i < sizeof other / sizeof other[0]; i++) {
        opts->audio_in_type = (dsd_audio_in_type)other[i];
        dsd_engine_rigctl_ask_session_passband(opts, NULL);
    }
    opts->audio_in_type = AUDIO_IN_WAV;
    /* No live peer. */
    opts->use_rigctl = 0;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    dsd_engine_rigctl_ask_session_passband(NULL, NULL);
    assert(g_setmod_calls == 3);
    opts->rigctl_sockfd = 5;
    dsd_engine_rigctl_ask_session_passband(opts, NULL);
    assert(g_setmod_calls == 4 && g_setmod_bw == 12500);
    free(opts);
}

/*
 * Issue #621: a passband the session sets off a scan is marked as the session's (RigctlMarkSessionPassband()), so a
 * return to the peer's own spends the reading taken for it; a scan row's is not, and lasts the scan. A live edit asks
 * which it is with the state (dsd_channel_modes_rigctl_request_is_session(): the scan scope, and a typed -Y list on
 * top); the start and reconnect ask gets the state where the caller has one; a tune that sets a passband is a scan
 * row's by construction and asks nothing. The peer's own passband sets nothing, so nothing is marked. FOLLOW at -B on
 * audio input is captured too (issue #621): a live follow marks it as the scope says, and a tune asks with the state
 * the same way (test_rigctl_follow_tunes_mark_as_the_configuration_says()).
 */
static void
test_rigctl_session_requests_mark_the_record(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_TCP;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 12500;
    g_peer_kind = DSD_ANALOG_DEMOD_FM;
    g_setmod_result = true;
    g_scope_row_options = NULL;
    g_tuning_row_options = NULL;

    /* A live edit off a scan: the session's, marked, with the state asked about. */
    g_session_request = 1;
    g_mark_calls = 0;
    g_session_request_asked = 0;
    g_session_request_state = NULL;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_setmod_call == SETMOD_ROW && g_setmod_bw == 12500);
    assert(g_session_request_asked == 1 && g_session_request_state == state);
    assert(g_mark_calls == 1 && g_mark_kind == DSD_ANALOG_DEMOD_FM);
    /* ...refused or not: the reading taken for it is the session's either way. */
    g_setmod_result = false;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 0);
    assert(g_mark_calls == 2);
    g_setmod_result = true;
    /* -B standing in is a passband this client sets too; the AM monitor's default as well. */
    opts->analog_nfm_bandwidth_hz = 0;
    opts->setmod_bw = 7000;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_setmod_bw == 7000 && g_mark_calls == 3);
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_mark_calls == 4 && g_mark_kind == DSD_ANALOG_DEMOD_AM);
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    /* The peer's own passband sets nothing. */
    opts->setmod_bw = 0;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_setmod_call == SETMOD_SESSION && g_mark_calls == 4);
    /* During a scan: the scan row's, not marked. */
    opts->analog_nfm_bandwidth_hz = 12500;
    g_session_request = 0;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_setmod_call == SETMOD_ROW && g_mark_calls == 4);

    /* The start and reconnect ask, with the state where the caller has one: marked when the session's. */
    g_session_request = 1;
    g_session_request_asked = 0;
    g_session_request_state = NULL;
    dsd_engine_rigctl_ask_session_passband(opts, state);
    assert(g_setmod_call == SETMOD_ROW && g_session_request_asked == 1 && g_session_request_state == state);
    assert(g_mark_calls == 5);
    g_session_request = 0;
    dsd_engine_rigctl_ask_session_passband(opts, state);
    assert(g_mark_calls == 5);

    /* A scan tune that sets a passband: a scan row's, whatever the scope says, and the scope is not asked. */
    g_session_request = 1;
    g_session_request_asked = 0;
    g_session_request_state = NULL;
    int moved = 0;
    assert(tune_rigctl_row(opts, state, 155475000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_call == SETMOD_ROW && g_mark_calls == 5 && g_session_request_asked == 0);

    /* A digital session follows with FM at -B: on audio input that is the passband the peer is heard through, so it
       is captured and, off a scan, marked the session's. */
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->frame_dmr = 1;
    opts->setmod_bw = 7000;
    assert(dsd_engine_scan_rigctl_apply_modulation(opts, state) == 1);
    assert(g_setmod_call == SETMOD_ROW && g_mark_calls == 6);
    g_session_request = 0;
    g_session_request_asked = 0;
    g_session_request_state = NULL;
    free(state);
    free(opts);
}

/*
 * Issue #621: a tune that follows with -B on audio input is captured and, like the start and reconnect ask, asks the
 * scope with the state and the configuration on top: a trunk grant on a plain session is the session's and marked;
 * with a trunk scan or a typed -Y list configured it is a row's, even before the typed list's first row enters its
 * scope (dsd_channel_modes_present()), while an untyped list's request is the session's. Without -B the peer's own
 * passband is a plain request, nothing captured and nothing marked.
 */
static void
test_rigctl_follow_tunes_mark_as_the_configuration_says(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_TCP;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->frame_dmr = 1;
    opts->setmod_bw = 7000;
    g_peer_kind = DSD_ANALOG_DEMOD_FM;
    g_setmod_result = true;
    g_scope_row_options = NULL;
    g_tuning_row_options = NULL;
    g_mark_calls = 0;
    int moved = 0;

    g_session_request = 1;
    g_session_request_asked = 0;
    g_session_request_state = NULL;
    assert(tune_rigctl_row(opts, state, 461000000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_call == SETMOD_ROW && g_setmod_bw == 7000);
    assert(g_session_request_asked == 1 && g_session_request_state == state && g_mark_calls == 1);
    g_session_request = 0;
    assert(tune_rigctl_row(opts, state, 461012500, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_call == SETMOD_ROW && g_mark_calls == 1);
    /* A typed -Y list configured before its first row's scope is entered (the scope says the session's): a scan's. */
    g_session_request = 1;
    opts->scanner_mode = 1;
    g_channel_modes_present = 1;
    assert(tune_rigctl_row(opts, state, 461025000, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_call == SETMOD_ROW && g_mark_calls == 1);
    /* The start and reconnect ask on the FM monitor with a configured width, the same way: a typed list's is a
       scan's, an untyped list's (no modes) the session's, as every legacy-leg request. */
    opts->frame_dmr = 0;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 12500;
    g_session_request_state = NULL;
    dsd_engine_rigctl_ask_session_passband(opts, state);
    assert(g_setmod_call == SETMOD_ROW && g_mark_calls == 1);
    assert(g_session_request_state == state);
    g_channel_modes_present = 0;
    dsd_engine_rigctl_ask_session_passband(opts, state);
    assert(g_mark_calls == 2);
    opts->scanner_mode = 0;
    /* Without -B a digital tune asks for the peer's own passband: a plain request, nothing captured or marked. */
    opts->frame_dmr = 1;
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    opts->setmod_bw = 0;
    assert(tune_rigctl_row(opts, state, 461037500, true, &moved) == DSD_TRUNK_TUNE_RESULT_OK && moved == 1);
    assert(g_setmod_call == SETMOD_SESSION && g_setmod_bw == 0 && g_mark_calls == 2);
    g_session_request = 0;
    g_session_request_asked = 0;
    g_session_request_state = NULL;
    free(state);
    free(opts);
}

#ifdef USE_RADIO
/*
 * Issue #526: on an RTL-family input DSD-neo demodulates the I/Q itself, and a rigctl peer beside it only follows the
 * frequency. An am row, or an nfm row with its own width, therefore asks the peer for FM at -B, best-effort, as every
 * tune did before: a peer that refuses AM or a passband never fails a row DSD-neo can receive.
 */
static void
test_rigctl_on_rtl_input_follows_the_frequency_only(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    assert(opts && state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 5;
    opts->scanner_mode = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_AM;
    opts->analog_am_bandwidth_hz = 8333;
    opts->setmod_bw = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    int tuned = 0;

    g_setmod_calls = 0;
    g_setmod_result = false;
    const int setfreq_before = g_setfreq_calls;
    assert(tune_scan_row(opts, state, 118300000, 0, &tuned) == DSD_TRUNK_TUNE_RESULT_OK && tuned == 1);
    assert(g_setmod_calls == 1 && g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 0);
    assert(g_setmod_call == SETMOD_SESSION);
    assert(g_setfreq_calls == setfreq_before + 1);
    assert(g_rtl_analog_prepared.kind == DSD_ANALOG_DEMOD_AM && g_rtl_analog_prepared.width_hz == 8333);

    /* A peer an earlier audio-input scan left on AM, or on a demodulator not known, is never heard here: its refusal
       of FM still tunes both the peer's frequency and the RTL front end. */
    const int peer_kinds[] = {DSD_ANALOG_DEMOD_AM, DSD_RIGCTL_KIND_UNKNOWN};
    for (size_t i = 0; i < sizeof peer_kinds / sizeof peer_kinds[0]; i++) {
        g_peer_kind = peer_kinds[i];
        const int setfreq_at = g_setfreq_calls;
        assert(tune_scan_row(opts, state, 119100000, 0, &tuned) == DSD_TRUNK_TUNE_RESULT_OK && tuned == 1);
        assert(g_setfreq_calls == setfreq_at + 1 && g_setmod_kind == DSD_ANALOG_DEMOD_FM);
        assert(g_peer_kind == peer_kinds[i]);
    }
    g_peer_kind = DSD_ANALOG_DEMOD_FM;

    static dsd_scan_option_values row;
    DSD_MEMSET(&row, 0, sizeof row);
    row.present = DSD_SCAN_OPT_BANDWIDTH;
    row.channel_bw_hz = 12500;
    row.channel_bw_kind = DSD_ANALOG_DEMOD_FM;
    g_tuning_row_options = &row;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 12500;
    opts->setmod_bw = 7000;
    assert(tune_scan_row(opts, state, 154430000, 0, &tuned) == DSD_TRUNK_TUNE_RESULT_OK && tuned == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 7000 && g_setmod_call == SETMOD_SESSION);
    /* ...nor does a configured NFM width (issue #621): it is the I/Q channel filter here, never the peer's passband. */
    g_tuning_row_options = NULL;
    assert(tune_scan_row(opts, state, 154455000, 0, &tuned) == DSD_TRUNK_TUNE_RESULT_OK && tuned == 1);
    assert(g_setmod_kind == DSD_ANALOG_DEMOD_FM && g_setmod_bw == 7000 && g_setmod_call == SETMOD_SESSION);
    g_setmod_result = true;
    rtl_stream_clear_pending_retune_profile();
    free(state);
    free(opts);
}
#endif

/* The received identity across the engine's trunk tuning (dsd_engine_rxid_trunk_tune()), made off the decoder
   thread. */
static void
check_rxid_watchdog_tunes(dsd_opts* opts, dsd_state* state) {
    /* The received identity across a trunk follow: the voice channel belongs to the control channel's system, so the
       record keeps the system and drops the carrier's access code, in both directions. The P25 watchdog's tick runs
       these tunes on its own thread, not the decoder thread, where an accepted one only requests the drop, which the
       decoder thread applies (dsd_rxid_apply_trunk_tune()). A refused tune leaves the receiver, and the record, where
       they were. */
    const uint32_t rxid_system = DSD_RXID_P25_WACN | DSD_RXID_P25_SYSID | DSD_RXID_P25_SITE;
    dsd_engine_set_decoder_thread(0);
    g_tick_guard_held = 1;
    g_tick_guard_enters = 0U;
    dsd_rxid_reset(state);
    dsd_rxid_note_p25_network(state, 0xBEE00U, 0x1A3U);
    dsd_rxid_note_p25_site(state, 0x1A3U, 2U, 3U);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x293U);
    opts->trunk_is_tuned = 0;
    g_setfreq_result = false;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 851000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(state->rx_id_trunk_tune_pending == 0U);
    dsd_rxid_apply_trunk_tune(state);
    assert(state->rx_id.valid == (rxid_system | DSD_RXID_ACCESS) && state->rx_id.access == 0x293U);
    g_setfreq_result = true;
    const dsd_received_identity before_follow = state->rx_id;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rx_id.valid == before_follow.valid && state->rx_id.fresh == before_follow.fresh
           && state->rx_id.epoch == before_follow.epoch && state->rx_id.access == 0x293U);
    assert(state->rx_id_trunk_tune_pending == 1U);
    dsd_rxid_apply_trunk_tune(state);
    assert(state->rx_id.valid == rxid_system && state->rx_id.p25_wacn == 0xBEE00U && state->rx_id.p25_site == 3U);
    assert(state->rx_id_trunk_tune_pending == 0U);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x293U);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 851000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rx_id_trunk_tune_pending == 1U && state->rx_id.access == 0x293U);
    dsd_rxid_apply_trunk_tune(state);
    assert(state->rx_id.valid == rxid_system && state->rx_id.family == (uint8_t)DSD_RXID_FAMILY_P25);
    opts->trunk_is_tuned = 0;

    /* The watchdog's return to the control channel (the return-to-CC hook): a refused one keeps the voice channel's
       access code, an accepted one drops it once the decoder applies it, and writes nothing of the record itself. */
    opts->trunk_enable = 1;
    state->p25_cc_freq = 851000000;
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x293U);
    opts->trunk_is_tuned = 1;
    g_setfreq_result = false;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    dsd_rxid_apply_trunk_tune(state);
    assert(state->rx_id.valid == (rxid_system | DSD_RXID_ACCESS) && state->rx_id.access == 0x293U);
    g_setfreq_result = true;
    const dsd_received_identity before_return = state->rx_id;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rx_id.valid == before_return.valid && state->rx_id.fresh == before_return.fresh
           && state->rx_id.epoch == before_return.epoch && state->rx_id.access == 0x293U);
    dsd_rxid_apply_trunk_tune(state);
    assert(state->rx_id.valid == rxid_system && state->rx_id.p25_sysid == 0x1A3U);
    assert(g_tick_guard_enters == 0U);
    g_tick_guard_held = 0;
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
    dsd_engine_set_decoder_thread(1);
}

/* A trunk follow, a control-channel tune (a hunt's probe, a settle, a protocol's own return) and a return to the
   control channel are carrier departures that run no carrier boundary: each closes the recordings no call owns once
   the tuner took it (issue #809 B4); the return closes them again after its release ended the voice channel's calls. A
   refused tune moved nothing, a tune to the frequency the receiver is on (a grant on a DMR composite control channel)
   moves nothing, and a return that retunes nothing (no control channel known) leaves the receiver where it is: none
   closes anything. On an RTL stream the receiver is where the stream last applied, not where a timed-out tune's
   target, already in rtlsdr_center_freq, says. */
static void
check_departures_close_orphaned_recordings(dsd_opts* opts, dsd_state* state) {
    g_orphan_flush_calls = 0;
    opts->trunk_is_tuned = 0;
    opts->rtlsdr_center_freq = 851000000U;
    g_setfreq_result = false;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853037500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(g_orphan_flush_calls == 0);
    g_setfreq_result = true;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853037500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_orphan_flush_calls == 1 && opts->rtlsdr_center_freq == 853037500U);
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853037500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_orphan_flush_calls == 1);

    g_setfreq_result = false;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 851062500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(g_orphan_flush_calls == 1);
    g_setfreq_result = true;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 851062500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_orphan_flush_calls == 2);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 851062500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_orphan_flush_calls == 2);

    opts->trunk_enable = 1;
    state->p25_cc_freq = 851000000;
    opts->rtlsdr_center_freq = 853037500U;
    opts->trunk_is_tuned = 1;
    g_setfreq_result = false;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(g_orphan_flush_calls == 2);
    g_setfreq_result = true;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_orphan_flush_calls == 4 && opts->trunk_is_tuned == 0);

    const long int cc = state->p25_cc_freq;
    const long int trunk_cc = state->trunk_cc_freq;
    state->p25_cc_freq = 0;
    state->trunk_cc_freq = 0;
    opts->trunk_is_tuned = 1;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_orphan_flush_calls == 4 && opts->trunk_is_tuned == 0);
    state->p25_cc_freq = cc;
    state->trunk_cc_freq = trunk_cc;
#ifdef USE_RADIO
    /* A timed-out RTL tune named its target in rtlsdr_center_freq and then failed: the radio is still where the stream
       last applied, so a tune to that target moves it and closes what it holds. Once it lands there, it does not. */
    const int use_rigctl = opts->use_rigctl;
    const int audio_in_type = opts->audio_in_type;
    RtlSdrContext* const rtl_ctx = state->rtl_ctx;
    opts->use_rigctl = 0;
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    opts->rtlsdr_center_freq = 853062500U;
    g_rtl_last_applied_freq = 851000000U;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853062500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_orphan_flush_calls == 5);
    g_rtl_last_applied_freq = 853062500U;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853062500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_orphan_flush_calls == 5);
    g_rtl_last_applied_freq = 0U;
    rtl_stream_clear_pending_retune_profile();
    state->rtl_ctx = rtl_ctx;
    opts->audio_in_type = audio_in_type;
    opts->use_rigctl = use_rigctl;
#endif
    (void)dsd_frame_sync_apply_off_thread_tunes(opts, state);
}

/* The decoder thread's own retunes between frames (a frame sync release, a tick, the no-carrier pass, a command) drop
   the code at once, under the guard: its own hold, or one taken for the drop and left after it. Nothing it publishes
   next shows the carrier left's code, and the next carrier's code is its first, not a change. Runs on the record
   check_rxid_watchdog_tunes() leaves: the system without an access code, trunking on. */
static void
check_rxid_decoder_tunes(dsd_opts* opts, dsd_state* state) {
    const uint32_t rxid_system = DSD_RXID_P25_WACN | DSD_RXID_P25_SYSID | DSD_RXID_P25_SITE;
    dsd_engine_set_decoder_thread(1);
    g_tick_guard_held = 0;
    g_tick_guard_enters = 0U;
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x293U);
    const uint32_t epoch_before_decoder_tunes = state->rx_id.epoch;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rx_id_trunk_tune_pending == 0U && state->rx_id.valid == rxid_system);
    assert(g_tick_guard_enters == 1U && !g_tick_guard_held);
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x5A5U);
    g_tick_guard_held = 1;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rx_id_trunk_tune_pending == 0U && state->rx_id.valid == rxid_system);
    assert(g_tick_guard_enters == 1U && g_tick_guard_held);
    g_tick_guard_held = 0;
    dsd_rxid_note_access(state, DSD_RXID_FAMILY_P25, (uint8_t)DSD_ACCESS_CODE_NAC, 0x2F0U);
    assert(state->rx_id.valid == (rxid_system | DSD_RXID_ACCESS) && state->rx_id.access == 0x2F0U);
    assert(state->rx_id.epoch == epoch_before_decoder_tunes);
    dsd_engine_set_decoder_thread(1);
    opts->trunk_enable = 0;
    state->p25_cc_freq = 0;
    opts->trunk_is_tuned = 0;
}

/* The DMR RAS evidence is the carrier's: an accepted trunk tune resets it (dmr_ras_reset()) where its drop is applied.
   The decoder thread's own tunes, a voice channel grant and a control channel return or hunt probe, reset it at once,
   and one requested inside a frame dispatch resets it there. One the P25 watchdog makes on its thread writes nothing
   of it: the evidence and the part wait, with the drop, for the decoder thread, whose application resets them
   (ENGINE_PROTOCOL_DISPATCH before a frame, ENGINE_COLD_START_HUNT after the synced frame's ticks, ENGINE_TRUNK_SCAN
   at an advance). A refused tune resets nothing. Each case runs with one signature (which must not confirm with one
   more after the tune) and with a confirmation (whose part goes). */
static void
check_rxid_tunes_reset_dmr_ras(dsd_opts* opts, dsd_state* state) {
    opts->trunk_enable = 1;
    for (int confirmed = 0; confirmed <= 1; confirmed++) {
        for (int kind = 0; kind < 6; kind++) {
            dsd_rxid_reset(state);
            dmr_ras_reset(state);
            dsd_rxid_note_access(state, DSD_RXID_FAMILY_DMR, (uint8_t)DSD_ACCESS_CODE_COLOR_CODE, 1U);
            dmr_ras_note_signature(state);
            if (confirmed) {
                dmr_ras_note_signature(state);
                assert(dmr_ras_confirmed(state) && (state->rx_id.valid & DSD_RXID_DMR_RAS) != 0U);
            }
            opts->trunk_is_tuned = 0;
            g_setfreq_result = true;
            g_tick_guard_held = 0;
            state->frame_dispatch_active = 0;
            switch (kind) {
                case 0: /* a grant the decoder thread follows */
                    dsd_engine_set_decoder_thread(1);
                    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U)
                           == DSD_TRUNK_TUNE_RESULT_OK);
                    break;
                case 1: /* a control channel hunt probe on the decoder thread */
                    dsd_engine_set_decoder_thread(1);
                    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 851000000, 0, 0U)
                           == DSD_TRUNK_TUNE_RESULT_OK);
                    break;
                case 2: /* the watchdog's grant: the decoder thread applies it later */
                case 3: /* the watchdog's return to the control channel */
                    dsd_engine_set_decoder_thread(0);
                    g_tick_guard_held = 1;
                    if (kind == 2) {
                        assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U)
                               == DSD_TRUNK_TUNE_RESULT_OK);
                    } else {
                        assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 851000000, 0, 0U)
                               == DSD_TRUNK_TUNE_RESULT_OK);
                    }
                    assert(state->rx_id_trunk_tune_pending == 1U);
                    break;
                case 4: /* a tune a frame's handler makes off the marked decoder thread, inside the dispatch */
                    dsd_engine_set_decoder_thread(0);
                    g_tick_guard_held = 1;
                    state->frame_dispatch_active = 1;
                    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U)
                           == DSD_TRUNK_TUNE_RESULT_OK);
                    assert(state->rx_id_trunk_tune_pending == 0U);
                    state->frame_dispatch_active = 0;
                    break;
                default: /* a refused tune */
                    dsd_engine_set_decoder_thread(1);
                    g_setfreq_result = false;
                    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U)
                           == DSD_TRUNK_TUNE_RESULT_FAILED);
                    g_setfreq_result = true;
                    break;
            }
            g_tick_guard_held = 0;
            dsd_engine_set_decoder_thread(1);
            if (kind == 2 || kind == 3 || kind == 5) {
                /* The watchdog's tunes wait for the decoder thread; a refused one changes nothing. */
                assert(state->dmr_ras_signatures == (confirmed ? 2U : 1U));
                assert(((state->rx_id.valid & DSD_RXID_DMR_RAS) != 0U) == (confirmed != 0));
                continue;
            }
            assert(!dmr_ras_confirmed(state) && (state->rx_id.valid & DSD_RXID_DMR_RAS) == 0U);
            dmr_ras_note_signature(state);
            assert(!dmr_ras_confirmed(state) && (state->rx_id.valid & DSD_RXID_DMR_RAS) == 0U);
        }
    }
    dsd_rxid_reset(state);
    dmr_ras_reset(state);
    opts->trunk_enable = 0;
    opts->trunk_is_tuned = 0;
}

/* What a tune that left a carrier forgets of the DMR calls' decryption, and the hold on their voice
   (dmr_forget_call_decryption(), dmr_forget_call_privacy(), dmr_enc_class_hold()), is the decoder thread's to write:
   it reads and writes them in its frames and in the no-carrier pass, which runs outside the P25 SM tick guard. The P25
   watchdog's tunes, a grant and a return to the control channel, run on its own thread and only ask for it
   (dsd_state::dmr_leave_pending), which the decoder thread applies before its next frame
   (dsd_engine_apply_dmr_leave()). The decoder thread's own tunes forget at once, as before. */
static void
seed_left_dmr_call(dsd_state* state) {
    state->dmr_so = 0x40;
    state->dmr_soR = 0x40;
    state->dmr_fid = 0x10;
    state->dmr_fidR = 0x10;
    state->dmr_enc_class_held[0] = 0U;
    state->dmr_enc_class_held[1] = 0U;
}

static void
check_dmr_leave_waits_for_the_decoder(dsd_opts* opts, dsd_state* state) {
    opts->trunk_enable = 1;
    for (int kind = 0; kind < 3; kind++) {
        opts->trunk_is_tuned = kind == 1 ? 1 : 0;
        state->p25_cc_freq = 851000000;
        state->trunk_cc_freq = 851000000;
        state->p25_vc_freq[0] = 853000000;
        opts->rtlsdr_center_freq = kind == 1 ? 853000000U : 851000000U;
        opts->rigctl_sent_freq_hz = opts->rtlsdr_center_freq;
        state->dmr_leave_pending = 0U;
        seed_left_dmr_call(state);
        g_setfreq_result = true;
        state->frame_dispatch_active = 0;
        if (kind < 2) {
            dsd_engine_set_decoder_thread(0);
            g_tick_guard_held = 1;
        }
        if (kind == 1) {
            /* the watchdog's return to the control channel: the release forgets the left calls' privacy */
            assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        } else {
            /* a grant: the watchdog's (0), then the decoder thread's own (2) */
            assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        }
        g_tick_guard_held = 0;
        dsd_engine_set_decoder_thread(1);
        if (kind < 2) {
            if (state->dmr_so != 0x40 || state->dmr_enc_class_held[0] != 0U || state->dmr_leave_pending == 0U) {
                DSD_FPRINTF(stderr,
                            "the watchdog's %s wrote the DMR calls' decryption on its own thread (SO %u, held %u, "
                            "pending %u)\n",
                            kind == 1 ? "return" : "grant", (unsigned)state->dmr_so,
                            (unsigned)state->dmr_enc_class_held[0], (unsigned)state->dmr_leave_pending);
            }
            assert(state->dmr_so == 0x40 && state->dmr_soR == 0x40);
            assert(state->dmr_enc_class_held[0] == 0U && state->dmr_enc_class_held[1] == 0U);
            assert(state->dmr_leave_pending != 0U);
            /* The decoder thread's next frame applies it. */
            assert(dsd_engine_apply_dmr_leave(state) == 1);
            assert(state->dmr_leave_pending == 0U);
            assert(dsd_engine_apply_dmr_leave(state) == 0);
        } else {
            assert(state->dmr_leave_pending == 0U);
        }
        assert(state->dmr_so == 0 && state->dmr_soR == 0);
        assert(state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
        /* The release forgets the FID too; a grant's leave keeps it for the left calls' rows. */
        assert(kind == 1 ? state->dmr_fid == 0 : state->dmr_fid == 0x10);
    }
    state->dmr_enc_class_held[0] = state->dmr_enc_class_held[1] = 0U;
    opts->trunk_enable = 0;
    opts->trunk_is_tuned = 0;
}

#ifdef USE_RADIO
/* Issue #834: an RTL tune still in flight (the controller's bounded wait ran out) has not moved the receiver yet, and
   may never: a probe that then fails leaves it on the carrier, whose DMR calls keep their decryption and play on. The
   DMR leave waits for the request: it is applied once the request lands, and never when it fails. A grant's tune and a
   control-channel tune alike. */
static void
check_dmr_leave_waits_for_a_pending_tune(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    g_rtl_last_applied_freq = 851000000U;
    opts->rtlsdr_center_freq = 851000000U;
    for (int lands = 0; lands < 2; lands++) {
        for (int cc = 0; cc < 2; cc++) {
            seed_left_dmr_call(state);
            const uint64_t id = dsd_trunk_tuning_request_begin();
            const dsd_trunk_tune_result result =
                cc ? dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 0, id)
                   : dsd_engine_trunk_tune_to_freq_request(opts, state, 853025000, 0, id);
            assert(result == DSD_TRUNK_TUNE_RESULT_PENDING);
            (void)dsd_engine_apply_dmr_leave(state);
            if (state->dmr_so != 0x40 || state->dmr_enc_class_held[0] != 0U) {
                DSD_FPRINTF(stderr, "a %s tune still in flight left the DMR calls' carrier (SO %u, held %u)\n",
                            cc ? "control-channel" : "grant's", (unsigned)state->dmr_so,
                            (unsigned)state->dmr_enc_class_held[0]);
            }
            assert(state->dmr_so == 0x40 && state->dmr_enc_class_held[0] == 0U);
            dsd_trunk_tuning_request_complete(id, lands ? DSD_TRUNK_TUNE_RESULT_OK : DSD_TRUNK_TUNE_RESULT_FAILED);
            (void)dsd_engine_apply_dmr_leave(state);
            if (lands) {
                /* Landed: the receiver left the carrier. */
                assert(state->dmr_so == 0 && state->dmr_enc_class_held[0] == 1U && state->dmr_enc_class_held[1] == 1U);
            } else {
                /* Failed: still on the carrier, nothing left behind. */
                assert(state->dmr_so == 0x40 && state->dmr_enc_class_held[0] == 0U);
            }
            assert(dsd_engine_apply_dmr_leave(state) == 0);
        }
    }
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_last_applied_freq = 0U;
    state->dmr_enc_class_held[0] = state->dmr_enc_class_held[1] = 0U;
}
#endif

/* An Auto (-fa) trunked session on rigctl that no protocol has proven yet: P25 presumes the control channel. */
static void
auto_probe_session(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->trunk_enable = 1;
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 1;
    opts->frame_p25p1 = opts->frame_p25p2 = opts->frame_dmr = opts->frame_nxdn48 = opts->frame_nxdn96 = 1;
    opts->frame_dpmr = opts->frame_provoice = opts->frame_dstar = opts->frame_x2tdma = opts->frame_ysf = 1;
    opts->frame_m17 = 1;
    state->ea_mode = -1;
    state->p25_cc_is_tdma = 2; // no P25 control channel seen
    state->p25_p2_active_slot = -1;
    // Before the probe: noise NXDN syncs, and the frame-sync hunt on 2400/4 forced the GFSK chain.
    state->synctype = DSD_SYNC_NXDN_POS;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->rf_mod = 2;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    state->sps_hunt_counter = 17;
    g_setfreq_result = true;
    g_p25_hunt_in_flight = 1; // the P25 startup hunt's probe
}

/*
 * The P25-driven startup and recovery probes choose the P25 chain from what proves the session P25 -- a P25 owner, or
 * the startup presumption of a set that decodes P25 -- never from raw sync history or a GFSK modulation the frame-sync
 * hunt forced: under Auto a dead frequency yields noise NXDN syncs, and the hunt forces rf_mod 2 on 2400/4 and 9600/2.
 */
static void
test_p25_probe_chain_from_validated_evidence(dsd_opts* opts, dsd_state* state) {
    auto_probe_session(opts, state);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 451000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4); // the startup probe lands on the P25 rate
    assert(state->sps_hunt_counter == 0);

    // Recovery under a validated P25 owner: raw DMR sync and the hunt's GFSK do not decide either.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_9600_2;
    state->p25_cc_is_tdma = 1; // a Phase 2 control channel
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, 8, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    assert(state->sps_hunt_counter == 0);

    // Another validated owner keeps its own chain: NXDN control named it.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_NXDN;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 453000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4);
    assert(state->sps_hunt_counter == 17);

    // The presumption is the P25 hunt's, not every tune's: with no P25 probe in flight (an IDAS Type-D busy-repeater
    // tune under Auto -T, before its SCCH run confirmed NXDN) the engine's return to the control channel keeps the NXDN
    // chain.
    auto_probe_session(opts, state);
    g_p25_hunt_in_flight = 0;
    state->p25_cc_freq = 451000000;
    opts->trunk_is_tuned = 1;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4);
    assert(state->sps_hunt_counter == 17);
    assert(state->rf_mod == 2);
    auto_probe_session(opts, state);
    g_p25_hunt_in_flight = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 451000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4);
    assert(state->sps_hunt_counter == 17);

    // A selected EDACS session (-fh -fa) presumes nothing: its own GFSK chain stays.
    auto_probe_session(opts, state);
    state->ea_mode = 0;
    state->synctype = state->lastsynctype = DSD_SYNC_EDACS_POS;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_9600_2;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 854000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_9600_2);

    // TETRA's sync is decided before the P25 presumption: no frame set runs TETRA beside P25 (the TETRA preset turns P25
    // off, every other selector turns TETRA off), and a TETRA sync can only come from the TETRA decoder, so this order
    // costs a P25 session nothing and keeps TETRA's pi/4-DQPSK chain whatever the frame flags say.
    auto_probe_session(opts, state);
    opts->frame_tetra = 1;
    state->synctype = DSD_SYNC_TETRA_SB_POS;
    state->lastsynctype = DSD_SYNC_TETRA_NDB_NEG;
    state->rf_mod = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_18000_4;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 380012500, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_18000_4);
    assert(state->sps_hunt_counter == 17);

#ifdef USE_RADIO
    // On an RTL front end the startup probe queues the P25 C4FM chain at 4800 sym/s, not the GFSK one.
    auto_probe_session(opts, state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 2400;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_6K25;
    g_rtl_pending_active = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 455000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
#endif
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
}

/*
 * A control-channel tune carries the rate its caller picked for its destination (dsd_trunk_tuning_p25_cc_phase_push()),
 * whatever the stored type says: the SPS profile, the decoder's samples per symbol and the RTL chain all follow it. On
 * rigctl or PCM input a picked probe times the decoder itself, also before any control channel is known, so frame sync
 * enters its next search at the picked rate rather than the voice channel's. Without a pick the stored type decides.
 */
static void
test_picked_cc_tune_carries_its_rate(dsd_opts* opts, dsd_state* state) {
    // A probe at 4800 with the stored type TDMA and no control channel known yet, on a rigctl peer feeding PCM.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_is_tdma = 1;
    state->p25_cc_freq = 0;
    state->samplesPerSymbol = 4; // what the 6000 sym/s voice channel left
    state->symbolCenter = 1;
    state->symbol_timing_symbol_rate_hz = 6000;
    const int sps_4800 = dsd_opts_compute_sps_rate(opts, 4800, dsd_opts_current_input_timing_rate(opts));
    int outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_FDMA);
    assert(dsd_engine_cc_tune_is_tdma(state) == 0);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, sps_4800, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
    assert(state->samplesPerSymbol == sps_4800);
    assert(state->symbol_timing_symbol_rate_hz == 4800); // the picked rate is recorded (issue #1027)
    assert(state->symbolCenter == dsd_opts_symbol_center(sps_4800));
    assert(state->p25_cc_freq == 0);
    assert(dsd_engine_cc_tune_is_tdma(state) == 1); // outside the tune the stored type again

    // The return after a call carries its pick through the nested tune and the return's own timing.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->p25_cc_is_tdma = 1;
    state->p25_cc_freq = 452000000;
    opts->trunk_is_tuned = 1;
    state->symbol_timing_symbol_rate_hz = 6000;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_FDMA);
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
    assert(state->samplesPerSymbol == sps_4800);
    assert(state->symbol_timing_symbol_rate_hz == 4800);

    // No pick: the stored TDMA type decides, as before.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->p25_cc_is_tdma = 1;
    state->p25_cc_freq = 452000000;
    opts->trunk_is_tuned = 1;
    state->symbol_timing_symbol_rate_hz = 4800;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    assert(state->samplesPerSymbol == dsd_opts_compute_sps_rate(opts, 6000, dsd_opts_current_input_timing_rate(opts)));
    assert(state->symbol_timing_symbol_rate_hz == 6000);

    // A parked trunk-scan target's own machine hunting in place is timed for its pick like any probe.
    auto_probe_session(opts, state);
    opts->trunk_scan_enabled = 1;
    g_trunk_scan_target_count = 1;
    g_trunk_scan_active_p25_class = 1; // a parked P25 trunk target
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_is_tdma = 1;
    state->samplesPerSymbol = 4;
    state->symbol_timing_symbol_rate_hz = 6000;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_FDMA);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, sps_4800, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->samplesPerSymbol == sps_4800);
    assert(state->symbol_timing_symbol_rate_hz == 4800);
    opts->trunk_scan_enabled = 0;
    g_trunk_scan_target_count = 0;
    g_trunk_scan_active_p25_class = 0;

    // A return before any P25 control channel is established goes to the alias at the rate picked for it: the nested
    // tune carries its samples per symbol and the decoder is timed for it. Without a pick the alias-only return stays
    // profile-neutral.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->p25_cc_is_tdma = 1;
    state->p25_cc_freq = 0;
    state->trunk_cc_freq = 452000000;
    state->samplesPerSymbol = 4;
    state->symbol_timing_symbol_rate_hz = 6000;
    opts->trunk_is_tuned = 1;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_FDMA);
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->samplesPerSymbol == sps_4800);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
    assert(state->symbol_timing_symbol_rate_hz == 4800);
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_freq = 0;
    state->trunk_cc_freq = 452000000;
    state->samplesPerSymbol = 4;
    state->symbol_timing_symbol_rate_hz = 1234;
    opts->trunk_is_tuned = 1;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->samplesPerSymbol == 4);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4);
    assert(state->symbol_timing_symbol_rate_hz == 1234); // nothing timed, nothing recorded

#ifdef USE_RADIO
    // On an RTL front end the chain the probe queues runs the picked rate.
    auto_probe_session(opts, state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 0;
    opts->mod_qpsk = 1; // -mq
    state->rtl_ctx = (RtlSdrContext*)state;
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_is_tdma = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_symbol_rate_hz = 6000;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_pending_active = 0;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_FDMA);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 455000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK); // -mq keeps CQPSK at 4800
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
#endif
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
}

/*
 * A rate picked against the stored type (the other rate, tried where the stored one failed) changes the symbol rate
 * only: under an explicit -mc lock a 6000 sym/s trial at a stored FDMA control channel keeps the C4FM demodulator, in
 * the RTL chain and the decoder's rf_mod alike, on the tune and on the return. A stored TDMA type under the lock keeps
 * it too.
 */
static void
test_rate_trial_keeps_the_operator_demodulator(dsd_opts* opts, dsd_state* state) {
    // The return after a call, a TDMA trial at a stored FDMA control channel under -mc.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P1_POS;
    state->p25_cc_is_tdma = 0;
    state->p25_cc_freq = 452000000;
    state->rf_mod = 0;
    opts->mod_c4fm = 1;
    opts->mod_cli_lock = 1;
    opts->trunk_is_tuned = 1;
    int outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_TDMA);
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    assert(state->rf_mod == 0); // -mc: C4FM at 6000
    // So does the stored TDMA type under the same lock (issue #967).
    state->p25_cc_is_tdma = 1;
    opts->trunk_is_tuned = 1;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 0);
    // Without a lock a TDMA trial runs CQPSK.
    state->p25_cc_is_tdma = 0;
    opts->mod_cli_lock = 0;
    opts->trunk_is_tuned = 1;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_TDMA);
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->rf_mod == 1);

    // A hunt probe on unlocked rigctl/PCM input picked at 6000 after the previous 4800 probe left C4FM: the decoder gets
    // the CQPSK demodulator that rate lands, as an RTL probe's chain and a return do, along with the 6000 timing.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_is_tdma = 0;
    state->rf_mod = 0;
    const int sps_6000 = dsd_opts_compute_sps_rate(opts, 6000, dsd_opts_current_input_timing_rate(opts));
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_TDMA);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, sps_6000, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->samplesPerSymbol == sps_6000);
    assert(state->rf_mod == 1);
    // Under -mc the same probe keeps C4FM.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_is_tdma = 0;
    state->rf_mod = 0;
    opts->mod_c4fm = 1;
    opts->mod_cli_lock = 1;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_TDMA);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, sps_6000, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->samplesPerSymbol == sps_6000);
    assert(state->rf_mod == 0);
    // Under -mg a non-CQPSK landing keeps the GFSK slicer, on a picked probe and on a return alike.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_is_tdma = 0;
    state->rf_mod = 2;
    opts->mod_c4fm = 0;
    opts->mod_qpsk = 0;
    opts->mod_gfsk = 1;
    opts->mod_cli_lock = 1;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_TDMA);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, sps_6000, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->samplesPerSymbol == sps_6000);
    assert(state->rf_mod == 2);
    state->synctype = state->lastsynctype = DSD_SYNC_P25P1_POS;
    state->p25_cc_freq = 452000000;
    opts->trunk_is_tuned = 1;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_FDMA);
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->rf_mod == 2);
    opts->mod_gfsk = 0;

    // A picked return on a parked trunk-scan target asking for C4FM, the stored type TDMA: the decoder takes the
    // target's C4FM, as the nested tune asked of the chain. So does an unpicked return there.
    auto_probe_session(opts, state);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->p25_cc_is_tdma = 1;
    state->p25_cc_freq = 452000000;
    state->rf_mod = 1;
    opts->trunk_is_tuned = 1;
    g_trunk_scan_active_p25_cqpsk_is_set = 1;
    g_trunk_scan_active_p25_cqpsk_enable = 0;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_TDMA);
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->rf_mod == 0);
    state->rf_mod = 1;
    opts->trunk_is_tuned = 1;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 0);
    g_trunk_scan_active_p25_cqpsk_is_set = 0;

#ifdef USE_RADIO
    // On an RTL front end the trial's chain is the C4FM one, at 6000.
    auto_probe_session(opts, state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 0;
    opts->mod_c4fm = 1;
    opts->mod_cli_lock = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_is_tdma = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    g_rtl_pending_active = 0;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_TDMA);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 455000000, 8, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(g_rtl_symbol_rate_hz == 6000);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    assert(state->rf_mod == 0);

    // A picked RTL probe still in flight (the stream answers TIMEOUT: PENDING) times the decoder for the output rate it
    // will land on, not the rate the previous chain runs now: 4800 sym/s off a 48 kHz chain onto a 28.8 kHz one is 6
    // samples per symbol, not 10.
    auto_probe_session(opts, state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 0;
    opts->mod_qpsk = 1; // -mq
    opts->mod_cli_lock = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->p25_cc_is_tdma = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    g_rtl_digital_family_rate_hz = 28800;
    g_rtl_pending_active = 0;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_FDMA);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 455000000, 6, 0U) == DSD_TRUNK_TUNE_RESULT_PENDING);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->samplesPerSymbol == dsd_opts_compute_sps_rate(opts, 4800, 28800));
    assert(state->samplesPerSymbol == 6);

    // The same through the release's return: the return's own timing keeps the landing rate the nested tune used.
    auto_probe_session(opts, state);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 0;
    opts->mod_qpsk = 1; // -mq
    opts->mod_cli_lock = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->p25_cc_is_tdma = 1;
    state->p25_cc_freq = 455000000;
    opts->trunk_is_tuned = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    g_rtl_digital_family_rate_hz = 28800;
    g_rtl_pending_active = 0;
    outer = dsd_trunk_tuning_p25_cc_phase_push(DSD_P25_CC_PHASE_FDMA);
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_PENDING);
    dsd_trunk_tuning_p25_cc_phase_pop(outer);
    assert(state->samplesPerSymbol == 6);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_digital_family_rate_hz = 48000;
#endif
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
}

/* The operator's settings a control-channel landing meets (issue #967). */
typedef enum { LOCK_NONE = 0, LOCK_MC, LOCK_MQ, LOCK_MG, LOCK_M3 } landing_lock;

static void
landing_apply_lock(dsd_opts* opts, dsd_state* state, landing_lock lock) {
    opts->mod_c4fm = lock == LOCK_NONE || lock == LOCK_MC || lock == LOCK_M3;
    opts->mod_qpsk = lock == LOCK_MQ;
    opts->mod_gfsk = lock == LOCK_MG;
    opts->mod_cli_lock = lock != LOCK_NONE;
    opts->mod_p25p2_c4fm = lock == LOCK_M3;
    state->rf_mod = lock == LOCK_MQ ? 1 : (lock == LOCK_MG ? 2 : 0);
}

/* A session on a Phase 2 voice channel of a P25 system whose control channel's stored type is @p tdma. */
static void
landing_session(dsd_opts* opts, dsd_state* state, landing_lock lock, int tdma) {
    auto_probe_session(opts, state);
    g_p25_hunt_in_flight = 0;
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_P25;
    state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
    state->p25_cc_is_tdma = tdma;
    state->p25_cc_freq = 452000000;
    state->p25_p1_validated_rf_mod = -1;
    landing_apply_lock(opts, state, lock);
    state->rf_mod = 1; // what the grant left (p25_grant_configure_channel_profile_for_tdma())
    opts->trunk_is_tuned = 1;
}

/*
 * Issue #967: a return the P25 machine picked no rate for (the no-carrier pass, or -m3 or DSD_NEO_CQPSK in force) keeps
 * the operator's demodulator, on a rigctl radio whose audio the decoder reads. The timing follows the stored type.
 */
static void
test_unpicked_return_keeps_the_operator_demodulator(dsd_opts* opts, dsd_state* state) {
    static const struct {
        landing_lock lock;
        int tdma;
        int want_rf_mod;
    } cases[] = {
        {LOCK_NONE, 0, 0}, {LOCK_NONE, 1, 1}, {LOCK_NONE, 2, 0}, {LOCK_MC, 0, 0}, {LOCK_MC, 1, 0}, {LOCK_MQ, 0, 1},
        {LOCK_MQ, 1, 1},   {LOCK_MG, 0, 2},   {LOCK_MG, 1, 2},   {LOCK_M3, 0, 0}, {LOCK_M3, 1, 0},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const int symbol_rate_hz = cases[i].tdma == 1 ? 6000 : 4800;
        landing_session(opts, state, cases[i].lock, cases[i].tdma);
        const int want_sps = dsd_opts_compute_sps_rate(opts, symbol_rate_hz, dsd_opts_current_input_timing_rate(opts));
        assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        assert(state->rf_mod == cases[i].want_rf_mod);
        assert(state->samplesPerSymbol == want_sps);
        assert(state->symbol_timing_symbol_rate_hz == symbol_rate_hz);

        /* The manual commands (Return to CC, a control channel chosen by frequency) tune without a return, and time the
           decoder themselves: the tune gives it the demodulator, not the one the voice channel left. */
        landing_session(opts, state, cases[i].lock, cases[i].tdma);
        assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, want_sps, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        assert(state->rf_mod == cases[i].want_rf_mod);

        /* A tune the radio refuses changes nothing. */
        landing_session(opts, state, cases[i].lock, cases[i].tdma);
        g_setfreq_result = false;
        assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, want_sps, 0U)
               == DSD_TRUNK_TUNE_RESULT_FAILED);
        assert(state->rf_mod == 1);
        g_setfreq_result = true;
    }

    /* A type not learned yet: a session that decodes Phase 2 alone comes back at its rate, which a lock would keep frame
       sync from putting right. */
    landing_session(opts, state, LOCK_MQ, 2);
    opts->frame_p25p1 = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->symbol_timing_symbol_rate_hz == 6000);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);

    /* -ma and -m4 switch every modulation on and name none: the learned one decides. */
    for (int learned = 0; learned <= 1; learned++) {
        landing_session(opts, state, LOCK_NONE, 0);
        opts->mod_qpsk = opts->mod_gfsk = 1;
        state->p25_p1_validated_rf_mod = learned;
        assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        assert(state->rf_mod == learned);
    }

    /* Another protocol's control channel anchors the same field: its modulation is left alone. */
    landing_session(opts, state, LOCK_NONE, 0);
    state->trunk_recovery_protocol = DSD_TRUNK_RECOVERY_NXDN;
    state->synctype = state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->rf_mod = 2;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 2);
}

#ifdef USE_RADIO
static void
landing_radio(dsd_opts* opts, dsd_state* state, int override) {
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    DSD_MEMSET(&g_runtime_config, 0, sizeof(g_runtime_config));
    g_runtime_config_is_set = 1;
    g_runtime_config.cqpsk_is_set = override >= 0;
    g_runtime_config.cqpsk_enable = override == 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_pending_active = 0;
    g_rtl_pending_cqpsk = -2;
    g_rtl_pending_channel_profile = -1;
}

/*
 * Issue #967: on a radio the stream request, the channel filter and the decoder's modulation follow one choice:
 * DSD_NEO_CQPSK where it is set, then the -m lock, then the stored type.
 */
static void
test_radio_landing_follows_one_choice(dsd_opts* opts, dsd_state* state) {
    static const struct {
        landing_lock lock;
        int override; /* DSD_NEO_CQPSK, -1 unset */
        int tdma;
        int want_cqpsk;
        int want_rf_mod;
    } cases[] = {
        {LOCK_NONE, -1, 0, 0, 0}, {LOCK_NONE, -1, 1, 1, 1}, {LOCK_NONE, 0, 0, 0, 0}, {LOCK_NONE, 0, 1, 0, 0},
        {LOCK_NONE, 1, 0, 1, 1},  {LOCK_NONE, 1, 1, 1, 1},  {LOCK_MC, -1, 1, 0, 0},  {LOCK_MC, 1, 0, 1, 1},
        {LOCK_MC, 1, 1, 1, 1},    {LOCK_MQ, -1, 0, 1, 1},   {LOCK_MQ, 0, 0, 0, 0},   {LOCK_MQ, 0, 1, 0, 0},
        {LOCK_MG, -1, 0, 0, 2},   {LOCK_MG, -1, 1, 0, 2},   {LOCK_MG, 0, 1, 0, 2},   {LOCK_MG, 1, 1, 1, 2},
        {LOCK_M3, -1, 1, 0, 0},   {LOCK_M3, 0, 1, 0, 0},    {LOCK_M3, 1, 1, 1, 1},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        landing_session(opts, state, cases[i].lock, cases[i].tdma);
        landing_radio(opts, state, cases[i].override);
        assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        assert(g_rtl_pending_cqpsk == cases[i].want_cqpsk);
        assert(g_rtl_pending_channel_profile
               == (cases[i].want_cqpsk ? RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK : RTL_STREAM_CHANNEL_PROFILE_P25_C4FM));
        assert(g_rtl_pending_symbol_rate_hz == (cases[i].tdma ? 6000 : 4800));
        assert(state->rf_mod == cases[i].want_rf_mod);
        assert(state->sps_hunt_idx
               == (cases[i].tdma ? DSD_FRAME_SYNC_SPS_PROFILE_6000_4 : DSD_FRAME_SYNC_SPS_PROFILE_4800_4));
    }

    /* A parked target's own modulation stands over the variable, on its grant as well. */
    landing_session(opts, state, LOCK_NONE, 1);
    landing_radio(opts, state, 0);
    g_trunk_scan_active_p25_cqpsk_is_set = 1;
    g_trunk_scan_active_p25_cqpsk_enable = 1;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_pending_cqpsk == 1 && state->rf_mod == 1);
    g_trunk_scan_active_p25_cqpsk_is_set = 0;

    /* A return still in flight is timed for the rate it lands on, picked or not. */
    landing_session(opts, state, LOCK_NONE, 0);
    landing_radio(opts, state, -1);
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    g_rtl_digital_family_rate_hz = 28800;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(state->samplesPerSymbol == dsd_opts_compute_sps_rate(opts, 4800, 28800));
    g_rtl_digital_family_rate_hz = 48000;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_pending_active = 0;
    g_runtime_config_is_set = 0;
}

/* Issue #967: a grant's request, filter and modulation follow DSD_NEO_CQPSK too; without it, and for a scan
 * target, they stay the grant's. A grant the tuner refuses puts the modulation back. */
static void
test_radio_grant_follows_the_override(dsd_opts* opts, dsd_state* state) {
    static const struct {
        landing_lock lock;
        int override;
        int scan; /* a parked target asking for C4FM */
        int phase1;
        int want_cqpsk;
        int want_rf_mod;
    } cases[] = {
        {LOCK_NONE, -1, 0, 0, 1, 1}, {LOCK_NONE, 0, 0, 0, 0, 0},  {LOCK_NONE, 1, 0, 0, 1, 1},
        {LOCK_NONE, 0, 1, 0, 1, 1},  {LOCK_MC, -1, 0, 0, 1, 1},   {LOCK_MQ, 0, 0, 0, 0, 0},
        {LOCK_MG, 0, 0, 0, 0, 2},    {LOCK_NONE, -1, 0, 1, 0, 0}, {LOCK_NONE, 1, 0, 1, 1, 1},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (int refused = 0; refused <= 1; refused++) {
            landing_session(opts, state, cases[i].lock, 0);
            landing_radio(opts, state, cases[i].override);
            g_trunk_scan_active_p25_cqpsk_is_set = cases[i].scan;
            g_trunk_scan_active_p25_cqpsk_enable = 0;
            state->p25_p2_active_slot = cases[i].phase1 ? -1 : 0;
            state->p25_vc_cqpsk_override = state->p25_vc_cqpsk_pref = -1;
            state->rf_mod = cases[i].phase1 ? 0 : 1;
            g_rtl_tune_result = refused ? RTL_STREAM_TUNE_FAILED : RTL_STREAM_TUNE_OK;
            assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 8, 0U)
                   == (refused ? DSD_TRUNK_TUNE_RESULT_FAILED : DSD_TRUNK_TUNE_RESULT_OK));
            if (refused) {
                assert(state->rf_mod == (cases[i].phase1 ? 0 : 1));
                continue;
            }
            assert(g_rtl_pending_cqpsk == cases[i].want_cqpsk);
            assert(
                g_rtl_pending_channel_profile
                == (cases[i].want_cqpsk ? RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK : RTL_STREAM_CHANNEL_PROFILE_P25_C4FM));
            assert(state->rf_mod == cases[i].want_rf_mod);
            assert(state->sps_hunt_idx
                   == (cases[i].phase1 ? DSD_FRAME_SYNC_SPS_PROFILE_4800_4 : DSD_FRAME_SYNC_SPS_PROFILE_6000_4));
        }
    }
    g_trunk_scan_active_p25_cqpsk_is_set = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_runtime_config_is_set = 0;
}
#endif

#ifdef USE_RADIO
/* One P25 grant on a stream that runs @p before_hz and lands on @p after_hz, as the P25 machine makes it: @p slot 0 or 1
 * for a Phase 2 slot, -1 for Phase 1, with the samples per symbol of the rate it leaves. The stream times the voice
 * channel for the rate it lands at, so the profile is queued without an override; the last voice channel's Phase 2
 * buffers are dropped once for a Phase 2 grant and never for a Phase 1 one, whatever the two rates make of the hint. */
static void
check_p25_grant_landing(dsd_opts* opts, dsd_state* state, int slot, uint32_t before_hz, uint32_t after_hz,
                        int tune_result, int retry) {
    const int symbol_rate_hz = slot >= 0 ? 6000 : 4800;
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_p2_active_slot = slot;
    state->rf_mod = slot >= 0 ? 1 : 0;
    state->p25_vc_cqpsk_override = retry ? 1 : -1;
    g_rtl_tune_result = tune_result;
    g_rtl_output_rate_hz = before_hz;
    g_rtl_landing_output_rate_hz = after_hz;
    g_rtl_pending_active = 0;
    g_p25p2_frame_reset_calls = 0;
    const int hint = dsd_opts_compute_sps_rate(opts, symbol_rate_hz, (int)before_hz);
    g_rtl_pending_symbol_rate_hz = -1;
    g_rtl_pending_cqpsk = -2;
    g_rtl_pending_ted_sps = -1;
    const int in_flight = tune_result == RTL_STREAM_TUNE_TIMEOUT;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 855000000, hint, 0U)
           == (in_flight ? DSD_TRUNK_TUNE_RESULT_PENDING : DSD_TRUNK_TUNE_RESULT_OK));
    assert(g_rtl_pending_active == in_flight);
    assert(g_rtl_pending_symbol_rate_hz == symbol_rate_hz);
    assert(g_rtl_pending_cqpsk == (slot >= 0 ? 1 : 0));
    assert(g_rtl_pending_ted_sps > 0);
    assert(g_p25p2_frame_reset_calls == (slot >= 0 ? 1 : 0));
    g_rtl_pending_active = 0;
    g_rtl_output_rate_hz = 48000U;
    g_rtl_landing_output_rate_hz = 0U;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
}

static void
test_p25_grants_are_timed_where_they_land(dsd_opts* opts, dsd_state* state) {
    static const uint32_t kRates[][2] = {
        {48000U, 24000U}, /* a resampled C4FM control channel to a CQPSK voice channel at a 24 kHz bandwidth */
        {24000U, 48000U}, /* and back to a C4FM one */
        {48000U, 48000U},
        {16000U, 16000U}, /* both phases round to 3 samples per symbol */
    };
    for (size_t i = 0; i < sizeof kRates / sizeof kRates[0]; i++) {
        for (int slot = -1; slot <= 1; slot++) {
            check_p25_grant_landing(opts, state, slot, kRates[i][0], kRates[i][1], RTL_STREAM_TUNE_OK, 0);
            check_p25_grant_landing(opts, state, slot, kRates[i][0], kRates[i][1], RTL_STREAM_TUNE_TIMEOUT, 0);
        }
        check_p25_grant_landing(opts, state, 0, kRates[i][0], kRates[i][1], RTL_STREAM_TUNE_OK, 1);
    }
}
#endif

/* On a rigctl radio, whose audio the decoder reads: the grant's slot decides the Phase 2 reset there too. */
static void
test_p25_grant_reset_follows_the_slot_on_rigctl(dsd_opts* opts, dsd_state* state) {
    for (int slot = -1; slot <= 1; slot++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->audio_in_type = AUDIO_IN_WAV;
        opts->wav_sample_rate = 16000;
        opts->use_rigctl = 1;
        opts->trunk_enable = 1;
        state->p25_p2_active_slot = slot;
        g_setfreq_result = true;
        g_p25p2_frame_reset_calls = 0;
        const int hint = dsd_opts_compute_sps_rate(opts, slot >= 0 ? 6000 : 4800, 16000);
        assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853600000, hint, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        assert(g_p25p2_frame_reset_calls == (slot >= 0 ? 1 : 0));
    }
}

int
main(void) {
    /* This thread decodes, as the engine's tunes assume; the cases that stand for the P25 watchdog's say so. */
    dsd_engine_set_decoder_thread(1);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        free(state);
        free(opts);
        return 1;
    }
    /* The tune stamps trunk_tuning.c writes are decode time: hold it still, the real clocks untouched. */
    dsd_decode_clock_use_test(1234500000000ULL);

    test_iq_replay_tune_notice_starts_its_own_line();
    test_fixed_stream_tune_notice_keeps_the_iq_stream_wording();
    test_backend_tune_updates_center_freq_cache();
    test_backend_tune_refuses_past_the_tuner_limit();
    test_fixed_tuning_refused_at_every_tune_entry();
#ifdef USE_RADIO
    test_analog_scan_row_queues_analog_profile();
#endif
    test_rigctl_scan_rows_set_the_peer_demodulator();
    test_rigctl_refused_return_from_am_fails_the_tune();
    test_rigctl_failed_tune_puts_back_the_peer_modulation();
    test_rigctl_restore_after_a_scan();
    test_rigctl_session_passband_asked_at_start();
    test_rigctl_session_requests_mark_the_record();
    test_rigctl_follow_tunes_mark_as_the_configuration_says();
    test_rigctl_live_edit_apply_is_strict();
#ifdef USE_RADIO
    test_rigctl_on_rtl_input_follows_the_frequency_only();
#endif
    test_p25_probe_chain_from_validated_evidence(opts, state);
    test_picked_cc_tune_carries_its_rate(opts, state);
    test_rate_trial_keeps_the_operator_demodulator(opts, state);

    /* DMR trunking active via protocol-agnostic flag only. */
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    opts->audio_in_type = AUDIO_IN_PULSE; /* avoid RTL path in this regression */
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 1;

    state->trunk_cc_freq = 851000000;
    state->p25_cc_freq = 0;
    state->trunk_vc_freq[0] = 852000000;
    state->trunk_vc_freq[1] = 852000000;
    state->p25_p2_audio_allowed[0] = 1;
    state->p25_p2_audio_allowed[1] = 1;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_BLOCKED;
    state->p25_crypto_state[1] = DSD_P25_CRYPTO_BLOCKED;
    state->last_cc_sync_time = 0;
    state->last_cc_sync_time_m = 0.0;

    /* DMR/GFSK-ish demod settings should remain unchanged on DMR return. */
    state->samplesPerSymbol = 17;
    state->symbolCenter = 8;
    state->rf_mod = 2;

    g_setfreq_calls = 0;
    g_last_setfreq_hz = 0;

    dsd_engine_return_to_cc_request(opts, state, 0U);

    /* Core return semantics. */
    assert(opts->trunk_is_tuned == 0);
    assert(state->trunk_vc_freq[0] == 0);
    assert(state->trunk_vc_freq[1] == 0);
    assert(state->p25_p2_audio_allowed[0] == 0);
    assert(state->p25_p2_audio_allowed[1] == 0);
    assert(state->p25_crypto_state[0] == DSD_P25_CRYPTO_UNKNOWN);
    assert(state->p25_crypto_state[1] == DSD_P25_CRYPTO_UNKNOWN);

    /* Critical regression check: DMR return must still issue a retune to CC. */
    assert(g_setfreq_calls == 1);
    assert(g_last_setfreq_hz == state->trunk_cc_freq);

    /* Critical regression check: DMR return still updates CC retune bookkeeping. */
    assert(state->last_cc_sync_time != 0);
    assert(state->last_cc_sync_time_m > 0.0);

    /* Critical regression check: no P25-specific modulation/timing override in DMR path. */
    assert(state->samplesPerSymbol == 17);
    assert(state->symbolCenter == 8);
    assert(state->rf_mod == 2);

    /* NXDN trunking populates p25_cc_freq the same way P25 does, so a return to an NXDN control
     * channel must not be mistaken for a P25 one: rewriting rf_mod to C4FM/QPSK drops the GFSK
     * slicing an NXDN96 (or DMR-class) control channel needs. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 1;

    state->p25_cc_freq = 461000000;
    state->trunk_cc_freq = 461000000;
    state->p25_cc_is_tdma = 2; /* initState() sentinel: no P25 control channel seen */
    state->synctype = DSD_SYNC_NXDN_POS;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->rf_mod = 2;
    state->sps_hunt_counter = 5;

    g_setfreq_calls = 0;
    g_last_setfreq_hz = 0;

    g_analog_call_end_calls = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    /* Issue #637: the release ends a conventional NFM call before it commits the slot's history. */
    assert(g_analog_call_end_calls == 1);

    assert(g_setfreq_calls == 1);
    assert(g_last_setfreq_hz == 461000000);
    assert(state->rf_mod == 2);
    assert(state->samplesPerSymbol == 10);
    assert(state->symbolCenter == 4);
    assert(state->sps_hunt_counter == 5);

    /* EDACS also anchors p25_cc_freq and runs GFSK; same rule applies. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 1;

    state->p25_cc_freq = 856000000;
    state->trunk_cc_freq = 856000000;
    state->p25_cc_is_tdma = 2;
    state->synctype = DSD_SYNC_EDACS_POS;
    state->lastsynctype = DSD_SYNC_EDACS_POS;
    state->samplesPerSymbol = 5;
    state->symbolCenter = 2;
    state->rf_mod = 2;

    g_setfreq_calls = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_setfreq_calls == 1);
    assert(state->rf_mod == 2);
    assert(state->samplesPerSymbol == 5);
    assert(state->symbolCenter == 2);

    /* TETRA runs pi/4-DQPSK at 18000 sym/s, and its rf_mod is the QPSK family's, which on its own reads as P25 CQPSK:
     * its sync decides, the sync just lost (lastsynctype) included. A P25 alias another protocol left must not bring
     * P25 timing to it. */
    for (int pass = 0; pass < 2; pass++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->trunk_enable = 1;
        opts->trunk_is_tuned = 1;
        opts->audio_in_type = AUDIO_IN_PULSE;
        opts->use_rigctl = 1;
        opts->rigctl_sockfd = 1;

        state->p25_cc_freq = 380012500;
        state->trunk_cc_freq = 380012500;
        state->p25_cc_is_tdma = 2;
        state->synctype = pass == 0 ? DSD_SYNC_TETRA_SB_POS : DSD_SYNC_NONE;
        state->lastsynctype = DSD_SYNC_TETRA_NDB_NEG;
        state->samplesPerSymbol = 3;
        state->symbolCenter = 1;
        state->rf_mod = 1;
        state->sps_hunt_counter = 5;

        g_setfreq_calls = 0;
        assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        assert(g_setfreq_calls == 1);
        assert(state->rf_mod == 1);
        assert(state->samplesPerSymbol == 3);
        assert(state->symbolCenter == 1);
        assert(state->sps_hunt_counter == 5);
    }

    /* A parked non-P25 trunk-scan target that has not synced yet reads as P25 by synctype alone
     * (DSD_SYNC_P25P1_POS is 0), so the coordinator's own target type is the authority. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    opts->trunk_scan_enabled = 1;
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = 1;

    state->p25_cc_freq = 462000000;
    state->trunk_cc_freq = 462000000;
    state->p25_cc_is_tdma = 2;
    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->rf_mod = 0; /* global -mc lock with an empty target modulation column */
    state->sps_hunt_counter = 5;
    g_trunk_scan_target_count = 2;
    g_trunk_scan_active_p25_target = 0;

    g_setfreq_calls = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_setfreq_calls == 1);
    assert(state->sps_hunt_counter == 5);
    g_trunk_scan_target_count = 0;

    /* A fixed input without rigctl has no tuner backend and must not fabricate
     * successful voice, control-channel, or scan retunes. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->trunk_enable = 1;
    state->trunk_cc_freq = 851000000;
    g_frame_sync_reset_calls = 0;
    g_tune_generation_advance_calls = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(opts->trunk_is_tuned == 0);
    assert(state->trunk_vc_freq[0] == 0);
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(state->trunk_cc_freq == 851000000);
    assert(dsd_engine_scan_tune_to_freq(opts, state, 854000000, 0, 0, NULL) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(g_frame_sync_reset_calls == 0);
    assert(g_tune_generation_advance_calls == 0);

    /* Rigctl modulation remains best-effort: a modulation failure must not
     * report tune failure after the frequency command succeeds. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->setmod_bw = 12500;
    g_setfreq_calls = 0;
    g_last_setfreq_hz = 0;
    g_setmod_result = false;
    g_setfreq_result = true;
    g_frame_sync_reset_calls = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_setfreq_calls == 1);
    assert(g_last_setfreq_hz == 853000000);
    assert(opts->trunk_is_tuned == 1);
    assert(state->trunk_vc_freq[0] == 853000000);
    assert(g_frame_sync_reset_calls == 1);
    /* Issue #637: the voice channel proves its own codes. Without a receive filter only the published codes go (the
       confirmation lock stays, so decoding carries on as before); with one the codes are forgotten with their gates. */
    assert(g_forget_codes_calls == 0 && g_forget_code_values_calls == 1);
    assert(state->receive_codes_fresh_freq == 853000000);
    opts->trunk_is_tuned = 0;
    opts->receive.filters[DSD_RECEIVE_NAC].enabled = 1;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853012500, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_forget_codes_calls == 1 && g_forget_code_values_calls == 1);
    assert(state->receive_codes_fresh_freq == 853012500);
    opts->receive.filters[DSD_RECEIVE_NAC].enabled = 0;

    check_rxid_watchdog_tunes(opts, state);
    check_departures_close_orphaned_recordings(opts, state);
    check_rxid_decoder_tunes(opts, state);
    check_rxid_tunes_reset_dmr_ras(opts, state);
    check_dmr_leave_waits_for_the_decoder(opts, state);
#ifdef USE_RADIO
    check_dmr_leave_waits_for_a_pending_tune(opts, state);
#endif

    /* RTL input driven by rigctl still needs the generic output drain because
     * the RTL stream backend will not run its retune drain policy. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 1;
    g_setfreq_calls = 0;
    g_last_setfreq_hz = 0;
    g_setfreq_result = true;
    g_drain_audio_calls = 0;
    g_rtl_tune_calls = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853500000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_drain_audio_calls == 1);
    assert(g_setfreq_calls == 1);
    assert(g_last_setfreq_hz == 853500000);
    assert(g_rtl_tune_calls == 0);

    /* Non-radio P25 return-to-CC timing must follow the active PCM input rate,
     * not the RTL bandwidth fallback. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 96000;
    opts->wav_decimator = 48000;
    opts->use_rigctl = 1;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    state->p25_cc_freq = 851000000;
    state->trunk_cc_freq = 851000000;
    state->p25_cc_is_tdma = 1;
    state->samplesPerSymbol = 8;
    state->symbolCenter = 3;
    g_setfreq_calls = 0;
    g_last_setfreq_hz = 0;
    g_setfreq_result = true;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_setfreq_calls == 1);
    assert(g_last_setfreq_hz == 851000000);
    assert(state->samplesPerSymbol == 16);
    assert(state->symbolCenter == 7);
    assert(state->rf_mod == 1);

    /* P25P2 reset detection uses the same non-radio timing rate on direct
     * voice-channel tunes. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 96000;
    opts->wav_decimator = 48000;
    opts->use_rigctl = 1;
    opts->trunk_enable = 1;
    g_frame_sync_reset_calls = 0;
    g_p25p2_frame_reset_calls = 0;
    g_setfreq_result = true;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853600000, 16, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_frame_sync_reset_calls == 1);
    assert(g_p25p2_frame_reset_calls == 1);

    /* NXDN trunking carries no P25 TED timing and must preserve the active
     * NXDN48 profile. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->trunk_enable = 1;
    opts->frame_nxdn48 = 1;
    state->p25_p2_active_slot = -1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    state->sps_hunt_counter = 17;
    g_setfreq_result = true;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 451000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4);
    assert(state->sps_hunt_counter == 17);

    /* The voice-channel tune keeps the NXDN48 profile but starts its dwell over: the grant
     * put the decoder here, so the control channel's spend is not this channel's to inherit
     * (#392). The profile index is the invariant this case is about, and it is untouched. */
    state->sps_hunt_counter = 23;
    state->symbolcnt = 7000U;
    state->sps_hunt_symbolcnt_mark = 1234U;
    state->sps_hunt_counter_at_entry = 23;
    g_sps_hunt_restart_calls = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 451500000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4);
    assert(g_sps_hunt_restart_calls == 1);
    assert(state->sps_hunt_counter == 0);
    /* The anchor moves with the budget, so the fresh dwell is not immediately credited for
     * symbols spent before the tune (#394). */
    assert(state->sps_hunt_symbolcnt_mark == 7000U);
    assert(state->sps_hunt_counter_at_entry == 0);

    /* Direct conventional scan retunes publish a new generation only after
     * the backend completes the target. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    g_tune_generation_advance_calls = 0;
    g_setfreq_result = true;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 853700000, 0, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_tune_generation_advance_calls == 1);
    g_setfreq_result = false;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 853800000, 0, 0, NULL) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(g_tune_generation_advance_calls == 1);

#ifdef USE_RADIO
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    g_rtl_tagged_tune_calls = 0;
    g_rtl_last_request_id = 0U;
    uint64_t scan_request_id = 0U;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 853900000, 0, 0, &scan_request_id)
           == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(g_tune_generation_advance_calls == 1);
    assert(scan_request_id != 0U && g_tune_request_pending == scan_request_id);
    assert(g_rtl_tagged_tune_calls == 1);
    assert(g_rtl_last_request_id == scan_request_id);
    dsd_trunk_tuning_request_complete(scan_request_id, DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(g_tune_request_pending == 0U);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;

    /* RTL audio retuned by rigctl has no native RTL controller boundary, so the
     * queued P25 VC demod profile must be applied after SetFreq succeeds. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->use_rigctl = 1;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 1;
    state->p25_p2_active_slot = 0;
    state->p25_vc_cqpsk_override = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    state->sps_hunt_counter = 11;
    g_setfreq_calls = 0;
    g_last_setfreq_hz = 0;
    g_setfreq_result = true;
    g_rtl_tune_calls = 0;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    g_rtl_ted_sps = 5;
    g_rtl_pending_active = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853750000, 8, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_setfreq_calls == 1);
    assert(g_last_setfreq_hz == 853750000);
    assert(g_rtl_tune_calls == 0);
    assert(g_rtl_pending_active == 0);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_symbol_rate_hz == 6000);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(g_rtl_ted_sps == 8);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    assert(state->sps_hunt_counter == 0);
#endif

    /* If the frequency command itself fails, the decoder must not advance state
     * or reset DSP acquisition state for a channel it did not tune to. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->use_rigctl = 1;
    opts->setmod_bw = 12500;
    g_setmod_result = false;
    g_setfreq_result = false;
    g_frame_sync_reset_calls = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 854000000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_FAILED);
    assert(opts->trunk_is_tuned == 0);
    assert(state->trunk_vc_freq[0] == 0);
    assert(g_frame_sync_reset_calls == 0);

#ifdef USE_RADIO
    /* Native RTL stream retunes keep relying on the RTL tune API for
     * hardware-side drain/clear behavior instead of also draining here. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_drain_audio_calls = 0;
    g_rtl_tune_calls = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 854500000, 0, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_drain_audio_calls == 0);
    assert(g_rtl_tune_calls == 1);

    /* DMR/GFSK control-channel retunes must replace any previous P25 CQPSK
     * profile at the RTL retune boundary. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 2;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 6000;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_ted_sps = 8;
    g_rtl_pending_active = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->trunk_cc_freq == 452000000);
    assert(g_rtl_pending_active == 0);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_symbol_levels == 4);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_12K5);
    assert(g_rtl_ted_sps == 10);

    /* A parked nxdn48-conventional scan target runs 2400 sym/s in a 6.25 kHz channel. rf_mod == 2
     * is true for every GFSK-family target, so only the coordinator's own answer separates it from
     * the 4800 sym/s DMR/NXDN96 case above -- and a wrong filter here never self-corrects, because
     * a pinned SPS hunt stops re-applying the demod profile. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 2;
    g_trunk_scan_target_count = 2;
    park_gfsk(2400);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_12K5;
    g_rtl_ted_sps = 10;
    g_rtl_pending_active = 0;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 461556250, 20, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_pending_active == 0);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 2400);
    assert(g_rtl_symbol_levels == 4);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_6K25);
    assert(g_rtl_ted_sps == 20); /* 48000 / 2400 from the stubbed RTL output rate */

    /* An nxdn48-trunk target anchors p25_cc_freq like nxdn-trunk, so its return to the control channel goes
     * through dsd_engine_compute_cc_sps(), which only knows P25 rates. The RTL chain must still come back as
     * 2400 sym/s in 6.25 kHz with TED 20 from the coordinator's rate, not the P25-derived 10. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_scan_enabled = 1;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 2;
    state->p25_cc_freq = 461556250;
    state->trunk_cc_freq = 461556250;
    state->p25_cc_is_tdma = 2;
    state->synctype = DSD_SYNC_NXDN_POS;
    state->lastsynctype = DSD_SYNC_NXDN_POS;
    state->samplesPerSymbol = 20;
    state->symbolCenter = 9;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    g_trunk_scan_target_count = 2;
    g_trunk_scan_active_p25_target = 0;
    park_gfsk(2400);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_12K5;
    g_rtl_ted_sps = 10;
    g_rtl_pending_active = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_symbol_rate_hz == 2400);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_6K25);
    assert(g_rtl_ted_sps == 20);
    assert(state->rf_mod == 2 && state->samplesPerSymbol == 20 && state->symbolCenter == 9);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_2400_4);
    assert(opts->trunk_is_tuned == 0);

    /* Even stale scanner flags cannot change the trunk coordinator's backend
     * contract: rigctl owns the frequency and the target owns the profile. */
    opts->scanner_mode = 1;
    opts->use_rigctl = 1;
    g_setfreq_result = true;
    const int before_stale_scanner = g_rtl_tune_calls;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 461556250, 20, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_tune_calls == before_stale_scanner);
    assert(g_rtl_symbol_rate_hz == 2400 && g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_6K25);
    opts->scanner_mode = 0;
    opts->use_rigctl = 0;

    /* A parked 4800-class scan target keeps the 12.5 kHz chain. */
    park_gfsk(4800);
    g_rtl_symbol_rate_hz = 2400;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_6K25;
    g_rtl_ted_sps = 20;
    g_rtl_pending_active = 0;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 461112500, 10, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_12K5);
    assert(g_rtl_ted_sps == 10);

    /* Outside trunk scan the coordinator answers 0 and the rf_mod == 2 gate still picks 4800. */
    g_trunk_scan_target_count = 0;
    park_gfsk(0);
    g_rtl_symbol_rate_hz = 2400;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_6K25;
    g_rtl_ted_sps = 20;
    g_rtl_pending_active = 0;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 461112500, 10, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_12K5);
    assert(g_rtl_ted_sps == 10);
    rtl_stream_clear_pending_retune_profile();

    /* A global -mc lock with an empty per-target modulation column leaves rf_mod at the locked C4FM
     * value, so the coordinator's answer is the only thing that can pick the chain for a parked
     * DMR/NXDN96 target. Without it the retune re-queues whatever the front end already had -- after
     * an nxdn48-conventional dwell, a 2400 sym/s 6.25 kHz chain on a 12.5 kHz channel -- and the
     * locked SPS hunt never re-applies over it, because it only rotates among equal-timing profiles. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 0;
    g_trunk_scan_target_count = 2;
    g_trunk_scan_active_p25_target = 0;
    park_gfsk(4800);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 2400;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_6K25;
    g_rtl_ted_sps = 20;
    g_rtl_pending_active = 0;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 461112500, 10, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_symbol_levels == 4);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_12K5);
    assert(g_rtl_ted_sps == 10);
    /* The chain follows the parked target; the lock keeps owning symbol slicing. */
    assert(state->rf_mod == 0);
    rtl_stream_clear_pending_retune_profile();

    /* Same on the trunk-CC path under -mq: a parked GFSK target must not inherit the previous P25
     * target's CQPSK demod and C4FM-family filter. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 1;
    g_trunk_scan_target_count = 2;
    g_trunk_scan_active_p25_target = 0;
    park_gfsk(4800);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_ted_sps = 10;
    g_rtl_pending_active = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 452000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_symbol_levels == 4);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_12K5);
    assert(g_rtl_ted_sps == 10);
    assert(state->rf_mod == 1);
    rtl_stream_clear_pending_retune_profile();

    /* Outside trunk scan the fall-through still owns a locked non-GFSK session: the coordinator
     * answers 0, rf_mod != 2, and the retune re-queues the front end's current chain unchanged. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 0;
    g_trunk_scan_target_count = 0;
    g_trunk_scan_active_p25_target = 0;
    park_gfsk(0);
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    g_rtl_ted_sps = 8;
    g_rtl_pending_active = 0;
    assert(dsd_engine_scan_tune_to_freq(opts, state, 461112500, 10, 0, NULL) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_symbol_levels == 4);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    assert(g_rtl_ted_sps == 10);
    rtl_stream_clear_pending_retune_profile();

    /* Trunk-scan RTL retunes queue the active target/global gain with the
     * demod profile so gain changes happen at the retune boundary. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_scan_enabled = 1;
    opts->rtl_gain_value = 27;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 2;
    g_trunk_scan_target_count = 2;
    g_trunk_scan_saved_autogain_is_set = 1;
    g_trunk_scan_saved_autogain_on = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rtl_stream_clear_pending_retune_profile();
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 453000000, 10, UINT64_C(0x10))
           == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(g_rtl_pending_active == 1);
    assert(g_rtl_pending_tuner_gain_is_set == 1);
    assert(g_rtl_pending_tuner_gain_tenth_db == 270);
    assert(g_rtl_pending_tuner_gain_is_auto == 0);
    assert(g_rtl_pending_tuner_autogain_is_set == 1);
    assert(g_rtl_pending_tuner_autogain_on == 0);
    rtl_stream_clear_pending_retune_profile();

    /* A manual gain past what int tenths hold asks for the top step: held at INT_MAX tenths, never wrapped. */
    opts->rtl_gain_value = INT_MAX;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 453000000, 10, UINT64_C(0x12))
           == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(g_rtl_pending_tuner_gain_is_set == 1);
    assert(g_rtl_pending_tuner_gain_tenth_db == INT_MAX);
    assert(g_rtl_pending_tuner_gain_is_auto == 0);
    rtl_stream_clear_pending_retune_profile();
    opts->rtl_gain_value = INT_MAX / 10;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 453000000, 10, UINT64_C(0x13))
           == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(g_rtl_pending_tuner_gain_tenth_db == (INT_MAX / 10) * 10);
    assert(g_rtl_pending_tuner_gain_is_auto == 0);

    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_scan_enabled = 1;
    opts->rtl_gain_value = 0;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 2;
    g_trunk_scan_target_count = 2;
    g_trunk_scan_saved_autogain_is_set = 1;
    g_trunk_scan_saved_autogain_on = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rtl_stream_clear_pending_retune_profile();
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 453500000, 10, UINT64_C(0x11))
           == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(g_rtl_pending_active == 1);
    assert(g_rtl_pending_tuner_gain_is_set == 1);
    assert(g_rtl_pending_tuner_gain_is_auto == 1);
    assert(g_rtl_pending_tuner_autogain_is_set == 1);
    assert(g_rtl_pending_tuner_autogain_on == 1);
    g_trunk_scan_target_count = 0;
    g_trunk_scan_saved_autogain_is_set = 0;
    g_trunk_scan_saved_autogain_on = 0;
    rtl_stream_clear_pending_retune_profile();

    /* Deferred RTL voice retunes must roll back the demod profile/TED changes
     * prepared for the requested channel. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 1;
    state->p25_p2_active_slot = 0;
    state->p25_vc_cqpsk_override = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_DEFERRED;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    g_rtl_ted_sps = 5;
    g_rtl_pending_active = 0;
    g_frame_sync_reset_calls = 0;
    g_p25p2_frame_reset_calls = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 855000000, 4, 0U) == DSD_TRUNK_TUNE_RESULT_DEFERRED);
    assert(opts->trunk_is_tuned == 0);
    assert(state->trunk_vc_freq[0] == 0);
    assert(state->p25_vc_cqpsk_override == 1);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    assert(g_rtl_ted_sps == 5);
    assert(g_rtl_pending_active == 0);
    assert(g_frame_sync_reset_calls == 0);
    assert(g_p25p2_frame_reset_calls == 0);

    /* Accepted RTL timeouts keep active demod settings unchanged until the
     * controller reaches the retune boundary, while preserving the requested
     * profile for that queued hardware request. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 1;
    state->p25_p2_active_slot = 0;
    state->p25_vc_cqpsk_override = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    state->sps_hunt_counter = 11;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    g_rtl_ted_sps = 5;
    g_rtl_pending_active = 0;
    g_frame_sync_reset_calls = 0;
    g_p25p2_frame_reset_calls = 0;
    const uint64_t voice_request_id = UINT64_C(0x1122334455667788);
    g_rtl_tagged_tune_calls = 0;
    g_rtl_last_request_id = 0U;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 855000000, 8, voice_request_id)
           == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(g_rtl_tagged_tune_calls == 1);
    assert(g_rtl_last_request_id == voice_request_id);
    assert(opts->trunk_is_tuned == 1);
    assert(state->trunk_vc_freq[0] == 855000000);
    assert(state->p25_vc_cqpsk_override == -1);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    assert(state->sps_hunt_counter == 0);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    assert(g_rtl_ted_sps == 5);
    assert(g_rtl_pending_active == 1);
    assert(g_rtl_pending_cqpsk == 1);
    assert(g_rtl_pending_symbol_rate_hz == 6000);
    assert(g_rtl_pending_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(g_rtl_pending_ted_sps == 8);
    assert(g_frame_sync_reset_calls == 1);
    assert(g_p25p2_frame_reset_calls == 1);

    /* Accepted RTL CC timeouts likewise leave the active demod settings alone
     * until the controller applies the queued control-channel profile. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 0;
    state->p25_cc_is_tdma = 1;
    state->trunk_cc_freq = 851000000;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    state->sps_hunt_counter = 13;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    g_rtl_ted_sps = 5;
    g_rtl_pending_active = 0;
    g_frame_sync_reset_calls = 0;
    const uint64_t cc_request_id = UINT64_C(0x8877665544332211);
    g_rtl_tagged_tune_calls = 0;
    g_rtl_last_request_id = 0U;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 4, cc_request_id)
           == DSD_TRUNK_TUNE_RESULT_PENDING);
    assert(g_rtl_tagged_tune_calls == 1);
    assert(g_rtl_last_request_id == cc_request_id);
    assert(state->rf_mod == 1);
    assert(state->trunk_cc_freq == 852000000);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    assert(state->sps_hunt_counter == 0);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    assert(g_rtl_ted_sps == 5);
    assert(g_rtl_pending_active == 1);
    assert(g_rtl_pending_cqpsk == 1);
    assert(g_rtl_pending_symbol_rate_hz == 6000);
    assert(g_rtl_pending_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(g_rtl_pending_ted_sps == 4);
    assert(g_frame_sync_reset_calls == 1);

    /* Empty trunk-scan modulation preserves the explicit runtime CQPSK mode. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(&g_runtime_config, 0, sizeof(g_runtime_config));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->p25_cc_is_tdma = 0;
    g_runtime_config_is_set = 1;
    g_runtime_config.cqpsk_is_set = 1;
    g_runtime_config.cqpsk_enable = 1;
    g_trunk_scan_active_p25_target = 1;
    g_trunk_scan_active_p25_cqpsk_is_set = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 6000;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_pending_active = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852250000, 5, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 1);

    /* Explicit target C4FM overrides a globally forced CQPSK runtime mode. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->p25_cc_is_tdma = 0;
    g_runtime_config_is_set = 1;
    g_runtime_config.cqpsk_is_set = 1;
    g_runtime_config.cqpsk_enable = 1;
    g_trunk_scan_active_p25_cqpsk_is_set = 1;
    g_trunk_scan_active_p25_cqpsk_enable = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 6000;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_pending_active = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852500000, 5, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 0);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);

    /* Target modulation overrides must also apply to P25P2 voice retunes.
     * A C4FM/auto CC target can still grant TDMA voice, which must switch the
     * RTL demod chain to CQPSK even when runtime config explicitly set CQPSK. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(&g_runtime_config, 0, sizeof(g_runtime_config));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 1;
    state->p25_p2_active_slot = 0;
    state->p25_vc_cqpsk_pref = -1;
    state->p25_vc_cqpsk_override = -1;
    g_runtime_config_is_set = 1;
    g_runtime_config.cqpsk_is_set = 1;
    g_runtime_config.cqpsk_enable = 1;
    g_trunk_scan_active_p25_cqpsk_is_set = 1;
    g_trunk_scan_active_p25_cqpsk_enable = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    g_rtl_pending_active = 0;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 8, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_pending_active == 0);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_symbol_rate_hz == 6000);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);

    /* Explicit target CQPSK overrides a globally disabled CQPSK runtime mode. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(&g_runtime_config, 0, sizeof(g_runtime_config));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_scan_enabled = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->rf_mod = 0;
    state->synctype = DSD_SYNC_DMR_BS_DATA_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->p25_cc_is_tdma = 0;
    g_runtime_config_is_set = 1;
    g_runtime_config.cqpsk_is_set = 1;
    g_runtime_config.cqpsk_enable = 0;
    g_trunk_scan_active_p25_cqpsk_is_set = 1;
    g_trunk_scan_active_p25_cqpsk_enable = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 0;
    g_rtl_symbol_rate_hz = 4800;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
    g_rtl_pending_active = 0;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852750000, 5, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 1);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    g_runtime_config_is_set = 0;
    g_trunk_scan_active_p25_target = 0;
    g_trunk_scan_active_p25_cqpsk_is_set = 0;

    /* Simulcast P25P2 voice return to a P25P1 CQPSK control channel applies
     * the 4800 sps CQPSK profile only after the RTL retune succeeds. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    opts->mod_qpsk = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_freq = 851000000;
    state->trunk_cc_freq = 851000000;
    state->p25_cc_is_tdma = 0;
    state->p25_p2_active_slot = 0;
    state->rf_mod = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    state->sps_hunt_counter = 19;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 6000;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_ted_sps = 8;
    g_rtl_pending_active = 0;
    g_frame_sync_reset_calls = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(opts->trunk_is_tuned == 0);
    assert(state->rf_mod == 1);
    assert(state->samplesPerSymbol == 10);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
    assert(state->sps_hunt_counter == 0);
    assert(g_rtl_pending_active == 0);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    assert(g_rtl_ted_sps == 10);
    assert(g_frame_sync_reset_calls == 1);

    /* Issue #423: under AUTO an FDMA control channel was pinned to C4FM on every tune, so a
     * P25p1 LSM site could never keep the CQPSK chain it had just decoded on. Once a NID has
     * validated through that chain the return-to-CC restores it without -mq. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_freq = 851000000;
    state->trunk_cc_freq = 851000000;
    state->p25_cc_is_tdma = 0;
    state->p25_p2_active_slot = 0;
    state->p25_p1_validated_rf_mod = 1;
    state->rf_mod = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 6000;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_ted_sps = 8;
    g_rtl_pending_active = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 1);
    assert(state->samplesPerSymbol == 10);
    assert(state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);

    /* The counter-case that rules out simply preserving rf_mod: a C4FM control channel with
     * P25p2 TDMA voice channels leaves rf_mod at 1 when the grant ends, and the control channel
     * must still come back on C4FM. Nothing validated a P25p1 NID through CQPSK here. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_freq = 851000000;
    state->trunk_cc_freq = 851000000;
    state->p25_cc_is_tdma = 0;
    state->p25_p2_active_slot = 0;
    state->p25_p1_validated_rf_mod = -1;
    state->rf_mod = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 6000;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_pending_active = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 0);
    assert(g_rtl_cqpsk_enable == 0);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);

    /* An explicit CLI modulation lock still owns the decision. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    opts->trunk_is_tuned = 1;
    opts->mod_cli_lock = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_freq = 851000000;
    state->trunk_cc_freq = 851000000;
    state->p25_cc_is_tdma = 0;
    state->p25_p1_validated_rf_mod = 1;
    state->rf_mod = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_cqpsk_enable = 1;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_pending_active = 0;
    assert(dsd_engine_return_to_cc_request(opts, state, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 0);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);

    /* The CC-tune path stages the same decision, so a CC hunt lands on the learned chain. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_is_tdma = 0;
    state->p25_p1_validated_rf_mod = 1;
    state->lastsynctype = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_pending_active = 0;
    g_rtl_pending_cqpsk = -1;
    g_rtl_pending_channel_profile = -1;
    assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(state->rf_mod == 1);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    rtl_stream_clear_pending_retune_profile();

    /* A P25p1 FDMA voice grant carries no modulation of its own -- it inherits the control
     * channel's -- so on an LSM site the voice channel reaches CQPSK too. */
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->trunk_enable = 1;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->p25_cc_is_tdma = 0;
    state->p25_p1_validated_rf_mod = 1;
    state->p25_p2_active_slot = -1;
    state->rf_mod = 1;
    state->lastsynctype = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_pending_active = 0;
    g_rtl_pending_cqpsk = -1;
    g_rtl_pending_channel_profile = -1;
    assert(dsd_engine_trunk_tune_to_freq_request(opts, state, 853000000, 10, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
    assert(g_rtl_cqpsk_enable == 1);
    assert(g_rtl_symbol_rate_hz == 4800);
    assert(g_rtl_channel_profile == RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    rtl_stream_clear_pending_retune_profile();
    /* Manual CC selection may interrupt P2 voice. CC type, including the
     * unknown/4800 fallback, must win over the active voice slot and rate. */
    for (int cc_type = -1; cc_type <= 1; cc_type++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->audio_in_type = AUDIO_IN_RTL;
        opts->trunk_enable = 1;
        opts->trunk_is_tuned = 1;
        opts->frame_p25p1 = opts->frame_p25p2 = opts->frame_dmr = 1;
        state->rtl_ctx = (RtlSdrContext*)state;
        state->p25_cc_is_tdma = cc_type;
        state->p25_p2_active_slot = 1;
        state->synctype = state->lastsynctype = DSD_SYNC_P25P2_POS;
        state->rf_mod = 1;
        state->p25_p1_validated_rf_mod = -1;
        g_rtl_tune_result = RTL_STREAM_TUNE_OK;
        g_rtl_symbol_rate_hz = 6000;
        g_rtl_ted_sps = 8;
        g_rtl_pending_active = 0;
        const int sps = cc_type == 1 ? 8 : 10;
        assert(dsd_engine_trunk_tune_to_cc_request(opts, state, 852000000, sps, 0U) == DSD_TRUNK_TUNE_RESULT_OK);
        assert(g_rtl_symbol_rate_hz == (cc_type == 1 ? 6000 : 4800));
        assert(g_rtl_ted_sps == sps);
        assert(g_rtl_channel_profile
               == (cc_type == 1 ? RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK : RTL_STREAM_CHANNEL_PROFILE_P25_C4FM));
        rtl_stream_clear_pending_retune_profile();
    }
#endif

#ifdef USE_RADIO
    test_trunked_targets_after_an_analog_target_keep_their_cqpsk(opts, state);
    test_simplex_targets_queue_their_landing_chain(opts, state);
    test_gfsk_retune_decides_its_family_once(opts, state);
    test_chain_comparison_in_flight_tunes_on_the_leading_chain(opts, state);
    test_chain_comparison_watchdog_tune_leaves_it_to_the_decoder(opts, state);
    test_off_thread_tune_reads_the_decision_once(opts, state);
    test_chain_comparison_watchdog_tunes_race_the_hunt(opts, state);
    test_trunk_retune_forgets_sync_join_histories(opts, state);
    test_p25_grants_are_timed_where_they_land(opts, state);
#endif
    test_p25_grant_reset_follows_the_slot_on_rigctl(opts, state);
    test_unpicked_return_keeps_the_operator_demodulator(opts, state);
#ifdef USE_RADIO
    test_radio_landing_follows_one_choice(opts, state);
    test_radio_grant_follows_the_override(opts, state);
#endif

    dsd_decode_clock_use_system();
#ifdef USE_RADIO
    test_rigctl_rtl_landing_says_whether_the_peer_moved();
#endif
    printf("ENGINE_TRUNK_RETUNE_REGRESSION: OK\n");
    free(state);
    free(opts);
    return 0;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif

void
dsd_trunk_tuning_request_publish(uint64_t request_id, dsd_trunk_tune_result result) {
    (void)request_id;
    (void)result;
}
