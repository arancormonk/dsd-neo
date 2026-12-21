// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* RTL-specific contracts for terminal UI radio command actions. */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/io/rtl_stream_fwd.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "command_dispatch.h"
#include "services.h"

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

static const dsd_opts* g_profile_opts;
static int g_request_calls;
static int g_request_cqpsk;
static int g_request_rate;
static int g_request_levels;
static int g_request_channel_profile;
static int g_request_ted_sps;
static int g_request_ted_override;
static int g_lock_at_request;
static int g_sequence;
static int g_request_order;
static int g_analog_calls;
static int g_analog_family;
static int g_analog_kind;
static int g_analog_width_hz;
static int g_analog_order;
/* Digital family requests that land the digital family's landing (issue #583): none here, where nothing outstanding
   lands a family on the digital front end. */
static int g_landing_calls;
static int g_modes_calls;
static int g_modes_order;

int
rtl_stream_adjust_ppm(dsd_opts* opts, int delta) {
    if (!opts) {
        return -1;
    }
    opts->rtlsdr_ppm_error += delta;
    return 0;
}

uint32_t
rtl_stream_output_rate(const RtlSdrContext* ctx) {
    return ctx ? 48000U : 0U;
}

/* Issue #899: whether the last demod profile request was a digital decode's (rtl_stream_request_decode_demod_profile()). */
static int g_request_decode = -1;

int
rtl_stream_request_demod_profile(int cqpsk_enable, int symbol_rate_hz, int levels, int channel_profile, int ted_sps,
                                 int ted_sps_is_override) {
    g_request_decode = 0;
    g_request_calls++;
    g_request_cqpsk = cqpsk_enable;
    g_request_rate = symbol_rate_hz;
    g_request_levels = levels;
    g_request_channel_profile = channel_profile;
    g_request_ted_sps = ted_sps;
    g_request_ted_override = ted_sps_is_override;
    g_lock_at_request = g_profile_opts ? g_profile_opts->mod_cli_lock : -1;
    g_request_order = ++g_sequence;
    return 0;
}

int
rtl_stream_request_decode_demod_profile(int cqpsk_enable, int symbol_rate_hz, int levels, int channel_profile,
                                        int ted_sps, int ted_sps_is_override) {
    const int rc = rtl_stream_request_demod_profile(cqpsk_enable, symbol_rate_hz, levels, channel_profile, ted_sps,
                                                    ted_sps_is_override);
    g_request_decode = 1;
    return rc;
}

int
rtl_stream_request_analog_profile(int family, int kind, int width_hz) {
    g_analog_calls++;
    g_analog_family = family;
    g_analog_kind = kind;
    g_analog_width_hz = width_hz;
    g_analog_order = ++g_sequence;
    return 0;
}

void
rtl_stream_set_digital_decode_modes(const dsd_opts* opts) {
    (void)opts;
    g_modes_calls++;
    g_modes_order = ++g_sequence;
}

/* Linked in with svc_check_mode_receive_profile(); nothing here changes the decode mode. */
int
rtl_stream_check_analog_profile(int family, int kind, int width_hz) {
    (void)family;
    (void)kind;
    (void)width_hz;
    return 0;
}

/* The front end is digital throughout these tests. */
int
rtl_stream_analog_family_active(void) {
    return 0;
}

/* ... with nothing outstanding that lands a family, unless a case says a retune in flight lands the digital family. */
static int g_landing_after_pending = 0;

int
rtl_stream_family_landing_after_pending(void) {
    return g_landing_after_pending;
}

int
rtl_stream_request_digital_family_landing(int cqpsk_explicit) {
    (void)cqpsk_explicit;
    g_landing_calls++;
    return 0;
}

unsigned int
rtl_stream_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz, int cqpsk_explicit) {
    (void)family;
    (void)cqpsk_enable;
    (void)symbol_rate_hz;
    (void)cqpsk_explicit;
    return 48000U;
}

/* Linked in with the record of queued receive requests (symbol_profile.c): a stream that has taken every request, with
   CQPSK off. */
uint32_t
rtl_stream_receive_request_seq(void) {
    return 1U;
}

int
rtl_stream_receive_request_outcome(uint32_t seq) {
    (void)seq;
    return RTL_STREAM_RX_REQUEST_SETTLED;
}

int
rtl_stream_receive_request_refusal(uint32_t seq, int* out_analog_family, int* out_width_hz, int* out_kind,
                                   int* out_monitor) {
    (void)seq;
    (void)out_analog_family;
    (void)out_width_hz;
    (void)out_kind;
    (void)out_monitor;
    return 0;
}

/* Nor does it publish the analog monitor, or the analog family's kind and width, which a scan leave refused at once
   would be read from. */
int
rtl_stream_get_analog_profile(int* out_kind, int* out_width_hz, int* out_lpf_on) {
    (void)out_kind;
    (void)out_width_hz;
    (void)out_lpf_on;
    return 0;
}

int
rtl_stream_get_analog_setting(int* out_kind, int* out_width_hz) {
    (void)out_kind;
    (void)out_width_hz;
    return 0;
}

int
rtl_stream_requested_cqpsk(void) {
    return 0;
}

/* Linked in with the record of queued receive requests (symbol_profile.c), which goes with the stream app-control last
   started: these tests start none. */
unsigned int
svc_rtl_start_count(void) {
    return 0U;
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
dispatch_one(dsd_opts* opts, dsd_state* state, const struct dsd_app_command* cmd) {
    for (const struct dsd_app_command_reg* r = dsd_app_actions_radio; r && r->fn; r++) {
        if (r->id == cmd->id) {
            return r->fn(opts, state, cmd);
        }
    }
    return 0;
}

static void
reset_profile_capture(const dsd_opts* opts) {
    g_profile_opts = opts;
    g_request_calls = 0;
    g_request_cqpsk = -2;
    g_request_rate = 0;
    g_request_levels = 0;
    g_request_channel_profile = -2;
    g_request_ted_sps = -2;
    g_request_ted_override = -1;
    g_request_decode = -1;
    g_lock_at_request = -1;
    g_sequence = 0;
    g_request_order = 0;
    g_analog_calls = 0;
    g_analog_family = -1;
    g_analog_kind = -1;
    g_analog_width_hz = -1;
    g_analog_order = 0;
    g_landing_calls = 0;
    g_modes_calls = 0;
    g_modes_order = 0;
}

static int
test_p25p2_toggle_applies_rtl_profile_before_lock(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    struct dsd_app_command cmd;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&cmd, 0, sizeof(cmd));

    opts.audio_in_type = AUDIO_IN_RTL;
    state.rtl_ctx = (RtlSdrContext*)&state;
    state.sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    state.symbol_timing_symbol_rate_hz = 4800;
    cmd.id = DSD_APP_CMD_MOD_P2_TOGGLE;
    reset_profile_capture(&opts);

    rc |= expect_int("p25p2 qpsk dispatch", dispatch_one(&opts, &state, &cmd), 1);
    rc |= expect_int("p25p2 qpsk records 6000", state.symbol_timing_symbol_rate_hz, 6000);
    rc |= expect_int("p25p2 qpsk request call", g_request_calls, 1);
    rc |= expect_int("p25p2 qpsk: a digital decode's profile", g_request_decode, 1);
    rc |= expect_int("p25p2 qpsk asks for the digital family", g_analog_family, DSD_RX_FAMILY_DIGITAL);
    rc |= expect_int("p25p2 qpsk: the plain family request, nothing outstanding", g_landing_calls, 0);
    rc |= expect_int("p25p2 qpsk family before profile", g_analog_order > 0 && g_analog_order < g_request_order, 1);
    rc |= expect_int("p25p2 qpsk notes the configured digital modes", g_modes_calls, 1);
    rc |= expect_int("p25p2 qpsk notes them before the family request",
                     g_modes_order > 0 && g_modes_order < g_analog_order, 1);
    rc |= expect_int("p25p2 qpsk family", g_request_cqpsk, 1);
    rc |= expect_int("p25p2 qpsk profile rate", g_request_rate, 6000);
    rc |= expect_int("p25p2 qpsk profile levels", g_request_levels, 4);
    rc |= expect_int("p25p2 qpsk channel profile", g_request_channel_profile, RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK);
    rc |= expect_int("p25p2 qpsk TED SPS", g_request_ted_sps, 8);
    rc |= expect_int("p25p2 qpsk TED no-override", g_request_ted_override, 0);
    rc |= expect_int("p25p2 qpsk request precedes lock", g_lock_at_request, 0);
    rc |= expect_int("p25p2 qpsk enables lock", opts.mod_cli_lock, 1);
    rc |= expect_int("p25p2 qpsk pins profile", opts.mod_p25p2_profile_lock, 1);
    rc |= expect_int("p25p2 qpsk selects hunt profile", state.sps_hunt_idx, DSD_FRAME_SYNC_SPS_PROFILE_6000_4);

    opts.mod_cli_lock = 0;
    reset_profile_capture(&opts);
    rc |= expect_int("p25p2 c4fm dispatch", dispatch_one(&opts, &state, &cmd), 1);
    rc |= expect_int("p25p2 c4fm request call", g_request_calls, 1);
    rc |= expect_int("p25p2 c4fm family", g_request_cqpsk, 0);
    rc |= expect_int("p25p2 c4fm profile rate", g_request_rate, 6000);
    rc |= expect_int("p25p2 c4fm profile levels", g_request_levels, 4);
    rc |= expect_int("p25p2 c4fm channel profile", g_request_channel_profile, RTL_STREAM_CHANNEL_PROFILE_12K5);
    rc |= expect_int("p25p2 c4fm TED SPS", g_request_ted_sps, 8);
    rc |= expect_int("p25p2 c4fm TED no-override", g_request_ted_override, 0);
    rc |= expect_int("p25p2 c4fm request precedes lock", g_lock_at_request, 0);
    rc |= expect_int("p25p2 c4fm enables lock", opts.mod_cli_lock, 1);

    return rc;
}

static int
test_generic_toggle_restores_rtl_after_p25p2_helper(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    struct dsd_app_command cmd;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&cmd, 0, sizeof(cmd));

    opts.audio_in_type = AUDIO_IN_RTL;
    state.rtl_ctx = (RtlSdrContext*)&state;
    cmd.id = DSD_APP_CMD_MOD_P2_TOGGLE;
    reset_profile_capture(&opts);
    rc |= expect_int("p25p2 helper setup dispatch", dispatch_one(&opts, &state, &cmd), 1);

    cmd.id = DSD_APP_CMD_MOD_TOGGLE;
    reset_profile_capture(&opts);
    rc |= expect_int("generic helper exit dispatch", dispatch_one(&opts, &state, &cmd), 1);
    rc |= expect_int("generic helper exit request call", g_request_calls, 1);
    rc |= expect_int("generic helper exit family", g_request_cqpsk, 0);
    rc |= expect_int("generic helper exit profile rate", g_request_rate, 4800);
    rc |= expect_int("generic helper exit profile levels", g_request_levels, 4);
    rc |= expect_int("generic helper exit channel profile", g_request_channel_profile,
                     RTL_STREAM_CHANNEL_PROFILE_P25_C4FM);
    rc |= expect_int("generic helper exit TED SPS", g_request_ted_sps, 10);
    rc |= expect_int("generic helper exit TED no-override", g_request_ted_override, 0);
    rc |= expect_int("generic helper exit request retains lock during transition", g_lock_at_request, 1);
    rc |= expect_int("generic helper exit releases lock", opts.mod_cli_lock, 0);
    rc |= expect_int("generic helper exit clears profile pin", opts.mod_p25p2_profile_lock, 0);
    rc |= expect_int("generic helper exit selects profile 0", state.sps_hunt_idx, DSD_FRAME_SYNC_SPS_PROFILE_4800_4);
    rc |= expect_int("generic helper exit decoder SPS", state.samplesPerSymbol, 10);
    rc |= expect_int("generic helper exit decoder center", state.symbolCenter, 4);
    rc |= expect_int("generic helper exit records 4800", state.symbol_timing_symbol_rate_hz, 4800);
    return rc;
}

/* One decode mode enabled, as a single-protocol session has it. */
static void
enable_nxdn48(dsd_opts* o) {
    o->frame_nxdn48 = 1;
}

static void
enable_nxdn96(dsd_opts* o) {
    o->frame_nxdn96 = 1;
}

static void
enable_dpmr(dsd_opts* o) {
    o->frame_dpmr = 1;
}

static void
enable_p25p2(dsd_opts* o) {
    o->frame_p25p2 = 1;
}

static void
enable_provoice(dsd_opts* o) {
    o->frame_provoice = 1;
}

/*
 * The symbol rate the modulation control applies comes from the mode being
 * decoded. NXDN48 and dPMR run at 2400 sym/s in a 6.25 kHz channel and NXDN96 at
 * 4800 in 12.5 kHz despite both NXDN variants sharing a preset sps; deriving the
 * rate from the frame flags by hand got the 2400 modes wrong and asked the front
 * end for a filter the DSP's own hunt disagreed with, which is what makes the
 * filter flip every time the hunt re-runs.
 */
static int
test_mod_set_takes_symbol_profile_from_the_decoded_mode(void) {
    static const struct {
        const char* tag;
        void (*enable)(dsd_opts*);
        int rate;
        int levels;
        int channel_profile;
        int ted_sps;
        int hunt_idx;
    } cases[] = {
        {"nxdn48", enable_nxdn48, 2400, 4, RTL_STREAM_CHANNEL_PROFILE_6K25, 20, DSD_FRAME_SYNC_SPS_PROFILE_2400_4},
        {"dpmr", enable_dpmr, 2400, 4, RTL_STREAM_CHANNEL_PROFILE_6K25, 20, DSD_FRAME_SYNC_SPS_PROFILE_2400_4},
        /* 4800 like P25p1, but a 12.5 kHz channel — dsd_opts_uses_wide_4800_profile(). */
        {"nxdn96", enable_nxdn96, 4800, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 10, DSD_FRAME_SYNC_SPS_PROFILE_4800_4},
        {"p25p2", enable_p25p2, 6000, 4, RTL_STREAM_CHANNEL_PROFILE_12K5, 8, DSD_FRAME_SYNC_SPS_PROFILE_6000_4},
        {"provoice", enable_provoice, 9600, 2, RTL_STREAM_CHANNEL_PROFILE_PROVOICE, 5,
         DSD_FRAME_SYNC_SPS_PROFILE_9600_2},
    };

    int rc = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static dsd_opts opts;
        static dsd_state state;
        struct dsd_app_command cmd;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        DSD_MEMSET(&cmd, 0, sizeof(cmd));

        opts.audio_in_type = AUDIO_IN_RTL;
        state.rtl_ctx = (RtlSdrContext*)&state;
        cases[i].enable(&opts);
        /* Start on QPSK so the C4FM request below is a real change rather than
         * the no-op a control re-asserting its own state produces. */
        opts.mod_qpsk = 1;
        state.rf_mod = 1;
        /* Deliberately the wrong profile to begin with: leaving it alone is the
         * bug, so the assertion has to be able to tell "set" from "untouched". */
        state.sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
        state.sps_hunt_counter = 7;
        state.symbol_timing_symbol_rate_hz = 1234;

        const int32_t want_c4fm = 0;
        cmd.id = DSD_APP_CMD_MOD_SET;
        cmd.n = (int)sizeof want_c4fm;
        DSD_MEMCPY(cmd.data, &want_c4fm, sizeof want_c4fm);
        reset_profile_capture(&opts);

        rc |= expect_int(cases[i].tag, dispatch_one(&opts, &state, &cmd), 1);
        rc |= expect_int(cases[i].tag, g_request_calls, 1);
        rc |= expect_int(cases[i].tag, g_request_rate, cases[i].rate);
        rc |= expect_int(cases[i].tag, g_request_levels, cases[i].levels);
        rc |= expect_int(cases[i].tag, g_request_channel_profile, cases[i].channel_profile);
        rc |= expect_int(cases[i].tag, g_request_ted_sps, cases[i].ted_sps);
        rc |= expect_int(cases[i].tag, g_request_cqpsk, 0);
        rc |= expect_int(cases[i].tag, state.samplesPerSymbol, cases[i].ted_sps);
        rc |= expect_int(cases[i].tag, state.symbol_timing_symbol_rate_hz, cases[i].rate);
        rc |= expect_int(cases[i].tag, state.sps_hunt_idx, cases[i].hunt_idx);
        rc |= expect_int(cases[i].tag, state.sps_hunt_counter, 0);
    }
    return rc;
}

static int
test_p25p2_toggle_ignores_non_rtl_input(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    struct dsd_app_command cmd;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&cmd, 0, sizeof(cmd));

    opts.audio_in_type = AUDIO_IN_PULSE;
    state.rtl_ctx = (RtlSdrContext*)&state;
    cmd.id = DSD_APP_CMD_MOD_P2_TOGGLE;
    reset_profile_capture(&opts);

    rc |= expect_int("non-rtl p25p2 dispatch", dispatch_one(&opts, &state, &cmd), 1);
    rc |= expect_int("non-rtl p25p2 request calls", g_request_calls, 0);
    rc |= expect_int("non-rtl p25p2 enables lock", opts.mod_cli_lock, 1);
    return rc;
}

/*
 * The analog monitor has no symbol profile: a modulation change under -fA asks
 * the front end for the configured analog profile (the channel width included)
 * and never for a digital symbol profile that would narrow the monitor audio.
 */
static int
test_mod_set_under_analog_keeps_the_analog_profile(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    struct dsd_app_command cmd;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&cmd, 0, sizeof(cmd));

    opts.audio_in_type = AUDIO_IN_RTL;
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    opts.analog_nfm_bandwidth_hz = 12500;
    opts.mod_qpsk = 1;
    state.rf_mod = 1;
    state.rtl_ctx = (RtlSdrContext*)&state;
    const int32_t want_c4fm = 0;
    cmd.id = DSD_APP_CMD_MOD_SET;
    cmd.n = (int)sizeof want_c4fm;
    DSD_MEMCPY(cmd.data, &want_c4fm, sizeof want_c4fm);
    reset_profile_capture(&opts);

    rc |= expect_int("analog mod set dispatch", dispatch_one(&opts, &state, &cmd), 1);
    rc |= expect_int("analog mod set asks for the analog profile", g_analog_calls, 1);
    rc |= expect_int("analog family", g_analog_family, DSD_RX_FAMILY_ANALOG);
    rc |= expect_int("FM kind", g_analog_kind, DSD_ANALOG_DEMOD_FM);
    rc |= expect_int("configured width", g_analog_width_hz, 12500);
    rc |= expect_int("no digital symbol profile", g_request_calls, 0);

    /* The M17 encoder under -fA stays out of both. */
    opts.m17encoder = 1;
    reset_profile_capture(&opts);
    rc |= expect_int("encoder mod set dispatch", dispatch_one(&opts, &state, &cmd), 1);
    rc |= expect_int("encoder: no analog request", g_analog_calls, 0);
    rc |= expect_int("encoder: no symbol profile", g_request_calls, 0);
    return rc;
}

/* Issue #1027: a symbol profile republished while a retune in flight lands the digital family times the decoder for
   that landing and records the profile's symbol rate; with nothing outstanding on a digital front end it writes no
   timing, and the recorded rate stays. */
static int
test_publish_symbol_profile_records_the_landing_timing(void) {
    int rc = 0;
    const dsd_decode_mode_profile profile = dsd_decode_mode_profile_for(DSDCFG_MODE_NXDN48);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    for (int pending = 0; pending <= 1; pending++) {
        DSD_MEMSET(opts, 0, sizeof(*opts));
        DSD_MEMSET(state, 0, sizeof(*state));
        opts->audio_in_type = AUDIO_IN_RTL;
        state->rtl_ctx = (RtlSdrContext*)state;
        enable_nxdn48(opts);
        opts->mod_c4fm = 1;
        state->rf_mod = 0;
        state->samplesPerSymbol = 7;
        state->symbolCenter = 3;
        state->symbol_timing_symbol_rate_hz = 1234;
        reset_profile_capture(opts);
        g_landing_after_pending = pending;
        (void)svc_publish_symbol_profile(opts, state, profile);
        g_landing_after_pending = 0;
        const char* tag = pending ? "publish with a landing pending" : "publish with nothing pending";
        rc |= expect_int(tag, g_landing_calls, pending);
        rc |= expect_int(tag, state->samplesPerSymbol, pending ? 20 : 7);
        rc |= expect_int(tag, state->symbolCenter, pending ? 9 : 3);
        rc |= expect_int(tag, state->symbol_timing_symbol_rate_hz, pending ? 2400 : 1234);
    }
    free(opts);
    free(state);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_mod_set_under_analog_keeps_the_analog_profile();
    rc |= test_p25p2_toggle_applies_rtl_profile_before_lock();
    rc |= test_generic_toggle_restores_rtl_after_p25p2_helper();
    rc |= test_mod_set_takes_symbol_profile_from_the_decoded_mode();
    rc |= test_p25p2_toggle_ignores_non_rtl_input();
    rc |= test_publish_symbol_profile_records_the_landing_timing();
    if (rc == 0) {
        DSD_FPRINTF(stderr, "APP CONTROL RTL ACTION TESTS PASSED\n");
    }
    return rc;
}
