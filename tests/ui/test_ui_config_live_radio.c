// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Issues #1072 and #1174: what a config applied over a running live radio does to its stream. The stream is a fake that
 * records the settings each open was handed, so a case sees whether the receiver restarted, once, on what the config
 * asks for, and what it runs again after a start that fails. Native Airspy control writes and tunes are counted.
 */
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/io/rtl_stream_fwd.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "commands_internal.h"
#include "dsd-neo/app_control/commands.h"
#include "dsd-neo/app_control/frontend.h"
#include "dsd-neo/app_control/frontend_runtime.h"
#include "frame_sync_internal.h"
#include "manual_tune_pending.h"

enum { POLICY_AUTO = 0, POLICY_ON = 1, POLICY_OFF = 2 };

enum { MAX_OPENS = 4 };

/* What one open was handed. */
typedef struct {
    char dev[128];
    int policy;
    int gain;
    uint32_t freq_hz;
    int bw_khz;
    char antenna[64];
    char soapy_profile[64];
    char soapy_format[64];
    char soapy_clock[64];
    char soapy_settings[64];
    char soapy_gains[64];
    int soapy_bandwidth_hz;
    int volume;
    int bias_tee;
    int sensitivity_gain;
    int capture;
    int auto_ppm;
    int iq_dc_shift;
    int ted_gain_milli;
    int frame_dmr;
    int frame_nxdn48;
    int p25p2; /* the start's, not the create's */
} open_record;

static open_record g_opens[MAX_OPENS];
static int g_creates;
static int g_fail_starts;
/* The receiver has a tune it has not answered. */
static int g_tune_outstanding;
static int g_stream_token[2];
/* The receiver as it runs: where its controller last tuned (0: not known), the rate its output delivers, the rate the
   next open delivers (0: the same), and the chain it was last asked for. */
static uint32_t g_applied_hz;
static unsigned int g_output_rate_hz;
static unsigned int g_next_output_rate_hz;
static int g_cqpsk;
/* The symbol rate and levels it publishes, and what an open on the options' default runs. */
static int g_published[2];
static int g_request_pending;
static const int k_default_open[2] = {4800, 4};
/* The native control writes, how the device answers the next, the tunes sent and how a rigctl peer answers them. */
static int g_controls;
static int g_controls_rc;
static int g_tunes;
static uint32_t g_tuned_hz[MAX_OPENS];
static int g_tune_rc[MAX_OPENS];
/* The frequency the rigctl peer confirmed last (0: unknown), and a reply that never comes: the peer took the request. */
static uint32_t g_peer_hz;
/* The requests that went out to it and were not refused. */
static uint64_t g_peer_moves;

enum { REPLY_LOST = -2 };

/* How the Pulse output a config names opens. */
static int g_output_rc;
/* The rate the symbol reader takes the decoder's timing to be at: at any other output rate it rescales it. */
static int g_reader_rate_hz;

// GNU ld --wrap entry points must keep the reserved __wrap_* symbol name.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
int __wrap_rtl_stream_create(dsd_opts* opts, RtlSdrContext** out_ctx);
int __wrap_rtl_stream_start_gated(RtlSdrContext* ctx, const rtl_stream_start_gate* start_gate);
int __wrap_rtl_stream_stop(RtlSdrContext* ctx);
int __wrap_rtl_stream_destroy(RtlSdrContext* ctx);
int __wrap_rtl_stream_airspy_controls(const dsd_airspy_config* config);
int __wrap_rtl_stream_airspy_info(dsd_airspy_info* info);
int __wrap_rtl_stream_get_last_applied_freq(uint32_t* out_freq_hz);
uint32_t __wrap_rtl_stream_output_rate(const RtlSdrContext* ctx);
int __wrap_rtl_stream_get_cqpsk_status(int* out_cqpsk_enable, int* out_timing_active);
int __wrap_rtl_stream_get_symbol_profile_full(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile);
int __wrap_rtl_stream_get_request_rate_hz(void);
int __wrap_rtl_stream_tune_outstanding(void);
int __wrap_rtl_stream_receive_request_outcome(uint32_t seq);
int __real_io_control_set_freq_tagged(dsd_opts* opts, const dsd_state* state, uint32_t hz, uint64_t* out_pending_id,
                                      dsd_input_cut* rigctl_mark);
int __wrap_io_control_set_freq_tagged(dsd_opts* opts, const dsd_state* state, uint32_t hz, uint64_t* out_pending_id,
                                      dsd_input_cut* rigctl_mark);
uint32_t __wrap_dsd_engine_rigctl_peer_before_tune(const dsd_opts* opts);
uint64_t __wrap_RigctlFrequencyMoves(void);
int __wrap_dsd_audio_switch_output_device(dsd_opts* opts, const char* name);
int __wrap_dsd_audio_reconfigure_output_for_input_policy(dsd_opts* opts);
void __real_dsd_symbol_note_timing_rate(int rate_hz);
void __wrap_dsd_symbol_note_timing_rate(int rate_hz);

/* A rigctl peer answers with g_tune_rc; without one the tune goes on to the receiver. */
int
__wrap_io_control_set_freq_tagged(dsd_opts* opts, const dsd_state* state, uint32_t hz, uint64_t* out_pending_id,
                                  dsd_input_cut* rigctl_mark) {
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return -1; /* as the real one: no request goes out */
    }
    const int index = g_tunes++;
    if (index < MAX_OPENS) {
        g_tuned_hz[index] = hz;
    }
    if (opts->use_rigctl != 1) {
        return __real_io_control_set_freq_tagged(opts, state, hz, out_pending_id, rigctl_mark);
    }
    if (out_pending_id) {
        *out_pending_id = 0U;
    }
    if (rigctl_mark) {
        dsd_input_backlog_mark(rigctl_mark);
    }
    const int rc = index < MAX_OPENS ? g_tune_rc[index] : 0;
    if (rc == 0) {
        opts->rtlsdr_center_freq = hz;
        g_peer_hz = hz;
        g_peer_moves++;
    } else if (rc == REPLY_LOST) {
        g_peer_hz = 0U;
        g_peer_moves++;
    }
    opts->rigctl_sent_freq_hz = g_peer_hz;
    return rc;
}

uint32_t
__wrap_dsd_engine_rigctl_peer_before_tune(const dsd_opts* opts) {
    (void)opts;
    return g_peer_hz;
}

uint64_t
__wrap_RigctlFrequencyMoves(void) {
    return g_peer_moves;
}

int
__wrap_dsd_audio_switch_output_device(dsd_opts* opts, const char* name) {
    (void)opts;
    (void)name;
    return g_output_rc;
}

int
__wrap_dsd_audio_reconfigure_output_for_input_policy(dsd_opts* opts) {
    (void)opts;
    return 0;
}

int
__wrap_rtl_stream_tune_outstanding(void) {
    return g_tune_outstanding;
}

void
__wrap_dsd_symbol_note_timing_rate(int rate_hz) {
    g_reader_rate_hz = rate_hz;
    __real_dsd_symbol_note_timing_rate(rate_hz);
}

int
__wrap_rtl_stream_create(dsd_opts* opts, RtlSdrContext** out_ctx) {
    if (g_creates < MAX_OPENS) {
        open_record* made = &g_opens[g_creates];
        DSD_SNPRINTF(made->dev, sizeof made->dev, "%s", opts->audio_in_dev);
        made->policy = opts->digital_resample_mode;
        made->gain = opts->rtl_gain_value;
        made->freq_hz = opts->rtlsdr_center_freq;
        made->bw_khz = opts->rtl_dsp_bw_khz;
        DSD_SNPRINTF(made->antenna, sizeof made->antenna, "%s", opts->soapy_antenna);
        DSD_SNPRINTF(made->soapy_profile, sizeof made->soapy_profile, "%s", opts->soapy_profile);
        DSD_SNPRINTF(made->soapy_format, sizeof made->soapy_format, "%s", opts->soapy_stream_format);
        DSD_SNPRINTF(made->soapy_clock, sizeof made->soapy_clock, "%s", opts->soapy_clock);
        DSD_SNPRINTF(made->soapy_settings, sizeof made->soapy_settings, "%s", opts->soapy_settings);
        DSD_SNPRINTF(made->soapy_gains, sizeof made->soapy_gains, "%s", opts->soapy_gains);
        made->soapy_bandwidth_hz = opts->soapy_bandwidth_hz;
        made->volume = opts->rtl_volume_multiplier;
        made->bias_tee = opts->airspy.bias_tee;
        made->sensitivity_gain = opts->airspy.sensitivity_gain;
        made->capture = opts->iq_capture_requested;
        made->frame_dmr = opts->frame_dmr;
        made->frame_nxdn48 = opts->frame_nxdn48;
        made->auto_ppm = opts->rtl_auto_ppm;
        made->iq_dc_shift = opts->rtl_iq_dc_shift;
        made->ted_gain_milli = (int)lroundf(opts->rtl_ted_gain * 1000.0f);
    }
    ++g_creates;
    *out_ctx = (RtlSdrContext*)(void*)g_stream_token;
    return 0;
}

int
__wrap_rtl_stream_start_gated(RtlSdrContext* ctx, const rtl_stream_start_gate* start_gate) {
    (void)ctx;
    if (start_gate && g_creates >= 1 && g_creates <= MAX_OPENS) {
        g_opens[g_creates - 1].p25p2 = start_gate->p25p2;
    }
    if (g_fail_starts > 0) {
        --g_fail_starts;
        return -1;
    }
    if (g_next_output_rate_hz != 0U) {
        g_output_rate_hz = g_next_output_rate_hz;
    }
    DSD_MEMCPY(g_published, k_default_open, sizeof g_published);
    g_cqpsk = 0;
    if (start_gate && start_gate->p25p2) {
        g_cqpsk = 1;
        g_published[0] = 6000;
    }
    return 0;
}

int
__wrap_rtl_stream_get_cqpsk_status(int* out_cqpsk_enable, int* out_timing_active) {
    if (out_cqpsk_enable) {
        *out_cqpsk_enable = g_cqpsk;
    }
    if (out_timing_active) {
        *out_timing_active = g_cqpsk;
    }
    return 0;
}

int
__wrap_rtl_stream_get_symbol_profile_full(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = g_published[0];
    }
    if (out_levels) {
        *out_levels = g_published[1];
    }
    if (out_channel_profile) {
        *out_channel_profile = g_cqpsk ? RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK : RTL_STREAM_CHANNEL_PROFILE_12K5;
    }
    return 0;
}

int
__wrap_rtl_stream_receive_request_outcome(uint32_t seq) {
    (void)seq;
    return g_request_pending ? RTL_STREAM_RX_REQUEST_PENDING : RTL_STREAM_RX_REQUEST_SETTLED;
}

int
__wrap_rtl_stream_get_request_rate_hz(void) {
    return (int)g_output_rate_hz;
}

int
__wrap_rtl_stream_get_last_applied_freq(uint32_t* out_freq_hz) {
    if (g_applied_hz == 0U) {
        return -1;
    }
    *out_freq_hz = g_applied_hz;
    return 0;
}

uint32_t
__wrap_rtl_stream_output_rate(const RtlSdrContext* ctx) {
    return ctx ? g_output_rate_hz : 0U;
}

int
__wrap_rtl_stream_stop(RtlSdrContext* ctx) {
    (void)ctx;
    return 0;
}

int
__wrap_rtl_stream_destroy(RtlSdrContext* ctx) {
    (void)ctx;
    return 0;
}

int
__wrap_rtl_stream_airspy_controls(const dsd_airspy_config* config) {
    (void)config;
    ++g_controls;
    return g_controls_rc;
}

int
__wrap_rtl_stream_airspy_info(dsd_airspy_info* info) {
    (void)info;
    return 0;
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

static dsd_opts* g_opts;
static dsd_state* g_state;
static dsdneoUserConfig g_cfg;
static char g_label[160];

static int
expect_int(const char* what, long got, long want) {
    if (got == want) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL %s: %s: got %ld, want %ld (status \"%s\")\n", g_label, what, got, want, g_state->ui_msg);
    return 1;
}

static int
expect_str(const char* what, const char* got, const char* want) {
    if (strcmp(got, want) == 0) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL %s: %s: got \"%s\", want \"%s\"\n", g_label, what, got, want);
    return 1;
}

static int
expect_says(const char* text) {
    if (strstr(g_state->ui_msg, text) != NULL) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL %s: the status line says \"%s\", not \"%s\"\n", g_label, g_state->ui_msg, text);
    return 1;
}

static void
count_opens_anew(void) {
    DSD_MEMSET(g_opens, 0, sizeof g_opens);
    g_creates = 0;
    g_fail_starts = 0;
    g_controls = 0;
    g_controls_rc = 0;
    g_tunes = 0;
    DSD_MEMSET(g_tuned_hz, 0, sizeof g_tuned_hz);
    DSD_MEMSET(g_tune_rc, 0, sizeof g_tune_rc);
    g_output_rc = 0;
}

static const char k_rtl[] = "rtl:0:851012500:22:0:48:0:2";
static const char k_rtltcp[] = "rtltcp:127.0.0.1:1234";
static const char k_soapy[] = "soapy:driver=rtlsdr";
static const char k_airspy[] = "airspy";

/* A session on @p dev with its stream running, recording an I/Q capture. */
static void
session_on(const char* dev) {
    freeState(g_state);
    DSD_MEMSET(g_opts, 0, sizeof *g_opts);
    DSD_MEMSET(g_state, 0, sizeof *g_state);
    initOpts(g_opts);
    initState(g_state);
    dsd_app_frontend_runtime_start(g_opts, g_state);
    g_opts->audio_in_type = AUDIO_IN_RTL;
    g_opts->audio_out_type = 9;
    DSD_SNPRINTF(g_opts->audio_in_dev, sizeof g_opts->audio_in_dev, "%s", dev);
    DSD_SNPRINTF(g_opts->rtltcp_hostname, sizeof g_opts->rtltcp_hostname, "%s", "127.0.0.1");
    g_opts->rtltcp_portno = 1234;
    g_opts->rtltcp_enabled = strcmp(dev, k_rtltcp) == 0;
    g_opts->rtlsdr_center_freq = 851012500U;
    g_opts->rtl_gain_value = 22;
    g_opts->rtl_volume_multiplier = 2;
    dsd_opts_set_rtl_dsp_bw(g_opts, 48, DSD_RTL_DSP_BW_SOURCE_DEFAULT);
    dsd_airspy_config_defaults(&g_opts->airspy);
    g_opts->iq_capture_requested = 1;
    g_state->rtl_ctx = (RtlSdrContext*)(void*)g_stream_token;
    g_opts->rtl_dev_index = 0;
    g_applied_hz = 0U;
    g_peer_hz = 851012500U;
    g_output_rate_hz = 48000U;
    g_reader_rate_hz = 48000;
    g_next_output_rate_hz = 0U;
    g_cqpsk = 0;
    DSD_MEMCPY(g_published, k_default_open, sizeof g_published);
    /* What the fake stream runs: a real open takes these from the options. */
    rtl_stream_set_auto_ppm(0);
    rtl_stream_toggle_iq_balance(0);
    rtl_stream_set_iq_dc(0, -1);
    dsd_engine_note_stream_source(g_opts, g_state, 0);
    count_opens_anew();
}

static void
config_input(void) {
    dsd_user_config_init(&g_cfg);
    (void)dsd_user_config_apply_section(&g_cfg, "input");
}

static void
config_key(const char* key, const char* value) {
    (void)dsd_user_config_apply_key(&g_cfg, "input", key, value);
}

/* An [input] that names the source @p dev runs, and so builds the running spec or none. */
static void
config_own_source(const char* dev) {
    config_input();
    if (strcmp(dev, k_rtl) == 0) {
        config_key("source", "rtl");
        config_key("rtl_freq", "851012500");
        config_key("rtl_gain", "22");
        config_key("rtl_bw_khz", "48");
        config_key("rtl_volume", "2");
    } else if (strcmp(dev, k_rtltcp) == 0) {
        config_key("source", "rtltcp");
        config_key("rtltcp_host", "127.0.0.1");
        config_key("rtltcp_port", "1234");
    } else if (strcmp(dev, k_soapy) == 0) {
        config_key("source", "soapy");
        config_key("soapy_args", "driver=rtlsdr");
    } else {
        config_key("source", "airspy");
    }
}

static int
apply(void) {
    g_state->ui_msg[0] = '\0';
    int rc = expect_int("queued", dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &g_cfg, sizeof g_cfg),
                        DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_int("drained", dsd_app_drain_cmds(g_opts, g_state), 1);
    return rc;
}

static unsigned int
hook_output_rate_hz(void) {
    return g_output_rate_hz;
}

/* What frame sync does before it reads the next symbol: take the enabled profile whose timing the decoder's samples per
   symbol match at the rate the stream delivers (frame_sync_ensure_enabled_sps_profile()). */
static int
expect_next_hunt_entry_keeps(int index) {
    static dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.output_rate_hz = hook_output_rate_hz;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    frame_sync_ensure_enabled_sps_profile(g_opts, g_state);
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    return expect_int("the profile frame sync goes on with", g_state->sps_hunt_idx, index);
}

static int
expect_untouched(void) {
    int rc = expect_int("opens", g_creates, 0);
    rc |= expect_int("native control writes", g_controls, 0);
    rc |= expect_int("tunes", g_tunes, 0);
    rc |= expect_int("the capture goes on", g_opts->iq_capture_requested, 1);
    rc |= expect_int("the stream kept", g_state->rtl_ctx == (RtlSdrContext*)(void*)g_stream_token, 1);
    return rc;
}

/* D1, D2: a config that names another policy restarts the running receiver on it, once, whatever [input] names it. */
static int
test_new_policy_restarts_the_running_radio(void) {
    static const char* const k_devs[] = {k_rtl, k_rtltcp, k_soapy, k_airspy};
    static const char* const k_shapes[] = {"no source", "own source", "rtl without rtl_freq", "file without a path"};
    int rc = 0;
    for (size_t d = 0; d < sizeof k_devs / sizeof k_devs[0]; d++) {
        for (size_t s = 0; s < sizeof k_shapes / sizeof k_shapes[0]; s++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "new policy on %s, %s", k_devs[d], k_shapes[s]);
            session_on(k_devs[d]);
            config_input();
            if (s == 1) {
                config_own_source(k_devs[d]);
            } else if (s > 1) {
                config_key("source", s == 2 ? "rtl" : "file");
            } else {
                config_key("rtl_gain", "15"); /* a gain names no receiver's without a source */
            }
            config_key("digital_resample", "off");
            rc |= apply();
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            rc |= expect_int("opens", g_creates, 1);
            rc |= expect_int("the open runs the policy", g_opens[0].policy, POLICY_OFF);
            rc |= expect_str("the same device", g_opens[0].dev, k_devs[d]);
            rc |= expect_int("the gain kept", g_opens[0].gain, 22);
            rc |= expect_int("the frequency kept", (long)g_opens[0].freq_hz, 851012500L);
            rc |= expect_int("the bandwidth kept", g_opens[0].bw_khz, 48);
            rc |= expect_int("the open does not write over the capture", g_opens[0].capture, 0);
            rc |= expect_int("the session holds the policy", g_opts->digital_resample_mode, POLICY_OFF);
        }
    }
    return rc;
}

/* D2: the policy that runs, or none, restarts nothing. */
static int
test_same_policy_restarts_nothing(void) {
    static const struct {
        const char* value; /* NULL: not named */
        int runs;
    } k_cases[] = {{"off", POLICY_OFF}, {NULL, POLICY_OFF},     {"auto", POLICY_AUTO},
                   {"", POLICY_AUTO},   {"bogus", POLICY_AUTO}, {"on", POLICY_ON}};

    static const char* const k_devs[] = {k_rtl, k_soapy, k_airspy};
    int rc = 0;
    for (size_t d = 0; d < sizeof k_devs / sizeof k_devs[0]; d++) {
        for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "running policy %d on %s, digital_resample = %s", k_cases[i].runs,
                         k_devs[d], k_cases[i].value ? k_cases[i].value : "(none)");
            session_on(k_devs[d]);
            g_opts->digital_resample_mode = k_cases[i].runs;
            config_own_source(k_devs[d]);
            if (k_cases[i].value) {
                config_key("digital_resample", k_cases[i].value);
            }
            rc |= apply();
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            rc |= expect_untouched();
            rc |= expect_int("policy", g_opts->digital_resample_mode, k_cases[i].runs);
        }
    }
    return rc;
}

/* D2: each policy, by its name or by an empty or unknown one, which are auto, restarts a receiver that runs another. */
static int
test_each_policy_restarts_a_receiver_on_another(void) {
    static const struct {
        const char* value;
        int runs;
        int opens_with;
    } k_cases[] = {{"auto", POLICY_OFF, POLICY_AUTO},  {"", POLICY_OFF, POLICY_AUTO},
                   {"bogus", POLICY_OFF, POLICY_AUTO}, {"on", POLICY_OFF, POLICY_ON},
                   {"on", POLICY_AUTO, POLICY_ON},     {"off", POLICY_ON, POLICY_OFF}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "running policy %d, digital_resample = \"%s\"", k_cases[i].runs,
                     k_cases[i].value);
        session_on(k_rtl);
        g_opts->digital_resample_mode = k_cases[i].runs;
        config_own_source(k_rtl);
        config_key("digital_resample", k_cases[i].value);
        rc |= apply();
        rc |= expect_int("opens", g_creates, 1);
        rc |= expect_int("the open runs the policy", g_opens[0].policy, k_cases[i].opens_with);
        rc |= expect_int("the session holds the policy", g_opts->digital_resample_mode, k_cases[i].opens_with);
    }
    return rc;
}

/* D2: the policy never starts a receiver that is stopped, nor touches one running behind another input. */
static int
test_new_policy_starts_no_stopped_radio(void) {
    static const char* const k_devs[] = {k_rtl, k_soapy};
    int rc = 0;
    for (size_t d = 0; d < sizeof k_devs / sizeof k_devs[0]; d++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "stopped %s", k_devs[d]);
        session_on(k_devs[d]);
        g_state->rtl_ctx = NULL;
        config_own_source(k_devs[d]);
        config_key("digital_resample", "off");
        if (d == 1) {
            config_key("soapy_antenna", "LNAW");
        }
        rc |= apply();
        rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
        rc |= expect_int("opens", g_creates, 0);
        rc |= expect_int("the next start runs the policy", g_opts->digital_resample_mode, POLICY_OFF);
    }
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "receiver behind a PCM input");
    session_on(k_rtl);
    g_opts->audio_in_type = AUDIO_IN_NULL;
    DSD_SNPRINTF(g_opts->audio_in_dev, sizeof g_opts->audio_in_dev, "%s", "null");
    config_input();
    config_key("digital_resample", "off");
    rc |= apply();
    rc |= expect_untouched();
    rc |= expect_int("policy", g_opts->digital_resample_mode, POLICY_OFF);
    return rc;
}

/* What @p open was handed for the SoapySDR setting @p key, as text. */
static const char*
opened_soapy(const open_record* open, const char* key) {
    static char bandwidth[16];

    const struct {
        const char* key;
        const char* value;
    } settings[] = {
        {"soapy_profile", open->soapy_profile},   {"soapy_stream_format", open->soapy_format},
        {"soapy_antenna", open->antenna},         {"soapy_clock", open->soapy_clock},
        {"soapy_settings", open->soapy_settings}, {"soapy_gains", open->soapy_gains},
    };

    for (size_t i = 0; i < sizeof settings / sizeof settings[0]; i++) {
        if (strcmp(settings[i].key, key) == 0) {
            return settings[i].value;
        }
    }
    DSD_SNPRINTF(bandwidth, sizeof bandwidth, "%d", open->soapy_bandwidth_hz);
    return bandwidth;
}

/* D3: each SoapySDR device setting reaches the device, which reads them only when it opens. The bandwidth's -1, or an
   empty one, is the profile's own and 0 the driver's. A key not named, or an empty text, keeps what runs, and so does a
   profile or stream format that says the same another way. */
static int
test_soapy_settings_restart_the_device(void) {
    static const struct {
        const char* key;
        const char* value;
        const char* opened; /* what the device opens with; NULL: nothing opens */
        int runs_hz;        /* the bandwidth that ran */
    } k_cases[] = {
        {"soapy_profile", "rtlsdr", "rtlsdr", -1},
        {"soapy_stream_format", "CS16", "CS16", -1},
        {"soapy_antenna", "LNAW", "LNAW", -1},
        {"soapy_clock", "external", "external", -1},
        {"soapy_settings", "biastee=1", "biastee=1", -1},
        {"soapy_gains", "LNA:10", "LNA:10", -1},
        {"soapy_bandwidth_hz", "0", "0", -1},
        {"soapy_bandwidth_hz", "200000", "200000", -1},
        {"soapy_bandwidth_hz", "-1", NULL, -1},
        {"soapy_bandwidth_hz", "", "-1", 200000},
        {"rtl_volume", "2", NULL, 200000},
        {"soapy_antenna", "", NULL, -1},
        {"soapy_profile", "auto", NULL, -1},
        {"soapy_profile", "AUTO", NULL, -1},
        {"soapy_stream_format", "auto", NULL, -1},
        {"soapy_stream_format", "Auto", NULL, -1},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "%s = \"%s\"", k_cases[i].key, k_cases[i].value);
        session_on(k_soapy);
        g_opts->soapy_bandwidth_hz = k_cases[i].runs_hz;
        DSD_SNPRINTF(g_opts->soapy_antenna, sizeof g_opts->soapy_antenna, "%s", "RX2");
        config_own_source(k_soapy);
        config_key(k_cases[i].key, k_cases[i].value);
        rc |= apply();
        rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
        rc |= expect_int("opens", g_creates, k_cases[i].opened != NULL);
        if (k_cases[i].opened) {
            rc |= expect_str("the device opens with it", opened_soapy(&g_opens[0], k_cases[i].key), k_cases[i].opened);
        }
        rc |= expect_int("the gain it does not name", g_opts->rtl_gain_value, 22);
        if (!k_cases[i].opened) {
            rc |= expect_int("the bandwidth that ran stays", g_opts->soapy_bandwidth_hz, k_cases[i].runs_hz);
            rc |= expect_str("the antenna that ran stays", g_opts->soapy_antenna, "RX2");
        }
        /* The same config again changes nothing, the first restart's capture notice taken. */
        (void)dsd_app_drain_cmds(g_opts, g_state);
        count_opens_anew();
        g_opts->iq_capture_requested = 1;
        rc |= apply();
        rc |= expect_untouched();
    }

    /* The same names in other letters, over ones that run. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a profile and a stream format in other letters");
    session_on(k_soapy);
    DSD_SNPRINTF(g_opts->soapy_profile, sizeof g_opts->soapy_profile, "%s", "rtlsdr");
    DSD_SNPRINTF(g_opts->soapy_stream_format, sizeof g_opts->soapy_stream_format, "%s", "cs16");
    config_own_source(k_soapy);
    config_key("soapy_profile", "RTLSDR");
    config_key("soapy_stream_format", "CS16");
    rc |= apply();
    rc |= expect_untouched();

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "the antenna and the policy together");
    session_on(k_soapy);
    config_own_source(k_soapy);
    config_key("soapy_antenna", "LNAW");
    config_key("digital_resample", "on");
    config_key("rtl_gain", "15");
    rc |= apply();
    rc |= expect_int("one restart", g_creates, 1);
    rc |= expect_str("antenna", g_opens[0].antenna, "LNAW");
    rc |= expect_int("policy", g_opens[0].policy, POLICY_ON);
    rc |= expect_int("gain", g_opens[0].gain, 15);
    return rc;
}

/* The monitor volume is read as each block plays, so an Airspy runs on under a new one. */
static int
test_airspy_volume_restarts_nothing(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy volume");
    session_on(k_airspy);
    config_own_source(k_airspy);
    config_key("rtl_volume", "3");
    int rc = apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_untouched();
    rc |= expect_int("volume", g_opts->rtl_volume_multiplier, 3);

    /* It drops no tune, so it waits for none. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy volume during a tune");
    session_on(k_airspy);
    config_own_source(k_airspy);
    config_key("rtl_volume", "3");
    g_tune_outstanding = 1;
    rc |= apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_untouched();
    rc |= expect_int("volume", g_opts->rtl_volume_multiplier, 3);

    /* Beside the bias tee it would reopen the device, so it waits. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy volume and bias tee during a tune");
    session_on(k_airspy);
    config_own_source(k_airspy);
    config_key("rtl_volume", "3");
    config_key("airspy_bias_tee", "true");
    rc |= apply();
    g_tune_outstanding = 0;
    rc |= expect_int("refused", dsd_app_command_test_last_failed(), 1);
    rc |= expect_says("Config not applied: a tune is in progress; load it again");
    rc |= expect_untouched();
    rc |= expect_int("volume kept", g_opts->rtl_volume_multiplier, 2);
    return rc;
}

/* D1, D3: a restart that fails puts the input back on the settings it ran, and the config fails, saying why. */
static int
test_failed_restart_puts_the_input_back(void) {
    static const char* const k_devs[] = {k_rtl, k_rtltcp, k_soapy, k_airspy};
    int rc = 0;
    for (size_t d = 0; d < sizeof k_devs / sizeof k_devs[0]; d++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "failed restart on %s", k_devs[d]);
        session_on(k_devs[d]);
        DSD_SNPRINTF(g_opts->soapy_antenna, sizeof g_opts->soapy_antenna, "%s", "LNAL");
        config_own_source(k_devs[d]);
        config_key("digital_resample", "off");
        config_key("soapy_antenna", "LNAW");
        config_key("input_warn_db", "-35");
        g_opts->input_warn_db = -50.5;
        g_opts->staged_file_sample_rate = 96000; /* a file staged for later, at its rate */
        g_fail_starts = 1;
        rc |= apply();
        rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
        rc |= expect_says("Config not applied: ");
        rc |= expect_int("the candidate, then the input that ran", g_creates, 2);
        rc |= expect_int("the candidate's policy", g_opens[0].policy, POLICY_OFF);
        rc |= expect_int("the policy that ran", g_opens[1].policy, POLICY_AUTO);
        rc |= expect_str("the antenna that ran", g_opens[1].antenna, "LNAL");
        rc |= expect_str("the device that ran", g_opens[1].dev, k_devs[d]);
        rc |= expect_int("the session's policy", g_opts->digital_resample_mode, POLICY_AUTO);
        rc |= expect_str("the session's antenna", g_opts->soapy_antenna, "LNAL");
        rc |= expect_int("a stream runs", g_state->rtl_ctx != NULL, 1);
        rc |= expect_int("the level it warned below", fabs(g_opts->input_warn_db + 50.5) < 1e-9, 1);
        rc |= expect_int("the rate of the file staged for later", g_opts->staged_file_sample_rate, 96000);
    }
    return rc;
}

/* D5: while a tune is unanswered, a config that would restart or reopen the running radio is refused whole, whatever
   receiver or frequency it names; one that leaves it running applies. */
static int
refused_for_the_tune(void) {
    int rc = expect_int("refused", dsd_app_command_test_last_failed(), 1);
    rc |= expect_says("Config not applied: a tune is in progress; load it again");
    rc |= expect_untouched();
    rc |= expect_int("policy kept", g_opts->digital_resample_mode, POLICY_AUTO);
    rc |= expect_int("gain kept", g_opts->rtl_gain_value, 22);
    rc |= expect_str("antenna kept", g_opts->soapy_antenna, "");
    return rc;
}

static int
test_tune_in_progress_refuses_the_restart(void) {
    static const struct {
        const char* key;
        const char* value;
    } k_keys[] = {{"digital_resample", "off"}, {"soapy_antenna", "LNAW"}, {"rtl_gain", "15"}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_keys / sizeof k_keys[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "%s during a trunk tune", k_keys[i].key);
        session_on(k_soapy);
        const uint64_t request = dsd_trunk_tuning_request_begin();
        config_own_source(k_soapy);
        config_key(k_keys[i].key, k_keys[i].value);
        rc |= apply();
        rc |= refused_for_the_tune();
        dsd_trunk_tuning_request_complete(request, DSD_TRUNK_TUNE_RESULT_OK);
        rc |= apply();
        rc |= expect_int("applied once the tune is answered", dsd_app_command_test_last_failed(), 0);
        rc |= expect_int("restarted once the tune is answered", g_creates, 1);
    }

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "digital_resample during a manual tune");
    session_on(k_soapy);
    dsd_engine_manual_tune_note_pending(g_state, DSD_MANUAL_TUNE_ENTRY, 77U, 852000000U, 851012500U, -1, 0U, 0U);
    rc |= expect_int("a manual tune is awaited", dsd_engine_manual_tune_awaited(), 1);
    config_own_source(k_soapy);
    config_key("digital_resample", "off");
    rc |= apply();
    rc |= refused_for_the_tune();
    dsd_engine_manual_tune_supersede(g_state);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a config that restarts nothing, during a trunk tune");
    session_on(k_soapy);
    const uint64_t request = dsd_trunk_tuning_request_begin();
    config_own_source(k_soapy);
    config_key("rtl_volume", "3");
    rc |= apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_int("volume", g_opts->rtl_volume_multiplier, 3);
    rc |= expect_untouched();
    rc |= expect_int("the tune still in flight", dsd_trunk_tuning_pending_request() == request, 1);
    dsd_trunk_tuning_request_complete(request, DSD_TRUNK_TUNE_RESULT_OK);
    return rc;
}

/* However the config writes the running receiver, and whatever else it asks for: a new setting in its spec, another
   channel, another receiver. */
static int
test_tune_in_progress_refuses_every_reopen(void) {
    int rc = 0;

    static const struct {
        const char* dev;
        const char* source;
        const char* key;
        const char* value;
        const char* freq; /* "": not named */
    } k_reopens[] = {
        {"rtl:0:851012500:22:0:48:0:2", k_rtl, "rtl_gain", "15", "851012500"},
        {"rtl:0:851.0125M:22:0:48:0:2", k_rtl, "digital_resample", "off", "851012500"},
        {"rtl:0:851012500:22:0:48:0:2", k_rtl, "rtl_bw_khz", "24", "851012500"},
        {"rtl:0:851012500:22:0:48:0:2", k_rtl, "rtl_gain", "15", "852012500"},
        {"rtl:1:851012500:22:0:48:0:2", k_rtl, "rtl_gain", "15", "851012500"},
        {"rtltcp:127.0.0.1:1234:851012500:22:0:48:0:2", k_rtltcp, "digital_resample", "off", ""},
        {"rtltcp:127.0.0.1::851012500", k_rtltcp, "digital_resample", "off", "851012500"},
        {"airspy", k_airspy, "digital_resample", "off", "853012500"},
        {"airspy", k_airspy, "rtl_volume", "3", "853012500"},
        {"airspy:serial=ABCDEF0000000001", k_airspy, "airspy_serial", "abcdef0000000001", ""},
        {"rtl:0:851012500:22:0:48:0:2", k_soapy, "digital_resample", "off", "851012500"},
    };

    for (size_t i = 0; i < sizeof k_reopens / sizeof k_reopens[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "%s, %s on %s with %s during a trunk tune", k_reopens[i].dev,
                     k_reopens[i].source, k_reopens[i].freq, k_reopens[i].key);
        session_on(k_reopens[i].source == k_rtltcp ? k_rtltcp : k_rtl);
        DSD_SNPRINTF(g_opts->audio_in_dev, sizeof g_opts->audio_in_dev, "%s", k_reopens[i].dev);
        if (strstr(k_reopens[i].dev, "serial=") != NULL) {
            DSD_SNPRINTF(g_opts->airspy.serial, sizeof g_opts->airspy.serial, "%s", "ABCDEF0000000001");
        }
        const uint64_t tune = dsd_trunk_tuning_request_begin();
        config_own_source(k_reopens[i].source);
        if (k_reopens[i].freq[0] != '\0') {
            config_key("rtl_freq", k_reopens[i].freq);
        }
        config_key("rtl_gain", "22");
        config_key("rtl_bw_khz", "48");
        config_key("rtl_volume", "2");
        config_key(k_reopens[i].key, k_reopens[i].value);
        rc |= apply();
        rc |= refused_for_the_tune();
        dsd_trunk_tuning_request_complete(tune, DSD_TRUNK_TUNE_RESULT_OK);
        if (k_reopens[i].source == k_soapy) {
            /* Another device, once the tune is answered: that one opens, once, with the policy. */
            rc |= apply();
            rc |= expect_int("opens", g_creates, 1);
            rc |= expect_str("the device it names", g_opens[0].dev, k_soapy);
            rc |= expect_int("on its policy", g_opens[0].policy, POLICY_OFF);
        }
    }

    /* A manual tune that timed out leaves its target in the options, with the receiver still on the channel before: a
       config that names either waits. */
    static const char* const k_named[] = {"850100000", "852000000"};
    for (size_t i = 0; i < sizeof k_named / sizeof k_named[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "rtl_freq = %s during a manual tune", k_named[i]);
        session_on(k_rtl);
        g_opts->rtlsdr_center_freq = 852000000U;
        g_applied_hz = 850100000U;
        dsd_engine_manual_tune_note_pending(g_state, DSD_MANUAL_TUNE_ENTRY, 79U, 852000000U, 850100000U, -1, 0U, 0U);
        config_own_source(k_rtl);
        config_key("rtl_freq", k_named[i]);
        rc |= apply();
        rc |= refused_for_the_tune();
        dsd_engine_manual_tune_supersede(g_state);
    }
    return rc;
}

/* A config that changes the decode mode too: one restart, opened on both, and when it fails the input that ran comes back
   on the mode and policy it ran. */
static int
test_policy_and_mode_restart_together(void) {
    int rc = 0;
    for (int fails = 0; fails <= 1; fails++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "policy and mode, %s", fails ? "failing" : "starting");
        session_on(k_rtl);
        rc |= expect_int("DMR session",
                         dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, g_opts, g_state),
                         0);
        config_input();
        config_key("digital_resample", "off");
        (void)dsd_user_config_apply_section(&g_cfg, "mode");
        (void)dsd_user_config_apply_key(&g_cfg, "mode", "decode", "nxdn48");
        g_fail_starts = fails;
        rc |= apply();
        rc |= expect_int("opens", g_creates, 1 + fails);
        rc |= expect_int("opened on the policy", g_opens[0].policy, POLICY_OFF);
        rc |= expect_int("opened on the mode", g_opens[0].frame_nxdn48 == 1 && g_opens[0].frame_dmr == 0, 1);
        if (fails) {
            rc |= expect_int("back on the policy that ran", g_opens[1].policy, POLICY_AUTO);
            rc |= expect_int("back on the mode that ran", g_opens[1].frame_dmr == 1 && g_opens[1].frame_nxdn48 == 0, 1);
        }
        rc |= expect_int("the session's mode", g_opts->frame_nxdn48 == !fails && g_opts->frame_dmr == fails, 1);
    }
    return rc;
}

static int
post_empty(int id) {
    g_state->ui_msg[0] = '\0';
    int rc = expect_int("queued", dsd_app_command_submit(id, NULL, 0U), DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_int("drained", dsd_app_drain_cmds(g_opts, g_state), 1);
    return rc;
}

static int
post_i32(int id, int32_t value) {
    g_state->ui_msg[0] = '\0';
    int rc = expect_int("queued", dsd_app_command_submit(id, &value, sizeof value), DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_int("drained", dsd_app_drain_cmds(g_opts, g_state), 1);
    return rc;
}

static int
post_airspy_setting(const char* key, const char* value) {
    dsd_app_airspy_setting_payload edit;
    DSD_MEMSET(&edit, 0, sizeof edit);
    DSD_SNPRINTF(edit.key, sizeof edit.key, "%s", key);
    DSD_SNPRINTF(edit.value, sizeof edit.value, "%s", value);
    int rc = expect_int("queued", dsd_app_command_submit(DSD_APP_CMD_AIRSPY_SET, &edit, sizeof edit),
                        DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_int("drained", dsd_app_drain_cmds(g_opts, g_state), 1);
    return rc;
}

/* A trunking P25 Phase 1 and 2 session following a Phase 2 call: the grant put the decoder and the receiver on
   6000 sym/s and the CQPSK chain, which no option names. */
static int
session_on_phase2_call(const char* dev) {
    session_on(dev);
    const int rc =
        expect_int("P25 session",
                   dsd_apply_decode_mode_preset(DSDCFG_MODE_TDMA, DSD_DECODE_PRESET_PROFILE_CLI, g_opts, g_state), 0);
    g_state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
    g_state->rf_mod = 1;
    g_cqpsk = 1;
    dsd_state_set_symbol_timing(g_state, 8, 3, 6000);
    g_published[0] = 6000;
    g_published[1] = 4;
    g_opts->trunk_enable = 1;
    g_opts->trunk_is_tuned = 1;
    g_state->p25_vc_freq[0] = 851012500;
    g_state->trunk_vc_freq[0] = 851012500;
    p25_sm_get_ctx()->state = P25_SM_TUNED;
    p25_sm_get_ctx()->vc_freq_hz = 851012500;
    p25_sm_get_ctx()->vc_is_tdma = 1;
    return rc;
}

static int
expect_phase2_open(int open) {
    return expect_int("opened on the Phase 2 call", g_opens[open].p25p2, 1);
}

static int
expect_default_open(int open) {
    int rc = expect_int("a start was made", g_creates > open, 1);
    rc |= expect_int("opened on the options' default", g_opens[open].p25p2, 0);
    return rc;
}

/* D6: a restart during a Phase 2 call goes on with it, whatever restarts the receiver; a config that changes the mode
   opens on the new mode's own, and when that start fails the input that ran comes back on the call. */
static int
test_restart_keeps_a_phase2_call(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "policy during a Phase 2 call");
    int rc = session_on_phase2_call(k_rtl);
    config_input();
    config_key("digital_resample", "off");
    rc |= apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_phase2_open(0);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "gain command during a Phase 2 call");
    rc |= session_on_phase2_call(k_rtl);
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_phase2_open(0);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "failed policy during a Phase 2 call");
    rc |= session_on_phase2_call(k_rtl);
    config_input();
    config_key("digital_resample", "off");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_phase2_open(0);
    rc |= expect_phase2_open(1);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "policy and mode during a Phase 2 call, failing");
    rc |= session_on_phase2_call(k_rtl);
    config_input();
    config_key("digital_resample", "off");
    (void)dsd_user_config_apply_section(&g_cfg, "mode");
    (void)dsd_user_config_apply_key(&g_cfg, "mode", "decode", "dmr");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_default_open(0);
    rc |= expect_phase2_open(1);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "another device");
    rc |= session_on_phase2_call(k_rtl);
    config_own_source(k_soapy);
    config_key("rtl_freq", "851012500");
    rc |= apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_default_open(0);
    return rc;
}

/* The call belongs to the receiver, channel and mode it ran on, and to no other start: another dongle, a replay that
   starts over, or a mode a command switched to. A start that puts the input that ran back is on it again. */
static int
test_phase2_call_stays_where_it_ran(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "RTL_SET_DEV to another dongle");
    int rc = session_on_phase2_call(k_rtl);
    rc |= post_i32(DSD_APP_CMD_RTL_SET_DEV, 1);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_default_open(0);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "RTL_SET_DEV to another dongle that does not start");
    rc |= session_on_phase2_call(k_rtl);
    g_fail_starts = 1;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_DEV, 1);
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_default_open(0);
    rc |= expect_phase2_open(1);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a config that names another dongle");
    rc |= session_on_phase2_call(k_rtl);
    config_own_source(k_rtl);
    config_key("rtl_device", "1");
    rc |= apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_default_open(0);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a config that names another frequency, which does not start");
    rc |= session_on_phase2_call(k_rtl);
    config_own_source(k_rtl);
    config_key("rtl_freq", "852012500");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("the frequency it names", (long)g_opens[0].freq_hz, 852012500L);
    rc |= expect_default_open(0);
    rc |= expect_phase2_open(1);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a config that writes the same dongle another way");
    rc |= session_on_phase2_call("rtl::851012500:22:0:48:0:2");
    config_own_source(k_rtl);
    config_key("digital_resample", "off");
    rc |= apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_phase2_open(0);

    /* The preset a config restates resets the decoder's modulation and timing: the call goes on where it was. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a config that restates the mode");
    rc |= session_on_phase2_call(k_rtl);
    config_input();
    config_key("digital_resample", "off");
    (void)dsd_user_config_apply_section(&g_cfg, "mode");
    (void)dsd_user_config_apply_key(&g_cfg, "mode", "decode", "tdma");
    rc |= apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_phase2_open(0);
    rc |= expect_int("the decoder's modulation", g_state->rf_mod, 1);
    rc |= expect_int("samples per symbol", g_state->samplesPerSymbol, 8);

    return rc;
}

/* The same for a replay and a raw I/Q stream, and for the radio rows of the input menu. */
static int
test_phase2_call_stays_where_it_ran_on_other_inputs(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "an I/Q replay started over");
    int rc = session_on_phase2_call("iqreplay:/nowhere/call.json");
    g_opts->iq_capture_requested = 0;
    rc |= post_empty(DSD_APP_CMD_RTL_RESTART);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_default_open(0);

    /* The mode is staged before the stream reconnects at the new mode's rate. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "an I/Q stream switched to TETRA");
    rc |= session_on_phase2_call("iqtcp:127.0.0.1:1234:240000:cs16");
    g_opts->iq_capture_requested = 0;
    g_next_output_rate_hz = 72000U;
    rc |= post_i32(DSD_APP_CMD_DECODE_MODE_SET, (int32_t)DSDCFG_MODE_TETRA);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_default_open(0);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "an I/Q stream whose switch to TETRA fails");
    rc |= session_on_phase2_call("iqtcp:127.0.0.1:1234:240000:cs16:851012500");
    g_opts->trunk_enable = 0; /* a stream DSD-neo cannot tune follows no grant */
    g_opts->trunk_is_tuned = 0;
    p25_sm_get_ctx()->state = P25_SM_IDLE;
    g_opts->iq_capture_requested = 0;
    g_fail_starts = 1;
    rc |= post_i32(DSD_APP_CMD_DECODE_MODE_SET, (int32_t)DSDCFG_MODE_TETRA);
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_default_open(0);
    rc |= expect_default_open(1);

    /* Choosing an input is a switch, which lets go of the call: nothing is carried over it, a start that puts the input
       that ran back included. */
    static const struct {
        int cmd;
        int fails;
    } k_rows[] = {{DSD_APP_CMD_RTL_ENABLE_INPUT, 0}, {DSD_APP_CMD_AIRSPY_ENABLE_INPUT, 1}};

    for (size_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "%s", i == 0 ? "the RTL-SDR row, chosen again" : "a failed Airspy row");
        rc |= session_on_phase2_call(k_rtl);
        if (i == 1) {
            g_applied_hz = 852500000U; /* the first one's call is on the receiver's frequency, to be kept or not */
        }
        g_fail_starts = k_rows[i].fails;
        rc |= post_empty(k_rows[i].cmd);
        rc |= expect_int("opens", g_creates, 1 + k_rows[i].fails);
        rc |= expect_default_open(k_rows[i].fails);
        rc |= expect_int("DSD-neo's frequency", (long)g_opens[k_rows[i].fails].freq_hz, 851012500L);
        rc |= expect_str("the device that ran", g_opens[k_rows[i].fails].dev, k_rtl);
    }
    return rc;
}

/* What is no settled Phase 2 call opens on the options' default: each case is one but for what it changes. */
static int
test_restart_keeps_nothing_else(void) {
    static const struct {
        const char* name;
        int pending;
        int decoder;
        int rf_mod;
        int symbol_rate_hz;
        int levels;
        int cqpsk;
        int p25p2_on;
        int followed;
        int tdma;
        int kept;
    } k_cases[] = {
        {"the call", 0, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 1, 6000, 4, 1, 1, 1, 1, 1},
        {"a receive request waiting", 1, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 1, 6000, 4, 1, 1, 1, 1, 0},
        {"the decoder on another profile", 0, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 1, 6000, 4, 1, 1, 1, 1, 0},
        {"the decoder on another modulation", 0, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 0, 6000, 4, 1, 1, 1, 1, 0},
        {"the receiver on another symbol rate", 0, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 1, 4800, 4, 1, 1, 1, 1, 0},
        {"the receiver on two levels", 0, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 1, 6000, 2, 1, 1, 1, 1, 0},
        {"the receiver on the discriminator", 0, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 1, 6000, 4, 0, 1, 1, 1, 0},
        {"left over in a mode without Phase 2", 0, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 1, 6000, 4, 1, 0, 1, 1, 0},
        {"a settled Phase 1 channel", 0, DSD_FRAME_SYNC_SPS_PROFILE_4800_4, 1, 4800, 4, 1, 1, 1, 1, 0},
        {"a control channel candidate on Phase 2", 0, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 1, 6000, 4, 1, 1, 0, 1, 0},
        {"a Phase 1 grant with Phase 2 chosen by hand", 0, DSD_FRAME_SYNC_SPS_PROFILE_6000_4, 1, 6000, 4, 1, 1, 1, 0,
         0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "a gain command, %s", k_cases[i].name);
        rc |= session_on_phase2_call(k_rtl);
        g_request_pending = k_cases[i].pending;
        g_state->sps_hunt_idx = k_cases[i].decoder;
        g_state->rf_mod = k_cases[i].rf_mod;
        g_published[0] = k_cases[i].symbol_rate_hz;
        g_published[1] = k_cases[i].levels;
        g_cqpsk = k_cases[i].cqpsk;
        g_opts->frame_p25p2 = k_cases[i].p25p2_on;
        g_opts->trunk_is_tuned = k_cases[i].followed;
        p25_sm_get_ctx()->vc_is_tdma = k_cases[i].tdma;
        rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
        g_request_pending = 0;
        rc |= expect_int("opens", g_creates, 1);
        rc |= k_cases[i].kept ? expect_phase2_open(0) : expect_default_open(0);
    }

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a gain command during a tune");
    rc |= session_on_phase2_call(k_rtl);
    g_tune_outstanding = 1;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    g_tune_outstanding = 0;
    rc |= expect_default_open(0);

    /* A grant the P25 machine let go of, or one for another channel than the receiver is on, is none to go on with: its
       TDMA flag outlives it, and another protocol's trunking sets the same follow flag. */
    for (int elsewhere = 0; elsewhere <= 1; elsewhere++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "a gain command after a grant %s", elsewhere ? "elsewhere" : "let go of");
        rc |= session_on_phase2_call(k_rtl);
        if (elsewhere) {
            p25_sm_get_ctx()->vc_freq_hz = 852500000;
        } else {
            p25_sm_get_ctx()->state = P25_SM_ON_CC;
        }
        rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
        rc |= expect_int("opens", g_creates, 1);
        rc |= expect_default_open(0);
    }

    /* An untyped -Y list holds no scope. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a gain command over an untyped -Y list");
    rc |= session_on_phase2_call(k_rtl);
    g_opts->trunk_enable = 0;
    g_opts->scanner_mode = 1;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    rc |= expect_default_open(0);

    /* A P25 row whose settings are the session's own, on a call: the command publishes the row's profile itself. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a gain command over a P25 row");
    rc |= session_on_phase2_call(k_rtl);
    g_opts->scanner_mode = 1;
    rc |= expect_int("row", dsd_scan_mode_enter(g_opts, g_state, DSD_SCAN_MODE_P25), 0);
    g_opts->frame_p25p2 = 1;
    g_state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
    g_state->rf_mod = 1;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_default_open(0);
    dsd_scan_mode_leave(g_opts, g_state);
    return rc;
}

/* Neither the restart nor the start that would put the input back works: the session keeps its settings with no stream,
   the command says so, and the next start is not given what this command noted. */
static int
test_restart_and_recovery_both_fail(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a restart and a recovery that both fail");
    int rc = session_on_phase2_call(k_soapy);
    DSD_SNPRINTF(g_opts->soapy_antenna, sizeof g_opts->soapy_antenna, "%s", "LNAL");
    config_own_source(k_soapy);
    config_key("digital_resample", "off");
    config_key("soapy_antenna", "LNAW");
    g_fail_starts = 2;
    rc |= apply();
    rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
    rc |= expect_says("Config not applied; no input running: ");
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("no stream", g_state->rtl_ctx == NULL, 1);
    rc |= expect_int("no capture", g_opts->iq_capture_requested, 0);
    rc |= expect_int("the session's policy", g_opts->digital_resample_mode, POLICY_AUTO);
    rc |= expect_str("the session's antenna", g_opts->soapy_antenna, "LNAL");
    count_opens_anew();
    rc |= post_empty(DSD_APP_CMD_RTL_RESTART);
    rc |= expect_int("opens later", g_creates, 1);
    rc |= expect_default_open(0);
    return rc;
}

/* What "unanswered" is: a tune only the receiver knows of (a UDP one), a trunk tune that failed and is not rolled back yet, and a noted manual one whose failure is not taken yet, all of which leave
   the options naming a channel the receiver is not on. A manual tune that landed is answered, though its record waits
   for the decoder to come round. */
static int
test_tune_states_that_refuse_a_restart(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a tune only the receiver knows of");
    session_on(k_rtl);
    config_input();
    config_key("digital_resample", "off");
    g_tune_outstanding = 1;
    int rc = apply();
    rc |= refused_for_the_tune();
    g_tune_outstanding = 0;
    rc |= apply();
    rc |= expect_int("restarted once the receiver answered", g_creates, 1);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a failed trunk tune");
    session_on(k_rtl);
    const uint64_t request = dsd_trunk_tuning_request_begin();
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
    rc |= apply();
    rc |= refused_for_the_tune();
    dsd_trunk_tuning_retire_failed_requests();
    rc |= apply();
    rc |= expect_int("restarted once it is rolled back", g_creates, 1);

    static const struct {
        const char* name;
        int result;
        int refused;
    } k_answers[] = {{"a manual tune that landed", RTL_STREAM_TUNE_OK, 0},
                     {"a manual tune that failed", RTL_STREAM_TUNE_FAILED, 1}};

    for (size_t i = 0; i < sizeof k_answers / sizeof k_answers[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "%s", k_answers[i].name);
        session_on(k_rtl);
        const uint64_t id = 80U + i;
        g_opts->rtlsdr_center_freq = 852000000U;
        dsd_engine_manual_tune_note_pending(g_state, DSD_MANUAL_TUNE_ENTRY, id, 852000000U, 851012500U, -1, 0U, 0U);
        dsd_engine_manual_tune_completion(id, k_answers[i].result);
        rc |= apply();
        if (k_answers[i].refused) {
            rc |= refused_for_the_tune();
        } else {
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            rc |= expect_int("opens", g_creates, 1);
            rc |= expect_int("on the channel it landed on", (long)g_opens[0].freq_hz, 852000000L);
        }
        dsd_engine_manual_tune_supersede(g_state);
    }
    return rc;
}

/* An Airspy setting sent to another radio is refused and leaves the session's frequency alone. */
static int
test_refused_airspy_setting_moves_no_frequency(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "an Airspy setting on an RTL-SDR after a UDP tune");
    session_on(k_rtl);
    g_applied_hz = 852500000U;
    int rc = post_airspy_setting("airspy_bias_tee", "true");
    rc |= expect_says("Failed: Airspy setting");
    rc |= expect_untouched();
    rc |= expect_int("frequency", (long)g_opts->rtlsdr_center_freq, 851012500L);
    return rc;
}

/* A typed row on air: the restart is made once, under the suspended scope, on the configured settings, whose profile is
   not the row's; the row comes back, or the config is refused with the row untouched while a tune is unanswered. */
static int
test_scan_row_restart_leaves_the_row_on_air(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "policy over an NXDN48 row");
    session_on(k_rtl);
    int rc =
        expect_int("DMR session",
                   dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, g_opts, g_state), 0);
    g_opts->scanner_mode = 1;
    rc |= expect_int("row", dsd_scan_mode_enter(g_opts, g_state, DSD_SCAN_MODE_NXDN48), 0);
    const uint64_t request = dsd_trunk_tuning_request_begin();
    config_input();
    config_key("digital_resample", "off");
    /* What a suspend and resume of the row's scope would lose: the polarity it learned and the call it follows. */
    g_opts->inverted_p2 = 1;
    g_opts->trunk_is_tuned = 1;
    g_state->trunk_vc_freq[0] = 851012500;
    rc |= apply();
    rc |= expect_int("refused during the row's tune", dsd_app_command_test_last_failed(), 1);
    rc |= expect_untouched();
    rc |= expect_int("the row on air", g_opts->frame_nxdn48, 1);
    rc |= expect_int("the learned polarity", g_opts->inverted_p2, 1);
    rc |= expect_int("the followed call", g_opts->trunk_is_tuned == 1 && g_state->trunk_vc_freq[0] == 851012500, 1);
    g_opts->inverted_p2 = 0;
    g_opts->trunk_is_tuned = 0;
    g_state->trunk_vc_freq[0] = 0;
    dsd_trunk_tuning_request_complete(request, DSD_TRUNK_TUNE_RESULT_OK);

    g_next_output_rate_hz = 24000U;
    rc |= apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("policy", g_opens[0].policy, POLICY_OFF);
    rc |= expect_default_open(0);
    rc |= expect_int("the row still on air", dsd_scan_mode_active(g_state), DSD_SCAN_MODE_NXDN48);
    rc |= expect_int("the row's decoder", g_opts->frame_nxdn48 == 1 && g_opts->frame_dmr == 0, 1);
    dsd_scan_mode_leave(g_opts, g_state);
    return rc;
}

/* A paused -Y scan: the radio restarts on the channel the operator tuned, and the scan stays paused. */
static int
test_restart_leaves_a_paused_scan_paused(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "policy with the scan paused");
    session_on(k_rtl);
    g_opts->scanner_mode = 0;
    g_state->lcn_scan_paused = 1;
    g_state->operator_tuned = 1;
    g_opts->rtlsdr_center_freq = 852500000U;
    config_input();
    config_key("digital_resample", "off");
    int rc = apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("the operator's channel", (long)g_opens[0].freq_hz, 852500000L);
    rc |= expect_int("the gain", g_opens[0].gain, 22);
    rc |= expect_int("still paused", g_state->lcn_scan_paused == 1 && g_opts->scanner_mode == 0, 1);
    return rc;
}

/* D6: a tune DSD-neo did not make (--rtl-udp-control) moved the receiver: a restart opens where it is, and so does the
   input put back after one that fails. Beside rigctl the external radio holds the channel, and DSD-neo's own frequency
   stays. */
static int
test_restart_keeps_the_applied_frequency(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "policy after a UDP tune");
    session_on(k_rtl);
    g_applied_hz = 852500000U;
    config_own_source(k_rtl);
    config_key("digital_resample", "off");
    const uint32_t carrier = g_state->carrier_seq;
    int rc = apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("frequency", (long)g_opens[0].freq_hz, 852500000L);
    rc |= expect_int("the session's frequency", (long)g_opts->rtlsdr_center_freq, 852500000L);
    rc |= expect_int("two boundaries, the carrier left and the stream gap", (long)(g_state->carrier_seq - carrier), 2);

    /* What was followed and heard on the channel the tune left is not this one's: by a config that names the new channel
       or none, and by a command. */
    static const char* const k_moves[] = {"a config with no frequency", "a config that names it", "a gain command"};
    for (size_t i = 0; i < sizeof k_moves / sizeof k_moves[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "a Phase 2 call left by a UDP tune, then %s", k_moves[i]);
        rc |= session_on_phase2_call(k_rtl);
        g_applied_hz = 852500000U;
        const uint32_t tuning = g_state->tuning_gen;
        if (i == 2) {
            rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
        } else {
            config_own_source(k_rtl);
            if (i == 1) {
                config_key("rtl_freq", "852500000");
            }
            config_key("digital_resample", "off");
            rc |= apply();
        }
        rc |= expect_int("opens", g_creates, 1);
        rc |= expect_int("where the receiver is", (long)g_opens[0].freq_hz, 852500000L);
        rc |= expect_default_open(0);
        rc |= expect_int("the call let go of", g_opts->trunk_is_tuned == 0 && g_state->p25_vc_freq[0] == 0, 1);
        rc |= expect_int("the tuning moved", g_state->tuning_gen != tuning, 1);
    }

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "another dongle after a UDP tune");
    session_on(k_rtl);
    g_applied_hz = 852500000U;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_DEV, 1);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("where the one before was", (long)g_opens[0].freq_hz, 852500000L);

    /* A scan stopped on a row, typed or not, takes the receiver back to its row, whose settings and label stand. */
    for (int typed = 0; typed <= 1; typed++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "gain command over %s -Y row after a UDP tune",
                     typed ? "a typed" : "an untyped");
        session_on(k_rtl);
        g_opts->scanner_mode = 1;
        g_state->lcn_scan_hold = 1;
        if (typed) {
            rc |= expect_int("row", dsd_scan_mode_enter(g_opts, g_state, DSD_SCAN_MODE_NXDN48), 0);
        }
        g_applied_hz = 852500000U;
        const uint32_t row_carrier = g_state->carrier_seq;
        rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
        rc |= expect_int("opens", g_creates, 1);
        rc |= expect_int("on the row", (long)g_opens[0].freq_hz, 851012500L);
        rc |= expect_int("one boundary, the stream gap", (long)(g_state->carrier_seq - row_carrier), 1);
        dsd_scan_mode_leave(g_opts, g_state);
    }

    /* So does one whose resume tuned its row late: the scan has not taken the landing yet, and the row is still its. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "gain command over a -Y resume after a UDP tune");
    session_on(k_rtl);
    g_opts->scanner_mode = 0;
    g_state->lcn_scan_paused = 1;
    g_state->lcn_scan_resume_pending = 1;
    g_applied_hz = 852500000U;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("on the row", (long)g_opens[0].freq_hz, 851012500L);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "failed policy after a UDP tune");
    session_on(k_rtl);
    g_applied_hz = 852500000U;
    config_input();
    config_key("digital_resample", "off");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("frequency put back", (long)g_opens[1].freq_hz, 852500000L);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "gain command after a UDP tune");
    session_on(k_rtl);
    g_applied_hz = 852500000U;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("frequency", (long)g_opens[0].freq_hz, 852500000L);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "failed bandwidth command after a UDP tune");
    session_on(k_rtl);
    g_applied_hz = 852500000U;
    g_fail_starts = 1;
    const uint32_t bw_carrier = g_state->carrier_seq;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_BW, 24);
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("frequency", (long)g_opens[0].freq_hz, 852500000L);
    rc |= expect_int("frequency put back", (long)g_opens[1].freq_hz, 852500000L);
    rc |= expect_int("bandwidth put back", g_opens[1].bw_khz, 48);
    rc |= expect_int("two boundaries, the carrier left once and the stream gap",
                     (long)(g_state->carrier_seq - bw_carrier), 2);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a config that names a frequency after a UDP tune");
    session_on(k_rtl);
    g_applied_hz = 852500000U;
    config_own_source(k_rtl);
    config_key("rtl_gain", "15");
    rc |= apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("the frequency it names", (long)g_opens[0].freq_hz, 851012500L);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "an Airspy config that names a frequency after a UDP tune");
    session_on(k_airspy);
    g_applied_hz = 852500000U;
    config_own_source(k_airspy);
    config_key("rtl_freq", "851012500");
    config_key("digital_resample", "off");
    rc |= apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("the frequency it names", (long)g_opens[0].freq_hz, 851012500L);

    /* An input that names no frequency runs on the receiver's own until a tune. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "gain command after a UDP tune of an input with no frequency");
    session_on("rtl:0:0:22:0:48:0:2");
    g_opts->rtlsdr_center_freq = 0U;
    g_applied_hz = 852500000U;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    rc |= expect_int("frequency", (long)g_opens[0].freq_hz, 852500000L);

    /* A return to a control channel that timed out, then failed, with nothing following it: the options name the channel
       the receiver never reached. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "policy after a tune nobody followed failed");
    session_on(k_rtl);
    g_opts->rtlsdr_center_freq = 853000000U;
    g_applied_hz = 851012500U;
    config_input();
    config_key("digital_resample", "off");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("where the receiver is", (long)g_opens[0].freq_hz, 851012500L);
    rc |= expect_int("where the receiver was, put back", (long)g_opens[1].freq_hz, 851012500L);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "gain command beside rigctl");
    session_on(k_rtl);
    g_applied_hz = 852500000U;
    g_opts->use_rigctl = 1;
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    rc |= expect_int("frequency", (long)g_opens[0].freq_hz, 851012500L);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "gain command during a manual tune");
    session_on(k_rtl);
    g_applied_hz = 851012500U;
    g_opts->rtlsdr_center_freq = 852000000U;
    dsd_engine_manual_tune_note_pending(g_state, DSD_MANUAL_TUNE_ENTRY, 78U, 852000000U, 851012500U, -1, 0U, 0U);
    rc |= post_i32(DSD_APP_CMD_RTL_SET_GAIN, 30);
    rc |= expect_int("the tune's target", (long)g_opens[0].freq_hz, 852000000L);
    dsd_engine_manual_tune_supersede(g_state);
    return rc;
}

/* D6: a restart that moves the output rate times the decoder for the call at once, and tells the symbol reader, which
   would rescale the new timing again: the old samples per symbol read as another profile's at the new rate. Also when the
   config restates the mode, whose preset writes a Phase 1 timing for 48 kHz. */
static int
test_restart_times_a_phase2_call_for_the_new_rate(void) {
    static const unsigned int k_rates[][3] = {
        /* from, to, samples per symbol at 6000 sym/s */
        {48000U, 24000U, 4U}, {24000U, 48000U, 8U}, {48000U, 48000U, 8U},
        {24000U, 24000U, 4U}, {16000U, 12000U, 2U}, /* the old 3 samples are 4000 sym/s there, nearest Phase 1's 4800 */
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof k_rates / sizeof k_rates[0]; i++) {
        for (int restated = 0; restated <= 1; restated++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "output rate %u -> %u, mode %s", k_rates[i][0], k_rates[i][1],
                         restated ? "restated" : "left");
            rc |= session_on_phase2_call(k_rtl);
            g_output_rate_hz = k_rates[i][0];
            g_reader_rate_hz = (int)k_rates[i][0];
            g_next_output_rate_hz = k_rates[i][1];
            const int before = (int)((k_rates[i][0] + 3000U) / 6000U);
            dsd_state_set_symbol_timing(g_state, before, (before - 1) / 2, 6000);
            config_input();
            config_key("digital_resample", "off");
            if (restated) {
                (void)dsd_user_config_apply_section(&g_cfg, "mode");
                (void)dsd_user_config_apply_key(&g_cfg, "mode", "decode", "tdma");
            }
            rc |= apply();
            rc |= expect_int("opens", g_creates, 1);
            rc |= expect_int("profile", g_state->sps_hunt_idx, DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
            rc |= expect_int("modulation", g_state->rf_mod, 1);
            rc |= expect_int("samples per symbol", g_state->samplesPerSymbol, (long)k_rates[i][2]);
            rc |= expect_int("the symbol rate they stand for", g_state->symbol_timing_symbol_rate_hz, 6000);
            rc |= expect_int("the rate they are at", g_state->symbol_timing_rate_hz, (long)k_rates[i][1]);
            rc |= expect_int("the rate the reader takes them at", g_reader_rate_hz, (long)k_rates[i][1]);
            rc |= expect_next_hunt_entry_keeps(DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
        }
    }
    return rc;
}

/* The [input] a save of the session writes, and the settings beside it a failed config puts back. */
typedef struct {
    char saved[8192];
    double warn_db;
    double squelch;
    int squelch_mode;
    int staged_rate;
    int frame_dmr;
    int analog_only;
    int nfm_width_hz;
    uint32_t freq_hz;
    dsd_airspy_config airspy;
} session_settings;

static void
session_settings_read(session_settings* out) {
    static dsdneoUserConfig saved;
    DSD_MEMSET(out, 0, sizeof *out);
    dsd_snapshot_opts_to_user_config(g_opts, g_state, &saved);
    FILE* stream = tmpfile();
    if (stream) {
        dsd_user_config_render_ini(&saved, stream);
        if (fseek(stream, 0L, SEEK_SET) == 0) {
            const size_t n = fread(out->saved, 1U, sizeof out->saved - 1U, stream);
            out->saved[ferror(stream) ? 0U : n] = '\0'; /* "" fails the comparison (expect_session_settings()) */
        }
        (void)fclose(stream);
    }
    out->warn_db = g_opts->input_warn_db;
    out->squelch = g_opts->rtl_squelch_level;
    out->squelch_mode = g_opts->rtl_squelch_mode;
    out->staged_rate = g_opts->staged_file_sample_rate;
    out->frame_dmr = g_opts->frame_dmr;
    out->analog_only = g_opts->analog_only;
    out->nfm_width_hz = g_opts->analog_nfm_bandwidth_hz;
    out->freq_hz = g_opts->rtlsdr_center_freq;
    out->airspy = g_opts->airspy;
}

static int
expect_session_settings(const session_settings* want) {
    static session_settings now;
    session_settings_read(&now);
    int rc = expect_int("a save was read", want->saved[0] != '\0', 1);
    rc |= expect_str("what a save writes", now.saved, want->saved);
    rc |= expect_int("the level it warned below", fabs(now.warn_db - want->warn_db) < 1e-9, 1);
    rc |= expect_int("the squelch level", fabs(now.squelch - want->squelch) < 1e-12, 1);
    rc |= expect_int("the squelch mode", now.squelch_mode, want->squelch_mode);
    rc |= expect_int("the rate of the file staged for later", now.staged_rate, want->staged_rate);
    rc |= expect_int("the decoder", now.frame_dmr, want->frame_dmr);
    rc |= expect_int("the monitor", now.analog_only, want->analog_only);
    rc |= expect_int("the NFM width", now.nfm_width_hz, want->nfm_width_hz);
    rc |= expect_int("the frequency", (long)now.freq_hz, (long)want->freq_hz);
    rc |= expect_int("the bias tee", now.airspy.bias_tee, want->airspy.bias_tee);
    rc |= expect_int("the gain", now.airspy.sensitivity_gain, want->airspy.sensitivity_gain);
    return rc;
}

/* A DMR session on an Airspy, autosave on, with settings of its own for everything an [input] writes. */
static int
airspy_dmr_session(void) {
    session_on(k_airspy);
    const int rc =
        expect_int("DMR session",
                   dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, g_opts, g_state), 0);
    g_opts->input_warn_db = -40.0;
    g_opts->staged_file_sample_rate = 96000;
    g_opts->analog_nfm_bandwidth_hz = 12500;
    g_state->config_autosave_enabled = 1;
    return rc;
}

/* A new frequency, gain or bias tee, which the Airspy can refuse, reopens it, once, with or without a new volume beside
   it. A start that fails puts back everything the config set on the receive side, [mode] and [analog] included, and says
   so; nothing is tuned or written on the running device. */
static int
test_airspy_frequency_or_control_reopens(void) {
    static const struct {
        const char* key;
        const char* value;
        uint32_t hz;
        int tee;
        int gain;
    } k_cases[] = {{"rtl_freq", "852012500", 852012500U, 0, 10},
                   {"airspy_bias_tee", "true", 851012500U, 1, 10},
                   {"airspy_sensitivity_gain", "17", 851012500U, 0, 17}};

    static session_settings before;
    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        for (int shape = 0; shape < 4; shape++) {
            const int fails = shape & 1;
            const int volume = (shape & 2) ? 3 : 2;
            DSD_SNPRINTF(g_label, sizeof g_label, "airspy %s, volume %d%s", k_cases[i].key, volume,
                         fails ? ", failed" : "");
            rc |= airspy_dmr_session();
            session_settings_read(&before);
            config_own_source(k_airspy);
            config_key("rtl_volume", volume == 3 ? "3" : "2");
            config_key("rtl_gain", "30");
            config_key("rtl_ppm", "5");
            config_key("rtl_sql", "-50");
            config_key("input_warn_db", "-25");
            config_key(k_cases[i].key, k_cases[i].value);
            (void)dsd_user_config_apply_section(&g_cfg, "mode");
            (void)dsd_user_config_apply_key(&g_cfg, "mode", "decode", "analog");
            (void)dsd_user_config_apply_section(&g_cfg, "analog");
            (void)dsd_user_config_apply_key(&g_cfg, "analog", "nfm_bandwidth_hz", "20000");
            g_fail_starts = fails;
            rc |= apply();
            rc |= expect_int("failed", dsd_app_command_test_last_failed(), fails);
            rc |= expect_int("opens", g_creates, 1 + fails);
            rc |= expect_int("native control writes", g_controls, 0);
            rc |= expect_int("tunes", g_tunes, 0);
            rc |= expect_int("opens on the volume", g_opens[0].volume, volume);
            rc |= expect_int("opens on the frequency", (long)g_opens[0].freq_hz, (long)k_cases[i].hz);
            rc |= expect_int("opens on the bias tee", g_opens[0].bias_tee, k_cases[i].tee);
            rc |= expect_int("opens on the gain", g_opens[0].sensitivity_gain, k_cases[i].gain);
            if (fails) {
                rc |= expect_str("the status line", g_state->ui_msg,
                                 "Config not applied: the Airspy input did not start (see log); I/Q capture stopped; "
                                 "autosave off for this session");
                rc |= expect_int("autosave", g_state->config_autosave_enabled, 0);
                rc |= expect_int("back on the bias tee that ran", g_opens[1].bias_tee, 0);
                rc |= expect_int("back on the gain that ran", g_opens[1].sensitivity_gain, 10);
                rc |= expect_int("back on the frequency that ran", (long)g_opens[1].freq_hz, 851012500L);
                rc |= expect_int("back on the decoder that ran", g_opens[1].frame_dmr, 1);
                rc |= expect_session_settings(&before);
            } else {
                rc |= expect_int("the session's volume", g_opts->rtl_volume_multiplier, volume);
                rc |= expect_int("the session's frequency", (long)g_opts->rtlsdr_center_freq, (long)k_cases[i].hz);
                rc |= expect_int("the session's bias tee", g_opts->airspy.bias_tee, k_cases[i].tee);
                rc |= expect_int("the analog monitor", g_opts->analog_only, 1);
                rc |= expect_int("autosave", g_state->config_autosave_enabled, 1);
            }
        }
    }
    return rc;
}

/* A gain the Airspy's mode does not use, or one its AGC sets, is in no control the device runs: a new one reopens nothing
   and is kept for a save and a later change of mode. One the mode uses reopens. */
static int
test_airspy_gain_not_in_use_reopens_nothing(void) {
    static const struct {
        const char* key;
        int mode;
        int lna_agc;
        int mixer_agc;
        int reopens;
    } k_cases[] = {
        {"airspy_linearity_gain", DSD_AIRSPY_SENSITIVITY, 0, 0, 0},
        {"airspy_vga_gain", DSD_AIRSPY_SENSITIVITY, 0, 0, 0},
        {"airspy_sensitivity_gain", DSD_AIRSPY_SENSITIVITY, 0, 0, 1},
        {"airspy_sensitivity_gain", DSD_AIRSPY_LINEARITY, 0, 0, 0},
        {"airspy_linearity_gain", DSD_AIRSPY_LINEARITY, 0, 0, 1},
        {"airspy_lna_gain", DSD_AIRSPY_MANUAL, 1, 0, 0},
        {"airspy_lna_gain", DSD_AIRSPY_MANUAL, 0, 0, 1},
        {"airspy_mixer_gain", DSD_AIRSPY_MANUAL, 0, 1, 0},
        {"airspy_mixer_gain", DSD_AIRSPY_MANUAL, 0, 0, 1},
        {"airspy_vga_gain", DSD_AIRSPY_MANUAL, 1, 1, 1},
        {"airspy_linearity_gain", DSD_AIRSPY_MANUAL, 0, 0, 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "%s under gain mode %d, AGC %d and %d", k_cases[i].key, k_cases[i].mode,
                     k_cases[i].lna_agc, k_cases[i].mixer_agc);
        session_on(k_airspy);
        g_opts->airspy.gain_mode = k_cases[i].mode;
        g_opts->airspy.lna_agc = k_cases[i].lna_agc;
        g_opts->airspy.mixer_agc = k_cases[i].mixer_agc;
        config_own_source(k_airspy);
        g_cfg.airspy = g_opts->airspy;
        config_key(k_cases[i].key, "7");
        const dsd_airspy_config named = g_cfg.airspy;
        rc |= apply();
        rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
        rc |= expect_int("opens", g_creates, k_cases[i].reopens);
        rc |= expect_int("native control writes", g_controls, 0);
        rc |= expect_int("the capture goes on", g_opts->iq_capture_requested, !k_cases[i].reopens);
        static dsdneoUserConfig saved;
        dsd_snapshot_opts_to_user_config(g_opts, g_state, &saved);
        const dsd_airspy_config* kept = &saved.airspy;
        rc |= expect_int("a save's sensitivity gain", kept->sensitivity_gain, named.sensitivity_gain);
        rc |= expect_int("a save's linearity gain", kept->linearity_gain, named.linearity_gain);
        rc |= expect_int("a save's LNA gain", kept->lna_gain, named.lna_gain);
        rc |= expect_int("a save's mixer gain", kept->mixer_gain, named.mixer_gain);
        rc |= expect_int("a save's VGA gain", kept->vga_gain, named.vga_gain);
    }
    return rc;
}

/* What the Airspy runs already is no change: the squelch and the volume apply on the running stream, and the device is
   written nothing it could refuse. */
static int
test_airspy_squelch_and_volume_stay_live(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy volume beside its own frequency and controls");
    int rc = airspy_dmr_session();
    g_controls_rc = -1;
    config_own_source(k_airspy);
    config_key("rtl_volume", "3");
    config_key("rtl_freq", "851.0125M");
    config_key("airspy_bias_tee", "false");
    rc |= apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_untouched();
    rc |= expect_int("volume", g_opts->rtl_volume_multiplier, 3);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy squelch");
    rc |= airspy_dmr_session();
    g_controls_rc = -1;
    config_own_source(k_airspy);
    config_key("rtl_sql", "-50");
    rc |= apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_untouched();
    rc |= expect_int("squelch", g_opts->rtl_squelch_level > 0.0, 1);
    return rc;
}

/* A tune still unanswered, the options naming its target and the receiver on the channel before: a config that names a
   frequency waits, the target's own included, which a late failure would take back after the load. So does one that
   changes a control. A squelch or a volume alone does not, nor a frequency that cannot be read. */
static int
test_airspy_config_during_an_unanswered_tune(void) {
    static const struct {
        const char* key;
        const char* value;
        int refused;
    } k_cases[] = {{"rtl_freq", "852012500", 1},      {"rtl_freq", "851012500", 1}, {"rtl_freq", "853012500", 1},
                   {"airspy_bias_tee", "true", 1},    {"rtl_sql", "-50", 0},        {"rtl_volume", "3", 0},
                   {"rtl_freq", "not a frequency", 0}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "airspy %s = %s during a manual tune", k_cases[i].key, k_cases[i].value);
        session_on(k_airspy);
        g_applied_hz = 851012500U;
        g_opts->rtlsdr_center_freq = 852012500U;
        const uint64_t id = 90U + i;
        dsd_engine_manual_tune_note_pending(g_state, DSD_MANUAL_TUNE_ENTRY, id, 852012500U, 851012500U, -1, 0U, 0U);
        config_own_source(k_airspy);
        config_key(k_cases[i].key, k_cases[i].value);
        rc |= apply();
        rc |= expect_int("refused", dsd_app_command_test_last_failed(), k_cases[i].refused);
        rc |= expect_untouched();
        rc |= expect_int("the tune still awaited", dsd_engine_manual_tune_awaited(), 1);
        rc |= expect_int("the target still named", (long)g_opts->rtlsdr_center_freq, 852012500L);
        if (k_cases[i].refused) {
            rc |= expect_says("Config not applied: a tune is in progress; load it again");
        }
        dsd_engine_manual_tune_completion(id, RTL_STREAM_TUNE_FAILED);
        (void)dsd_engine_manual_tune_poll(g_opts, g_state);
        rc |= expect_int("where the receiver is", (long)g_opts->rtlsdr_center_freq, 851012500L);
    }
    return rc;
}

/* A tune DSD-neo did not make moved the receiver off the options' frequency: a config is compared with where it is. */
static int
test_airspy_config_after_a_udp_tune(void) {
    int rc = 0;
    for (int fails = 0; fails <= 1; fails++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "airspy config on the options' frequency after a UDP tune%s",
                     fails ? ", failed" : "");
        session_on(k_airspy);
        g_applied_hz = 852500000U;
        config_own_source(k_airspy);
        config_key("rtl_freq", "851012500");
        g_fail_starts = fails;
        rc |= apply();
        rc |= expect_int("opens", g_creates, 1 + fails);
        rc |= expect_int("opens on the config's", (long)g_opens[0].freq_hz, 851012500L);
        rc |= expect_int("the session's", (long)g_opts->rtlsdr_center_freq, fails ? 852500000L : 851012500L);
    }

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy config on the receiver's frequency after a UDP tune");
    session_on(k_airspy);
    g_applied_hz = 852500000U;
    const uint32_t carrier = g_state->carrier_seq;
    config_own_source(k_airspy);
    config_key("rtl_freq", "852500000");
    rc |= apply();
    rc |= expect_untouched();
    rc |= expect_int("the options follow", (long)g_opts->rtlsdr_center_freq, 852500000L);
    rc |= expect_int("the carrier left", g_state->carrier_seq != carrier, 1);
    return rc;
}

/* A frequency that cannot be read, or 0, keeps the running one, whatever else reopens. A stopped Airspy opens on it, and
   the start refuses it. */
static int
test_airspy_config_with_an_unreadable_frequency(void) {
    static const char* const k_freqs[] = {"not a frequency", "0"};
    int rc = 0;
    for (size_t i = 0; i < sizeof k_freqs / sizeof k_freqs[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "airspy rtl_freq = %s", k_freqs[i]);
        session_on(k_airspy);
        config_own_source(k_airspy);
        config_key("rtl_freq", k_freqs[i]);
        rc |= apply();
        rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
        rc |= expect_untouched();
        rc |= expect_int("the frequency kept", (long)g_opts->rtlsdr_center_freq, 851012500L);

        config_key("airspy_bias_tee", "true");
        rc |= apply();
        rc |= expect_int("opens", g_creates, 1);
        rc |= expect_int("on the running frequency", (long)g_opens[0].freq_hz, 851012500L);

        session_on(k_airspy);
        g_state->rtl_ctx = NULL;
        rc |= apply();
        rc |= expect_int("a stopped one opens", g_creates, 1);
        rc |= expect_int("with no frequency", (long)g_opens[0].freq_hz, 0L);
    }
    return rc;
}

/* A scan that keeps the tuner keeps its row: the config's frequency, which a save made on another row holds, moves
   nothing, while a control still reopens the Airspy, on the row. A paused scan, or one the config turns off, leaves the
   frequency to the config. */
static int
test_airspy_config_under_a_scan(void) {
    enum { SCAN_Y, SCAN_TRUNK, SCAN_Y_PAUSED, SCAN_TRUNK_PAUSED, SCAN_Y_TURNED_OFF, SCAN_KINDS };

    static const char* const k_names[] = {"-Y", "trunk", "paused -Y", "paused trunk", "-Y the config turns off"};
    int rc = 0;
    for (int kind = 0; kind < SCAN_KINDS; kind++) {
        for (int tee = 0; tee <= 1; tee++) {
            const int kept = kind == SCAN_Y || kind == SCAN_TRUNK;
            const int trunk = kind == SCAN_TRUNK || kind == SCAN_TRUNK_PAUSED;
            DSD_SNPRINTF(g_label, sizeof g_label, "airspy config under a %s scan%s", k_names[kind],
                         tee ? ", with the bias tee" : "");
            session_on(k_airspy);
            g_opts->scanner_mode = kind == SCAN_Y || kind == SCAN_Y_TURNED_OFF;
            g_opts->trunk_scan_enabled = trunk;
            g_state->lcn_scan_hold = kind == SCAN_Y;
            g_state->lcn_scan_paused = kind == SCAN_Y_PAUSED;
            g_state->trunk_scan_paused = kind == SCAN_TRUNK_PAUSED;
            config_own_source(k_airspy);
            config_key("rtl_freq", "852012500");
            if (tee) {
                config_key("airspy_bias_tee", "true");
            }
            if (kind == SCAN_Y_TURNED_OFF) {
                (void)dsd_user_config_apply_section(&g_cfg, "trunking");
                (void)dsd_user_config_apply_key(&g_cfg, "trunking", "scanner", "false");
            }
            rc |= apply();
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            const long want = kept ? 851012500L : 852012500L;
            if (kept && !tee) {
                rc |= expect_untouched();
            } else {
                rc |= expect_int("opens", g_creates, 1);
                rc |= expect_int("opens on", (long)g_opens[0].freq_hz, want);
            }
            rc |= expect_int("the frequency", (long)g_opts->rtlsdr_center_freq, want);
            g_opts->trunk_scan_enabled = 0;
            g_state->trunk_scan_paused = 0;
        }
    }

    /* The row's own tune is not one the config's frequency waits for. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy config during a -Y row's tune");
    session_on(k_airspy);
    g_opts->scanner_mode = 1;
    g_tune_outstanding = 1;
    config_own_source(k_airspy);
    config_key("rtl_freq", "852012500");
    rc |= apply();
    g_tune_outstanding = 0;
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_untouched();
    return rc;
}

/* A scan as a config finds it: running with the tuner, held or rotating, paused, or turned off by the config. */
typedef enum {
    SCAN_Y,
    SCAN_Y_HELD,
    SCAN_TRUNK,
    SCAN_TRUNK_HELD,
    SCAN_Y_PAUSED,
    SCAN_TRUNK_PAUSED,
    SCAN_Y_OFF,
    SCANS
} scan_case;

static const char* const k_scans[SCANS] = {
    "-Y", "held -Y", "trunk", "held trunk", "paused -Y", "paused trunk", "-Y the config turns off"};

/* The receiver on the scan's row, not on the channel its input was opened on. Returns whether the scan keeps it. */
static int
scan_on_a_row(scan_case scan, uint32_t row_hz) {
    g_opts->rtlsdr_center_freq = row_hz;
    g_opts->scanner_mode = scan == SCAN_Y || scan == SCAN_Y_HELD || scan == SCAN_Y_OFF;
    g_opts->trunk_scan_enabled = scan == SCAN_TRUNK || scan == SCAN_TRUNK_HELD || scan == SCAN_TRUNK_PAUSED;
    g_state->lcn_scan_hold = scan == SCAN_Y_HELD;
    g_state->trunk_scan_hold = scan == SCAN_TRUNK_HELD;
    g_state->lcn_scan_paused = scan == SCAN_Y_PAUSED;
    g_state->trunk_scan_paused = scan == SCAN_TRUNK_PAUSED;
    return scan <= SCAN_TRUNK_HELD;
}

static void
config_turns_the_scanner_off(scan_case scan) {
    if (scan == SCAN_Y_OFF) {
        (void)dsd_user_config_apply_section(&g_cfg, "trunking");
        (void)dsd_user_config_apply_key(&g_cfg, "trunking", "scanner", "false");
    }
}

/* What a save writes and what the next start opens from it: @p hz. */
static int
expect_saved_frequency(uint32_t hz) {
    static dsdneoUserConfig saved;
    static dsd_opts next;
    static dsd_state next_state;
    dsd_snapshot_opts_to_user_config(g_opts, g_state, &saved);
    int rc = expect_int("a save's frequency", (long)strtoul(saved.rtl_freq, NULL, 10), (long)hz);
    initOpts(&next);
    dsd_apply_user_config_to_opts(&saved, &next, &next_state);
    char want[16];
    DSD_SNPRINTF(want, sizeof want, ":%u:", hz);
    rc |= expect_int("the next start's spec names it", strstr(next.audio_in_dev, want) != NULL, 1);
    return rc;
}

/* An RTL-SDR or rtl_tcp config's frequency moves a scan's row no more than an Airspy's: an [input] other than the one
   the receiver was opened with opens it on the row, one that differs in the frequency alone included, and so again each
   time it is loaded; one that repeats it reopens nothing. A scan that is paused, or that the config turns off, leaves the
   frequency to the config. */
static int
test_rtl_config_under_a_scan(void) {
    static const struct {
        const char* dev;
        const char* own;    /* the frequency the spec was opened on; NULL: it names none */
        const char* source; /* config_own_source()'s name for it */
    } k_inputs[] = {{k_rtl, "851012500", k_rtl},
                    {"rtltcp:127.0.0.1:1234:851012500:22:0:48:0:2", "851012500", k_rtltcp},
                    {k_rtltcp, NULL, k_rtltcp},
                    {"rtl:0", NULL, k_rtl}};

    static const struct {
        const char* name;
        const char* freq; /* NULL: the input's own */
        const char* key;
        const char* value;
        int gain;
        int bw_khz;
    } k_configs[] = {{"the running input's own", NULL, "rtl_gain", "22", 22, 48},
                     {"another frequency", "852012500", "rtl_gain", "22", 22, 48},
                     {"another frequency and gain", "852012500", "rtl_gain", "15", 15, 48},
                     {"another frequency and bandwidth", "852012500", "rtl_bw_khz", "24", 22, 24},
                     {"another device or server", "852012500", NULL, NULL, 22, 48}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_inputs / sizeof k_inputs[0]; i++) {
        for (int scan = 0; scan < SCANS; scan++) {
            for (size_t c = 0; c < sizeof k_configs / sizeof k_configs[0]; c++) {
                if (!k_configs[c].freq && !k_inputs[i].own) {
                    continue;
                }
                DSD_SNPRINTF(g_label, sizeof g_label, "%s: a config with %s, %s scan", k_inputs[i].dev,
                             k_configs[c].name, k_scans[scan]);
                session_on(k_inputs[i].source);
                DSD_SNPRINTF(g_opts->audio_in_dev, sizeof g_opts->audio_in_dev, "%s", k_inputs[i].dev);
                dsd_engine_note_stream_source(g_opts, g_state, 0);
                const int kept = scan_on_a_row((scan_case)scan, 853012500U);
                config_own_source(k_inputs[i].source);
                config_key("rtl_gain", "22");
                config_key("rtl_ppm", "0");
                config_key("rtl_bw_khz", "48");
                config_key("rtl_sql", "0");
                config_key("rtl_volume", "2");
                config_key("rtl_freq", k_configs[c].freq ? k_configs[c].freq : k_inputs[i].own);
                if (k_configs[c].key) {
                    config_key(k_configs[c].key, k_configs[c].value);
                } else {
                    config_key("rtl_device", "1");
                    config_key("rtltcp_port", "4321");
                }
                config_turns_the_scanner_off((scan_case)scan);
                g_opts->rtl_squelch_level = 0.0;
                rc |= apply();
                rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
                const int same = !k_configs[c].freq;
                const long on = kept || same ? 853012500L : 852012500L;
                if (same) {
                    rc |= expect_untouched();
                    rc |= expect_str("the input", g_opts->audio_in_dev, k_inputs[i].dev);
                } else {
                    rc |= expect_int("opens", g_creates, 1);
                    rc |= expect_int("opens on", (long)g_opens[0].freq_hz, on);
                    rc |= expect_int("opens at the gain", g_opens[0].gain, k_configs[c].gain);
                    rc |= expect_int("opens at the bandwidth", g_opens[0].bw_khz, k_configs[c].bw_khz);
                    rc |= expect_int("the session's gain", g_opts->rtl_gain_value, k_configs[c].gain);
                }
                rc |= expect_int("the session's frequency", (long)g_opts->rtlsdr_center_freq, on);
                rc |= expect_saved_frequency((uint32_t)on);
                /* The same config again: on the row it still names another channel than the input was opened on. */
                count_opens_anew();
                g_opts->iq_capture_requested = 1;
                rc |= apply();
                rc |= expect_int("opens again", g_creates, kept && !same);
                rc |= expect_int("and stays", (long)g_opts->rtlsdr_center_freq, on);
                g_opts->trunk_scan_enabled = 0;
                g_state->trunk_scan_paused = 0;
                g_state->trunk_scan_hold = 0;
            }
        }
    }
    return rc;
}

/* Another kind of receiver opens on the row too, and a stopped one does. A SoapySDR device that runs takes no frequency
   from a config at all. */
static int
test_other_receivers_open_on_the_scans_row(void) {
    static const struct {
        const char* runs;
        const char* named;
        int stopped;
        int opens;
    } k_cases[] = {{k_rtl, k_airspy, 0, 1},  {k_rtl, k_soapy, 0, 1}, {k_airspy, k_rtl, 0, 1},   {k_soapy, k_rtl, 0, 1},
                   {k_soapy, k_soapy, 0, 0}, {k_rtl, k_rtl, 1, 1},   {k_airspy, k_airspy, 1, 1}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "a config that names %s over %s%s, -Y scan", k_cases[i].named,
                     k_cases[i].runs, k_cases[i].stopped ? ", stopped" : "");
        session_on(k_cases[i].runs);
        if (k_cases[i].stopped) {
            g_state->rtl_ctx = NULL;
        }
        (void)scan_on_a_row(SCAN_Y, 853012500U);
        config_own_source(k_cases[i].named);
        config_key("rtl_freq", "852012500");
        rc |= apply();
        rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
        rc |= expect_int("opens", g_creates, k_cases[i].opens);
        if (k_cases[i].opens) {
            rc |= expect_int("opens on the row", (long)g_opens[0].freq_hz, 853012500L);
        }
        rc |= expect_int("the session's frequency", (long)g_opts->rtlsdr_center_freq, 853012500L);
    }
    return rc;
}

/* A config that repeats the [input] the receiver was opened with leaves it on the channel it was tuned to since, on a
   gain edited since too, which goes back in one restart there: with a rigctl peer, which is asked for nothing. */
static int
test_rtl_config_reloaded_stays_on_the_channel(void) {
    int rc = 0;
    for (int rigctl = 0; rigctl <= 1; rigctl++) {
        for (int gain = 22; gain <= 30; gain += 8) {
            DSD_SNPRINTF(g_label, sizeof g_label, "the opening config after a tune and a live gain of %d%s", gain,
                         rigctl ? ", beside rigctl" : "");
            session_on(k_rtl);
            g_opts->use_rigctl = rigctl;
            g_opts->rtlsdr_center_freq = 852012500U;
            g_applied_hz = rigctl ? 0U : 852012500U;
            g_peer_hz = 852012500U;
            g_opts->rtl_gain_value = gain;
            config_own_source(k_rtl);
            rc |= apply();
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            rc |= expect_int("opens", g_creates, gain != 22);
            if (gain != 22) {
                rc |= expect_int("opens on the tuned channel", (long)g_opens[0].freq_hz, 852012500L);
                rc |= expect_int("opens at the config's gain", g_opens[0].gain, 22);
            }
            rc |= expect_int("tunes", g_tunes, 0);
            rc |= expect_int("the session's frequency", (long)g_opts->rtlsdr_center_freq, 852012500L);
            rc |= expect_str("the input", g_opts->audio_in_dev, k_rtl);
        }
    }
    g_opts->use_rigctl = 0;
    return rc;
}

/* An rtl_tcp config for the server in use, without a frequency, keeps the squelch it does not name: a new gain restarts
   the receiver on it, and a DSP bandwidth waits for an [input] that opens the receiver. */
static int
test_rtltcp_config_keeps_the_squelch_it_omits(void) {
    static const struct {
        const char* key;
        const char* value;
        int opens;
    } k_cases[] = {{"rtl_gain", "30", 1}, {"rtl_bw_khz", "24", 0}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "rtl_tcp in use, %s alone", k_cases[i].key);
        session_on(k_rtltcp);
        g_opts->rtl_squelch_level = dsd_squelch_level_from_sql(-50.0);
        config_own_source(k_rtltcp);
        config_key(k_cases[i].key, k_cases[i].value);
        rc |= apply();
        rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
        rc |= expect_int("opens", g_creates, k_cases[i].opens);
        rc |= expect_int("the bandwidth", g_opts->rtl_dsp_bw_khz, 48);
        static dsdneoUserConfig saved;
        dsd_snapshot_opts_to_user_config(g_opts, g_state, &saved);
        rc |= expect_int("a save's squelch", saved.rtl_sql, -50);
        rc |= expect_int("a save's squelch mode", saved.rtl_sql_mode, DSD_SQUELCH_MODE_LEVEL);
    }
    return rc;
}

/* The limit of comparing a config with the [input] the receiver was opened with: a DSP bandwidth, volume or squelch
   edited since stays when a config repeats that [input]. */
static int
test_rtl_config_repeated_undoes_no_live_edit(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "the opening config after live edits");
    session_on(k_rtl);
    dsd_opts_set_rtl_dsp_bw(g_opts, 24, DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    g_opts->rtl_volume_multiplier = 3;
    g_opts->rtl_squelch_level = dsd_squelch_level_from_sql(-50.0);
    config_own_source(k_rtl);
    config_key("rtl_sql", "0");
    int rc = apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_untouched();
    static dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(g_opts, g_state, &saved);
    rc |= expect_int("a save's bandwidth", saved.rtl_bw_khz, 24);
    rc |= expect_int("a save's volume", saved.rtl_volume, 3);
    rc |= expect_int("a save's squelch", saved.rtl_sql, -50);
    return rc;
}

/* A stopped receiver a config names while a scan goes on opens on the scan's row, the channel it was opened on
   included, whatever frequency the config names. */
static int
test_rtl_config_over_a_stopped_receiver(void) {
    static const char* const k_devs[] = {k_rtl, "rtltcp:127.0.0.1:1234:851012500:22:0:48:0:2"};
    static const char* const k_freqs[] = {"851012500", "852012500"};
    int rc = 0;
    for (size_t d = 0; d < sizeof k_devs / sizeof k_devs[0]; d++) {
        for (size_t f = 0; f < sizeof k_freqs / sizeof k_freqs[0]; f++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "%s stopped, rtl_freq = %s, -Y scan", k_devs[d], k_freqs[f]);
            session_on(d == 0 ? k_rtl : k_rtltcp);
            DSD_SNPRINTF(g_opts->audio_in_dev, sizeof g_opts->audio_in_dev, "%s", k_devs[d]);
            g_state->rtl_ctx = NULL;
            (void)scan_on_a_row(SCAN_Y, 851012500U);
            config_own_source(d == 0 ? k_rtl : k_rtltcp);
            config_key("rtl_freq", k_freqs[f]);
            rc |= apply();
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            rc |= expect_int("opens", g_creates, 1);
            rc |= expect_int("on the row", (long)g_opens[0].freq_hz, 851012500L);
            rc |= expect_int("a stream runs", g_state->rtl_ctx != NULL, 1);
        }
    }
    return rc;
}

/* A command whose restart fails, and the start that would put the input back too, says that no input runs, after what
   it says of itself; one whose input came back does not. */
static int
test_commands_say_that_no_input_runs(void) {
    static const struct {
        const char* name;
        const char* dev;
        int cmd; /* 0: an Airspy setting */
        int32_t value;
        int starts; /* it tries, the recovery's included */
        const char* says;
    } k_cases[] = {
        {"the Airspy row", k_rtl, DSD_APP_CMD_AIRSPY_ENABLE_INPUT, 0, 2,
         "Failed: the Airspy input did not start (see log); I/Q capture stopped"},
        {"RTL_SET_BW", k_rtl, DSD_APP_CMD_RTL_SET_BW, 24, 2,
         "Failed: the RTL-SDR input did not start (see log); I/Q capture stopped"},
        {"an Airspy setting", k_airspy, 0, 0, 2, "Failed: Airspy setting; I/Q capture stopped"},
        {"RTL_SET_DEV", k_rtl, DSD_APP_CMD_RTL_SET_DEV, 1, 2,
         "Failed: RTL device -> index 1 (see log); I/Q capture stopped"},
        {"RTL_SET_GAIN", k_rtl, DSD_APP_CMD_RTL_SET_GAIN, 30, 1, "Failed: RTL gain -> 30; I/Q capture stopped"},
        {"RTL_RESTART", k_rtl, DSD_APP_CMD_RTL_RESTART, 0, 1, "Failed: RTL-SDR input restart; I/Q capture stopped"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        for (int lost = 0; lost <= 1; lost++) {
            if (!lost && k_cases[i].starts == 1) {
                continue; /* it has nothing to put back */
            }
            DSD_SNPRINTF(g_label, sizeof g_label, "%s that fails, the input %s", k_cases[i].name,
                         lost ? "lost" : "put back");
            session_on(k_cases[i].dev);
            g_fail_starts = lost ? k_cases[i].starts : 1;
            if (k_cases[i].cmd == 0) {
                rc |= post_airspy_setting("airspy_sample_rate", "2500000");
            } else if (k_cases[i].cmd == DSD_APP_CMD_AIRSPY_ENABLE_INPUT || k_cases[i].cmd == DSD_APP_CMD_RTL_RESTART) {
                rc |= post_empty(k_cases[i].cmd);
            } else {
                rc |= post_i32(k_cases[i].cmd, k_cases[i].value);
            }
            rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
            rc |= expect_int("opens", g_creates, k_cases[i].starts);
            rc |= expect_int("a stream runs", g_state->rtl_ctx != NULL, !lost);
            char want[sizeof g_state->ui_msg];
            DSD_SNPRINTF(want, sizeof want, "%s%s", k_cases[i].says, lost ? "; no radio input is running" : "");
            rc |= expect_str("the status line", g_state->ui_msg, want);
        }
    }
    return rc;
}

/* With a rigctl peer the frequency is the peer's: a config tunes it before anything reopens, and one it refuses is not
   applied. A reopen that fails after it puts the peer back too, or says that it stayed. */
static int
test_airspy_config_beside_rigctl(void) {
    static session_settings before;
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy config beside rigctl");
    int rc = airspy_dmr_session();
    g_opts->use_rigctl = 1;
    config_own_source(k_airspy);
    config_key("rtl_freq", "852012500");
    rc |= apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_int("opens", g_creates, 0);
    rc |= expect_int("tunes", g_tunes, 1);
    rc |= expect_int("the peer's frequency", (long)g_tuned_hz[0], 852012500L);
    rc |= expect_int("the session's frequency", (long)g_opts->rtlsdr_center_freq, 852012500L);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy config a rigctl peer refuses");
    rc |= airspy_dmr_session();
    g_opts->use_rigctl = 1;
    session_settings_read(&before);
    config_own_source(k_airspy);
    config_key("rtl_freq", "852012500");
    config_key("airspy_bias_tee", "true");
    config_key("rtl_sql", "-50");
    config_key("rtl_volume", "3");
    config_key("rtl_gain", "30");
    config_key("input_warn_db", "-25");
    (void)dsd_user_config_apply_section(&g_cfg, "mode");
    (void)dsd_user_config_apply_key(&g_cfg, "mode", "decode", "analog");
    g_tune_rc[0] = -1;
    rc |= apply();
    rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
    rc |= expect_str("the status line", g_state->ui_msg,
                     "Config not applied: the rigctl peer did not confirm the frequency; autosave off for this "
                     "session");
    rc |= expect_int("opens", g_creates, 0);
    rc |= expect_int("tunes", g_tunes, 1);
    rc |= expect_int("the capture goes on", g_opts->iq_capture_requested, 1);
    rc |= expect_session_settings(&before);

    for (int stays = 0; stays <= 1; stays++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "airspy config beside rigctl whose reopen fails, the peer %s",
                     stays ? "staying" : "going back");
        rc |= airspy_dmr_session();
        g_opts->use_rigctl = 1;
        config_own_source(k_airspy);
        config_key("rtl_freq", "852012500");
        config_key("airspy_bias_tee", "true");
        g_fail_starts = 1;
        g_tune_rc[1] = stays ? -1 : 0;
        rc |= apply();
        rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
        rc |= expect_int("opens", g_creates, 2);
        rc |= expect_int("tunes", g_tunes, 2);
        rc |= expect_int("the peer sent back", (long)g_tuned_hz[1], 851012500L);
        rc |= expect_int("where the peer is", (long)g_opts->rtlsdr_center_freq, stays ? 852012500L : 851012500L);
        rc |= expect_says("Config not applied");
        rc |= expect_int("said", strstr(g_state->ui_msg, "the rigctl peer stays on 852.012500 MHz") != NULL, stays);
        rc |= expect_says("; I/Q capture stopped");
        rc |= expect_says("; autosave off for this session");
    }
    g_opts->use_rigctl = 0;
    return rc;
}

/* The peer goes back to the frequency it had confirmed, which the options need not name: a scan's step can move the peer
   and fail on the receiver. One whose reply to that is lost is on neither for certain: the status line says so, and the
   next config that names a frequency, the options' own included, asks the peer again. */
static int
test_rigctl_peer_goes_back_where_it_was(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a rigctl peer on another frequency than the options'");
    int rc = airspy_dmr_session();
    g_opts->use_rigctl = 1;
    g_peer_hz = 854012500U;
    config_own_source(k_airspy);
    config_key("rtl_freq", "852012500");
    config_key("airspy_bias_tee", "true");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
    rc |= expect_int("tunes", g_tunes, 2);
    rc |= expect_int("back where it was", (long)g_peer_hz, 854012500L);
    rc |= expect_int("which the options name", (long)g_opts->rtlsdr_center_freq, 854012500L);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a rigctl peer whose last reply is lost");
    rc |= airspy_dmr_session();
    g_opts->use_rigctl = 1;
    config_own_source(k_airspy);
    config_key("rtl_freq", "852012500");
    config_key("airspy_bias_tee", "true");
    g_fail_starts = 1;
    g_tune_rc[1] = REPLY_LOST;
    rc |= apply();
    rc |= expect_str("the status line", g_state->ui_msg,
                     "Config not applied (see log); the rigctl peer's frequency is not known; I/Q capture stopped; "
                     "autosave off for this session");
    rc |= expect_int("the old frequency named", (long)g_opts->rtlsdr_center_freq, 851012500L);
    static const char* const k_next[] = {"851012500", "852012500"};
    for (size_t i = 0; i < sizeof k_next / sizeof k_next[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "rtl_freq = %s to a rigctl peer that is lost", k_next[i]);
        rc |= airspy_dmr_session();
        g_opts->use_rigctl = 1;
        g_peer_hz = 0U;
        config_own_source(k_airspy);
        config_key("rtl_freq", k_next[i]);
        rc |= apply();
        rc |= expect_int("asked", g_tunes, 1);
        rc |= expect_int("for it", (long)g_tuned_hz[0], strtol(k_next[i], NULL, 10));
        rc |= apply();
        rc |= expect_int("once", g_tunes, 1);
    }

    /* The channel an RTL-SDR was opened on is no request, wherever the peer is. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a config that repeats the input beside a rigctl peer elsewhere");
    session_on(k_rtl);
    g_opts->use_rigctl = 1;
    g_peer_hz = 854012500U;
    g_opts->rtlsdr_center_freq = 854012500U;
    config_own_source(k_rtl);
    rc |= apply();
    rc |= expect_untouched();
    rc |= expect_int("the frequency kept", (long)g_opts->rtlsdr_center_freq, 854012500L);
    g_opts->use_rigctl = 0;
    return rc;
}

/* The peer is asked first whichever radio runs and whichever the config names, a stopped one included, and one that
   refuses leaves the session as it was. */
static int
test_rigctl_peer_goes_first_whatever_radio_ran(void) {
    static const struct {
        const char* runs;
        const char* named;
        int stopped;
        int opens;
    } k_cases[] = {{k_rtl, k_airspy, 0, 1}, {k_airspy, k_rtl, 0, 1}, {k_rtl, k_soapy, 0, 1},
                   {k_rtl, k_rtl, 0, 1},    {k_rtl, k_rtl, 1, 1},    {k_airspy, k_airspy, 1, 1}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        for (int refuses = 0; refuses <= 1; refuses++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "a config that names %s over %s%s, the rigctl peer %s",
                         k_cases[i].named, k_cases[i].runs, k_cases[i].stopped ? ", stopped" : "",
                         refuses ? "refusing" : "taking it");
            session_on(k_cases[i].runs);
            g_opts->use_rigctl = 1;
            if (k_cases[i].stopped) {
                g_state->rtl_ctx = NULL;
            }
            config_own_source(k_cases[i].named);
            config_key("rtl_freq", "852012500");
            g_tune_rc[0] = refuses ? -1 : 0;
            rc |= apply();
            rc |= expect_int("failed", dsd_app_command_test_last_failed(), refuses);
            rc |= expect_int("tunes", g_tunes, 1);
            rc |= expect_int("the peer asked for", (long)g_tuned_hz[0], 852012500L);
            rc |= expect_int("opens", g_creates, refuses ? 0 : k_cases[i].opens);
            rc |= expect_int("the frequency", (long)g_opts->rtlsdr_center_freq, refuses ? 851012500L : 852012500L);
            if (refuses) {
                rc |= expect_str("the input", g_opts->audio_in_dev, k_cases[i].runs);
                rc |= expect_says("Config not applied: the rigctl peer did not confirm the frequency");
            }
        }
    }
    g_opts->use_rigctl = 0;
    return rc;
}

/* An [input] that builds no whole input (an rtl_tcp source without a host) asks for no frequency: not of the peer, and
   not while a tune is unanswered. */
static int
test_incomplete_input_asks_for_no_frequency(void) {
    static const char* const k_runs[] = {k_airspy, k_rtl};
    int rc = 0;
    for (size_t i = 0; i < sizeof k_runs / sizeof k_runs[0]; i++) {
        for (int tuning = 0; tuning <= 1; tuning++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "rtl_tcp with a frequency and no host over %s%s", k_runs[i],
                         tuning ? " during a tune" : " beside rigctl");
            session_on(k_runs[i]);
            g_opts->use_rigctl = !tuning;
            g_tune_outstanding = tuning;
            config_input();
            config_key("source", "rtltcp");
            config_key("rtl_freq", "852012500");
            rc |= apply();
            g_tune_outstanding = 0;
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            rc |= expect_untouched();
            rc |= expect_int("tunes", g_tunes, 0);
            rc |= expect_int("the frequency", (long)g_opts->rtlsdr_center_freq, 851012500L);
        }
    }
    g_opts->use_rigctl = 0;
    return rc;
}

/* A config that moves the peer off the frequency it had confirmed leaves the carrier, whatever the options named, and so
   does one whose peer took the request and lost the reply, or confirmed from an unknown position: a reception does not
   go on there. One whose peer came back with the rollback, or refused, leaves nothing. */
static int
test_rigctl_peer_moved_leaves_the_carrier(void) {
    static const struct {
        const char* name;
        uint32_t ran_hz;
        int reopens;
        int fail_starts;
        int tune_rc[2];
        int failed;
        int left;
    } k_cases[] = {
        {"moved", 854012500U, 0, 0, {0, 0}, 0, 1},
        {"moved, with a reopen", 854012500U, 1, 0, {0, 0}, 0, 1},
        {"brought back", 854012500U, 1, 1, {0, 0}, 1, 0},
        {"sent back, the reply lost", 854012500U, 1, 1, {0, REPLY_LOST}, 1, 1},
        {"refusing", 854012500U, 0, 0, {-1, 0}, 1, 0},
        {"losing the reply", 854012500U, 0, 0, {REPLY_LOST, 0}, 1, 1},
        {"confirming from an unknown position", 0U, 0, 0, {0, 0}, 0, 1},
        {"confirming from an unknown position, the reply back lost", 0U, 1, 1, {0, REPLY_LOST}, 1, 1},
        {"refusing from an unknown position", 0U, 0, 0, {-1, 0}, 1, 0},
        {"losing the reply from an unknown position", 0U, 0, 0, {REPLY_LOST, 0}, 1, 1},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "a rigctl peer off the options' channel, %s", k_cases[i].name);
        rc |= airspy_dmr_session();
        g_opts->use_rigctl = 1;
        g_peer_hz = k_cases[i].ran_hz;
        config_own_source(k_airspy);
        config_key("rtl_freq", "851012500"); /* the options' own */
        if (k_cases[i].reopens) {
            config_key("airspy_bias_tee", "true");
        }
        g_fail_starts = k_cases[i].fail_starts;
        DSD_MEMCPY(g_tune_rc, k_cases[i].tune_rc, sizeof k_cases[i].tune_rc);
        const uint32_t tuning = g_state->tuning_gen;
        const uint32_t carrier = g_state->carrier_seq;
        rc |= apply();
        rc |= expect_int("failed", dsd_app_command_test_last_failed(), k_cases[i].failed);
        rc |= expect_int("the tuning moved", g_state->tuning_gen != tuning, k_cases[i].left);
        if (!k_cases[i].reopens) {
            rc |= expect_int("the carrier left", g_state->carrier_seq != carrier, k_cases[i].left);
        }
    }
    g_opts->use_rigctl = 0;
    return rc;
}

/* A config that puts a tuned receiver in place of an I/Q replay or a raw stream asks the peer first too. A start that
   fails puts the replay or stream back, which does not hear the peer: that stays, the status line says where, and the
   channel is not left. One that keeps the input asks for nothing. */
static int
test_rigctl_peer_goes_first_over_a_fixed_input(void) {
    static const char* const k_runs[] = {"iqreplay:/nowhere/call.json", "iqtcp:127.0.0.1:1234:240000:cs16:851012500"};
    static const char* const k_named[] = {k_airspy, k_rtl};

    enum { TAKES, REFUSES, START_FAILS, ANSWERS };

    int rc = 0;
    for (size_t r = 0; r < sizeof k_runs / sizeof k_runs[0]; r++) {
        for (int i = 0; i < 2 * ANSWERS; i++) {
            const int answer = i % ANSWERS;
            const char* named = k_named[i / ANSWERS];
            DSD_SNPRINTF(g_label, sizeof g_label, "%s in place of %s beside rigctl, case %d", named, k_runs[r], answer);
            session_on(k_runs[r]);
            g_opts->use_rigctl = 1;
            g_opts->iq_capture_requested = 0;
            config_own_source(named);
            config_key("rtl_freq", "852012500");
            g_tune_rc[0] = answer == REFUSES ? -1 : 0;
            g_fail_starts = answer == START_FAILS;
            const uint32_t tuning = g_state->tuning_gen;
            rc |= apply();
            rc |= expect_int("failed", dsd_app_command_test_last_failed(), answer != TAKES);
            rc |= expect_int("tunes", g_tunes, 1);
            rc |= expect_int("the peer asked for", (long)g_tuned_hz[0], 852012500L);
            rc |= expect_int("opens", g_creates, answer == TAKES ? 1 : (answer == REFUSES ? 0 : 2));
            rc |= expect_int("the frequency", (long)g_opts->rtlsdr_center_freq,
                             answer == TAKES ? 852012500L : 851012500L);
            if (answer != TAKES) {
                rc |= expect_str("the input", g_opts->audio_in_dev, k_runs[r]);
                /* A replay started again is another carrier, as at any start of one. */
                rc |= expect_int("the tuning stayed", g_state->tuning_gen == tuning, r != 0 || answer == REFUSES);
            }
            if (answer == START_FAILS) {
                rc |= expect_says("the rigctl peer stays on 852.012500 MHz");
            }
        }
        DSD_SNPRINTF(g_label, sizeof g_label, "a config that keeps %s beside rigctl", k_runs[r]);
        session_on(k_runs[r]);
        g_opts->use_rigctl = 1;
        config_input();
        config_key("source", "rtltcp");
        config_key("rtl_freq", "852012500");
        rc |= apply();
        rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
        rc |= expect_untouched();
    }
    g_opts->use_rigctl = 0;
    return rc;
}

/* Controls the device refused to go back to (Signal search's restore) are not known to run, whatever the options say:
   the next config opens the Airspy on them, once, even one that asks for the options' own. Writing a setting does too;
   one that is refused leaves them as unknown as they were. */
static int
test_airspy_unconfirmed_controls_reopen(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy config over unconfirmed controls");
    session_on(k_airspy);
    g_opts->airspy_controls_unconfirmed = 1;
    config_own_source(k_airspy);
    int rc = apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("on the gain it asks for", g_opens[0].sensitivity_gain, 10);
    rc |= expect_int("confirmed", g_opts->airspy_controls_unconfirmed, 0);
    rc |= apply();
    rc |= expect_int("and no more", g_creates, 1);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy setting over unconfirmed controls");
    session_on(k_airspy);
    g_opts->airspy_controls_unconfirmed = 1;
    g_controls_rc = -1;
    rc |= post_airspy_setting("airspy_sensitivity_gain", "10");
    rc |= expect_int("refused", g_controls, 1);
    rc |= expect_int("still unconfirmed", g_opts->airspy_controls_unconfirmed, 1);
    g_controls_rc = 0;
    rc |= post_airspy_setting("airspy_sensitivity_gain", "10");
    rc |= expect_int("written", g_controls, 2);
    rc |= expect_int("confirmed", g_opts->airspy_controls_unconfirmed, 0);
    rc |= expect_int("opens", g_creates, 0);
    return rc;
}

/* Whatever the next config names, a mode or a squelch alone included: it opens the Airspy on the session's controls. */
static int
test_unconfirmed_controls_reopen_for_any_config(void) {
    static const char* const k_configs[] = {"a mode alone", "a squelch alone", "a source without a device", "a policy"};
    int rc = 0;
    for (size_t i = 0; i < sizeof k_configs / sizeof k_configs[0]; i++) {
        for (int confirmed = 0; confirmed <= 1; confirmed++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "%s over %s controls", k_configs[i],
                         confirmed ? "confirmed" : "unconfirmed");
            session_on(k_airspy);
            g_opts->airspy_controls_unconfirmed = !confirmed;
            if (i == 0) {
                dsd_user_config_init(&g_cfg);
                (void)dsd_user_config_apply_section(&g_cfg, "mode");
                (void)dsd_user_config_apply_key(&g_cfg, "mode", "decode", "dmr");
            } else {
                config_input();
                config_key(i == 1 ? "rtl_sql" : (i == 2 ? "source" : "digital_resample"),
                           i == 1 ? "-50" : (i == 2 ? "rtl" : "auto"));
            }
            rc |= apply();
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            rc |= expect_int("opens", g_creates, !confirmed);
            rc |= expect_int("confirmed", g_opts->airspy_controls_unconfirmed, 0);
        }
    }
    return rc;
}

/* The status line names this command's own failure: not an earlier message with a note after it, and not the output's
   failure over the radio's. */
static int
test_failed_config_says_its_own_reason(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a failed radio and a failed output");
    int rc = airspy_dmr_session();
    g_opts->audio_out_type = 0;
    config_own_source(k_airspy);
    config_key("airspy_bias_tee", "true");
    (void)dsd_user_config_apply_section(&g_cfg, "output");
    (void)dsd_user_config_apply_key(&g_cfg, "output", "backend", "pulse");
    (void)dsd_user_config_apply_key(&g_cfg, "output", "pulse_sink", "elsewhere");
    g_opts->iq_capture_requested = 0;
    g_fail_starts = 1;
    g_output_rc = -1;
    rc |= apply();
    rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
    rc |= expect_str("the status line", g_state->ui_msg,
                     "Config not applied: the Airspy input did not start (see log); autosave off for this session");

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a failed radio after another command's message");
    rc |= airspy_dmr_session();
    g_opts->iq_capture_requested = 0;
    config_own_source(k_airspy);
    config_key("rtl_freq", "852012500");
    rc |= post_i32(DSD_APP_CMD_RTL_SET_PPM, 0);
    rc |= expect_int("an earlier message shows", g_state->ui_msg[0] != '\0', 1);
    g_fail_starts = 1;
    rc |= expect_int("queued", dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &g_cfg, sizeof g_cfg),
                     DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_int("drained", dsd_app_drain_cmds(g_opts, g_state), 1);
    rc |= expect_str("the status line", g_state->ui_msg,
                     "Config not applied: the Airspy input did not start (see log); autosave off for this session");

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a failed output alone");
    rc |= airspy_dmr_session();
    g_opts->audio_out_type = 0;
    config_own_source(k_airspy);
    (void)dsd_user_config_apply_section(&g_cfg, "output");
    (void)dsd_user_config_apply_key(&g_cfg, "output", "backend", "pulse");
    (void)dsd_user_config_apply_key(&g_cfg, "output", "pulse_sink", "elsewhere");
    g_output_rc = -1;
    rc |= apply();
    rc |=
        expect_str("the status line", g_state->ui_msg,
                   "Config applied, audio output unchanged: the Pulse output did not open (see log); autosave off for "
                   "this session");
    return rc;
}

/* An Airspy takes no frequency correction: a config's is neither asked for nor saved, and a switch to one leaves the
   previous receiver's behind. */
static int
test_airspy_takes_no_ppm(void) {
    static const char* const k_devs[] = {k_airspy, k_rtl};
    int rc = 0;
    for (size_t d = 0; d < sizeof k_devs / sizeof k_devs[0]; d++) {
        for (int named = 0; named <= 1; named++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "airspy config over %s, rtl_ppm %s", k_devs[d],
                         named ? "named" : "not named");
            session_on(k_devs[d]);
            g_opts->rtlsdr_ppm_error = d == 1 ? 7 : 0;
            g_state->config_autosave_enabled = 1;
            config_own_source(k_airspy);
            config_key("rtl_freq", "851012500");
            if (named) {
                config_key("rtl_ppm", "5");
            }
            rc |= apply();
            rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
            rc |= expect_int("asked for", rtl_stream_get_requested_ppm(g_opts), 0);
            rc |= expect_int("autosave", g_state->config_autosave_enabled, 1);
            static dsdneoUserConfig saved;
            dsd_snapshot_opts_to_user_config(g_opts, g_state, &saved);
            rc |= expect_int("a save's source", saved.input_source, DSDCFG_INPUT_AIRSPY);
            rc |= expect_int("a save names none", saved.rtl_ppm_is_set, 0);
        }
    }

    /* A failed switch goes back to the receiver's own. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a failed switch to an Airspy");
    session_on(k_rtl);
    g_opts->rtlsdr_ppm_error = 7;
    config_own_source(k_airspy);
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
    rc |= expect_int("the correction that ran", rtl_stream_get_requested_ppm(g_opts), 7);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "the Airspy row");
    session_on(k_rtl);
    g_opts->rtlsdr_ppm_error = 7;
    rc |= post_empty(DSD_APP_CMD_AIRSPY_ENABLE_INPUT);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("asked for", rtl_stream_get_requested_ppm(g_opts), 0);
    return rc;
}

/* A config that names an RTL-SDR without a frequency leaves a running Airspy the input: its correction is not the
   Airspy's, and its gain waits for the next receiver, which a save and Switch source find. */
static int
test_rtl_source_alone_leaves_an_airspy_alone(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "source = rtl with a gain and a correction over an Airspy");
    session_on(k_airspy);
    config_input();
    config_key("source", "rtl");
    config_key("rtl_ppm", "5");
    config_key("rtl_gain", "30");
    int rc = apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_untouched();
    rc |= expect_int("the correction", rtl_stream_get_requested_ppm(g_opts), 0);
    static dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(g_opts, g_state, &saved);
    rc |= expect_int("a save's gain", saved.rtl_gain, 30);
    rc |= post_empty(DSD_APP_CMD_RTL_ENABLE_INPUT);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("the next receiver's gain", g_opens[0].gain, 30);
    return rc;
}

/* A message too long for every note after it drops the capture's whole, and keeps the rest whole. */
static int
test_notes_fit_a_double_failure(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a reopen and a recovery that fail, with a capture and autosave on");
    int rc = airspy_dmr_session();
    config_own_source(k_airspy);
    config_key("airspy_bias_tee", "true");
    g_fail_starts = 2;
    rc |= apply();
    rc |= expect_str("the status line", g_state->ui_msg,
                     "Config not applied; no input running: the Airspy input did not start (see log); autosave off for "
                     "this session");
    return rc;
}

/* The capture's note comes at the drain after the command's, on the end of its message. One too long for both keeps the
   loss of the input, which a message of the capture's own would hide behind "the stream restarted". */
static int
test_capture_note_keeps_the_input_loss(void) {
    static const struct {
        const char* name;
        const char* says;
        const char* then;
    } k_cases[] = {
        {"a loss that leaves room", "Failed: the gain; no radio input is running",
         "Failed: the gain; no radio input is running; I/Q capture stopped"},
        {"a loss that leaves none",
         "Failed: the gain of the target with the long name 123456789012345678901234567890; no radio input is running",
         "Failed: the gain of the target with the long name 123456789012345678901234567890; no radio input is running"},
        {"another message that leaves none",
         "Applied: the gain of the target with the long name 123456789012345678901234567890, and some more of the same",
         "I/Q capture stopped: the stream restarted; what was recorded is kept"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        DSD_SNPRINTF(g_label, sizeof g_label, "%s", k_cases[i].name);
        session_on(k_rtl);
        DSD_SNPRINTF(g_state->ui_msg, sizeof g_state->ui_msg, "%s", k_cases[i].says);
        g_state->ui_msg_expire = dsd_realtime_time() + 5;
        dsd_app_note_capture_stopped_at_restart();
        (void)dsd_app_drain_cmds(g_opts, g_state);
        rc |= expect_str("the status line", g_state->ui_msg, k_cases[i].then);
        rc |= expect_int("the capture is off", g_opts->iq_capture_requested, 0);
    }
    return rc;
}

/* A config that turns auto_ppm on and whose restart fails leaves it off for the input it puts back, before that input
   opens. */
static int
test_failed_restart_leaves_auto_ppm_off(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "failed restart with auto_ppm");
    session_on(k_rtl);
    config_own_source(k_rtl);
    config_key("digital_resample", "off");
    config_key("auto_ppm", "true");
    g_fail_starts = 1;
    int rc = apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("the candidate's auto-PPM", g_opens[0].auto_ppm, 1);
    rc |= expect_int("the auto-PPM put back", g_opens[1].auto_ppm, 0);
    rc |= expect_int("the session's auto-PPM", g_opts->rtl_auto_ppm, 0);

    /* A raw I/Q stream's re-plan puts its settings back itself. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "failed I/Q stream re-plan with auto_ppm");
    session_on("iqtcp:127.0.0.1:1234:240000:cs16");
    g_opts->iq_capture_requested = 0;
    config_input();
    config_key("source", "rtl");
    config_key("rtl_bw_khz", "24");
    config_key("input_warn_db", "-35");
    config_key("auto_ppm", "true");
    g_opts->input_warn_db = -50.5;
    g_opts->staged_file_sample_rate = 96000;
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("the auto-PPM put back", g_opens[1].auto_ppm, 0);
    rc |= expect_int("the session's auto-PPM", g_opts->rtl_auto_ppm, 0);
    rc |= expect_int("the level it warned below", fabs(g_opts->input_warn_db + 50.5) < 1e-9, 1);
    rc |= expect_int("the rate of the file staged for later", g_opts->staged_file_sample_rate, 96000);

    /* One that names the stream's own source stages its volume too. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "failed I/Q stream re-plan with a volume");
    session_on("iqtcp:127.0.0.1:1234:240000:cs16");
    g_opts->iq_capture_requested = 0;
    config_input();
    config_key("source", "iqtcp");
    config_key("iq_host", "127.0.0.1");
    config_key("iq_port", "1234");
    config_key("iq_rate", "240000");
    config_key("iq_format", "cs16");
    config_key("rtl_bw_khz", "24");
    config_key("rtl_volume", "3");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("the candidate's volume", g_opens[0].volume, 3);
    rc |= expect_int("the volume put back", g_opens[1].volume, 2);
    rc |= expect_int("the session's volume", g_opts->rtl_volume_multiplier, 2);

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "failed restart that would switch auto_ppm off");
    session_on(k_rtl);
    g_opts->rtl_auto_ppm = 1;
    config_own_source(k_rtl);
    config_key("digital_resample", "off");
    config_key("auto_ppm", "false");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_int("the candidate's auto-PPM", g_opens[0].auto_ppm, 0);
    rc |= expect_int("the auto-PPM put back", g_opens[1].auto_ppm, 1);
    return rc;
}

/* A stopped Airspy opens for its own [input] at its DSP bandwidth, so an analog width that rate cannot filter refuses
   the config before the device is opened, as it does for a running one that reopens. */
static int
test_stopped_airspy_holds_the_width_it_opens_on(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "stopped airspy, a width its bandwidth cannot filter");
    session_on(k_airspy);
    g_state->rtl_ctx = NULL;
    int rc =
        expect_int("analog session",
                   dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, g_opts, g_state), 0);
    g_opts->analog_nfm_bandwidth_hz = 25000;
    config_own_source(k_airspy);
    config_key("rtl_bw_khz", "24");
    rc |= apply();
    rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
    rc |= expect_says("Config not applied: NFM 25 kHz does not fit the 24 kHz DSP rate");
    rc |= expect_int("opens", g_creates, 0);
    rc |= expect_int("bandwidth kept", g_opts->rtl_dsp_bw_khz, 48);

    /* The bandwidth it is stopped on is no reason to skip the check either. */
    dsd_opts_set_rtl_dsp_bw(g_opts, 24, DSD_RTL_DSP_BW_SOURCE_DEFAULT);
    config_own_source(k_airspy);
    rc |= apply();
    rc |= expect_int("failed at its own bandwidth", dsd_app_command_test_last_failed(), 1);
    rc |= expect_int("opens at its own bandwidth", g_creates, 0);
    return rc;
}

static int
apply_dsp_key(const char* key, const char* value) {
    dsd_user_config_init(&g_cfg);
    (void)dsd_user_config_apply_section(&g_cfg, "dsp");
    if (key) {
        (void)dsd_user_config_apply_key(&g_cfg, "dsp", key, value);
    }
    return apply();
}

static int
apply_auto_ppm(const char* value) {
    config_own_source(k_rtl);
    if (value) {
        config_key("auto_ppm", value);
    }
    return apply();
}

/* What the running stream was asked for, and what a save of the session writes. */
static int
expect_front_end(int auto_ppm, int iq_balance, int iq_dc_block) {
    static dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(g_opts, g_state, &saved);
    int rc = expect_int("the session's auto-PPM", g_opts->rtl_auto_ppm, auto_ppm);
    rc |= expect_int("the stream's auto-PPM", rtl_stream_get_auto_ppm(), auto_ppm);
    rc |= expect_int("the stream's I/Q balance", rtl_stream_get_iq_balance(), iq_balance);
    rc |= expect_int("the stream's DC blocker", rtl_stream_get_iq_dc(NULL), iq_dc_block);
    /* Named whichever they are: a key left out would not switch it off when the file is loaded. */
    rc |= expect_int("a save names all three",
                     saved.rtl_auto_ppm_is_set && saved.iq_balance_is_set && saved.iq_dc_block_is_set, 1);
    rc |= expect_int("a save's auto_ppm", saved.rtl_auto_ppm, auto_ppm);
    rc |= expect_int("a save's iq_balance", saved.iq_balance, iq_balance);
    rc |= expect_int("a save's iq_dc_block", saved.iq_dc_block, iq_dc_block);
    return rc;
}

/* A config reaches the stream that runs, every time one is loaded, and restarts nothing for it. */
static int
test_front_end_keys_reach_the_running_stream(void) {
    int rc = 0;
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "auto_ppm, config after config");
    session_on(k_rtl);
    rc |= apply_auto_ppm("false");
    rc |= expect_front_end(0, 0, 0);
    rc |= apply_auto_ppm("true");
    rc |= expect_front_end(1, 0, 0);
    rc |= apply_auto_ppm("false");
    rc |= expect_front_end(0, 0, 0);
    rc |= expect_untouched();

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "[dsp], config after config");
    session_on(k_rtl);
    rc |= apply_dsp_key("iq_balance", "true");
    rc |= expect_front_end(0, 1, 0);
    rc |= apply_dsp_key("iq_dc_block", "true");
    rc |= expect_front_end(0, 1, 1);
    rc |= apply_dsp_key("iq_balance", "false");
    rc |= expect_front_end(0, 0, 1);
    rc |= apply_dsp_key("iq_dc_block", "false");
    rc |= expect_front_end(0, 0, 0);
    rc |= expect_untouched();
    return rc;
}

/* A key a config does not name keeps what runs. */
static int
test_front_end_keys_not_named_keep_what_runs(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "keys not named");
    session_on(k_rtl);
    int rc = apply_auto_ppm("true");
    rc |= apply_dsp_key("iq_balance", "true");
    rc |= apply_dsp_key("iq_dc_block", "true");
    rc |= apply_auto_ppm(NULL);
    rc |= expect_front_end(1, 1, 1);
    rc |= apply_dsp_key(NULL, NULL);
    rc |= expect_front_end(1, 1, 1);
    config_input();
    config_key("auto_ppm", "false"); /* read under an RTL-SDR or rtl_tcp source only */
    rc |= apply();
    rc |= expect_front_end(1, 1, 1);
    return rc;
}

static int
menu_dsp_op(int op, int a) {
    const dsd_app_dsp_payload p = {.op = op, .a = a};
    int rc =
        expect_int("queued", dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &p, sizeof p), DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_int("drained", dsd_app_drain_cmds(g_opts, g_state), 1);
    return rc;
}

static int
menu_auto_ppm(int32_t on) {
    int rc = expect_int("queued", dsd_app_command_submit(DSD_APP_CMD_RTL_SET_AUTO_PPM, &on, sizeof on),
                        DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_int("drained", dsd_app_drain_cmds(g_opts, g_state), 1);
    return rc;
}

/* While the program runs, the last thing done wins: a menu choice over a config, and a config over a menu choice. */
static int
test_the_last_front_end_choice_wins(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "menu and config in turn");
    session_on(k_rtl);
    int rc = menu_auto_ppm(1);
    rc |= menu_dsp_op(DSD_APP_DSP_OP_TOGGLE_IQBAL, 0);
    rc |= menu_dsp_op(DSD_APP_DSP_OP_IQ_DC_TOGGLE, 0);
    rc |= expect_front_end(1, 1, 1);
    rc |= apply_auto_ppm("false");
    rc |= apply_dsp_key("iq_balance", "false");
    rc |= apply_dsp_key("iq_dc_block", "false");
    rc |= expect_front_end(0, 0, 0);
    rc |= menu_auto_ppm(1);
    rc |= menu_dsp_op(DSD_APP_DSP_OP_TOGGLE_IQBAL, 0);
    rc |= expect_front_end(1, 1, 0);
    return rc;
}

/* With no stream there is nobody to ask: the options take the choice, whatever the last stream left published, and the
   next open starts on it. */
static int
test_front_end_choices_without_a_stream(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "choices with no stream");
    session_on(k_rtl);
    rtl_stream_toggle_iq_balance(1); /* the stream that stopped ran it, by an earlier session's choice */
    g_state->rtl_ctx = NULL;
    int rc = menu_dsp_op(DSD_APP_DSP_OP_TOGGLE_IQBAL, 0);
    rc |= expect_int("the session's I/Q balance", g_opts->rtl_iq_balance, 1);
    rc |= menu_dsp_op(DSD_APP_DSP_OP_TOGGLE_IQBAL, 0);
    rc |= expect_int("the session's I/Q balance, off again", g_opts->rtl_iq_balance, 0);
    rc |= expect_int("nobody asked", rtl_stream_get_iq_balance(), 1);
    rc |= menu_dsp_op(DSD_APP_DSP_OP_IQ_DC_K_SET, 13);
    rc |= menu_dsp_op(DSD_APP_DSP_OP_TED_GAIN_SET, 40);
    rc |= expect_int("the session's shift", g_opts->rtl_iq_dc_shift, 13);
    rc |= expect_int("the session's timing gain", (long)lroundf(g_opts->rtl_ted_gain * 1000.0f), 40);
    /* What a frontend shows is the settings, not what the stopped stream left. */
    dsd_frontend_metrics shown;
    DSD_MEMSET(&shown, 0, sizeof shown);
    rc |= expect_int("the metrics", dsd_app_frontend_get_metrics_for_snapshot(g_opts, g_state, &shown, 0U), 0);
    rc |= expect_int("the I/Q balance shown", shown.iq_balance, 0);
    rc |= expect_int("the DC blocker shown", shown.iq_dc_enabled, 0);
    rc |= expect_int("the shift shown", shown.iq_dc_shift_k, 13);
    rc |= expect_int("the timing gain shown", (long)lroundf(shown.ted_gain * 1000.0f), 40);
    return rc;
}

/* The shift and the timing gain chosen from the menu survive a restart: the stream opens on them. */
static int
test_menu_shift_and_gain_survive_a_restart(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "shift and gain over a restart");
    session_on(k_rtl);
    int rc = menu_dsp_op(DSD_APP_DSP_OP_IQ_DC_K_DELTA, 2);
    rc |= menu_dsp_op(DSD_APP_DSP_OP_TED_GAIN_SET, 40);
    int shift = 0;
    (void)rtl_stream_get_iq_dc(&shift);
    rc |= expect_int("the running stream's shift", shift, 13);
    rc |= expect_int("the running stream's timing gain", (long)lroundf(rtl_stream_get_ted_gain() * 1000.0f), 40);
    config_own_source(k_rtl);
    config_key("digital_resample", "off");
    rc |= apply();
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("the shift it opens on", g_opens[0].iq_dc_shift, 13);
    rc |= expect_int("the timing gain it opens on", g_opens[0].ted_gain_milli, 40);
    return rc;
}

/* [dsp] stays applied when the input a config names does not start, and reaches the stream that came back. */
static int
test_dsp_keys_survive_a_failed_restart(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "[dsp] beside a failed restart");
    session_on(k_rtl);
    config_own_source(k_rtl);
    config_key("digital_resample", "off");
    config_key("auto_ppm", "true");
    (void)dsd_user_config_apply_section(&g_cfg, "dsp");
    (void)dsd_user_config_apply_key(&g_cfg, "dsp", "iq_balance", "true");
    g_fail_starts = 1;
    int rc = apply();
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_front_end(0, 1, 0);
    return rc;
}

int
main(void) {
    static int (*const k_cases[])(void) = {
        test_new_policy_restarts_the_running_radio,
        test_same_policy_restarts_nothing,
        test_each_policy_restarts_a_receiver_on_another,
        test_new_policy_starts_no_stopped_radio,
        test_soapy_settings_restart_the_device,
        test_airspy_volume_restarts_nothing,
        test_airspy_frequency_or_control_reopens,
        test_airspy_squelch_and_volume_stay_live,
        test_airspy_gain_not_in_use_reopens_nothing,
        test_airspy_config_during_an_unanswered_tune,
        test_airspy_config_after_a_udp_tune,
        test_airspy_config_with_an_unreadable_frequency,
        test_airspy_config_under_a_scan,
        test_rtl_config_under_a_scan,
        test_other_receivers_open_on_the_scans_row,
        test_rtl_config_reloaded_stays_on_the_channel,
        test_rtltcp_config_keeps_the_squelch_it_omits,
        test_rtl_config_repeated_undoes_no_live_edit,
        test_rtl_config_over_a_stopped_receiver,
        test_commands_say_that_no_input_runs,
        test_airspy_config_beside_rigctl,
        test_rigctl_peer_goes_back_where_it_was,
        test_rigctl_peer_goes_first_whatever_radio_ran,
        test_incomplete_input_asks_for_no_frequency,
        test_rigctl_peer_moved_leaves_the_carrier,
        test_rigctl_peer_goes_first_over_a_fixed_input,
        test_airspy_unconfirmed_controls_reopen,
        test_unconfirmed_controls_reopen_for_any_config,
        test_failed_config_says_its_own_reason,
        test_airspy_takes_no_ppm,
        test_rtl_source_alone_leaves_an_airspy_alone,
        test_notes_fit_a_double_failure,
        test_capture_note_keeps_the_input_loss,
        test_failed_restart_puts_the_input_back,
        test_tune_in_progress_refuses_the_restart,
        test_tune_in_progress_refuses_every_reopen,
        test_tune_states_that_refuse_a_restart,
        test_stopped_airspy_holds_the_width_it_opens_on,
        test_failed_restart_leaves_auto_ppm_off,
        test_scan_row_restart_leaves_the_row_on_air,
        test_restart_leaves_a_paused_scan_paused,
        test_policy_and_mode_restart_together,
        test_restart_keeps_a_phase2_call,
        test_restart_keeps_the_applied_frequency,
        test_restart_times_a_phase2_call_for_the_new_rate,
        test_phase2_call_stays_where_it_ran,
        test_phase2_call_stays_where_it_ran_on_other_inputs,
        test_restart_keeps_nothing_else,
        test_refused_airspy_setting_moves_no_frequency,
        test_restart_and_recovery_both_fail,
        test_front_end_keys_reach_the_running_stream,
        test_front_end_keys_not_named_keep_what_runs,
        test_the_last_front_end_choice_wins,
        test_front_end_choices_without_a_stream,
        test_menu_shift_and_gain_survive_a_restart,
        test_dsp_keys_survive_a_failed_restart,
    };
    g_opts = (dsd_opts*)calloc(1, sizeof *g_opts);
    g_state = (dsd_state*)calloc(1, sizeof *g_state);
    if (!g_opts || !g_state) {
        DSD_FPRINTF(stderr, "UI_CONFIG_LIVE_RADIO: out of memory\n");
        free(g_state);
        free(g_opts);
        return 1;
    }
    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        rc |= k_cases[i]();
    }
    freeState(g_state);
    free(g_state);
    free(g_opts);
    if (rc == 0) {
        DSD_FPRINTF(stderr, "UI_CONFIG_LIVE_RADIO: OK\n");
    }
    return rc;
}
