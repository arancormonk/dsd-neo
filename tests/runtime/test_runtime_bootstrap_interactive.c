// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-unix.Errno)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/frontend_types.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/scan_options.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>

#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#endif
#include "answer_line.h"
#include "console_line_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"

#ifndef DSD_RUNTIME_HAS_TERMINAL_UI
#define DSD_RUNTIME_HAS_TERMINAL_UI 1
#endif

#if DSD_RUNTIME_HAS_TERMINAL_UI
#define EXPECTED_DEFAULT_FRONTEND DSD_FRONTEND_TERMINAL
#else
#define EXPECTED_DEFAULT_FRONTEND DSD_FRONTEND_NONE
#endif

static int g_isatty = 1;
static int g_config_available = 1;
static dsdneoRuntimeConfig g_config;
static int g_config_init_calls;
static dsdneoUserDecodeMode g_last_decode_mode = DSDCFG_MODE_UNSET;
static dsdDecodePresetProfile g_last_decode_profile = DSD_DECODE_PRESET_PROFILE_CONFIG;
static int g_audio_input_calls;
static int g_audio_output_calls;
/* The stderr line state when the wizard called the output chooser, right after its question was answered. */
static int g_state_at_output_chooser = -1;
static int g_chan_import_calls;
static int g_group_import_calls;
static int g_chan_import_rc;
static int g_setup_rc; /* what the last scripted run of the wizard returned */
static int g_group_import_rc;

/* Whether the setup said that the command line held no arguments; --interactive-setup is one. */
static int g_said_no_arguments;

void
dsd_neo_log_write(dsd_neo_log_level_t level, const char* format, ...) {
    if (strstr(format, "No CLI arguments") != NULL) {
        g_said_no_arguments = 1;
    }
    (void)level;
}

int
dsd_isatty(int fd) {
    (void)fd;
    return g_isatty;
}

void
dsd_neo_config_init(void) {
    ++g_config_init_calls;
    g_config_available = 1;
    DSD_MEMSET(&g_config, 0, sizeof g_config);
}

const dsdneoRuntimeConfig*
dsd_neo_get_config(void) {
    return g_config_available ? &g_config : NULL;
}

int
dsd_apply_decode_mode_preset(dsdneoUserDecodeMode mode, dsdDecodePresetProfile profile, dsd_opts* opts,
                             dsd_state* state) {
    (void)opts;
    (void)state;
    g_last_decode_mode = mode;
    g_last_decode_profile = profile;
    return 0;
}

/* The preset's starting timing (RUNTIME_DECODE_MODE tests the rule): the wizard asks for it after the preset, and the
   stub keeps the mode it was asked for and the timing it found, which the wizard must not have scaled for a rate. */
static int g_start_timing_calls;
static dsdneoUserDecodeMode g_start_timing_mode;
static int g_start_timing_found_sps;
static int g_start_timing_found_center;
static int g_start_timing_found_symbol_rate_hz; /* the recorded symbol rate the stub was given, and keeps */

int
dsd_decode_mode_set_start_symbol_timing(dsdneoUserDecodeMode mode, const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    ++g_start_timing_calls;
    g_start_timing_mode = mode;
    g_start_timing_found_sps = state->samplesPerSymbol;
    g_start_timing_found_center = state->symbolCenter;
    g_start_timing_found_symbol_rate_hz = state->symbol_timing_symbol_rate_hz;
    return 1;
}

/* The shared pre-open rule (RUNTIME_DECODE_MODE tests it) stands in here for the input specs the wizard writes: it
   records the input it was asked about, so a case can tell the wizard asked about the source it configured. */
static char g_iq_asked_dev[sizeof(((dsd_opts*)0)->audio_in_dev)];
static int g_iq_asked_calls;

int
dsd_decode_mode_input_spec_is_iq(const dsd_opts* opts) {
    ++g_iq_asked_calls;
    DSD_SNPRINTF(g_iq_asked_dev, sizeof g_iq_asked_dev, "%s", opts ? opts->audio_in_dev : "");
    return opts && (strncmp(opts->audio_in_dev, "rtl:", 4) == 0 || strncmp(opts->audio_in_dev, "rtltcp:", 7) == 0);
}

/* TETRA's pre-open rule as the runtime has it (RUNTIME_DECODE_MODE tests it): an I/Q spec, or a symbol capture file. */
int
dsd_decode_mode_runs_on_input_spec(dsdneoUserDecodeMode mode, const dsd_opts* opts) {
    if (mode != DSDCFG_MODE_TETRA) {
        return 1;
    }
    const char* ext = opts ? strrchr(opts->audio_in_dev, '.') : NULL;
    const int symbols = ext && (strcmp(ext, ".bin") == 0 || strcmp(ext, ".raw") == 0 || strcmp(ext, ".sym") == 0);
    return opts
           && (strncmp(opts->audio_in_dev, "rtl:", 4) == 0 || strncmp(opts->audio_in_dev, "rtltcp:", 7) == 0
               || symbols);
}

void
dsd_bootstrap_choose_audio_input(dsd_opts* opts) {
    ++g_audio_input_calls;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse:stub-input");
}

void
dsd_bootstrap_choose_audio_output(dsd_opts* opts) {
    ++g_audio_output_calls;
    g_state_at_output_chooser = (int)dsd_console_test_state();
    DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse:stub-output");
}

int
dsd_stat_path(const char* path, dsd_stat_t* st) {
    if (!path || !st) {
        errno = EINVAL;
        return -1;
    }
    if (strcmp(path, "chan.csv") != 0 && strcmp(path, "group.csv") != 0) {
        errno = ENOENT;
        return -1;
    }
    DSD_MEMSET(st, 0, sizeof *st);
#if DSD_PLATFORM_WIN_NATIVE
    st->st_mode = _S_IFREG; /* S_IFREG is a non-standard name the strict CRT hides */
#else
    st->st_mode = S_IFREG;
#endif
    return 0;
}

int
dsd_stat_is_regular(const dsd_stat_t* st) {
#if DSD_PLATFORM_WIN_NATIVE
    return st && (st->st_mode & _S_IFMT) == _S_IFREG; /* the Windows CRT has no S_ISREG() */
#else
    return st && S_ISREG(st->st_mode);
#endif
}

int
csvChanImport(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    ++g_chan_import_calls;
    return g_chan_import_rc;
}

void
dsd_scan_option_baseline_configured(const dsd_opts* opts, const dsd_state* state, dsd_scan_option_baseline* out) {
    (void)opts;
    (void)state;
    DSD_MEMSET(out, 0, sizeof(*out));
}

void
csvChanWarnUnreachableNames(const dsd_state* rows, const struct dsd_scan_option_baseline* baseline) {
    (void)rows;
    (void)baseline;
}

int
csvGroupImport(const dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    ++g_group_import_calls;
    return g_group_import_rc;
}

static void
reset_harness(void) {
    g_isatty = 1;
    g_config_available = 1;
    DSD_MEMSET(&g_config, 0, sizeof g_config);
    g_config_init_calls = 0;
    g_last_decode_mode = DSDCFG_MODE_UNSET;
    g_last_decode_profile = DSD_DECODE_PRESET_PROFILE_CONFIG;
    g_start_timing_calls = 0;
    g_start_timing_mode = DSDCFG_MODE_UNSET;
    g_start_timing_found_sps = 0;
    g_start_timing_found_center = 0;
    g_start_timing_found_symbol_rate_hz = 0;
    g_audio_input_calls = 0;
    g_audio_output_calls = 0;
    g_state_at_output_chooser = -1;
    g_chan_import_calls = 0;
    g_group_import_calls = 0;
    g_chan_import_rc = 0;
    g_group_import_rc = 0;
    g_setup_rc = 0;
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
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

#if !defined(_WIN32)
typedef int (*bootstrap_interactive_fn)(dsd_opts* opts, dsd_state* state);

/*
 * Point stdin at a script and run the wizard.
 *
 * freopen() rather than dup2() over fd 0: dup2 leaves whatever glibc had already
 * buffered for stdin in place, so the wizard's first reads can come from the
 * process's real stdin instead of the script. That is invisible when the harness
 * inherits /dev/null and turns into shifted answers when it inherits a pipe, as
 * it does under CTest on some hosts. freopen resets the stream itself, so the
 * result no longer depends on what the caller's stdin happened to be.
 */
static int
with_stdin_text(const char* text, bootstrap_interactive_fn fn, dsd_opts* opts, dsd_state* state) {
    char path[] = "dsd_neo_bootstrap_stdin_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "mkstemp failed: %s\n", strerror(errno));
        return 1;
    }

    size_t len = strlen(text);
    while (len > 0) {
        ssize_t written = write(fd, text, len);
        if (written <= 0) {
            DSD_FPRINTF(stderr, "write(script) failed: %s\n", strerror(errno));
            close(fd);
            unlink(path);
            return 1;
        }
        text += (size_t)written;
        len -= (size_t)written;
    }
    close(fd);

    if (!freopen(path, "r", stdin)) {
        DSD_FPRINTF(stderr, "freopen(script, stdin) failed: %s\n", strerror(errno));
        unlink(path);
        return 1;
    }

    g_setup_rc = fn(opts, state);

    int rc = 0;
    if (!freopen("/dev/null", "r", stdin)) {
        DSD_FPRINTF(stderr, "freopen(/dev/null, stdin) failed: %s\n", strerror(errno));
        rc = 1;
    }
    unlink(path);
    return rc;
}

/* with_stdin_text(), with what the wizard wrote on stderr in @p err (empty when it could not be captured). */
/* with_stdin_text() with what it wrote on stderr in @p err, through a pipe (no file: this test stubs the platform's
   file layer, so the shared capture helper cannot link here). The wizard's few prompt lines fit the pipe's buffer. */
static int
with_stdin_text_capturing_stderr(const char* text, bootstrap_interactive_fn fn, dsd_opts* opts, dsd_state* state,
                                 char* err, size_t err_size) {
    err[0] = '\0';
    int fds[2];
    if (pipe(fds) != 0) {
        return 1;
    }
    (void)fflush(stderr);
    const int saved = dup(STDERR_FILENO);
    if (saved < 0 || dup2(fds[1], STDERR_FILENO) < 0) {
        close(fds[0]);
        close(fds[1]);
        if (saved >= 0) {
            close(saved);
        }
        return 1;
    }
    close(fds[1]);
    const int rc = with_stdin_text(text, fn, opts, state);
    (void)fflush(stderr);
    (void)dup2(saved, STDERR_FILENO); /* closes the pipe's last write end: the read below ends */
    close(saved);
    size_t used = 0U;
    for (;;) {
        const ssize_t n = read(fds[0], err + used, err_size - 1U - used);
        if (n <= 0) {
            break;
        }
        used += (size_t)n;
        if (used + 1U >= err_size) {
            break;
        }
    }
    err[used] = '\0';
    close(fds[0]);
    return rc;
}

static int
test_pulse_defaults_apply_decode_and_ncurses(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    rc |= with_stdin_text("\n4\n\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_int("pulse-audio-input-calls", g_audio_input_calls, 1);
    rc |= expect_int("pulse-audio-output-calls", g_audio_output_calls, 1);
    rc |= expect_str("pulse-audio-in", opts.audio_in_dev, "pulse:stub-input");
    rc |= expect_str("pulse-audio-out", opts.audio_out_dev, "pulse:stub-output");
    rc |= expect_int("pulse-decode-mode", g_last_decode_mode, DSDCFG_MODE_DMR);
    rc |= expect_int("pulse-decode-profile", g_last_decode_profile, DSD_DECODE_PRESET_PROFILE_INTERACTIVE);
    rc |= expect_int("pulse-ncurses-default", opts.frontend_kind, EXPECTED_DEFAULT_FRONTEND);
    return rc;
}

/* The wizard's last entry, 16, is TETRA; the entries before it keep their numbers. TETRA needs an I/Q source or a
 * symbol capture file: on an RTL-SDR or a .bin capture it is taken, and on PulseAudio it is refused with the reason
 * and asked again, here answered with DMR. */
static int
test_tetra_entry_selects_tetra(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    rc |= with_stdin_text("2\n420.1M\n0\n22\n0\n72\n0\n1\n16\nn\nn\nn\nn\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("tetra-rtl-audio-in", opts.audio_in_dev, "rtl:0:420.1M:22:0:72:0:1");
    rc |= expect_int("tetra-decode-mode", g_last_decode_mode, DSDCFG_MODE_TETRA);
    rc |= expect_int("tetra-decode-profile", g_last_decode_profile, DSD_DECODE_PRESET_PROFILE_INTERACTIVE);
    rc |= expect_int("tetra-dmo-trunking-off", opts.trunk_enable, 0);
    rc |= expect_int("tetra-dmo-frontend-answered", opts.frontend_kind, DSD_FRONTEND_NONE);

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    rc |= with_stdin_text("4\ntetra.bin\n\n16\nn\nn\nn\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("tetra-symbol-capture-audio-in", opts.audio_in_dev, "tetra.bin");
    rc |= expect_int("tetra-symbol-capture-decode-mode", g_last_decode_mode, DSDCFG_MODE_TETRA);

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    rc |= with_stdin_text("\n16\n4\n\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_int("pulse-tetra-refused-then-dmr", g_last_decode_mode, DSDCFG_MODE_DMR);
    return rc;
}

/* Run the wizard on @p script with heap options and state, and check the input spec it wrote. */
static int
run_rtl_device_script(const char* tag, const char* script, const char* want_spec) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1U, sizeof *state);
    int rc = 1;
    if (opts && state) {
        reset_harness();
        rc = with_stdin_text(script, dsd_bootstrap_interactive, opts, state);
        rc |= expect_str(tag, opts->audio_in_dev, want_spec);
        rc |= expect_int(tag, g_last_decode_mode, DSDCFG_MODE_DMR);
    }
    free(state);
    free(opts);
    return rc;
}

/* The RTL-SDR question takes an index or a USB serial, read as `-i rtl:<dev>` reads it: a serial goes into the spec in
 * the explicit serial=<sn> form (so one of digits stays a serial), Enter is index 0, and an answer that names neither
 * (a ':' in it, a space at either end) says what to enter and asks again, never opening index 0 in its place. */
static int
test_rtl_device_takes_an_index_or_a_serial(void) {
    static const struct {
        const char* answers;
        const char* spec;
    } k_cases[] = {
        {"2\n", "rtl:2:851.375M:22:0:48:0:1"},
        {"\n", "rtl:0:851.375M:22:0:48:0:1"},
        {"00000001\n", "rtl:serial=00000001:851.375M:22:0:48:0:1"},
        {"serial=1090\n", "rtl:serial=1090:851.375M:22:0:48:0:1"},
        {"A:B\n SN\nSN 1\n", "rtl:serial=SN 1:851.375M:22:0:48:0:1"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        char script[256];
        DSD_SNPRINTF(script, sizeof script, "2\n851.375M\n%s22\n0\n48\n0\n1\n4\nn\nn\nn\n", k_cases[i].answers);
        rc |= run_rtl_device_script(k_cases[i].answers, script, k_cases[i].spec);
    }
    /* A pasted line longer than the wizard reads at once is one answer, refused whole: its tail (`1`) is dropped with
       it, never read as the next answer, and the question is asked again. */
    static const char k_head[] = "2\n851.375M\n";
    static const char k_tail[] = "1\n2\n22\n0\n48\n0\n1\n4\nn\nn\nn\n";
    const size_t long_len = 1023U;
    char* script = (char*)calloc(1U, sizeof k_head + long_len + sizeof k_tail);
    if (!script) {
        return 1;
    }
    DSD_MEMCPY(script, k_head, sizeof k_head - 1U);
    DSD_MEMSET(script + sizeof k_head - 1U, 'X', long_len);
    DSD_MEMCPY(script + sizeof k_head - 1U + long_len, k_tail, sizeof k_tail);
    rc |= run_rtl_device_script("overlong device answer", script, "rtl:2:851.375M:22:0:48:0:1");
    free(script);
    return rc;
}

/* TETRA is a trunked system (TMO) as well as direct mode (DMO): on an RTL-SDR or rtl_tcp source the wizard asks
 * whether it is trunked, as for the other trunk-capable entries, with No the default for direct mode; a Yes turns call
 * following on and takes the group list the follow policy reads. */
static int
test_tetra_entry_asks_about_trunking(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const char* input = "3\n"
                        "host.example\n"
                        "2345\n"
                        "420.1M\n"
                        "22\n"
                        "0\n"
                        "72\n"
                        "0\n"
                        "1\n"
                        "16\n"
                        "y\n"
                        "\n"
                        "group.csv\n"
                        "n\n"
                        "n\n"
                        "n\n"
                        "n\n";

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.scanner_mode = 1;
    rc |= with_stdin_text(input, dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("tetra-trunk-audio-in", opts.audio_in_dev, "rtltcp:host.example:2345:420.1M:22:0:72:0:1");
    rc |= expect_int("tetra-trunk-decode-mode", g_last_decode_mode, DSDCFG_MODE_TETRA);
    rc |= expect_int("tetra-trunk-enable", opts.trunk_enable, 1);
    rc |= expect_int("tetra-trunk-clears-scanner", opts.scanner_mode, 0);
    rc |= expect_int("tetra-trunk-channel-import-skipped", g_chan_import_calls, 0);
    rc |= expect_str("tetra-trunk-group-file", opts.group_in_file, "group.csv");
    rc |= expect_int("tetra-trunk-group-import", g_group_import_calls, 1);
    rc |= expect_int("tetra-trunk-allow-list-off", opts.trunk_use_allow_list, 0);
    rc |= expect_int("tetra-trunk-frontend-answered", opts.frontend_kind, DSD_FRONTEND_NONE);
    return rc;
}

static int
test_rtltcp_trunking_imports_group_allow_list_and_null_output(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const char* input = "3\n"
                        "host.example\n"
                        "2345\n"
                        "851.375M\n"
                        "30\n"
                        "-5\n"
                        "12\n"
                        "7\n"
                        "2\n"
                        "2\n"
                        "y\n"
                        "chan.csv\n"
                        "group.csv\n"
                        "y\n"
                        "n\n"
                        "y\n"
                        "n\n";

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    opts.scanner_mode = 1;
    rc |= with_stdin_text(input, dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("rtltcp-audio-in", opts.audio_in_dev, "rtltcp:host.example:2345:851.375M:30:-5:12:7:2");
    rc |= expect_int("rtltcp-decode-mode", g_last_decode_mode, DSDCFG_MODE_P25P1);
    rc |= expect_int("rtltcp-trunk-enable", opts.trunk_enable, 1);
    rc |= expect_int("rtltcp-trunk-clears-scanner", opts.scanner_mode, 0);
    rc |= expect_str("rtltcp-channel-file", opts.chan_in_file, "chan.csv");
    rc |= expect_str("rtltcp-group-file", opts.group_in_file, "group.csv");
    rc |= expect_int("rtltcp-channel-import", g_chan_import_calls, 1);
    rc |= expect_int("rtltcp-group-import", g_group_import_calls, 1);
    rc |= expect_int("rtltcp-allow-list", opts.trunk_use_allow_list, 1);
    rc |= expect_str("rtltcp-null-output", opts.audio_out_dev, "null");
    rc |= expect_int("rtltcp-audio-output-chooser", g_audio_output_calls, 0);
    rc |= expect_int("rtltcp-ncurses-disabled", opts.frontend_kind, DSD_FRONTEND_NONE);
    return rc;
}

/* A channel map that fails to import part way (issue #1037: a row's key file refused) has its earlier rows in the state,
   and the engine imports no map over one the state holds: the setup stops with the failure, as -C does, and asks
   nothing more; the start is refused. */
static int
test_rtltcp_trunking_stops_when_the_channel_map_fails(void) {
    const char* input = "3\n"
                        "host.example\n"
                        "2345\n"
                        "851.375M\n"
                        "30\n"
                        "-5\n"
                        "12\n"
                        "7\n"
                        "2\n"
                        "2\n"
                        "y\n"
                        "chan.csv\n"
                        "group.csv\n"
                        "y\n"
                        "n\n"
                        "y\n"
                        "n\n";

    int rc = 1;
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1U, sizeof *state);
    if (opts && state) {
        reset_harness();
        g_chan_import_rc = -1;
        rc = with_stdin_text(input, dsd_bootstrap_interactive, opts, state);
        rc |= expect_int("failed-map-setup-stops", g_setup_rc, -1);
        rc |= expect_int("failed-map-import-tried", g_chan_import_calls, 1);
        rc |= expect_int("failed-map-no-group-prompt", g_group_import_calls, 0);
        rc |= expect_str("failed-map-no-group-file", opts->group_in_file, "");
        rc |= expect_str("failed-map-no-output-asked", opts->audio_out_dev, "");

        /* The same answers with a map that imports run the setup to its end. */
        reset_harness();
        DSD_MEMSET(opts, 0, sizeof *opts);
        DSD_MEMSET(state, 0, sizeof *state);
        rc |= with_stdin_text(input, dsd_bootstrap_interactive, opts, state);
        rc |= expect_int("imported-map-setup-completes", g_setup_rc, 0);
        rc |= expect_int("imported-map-group-import", g_group_import_calls, 1);
        rc |= expect_str("imported-map-output-asked", opts->audio_out_dev, "null");
    }
    free(state);
    free(opts);
    return rc;
}

/* AM (issue #524) is offered for the I/Q sources: on PulseAudio it is refused with the reason and asked again, here
 * answered with DMR; on an RTL-SDR source it is taken. */
static int
test_am_entry_needs_an_iq_source(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    g_iq_asked_calls = 0;
    rc |= with_stdin_text("\n15\n4\n\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_int("pulse-am-refused-then-dmr", g_last_decode_mode, DSDCFG_MODE_DMR);
    rc |= expect_int("pulse-am-asked-the-shared-rule", g_iq_asked_calls, 1);
    rc |= expect_str("pulse-am-asked-about-the-chosen-input", g_iq_asked_dev, "pulse:stub-input");

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    const char* rtl = "2\n"
                      "118.1M\n"
                      "0\n"
                      "22\n"
                      "0\n"
                      "48\n"
                      "0\n"
                      "1\n"
                      "15\n"
                      "n\n"
                      "n\n"
                      "n\n";
    rc |= with_stdin_text(rtl, dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("rtl-am-audio-in", opts.audio_in_dev, "rtl:0:118.1M:22:0:48:0:1");
    rc |= expect_int("rtl-am-decode-mode", g_last_decode_mode, DSDCFG_MODE_AM);
    rc |= expect_int("rtl-am-decode-profile", g_last_decode_profile, DSD_DECODE_PRESET_PROFILE_INTERACTIVE);

    /* The wizard asks the rule the CLI applies (dsd_decode_mode_input_spec_is_iq()) about the input it configured:
     * an rtl_tcp source with no centre frequency given takes AM; a TCP audio source does not. */
    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    rc |= with_stdin_text("3\n\n\n\n15\nn\nn\nn\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("rtltcp-am-audio-in", opts.audio_in_dev, "rtltcp:127.0.0.1:1234");
    rc |= expect_str("rtltcp-am-asked-about-the-configured-input", g_iq_asked_dev, "rtltcp:127.0.0.1:1234");
    rc |= expect_int("rtltcp-am-decode-mode", g_last_decode_mode, DSDCFG_MODE_AM);

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    rc |= with_stdin_text("5\n\n\n15\n4\nn\nn\nn\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("tcp-am-audio-in", opts.audio_in_dev, "tcp:127.0.0.1:7355");
    rc |= expect_int("tcp-am-refused-then-dmr", g_last_decode_mode, DSDCFG_MODE_DMR);
    return rc;
}

/* TETRA decodes at a DSP bandwidth of 72 kHz alone, which the setup asks for before the mode, proposing 48: chosen on a
 * radio at another one, it gets 72 in the spec and in the options, and that is said. A spec that was typed as a file stays,
 * whatever its third field from the end is, and what TETRA needs is said. Any other source and any other mode keep what
 * was answered. */
typedef struct {
    const char* tag;
    const char* script;
    const char* want_spec;
    int found_bw_khz; /* in the options, which an rtl_tcp source without a frequency keeps */
    int want_bw_khz;
    int want_source;
    const char* want_said; /* after the sentence's beginning; NULL for no sentence */
} tetra_bandwidth_case;

static int
test_tetra_entry_sets_its_dsp_bandwidth(void) {
    static const char k_need[] = "TETRA needs a DSP bandwidth of 72 kHz";
    static const char k_is_set[] = ": it is set to that.\n";
    static const char k_is_not_there[] = ", which this input does not have.\n";
    static const tetra_bandwidth_case cases[] = {
        {"rtl-proposed-48k", "2\n420.1M\n0\n22\n-3\n\n-40\n2\n16\nn\nn\nn\nn\n", "rtl:0:420.1M:22:-3:72:-40:2", 48, 72,
         DSD_RTL_DSP_BW_SOURCE_EXPLICIT, k_is_set},
        {"rtl-serial-24k", "2\n420.1M\nserial=1090\n22\n0\n24\n0\n1\n16\nn\nn\nn\nn\n",
         "rtl:serial=1090:420.1M:22:0:72:0:1", 48, 72, DSD_RTL_DSP_BW_SOURCE_EXPLICIT, k_is_set},
        {"rtl-72k", "2\n420.1M\n0\n22\n0\n72\n0\n1\n16\nn\nn\nn\nn\n", "rtl:0:420.1M:22:0:72:0:1", 48, 72,
         DSD_RTL_DSP_BW_SOURCE_EXPLICIT, NULL},
        {"rtltcp-48k", "3\nhost.example\n2345\n420.1M\n22\n0\n48\n0\n1\n16\nn\nn\nn\nn\n",
         "rtltcp:host.example:2345:420.1M:22:0:72:0:1", 48, 72, DSD_RTL_DSP_BW_SOURCE_EXPLICIT, k_is_set},
        {"rtltcp-no-freq", "3\n\n\n\n16\nn\nn\nn\nn\n", "rtltcp:127.0.0.1:1234", 48, 72, DSD_RTL_DSP_BW_SOURCE_PRESET,
         k_is_set},
        {"rtltcp-no-freq-72k", "3\n\n\n\n16\nn\nn\nn\nn\n", "rtltcp:127.0.0.1:1234", 72, 72,
         DSD_RTL_DSP_BW_SOURCE_DEFAULT, NULL},
        {"typed-without-one", "4\nrtltcp:host.example:1234:450M\n\n16\nn\nn\nn\n", "rtltcp:host.example:1234:450M", 48,
         48, DSD_RTL_DSP_BW_SOURCE_DEFAULT, NULL},
        {"typed-48k", "4\nrtltcp:host.example:1234:450M:22:0:48\n\n16\nn\nn\nn\n",
         "rtltcp:host.example:1234:450M:22:0:48", 48, 48, DSD_RTL_DSP_BW_SOURCE_DEFAULT, k_is_not_there},
        {"typed-72k", "4\nrtl:0:450M:22:0:72\n\n16\nn\nn\nn\n", "rtl:0:450M:22:0:72", 48, 48,
         DSD_RTL_DSP_BW_SOURCE_DEFAULT, NULL},
        {"no-radio", "4\ntetra.bin\n\n16\nn\nn\nn\n", "tetra.bin", 48, 48, DSD_RTL_DSP_BW_SOURCE_DEFAULT, NULL},
        {"another-mode", "2\n420.1M\n0\n22\n0\n\n0\n1\n4\nn\nn\nn\nn\n", "rtl:0:420.1M:22:0:48:0:1", 48, 48,
         DSD_RTL_DSP_BW_SOURCE_EXPLICIT, NULL},
    };
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static char said[16384];
    char tag[96];

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        reset_harness();
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.rtl_dsp_bw_khz = cases[i].found_bw_khz;
        rc |= with_stdin_text_capturing_stderr(cases[i].script, dsd_bootstrap_interactive, &opts, &state, said,
                                               sizeof said);
        DSD_SNPRINTF(tag, sizeof tag, "tetra-%s-audio-in", cases[i].tag);
        rc |= expect_str(tag, opts.audio_in_dev, cases[i].want_spec);
        DSD_SNPRINTF(tag, sizeof tag, "tetra-%s-dsp-bw", cases[i].tag);
        rc |= expect_int(tag, opts.rtl_dsp_bw_khz, cases[i].want_bw_khz);
        DSD_SNPRINTF(tag, sizeof tag, "tetra-%s-dsp-bw-source", cases[i].tag);
        rc |= expect_int(tag, opts.rtl_dsp_bw_source, cases[i].want_source);
        DSD_SNPRINTF(tag, sizeof tag, "tetra-%s-said", cases[i].tag);
        const char* need = strstr(said, k_need);
        const char* want = cases[i].want_said;
        rc |= expect_int(tag, need != NULL, want != NULL);
        if (need != NULL && want != NULL) {
            rc |= expect_int(tag, strncmp(need + sizeof k_need - 1U, want, strlen(want)), 0);
        }
    }
    return rc;
}

/* AM's channel has to fit the DSP bandwidth the source runs at (issue #524), which startup holds it to before the device
 * opens. At 4 or 6 kHz no AM width fits, so the pick is refused and asked again, here answered with Analog; at 8 kHz
 * the 6 kHz default fits. A configured AM width is held the same way, and a bandwidth startup does not run (5) runs at
 * 48 kHz, where AM fits. The bandwidth the wizard read stays in the options with the spec it wrote: 72 kHz among them,
 * and the prompt holds a larger figure to it. */
typedef struct {
    const char* tag;
    const char* script;
    int am_width_hz;
    int want_bw_khz;
    dsdneoUserDecodeMode want_mode;
} am_bandwidth_case;

static int
test_am_entry_needs_a_dsp_bandwidth_that_fits(void) {
    static const am_bandwidth_case cases[] = {
        {"rtl-6k-default-refused", "2\n118.1M\n0\n22\n0\n6\n0\n1\n15\n14\nn\nn\nn\n", 0, 6, DSDCFG_MODE_ANALOG},
        {"rtl-8k-default-taken", "2\n118.1M\n0\n22\n0\n8\n0\n1\n15\nn\nn\nn\n", 0, 8, DSDCFG_MODE_AM},
        {"rtltcp-4k-default-refused", "3\n\n\n118.1M\n22\n0\n4\n0\n1\n15\n14\nn\nn\nn\n", 0, 4, DSDCFG_MODE_ANALOG},
        {"rtl-12k-10k-width-refused", "2\n118.1M\n0\n22\n0\n12\n0\n1\n15\n14\nn\nn\nn\n", 10000, 12,
         DSDCFG_MODE_ANALOG},
        {"rtl-16k-10k-width-taken", "2\n118.1M\n0\n22\n0\n16\n0\n1\n15\nn\nn\nn\n", 10000, 16, DSDCFG_MODE_AM},
        {"rtl-unsupported-5k-runs-at-48k", "2\n118.1M\n0\n22\n0\n5\n0\n1\n15\nn\nn\nn\n", 0, 48, DSDCFG_MODE_AM},
        /* 72 kHz (TETRA's) is offered and kept; a figure past it is held to it. */
        {"rtl-72k-taken", "2\n118.1M\n0\n22\n0\n72\n0\n1\n15\nn\nn\nn\n", 0, 72, DSDCFG_MODE_AM},
        {"rtltcp-100k-held-to-72k", "3\n\n\n118.1M\n22\n0\n100\n0\n1\n15\nn\nn\nn\n", 0, 72, DSDCFG_MODE_AM},
    };
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    char tag[96];

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        reset_harness();
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        opts.rtl_dsp_bw_khz = 48;
        opts.analog_am_bandwidth_hz = cases[i].am_width_hz;
        g_iq_asked_calls = 0;
        rc |= with_stdin_text(cases[i].script, dsd_bootstrap_interactive, &opts, &state);
        DSD_SNPRINTF(tag, sizeof tag, "%s-decode-mode", cases[i].tag);
        rc |= expect_int(tag, g_last_decode_mode, cases[i].want_mode);
        DSD_SNPRINTF(tag, sizeof tag, "%s-dsp-bw", cases[i].tag);
        rc |= expect_int(tag, opts.rtl_dsp_bw_khz, cases[i].want_bw_khz);
        DSD_SNPRINTF(tag, sizeof tag, "%s-asked-about-the-input", cases[i].tag);
        rc |= expect_int(tag, g_iq_asked_calls, 1);
    }

    /* An rtl_tcp source given no centre frequency keeps the DSP bandwidth the options hold, and AM is held to it. */
    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.rtl_dsp_bw_khz = 6;
    rc |= with_stdin_text("3\n\n\n\n15\n14\nn\nn\nn\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("rtltcp-no-freq-audio-in", opts.audio_in_dev, "rtltcp:127.0.0.1:1234");
    rc |= expect_int("rtltcp-no-freq-6k-refused", g_last_decode_mode, DSDCFG_MODE_ANALOG);
    rc |= expect_int("rtltcp-no-freq-keeps-dsp-bw", opts.rtl_dsp_bw_khz, 6);
    return rc;
}

static int
test_tcp_trunking_enables_default_rigctl_and_skips_missing_csv(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const char* input = "5\n"
                        "\n"
                        "9999\n"
                        "13\n"
                        "y\n"
                        "missing-chan.csv\n"
                        "missing-group.csv\n"
                        "n\n"
                        "n\n"
                        "\n";

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    rc |= with_stdin_text(input, dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("tcp-audio-in", opts.audio_in_dev, "tcp:127.0.0.1:9999");
    rc |= expect_int("tcp-decode-mode", g_last_decode_mode, DSDCFG_MODE_TDMA);
    rc |= expect_int("tcp-trunk-enable", opts.trunk_enable, 1);
    rc |= expect_int("tcp-use-rigctl", opts.use_rigctl, 1);
    rc |= expect_int("tcp-rigctl-port", opts.rigctlportno, 4532);
    rc |= expect_int("tcp-channel-import-skipped", g_chan_import_calls, 0);
    rc |= expect_int("tcp-group-import-skipped", g_group_import_calls, 0);
    rc |= expect_str("tcp-no-null-output", opts.audio_out_dev, "");
    rc |= expect_int("tcp-ncurses-default", opts.frontend_kind, EXPECTED_DEFAULT_FRONTEND);
    return rc;
}

static int
test_udp_eof_uses_socket_defaults_and_default_pulse_output(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    rc |= with_stdin_text("6\n", dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("udp-default-audio-in", opts.audio_in_dev, "udp:127.0.0.1:7355");
    rc |= expect_int("udp-default-decode-mode", g_last_decode_mode, DSDCFG_MODE_AUTO);
    rc |= expect_int("udp-default-audio-output", g_audio_output_calls, 1);
    rc |= expect_str("udp-default-audio-out", opts.audio_out_dev, "pulse:stub-output");
    rc |= expect_int("udp-default-ncurses", opts.frontend_kind, EXPECTED_DEFAULT_FRONTEND);
    return rc;
}

/* Issue #947: a file path that names an input a file input cannot start (the IF audio input, an I/Q stream or replay,
   its scheme in any case) is asked for again, as the start would open that input instead; ./ifaudio is a file. */
static int
test_file_input_refuses_an_input_spec(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1U, sizeof *state);
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        return 1;
    }
    const char* input = "4\n"
                        "IFAUDIO\n"
                        "iqtcp:127.0.0.1:1:48000:cu8\n"
                        "./ifaudio\n"
                        "\n"
                        "14\n"
                        "n\n"
                        "n\n"
                        "n\n";
    reset_harness();
    rc |= with_stdin_text(input, dsd_bootstrap_interactive, opts, state);
    rc |= expect_str("file-input-spec-asked-again", opts->audio_in_dev, "./ifaudio");
    free(opts);
    free(state);
    return rc;
}

/* Issue #1037: a file path starting with '-' other than '-' names no input ('-' alone is stdin) and is asked for again;
   ./-P is the file of that name, and '-' is stdin. Before, -P was taken as the file input. */
static int
test_file_input_refuses_a_dash_name(void) {
    static const struct {
        const char* script;
        const char* want;
    } cases[] = {
        {"4\n-P\n--x\n./-P\n\n14\nn\nn\nn\n", "./-P"},
        {"4\n-P\n-\n\n14\nn\nn\nn\n", "-"},
    };

    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1U, sizeof *state);
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        return 1;
    }
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        DSD_MEMSET(opts, 0, sizeof *opts);
        DSD_MEMSET(state, 0, sizeof *state);
        reset_harness();
        static char err[8192];
        rc |=
            with_stdin_text_capturing_stderr(cases[i].script, dsd_bootstrap_interactive, opts, state, err, sizeof err);
        rc |= expect_str("file-input-dash-name-asked-again", opts->audio_in_dev, cases[i].want);
        if (strstr(err, "\"-P\" does not open as a file here; for a file of that name, enter ./-P") == NULL) {
            DSD_FPRINTF(stderr, "file-input-dash-name: the reprompt says:\n%s\n", err);
            rc |= 1;
        }
    }
    rc |= expect_int("setup-says-no-arguments", g_said_no_arguments, 0);
    free(opts);
    free(state);
    return rc;
}

static int
test_file_input_applies_clamped_low_sample_rate(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const char* input = "4\n"
                        "capture.raw\n"
                        "1\n"
                        "14\n"
                        "n\n"
                        "n\n"
                        "n\n";

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.samplesPerSymbol = 10;
    state.symbolCenter = 4;
    state.symbol_timing_symbol_rate_hz = 1234;

    rc |= with_stdin_text(input, dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("file-audio-in", opts.audio_in_dev, "capture.raw");
    rc |= expect_int("file-clamped-sample-rate", opts.wav_sample_rate, 8000);
    rc |= expect_int("file-effective-sample-rate", dsd_opts_effective_input_rate(&opts), 48000);
    rc |= expect_int("file-samples-per-symbol", state.samplesPerSymbol, 10);
    rc |= expect_int("file-symbol-center", state.symbolCenter, 4);
    rc |= expect_int("file-recorded-symbol-rate", state.symbol_timing_symbol_rate_hz, 1234);
    rc |= expect_int("file-decode-mode", g_last_decode_mode, DSDCFG_MODE_ANALOG);
    rc |= expect_str("file-output-left-empty", opts.audio_out_dev, "");
    rc |= expect_int("file-ncurses-disabled", opts.frontend_kind, DSD_FRONTEND_NONE);
    return rc;
}

/* Issue #1027: the wizard's file rate sets the rate and nothing else. The symbol timing stays in 48 kHz units for the
   file's open to convert once (it used to be scaled here, then overwritten by the preset's 48 kHz values, or scaled
   again by the file's header); the preset chosen starts on its own timing, whatever preset the command line or the
   config gave before; and a config's staged file rate gives way to the rate entered, as it does to -s (the open
   prefers a staged rate, so the file used to open at the config's). */
static int
test_file_rate_leaves_the_timing_to_the_open(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    const char* input = "4\n"
                        "capture.pcm\n"
                        "96000\n"
                        "4\n"
                        "\n"
                        "\n"
                        "\n"
                        "\n";

    reset_harness();
    DSD_MEMSET(opts, 0, sizeof *opts);
    DSD_MEMSET(state, 0, sizeof *state);
    opts->wav_sample_rate = 48000;
    opts->wav_decimator = 48000;
    opts->staged_file_sample_rate = 11025; /* a loaded config's file_sample_rate */
    state->samplesPerSymbol = 20;          /* -fi on the command line, before the wizard */
    state->symbolCenter = 9;
    state->symbol_timing_rate_hz = 48000; /* as initState() and the command line leave it */
    state->symbol_timing_symbol_rate_hz = 1234;

    rc |= with_stdin_text(input, dsd_bootstrap_interactive, opts, state);
    rc |= expect_str("file-rate: input", opts->audio_in_dev, "capture.pcm");
    rc |= expect_int("file-rate: the rate entered", opts->wav_sample_rate, 96000);
    rc |= expect_int("file-rate: the staged config rate gives way", opts->staged_file_sample_rate, 0);
    rc |= expect_int("file-rate: the file opens at the rate entered", dsd_opts_requested_file_sample_rate(opts), 96000);
    rc |= expect_int("file-rate: decode mode", g_last_decode_mode, DSDCFG_MODE_DMR);
    rc |= expect_int("file-rate: the preset's timing asked for once", g_start_timing_calls, 1);
    rc |= expect_int("file-rate: for the preset chosen", g_start_timing_mode, DSDCFG_MODE_DMR);
    rc |= expect_int("file-rate: timing not scaled for the rate (sps)", g_start_timing_found_sps, 20);
    rc |= expect_int("file-rate: timing not scaled for the rate (centre)", g_start_timing_found_center, 9);
    rc |= expect_int("file-rate: the preset's timing is given the recorded symbol rate",
                     g_start_timing_found_symbol_rate_hz, 1234);
    rc |= expect_int("file-rate: nor after the preset (sps)", state->samplesPerSymbol, 20);
    rc |= expect_int("file-rate: nor after the preset (centre)", state->symbolCenter, 9);
    rc |= expect_int("file-rate: the timing is still recorded at 48 kHz", state->symbol_timing_rate_hz, 48000);
    rc |=
        expect_int("file-rate: the wizard leaves the recorded symbol rate", state->symbol_timing_symbol_rate_hz, 1234);

    free(opts);
    free(state);
    return rc;
}

static int
test_empty_file_path_falls_back_to_pulse_devices(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const char* input = "4\n"
                        "\n"
                        "4\n"
                        "n\n";

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    rc |= with_stdin_text(input, dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_int("empty-file-audio-input-calls", g_audio_input_calls, 1);
    rc |= expect_int("empty-file-audio-output-calls", g_audio_output_calls, 1);
    rc |= expect_str("empty-file-pulse-input", opts.audio_in_dev, "pulse:stub-input");
    rc |= expect_str("empty-file-pulse-output", opts.audio_out_dev, "pulse:stub-output");
    rc |= expect_int("empty-file-decode-mode", g_last_decode_mode, DSDCFG_MODE_DMR);
    rc |= expect_int("empty-file-ncurses-disabled", opts.frontend_kind, DSD_FRONTEND_NONE);
    return rc;
}

static int
test_rtl_input_formats_clamped_radio_options(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const char* input = "2\n"
                        "851.375M\n"
                        "999\n"
                        "-1\n"
                        "999\n"
                        "3\n"
                        "-1001\n"
                        "9\n"
                        "14\n"
                        "n\n"
                        "n\n"
                        "n\n";

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    rc |= with_stdin_text(input, dsd_bootstrap_interactive, &opts, &state);
    /* The device answer reads as -i reads its device field, never clamped: 999 is index 999, which the start judges
       against the dongles it finds (the index used to be clamped to 255, opening another dongle than the one named). */
    rc |= expect_str("rtl-clamped-audio-in", opts.audio_in_dev, "rtl:999:851.375M:0:200:4:-1000:3");
    rc |= expect_int("rtl-clamped-dsp-bw", opts.rtl_dsp_bw_khz, 4);
    rc |= expect_int("rtl-decode-mode", g_last_decode_mode, DSDCFG_MODE_ANALOG);
    rc |= expect_str("rtl-output-left-empty", opts.audio_out_dev, "");
    rc |= expect_int("rtl-ncurses-disabled", opts.frontend_kind, DSD_FRONTEND_NONE);
    return rc;
}

static int
test_invalid_prompt_values_use_documented_defaults(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const char* input = "bogus\n"
                        "bogus\n"
                        "maybe\n";

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    rc |= with_stdin_text(input, dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_str("invalid-default-pulse-input", opts.audio_in_dev, "pulse:stub-input");
    rc |= expect_str("invalid-default-pulse-output", opts.audio_out_dev, "pulse:stub-output");
    rc |= expect_int("invalid-default-decode-mode", g_last_decode_mode, DSDCFG_MODE_AUTO);
    rc |= expect_int("invalid-default-ncurses", opts.frontend_kind, EXPECTED_DEFAULT_FRONTEND);
    return rc;
}

static int
test_rtl_empty_frequency_falls_back_to_pulse_devices(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    const char* input = "2\n"
                        "\n"
                        "14\n"
                        "n\n";

    reset_harness();
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    rc |= with_stdin_text(input, dsd_bootstrap_interactive, &opts, &state);
    rc |= expect_int("rtl-empty-frequency-input-calls", g_audio_input_calls, 1);
    rc |= expect_int("rtl-empty-frequency-output-calls", g_audio_output_calls, 1);
    rc |= expect_str("rtl-empty-frequency-pulse-input", opts.audio_in_dev, "pulse:stub-input");
    rc |= expect_str("rtl-empty-frequency-pulse-output", opts.audio_out_dev, "pulse:stub-output");
    rc |= expect_int("rtl-empty-frequency-decode-mode", g_last_decode_mode, DSDCFG_MODE_ANALOG);
    rc |= expect_int("rtl-empty-frequency-ncurses-disabled", opts.frontend_kind, DSD_FRONTEND_NONE);
    return rc;
}
#endif

static int
test_non_tty_keeps_defaults(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    g_isatty = 0;
    g_config_available = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "sentinel-in");
    DSD_SNPRINTF(opts.audio_out_dev, sizeof opts.audio_out_dev, "%s", "sentinel-out");

    rc |= expect_int("non-tty-setup", dsd_bootstrap_interactive(&opts, &state), 0);
    rc |= expect_str("non-tty-audio-in", opts.audio_in_dev, "sentinel-in");
    rc |= expect_str("non-tty-audio-out", opts.audio_out_dev, "sentinel-out");
    rc |= expect_int("non-tty-config-init", g_config_init_calls, 0);
    rc |= expect_int("non-tty-decode-mode", g_last_decode_mode, DSDCFG_MODE_UNSET);
    return rc;
}

static int
test_config_no_bootstrap_skips_wizard(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    g_config.no_bootstrap_enable = 1;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    dsd_bootstrap_interactive(&opts, &state);
    rc |= expect_int("no-bootstrap-audio-input", g_audio_input_calls, 0);
    rc |= expect_int("no-bootstrap-audio-output", g_audio_output_calls, 0);
    rc |= expect_int("no-bootstrap-decode-mode", g_last_decode_mode, DSDCFG_MODE_UNSET);
    rc |= expect_int("no-bootstrap-ncurses", opts.frontend_kind, DSD_FRONTEND_NONE);
    return rc;
}

static int
test_missing_config_initializes_runtime_config(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;

    reset_harness();
    g_config_available = 0;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

#if !defined(_WIN32)
    rc |= with_stdin_text("\n1\nn\n", dsd_bootstrap_interactive, &opts, &state);
#else
    dsd_bootstrap_interactive(&opts, &state);
#endif
    rc |= expect_int("missing-config-init", g_config_init_calls, 1);
    return rc;
}

#if !defined(_WIN32)
/* A pseudo-terminal: the side the program sees (terminal) and the side a person types into (master). */
typedef struct {
    int master;
    int terminal;
} test_pty;

static int
test_pty_open(test_pty* p, int echo) {
    p->terminal = -1;
    p->master = posix_openpt(O_RDWR | O_NOCTTY);
    if (p->master < 0) {
        return -1;
    }
    const char* name = grantpt(p->master) == 0 && unlockpt(p->master) == 0 ? ptsname(p->master) : NULL;
    p->terminal = name != NULL ? open(name, O_RDWR | O_NOCTTY) : -1;
    struct termios mode;
    DSD_MEMSET(&mode, 0, sizeof mode);
    if (p->terminal < 0 || tcgetattr(p->terminal, &mode) != 0) {
        return -1;
    }
    if (echo) {
        mode.c_lflag |= ECHO;
    } else {
        mode.c_lflag &= ~(tcflag_t)ECHO;
    }
    return tcsetattr(p->terminal, TCSANOW, &mode);
}

static void
test_pty_close(test_pty* p) {
    if (p->terminal >= 0) {
        (void)close(p->terminal);
    }
    if (p->master >= 0) {
        (void)close(p->master);
    }
}

/* #1037: an answer read at a prompt closes the prompt's stderr line only when stdin and stderr are the same terminal
   and it echoes, and the read took the newline; otherwise the line stays open and the next diagnostic starts one
   (RUNTIME_BOOTSTRAP_AUDIO runs a whole prompt on a terminal). */
static int
test_answer_closes_the_line_only_on_an_echoing_terminal(void) {
    test_pty echoing = {-1, -1};
    test_pty silent = {-1, -1};
    test_pty other = {-1, -1};
    int rc = 0;
    const int opened =
        test_pty_open(&echoing, 1) == 0 && test_pty_open(&silent, 0) == 0 && test_pty_open(&other, 1) == 0;
    FILE* file = tmpfile();
    if (!opened || file == NULL) {
        DSD_FPRINTF(stderr, "no pseudo-terminal here: the answer line rows are skipped\n");
    } else {
        const int file_fd = fileno(file);
        rc |=
            expect_int("same echoing terminal", dsd_bootstrap_answer_echoed_on(echoing.terminal, echoing.terminal), 1);
        rc |= expect_int("echo off", dsd_bootstrap_answer_echoed_on(silent.terminal, silent.terminal), 0);
        rc |= expect_int("stderr in a file", dsd_bootstrap_answer_echoed_on(echoing.terminal, file_fd), 0);
        rc |= expect_int("stdin from a file", dsd_bootstrap_answer_echoed_on(file_fd, echoing.terminal), 0);
        rc |= expect_int("two terminals", dsd_bootstrap_answer_echoed_on(echoing.terminal, other.terminal), 0);
        /* Read at end of input (no newline taken): an open line stays open whatever the terminals. */
        dsd_console_test_set_state(DSD_CONSOLE_LINE_OPEN);
        dsd_bootstrap_answer_done(0);
        rc |= expect_int("end of input", (int)dsd_console_test_state(), (int)DSD_CONSOLE_LINE_OPEN);
        dsd_console_test_set_state(DSD_CONSOLE_LINE_CLOSED);
    }
    if (file != NULL) {
        (void)fclose(file);
    }
    test_pty_close(&echoing);
    test_pty_close(&silent);
    test_pty_close(&other);
    return rc;
}

/* The terminal modes a test PTY is opened in. */
enum { PTY_ECHO_OFF = 0, PTY_ECHO_ON = 1, PTY_ECHONL = 2, PTY_ECHONL_RAW = 3 };

/* Set @p p's terminal to one of the modes above. 0 on success. */
static int
test_pty_set_mode(const test_pty* p, int mode_kind) {
    struct termios mode;
    if (tcgetattr(p->terminal, &mode) != 0) {
        return -1;
    }
    mode.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
    mode.c_lflag |= ICANON;
    if (mode_kind == PTY_ECHO_ON) {
        mode.c_lflag |= ECHO;
    } else if (mode_kind == PTY_ECHONL) {
        mode.c_lflag |= ECHONL;
    } else if (mode_kind == PTY_ECHONL_RAW) {
        mode.c_lflag |= ECHONL;
        mode.c_lflag &= ~(tcflag_t)ICANON;
    }
    return tcsetattr(p->terminal, TCSANOW, &mode);
}

/* #1037 review: a canonical terminal with ECHO off but ECHONL on still echoes the newline; without ICANON it does
   not. */
static int
test_answer_closes_the_line_on_a_newline_echo(void) {
    test_pty pty = {-1, -1};
    int rc = 0;
    if (test_pty_open(&pty, 0) != 0) {
        DSD_FPRINTF(stderr, "no pseudo-terminal here: the ECHONL rows are skipped\n");
    } else {
        rc |= expect_int("ECHONL mode set", test_pty_set_mode(&pty, PTY_ECHONL), 0);
        rc |= expect_int("canonical ECHONL", dsd_bootstrap_answer_echoed_on(pty.terminal, pty.terminal), 1);
        rc |= expect_int("raw mode set", test_pty_set_mode(&pty, PTY_ECHONL_RAW), 0);
        rc |= expect_int("ECHONL without ICANON", dsd_bootstrap_answer_echoed_on(pty.terminal, pty.terminal), 0);
    }
    test_pty_close(&pty);
    return rc;
}

#if defined(TIOCGDEV) && defined(TIOCSCTTY)
/* #1037 review: stderr on /dev/tty (`2>/dev/tty`) and stdin on the terminal's own name are one terminal. The child
   makes the PTY its controlling terminal so /dev/tty names it, and reports through its exit status. */
static int
test_answer_sees_the_controlling_terminal_alias(void) {
    test_pty pty = {-1, -1};
    if (test_pty_open(&pty, 1) != 0) {
        test_pty_close(&pty);
        DSD_FPRINTF(stderr, "no pseudo-terminal here: the /dev/tty row is skipped\n");
        return 0;
    }
    (void)fflush(stdout);
    (void)fflush(stderr);
    const pid_t child = fork();
    if (child == 0) {
        int status = 3;
        if (setsid() >= 0 && ioctl(pty.terminal, TIOCSCTTY, 0) == 0) {
            const int alias = open("/dev/tty", O_RDWR | O_NOCTTY);
            if (alias >= 0) {
                status = dsd_bootstrap_answer_echoed_on(pty.terminal, alias) == 1 ? 0 : 1;
                (void)close(alias);
            }
        }
        _exit(status);
    }
    int status = -1;
    const int waited = child > 0 && waitpid(child, &status, 0) == child;
    test_pty_close(&pty);
    if (!waited || !WIFEXITED(status)) {
        DSD_FPRINTF(stderr, "/dev/tty alias: the child did not finish\n");
        return 1;
    }
    if (WEXITSTATUS(status) == 3) {
        DSD_FPRINTF(stderr, "no controlling terminal could be set here: the /dev/tty row is skipped\n");
        return 0;
    }
    return expect_int("stdin on the PTY, stderr on /dev/tty", WEXITSTATUS(status), 0);
}
#endif

/* The person at the wizard's terminal: answers each question once it shows, "6" (UDP input) to the first, an
   overlong yes to "Use PulseAudio for output?" (the reader drains its tail and the newline), Enter to the rest. */
typedef struct {
    int master;
    char shown[16384];
    size_t used;
    size_t answered_to;
    int prompts;
    int failed;
    atomic_int done;
} wizard_typist;

static int
wizard_typist_write(const wizard_typist* t, const char* text) {
    const size_t len = strlen(text);
    return write(t->master, text, len) == (ssize_t)len ? 0 : -1;
}

static void*
wizard_typist_run(void* arg) {
    wizard_typist* t = (wizard_typist*)arg;
    int idle_ms = 0;
    while (atomic_load(&t->done) == 0) {
        struct pollfd pfd = {t->master, POLLIN, 0};
        const int ready = poll(&pfd, 1, 50);
        if (ready < 0) {
            t->failed = 1;
            break;
        }
        if (ready == 0) {
            idle_ms += 50;
            if (idle_ms >= 5000) {
                t->failed = 1;
                break;
            }
            continue;
        }
        idle_ms = 0;
        if (t->used + 1U >= sizeof t->shown) {
            t->failed = 1;
            break;
        }
        const ssize_t n = read(t->master, t->shown + t->used, sizeof t->shown - 1U - t->used);
        if (n <= 0) {
            t->failed = 1;
            break;
        }
        t->used += (size_t)n;
        t->shown[t->used] = '\0';
        for (;;) {
            const char* prompt_end = strstr(t->shown + t->answered_to, "]: ");
            if (prompt_end == NULL) {
                break;
            }
            t->answered_to = (size_t)(prompt_end - t->shown) + 3U;
            const char* line = t->shown + t->answered_to;
            while (line > t->shown && line[-1] != '\n') {
                line--;
            }
            char question[160];
            const size_t qlen =
                (size_t)(prompt_end - line) < sizeof question - 1U ? (size_t)(prompt_end - line) : sizeof question - 1U;
            DSD_MEMCPY(question, line, qlen);
            question[qlen] = '\0';
            const char* answer = "\n";
            if (t->prompts == 0) {
                answer = "6\n";
            } else if (strstr(question, "Use PulseAudio for output?") != NULL) {
                answer = "yyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyyy\n";
            }
            t->prompts++;
            if (wizard_typist_write(t, answer) != 0) {
                t->failed = 1;
                break;
            }
        }
        if (t->failed) {
            break;
        }
    }
    if (t->failed) {
        /* Wake the wizard whatever it waits on: end of input reads as the defaults. */
        (void)wizard_typist_write(t, "\n\n\n\n\n\n\n\n");
        (void)close(t->master);
        t->master = -1;
    }
    return NULL;
}

/* dsd_console_redirect() callback: points stderr's descriptor at *(const int*)ctx. */
static int
wizard_stderr_to_fd(const void* ctx) {
    return dup2(*(const int*)ctx, STDERR_FILENO) < 0 ? -1 : 0;
}

/* The wizard on a PTY in @p mode_kind: returns 0 and the stderr line state seen when the output chooser was called
   (-1: never called), 1 when the run failed, 2 when no PTY is available. */
static int
run_wizard_on_pty(int mode_kind, int* state_at_chooser) {
    static dsd_opts opts;
    static dsd_state state;
    static wizard_typist t;
    test_pty pty = {-1, -1};
    *state_at_chooser = -1;
    if (test_pty_open(&pty, 1) != 0 || test_pty_set_mode(&pty, mode_kind) != 0) {
        test_pty_close(&pty);
        return 2;
    }
    const char* name = ptsname(pty.master);
    int failed = name == NULL;
    const int saved_err = dup(STDERR_FILENO);
    dsd_console_line_state saved_state = DSD_CONSOLE_LINE_CLOSED;
    pthread_t person;
    int person_started = 0;
    DSD_MEMSET(&t, 0, sizeof t);
    t.master = pty.master;
    pty.master = -1;
    if (!failed && saved_err >= 0 && freopen(name, "r", stdin) != NULL
        && dsd_console_redirect(wizard_stderr_to_fd, &pty.terminal, DSD_CONSOLE_LINE_CLOSED, &saved_state) == 0) {
        person_started = pthread_create(&person, NULL, wizard_typist_run, &t) == 0;
        if (person_started) {
            reset_harness();
            DSD_MEMSET(&opts, 0, sizeof opts);
            DSD_MEMSET(&state, 0, sizeof state);
            dsd_bootstrap_interactive(&opts, &state);
            *state_at_chooser = g_state_at_output_chooser;
        }
        atomic_store(&t.done, 1);
        if (person_started) {
            (void)pthread_join(person, NULL);
        }
        (void)dsd_console_redirect(wizard_stderr_to_fd, &saved_err, saved_state, NULL);
    }
    if (!person_started || t.failed || g_audio_output_calls != 1) {
        DSD_FPRINTF(stderr, "wizard on a PTY (mode %d): typist %s, output chooser calls %d, shown:\n%s\n", mode_kind,
                    t.failed ? "failed" : "ok", g_audio_output_calls, t.shown);
        failed = 1;
    }
    if (freopen("/dev/null", "r", stdin) == NULL) {
        failed = 1;
    }
    if (saved_err >= 0) {
        (void)close(saved_err);
    }
    if (t.master >= 0) {
        (void)close(t.master);
    }
    test_pty_close(&pty);
    return failed ? 1 : 0;
}

/* #1037 review: the wizard's own reader marks the prompt line closed when the terminal echoed the answer's newline,
   also when that newline came out of the drain of an overlong answer; with echo off the line stays open. */
static int
test_wizard_reader_closes_the_echoed_line(void) {
    int rc = 0;
    int state_at_chooser = -1;
    int run = run_wizard_on_pty(PTY_ECHO_ON, &state_at_chooser);
    if (run == 2) {
        DSD_FPRINTF(stderr, "no pseudo-terminal here: the wizard reader rows are skipped\n");
        return 0;
    }
    rc |= expect_int("wizard on an echoing PTY: ran", run, 0);
    rc |= expect_int("wizard on an echoing PTY: line closed", state_at_chooser, (int)DSD_CONSOLE_LINE_CLOSED);
    rc |= expect_int("wizard on a canonical ECHONL PTY: ran", run_wizard_on_pty(PTY_ECHONL, &state_at_chooser), 0);
    rc |= expect_int("wizard on a canonical ECHONL PTY: line closed", state_at_chooser, (int)DSD_CONSOLE_LINE_CLOSED);
    rc |= expect_int("wizard on a silent PTY: ran", run_wizard_on_pty(PTY_ECHO_OFF, &state_at_chooser), 0);
    rc |= expect_int("wizard on a silent PTY: line open", state_at_chooser, (int)DSD_CONSOLE_LINE_OPEN);
    return rc;
}
#endif

int
main(void) {
    int rc = 0;

    rc |= test_non_tty_keeps_defaults();
    rc |= test_config_no_bootstrap_skips_wizard();
    rc |= test_missing_config_initializes_runtime_config();
#if !defined(_WIN32)
    rc |= test_pulse_defaults_apply_decode_and_ncurses();
    rc |= test_tetra_entry_selects_tetra();
    rc |= test_rtl_device_takes_an_index_or_a_serial();
    rc |= test_tetra_entry_asks_about_trunking();
    rc |= test_tetra_entry_sets_its_dsp_bandwidth();
    rc |= test_rtltcp_trunking_imports_group_allow_list_and_null_output();
    rc |= test_rtltcp_trunking_stops_when_the_channel_map_fails();
    rc |= test_tcp_trunking_enables_default_rigctl_and_skips_missing_csv();
    rc |= test_am_entry_needs_an_iq_source();
    rc |= test_am_entry_needs_a_dsp_bandwidth_that_fits();
    rc |= test_udp_eof_uses_socket_defaults_and_default_pulse_output();
    rc |= test_file_input_applies_clamped_low_sample_rate();
    rc |= test_file_rate_leaves_the_timing_to_the_open();
    rc |= test_file_input_refuses_an_input_spec();
    rc |= test_file_input_refuses_a_dash_name();
    rc |= test_empty_file_path_falls_back_to_pulse_devices();
    rc |= test_rtl_input_formats_clamped_radio_options();
    rc |= test_invalid_prompt_values_use_documented_defaults();
    rc |= test_rtl_empty_frequency_falls_back_to_pulse_devices();
    rc |= test_answer_closes_the_line_only_on_an_echoing_terminal();
    rc |= test_answer_closes_the_line_on_a_newline_echo();
#if defined(TIOCGDEV) && defined(TIOCSCTTY)
    rc |= test_answer_sees_the_controlling_terminal_alias();
#endif
    rc |= test_wizard_reader_closes_the_echoed_line();
#else
    DSD_FPRINTF(stderr, "stdin redirection coverage skipped on Windows\n");
#endif

    if (rc == 0) {
        printf("RUNTIME_BOOTSTRAP_INTERACTIVE: OK\n");
    }
    return rc;
}

// NOLINTEND(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-unix.Errno)
