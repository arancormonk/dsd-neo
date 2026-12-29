// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <assert.h>
#include <ctype.h>
#include <dsd-neo/core/access_code.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/edacs_session.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/tetra_publication.h>
#include <dsd-neo/core/udp_comp_ports.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/crypto/ecdsa.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/io/iq_types.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/call_alert.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/squelch.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <sndfile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dsd-neo/core/frontend_types.h"
#include "dsd-neo/core/key_set.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/real_if_settings.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/platform.h"
#include "test_env.h"
#include "test_support.h"
#if !DSD_PLATFORM_WIN_NATIVE
#include <unistd.h> /* symlink() */
#endif

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

void
noCarrier(dsd_opts* opts, dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

/* A parse only records the outputs it is asked for: the run opens them when it starts (issue #1023), so no stream is
   open after one, whatever it parsed. */
static void
expect_parse_opened_no_output(const dsd_opts* opts) {
    if (!opts) {
        return;
    }
    assert(opts->wav_out_f == NULL);
    assert(opts->wav_out_fR == NULL);
    assert(opts->wav_out_raw == NULL);
    assert(opts->symbol_out_f == NULL);
}

static void
test_redirect_stdout_to_null(void) {
    // A cast to void does not settle warn_unused_result, which _FORTIFY_SOURCE
    // puts on freopen. Losing the redirect only makes the run noisy, so say so
    // on stderr and carry on.
#if defined(_WIN32)
    FILE* redirected = freopen("NUL", "w", stdout);
#else
    FILE* redirected = freopen("/dev/null", "w", stdout);
#endif
    if (redirected == NULL) {
        DSD_FPRINTF(stderr, "note: could not redirect stdout; test output will be noisy\n");
    }
}

static int
read_file_to_buffer(const char* path, char* out, size_t out_size) {
    if (path == NULL || out == NULL || out_size == 0U) {
        return -1;
    }
    out[0] = '\0';

    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    size_t nread = fread(out, 1, out_size - 1U, fp);
    if (ferror(fp)) {
        fclose(fp);
        return -1;
    }
    out[nread] = '\0';
    fclose(fp);
    return 0;
}

static int
parse_args_capture_stderr(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* argc_effective, int* exit_rc,
                          char* out, size_t out_size) {
    /* Every return leaves @p out a string, a failed capture an empty one, so a caller that checks the parse result and
       the output together reads no stale bytes. */
    if (out != NULL && out_size > 0U) {
        out[0] = '\0';
    }
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_parse") != 0) {
        return DSD_PARSE_ERROR;
    }

    int rc = dsd_parse_args(argc, argv, opts, state, argc_effective, exit_rc);

    if (dsd_test_capture_stderr_end(&cap) != 0) {
        (void)remove(cap.path);
        return DSD_PARSE_ERROR;
    }
    if (read_file_to_buffer(cap.path, out, out_size) != 0) {
        (void)remove(cap.path);
        return DSD_PARSE_ERROR;
    }
    (void)remove(cap.path);
    return rc;
}

/* Issue #947: `-i pulse:NAME` and `-o pulse:NAME` through the CLI. A name of up to DSD_AUDIO_DEVICE_NAME_MAX bytes,
   ':' and all, is kept whole, and startup's reading of the spec (parse_audio_input_string(),
   parse_audio_output_string()) takes it whole; one byte more, or a 2,048-byte name, is refused at the option, exit
   status 1, naming the limit (a 2,048-byte one said only "-i value is too long"). */
static int
test_pulse_device_names_through_the_cli(void) {
    int fail = 0;
    static char spec[2048 + 16];
    static const size_t lengths[] = {DSD_AUDIO_DEVICE_NAME_MAX, DSD_AUDIO_DEVICE_NAME_MAX + 1U, 2048U};
    for (int out = 0; out < 2; out++) {
        for (size_t k = 0; k < sizeof lengths / sizeof lengths[0]; k++) {
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
            if (!opts || !state) {
                free(opts);
                free(state);
                return 1;
            }
            initOpts(opts);
            initState(state);
            const size_t len = lengths[k];
            DSD_MEMCPY(spec, "pulse:", 6);
            for (size_t i = 0; i < len; i++) {
                spec[6 + i] = (i % 50U == 49U) ? ':' : (char)('a' + (int)(i % 26U));
            }
            spec[6 + len] = '\0';
            char arg0[] = "dsd-neo";
            char opt[] = "-i";
            opt[1] = out ? 'o' : 'i';
            char* argv[] = {arg0, opt, spec, NULL};
            int argc_effective = 0;
            int exit_rc = -1;
            static char err[8192];
            const int rc = parse_args_capture_stderr(3, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
            if (len <= DSD_AUDIO_DEVICE_NAME_MAX) {
                const char* dev = out ? opts->audio_out_dev : opts->audio_in_dev;
                const int took =
                    rc != DSD_PARSE_ERROR && strcmp(dev, spec) == 0
                    && (out ? parse_audio_output_string(opts, dev + 5) : parse_audio_input_string(opts, dev + 5)) == 0
                    && strcmp(out ? opts->pa_output_idx : opts->pa_input_idx, spec + 6) == 0;
                if (!took) {
                    DSD_FPRINTF(stderr, "%s pulse:<%zu bytes>: not taken whole (rc=%d)\n", opt, len, rc);
                    fail = 1;
                }
            } else if (rc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, "longer than 511 bytes") == NULL) {
                DSD_FPRINTF(stderr, "%s pulse:<%zu bytes>: rc=%d exit=%d stderr=\"%.200s\"\n", opt, len, rc, exit_rc,
                            err);
                fail = 1;
            }
            freeState(state);
            free(opts);
            free(state);
        }
    }
    return fail;
}

/* --rtl-list asks the CLI to list the RTL-SDR dongles (apps/dsd-cli/main.c) and takes no value. */
static int
test_rtl_list_flag(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[] = "--rtl-list";
    char arg2[] = "-fi";
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int fail = opts->rtl_list != 0;
    const int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    fail |= rc != DSD_PARSE_CONTINUE || opts->rtl_list != 1;
    if (fail) {
        DSD_FPRINTF(stderr, "--rtl-list: rc=%d rtl_list=%d\n", rc, opts->rtl_list);
    }
    freeState(state);
    free(opts);
    free(state);
    return fail;
}

static int
test_help_returns_one_shot_and_does_not_exit(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-h";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;

    test_redirect_stdout_to_null();
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ONE_SHOT) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d\n", DSD_PARSE_ONE_SHOT, rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected exit_rc=0, got %d\n", exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

/* Issue #661: a -d or -7 folder that does not fit its buffer is refused, before anything is created, never cut to the
   name of some other folder. One that fits exactly is taken as given. */
static int
test_folder_options_refuse_paths_that_do_not_fit(void) {
    int rc = 0;
    static const char opt_d[] = "-d";
    static const char opt_7[] = "-7";
    const char* options[] = {opt_d, opt_7};
    for (size_t i = 0; i < 2U; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        const size_t limit = i == 0U ? sizeof opts->mbe_out_dir : sizeof opts->wav_out_dir;
        /* A path one byte too long, under a folder that does not exist, so a cut copy would be created if taken. */
        char* path = (char*)malloc(limit + 1U);
        if (!path) {
            freeState(state);
            free(opts);
            free(state);
            return 1;
        }
        DSD_MEMSET(path, 'a', limit);
        DSD_MEMCPY(path, "dsdneo_no_such_dir/", 19U);
        path[limit] = '\0';

        char arg0[] = "dsd-neo";
        char arg1[3];
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", options[i]);
        char* argv[] = {arg0, arg1, path, NULL};
        int argc_effective = 0;
        int exit_rc = 0;
        char err[512];
        const int parsed = parse_args_capture_stderr(3, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
        if (parsed != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, "folder path is longer") == NULL) {
            DSD_FPRINTF(stderr, "%s with a %zu-byte path: rc=%d exit=%d\n%s\n", options[i], limit, parsed, exit_rc,
                        err);
            rc = 1;
        }
        free(path);
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
}

/* Issue #697: a path option whose value does not fit its buffer is refused ("path is too long"), as --src-csv is,
   before anything is opened, imported or created; never cut to the name of some other file. */
typedef struct {
    const char* option; /* the option as typed; one ending in '=' carries the path in the same word */
    size_t capacity;    /* the buffer the path is copied into, NUL included */
    const char* noun;   /* what the refusal calls it: "path", or "value" for an option that also takes a device spec */
} cli_path_option_case;

static int
expect_path_option_refused(const cli_path_option_case* c) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    const size_t option_len = strlen(c->option);
    /* A path one byte too long, under a folder that does not exist, so a cut copy would be created if taken. */
    char* word = (char*)malloc(option_len + c->capacity + 1U);
    if (!opts || !state || !word) {
        free(opts);
        free(state);
        free(word);
        return 1;
    }
    initOpts(opts);
    initState(state);
    DSD_MEMCPY(word, c->option, option_len);
    char* path = word + option_len;
    DSD_MEMSET(path, 'a', c->capacity);
    DSD_MEMCPY(path, "dsdneo_no_such_dir/", 19U);
    path[c->capacity] = '\0';

    char arg0[] = "dsd-neo";
    char arg1[32];
    DSD_SNPRINTF(arg1, sizeof arg1, "%s", c->option);
    const int joined = c->option[option_len - 1U] == '=';
    char* argv_joined[] = {arg0, word, NULL};
    char* argv_split[] = {arg0, arg1, path, NULL};
    int argc_effective = 0;
    int exit_rc = 0;
    char err[512];
    const int parsed =
        joined ? parse_args_capture_stderr(2, argv_joined, opts, state, &argc_effective, &exit_rc, err, sizeof err)
               : parse_args_capture_stderr(3, argv_split, opts, state, &argc_effective, &exit_rc, err, sizeof err);
    char want[64];
    DSD_SNPRINTF(want, sizeof want, "%.*s %s is too long", (int)(joined ? option_len - 1U : option_len), c->option,
                 c->noun);
    int rc = 0;
    if (parsed != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, want) == NULL) {
        DSD_FPRINTF(stderr, "%s with a %zu-byte path: rc=%d exit=%d, wanted \"%s\"\n%s\n", c->option, c->capacity,
                    parsed, exit_rc, want, err);
        rc = 1;
    }
    free(word);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

static int
test_path_options_refuse_paths_that_do_not_fit(void) {
    const dsd_opts* o = NULL;
    const cli_path_option_case cases[] = {
        {"--trunk-scan", sizeof o->trunk_scan_lists[0].path, "path"},
        {"--trunk-scan=", sizeof o->trunk_scan_lists[0].path, "path"},
        {"--trunk-scan-off", sizeof o->trunk_scan_lists[0].path, "path"},
        {"--trunk-scan-off=", sizeof o->trunk_scan_lists[0].path, "path"},
        {"-C", sizeof o->chan_in_file, "path"},
        {"-G", sizeof o->group_in_file, "path"},
        {"-k", sizeof o->key_in_file, "path"},
        {"-K", sizeof o->key_in_file, "path"},
        {"-w", sizeof o->wav_out_file, "path"},
        {"-6", sizeof o->wav_out_file_raw, "path"},
        {"-c", sizeof o->symbol_out_file, "path"},
        {"-J", sizeof o->event_out_file, "path"},
        {"-L", sizeof o->lrrp_out_file, "path"},
        {"-Q", 1024U, "path"}, /* the file name -Q puts under ./DSP */
        {"-i", sizeof o->audio_in_dev, "value"},
        {"-o", sizeof o->audio_out_dev, "value"},
        {"--frame-log", sizeof o->frame_log_file, "path"},
        {"--wav-journal", sizeof o->wav_journal_file, "path"},
        {"--p25-sm-log", sizeof o->p25_sm_log_file, "path"},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= expect_path_option_refused(&cases[i]);
    }
    return rc;
}

static int
test_invalid_option_returns_error_and_does_not_exit(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-H";
    char arg2[] = "ZZ";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = 0;

    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d\n", DSD_PARSE_ERROR, rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected exit_rc=1, got %d\n", exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_unknown_option_returns_error_and_does_not_exit(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-?";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = 0;

    test_redirect_stdout_to_null();
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d\n", DSD_PARSE_ERROR, rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected exit_rc=1, got %d\n", exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_frontend_terminal_option_sets_terminal_kind(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--frontend";
    char arg2[] = "terminal";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = 0;

    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        test_rc = 1;
    }
    if (opts->frontend_kind != DSD_FRONTEND_TERMINAL) {
        DSD_FPRINTF(stderr, "expected --frontend terminal to set terminal kind, got frontend_kind=%d\n",
                    opts->frontend_kind);
        test_rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* One run of dsd_parse_args() on a fresh session for the TETRA option cases below. */
static int
tetra_cli_run(char** argv, int argc, dsd_opts* opts, dsd_state* state) {
    initOpts(opts);
    initState(state);
    int argc_effective = 0;
    int exit_rc = 0;
    const int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
    freeState(state);
    return rc;
}

/* --tetra-net mcc,mnc,colour and --tetra-uplink set the options; MCC is 10 bits, MNC 14 bits, the colour 6 bits in
 * decimal or 0x hexadecimal, and anything else is refused rather than masked. */
static int
test_tetra_network_options(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    int test_rc = 0;
    char arg0[] = "dsd-neo";
    char net[] = "--tetra-net";
    char good[] = "1023,16383,0x3F";
    char uplink[] = "--tetra-uplink";
    char* argv[] = {arg0, net, good, uplink, NULL};
    if (tetra_cli_run(argv, 4, opts, state) != DSD_PARSE_CONTINUE || !opts->tetra_net_preset
        || opts->tetra_net_mcc != 1023 || opts->tetra_net_mnc != 16383 || opts->tetra_net_colour != 63
        || opts->tetra_uplink != 1) {
        DSD_FPRINTF(stderr, "--tetra-net/--tetra-uplink did not set the options\n");
        test_rc = 1;
    }
    char eq[] = "--tetra-net=86,28,25";
    char* argv_eq[] = {arg0, eq, NULL};
    if (tetra_cli_run(argv_eq, 2, opts, state) != DSD_PARSE_CONTINUE || opts->tetra_net_colour != 25
        || opts->tetra_uplink != 0) {
        DSD_FPRINTF(stderr, "--tetra-net=... did not set the decimal colour\n");
        test_rc = 1;
    }
    static const char* const bad[] = {"1024,1,1", "1,16384,1", "1,1,64", "1,1,0x40", "-1,1,1",
                                      "1,1",      "1,1,1,1",   "1,1,",   "a,1,1",    "1,1,017x"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char value[32];
        DSD_SNPRINTF(value, sizeof value, "%s", bad[i]);
        char* argv_bad[] = {arg0, net, value, NULL};
        if (tetra_cli_run(argv_bad, 3, opts, state) != DSD_PARSE_ERROR) {
            DSD_FPRINTF(stderr, "--tetra-net %s was accepted\n", bad[i]);
            test_rc = 1;
        }
    }
    free(opts);
    free(state);
    return test_rc;
}

/* -g / -n with one value. Returns the parse rc (0 parsed, -1 refused); the out values are the settings afterwards:
   *gain is audio_gain for -g and audio_gainA for -n, *gain_r the -g mirror (audio_gainR), *aout the applied-gain
   readout (aout_gain). */
static int
parse_gain_option(const char* option, const char* value, float* gain, float* gain_r, float* aout) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -2;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[8];
    char arg2[64];
    DSD_SNPRINTF(arg1, sizeof arg1, "%s", option);
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", value);
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = 0;
    const int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    const int digital = strcmp(option, "-g") == 0;
    *gain = digital ? opts->audio_gain : opts->audio_gainA;
    *gain_r = opts->audio_gainR;
    *aout = state->aout_gain;
    freeState(state);
    free(opts);
    free(state);
    if (rc == DSD_PARSE_CONTINUE) {
        return 0;
    }
    return (rc == DSD_PARSE_ERROR && exit_rc == 1) ? -1 : -2;
}

/* B5/B6 (issue #518 voice level): -g is 0 (auto) or a fixed multiplier 0.001..50, checked in double before it narrows
   to the float setting; NaN, infinities, values above 50 and positive values below 0.001 (1e-50 would round to the
   float 0, auto) are refused, never clamped or played as auto. Fractions are kept. */
static int
test_digital_gain_option(void) {
    const struct {
        const char* value;
        float want; /* the setting, or -1 when the value must be refused */
    } cases[] = {{"0", 0.0f},         {"0.0", 0.0f},       {"-0", 0.0f},        {"-0.0", 0.0f},     {"0.001", 0.001f},
                 {"0.0011", 0.0011f}, {"0.5", 0.5f},       {"1", 1.0f},         {"2.5", 2.5f},      {"50", 50.0f},
                 {"0.0004", -1.0f},   {"0.000999", -1.0f}, {"1e-50", -1.0f},    {"50.0001", -1.0f}, {"51", -1.0f},
                 {"1e39", -1.0f},     {"1e400", -1.0f},    {"nan", -1.0f},      {"-nan", -1.0f},    {"NAN", -1.0f},
                 {"inf", -1.0f},      {"-inf", -1.0f},     {"infinity", -1.0f}, {"-1", -1.0f},      {"3junk", -1.0f},
                 {"", -1.0f}};

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        float g = -2.0f;
        float g_r = -2.0f;
        float aout = -2.0f;
        const int rc = parse_gain_option("-g", cases[i].value, &g, &g_r, &aout);
        const int refused = cases[i].want < 0.0f;
        int bad = refused ? rc != -1 : rc != 0;
        if (!bad && !refused) {
            bad = !(fabsf(g - cases[i].want) < 1e-7f) || !(fabsf(g_r - cases[i].want) < 1e-7f);
            /* A typed -0 is auto stored as +0: no setting carries a negative sign. */
            if (signbit(g) || signbit(g_r)) {
                bad = 1;
            }
            /* The applied-gain readout is the voice chain's, in dB, and starts at 0 dB (the start gain): the option
               seeds no level, fixed or auto (issue #518). */
            if (!(fabsf(aout) < 1e-7f)) {
                bad = 1;
            }
        }
        if (!bad && refused && !(fabsf(g) < 1e-7f)) {
            bad = 1; /* a refused value leaves the default, auto */
        }
        if (bad) {
            DSD_FPRINTF(stderr, "-g \"%s\": rc=%d gain=%g right=%g applied=%g, want %g\n", cases[i].value, rc,
                        (double)g, (double)g_r, (double)aout, (double)cases[i].want);
            test_rc = 1;
        }
    }
    return test_rc;
}

/* -v: decimal or 0x hex, bits 0..3 only. Returns the parse rc; *out is the four filter flags as a bitmap. */
static int
parse_filter_bitmap(const char* value, int* out) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[] = "-v";
    char arg2[32];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", value);
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = 0;
    const int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    *out = (opts->use_pbf ? 1 : 0) | (opts->use_lpf ? 2 : 0) | (opts->use_hpf ? 4 : 0) | (opts->use_hpf_d ? 8 : 0);
    freeState(state);
    free(opts);
    free(state);
    return rc == DSD_PARSE_CONTINUE ? 0 : -1;
}

static int
test_filter_bitmap_parser(void) {
    const struct {
        const char* value;
        int want; /* bitmap, or -1 when the value must be refused */
    } cases[] = {{"0", 0},     {"1", 1},    {"9", 9},    {"15", 15},  {"0x9", 9},  {"0X9", 9},
                 {"0xF", 15},  {"0xf", 15}, {"010", 10}, {"00", 0},   {"16", -1},  {"0x10", -1},
                 {"0xFF", -1}, {"-1", -1},  {"+1", -1},  {"0b1", -1}, {"0x", -1},  {"", -1},
                 {" 1", -1},   {"1 ", -1},  {"1x", -1},  {"08", 8},   {"0xG", -1}, {"99999999999999999999", -1}};

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int got = -2;
        const int rc = parse_filter_bitmap(cases[i].value, &got);
        if (cases[i].want < 0 ? rc == 0 : (rc != 0 || got != cases[i].want)) {
            DSD_FPRINTF(stderr, "-v \"%s\": rc=%d bitmap=%d, want %d\n", cases[i].value, rc, got, cases[i].want);
            test_rc = 1;
        }
    }
    return test_rc;
}

/* Issue #518: the analog monitor defaults to the AGC (-n 0) and the voice band-pass (-v 0x1). -n takes 1..100 as a
   fixed gain, fractions kept, and anything under 1 (0, a fraction, a negative value, 1e-50) as auto. NaN, infinities
   and values above 100 are refused (above 100 used to clamp to 100; NaN used to read as auto). */
static int
test_analog_monitor_defaults_and_gain(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!opts) {
        return 1;
    }
    initOpts(opts);
    int test_rc = 0;
    if (!(fabsf(opts->audio_gainA) < 1e-6f) || opts->use_pbf != 1 || opts->use_lpf != 0 || opts->use_hpf != 0
        || opts->use_hpf_d != 0) {
        DSD_FPRINTF(stderr, "analog defaults: gain=%.1f pbf=%d lpf=%d hpf=%d hpfd=%d, want auto and -v 0x1\n",
                    (double)opts->audio_gainA, opts->use_pbf, opts->use_lpf, opts->use_hpf, opts->use_hpf_d);
        test_rc = 1;
    }
    free(opts);

    const struct {
        const char* value;
        float want; /* the setting, or -1 when the value must be refused */
    } cases[] = {{"0", 0.0f},     {"0.5", 0.0f},    {"0.999", 0.0f}, {"1e-50", 0.0f},  {"-4", 0.0f},
                 {"-0.5", 0.0f},  {"1", 1.0f},      {"1.5", 1.5f},   {"37.5", 37.5f},  {"50", 50.0f},
                 {"100", 100.0f}, {"100.5", -1.0f}, {"150", -1.0f},  {"1e39", -1.0f},  {"nan", -1.0f},
                 {"-nan", -1.0f}, {"inf", -1.0f},   {"-inf", -1.0f}, {"12junk", -1.0f}};

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        float got = -2.0f;
        float unused_r = 0.0f;
        float unused_aout = 0.0f;
        const int rc = parse_gain_option("-n", cases[i].value, &got, &unused_r, &unused_aout);
        const int refused = cases[i].want < 0.0f;
        const int bad =
            refused ? (rc != -1 || !(fabsf(got) < 1e-7f)) : (rc != 0 || !(fabsf(got - cases[i].want) < 1e-6f));
        if (bad) {
            DSD_FPRINTF(stderr, "-n \"%s\": rc=%d gain %g, want %g\n", cases[i].value, rc, (double)got,
                        (double)cases[i].want);
            test_rc = 1;
        }
    }
    return test_rc;
}

static int
test_N_short_option_enables_terminal_frontend(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-N";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = 0;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        test_rc = 1;
    }
    if (opts->frontend_kind != DSD_FRONTEND_TERMINAL) {
        DSD_FPRINTF(stderr, "expected -N to enable terminal frontend, got frontend_kind=%d\n", opts->frontend_kind);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_frontend_native_alias_selects_equivalent_headless_frontend(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    opts->frontend_kind = DSD_FRONTEND_TERMINAL;

    char arg0[] = "dsd-neo";
    char arg1[] = "--frontend";
    char arg2[] = "native";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE || argc_effective != 1) {
        DSD_FPRINTF(stderr, "expected native alias parse success, got rc=%d argc=%d exit_rc=%d\n", rc, argc_effective,
                    exit_rc);
        test_rc = 1;
    }
    if (opts->frontend_kind != DSD_FRONTEND_NONE) {
        DSD_FPRINTF(stderr, "expected native scaffold alias to select headless frontend, got frontend_kind=%d\n",
                    opts->frontend_kind);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_compatibility_short_options_use_current_facilities(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    opts->p25_lcw_retune = 0;
    opts->dmr_mono = 0;
    opts->dmr_stereo = 1;
    state->dmr_stereo = 1;
    opts->pulse_digi_rate_out = 48000;
    opts->pulse_digi_out_channels = 1;

    char arg0[] = "dsd-neo";
    char arg_j[] = "-j";
    char* argv_j[] = {arg0, arg_j, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv_j, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE || opts->p25_lcw_retune != 1) {
        DSD_FPRINTF(stderr, "expected -j to enable current LCW retune policy, got rc=%d retune=%u\n", rc,
                    (unsigned)opts->p25_lcw_retune);
        test_rc = 1;
    }

    char arg_nm[] = "-nm";
    char* argv_nm[] = {arg0, arg_nm, NULL};
    exit_rc = -1;
    rc = dsd_parse_args(2, argv_nm, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || opts->dmr_mono != 1 || opts->dmr_stereo != 1 || state->dmr_stereo != 1
        || opts->pulse_digi_rate_out != 48000 || opts->pulse_digi_out_channels != 1) {
        DSD_FPRINTF(stderr,
                    "expected -nm to enable single-slot DMR without changing the active preset, got rc=%d mono=%d "
                    "stereo=%d state_stereo=%d rate=%d channels=%d\n",
                    rc, opts->dmr_mono, opts->dmr_stereo, state->dmr_stereo, opts->pulse_digi_rate_out,
                    opts->pulse_digi_out_channels);
        test_rc = 1;
    }

    char arg_fs[] = "-fs";
    char* argv_fs_nm[] = {arg0, arg_fs, arg_nm, NULL};
    exit_rc = -1;
    rc = dsd_parse_args(3, argv_fs_nm, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || opts->frame_dmr != 1 || opts->dmr_mono != 1 || opts->dmr_stereo != 1
        || state->dmr_stereo != 1 || opts->pulse_digi_rate_out != 8000 || opts->pulse_digi_out_channels != 2
        || strcmp(opts->output_name, "DMR") != 0) {
        DSD_FPRINTF(stderr,
                    "expected -fs -nm to select only the single-slot DMR decoder, got rc=%d frame=%d mono=%d "
                    "stereo=%d state_stereo=%d rate=%d channels=%d output=%s\n",
                    rc, opts->frame_dmr, opts->dmr_mono, opts->dmr_stereo, state->dmr_stereo, opts->pulse_digi_rate_out,
                    opts->pulse_digi_out_channels, opts->output_name);
        test_rc = 1;
    }

    char* argv_nm_fs[] = {arg0, arg_nm, arg_fs, NULL};
    exit_rc = -1;
    rc = dsd_parse_args(3, argv_nm_fs, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || opts->frame_dmr != 1 || opts->dmr_mono != 1 || opts->dmr_stereo != 1
        || state->dmr_stereo != 1 || opts->pulse_digi_rate_out != 8000 || opts->pulse_digi_out_channels != 2
        || strcmp(opts->output_name, "DMR") != 0) {
        DSD_FPRINTF(stderr,
                    "expected -nm -fs to preserve the single-slot DMR override, got rc=%d frame=%d mono=%d "
                    "stereo=%d state_stereo=%d rate=%d channels=%d output=%s\n",
                    rc, opts->frame_dmr, opts->dmr_mono, opts->dmr_stereo, state->dmr_stereo, opts->pulse_digi_rate_out,
                    opts->pulse_digi_out_channels, opts->output_name);
        test_rc = 1;
    }

    char arg_fa[] = "-fa";
    char* argv_fa_nm[] = {arg0, arg_fa, arg_nm, NULL};
    exit_rc = -1;
    rc = dsd_parse_args(3, argv_fa_nm, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || opts->frame_dmr != 1 || opts->frame_p25p2 != 1 || opts->dmr_mono != 1
        || opts->dmr_stereo != 1 || state->dmr_stereo != 1 || opts->pulse_digi_out_channels != 2) {
        DSD_FPRINTF(stderr,
                    "expected -fa -nm to preserve shared TDMA routing, got rc=%d dmr=%d p25p2=%d mono=%d stereo=%d "
                    "state_stereo=%d channels=%d\n",
                    rc, opts->frame_dmr, opts->frame_p25p2, opts->dmr_mono, opts->dmr_stereo, state->dmr_stereo,
                    opts->pulse_digi_out_channels);
        test_rc = 1;
    }

    char* argv_nm_fa[] = {arg0, arg_nm, arg_fa, NULL};
    exit_rc = -1;
    rc = dsd_parse_args(3, argv_nm_fa, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || opts->frame_dmr != 1 || opts->frame_p25p2 != 1 || opts->dmr_mono != 1
        || opts->dmr_stereo != 1 || state->dmr_stereo != 1 || opts->pulse_digi_out_channels != 2) {
        DSD_FPRINTF(stderr,
                    "expected -nm -fa to preserve shared TDMA routing, got rc=%d dmr=%d p25p2=%d mono=%d stereo=%d "
                    "state_stereo=%d channels=%d\n",
                    rc, opts->frame_dmr, opts->frame_p25p2, opts->dmr_mono, opts->dmr_stereo, state->dmr_stereo,
                    opts->pulse_digi_out_channels);
        test_rc = 1;
    }

    char arg_ft[] = "-ft";
    char* argv_ft_nm[] = {arg0, arg_ft, arg_nm, NULL};
    exit_rc = -1;
    rc = dsd_parse_args(3, argv_ft_nm, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || opts->frame_dmr != 1 || opts->frame_p25p2 != 1 || opts->dmr_mono != 1
        || opts->dmr_stereo != 1 || state->dmr_stereo != 1 || opts->pulse_digi_out_channels != 2) {
        DSD_FPRINTF(stderr,
                    "expected -ft -nm to preserve shared TDMA routing, got rc=%d dmr=%d p25p2=%d mono=%d stereo=%d "
                    "state_stereo=%d channels=%d\n",
                    rc, opts->frame_dmr, opts->frame_p25p2, opts->dmr_mono, opts->dmr_stereo, state->dmr_stereo,
                    opts->pulse_digi_out_channels);
        test_rc = 1;
    }

    char* argv_nm_ft[] = {arg0, arg_nm, arg_ft, NULL};
    exit_rc = -1;
    rc = dsd_parse_args(3, argv_nm_ft, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || opts->frame_dmr != 1 || opts->frame_p25p2 != 1 || opts->dmr_mono != 1
        || opts->dmr_stereo != 1 || state->dmr_stereo != 1 || opts->pulse_digi_out_channels != 2) {
        DSD_FPRINTF(stderr,
                    "expected -nm -ft to preserve shared TDMA routing, got rc=%d dmr=%d p25p2=%d mono=%d stereo=%d "
                    "state_stereo=%d channels=%d\n",
                    rc, opts->frame_dmr, opts->frame_p25p2, opts->dmr_mono, opts->dmr_stereo, state->dmr_stereo,
                    opts->pulse_digi_out_channels);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/*
 * -F relaxes the CRC gates that actually read the flag, and its startup notice names only those
 * protocols. NXDN is deliberately absent: dsd-fme disabled its relaxed-CRC fallbacks in 449468f
 * (2023-08-11) while fighting NXDN false syncs and never restored them, and nothing under
 * src/protocol/nxdn/ reads aggressive_framesync. Announcing NXDN here sent the reporter of #398
 * looking for a switch that does not exist, so this locks the notice to what the flag does.
 */
static int
test_F_relaxes_crc_and_notice_omits_nxdn(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg_F[] = "-F";
    char* argv[] = {arg0, arg_F, NULL};

    char output[2048];
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = parse_args_capture_stderr(2, argv, opts, state, &argc_effective, &exit_rc, output, sizeof(output));

    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected -F to continue, got rc=%d (exit_rc=%d)\n", rc, exit_rc);
        test_rc = 1;
    }
    if (opts->aggressive_framesync != 0 || opts->dmr_crc_relaxed_default != 1) {
        DSD_FPRINTF(stderr, "expected -F to relax CRC gating, got aggressive=%d dmr_relaxed=%u\n",
                    (int)opts->aggressive_framesync, (unsigned)opts->dmr_crc_relaxed_default);
        test_rc = 1;
    }

    static const char* const announced[] = {"Relax P25 Phase 1 Data", "Relax P25 Phase 2", "Relax DMR", "Relax M17"};
    for (size_t i = 0; i < sizeof announced / sizeof announced[0]; i++) {
        if (strstr(output, announced[i]) == NULL) {
            DSD_FPRINTF(stderr, "expected -F notice to contain \"%s\", got \"%s\"\n", announced[i], output);
            test_rc = 1;
        }
    }
    if (strstr(output, "NXDN") != NULL) {
        DSD_FPRINTF(stderr, "expected -F notice to omit NXDN (the flag does nothing there), got \"%s\"\n", output);
        test_rc = 1;
    }
    /* issue #1138: one prefix per line, and no colour lead-in left in front of another notice */
    if (strstr(output, "NOTICE: NOTICE:") != NULL || strstr(output, "NOTICE: \x1B[0mNOTICE:") != NULL
        || strstr(output, "NOTICE: \x1B[33mNOTICE:") != NULL) {
        DSD_FPRINTF(stderr, "expected each -F notice on one line with one prefix, got \"%s\"\n", output);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Issue #1138: --strict-crc wins over -F in either order, and then -F's relaxation notices are not said. */
static int
test_strict_crc_over_F_says_no_relaxation(void) {
    int test_rc = 0;
    for (int order = 0; order < 2; order++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char arg0[] = "dsd-neo";
        char arg_F[] = "-F";
        char arg_strict[] = "--strict-crc";
        char* argv[] = {arg0, order == 0 ? arg_F : arg_strict, order == 0 ? arg_strict : arg_F, NULL};
        char output[2048];
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc =
            parse_args_capture_stderr(3, argv, opts, state, &argc_effective, &exit_rc, output, sizeof(output));
        if (rc != DSD_PARSE_CONTINUE || opts->aggressive_framesync != 1 || opts->dmr_crc_relaxed_default != 0
            || strstr(output, "Relax") != NULL) {
            DSD_FPRINTF(stderr, "order %d: rc=%d aggressive=%d dmr_relaxed=%u, stderr \"%s\"\n", order, rc,
                        (int)opts->aggressive_framesync, (unsigned)opts->dmr_crc_relaxed_default, output);
            test_rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* -X sets the Phase 2 seed by hand, as the menu does: a full WACN/SYSID/NAC triple is hand-set (no network status
 * may overwrite it) and unproven until a burst decodes with it; a triple with a zero part is not hand-set. */
static int
test_X_seed_is_hand_set(void) {
    static const struct {
        const char* hex;
        unsigned long long wacn;
        unsigned long long sysid;
        unsigned long long nac;
        int hardset;
    } cases[] = {
        {"BEE00ABC123", 0xBEE00ULL, 0xABCULL, 0x123ULL, 1},
        {"BEE00ABC000", 0xBEE00ULL, 0xABCULL, 0x000ULL, 0},
    };

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        initOpts(opts);
        initState(state);
        if (state->p2_proven_nac != -1) {
            DSD_FPRINTF(stderr, "-X %s: initState left a proven NAC %d\n", cases[i].hex, state->p2_proven_nac);
            test_rc = 1;
        }
        state->p2_proven_nac = 0x293; /* as if a proof ran before the option (a config reload) */
        char arg0[] = "dsd-neo";
        char arg_X[] = "-X";
        char hex[16];
        DSD_SNPRINTF(hex, sizeof hex, "%s", cases[i].hex);
        char* argv[] = {arg0, arg_X, hex, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || state->p2_wacn != cases[i].wacn || state->p2_sysid != cases[i].sysid
            || state->p2_cc != cases[i].nac || state->p2_hardset != cases[i].hardset || state->p2_cc_verified != 0U
            || state->p2_proven_nac != -1) {
            DSD_FPRINTF(stderr,
                        "-X %s: rc=%d WACN %05llX SYSID %03llX NAC %03llX hardset %d verified %u, want hardset %d\n",
                        cases[i].hex, rc, state->p2_wacn, state->p2_sysid, state->p2_cc, state->p2_hardset,
                        (unsigned)state->p2_cc_verified, cases[i].hardset);
            test_rc = 1;
        }
        freeState(state);
    }
    free(opts);
    free(state);
    return test_rc;
}

static int
expect_numeric_parse_error(const char* option, const char* value) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char* argv[] = {arg0, (char*)option, (char*)value, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    int failed = (rc != DSD_PARSE_ERROR || exit_rc != 1);
    if (failed) {
        DSD_FPRINTF(stderr, "expected numeric parse error for %s %s, got rc=%d exit_rc=%d\n", option, value, rc,
                    exit_rc);
    }

    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return failed;
}

static int
test_numeric_options_reject_trailing_junk(void) {
    int rc = 0;
    rc |= expect_numeric_parse_error("--rdio-upload-timeout-ms", "5000junk");
    rc |= expect_numeric_parse_error("--rdio-upload-retries", "3junk");
    rc |= expect_numeric_parse_error("--input-volume", "4junk");
    rc |= expect_numeric_parse_error("--input-level-warn-db", "-12.5junk");
    rc |= expect_numeric_parse_error("-U", "4532junk");
    rc |= expect_numeric_parse_error("-s", "48000junk");
    rc |= expect_numeric_parse_error("-b", "12junk");
    rc |= expect_numeric_parse_error("-b", "256");
    rc |= expect_numeric_parse_error("-b", "999");
    rc |= expect_numeric_parse_error("-D", "4junk");
    rc |= expect_numeric_parse_error("-R", "12junk");
    rc |= expect_numeric_parse_error("-R", "32768");
    rc |= expect_numeric_parse_error("-R", "40000");
    rc |= expect_numeric_parse_error("-_", "12junk");
    rc |= expect_numeric_parse_error("-g", "-1");
    return rc;
}

static int
test_H_loads_aes256_key_for_both_slots(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-H";
    char arg2[] = "20029736A5D91042 C923EB0697484433 005EFC58A1905195 E28E9C7836AA2DB8";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    const unsigned long long k1 = 0x20029736A5D91042ULL;
    const unsigned long long k2 = 0xC923EB0697484433ULL;
    const unsigned long long k3 = 0x005EFC58A1905195ULL;
    const unsigned long long k4 = 0xE28E9C7836AA2DB8ULL;

    if (state->A1[0] != k1 || state->A2[0] != k2 || state->A3[0] != k3 || state->A4[0] != k4 || state->A1[1] != k1
        || state->A2[1] != k2 || state->A3[1] != k3 || state->A4[1] != k4) {
        DSD_FPRINTF(stderr,
                    "expected A1..A4 to match key segments, got slot0=%016llX %016llX %016llX %016llX slot1=%016llX "
                    "%016llX %016llX %016llX\n",
                    (unsigned long long)state->A1[0], (unsigned long long)state->A2[0],
                    (unsigned long long)state->A3[0], (unsigned long long)state->A4[0],
                    (unsigned long long)state->A1[1], (unsigned long long)state->A2[1],
                    (unsigned long long)state->A3[1], (unsigned long long)state->A4[1]);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (state->aes_key_loaded[0] != 1 || state->aes_key_loaded[1] != 1) {
        DSD_FPRINTF(stderr, "expected aes_key_loaded[0..1]=1, got %d/%d\n", state->aes_key_loaded[0],
                    state->aes_key_loaded[1]);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    // A key load leaves the DMR encrypted-audio mute as the user set it (issue #655).
    if (opts->dmr_mute_encL != 1 || opts->dmr_mute_encR != 1) {
        DSD_FPRINTF(stderr, "expected -H to leave encrypted DMR audio muted, got L/R=%d/%d\n", opts->dmr_mute_encL,
                    opts->dmr_mute_encR);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    const uint8_t expect_bytes[32] = {
        0x20, 0x02, 0x97, 0x36, 0xA5, 0xD9, 0x10, 0x42, 0xC9, 0x23, 0xEB, 0x06, 0x97, 0x48, 0x44, 0x33,
        0x00, 0x5E, 0xFC, 0x58, 0xA1, 0x90, 0x51, 0x95, 0xE2, 0x8E, 0x9C, 0x78, 0x36, 0xAA, 0x2D, 0xB8,
    };
    if (memcmp(state->aes_key, expect_bytes, sizeof(expect_bytes)) != 0) {
        DSD_FPRINTF(stderr, "expected aes_key bytes to match key, got mismatch\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_H_zero_key_arms_dmr_decryption(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;

    char arg0[] = "dsd-neo";
    char arg1[] = "-H";
    char arg2[] = "0000000000";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (state->K1 != 0ULL || state->K2 != 0ULL || state->K3 != 0ULL || state->K4 != 0ULL) {
        DSD_FPRINTF(stderr, "expected zero -H key, got K1..K4=%llX/%llX/%llX/%llX\n", state->K1, state->K2, state->K3,
                    state->K4);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (opts->dmr_mute_encL != 1 || opts->dmr_mute_encR != 1) {
        DSD_FPRINTF(stderr, "expected zero -H key to leave the DMR mute alone, got L/R=%d/%d\n", opts->dmr_mute_encL,
                    opts->dmr_mute_encR);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (state->keyloader != 0) {
        DSD_FPRINTF(stderr, "expected -H to disable keyloader, got %d\n", state->keyloader);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
expect_H_load_without_logging(const char* key_arg, int show_keys, unsigned long long first_segment,
                              unsigned int segment_count) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg_show[] = "--show-keys";
    char arg_h[] = "-H";
    char key_buf[128];
    DSD_SNPRINTF(key_buf, sizeof key_buf, "%s", key_arg);
    key_buf[sizeof key_buf - 1U] = '\0';
    char* argv_show[] = {arg0, arg_show, arg_h, key_buf, NULL};
    char* argv_hidden[] = {arg0, arg_h, key_buf, NULL};
    char** argv = show_keys ? argv_show : argv_hidden;
    int argc = show_keys ? 4 : 3;

    char output[2048];
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, output, sizeof(output));

    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE || argc_effective != 3 || opts->show_keys != show_keys) {
        DSD_FPRINTF(stderr, "unexpected -H parse result or key-display policy\n");
        test_rc = 1;
    }
    if (state->K1 != first_segment || state->hytera_key_segments != segment_count) {
        DSD_FPRINTF(stderr, "successful -H parse did not install the expected key\n");
        test_rc = 1;
    }
    if (output[0] != '\0') {
        DSD_FPRINTF(stderr, "successful -H key loading must not emit diagnostics\n");
        test_rc = 1;
    }
    DSD_SECURE_ZERO(key_buf, sizeof key_buf);
    DSD_SECURE_ZERO(output, sizeof output);

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_H_loading_is_silent_with_or_without_show_keys(void) {
    int rc = 0;
    for (int show_keys = 0; show_keys <= 1; ++show_keys) {
        rc |= expect_H_load_without_logging("0123456789", show_keys, 0x0123456789ULL, 1);
        rc |= expect_H_load_without_logging("736B9A9C5645288B 243AD5CB8701EF8A", show_keys, 0x736B9A9C5645288BULL, 2);
        rc |= expect_H_load_without_logging("20029736A5D91042 C923EB0697484433 005EFC58A1905195 E28E9C7836AA2DB8",
                                            show_keys, 0x20029736A5D91042ULL, 4);
    }
    return rc;
}

static int
test_b_loads_basic_privacy_key_and_unmutes_dmr(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-b";
    char arg2[] = "42";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (state->K != 42ULL || opts->dmr_mute_encL != 1 || opts->dmr_mute_encR != 1) {
        DSD_FPRINTF(stderr, "expected -b 42 to set K=42 and leave the DMR mute, got K=%llu L/R=%d/%d\n", state->K,
                    opts->dmr_mute_encL, opts->dmr_mute_encR);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_b_zero_key_arms_dmr_decryption(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;

    char arg0[] = "dsd-neo";
    char arg1[] = "-b";
    char arg2[] = "0";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (state->K != 0ULL || opts->dmr_mute_encL != 1 || opts->dmr_mute_encR != 1) {
        DSD_FPRINTF(stderr, "expected -b 0 to set K=0 and leave the DMR mute, got K=%llu L/R=%d/%d\n", state->K,
                    opts->dmr_mute_encL, opts->dmr_mute_encR);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_b_accepts_basic_privacy_table_max(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-b";
    char arg2[] = "255";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (state->K != 255ULL || opts->dmr_mute_encL != 1 || opts->dmr_mute_encR != 1) {
        DSD_FPRINTF(stderr, "expected -b 255 to set K=255 and leave the DMR mute, got K=%llu L/R=%d/%d\n", state->K,
                    opts->dmr_mute_encL, opts->dmr_mute_encR);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

/* Issue #1037 B1: -2 past 16 bits is refused before anything runs (it kept the low 16 bits); TYT BP stays off. */
static int
test_2_refuses_tyt_basic_privacy_key_past_16_bits(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[] = "-2";
    char arg2[] = "12345";
    char* argv[] = {arg0, arg1, arg2, NULL};
    int exit_rc = -1;
    const int rc = dsd_parse_args(3, argv, opts, state, NULL, &exit_rc);
    const int failed = rc != DSD_PARSE_ERROR || exit_rc != 1 || state->tyt_bp != 0 || state->tyt_bp_key != 0U;
    if (failed) {
        DSD_FPRINTF(stderr, "expected -2 12345 refused, got rc=%d exit_rc=%d tyt_bp=%d key=%X\n", rc, exit_rc,
                    state->tyt_bp, (unsigned int)state->tyt_bp_key);
    }
    freeState(state);
    free(opts);
    free(state);
    return failed;
}

static int
test_1_loads_rc4_key_for_both_slots_and_allows_spaces(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-1";
    char arg2[] = "12 34 56 78 91";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    const unsigned long long expect = 0x1234567891ULL;
    if (state->R != expect || state->RR != expect) {
        DSD_FPRINTF(stderr, "expected R/RR=%010llX, got %010llX/%010llX\n", expect, state->R, state->RR);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_1_loads_rc4_key_allows_0x_prefix(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-1";
    char arg2[] = "0x1234567891";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    const unsigned long long expect = 0x1234567891ULL;
    if (state->R != expect || state->RR != expect) {
        DSD_FPRINTF(stderr, "expected R/RR=%010llX, got %010llX/%010llX\n", expect, state->R, state->RR);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_R_loads_nxdn_scrambler_key_and_disables_keyloader(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    state->keyloader = 1;

    char arg0[] = "dsd-neo";
    char arg1[] = "-R";
    char arg2[] = "32767";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->R != 0x7FFFULL || state->keyloader != 0 || opts->symbol_out_file[0] != '\0') {
        DSD_FPRINTF(stderr, "expected -R to set R and disable keyloader, got R=%llX keyloader=%d symbol='%s'\n",
                    state->R, state->keyloader, opts->symbol_out_file);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
expect_pn95_seed_arg(const char* value, uint16_t want) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-_";
    char arg2[32];
    DSD_SNPRINTF(arg2, sizeof(arg2), "%s", value);
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int parse_rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    int failed = 0;
    if (parse_rc != DSD_PARSE_CONTINUE || state->nxdn_pn95_seed != want) {
        DSD_FPRINTF(stderr, "expected -_ %s to set seed %u, got rc=%d exit_rc=%d seed=%u\n", value, (unsigned)want,
                    parse_rc, exit_rc, (unsigned)state->nxdn_pn95_seed);
        failed = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return failed;
}

static int
test_nxdn_pn95_seed_option_matches_reference_bounds(void) {
    int rc = 0;
    rc |= expect_pn95_seed_arg("1", 1U);
    rc |= expect_pn95_seed_arg("0", 228U);
    rc |= expect_pn95_seed_arg("512", 511U);
    return rc;
}

static const char*
test_tmp_dir(void) {
    const char* dir = getenv("TMPDIR");
#if DSD_PLATFORM_WIN_NATIVE
    if (!dir || !*dir) {
        dir = getenv("TEMP");
    }
    if (!dir || !*dir) {
        dir = getenv("TMP");
    }
#else
    if (!dir || !*dir) {
        dir = "/tmp";
    }
#endif
    if (!dir || !*dir) {
        dir = ".";
    }
    return dir;
}

static char
test_path_sep(void) {
#if DSD_PLATFORM_WIN_NATIVE
    return '\\';
#else
    return '/';
#endif
}

static int
test_create_temp_ini_with_contents(const char* contents, char* out_path, size_t out_path_size) {
    if (!contents || !out_path || out_path_size == 0) {
        return -1;
    }

    char tmpl[1024];
    DSD_SNPRINTF(tmpl, sizeof tmpl, "%s", "dsdneo_bootstrap_XXXXXX");

    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);

    if (DSD_SNPRINTF(out_path, out_path_size, "%s.ini", tmpl) >= (int)out_path_size) {
        (void)remove(tmpl);
        return -1;
    }

    if (rename(tmpl, out_path) != 0) {
        (void)remove(tmpl);
        return -1;
    }

    FILE* fp = dsd_fopen_private(out_path, "w");
    if (!fp) {
        (void)remove(out_path);
        return -1;
    }

    fputs(contents, fp);
    fclose(fp);
    return 0;
}

static int
test_create_temp_ini_in_tmpdir_with_contents(const char* contents, char* out_path, size_t out_path_size) {
    if (!contents || !out_path || out_path_size == 0) {
        return -1;
    }

    char tmpl[1024];
    if (dsd_test_path_join(tmpl, sizeof tmpl, test_tmp_dir(), "dsdneo_bootstrap_abs_XXXXXX") != 0) {
        return -1;
    }

    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);

    if (DSD_SNPRINTF(out_path, out_path_size, "%s.ini", tmpl) >= (int)out_path_size) {
        (void)remove(tmpl);
        return -1;
    }

    if (rename(tmpl, out_path) != 0) {
        (void)remove(tmpl);
        return -1;
    }

    FILE* fp = dsd_fopen_private(out_path, "w");
    if (!fp) {
        (void)remove(out_path);
        return -1;
    }

    fputs(contents, fp);
    fclose(fp);
    return 0;
}

static int
test_create_temp_ini(char* out_path, size_t out_path_size) {
    if (!out_path || out_path_size == 0) {
        return -1;
    }
    return test_create_temp_ini_with_contents("[input]\n"
                                              "source = \"rtl\"\n"
                                              "rtl_device = 0\n"
                                              "rtl_freq = \"100000000\"\n"
                                              "\n"
                                              "[trunking]\n"
                                              "enabled = true\n",
                                              out_path, out_path_size);
}

static const char* k_p25_bandplan_csv_contents = "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid\n"
                                                 "0,851006250,6250,1,-45000000,12500,,\n";

static int
test_create_temp_csv_with_contents(const char* contents, char* out_path, size_t out_path_size) {
    if (!contents || !out_path || out_path_size == 0) {
        return -1;
    }

    char tmpl[1024];
    DSD_SNPRINTF(tmpl, sizeof tmpl, "%s", "dsdneo_bootstrap_csv_XXXXXX");

    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);

    if (DSD_SNPRINTF(out_path, out_path_size, "%s.csv", tmpl) >= (int)out_path_size) {
        (void)remove(tmpl);
        return -1;
    }

    if (rename(tmpl, out_path) != 0) {
        (void)remove(tmpl);
        return -1;
    }

    FILE* fp = dsd_fopen_private(out_path, "w");
    if (!fp) {
        (void)remove(out_path);
        return -1;
    }

    fputs(contents, fp);
    fclose(fp);
    return 0;
}

static int
test_create_temp_raw_pcm_file(const char* prefix, const short* samples, size_t sample_count, const char* suffix,
                              char* out_path, size_t out_path_size) {
    if (!prefix || !samples || sample_count == 0 || !suffix || !out_path || out_path_size == 0) {
        return -1;
    }

    const char sep = test_path_sep();
    const char* tdir = test_tmp_dir();

    char tmpl[1024];
    size_t tdir_len = strlen(tdir);
    if (tdir_len > 0 && (tdir[tdir_len - 1] == '/' || tdir[tdir_len - 1] == '\\')) {
        DSD_SNPRINTF(tmpl, sizeof tmpl, "%s%s_XXXXXX", tdir, prefix);
    } else {
        DSD_SNPRINTF(tmpl, sizeof tmpl, "%s%c%s_XXXXXX", tdir, sep, prefix);
    }

    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);

    if (DSD_SNPRINTF(out_path, out_path_size, "%s%s", tmpl, suffix) >= (int)out_path_size) {
        (void)remove(tmpl);
        return -1;
    }

    if (rename(tmpl, out_path) != 0) {
        (void)remove(tmpl);
        return -1;
    }

    FILE* fp = dsd_fopen_private(out_path, "wb");
    if (!fp) {
        (void)remove(out_path);
        return -1;
    }

    size_t nwritten = fwrite(samples, sizeof(samples[0]), sample_count, fp);
    fclose(fp);
    if (nwritten != sample_count) {
        (void)remove(out_path);
        return -1;
    }

    return 0;
}

static int
test_create_temp_vertex_ks_csv(char* out_path, size_t out_path_size, int malformed) {
    if (!out_path || out_path_size == 0) {
        return -1;
    }

    char tmpl[1024];
    DSD_SNPRINTF(tmpl, sizeof tmpl, "%s", "dsdneo_vertex_ks_XXXXXX");

    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);

    if (DSD_SNPRINTF(out_path, out_path_size, "%s.csv", tmpl) >= (int)out_path_size) {
        (void)remove(tmpl);
        return -1;
    }

    if (rename(tmpl, out_path) != 0) {
        (void)remove(tmpl);
        return -1;
    }

    FILE* fp = dsd_fopen_private(out_path, "w");
    if (!fp) {
        (void)remove(out_path);
        return -1;
    }

    if (malformed) {
        fputs("key_hex,keystream_spec\n"
              "1234567891,broken\n",
              fp);
    } else {
        fputs("key_hex,keystream_spec\n"
              "1234567891,8:F0:2:3\n",
              fp);
    }

    fclose(fp);
    return 0;
}

static int
test_create_temp_iq_fixture(char* out_metadata_path, size_t out_metadata_path_size, char* out_data_path,
                            size_t out_data_path_size) {
    if (!out_metadata_path || out_metadata_path_size == 0 || !out_data_path || out_data_path_size == 0) {
        return -1;
    }

    /*
     * Create the binary IQ payload first, then write metadata that references it
     * by basename. This keeps fixture paths portable while still exercising the
     * replay loader's relative-path resolution.
     */
    const char sep = test_path_sep();
    const char* tdir = test_tmp_dir();

    char tmpl[1024];
    size_t tdir_len = strlen(tdir);
    if (tdir_len > 0 && (tdir[tdir_len - 1] == '/' || tdir[tdir_len - 1] == '\\')) {
        DSD_SNPRINTF(tmpl, sizeof tmpl, "%sdsdneo_iq_cli_XXXXXX", tdir);
    } else {
        DSD_SNPRINTF(tmpl, sizeof tmpl, "%s%c%s", tdir, sep, "dsdneo_iq_cli_XXXXXX");
    }

    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);

    char data_path[1024];
    if (DSD_SNPRINTF(data_path, sizeof data_path, "%s.iq", tmpl) >= (int)sizeof(data_path)) {
        (void)remove(tmpl);
        return -1;
    }
    if (rename(tmpl, data_path) != 0) {
        (void)remove(tmpl);
        return -1;
    }

    FILE* data_fp = dsd_fopen_private(data_path, "wb");
    if (!data_fp) {
        (void)remove(data_path);
        return -1;
    }
    static const unsigned char kData[16] = {0x7f, 0x80, 0x10, 0xf0, 0x20, 0xe0, 0x30, 0xd0,
                                            0x40, 0xc0, 0x50, 0xb0, 0x60, 0xa0, 0x70, 0x90};
    if (fwrite(kData, 1, sizeof(kData), data_fp) != sizeof(kData)) {
        fclose(data_fp);
        (void)remove(data_path);
        return -1;
    }
    fclose(data_fp);

    char metadata_path[1024];
    if (DSD_SNPRINTF(metadata_path, sizeof metadata_path, "%s.json", data_path) >= (int)sizeof(metadata_path)) {
        (void)remove(data_path);
        return -1;
    }
    FILE* meta_fp = dsd_fopen_private(metadata_path, "w");
    if (!meta_fp) {
        (void)remove(data_path);
        return -1;
    }

    const char* data_file = strrchr(data_path, '/');
    const char* data_file_win = strrchr(data_path, '\\');
    if (data_file_win && (!data_file || data_file_win > data_file)) {
        data_file = data_file_win;
    }
    data_file = data_file ? (data_file + 1) : data_path;

    // The bootstrap tests only need a small valid v1 capture descriptor.
    int n = DSD_FPRINTF(meta_fp,
                        "{\n"
                        "  \"format\": \"dsd-neo-iq\",\n"
                        "  \"version\": 1,\n"
                        "  \"sample_format\": \"cu8\",\n"
                        "  \"iq_order\": \"IQ\",\n"
                        "  \"endianness\": \"none\",\n"
                        "  \"capture_stage\": \"post_mute_pre_widen\",\n"
                        "  \"sample_rate_hz\": 1536000,\n"
                        "  \"center_frequency_hz\": 851375000,\n"
                        "  \"capture_center_frequency_hz\": 851759000,\n"
                        "  \"ppm\": 0,\n"
                        "  \"tuner_gain_tenth_db\": 220,\n"
                        "  \"rtl_dsp_bw_khz\": 48,\n"
                        "  \"base_decimation\": 32,\n"
                        "  \"post_downsample\": 1,\n"
                        "  \"demod_rate_hz\": 48000,\n"
                        "  \"offset_tuning_enabled\": false,\n"
                        "  \"fs4_shift_enabled\": true,\n"
                        "  \"combine_rotate_enabled\": true,\n"
                        "  \"muted_bytes_excluded\": true,\n"
                        "  \"contains_retunes\": false,\n"
                        "  \"capture_retune_count\": 0,\n"
                        "  \"source_backend\": \"rtl\",\n"
                        "  \"source_args\": \"dev=0\",\n"
                        "  \"capture_started_utc\": \"2026-01-01T00:00:00Z\",\n"
                        "  \"data_file\": \"%s\",\n"
                        "  \"data_bytes\": 16,\n"
                        "  \"capture_drops\": 0,\n"
                        "  \"capture_drop_blocks\": 0,\n"
                        "  \"input_ring_drops\": 0,\n"
                        "  \"notes\": \"\"\n"
                        "}\n",
                        data_file);
    fclose(meta_fp);
    if (n <= 0) {
        (void)remove(metadata_path);
        (void)remove(data_path);
        return -1;
    }

    DSD_SNPRINTF(out_data_path, out_data_path_size, "%s", data_path);
    DSD_SNPRINTF(out_metadata_path, out_metadata_path_size, "%s", metadata_path);
    return 0;
}

static int
test_bootstrap_treats_lone_ini_as_config(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    // Make test deterministic: avoid env-config interference and skip bootstrap UI.
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    char cfg_path[1024];
    if (test_create_temp_ini(cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char* argv[] = {arg0, cfg_path, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(2, argv, opts, state, &argc_effective, &exit_rc);

    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    // Ensure it behaves like "--config <path>" by compacting the effective argc down to argv[0] only.
    if (argc_effective != 1) {
        DSD_FPRINTF(stderr, "expected argc_effective=1, got %d\n", argc_effective);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (!state->config_autosave_enabled || strcmp(state->config_autosave_path, cfg_path) != 0) {
        DSD_FPRINTF(stderr, "expected config_autosave_path=%s, got %s (enabled=%d)\n", cfg_path,
                    state->config_autosave_path, state->config_autosave_enabled);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (opts->trunk_enable != 1) {
        DSD_FPRINTF(stderr, "expected trunking enabled from config, got trunk_enable=%d\n", opts->trunk_enable);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    if (strncmp(opts->audio_in_dev, "rtl:", 4) != 0) {
        DSD_FPRINTF(stderr, "expected RTL input from config, got audio_in_dev=%s\n", opts->audio_in_dev);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_bootstrap_accepts_explicit_config_path_outside_cwd(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("[input]\n"
                                                     "source = \"rtl\"\n"
                                                     "rtl_device = 0\n"
                                                     "rtl_freq = \"100000000\"\n"
                                                     "\n"
                                                     "[trunking]\n"
                                                     "enabled = true\n",
                                                     cfg_path, sizeof cfg_path)
        != 0) {
        DSD_FPRINTF(stderr, "failed to create external temp ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected external config rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc,
                    exit_rc);
        test_rc = 1;
    }
    if (!state->config_autosave_enabled || strcmp(state->config_autosave_path, cfg_path) != 0) {
        DSD_FPRINTF(stderr, "expected external config_autosave_path=%s, got %s (enabled=%d)\n", cfg_path,
                    state->config_autosave_path, state->config_autosave_enabled);
        test_rc = 1;
    }
    if (opts->trunk_enable != 1) {
        DSD_FPRINTF(stderr, "expected trunking from external config, got trunk_enable=%d\n", opts->trunk_enable);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_config_trunking_preserves_terminal_frontend(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("[input]\n"
                                                     "source = \"rtl\"\n"
                                                     "rtl_device = 0\n"
                                                     "rtl_freq = \"100000000\"\n"
                                                     "\n"
                                                     "[trunking]\n"
                                                     "enabled = true\n",
                                                     cfg_path, sizeof cfg_path)
        != 0) {
        DSD_FPRINTF(stderr, "failed to create external temp ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--frontend";
    char arg4[] = "terminal";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected terminal frontend bootstrap continue, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (argc_effective != 1 || !state->cli_argv) {
        DSD_FPRINTF(stderr, "expected compacted CLI to consume --frontend terminal, argc=%d\n", argc_effective);
        test_rc = 1;
    }
    if (opts->trunk_enable != 1) {
        DSD_FPRINTF(stderr, "expected config trunking preserved with --frontend terminal, got trunk_enable=%d\n",
                    opts->trunk_enable);
        test_rc = 1;
    }
    if (opts->frontend_kind != DSD_FRONTEND_TERMINAL) {
        DSD_FPRINTF(stderr, "expected --frontend terminal to set terminal kind, got frontend_kind=%d\n",
                    opts->frontend_kind);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_config_trunking_preserves_N_terminal_alias(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"rtl\"\n"
                             "rtl_device = 0\n"
                             "rtl_freq = \"100000000\"\n"
                             "\n"
                             "[output]\n"
                             "frontend = \"none\"\n"
                             "\n"
                             "[trunking]\n"
                             "enabled = true\n";

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create external temp ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-N";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected -N terminal alias bootstrap continue, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (argc_effective != 2 || !state->cli_argv || !state->cli_argv[1] || state->cli_argv[1][0] != '\0') {
        DSD_FPRINTF(stderr, "expected retained CLI to omit parsed -N, argc=%d arg1=%s\n", argc_effective,
                    (argc_effective > 1 && state->cli_argv && state->cli_argv[1]) ? state->cli_argv[1] : "(missing)");
        test_rc = 1;
    }
    if (opts->trunk_enable != 1) {
        DSD_FPRINTF(stderr, "expected config trunking preserved with -N, got trunk_enable=%d\n", opts->trunk_enable);
        test_rc = 1;
    }
    if (opts->frontend_kind != DSD_FRONTEND_TERMINAL) {
        DSD_FPRINTF(stderr, "expected -N to override configured frontend, got frontend_kind=%d\n", opts->frontend_kind);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_missing_explicit_config_keeps_autosave_path(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("", cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp ini for missing-path test\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    (void)remove(cfg_path);

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected missing explicit config to continue, got rc=%d (exit_rc=%d)\n", rc, exit_rc);
        test_rc = 1;
    }
    if (!state->config_autosave_enabled || strcmp(state->config_autosave_path, cfg_path) != 0) {
        DSD_FPRINTF(stderr, "expected missing config_autosave_path=%s, got %s (enabled=%d)\n", cfg_path,
                    state->config_autosave_path, state->config_autosave_enabled);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* A config that is there but does not load (here a version this build does not know) is left as it is: the start goes
   on without it, and the exit autosave, which would replace it with the session's settings, is off. */
static int
test_bootstrap_unloadable_config_turns_autosave_off(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("version = 2\n\n[mode]\ndecode = \"dmr\"\n", cfg_path,
                                                     sizeof cfg_path)
        != 0) {
        DSD_FPRINTF(stderr, "failed to create temp ini for unloadable-config test\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char* argv[] = {arg0, arg1, cfg_path, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected an unloadable config to continue, got rc=%d (exit_rc=%d)\n", rc, exit_rc);
        test_rc = 1;
    }
    if (state->config_autosave_enabled || state->config_autosave_path[0] != '\0') {
        DSD_FPRINTF(stderr, "expected an unloadable config to turn autosave off, got enabled=%d path=%s\n",
                    state->config_autosave_enabled, state->config_autosave_path);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Whether the file at @p path holds exactly @p want. */
static int
config_chain_file_holds(const char* path, const char* want) {
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    if (!f) {
        return 0;
    }
    char got[256];
    const size_t n = fread(got, 1U, sizeof got, f);
    (void)fclose(f);
    return n == strlen(want) && memcmp(got, want, n) == 0;
}

/* Issue #947: `--config '$A'`, A holding `$B` and B `$C`, names the file `$B` (the path expanded once, as every path
   is): the loader's open of that file says whether it is there, and the exit autosave writes that same file. The
   loader expanded the expanded name twice more and found `$C`'s value missing, while the autosave, expanding it once
   more, replaced a file literally named `$C`. With `$B` there but not loadable, autosave is off. */
static int
bootstrap_config_chain_case(int b_unloadable) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    dsdneoUserConfig* saved = (dsdneoUserConfig*)calloc(1, sizeof(dsdneoUserConfig));
    dsd_test_temp_cwd cwd;
    if (!opts || !state || !saved || dsd_test_temp_cwd_enter(&cwd, "dsdneo_cli_config_chain") != 0) {
        free(opts);
        free(state);
        free(saved);
        DSD_FPRINTF(stderr, "config chain fixture\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    (void)dsd_test_setenv("DSD_TEST_CFG_CHAIN_A", "$DSD_TEST_CFG_CHAIN_B", 1);
    (void)dsd_test_setenv("DSD_TEST_CFG_CHAIN_B", "$DSD_TEST_CFG_CHAIN_C", 1);
    (void)dsd_test_setenv("DSD_TEST_CFG_CHAIN_C", "missing.ini", 1);

    static const char k_c[] = "# the file literally named $C\n";
    static const char k_b[] = "version = 2\n";
    int test_rc = 0;
    FILE* f = dsd_fopen_private("$DSD_TEST_CFG_CHAIN_C", "wb");
    test_rc |= (f == NULL || fputs(k_c, f) < 0);
    if (f) {
        test_rc |= fclose(f) != 0;
    }
    if (b_unloadable) {
        f = dsd_fopen_private("$DSD_TEST_CFG_CHAIN_B", "wb");
        test_rc |= (f == NULL || fputs(k_b, f) < 0);
        if (f) {
            test_rc |= fclose(f) != 0;
        }
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[] = "$DSD_TEST_CFG_CHAIN_A";
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    const int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "config chain (b unloadable %d): rc=%d exit_rc=%d\n", b_unloadable, rc, exit_rc);
        test_rc = 1;
    }
    if (b_unloadable) {
        if (state->config_autosave_enabled) {
            DSD_FPRINTF(stderr, "config chain: autosave on for an unloadable $B (path %s)\n",
                        state->config_autosave_path);
            test_rc = 1;
        }
    } else if (!state->config_autosave_enabled) {
        DSD_FPRINTF(stderr, "config chain: autosave off for a missing $B\n");
        test_rc = 1;
    } else {
        /* The exit autosave, as the engine writes it. */
        dsd_snapshot_opts_to_user_config(opts, state, saved);
        if (dsd_user_config_save_atomic(state->config_autosave_path, saved) != 0) {
            DSD_FPRINTF(stderr, "config chain: the exit autosave did not write\n");
            test_rc = 1;
        }
        dsdneoUserConfig* back = (dsdneoUserConfig*)calloc(1, sizeof(dsdneoUserConfig));
        if (!back || dsd_user_config_load("$DSD_TEST_CFG_CHAIN_A", back) != 0) {
            DSD_FPRINTF(stderr, "config chain: the file the autosave wrote is not the one a load of $A reads\n");
            test_rc = 1;
        }
        free(back);
    }
    if (!config_chain_file_holds("$DSD_TEST_CFG_CHAIN_C", k_c)) {
        DSD_FPRINTF(stderr, "config chain (b unloadable %d): the file literally named $C was written\n", b_unloadable);
        test_rc = 1;
    }
    if (b_unloadable && !config_chain_file_holds("$DSD_TEST_CFG_CHAIN_B", k_b)) {
        DSD_FPRINTF(stderr, "config chain: the unloadable $B was written\n");
        test_rc = 1;
    }
    (void)remove("$DSD_TEST_CFG_CHAIN_B");
    (void)remove("$DSD_TEST_CFG_CHAIN_C");
    (void)remove("missing.ini");
    (void)dsd_test_unsetenv("DSD_TEST_CFG_CHAIN_A");
    (void)dsd_test_unsetenv("DSD_TEST_CFG_CHAIN_B");
    (void)dsd_test_unsetenv("DSD_TEST_CFG_CHAIN_C");
    test_rc |= dsd_test_temp_cwd_leave(&cwd) != 0;
    freeState(state);
    free(opts);
    free(state);
    free(saved);
    return test_rc;
}

static int
test_bootstrap_config_chain_loads_and_saves_one_file(void) {
    return bootstrap_config_chain_case(0) | bootstrap_config_chain_case(1);
}

/* Issue #947: --validate-config checks the files a start would load. `$A` naming a file in a directory literally named
   `$B` (B unset) is that file once expanded, and its include beside it is `$B/sub.ini` as resolved; validating either
   name expanded `$B` again and found no file. */
static int
test_bootstrap_validate_config_expands_the_path_once(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    dsd_test_temp_cwd cwd;
    if (!opts || !state || dsd_test_temp_cwd_enter(&cwd, "dsdneo_cli_validate_once") != 0) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "validate once fixture\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    (void)dsd_test_unsetenv("DSD_TEST_VALIDATE_B");
    (void)dsd_test_setenv("DSD_TEST_VALIDATE_A", "$DSD_TEST_VALIDATE_B/ok.ini", 1);
    int test_rc = dsd_mkdir("$DSD_TEST_VALIDATE_B", 0700) != 0;
    /* Its include, beside it, is resolved against that directory: opened as resolved, as the loader opens it. */
    FILE* f = dsd_fopen_private("$DSD_TEST_VALIDATE_B/ok.ini", "wb");
    test_rc |= (f == NULL || fputs("version = 1\ninclude = \"sub.ini\"\n", f) < 0);
    if (f) {
        test_rc |= fclose(f) != 0;
    }
    f = dsd_fopen_private("$DSD_TEST_VALIDATE_B/sub.ini", "wb");
    test_rc |= (f == NULL || fputs("version = 1\n", f) < 0);
    if (f) {
        test_rc |= fclose(f) != 0;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--validate-config";
    char arg2[] = "$DSD_TEST_VALIDATE_A";
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    const int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc == DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "validate once: rc=%d exit_rc=%d (want an exit with 0)\n", rc, exit_rc);
        test_rc = 1;
    }
    (void)remove("$DSD_TEST_VALIDATE_B/ok.ini");
    (void)remove("$DSD_TEST_VALIDATE_B/sub.ini");
    (void)dsd_test_rmdir("$DSD_TEST_VALIDATE_B");
    (void)dsd_test_unsetenv("DSD_TEST_VALIDATE_A");
    test_rc |= dsd_test_temp_cwd_leave(&cwd) != 0;
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Issue #947: a config path naming a DSD_NEO_ variable, as the expander reads names, gets no autosave (the session's
   settings may set the variable, and the exit would write another file than the one loaded), but stays the session's
   config for an explicit save; a path naming another variable keeps its autosave. */
static int
bootstrap_autosave_for_named_path(const char* given, int* enabled) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    dsd_test_temp_cwd cwd;
    if (!opts || !state || dsd_test_temp_cwd_enter(&cwd, "dsdneo_cli_autosave_var") != 0) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "autosave var fixture\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[256];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", given);
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int test_rc = 0;
    const int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "autosave var %s: rc=%d exit_rc=%d\n", given, rc, exit_rc);
        test_rc = 1;
    }
    *enabled = state->config_autosave_enabled;
    if (strcmp(state->config_autosave_path, given) != 0) {
        DSD_FPRINTF(stderr, "autosave var %s: the session's config path is '%s'\n", given, state->config_autosave_path);
        test_rc = 1;
    }
    test_rc |= dsd_test_temp_cwd_leave(&cwd) != 0;
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_no_autosave_through_a_session_variable(void) {
    static const struct {
        const char* path;
        int want_enabled;
    } k_cases[] = {
        {"profile$DSD_NEO_TEST_AUTOSAVE_SUFFIX.ini", 0},
        {"profile${DSD_NEO_TEST_AUTOSAVE_SUFFIX}.ini", 0},
        {"profile$dsd_neo_test_autosave_suffix.ini", 0},
        {"profile$DSD_TEST_AUTOSAVE_SUFFIX.ini", 1},
        {"profile.ini", 1},
        /* No closing brace: the expander reads `$` as itself. A braced name is one name, `$` and all. */
        {"profile${DSD_NEO_TEST_AUTOSAVE_SUFFIX.ini", 1},
        {"profile${DSD_TEST_OTHER$DSD_NEO_TEST_AUTOSAVE_SUFFIX}.ini", 1},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        int enabled = -1;
        rc |= bootstrap_autosave_for_named_path(k_cases[i].path, &enabled);
        if (enabled != k_cases[i].want_enabled) {
            DSD_FPRINTF(stderr, "autosave for --config %s: %d, want %d\n", k_cases[i].path, enabled,
                        k_cases[i].want_enabled);
            rc |= 1;
        }
    }
    return rc;
}

/* Issue #947: the exit autosave keeps an explicit config path as given, so one too long to keep whole (whatever it
   expands to) is refused at the start rather than autosaved through a cut name. */
static int
test_bootstrap_rejects_a_config_path_the_autosave_cannot_keep(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    (void)dsd_test_unsetenv("DSD_TEST_LONG_UNSET");
    /* At least sizeof config_autosave_path characters of unset references, expanding to nothing, then a short name. */
    static char long_path[sizeof(((dsd_state*)0)->config_autosave_path) + 64];
    static const char k_ref[] = "${DSD_TEST_LONG_UNSET}";
    size_t used = 0;
    while (used < sizeof(((dsd_state*)0)->config_autosave_path)) {
        DSD_MEMCPY(long_path + used, k_ref, sizeof k_ref - 1U);
        used += sizeof k_ref - 1U;
    }
    DSD_SNPRINTF(long_path + used, sizeof long_path - used, "%s", "p.ini");
    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char* argv[] = {arg0, arg1, long_path, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int test_rc = 0;
    const int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || state->config_autosave_enabled) {
        DSD_FPRINTF(stderr, "config path the autosave cannot keep: rc=%d exit_rc=%d autosave=%d\n", rc, exit_rc,
                    state->config_autosave_enabled);
        test_rc = 1;
    }
    freeState(state);

    /* The same path as DSD_NEO_CONFIG, whose runtime config copy is cut to fit: refused by the value as set. */
    DSD_MEMSET(opts, 0, sizeof *opts);
    DSD_MEMSET(state, 0, sizeof *state);
    initOpts(opts);
    initState(state);
    (void)dsd_test_setenv("DSD_NEO_CONFIG", long_path, 1);
    char* argv_env[] = {arg0, NULL};
    exit_rc = -1;
    const int env_rc = dsd_runtime_bootstrap(1, argv_env, opts, state, &argc_effective, &exit_rc);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    if (env_rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || state->config_autosave_enabled) {
        DSD_FPRINTF(stderr, "DSD_NEO_CONFIG the autosave cannot keep: rc=%d exit_rc=%d autosave=%d\n", env_rc, exit_rc,
                    state->config_autosave_enabled);
        test_rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_rejects_too_long_explicit_config_path(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    char too_long_path[3072];
    DSD_MEMSET(too_long_path, 'a', sizeof too_long_path);
    too_long_path[sizeof too_long_path - 1] = '\0';

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char* argv[] = {arg0, arg1, too_long_path, NULL};

    int argc_effective = 99;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected too-long config path error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (state->config_autosave_enabled || state->config_autosave_path[0] != '\0') {
        DSD_FPRINTF(stderr, "expected invalid config path to leave autosave disabled, got enabled=%d path=%s\n",
                    state->config_autosave_enabled, state->config_autosave_path);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_guard_rejects_invalid_arguments(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char* argv[] = {arg0, NULL};

    int exit_rc = -1;
    int test_rc = 0;
    int rc = dsd_runtime_bootstrap(1, argv, NULL, state, NULL, &exit_rc);
    if (rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected NULL opts guard error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    exit_rc = -1;
    rc = dsd_runtime_bootstrap(1, argv, opts, NULL, NULL, &exit_rc);
    if (rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected NULL state guard error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    exit_rc = -1;
    rc = dsd_runtime_bootstrap(-1, argv, opts, state, NULL, &exit_rc);
    if (rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected negative argc guard error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    exit_rc = -1;
    rc = dsd_runtime_bootstrap(1, NULL, opts, state, NULL, &exit_rc);
    if (rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected NULL argv guard error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_validate_config_accepts_external_path(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("[input]\n"
                                                     "source = \"pulse\"\n",
                                                     cfg_path, sizeof cfg_path)
        != 0) {
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--validate-config";
    char arg2[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected external validate to exit 0, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Issue #947: a DSD_NEO_CONFIG naming a Pulse device the loader refuses stops a start, but --validate-config opens no
   device: it validates the file it names (exit 0 for a valid one), or, given no file, the refused config itself, which
   the validator reports as an error (exit 1, from the validation, not the start's refusal). Its command line is parsed
   as any other first: an unknown option fails it (exit 1), as it does whatever the config holds; it validated the file
   and exited 0. */
static int
test_bootstrap_validate_config_runs_despite_refused_env_config(void) {
    static char name[DSD_AUDIO_DEVICE_NAME_MAX + 2];
    DSD_MEMSET(name, 'n', DSD_AUDIO_DEVICE_NAME_MAX + 1);
    name[DSD_AUDIO_DEVICE_NAME_MAX + 1] = '\0';
    static char ini[1024];
    DSD_SNPRINTF(ini, sizeof ini, "[output]\npulse_sink = \"%s\"\n", name);
    char refused_path[1024];
    char good_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents(ini, refused_path, sizeof refused_path) != 0) {
        return 1;
    }
    if (test_create_temp_ini_in_tmpdir_with_contents("[input]\nsource = \"pulse\"\n", good_path, sizeof good_path)
        != 0) {
        (void)remove(refused_path);
        return 1;
    }
    int test_rc = 0;
    for (int run = 0; run < 3; run++) {
        const int own = run == 1;
        const int bogus = run == 2;
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            test_rc = 1;
            break;
        }
        initOpts(opts);
        initState(state);
        (void)dsd_test_setenv("DSD_NEO_CONFIG", refused_path, 1);
        (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
        char arg0[] = "dsd-neo";
        char arg1[] = "--validate-config";
        char arg3[] = "--bogus";
        char* argv[] = {arg0, arg1, good_path, arg3, NULL};
        const int argc = own ? 2 : (bogus ? 4 : 3);
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &exit_rc);
        const int want_rc = bogus ? DSD_BOOTSTRAP_ERROR : DSD_BOOTSTRAP_EXIT;
        const int want_exit = (own || bogus) ? 1 : 0;
        if (rc != want_rc || exit_rc != want_exit) {
            DSD_FPRINTF(stderr, "validate %s with a refused DSD_NEO_CONFIG: rc=%d exit_rc=%d (want rc %d, exit %d)\n",
                        own ? "of that config" : (bogus ? "with an unknown option" : "of another file"), rc, exit_rc,
                        want_rc, want_exit);
            test_rc = 1;
        }
        (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
        freeState(state);
        free(opts);
        free(state);
    }
    (void)remove(refused_path);
    (void)remove(good_path);
    return test_rc;
}

static int
test_bootstrap_validate_config_reports_trunk_scan_diagnostics(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("[trunk_scan]\n"
                                                     "enabled = true\n",
                                                     cfg_path, sizeof cfg_path)
        != 0) {
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--validate-config";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected validate-config diagnostics exit, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_validate_config_rejects_invalid_included_versions(void) {
    struct persisted_config_case {
        const char* label;
        const char* contents;
    } cases[] = {
        {"unsupported included version", "version = 2\n"},
        {"non-integer included version", "version = old\n"},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char included_path[1024];
        if (test_create_temp_ini_in_tmpdir_with_contents(cases[i].contents, included_path, sizeof included_path) != 0) {
            return 1;
        }

        char root_ini[1152];
        DSD_SNPRINTF(root_ini, sizeof root_ini, "include = \"%s\"\n", included_path);
        char root_path[1024];
        if (test_create_temp_ini_in_tmpdir_with_contents(root_ini, root_path, sizeof root_path) != 0) {
            (void)remove(included_path);
            return 1;
        }

        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            (void)remove(root_path);
            (void)remove(included_path);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[] = "--validate-config";
        char arg2[1024];
        DSD_SNPRINTF(arg2, sizeof arg2, "%s", root_path);
        char* argv[] = {arg0, arg1, arg2, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 1) {
            DSD_FPRINTF(stderr, "%s should exit with validation failure, got rc=%d exit_rc=%d\n", cases[i].label, rc,
                        exit_rc);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
        (void)remove(root_path);
        (void)remove(included_path);
    }
    return test_rc;
}

static int
test_bootstrap_validate_config_strict_warning_exits_two(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("[input]\n"
                                                     "source = \"pulse\"\n"
                                                     "unknown_key = true\n",
                                                     cfg_path, sizeof cfg_path)
        != 0) {
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--validate-config";
    char arg2[1024];
    char arg3[] = "--strict-config";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 2) {
        DSD_FPRINTF(stderr, "expected strict warning validate exit 2, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Captured log text for the bootstrap warning checks (the tap is installed once, for the process). */
static char g_unreachable_log[4096];

static void
capture_unreachable_log(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    const size_t used = strlen(g_unreachable_log);
    DSD_SNPRINTF(g_unreachable_log + used, sizeof g_unreachable_log - used, "%s", text ? text : "");
}

/* Run the bootstrap on @p argv (@p argc entries); returns its rc with @p exit_rc, the log captured meanwhile. */
static int
bootstrap_capturing(int argc, char** argv, int* exit_rc) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    g_unreachable_log[0] = '\0';
    int argc_effective = 0;
    *exit_rc = -1;
    const int rc = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, exit_rc);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/*
 * Issue #637: a service name the filters in force reject never shows. It is kept; the session warns once at start,
 * and --validate-config warns too, which --strict-config turns into exit 2.
 */
static int
test_bootstrap_warns_unreachable_names(void) {
    static int tapped = 0;
    if (!tapped) {
        dsd_neo_log_set_tap(capture_unreachable_log, NULL);
        tapped = 1;
    }
    int test_rc = 0;
    int exit_rc = -1;
    char a0[] = "dsd-neo", a1[] = "-fr", a2[] = "--dcc-block", a3[] = "7", a4[] = "--dcc-name", a5[] = "7=Hospital";
    char* stranded[] = {a0, a1, a2, a3, a4, a5, NULL};
    if (bootstrap_capturing(6, stranded, &exit_rc) != DSD_BOOTSTRAP_CONTINUE
        || !strstr(g_unreachable_log, "Service names that never show") || !strstr(g_unreachable_log, "DCC 7")) {
        DSD_FPRINTF(stderr, "expected the unreachable-name warning at start, got:\n%s\n", g_unreachable_log);
        test_rc = 1;
    }
    char* reachable[] = {a0, a1, a4, a5, NULL};
    if (bootstrap_capturing(4, reachable, &exit_rc) != DSD_BOOTSTRAP_CONTINUE
        || strstr(g_unreachable_log, "never show")) {
        DSD_FPRINTF(stderr, "expected no unreachable-name warning, got:\n%s\n", g_unreachable_log);
        test_rc = 1;
    }

    /* A -C channel map is judged once the whole command line is in force: here the block comes after it. */
    char map_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("channel,frequency,name,mode,options\n"
                                                     "1,464125000,Own,dmr,--dcc-name 7=Hospital\n",
                                                     map_path, sizeof map_path)
        != 0) {
        return 1;
    }
    char c1[] = "-C", c2[1024];
    DSD_SNPRINTF(c2, sizeof c2, "%s", map_path);
    char* with_map[] = {a0, a1, c1, c2, a2, a3, NULL};
    if (bootstrap_capturing(6, with_map, &exit_rc) != DSD_BOOTSTRAP_CONTINUE
        || !strstr(g_unreachable_log, "Channel map entry 1 (Own): service names that never show")) {
        DSD_FPRINTF(stderr, "expected the -C map entry warning, got:\n%s\n", g_unreachable_log);
        test_rc = 1;
    }
    (void)remove(map_path);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("[receive]\n"
                                                     "dcc_enabled = true\n"
                                                     "dcc_block = 7\n"
                                                     "names = --dcc-name 7=Hospital\n",
                                                     cfg_path, sizeof cfg_path)
        != 0) {
        return 1;
    }
    char v1[] = "--validate-config", v2[1024], v3[] = "--strict-config";
    DSD_SNPRINTF(v2, sizeof v2, "%s", cfg_path);
    char* validate[] = {a0, v1, v2, NULL};
    if (bootstrap_capturing(3, validate, &exit_rc) != DSD_BOOTSTRAP_EXIT || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected the warning to validate (exit 0), got exit_rc=%d\n", exit_rc);
        test_rc = 1;
    }
    char* strict[] = {a0, v1, v2, v3, NULL};
    if (bootstrap_capturing(4, strict, &exit_rc) != DSD_BOOTSTRAP_EXIT || exit_rc != 2) {
        DSD_FPRINTF(stderr, "expected --strict-config to exit 2 on the warning, got exit_rc=%d\n", exit_rc);
        test_rc = 1;
    }
    (void)remove(cfg_path);
    return test_rc;
}

static int
test_bootstrap_list_profiles_accepts_external_config_path(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("[profile.demo]\n"
                                                     "mode.decode = \"dmr\"\n",
                                                     cfg_path, sizeof cfg_path)
        != 0) {
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--list-profiles";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected external list-profiles to exit 0, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_list_profiles_reports_empty_config(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char cfg_path[1024];
    if (test_create_temp_ini_in_tmpdir_with_contents("", cfg_path, sizeof cfg_path) != 0) {
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--list-profiles";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    test_redirect_stdout_to_null();
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected empty profile list to exit 0, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_print_config_normalizes_soapy_shorthand(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    // Keep bootstrap deterministic and isolate from host configuration.
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    char arg0[] = "dsd-neo";
    char arg1[] = "-i";
    char arg2[] = "soapy:driver=airspy,serial=ABC123:851.375M:22:-2:24:0:2";
    char arg3[] = "--print-config";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    test_redirect_stdout_to_null();
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected rc=%d and exit_rc=0, got rc=%d exit_rc=%d\n", DSD_BOOTSTRAP_EXIT, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->audio_in_dev, "soapy:driver=airspy,serial=ABC123") != 0) {
        DSD_FPRINTF(stderr, "expected normalized soapy args, got audio_in_dev=%s\n", opts->audio_in_dev);
        test_rc = 1;
    }
    if (opts->rtlsdr_center_freq != 851375000U || opts->rtl_gain_value != 22 || opts->rtlsdr_ppm_error != -2
        || opts->rtl_dsp_bw_khz != 24 || opts->rtl_squelch_level != 0.0 || opts->rtl_volume_multiplier != 2) {
        DSD_FPRINTF(stderr, "unexpected normalized tuning values freq=%u gain=%d ppm=%d bw=%d sql=%.6f vol=%d\n",
                    opts->rtlsdr_center_freq, opts->rtl_gain_value, opts->rtlsdr_ppm_error, opts->rtl_dsp_bw_khz,
                    opts->rtl_squelch_level, opts->rtl_volume_multiplier);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_profile_preserves_trunking_with_ncurses_cli(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"pulse\"\n"
                             "\n"
                             "[profile.p25_trunk]\n"
                             "input.source = \"rtl\"\n"
                             "input.rtl_device = 0\n"
                             "input.rtl_freq = \"100000000\"\n"
                             "trunking.enabled = true\n"
                             "trunk_scan.enabled = true\n"
                             "trunk_scan.targets_csv = \"targets.csv\"\n"
                             "trunk_scan.idle_dwell_ms = 500\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp profile ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--profile";
    char arg4[] = "p25_trunk";
    char arg5[] = "--frontend";
    char arg6[] = "terminal";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, arg6, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(7, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (opts->trunk_enable != 1) {
        DSD_FPRINTF(stderr, "expected profiled trunking to stay enabled, got trunk_enable=%d\n", opts->trunk_enable);
        test_rc = 1;
    }
    if (opts->trunk_scan_enabled != 1 || strcmp(opts->trunk_scan_lists[0].path, "targets.csv") != 0) {
        DSD_FPRINTF(stderr, "expected profiled trunk scan to stay enabled, got enabled=%d targets=%s\n",
                    opts->trunk_scan_enabled, opts->trunk_scan_lists[0].path);
        test_rc = 1;
    }
    if (opts->frontend_kind != DSD_FRONTEND_TERMINAL) {
        DSD_FPRINTF(stderr, "expected --frontend terminal to remain applied, got frontend_kind=%d\n",
                    opts->frontend_kind);
        test_rc = 1;
    }
    if (strncmp(opts->audio_in_dev, "rtl:", 4) != 0) {
        DSD_FPRINTF(stderr, "expected profile RTL input, got audio_in_dev=%s\n", opts->audio_in_dev);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_inherited_trunk_scan_preserves_ui_only_short_options(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"targets.csv\"\n"
                             "idle_dwell_ms = 500\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp trunk scan ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--frontend";
    char arg4[] = "terminal";
    char arg5[] = "-v";
    char arg6[] = "3";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, arg6, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(7, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected UI-only CLI options to continue, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (opts->trunk_scan_enabled != 1 || strcmp(opts->trunk_scan_lists[0].path, "targets.csv") != 0) {
        DSD_FPRINTF(stderr, "expected inherited trunk scan to stay enabled, got enabled=%d targets=%s\n",
                    opts->trunk_scan_enabled, opts->trunk_scan_lists[0].path);
        test_rc = 1;
    }
    if (opts->frontend_kind != DSD_FRONTEND_TERMINAL) {
        DSD_FPRINTF(stderr, "expected --frontend terminal to remain applied, got frontend_kind=%d\n",
                    opts->frontend_kind);
        test_rc = 1;
    }
    if (opts->use_pbf != 1 || opts->use_lpf != 1 || opts->use_hpf != 0 || opts->use_hpf_d != 0) {
        DSD_FPRINTF(stderr, "expected -v 3 to apply PBF/LPF only, got pbf=%d lpf=%d hpf=%d hpfd=%d\n", opts->use_pbf,
                    opts->use_lpf, opts->use_hpf, opts->use_hpf_d);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* An API token is any text: one that reads "--iq-replay" is not an input override, so the trunk scan the INI enables
   stays on. */
static int
test_bootstrap_inherited_trunk_scan_ignores_api_token_text(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"targets.csv\"\n"
                             "idle_dwell_ms = 500\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp trunk scan ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--api-token";
    char arg4[] = "--iq-replay";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected a token option to continue, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (opts->trunk_scan_enabled != 1) {
        DSD_FPRINTF(stderr, "expected inherited trunk scan to stay enabled past a token, got %d\n",
                    opts->trunk_scan_enabled);
        test_rc = 1;
    }
    if (strcmp(opts->api_token, "--iq-replay") != 0) {
        DSD_FPRINTF(stderr, "expected the token text to be kept\n");
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Issue #697: a second -C is refused. The maps would merge, the second one's channel numbers and EDACS LCN slots
   shadowing the first's, while only the last path is saved; a session reads one map. */
static int
test_repeated_channel_map_is_refused(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char first[1024];
    char second[1024];
    if (test_create_temp_csv_with_contents("ChannelNumber(dec),frequency(Hz)\n1,851012500\n", first, sizeof first) != 0
        || test_create_temp_csv_with_contents("ChannelNumber(dec),frequency(Hz)\n3,852012500\n", second, sizeof second)
               != 0) {
        DSD_FPRINTF(stderr, "failed to create temp channel CSVs\n");
        (void)remove(first);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    char arg0[] = "dsd-neo";
    char arg1[] = "-C";
    char arg3[] = "-C";
    char* argv[] = {arg0, arg1, first, arg3, second, NULL};
    int argc_effective = 0;
    int exit_rc = 0;
    char err[1024];
    const int parsed = parse_args_capture_stderr(5, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
    int rc = 0;
    if (parsed != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, "-C can be given only once") == NULL) {
        DSD_FPRINTF(stderr, "two -C maps: rc=%d exit=%d\n%s\n", parsed, exit_rc, err);
        rc = 1;
    }
    if (strcmp(opts->chan_in_file, first) != 0 || state->trunk_chan_map[3] != 0) {
        DSD_FPRINTF(stderr, "the second -C was taken: file=%s channel 3=%ld\n", opts->chan_in_file,
                    state->trunk_chan_map[3]);
        rc = 1;
    }
    (void)remove(first);
    (void)remove(second);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* Issue #697: only a second -C on the command line is refused. A config that names a channel map ([trunking] chan_csv)
   and one CLI -C is one map: the CLI's, as before. */
static int
test_config_channel_map_and_one_cli_channel_map_are_accepted(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    char config_map[1024];
    char cli_map[1024];
    char ini[1200];
    char cfg_path[1024];
    int made = test_create_temp_csv_with_contents("ChannelNumber(dec),frequency(Hz)\n1,851012500\n", config_map,
                                                  sizeof config_map)
               == 0;
    made = made
           && test_create_temp_csv_with_contents("ChannelNumber(dec),frequency(Hz)\n3,852012500\n", cli_map,
                                                 sizeof cli_map)
                  == 0;
    DSD_SNPRINTF(ini, sizeof ini, "[trunking]\nchan_csv = \"%s\"\n", config_map);
    made = made && test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) == 0;
    int rc = 0;
    if (!made) {
        DSD_FPRINTF(stderr, "failed to create the config and channel CSVs\n");
        rc = 1;
    } else {
        char arg0[] = "dsd-neo";
        char arg1[] = "--config";
        char arg3[] = "-C";
        char* argv[] = {arg0, arg1, cfg_path, arg3, cli_map, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        const int boot = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);
        if (boot != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0 || strcmp(opts->chan_in_file, cli_map) != 0
            || state->trunk_chan_map[3] != 852012500) {
            DSD_FPRINTF(stderr, "config chan_csv + one -C: rc=%d exit=%d file=%s channel 3=%ld\n", boot, exit_rc,
                        opts->chan_in_file, state->trunk_chan_map[3]);
            rc = 1;
        }
    }
    (void)remove(config_map);
    (void)remove(cli_map);
    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

static int
test_bootstrap_inherited_trunk_scan_allows_cli_channel_map(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"targets.csv\"\n"
                             "idle_dwell_ms = 500\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp trunk scan ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    static const char* chan_csv = "ChannelNumber(dec),frequency(Hz),note\n"
                                  "99,851012500,test\n";
    char chan_path[1024];
    if (test_create_temp_csv_with_contents(chan_csv, chan_path, sizeof chan_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp channel CSV\n");
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-C";
    char arg4[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    DSD_SNPRINTF(arg4, sizeof arg4, "%s", chan_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected inherited trunk scan to allow CLI -C, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (opts->trunk_scan_enabled != 0) {
        DSD_FPRINTF(stderr, "expected inherited trunk scan to be disabled for CLI run, got %d\n",
                    opts->trunk_scan_enabled);
        test_rc = 1;
    }
    if (strcmp(opts->chan_in_file, chan_path) != 0 || state->trunk_chan_map[99] != 851012500) {
        DSD_FPRINTF(stderr, "expected CLI channel map import, got file=%s freq=%ld\n", opts->chan_in_file,
                    state->trunk_chan_map[99]);
        test_rc = 1;
    }

    (void)remove(chan_path);
    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_inherited_trunk_scan_allows_cli_p25_bandplan(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"targets.csv\"\n"
                             "idle_dwell_ms = 500\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp trunk scan ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char plan_path[1024];
    if (test_create_temp_csv_with_contents(k_p25_bandplan_csv_contents, plan_path, sizeof plan_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp band plan CSV\n");
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--p25-bandplan";
    char arg4[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    DSD_SNPRINTF(arg4, sizeof arg4, "%s", plan_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected inherited trunk scan to allow CLI --p25-bandplan, got rc=%d exit_rc=%d\n", rc,
                    exit_rc);
        test_rc = 1;
    }
    if (opts->trunk_scan_enabled != 0) {
        DSD_FPRINTF(stderr, "expected inherited trunk scan to be disabled for CLI run, got %d\n",
                    opts->trunk_scan_enabled);
        test_rc = 1;
    }
    if (strcmp(opts->p25_bandplan_in_file, plan_path) != 0 || state->p25_bandplan_row_count != 1) {
        DSD_FPRINTF(stderr, "expected CLI band plan import, got file=%s rows=%d\n", opts->p25_bandplan_in_file,
                    state->p25_bandplan_row_count);
        test_rc = 1;
    }

    (void)remove(plan_path);
    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_inherited_trunk_scan_disables_for_positional_input(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"targets.csv\"\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp trunk scan ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-r";
    char arg4[] = "input.amb";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected positional input bootstrap continue, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (opts->trunk_scan_enabled != 0) {
        DSD_FPRINTF(stderr, "expected positional input to disable inherited trunk scan, got %d\n",
                    opts->trunk_scan_enabled);
        test_rc = 1;
    }
    if (argc_effective != 3 || strcmp(argv[1], "-r") != 0 || strcmp(argv[2], "input.amb") != 0) {
        DSD_FPRINTF(stderr, "expected the playback file to survive compaction, argc=%d arg2=%s\n", argc_effective,
                    argc_effective > 2 ? argv[2] : "(missing)");
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int print_config_with_ini(const char* ini, const char* const* args, int nargs, char* out, size_t out_size);
static int print_config_with_ini_err(const char* ini, const char* const* args, int nargs, char* out, size_t out_size,
                                     char* err, size_t err_size);
static int bootstrap_with_ini(const char* ini, const char* const* args, int nargs, int* exit_rc, char* err,
                              size_t err_size, dsd_opts* opts, dsd_state* state);

/* Issue #931 (gate r2): what follows an unconsumed "--" is an operand, a positional input, whatever it reads like: it
   turns the config's [trunk_scan] off ("-- --iq-replay" as "-- input.amb"). Without one the scan stays on. Operands
   are -r's files (issue #1037); a "-r" that is only a free option's value plays nothing and keeps the scan. */
static int
test_bootstrap_inherited_trunk_scan_disables_after_terminator(void) {
    static const char ini[] = "[trunk_scan]\nenabled = true\ntargets_csv = \"targets.csv\"\n";

    static const struct {
        const char* args[6];
        int nargs;
        const char* want;
    } cases[] = {
        {{"--config", "{ini}", "--print-config"}, 3, "[trunk_scan]\nenabled = true\n"},
        {{"--config", "{ini}", "-r", "--print-config", "--", "./--iq-replay"}, 6, "[trunk_scan]\nenabled = false\n"},
        {{"--config", "{ini}", "-r", "--print-config", "--", "input.amb"}, 6, "[trunk_scan]\nenabled = false\n"},
        {{"--config", "{ini}", "--api-token", "-r", "--print-config"}, 5, "[trunk_scan]\nenabled = true\n"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static char printed[65536];
        if (print_config_with_ini(ini, cases[i].args, cases[i].nargs, printed, sizeof printed) != 0
            || strstr(printed, cases[i].want) == NULL) {
            const char* at = strstr(printed, "[trunk_scan]");
            DSD_FPRINTF(stderr, "case %zu: want %s, got %.60s\n", i, cases[i].want, at ? at : "(no [trunk_scan])");
            rc = 1;
        }
    }
    return rc;
}

static int
test_bootstrap_inherited_trunk_scan_disables_for_long_only_runtime_mode(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"targets.csv\"\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp trunk scan ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char metadata_path[1024];
    char data_path[1024];
    if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temporary IQ fixture\n");
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--iq-replay";
    char arg4[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    DSD_SNPRINTF(arg4, sizeof arg4, "%s", metadata_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (opts->trunk_scan_enabled != 0) {
        DSD_FPRINTF(stderr, "expected inherited trunk scan disabled for long-only runtime args, got %d\n",
                    opts->trunk_scan_enabled);
        test_rc = 1;
    }
#ifdef USE_RADIO
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0 || !opts->iq_replay_requested) {
        DSD_FPRINTF(stderr, "expected IQ replay bootstrap continue, got rc=%d exit_rc=%d requested=%d\n", rc, exit_rc,
                    opts->iq_replay_requested);
        test_rc = 1;
    }
#else
    if (rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected no-radio IQ replay bootstrap error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
#endif

    (void)remove(metadata_path);
    (void)remove(data_path);
    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_inherited_trunk_scan_preserves_timing_overrides(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"targets.csv\"\n"
                             "idle_dwell_ms = 3000\n"
                             "activity_hold_ms = 1200\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp trunk scan ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--trunk-scan-dwell-ms";
    char arg4[] = "500";
    char arg5[] = "--trunk-scan-activity-hold-ms=800";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(6, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected timing-only trunk scan override to continue, got rc=%d exit_rc=%d\n", rc,
                    exit_rc);
        test_rc = 1;
    }
    if (opts->trunk_scan_enabled != 1 || strcmp(opts->trunk_scan_lists[0].path, "targets.csv") != 0
        || opts->trunk_scan_idle_dwell_ms != 500 || opts->trunk_scan_activity_hold_ms != 800) {
        DSD_FPRINTF(stderr, "expected trunk scan timing override, got enabled=%d targets=%s dwell=%d hold=%d\n",
                    opts->trunk_scan_enabled, opts->trunk_scan_lists[0].path, opts->trunk_scan_idle_dwell_ms,
                    opts->trunk_scan_activity_hold_ms);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_config_one_shots_skip_trunk_scan_runtime_validation(void) {
    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "\n"
                             "[profile.demo]\n"
                             "mode.decode = \"dmr\"\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp trunk scan ini\n");
        return 1;
    }

    const char* one_shots[] = {"--print-config", "--list-profiles", "--dump-config-template"};
    int test_rc = 0;
    test_redirect_stdout_to_null();
    for (size_t i = 0; i < sizeof(one_shots) / sizeof(one_shots[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            test_rc = 1;
            break;
        }

        initOpts(opts);
        initState(state);

        (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
        (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

        char arg0[] = "dsd-neo";
        char arg1[] = "--config";
        char arg2[1024];
        char arg3[64];
        DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
        DSD_SNPRINTF(arg3, sizeof arg3, "%s", one_shots[i]);
        char* argv[] = {arg0, arg1, arg2, arg3, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_BOOTSTRAP_EXIT || exit_rc != 0) {
            DSD_FPRINTF(stderr, "expected %s to bypass trunk-scan runtime validation, got rc=%d exit_rc=%d\n",
                        one_shots[i], rc, exit_rc);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    (void)remove(cfg_path);
    return test_rc;
}

static int
test_bootstrap_profile_disables_autosave(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[profile.p25_trunk]\n"
                             "input.source = \"rtl\"\n"
                             "input.rtl_device = 0\n"
                             "input.rtl_freq = \"100000000\"\n"
                             "trunking.enabled = true\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp profile ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--profile";
    char arg4[] = "p25_trunk";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (state->config_autosave_enabled != 0) {
        DSD_FPRINTF(stderr, "expected autosave disabled for profiled config, got enabled=%d\n",
                    state->config_autosave_enabled);
        test_rc = 1;
    }
    if (strcmp(state->config_autosave_path, cfg_path) != 0) {
        DSD_FPRINTF(stderr, "expected profiled config path retained as %s, got %s\n", cfg_path,
                    state->config_autosave_path);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_missing_profile_errors_without_applying_config_or_cli(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"rtl\"\n"
                             "rtl_device = 7\n"
                             "rtl_freq = \"851.0125M\"\n"
                             "\n"
                             "[trunking]\n"
                             "enabled = true\n"
                             "\n"
                             "[profile.valid]\n"
                             "output.frontend = terminal\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp profile ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--profile";
    char arg4[] = "missing";
    char arg5[] = "--frontend";
    char arg6[] = "terminal";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, arg6, NULL};

    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_missing_profile") != 0) {
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(7, argv, opts, state, &argc_effective, &exit_rc);

    int capture_failed = dsd_test_capture_stderr_end(&cap);
    char stderr_buf[2048];
    stderr_buf[0] = '\0';
    if (!capture_failed) {
        capture_failed = read_file_to_buffer(cap.path, stderr_buf, sizeof stderr_buf);
    }
    (void)remove(cap.path);

    int test_rc = 0;
    if (capture_failed) {
        DSD_FPRINTF(stderr, "failed to capture missing-profile diagnostics\n");
        test_rc = 1;
    }
    if (rc != DSD_BOOTSTRAP_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected missing profile bootstrap error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (!strstr(stderr_buf, "Profile 'missing' not found")) {
        DSD_FPRINTF(stderr, "expected missing profile diagnostic, got:\n%s\n", stderr_buf);
        test_rc = 1;
    }
    if (opts->frontend_kind != DSD_FRONTEND_NONE) {
        DSD_FPRINTF(stderr, "missing profile should stop before CLI frontend applies, got frontend_kind=%d\n",
                    opts->frontend_kind);
        test_rc = 1;
    }
    if (strncmp(opts->audio_in_dev, "rtl:", 4) == 0 || opts->trunk_enable != 0) {
        DSD_FPRINTF(stderr, "missing profile should not apply config: input=%s trunk=%d\n", opts->audio_in_dev,
                    opts->trunk_enable);
        test_rc = 1;
    }
    if (state->cli_argc_effective != 0) {
        DSD_FPRINTF(stderr, "missing profile should stop before recording effective CLI args, got %d\n",
                    state->cli_argc_effective);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_cli_call_alert_restores_all_config_filtered_events(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[alerts]\n"
                             "enabled = false\n"
                             "voice_end = false\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp alerts ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-a";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (opts->call_alert != 1) {
        DSD_FPRINTF(stderr, "expected -a to enable call alerts, got %d\n", opts->call_alert);
        test_rc = 1;
    }
    if (opts->call_alert_events != DSD_CALL_ALERT_EVENT_ALL) {
        DSD_FPRINTF(stderr, "expected -a to restore all alert events, got %u\n", (unsigned)opts->call_alert_events);
        test_rc = 1;
    }
    if (!dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_VOICE_START)
        || !dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_VOICE_END)
        || !dsd_call_alert_event_enabled(opts->call_alert, opts->call_alert_events, DSD_CALL_ALERT_EVENT_DATA)) {
        DSD_FPRINTF(stderr, "expected -a to enable start, end, and data alert events\n");
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_r_playback_optind_is_first_file_regardless_of_option_order(void) {
    int test_rc = 0;
    char wav_path_a[1024];
    char wav_path_b[1024];
    const char* tdir = test_tmp_dir();
    const char sep = test_path_sep();
    if (DSD_SNPRINTF(wav_path_a, sizeof wav_path_a, "%s%c%s", tdir, sep, "dsdneo_cli_parse_a.wav")
            >= (int)sizeof(wav_path_a)
        || DSD_SNPRINTF(wav_path_b, sizeof wav_path_b, "%s%c%s", tdir, sep, "dsdneo_cli_parse_b.wav")
               >= (int)sizeof(wav_path_b)) {
        DSD_FPRINTF(stderr, "temp path too long\n");
        return 1;
    }
    (void)remove(wav_path_a);
    (void)remove(wav_path_b);

    /*
     * Exercise both orderings around -w because the compacted argv seen by
     * short-option parsing must leave optind on the playback filename. Each
     * block owns a fresh opts/state pair so parser side effects cannot leak.
     */
    {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[] = "-r";
        char arg2[] = "play_first.amb";
        char arg3[] = "-w";
        char* argv[] = {arg0, arg1, arg2, arg3, wav_path_a, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(5, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || opts->playfiles != 1) {
            DSD_FPRINTF(stderr, "expected parse continue with playfiles=1, got rc=%d playfiles=%d exit_rc=%d\n", rc,
                        opts->playfiles, exit_rc);
            test_rc = 1;
        } else if (state->optind < 1 || state->optind >= argc_effective) {
            DSD_FPRINTF(stderr, "invalid optind for playback: optind=%d argc_effective=%d\n", state->optind,
                        argc_effective);
            test_rc = 1;
        } else if (strcmp(argv[state->optind], "play_first.amb") != 0) {
            DSD_FPRINTF(stderr, "expected first playback arg to be play_first.amb, got %s\n", argv[state->optind]);
            test_rc = 1;
        }

        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }

    {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[] = "-w";
        char* arg2 = wav_path_b;
        char arg3[] = "-r";
        char arg4[] = "play_last.amb";
        char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(5, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || opts->playfiles != 1) {
            DSD_FPRINTF(stderr, "expected parse continue with playfiles=1, got rc=%d playfiles=%d exit_rc=%d\n", rc,
                        opts->playfiles, exit_rc);
            test_rc = 1;
        } else if (state->optind < 1 || state->optind >= argc_effective) {
            DSD_FPRINTF(stderr, "invalid optind for playback: optind=%d argc_effective=%d\n", state->optind,
                        argc_effective);
            test_rc = 1;
        } else if (strcmp(argv[state->optind], "play_last.amb") != 0) {
            DSD_FPRINTF(stderr, "expected first playback arg to be play_last.amb, got %s\n", argv[state->optind]);
            test_rc = 1;
        }

        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }

    (void)remove(wav_path_a);
    (void)remove(wav_path_b);

    return test_rc;
}

static int
test_path_exists(const char* path) {
    dsd_stat_t st;
    return dsd_stat_path(path, &st) == 0;
}

/* Checks the parse opened no output, and removes any WAV a parse created, so a temp working directory empties even
   where one did (it should not). */
static void
discard_parse_wav_outputs(dsd_opts* opts) {
    expect_parse_opened_no_output(opts);
    if (opts->wav_out_file[0] != '\0') {
        (void)remove(opts->wav_out_file);
    }
    if (opts->wav_out_fileR[0] != '\0') {
        (void)remove(opts->wav_out_fileR);
    }
}

/*
 * Issue #708: -P selects per-call WAV and nothing more; the engine opens the slot files when it starts, in the folder
 * the whole command line names. Opened while the arguments were parsed, they went into whatever folder was set when
 * -P was read, so `-P -7 calls` created ./WAV in the working directory and recorded the first calls there.
 */
static int
test_per_call_wav_flag_opens_nothing_while_parsing(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_cli_per_call") != 0) {
        DSD_FPRINTF(stderr, "per-call parse: temp working directory failed\n");
        return 1;
    }
    int rc = 0;
    for (int order = 0; order < 2; order++) {
        const char* tag = order == 0 ? "-P -7 calls" : "-7 calls -P";
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            rc = 1;
            break;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char opt_p[] = "-P";
        char opt_7[] = "-7";
        char dir[] = "calls";
        char* argv_p_first[] = {arg0, opt_p, opt_7, dir, NULL};
        char* argv_dir_first[] = {arg0, opt_7, dir, opt_p, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        const int parsed =
            dsd_parse_args(4, order == 0 ? argv_p_first : argv_dir_first, opts, state, &argc_effective, &exit_rc);
        if (parsed != DSD_PARSE_CONTINUE || opts->dmr_stereo_wav != 1 || opts->static_wav_file != 0
            || strcmp(opts->wav_out_dir, "calls") != 0) {
            DSD_FPRINTF(stderr, "%s: rc=%d per_call=%d static=%d dir=%s\n", tag, parsed, opts->dmr_stereo_wav,
                        opts->static_wav_file, opts->wav_out_dir);
            rc = 1;
        }
        if (opts->wav_out_f != NULL || opts->wav_out_fR != NULL || opts->wav_out_file[0] != '\0'
            || opts->wav_out_fileR[0] != '\0') {
            DSD_FPRINTF(stderr, "%s: the parse opened slot files (%s, %s)\n", tag, opts->wav_out_file,
                        opts->wav_out_fileR);
            rc = 1;
        }
        if (test_path_exists("WAV") || test_path_exists("calls")) {
            DSD_FPRINTF(stderr, "%s: the parse created a folder (WAV %d, calls %d)\n", tag, test_path_exists("WAV"),
                        test_path_exists("calls"));
            rc = 1;
        }

        discard_parse_wav_outputs(opts);
        (void)dsd_test_rmdir("WAV");
        (void)dsd_test_rmdir("calls");
        freeState(state);
        free(opts);
        free(state);
    }
    if (dsd_test_temp_cwd_leave(&cwd) != 0) {
        DSD_FPRINTF(stderr, "per-call parse: the temp working directory was left non-empty\n");
        rc = 1;
    }
    return rc;
}

/* -P and -w on one command line are refused in either order, as before issue #708 took the open files out of -P. */
static int
test_per_call_and_static_wav_flags_refuse_each_other(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_cli_wav_modes") != 0) {
        DSD_FPRINTF(stderr, "WAV mode conflict: temp working directory failed\n");
        return 1;
    }
    int rc = 0;
    for (int order = 0; order < 2; order++) {
        const char* tag = order == 0 ? "-P -w static.wav" : "-w static.wav -P";
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            rc = 1;
            break;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char opt_p[] = "-P";
        char opt_w[] = "-w";
        char file[] = "static.wav";
        char* argv_p_first[] = {arg0, opt_p, opt_w, file, NULL};
        char* argv_w_first[] = {arg0, opt_w, file, opt_p, NULL};
        int argc_effective = 0;
        int exit_rc = 0;
        char err[1024];
        const int parsed = parse_args_capture_stderr(4, order == 0 ? argv_p_first : argv_w_first, opts, state,
                                                     &argc_effective, &exit_rc, err, sizeof err);
        const char* want = order == 0 ? "-w cannot be used with -P" : "-P cannot be used with -w";
        if (parsed != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, want) == NULL) {
            DSD_FPRINTF(stderr, "%s: rc=%d exit=%d\n%s\n", tag, parsed, exit_rc, err);
            rc = 1;
        }

        discard_parse_wav_outputs(opts);
        (void)remove("static.wav");
        (void)dsd_test_rmdir("WAV");
        freeState(state);
        free(opts);
        free(state);
    }
    if (dsd_test_temp_cwd_leave(&cwd) != 0) {
        DSD_FPRINTF(stderr, "WAV mode conflict: the temp working directory was left non-empty\n");
        rc = 1;
    }
    return rc;
}

/* One INI recording mode under one command line, through the bootstrap that applies the INI first. */
typedef struct {
    const char* tag;
    const char* ini;
    const char* cli[3]; /* up to three arguments after the config, NULL-terminated when fewer */
    int want_per_call;
    const char* want_dir;
} wav_mode_precedence_case;

static int
run_wav_mode_precedence_case(const wav_mode_precedence_case* tc) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(tc->ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "%s: temp ini failed\n", tc->tag);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    char args[6][1024];
    char* argv[7] = {NULL};
    int argc = 0;
    DSD_SNPRINTF(args[argc], sizeof args[argc], "%s", "dsd-neo");
    argc++;
    DSD_SNPRINTF(args[argc], sizeof args[argc], "%s", "--config");
    argc++;
    DSD_SNPRINTF(args[argc], sizeof args[argc], "%s", cfg_path);
    argc++;
    for (int i = 0; i < 3 && tc->cli[i] != NULL; i++) {
        DSD_SNPRINTF(args[argc], sizeof args[argc], "%s", tc->cli[i]);
        argc++;
    }
    for (int i = 0; i < argc; i++) {
        argv[i] = args[i];
    }

    int argc_effective = 0;
    int exit_rc = -1;
    const int rc_boot = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &exit_rc);
    int rc = 0;
    if (rc_boot != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "%s: bootstrap rc=%d exit=%d\n", tc->tag, rc_boot, exit_rc);
        rc = 1;
    } else {
        const int want_static = tc->want_per_call ? 0 : 1;
        if (opts->dmr_stereo_wav != tc->want_per_call || opts->static_wav_file != want_static) {
            DSD_FPRINTF(stderr, "%s: per_call=%d static=%d\n", tc->tag, opts->dmr_stereo_wav, opts->static_wav_file);
            rc = 1;
        }
        /* The parse opens neither mode's file: a static WAV, like the per-call ones, opens when the run starts
           (issue #1023). */
        if (opts->wav_out_f != NULL || opts->wav_out_fR != NULL || test_path_exists("cli.wav")) {
            DSD_FPRINTF(stderr, "%s: open after the parse: left %d right %d\n", tc->tag, opts->wav_out_f != NULL,
                        opts->wav_out_fR != NULL);
            rc = 1;
        }
        if (!tc->want_per_call && strcmp(opts->wav_out_file, "cli.wav") != 0) {
            DSD_FPRINTF(stderr, "%s: static file=%s\n", tc->tag, opts->wav_out_file);
            rc = 1;
        }
        if (tc->want_per_call && (opts->wav_out_file[0] != '\0' || strcmp(opts->wav_out_dir, tc->want_dir) != 0)) {
            DSD_FPRINTF(stderr, "%s: file=%s dir=%s\n", tc->tag, opts->wav_out_file, opts->wav_out_dir);
            rc = 1;
        }
        if (test_path_exists("ini_calls") || test_path_exists("cli_calls") || test_path_exists("ini.wav")) {
            DSD_FPRINTF(stderr, "%s: the parse created a configured output\n", tc->tag);
            rc = 1;
        }
    }

    discard_parse_wav_outputs(opts);
    (void)remove("cli.wav");
    (void)remove("ini.wav");
    (void)dsd_test_rmdir("ini_calls");
    (void)dsd_test_rmdir("cli_calls");
    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* The command line's WAV mode replaces the INI's, either way round, and opens nothing while it is parsed. */
static int
test_cli_wav_mode_overrides_the_ini_recording_mode(void) {
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_cli_wav_ini") != 0) {
        DSD_FPRINTF(stderr, "WAV mode precedence: temp working directory failed\n");
        return 1;
    }
    static const char ini_per_call[] = "[recording]\n"
                                       "per_call_wav = true\n"
                                       "per_call_wav_dir = \"ini_calls\"\n";
    static const char ini_static[] = "[recording]\n"
                                     "static_wav = \"ini.wav\"\n";
    const wav_mode_precedence_case cases[] = {
        {"INI per-call, CLI -w", ini_per_call, {"-w", "cli.wav", NULL}, 0, NULL},
        {"INI static, CLI -P", ini_static, {"-P", NULL, NULL}, 1, "./WAV"},
        {"INI per-call, CLI -P -7", ini_per_call, {"-P", "-7", "cli_calls"}, 1, "cli_calls"},
        {"INI per-call alone", ini_per_call, {NULL, NULL, NULL}, 1, "ini_calls"},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= run_wav_mode_precedence_case(&cases[i]);
        (void)dsd_test_rmdir("WAV");
    }
    if (dsd_test_temp_cwd_leave(&cwd) != 0) {
        DSD_FPRINTF(stderr, "WAV mode precedence: the temp working directory was left non-empty\n");
        rc = 1;
    }
    return rc;
}

/* One bootstrap of @p ini plus @p cli (NULL-terminated, up to four): the resulting delete-after-upload, or -1. @p saved
   gets the option as a config saved from the run has it (the exit's autosave snapshot), @p kept whether the run's
   journal keeps its uploads. */
static int
journal_rdio_delete_after_bootstrap(const char* tag, const char* ini, const char* const* cli, int* saved, int* kept) {
    *saved = -1;
    *kept = -1;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "%s: temp ini failed\n", tag);
        freeState(state);
        free(opts);
        free(state);
        return -1;
    }
    char args[7][1024];
    char* argv[8] = {NULL};
    int argc = 0;
    DSD_SNPRINTF(args[argc++], sizeof args[0], "%s", "dsd-neo");
    DSD_SNPRINTF(args[argc++], sizeof args[0], "%s", "--config");
    DSD_SNPRINTF(args[argc++], sizeof args[0], "%s", cfg_path);
    for (int i = 0; i < 4 && cli[i] != NULL; i++) {
        DSD_SNPRINTF(args[argc++], sizeof args[0], "%s", cli[i]);
    }
    for (int i = 0; i < argc; i++) {
        argv[i] = args[i];
    }
    int argc_effective = 0;
    int exit_rc = -1;
    const int rc_boot = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &exit_rc);
    int result = -1;
    if (rc_boot != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "%s: bootstrap rc=%d exit=%d\n", tag, rc_boot, exit_rc);
    } else {
        result = opts->rdio_api_delete_after_upload;
        *kept = dsd_rdio_journal_keeps_uploads(opts);
        dsdneoUserConfig* cfg = (dsdneoUserConfig*)calloc(1, sizeof(*cfg));
        if (cfg) {
            dsd_snapshot_opts_to_user_config(opts, state, cfg);
            *saved = cfg->rdio_api_delete_after_upload;
            free(cfg);
        }
    }
    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return result;
}

/* Issue #708: a run that names a recording journal keeps the files it uploads, however delete-after-upload was turned
   on (the INI the app's extra options can name with --config, or the command line), and the option keeps its value,
   so the config the run saves on exit still has it on; without a journal the uploads are deleted. */
static int
test_wav_journal_keeps_uploads_and_the_delete_option(void) {
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    static const char ini_delete[] = "[recording]\n"
                                     "rdio_mode = \"api\"\n"
                                     "rdio_api_delete_after_upload = true\n";
    static const char ini_plain[] = "[recording]\n"
                                    "rdio_mode = \"api\"\n";
    const char* const journal_only[] = {"--wav-journal", "calls.jsonl", NULL};
    const char* const nothing[] = {NULL};
    const char* const cli_delete_and_journal[] = {
        "--rdio-api-delete-after-upload",
        "--wav-journal",
        "calls.jsonl",
        NULL,
    };
    const char* const cli_delete[] = {"--rdio-api-delete-after-upload", NULL};

    const struct {
        const char* tag;
        const char* ini;
        const char* const* cli;
        int kept;
    } cases[] = {
        {"INI delete-after-upload with a journal", ini_delete, journal_only, 1},
        {"INI delete-after-upload without a journal", ini_delete, nothing, 0},
        {"CLI delete-after-upload with a journal", ini_plain, cli_delete_and_journal, 1},
        {"CLI delete-after-upload without a journal", ini_plain, cli_delete, 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int saved = -1;
        int kept = -1;
        const int got = journal_rdio_delete_after_bootstrap(cases[i].tag, cases[i].ini, cases[i].cli, &saved, &kept);
        if (got != 1 || saved != 1 || kept != cases[i].kept) {
            DSD_FPRINTF(stderr, "%s: delete-after-upload %d saved %d kept %d, want 1 1 %d\n", cases[i].tag, got, saved,
                        kept, cases[i].kept);
            rc = 1;
        }
    }
    return rc;
}

static int
test_open_mbe_missing_file_leaves_stream_null(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char missing_path[1024];
    const char* tdir = test_tmp_dir();
    const char sep = test_path_sep();
    if (DSD_SNPRINTF(missing_path, sizeof missing_path, "%s%c%s", tdir, sep, "dsdneo_missing_playback_input.amb")
        >= (int)sizeof(missing_path)) {
        DSD_FPRINTF(stderr, "temp path too long\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    (void)remove(missing_path);

    DSD_SNPRINTF(opts->mbe_in_file, sizeof opts->mbe_in_file, "%s", missing_path);
    state->mbe_file_type = 7;
    openMbeInFile(opts, state);
    if (opts->mbe_in_f != NULL) {
        DSD_FPRINTF(stderr, "expected missing input open to leave mbe_in_f NULL\n");
        fclose(opts->mbe_in_f);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->mbe_file_type != -1) {
        DSD_FPRINTF(stderr, "expected mbe_file_type=-1 on missing input, got %d\n", state->mbe_file_type);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_sdrtrunk_json_forced_dmr_algid_uses_talkgroup_key(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    FILE* fp = tmpfile();
    if (!fp) {
        DSD_FPRINTF(stderr, "failed to create temporary SDRTrunk JSON input\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    static const char json[] =
        "{\"protocol\":\"DMR\",\"call_type\":\"INDIVIDUAL\",\"encrypted\":\"false\",\"to\":\"1234\",\"from\":\"5678\","
        "\"time\":\"1700000000000\",\"hex\":\"3ABF032D9ADEE4CB50\"}";
    if (fwrite(json, 1, sizeof(json) - 1U, fp) != sizeof(json) - 1U) {
        DSD_FPRINTF(stderr, "failed to write temporary SDRTrunk JSON input\n");
        fclose(fp);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (fseek(fp, 0L, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "failed to rewind temporary SDRTrunk JSON input\n");
        fclose(fp);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    opts->mbe_in_f = fp;

    const unsigned long long tg_key = 0x0102030405ULL;
    state->M = 0x21;
    state->keyloader = 1;
    state->payload_mi = 0xAABBCCDDULL;
    state->payload_algid = 0x99;
    state->payload_keyid = 0x88;
    state->R = 0x0A0B0C0D0EULL;
    state->aes_key_loaded[0] = 1;
    state->rkey_array[1234] = tg_key;

    /* A file plays only once it holds a voice frame (issue #1037 part 2); playback needs the FEC tables first. */
    InitAllFecFunction();
    dsd_input_processing_reset();
    read_sdrtrunk_json_format(opts, state);

    int test_rc = 0;
    if (!dsd_input_processing_started()) {
        DSD_FPRINTF(stderr, "expected forced SDRTrunk JSON playback to play its voice frame\n");
        test_rc = 1;
    }
    if (state->payload_mi != 0) {
        DSD_FPRINTF(stderr, "expected forced SDRTrunk JSON playback to reset payload_mi, got 0x%llX\n",
                    state->payload_mi);
        test_rc = 1;
    }
    if (state->payload_algid != 0x21) {
        DSD_FPRINTF(stderr, "expected forced SDRTrunk JSON ALGID 0x21, got 0x%02X\n", state->payload_algid);
        test_rc = 1;
    }
    if (state->R != tg_key) {
        DSD_FPRINTF(stderr, "expected forced SDRTrunk JSON TG key 0x%llX, got 0x%llX\n", tg_key, state->R);
        test_rc = 1;
    }
    if (state->aes_key_loaded[0] != 0) {
        DSD_FPRINTF(stderr, "expected keyloader SDRTrunk JSON reset to clear AES loaded state\n");
        test_rc = 1;
    }
    dsd_call_snapshot call = {0};
    if (dsd_call_state_get(state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE
        || call.kind != DSD_CALL_KIND_PRIVATE_VOICE || call.ota_target_id != 1234U || call.policy_target_id != 1234U
        || call.ota_source_id != 5678U) {
        DSD_FPRINTF(stderr,
                    "unexpected SDRTrunk JSON call metadata phase=%d kind=%d target=%" PRIu64 " policy=%" PRIu64
                    " source=%" PRIu64 "\n",
                    (int)call.phase, (int)call.kind, call.ota_target_id, call.policy_target_id, call.ota_source_id);
        test_rc = 1;
    }

    fclose(fp);
    opts->mbe_in_f = NULL;
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_rdio_long_options_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--rdio-mode";
    char arg2[] = "both";
    char arg3[] = "--rdio-system-id";
    char arg4[] = "42";
    char arg5[] = "--rdio-api-url";
    char arg6[] = "http://127.0.0.1:3000";
    char arg7[] = "--rdio-api-key";
    char arg8[] = "test-key";
    char arg9[] = "--rdio-upload-timeout-ms";
    char arg10[] = "2500";
    char arg11[] = "--rdio-upload-retries";
    char arg12[] = "4";
    char arg13[] = "--rdio-api-delete-after-upload";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, arg6, arg7, arg8, arg9, arg10, arg11, arg12, arg13, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(14, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (opts->rdio_mode != DSD_RDIO_MODE_BOTH) {
        DSD_FPRINTF(stderr, "expected rdio_mode=%d, got %d\n", DSD_RDIO_MODE_BOTH, opts->rdio_mode);
        test_rc = 1;
    }
    if (opts->rdio_system_id != 42) {
        DSD_FPRINTF(stderr, "expected rdio_system_id=42, got %d\n", opts->rdio_system_id);
        test_rc = 1;
    }
    if (strcmp(opts->rdio_api_url, "http://127.0.0.1:3000") != 0) {
        DSD_FPRINTF(stderr, "unexpected rdio_api_url=%s\n", opts->rdio_api_url);
        test_rc = 1;
    }
    if (strcmp(opts->rdio_api_key, "test-key") != 0) {
        DSD_FPRINTF(stderr, "unexpected rdio_api_key=%s\n", opts->rdio_api_key);
        test_rc = 1;
    }
    if (opts->rdio_upload_timeout_ms != 2500) {
        DSD_FPRINTF(stderr, "expected timeout=2500, got %d\n", opts->rdio_upload_timeout_ms);
        test_rc = 1;
    }
    if (opts->rdio_upload_retries != 4) {
        DSD_FPRINTF(stderr, "expected retries=4, got %d\n", opts->rdio_upload_retries);
        test_rc = 1;
    }
    if (opts->rdio_api_delete_after_upload != 1) {
        DSD_FPRINTF(stderr, "expected rdio_api_delete_after_upload=1, got %d\n", opts->rdio_api_delete_after_upload);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_frame_log_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--frame-log";
    char arg2[] = "frames.log";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->frame_log_file, "frames.log") != 0) {
        DSD_FPRINTF(stderr, "unexpected frame_log_file=%s\n", opts->frame_log_file);
        test_rc = 1;
    }
    if (opts->payload != 0) {
        DSD_FPRINTF(stderr, "expected payload to remain off, got %d\n", opts->payload);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Issue #708: --wav-journal names the per-call recording journal. */
static int
test_wav_journal_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--wav-journal";
    char arg2[] = "calls.jsonl";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->wav_journal_file, "calls.jsonl") != 0) {
        DSD_FPRINTF(stderr, "unexpected wav_journal_file=%s\n", opts->wav_journal_file);
        test_rc = 1;
    }
    if (argc_effective != 1) {
        DSD_FPRINTF(stderr, "expected --wav-journal and its value consumed, argc_effective=%d\n", argc_effective);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Issue #708: --record-unknown-only sets the unknown-talkgroups-only record rule; it is off by default. */
static int
test_record_unknown_only_long_option_parse(void) {
    int test_rc = 0;
    for (int with_flag = 0; with_flag <= 1; with_flag++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);
        char arg0[] = "dsd-neo";
        char arg1[] = "-P";
        char arg2[] = "--record-unknown-only";
        char* argv[] = {arg0, arg1, arg2, NULL};
        const int argc = with_flag ? 3 : 2;
        argv[argc] = NULL;
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE) {
            DSD_FPRINTF(stderr, "record-unknown-only: expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc,
                        exit_rc);
            test_rc = 1;
        } else {
            if (opts->record_unknown_only != with_flag) {
                DSD_FPRINTF(stderr, "record-unknown-only %d: record_unknown_only=%d\n", with_flag,
                            opts->record_unknown_only);
                test_rc = 1;
            }
            /* The long option is consumed; -P stays for the short-option pass. */
            if (opts->dmr_stereo_wav != 1 || argc_effective != 2) {
                DSD_FPRINTF(stderr, "record-unknown-only %d: -P %d, argc_effective=%d\n", with_flag,
                            opts->dmr_stereo_wav, argc_effective);
                test_rc = 1;
            }
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_p25_sm_log_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--p25-sm-log";
    char arg2[] = "p25-sm.log";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->p25_sm_log_file, "p25-sm.log") != 0) {
        DSD_FPRINTF(stderr, "unexpected p25_sm_log_file=%s\n", opts->p25_sm_log_file);
        test_rc = 1;
    }
    if (opts->payload != 0) {
        DSD_FPRINTF(stderr, "expected payload to remain off, got %d\n", opts->payload);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_dmr_debug_burst_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-debug-burst";
    char arg2[] = "--dmr-debug-unsynced";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (opts->dmr_debug_burst != 1) {
        DSD_FPRINTF(stderr, "expected dmr_debug_burst=1, got %u\n", (unsigned int)opts->dmr_debug_burst);
        test_rc = 1;
    }
    if (opts->dmr_debug_unsynced != 1) {
        DSD_FPRINTF(stderr, "expected dmr_debug_unsynced=1, got %u\n", (unsigned int)opts->dmr_debug_unsynced);
        test_rc = 1;
    }
    if (opts->payload != 0) {
        DSD_FPRINTF(stderr, "expected payload to remain off, got %d\n", opts->payload);
        test_rc = 1;
    }
    if (opts->use_dsp_output != 0 || opts->dsp_out_file[0] != '\0') {
        DSD_FPRINTF(stderr, "expected -Q output to remain off, got use_dsp_output=%d path=\"%s\"\n",
                    opts->use_dsp_output, opts->dsp_out_file);
        test_rc = 1;
    }
    if (argc_effective != 1) {
        DSD_FPRINTF(stderr, "expected compacted argc=1, got %d\n", argc_effective);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_show_keys_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--show-keys";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (opts->show_keys != 1U) {
        DSD_FPRINTF(stderr, "expected show_keys=1, got %u\n", (unsigned int)opts->show_keys);
        test_rc = 1;
    }
    if (argc_effective != 1) {
        DSD_FPRINTF(stderr, "expected compacted argc=1, got %d\n", argc_effective);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_show_keys_after_option_terminator_remains_positional(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    /* After "--" a word is -r's file, never an option; one that starts with '-' is refused, written ./-name (issue
       #1037 part 2), so "--show-keys" there turns nothing on and plays nothing. (Compaction keeping such a word is
       test_runtime_cli_compact's.) */
    char arg0[] = "dsd-neo";
    char arg_r[] = "-r";
    char arg1[] = "--";
    char arg2[] = "--show-keys";
    char* argv[] = {arg0, arg_r, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(4, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected rc=%d exit 1, got %d (exit_rc=%d)\n", DSD_PARSE_ERROR, rc, exit_rc);
        test_rc = 1;
    }
    if (opts->show_keys != 0U) {
        DSD_FPRINTF(stderr, "expected show_keys to remain redacted, got %u\n", (unsigned int)opts->show_keys);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_input_source_arg_roundtrip(const char* input_spec) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-i";
    char arg2[2048];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", input_spec ? input_spec : "");
    arg2[sizeof arg2 - 1] = '\0';
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d for -i %s, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, arg2, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->audio_in_dev, arg2) != 0) {
        DSD_FPRINTF(stderr, "expected audio_in_dev=%s, got %s\n", arg2, opts->audio_in_dev);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_input_source_soapy_roundtrip(void) {
    return test_input_source_arg_roundtrip("soapy");
}

static int
test_input_source_soapy_args_roundtrip(void) {
    return test_input_source_arg_roundtrip("soapy:driver=airspy,serial=ABC123");
}

static int
test_input_source_rtl_roundtrip(void) {
    return test_input_source_arg_roundtrip("rtl:0:851.375M:30:5:16:-50:2");
}

static int
test_input_source_rtltcp_roundtrip(void) {
    return test_input_source_arg_roundtrip("rtltcp:127.0.0.1:1234:851.375M:30:5:16:-50:2");
}

static int
test_input_source_tcp_ipv4_roundtrip(void) {
    return test_input_source_arg_roundtrip("tcp:192.168.1.50:7355");
}

static int
test_iq_capture_long_options_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--iq-capture";
    char arg2[] = "capture.iq";
    char arg3[] = "--iq-capture-format=cf32";
    char arg4[] = "--iq-capture-max-mb";
    char arg5[] = "8";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(6, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (!opts->iq_capture_requested) {
        DSD_FPRINTF(stderr, "expected iq_capture_requested=1\n");
        test_rc = 1;
    }
    if (strcmp(opts->iq_capture_path, "capture.iq") != 0) {
        DSD_FPRINTF(stderr, "expected iq_capture_path=capture.iq, got %s\n", opts->iq_capture_path);
        test_rc = 1;
    }
    if (opts->iq_capture_format != DSD_IQ_FORMAT_CF32) {
        DSD_FPRINTF(stderr, "expected iq_capture_format=CF32, got %u\n", (unsigned)opts->iq_capture_format);
        test_rc = 1;
    }
    if (opts->iq_capture_max_bytes != (8ULL * 1024ULL * 1024ULL)) {
        DSD_FPRINTF(stderr, "expected iq_capture_max_bytes=%llu, got %llu\n",
                    (unsigned long long)(8ULL * 1024ULL * 1024ULL), (unsigned long long)opts->iq_capture_max_bytes);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* `--iq-capture-format auto` (both forms) asks for the active backend's native format; the stream resolves it. */
static int
test_iq_capture_format_auto_parses(void) {
    static const char* const forms[][2] = {{"--iq-capture-format", "auto"}, {"--iq-capture-format=auto", NULL}};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof forms / sizeof forms[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char arg0[] = "dsd-neo";
        char arg1[] = "--iq-capture";
        char arg2[] = "capture.iq";
        char arg3[32];
        char arg4[32];
        DSD_SNPRINTF(arg3, sizeof arg3, "%s", forms[i][0]);
        DSD_SNPRINTF(arg4, sizeof arg4, "%s", forms[i][1] ? forms[i][1] : "");
        char* argv[] = {arg0, arg1, arg2, arg3, forms[i][1] ? arg4 : NULL, NULL};
        const int argc = forms[i][1] ? 5 : 4;
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || opts->iq_capture_format != DSD_IQ_CAPTURE_FORMAT_AUTO) {
            DSD_FPRINTF(stderr, "expected %s to request auto, got rc=%d format=%u\n", forms[i][0], rc,
                        (unsigned)opts->iq_capture_format);
            test_rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_iq_replay_long_options_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char metadata_path[1024];
    char data_path[1024];
    if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temporary IQ fixture\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--iq-replay";
    char arg2[1024];
    char arg3[] = "--iq-replay-rate=realtime";
    char arg4[] = "--iq-loop";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", metadata_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(5, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;

#ifdef USE_RADIO
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        test_rc = 1;
        goto out;
    }

    if (!opts->iq_replay_requested || !opts->iq_replay_loop) {
        DSD_FPRINTF(stderr, "expected iq replay requested+loop flags to be set\n");
        test_rc = 1;
    }
    if (opts->iq_replay_rate_mode != DSD_IQ_REPLAY_RATE_REALTIME) {
        DSD_FPRINTF(stderr, "expected iq_replay_rate_mode realtime, got %u\n", (unsigned)opts->iq_replay_rate_mode);
        test_rc = 1;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        DSD_FPRINTF(stderr, "expected audio_in_type=AUDIO_IN_RTL, got %d\n", opts->audio_in_type);
        test_rc = 1;
    }
    if (!dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev)) {
        DSD_FPRINTF(stderr, "expected audio_in_dev to be iqreplay spec, got %s\n", opts->audio_in_dev);
        test_rc = 1;
    }
    if (opts->rtlsdr_center_freq != 851375000U) {
        DSD_FPRINTF(stderr, "expected center frequency from metadata, got %u\n", opts->rtlsdr_center_freq);
        test_rc = 1;
    }
    if (opts->rtl_gain_value != 22) {
        DSD_FPRINTF(stderr, "expected tuner gain from metadata in dB, got %d\n", opts->rtl_gain_value);
        test_rc = 1;
    }
    if (!opts->iq_replay_requested || strcmp(opts->iq_replay_path, metadata_path) != 0) {
        DSD_FPRINTF(stderr, "expected iq_replay_path=%s, got %s\n", metadata_path, opts->iq_replay_path);
        test_rc = 1;
    }
    if (openAudioInDevice(opts, state) != 0) {
        DSD_FPRINTF(stderr, "expected iqreplay pseudo-input to be accepted by audio input classifier\n");
        test_rc = 1;
    } else if (opts->audio_in_type != AUDIO_IN_RTL) {
        DSD_FPRINTF(stderr, "expected iqreplay open to keep AUDIO_IN_RTL, got %d\n", opts->audio_in_type);
        test_rc = 1;
    }
#else
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected no-radio iq replay parse error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        DSD_FPRINTF(stderr, "expected no-radio iq replay parse to avoid AUDIO_IN_RTL\n");
        test_rc = 1;
    }
#endif

#ifdef USE_RADIO
out:
#endif
    (void)remove(metadata_path);
    (void)remove(data_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

#ifdef USE_RADIO
/* The test IQ fixture's sidecar with its gain line replaced by @p gain_lines (whole lines, each ending ",\n"). Text
 * mode both ways, as test_create_temp_iq_fixture() writes it: on Windows its lines end in CRLF on disk. */
static int
test_rewrite_iq_fixture_gain(const char* metadata_path, const char* gain_lines) {
    char text[4096];
    FILE* fp = dsd_fopen_private(metadata_path, "r");
    if (!fp) {
        return -1;
    }
    const size_t n = fread(text, 1, sizeof text - 1U, fp);
    fclose(fp);
    text[n] = '\0';
    static const char kLine[] = "  \"tuner_gain_tenth_db\": 220,\n";
    char* at = strstr(text, kLine);
    if (!at) {
        return -1;
    }
    char out[4096];
    const size_t head = (size_t)(at - text);
    DSD_SNPRINTF(out, sizeof out, "%.*s%s%s", (int)head, text, gain_lines, at + strlen(kLine));
    fp = dsd_fopen_private(metadata_path, "w");
    if (!fp) {
        return -1;
    }
    const size_t len = strlen(out);
    const size_t wrote = fwrite(out, 1, len, fp);
    fclose(fp);
    return wrote == len ? 0 : -1;
}
#endif

/* B7, B8: --iq-replay configures the whole-dB gain from the capture's: automatic for an automatic capture, whatever was
 * configured; a manual 0.9 dB as 1 dB (truncated, it was 0: automatic) and 49.6 dB as 49 dB; a manual gain at or below
 * 0 dB as 1 dB where the sidecar states its mode. A legacy sidecar's gain at or below 0 dB (an rtl_tcp automatic
 * capture recorded 0) and a capture with no gain reading keep the gain configured. */
static int
test_iq_replay_configures_recorded_gain(void) {
#ifdef USE_RADIO
    static const struct {
        const char* name;
        const char* gain_lines;
        int configured;
        int want;
    } k_cases[] = {
        {"automatic", "  \"tuner_gain_tenth_db\": 0,\n  \"tuner_gain_known\": false,\n  \"tuner_gain_auto\": true,\n",
         30, 0},
        {"0.9 dB", "  \"tuner_gain_tenth_db\": 9,\n  \"tuner_gain_known\": true,\n  \"tuner_gain_auto\": false,\n", 30,
         1},
        {"legacy 0.9 dB", "  \"tuner_gain_tenth_db\": 9,\n", 30, 1},
        {"legacy 49.6 dB", "  \"tuner_gain_tenth_db\": 496,\n", 0, 49},
        {"legacy 0 dB", "  \"tuner_gain_tenth_db\": 0,\n  \"tuner_gain_known\": true,\n", 30, 30},
        {"legacy -1.0 dB", "  \"tuner_gain_tenth_db\": -10,\n", 30, 30},
        {"manual 0 dB", "  \"tuner_gain_tenth_db\": 0,\n  \"tuner_gain_known\": true,\n  \"tuner_gain_auto\": false,\n",
         30, 1},
        {"manual -1.0 dB",
         "  \"tuner_gain_tenth_db\": -10,\n  \"tuner_gain_known\": true,\n  \"tuner_gain_auto\": false,\n", 30, 1},
        {"unknown", "  \"tuner_gain_tenth_db\": 0,\n  \"tuner_gain_known\": false,\n", 30, 30},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);
        char metadata_path[1024] = {0};
        char data_path[1024] = {0};
        if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0
            || test_rewrite_iq_fixture_gain(metadata_path, k_cases[i].gain_lines) != 0) {
            DSD_FPRINTF(stderr, "failed to create temporary IQ fixture (%s)\n", k_cases[i].name);
            test_rc = 1;
        } else {
            opts->rtl_gain_value = k_cases[i].configured;
            char arg0[] = "dsd-neo";
            char arg1[] = "--iq-replay";
            char arg2[1024];
            DSD_SNPRINTF(arg2, sizeof arg2, "%s", metadata_path);
            char* argv[] = {arg0, arg1, arg2, NULL};
            int argc_effective = 0;
            int exit_rc = -1;
            const int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
            if (rc != DSD_PARSE_CONTINUE || opts->rtl_gain_value != k_cases[i].want) {
                DSD_FPRINTF(stderr, "iq replay gain (%s): rc=%d, configured %d dB, want %d dB\n", k_cases[i].name, rc,
                            opts->rtl_gain_value, k_cases[i].want);
                test_rc = 1;
            }
        }
        (void)remove(metadata_path);
        (void)remove(data_path);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
#else
    return 0;
#endif
}

static int
test_iq_replay_audio_classifier_respects_radio_guard(void) {
#ifdef USE_RADIO
    return 0;
#else
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);
    opts->iq_replay_requested = 1;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqreplay:/tmp/capture.iq.json");

    int test_rc = 0;
    if (openAudioInDevice(opts, state) == 0) {
        DSD_FPRINTF(stderr, "expected no-radio iqreplay classifier to reject input\n");
        test_rc = 1;
    }
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        DSD_FPRINTF(stderr, "expected no-radio iqreplay classifier to avoid AUDIO_IN_RTL\n");
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
#endif
}

static int
test_iq_info_returns_one_shot(int path_form) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char metadata_path[1024];
    char data_path[1024];
    if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temporary IQ fixture\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--iq-info";
    char arg2[1024];
    /* Operator-selected paths outside the working directory are intentional. The
       data path also exercises WAV sniffing before the JSON sidecar is read. */
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", path_form == 0 ? metadata_path : data_path);
    if (path_form == 2) {
        arg2[strlen(arg2) - 3U] = '\0'; /* Bare capture name: drop the fixture's .iq suffix. */
    }
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    test_redirect_stdout_to_null();
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ONE_SHOT || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected iq-info form %d one-shot success, got rc=%d exit_rc=%d\n", path_form, rc,
                    exit_rc);
        (void)remove(metadata_path);
        (void)remove(data_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)remove(metadata_path);
    (void)remove(data_path);
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_iq_replay_capture_conflict_returns_error(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char metadata_path[1024];
    char data_path[1024];
    if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temporary IQ fixture\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--iq-capture";
    char arg2[] = "capture.iq";
    char arg3[] = "--iq-replay";
    char arg4[1024];
    DSD_SNPRINTF(arg4, sizeof arg4, "%s", metadata_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(5, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected replay/capture conflict error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        (void)remove(metadata_path);
        (void)remove(data_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)remove(metadata_path);
    (void)remove(data_path);
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_missing_required_long_option_value_returns_error(const char* option_name) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[64];
    DSD_SNPRINTF(arg1, sizeof arg1, "%s", option_name ? option_name : "");
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected missing %s value error, got rc=%d exit_rc=%d\n",
                    option_name ? option_name : "(null)", rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_iq_capture_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--iq-capture");
}

static int
test_iq_capture_format_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--iq-capture-format");
}

static int
test_iq_capture_max_mb_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--iq-capture-max-mb");
}

static int
test_symbol_capture_format_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--symbol-capture-format");
}

static int
test_symbol_capture_format_aliases_use_canonical_writer(void) {
    static const char* const options[] = {
        "--symbol-capture-format=soft",
        "--symbol-capture-format=legacy",
    };
    int test_rc = 0;

    for (size_t i = 0; i < sizeof options / sizeof options[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[64];
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", options[i]);
        char* argv[] = {arg0, arg1, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || argc_effective != 1) {
            DSD_FPRINTF(stderr, "expected %s to select canonical symbol writer, got rc=%d argc=%d exit_rc=%d\n",
                        options[i], rc, argc_effective, exit_rc);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    return test_rc;
}

static int
test_symbol_capture_format_rejects_unknown_value(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--symbol-capture-format=hard";
    char* argv[] = {arg0, arg1, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected unknown symbol capture format error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_iq_capture_max_mb_rejects_invalid_values(void) {
    const char* invalid_options[] = {
        "--iq-capture-max-mb=",
        "--iq-capture-max-mb=12mb",
        "--iq-capture-max-mb=18446744073709551616",
        "--iq-capture-max-mb=17592186044416",
    };
    int test_rc = 0;

    for (size_t i = 0; i < sizeof(invalid_options) / sizeof(invalid_options[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }

        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[96];
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", invalid_options[i]);
        char* argv[] = {arg0, arg1, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || opts->iq_capture_max_bytes != 0U) {
            DSD_FPRINTF(stderr,
                        "expected invalid %s to fail without setting max bytes, got rc=%d exit_rc=%d max=%" PRIu64 "\n",
                        invalid_options[i], rc, exit_rc, opts->iq_capture_max_bytes);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    return test_rc;
}

static int
test_iq_replay_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--iq-replay");
}

static int
test_iq_replay_rate_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--iq-replay-rate");
}

/* A receiver's IF recording (issue #947): every IF option's missing value, the options' own refusals, and a WAV parsed
   with all of them. */
static int
test_real_if_missing_values_return_errors(void) {
    int rc = 0;
    rc |= test_missing_required_long_option_value_returns_error("--iq-replay-freq");
    rc |= test_missing_required_long_option_value_returns_error("--if-hz");
    rc |= test_missing_required_long_option_value_returns_error("--if-spectrum");
    rc |= test_missing_required_long_option_value_returns_error("--if-channel");
    return rc;
}

/* Parse @p argv (NULL-terminated) on fresh options: the result, with stderr in @p out. */
static int
parse_real_if_args(char** argv, dsd_opts* opts, dsd_state* state, char* out, size_t out_size) {
    int argc = 0;
    while (argv[argc] != NULL) {
        argc++;
    }
    initOpts(opts);
    initState(state);
    int argc_effective = 0;
    int exit_rc = -1;
    const int rc = parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, out, out_size);
    return rc;
}

static int
expect_real_if_refusal(dsd_opts* opts, dsd_state* state, char** argv, const char* want) {
    char out[4096];
    const int rc = parse_real_if_args(argv, opts, state, out, sizeof out);
    freeState(state);
    if (rc != DSD_PARSE_ERROR || strstr(out, want) == NULL) {
        DSD_FPRINTF(stderr, "expected a refusal naming \"%s\", got rc=%d: %s\n", want, rc, out);
        return 1;
    }
    return 0;
}

static int
test_real_if_option_refusals(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    int rc = 0;
    char a0[] = "dsd-neo";
    char hz[] = "--if-hz";
    char hz_v[] = "12k";
    char* no_if[] = {a0, hz, hz_v, NULL};
    rc |= expect_real_if_refusal(opts, state, no_if,
                                 "describe a receiver's IF output: use them with --iq-replay-if or -i ifaudio");
    char flag[] = "--iq-replay-if";
    char* no_replay[] = {a0, flag, NULL};
    rc |= expect_real_if_refusal(opts, state, no_replay, "--iq-replay-if describes the recording --iq-replay plays");
    char freq[] = "--iq-replay-freq=851.0125";
    char* freq_alone[] = {a0, freq, NULL};
    rc |= expect_real_if_refusal(opts, state, freq_alone, "--iq-replay-freq describes the recording");
    char info[] = "--iq-info";
    char info_v[] = "x.wav";
    char spec[] = "--if-spectrum=sideways";
    char* bad_spec[] = {a0, info, info_v, flag, spec, NULL};
    rc |= expect_real_if_refusal(opts, state, bad_spec, "--if-spectrum: 'sideways' is not upright or inverted");
    char chan[] = "--if-channel=centre";
    char* bad_chan[] = {a0, info, info_v, flag, chan, NULL};
    rc |= expect_real_if_refusal(opts, state, bad_chan, "--if-channel: 'centre' is not mix, left or right");
    /* --iq-info reads a recording, never a live input: an --if-* option without --iq-replay-if is refused before it
       prints anything, whatever the file (issue #947). */
    char* info_no_if[] = {a0, info, info_v, hz, hz_v, NULL};
    rc |= expect_real_if_refusal(opts, state, info_no_if,
                                 "--if-hz describes a receiver's IF output: use it with --iq-replay-if");
    char bad_hz_v[] = "twelve";
    char* bad_hz[] = {a0, info, info_v, flag, hz, bad_hz_v, NULL};
    rc |= expect_real_if_refusal(opts, state, bad_hz, "--if-hz: 'twelve' is not a frequency");
    /* An option whose value was left out takes the next argument; when that is another option (a token, say), the
       refusal names the missing value and never echoes it. */
    char chan_opt[] = "--if-channel";
    char token[] = "--api-token=SECRET-VALUE-947";
    char key[] = "-HDEADBEEF947";
    char spec_eq[] = "--if-spectrum=inverted";
    char chan_eq[] = "--if-channel=-HDEADBEEF947";
    char right[] = "right";
    /* A long option, an attached short option (a key), another IF option (lost otherwise), and the = form. */
    char* swallowed[][9] = {{a0, info, info_v, flag, chan_opt, token, NULL},
                            {a0, info, info_v, flag, chan_opt, key, NULL},
                            {a0, info, info_v, flag, chan_opt, spec_eq, chan_opt, right, NULL},
                            {a0, info, info_v, flag, chan_eq, NULL}};
    for (size_t k = 0; k < sizeof swallowed / sizeof swallowed[0]; k++) {
        char out[4096];
        const int prc = parse_real_if_args(swallowed[k], opts, state, out, sizeof out);
        freeState(state);
        if (prc != DSD_PARSE_ERROR || strstr(out, "--if-channel requires a value") == NULL
            || strstr(out, "SECRET-VALUE-947") != NULL || strstr(out, "DEADBEEF947") != NULL) {
            DSD_FPRINTF(stderr, "case %zu: expected a missing-value refusal without the next argument, got rc=%d: %s\n",
                        k, prc, out);
            rc |= 1;
        }
    }
    char bad_freq[] = "--iq-replay-freq=851,0125";
    char* bad_freq_v[] = {a0, info, info_v, flag, bad_freq, NULL};
    rc |= expect_real_if_refusal(opts, state, bad_freq_v, "--iq-replay-freq: '851,0125'");
    free(opts);
    free(state);
    return rc;
}

#ifdef USE_RADIO
/* A one-channel 48 kHz 16-bit WAV of silence, written through the file mkstemp reserved (replay knows a WAV by its
   header, so the name needs no extension), for the parse below. */
static int
write_temp_if_wav(char* out_path, size_t out_size) {
    int fd = dsd_test_mkstemp(out_path, out_size, "dsdneo_if_cli");
    if (fd < 0) {
        return -1;
    }
    static const uint8_t header[44] = {'R', 'I', 'F', 'F', 36 + 192, 0, 0,   0,   'W', 'A',  'V',  'E', 'f', 'm', 't',
                                       ' ', 16,  0,   0,   0,        1, 0,   1,   0,   0x80, 0xBB, 0,   0,   0,   0x77,
                                       1,   0,   2,   0,   16,       0, 'd', 'a', 't', 'a',  192,  0,   0,   0};
    uint8_t zeros[192];
    DSD_MEMSET(zeros, 0, sizeof zeros);
    /* A failed write's -1 reads as SIZE_MAX here, never as the length asked for. */
    const int ok = (size_t)dsd_write(fd, header, sizeof header) == sizeof header
                   && (size_t)dsd_write(fd, zeros, sizeof zeros) == sizeof zeros;
    if (dsd_close(fd) != 0 || !ok) {
        (void)remove(out_path);
        return -1;
    }
    return 0;
}
#endif

static int
test_real_if_options_parse(void) {
#ifdef USE_RADIO
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    char path[1100];
    if (!opts || !state || write_temp_if_wav(path, sizeof path) != 0) {
        free(opts);
        free(state);
        return 1;
    }
    char a0[] = "dsd-neo";
    char a1[] = "--iq-replay";
    char a3[] = "--iq-replay-if";
    char a4[] = "--if-hz=11000";
    char a5[] = "--if-spectrum";
    char a6[] = "inverted";
    char a7[] = "--if-channel=right";
    char a8[] = "--iq-replay-freq";
    char a9[] = "851.0125";
    char* argv[] = {a0, a1, path, a3, a4, a5, a6, a7, a8, a9, NULL};
    char out[4096];
    const int rc = parse_real_if_args(argv, opts, state, out, sizeof out);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected the IF replay to parse, got rc=%d: %s\n", rc, out);
        test_rc = 1;
    } else if (!opts->iq_replay_real_if || opts->real_if.if_hz != 11000U || opts->real_if.inverted != 1U
               || opts->real_if.lane != DSD_REAL_IF_SETTINGS_LANE_RIGHT || !opts->iq_replay_freq_set
               || opts->iq_replay_freq_hz != 851012500U) {
        DSD_FPRINTF(stderr, "IF options not stored: if=%u hz=%u inv=%u lane=%u freq_set=%u freq=%u\n",
                    opts->iq_replay_real_if, opts->real_if.if_hz, opts->real_if.inverted, opts->real_if.lane,
                    opts->iq_replay_freq_set, opts->iq_replay_freq_hz);
        test_rc = 1;
    } else if (strstr(out, "a receiver's IF output at 11000 Hz, inverted spectrum, one channel") == NULL
               || strstr(out, "centre 851.012500 MHz (--iq-replay-freq)") == NULL) {
        DSD_FPRINTF(stderr, "expected the IF summary, got: %s\n", out);
        test_rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    (void)remove(path);
    return test_rc;
#else
    return 0;
#endif
}

/* Issue #947: a config's live IF audio [input] settings never reach a recording's replay: --iq-info and --iq-replay with
   --iq-replay-if start from the replay defaults (12000 Hz, upright, mix) and take only their own --if-* options. A
   config's if_hz = 7000 and inverted spectrum are not what --iq-info reports, and its if_hz = 23000, which a 48 kHz
   recording cannot carry, does not refuse the replay; the live input's settings stay in the config. */
static int
test_replay_ignores_the_configs_live_if(void) {
#ifdef USE_RADIO
    char path[1100];
    if (write_temp_if_wav(path, sizeof path) != 0) {
        return 1;
    }
    int rc = 0;
    static char out[8192];
    static char err[8192];
    const char* const info_args[] = {"--config", "{ini}", "--iq-info", path, "--iq-replay-if"};
    if (print_config_with_ini_err("[input]\nsource = \"ifaudio\"\nif_hz = 7000\nif_spectrum = \"inverted\"\n",
                                  info_args, 5, out, sizeof out, err, sizeof err)
            < 0
        || strstr(out, "12000 Hz, upright spectrum") == NULL || strstr(out, "7000 Hz") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: --iq-info took the config's live IF settings:\n%.600s\n", out);
        rc = 1;
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        (void)remove(path);
        return 1;
    }
    initOpts(opts);
    initState(state);
    const char* const replay_args[] = {"--config", "{ini}", "--iq-replay", path, "--iq-replay-if"};
    int exit_rc = -1;
    const int boot = bootstrap_with_ini("[input]\nsource = \"ifaudio\"\nif_hz = 23000\n", replay_args, 5, &exit_rc, err,
                                        sizeof err, opts, state);
    if (boot != DSD_BOOTSTRAP_CONTINUE || opts->real_if.if_hz != DSD_REAL_IF_SETTINGS_DEFAULT_HZ
        || opts->real_if.inverted != 0U) {
        DSD_FPRINTF(stderr, "FAIL: the replay took the config's live if_hz: boot=%d exit=%d if=%u\n%.400s\n", boot,
                    exit_rc, opts->real_if.if_hz, err);
        rc = 1;
    }
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    (void)remove(path);
    return rc;
#else
    return 0;
#endif
}

/* Issue #947: a config's IF audio [input] whose if_freq builds no spec, which a -i on the command line replaces, still
   gives the receive settings it names to the input that runs: its DSP bandwidth and monitor volume. */
static int
test_overridden_if_endpoint_keeps_receive_settings(void) {
#ifdef USE_RADIO
    if (dsd_if_audio_backend_refusal(dsd_audio_backend_name()) != NULL) {
        return 0; /* -i ifaudio is refused in this build */
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    static const char* const args[] = {"--config", "{ini}", "-i", "ifaudio::Receiver"};
    int exit_rc = -1;
    static char err[8192];
    const int boot =
        bootstrap_with_ini("[input]\nsource = \"ifaudio\"\nif_freq = \"bad\"\nrtl_bw_khz = 24\nrtl_volume = 2\n", args,
                           4, &exit_rc, err, sizeof err, opts, state);
    int rc = 0;
    if (boot != DSD_BOOTSTRAP_CONTINUE || opts->rtl_dsp_bw_khz != 24 || opts->rtl_volume_multiplier != 2
        || strcmp(opts->audio_in_dev, "ifaudio::Receiver") != 0) {
        DSD_FPRINTF(stderr,
                    "FAIL: an overridden IF endpoint dropped its receive settings: boot=%d bw=%d vol=%d in=%s\n", boot,
                    opts->rtl_dsp_bw_khz, opts->rtl_volume_multiplier, opts->audio_in_dev);
        rc = 1;
    }
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return rc;
#else
    return 0;
#endif
}

static int
test_iq_info_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--iq-info");
}

static int
test_iq_replay_equals_form_keeps_full_path(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char metadata_path[1024];
    char data_path[1024];
    if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temporary IQ fixture\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    // The "--iq-replay=<path>" spelling must hand the parser the whole path; a wrong prefix
    // length here silently drops the first characters of the file name.
    char arg0[] = "dsd-neo";
    char arg1[1100];
    DSD_SNPRINTF(arg1, sizeof arg1, "--iq-replay=%s", metadata_path);
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;

#ifdef USE_RADIO
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        test_rc = 1;
    } else if (!opts->iq_replay_requested || strcmp(opts->iq_replay_path, metadata_path) != 0) {
        DSD_FPRINTF(stderr, "expected iq_replay_path=%s, got %s\n", metadata_path, opts->iq_replay_path);
        test_rc = 1;
    }
#else
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected no-radio iq replay parse error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
#endif

    (void)remove(metadata_path);
    (void)remove(data_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_lrrp_extra_port_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    // Both spellings are accepted, and a repeated port is recorded once.
    char arg0[] = "dsd-neo";
    char arg1[] = "--lrrp-extra-port";
    char arg2[] = "5000";
    char arg3[] = "--lrrp-extra-port=5001";
    char arg4[] = "--lrrp-extra-port";
    char arg5[] = "5000";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(6, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        test_rc = 1;
    }
    if (opts->lrrp_extra_port_count != 2) {
        DSD_FPRINTF(stderr, "expected lrrp_extra_port_count=2, got %d\n", opts->lrrp_extra_port_count);
        test_rc = 1;
    } else if (opts->lrrp_extra_ports[0] != 5000U || opts->lrrp_extra_ports[1] != 5001U) {
        DSD_FPRINTF(stderr, "expected lrrp_extra_ports={5000,5001}, got {%u,%u}\n", (unsigned)opts->lrrp_extra_ports[0],
                    (unsigned)opts->lrrp_extra_ports[1]);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_lrrp_extra_port_rejects_invalid_values(void) {
    static const char* const bad_values[] = {"0", "65536", "70000", "abc", "50a", "-1"};
    int test_rc = 0;

    for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }

        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[64];
        DSD_SNPRINTF(arg1, sizeof arg1, "--lrrp-extra-port=%s", bad_values[i]);
        char* argv[] = {arg0, arg1, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
            DSD_FPRINTF(stderr, "expected %s to be rejected, got rc=%d exit_rc=%d\n", arg1, rc, exit_rc);
            test_rc = 1;
        }
        if (opts->lrrp_extra_port_count != 0) {
            DSD_FPRINTF(stderr, "expected %s to leave lrrp_extra_port_count=0, got %d\n", arg1,
                        opts->lrrp_extra_port_count);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_lrrp_extra_port_rejects_ninth_port(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    // DSD_LRRP_EXTRA_PORT_MAX distinct ports fill the table; one more is an error, not an overflow.
    enum { kPorts = DSD_LRRP_EXTRA_PORT_MAX + 1 };

    char arg0[] = "dsd-neo";
    char args[kPorts][32];
    char* argv[kPorts + 2];
    argv[0] = arg0;
    for (int i = 0; i < kPorts; i++) {
        DSD_SNPRINTF(args[i], sizeof args[i], "--lrrp-extra-port=%d", 5000 + i);
        argv[1 + i] = args[i];
    }
    argv[kPorts + 1] = NULL;

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(kPorts + 1, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected the %dth port to be rejected, got rc=%d exit_rc=%d\n", kPorts, rc, exit_rc);
        test_rc = 1;
    }
    if (opts->lrrp_extra_port_count != DSD_LRRP_EXTRA_PORT_MAX) {
        DSD_FPRINTF(stderr, "expected lrrp_extra_port_count=%d, got %d\n", DSD_LRRP_EXTRA_PORT_MAX,
                    opts->lrrp_extra_port_count);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_lrrp_extra_port_cli_replaces_config_list(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    // mode.dmr_lrrp_ports is applied before the CLI runs; the CLI list must replace it, not extend it.
    opts->lrrp_extra_ports[0] = 5000U;
    opts->lrrp_extra_port_count = 1;

    char arg0[] = "dsd-neo";
    char arg1[] = "--lrrp-extra-port";
    char arg2[] = "6000";
    char arg3[] = "--lrrp-extra-port=6001";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(4, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        test_rc = 1;
    }
    if (opts->lrrp_extra_port_count != 2 || opts->lrrp_extra_ports[0] != 6000U || opts->lrrp_extra_ports[1] != 6001U) {
        DSD_FPRINTF(stderr, "expected CLI list {6000,6001} to replace the config list, got count=%d {%u,%u}\n",
                    opts->lrrp_extra_port_count, (unsigned)opts->lrrp_extra_ports[0],
                    (unsigned)opts->lrrp_extra_ports[1]);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_lrrp_extra_port_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--lrrp-extra-port");
}

/* Run dsd_parse_args() over argv on fresh opts whose compressed-UDP port map starts as @p preset (NULL: empty),
   standing in for what mode.dmr_udp_comp_ports applied before the CLI runs. */
static int
run_dmr_udp_comp_port_args(int argc, char** argv, const uint16_t* preset, uint16_t* map_out, int* exit_rc_out) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        *exit_rc_out = -2;
        return -2;
    }
    initOpts(opts);
    initState(state);
    if (preset) {
        DSD_MEMCPY(opts->dmr_udp_comp_ports, preset, sizeof opts->dmr_udp_comp_ports);
    }
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
    DSD_MEMCPY(map_out, opts->dmr_udp_comp_ports, sizeof opts->dmr_udp_comp_ports);
    *exit_rc_out = exit_rc;
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* Nonzero when @p map links exactly the @p count index/port pairs in @p idx/@p port and nothing else. */
static int
dmr_udp_comp_map_is(const uint16_t* map, const unsigned* idx, const uint16_t* port, int count) {
    uint16_t want[DSD_UDP_COMP_PORT_MAP_ENTRIES];
    DSD_MEMSET(want, 0, sizeof want);
    for (int i = 0; i < count; i++) {
        want[idx[i] - DSD_UDP_COMP_PORT_IDX_FIRST] = port[i];
    }
    return memcmp(want, map, sizeof want) == 0;
}

static int
test_dmr_udp_comp_port_long_option_parse(void) {
    // Both spellings are accepted, the option repeats, and repeating the same pair is not an error.
    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-udp-comp-port";
    char arg2[] = "97=4005";
    char arg3[] = "--dmr-udp-comp-port=98=4007";
    char arg4[] = "--dmr-udp-comp-port";
    char arg5[] = "97=4005";
    char arg6[] = "--dmr-udp-comp-port=127=65535";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, arg6, NULL};
    uint16_t map[DSD_UDP_COMP_PORT_MAP_ENTRIES] = {0};
    int exit_rc = 0;
    int rc = run_dmr_udp_comp_port_args(7, argv, NULL, map, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "dmr-udp-comp-port: expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc,
                    exit_rc);
        test_rc = 1;
    }
    static const unsigned idx[] = {97U, 98U, 127U};
    static const uint16_t port[] = {4005U, 4007U, 65535U};
    if (!dmr_udp_comp_map_is(map, idx, port, 3)) {
        DSD_FPRINTF(stderr, "dmr-udp-comp-port: expected 97=4005,98=4007,127=65535, got 97=%u 98=%u 127=%u\n",
                    (unsigned)dsd_udp_comp_port_lookup(map, 97U), (unsigned)dsd_udp_comp_port_lookup(map, 98U),
                    (unsigned)dsd_udp_comp_port_lookup(map, 127U));
        test_rc = 1;
    }
    return test_rc;
}

static int
test_dmr_udp_comp_port_rejects_invalid_values(void) {
    // Malformed entries, ETSI-defined (0-2) and reserved (3-94) indices, indices past 127 and ports outside
    // 1..65535 are all errors that leave the map empty.
    static const char* const bad_values[] = {
        "",         "97",        "=4005",     "97=",           "abc=4005",
        "97=abc",   "97=4005=1", "+97=4005",  "97=+4005",      "97=-1",
        "-97=4005", "0x61=4005", "97=0x0FA5", "97 4005",       "0=4005",
        "2=4005",   "3=4005",    "94=4005",   "128=4005",      "200=4005",
        "97=0",     "97=65536",  "97=70000",  "99999999999=1", "97=99999999999",
    };
    int test_rc = 0;
    for (size_t i = 0; i < sizeof(bad_values) / sizeof(bad_values[0]); i++) {
        char arg0[] = "dsd-neo";
        char arg1[64];
        DSD_SNPRINTF(arg1, sizeof arg1, "--dmr-udp-comp-port=%s", bad_values[i]);
        char* argv[] = {arg0, arg1, NULL};
        uint16_t map[DSD_UDP_COMP_PORT_MAP_ENTRIES] = {0};
        int exit_rc = -1;
        int rc = run_dmr_udp_comp_port_args(2, argv, NULL, map, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
            DSD_FPRINTF(stderr, "expected %s to be rejected, got rc=%d exit_rc=%d\n", arg1, rc, exit_rc);
            test_rc = 1;
        }
        if (!dmr_udp_comp_map_is(map, NULL, NULL, 0)) {
            DSD_FPRINTF(stderr, "expected %s to leave the compressed-UDP port map empty\n", arg1);
            test_rc = 1;
        }
    }
    return test_rc;
}

static int
test_dmr_udp_comp_port_rejects_conflicting_port(void) {
    // A second, different port for an index already linked is an error; the first link stays.
    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-udp-comp-port=97=4005";
    char arg2[] = "--dmr-udp-comp-port";
    char arg3[] = "97=4007";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};
    uint16_t map[DSD_UDP_COMP_PORT_MAP_ENTRIES] = {0};
    int exit_rc = -1;
    int rc = run_dmr_udp_comp_port_args(4, argv, NULL, map, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected 97=4005 then 97=4007 to be rejected, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    static const unsigned idx[] = {97U};
    static const uint16_t port[] = {4005U};
    if (!dmr_udp_comp_map_is(map, idx, port, 1)) {
        DSD_FPRINTF(stderr, "expected the conflict to keep 97=4005, got 97=%u\n",
                    (unsigned)dsd_udp_comp_port_lookup(map, 97U));
        test_rc = 1;
    }
    return test_rc;
}

static int
test_dmr_udp_comp_port_cli_replaces_config_map(void) {
    // mode.dmr_udp_comp_ports is applied before the CLI runs; the CLI map must replace it, not extend it, so an
    // index the config linked to another port is no conflict and an index only the config linked is dropped.
    uint16_t preset[DSD_UDP_COMP_PORT_MAP_ENTRIES];
    DSD_MEMSET(preset, 0, sizeof preset);
    preset[95U - DSD_UDP_COMP_PORT_IDX_FIRST] = 4001U;
    preset[97U - DSD_UDP_COMP_PORT_IDX_FIRST] = 4007U;

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-udp-comp-port";
    char arg2[] = "97=4005";
    char arg3[] = "--dmr-udp-comp-port=100=5016";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};
    uint16_t map[DSD_UDP_COMP_PORT_MAP_ENTRIES] = {0};
    int exit_rc = -1;
    int rc = run_dmr_udp_comp_port_args(4, argv, preset, map, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        test_rc = 1;
    }
    static const unsigned idx[] = {97U, 100U};
    static const uint16_t port[] = {4005U, 5016U};
    if (!dmr_udp_comp_map_is(map, idx, port, 2)) {
        DSD_FPRINTF(stderr, "expected CLI map 97=4005,100=5016 to replace the config map, got 95=%u 97=%u 100=%u\n",
                    (unsigned)dsd_udp_comp_port_lookup(map, 95U), (unsigned)dsd_udp_comp_port_lookup(map, 97U),
                    (unsigned)dsd_udp_comp_port_lookup(map, 100U));
        test_rc = 1;
    }

    // Without the option the config map stays as it was.
    char* argv_none[] = {arg0, NULL};
    rc = run_dmr_udp_comp_port_args(1, argv_none, preset, map, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || memcmp(map, preset, sizeof preset) != 0) {
        DSD_FPRINTF(stderr, "expected no --dmr-udp-comp-port to keep the config map (rc=%d)\n", rc);
        test_rc = 1;
    }
    return test_rc;
}

static int
test_dmr_udp_comp_port_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--dmr-udp-comp-port");
}

/* The control API options: parse argv into fresh opts and report what landed there. */
typedef struct {
    int rc;
    int exit_rc;
    int port;
    char bind[64];
    char token[256];
} api_parse_result;

static api_parse_result
api_parse(int argc, char** argv) {
    api_parse_result r;
    DSD_MEMSET(&r, 0, sizeof r);
    r.rc = -1;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return r;
    }
    initOpts(opts);
    initState(state);
    int argc_effective = 0;
    r.exit_rc = -1;
    r.rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &r.exit_rc);
    r.port = opts->api_port;
    DSD_SNPRINTF(r.bind, sizeof r.bind, "%s", opts->api_bindaddr);
    DSD_SNPRINTF(r.token, sizeof r.token, "%s", opts->api_token);
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return r;
}

static void
api_env_clear(void) {
    (void)dsd_test_unsetenv("DSD_NEO_API_PORT");
    (void)dsd_test_unsetenv("DSD_NEO_API_BIND");
    (void)dsd_test_unsetenv("DSD_NEO_API_TOKEN");
    (void)dsd_test_unsetenv("DSD_NEO_API_TOKEN_FILE");
}

/* Write @p contents to a fresh temp file; returns 0 with its path in @p path. */
static int
api_token_file(char* path, size_t cap, const char* contents, size_t len) {
    const int fd = dsd_test_mkstemp(path, cap, "dsd_api_token");
    if (fd < 0) {
        return -1;
    }
    FILE* fp = dsd_test_fdopen(fd, "wb");
    if (!fp) {
        return -1;
    }
    const int ok = fwrite(contents, 1U, len, fp) == len;
    return (fclose(fp) == 0 && ok) ? 0 : -1;
}

static int
api_expect(const char* what, const api_parse_result* r, int rc, int port, const char* bind, const char* token) {
    if (r->rc != rc || (rc == DSD_PARSE_ERROR && r->exit_rc != 1)
        || (rc == DSD_PARSE_CONTINUE
            && (r->port != port || strcmp(r->bind, bind) != 0 || strcmp(r->token, token) != 0))) {
        DSD_FPRINTF(stderr, "%s: rc=%d exit_rc=%d port=%d bind='%s' token-set=%d\n", what, r->rc, r->exit_rc, r->port,
                    r->bind, r->token[0] != '\0');
        return 1;
    }
    return 0;
}

static int
test_api_options(void) {
    int test_rc = 0;
    api_env_clear();
    char a0[] = "dsd-neo";
    char api[] = "--api";
    char port9911[] = "9911";
    char port0[] = "0";
    char bad_port[] = "65536";
    char bind_opt[] = "--api-bind";
    char any[] = "0.0.0.0";
    char host[] = "localhost";
    char token_opt[] = "--api-token";
    char token_eq[] = "--api-token=s3cret";
    char file_opt[] = "--api-token-file";
    char missing[] = "/nonexistent/dsd-neo-api-token";

    {
        char* argv[] = {a0, api, port9911, NULL};
        api_parse_result r = api_parse(3, argv);
        test_rc |= api_expect("--api 9911", &r, DSD_PARSE_CONTINUE, 9911, "", "");
    }
    {
        char eq[] = "--api=9911";
        char* argv[] = {a0, eq, NULL};
        api_parse_result r = api_parse(2, argv);
        test_rc |= api_expect("--api=9911", &r, DSD_PARSE_CONTINUE, 9911, "", "");
    }
    {
        char* argv[] = {a0, api, bad_port, NULL};
        api_parse_result r = api_parse(3, argv);
        test_rc |= api_expect("--api 65536", &r, DSD_PARSE_ERROR, 0, "", "");
    }
    /* The environment fills in only what the CLI left out, and an explicit --api 0 wins over it. */
    (void)dsd_test_setenv("DSD_NEO_API_PORT", "7000", 1);
    {
        char* argv[] = {a0, NULL};
        api_parse_result r = api_parse(1, argv);
        test_rc |= api_expect("DSD_NEO_API_PORT", &r, DSD_PARSE_CONTINUE, 7000, "", "");
    }
    {
        char* argv[] = {a0, api, port0, NULL};
        api_parse_result r = api_parse(3, argv);
        test_rc |= api_expect("--api 0 over DSD_NEO_API_PORT", &r, DSD_PARSE_CONTINUE, 0, "", "");
    }
    (void)dsd_test_setenv("DSD_NEO_API_PORT", "70000", 1);
    {
        char* argv[] = {a0, NULL};
        api_parse_result r = api_parse(1, argv);
        test_rc |= api_expect("invalid DSD_NEO_API_PORT", &r, DSD_PARSE_ERROR, 0, "", "");
    }
    api_env_clear();

    /* Off loopback, a token is required. */
    {
        char* argv[] = {a0, api, port9911, bind_opt, any, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect("non-loopback bind without token", &r, DSD_PARSE_ERROR, 0, "", "");
    }
    {
        char* argv[] = {a0, api, port9911, bind_opt, any, token_eq, NULL};
        api_parse_result r = api_parse(6, argv);
        test_rc |= api_expect("non-loopback bind with token", &r, DSD_PARSE_CONTINUE, 9911, "0.0.0.0", "s3cret");
    }
    {
        char* argv[] = {a0, api, port9911, bind_opt, host, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect("non-numeric bind", &r, DSD_PARSE_ERROR, 0, "", "");
    }
    (void)dsd_test_setenv("DSD_NEO_API_BIND", "10.0.0.1", 1);
    {
        char* argv[] = {a0, api, port9911, NULL};
        api_parse_result r = api_parse(3, argv);
        test_rc |= api_expect("DSD_NEO_API_BIND without token", &r, DSD_PARSE_ERROR, 0, "", "");
    }
    (void)dsd_test_setenv("DSD_NEO_API_TOKEN", "envtoken", 1);
    {
        char* argv[] = {a0, api, port9911, NULL};
        api_parse_result r = api_parse(3, argv);
        test_rc |=
            api_expect("DSD_NEO_API_BIND with DSD_NEO_API_TOKEN", &r, DSD_PARSE_CONTINUE, 9911, "10.0.0.1", "envtoken");
    }
    {
        char* argv[] = {a0, api, port9911, token_opt, port9911, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect("--api-token over DSD_NEO_API_TOKEN", &r, DSD_PARSE_CONTINUE, 9911, "10.0.0.1", "9911");
    }
    api_env_clear();
    /* A token may start with '-': it is the option's value, never an option of its own (here, not -h for help). */
    {
        char dash_token[] = "-h";
        char* argv[] = {a0, api, port9911, token_opt, dash_token, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect("--api-token -h", &r, DSD_PARSE_CONTINUE, 9911, "", "-h");
    }
    api_env_clear();

    /* A token file that cannot give a token is an error, never a server without one. */
    {
        char* argv[] = {a0, api, port9911, file_opt, missing, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect("missing token file", &r, DSD_PARSE_ERROR, 0, "", "");
    }
    char path[1024];
    if (api_token_file(path, sizeof path, "file-token\r\n", 12U) != 0) {
        DSD_FPRINTF(stderr, "cannot create a token file\n");
        return 1;
    }
    {
        char* argv[] = {a0, api, port9911, file_opt, path, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect("token file", &r, DSD_PARSE_CONTINUE, 9911, "", "file-token");
    }
    (void)remove(path);

    static const struct {
        const char* what;
        const char* contents;
        size_t len;
    } k_bad_files[] = {
        {"empty token file", "", 0U},
        {"whitespace token file", " \n", 2U},
        {"two-line token file", "a\nb\n", 4U},
        {"token file with NUL", "ab\0cd", 5U},
    };

    for (size_t i = 0; i < sizeof k_bad_files / sizeof k_bad_files[0]; i++) {
        if (api_token_file(path, sizeof path, k_bad_files[i].contents, k_bad_files[i].len) != 0) {
            return 1;
        }
        char* argv[] = {a0, api, port9911, file_opt, path, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect(k_bad_files[i].what, &r, DSD_PARSE_ERROR, 0, "", "");
        (void)remove(path);
    }
    char long_token[300];
    DSD_MEMSET(long_token, 'x', sizeof long_token);
    if (api_token_file(path, sizeof path, long_token, 256U) != 0) {
        return 1;
    }
    {
        char* argv[] = {a0, api, port9911, file_opt, path, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect("256-byte token file", &r, DSD_PARSE_ERROR, 0, "", "");
    }
    (void)remove(path);
    long_token[256] = '\0';
    {
        char* argv[] = {a0, api, port9911, token_opt, long_token, NULL};
        api_parse_result r = api_parse(5, argv);
        test_rc |= api_expect("256-byte --api-token", &r, DSD_PARSE_ERROR, 0, "", "");
    }

    /* The bootstrap pre-scan steps over a token too: "--print-config" as a token is not the option. */
    {
        dsd_opts* bopts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* bstate = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!bopts || !bstate) {
            free(bopts);
            free(bstate);
            return 1;
        }
        initOpts(bopts);
        initState(bstate);
        (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
        (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
        char print_config[] = "--print-config";
        char* argv[] = {a0, api, port9911, token_opt, print_config, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        const int brc = dsd_runtime_bootstrap(5, argv, bopts, bstate, &argc_effective, &exit_rc);
        if (brc != DSD_BOOTSTRAP_CONTINUE || bopts->api_port != 9911
            || strcmp(bopts->api_token, "--print-config") != 0) {
            DSD_FPRINTF(stderr, "bootstrap with --api-token --print-config: rc=%d exit_rc=%d port=%d\n", brc, exit_rc,
                        bopts->api_port);
            test_rc = 1;
        }
        expect_parse_opened_no_output(bopts);
        freeState(bstate);
        free(bopts);
        free(bstate);
    }

    /* The fallbacks are read only when the API is on: a stale token file in the environment does not stop a run. */
    (void)dsd_test_setenv("DSD_NEO_API_TOKEN_FILE", missing, 1);
    {
        char* argv[] = {a0, NULL};
        api_parse_result r = api_parse(1, argv);
        test_rc |= api_expect("DSD_NEO_API_TOKEN_FILE with the API off", &r, DSD_PARSE_CONTINUE, 0, "", "");
    }
    {
        char* argv[] = {a0, api, port9911, NULL};
        api_parse_result r = api_parse(3, argv);
        test_rc |= api_expect("DSD_NEO_API_TOKEN_FILE missing", &r, DSD_PARSE_ERROR, 0, "", "");
    }

    /* A fallback longer than the room for it (4095 bytes) is refused as too long, never cut and opened as another
       path (#782), and the message says so without echoing the value. */
    {
        const size_t len = DSD_ENV_PATH_MAX;
        char* long_path = (char*)malloc(len + 1U);
        if (!long_path) {
            return 1;
        }
        DSD_MEMSET(long_path, 'a', len);
        long_path[len] = '\0';
        (void)dsd_test_setenv("DSD_NEO_API_TOKEN_FILE", long_path, 1);
        char* argv[] = {a0, api, port9911, NULL};
        dsd_test_capture_stderr cap;
        const int captured = dsd_test_capture_stderr_begin(&cap, "api_token_file_long") == 0;
        api_parse_result r = api_parse(3, argv);
        char err[512];
        err[0] = '\0';
        if (captured) {
            (void)dsd_test_capture_stderr_end(&cap);
            (void)dsd_test_capture_stderr_read(&cap, err, sizeof err);
        }
        test_rc |= api_expect("DSD_NEO_API_TOKEN_FILE too long", &r, DSD_PARSE_ERROR, 0, "", "");
        if (!captured || strstr(err, "DSD_NEO_API_TOKEN_FILE is too long (at most 4095 bytes)") == NULL
            || strstr(err, "aaaa") != NULL) {
            DSD_FPRINTF(stderr, "DSD_NEO_API_TOKEN_FILE too long: want the too-long refusal, got: %.200s\n", err);
            test_rc = 1;
        }
        free(long_path);
    }
    api_env_clear();
    return test_rc;
}

static int
test_rtl_udp_control_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--rtl-udp-control";
    char arg2[] = "9911";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (opts->rtl_udp_port != 9911) {
        DSD_FPRINTF(stderr, "expected rtl_udp_port=9911, got %d\n", opts->rtl_udp_port);
        test_rc = 1;
    }
    if (strcmp(opts->rtl_udp_bindaddr, "127.0.0.1") != 0) {
        DSD_FPRINTF(stderr, "expected default rtl_udp_bindaddr=127.0.0.1, got %s\n", opts->rtl_udp_bindaddr);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_rtl_udp_control_missing_port_returns_error(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--rtl-udp-control";
    char arg2[] = "--auto-ppm";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected parse error for missing --rtl-udp-control value, got rc=%d exit_rc=%d\n", rc,
                    exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (opts->rtl_auto_ppm != 0) {
        DSD_FPRINTF(stderr, "expected --auto-ppm not to be consumed on parse error\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_rtl_udp_control_bind_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--rtl-udp-control";
    char arg2[] = "9911";
    char arg3[] = "--rtl-udp-control-bind";
    char arg4[] = "0.0.0.0";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(5, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        test_rc = 1;
    } else if (opts->rtl_udp_port != 9911 || strcmp(opts->rtl_udp_bindaddr, "0.0.0.0") != 0) {
        DSD_FPRINTF(stderr, "expected rtl UDP control on 0.0.0.0:9911, got %s:%d\n", opts->rtl_udp_bindaddr,
                    opts->rtl_udp_port);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_rtl_udp_control_invalid_bind_returns_error(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--rtl-udp-control-bind";
    char arg2[] = "localhost";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected invalid --rtl-udp-control-bind error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_rtl_udp_control_rejects_malformed_numeric_binds(void) {
    const char* invalid_binds[] = {"999.1.1.1", "1.2.3.", "1.2.3"};
    int test_rc = 0;

    for (size_t i = 0; i < sizeof(invalid_binds) / sizeof(invalid_binds[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }

        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[] = "--rtl-udp-control-bind";
        char* argv[] = {arg0, arg1, (char*)invalid_binds[i], NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
            DSD_FPRINTF(stderr, "expected invalid bind %s to fail, got rc=%d exit_rc=%d\n", invalid_binds[i], rc,
                        exit_rc);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    return test_rc;
}

static int
test_rtl_udp_control_port_too_large_returns_error(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--rtl-udp-control=70000";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected invalid --rtl-udp-control port error, got rc=%d exit_rc=%d\n", rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_rtl_udp_control_bind_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--rtl-udp-control-bind");
}

static int
test_dmr_baofeng_pc5_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-baofeng-pc5";
    char arg2[] = "0123456789ABCDEFFEDCBA9876543210";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->baofeng_ap != 1) {
        DSD_FPRINTF(stderr, "expected baofeng_ap=1, got %d\n", state->baofeng_ap);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_dmr_baofeng_pc5_256_long_option_uses_ascii_hex_key(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-baofeng-pc5";
    char arg2[] = "000102030405060708090A0B0C0D0E0F101112131415161718191A1B1C1D1E1F";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->baofeng_ap != 1) {
        DSD_FPRINTF(stderr, "expected baofeng_ap=1, got %d\n", state->baofeng_ap);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    static const char expected[] = "1011101110110010100111001011000101011000011001111";
    char frame[49];
    for (int i = 0; i < 49; i++) {
        frame[i] = (char)((i * 7 + 1) & 1);
    }
    if (baofeng_pc5_apply_frame49(state, frame) != 1) {
        DSD_FPRINTF(stderr, "expected 64-hex PC5 input to enable voice-frame application\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    for (int i = 0; i < 49; i++) {
        if ((frame[i] & 1) != (expected[i] - '0')) {
            DSD_FPRINTF(stderr, "expected 64-hex PC5 input to use ASCII hex OTA schedule (bit %d)\n", i);
            freeState(state);
            free(opts);
            free(state);
            return 1;
        }
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_dmr_csi_ee72_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-csi-ee72";
    char arg2[] = "11 22 33 44 55 66 77 88 99";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    const uint8_t expected[9] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99};
    if (state->csi_ee != 1 || memcmp(state->csi_ee_key, expected, sizeof(expected)) != 0) {
        DSD_FPRINTF(stderr, "expected csi_ee=1 and parsed key bytes to match\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_dmr_vertex_ks_csv_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char csv_path[1024];
    if (test_create_temp_vertex_ks_csv(csv_path, sizeof csv_path, 0) != 0) {
        freeState(state);
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "failed to create temp vertex csv\n");
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-vertex-ks-csv";
    char* argv[] = {arg0, arg1, csv_path, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->vertex_ks_count != 1) {
        DSD_FPRINTF(stderr, "expected vertex_ks_count=1, got %d\n", state->vertex_ks_count);
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->vertex_ks_key[0] != 0x1234567891ULL || state->vertex_ks_mod[0] != 8
        || state->vertex_ks_frame_mode[0] != 1 || state->vertex_ks_frame_off[0] != 2
        || state->vertex_ks_frame_step[0] != 3) {
        DSD_FPRINTF(stderr, "unexpected parsed vertex mapping fields\n");
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)remove(csv_path);
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_dmr_vertex_ks_csv_long_option_rejects_malformed_csv(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char csv_path[1024];
    if (test_create_temp_vertex_ks_csv(csv_path, sizeof csv_path, 1) != 0) {
        freeState(state);
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "failed to create malformed temp vertex csv\n");
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-vertex-ks-csv";
    char* argv[] = {arg0, arg1, csv_path, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected parse error for malformed Vertex KS CSV, got rc=%d exit_rc=%d\n", rc, exit_rc);
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->vertex_ks_count != 0) {
        DSD_FPRINTF(stderr, "expected vertex_ks_count=0 on malformed CSV, got %d\n", state->vertex_ks_count);
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)remove(csv_path);
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_create_temp_tg_key_csv(char* out_path, size_t out_path_size, int malformed) {
    if (!out_path || out_path_size == 0) {
        return -1;
    }

    char tmpl[1024];
    DSD_SNPRINTF(tmpl, sizeof tmpl, "%s", "dsdneo_tg_key_XXXXXX");

    int fd = dsd_mkstemp(tmpl);
    if (fd < 0) {
        return -1;
    }
    (void)dsd_close(fd);

    if (DSD_SNPRINTF(out_path, out_path_size, "%s.csv", tmpl) >= (int)out_path_size) {
        (void)remove(tmpl);
        return -1;
    }

    if (rename(tmpl, out_path) != 0) {
        (void)remove(tmpl);
        return -1;
    }

    FILE* fp = dsd_fopen_private(out_path, "w");
    if (!fp) {
        (void)remove(out_path);
        return -1;
    }

    if (malformed) {
        fputs("tg (dec),keyid (hex)\n"
              "123,100\n",
              fp);
    } else {
        fputs("tg (dec),keyid (hex)\n"
              "123,7B\n",
              fp);
    }

    fclose(fp);
    return 0;
}

static int
test_dmr_tg_key_csv_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char csv_path[1024];
    if (test_create_temp_tg_key_csv(csv_path, sizeof csv_path, 0) != 0) {
        freeState(state);
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "failed to create temp tg key csv\n");
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-tg-key-csv";
    char* argv[] = {arg0, arg1, csv_path, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->dmr_tg_key_map_count != 1 || state->dmr_tg_key_map_tg[0] != 123U
        || state->dmr_tg_key_map_kid[0] != 0x7B) {
        DSD_FPRINTF(stderr, "unexpected parsed tg key mapping fields (count=%d)\n", state->dmr_tg_key_map_count);
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)remove(csv_path);
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_dmr_tg_key_csv_long_option_rejects_malformed_csv(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char csv_path[1024];
    if (test_create_temp_tg_key_csv(csv_path, sizeof csv_path, 1) != 0) {
        freeState(state);
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "failed to create malformed temp tg key csv\n");
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-tg-key-csv";
    char* argv[] = {arg0, arg1, csv_path, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected parse error for malformed TG key CSV, got rc=%d exit_rc=%d\n", rc, exit_rc);
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->dmr_tg_key_map_count != 0) {
        DSD_FPRINTF(stderr, "expected dmr_tg_key_map_count=0 on malformed CSV, got %d\n", state->dmr_tg_key_map_count);
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)remove(csv_path);
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_dmr_force_algid_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-force-algid";
    char arg2[] = "0x24";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }
    if (state->M != 0x24) {
        DSD_FPRINTF(stderr, "expected forced ALGID 0x24, got 0x%02X\n", state->M);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_dmr_force_algid_long_option_rejects_invalid_value(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-force-algid=123";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected parse error for invalid forced ALGID, got rc=%d exit_rc=%d\n", rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_m17_signature_public_key_long_option_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--m17-signature-public-key";
    char arg2[] = "0x253DD9CE177042A6056F069C096A68F9937E5EC82F76F49BDCB78EE10B691373A "
                  "48911B59C269EAA33BC428FE598CE87ADD4ED6D1B4E0EFAFB2558456DFC35DE";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    static const uint8_t expected[DSD_ECDSA_P256_PUBLIC_KEY_BYTES] = {
        0x25U, 0x3DU, 0xD9U, 0xCEU, 0x17U, 0x70U, 0x42U, 0xA6U, 0x05U, 0x6FU, 0x06U, 0x9CU, 0x09U, 0x6AU, 0x68U, 0xF9U,
        0x93U, 0x7EU, 0x5EU, 0xC8U, 0x2FU, 0x76U, 0xF4U, 0x9BU, 0xDCU, 0xB7U, 0x8EU, 0xE1U, 0x0BU, 0x69U, 0x13U, 0x73U,
        0xA4U, 0x89U, 0x11U, 0xB5U, 0x9CU, 0x26U, 0x9EU, 0xAAU, 0x33U, 0xBCU, 0x42U, 0x8FU, 0xE5U, 0x98U, 0xCEU, 0x87U,
        0xADU, 0xD4U, 0xEDU, 0x6DU, 0x1BU, 0x4EU, 0x0EU, 0xFAU, 0xFBU, 0x25U, 0x58U, 0x45U, 0x6DU, 0xFCU, 0x35U, 0xDEU,
    };
    if (state->m17_signature_public_key_loaded != 1U
        || memcmp(state->m17_signature_public_key, expected, sizeof(expected)) != 0) {
        DSD_FPRINTF(stderr, "expected parsed M17 signature public key bytes to match\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_m17_signature_public_key_accepts_lowercase_spaced_hex(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--m17-signature-public-key";
    char arg2[] = "  0x253dd9ce177042a6056f069c096a68f9937e5ec82f76f49bdcb78ee10b691373a\n"
                  "48911b59c269eaa33bc428fe598ce87add4ed6d1b4e0efafb2558456dfc35de";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    static const uint8_t expected[DSD_ECDSA_P256_PUBLIC_KEY_BYTES] = {
        0x25U, 0x3DU, 0xD9U, 0xCEU, 0x17U, 0x70U, 0x42U, 0xA6U, 0x05U, 0x6FU, 0x06U, 0x9CU, 0x09U, 0x6AU, 0x68U, 0xF9U,
        0x93U, 0x7EU, 0x5EU, 0xC8U, 0x2FU, 0x76U, 0xF4U, 0x9BU, 0xDCU, 0xB7U, 0x8EU, 0xE1U, 0x0BU, 0x69U, 0x13U, 0x73U,
        0xA4U, 0x89U, 0x11U, 0xB5U, 0x9CU, 0x26U, 0x9EU, 0xAAU, 0x33U, 0xBCU, 0x42U, 0x8FU, 0xE5U, 0x98U, 0xCEU, 0x87U,
        0xADU, 0xD4U, 0xEDU, 0x6DU, 0x1BU, 0x4EU, 0x0EU, 0xFAU, 0xFBU, 0x25U, 0x58U, 0x45U, 0x6DU, 0xFCU, 0x35U, 0xDEU,
    };
    if (state->m17_signature_public_key_loaded != 1U
        || memcmp(state->m17_signature_public_key, expected, sizeof(expected)) != 0) {
        DSD_FPRINTF(stderr, "expected lowercase spaced M17 signature public key bytes to match\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_m17_signature_public_key_long_option_rejects_invalid_value(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--m17-signature-public-key=1234";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1 || state->m17_signature_public_key_loaded != 0U) {
        DSD_FPRINTF(stderr, "expected parse error for invalid M17 signature public key, got rc=%d exit_rc=%d\n", rc,
                    exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_m17_signature_public_key_missing_value_returns_error(void) {
    return test_missing_required_long_option_value_returns_error("--m17-signature-public-key");
}

static int
test_dmr_baofeng_pc5_long_option_rejects_invalid_key(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--dmr-baofeng-pc5";
    char arg2[] = "1234";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "expected parse error for invalid PC5 key, got rc=%d exit_rc=%d\n", rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return 0;
}

static int
test_f_auto_preset_applies_cli_profile(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-fa";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (!(opts->frame_dstar && opts->frame_x2tdma && opts->frame_p25p1 && opts->frame_p25p2 && opts->frame_nxdn48
          && opts->frame_nxdn96 && opts->frame_dmr && opts->frame_dpmr && opts->frame_provoice && opts->frame_ysf
          && opts->frame_m17)) {
        DSD_FPRINTF(stderr, "expected -fa to enable all digital frame types\n");
        test_rc = 1;
    }
    if (opts->pulse_digi_out_channels != 2 || opts->dmr_stereo != 1) {
        DSD_FPRINTF(stderr, "unexpected -fa audio settings channels=%d stereo=%d\n", opts->pulse_digi_out_channels,
                    opts->dmr_stereo);
        test_rc = 1;
    }
    if (strcmp(opts->output_name, "AUTO") != 0) {
        DSD_FPRINTF(stderr, "expected output_name=AUTO, got %s\n", opts->output_name);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_f_ysf_preset_applies_cli_profile(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-fy";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (!(opts->frame_ysf == 1 && opts->frame_dstar == 0 && opts->frame_dmr == 0 && opts->frame_p25p1 == 0
          && opts->frame_p25p2 == 0)) {
        DSD_FPRINTF(stderr, "unexpected -fy frame flags\n");
        test_rc = 1;
    }
    if (opts->pulse_digi_out_channels != 1 || opts->dmr_stereo != 0 || state->dmr_stereo != 0) {
        DSD_FPRINTF(stderr, "unexpected -fy audio settings channels=%d stereo=%d state_stereo=%d\n",
                    opts->pulse_digi_out_channels, opts->dmr_stereo, state->dmr_stereo);
        test_rc = 1;
    }
    if (strcmp(opts->output_name, "YSF") != 0) {
        DSD_FPRINTF(stderr, "expected output_name=YSF, got %s\n", opts->output_name);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_f_dpmr_and_m17_presets_match_documented_letters(void) {
    static const struct {
        const char* arg;
        int expect_dpmr;
        int expect_m17;
        const char* output_name;
    } cases[] = {{"-fm", 1, 0, "dPMR"}, {"-fz", 0, 1, "M17"}};

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }

        initOpts(opts);
        initState(state);
        char arg0[] = "dsd-neo";
        char arg1[4] = {0};
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", cases[i].arg);
        char* argv[] = {arg0, arg1, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);

        if (rc != DSD_PARSE_CONTINUE || opts->frame_dpmr != cases[i].expect_dpmr
            || opts->frame_m17 != cases[i].expect_m17 || strcmp(opts->output_name, cases[i].output_name) != 0) {
            DSD_FPRINTF(stderr, "unexpected %s preset rc=%d dpmr=%d m17=%d output=%s\n", cases[i].arg, rc,
                        opts->frame_dpmr, opts->frame_m17, opts->output_name);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/*
 * The session predicates EDACS- and M17-only behaviour keys on, from the CLI as an operator writes it: every
 * EDACS/ProVoice preset, -fp (which selects no addressing) included, and -fh -fa (Auto keeps the addressing -fh
 * selected) are EDACS sessions; plain -fa and the default set are not, though -fa enables ProVoice; -fz alone is an
 * M17-only session, -fa (which enables M17 beside every other decoder) is not.
 */
static int
test_f_session_predicates_follow_the_cli(void) {
    static const struct {
        const char* args[3];
        int edacs;
        int m17_only;
    } cases[] = {
        {{"-fa", NULL, NULL}, 0, 0},  {{"-fh", NULL, NULL}, 1, 0}, {{"-fH", NULL, NULL}, 1, 0},
        {{"-fe", NULL, NULL}, 1, 0},  {{"-fE", NULL, NULL}, 1, 0}, {{"-fp", NULL, NULL}, 1, 0},
        {{"-fh", "-fa", NULL}, 1, 0}, {{"-fz", NULL, NULL}, 0, 1}, {{"-fi", NULL, NULL}, 0, 0},
        {{"-fs", NULL, NULL}, 0, 0},  {{NULL, NULL, NULL}, 0, 0},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);
        char arg0[] = "dsd-neo";
        char argbuf[2][8] = {{0}};
        char* argv[4] = {arg0, NULL, NULL, NULL};
        int argc = 1;
        for (int a = 0; a < 2 && cases[i].args[a]; a++) {
            DSD_SNPRINTF(argbuf[a], sizeof argbuf[a], "%s", cases[i].args[a]);
            argv[argc++] = argbuf[a];
        }
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
        const char* label = cases[i].args[0] ? cases[i].args[0] : "(no -f)";
        if (rc != DSD_PARSE_CONTINUE || dsd_edacs_session(opts, state) != cases[i].edacs
            || dsd_m17_only_session(opts) != cases[i].m17_only) {
            DSD_FPRINTF(stderr, "%s%s%s: rc=%d edacs session %d (want %d), m17-only %d (want %d), ea_mode %d\n", label,
                        cases[i].args[1] ? " " : "", cases[i].args[1] ? cases[i].args[1] : "", rc,
                        dsd_edacs_session(opts, state), cases[i].edacs, dsd_m17_only_session(opts), cases[i].m17_only,
                        state->ea_mode);
            test_rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_f_edacs_presets_match_reference_modes(void) {
    static const struct {
        const char* arg;
        int ea_mode;
        unsigned short esk_mask;
        int a_bits;
        int f_bits;
        int s_bits;
    } cases[] = {
        {"-fh", 0, 0x00, 4, 4, 3},    {"-fH", 0, 0xA0, 4, 4, 3},    {"-fe", 1, 0x00, 4, 4, 3},
        {"-fE", 1, 0xA0, 4, 4, 3},    {"-fh344", 0, 0x00, 3, 4, 4}, {"-fH434", 0, 0xA0, 4, 3, 4},
        {"-fH999", 0, 0xA0, 4, 4, 3}, {"-fe344", 1, 0x00, 4, 4, 3}, {"-fE434", 1, 0xA0, 4, 4, 3},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }

        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[16] = {0};
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", cases[i].arg);
        char* argv[] = {arg0, arg1, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE) {
            DSD_FPRINTF(stderr, "expected %s rc=%d, got %d (exit_rc=%d)\n", cases[i].arg, DSD_PARSE_CONTINUE, rc,
                        exit_rc);
            test_rc = 1;
        }

        if (opts->frame_provoice != 1 || opts->frame_dmr != 0 || opts->frame_p25p1 != 0 || opts->frame_p25p2 != 0) {
            DSD_FPRINTF(stderr, "unexpected %s frame flags provoice=%d dmr=%d p25p1=%d p25p2=%d\n", cases[i].arg,
                        opts->frame_provoice, opts->frame_dmr, opts->frame_p25p1, opts->frame_p25p2);
            test_rc = 1;
        }
        if (state->ea_mode != cases[i].ea_mode || state->esk_mask != cases[i].esk_mask) {
            DSD_FPRINTF(stderr, "unexpected %s EDACS mode ea=%d esk=0x%X\n", cases[i].arg, state->ea_mode,
                        state->esk_mask);
            test_rc = 1;
        }
        if (state->edacs_a_bits != cases[i].a_bits || state->edacs_f_bits != cases[i].f_bits
            || state->edacs_s_bits != cases[i].s_bits) {
            DSD_FPRINTF(stderr, "unexpected %s AFS bits %d:%d:%d\n", cases[i].arg, state->edacs_a_bits,
                        state->edacs_f_bits, state->edacs_s_bits);
            test_rc = 1;
        }
        if (opts->pulse_digi_rate_out != 8000 || opts->pulse_digi_out_channels != 1 || opts->mod_gfsk != 1
            || state->rf_mod != 2 || strcmp(opts->output_name, "EDACS/PV") != 0) {
            DSD_FPRINTF(stderr, "unexpected %s EDACS profile rate=%d channels=%d gfsk=%d rf_mod=%d output=%s\n",
                        cases[i].arg, opts->pulse_digi_rate_out, opts->pulse_digi_out_channels, opts->mod_gfsk,
                        state->rf_mod, opts->output_name);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    return test_rc;
}

/* Parse @p a then @p b (b may be NULL) into fresh opts/state; returns DSD_PARSE_CONTINUE or the parse rc. */
static int
parse_f_pair(const char* a, const char* b, dsd_opts* opts, dsd_state* state) {
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char argbuf[2][16] = {{0}};
    char* argv[4] = {arg0, NULL, NULL, NULL};
    int argc = 1;
    DSD_SNPRINTF(argbuf[0], sizeof argbuf[0], "%s", a);
    argv[argc++] = argbuf[0];
    if (b) {
        DSD_SNPRINTF(argbuf[1], sizeof argbuf[1], "%s", b);
        argv[argc++] = argbuf[1];
    }
    int argc_effective = 0;
    int exit_rc = -1;
    return dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
}

/*
 * Discussion #717. A later -f selector replaces an earlier one (docs/cli.md "-fT -fp decodes ProVoice alone"),
 * and -fp selects no EDACS addressing mode (docs/cli.md "ProVoice alone (-fp) is an EDACS session without an
 * addressing mode"; dsd_edacs_session()). So `-fE -fp` and `-fh -fp` must leave the session as `-fp` alone does:
 * ea_mode -1 and no ESK mask.
 */
static int
test_f_provoice_after_edacs_selects_no_addressing(void) {
    static const char* const earlier[] = {"-fE", "-fh", "-fe", "-fH"};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof(earlier) / sizeof(earlier[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        const int rc = parse_f_pair(earlier[i], "-fp", opts, state);
        if (rc != DSD_PARSE_CONTINUE || state->ea_mode != -1 || state->esk_mask != 0) {
            DSD_FPRINTF(stderr,
                        "FAIL #717: %s -fp: rc=%d ea_mode=%d esk_mask=0x%X (want ea_mode=-1 esk_mask=0x0, as -fp)\n",
                        earlier[i], rc, state->ea_mode, (unsigned)state->esk_mask);
            test_rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* Parse @p selector, autosave the session to a temp file, load it and apply it to fresh opts/state. Returns 0 when
   the round trip ran; the reloaded state is left in @p opts / @p state (freeState() is the caller's). */
static int
edacs_autosave_round_trip(const char* selector, dsd_opts* opts, dsd_state* state, dsdneoUserConfig* saved,
                          dsdneoUserConfig* loaded, int* parsed_ea_mode, unsigned* parsed_esk) {
    if (parse_f_pair(selector, NULL, opts, state) != DSD_PARSE_CONTINUE) {
        freeState(state);
        return 1;
    }
    *parsed_ea_mode = state->ea_mode;
    *parsed_esk = state->esk_mask;
    dsd_snapshot_opts_to_user_config(opts, state, saved);
    freeState(state);
    char path[DSD_TEST_PATH_MAX] = {0};
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsd_717_edacs_autosave");
    if (fd < 0) {
        return 1;
    }
    (void)dsd_close(fd);
    const int io_rc = (dsd_user_config_save_atomic(path, saved) != 0 || dsd_user_config_load(path, loaded) != 0);
    (void)remove(path);
    if (io_rc) {
        return 1;
    }
    initOpts(opts);
    initState(state);
    dsd_apply_user_config_to_opts(loaded, opts, state);
    return 0;
}

/*
 * Discussion #717. Every EDACS/ProVoice selector autosaves as decode = "edacs_pv", whose preset selects
 * standard addressing, so the addressing mode must be saved beside it and come back: a -fp session (ea_mode -1, no
 * addressing mode) must not reload as -fh, and -fh/-fH/-fe/-fE must keep theirs. The tri-state
 * [mode] edacs_addressing key carries it.
 */
static int
test_f_edacs_autosave_reloads_its_addressing(void) {
    static const struct {
        const char* selector;
        int ea_mode;
        unsigned esk;
        dsdneoUserEdacsAddressing addressing;
    } cases[] = {
        {"-fp", -1, 0U, DSDCFG_EDACS_ADDRESSING_NONE},       {"-fh", 0, 0U, DSDCFG_EDACS_ADDRESSING_STANDARD},
        {"-fH", 0, 0xA0U, DSDCFG_EDACS_ADDRESSING_STANDARD}, {"-fe", 1, 0U, DSDCFG_EDACS_ADDRESSING_EXTENDED},
        {"-fE", 1, 0xA0U, DSDCFG_EDACS_ADDRESSING_EXTENDED},
    };

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    dsdneoUserConfig* saved = (dsdneoUserConfig*)calloc(1, sizeof(dsdneoUserConfig));
    dsdneoUserConfig* loaded = (dsdneoUserConfig*)calloc(1, sizeof(dsdneoUserConfig));
    int test_rc = 0;
    if (!opts || !state || !saved || !loaded) {
        DSD_FPRINTF(stderr, "out of memory\n");
        test_rc = 1;
    }
    for (size_t i = 0; test_rc == 0 && i < sizeof(cases) / sizeof(cases[0]); i++) {
        int parsed_ea = 99;
        unsigned parsed_esk = 0U;
        DSD_MEMSET(saved, 0, sizeof *saved);
        DSD_MEMSET(loaded, 0, sizeof *loaded);
        if (edacs_autosave_round_trip(cases[i].selector, opts, state, saved, loaded, &parsed_ea, &parsed_esk) != 0) {
            DSD_FPRINTF(stderr, "FAIL #717: %s autosave round trip did not parse/save/load\n", cases[i].selector);
            test_rc = 1;
            break;
        }
        if (parsed_ea != cases[i].ea_mode || parsed_esk != cases[i].esk || loaded->decode_mode != DSDCFG_MODE_EDACS_PV
            || loaded->edacs_addressing != cases[i].addressing || state->ea_mode != cases[i].ea_mode
            || state->esk_mask != cases[i].esk || opts->frame_provoice != 1) {
            DSD_FPRINTF(stderr,
                        "FAIL #717: %s (parsed ea_mode=%d esk=0x%X) autosaved decode_mode=%d edacs_addressing=%d and "
                        "reloaded with ea_mode=%d esk_mask=0x%X frame_provoice=%d (want ea_mode=%d esk=0x%X)\n",
                        cases[i].selector, parsed_ea, parsed_esk, (int)loaded->decode_mode,
                        (int)loaded->edacs_addressing, state->ea_mode, (unsigned)state->esk_mask, opts->frame_provoice,
                        cases[i].ea_mode, cases[i].esk);
            test_rc = 1;
        }
        freeState(state);
    }
    free(loaded);
    free(saved);
    free(opts);
    free(state);
    return test_rc;
}

/*
 * -fA followed by a selector the preset helper never sees.
 *
 * The EDACS/ProVoice and M17 selectors are handled by the `-f` case's own chain and
 * never reach dsd_apply_decode_mode_preset(), so leaving analog-monitor mode is
 * theirs to do. Left set, opts->analog_only pins the RTL front end to
 * DSD_DEMOD_OUTPUT_AUDIO_MONITOR (rtl_demod_config.cpp) and suppresses the digital
 * output stream (dsd_audio.c), so the selector names a protocol that then never
 * decodes.
 */
static int
test_f_manual_selectors_leave_analog_monitor(void) {
    static const char* const selectors[] = {"-fp", "-fh", "-fH", "-fe", "-fE", "-fZ", "-fB", "-fP", "-fU"};

    int test_rc = 0;
    for (size_t i = 0; i < sizeof(selectors) / sizeof(selectors[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }

        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[] = "-fA";
        char arg2[16] = {0};
        DSD_SNPRINTF(arg2, sizeof arg2, "%s", selectors[i]);
        char* argv[] = {arg0, arg1, arg2, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE) {
            DSD_FPRINTF(stderr, "expected -fA %s rc=%d, got %d (exit_rc=%d)\n", selectors[i], DSD_PARSE_CONTINUE, rc,
                        exit_rc);
            test_rc = 1;
        }
        if (opts->analog_only != 0 || opts->monitor_input_audio != 0) {
            DSD_FPRINTF(stderr, "-fA %s left analog monitor on (analog_only=%d monitor_input_audio=%d)\n", selectors[i],
                        opts->analog_only, opts->monitor_input_audio);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    /* An -f selector no branch handles is refused (issue #794) and changes nothing at all. */
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[] = "-fA";
    char arg2[] = "-fQ";
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    char err[1024];
    const int parsed = parse_args_capture_stderr(3, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
    if (parsed != DSD_PARSE_ERROR || exit_rc != 1 || !strstr(err, "-fQ is not a decode mode")) {
        DSD_FPRINTF(stderr, "-fA -fQ: rc=%d exit_rc=%d\n%s\n", parsed, exit_rc, err);
        test_rc = 1;
    }
    if (opts->analog_only != 1 || opts->monitor_input_audio != 1) {
        DSD_FPRINTF(stderr, "an unrecognized -f selector half-left analog monitor (analog_only=%d monitor=%d)\n",
                    opts->analog_only, opts->monitor_input_audio);
        test_rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);

    return test_rc;
}

/* AM (issue #524): parse @p args (NULL-terminated, program name first) into freshly initialised options, with the
 * options first put on the AM preset when @p config_am says a loaded config chose it. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int rc;
    int exit_rc;
    char err[4096];
} am_cli_run;

static int
am_cli_parse(const char* const* args, int config_am, am_cli_run* run) {
    DSD_MEMSET(run, 0, sizeof(*run));
    run->opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    run->state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!run->opts || !run->state) {
        free(run->opts);
        free(run->state);
        return -1;
    }
    initOpts(run->opts);
    initState(run->state);
    if (config_am) {
        (void)dsd_apply_decode_mode_preset(DSDCFG_MODE_AM, DSD_DECODE_PRESET_PROFILE_CONFIG, run->opts, run->state);
        run->state->config_autosave_enabled = 1;
    }
    static char storage[8][96];
    char* argv[9] = {NULL};
    int argc = 0;
    for (; argc < 8 && args[argc] != NULL; argc++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[argc]);
        argv[argc] = storage[argc];
    }
    int argc_effective = 0;
    run->exit_rc = -1;
    run->rc = parse_args_capture_stderr(argc, argv, run->opts, run->state, &argc_effective, &run->exit_rc, run->err,
                                        sizeof run->err);
    return 0;
}

static void
am_cli_free(am_cli_run* run) {
    freeState(run->state);
    free(run->opts);
    free(run->state);
}

/* Issue #743 B15: -U takes a rigctl port from 1 to 65535, or 0 for the default 4532, and refuses anything else with
   a message naming the option; 105660 used to be narrowed to 16 bits and connect to 40124. */
static int
test_rigctl_port_range(void) {
    int test_rc = 0;
    static const char* const refused[] = {"105660", "65536", "-1", "-4532"};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        const char* const args[] = {"dsd-neo", "-U", refused[i], NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        /* the value is quoted only when it does not start with '-' (issue #1037: it could be a swallowed option) */
        const int quoted = strstr(run.err, refused[i]) != NULL;
        if (run.rc != DSD_PARSE_ERROR || run.exit_rc != 1 || !strstr(run.err, "-U") || quoted != (refused[i][0] != '-')
            || !strstr(run.err, "65535")) {
            DSD_FPRINTF(stderr, "-U %s: rc=%d exit_rc=%d\n%s\n", refused[i], run.rc, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }

    static const struct {
        const char* value;
        int port;
    } accepted[] = {{"0", 4532}, {"1", 1}, {"4532", 4532}, {"65535", 65535}};

    for (size_t i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        const char* const args[] = {"dsd-neo", "-U", accepted[i].value, NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_CONTINUE || run.opts->use_rigctl != 1 || run.opts->rigctlportno != accepted[i].port) {
            DSD_FPRINTF(stderr, "-U %s: rc=%d port=%d\n%s\n", accepted[i].value, run.rc, run.opts->rigctlportno,
                        run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* -I holds a talkgroup or radio ID from 1 to 16777215 (24 bits), or 0 for no hold, and refuses anything else with a
   message naming the option. The value used to be stored from a long into the uint32 hold: -1 held 4294967295, and a
   value past 32 bits wrapped on LP64 (4294967296 held nothing, 4294967297 held 1). */
static int
test_tg_hold_range(void) {
    int test_rc = 0;
    static const char* const refused[] = {"-1",         "16777216", "4294967295", "4294967296",
                                          "4294967297", "12x",      "",           "99999999999999999999999"};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        const char* const args[] = {"dsd-neo", "-I", refused[i], NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_ERROR || run.exit_rc != 1 || !strstr(run.err, "-I") || run.state->tg_hold != 0U) {
            DSD_FPRINTF(stderr, "-I '%s': rc=%d exit_rc=%d hold=%u\n%s\n", refused[i], run.rc, run.exit_rc,
                        (unsigned)run.state->tg_hold, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }

    static const struct {
        const char* value;
        uint32_t hold;
    } accepted[] = {{"0", 0U}, {"1", 1U}, {"65535", 65535U}, {"16777215", 16777215U}};

    for (size_t i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        const char* const args[] = {"dsd-neo", "-I", accepted[i].value, NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_CONTINUE || run.state->tg_hold != accepted[i].hold) {
            DSD_FPRINTF(stderr, "-I %s: rc=%d hold=%u\n%s\n", accepted[i].value, run.rc, (unsigned)run.state->tg_hold,
                        run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }

    /* A later -I 0 clears a hold an earlier -I set: zero is stored, not only accepted. */
    {
        const char* const args[] = {"dsd-neo", "-I", "123", "-I", "0", NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_CONTINUE || run.state->tg_hold != 0U) {
            DSD_FPRINTF(stderr, "-I 123 -I 0: rc=%d hold=%u\n%s\n", run.rc, (unsigned)run.state->tg_hold, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* -fM is the AM preset on every IQ radio input: the analog monitor with the AM detector. */
static int
test_f_am_preset_on_iq_inputs(void) {
    static const char* const inputs[] = {"rtl:0:851.375M", "rtltcp:127.0.0.1:1234", "soapy:driver=rtlsdr", "rtl"};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        const char* const args[] = {"dsd-neo", "-fM", "-i", inputs[i], NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_CONTINUE || run.opts->analog_only != 1 || run.opts->monitor_input_audio != 1
            || run.opts->analog_demod != DSD_ANALOG_DEMOD_AM
            || dsd_infer_decode_mode_preset(run.opts) != DSDCFG_MODE_AM) {
            DSD_FPRINTF(stderr, "-fM -i %s: rc=%d analog_only=%d kind=%d\n%s\n", inputs[i], run.rc,
                        run.opts->analog_only, run.opts->analog_demod, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* PCM inputs arrive already demodulated: -fM on one stops with the reason and the -fA alternative. */
static int
test_f_am_refused_on_pcm_input(void) {
    static const char* const inputs[] = {NULL, "pulse", "tcp:127.0.0.1:7355", "udp:127.0.0.1:7355", "capture.wav", "-"};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        const char* const with_input[] = {"dsd-neo", "-fM", "-i", inputs[i], NULL};
        const char* const default_input[] = {"dsd-neo", "-fM", NULL};
        am_cli_run run;
        if (am_cli_parse(inputs[i] ? with_input : default_input, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_ERROR || run.exit_rc != 1
            || !strstr(run.err, "AM demodulation needs an I/Q radio input; monitor externally demodulated AM audio "
                                "with -fA")) {
            DSD_FPRINTF(stderr, "-fM on %s: rc=%d exit_rc=%d\n%s\n", inputs[i] ? inputs[i] : "(default input)", run.rc,
                        run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* TETRA's pi/4-DQPSK symbols come from an I/Q radio input's CQPSK demodulator, or from a symbol capture of them:
 * -fT on an I/Q input or a .bin, .raw or .sym capture selects TETRA, and on a PCM input it stops with the reason, as -fM
 * does. A loaded config's decode = tetra on a PCM input keeps the mode and says that nothing will decode. */
static int
test_f_tetra_needs_iq_or_symbols(void) {
    static const char* const runs[] = {
        "rtl:0:420.1M:22:0:72", "rtltcp:127.0.0.1:1234", "soapy:driver=rtlsdr", "airspy",     "airspy:851M",
        "airspy:851M:72",       "capture.bin",           "capture.raw",         "capture.sym"};
    static const char* const refused[] = {NULL,          "pulse", "tcp:127.0.0.1:7355", "udp:127.0.0.1:7355",
                                          "capture.wav", "-"};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof runs / sizeof runs[0]; i++) {
        const char* const args[] = {"dsd-neo", "-fT", "-i", runs[i], NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        /* -fT takes the 72 kHz DSP bandwidth TETRA runs at, as -fe takes 24; a spec's bandwidth field applies later,
           when the input opens. An Airspy's spec is read here, and runs 72 kHz too (issue #806: the live rate step
           lands its capture rate on it), with no word about the bandwidth (BUG-3: it fell back to 48 kHz, warning
           that a 72 kHz the user never set was unsupported). */
        if (run.rc != DSD_PARSE_CONTINUE || run.opts->frame_tetra != 1
            || dsd_infer_decode_mode_preset(run.opts) != DSDCFG_MODE_TETRA || run.opts->rtl_dsp_bw_khz != 72
            || strstr(run.err, "unsupported") != NULL) {
            DSD_FPRINTF(stderr, "-fT -i %s: rc=%d frame_tetra=%d bw=%d\n%s\n", runs[i], run.rc, run.opts->frame_tetra,
                        run.opts->rtl_dsp_bw_khz, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        const char* const with_input[] = {"dsd-neo", "-fT", "-i", refused[i], NULL};
        const char* const default_input[] = {"dsd-neo", "-fT", NULL};
        am_cli_run run;
        if (am_cli_parse(refused[i] ? with_input : default_input, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_ERROR || run.exit_rc != 1
            || !strstr(run.err,
                       "-fT: TETRA needs an I/Q radio input or a symbol capture: its pi/4-DQPSK symbols cannot "
                       "be read from demodulated audio")) {
            DSD_FPRINTF(stderr, "-fT on %s: rc=%d exit_rc=%d\n%s\n", refused[i] ? refused[i] : "(default input)",
                        run.rc, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }

    /* The config's preset, with no -f on the command line: kept, with a warning. */
    const char* const config_args[] = {"dsd-neo", "-i", "tcp:127.0.0.1:7355", NULL};
    am_cli_run run;
    DSD_MEMSET(&run, 0, sizeof run);
    run.opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    run.state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!run.opts || !run.state) {
        free(run.opts);
        free(run.state);
        return 1;
    }
    initOpts(run.opts);
    initState(run.state);
    (void)dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CONFIG, run.opts, run.state);
    static char storage[3][32];
    char* argv[4] = {NULL};
    for (int i = 0; i < 3; i++) {
        DSD_SNPRINTF(storage[i], sizeof storage[i], "%s", config_args[i]);
        argv[i] = storage[i];
    }
    int argc_effective = 0;
    run.exit_rc = -1;
    run.rc =
        parse_args_capture_stderr(3, argv, run.opts, run.state, &argc_effective, &run.exit_rc, run.err, sizeof run.err);
    if (run.rc != DSD_PARSE_CONTINUE || run.opts->frame_tetra != 1
        || !strstr(run.err, "WARNING: [mode] decode = tetra: TETRA needs an I/Q radio input or a symbol capture")
        || !strstr(run.err, "Nothing decodes on this input.")) {
        DSD_FPRINTF(stderr, "config TETRA on TCP audio: rc=%d frame_tetra=%d\n%s\n", run.rc, run.opts->frame_tetra,
                    run.err);
        test_rc = 1;
    }
    am_cli_free(&run);
    return test_rc;
}

/* Issue #794: `-f3` is no decode mode. It used to leave the session in Auto without a word; it now stops with the
 * reason, on a radio input and on the default one alike. Every documented -f letter still parses (an I/Q input, which
 * -fM and -fT need). */
static int
test_f_unknown_selector_refused(void) {
    static const char* const refused[] = {"-f3", "-fq", "-fQ", "-f0"};
    static const char* const accepted[] = {"-fa", "-fA", "-fM", "-fd", "-fx", "-ft", "-f1", "-f2", "-fs",
                                           "-fr", "-fi", "-fn", "-fy", "-fm", "-fz", "-fT", "-fp", "-fh",
                                           "-fH", "-fe", "-fE", "-fZ", "-fB", "-fP", "-fU"};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        for (int with_input = 0; with_input < 2; with_input++) {
            const char* const radio[] = {"dsd-neo", refused[i], "-i", "rtl:0:851.375M", NULL};
            const char* const plain[] = {"dsd-neo", refused[i], NULL};
            am_cli_run run;
            if (am_cli_parse(with_input ? radio : plain, 0, &run) != 0) {
                return 1;
            }
            char want[64];
            DSD_SNPRINTF(want, sizeof want, "%s is not a decode mode", refused[i]);
            if (run.rc != DSD_PARSE_ERROR || run.exit_rc != 1 || !strstr(run.err, want)) {
                DSD_FPRINTF(stderr, "%s (input %d): rc=%d exit_rc=%d\n%s\n", refused[i], with_input, run.rc,
                            run.exit_rc, run.err);
                test_rc = 1;
            }
            am_cli_free(&run);
        }
    }
    for (size_t i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        const char* const args[] = {"dsd-neo", accepted[i], "-i", "rtl:0:851.375M", NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc == DSD_PARSE_ERROR || strstr(run.err, "is not a decode mode")) {
            DSD_FPRINTF(stderr, "%s: rc=%d exit_rc=%d\n%s\n", accepted[i], run.rc, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* The selectors the -f case handles itself leave AM for FM as they leave the analog monitor: the M17 encoder shares
 * the analog front end and must not run the AM detector. */
static int
test_f_manual_selectors_leave_am(void) {
    static const char* const selectors[] = {"-fp", "-fZ"};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof selectors / sizeof selectors[0]; i++) {
        const char* const args[] = {"dsd-neo", "-fM", selectors[i], "-i", "rtl", NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_CONTINUE || run.opts->analog_only != 0
            || run.opts->analog_demod != DSD_ANALOG_DEMOD_FM) {
            DSD_FPRINTF(stderr, "-fM %s: rc=%d analog_only=%d kind=%d\n", selectors[i], run.rc, run.opts->analog_only,
                        run.opts->analog_demod);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

static int g_tetra_ext_cleanups;

static void
count_tetra_ext_cleanup(void* ptr) {
    g_tetra_ext_cleanups++;
    free(ptr);
}

/* One TETRA session, from -fT on the command line (@p from_cli) or from a loaded config's decode = tetra, replaced by
 * the -f selector @p selector the -f case handles itself. 0 when that selector left no TETRA behind. */
static int
manual_selector_replaces_tetra(const char* selector, int from_cli) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    int* ext = (int*)calloc(1, sizeof(int));
    if (!opts || !state || !ext) {
        free(ext);
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    int rc = 0;
    /* What a TETRA session holds: its decoder flag, its state extension, the burst the frame sync captured for it and
       what it published for the frontends. */
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CONFIG, opts, state) != 0
        || dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_TETRA, ext, count_tetra_ext_cleanup) != 0) {
        free(ext);
        rc = 1;
    }
    g_tetra_ext_cleanups = 0;
    state->tetra_sync.polarity = 1;
    state->tetra_pub.mode = DSD_TETRA_MODE_TMO_DOWNLINK;
    char storage[5][32];
    char* argv[6] = {NULL};
    const char* const args[] = {"dsd-neo", "-fT", selector, "-i", "rtl"};
    int argc = 0;
    for (size_t i = 0; i < sizeof args / sizeof args[0]; i++) {
        if (i == 1 && !from_cli) {
            continue;
        }
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    int argc_effective = 0;
    int exit_rc = -1;
    const int parse_rc = rc == 0 ? dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc) : -1;
    const int provoice = selector[1] == 'f' && strchr("phHeE", selector[2]) != NULL;
    if (parse_rc != DSD_PARSE_CONTINUE || opts->frame_tetra != 0 || g_tetra_ext_cleanups != 1
        || dsd_state_ext_get(state, DSD_STATE_EXT_PROTO_TETRA) != NULL || state->tetra_sync.polarity != 0
        || state->tetra_pub.mode != DSD_TETRA_MODE_NONE
        || (provoice && dsd_infer_decode_mode_preset_exact(opts) != DSDCFG_MODE_EDACS_PV)) {
        DSD_FPRINTF(stderr, "%s%s left TETRA: rc=%d frame_tetra=%d cleanups=%d exact mode=%d\n", from_cli ? "-fT " : "",
                    selector, parse_rc, opts->frame_tetra, g_tetra_ext_cleanups,
                    (int)dsd_infer_decode_mode_preset_exact(opts));
        rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* The last -f selector replaces TETRA, whether it is a preset or one the -f case handles itself (ProVoice and EDACS,
 * the M17 encoder, BERT, packet and IP frame modes): it turns the TETRA decoder off and drops what it decoded, as every
 * preset other than TETRA does (dsd_decode_mode_leave_tetra()). Left on beside ProVoice, `-fT -fp` ran two decoders
 * that no preset describes, and the RTL demodulator was timed at 4800 symbols/s instead of ProVoice's 9600. */
static int
test_f_manual_selectors_replace_tetra(void) {
    static const char* const selectors[] = {"-fp", "-fh", "-fH", "-fe", "-fE", "-fZ", "-fB", "-fP", "-fU"};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof selectors / sizeof selectors[0]; i++) {
        test_rc |= manual_selector_replaces_tetra(selectors[i], 1);
        test_rc |= manual_selector_replaces_tetra(selectors[i], 0);
    }
    return test_rc;
}

/* --am-bandwidth-hz takes whole Hz from 5000 to 20000 in both spellings and refuses anything else, never clamping. */
static int
test_am_bandwidth_option(void) {
    static const struct {
        const char* a;
        const char* b;
        int want_rc;
        int want_hz;
        const char* want_text;
    } cases[] = {
        {"--am-bandwidth-hz", "8000", DSD_PARSE_CONTINUE, 8000, NULL},
        {"--am-bandwidth-hz=20000", NULL, DSD_PARSE_CONTINUE, 20000, NULL},
        {"--am-bandwidth-hz", "5000", DSD_PARSE_CONTINUE, 5000, NULL},
        {"--am-bandwidth-hz", "25000", DSD_PARSE_ERROR, 0,
         "--am-bandwidth-hz: AM bandwidth 25000 Hz is outside the supported range of 5000 to 20000 Hz"},
        {"--am-bandwidth-hz=4999", NULL, DSD_PARSE_ERROR, 0,
         "AM bandwidth 4999 Hz is outside the supported range of 5000 to 20000 Hz"},
        {"--am-bandwidth-hz", "6k", DSD_PARSE_ERROR, 0,
         "--am-bandwidth-hz: AM bandwidth must be a whole number of Hz from 5000 to 20000"},
        {"--am-bandwidth-hz", NULL, DSD_PARSE_ERROR, 0, "--am-bandwidth-hz requires a width in Hz (5000 to 20000)"},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const two[] = {"dsd-neo", "-fM", "-i", "rtl", cases[i].a, cases[i].b, NULL};
        am_cli_run run;
        if (am_cli_parse(two, 0, &run) != 0) {
            return 1;
        }
        const int width_ok =
            cases[i].want_rc != DSD_PARSE_CONTINUE || run.opts->analog_am_bandwidth_hz == cases[i].want_hz;
        const int text_ok = !cases[i].want_text || strstr(run.err, cases[i].want_text) != NULL;
        if (run.rc != cases[i].want_rc || !width_ok || !text_ok
            || (cases[i].want_rc == DSD_PARSE_ERROR && run.exit_rc != 1)) {
            DSD_FPRINTF(stderr, "%s %s: rc=%d width=%d exit_rc=%d\n%s\n", cases[i].a, cases[i].b ? cases[i].b : "",
                        run.rc, run.opts->analog_am_bandwidth_hz, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    /* On a PCM input the width parses but has nothing to act on: said once, not an error. */
    const char* const pcm[] = {"dsd-neo", "-fA", "--am-bandwidth-hz", "8000", "-i", "pulse", NULL};
    am_cli_run run;
    if (am_cli_parse(pcm, 0, &run) != 0) {
        return 1;
    }
    if (run.rc != DSD_PARSE_CONTINUE || run.opts->analog_am_bandwidth_hz != 8000
        || !strstr(run.err, "--am-bandwidth-hz has no effect on PCM input")) {
        DSD_FPRINTF(stderr, "--am-bandwidth-hz on PCM input: rc=%d\n%s\n", run.rc, run.err);
        test_rc = 1;
    }
    am_cli_free(&run);
    /* Issue #526: with a rigctl peer the AM width is the passband an am scan row without a width of its own asks the
       peer for, so it is said as that, not as having no effect. */
    const char* const rigctl[] = {"dsd-neo", "-fA", "--am-bandwidth-hz", "8000", "-i", "pulse", "-U", "4532", NULL};
    if (am_cli_parse(rigctl, 0, &run) != 0) {
        return 1;
    }
    if (run.rc != DSD_PARSE_CONTINUE || run.opts->analog_am_bandwidth_hz != 8000 || run.opts->use_rigctl != 1
        || strstr(run.err, "has no effect") || !strstr(run.err, "it is the AM passband the peer is asked for")) {
        DSD_FPRINTF(stderr, "--am-bandwidth-hz on PCM input with rigctl: rc=%d\n%s\n", run.rc, run.err);
        test_rc = 1;
    }
    am_cli_free(&run);
    return test_rc;
}

/* Issue #756: --analog-record-max-gap-ms takes 0 to 10000 ms in both spellings and refuses anything else, never
 * clamping; the last one given wins. Left out, the hold stays off at its 200 ms default. */
static int
test_analog_record_max_gap_option(void) {
    static const struct {
        const char* a;
        const char* b;
        const char* c;
        int want_rc;
        int want_ms;
        const char* want_text;
    } cases[] = {
        {"-P", NULL, NULL, DSD_PARSE_CONTINUE, 200, NULL},
        {"--analog-record-max-gap-ms", "2000", NULL, DSD_PARSE_CONTINUE, 2000, NULL},
        {"--analog-record-max-gap-ms=500", NULL, NULL, DSD_PARSE_CONTINUE, 500, NULL},
        {"--analog-record-max-gap-ms", "0", NULL, DSD_PARSE_CONTINUE, 0, NULL},
        {"--analog-record-max-gap-ms=10000", NULL, NULL, DSD_PARSE_CONTINUE, 10000, NULL},
        {"--analog-record-max-gap-ms", "300", "--analog-record-max-gap-ms=900", DSD_PARSE_CONTINUE, 900, NULL},
        {"--analog-record-max-gap-ms=900", "--analog-record-max-gap-ms", "300", DSD_PARSE_CONTINUE, 300, NULL},
        {"--analog-record-max-gap-ms", "-1", NULL, DSD_PARSE_ERROR, 200,
         "Invalid --analog-record-max-gap-ms value (expected 0..10000)"},
        {"--analog-record-max-gap-ms=10001", NULL, NULL, DSD_PARSE_ERROR, 200,
         "Invalid --analog-record-max-gap-ms value \"10001\" (expected 0..10000)"},
        {"--analog-record-max-gap-ms", "2s", NULL, DSD_PARSE_ERROR, 200,
         "Invalid --analog-record-max-gap-ms value \"2s\""},
        {"--analog-record-max-gap-ms=", NULL, NULL, DSD_PARSE_ERROR, 200, "Invalid --analog-record-max-gap-ms value"},
        {"--analog-record-max-gap-ms", NULL, NULL, DSD_PARSE_ERROR, 200,
         "--analog-record-max-gap-ms requires a millisecond value"},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", cases[i].a, cases[i].b, cases[i].c, NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        const int text_ok = !cases[i].want_text || strstr(run.err, cases[i].want_text) != NULL;
        if (run.rc != cases[i].want_rc || run.opts->analog_record_max_gap_ms != cases[i].want_ms || !text_ok
            || (cases[i].want_rc == DSD_PARSE_ERROR && run.exit_rc != 1)) {
            DSD_FPRINTF(stderr, "%s %s %s: rc=%d gap=%d exit_rc=%d\n%s\n", cases[i].a, cases[i].b ? cases[i].b : "",
                        cases[i].c ? cases[i].c : "", run.rc, run.opts->analog_record_max_gap_ms, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* Issue #668: --analog-record-preroll-ms takes 0 to 1000 ms in both spellings and refuses anything else, never
 * clamping; the last one given wins. Left out, or refused, the pre-roll stays at its default. */
static int
test_analog_record_preroll_option(void) {
    enum { D = DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS };

    static const struct {
        const char* a;
        const char* b;
        const char* c;
        int want_rc;
        int want_ms;
        const char* want_text;
    } cases[] = {
        {"-P", NULL, NULL, DSD_PARSE_CONTINUE, D, NULL},
        {"--analog-record-preroll-ms", "300", NULL, DSD_PARSE_CONTINUE, 300, NULL},
        {"--analog-record-preroll-ms=150", NULL, NULL, DSD_PARSE_CONTINUE, 150, NULL},
        {"--analog-record-preroll-ms=200", "--analog-record-preroll-ms", "0", DSD_PARSE_CONTINUE, 0, NULL},
        {"--analog-record-preroll-ms=1000", NULL, NULL, DSD_PARSE_CONTINUE, 1000, NULL},
        {"--analog-record-preroll-ms", "300", "--analog-record-preroll-ms=900", DSD_PARSE_CONTINUE, 900, NULL},
        {
            "--analog-record-preroll-ms",
            "-1",
            NULL,
            DSD_PARSE_ERROR,
            D,
            "Invalid --analog-record-preroll-ms value (expected 0..1000)",
        },
        {
            "--analog-record-preroll-ms=1001",
            NULL,
            NULL,
            DSD_PARSE_ERROR,
            D,
            "Invalid --analog-record-preroll-ms value \"1001\" (expected 0..1000)",
        },
        {
            "--analog-record-preroll-ms",
            "2s",
            NULL,
            DSD_PARSE_ERROR,
            D,
            "Invalid --analog-record-preroll-ms value \"2s\"",
        },
        {"--analog-record-preroll-ms=", NULL, NULL, DSD_PARSE_ERROR, D, "Invalid --analog-record-preroll-ms value"},
        {
            "--analog-record-preroll-ms",
            NULL,
            NULL,
            DSD_PARSE_ERROR,
            D,
            "--analog-record-preroll-ms requires a millisecond value",
        },
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", cases[i].a, cases[i].b, cases[i].c, NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        const int text_ok = !cases[i].want_text || strstr(run.err, cases[i].want_text) != NULL;
        if (run.rc != cases[i].want_rc || run.opts->analog_record_preroll_ms != cases[i].want_ms || !text_ok
            || (cases[i].want_rc == DSD_PARSE_ERROR && run.exit_rc != 1)) {
            DSD_FPRINTF(stderr, "%s %s %s: rc=%d pre-roll=%d exit_rc=%d\n%s\n", cases[i].a,
                        cases[i].b ? cases[i].b : "", cases[i].c ? cases[i].c : "", run.rc,
                        run.opts->analog_record_preroll_ms, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* Issue #668: --rdio-analog-system-id and --rdio-analog-talkgroup (0..2147483647, the system ID since issue #931) take
 * a whole number in range, 0 included to reset; anything else, past the range or past int's, is refused, never
 * clamped. Left out, both are 0. */
static int
test_rdio_analog_options(void) {
    static const struct {
        const char* option;
        const char* value;
        int want_rc;
        int want_system;
        int want_talkgroup;
        const char* want_text;
    } cases[] = {
        {"-P", NULL, DSD_PARSE_CONTINUE, 0, 0, NULL},
        {"--rdio-analog-system-id", "9", DSD_PARSE_CONTINUE, 9, 0, NULL},
        {"--rdio-analog-system-id", "0", DSD_PARSE_CONTINUE, 0, 0, NULL},
        {"--rdio-analog-system-id", "65535", DSD_PARSE_CONTINUE, 65535, 0, NULL},
        {"--rdio-analog-system-id", "65536", DSD_PARSE_CONTINUE, 65536, 0, NULL},
        {"--rdio-analog-system-id", "2147483647", DSD_PARSE_CONTINUE, 2147483647, 0, NULL},
        {
            "--rdio-analog-system-id",
            "2147483648",
            DSD_PARSE_ERROR,
            0,
            0,
            "Invalid --rdio-analog-system-id value (expected 0..2147483647)",
        },
        {
            "--rdio-analog-system-id",
            "-1",
            DSD_PARSE_ERROR,
            0,
            0,
            "Invalid --rdio-analog-system-id value (expected 0..2147483647)",
        },
        {
            "--rdio-analog-system-id",
            "4294967305",
            DSD_PARSE_ERROR,
            0,
            0,
            "Invalid --rdio-analog-system-id value (expected 0..2147483647)",
        },
        {"--rdio-analog-system-id", "9x", DSD_PARSE_ERROR, 0, 0,
         "Invalid --rdio-analog-system-id value (expected 0..2147483647)"},
        {"--rdio-analog-talkgroup", "4242", DSD_PARSE_CONTINUE, 0, 4242, NULL},
        {"--rdio-analog-talkgroup", "0", DSD_PARSE_CONTINUE, 0, 0, NULL},
        {"--rdio-analog-talkgroup", "2147483647", DSD_PARSE_CONTINUE, 0, 2147483647, NULL},
        {
            "--rdio-analog-talkgroup",
            "2147483648",
            DSD_PARSE_ERROR,
            0,
            0,
            "Invalid --rdio-analog-talkgroup value \"2147483648\"",
        },
        {
            "--rdio-analog-talkgroup",
            "4294971538",
            DSD_PARSE_ERROR,
            0,
            0,
            "Invalid --rdio-analog-talkgroup value \"4294971538\"",
        },
        {"--rdio-analog-talkgroup", "-1", DSD_PARSE_ERROR, 0, 0, "Invalid --rdio-analog-talkgroup value (expected"},
        {"--rdio-analog-talkgroup", "", DSD_PARSE_ERROR, 0, 0, "Invalid --rdio-analog-talkgroup value \"\""},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", cases[i].option, cases[i].value, NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        const int text_ok = !cases[i].want_text || strstr(run.err, cases[i].want_text) != NULL;
        if (run.rc != cases[i].want_rc || run.opts->rdio_analog_system_id != cases[i].want_system
            || run.opts->rdio_analog_talkgroup != cases[i].want_talkgroup || !text_ok
            || (cases[i].want_rc == DSD_PARSE_ERROR && run.exit_rc != 1)) {
            DSD_FPRINTF(stderr, "%s %s: rc=%d system=%d talkgroup=%d exit_rc=%d\n%s\n", cases[i].option,
                        cases[i].value ? cases[i].value : "", run.rc, run.opts->rdio_analog_system_id,
                        run.opts->rdio_analog_talkgroup, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* Issue #888: --rdio-unknown-talkgroup (0..2147483647) takes a whole number in range, 0 included to reset; anything
 * else, past the range or past int's, is refused, never clamped. Left out, it is 0. */
static int
test_rdio_unknown_talkgroup_option(void) {
    static const struct {
        const char* value;
        int want_rc;
        int want_talkgroup;
        const char* want_text;
    } cases[] = {
        {NULL, DSD_PARSE_CONTINUE, 0, NULL},
        {"4242", DSD_PARSE_CONTINUE, 4242, NULL},
        {"0", DSD_PARSE_CONTINUE, 0, NULL},
        {"2147483647", DSD_PARSE_CONTINUE, 2147483647, NULL},
        {"2147483648", DSD_PARSE_ERROR, 0, "Invalid --rdio-unknown-talkgroup value \"2147483648\""},
        {"4294971538", DSD_PARSE_ERROR, 0, "Invalid --rdio-unknown-talkgroup value \"4294971538\""},
        {"-1", DSD_PARSE_ERROR, 0, "Invalid --rdio-unknown-talkgroup value (expected"},
        {"9x", DSD_PARSE_ERROR, 0, "Invalid --rdio-unknown-talkgroup value \"9x\""},
        {"", DSD_PARSE_ERROR, 0, "Invalid --rdio-unknown-talkgroup value \"\""},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", cases[i].value ? "--rdio-unknown-talkgroup" : "-P", cases[i].value,
                                    NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        const int text_ok = !cases[i].want_text || strstr(run.err, cases[i].want_text) != NULL;
        if (run.rc != cases[i].want_rc || run.opts->rdio_unknown_talkgroup != cases[i].want_talkgroup || !text_ok
            || (cases[i].want_rc == DSD_PARSE_ERROR && run.exit_rc != 1)) {
            DSD_FPRINTF(stderr, "--rdio-unknown-talkgroup %s: rc=%d talkgroup=%d exit_rc=%d\n%s\n",
                        cases[i].value ? cases[i].value : "(left out)", run.rc, run.opts->rdio_unknown_talkgroup,
                        run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* What -h prints, read back from a file stdout points at meanwhile. Returns 0 when @p out holds it. */
static int
help_text(char* out, size_t out_size) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_help");
    if (fd < 0) {
        return -1;
    }
    (void)fflush(stdout);
    const int saved = dsd_dup(DSD_STDOUT_FILENO);
    if (saved < 0 || dsd_dup2(fd, DSD_STDOUT_FILENO) < 0) {
        if (saved >= 0) {
            dsd_close(saved);
        }
        dsd_close(fd);
        (void)remove(path);
        return -1;
    }
    dsd_close(fd);
    const char* const args[] = {"dsd-neo", "-h", NULL};
    am_cli_run run;
    const int parsed = am_cli_parse(args, 0, &run);
    (void)fflush(stdout);
    (void)dsd_dup2(saved, DSD_STDOUT_FILENO);
    dsd_close(saved);
    if (parsed == 0) {
        am_cli_free(&run);
    }
    const int read_rc = read_file_to_buffer(path, out, out_size);
    (void)remove(path);
    return (parsed == 0 && run.rc == DSD_PARSE_ONE_SHOT) ? read_rc : -1;
}

/* Issue #756 (B3): -h, which is also the man page, says -7 works before or after -P (true since issue #708), never the
 * old "Use Before the -P option!", and lists the NFM max gap and pre-roll (issue #668) in the -P group. */
static int
test_help_describes_recording_options(void) {
    static char text[65536];
    if (help_text(text, sizeof text) != 0) {
        DSD_FPRINTF(stderr, "could not read the -h text\n");
        return 1;
    }
    const char* const max_gap = strstr(text, "--analog-record-max-gap-ms <ms>");
    const char* const preroll = strstr(text, "--analog-record-preroll-ms <ms>");
    const char* const per_call = strstr(text, "  -P ");
    if (strstr(text, "Use Before the -P option") || !strstr(text, "(Works before or after -P.)") || !max_gap
        || !per_call || max_gap < per_call || !strstr(max_gap, "200 or less is off") || !preroll || preroll < per_call
        || !strstr(preroll, "(0 to 1000; 200 is the default, 0 is off;")) {
        DSD_FPRINTF(stderr, "-h recording text is wrong:\n%s\n", text);
        return 1;
    }
    /* Issue #931: a base system is not required for every API upload (--rdio-analog-system-id and
       --rdio-system-by-frequency number calls of their own; a call none numbers is skipped, not failed). */
    if (strstr(text, "required for API uploads")
        || !strstr(text, "--rdio-system-id <N>  rdio-scanner numeric system ID, 0 to 2147483647\n"
                         "                 (API uploads need it for calls no other rdio system option numbers)\n")) {
        DSD_FPRINTF(stderr, "-h --rdio-system-id text is wrong:\n%s\n", text);
        return 1;
    }
    /* Issue #1036: a source list with policy columns can block or mute radios; it is not labels only. */
    const char* const src_csv = strstr(text, "--src-csv <file>");
    const char* const src_policy = src_csv ? strstr(src_csv, "it can also block or mute them") : NULL;
    const char* const next_option = src_csv ? strstr(src_csv, "--p25-bandplan <file>") : NULL;
    if (strstr(text, "labels only, no policy") || !src_policy || !next_option || src_policy > next_option) {
        DSD_FPRINTF(stderr, "-h --src-csv text is wrong:\n%s\n", text);
        return 1;
    }
    return 0;
}

/* Issue #756 (B4): a value-taking option given last, its value forgotten, is refused with exit code 1. These used to
 * drop it without a word, so `-P --wav-journal` recorded with no journal and exited 0. */
static int
test_value_options_refuse_a_missing_value(void) {
    static const char* const options[] = {
        "--wav-journal",
        "--rdio-mode",
        "--rdio-system-id",
        "--rdio-api-url",
        "--rdio-api-key",
        "--rdio-upload-timeout-ms",
        "--rdio-upload-retries",
        "--rdio-analog-system-id",
        "--rdio-analog-talkgroup",
        "--rdio-unknown-talkgroup",
        "--frame-log",
        "--p25-sm-log",
        "--input-volume",
        "--input-level-warn-db",
        "--p25-vc-grace",
        "--p25-min-follow-dwell",
        "--p25-grant-voice-timeout",
        "--p25-mac-hold",
        "--p25-cc-grace",
        "--p25-force-release-extra",
        "--p25-force-release-margin",
        "--p25-p1-err-hold-pct",
        "--p25-p1-err-hold-sec",
        "--calc-lcn",
        "--calc-step",
        "--calc-cc-freq",
        "--calc-cc-lcn",
        "--calc-start-lcn",
        "--auto-ppm-snr",
    };
    int test_rc = 0;
    for (size_t i = 0; i < sizeof options / sizeof options[0]; i++) {
        char want[96];
        DSD_SNPRINTF(want, sizeof want, "%s requires a value", options[i]);
        const char* const args[] = {"dsd-neo", "-P", options[i], NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_ERROR || run.exit_rc != 1 || !strstr(run.err, want)) {
            DSD_FPRINTF(stderr, "-P %s with no value: rc=%d exit_rc=%d\n%s\n", options[i], run.rc, run.exit_rc,
                        run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* What each option of test_wide_values_clamp_before_narrowing() sets. */
static int
wide_input_volume(const dsd_opts* opts) {
    return opts->input_volume_multiplier;
}

static int
wide_rdio_timeout(const dsd_opts* opts) {
    return opts->rdio_upload_timeout_ms;
}

static int
wide_rdio_retries(const dsd_opts* opts) {
    return opts->rdio_upload_retries;
}

static int
wide_slot_preference(const dsd_opts* opts) {
    return opts->slot_preference;
}

static int
wide_voice_slots(const dsd_opts* opts) {
    return (opts->slot1_on ? 1 : 0) | (opts->slot2_on ? 2 : 0);
}

/* Issue #756 (B5): these options clamp to their range in the parsed width before the value becomes an int, so a value
 * past int's range clamps to the nearer bound instead of wrapping to an unrelated accepted value (each case wraps to
 * one on a 64-bit long). Where long is 32 bits (Windows), the values are past long's range too and refused as invalid,
 * as before. -s left this list: outside 8000..192000 it is refused on both widths (issue #1037 part 2,
 * test_runtime_cli_values.c). */
static int
test_wide_values_clamp_before_narrowing(void) {
    static const struct {
        const char* option;
        const char* value;
        int (*get)(const dsd_opts*);
        int want;
    } cases[] = {
        {"--input-volume", "4294967300", wide_input_volume, 16},
        {"--input-volume", "-4294967292", wide_input_volume, 1},
        {"--rdio-upload-timeout-ms", "4294967796", wide_rdio_timeout, 120000},
        {"--rdio-upload-timeout-ms", "-4294966796", wide_rdio_timeout, 100},
        {"--rdio-upload-retries", "4294967299", wide_rdio_retries, 10},
        {"--rdio-upload-retries", "-4294967293", wide_rdio_retries, 0},
        {"-z", "4294967297", wide_slot_preference, 2},
        {"-z", "-4294967295", wide_slot_preference, 0},
        {"-V", "4294967297", wide_voice_slots, 3},
        {"-V", "-4294967295", wide_voice_slots, 0},
    };

    const int long_is_wide = LONG_MAX > INT_MAX;
    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", cases[i].option, cases[i].value, NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        const int got = cases[i].get(run.opts);
        const int ok = long_is_wide ? (run.rc == DSD_PARSE_CONTINUE && got == cases[i].want)
                                    : (run.rc == DSD_PARSE_ERROR && run.exit_rc == 1);
        if (!ok) {
            DSD_FPRINTF(stderr, "%s %s (long %s): rc=%d exit_rc=%d value=%d, want %d\n%s\n", cases[i].option,
                        cases[i].value, long_is_wide ? "64-bit" : "32-bit", run.rc, run.exit_rc, got, cases[i].want,
                        run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* Issue #931 (B7): --rdio-mode and --frontend check each occurrence as it is read, so a later valid one does not hide
 * an earlier invalid one (both used to keep only the last; an invalid --rdio-mode only warned). An empty --rdio-mode
 * is refused rather than read as off; valid spellings stay case-insensitive, and so does the native frontend alias. */
static int
test_enum_options_checked_per_occurrence(void) {
    static const struct {
        const char* a;
        const char* b;
        const char* c;
        const char* d;
        int want_rc;
        int want_mode;
        int want_frontend;
        const char* want_text;
    } cases[] = {
        {"--rdio-mode", "DirWatch", NULL, NULL, DSD_PARSE_CONTINUE, DSD_RDIO_MODE_DIRWATCH, -1, NULL},
        {"--rdio-mode", "api", "--rdio-mode", "BOTH", DSD_PARSE_CONTINUE, DSD_RDIO_MODE_BOTH, -1, NULL},
        {
            "--rdio-mode",
            "bad",
            "--rdio-mode",
            "api",
            DSD_PARSE_ERROR,
            -1,
            -1,
            "Invalid --rdio-mode value (expected off|dirwatch|api|both)",
        },
        {
            "--rdio-mode",
            "api",
            "--rdio-mode",
            "dirwach",
            DSD_PARSE_ERROR,
            -1,
            -1,
            "Invalid --rdio-mode value (expected off|dirwatch|api|both)",
        },
        {
            "--rdio-mode",
            "",
            NULL,
            NULL,
            DSD_PARSE_ERROR,
            -1,
            -1,
            "Invalid --rdio-mode value (expected off|dirwatch|api|both)",
        },
        {"--frontend", "NATIVE", NULL, NULL, DSD_PARSE_CONTINUE, -1, DSD_FRONTEND_NONE, "native compatibility alias"},
        {"--frontend=Terminal", NULL, NULL, NULL, DSD_PARSE_CONTINUE, -1, DSD_FRONTEND_TERMINAL, NULL},
        {
            "--frontend=bad",
            "--frontend",
            "none",
            NULL,
            DSD_PARSE_ERROR,
            -1,
            -1,
            "Invalid --frontend value (expected none|terminal|gui|native)",
        },
        {
            "--frontend",
            "bad",
            "--frontend=none",
            NULL,
            DSD_PARSE_ERROR,
            -1,
            -1,
            "Invalid --frontend value (expected none|terminal|gui|native)",
        },
        {"--frontend=gui", "--frontend", "none", NULL, DSD_PARSE_ERROR, -1, -1,
         "--frontend gui opens the desktop window and takes no other options"},
        {"--frontend=", NULL, NULL, NULL, DSD_PARSE_ERROR, -1, -1,
         "Invalid --frontend value (expected none|terminal|gui|native)"},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", cases[i].a, cases[i].b, cases[i].c, cases[i].d, NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        const int text_ok = !cases[i].want_text || strstr(run.err, cases[i].want_text) != NULL;
        const int mode_ok = cases[i].want_mode < 0 || run.opts->rdio_mode == cases[i].want_mode;
        const int frontend_ok = cases[i].want_frontend < 0 || (int)run.opts->frontend_kind == cases[i].want_frontend;
        if (run.rc != cases[i].want_rc || !mode_ok || !frontend_ok || !text_ok
            || (cases[i].want_rc == DSD_PARSE_ERROR && run.exit_rc != 1)) {
            DSD_FPRINTF(stderr, "%s %s %s %s: rc=%d mode=%d frontend=%d exit_rc=%d\n%s\n", cases[i].a,
                        cases[i].b ? cases[i].b : "", cases[i].c ? cases[i].c : "", cases[i].d ? cases[i].d : "",
                        run.rc, run.opts->rdio_mode, (int)run.opts->frontend_kind, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* dsd_parse_args() of @p argc / @p argv with what it printed on stdout in @p out and on stderr in @p err. */
static int
parse_args_capture_both(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* exit_rc, char* out,
                        size_t out_size, char* err, size_t err_size) {
    out[0] = '\0';
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_both");
    if (fd < 0) {
        return -100;
    }
    (void)fflush(stdout);
    const int saved = dsd_dup(DSD_STDOUT_FILENO);
    if (saved < 0 || dsd_dup2(fd, DSD_STDOUT_FILENO) < 0) {
        if (saved >= 0) {
            dsd_close(saved);
        }
        dsd_close(fd);
        (void)remove(path);
        return -100;
    }
    dsd_close(fd);
    int argc_effective = 0;
    const int rc = parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, exit_rc, err, err_size);
    (void)fflush(stdout);
    (void)dsd_dup2(saved, DSD_STDOUT_FILENO);
    dsd_close(saved);
    const int read_rc = read_file_to_buffer(path, out, out_size);
    (void)remove(path);
    return read_rc == 0 ? rc : -100;
}

/* Issue #931 (gate r1): an option written "--name=value" that the parser does not take, a credential's included
   ("--rdio-api-key=...", "--rdio-api-url=https://user:password@..."), is refused naming the option alone: its value
   reaches neither stderr nor stdout. So is an Airspy option's refused "=value". */
static int
test_rejected_long_option_value_not_echoed(void) {
    static const struct {
        const char* token;
        const char* want;
    } cases[] = {
        /* Refused by the structural check first (issue #1037): a known option by its name, an unknown one by position. */
        {"--rdio-api-key=SENTINELKEY", "--rdio-api-key takes its value as the next argument, not after '='"},
        {"--rdio-api-url=https://u:SENTINELPW@host.invalid/api",
         "--rdio-api-url takes its value as the next argument, not after '='"},
        {"--no-such-option=SENTINELVALUE", "Unrecognized option (argument 1)"},
        {"--airspy-gain-mode=SENTINELMODE", "Invalid Airspy option: --airspy-gain-mode\n"},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char arg0[] = "dsd-neo";
        char token[128];
        char print_config[] = "--print-config";
        DSD_SNPRINTF(token, sizeof token, "%s", cases[i].token);
        char* argv[] = {arg0, token, print_config, NULL};
        int exit_rc = -1;
        static char out[16384];
        static char err[16384];
        const int rc = parse_args_capture_both(3, argv, opts, state, &exit_rc, out, sizeof out, err, sizeof err);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, cases[i].want) == NULL || strstr(err, "SENTINEL")
            || strstr(out, "SENTINEL")) {
            DSD_FPRINTF(stderr, "%s: rc=%d exit_rc=%d\nstderr:\n%s\nstdout:\n%s\n", cases[i].want, rc, exit_rc, err,
                        out);
            test_rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }

    /* Issue #931 (gate r2): a value the option-value checks refuse is never quoted either. A launcher that drops the
       mode's value makes "--rdio-api-key=SECRET" the value of --rdio-mode: it is refused naming the option and the
       expected form, and the key is printed nowhere. */
    static const struct {
        const char* args[4];
        const char* want;
    } swallowed[] = {
        /* A swallowed "--rdio-api-key=..." is no form the parser takes: the structural check refuses it by the option's
           name before the mode reads it (issue #1037). */
        {{"--rdio-mode", "--rdio-api-key=SENTINELKEY", "--rdio-mode", "api"},
         "--rdio-api-key takes its value as the next argument, not after '='"},
        {{"--frontend", "--rdio-api-key=SENTINELKEY", "--frontend", "none"},
         "--rdio-api-key takes its value as the next argument, not after '='"},
        {{"--frontend=SENTINELVALUE", "--frontend", "none", NULL},
         "Invalid --frontend value (expected none|terminal|gui|native)"},
        {{"--rdio-system-id", "--rdio-api-key=SENTINELKEY", "--rdio-system-id", "7"},
         "--rdio-api-key takes its value as the next argument, not after '='"},
        {{"--rdio-analog-system-id", "SENTINEL9", NULL, NULL},
         "Invalid --rdio-analog-system-id value (expected 0..2147483647)"},
    };

    for (size_t i = 0; i < sizeof swallowed / sizeof swallowed[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char storage[5][64];
        char* argv[6] = {NULL};
        int argc = 0;
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
        argv[argc] = storage[argc];
        argc++;
        for (int a = 0; a < 4 && swallowed[i].args[a] != NULL; a++) {
            DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", swallowed[i].args[a]);
            argv[argc] = storage[argc];
            argc++;
        }
        int exit_rc = -1;
        static char out[16384];
        static char err[16384];
        const int rc = parse_args_capture_both(argc, argv, opts, state, &exit_rc, out, sizeof out, err, sizeof err);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, swallowed[i].want) == NULL || strstr(err, "SENTINEL")
            || strstr(out, "SENTINEL")) {
            DSD_FPRINTF(stderr, "%s: rc=%d exit_rc=%d\nstderr:\n%s\nstdout:\n%s\n", swallowed[i].want, rc, exit_rc, err,
                        out);
            test_rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* Issue #931 (B11): --rdio-api-url (1023 bytes at most) and --rdio-api-key (255) take the largest value that fits whole
 * and refuse one byte more with exit 1 and a message naming the option, never the value, instead of cutting it to
 * another endpoint or key. */
static int
test_rdio_credentials_too_long_refused(void) {
    static const struct {
        const char* option;
        size_t capacity;
    } fields[] = {
        {"--rdio-api-url", sizeof(((dsd_opts*)0)->rdio_api_url)},
        {"--rdio-api-key", sizeof(((dsd_opts*)0)->rdio_api_key)},
    };

    int test_rc = 0;
    for (size_t f = 0; f < sizeof fields / sizeof fields[0]; f++) {
        for (size_t len = fields[f].capacity - 1U; len <= fields[f].capacity; len++) {
            char* value = (char*)calloc(len + 1U, 1U);
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
            if (!value || !opts || !state) {
                free(value);
                free(opts);
                free(state);
                return 1;
            }
            DSD_MEMSET(value, 'q', len);
            DSD_MEMCPY(value, "SECRETMARK", 10);
            initOpts(opts);
            initState(state);
            char arg0[] = "dsd-neo";
            char option[32];
            DSD_SNPRINTF(option, sizeof option, "%s", fields[f].option);
            char* argv[] = {arg0, option, value, NULL};
            int argc_effective = 0;
            int exit_rc = -1;
            static char err[8192];
            const int rc = parse_args_capture_stderr(3, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
            const char* stored = f == 0 ? opts->rdio_api_url : opts->rdio_api_key;
            const int fits = len < fields[f].capacity;
            char want[64];
            DSD_SNPRINTF(want, sizeof want, "%s value is too long", fields[f].option);
            const int ok = fits ? (rc == DSD_PARSE_CONTINUE && strcmp(stored, value) == 0)
                                : (rc == DSD_PARSE_ERROR && exit_rc == 1 && strstr(err, want) != NULL);
            if (!ok || strstr(err, "SECRETMARK") != NULL) {
                DSD_FPRINTF(stderr, "%s with %zu bytes: rc=%d exit_rc=%d stored %zu bytes\n%s\n", fields[f].option, len,
                            rc, exit_rc, strlen(stored), err);
                test_rc = 1;
            }
            expect_parse_opened_no_output(opts);
            freeState(state);
            free(opts);
            free(state);
            free(value);
        }
    }
    return test_rc;
}

/* Issue #931 (B3): --rdio-system-id and --rdio-analog-system-id take 0..2147483647 and refuse anything else with exit 1
 * and the range named, never clamped (154437 used to become 65535). Each occurrence is checked as it is read: a later
 * valid one does not hide an earlier invalid one. */
static int
test_rdio_system_id_range(void) {
    static const struct {
        const char* a;
        const char* b;
        const char* c;
        const char* d;
        int want_rc;
        int want_system;
        const char* want_text;
    } cases[] = {
        {"--rdio-system-id", "65536", NULL, NULL, DSD_PARSE_CONTINUE, 65536, "NOTICE: Rdio system ID: 65536"},
        {"--rdio-system-id", "154437", NULL, NULL, DSD_PARSE_CONTINUE, 154437, "NOTICE: Rdio system ID: 154437"},
        {"--rdio-system-id", "2147483647", NULL, NULL, DSD_PARSE_CONTINUE, 2147483647, NULL},
        {"--rdio-system-id", "0", NULL, NULL, DSD_PARSE_CONTINUE, 0, NULL},
        {
            "--rdio-system-id",
            "2147483648",
            NULL,
            NULL,
            DSD_PARSE_ERROR,
            0,
            "Invalid --rdio-system-id value (expected 0..2147483647)",
        },
        {
            "--rdio-system-id",
            "4294967301",
            NULL,
            NULL,
            DSD_PARSE_ERROR,
            0,
            "Invalid --rdio-system-id value (expected 0..2147483647)",
        },
        {
            "--rdio-system-id",
            "-1",
            NULL,
            NULL,
            DSD_PARSE_ERROR,
            0,
            "Invalid --rdio-system-id value (expected 0..2147483647)",
        },
        {
            "--rdio-system-id",
            "48x",
            NULL,
            NULL,
            DSD_PARSE_ERROR,
            0,
            "Invalid --rdio-system-id value (expected 0..2147483647)",
        },
        {"--rdio-system-id", "", NULL, NULL, DSD_PARSE_ERROR, 0,
         "Invalid --rdio-system-id value (expected 0..2147483647)"},
        {
            "--rdio-system-id",
            "2147483648",
            "--rdio-system-id",
            "12",
            DSD_PARSE_ERROR,
            0,
            "Invalid --rdio-system-id value (expected 0..2147483647)",
        },
        {
            "--rdio-system-id",
            "48x",
            "--rdio-system-id",
            "12",
            DSD_PARSE_ERROR,
            0,
            "Invalid --rdio-system-id value (expected 0..2147483647)",
        },
        {"--rdio-system-id", "7", "--rdio-system-id", "154437", DSD_PARSE_CONTINUE, 154437, NULL},
        {
            "--rdio-analog-system-id",
            "-1",
            "--rdio-analog-system-id",
            "12",
            DSD_PARSE_ERROR,
            -1,
            "Invalid --rdio-analog-system-id value (expected 0..2147483647)",
        },
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", cases[i].a, cases[i].b, cases[i].c, cases[i].d, NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        const int got =
            strcmp(cases[i].a, "--rdio-system-id") == 0 ? run.opts->rdio_system_id : run.opts->rdio_analog_system_id;
        const int text_ok = !cases[i].want_text || strstr(run.err, cases[i].want_text) != NULL;
        const int value_ok = cases[i].want_system < 0 || got == cases[i].want_system;
        if (run.rc != cases[i].want_rc || !value_ok || !text_ok
            || (cases[i].want_rc == DSD_PARSE_ERROR && run.exit_rc != 1)) {
            DSD_FPRINTF(stderr, "%s %s %s %s: rc=%d system=%d exit_rc=%d\n%s\n", cases[i].a, cases[i].b,
                        cases[i].c ? cases[i].c : "", cases[i].d ? cases[i].d : "", run.rc, got, run.exit_rc, run.err);
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

/* [mode] decode = am from a loaded config on a PCM input: the same reason, logged, and the session monitors with the
 * Analog preset instead. Autosave is off for the session, so the saved decode = am stays as it was, and a toast says
 * so. On an IQ input the config's AM stands. */
static int
test_config_am_on_pcm_input_falls_back(void) {
    int test_rc = 0;
    const char* const pcm[] = {"dsd-neo", "-i", "pulse", NULL};
    am_cli_run run;
    if (am_cli_parse(pcm, 1, &run) != 0) {
        return 1;
    }
    /* Autosave off stops every other change the session makes from being saved, so the frontends are told too. */
    if (run.rc != DSD_PARSE_CONTINUE || dsd_infer_decode_mode_preset(run.opts) != DSDCFG_MODE_ANALOG
        || run.opts->analog_demod != DSD_ANALOG_DEMOD_FM || run.state->config_autosave_enabled != 0
        || !strstr(run.err, "AM demodulation needs an I/Q radio input")
        || !strstr(run.state->ui_msg, "Autosave is off this session to keep decode = am")
        || run.state->ui_msg_expire <= time(NULL)) {
        DSD_FPRINTF(stderr, "config AM on PCM: rc=%d mode=%d autosave=%d\n%s\n", run.rc,
                    (int)dsd_infer_decode_mode_preset(run.opts), run.state->config_autosave_enabled, run.err);
        test_rc = 1;
    }
    am_cli_free(&run);
    const char* const iq[] = {"dsd-neo", "-i", "rtl:0:118.1M", NULL};
    if (am_cli_parse(iq, 1, &run) != 0) {
        return 1;
    }
    if (run.rc != DSD_PARSE_CONTINUE || dsd_infer_decode_mode_preset(run.opts) != DSDCFG_MODE_AM
        || run.state->config_autosave_enabled != 1 || strstr(run.err, "AM demodulation needs")) {
        DSD_FPRINTF(stderr, "config AM on RTL: rc=%d mode=%d\n%s\n", run.rc,
                    (int)dsd_infer_decode_mode_preset(run.opts), run.err);
        test_rc = 1;
    }
    am_cli_free(&run);
    return test_rc;
}

static int
test_f_fr_restores_single_slot_mono_preset(void) {
    static const struct {
        int with_c4fm_lock;
        int mod_c4fm;
        int mod_gfsk;
        int rf_mod;
    } cases[] = {
        {0, 0, 1, 2},
        {1, 1, 0, 0},
    };

    int test_rc = 0;

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg_mc[] = "-mc";
        char arg_fr[] = "-fr";
        char* argv[] = {arg0, cases[i].with_c4fm_lock ? arg_mc : arg_fr, cases[i].with_c4fm_lock ? arg_fr : NULL, NULL};
        int argc = cases[i].with_c4fm_lock ? 3 : 2;
        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);

        if (rc != DSD_PARSE_CONTINUE || opts->frame_dmr != 1 || opts->frame_dstar != 0 || opts->frame_p25p1 != 0
            || opts->frame_p25p2 != 0 || opts->dmr_mono != 1 || opts->dmr_stereo != 0 || state->dmr_stereo != 0
            || opts->pulse_digi_rate_out != 8000 || opts->pulse_digi_out_channels != 2
            || strcmp(opts->output_name, "DMR-Mono") != 0 || opts->mod_cli_lock != cases[i].with_c4fm_lock
            || opts->mod_c4fm != cases[i].mod_c4fm || opts->mod_qpsk != 0 || opts->mod_gfsk != cases[i].mod_gfsk
            || state->rf_mod != cases[i].rf_mod) {
            DSD_FPRINTF(stderr,
                        "unexpected -fr single-slot preset rc=%d frame=%d mono=%d stereo=%d state_stereo=%d "
                        "rate=%d channels=%d "
                        "lock=%d mod=%d/%d/%d rf_mod=%d output=%s\n",
                        rc, opts->frame_dmr, opts->dmr_mono, opts->dmr_stereo, state->dmr_stereo,
                        opts->pulse_digi_rate_out, opts->pulse_digi_out_channels, opts->mod_cli_lock, opts->mod_c4fm,
                        opts->mod_qpsk, opts->mod_gfsk, state->rf_mod, opts->output_name);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    return test_rc;
}

static int
test_saved_radio_preset_clears_previous_modulation_lock(void) {
    // The Qt session builder appends this sequence after older advanced options.
    // Auto must keep hunting; a decoder's initial modulation is not a manual lock.
    const char* presets[] = {"-fa", "-fs"};
    int test_rc = 0;
    for (int i = 0; i < 2; ++i) {
        const char* args[] = {"dsd-neo", "-mq", "-ma", presets[i], NULL};
        am_cli_run run;
        if (am_cli_parse(args, 0, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_CONTINUE || run.opts->mod_cli_lock != 0 || run.state->rf_mod != (i ? 2 : 0)) {
            DSD_FPRINTF(stderr, "saved Radio preset failed to replace an old modulation lock\n");
            test_rc = 1;
        }
        am_cli_free(&run);
    }
    return test_rc;
}

static int
test_f_dmr_preset_selects_gfsk(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-fs";
    char* argv[] = {arg0, arg1, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (!(opts->frame_dmr == 1 && opts->mod_c4fm == 0 && opts->mod_qpsk == 0 && opts->mod_gfsk == 1
          && state->rf_mod == 2)) {
        DSD_FPRINTF(stderr, "expected -fs to select DMR/GFSK, got frame_dmr=%d mod=%d/%d/%d rf_mod=%d\n",
                    opts->frame_dmr, opts->mod_c4fm, opts->mod_qpsk, opts->mod_gfsk, state->rf_mod);
        test_rc = 1;
    }
    if (opts->mod_cli_lock != 0) {
        DSD_FPRINTF(stderr, "expected -fs alone to leave demod unlocked, got lock=%d\n", opts->mod_cli_lock);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* What one parse leaves of the decoder set and the modulation, for comparing two option orders. */
typedef struct {
    int rc;
    int frames[11];
    int mod_cli_lock;
    int mod_c4fm;
    int mod_qpsk;
    int mod_gfsk;
    int rf_mod;
} mod_lock_parse;

static mod_lock_parse
mod_lock_parse_run(const char* first, const char* second) {
    mod_lock_parse out;
    DSD_MEMSET(&out, 0, sizeof(out));
    out.rc = -1;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return out;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[8];
    char arg2[8];
    DSD_SNPRINTF(arg1, sizeof arg1, "%s", first);
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", second);
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    out.rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    const int frames[11] = {opts->frame_dstar,    opts->frame_x2tdma, opts->frame_p25p1, opts->frame_p25p2,
                            opts->frame_nxdn48,   opts->frame_nxdn96, opts->frame_dmr,   opts->frame_dpmr,
                            opts->frame_provoice, opts->frame_ysf,    opts->frame_m17};
    DSD_MEMCPY(out.frames, frames, sizeof out.frames);
    out.mod_cli_lock = opts->mod_cli_lock;
    out.mod_c4fm = opts->mod_c4fm;
    out.mod_qpsk = opts->mod_qpsk;
    out.mod_gfsk = opts->mod_gfsk;
    out.rf_mod = state->rf_mod;
    freeState(state);
    free(opts);
    free(state);
    return out;
}

/* A modulation lock (-mc, -mq, -mg) is the operator naming the demodulator, and it says "no auto override" whichever
 * side of the decoder preset it is written on. -fa, -fs and -fd already kept an earlier lock; the other presets
 * overwrote it with their own modulation and left the lock set, so `-mq -f1` ran a C4FM lock -- the P25 simulcast
 * fixture read 12 TSBKs instead of the 52 `-f1 -mq` reads. Both orders must give the same decoder and the lock. */
static int
test_modulation_lock_holds_in_either_order(void) {
    static const char* const presets[] = {"-fa", "-fd", "-fx", "-ft", "-f1", "-f2", "-fs", "-fr", "-fi",
                                          "-fn", "-fy", "-fm", "-fz", "-fp", "-fh", "-fH", "-fe", "-fE"};

    static const struct {
        const char* flag;
        int c4fm;
        int qpsk;
        int gfsk;
        int rf_mod;
    } locks[] = {{"-mc", 1, 0, 0, 0}, {"-mq", 0, 1, 0, 1}, {"-mg", 0, 0, 1, 2}};

    int rc = 0;
    for (size_t p = 0; p < sizeof presets / sizeof presets[0]; p++) {
        for (size_t l = 0; l < sizeof locks / sizeof locks[0]; l++) {
            const mod_lock_parse lock_first = mod_lock_parse_run(locks[l].flag, presets[p]);
            const mod_lock_parse lock_last = mod_lock_parse_run(presets[p], locks[l].flag);
            const mod_lock_parse* runs[2] = {&lock_first, &lock_last};
            for (int r = 0; r < 2; r++) {
                const mod_lock_parse* run = runs[r];
                if (run->rc != DSD_PARSE_CONTINUE || run->mod_cli_lock != 1 || run->mod_c4fm != locks[l].c4fm
                    || run->mod_qpsk != locks[l].qpsk || run->mod_gfsk != locks[l].gfsk
                    || run->rf_mod != locks[l].rf_mod) {
                    DSD_FPRINTF(
                        stderr, "%s %s: rc=%d lock=%d mod c4fm/qpsk/gfsk=%d/%d/%d rf_mod=%d, want the %s lock\n",
                        r == 0 ? locks[l].flag : presets[p], r == 0 ? presets[p] : locks[l].flag, run->rc,
                        run->mod_cli_lock, run->mod_c4fm, run->mod_qpsk, run->mod_gfsk, run->rf_mod, locks[l].flag);
                    rc = 1;
                }
            }
            if (memcmp(lock_first.frames, lock_last.frames, sizeof lock_first.frames) != 0) {
                DSD_FPRINTF(stderr, "%s %s and %s %s enable different decoders\n", locks[l].flag, presets[p],
                            presets[p], locks[l].flag);
                rc = 1;
            }
        }
    }
    return rc;
}

static int
test_mg_before_f_dmr_keeps_gfsk_lock(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-mg";
    char arg2[] = "-fs";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (!(opts->frame_dmr == 1 && opts->mod_cli_lock == 1 && opts->mod_c4fm == 0 && opts->mod_qpsk == 0
          && opts->mod_gfsk == 1 && state->rf_mod == 2)) {
        DSD_FPRINTF(stderr, "expected -mg -fs to keep GFSK lock, got frame_dmr=%d lock=%d mod=%d/%d/%d rf_mod=%d\n",
                    opts->frame_dmr, opts->mod_cli_lock, opts->mod_c4fm, opts->mod_qpsk, opts->mod_gfsk, state->rf_mod);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_mc_before_f_dmr_preserves_c4fm_lock(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-mc";
    char arg2[] = "-fs";
    char* argv[] = {arg0, arg1, arg2, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (!(opts->frame_dmr == 1 && opts->mod_cli_lock == 1 && opts->mod_c4fm == 1 && opts->mod_qpsk == 0
          && opts->mod_gfsk == 0 && state->rf_mod == 0)) {
        DSD_FPRINTF(stderr, "expected -mc -fs to preserve C4FM lock, got frame_dmr=%d lock=%d mod=%d/%d/%d rf_mod=%d\n",
                    opts->frame_dmr, opts->mod_cli_lock, opts->mod_c4fm, opts->mod_qpsk, opts->mod_gfsk, state->rf_mod);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_config_file_rate_survives_cli_provoice_preset(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"file\"\n"
                             "file_path = \"/tmp/input.wav\"\n"
                             "file_sample_rate = 96000\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp file-input ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-fp";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->audio_in_dev, "/tmp/input.wav") != 0) {
        DSD_FPRINTF(stderr, "expected config file input to survive bootstrap, got %s\n", opts->audio_in_dev);
        test_rc = 1;
    }
    if (opts->wav_sample_rate != 96000 || dsd_opts_effective_input_rate(opts) != 96000) {
        DSD_FPRINTF(stderr, "expected effective file rate to stay 96000, got raw=%d effective=%d\n",
                    opts->wav_sample_rate, dsd_opts_effective_input_rate(opts));
        test_rc = 1;
    }
    /* In 48 kHz units until the file opens, which carries it to 10/4 at 96 kHz (issue #1027; the open is in
       test_start_symbol_timing_controls()). */
    if (state->samplesPerSymbol != 5 || state->symbolCenter != 2) {
        DSD_FPRINTF(stderr, "expected ProVoice's base timing 5/2 before the open, got sps=%d center=%d\n",
                    state->samplesPerSymbol, state->symbolCenter);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_compact_s_rate_override_clears_config_file_rate(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"file\"\n"
                             "file_path = \"/tmp/input.wav\"\n"
                             "file_sample_rate = 96000\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp file-input ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-s44100";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected compact -s bootstrap continue, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (opts->wav_sample_rate != 44100 || dsd_opts_effective_input_rate(opts) != 44100) {
        DSD_FPRINTF(stderr, "expected compact -s44100 to keep 44100 Hz, got raw=%d effective=%d\n",
                    opts->wav_sample_rate, dsd_opts_effective_input_rate(opts));
        test_rc = 1;
    }
    if (opts->staged_file_sample_rate != 0) {
        DSD_FPRINTF(stderr, "expected compact -s44100 to clear staged config rate, got %d\n",
                    opts->staged_file_sample_rate);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_s_8000_keeps_valid_symbol_timing_for_provoice(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-fp";
    char arg2[] = "-s";
    char arg3[] = "8000";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(4, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (opts->wav_sample_rate != 8000) {
        DSD_FPRINTF(stderr, "expected wav_sample_rate=8000, got %d\n", opts->wav_sample_rate);
        test_rc = 1;
    }
    if (opts->wav_interpolator != 1) {
        DSD_FPRINTF(stderr, "expected wav_interpolator=1 for 8 kHz input, got %d\n", opts->wav_interpolator);
        test_rc = 1;
    }
    if (state->samplesPerSymbol != 5 || state->symbolCenter != 2) {
        DSD_FPRINTF(stderr, "expected ProVoice timing to remain 5/2, got sps=%d center=%d\n", state->samplesPerSymbol,
                    state->symbolCenter);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_m2_low_rate_preserves_p25p2_profile(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-m2";
    char arg2[] = "-s";
    char arg3[] = "11025";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(4, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (!(opts->frame_p25p1 == 1 && opts->frame_p25p2 == 1 && opts->frame_dmr == 1 && opts->frame_ysf == 1)) {
        DSD_FPRINTF(stderr, "standalone -m2 should preserve the default frame candidates\n");
        test_rc = 1;
    }
    if (!(opts->mod_cli_lock == 1 && opts->mod_p25p2_profile_lock == 1 && opts->mod_qpsk == 1 && opts->mod_c4fm == 0
          && opts->mod_gfsk == 0 && state->rf_mod == 1)) {
        DSD_FPRINTF(stderr, "standalone -m2 did not retain the manual P25p2 QPSK mode\n");
        test_rc = 1;
    }
    /* The base timing: the input's open carries it to 2/0 at 11025 Hz (issue #1027;
       test_start_symbol_timing_controls()). The default input here is Pulse, which runs it as it is. */
    if (state->samplesPerSymbol != 8 || state->symbolCenter != 3
        || state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_6000_4) {
        DSD_FPRINTF(stderr, "expected -m2 base timing/profile 8/3/%d, got %d/%d/%d\n",
                    DSD_FRAME_SYNC_SPS_PROFILE_6000_4, state->samplesPerSymbol, state->symbolCenter,
                    state->sps_hunt_idx);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_standalone_m3_marks_manual_p25p2_c4fm_path(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-m3";
    char arg2[] = "-s";
    char arg3[] = "96000";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(4, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (!(opts->frame_p25p1 == 1 && opts->frame_p25p2 == 1 && opts->frame_dmr == 1 && opts->frame_ysf == 1)) {
        DSD_FPRINTF(stderr, "standalone -m3 should preserve the default frame candidates\n");
        test_rc = 1;
    }
    if (!(opts->mod_p25p2_c4fm == 1 && opts->mod_cli_lock == 1 && opts->mod_c4fm == 1 && opts->mod_qpsk == 0
          && opts->mod_gfsk == 0 && state->rf_mod == 0)) {
        DSD_FPRINTF(stderr, "standalone -m3 did not retain the manual P25p2 C4FM mode\n");
        test_rc = 1;
    }
    /* -s does not move the timing: Pulse, the input here, captures at 48 kHz (issue #1027). A file at 96 kHz opens at
       20/8 (test_start_symbol_timing_controls()). */
    if (state->samplesPerSymbol != 10 || state->symbolCenter != 4) {
        DSD_FPRINTF(stderr, "expected standalone -m3 timing 10/4 on Pulse, got sps=%d center=%d\n",
                    state->samplesPerSymbol, state->symbolCenter);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_m3_override_survives_file_rate_rescale_after_f2(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "-f2";
    char arg2[] = "-m3";
    char arg3[] = "-s";
    char arg4[] = "96000";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(5, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_PARSE_CONTINUE, rc, exit_rc);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (opts->wav_sample_rate != 96000 || dsd_opts_effective_input_rate(opts) != 96000) {
        DSD_FPRINTF(stderr, "expected 96 kHz file rate after -s, got raw=%d effective=%d\n", opts->wav_sample_rate,
                    dsd_opts_effective_input_rate(opts));
        test_rc = 1;
    }
    /* The -m3 timing, in 48 kHz units until an input at 96 kHz opens and carries it to 20/8 (issue #1027;
       test_start_symbol_timing_controls()). */
    if (state->samplesPerSymbol != 10 || state->symbolCenter != 4) {
        DSD_FPRINTF(stderr, "expected the -m3 timing override 10/4 before the open, got sps=%d center=%d\n",
                    state->samplesPerSymbol, state->symbolCenter);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Issue #1027: the starting symbol timing follows the input that runs. The parse and a loaded config leave the timing
   in 48 kHz units, on the last single-rate preset's own values, and the input's open converts it once to the rate it
   runs at. The cases below read the timing where the decoder first does: after openAudioInDevice() for an input that
   is a file here, and after the parse for Pulse and the radio inputs, which the open does not convert. */
enum start_timing_input {
    START_TIMING_NO_FILE = 0, /* the command line names its own input (Pulse, a radio): read after the parse */
    START_TIMING_PCM,         /* a headerless .pcm file, at the configured rate */
    START_TIMING_WAV,         /* a .wav whose header says `file_rate_hz` */
    START_TIMING_RRC,         /* an M17 .rrc file: 48 kHz whatever is configured */
    START_TIMING_SYM,         /* a float symbol capture (.sym): paced and shown at the configured rate */
};

/* A one-channel 16-bit WAV of silence whose header gives @p rate_hz, a headerless file of the same bytes for any other
   suffix. */
static int
start_timing_make_input(enum start_timing_input kind, int rate_hz, char* out_path, size_t out_size) {
    union {
        uint8_t bytes[44 + 256];
        short samples[(44 + 256) / 2];
    } file;

    DSD_MEMSET(&file, 0, sizeof file);
    const char* suffix = ".pcm";
    if (kind == START_TIMING_WAV) {
        const uint32_t rate = (uint32_t)rate_hz;
        const uint32_t byte_rate = rate * 2U;
        static const uint8_t k_head[20] = {'R', 'I', 'F', 'F', 36,  1,   0,  0, 'W', 'A',
                                           'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0,   0};
        DSD_MEMCPY(file.bytes, k_head, sizeof k_head);
        file.bytes[20] = 1; /* PCM */
        file.bytes[22] = 1; /* one channel */
        for (int i = 0; i < 4; i++) {
            file.bytes[24 + i] = (uint8_t)((rate >> (8 * i)) & 0xFFU);
            file.bytes[28 + i] = (uint8_t)((byte_rate >> (8 * i)) & 0xFFU);
        }
        file.bytes[32] = 2;  /* block align */
        file.bytes[34] = 16; /* bits per sample */
        DSD_MEMCPY(&file.bytes[36], "data", 4);
        file.bytes[41] = 1; /* 256 bytes of samples */
        suffix = ".wav";
    } else if (kind == START_TIMING_RRC) {
        suffix = ".rrc";
    } else if (kind == START_TIMING_SYM) {
        suffix = ".sym";
    }
    return test_create_temp_raw_pcm_file("runtime_cli_start_timing", file.samples,
                                         sizeof file.samples / sizeof file.samples[0], suffix, out_path, out_size);
}

typedef struct {
    const char* label;
    const char* ini; /* a config the start loads first ("{in}" is the input file), or NULL for the command line alone */
    const char* args[10]; /* "{in}" is the input file */
    enum start_timing_input input;
    int file_rate_hz; /* the WAV header's rate */
    int want_sps;
    int want_center;
} start_timing_case;

/* @p text with every "{in}" replaced by @p in_path. */
static void
start_timing_fill(const char* text, const char* in_path, char* out, size_t out_size) {
    size_t n = 0;
    out[0] = '\0';
    while (*text != '\0' && n + 1U < out_size) {
        if (strncmp(text, "{in}", 4) == 0) {
            const int w = DSD_SNPRINTF(out + n, out_size - n, "%s", in_path);
            n += (w > 0 && (size_t)w < out_size - n) ? (size_t)w : 0U;
            text += 4;
            continue;
        }
        out[n++] = *text++;
        out[n] = '\0';
    }
}

/* The timing one case starts on: 0 with *@p sps and *@p center set, or -1 with the failure said. */
static int
start_timing_run(const start_timing_case* c, int* sps, int* center) {
    char in_path[1024] = "";
    char cfg_path[1024] = "";
    char ini[2048];
    if (c->input != START_TIMING_NO_FILE
        && start_timing_make_input(c->input, c->file_rate_hz, in_path, sizeof in_path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: start timing, %s: no input file\n", c->label);
        return -1;
    }
    if (c->ini != NULL) {
        start_timing_fill(c->ini, in_path, ini, sizeof ini);
        if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
            DSD_FPRINTF(stderr, "FAIL: start timing, %s: no config file\n", c->label);
            (void)remove(in_path);
            return -1;
        }
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static char storage[13][1100];
    char* argv[14] = {NULL};
    int argc = 0;
    DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    if (c->ini != NULL) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "--config");
        argv[argc] = storage[argc];
        argc++;
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", cfg_path);
        argv[argc] = storage[argc];
        argc++;
    }
    for (size_t a = 0; a < sizeof c->args / sizeof c->args[0] && c->args[a] != NULL; a++) {
        start_timing_fill(c->args[a], in_path, storage[argc], sizeof storage[argc]);
        argv[argc] = storage[argc];
        argc++;
    }

    int argc_effective = 0;
    int exit_rc = -1;
    int ok;
    if (c->ini != NULL) {
        ok = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &exit_rc) == DSD_BOOTSTRAP_CONTINUE;
    } else {
        ok = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc) == DSD_PARSE_CONTINUE;
    }
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: start timing, %s: the start was refused (exit_rc=%d)\n", c->label, exit_rc);
    } else if (c->input != START_TIMING_NO_FILE) {
        ok = openAudioInDevice(opts, state) == 0;
        if (!ok) {
            DSD_FPRINTF(stderr, "FAIL: start timing, %s: the input did not open\n", c->label);
        } else if (state->symbol_timing_rate_hz != dsd_opts_current_input_timing_rate(opts)) {
            DSD_FPRINTF(stderr, "FAIL: start timing, %s: the open recorded the timing at %d, the input runs at %d\n",
                        c->label, state->symbol_timing_rate_hz, dsd_opts_current_input_timing_rate(opts));
            ok = 0;
        }
        closeAudioInDevice(opts);
    } else if (state->symbol_timing_rate_hz != 48000) {
        DSD_FPRINTF(stderr, "FAIL: start timing, %s: the parse left the timing recorded at %d\n", c->label,
                    state->symbol_timing_rate_hz);
        ok = 0;
    }
    *sps = state->samplesPerSymbol;
    *center = state->symbolCenter;
    if (cfg_path[0] != '\0') {
        (void)remove(cfg_path);
    }
    if (in_path[0] != '\0') {
        (void)remove(in_path);
    }
    freeState(state);
    free(opts);
    free(state);
    return ok ? 0 : -1;
}

static int
start_timing_check(const start_timing_case* cases, size_t count) {
    int rc = 0;
    for (size_t i = 0; i < count; i++) {
        int sps = 0;
        int center = 0;
        if (start_timing_run(&cases[i], &sps, &center) != 0) {
            rc = 1;
            continue;
        }
        if (sps != cases[i].want_sps || center != cases[i].want_center) {
            DSD_FPRINTF(stderr, "FAIL: start timing, %s: %d/%d, want %d/%d\n", cases[i].label, sps, center,
                        cases[i].want_sps, cases[i].want_center);
            rc = 1;
        }
    }
    return rc;
}

#define START_TIMING_FILE_CFG(rate, decode)                                                                            \
    "[input]\nsource = \"file\"\nfile_path = \"{in}\"\nfile_sample_rate = " rate "\n[mode]\ndecode = \"" decode "\"\n"

/* What changed with issue #1027: each row gave another timing before it. */
static int
test_start_symbol_timing_follows_the_input(void) {
    static const start_timing_case k_cases[] = {
        /* -s is the rate of file, stdin, TCP and UDP audio: Pulse captures at 48 kHz and a radio times itself, so
           neither moves (it doubled the timing, and DMR on Pulse never synchronized). */
        {"-s on the default Pulse input", NULL, {"-fs", "-s", "96000"}, START_TIMING_NO_FILE, 0, 10, 4},
        {"-s after a named Pulse input",
         NULL,
         {"-fs", "-i", "pulse:mic", "-s", "96000"},
         START_TIMING_NO_FILE,
         0,
         10,
         4},
        {"-s before a named Pulse input", NULL, {"-s", "96000", "-i", "pulse", "-fs"}, START_TIMING_NO_FILE, 0, 10, 4},
        {"-s with no preset on Pulse", NULL, {"-s", "96000"}, START_TIMING_NO_FILE, 0, 10, 4},
        {"-s on an RTL-SDR input",
         NULL,
         {"-fs", "-s", "96000", "-i", "rtl:0:851.375M"},
         START_TIMING_NO_FILE,
         0,
         10,
         4},
        {"-s on an rtl_tcp input",
         NULL,
         {"-i", "rtltcp:127.0.0.1:1234", "-f2", "-s", "96000"},
         START_TIMING_NO_FILE,
         0,
         8,
         3},
        {"-s on an M17 UDP input",
         NULL,
         {"-s", "96000", "-i", "m17udp:127.0.0.1:17000"},
         START_TIMING_NO_FILE,
         0,
         10,
         4},
        {"a config's Pulse input and -s",
         "[input]\nsource = \"pulse\"\n[mode]\ndecode = \"dmr\"\n",
         {"-s", "96000"},
         START_TIMING_NO_FILE,
         0,
         10,
         4},
        {"a config file_path naming Pulse",
         "[input]\nsource = \"file\"\nfile_path = \"pulse\"\nfile_sample_rate = 96000\n",
         {NULL},
         START_TIMING_NO_FILE,
         0,
         10,
         4},
        /* A rate the open replaces (a WAV header's, a .rrc file's 48 kHz) costs no second rounding: 10 samples per
           symbol went to 2 at 11025 Hz and came back as 9. */
        {"-s 11025 and a 48 kHz header", NULL, {"-fs", "-s", "11025", "-i", "{in}"}, START_TIMING_WAV, 48000, 10, 4},
        {"-s 22050 and a 48 kHz header", NULL, {"-s", "22050", "-fs", "-i", "{in}"}, START_TIMING_WAV, 48000, 10, 4},
        {"-s 22050 and a 96 kHz header, NXDN48",
         NULL,
         {"-fi", "-s", "22050", "-i", "{in}"},
         START_TIMING_WAV,
         96000,
         40,
         18},
        {"-s 11025 and a .rrc file", NULL, {"-fz", "-s", "11025", "-i", "{in}"}, START_TIMING_RRC, 0, 10, 4},
        {"a config rate of 11025 and a 48 kHz header",
         START_TIMING_FILE_CFG("11025", "dmr"),
         {NULL},
         START_TIMING_WAV,
         48000,
         10,
         4},
        {"the same, NXDN48", START_TIMING_FILE_CFG("11025", "nxdn48"), {NULL}, START_TIMING_WAV, 48000, 20, 9},
        {"a config rate of 11025 and a .rrc file",
         START_TIMING_FILE_CFG("11025", "m17"),
         {NULL},
         START_TIMING_RRC,
         0,
         10,
         4},
        {"a config rate, -s 22050 and a 48 kHz header",
         START_TIMING_FILE_CFG("11025", "dmr"),
         {"-s", "22050"},
         START_TIMING_WAV,
         48000,
         10,
         4},
        /* A preset with one symbol rate starts on its own timing, never the last preset's (DMR after NXDN48 kept 20
           samples per symbol and never synchronized). */
        {"-fi -fs", NULL, {"-fi", "-fs", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-f2 -fs", NULL, {"-f2", "-fs", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fp -fs", NULL, {"-fp", "-fs", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fi -f1", NULL, {"-fi", "-f1", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fi -fy", NULL, {"-fi", "-fy", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fi -fz", NULL, {"-fi", "-fz", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fi -fx", NULL, {"-fi", "-fx", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fi -fd", NULL, {"-fi", "-fd", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fi -fs on Pulse", NULL, {"-i", "pulse", "-fi", "-fs"}, START_TIMING_NO_FILE, 0, 10, 4},
        {"a config's NXDN48 and -fs", "[mode]\ndecode = \"nxdn48\"\n", {"-fs"}, START_TIMING_NO_FILE, 0, 10, 4},
        {"a config's NXDN48 and -fs on a file",
         "[mode]\ndecode = \"nxdn48\"\n",
         {"-fs", "-i", "{in}"},
         START_TIMING_PCM,
         0,
         10,
         4},
        {"a config's NXDN48 at 96 kHz and -fs",
         START_TIMING_FILE_CFG("96000", "nxdn48"),
         {"-fs"},
         START_TIMING_PCM,
         0,
         20,
         8},
        /* NXDN96 runs at 4800 symbols/s: it started on NXDN48's 20 samples per symbol, where it never synchronized. */
        {"-fn", NULL, {"-fn", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fn at 96 kHz", NULL, {"-fn", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 8},
        {"a config's NXDN96", "[mode]\ndecode = \"nxdn96\"\n", {"-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fn then a multi-rate preset starts on the 4800 profile",
         NULL,
         {"-fn", "-fa", "-i", "{in}"},
         START_TIMING_PCM,
         0,
         10,
         4},
        /* AUTO and TDMA keep a start timing one of their decoders runs at, at every rate (at 96 kHz they used to
           replace -m2's with the 4800 default), and take the default when none does (they kept NXDN48's, TETRA's or
           ProVoice's at 48 kHz, which a modulation lock then held the hunt to). */
        {"-m2 -fa at 96 kHz", NULL, {"-m2", "-fa", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 16, 6},
        {"-m2 -ft at 96 kHz", NULL, {"-m2", "-ft", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 16, 6},
        {"-fi -ft", NULL, {"-fi", "-ft", "-mc", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fp -ft", NULL, {"-fp", "-ft", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-fT -fa", NULL, {"-fT", "-fa", "-mc", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        /* The last timing selector wins at 48 kHz as it did at every other rate: a preset after a manual selector, or
           after a preset that replaced one, sets its own (they kept -m2's 8/3 and NXDN48's 20/9). */
        {"-m2 -fs", NULL, {"-m2", "-fs", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-m2 -f1", NULL, {"-m2", "-f1", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-m3 -fi -fs", NULL, {"-m3", "-fi", "-fs", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        /* Each -s only replaces the rate: two of them used to rescale the timing twice (10, 2, then 9). */
        {"-s 11025 then 48000 on a file",
         NULL,
         {"-fs", "-s", "11025", "-s", "48000", "-i", "{in}"},
         START_TIMING_PCM,
         0,
         10,
         4},
    };
    return start_timing_check(k_cases, sizeof k_cases / sizeof k_cases[0]);
}

/* What stays as it was. */
static int
test_start_symbol_timing_controls(void) {
    static const start_timing_case k_cases[] = {
        {"-fs on a 48 kHz file", NULL, {"-fs", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-s 96000 before -i", NULL, {"-s", "96000", "-i", "{in}", "-fs"}, START_TIMING_PCM, 0, 20, 8},
        {"-s 96000 after -i", NULL, {"-i", "{in}", "-fs", "-s", "96000"}, START_TIMING_PCM, 0, 20, 8},
        {"a 96 kHz header alone", NULL, {"-fs", "-i", "{in}"}, START_TIMING_WAV, 96000, 20, 8},
        {"-s 96000 and a 48 kHz header", NULL, {"-fs", "-s", "96000", "-i", "{in}"}, START_TIMING_WAV, 48000, 10, 4},
        {"-s 8000 is brought to 48 kHz", NULL, {"-fp", "-s", "8000", "-i", "{in}"}, START_TIMING_PCM, 0, 5, 2},
        {"-s 44100", NULL, {"-fs", "-s", "44100", "-i", "{in}"}, START_TIMING_PCM, 0, 9, 4},
        {"a symbol capture at 96 kHz", NULL, {"-fs", "-s", "96000", "-i", "{in}"}, START_TIMING_SYM, 0, 20, 8},
        {"a config's 96 kHz file and -fp", START_TIMING_FILE_CFG("96000", "dmr"), {"-fp"}, START_TIMING_PCM, 0, 10, 4},
        {"a config's 96 kHz file and -m3", START_TIMING_FILE_CFG("96000", "dmr"), {"-m3"}, START_TIMING_PCM, 0, 20, 8},
        /* The manual selectors against presets, as before at 48 kHz (docs/cli.md). */
        {"-m3 -f2", NULL, {"-m3", "-f2", "-i", "{in}"}, START_TIMING_PCM, 0, 8, 3},
        {"-f2 -m3", NULL, {"-f2", "-m3", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-m2 -fa", NULL, {"-m2", "-fa", "-i", "{in}"}, START_TIMING_PCM, 0, 8, 3},
        {"-m2 -ft", NULL, {"-m2", "-ft", "-i", "{in}"}, START_TIMING_PCM, 0, 8, 3},
        {"-m3 -fs", NULL, {"-m3", "-fs", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        {"-m2 at 11025 Hz", NULL, {"-m2", "-s", "11025", "-i", "{in}"}, START_TIMING_PCM, 0, 2, 0},
        {"-m3 at 96 kHz", NULL, {"-m3", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 8},
        {"-f2 -m3 at 96 kHz", NULL, {"-f2", "-m3", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 8},
        /* A multi-rate preset has no timing of its own: the start profile chosen before it stays, which a modulation
           lock then holds the hunt to. */
        {"-f2 -fa -mq", NULL, {"-f2", "-fa", "-mq", "-i", "{in}"}, START_TIMING_PCM, 0, 8, 3},
        {"-f2 -ft -mq", NULL, {"-f2", "-ft", "-mq", "-i", "{in}"}, START_TIMING_PCM, 0, 8, 3},
        {"-fi -fa -mc", NULL, {"-fi", "-fa", "-mc", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 9},
        {"-fi -fa", NULL, {"-fi", "-fa", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 9},
        {"-fa", NULL, {"-fa", "-i", "{in}"}, START_TIMING_PCM, 0, 10, 4},
        /* At a rate other than 48 kHz these gave the last preset's timing already. */
        {"-fi -fs at 96 kHz", NULL, {"-fi", "-fs", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 8},
        {"-fi -ft -mg at 96 kHz", NULL, {"-fi", "-ft", "-mg", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 8},
        {"-fT -fa -mc at 96 kHz", NULL, {"-fT", "-fa", "-mc", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 8},
        {"-m3 -fi -fs at 96 kHz", NULL, {"-m3", "-fi", "-fs", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 8},
        {"-m2 -fs at 96 kHz", NULL, {"-m2", "-fs", "-s", "96000", "-i", "{in}"}, START_TIMING_PCM, 0, 20, 8},
    };
    return start_timing_check(k_cases, sizeof k_cases / sizeof k_cases[0]);
}

/* A replay request wins over a later -i (the parse restores it after the options): the -s meant for the file it does
   not open leaves the replay's timing alone, in either order. The timing was scaled for the file, and DMR in the replay
   never synchronized. */
static int
test_start_symbol_timing_under_a_replay_request(void) {
    char metadata_path[1024];
    char data_path[1024];
    if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: start timing under a replay: no I/Q fixture\n");
        return 1;
    }
    int rc = 0;
    for (int order = 0; order < 2; order++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            rc = 1;
            break;
        }
        initOpts(opts);
        initState(state);
        static char storage[9][1100];
        const char* const first[] = {"dsd-neo", "--iq-replay", metadata_path, "-i", "unused.wav", "-fs", "-s", "96000"};
        const char* const second[] = {"dsd-neo",    "-s",  "96000",       "-i",
                                      "unused.wav", "-fs", "--iq-replay", metadata_path};
        char* argv[9] = {NULL};
        for (int a = 0; a < 8; a++) {
            DSD_SNPRINTF(storage[a], sizeof storage[a], "%s", order == 0 ? first[a] : second[a]);
            argv[a] = storage[a];
        }
        int argc_effective = 0;
        int exit_rc = -1;
        const int parsed = dsd_parse_args(8, argv, opts, state, &argc_effective, &exit_rc);
#ifdef USE_RADIO
        if (parsed != DSD_PARSE_CONTINUE || !opts->iq_replay_requested || state->samplesPerSymbol != 10
            || state->symbolCenter != 4) {
            DSD_FPRINTF(stderr, "FAIL: start timing under a replay (order %d): rc=%d replay=%d %d/%d, want 10/4\n",
                        order, parsed, opts->iq_replay_requested, state->samplesPerSymbol, state->symbolCenter);
            rc = 1;
        }
#else
        (void)parsed; /* a build without the radio pipeline refuses the replay */
#endif
        freeState(state);
        free(opts);
        free(state);
    }
    (void)remove(metadata_path);
    (void)remove(data_path);
    return rc;
}

/* An embedding host may run again on the state of its last session, or start a new session on it. The state records
   the rate its timing is at, and each open converts from there: a run that only opens the input again converts
   nothing twice; a new start whose preset sets base timing starts from 48 kHz again; one that sets none carries the
   timing the last session left to the new input's rate, whatever -s said in between and also across a Pulse
   session, whose rate -s never was. */
static int
test_start_symbol_timing_on_a_reused_state(void) {
    char in_path[1024];
    if (start_timing_make_input(START_TIMING_PCM, 0, in_path, sizeof in_path) != 0) {
        DSD_FPRINTF(stderr, "FAIL: start timing on a reused state: no input file\n");
        return 1;
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        (void)remove(in_path);
        return 1;
    }
    initOpts(opts);
    initState(state);

    static const struct {
        const char* args[8]; /* NULL first: the same options run again, with no new parse */
        int want_sps;
        int want_center;
    } k_runs[] = {
        {{"dsd-neo", "-fs", "-s", "96000", "-i", "{in}"}, 20, 8},  /* the first session */
        {{NULL}, 20, 8},                                           /* run again as it is */
        {{"dsd-neo", "-fs", "-s", "96000", "-i", "{in}"}, 20, 8},  /* a new start that sets DMR's timing again */
        {{"dsd-neo", "-s", "96000", "-i", "{in}"}, 20, 8},         /* a new start with no preset, at the same rate */
        {{"dsd-neo", "-s", "48000", "-i", "{in}"}, 10, 4},         /* ... at another rate */
        {{"dsd-neo", "-s", "96000", "-fs", "-i", "{in}"}, 20, 8},  /* -s, then a preset's base timing */
        {{"dsd-neo", "-f2", "-s", "48000", "-i", "{in}"}, 8, 3},   /* a preset's base timing, which -s leaves */
        {{"dsd-neo", "-fs", "-s", "96000", "-i", "pulse"}, 10, 4}, /* Pulse: 48 kHz whatever -s says */
        {{"dsd-neo", "-i", "{in}"}, 20, 8},                        /* then the 96 kHz file, no preset */
        {{"dsd-neo", "-fs", "-s", "96000", "-i", "pulse"}, 10, 4},
        {{"dsd-neo", "-s", "48000", "-i", "{in}"}, 10, 4},         /* then a 48 kHz file */
        {{"dsd-neo", "-fi", "-s", "96000", "-i", "{in}"}, 40, 18}, /* NXDN48 at 96 kHz */
        {{"dsd-neo", "-ft", "-mc", "-i", "{in}"}, 20, 8},          /* then TDMA: no decoder of its runs at 2400 */
        {{"dsd-neo", "-fs", "-s", "44100", "-i", "{in}"}, 9, 4},
        /* then TDMA at another rate keeps DMR's profile as its 48 kHz values: 40, not 9 rounded again to 39 */
        {{"dsd-neo", "-ft", "-mc", "-s", "192000", "-i", "{in}"}, 40, 16},
    };

    int rc = 0;
    for (size_t r = 0; r < sizeof k_runs / sizeof k_runs[0]; r++) {
        static char storage[8][1100];
        char* argv[9] = {NULL};
        int argc = 0;
        for (; argc < 8 && k_runs[r].args[argc] != NULL; argc++) {
            start_timing_fill(k_runs[r].args[argc], in_path, storage[argc], sizeof storage[argc]);
            argv[argc] = storage[argc];
        }
        int argc_effective = 0;
        int exit_rc = -1;
        if (argc > 0 && dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc) != DSD_PARSE_CONTINUE) {
            DSD_FPRINTF(stderr, "FAIL: start timing on a reused state, run %zu: refused\n", r);
            rc = 1;
            break;
        }
        const int opened = openAudioInDevice(opts, state);
        closeAudioInDevice(opts);
        if (opened != 0 || state->samplesPerSymbol != k_runs[r].want_sps
            || state->symbolCenter != k_runs[r].want_center) {
            DSD_FPRINTF(stderr, "FAIL: start timing on a reused state, run %zu: open=%d %d/%d, want %d/%d\n", r, opened,
                        state->samplesPerSymbol, state->symbolCenter, k_runs[r].want_sps, k_runs[r].want_center);
            rc = 1;
        }
    }
    (void)remove(in_path);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

static int
test_trunk_scan_long_options_parse(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--trunk-scan";
    char arg2[] = "targets.csv";
    char arg3[] = "--trunk-scan-dwell-ms";
    char arg4[] = "500";
    char arg5[] = "--trunk-scan-activity-hold-ms=800";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(6, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE || opts->trunk_scan_enabled != 1
        || strcmp(opts->trunk_scan_lists[0].path, "targets.csv") != 0 || opts->trunk_scan_idle_dwell_ms != 500
        || opts->trunk_scan_activity_hold_ms != 800) {
        DSD_FPRINTF(stderr, "trunk scan long option parse mismatch rc=%d enabled=%d targets=%s dwell=%d hold=%d\n", rc,
                    opts->trunk_scan_enabled, opts->trunk_scan_lists[0].path, opts->trunk_scan_idle_dwell_ms,
                    opts->trunk_scan_activity_hold_ms);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* A token that reads like a one-shot option is still a token: the run is not taken for --print-config, so an explicit
   --trunk-scan still disowns the channel map and P25 band plan a config file would otherwise hand down. */
static int
test_trunk_scan_api_token_is_not_a_one_shot(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "inherited_channels.csv");
    DSD_SNPRINTF(opts->p25_bandplan_in_file, sizeof opts->p25_bandplan_in_file, "%s", "inherited_bandplan.csv");

    char arg0[] = "dsd-neo";
    char arg1[] = "--trunk-scan";
    char arg2[] = "targets.csv";
    char arg3[] = "--api-token";
    char arg4[] = "--print-config";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    const int rc = dsd_parse_args(5, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_PARSE_CONTINUE || opts->trunk_scan_enabled != 1 || opts->chan_in_file[0] != '\0'
        || opts->p25_bandplan_in_file[0] != '\0' || strcmp(opts->api_token, "--print-config") != 0) {
        DSD_FPRINTF(stderr, "token reading as --print-config: rc=%d trunk_scan=%d chan=%s bandplan=%s\n", rc,
                    opts->trunk_scan_enabled, opts->chan_in_file, opts->p25_bandplan_in_file);
        test_rc = 1;
    }

    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_trunk_scanner_option_order(void) {
    int failed = 0;
    for (int trunk_last = 0; trunk_last <= 1; ++trunk_last) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        initOpts(&opts);
        initState(&state);
        char program[] = "dsd-neo";
        char trunk[] = "-T";
        char scanner[] = "-Y";
        char* argv[] = {program, trunk_last ? scanner : trunk, trunk_last ? trunk : scanner, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_parse_args(3, argv, &opts, &state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || opts.trunk_enable != trunk_last || opts.scanner_mode != !trunk_last) {
            DSD_FPRINTF(stderr, "-T/-Y order: trunk_last=%d rc=%d trunk=%d scanner=%d\n", trunk_last, rc,
                        opts.trunk_enable, opts.scanner_mode);
            failed = 1;
        }
        freeState(&state);
    }
    return failed;
}

static int
test_trunk_scan_still_refuses_scanner_after_trunk(void) {
    /* Long options apply before the short-option loop, so -Y still refuses an active --trunk-scan
     * even though a later -T clears scanner mode: the conflict check is unchanged by that rule. */
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    initOpts(&opts);
    initState(&state);
    char arg0[] = "dsd-neo";
    char arg1[] = "-Y";
    char arg2[] = "-T";
    char arg3[] = "--trunk-scan";
    char arg4[] = "targets.csv";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    const int rc = dsd_parse_args(5, argv, &opts, &state, &argc_effective, &exit_rc);
    int test_rc = 0;
    if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
        DSD_FPRINTF(stderr, "-Y -T --trunk-scan: rc=%d exit=%d trunk=%d scanner=%d trunk_scan=%d\n", rc, exit_rc,
                    opts.trunk_enable, opts.scanner_mode, opts.trunk_scan_enabled);
        test_rc = 1;
    }
    freeState(&state);
    return test_rc;
}

static int
test_trunk_scan_conflicts_with_scanner_mode(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--trunk-scan";
    char arg2[] = "targets.csv";
    char arg3[] = "-Y";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(4, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = (rc == DSD_PARSE_ERROR && exit_rc == 1) ? 0 : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected trunk scan/-Y conflict, got rc=%d exit=%d\n", rc, exit_rc);
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_trunk_scan_rejects_global_channel_map(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--trunk-scan=targets.csv";
    char arg2[] = "-C";
    char arg3[] = "chan.csv";
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(4, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = (rc == DSD_PARSE_ERROR && exit_rc == 1 && opts->chan_in_file[0] == '\0') ? 0 : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected trunk scan/-C conflict before import, rc=%d exit=%d chan=%s\n", rc, exit_rc,
                    opts->chan_in_file);
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* Issue #697: parse @p argc words after "dsd-neo" over @p opts (initOpts() first, then @p inherit), stderr kept. */
static int
parse_trunk_scan_lists(int argc, char** words, void (*inherit)(dsd_opts*), dsd_opts** out_opts, int* exit_rc, char* err,
                       size_t err_size) {
    *out_opts = NULL;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    char arg0[] = "dsd-neo";
    char* argv[16] = {arg0};
    if (!opts || !state || argc >= 15) {
        free(opts);
        free(state);
        return -1;
    }
    for (int i = 0; i < argc; i++) {
        argv[i + 1] = words[i];
    }
    initOpts(opts);
    initState(state);
    if (inherit != NULL) {
        inherit(opts);
    }
    int argc_effective = 0;
    *exit_rc = 0;
    const int rc = parse_args_capture_stderr(argc + 1, argv, opts, state, &argc_effective, exit_rc, err, err_size);
    freeState(state);
    free(state);
    *out_opts = opts;
    return rc;
}

static int
expect_trunk_scan_lists(const char* what, const dsd_opts* opts, const char* const* paths, const int* off, int count) {
    int bad = opts->trunk_scan_enabled != 1 || opts->trunk_scan_list_count != count;
    for (int i = 0; !bad && i < count; i++) {
        bad = strcmp(opts->trunk_scan_lists[i].path, paths[i]) != 0 || opts->trunk_scan_lists[i].start_off != off[i];
    }
    if (bad) {
        DSD_FPRINTF(stderr, "%s: enabled=%d count=%d first=%s\n", what, opts->trunk_scan_enabled,
                    opts->trunk_scan_list_count, opts->trunk_scan_lists[0].path);
    }
    return bad;
}

static void
inherit_two_lists(dsd_opts* opts) {
    opts->trunk_scan_enabled = 1;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", "inherited-1.csv");
    DSD_SNPRINTF(opts->trunk_scan_lists[1].path, sizeof opts->trunk_scan_lists[1].path, "%s", "inherited-2.csv");
    opts->trunk_scan_lists[1].start_off = 1U;
    opts->trunk_scan_list_count = 2;
}

static void
inherit_gapped_lists(dsd_opts* opts) {
    opts->trunk_scan_enabled = 1;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", "a.csv");
    DSD_SNPRINTF(opts->trunk_scan_lists[2].path, sizeof opts->trunk_scan_lists[2].path, "%s", "c.csv");
    opts->trunk_scan_list_count = 3;
}

static void
inherit_every_list_off(dsd_opts* opts) {
    opts->trunk_scan_enabled = 1;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", "a.csv");
    opts->trunk_scan_lists[0].start_off = 1U;
    opts->trunk_scan_list_count = 1;
}

/* Issue #697: every --trunk-scan and --trunk-scan-off adds a list, in command-line order; a second
   --trunk-scan used to replace the first. The command line's lists replace the config's as a whole. */
static int
test_trunk_scan_lists_accumulate_in_order(void) {
    int rc = 0;
    char a1[] = "--trunk-scan", a2[] = "a.csv", a3[] = "--trunk-scan=b.csv", a4[] = "--trunk-scan-off";
    char a5[] = "c.csv", a6[] = "--trunk-scan-off=d.csv";
    char* words[] = {a1, a2, a3, a4, a5, a6};
    dsd_opts* opts = NULL;
    int exit_rc = 0;
    char err[1024];
    int parsed = parse_trunk_scan_lists(6, words, NULL, &opts, &exit_rc, err, sizeof err);
    static const char* const four[] = {"a.csv", "b.csv", "c.csv", "d.csv"};
    static const int four_off[] = {0, 0, 1, 1};
    if (parsed != DSD_PARSE_CONTINUE
        || (opts && expect_trunk_scan_lists("four lists in order", opts, four, four_off, 4))) {
        DSD_FPRINTF(stderr, "four lists: rc=%d %s\n", parsed, err);
        rc = 1;
    }
    free(opts);
    opts = NULL;

    char b1[] = "--trunk-scan-off", b2[] = "z.csv", b3[] = "--trunk-scan", b4[] = "a.csv";
    char* replace[] = {b1, b2, b3, b4};
    parsed = parse_trunk_scan_lists(4, replace, inherit_two_lists, &opts, &exit_rc, err, sizeof err);
    static const char* const two[] = {"z.csv", "a.csv"};
    static const int two_off[] = {1, 0};
    if (parsed != DSD_PARSE_CONTINUE
        || (opts && expect_trunk_scan_lists("CLI replaces config lists", opts, two, two_off, 2))) {
        DSD_FPRINTF(stderr, "replace inherited: rc=%d %s\n", parsed, err);
        rc = 1;
    }
    free(opts);
    return rc;
}

static int
expect_trunk_scan_lists_refused(const char* what, int argc, char** words, void (*inherit)(dsd_opts*),
                                const char* want) {
    dsd_opts* opts = NULL;
    int exit_rc = 0;
    char err[2048];
    const int parsed = parse_trunk_scan_lists(argc, words, inherit, &opts, &exit_rc, err, sizeof err);
    free(opts);
    if (parsed != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, want) == NULL) {
        DSD_FPRINTF(stderr, "%s: rc=%d exit=%d, wanted \"%s\"\n%s\n", what, parsed, exit_rc, want, err);
        return 1;
    }
    return 0;
}

/* A ninth list, the same path twice, an empty path, a missing value and a start with every list off are refused; so
   are a gap and an all-off set a config handed down. */
static int
test_trunk_scan_lists_refusals(void) {
    int rc = 0;
    char* nine_joined[9];
    char joined_words[9][32];
    for (int i = 0; i < 9; i++) {
        DSD_SNPRINTF(joined_words[i], sizeof joined_words[i], "--trunk-scan=list%d.csv", i + 1);
        nine_joined[i] = joined_words[i];
    }
    rc |= expect_trunk_scan_lists_refused("ninth list", 9, nine_joined, NULL, "at most 8 trunk-scan lists");

    char d1[] = "--trunk-scan", d2[] = "a.csv", d3[] = "--trunk-scan-off=a.csv";
    char* twice[] = {d1, d2, d3};
    rc |= expect_trunk_scan_lists_refused("same path twice", 3, twice, NULL,
                                          "--trunk-scan-off: a.csv is trunk-scan list 1 already");

    char o1[] = "--trunk-scan-off", o2[] = "a.csv", o3[] = "--trunk-scan-off=b.csv";
    char* all_off[] = {o1, o2, o3};
    rc |= expect_trunk_scan_lists_refused("every list off", 3, all_off, NULL, "every trunk-scan list starts off");

    char e1[] = "--trunk-scan-off=";
    char* empty[] = {e1};
    rc |= expect_trunk_scan_lists_refused("empty path", 1, empty, NULL, "--trunk-scan-off requires a target CSV path");

    char m1[] = "--trunk-scan", m2[] = "a.csv", m3[] = "--trunk-scan-off";
    char* missing[] = {m1, m2, m3};
    rc |= expect_trunk_scan_lists_refused("missing value", 3, missing, NULL,
                                          "--trunk-scan-off requires a target CSV path");

    rc |= expect_trunk_scan_lists_refused("inherited gap", 0, NULL, inherit_gapped_lists,
                                          "trunk-scan list 2 has no target CSV");
    rc |= expect_trunk_scan_lists_refused("inherited all off", 0, NULL, inherit_every_list_off,
                                          "every trunk-scan list starts off");
    return rc;
}

/* Issue #644: --trunk-scan-hold names the target a trunk scan starts held on, in either spelling, beside the command
   line's lists or a config's; which target it is waits for the lists to load (ENGINE_TRUNK_SCAN). */
static int
test_trunk_scan_hold_is_stored(void) {
    int rc = 0;
    char a1[] = "--trunk-scan", a2[] = "a.csv", a3[] = "--trunk-scan-hold", a4[] = "-county p25";
    char* words[] = {a1, a2, a3, a4};
    dsd_opts* opts = NULL;
    int exit_rc = 0;
    char err[1024];
    int parsed = parse_trunk_scan_lists(4, words, NULL, &opts, &exit_rc, err, sizeof err);
    if (parsed != DSD_PARSE_CONTINUE || !opts || strcmp(opts->trunk_scan_hold_id, "-county p25") != 0) {
        DSD_FPRINTF(stderr, "hold beside a list: rc=%d id=\"%s\" %s\n", parsed, opts ? opts->trunk_scan_hold_id : "",
                    err);
        rc = 1;
    }
    free(opts);
    opts = NULL;

    char b1[] = "--trunk-scan-hold=fire";
    char* joined[] = {b1};
    parsed = parse_trunk_scan_lists(1, joined, inherit_two_lists, &opts, &exit_rc, err, sizeof err);
    if (parsed != DSD_PARSE_CONTINUE || !opts || strcmp(opts->trunk_scan_hold_id, "fire") != 0) {
        DSD_FPRINTF(stderr, "hold over a config's lists: rc=%d id=\"%s\" %s\n", parsed,
                    opts ? opts->trunk_scan_hold_id : "", err);
        rc = 1;
    }
    free(opts);
    return rc;
}

/* Issue #644: --trunk-scan-hold without a trunk scan is refused, and so are an empty id, a missing one and one that
   does not fit a target id. */
static int
test_trunk_scan_hold_refusals(void) {
    int rc = 0;
    static const char k_needs[] =
        "--trunk-scan-hold needs a trunk scan: give --trunk-scan <targets.csv>, or a config with [trunk_scan] lists";
    char n1[] = "--trunk-scan-hold", n2[] = "fire";
    char* alone[] = {n1, n2};
    rc |= expect_trunk_scan_lists_refused("hold without a trunk scan", 2, alone, NULL, k_needs);

    char y1[] = "-Y", y2[] = "--trunk-scan-hold=fire";
    char* scanner[] = {y1, y2};
    rc |= expect_trunk_scan_lists_refused("hold with -Y", 2, scanner, NULL, k_needs);

    char e1[] = "--trunk-scan", e2[] = "a.csv", e3[] = "--trunk-scan-hold=";
    char* empty[] = {e1, e2, e3};
    rc |= expect_trunk_scan_lists_refused("empty hold id", 3, empty, NULL, "--trunk-scan-hold requires a target id");

    char m1[] = "--trunk-scan", m2[] = "a.csv", m3[] = "--trunk-scan-hold";
    char* missing[] = {m1, m2, m3};
    rc |=
        expect_trunk_scan_lists_refused("missing hold id", 3, missing, NULL, "--trunk-scan-hold requires a target id");

    const dsd_opts* o = NULL;
    char long_id[sizeof o->trunk_scan_hold_id + 1U];
    DSD_MEMSET(long_id, 'x', sizeof long_id - 1U);
    long_id[sizeof long_id - 1U] = '\0';
    char l1[] = "--trunk-scan", l2[] = "a.csv", l3[] = "--trunk-scan-hold";
    char* too_long[] = {l1, l2, l3, long_id};
    rc |= expect_trunk_scan_lists_refused("hold id too long", 4, too_long, NULL,
                                          "--trunk-scan-hold target id is too long");
    /* The longest id a target can have fits. */
    long_id[sizeof long_id - 2U] = '\0';
    dsd_opts* opts = NULL;
    int exit_rc = 0;
    char err[1024];
    const int parsed = parse_trunk_scan_lists(4, too_long, NULL, &opts, &exit_rc, err, sizeof err);
    if (parsed != DSD_PARSE_CONTINUE || !opts || strcmp(opts->trunk_scan_hold_id, long_id) != 0) {
        DSD_FPRINTF(stderr, "a %zu-byte hold id: rc=%d %s\n", strlen(long_id), parsed, err);
        rc = 1;
    }
    free(opts);
    return rc;
}

/* Issue #644: options set up by initOpts() start with no hold, whatever the memory held before. */
static int
test_trunk_scan_hold_starts_empty(void) {
    dsd_opts* opts = (dsd_opts*)malloc(sizeof(dsd_opts));
    if (!opts) {
        return 1;
    }
    DSD_MEMSET(opts, 0xA5, sizeof *opts);
    initOpts(opts);
    const int rc = opts->trunk_scan_hold_id[0] != '\0' || opts->trunk_scan_off_by_cli != 0;
    if (rc) {
        DSD_FPRINTF(stderr, "initOpts left a hold id or a scan the command line turned off\n");
    }
    free(opts);
    return rc;
}

/* Issue #644: --trunk-scan-hold's id may read like an option: the pre-scan for the config one-shots steps over it, in
   either spelling, so an id "--print-config" is an id, and a hold without a trunk scan is still refused. */
static int
test_trunk_scan_hold_id_is_never_an_option(void) {
    static const char k_needs[] =
        "--trunk-scan-hold needs a trunk scan: give --trunk-scan <targets.csv>, or a config with [trunk_scan] lists";
    int rc = 0;
    char s1[] = "--trunk-scan-hold", s2[] = "--print-config";
    char* separate[] = {s1, s2};
    rc |= expect_trunk_scan_lists_refused("hold id --print-config", 2, separate, NULL, k_needs);
    char j1[] = "--trunk-scan-hold=--print-config";
    char* joined[] = {j1};
    rc |= expect_trunk_scan_lists_refused("hold id =--print-config", 1, joined, NULL, k_needs);
    return rc;
}

/* Issue #697: a config's lists reach the session through the bootstrap; --trunk-scan-off, like --trunk-scan, takes
   the inherited scan off before the command line's lists replace them. */
static int
bootstrap_trunk_scan_lists(int argc, char** argv, dsd_opts* opts, int* exit_rc) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!state) {
        return -1;
    }
    initOpts(opts);
    initState(state);
    int argc_effective = 0;
    *exit_rc = -1;
    const int rc = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, exit_rc);
    freeState(state);
    free(state);
    return rc;
}

static int
test_bootstrap_trunk_scan_lists_from_config_and_cli(void) {
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"a.csv\"\n"
                             "targets_csv_2 = \"x.csv\"\n"
                             "lists_off = 2\n";
    char cfg_path[1024];
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!opts || test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        free(opts);
        return 1;
    }
    int rc = 0;
    char arg0[] = "dsd-neo", arg1[] = "--config", arg2[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* config_only[] = {arg0, arg1, arg2, NULL};
    int exit_rc = 0;
    int boot = bootstrap_trunk_scan_lists(3, config_only, opts, &exit_rc);
    static const char* const inherited[] = {"a.csv", "x.csv"};
    static const int inherited_off[] = {0, 1};
    if (boot != DSD_BOOTSTRAP_CONTINUE || expect_trunk_scan_lists("config lists", opts, inherited, inherited_off, 2)) {
        DSD_FPRINTF(stderr, "config lists: rc=%d exit=%d\n", boot, exit_rc);
        rc = 1;
    }

    char arg3[] = "--trunk-scan-off", arg4[] = "b.csv", arg5[] = "--trunk-scan=c.csv";
    char* with_cli[] = {arg0, arg1, arg2, arg3, arg4, arg5, NULL};
    boot = bootstrap_trunk_scan_lists(6, with_cli, opts, &exit_rc);
    static const char* const cli[] = {"b.csv", "c.csv"};
    static const int cli_off[] = {1, 0};
    if (boot != DSD_BOOTSTRAP_CONTINUE || expect_trunk_scan_lists("CLI lists over config", opts, cli, cli_off, 2)) {
        DSD_FPRINTF(stderr, "CLI lists over config: rc=%d exit=%d\n", boot, exit_rc);
        rc = 1;
    }
    (void)remove(cfg_path);
    free(opts);
    return rc;
}

/* Run the bootstrap over a config @p ini and the words @p words (at most 3), stderr kept in @p err. */
static int
bootstrap_hold_case(const char* ini, int count, const char* const* words, dsd_opts* opts, int* exit_rc, char* err,
                    size_t err_size) {
    err[0] = '\0';
    char cfg_path[1024];
    if (count > 3 || test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        return -1;
    }
    char arg0[] = "dsd-neo", arg1[] = "--config";
    char text[3][64];
    char* argv[7] = {arg0, arg1, cfg_path};
    for (int i = 0; i < count; i++) {
        DSD_SNPRINTF(text[i], sizeof text[i], "%s", words[i]);
        argv[3 + i] = text[i];
    }
    dsd_test_capture_stderr cap;
    int boot = -1;
    if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_hold") == 0) {
        boot = bootstrap_trunk_scan_lists(3 + count, argv, opts, exit_rc);
        if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, err, err_size) != 0) {
            boot = -1;
        }
        (void)remove(cap.path);
    }
    (void)remove(cfg_path);
    return boot;
}

/* Issue #644: under a config's trunk scan, a --trunk-scan-hold id that reads like an option, in either spelling, is
   the id: it neither turns the config's scan off ("--trunk-scan") nor runs a config one-shot ("--print-config").
   Without a trunk scan the refusal names why there is none: an option of this command line turned the config's scan
   off, or the config's lists are off. */
static int
test_bootstrap_trunk_scan_hold(void) {
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    static const char on_ini[] = "[trunk_scan]\n"
                                 "enabled = true\n"
                                 "targets_csv = \"a.csv\"\n"
                                 "targets_csv_2 = \"x.csv\"\n";
    static const char off_ini[] = "[trunk_scan]\n"
                                  "enabled = false\n"
                                  "targets_csv = \"a.csv\"\n";

    static const struct {
        const char* words[2];
        int count;
        const char* id;
    } ids[] = {
        {{"--trunk-scan-hold", "--trunk-scan"}, 2, "--trunk-scan"},
        {{"--trunk-scan-hold=--trunk-scan", NULL}, 1, "--trunk-scan"},
        {{"--trunk-scan-hold", "--print-config"}, 2, "--print-config"},
        {{"--trunk-scan-hold=--print-config", NULL}, 1, "--print-config"},
    };

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!opts) {
        return 1;
    }
    int rc = 0;
    char err[4096];
    int exit_rc = 0;
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        const int boot = bootstrap_hold_case(on_ini, ids[i].count, ids[i].words, opts, &exit_rc, err, sizeof err);
        if (boot != DSD_BOOTSTRAP_CONTINUE || opts->trunk_scan_enabled != 1 || opts->trunk_scan_list_count != 2
            || strcmp(opts->trunk_scan_hold_id, ids[i].id) != 0) {
            DSD_FPRINTF(stderr, "hold id %s (%d words): rc=%d exit=%d enabled=%d id=\"%s\"\n%s\n", ids[i].id,
                        ids[i].count, boot, exit_rc, opts->trunk_scan_enabled, opts->trunk_scan_hold_id, err);
            rc = 1;
        }
    }

    static const struct {
        const char* ini;
        const char* words[2];
        int count;
        const char* want;
    } refusals[] = {
        {
            on_ini,
            {"-T", "--trunk-scan-hold=fire"},
            2,
            "--trunk-scan-hold needs a trunk scan: an option on this command line (such as -T, -Y or -i) "
            "turned off the config's trunk scan; drop it, or give --trunk-scan <targets.csv>",
        },
        {
            off_ini,
            {"--trunk-scan-hold=fire", NULL},
            1,
            "--trunk-scan-hold needs a trunk scan: the config's [trunk_scan] lists are off (enabled = false); set "
            "enabled = true, or give --trunk-scan <targets.csv>",
        },
    };

    for (size_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++) {
        const int boot =
            bootstrap_hold_case(refusals[i].ini, refusals[i].count, refusals[i].words, opts, &exit_rc, err, sizeof err);
        if (boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || strstr(err, refusals[i].want) == NULL) {
            DSD_FPRINTF(stderr, "hold refusal %zu: rc=%d exit=%d, wanted \"%s\"\n%s\n", i, boot, exit_rc,
                        refusals[i].want, err);
            rc = 1;
        }
    }
    free(opts);
    return rc;
}

static int
test_trunk_scan_cli_clears_inherited_channel_map(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "inherited.csv");
    opts->chan_in_file[sizeof opts->chan_in_file - 1] = '\0';

    char arg0[] = "dsd-neo";
    char arg1[] = "--trunk-scan";
    char arg2[] = "targets.csv";
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = (rc == DSD_PARSE_CONTINUE && opts->trunk_scan_enabled == 1
                   && strcmp(opts->trunk_scan_lists[0].path, "targets.csv") == 0 && opts->chan_in_file[0] == '\0')
                      ? 0
                      : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected explicit trunk scan to clear inherited channel map, rc=%d enabled=%d chan=%s\n",
                    rc, opts->trunk_scan_enabled, opts->chan_in_file);
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_trunk_scan_inherited_state_rejects_invalid_runtime_combinations(void) {
    int test_rc = 0;

    for (int scenario = 0; scenario < 3; scenario++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        opts->trunk_scan_enabled = 1;
        if (scenario == 0) {
            opts->scanner_mode = 1;
            DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", "targets.csv");
            opts->trunk_scan_list_count = 1;
        } else if (scenario == 1) {
            DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", "targets.csv");
            opts->trunk_scan_list_count = 1;
            DSD_SNPRINTF(opts->chan_in_file, sizeof opts->chan_in_file, "%s", "global_channels.csv");
        }

        char arg0[] = "dsd-neo";
        char* argv[] = {arg0, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(1, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
            DSD_FPRINTF(stderr, "expected inherited trunk-scan scenario %d to fail, got rc=%d exit_rc=%d\n", scenario,
                        rc, exit_rc);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    return test_rc;
}

static int
test_src_csv_long_option_parse(void) {
    int test_rc = 0;

    for (int shape = 0; shape < 2; shape++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);

        char csv_path[1024];
        if (test_create_temp_csv_with_contents("id,name,tags\n1201,Unit 1201,Ops\n", csv_path, sizeof csv_path) != 0) {
            freeState(state);
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "failed to create temp band plan csv\n");
            return 1;
        }

        char arg0[] = "dsd-neo";
        char arg1[] = "--src-csv";
        char arg_eq[1200];
        DSD_SNPRINTF(arg_eq, sizeof arg_eq, "--src-csv=%s", csv_path);
        char* argv_pair[] = {arg0, arg1, csv_path, NULL};
        char* argv_eq[] = {arg0, arg_eq, NULL};
        char** argv = (shape == 0) ? argv_pair : argv_eq;
        int argc = (shape == 0) ? 3 : 2;

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE) {
            DSD_FPRINTF(stderr, "shape %d: expected rc=%d, got %d (exit_rc=%d)\n", shape, DSD_PARSE_CONTINUE, rc,
                        exit_rc);
            test_rc = 1;
        }
        if (strcmp(opts->src_in_file, csv_path) != 0) {
            DSD_FPRINTF(stderr, "shape %d: expected src_in_file=%s, got \"%s\"\n", shape, csv_path, opts->src_in_file);
            test_rc = 1;
        }
        char name[50];
        if (!dsd_source_alias_loaded(state) || dsd_source_alias_count(state) != 1
            || !dsd_source_alias_lookup(state, 1201, name, sizeof name) || strcmp(name, "Unit 1201") != 0) {
            DSD_FPRINTF(stderr, "source alias import failed for shape %d\n", shape);
            test_rc = 1;
        }

        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_src_csv_missing_file_returns_error(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    DSD_SNPRINTF(opts->src_in_file, sizeof opts->src_in_file, "%s", "inherited.csv");

    char arg0[] = "dsd-neo";
    char arg1[] = "--src-csv=dsdneo_missing_source_file.csv";
    char* argv[] = {arg0, arg1, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc =
        (rc == DSD_PARSE_ERROR && exit_rc == 1 && opts->src_in_file[0] == '\0' && !dsd_source_alias_loaded(state)) ? 0
                                                                                                                   : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected missing --src-csv file to fail, rc=%d exit=%d file=%s rows=%d\n", rc, exit_rc,
                    opts->src_in_file, dsd_source_alias_loaded(state));
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_src_csv_missing_value_returns_error(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--src-csv";
    char* argv[] = {arg0, arg1, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = (rc == DSD_PARSE_ERROR && exit_rc == 1) ? 0 : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected bare --src-csv to fail, rc=%d exit=%d\n", rc, exit_rc);
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_src_csv_allowed_with_trunk_scan(void) {
    int test_rc = 0;

    /* Global source aliases are allowed in either argument order. */
    for (int order = 0; order < 2; order++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char csv_path[1024];
        if (test_create_temp_csv_with_contents("id,name,tags\n1201,Unit 1201,Ops\n", csv_path, sizeof csv_path) != 0) {
            freeState(state);
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "failed to create temp band plan csv\n");
            return 1;
        }

        char arg0[] = "dsd-neo";
        char arg_scan[] = "--trunk-scan=targets.csv";
        char arg_plan[1200];
        DSD_SNPRINTF(arg_plan, sizeof arg_plan, "--src-csv=%s", csv_path);
        char* argv_a[] = {arg0, arg_scan, arg_plan, NULL};
        char* argv_b[] = {arg0, arg_plan, arg_scan, NULL};
        char** argv = (order == 0) ? argv_a : argv_b;

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || opts->trunk_scan_enabled != 1 || strcmp(opts->src_in_file, csv_path) != 0
            || !dsd_source_alias_loaded(state)) {
            DSD_FPRINTF(stderr, "expected source list with trunk scan, order=%d rc=%d exit=%d\n", order, rc, exit_rc);
            test_rc = 1;
        }

        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* --dmr-chan-overrides (discussion #900 F3): both spellings keep the path for the decoder, which applies the file over
   the channel map at start; the parse itself applies nothing. */
static int
test_dmr_chan_overrides_long_option_parse(void) {
    int test_rc = 0;
    for (int shape = 0; shape < 2; shape++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char csv_path[1024];
        if (test_create_temp_csv_with_contents("lpcn,frequency_hz\n12,451137500\n", csv_path, sizeof csv_path) != 0) {
            freeState(state);
            free(opts);
            free(state);
            return 1;
        }
        char arg0[] = "dsd-neo";
        char arg1[] = "--dmr-chan-overrides";
        char arg_eq[1200];
        DSD_SNPRINTF(arg_eq, sizeof arg_eq, "--dmr-chan-overrides=%s", csv_path);
        char* argv_pair[] = {arg0, arg1, csv_path, NULL};
        char* argv_eq[] = {arg0, arg_eq, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_parse_args(shape == 0 ? 3 : 2, shape == 0 ? argv_pair : argv_eq, opts, state,
                                      &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || strcmp(opts->dmr_chan_overrides_file, csv_path) != 0
            || dmr_t3_overlay_count(state) != 0U || state->trunk_chan_map[12] != 0) {
            DSD_FPRINTF(stderr, "--dmr-chan-overrides shape %d: rc=%d exit=%d file=\"%s\"\n", shape, rc, exit_rc,
                        opts->dmr_chan_overrides_file);
            test_rc = 1;
        }
        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* A repeated --dmr-chan-overrides keeps the last one, in either spelling and either order, so the
   app's saved channels, put after every option the user typed, are the file the decoder reads. */
static int
test_dmr_chan_overrides_last_wins(void) {
    static const char k_first[] = "dsdneo_overrides_first.csv";
    static const char k_last[] = "dsdneo_overrides_last.csv";
    char arg0[] = "dsd-neo";
    char arg_bare[] = "--dmr-chan-overrides";
    char arg_first_value[] = "dsdneo_overrides_first.csv";
    char arg_last_value[] = "dsdneo_overrides_last.csv";
    char arg_first_eq[] = "--dmr-chan-overrides=dsdneo_overrides_first.csv";
    char arg_last_eq[] = "--dmr-chan-overrides=dsdneo_overrides_last.csv";
    char* argv_pair_eq[] = {arg0, arg_bare, arg_first_value, arg_last_eq, NULL};
    char* argv_eq_pair[] = {arg0, arg_first_eq, arg_bare, arg_last_value, NULL};
    char* argv_pairs[] = {arg0, arg_bare, arg_first_value, arg_bare, arg_last_value, NULL};

    struct {
        char** argv;
        int argc;
    } cases[] = {{argv_pair_eq, 4}, {argv_eq_pair, 4}, {argv_pairs, 5}};

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_parse_args(cases[i].argc, cases[i].argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || strcmp(opts->dmr_chan_overrides_file, k_last) != 0
            || strcmp(opts->dmr_chan_overrides_file, k_first) == 0) {
            DSD_FPRINTF(stderr, "--dmr-chan-overrides twice (case %zu): rc=%d exit=%d file=\"%s\"\n", i, rc, exit_rc,
                        opts->dmr_chan_overrides_file);
            test_rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* --profile's name is the next argument whatever it starts with, as bootstrap reads it before the parser runs: a profile
   named "--" ends no options, so a --dmr-chan-overrides after it is kept (the app puts the saved system's channels
   there), and one named "--print-config" is no one-shot, so a hold without a trunk scan is still refused. */
static int
test_profile_value_is_a_value(void) {
    int test_rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[] = "--profile";
    char arg2[] = "--";
    char arg3[] = "--dmr-chan-overrides";
    char arg4[] = "dsdneo_profile_overrides.csv";
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    const int rc = dsd_parse_args(5, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_PARSE_CONTINUE || strcmp(opts->dmr_chan_overrides_file, arg4) != 0) {
        DSD_FPRINTF(stderr, "--profile -- --dmr-chan-overrides: rc=%d exit=%d file=\"%s\"\n", rc, exit_rc,
                    opts->dmr_chan_overrides_file);
        test_rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);

    char h1[] = "--profile", h2[] = "--print-config", h3[] = "--trunk-scan-hold", h4[] = "fire";
    char* hold[] = {h1, h2, h3, h4};
    test_rc |= expect_trunk_scan_lists_refused(
        "hold after a profile named --print-config", 4, hold, NULL,
        "--trunk-scan-hold needs a trunk scan: give --trunk-scan <targets.csv>, or a config with [trunk_scan] lists");
    return test_rc;
}

/* A missing value is refused at parse. A missing file is not: only the engine, once it knows the
   session takes the file (it decodes DMR and runs no trunk scan), opens it, so a session that ignores the option starts
   whatever the path names. A trunk scan (in either order) is not refused either: the path is kept, and the
   decoder starts without the file, with a notice, as it does for a session that does not decode DMR. */
static int
test_dmr_chan_overrides_refusals(void) {
    char csv_path[1024];
    if (test_create_temp_csv_with_contents("12,451137500\n", csv_path, sizeof csv_path) != 0) {
        return 1;
    }
    char arg_eq[1200];
    DSD_SNPRINTF(arg_eq, sizeof arg_eq, "--dmr-chan-overrides=%s", csv_path);
    char arg0[] = "dsd-neo";
    char arg_missing[] = "--dmr-chan-overrides=dsdneo_missing_overrides_file.csv";
    char arg_empty[] = "--dmr-chan-overrides=";
    char arg_bare[] = "--dmr-chan-overrides";
    char arg_scan[] = "--trunk-scan=targets.csv";
    char* argv_missing[] = {arg0, arg_missing, NULL};
    char* argv_bare[] = {arg0, arg_bare, NULL};
    char* argv_empty[] = {arg0, arg_empty, NULL};
    char* argv_scan_a[] = {arg0, arg_scan, arg_eq, NULL};
    char* argv_scan_b[] = {arg0, arg_eq, arg_scan, NULL};

    struct {
        char** argv;
        const char* name;
        const char* kept; /* the path kept, NULL for a refusal */
        int argc;
        int scan;
    } cases[] = {
        {argv_missing, "a missing file", "dsdneo_missing_overrides_file.csv", 2, 0},
        {argv_bare, "no value", NULL, 2, 0},
        {argv_empty, "an empty value", NULL, 2, 0},
        {argv_scan_a, "after --trunk-scan", csv_path, 3, 1},
        {argv_scan_b, "before --trunk-scan", csv_path, 3, 1},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            (void)remove(csv_path);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int argc_effective = 0;
        int exit_rc = -1;
        const int rc = dsd_parse_args(cases[i].argc, cases[i].argv, opts, state, &argc_effective, &exit_rc);
        if (cases[i].kept == NULL && (rc != DSD_PARSE_ERROR || exit_rc != 1)) {
            DSD_FPRINTF(stderr, "--dmr-chan-overrides with %s: expected a refusal, rc=%d exit=%d\n", cases[i].name, rc,
                        exit_rc);
            test_rc = 1;
        }
        if (cases[i].kept != NULL
            && (rc != DSD_PARSE_CONTINUE || opts->trunk_scan_enabled != cases[i].scan
                || strcmp(opts->dmr_chan_overrides_file, cases[i].kept) != 0)) {
            DSD_FPRINTF(stderr, "--dmr-chan-overrides with %s: expected it kept, rc=%d exit=%d file=\"%s\"\n",
                        cases[i].name, rc, exit_rc, opts->dmr_chan_overrides_file);
            test_rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    (void)remove(csv_path);
    return test_rc;
}

/* The bootstrap pre-scan steps over the channels file's separate value, as the parser does: a file
   named like a one-shot option ("--print-config", in the working directory) is never the option. Read as the
   option, the bootstrap would print the config and exit 0 instead of starting with the file. Written as it is, the name
   is refused as a path starting with '-' (issue #1037 part 2: it could be a swallowed option); as ./--print-config it is
   the file. */
static int
test_dmr_chan_overrides_value_is_not_an_option(void) {
    if (!dsd_cli_option_takes_free_value("--dmr-chan-overrides")
        || dsd_cli_option_takes_free_value("--dmr-chan-overrides=--print-config")) {
        DSD_FPRINTF(stderr, "--dmr-chan-overrides is not registered as an option taking a free value\n");
        return 1;
    }
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_cli_overrides_name") != 0) {
        return 1;
    }
    static const char k_name[] = "--print-config";
    FILE* fp = dsd_fopen_private(k_name, "w");
    if (fp == NULL) {
        (void)dsd_test_temp_cwd_leave(&cwd);
        return 1;
    }
    (void)fputs("lpcn,frequency_hz\n12,451137500\n", fp);
    (void)fclose(fp);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    int test_rc = 1;
    if (opts && state) {
        initOpts(opts);
        initState(state);
        (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
        (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
        char arg0[] = "dsd-neo";
        char arg1[] = "--dmr-chan-overrides";
        char arg2[] = "--print-config";
        char* argv[] = {arg0, arg1, arg2, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        int brc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
        test_rc = 0;
        if (brc != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || opts->dmr_chan_overrides_file[0] != '\0') {
            DSD_FPRINTF(stderr, "bootstrap with --dmr-chan-overrides --print-config: rc=%d exit_rc=%d, want refused\n",
                        brc, exit_rc);
            test_rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        initOpts(opts);
        initState(state);
        char arg2_dot[] = "./--print-config";
        char* argv_dot[] = {arg0, arg1, arg2_dot, NULL};
        exit_rc = -1;
        brc = dsd_runtime_bootstrap(3, argv_dot, opts, state, &argc_effective, &exit_rc);
        const size_t len = strlen(opts->dmr_chan_overrides_file);
        const int named = len >= sizeof k_name - 1U
                          && strcmp(opts->dmr_chan_overrides_file + len - (sizeof k_name - 1U), k_name) == 0;
        if (brc != DSD_BOOTSTRAP_CONTINUE || !named) {
            DSD_FPRINTF(stderr, "bootstrap with --dmr-chan-overrides ./--print-config: rc=%d exit_rc=%d file=\"%s\"\n",
                        brc, exit_rc, opts->dmr_chan_overrides_file);
            test_rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
    }
    free(opts);
    free(state);
    (void)remove(k_name);
    if (dsd_test_temp_cwd_leave(&cwd) != 0) {
        test_rc = 1;
    }
    return test_rc;
}

/* Whether the file @p option named was read: the path it keeps ends in @p name, or its rows were imported. */
static int
file_option_was_read(const char* option, const dsd_opts* opts, const dsd_state* state, const char* name) {
    const char* file = NULL;
    if (strcmp(option, "--p25-bandplan") == 0) {
        file = opts->p25_bandplan_in_file;
    } else if (strcmp(option, "--src-csv") == 0) {
        file = opts->src_in_file;
    } else {
        return state->dmr_tg_key_map_count == 1;
    }
    const size_t len = strlen(file);
    const size_t want = strlen(name);
    return len >= want && strcmp(file + len - want, name) == 0;
}

/* The other options naming a CSV to read take a separate value whatever it starts with, as --dmr-chan-overrides does:
   the bootstrap pre-scan steps over a file named like a one-shot option (--dump-config-template) rather than running
   that option. The name as written is refused (a path starting with '-', issue #1037 part 2); ./--dump-config-template
   is the file. */
static int
test_file_option_values_are_not_options(void) {
    static const struct {
        const char* option;
        const char* contents;
    } k_cases[] = {
        {"--p25-bandplan",
         "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid\n4,451000000,12500,1,0,0,,\n"},
        {"--src-csv", "id,name,tags\n1201,Unit 1201,Ops\n"},
        {"--dmr-tg-key-csv", "tg (dec),keyid (hex)\n123,7B\n"},
    };

    static const char k_name[] = "--dump-config-template";
    int test_rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; ++c) {
        const char* option = k_cases[c].option;
        char attached[64];
        DSD_SNPRINTF(attached, sizeof attached, "%s=%s", option, k_name);
        if (!dsd_cli_option_takes_free_value(option) || dsd_cli_option_takes_free_value(attached)
            || dsd_cli_long_option_arity(option) != DSD_CLI_LONG_NEXT) {
            DSD_FPRINTF(stderr, "%s is not registered as an option taking a free value\n", option);
            test_rc = 1;
        }
        dsd_test_temp_cwd cwd;
        if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_cli_file_option_name") != 0) {
            return 1;
        }
        FILE* fp = dsd_fopen_private(k_name, "w");
        if (fp == NULL) {
            (void)dsd_test_temp_cwd_leave(&cwd);
            return 1;
        }
        (void)fputs(k_cases[c].contents, fp);
        (void)fclose(fp);
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (opts && state) {
            initOpts(opts);
            initState(state);
            (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
            (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
            char arg0[] = "dsd-neo";
            char arg1[64];
            char arg2[sizeof k_name + 2U];
            DSD_SNPRINTF(arg1, sizeof arg1, "%s", option);
            DSD_SNPRINTF(arg2, sizeof arg2, "%s", k_name);
            char* argv[] = {arg0, arg1, arg2, NULL};
            int argc_effective = 0;
            int exit_rc = -1;
            int brc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
            if (brc != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || file_option_was_read(option, opts, state, k_name)) {
                DSD_FPRINTF(stderr, "bootstrap with %s %s: rc=%d exit_rc=%d, want refused\n", option, k_name, brc,
                            exit_rc);
                test_rc = 1;
            }
            expect_parse_opened_no_output(opts);
            freeState(state);
            initOpts(opts);
            initState(state);
            DSD_SNPRINTF(arg2, sizeof arg2, "./%s", k_name);
            exit_rc = -1;
            brc = dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
            const int read = file_option_was_read(option, opts, state, k_name);
            if (brc != DSD_BOOTSTRAP_CONTINUE || !read) {
                DSD_FPRINTF(stderr, "bootstrap with %s ./%s: rc=%d exit_rc=%d read=%d\n", option, k_name, brc, exit_rc,
                            read);
                test_rc = 1;
            }
            expect_parse_opened_no_output(opts);
            freeState(state);
        } else {
            test_rc = 1;
        }
        free(opts);
        free(state);
        (void)remove(k_name);
        if (dsd_test_temp_cwd_leave(&cwd) != 0) {
            test_rc = 1;
        }
    }
    return test_rc;
}

static int
test_p25_bandplan_manual_identity(void) {
    const char* contents = "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid\n"
                           "4,769006250,12500,1,0,0,,\n"
                           "4,850000000,6250,1,0,0,00001,001\n"
                           "4,860000000,12500,1,0,0,00002,002\n";
    char path[1024];
    if (test_create_temp_csv_with_contents(contents, path, sizeof path) != 0) {
        return 1;
    }
    int failed = 0;
    for (int repeated = 0; repeated < 2; repeated++) {
        const char* const single[] = {"dsd-neo", "--p25-bandplan", path, "-X", "00001001001", NULL};
        const char* const twice[] = {"dsd-neo", "--p25-bandplan", path, "-X", "00001001001", "-X", "00002002002", NULL};
        am_cli_run run;
        if (am_cli_parse(repeated ? twice : single, 0, &run) != 0) {
            (void)remove(path);
            return 1;
        }
        const p25_iden_entry_t* e = &run.state->p25_iden_fdma[4];
        const long want = repeated ? 860000000L : 850000000L;
        if (run.rc != DSD_PARSE_CONTINUE || e->wacn != (unsigned)(repeated + 1) || e->sysid != (unsigned)(repeated + 1)
            || e->base_freq * 5 != want) {
            DSD_FPRINTF(stderr, "FAIL X%d scoped seed: WACN=%llX SYS=%llX frequency=%ld want=%ld\n", repeated + 1,
                        e->wacn, e->sysid, e->base_freq * 5, want);
            failed = 1;
        }
        am_cli_free(&run);
    }
    (void)remove(path);
    return failed;
}

static int
test_p25_bandplan_long_option_parse(void) {
    int test_rc = 0;

    for (int shape = 0; shape < 2; shape++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);

        char csv_path[1024];
        if (test_create_temp_csv_with_contents(k_p25_bandplan_csv_contents, csv_path, sizeof csv_path) != 0) {
            freeState(state);
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "failed to create temp band plan csv\n");
            return 1;
        }

        char arg0[] = "dsd-neo";
        char arg1[] = "--p25-bandplan";
        char arg_eq[1200];
        DSD_SNPRINTF(arg_eq, sizeof arg_eq, "--p25-bandplan=%s", csv_path);
        char* argv_pair[] = {arg0, arg1, csv_path, NULL};
        char* argv_eq[] = {arg0, arg_eq, NULL};
        char** argv = (shape == 0) ? argv_pair : argv_eq;
        int argc = (shape == 0) ? 3 : 2;

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE) {
            DSD_FPRINTF(stderr, "shape %d: expected rc=%d, got %d (exit_rc=%d)\n", shape, DSD_PARSE_CONTINUE, rc,
                        exit_rc);
            test_rc = 1;
        }
        if (strcmp(opts->p25_bandplan_in_file, csv_path) != 0) {
            DSD_FPRINTF(stderr, "shape %d: expected p25_bandplan_in_file=%s, got \"%s\"\n", shape, csv_path,
                        opts->p25_bandplan_in_file);
            test_rc = 1;
        }
        if (state->p25_bandplan_row_count != 1 || state->p25_iden_fdma[0].populated != 1) {
            DSD_FPRINTF(stderr, "shape %d: expected one imported band plan row seeding IDEN 0, got rows=%d pop=%d\n",
                        shape, state->p25_bandplan_row_count, (int)state->p25_iden_fdma[0].populated);
            test_rc = 1;
        }

        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_p25_bandplan_missing_file_returns_error(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--p25-bandplan=dsdneo_missing_bandplan_file.csv";
    char* argv[] = {arg0, arg1, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = (rc == DSD_PARSE_ERROR && exit_rc == 1 && opts->p25_bandplan_in_file[0] == '\0'
                   && state->p25_bandplan_row_count == 0)
                      ? 0
                      : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected missing --p25-bandplan file to fail, rc=%d exit=%d file=%s rows=%d\n", rc,
                    exit_rc, opts->p25_bandplan_in_file, state->p25_bandplan_row_count);
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_p25_bandplan_missing_value_returns_error(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    char arg0[] = "dsd-neo";
    char arg1[] = "--p25-bandplan";
    char* argv[] = {arg0, arg1, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = (rc == DSD_PARSE_ERROR && exit_rc == 1) ? 0 : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected bare --p25-bandplan to fail, rc=%d exit=%d\n", rc, exit_rc);
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_p25_bandplan_rejects_trunk_scan(void) {
    int test_rc = 0;

    /* Both orderings: the conflict is decided after the prescan, so position must not matter. */
    for (int order = 0; order < 2; order++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char csv_path[1024];
        if (test_create_temp_csv_with_contents(k_p25_bandplan_csv_contents, csv_path, sizeof csv_path) != 0) {
            freeState(state);
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "failed to create temp band plan csv\n");
            return 1;
        }

        char arg0[] = "dsd-neo";
        char arg_scan[] = "--trunk-scan=targets.csv";
        char arg_plan[1200];
        DSD_SNPRINTF(arg_plan, sizeof arg_plan, "--p25-bandplan=%s", csv_path);
        char* argv_a[] = {arg0, arg_scan, arg_plan, NULL};
        char* argv_b[] = {arg0, arg_plan, arg_scan, NULL};
        char** argv = (order == 0) ? argv_a : argv_b;

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || opts->p25_bandplan_in_file[0] != '\0'
            || state->p25_bandplan_row_count != 0) {
            DSD_FPRINTF(stderr,
                        "order %d: expected trunk scan/--p25-bandplan conflict before import, rc=%d exit=%d "
                        "file=%s rows=%d\n",
                        order, rc, exit_rc, opts->p25_bandplan_in_file, state->p25_bandplan_row_count);
            test_rc = 1;
        }

        (void)remove(csv_path);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_trunk_scan_cli_clears_inherited_p25_bandplan(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    DSD_SNPRINTF(opts->p25_bandplan_in_file, sizeof opts->p25_bandplan_in_file, "%s", "inherited_plan.csv");
    opts->p25_bandplan_in_file[sizeof opts->p25_bandplan_in_file - 1] = '\0';

    char arg0[] = "dsd-neo";
    char arg1[] = "--trunk-scan";
    char arg2[] = "targets.csv";
    char* argv[] = {arg0, arg1, arg2, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc =
        (rc == DSD_PARSE_CONTINUE && opts->trunk_scan_enabled == 1
         && strcmp(opts->trunk_scan_lists[0].path, "targets.csv") == 0 && opts->p25_bandplan_in_file[0] == '\0')
            ? 0
            : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected explicit trunk scan to clear inherited band plan, rc=%d enabled=%d plan=%s\n", rc,
                    opts->trunk_scan_enabled, opts->p25_bandplan_in_file);
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_trunk_scan_inherited_state_rejects_inherited_p25_bandplan(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);

    /* Both came from the config file: no CLI --trunk-scan to disown the plan, so it is an error. */
    opts->trunk_scan_enabled = 1;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", "targets.csv");
    opts->trunk_scan_list_count = 1;
    DSD_SNPRINTF(opts->p25_bandplan_in_file, sizeof opts->p25_bandplan_in_file, "%s", "inherited_plan.csv");

    char arg0[] = "dsd-neo";
    char* argv[] = {arg0, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_parse_args(1, argv, opts, state, &argc_effective, &exit_rc);
    int test_rc = (rc == DSD_PARSE_ERROR && exit_rc == 1) ? 0 : 1;
    if (test_rc) {
        DSD_FPRINTF(stderr, "expected inherited trunk scan + inherited band plan to fail, rc=%d exit=%d\n", rc,
                    exit_rc);
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_p25_bandplan_export_long_option_parse(void) {
    int test_rc = 0;

    /* Shapes 0/1: pair and = form alone. Shape 2: = form beside --trunk-scan, which must be allowed. */
    for (int shape = 0; shape < 3; shape++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[] = "--p25-bandplan-export";
        char arg2[] = "learned_plan.csv";
        char arg_eq[] = "--p25-bandplan-export=learned_plan.csv";
        char arg_scan[] = "--trunk-scan=targets.csv";
        char* argv_pair[] = {arg0, arg1, arg2, NULL};
        char* argv_eq[] = {arg0, arg_eq, NULL};
        char* argv_scan[] = {arg0, arg_scan, arg_eq, NULL};
        char** argv = (shape == 0) ? argv_pair : (shape == 1) ? argv_eq : argv_scan;
        int argc = (shape == 0) ? 3 : (shape == 1) ? 2 : 3;

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || strcmp(opts->p25_bandplan_export_file, "learned_plan.csv") != 0) {
            DSD_FPRINTF(stderr, "shape %d: expected export path stored, rc=%d exit=%d file=\"%s\"\n", shape, rc,
                        exit_rc, opts->p25_bandplan_export_file);
            test_rc = 1;
        }
        if (shape == 2 && opts->trunk_scan_enabled != 1) {
            DSD_FPRINTF(stderr, "shape 2: expected --trunk-scan to stay enabled beside the export flag\n");
            test_rc = 1;
        }
        /* The export path is an output: nothing is imported at parse time. */
        if (state->p25_bandplan_row_count != 0 || opts->p25_bandplan_in_file[0] != '\0') {
            DSD_FPRINTF(stderr, "shape %d: export flag must not touch the input plan\n", shape);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_p25_bandplan_export_rejects_empty_and_missing_value(void) {
    int test_rc = 0;

    for (int shape = 0; shape < 2; shape++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg_bare[] = "--p25-bandplan-export";
        char arg_empty[] = "--p25-bandplan-export=";
        char* argv[] = {arg0, (shape == 0) ? arg_bare : arg_empty, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || opts->p25_bandplan_export_file[0] != '\0') {
            DSD_FPRINTF(stderr, "shape %d: expected empty/missing export path to fail, rc=%d exit=%d file=\"%s\"\n",
                        shape, rc, exit_rc, opts->p25_bandplan_export_file);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_trunk_scan_rejects_ms_values_outside_range(void) {
    const char* argv_sets[][3] = {
        {"dsd-neo", "--trunk-scan-dwell-ms", "249"},
        {"dsd-neo", "--trunk-scan-activity-hold-ms=600001", NULL},
    };
    const int argc_values[] = {3, 2};
    int test_rc = 0;

    for (size_t i = 0; i < sizeof(argc_values) / sizeof(argc_values[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[32];
        char arg1[64];
        char arg2[32];
        DSD_SNPRINTF(arg0, sizeof arg0, "%s", argv_sets[i][0]);
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", argv_sets[i][1]);
        if (argv_sets[i][2]) {
            DSD_SNPRINTF(arg2, sizeof arg2, "%s", argv_sets[i][2]);
        }
        char* argv[] = {arg0, arg1, argv_sets[i][2] ? arg2 : NULL, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc_values[i], argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
            DSD_FPRINTF(stderr, "expected trunk-scan millisecond option %s to fail, got rc=%d exit_rc=%d\n", arg1, rc,
                        exit_rc);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    return test_rc;
}

static int
test_scan_voice_long_options_parse(void) {
    int test_rc = 0;
    for (int shape = 0; shape < 2; shape++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[] = "--scan-voice-only";
        char arg_space_qual[] = "--scan-voice-qualify-ms";
        char arg_space_qual_val[] = "1500";
        char arg_equals_qual[] = "--scan-voice-qualify-ms=1500";
        char arg_space_hold[] = "--scan-voice-hold-ms";
        char arg_space_hold_val[] = "2500";
        char arg_equals_hold[] = "--scan-voice-hold-ms=2500";
        /* Shape 0 exercises the space forms, shape 1 the equals forms. */
        char* argv_space[] = {arg0, arg1, arg_space_qual, arg_space_qual_val, arg_space_hold, arg_space_hold_val, NULL};
        char* argv_equals[] = {arg0, arg1, arg_equals_qual, arg_equals_hold, NULL};
        char** argv = (shape == 0) ? argv_space : argv_equals;
        const int argc = (shape == 0) ? 6 : 4;
        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);

        if (rc != DSD_PARSE_CONTINUE || opts->scan_voice_only != 1 || opts->scan_voice_qualify_ms != 1500
            || opts->scan_voice_hold_ms != 2500) {
            DSD_FPRINTF(stderr, "shape %d: scan voice long option parse mismatch rc=%d only=%d qualify=%d hold=%d\n",
                        shape, rc, opts->scan_voice_only, opts->scan_voice_qualify_ms, opts->scan_voice_hold_ms);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_scan_voice_rejects_ms_values_outside_range(void) {
    const char* argv_sets[][3] = {
        {"dsd-neo", "--scan-voice-qualify-ms", "99"},
        {"dsd-neo", "--scan-voice-qualify-ms=600001", NULL},
        {"dsd-neo", "--scan-voice-hold-ms", "99"},
        {"dsd-neo", "--scan-voice-hold-ms=600001", NULL},
    };
    const int argc_values[] = {3, 2, 3, 2};
    int test_rc = 0;

    for (size_t i = 0; i < sizeof(argc_values) / sizeof(argc_values[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[32];
        char arg1[64];
        char arg2[32];
        DSD_SNPRINTF(arg0, sizeof arg0, "%s", argv_sets[i][0]);
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", argv_sets[i][1]);
        if (argv_sets[i][2]) {
            DSD_SNPRINTF(arg2, sizeof arg2, "%s", argv_sets[i][2]);
        }
        char* argv[] = {arg0, arg1, argv_sets[i][2] ? arg2 : NULL, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc_values[i], argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1) {
            DSD_FPRINTF(stderr, "expected scan-voice millisecond option %s to fail, got rc=%d exit_rc=%d\n", arg1, rc,
                        exit_rc);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    /* Both bounds of the 100..600000 window parse for both flags in both argument forms.
     * The space and equals forms carry separate range constants in the parser, so every
     * (flag, form, bound) combination is pinned: an off-by-one in any one of them fails. */
    for (int shape = 0; shape < 4; shape++) {
        const int high = (shape & 1);
        const int equals = (shape & 2) != 0;
        const int want = high ? 600000 : 100;
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char qualify_flag[] = "--scan-voice-qualify-ms";
        char hold_flag[] = "--scan-voice-hold-ms";
        char value[16];
        char qualify_equals[48];
        char hold_equals[48];
        DSD_SNPRINTF(value, sizeof value, "%d", want);
        DSD_SNPRINTF(qualify_equals, sizeof qualify_equals, "--scan-voice-qualify-ms=%d", want);
        DSD_SNPRINTF(hold_equals, sizeof hold_equals, "--scan-voice-hold-ms=%d", want);
        char* argv_space[] = {arg0, qualify_flag, value, hold_flag, value, NULL};
        char* argv_equals[] = {arg0, qualify_equals, hold_equals, NULL};
        char** argv = equals ? argv_equals : argv_space;
        const int argc = equals ? 3 : 5;

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_CONTINUE || opts->scan_voice_qualify_ms != want || opts->scan_voice_hold_ms != want) {
            DSD_FPRINTF(stderr,
                        "%s form: expected scan-voice boundary %d to parse for both flags, got rc=%d exit=%d "
                        "qualify=%d hold=%d\n",
                        equals ? "equals" : "space", want, rc, exit_rc, opts->scan_voice_qualify_ms,
                        opts->scan_voice_hold_ms);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_bootstrap_inherited_scan_voice_preserves_timing_overrides(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[trunking]\n"
                             "scan_voice_only = true\n"
                             "scan_voice_qualify_ms = 3000\n"
                             "scan_voice_hold_ms = 4000\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp scan voice ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "--scan-voice-qualify-ms";
    char arg4[] = "500";
    char arg5[] = "--scan-voice-hold-ms=800";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, arg5, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(6, argv, opts, state, &argc_effective, &exit_rc);

    int test_rc = 0;
    if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
        DSD_FPRINTF(stderr, "expected scan voice CLI override to continue, got rc=%d exit_rc=%d\n", rc, exit_rc);
        test_rc = 1;
    }
    if (opts->scan_voice_only != 1 || opts->scan_voice_qualify_ms != 500 || opts->scan_voice_hold_ms != 800) {
        DSD_FPRINTF(stderr, "expected scan voice CLI override, got only=%d qualify=%d hold=%d\n", opts->scan_voice_only,
                    opts->scan_voice_qualify_ms, opts->scan_voice_hold_ms);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* --scan-max-visit-ms (issue #507) parses in both long-option spellings and reaches dsd_opts. */
static int
test_scan_max_visit_long_option_parses(void) {
    int test_rc = 0;
    for (int shape = 0; shape < 2; shape++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg_flag[] = "--scan-max-visit-ms";
        char arg_value[] = "20000";
        char arg_equals[] = "--scan-max-visit-ms=20000";
        /* Shape 0 exercises the space form, shape 1 the equals form. */
        char* argv_space[] = {arg0, arg_flag, arg_value, NULL};
        char* argv_equals[] = {arg0, arg_equals, NULL};
        char** argv = (shape == 0) ? argv_space : argv_equals;
        const int argc = (shape == 0) ? 3 : 2;
        int argc_effective = 0;
        /* A clean parse leaves exit_rc untouched, so seed it with the success code: a nonzero
         * value afterwards means the parser asked for a failing exit. */
        int exit_rc = 0;
        int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);

        if (rc != DSD_PARSE_CONTINUE || exit_rc != 0 || opts->scan_max_visit_ms != 20000) {
            DSD_FPRINTF(stderr, "shape %d: scan max visit parse mismatch rc=%d exit_rc=%d max_visit=%d\n", shape, rc,
                        exit_rc, opts->scan_max_visit_ms);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* 1..999 is rejected outright rather than silently ignored, so 0 stays the only way to say
 * "no cap"; the ceiling and a missing value are refused too, and nothing lands in dsd_opts. */
static int
test_scan_max_visit_rejects_ms_values_outside_range(void) {
    const char* argv_sets[][3] = {
        {"dsd-neo", "--scan-max-visit-ms", "999"}, {"dsd-neo", "--scan-max-visit-ms=3600001", NULL},
        {"dsd-neo", "--scan-max-visit-ms", "1"},   {"dsd-neo", "--scan-max-visit-ms=-1", NULL},
        {"dsd-neo", "--scan-max-visit-ms", NULL},
    };
    const int argc_values[] = {3, 2, 3, 2, 2};
    int test_rc = 0;

    for (size_t i = 0; i < sizeof(argc_values) / sizeof(argc_values[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[32];
        char arg1[64];
        char arg2[32];
        DSD_SNPRINTF(arg0, sizeof arg0, "%s", argv_sets[i][0]);
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", argv_sets[i][1]);
        if (argv_sets[i][2]) {
            DSD_SNPRINTF(arg2, sizeof arg2, "%s", argv_sets[i][2]);
        }
        char* argv[] = {arg0, arg1, argv_sets[i][2] ? arg2 : NULL, NULL};

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_parse_args(argc_values[i], argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || opts->scan_max_visit_ms != 0) {
            DSD_FPRINTF(stderr, "expected scan-max-visit option %s to fail, got rc=%d exit_rc=%d max_visit=%d\n", arg1,
                        rc, exit_rc, opts->scan_max_visit_ms);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    return test_rc;
}

/* 0 disables the cap and both bounds of the 1000..3600000 window parse. The space and equals
 * handlers carry separate range constants, so every (value, form) pair is pinned. */
static int
test_scan_max_visit_boundary_and_off_values_parse(void) {
    static const int wanted[] = {0, 1000, 3600000};
    int test_rc = 0;

    for (size_t i = 0; i < sizeof wanted / sizeof wanted[0]; i++) {
        for (int equals = 0; equals < 2; equals++) {
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
            if (!opts || !state) {
                free(opts);
                free(state);
                return 1;
            }
            initOpts(opts);
            initState(state);
            /* Poison the field so an accepted 0 is proven to be parsed, not just the default. */
            opts->scan_max_visit_ms = -1;

            char arg0[] = "dsd-neo";
            char arg_flag[] = "--scan-max-visit-ms";
            char value[16];
            char equals_form[48];
            DSD_SNPRINTF(value, sizeof value, "%d", wanted[i]);
            DSD_SNPRINTF(equals_form, sizeof equals_form, "--scan-max-visit-ms=%d", wanted[i]);
            char* argv_space[] = {arg0, arg_flag, value, NULL};
            char* argv_equals[] = {arg0, equals_form, NULL};
            char** argv = equals ? argv_equals : argv_space;
            const int argc = equals ? 2 : 3;

            int argc_effective = 0;
            int exit_rc = 0;
            int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
            if (rc != DSD_PARSE_CONTINUE || exit_rc != 0 || opts->scan_max_visit_ms != wanted[i]) {
                DSD_FPRINTF(stderr, "%s form: expected scan-max-visit %d to parse, got rc=%d exit_rc=%d max_visit=%d\n",
                            equals ? "equals" : "space", wanted[i], rc, exit_rc, opts->scan_max_visit_ms);
                test_rc = 1;
            }

            freeState(state);
            free(opts);
            free(state);
        }
    }
    return test_rc;
}

/* The cap only acts under -Y or --trunk-scan. Asking for it with neither is not an error and
 * the value is kept, but it has to say so - the same treatment --scan-voice-only gets. */
static int
test_scan_max_visit_warns_without_scan_mode(void) {
    static const char* const expected_warning = "--scan-max-visit-ms has no effect without -Y or --trunk-scan.";
    int test_rc = 0;

    for (int with_scanner = 0; with_scanner < 2; with_scanner++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg_flag[] = "--scan-max-visit-ms";
        char arg_value[] = "5000";
        char arg_scanner[] = "-Y";
        char* argv_plain[] = {arg0, arg_flag, arg_value, NULL};
        char* argv_scanner[] = {arg0, arg_flag, arg_value, arg_scanner, NULL};
        char** argv = with_scanner ? argv_scanner : argv_plain;
        const int argc = with_scanner ? 4 : 3;

        char output[4096];
        int argc_effective = 0;
        int exit_rc = 0;
        int rc = parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, output, sizeof(output));

        if (rc != DSD_PARSE_CONTINUE || exit_rc != 0 || opts->scan_max_visit_ms != 5000) {
            DSD_FPRINTF(stderr, "scanner=%d: expected a non-fatal cap, got rc=%d exit_rc=%d max_visit=%d\n",
                        with_scanner, rc, exit_rc, opts->scan_max_visit_ms);
            test_rc = 1;
        }
        const int warned = (strstr(output, expected_warning) != NULL) ? 1 : 0;
        if (warned == with_scanner) {
            DSD_FPRINTF(stderr, "scanner=%d: unexpected warning state warned=%d, stderr was \"%s\"\n", with_scanner,
                        warned, output);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* --scan-skip-silent-ms (#834) parses in both long-option spellings and keeps the value as given: 10, 500 and a value
 * between whole slices (85) all land in dsd_opts unchanged, since rounding to 10 ms slices is the engine's. */
static int
test_scan_skip_silent_ms_parses(void) {
    static const int wanted[] = {10, 85, 500};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof wanted / sizeof wanted[0]; i++) {
        for (int equals = 0; equals < 2; equals++) {
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
            if (!opts || !state) {
                free(opts);
                free(state);
                return 1;
            }
            initOpts(opts);
            initState(state);
            if (opts->scan_skip_silent_ms != 0) {
                DSD_FPRINTF(stderr, "scan_skip_silent_ms defaults to %d, want 0\n", opts->scan_skip_silent_ms);
                test_rc = 1;
            }

            char arg0[] = "dsd-neo";
            char arg_flag[] = "--scan-skip-silent-ms";
            char value[16];
            char equals_form[48];
            DSD_SNPRINTF(value, sizeof value, "%d", wanted[i]);
            DSD_SNPRINTF(equals_form, sizeof equals_form, "--scan-skip-silent-ms=%d", wanted[i]);
            char* argv_space[] = {arg0, arg_flag, value, NULL};
            char* argv_equals[] = {arg0, equals_form, NULL};
            char** argv = equals ? argv_equals : argv_space;
            const int argc = equals ? 2 : 3;

            int argc_effective = 0;
            int exit_rc = 0;
            int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
            if (rc != DSD_PARSE_CONTINUE || exit_rc != 0 || opts->scan_skip_silent_ms != wanted[i]) {
                DSD_FPRINTF(stderr, "%s form: expected scan-skip-silent-ms %d, got rc=%d exit_rc=%d ms=%d\n",
                            equals ? "equals" : "space", wanted[i], rc, exit_rc, opts->scan_skip_silent_ms);
                test_rc = 1;
            }

            freeState(state);
            free(opts);
            free(state);
        }
    }
    return test_rc;
}

/* 0 (the calibrated reading is the default, not a value to give), 9, 501, a negative value, text that is no whole
 * number and a missing value are refused in both spellings with an error naming the option; nothing reaches
 * dsd_opts. */
static int
test_scan_skip_silent_ms_refuses_values_outside_range(void) {
    static const char* const values[] = {"0", "9", "501", "-10", "abc", "50ms", ""};
    int test_rc = 0;
    for (size_t i = 0; i <= sizeof values / sizeof values[0]; i++) {
        for (int equals = 0; equals < 2; equals++) {
            const int missing = i == sizeof values / sizeof values[0];
            if (missing && equals) {
                continue;
            }
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
            if (!opts || !state) {
                free(opts);
                free(state);
                return 1;
            }
            initOpts(opts);
            initState(state);

            char arg0[] = "dsd-neo";
            char arg_flag[] = "--scan-skip-silent-ms";
            char value[16];
            char equals_form[48];
            DSD_SNPRINTF(value, sizeof value, "%s", missing ? "" : values[i]);
            DSD_SNPRINTF(equals_form, sizeof equals_form, "--scan-skip-silent-ms=%s", value);
            char* argv_space[] = {arg0, arg_flag, missing ? NULL : value, NULL};
            char* argv_equals[] = {arg0, equals_form, NULL};
            char** argv = equals ? argv_equals : argv_space;
            const int argc = (equals || missing) ? 2 : 3;

            char output[4096];
            int argc_effective = 0;
            int exit_rc = -1;
            int rc =
                parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, output, sizeof output);
            if (rc != DSD_PARSE_ERROR || exit_rc != 1 || opts->scan_skip_silent_ms != 0
                || !strstr(output, "--scan-skip-silent-ms")) {
                DSD_FPRINTF(stderr, "%s form \"%s\": expected a refusal, got rc=%d exit_rc=%d ms=%d stderr \"%s\"\n",
                            equals ? "equals" : "space", missing ? "(missing)" : values[i], rc, exit_rc,
                            opts->scan_skip_silent_ms, output);
                test_rc = 1;
            }
            if (!missing && values[i][0] != '\0' && strspn(values[i], "-0123456789") == strlen(values[i])
                && !strstr(output, "10..500")) {
                DSD_FPRINTF(stderr, "\"%s\": the refusal does not name 10..500: \"%s\"\n", values[i], output);
                test_rc = 1;
            }

            freeState(state);
            free(opts);
            free(state);
        }
    }
    return test_rc;
}

/* Runs the bootstrap (INI first, then argv) and returns the stderr text. The caller owns opts and state. */
static int
scan_warn_bootstrap(const char* ini, char* a1, char* a2, dsd_opts* opts, dsd_state* state, char* out, size_t out_size) {
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        return -1;
    }
    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, a1, a2, NULL};
    int argc = 3 + (a1 ? 1 : 0) + (a2 ? 1 : 0);
    dsd_test_capture_stderr cap;
    out[0] = '\0';
    if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_parse") != 0) {
        (void)remove(cfg_path);
        return -1;
    }
    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &exit_rc);
    int bad = dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, out, out_size) != 0;
    (void)remove(cap.path);
    (void)remove(cfg_path);
    return (bad || rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) ? -1 : 0;
}

/* "no effect without -Y or --trunk-scan" names the flag only when the command line set the value; a value that
 * only the config file set is named by its [trunking] key (#834 B6). */
static int
test_scan_option_warnings_name_their_source(void) {
    struct warn_case {
        const char* ini;
        const char* a1;
        const char* a2;
        const char* want;
        const char* not_want;
    };
    static const struct warn_case cases[] = {
        {"[trunking]\nscan_voice_only = true\n", NULL, NULL, "[trunking] scan_voice_only has no effect without",
         "--scan-voice-only has no effect"},
        {"[trunking]\nscan_voice_only = true\n", "--scan-voice-only", NULL, "--scan-voice-only has no effect without",
         "[trunking] scan_voice_only has no effect"},
        {"[trunking]\nscan_voice_only = false\n", "--scan-voice-only", NULL, "--scan-voice-only has no effect without",
         "[trunking] scan_voice_only has no effect"},
        {"[trunking]\nscan_voice_only = true\n", "--no-scan-voice-only", NULL, NULL, "scan_voice_only has no effect"},
        {"[trunking]\nscan_max_visit_ms = 1000\n", NULL, NULL, "[trunking] scan_max_visit_ms has no effect without",
         "--scan-max-visit-ms has no effect"},
        {"[trunking]\nscan_max_visit_ms = 1000\n", "--scan-max-visit-ms=5000", NULL,
         "--scan-max-visit-ms has no effect without", "[trunking] scan_max_visit_ms has no effect"},
        {"[trunking]\nscan_max_visit_ms = 1000\n", "--scan-max-visit-ms=0", NULL, NULL, "scan_max_visit_ms has no"},
        /* An active scan (-Y on argv, or scanner = true in the INI) leaves every one of them silent. */
        {"[trunking]\nscan_voice_only = true\nscan_max_visit_ms = 1000\nscan_skip_silent = true\n"
         "scan_skip_silent_ms = 50\n",
         "-Y", NULL, NULL, "has no effect without"},
        {"[trunking]\nscanner = true\nscan_voice_only = true\nscan_max_visit_ms = 1000\nscan_skip_silent = true\n"
         "scan_skip_silent_ms = 50\n",
         NULL, NULL, NULL, "has no effect without"},
        {"[trunking]\nscan_skip_silent = true\n", NULL, NULL, "[trunking] scan_skip_silent has no effect without",
         "--scan-skip-silent has no effect"},
        {"[trunking]\nscan_skip_silent = false\n", "--scan-skip-silent", NULL,
         "--scan-skip-silent has no effect without", "[trunking] scan_skip_silent has no effect"},
        {"[trunking]\nscan_skip_silent = true\n", "--no-scan-skip-silent", NULL, NULL, "scan_skip_silent has no"},
        /* The skip-silent reading length (#834): no effect without a scan, named by where it was set... */
        {"[trunking]\nscan_skip_silent = true\nscan_skip_silent_ms = 50\n", NULL, NULL,
         "WARNING: [trunking] scan_skip_silent_ms has no effect without -Y or --trunk-scan.",
         "--scan-skip-silent-ms has no effect"},
        {"[trunking]\nscan_skip_silent = true\nscan_skip_silent_ms = 50\n", "--scan-skip-silent-ms=40", NULL,
         "WARNING: --scan-skip-silent-ms has no effect without -Y or --trunk-scan.",
         "[trunking] scan_skip_silent_ms has no effect"},
        /* ...and none under a scan with skip-silent off, where only the setting it changes is missing. */
        {"[trunking]\nscan_skip_silent = false\n", "-Y", "--scan-skip-silent-ms=50",
         "WARNING: --scan-skip-silent-ms has no effect without --scan-skip-silent.\n", "without -Y or --trunk-scan"},
        {"[trunking]\nscanner = true\nscan_skip_silent_ms = 50\n", NULL, NULL,
         "WARNING: [trunking] scan_skip_silent_ms has no effect without --scan-skip-silent.\n",
         "--scan-skip-silent-ms has no effect"},
        {"[trunking]\nscanner = true\nscan_skip_silent = true\nscan_skip_silent_ms = 50\n", "--no-scan-skip-silent",
         NULL, "WARNING: [trunking] scan_skip_silent_ms has no effect without --scan-skip-silent.\n", NULL},
        {"[trunking]\nscanner = true\nscan_skip_silent_ms = 50\n", "--scan-skip-silent", NULL, NULL,
         "scan_skip_silent_ms has no effect"},
        {"[trunking]\nscanner = true\n", "--scan-skip-silent", "--scan-skip-silent-ms=500", NULL,
         "scan-skip-silent-ms has no effect"},
        {"[trunking]\nscanner = true\n", NULL, NULL, NULL, "skip_silent_ms has no effect"},
    };
    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char a1[64] = {0};
        char a2[64] = {0};
        if (cases[i].a1) {
            DSD_SNPRINTF(a1, sizeof a1, "%s", cases[i].a1);
        }
        if (cases[i].a2) {
            DSD_SNPRINTF(a2, sizeof a2, "%s", cases[i].a2);
        }
        char out[8192];
        int rc = scan_warn_bootstrap(cases[i].ini, cases[i].a1 ? a1 : NULL, cases[i].a2 ? a2 : NULL, opts, state, out,
                                     sizeof out);
        if (rc != 0 || (cases[i].want && !strstr(out, cases[i].want))
            || (cases[i].not_want && strstr(out, cases[i].not_want))) {
            DSD_FPRINTF(stderr, "scan warning case %zu: rc=%d want \"%s\" not \"%s\", stderr was \"%s\"\n", i, rc,
                        cases[i].want ? cases[i].want : "(none)", cases[i].not_want ? cases[i].not_want : "(none)",
                        out);
            test_rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* --scan-skip-silent / --no-scan-skip-silent (#834) over INI on, off and omitted; the last switch on the command line
 * wins; --no-scan-voice-only beats an INI scan_voice_only = true. */
static int
test_scan_skip_silent_cli_and_ini(void) {
    struct skip_case {
        const char* ini;
        const char* a1;
        const char* a2;
        int want_skip;
        int want_voice;
    };
    static const struct skip_case cases[] = {
        {"[trunking]\nscan_skip_silent = true\n", NULL, NULL, 1, 0},
        {"[trunking]\nscan_skip_silent = false\n", NULL, NULL, 0, 0},
        {"[trunking]\nscan_voice_only = false\n", NULL, NULL, 0, 0},
        {"[trunking]\nscan_skip_silent = false\n", "--scan-skip-silent", NULL, 1, 0},
        {"[trunking]\nscan_skip_silent = true\n", "--no-scan-skip-silent", NULL, 0, 0},
        {"[trunking]\nscan_skip_silent = false\n", "--scan-skip-silent", "--no-scan-skip-silent", 0, 0},
        {"[trunking]\nscan_skip_silent = false\n", "--no-scan-skip-silent", "--scan-skip-silent", 1, 0},
        {"[trunking]\nscan_voice_only = true\n", "--no-scan-voice-only", NULL, 0, 0},
        {"[trunking]\nscan_voice_only = true\n", NULL, NULL, 0, 1},
    };
    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char a1[64] = {0};
        char a2[64] = {0};
        if (cases[i].a1) {
            DSD_SNPRINTF(a1, sizeof a1, "%s", cases[i].a1);
        }
        if (cases[i].a2) {
            DSD_SNPRINTF(a2, sizeof a2, "%s", cases[i].a2);
        }
        char out[8192];
        int rc = scan_warn_bootstrap(cases[i].ini, cases[i].a1 ? a1 : NULL, cases[i].a2 ? a2 : NULL, opts, state, out,
                                     sizeof out);
        if (rc != 0 || opts->scan_skip_silent != cases[i].want_skip || opts->scan_voice_only != cases[i].want_voice) {
            DSD_FPRINTF(stderr, "scan skip-silent case %zu: rc=%d skip=%d (want %d) voice=%d (want %d)\n", i, rc,
                        opts->scan_skip_silent, cases[i].want_skip, opts->scan_voice_only, cases[i].want_voice);
            test_rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* Help: both skip-silent flags and --no-scan-voice-only sit in the Trunking Options section beside
 * --scan-voice-only, the skip-silent reading length (#834) follows them with its range, and -t says what it does not do
 * in --trunk-scan. */
static int
test_scan_flags_are_in_the_trunking_help_section(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    char* text = (char*)calloc(1, 131072);
    if (!opts || !state || !text) {
        free(opts);
        free(state);
        free(text);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char help_path[1024];
    int test_rc = 0;
    int help_fd = dsd_test_mkstemp(help_path, sizeof help_path, "runtime_cli_help");
    int saved_stdout = dsd_dup(DSD_STDOUT_FILENO);
    if (help_fd < 0 || saved_stdout < 0) {
        test_rc = 1;
    } else {
        char arg0[] = "dsd-neo";
        char arg1[] = "-h";
        char* argv[] = {arg0, arg1, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        (void)fflush(stdout);
        int redirected = dsd_dup2(help_fd, DSD_STDOUT_FILENO);
        int rc = redirected < 0 ? DSD_PARSE_ERROR : dsd_parse_args(2, argv, opts, state, &argc_effective, &exit_rc);
        (void)fflush(stdout);
        (void)dsd_dup2(saved_stdout, DSD_STDOUT_FILENO);
        if (redirected < 0 || rc != DSD_PARSE_ONE_SHOT || read_file_to_buffer(help_path, text, 131072) != 0) {
            DSD_FPRINTF(stderr, "could not capture the help text\n");
            test_rc = 1;
        } else {
            const char* section = strstr(text, "Trunking Options:");
            const char* voice = section ? strstr(section, "--scan-voice-only  ") : NULL;
            const char* no_voice = section ? strstr(section, "--no-scan-voice-only") : NULL;
            const char* skip = section ? strstr(section, "--scan-skip-silent  ") : NULL;
            const char* no_skip = section ? strstr(section, "--no-scan-skip-silent") : NULL;
            const char* skip_ms = section ? strstr(section, "--scan-skip-silent-ms <ms>") : NULL;
            const char* first_no_voice = strstr(text, "--no-scan-voice-only");
            if (!voice || !no_voice || !skip || !no_skip || first_no_voice != no_voice || !(voice < no_voice)
                || !(no_voice < skip) || !(skip < no_skip) || !skip_ms || !(no_skip < skip_ms)
                || !strstr(skip_ms, "10..500")
                || !strstr(section, "In --trunk-scan, -t never shortens a conventional target's idle dwell")) {
                DSD_FPRINTF(stderr, "scan switches are not together in the Trunking Options help section\n");
                test_rc = 1;
            }
        }
    }
    if (help_fd >= 0) {
        dsd_close(help_fd);
        (void)remove(help_path);
    }
    if (saved_stdout >= 0) {
        dsd_close(saved_stdout);
    }
    freeState(state);
    free(opts);
    free(state);
    free(text);
    return test_rc;
}

/* A config-inherited trunk scan survives a CLI cap override in both spellings: the pre-getopt
 * compaction has to consume the flag and its value, or the bare value token reads as a
 * positional input and the inherited trunk scan is switched off. */
static int
test_bootstrap_inherited_trunk_scan_preserves_max_visit_override(void) {
    static const char* ini = "[trunk_scan]\n"
                             "enabled = true\n"
                             "targets_csv = \"targets.csv\"\n"
                             "\n"
                             "[trunking]\n"
                             "scan_max_visit_ms = 30000\n";
    int test_rc = 0;

    for (int equals = 0; equals < 2; equals++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }

        initOpts(opts);
        initState(state);

        (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
        (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

        char cfg_path[1024];
        if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
            DSD_FPRINTF(stderr, "failed to create temp max visit ini\n");
            freeState(state);
            free(opts);
            free(state);
            return 1;
        }

        char arg0[] = "dsd-neo";
        char arg1[] = "--config";
        char arg2[1024];
        char arg_flag[] = "--scan-max-visit-ms";
        char arg_value[] = "20000";
        char arg_equals[] = "--scan-max-visit-ms=20000";
        DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
        char* argv_space[] = {arg0, arg1, arg2, arg_flag, arg_value, NULL};
        char* argv_equals[] = {arg0, arg1, arg2, arg_equals, NULL};
        char** argv = equals ? argv_equals : argv_space;
        const int argc = equals ? 4 : 5;

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &exit_rc);

        if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0) {
            DSD_FPRINTF(stderr, "%s form: expected cap override to continue, got rc=%d exit_rc=%d\n",
                        equals ? "equals" : "space", rc, exit_rc);
            test_rc = 1;
        }
        if (opts->trunk_scan_enabled != 1 || strcmp(opts->trunk_scan_lists[0].path, "targets.csv") != 0
            || opts->scan_max_visit_ms != 20000) {
            DSD_FPRINTF(stderr,
                        "%s form: expected inherited trunk scan with cap 20000, got enabled=%d targets=%s "
                        "max_visit=%d\n",
                        equals ? "equals" : "space", opts->trunk_scan_enabled, opts->trunk_scan_lists[0].path,
                        opts->scan_max_visit_ms);
            test_rc = 1;
        }

        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

/* Issue #527: one tone-switch parse. @p args are the arguments after the program name (at most 8); the parse's rc,
 * exit code and stderr come back, and the caller frees @p opts / @p state with free_tone_parse(). A non-NULL
 * @p config_map is a channel map a loaded config names ([trunking] chan_csv), which the engine imports, not the
 * parse. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    int rc;
    int exit_rc;
    char output[4096];
} tone_parse;

static int
run_tone_parse_with_config_map(tone_parse* out, const char* const* args, int count, const char* config_map) {
    DSD_MEMSET(out, 0, sizeof(*out));
    out->opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    out->state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!out->opts || !out->state || count > 8) {
        return -1;
    }
    initOpts(out->opts);
    initState(out->state);
    if (config_map) {
        DSD_SNPRINTF(out->opts->chan_in_file, sizeof out->opts->chan_in_file, "%s", config_map);
    }
    char storage[9][256];
    char* argv[10] = {0};
    DSD_SNPRINTF(storage[0], sizeof storage[0], "%s", "dsd-neo");
    argv[0] = storage[0];
    for (int i = 0; i < count; i++) {
        DSD_SNPRINTF(storage[i + 1], sizeof storage[i + 1], "%s", args[i]);
        argv[i + 1] = storage[i + 1];
    }
    int argc_effective = 0;
    out->rc = parse_args_capture_stderr(count + 1, argv, out->opts, out->state, &argc_effective, &out->exit_rc,
                                        out->output, sizeof out->output);
    return 0;
}

static int
run_tone_parse(tone_parse* out, const char* const* args, int count) {
    return run_tone_parse_with_config_map(out, args, count, NULL);
}

static void
free_tone_parse(tone_parse* p) {
    if (p->state) {
        freeState(p->state);
    }
    free(p->opts);
    free(p->state);
}

/* Issue #527: --tone-allow and --tone-block take a '/'-separated list in both long-option spellings, --no-tone-filter
 * none; a list is stored as written (a bare code as N), and the switches share one setting, so a second one is an
 * error, as on a scan row. */
static int
test_tone_filter_options_parse(void) {
    static const struct {
        const char* args[4];
        int count;
        int mode;
        const char* list;
    } cases[] = {
        {{"--tone-allow", "D023/100/67.0", "-fA"}, 3, DSD_TONE_FILTER_ALLOW, "67.0/100.0/D023N"},
        {{"--tone-block=d023i", "-fA"}, 2, DSD_TONE_FILTER_BLOCK, "D023I"},
        {{"-fA", "--tone-allow=254.1"}, 2, DSD_TONE_FILTER_ALLOW, "254.1"},
        {{"--no-tone-filter", "-fA"}, 2, DSD_TONE_FILTER_OFF, ""},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        tone_parse p;
        if (run_tone_parse(&p, cases[i].args, cases[i].count) != 0) {
            free_tone_parse(&p);
            return 1;
        }
        char list[DSD_TONE_LIST_TEXT_MAX + 1] = "";
        (void)dsd_tone_set_format(&p.opts->analog_tone_set, list, sizeof list);
        if (p.rc != DSD_PARSE_CONTINUE || p.exit_rc != 0 || p.opts->analog_tone_filter != cases[i].mode
            || strcmp(list, cases[i].list) != 0 || p.opts->analog_only != 1 || strstr(p.output, "tone filter")) {
            DSD_FPRINTF(stderr, "tone case %zu: rc=%d exit_rc=%d mode=%d list=\"%s\" stderr=\"%s\"\n", i, p.rc,
                        p.exit_rc, p.opts->analog_tone_filter, list, p.output);
            test_rc = 1;
        }
        free_tone_parse(&p);
    }
    return test_rc;
}

/* A refused list is an error naming the switch and the entry by number, never the text given; the policy stays off. */
static int
test_tone_filter_options_refused(void) {
    static const struct {
        const char* args[3];
        int count;
        const char* why;
    } cases[] = {
        {{"--tone-allow", "100.0,67.0"}, 2, "--tone-allow: use / between entries, not commas"},
        {{"--tone-block", "67.0/161.0"}, 2, "--tone-block: entry 2 is not a standard CTCSS tone or DCS code"},
        {{"--tone-allow=D023N/D047I"}, 1, "--tone-allow: entry 2 is the same DCS signal as entry 1 (D023N)"},
        {{"--tone-allow="}, 1, "--tone-allow: the list is empty"},
        {{"--tone-block"}, 1, "--tone-block requires a '/'-separated list"},
        {{"--tone-allow", "100.0", "--tone-block=67.0"}, 3, "may be given only once"},
        {{"--no-tone-filter", "--no-tone-filter"},
         2,
         "--no-tone-filter: --tone-allow, --tone-block and --no-tone-filter"},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        tone_parse p;
        if (run_tone_parse(&p, cases[i].args, cases[i].count) != 0) {
            free_tone_parse(&p);
            return 1;
        }
        if (p.rc != DSD_PARSE_ERROR || p.exit_rc != 1 || !strstr(p.output, cases[i].why) || strstr(p.output, "161.0")
            || strstr(p.output, "D047I")) {
            DSD_FPRINTF(stderr, "tone refusal %zu: rc=%d exit_rc=%d stderr=\"%s\", want \"%s\"\n", i, p.rc, p.exit_rc,
                        p.output, cases[i].why);
            test_rc = 1;
        }
        if (i < 5 && p.opts->analog_tone_filter != DSD_TONE_FILTER_OFF) {
            DSD_FPRINTF(stderr, "tone refusal %zu left the policy on\n", i);
            test_rc = 1;
        }
        free_tone_parse(&p);
    }
    return test_rc;
}

/* The policy judges only the analog FM monitor and nfm scan rows: set for a session with neither (a digital mode, the
 * AM monitor), it parses and says once that it has no effect. */
static int
test_tone_filter_warns_outside_the_fm_monitor(void) {
    static const struct {
        const char* args[5];
        int count;
        int warn;
    } cases[] = {
        {{"--tone-allow", "100.0"}, 2, 1},
        {{"--tone-block", "D023N", "-fs"}, 3, 1},
        {{"--tone-allow", "100.0", "-fM", "-i", "rtl"}, 5, 1},
        {{"--tone-allow", "100.0", "-fA"}, 3, 0},
        {{"--no-tone-filter"}, 1, 0},
    };

    static const char* const expected =
        "the tone filter (--tone-allow/--tone-block, [analog] tone_filter) has no effect";
    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        tone_parse p;
        if (run_tone_parse(&p, cases[i].args, cases[i].count) != 0) {
            free_tone_parse(&p);
            return 1;
        }
        const char* first = strstr(p.output, expected);
        const int warned = first != NULL ? 1 : 0;
        if (p.rc != DSD_PARSE_CONTINUE || warned != cases[i].warn || (first && strstr(first + 1, expected))) {
            DSD_FPRINTF(stderr, "tone warning %zu: rc=%d warned=%d want %d stderr=\"%s\"\n", i, p.rc, warned,
                        cases[i].warn, p.output);
            test_rc = 1;
        }
        free_tone_parse(&p);
    }
    return test_rc;
}

/* A -Y scan runs the policy on its nfm rows as well as under the FM monitor, so the warning weighs the list imported
 * with the command line: an untyped list under the AM monitor, or a typed one with no nfm row under a digital mode,
 * cannot use it; an nfm row can, and so can the FM monitor on a row that runs it -- every row of an untyped list, a row
 * without a mode of its own on a typed one -- but not on a typed list whose rows all declare a digital mode or am,
 * which each run their own (an am row the AM monitor, which hears no tone). A -Y scan with no list to come stays on the
 * configured decode mode and is weighed by it, as on a session without a scan. A list the engine still imports (a
 * config file's, or a -C map the command line read no row from) and --trunk-scan targets are weighed when the engine
 * loads them, so parsing says nothing for them. */
static int
test_tone_filter_warns_on_scan_lists(void) {
    char untyped[256];
    char digital[256];
    char with_nfm[256];
    char with_blank[256];
    char with_am[256];
    char header_only[256];

    const struct {
        char* path;
        const char* contents;
    } lists[] = {
        {untyped, "channel,frequency_hz\n1,154430000\n2,155475000\n"},
        {digital, "channel,frequency_hz,mode\n1,461000000,dmr\n2,851012500,p25\n"},
        {with_nfm, "channel,frequency_hz,mode\n1,461000000,dmr\n2,154430000,nfm\n"},
        {with_blank, "channel,frequency_hz,mode\n1,461000000,dmr\n2,154430000,\n"},
        {with_am, "channel,frequency_hz,mode\n1,461000000,dmr\n2,118300000,am\n"},
        {header_only, "channel,frequency_hz,mode\n"},
    };

    for (size_t i = 0; i < sizeof lists / sizeof lists[0]; i++) {
        if (test_create_temp_ini_with_contents(lists[i].contents, lists[i].path, sizeof untyped) != 0) {
            /* Remove the lists already made, so later tests do not trip over them. */
            DSD_FPRINTF(stderr, "failed to create temp scan list %zu\n", i);
            for (size_t made = 0; made < i; made++) {
                (void)remove(lists[made].path);
            }
            return 1;
        }
    }

    const struct {
        const char* args[8];
        int count;
        int warn;
        const char* config_map;
    } cases[] = {
        {{"--tone-allow", "100.0", "-fM", "-i", "rtl", "-Y", "-C", untyped}, 8, 1, NULL},
        {{"--tone-allow", "100.0", "-fs", "-Y", "-C", digital}, 6, 1, NULL},
        {{"--tone-block", "D023N", "-fs", "-Y", "-C", with_nfm}, 6, 0, NULL},
        {{"--tone-allow", "100.0", "-fA", "-Y", "-C", untyped}, 6, 0, NULL},
        {{"--tone-allow", "100.0", "-fA", "-Y", "-C", digital}, 6, 1, NULL},
        {{"--tone-allow", "100.0", "-fA", "-Y", "-C", with_blank}, 6, 0, NULL},
        {{"--tone-allow", "100.0", "-fs", "-Y", "-C", with_blank}, 6, 1, NULL},
        {{"--tone-allow", "100.0", "-fA", "-Y", "-C", with_nfm}, 6, 0, NULL},
        {{"--tone-allow", "100.0", "-fA", "-Y", "-C", with_am}, 6, 1, NULL},
        {{"--tone-allow", "100.0", "-fs", "-Y", "-C", with_am}, 6, 1, NULL},
        {{"--tone-allow", "100.0", "-fs", "-Y"}, 4, 1, NULL},
        {{"--tone-allow", "100.0", "-fM", "-i", "rtl", "-Y"}, 6, 1, NULL},
        {{"--tone-allow", "100.0", "-fA", "-Y"}, 4, 0, NULL},
        {{"--tone-allow", "100.0", "-fs", "-Y"}, 4, 0, digital},
        {{"--tone-allow", "100.0", "-fs", "-Y", "-C", header_only}, 6, 0, NULL},
        {{"--no-tone-filter", "-fs", "-Y", "-C", digital}, 5, 0, NULL},
    };

    static const char* const expected =
        "the tone filter (--tone-allow/--tone-block, [analog] tone_filter) has no effect";
    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        tone_parse p;
        if (run_tone_parse_with_config_map(&p, cases[i].args, cases[i].count, cases[i].config_map) != 0) {
            free_tone_parse(&p);
            test_rc = 1;
            break;
        }
        const char* first = strstr(p.output, expected);
        const int warned = first != NULL ? 1 : 0;
        if (p.rc != DSD_PARSE_CONTINUE || warned != cases[i].warn || (first && strstr(first + 1, expected))) {
            DSD_FPRINTF(stderr, "scan tone warning %zu: rc=%d warned=%d want %d stderr=\"%s\"\n", i, p.rc, warned,
                        cases[i].warn, p.output);
            test_rc = 1;
        }
        free_tone_parse(&p);
    }
    for (size_t i = 0; i < sizeof lists / sizeof lists[0]; i++) {
        (void)remove(lists[i].path);
    }
    return test_rc;
}

/* Issue #525: --nfm-bandwidth-hz takes whole Hz in both long-option spellings and lands in the
 * configured NFM width. The value token must be consumed before getopt runs, or it would read
 * as a positional input and the -fA after it would not be seen. */
static int
test_nfm_bandwidth_long_option_parses(void) {
    static const int wanted[] = {8000, 12500, 25000};
    int test_rc = 0;
    for (size_t i = 0; i < sizeof wanted / sizeof wanted[0]; i++) {
        for (int equals = 0; equals < 2; equals++) {
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
            if (!opts || !state) {
                free(opts);
                free(state);
                return 1;
            }
            initOpts(opts);
            initState(state);

            char arg0[] = "dsd-neo";
            char arg_flag[] = "--nfm-bandwidth-hz";
            char value[16];
            char equals_form[48];
            char arg_mode[] = "-fA";
            char arg_in[] = "-i";
            char arg_rtl[] = "rtl";
            DSD_SNPRINTF(value, sizeof value, "%d", wanted[i]);
            DSD_SNPRINTF(equals_form, sizeof equals_form, "--nfm-bandwidth-hz=%d", wanted[i]);
            char* argv_space[] = {arg0, arg_flag, value, arg_mode, arg_in, arg_rtl, NULL};
            char* argv_equals[] = {arg0, equals_form, arg_mode, arg_in, arg_rtl, NULL};
            char** argv = equals ? argv_equals : argv_space;
            const int argc = equals ? 5 : 6;

            char output[4096];
            int argc_effective = 0;
            int exit_rc = 0;
            int rc =
                parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, output, sizeof output);
            if (rc != DSD_PARSE_CONTINUE || exit_rc != 0 || opts->analog_nfm_bandwidth_hz != wanted[i]
                || opts->analog_only != 1) {
                DSD_FPRINTF(stderr,
                            "%s form: expected --nfm-bandwidth-hz %d with -fA, got rc=%d exit_rc=%d width=%d "
                            "analog_only=%d\n",
                            equals ? "equals" : "space", wanted[i], rc, exit_rc, opts->analog_nfm_bandwidth_hz,
                            opts->analog_only);
                test_rc = 1;
            }
            /* A radio input is where the width acts, so there is nothing to warn about. */
            if (strstr(output, "--nfm-bandwidth-hz has no effect") != NULL) {
                DSD_FPRINTF(stderr, "%s form: unexpected PCM warning on RTL input: \"%s\"\n",
                            equals ? "equals" : "space", output);
                test_rc = 1;
            }

            freeState(state);
            free(opts);
            free(state);
        }
    }
    return test_rc;
}

/* An unsupported width is refused, never clamped: the error names the flag, the range and the
 * value, the parse fails with exit code 1, and the configured width stays the default. */
static int
test_nfm_bandwidth_rejects_invalid_values(void) {
    static const struct {
        const char* argv1;
        const char* argv2;
        const char* shown;
    } cases[] = {
        {"--nfm-bandwidth-hz", "7999", "7999 Hz"},
        {"--nfm-bandwidth-hz=25001", NULL, "25001 Hz"},
        {"--nfm-bandwidth-hz", "12.5k", "\"12.5k\""},
        {"--nfm-bandwidth-hz=12500Hz", NULL, "\"12500Hz\""},
        {"--nfm-bandwidth-hz", "-12500",
         "requires a width in Hz"}, /* a value starting with '-' is not quoted (issue #1037) */
        {"--nfm-bandwidth-hz=", NULL, "\"\""},
        {"--nfm-bandwidth-hz", "0", "0 Hz"},
        {"--nfm-bandwidth-hz", " 12500", "\" 12500\""},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg1[64];
        char arg2[32];
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", cases[i].argv1);
        if (cases[i].argv2) {
            DSD_SNPRINTF(arg2, sizeof arg2, "%s", cases[i].argv2);
        }
        char* argv[] = {arg0, arg1, cases[i].argv2 ? arg2 : NULL, NULL};
        const int argc = cases[i].argv2 ? 3 : 2;

        char output[4096];
        int argc_effective = 0;
        int exit_rc = 0;
        int rc = parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, output, sizeof output);
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || opts->analog_nfm_bandwidth_hz != 0) {
            DSD_FPRINTF(stderr, "%s %s: expected a refusal, got rc=%d exit_rc=%d width=%d\n", cases[i].argv1,
                        cases[i].argv2 ? cases[i].argv2 : "", rc, exit_rc, opts->analog_nfm_bandwidth_hz);
            test_rc = 1;
        }
        /* A value starting with '-' is never printed (issue #1037). */
        const int dash_shown =
            cases[i].argv2 != NULL && cases[i].argv2[0] == '-' && strstr(output, cases[i].argv2) != NULL;
        if (!strstr(output, "--nfm-bandwidth-hz") || !strstr(output, "8000") || !strstr(output, "25000")
            || !strstr(output, cases[i].shown) || dash_shown) {
            DSD_FPRINTF(stderr, "%s %s: error does not name the flag, range and value (%s): \"%s\"\n", cases[i].argv1,
                        cases[i].argv2 ? cases[i].argv2 : "", cases[i].shown, output);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    /* A trailing flag with no value is an error, not a silently ignored option. */
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[] = "--nfm-bandwidth-hz";
    char* argv[] = {arg0, arg1, NULL};
    char output[4096];
    int argc_effective = 0;
    int exit_rc = 0;
    int rc = parse_args_capture_stderr(2, argv, opts, state, &argc_effective, &exit_rc, output, sizeof output);
    if (rc != DSD_PARSE_ERROR || exit_rc != 1 || !strstr(output, "--nfm-bandwidth-hz requires")) {
        DSD_FPRINTF(stderr, "missing value: expected a refusal, got rc=%d exit_rc=%d stderr \"%s\"\n", rc, exit_rc,
                    output);
        test_rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

/* --squelch <setting> (issue #518 follow-up): the squelch grammar in both long-option spellings, marking the squelch as
 * the command line's so an input spec's sql field leaves it; a refusal names the grammar and never repeats the text. */
static int
run_squelch_option(const char* argv1, const char* argv2, dsd_opts* opts, int* rc, int* exit_rc, char* output,
                   size_t output_size) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!state) {
        return -1;
    }
    DSD_MEMSET(opts, 0, sizeof(*opts));
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg1[64];
    char arg2[32];
    DSD_SNPRINTF(arg1, sizeof arg1, "%s", argv1);
    if (argv2) {
        DSD_SNPRINTF(arg2, sizeof arg2, "%s", argv2);
    }
    char* argv[] = {arg0, arg1, argv2 ? arg2 : NULL, NULL};
    int argc_effective = 0;
    *exit_rc = 0;
    *rc = parse_args_capture_stderr(argv2 ? 3 : 2, argv, opts, state, &argc_effective, exit_rc, output, output_size);
    freeState(state);
    free(state);
    return 0;
}

static int
test_squelch_option(void) {
    static const struct {
        const char* argv1;
        const char* argv2;
        double db; /* LEVEL: the threshold in dB, 0 = off */
        int mode;
        int margin;
    } good[] = {
        {"--squelch", "auto", 0.0, DSD_SQUELCH_MODE_AUTO, 10},
        {"--squelch", "auto+6", 0.0, DSD_SQUELCH_MODE_AUTO, 6},
        {"--squelch=AUTO+30", NULL, 0.0, DSD_SQUELCH_MODE_AUTO, 30},
        {"--squelch", "noise", 0.0, DSD_SQUELCH_MODE_NOISE, 10},
        {"--squelch=noise+14", NULL, 0.0, DSD_SQUELCH_MODE_NOISE, 14},
        {"--squelch=-60", NULL, -60.0, DSD_SQUELCH_MODE_LEVEL, 0},
        {"--squelch", "-47.5", -47.5, DSD_SQUELCH_MODE_LEVEL, 0},
        {"--squelch", "off", 0.0, DSD_SQUELCH_MODE_LEVEL, 0},
    };

    static const struct {
        const char* argv1;
        const char* argv2;
        const char* why;
    } bad[] = {
        {"--squelch", "noise+31", "3 to 30"},   {"--squelch", "noise+SECRET", "noise+N"},
        {"--squelch", "auto+2", "3 to 30"},     {"--squelch=SECRET", NULL, "expected off"},
        {"--squelch", "auto+SECRET", "auto+N"}, {"--squelch", NULL, "--squelch requires a setting"},
    };

    int test_rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!opts) {
        return 1;
    }
    char output[4096];
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        int rc = 0;
        int exit_rc = 0;
        if (run_squelch_option(good[i].argv1, good[i].argv2, opts, &rc, &exit_rc, output, sizeof output) != 0) {
            free(opts);
            return 1;
        }
        int ok = rc == DSD_PARSE_CONTINUE && opts->rtl_squelch_cli_set == 1 && opts->rtl_squelch_mode == good[i].mode;
        if (dsd_squelch_mode_is_dynamic(good[i].mode)) {
            ok = ok && opts->rtl_squelch_margin_db == good[i].margin;
        } else if (good[i].db < 0.0) {
            const double want = dsd_squelch_level_from_sql(good[i].db);
            ok = ok && fabs(opts->rtl_squelch_level - want) <= 1e-9 * want;
        } else {
            ok = ok && dsd_squelch_is_off(opts->rtl_squelch_level);
        }
        if (!ok) {
            DSD_FPRINTF(stderr, "%s %s: rc=%d mode=%d level=%g margin=%d cli=%d\n", good[i].argv1,
                        good[i].argv2 ? good[i].argv2 : "", rc, opts->rtl_squelch_mode, opts->rtl_squelch_level,
                        opts->rtl_squelch_margin_db, opts->rtl_squelch_cli_set);
            test_rc = 1;
        }
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int rc = 0;
        int exit_rc = 0;
        if (run_squelch_option(bad[i].argv1, bad[i].argv2, opts, &rc, &exit_rc, output, sizeof output) != 0) {
            free(opts);
            return 1;
        }
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || opts->rtl_squelch_cli_set || !strstr(output, bad[i].why)
            || strstr(output, "SECRET")) {
            DSD_FPRINTF(stderr, "%s %s: expected a refusal naming \"%s\", got rc=%d exit_rc=%d \"%s\"\n", bad[i].argv1,
                        bad[i].argv2 ? bad[i].argv2 : "", bad[i].why, rc, exit_rc, output);
            test_rc = 1;
        }
    }
    free(opts);
    return test_rc;
}

/* --squelch-analog-default <auto[+N]|noise[+N]> (issue #899) in both spellings: the default the decoder runs on an
 * analog channel of a radio input. --squelch, before or after it, is an explicit squelch that ends it; off and a level
 * are refused (no default is the option left out), naming the grammar and never repeating the text. */
static int
run_squelch_default_args(int argc, const char* const* args, dsd_opts* opts, int* rc, int* exit_rc, char* output,
                         size_t output_size) {
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!state || argc > 4) {
        free(state);
        return -1;
    }
    DSD_MEMSET(opts, 0, sizeof(*opts));
    initOpts(opts);
    initState(state);
    char buf[5][40];
    char* argv[6] = {NULL};
    DSD_SNPRINTF(buf[0], sizeof buf[0], "%s", "dsd-neo");
    argv[0] = buf[0];
    for (int i = 0; i < argc; i++) {
        DSD_SNPRINTF(buf[i + 1], sizeof buf[i + 1], "%s", args[i]);
        argv[i + 1] = buf[i + 1];
    }
    int argc_effective = 0;
    *exit_rc = 0;
    *rc = parse_args_capture_stderr(argc + 1, argv, opts, state, &argc_effective, exit_rc, output, output_size);
    freeState(state);
    free(state);
    return 0;
}

static int
test_squelch_analog_default_option(void) {
    static const struct {
        const char* args[4];
        int argc;
        int mode;
        int margin;
        int ended;
    } good[] = {
        {{"--squelch-analog-default", "noise+12"}, 2, DSD_SQUELCH_MODE_NOISE, 12, 0},
        {{"--squelch-analog-default=auto"}, 1, DSD_SQUELCH_MODE_AUTO, 10, 0},
        {{"--squelch-analog-default", "noise", "--squelch=off"}, 3, DSD_SQUELCH_MODE_NOISE, 10, 1},
        {{"--squelch=-60", "--squelch-analog-default", "noise+10"}, 3, DSD_SQUELCH_MODE_NOISE, 10, 1},
        {{"--squelch", "noise+10", "--squelch-analog-default", "noise+10"}, 4, DSD_SQUELCH_MODE_NOISE, 10, 1},
    };

    static const struct {
        int argc;
        const char* args[2];
        const char* why;
    } bad[] = {
        {2, {"--squelch-analog-default", "-60"}, "not a level"},
        {1, {"--squelch-analog-default=-33"}, "not a level"},
        {2, {"--squelch-analog-default", "auto+2"}, "3 to 30"},
        {1, {"--squelch-analog-default=SECRET"}, "expects auto[+N] or noise[+N] (N from 3 to 30)"},
        {1, {"--squelch-analog-default"}, "--squelch-analog-default requires a setting: auto[+N] or noise[+N]"},
        {1, {"--squelch-analog-default=off"}, "not off: leave the option out for no default"},
        {2, {"--squelch-analog-default", "OFF"}, "not off: leave the option out for no default"},
        {2, {"--squelch-analog-default", "0"}, "not off: leave the option out for no default"},
    };

    int test_rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!opts) {
        return 1;
    }
    char output[4096];
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        int rc = 0;
        int exit_rc = 0;
        if (run_squelch_default_args(good[i].argc, good[i].args, opts, &rc, &exit_rc, output, sizeof output) != 0) {
            free(opts);
            return 1;
        }
        const int ended = opts->squelch_default_state == DSD_SQUELCH_DEFAULT_ENDED;
        if (rc != DSD_PARSE_CONTINUE || opts->squelch_default_mode != good[i].mode
            || (dsd_squelch_mode_is_dynamic(good[i].mode) && opts->squelch_default_margin_db != good[i].margin)
            || ended != good[i].ended
            || dsd_squelch_analog_default_pending(opts) == (good[i].ended || !good[i].margin)) {
            DSD_FPRINTF(stderr, "squelch default case %zu: rc=%d mode=%d margin=%d state=%d\n", i, rc,
                        opts->squelch_default_mode, opts->squelch_default_margin_db, opts->squelch_default_state);
            test_rc = 1;
        }
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int rc = 0;
        int exit_rc = 0;
        if (run_squelch_default_args(bad[i].argc, bad[i].args, opts, &rc, &exit_rc, output, sizeof output) != 0) {
            free(opts);
            return 1;
        }
        if (rc != DSD_PARSE_ERROR || exit_rc != 1 || !strstr(output, bad[i].why) || strstr(output, "SECRET")
            || strstr(output, "-33")) {
            DSD_FPRINTF(stderr, "squelch default refusal %zu: want \"%s\", got rc=%d exit_rc=%d \"%s\"\n", i,
                        bad[i].why, rc, exit_rc, output);
            test_rc = 1;
        }
    }
    free(opts);
    return test_rc;
}

/* The NFM width is the radio front end's channel filter: on PCM input (the default Pulse source,
 * a file, UDP or TCP audio) it cannot act, so the flag parses and says so. Radio inputs do not
 * warn; I/Q replay has its own case below, in the radio builds where --iq-replay parses. */
static int
test_nfm_bandwidth_warns_on_pcm_input(void) {
    static const struct {
        const char* input;
        int warn;
    } cases[] = {
        {NULL, 1},
        {"udp:127.0.0.1:7355", 1},
        {"tcp:127.0.0.1:7355", 1},
        {"rtl:0:851.375M", 0},
        {"rtltcp:127.0.0.1:1234", 0},
        {"soapy", 0},
#ifdef USE_RADIO
        /* Issue #947: a fixed live stream is a radio input (dsd_opts_audio_in_dev_is_fixed_stream_spec()). */
        {"iqtcp:127.0.0.1:1234:240k:cs16", 0},
#endif
    };

    static const char* const expected_warning = "--nfm-bandwidth-hz has no effect on PCM input";
    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg_flag[] = "--nfm-bandwidth-hz=12500";
        char arg_mode[] = "-fA";
        char arg_in[] = "-i";
        char arg_spec[64];
        DSD_SNPRINTF(arg_spec, sizeof arg_spec, "%s", cases[i].input ? cases[i].input : "");
        char* argv_plain[] = {arg0, arg_flag, arg_mode, NULL};
        char* argv_input[] = {arg0, arg_flag, arg_mode, arg_in, arg_spec, NULL};
        char** argv = cases[i].input ? argv_input : argv_plain;
        const int argc = cases[i].input ? 5 : 3;

        char output[4096];
        int argc_effective = 0;
        int exit_rc = 0;
        int rc = parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, output, sizeof output);
        if (rc != DSD_PARSE_CONTINUE || exit_rc != 0 || opts->analog_nfm_bandwidth_hz != 12500) {
            DSD_FPRINTF(stderr, "input %s: expected a non-fatal parse, got rc=%d exit_rc=%d width=%d\n",
                        cases[i].input ? cases[i].input : "(default)", rc, exit_rc, opts->analog_nfm_bandwidth_hz);
            test_rc = 1;
        }
        const int warned = strstr(output, expected_warning) != NULL ? 1 : 0;
        if (warned != cases[i].warn) {
            DSD_FPRINTF(stderr, "input %s: warned=%d, want %d; stderr was \"%s\"\n",
                        cases[i].input ? cases[i].input : "(default)", warned, cases[i].warn, output);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }

    /* Issue #621: with a rigctl peer the NFM width is the FM passband the peer is asked for, in place of -B, while the
       FM monitor runs, so it is said as that, not as having no effect. */
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char arg_flag[] = "--nfm-bandwidth-hz=12500";
    char arg_mode[] = "-fA";
    char arg_in[] = "-i";
    char arg_spec[] = "tcp:127.0.0.1:7355";
    char arg_rigctl[] = "-U";
    char arg_port[] = "4532";
    char* argv[] = {arg0, arg_flag, arg_mode, arg_in, arg_spec, arg_rigctl, arg_port, NULL};
    char output[4096];
    int argc_effective = 0;
    int exit_rc = 0;
    const int rc = parse_args_capture_stderr(7, argv, opts, state, &argc_effective, &exit_rc, output, sizeof output);
    if (rc != DSD_PARSE_CONTINUE || exit_rc != 0 || opts->analog_nfm_bandwidth_hz != 12500 || opts->use_rigctl != 1
        || strstr(output, "has no effect")
        || !strstr(output, "NOTICE: --nfm-bandwidth-hz filters nothing on PCM input; with rigctl (-U) it is the FM "
                           "passband the peer is asked for, in place of -B, while the FM monitor runs.")) {
        DSD_FPRINTF(stderr, "--nfm-bandwidth-hz on PCM input with rigctl: rc=%d exit_rc=%d\n%s\n", rc, exit_rc, output);
        test_rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

#ifdef USE_RADIO
/* An I/Q replay runs the capture through the radio front end, channel filter included: the width
 * acts there, so the flag parses without the PCM warning, whichever side of --iq-replay it is on. */
static int
test_nfm_bandwidth_quiet_on_iq_replay(void) {
    char metadata_path[1024];
    char data_path[1024];
    if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temporary IQ fixture\n");
        return 1;
    }
    int test_rc = 0;
    for (int flag_first = 0; flag_first <= 1; flag_first++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            test_rc = 1;
            break;
        }
        initOpts(opts);
        initState(state);

        char arg0[] = "dsd-neo";
        char arg_flag[] = "--nfm-bandwidth-hz=12500";
        char arg_mode[] = "-fA";
        char arg_replay[] = "--iq-replay";
        char arg_path[1024];
        DSD_SNPRINTF(arg_path, sizeof arg_path, "%s", metadata_path);
        char* argv_flag_first[] = {arg0, arg_flag, arg_mode, arg_replay, arg_path, NULL};
        char* argv_flag_last[] = {arg0, arg_replay, arg_path, arg_mode, arg_flag, NULL};
        char** argv = flag_first ? argv_flag_first : argv_flag_last;

        char output[4096];
        int argc_effective = 0;
        int exit_rc = 0;
        int rc = parse_args_capture_stderr(5, argv, opts, state, &argc_effective, &exit_rc, output, sizeof output);
        if (rc != DSD_PARSE_CONTINUE || exit_rc != 0 || opts->analog_nfm_bandwidth_hz != 12500
            || !opts->iq_replay_requested) {
            DSD_FPRINTF(stderr, "iq replay (flag %s): expected a parse, got rc=%d exit_rc=%d width=%d replay=%d\n",
                        flag_first ? "first" : "last", rc, exit_rc, opts->analog_nfm_bandwidth_hz,
                        opts->iq_replay_requested);
            test_rc = 1;
        }
        if (strstr(output, "has no effect on PCM input") != NULL) {
            DSD_FPRINTF(stderr, "iq replay (flag %s): warned as PCM input; stderr was \"%s\"\n",
                        flag_first ? "first" : "last", output);
            test_rc = 1;
        }

        freeState(state);
        free(opts);
        free(state);
    }
    (void)remove(metadata_path);
    (void)remove(data_path);
    return test_rc;
}
#endif

#ifdef USE_RADIO
/* Bootstrap "dsd-neo [--config <ini>] --iq-replay <capture>" (no config when @p ini is NULL), then take what a save of
   the session writes into @p out. */
static int
bootstrap_replay_and_snapshot(const char* ini, const char* metadata_path, dsdneoUserConfig* out) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    char cfg_path[1024] = "";
    int rc = (ini != NULL && test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) ? 1 : 0;
    if (rc == 0) {
        char arg0[] = "dsd-neo";
        char arg_config[] = "--config";
        char arg_replay[] = "--iq-replay";
        char arg_capture[1024];
        DSD_SNPRINTF(arg_capture, sizeof arg_capture, "%s", metadata_path);
        char* argv_config[] = {arg0, arg_config, cfg_path, arg_replay, arg_capture, NULL};
        char* argv_plain[] = {arg0, arg_replay, arg_capture, NULL};
        const int argc = ini != NULL ? 5 : 3;
        int argc_effective = 0;
        int exit_rc = -1;
        const int boot =
            dsd_runtime_bootstrap(argc, ini != NULL ? argv_config : argv_plain, opts, state, &argc_effective, &exit_rc);
        if (boot != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0 || !dsd_opts_input_is_iq_replay(opts)) {
            DSD_FPRINTF(stderr, "replay bootstrap: rc=%d exit=%d input=%s\n", boot, exit_rc, opts->audio_in_dev);
            rc = 1;
        }
        dsd_snapshot_opts_to_user_config(opts, state, out);
    }
    if (cfg_path[0] != '\0') {
        (void)remove(cfg_path);
    }
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* Issue #743 (B1): a session the command line turns into an I/Q replay saves (autosave, Save, --print-config) the
   [input] of the config it loaded, not the replay as a file input the next start refuses; with no config loaded, it
   saves no [input]. */
static int
test_bootstrap_replay_saves_the_loaded_input(void) {
    char metadata_path[1024];
    char data_path[1024];
    if (test_create_temp_iq_fixture(metadata_path, sizeof metadata_path, data_path, sizeof data_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temporary IQ fixture\n");
        return 1;
    }
    static const char* ini = "[input]\n"
                             "source = \"rtltcp\"\n"
                             "rtltcp_host = \"radio.example\"\n"
                             "rtltcp_port = 1235\n"
                             "rtl_freq = \"851.0125M\"\n"
                             "rtl_gain = 12\n";
    static dsdneoUserConfig saved;
    int rc = bootstrap_replay_and_snapshot(ini, metadata_path, &saved);
    if (!saved.has_input || saved.input_source != DSDCFG_INPUT_RTLTCP || strcmp(saved.rtltcp_host, "radio.example") != 0
        || saved.rtltcp_port != 1235 || strcmp(saved.rtl_freq, "851.0125M") != 0 || saved.rtl_gain != 12) {
        DSD_FPRINTF(stderr, "replay with a config: saves source %d host \"%s\" freq \"%s\" gain %d file \"%s\"\n",
                    saved.input_source, saved.rtltcp_host, saved.rtl_freq, saved.rtl_gain, saved.file_path);
        rc = 1;
    }
    rc |= bootstrap_replay_and_snapshot(NULL, metadata_path, &saved);
    if (saved.has_input) {
        DSD_FPRINTF(stderr, "replay without a config: saves source %d file \"%s\", want no [input]\n",
                    saved.input_source, saved.file_path);
        rc = 1;
    }
    (void)remove(metadata_path);
    (void)remove(data_path);
    return rc;
}
#endif

/* One command line of the I/Q stream rows (issue #743): its arguments after argv[0], and what the parse must say. */
typedef struct {
    const char* args[6];
    int want_rc;          /* DSD_PARSE_CONTINUE or DSD_PARSE_ERROR */
    const char* want_err; /* text the refusal's message holds, or NULL */
    const char* want_dev; /* the input the parse leaves, or NULL */
} cli_stream_row;

static int
run_cli_stream_row(const cli_stream_row* row) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char storage[7][256];
    char* argv[8] = {NULL};
    int argc = 0;
    DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    for (size_t i = 0; i < 6 && row->args[i] != NULL; i++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", row->args[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    int argc_effective = 0;
    int exit_rc = 0;
    char err[4096];
    const int rc = parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
    int fail = rc != row->want_rc;
    if (row->want_rc == DSD_PARSE_ERROR) {
        fail |= exit_rc != 1;
    }
    if (row->want_err != NULL) {
        fail |= strstr(err, row->want_err) == NULL;
    }
    if (row->want_dev != NULL) {
        fail |= strcmp(opts->audio_in_dev, row->want_dev) != 0;
    }
    if (fail) {
        DSD_FPRINTF(stderr, "FAIL: %s %s %s: rc=%d (want %d) exit=%d dev=\"%s\" (want \"%s\") stderr:\n%s\n",
                    row->args[0], row->args[1] ? row->args[1] : "", row->args[2] ? row->args[2] : "", rc, row->want_rc,
                    exit_rc, opts->audio_in_dev, row->want_dev ? row->want_dev : "", err);
    }
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return fail;
}

/* Issue #743: -i iqtcp: / -i iqudp: is read while the command line is parsed. A spec that reads is kept in its
   canonical form; a field it refuses fails the parse with exit 1 and a message naming the field. In a build without
   radio support the spec is read and refused, as --iq-replay is. */
static int
test_iq_stream_spec_on_the_command_line(void) {
    static const char k_tcp[] = "iqtcp:127.0.0.1:1234:240k:cs16";
#ifdef USE_RADIO
    static const cli_stream_row rows[] = {
        {{"-i", k_tcp, NULL}, DSD_PARSE_CONTINUE, NULL, "iqtcp:127.0.0.1:1234:240000:cs16"},
        {{"-i", "iqudp:0.0.0.0:7356:1.152M:CF32:851.0125M", NULL},
         DSD_PARSE_CONTINUE,
         NULL,
         "iqudp:0.0.0.0:7356:1152000:cf32:851012500"},
        {{"-i", "iqtcp:radio.example:1234:48000:cu8:", NULL},
         DSD_PARSE_CONTINUE,
         NULL,
         "iqtcp:radio.example:1234:48000:cu8"},
        {{"-i", "iqtcp::1234:240k:cs16", NULL}, DSD_PARSE_ERROR, "-i: iqtcp: HOST is empty", NULL},
        {{"-i", "iqtcp", NULL},
         DSD_PARSE_ERROR,
         "-i: iqtcp: HOST is missing (expected iqtcp:HOST:PORT:RATE:FORMAT[:FREQ])",
         NULL},
        {{"-i", "iqudp", NULL},
         DSD_PARSE_ERROR,
         "-i: iqudp: BIND is missing (expected iqudp:BIND:PORT:RATE:FORMAT[:FREQ])",
         NULL},
        {{"-i", "iqudp::1234:240k:cs16", NULL}, DSD_PARSE_ERROR, "-i: iqudp: BIND is empty", NULL},
        {{"-i", "iqtcp:h:0:240k:cs16", NULL}, DSD_PARSE_ERROR, "PORT '0' is not a port number from 1 to 65535", NULL},
        {{"-i", "iqtcp:h:65536:240k:cs16", NULL}, DSD_PARSE_ERROR, "PORT '65536'", NULL},
        {{"-i", "iqtcp:h:12x:240k:cs16", NULL}, DSD_PARSE_ERROR, "PORT '12x'", NULL},
        {{"-i", "iqtcp:h:1234:7999:cs16", NULL}, DSD_PARSE_ERROR, "RATE '7999' is outside", NULL},
        {{"-i", "iqtcp:h:1234:240.5:cs16", NULL}, DSD_PARSE_ERROR, "RATE '240.5' is not a whole number", NULL},
        {{"-i", "iqtcp:h:1234:240k:s16", NULL}, DSD_PARSE_ERROR, "FORMAT 's16' is not one of", NULL},
        {{"-i", "iqtcp:h:1234:240k", NULL}, DSD_PARSE_ERROR, "FORMAT is missing", NULL},
        {{"-i", "iqtcp:h:1234:240k:cs16:5G", NULL}, DSD_PARSE_ERROR, "FREQ '5G' is above", NULL},
        {{"-i", "iqtcp:h:1234:240k:cs16:851x", NULL}, DSD_PARSE_ERROR, "FREQ '851x' is not a frequency", NULL},
    };
#else
    static const cli_stream_row rows[] = {
        {{"-i", k_tcp, NULL}, DSD_PARSE_ERROR, "-i iqtcp: requires a build with radio pipeline support", NULL},
        {{"-i", "iqudp:0.0.0.0:7356:48k:cu8", NULL},
         DSD_PARSE_ERROR,
         "-i iqudp: requires a build with radio pipeline support",
         NULL},
        {{"-i", "iqtcp:h:0:240k:cs16", NULL}, DSD_PARSE_ERROR, "PORT '0' is not a port number", NULL},
    };
#endif
    int rc = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        rc |= run_cli_stream_row(&rows[i]);
    }
    return rc;
}

/* A 48 kHz two-channel 16-bit WAV of silence, an I/Q recording a replay opens, at a fresh temporary path. */
static int
write_temp_iq_wav(char* out_path, size_t out_size) {
    int fd = dsd_test_mkstemp(out_path, out_size, "dsdneo_iq_cli");
    if (fd < 0) {
        return -1;
    }
    static const uint8_t header[44] = {'R', 'I', 'F', 'F', 36 + 192, 0, 0,   0,   'W', 'A',  'V',  'E', 'f', 'm', 't',
                                       ' ', 16,  0,   0,   0,        1, 0,   2,   0,   0x80, 0xBB, 0,   0,   0,   0xEE,
                                       2,   0,   4,   0,   16,       0, 'd', 'a', 't', 'a',  192,  0,   0,   0};
    uint8_t zeros[192];
    DSD_MEMSET(zeros, 0, sizeof zeros);
    const int ok = (size_t)dsd_write(fd, header, sizeof header) == sizeof header
                   && (size_t)dsd_write(fd, zeros, sizeof zeros) == sizeof zeros;
    if (dsd_close(fd) != 0 || !ok) {
        (void)remove(out_path);
        return -1;
    }
    return 0;
}

/* Issue #947: --if-* with no IF to describe is refused before any short option runs, so an output a short option opens
   is never touched: an existing -6 recording keeps its bytes, whichever side of it the option stands, and so does one
   whose -i (the last one) names a file. -i ifaudio after the option, attached or in any case, satisfies it. */
static int
test_if_settings_refused_before_outputs(void) {
    static const char k_kept[] = "RIFF an existing recording the refusal must not truncate";
    char wav[1024];
    char replay_path[1024];
    if (test_create_temp_ini_with_contents(k_kept, wav, sizeof wav) != 0
        || write_temp_iq_wav(replay_path, sizeof replay_path) != 0) {
        return 1;
    }
    const char* const before[] = {"--if-channel", "left", "-6", wav};
    const char* const after[] = {"-6", wav, "--if-hz", "11000"};
    const char* const file_last[] = {"--if-channel", "left", "-iifaudio", "-6", wav, "-icapture.wav"};
    /* A replay (a valid I/Q recording) runs in place of any -i: an -i ifaudio beside it is no IF to describe. */
    const char* const replay[] = {"-iifaudio", "--if-channel", "left", "--iq-replay", replay_path, "-6", wav};
    const char* const* const cases[] = {before, after, file_last, replay};
    const int counts[] = {4, 4, 6, 7};
#ifdef USE_RADIO
    const size_t case_count = 4U;
#else
    const size_t case_count = 3U; /* no replay in this build: --iq-replay is refused for that */
#endif
    int rc = 0;
    for (size_t c = 0; c < case_count; c++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            rc = 1;
            break;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        static char err[4096];
        const int boot = bootstrap_with_ini("", cases[c], counts[c], &exit_rc, err, sizeof err, opts, state);
        char back[256];
        back[0] = '\0';
        const int read_rc = read_file_to_buffer(wav, back, sizeof back);
        if (boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || read_rc != 0 || strcmp(back, k_kept) != 0
            || (strstr(err, "use them with --iq-replay-if or -i ifaudio") == NULL
                && strstr(err, "describes a receiver's IF output") == NULL)) {
            DSD_FPRINTF(stderr, "FAIL: --if-* without an IF, case %zu: boot=%d exit=%d, file \"%s\"\n%.300s\n", c, boot,
                        exit_rc, back, err);
            rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }
    (void)remove(wav);
    (void)remove(replay_path);
#ifdef USE_RADIO
    if (dsd_if_audio_backend_refusal(dsd_audio_backend_name()) == NULL) {
        static const cli_stream_row rows[] = {
            {{"--if-channel", "left", "-iIFAUDIO", NULL}, DSD_PARSE_CONTINUE, NULL, "ifaudio"},
            {{"--if-hz", "11000", "-Ni", "ifaudio", NULL}, DSD_PARSE_CONTINUE, NULL, "ifaudio"},
        };
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
            rc |= run_cli_stream_row(&rows[i]);
        }
    }
#endif
    return rc;
}

/* Issue #947: -i ifaudio[:FREQ[:DEVICE]] is read while the command line is parsed, its scheme in any case, attached
   to -i too, and kept in its canonical form; a FREQ it refuses fails the parse with exit 1 naming the field. A device
   name keeps its colons. A build without radio support, or whose audio backend cannot open a sound card input exactly
   (AAudio, none), refuses the input. */
static int
test_if_audio_spec_on_the_command_line(void) {
#ifdef USE_RADIO
    const char* backend_refusal = dsd_if_audio_backend_refusal(dsd_audio_backend_name());
    if (backend_refusal) {
        const cli_stream_row refused = {{"-i", "ifaudio", NULL}, DSD_PARSE_ERROR, "-i ifaudio: this build", NULL};
        return run_cli_stream_row(&refused);
    }
    static const cli_stream_row rows[] = {
        {{"-i", "ifaudio", NULL}, DSD_PARSE_CONTINUE, NULL, "ifaudio"},
        {{"-i", "IFAUDIO", NULL}, DSD_PARSE_CONTINUE, NULL, "ifaudio"},
        {{"-iIfAudio:851.0125M", NULL}, DSD_PARSE_CONTINUE, NULL, "ifaudio:851012500"},
        {{"-i", "ifaudio:0:", NULL}, DSD_PARSE_CONTINUE, NULL, "ifaudio"},
        {{"-i", "ifaudio::Receiver: USB Audio CODEC", NULL},
         DSD_PARSE_CONTINUE,
         NULL,
         "ifaudio::Receiver: USB Audio CODEC"},
        {{"-i", "ifaudio:462.5625M:alsa_input.usb-0:1", NULL},
         DSD_PARSE_CONTINUE,
         NULL,
         "ifaudio:462562500:alsa_input.usb-0:1"},
        {{"-i", "ifaudio:851x", NULL},
         DSD_PARSE_ERROR,
         "-i: ifaudio: FREQ '851x' is not a frequency (Hz, or a number with k, M or G) (expected "
         "ifaudio[:FREQ[:DEVICE]])",
         NULL},
        {{"-i", "ifaudio:5G:Receiver", NULL}, DSD_PARSE_ERROR, "FREQ '5G' is above 4294.967295 MHz", NULL},
        /* A file whose name only starts so stays a file. */
        {{"-i", "./ifaudio", NULL}, DSD_PARSE_CONTINUE, NULL, "./ifaudio"},
        {{"-i", "ifaudio.wav", NULL}, DSD_PARSE_CONTINUE, NULL, "ifaudio.wav"},
    };
#else
    static const cli_stream_row rows[] = {
        {{"-i", "ifaudio", NULL}, DSD_PARSE_ERROR, "-i ifaudio: requires a build with radio pipeline support", NULL},
        {{"-i", "ifaudio:851x", NULL}, DSD_PARSE_ERROR, "FREQ '851x' is not a frequency", NULL},
    };
#endif
    int rc = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        rc |= run_cli_stream_row(&rows[i]);
    }
    return rc;
}

#ifdef USE_RADIO
/* Issue #947 (D5): an IF audio input decodes the one channel its receiver is tuned to: the tuning, trunking and
   scanning options are refused with exit 1 naming the flag and pointing at the receiver, on either side of -i; its
   tuner options as controls the receiver has; --iq-capture for a WAV of the receiver's IF instead. The IF settings
   take -i ifaudio in place of --iq-replay-if, before or after it, and stay refused without either. */
static int
test_if_audio_refuses_tuning_options(void) {
    if (dsd_if_audio_backend_refusal(dsd_audio_backend_name())) {
        return 0;
    }
    static const char k_if[] = "ifaudio:851.375M:Receiver";
    static const cli_stream_row rows[] = {
        {{"-i", k_if, "-T", NULL},
         DSD_PARSE_ERROR,
         "-T: an IF audio input cannot retune; it decodes only the channel the receiver is tuned to.\n",
         NULL},
        {{"-Y", "-i", k_if, NULL}, DSD_PARSE_ERROR, "-Y: an IF audio input cannot retune", NULL},
        {{"-i", k_if, "--trunk-scan", "targets.csv", NULL}, DSD_PARSE_ERROR, "--trunk-scan: an IF audio input", NULL},
        {{"-U", "4532", "-i", k_if, NULL}, DSD_PARSE_ERROR, "-U: an IF audio input cannot retune", NULL},
        {{"-i", k_if, "--rtl-udp-control", "6020", NULL},
         DSD_PARSE_ERROR,
         "--rtl-udp-control: an IF audio input",
         NULL},
        {{"-i", k_if, "--auto-ppm", NULL},
         DSD_PARSE_ERROR,
         "--auto-ppm: an IF audio input has no tuner controls; adjust the receiver itself.\n",
         NULL},
        {{"-i", k_if, "--rtltcp-autotune", NULL}, DSD_PARSE_ERROR, "--rtltcp-autotune: an IF audio input has no", NULL},
        {{"-i", k_if, "--iq-capture", "if.iq", NULL},
         DSD_PARSE_ERROR,
         "--iq-capture: an IF audio input cannot be recorded here; record the receiver's IF output as a WAV instead "
         "(it "
         "plays back with --iq-replay FILE --iq-replay-if).\n",
         NULL},
        {{"--if-hz", "11.5k", "-i", k_if, NULL}, DSD_PARSE_CONTINUE, NULL, "ifaudio:851375000:Receiver"},
        {{"-i", k_if, "--if-spectrum", "inverted", "--if-channel", "right"}, DSD_PARSE_CONTINUE, NULL, NULL},
        {{"-i", "rtl:0:851.375M", "--if-channel", "right", NULL},
         DSD_PARSE_ERROR,
         "describe a receiver's IF output: use them with --iq-replay-if or -i ifaudio",
         NULL},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        rc |= run_cli_stream_row(&rows[i]);
    }
    /* The settings reach the options. */
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char a0[] = "dsd-neo";
    char a1[] = "--if-hz=11500";
    char a2[] = "--if-spectrum=inverted";
    char a3[] = "--if-channel=left";
    char a4[] = "-i";
    char a5[] = "ifaudio";
    char* argv[] = {a0, a1, a2, a3, a4, a5, NULL};
    int argc_effective = 0;
    int exit_rc = 0;
    char err[4096];
    const int parsed = parse_args_capture_stderr(6, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
    if (parsed != DSD_PARSE_CONTINUE || opts->real_if.if_hz != 11500U || opts->real_if.inverted != 1U
        || opts->real_if.lane != DSD_REAL_IF_SETTINGS_LANE_LEFT || opts->iq_replay_real_if != 0) {
        DSD_FPRINTF(stderr, "FAIL: the IF settings beside -i ifaudio: rc=%d if_hz=%u inverted=%u lane=%u\n%s\n", parsed,
                    (unsigned)opts->real_if.if_hz, (unsigned)opts->real_if.inverted, (unsigned)opts->real_if.lane, err);
        rc = 1;
    }
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}
#endif

#ifdef USE_RADIO
/* Issue #743 (D8, D5): an I/Q stream decodes the one channel its sending program streams, so the command line's tuning,
   trunking and scanning options are refused with exit 1 naming the flag, whichever side of -i they are written on; its
   tuner options (--auto-ppm, --rtltcp-autotune) are refused as tuner controls the sending program has; and
   --iq-capture is refused for the sending program to record. The same options beside another radio input parse.
  */
static int
test_iq_stream_refuses_tuning_options(void) {
    static const char k_udp[] = "iqudp:127.0.0.1:7356:240k:cs16";
    static const char k_cant[] =
        ": an I/Q stream cannot retune; it decodes only the channel the sending program streams.";
    static const char k_tuner[] = ": an I/Q stream has no tuner controls; adjust the radio in the sending program.";
    static const cli_stream_row rows[] = {
        {{"-i", k_udp, "-T", NULL}, DSD_PARSE_ERROR, "-T: an I/Q stream cannot retune", NULL},
        {{"-T", "-i", k_udp, NULL}, DSD_PARSE_ERROR, "-T: an I/Q stream cannot retune", NULL},
        {{"-i", k_udp, "-Y", NULL}, DSD_PARSE_ERROR, "-Y: an I/Q stream cannot retune", NULL},
        {{"-i", k_udp, "--trunk-scan", "targets.csv", NULL}, DSD_PARSE_ERROR, "--trunk-scan: an I/Q stream", NULL},
        {{"--trunk-scan", "a.csv", "--trunk-scan-off", "b.csv", "-i", k_udp},
         DSD_PARSE_ERROR,
         "--trunk-scan: an I/Q stream",
         NULL},
        {{"-U", "4532", "-i", k_udp, NULL}, DSD_PARSE_ERROR, "-U: an I/Q stream cannot retune", NULL},
        {{"-i", k_udp, "--rtl-udp-control", "6020", NULL}, DSD_PARSE_ERROR, "--rtl-udp-control: an I/Q stream", NULL},
        {{"-i", k_udp, "--auto-ppm", NULL}, DSD_PARSE_ERROR, "--auto-ppm: an I/Q stream has no tuner controls", NULL},
        {{"-i", k_udp, "--rtltcp-autotune", NULL},
         DSD_PARSE_ERROR,
         "--rtltcp-autotune: an I/Q stream has no tuner controls",
         NULL},
        {{"-i", k_udp, "--iq-capture", "stream.iq", NULL},
         DSD_PARSE_ERROR,
         "--iq-capture: an I/Q stream cannot be recorded here; record it in the sending program instead",
         NULL},
        {{"-i", "rtl:0:851.375M", "-T", "--auto-ppm", NULL}, DSD_PARSE_CONTINUE, NULL, "rtl:0:851.375M"},
        {{"-i", "rtltcp:127.0.0.1:1234:851.375M", "-U", "4532", "--rtltcp-autotune", NULL},
         DSD_PARSE_CONTINUE,
         NULL,
         NULL},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        rc |= run_cli_stream_row(&rows[i]);
    }
    /* Every refusal is the one sentence after the flag. */
    cli_stream_row whole = {{"-i", k_udp, "-T", NULL}, DSD_PARSE_ERROR, NULL, NULL};
    char want[128];
    DSD_SNPRINTF(want, sizeof want, "-T%s", k_cant);
    whole.want_err = want;
    rc |= run_cli_stream_row(&whole);
    cli_stream_row tuner = {{"-i", k_udp, "--auto-ppm", NULL}, DSD_PARSE_ERROR, NULL, NULL};
    char want_tuner[128];
    DSD_SNPRINTF(want_tuner, sizeof want_tuner, "--auto-ppm%s", k_tuner);
    tuner.want_err = want_tuner;
    rc |= run_cli_stream_row(&tuner);
    return rc;
}

#endif

/* Nonzero: the next bootstrap_with_ini() names its temporary config in DSD_NEO_CONFIG (issue #1043), unset after. */
static int g_boot_config_env_ini;
/* Non-NULL: the config bootstrap_with_ini_out() writes for its "{ini}" (issue #1043); NULL an empty one. */
static const char* g_boot_ini_override;

/* Bootstrap "dsd-neo" with the @p nargs arguments @p args, a "{ini}" among them standing for a temporary config file
   holding @p ini; returns what the bootstrap returns, and the stderr it printed in @p err. */
static int
bootstrap_with_ini(const char* ini, const char* const* args, int nargs, int* exit_rc, char* err, size_t err_size,
                   dsd_opts* opts, dsd_state* state) {
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    char cfg_path[1024] = "";
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        return -100;
    }
    if (g_boot_config_env_ini) {
        (void)dsd_test_setenv("DSD_NEO_CONFIG", cfg_path, 1);
    }
    char storage[12][1024];
    char* argv[13] = {NULL};
    int argc = 0;
    DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    for (int i = 0; i < nargs && argc < 12; i++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", strcmp(args[i], "{ini}") == 0 ? cfg_path : args[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    int argc_effective = 0;
    err[0] = '\0';
    dsd_test_capture_stderr cap;
    int boot = -101;
    if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_parse_boot") == 0) {
        boot = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, exit_rc);
        if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, err, err_size) != 0) {
            boot = -102;
        }
        (void)remove(cap.path);
    }
    (void)remove(cfg_path);
    if (g_boot_config_env_ini) {
        (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    }
    return boot;
}

/* --print-config of a bootstrap of @p ini plus the @p nargs arguments @p args (as bootstrap_with_ini() takes them):
   what it printed, read back from a file stdout points at meanwhile. Returns 0 when @p out holds it and the bootstrap
   exited 0. */

static int
print_config_with_ini(const char* ini, const char* const* args, int nargs, char* out, size_t out_size) {
    char err[4096];
    return print_config_with_ini_err(ini, args, nargs, out, out_size, err, sizeof err);
}

/* bootstrap_with_ini(), also handing back what the bootstrap printed on stdout in @p out (valid until the next
   call). */
static int
bootstrap_with_ini_out(const char* const* args, int nargs, int* exit_rc, const char** out, char* err, size_t err_size,
                       dsd_opts* opts, dsd_state* state) {
    static char printed[65536];
    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(printed, 0, sizeof printed);
    *out = printed;
    const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_boot_out");
    if (fd < 0) {
        return -103;
    }
    (void)fflush(stdout);
    const int saved = dsd_dup(DSD_STDOUT_FILENO);
    if (saved < 0 || dsd_dup2(fd, DSD_STDOUT_FILENO) < 0) {
        if (saved >= 0) {
            dsd_close(saved);
        }
        dsd_close(fd);
        (void)dsd_remove_file(path);
        return -104;
    }
    dsd_close(fd);
    int boot = bootstrap_with_ini(g_boot_ini_override != NULL ? g_boot_ini_override : "", args, nargs, exit_rc, err,
                                  err_size, opts, state);
    (void)fflush(stdout);
    (void)dsd_dup2(saved, DSD_STDOUT_FILENO);
    dsd_close(saved);
    /* Reopened and removed through the platform file API; zeroed first, so what is read ends in a NUL. */
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    if (f == NULL) {
        boot = -105;
    } else {
        const size_t got = fread(printed, 1U, sizeof printed - 1U, f);
        if (ferror(f) != 0 || got >= sizeof printed - 1U) {
            boot = -105;
        }
        (void)fclose(f);
    }
    if (dsd_remove_file(path) != 0) {
        boot = -106;
    }
    return boot;
}

/* print_config_with_ini(), also handing back what the bootstrap printed on stderr in @p err. */
static int
print_config_with_ini_err(const char* ini, const char* const* args, int nargs, char* out, size_t out_size, char* err,
                          size_t err_size) {
    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_print_config");
    if (fd < 0) {
        return -1;
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    (void)fflush(stdout);
    const int saved = dsd_dup(DSD_STDOUT_FILENO);
    if (!opts || !state || saved < 0 || dsd_dup2(fd, DSD_STDOUT_FILENO) < 0) {
        if (saved >= 0) {
            dsd_close(saved);
        }
        dsd_close(fd);
        (void)remove(path);
        free(opts);
        free(state);
        return -1;
    }
    dsd_close(fd);
    initOpts(opts);
    initState(state);
    int exit_rc = -1;
    const int boot = bootstrap_with_ini(ini, args, nargs, &exit_rc, err, err_size, opts, state);
    (void)fflush(stdout);
    (void)dsd_dup2(saved, DSD_STDOUT_FILENO);
    dsd_close(saved);
    freeState(state);
    free(opts);
    free(state);
    const int read_rc = read_file_to_buffer(path, out, out_size);
    (void)remove(path);
    if (boot != DSD_BOOTSTRAP_EXIT || exit_rc != 0) {
        DSD_FPRINTF(stderr, "--print-config: bootstrap rc=%d exit=%d\n%s\n", boot, exit_rc, err);
        return -1;
    }
    return read_rc;
}

/* --dmr-hytera-ota-key: a canary key no expected output carries. */
static const char k_ota_canary[] = "9E3779B97F4A7C15F39CC0605CEDC834";
/* Refused or replaced values beside the canary; named by what they test. */
static const char k_ota_other[] = "00112233445566778899AABBCCDDEEFF";
static const char k_ota_digits_31[] = "9E3779B97F4A7C15F39CC0605CEDC83";
static const char k_ota_digits_33[] = "9E3779B97F4A7C15F39CC0605CEDC8341";
static const char k_ota_not_hex[] = "9E3779B97F4A7C15F39CC0605CEDC83G";
static const char k_ota_dash_led[] = "-9E3779B97F4A7C15F39CC0605CEDC834";
static const uint8_t k_ota_canary_octets[16] = {0x9E, 0x37, 0x79, 0xB9, 0x7F, 0x4A, 0x7C, 0x15,
                                                0xF3, 0x9C, 0xC0, 0x60, 0x5C, 0xED, 0xC8, 0x34};

/* 1 when @p text holds the canary key in any form: whole (either case, plain or grouped by 2, 4 or 16 digits) or any
   8-digit fragment of it (either case). */
static int
ota_canary_leaked(const char* text) {
    char frag[9];
    char lower[sizeof k_ota_canary];
    for (size_t i = 0; i < sizeof k_ota_canary; i++) {
        lower[i] = (char)tolower((unsigned char)k_ota_canary[i]);
    }
    for (int c = 0; c < 2; c++) {
        const char* key = c == 0 ? k_ota_canary : lower;
        for (size_t i = 0; i + 8U <= 32U; i++) {
            DSD_MEMCPY(frag, key + i, 8U);
            frag[8] = '\0';
            if (strstr(text, frag) != NULL) {
                return 1;
            }
        }
        static const size_t groups[] = {2U, 4U, 16U};
        for (size_t g = 0; g < sizeof groups / sizeof groups[0]; g++) {
            char grouped[64];
            size_t w = 0;
            for (size_t i = 0; i < 32U; i++) {
                if (i != 0U && i % groups[g] == 0U) {
                    grouped[w++] = ' ';
                }
                grouped[w++] = key[i];
            }
            grouped[w] = '\0';
            if (strstr(text, grouped) != NULL) {
                return 1;
            }
        }
    }
    return 0;
}

static int
ota_key_is(const dsd_state* state, const uint8_t* key) {
    if (key == NULL) {
        static const uint8_t zero[16] = {0};
        return state->dmr_hytera_ota_key_present == 0U
               && memcmp(state->dmr_hytera_ota_key, zero, sizeof state->dmr_hytera_ota_key) == 0;
    }
    return state->dmr_hytera_ota_key_present == 1U
           && memcmp(state->dmr_hytera_ota_key, key, sizeof state->dmr_hytera_ota_key) == 0;
}

/* --dmr-hytera-ota-key: both forms, an optional 0x, whitespace and either case accepted, the last one given wins, an
   all-zero key is a key; a missing, short, long or non-hex value, wherever it stands, stops the start (exit 1) with a message naming the
   grammar, never the value. Nothing printed holds the key. Bootstraps run one after another on one state: one without
   the option starts with no key, and so does one after an argument-guard failure, after a failure past the key's
   installation, and after a successful one-shot exit. --print-config never shows it, with or without --show-keys. */
static int
test_dmr_hytera_ota_key_option(void) {
    static const uint8_t zero[16] = {0};
    static const char k_grouped[] = "0x9e3779b9 7f4a7c15 f39cc060 5cedc834";
    static const char k_bad_msg[] = "Invalid --dmr-hytera-ota-key value: 32 hex digits expected (optional 0x prefix)";
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    int rc = 0;
    int exit_rc = -1;
    static char err[16384];
    const char* out = "";
    char eq_form[64];
    DSD_SNPRINTF(eq_form, sizeof eq_form, "--dmr-hytera-ota-key=%s", k_ota_canary);
    char eq_dash_form[64];
    DSD_SNPRINTF(eq_dash_form, sizeof eq_dash_form, "--dmr-hytera-ota-key=%s", k_ota_dash_led);
    /* The canary twenty times over: longer than any key, shorter than an argument the test can pass. */
    char long_form[20U * 32U + 1U];
    for (size_t k = 0; k < 20U; k++) {
        DSD_MEMCPY(long_form + 32U * k, k_ota_canary, 32U);
    }
    long_form[sizeof long_form - 1U] = '\0';

    static const struct {
        const char* args[5];
        int nargs;
        int want_boot;
        const uint8_t* want_key; /* NULL: no key */
        const char* want_err;    /* a line stderr must hold, NULL for none */
        const char* tag;
    } cases[] = {
        {{"--config", "{ini}", "--dmr-hytera-ota-key", k_ota_canary},
         4,
         DSD_BOOTSTRAP_CONTINUE,
         k_ota_canary_octets,
         NULL,
         "separate value"},
        {{"--config", "{ini}"}, 2, DSD_BOOTSTRAP_CONTINUE, NULL, NULL, "a later session without it"},
        {{"--config", "{ini}", "{eq}"}, 3, DSD_BOOTSTRAP_CONTINUE, k_ota_canary_octets, NULL, "= form"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", k_grouped},
         4,
         DSD_BOOTSTRAP_CONTINUE,
         k_ota_canary_octets,
         NULL,
         "0x, lower case, grouped"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", k_ota_other, "{eq}"},
         5,
         DSD_BOOTSTRAP_CONTINUE,
         k_ota_canary_octets,
         NULL,
         "last wins"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", "9E3779B9", "{eq}"},
         5,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         k_bad_msg,
         "an invalid value before a valid one"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", "00000000000000000000000000000000"},
         4,
         DSD_BOOTSTRAP_CONTINUE,
         zero,
         NULL,
         "explicit all-zero key"},
        {{"--config", "{ini}"}, 2, DSD_BOOTSTRAP_CONTINUE, NULL, NULL, "the zero key cleared"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", k_ota_digits_31},
         4,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         k_bad_msg,
         "31 digits"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", k_ota_digits_33},
         4,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         k_bad_msg,
         "33 digits"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", k_ota_not_hex},
         4,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         k_bad_msg,
         "not hex"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key"},
         3,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         "--dmr-hytera-ota-key requires a hex key value",
         "missing value (argument guard)"},
        /* The refusals the command line's value checks also see: none prints the value or any part of it. */
        {{"--config", "{ini}", "--dmr-hytera-ota-key", ""}, 4, DSD_BOOTSTRAP_ERROR, NULL, k_bad_msg, "empty"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key="}, 3, DSD_BOOTSTRAP_ERROR, NULL, k_bad_msg, "empty, = form"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", k_ota_dash_led},
         4,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         k_bad_msg,
         "a leading '-'"},
        {{"--config", "{ini}", "{eq-dash}"}, 3, DSD_BOOTSTRAP_ERROR, NULL, k_bad_msg, "a leading '-', = form"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key",
          "9E3779B9\x01"
          "7F4A7C15F39CC0605CEDC834"},
         4,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         k_bad_msg,
         "a control character"},
        {{"--config", "{ini}",
          "--dmr-hytera-ota-key=9E3779B9\x1b"
          "7F4A7C15F39CC0605CEDC834"},
         3,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         k_bad_msg,
         "a control character, = form"},
        {{"--config", "{ini}", "--dmr-hytera-ota-key", "{long}"}, 4, DSD_BOOTSTRAP_ERROR, NULL, k_bad_msg, "over-long"},
        {{"--config", "{ini}", "{eq}", "--dmr-csi-ee72", "ZZ"},
         5,
         DSD_BOOTSTRAP_ERROR,
         NULL,
         "Invalid --dmr-csi-ee72",
         "a failure after the key was installed"},
        {{"--config", "{ini}", "{eq}", "--print-config"},
         4,
         DSD_BOOTSTRAP_EXIT,
         NULL,
         NULL,
         "a successful one-shot exit"},
    };

    /* Each refusal also with --show-keys before the option: the OTA key is never printed, whatever that says. */
    for (size_t run = 0; run < 2U * (sizeof cases / sizeof cases[0]); run++) {
        const size_t i = run / 2U;
        const int show = (int)(run % 2U);
        if (show && cases[i].want_boot != DSD_BOOTSTRAP_ERROR) {
            continue;
        }
        const char* args[6];
        int nargs = 0;
        for (int a = 0; a < cases[i].nargs; a++) {
            if (show && a == 2) {
                args[nargs++] = "--show-keys";
            }
            args[nargs++] = strcmp(cases[i].args[a], "{eq}") == 0        ? eq_form
                            : strcmp(cases[i].args[a], "{eq-dash}") == 0 ? eq_dash_form
                            : strcmp(cases[i].args[a], "{long}") == 0    ? long_form
                                                                         : cases[i].args[a];
        }
        /* A key left by the session before must never survive into this one. */
        if (run > 0U && cases[i].want_key == NULL) {
            dsd_key_set_dmr_ota(state, k_ota_canary_octets);
        }
        exit_rc = -1;
        const int boot = bootstrap_with_ini_out(args, nargs, &exit_rc, &out, err, sizeof err, opts, state);
        const int want_exit = cases[i].want_boot == DSD_BOOTSTRAP_ERROR ? 1 : 0;
        /* No value given to the option, valid or not, short or long, reaches either stream. */
        int echoed = ota_canary_leaked(err) || ota_canary_leaked(out);
        for (int a = 0; a < nargs; a++) {
            static const char k_eq[] = "--dmr-hytera-ota-key=";
            const char* value = NULL;
            if (a > 0 && strcmp(args[a - 1], "--dmr-hytera-ota-key") == 0) {
                value = args[a];
            } else if (strncmp(args[a], k_eq, sizeof k_eq - 1U) == 0) {
                value = args[a] + sizeof k_eq - 1U;
            }
            if (value != NULL && value[0] != '\0' && (strstr(err, value) != NULL || strstr(out, value) != NULL)) {
                echoed = 1;
            }
        }
        if (boot != cases[i].want_boot || (boot != DSD_BOOTSTRAP_CONTINUE && exit_rc != want_exit)
            || !ota_key_is(state, cases[i].want_key) || echoed
            || (cases[i].want_err != NULL && strstr(err, cases[i].want_err) == NULL)) {
            DSD_FPRINTF(
                stderr,
                "--dmr-hytera-ota-key, %s, show-keys %d: boot %d exit %d present %u echoed %d\n%s\n--- stdout\n%s\n",
                cases[i].tag, show, boot, exit_rc, (unsigned)state->dmr_hytera_ota_key_present, echoed, err, out);
            rc = 1;
        }
    }

    for (int show = 0; show <= 1; show++) {
        const char* const plain[] = {"--config", "{ini}", "--dmr-hytera-ota-key", k_ota_canary, "--print-config"};
        const char* const shown[] = {"--config",   "{ini}",         "--show-keys", "--dmr-hytera-ota-key",
                                     k_ota_canary, "--print-config"};
        static char printed[65536];
        if (print_config_with_ini_err("", show ? shown : plain, show ? 6 : 5, printed, sizeof printed, err, sizeof err)
                != 0
            || ota_canary_leaked(printed) || ota_canary_leaked(err) || strstr(printed, "hytera_ota") != NULL) {
            DSD_FPRINTF(stderr, "--print-config with --dmr-hytera-ota-key, show-keys %d:\n%s\n%s\n", show, printed,
                        err);
            rc = 1;
        }
    }
    freeState(state);
    rc |= !ota_key_is(state, NULL);
    free(opts);
    free(state);
    return rc;
}

/* Issue #931 (B6/B9): no credential reaches stdout or stderr. The rdio API URL notice says only that one is
   configured (a URL can carry user:password@), and --print-config leaves out rdio_api_key, rdio_api_url and the
   RadioReference app_key, whichever side of the other options it stands and with or without --show-keys, which
   reveals radio keys only. A save of the same session, to its private file, keeps all three and loads them back. */
static int
test_print_config_leaves_out_credentials(void) {
    static const char ini[] = "[recording]\n"
                              "rdio_mode = \"api\"\n"
                              "rdio_api_url = \"https://ini-user:ini-pw@ini.invalid/api\"\n"
                              "rdio_api_key = \"INI-RDIO-KEY\"\n"
                              "\n"
                              "[radioreference]\n"
                              "username = \"rruser\"\n"
                              "app_key = \"RR-APP-KEY\"\n";
    static const char k_url[] = "https://cli-user:cli-pw@cli.invalid/api";
    static const char k_key[] = "CLI-RDIO-KEY";
    static const char* const k_secrets[] = {"ini-pw", "ini.invalid", "INI-RDIO-KEY", "RR-APP-KEY",
                                            "cli-pw", "cli.invalid", "CLI-RDIO-KEY"};

    static const struct {
        const char* args[7];
        int nargs;
        int cli_url;
    } cases[] = {
        {{"--config", "{ini}", "--rdio-api-url", k_url, "--rdio-api-key", k_key, "--print-config"}, 7, 1},
        {{"--print-config", "--rdio-api-url", k_url, "--rdio-api-key", k_key, "--config", "{ini}"}, 7, 1},
        {{"--show-keys", "--config", "{ini}", "--rdio-api-url", k_url, "--print-config"}, 6, 1},
        {{"--print-config", "--rdio-api-key", k_key, "--config", "{ini}", "--show-keys"}, 6, 0},
        {{"--config", "{ini}", "--print-config"}, 3, 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static char printed[65536];
        static char err[16384];
        if (print_config_with_ini_err(ini, cases[i].args, cases[i].nargs, printed, sizeof printed, err, sizeof err)
            != 0) {
            rc = 1;
            continue;
        }
        if (strstr(printed, "rdio_mode = \"api\"\n") == NULL || strstr(printed, "username = \"rruser\"\n") == NULL
            || strstr(printed, "rdio_api_url") != NULL || strstr(printed, "rdio_api_key") != NULL
            || strstr(printed, "app_key") != NULL) {
            DSD_FPRINTF(stderr, "case %zu: --print-config keys:\n%s\n", i, printed);
            rc = 1;
        }
        for (size_t k = 0; k < sizeof k_secrets / sizeof k_secrets[0]; k++) {
            if (strstr(printed, k_secrets[k]) != NULL || strstr(err, k_secrets[k]) != NULL) {
                DSD_FPRINTF(stderr, "case %zu: \"%s\" was printed\nstdout:\n%s\nstderr:\n%s\n", i, k_secrets[k],
                            printed, err);
                rc = 1;
            }
        }
        if (cases[i].cli_url && strstr(err, "NOTICE: Rdio API URL configured\n") == NULL) {
            DSD_FPRINTF(stderr, "case %zu: no URL notice:\n%s\n", i, err);
            rc = 1;
        }
    }

    /* A [radioreference] holding only the app key prints no section at all: an empty header would say a key is set. */
    {
        static const char key_only_ini[] = "[radioreference]\napp_key = \"RR-ONLY-KEY\"\n";
        const char* const key_only_args[] = {"--config", "{ini}", "--print-config"};
        static char key_only_printed[65536];
        if (print_config_with_ini(key_only_ini, key_only_args, 3, key_only_printed, sizeof key_only_printed) != 0
            || strstr(key_only_printed, "[radioreference]") != NULL
            || strstr(key_only_printed, "RR-ONLY-KEY") != NULL) {
            DSD_FPRINTF(stderr, "--print-config with only an RR app key:\n%s\n", key_only_printed);
            rc = 1;
        }
    }

    /* The run's own save, to a private file, keeps the three and reloads them. */
    const char* const run_args[] = {"--config", "{ini}", "--rdio-api-url", k_url, "--rdio-api-key", k_key};
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    dsdneoUserConfig* snap = (dsdneoUserConfig*)calloc(1, sizeof(*snap));
    dsdneoUserConfig* loaded = (dsdneoUserConfig*)calloc(1, sizeof(*loaded));
    char save_path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(save_path, sizeof save_path, "runtime_cli_secret_save");
    if (!opts || !state || !snap || !loaded || fd < 0) {
        free(opts);
        free(state);
        free(snap);
        free(loaded);
        return 1;
    }
    (void)dsd_close(fd);
    initOpts(opts);
    initState(state);
    int exit_rc = -1;
    char err[4096];
    const int boot = bootstrap_with_ini(ini, run_args, 6, &exit_rc, err, sizeof err, opts, state);
    dsd_snapshot_opts_to_user_config(opts, state, snap);
    if (boot != DSD_BOOTSTRAP_CONTINUE || dsd_user_config_save_atomic(save_path, snap) != 0
        || dsd_user_config_load(save_path, loaded) != 0 || strcmp(loaded->rdio_api_url, k_url) != 0
        || strcmp(loaded->rdio_api_key, k_key) != 0 || strcmp(loaded->rr_app_key, "RR-APP-KEY") != 0) {
        DSD_FPRINTF(stderr, "a save did not keep the credentials: boot=%d url=%d key=%d app_key=%d\n%s\n", boot,
                    strcmp(loaded->rdio_api_url, k_url) == 0, strcmp(loaded->rdio_api_key, k_key) == 0,
                    strcmp(loaded->rr_app_key, "RR-APP-KEY") == 0, err);
        rc = 1;
    }
    (void)remove(save_path);
    freeState(state);
    free(opts);
    free(state);
    free(snap);
    free(loaded);
    return rc;
}

/* One bootstrap of @p ini plus @p args (bootstrap_with_ini()): its result, and the options it left, in @p opts. */
typedef struct {
    int boot;
    int exit_rc;
    int system_id;
    int sample_rate;
    char key[256];
    char url[1024];
    char err[4096];
} boot_values_run;

static int
boot_values(const char* ini, const char* const* args, int nargs, boot_values_run* run) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    run->exit_rc = -1;
    run->boot = bootstrap_with_ini(ini, args, nargs, &run->exit_rc, run->err, sizeof run->err, opts, state);
    run->system_id = opts->rdio_system_id;
    run->sample_rate = opts->wav_sample_rate;
    DSD_SNPRINTF(run->key, sizeof run->key, "%s", opts->rdio_api_key);
    DSD_SNPRINTF(run->url, sizeof run->url, "%s", opts->rdio_api_url);
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return 0;
}

#define KEY_REF_REFUSAL                                                                                                \
    "--key-profile-ref (argument 1): must be 1 to 63 letters, digits, '_' or '-', not starting with '-'"

/* 64 bytes: one more than a reference holds. */
#define REF_64_BYTES "SENTINEL01234567890123456789012345678901234567890123456789012345"

/* --key-profile-ref through the parser and the bootstrap (issue #1037 B4): a reference in either form is kept; one
   outside the grammar ("--print-config" taken as its value, "=-x", a space, 64 bytes, "") ends the parse with one line
   that names the option and its position, never the value, and sets nothing. Bootstrap refuses it before any config is
   loaded or any one-shot runs. */
static int
test_key_profile_ref_through_the_parser(void) {
    static const struct {
        const char* args[3];
        int nargs;
        const char* want_ref; /* NULL: refused */
    } cases[] = {
        {{"--key-profile-ref", "site-A_1"}, 2, "site-A_1"},
        {{"--key-profile-ref=site-A_1"}, 1, "site-A_1"},
        {{"--key-profile-ref", "--print-config"}, 2, NULL},
        {{"--key-profile-ref=-SENTINEL"}, 1, NULL},
        {{"--key-profile-ref", "SENTINEL ref"}, 2, NULL},
        {{"--key-profile-ref", REF_64_BYTES}, 2, NULL},
        {{"--key-profile-ref", ""}, 2, NULL},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char* argv[4] = {(char*)"dsd-neo", (char*)cases[i].args[0], (char*)cases[i].args[1], NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        char err[1024];
        const int parsed = parse_args_capture_stderr(cases[i].nargs + 1, argv, opts, state, &argc_effective, &exit_rc,
                                                     err, sizeof err);
        const int ok = cases[i].want_ref != NULL
                           ? parsed == DSD_PARSE_CONTINUE && strcmp(state->key_profile_ref, cases[i].want_ref) == 0
                           : parsed == DSD_PARSE_ERROR && exit_rc == 1 && state->key_profile_ref[0] == '\0'
                                 && strcmp(err, KEY_REF_REFUSAL "\n") == 0;
        if (!ok || strstr(err, "SENTINEL") != NULL) {
            DSD_FPRINTF(stderr, "key profile ref parse case %zu: rc=%d exit=%d ref=\"%s\" err=\"%s\"\n", i, parsed,
                        exit_rc, state->key_profile_ref, err);
            rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }
    /* Bootstrap: the one line, before the config named after it is read (its system would be 77) and before
       --print-config, the reference it swallowed, could run. */
    static const char ini[] = "[recording]\nrdio_system_id = 77\n";
    static const char* const boot_args[] = {"--key-profile-ref", "--print-config", "--config", "{ini}"};
    boot_values_run run;
    if (boot_values(ini, boot_args, 4, &run) != 0) {
        return 1;
    }
    if (run.boot != DSD_BOOTSTRAP_ERROR || run.exit_rc != 1 || run.system_id != 0
        || strcmp(run.err, KEY_REF_REFUSAL "\n") != 0) {
        DSD_FPRINTF(stderr, "key profile ref bootstrap: rc=%d exit=%d system=%d err=\"%s\"\n", run.boot, run.exit_rc,
                    run.system_id, run.err);
        rc = 1;
    }
    return rc;
}

/* Issue #931 (B10): bootstrap reads the argv as the parser does. Every long option's value is stepped over by the
   parser's arity, not only a free-value option's, so a key spelled like a bootstrap option is the key: "--print-config"
   runs the decoder, "--config" loads no config, and "--" ends no options. The options end at a "--" that is no value,
   so "--print-config" after it is an operand. --config still takes its path, and -s counts only where getopt reads it
   as an option ("--rdio-api-key -s" is a key). */
static int
test_bootstrap_steps_over_option_values(void) {
    static const char ini[] = "[recording]\nrdio_system_id = 77\n";
    int rc = 0;
    boot_values_run run;

    static const struct {
        const char* what;
        const char* args[4];
        int nargs;
        int want_boot;
        int want_system;
        const char* want_key;
    } cases[] = {
        {"key --print-config", {"--rdio-api-key", "--print-config"}, 2, DSD_BOOTSTRAP_CONTINUE, 0, "--print-config"},
        /* The key is "--config"; the path after it is a stray word, so the start is refused and loads nothing (#1037). */
        {"key --config", {"--rdio-api-key", "--config", "{ini}"}, 3, DSD_BOOTSTRAP_ERROR, 0, ""},
        /* The parser refuses a URL argument that starts with '-', and --print-config does not run (issue #931). */
        {"url --print-config", {"--rdio-api-url", "--print-config"}, 2, DSD_BOOTSTRAP_ERROR, 0, ""},
        /* Bootstrap steps over the refused value too: no config is loaded from it (the system would be 77). */
        {"url --config", {"--rdio-api-url", "--config", "{ini}"}, 3, DSD_BOOTSTRAP_ERROR, 0, ""},
        /* The reference is "--list-profiles", which no reference is (#1037 B4): refused before the config loads. */
        {"key-profile-ref --list-profiles",
         {"--key-profile-ref", "--list-profiles", "--config", "{ini}"},
         4,
         DSD_BOOTSTRAP_ERROR,
         0,
         ""},
        /* After "--" the word is an operand, refused without -r (#1037): --print-config never runs. */
        {"--no-config -- --print-config", {"--no-config", "--", "--print-config"}, 3, DSD_BOOTSTRAP_ERROR, 0, ""},
        {"--config path", {"--config", "{ini}", "--rdio-api-key", "k"}, 4, DSD_BOOTSTRAP_CONTINUE, 77, "k"},
        {"key -- then --config", {"--rdio-api-key", "--", "--config", "{ini}"}, 4, DSD_BOOTSTRAP_CONTINUE, 77, "--"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (boot_values(ini, cases[i].args, cases[i].nargs, &run) != 0) {
            return 1;
        }
        const int url_ok = strcmp(cases[i].args[0], "--rdio-api-url") != 0
                           || (run.exit_rc == 1 && strcmp(run.url, "--print-config") != 0
                               && strstr(run.err, "--rdio-api-url needs a value, but an option follows it") != NULL);
        if (run.boot != cases[i].want_boot || run.system_id != cases[i].want_system
            || strcmp(run.key, cases[i].want_key) != 0 || !url_ok) {
            DSD_FPRINTF(stderr,
                        "%s: bootstrap rc=%d exit=%d system=%d key=\"%s\" url=\"%s\" (want rc %d system %d)\n%s\n",
                        cases[i].what, run.boot, run.exit_rc, run.system_id, run.key, run.url, cases[i].want_boot,
                        cases[i].want_system, run.err);
            rc = 1;
        }
    }

    /* A bare --config, followed by another option, takes no value and loads the config DSD_NEO_CONFIG names; the
       option after it is still read as one ("--rdio-api-key k", "-s 96000"). */
    {
        char env_ini[1024] = "";
        if (test_create_temp_ini_with_contents(ini, env_ini, sizeof env_ini) != 0) {
            return 1;
        }

        static const struct {
            const char* args[4];
            int argc;
            const char* want_key;
            int want_rate;
        } bare[] = {
            {{"dsd-neo", "--config", "--rdio-api-key", "k"}, 4, "k", 48000},
            {{"dsd-neo", "--config", "-s", "96000"}, 4, "", 96000},
        };

        for (size_t i = 0; i < sizeof bare / sizeof bare[0]; i++) {
            dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
            dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
            if (!opts || !state) {
                free(opts);
                free(state);
                (void)remove(env_ini);
                return 1;
            }
            initOpts(opts);
            initState(state);
            (void)dsd_test_setenv("DSD_NEO_CONFIG", env_ini, 1);
            (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
            char storage[4][64];
            char* argv[5] = {NULL};
            for (int a = 0; a < bare[i].argc; a++) {
                DSD_SNPRINTF(storage[a], sizeof storage[a], "%s", bare[i].args[a]);
                argv[a] = storage[a];
            }
            int argc_effective = 0;
            int exit_rc = -1;
            char err[4096] = "";
            dsd_test_capture_stderr cap;
            int boot = -101;
            if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_parse_bare_config") == 0) {
                boot = dsd_runtime_bootstrap(bare[i].argc, argv, opts, state, &argc_effective, &exit_rc);
                if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, err, sizeof err) != 0) {
                    boot = -102;
                }
                (void)remove(cap.path);
            }
            (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
            if (boot != DSD_BOOTSTRAP_CONTINUE || opts->rdio_system_id != 77
                || strcmp(opts->rdio_api_key, bare[i].want_key) != 0 || opts->wav_sample_rate != bare[i].want_rate
                || strstr(err, "Loaded user config from") == NULL) {
                DSD_FPRINTF(stderr, "bare --config %s %s: rc=%d system=%d key=\"%s\" rate=%d\n%s\n", bare[i].args[2],
                            bare[i].args[3], boot, opts->rdio_system_id, opts->rdio_api_key, opts->wav_sample_rate,
                            err);
                rc = 1;
            }
            expect_parse_opened_no_output(opts);
            freeState(state);
            free(opts);
            free(state);
        }
        (void)remove(env_ini);
    }

    /* An option where --api's port belongs is refused before anything runs (issue #1037): in
       "--api --rdio-api-key --print-config --api 0" nothing is printed. */
    {
        static char api_printed[65536];
        static char api_err[4096];
        const char* const api_args[] = {"--api", "--rdio-api-key", "--print-config", "--api", "0"};
        if (print_config_with_ini_err(ini, api_args, 5, api_printed, sizeof api_printed, api_err, sizeof api_err) == 0
            || strstr(api_printed, "[recording]") != NULL
            || strstr(api_err, "--api needs a value, but an option follows it") == NULL) {
            DSD_FPRINTF(stderr, "--api --rdio-api-key --print-config --api 0 was not refused:\n%s\n%s\n", api_printed,
                        api_err);
            rc = 1;
        }
        /* ... and a port getopt never reads too: "--api -T --api 0" turns no trunking on. */
        const char* const api_t[] = {"dsd-neo", "--api", "-T", "--api", "0", NULL};
        am_cli_run cli;
        if (am_cli_parse(api_t, 0, &cli) != 0) {
            return 1;
        }
        if (cli.rc != DSD_PARSE_CONTINUE || cli.opts->trunk_enable != 0) {
            DSD_FPRINTF(stderr, "--api -T --api 0: rc=%d trunk_enable=%d\n%s\n", cli.rc, cli.opts->trunk_enable,
                        cli.err);
            rc = 1;
        }
        am_cli_free(&cli);
    }

    /* A key "--" is a value: the --print-config after it is the option, and the run prints. */
    static char printed[65536];
    const char* const dash_key[] = {"--rdio-api-key", "--", "--config", "{ini}", "--print-config"};
    if (print_config_with_ini(ini, dash_key, 5, printed, sizeof printed) != 0
        || strstr(printed, "rdio_system_id = 77\n") == NULL) {
        DSD_FPRINTF(stderr, "key -- then --print-config did not print the config:\n%s\n", printed);
        rc = 1;
    }

    /* -s, the file input's rate, counts as getopt reads it: the config's file input keeps its rate unless one is. */
    static const char file_ini[] =
        "[input]\nsource = \"file\"\nfile_path = \"capture.wav\"\nfile_sample_rate = 96000\n";

    static const struct {
        const char* what;
        const char* args[4];
        int nargs;
        int want_rate;
    } rates[] = {
        {"config rate", {"--config", "{ini}"}, 2, 96000},
        {"-s 48000", {"--config", "{ini}", "-s", "48000"}, 4, 48000},
        {"key -s", {"--config", "{ini}", "--rdio-api-key", "-s"}, 4, 96000},
    };

    for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        if (boot_values(file_ini, rates[i].args, rates[i].nargs, &run) != 0) {
            return 1;
        }
        if (run.boot != DSD_BOOTSTRAP_CONTINUE || run.sample_rate != rates[i].want_rate) {
            DSD_FPRINTF(stderr, "%s: bootstrap rc=%d rate=%d (want %d)\n%s\n", rates[i].what, run.boot, run.sample_rate,
                        rates[i].want_rate, run.err);
            rc = 1;
        }
    }

    /* Issue #1037 part 2: `-o -s` is no output any more (an -o value starting with '-' is '-' alone): refused before
       the config loads, where it was once an output device named "-s" that set no rate. */
    const char* const o_dash_s[] = {"--config", "{ini}", "-o", "-s"};
    if (boot_values(file_ini, o_dash_s, 4, &run) != 0) {
        return 1;
    }
    if (run.boot != DSD_BOOTSTRAP_ERROR || strstr(run.err, "-o: no such output") == NULL
        || strstr(run.err, "Loaded user config") != NULL) {
        DSD_FPRINTF(stderr, "-o -s: bootstrap rc=%d, want a refusal before the config loads\n%s\n", run.boot, run.err);
        rc = 1;
    }

    /* Issue #1037: compaction puts every option before -r's files, so each getopt reads the -s after a file, a
       stopping one (POSIXLY_CORRECT, MSVC, musl, bionic) as well as glibc's permuting one. */
    const char* const after_operand[] = {"--config", "{ini}", "-r", "operand.amb", "-ps48000"};
    for (int posix = 0; posix <= 1; posix++) {
        if (posix) {
            (void)dsd_test_setenv("POSIXLY_CORRECT", "1", 1);
        }
        const int boot_rc = boot_values(file_ini, after_operand, 5, &run);
        if (posix) {
            (void)dsd_test_unsetenv("POSIXLY_CORRECT");
        }
        if (boot_rc != 0 || run.boot != DSD_BOOTSTRAP_CONTINUE || run.sample_rate != 48000) {
            DSD_FPRINTF(stderr, "%s: -s after a file: bootstrap rc=%d rate=%d (want 48000)\n%s\n",
                        posix ? "POSIXLY_CORRECT" : "default getopt", run.boot, run.sample_rate, run.err);
            rc = 1;
        }
    }
    return rc;
}

/* One bootstrap of @p ini and @p args for the profile tests (issue #1043): its result, exit code, stderr, stdout, and
   the autosave it left. */
typedef struct {
    int boot;
    int exit_rc;
    int autosave;
    char err[8192];
    char out[4096];
} profile_boot_run;

static int
profile_boot(const char* ini, const char* const* args, int nargs, int env_ini, profile_boot_run* run) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    run->exit_rc = -1;
    run->err[0] = '\0';
    run->out[0] = '\0';
    g_boot_config_env_ini = env_ini;
    const char* printed = "";
    if (strcmp(ini, "") == 0) {
        run->boot =
            bootstrap_with_ini_out(args, nargs, &run->exit_rc, &printed, run->err, sizeof run->err, opts, state);
    } else {
        /* stdout is not read for these */
        run->boot = bootstrap_with_ini(ini, args, nargs, &run->exit_rc, run->err, sizeof run->err, opts, state);
    }
    g_boot_config_env_ini = 0;
    DSD_SNPRINTF(run->out, sizeof run->out, "%s", printed);
    run->autosave = state->config_autosave_enabled;
    freeState(state);
    free(opts);
    free(state);
    if (run->boot < 0) { /* the harness could not run the bootstrap (a temporary file, stdout) */
        DSD_FPRINTF(stderr, "profile_boot: the bootstrap did not run (%d)\n", run->boot);
        return 1;
    }
    return 0;
}

/* Issue #1043: --profile reads its profile from a config the command line or DSD_NEO_CONFIG loads; with none, the start
   stops before anything runs (-h, a one-shot, a notice, a decode), exit 1, value-free. */
static int
test_bootstrap_profile_needs_a_config(void) {
    static const char k_needs[] =
        "--profile (argument 1): needs a config file to read the profile from; add --config [PATH] or set "
        "DSD_NEO_CONFIG";

    static const struct {
        const char* args[6];
        int nargs;
    } refused[] = {
        {{"--profile", "p", "-h"}, 3},
        {{"--profile", "p", "--print-config"}, 3},
        {{"--profile", "p", "--no-config", "-h"}, 4},
        {{"--profile", "p", "--dump-config-template"}, 3},
        {{"--profile", "p", "--list-profiles"}, 3},
        {{"--profile", "p", "--validate-config", "{ini}"}, 4},
        {{"--profile", "p", "--validate-config", "{ini}", "--strict-config"}, 5},
        {{"--profile", "p", "-i", "-", "-o", "null"}, 6},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        profile_boot_run run;
        if (profile_boot("", refused[i].args, refused[i].nargs, 0, &run) != 0) {
            return 1;
        }
        if (run.boot != DSD_BOOTSTRAP_ERROR || run.exit_rc != 1 || strstr(run.err, k_needs) == NULL
            || strstr(run.err, "Usage") != NULL || strstr(run.err, "NOTICE") != NULL || run.out[0] != '\0') {
            DSD_FPRINTF(stderr, "no-config case %zu: boot %d exit %d\n%s\n%s\n", i, run.boot, run.exit_rc, run.err,
                        run.out);
            rc = 1;
        }
    }
    /* DSD_NEO_CONFIG loads the profile, and only one it holds */
    static const char k_ini[] = "[mode]\ndecode = \"dmr\"\n\n[profile.night]\nmode.decode = \"p25p1\"\n";
    const char* const night[] = {"--profile", "night", "-h"};
    const char* const missing[] = {"--profile", "p", "-h"};
    profile_boot_run run;
    if (profile_boot(k_ini, night, 3, 1, &run) != 0) {
        return 1;
    }
    if (strstr(run.err, "(profile: 'night')") == NULL || strstr(run.err, "needs a config") != NULL) {
        DSD_FPRINTF(stderr, "DSD_NEO_CONFIG with its profile: boot %d\n%s\n", run.boot, run.err);
        rc = 1;
    }
    if (profile_boot(k_ini, missing, 3, 1, &run) != 0) {
        return 1;
    }
    if (run.boot != DSD_BOOTSTRAP_ERROR || strstr(run.err, "Profile 'p' not found in config file") == NULL) {
        DSD_FPRINTF(stderr, "DSD_NEO_CONFIG without the profile: boot %d\n%s\n", run.boot, run.err);
        rc = 1;
    }
    return rc;
}

/* Issue #1043: with --profile, --validate-config checks the file the profile loads from, its path written as the
   config's is or left out; any other is refused before the load. */
static int
test_bootstrap_profile_validates_its_own_config(void) {
    static const char k_ini[] = "[mode]\ndecode = \"dmr\"\n\n[profile.night]\nmode.decode = \"p25p1\"\n";
    static const char k_other[] =
        "--validate-config (argument 5): with --profile it checks the config the profile loads from; leave out its "
        "path, or write it exactly as the config path is written";

    static const struct {
        const char* args[6];
        int nargs;
        int want_exit;
        const char* want;
    } cases[] = {
        {{"--config", "{ini}", "--profile", "night", "--validate-config", "other.ini"}, 6, 1, k_other},
        {{"--config", "{ini}", "--profile", "night", "--validate-config", "missing.ini"}, 6, 1, k_other},
        {{"--config", "{ini}", "--profile", "night", "--validate-config", "{ini}"}, 6, 0, ": OK"},
        {{"--config", "{ini}", "--profile", "night", "--validate-config"}, 5, 0, ": OK"},
        {{"--config", "{ini}", "--profile", "p", "--validate-config"}, 5, 1, "Profile 'p' not found in config file"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        profile_boot_run run;
        if (profile_boot(k_ini, cases[i].args, cases[i].nargs, 0, &run) != 0) {
            return 1;
        }
        const int loaded = strstr(run.err, "Loaded user config") != NULL;
        if (run.exit_rc != cases[i].want_exit || strstr(run.err, cases[i].want) == NULL
            || (cases[i].want == k_other && loaded)) {
            DSD_FPRINTF(stderr, "validate case %zu: boot %d exit %d\n%s\n", i, run.boot, run.exit_rc, run.err);
            rc = 1;
        }
    }
    return rc;
}

/* Issue #1043: a --profile whose config does not load says why, never "not found" for a file that was not read, and
   never prints a name that may be a swallowed option; a refused device name stops a validation that asks for a
   profile; a refused profile run leaves autosave off. */
static int
test_bootstrap_profile_load_failures_said(void) {
    int rc = 0;

    static const struct {
        const char* ini;
        const char* config;
        const char* want;
    } cases[] = {
        {"", "/nonexistent-dir-1043/x.ini", "not loaded: config file /nonexistent-dir-1043/x.ini does not exist"},
        {"version = 2\n[profile.p]\n", "{ini}", "has a version other than 1"},
        {"version = two\n[profile.p]\n", "{ini}", "has a version other than 1"},
        {"version = 2147483648\n[profile.p]\n", "{ini}", "has a version other than 1"},
        {"[mode]\ndecode = \"dmr\"\n", "{ini}", "not found in config file"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        for (int secret = 0; secret < 2; secret++) {
            const char* const args[] = {"--config", cases[i].config, "--profile", secret ? "--api-token=SENTINEL" : "p",
                                        "-h"};
            profile_boot_run run;
            if (profile_boot(cases[i].ini[0] ? cases[i].ini : "[mode]\n", args, 5, 0, &run) != 0) {
                return 1;
            }
            if (run.boot != DSD_BOOTSTRAP_ERROR || run.exit_rc != 1 || strstr(run.err, cases[i].want) == NULL
                || strstr(run.err, "SENTINEL") != NULL || strstr(run.err, "Usage") != NULL || run.autosave != 0
                || (i < 4 && strstr(run.err, "not found") != NULL)) {
                DSD_FPRINTF(stderr, "load failure case %zu (secret %d): boot %d exit %d autosave %d\n%s\n", i, secret,
                            run.boot, run.exit_rc, run.autosave, run.err);
                rc = 1;
            }
        }
    }
    /* A folder (the working folder): could not be opened, said once, with the profile not loaded */
    {
        const char* const args[] = {"--config", ".", "--profile", "p", "-h"};
        profile_boot_run run;
        if (profile_boot("[mode]\n", args, 5, 0, &run) != 0) {
            return 1;
        }
        static const char k_cause[] = "Config: . could not be opened (it is not a regular file)";
        const char* said = strstr(run.err, k_cause);
        if (run.boot != DSD_BOOTSTRAP_ERROR || said == NULL || strstr(said + 1, k_cause) != NULL
            || strstr(run.err, "Profile 'p' not loaded: config file . could not be read (see above)") == NULL
            || strstr(run.err, "not found") != NULL) {
            DSD_FPRINTF(stderr, "a folder as the config: boot %d\n%s\n", run.boot, run.err);
            rc = 1;
        }
    }
#if !DSD_PLATFORM_WIN_NATIVE
    /* A symbolic link to a config: the opener follows none, and says so */
    {
        char target[1024];
        if (test_create_temp_ini_with_contents("[profile.p]\nmode.decode = \"dmr\"\n", target, sizeof target) != 0) {
            return 1;
        }
        char link_path[1100];
        DSD_SNPRINTF(link_path, sizeof link_path, "%s.link.ini", target);
        if (symlink(target, link_path) == 0) {
            const char* const args[] = {"--config", link_path, "--profile", "p", "-h"};
            profile_boot_run run;
            const int harness = profile_boot("[mode]\n", args, 5, 0, &run);
            if (harness != 0 || run.boot != DSD_BOOTSTRAP_ERROR
                || strstr(run.err, "it is a symbolic link, which is not followed") == NULL) {
                DSD_FPRINTF(stderr, "a symbolic link as the config: boot %d\n%s\n", run.boot, run.err);
                rc = 1;
            }
            (void)remove(link_path);
        } else {
            rc = 1;
        }
        (void)remove(target);
    }
#endif
    /* A device name the loader refuses, in the profile asked for: a validation asking for the profile stops too */
    {
        char sink[DSD_AUDIO_DEVICE_NAME_MAX + 2];
        DSD_MEMSET(sink, 'a', sizeof sink - 1U);
        sink[sizeof sink - 1U] = '\0';
        char ini[2048];
        DSD_SNPRINTF(ini, sizeof ini, "[mode]\ndecode = \"dmr\"\n\n[profile.p]\noutput.pulse_sink = \"%s\"\n", sink);
        const char* const with_profile[] = {"--config", "{ini}", "--profile", "p", "--validate-config", "-h"};
        profile_boot_run run;
        if (profile_boot(ini, with_profile, 6, 0, &run) != 0) {
            return 1;
        }
        if (run.boot != DSD_BOOTSTRAP_ERROR || run.exit_rc != 1 || strstr(run.err, "Usage") != NULL) {
            DSD_FPRINTF(stderr, "a refused device in the profile validated: boot %d exit %d\n%s\n", run.boot,
                        run.exit_rc, run.err);
            rc = 1;
        }
    }
    /* --list-profiles shows a section name's control bytes as '?' */
    {
        const char* const args[] = {"--config", "{ini}", "--list-profiles"};
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        const char* out = NULL;
        static char err[4096];
        g_boot_ini_override = "[profile.a\x1b[2Jb]\nmode.decode = \"dmr\"\n";
        (void)bootstrap_with_ini_out(args, 3, &exit_rc, &out, err, sizeof err, opts, state);
        g_boot_ini_override = NULL;
        if (exit_rc != 0 || strstr(out, "  a?[2Jb\n") == NULL || strchr(out, '\x1b') != NULL) {
            DSD_FPRINTF(stderr, "--list-profiles of a name holding an escape: exit %d\n%s\n%s\n", exit_rc, out, err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    /* The IF keys refused after the load: a profile run's autosave is already off */
    {
        static const char k_if[] = "[input]\nsource = \"ifaudio\"\n\n[profile.p]\ninput.if_channel = \"left\"\n";
        const char* const args[] = {"--config", "{ini}", "--profile", "p"};
        profile_boot_run run;
        if (profile_boot(k_if, args, 4, 0, &run) != 0) {
            return 1;
        }
        if (run.boot != DSD_BOOTSTRAP_ERROR || run.autosave != 0) {
            DSD_FPRINTF(stderr, "IF keys refused after a profile load: boot %d autosave %d\n%s\n", run.boot,
                        run.autosave, run.err);
            rc = 1;
        }
    }
    return rc;
}

/* Write @p text to @p dir/@p name (its path in @p path). 0 on success. */
static int
write_dir_file(const char* dir, const char* name, const char* text, char* path, size_t path_size) {
    if (dsd_test_path_join(path, path_size, dir, name) != 0) {
        return -1;
    }
    FILE* fp = dsd_fopen_private(path, "wb");
    if (fp == NULL) {
        return -1;
    }
    const int ok = fputs(text, fp) >= 0;
    return (fclose(fp) == 0 && ok) ? 0 : -1;
}

/* Issue #1043: --list-profiles and --validate-config read the files the config load read, though the command line set
   a DSD_NEO_* variable their paths name since (--p25-p1-err-hold-pct sets DSD_NEO_P25P1_ERR_HOLD_PCT): the root's path
   and an include's both. The thread's expansion is back to the session's after, an early return included. */
static int
test_bootstrap_one_shots_read_the_loaded_files(void) {
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "runtime_cli_parse_drift")) {
        return 1;
    }
    (void)dsd_test_unsetenv("DSD_NEO_P25P1_ERR_HOLD_PCT");
    char a[DSD_TEST_PATH_MAX];
    char a67[DSD_TEST_PATH_MAX];
    char root[DSD_TEST_PATH_MAX];
    char base[DSD_TEST_PATH_MAX];
    char base67[DSD_TEST_PATH_MAX];
    int rc = 0;
    rc |= write_dir_file(dir, "a.ini", "[profile.p1]\nmode.decode = \"dmr\"\n", a, sizeof a);
    rc |= write_dir_file(dir, "a67.ini", "[profile.q67]\nmode.decode = \"dmr\"\n", a67, sizeof a67);
    rc |= write_dir_file(dir, "root.ini",
                         "include = \"base${DSD_NEO_P25P1_ERR_HOLD_PCT}.ini\"\n[profile.p]\nmode.decode = \"dmr\"\n",
                         root, sizeof root);
    rc |= write_dir_file(dir, "base.ini", "[mode]\ndmr_lrrp_ports = \"99999999\"\n", base, sizeof base);
    rc |= write_dir_file(dir, "base67.ini", "[mode]\ndecode = \"dmr\"\n", base67, sizeof base67);
    if (rc != 0) {
        return 1;
    }
    char spelled[DSD_TEST_PATH_MAX];
    char missing[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(spelled, sizeof spelled, dir, "a${DSD_NEO_P25P1_ERR_HOLD_PCT}.ini") != 0
        || dsd_test_path_join(missing, sizeof missing, dir, "missing.ini") != 0) {
        return 1;
    }

    static const struct {
        int which; /* 0 the list, 1 the validation, 2 a validation of a missing file */
        int want_exit;
    } cases[] = {{0, 0}, {1, 2}, {2, 1}};

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* list_args[] = {"--config", spelled,          "--profile", "p1", "--p25-p1-err-hold-pct",
                                   "67",       "--list-profiles"};
        const char* validate_args[] = {
            "--config", root, "--profile", "p", "--p25-p1-err-hold-pct", "67", "--validate-config", "--strict-config"};
        const char* missing_args[] = {"--p25-p1-err-hold-pct", "67", "--validate-config", missing};
        const char* const* args =
            cases[i].which == 0 ? list_args : (cases[i].which == 1 ? validate_args : missing_args);
        const int nargs = cases[i].which == 0 ? 7 : (cases[i].which == 1 ? 8 : 4);
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            rc = 1;
            break;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        const char* out = NULL;
        static char err[8192];
        const int boot = bootstrap_with_ini_out(args, nargs, &exit_rc, &out, err, sizeof err, opts, state);
        const int left_on = dsd_config_expand_set_session_free(0);
        int ok = boot >= 0 && exit_rc == cases[i].want_exit && left_on == 0;
        if (ok && cases[i].which == 0) {
            char want[DSD_TEST_PATH_MAX + 32];
            DSD_SNPRINTF(want, sizeof want, "Profiles in %s:", a);
            ok = strstr(out, want) != NULL && strstr(out, "  p1\n") != NULL && strstr(out, "q67") == NULL;
        } else if (ok && cases[i].which == 1) {
            ok = strstr(err, "dmr_lrrp_ports") != NULL; /* base.ini's warning: the include the load read */
        }
        if (!ok) {
            DSD_FPRINTF(stderr,
                        "one-shot %zu after the command line set the variable: boot %d exit %d left on %d\n%s\n%s\n", i,
                        boot, exit_rc, left_on, out != NULL ? out : "", err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    }
    (void)dsd_test_unsetenv("DSD_NEO_P25P1_ERR_HOLD_PCT");
    static const char* const names[] = {"a.ini", "a67.ini", "root.ini", "base.ini", "base67.ini", NULL};
    rc |= dsd_test_remove_temp_dir(dir, names) == 0 ? 0 : 1;
    return rc;
}

/* Issue #1043: --list-profiles says how many profile sections it left out for want of room (40 profiles: 32 listed,
   "8 more"), exit 0; --validate-config of 67 profiles fails, exit 1, never OK with three left unchecked. */
static int
test_bootstrap_profile_lists_say_what_they_leave_out(void) {
    static char forty[2048];
    static char sixty_seven[4096];
    size_t used = 0;
    for (int i = 1; i <= 40; i++) {
        used += (size_t)DSD_SNPRINTF(forty + used, sizeof forty - used, "[profile.p%02d]\n", i);
    }
    static char longest[4096]; /* 32 names of 55 bytes: all listed, nothing said to be left out */
    used = 0;
    for (int i = 1; i <= 32; i++) {
        used += (size_t)DSD_SNPRINTF(longest + used, sizeof longest - used, "[profile.%02d%s]\n", i,
                                     "nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn");
    }
    used = 0;
    for (int i = 1; i <= 67; i++) {
        used += (size_t)DSD_SNPRINTF(sixty_seven + used, sizeof sixty_seven - used, "[profile.p%02d]\n", i);
    }

    static const struct {
        const char* ini;
        const char* args[3];
        int nargs;
        int want_exit;
        const char* want_out;
        const char* want_err;
    } cases[] = {
        {forty,
         {"--config", "{ini}", "--list-profiles"},
         3,
         0,
         "  p32\n  (8 more not shown: this list holds 32 at most)\n",
         ""},
        {sixty_seven,
         {"--validate-config", "{ini}", "--strict-config"},
         3,
         1,
         "",
         "3 profile sections not checked: validation checks at most 64 profiles"},
        {longest,
         {"--config", "{ini}", "--list-profiles"},
         3,
         0,
         "  32nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn\n",
         ""},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        const char* out = NULL;
        static char err[8192];
        g_boot_ini_override = cases[i].ini;
        const int boot =
            bootstrap_with_ini_out(cases[i].args, cases[i].nargs, &exit_rc, &out, err, sizeof err, opts, state);
        g_boot_ini_override = NULL;
        if (boot < 0 || exit_rc != cases[i].want_exit || strstr(out, cases[i].want_out) == NULL
            || strstr(err, cases[i].want_err) == NULL || strstr(out, "\n  p33\n") != NULL || strstr(err, ": OK") != NULL
            || (cases[i].ini == longest && strstr(out, "more not shown") != NULL)) {
            DSD_FPRINTF(stderr, "profile list case %zu: boot %d exit %d\n%s\n%s\n", i, boot, exit_rc, out, err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
}

/* Issue #931 (gate r3fix): a config that cannot be read is said to be unreadable, once by the loader with its path,
   and bootstrap does not call it a missing profile. Linux's /proc/self/mem opens and fails its first read (EIO). */
static int
test_bootstrap_config_read_error_reported(void) {
#if defined(__linux__)
    static const struct {
        const char* args[4];
        int nargs;
        int want_boot;
        const char* want;
    } cases[] = {
        {{"--config", "/proc/self/mem", "--profile", "p"},
         4,
         DSD_BOOTSTRAP_ERROR,
         "Profile 'p' not loaded: the config could not be read (see above)"},
        {{"--config", "/proc/self/mem"}, 2, DSD_BOOTSTRAP_CONTINUE, "Config not loaded: a read error (see above)"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        static char err[8192];
        const int boot = bootstrap_with_ini("", cases[i].args, cases[i].nargs, &exit_rc, err, sizeof err, opts, state);
        if (boot != cases[i].want_boot || strstr(err, cases[i].want) == NULL
            || strstr(err, "a read error in /proc/self/mem") == NULL || strstr(err, "not found") != NULL) {
            DSD_FPRINTF(stderr, "case %zu: bootstrap rc=%d\n%s\n", i, boot, err);
            rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
#else
    return 0;
#endif
}

/* Issue #947: --print-config checks the IF audio input the start would run before it exports it: an if_freq that is no
   frequency, an IF the sound card's 48 kHz cannot convert, and a file_path that names an input fail it with exit 1,
   printing nothing; a -i on the
   command line runs instead, and the export goes on. A rejected IF word is not quoted in the log (it may hold anything
   pasted there): the log names the values it takes. */
static int
test_print_config_checks_the_if_input(void) {
    static const char* const k_print[] = {"--config", "{ini}", "--print-config"};
    static const char* const k_print_override[] = {"--config", "{ini}", "-i", "capture.wav", "--print-config"};

    static const struct {
        const char* ini;
        const char* why;
    } refused[] = {
        {"[input]\nsource = \"ifaudio\"\nif_freq = \"oops\"\n", "Invalid IF audio input: [input] if_freq"},
        {"[input]\nsource = \"ifaudio\"\nif_hz = 23000\n", "IF audio: an IF of 23000 Hz"},
        /* A file input whose file_path names another input: the snapshot would export it as that input. */
        {"[input]\nsource = \"file\"\nfile_path = \"ifaudio:851M\"\n", "Invalid file input: [input] file_path"},
    };

    int rc = 0;
    static char err[8192];
    static char out[8192];
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        const int boot = bootstrap_with_ini(refused[i].ini, k_print, 3, &exit_rc, err, sizeof err, opts, state);
        if (boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || strstr(err, refused[i].why) == NULL
            || strstr(err, "oops") != NULL) {
            DSD_FPRINTF(stderr, "FAIL: --print-config IF case %zu: boot=%d exit=%d\n%.400s\n", i, boot, exit_rc, err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    if (print_config_with_ini_err(refused[0].ini, k_print_override, 5, out, sizeof out, err, sizeof err) < 0) {
        DSD_FPRINTF(stderr, "FAIL: --print-config with -i over a refused IF config did not export\n");
        rc = 1;
    }
    if (print_config_with_ini_err("[input]\nsource = \"ifaudio\"\nif_spectrum = \"PASTED-SECRET\"\n", k_print, 3, out,
                                  sizeof out, err, sizeof err)
            < 0
        || strstr(err, "PASTED-SECRET") != NULL
        || strstr(err, "invalid if_spectrum; expected upright or inverted") == NULL) {
        DSD_FPRINTF(stderr, "FAIL: a rejected if_spectrum was quoted, or not named:\n%.400s\n", err);
        rc = 1;
    }
    return rc;
}

/* Issue #947: an IF audio input the config alone selects is judged at the start: an if_freq that is no frequency stops
   it (never the input before, nor one with no FREQ), and so does a build that cannot run the input (no radio pipeline,
   or an audio backend that cannot open a sound card input exactly); the command line's own -i overrides the config's
   [input], refused or not. An IF key in an [input] that does not name source = "ifaudio" itself refuses the config at
   load, -i or not. */
static int
test_bootstrap_config_if_audio_refusals(void) {
#ifdef USE_RADIO
    const int build_runs = dsd_if_audio_backend_refusal(dsd_audio_backend_name()) == NULL;
#else
    const int build_runs = 0;
#endif
    static const char* const k_alone[] = {"--config", "{ini}"};
    static const char* const k_override[] = {"--config", "{ini}", "-i", "capture.wav"};
    static const char* const k_profile[] = {"--config", "{ini}", "--profile", "p"};

    const struct {
        const char* ini;
        const char* const* args;
        int nargs;
        int refused;
        const char* why;
    } cases[] = {
        {"[input]\nsource = \"ifaudio\"\nif_freq = \"oops\"\n", k_alone, 2, 1,
         "Invalid IF audio input: [input] if_freq"},
        {"[input]\nsource = \"ifaudio\"\nif_freq = \"oops\"\n", k_override, 4, 0, NULL},
        {"[input]\nsource = \"ifaudio\"\nif_device = \"Receiver\"\n", k_alone, 2, !build_runs,
         "[input] source = \"ifaudio\": "},
        /* An IF key in a section that does not name source = "ifaudio" itself is refused at load, whatever the command
           line names: beside another source, alone, and in a profile over an ifaudio root (the profile names the
           source again). A profile that names it again, or another source, loads. */
        {"[input]\nsource = \"pulse\"\nif_channel = \"left\"\n", k_alone, 2, 1,
         "its [input] names if_channel, which needs source = \"ifaudio\""},
        {"[input]\nif_hz = 11000\n", k_override, 4, 1, "its [input] names if_hz, which needs source = \"ifaudio\""},
        {"[input]\nsource = \"ifaudio\"\n[profile.p]\ninput.if_channel = \"left\"\n", k_profile, 4, 1,
         "its [input] names if_channel, which needs source = \"ifaudio\""},
        {"[input]\nsource = \"ifaudio\"\n[profile.p]\ninput.source = \"ifaudio\"\ninput.if_channel = \"left\"\n",
         k_profile, 4, !build_runs, "ifaudio"},
        {"[input]\nsource = \"ifaudio\"\nif_channel = \"left\"\n[profile.p]\ninput.source = \"pulse\"\n", k_profile, 4,
         0, NULL},
        /* Settings its open would refuse, refused before the input opens: an IF the sound card's 48 kHz
           cannot convert, and the filtered 16 kHz NFM default past a 6 kHz IF's 10 kHz band. Below a 20 kHz DSP rate
           the NFM default is the open's to judge. */
        {"[input]\nsource = \"ifaudio\"\nif_hz = 23000\n", k_alone, 2, 1,
         build_runs ? "IF audio: an IF of 23000 Hz" : "ifaudio"},
        {"[input]\nsource = \"ifaudio\"\nif_hz = 6000\n[mode]\ndecode = \"analog\"\n", k_alone, 2, 1,
         build_runs ? "the NFM monitor's default 16000 Hz is wider than" : "ifaudio"},
        {"[input]\nsource = \"ifaudio\"\nif_hz = 6000\nrtl_bw_khz = 12\n[mode]\ndecode = \"analog\"\n", k_alone, 2,
         !build_runs, "ifaudio"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        static char err[8192];
        const int boot =
            bootstrap_with_ini(cases[i].ini, cases[i].args, cases[i].nargs, &exit_rc, err, sizeof err, opts, state);
        const int refused = boot == DSD_BOOTSTRAP_ERROR && exit_rc == 1;
        if (refused != cases[i].refused || (cases[i].refused && strstr(err, cases[i].why) == NULL)
            || (!cases[i].refused && boot != DSD_BOOTSTRAP_CONTINUE)) {
            DSD_FPRINTF(stderr, "FAIL: config IF audio case %zu: boot=%d exit=%d\n%.400s\n", i, boot, exit_rc, err);
            rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
}

/* Issue #947: a start from a config whose pulse_source or pulse_sink the loader refuses stops, saying why, exit status
   1: a name longer than 511 bytes, a line too long for the loader or holding a NUL byte whose first word is the key,
   and a profile's overlay of one. The bootstrap fails before the engine runs, so no device opens (main() returns
   with the bootstrap's status), autosave is off, and the file is left byte for byte as it was. Such a config loaded
   with the name dropped, or marked refused for the engine to refuse, and a config naming no device opened the default
   one in its place. */
static int
test_bootstrap_refused_device_name_stops_the_start(void) {
    static char name[DSD_AUDIO_DEVICE_NAME_MAX + 2];
    DSD_MEMSET(name, 'n', DSD_AUDIO_DEVICE_NAME_MAX + 1);
    name[DSD_AUDIO_DEVICE_NAME_MAX + 1] = '\0';
    static char ini[16384];
    static char back[16384];
    static char err[8192];
    int rc = 0;
    for (int form = 0; form < 7; form++) {
        const char* profile = form == 5 ? "p" : NULL;
        size_t len = 0U;
        switch (form) {
            case 0:
                len =
                    (size_t)DSD_SNPRINTF(ini, sizeof ini, "[input]\nsource = \"pulse\"\npulse_source = \"%s\"\n", name);
                break;
            case 1: len = (size_t)DSD_SNPRINTF(ini, sizeof ini, "[output]\npulse_sink = \"%s\"\n", name); break;
            case 2:
                len = (size_t)DSD_SNPRINTF(ini, sizeof ini, "[input]\npulse_source%9000s= \"Receiver\"\n", "");
                break;
            case 3:
                len = (size_t)DSD_SNPRINTF(ini, sizeof ini, "[output]\npulse_sink = \"Speaker#x\"\n");
                ini[len - 4] = '\0'; /* "Speaker" NUL "x": the line holds a NUL byte */
                break;
            case 4:
                len = (size_t)DSD_SNPRINTF(ini, sizeof ini, "[output]\n  PULSE_OUTPUT = \"%s%s\"\n", name, name);
                break;
            case 6:
                len =
                    (size_t)DSD_SNPRINTF(ini, sizeof ini, "[input]\nsource = \"ifaudio\"\nif_device = \"%s\"\n", name);
                break;
            default:
                len = (size_t)DSD_SNPRINTF(ini, sizeof ini,
                                           "[input]\nsource = \"pulse\"\n\n[profile.p]\n"
                                           "input.pulse_source = \"%s\"\n",
                                           name);
                break;
        }
        char cfg_path[1024] = "";
        if (test_create_temp_ini_with_contents("", cfg_path, sizeof cfg_path) != 0) {
            return 1;
        }
        FILE* fp = dsd_fopen_private(cfg_path, "wb");
        if (!fp || fwrite(ini, 1, len, fp) != len) {
            if (fp) {
                fclose(fp);
            }
            (void)remove(cfg_path);
            return 1;
        }
        fclose(fp);
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            (void)remove(cfg_path);
            return 1;
        }
        initOpts(opts);
        initState(state);
        (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
        (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
        char arg0[] = "dsd-neo";
        char opt_config[] = "--config";
        char opt_profile[] = "--profile";
        char profile_name[] = "p";
        char* argv[] = {arg0, opt_config, cfg_path, opt_profile, profile_name, NULL};
        const int argc = profile ? 5 : 3;
        int argc_effective = 0;
        int exit_rc = -1;
        int boot = -101;
        dsd_test_capture_stderr cap;
        err[0] = '\0';
        if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_refused_device") == 0) {
            boot = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &exit_rc);
            if (dsd_test_capture_stderr_end(&cap) != 0 || read_file_to_buffer(cap.path, err, sizeof err) != 0) {
                boot = -102;
            }
            (void)remove(cap.path);
        }
        size_t back_len = 0U;
        FILE* in = dsd_fopen_existing_regular_file(cfg_path, "rb");
        if (in) {
            back_len = fread(back, 1, sizeof back, in);
            fclose(in);
        }
        const int untouched = in != NULL && back_len == len && memcmp(back, ini, len) == 0;
        if (boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1
            || strstr(err, "not loaded: it names an audio device (pulse_source, pulse_sink or if_device)") == NULL
            || strstr(err, "the config is refused whole") == NULL || state->config_autosave_enabled != 0
            || !untouched) {
            DSD_FPRINTF(stderr, "refused device form %d: bootstrap rc=%d exit=%d autosave=%d untouched=%d\n%.400s\n",
                        form, boot, exit_rc, state->config_autosave_enabled, untouched, err);
            rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
        (void)remove(cfg_path);
    }
    return rc;
}

/* Issue #888: the command line's --rdio-unknown-talkgroup wins over the config's, 0 included, which turns a config's
   positive value off for the run; the config saved from that run leaves the key out. --print-config shows a positive
   value and omits an effective 0. -h lists the option. */
static int
test_bootstrap_rdio_unknown_talkgroup_cli_over_ini(void) {
    static const char ini[] = "[recording]\nrdio_unknown_talkgroup = 4242\n";

    static const struct {
        const char* args[4];
        int nargs;
        int want;
    } cases[] = {
        {{"--config", "{ini}"}, 2, 4242},
        {{"--config", "{ini}", "--rdio-unknown-talkgroup", "0"}, 4, 0},
        {{"--config", "{ini}", "--rdio-unknown-talkgroup", "77"}, 4, 77},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        dsdneoUserConfig* snap = (dsdneoUserConfig*)calloc(1, sizeof(*snap));
        if (!opts || !state || !snap) {
            free(opts);
            free(state);
            free(snap);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        char err[4096];
        const int boot = bootstrap_with_ini(ini, cases[i].args, cases[i].nargs, &exit_rc, err, sizeof err, opts, state);
        dsd_snapshot_opts_to_user_config(opts, state, snap);
        if (boot != DSD_BOOTSTRAP_CONTINUE || opts->rdio_unknown_talkgroup != cases[i].want
            || snap->rdio_unknown_talkgroup != cases[i].want) {
            DSD_FPRINTF(stderr, "case %zu: bootstrap rc=%d exit=%d talkgroup=%d saved=%d (want %d)\n%s\n", i, boot,
                        exit_rc, opts->rdio_unknown_talkgroup, snap->rdio_unknown_talkgroup, cases[i].want, err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
        free(snap);

        static char printed[65536];
        const char* print_args[5];
        for (int a = 0; a < cases[i].nargs; a++) {
            print_args[a] = cases[i].args[a];
        }
        print_args[cases[i].nargs] = "--print-config";
        if (print_config_with_ini(ini, print_args, cases[i].nargs + 1, printed, sizeof printed) != 0) {
            rc = 1;
            continue;
        }
        char want_line[64];
        DSD_SNPRINTF(want_line, sizeof want_line, "rdio_unknown_talkgroup = %d\n", cases[i].want);
        const int shown = strstr(printed, "rdio_unknown_talkgroup") != NULL;
        if (cases[i].want > 0 ? strstr(printed, want_line) == NULL : shown) {
            DSD_FPRINTF(stderr, "case %zu: --print-config %s rdio_unknown_talkgroup (want %d):\n%s\n", i,
                        shown ? "shows" : "omits", cases[i].want, printed);
            rc = 1;
        }
    }

    static char help[65536];
    if (help_text(help, sizeof help) != 0
        || strstr(help, "--rdio-unknown-talkgroup <N>  rdio-scanner talkgroup for digital calls with no talkgroup and "
                        "no known frequency\n"
                        "                 (audio input, or an SDRTrunk .mbe call played with -r; 0 to 2147483647, 0 = "
                        "not\n")
               == NULL) {
        DSD_FPRINTF(stderr, "-h does not list --rdio-unknown-talkgroup\n");
        rc = 1;
    }
    return rc;
}

/* Issue #931: --rdio-system-by-frequency turns the per-frequency system on and --no-rdio-system-by-frequency turns it
   off, the last one given winning, over the config's rdio_system_by_frequency either way; the config saved from that
   run, and --print-config, write the key only when it is on. -h lists both. */
static int
test_bootstrap_rdio_system_by_frequency_cli_over_ini(void) {
    static const char ini_on[] = "[recording]\nrdio_system_by_frequency = true\n";
    static const char ini_off[] = "[recording]\nrdio_mode = \"dirwatch\"\n";

    static const struct {
        const char* ini;
        const char* args[4];
        int nargs;
        int want;
    } cases[] = {
        {ini_off, {"--config", "{ini}"}, 2, 0},
        {ini_on, {"--config", "{ini}"}, 2, 1},
        {ini_on, {"--config", "{ini}", "--no-rdio-system-by-frequency"}, 3, 0},
        {ini_off, {"--config", "{ini}", "--rdio-system-by-frequency"}, 3, 1},
        {ini_off, {"--config", "{ini}", "--rdio-system-by-frequency", "--no-rdio-system-by-frequency"}, 4, 0},
        {ini_on, {"--config", "{ini}", "--no-rdio-system-by-frequency", "--rdio-system-by-frequency"}, 4, 1},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        dsdneoUserConfig* snap = (dsdneoUserConfig*)calloc(1, sizeof(*snap));
        if (!opts || !state || !snap) {
            free(opts);
            free(state);
            free(snap);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        char err[4096];
        const int boot =
            bootstrap_with_ini(cases[i].ini, cases[i].args, cases[i].nargs, &exit_rc, err, sizeof err, opts, state);
        dsd_snapshot_opts_to_user_config(opts, state, snap);
        if (boot != DSD_BOOTSTRAP_CONTINUE || opts->rdio_system_by_frequency != cases[i].want
            || snap->rdio_system_by_frequency != cases[i].want) {
            DSD_FPRINTF(stderr, "case %zu: bootstrap rc=%d exit=%d by_frequency=%d saved=%d (want %d)\n%s\n", i, boot,
                        exit_rc, opts->rdio_system_by_frequency, snap->rdio_system_by_frequency, cases[i].want, err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
        free(snap);

        static char printed[65536];
        const char* print_args[5];
        for (int a = 0; a < cases[i].nargs; a++) {
            print_args[a] = cases[i].args[a];
        }
        print_args[cases[i].nargs] = "--print-config";
        if (print_config_with_ini(cases[i].ini, print_args, cases[i].nargs + 1, printed, sizeof printed) != 0) {
            rc = 1;
            continue;
        }
        const int shown = strstr(printed, "rdio_system_by_frequency") != NULL;
        if (cases[i].want ? strstr(printed, "rdio_system_by_frequency = true\n") == NULL : shown) {
            DSD_FPRINTF(stderr, "case %zu: --print-config %s rdio_system_by_frequency (want %d):\n%s\n", i,
                        shown ? "shows" : "omits", cases[i].want, printed);
            rc = 1;
        }
    }

    static char help[65536];
    if (help_text(help, sizeof help) != 0
        || strstr(help, "--rdio-system-by-frequency  Export each call with a known frequency to the rdio-scanner "
                        "system\n")
               == NULL
        || strstr(help, "--no-rdio-system-by-frequency  Turn --rdio-system-by-frequency off (the default)\n") == NULL) {
        DSD_FPRINTF(stderr, "-h does not list --rdio-system-by-frequency and --no-rdio-system-by-frequency\n");
        rc = 1;
    }
    return rc;
}

#ifdef USE_RADIO
/* Issue #743 (D8): a config that runs an I/Q stream with [trunking] enabled, [trunking] scanner or [trunk_scan] enabled
   is refused at startup with exit 1, naming the key and the fix, before anything opens: the bootstrap returns before
   the engine runs. The config's keys count as it wrote them, whether the stream is the config's own input or the
   command line's -i, whose trunking override and trunk-scan drop would otherwise clear them for the session. A stream
   config without them starts. */
static int
test_bootstrap_refuses_config_tuning_on_iq_stream(void) {
    static const char k_stream[] = "[input]\n"
                                   "source = \"iqtcp\"\n"
                                   "iq_host = \"127.0.0.1\"\n"
                                   "iq_port = 1234\n"
                                   "iq_rate = \"240k\"\n"
                                   "iq_format = \"cs16\"\n";
    static const char* const k_alone[] = {"{ini}"};
    static const char* const k_cli_stream[] = {"--config", "{ini}", "-i", "iqudp:127.0.0.1:7356:240k:cs16"};
    static const char* const k_cli_if[] = {"--config", "{ini}", "-i", "ifaudio::Receiver"};

    static const char k_rtl[] = "[input]\n"
                                "source = \"rtl\"\n"
                                "rtl_freq = \"851.0125M\"\n";

    static const struct {
        const char* sections;
        const char* const* args;
        int nargs;
        const char* want_key; /* NULL: the start goes on */
        const char* input;    /* the config's [input]; NULL for the stream */
    } cases[] = {
        {"[trunking]\nenabled = true\n", k_alone, 1, "[trunking] enabled", NULL},
        {"[trunking]\nscanner = true\n", k_alone, 1, "[trunking] scanner", NULL},
        {"[trunk_scan]\nenabled = true\ntargets_csv = \"targets.csv\"\n", k_alone, 1, "[trunk_scan] enabled", NULL},
        {"[trunking]\nscanner = true\n", k_cli_stream, 4, "[trunking] scanner", NULL},
        {"[trunking]\nenabled = true\n", k_cli_stream, 4, "[trunking] enabled", NULL},
        {"[trunk_scan]\nenabled = true\ntargets_csv = \"targets.csv\"\n", k_cli_stream, 4, "[trunk_scan] enabled",
         NULL},
        {"[mode]\ndecode = \"dmr\"\n", k_alone, 1, NULL, NULL},
        /* A config of an RTL-SDR with trunking on: refused with a stream on the command line, started without one. */
        {"[trunking]\nenabled = true\n", k_cli_stream, 4, "[trunking] enabled", k_rtl},
        {"[trunking]\nenabled = true\n", k_alone, 1, NULL, k_rtl},
        /* An IF audio input on the command line beside a config's trunking (issue #947): its own words. */
        {"[trunking]\nenabled = true\n", k_cli_if, 4, "[trunking] enabled", k_rtl},
        {"[trunk_scan]\nenabled = true\ntargets_csv = \"targets.csv\"\n", k_cli_if, 4, "[trunk_scan] enabled", k_rtl},
    };

    /* A build whose audio backend cannot open a sound card refuses -i ifaudio as it is read, before any config is
       looked at (test_if_audio_spec_on_the_command_line() covers that): its cases do not apply there. */
    const int if_audio_opens = dsd_if_audio_backend_refusal(dsd_audio_backend_name()) == NULL;
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (cases[i].args == k_cli_if && !if_audio_opens) {
            continue;
        }
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char ini[1024];
        DSD_SNPRINTF(ini, sizeof ini, "%s\n%s", cases[i].input ? cases[i].input : k_stream, cases[i].sections);
        int exit_rc = -1;
        char err[4096];
        const int boot = bootstrap_with_ini(ini, cases[i].args, cases[i].nargs, &exit_rc, err, sizeof err, opts, state);
        int fail = 0;
        if (cases[i].want_key != NULL) {
            char want[160];
            DSD_SNPRINTF(want, sizeof want, "%s: %s cannot retune; it decodes only %s.", cases[i].want_key,
                         cases[i].args == k_cli_if ? "an IF audio input" : "an I/Q stream",
                         cases[i].args == k_cli_if ? "the channel the receiver is tuned to"
                                                   : "the channel the sending program streams");
            fail =
                boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || strstr(err, want) == NULL
                || strstr(err,
                          "or start without that file (no --config, no .ini file argument, and DSD_NEO_CONFIG unset)")
                       == NULL;
        } else {
            fail = boot != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0;
        }
        if (fail) {
            DSD_FPRINTF(stderr, "FAIL: stream config case %zu: boot=%d exit=%d stderr:\n%s\n", i, boot, exit_rc, err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
}

/* Whether @p text holds @p line (ending in a newline) as one whole line of its own. */
static int
text_has_line(const char* text, const char* line) {
    const size_t len = strlen(line);
    for (const char* at = strstr(text, line); at != NULL; at = strstr(at + 1, line)) {
        if ((at == text || at[-1] == '\n') && len > 0U && line[len - 1U] == '\n') {
            return 1;
        }
    }
    return 0;
}

/* Issue #947: the command line's and the startup's refusals beside a fixed live stream are now written through its
   words (dsd_fixed_stream_words_of()); for the I/Q stream each is the whole line it printed before, byte for byte. */
static int
test_fixed_stream_refusals_keep_the_iq_stream_wording(void) {
    static const char k_udp[] = "iqudp:127.0.0.1:7356:240k:cs16";

    static const struct {
        const char* args[4];
        const char* line;
    } rows[] = {
        {{"-i", k_udp, "-Y", NULL},
         "-Y: an I/Q stream cannot retune; it decodes only the channel the sending program streams.\n"},
        {{"-i", k_udp, "--rtltcp-autotune", NULL},
         "--rtltcp-autotune: an I/Q stream has no tuner controls; adjust the radio in the sending program.\n"},
        {{"-i", k_udp, "--iq-capture", "stream.iq"},
         "--iq-capture: an I/Q stream cannot be recorded here; record it in the sending program instead (an SDR++ "
         "baseband WAV plays back with --iq-replay).\n"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char storage[5][128];
        char* argv[6] = {NULL};
        int argc = 0;
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
        argv[argc] = storage[argc];
        argc++;
        for (size_t a = 0; a < 4 && rows[i].args[a] != NULL; a++) {
            DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", rows[i].args[a]);
            argv[argc] = storage[argc];
            argc++;
        }
        int argc_effective = 0;
        int exit_rc = 0;
        char err[4096] = "";
        const int parsed =
            parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
        if (parsed != DSD_PARSE_ERROR || exit_rc != 1 || !text_has_line(err, rows[i].line)) {
            DSD_FPRINTF(stderr, "FAIL: fixed stream CLI wording %zu: rc=%d exit=%d stderr:\n%s\n", i, parsed, exit_rc,
                        err);
            rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }

    static const char k_stream[] = "[input]\n"
                                   "source = \"iqtcp\"\n"
                                   "iq_host = \"127.0.0.1\"\n"
                                   "iq_port = 1234\n"
                                   "iq_rate = \"240k\"\n"
                                   "iq_format = \"cs16\"\n"
                                   "\n"
                                   "[trunking]\n"
                                   "scanner = true\n";
    static const char* const k_alone[] = {"{ini}"};
    static const char k_want[] = "[trunking] scanner: an I/Q stream cannot retune; it decodes only the channel the "
                                 "sending program streams. Turn [trunking] scanner off in the config file, or start "
                                 "without that file (no --config, no .ini file argument, and DSD_NEO_CONFIG unset).\n";
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    int exit_rc = -1;
    char err[4096] = "";
    const int boot = bootstrap_with_ini(k_stream, k_alone, 1, &exit_rc, err, sizeof err, opts, state);
    if (boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || !text_has_line(err, k_want)) {
        DSD_FPRINTF(stderr, "FAIL: fixed stream bootstrap wording: boot=%d exit=%d stderr:\n%s\n", boot, exit_rc, err);
        rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* Parse "dsd-neo" with @p args (NULL-terminated, at most 6), after setting the input and its file rate the way a loaded
   config stages them (@p staged_dev with @p staged_rate_hz; NULL for none); the symbol timing it leaves in @p sps and
   @p center. Returns the parse result. */
static int
parse_timing_after_staged_rate(const char* const* args, const char* staged_dev, int staged_rate_hz, int* sps,
                               int* center) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    if (staged_dev != NULL) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", staged_dev);
        dsd_opts_apply_input_sample_rate(opts, staged_rate_hz);
        opts->staged_file_sample_rate = staged_rate_hz;
    }
    char storage[7][128];
    char* argv[8] = {NULL};
    int argc = 0;
    DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    for (size_t a = 0; a < 6 && args[a] != NULL; a++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[a]);
        argv[argc] = storage[argc];
        argc++;
    }
    int argc_effective = 0;
    int exit_rc = 0;
    char err[8192] = "";
    const int rc = parse_args_capture_stderr(argc, argv, opts, state, &argc_effective, &exit_rc, err, sizeof err);
    *sps = state->samplesPerSymbol;
    *center = state->symbolCenter;
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* Issue #947 (D5, scheme recognition): a fixed live stream (an I/Q stream, or an IF audio input) is a radio input,
   whose decoders time from the demodulator's rate, so a timing preset on one never follows a PCM file rate: a staged config file rate (96 kHz) the -i keeps does
   not rescale DMR's timing, which stays what the same stream and preset give at no file rate. */
static int
test_fixed_stream_timing_ignores_the_file_rate(void) {
    static const char k_tcp[] = "iqtcp:127.0.0.1:1234:240k:cs16";
    static const char* const k_plain[] = {"-i", k_tcp, "-fs", NULL};
    int rc = 0;
    int want_sps = 0;
    int want_center = 0;
    if (parse_timing_after_staged_rate(k_plain, NULL, 0, &want_sps, &want_center) != DSD_PARSE_CONTINUE) {
        DSD_FPRINTF(stderr, "FAIL: fixed stream timing: the plain stream did not parse\n");
        return 1;
    }
    int sps = 0;
    int center = 0;
    const int staged = parse_timing_after_staged_rate(k_plain, k_tcp, 96000, &sps, &center);
    if (staged != DSD_PARSE_CONTINUE || sps != want_sps || center != want_center) {
        DSD_FPRINTF(stderr,
                    "FAIL: fixed stream timing with a staged 96 kHz file rate: rc=%d sps=%d center=%d (want %d %d)\n",
                    staged, sps, center, want_sps, want_center);
        rc = 1;
    }
    /* The control: a file input at the same staged rate does run at it, once it opens (the parse leaves the timing in
       48 kHz units, issue #1027). */
    static const start_timing_case k_file = {
        "a file at a staged 96 kHz", START_TIMING_FILE_CFG("96000", "dmr"), {NULL}, START_TIMING_PCM, 0, 20, 8};
    if (start_timing_run(&k_file, &sps, &center) != 0 || sps != 20 || center != 8) {
        DSD_FPRINTF(stderr, "FAIL: a file at a staged 96 kHz did not open at its timing: %d/%d (want 20 8)\n", sps,
                    center);
        rc = 1;
    }
    /* Issue #1027 (test item 2): a receiver's IF audio input too, at DMR's own 48 kHz timing (10/4) with and without
       the staged rate, and through a bootstrap whose config stages a 96 kHz file input that -i replaces. A build whose
       audio backend cannot read a sound card (AAudio, none) refuses the input at the parse instead. */
    static const char k_if[] = "ifaudio:851375000:Receiver";
    static const char* const k_if_args[] = {"-i", k_if, "-fs", NULL};
    const int if_audio_opens = dsd_if_audio_backend_refusal(dsd_audio_backend_name()) == NULL;
    for (int with_staged = 0; with_staged <= 1; with_staged++) {
        const int parsed = parse_timing_after_staged_rate(k_if_args, with_staged ? k_if : NULL, 96000, &sps, &center);
        if (!if_audio_opens) {
            if (parsed != DSD_PARSE_ERROR) {
                DSD_FPRINTF(stderr, "FAIL: IF audio refused by this build's backend: rc=%d\n", parsed);
                rc = 1;
            }
            continue;
        }
        if (parsed != DSD_PARSE_CONTINUE || sps != 10 || center != 4) {
            DSD_FPRINTF(stderr, "FAIL: IF audio timing%s: rc=%d sps=%d center=%d (want 10 4)\n",
                        with_staged ? " with a staged 96 kHz file rate" : "", parsed, sps, center);
            rc = 1;
        }
    }
    dsd_opts* boot_opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* boot_state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!boot_opts || !boot_state) {
        free(boot_opts);
        free(boot_state);
        return 1;
    }
    initOpts(boot_opts);
    initState(boot_state);
    static const char* const k_boot_args[] = {"--config", "{ini}", "-i", k_if, "-fs"};
    int exit_rc = -1;
    static char err[16384];
    const int boot = bootstrap_with_ini("[input]\nsource = \"file\"\nfile_path = \"/tmp/fixed-stream-timing.wav\"\n"
                                        "file_sample_rate = 96000\n",
                                        k_boot_args, 5, &exit_rc, err, sizeof err, boot_opts, boot_state);
    if (!if_audio_opens) {
        if (boot == DSD_BOOTSTRAP_CONTINUE) {
            DSD_FPRINTF(stderr, "FAIL: IF audio after a config's file input runs on a backend that refuses it\n");
            rc = 1;
        }
    } else if (boot != DSD_BOOTSTRAP_CONTINUE || strcmp(boot_opts->audio_in_dev, k_if) != 0
               || boot_state->samplesPerSymbol != 10 || boot_state->symbolCenter != 4) {
        DSD_FPRINTF(stderr,
                    "FAIL: IF audio timing after a config's 96 kHz file input: rc=%d dev=%s sps=%d center=%d\n%s", boot,
                    boot_opts->audio_in_dev, boot_state->samplesPerSymbol, boot_state->symbolCenter, err);
        rc = 1;
    }
    expect_parse_opened_no_output(boot_opts);
    freeState(boot_state);
    free(boot_opts);
    free(boot_state);
    return rc;
}
#endif

/* Issue #743: a config whose [input] source is iqtcp or iqudp but whose keys build no stream spec is refused at startup
   with exit 1, naming the key and the parser's reason, as a bad -i spec is, rather than starting on the input from
   before the config. A -i on the command line runs instead, another input or the very one the config load left (the
   default, as the config's [input] builds nothing); a config whose keys build one starts. */
static int
test_bootstrap_refuses_config_iq_stream_without_spec(void) {
    static char k_default_input[64];
    static const char* const k_alone[] = {"{ini}"};
    static const char* const k_cli_input[] = {"--config", "{ini}", "-i", "udp:127.0.0.1:17356"};
    static const char* const k_cli_same[] = {"--config", "{ini}", "-i", k_default_input};

    static const struct {
        const char* input;
        const char* const* args;
        int nargs;
        const char* want; /* NULL: the start goes on */
    } cases[] = {
        {"source = \"iqtcp\"\niq_host = \"127.0.0.1\"\niq_port = 0\niq_rate = \"240k\"\niq_format = \"cs16\"\n",
         k_alone, 1, "Invalid I/Q stream input: [input] iq_port: iqtcp: PORT '0' is not a port number from 1 to 65535"},
        {"source = \"iqtcp\"\niq_port = 1234\niq_rate = \"240k\"\niq_format = \"cs16\"\n", k_alone, 1,
         "Invalid I/Q stream input: [input] iq_host: iqtcp: HOST is empty"},
        {"source = \"iqudp\"\niq_host = \"0.0.0.0\"\niq_port = 7356\niq_rate = \"7k\"\niq_format = \"cs16\"\n", k_alone,
         1, "Invalid I/Q stream input: [input] iq_rate: iqudp: RATE '7k' is outside"},
        {"source = \"iqudp\"\niq_host = \"0.0.0.0\"\niq_port = 7356\niq_rate = \"240k\"\n", k_alone, 1,
         "Invalid I/Q stream input: [input] iq_format: iqudp: FORMAT"},
        {"source = \"iqtcp\"\niq_host = \"127.0.0.1\"\niq_port = 0\niq_rate = \"240k\"\niq_format = \"cs16\"\n",
         k_cli_input, 4, NULL},
        {"source = \"iqtcp\"\niq_host = \"127.0.0.1\"\niq_port = 0\niq_rate = \"240k\"\niq_format = \"cs16\"\n",
         k_cli_same, 4, NULL},
        {"source = \"iqtcp\"\niq_host = \"127.0.0.1\"\niq_port = 1234\niq_rate = \"240k\"\niq_format = \"cs16\"\n",
         k_alone, 1, NULL},
    };

    dsd_opts* probe = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!probe) {
        return 1;
    }
    initOpts(probe);
    DSD_SNPRINTF(k_default_input, sizeof k_default_input, "%s", probe->audio_in_dev);
    free(probe);
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char ini[1024];
        DSD_SNPRINTF(ini, sizeof ini, "[input]\n%s", cases[i].input);
        int exit_rc = -1;
        char err[4096];
        const int boot = bootstrap_with_ini(ini, cases[i].args, cases[i].nargs, &exit_rc, err, sizeof err, opts, state);
        int fail = 0;
        if (cases[i].want != NULL) {
            fail = boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || strstr(err, cases[i].want) == NULL;
        } else {
            fail = boot != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0;
        }
        if (fail) {
            DSD_FPRINTF(stderr, "FAIL: stream config without a spec, case %zu: boot=%d exit=%d stderr:\n%s\n", i, boot,
                        exit_rc, err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
}

/* Issue #947: a config whose file input's file_path is an input spec (the IF audio input, an I/Q stream or an I/Q
   replay, its scheme in any case) is refused at a normal start with exit 1, root and profile alike, before anything
   opens. A -i on the command line runs instead; ./ifaudio is a file. */
static int
test_bootstrap_refuses_config_file_path_input_spec(void) {
    static const char* const k_alone[] = {"{ini}"};
    static const char* const k_profile[] = {"--config", "{ini}", "--profile", "p"};
    static const char* const k_cli_input[] = {"--config", "{ini}", "-i", "udp:127.0.0.1:17356"};

    static const struct {
        const char* ini;
        const char* const* args;
        int nargs;
        const char* want; /* NULL: the start goes on */
    } cases[] = {
        {"[input]\nsource = \"file\"\nfile_path = \"ifaudio::Receiver\"\n", k_alone, 1,
         "Invalid file input: [input] file_path is an IF audio input"},
        {"[input]\nsource = \"file\"\nfile_path = \"IFAUDIO::Receiver\"\n", k_alone, 1,
         "Invalid file input: [input] file_path is an IF audio input"},
        {"[input]\nsource = \"file\"\nfile_path = \"IfAudio\"\n", k_alone, 1, "file_path is an IF audio input"},
        {"[input]\nsource = \"file\"\nfile_path = \"IQTCP:127.0.0.1:1:48000:cu8\"\n", k_alone, 1,
         "file_path is an I/Q stream (iqtcp:...)"},
        {"[input]\nsource = \"file\"\nfile_path = \"iqudp:0.0.0.0:7356:48000:cu8\"\n", k_alone, 1,
         "file_path is an I/Q stream (iqudp:...)"},
        {"[input]\nsource = \"file\"\nfile_path = \"iqreplay:/x.iq.json\"\n", k_alone, 1, "file_path is an I/Q replay"},
        {"[profile.p]\ninput.source = \"file\"\ninput.file_path = \"Ifaudio:851M:Receiver\"\n", k_profile, 4,
         "Invalid file input: [input] file_path is an IF audio input"},
        {"[input]\nsource = \"file\"\nfile_path = \"ifaudio::Receiver\"\n", k_cli_input, 4, NULL},
        {"[input]\nsource = \"file\"\nfile_path = \"./ifaudio\"\n", k_alone, 1, NULL},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        int exit_rc = -1;
        char err[4096];
        const int boot =
            bootstrap_with_ini(cases[i].ini, cases[i].args, cases[i].nargs, &exit_rc, err, sizeof err, opts, state);
        int fail = 0;
        if (cases[i].want != NULL) {
            fail = boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || strstr(err, cases[i].want) == NULL;
        } else {
            fail = boot != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0;
        }
        if (fail) {
            DSD_FPRINTF(stderr, "FAIL: file_path input spec at startup, case %zu: boot=%d exit=%d stderr:\n%s\n", i,
                        boot, exit_rc, err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
}

/* [analog] nfm_bandwidth_hz sets the configured width before the CLI runs, and --nfm-bandwidth-hz
 * overrides it; an out-of-range INI value is refused with a warning and leaves the default. */
static int
test_bootstrap_analog_config_and_cli_override(void) {
    static const struct {
        const char* ini;
        const char* cli;
        int want;
    } cases[] = {
        {"[analog]\nnfm_bandwidth_hz = 12500\n", NULL, 12500},
        {"[analog]\nnfm_bandwidth_hz = 12500\n", "--nfm-bandwidth-hz=20000", 20000},
        {"[analog]\nnfm_bandwidth_hz = 30000\n", NULL, 0},
        {"[analog]\nnfm_bandwidth_hz = 12.5k\n", NULL, 0},
    };

    int test_rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
        (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

        char cfg_path[1024];
        if (test_create_temp_ini_with_contents(cases[i].ini, cfg_path, sizeof cfg_path) != 0) {
            DSD_FPRINTF(stderr, "failed to create temp analog ini\n");
            freeState(state);
            free(opts);
            free(state);
            return 1;
        }
        char arg0[] = "dsd-neo";
        char arg1[] = "--config";
        char arg2[1024];
        char arg3[64];
        DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
        DSD_SNPRINTF(arg3, sizeof arg3, "%s", cases[i].cli ? cases[i].cli : "");
        char* argv[] = {arg0, arg1, arg2, cases[i].cli ? arg3 : NULL, NULL};
        const int argc = cases[i].cli ? 4 : 3;

        int argc_effective = 0;
        int exit_rc = -1;
        int rc = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &exit_rc);
        if (rc != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0 || opts->analog_nfm_bandwidth_hz != cases[i].want) {
            DSD_FPRINTF(stderr, "case %zu: expected width %d, got rc=%d exit_rc=%d width=%d\n", i, cases[i].want, rc,
                        exit_rc, opts->analog_nfm_bandwidth_hz);
            test_rc = 1;
        }

        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
    }
    return test_rc;
}

static int
test_bootstrap_config_file_rate_rescales_manual_m3_override(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"file\"\n"
                             "file_path = \"/tmp/input.wav\"\n"
                             "file_sample_rate = 96000\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp file-input ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-m3";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(4, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->audio_in_dev, "/tmp/input.wav") != 0) {
        DSD_FPRINTF(stderr, "expected config file input to survive bootstrap, got %s\n", opts->audio_in_dev);
        test_rc = 1;
    }
    if (opts->wav_sample_rate != 96000 || dsd_opts_effective_input_rate(opts) != 96000) {
        DSD_FPRINTF(stderr, "expected effective file rate to stay 96000, got raw=%d effective=%d\n",
                    opts->wav_sample_rate, dsd_opts_effective_input_rate(opts));
        test_rc = 1;
    }
    /* The -m3 timing, in 48 kHz units until an input at 96 kHz opens and carries it to 20/8 (issue #1027;
       test_start_symbol_timing_controls()). */
    if (state->samplesPerSymbol != 10 || state->symbolCenter != 4) {
        DSD_FPRINTF(stderr, "expected the -m3 timing override 10/4 before the open, got sps=%d center=%d\n",
                    state->samplesPerSymbol, state->symbolCenter);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_cli_pulse_override_ignores_config_file_rate_timing(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"file\"\n"
                             "file_path = \"/tmp/input.wav\"\n"
                             "file_sample_rate = 96000\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp file-input ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-i";
    char arg4[] = "pulse";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->audio_in_dev, "pulse") != 0) {
        DSD_FPRINTF(stderr, "expected CLI pulse override to survive bootstrap, got %s\n", opts->audio_in_dev);
        test_rc = 1;
    }
    if (opts->wav_sample_rate != 48000 || dsd_opts_effective_input_rate(opts) != 48000) {
        DSD_FPRINTF(stderr, "expected pulse override to keep default file rate, got raw=%d effective=%d\n",
                    opts->wav_sample_rate, dsd_opts_effective_input_rate(opts));
        test_rc = 1;
    }
    if (state->samplesPerSymbol != 10 || state->symbolCenter != 4) {
        DSD_FPRINTF(stderr, "expected pulse override to keep 48 kHz timing, got sps=%d center=%d\n",
                    state->samplesPerSymbol, state->symbolCenter);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_cli_file_override_ignores_config_file_rate_timing(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"file\"\n"
                             "file_path = \"/tmp/input.wav\"\n"
                             "file_sample_rate = 96000\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp file-input ini\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-i";
    char arg4[] = "/tmp/other.raw";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    if (strcmp(opts->audio_in_dev, "/tmp/other.raw") != 0) {
        DSD_FPRINTF(stderr, "expected CLI file override to survive bootstrap, got %s\n", opts->audio_in_dev);
        test_rc = 1;
    }
    if (opts->wav_sample_rate != 48000 || dsd_opts_effective_input_rate(opts) != 48000) {
        DSD_FPRINTF(stderr, "expected CLI file override to keep default file rate, got raw=%d effective=%d\n",
                    opts->wav_sample_rate, dsd_opts_effective_input_rate(opts));
        test_rc = 1;
    }
    if (opts->staged_file_sample_rate != 0) {
        DSD_FPRINTF(stderr, "expected CLI file override to clear staged file rate, got %d\n",
                    opts->staged_file_sample_rate);
        test_rc = 1;
    }
    if (state->samplesPerSymbol != 10 || state->symbolCenter != 4) {
        DSD_FPRINTF(stderr, "expected CLI file override to keep 48 kHz timing, got sps=%d center=%d\n",
                    state->samplesPerSymbol, state->symbolCenter);
        test_rc = 1;
    }

    (void)remove(cfg_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_cli_file_override_uses_cli_rate_for_headerless_open(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    /*
     * A CLI file path should override the configured file source completely.
     * The staged config rate is cleared so the headerless raw file opens using
     * the normal default input rate.
     */
    const short samples[] = {1234, -2345, 3456, -4567};
    char raw_path[1024];
    if (test_create_temp_raw_pcm_file("dsdneo_cli_override_input", samples, sizeof samples / sizeof samples[0], ".pcm",
                                      raw_path, sizeof raw_path)
        != 0) {
        DSD_FPRINTF(stderr, "failed to create temp raw pcm file\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const char* ini = "[input]\n"
                             "source = \"file\"\n"
                             "file_path = \"/tmp/input.wav\"\n"
                             "file_sample_rate = 96000\n";

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp file-input ini\n");
        (void)remove(raw_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-i";
    char arg4[1024];
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    DSD_SNPRINTF(arg4, sizeof arg4, "%s", raw_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        (void)remove(raw_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    // Bootstrap should preserve the CLI file source while removing staged rate.
    if (opts->staged_file_sample_rate != 0) {
        DSD_FPRINTF(stderr, "expected CLI file override to clear staged file rate, got %d\n",
                    opts->staged_file_sample_rate);
        test_rc = 1;
    }
    if (openAudioInDevice(opts, state) != 0) {
        DSD_FPRINTF(stderr, "expected headerless CLI file override to open successfully\n");
        test_rc = 1;
    } else {
        if (opts->audio_in_type != AUDIO_IN_WAV) {
            DSD_FPRINTF(stderr, "expected headerless CLI file override to open as AUDIO_IN_WAV, got %d\n",
                        opts->audio_in_type);
            test_rc = 1;
        }
        if (!opts->audio_in_file_info) {
            DSD_FPRINTF(stderr, "expected audio_in_file_info after headerless open\n");
            test_rc = 1;
        } else {
            if (opts->audio_in_file_info->samplerate != 48000) {
                DSD_FPRINTF(stderr, "expected headerless CLI file override to open at 48000 Hz, got %d\n",
                            opts->audio_in_file_info->samplerate);
                test_rc = 1;
            }
            if ((opts->audio_in_file_info->format & SF_FORMAT_TYPEMASK) != SF_FORMAT_RAW) {
                DSD_FPRINTF(stderr, "expected headerless CLI file override to open as raw PCM, got format=0x%x\n",
                            opts->audio_in_file_info->format);
                test_rc = 1;
            }
        }
    }

    if (opts->audio_in_file) {
        sf_close(opts->audio_in_file);
        opts->audio_in_file = NULL;
    }
    if (opts->audio_in_file_info) {
        free(opts->audio_in_file_info);
        opts->audio_in_file_info = NULL;
    }

    (void)remove(cfg_path);
    (void)remove(raw_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_bootstrap_cli_rate_override_uses_cli_rate_for_headerless_open(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }

    initOpts(opts);
    initState(state);

    /*
     * A CLI sample-rate override wins over the configured file sample rate.
     * Opening the headerless raw file after bootstrap verifies the effective
     * rate passed through to libsndfile.
     */
    const short samples[] = {4321, -3210, 2109, -1098};
    char raw_path[1024];
    if (test_create_temp_raw_pcm_file("dsdneo_cli_rate_override", samples, sizeof samples / sizeof samples[0], ".pcm",
                                      raw_path, sizeof raw_path)
        != 0) {
        DSD_FPRINTF(stderr, "failed to create temp raw pcm file\n");
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    char ini[1536];
    DSD_SNPRINTF(ini, sizeof ini,
                 "[input]\n"
                 "source = \"file\"\n"
                 "file_path = \"%s\"\n"
                 "file_sample_rate = 96000\n",
                 raw_path);

    char cfg_path[1024];
    if (test_create_temp_ini_with_contents(ini, cfg_path, sizeof cfg_path) != 0) {
        DSD_FPRINTF(stderr, "failed to create temp file-input ini\n");
        (void)remove(raw_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    char arg0[] = "dsd-neo";
    char arg1[] = "--config";
    char arg2[1024];
    char arg3[] = "-s";
    char arg4[] = "44100";
    DSD_SNPRINTF(arg2, sizeof arg2, "%s", cfg_path);
    char* argv[] = {arg0, arg1, arg2, arg3, arg4, NULL};

    int argc_effective = 0;
    int exit_rc = -1;
    int rc = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);
    if (rc != DSD_BOOTSTRAP_CONTINUE) {
        DSD_FPRINTF(stderr, "expected rc=%d, got %d (exit_rc=%d)\n", DSD_BOOTSTRAP_CONTINUE, rc, exit_rc);
        (void)remove(cfg_path);
        (void)remove(raw_path);
        freeState(state);
        free(opts);
        free(state);
        return 1;
    }

    int test_rc = 0;
    // The config file source remains, but its staged rate must not override -s.
    if (opts->wav_sample_rate != 44100 || dsd_opts_effective_input_rate(opts) != 44100) {
        DSD_FPRINTF(stderr, "expected CLI rate override to keep 44100 Hz, got raw=%d effective=%d\n",
                    opts->wav_sample_rate, dsd_opts_effective_input_rate(opts));
        test_rc = 1;
    }
    if (opts->staged_file_sample_rate != 0) {
        DSD_FPRINTF(stderr, "expected CLI rate override to clear staged file rate, got %d\n",
                    opts->staged_file_sample_rate);
        test_rc = 1;
    }
    if (openAudioInDevice(opts, state) != 0) {
        DSD_FPRINTF(stderr, "expected headerless CLI rate override to open successfully\n");
        test_rc = 1;
    } else {
        if (opts->audio_in_type != AUDIO_IN_WAV) {
            DSD_FPRINTF(stderr, "expected headerless CLI rate override to open as AUDIO_IN_WAV, got %d\n",
                        opts->audio_in_type);
            test_rc = 1;
        }
        if (!opts->audio_in_file_info) {
            DSD_FPRINTF(stderr, "expected audio_in_file_info after headerless open\n");
            test_rc = 1;
        } else {
            if (opts->audio_in_file_info->samplerate != 44100) {
                DSD_FPRINTF(stderr, "expected headerless CLI rate override to open at 44100 Hz, got %d\n",
                            opts->audio_in_file_info->samplerate);
                test_rc = 1;
            }
            if ((opts->audio_in_file_info->format & SF_FORMAT_TYPEMASK) != SF_FORMAT_RAW) {
                DSD_FPRINTF(stderr, "expected headerless CLI rate override to open as raw PCM, got format=0x%x\n",
                            opts->audio_in_file_info->format);
                test_rc = 1;
            }
        }
    }

    if (opts->audio_in_file) {
        sf_close(opts->audio_in_file);
        opts->audio_in_file = NULL;
    }
    if (opts->audio_in_file_info) {
        free(opts->audio_in_file_info);
        opts->audio_in_file_info = NULL;
    }

    (void)remove(cfg_path);
    (void)remove(raw_path);
    freeState(state);
    free(opts);
    free(state);
    return test_rc;
}

static int
test_force_conflicts_and_explicit_off_options(void) {
    const struct {
        const char* first;
        const char* second;
        int expected;
    } cases[] = {{"-4", "-0", 0x21},
                 {"-0", "-4", 1},
                 {"-4", "--no-force-key", 0},
                 {"--dmr-force-algid=21", "--dmr-force-algid=24", 0x24},
                 {"--dmr-force-algid=24", "-0", 0x21},
                 {"-0", "--dmr-force-algid=24", 0x21}};

    int failed = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char first[32], second[32];
        DSD_SNPRINTF(first, sizeof(first), "%s", cases[i].first);
        DSD_SNPRINTF(second, sizeof(second), "%s", cases[i].second);
        char program[] = "dsd-neo";
        char* argv[] = {program, first, second, NULL};
        int argc_effective, exit_rc;
        char output[4096];
        int rc = parse_args_capture_stderr(3, argv, opts, state, &argc_effective, &exit_rc, output, sizeof(output));
        const char* warning = strstr(output, "Conflicting force options");
        failed |= rc != DSD_PARSE_CONTINUE || state->M != cases[i].expected || !warning;
        if (warning) {
            failed |= strstr(warning + 1, "Conflicting force options") != NULL;
        }
        freeState(state);
        free(state);
        free(opts);
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char a0[] = "dsd-neo", a1[] = "-F", a2[] = "--strict-crc", a3[] = "--scan-voice-only",
         a4[] = "--no-scan-voice-only";
    char* argv[] = {a0, a1, a2, a3, a4, NULL};
    int effective, exit_rc;
    failed |= dsd_parse_args(5, argv, opts, state, &effective, &exit_rc) != DSD_PARSE_CONTINUE;
    failed |= opts->aggressive_framesync != 1 || opts->dmr_crc_relaxed_default != 0 || opts->scan_voice_only != 0;
    freeState(state);
    free(state);
    free(opts);
    return failed;
}

static int
test_tg_lockout_persistence_flags(void) {
    dsd_opts* opts = calloc(1, sizeof(*opts));
    dsd_state* state = calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    int rc = opts->persist_tg_lockouts != 1;
    char name[] = "dsd-neo";
    char temporary[] = "--tg-lockout-session";
    char persist[] = "--tg-lockout-persist";
    char* cases[][4] = {{name, temporary, NULL, NULL},
                        {name, persist, NULL, NULL},
                        {name, temporary, persist, NULL},
                        {name, persist, temporary, NULL}};
    const int expected[] = {0, 1, 1, 0};
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        // Model a previously applied config: the CLI explicitly overrides either value.
        opts->persist_tg_lockouts = (uint8_t)!expected[i];
        int effective = 0;
        int exit_rc = -1;
        const int parsed = dsd_parse_args(i < 2 ? 2 : 3, cases[i], opts, state, &effective, &exit_rc);
        if (parsed != DSD_PARSE_CONTINUE || opts->persist_tg_lockouts != expected[i] || effective != 1) {
            DSD_FPRINTF(stderr, "talkgroup lockout flag case %zu failed\n", i);
            rc = 1;
        }
    }
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #658: the stream encoder's digital output plays its decoded 8 kHz Codec2 monitor, so -fZ opens it at 8 kHz, mono;
   -8's 48 kHz baseband goes to the raw stream. The BERT and packet encoders decode no voice and keep 48 kHz. */
static int
test_m17_encoder_digital_output_rates(void) {
    static const struct {
        const char* selector;
        int rate;
    } cases[] = {{"-fZ", 8000}, {"-fB", 48000}, {"-fP", 48000}};

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        dsd_opts* opts = calloc(1, sizeof(*opts));
        dsd_state* state = calloc(1, sizeof(*state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char name[] = "dsd-neo";
        char selector[8] = {0};
        DSD_SNPRINTF(selector, sizeof selector, "%s", cases[i].selector);
        char* argv[] = {name, selector, NULL};
        int effective = 0;
        int exit_rc = -1;
        const int parsed = dsd_parse_args(2, argv, opts, state, &effective, &exit_rc);
        if (parsed != DSD_PARSE_CONTINUE || opts->pulse_digi_rate_out != cases[i].rate
            || opts->pulse_digi_out_channels != 1) {
            DSD_FPRINTF(stderr, "%s digital output: rc=%d rate=%d channels=%d, want rate %d mono\n", cases[i].selector,
                        parsed, opts->pulse_digi_rate_out, opts->pulse_digi_out_channels, cases[i].rate);
            rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(state);
        free(opts);
    }
    return rc;
}

/* Explicit source monitoring chooses the encoder's baseband even when a later preset replaces analog mode. */
static int
test_explicit_source_monitor_survives_mode_selectors(void) {
    static const char* const selectors[] = {"-fZ", "-fB", "-fP", "-fU", "-fp", "-fz", "-fd"};
    int rc = 0;
    for (size_t i = 0; i < sizeof selectors / sizeof selectors[0]; ++i) {
        for (int monitor_first = 0; monitor_first <= 1; ++monitor_first) {
            dsd_opts* opts = calloc(1, sizeof(*opts));
            dsd_state* state = calloc(1, sizeof(*state));
            if (!opts || !state) {
                free(opts);
                free(state);
                return 1;
            }
            initOpts(opts);
            initState(state);
            char name[] = "dsd-neo";
            char analog[] = "-fA";
            char monitor[] = "-8";
            char selector[8] = {0};
            DSD_SNPRINTF(selector, sizeof selector, "%s", selectors[i]);
            char* argv[] = {name, analog, monitor_first ? monitor : selector, monitor_first ? selector : monitor, NULL};
            int effective = 0;
            int exit_rc = -1;
            const int parsed = dsd_parse_args(4, argv, opts, state, &effective, &exit_rc);
            if (parsed != DSD_PARSE_CONTINUE || opts->analog_only != 0 || opts->monitor_input_audio != 1) {
                DSD_FPRINTF(stderr, "explicit -8 lost for %s (first=%d): rc=%d analog=%d monitor=%d\n", selectors[i],
                            monitor_first, parsed, opts->analog_only, opts->monitor_input_audio);
                rc = 1;
            }
            expect_parse_opened_no_output(opts);
            freeState(state);
            free(state);
            free(opts);
        }
    }
    return rc;
}

/* The decoder flags and the parts of the session -fa also sets, as "name=value" pairs, for comparing two sessions. */
static void
describe_auto_session(const dsd_opts* opts, const dsd_state* state, char* out, size_t out_size) {
    DSD_SNPRINTF(out, out_size,
                 "dstar=%d x2=%d p25p1=%d p25p2=%d nxdn48=%d nxdn96=%d dmr=%d dpmr=%d provoice=%d ysf=%d m17=%d "
                 "tetra=%d inverted_p2=%d c4fm=%d qpsk=%d gfsk=%d rf_mod=%d dmr_stereo=%d dmr_mono=%d rate=%d "
                 "channels=%d output=%s",
                 opts->frame_dstar, opts->frame_x2tdma, opts->frame_p25p1, opts->frame_p25p2, opts->frame_nxdn48,
                 opts->frame_nxdn96, opts->frame_dmr, opts->frame_dpmr, opts->frame_provoice, opts->frame_ysf,
                 opts->frame_m17, opts->frame_tetra, opts->inverted_p2, opts->mod_c4fm, opts->mod_qpsk, opts->mod_gfsk,
                 state->rf_mod, opts->dmr_stereo, opts->dmr_mono, opts->pulse_digi_rate_out,
                 opts->pulse_digi_out_channels, opts->output_name);
}

/* Auto is the default: a session that names no -f decodes exactly what -fa does, NXDN included, and the RadioReference
   simulcast form (-mq, which names no -f) runs that set on the locked QPSK chain. */
static int
test_default_decoder_set_is_auto(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_opts* fa = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    dsd_state* fa_state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !fa || !state || !fa_state) {
        free(opts);
        free(fa);
        free(state);
        free(fa_state);
        DSD_FPRINTF(stderr, "out of memory\n");
        return 1;
    }
    int rc = 0;
    char want[512];
    char got[512];

    initOpts(opts);
    initState(state);
    initOpts(fa);
    initState(fa_state);
    (void)dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CLI, fa, fa_state);
    describe_auto_session(fa, fa_state, want, sizeof want);
    describe_auto_session(opts, state, got, sizeof got);
    if (strcmp(want, got) != 0) {
        DSD_FPRINTF(stderr, "initOpts() is not the -fa session:\n  -fa:      %s\n  initOpts: %s\n", want, got);
        rc = 1;
    }
    if (dsd_infer_decode_mode_preset_exact(opts) != DSDCFG_MODE_AUTO) {
        DSD_FPRINTF(stderr, "initOpts() decoder set should infer AUTO exactly, got %d\n",
                    (int)dsd_infer_decode_mode_preset_exact(opts));
        rc = 1;
    }

    /* A settings change keeps the received identity of every family the default set decodes. */
    static const struct {
        dsd_rxid_family family;
        uint8_t kind;
    } families[] = {
        {DSD_RXID_FAMILY_NXDN, DSD_ACCESS_CODE_RAN},
        {DSD_RXID_FAMILY_DPMR, DSD_ACCESS_CODE_COLOR_CODE},
        {DSD_RXID_FAMILY_M17, DSD_ACCESS_CODE_CAN},
    };

    for (size_t i = 0; i < sizeof families / sizeof families[0]; i++) {
        dsd_rxid_note_access(state, families[i].family, families[i].kind, 3U);
        dsd_rxid_note_decoder_settings(opts, state);
        if (state->rx_id.family != (uint8_t)families[i].family || state->rx_id.valid != DSD_RXID_ACCESS) {
            DSD_FPRINTF(stderr, "default set dropped the received identity of family %d (valid=0x%X)\n",
                        (int)families[i].family, (unsigned)state->rx_id.valid);
            rc = 1;
        }
    }
    dsd_rxid_reset(state);

    char arg0[] = "dsd-neo";
    char* argv_none[] = {arg0, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    int parsed = dsd_parse_args(1, argv_none, opts, state, &argc_effective, &exit_rc);
    describe_auto_session(opts, state, got, sizeof got);
    if (parsed != DSD_PARSE_CONTINUE || strcmp(want, got) != 0) {
        DSD_FPRINTF(stderr, "no -f should run the -fa session (rc=%d):\n  -fa:  %s\n  none: %s\n", parsed, want, got);
        rc = 1;
    }
    expect_parse_opened_no_output(opts);
    freeState(state);

    initOpts(opts);
    initState(state);
    char arg_mq[] = "-mq";
    char arg_caret[] = "-^";
    char* argv_mq[] = {arg0, arg_mq, arg_caret, NULL};
    exit_rc = -1;
    parsed = dsd_parse_args(3, argv_mq, opts, state, &argc_effective, &exit_rc);
    if (parsed != DSD_PARSE_CONTINUE || dsd_infer_decode_mode_preset_exact(opts) != DSDCFG_MODE_AUTO
        || opts->mod_cli_lock != 1 || opts->mod_qpsk != 1 || opts->mod_c4fm != 0 || state->rf_mod != 1) {
        DSD_FPRINTF(stderr,
                    "-mq -^ should run Auto on the locked QPSK chain: rc=%d mode=%d lock=%d qpsk=%d c4fm=%d "
                    "rf_mod=%d\n",
                    parsed, (int)dsd_infer_decode_mode_preset_exact(opts), opts->mod_cli_lock, opts->mod_qpsk,
                    opts->mod_c4fm, state->rf_mod);
        rc = 1;
    }
    expect_parse_opened_no_output(opts);
    freeState(state);
    freeState(fa_state);
    free(opts);
    free(fa);
    free(state);
    free(fa_state);
    return rc;
}

/* One bootstrap of @p ini with @p args (bootstrap_with_ini()) on fresh opts and state: its result, exit code and
   stderr, and the input it leaves in @p in_dev (empty when it did not continue). */
static int
bootstrap_ini_case(const char* ini, const char* const* args, int nargs, int* exit_rc, char* err, size_t err_size,
                   char* in_dev, size_t in_dev_size) {
    in_dev[0] = '\0';
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -100;
    }
    initOpts(opts);
    initState(state);
    *exit_rc = -1;
    const int boot = bootstrap_with_ini(ini, args, nargs, exit_rc, err, err_size, opts, state);
    if (boot == DSD_BOOTSTRAP_CONTINUE) {
        DSD_SNPRINTF(in_dev, in_dev_size, "%s", opts->audio_in_dev);
    }
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return boot;
}

/* Issue #1037: a config's [input] file_path that starts with '-' and is not '-' names no input. A start refuses it
   with exit 1 and a message that does not repeat it, and --validate-config reports it; a -i on the command line runs
   instead (-i - too). file_path = "-" is stdin at a start. Before, "-P" was opened as the file input -P. */
static int
test_bootstrap_refuses_dash_config_file_path(void) {
    static const char k_dash_ini[] = "[input]\nsource = \"file\"\nfile_path = \"-P\"\n";
    static const char* const k_alone[] = {"--config", "{ini}"};
    static const char* const k_stdin_cli[] = {"--config", "{ini}", "-i", "-"};
    static const char* const k_validate[] = {"--validate-config", "{ini}"};
    int rc = 0;
    static char err[8192];
    char in_dev[2048];
    int exit_rc = -1;

    int boot = bootstrap_ini_case(k_dash_ini, k_alone, 2, &exit_rc, err, sizeof err, in_dev, sizeof in_dev);
    if (boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || strstr(err, "Invalid file input: [input] file_path") == NULL
        || strstr(err, "-P") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: file_path \"-P\" at a start: boot=%d exit=%d input \"%s\"\n%s\n", boot, exit_rc,
                    in_dev, err);
        rc = 1;
    }
    boot = bootstrap_ini_case(k_dash_ini, k_stdin_cli, 4, &exit_rc, err, sizeof err, in_dev, sizeof in_dev);
    if (boot != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0 || strcmp(in_dev, "-") != 0) {
        DSD_FPRINTF(stderr, "FAIL: -i - over file_path \"-P\": boot=%d exit=%d input \"%s\"\n%s\n", boot, exit_rc,
                    in_dev, err);
        rc = 1;
    }
    boot = bootstrap_ini_case(k_dash_ini, k_validate, 2, &exit_rc, err, sizeof err, in_dev, sizeof in_dev);
    if (boot != DSD_BOOTSTRAP_EXIT || exit_rc == 0 || strstr(err, "file_path starts with '-'") == NULL) {
        DSD_FPRINTF(stderr, "FAIL: --validate-config of file_path \"-P\": boot=%d exit=%d\n%s\n", boot, exit_rc, err);
        rc = 1;
    }
    boot = bootstrap_ini_case("[input]\nsource = \"file\"\nfile_path = \"-\"\n", k_alone, 2, &exit_rc, err, sizeof err,
                              in_dev, sizeof in_dev);
    if (boot != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0 || strcmp(in_dev, "-") != 0) {
        DSD_FPRINTF(stderr, "FAIL: file_path \"-\" at a start: boot=%d exit=%d input \"%s\"\n%s\n", boot, exit_rc,
                    in_dev, err);
        rc = 1;
    }
    boot = bootstrap_ini_case("[input]\nsource = \"file\"\nfile_path = \"./-P\"\n", k_alone, 2, &exit_rc, err,
                              sizeof err, in_dev, sizeof in_dev);
    if (boot != DSD_BOOTSTRAP_CONTINUE || exit_rc != 0 || strcmp(in_dev, "./-P") != 0) {
        DSD_FPRINTF(stderr, "FAIL: file_path \"./-P\" at a start: boot=%d exit=%d input \"%s\"\n%s\n", boot, exit_rc,
                    in_dev, err);
        rc = 1;
    }
    return rc;
}

/* dsd_parse_args() of "dsd-neo" and the NULL-terminated @p args on fresh opts and state: its result, exit code, and
   what it printed on stdout (@p out) and stderr (@p err). */
static int
parse_value_case(const char* const* args, int* exit_rc, char* out, size_t out_size, char* err, size_t err_size,
                 unsigned long long* wacn) {
    char storage[8][128];
    char* argv[9] = {NULL};
    int argc = 0;
    DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    for (int i = 0; args[i] != NULL && argc < 8; i++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -100;
    }
    initOpts(opts);
    initState(state);
    *exit_rc = 0;
    const int rc = parse_args_capture_both(argc, argv, opts, state, exit_rc, out, out_size, err, err_size);
    if (wacn != NULL) {
        *wacn = state->p2_wacn;
    }
    expect_parse_opened_no_output(opts);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* Issue #1037: -X takes exactly eleven hex digits. Before, any eleven characters were split into fields: a sign was
   read by strtoul (-1ABC as WACN FE544, printed in the notice) and a field that failed was quoted ("1 2"). */
static int
test_X_takes_eleven_hex_digits_only(void) {
    static const struct {
        const char* value;
        int ok;
        unsigned long long wacn;
    } cases[] = {
        {"-1ABC1 2345", 0, 0ULL},
        {"-1ABC123DEF", 0, 0ULL},
        {"BEE00ABC123", 1, 0xBEE00ULL},
        {"bee00abc123", 1, 0xBEE00ULL},
    };

    int rc = 0;
    static char out[8192];
    static char err[8192];
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"-X", cases[i].value, NULL};
        int exit_rc = 0;
        unsigned long long wacn = 0ULL;
        const int prc = parse_value_case(args, &exit_rc, out, sizeof out, err, sizeof err, &wacn);
        int fail = 0;
        if (cases[i].ok) {
            fail = prc != DSD_PARSE_CONTINUE || wacn != cases[i].wacn;
        } else {
            fail = prc != DSD_PARSE_ERROR || exit_rc != 1
                   || strstr(err, "-X expects exactly 11 hex chars (WACN[5]+SYSID[3]+NAC[3])") == NULL;
            static const char* const k_leaks[] = {"1 2", "FE544", "1ABC"};
            for (size_t k = 0; k < sizeof k_leaks / sizeof k_leaks[0]; k++) {
                fail |= strstr(err, k_leaks[k]) != NULL || strstr(out, k_leaks[k]) != NULL;
            }
        }
        if (fail) {
            DSD_FPRINTF(stderr, "FAIL: -X \"%s\": rc=%d exit=%d WACN %05llX\nstdout:\n%s\nstderr:\n%s\n",
                        cases[i].value, prc, exit_rc, wacn, out, err);
            rc = 1;
        }
    }
    return rc;
}

/* Issue #1037: a refused option value is quoted only when it may be printed: one starting with '-' (a swallowed
   option, an attached key) or holding a control character is refused by the option's name alone. Before, each of these
   messages quoted the value. A printable refused value keeps its quote. */
static int
test_refused_value_echo_is_printable_only(void) {
    static const struct {
        const char* args[5];
        const char* want;
    } cases[] = {
        {{"-U", "-HSENTINEL1", NULL}, "Invalid -U value\n"},
        {{"--api", "-HSENTINEL2", NULL}, "Invalid --api value (expected port 0..65535)"},
        /* a numeric option is refused by its name and position (issue #1037 part 2) */
        {{"-s", "-HSENTINEL3", NULL}, "-s (argument 1): must be a whole number from 8000 to 192000 Hz\n"},
        {{"-v", "-HSENTINEL4", NULL}, "Invalid -v value"},
        {{"--iq-info", "x.wav", "--iq-replay-if", "--if-spectrum=up\nSENTINEL5", NULL},
         "--if-spectrum: is not upright or inverted"},
        /* swallowed-key shapes at the other sites that quoted a value */
        {{"-f-HSENTINEL6", NULL, NULL}, "-f: that is not a decode mode"},
        {{"--dmr-udp-comp-port", "-HSENTINEL7", NULL}, "Invalid --dmr-udp-comp-port value"},
        {{"--rtl-udp-control-bind", "-HSENTINEL8", NULL}, "--rtl-udp-control-bind"},
        {{"--iq-capture-format", "-HSENTINEL9", NULL}, "Invalid --iq-capture-format value"},
        {{"--nfm-bandwidth-hz", "-HSENTINEL10", NULL}, "--nfm-bandwidth-hz requires a width in Hz"},
        {{"--api-bind", "-HSENTINEL11", NULL}, "Invalid --api-bind value (expected numeric IPv4 address)"},
        {{"--api-bind=-HSENTINEL12", NULL, NULL}, "Invalid --api-bind value (expected numeric IPv4 address)"},
        {{"--rtl-udp-control", "-HSENTINEL13", NULL}, "Invalid --rtl-udp-control value (expected decimal port)"},
        {{"--rtl-udp-control=-HSENTINEL14", NULL, NULL}, "Invalid --rtl-udp-control value (expected decimal port)"},
        {{"--lrrp-extra-port", "-HSENTINEL15", NULL}, "Invalid --lrrp-extra-port value (expected decimal port)"},
        {{"--lrrp-extra-port=-HSENTINEL16", NULL, NULL}, "Invalid --lrrp-extra-port value (expected decimal port)"},
        {{"--iq-capture-max-mb", "-HSENTINEL17", NULL}, "Invalid --iq-capture-max-mb value (expected decimal MB)"},
        {{"--iq-capture-max-mb=-HSENTINEL18", NULL, NULL}, "Invalid --iq-capture-max-mb value (expected decimal MB)"},
        {{"--symbol-capture-format", "-HSENTINEL19", NULL},
         "Invalid --symbol-capture-format value (expected soft or legacy)"},
        {{"--symbol-capture-format=-HSENTINEL20", NULL, NULL},
         "Invalid --symbol-capture-format value (expected soft or legacy)"},
        {{"--iq-replay-rate", "-HSENTINEL21", NULL}, "Invalid --iq-replay-rate value (expected fast or realtime)"},
        {{"--iq-replay-rate=-HSENTINEL22", NULL, NULL}, "Invalid --iq-replay-rate value (expected fast or realtime)"},
        {{"-g", "-HSENTINEL23", NULL}, "Invalid -g value (expected 0 for auto"},
        {{"-n", "-HSENTINEL24", NULL}, "Invalid -n value (expected under"},
        {{"-t", "-HSENTINEL25", NULL}, "-t (argument 1): must be a number of seconds, 0 or more\n"},
        {{"--iq-info", "x.wav", "--iq-replay-if", "--if-channel=x\nSENTINEL26", NULL},
         "--if-channel: is not mix, left or right"},
        {{"--iq-info", "x.wav", "--iq-replay-if", "--iq-replay-freq=x\nSENTINEL28", NULL}, "--iq-replay-freq:"},
        {{"--iq-info", "x.wav", "--iq-replay-if", "--if-hz=k\nSENTINEL27", NULL}, "--if-hz: is not a frequency"},
    };

    int rc = 0;
    static char out[8192];
    static char err[8192];
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int exit_rc = 0;
        const int prc = parse_value_case(cases[i].args, &exit_rc, out, sizeof out, err, sizeof err, NULL);
        if (prc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, cases[i].want) == NULL
            || strstr(err, "SENTINEL") != NULL || strstr(out, "SENTINEL") != NULL) {
            DSD_FPRINTF(stderr, "FAIL: echo case %zu: rc=%d exit=%d\nstdout:\n%s\nstderr:\n%s\n", i, prc, exit_rc, out,
                        err);
            rc = 1;
        }
    }
    const char* const printable[] = {"-U", "70000", NULL};
    int exit_rc = 0;
    const int prc = parse_value_case(printable, &exit_rc, out, sizeof out, err, sizeof err, NULL);
    if (prc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, "Invalid -U value \"70000\"") == NULL) {
        DSD_FPRINTF(stderr, "FAIL: -U 70000 not quoted: rc=%d exit=%d\n%s\n", prc, exit_rc, err);
        rc = 1;
    }
    return rc;
}

/* Issue #1037: the parser keeps an -o value with its scheme in lower case (-o NULL is the null output "null",
   -o Pulse:Sink the Pulse sink "Sink"), so every later reader of audio_out_dev reads one form. Before, both were kept as
   typed, and readers that matched the lower-case scheme took neither. */
static int
test_output_scheme_kept_in_lower_case(void) {
    static const struct {
        const char* value;
        const char* want;
    } cases[] = {
        {"NULL", "null"},
        {"Pulse:Sink", "pulse:Sink"},
        {"UDP:127.0.0.1:23456", "udp:127.0.0.1:23456"},
        {"null", "null"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char arg0[] = "dsd-neo";
        char arg1[] = "-o";
        char arg2[64];
        DSD_SNPRINTF(arg2, sizeof arg2, "%s", cases[i].value);
        char* argv[] = {arg0, arg1, arg2, NULL};
        int argc_effective = 0;
        int exit_rc = 0;
        const int prc = dsd_parse_args(3, argv, opts, state, &argc_effective, &exit_rc);
        if (prc != DSD_PARSE_CONTINUE || strcmp(opts->audio_out_dev, cases[i].want) != 0) {
            DSD_FPRINTF(stderr, "FAIL: -o %s: rc=%d audio_out_dev \"%s\", want \"%s\"\n", cases[i].value, prc,
                        opts->audio_out_dev, cases[i].want);
            rc = 1;
        }
        expect_parse_opened_no_output(opts);
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
}

/* Issue #1037: an --api-token-file that cannot be read is named as given on the command line, a UTF-8 name included
   (the value check has refused a leading '-' and control characters there); DSD_NEO_API_TOKEN_FILE's value is named
   only when it may be printed. Before, the command line's UTF-8 name was left out as unprintable. */
static int
test_api_token_file_read_error_names_the_path(void) {
    api_env_clear();
    static const char k_utf8_name[] = "./\xc3\xa9t\xc3\xa9"; /* ./été, a file that does not exist */
    const char* const cli[] = {"--api", "9000", "--api-token-file", k_utf8_name, "--print-config", NULL};
    static char out[8192];
    static char err[8192];
    int exit_rc = 0;
    int prc = parse_value_case(cli, &exit_rc, out, sizeof out, err, sizeof err, NULL);
    char want[128];
    DSD_SNPRINTF(want, sizeof want, "Cannot read an API token from --api-token-file \"%s\"", k_utf8_name);
    int rc = 0;
    if (prc != DSD_PARSE_ERROR || strstr(err, want) == NULL) {
        DSD_FPRINTF(stderr, "FAIL: --api-token-file UTF-8 name: rc=%d\n%s\n", prc, err);
        rc = 1;
    }
    (void)dsd_test_setenv("DSD_NEO_API_TOKEN_FILE", "-HSENTINEL", 1);
    const char* const env[] = {"--api", "9000", NULL};
    prc = parse_value_case(env, &exit_rc, out, sizeof out, err, sizeof err, NULL);
    if (prc != DSD_PARSE_ERROR
        || strstr(err, "Cannot read an API token from DSD_NEO_API_TOKEN_FILE (expected one line of 1 to") == NULL
        || strstr(err, "SENTINEL") != NULL || strstr(out, "SENTINEL") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: DSD_NEO_API_TOKEN_FILE dash value: rc=%d\n%s\n", prc, err);
        rc = 1;
    }
    api_env_clear();
    return rc;
}

/* Issue #1027: every selector that writes a timing records the symbol rate it is a timing for, from a state that
   records another. Auto and TDMA keep a base pair already at 48 kHz, and the analog monitors write no timing, so
   those leave the record as it was. TETRA runs on a symbol capture. */
static int
test_cli_selectors_record_their_symbol_rate(void) {
    static const struct {
        const char* arg;
        const char* input; /* -i, or NULL */
        int want_symbol_rate_hz;
    } k_cases[] = {
        {"-fa", NULL, 1234}, {"-fA", NULL, 1234}, {"-fd", NULL, 4800},           {"-fx", NULL, 4800},
        {"-ft", NULL, 1234}, {"-f1", NULL, 4800}, {"-f2", NULL, 6000},           {"-fs", NULL, 4800},
        {"-fr", NULL, 4800}, {"-fi", NULL, 2400}, {"-fn", NULL, 4800},           {"-fy", NULL, 4800},
        {"-fm", NULL, 2400}, {"-fz", NULL, 4800}, {"-fp", NULL, 9600},           {"-fh", NULL, 9600},
        {"-fH", NULL, 9600}, {"-fe", NULL, 9600}, {"-fE", NULL, 9600},           {"-m2", NULL, 6000},
        {"-m3", NULL, 4800}, {"-m4", NULL, 6000}, {"-fT", "capture.sym", 18000},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!opts || !state) {
            free(opts);
            free(state);
            DSD_FPRINTF(stderr, "out of memory\n");
            return 1;
        }
        initOpts(opts);
        initState(state);
        state->symbol_timing_symbol_rate_hz = 1234;

        char arg0[] = "dsd-neo";
        char arg1[8];
        DSD_SNPRINTF(arg1, sizeof arg1, "%s", k_cases[i].arg);
        char arg2[] = "-i";
        char arg3[32];
        DSD_SNPRINTF(arg3, sizeof arg3, "%s", k_cases[i].input != NULL ? k_cases[i].input : "");
        char* argv[] = {arg0, arg1, NULL, NULL, NULL};
        int argc = 2;
        if (k_cases[i].input != NULL) {
            argv[argc++] = arg2;
            argv[argc++] = arg3;
        }
        int argc_effective = 0;
        int exit_rc = -1;
        const int parsed = dsd_parse_args(argc, argv, opts, state, &argc_effective, &exit_rc);
        if (parsed != DSD_PARSE_CONTINUE || state->symbol_timing_symbol_rate_hz != k_cases[i].want_symbol_rate_hz) {
            DSD_FPRINTF(stderr, "FAIL: %s: rc=%d, records %d symbols/s at %d/%d, want %d\n", k_cases[i].arg, parsed,
                        state->symbol_timing_symbol_rate_hz, state->samplesPerSymbol, state->symbolCenter,
                        k_cases[i].want_symbol_rate_hz);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_default_decoder_set_is_auto();
    rc |= test_pulse_device_names_through_the_cli();
    rc |= test_modulation_lock_holds_in_either_order();
    rc |= test_api_options();
    rc |= test_m17_encoder_digital_output_rates();
    rc |= test_explicit_source_monitor_survives_mode_selectors();
    rc |= test_force_conflicts_and_explicit_off_options();
    rc |= test_help_returns_one_shot_and_does_not_exit();
    rc |= test_invalid_option_returns_error_and_does_not_exit();
    rc |= test_folder_options_refuse_paths_that_do_not_fit();
    rc |= test_path_options_refuse_paths_that_do_not_fit();
    rc |= test_repeated_channel_map_is_refused();
    rc |= test_config_channel_map_and_one_cli_channel_map_are_accepted();
    rc |= test_unknown_option_returns_error_and_does_not_exit();
    rc |= test_frontend_terminal_option_sets_terminal_kind();
    rc |= test_tetra_network_options();
    rc |= test_analog_monitor_defaults_and_gain();
    rc |= test_digital_gain_option();
    rc |= test_filter_bitmap_parser();
    rc |= test_N_short_option_enables_terminal_frontend();
    rc |= test_frontend_native_alias_selects_equivalent_headless_frontend();
    rc |= test_compatibility_short_options_use_current_facilities();
    rc |= test_numeric_options_reject_trailing_junk();
    rc |= test_rigctl_port_range();
    rc |= test_tg_hold_range();
    rc |= test_H_loads_aes256_key_for_both_slots();
    rc |= test_H_zero_key_arms_dmr_decryption();
    rc |= test_H_loading_is_silent_with_or_without_show_keys();
    rc |= test_b_loads_basic_privacy_key_and_unmutes_dmr();
    rc |= test_b_zero_key_arms_dmr_decryption();
    rc |= test_b_accepts_basic_privacy_table_max();
    rc |= test_2_refuses_tyt_basic_privacy_key_past_16_bits();
    rc |= test_1_loads_rc4_key_for_both_slots_and_allows_spaces();
    rc |= test_1_loads_rc4_key_allows_0x_prefix();
    rc |= test_R_loads_nxdn_scrambler_key_and_disables_keyloader();
    rc |= test_nxdn_pn95_seed_option_matches_reference_bounds();
    rc |= test_bootstrap_treats_lone_ini_as_config();
    rc |= test_bootstrap_accepts_explicit_config_path_outside_cwd();
    rc |= test_bootstrap_config_trunking_preserves_terminal_frontend();
    rc |= test_bootstrap_config_trunking_preserves_N_terminal_alias();
    rc |= test_bootstrap_missing_explicit_config_keeps_autosave_path();
    rc |= test_bootstrap_unloadable_config_turns_autosave_off();
    rc |= test_bootstrap_config_chain_loads_and_saves_one_file();
    rc |= test_bootstrap_validate_config_expands_the_path_once();
    rc |= test_bootstrap_no_autosave_through_a_session_variable();
    rc |= test_bootstrap_rejects_a_config_path_the_autosave_cannot_keep();
    rc |= test_bootstrap_rejects_too_long_explicit_config_path();
    rc |= test_bootstrap_guard_rejects_invalid_arguments();
    rc |= test_bootstrap_validate_config_accepts_external_path();
    rc |= test_bootstrap_validate_config_runs_despite_refused_env_config();
    rc |= test_bootstrap_validate_config_strict_warning_exits_two();
    rc |= test_bootstrap_warns_unreachable_names();
    rc |= test_bootstrap_validate_config_reports_trunk_scan_diagnostics();
    rc |= test_bootstrap_validate_config_rejects_invalid_included_versions();
    rc |= test_bootstrap_list_profiles_accepts_external_config_path();
    rc |= test_bootstrap_list_profiles_reports_empty_config();
    rc |= test_bootstrap_print_config_normalizes_soapy_shorthand();
    rc |= test_bootstrap_profile_preserves_trunking_with_ncurses_cli();
    rc |= test_bootstrap_inherited_trunk_scan_preserves_ui_only_short_options();
    rc |= test_bootstrap_inherited_trunk_scan_disables_after_terminator();
    rc |= test_bootstrap_inherited_trunk_scan_ignores_api_token_text();
    rc |= test_bootstrap_inherited_trunk_scan_allows_cli_channel_map();
    rc |= test_bootstrap_inherited_trunk_scan_allows_cli_p25_bandplan();
    rc |= test_bootstrap_inherited_trunk_scan_disables_for_positional_input();
    rc |= test_bootstrap_inherited_trunk_scan_disables_for_long_only_runtime_mode();
    rc |= test_bootstrap_inherited_trunk_scan_preserves_timing_overrides();
    rc |= test_bootstrap_config_one_shots_skip_trunk_scan_runtime_validation();
    rc |= test_bootstrap_profile_disables_autosave();
    rc |= test_bootstrap_missing_profile_errors_without_applying_config_or_cli();
    rc |= test_bootstrap_cli_call_alert_restores_all_config_filtered_events();
    rc |= test_r_playback_optind_is_first_file_regardless_of_option_order();
    rc |= test_per_call_wav_flag_opens_nothing_while_parsing();
    rc |= test_per_call_and_static_wav_flags_refuse_each_other();
    rc |= test_cli_wav_mode_overrides_the_ini_recording_mode();
    rc |= test_wav_journal_keeps_uploads_and_the_delete_option();
    rc |= test_open_mbe_missing_file_leaves_stream_null();
    rc |= test_sdrtrunk_json_forced_dmr_algid_uses_talkgroup_key();
    rc |= test_rdio_long_options_parse();
    rc |= test_frame_log_long_option_parse();
    rc |= test_wav_journal_long_option_parse();
    rc |= test_record_unknown_only_long_option_parse();
    rc |= test_p25_sm_log_long_option_parse();
    rc |= test_dmr_debug_burst_long_option_parse();
    rc |= test_show_keys_long_option_parse();
    rc |= test_show_keys_after_option_terminator_remains_positional();
    rc |= test_input_source_soapy_roundtrip();
    rc |= test_input_source_soapy_args_roundtrip();
    rc |= test_input_source_rtl_roundtrip();
    rc |= test_input_source_rtltcp_roundtrip();
    rc |= test_scan_voice_long_options_parse();
    rc |= test_scan_voice_rejects_ms_values_outside_range();
    rc |= test_bootstrap_inherited_scan_voice_preserves_timing_overrides();
    rc |= test_scan_max_visit_long_option_parses();
    rc |= test_scan_max_visit_rejects_ms_values_outside_range();
    rc |= test_scan_max_visit_boundary_and_off_values_parse();
    rc |= test_scan_max_visit_warns_without_scan_mode();
    rc |= test_scan_option_warnings_name_their_source();
    rc |= test_scan_skip_silent_cli_and_ini();
    rc |= test_scan_skip_silent_ms_parses();
    rc |= test_scan_skip_silent_ms_refuses_values_outside_range();
    rc |= test_scan_flags_are_in_the_trunking_help_section();
    rc |= test_bootstrap_inherited_trunk_scan_preserves_max_visit_override();
    rc |= test_squelch_option();
    rc |= test_squelch_analog_default_option();
    rc |= test_nfm_bandwidth_long_option_parses();
    rc |= test_nfm_bandwidth_rejects_invalid_values();
    rc |= test_tone_filter_options_parse();
    rc |= test_tone_filter_options_refused();
    rc |= test_tone_filter_warns_outside_the_fm_monitor();
    rc |= test_tone_filter_warns_on_scan_lists();
    rc |= test_nfm_bandwidth_warns_on_pcm_input();
#ifdef USE_RADIO
    rc |= test_nfm_bandwidth_quiet_on_iq_replay();
    rc |= test_bootstrap_replay_saves_the_loaded_input();
    rc |= test_iq_stream_refuses_tuning_options();
    rc |= test_if_audio_refuses_tuning_options();
    rc |= test_bootstrap_refuses_config_tuning_on_iq_stream();
    rc |= test_fixed_stream_refusals_keep_the_iq_stream_wording();
    rc |= test_fixed_stream_timing_ignores_the_file_rate();
#endif
    rc |= test_bootstrap_refuses_config_iq_stream_without_spec();
    rc |= test_bootstrap_refuses_config_file_path_input_spec();
    rc |= test_iq_stream_spec_on_the_command_line();
    rc |= test_if_audio_spec_on_the_command_line();
    rc |= test_if_settings_refused_before_outputs();
    rc |= test_bootstrap_analog_config_and_cli_override();
    rc |= test_input_source_tcp_ipv4_roundtrip();
    rc |= test_trunk_scan_long_options_parse();
    rc |= test_trunk_scanner_option_order();
    rc |= test_trunk_scan_api_token_is_not_a_one_shot();
    rc |= test_trunk_scan_still_refuses_scanner_after_trunk();
    rc |= test_trunk_scan_conflicts_with_scanner_mode();
    rc |= test_trunk_scan_rejects_global_channel_map();
    rc |= test_trunk_scan_cli_clears_inherited_channel_map();
    rc |= test_trunk_scan_lists_accumulate_in_order();
    rc |= test_trunk_scan_lists_refusals();
    rc |= test_trunk_scan_hold_is_stored();
    rc |= test_trunk_scan_hold_refusals();
    rc |= test_trunk_scan_hold_starts_empty();
    rc |= test_trunk_scan_hold_id_is_never_an_option();
    rc |= test_bootstrap_trunk_scan_hold();
    rc |= test_bootstrap_trunk_scan_lists_from_config_and_cli();
    rc |= test_trunk_scan_inherited_state_rejects_invalid_runtime_combinations();
    rc |= test_src_csv_long_option_parse();
    rc |= test_src_csv_missing_file_returns_error();
    rc |= test_src_csv_missing_value_returns_error();
    rc |= test_dmr_chan_overrides_long_option_parse();
    rc |= test_dmr_chan_overrides_last_wins();
    rc |= test_profile_value_is_a_value();
    rc |= test_dmr_chan_overrides_refusals();
    rc |= test_dmr_chan_overrides_value_is_not_an_option();
    rc |= test_file_option_values_are_not_options();
    rc |= test_src_csv_allowed_with_trunk_scan();
    rc |= test_p25_bandplan_manual_identity();
    rc |= test_p25_bandplan_long_option_parse();
    rc |= test_p25_bandplan_missing_file_returns_error();
    rc |= test_p25_bandplan_missing_value_returns_error();
    rc |= test_p25_bandplan_rejects_trunk_scan();
    rc |= test_trunk_scan_cli_clears_inherited_p25_bandplan();
    rc |= test_trunk_scan_inherited_state_rejects_inherited_p25_bandplan();
    rc |= test_p25_bandplan_export_long_option_parse();
    rc |= test_p25_bandplan_export_rejects_empty_and_missing_value();
    rc |= test_trunk_scan_rejects_ms_values_outside_range();
    rc |= test_iq_capture_long_options_parse();
    rc |= test_iq_capture_format_auto_parses();
    rc |= test_iq_capture_missing_value_returns_error();
    rc |= test_iq_capture_format_missing_value_returns_error();
    rc |= test_iq_capture_max_mb_missing_value_returns_error();
    rc |= test_iq_capture_max_mb_rejects_invalid_values();
    rc |= test_symbol_capture_format_missing_value_returns_error();
    rc |= test_symbol_capture_format_aliases_use_canonical_writer();
    rc |= test_symbol_capture_format_rejects_unknown_value();
    rc |= test_iq_replay_long_options_parse();
    rc |= test_iq_replay_configures_recorded_gain();
    rc |= test_iq_replay_audio_classifier_respects_radio_guard();
    rc |= test_iq_replay_rate_missing_value_returns_error();
    rc |= test_real_if_missing_values_return_errors();
    rc |= test_real_if_option_refusals();
    rc |= test_real_if_options_parse();
    rc |= test_iq_info_returns_one_shot(0); /* Explicit metadata path. */
    rc |= test_iq_info_returns_one_shot(1); /* Explicit data path. */
    rc |= test_iq_info_returns_one_shot(2); /* Bare capture name. */
    rc |= test_iq_info_missing_value_returns_error();
    rc |= test_iq_replay_capture_conflict_returns_error();
    rc |= test_iq_replay_missing_value_returns_error();
    rc |= test_rtl_udp_control_long_option_parse();
    rc |= test_rtl_udp_control_missing_port_returns_error();
    rc |= test_rtl_udp_control_bind_long_option_parse();
    rc |= test_rtl_udp_control_invalid_bind_returns_error();
    rc |= test_rtl_udp_control_rejects_malformed_numeric_binds();
    rc |= test_rtl_udp_control_port_too_large_returns_error();
    rc |= test_rtl_udp_control_bind_missing_value_returns_error();
    rc |= test_iq_replay_equals_form_keeps_full_path();
    rc |= test_lrrp_extra_port_long_option_parse();
    rc |= test_lrrp_extra_port_rejects_invalid_values();
    rc |= test_lrrp_extra_port_rejects_ninth_port();
    rc |= test_lrrp_extra_port_missing_value_returns_error();
    rc |= test_lrrp_extra_port_cli_replaces_config_list();
    rc |= test_dmr_udp_comp_port_long_option_parse();
    rc |= test_dmr_udp_comp_port_rejects_invalid_values();
    rc |= test_dmr_udp_comp_port_rejects_conflicting_port();
    rc |= test_dmr_udp_comp_port_cli_replaces_config_map();
    rc |= test_dmr_udp_comp_port_missing_value_returns_error();
    rc |= test_dmr_baofeng_pc5_long_option_parse();
    rc |= test_dmr_baofeng_pc5_256_long_option_uses_ascii_hex_key();
    rc |= test_dmr_csi_ee72_long_option_parse();
    rc |= test_dmr_vertex_ks_csv_long_option_parse();
    rc |= test_dmr_vertex_ks_csv_long_option_rejects_malformed_csv();
    rc |= test_dmr_tg_key_csv_long_option_parse();
    rc |= test_dmr_tg_key_csv_long_option_rejects_malformed_csv();
    rc |= test_dmr_force_algid_long_option_parse();
    rc |= test_dmr_force_algid_long_option_rejects_invalid_value();
    rc |= test_m17_signature_public_key_long_option_parse();
    rc |= test_m17_signature_public_key_accepts_lowercase_spaced_hex();
    rc |= test_m17_signature_public_key_long_option_rejects_invalid_value();
    rc |= test_m17_signature_public_key_missing_value_returns_error();
    rc |= test_dmr_baofeng_pc5_long_option_rejects_invalid_key();
    rc |= test_f_auto_preset_applies_cli_profile();
    rc |= test_f_ysf_preset_applies_cli_profile();
    rc |= test_f_dpmr_and_m17_presets_match_documented_letters();
    rc |= test_f_edacs_presets_match_reference_modes();
    rc |= test_f_provoice_after_edacs_selects_no_addressing();
    rc |= test_f_edacs_autosave_reloads_its_addressing();
    rc |= test_f_session_predicates_follow_the_cli();
    rc |= test_f_manual_selectors_leave_analog_monitor();
    rc |= test_f_am_preset_on_iq_inputs();
    rc |= test_f_am_refused_on_pcm_input();
    rc |= test_f_tetra_needs_iq_or_symbols();
    rc |= test_f_unknown_selector_refused();
    rc |= test_f_manual_selectors_leave_am();
    rc |= test_f_manual_selectors_replace_tetra();
    rc |= test_am_bandwidth_option();
    rc |= test_analog_record_max_gap_option();
    rc |= test_analog_record_preroll_option();
    rc |= test_rdio_analog_options();
    rc |= test_rdio_unknown_talkgroup_option();
    rc |= test_bootstrap_rdio_unknown_talkgroup_cli_over_ini();
    rc |= test_bootstrap_rdio_system_by_frequency_cli_over_ini();
    rc |= test_help_describes_recording_options();
    rc |= test_value_options_refuse_a_missing_value();
    rc |= test_wide_values_clamp_before_narrowing();
    rc |= test_rdio_system_id_range();
    rc |= test_enum_options_checked_per_occurrence();
    rc |= test_print_config_leaves_out_credentials();
    rc |= test_dmr_hytera_ota_key_option();
    rc |= test_bootstrap_steps_over_option_values();
    rc |= test_key_profile_ref_through_the_parser();
    rc |= test_bootstrap_config_read_error_reported();
    rc |= test_bootstrap_profile_needs_a_config();
    rc |= test_bootstrap_profile_validates_its_own_config();
    rc |= test_bootstrap_profile_load_failures_said();
    rc |= test_bootstrap_one_shots_read_the_loaded_files();
    rc |= test_bootstrap_profile_lists_say_what_they_leave_out();
    rc |= test_bootstrap_refused_device_name_stops_the_start();
    rc |= test_bootstrap_config_if_audio_refusals();
    rc |= test_print_config_checks_the_if_input();
    rc |= test_replay_ignores_the_configs_live_if();
    rc |= test_overridden_if_endpoint_keeps_receive_settings();
    rc |= test_rdio_credentials_too_long_refused();
    rc |= test_rejected_long_option_value_not_echoed();
    rc |= test_config_am_on_pcm_input_falls_back();
    rc |= test_f_fr_restores_single_slot_mono_preset();
    rc |= test_f_dmr_preset_selects_gfsk();
    rc |= test_saved_radio_preset_clears_previous_modulation_lock();
    rc |= test_mg_before_f_dmr_keeps_gfsk_lock();
    rc |= test_mc_before_f_dmr_preserves_c4fm_lock();
    rc |= test_bootstrap_config_file_rate_survives_cli_provoice_preset();
    rc |= test_bootstrap_compact_s_rate_override_clears_config_file_rate();
    rc |= test_s_8000_keeps_valid_symbol_timing_for_provoice();
    rc |= test_m2_low_rate_preserves_p25p2_profile();
    rc |= test_standalone_m3_marks_manual_p25p2_c4fm_path();
    rc |= test_cli_selectors_record_their_symbol_rate();
    rc |= test_m3_override_survives_file_rate_rescale_after_f2();
    rc |= test_start_symbol_timing_follows_the_input();
    rc |= test_start_symbol_timing_controls();
    rc |= test_start_symbol_timing_under_a_replay_request();
    rc |= test_start_symbol_timing_on_a_reused_state();
    rc |= test_bootstrap_config_file_rate_rescales_manual_m3_override();
    rc |= test_bootstrap_cli_pulse_override_ignores_config_file_rate_timing();
    rc |= test_bootstrap_cli_file_override_ignores_config_file_rate_timing();
    rc |= test_bootstrap_cli_file_override_uses_cli_rate_for_headerless_open();
    rc |= test_bootstrap_cli_rate_override_uses_cli_rate_for_headerless_open();
    rc |= test_F_relaxes_crc_and_notice_omits_nxdn();
    rc |= test_strict_crc_over_F_says_no_relaxation();
    rc |= test_X_seed_is_hand_set();
    rc |= test_tg_lockout_persistence_flags();
    rc |= test_rtl_list_flag();
    rc |= test_bootstrap_refuses_dash_config_file_path();
    rc |= test_X_takes_eleven_hex_digits_only();
    rc |= test_refused_value_echo_is_printable_only();
    rc |= test_output_scheme_kept_in_lower_case();
    rc |= test_api_token_file_read_error_names_the_path();
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
