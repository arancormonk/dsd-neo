// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/protocol/nxdn/nxdn_trunk_diag.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/m17_udp_hooks.h>
#include <math.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/socket.h>
#endif
#include "../../src/platform/audio_stream_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s failed\n", tag);
        return 1;
    }
    return 0;
}

static int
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

    *opts_out = opts;
    *state_out = state;
    return 0;
}

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Thirty 20 ms blocks of a 100.0 Hz tone through the real tap, continuing @p phase. */
static void
feed_rx_tone(dsd_opts* opts, dsd_state* state, double* phase) {
    float block[960];
    for (int b = 0; b < 30; b++) {
        for (int i = 0; i < 960; i++) {
            block[i] = (float)(3000.0 * cos(*phase));
            *phase += 2.0 * M_PI * 100.0 / 48000.0;
        }
        dsd_analog_rx_tap(opts, state, block, 960U);
    }
}

/*
 * Engine stop is a boundary the received tone (issue #522) must not cross: a locked tone and
 * the detector session behind it are gone after cleanup, and the publication's generation
 * moves on so a frontend can tell the next session's first verdict from the old one. The lock
 * epoch (issue #802) counts on instead: neither a reset with no session nor the next session
 * starts it over, so a reader never sees a value it has seen before.
 */
static int
test_cleanup_forgets_received_tone(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 48000;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->rtl_pwr = 1.0;
    opts->rtl_squelch_level = 0.0;
    double phase = 0.0;
    feed_rx_tone(opts, state, &phase);
    rc |= expect_true("rx-tone-locked-before-cleanup", state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED
                                                           && state->analog_rx.ctcss_tenths_hz == 1000);
    rc |= expect_true("rx-tone-session-before-cleanup",
                      dsd_state_ext_get_const(state, DSD_STATE_EXT_DSP_ANALOG_RX) != NULL);
    const uint32_t generation = state->analog_rx.generation;
    const uint32_t lock_epoch = state->analog_rx.lock_epoch;
    rc |= expect_true("rx-tone-lock-epoch-before-cleanup", lock_epoch != 0U);

    dsd_engine_cleanup(opts, state);

    rc |= expect_true("rx-tone-cleared-by-cleanup", state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_INACTIVE
                                                        && state->analog_rx.tone_kind == DSD_ANALOG_TONE_KIND_NONE
                                                        && state->analog_rx.ctcss_tenths_hz == 0
                                                        && state->analog_rx.carrier_open == 0);
    rc |= expect_true("rx-tone-generation-moves-on-cleanup", state->analog_rx.generation != generation);
    rc |= expect_true("rx-tone-session-freed-by-cleanup",
                      dsd_state_ext_get_const(state, DSD_STATE_EXT_DSP_ANALOG_RX) == NULL);
    rc |= expect_true("rx-tone-lock-epoch-kept-by-cleanup", state->analog_rx.lock_epoch == lock_epoch);

    /* A reset with no session clears the publication but keeps the count. */
    const uint32_t generation_after_cleanup = state->analog_rx.generation;
    dsd_analog_rx_reset(state);
    rc |= expect_true("rx-tone-sessionless-reset-moves-generation",
                      state->analog_rx.generation != generation_after_cleanup);
    rc |= expect_true("rx-tone-sessionless-reset-keeps-lock-epoch", state->analog_rx.lock_epoch == lock_epoch);

    /* The next session's first lock of the same tone is the next epoch, never one seen before. */
    feed_rx_tone(opts, state, &phase);
    rc |= expect_true("rx-tone-locked-in-next-session", state->analog_rx.tone_state == DSD_ANALOG_TONE_STATE_LOCKED
                                                            && state->analog_rx.ctcss_tenths_hz == 1000);
    rc |= expect_true("rx-tone-next-session-continues-lock-epoch", state->analog_rx.lock_epoch == lock_epoch + 1U);
    return rc;
}

/*
 * Issue #671 (B25): the exit summary of NXDN channels missing from the channel map. A running trunk scan logs one per
 * target from the targets' own ledgers as it shuts down, so the engine skips the live one; a paused scan's live ledger
 * is the manual session's own, which no target holds, so the engine logs it.
 */
static void
free_runtime_quietly(dsd_opts* opts, dsd_state* state) {
    freeState(state);
    free(state);
    free(opts);
}

static int
cleanup_logs_session_nxdn_summary(int paused, int* out_logged) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    opts->trunk_scan_enabled = 1;
    state->trunk_scan_paused = paused ? 1U : 0U;
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "manual-session.csv");
    (void)nxdn_trunk_diag_note_missing_channel(state, 9);
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "cleanupnxdn") != 0) {
        freeState(state);
        free(state);
        free(opts);
        return 1;
    }
    dsd_engine_cleanup(opts, state);
    (void)dsd_test_capture_stderr_end(&cap);
    char log[4096];
    const int read_rc = dsd_test_capture_stderr_read(&cap, log, sizeof log);
    *out_logged = read_rc == 0 && strstr(log, "missing frequency mapping in chan_csv (manual-session.csv)") != NULL;
    freeState(state);
    free(state);
    free(opts);
    return read_rc != 0;
}

static int
test_cleanup_nxdn_summary_under_trunk_scan(void) {
    int rc = 0;
    int logged = -1;
    rc |= cleanup_logs_session_nxdn_summary(0, &logged);
    rc |= expect_true("running-trunk-scan-leaves-the-summary-to-its-targets", logged == 0);
    logged = -1;
    rc |= cleanup_logs_session_nxdn_summary(1, &logged);
    rc |= expect_true("paused-trunk-scan-logs-the-manual-session-summary", logged == 1);
    return rc;
}

/*
 * Issue #671 (D7, Review Focus): the exit autosave of a session whose -Y scan the operator paused, with no decoder tick
 * between the pause and the shutdown. The scan is still the session's, so the save writes scanner = true and the next
 * launch runs it; a running scan saves true and a stopped one false. @p how: 0 running, 1 paused, 2 stopped.
 */
static int
cleanup_autosaves_scanner(int how, int* out_scanner) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char dir[DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_cleanup_autosave") == NULL
        || dsd_test_path_join(path, sizeof path, dir, "autosave.ini") != 0) {
        free_runtime_quietly(opts, state);
        return 1;
    }
    opts->audio_out_type = 9;
    opts->scanner_mode = 1;
    state->lcn_freq_count = 3;
    *dsd_state_trunk_lcn_slot(state, 0) = 851375000;
    *dsd_state_trunk_lcn_slot(state, 1) = 852375000;
    *dsd_state_trunk_lcn_slot(state, 2) = 853375000;
    state->lcn_freq_roll = 2;
    if (how == 1) {
        /* What a tuner release runs; the engine's own shutdown leave keeps the pause. */
        (void)dsd_engine_channel_scan_pause(opts, state, 1);
    } else if (how == 2) {
        /* Paused, then stopped as svc_leave_channel_scan() stops it: the pause and a pending resume cleared, then the
           engine's leave, which keeps neither. */
        (void)dsd_engine_channel_scan_pause(opts, state, 1);
        state->lcn_scan_paused = 0U;
        state->lcn_scan_resume_pending = 0U;
        (void)dsd_engine_channel_scan_leave(opts, state);
    }
    state->config_autosave_enabled = 1;
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", path);
    dsd_engine_cleanup(opts, state);
    static dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    const int load_rc = dsd_user_config_load(path, &cfg);
    *out_scanner = load_rc == 0 ? cfg.trunk_scanner : -1;
    const char* files[] = {"autosave.ini", NULL};
    (void)dsd_test_remove_temp_dir(dir, files);
    free_runtime_quietly(opts, state);
    return load_rc != 0;
}

/* Issue #947: the exit autosave writes through no path naming a DSD_NEO_ variable, however it was set (here as a live
   load or Save As sets it): the session's settings may have changed the variable to name another file. A path naming
   none is written. Returns 1 when the file the path names now was written. */
static int
cleanup_autosave_through(const char* name, int* wrote) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    *wrote = -1;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char dir[DSD_TEST_PATH_MAX];
    char given[DSD_TEST_PATH_MAX];
    char written[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_cleanup_autosave_var") == NULL
        || dsd_test_path_join(given, sizeof given, dir, name) != 0
        || dsd_test_path_join(written, sizeof written, dir, "profile.ini") != 0) {
        free_runtime_quietly(opts, state);
        return 1;
    }
    opts->audio_out_type = 9;
    state->config_autosave_enabled = 1;
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", given);
    dsd_engine_cleanup(opts, state);
    static dsdneoUserConfig cfg;
    *wrote = dsd_user_config_load(written, &cfg) == 0;
    const char* files[] = {"profile.ini", NULL};
    (void)dsd_test_remove_temp_dir(dir, files);
    free_runtime_quietly(opts, state);
    return 0;
}

static int
test_cleanup_no_autosave_through_a_session_variable(void) {
    /* With DSD_NEO_TEST_UNSET_SUFFIX unset, each name expands to profile.ini. */
    (void)dsd_test_unsetenv("DSD_NEO_TEST_UNSET_SUFFIX");

    static const struct {
        const char* name;
        int want_written;
    } k_cases[] = {
        {"profile$DSD_NEO_TEST_UNSET_SUFFIX.ini", 0},
        {"profile${DSD_NEO_TEST_UNSET_SUFFIX}.ini", 0},
        {"profile.ini", 1},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        int wrote = -1;
        rc |= cleanup_autosave_through(k_cases[i].name, &wrote);
        if (wrote != k_cases[i].want_written) {
            DSD_FPRINTF(stderr, "exit autosave through %s: wrote %d, want %d\n", k_cases[i].name, wrote,
                        k_cases[i].want_written);
            rc |= 1;
        }
    }
    return rc;
}

#ifdef DSD_NEO_TEST_REFUSED_PPM_WRAP
static int g_ppm_refused;

// GNU ld --wrap entry points must keep the reserved __wrap_* symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_rtl_stream_take_refused_config_ppm(int* out_asked_ppm);

int
__wrap_rtl_stream_take_refused_config_ppm(int* out_asked_ppm) {
    (void)out_asked_ppm;
    const int refused = g_ppm_refused;
    g_ppm_refused = 0;
    return refused;
}

// NOLINTEND(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)

/* Issue #1174: a receiver that refused the config's rtl_ppm put the options back to what it keeps. With no frontend to
   turn autosave off for it, the exit autosave writes nothing, so the file keeps its value. A correction that is 0 for
   any other reason (auto-PPM stepped it there) is saved. The rtl_ppm the file holds after in @p saved_ppm, -1 for no
   file. */
static int
cleanup_autosave_after_ppm(int refused, int ppm, int* saved_ppm) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    *saved_ppm = -1;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char dir[DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_cleanup_autosave_ppm") == NULL
        || dsd_test_path_join(path, sizeof path, dir, "autosave.ini") != 0) {
        free_runtime_quietly(opts, state);
        return 1;
    }
    opts->audio_out_type = 9;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "soapy:driver=fake");
    opts->rtlsdr_ppm_error = ppm;
    g_ppm_refused = refused;
    state->config_autosave_enabled = 1;
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", path);
    dsd_engine_cleanup(opts, state);
    static dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    if (dsd_user_config_load(path, &cfg) == 0) {
        *saved_ppm = cfg.rtl_ppm;
    }
    const char* files[] = {"autosave.ini", NULL};
    (void)dsd_test_remove_temp_dir(dir, files);
    free_runtime_quietly(opts, state);
    return 0;
}

static int
test_cleanup_keeps_a_refused_ppm_in_the_file(void) {
    static const struct {
        int refused;
        int ppm;
        int saved;
    } k_cases[] = {{1, 0, -1}, {1, 7, -1}, {0, 5, 5}, {0, 0, 0}};

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        int saved = 0;
        rc |= cleanup_autosave_after_ppm(k_cases[i].refused, k_cases[i].ppm, &saved);
        if (saved != k_cases[i].saved) {
            DSD_FPRINTF(stderr, "exit autosave with rtl_ppm %d, %s: %d, want %d\n", k_cases[i].ppm,
                        k_cases[i].refused ? "refused" : "taken", saved, k_cases[i].saved);
            rc |= 1;
        }
    }
    return rc;
}
#endif

static int
test_cleanup_autosaves_a_paused_scan(void) {
    static const char* const k_tags[] = {
        "running-scan-autosaves-scanner-on",
        "paused-scan-autosaves-scanner-on",
        "paused-then-stopped-scan-autosaves-scanner-off",
    };
    static const int k_want[] = {1, 1, 0};
    int rc = 0;
    for (int how = 0; how < 3; how++) {
        int scanner = -1;
        rc |= cleanup_autosaves_scanner(how, &scanner);
        if (scanner != k_want[how]) {
            DSD_FPRINTF(stderr, "%s: wrote %d, want %d\n", k_tags[how], scanner, k_want[how]);
            rc |= 1;
        }
    }
    return rc;
}

/*
 * Issue #743 (B1): the exit autosave of an I/Q replay session writes the [input] of the config it loaded (@p loaded,
 * NULL for none), not the replay: a replay has no INI form, and the file input it was saved as before made the next
 * start refuse the config. Reads the saved file back into @p out.
 */
static int
cleanup_autosaves_replay(const dsdneoUserConfig* loaded, dsdneoUserConfig* out) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char dir[DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_cleanup_replay") == NULL
        || dsd_test_path_join(path, sizeof path, dir, "autosave.ini") != 0) {
        free_runtime_quietly(opts, state);
        return 1;
    }
    opts->audio_out_type = 9;
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:/captures/site.iq.json");
    opts->rtl_gain_value = 44;
    int rc = 0;
    if (loaded != NULL && dsd_user_config_retain_input(state, loaded) != 0) {
        rc = 1;
    }
    state->config_autosave_enabled = 1;
    DSD_SNPRINTF(state->config_autosave_path, sizeof state->config_autosave_path, "%s", path);
    dsd_engine_cleanup(opts, state);
    DSD_MEMSET(out, 0, sizeof *out);
    rc |= dsd_user_config_load(path, out) != 0;
    const char* files[] = {"autosave.ini", NULL};
    (void)dsd_test_remove_temp_dir(dir, files);
    free_runtime_quietly(opts, state);
    return rc;
}

static int
test_cleanup_autosaves_a_replay_with_the_loaded_input(void) {
    static dsdneoUserConfig loaded;
    static dsdneoUserConfig saved;
    int rc = 0;
    dsd_user_config_init(&loaded);
    loaded.has_input = 1;
    loaded.input_source = DSDCFG_INPUT_RTLTCP;
    DSD_SNPRINTF(loaded.rtltcp_host, sizeof loaded.rtltcp_host, "%s", "radio.example");
    loaded.rtltcp_port = 1235;
    DSD_SNPRINTF(loaded.rtl_freq, sizeof loaded.rtl_freq, "%s", "851.0125M");
    loaded.rtl_gain = 12;
    loaded.rtl_gain_is_set = 1;
    rc |= cleanup_autosaves_replay(&loaded, &saved);
    rc |= expect_true("replay-autosave-keeps-the-loaded-source",
                      saved.has_input && saved.input_source == DSDCFG_INPUT_RTLTCP);
    rc |= expect_true("replay-autosave-keeps-the-loaded-host-and-port",
                      strcmp(saved.rtltcp_host, "radio.example") == 0 && saved.rtltcp_port == 1235);
    rc |= expect_true("replay-autosave-keeps-the-loaded-frequency-and-gain",
                      strcmp(saved.rtl_freq, "851.0125M") == 0 && saved.rtl_gain == 12);
    rc |= expect_true("replay-autosave-writes-no-replay-spec", strstr(saved.file_path, "iqreplay") == NULL);

    rc |= cleanup_autosaves_replay(NULL, &saved);
    rc |= expect_true("replay-autosave-without-a-config-writes-no-input", !saved.has_input);
    rc |= expect_true("replay-autosave-without-a-config-writes-no-replay-spec",
                      strstr(saved.file_path, "iqreplay") == NULL);
    return rc;
}

static void
free_test_runtime(dsd_opts* opts, dsd_state* state) {
    if (state != NULL) {
        freeState(state);
    }
    free(state);
    free(opts);
}

/* Issue #890: the M17 network lost-end fallback has the M17 extension's lifetime, the decoder session: a new state
   (initState()) starts without it, and the session's end (dsd_engine_cleanup(), which frees the extension) clears it,
   so a host reusing its state starts the next session with neither the ended-stream table nor the fallback. */
static int
test_session_boundary_clears_the_m17_lost_end_fallback(void) {
    int rc = 0;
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
    state->m17_ip_ended_lost = 1U; /* what a state reused from an earlier session may hold */
    initState(state);
    rc |= expect_true("m17-lost-end-cleared-by-init", state->m17_ip_ended_lost == 0U);
    state->m17_ip_ended_lost = 1U;
    dsd_engine_cleanup(opts, state);
    rc |= expect_true("m17-lost-end-cleared-by-cleanup", state->m17_ip_ended_lost == 0U);
    free_runtime_quietly(opts, state);
    return rc;
}

/* A test double for the M17 UDP backend's close: counts what reaches it, then releases the socket. */
static int g_m17_closes;
static int g_m17_out_closes;
static int g_m17_rx_closes;
static dsd_socket_t g_m17_out = DSD_INVALID_SOCKET;
static dsd_socket_t g_m17_rx = DSD_INVALID_SOCKET;

static int
counting_m17_close(dsd_socket_t sock) {
    g_m17_closes++;
    if (sock == g_m17_out) {
        g_m17_out_closes++;
    }
    if (sock == g_m17_rx) {
        g_m17_rx_closes++;
    }
    return dsd_socket_close(sock);
}

/* The UDP output sockets and the M17 frame sockets a session closes are marked closed: a host running another session
   on the same options would otherwise have the next UDP output change close a number the system gave a new socket. */
static int
test_cleanup_marks_its_sockets_closed(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = expect_true("socket-init", dsd_socket_init() == 0);
    opts->udp_sockfd = dsd_socket_create(AF_INET, SOCK_DGRAM, 0);
    opts->udp_sockfdA = dsd_socket_create(AF_INET, SOCK_DGRAM, 0);
    opts->m17_udp_sock = dsd_socket_create(AF_INET, SOCK_DGRAM, 0);
    opts->m17_ip_rx_sock = dsd_socket_create(AF_INET, SOCK_DGRAM, 0);
    rc |= expect_true("sockets-open", opts->udp_sockfd != DSD_INVALID_SOCKET && opts->udp_sockfdA != DSD_INVALID_SOCKET
                                          && opts->m17_udp_sock != DSD_INVALID_SOCKET
                                          && opts->m17_ip_rx_sock != DSD_INVALID_SOCKET);
    /* Issue #1023: the M17 sockets came from the M17 UDP backend, and its close releases them, once each. */
    const dsd_socket_t m17_out = opts->m17_udp_sock;
    const dsd_socket_t m17_rx = opts->m17_ip_rx_sock;
    g_m17_closes = 0;
    g_m17_out_closes = 0;
    g_m17_rx_closes = 0;
    g_m17_out = m17_out;
    g_m17_rx = m17_rx;
    dsd_m17_udp_hooks_set((dsd_m17_udp_hooks){.close = counting_m17_close});
    dsd_engine_cleanup(opts, state);
    dsd_m17_udp_hooks_set((dsd_m17_udp_hooks){0});
    rc |= expect_true("m17-backend-closes-its-sockets",
                      g_m17_closes == 2 && g_m17_out_closes == 1 && g_m17_rx_closes == 1);
    rc |= expect_true("udp-sockfd-closed", opts->udp_sockfd == DSD_INVALID_SOCKET);
    rc |= expect_true("udp-sockfdA-closed", opts->udp_sockfdA == DSD_INVALID_SOCKET);
    rc |= expect_true("m17-udp-sock-closed", opts->m17_udp_sock == DSD_INVALID_SOCKET);
    /* Issue #1023: the M17 UDP/IP receiver's own socket, which the engine prepares before the start. */
    rc |= expect_true("m17-ip-rx-sock-closed", opts->m17_ip_rx_sock == DSD_INVALID_SOCKET);
    free_runtime_quietly(opts, state);
    return rc;
}

/* The exit summary's voice error lines. */
static int g_total_lines;
static int g_slot_lines;

static void
count_voice_error_totals(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    g_total_lines += strstr(text, "Total audio errors: 7000000000\n") != NULL;
    g_slot_lines += strstr(text, "Audio errors by slot: 3000000000 / 4000000000\n") != NULL;
}

/* Issue #1122: a session counts voice errors for as long as it runs. The totals were 32 bits wide, added at that width
   and printed as signed numbers: three billion printed as a negative count, and the two slots' sum wrapped. */
static int
test_cleanup_prints_long_sessions_voice_errors(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    state->debug_audio_errors = 3000000000U;
    state->debug_audio_errorsR = 4000000000U;
    g_total_lines = 0;
    g_slot_lines = 0;
    dsd_neo_log_set_tap(count_voice_error_totals, NULL);
    dsd_engine_cleanup(opts, state);
    dsd_neo_log_set_tap(NULL, NULL);
    free_test_runtime(opts, state);
    int rc = expect_true("voice-error-total", g_total_lines == 1);
    rc |= expect_true("voice-errors-by-slot", g_slot_lines == 1);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_cleanup_marks_its_sockets_closed();
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;

    // Test 1: audio stream pointers are NULL after cleanup.
    // Allocate zeroed blocks to simulate open audio streams.
    // dsd_audio_close() checks stream->handle before calling backend
    // functions; a calloc'd block has handle==NULL so close() just free()s it.
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }

    opts->audio_out_stream = (dsd_audio_stream*)calloc(1, sizeof(*opts->audio_out_stream));
    opts->audio_out_streamR = (dsd_audio_stream*)calloc(1, sizeof(*opts->audio_out_streamR));
    opts->audio_raw_out = (dsd_audio_stream*)calloc(1, sizeof(*opts->audio_raw_out));
    opts->audio_in_stream = (dsd_audio_stream*)calloc(1, sizeof(*opts->audio_in_stream));
    // File input metadata outlives its libsndfile handle when playback reaches EOF.
    opts->audio_in_file_info = (SF_INFO*)calloc(1, sizeof(*opts->audio_in_file_info));

    dsd_engine_cleanup(opts, state);

    rc |= expect_true("audio_out_stream-null", opts->audio_out_stream == NULL);
    rc |= expect_true("audio_out_streamR-null", opts->audio_out_streamR == NULL);
    rc |= expect_true("audio_raw_out-null", opts->audio_raw_out == NULL);
    rc |= expect_true("audio_in_stream-null", opts->audio_in_stream == NULL);
    rc |= expect_true("audio_in_file_info-null", opts->audio_in_file_info == NULL);

    free_test_runtime(opts, state);
    opts = NULL;
    state = NULL;

    // Test 2: cleanup with all-NULL audio pointers does not crash.
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }

    dsd_engine_cleanup(opts, state);

    rc |= expect_true("null-safe-audio_out_stream", opts->audio_out_stream == NULL);
    rc |= expect_true("null-safe-audio_out_streamR", opts->audio_out_streamR == NULL);
    rc |= expect_true("null-safe-audio_raw_out", opts->audio_raw_out == NULL);
    rc |= expect_true("null-safe-audio_in_stream", opts->audio_in_stream == NULL);

    free_test_runtime(opts, state);
    opts = NULL;
    state = NULL;

    // Test 3: double cleanup is idempotent (no crash or double-free).
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }

    dsd_engine_cleanup(opts, state);
    dsd_engine_cleanup(opts, state);

    rc |= expect_true("idempotent-audio_out_stream", opts->audio_out_stream == NULL);
    rc |= expect_true("idempotent-audio_out_streamR", opts->audio_out_streamR == NULL);
    rc |= expect_true("idempotent-audio_raw_out", opts->audio_raw_out == NULL);
    rc |= expect_true("idempotent-audio_in_stream", opts->audio_in_stream == NULL);

    free_test_runtime(opts, state);

    // Test 4: cleanup forgets the received tone and frees its detector.
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    rc |= test_cleanup_forgets_received_tone(opts, state);
    free_test_runtime(opts, state);

    // Test 5: the NXDN exit summary of a paused trunk scan's manual session (issue #671, B25).
    rc |= test_cleanup_nxdn_summary_under_trunk_scan();

    // Test 6: the exit autosave right after a -Y pause (issue #671, D7).
#ifdef DSD_NEO_TEST_REFUSED_PPM_WRAP
    rc |= test_cleanup_keeps_a_refused_ppm_in_the_file();
#endif
    rc |= test_cleanup_autosaves_a_paused_scan();
    rc |= test_cleanup_no_autosave_through_a_session_variable();

    // Test 7: the exit autosave of an I/Q replay session keeps the loaded config's [input] (issue #743, B1).
    rc |= test_cleanup_autosaves_a_replay_with_the_loaded_input();

    // Test 8: the session boundary clears the M17 lost-end fallback (issue #890).
    rc |= test_session_boundary_clears_the_m17_lost_end_fallback();

    // Test 9: the exit summary's voice error totals past 32 bits (issue #1122).
    rc |= test_cleanup_prints_long_sessions_voice_errors();

    if (rc == 0) {
        printf("ENGINE_CLEANUP_AUDIO: OK\n");
    }
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
