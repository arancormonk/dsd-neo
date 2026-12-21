// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(performance-type-promotion-in-math-fn)
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Minimal smoke test for DSD_APP_CMD_CONFIG_APPLY runtime behavior.
 *
 * This does not spawn the full ncurses UI; it exercises the config apply
 * command handler with a fake dsd_opts/dsd_state to ensure that applying a
 * config that changes basic fields does not crash and updates core fields as
 * expected. Most backend-specific restarts remain covered indirectly by other
 * integration paths; TCP reconnect is stubbed here because config-apply
 * rollback semantics depend on the helper's success/failure result.
 */

#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_input_switch.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/frontend_types.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include "command_dispatch.h"
#ifdef USE_RADIO
#include <dsd-neo/core/power.h>
#endif
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/frame_processing.h>
#ifdef USE_RADIO
#include <dsd-neo/io/rtl_stream_c.h>
#endif
#include <dsd-neo/io/udp_input.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <errno.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif
#include <dsd-neo/platform/sockets.h>
#include "../../src/app_control/commands_internal.h"

#include "channel_gate_fake.h"
#include "dsd-neo/core/dibit.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/posix_compat.h"
#include "dsd-neo/runtime/call_alert.h"
#include "test_env.h"
#include "test_support.h"
#include "ui_key_status.h"

typedef struct UiCtx {
    dsd_opts* opts;
    dsd_state* state;
} UiCtx;

typedef struct ProfileSelCtx {
    dsd_state* state;
    char path[1024];
    const char** labels;
    const char** names;
    int n;
} ProfileSelCtx;

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static int
expect_true(const char* label, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        return 1;
    }
    return 0;
}

static int
expect_int_eq(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %d want %d)\n", label, got, want);
        return 1;
    }
    return 0;
}

static dsd_trunk_tune_result
accept_test_cc_tune(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)state;
    (void)freq;
    (void)ted_sps;
    (void)request_id;
    return DSD_TRUNK_TUNE_RESULT_OK;
}

#if !DSD_PLATFORM_WIN_NATIVE
static int
count_directory_entries(const char* path) {
    DIR* dir = opendir(path);
    if (!dir) {
        return -1;
    }

    int count = 0;
    errno = 0;
    const struct dirent* ent = NULL;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        count++;
    }
    int saved_errno = errno;
    if (closedir(dir) != 0 || saved_errno != 0) {
        return -1;
    }
    return count;
}
#endif

static int
expect_u64_eq(const char* label, uint64_t got, uint64_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %016llX want %016llX)\n", label, (unsigned long long)got,
                    (unsigned long long)want);
        return 1;
    }
    return 0;
}

static int
expect_float_ne(const char* label, float lhs, float rhs) {
    if (fabsf(lhs - rhs) <= 1e-6f) {
        DSD_FPRINTF(stderr, "FAIL: %s (both %.6f)\n", label, lhs);
        return 1;
    }
    return 0;
}

#ifdef USE_RADIO
static int
expect_float_near(const char* label, float got, float want, float tolerance) {
    if (fabsf(got - want) > tolerance) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %.6f want %.6f)\n", label, got, want);
        return 1;
    }
    return 0;
}
#endif

static uint16_t
static_bits_to_u16(const uint8_t bits[882]) {
    uint16_t value = 0U;
    for (int i = 0; i < 16; ++i) {
        value = (uint16_t)((value << 1U) | (uint16_t)(bits[i] & 1U));
    }
    return value;
}

static int g_tcp_connect_audio_calls = 0;
static int g_tcp_connect_audio_result = 0;
static char g_last_tcp_connect_audio_host[256];
static int g_last_tcp_connect_audio_port = 0;

static void
reset_tcp_connect_audio_fake(void) {
    g_tcp_connect_audio_calls = 0;
    g_tcp_connect_audio_result = 0;
    g_last_tcp_connect_audio_host[0] = '\0';
    g_last_tcp_connect_audio_port = 0;
}

/* The TCP connect service, faked: a success leaves the options as its input switch does (issue #634), TCP input on
   the endpoint, named for it; a failure (DSD_AUDIO_INPUT_KEPT) changes nothing. */
int
// NOLINTNEXTLINE(misc-use-internal-linkage)
svc_tcp_connect_audio(dsd_opts* opts, dsd_state* state, const char* host, int port) {
    (void)state;
    g_tcp_connect_audio_calls++;
    DSD_SNPRINTF(g_last_tcp_connect_audio_host, sizeof g_last_tcp_connect_audio_host, "%s", host ? host : "");
    g_last_tcp_connect_audio_port = port;

    if (g_tcp_connect_audio_result == DSD_AUDIO_INPUT_SWITCHED && opts && host && port > 0) {
        char next_host[sizeof opts->tcp_hostname];
        DSD_SNPRINTF(next_host, sizeof next_host, "%s", host);
        DSD_SNPRINTF(opts->tcp_hostname, sizeof opts->tcp_hostname, "%s", next_host);
        opts->tcp_portno = port;
        opts->audio_in_type = AUDIO_IN_TCP;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "tcp:%s:%d", next_host, port);
    }
    return g_tcp_connect_audio_result;
}

static int
write_test_file(const char* path, const void* data, size_t n) {
    FILE* f = dsd_fopen_private(path, "wb");
    if (!f) {
        DSD_FPRINTF(stderr, "FAIL: create %s\n", path);
        return 1;
    }
    const int ok = fwrite(data, 1U, n, f) == n;
    return (fclose(f) == 0 && ok) ? 0 : 1;
}

/* A loopback UDP port nothing holds: bound by the system and let go again (issue #634). */
static int
free_loopback_udp_port(void) {
    dsd_socket_t sock = dsd_socket_create(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == DSD_INVALID_SOCKET) {
        return -1;
    }
    struct sockaddr_in addr;
    DSD_MEMSET(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct sockaddr_in bound;
    DSD_MEMSET(&bound, 0, sizeof bound);
#if DSD_PLATFORM_WIN_NATIVE
    int bound_len = (int)sizeof bound;
#else
    socklen_t bound_len = (socklen_t)sizeof bound;
#endif
    int port = -1;
    if (dsd_socket_bind(sock, (struct sockaddr*)&addr, sizeof addr) == 0
        && getsockname(sock, (struct sockaddr*)&bound, &bound_len) == 0) {
        port = (int)ntohs(bound.sin_port);
    }
    dsd_socket_close(sock);
    return port;
}

static void
init_test_runtime(dsd_opts* opts, dsd_state* state) {
    initOpts(opts);
    initState(state);
    dsd_app_frontend_runtime_start(opts, state);
}

typedef struct test_runtime {
    dsd_opts* opts;
    dsd_state* state;
} test_runtime;

static int
alloc_test_runtime(test_runtime* runtime) {
    DSD_MEMSET(runtime, 0, sizeof(*runtime));

    // dsd_state is multi-megabyte; keep it off the function stack.
    runtime->opts = (dsd_opts*)calloc(1, sizeof(*runtime->opts));
    runtime->state = (dsd_state*)calloc(1, sizeof(*runtime->state));
    if (runtime->opts == NULL || runtime->state == NULL) {
        DSD_FPRINTF(stderr, "FAIL: alloc test runtime\n");
        free(runtime->opts);
        free(runtime->state);
        runtime->opts = NULL;
        runtime->state = NULL;
        return 1;
    }

    init_test_runtime(runtime->opts, runtime->state);
    return 0;
}

static void
free_test_runtime(test_runtime* runtime) {
    if (runtime->opts != NULL) {
        closeAudioInput(runtime->opts);
        closeAudioOutput(runtime->opts);
        if (runtime->opts->audio_in_file != NULL) {
            sf_close(runtime->opts->audio_in_file);
            runtime->opts->audio_in_file = NULL;
        }
        free(runtime->opts->audio_in_file_info);
        runtime->opts->audio_in_file_info = NULL;
    }
    if (runtime->state != NULL) {
        freeState(runtime->state);
    }
    free(runtime->state);
    free(runtime->opts);
    runtime->state = NULL;
    runtime->opts = NULL;
}

static int
create_temp_config_file(const char* contents, char* out_path, size_t out_path_sz) {
    if (!contents || !out_path || out_path_sz == 0) {
        DSD_FPRINTF(stderr, "FAIL: invalid temp config request\n");
        return 1;
    }

    char path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_ui_profile_config");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for temp config\n");
        return 1;
    }
    (void)dsd_close(fd);

    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        DSD_FPRINTF(stderr, "FAIL: fopen write failed for %s\n", path);
        (void)remove(path);
        return 1;
    }
    int write_failed = fputs(contents, fp) < 0;
    int close_failed = fclose(fp) != 0;
    if (write_failed || close_failed) {
        DSD_FPRINTF(stderr, "FAIL: write failed for %s\n", path);
        (void)remove(path);
        return 1;
    }

    int n = DSD_SNPRINTF(out_path, out_path_sz, "%s", path);
    if (n < 0 || n >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: temp config path too long\n");
        (void)remove(path);
        return 1;
    }
    return 0;
}

static int
create_temp_wav_file(const char* prefix, int sample_rate, int channels, char* out_path, size_t out_path_sz) {
    if (!prefix || !out_path || out_path_sz == 0 || sample_rate <= 0 || channels <= 0 || channels > 2) {
        DSD_FPRINTF(stderr, "FAIL: invalid temp wav request\n");
        return 1;
    }

    char base_path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(base_path, sizeof base_path, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for %s\n", prefix);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(base_path);

    if (DSD_SNPRINTF(out_path, out_path_sz, "%s.wav", base_path) >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: temp wav path too long for %s\n", prefix);
        return 1;
    }
    (void)remove(out_path);

    SF_INFO info = {0};
    info.samplerate = sample_rate;
    info.channels = channels;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;

    SNDFILE* sf = sf_open(out_path, SFM_WRITE, &info);
    if (sf == NULL) {
        DSD_FPRINTF(stderr, "FAIL: sf_open write failed for %s: %s\n", out_path, sf_strerror(NULL));
        (void)remove(out_path);
        return 1;
    }

    short samples[16] = {0};
    sf_count_t sample_count = ((sf_count_t)channels) * 8;
    if (sf_write_short(sf, samples, sample_count) != sample_count) {
        DSD_FPRINTF(stderr, "FAIL: sf_write_short failed for %s\n", out_path);
        sf_close(sf);
        (void)remove(out_path);
        return 1;
    }
    if (sf_close(sf) != 0) {
        DSD_FPRINTF(stderr, "FAIL: sf_close failed for %s\n", out_path);
        (void)remove(out_path);
        return 1;
    }
    return 0;
}

static int
create_removed_temp_path(const char* prefix, char* out_path, size_t out_path_sz) {
    if (!prefix || !out_path || out_path_sz == 0) {
        DSD_FPRINTF(stderr, "FAIL: invalid temp path request\n");
        return 1;
    }

    char path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(path, sizeof path, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for %s\n", prefix);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(path);

    if (DSD_SNPRINTF(out_path, out_path_sz, "%s", path) >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: temp path too long for %s\n", prefix);
        return 1;
    }
    return 0;
}

static int
create_temp_raw_pcm_wav_suffix(const char* prefix, const short* samples, size_t sample_count, char* out_path,
                               size_t out_path_sz) {
    if (!prefix || !samples || sample_count == 0 || !out_path || out_path_sz == 0) {
        DSD_FPRINTF(stderr, "FAIL: invalid raw temp file request\n");
        return 1;
    }

    char base_path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(base_path, sizeof base_path, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for %s\n", prefix);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(base_path);

    if (DSD_SNPRINTF(out_path, out_path_sz, "%s.wav", base_path) >= (int)out_path_sz) {
        DSD_FPRINTF(stderr, "FAIL: temp raw wav path too long for %s\n", prefix);
        return 1;
    }

    FILE* fp = dsd_fopen_private(out_path, "wb");
    if (!fp) {
        DSD_FPRINTF(stderr, "FAIL: fopen write failed for %s\n", out_path);
        /* The open can fail after creating the file (dsd_fopen_private() closes the descriptor when fdopen() fails). */
        (void)remove(out_path);
        return 1;
    }

    size_t nwritten = fwrite(samples, sizeof(samples[0]), sample_count, fp);
    fclose(fp);
    if (nwritten != sample_count) {
        DSD_FPRINTF(stderr, "FAIL: fwrite failed for %s\n", out_path);
        (void)remove(out_path);
        return 1;
    }

    return 0;
}

static int
test_basic_pulse_config_apply(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    // Start from a known input/output so that config apply has something to
    // mutate. Use Pulse I/O to avoid depending on RTL or network resources.
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse");
    opts->audio_out_type = 0;
    opts->frontend_kind = DSD_FRONTEND_NONE;
    /* The config's sink is opened (issue #1020): a layout with no channels, which every backend refuses, keeps the
       test off the host's sound devices. */
    opts->pulse_raw_out_channels = 0;
    opts->pulse_digi_out_channels = 0;

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_PULSE;
    DSD_SNPRINTF(cfg.pulse_input, sizeof cfg.pulse_input, "%s", "test-source");
    cfg.has_output = 1;
    cfg.output_backend = DSDCFG_OUTPUT_PULSE;
    DSD_SNPRINTF(cfg.pulse_output, sizeof cfg.pulse_output, "%s", "test-sink");
    cfg.frontend_kind = DSD_FRONTEND_TERMINAL;
    cfg.frontend_kind_is_set = 1;

    // The command API enqueues; dsd_app_drain_cmds() is called from the demod loop to apply pending commands.
    // For the purposes of this test we call both directly.
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("runtime config apply preserves disabled frontend", opts->frontend_kind, DSD_FRONTEND_NONE);
    rc |= expect_true("pulse input preserved", strncmp(opts->audio_in_dev, "pulse", 5) == 0);
    rc |= expect_true("pulse output preserved", strncmp(opts->audio_out_dev, "pulse", 5) == 0);
    free_test_runtime(&runtime);
    return rc;
}

/*
 * Issue #701: a startup config's RTL-SDR or rtl_tcp rtl_bw_khz is an explicit DSP bandwidth request of its own, so it
 * outlives the spec it builds: --iq-replay puts the replay in place of that input, and the replay's rate plan follows
 * the request rather than the bandwidth its sidecar recorded. A config that names no bandwidth requests none.
 */
static int
test_startup_rtl_bandwidth_is_an_explicit_request(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = 0;
    static const dsdneoUserInputSource kSources[] = {DSDCFG_INPUT_RTL, DSDCFG_INPUT_RTLTCP};
    for (size_t i = 0; i < sizeof kSources / sizeof kSources[0]; i++) {
        dsd_opts_set_rtl_dsp_bw(opts, DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ, DSD_RTL_DSP_BW_SOURCE_DEFAULT);
        dsdneoUserConfig cfg;
        DSD_MEMSET(&cfg, 0, sizeof cfg);
        cfg.has_input = 1;
        cfg.input_source = kSources[i];
        DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851.375M");
        DSD_SNPRINTF(cfg.rtltcp_host, sizeof cfg.rtltcp_host, "%s", "127.0.0.1");
        dsd_apply_user_config_to_opts_pre_cli(&cfg, opts, state);
        rc |= expect_int_eq("startup config without a bandwidth requests none", opts->rtl_dsp_bw_source,
                            DSD_RTL_DSP_BW_SOURCE_DEFAULT);
        cfg.rtl_bw_khz = 24;
        dsd_apply_user_config_to_opts_pre_cli(&cfg, opts, state);
        /* --iq-replay replaces the input the config built (cli_set_iqreplay_audio_dev()). */
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:capture.iq.json");
        rc |= expect_int_eq("startup config bandwidth reaches the replay", opts->rtl_dsp_bw_khz, 24);
        rc |= expect_int_eq("startup config bandwidth is an explicit request", opts->rtl_dsp_bw_source,
                            DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    }
    free_test_runtime(&runtime);
    return rc;
}

static int
test_input_warn_db_apply_clamps_to_window(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    int rc = 0;

    /* Omitted key: opts keeps the initOpts default. */
    dsdneoUserConfig unset_cfg = {0};
    unset_cfg.has_input = 1;
    unset_cfg.input_source = DSDCFG_INPUT_PULSE;
    dsd_apply_user_config_to_opts(&unset_cfg, opts, state);
    if (opts->input_warn_db != -40.0) {
        DSD_FPRINTF(stderr, "FAIL: unset input_warn_db should keep the -40.0 default (got %f)\n", opts->input_warn_db);
        rc |= 1;
    }

    /* In-range value applies verbatim. */
    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_PULSE;
    cfg.input_warn_db_is_set = 1;
    cfg.input_warn_db = -60.0;
    dsd_apply_user_config_to_opts(&cfg, opts, state);
    if (opts->input_warn_db != -60.0) {
        DSD_FPRINTF(stderr, "FAIL: input_warn_db not applied (got %f)\n", opts->input_warn_db);
        rc |= 1;
    }

    /* Out-of-range values clamp to the universal [-200, 0] window. */
    cfg.input_warn_db = -250.0;
    dsd_apply_user_config_to_opts(&cfg, opts, state);
    if (opts->input_warn_db != -200.0) {
        DSD_FPRINTF(stderr, "FAIL: input_warn_db below the window not clamped to -200.0 (got %f)\n",
                    opts->input_warn_db);
        rc |= 1;
    }
    cfg.input_warn_db = 5.0;
    dsd_apply_user_config_to_opts(&cfg, opts, state);
    if (opts->input_warn_db != 0.0) {
        DSD_FPRINTF(stderr, "FAIL: input_warn_db above the window not clamped to 0.0 (got %f)\n", opts->input_warn_db);
        rc |= 1;
    }

    free_test_runtime(&runtime);
    return rc;
}

/* Auto is the default: a startup config whose [mode] names no decode keeps the initOpts() set, which is Auto, and a
   session that never named a mode autosaves as decode = "auto". */
static int
test_config_without_decode_key_runs_auto(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = 0;

    dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(opts, state, &saved);
    rc |= expect_int_eq("default session autosaves decode = auto", saved.decode_mode, DSDCFG_MODE_AUTO);

    static const char* ini = "[mode]\n"
                             "dmr_mono = false\n";
    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_config_file(ini, path, sizeof path) != 0) {
        free_test_runtime(&runtime);
        return 1;
    }
    dsdneoUserConfig cfg = {0};
    const int load_rc = dsd_user_config_load(path, &cfg);
    (void)remove(path);
    if (load_rc != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not load a [mode] config without decode\n");
        free_test_runtime(&runtime);
        return 1;
    }
    rc |= expect_int_eq("config without decode key loads no preset", cfg.decode_mode, DSDCFG_MODE_UNSET);
    dsd_apply_user_config_to_opts(&cfg, opts, state);
    rc |= expect_int_eq("config without decode key runs Auto", dsd_infer_decode_mode_preset_exact(opts),
                        DSDCFG_MODE_AUTO);
    rc |= expect_true("config without decode key decodes NXDN", opts->frame_nxdn48 == 1 && opts->frame_nxdn96 == 1);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_output_config_without_frontend_preserves_active_frontend(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->frontend_kind = DSD_FRONTEND_TERMINAL;
    DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse");
    opts->audio_out_type = 0;

    static const char* ini = "[output]\n"
                             "backend = \"null\"\n";

    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_config_file(ini, path, sizeof path) != 0) {
        free_test_runtime(&runtime);
        return 1;
    }

    dsdneoUserConfig cfg = {0};
    if (dsd_user_config_load(path, &cfg) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not load output-only config %s\n", path);
        free_test_runtime(&runtime);
        (void)remove(path);
        return 1;
    }

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("output-only config omits frontend", cfg.frontend_kind_is_set, 0);
    rc |= expect_int_eq("output-only apply preserves active frontend", opts->frontend_kind, DSD_FRONTEND_TERMINAL);
    rc |= expect_true("output-only apply still changes backend", strcmp(opts->audio_out_dev, "null") == 0);

    cfg.frontend_kind = DSD_FRONTEND_NONE;
    cfg.frontend_kind_is_set = 1;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    rc |= expect_int_eq("explicit frontend none preserves active frontend", opts->frontend_kind, DSD_FRONTEND_TERMINAL);

    free_test_runtime(&runtime);
    (void)remove(path);
    return rc;
}

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
/* The RTL hot restart tears the stream down and builds a new one, so a config
 * re-apply can only be exercised with the stream calls faked out. */
/* The fake stands in for a real RtlSdrContext, so nothing may dereference it:
 * every entry point that would is wrapped below. */
static int g_wrap_fake_ctx = 0;
static float g_wrap_last_channel_squelch = -1.0f;
/* The RTL-SDR the last stream opened (its index, and its serial when chosen by one), and a serial no dongle has. */
static int g_wrap_opened_index = -1;
static char g_wrap_opened_serial[DSD_RTL_SERIAL_MAX + 1];
static char g_wrap_missing_serial[DSD_RTL_SERIAL_MAX + 1];
/* Streams stopped and created so far. */
static int g_wrap_stops = 0;
static int g_wrap_creates = 0;
/* The spec the last create was handed, and creates still to fail (a receiver that does not open). */
static char g_wrap_created_dev[2048];
static int g_wrap_fail_creates = 0;

/* The receiver's gate (issue #899): the shared stand-in (channel_gate_fake.h) is the stream here. A stream opens
   closed on the analog family, under the options' squelch on the digital one; a retune marked a new channel lands at
   once; each gate the receiver comes to run reaches the squelch setter wraps below as the stream would set it. */
static void wrap_rx_runs(const dsd_squelch_setting* gate);
static dsd_rtl_stream_metrics_hooks g_wrap_rx_hooks;

// GNU ld --wrap entry points must keep the reserved __wrap_* symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int
__wrap_rtl_stream_create(dsd_opts* opts, RtlSdrContext** out_ctx) {
    ++g_wrap_creates;
    DSD_SNPRINTF(g_wrap_created_dev, sizeof g_wrap_created_dev, "%s", opts ? opts->audio_in_dev : "");
    if (g_wrap_fail_creates > 0) {
        --g_wrap_fail_creates;
        return -1;
    }
    if (opts && opts->audio_in_type == AUDIO_IN_RTL && dsd_opts_audio_in_dev_is_rtl_spec(opts->audio_in_dev)) {
        /* The dongle the stream opens is the one its spec names (the open selects it there and hands it back). A
           serial the test made missing opens nothing, as a dongle not plugged in. */
        int index = 0;
        char serial[DSD_RTL_SERIAL_MAX + 1];
        serial[0] = '\0';
        const dsd_rtl_dev_kind kind = dsd_rtl_spec_device(opts->audio_in_dev, &index, serial, sizeof serial);
        if (kind == DSD_RTL_DEV_INVALID
            || (kind == DSD_RTL_DEV_SERIAL && g_wrap_missing_serial[0] != '\0'
                && strcmp(serial, g_wrap_missing_serial) == 0)) {
            return -1;
        }
        (void)dsd_rtl_spec_select_device(opts, opts->audio_in_dev);
        g_wrap_opened_index = opts->rtl_dev_index;
        DSD_SNPRINTF(g_wrap_opened_serial, sizeof g_wrap_opened_serial, "%s", opts->rtl_dev_serial);
    }
    if (out_ctx) {
        *out_ctx = (RtlSdrContext*)&g_wrap_fake_ctx;
    }
    if (opts) {
        /* The demod takes the squelch the stream opens with, on the digital family; the analog family opens closed. */
        const dsd_squelch_setting opened = dsd_squelch_setting_of_opts(opts);
        channel_gate_fake_open(dsd_opts_is_analog_family(opts), &opened, wrap_rx_runs);
        wrap_rx_runs(&opened);
    }
    return 0;
}

/* A retune marked a new channel lands at once, on the family the receiver runs. */
void
__wrap_rtl_stream_prepare_retune_new_channel_for_target(uint32_t target_freq_hz, int new_channel) {
    (void)target_freq_hz;
    if (new_channel) {
        channel_gate_fake_land(1, channel_gate_fake_analog());
    }
}

void
__wrap_rtl_stream_write_squelch_gate(const dsd_squelch_setting* gate, const dsd_squelch_setting* digital,
                                     const dsd_squelch_setting* session) {
    g_wrap_rx_hooks.write_squelch_gate(gate, digital, session);
}

int
__wrap_rtl_stream_gate_closed_start(void) {
    return g_wrap_rx_hooks.gate_closed_start();
}

int
__wrap_rtl_stream_start_gated(RtlSdrContext* ctx, const rtl_stream_start_gate* start_gate) {
    (void)ctx;
    (void)start_gate;
    return 0;
}

int
__wrap_rtl_stream_stop(RtlSdrContext* ctx) {
    (void)ctx;
    ++g_wrap_stops;
    return 0;
}

int
__wrap_rtl_stream_destroy(RtlSdrContext* ctx) {
    (void)ctx;
    return 0;
}

int
__wrap_rtl_stream_set_channel_squelch(float level) {
    g_wrap_last_channel_squelch = level;
    return 0;
}

/* The auto squelch reaches the demod whole (issue #518 follow-up). */
static int g_wrap_squelch_setting_calls = 0;
static dsd_squelch_setting g_wrap_last_squelch_setting = {0, 0.0, 0};

void
__wrap_rtl_stream_set_channel_squelch_setting(const dsd_squelch_setting* setting) {
    g_wrap_squelch_setting_calls++;
    g_wrap_last_squelch_setting = *setting;
}

/* Read back off the context after a restart. Wrapped because the real one walks
 * into the fake context, which is not an RtlSdrContext. */
uint32_t
__wrap_rtl_stream_output_rate(const RtlSdrContext* ctx) {
    (void)ctx;
    return 48000U;
}

// NOLINTEND(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)

static void
wrap_rx_runs(const dsd_squelch_setting* gate) {
    if (channel_gate_fake_closed()) {
        return;
    }
    if (dsd_squelch_mode_is_dynamic(gate->mode)) {
        __wrap_rtl_stream_set_channel_squelch_setting(gate);
    } else {
        (void)__wrap_rtl_stream_set_channel_squelch((float)gate->level);
    }
}

/* Install @p hooks (NULL: none of their own) with the receiver's gates in them. */
static void
wrap_rx_hooks_set(const dsd_rtl_stream_metrics_hooks* hooks) {
    static dsd_rtl_stream_metrics_hooks installed;
    if (hooks) {
        installed = *hooks;
    } else {
        DSD_MEMSET(&installed, 0, sizeof installed);
    }
    channel_gate_fake_install(&installed);
    dsd_rtl_stream_metrics_hooks_set(&installed);
}

/*
 * A config re-applied mid-run carries rtl_sql in decibels, exactly as the CLI
 * `sql` field and the startup loader do. Stored as the raw integer, a -50 dB
 * request became a threshold of -50 mean power, which gates nothing: asking for
 * a squelch through the config switched the squelch off instead.
 */
static int
test_config_reapply_converts_rtl_squelch_from_db(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_squelch_level = 0.0;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:851375000:22:0:24:0:2");

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_device = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "460.125M");
    cfg.rtl_gain = 22;
    cfg.rtl_bw_khz = 24;
    cfg.rtl_sql = -50;
    cfg.rtl_volume = 2;

    g_wrap_last_channel_squelch = -1.0f;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_true("config re-apply converts rtl_sql from dB",
                      fabs(opts->rtl_squelch_level - pow(10.0, -5.0)) < 1e-12);
    rc |= expect_float_near("config re-apply pushes the threshold to the demod", g_wrap_last_channel_squelch,
                            (float)pow(10.0, -5.0), 1e-9f);

    /* And rtl_sql = 0 still means off, rather than "key omitted". */
    cfg.rtl_sql = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "461.125M");
    g_wrap_last_channel_squelch = -1.0f;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("config re-apply of rtl_sql 0 switches squelch off", opts->rtl_squelch_level == 0.0);
    rc |= expect_float_near("config re-apply of rtl_sql 0 opens the demod gate", g_wrap_last_channel_squelch, 0.0f,
                            1e-9f);

    /* rtl_sql_mode = auto puts the margin over the learned floor in force, whole, and keeps rtl_sql beneath it for a
       switch back; level again pushes the level. */
    cfg.rtl_sql = -50;
    cfg.rtl_sql_mode = DSD_SQUELCH_MODE_AUTO;
    cfg.rtl_sql_margin_db = 6;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "462.125M");
    g_wrap_squelch_setting_calls = 0;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("config re-apply of auto: opts", opts->rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO
                                                           && opts->rtl_squelch_margin_db == 6
                                                           && fabs(opts->rtl_squelch_level - 1e-5) < 1e-12);
    rc |= expect_true("config re-apply of auto: pushed whole",
                      g_wrap_squelch_setting_calls >= 1 && g_wrap_last_squelch_setting.mode == DSD_SQUELCH_MODE_AUTO
                          && g_wrap_last_squelch_setting.margin_db == 6);
    cfg.rtl_sql_mode = DSD_SQUELCH_MODE_LEVEL;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "463.125M");
    g_wrap_last_channel_squelch = -1.0f;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("config re-apply of level after auto", opts->rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL);
    rc |= expect_float_near("config re-apply of level after auto pushes the level", g_wrap_last_channel_squelch,
                            (float)pow(10.0, -5.0), 1e-9f);

    free_test_runtime(&runtime);
    return rc;
}

/*
 * Issue #575: a config that reopens the running RTL input on another frequency puts the receiver on another carrier,
 * which can sync before any no-carrier pass, so the codes the old carrier decoded go. A reopen on the same frequency
 * (here for a new gain) stays on the carrier and keeps them.
 */
static void
seed_carrier_codes(dsd_state* state) {
    state->dmr_color_code = 5U;
    state->nxdn_last_ran = 9U;
    state->nxdn_last_ran_stand_in = 1U;
    state->dpmr_color_code = 33;
    state->p2_cc = 0x293U;
    state->p2_cc_verified = 1U;
}

static int
expect_carrier_codes(const char* what, const dsd_state* state, int forgotten) {
    const int kept = state->dmr_color_code == 5U && state->nxdn_last_ran == 9U && state->nxdn_last_ran_stand_in == 1U
                     && state->dpmr_color_code == 33 && state->p2_cc_verified == 1U;
    const int gone = state->dmr_color_code == 16U && state->nxdn_last_ran == (unsigned int)-1
                     && state->nxdn_last_ran_stand_in == 0U && state->dpmr_color_code == -1
                     && state->p2_cc_verified == 0U;
    return expect_true(what, (forgotten ? gone : kept) && state->p2_cc == 0x293U);
}

static int
test_config_reopen_on_another_frequency_forgets_the_carrier_codes(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 851375000U;
    opts->rtl_gain_value = 22;
    opts->rtl_dsp_bw_khz = 24;
    opts->rtl_volume_multiplier = 2;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:851375000:22:0:24:0:2");

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_device = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851375000");
    cfg.rtl_gain = 30;
    cfg.rtl_bw_khz = 24;
    cfg.rtl_volume = 2;

    int rc = 0;
    seed_carrier_codes(state);
    state->p25_vc_freq[0] = 851012500L;
    state->trunk_vc_freq[0] = 851012500L;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("same-frequency reopen ran", strstr(opts->audio_in_dev, ":30:") != NULL);
    rc |= expect_carrier_codes("same-frequency reopen keeps the codes", state, 0);
    rc |= expect_true("same-frequency reopen keeps the frequency caches",
                      state->p25_vc_freq[0] == 851012500L && state->trunk_vc_freq[0] == 851012500L);
    /* Issue #903: a reopen on the carrier is a stream gap, no change of the tuning the run started with. */
    rc |= expect_true("same-frequency reopen keeps the start tuning", dsd_state_tuning_moved(state) == 0);

    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "460.125M");
    seed_carrier_codes(state);
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("reopen on another frequency ran", opts->rtlsdr_center_freq == 460125000U);
    rc |= expect_carrier_codes("reopen on another frequency forgets the codes", state, 1);
    rc |= expect_true("reopen on another frequency forgets the untrunked frequency caches",
                      state->p25_vc_freq[0] == 0 && state->trunk_vc_freq[0] == 0);
    /* Issue #903: a configuration retune moves the tuning: what is heard from here on is not the start tuning's. */
    rc |= expect_true("reopen on another frequency leaves the start tuning", dsd_state_tuning_moved(state) == 1);

    free_test_runtime(&runtime);
    return rc;
}

/*
 * A config that names another RTL-SDR reopens the input on the dongle it names (the selector the spec it built carries,
 * not only the index the running input had): serial A to serial B, serial B to index 0 (the serial cleared, so index 0
 * opens), index 0 to serial A. One naming a serial no dongle has fails its start, and the rollback opens serial A
 * again, with the spec and the selector a save writes back on A.
 */
static int
expect_rtl_selected(const char* what, const dsd_opts* opts, const dsd_state* state, int index, const char* serial) {
    dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(opts, state, &saved);
    char field[DSD_RTL_SERIAL_MAX + 16];
    (void)dsd_rtl_device_field_format(index, serial, field, sizeof field);
    char prefix[DSD_RTL_SERIAL_MAX + 24];
    DSD_SNPRINTF(prefix, sizeof prefix, "rtl:%s:", field);
    const int ok = strcmp(g_wrap_opened_serial, serial) == 0 && (serial[0] != '\0' || g_wrap_opened_index == index)
                   && strcmp(opts->rtl_dev_serial, serial) == 0
                   && strncmp(opts->audio_in_dev, prefix, strlen(prefix)) == 0 && strcmp(saved.rtl_serial, serial) == 0
                   && (serial[0] != '\0' || saved.rtl_device == index);
    if (!ok) {
        DSD_FPRINTF(stderr,
                    "  %s: opened index %d serial '%s'; opts serial '%s' spec '%s'; save serial '%s' device %d\n", what,
                    g_wrap_opened_index, g_wrap_opened_serial, opts->rtl_dev_serial, opts->audio_in_dev,
                    saved.rtl_serial, saved.rtl_device);
    }
    return expect_true(what, ok);
}

static int
test_config_reopen_opens_the_rtl_device_it_names(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 851375000U;
    opts->rtl_gain_value = 22;
    opts->rtl_dsp_bw_khz = 24;
    opts->rtl_volume_multiplier = 2;
    opts->rtl_dev_index = 3;
    DSD_SNPRINTF(opts->rtl_dev_serial, sizeof opts->rtl_dev_serial, "%s", "AAAA");
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:serial=AAAA:851375000:22:0:24:0:2");
    g_wrap_missing_serial[0] = '\0';
    dsd_app_command_submit(DSD_APP_CMD_RTL_RESTART, NULL, 0U); /* the session's stream starts on A */
    (void)dsd_app_drain_cmds(opts, state);

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851375000");
    cfg.rtl_gain = 22;
    cfg.rtl_gain_is_set = 1;
    cfg.rtl_bw_khz = 24;
    cfg.rtl_volume = 2;
    cfg.rtl_serial_is_set = 1;
    cfg.rtl_device_is_set = 1;

    int rc = expect_rtl_selected("the session runs serial A", opts, state, 3, "AAAA");
    DSD_SNPRINTF(cfg.rtl_serial, sizeof cfg.rtl_serial, "%s", "BBBB");
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_rtl_selected("serial A to serial B", opts, state, 3, "BBBB");

    cfg.rtl_serial[0] = '\0';
    cfg.rtl_device = 0;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_rtl_selected("serial B to index 0", opts, state, 0, "");

    DSD_SNPRINTF(cfg.rtl_serial, sizeof cfg.rtl_serial, "%s", "AAAA");
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_rtl_selected("index 0 to serial A", opts, state, 0, "AAAA");

    DSD_SNPRINTF(g_wrap_missing_serial, sizeof g_wrap_missing_serial, "%s", "CCCC");
    DSD_SNPRINTF(cfg.rtl_serial, sizeof cfg.rtl_serial, "%s", "CCCC");
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_rtl_selected("a missing serial puts serial A back", opts, state, 0, "AAAA");
    rc |= expect_true("serial A runs again", state->rtl_ctx != NULL);

    /* A refused rtl_serial is refused before anything changes. */
    cfg.rtl_serial[0] = '\0';
    cfg.rtl_serial_invalid = 1;
    cfg.rtl_device = 1;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_rtl_selected("a refused serial changes nothing", opts, state, 0, "AAAA");
    rc |= expect_true("a refused serial says why", strstr(state->ui_msg, "rtl_serial") != NULL);
    g_wrap_missing_serial[0] = '\0';
    free_test_runtime(&runtime);
    return rc;
}

/*
 * An RTL-SDR [input] applied while PCM runs stages its spec for the switch back to the radio: that switch opens the
 * dongle the config names, by serial or by index, not the one the session last opened (whose selector the apply used
 * to leave in place, so the spec named serial B while index 3 opened).
 */
static int
test_config_staged_on_pcm_opens_the_rtl_device_it_names(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->rtl_dev_index = 3;
    g_wrap_missing_serial[0] = '\0';
    g_wrap_opened_index = -1;
    g_wrap_opened_serial[0] = '\0';

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851375000");
    DSD_SNPRINTF(cfg.rtl_serial, sizeof cfg.rtl_serial, "%s", "BBBB");
    cfg.rtl_serial_is_set = 1;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    /* Staged, the spec alone names the dongle; the switch back opens what it names. */
    int rc = expect_true("the staged config names serial B", strncmp(opts->audio_in_dev, "rtl:serial=BBBB:", 16) == 0
                                                                 && opts->audio_in_type == AUDIO_IN_PULSE);
    dsd_app_command_submit(DSD_APP_CMD_RTL_ENABLE_INPUT, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_rtl_selected("the switch back opens serial B", opts, state, 3, "BBBB");

    /* Back on PCM, a config naming index 2 alone drops the serial. */
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    cfg.rtl_serial[0] = '\0';
    cfg.rtl_device = 2;
    cfg.rtl_device_is_set = 1;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("the staged config names index 2", strncmp(opts->audio_in_dev, "rtl:2:", 6) == 0);
    dsd_app_command_submit(DSD_APP_CMD_RTL_ENABLE_INPUT, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_rtl_selected("the switch back opens index 2", opts, state, 2, "");
    free_test_runtime(&runtime);
    return rc;
}

/*
 * PCM runs; a config stages RTL-SDR serial A; a device change selects B; the switch back opens B on the spec naming B,
 * and a save reloaded opens B too. The change used to rewrite radio_in_dev, which the switch passes over for the spec
 * the config staged in audio_in_dev: B opened under a spec naming A, and the next start opened A.
 */
static int
test_config_staged_then_device_change_opens_and_saves_it(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    DSD_SNPRINTF(opts->radio_in_dev, sizeof opts->radio_in_dev, "%s", "rtl:3:460125000");
    g_wrap_missing_serial[0] = '\0';

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851375000");
    DSD_SNPRINTF(cfg.rtl_serial, sizeof cfg.rtl_serial, "%s", "AAAA");
    cfg.rtl_serial_is_set = 1;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_DEV_SERIAL, "BBBB", 5U);
    (void)dsd_app_drain_cmds(opts, state);
    dsd_app_command_submit(DSD_APP_CMD_RTL_ENABLE_INPUT, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    int rc = expect_rtl_selected("the switch back opens B on a spec naming B", opts, state, 0, "BBBB");

    dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(opts, state, &saved);
    test_runtime reloaded;
    if (alloc_test_runtime(&reloaded) != 0) {
        free_test_runtime(&runtime);
        return 1;
    }
    dsd_apply_user_config_to_opts(&saved, reloaded.opts, reloaded.state);
    rc |= expect_true("the save reloaded opens B", dsd_rtl_input_spec_apply(reloaded.opts) == 1
                                                       && strcmp(reloaded.opts->rtl_dev_serial, "BBBB") == 0);
    free_test_runtime(&reloaded);
    free_test_runtime(&runtime);
    return rc;
}

/* What a save of the session selects once reloaded: the spec it writes, applied to fresh options. 1 when it selects
   @p serial (non-empty) or index @p index. */
static int
save_reload_selects(const dsd_opts* opts, const dsd_state* state, int index, const char* serial) {
    dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(opts, state, &saved);
    test_runtime reloaded;
    if (alloc_test_runtime(&reloaded) != 0) {
        return 0;
    }
    dsd_apply_user_config_to_opts(&saved, reloaded.opts, reloaded.state);
    const int ok = dsd_rtl_input_spec_apply(reloaded.opts) == 1 && strcmp(reloaded.opts->rtl_dev_serial, serial) == 0
                   && (serial[0] != '\0' || reloaded.opts->rtl_dev_index == index);
    free_test_runtime(&reloaded);
    return ok;
}

/*
 * The spec is the one record of the dongle an input opens. PCM remembered `rtl:3`; a config staged serial A; a device
 * change selected B (in the staged spec); then the Airspy row ran, replacing the staged spec, and the RTL-SDR row came
 * back to the remembered `rtl:3`. It used to open B from the options under the spec `rtl:3`, and a save then reopened
 * index 3: the row now selects the dongle its spec names, so what opens, the spec and the save agree.
 */
static int
test_rtl_row_opens_the_dongle_its_spec_names(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    DSD_SNPRINTF(opts->radio_in_dev, sizeof opts->radio_in_dev, "%s", "rtl:3:460125000");
    g_wrap_missing_serial[0] = '\0';

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851375000");
    DSD_SNPRINTF(cfg.rtl_serial, sizeof cfg.rtl_serial, "%s", "AAAA");
    cfg.rtl_serial_is_set = 1;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_DEV_SERIAL, "BBBB", 5U);
    (void)dsd_app_drain_cmds(opts, state);
    dsd_app_command_submit(DSD_APP_CMD_AIRSPY_ENABLE_INPUT, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    int rc = expect_true("the Airspy row ran", dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev));
    g_wrap_opened_index = -1;
    g_wrap_opened_serial[0] = '\0';
    dsd_app_command_submit(DSD_APP_CMD_RTL_ENABLE_INPUT, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_rtl_selected("the RTL-SDR row opens the dongle its spec names", opts, state, 3, "");
    rc |= expect_true("a save reloaded opens the same dongle", save_reload_selects(opts, state, 3, ""));
    free_test_runtime(&runtime);
    return rc;
}

/*
 * PCM with no RTL-SDR spec remembered: a device change creates the spec the RTL-SDR row opens (`rtl:serial=B`), so
 * the switch opens B under a spec that names it (the receiver keys its learned squelch floors by that spec), and a
 * save reloaded opens B. It used to leave the serial in the options alone, and the row opened a bare `rtl`.
 */
static int
test_device_change_with_no_spec_remembered_creates_it(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->radio_in_dev[0] = '\0';
    g_wrap_missing_serial[0] = '\0';
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_DEV_SERIAL, "BBBB", 5U);
    (void)dsd_app_drain_cmds(opts, state);
    int rc = expect_true("the change creates the spec", strcmp(opts->radio_in_dev, "rtl:serial=BBBB") == 0);
    dsd_app_command_submit(DSD_APP_CMD_RTL_ENABLE_INPUT, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("the opened spec names the serial", strstr(opts->audio_in_dev, "serial=BBBB") != NULL);
    rc |= expect_true("the switch opens B", strcmp(g_wrap_opened_serial, "BBBB") == 0
                                                && strcmp(opts->audio_in_dev, "rtl:serial=BBBB") == 0
                                                && strcmp(opts->rtl_dev_serial, "BBBB") == 0);
    rc |= expect_true("a save reloaded opens B", save_reload_selects(opts, state, 0, "BBBB"));
    free_test_runtime(&runtime);
    return rc;
}

/*
 * A config handed over whole (dsd_app_command_apply_config(), Qt's path) never passed the loader, so a clear
 * rtl_serial_invalid proves nothing: a serial the rule refuses, or one with no terminator, refuses the config before
 * anything changes, the stream and its I/Q capture untouched.
 */
static int
test_config_whole_with_a_bad_serial_is_refused(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 851375000U;
    DSD_SNPRINTF(opts->rtl_dev_serial, sizeof opts->rtl_dev_serial, "%s", "AAAA");
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:serial=AAAA:851375000:22:0:24:0:2");
    g_wrap_missing_serial[0] = '\0';
    dsd_app_command_submit(DSD_APP_CMD_RTL_RESTART, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    opts->iq_capture_requested = 1;
    DSD_SNPRINTF(opts->iq_capture_path, sizeof opts->iq_capture_path, "%s", "cap.iq");

    int rc = 0;
    for (int unterminated = 0; unterminated <= 1; unterminated++) {
        dsdneoUserConfig cfg;
        DSD_MEMSET(&cfg, 0, sizeof cfg);
        cfg.has_input = 1;
        cfg.input_source = DSDCFG_INPUT_RTL;
        DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "460125000");
        if (unterminated) {
            DSD_MEMSET(cfg.rtl_serial, 'S', sizeof cfg.rtl_serial);
        } else {
            DSD_SNPRINTF(cfg.rtl_serial, sizeof cfg.rtl_serial, "%s", "A:B");
        }
        cfg.rtl_serial_is_set = 1;
        g_wrap_opened_serial[0] = '\0';
        rc |= expect_true("a whole config with a bad serial is queued",
                          dsd_app_command_apply_config(&cfg) == DSD_APP_COMMAND_SUBMIT_QUEUED);
        (void)dsd_app_drain_cmds(opts, state);
        rc |= expect_true("a bad serial refuses the config",
                          strstr(state->ui_msg, "Config not applied: rtl_serial") != NULL);
        rc |= expect_true("a bad serial leaves the stream and capture",
                          g_wrap_opened_serial[0] == '\0' && state->rtl_ctx != NULL && opts->iq_capture_requested == 1
                              && strcmp(opts->rtl_dev_serial, "AAAA") == 0
                              && strcmp(opts->audio_in_dev, "rtl:serial=AAAA:851375000:22:0:24:0:2") == 0
                              && opts->rtlsdr_center_freq == 851375000U);
    }
    opts->iq_capture_requested = 0;
    free_test_runtime(&runtime);
    return rc;
}

/* A radio receiver started on @p spec through RTL_RESTART, with an I/Q capture running beside it. */
static int
start_radio_with_capture(dsd_opts* opts, dsd_state* state, const char* spec) {
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 851375000U;
    opts->rtl_gain_value = 22;
    opts->rtl_dsp_bw_khz = 24;
    opts->rtl_volume_multiplier = 2;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", spec);
    g_wrap_missing_serial[0] = '\0';
    dsd_app_command_submit(DSD_APP_CMD_RTL_RESTART, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    opts->iq_capture_requested = 1;
    DSD_SNPRINTF(opts->iq_capture_path, sizeof opts->iq_capture_path, "%s", "cap.iq");
    return state->rtl_ctx != NULL ? 0 : 1;
}

/*
 * No input is staged over a running radio: a config apply never switches the input type, so a Pulse, file, TCP or UDP
 * [input] loaded while an RTL-SDR, rtl_tcp server or I/Q stream runs would leave the options naming an input that does
 * not run (which every later restart, rollback and device change then mistook for the receiver). It is refused before
 * anything changes: no stop, no open, the I/Q capture and the options untouched, a message saying how to proceed. A
 * file named like a radio spec (`airspy`) is a file too.
 */

/* What a refused PCM [input] would have set is as it was: the input and its name, the receiver's selector and tuning,
   the squelch the config carried, and the sample rate a file input stages. */
static int
opts_kept_input(const dsd_opts* opts, const dsd_opts* before) {
    return opts->audio_in_type == before->audio_in_type && strcmp(opts->audio_in_dev, before->audio_in_dev) == 0
           && strcmp(opts->radio_in_dev, before->radio_in_dev) == 0 && opts->rtl_dev_index == before->rtl_dev_index
           && strcmp(opts->rtl_dev_serial, before->rtl_dev_serial) == 0
           && opts->rtlsdr_center_freq == before->rtlsdr_center_freq && opts->rtl_gain_value == before->rtl_gain_value
           && opts->rtl_squelch_mode == before->rtl_squelch_mode
           && fabs(opts->rtl_squelch_level - before->rtl_squelch_level) < 1e-12
           && strcmp(opts->pa_input_idx, before->pa_input_idx) == 0 && opts->rtltcp_enabled == before->rtltcp_enabled
           && opts->staged_file_sample_rate == before->staged_file_sample_rate;
}

static int
test_pcm_config_over_a_running_radio_is_refused(void) {
    static const char* const kRtl = "rtl:serial=AAAA:851375000:22:0:24:0:2";

    typedef struct refusal_case {
        const char* label;
        const char* running;
        dsdneoUserInputSource source;
        const char* file_path;
    } refusal_case;

    const refusal_case cases[] = {
        {"Pulse over a running RTL-SDR", kRtl, DSDCFG_INPUT_PULSE, NULL},
        {"a file over a running RTL-SDR", kRtl, DSDCFG_INPUT_FILE, "input.pcm"},
        {"a file named airspy over a running RTL-SDR", kRtl, DSDCFG_INPUT_FILE, "airspy"},
        {"Pulse over a running rtl_tcp stream", "rtltcp:127.0.0.1:1234:851375000", DSDCFG_INPUT_PULSE, NULL},
        {"Pulse over a running I/Q stream", "iqtcp:127.0.0.1:1234:240000:cs16:851375000", DSDCFG_INPUT_PULSE, NULL},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const refusal_case* c = &cases[i];
        test_runtime runtime;
        if (alloc_test_runtime(&runtime) != 0) {
            return 1;
        }
        dsd_opts* opts = runtime.opts;
        dsd_state* state = runtime.state;
        dsd_opts* before = (dsd_opts*)calloc(1, sizeof *before);
        if (!before || start_radio_with_capture(opts, state, c->running) != 0) {
            free(before);
            free_test_runtime(&runtime);
            return expect_true(c->label, 0);
        }
        DSD_MEMCPY(before, opts, sizeof *before);
        dsdneoUserConfig cfg;
        DSD_MEMSET(&cfg, 0, sizeof cfg);
        cfg.has_input = 1;
        cfg.input_source = c->source;
        if (c->file_path) {
            DSD_SNPRINTF(cfg.file_path, sizeof cfg.file_path, "%s", c->file_path);
        }
        cfg.rtl_sql_is_set = 1; /* a PCM squelch the apply would set */
        cfg.rtl_sql = -30;
        const int stops = g_wrap_stops;
        const int creates = g_wrap_creates;
        dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
        (void)dsd_app_drain_cmds(opts, state);
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "%s: nothing stops or opens", c->label);
        rc |= expect_true(label, g_wrap_stops == stops && g_wrap_creates == creates && state->rtl_ctx != NULL);
        DSD_SNPRINTF(label, sizeof label, "%s: the capture and the options are untouched", c->label);
        rc |= expect_true(label, opts->iq_capture_requested == 1 && opts_kept_input(opts, before)
                                     && strcmp(opts->audio_in_dev, c->running) == 0);
        DSD_SNPRINTF(label, sizeof label, "%s: the refusal says how to proceed", c->label);
        rc |= expect_true(label, strstr(state->ui_msg, "Refused: this config selects") != NULL
                                     && strstr(state->ui_msg, "Switch source") != NULL);
        opts->iq_capture_requested = 0;
        free(before);
        free_test_runtime(&runtime);
    }
    return rc;
}

/*
 * The running radio's own [input] still applies. An RTL-SDR [input] without rtl_freq builds no spec: it applies its
 * settings to the receiver that runs and never reopens or renames the input (a gain it leaves alone stops nothing; a
 * new gain restarts the running dongle on it). A whole config for the running dongle with a new gain applies live.
 */
static int
test_running_radio_config_still_applies(void) {
    static const char* const kRtl = "rtl:serial=AAAA:851375000:22:0:24:0:2";
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = expect_true("the RTL-SDR runs", start_radio_with_capture(opts, state, kRtl) == 0);
    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_gain = 22;
    cfg.rtl_gain_is_set = 1;
    int stops = g_wrap_stops;
    int creates = g_wrap_creates;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("a settings-only config for the running RTL-SDR stops nothing",
                      g_wrap_stops == stops && g_wrap_creates == creates && state->rtl_ctx != NULL
                          && opts->iq_capture_requested == 1 && strcmp(opts->audio_in_dev, kRtl) == 0);
    rc |= expect_true("a settings-only config is applied", strstr(state->ui_msg, "Refused") == NULL);

    cfg.rtl_gain = 30;
    creates = g_wrap_creates;
    g_wrap_opened_serial[0] = '\0';
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("a gain-only config restarts the running dongle on its gain",
                      g_wrap_creates == creates + 1 && strcmp(g_wrap_created_dev, kRtl) == 0
                          && strcmp(g_wrap_opened_serial, "AAAA") == 0 && opts->rtl_gain_value == 30
                          && strcmp(opts->audio_in_dev, kRtl) == 0 && state->rtl_ctx != NULL);

    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851375000");
    DSD_SNPRINTF(cfg.rtl_serial, sizeof cfg.rtl_serial, "%s", "AAAA");
    cfg.rtl_serial_is_set = 1;
    cfg.rtl_bw_khz = 24;
    cfg.rtl_volume = 2;
    cfg.rtl_gain = 35;
    stops = g_wrap_stops;
    g_wrap_opened_serial[0] = '\0';
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("a whole config for the running dongle applies its gain live",
                      g_wrap_stops > stops && strcmp(g_wrap_opened_serial, "AAAA") == 0 && opts->rtl_gain_value == 35
                          && strncmp(opts->audio_in_dev, "rtl:serial=AAAA:851375000:", 26) == 0
                          && state->rtl_ctx != NULL);
    opts->iq_capture_requested = 0;
    free_test_runtime(&runtime);
    return rc;
}

/* An active P25 call on slot 0, as the carrier on air carries it. */
static void
observe_active_call(dsd_state* state) {
    dsd_call_observation observation;
    DSD_MEMSET(&observation, 0, sizeof observation);
    observation.protocol = DSD_SYNC_P25P1_POS;
    observation.slot = 0U;
    observation.kind = DSD_CALL_KIND_GROUP_VOICE;
    observation.ota_target_id = 4800U;
    observation.policy_target_id = 4800U;
    observation.ota_source_id = 4801U;
    (void)dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_BEGIN);
}

static int
call_active(const dsd_state* state) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
}

/* The slot 0 call ended, as a boundary ends it, rather than cleared. */
static int
call_ended(const dsd_state* state) {
    dsd_call_snapshot call;
    return dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED;
}

/*
 * Issue #575: a config that replaces the radio source moves the receiver to another carrier even where the configured
 * centre stays: a replay that opened at 851.375 MHz and recorded a retune to 860 MHz, replaced by a live RTL-SDR at
 * 851.375 MHz, or one RTL-SDR replaced by another. The tuned frequency (dsd_opts_tuned_freq_hz()) and the source are
 * what is compared, not rtlsdr_center_freq: the outgoing call ends, and the codes and the untrunked frequency caches
 * go. The same source reopened for a new gain stays on its carrier and keeps its codes, but the samples between the
 * stop and the start are lost, so its call ends at that stream gap (issue #743 B19).
 */
static int
test_config_source_change_is_a_carrier_boundary(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtlsdr_center_freq = 851375000U;
    opts->iq_replay_center_freq = 860000000U; /* the capture's recorded retune */
    opts->rtl_gain_value = 22;
    opts->rtl_dsp_bw_khz = 24;
    opts->rtl_volume_multiplier = 2;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:capture.iq.json");

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_device = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851375000");
    cfg.rtl_gain = 22;
    cfg.rtl_bw_khz = 24;
    cfg.rtl_volume = 2;

    int rc = 0;
    observe_active_call(state);
    seed_carrier_codes(state);
    state->p25_vc_freq[0] = 860012500L;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("replay replaced by a live RTL-SDR", strncmp(opts->audio_in_dev, "rtl:", 4) == 0);
    rc |= expect_true("replay to live ends the outgoing call", !call_active(state));
    rc |= expect_carrier_codes("replay to live forgets the codes", state, 1);
    rc |= expect_true("replay to live forgets the untrunked frequency caches", state->p25_vc_freq[0] == 0);

    cfg.rtl_device = 1;
    observe_active_call(state);
    seed_carrier_codes(state);
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("another RTL-SDR on the same centre ran", opts->rtl_dev_index == 1);
    rc |= expect_true("another RTL-SDR ends the outgoing call", !call_active(state));
    rc |= expect_carrier_codes("another RTL-SDR forgets the codes", state, 1);

    cfg.rtl_gain = 30;
    observe_active_call(state);
    seed_carrier_codes(state);
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("the same RTL-SDR reopened for a gain", strstr(opts->audio_in_dev, ":30:") != NULL);
    rc |= expect_true("a gain-only reopen ends the call at the gap", call_ended(state));
    rc |= expect_carrier_codes("a gain-only reopen keeps the codes", state, 0);

    free_test_runtime(&runtime);
    return rc;
}

/*
 * Issue #743: a config that replaces a raw I/Q stream with a live RTL-SDR moves the receiver to another source even on
 * the stream's own FREQ: the RTL-SDR opens on the config's rtl_freq, not the stream's FREQ, the outgoing call ends and
 * the codes and untrunked caches go. A config that names the same stream another way reopens nothing.
 */
static int
test_config_stream_to_live_is_a_carrier_boundary(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_gain_value = 22;
    opts->rtl_dsp_bw_khz = 24;
    opts->rtl_volume_multiplier = 2;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqtcp:127.0.0.1:1234:240000:cs16:851375000");
    dsd_engine_note_stream_source(opts, state, 0); /* the stream's start: on its FREQ */

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_IQTCP;
    DSD_SNPRINTF(cfg.iq_host, sizeof cfg.iq_host, "%s", "127.0.0.1");
    cfg.iq_port = 1234;
    DSD_SNPRINTF(cfg.iq_rate, sizeof cfg.iq_rate, "%s", "240k");
    DSD_SNPRINTF(cfg.iq_format, sizeof cfg.iq_format, "%s", "CS16");
    DSD_SNPRINTF(cfg.iq_freq, sizeof cfg.iq_freq, "%s", "851.375M");

    int rc = 0;
    rc |= expect_true("the stream is on its FREQ", dsd_opts_tuned_freq_hz(opts) == 851375000U);
    observe_active_call(state);
    seed_carrier_codes(state);
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("the same stream spelled another way stays",
                      strcmp(opts->audio_in_dev, "iqtcp:127.0.0.1:1234:240000:cs16:851375000") == 0);
    rc |= expect_true("the same stream keeps its call", call_active(state));
    rc |= expect_carrier_codes("the same stream keeps its codes", state, 0);

    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_device = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "851375000");
    cfg.rtl_gain = 22;
    cfg.rtl_bw_khz = 24;
    cfg.rtl_volume = 2;
    state->p25_vc_freq[0] = 860012500L;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("stream replaced by a live RTL-SDR", strncmp(opts->audio_in_dev, "rtl:", 4) == 0);
    rc |= expect_true("the RTL-SDR is on the config's rtl_freq", opts->rtlsdr_center_freq == 851375000U);
    rc |= expect_true("stream to live ends the outgoing call", !call_active(state));
    rc |= expect_carrier_codes("stream to live forgets the codes", state, 1);
    rc |= expect_true("stream to live forgets the untrunked frequency caches", state->p25_vc_freq[0] == 0);

    free_test_runtime(&runtime);
    return rc;
}

/*
 * Issue #575: the carrier boundary lives where a radio stream starts (dsd_engine_note_stream_source()). A device change
 * (RTL_SET_DEV) restarts the stream on another source: the outgoing call ends and its codes go. The same source restarted
 * (RTL_RESTART, here after a gain change) keeps its carrier and its codes, while its call ends at the stream gap the
 * restart made (issue #743 B19). A command that changes the source and restarts
 * through svc_rtl_restart() needs no boundary of its own: RTL_RESTART after another device index was written gets it.
 */
static int
test_stream_restart_on_another_source_is_a_carrier_boundary(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_dev_index = 0;
    opts->rtlsdr_center_freq = 851375000U;
    opts->rtl_gain_value = 22;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:851375000:22:0:24:0:2");

    int rc = 0;
    dsd_app_command_submit(DSD_APP_CMD_RTL_RESTART, NULL, 0U); /* the session's stream starts */
    (void)dsd_app_drain_cmds(opts, state);

    observe_active_call(state);
    seed_carrier_codes(state);
    opts->rtl_gain_value = 30;
    dsd_app_command_submit(DSD_APP_CMD_RTL_RESTART, NULL, 0U);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("a same-source restart ends the call at the gap", call_ended(state));
    rc |= expect_carrier_codes("a same-source restart keeps the codes", state, 0);
    /* Issue #903: the gap keeps the tuning the run started with; another source does not. */
    rc |= expect_true("a same-source restart keeps the start tuning", dsd_state_tuning_moved(state) == 0);

    const int32_t device = 1;
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_DEV, &device, sizeof device);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("the device change ran", opts->rtl_dev_index == 1);
    rc |= expect_true("a device change ends the outgoing call", !call_active(state));
    rc |= expect_carrier_codes("a device change forgets the codes", state, 1);
    rc |= expect_true("a device change leaves the start tuning", dsd_state_tuning_moved(state) == 1);

    observe_active_call(state);
    seed_carrier_codes(state);
    /* a command with no boundary of its own changes the source (the spec names the dongle) ... */
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:2:851375000:22:0:24:0:2");
    dsd_app_command_submit(DSD_APP_CMD_RTL_RESTART, NULL, 0U); /* ... and restarts the stream */
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("a source change through the restart ends the outgoing call", !call_active(state));
    rc |= expect_carrier_codes("a source change through the restart forgets the codes", state, 1);

    free_test_runtime(&runtime);
    return rc;
}

/* The engine maps the runtime squelch hook onto the same demod setter the config path calls. */
static void
forward_row_squelch_to_demod(double mean_power) {
    (void)rtl_stream_set_channel_squelch((float)mean_power);
}

/*
 * Issue #521: a config applied while a scan row overrides the squelch edits the configured
 * default. The apply pushes that default to the demod while the scope is suspended; resume has
 * to hand the demod the row's threshold again, and a save taken afterwards writes the default.
 */
static int
test_config_reapply_under_row_squelch_keeps_the_row(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:851375000:22:0:24:-80:2");
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.set_channel_squelch = forward_row_squelch_to_demod;
    wrap_rx_hooks_set(&hooks);
    int rc = expect_true("row squelch scope", dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_DMR) == 0);
    dsd_scan_option_values row;
    DSD_MEMSET(&row, 0, sizeof row);
    row.present = DSD_SCAN_OPT_SQUELCH;
    row.squelch_db = -60;
    rc |= expect_true("row squelch installed", dsd_scan_mode_options(opts, state, &row) == 0);

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_device = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "460.125M");
    cfg.rtl_gain = 22;
    cfg.rtl_bw_khz = 24;
    cfg.rtl_sql = -50;
    cfg.rtl_volume = 2;
    g_wrap_last_channel_squelch = -1.0f;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);

    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    rc |= expect_true("config under a row edits the default",
                      configured && fabs(configured->rtl_squelch_level - pow(10.0, -5.0)) < 1e-12);
    rc |= expect_true("config under a row keeps the row in force", fabs(opts->rtl_squelch_level - 1e-6) < 1e-15);
    rc |=
        expect_float_near("config under a row leaves the demod on the row", g_wrap_last_channel_squelch, 1e-6f, 1e-12f);
    dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(opts, state, &saved);
    rc |= expect_true("save under a row writes the default", saved.rtl_sql == -50);

    dsd_scan_mode_leave(opts, state);
    rc |= expect_float_near("leaving the row hands the demod the default", g_wrap_last_channel_squelch, 1e-5f, 1e-11f);
    wrap_rx_hooks_set(NULL);
    free_test_runtime(&runtime);
    return rc;
}
#endif

/* Issue #527: the tone policy in a config applied to a running session. While an nfm row's own policy is on air, the
 * loaded policy becomes the configured default: the row's stays in force, a save writes the loaded one, and leaving the
 * row puts it on air. With no row, a present [analog] section that sets no tone key turns the policy off, list and
 * all, as a saved config with the policy off does. */
static int
tone_policy_is(const char* label, int mode, const dsd_tone_set* set, int want_mode, const char* want_list) {
    char list[DSD_TONE_LIST_TEXT_MAX + 1] = "";
    (void)dsd_tone_set_format(set, list, sizeof list);
    if (mode != want_mode || strcmp(list, want_list) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s (got %d \"%s\" want %d \"%s\")\n", label, mode, list, want_mode, want_list);
        return 1;
    }
    return 0;
}

static int
test_config_apply_under_row_tone_policy_keeps_the_row(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = expect_true("row tone scope", dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_NFM) == 0);
    dsd_scan_option_values row;
    DSD_MEMSET(&row, 0, sizeof row);
    row.present = DSD_SCAN_OPT_TONE;
    row.tone_filter = DSD_TONE_FILTER_BLOCK;
    rc |= expect_true("row tone list", dsd_tone_set_parse("67.0", &row.tone_set, NULL, 0) == 0);
    rc |= expect_true("row tone installed", dsd_scan_mode_options(opts, state, &row) == 0);
    rc |= tone_policy_is("row tone on air", opts->analog_tone_filter, &opts->analog_tone_set, DSD_TONE_FILTER_BLOCK,
                         "67.0");

    dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_analog = 1;
    cfg.analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    rc |= expect_true("config tone list", dsd_tone_set_parse("100.0/D023N", &cfg.analog_tone_set, NULL, 0) == 0);
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);

    int configured_mode = -1;
    dsd_tone_set configured_set;
    DSD_MEMSET(&configured_set, 0, sizeof configured_set);
    dsd_scan_mode_configured_tone_policy(opts, state, &configured_mode, &configured_set);
    rc |= tone_policy_is("config under a row edits the default", configured_mode, &configured_set,
                         DSD_TONE_FILTER_ALLOW, "100.0/D023N");
    rc |= tone_policy_is("config under a row keeps the row in force", opts->analog_tone_filter, &opts->analog_tone_set,
                         DSD_TONE_FILTER_BLOCK, "67.0");
    dsdneoUserConfig saved;
    dsd_snapshot_opts_to_user_config(opts, state, &saved);
    rc |= tone_policy_is("save under a row writes the default", saved.analog_tone_filter, &saved.analog_tone_set,
                         DSD_TONE_FILTER_ALLOW, "100.0/D023N");
    dsd_scan_mode_leave(opts, state);
    rc |= tone_policy_is("leaving the row puts the default on air", opts->analog_tone_filter, &opts->analog_tone_set,
                         DSD_TONE_FILTER_ALLOW, "100.0/D023N");

    DSD_MEMSET(&cfg, 0, sizeof cfg);
    cfg.has_analog = 1;
    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= tone_policy_is("an [analog] section without tone keys turns the policy off", opts->analog_tone_filter,
                         &opts->analog_tone_set, DSD_TONE_FILTER_OFF, "");
    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_command_queue_applies_fifo(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    double first = 5.0;
    double second = 11.0;
    dsd_app_command_submit(DSD_APP_CMD_GAIN_SET, &first, sizeof first);
    dsd_app_command_submit(DSD_APP_CMD_GAIN_SET, &second, sizeof second);

    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("coalesced gain drain count", applied, 1);
    rc |= expect_int_eq("coalesced gain final digital gain", (int)opts->audio_gain, 11);
    rc |= expect_int_eq("coalesced gain final right slot gain", (int)opts->audio_gainR, 11);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_command_queue_overflow_drops_oldest(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    dsd_exitflag_store(0);
    double first = 5.0;
    dsd_app_command_submit(DSD_APP_CMD_GAIN_SET, &first, sizeof first);
    for (int i = 0; i < 127; i++) {
        dsd_app_command_submit(DSD_APP_CMD_TOGGLE_MUTE, NULL, 0);
    }

    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("overflow keeps bounded queue depth", applied, 127);
    rc |= expect_int_eq("overflow of other commands does not exit", (int)dsd_exitflag_load(), 0);

    /* An accepted quit raises the flag at submit, so evicting it from the queue does not cancel it. */
    dsd_app_command_submit(DSD_APP_CMD_QUIT, NULL, 0);
    for (int i = 0; i < 127; i++) {
        dsd_app_command_submit(DSD_APP_CMD_TOGGLE_MUTE, NULL, 0);
    }
    rc |= expect_int_eq("accepted quit exits before the drain", (int)dsd_exitflag_load(), 1);
    rc |= expect_int_eq("evicted quit leaves the bounded depth", dsd_app_drain_cmds(opts, state), 127);
    rc |= expect_int_eq("evicted quit still exits", (int)dsd_exitflag_load(), 1);

    dsd_exitflag_store(0);
    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_command_queue_truncates_oversized_payload_string(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    enum { OVERSIZED_PAYLOAD_LEN = DSD_APP_CMD_DISPATCH_DATA_MAX + 97 };

    char* oversized = (char*)malloc(OVERSIZED_PAYLOAD_LEN);
    if (!oversized) {
        DSD_FPRINTF(stderr, "FAIL: oversized payload alloc\n");
        free_test_runtime(&runtime);
        return 1;
    }
    DSD_MEMSET(oversized, 'x', OVERSIZED_PAYLOAD_LEN);

    dsd_app_command_submit(DSD_APP_CMD_INPUT_WAV_SET, oversized, OVERSIZED_PAYLOAD_LEN);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    /* A path the queue cut short, or longer than the input name holds, would name another file: the switch is refused
       and the input stays (issue #634). The toast stays inside its buffer. */
    rc |= expect_int_eq("oversized string command drain count", applied, 1);
    rc |= expect_int_eq("oversized string keeps the input type", opts->audio_in_type, AUDIO_IN_PULSE);
    rc |= expect_true("oversized string keeps the input name", strchr(opts->audio_in_dev, 'x') == NULL);
    rc |= expect_true("oversized string writes a bounded toast",
                      strstr(state->ui_msg, "Failed: the path is longer than") != NULL
                          && memchr(state->ui_msg, '\0', sizeof state->ui_msg) != NULL);

    free(oversized);
    free_test_runtime(&runtime);
    return rc;
}

static void
free_test_profile_context(ProfileSelCtx* pctx) {
    if (!pctx) {
        return;
    }
    if (pctx->names) {
        for (int i = 0; i < pctx->n; i++) {
            free((void*)pctx->names[i]);
        }
    }
    free((void*)pctx->labels);
    free((void*)pctx->names);
    free(pctx);
}

static ProfileSelCtx*
make_test_profile_context(dsd_state* state, const char* path) {
    ProfileSelCtx* pctx = (ProfileSelCtx*)calloc(1, sizeof(*pctx));
    if (!pctx) {
        return NULL;
    }
    pctx->state = state;
    pctx->n = 2;
    int n = DSD_SNPRINTF(pctx->path, sizeof pctx->path, "%s", path ? path : "");
    if (n < 0 || n >= (int)sizeof pctx->path) {
        free_test_profile_context(pctx);
        return NULL;
    }
    pctx->labels = (const char**)calloc((size_t)pctx->n, sizeof(char*));
    pctx->names = (const char**)calloc((size_t)pctx->n, sizeof(char*));
    if (!pctx->labels || !pctx->names) {
        free_test_profile_context(pctx);
        return NULL;
    }
    pctx->names[0] = dsd_strdup("alpha");
    pctx->names[1] = dsd_strdup("beta");
    if (!pctx->names[0] || !pctx->names[1]) {
        free_test_profile_context(pctx);
        return NULL;
    }
    pctx->labels[0] = pctx->names[0];
    pctx->labels[1] = pctx->names[1];
    return pctx;
}

static void
chooser_done_config_profile(void* u, int sel) {
    ProfileSelCtx* pctx = (ProfileSelCtx*)u;
    if (!pctx) {
        return;
    }

    if (sel >= 0 && sel < pctx->n && pctx->names && pctx->names[sel] && pctx->path[0] != '\0') {
        dsdneoUserConfig cfg;
        DSD_MEMSET(&cfg, 0, sizeof cfg);
        if (dsd_user_config_load_profile(pctx->path, pctx->names[sel], &cfg) == 0) {
            if (pctx->state) {
                pctx->state->config_autosave_enabled = 0;
                DSD_SNPRINTF(pctx->state->config_autosave_path, sizeof pctx->state->config_autosave_path, "%s",
                             pctx->path);
                pctx->state->config_autosave_path[sizeof pctx->state->config_autosave_path - 1] = '\0';
            }
            dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
        }
    }

    free_test_profile_context(pctx);
}

static void
act_config_load_profile(void* v) {
    UiCtx* c = (UiCtx*)v;
    if (!c || !c->state) {
        return;
    }

    const char* path =
        c->state->config_autosave_path[0] ? c->state->config_autosave_path : dsd_user_config_default_path();
    if (!path || !*path) {
        return;
    }

    const char* names[32];
    char names_buf[1024];
    int count = dsd_user_config_list_profiles(path, names, names_buf, sizeof names_buf,
                                              (int)(sizeof names / sizeof names[0]), NULL);
    if (count <= 0) {
        return;
    }
}

static int
test_ui_profile_selection_applies_overlay_and_disables_autosave(void) {
    static const char* ini = "[output]\n"
                             "backend = \"null\"\n"
                             "frontend = \"none\"\n"
                             "\n"
                             "[mode]\n"
                             "decode = \"p25p1\"\n"
                             "\n"
                             "[profile.alpha]\n"
                             "mode.decode = \"ysf\"\n"
                             "\n"
                             "[profile.beta]\n"
                             "mode.decode = \"dmr\"\n"
                             "output.frontend = terminal\n";

    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_config_file(ini, path, sizeof path) != 0) {
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    opts->frontend_kind = DSD_FRONTEND_NONE;
    state->config_autosave_enabled = 1;
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", path);

    ProfileSelCtx* pctx = make_test_profile_context(state, path);
    if (!pctx) {
        DSD_FPRINTF(stderr, "FAIL: could not allocate profile test context\n");
        free_test_runtime(&runtime);
        (void)remove(path);
        return 1;
    }

    chooser_done_config_profile(pctx, 1);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("UI profile load disables autosave", state->config_autosave_enabled, 0);
    rc |= expect_true("UI profile load retains config path", strcmp(state->config_autosave_path, path) == 0);
    rc |= expect_true("UI profile overlay applies DMR mode",
                      opts->frame_dmr == 1 && opts->frame_p25p1 == 0 && opts->frame_p25p2 == 0 && opts->frame_ysf == 0);
    rc |= expect_int_eq("UI profile overlay preserves runtime frontend", opts->frontend_kind, DSD_FRONTEND_NONE);

    free_test_runtime(&runtime);
    (void)remove(path);
    return rc;
}

static int
test_ui_profile_menu_no_profiles_does_not_apply_base_config(void) {
    static const char* ini = "[output]\n"
                             "backend = \"null\"\n"
                             "frontend = \"terminal\"\n";

    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_config_file(ini, path, sizeof path) != 0) {
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    UiCtx ctx = {opts, state};

    state->config_autosave_enabled = 1;
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", path);

    act_config_load_profile(&ctx);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("no-profile UI load leaves autosave enabled", state->config_autosave_enabled, 1);
    rc |= expect_true("no-profile UI load retains config path", strcmp(state->config_autosave_path, path) == 0);
    rc |= expect_int_eq("no-profile UI load does not apply base frontend", opts->frontend_kind, DSD_FRONTEND_NONE);

    free_test_runtime(&runtime);
    (void)remove(path);
    return rc;
}

static int
test_stereo_file_hot_swap_rolls_back_to_live_input(void) {
    char mono_path[DSD_TEST_PATH_MAX] = {0};
    char stereo_path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_wav_file("dsdneo_cfg_apply_mono", 48000, 1, mono_path, sizeof mono_path) != 0
        || create_temp_wav_file("dsdneo_cfg_apply_stereo", 48000, 2, stereo_path, sizeof stereo_path) != 0) {
        (void)remove(mono_path);
        (void)remove(stereo_path);
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(mono_path);
        (void)remove(stereo_path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    dsd_opts_apply_input_sample_rate(opts, 48000);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", mono_path);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->audio_in_file_info = (SF_INFO*)calloc(1, sizeof(*opts->audio_in_file_info));
    if (opts->audio_in_file_info == NULL) {
        DSD_FPRINTF(stderr, "FAIL: alloc mono SF_INFO\n");
        free_test_runtime(&runtime);
        (void)remove(mono_path);
        (void)remove(stereo_path);
        return 1;
    }
    opts->audio_in_file = sf_open(mono_path, SFM_READ, opts->audio_in_file_info);
    if (opts->audio_in_file == NULL) {
        DSD_FPRINTF(stderr, "FAIL: sf_open read failed for %s: %s\n", mono_path, sf_strerror(NULL));
        free_test_runtime(&runtime);
        (void)remove(mono_path);
        (void)remove(stereo_path);
        return 1;
    }
    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->jitter = 5;
    state->symbol_timing_symbol_rate_hz = 1234; /* the P25 Phase 2 preset records 6000 in between */

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_FILE;
    cfg.file_sample_rate = 48000;
    cfg.has_mode = 1;
    cfg.decode_mode = DSDCFG_MODE_P25P2;
    DSD_SNPRINTF(cfg.file_path, sizeof cfg.file_path, "%s", stereo_path);

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    short sample = 0;
    sf_count_t read_count = sf_read_short(opts->audio_in_file, &sample, 1);

    int rc = 0;
    rc |= expect_true("stereo hot swap keeps WAV input active", opts->audio_in_type == AUDIO_IN_WAV);
    rc |= expect_true("stereo hot swap restores previous path", strcmp(opts->audio_in_dev, mono_path) == 0);
    rc |= expect_true("stereo hot swap keeps previous handle", opts->audio_in_file != NULL);
    rc |= expect_true("stereo hot swap keeps previous metadata",
                      opts->audio_in_file_info != NULL && opts->audio_in_file_info->channels == 1);
    rc |= expect_true("stereo hot swap preserves file sample rate", opts->wav_sample_rate == 48000);
    rc |= expect_true("stereo hot swap keeps previous file readable", read_count == 1);
    rc |= expect_true("stereo hot swap preserves restored file timing", state->samplesPerSymbol == 10);
    rc |= expect_true("stereo hot swap preserves restored file center", state->symbolCenter == 4);
    rc |= expect_true("stereo hot swap preserves restored file jitter", state->jitter == 5);
    rc |= expect_int_eq("stereo hot swap restores the recorded symbol rate", state->symbol_timing_symbol_rate_hz, 1234);

    free_test_runtime(&runtime);
    (void)remove(mono_path);
    (void)remove(stereo_path);
    return rc;
}

static int
test_call_alert_off_selection_survives_ui_command_path(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->call_alert = 1;
    opts->call_alert_events = DSD_CALL_ALERT_EVENT_ALL;

    uint8_t events = 0;
    dsd_app_command_submit(DSD_APP_CMD_CALL_ALERT_EVENTS_SET, &events, sizeof events);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("call alert off selection disables master", opts->call_alert, 0);
    rc |= expect_int_eq("call alert off selection stores empty mask", opts->call_alert_events, 0);
    rc |= expect_int_eq(
        "call alert off selection suppresses data event",
        dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_DATA), 0);

    dsdneoUserConfig snap;
    dsd_snapshot_opts_to_user_config(opts, state, &snap);
    rc |= expect_true("call alert snapshot includes alerts", snap.has_alerts);
    rc |= expect_int_eq("call alert snapshot preserves disabled master", snap.call_alert_enabled, 0);
    rc |= expect_int_eq("call alert snapshot preserves empty event mask", snap.call_alert_events, 0);

    dsd_app_command_submit(DSD_APP_CMD_CALL_ALERT_TOGGLE, NULL, 0);
    dsd_app_drain_cmds(opts, state);

    rc |= expect_int_eq("call alert toggle keeps empty selection disabled", opts->call_alert, 0);
    rc |= expect_int_eq("call alert toggle preserves empty event mask", opts->call_alert_events, 0);
    rc |= expect_int_eq(
        "call alert toggle with empty selection suppresses data event",
        dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_DATA), 0);

    /* Older runtime state used enabled+zero as the representation for all
     * events. Saving that state must preserve its effective behavior. */
    opts->call_alert = 1;
    opts->call_alert_events = 0;
    dsd_snapshot_opts_to_user_config(opts, state, &snap);
    rc |= expect_int_eq("enabled legacy call alert snapshot keeps master", snap.call_alert_enabled, 1);
    rc |= expect_int_eq("enabled legacy call alert snapshot normalizes all events", snap.call_alert_events,
                        DSD_CALL_ALERT_EVENT_ALL);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_visibility_toggles_preserve_show_keys(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    const struct VisibilityCommand {
        int cmd_id;
        const char* label;
    } commands[] = {
        {DSD_APP_CMD_UI_SHOW_P25_AFFIL_TOGGLE, "P25 affiliations visibility toggle preserves show_keys"},
        {DSD_APP_CMD_UI_SHOW_P25_CALLSIGN_TOGGLE, "P25 callsign visibility toggle preserves show_keys"},
        {DSD_APP_CMD_P25_GA_TOGGLE, "P25 group affiliation toggle preserves show_keys"},
        {DSD_APP_CMD_UI_SHOW_DSP_PANEL_TOGGLE, "DSP panel visibility toggle preserves show_keys"},
        {DSD_APP_CMD_UI_SHOW_P25_METRICS_TOGGLE, "P25 metrics visibility toggle preserves show_keys"},
        {DSD_APP_CMD_UI_SHOW_P25_NEIGHBORS_TOGGLE, "P25 neighbors visibility toggle preserves show_keys"},
        {DSD_APP_CMD_UI_SHOW_P25_IDEN_TOGGLE, "P25 IDEN visibility toggle preserves show_keys"},
        {DSD_APP_CMD_UI_SHOW_P25_CCC_TOGGLE, "P25 CC candidates visibility toggle preserves show_keys"},
        {DSD_APP_CMD_UI_SHOW_CHANNELS_TOGGLE, "channels visibility toggle preserves show_keys"},
        {DSD_APP_CMD_UI_SHOW_UNIT_ACTIVITY_TOGGLE, "unit activity visibility toggle preserves show_keys"},
    };

    int rc = 0;
    for (size_t i = 0U; i < sizeof commands / sizeof commands[0]; i++) {
        opts->show_keys = 1U;
        dsd_app_command_submit(commands[i].cmd_id, NULL, 0);
        dsd_app_drain_cmds(opts, state);
        rc |= expect_int_eq(commands[i].label, (int)opts->show_keys, 1);
    }

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_aes_key_command_clears_manual_hytera_fields(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    state->H = 0x000000AABBCCDDEEULL;
    state->K1 = 0x1111111111111111ULL;
    state->K2 = 0x2222222222222222ULL;
    state->K3 = 0x3333333333333333ULL;
    state->K4 = 0x4444444444444444ULL;
    state->keyloader = 1;
    state->payload_keyid = 7;
    state->payload_keyidR = 8;
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;

    struct AesKeyPayload {
        uint64_t K1, K2, K3, K4;
    } p = {
        0x20029736A5D91042ULL,
        0xC923EB0697484433ULL,
        0x005EFC58A1905195ULL,
        0xE28E9C7836AA2DB8ULL,
    };

    dsd_app_command_submit(DSD_APP_CMD_KEY_AES_SET, &p, sizeof p);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_u64_eq("UI AES A1 slot 0", state->A1[0], p.K1);
    rc |= expect_u64_eq("UI AES A2 slot 0", state->A2[0], p.K2);
    rc |= expect_u64_eq("UI AES A3 slot 0", state->A3[0], p.K3);
    rc |= expect_u64_eq("UI AES A4 slot 0", state->A4[0], p.K4);
    rc |= expect_u64_eq("UI AES A1 slot 1", state->A1[1], p.K1);
    rc |= expect_u64_eq("UI AES A2 slot 1", state->A2[1], p.K2);
    rc |= expect_u64_eq("UI AES A3 slot 1", state->A3[1], p.K3);
    rc |= expect_u64_eq("UI AES A4 slot 1", state->A4[1], p.K4);
    rc |= expect_int_eq("UI AES loaded slot 0", state->aes_key_loaded[0], 1);
    rc |= expect_int_eq("UI AES loaded slot 1", state->aes_key_loaded[1], 1);
    rc |= expect_int_eq("UI AES segment count slot 0", (int)state->aes_key_segments[0], 4);
    rc |= expect_int_eq("UI AES segment count slot 1", (int)state->aes_key_segments[1], 4);
    rc |= expect_u64_eq("UI AES clears H", state->H, 0ULL);
    rc |= expect_u64_eq("UI AES clears K1", state->K1, 0ULL);
    rc |= expect_u64_eq("UI AES clears K2", state->K2, 0ULL);
    rc |= expect_u64_eq("UI AES clears K3", state->K3, 0ULL);
    rc |= expect_u64_eq("UI AES clears K4", state->K4, 0ULL);
    rc |= expect_int_eq("UI AES clears Hytera segment count", (int)state->hytera_key_segments, 0);
    rc |= expect_int_eq("UI AES disables keyloader", state->keyloader, 0);
    rc |= expect_int_eq("UI AES clears slot 0 payload key ID", state->payload_keyid, 0);
    rc |= expect_int_eq("UI AES clears slot 1 payload key ID", state->payload_keyidR, 0);
    rc |= expect_int_eq("UI AES leaves encrypted left muted", opts->dmr_mute_encL, 1);
    rc |= expect_int_eq("UI AES leaves encrypted right muted", opts->dmr_mute_encR, 1);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_aes_key_command_handles_zero_and_short_payloads(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    state->A1[0] = 0x1111ULL;
    state->aes_key_loaded[0] = 1;
    state->aes_key_segments[0] = 2U;
    state->H = 0x1234ULL;
    state->K1 = 0x5678ULL;
    state->hytera_key_segments = 1U;
    state->keyloader = 1;
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;

    uint64_t short_payload[3] = {0x10ULL, 0x20ULL, 0x30ULL};
    dsd_app_command_submit(DSD_APP_CMD_KEY_AES_SET, short_payload, sizeof short_payload);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("short AES key command is drained", applied, 1);
    rc |= expect_u64_eq("short AES preserves A1", state->A1[0], 0x1111ULL);
    rc |= expect_int_eq("short AES preserves loaded flag", state->aes_key_loaded[0], 1);
    rc |= expect_int_eq("short AES preserves segment count", (int)state->aes_key_segments[0], 2);
    rc |= expect_int_eq("short AES preserves keyloader", state->keyloader, 1);
    rc |= expect_int_eq("short AES preserves encrypted mute", opts->dmr_mute_encL, 1);

    struct AesKeyPayload {
        uint64_t K1, K2, K3, K4;
    } zero = {0ULL, 0ULL, 0ULL, 0ULL};

    dsd_app_command_submit(DSD_APP_CMD_KEY_AES_SET, &zero, sizeof zero);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("zero AES key command is drained", applied, 1);
    rc |= expect_u64_eq("zero AES clears A1 slot 0", state->A1[0], 0ULL);
    rc |= expect_u64_eq("zero AES clears A4 slot 1", state->A4[1], 0ULL);
    rc |= expect_int_eq("zero AES remains supplied in slot 0", state->aes_key_loaded[0], 1);
    rc |= expect_int_eq("zero AES remains supplied in slot 1", state->aes_key_loaded[1], 1);
    rc |= expect_int_eq("zero AES records full segment width slot 0", (int)state->aes_key_segments[0], 4);
    rc |= expect_int_eq("zero AES records full segment width slot 1", (int)state->aes_key_segments[1], 4);
    rc |= expect_u64_eq("zero AES clears Hytera H", state->H, 0ULL);
    rc |= expect_u64_eq("zero AES clears Hytera K1", state->K1, 0ULL);
    rc |= expect_int_eq("zero AES clears Hytera segment count", (int)state->hytera_key_segments, 0);
    rc |= expect_int_eq("zero AES clears keyloader", state->keyloader, 0);
    rc |= expect_int_eq("zero AES leaves encrypted left muted", opts->dmr_mute_encL, 1);
    rc |= expect_int_eq("zero AES leaves encrypted right muted", opts->dmr_mute_encR, 1);

    free_test_runtime(&runtime);
    return rc;
}

/* The segments of the working Hytera key, as the terminal's key status reads them. */
static unsigned int
working_hytera_segments(const dsd_state* state) {
    ui_dmr_key key;
    ui_dmr_key_working(state, &key);
    const unsigned int count = ui_dmr_key_hytera_segment_count(&key);
    ui_dmr_key_clear(&key);
    return count;
}

static int
test_ui_hytera_status_counts_k_fields_only(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_state* state = runtime.state;

    state->H = 0x2345ULL;
    state->aes_key_segments[0] = 4U;
    state->aes_key_segments[1] = 2U;

    int rc = 0;
    rc |= expect_int_eq("UI Hytera status ignores H-only stale AES metadata", (int)working_hytera_segments(state), 0);

    state->K1 = 0x0123456789ULL;
    rc |= expect_int_eq("UI Hytera BP status ignores stale AES metadata", (int)working_hytera_segments(state), 1);

    state->hytera_key_segments = 2U;
    rc |= expect_int_eq("UI Hytera 128-bit status preserves zero K2", (int)working_hytera_segments(state), 2);
    state->hytera_key_segments = 0U;

    state->K2 = 0x1122334455667788ULL;
    rc |= expect_int_eq("UI Hytera 128-bit status counts K fields", (int)working_hytera_segments(state), 2);

    state->K2 = 0ULL;
    state->K4 = 0x8877665544332211ULL;
    rc |= expect_int_eq("UI Hytera 256-bit status counts upper K fields", (int)working_hytera_segments(state), 4);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_hytera_key_command_records_segment_variants(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    struct HyteraKeyPayload {
        uint64_t H, K1, K2, K3, K4;
    } p = {0ULL, 0ULL, 0ULL, 0ULL, 0ULL};

    state->hytera_key_segments = 4U;
    state->keyloader = 1;
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;
    dsd_app_command_submit(DSD_APP_CMD_KEY_HYTERA_SET, &p, sizeof p);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("zero Hytera command is drained", applied, 1);
    rc |= expect_int_eq("zero Hytera remains a supplied legacy segment", (int)state->hytera_key_segments, 1);
    rc |= expect_int_eq("zero Hytera clears keyloader", state->keyloader, 0);
    rc |= expect_int_eq("zero Hytera leaves encrypted left muted", opts->dmr_mute_encL, 1);
    rc |= expect_int_eq("zero Hytera leaves encrypted right muted", opts->dmr_mute_encR, 1);

    p.H = 0x10ULL;
    p.K1 = 0x11ULL;
    p.K2 = 0x22ULL;
    state->hytera_key_segments = 0U;
    dsd_app_command_submit(DSD_APP_CMD_KEY_HYTERA_SET, &p, sizeof p);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("two-segment Hytera command is drained", applied, 1);
    rc |= expect_int_eq("two-segment Hytera records segment count", (int)state->hytera_key_segments, 2);
    rc |= expect_u64_eq("two-segment Hytera stores K2", state->K2, p.K2);

    p.K3 = 0x33ULL;
    p.K4 = 0ULL;
    dsd_app_command_submit(DSD_APP_CMD_KEY_HYTERA_SET, &p, sizeof p);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("upper-segment Hytera command is drained", applied, 1);
    rc |= expect_int_eq("upper-segment Hytera records four segments", (int)state->hytera_key_segments, 4);
    rc |= expect_u64_eq("upper-segment Hytera stores K3", state->K3, p.K3);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_hytera_key_command_preserves_aes_metadata(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    state->A1[0] = 0x20029736A5D91042ULL;
    state->A2[0] = 0xC923EB0697484433ULL;
    state->A3[0] = 0x005EFC58A1905195ULL;
    state->A4[0] = 0xE28E9C7836AA2DB8ULL;
    state->A1[1] = 0x361097A53A529002ULL;
    state->A2[1] = 0x3344489706EB23C9ULL;
    state->A3[1] = 0x955190A158FC5E00ULL;
    state->A4[1] = 0xB82DAA36789C8EE2ULL;
    state->aes_key_loaded[0] = 1;
    state->aes_key_loaded[1] = 1;
    state->aes_key_segments[0] = 4U;
    state->aes_key_segments[1] = 4U;

    uint8_t expected_aes_key[32];
    for (size_t i = 0U; i < sizeof expected_aes_key; i++) {
        state->aes_key[i] = (uint8_t)(i + 1U);
        expected_aes_key[i] = state->aes_key[i];
    }

    struct HyteraKeyPayload {
        uint64_t H, K1, K2, K3, K4;
    } p = {
        0x0123456789ULL, 0x0123456789ULL, 0ULL, 0ULL, 0ULL,
    };

    dsd_app_command_submit(DSD_APP_CMD_KEY_HYTERA_SET, &p, sizeof p);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_u64_eq("UI Hytera command sets H", state->H, p.H);
    rc |= expect_u64_eq("UI Hytera command sets K1", state->K1, p.K1);
    rc |= expect_u64_eq("UI Hytera command sets K2", state->K2, p.K2);
    rc |= expect_u64_eq("UI Hytera command sets K3", state->K3, p.K3);
    rc |= expect_u64_eq("UI Hytera command sets K4", state->K4, p.K4);
    rc |= expect_int_eq("UI Hytera command records BP segment count", (int)state->hytera_key_segments, 1);
    rc |= expect_int_eq("UI Hytera preserves AES loaded slot 0", state->aes_key_loaded[0], 1);
    rc |= expect_int_eq("UI Hytera preserves AES loaded slot 1", state->aes_key_loaded[1], 1);
    rc |= expect_int_eq("UI Hytera preserves AES segment count slot 0", (int)state->aes_key_segments[0], 4);
    rc |= expect_int_eq("UI Hytera preserves AES segment count slot 1", (int)state->aes_key_segments[1], 4);
    rc |= expect_u64_eq("UI Hytera preserves AES A1 slot 0", state->A1[0], 0x20029736A5D91042ULL);
    rc |= expect_u64_eq("UI Hytera preserves AES A2 slot 0", state->A2[0], 0xC923EB0697484433ULL);
    rc |= expect_u64_eq("UI Hytera preserves AES A3 slot 0", state->A3[0], 0x005EFC58A1905195ULL);
    rc |= expect_u64_eq("UI Hytera preserves AES A4 slot 0", state->A4[0], 0xE28E9C7836AA2DB8ULL);
    rc |= expect_u64_eq("UI Hytera preserves AES A1 slot 1", state->A1[1], 0x361097A53A529002ULL);
    rc |= expect_u64_eq("UI Hytera preserves AES A2 slot 1", state->A2[1], 0x3344489706EB23C9ULL);
    rc |= expect_u64_eq("UI Hytera preserves AES A3 slot 1", state->A3[1], 0x955190A158FC5E00ULL);
    rc |= expect_u64_eq("UI Hytera preserves AES A4 slot 1", state->A4[1], 0xB82DAA36789C8EE2ULL);
    rc |= expect_true("UI Hytera preserves AES key bytes",
                      memcmp(state->aes_key, expected_aes_key, sizeof expected_aes_key) == 0);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_basic_key_commands_reset_payload_mute_state(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    state->K = 0x12345678U;
    state->keyloader = 1;
    state->payload_keyid = 77;
    state->payload_keyidR = 88;
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;

    uint8_t short_key = 0xFEU;
    dsd_app_command_submit(DSD_APP_CMD_KEY_BASIC_SET, &short_key, sizeof short_key);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("short basic key command is drained", applied, 1);
    rc |= expect_int_eq("short basic key preserves K", (int)state->K, 0x12345678);
    rc |= expect_int_eq("short basic key preserves keyloader", state->keyloader, 1);
    rc |= expect_int_eq("short basic key preserves left mute", opts->dmr_mute_encL, 1);
    rc |= expect_int_eq("short basic key preserves right mute", opts->dmr_mute_encR, 1);

    uint32_t basic = 0xA5A55A5AU;
    dsd_app_command_submit(DSD_APP_CMD_KEY_BASIC_SET, &basic, sizeof basic);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("basic key command is drained", applied, 1);
    rc |= expect_int_eq("basic key command sets K", (int)state->K, (int)basic);
    rc |= expect_int_eq("basic key clears keyloader", state->keyloader, 0);
    rc |= expect_int_eq("basic key clears left payload key ID", state->payload_keyid, 0);
    rc |= expect_int_eq("basic key clears right payload key ID", state->payload_keyidR, 0);
    rc |= expect_int_eq("basic key leaves encrypted left muted", opts->dmr_mute_encL, 1);
    rc |= expect_int_eq("basic key leaves encrypted right muted", opts->dmr_mute_encR, 1);

    state->keyloader = 1;
    state->payload_keyid = 9;
    state->payload_keyidR = 10;
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;

    uint32_t scrambler = 0x0001C0DEU;
    dsd_app_command_submit(DSD_APP_CMD_KEY_SCRAMBLER_SET, &scrambler, sizeof scrambler);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("scrambler key command is drained", applied, 1);
    rc |= expect_int_eq("scrambler key command sets R", (int)state->R, (int)scrambler);
    rc |= expect_int_eq("scrambler key clears keyloader", state->keyloader, 0);
    rc |= expect_int_eq("scrambler key leaves encrypted left muted", opts->dmr_mute_encL, 1);
    rc |= expect_int_eq("scrambler key leaves encrypted right muted", opts->dmr_mute_encR, 1);

    DSD_MEMSET(state->static_ks_bits, 0, sizeof state->static_ks_bits);
    state->ken_sc = 0;
    dsd_app_command_submit(DSD_APP_CMD_KEY_KEN_SCR_SET, "1", sizeof "1");
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("Kenwood stream key command is drained", applied, 1);
    rc |= expect_int_eq("Kenwood stream key enables forced scrambler", state->ken_sc, 1);
    rc |=
        expect_int_eq("Kenwood stream key seeds slot 0 bits", static_bits_to_u16(state->static_ks_bits[0]) >> 8U, 0x80);
    rc |=
        expect_int_eq("Kenwood stream key seeds slot 1 bits", static_bits_to_u16(state->static_ks_bits[1]) >> 8U, 0x80);

    DSD_MEMSET(state->static_ks_bits, 0, sizeof state->static_ks_bits);
    state->any_bp = 0;
    dsd_app_command_submit(DSD_APP_CMD_KEY_ANYTONE_BP_SET, "2345", sizeof "2345");
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("Anytone BP stream key command is drained", applied, 1);
    rc |= expect_int_eq("Anytone BP stream key enables forced mode", state->any_bp, 1);
    rc |= expect_int_eq("Anytone BP stream key permutes slot 0 bits", static_bits_to_u16(state->static_ks_bits[0]),
                        0xDBBD);
    rc |= expect_int_eq("Anytone BP stream key permutes slot 1 bits", static_bits_to_u16(state->static_ks_bits[1]),
                        0xDBBD);

    state->keyloader = 1;
    state->payload_keyid = 11;
    state->payload_keyidR = 12;
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;

    uint64_t rc4des = 0x0123456789ABCDEFULL;
    dsd_app_command_submit(DSD_APP_CMD_KEY_RC4DES_SET, &rc4des, sizeof rc4des);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("RC4/DES key command is drained", applied, 1);
    rc |= expect_u64_eq("RC4/DES key command sets R", state->R, rc4des);
    rc |= expect_u64_eq("RC4/DES key command sets RR", state->RR, rc4des);
    rc |= expect_int_eq("RC4/DES key clears keyloader", state->keyloader, 0);
    rc |= expect_int_eq("RC4/DES key clears left payload key ID", state->payload_keyid, 0);
    rc |= expect_int_eq("RC4/DES key clears right payload key ID", state->payload_keyidR, 0);
    rc |= expect_int_eq("RC4/DES key leaves encrypted left muted", opts->dmr_mute_encL, 1);
    rc |= expect_int_eq("RC4/DES key leaves encrypted right muted", opts->dmr_mute_encR, 1);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_m17_user_data_command_truncates_to_state_buffer(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_state* state = runtime.state;

    DSD_SNPRINTF(state->m17dat, sizeof state->m17dat, "%s", "stale");
    char payload[128];
    DSD_MEMSET(payload, 'M', sizeof payload);

    dsd_app_command_submit(DSD_APP_CMD_M17_USER_DATA_SET, payload, sizeof payload);
    int applied = dsd_app_drain_cmds(runtime.opts, state);

    int rc = 0;
    rc |= expect_int_eq("M17 user data command is drained", applied, 1);
    rc |= expect_int_eq("M17 user data is field bounded", (int)strlen(state->m17dat), (int)sizeof(state->m17dat) - 1);
    rc |= expect_true("M17 user data preserves copied payload prefix",
                      strspn(state->m17dat, "M") == strlen(state->m17dat));
    rc |= expect_int_eq("M17 user data is NUL terminated", state->m17dat[sizeof(state->m17dat) - 1], '\0');

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_runtime_toggle_commands_dispatch_through_queue(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->dmr_le = 0;
    opts->unmute_encrypted_p25 = 0;
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 0;
    opts->inverted_x2tdma = 0;
    opts->inverted_dmr = 1;
    opts->inverted_dpmr = 0;
    opts->inverted_m17 = 1;

    dsd_app_command_submit(DSD_APP_CMD_DMR_LE_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_ALL_MUTES_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_INV_X2_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_INV_DMR_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_INV_DPMR_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_INV_M17_TOGGLE, NULL, 0);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("runtime toggle drain count", applied, 6);
    rc |= expect_int_eq("DMR LE toggled through queue", opts->dmr_le, 1);
    rc |= expect_int_eq("P25 encrypted unmute toggled through queue", opts->unmute_encrypted_p25, 1);
    rc |= expect_int_eq("DMR left mute toggled through queue", opts->dmr_mute_encL, 0);
    rc |= expect_int_eq("DMR right mute toggled through queue", opts->dmr_mute_encR, 1);
    rc |= expect_int_eq("X2 inversion toggled through queue", opts->inverted_x2tdma, 1);
    rc |= expect_int_eq("DMR inversion toggled through queue", opts->inverted_dmr, 0);
    rc |= expect_int_eq("dPMR inversion toggled through queue", opts->inverted_dpmr, 1);
    rc |= expect_int_eq("M17 inversion toggled through queue", opts->inverted_m17, 0);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_toggle_commands_dispatch_through_queue(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->aggressive_framesync = 0;
    opts->p25_lcw_retune = 1;
    opts->p25_prefer_candidates = 0;
    opts->reverse_mute = 1;
    opts->use_lpf = 0;
    opts->use_hpf = 1;
    opts->use_pbf = 0;
    opts->use_hpf_d = 1;
    opts->payload = 0;

    dsd_app_command_submit(DSD_APP_CMD_AGGR_SYNC_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_LCW_RETUNE_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_P25_CC_CAND_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_REVERSE_MUTE_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_LPF_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_HPF_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_PBF_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_HPF_D_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_PAYLOAD_TOGGLE, NULL, 0);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("toggle drain count", applied, 9);
    rc |= expect_int_eq("aggressive sync toggled through queue", opts->aggressive_framesync, 1);
    rc |= expect_int_eq("LCW retune toggled through queue", opts->p25_lcw_retune, 0);
    rc |= expect_int_eq("P25 CC candidates toggled through queue", opts->p25_prefer_candidates, 1);
    rc |= expect_int_eq("reverse mute toggled through queue", opts->reverse_mute, 0);
    rc |= expect_int_eq("LPF toggled through queue", opts->use_lpf, 1);
    rc |= expect_int_eq("HPF toggled through queue", opts->use_hpf, 0);
    rc |= expect_int_eq("PBF toggled through queue", opts->use_pbf, 1);
    rc |= expect_int_eq("HPF-D toggled through queue", opts->use_hpf_d, 0);
    rc |= expect_int_eq("payload display toggled through queue", opts->payload, 1);

    free_test_runtime(&runtime);
    return rc;
}

#ifdef USE_RADIO
static int
test_ui_dsp_op_commands_dispatch_through_queue(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = 0;

    rtl_stream_toggle_cqpsk(0);
    dsd_app_dsp_payload dsp = {.op = DSD_APP_DSP_OP_TOGGLE_CQ};
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    int applied = dsd_app_drain_cmds(opts, state);
    int cq = 0;
    rtl_stream_get_cqpsk_status(&cq, NULL);
    rc |= expect_int_eq("DSP CQPSK toggle command drains", applied, 1);
    rc |= expect_int_eq("DSP CQPSK toggle enables mode", cq, 1);

    rtl_stream_toggle_iq_balance(0);
    (void)dsd_test_unsetenv("DSD_NEO_IQ_BALANCE");
    dsp.op = DSD_APP_DSP_OP_TOGGLE_IQBAL;
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("DSP IQ balance command drains", applied, 1);
    rc |= expect_int_eq("DSP IQ balance toggles on", rtl_stream_get_iq_balance(), 1);
    char env_text[8];
    const char* iq_balance = dsd_env_read("DSD_NEO_IQ_BALANCE", env_text, sizeof env_text);
    rc |= expect_true("DSP IQ balance publishes env", iq_balance != NULL && strcmp(iq_balance, "1") == 0);

    rtl_stream_set_iq_dc(0, 4);
    int dc_shift = 0;
    (void)rtl_stream_get_iq_dc(&dc_shift);
    int dc_shift_before_toggle = dc_shift;
    (void)dsd_test_unsetenv("DSD_NEO_IQ_DC_BLOCK");
    dsp.op = DSD_APP_DSP_OP_IQ_DC_TOGGLE;
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("DSP IQ DC command drains", applied, 1);
    rc |= expect_int_eq("DSP IQ DC toggles on", rtl_stream_get_iq_dc(&dc_shift), 1);
    rc |= expect_int_eq("DSP IQ DC toggle preserves shift", dc_shift, dc_shift_before_toggle);
    const char* iq_dc = dsd_env_read("DSD_NEO_IQ_DC_BLOCK", env_text, sizeof env_text);
    rc |= expect_true("DSP IQ DC publishes env", iq_dc != NULL && strcmp(iq_dc, "1") == 0);

    dsp.op = DSD_APP_DSP_OP_IQ_DC_K_DELTA;
    dsp.a = 3;
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    applied = dsd_app_drain_cmds(opts, state);
    (void)rtl_stream_get_iq_dc(&dc_shift);
    rc |= expect_int_eq("DSP IQ DC shift command drains", applied, 1);
    rc |= expect_int_eq("DSP IQ DC shift applies delta", dc_shift, dc_shift_before_toggle + 3);
    /* Any int32 delta clamps to the shift's range without overflowing on the way (the control API can send one). */
    dsp.a = INT32_MAX;
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    (void)dsd_app_drain_cmds(opts, state);
    (void)rtl_stream_get_iq_dc(&dc_shift);
    rc |= expect_int_eq("DSP IQ DC shift INT32_MAX clamps high", dc_shift, 15);
    dsp.a = INT32_MIN;
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    (void)dsd_app_drain_cmds(opts, state);
    (void)rtl_stream_get_iq_dc(&dc_shift);
    rc |= expect_int_eq("DSP IQ DC shift INT32_MIN clamps low", dc_shift, 6);

    rtl_stream_set_ted_gain(0.1f);
    dsp.op = DSD_APP_DSP_OP_TED_GAIN_SET;
    dsp.a = 999;
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("DSP TED gain command drains", applied, 1);
    rc |= expect_float_near("DSP TED gain command clamps high", rtl_stream_get_ted_gain(), 0.5f, 0.0001f);

    rtl_stream_set_tuner_autogain(0);
    dsp.op = DSD_APP_DSP_OP_TUNER_AUTOGAIN_TOGGLE;
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, &dsp, sizeof dsp);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("DSP tuner autogain command drains", applied, 1);
    rc |= expect_int_eq("DSP tuner autogain toggles on", rtl_stream_get_tuner_autogain(), 1);

    rtl_stream_toggle_iq_balance(1);
    uint8_t short_payload[1] = {0U};
    dsd_app_command_submit(DSD_APP_CMD_DSP_OP, short_payload, sizeof short_payload);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("short DSP command still drains", applied, 1);
    rc |= expect_int_eq("short DSP command preserves IQ balance", rtl_stream_get_iq_balance(), 1);

    (void)dsd_test_unsetenv("DSD_NEO_IQ_BALANCE");
    (void)dsd_test_unsetenv("DSD_NEO_IQ_DC_BLOCK");
    free_test_runtime(&runtime);
    return rc;
}
#endif

static int
test_ui_slot_and_display_commands_update_state(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    for (int i = 0; i < 100; ++i) {
        state->audio_out_float_buf[i] = 1.0f;
        state->audio_out_buf[i] = 123;
        state->audio_out_float_bufR[i] = 2.0f;
        state->audio_out_bufR[i] = 456;
    }
    state->audio_out_idx = 77;
    state->audio_out_idx2 = 88;
    state->audio_out_idxR = 55;
    state->audio_out_idx2R = 66;
    opts->slot1_on = 1;
    opts->slot2_on = 1;
    opts->slot_preference = 0;

    dsd_app_command_submit(DSD_APP_CMD_SLOT1_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_SLOT2_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_SLOT_PREF_CYCLE, NULL, 0);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("slot command drain count", applied, 3);
    rc |= expect_int_eq("slot1 toggled off", opts->slot1_on, 0);
    rc |= expect_int_eq("slot2 toggled off", opts->slot2_on, 0);
    rc |= expect_int_eq("slot preference cycles after slot toggles", opts->slot_preference, 1);
    rc |= expect_true("slot1 float cursor moves to flushed tail",
                      state->audio_out_float_buf_p == state->audio_out_float_buf + 100);
    rc |= expect_true("slot1 pcm cursor moves to flushed tail", state->audio_out_buf_p == state->audio_out_buf + 100);
    rc |= expect_true("slot2 float cursor moves to flushed tail",
                      state->audio_out_float_buf_pR == state->audio_out_float_bufR + 100);
    rc |= expect_true("slot2 pcm cursor moves to flushed tail", state->audio_out_buf_pR == state->audio_out_bufR + 100);
    rc |= expect_int_eq("slot1 float index reset", state->audio_out_idx2, 0);
    rc |= expect_int_eq("slot1 pcm index reset", state->audio_out_idx, 0);
    rc |= expect_int_eq("slot2 float index reset", state->audio_out_idx2R, 0);
    rc |= expect_int_eq("slot2 pcm index reset", state->audio_out_idxR, 0);
    rc |= expect_true("slot1 audio buffer cleared",
                      state->audio_out_float_buf[0] == 0.0f && state->audio_out_buf[0] == 0);
    rc |= expect_true("slot2 audio buffer cleared",
                      state->audio_out_float_bufR[0] == 0.0f && state->audio_out_bufR[0] == 0);

    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->frontend_display.constellation = 0;
    dsd_app_command_submit(DSD_APP_CMD_CONST_TOGGLE, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("non-RTL constellation command drains", applied, 1);
    rc |= expect_int_eq("non-RTL constellation remains disabled", opts->frontend_display.constellation, 0);

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->mod_qpsk = 1;
    opts->frontend_display.const_gate_qpsk = 0.80f;
    opts->frontend_display.eye_view = 0;
    opts->frontend_terminal_display.eye_unicode = 0;
    opts->frontend_terminal_display.eye_color = 0;
    opts->frontend_display.fsk_hist_view = 0;
    opts->frontend_display.spectrum_view = 0;
    float delta = 0.25f;
    dsd_app_command_submit(DSD_APP_CMD_CONST_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_CONST_NORM_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_CONST_GATE_DELTA, &delta, sizeof delta);
    dsd_app_command_submit(DSD_APP_CMD_EYE_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_FSK_HIST_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_SPECTRUM_TOGGLE, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);

    rc |= expect_int_eq("RTL display command drain count", applied, 6);
    rc |= expect_int_eq("RTL constellation toggled on", opts->frontend_display.constellation, 1);
    rc |= expect_int_eq("constellation normalization toggled", opts->frontend_display.const_norm_mode, 1);
    rc |= expect_true("constellation gate clamps high", fabsf(opts->frontend_display.const_gate_qpsk - 0.90f) <= 1e-6f);
    rc |= expect_int_eq("eye view toggled on", opts->frontend_display.eye_view, 1);
    rc |= expect_int_eq("FSK histogram toggled on", opts->frontend_display.fsk_hist_view, 1);
    rc |= expect_int_eq("spectrum view toggled on", opts->frontend_display.spectrum_view, 1);

#ifdef USE_RADIO
    (void)rtl_stream_spectrum_set_size(128);
#endif
    int32_t spectrum_delta = 70;
    dsd_app_command_submit(DSD_APP_CMD_SPEC_SIZE_DELTA, &spectrum_delta, sizeof spectrum_delta);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("spectrum size command drains", applied, 1);
#ifdef USE_RADIO
    rc |= expect_int_eq("spectrum size delta rounds to next power of two", rtl_stream_spectrum_get_size(), 256);
    /* Any int32 delta clamps without overflowing on the way (the control API sends what its client asked for). */
    spectrum_delta = INT32_MAX;
    dsd_app_command_submit(DSD_APP_CMD_SPEC_SIZE_DELTA, &spectrum_delta, sizeof spectrum_delta);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("spectrum size delta INT32_MAX clamps high", rtl_stream_spectrum_get_size(), 1024);
    spectrum_delta = INT32_MIN;
    dsd_app_command_submit(DSD_APP_CMD_SPEC_SIZE_DELTA, &spectrum_delta, sizeof spectrum_delta);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("spectrum size delta INT32_MIN clamps low", rtl_stream_spectrum_get_size(), 64);
#else
    rc |= expect_int_eq("spectrum size command keeps spectrum enabled without radio",
                        opts->frontend_display.spectrum_view, 1);
#endif

    dsd_app_command_submit(DSD_APP_CMD_EYE_UNICODE_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_EYE_COLOR_TOGGLE, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("eye format command drain count", applied, 2);
    rc |= expect_int_eq("eye unicode toggled on", opts->frontend_terminal_display.eye_unicode, 1);
    rc |= expect_int_eq("eye color toggled on", opts->frontend_terminal_display.eye_color, 1);

#ifdef USE_RADIO
    (void)rtl_stream_spectrum_set_size(64);
#endif
    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_protocol_reset_and_mode_toggles(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->dmr_dmrla_is_set = 1;
    opts->dmr_dmrla_n = 9;
    state->dmr_rest_channel = 4;
    state->dmr_mfid = 0x68;
    DSD_SNPRINTF(state->dmr_branding, sizeof state->dmr_branding, "%s", "brand");
    DSD_SNPRINTF(state->nxdn_location_category, sizeof state->nxdn_location_category, "%s", "cat");
    state->nxdn_last_ran = 5;
    state->nxdn_ran = 6;
    // A DFA site latched as this site, its channel access parameters, a row computed from them and one an import set.
    dsd_nxdn_site_latch(state, (2U << 12) | 0x21U);
    dsd_nxdn_ca_apply(state, (2U << 12) | 0x21U, 1U, 4U, 3U);
    dsd_nxdn_dfa_learn(state, 10U, 750031250L);
    dsd_state_set_trunk_chan_freq(state, 5U, 155500000L);
    state->nxdn_bw = 12;

    opts->m17encoder = 1;
    state->m17encoder_tx = 1;
    state->m17encoder_eot = 0;
    opts->frame_provoice = 1;
    state->esk_mask = 0;
    state->ea_mode = 0;
    state->edacs_site_id = 3;
    state->edacs_lcn_count = 5;
    state->edacs_cc_lcn = 2;
    state->edacs_tuned_lcn = 6;
    state->p25_cc_freq = 851000000;
    state->trunk_cc_freq = 852000000;
    opts->trunk_is_tuned = 1;
    dsd_call_observation provoice_call = {0};
    provoice_call.protocol = DSD_SYNC_PROVOICE_POS;
    provoice_call.slot = 0U;
    provoice_call.kind = DSD_CALL_KIND_GROUP_VOICE;
    provoice_call.ota_target_id = 123U;
    provoice_call.policy_target_id = 123U;
    provoice_call.ota_source_id = 456U;
    provoice_call.channel = 4U;
    provoice_call.frequency_hz = 853000000;
    int rc = 0;
    rc |= expect_int_eq("seed ProVoice canonical call",
                        dsd_call_state_observe(state, &provoice_call, DSD_CALL_BOUNDARY_BEGIN), 1);

    dsd_app_command_submit(DSD_APP_CMD_DMR_RESET, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_M17_TX_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_PROVOICE_ESK_TOGGLE, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_PROVOICE_MODE_TOGGLE, NULL, 0);
    int applied = dsd_app_drain_cmds(opts, state);

    rc |= expect_int_eq("protocol reset command drain count", applied, 4);
    rc |= expect_int_eq("DMR rest channel reset", state->dmr_rest_channel, -1);
    rc |= expect_int_eq("DMR MFID reset", state->dmr_mfid, -1);
    rc |= expect_true("DMR branding reset", state->dmr_branding[0] == '\0');
    /* -D is the user's setting, not decoded state: a DMR reset keeps it. */
    rc |= expect_int_eq("DMR LA state kept", opts->dmr_dmrla_is_set, 1);
    rc |= expect_int_eq("DMR LA count kept", opts->dmr_dmrla_n, 9);
    rc |= expect_true("NXDN category reset", strcmp(state->nxdn_location_category, " ") == 0);
    rc |= expect_int_eq("NXDN last RAN reset", state->nxdn_last_ran, -1);
    rc |= expect_int_eq("NXDN RAN reset", state->nxdn_ran, 0);
    rc |= expect_int_eq("NXDN RCN reset", state->nxdn_rcn, 0);
    rc |= expect_int_eq("NXDN base reset", state->nxdn_base_freq, 0);
    rc |= expect_int_eq("NXDN step reset", state->nxdn_step, 0);
    rc |= expect_int_eq("NXDN bandwidth reset", state->nxdn_bw, 0);
    rc |= expect_int_eq("NXDN channel access parameters dropped", dsd_nxdn_ca_valid(state), 0);
    rc |= expect_int_eq("NXDN site forgotten", state->nxdn_site.known, 0);
    rc |= expect_true("NXDN DFA row dropped with its parameters", state->trunk_chan_map[10] == 0);
    rc |= expect_true("imported channel map row kept", state->trunk_chan_map[5] == 155500000L);
    rc |= expect_int_eq("M17 TX toggled off", state->m17encoder_tx, 0);
    rc |= expect_int_eq("M17 EOT marked", state->m17encoder_eot, 1);
    rc |= expect_int_eq("ProVoice ESK enabled", state->esk_mask, 0xA0);
    rc |= expect_int_eq("ProVoice EA mode toggled", state->ea_mode, 1);
    rc |= expect_int_eq("ProVoice site reset", state->edacs_site_id, 0);
    rc |= expect_int_eq("ProVoice tuned LCN reset", state->edacs_tuned_lcn, -1);
    rc |= expect_int_eq("ProVoice P25 CC reset", (int)state->p25_cc_freq, 0);
    rc |= expect_int_eq("ProVoice trunk CC reset", (int)state->trunk_cc_freq, 0);
    rc |= expect_int_eq("ProVoice tuned flag reset", opts->trunk_is_tuned, 0);
    dsd_call_snapshot ended_call = {0};
    rc |= expect_int_eq("ProVoice canonical call retained", dsd_call_state_get(state, 0U, &ended_call), 1);
    rc |= expect_int_eq("ProVoice canonical call ended", ended_call.phase, DSD_CALL_PHASE_ENDED);
    rc |= expect_true("ProVoice ended identity retained",
                      ended_call.ota_target_id == 123U && ended_call.ota_source_id == 456U);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_replay_and_stop_playback_manage_symbol_state(void) {
    char sym_path[DSD_TEST_PATH_MAX] = {0};
    int fd = dsd_test_mkstemp(sym_path, sizeof sym_path, "dsdneo_ui_replay_symbol");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: temp symbol replay file\n");
        return 1;
    }
    const uint8_t bytes[] = {0x01U, 0x02U, 0x03U};
    ssize_t nwritten = dsd_write(fd, bytes, sizeof bytes);
    (void)dsd_close(fd);
    if (nwritten != (ssize_t)sizeof bytes) {
        DSD_FPRINTF(stderr, "FAIL: write temp symbol replay file\n");
        (void)remove(sym_path);
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(sym_path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    DSD_SNPRINTF(opts->symbol_capture_last, sizeof opts->symbol_capture_last, "%s", sym_path);
    opts->audio_in_type = AUDIO_IN_PULSE;
    state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_SOFT;
    state->symbol_replay_header_checked = 1;
    state->symbol_replay_has_soft = 1;

    dsd_app_command_submit(DSD_APP_CMD_REPLAY_LAST, NULL, 0);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("replay last command drains", applied, 1);
    rc |= expect_int_eq("replay last switches to symbol bin", opts->audio_in_type, AUDIO_IN_SYMBOL_BIN);
    rc |= expect_true("replay last opens symbol file", opts->symbolfile != NULL);
    rc |= expect_int_eq("replay last resets format", state->symbol_replay_format, DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN);
    rc |= expect_int_eq("replay last clears header checked", state->symbol_replay_header_checked, 0);
    rc |= expect_int_eq("replay last clears soft flag", state->symbol_replay_has_soft, 0);

    /* Stop switches to the Pulse input whatever the output (issue #634). The host may have no capture device: either
       the switch ran and closed the replay, or it failed and the replay runs on. */
    opts->audio_out_type = 1;
    dsd_app_command_submit(DSD_APP_CMD_STOP_PLAYBACK, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("stop playback command drains", applied, 1);
    if (opts->audio_in_type == AUDIO_IN_PULSE) {
        rc |= expect_true("stop playback closes symbol file", opts->symbolfile == NULL);
    } else {
        rc |= expect_int_eq("failed stop keeps the replay", opts->audio_in_type, AUDIO_IN_SYMBOL_BIN);
        rc |= expect_true("failed stop keeps the symbol file", opts->symbolfile != NULL);
        rc |= expect_true("failed stop says so", strstr(state->ui_msg, "Failed: Stop replay") != NULL);
    }
    closeAudioInDevice(opts);

    free_test_runtime(&runtime);
    (void)remove(sym_path);
    return rc;
}

static int
test_ui_io_command_queue_applies_local_input_and_network_payloads(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    struct HostPortPayload {
        char host[256];
        int32_t port;
    };

    struct HostPortPayload tcp = {0};
    DSD_SNPRINTF(tcp.host, sizeof tcp.host, "%s", "example.invalid");
    tcp.port = 7355;
    reset_tcp_connect_audio_fake();
    dsd_app_command_submit(DSD_APP_CMD_TCP_CONNECT_AUDIO_CFG, &tcp, sizeof tcp);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("TCP command drain count", applied, 1);
    rc |= expect_int_eq("TCP command calls connector", g_tcp_connect_audio_calls, 1);
    rc |= expect_true("TCP command passes host", strcmp(g_last_tcp_connect_audio_host, "example.invalid") == 0);
    rc |= expect_int_eq("TCP command passes port", g_last_tcp_connect_audio_port, 7355);
    rc |= expect_int_eq("TCP command switches input type on success", opts->audio_in_type, AUDIO_IN_TCP);
    rc |= expect_true("TCP command stores host on success", strcmp(opts->tcp_hostname, "example.invalid") == 0);
    rc |= expect_true("TCP command writes success toast",
                      strstr(state->ui_msg, "Applied: TCP audio -> example.invalid:7355") != NULL);

    struct HostPortPayload tcp_fail = {0};
    DSD_SNPRINTF(tcp_fail.host, sizeof tcp_fail.host, "%s", "fail.invalid");
    tcp_fail.port = 1234;
    g_tcp_connect_audio_result = DSD_AUDIO_INPUT_KEPT;
    dsd_app_command_submit(DSD_APP_CMD_TCP_CONNECT_AUDIO_CFG, &tcp_fail, sizeof tcp_fail);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("TCP failure command drain count", applied, 1);
    rc |= expect_int_eq("TCP failure still calls connector", g_tcp_connect_audio_calls, 2);
    rc |=
        expect_true("TCP failure does not replace connected host", strcmp(opts->tcp_hostname, "example.invalid") == 0);
    rc |= expect_true("TCP failure writes failure toast",
                      strstr(state->ui_msg, "Failed: TCP audio -> fail.invalid:1234") != NULL);

    /* UDP binds now, through the real backend, on a loopback port nothing holds (issue #634). */
    dsd_net_audio_input_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof hooks);
    hooks.udp_start = udp_input_start;
    hooks.udp_stop = udp_input_stop;
    hooks.udp_read_sample = udp_input_read_sample;
    hooks.udp_read_sample_wait = udp_input_read_sample_wait;
    dsd_net_audio_input_hooks_set(&hooks);
    const int udp_port = free_loopback_udp_port();
    rc |= expect_true("a free loopback udp port", udp_port > 0);
    struct HostPortPayload udp = {0};
    udp.port = udp_port;
    dsd_app_command_submit(DSD_APP_CMD_UDP_INPUT_CFG, &udp, sizeof udp);
    applied = dsd_app_drain_cmds(opts, state);
    char udp_name[64];
    DSD_SNPRINTF(udp_name, sizeof udp_name, "udp:127.0.0.1:%d", udp_port);
    rc |= expect_int_eq("UDP input command drain count", applied, 1);
    rc |= expect_int_eq("UDP input switches input type", opts->audio_in_type, AUDIO_IN_UDP);
    rc |= expect_true("UDP input binds", opts->udp_in_ctx != NULL);
    rc |= expect_int_eq("UDP input stores port", opts->udp_in_portno, udp_port);
    rc |= expect_true("UDP input binds the loopback for an empty address",
                      strcmp(opts->udp_in_bindaddr, "127.0.0.1") == 0);
    rc |= expect_true("UDP input is named as a saved config reopens it", strcmp(opts->audio_in_dev, udp_name) == 0);
    rc |= expect_true("UDP input toast uses loopback fallback", strstr(state->ui_msg, udp_name + 4) != NULL);

    /* Files open by -i's rules, from a temporary directory; the last switch, to the default Pulse device, may find
       no capture device on the host, and then leaves the symbol stream running. */
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_cfg_local_inputs") != 0) {
        DSD_FPRINTF(stderr, "FAIL: local input temp directory\n");
        rc |= 1;
    } else {
        static const unsigned char k_raw[32] = {0};
        rc |= write_test_file("input.pcm", k_raw, sizeof k_raw);
        rc |= write_test_file("capture.sym", k_raw, sizeof k_raw);
        dsd_app_command_submit(DSD_APP_CMD_INPUT_WAV_SET, "input.pcm", sizeof "input.pcm");
        applied = dsd_app_drain_cmds(opts, state);
        rc |= expect_int_eq("headerless file opens", applied, 1);
        rc |= expect_int_eq("headerless file is PCM", opts->audio_in_type, AUDIO_IN_WAV);
        rc |= expect_true("headerless file stops the udp input", opts->udp_in_ctx == NULL);
        dsd_app_command_submit(DSD_APP_CMD_INPUT_SYM_STREAM_SET, "capture.sym", sizeof "capture.sym");
        dsd_app_command_submit(DSD_APP_CMD_INPUT_SET_PULSE, NULL, 0);
        applied = dsd_app_drain_cmds(opts, state);
        rc |= expect_int_eq("local input command drain count", applied, 2);
        if (opts->audio_in_type == AUDIO_IN_PULSE) {
            rc |= expect_true("Pulse input command names the default device", strcmp(opts->audio_in_dev, "pulse") == 0);
            rc |= expect_true("Pulse input command writes toast",
                              strstr(state->ui_msg, "Applied: Pulse input -> default device") != NULL);
        } else {
            rc |= expect_int_eq("a failed Pulse switch keeps the symbol stream", opts->audio_in_type,
                                AUDIO_IN_SYMBOL_FLT);
            rc |= expect_true("a failed Pulse switch says so", strstr(state->ui_msg, "Failed: Pulse input") != NULL);
        }
        closeAudioInDevice(opts);
        (void)remove("input.pcm");
        (void)remove("capture.sym");
        rc |= expect_int_eq("local input temp directory removed", dsd_test_temp_cwd_leave(&cwd), 0);
    }
    closeAudioInDevice(opts);
    dsd_net_audio_input_hooks_set(NULL);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_file_open_commands_report_service_results(void) {
    char static_path[DSD_TEST_PATH_MAX] = {0};
    char raw_path[DSD_TEST_PATH_MAX] = {0};
    char sym_out_path[DSD_TEST_PATH_MAX] = {0};
    char sym_in_path[DSD_TEST_PATH_MAX] = {0};
    if (create_removed_temp_path("dsdneo_queue_static_wav", static_path, sizeof static_path) != 0
        || create_removed_temp_path("dsdneo_queue_raw_wav", raw_path, sizeof raw_path) != 0
        || create_removed_temp_path("dsdneo_queue_symbol_out", sym_out_path, sizeof sym_out_path) != 0) {
        return 1;
    }

    int fd = dsd_test_mkstemp(sym_in_path, sizeof sym_in_path, "dsdneo_queue_symbol_in");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_mkstemp failed for symbol input\n");
        return 1;
    }
    (void)dsd_close(fd);
    FILE* sym_fp = dsd_fopen_private(sym_in_path, "wb");
    if (!sym_fp) {
        DSD_FPRINTF(stderr, "FAIL: fopen write failed for %s\n", sym_in_path);
        (void)remove(sym_in_path);
        return 1;
    }
    (void)fputs("01230123", sym_fp);
    fclose(sym_fp);

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(sym_in_path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = 0;

    dsd_app_command_submit(DSD_APP_CMD_WAV_STATIC_OPEN, static_path, strlen(static_path) + 1);
    int applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("static WAV command drains", applied, 1);
    rc |= expect_true("static WAV opens SNDFILE", opts->wav_out_f != NULL);
    rc |= expect_true("static WAV stores requested path", strcmp(opts->wav_out_file, static_path) == 0);
    rc |= expect_int_eq("static WAV sets mono/static flag", opts->static_wav_file, 1);
    rc |= expect_int_eq("static WAV clears stereo WAV mode", opts->dmr_stereo_wav, 0);
    rc |= expect_true("static WAV writes toast", strstr(state->ui_msg, "Static WAV output") != NULL);
    if (opts->wav_out_f) {
        sf_close(opts->wav_out_f);
        opts->wav_out_f = NULL;
    }

    dsd_app_command_submit(DSD_APP_CMD_WAV_RAW_OPEN, raw_path, strlen(raw_path) + 1);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("raw WAV command drains", applied, 1);
    rc |= expect_true("raw WAV opens SNDFILE", opts->wav_out_raw != NULL);
    rc |= expect_true("raw WAV stores requested path", strcmp(opts->wav_out_file_raw, raw_path) == 0);
    rc |= expect_true("raw WAV writes toast", strstr(state->ui_msg, "Raw WAV output") != NULL);
    if (opts->wav_out_raw) {
        sf_close(opts->wav_out_raw);
        opts->wav_out_raw = NULL;
    }

    dsd_app_command_submit(DSD_APP_CMD_SYMCAP_OPEN, sym_out_path, strlen(sym_out_path) + 1);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("symbol capture command drains", applied, 1);
    rc |= expect_true("symbol capture opens file", opts->symbol_out_f != NULL);
    rc |= expect_true("symbol capture stores requested path", strcmp(opts->symbol_out_file, sym_out_path) == 0);
    rc |= expect_true("symbol capture writes toast", strstr(state->ui_msg, "Symbol capture") != NULL);
    if (opts->symbol_out_f) {
        fclose(opts->symbol_out_f);
        opts->symbol_out_f = NULL;
    }

    state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_SOFT;
    state->symbol_replay_header_checked = 1;
    state->symbol_replay_has_soft = 1;
    opts->audio_in_type = AUDIO_IN_PULSE;
    dsd_app_command_submit(DSD_APP_CMD_SYMBOL_IN_OPEN, sym_in_path, strlen(sym_in_path) + 1);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("symbol input command drains", applied, 1);
    rc |= expect_true("symbol input opens file", opts->symbolfile != NULL);
    rc |= expect_int_eq("symbol input switches input type", opts->audio_in_type, AUDIO_IN_SYMBOL_BIN);
    rc |= expect_true("symbol input stores requested path", strcmp(opts->audio_in_dev, sym_in_path) == 0);
    rc |= expect_int_eq("symbol input resets replay format", state->symbol_replay_format,
                        DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN);
    rc |= expect_int_eq("symbol input clears header checked", state->symbol_replay_header_checked, 0);
    rc |= expect_int_eq("symbol input clears soft flag", state->symbol_replay_has_soft, 0);
    rc |= expect_true("symbol input writes toast", strstr(state->ui_msg, "Symbol input") != NULL);
    if (opts->symbolfile) {
        fclose(opts->symbolfile);
        opts->symbolfile = NULL;
    }

    free_test_runtime(&runtime);
    (void)remove(static_path);
    (void)remove(raw_path);
    (void)remove(sym_out_path);
    (void)remove(sym_in_path);
    return rc;
}

typedef struct {
    const char* dir;
    int found;
} dir_sweep;

static int
sweep_file_cb(const char* name, void* user) {
    dir_sweep* sweep = (dir_sweep*)user;
    char path[DSD_TEST_PATH_MAX];
    sweep->found++;
    if (dsd_test_path_join(path, sizeof path, sweep->dir, name) == 0) {
        (void)remove(path);
    }
    return 0;
}

/* Removes every file left in @p dir and returns how many there were, or -1 when it cannot be read. */
static int
remove_files_left_in(const char* dir) {
    dir_sweep sweep = {dir, 0};
    if (dsd_dir_list(dir, sweep_file_cb, &sweep) != 0) {
        return -1;
    }
    return sweep.found;
}

static int
test_ui_file_capture_commands_manage_handles(void) {
    char wav_dir[DSD_TEST_PATH_MAX] = {0};
    char sym_path[DSD_TEST_PATH_MAX] = {0};
    if (!dsd_test_mkdtemp(wav_dir, sizeof wav_dir, "dsdneo_queue_wav_dir")) {
        DSD_FPRINTF(stderr, "FAIL: temp capture path setup failed\n");
        return 1;
    }
    if (create_removed_temp_path("dsdneo_queue_sym_stop", sym_path, sizeof sym_path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: temp capture path setup failed\n");
        (void)dsd_test_rmdir(wav_dir);
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)dsd_test_rmdir(wav_dir);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = 0;

    DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", wav_dir);
    dsd_app_command_submit(DSD_APP_CMD_WAV_START, NULL, 0);
    dsd_app_command_submit(DSD_APP_CMD_WAV_START, NULL, 0);
    int applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("duplicate WAV start commands drain", applied, 2);
    rc |= expect_true("WAV start opens left handle", opts->wav_out_f != NULL);
    rc |= expect_true("WAV start opens right handle", opts->wav_out_fR != NULL);
    rc |= expect_int_eq("WAV start enables stereo WAV", opts->dmr_stereo_wav, 1);
    rc |=
        expect_true("WAV start stores left temp under dir", strstr(opts->wav_out_file, wav_dir) == opts->wav_out_file);
    rc |= expect_true("WAV start stores right temp under dir",
                      strstr(opts->wav_out_fileR, wav_dir) == opts->wav_out_fileR);
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= expect_int_eq("duplicate WAV start creates one temp pair", count_directory_entries(wav_dir), 2);
#endif

    dsd_app_command_submit(DSD_APP_CMD_WAV_STOP, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("WAV stop command drains", applied, 1);
    rc |= expect_true("WAV stop closes left handle", opts->wav_out_f == NULL);
    rc |= expect_true("WAV stop closes right handle", opts->wav_out_fR == NULL);
    rc |= expect_true("WAV stop clears left filename", opts->wav_out_file[0] == '\0');
    rc |= expect_true("WAV stop clears right filename", opts->wav_out_fileR[0] == '\0');
    rc |= expect_int_eq("WAV stop disables stereo WAV", opts->dmr_stereo_wav, 0);
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= expect_int_eq("WAV stop removes duplicate-start temp files", count_directory_entries(wav_dir), 0);
#endif

    rc |= expect_int_eq("WAV toggle on submits", dsd_app_command_action(DSD_APP_CMD_WAV_TOGGLE),
                        DSD_APP_COMMAND_SUBMIT_QUEUED);
    rc |= expect_int_eq("WAV toggle off submits", dsd_app_command_action(DSD_APP_CMD_WAV_TOGGLE),
                        DSD_APP_COMMAND_SUBMIT_QUEUED);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("queued WAV toggles drain", applied, 2);
    rc |= expect_true("queued WAV toggles leave left handle closed", opts->wav_out_f == NULL);
    rc |= expect_true("queued WAV toggles leave right handle closed", opts->wav_out_fR == NULL);
    rc |= expect_int_eq("queued WAV toggles disable stereo WAV", opts->dmr_stereo_wav, 0);
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= expect_int_eq("queued WAV toggles remove temp files", count_directory_entries(wav_dir), 0);
#endif

    dsd_app_command_submit(DSD_APP_CMD_SYMCAP_SAVE, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("symbol capture start command drains", applied, 1);
    rc |= expect_true("symbol capture start opens handle", opts->symbol_out_f != NULL);
    rc |= expect_int_eq("symbol capture start event category",
                        state->event_history_s[0].Event_History_Items[1].category, DSD_EVENT_CATEGORY_SYSTEM);
    char auto_sym_path[sizeof opts->symbol_out_file] = {0};
    DSD_SNPRINTF(auto_sym_path, sizeof auto_sym_path, "%s", opts->symbol_out_file);
    if (opts->symbol_out_f) {
        fclose(opts->symbol_out_f);
        opts->symbol_out_f = NULL;
    }
    (void)remove(auto_sym_path);

    FILE* sym_fp = dsd_fopen_private(sym_path, "wb");
    if (!sym_fp) {
        DSD_FPRINTF(stderr, "FAIL: symbol capture stop setup failed for %s\n", sym_path);
        rc |= 1;
    } else {
        opts->symbol_out_f = sym_fp;
        DSD_SNPRINTF(opts->symbol_out_file, sizeof opts->symbol_out_file, "%s", sym_path);
        /* As openSymbolOutFile() names the capture it opened. */
        DSD_SNPRINTF(opts->symbol_out_open_path, sizeof opts->symbol_out_open_path, "%s", sym_path);
        opts->symbol_out_file_is_auto = 1;
        dsd_app_command_submit(DSD_APP_CMD_SYMCAP_STOP, NULL, 0);
        applied = dsd_app_drain_cmds(opts, state);
        rc |= expect_int_eq("symbol capture stop command drains", applied, 1);
        rc |= expect_true("symbol capture stop closes handle", opts->symbol_out_f == NULL);
        /* The closed capture is what Replay last replays; the running input keeps its name (issue #634). */
        rc |= expect_true("symbol capture stop records the capture", strcmp(opts->symbol_capture_last, sym_path) == 0);
        rc |= expect_true("symbol capture stop leaves the input name", strcmp(opts->audio_in_dev, sym_path) != 0);
        rc |= expect_int_eq("symbol capture stop clears auto flag", opts->symbol_out_file_is_auto, 0);
        rc |= expect_int_eq("symbol capture stop event category",
                            state->event_history_s[0].Event_History_Items[1].category, DSD_EVENT_CATEGORY_SYSTEM);
    }

    /* WAV stop and the toggle-off remove their temp pairs, so the directory should be empty by now. When they fail,
     * close what they left open and remove what they left behind, failing the test for it, so the directory still
     * goes. */
    if (opts->wav_out_f != NULL) {
        sf_close(opts->wav_out_f);
        opts->wav_out_f = NULL;
    }
    if (opts->wav_out_fR != NULL) {
        sf_close(opts->wav_out_fR);
        opts->wav_out_fR = NULL;
    }
    /* Likewise the symbol capture handle a failed stop left open (already a failed check above): native Windows does
     * not remove an open file, so it must be closed before sym_path is removed. */
    if (opts->symbol_out_f != NULL) {
        fclose(opts->symbol_out_f);
        opts->symbol_out_f = NULL;
    }
    free_test_runtime(&runtime);
    (void)remove(sym_path);
    const int left_in_wav_dir = remove_files_left_in(wav_dir);
    if (left_in_wav_dir < 0) {
        DSD_FPRINTF(stderr, "FAIL: could not list WAV temp directory %s: %s\n", wav_dir, strerror(errno));
        rc |= 1;
    } else if (left_in_wav_dir > 0) {
        DSD_FPRINTF(stderr, "FAIL: WAV stop left %d file(s) in %s\n", left_in_wav_dir, wav_dir);
        rc |= 1;
    }
    if (dsd_test_rmdir(wav_dir) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not remove WAV temp directory %s: %s\n", wav_dir, strerror(errno));
        rc |= 1;
    }
    return rc;
}

static int
test_ui_import_and_dsp_output_commands_report_service_results(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    // DSP_OUT_SET creates ./DSP; run from a temp dir so no DSP folder is left where the binary was launched.
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_queue_dsp_out") != 0) {
        DSD_FPRINTF(stderr, "temp working directory setup failed: %s\n", strerror(errno));
        free_test_runtime(&runtime);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = 0;

    dsd_app_command_submit(DSD_APP_CMD_DSP_OUT_SET, "queue-dsp.bin", sizeof "queue-dsp.bin");
    int applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("DSP output command drains", applied, 1);
    rc |= expect_int_eq("DSP output enables file sink", opts->use_dsp_output, 1);
    rc |= expect_true("DSP output stores generated path", strstr(opts->dsp_out_file, "DSP/queue-dsp.bin") != NULL);
    rc |= expect_true("DSP output writes success toast", strstr(state->ui_msg, "Applied: DSP output") != NULL);

    const char* missing_chan = "./missing-channel-map.csv";
    dsd_app_command_submit(DSD_APP_CMD_IMPORT_CHANNEL_MAP, missing_chan, strlen(missing_chan) + 1U);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("channel import command drains", applied, 1);
    rc |= expect_true("failed channel import preserves configured path", opts->chan_in_file[0] == '\0');
    rc |= expect_true("channel import failure toast", strstr(state->ui_msg, "Failed: Channel map import") != NULL);

    const char* missing_group = "./missing-group-list.csv";
    dsd_app_command_submit(DSD_APP_CMD_IMPORT_GROUP_LIST, missing_group, strlen(missing_group) + 1U);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("group import command drains", applied, 1);
    rc |= expect_true("failed group import preserves configured path", opts->group_in_file[0] == '\0');
    rc |= expect_true("group import failure toast",
                      strcmp(state->ui_msg, "Failed: Group list import -> file not found; list unchanged") == 0);

    const char* missing_dec = "./missing-keys-dec.csv";
    dsd_app_command_submit(DSD_APP_CMD_IMPORT_KEYS_DEC, missing_dec, strlen(missing_dec) + 1U);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("decimal keys import command drains", applied, 1);
    rc |= expect_true("decimal keys import records requested path", strcmp(opts->key_in_file, missing_dec) == 0);
    rc |= expect_true("decimal keys import failure toast", strstr(state->ui_msg, "Failed: Keys (DEC) import") != NULL);

    const char* missing_hex = "./missing-keys-hex.csv";
    dsd_app_command_submit(DSD_APP_CMD_IMPORT_KEYS_HEX, missing_hex, strlen(missing_hex) + 1U);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("hex keys import command drains", applied, 1);
    rc |= expect_true("hex keys import records requested path", strcmp(opts->key_in_file, missing_hex) == 0);
    rc |= expect_true("hex keys import failure toast", strstr(state->ui_msg, "Failed: Keys (HEX) import") != NULL);

    rc |= expect_int_eq("DSP output directory created in the working directory", dsd_test_rmdir("DSP"), 0);
    rc |= expect_int_eq("DSP output temp dir restored and emptied", dsd_test_temp_cwd_leave(&cwd), 0);
    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_malformed_payload_commands_drain_without_mutation(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    struct ShortHostPortPayload {
        char host[256];
    } short_tcp = {{0}};

    DSD_SNPRINTF(short_tcp.host, sizeof short_tcp.host, "%s", "short.invalid");

    DSD_SNPRINTF(opts->tcp_hostname, sizeof opts->tcp_hostname, "%s", "old.invalid");
    opts->tcp_portno = 31337;
    opts->audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "%s", "sentinel");
    reset_tcp_connect_audio_fake();

    dsd_app_command_submit(DSD_APP_CMD_TCP_CONNECT_AUDIO_CFG, &short_tcp, sizeof short_tcp);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("short TCP payload command is drained", applied, 1);
    rc |= expect_int_eq("short TCP payload does not call connector", g_tcp_connect_audio_calls, 0);
    rc |= expect_true("short TCP payload preserves host", strcmp(opts->tcp_hostname, "old.invalid") == 0);
    rc |= expect_int_eq("short TCP payload preserves port", opts->tcp_portno, 31337);
    rc |= expect_int_eq("short TCP payload preserves input type", opts->audio_in_type, AUDIO_IN_PULSE);
    rc |= expect_true("short TCP payload preserves toast", strcmp(state->ui_msg, "sentinel") == 0);

    uint8_t short_scalar = 0x7FU;
    opts->setmod_bw = 12500;
    state->tg_hold = 4242U;
    opts->trunk_hangtime = 7.25f;
    opts->slot_preference = 1;
    opts->slot1_on = 1;
    opts->slot2_on = 0;
    opts->scan_voice_only = 1;
    opts->scan_skip_silent = 1;
    opts->scan_voice_qualify_ms = 1500;
    opts->scan_voice_hold_ms = 2500;
    dsd_app_command_submit(DSD_APP_CMD_RIGCTL_SET_MOD_BW, &short_scalar, sizeof short_scalar);
    dsd_app_command_submit(DSD_APP_CMD_TG_HOLD_SET, &short_scalar, sizeof short_scalar);
    dsd_app_command_submit(DSD_APP_CMD_HANGTIME_SET, &short_scalar, sizeof short_scalar);
    dsd_app_command_submit(DSD_APP_CMD_SLOT_PREF_SET, &short_scalar, sizeof short_scalar);
    dsd_app_command_submit(DSD_APP_CMD_SLOTS_ONOFF_SET, &short_scalar, sizeof short_scalar);
    dsd_app_command_submit(DSD_APP_CMD_SCAN_VOICE_ONLY_SET, &short_scalar, sizeof short_scalar);
    dsd_app_command_submit(DSD_APP_CMD_SCAN_SKIP_SILENT_SET, &short_scalar, sizeof short_scalar);
    dsd_app_command_submit(DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET, &short_scalar, sizeof short_scalar);
    dsd_app_command_submit(DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET, &short_scalar, sizeof short_scalar);
    applied = dsd_app_drain_cmds(opts, state);

    rc |= expect_int_eq("short scalar payload commands are drained", applied, 9);
    rc |= expect_int_eq("short rigctl payload preserves bandwidth", opts->setmod_bw, 12500);
    rc |= expect_int_eq("short TG payload preserves hold", (int)state->tg_hold, 4242);
    rc |= expect_true("short hangtime payload preserves value", fabs(opts->trunk_hangtime - 7.25f) <= 1e-6f);
    rc |= expect_int_eq("short slot preference payload preserves value", opts->slot_preference, 1);
    rc |= expect_int_eq("short slot mask payload preserves slot 1", opts->slot1_on, 1);
    rc |= expect_int_eq("short slot mask payload preserves slot 2", opts->slot2_on, 0);
    rc |= expect_int_eq("short voice-only payload preserves flag", opts->scan_voice_only, 1);
    rc |= expect_int_eq("short skip-silent payload preserves flag", opts->scan_skip_silent, 1);
    rc |= expect_int_eq("short voice qualify payload preserves value", opts->scan_voice_qualify_ms, 1500);
    rc |= expect_int_eq("short voice hold payload preserves value", opts->scan_voice_hold_ms, 2500);

    struct ShortP2Payload {
        uint64_t w;
        uint64_t s;
    } short_p2 = {0xABCDEULL, 0x123ULL};

    state->p2_wacn = 0x11111ULL;
    state->p2_sysid = 0x222ULL;
    state->p2_cc = 0x333ULL;
    state->p2_hardset = 1;
    dsd_app_command_submit(DSD_APP_CMD_P25_P2_PARAMS_SET, &short_p2, sizeof short_p2);
    applied = dsd_app_drain_cmds(opts, state);

    rc |= expect_int_eq("short P25 P2 params command is drained", applied, 1);
    rc |= expect_u64_eq("short P25 P2 params preserves WACN", state->p2_wacn, 0x11111ULL);
    rc |= expect_u64_eq("short P25 P2 params preserves SYSID", state->p2_sysid, 0x222ULL);
    rc |= expect_u64_eq("short P25 P2 params preserves CC", state->p2_cc, 0x333ULL);
    rc |= expect_int_eq("short P25 P2 params preserves hardset", state->p2_hardset, 1);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_runtime_parameter_commands_clamp_and_update_state(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    int32_t mod_bw = 50000;
    uint32_t tg = 123456U;
    double hangtime = -2.5;
    int32_t slot_pref = 9;
    int32_t slot_mask = 2;
    int32_t voice_only = 7;
    int32_t skip_silent = 7;
    int32_t voice_qualify = 50;
    int32_t voice_hold = 700000;

    dsd_app_command_submit(DSD_APP_CMD_RIGCTL_SET_MOD_BW, &mod_bw, sizeof mod_bw);
    dsd_app_command_submit(DSD_APP_CMD_TG_HOLD_SET, &tg, sizeof tg);
    dsd_app_command_submit(DSD_APP_CMD_HANGTIME_SET, &hangtime, sizeof hangtime);
    dsd_app_command_submit(DSD_APP_CMD_SLOT_PREF_SET, &slot_pref, sizeof slot_pref);
    dsd_app_command_submit(DSD_APP_CMD_SLOTS_ONOFF_SET, &slot_mask, sizeof slot_mask);
    dsd_app_command_submit(DSD_APP_CMD_SCAN_VOICE_ONLY_SET, &voice_only, sizeof voice_only);
    dsd_app_command_submit(DSD_APP_CMD_SCAN_SKIP_SILENT_SET, &skip_silent, sizeof skip_silent);
    dsd_app_command_submit(DSD_APP_CMD_SCAN_VOICE_QUALIFY_MS_SET, &voice_qualify, sizeof voice_qualify);
    dsd_app_command_submit(DSD_APP_CMD_SCAN_VOICE_HOLD_MS_SET, &voice_hold, sizeof voice_hold);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("runtime parameter drain count", applied, 9);
    rc |= expect_int_eq("rigctl bandwidth clamps high", opts->setmod_bw, 25000);
    rc |= expect_int_eq("TG hold updates state", (int)state->tg_hold, (int)tg);
    rc |= expect_true("negative hangtime clamps to zero", fabs(opts->trunk_hangtime) <= 1e-9);
    rc |= expect_int_eq("slot preference clamps high", opts->slot_preference, 2);
    rc |= expect_int_eq("slot mask clears slot 1", opts->slot1_on, 0);
    rc |= expect_int_eq("slot mask enables slot 2", opts->slot2_on, 1);
    rc |= expect_int_eq("voice-only clamps to on", opts->scan_voice_only, 1);
    rc |= expect_int_eq("skip-silent clamps to on", opts->scan_skip_silent, 1);
    rc |= expect_int_eq("voice qualify clamps low", opts->scan_voice_qualify_ms, 100);
    rc |= expect_int_eq("voice hold clamps high", opts->scan_voice_hold_ms, 600000);
    rc |= expect_true("last runtime command writes voice hold toast", strstr(state->ui_msg, "Voice hold") != NULL);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_output_lrrp_and_p25_parameter_commands_dispatch_through_queue(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    int rc = 0;
    rc |= expect_true("no input runs before the Pulse input switch", opts->audio_in_stream == NULL);
    char in_dev_before[sizeof opts->audio_in_dev];
    DSD_SNPRINTF(in_dev_before, sizeof in_dev_before, "%s", opts->audio_in_dev);
    const int in_type_before = opts->audio_in_type;

    /* The output command opens the device (issue #1020). A layout with no channels, which every backend refuses, makes
       it fail on any host without touching a sound device: the output stays as it was, and the command says so. */
    char out_dev_before[sizeof opts->audio_out_dev];
    DSD_SNPRINTF(out_dev_before, sizeof out_dev_before, "%s", opts->audio_out_dev);
    const int out_type_before = opts->audio_out_type;
    const int raw_channels = opts->pulse_raw_out_channels;
    const int digital_channels = opts->pulse_digi_out_channels;
    opts->pulse_raw_out_channels = 0;
    opts->pulse_digi_out_channels = 0;
    dsd_app_command_submit(DSD_APP_CMD_PULSE_OUT_SET, "speaker", sizeof "speaker");
    rc |= expect_int_eq("Pulse output command drain count", dsd_app_drain_cmds(opts, state), 1);
    rc |= expect_true("a sink that does not open keeps the output", strcmp(opts->audio_out_dev, out_dev_before) == 0);
    rc |= expect_int_eq("and its type", opts->audio_out_type, out_type_before);
    rc |= expect_true("a sink that does not open says so",
                      strstr(state->ui_msg, "Failed, output unchanged (see log): Pulse output -> speaker") != NULL);
    opts->pulse_raw_out_channels = raw_channels;
    opts->pulse_digi_out_channels = digital_channels;
    dsd_app_command_submit(DSD_APP_CMD_PULSE_IN_SET, "microphone", sizeof "microphone");
    int applied = dsd_app_drain_cmds(opts, state);

    rc |= expect_int_eq("Pulse input command drain count", applied, 1);
    /* The switch opens the device (issue #634), which the host may not have; the null audio backend opens any. Either
       the input runs under the name a saved config reopens, or the one before it runs on. */
    if (opts->audio_in_stream != NULL) {
        rc |= expect_true("Pulse input names the device", strcmp(opts->audio_in_dev, "pulse:microphone") == 0);
        rc |= expect_int_eq("Pulse input selects pulse backend", opts->audio_in_type, AUDIO_IN_PULSE);
        rc |= expect_true("Pulse input writes toast",
                          strstr(state->ui_msg, "Applied: Pulse input -> microphone") != NULL);
    } else {
        rc |= expect_true("a failed Pulse input switch keeps the input name",
                          strcmp(opts->audio_in_dev, in_dev_before) == 0);
        rc |= expect_int_eq("a failed Pulse input switch keeps the input type", opts->audio_in_type, in_type_before);
        rc |= expect_true("a failed Pulse input switch says so",
                          strstr(state->ui_msg, "Failed: Pulse input -> microphone") != NULL);
    }

    dsd_app_command_submit(DSD_APP_CMD_LRRP_SET_HOME, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("LRRP home command drain count", applied, 1);
    rc |= expect_int_eq("LRRP home enables output", opts->lrrp_file_output, 1);
    rc |= expect_true("LRRP home stores expanded filename", strstr(opts->lrrp_out_file, "lrrp.txt") != NULL);
    rc |= expect_true("LRRP home writes toast", strstr(state->ui_msg, "LRRP output") != NULL);

    dsd_app_command_submit(DSD_APP_CMD_LRRP_SET_DSDP, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("LRRP DSDPlus command drain count", applied, 1);
    rc |= expect_int_eq("LRRP DSDPlus keeps output enabled", opts->lrrp_file_output, 1);
    rc |= expect_true("LRRP DSDPlus stores standard filename", strcmp(opts->lrrp_out_file, "DSDPlus.LRRP") == 0);

    const char lrrp_path[] = "custom-lrrp.txt";
    dsd_app_command_submit(DSD_APP_CMD_LRRP_SET_CUSTOM, lrrp_path, sizeof lrrp_path);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("LRRP custom command drain count", applied, 1);
    rc |= expect_int_eq("LRRP custom enables output", opts->lrrp_file_output, 1);
    rc |= expect_true("LRRP custom stores path", strcmp(opts->lrrp_out_file, lrrp_path) == 0);
    rc |= expect_true("LRRP custom writes toast", strstr(state->ui_msg, "LRRP output") != NULL);

    dsd_app_command_submit(DSD_APP_CMD_LRRP_DISABLE, NULL, 0);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("LRRP disable command drain count", applied, 1);
    rc |= expect_int_eq("LRRP disable clears output flag", opts->lrrp_file_output, 0);
    rc |= expect_true("LRRP disable clears path", opts->lrrp_out_file[0] == '\0');

    struct P2Payload {
        uint64_t w;
        uint64_t s;
        uint64_t n;
    } p2 = {0x1FFFFFULL, 0x1FFFULL, 0x1FFFULL};

    dsd_app_command_submit(DSD_APP_CMD_P25_P2_PARAMS_SET, &p2, sizeof p2);
    applied = dsd_app_drain_cmds(opts, state);
    rc |= expect_int_eq("P25 P2 params command drain count", applied, 1);
    rc |= expect_u64_eq("P25 P2 WACN clamps", state->p2_wacn, 0xFFFFFULL);
    rc |= expect_u64_eq("P25 P2 SYSID clamps", state->p2_sysid, 0xFFFULL);
    rc |= expect_u64_eq("P25 P2 CC clamps", state->p2_cc, 0xFFFULL);
    rc |= expect_int_eq("P25 P2 hardset enabled after nonzero params", state->p2_hardset, 1);

    free_test_runtime(&runtime);
    return rc;
}

/* A Phase 2 seed set by hand (-X, or the menu/Qt/API P25 P2 params command) survives the no-carrier cleanup that
 * follows generic trunk activity: the cleanup drops the P25 return hints, the site and the NAC proof, but the
 * WACN/SYSID/NAC triple is the user's, not a hint. */
static int
run_hand_set_seed_cleanup_case(const char* label, int from_cli) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;
    int rc = 0;
    char tag[128];

    if (from_cli) {
        char arg0[] = "dsd-neo";
        char arg_X[] = "-X";
        char hex[] = "BEE00ABC123";
        char* argv[] = {arg0, arg_X, hex, NULL};
        int argc_effective = 0;
        int exit_rc = 0;
        DSD_SNPRINTF(tag, sizeof tag, "%s parses", label);
        rc |= expect_int_eq(tag, dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc), DSD_PARSE_CONTINUE);
    } else {
        struct P2Payload {
            uint64_t w;
            uint64_t s;
            uint64_t n;
        } p2 = {0xBEE00ULL, 0xABCULL, 0x123ULL};

        dsd_app_command_submit(DSD_APP_CMD_P25_P2_PARAMS_SET, &p2, sizeof p2);
        DSD_SNPRINTF(tag, sizeof tag, "%s drains", label);
        rc |= expect_int_eq(tag, dsd_app_drain_cmds(opts, state), 1);
    }

    // Generic trunk activity (a DMR follow) with stale P25 return hints, then the carrier drops.
    opts->trunk_enable = 1;
    state->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->lastsynctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state->p2_cc_verified = 1U;
    state->p2_rfssid = 2;
    state->p2_siteid = 3;
    state->p25_sys_is_tdma = 1;
    state->p25_vc_freq[0] = 771056250;
    dsd_engine_reset_no_carrier_state(opts, state);

    DSD_SNPRINTF(tag, sizeof tag, "%s keeps the hand-set WACN", label);
    rc |= expect_u64_eq(tag, state->p2_wacn, 0xBEE00ULL);
    DSD_SNPRINTF(tag, sizeof tag, "%s keeps the hand-set SYSID", label);
    rc |= expect_u64_eq(tag, state->p2_sysid, 0xABCULL);
    DSD_SNPRINTF(tag, sizeof tag, "%s keeps the hand-set NAC", label);
    rc |= expect_u64_eq(tag, state->p2_cc, 0x123ULL);
    DSD_SNPRINTF(tag, sizeof tag, "%s stays hand-set", label);
    rc |= expect_int_eq(tag, state->p2_hardset, 1);
    DSD_SNPRINTF(tag, sizeof tag, "%s drops the NAC proof", label);
    rc |= expect_int_eq(tag, state->p2_cc_verified, 0);
    DSD_SNPRINTF(tag, sizeof tag, "%s drops the site", label);
    rc |= expect_true(tag, state->p2_rfssid == 0 && state->p2_siteid == 0);
    DSD_SNPRINTF(tag, sizeof tag, "%s drops the return hints", label);
    rc |= expect_true(tag, state->p25_vc_freq[0] == 0 && state->p25_sys_is_tdma == 0);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_hand_set_p25_seed_survives_generic_trunk_cleanup(void) {
    int rc = 0;
    rc |= run_hand_set_seed_cleanup_case("-X seed", 1);
    rc |= run_hand_set_seed_cleanup_case("menu seed", 0);
    return rc;
}

static int
test_return_cc_uses_pulse_rate_not_stale_file_rate(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->pulse_digi_rate_in = 48000;
    opts->wav_sample_rate = 96000;
    opts->trunk_enable = 1;
    opts->frame_p25p1 = 1;
    state->trunk_cc_freq = 851012500;
    state->p25_cc_is_tdma = 0;
    state->synctype = DSD_SYNC_P25P1_POS;
    state->lastsynctype = DSD_SYNC_P25P1_POS;
    state->samplesPerSymbol = 20;
    state->symbolCenter = 9;
    state->symbol_timing_symbol_rate_hz = 1234;
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){
        .tune_to_cc_request = accept_test_cc_tune,
    });

    dsd_app_command_submit(DSD_APP_CMD_RETURN_CC, NULL, 0);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_true("return CC recomputes FDMA timing from pulse input rate", state->samplesPerSymbol == 10);
    rc |= expect_true("return CC recomputes pulse symbol center", state->symbolCenter == 4);
    rc |= expect_int_eq("return CC records the FDMA symbol rate", state->symbol_timing_symbol_rate_hz, 4800);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    free_test_runtime(&runtime);
    return rc;
}

static int
test_file_config_apply_keeps_live_pulse_timing(void) {
    char wav_path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_wav_file("dsdneo_cfg_apply_cross_backend", 48000, 1, wav_path, sizeof wav_path) != 0) {
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(wav_path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->pulse_digi_rate_in = 48000;
    opts->wav_sample_rate = 96000;
    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->jitter = 6;
    state->symbol_timing_symbol_rate_hz = 1234;

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_FILE;
    cfg.file_sample_rate = 48000;
    DSD_SNPRINTF(cfg.file_path, sizeof cfg.file_path, "%s", wav_path);

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_true("cross-backend apply keeps pulse input live", opts->audio_in_type == AUDIO_IN_PULSE);
    rc |= expect_true("cross-backend apply stages requested file path", strcmp(opts->audio_in_dev, wav_path) == 0);
    rc |= expect_int_eq("cross-backend apply keeps live pulse timing rate", dsd_opts_current_input_timing_rate(opts),
                        48000);
    rc |= expect_true("cross-backend apply keeps pulse timing with stale file rate", state->samplesPerSymbol == 10);
    rc |= expect_true("cross-backend apply keeps pulse symbol center with stale file rate", state->symbolCenter == 4);
    rc |= expect_true("cross-backend apply preserves live jitter snapshot", state->jitter == 6);
    rc |=
        expect_int_eq("cross-backend apply keeps the recorded symbol rate", state->symbol_timing_symbol_rate_hz, 1234);

    free_test_runtime(&runtime);
    (void)remove(wav_path);
    return rc;
}

/* Issue #1027: a file config that restates the mode while a live input goes on (the file is staged for later) keeps
   the session's timing whole. The stage and the rate step applied the mode's preset timing over it, for the staged
   file's rate and back: a centre the slicer had moved, and the pending jitter, were lost. The staged file's name is in
   audio_in_dev from the first such load on, so the name says nothing about a live input. */
static int
test_file_config_restating_the_mode_keeps_live_pulse_timing(void) {
    char wav_path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_wav_file("dsdneo_cfg_apply_live_restated", 96000, 1, wav_path, sizeof wav_path) != 0) {
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(wav_path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->pulse_digi_rate_in = 48000;
    opts->wav_sample_rate = 48000;
    (void)dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state);

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_FILE;
    cfg.file_sample_rate = 96000;
    cfg.has_mode = 1;
    cfg.decode_mode = DSDCFG_MODE_DMR;
    DSD_SNPRINTF(cfg.file_path, sizeof cfg.file_path, "%s", wav_path);

    int rc = 0;
    /* The first load stages the file's name; the second finds it staged. Both keep the timing. */
    for (int load = 0; load < 2; load++) {
        state->samplesPerSymbol = 10;
        state->symbolCenter = 5;
        state->jitter = 6;
        state->symbol_timing_symbol_rate_hz = 2400; /* the DMR preset timing records 4800 in between */
        rc |= expect_true("restated mode: queued",
                          dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg) > 0);
        rc |= expect_int_eq("restated mode: drained", dsd_app_drain_cmds(opts, state), 1);
        rc |= expect_true("restated mode keeps pulse input live", opts->audio_in_type == AUDIO_IN_PULSE);
        rc |= expect_true("restated mode stages the file", strcmp(opts->audio_in_dev, wav_path) == 0);
        rc |= expect_int_eq("restated mode stages the file's rate", opts->staged_file_sample_rate, 96000);
        rc |= expect_int_eq("restated mode keeps the live rate", dsd_opts_current_input_timing_rate(opts), 48000);
        rc |= expect_int_eq("restated mode keeps the session's samples per symbol", state->samplesPerSymbol, 10);
        rc |= expect_int_eq("restated mode keeps the centre the slicer moved", state->symbolCenter, 5);
        rc |= expect_int_eq("restated mode keeps the pending jitter", state->jitter, 6);
        rc |= expect_int_eq("restated mode keeps the recorded symbol rate", state->symbol_timing_symbol_rate_hz, 2400);
    }

    free_test_runtime(&runtime);
    (void)remove(wav_path);
    return rc;
}

static int
test_file_config_apply_keeps_live_socket_timing(void) {
    char wav_path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_wav_file("dsdneo_cfg_apply_socket_stage", 96000, 1, wav_path, sizeof wav_path) != 0) {
        return 1;
    }

    const struct {
        int audio_in_type;
        const char* live_dev;
        const char* label;
    } cases[] = {
        {AUDIO_IN_TCP, "tcp:127.0.0.1:7355", "tcp"},
        {AUDIO_IN_UDP, "udp:127.0.0.1:7355", "udp"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        test_runtime runtime;
        if (alloc_test_runtime(&runtime) != 0) {
            (void)remove(wav_path);
            return 1;
        }

        dsd_opts* opts = runtime.opts;
        dsd_state* state = runtime.state;

        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", cases[i].live_dev);
        opts->audio_in_type = cases[i].audio_in_type;
        opts->wav_sample_rate = 48000;
        opts->staged_file_sample_rate = 0;
        state->samplesPerSymbol = 10;
        state->symbolCenter = 4;
        state->jitter = 6;
        state->symbol_timing_symbol_rate_hz = 1234;

        dsdneoUserConfig cfg = {0};
        cfg.has_input = 1;
        cfg.input_source = DSDCFG_INPUT_FILE;
        cfg.file_sample_rate = 96000;
        DSD_SNPRINTF(cfg.file_path, sizeof cfg.file_path, "%s", wav_path);

        dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
        dsd_app_drain_cmds(opts, state);

        dsdneoUserConfig snap = {0};
        dsd_snapshot_opts_to_user_config(opts, state, &snap);

        char label[128];
        DSD_SNPRINTF(label, sizeof label, "%s apply keeps live socket input active", cases[i].label);
        rc |= expect_true(label, opts->audio_in_type == cases[i].audio_in_type);
        DSD_SNPRINTF(label, sizeof label, "%s apply preserves live socket rate", cases[i].label);
        rc |= expect_int_eq(label, opts->wav_sample_rate, 48000);
        DSD_SNPRINTF(label, sizeof label, "%s apply stages requested file rate", cases[i].label);
        rc |= expect_int_eq(label, opts->staged_file_sample_rate, 96000);
        DSD_SNPRINTF(label, sizeof label, "%s apply keeps live socket timing", cases[i].label);
        rc |= expect_int_eq(label, dsd_opts_current_input_timing_rate(opts), 48000);
        DSD_SNPRINTF(label, sizeof label, "%s apply preserves socket sps", cases[i].label);
        rc |= expect_int_eq(label, state->samplesPerSymbol, 10);
        DSD_SNPRINTF(label, sizeof label, "%s apply preserves socket center", cases[i].label);
        rc |= expect_int_eq(label, state->symbolCenter, 4);
        DSD_SNPRINTF(label, sizeof label, "%s apply keeps the recorded symbol rate", cases[i].label);
        rc |= expect_int_eq(label, state->symbol_timing_symbol_rate_hz, 1234);
        DSD_SNPRINTF(label, sizeof label, "%s snapshot keeps staged file source", cases[i].label);
        rc |= expect_true(label, snap.has_input && snap.input_source == DSDCFG_INPUT_FILE);
        DSD_SNPRINTF(label, sizeof label, "%s snapshot keeps staged file rate", cases[i].label);
        rc |= expect_int_eq(label, snap.file_sample_rate, 96000);

        free_test_runtime(&runtime);
    }

    (void)remove(wav_path);
    return rc;
}

static int
test_tcp_hot_restart_failure_rolls_back_requested_spec_and_retries(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    reset_tcp_connect_audio_fake();
    g_tcp_connect_audio_result = -1;

    opts->audio_in_type = AUDIO_IN_TCP;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "tcp:old.example:1200");
    DSD_SNPRINTF(opts->tcp_hostname, sizeof opts->tcp_hostname, "%s", "old.example");
    opts->tcp_portno = 1200;

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_TCP;
    DSD_SNPRINTF(cfg.tcp_host, sizeof cfg.tcp_host, "%s", "new.example");
    cfg.tcp_port = 1300;

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    dsdneoUserConfig snap = {0};
    dsd_snapshot_opts_to_user_config(opts, state, &snap);

    int rc = 0;
    rc |= expect_int_eq("tcp hot restart failure attempts reconnect", g_tcp_connect_audio_calls, 1);
    rc |= expect_true("tcp hot restart failure targets requested host",
                      strcmp(g_last_tcp_connect_audio_host, "new.example") == 0);
    rc |= expect_int_eq("tcp hot restart failure targets requested port", g_last_tcp_connect_audio_port, 1300);
    rc |= expect_true("tcp hot restart failure keeps live device spec",
                      strcmp(opts->audio_in_dev, "tcp:old.example:1200") == 0);
    rc |= expect_true("tcp hot restart failure keeps live host", strcmp(opts->tcp_hostname, "old.example") == 0);
    rc |= expect_int_eq("tcp hot restart failure keeps live port", opts->tcp_portno, 1200);
    rc |= expect_true("tcp hot restart failure snapshot reports live endpoint",
                      snap.has_input && snap.input_source == DSDCFG_INPUT_TCP
                          && strcmp(snap.tcp_host, "old.example") == 0);
    rc |= expect_int_eq("tcp hot restart failure snapshot reports live port", snap.tcp_port, 1200);

    g_tcp_connect_audio_calls = 0;
    g_last_tcp_connect_audio_host[0] = '\0';
    g_last_tcp_connect_audio_port = 0;

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    rc |= expect_int_eq("tcp hot restart retries after previous failure", g_tcp_connect_audio_calls, 1);
    rc |= expect_true("tcp hot restart retry keeps targeting requested host",
                      strcmp(g_last_tcp_connect_audio_host, "new.example") == 0);
    rc |= expect_int_eq("tcp hot restart retry keeps targeting requested port", g_last_tcp_connect_audio_port, 1300);

    free_test_runtime(&runtime);
    return rc;
}

static int
test_file_hot_swap_rebuilds_filters_when_header_matches_configured_rate(void) {
    char old_path[DSD_TEST_PATH_MAX] = {0};
    char new_path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_wav_file("dsdneo_cfg_apply_old_rate", 48000, 1, old_path, sizeof old_path) != 0
        || create_temp_wav_file("dsdneo_cfg_apply_new_rate", 72000, 1, new_path, sizeof new_path) != 0) {
        (void)remove(old_path);
        (void)remove(new_path);
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(old_path);
        (void)remove(new_path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    dsd_opts_apply_input_sample_rate(opts, 48000);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", old_path);
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->audio_in_file_info = (SF_INFO*)calloc(1, sizeof(*opts->audio_in_file_info));
    if (opts->audio_in_file_info == NULL) {
        DSD_FPRINTF(stderr, "FAIL: alloc old-rate SF_INFO\n");
        free_test_runtime(&runtime);
        (void)remove(old_path);
        (void)remove(new_path);
        return 1;
    }
    opts->audio_in_file = sf_open(old_path, SFM_READ, opts->audio_in_file_info);
    if (opts->audio_in_file == NULL) {
        DSD_FPRINTF(stderr, "FAIL: sf_open read failed for %s: %s\n", old_path, sf_strerror(NULL));
        free_test_runtime(&runtime);
        (void)remove(old_path);
        (void)remove(new_path);
        return 1;
    }

    state->samplesPerSymbol = 10;
    state->symbolCenter = 4;
    state->symbol_timing_symbol_rate_hz = 1234;
    dsd_audio_rescale_symbol_timing(state, 48000, 48000);
    float old_rc_coef = state->RCFilter.coef[0];

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_FILE;
    cfg.file_sample_rate = 72000;
    DSD_SNPRINTF(cfg.file_path, sizeof cfg.file_path, "%s", new_path);

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_true("file hot swap keeps WAV input active", opts->audio_in_type == AUDIO_IN_WAV);
    rc |= expect_true("file hot swap updates active path", strcmp(opts->audio_in_dev, new_path) == 0);
    rc |= expect_true("file hot swap adopts new WAV header rate", opts->wav_sample_rate == 72000);
    rc |= expect_true("file hot swap rescales symbol timing to new rate", state->samplesPerSymbol == 15);
    rc |= expect_int_eq("file hot swap keeps the recorded symbol rate", state->symbol_timing_symbol_rate_hz, 1234);
    rc |= expect_float_ne("file hot swap rebuilds RCFilter coefficients", state->RCFilter.coef[0], old_rc_coef);

    free_test_runtime(&runtime);
    (void)remove(old_path);
    (void)remove(new_path);
    return rc;
}

static int
test_same_path_headerless_wav_reconfig_keeps_requested_raw_rate(void) {
    const short samples[] = {0x1234, -0x1234, 0x0456, -0x0456};
    char path[DSD_TEST_PATH_MAX] = {0};
    if (create_temp_raw_pcm_wav_suffix("dsdneo_cfg_apply_raw_same_path", samples, sizeof samples / sizeof samples[0],
                                       path, sizeof path)
        != 0) {
        return 1;
    }

    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        (void)remove(path);
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    dsd_opts_apply_input_sample_rate(opts, 72000);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", path);
    opts->audio_in_type = AUDIO_IN_WAV;

    int active_sample_rate = 0;
    int opened_as_container = 1;
    if (dsd_audio_open_mono_file_input(path, opts->wav_sample_rate, &opts->audio_in_file, &opts->audio_in_file_info,
                                       &active_sample_rate, &opened_as_container)
        != 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_audio_open_mono_file_input failed for %s: %s\n", path, sf_strerror(NULL));
        free_test_runtime(&runtime);
        (void)remove(path);
        return 1;
    }

    state->samplesPerSymbol = 15;
    state->symbolCenter = 6;
    state->symbol_timing_symbol_rate_hz = 1234;

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_FILE;
    cfg.file_sample_rate = 48000;
    DSD_SNPRINTF(cfg.file_path, sizeof cfg.file_path, "%s", path);

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("same-path raw wav opens as raw input", opened_as_container, 0);
    rc |= expect_int_eq("same-path raw wav starts at configured raw rate", active_sample_rate, 72000);
    rc |= expect_int_eq("same-path raw wav keeps requested reconfigured rate", opts->wav_sample_rate, 48000);
    rc |= expect_int_eq("same-path raw wav keeps raw format metadata",
                        opts->audio_in_file_info->format & SF_FORMAT_TYPEMASK, SF_FORMAT_RAW);
    rc |= expect_int_eq("same-path raw wav rescales timing to requested rate", state->samplesPerSymbol, 10);
    rc |= expect_int_eq("same-path raw wav rescales symbol center", state->symbolCenter, 4);
    rc |= expect_int_eq("same-path raw wav keeps the recorded symbol rate", state->symbol_timing_symbol_rate_hz, 1234);

    free_test_runtime(&runtime);
    (void)remove(path);
    return rc;
}

#ifdef USE_RADIO
static int
test_same_value_rtl_ppm_retry_is_republished(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_gain_value = 10;
    opts->rtl_dsp_bw_khz = 48;
    opts->rtl_volume_multiplier = 2;
    opts->rtlsdr_ppm_error = 0;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:1000000:10:5:48:0:2");

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_device = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "1000000");
    cfg.rtl_gain = 10;
    cfg.rtl_ppm = 5;
    cfg.rtl_ppm_is_set = 1;
    cfg.rtl_bw_khz = 48;
    cfg.rtl_volume = 2;

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_true("same-value config apply restores live requested ppm", opts->rtlsdr_ppm_error == 5);
    rc |= expect_true("same-value config apply keeps device string stable",
                      strncmp(opts->audio_in_dev, "rtl:0:1000000:10:5:48:0:2", sizeof opts->audio_in_dev) == 0);
    free_test_runtime(&runtime);
    return rc;
}

static int
test_zero_rtl_ppm_apply_updates_live_request(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_gain_value = 10;
    opts->rtl_dsp_bw_khz = 48;
    opts->rtl_volume_multiplier = 2;
    opts->rtlsdr_ppm_error = 9;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:1000000:10:0:48:0:2");

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_device = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "1000000");
    cfg.rtl_gain = 10;
    cfg.rtl_ppm = 0;
    cfg.rtl_ppm_is_set = 1;
    cfg.rtl_bw_khz = 48;
    cfg.rtl_volume = 2;

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    int rc = expect_true("zero ppm config apply updates live requested ppm", opts->rtlsdr_ppm_error == 0);
    free_test_runtime(&runtime);
    return rc;
}

static int
test_omitted_rtl_ppm_apply_preserves_live_request(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_RTL;
    opts->rtl_gain_value = 10;
    opts->rtl_dsp_bw_khz = 48;
    opts->rtl_volume_multiplier = 2;
    opts->rtlsdr_ppm_error = 9;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "rtl:0:1000000:10:9:48:0:2");

    dsdneoUserConfig cfg = {0};
    cfg.has_input = 1;
    cfg.input_source = DSDCFG_INPUT_RTL;
    cfg.rtl_device = 0;
    DSD_SNPRINTF(cfg.rtl_freq, sizeof cfg.rtl_freq, "%s", "1000000");
    cfg.rtl_gain = 10;
    cfg.rtl_bw_khz = 48;
    cfg.rtl_volume = 2;

    dsd_app_command_submit(DSD_APP_CMD_CONFIG_APPLY, &cfg, sizeof cfg);
    dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_true("omitted ppm preserves live requested ppm", opts->rtlsdr_ppm_error == 9);
    rc |= expect_true("omitted ppm keeps existing device string ppm",
                      strncmp(opts->audio_in_dev, "rtl:0:1000000:10:9:48:0:2", sizeof opts->audio_in_dev) == 0);
    free_test_runtime(&runtime);
    return rc;
}

static int
test_ui_rtl_setting_commands_stage_without_live_restart(void) {
    test_runtime runtime;
    if (alloc_test_runtime(&runtime) != 0) {
        return 1;
    }
    dsd_opts* opts = runtime.opts;
    dsd_state* state = runtime.state;

    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->rtl_needs_restart = 0;
    opts->rtl_started = 0;
    opts->rtl_dev_index = 5;
    opts->rtl_gain_value = 3;
    opts->rtl_dsp_bw_khz = 12;
    opts->rtl_volume_multiplier = 2;
    opts->rtl_bias_tee = 0;
    opts->rtltcp_autotune = 0;
    opts->rtl_auto_ppm = 0;

    int32_t dev = -4;
    int32_t gain = 75;
    int32_t ppm = 205;
    int32_t bw = 7;
    double sql_db = -42.0;
    int32_t vol = 8;
    int32_t on = 1;
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_DEV, &dev, sizeof dev);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_GAIN, &gain, sizeof gain);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_PPM, &ppm, sizeof ppm);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_BW, &bw, sizeof bw);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_SQL_DB, &sql_db, sizeof sql_db);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_VOL_MULT, &vol, sizeof vol);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_BIAS_TEE, &on, sizeof on);
    dsd_app_command_submit(DSD_APP_CMD_RTLTCP_SET_AUTOTUNE, &on, sizeof on);
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_AUTO_PPM, &on, sizeof on);
    int applied = dsd_app_drain_cmds(opts, state);

    int rc = 0;
    rc |= expect_int_eq("RTL setting commands drain count", applied, 9);
    /* The spec alone names the dongle: the staged change writes it (created, as none was remembered). */
    rc |= expect_true("RTL device command clamps negative index", strcmp(opts->radio_in_dev, "rtl:0") == 0);
    rc |= expect_int_eq("RTL gain command clamps max", opts->rtl_gain_value, 49);
    rc |= expect_int_eq("RTL PPM command clamps max", opts->rtlsdr_ppm_error, 200);
    rc |= expect_int_eq("RTL bandwidth command falls back to supported default", opts->rtl_dsp_bw_khz, 48);
    rc |= expect_true("RTL squelch command stores requested dB",
                      fabs(pwr_to_dB(opts->rtl_squelch_level) - sql_db) < 0.001);
    rc |= expect_int_eq("RTL volume command clamps invalid multiplier", opts->rtl_volume_multiplier, 1);
    rc |= expect_int_eq("RTL bias command stores state without live context", opts->rtl_bias_tee, 1);
    rc |= expect_int_eq("RTL TCP autotune command stores state", opts->rtltcp_autotune, 1);
    rc |= expect_int_eq("RTL auto PPM command stores state", opts->rtl_auto_ppm, 1);
    rc |= expect_int_eq("RTL inactive setting commands do not start stream", opts->rtl_started, 0);
    rc |= expect_true("RTL setting commands leave restart staged", opts->rtl_needs_restart == 1);
    rc |= expect_true("RTL auto PPM command writes final toast", strstr(state->ui_msg, "Auto PPM -> On") != NULL);

    /* Switching the squelch off has to be reportable as off. The toast echoed the
     * number it was handed, so switching the squelch off said "-> 0.0 dB", which
     * reads as a threshold at full scale rather than as no gating at all. */
    double sql_off = 0.0;
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_SQL_DB, &sql_off, sizeof sql_off);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("RTL squelch command accepts off", opts->rtl_squelch_level == 0.0);
    rc |= expect_true("RTL squelch off toast names it off", strstr(state->ui_msg, "squelch -> off") != NULL);

    double sql_back = -55.0;
    dsd_app_command_submit(DSD_APP_CMD_RTL_SET_SQL_DB, &sql_back, sizeof sql_back);
    (void)dsd_app_drain_cmds(opts, state);
    rc |= expect_true("RTL squelch toast still states a real threshold",
                      strstr(state->ui_msg, "Applied: squelch -> -55.0 dB") != NULL);

    free_test_runtime(&runtime);
    return rc;
}

#endif

int
main(void) {
    if (dsd_socket_init() != 0) {
        DSD_FPRINTF(stderr, "FAIL: dsd_socket_init\n");
        return 1;
    }
    /* Some cases apply a PulseAudio configuration, whose hot restart opens the device. libpulse then makes its runtime
       folder, in TMPDIR wherever XDG_RUNTIME_DIR is unset (the CI runners), and leaves it. It gets a folder of this
       test's own, removed at the end, and a server that does not exist, so it neither reaches a desktop's real sound
       server nor starts one. */
    char pulse_runtime[DSD_TEST_PATH_MAX];
    char pulse_server[DSD_TEST_PATH_MAX + 16];
    if (!dsd_test_mkdtemp(pulse_runtime, sizeof pulse_runtime, "pulse_runtime")) {
        DSD_FPRINTF(stderr, "FAIL: pulse runtime folder\n");
        return 1;
    }
    DSD_SNPRINTF(pulse_server, sizeof pulse_server, "unix:%s/no-server", pulse_runtime);
    if (dsd_test_setenv("PULSE_RUNTIME_PATH", pulse_runtime, 1) != 0
        || dsd_test_setenv("PULSE_SERVER", pulse_server, 1) != 0) {
        DSD_FPRINTF(stderr, "FAIL: pulse environment\n");
        (void)dsd_test_rmdir(pulse_runtime);
        return 1;
    }
    int rc = 0;
    rc |= test_basic_pulse_config_apply();
    rc |= test_input_warn_db_apply_clamps_to_window();
    rc |= test_config_without_decode_key_runs_auto();
    rc |= test_startup_rtl_bandwidth_is_an_explicit_request();
    rc |= test_output_config_without_frontend_preserves_active_frontend();
    rc |= test_config_apply_under_row_tone_policy_keeps_the_row();
    rc |= test_ui_command_queue_applies_fifo();
    rc |= test_ui_command_queue_overflow_drops_oldest();
    rc |= test_ui_command_queue_truncates_oversized_payload_string();
    rc |= test_ui_profile_selection_applies_overlay_and_disables_autosave();
    rc |= test_ui_profile_menu_no_profiles_does_not_apply_base_config();
    rc |= test_stereo_file_hot_swap_rolls_back_to_live_input();
    rc |= test_call_alert_off_selection_survives_ui_command_path();
    rc |= test_ui_visibility_toggles_preserve_show_keys();
    rc |= test_ui_aes_key_command_clears_manual_hytera_fields();
    rc |= test_ui_aes_key_command_handles_zero_and_short_payloads();
    rc |= test_ui_hytera_status_counts_k_fields_only();
    rc |= test_ui_hytera_key_command_records_segment_variants();
    rc |= test_ui_hytera_key_command_preserves_aes_metadata();
    rc |= test_ui_basic_key_commands_reset_payload_mute_state();
    rc |= test_ui_m17_user_data_command_truncates_to_state_buffer();
    rc |= test_ui_runtime_toggle_commands_dispatch_through_queue();
    rc |= test_ui_toggle_commands_dispatch_through_queue();
#ifdef USE_RADIO
    rc |= test_ui_dsp_op_commands_dispatch_through_queue();
#endif
    rc |= test_ui_slot_and_display_commands_update_state();
    rc |= test_ui_protocol_reset_and_mode_toggles();
    rc |= test_ui_replay_and_stop_playback_manage_symbol_state();
    rc |= test_ui_io_command_queue_applies_local_input_and_network_payloads();
    rc |= test_ui_file_open_commands_report_service_results();
    rc |= test_ui_file_capture_commands_manage_handles();
    rc |= test_ui_import_and_dsp_output_commands_report_service_results();
    rc |= test_ui_malformed_payload_commands_drain_without_mutation();
    rc |= test_ui_runtime_parameter_commands_clamp_and_update_state();
    rc |= test_ui_output_lrrp_and_p25_parameter_commands_dispatch_through_queue();
    rc |= test_hand_set_p25_seed_survives_generic_trunk_cleanup();
    rc |= test_return_cc_uses_pulse_rate_not_stale_file_rate();
    rc |= test_file_config_apply_keeps_live_pulse_timing();
    rc |= test_file_config_restating_the_mode_keeps_live_pulse_timing();
    rc |= test_file_config_apply_keeps_live_socket_timing();
    rc |= test_tcp_hot_restart_failure_rolls_back_requested_spec_and_retries();
    rc |= test_file_hot_swap_rebuilds_filters_when_header_matches_configured_rate();
    rc |= test_same_path_headerless_wav_reconfig_keeps_requested_raw_rate();
#ifdef USE_RADIO
    rc |= test_same_value_rtl_ppm_retry_is_republished();
    rc |= test_zero_rtl_ppm_apply_updates_live_request();
    rc |= test_omitted_rtl_ppm_apply_preserves_live_request();
    rc |= test_ui_rtl_setting_commands_stage_without_live_restart();
#ifdef DSD_NEO_TEST_RTL_WRAP
    channel_gate_fake_install(&g_wrap_rx_hooks);
    wrap_rx_hooks_set(NULL);
    rc |= test_config_reapply_converts_rtl_squelch_from_db();
    rc |= test_config_reapply_under_row_squelch_keeps_the_row();
    rc |= test_config_reopen_on_another_frequency_forgets_the_carrier_codes();
    rc |= test_config_reopen_opens_the_rtl_device_it_names();
    rc |= test_config_staged_on_pcm_opens_the_rtl_device_it_names();
    rc |= test_config_staged_then_device_change_opens_and_saves_it();
    rc |= test_rtl_row_opens_the_dongle_its_spec_names();
    rc |= test_device_change_with_no_spec_remembered_creates_it();
    rc |= test_config_whole_with_a_bad_serial_is_refused();
    rc |= test_pcm_config_over_a_running_radio_is_refused();
    rc |= test_running_radio_config_still_applies();
    rc |= test_config_source_change_is_a_carrier_boundary();
    rc |= test_config_stream_to_live_is_a_carrier_boundary();
    rc |= test_stream_restart_on_another_source_is_a_carrier_boundary();
#endif
#endif
    if (dsd_test_rmdir(pulse_runtime) != 0) {
        DSD_FPRINTF(stderr, "FAIL: the pulse runtime folder %s could not be removed\n", pulse_runtime);
        rc = 1;
    }
    return rc ? 1 : 0;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
// NOLINTEND(performance-type-promotion-in-math-fn)
