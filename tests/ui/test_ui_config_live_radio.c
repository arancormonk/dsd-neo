// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Issue #1072: what a config applied over a running live radio does to its stream. The stream is a fake that records
 * the settings each open was handed, so a case sees whether the receiver restarted, once, on what the config asks for,
 * and what it runs again after a start that fails.
 */
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/io/rtl_stream_fwd.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "commands_internal.h"
#include "dsd-neo/app_control/commands.h"
#include "dsd-neo/app_control/frontend_runtime.h"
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
    int capture;
    char auto_ppm_env[8];
    int frame_dmr;
    int frame_nxdn48;
} open_record;

static open_record g_opens[MAX_OPENS];
static int g_creates;
static int g_fail_starts;
/* The receiver has a tune it has not answered. */
static int g_tune_outstanding;
static int g_stream_token[2];
/* The rate the receiver delivers. */
static const unsigned int k_output_rate_hz = 48000U;

// GNU ld --wrap entry points must keep the reserved __wrap_* symbol name.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
int __wrap_rtl_stream_create(dsd_opts* opts, RtlSdrContext** out_ctx);
int __wrap_rtl_stream_start_gated(RtlSdrContext* ctx, const rtl_stream_start_gate* start_gate);
int __wrap_rtl_stream_stop(RtlSdrContext* ctx);
int __wrap_rtl_stream_destroy(RtlSdrContext* ctx);
int __wrap_rtl_stream_airspy_controls(const dsd_airspy_config* config);
int __wrap_rtl_stream_airspy_info(dsd_airspy_info* info);
uint32_t __wrap_rtl_stream_output_rate(const RtlSdrContext* ctx);
int __wrap_rtl_stream_get_request_rate_hz(void);
int __wrap_rtl_stream_tune_outstanding(void);

int
__wrap_rtl_stream_tune_outstanding(void) {
    return g_tune_outstanding;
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
        made->capture = opts->iq_capture_requested;
        made->frame_dmr = opts->frame_dmr;
        made->frame_nxdn48 = opts->frame_nxdn48;
        (void)dsd_env_copy("DSD_NEO_AUTO_PPM", made->auto_ppm_env, sizeof made->auto_ppm_env);
    }
    ++g_creates;
    *out_ctx = (RtlSdrContext*)(void*)g_stream_token;
    return 0;
}

int
__wrap_rtl_stream_start_gated(RtlSdrContext* ctx, const rtl_stream_start_gate* start_gate) {
    (void)ctx;
    (void)start_gate;
    if (g_fail_starts > 0) {
        --g_fail_starts;
        return -1;
    }
    return 0;
}

int
__wrap_rtl_stream_get_request_rate_hz(void) {
    return (int)k_output_rate_hz;
}

uint32_t
__wrap_rtl_stream_output_rate(const RtlSdrContext* ctx) {
    return ctx ? k_output_rate_hz : 0U;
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
    return 0;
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
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    /* Hidden: a variable the caller of the test exported is not part of a case. */
    (void)dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM", NULL);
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

static int
expect_untouched(void) {
    int rc = expect_int("opens", g_creates, 0);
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

/* D4: the monitor volume is read as each block plays, so an Airspy runs on under a new one. */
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

/* A new volume beside a frequency or a native control reopens the Airspy, where a start that fails puts everything the
   config's [input] set back: the live path would leave some of it when the Airspy refuses the change. */
static int
test_airspy_volume_beside_what_it_can_refuse_reopens(void) {
    static const struct {
        const char* key;
        const char* value;
        uint32_t hz;
        int tee;
    } k_cases[] = {{"rtl_freq", "852012500", 852012500U, 0}, {"airspy_bias_tee", "true", 851012500U, 1}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        for (int fails = 0; fails < 2; fails++) {
            DSD_SNPRINTF(g_label, sizeof g_label, "airspy volume and %s%s", k_cases[i].key, fails ? ", failed" : "");
            session_on(k_airspy);
            config_own_source(k_airspy);
            config_key("rtl_volume", "3");
            config_key(k_cases[i].key, k_cases[i].value);
            g_fail_starts = fails;
            rc |= apply();
            rc |= expect_int("failed", dsd_app_command_test_last_failed(), fails);
            rc |= expect_int("opens", g_creates, 1 + fails);
            rc |= expect_int("opens on the volume", g_opens[0].volume, 3);
            rc |= expect_int("opens on the frequency", (long)g_opens[0].freq_hz, (long)k_cases[i].hz);
            rc |= expect_int("opens on the bias tee", g_opens[0].bias_tee, k_cases[i].tee);
            rc |= expect_int("volume", g_opts->rtl_volume_multiplier, fails ? 2 : 3);
            rc |= expect_int("frequency", (long)g_opts->rtlsdr_center_freq, fails ? 851012500L : (long)k_cases[i].hz);
            rc |= expect_int("bias tee", g_opts->airspy.bias_tee, fails ? 0 : k_cases[i].tee);
        }
    }
    /* A frequency it runs already is no change. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "airspy volume beside its own frequency");
    session_on(k_airspy);
    config_own_source(k_airspy);
    config_key("rtl_volume", "3");
    config_key("rtl_freq", "851.0125M");
    rc |= apply();
    rc |= expect_untouched();
    rc |= expect_int("volume", g_opts->rtl_volume_multiplier, 3);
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

    /* A manual tune that timed out leaves its target in the options, with the receiver still on the channel before. */
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "the applied channel during a manual tune");
    session_on(k_rtl);
    g_opts->rtlsdr_center_freq = 852000000U;
    dsd_engine_manual_tune_note_pending(g_state, DSD_MANUAL_TUNE_ENTRY, 79U, 852000000U, 850100000U, -1, 0U, 0U);
    config_own_source(k_rtl);
    config_key("rtl_freq", "850100000");
    rc |= apply();
    rc |= refused_for_the_tune();
    dsd_engine_manual_tune_supersede(g_state);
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

/* Neither the restart nor the start that would put the input back works: the session keeps its settings with no stream,
   and the command says so. */
static int
test_restart_and_recovery_both_fail(void) {
    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "a restart and a recovery that both fail");
    session_on(k_soapy);
    DSD_SNPRINTF(g_opts->soapy_antenna, sizeof g_opts->soapy_antenna, "%s", "LNAL");
    config_own_source(k_soapy);
    config_key("digital_resample", "off");
    config_key("soapy_antenna", "LNAW");
    g_fail_starts = 2;
    int rc = apply();
    rc |= expect_int("failed", dsd_app_command_test_last_failed(), 1);
    rc |= expect_says("Config not applied: ");
    rc |= expect_int("opens", g_creates, 2);
    rc |= expect_int("no stream", g_state->rtl_ctx == NULL, 1);
    rc |= expect_int("no capture", g_opts->iq_capture_requested, 0);
    rc |= expect_int("the session's policy", g_opts->digital_resample_mode, POLICY_AUTO);
    rc |= expect_str("the session's antenna", g_opts->soapy_antenna, "LNAL");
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

/* A typed row on air: the restart is made once and the row comes back, or the config is refused with the row untouched
   while a tune is unanswered. */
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

    rc |= apply();
    rc |= expect_int("applied", dsd_app_command_test_last_failed(), 0);
    rc |= expect_int("opens", g_creates, 1);
    rc |= expect_int("policy", g_opens[0].policy, POLICY_OFF);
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

/* A config that turns auto_ppm on and whose restart fails leaves it off for the input it puts back: the session variable
   the staging set goes with it, before that input opens. */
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
    rc |= expect_str("the candidate's auto-PPM", g_opens[0].auto_ppm_env, "1");
    rc |= expect_str("the auto-PPM put back", g_opens[1].auto_ppm_env, "");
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
    rc |= expect_str("the auto-PPM put back", g_opens[1].auto_ppm_env, "");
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

    DSD_SNPRINTF(g_label, sizeof g_label, "%s", "failed restart over a session variable");
    session_on(k_rtl);
    (void)dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM", "0");
    config_own_source(k_rtl);
    config_key("digital_resample", "off");
    config_key("auto_ppm", "true");
    g_fail_starts = 1;
    rc |= apply();
    rc |= expect_str("the variable that stood", g_opens[1].auto_ppm_env, "0");
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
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

int
main(void) {
    static int (*const k_cases[])(void) = {
        test_new_policy_restarts_the_running_radio,
        test_same_policy_restarts_nothing,
        test_each_policy_restarts_a_receiver_on_another,
        test_new_policy_starts_no_stopped_radio,
        test_soapy_settings_restart_the_device,
        test_airspy_volume_restarts_nothing,
        test_airspy_volume_beside_what_it_can_refuse_reopens,
        test_failed_restart_puts_the_input_back,
        test_tune_in_progress_refuses_the_restart,
        test_tune_in_progress_refuses_every_reopen,
        test_tune_states_that_refuse_a_restart,
        test_stopped_airspy_holds_the_width_it_opens_on,
        test_failed_restart_leaves_auto_ppm_off,
        test_scan_row_restart_leaves_the_row_on_air,
        test_restart_leaves_a_paused_scan_paused,
        test_policy_and_mode_restart_together,
        test_restart_and_recovery_both_fail,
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
