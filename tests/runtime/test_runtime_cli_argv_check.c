// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * The structural check of a command line (issue #1037): dsd_cli_check_argv()'s verdicts on the argvs the parser reads
 * two ways (the long pre-scan, then getopt), its messages (never an argument's text), compaction's partition of the
 * options ahead of -r's files, and refusals that leave nothing behind: no config loaded, no notice, no one-shot run.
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

#define ARGS_MAX 16

/* @p args (NULL-terminated, no program name) as an argv with "dsd-neo" first, in @p storage. Returns argc. */
static int
build_argv(const char* const* args, char storage[][256], char** argv) {
    int argc = 0;
    DSD_SNPRINTF(storage[argc], 256, "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    for (int i = 0; args[i] != NULL && argc < ARGS_MAX; i++) {
        DSD_SNPRINTF(storage[argc], 256, "%s", args[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    argv[argc] = NULL;
    return argc;
}

/* The verdicts, in argument order: the two-pass reading of `--`, missing values, an option where a value belongs (three
   follower classes), malformed and unknown options, operands without -r; the values that stay values. */
static int
test_check_verdicts(void) {
    static const struct {
        const char* args[ARGS_MAX];
        dsd_cli_argv_status status;
        int index;
        const char* option;
    } cases[] = {
        /* the reported case, and its long-slot twin */
        {{"-J", "--rdio-api-delete-after-upload", "-fs", NULL}, DSD_CLI_ARGV_COLLISION, 1, "-J"},
        {{"--wav-journal", "--print-config", NULL}, DSD_CLI_ARGV_COLLISION, 1, "--wav-journal"},
        {{"-J", "--frame-log", "log", "-fs", NULL}, DSD_CLI_ARGV_COLLISION, 1, "-J"},
        {{"-J", "--frame-log", NULL}, DSD_CLI_ARGV_COLLISION, 1, "-J"},
        {{"-u", "--frame-log", NULL}, DSD_CLI_ARGV_UNKNOWN_SHORT, 1, "-u"},
        {{"-J", "--frame-log=x", NULL}, DSD_CLI_ARGV_MALFORMED, 2, "--frame-log"},
        {{"-J", "--airspy-sample_rate=auto", NULL}, DSD_CLI_ARGV_UNKNOWN_LONG, 2, ""},
        {{"-J", "--no-slot-filter=", NULL}, DSD_CLI_ARGV_TAKES_NO_VALUE, 2, "--no-slot-filter"},
        {{"-J", "--my.log", "-h", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        /* `--`: a long option's value, a short option's value, the long pre-scan's end, getopt's end */
        {{"--api-token", "--", "--print-config", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-L", "--", "-h", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-L", "--", "--print-config", NULL}, DSD_CLI_ARGV_UNKNOWN_LONG, 3, ""},
        {{"-L", "--", "-J", "--print-config", "-h", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-L", "--", "--", "-h", NULL}, DSD_CLI_ARGV_OPERAND, 4, ""},
        {{"-r", "--", "-x.amb", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        /* missing values */
        {{"-h", "-J", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 2, "-J"},
        {{"--frame-log", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 1, "--frame-log"},
        {{"--if-channel", "-h", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 1, "--if-channel"},
        {{"--if-hz", "--", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 1, "--if-hz"},
        {{"--iq-replay-freq", "-1", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 1, "--iq-replay-freq"},
        {{"--if-spectrum", "--print-config", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 1, "--if-spectrum"},
        {{"--profile", "", NULL}, DSD_CLI_ARGV_EMPTY_PROFILE, 1, "--profile"},
        {{"--config", "--print-config", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--validate-config", "--strict-config", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        /* free-value options take any word, an option's name included */
        {{"--rdio-api-key", "--print-config", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--profile", "--", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--key-profile-ref", "--list-profiles", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--trunk-scan-hold", "--print-config", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        /* values starting with '-' that are no option, and supported attached forms */
        {{"--squelch", "-60", "-i", "-", "-o", "-", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-J", "-fs", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--api-token=--print-config", "--airspy-serial=", "--trunk-scan-hold=", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        /* malformed and unknown spellings in option position */
        {{"--config=x.ini", NULL}, DSD_CLI_ARGV_MALFORMED, 1, "--config"},
        {{"--validate-config=x.ini", NULL}, DSD_CLI_ARGV_MALFORMED, 1, "--validate-config"},
        {{"--profile=p", NULL}, DSD_CLI_ARGV_MALFORMED, 1, "--profile"},
        {{"--no-slot-filter=1", NULL}, DSD_CLI_ARGV_TAKES_NO_VALUE, 1, "--no-slot-filter"},
        {{"--rdio-api-keySENTINEL", NULL}, DSD_CLI_ARGV_UNKNOWN_LONG, 1, ""},
        /* operands: -r's files, anywhere; refused without -r */
        {{"strayword", "--print-config", NULL}, DSD_CLI_ARGV_OPERAND, 1, ""},
        {{"-r", "a.amb", "-w", "out.wav", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"a.amb", "-r", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-Nr", "a.amb", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-fr", "stray", NULL}, DSD_CLI_ARGV_OPERAND, 2, ""},
        {{"--api-token", "-r", "stray", NULL}, DSD_CLI_ARGV_OPERAND, 3, ""},
        {{"-", NULL}, DSD_CLI_ARGV_OPERAND, 1, ""},
        /* the first refusal by argument order wins over a later one; an operand only when nothing else is wrong */
        {{"-J", "--print-config", "-u", NULL}, DSD_CLI_ARGV_COLLISION, 1, "-J"},
        {{"stray", "-J", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 2, "-J"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char storage[ARGS_MAX + 1][256];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage, argv);
        dsd_cli_argv_check chk;
        const dsd_cli_argv_status got = dsd_cli_check_argv(argc, argv, &chk);
        if (got != cases[i].status || chk.index != cases[i].index || strcmp(chk.option, cases[i].option) != 0) {
            DSD_FPRINTF(stderr, "case %zu (%s ...): status %d index %d option '%s', want %d %d '%s'\n", i,
                        cases[i].args[0], (int)got, chk.index, chk.option, (int)cases[i].status, cases[i].index,
                        cases[i].option);
            rc = 1;
        }
    }
    return rc;
}

/* No message carries an argument's text: refused values, attached credentials, unknown and mistyped names. */
static int
test_messages_carry_no_argument_text(void) {
    static const char* const argvs[][ARGS_MAX] = {
        {"--rdio-api-keySENTINEL", NULL},        {"--rdio-api-key=SENTINEL", NULL},
        {"-J", "--rdio-api-url=SENTINEL", NULL}, {"--frame-log", "--print-config", "SENTINEL", NULL},
        {"-HSENTINEL", "SENTINELWORD", NULL},    {"--no-such=SENTINEL", NULL},
        {"-J", "--airspy-SENTINEL=1", NULL},     {"-uSENTINEL", NULL},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof argvs / sizeof argvs[0]; i++) {
        char storage[ARGS_MAX + 1][256];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(argvs[i], storage, argv);
        dsd_cli_argv_check chk;
        char msg[256];
        if (dsd_cli_check_argv(argc, argv, &chk) == DSD_CLI_ARGV_OK) {
            DSD_FPRINTF(stderr, "message case %zu was not refused\n", i);
            rc = 1;
            continue;
        }
        (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        if (msg[0] == '\0' || strstr(msg, "SENTINEL") != NULL) {
            DSD_FPRINTF(stderr, "message case %zu: \"%s\"\n", i, msg);
            rc = 1;
        }
    }
    return rc;
}

/* Compaction keeps taking the long options out and moves every short option, with its separate value, ahead of the
   files, in order, so every getopt reads them all and -r's files are the suffix. */
static int
test_compaction_puts_options_before_files(void) {
    static const struct {
        const char* args[ARGS_MAX];
        const char* want[ARGS_MAX];
    } cases[] = {
        {{"one.amb", "--frontend", "none", "-Nr", "--api-token", "-r", "-L", "--", "two.amb", "-s", "48000", "--",
          "-x.amb", NULL},
         {"-Nr", "-L", "--", "-s", "48000", "--", "one.amb", "two.amb", "-x.amb", NULL}},
        {{"-r", "a.amb", "-w", "out.wav", NULL}, {"-r", "-w", "out.wav", "a.amb", NULL}},
        {{"file.mbe", "-r", NULL}, {"-r", "file.mbe", NULL}},
        {{"-r", "a.amb", "--", "-x.amb", NULL}, {"-r", "--", "a.amb", "-x.amb", NULL}},
        {{"-o", "null", "-r", "a.amb", "-h", NULL}, {"-o", "null", "-r", "-h", "a.amb", NULL}},
        {{"-r", "--", "--print-config", NULL}, {"-r", "--", "--print-config", NULL}},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char storage[ARGS_MAX + 1][256];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage, argv);
        const int got = dsd_cli_compact_args(argc, argv);
        int want_n = 1;
        int same = 1;
        for (; cases[i].want[want_n - 1] != NULL; want_n++) {
            same = same && argv[want_n] != NULL && strcmp(argv[want_n], cases[i].want[want_n - 1]) == 0;
        }
        if (got != want_n || !same || argv[got] != NULL || strcmp(argv[0], "dsd-neo") != 0) {
            DSD_FPRINTF(stderr, "partition case %zu: argc %d (want %d)\n", i, got, want_n);
            rc = 1;
        }
    }
    return rc;
}

static int
read_file_to_buffer(const char* path, char* out, size_t out_size) {
    out[0] = '\0';
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return -1;
    }
    const size_t n = fread(out, 1, out_size - 1U, fp);
    const int failed = ferror(fp);
    fclose(fp);
    out[n] = '\0';
    return failed ? -1 : 0;
}

/* One dsd_runtime_bootstrap() of @p args (program name added), with stderr in @p err. */
typedef struct {
    int boot;
    int exit_rc;
    int system_id;
    char err[8192];
} boot_run;

static int
bootstrap_args(const char* const* args, boot_run* run) {
    char storage[ARGS_MAX + 1][256];
    char* argv[ARGS_MAX + 2];
    const int argc = build_argv(args, storage, argv);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_argv_check") != 0) {
        freeState(state);
        free(opts);
        free(state);
        return -1;
    }
    int argc_effective = 0;
    run->exit_rc = -1;
    run->boot = dsd_runtime_bootstrap(argc, argv, opts, state, &argc_effective, &run->exit_rc);
    run->system_id = opts->rdio_system_id;
    const int end_rc = dsd_test_capture_stderr_end(&cap);
    const int read_rc = dsd_test_capture_stderr_read(&cap, run->err, sizeof run->err);
    freeState(state);
    free(opts);
    free(state);
    return (end_rc == 0 && read_rc == 0) ? 0 : -1;
}

/* A refused argv loads no config (a valid one carrying a marker), prints no load notice and runs no one-shot; the
   same argv without its fault loads it (the positive control). */
static int
test_refusal_comes_before_any_side_effect(void) {
    char ini[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(ini, sizeof ini, "runtime_cli_argv_check_ini");
    if (fd < 0) {
        return 1;
    }
    static const char k_marker[] = "[recording]\nrdio_system_id = 77\n";
    const int wrote = (size_t)dsd_write(fd, k_marker, sizeof k_marker - 1U) == sizeof k_marker - 1U;
    dsd_close(fd);
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = wrote ? 0 : 1;
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL) {
        (void)dsd_remove_file(ini);
        return 1;
    }
    const char* const control[] = {"--config", ini, "--frontend", "none", NULL};
    if (bootstrap_args(control, run) != 0 || run->boot != DSD_BOOTSTRAP_CONTINUE || run->system_id != 77
        || strstr(run->err, "Loaded user config") == NULL) {
        DSD_FPRINTF(stderr, "control: the config did not load (boot %d system %d)\n%s\n", run->boot, run->system_id,
                    run->err);
        rc = 1;
    }
    static const char* const refused[][ARGS_MAX] = {
        {"--config", "{ini}", "-J", NULL},
        {"-o", "--config", "{ini}", "null", "-h", NULL},
        {"--config", "{ini}", "-h", "--validate-config=x", NULL},
        {"--config", "{ini}", "--print-config", "stray", NULL},
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        const char* args[ARGS_MAX];
        size_t n = 0;
        for (; refused[i][n] != NULL; n++) {
            args[n] = strcmp(refused[i][n], "{ini}") == 0 ? ini : refused[i][n];
        }
        args[n] = NULL;
        if (bootstrap_args(args, run) != 0 || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1
            || run->system_id != 0 || strstr(run->err, "Loaded user config") != NULL
            || strstr(run->err, "Usage") != NULL) {
            DSD_FPRINTF(stderr, "refused case %zu: boot %d exit %d system %d\n%s\n", i, run->boot, run->exit_rc,
                        run->system_id, run->err);
            rc = 1;
        }
    }
    free(run);
    (void)dsd_remove_file(ini);
    return rc;
}

/* dsd_parse_args() of @p args (program name added) with what it printed on stdout in @p out. */
static int
parse_capturing_stdout(const char* const* args, int* exit_rc, char* out, size_t out_size) {
    char storage[ARGS_MAX + 1][256];
    char* argv[ARGS_MAX + 2];
    const int argc = build_argv(args, storage, argv);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_argv_check_out");
    if (!opts || !state || fd < 0) {
        free(opts);
        free(state);
        if (fd >= 0) {
            dsd_close(fd);
            (void)dsd_remove_file(path);
        }
        return -100;
    }
    initOpts(opts);
    initState(state);
    (void)fflush(stdout);
    const int saved = dsd_dup(DSD_STDOUT_FILENO);
    (void)dsd_dup2(fd, DSD_STDOUT_FILENO);
    dsd_close(fd);
    dsd_test_quiet_stderr quiet;
    const int quieted = dsd_test_quiet_stderr_begin(&quiet) == 0;
    int argc_effective = 0;
    *exit_rc = -1;
    const int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, exit_rc);
    if (quieted) {
        (void)dsd_test_quiet_stderr_end(&quiet);
    }
    (void)fflush(stdout);
    if (saved >= 0) {
        (void)dsd_dup2(saved, DSD_STDOUT_FILENO);
        dsd_close(saved);
    }
    const int read_rc = read_file_to_buffer(path, out, out_size);
    (void)dsd_remove_file(path);
    freeState(state);
    free(opts);
    free(state);
    return read_rc == 0 ? rc : -100;
}

/* A refused argv runs no one-shot: the DMR channel calculator, which runs before getopt, prints its map for
   `--calc-lcn CSV` (the control) and nothing for `--calc-lcn CSV -J`, which is refused. */
static int
test_refusal_runs_no_one_shot(void) {
    char csv[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(csv, sizeof csv, "runtime_cli_argv_check_csv");
    if (fd < 0) {
        return 1;
    }
    static const char k_freqs[] = "450000000\n450012500\n";
    const int wrote = (size_t)dsd_write(fd, k_freqs, sizeof k_freqs - 1U) == sizeof k_freqs - 1U;
    dsd_close(fd);
    (void)dsd_test_unsetenv("DSD_NEO_DMR_T3_CALC_CSV");
    int rc = wrote ? 0 : 1;
    static char out[16384];
    int exit_rc = -1;
    const char* const control[] = {"--calc-lcn", csv, NULL};
    const int control_rc = parse_capturing_stdout(control, &exit_rc, out, sizeof out);
    if (control_rc != DSD_PARSE_ONE_SHOT || exit_rc != 0 || strstr(out, "450000000") == NULL) {
        DSD_FPRINTF(stderr, "control: the calculator did not run (rc %d exit %d)\n%s\n", control_rc, exit_rc, out);
        rc = 1;
    }
    const char* const refused[] = {"--calc-lcn", csv, "-J", NULL};
    const int refused_rc = parse_capturing_stdout(refused, &exit_rc, out, sizeof out);
    if (refused_rc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(out, "450000000") != NULL) {
        DSD_FPRINTF(stderr, "--calc-lcn CSV -J: rc %d exit %d, the calculator ran\n%s\n", refused_rc, exit_rc, out);
        rc = 1;
    }
    (void)dsd_remove_file(csv);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_check_verdicts();
    rc |= test_messages_carry_no_argument_text();
    rc |= test_compaction_puts_options_before_files();
    rc |= test_refusal_comes_before_any_side_effect();
    rc |= test_refusal_runs_no_one_shot();
    if (rc == 0) {
        printf("RUNTIME_CLI_ARGV_CHECK: OK\n");
    }
    return rc;
}
