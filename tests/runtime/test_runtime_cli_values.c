// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * Option values the parser refuses rather than takes or ignores (issue #931): --rdio-api-url without its URL. Also the
 * help text the option prints.
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/cli.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

#define CLI_VALUES_ARGS_MAX 8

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
    static char storage[CLI_VALUES_ARGS_MAX][128];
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
        {"--rdio-api-delete-after-upload", "--rdio-api-url requires a URL, not an argument starting with '-'"},
        {"--print-config", "--rdio-api-url requires a URL, not an argument starting with '-'"},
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

/* The help: --rdio-api-url says it needs its URL. */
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
        "without a scheme is http, but one whose host starts with ftp., imap. and the like",
        "needs http:// or https:// in front; a scheme must be http:// or https://",
        "option out to keep the config's rdio_api_url or the default, http://127.0.0.1:3000",
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        if (strstr(cap->out, want[i]) == NULL) {
            DSD_FPRINTF(stderr, "help lacks \"%s\"\n", want[i]);
            rc = 1;
        }
    }
    free(cap);
    return rc;
}

int
main(void) {
    /* The environment can stop a parse before it reads these options: a calculator CSV makes it a one-shot, and a
       control API setting the parse refuses ends it. */
    static const char* const env[] = {"DSD_NEO_DMR_T3_CALC_CSV", "DSD_NEO_API_PORT", "DSD_NEO_API_BIND",
                                      "DSD_NEO_API_TOKEN", "DSD_NEO_API_TOKEN_FILE"};
    for (size_t i = 0; i < sizeof env / sizeof env[0]; i++) {
        (void)dsd_test_unsetenv(env[i]);
    }
    int rc = 0;
    rc |= test_rdio_api_url_refuses_a_missing_url();
    rc |= test_rdio_api_url_every_occurrence_is_checked();
    rc |= test_rdio_api_url_left_out_keeps_the_config();
    rc |= test_help_text();
    if (rc == 0) {
        printf("RUNTIME_CLI_VALUES: OK\n");
    }
    return rc;
}
