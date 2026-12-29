// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * Option values the parser refuses rather than takes or ignores (issue #931): --rdio-api-url without its URL, a -m or
 * -x letter it does not know, and a -M string that is not M17 user data. Also the help text those options print.
 * Numbers (issue #1037 part 2): each numeric option's every occurrence is checked against its range before anything
 * runs, and an accepted value reaches the runtime config as given.
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/config_schema.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <errno.h>
#include <fenv.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "locale_test_support.h"
#include "test_env.h"
#include "test_support.h"

#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
#include <xmmintrin.h>
#endif

#define CLI_VALUES_ARGS_MAX 14

/* The decoder libraries call noCarrier(); this test runs no decoder. */
#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

void
noCarrier(dsd_opts* opts, dsd_state* state) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)state;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif

static int
read_file_to_buffer(const char* path, char* out, size_t out_size) {
    out[0] = '\0';
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    const size_t nread = fread(out, 1, out_size - 1U, fp);
    const int failed = ferror(fp);
    fclose(fp);
    out[nread] = '\0';
    return failed ? -1 : 0;
}

/* What one call printed: stdout into @p out, stderr into @p err. */
typedef struct {
    char out[65536];
    char err[8192];
    char out_path[DSD_TEST_PATH_MAX];
    int saved_stdout;
    dsd_test_capture_stderr cap;
} cli_capture;

static int
cli_capture_begin(cli_capture* c) {
    c->out[0] = '\0';
    c->err[0] = '\0';
    const int fd = dsd_test_mkstemp(c->out_path, sizeof c->out_path, "runtime_cli_values_out");
    if (fd < 0) {
        return -1;
    }
    (void)fflush(stdout);
    c->saved_stdout = dsd_dup(DSD_STDOUT_FILENO);
    if (c->saved_stdout < 0 || dsd_dup2(fd, DSD_STDOUT_FILENO) < 0) {
        if (c->saved_stdout >= 0) {
            dsd_close(c->saved_stdout);
        }
        dsd_close(fd);
        (void)dsd_remove_file(c->out_path);
        return -1;
    }
    dsd_close(fd);
    if (dsd_test_capture_stderr_begin(&c->cap, "runtime_cli_values") != 0) {
        (void)dsd_dup2(c->saved_stdout, DSD_STDOUT_FILENO);
        dsd_close(c->saved_stdout);
        (void)dsd_remove_file(c->out_path);
        return -1;
    }
    return 0;
}

static int
cli_capture_end(cli_capture* c) {
    int rc = dsd_test_capture_stderr_end(&c->cap) == 0 ? 0 : -1;
    (void)fflush(stdout);
    (void)dsd_dup2(c->saved_stdout, DSD_STDOUT_FILENO);
    dsd_close(c->saved_stdout);
    if (rc == 0 && dsd_test_capture_stderr_read(&c->cap, c->err, sizeof c->err) != 0) { /* deletes the capture */
        rc = -1;
    }
    if (rc == 0 && read_file_to_buffer(c->out_path, c->out, sizeof c->out) != 0) {
        rc = -1;
    }
    (void)dsd_remove_file(c->cap.path);
    (void)dsd_remove_file(c->out_path);
    return rc;
}

/* One dsd_parse_args() of @p args (NULL-terminated, program name first) on options seeded by @p seed (NULL: defaults). */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    dsd_opts* before; /* the options as seeded, before the parse */
    int rc;
    int exit_rc;
    cli_capture cap;
} cli_run;

typedef void (*cli_seed_fn)(dsd_opts* opts);

static void
cli_free(cli_run* run) {
    freeState(run->state);
    free(run->opts);
    free(run->state);
    free(run->before);
}

static int
cli_parse(const char* const* args, cli_seed_fn seed, cli_run* run) {
    DSD_MEMSET(run, 0, sizeof(*run));
    run->opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    run->state = (dsd_state*)calloc(1, sizeof(dsd_state));
    run->before = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    if (!run->opts || !run->state || !run->before) {
        free(run->opts);
        free(run->state);
        free(run->before);
        return -1;
    }
    initOpts(run->opts);
    initState(run->state);
    if (seed) {
        seed(run->opts);
    }
    DSD_MEMCPY(run->before, run->opts, sizeof(dsd_opts));
    static char storage[CLI_VALUES_ARGS_MAX][DSD_TEST_PATH_MAX];
    char* argv[CLI_VALUES_ARGS_MAX + 1] = {NULL};
    int argc = 0;
    for (; argc < CLI_VALUES_ARGS_MAX && args[argc] != NULL; argc++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[argc]);
        argv[argc] = storage[argc];
    }
    int argc_effective = 0;
    run->exit_rc = -1;
    if (cli_capture_begin(&run->cap) != 0) {
        cli_free(run);
        return -1;
    }
    run->rc = dsd_parse_args(argc, argv, run->opts, run->state, &argc_effective, &run->exit_rc);
    if (cli_capture_end(&run->cap) != 0) {
        cli_free(run);
        return -1;
    }
    return 0;
}

/* A run refused with exit code 1, its stderr holding @p want. */
static int
cli_refused(const char* what, const cli_run* run, const char* want) {
    if (run->rc == DSD_PARSE_ERROR && run->exit_rc == 1 && strstr(run->cap.err, want) != NULL) {
        return 0;
    }
    DSD_FPRINTF(stderr, "%s: rc=%d exit_rc=%d (want refused with \"%s\")\n%s\n", what, run->rc, run->exit_rc, want,
                run->cap.err);
    return 1;
}

static void
seed_rdio(dsd_opts* opts) {
    DSD_SNPRINTF(opts->rdio_api_url, sizeof opts->rdio_api_url, "%s", "http://seeded.invalid:8080");
    opts->rdio_api_delete_after_upload = 0;
}

/* --rdio-api-url always needs its URL. Given last it says so (issue #756); with an empty value, or followed by an
   argument starting with '-' (another option, `--`, or a scheme-less URL whose user name starts with '-', which is
   written with its http://), it is refused too, rather than taking that word as the endpoint and dropping the option
   it is. The URL already set stays, and the refusal never prints the value. */
static int
test_rdio_api_url_refuses_a_missing_url(void) {
    static const struct {
        const char* value;
        const char* want;
    } cases[] = {
        {"", "--rdio-api-url requires a URL, not an empty value"},
        {"-P", "--rdio-api-url requires a URL, not an argument starting with '-'"},
        {"--x-unknown", "--rdio-api-url requires a URL, not an argument starting with '-'"},
        {"--", "--rdio-api-url requires a URL, not an argument starting with '-'"},
        /* An option the parser knows: the structural check refuses it first (issue #1037). */
        {"--rdio-api-delete-after-upload", "--rdio-api-url needs a value, but an option follows it"},
        {"--print-config", "--rdio-api-url needs a value, but an option follows it"},
        {"-SENTINELPW@host.invalid", "--rdio-api-url requires a URL, not an argument starting with '-'"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", "--rdio-api-url", cases[i].value, NULL};
        cli_run run;
        if (cli_parse(args, seed_rdio, &run) != 0) {
            return 1;
        }
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "--rdio-api-url \"%s\"", cases[i].value);
        rc |= cli_refused(what, &run, cases[i].want);
        if (strcmp(run.opts->rdio_api_url, "http://seeded.invalid:8080") != 0
            || run.opts->rdio_api_delete_after_upload) {
            DSD_FPRINTF(stderr, "%s changed a setting: url \"%s\" delete=%d\n", what, run.opts->rdio_api_url,
                        run.opts->rdio_api_delete_after_upload);
            rc = 1;
        }
        if (strstr(run.cap.err, "SENTINELPW") != NULL || strstr(run.cap.out, "SENTINELPW") != NULL) {
            DSD_FPRINTF(stderr, "%s echoed its value\n", what);
            rc = 1;
        }
        cli_free(&run);
    }
    return rc;
}

/* Each occurrence is checked where it stands: a refused one is not rescued by a good one before or after it. */
static int
test_rdio_api_url_every_occurrence_is_checked(void) {
    static const char* const orders[][6] = {
        {"dsd-neo", "--rdio-api-url", "-P", "--rdio-api-url", "http://good.invalid", NULL},
        {"dsd-neo", "--rdio-api-url", "http://good.invalid", "--rdio-api-url", "", NULL},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof orders / sizeof orders[0]; i++) {
        cli_run run;
        if (cli_parse(orders[i], seed_rdio, &run) != 0) {
            return 1;
        }
        rc |= cli_refused(i == 0 ? "a refused URL then a good one" : "a good URL then a refused one", &run,
                          "--rdio-api-url requires a URL");
        if (strcmp(run.opts->rdio_api_url, "http://seeded.invalid:8080") != 0) {
            DSD_FPRINTF(stderr, "order %zu: url \"%s\"\n", i, run.opts->rdio_api_url);
            rc = 1;
        }
        cli_free(&run);
    }

    /* A URL, with or without a scheme, is taken, and the option after it is still read as one. */
    static const char* const good[] = {"127.0.0.1:3000", "http://user:pw@rdio.invalid:3000/", "https://rdio.invalid"};
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        const char* const args[] = {"dsd-neo", "--rdio-api-url", good[i], "--rdio-api-delete-after-upload", NULL};
        cli_run run;
        if (cli_parse(args, seed_rdio, &run) != 0) {
            return 1;
        }
        if (run.rc != DSD_PARSE_CONTINUE || strcmp(run.opts->rdio_api_url, good[i]) != 0
            || run.opts->rdio_api_delete_after_upload != 1 || strstr(run.cap.err, "pw@") != NULL
            || strstr(run.cap.err, "NOTICE: Rdio API URL configured") == NULL) {
            DSD_FPRINTF(stderr, "--rdio-api-url %s: rc=%d url \"%s\" delete=%d\n%s\n", good[i], run.rc,
                        run.opts->rdio_api_url, run.opts->rdio_api_delete_after_upload, run.cap.err);
            rc = 1;
        }
        cli_free(&run);
    }
    return rc;
}

/* Leaving the option out keeps the config file's rdio_api_url; a refused option does not run --print-config. */
static int
test_rdio_api_url_left_out_keeps_the_config(void) {
    char ini_path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(ini_path, sizeof ini_path, "runtime_cli_values_ini");
    if (fd < 0) {
        return 1;
    }
    FILE* fp = dsd_test_fdopen(fd, "w");
    if (!fp) {
        dsd_close(fd);
        (void)dsd_remove_file(ini_path);
        return 1;
    }
    fputs("[recording]\nrdio_api_url = \"http://ini-endpoint.invalid:8080\"\n", fp);
    fclose(fp);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);

    static const struct {
        const char* args[4];
        int argc;
        int want_boot;
        const char* want_url;
    } cases[] = {
        {{"dsd-neo", "--config", "{ini}", NULL}, 3, DSD_BOOTSTRAP_CONTINUE, "http://ini-endpoint.invalid:8080"},
        {{"dsd-neo", "--config", "{ini}", "--rdio-api-url"}, 4, DSD_BOOTSTRAP_ERROR, NULL},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        cli_capture cap;
        if (!opts || !state || cli_capture_begin(&cap) != 0) {
            free(opts);
            free(state);
            (void)dsd_remove_file(ini_path);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char storage[4][DSD_TEST_PATH_MAX];
        char* argv[5] = {NULL};
        for (int a = 0; a < cases[i].argc; a++) {
            DSD_SNPRINTF(storage[a], sizeof storage[a], "%s",
                         strcmp(cases[i].args[a], "{ini}") == 0 ? ini_path : cases[i].args[a]);
            argv[a] = storage[a];
        }
        int argc_effective = 0;
        int exit_rc = -1;
        const int boot = dsd_runtime_bootstrap(cases[i].argc, argv, opts, state, &argc_effective, &exit_rc);
        if (cli_capture_end(&cap) != 0 || boot != cases[i].want_boot
            || (cases[i].want_url && strcmp(opts->rdio_api_url, cases[i].want_url) != 0)
            || (!cases[i].want_url && exit_rc != 1)) {
            DSD_FPRINTF(stderr, "config case %zu: boot=%d exit=%d url \"%s\"\n%s\n", i, boot, exit_rc,
                        opts->rdio_api_url, cap.err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
    }
    (void)dsd_remove_file(ini_path);
    return rc;
}

static void
seed_modulation(dsd_opts* opts) {
    opts->mod_p25p2_c4fm = 1;
    opts->mod_p25p2_profile_lock = 1;
    opts->mod_c4fm = 0;
    opts->mod_qpsk = 1;
    opts->mod_gfsk = 0;
    opts->mod_cli_lock = 1;
    opts->inverted_x2tdma = 1;
    opts->inverted_dmr = 0;
    opts->inverted_dpmr = 0;
    opts->inverted_m17 = 0;
}

static int
modulation_unchanged(const dsd_opts* a, const dsd_opts* b) {
    return a->mod_p25p2_c4fm == b->mod_p25p2_c4fm && a->mod_p25p2_profile_lock == b->mod_p25p2_profile_lock
           && a->mod_c4fm == b->mod_c4fm && a->mod_qpsk == b->mod_qpsk && a->mod_gfsk == b->mod_gfsk
           && a->mod_cli_lock == b->mod_cli_lock && a->inverted_x2tdma == b->inverted_x2tdma
           && a->inverted_dmr == b->inverted_dmr && a->inverted_dpmr == b->inverted_dpmr
           && a->inverted_m17 == b->inverted_m17;
}

/* -m and -x take one of their letters. Any other, or none, is refused before the option touches a setting: -m used to
   clear the P25p2 C4FM profile and its lock first, then ignore the letter. The refusal does not echo the value. */
static int
test_letter_choices_refuse_unknown_letters(void) {
    static const struct {
        const char* option;
        const char* value;
        const char* want;
    } refused[] = {
        {"-m", "z", "-m takes one of a, c, g, q, 2, 3 or 4"},
        {"-m", "", "-m takes one of a, c, g, q, 2, 3 or 4"},
        {"-m", "5", "-m takes one of a, c, g, q, 2, 3 or 4"},
        {"-m", "-SENTINEL", "-m takes one of a, c, g, q, 2, 3 or 4"},
        {"-m", "25", "-m takes one of a, c, g, q, 2, 3 or 4"},
        {"-m", "qq", "-m takes one of a, c, g, q, 2, 3 or 4"},
        {"-x", "q", "-x takes one of x, r, d or z"},
        {"-x", "", "-x takes one of x, r, d or z"},
        {"-x", "SENTINEL", "-x takes one of x, r, d or z"},
        {"-x", "dmr", "-x takes one of x, r, d or z"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        const char* const args[] = {"dsd-neo", refused[i].option, refused[i].value, NULL};
        cli_run run;
        if (cli_parse(args, seed_modulation, &run) != 0) {
            return 1;
        }
        char what[64];
        DSD_SNPRINTF(what, sizeof what, "%s \"%s\"", refused[i].option, refused[i].value);
        rc |= cli_refused(what, &run, refused[i].want);
        if (!modulation_unchanged(run.opts, run.before) || strstr(run.cap.err, "SENTINEL") != NULL) {
            DSD_FPRINTF(stderr, "%s changed a setting or echoed its value\n%s\n", what, run.cap.err);
            rc = 1;
        }
        cli_free(&run);
    }

    static const char* const accepted[] = {"-ma", "-mc", "-mg", "-mq", "-m2", "-m3", "-m4", "-xx", "-xr", "-xd", "-xz"};
    for (size_t i = 0; i < sizeof accepted / sizeof accepted[0]; i++) {
        const char* const args[] = {"dsd-neo", accepted[i], NULL};
        cli_run run;
        if (cli_parse(args, NULL, &run) != 0) {
            return 1;
        }
        /* -m3's notice says what it does: the C4FM demodulator's own timing, not 6000 sps. */
        const int notice_ok =
            strcmp(accepted[i], "-m3") != 0
            || strstr(run.cap.err, "NOTICE: C4FM demodulator with P25p2 sync, 10 samples per symbol at 48 kHz.")
                   != NULL;
        if (run.rc != DSD_PARSE_CONTINUE || !notice_ok) {
            DSD_FPRINTF(stderr, "%s: rc=%d\n%s\n", accepted[i], run.rc, run.cap.err);
            rc = 1;
        }
        cli_free(&run);
    }
    return rc;
}

/* -M takes M17 user data: M17: in any case, at most 49 bytes, kept whole. Anything else is refused, rather than
   ignored at startup (a lowercase prefix, another delimiter) or cut to 49 bytes. */
static int
test_m17_user_data_is_checked(void) {
    char longest[64];
    char too_long[64];
    DSD_SNPRINTF(longest, sizeof longest, "M17:9:SRC:%039d", 0);   /* 49 bytes */
    DSD_SNPRINTF(too_long, sizeof too_long, "M17:9:SRC:%040d", 0); /* 50 bytes */
    if (strlen(longest) != 49U || strlen(too_long) != 50U) {
        return 1;
    }

    const struct {
        const char* value;
        const char* want_refusal; /* NULL: accepted and kept whole */
    } cases[] = {
        {"M17:9:N0CALL:ALL", NULL},
        {"m17:9:n0call:all", NULL},
        {longest, NULL},
        {too_long, "-M value is longer than 49 bytes"},
        {"M17;9;N0CALL;ALL", "-M takes M17:CAN:SRC:DST[:INPUT_RATE[:VOX]]"},
        {"9:N0CALL:ALL", "-M takes M17:CAN:SRC:DST[:INPUT_RATE[:VOX]]"},
        {"", "-M takes M17:CAN:SRC:DST[:INPUT_RATE[:VOX]]"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", "-M", cases[i].value, NULL};
        cli_run run;
        DSD_MEMSET(&run, 0, sizeof run);
        if (cli_parse(args, NULL, &run) != 0) {
            return 1;
        }
        if (cases[i].want_refusal) {
            rc |= cli_refused(cases[i].value, &run, cases[i].want_refusal);
            if (run.state->m17dat[0] != '\0') {
                DSD_FPRINTF(stderr, "-M %s was stored as \"%s\"\n", cases[i].value, run.state->m17dat);
                rc = 1;
            }
        } else if (run.rc != DSD_PARSE_CONTINUE || strcmp(run.state->m17dat, cases[i].value) != 0) {
            DSD_FPRINTF(stderr, "-M %s: rc=%d stored \"%s\"\n%s\n", cases[i].value, run.rc, run.state->m17dat,
                        run.cap.err);
            rc = 1;
        }
        cli_free(&run);
    }
    return rc;
}

/* ---- Numbers (issue #1037 part 2) ---- */

/* Nonzero when @p got is not within @p tol of @p want; a NaN is never within. */
static int
num_off(double got, double want, double tol) {
    return !(fabs(got - want) <= tol);
}

static int
num_check(const char* what, int ok, const cli_run* run) {
    if (ok) {
        return 0;
    }
    if (run == NULL) {
        DSD_FPRINTF(stderr, "%s: failed\n", what);
    } else {
        DSD_FPRINTF(stderr, "%s: rc=%d exit_rc=%d\n%s\n", what, run->rc, run->exit_rc, run->cap.err);
    }
    return 1;
}

/* The helper the number assertions rest on: a NaN is never within any tolerance. */
static int
test_num_off_refuses_nan(void) {
    const double nan_value = nan("");
    if (!num_off(nan_value, 1.0, 1e9) || !num_off(1.0, nan_value, 1e9) || num_off(1.0, 1.0, 0.0)) {
        DSD_FPRINTF(stderr, "num_off() passed a NaN or failed an exact value\n");
        return 1;
    }
    return 0;
}

/* What a refused occurrence is said with (named by its option and position, never by its value), and what it must
   not leave behind: no earlier option's notice, no one-shot, no value echoed. */
static int
test_numbers_out_of_range_are_refused(void) {
    static const struct {
        const char* args[8];
        const char* says;
    } cases[] = {
        /* B1: CC grace past 30 seconds became 5 without a word; any value outside 0..30 is refused */
        {{"--p25-cc-grace", "31", NULL}, "--p25-cc-grace (argument 1): must be a number from 0 to 30 seconds"},
        {{"--p25-cc-grace", "120", NULL}, "--p25-cc-grace (argument 1): must be a number from 0 to 30 seconds"},
        {{"--p25-cc-grace", "inf", NULL}, "--p25-cc-grace (argument 1): must be a number from 0 to 30 seconds"},
        {{"--p25-cc-grace", "-1", NULL}, "--p25-cc-grace (argument 1): must be a number from 0 to 30 seconds"},
        /* B2: NaN reached the runtime config */
        {{"--p25-cc-grace", "nan", NULL}, "--p25-cc-grace (argument 1): must be a number from 0 to 30 seconds"},
        {{"--p25-vc-grace", "nan", NULL}, "--p25-vc-grace (argument 1): must be a number from 0 to 10 seconds"},
        {{"--p25-vc-grace", "11", NULL}, "--p25-vc-grace (argument 1): must be a number from 0 to 10 seconds"},
        {{"--p25-mac-hold", "10.5", NULL}, "--p25-mac-hold (argument 1): must be a number from 0 to 10 seconds"},
        {{"--p25-grant-voice-timeout", "nan", NULL},
         "--p25-grant-voice-timeout (argument 1): must be a number from 0 to 120 seconds"},
        {{"--p25-grant-voice-timeout", "120.25", NULL},
         "--p25-grant-voice-timeout (argument 1): must be a number from 0 to 120 seconds"},
        {{"--p25-p1-err-hold-pct", "100.1", NULL},
         "--p25-p1-err-hold-pct (argument 1): must be a number from 0 to 100 percent"},
        {{"--p25-p1-err-hold-sec", "-10", NULL},
         "--p25-p1-err-hold-sec (argument 1): must be a number from 0 to 120 seconds"},
        {{"--p25-min-follow-dwell", "-1", NULL},
         "--p25-min-follow-dwell (argument 1): must be a number from 0 to 120 seconds"},
        {{"--p25-force-release-extra", "nan", NULL},
         "--p25-force-release-extra (argument 1): must be a number from 0 to 120 seconds"},
        {{"--p25-force-release-margin", "121", NULL},
         "--p25-force-release-margin (argument 1): must be a number from 0 to 120 seconds"},
        /* B3: a negative -t became 2.0, and 1e39 became infinite as a float */
        {{"-t", "-1", NULL}, "-t (argument 1): must be a number of seconds, 0 or more"},
        {{"-t", "1e39", NULL}, "-t (argument 1): must be a number of seconds, 0 or more"},
        {{"-t", "nan", NULL}, "-t (argument 1): must be a number of seconds, 0 or more"},
        {{"-t", "inf", NULL}, "-t (argument 1): must be a number of seconds, 0 or more"},
        {{"-Nt-HSENTINEL", NULL}, "-t (argument 1): must be a number of seconds, 0 or more"},
        /* B12: --input-level-warn-db nan was stored; 5 was clamped to 0 without a word */
        {{"--input-level-warn-db", "nan", NULL}, "--input-level-warn-db (argument 1): must be a number from -200 to 0"},
        {{"--input-level-warn-db", "5", NULL}, "--input-level-warn-db (argument 1): must be a number from -200 to 0"},
        /* the SNR: out of range, NaN, an empty value (skipped without a word), a subnormal (S2) */
        {{"--auto-ppm-snr", "61", NULL}, "--auto-ppm-snr (argument 1): must be a number from 0 to 60 dB"},
        {{"--auto-ppm-snr", "nan", NULL}, "--auto-ppm-snr (argument 1): must be a number from 0 to 60 dB"},
        {{"--auto-ppm-snr", "", NULL}, "--auto-ppm-snr (argument 1): must be a number from 0 to 60 dB"},
        {{"--auto-ppm-snr", "0x1p-1074", NULL}, "--auto-ppm-snr (argument 1): must be a number from 0 to 60 dB"},
        {{"--p25-vc-grace", "0x1p-1070", NULL}, "--p25-vc-grace (argument 1): must be a number from 0 to 10 seconds"},
        {{"--input-level-warn-db", "-0x1p-1074", NULL},
         "--input-level-warn-db (argument 1): must be a number from -200 to 0"},
        /* -s clamped to 8000..192000 without a word */
        {{"-s", "7999", NULL}, "-s (argument 1): must be a whole number from 8000 to 192000 Hz"},
        {{"-s", "192001", NULL}, "-s (argument 1): must be a whole number from 8000 to 192000 Hz"},
        {{"-s", "-HSENTINEL3", NULL}, "-s (argument 1): must be a whole number from 8000 to 192000 Hz"},
        {{"-s", "4294975296", NULL}, "-s (argument 1): must be a whole number from 8000 to 192000 Hz"},
        {{"-s", "-4294919296", NULL}, "-s (argument 1): must be a whole number from 8000 to 192000 Hz"},
        /* B17: -B past int wrapped (4294977296 became 10000) */
        {{"-B", "4294977296", NULL}, "-B (argument 1): must be a whole number of Hz"},
        {{"-B", "-4294957296", NULL}, "-B (argument 1): must be a whole number of Hz"},
        {{"-B", "2147483648", NULL}, "-B (argument 1): must be a whole number of Hz"},
        {{"-B", "-2147483649", NULL}, "-B (argument 1): must be a whole number of Hz"},
        /* an earlier bad occurrence is not hidden by a later good one, and names its own position */
        {{"--p25-cc-grace", "31", "--p25-cc-grace", "5", NULL},
         "--p25-cc-grace (argument 1): must be a number from 0 to 30 seconds"},
        {{"-t", "nan", "-t", "2", NULL}, "-t (argument 1): must be a number of seconds, 0 or more"},
        {{"-s", "7999", "-s", "48000", NULL}, "-s (argument 1): must be a whole number from 8000 to 192000 Hz"},
        /* refused before an earlier option's notice and before a one-shot */
        {{"--p25-vc-grace", "1", "--p25-cc-grace", "31", NULL},
         "--p25-cc-grace (argument 3): must be a number from 0 to 30 seconds"},
        {{"--p25-cc-grace", "31", "-h", NULL}, "--p25-cc-grace (argument 1): must be a number from 0 to 30 seconds"},
        {{"-h", "-t", "-1", NULL}, "-t (argument 2): must be a number of seconds, 0 or more"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* args[CLI_VALUES_ARGS_MAX] = {"dsd-neo"};
        for (int a = 0; cases[i].args[a] != NULL; a++) {
            args[a + 1] = cases[i].args[a];
        }
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        cli_run run;
        if (cli_parse(args, NULL, &run) != 0) {
            return 1;
        }
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "number case %zu (%s)", i, cases[i].says);
        rc |= cli_refused(what, &run, cases[i].says);
        if (strstr(run.cap.err, "NOTICE") != NULL || strstr(run.cap.out, "Usage") != NULL
            || strstr(run.cap.err, "SENTINEL") != NULL || strstr(run.cap.err, "Invalid") != NULL) {
            DSD_FPRINTF(stderr, "%s: a notice, the usage, the value or the old wording came out\n%s\n", what,
                        run.cap.err);
            rc = 1;
        }
        cli_free(&run);
    }
    return rc;
}

#define KEY_EP_32  "0123456789ABCDEF0123456789ABCDEF"
#define KEY_EP_RUN "0123456789ABCDEF 0123456789ABCDEF"
#define KEY_AP_64  KEY_EP_32 KEY_EP_32
#define KEY_EP_MSG "must be 32 hex digits (spaces and 0x allowed)"
#define KEY_AP_MSG "must be 32 or 64 hex digits"
#define KEY_KW_MSG "must be a whole number from 0 to 32767"
#define KEY_16_MSG "must be a hex value from 0 to FFFF"
#define KEY_S_FMT  "(format bits:hex[:offset[:step]])"

/* The value pass on the DMR vendor keys (issue #1037 B1): every occurrence of -5 -! -@ -9 -A -2 -S, separate or
   attached, is checked with the grammar its loader parses with, and refused by option and position (never the
   value); "" is a value the line takes. Before, the pass took any text for them and the loaders decided once getopt
   reached each, after earlier options had run. */
static int
test_vendor_keys_value_pass(void) {
    static const struct {
        const char* args[8];
        const char* says;
    } cases[] = {
        {{"-5", KEY_EP_32, NULL}, ""},
        {{"-5", KEY_EP_RUN, NULL}, ""},
        {{"-5", " 0x" KEY_EP_32 " ", NULL}, ""},
        {{"-5", "zz", NULL}, "-5 (argument 1): " KEY_EP_MSG},
        {{"-5", "0123456789ABCDEF0123456789ABCDE", NULL}, "-5 (argument 1): " KEY_EP_MSG},
        {{"-5", KEY_EP_RUN " trailing", NULL}, "-5 (argument 1): " KEY_EP_MSG},
        {{"-!", KEY_EP_32, NULL}, ""},
        {{"-!", "0123", NULL}, "-! (argument 1): " KEY_AP_MSG},
        {{"-@", KEY_AP_64, NULL}, ""},
        {{"-@", "zz", NULL}, "-@ (argument 1): " KEY_AP_MSG},
        {{"-9", "0", NULL}, ""},
        {{"-9", "32767", NULL}, ""},
        {{"-9", "32768", NULL}, "-9 (argument 1): " KEY_KW_MSG},
        {{"-9", "-1", NULL}, "-9 (argument 1): " KEY_KW_MSG},
        {{"-A", "FFFF", NULL}, ""},
        {{"-A00001", NULL}, ""},
        {{"-A", "0x10000", NULL}, "-A (argument 1): " KEY_16_MSG},
        {{"-2", "0xFFFF", NULL}, ""},
        {{"-2", "-1", NULL}, "-2 (argument 1): " KEY_16_MSG},
        {{"-2", "12345", NULL}, "-2 (argument 1): " KEY_16_MSG},
        {{"-S", "49:123456789ABC80", NULL}, ""},
        {{"-S", "168:0123456789ABCDEF0123456789ABCDEF0123456789:0:49", NULL}, ""},
        {{"-S", "Hello World", NULL}, "-S (argument 1): must be bits:hex[:offset[:step]]"},
        {{"-S", "49:zz", NULL}, "-S (argument 1): invalid hex bytes for keystream " KEY_S_FMT},
        {{"-S", "883:00", NULL}, "-S (argument 1): length must be decimal 1..882 bits " KEY_S_FMT},
        {{"-S", "49:12", NULL}, "-S (argument 1): hex bytes shorter than requested bit length " KEY_S_FMT},
        /* every ':' field that is there holds something (B13) */
        {{"-S", "8::AA:3", NULL}, "-S (argument 1): a ':' field is empty " KEY_S_FMT},
        {{"-F", "-S", "8:AA:", NULL}, "-S (argument 2): a ':' field is empty " KEY_S_FMT},
        /* attached, alone and at the end of a cluster */
        {{"-5zz", NULL}, "-5 (argument 1): " KEY_EP_MSG},
        {{"-N5SENTINEL", NULL}, "-5 (argument 1): " KEY_EP_MSG},
        {{"-F", "-NS49:SENTINEL", NULL}, "-S (argument 2): invalid hex bytes for keystream " KEY_S_FMT},
        /* every occurrence: an earlier bad one is not hidden by a later good one, and a later bad one is found */
        {{"-9", "zz", "-9", "1", NULL}, "-9 (argument 1): " KEY_KW_MSG},
        {{"-9", "1", "-A", "1234", "-9", "SENTINEL", NULL}, "-9 (argument 5): " KEY_KW_MSG},
        /* before a one-shot, as a number is */
        {{"-h", "-A", "12345", NULL}, "-A (argument 2): " KEY_16_MSG},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char* argv[10] = {(char*)"dsd-neo"};
        int argc = 1;
        for (; cases[i].args[argc - 1] != NULL; argc++) {
            argv[argc] = (char*)cases[i].args[argc - 1];
        }
        dsd_cli_argv_check chk;
        dsd_cli_argv_status st = dsd_cli_check_argv(argc, argv, &chk);
        if (st == DSD_CLI_ARGV_OK) {
            st = dsd_cli_check_values(argc, argv, &chk);
        }
        char msg[256];
        (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        const int want_ok = cases[i].says[0] == '\0';
        if ((want_ok ? st != DSD_CLI_ARGV_OK : st != DSD_CLI_ARGV_BAD_KEY) || strcmp(msg, cases[i].says) != 0
            || strstr(msg, "SENTINEL") != NULL) {
            DSD_FPRINTF(stderr, "vendor key case %zu: status %d \"%s\", want \"%s\"\n", i, (int)st, msg, cases[i].says);
            rc = 1;
        }
    }

    /* A value an app generated has no position (index 0): the sentence names the option alone. */
    static const struct {
        const char* option;
        int detail;
        const char* says;
    } unplaced[] = {
        {"-5", 0, "-5: " KEY_EP_MSG},
        {"-@", 0, "-@: " KEY_AP_MSG},
        {"-9", 0, "-9: " KEY_KW_MSG},
        {"-2", 0, "-2: " KEY_16_MSG},
        {"-S", 2, "-S: must be bits:hex[:offset[:step]]"},
        {"-S", 9, "-S: invalid hex bytes for keystream " KEY_S_FMT},
        {"-S", 12, "-S: a ':' field is empty " KEY_S_FMT},
        {"-S", 13, "-S: longer than 511 characters " KEY_S_FMT},
    };

    for (size_t i = 0; i < sizeof unplaced / sizeof unplaced[0]; i++) {
        dsd_cli_argv_check chk;
        DSD_MEMSET(&chk, 0, sizeof chk);
        chk.status = DSD_CLI_ARGV_BAD_KEY;
        chk.detail = unplaced[i].detail;
        DSD_SNPRINTF(chk.option, sizeof chk.option, "%s", unplaced[i].option);
        char msg[256];
        const int usage = dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        if (usage != 0 || strcmp(msg, unplaced[i].says) != 0) {
            DSD_FPRINTF(stderr, "unplaced key %zu: \"%s\" (usage %d), want \"%s\"\n", i, msg, usage, unplaced[i].says);
            rc = 1;
        }
    }
    /* "" stays the empty-value refusal it was */
    char* empty[] = {(char*)"dsd-neo", (char*)"-5", (char*)"", NULL};
    dsd_cli_argv_check chk;
    if (dsd_cli_check_values(3, empty, &chk) != DSD_CLI_ARGV_EMPTY_VALUE) {
        DSD_FPRINTF(stderr, "-5 \"\" is no longer an empty value\n");
        rc = 1;
    }
    return rc;
}

#define REF_MSG "must be 1 to 63 letters, digits, '_' or '-', not starting with '-'"
#define REF_63  "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_"
#define REF_64  REF_63 "x"

/* --key-profile-ref (issue #1037 B4): every occurrence, either form, is a reference of 1 to 63 letters, digits, '_'
   or '-' that does not start with '-', refused before anything runs by its option and position, never its value. Its
   value is still structurally free: an option after it is its value (so nothing after it changes how the line reads),
   and that value is then refused. */
static int
test_key_profile_ref_value_pass(void) {
    static const struct {
        const char* args[6];
        const char* says;
    } cases[] = {
        {{"--key-profile-ref", "site-A_1", NULL}, ""},
        {{"--key-profile-ref=site-A_1", NULL}, ""},
        {{"--key-profile-ref", "a", NULL}, ""},
        {{"--key-profile-ref", "a-", NULL}, ""},
        {{"--key-profile-ref", "_x", NULL}, ""},
        {{"--key-profile-ref", REF_63, NULL}, ""},
        /* B22: an option after it is its value, refused, and does not run */
        {{"--key-profile-ref", "--print-config", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref", "--list-profiles", "--config", "x.ini", NULL},
         "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref", "-h", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref=-x", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref", "-SENTINEL", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref", "", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref=", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref", REF_64, NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref", "SENTINEL ref", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref", "SENTINEL.ref", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        {{"--key-profile-ref", "SENTINEL\xC3\xA9", NULL}, "--key-profile-ref (argument 1): " REF_MSG},
        /* every occurrence, at its own position, and before a one-shot as a number is */
        {{"-F", "--key-profile-ref", "good", "--key-profile-ref=-SENTINEL", NULL},
         "--key-profile-ref (argument 4): " REF_MSG},
        {{"-h", "--key-profile-ref", "-SENTINEL", NULL}, "--key-profile-ref (argument 2): " REF_MSG},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char* argv[8] = {(char*)"dsd-neo"};
        int argc = 1;
        for (; cases[i].args[argc - 1] != NULL; argc++) {
            argv[argc] = (char*)cases[i].args[argc - 1];
        }
        dsd_cli_argv_check chk;
        dsd_cli_argv_status st = dsd_cli_check_argv(argc, argv, &chk);
        if (st == DSD_CLI_ARGV_OK) {
            st = dsd_cli_check_values(argc, argv, &chk);
        }
        char msg[256];
        const int usage = dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        const int want_ok = cases[i].says[0] == '\0';
        if ((want_ok ? st != DSD_CLI_ARGV_OK : st != DSD_CLI_ARGV_BAD_REFERENCE) || strcmp(msg, cases[i].says) != 0
            || usage != 0 || strstr(msg, "SENTINEL") != NULL) {
            DSD_FPRINTF(stderr, "key profile ref case %zu: status %d \"%s\", want \"%s\"\n", i, (int)st, msg,
                        cases[i].says);
            rc = 1;
        }
    }

    /* An argv an app generated has no position to give (index 0): the sentence names the option alone. */
    dsd_cli_argv_check chk;
    DSD_MEMSET(&chk, 0, sizeof chk);
    chk.status = DSD_CLI_ARGV_BAD_REFERENCE;
    DSD_SNPRINTF(chk.option, sizeof chk.option, "%s", "--key-profile-ref");
    char msg[256];
    (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
    if (strcmp(msg, "--key-profile-ref: " REF_MSG) != 0) {
        DSD_FPRINTF(stderr, "unplaced key profile ref: \"%s\"\n", msg);
        rc = 1;
    }
    return rc;
}

#define WINDOW_MSG "--frontend gui opens the desktop window and takes no other options"

/* The desktop window's option is dsd-neo's before the parser when it is the whole command line; anywhere else it is
   refused before a config is loaded or anything runs. As another option's value it is that value. */
static int
test_window_value_pass(void) {
    static const struct {
        const char* args[6];
        const char* says;
    } cases[] = {
        {{"--frontend", "gui", "-fs", NULL}, WINDOW_MSG},
        {{"-fs", "--frontend=gui", NULL}, WINDOW_MSG},
        {{"--frontend=GUI", "--frontend", "terminal", NULL}, WINDOW_MSG},
        {{"--frontend", "terminal", "--frontend", "Gui", NULL}, WINDOW_MSG},
        {{"--frontend", "gui", "--config", "radio.ini", NULL}, WINDOW_MSG},
        {{"--frontend", "gui", "--profile", "day", NULL}, WINDOW_MSG},
        {{"-h", "--frontend", "gui", NULL}, WINDOW_MSG},
        {{"--frontend", "terminal", "-fs", NULL}, ""},
        {{"--frontend=none", NULL}, ""},
        {{"--api-token", "--frontend=gui", NULL}, ""},
        {{"--profile", "gui", "--config", NULL}, ""},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char* argv[8] = {(char*)"dsd-neo"};
        int argc = 1;
        for (; cases[i].args[argc - 1] != NULL; argc++) {
            argv[argc] = (char*)cases[i].args[argc - 1];
        }
        dsd_cli_argv_check chk;
        dsd_cli_argv_status st = dsd_cli_check_argv(argc, argv, &chk);
        if (st == DSD_CLI_ARGV_OK) {
            st = dsd_cli_check_values(argc, argv, &chk);
        }
        char msg[256];
        const int usage = dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        const dsd_cli_argv_status want = cases[i].says[0] == '\0' ? DSD_CLI_ARGV_OK : DSD_CLI_ARGV_WINDOW_NOT_ALONE;
        if (st != want || usage != 0 || strcmp(msg, cases[i].says) != 0) {
            DSD_FPRINTF(stderr, "window case %zu: status %d \"%s\", want \"%s\"\n", i, (int)st, msg, cases[i].says);
            rc = 1;
        }
    }
    return rc;
}

#define PROFILE_NAME_MSG                                                                                               \
    "no config section can have this name: at most 55 bytes, no ']' or line feed, no white space at the end"
#define PROFILE_55 "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ012"
#define PROFILE_56 PROFILE_55 "x"

/* --profile (issue #1043): every occurrence names a section a config can have, or it is refused before anything runs,
   by its option and position, never its value. A name the header grammar keeps (leading white space, an inner tab or
   CR, '=', '#', UTF-8, a leading '-') stays a name. */
static int
test_profile_name_value_pass(void) {
    static const struct {
        const char* args[6];
        int refused;
        int at;
    } cases[] = {
        {{"--profile", "night", NULL}, 0, 0},
        {{"--profile", PROFILE_55, NULL}, 0, 0},
        {{"--profile", " x", NULL}, 0, 0},
        {{"--profile", "a\tb", NULL}, 0, 0},
        {{"--profile", "a\rb", NULL}, 0, 0},
        {{"--profile", "a=b#c;d\"e", NULL}, 0, 0},
        {{"--profile", "Caf\xC3\xA9", NULL}, 0, 0},
        {{"--profile", "--", NULL}, 0, 0},
        {{"--profile", "-x", NULL}, 0, 0},
        {{"--profile", "a\x1b[31m", NULL}, 0, 0},
        {{"--profile", PROFILE_56, NULL}, 1, 1},
        {{"--profile", "SENTINEL ", NULL}, 1, 1},
        {{"--profile", "SENTINEL\t", NULL}, 1, 1},
        {{"--profile", "SENTINEL\r", NULL}, 1, 1},
        {{"--profile", "SENTI]NEL", NULL}, 1, 1},
        {{"--profile", "SENTI\nNEL", NULL}, 1, 1},
        /* every occurrence: an earlier one is refused even when a later one is good, and before a one-shot */
        {{"--profile", "SENTI]NEL", "--profile", "night", NULL}, 1, 1},
        {{"-h", "--profile", "night", "--profile", "SENTINEL ", NULL}, 1, 4},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char* argv[8] = {(char*)"dsd-neo"};
        int argc = 1;
        for (; cases[i].args[argc - 1] != NULL; argc++) {
            argv[argc] = (char*)cases[i].args[argc - 1];
        }
        dsd_cli_argv_check chk;
        dsd_cli_argv_status st = dsd_cli_check_argv(argc, argv, &chk);
        if (st == DSD_CLI_ARGV_OK) {
            st = dsd_cli_check_values(argc, argv, &chk);
        }
        char msg[256];
        (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        char want[256];
        DSD_SNPRINTF(want, sizeof want, "--profile (argument %d): %s", cases[i].at, PROFILE_NAME_MSG);
        const int ok = cases[i].refused
                           ? st == DSD_CLI_ARGV_BAD_PROFILE_NAME && chk.index == cases[i].at && strcmp(msg, want) == 0
                           : st == DSD_CLI_ARGV_OK;
        if (!ok || strstr(msg, "SENTI") != NULL) {
            DSD_FPRINTF(stderr, "profile name case %zu: status %d index %d \"%s\"\n", i, (int)st, chk.index, msg);
            rc = 1;
        }
    }
    return rc;
}

/* Where --profile reads its profile from (issue #1043): a command line that loads no config refuses it, and a
   --validate-config PATH with it must be the config path as written, so the validation reads the profile's own
   files. The options are read by their arity. */
static int
test_profile_source_check(void) {
    static const struct {
        const char* args[8];
        const char* env;
        dsd_cli_argv_status want;
        int at;
    } cases[] = {
        {{"--profile", "p", NULL}, NULL, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, 1},
        {{"--profile", "p", NULL}, "", DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, 1},
        {{"-h", "--profile", "p", "--profile", "q", NULL}, NULL, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, 4},
        {{"--profile", "p", "--no-config", NULL}, NULL, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, 1},
        {{"--profile", "p", "--validate-config", "c.ini", NULL}, NULL, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, 1},
        /* a --config another option takes as its value requests nothing */
        {{"--profile", "--config", NULL}, NULL, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, 1},
        {{"--api-token", "--config", "--profile", "p", NULL}, NULL, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, 3},
        {{"--profile", "p", NULL}, "c.ini", DSD_CLI_ARGV_OK, 0},
        {{"--config", "--profile", "p", NULL}, NULL, DSD_CLI_ARGV_OK, 0},
        {{"--config", "c.ini", "--profile", "p", NULL}, NULL, DSD_CLI_ARGV_OK, 0},
        {{"--config", "c.ini", NULL}, NULL, DSD_CLI_ARGV_OK, 0},
        {{"-h", NULL}, NULL, DSD_CLI_ARGV_OK, 0},
        /* --validate-config with a profile: its path as the config's is written, or none */
        {{"--config", "c.ini", "--profile", "p", "--validate-config", NULL}, NULL, DSD_CLI_ARGV_OK, 0},
        {{"--config", "c.ini", "--profile", "p", "--validate-config", "c.ini", NULL}, NULL, DSD_CLI_ARGV_OK, 0},
        {{"--config", "c.ini", "--profile", "p", "--validate-config", "./c.ini", NULL},
         NULL,
         DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG,
         5},
        {{"--config", "c.ini", "--profile", "p", "--validate-config", "long.ini", NULL},
         NULL,
         DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG,
         5},
        {{"--validate-config", "long.ini", "--config", "c.ini", "--profile", "p", NULL},
         NULL,
         DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG,
         1},
        {{"--config", "a.ini", "--config", "--profile", "p", "--validate-config", "a.ini", NULL},
         NULL,
         DSD_CLI_ARGV_OK,
         0},
        {{"--config", "--profile", "p", "--validate-config", "c.ini", NULL},
         NULL,
         DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG,
         4},
        {{"--profile", "p", "--validate-config", "c.ini", NULL}, "c.ini", DSD_CLI_ARGV_OK, 0},
        {{"--profile", "p", "--validate-config", "d.ini", NULL}, "c.ini", DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG, 3},
        {{"--config", "--profile", "p", "--validate-config", "c.ini", NULL}, "c.ini", DSD_CLI_ARGV_OK, 0},
        {{"--config", "d.ini", "--profile", "p", "--validate-config", "c.ini", NULL},
         "c.ini",
         DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG,
         5},
        /* without a profile nothing is asked of either */
        {{"--config", "c.ini", "--validate-config", "long.ini", NULL}, NULL, DSD_CLI_ARGV_OK, 0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char* argv[10] = {(char*)"dsd-neo"};
        int argc = 1;
        for (; cases[i].args[argc - 1] != NULL; argc++) {
            argv[argc] = (char*)cases[i].args[argc - 1];
        }
        dsd_cli_argv_check chk;
        DSD_MEMSET(&chk, 0, sizeof chk);
        const dsd_cli_argv_status st = dsd_cli_check_profile_source(argc, argv, cases[i].env, 0, &chk);
        char msg[256];
        (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        int ok = st == cases[i].want && chk.index == cases[i].at;
        if (ok && st == DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG) {
            char want[256];
            DSD_SNPRINTF(want, sizeof want,
                         "--profile (argument %d): needs a config file to read the profile from; add --config [PATH] "
                         "or set DSD_NEO_CONFIG",
                         cases[i].at);
            ok = strcmp(msg, want) == 0;
        } else if (ok && st == DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG) {
            char want[256];
            DSD_SNPRINTF(want, sizeof want,
                         "--validate-config (argument %d): with --profile it checks the config the profile loads "
                         "from; leave out its path, or write it exactly as the config path is written",
                         cases[i].at);
            ok = strcmp(msg, want) == 0;
        }
        if (!ok) {
            DSD_FPRINTF(stderr, "profile source case %zu: status %d index %d \"%s\"\n", i, (int)st, chk.index, msg);
            rc = 1;
        }
    }

    /* A DSD_NEO_CONFIG too long to hold, when the start would load it (no --config value), with a profile or not */
    static const struct {
        const char* args[6];
        dsd_cli_argv_status want;
    } long_env[] = {
        {{"-h", NULL}, DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG},
        {{"--config", "--profile", "p", NULL}, DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG},
        {{"--profile", "p", "--validate-config", "c.ini", NULL}, DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG},
        {{"--config", "d.ini", "--profile", "p", NULL}, DSD_CLI_ARGV_OK},
    };

    for (size_t i = 0; i < sizeof long_env / sizeof long_env[0]; i++) {
        char* argv[8] = {(char*)"dsd-neo"};
        int argc = 1;
        for (; long_env[i].args[argc - 1] != NULL; argc++) {
            argv[argc] = (char*)long_env[i].args[argc - 1];
        }
        dsd_cli_argv_check chk;
        DSD_MEMSET(&chk, 0, sizeof chk);
        const dsd_cli_argv_status st = dsd_cli_check_profile_source(argc, argv, "c.ini", 1, &chk);
        char msg[256];
        (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        if (st != long_env[i].want
            || (st != DSD_CLI_ARGV_OK && strcmp(msg, "Config path is too long (at most 1023 bytes)") != 0)) {
            DSD_FPRINTF(stderr, "long DSD_NEO_CONFIG case %zu: status %d \"%s\"\n", i, (int)st, msg);
            rc = 1;
        }
    }
    return rc;
}

/* What an accepted value becomes: its exact value in the runtime config (B20: -40.05 read back as -40.0; the P1
   error hold at 0.04 % was written as "0.0"), the boundaries, and the notice that says the value applied. */
static int
test_numbers_reach_the_runtime_config(void) {
    int rc = 0;
    {
        const char* const args[] = {"dsd-neo", "--input-level-warn-db", "-40.05", "--p25-p1-err-hold-pct",
                                    "0.04",    "--auto-ppm-snr",        "40",     "--p25-cc-grace",
                                    "30",      "--p25-vc-grace",        "0x1p-3", NULL};
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        cli_run run;
        if (cli_parse(args, NULL, &run) != 0) {
            return 1;
        }
        /* the snapshot as the parse left it (D9: it publishes what it set; no refresh here) */
        const dsdneoRuntimeConfig* c = dsd_neo_get_config();
        rc |= num_check("accepted values parse", run.rc == DSD_PARSE_CONTINUE && c != NULL, &run);
        if (c) {
            rc |= num_check("input warn -40.05 kept (opts)", !num_off(run.opts->input_warn_db, -40.05, 1e-12), &run);
            rc |= num_check("input warn -40.05 kept (config)",
                            c->input_warn_db_is_set && !num_off(c->input_warn_db, -40.05, 1e-12), &run);
            rc |= num_check("P1 error hold 0.04 % kept",
                            c->p25p1_err_hold_pct_is_set && !num_off(c->p25p1_err_hold_pct, 0.04, 1e-12), &run);
            rc |=
                num_check("CC grace 30 kept", c->p25_cc_grace_is_set && !num_off(c->p25_cc_grace_s, 30.0, 1e-12), &run);
            rc |= num_check("a hex float still reads",
                            c->p25_vc_grace_is_set && !num_off(c->p25_vc_grace_s, 0.125, 0.0), &run);
        }
        rc |= num_check("the P1 notice says 0.04%", strstr(run.cap.err, "0.04%") != NULL, &run);
        rc |= num_check("the warning notice says -40.05", strstr(run.cap.err, "-40.05 dBFS") != NULL, &run);
        cli_free(&run);
    }

    /* S2: the smallest normal values are taken, and their session text reads back as the same double, so the runtime
       sets them (a subnormal, refused above, would have been written as text strtod refuses). */
    /* Gate r4: compared by bits, and once more with FTZ/DAZ on, where a subtraction of two tiny values can be 0. */
    for (int ftz = 0; ftz < 2; ftz++) {
#if !DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        if (ftz) {
            break;
        }
#endif
        const char* const args[] = {"dsd-neo", "--auto-ppm-snr",        "2.2250738585072014e-308",  "--p25-vc-grace",
                                    "1e-300",  "--input-level-warn-db", "-2.2250738585072014e-308", NULL};
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        cli_run run;
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        const unsigned int saved_csr = _mm_getcsr();
        if (ftz) {
            _mm_setcsr(saved_csr | DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS);
        }
#endif
        const int parsed = cli_parse(args, NULL, &run);
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        _mm_setcsr(saved_csr);
#endif
        if (parsed != 0) {
            return 1;
        }
        const dsdneoRuntimeConfig* c = dsd_neo_get_config(); /* as the parse published it */
        static const char* const names[] = {"DSD_NEO_AUTO_PPM_SNR_DB", "DSD_NEO_P25_VC_GRACE", "DSD_NEO_INPUT_WARN_DB"};
        static const double want[] = {2.2250738585072014e-308, 1e-300, -2.2250738585072014e-308};
        int ok = run.rc == DSD_PARSE_CONTINUE && c != NULL && c->auto_ppm_snr_db_is_set && c->p25_vc_grace_is_set
                 && c->input_warn_db_is_set;
        for (size_t k = 0; k < 3 && ok; k++) {
            char text[64];
            const char* v = dsd_env_read(names[k], text, sizeof text);
            char* end = NULL;
            errno = 0;
            const double back = v != NULL ? dsd_strtod_c(v, &end) : 1.0;
            ok = v != NULL && end != v && *end == '\0' && errno == 0 && dsd_double_same_bits(back, want[k]);
        }
        rc |= num_check("the smallest normal values read back", ok, &run);
        cli_free(&run);
    }

    /* Boundaries and values that stay valid (controls): -t 0 and a -t that rounds to 0 as a float, -B 48000, a
       negative -B that still means 0, int's own ends. */
    static const struct {
        const char* args[6];
        double hangtime;
        int setmod_bw;
        int sample_rate;
    } kept[] = {
        {{"-t", "0", NULL}, 0.0, -1, 0},
        {{"-t", "1e-50", NULL}, 0.0, -1, 0},
        {{"-t", "0.1", NULL}, 0.1, -1, 0},
        {{"-B", "48000", NULL}, -1.0, 48000, 0},
        {{"-B", "-5", NULL}, -1.0, 0, 0},
        {{"-B", "2147483647", NULL}, -1.0, 2147483647, 0},
        {{"-B", "-2147483648", NULL}, -1.0, 0, 0},
        {{"-s", "8000", NULL}, -1.0, -1, 8000},
        {{"-s", "192000", NULL}, -1.0, -1, 192000},
    };

    for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++) {
        const char* args[CLI_VALUES_ARGS_MAX] = {"dsd-neo"};
        for (int a = 0; kept[i].args[a] != NULL; a++) {
            args[a + 1] = kept[i].args[a];
        }
        cli_run run;
        if (cli_parse(args, NULL, &run) != 0) {
            return 1;
        }
        char what[64];
        DSD_SNPRINTF(what, sizeof what, "kept case %zu (%s %s)", i, kept[i].args[0], kept[i].args[1]);
        int ok = run.rc == DSD_PARSE_CONTINUE;
        if (kept[i].hangtime >= 0.0) {
            ok = ok && !num_off(run.opts->trunk_hangtime, kept[i].hangtime, 1e-6);
        }
        if (kept[i].setmod_bw >= 0) {
            ok = ok && run.opts->setmod_bw == kept[i].setmod_bw;
        }
        if (kept[i].sample_rate > 0) {
            ok = ok && run.opts->wav_sample_rate == kept[i].sample_rate;
        }
        rc |= num_check(what, ok, &run);
        cli_free(&run);
    }
    /* Each -s applies where getopt reaches it (control), and sets the rate alone: the symbol timing stays 10 samples
       per symbol, in 48 kHz units, until the input opens (it used to be rescaled twice, to 2 and then 9; issue
       #1027). */
    {
        const char* const args[] = {"dsd-neo", "-s", "11025", "-s", "48000", NULL};
        cli_run run;
        if (cli_parse(args, NULL, &run) != 0) {
            return 1;
        }
        rc |= num_check("each -s sets the rate and leaves the timing",
                        run.rc == DSD_PARSE_CONTINUE && run.state->samplesPerSymbol == 10
                            && run.opts->wav_sample_rate == 48000,
                        &run);
        cli_free(&run);
    }
    return rc;
}

/* O3: three P25 options that nothing reads are still accepted (and range-checked), and each occurrence says it has
   no effect instead of claiming it was set. */
static int
test_dead_p25_options_say_so(void) {
    const char* const args[] = {"dsd-neo", "--p25-min-follow-dwell",
                                "2",       "--p25-force-release-extra",
                                "1",       "--p25-min-follow-dwell",
                                "3",       "--p25-force-release-margin",
                                "0.5",     NULL};
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    cli_run run;
    if (cli_parse(args, NULL, &run) != 0) {
        return 1;
    }
    int rc = num_check("the dead options parse", run.rc == DSD_PARSE_CONTINUE, &run);
    int dwell = 0;
    for (const char* p = run.cap.err; (p = strstr(p, "NOTICE: --p25-min-follow-dwell has no effect and will be "
                                                     "removed"))
                                      != NULL;
         p++) {
        dwell++;
    }
    rc |= num_check("one notice per --p25-min-follow-dwell", dwell == 2, &run);
    rc |= num_check("--p25-force-release-extra says so",
                    strstr(run.cap.err, "NOTICE: --p25-force-release-extra has no effect and will be removed") != NULL,
                    &run);
    rc |= num_check("--p25-force-release-margin says so",
                    strstr(run.cap.err, "NOTICE: --p25-force-release-margin has no effect and will be removed") != NULL,
                    &run);
    rc |= num_check("no old success notice",
                    strstr(run.cap.err, "set to") == NULL && strstr(run.cap.err, "Min follow dwell") == NULL, &run);
    cli_free(&run);
    return rc;
}

/* D7 (B21): a numeric option (or a switch the runtime config reads) whose session override cannot be set is refused, never only logged: the runtime would
   otherwise run with the value it had. The host layer is filled so no new name fits. */
static int
test_numbers_refused_when_the_override_fails(void) {
    static const char* const cases[][4] = {
        {"--p25-vc-grace", "1", NULL, NULL},
        {"--p25-cc-grace", "4", NULL, NULL},
        {"--p25-mac-hold", "1", NULL, NULL},
        {"--p25-p1-err-hold-pct", "20", NULL, NULL},
        {"--p25-p1-err-hold-sec", "6", NULL, NULL},
        {"--auto-ppm-snr", "8", NULL, NULL},
        {"--input-level-warn-db", "-30", NULL, NULL},
        {"--input-volume", "3", NULL, NULL},
        {"--p25-min-follow-dwell", "2", NULL, NULL},
        /* the two switches whose variable the runtime config reads: a host-set 0 would otherwise win */
        {"--auto-ppm", NULL, NULL, NULL},
        {"--rtltcp-autotune", NULL, NULL, NULL},
    };
    static char names[DSD_ENV_MAX_NAMES][32];
    int filled = 0;
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    for (int n = 0; n < DSD_ENV_MAX_NAMES; n++) {
        DSD_SNPRINTF(names[n], sizeof names[n], "DSD_NEO_TEST_FILL_%03d", n);
        if (dsd_env_set(DSD_ENV_LAYER_HOST, names[n], "1") == 0) {
            filled++;
        }
    }
    int rc = 0;
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_TEST_FILL_ONE_MORE", "1") == 0) {
        DSD_FPRINTF(stderr, "the store still takes a name (%d filled)\n", filled);
        rc = 1;
    }
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* const args[] = {"dsd-neo", cases[i][0], cases[i][1], NULL};
        cli_run run;
        if (cli_parse(args, NULL, &run) != 0) {
            rc = 1;
            break;
        }
        char what[96];
        DSD_SNPRINTF(what, sizeof what, "%s with a full store", cases[i][0]);
        rc |= cli_refused(what, &run, "for this session");
        cli_free(&run);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    return rc;
}

/* D5 (B14): --p25-grant-voice-timeout keeps its value in the options, where the P25 state machine reads it ahead of
   DSD_NEO_P25_GRANT_TIMEOUT; an explicit 0 is the 3 s default it has always meant, so a 0 is told from no option.
   It sets no variable: DSD_NEO_P25_GRANT_VOICE_TO, which it used to write, is read by nothing. */
static int
test_grant_timeout_option(void) {
    static const struct {
        const char* args[6];
        double want;
    } cases[] = {
        {{"dsd-neo", "--p25-grant-voice-timeout", "20", NULL}, 20.0},
        {{"dsd-neo", "--p25-grant-voice-timeout", "0", NULL}, 3.0},
        {{"dsd-neo", "--p25-grant-voice-timeout", "20", "--p25-grant-voice-timeout", "0", NULL}, 3.0},
        {{"dsd-neo", "--p25-grant-voice-timeout", "0", "--p25-grant-voice-timeout", "120", NULL}, 120.0},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        cli_run run;
        if (cli_parse(cases[i].args, NULL, &run) != 0) {
            return 1;
        }
        char buf[32];
        char what[64];
        DSD_SNPRINTF(what, sizeof what, "grant timeout case %zu", i);
        rc |= num_check(what,
                        run.rc == DSD_PARSE_CONTINUE && !num_off(run.opts->p25_grant_voice_to_s, cases[i].want, 1e-12)
                            && dsd_env_read("DSD_NEO_P25_GRANT_VOICE_TO", buf, sizeof buf) == NULL,
                        &run);
        cli_free(&run);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    return rc;
}

/* ---- Publication of the runtime config (issue #1037 D4, D9, S3, S4) ---- */

/* D9 (B19): a direct parse publishes the runtime config its options set, after a one-shot too, so a caller reads what
   it parsed: --auto-ppm-snr lives in the runtime config alone, and takes 0..60. */
static int
test_parse_publishes_its_config(void) {
    static const char k_iq[] = DSD_NEO_TEST_IQ_FIXTURE_DIR "/dmr_t3_cc.iq.json";

    static const struct {
        const char* args[6];
        int want_rc;
        double snr;
    } cases[] = {
        {{"dsd-neo", "--auto-ppm-snr", "50", NULL}, DSD_PARSE_CONTINUE, 50.0},
        {{"dsd-neo", "--auto-ppm-snr", "60", NULL}, DSD_PARSE_CONTINUE, 60.0},
        {{"dsd-neo", "--auto-ppm-snr", "45.5", "--iq-info", k_iq, NULL}, DSD_PARSE_ONE_SHOT, 45.5},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        dsd_neo_config_init(); /* the default SNR, 6, is what is published before the parse */
        cli_run run;
        if (cli_parse(cases[i].args, NULL, &run) != 0) {
            return 1;
        }
        const dsdneoRuntimeConfig* c = dsd_neo_get_config();
        char what[64];
        DSD_SNPRINTF(what, sizeof what, "published SNR case %zu", i);
        rc |= num_check(what,
                        run.rc == cases[i].want_rc && c != NULL && c->auto_ppm_snr_db_is_set
                            && !num_off(c->auto_ppm_snr_db, cases[i].snr, 1e-12),
                        &run);
        cli_free(&run);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* S3: a config that cannot be published (its snapshot not allocated) fails what depends on it, and the snapshot that
   was active stays: the checked refresh says so, a direct parse is refused, and the calculator does not run with the
   settings it had. Each value is new, so publishing it needs a new snapshot. */
static int
test_failed_publication_is_refused(void) {
    int rc = 0;
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* before = dsd_neo_get_config();

    rc |= dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "33.375") == 0 ? 0 : 1;
    dsd_neo_config_test_fail_allocs(1);
    if (dsd_neo_config_init_checked() != -1 || dsd_neo_get_config() != before) {
        DSD_FPRINTF(stderr, "a failed allocation was not reported, or replaced the active config\n");
        rc = 1;
    }
    dsd_neo_config_test_fail_allocs(0);
    if (dsd_neo_config_init_checked() != 0 || dsd_neo_get_config() == before
        || num_off(dsd_neo_get_config()->auto_ppm_snr_db, 33.375, 1e-12)) {
        DSD_FPRINTF(stderr, "the retried publication did not take\n");
        rc = 1;
    }

    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    before = dsd_neo_get_config();
    const char* const args[] = {"dsd-neo", "--auto-ppm-snr", "41.625", NULL};
    dsd_neo_config_test_fail_allocs(1);
    cli_run run;
    if (cli_parse(args, NULL, &run) != 0) {
        dsd_neo_config_test_fail_allocs(0);
        return 1;
    }
    dsd_neo_config_test_fail_allocs(0);
    rc |= cli_refused("a direct parse whose config cannot be published", &run, "Could not publish the runtime config");
    rc |= num_check("the earlier config stays", dsd_neo_get_config() == before, &run);
    cli_free(&run);

    char dir[DSD_TEST_PATH_MAX];
    char csv[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "runtime_cli_values_calc")
        || dsd_test_path_join(csv, sizeof csv, dir, "F.csv")) {
        return 1;
    }
    FILE* fp = dsd_fopen_private(csv, "wb");
    if (fp == NULL) {
        return 1;
    }
    (void)fputs("freq\n451000000\n451012500\n", fp);
    (void)fclose(fp);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    const char* const calc[] = {"dsd-neo", "--calc-lcn", csv, "--calc-step", "12375", NULL};
    dsd_neo_config_test_fail_allocs(1);
    if (cli_parse(calc, NULL, &run) != 0) {
        dsd_neo_config_test_fail_allocs(0);
        return 1;
    }
    dsd_neo_config_test_fail_allocs(0);
    rc |= cli_refused("a calculator whose settings cannot be published", &run, "Could not publish the runtime config");
    rc |= num_check("the calculator printed nothing", strstr(run.cap.out, "lcn,freq") == NULL, &run);
    cli_free(&run);
    static const char* const files[] = {"F.csv", NULL};
    rc |= dsd_test_remove_temp_dir(dir, files) == 0 ? 0 : 1;
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* S4: two refreshes at once. The first reads the environment (SNR 6) and is held before it publishes; the second,
   started once the SNR is 27.5, must not finish first and then be undone by the first's older snapshot. */
typedef struct {
    dsd_mutex_t mu;
    dsd_cond_t cv;
    int held;
    int release;
} refresh_gate;

static void
refresh_gate_hold(void* ctx) {
    refresh_gate* g = (refresh_gate*)ctx;
    (void)dsd_mutex_lock(&g->mu);
    g->held = 1;
    (void)dsd_cond_broadcast(&g->cv);
    while (!g->release) {
        (void)dsd_cond_wait(&g->cv, &g->mu);
    }
    (void)dsd_mutex_unlock(&g->mu);
}

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    refresh_thread(void* arg) {
    (void)arg;
    dsd_neo_config_init();
    DSD_THREAD_RETURN;
}

static int
test_refreshes_publish_in_order(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "6") != 0) {
        return 1;
    }
    dsd_neo_config_init();
    /* File-lifetime: the hook keeps the pointer in a global until it is disarmed below. */
    static refresh_gate gate;
    DSD_MEMSET(&gate, 0, sizeof gate);
    if (dsd_mutex_init(&gate.mu) != 0 || dsd_cond_init(&gate.cv) != 0) {
        return 1;
    }
    dsd_neo_config_test_after_read(refresh_gate_hold, &gate);
    dsd_thread_t first;
    dsd_thread_t second;
    DSD_MEMSET(&first, 0, sizeof first);
    DSD_MEMSET(&second, 0, sizeof second);
    const int first_started = dsd_thread_create(&first, refresh_thread, NULL) == 0;
    int second_started = 0;
    int rc = first_started ? 0 : 1;
    if (first_started) {
        (void)dsd_mutex_lock(&gate.mu);
        while (!gate.held) {
            (void)dsd_cond_wait(&gate.cv, &gate.mu);
        }
        (void)dsd_mutex_unlock(&gate.mu);
        rc |= dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "27.5") == 0 ? 0 : 1;
        const int contended_before = dsd_neo_config_test_refresh_contended();
        const int reads_while_held = dsd_neo_config_test_reads_entered();
        second_started = dsd_thread_create(&second, refresh_thread, NULL) == 0;
        rc |= second_started ? 0 : 1;
        /* Ordered by the refresh itself, not by time: wait until the second refresh found the lock held (it then
           blocks on it). The bound only ends a run in which it never does, the failure this test is for. */
        int waited_ms = 0;
        while (second_started && dsd_neo_config_test_refresh_contended() == contended_before && waited_ms < 30000) {
            dsd_sleep_ms(1);
            waited_ms++;
        }
        if (dsd_neo_config_test_refresh_contended() == contended_before
            || dsd_neo_config_test_reads_entered() != reads_while_held) {
            DSD_FPRINTF(stderr, "the second refresh did not wait for the first: contended %d -> %d, reads %d -> %d\n",
                        contended_before, dsd_neo_config_test_refresh_contended(), reads_while_held,
                        dsd_neo_config_test_reads_entered());
            rc = 1;
        }
    }
    (void)dsd_mutex_lock(&gate.mu);
    gate.release = 1;
    (void)dsd_cond_broadcast(&gate.cv);
    (void)dsd_mutex_unlock(&gate.mu);
    if (first_started) {
        (void)dsd_thread_join(first);
    }
    if (second_started) {
        (void)dsd_thread_join(second);
    }
    dsd_neo_config_test_after_read(NULL, NULL); /* a hook no refresh took must not outlive the gate */
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    if (rc == 0 && (c == NULL || num_off(c->auto_ppm_snr_db, 27.5, 1e-12))) {
        DSD_FPRINTF(stderr, "the earlier refresh published last: SNR %g, want 27.5\n", c ? c->auto_ppm_snr_db : -1.0);
        rc = 1;
    }
    (void)dsd_cond_destroy(&gate.cv);
    (void)dsd_mutex_destroy(&gate.mu);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* Issue #1037 (gate r1): the numbers on a command line are read, and written to the session, in the C locale whatever
   LC_NUMERIC the process runs under: Qt sets it from the system, and the app writes `-t 2.0` with a point. Under a
   comma-decimal locale `-t 2.0` was refused, and an override written with a comma would not have read back. Skipped,
   with a note, when no comma-decimal locale is installed. */
static int
test_numbers_ignore_the_numeric_locale(void) {
    static const char* const comma_locales[] = {"de_DE.UTF-8", "de_DE.utf8",  "fr_FR.UTF-8", "fr_FR.utf8",
                                                "nl_NL.UTF-8", "ru_RU.UTF-8", "de_DE",       "fr_FR"};
    const char* chosen = NULL;
    for (size_t i = 0; i < sizeof comma_locales / sizeof comma_locales[0] && chosen == NULL; i++) {
        if (setlocale(LC_NUMERIC, comma_locales[i]) != NULL) {
            char probe[16];
            DSD_SNPRINTF(probe, sizeof probe, "%.1f", 1.5);
            chosen = strcmp(probe, "1,5") == 0 ? comma_locales[i] : NULL;
        }
    }
    if (chosen == NULL) {
        (void)setlocale(LC_NUMERIC, "C");
        printf("RUNTIME_CLI_VALUES: no comma-decimal locale installed; the C-locale number check is skipped\n");
        return 0;
    }
    const char* const args[] = {"dsd-neo", "-t", "2.0", "--p25-vc-grace", "1.5", "--input-level-warn-db",
                                "-40.05",  NULL};
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    cli_run run;
    const int parsed = cli_parse(args, NULL, &run);
    char vc[64];
    const char* vc_text = dsd_env_read("DSD_NEO_P25_VC_GRACE", vc, sizeof vc);
    const dsdneoRuntimeConfig* c = dsd_neo_get_config();
    char* end = NULL;
    const double direct = dsd_strtod_c("2.5", &end);
    const int direct_ok = end != NULL && *end == '\0' && !num_off(direct, 2.5, 0.0);
    char text[32];
    (void)dsd_format_double_c(text, sizeof text, 17, 0.5);
    (void)setlocale(LC_NUMERIC, "C");
    if (parsed != 0) {
        return 1;
    }
    int rc = num_check("numbers parse under a comma-decimal locale",
                       run.rc == DSD_PARSE_CONTINUE && !num_off(run.opts->trunk_hangtime, 2.0, 1e-6)
                           && !num_off(run.opts->input_warn_db, -40.05, 1e-12),
                       &run);
    rc |= num_check("the override is written with a point", vc_text != NULL && strcmp(vc_text, "1.5") == 0, &run);
    rc |= num_check("and read back by the runtime config",
                    c != NULL && c->p25_vc_grace_is_set && !num_off(c->p25_vc_grace_s, 1.5, 1e-12)
                        && c->input_warn_db_is_set && !num_off(c->input_warn_db, -40.05, 1e-12),
                    &run);
    rc |= num_check("the C-locale helpers", direct_ok && strcmp(text, "0.5") == 0, &run);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "(under %s)\n", chosen);
    }
    cli_free(&run);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    return rc;
}

/* A CSV of three frequencies in a folder of its own: @p dir and @p csv set, 0; the caller removes both. */
static int
calc_csv_make(char* dir, size_t dir_size, char* csv, size_t csv_size, const char* name, const char* rows) {
    if (!dsd_test_mkdtemp(dir, dir_size, "runtime_cli_values_calc") || dsd_test_path_join(csv, csv_size, dir, name)) {
        return -1;
    }
    FILE* fp = dsd_fopen_private(csv, "wb");
    if (fp == NULL) {
        return -1;
    }
    const int ok = fputs(rows, fp) >= 0;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

/* Gate r1: the calculator called with no runtime config published yet, when one cannot be, refuses: nothing opened,
   nothing printed, exit 1. It used to take the missing config for "no settings" and print a map from LCN 1 that its
   DSD_NEO_DMR_T3_START_LCN (42 here) did not ask for. Runs first, before anything publishes a config. */
static int
test_calculator_needs_a_published_config(void) {
    if (dsd_neo_get_config() != NULL) {
        DSD_FPRINTF(stderr, "a runtime config was published before the test\n");
        return 1;
    }
    char dir[DSD_TEST_PATH_MAX];
    char csv[DSD_TEST_PATH_MAX];
    if (calc_csv_make(dir, sizeof dir, csv, sizeof csv, "F.csv", "freq\n451000000\n451012500\n") != 0) {
        return 1;
    }
    int rc = dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_DMR_T3_START_LCN", "42") == 0 ? 0 : 1;
    cli_capture cap;
    if (cli_capture_begin(&cap) != 0) {
        return 1;
    }
    dsd_neo_config_test_fail_allocs(1);
    const int calc_rc = dsd_cli_calc_dmr_t3_lcn_from_resolved(csv);
    dsd_neo_config_test_fail_allocs(0);
    rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
    if (calc_rc != 1 || strstr(cap.out, "lcn,freq") != NULL) {
        DSD_FPRINTF(stderr, "the calculator ran without a published config: rc %d\n%s\n", calc_rc, cap.out);
        rc = 1;
    }
    static const char* const files[] = {"F.csv", NULL};
    rc |= dsd_test_remove_temp_dir(dir, files) == 0 ? 0 : 1;
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    return rc;
}

/* Gate r1: the environment's calculator runs on a config published after the pre-scan's overrides. When that config
   cannot be published, the parse is refused with no map: neither the earlier CSV's map (the selector moved from A to
   B) nor a map printed before a later publication fails (the pre-scan wrote an SNR the active config lacks). */
static int
test_env_calculator_needs_a_published_config(void) {
    char dir_a[DSD_TEST_PATH_MAX];
    char csv_a[DSD_TEST_PATH_MAX];
    char dir_b[DSD_TEST_PATH_MAX];
    char csv_b[DSD_TEST_PATH_MAX];
    if (calc_csv_make(dir_a, sizeof dir_a, csv_a, sizeof csv_a, "A.csv", "freq\n451000000\n451012500\n") != 0
        || calc_csv_make(dir_b, sizeof dir_b, csv_b, sizeof csv_b, "B.csv", "freq\n452000000\n452012500\n") != 0) {
        return 1;
    }
    int rc = 0;
    for (int k = 0; k < 2; k++) {
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        (void)dsd_test_setenv("DSD_NEO_DMR_T3_CALC_CSV", csv_a, 1);
        dsd_neo_config_init(); /* A is published */
        if (k == 0) {
            (void)dsd_test_setenv("DSD_NEO_DMR_T3_CALC_CSV", csv_b, 1);
        }
        const char* const moved[] = {"dsd-neo", "-o", "null", NULL};
        const char* const snr[] = {"dsd-neo", "--auto-ppm-snr", "33.3125", NULL};
        dsd_neo_config_test_fail_allocs(1);
        cli_run run;
        const int parsed = cli_parse(k == 0 ? moved : snr, NULL, &run);
        dsd_neo_config_test_fail_allocs(0);
        if (parsed != 0) {
            rc = 1;
            break;
        }
        rc |= cli_refused(k == 0 ? "the environment CSV moved" : "an SNR override before the environment calculator",
                          &run, "Could not publish the runtime config");
        rc |= num_check("no map", strstr(run.cap.out, "lcn,freq") == NULL, &run);
        cli_free(&run);
    }
    (void)dsd_test_unsetenv("DSD_NEO_DMR_T3_CALC_CSV");
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    static const char* const files_a[] = {"A.csv", NULL};
    static const char* const files_b[] = {"B.csv", NULL};
    rc |= dsd_test_remove_temp_dir(dir_a, files_a) == 0 ? 0 : 1;
    rc |= dsd_test_remove_temp_dir(dir_b, files_b) == 0 ? 0 : 1;
    return rc;
}

/* Gate r7: the calculator reads its CSV from the one open that checked it. The direct entry and --calc-lcn used to
   check the file (an open, closed) and then open it again to read it, so a file swapped in between was the one read;
   each now opens it once. */
static int
test_calculator_opens_its_csv_once(void) {
    char dir[DSD_TEST_PATH_MAX];
    char csv[DSD_TEST_PATH_MAX];
    if (calc_csv_make(dir, sizeof dir, csv, sizeof csv, "F.csv", "freq\n451000000\n451012500\n") != 0) {
        return 1;
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    int rc = 0;
    cli_capture cap;
    DSD_MEMSET(&cap, 0, sizeof cap);
    int direct = -1;
    int direct_opens = -1;
    if (cli_capture_begin(&cap) == 0) {
        const int before = dsd_path_test_read_opens();
        direct = dsd_cli_calc_dmr_t3_lcn_from_csv(csv);
        direct_opens = dsd_path_test_read_opens() - before;
        rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
    } else {
        rc = 1;
    }
    if (direct != 0 || direct_opens != 1 || strstr(cap.out, "451000000") == NULL) {
        DSD_FPRINTF(stderr, "the direct calculator: rc %d, %d opens\n%s\n", direct, direct_opens, cap.out);
        rc = 1;
    }
    const char* const args[] = {"dsd-neo", "--calc-lcn", csv, NULL};
    const int before = dsd_path_test_read_opens();
    cli_run run;
    if (cli_parse(args, NULL, &run) != 0) {
        return 1;
    }
    const int cli_opens = dsd_path_test_read_opens() - before;
    if (run.rc != DSD_PARSE_ONE_SHOT || run.exit_rc != 0 || cli_opens != 1
        || strstr(run.cap.out, "451000000") == NULL) {
        DSD_FPRINTF(stderr, "--calc-lcn: rc %d exit %d, %d opens\n%s\n", run.rc, run.exit_rc, cli_opens, run.cap.out);
        rc = 1;
    }
    cli_free(&run);
    static const char* const files[] = {"F.csv", NULL};
    rc |= dsd_test_remove_temp_dir(dir, files) == 0 ? 0 : 1;
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* Gate r1: an allocation that fails while a refresh reads the environment (a dsd_env_value's string) is a refresh
   that could not publish: the active snapshot stays and the caller is told, never an exception through a C caller. */
static int
test_failed_read_is_refused(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* before = dsd_neo_get_config();
    int rc = dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "17.0625") == 0 ? 0 : 1;
    dsd_neo_config_test_build_throws(1);
    const int checked = dsd_neo_config_init_checked();
    dsd_neo_config_test_build_throws(0);
    if (checked != -1 || dsd_neo_get_config() != before) {
        DSD_FPRINTF(stderr, "a refresh that threw was not reported (rc %d), or replaced the active config\n", checked);
        rc = 1;
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    const char* const args[] = {"dsd-neo", "--auto-ppm-snr", "0.1", NULL};
    dsd_neo_config_test_build_throws(2);
    cli_run run;
    if (cli_parse(args, NULL, &run) != 0) {
        dsd_neo_config_test_build_throws(0);
        return 1;
    }
    dsd_neo_config_test_build_throws(0);
    rc |= cli_refused("a parse whose config read throws", &run, "Could not publish the runtime config");
    cli_free(&run);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* Gate r1: a subnormal is refused under any floating-point mode. A caller (a decoder thread) may run with x86's
   denormals-are-zero and flush-to-zero set, where a comparison sees a subnormal as zero: the value pass used to take
   `--auto-ppm-snr 0x1p-1074` then, and the runtime fell back to 6 dB. The mode is put back after the parse. */
static int
test_subnormal_refused_under_daz(void) {
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    static const char* const args[][4] = {
        {"dsd-neo", "--auto-ppm-snr", "0x1p-1074", NULL},
        {"dsd-neo", "--p25-vc-grace", "0x1p-1070", NULL},
        {"dsd-neo", "--input-level-warn-db", "-0x1p-1074", NULL},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof args / sizeof args[0]; i++) {
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        const unsigned int saved = _mm_getcsr();
        _mm_setcsr(saved | DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS);
        cli_run run;
        const int parsed = cli_parse(args[i], NULL, &run);
        _mm_setcsr(saved);
        if (parsed != 0) {
            return 1;
        }
        rc |= cli_refused(args[i][1], &run, "must be a number");
        cli_free(&run);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    return rc;
#else
    printf("RUNTIME_CLI_VALUES: no MXCSR on this target; the denormals-are-zero check is skipped\n");
    return 0;
#endif
}

/* Gate r2/r3: the "C"-locale number bridge answers as snprintf() does, on every platform: a sizing call and a short
   buffer get the whole length (the sizing call got -1), and a refusal (a digit count outside 1..40) leaves the
   buffer empty. */
static int
test_c_numeric_contract(void) {
    int rc = 0;
    char buf[8];
    rc |= num_check("a sizing call", dsd_format_double_c(NULL, 0U, 17, 1.5) == 3, NULL);
    rc |= num_check("a short buffer", dsd_format_double_c(buf, 2U, 17, 1.5) == 3 && strcmp(buf, "1") == 0, NULL);
    rc |= num_check("one byte short", dsd_format_double_c(buf, 3U, 17, 1.5) == 3 && strcmp(buf, "1.") == 0, NULL);
    rc |= num_check("room enough", dsd_format_double_c(buf, sizeof buf, 17, 1.5) == 3 && strcmp(buf, "1.5") == 0, NULL);
    DSD_SNPRINTF(buf, sizeof buf, "%s", "value");
    rc |= num_check("a digit count outside 1..40, buffer emptied",
                    dsd_format_double_c(buf, sizeof buf, 0, 1.5) == -1 && buf[0] == '\0', NULL);
    DSD_SNPRINTF(buf, sizeof buf, "%s", "value");
    rc |= num_check("41 digits, buffer emptied", dsd_format_double_c(buf, sizeof buf, 41, 1.5) == -1 && buf[0] == '\0',
                    NULL);
    rc |= num_check("no buffer with a size", dsd_format_double_c(NULL, 4U, 17, 1.5) == -1, NULL);
    return rc;
}

/* The bootstrap, the Android start check, a direct parse and dsd_c_numeric_init() itself, each run with the C numeric
   setup failing (@p round_mode -1: no "C" locale; -2: SSE's MXCSR rounding down alone; otherwise that rounding mode
   on this thread, restored before any check): each refuses, exit 1, saying @p want, and the parse writes no override. */
static int
start_refused_everywhere(const char* why, int round_mode, const char* want) {
    int rc = 0;
    const char* const args[] = {"dsd-neo", "--auto-ppm-snr", "1.5", NULL};
    char a0[] = "dsd-neo";
    char a1[] = "-t";
    char a2[] = "1.5";
    char* start_argv[] = {a0, a1, a2, NULL};
    char msg[256];
    msg[0] = '\0';
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    cli_capture cap;
    DSD_MEMSET(&cap, 0, sizeof cap); /* printed below even when the bootstrap never ran */
    int boot = -1;
    int boot_exit = -1;
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    /* No interactive setup, should the bootstrap go on: it would wait for a terminal. */
    rc |= dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_NO_BOOTSTRAP", "1") == 0 ? 0 : 1;
#if defined(FE_TONEAREST)
    const int saved_round = fegetround();
#endif
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    const unsigned int saved_csr = _mm_getcsr();
#endif
    if (round_mode == -1) {
        dsd_c_numeric_test_fail_init(1);
    } else if (round_mode == -2) {
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        _MM_SET_ROUNDING_MODE(_MM_ROUND_DOWN); /* SSE's rounding control only; x87's (fegetround()) stays */
#endif
    } else {
#if defined(FE_TONEAREST)
        (void)fesetround(round_mode);
#endif
    }
    const int init_rc = dsd_c_numeric_init();
    cli_run run;
    const int parsed = cli_parse(args, NULL, &run);
    /* What the refused parse left, read now: the bootstrap below clears the session layer. */
    char text[64];
    const char* read_back = dsd_env_read("DSD_NEO_AUTO_PPM_SNR_DB", text, sizeof text);
    char written[64];
    DSD_SNPRINTF(written, sizeof written, "%s", read_back != NULL ? read_back : "");
    const int start_refused = dsd_runtime_check_start_argv(3, start_argv, msg, sizeof msg);
    if (opts != NULL && state != NULL && cli_capture_begin(&cap) == 0) {
        initOpts(opts);
        initState(state);
        char* boot_argv[] = {a0, a1, a2, NULL};
        int argc_effective = 0;
        boot = dsd_runtime_bootstrap(3, boot_argv, opts, state, &argc_effective, &boot_exit);
        rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
        freeState(state);
    } else {
        rc = 1;
    }
    dsd_c_numeric_test_fail_init(0);
#if defined(FE_TONEAREST)
    (void)fesetround(saved_round);
#endif
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    _mm_setcsr(saved_csr);
#endif
    free(opts);
    free(state);
    if (parsed != 0) {
        return 1;
    }
    if (init_rc == 0 || read_back != NULL) {
        DSD_FPRINTF(stderr, "%s: init %d, the parse wrote \"%s\"\n", why, init_rc, written);
        rc = 1;
    }
    rc |= cli_refused(why, &run, want);
    cli_free(&run);
    if (!start_refused || strstr(msg, want) == NULL) {
        DSD_FPRINTF(stderr, "%s: the start check went on: \"%s\"\n", why, msg);
        rc = 1;
    }
    if (boot != DSD_BOOTSTRAP_ERROR || boot_exit != 1 || strstr(cap.err, want) == NULL) {
        DSD_FPRINTF(stderr, "%s: the bootstrap went on: boot %d exit %d\n%s\n", why, boot, boot_exit, cap.err);
        rc = 1;
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* Gate r3 (the maintainer's "fail startup once"): the "C" numeric locale is made before anything parses, and a start
   whose locale cannot be made stops, exit 1, with a message. After that no conversion can fail for want of it. */
static int
test_start_stops_without_a_c_locale(void) {
    return start_refused_everywhere("without a C locale", -1, "the C numeric locale could not be set up");
}

/* Gate r7, by the same rule: a thread that does not round to nearest stops the start, exit 1, before any number is
   read. Numbers are written as the shortest text that reads back as themselves, which only holds rounding to nearest
   (under FE_DOWNWARD 40.05 has no such text), so no option is taken or refused one by one. */
static int
test_start_stops_without_round_to_nearest(void) {
#if defined(FE_TONEAREST) && defined(FE_DOWNWARD) && defined(FE_UPWARD) && defined(FE_TOWARDZERO)
    static const int modes[] = {FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
    int rc = 0;
    for (size_t m = 0; m < sizeof modes / sizeof modes[0]; m++) {
        rc |= start_refused_everywhere("not rounding to nearest", modes[m], "rounding mode is not round-to-nearest");
    }
    if (dsd_c_numeric_init() != 0) { /* the mode back to nearest, the start goes on */
        DSD_FPRINTF(stderr, "dsd_c_numeric_init() fails after the rounding mode was restored\n");
        rc = 1;
    }
    return rc;
#else
    printf("RUNTIME_CLI_VALUES: no directed rounding in <fenv.h>; the rounding-mode check is skipped\n");
    return 0;
#endif
}

/* Gate r9: SSE arithmetic rounds by MXCSR's own control, which fegetround() need not report (glibc reads x87's on
   x86-64): a host that set only _MM_SET_ROUNDING_MODE(_MM_ROUND_DOWN) got its calculator rows read low. */
static int
test_start_stops_with_sse_rounding_down(void) {
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    return start_refused_everywhere("SSE rounding down", -2, "rounding mode is not round-to-nearest");
#else
    return 0;
#endif
}

/* Gate r9: -g and -n read the "C" locale's '.' and say their bounds and values with it, whatever LC_NUMERIC a host
   set (the refusal of "0,001" asked for "0,001..50"); and the shared strict parser refuses a subnormal by its bits
   for both, so DAZ cannot turn a nonzero -g into auto. -n keeps its rule: under 1 is auto. */
static int
gain_case(const char* what, const char* option, const char* value, int want_ok, const char* want_text, int daz) {
    const char* const args[] = {"dsd-neo", option, value, NULL};
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    cli_run run;
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    const unsigned int saved_csr = _mm_getcsr();
    if (daz) {
        _mm_setcsr(saved_csr | DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS);
    }
#else
    (void)daz;
#endif
    const int parsed = cli_parse(args, NULL, &run);
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
    _mm_setcsr(saved_csr);
#endif
    if (parsed != 0) {
        return 1;
    }
    const int ok = run.rc == DSD_PARSE_CONTINUE;
    const int rc = ok == want_ok && (want_ok || run.exit_rc == 1) && strstr(run.cap.err, want_text) != NULL ? 0 : 1;
    if (rc != 0) {
        DSD_FPRINTF(stderr, "%s: rc %d exit %d (want %s with \"%s\")\n%s\n", what, run.rc, run.exit_rc,
                    want_ok ? "taken" : "refused", want_text, run.cap.err);
    }
    cli_free(&run);
    return rc;
}

static int
test_gains_read_and_said_in_the_c_locale(void) {
    int rc = 0;
    rc |= gain_case("-g subnormal", "-g", "0x1.0p-1023", 0, "Invalid -g value", 0);
    rc |= gain_case("-g subnormal under DAZ", "-g", "0x1.0p-1023", 0, "Invalid -g value", 1);
    rc |= gain_case("-n subnormal", "-n", "0x1p-1074", 0, "Invalid -n value", 0);
    rc |= gain_case("-n under 1 is auto", "-n", "0.5", 1, "Analog Audio Out Gain set to auto", 0);
    rc |= gain_case("-n 0 is auto", "-n", "0", 1, "Analog Audio Out Gain set to auto", 0);
    rc |= gain_case("-g 0 is auto", "-g", "0", 1, "Enabling audio out auto-gain", 0);
    const char* chosen = dsd_test_use_comma_numeric_locale();
    if (chosen == NULL) {
        printf("RUNTIME_CLI_VALUES: no comma-decimal locale installed; the gain message check is skipped\n");
        return rc;
    }
    rc |= gain_case("-g 0,001", "-g", "0,001", 0, "(expected 0 for auto, or 0.001..50)", 0);
    rc |= gain_case("-g 0.001", "-g", "0.001", 1, "Setting audio out gain to 0.001\n", 0);
    rc |= gain_case("-n 1,5", "-n", "1,5", 0, "(expected under 1 (0) for auto, 1..100, or m)", 0);
    rc |= gain_case("-n 1.5", "-n", "1.5", 1, "Analog Audio Out Gain set to 1.5;", 0);
    (void)setlocale(LC_NUMERIC, "C");
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    return rc;
}

/* Gate r7: a checked refresh needs the C numeric setup too. Without it a valid "17.5" read as malformed and the
   refresh published its 6 dB default and said it had; it now publishes nothing and says so. */
static int
test_checked_refresh_needs_c_numeric(void) {
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    int rc = dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "33.5") == 0 ? 0 : 1;
    dsd_neo_config_init();
    const dsdneoRuntimeConfig* before = dsd_neo_get_config();
    rc |= dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM_SNR_DB", "17.5") == 0 ? 0 : 1;
    dsd_c_numeric_test_fail_init(1);
    const int no_locale = dsd_neo_config_init_checked();
    dsd_c_numeric_test_fail_init(0);
    const dsdneoRuntimeConfig* after_locale = dsd_neo_get_config();
    int no_round = -1;
#if defined(FE_TONEAREST) && defined(FE_DOWNWARD)
    const int saved_round = fegetround();
    (void)fesetround(FE_DOWNWARD);
    no_round = dsd_neo_config_init_checked();
    (void)fesetround(saved_round);
#endif
    const dsdneoRuntimeConfig* after_round = dsd_neo_get_config();
    if (no_locale != -1 || no_round != -1 || after_locale != before || after_round != before) {
        DSD_FPRINTF(stderr, "a checked refresh without the C numeric setup: rc %d / %d, snapshot %s, SNR %g (set %d)\n",
                    no_locale, no_round, after_round == before ? "kept" : "replaced",
                    after_round ? after_round->auto_ppm_snr_db : 0.0,
                    after_round ? after_round->auto_ppm_snr_db_is_set : 0);
        rc = 1;
    }
    rc |= dsd_neo_config_init_checked() == 0 && dsd_neo_get_config()->auto_ppm_snr_db_is_set ? 0 : 1;
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* Gate r2: the bootstrap picks its config file from a config it published, checked. With a host's DSD_NEO_CONFIG moved
   from A to B and the refresh that would read B failing, it used to load A (still the active snapshot's) and keep it
   as the autosave path; it now refuses to start, exit 1, with no config loaded. */
static int
test_bootstrap_needs_a_published_config(void) {
    char dir[DSD_TEST_PATH_MAX];
    char ini_a[DSD_TEST_PATH_MAX];
    char ini_b[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "runtime_cli_values_boot")
        || dsd_test_path_join(ini_a, sizeof ini_a, dir, "A.ini")
        || dsd_test_path_join(ini_b, sizeof ini_b, dir, "B.ini")) {
        return 1;
    }

    static const struct {
        const char* path_tag;
        const char* text;
    } files[] = {{"A", "[recording]\nrdio_api_url = \"http://a.invalid:8080\"\n"},
                 {"B", "[recording]\nrdio_api_url = \"http://b.invalid:8080\"\n"}};

    for (size_t i = 0; i < 2; i++) {
        FILE* fp = dsd_fopen_private(i == 0 ? ini_a : ini_b, "wb");
        if (fp == NULL) {
            return 1;
        }
        (void)fputs(files[i].text, fp);
        (void)fclose(fp);
    }
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", ini_a) == 0 ? 0 : 1;
    dsd_neo_config_init(); /* A is published */
    rc |= dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", ini_b) == 0 ? 0 : 1;

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    cli_capture cap;
    if (!opts || !state || cli_capture_begin(&cap) != 0) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char* argv[] = {arg0, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    dsd_neo_config_test_build_throws(1);
    const int boot = dsd_runtime_bootstrap(1, argv, opts, state, &argc_effective, &exit_rc);
    dsd_neo_config_test_build_throws(0);
    rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
    if (boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1 || strstr(opts->rdio_api_url, "a.invalid") != NULL
        || strstr(cap.err, "Could not publish the runtime config") == NULL) {
        DSD_FPRINTF(stderr, "a bootstrap without a published config: boot %d exit %d url \"%s\"\n%s\n", boot, exit_rc,
                    opts->rdio_api_url, cap.err);
        rc = 1;
    }
    /* Issue #1043: a --profile with no config is refused after the publication, so its failure is still the one said,
       and no --no-config notice comes before it. */
    freeState(state);
    initOpts(opts);
    initState(state);
    rc |= dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", NULL) == 0 ? 0 : 1;
    char profile_opt[] = "--profile";
    char profile_name[] = "p";
    char no_config[] = "--no-config";
    char* profiled[] = {arg0, profile_opt, profile_name, no_config, NULL};
    if (cli_capture_begin(&cap) == 0) {
        exit_rc = -1;
        dsd_neo_config_test_build_throws(1);
        const int refused = dsd_runtime_bootstrap(4, profiled, opts, state, &argc_effective, &exit_rc);
        dsd_neo_config_test_build_throws(0);
        rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
        if (refused != DSD_BOOTSTRAP_ERROR || exit_rc != 1
            || strstr(cap.err, "Could not publish the runtime config") == NULL
            || strstr(cap.err, "needs a config") != NULL || strstr(cap.err, "NOTICE") != NULL) {
            DSD_FPRINTF(stderr, "a profile with no config and no published config: boot %d exit %d\n%s\n", refused,
                        exit_rc, cap.err);
            rc = 1;
        }
    } else {
        rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    (void)dsd_test_unsetenv("DSD_NEO_NO_BOOTSTRAP");
    dsd_neo_config_init();
    static const char* const names[] = {"A.ini", "B.ini", NULL};
    rc |= dsd_test_remove_temp_dir(dir, names) == 0 ? 0 : 1;
    return rc;
}

/* Armed by test_bootstrap_reads_one_config_snapshot() alone: the log tap stays installed for the process. */
static int g_long_config_tap_armed;
static int g_long_config_tap_fired;

/* A log tap that, at the --no-config notice, publishes a snapshot with a DSD_NEO_CONFIG too long to hold and then the
   one before it again (issue #1043, gate r3: a refresh between the bootstrap's reads). */
static void
publish_long_config_at_notice(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    if (!g_long_config_tap_armed || text == NULL || strstr(text, "--no-config has no effect") == NULL) {
        return;
    }
    g_long_config_tap_fired++;
    /* Left set until the bootstrap returns (the test clears the layer): a second read of the variable would see it. */
    (void)dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_CONFIG", (const char*)ctx);
    (void)dsd_neo_config_init_checked();
}

/* Issue #1043 (gate r3): the bootstrap reads DSD_NEO_CONFIG once, so a refresh another thread publishes meanwhile
   neither refuses the path it took nor lets a cut one load. */
static int
test_bootstrap_reads_one_config_snapshot(void) {
    char dir[DSD_TEST_PATH_MAX];
    char ini[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "runtime_cli_values_snap")
        || dsd_test_path_join(ini, sizeof ini, dir, "a.ini")) {
        return 1;
    }
    FILE* fp = dsd_fopen_private(ini, "wb");
    if (fp == NULL) {
        return 1;
    }
    (void)fputs("[profile.p]\nmode.decode = \"dmr\"\n", fp);
    (void)fclose(fp);
    static char long_path[1100];
    DSD_MEMSET(long_path, 'l', sizeof long_path - 1U);
    long_path[0] = '/';
    long_path[sizeof long_path - 1U] = '\0';
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", ini) == 0 ? 0 : 1;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    cli_capture cap;
    if (!opts || !state || cli_capture_begin(&cap) != 0) {
        free(opts);
        free(state);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char profile[] = "--profile";
    char name[] = "p";
    char no_config[] = "--no-config";
    char list[] = "--list-profiles";
    char* argv[] = {arg0, profile, name, no_config, list, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    dsd_neo_log_set_tap(publish_long_config_at_notice, long_path); /* installed once, for the process */
    g_long_config_tap_fired = 0;
    g_long_config_tap_armed = 1;
    const int boot = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);
    g_long_config_tap_armed = 0;
    rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
    if (g_long_config_tap_fired != 1 || exit_rc != 0 || strstr(cap.out, "  p\n") == NULL
        || strstr(cap.err, "too long") != NULL) {
        DSD_FPRINTF(stderr, "a refresh during the bootstrap: boot %d exit %d\n%s\n%s\n", boot, exit_rc, cap.out,
                    cap.err);
        rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    (void)dsd_test_unsetenv("DSD_NEO_NO_BOOTSTRAP");
    dsd_neo_config_init();
    static const char* const names[] = {"a.ini", NULL};
    rc |= dsd_test_remove_temp_dir(dir, names) == 0 ? 0 : 1;
    return rc;
}

/* Issue #1043 (gate r2): a DSD_NEO_CONFIG longer than a start keeps is refused as too long by the bootstrap, with a
   profile or not, never as another file's spelling and never loaded cut. The start check leaves its length to the start
   (a decided limit: the apps never set it). */
static void move_config_env(void* ctx);

static int
test_long_config_env_refused_whole(void) {
    char long_path[1100];
    DSD_MEMSET(long_path, 'd', sizeof long_path - 1U);
    long_path[0] = '/';
    for (size_t k = 200; k + 1U < sizeof long_path - 1U; k += 200) {
        long_path[k] = '/'; /* components a file system could hold */
    }
    long_path[sizeof long_path - 1U] = '\0';
    int rc = 0;
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    rc |= dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", long_path) == 0 ? 0 : 1;
    char arg0[] = "dsd-neo";
    char help[] = "-h";
    char* start_argv[] = {arg0, help, NULL};
    char msg[256];
    if (dsd_runtime_check_start_argv(2, start_argv, msg, sizeof msg) != 0) {
        DSD_FPRINTF(stderr, "the start check judged a long DSD_NEO_CONFIG: \"%s\"\n", msg);
        rc = 1;
    }
    /* 0: no profile; 1: a validation of the same value; 2: of another file, said as too long before any spelling */
    for (int profiled = 0; profiled < 3; profiled++) {
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        cli_capture cap;
        if (!opts || !state || cli_capture_begin(&cap) != 0) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char profile[] = "--profile";
        char name[] = "p";
        char validate[] = "--validate-config";
        char* plain_argv[] = {arg0, help, NULL};
        char other[] = "other.ini";
        char* profiled_argv[] = {arg0, profile, name, validate, profiled == 2 ? other : long_path, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        const int boot = profiled ? dsd_runtime_bootstrap(5, profiled_argv, opts, state, &argc_effective, &exit_rc)
                                  : dsd_runtime_bootstrap(2, plain_argv, opts, state, &argc_effective, &exit_rc);
        rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
        if (boot != DSD_BOOTSTRAP_ERROR || exit_rc != 1
            || strstr(cap.err, "Config path is too long (at most 1023 bytes)") == NULL
            || strstr(cap.err, "with --profile it checks") != NULL || strstr(cap.err, "Usage") != NULL
            || strstr(cap.err, "does not exist") != NULL) {
            DSD_FPRINTF(stderr, "a long DSD_NEO_CONFIG (profile %d): boot %d exit %d\n%s\n", profiled, boot, exit_rc,
                        cap.err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
        rc |= dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", long_path) == 0 ? 0 : 1;
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
    (void)dsd_test_unsetenv("DSD_NEO_NO_BOOTSTRAP");
    dsd_neo_config_init();
    return rc;
}

/* Moves DSD_NEO_CONFIG's host value to the path @p ctx once the refresh read it (issue #1043). */
static void
move_config_env(void* ctx) {
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", (const char*)ctx);
}

/* Issue #1043 (gates r1, r4): the bootstrap judges --profile's --validate-config against DSD_NEO_CONFIG as it read it,
   once, after the runtime config's publication: the path its load reads. A host that moves the variable while the
   publication runs moves both: the file the profile loads from is the file validated, never one and the other. */
static int
test_bootstrap_judges_the_published_config_path(void) {
    char dir[DSD_TEST_PATH_MAX];
    char ini_a[DSD_TEST_PATH_MAX];
    /* Static: the after-read hook keeps it as its context in a global until it is disarmed. */
    static char ini_b[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "runtime_cli_values_moved")
        || dsd_test_path_join(ini_a, sizeof ini_a, dir, "A.ini")
        || dsd_test_path_join(ini_b, sizeof ini_b, dir, "B.ini")) {
        return 1;
    }
    for (int i = 0; i < 2; i++) {
        FILE* fp = dsd_fopen_private(i == 0 ? ini_a : ini_b, "wb");
        if (fp == NULL) {
            return 1;
        }
        (void)fputs("[profile.p]\nmode.decode = \"dmr\"\n", fp);
        (void)fclose(fp);
    }
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = 0;
    for (int validate_b = 0; validate_b < 2; validate_b++) {
        rc |= dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", ini_a) == 0 ? 0 : 1;
        dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
        cli_capture cap;
        if (!opts || !state || cli_capture_begin(&cap) != 0) {
            free(opts);
            free(state);
            return 1;
        }
        initOpts(opts);
        initState(state);
        char arg0[] = "dsd-neo";
        char profile[] = "--profile";
        char name[] = "p";
        char validate[] = "--validate-config";
        char* argv[] = {arg0, profile, name, validate, validate_b ? ini_b : ini_a, NULL};
        int argc_effective = 0;
        int exit_rc = -1;
        dsd_neo_config_test_after_read(move_config_env, ini_b);
        const int boot = dsd_runtime_bootstrap(5, argv, opts, state, &argc_effective, &exit_rc);
        dsd_neo_config_test_after_read(NULL, NULL);
        rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
        char ok_line[DSD_TEST_PATH_MAX + 8];
        DSD_SNPRINTF(ok_line, sizeof ok_line, "%s: OK", ini_b);
        /* The file loaded, by the path the start kept (the notice's text may be shown in ASCII) */
        const int loaded_b = strcmp(state->config_autosave_path, ini_b) == 0;
        const int ok = validate_b ? (exit_rc == 0 && strstr(cap.err, ok_line) != NULL && loaded_b)
                                  : (boot == DSD_BOOTSTRAP_ERROR && exit_rc == 1
                                     && strstr(cap.err, "--validate-config (argument 3): with --profile") != NULL
                                     && strstr(cap.err, "Loaded user config") == NULL);
        if (!ok) {
            DSD_FPRINTF(stderr, "DSD_NEO_CONFIG moved after its publication (validate %s): boot %d exit %d\n%s\n",
                        validate_b ? "B" : "A", boot, exit_rc, cap.err);
            rc = 1;
        }
        freeState(state);
        free(opts);
        free(state);
        dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    }
    (void)dsd_test_unsetenv("DSD_NEO_NO_BOOTSTRAP");
    dsd_neo_config_init();
    static const char* const names[] = {"A.ini", "B.ini", NULL};
    rc |= dsd_test_remove_temp_dir(dir, names) == 0 ? 0 : 1;
    return rc;
}

/* Issue #1043: a diagnostic that cannot be kept (its array cannot grow) still counts, and is counted as dropped, so a
   validation never passes for want of room to say why it did not, and --validate-config never prints OK over it. */
static int
test_dropped_diagnostics_fail_validation(void) {
    int rc = 0;
    dsdcfg_diagnostics_t diags;
    dsdcfg_diags_init(&diags);
    dsdcfg_test_fail_diag_growth(0, 1);
    dsdcfg_diags_add(&diags, DSDCFG_DIAG_ERROR, 3, "mode", "decode", "first");
    dsdcfg_diags_add(&diags, DSDCFG_DIAG_WARNING, 4, "mode", "decode", "second");
    if (diags.count != 1 || diags.error_count != 1 || diags.warning_count != 1 || diags.dropped != 1
        || strcmp(diags.items[0].message, "second") != 0) {
        DSD_FPRINTF(stderr, "a first growth that fails: count %d errors %d warnings %d dropped %d\n", diags.count,
                    diags.error_count, diags.warning_count, diags.dropped);
        rc = 1;
    }
    dsdcfg_diags_free(&diags);
    dsdcfg_test_fail_diag_growth(1, 1); /* the second growth, at the ninth diagnostic */
    for (int i = 0; i < 9; i++) {
        dsdcfg_diags_add(&diags, DSDCFG_DIAG_WARNING, i + 1, "", "", "w");
    }
    if (diags.count != 8 || diags.warning_count != 9 || diags.dropped != 1) {
        DSD_FPRINTF(stderr, "a later growth that fails: count %d warnings %d dropped %d\n", diags.count,
                    diags.warning_count, diags.dropped);
        rc = 1;
    }
    dsdcfg_diags_free(&diags);
    dsdcfg_test_fail_diag_growth(0, 0);
    /* The counts stop at INT_MAX, positive, a dropped one included. */
    dsdcfg_diags_init(&diags);
    diags.error_count = INT_MAX;
    diags.warning_count = INT_MAX;
    diags.dropped = INT_MAX;
    dsdcfg_test_fail_diag_growth(0, 3);
    dsdcfg_diags_add(&diags, DSDCFG_DIAG_ERROR, 1, "", "", "e");
    dsdcfg_diags_add(&diags, DSDCFG_DIAG_WARNING, 2, "", "", "w");
    dsdcfg_test_fail_diag_growth(0, 0);
    if (diags.error_count != INT_MAX || diags.warning_count != INT_MAX || diags.dropped != INT_MAX) {
        DSD_FPRINTF(stderr, "the counts passed INT_MAX: %d %d %d\n", diags.error_count, diags.warning_count,
                    diags.dropped);
        rc = 1;
    }
    dsdcfg_diags_free(&diags);

    /* The validator and --validate-config: a file whose only diagnostic is a warning (OK before, with nowhere to keep
       it); every growth fails. */
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_values_dropped");
    FILE* fp = fd >= 0 ? dsd_test_fdopen(fd, "wb") : NULL;
    if (fp == NULL) {
        return 1;
    }
    (void)fputs("[mode]\ndmr_lrrp_ports = \"99999999\"\n", fp);
    (void)fclose(fp);
    dsdcfg_diagnostics_t validated;
    dsdcfg_diags_init(&validated);
    dsdcfg_test_fail_diag_growth(0, 1000);
    const int validated_rc = dsd_user_config_validate(path, &validated);
    dsdcfg_test_fail_diag_growth(0, 0);
    if (validated_rc == 0 || validated.dropped < 1 || validated.warning_count < 1 || validated.count != 0) {
        DSD_FPRINTF(stderr, "a validation that kept nothing: rc %d dropped %d warnings %d\n", validated_rc,
                    validated.dropped, validated.warning_count);
        rc = 1;
    }
    dsdcfg_diags_free(&validated);
    /* Only a later warning dropped (the second growth fails): the validation fails all the same. */
    char many_path[DSD_TEST_PATH_MAX];
    const int many_fd = dsd_test_mkstemp(many_path, sizeof many_path, "runtime_cli_values_dropped_many");
    FILE* many_fp = many_fd >= 0 ? dsd_test_fdopen(many_fd, "wb") : NULL;
    if (many_fp == NULL) {
        (void)remove(path);
        return 1;
    }
    for (int i = 0; i < 12; i++) {
        (void)DSD_FPRINTF(many_fp, "[profile.p%d]\nmode.dmr_lrrp_ports = \"99999999\"\n", i);
    }
    (void)fclose(many_fp);
    dsdcfg_diags_init(&validated);
    dsdcfg_test_fail_diag_growth(1, 1000);
    const int later_rc = dsd_user_config_validate(many_path, &validated);
    dsdcfg_test_fail_diag_growth(0, 0);
    if (later_rc == 0 || validated.dropped < 1 || validated.count != 8) {
        DSD_FPRINTF(stderr, "a validation that dropped a later warning: rc %d dropped %d kept %d\n", later_rc,
                    validated.dropped, validated.count);
        rc = 1;
    }
    dsdcfg_diags_free(&validated);
    (void)remove(many_path);

    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    cli_capture cap;
    if (!opts || !state || cli_capture_begin(&cap) != 0) {
        free(opts);
        free(state);
        (void)remove(path);
        return 1;
    }
    initOpts(opts);
    initState(state);
    char arg0[] = "dsd-neo";
    char validate[] = "--validate-config";
    char* argv[] = {arg0, validate, path, NULL};
    int argc_effective = 0;
    int exit_rc = -1;
    dsdcfg_test_fail_diag_growth(0, 1000);
    (void)dsd_runtime_bootstrap(3, argv, opts, state, &argc_effective, &exit_rc);
    dsdcfg_test_fail_diag_growth(0, 0);
    rc |= cli_capture_end(&cap) == 0 ? 0 : 1;
    if (exit_rc != 1 || strstr(cap.err, ": OK") != NULL || strstr(cap.err, "validation incomplete") == NULL) {
        DSD_FPRINTF(stderr, "--validate-config that kept nothing: exit %d\n%s\n", exit_rc, cap.err);
        rc = 1;
    }
    freeState(state);
    free(opts);
    free(state);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    (void)dsd_test_unsetenv("DSD_NEO_NO_BOOTSTRAP");
    (void)remove(path);
    return rc;
}

/* Gate r2: once the calculator has printed its map, nothing that can fail runs: its settings were published before it
   ran, so a refresh of the environment after it that fails does not turn a printed map into exit 1. The third
   refresh of the parse (its start, the calculator's, the end) fails here. Other one-shots still publish at the end. */
static int
test_calculator_map_is_the_last_word(void) {
    char dir[DSD_TEST_PATH_MAX];
    char csv[DSD_TEST_PATH_MAX];
    if (calc_csv_make(dir, sizeof dir, csv, sizeof csv, "F.csv", "freq\n451000000\n451012500\n") != 0) {
        return 1;
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    const char* const args[] = {"dsd-neo", "--calc-lcn", csv, "--calc-step", "12500", NULL};
    dsd_neo_config_test_build_throws_after(2, 1);
    cli_run run;
    const int parsed = cli_parse(args, NULL, &run);
    dsd_neo_config_test_build_throws(0);
    int rc = parsed == 0 ? 0 : 1;
    if (parsed == 0) {
        rc |= num_check("the map stands",
                        run.rc == DSD_PARSE_ONE_SHOT && run.exit_rc == 0
                            && strstr(run.cap.out, "lcn,freq\n1,451000000\n2,451012500\n") != NULL,
                        &run);
        cli_free(&run);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    static const char* const files[] = {"F.csv", NULL};
    rc |= dsd_test_remove_temp_dir(dir, files) == 0 ? 0 : 1;
    return rc;
}

/* Gate r4: an override is written with the shortest text that reads back as the same double, checked by reading it
   back; each of these is taken, its override reading back as the very value the parse read, and the runtime takes it
   (the exact control 1.5 published bit for bit). Other rounding modes stop the start (gate r7). */
static int
test_overrides_exact_in_round_to_nearest(void) {
    static const char* const values[] = {"1.5",    "2.2250738585072014e-308", "0.1", "40.05",
                                         "1e-300", "59.999999999999993"};
    int rc = 0;
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        const char* const args[] = {"dsd-neo", "--auto-ppm-snr", values[i], NULL};
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        cli_run run;
        if (cli_parse(args, NULL, &run) != 0) {
            return 1;
        }
        char* want_end = NULL;
        const double want = dsd_strtod_c(values[i], &want_end);
        char text[64];
        const char* written = dsd_env_read("DSD_NEO_AUTO_PPM_SNR_DB", text, sizeof text);
        char* back_end = NULL;
        const double back = written != NULL ? dsd_strtod_c(written, &back_end) : 0.0;
        const dsdneoRuntimeConfig* c = dsd_neo_get_config();
        const int ok = want_end != values[i] && *want_end == '\0' && written != NULL && back_end != written
                       && *back_end == '\0' && run.rc == DSD_PARSE_CONTINUE && dsd_double_same_bits(back, want)
                       && c != NULL && c->auto_ppm_snr_db_is_set
                       && (i != 0U || dsd_double_same_bits(c->auto_ppm_snr_db, 1.5));
        if (!ok) {
            DSD_FPRINTF(stderr, "--auto-ppm-snr %s: rc %d, written %s, published set %d\n", values[i], run.rc,
                        written ? written : "-", c ? c->auto_ppm_snr_db_is_set : 0);
            rc = 1;
        }
        cli_free(&run);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_neo_config_init();
    return rc;
}

/* Gate r4: a success notice says the value applied as it reads back exactly ("%g" said 10% for 10.00001 %, which
   does not extend a call averaging 10 %). */
static int
test_notices_say_the_exact_value(void) {
    const char* const args[] = {"dsd-neo", "--p25-p1-err-hold-pct", "10.00001", "--input-level-warn-db", "-40.00001",
                                NULL};
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    cli_run run;
    if (cli_parse(args, NULL, &run) != 0) {
        return 1;
    }
    int rc = num_check("the exact threshold in the notices",
                       strstr(run.cap.err, "Error-hold threshold set to 10.00001%") != NULL
                           && strstr(run.cap.err, "Low input warning threshold: -40.00001 dBFS") != NULL,
                       &run);
    cli_free(&run);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    return rc;
}

/* Gate r6: a threshold that is not finite has text that reads back ("inf", "nan"), but the loader refuses it: a save
   or an export fails rather than write a file that loads back with the default. */
static int
test_config_save_refuses_non_finite(void) {
    static const double values[] = {INFINITY, -INFINITY, NAN};
    int rc = 0;
    for (size_t i = 0; i < sizeof values / sizeof values[0]; i++) {
        char path[DSD_TEST_PATH_MAX];
        const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_values_nonfinite");
        if (fd < 0) {
            return 1;
        }
        static const char k_kept[] = "[input]\ninput_warn_db = -30.0\n";
        rc |= (size_t)dsd_write(fd, k_kept, sizeof k_kept - 1U) == sizeof k_kept - 1U ? 0 : 1;
        dsd_close(fd);
        dsdneoUserConfig* cfg = (dsdneoUserConfig*)calloc(1, sizeof *cfg);
        if (cfg == NULL) {
            (void)dsd_remove_file(path);
            return 1;
        }
        dsd_user_config_init(cfg);
        cfg->has_input = 1;
        cfg->input_source = DSDCFG_INPUT_RTL;
        cfg->input_warn_db = values[i];
        cfg->input_warn_db_is_set = 1;
        const int saved = dsd_user_config_save_atomic(path, cfg);
        char back[256];
        FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
        size_t got = 0;
        if (fp != NULL) {
            got = fread(back, 1U, sizeof back - 1U, fp);
            (void)fclose(fp);
        }
        back[got] = '\0';
        char shown[256];
        shown[0] = '\0';
        char out_path[DSD_TEST_PATH_MAX];
        const int out_fd = dsd_test_mkstemp(out_path, sizeof out_path, "runtime_cli_values_render");
        FILE* out = NULL;
        if (out_fd >= 0) {
            dsd_close(out_fd);
            out = dsd_fopen_private(out_path, "w+b");
        }
        const int rendered = out != NULL ? dsd_user_config_render_ini(cfg, out) : 0;
        if (out != NULL) {
            (void)fclose(out);
            FILE* in = dsd_fopen_existing_regular_file(out_path, "rb");
            if (in != NULL) {
                const size_t n = fread(shown, 1U, sizeof shown - 1U, in);
                shown[n] = '\0';
                (void)fclose(in);
            }
        }
        if (out_fd >= 0) {
            (void)dsd_remove_file(out_path);
        }
        if (saved == 0 || strcmp(back, k_kept) != 0 || rendered == 0 || shown[0] != '\0') {
            DSD_FPRINTF(stderr, "a %g threshold: save %d, file:\n%s\nrender %d:\n%s\n", values[i], saved, back,
                        rendered, shown);
            rc = 1;
        }
        free(cfg);
        (void)dsd_remove_file(path);
    }
    return rc;
}

/* Gate r4: a config save whose number cannot be written fails and leaves the file as it was. A direct library caller
   that never ran dsd_c_numeric_init() reaches it when the "C" locale cannot be made: the save used to succeed with
   "input_warn_db = .0". */
static int
test_config_save_fails_without_a_number(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_values_save");
    if (fd < 0) {
        return 1;
    }
    static const char k_kept[] = "[input]\ninput_warn_db = -30.0\n";
    int rc = (size_t)dsd_write(fd, k_kept, sizeof k_kept - 1U) == sizeof k_kept - 1U ? 0 : 1;
    dsd_close(fd);
    dsdneoUserConfig* cfg = (dsdneoUserConfig*)calloc(1, sizeof *cfg);
    if (cfg == NULL) {
        (void)dsd_remove_file(path);
        return 1;
    }
    dsd_user_config_init(cfg);
    cfg->has_input = 1;
    cfg->input_source = DSDCFG_INPUT_RTL;
    cfg->input_warn_db = -40.05;
    cfg->input_warn_db_is_set = 1;
    dsd_c_numeric_test_fail_init(1);
    const int saved = dsd_user_config_save_atomic(path, cfg);
    dsd_c_numeric_test_fail_init(0);
    char back[256];
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    size_t got = 0;
    if (fp != NULL) {
        got = fread(back, 1U, sizeof back - 1U, fp);
        (void)fclose(fp);
    }
    back[got] = '\0';
    if (saved == 0 || strcmp(back, k_kept) != 0) {
        DSD_FPRINTF(stderr, "a save without a number: rc %d, file now:\n%s\n", saved, back);
        rc = 1;
    }
    free(cfg);
    (void)dsd_remove_file(path);
    return rc;
}

/* The help: --rdio-api-url says it needs its URL, -m lists every letter it takes, and no example fails to parse (the
   -fP example passed -S 'Hello World', which is no keystream). */
static int
test_help_text(void) {
    cli_capture* cap = (cli_capture*)calloc(1, sizeof(cli_capture));
    if (!cap || cli_capture_begin(cap) != 0) {
        free(cap);
        return 1;
    }
    dsd_cli_usage();
    if (cli_capture_end(cap) != 0) {
        free(cap);
        return 1;
    }
    int rc = 0;
    static const char* const want[] = {
        "--rdio-api-url <url>  rdio-scanner API base URL; the option needs the URL after it",
        "without a scheme is http, but one whose host starts with ftp., imap. and the like, or",
        "one with user:password@, needs http:// or https:// in front; a scheme must be http://",
        "or https://. Leave the option out to keep the config's rdio_api_url or the default,",
        "  -m3           C4FM demod with P25p2 sync, 10 samples per symbol at 48 kHz (locks demod)",
        "  -m4           P25p2 6000 sps timing",
        /* issue #1037 part 2: the ranges the value pass checks, the three options that do nothing, the calculator's
           pairing */
        "      --p25-min-follow-dwell <s>  P25: Deprecated, no effect (0-120; will be removed)",
        "      --p25-cc-grace <s>     P25: CC hunt grace window (0-30 s) before treating CC as lost",
        "      --auto-ppm-snr <dB>    Set SNR gate for auto PPM, 0-60 dB (default 6)",
        "      --calc-step <hz>       Override inferred channel step (Hz, e.g., 12500). Needs --calc-lcn.",
        /* issue #1138: cmd's caret, every decoder -F relaxes, and the nonzero rule the parser enforces */
        "during hunt (\"-^\" in Windows cmd)",
        "  -F            Relax P25 Phase 1 Data Header/Block CRC Pass/Fail",
        "M17 AES-128/192/256 key (32/48/64 digits, not all zero)",
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        if (strstr(cap->out, want[i]) == NULL) {
            DSD_FPRINTF(stderr, "help lacks \"%s\"\n", want[i]);
            rc = 1;
        }
    }
    if (strstr(cap->out, "Hello World") != NULL) {
        DSD_FPRINTF(stderr, "help still passes -S 'Hello World'\n");
        rc = 1;
    }
    free(cap);
    return rc;
}

/* The -H key fields one parse installed. */
static int
help_h_keys_equal(const dsd_state* a, const dsd_state* b) {
    return a->H == b->H && a->K1 == b->K1 && a->K2 == b->K2 && a->K3 == b->K3 && a->K4 == b->K4
           && a->hytera_key_segments == b->hytera_key_segments && memcmp(a->A1, b->A1, sizeof a->A1) == 0
           && memcmp(a->A2, b->A2, sizeof a->A2) == 0 && memcmp(a->A3, b->A3, sizeof a->A3) == 0
           && memcmp(a->A4, b->A4, sizeof a->A4) == 0 && memcmp(a->aes_key, b->aes_key, sizeof a->aes_key) == 0
           && memcmp(a->aes_key_loaded, b->aes_key_loaded, sizeof a->aes_key_loaded) == 0;
}

/* What the vendor key one parse installed does to a fixed voice frame, taken right after the parse (PC4 and EP keep
   their keystream outside the state, so the next parse replaces it). */
static void
help_fill_frame(char frame[49]) {
    for (int i = 0; i < 49; i++) {
        frame[i] = (char)((i * 7 + 1) & 1);
    }
}

static void
help_vendor_frame(const char* option, dsd_state* st, char frame[49]) {
    help_fill_frame(frame);
    if (strcmp(option, "-!") == 0) {
        (void)tyt_ap_pc4_apply_frame49(st, frame);
    } else if (strcmp(option, "-@") == 0) {
        (void)retevis_rc2_apply_frame49(st, frame);
    } else {
        (void)tyt_ep_aes_apply_frame49(st, frame);
    }
}

/* Whether one parse of @p option installed the key an example of @p digits digits stands for: -H's segment count and,
   above 10 digits, its AES key for both slots; a vendor key's enforcement flag. */
static int
help_key_installed(const char* option, const dsd_state* st, size_t digits) {
    if (strcmp(option, "-H") == 0) {
        const unsigned segments = digits == 10U ? 1U : (unsigned)(digits / 16U);
        const int aes = digits > 10U ? 1 : 0;
        const unsigned aes_segments = aes ? segments : 0U;
        return st->hytera_key_segments == segments && st->aes_key_loaded[0] == aes && st->aes_key_loaded[1] == aes
               && st->aes_key_segments[0] == aes_segments && st->aes_key_segments[1] == aes_segments;
    }
    if (strcmp(option, "-!") == 0) {
        return st->tyt_ap == 1;
    }
    if (strcmp(option, "-@") == 0) {
        return st->retevis_ap == 1;
    }
    return st->tyt_ep == 1;
}

/* The two forms of a key example: @p grouped holds spaces (the example as shown, or for one shown in one run its digits
   in groups: 5 and 5 for 10 digits, else 16 each), @p run the digits alone. Returns the digit count. */
static size_t
help_key_variants(const char* value, char grouped[96], char run[96]) {
    size_t n = 0;
    for (const char* p = value; *p != '\0' && n + 1U < 96U; p++) {
        if (*p != ' ') {
            run[n++] = *p;
        }
    }
    run[n] = '\0';
    if (strchr(value, ' ') != NULL) {
        DSD_SNPRINTF(grouped, 96U, "%s", value);
        return n;
    }
    const size_t group = n == 10U ? 5U : 16U;
    size_t g = 0;
    for (size_t i = 0; i < n && g + 2U < 96U; i++) {
        if (i != 0U && i % group == 0U) {
            grouped[g++] = ' ';
        }
        grouped[g++] = run[i];
    }
    grouped[g] = '\0';
    return n;
}

/* Whether the grouped and the ungrouped parse of @p option are the same installed key: the same -H fields, or the same
   effect of the vendor key on a voice frame (@p frames, taken right after each parse), which it changes. */
static int
help_same_key(const char* option, const cli_run* grouped, const cli_run* ungrouped, size_t digits, char frames[2][49]) {
    if (grouped->rc != DSD_PARSE_CONTINUE || ungrouped->rc != DSD_PARSE_CONTINUE
        || !help_key_installed(option, grouped->state, digits)
        || !help_key_installed(option, ungrouped->state, digits)) {
        return 0;
    }
    if (strcmp(option, "-H") == 0) {
        return help_h_keys_equal(grouped->state, ungrouped->state);
    }
    char plain[49];
    help_fill_frame(plain);
    return memcmp(frames[0], frames[1], sizeof frames[0]) == 0 && memcmp(frames[0], plain, sizeof plain) != 0;
}

/* One key example of the help (@p value as the shell hands it over): it loads through the parser in groups and in one
   run, each installing the key, and the two are the same key (help_same_key()). Returns its digit count, or -1. */
static int
help_key_example_loads(const char* option, const char* value) {
    char grouped_text[96];
    char run_text[96];
    const size_t n = help_key_variants(value, grouped_text, run_text);
    const char* const grouped_args[] = {"dsd-neo", option, grouped_text, NULL};
    const char* const run_args[] = {"dsd-neo", option, run_text, NULL};
    const int h = strcmp(option, "-H") == 0;
    char frames[2][49];
    cli_run grouped;
    cli_run ungrouped;
    if (cli_parse(grouped_args, NULL, &grouped) != 0) {
        return -1;
    }
    if (!h) {
        help_vendor_frame(option, grouped.state, frames[0]);
    }
    if (cli_parse(run_args, NULL, &ungrouped) != 0) {
        cli_free(&grouped);
        return -1;
    }
    if (!h) {
        help_vendor_frame(option, ungrouped.state, frames[1]);
    }
    const int ok = help_same_key(option, &grouped, &ungrouped, n, frames);
    if (!ok) {
        DSD_FPRINTF(stderr, "help example %s \"%s\" does not load (rc %d/%d) or loads another key\n", option,
                    grouped_text, grouped.rc, ungrouped.rc);
    }
    cli_free(&grouped);
    cli_free(&ungrouped);
    return ok ? (int)n : -1;
}

/* A help line that still shows a single-quoted value or asks for single quotes (said). */
static int
help_line_single_quoted(const char* line) {
    static const char* const banned[] = {"-H '", "-! '", "-@ '", "-5 '", "Single Quotation", "single quotes"};
    for (size_t i = 0; i < sizeof banned / sizeof banned[0]; i++) {
        if (strstr(line, banned[i]) != NULL) {
            DSD_FPRINTF(stderr, "help still shows a single-quoted value: \"%s\"\n", line);
            return 1;
        }
    }
    return 0;
}

/* The value of an indented help line showing an example of @p option ("-H 0B57935150", "-H \"AB CD\""), as a shell
   hands it over, into @p out. 1 for an example in one run, 2 for one in double quotes, 0 for another line, -1 for an
   example quoted wrong (said). */
static int
help_example_value(const char* line, const char* option, char* out, size_t out_size) {
    const char* t = line + strspn(line, " ");
    const size_t len = strlen(option);
    if (t == line || strncmp(t, option, len) != 0 || t[len] != ' ') {
        return 0;
    }
    const char* v = t + len + 1;
    if (*v != '"' && dsd_hex_nibble_value((unsigned char)*v) < 0) {
        return 0; /* the option's own entry ("-H <hex> ...") */
    }
    const size_t vlen = strlen(v);
    if (*v != '"') {
        if (vlen >= out_size || strchr(v, ' ') != NULL) {
            DSD_FPRINTF(stderr, "help example \"%s\" holds spaces outside double quotes\n", t);
            return -1;
        }
        DSD_SNPRINTF(out, out_size, "%s", v);
        return 1;
    }
    if (vlen < 2U || v[vlen - 1U] != '"' || vlen - 2U >= out_size) {
        DSD_FPRINTF(stderr, "help example \"%s\" opens a quote it does not close\n", t);
        return -1;
    }
    DSD_MEMCPY(out, v + 1, vlen - 2U);
    out[vlen - 2U] = '\0';
    return 2;
}

/* The key switches whose examples the help shows, how many of each, and their widths (bit 0: 10 digits, 1: 32,
   2: 64). */
typedef struct {
    const char* option;
    int want_examples;
    int want_quoted; /* of them in double quotes, holding spaces */
    unsigned want_widths;
    int count;
    int quoted;
    unsigned widths;
    int unspaced_64;
} help_key_switch;

/* The width bit of a key of @p digits digits (help_key_switch). */
static unsigned
help_width_bit(int digits) {
    if (digits == 10) {
        return 1U;
    }
    if (digits == 32) {
        return 2U;
    }
    return digits == 64 ? 4U : 0U;
}

/* One help line against every switch: 0, or 1 when an example of one is wrong (said). */
static int
help_line_examples(const char* line, help_key_switch* keys, size_t nkeys) {
    for (size_t k = 0; k < nkeys; k++) {
        char value[96];
        const int found = help_example_value(line, keys[k].option, value, sizeof value);
        if (found == 0) {
            continue;
        }
        const int digits = found < 0 ? -1 : help_key_example_loads(keys[k].option, value);
        if (digits < 0) {
            return 1;
        }
        keys[k].count++;
        keys[k].quoted += found == 2 && strchr(value, ' ') != NULL;
        keys[k].widths |= help_width_bit(digits);
        keys[k].unspaced_64 |= digits == 64 && strchr(value, ' ') == NULL;
        return 0;
    }
    return 0;
}

/* Issue #1138: the help's key examples are typed as shown in every shell. A key that holds spaces is in double quotes
   (Windows cmd keeps single quotes as text and splits the key into several arguments), the -H entry shows a key
   without spaces too, and each example loads, grouped or not, as the same key. */
static int
test_help_key_examples_are_portable(void) {
    cli_capture* cap = (cli_capture*)calloc(1, sizeof(cli_capture));
    if (!cap || cli_capture_begin(cap) != 0) {
        free(cap);
        return 1;
    }
    dsd_cli_usage();
    if (cli_capture_end(cap) != 0) {
        free(cap);
        return 1;
    }
    help_key_switch keys[] = {
        {"-H", 6, 4, 7U, 0, 0, 0U, 0},
        {"-!", 2, 2, 6U, 0, 0, 0U, 0},
        {"-@", 2, 2, 6U, 0, 0, 0U, 0},
        {"-5", 1, 1, 2U, 0, 0, 0U, 0},
    };
    int rc = 0;
    for (char* line = cap->out; line != NULL && *line != '\0';) {
        char* end = strchr(line, '\n');
        if (end != NULL) {
            *end = '\0';
        }
        rc |= help_line_single_quoted(line);
        rc |= help_line_examples(line, keys, sizeof keys / sizeof keys[0]);
        line = end != NULL ? end + 1 : NULL;
    }
    for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
        if (keys[k].count != keys[k].want_examples || keys[k].quoted != keys[k].want_quoted
            || keys[k].widths != keys[k].want_widths) {
            DSD_FPRINTF(stderr, "help shows %d %s examples, %d double-quoted (widths %#x), want %d, %d (widths %#x)\n",
                        keys[k].count, keys[k].option, keys[k].quoted, keys[k].widths, keys[k].want_examples,
                        keys[k].want_quoted, keys[k].want_widths);
            rc = 1;
        }
    }
    if (!keys[0].unspaced_64) {
        DSD_FPRINTF(stderr, "help shows no -H key written without spaces\n");
        rc = 1;
    }
    free(cap);
    return rc;
}

/* The refusal @p says once on stderr, then the note @p note once after it, and neither on stdout. */
static int
quote_note_said_once(const char* err, const char* out, const char* says, const char* note) {
    const char* says_at = strstr(err, says);
    const char* note_at = strstr(err, note);
    return says_at != NULL && note_at != NULL && note_at > says_at && strstr(says_at + strlen(says), says) == NULL
           && strstr(note_at + strlen(note), "quote mark") == NULL && strstr(out, says) == NULL
           && strstr(out, "quote mark") == NULL;
}

/* Whether either stream holds one of the @p count fragments of @p secret (NULL ends the list early). */
static int
fragments_printed(const char* err, const char* out, const char* const* secret, size_t count) {
    for (size_t f = 0; f < count && secret[f] != NULL; f++) {
        if (strstr(err, secret[f]) != NULL || strstr(out, secret[f]) != NULL) {
            return 1;
        }
    }
    return 0;
}

/* Issue #1138 through dsd_parse_args() itself: the split key's refusal and its quote note, each once (the parse
   compacts its argv after the check, so the note's position comes from the line as given). */
static int
test_quote_note_through_the_parser(void) {
    static const struct {
        const char* args[8];
        const char* says;
        const char* note;
        const char* secret[2]; /* each fragment of the value, none of which may be printed */
    } cases[] = {
        {{"dsd-neo", "--frontend", "none", "-H", "'9A8B7C6D5E4F3A2B", "1C0D9E8F7A6B5C4D'", NULL},
         "argument 5 is an unexpected file name",
         "argument 4 begins with a quote mark",
         {"9A8B7C6D5E4F3A2B", "1C0D9E8F7A6B5C4D"}},
        {{"dsd-neo", "--frontend", "none", "-N", "-H", "'9A8B7C6D5E'", NULL},
         "-H expects 10, 32, or 64 hex digits",
         "-H: the value begins with a quote mark",
         {"9A8B7C6D5E", NULL}},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        cli_run run;
        if (cli_parse(cases[i].args, NULL, &run) != 0) {
            return 1;
        }
        if (cli_refused(cases[i].says, &run, cases[i].says) != 0
            || !quote_note_said_once(run.cap.err, run.cap.out, cases[i].says, cases[i].note)
            || fragments_printed(run.cap.err, run.cap.out, cases[i].secret, 2U)) {
            DSD_FPRINTF(stderr, "quote note parser case %zu:\n%s\n", i, run.cap.err);
            rc = 1;
        }
        cli_free(&run);
    }
    return rc;
}

int
main(void) {
    /* The environment can stop a parse before it reads these options: a calculator CSV makes it a one-shot, and a
       control API setting the parse refuses ends it. */
    static const char* const env[] = {
        "DSD_NEO_DMR_T3_CALC_CSV", "DSD_NEO_API_PORT", "DSD_NEO_API_BIND", "DSD_NEO_API_TOKEN",
        "DSD_NEO_API_TOKEN_FILE",
        /* the numbers these tests set and read back (issue #1037): an exported one would
                                         stand in for an option the test leaves out, or make a "new" config old */
        "DSD_NEO_DMR_T3_STEP_HZ", "DSD_NEO_DMR_T3_CC_FREQ", "DSD_NEO_DMR_T3_CC_LCN", "DSD_NEO_DMR_T3_START_LCN",
        "DSD_NEO_P25_GRANT_VOICE_TO", "DSD_NEO_P25_GRANT_TIMEOUT", "DSD_NEO_P25_VC_GRACE", "DSD_NEO_P25_MAC_HOLD",
        "DSD_NEO_P25_CC_GRACE", "DSD_NEO_P25P1_ERR_HOLD_PCT", "DSD_NEO_P25P1_ERR_HOLD_S",
        "DSD_NEO_P25_MIN_FOLLOW_DWELL", "DSD_NEO_P25_FORCE_RELEASE_EXTRA", "DSD_NEO_P25_FORCE_RELEASE_MARGIN",
        "DSD_NEO_AUTO_PPM_SNR_DB", "DSD_NEO_AUTO_PPM_PWR_DB", "DSD_NEO_AUTO_PPM", "DSD_NEO_TCP_AUTOTUNE",
        "DSD_NEO_INPUT_WARN_DB", "DSD_NEO_INPUT_VOLUME", "DSD_NEO_CONFIG"};
    for (size_t i = 0; i < sizeof env / sizeof env[0]; i++) {
        (void)dsd_test_unsetenv(env[i]);
    }
    int rc = test_calculator_needs_a_published_config(); /* first: no config is published yet */
    rc |= test_num_off_refuses_nan();
    rc |= test_rdio_api_url_refuses_a_missing_url();
    rc |= test_rdio_api_url_every_occurrence_is_checked();
    rc |= test_rdio_api_url_left_out_keeps_the_config();
    rc |= test_letter_choices_refuse_unknown_letters();
    rc |= test_m17_user_data_is_checked();
    rc |= test_help_text();
    rc |= test_numbers_out_of_range_are_refused();
    rc |= test_vendor_keys_value_pass();
    rc |= test_key_profile_ref_value_pass();
    rc |= test_window_value_pass();
    rc |= test_profile_name_value_pass();
    rc |= test_profile_source_check();
    rc |= test_numbers_reach_the_runtime_config();
    rc |= test_dead_p25_options_say_so();
    rc |= test_numbers_refused_when_the_override_fails();
    rc |= test_grant_timeout_option();
    rc |= test_parse_publishes_its_config();
    rc |= test_failed_publication_is_refused();
    rc |= test_refreshes_publish_in_order();
    rc |= test_env_calculator_needs_a_published_config();
    rc |= test_failed_read_is_refused();
    rc |= test_subnormal_refused_under_daz();
    rc |= test_numbers_ignore_the_numeric_locale();
    rc |= test_c_numeric_contract();
    rc |= test_start_stops_without_a_c_locale();
    rc |= test_start_stops_without_round_to_nearest();
    rc |= test_checked_refresh_needs_c_numeric();
    rc |= test_start_stops_with_sse_rounding_down();
    rc |= test_gains_read_and_said_in_the_c_locale();
    rc |= test_calculator_opens_its_csv_once();
    rc |= test_overrides_exact_in_round_to_nearest();
    rc |= test_notices_say_the_exact_value();
    rc |= test_config_save_fails_without_a_number();
    rc |= test_config_save_refuses_non_finite();
    rc |= test_bootstrap_needs_a_published_config();
    rc |= test_dropped_diagnostics_fail_validation();
    rc |= test_bootstrap_judges_the_published_config_path();
    rc |= test_long_config_env_refused_whole();
    rc |= test_bootstrap_reads_one_config_snapshot();
    rc |= test_calculator_map_is_the_last_word();
    rc |= test_help_key_examples_are_portable();
    rc |= test_quote_note_through_the_parser();
    if (rc == 0) {
        printf("RUNTIME_CLI_VALUES: OK\n");
    }
    return rc;
}
