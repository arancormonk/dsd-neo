// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Fakes, link-time wraps and helpers the ENGINE_NO_CARRIER_RESET cases share. */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/tetra/tetra.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "no_carrier_reset_fixture.h"
#include "tetra_test_burst.h"

#ifdef DSD_NEO_TEST_RTL_WRAP
#include <dsd-neo/core/channel_label.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include "engine_test_support.h"
#include "tetra_test_pdu.h"
#endif

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
#include "manual_tune_pending.h"
#include "scan_quiet.h"
#endif

/* Most GNU ld --wrap entry points in this file have no prototypes: only the linker calls them. The few the cases also
 * call directly are declared in no_carrier_reset_fixture.h. */
#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s failed\n", tag);
        return 1;
    }
    return 0;
}

#ifdef USE_RADIO
int
fake_rtl_fsk_output_kind(void) {
    return RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR;
}
#endif

int g_p25p2_blocks = 0;

static void
count_p25p2_block(const dsd_opts* opts, dsd_state* state, size_t bytes, const void* data) {
    (void)opts;
    (void)state;
    (void)bytes;
    (void)data;
    g_p25p2_blocks++;
}

/* One clear P25 Phase 2 frame queued for slot 1's active call, with its blocks counted through the UDP hook. */
void
stage_p25p2_frame(dsd_opts* opts, dsd_state* state) {
    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_P25P2_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 100U,
        .policy_target_id = 100U,
        .ota_source_id = 1000U,
    };
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    opts->audio_out = 1;
    opts->audio_out_type = 8;
    opts->pulse_digi_rate_out = 8000;
    opts->pulse_digi_out_channels = 2;
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    state->p25_p2_audio_allowed[0] = 1;
    for (int i = 0; i < 160; i++) {
        state->s_l[i] = 1000;
    }
    state->mbe_short_silenced[0] = 0U;
    dsd_p25p2_playout_reset(state, -1);
    dsd_p25p2_playout_stage(opts, state, 0, 0, 1U, NULL);
    g_p25p2_blocks = 0;
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast = count_p25p2_block});
}

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
int g_check_p25_tick_guard = 0;

int
p25_tick_guard_is_held(void) {
    if (!p25_sm_tick_guard_try_enter()) {
        return 1;
    }
    p25_sm_tick_guard_leave();
    return 0;
}

#endif

#ifdef DSD_NEO_TEST_RTL_WRAP
#ifdef USE_RADIO
int g_p25_tick_guard_held_during_tune = 0;
int g_rtl_tune_calls = 0;
uint32_t g_rtl_tune_freq = 0;
int g_rtl_tune_result = RTL_STREAM_TUNE_OK;
/* A frequency whose next tune fails, once (0: none). */
uint32_t g_rtl_fail_once_hz = 0U;
/* The centre the fake controller last applied, which rtl_stream_get_last_applied_freq() reports (0: none known). */
uint32_t g_rtl_last_applied_hz = 0U;
int g_rtl_output_rate = 48000;
int g_rtl_cqpsk_enable = 0;
int g_rtl_symbol_rate_hz = 6000;
int g_rtl_symbol_levels = 4;
int g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
int g_rtl_ted_sps = 8;
int g_rtl_ted_sps_override = 8;
int g_rtl_fsk_reacquire_requests = 0;
int g_pending_active = 0;
static uint32_t g_pending_target_freq_hz = 0;
static int g_pending_cqpsk = -1;
static int g_pending_symbol_rate_hz = 0;
static int g_pending_symbol_levels = 0;
static int g_pending_channel_profile = 0;
static int g_pending_ted_sps = 0;
static int g_pending_ted_override = 0;
/* The receive family a retune profile carries (issue #526): -1 none, else dsd_rx_family. */
static int g_pending_analog_family = -1;
static int g_pending_analog_kind = 0;
static int g_pending_analog_width_hz = 0;
/* Whether the digital family attached says the profile's CQPSK state is the target's own (issue #583). */
static int g_pending_cqpsk_explicit = 0;
int g_refuse_analog_profile = 0;
int g_analog_attach_calls = 0;
/* What the fake front end runs: the analog family (monitor output) or not, and its width. */
int g_rtl_analog_family = 0;
int g_rtl_analog_width_hz = 0;
int g_request_demod_calls = 0;
/* The DSP rate the fake stream publishes for analog requests (0: none), and the widest analog width it was asked for. */
int g_rtl_request_rate_hz = 0;
int g_analog_attach_max_width_hz = 0;
/* How often the stream was asked for the AM monitor, and how often it tuned g_rtl_watch_freq (0: none watched). */
int g_analog_attach_am_calls = 0;
uint32_t g_rtl_watch_freq = 0;
int g_rtl_watch_tunes = 0;
/* 1: the output rate follows the family, the analog monitor at 48 kHz and the digital family at 24 kHz (bw=24). */
int g_rtl_family_rates = 0;
/* Issue #583: the output rate the fake front end lands the digital family at (0: as g_rtl_family_rates says), for a
 * front end whose live rate is not the one a switch to the digital family lands on. */
int g_rtl_digital_landing_rate = 0;
/* Issue #806: the complex rate the fake front end runs at, for a front end whose output resampler moves its digital
 * output off it (0: the digital family's output rate). */
int g_rtl_complex_rate_hz = 0;
/* Issue #583: the live receive-family requests the fake stream has accepted, the count a retune profile recorded when
 * its family was attached (a request made since supersedes that family, rtl_stream_retune_family_superseded()), and a
 * live analog request (a width edit) still waiting for the demod thread. */
static int g_live_family_requests = 0;
static int g_pending_family_requests = 0;
int g_rtl_analog_request_queued = 0;
static int g_rtl_analog_request_width_hz = 0;
/* Issue #583: the cqpsk_explicit argument of the last digital-family output-rate query (-1: none since the reset),
 * asked by the tuning side straight from the stream, and by the decoder through the metrics hooks. */
int g_stream_rate_explicit = -1;
int g_hook_rate_explicit = -1;
/* The cqpsk_enable argument of the decoder's last digital-family output-rate query (-1: none since the reset). */
int g_hook_rate_cqpsk = -1;
/* Issue #583: 1 makes the tune in flight complete FAILED the next time the tuning side reads the front end back, which
 * it does before it prepares a retune (dsd_engine_rtl_profile_snapshot_capture()): after the decoder has timed the
 * target that retune is for, and before the tuning side decides the family the retune carries. */
int g_fail_in_flight_at_tune_snapshot = 0;
/* Issue #583: what the stream answered the decoder's last timing of a row, through the metrics hooks (-1: no timing
 * asked since the reset), and how often the tuning side then found work outstanding that lands a family where that
 * timing had not: a rise from 0 to 1 between a row's timing and a retune, which only such work the decoder thread
 * queued in between could make (dsd_engine_retune_lands_digital_family()). */
int g_timing_after_pending = -1;
int g_tuning_rises_after_timing = 0;

/* 1: a tune that times out stays outstanding, as the controller still owns it: the first is the one it took, a later
 * one waits queued behind it and replaces one already queued (a queued retune coalesces with the next). They land in
 * that order before the next tune that completes, or when a case lands them (land_outstanding_tunes()). */
int g_rtl_timeout_outstanding = 0;
fake_retune g_retune_in_flight;
fake_retune g_retune_queued;
static uint32_t g_tune_log_freq[FAKE_TUNE_LOG_MAX];
int g_tune_log_family[FAKE_TUNE_LOG_MAX];
int g_tune_log_cqpsk[FAKE_TUNE_LOG_MAX];
int g_tune_log_explicit[FAKE_TUNE_LOG_MAX];
static int g_tune_log_count = 0;

void
reset_rtl_profile_fakes(void) {
    g_rtl_tune_calls = 0;
    g_rtl_tune_freq = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    g_rtl_fail_once_hz = 0U;
    g_rtl_last_applied_hz = 0U;
    g_rtl_output_rate = 48000;
    g_rtl_cqpsk_enable = 1;
    g_rtl_symbol_rate_hz = 6000;
    g_rtl_symbol_levels = 4;
    g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    g_rtl_ted_sps = 8;
    g_rtl_ted_sps_override = 8;
    g_rtl_fsk_reacquire_requests = 0;
    g_pending_active = 0;
    g_pending_target_freq_hz = 0;
    g_pending_cqpsk = -1;
    g_pending_symbol_rate_hz = 0;
    g_pending_symbol_levels = 0;
    g_pending_channel_profile = 0;
    g_pending_ted_sps = 0;
    g_pending_ted_override = 0;
    g_pending_analog_family = -1;
    g_pending_analog_kind = 0;
    g_pending_analog_width_hz = 0;
    g_pending_cqpsk_explicit = 0;
    g_refuse_analog_profile = 0;
    g_analog_attach_calls = 0;
    g_rtl_analog_family = 0;
    g_rtl_analog_width_hz = 0;
    g_request_demod_calls = 0;
    g_rtl_request_rate_hz = 0;
    g_analog_attach_max_width_hz = 0;
    g_analog_attach_am_calls = 0;
    g_rtl_watch_freq = 0;
    g_rtl_watch_tunes = 0;
    g_rtl_family_rates = 0;
    g_live_family_requests = 0;
    g_pending_family_requests = 0;
    g_rtl_analog_request_queued = 0;
    g_rtl_analog_request_width_hz = 0;
    g_stream_rate_explicit = -1;
    g_hook_rate_explicit = -1;
    g_hook_rate_cqpsk = -1;
    g_rtl_digital_landing_rate = 0;
    g_rtl_complex_rate_hz = 0;
    g_fail_in_flight_at_tune_snapshot = 0;
    g_timing_after_pending = -1;
    g_tuning_rises_after_timing = 0;
    g_rtl_timeout_outstanding = 0;
    g_retune_in_flight = (fake_retune){0};
    g_retune_queued = (fake_retune){0};
    g_tune_log_count = 0;
    g_check_p25_tick_guard = 0;
    g_p25_tick_guard_held_during_tune = 0;
}
#endif

// Rigctl needs a success path here, not just the socket-failure one the rest of the file uses:
// the interesting cases are a hop whose rigctl leg lands and whose RTL leg then does not, and a
// rigctl hop on PCM input, which radio-off builds have too. Failing by default is what the real
// call does on the invalid socket every other case configures.
int g_rigctl_setfreq_ok = 0;
int g_rigctl_setfreq_calls = 0;
/* The rigctl peer's io_control leg, faked: a tune the peer confirms, as io_control_set_freq_tagged() records it (the
   frequency sent, and the decoder's tuner frequency). Only while g_rigctl_io_fake is set and rigctl is in use. */
int g_rigctl_io_fake = 0;
uint32_t g_rigctl_io_freq = 0U;

long int g_rigctl_setfreq_freq = 0;
/* The frequency the stand-in peer last confirmed (RigctlConfirmedFreq()), which the legacy leg's cache holds on: every
   stand-in failure is a complete refusal, which leaves it. */
uint32_t g_rigctl_confirmed_hz = 0U;
/* What a rigctl tune and a frame dispatch report to the P25 watchdog read case (test_live_p25_beat_in_a_read()). */
void (*g_setfreq_observer)(long int freq) = NULL;
/* What a sleep on the decoder thread reports to the pending-return case (the time a tune lands in). */
void (*g_sleep_observer)(void) = NULL;
int (*g_process_frame_observer)(const dsd_opts* opts, const dsd_state* state) = NULL;
// The -B requests the legacy rigctl leg makes (issue #589); the peer takes each one.
int g_rigctl_setmod_calls = 0;
int g_rigctl_setmod_bw = 0;
// The passband requests it makes on the analog monitor the peer demodulates (issue #621), and whether the peer takes
// them (it does unless a case says otherwise).
int g_rigctl_rowmod_calls = 0;
int g_rigctl_rowmod_kind = -1;
int g_rigctl_rowmod_bw = 0;
int g_rigctl_rowmod_refuse = 0;
// The passbands it marks as the session's (issue #621): the legacy list holds no scan scope.
int g_rigctl_session_marks = 0;
// The requests it makes for a demodulator at a passband through SetModulationKind() (the peer's own passband at 0), the
// last one, and whether the peer refuses them; unrefused ones reach the real client.
int g_rigctl_kindmod_calls = 0;
int g_rigctl_kindmod_kind = -1;
int g_rigctl_kindmod_bw = -1;
int g_rigctl_kindmod_refuse = 0;

// GNU ld --wrap entry points must keep the reserved __wrap_* symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
#ifdef USE_RADIO
/* A scan step's tune supersedes a pending manual tune (issue #671): counted where a case reads it, and superseded for
   real. Wrapped in every build these wraps link, radio support or not: a -Y walk's RTL leg supersedes too (issue
   #644). */
int g_manual_tune_supersedes = 0;
#endif

void
__wrap_dsd_engine_manual_tune_supersede(dsd_state* state) {
#ifdef USE_RADIO
    g_manual_tune_supersedes++;
#endif
    __real_dsd_engine_manual_tune_supersede(state);
}

/* The DMR voice holds and privacy forgets a move makes, counted: every move is judged once. A forget that
   dmr_forget_call_privacy() makes through dmr_forget_call_decryption() inside its own object is not counted again. */
int g_dmr_holds = 0;
int g_dmr_forgets = 0;

void
__wrap_dmr_enc_class_hold(dsd_state* state) {
    g_dmr_holds++;
    __real_dmr_enc_class_hold(state);
}

void
__wrap_dmr_forget_call_privacy(dsd_state* state) {
    g_dmr_forgets++;
    __real_dmr_forget_call_privacy(state);
}

void
__wrap_dmr_forget_call_decryption(dsd_state* state) {
    g_dmr_forgets++;
    __real_dmr_forget_call_decryption(state);
}

#ifdef USE_RADIO
uint32_t
__wrap_rtl_stream_output_rate(const RtlSdrContext* ctx) {
    (void)ctx;
    if (g_rtl_family_rates) {
        return g_rtl_analog_family ? 48000U : 24000U;
    }
    return (uint32_t)g_rtl_output_rate;
}

/* The output rate the fake front end runs @p family at. */
unsigned int
fake_output_rate_for_family(int family) {
    if (family == DSD_RX_FAMILY_DIGITAL && g_rtl_digital_landing_rate > 0) {
        return (unsigned int)g_rtl_digital_landing_rate;
    }
    if (g_rtl_family_rates) {
        return family == DSD_RX_FAMILY_ANALOG ? 48000U : 24000U;
    }
    return (uint32_t)g_rtl_output_rate;
}

unsigned int
__wrap_rtl_stream_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz, int cqpsk_explicit) {
    (void)cqpsk_enable;
    (void)symbol_rate_hz;
    if (family == DSD_RX_FAMILY_DIGITAL) {
        g_stream_rate_explicit = cqpsk_explicit;
    }
    return fake_output_rate_for_family(family);
}

int
__wrap_rtl_stream_get_cqpsk_status(int* cqpsk_enable, int* cqpsk_timing_active) {
    if (cqpsk_enable) {
        *cqpsk_enable = g_rtl_cqpsk_enable;
    }
    if (cqpsk_timing_active) {
        *cqpsk_timing_active = g_rtl_cqpsk_enable ? 1 : 0;
    }
    return 0;
}

int
__wrap_rtl_stream_get_symbol_profile_full(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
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
__wrap_rtl_stream_get_ted_sps(void) {
    return g_rtl_ted_sps;
}

/* Issue #890: the stream's last receive request and what became of it (dsd_engine_scan_tetra_chain_settled_other()):
   none queued, so what the stream publishes is settled, unless a case says a request is still pending. */
uint32_t g_rtl_rx_request_seq = 0U;
int g_rtl_rx_request_outcome = RTL_STREAM_RX_REQUEST_SETTLED;

uint32_t
__wrap_rtl_stream_receive_request_seq(void) {
    return g_rtl_rx_request_seq;
}

int
__wrap_rtl_stream_receive_request_outcome(uint32_t seq) {
    (void)seq;
    return g_rtl_rx_request_outcome;
}

int
__wrap_rtl_stream_get_ted_sps_override(void) {
    if (g_fail_in_flight_at_tune_snapshot) {
        g_fail_in_flight_at_tune_snapshot = 0;
        land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_FAILED);
    }
    return g_rtl_ted_sps_override;
}

void
__wrap_rtl_stream_prepare_retune_profile_for_target_with_gain(uint32_t target_freq_hz, int cqpsk_enable,
                                                              int symbol_rate_hz, int levels, int channel_profile,
                                                              int ted_sps, int persist_ted_override,
                                                              const rtl_stream_retune_gain_profile* gain_profile) {
    (void)gain_profile;
    g_pending_active = 1;
    g_pending_target_freq_hz = target_freq_hz;
    g_pending_cqpsk = cqpsk_enable;
    g_pending_symbol_rate_hz = symbol_rate_hz;
    g_pending_symbol_levels = levels;
    g_pending_channel_profile = channel_profile;
    g_pending_ted_sps = ted_sps;
    g_pending_ted_override = persist_ted_override ? 1 : 0;
    g_pending_cqpsk_explicit = 0;
}

int
__wrap_rtl_stream_prepare_retune_analog_profile_for_target(uint32_t target_freq_hz,
                                                           const rtl_stream_retune_analog_profile* analog) {
    g_analog_attach_calls++;
    if (analog && analog->family == DSD_RX_FAMILY_ANALOG && analog->width_hz > g_analog_attach_max_width_hz) {
        g_analog_attach_max_width_hz = analog->width_hz;
    }
    if (analog && analog->family == DSD_RX_FAMILY_ANALOG && analog->kind == DSD_ANALOG_DEMOD_AM) {
        g_analog_attach_am_calls++;
    }
    if (!analog || (analog->family == DSD_RX_FAMILY_ANALOG && g_refuse_analog_profile)) {
        return -1;
    }
    if (!g_pending_active || g_pending_target_freq_hz != target_freq_hz) {
        g_pending_active = 1;
        g_pending_target_freq_hz = target_freq_hz;
        g_pending_cqpsk = -1;
        g_pending_symbol_rate_hz = 0;
        g_pending_ted_sps = 0;
    }
    g_pending_analog_family = analog->family;
    g_pending_analog_kind = analog->kind;
    g_pending_analog_width_hz = analog->width_hz;
    g_pending_cqpsk_explicit = (analog->family == DSD_RX_FAMILY_DIGITAL && analog->cqpsk_explicit) ? 1 : 0;
    g_pending_family_requests = g_live_family_requests;
    return 0;
}

int
__wrap_rtl_stream_analog_family_active(void) {
    return g_rtl_analog_family;
}

/* Whether the outstanding tune @p r lands the analog family: it carries it for the target it tunes, and no live family
 * request superseded it. */
int
fake_retune_lands_analog(const fake_retune* r) {
    return r->active && r->profile.active && (r->profile.target_freq_hz == 0U || r->profile.target_freq_hz == r->freq)
           && r->profile.analog_family == DSD_RX_FAMILY_ANALOG && r->profile.family_requests == g_live_family_requests;
}

/* Whether the outstanding tune @p r lands a receive family, either one: it carries it for the target it tunes, and no
 * live family request superseded it. The digital family lands where the stream predicts its landing even on a front
 * end already digital (issue #583). */
static int
fake_retune_lands_family(const fake_retune* r) {
    return r->active && r->profile.active && (r->profile.target_freq_hz == 0U || r->profile.target_freq_hz == r->freq)
           && r->profile.analog_family >= 0 && r->profile.family_requests == g_live_family_requests;
}

/* The stream's union (issue #583): the analog family published, or a family landed by a tune the controller still
 * owns, or the analog family asked for by a live request still queued. With nothing outstanding it answers as the live
 * family does. */
int
fake_family_landing_after_pending(void) {
    const int outstanding = fake_retune_lands_family(&g_retune_in_flight) || fake_retune_lands_family(&g_retune_queued)
                            || g_rtl_analog_request_queued;
    return (g_rtl_analog_family || outstanding) ? 1 : 0;
}

/* The tuning side's read (trunk_tuning.c asks the stream itself), which notes a rise since the decoder's last timing. */
int
__wrap_rtl_stream_family_landing_after_pending(void) {
    const int answer = fake_family_landing_after_pending();
    if (answer && g_timing_after_pending == 0) {
        g_tuning_rises_after_timing++;
    }
    return answer;
}

int
__wrap_rtl_stream_get_request_rate_hz(void) {
    return g_rtl_request_rate_hz;
}

/* When the fake stream's input came back from the last retune's mute (rtl_stream_input_listening_since_ns()): 0 none,
   -1 still muted, 1 at g_rtl_listening_since_ns. */
int g_rtl_listening_rc;
uint64_t g_rtl_listening_since_ns;

int
__wrap_rtl_stream_input_listening_since_ns(uint64_t* out_ns) {
    if (g_rtl_listening_rc > 0 && out_ns) {
        *out_ns = g_rtl_listening_since_ns;
    }
    return g_rtl_listening_rc;
}

/* The complex rate the fake front end runs at (issue #806): g_rtl_complex_rate_hz, else its digital family's rate,
 * which no resampler moves then, as on an RTL-SDR; the analog monitor resamples only its output. */
int
__wrap_rtl_stream_get_complex_rate_hz(void) {
    return g_rtl_complex_rate_hz > 0 ? g_rtl_complex_rate_hz : (int)fake_output_rate_for_family(DSD_RX_FAMILY_DIGITAL);
}

int
__wrap_rtl_stream_get_analog_profile(int* out_kind, int* out_width_hz, int* out_lpf_on) {
    if (out_kind) {
        *out_kind = DSD_ANALOG_DEMOD_FM;
    }
    if (out_width_hz) {
        *out_width_hz = g_rtl_analog_family ? g_rtl_analog_width_hz : 0;
    }
    if (out_lpf_on) {
        *out_lpf_on = g_rtl_analog_family;
    }
    return g_rtl_analog_family;
}

int
__wrap_rtl_stream_request_demod_profile(int cqpsk_enable, int symbol_rate_hz, int levels, int channel_profile,
                                        int ted_sps, int ted_sps_is_override) {
    (void)cqpsk_enable;
    (void)symbol_rate_hz;
    (void)levels;
    (void)channel_profile;
    (void)ted_sps;
    (void)ted_sps_is_override;
    g_request_demod_calls++;
    return 0;
}

void
__wrap_rtl_stream_clear_pending_retune_profile(void) {
    g_pending_analog_family = -1;
    g_pending_cqpsk_explicit = 0;
    g_pending_active = 0;
    g_pending_target_freq_hz = 0;
    g_pending_cqpsk = -1;
    g_pending_symbol_rate_hz = 0;
    g_pending_symbol_levels = 0;
    g_pending_channel_profile = 0;
    g_pending_ted_sps = 0;
    g_pending_ted_override = 0;
}

/* Issue #890: a stream that lands every symbol profile on the FSK discriminator with the wide filter, whatever the
   tune asked for (a case's knob). */
int g_rtl_force_fsk_chain = 0;
/* Issue #890: the TED samples per symbol every landing applies, whatever the tune asked for (0: the tune's). */
int g_rtl_force_ted_sps = 0;

void
apply_pending_profile(uint32_t target_freq_hz) {
    if (!g_pending_active) {
        return;
    }
    if (g_pending_target_freq_hz != 0 && g_pending_target_freq_hz != target_freq_hz) {
        return;
    }
    /* The family switch lands before the symbol profile, and the analog family takes none of it. */
    const int family = g_pending_analog_family;
    g_pending_analog_family = -1;
    if (family >= 0 && g_pending_family_requests != g_live_family_requests) {
        /* A live family request made since the family was attached supersedes it: the retune lands neither the family
           nor the symbol profile queued with it. */
        g_pending_active = 0;
        g_pending_target_freq_hz = 0;
        return;
    }
    if (family >= 0) {
        /* A family that lands retires the live request still queued from before it was attached. */
        g_rtl_analog_request_queued = 0;
    }
    if (family == DSD_RX_FAMILY_ANALOG) {
        g_rtl_analog_family = 1;
        g_rtl_analog_width_hz = g_pending_analog_width_hz;
        g_pending_active = 0;
        g_pending_target_freq_hz = 0;
        return;
    }
    if (family == DSD_RX_FAMILY_DIGITAL) {
        g_rtl_analog_family = 0;
    }
    if (g_pending_cqpsk >= 0) {
        g_rtl_cqpsk_enable = g_pending_cqpsk ? 1 : 0;
    }
    if (g_pending_symbol_rate_hz > 0) {
        g_rtl_symbol_rate_hz = g_pending_symbol_rate_hz;
        g_rtl_symbol_levels = g_pending_symbol_levels;
        g_rtl_channel_profile = g_pending_channel_profile;
    }
    if (g_rtl_force_fsk_chain) {
        g_rtl_cqpsk_enable = 0;
        g_rtl_channel_profile = RTL_STREAM_CHANNEL_PROFILE_WIDE;
    }
    if (g_pending_ted_sps > 0) {
        g_rtl_ted_sps = g_pending_ted_sps;
        g_rtl_ted_sps_override = g_pending_ted_override ? g_pending_ted_sps : 0;
    }
    if (g_rtl_force_ted_sps > 0) {
        g_rtl_ted_sps = g_rtl_force_ted_sps;
        g_rtl_ted_sps_override = 0;
    }
    g_pending_active = 0;
    g_pending_target_freq_hz = 0;
}

/* The profile the fake stream has queued, which the fake controller takes (the queue is left empty). */
static fake_retune_profile
fake_take_pending_profile(void) {
    const fake_retune_profile profile = {
        g_pending_active,         g_pending_target_freq_hz,  g_pending_cqpsk,           g_pending_symbol_rate_hz,
        g_pending_symbol_levels,  g_pending_channel_profile, g_pending_ted_sps,         g_pending_ted_override,
        g_pending_analog_family,  g_pending_analog_kind,     g_pending_analog_width_hz, g_pending_family_requests,
        g_pending_cqpsk_explicit,
    };
    __wrap_rtl_stream_clear_pending_retune_profile();
    return profile;
}

static void
fake_put_pending_profile(const fake_retune_profile* profile) {
    g_pending_active = profile->active;
    g_pending_target_freq_hz = profile->target_freq_hz;
    g_pending_cqpsk = profile->cqpsk;
    g_pending_symbol_rate_hz = profile->symbol_rate_hz;
    g_pending_symbol_levels = profile->symbol_levels;
    g_pending_channel_profile = profile->channel_profile;
    g_pending_ted_sps = profile->ted_sps;
    g_pending_ted_override = profile->ted_override;
    g_pending_analog_family = profile->analog_family;
    g_pending_analog_kind = profile->analog_kind;
    g_pending_analog_width_hz = profile->analog_width_hz;
    g_pending_family_requests = profile->family_requests;
    g_pending_cqpsk_explicit = profile->cqpsk_explicit;
}

/* A tune that timed out: the controller took its profile and still owns it (g_rtl_timeout_outstanding). */
static void
hold_outstanding_tune(uint32_t freq, uint64_t request_id) {
    fake_retune* slot = g_retune_in_flight.active ? &g_retune_queued : &g_retune_in_flight;
    const uint64_t replaced = slot->active ? slot->request_id : 0U;
    *slot = (fake_retune){.active = 1, .freq = freq, .request_id = request_id, .coalesced_request_id = replaced};
    slot->profile = fake_take_pending_profile();
}

/* A completion as the engine's callback dispatches it (trunk_tuning_hooks_install.c): a manual tune's ID to the
 * manual-tune slot, every other one to the trunk-tuning ledger. */
static void
fake_publish_completion(uint64_t request_id, dsd_trunk_tune_result result) {
    if ((request_id & RTL_STREAM_TUNE_ID_MANUAL_BIT) != 0U) {
        dsd_engine_manual_tune_completion(request_id, result == DSD_TRUNK_TUNE_RESULT_OK ? RTL_STREAM_TUNE_OK
                                                                                         : RTL_STREAM_TUNE_FAILED);
        return;
    }
    dsd_trunk_tuning_request_publish(request_id, result);
}

/* The controller lands @p r and completes its request with @p result: OK applies its profile to the fake front end,
 * FAILED applies none of it. */
void
land_outstanding_tune(fake_retune* r, dsd_trunk_tune_result result) {
    if (!r->active) {
        return;
    }
    if (result == DSD_TRUNK_TUNE_RESULT_OK) {
        const fake_retune_profile waiting = fake_take_pending_profile();
        fake_put_pending_profile(&r->profile);
        apply_pending_profile(r->freq);
        fake_put_pending_profile(&waiting);
    }
    if (r->coalesced_request_id != 0U) {
        fake_publish_completion(r->coalesced_request_id, result);
    }
    if (r->request_id != 0U) {
        fake_publish_completion(r->request_id, result);
    }
    *r = (fake_retune){0};
}

void
land_outstanding_tunes(dsd_trunk_tune_result result) {
    land_outstanding_tune(&g_retune_in_flight, result);
    land_outstanding_tune(&g_retune_queued, result);
}

/* Record the family attached to the profile a tune of @p freq runs with (-1: none, or no profile for it). */
static void
note_tune_family(uint32_t freq) {
    if (g_tune_log_count >= FAKE_TUNE_LOG_MAX) {
        return;
    }
    const int bound = g_pending_active && (g_pending_target_freq_hz == 0U || g_pending_target_freq_hz == freq);
    g_tune_log_freq[g_tune_log_count] = freq;
    g_tune_log_family[g_tune_log_count] = bound ? g_pending_analog_family : -1;
    g_tune_log_cqpsk[g_tune_log_count] = bound ? g_pending_cqpsk : -2;
    g_tune_log_explicit[g_tune_log_count] =
        (bound && g_pending_analog_family == DSD_RX_FAMILY_DIGITAL) ? g_pending_cqpsk_explicit : -1;
    g_tune_log_count++;
}

/* The last tune of @p freq in the tune log (note_tune_family()), or -1 when it was never tuned. */
int
tune_log_index_for(uint32_t freq) {
    for (int i = g_tune_log_count - 1; i >= 0; i--) {
        if (g_tune_log_freq[i] == freq) {
            return i;
        }
    }
    return -1;
}

/* The family attached to the last tune of @p freq, or -2 when it was never tuned. */
int
tune_family_for(uint32_t freq) {
    const int i = tune_log_index_for(freq);
    return i >= 0 ? g_tune_log_family[i] : -2;
}

/* The CQPSK request of the profile the last tune of @p freq ran with, or -3 when it was never tuned. */
int
tune_cqpsk_for(uint32_t freq) {
    const int i = tune_log_index_for(freq);
    return i >= 0 ? g_tune_log_cqpsk[i] : -3;
}

/* Whether the digital family attached to the last tune of @p freq said its CQPSK state is the target's own (-1: no
 * digital family attached), or -2 when it was never tuned. */
int
tune_explicit_for(uint32_t freq) {
    const int i = tune_log_index_for(freq);
    return i >= 0 ? g_tune_log_explicit[i] : -2;
}

/* A tune that times out whose failure the controller publishes before the synchronous wait returns (issue #644). */
int g_rtl_timeout_failed_first = 0;

static int
fake_rtl_tune(uint32_t center_freq_hz, uint64_t request_id) {
    if (g_check_p25_tick_guard) {
        g_p25_tick_guard_held_during_tune = p25_tick_guard_is_held();
    }
    g_rtl_tune_calls++;
    g_rtl_tune_freq = center_freq_hz;
    if (g_rtl_fail_once_hz != 0U && center_freq_hz == g_rtl_fail_once_hz) {
        g_rtl_fail_once_hz = 0U;
        return RTL_STREAM_TUNE_FAILED;
    }
    if (g_rtl_watch_freq != 0U && center_freq_hz == g_rtl_watch_freq) {
        g_rtl_watch_tunes++;
    }
    note_tune_family(center_freq_hz);
    if (g_rtl_timeout_outstanding && g_rtl_tune_result == RTL_STREAM_TUNE_TIMEOUT) {
        if (g_rtl_timeout_failed_first) {
            fake_publish_completion(request_id, DSD_TRUNK_TUNE_RESULT_FAILED);
            return g_rtl_tune_result;
        }
        hold_outstanding_tune(center_freq_hz, request_id);
        return g_rtl_tune_result;
    }
    if (g_rtl_tune_result == RTL_STREAM_TUNE_OK) {
        /* The controller lands the tunes it still owns first, in order. */
        land_outstanding_tunes(DSD_TRUNK_TUNE_RESULT_OK);
        apply_pending_profile(center_freq_hz);
    }
    return g_rtl_tune_result;
}

/* Stream opens and stops, moved by a case that stops the stream (issue #803). */
uint32_t g_session_generation_bump = 0U;

/* The controller's failure of the tune in flight, published at the stream-session read this many reads from now (0:
   none): a completion that comes between two of the decoder's reads of the record (issue #644). */
int g_fail_in_flight_at_read = 0;

uint32_t
__wrap_rtl_stream_session_generation(void) {
    if (g_fail_in_flight_at_read > 0) {
        g_fail_in_flight_at_read--;
        if (g_fail_in_flight_at_read == 0) {
            land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_FAILED);
        }
    }
    return __real_rtl_stream_session_generation() + g_session_generation_bump;
}

int
__wrap_rtl_stream_get_last_applied_freq(uint32_t* out_freq_hz) {
    if (!out_freq_hz || g_rtl_last_applied_hz == 0U) {
        return -1;
    }
    *out_freq_hz = g_rtl_last_applied_hz;
    return 0;
}

int
__wrap_rtl_stream_tune(RtlSdrContext* ctx, uint32_t center_freq_hz) {
    (void)ctx;
    return fake_rtl_tune(center_freq_hz, 0U);
}

int
__wrap_rtl_stream_tune_tagged(RtlSdrContext* ctx, uint32_t center_freq_hz, uint64_t request_id) {
    (void)ctx;
    return fake_rtl_tune(center_freq_hz, request_id);
}

/* A width edit on the analog target while its retune is outstanding, as a command makes it: a live analog request the
 * demod thread has not taken yet, newer than any family attached so far. */
void
fake_live_width_request(int width_hz) {
    g_live_family_requests++;
    g_rtl_analog_request_queued = 1;
    g_rtl_analog_request_width_hz = width_hz;
}

/* The demod thread's next block boundary: it takes the live request still queued. */
void
fake_demod_boundary(void) {
    if (g_rtl_analog_request_queued) {
        g_rtl_analog_family = 1;
        g_rtl_analog_width_hz = g_rtl_analog_request_width_hz;
        g_rtl_analog_request_queued = 0;
    }
}

int
__wrap_rtl_stream_request_fsk_reacquire(void) {
    g_rtl_fsk_reacquire_requests++;
    return 1;
}
#endif
static int g_frame_script = 0;
static int g_frame_syncs_left = 0;
/* The sync type the scripted hunt finds after the first frame. */
int g_frame_sync_type = DSD_SYNC_NXDN_POS;
static int g_frame_land_at = -1;
dsd_trunk_tune_result g_frame_land_result = DSD_TRUNK_TUNE_RESULT_OK; /* how the tune at g_frame_land_at ends */
/* What happens at g_frame_land_at instead of the landing, when set (issue #803: another tune, a stream stop). */
void (*g_frame_land_action)(dsd_opts* opts, dsd_state* state) = NULL;
int g_frame_count = 0;
/* A provisional P25 sync the scripted hunt finds after the first frame (0 none, 1 a P25p1 anchored candidate, 2 a P25p1
   acquisition one, 3 a P25p2 tolerant window), held as the frame sync holds it; whether the frame decoded behind each
   passes its NID or window verdict (by frame, counted as the frame sync counts it, and PROVEN content to a scan quiet
   check as the P25 dispatchers note it once the verdict passed); and frames decoded behind one. */
int g_frame_candidate = 0;
int g_frame_candidate_passes[FAKE_FRAMES_MAX];
int g_frame_candidate_frames = 0;
/* What each scripted frame's decode reports to a scan quiet check (issue #834): DSD_CONTENT_EVIDENCE_* (0: nothing, a
   sync its protocol's gate rejected), with g_frame_evidence_hold_ms for PARTIAL. */
int g_frame_evidence = 0;
uint32_t g_frame_evidence_hold_ms = 0U;
/* Whether each scripted frame is of a protocol with no content check (X2-TDMA, ProVoice): processFrame()'s
   dispatch notes one for the -Y step (issue #834), as ENGINE_PROTOCOL_DISPATCH pins. */
int g_frame_unchecked = 0;
int g_frame_roll[FAKE_FRAMES_MAX];
unsigned long long g_frame_rkey[FAKE_FRAMES_MAX];
char g_frame_label[FAKE_FRAMES_MAX][DSD_CHANNEL_LABEL_SIZE];

int g_frame_tetra = YT_NONE;
static uint8_t g_yt_tail[YT_TAIL_DIBITS];
static int g_yt_tail_pos = -1; /* -1: the real readers */
/* The tail symbol whose read the cut runs at (-1: none): with g_yt_cut_interrupt an input interruption, else the
   carrier boundary a replay retune runs there (dsd_engine_carrier_boundary(): the carrier forgotten, the count moved). */
int g_yt_cut_at = -1;
int g_yt_cut_interrupt = 0;

static int
yt_next_dibit(dsd_state* state) {
    if (g_yt_tail_pos == g_yt_cut_at) {
        if (g_yt_cut_interrupt) {
            state->input_interrupted = 1;
        } else {
            tetra_forget_carrier(state);
            state->carrier_seq++;
        }
    }
    return g_yt_tail_pos < YT_TAIL_DIBITS ? (g_yt_tail[g_yt_tail_pos++] & 3) : 0;
}

static float
yt_level(int d) {
    static const float k_levels[4] = {1.0F, 3.0F, -1.0F, -3.0F};
    return k_levels[d & 3];
}

int
__wrap_getDibitAndSoftSymbol(dsd_opts* opts, dsd_state* state, float* out_soft_symbol) {
    if (g_yt_tail_pos < 0) {
        return __real_getDibitAndSoftSymbol(opts, state, out_soft_symbol);
    }
    const int d = yt_next_dibit(state);
    if (out_soft_symbol) {
        *out_soft_symbol = yt_level(d);
    }
    return d;
}

int
__wrap_get_dibit_and_analog_signal(dsd_opts* opts, dsd_state* state, int* out_analog_signal) {
    if (g_yt_tail_pos < 0) {
        return __real_get_dibit_and_analog_signal(opts, state, out_analog_signal);
    }
    const int d = yt_next_dibit(state);
    if (out_analog_signal) {
        *out_analog_signal = (int)yt_level(d);
    }
    return d;
}

void
__wrap_skipDibit(dsd_opts* opts, dsd_state* state, int count) {
    if (g_yt_tail_pos < 0) {
        __real_skipDibit(opts, state, count);
        return;
    }
    for (int i = 0; i < count; i++) {
        (void)yt_next_dibit(state);
    }
}

static void
yt_bits(const char* text, uint8_t* bits) {
    for (size_t i = 0; text[i] != '\0'; i++) {
        bits[i] = (uint8_t)(text[i] - '0');
    }
}

static void
yt_dibits(const char* text, uint8_t* dibits, size_t count) {
    for (size_t i = 0; i < count; i++) {
        dibits[i] = (uint8_t)(((text[2U * i] - '0') << 1) | (text[(2U * i) + 1U] - '0'));
    }
}

/* The YT_* burst g_frame_tetra names, through the real dispatch and TETRA decoder. */
void
yt_process_burst(dsd_opts* opts, dsd_state* state) {
    /* The vectors of TETRA_BURST_VERDICT: the BSCH and SYSINFO of test_air_chain_vector.c, and the direct mode SCH/S and
       SCH/H (DM-OCCUPIED) of TETRA_DMO. */
    static const char k_bsch[] = "1011100110110010011101011001001111111010111101101001000011110011"
                                 "01111001010100010110000000111011010011110110110000010100";
    static const char k_sysinfo[] = "1000000110100010000111000011011000101011101001011000000111010101"
                                    "1100110110011011101100010111101101011101001010011000011011011110"
                                    "1011000100000101100001110001100101101101010100101001100100100100"
                                    "100001101111000101011111";
    static const char k_sch_s[] = "110100000000000001100000000000000000000000000000000000000000";
    static const char k_sch_h[] =
        "00000000001000001000000000000000000000010000000000000000000110010010111100010010010011100"
        "10110101110000000000000000"
        "001000100";
    uint8_t block1[YT_BLOCK1_DIBITS] = {0};
    DSD_MEMSET(g_yt_tail, 0, sizeof g_yt_tail);
    int soft_only = 0;
    if (g_frame_tetra == YT_TMO) {
        yt_dibits(k_bsch, block1, YT_BLOCK1_DIBITS);
        yt_dibits(k_sysinfo, g_yt_tail + 15, 108);
    } else if (g_frame_tetra == YT_SOFT_DSB || g_frame_tetra == YT_RESERVED) {
        uint8_t sch_s[TTB_BSCH_BITS] = {0};
        yt_bits(k_sch_s, sch_s);
        ttb_encode_bsch(sch_s, block1);
        soft_only = g_frame_tetra == YT_SOFT_DSB;
        uint8_t sch_h[TTB_SCH_HD_BITS] = {0};
        yt_bits(k_sch_h, sch_h);
        /* DM-RESERVED (EN 300 396-3 table 27) in place of DM-OCCUPIED: after a call transaction, 30 frames left. */
        static const uint8_t k_reserved[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0};
        DSD_MEMCPY(sch_h + 90, k_reserved, sizeof k_reserved);
        ttb_encode_sch_hd(sch_h, TTB_BSCH_SEED, g_yt_tail);
    }
    for (int i = 0; i < YT_BLOCK1_DIBITS; i++) {
        state->tetra_sync.sb1_dibuf[i] = soft_only ? 0U : block1[i];
        state->tetra_sync.sb1_soft[i] = yt_level(block1[i]);
    }
    state->tetra_sync.sb1_valid = 1;
    state->tetra_sync.sb1_soft_valid = (uint8_t)soft_only;
    state->tetra_sync.phase_rot = 0;
    state->tetra_sync.sb_polarity = 0;
    state->synctype = DSD_SYNC_TETRA_SB_POS;
    state->lastsynctype = DSD_SYNC_TETRA_SB_POS;
    g_yt_tail_pos = 0;
    __real_processFrame(opts, state);
    g_yt_tail_pos = -1;
}

/* The real hunt's symbols, watched while armed (issue #834 follow-up: the scan quiet check's early hand-back): how many
   symbols the hunt in progress has read, and for the one call in which the fake tap first answered, how many it had read
   by then, how many when it returned, and what it returned (-1 until then). */
struct hunt_watch_state g_hunt_watch;

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
/* Only the radio cases (below) arm the watch and read it. */
void
hunt_watch_arm(int on) {
    DSD_MEMSET(&g_hunt_watch, 0, sizeof g_hunt_watch);
    g_hunt_watch.armed = on;
    g_hunt_watch.answered_at = -1;
    g_hunt_watch.returned_at = -1;
    g_hunt_watch.returned_sync = -1;
}

/* The symbols the hunt in progress has read, or -1 outside a hunt. */
int
hunt_watch_symbols(void) {
    return g_hunt_watch.in_hunt ? (int)(g_hunt_watch.state->symbolcnt - g_hunt_watch.entry_symbolcnt) : -1;
}
#endif

static int
hunt_watched(dsd_opts* opts, dsd_state* state) {
    g_hunt_watch.state = state;
    g_hunt_watch.entry_symbolcnt = state->symbolcnt;
    g_hunt_watch.answered_in_call = 0;
    g_hunt_watch.in_hunt = 1;
    const int sync = __real_getFrameSync(opts, state);
    g_hunt_watch.in_hunt = 0;
    if (g_hunt_watch.answered_in_call) {
        g_hunt_watch.returned_at = (int)(state->symbolcnt - g_hunt_watch.entry_symbolcnt);
        g_hunt_watch.returned_sync = sync;
    }
    return sync;
}

int
__wrap_getFrameSync(dsd_opts* opts, dsd_state* state) {
    if (!g_frame_script) {
        return g_hunt_watch.armed ? hunt_watched(opts, state) : __real_getFrameSync(opts, state);
    }
    if (g_frame_syncs_left <= 0) {
        return DSD_SYNC_NONE;
    }
    g_frame_syncs_left--;
    if (g_frame_candidate == 3) {
        state->p25_p2_sync_candidate.valid = 1U;
        state->p25_p2_sync_anchor.tolerant_syncs++;
    } else if (g_frame_candidate == 2) {
        state->p25_p1_sync_candidate.valid = 1U;
        state->p25_p1_sync_anchor.acquisition_syncs++;
    } else if (g_frame_candidate != 0) {
        state->p25_p1_sync_candidate.valid = 1U;
        state->p25_p1_sync_anchor.tolerant_syncs++;
    }
    return g_frame_sync_type;
}

void
__wrap_processFrame(dsd_opts* opts, dsd_state* state) {
    if (g_process_frame_observer && g_process_frame_observer(opts, state)) {
        return;
    }
    if (!g_frame_script) {
        __real_processFrame(opts, state);
        return;
    }
    if (g_frame_tetra != YT_NONE) {
        yt_process_burst(opts, state);
        g_frame_count++;
        return;
    }
    if (state->p25_p1_sync_candidate.valid || state->p25_p2_sync_candidate.valid) {
        g_frame_candidate_frames++;
        if (g_frame_count < FAKE_FRAMES_MAX && g_frame_candidate_passes[g_frame_count]) {
            if (g_frame_candidate == 1) {
                state->p25_p1_sync_anchor.tolerant_frames++;
            } else if (g_frame_candidate == 2) {
                state->p25_p1_sync_anchor.acquisition_frames++;
            } else {
                state->p25_p2_sync_anchor.tolerant_windows++;
            }
            dsd_frame_sync_hook_content_evidence(opts, state, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
        }
        /* The verdict is given: what the accept held is spent or put back. */
        state->p25_p1_sync_candidate.valid = 0U;
        state->p25_p2_sync_candidate.valid = 0U;
    }
    if (g_frame_evidence != 0) {
        dsd_frame_sync_hook_content_evidence(opts, state, g_frame_evidence, g_frame_evidence_hold_ms);
    }
    if (g_frame_unchecked) {
        /* An X2-TDMA frame its decoder took, as processFrame() notes it: for the -Y step and as a call. */
        state->scan_y_unchecked_seq++;
        state->scan_y_call_seq++;
    }
    if (g_frame_count < FAKE_FRAMES_MAX) {
        g_frame_roll[g_frame_count] = state->lcn_freq_roll;
        g_frame_rkey[g_frame_count] = state->rkey_array[9];
        (void)dsd_channel_label_current(opts, state, g_frame_label[g_frame_count], sizeof g_frame_label[0]);
    }
#ifdef USE_RADIO
    if (g_frame_count == g_frame_land_at && g_frame_land_action) {
        g_frame_land_action(opts, state);
    } else if (g_frame_count == g_frame_land_at) {
        land_outstanding_tune(&g_retune_in_flight, g_frame_land_result);
    }
#else
    (void)g_frame_land_at;
    (void)g_frame_land_result;
    (void)g_frame_land_action;
#endif
    g_frame_count++;
}

#ifdef USE_RADIO
/* Run the live loop's synced-frames pass on a sync the hunt found, with @p more_syncs found after the first frame and
   the outstanding tune landing while frame @p land_at decodes (-1: never). */
void
run_synced_frames(dsd_opts* opts, dsd_state* state, int more_syncs, int land_at) {
    /* The engine's content-evidence note, as the engine installs it, so the frames' notes reach the quiet check through
       the runtime wrapper. */
    dsd_frame_sync_hooks saved;
    dsd_frame_sync_hooks_get(&saved);
    dsd_frame_sync_hooks hooks = saved;
    hooks.content_evidence = dsd_engine_scan_quiet_note_evidence;
    dsd_frame_sync_hooks_set(&hooks);
    g_frame_script = 1;
    g_frame_syncs_left = more_syncs;
    g_frame_land_at = land_at;
    g_frame_count = 0;
    state->synctype = DSD_SYNC_NXDN_POS;
    dsd_engine_test_process_synced_frames(opts, state);
    g_frame_script = 0;
    g_frame_land_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_frame_sync_hooks_set(&saved);
}

/* run_synced_frames() with every frame's decode reporting @p evidence (DSD_CONTENT_EVIDENCE_*; 0: nothing). */
void
run_synced_frames_noting(dsd_opts* opts, dsd_state* state, int more_syncs, int land_at, int evidence,
                         uint32_t hold_ms) {
    g_frame_evidence = evidence;
    g_frame_evidence_hold_ms = hold_ms;
    run_synced_frames(opts, state, more_syncs, land_at);
    g_frame_evidence = 0;
    g_frame_evidence_hold_ms = 0U;
}
#endif

bool
__wrap_SetFreq(dsd_socket_t sockfd, long int freq) {
    (void)sockfd;
    g_rigctl_setfreq_calls++;
    g_rigctl_setfreq_freq = freq;
    if (g_rigctl_setfreq_ok) {
        g_rigctl_confirmed_hz = (uint32_t)freq;
    }
    if (g_setfreq_observer) {
        g_setfreq_observer(freq);
    }
    return g_rigctl_setfreq_ok ? true : false;
}

uint32_t
__wrap_RigctlConfirmedFreq(dsd_socket_t sockfd) {
    (void)sockfd;
    return g_rigctl_confirmed_hz;
}

int
__wrap_io_control_set_freq_tagged(dsd_opts* opts, const dsd_state* state, uint32_t freq_hz, uint64_t* out_pending_id,
                                  dsd_input_cut* rigctl_mark) {
    if (g_rigctl_io_fake && opts && opts->use_rigctl == 1) {
        if (out_pending_id) {
            *out_pending_id = 0U;
        }
        g_rigctl_io_freq = freq_hz;
        opts->rigctl_sent_freq_hz = freq_hz;
        opts->rtlsdr_center_freq = freq_hz;
        if (rigctl_mark) {
            dsd_input_backlog_mark(rigctl_mark); /* as the real leg marks, immediately before the frequency */
        }
        return 0;
    }
    return __real_io_control_set_freq_tagged(opts, state, freq_hz, out_pending_id, rigctl_mark);
}

bool
__wrap_SetModulation(dsd_socket_t sockfd, int bandwidth) {
    (void)sockfd;
    g_rigctl_setmod_calls++;
    g_rigctl_setmod_bw = bandwidth;
    return true;
}

bool
__wrap_SetModulationKind(dsd_socket_t sockfd, int kind, int bandwidth) {
    g_rigctl_kindmod_calls++;
    g_rigctl_kindmod_kind = kind;
    g_rigctl_kindmod_bw = bandwidth;
    if (g_rigctl_kindmod_refuse) {
        return false;
    }
    return __real_SetModulationKind(sockfd, kind, bandwidth);
}

void
__wrap_RigctlMarkSessionPassband(dsd_socket_t sockfd, int kind) {
    (void)sockfd;
    (void)kind;
    g_rigctl_session_marks++;
}

bool
__wrap_SetScanRowModulation(dsd_socket_t sockfd, int kind, int bandwidth) {
    (void)sockfd;
    g_rigctl_rowmod_calls++;
    g_rigctl_rowmod_kind = kind;
    g_rigctl_rowmod_bw = bandwidth;
    return g_rigctl_rowmod_refuse ? false : true;
}

// NOLINTEND(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
#endif

#if defined(DSD_NEO_TEST_RTL_WRAP)
/* Issue #651: the watchdog holding the tick guard for exactly one try-enter (the no-carrier drain's) and letting go
   before the next (the return to the control channel's). GNU ld --wrap puts it there. */
int g_guard_busy_once = 0;
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

/* Every blocking take of the guard, counted. */
int g_guard_enters = 0;

void
__wrap_p25_sm_tick_guard_enter(void) {
    g_guard_enters++;
    __real_p25_sm_tick_guard_enter();
}

int
__wrap_p25_sm_tick_guard_try_enter(void) {
    if (g_guard_busy_once) {
        g_guard_busy_once = 0;
        return 0;
    }
    return __real_p25_sm_tick_guard_try_enter();
}

/* The decoder's realtime clock while a live case runs (issue #834): dsd_realtime_mono_ms() and dsd_sleep_ms() are
   wrapped, and on the thread that runs the case a sleep moves this fake clock instead of waiting, so the PCM read's
   500 ms stream pause passes in no real time. Every other thread, and this one outside a live case, gets the real
   ones. */
_Thread_local int g_live_fake_realtime = 0;
_Thread_local uint64_t g_live_realtime_ms = 0U;

#ifdef USE_RADIO
/* Counts a fake clock read for the stalled-card case (wd8_note_clock_read()). */
#endif

uint64_t
__wrap_dsd_realtime_mono_ms(void) {
    if (g_live_fake_realtime) {
#ifdef USE_RADIO
        wd8_note_clock_read();
#endif
        return g_live_realtime_ms;
    }
    return __real_dsd_realtime_mono_ms();
}

void
__wrap_dsd_sleep_ms(unsigned int ms) {
    if (g_sleep_observer) {
        g_sleep_observer();
    }
    if (g_live_fake_realtime) {
        g_live_realtime_ms += ms;
        return;
    }
    __real_dsd_sleep_ms(ms);
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
#endif

int
init_test_runtime(dsd_opts** opts_out, dsd_state** state_out) {
    // dsd_state is multi-megabyte; keep it off the function stack.
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        DSD_FPRINTF(stderr, "alloc-failed: runtime\n");
        free(opts);
        free(state);
        return 1;
    }

    initOpts(opts);
    initState(state);
    /* No sound card: initOpts() picks the PulseAudio output, which a scan's commit opens (dsd_engine_scan_ensure_output()),
       and libpulse then makes a runtime folder in TMPDIR wherever XDG_RUNTIME_DIR is unset. A case that tests an output
       sets its own type. */
    opts->audio_out_type = 9;

    *opts_out = opts;
    *state_out = state;
    return 0;
}

void
free_test_runtime(dsd_opts* opts, dsd_state* state) {
    if (state != NULL) {
        /* A Retevis AP key's context (retevis_rc2_keystream_creation()), which freeState() leaves. */
        free(state->rc2_context);
        state->rc2_context = NULL;
        freeState(state);
    }
    free(state);
    free(opts);
}

/* A -Y list is one the user imported: channels learned over the air are no list to rotate through (issue #697), so a
 * case that scans rows it writes itself names the map they stand for. */
void
mark_scan_list_imported(dsd_opts* opts) {
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "scan.csv");
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
