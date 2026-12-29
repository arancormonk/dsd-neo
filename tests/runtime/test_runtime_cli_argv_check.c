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
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/input_failure.h>
#include <fenv.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "argv_internal.h"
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

#define ARGS_MAX  16
/* Room for the over-long values the limit cases pass (a 2048-byte --iq-capture or --iq-info path). */
#define ARG_BYTES (3 * DSD_TEST_PATH_MAX + 64)

/* @p args (NULL-terminated, no program name) as an argv with "dsd-neo" first, in @p storage. Returns argc, or -1 when
   an argument does not fit (a test path), never a cut one. */
static int
build_argv(const char* const* args, char storage[][ARG_BYTES], char** argv) {
    int argc = 0;
    DSD_SNPRINTF(storage[argc], ARG_BYTES, "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    for (int i = 0; args[i] != NULL; i++) {
        if (argc >= ARGS_MAX || strlen(args[i]) >= ARG_BYTES) {
            DSD_FPRINTF(stderr, "build_argv: argument %d does not fit\n", i + 1);
            return -1;
        }
        DSD_SNPRINTF(storage[argc], ARG_BYTES, "%s", args[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    argv[argc] = NULL;
    return argc;
}

static char storage_for_wording[ARGS_MAX + 1][ARG_BYTES];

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
        {{"--frame-log", "--airspy-trace.log", "-h", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--frame-log", "--airspy-sample_rate=1", NULL}, DSD_CLI_ARGV_OK, 0, ""},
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
        /* the first refusal in argument order is reported; a stray word only when nothing else is wrong */
        {{"-J", "--print-config", "-u", NULL}, DSD_CLI_ARGV_COLLISION, 1, "-J"},
        {{"stray", "-J", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 2, "-J"},
        {{"stray", "--unknown", NULL}, DSD_CLI_ARGV_UNKNOWN_LONG, 2, ""},
        {{"-J", "--print-config", "stray", NULL}, DSD_CLI_ARGV_COLLISION, 1, "-J"},
        {{"stray", "-J", "--api-token", "-r", NULL}, DSD_CLI_ARGV_COLLISION, 2, "-J"},
        {{"a.amb", "--frame-log", "--api-token", "--", "-r", NULL}, DSD_CLI_ARGV_COLLISION, 2, "--frame-log"},
        /* a supported attached form is an option in a value slot too, never a value */
        {{"--frame-log", "--api-token=SENTINEL", NULL}, DSD_CLI_ARGV_COLLISION, 1, "--frame-log"},
        {{"-J", "--airspy-serial=", NULL}, DSD_CLI_ARGV_COLLISION, 1, "-J"},
        /* a short option in a value slot is the value: only a long option is refused there */
        {{"-J", "-h", "--print-config", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--frame-log", "-P", "--print-config", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        /* an unknown short option that is no printable ASCII letter is named by its position, never copied */
        {{"-\xC3\xA9", NULL}, DSD_CLI_ARGV_UNKNOWN_SHORT, 1, ""},
        {{"-N\x01", NULL}, DSD_CLI_ARGV_UNKNOWN_SHORT, 1, ""},
        /* -r with no file to play, at the first -r (its cluster's index); a missing value comes first */
        {{"-r", NULL}, DSD_CLI_ARGV_NO_PLAYBACK_FILE, 1, "-r"},
        {{"-r", "--", NULL}, DSD_CLI_ARGV_NO_PLAYBACK_FILE, 1, "-r"},
        {{"-Nr", NULL}, DSD_CLI_ARGV_NO_PLAYBACK_FILE, 1, "-r"},
        {{"-r", "-h", NULL}, DSD_CLI_ARGV_NO_PLAYBACK_FILE, 1, "-r"},
        {{"-h", "-r", NULL}, DSD_CLI_ARGV_NO_PLAYBACK_FILE, 2, "-r"},
        {{"-r", "--print-config", NULL}, DSD_CLI_ARGV_NO_PLAYBACK_FILE, 1, "-r"},
        {{"-r", "-r", NULL}, DSD_CLI_ARGV_NO_PLAYBACK_FILE, 1, "-r"},
        {{"-r", "-J", NULL}, DSD_CLI_ARGV_MISSING_VALUE, 2, "-J"},
        {{"-r", "--", "a.amb", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--api-token", "-r", NULL}, DSD_CLI_ARGV_OK, 0, ""},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage, argv);
        if (argc < 0) {
            rc = 1;
            continue;
        }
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
        {"--rdio-api-keySENTINEL", NULL},
        {"--rdio-api-key=SENTINEL", NULL},
        {"-J", "--rdio-api-url=SENTINEL", NULL},
        {"--frame-log", "--print-config", "SENTINEL", NULL},
        {"-HSENTINEL", "SENTINELWORD", NULL},
        {"--no-such=SENTINEL", NULL},
        {"-J", "--airspy-SENTINEL=1", NULL},
        {"-uSENTINEL", NULL},
        {"-\xC3\xA9SENTINEL", NULL},
        {"-\x01SENTINEL", NULL},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof argvs / sizeof argvs[0]; i++) {
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(argvs[i], storage, argv);
        dsd_cli_argv_check chk;
        char msg[256];
        if (argc < 0) {
            rc = 1;
            continue;
        }
        if (dsd_cli_check_argv(argc, argv, &chk) == DSD_CLI_ARGV_OK) {
            DSD_FPRINTF(stderr, "message case %zu was not refused\n", i);
            rc = 1;
            continue;
        }
        (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        int printable = 1;
        for (const char* m = msg; *m != '\0'; m++) {
            printable = printable && *m >= ' ' && *m < 0x7F; /* valid UTF-8 for the app's JNI string too */
        }
        if (msg[0] == '\0' || strstr(msg, "SENTINEL") != NULL || !printable) {
            DSD_FPRINTF(stderr, "message case %zu: \"%s\"\n", i, msg);
            rc = 1;
        }
    }
    return rc;
}

/* A missing value keeps the wording the parser gave it, its choices or format included (each row holds what follows
   the option's name). */
static int
test_missing_value_wording(void) {
    static const struct {
        const char* option;
        const char* tail;
    } cases[] = {
        {"--frontend", "requires a value (none|terminal|gui|native)"},
        {"--iq-capture-format", "requires a value (cu8|cf32|auto)"},
        {"--symbol-capture-format", "requires a value (soft|legacy)"},
        {"--iq-replay-rate", "requires a value (fast|realtime)"},
        {"--tetra-net", "requires mcc,mnc,colour (for example 262,1001,0x19)"},
        {"--squelch", "requires a setting: off, a level in dB, auto[+N] or noise[+N]"},
        {"--frame-log", "requires a value"},
        {"--m17-aes-key", "expects a nonzero 32/48/64-digit hex key"},
        {"--m17-scrambler-key", "expects a nonzero 2/4/6-digit hex seed"},
        /* issue #1138: the help is -h; --help is no option and is refused */
        {"--tetra-key", "requires a key (see -h)"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* args[] = {cases[i].option, NULL};
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(args, storage_for_wording, argv);
        dsd_cli_argv_check chk;
        char msg[256] = {0};
        if (argc < 0 || dsd_cli_check_argv(argc, argv, &chk) != DSD_CLI_ARGV_MISSING_VALUE) {
            DSD_FPRINTF(stderr, "wording of %s: not a missing value\n", cases[i].option);
            rc = 1;
            continue;
        }
        (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        char want[256];
        DSD_SNPRINTF(want, sizeof want, "%s %s", cases[i].option, cases[i].tail);
        if (strcmp(msg, want) != 0) {
            DSD_FPRINTF(stderr, "wording of %s: \"%s\"\n", cases[i].option, msg);
            rc = 1;
        }
    }
    return rc;
}

/* Compaction keeps taking the long options out and moves every short option, with its separate value, ahead of the
   files, in order, so every getopt reads them all and -r's files are the suffix. */

/* The value pass (issue #1037 part 2): what each value refused is, in argument order, after a sound structure. */
static int
test_value_verdicts(void) {
    static char long_path[1100];
    DSD_MEMSET(long_path, 'a', 1024U);
    long_path[1024] = '\0';

    static const struct {
        const char* args[ARGS_MAX];
        dsd_cli_argv_status status;
        int index;
        const char* option;
    } cases[] = {
        /* a file value starting with '-' (the reported `-o -fs`, a swallowed key), every spelling */
        {{"-J", "-fs", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "-J"},
        {{"-J", "-HDEADBEEF", "--print-config", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "-J"},
        {{"-NJ-x", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "-J"},
        {{"-L", "--", "-J", "--print-config", "-h", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "-L"},
        {{"--frame-log", "--my.log", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "--frame-log"},
        {{"--src-csv", "--api-token=SENTINEL", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "--src-csv"},
        {{"--api-token", "--", "--dmr-chan-overrides=-x", NULL}, DSD_CLI_ARGV_DASH_PATH, 3, "--dmr-chan-overrides"},
        {{"--trunk-scan-off=-x", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "--trunk-scan-off"},
        {{"--dmr-vertex-ks-csv", "-x.csv", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "--dmr-vertex-ks-csv"},
        {{"-r", "--", "-x.amb", NULL}, DSD_CLI_ARGV_DASH_PATH, 3, ""},
        {{"-", "-r", "-h", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, ""},
        /* -i and -o: '-' alone is stdin and stdout */
        {{"-i", "-P", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "-i"},
        {{"-i", "-capture.wav", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "-i"},
        {{"-o", "-fs", NULL}, DSD_CLI_ARGV_BAD_OUTPUT, 1, "-o"},
        {{"-o", "pulsefoo", NULL}, DSD_CLI_ARGV_BAD_OUTPUT, 1, "-o"},
        {{"-o", "null:x", NULL}, DSD_CLI_ARGV_BAD_OUTPUT, 1, "-o"},
        {{"-o", "udp:127.0.0.1:70000", NULL}, DSD_CLI_ARGV_BAD_OUTPUT, 1, "-o"},
        {{"-o", "udp:h:1:extra", NULL}, DSD_CLI_ARGV_BAD_OUTPUT, 1, "-o"},
        {{"-o", "pulse:", NULL}, DSD_CLI_ARGV_BAD_OUTPUT, 1, "-o"},
        /* empty values, the -r file and the config paths included */
        {{"-o", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, "-o"},
        {{"-i", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, "-i"},
        {{"-C", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, "-C"},
        {{"--wav-journal", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, "--wav-journal"},
        {{"--p25-sm-log", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, "--p25-sm-log"},
        {{"-r", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 2, ""},
        {{"", "-r", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, ""},
        {{"--config", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, "--config"},
        {{"--validate-config", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, "--validate-config"},
        /* a control character, and a value too long to keep: an earlier bad one is not hidden by a later good one */
        {{"-J", "log\nSENTINEL", NULL}, DSD_CLI_ARGV_CONTROL_BYTE, 1, "-J"},
        /* a command-line -o is refused for a control character, though a host's or config's own name keeps one */
        {{"-o", "pulse:name\tb", NULL}, DSD_CLI_ARGV_CONTROL_BYTE, 1, "-o"},
        {{"--frame-log", long_path, "--frame-log", "ok.log", NULL}, DSD_CLI_ARGV_TOO_LONG, 1, "--frame-log"},
        {{"-h", "-o", "bogus", NULL}, DSD_CLI_ARGV_BAD_OUTPUT, 2, "-o"},
        /* the first refusal in argument order */
        {{"-o", "bogus", "-J", "-x", NULL}, DSD_CLI_ARGV_BAD_OUTPUT, 1, "-o"},
        /* numbers (issue #1037 part 2): every occurrence, separate, attached and clustered, named by its owner */
        {{"-t", "nan", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "-t"},
        {{"-Nt-HSENTINEL", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "-t"},
        {{"-s48000x", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "-s"},
        {{"-t2", "-NB", "4294977296", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 2, "-B"},
        {{"--p25-cc-grace", "31", "--p25-cc-grace", "5", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "--p25-cc-grace"},
        {{"--p25-vc-grace", "1", "--p25-mac-hold", "inf", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 3, "--p25-mac-hold"},
        {{"--auto-ppm-snr", "", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "--auto-ppm-snr"},
        {{"--auto-ppm-snr", "0x1p-1074", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "--auto-ppm-snr"},
        {{"--input-level-warn-db", "-200.5", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "--input-level-warn-db"},
        {{"--calc-step", "0", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "--calc-step"},
        {{"--calc-cc-lcn", "4095", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "--calc-cc-lcn"},
        {{"--calc-cc-freq", "nan", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "--calc-cc-freq"},
        {{"--calc-cc-freq", "99999.99999", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "--calc-cc-freq"},
        {{"-h", "-t", "-1", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 2, "-t"},
        /* a calculator setting needs --calc-lcn on the same line (D3): the first unpaired one, or the first value
           refused, whichever comes first; a value another option took is no selector */
        {{"--calc-step", "12500", "-h", NULL}, DSD_CLI_ARGV_CALC_UNPAIRED, 1, "--calc-step"},
        {{"-o", "null", "--calc-start-lcn", "8", "--calc-step", "1", NULL},
         DSD_CLI_ARGV_CALC_UNPAIRED,
         3,
         "--calc-start-lcn"},
        {{"--calc-step", "12500", "-t", "nan", NULL}, DSD_CLI_ARGV_CALC_UNPAIRED, 1, "--calc-step"},
        {{"--calc-step", "12500", "-t", "nan", "--calc-lcn", "x.csv", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 3, "-t"},
        {{"-t", "nan", "--calc-step", "12500", NULL}, DSD_CLI_ARGV_BAD_NUMBER, 1, "-t"},
        {{"--api-token", "--calc-lcn", "--calc-step", "12500", "-h", NULL},
         DSD_CLI_ARGV_CALC_UNPAIRED,
         3,
         "--calc-step"},
        /* an empty short value keeps its own status and words */
        {{"-s", "", NULL}, DSD_CLI_ARGV_EMPTY_VALUE, 1, "-s"},
        /* values that stay valid */
        {{"-i", "-", "-o", "-", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-J", "./-h", "-i", "./-P", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-o", "NULL", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-o", "Pulse:Sink:With:Colons", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-o", "m17udp::", "-i", "m17udp::17005", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-o", "udp:127.0.0.1", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-r", "a.amb", "--", "./-x.amb", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--config", "--print-config", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--squelch", "-60", "--api-token", "-x", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--airspy-serial=", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"-t", "0", "-s8000", "-B", "-5", "-t", " 1", NULL}, DSD_CLI_ARGV_OK, 0, ""},
        {{"--p25-cc-grace", "0x10", "--p25-vc-grace", "10", "--input-level-warn-db", "-200", NULL},
         DSD_CLI_ARGV_OK,
         0,
         ""},
        {{"--auto-ppm-snr", "60", "-B", "48000", "--calc-cc-freq", "0.05", "--calc-cc-lcn", "4094", "--calc-lcn",
          "x.csv", NULL},
         DSD_CLI_ARGV_OK,
         0,
         ""},
        {{"--calc-lcn", "-x.csv", "--calc-step", "1", NULL}, DSD_CLI_ARGV_DASH_PATH, 1, "--calc-lcn"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage, argv);
        dsd_cli_argv_check chk;
        DSD_MEMSET(&chk, 0, sizeof chk);
        if (argc < 0 || dsd_cli_check_argv(argc, argv, &chk) != DSD_CLI_ARGV_OK) {
            DSD_FPRINTF(stderr, "value case %zu: the structure is not sound (status %d)\n", i, (int)chk.status);
            rc = 1;
            continue;
        }
        const dsd_cli_argv_status got = dsd_cli_check_values(argc, argv, &chk);
        char msg[256];
        (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        if (got != cases[i].status || chk.index != cases[i].index || strcmp(chk.option, cases[i].option) != 0
            || (got != DSD_CLI_ARGV_OK && msg[0] == '\0') || strstr(msg, "SENTINEL") != NULL
            || strstr(msg, "DEADBEEF") != NULL || strstr(msg, "-fs") != NULL || strstr(msg, "bogus") != NULL) {
            DSD_FPRINTF(stderr, "value case %zu: status %d index %d option '%s' \"%s\"\n", i, (int)got, chk.index,
                        chk.option, msg);
            rc = 1;
        }
    }
    return rc;
}

/* The words each value refusal is said in (option named, never the value), the parser's own where it had some. */
static int
test_value_wording(void) {
    static const struct {
        const char* args[ARGS_MAX];
        const char* says;
    } cases[] = {
        {{"-J", "-x", NULL}, "-J: a file or folder name starting with '-' is written as ./<name>"},
        {{"-i", "-P", NULL}, "-i: a value starting with '-' is no input; '-' alone is stdin"},
        {{"-r", "--", "-x.amb", NULL}, "argument 3: a file name starting with '-' is written as ./<name> for -r"},
        {{"-o", "bogus", NULL}, "-o: no such output; use pulse[:sink], null, udp[:host[:port]]"},
        {{"-o", "udp:h:0", NULL}, "-o: the port must be a whole number from 1 to 65535"},
        {{"-o", "udp:h:1:2", NULL}, "-o: udp and m17udp take at most a host and a port"},
        {{"-o", "pulse:", NULL}, "-o: pulse: needs a sink name after the colon"},
        {{"-o", "", NULL}, "Option -o requires a non-empty argument"},
        {{"--trunk-scan-off", "", NULL}, "--trunk-scan-off requires a target CSV path"},
        {{"--config", "", NULL}, "--config was given an empty path; give it alone for the default config"},
        {{"-J", "a\tb", NULL}, "-J: the value holds a control character"},
        {{"-o", "null", "--p25-cc-grace", "31", NULL},
         "--p25-cc-grace (argument 3): must be a number from 0 to 30 seconds"},
        {{"-Nt-HSENTINEL", NULL}, "-t (argument 1): must be a number of seconds, 0 or more"},
        {{"-B", "4294977296", NULL}, "-B (argument 1): must be a whole number of Hz"},
        {{"--calc-start-lcn", "0", NULL}, "--calc-start-lcn (argument 1): must be a whole number from 1 to 4094"},
        {{"-o", "null", "--calc-cc-lcn", "7", NULL},
         "--calc-cc-lcn (argument 3): needs --calc-lcn on the same command line"},
        {{"--calc-cc-freq", "1e400", NULL},
         "--calc-cc-freq (argument 1): must be a frequency in Hz, or in MHz below 100000, up to 2147483647 Hz"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage, argv);
        dsd_cli_argv_check chk;
        char msg[256];
        msg[0] = '\0';
        if (argc >= 0 && dsd_cli_check_argv(argc, argv, &chk) == DSD_CLI_ARGV_OK
            && dsd_cli_check_values(argc, argv, &chk) != DSD_CLI_ARGV_OK) {
            (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        }
        if (strstr(msg, cases[i].says) == NULL) {
            DSD_FPRINTF(stderr, "value wording %zu: \"%s\"\n", i, msg);
            rc = 1;
        }
    }
    /* the limits the parser has always named: a folder, a pulse: device, an over-long -o */
    static char folder[1100];
    DSD_MEMSET(folder, 'd', 1024U);
    folder[1024] = '\0';
    static char device[600];
    DSD_MEMCPY(device, "pulse:", 6U);
    DSD_MEMSET(device + 6, 'n', 512U);
    device[518] = '\0';

    const struct {
        const char* option;
        const char* value;
        const char* says;
    } limits[] = {
        {"-d", folder, "-d: the folder path is longer than 1023 bytes"},
        {"-i", device, "-i: the device name after pulse: is longer than 511 bytes"},
        {"-o", device, "-o: the device name after pulse: is longer than 511 bytes"},
        {"-o", folder, "-o value is too long"},
        {"--p25-bandplan-export", folder, "Invalid --p25-bandplan-export value"},
        {"-J", folder, "-J path is too long"},
    };

    for (size_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        const char* args[] = {limits[i].option, limits[i].value, NULL};
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(args, storage, argv);
        dsd_cli_argv_check chk;
        char msg[256];
        msg[0] = '\0';
        if (argc >= 0 && dsd_cli_check_values(argc, argv, &chk) != DSD_CLI_ARGV_OK) {
            (void)dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
        }
        if (strcmp(msg, limits[i].says) != 0) {
            DSD_FPRINTF(stderr, "limit %zu (%s): \"%s\"\n", i, limits[i].option, msg);
            rc = 1;
        }
    }
    return rc;
}

/* Every option whose value names a file or folder, in each spelling the parser takes: '-x', "" and a control
   character refused, './-x' kept. A `--name=value` form is tried only where the parser has one. */
static int
test_every_path_option(void) {
    static const struct {
        const char* option;
        int has_equals_form;
    } k_paths[] = {
        {"-J", 0},
        {"-L", 0},
        {"-c", 0},
        {"-w", 0},
        {"-6", 0},
        {"-7", 0},
        {"-d", 0},
        {"-Q", 0},
        {"-C", 0},
        {"-G", 0},
        {"-K", 0},
        {"-k", 0},
        {"--frame-log", 0},
        {"--p25-sm-log", 0},
        {"--wav-journal", 0},
        {"--p25-bandplan-export", 1},
        {"--trunk-scan", 1},
        {"--trunk-scan-off", 1},
        {"--dmr-chan-overrides", 1},
        {"--dmr-vertex-ks-csv", 1},
        {"--dmr-tg-key-csv", 1},
        {"--p25-bandplan", 1},
        {"--src-csv", 1},
        {"--api-token-file", 1},
        {"--calc-lcn", 0},
        {"--iq-capture", 1},
        {"--iq-info", 1},
        {"--iq-replay", 1},
    };

    static const struct {
        const char* value;
        dsd_cli_argv_status want;
    } k_values[] = {
        {"-x", DSD_CLI_ARGV_DASH_PATH},
        {"", DSD_CLI_ARGV_EMPTY_VALUE},
        {"a\x1b[2Jb", DSD_CLI_ARGV_CONTROL_BYTE},
        {"./-x", DSD_CLI_ARGV_OK},
    };

    int rc = 0;
    for (size_t p = 0; p < sizeof k_paths / sizeof k_paths[0]; p++) {
        const char* opt = k_paths[p].option;
        for (int form = 0; form < 3; form++) {
            for (size_t v = 0; v < sizeof k_values / sizeof k_values[0]; v++) {
                char joined[64];
                const char* args[3] = {NULL, NULL, NULL};
                if (form == 0) {
                    args[0] = opt;
                    args[1] = k_values[v].value;
                } else if (form == 1 && k_paths[p].has_equals_form) {
                    DSD_SNPRINTF(joined, sizeof joined, "%s=%s", opt, k_values[v].value);
                    args[0] = joined;
                } else if (form == 2 && opt[1] != '-' && k_values[v].value[0] != '\0') {
                    DSD_SNPRINTF(joined, sizeof joined, "%s%s", opt, k_values[v].value); /* -Jvalue */
                    args[0] = joined;
                } else {
                    continue;
                }
                static char storage[ARGS_MAX + 1][ARG_BYTES];
                char* argv[ARGS_MAX + 2];
                const int argc = build_argv(args, storage, argv);
                dsd_cli_argv_check chk;
                DSD_MEMSET(&chk, 0, sizeof chk);
                if (argc < 0 || dsd_cli_check_argv(argc, argv, &chk) != DSD_CLI_ARGV_OK) {
                    DSD_FPRINTF(stderr, "path %s form %d value %zu: structure refused (%d)\n", opt, form, v,
                                (int)chk.status);
                    rc = 1;
                    continue;
                }
                const dsd_cli_argv_status got = dsd_cli_check_values(argc, argv, &chk);
                if (got != k_values[v].want || (got != DSD_CLI_ARGV_OK && strcmp(chk.option, opt) != 0)) {
                    DSD_FPRINTF(stderr, "path %s form %d value %zu: status %d option '%s'\n", opt, form, v, (int)got,
                                chk.option);
                    rc = 1;
                }
            }
        }
        /* the option is in the arity tables as the forms above say */
        char eq[64];
        DSD_SNPRINTF(eq, sizeof eq, "%s=x", opt);
        if (opt[1] == '-'
            && ((dsd_cli_long_option_arity(eq) == DSD_CLI_LONG_ALONE) != (k_paths[p].has_equals_form != 0))) {
            DSD_FPRINTF(stderr, "path %s: the =form table disagrees\n", opt);
            rc = 1;
        }
    }
    return rc;
}

/* The walk hands the value pass every value as the parser applies it: owner, value element, attachment, the value. */
typedef struct {
    char seen[16][96];
    int count;
} trace_log;

static int
trace_visit(void* ctx, const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out) {
    (void)out;
    trace_log* log = (trace_log*)ctx;
    if (log->count < 16) {
        DSD_SNPRINTF(log->seen[log->count], sizeof log->seen[0], "%s@%d/%d%s=%s", occ->operand ? "op" : occ->option,
                     occ->owner_index, occ->value_index, occ->attached ? "a" : "", occ->value ? occ->value : "<none>");
    }
    log->count++;
    return 0;
}

static int
test_value_walk_trace(void) {
    static const struct {
        const char* args[ARGS_MAX];
        const char* want[8];
    } cases[] = {
        {{"-NJ-x", NULL}, {"-J@1/1a=-x", NULL}},
        {{"-J=", NULL}, {"-J@1/1a==", NULL}},
        {{"--iq-info=a=b", NULL}, {"--iq-info@1/1a=a=b", NULL}},
        {{"--api-token", "--", "--dmr-chan-overrides=-x", NULL},
         {"--api-token@1/2=--", "--dmr-chan-overrides@3/3a=-x", NULL}},
        {{"-L", "--", "-J", "--print-config", "-h", NULL}, {"-L@1/2=--", "-J@3/4=--print-config", NULL}},
        {{"-L--", "--iq-info=x", NULL}, {"-L@1/1a=--", "--iq-info@2/2a=x", NULL}},
        {{"one.amb", "-r", "--", "two.amb", "-x.amb", NULL},
         {"op@1/1=one.amb", "op@4/4=two.amb", "op@5/5=-x.amb", NULL}},
        {{"--config", "c.ini", "--frame-log", "f.log", "-o", "null", NULL},
         {"--config@1/2=c.ini", "--frame-log@3/4=f.log", "-o@5/6=null", NULL}},
        /* An optional value left out is visited with none (issue #1043); an option that is another's value is not. */
        {{"--config", "--profile", "p", "--validate-config", NULL},
         {"--config@1/1=<none>", "--profile@2/3=p", "--validate-config@4/4=<none>", NULL}},
        {{"--profile", "--config", "--api-token", "--validate-config", NULL},
         {"--profile@1/2=--config", "--api-token@3/4=--validate-config", NULL}},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage, argv);
        trace_log log;
        DSD_MEMSET(&log, 0, sizeof log);
        dsd_cli_argv_check chk;
        DSD_MEMSET(&chk, 0, sizeof chk);
        if (argc < 0 || dsd_cli_argv_walk(argc, argv, &chk, trace_visit, &log) != DSD_CLI_ARGV_OK) {
            DSD_FPRINTF(stderr, "trace %zu: the walk refused (%d)\n", i, (int)chk.status);
            rc = 1;
            continue;
        }
        int n = 0;
        for (; cases[i].want[n] != NULL; n++) {
            if (n >= log.count || strcmp(log.seen[n], cases[i].want[n]) != 0) {
                DSD_FPRINTF(stderr, "trace %zu: value %d is '%s', want '%s'\n", i, n, n < log.count ? log.seen[n] : "",
                            cases[i].want[n]);
                rc = 1;
            }
        }
        if (log.count != n) {
            DSD_FPRINTF(stderr, "trace %zu: %d values, want %d\n", i, log.count, n);
            rc = 1;
        }
    }
    return rc;
}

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
        /* a last cluster missing its value stays after the files: it takes none of them as its value */
        {{"-r", "one.amb", "-J", NULL}, {"-r", "one.amb", "-J", NULL}},
        {{"one.amb", "-N", "-rJ", NULL}, {"-N", "one.amb", "-rJ", NULL}},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage, argv);
        if (argc < 0) {
            rc = 1;
            continue;
        }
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

/* Whether the file at @p path still holds exactly @p want. */
static int
file_holds(const char* path, const char* want) {
    char got[256];
    return read_file_to_buffer(path, got, sizeof got) == 0 && strcmp(got, want) == 0;
}

/* A session the bootstrap runs in, reused across runs as the app reuses its decoder. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} boot_session;

static int
boot_session_open(boot_session* s) {
    s->opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    s->state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!s->opts || !s->state) {
        free(s->opts);
        free(s->state);
        return -1;
    }
    initOpts(s->opts);
    initState(s->state);
    return 0;
}

static void
boot_session_close(boot_session* s) {
    freeState(s->state);
    free(s->opts);
    free(s->state);
}

/* One dsd_runtime_bootstrap() of @p args (program name added) in @p session, with both streams captured. */
typedef struct {
    int boot;
    int exit_rc;
    int argc_effective;
    char out[65536];
    char err[8192];
} boot_run;

static int
bootstrap_args_in(boot_session* session, const char* const* args, boot_run* run) {
    static char storage[ARGS_MAX + 1][ARG_BYTES];
    char* argv[ARGS_MAX + 2];
    const int argc = build_argv(args, storage, argv);
    char out_path[DSD_TEST_PATH_MAX];
    const int out_fd = dsd_test_mkstemp(out_path, sizeof out_path, "runtime_cli_argv_check_stdout");
    if (argc < 0 || out_fd < 0) {
        if (out_fd >= 0) {
            dsd_close(out_fd);
            (void)dsd_remove_file(out_path);
        }
        return -1;
    }
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "runtime_cli_argv_check") != 0) {
        dsd_close(out_fd);
        (void)dsd_remove_file(out_path);
        return -1;
    }
    (void)fflush(stdout);
    const int saved_out = dsd_dup(DSD_STDOUT_FILENO);
    (void)dsd_dup2(out_fd, DSD_STDOUT_FILENO);
    dsd_close(out_fd);
    run->exit_rc = -1;
    run->argc_effective = -1;
    run->boot = dsd_runtime_bootstrap(argc, argv, session->opts, session->state, &run->argc_effective, &run->exit_rc);
    (void)fflush(stdout);
    if (saved_out >= 0) {
        (void)dsd_dup2(saved_out, DSD_STDOUT_FILENO);
        dsd_close(saved_out);
    }
    const int end_rc = dsd_test_capture_stderr_end(&cap);
    const int read_rc = dsd_test_capture_stderr_read(&cap, run->err, sizeof run->err);
    const int out_rc = read_file_to_buffer(out_path, run->out, sizeof run->out);
    (void)dsd_remove_file(out_path);
    return (end_rc == 0 && read_rc == 0 && out_rc == 0) ? 0 : -1;
}

static int
bootstrap_args(const char* const* args, boot_run* run, int* system_id) {
    boot_session session;
    if (boot_session_open(&session) != 0) {
        return -1;
    }
    const int rc = bootstrap_args_in(&session, args, run);
    *system_id = session.opts->rdio_system_id;
    boot_session_close(&session);
    return rc;
}

/* Values longer than what holds them (issue #1037), none of them a file: a 1024-byte config path (the autosave keeps
   1023), a 2048-byte --iq-capture path, an extensionless one of 2040 whose .iq.json sidecar name does not fit its 2048,
   a 2048-byte --iq-info metadata name, and a 1024-byte file for -r (its name is kept in 1023). */
static struct {
    char cfg1024[1025];
    char cap2048[2049];
    char cap2040[2041];
    char info2048[2049];
    char op1024[1025];
    char m17long[64];
    char hold64[65];
    char url1024[1025];
    char tok256[257];
    char vc2048[2049];
} g_long;

static void
long_values_init(void) {
    DSD_MEMSET(&g_long, 0, sizeof g_long);
    DSD_MEMSET(g_long.cfg1024, 'c', 1020U);
    DSD_MEMCPY(g_long.cfg1024 + 1020, ".ini", 4U);
    DSD_MEMSET(g_long.cap2048, 'q', 2048U);
    DSD_MEMSET(g_long.cap2040, 'q', 2040U);
    DSD_MEMSET(g_long.info2048, 'i', 2043U);
    DSD_MEMCPY(g_long.info2048 + 2043, ".json", 5U);
    DSD_MEMSET(g_long.op1024, 'r', 1024U);
    /* -M holds 49 bytes, a --trunk-scan-hold id 63, --rdio-api-url 1023, --api-token 255; --validate-config's path
       is resolved into 2047. */
    DSD_MEMCPY(g_long.m17long, "M17:", 4U);
    DSD_MEMSET(g_long.m17long + 4, '1', 46U);
    DSD_MEMSET(g_long.hold64, 'h', 64U);
    DSD_MEMSET(g_long.url1024, 'u', 1024U);
    DSD_MEMSET(g_long.tok256, 't', 256U);
    DSD_MEMSET(g_long.vc2048, '7', 2048U);
}

/* @p refused with "{ini}", "{dir}" and the g_long placeholders replaced, into @p args. */
static void
fill_args(const char* const* refused, const char* ini, const char* dir, const char** args) {
    const struct {
        const char* name;
        const char* value;
    } k_fill[] = {
        {"{ini}", ini},
        {"{dir}", dir},
        {"{cfg1024}", g_long.cfg1024},
        {"{cap2048}", g_long.cap2048},
        {"{cap2040}", g_long.cap2040},
        {"{info2048}", g_long.info2048},
        {"{op1024}", g_long.op1024},
        {"{m17long}", g_long.m17long},
        {"{hold64}", g_long.hold64},
        {"{url1024}", g_long.url1024},
        {"{tok256}", g_long.tok256},
        {"{vc2048}", g_long.vc2048},
    };

    size_t n = 0;
    for (; refused[n] != NULL; n++) {
        args[n] = refused[n];
        for (size_t k = 0; k < sizeof k_fill / sizeof k_fill[0]; k++) {
            if (strcmp(refused[n], k_fill[k].name) == 0) {
                args[n] = k_fill[k].value;
            }
        }
    }
    args[n] = NULL;
}

/* A refused argv loads no config (a valid one carrying a marker), prints no load notice, makes no folder (no parse
   does: -d is the run's, issue #1023), prints no help and runs no one-shot, and says why on stderr; the same argv
   without its fault does each of those but the folder (the positive controls). */
static int
test_refusal_comes_before_any_side_effect(void) {
    char ini[DSD_TEST_PATH_MAX];
    char parent[DSD_TEST_PATH_MAX];
    char made[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(ini, sizeof ini, "runtime_cli_argv_check_ini");
    if (fd < 0) {
        return 1;
    }
    static const char k_marker[] = "[recording]\nrdio_system_id = 77\n";
    const int wrote = (size_t)dsd_write(fd, k_marker, sizeof k_marker - 1U) == sizeof k_marker - 1U;
    dsd_close(fd);
    if (dsd_test_mkdtemp(parent, sizeof parent, "runtime_cli_argv_check_dir") == NULL
        || dsd_test_path_join(made, sizeof made, parent, "made") != 0) {
        (void)dsd_remove_file(ini);
        return 1;
    }
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    long_values_init();
    int rc = wrote ? 0 : 1;
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL) {
        (void)dsd_remove_file(ini);
        (void)dsd_test_rmdir(parent);
        return 1;
    }
    int system_id = 0;
    const char* args[ARGS_MAX];
    /* Controls: the config loads, --print-config prints it, -h prints help, -d makes its folder. */
    static const char* const loads[] = {"--config", "{ini}", "--frontend", "none", NULL};
    fill_args(loads, ini, made, args);
    if (bootstrap_args(args, run, &system_id) != 0 || run->boot != DSD_BOOTSTRAP_CONTINUE || system_id != 77
        || strstr(run->err, "Loaded user config") == NULL) {
        DSD_FPRINTF(stderr, "control: the config did not load (boot %d system %d)\n%s\n", run->boot, system_id,
                    run->err);
        rc = 1;
    }
    static const char* const prints[] = {"--config", "{ini}", "--print-config", NULL};
    fill_args(prints, ini, made, args);
    if (bootstrap_args(args, run, &system_id) != 0 || run->boot != DSD_BOOTSTRAP_EXIT
        || strstr(run->out, "rdio_system_id = 77") == NULL) {
        DSD_FPRINTF(stderr, "control: --print-config did not print (boot %d)\n", run->boot);
        rc = 1;
    }
    static const char* const no_config[] = {"--no-config", "--frontend", "none", NULL};
    if (bootstrap_args(no_config, run, &system_id) != 0 || run->boot != DSD_BOOTSTRAP_CONTINUE
        || strstr(run->err, "--no-config has no effect") == NULL) {
        DSD_FPRINTF(stderr, "control: --no-config printed no notice (boot %d)\n", run->boot);
        rc = 1;
    }
    static const char* const help[] = {"-h", NULL};
    if (bootstrap_args(help, run, &system_id) != 0 || run->boot != DSD_BOOTSTRAP_EXIT || run->exit_rc != 0
        || strstr(run->out, "Usage") == NULL) {
        DSD_FPRINTF(stderr, "control: -h printed no help (boot %d exit %d)\n", run->boot, run->exit_rc);
        rc = 1;
    }
    /* -d is taken as the run's folder; the run creates it when it starts (issue #1023), so an accepted start makes
       none either, and the refusals below are checked against no folder by that. */
    static const char* const makes[] = {"-d", "{dir}", "--frontend", "none", NULL};
    fill_args(makes, ini, made, args);
    dsd_stat_t st;
    boot_session made_session;
    if (boot_session_open(&made_session) != 0) {
        rc = 1;
    } else {
        if (bootstrap_args_in(&made_session, args, run) != 0 || run->boot != DSD_BOOTSTRAP_CONTINUE
            || strcmp(made_session.opts->mbe_out_dir, made) != 0 || dsd_stat_path(made, &st) == 0) {
            DSD_FPRINTF(stderr, "control: -d was not taken, or made its folder at the parse (boot %d)\n", run->boot);
            rc = 1;
        }
        boot_session_close(&made_session);
    }
    (void)dsd_test_rmdir(made);

    static const struct {
        const char* args[ARGS_MAX];
        const char* says;
        int usage; /* the refusal prints the usage text itself */
    } refused[] = {
        {{"--config", "{ini}", "-J", NULL}, "Option -J requires an argument", 1},
        {{"-o", "--config", "{ini}", "null", "-h", NULL}, "-o needs a value, but an option follows it", 0},
        {{"--config", "{ini}", "-h", "--validate-config=x", NULL},
         "--validate-config takes its value as the next argument",
         0},
        {{"--config", "{ini}", "--print-config", "stray", NULL}, "argument 4 is an unexpected file name", 0},
        {{"-d", "{dir}", "-J", NULL}, "Option -J requires an argument", 1},
        /* the IF options take no value starting with '-': refused before the config loads, whatever follows */
        {{"--config", "{ini}", "--if-hz", "-", NULL}, "--if-hz requires a value", 0},
        {{"--config", "{ini}", "--if-channel", "--unknown", NULL}, "--if-channel requires a value", 0},
        {{"--config", "{ini}", "--if-spectrum", "--frame-log=x", NULL}, "--if-spectrum requires a value", 0},
        {{"--config", "{ini}", "--iq-replay-freq", "--print-config", NULL}, "--iq-replay-freq requires a value", 0},
        {{"--config", "{ini}", "--if-hz", "-1", NULL}, "--if-hz requires a value", 0},
        /* a refusal comes before the --no-config notice too */
        {{"--no-config", "-J", NULL}, "Option -J requires an argument", 1},
        /* values (issue #1037 part 2): refused before the config loads, -h runs or -d makes its folder */
        {{"--config", "{ini}", "-J", "-x", "-h", NULL}, "-J: a file or folder name starting with '-'", 0},
        {{"-h", "--config", "{ini}", "-o", "-fs", NULL}, "-o: no such output", 0},
        {{"--config", "{ini}", "-d", "{dir}", "-i", "-P", NULL}, "-i: a value starting with '-' is no input", 0},
        {{"--config", "{ini}", "--print-config", "-o", "udp:127.0.0.1:70000", NULL}, "-o: the port must be", 0},
        {{"--config", "{ini}", "--frame-log", "", "--print-config", NULL}, "--frame-log requires a value", 0},
        {{"--config", "{ini}", "-C", "", "-h", NULL}, "Option -C requires a non-empty argument", 0},
        {{"--config", "{ini}", "-r", "--", "-x.amb", NULL}, "argument 5: a file name starting with '-'", 0},
        {{"--no-config", "-o", "pulsefoo", NULL}, "-o: no such output", 0},
        /* the structure first, wherever each fault stands: the later -J collision, not the earlier bad -o */
        {{"--config", "{ini}", "-o", "bogus", "-J", "--print-config", NULL},
         "-J needs a value, but an option follows it",
         0},
        /* limits (issue #1037): each value is checked against what holds it, an earlier over-long one not hidden by a
           later good one; before, the config loaded (and --no-config's notice printed) first */
        {{"--no-config", "--config", "{cfg1024}", "--config", "{ini}", "-h", NULL},
         "Config path is too long (at most 1023 bytes)",
         0},
        {{"--config", "{ini}", "--iq-capture", "{cap2048}", "--iq-capture", "ok", "--print-config", NULL},
         "Invalid --iq-capture path",
         0},
        {{"--config", "{ini}", "--iq-capture", "{cap2040}", "--print-config", NULL},
         "Invalid --iq-capture path: its data or sidecar file name is too long",
         0},
        {{"--config", "{ini}", "--iq-info", "{info2048}", NULL}, "--iq-info path is too long", 0},
        {{"--config", "{ini}", "-r", "{op1024}", NULL}, "argument 4: the file name is longer than 1023 bytes", 0},
        /* an empty short-option value and a bad -X, refused before the config loads */
        {{"--config", "{ini}", "-s", "", "--print-config", NULL}, "Option -s requires a non-empty argument", 0},
        {{"--config", "{ini}", "-X", "-1ABC123DEF", "--print-config", NULL}, "-X expects exactly 11 hex chars", 0},
        /* a control character in -o; a bad -o is not hidden by a good one after it */
        {{"--config", "{ini}", "-o", "pulse:SINK\nSENTINEL", "--print-config", NULL},
         "-o: the value holds a control character",
         0},
        {{"--config", "{ini}", "-o", "bogus", "-o", "null", "--print-config", NULL}, "-o: no such output", 0},
        {{"--config", "{ini}", "-i", "pulse:src\nSENTINEL", NULL}, "-i: the value holds a control character", 0},
        /* values the parser sizes itself, refused before -h prints its help (issue #1037) */
        {{"--config", "{ini}", "-h", "-M", "{m17long}", NULL}, "-M value is longer than 49 bytes", 0},
        {{"--config", "{ini}", "-M", "M17:7:A\nFORGED:B", "-h", NULL}, "-M: the value holds a control character", 0},
        {{"--config", "{ini}", "--trunk-scan-hold", "{hold64}", "-h", NULL},
         "--trunk-scan-hold target id is too long",
         0},
        {{"--config", "{ini}", "--rdio-api-url", "{url1024}", "-h", NULL}, "--rdio-api-url value is too long", 0},
        {{"--config", "{ini}", "--api-token", "{tok256}", "-h", NULL}, "--api-token must be 1 to 255 bytes", 0},
    };

    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        fill_args(refused[i].args, ini, made, args);
        system_id = -1;
        const int ok = bootstrap_args(args, run, &system_id) == 0;
        const int usage_shown = strstr(run->out, "Usage") != NULL;
        if (!ok || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1 || system_id != 0
            || strstr(run->err, "Loaded user config") != NULL || strstr(run->err, "--no-config has no effect") != NULL
            || strstr(run->err, refused[i].says) == NULL || usage_shown != refused[i].usage
            || strstr(run->err, "SENTINEL") != NULL || strstr(run->out, "SENTINEL") != NULL
            || strstr(run->out, "rdio_system_id") != NULL || dsd_stat_path(made, &st) == 0) {
            DSD_FPRINTF(stderr, "refused case %zu: boot %d exit %d system %d usage %d\n%s\n", i, run->boot,
                        run->exit_rc, system_id, usage_shown, run->err);
            rc = 1;
        }
        (void)dsd_test_rmdir(made);
    }

    /* A session reused after a run that loaded a config is reset by a refused start too: nothing autosaves into the
       earlier run's file. */
    boot_session session;
    if (boot_session_open(&session) == 0) {
        fill_args(loads, ini, made, args);
        const int first = bootstrap_args_in(&session, args, run) == 0 && session.state->config_autosave_enabled
                          && strcmp(session.state->config_autosave_path, ini) == 0;
        static const char* const bad[] = {"-J", NULL};
        const int second = bootstrap_args_in(&session, bad, run) == 0 && run->boot == DSD_BOOTSTRAP_ERROR;
        if (!first || !second || session.state->config_autosave_enabled != 0
            || session.state->config_autosave_path[0] != '\0') {
            DSD_FPRINTF(stderr, "a refused start left the earlier run's autosave on (%d %d %d)\n", first, second,
                        session.state->config_autosave_enabled);
            rc = 1;
        }
#if defined(FE_TONEAREST) && defined(FE_DOWNWARD)
        /* Gate r8: a start refused for its rounding mode resets the session too, the receiver's ending included. */
        fill_args(loads, ini, made, args);
        const int loaded = bootstrap_args_in(&session, args, run) == 0 && session.state->config_autosave_enabled;
        dsd_input_failure_report_receiver_end(DSD_INPUT_FAILURE_DEVICE, -19);
        const int saved_round = fegetround();
        (void)fesetround(FE_DOWNWARD);
        const int ran = bootstrap_args_in(&session, args, run);
        (void)fesetround(saved_round);
        if (!loaded || ran != 0 || run->boot != DSD_BOOTSTRAP_ERROR || session.state->config_autosave_enabled != 0
            || session.state->config_autosave_path[0] != '\0' || dsd_input_failure_receiver_ended()) {
            DSD_FPRINTF(stderr,
                        "a start refused for its rounding mode kept the last run (%d %d autosave %d ended %d)\n",
                        loaded, run->boot, session.state->config_autosave_enabled, dsd_input_failure_receiver_ended());
            rc = 1;
        }
        dsd_input_failure_clear();
#endif
        boot_session_close(&session);
    } else {
        rc = 1;
    }
    free(run);
    (void)dsd_remove_file(ini);
    (void)dsd_test_rmdir(parent);
    return rc;
}

/* A refusal prints no argument's text anywhere, with --show-keys too: the whole of stderr (the refusal) and of stdout
   (the usage text, about 38 kB, which the capture holds whole) are searched for a credential-shaped sentinel. */
static int
test_refusal_output_holds_no_secret(void) {
    static const struct {
        const char* args[ARGS_MAX];
        const char* says;
        int usage;
    } cases[] = {
        {{"--show-keys", "--rdio-api-keySENTINEL_KEY_1", NULL}, "Unrecognized option (argument 2)", 1},
        {{"--show-keys", "--rdio-api-key=SENTINEL_KEY_2", NULL}, "takes its value as the next argument", 0},
        {{"--show-keys", "-J", "--rdio-api-url=SENTINEL_KEY_3", NULL}, "--rdio-api-url takes its value", 0},
        {{"--show-keys", "-uSENTINEL_KEY_4", NULL}, "Unrecognized option '-u'", 1},
        {{"--show-keys", "--api-token", "SENTINEL_KEY_5", "SENTINEL_KEY_6", NULL},
         "argument 4 is an unexpected file name",
         0},
    };

    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL) {
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int system_id = 0;
        const int ok = bootstrap_args(cases[i].args, run, &system_id) == 0;
        const int usage_shown = strstr(run->out, "Usage") != NULL;
        const size_t out_len = strlen(run->out);
        if (!ok || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1 || strstr(run->err, cases[i].says) == NULL
            || usage_shown != cases[i].usage || out_len + 1U >= sizeof run->out
            || strlen(run->err) + 1U >= sizeof run->err /* a full capture may have cut something off */
            || strstr(run->out, "SENTINEL") != NULL || strstr(run->err, "SENTINEL") != NULL) {
            DSD_FPRINTF(stderr, "secret case %zu: boot %d exit %d usage %d out %zu bytes\n%s\n", i, run->boot,
                        run->exit_rc, usage_shown, out_len, run->err);
            rc = 1;
        }
    }
    free(run);
    return rc;
}

/* Playback through the bootstrap: files before, between and after the options, and past a getopt `--`, are the
   suffix the parse keeps (state->cli_argv), in order, every option before them blanked. */
static int
test_bootstrap_keeps_the_playback_files(void) {
    static const char* const args[] = {"one.amb",  "--frontend", "none", "-Nr",   "--api-token", "-r",       "-L",
                                       "./x.lrrp", "two.amb",    "-s",   "48000", "--",          "./-x.amb", NULL};
    static const char* const files[] = {"one.amb", "two.amb", "./-x.amb"};
    boot_session session;
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL || boot_session_open(&session) != 0) {
        free(run);
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = 0;
    const dsd_state* st = session.state;
    if (bootstrap_args_in(&session, args, run) != 0 || run->boot != DSD_BOOTSTRAP_CONTINUE
        || session.opts->playfiles != 1 || run->argc_effective != 10 || st->optind != 7 || st->cli_argc_effective != 10
        || st->cli_argv == NULL || st->cli_argv[10] != NULL) {
        DSD_FPRINTF(stderr, "playback: boot %d argc %d optind %d\n%s\n", run->boot, run->argc_effective, st->optind,
                    run->err);
        rc = 1;
    }
    for (int i = 0; rc == 0 && i < 10; i++) {
        const char* want = i < 7 ? "" : files[i - 7];
        if (strcmp(st->cli_argv[i], want) != 0) {
            DSD_FPRINTF(stderr, "playback: kept argument %d is '%s', want '%s'\n", i, st->cli_argv[i], want);
            rc = 1;
        }
    }
    boot_session_close(&session);
    free(run);
    return rc;
}

/* -r with no file to play (issue #1037 part 2) is refused by the structure check, before the value pass, help, the
   config and any output: a bootstrap of each argv below stops with exit 1, prints the refusal and nothing on stdout (no
   help, no config), and creates no -w file. */
static int
test_playback_without_a_file_is_refused(void) {
    char dir[DSD_TEST_PATH_MAX];
    char wav[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "runtime_cli_argv_check_nofile")
        || dsd_test_path_join(wav, sizeof wav, dir, "w.wav") != 0) {
        return 1;
    }
    const char* const argvs[][ARGS_MAX] = {
        {"-r", NULL},
        {"-r", "--", NULL},
        {"-r", "-h", NULL},
        {"-h", "-r", NULL},
        {"-r", "--print-config", NULL},
        {"-r", "-t", "nan", NULL},
        {"-r", "--calc-step", "1", NULL},
        {"-r", "-w", wav, NULL},
    };
    int rc = 0;
    /* The message, with no usage; the value pass reports the structural refusal before a value of its own. */
    dsd_cli_argv_check chk;
    DSD_MEMSET(&chk, 0, sizeof chk);
    chk.status = DSD_CLI_ARGV_NO_PLAYBACK_FILE;
    chk.index = 1;
    DSD_SNPRINTF(chk.option, sizeof chk.option, "%s", "-r");
    char msg[256];
    const int usage = dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
    if (usage != 0 || strcmp(msg, "-r needs at least one MBE file to play") != 0) {
        DSD_FPRINTF(stderr, "no file: message '%s' usage %d\n", msg, usage);
        rc = 1;
    }
    for (size_t i = 5; i < 7; i++) {
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(argvs[i], storage, argv);
        if (argc < 0 || dsd_cli_check_values(argc, argv, &chk) != DSD_CLI_ARGV_NO_PLAYBACK_FILE || chk.index != 1) {
            DSD_FPRINTF(stderr, "no file: the value pass of case %zu reports status %d\n", i, (int)chk.status);
            rc = 1;
        }
    }
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    rc |= run == NULL ? 1 : 0;
    for (size_t i = 0; run != NULL && i < sizeof argvs / sizeof argvs[0]; i++) {
        boot_session session;
        if (boot_session_open(&session) != 0) {
            rc = 1;
            break;
        }
        const int ran = bootstrap_args_in(&session, argvs[i], run);
        if (ran != 0 || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1 || run->out[0] != '\0'
            || strstr(run->err, "-r needs at least one MBE file to play") == NULL
            || strstr(run->err, "--calc-lcn") != NULL || strstr(run->err, "-t (argument") != NULL) {
            DSD_FPRINTF(stderr, "no file case %zu (%s %s): boot %d exit %d\nstdout: %.200s\nstderr: %s\n", i,
                        argvs[i][0], argvs[i][1] != NULL ? argvs[i][1] : "", run->boot, run->exit_rc, run->out,
                        run->err);
            rc = 1;
        }
        boot_session_close(&session);
    }
    FILE* made = dsd_fopen_existing_regular_file(wav, "rb");
    if (made != NULL) {
        (void)fclose(made);
        (void)dsd_remove_file(wav);
        DSD_FPRINTF(stderr, "no file: -w created its file\n");
        rc = 1;
    }
    (void)dsd_test_unsetenv("DSD_NEO_NO_BOOTSTRAP");
    if (dsd_test_rmdir(dir) != 0) {
        rc = 1;
    }
    free(run);
    return rc;
}

/* Set while a test parses twice in one session (issue #1037 B5): parse_capturing_in() then keeps the session layer. */
static int g_parse_keeps_session;

/* dsd_parse_args() of @p args (program name added) on @p opts and @p state, initialized here, with what it printed on
   stdout in @p out and on stderr in @p err. -100 when it could not run or a capture filled its buffer (something may
   have been cut off). The caller frees what the parse left in @p state. */
static int
parse_capturing_in(const char* const* args, dsd_opts* opts, dsd_state* state, int* exit_rc, char* out, size_t out_size,
                   char* err, size_t err_size) {
    static char storage[ARGS_MAX + 1][ARG_BYTES];
    char* argv[ARGS_MAX + 2];
    const int argc = build_argv(args, storage, argv);
    if (argc < 0) {
        return -100;
    }
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_argv_check_out");
    dsd_test_capture_stderr cap;
    const int capturing = fd >= 0 && dsd_test_capture_stderr_begin(&cap, "runtime_cli_argv_check_err") == 0;
    if (!capturing) {
        if (fd >= 0) {
            dsd_close(fd);
            (void)dsd_remove_file(path);
        }
        return -100;
    }
    /* A session of its own, as the bootstrap starts one: no option an earlier parse set for its session carries over
       (unless a test parses twice in one session on purpose). */
    if (!g_parse_keeps_session) {
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    }
    initOpts(opts);
    initState(state);
    (void)fflush(stdout);
    const int saved = dsd_dup(DSD_STDOUT_FILENO);
    (void)dsd_dup2(fd, DSD_STDOUT_FILENO);
    dsd_close(fd);
    int argc_effective = 0;
    *exit_rc = -1;
    const int rc = dsd_parse_args(argc, argv, opts, state, &argc_effective, exit_rc);
    (void)fflush(stdout);
    if (saved >= 0) {
        (void)dsd_dup2(saved, DSD_STDOUT_FILENO);
        dsd_close(saved);
    }
    const int end_rc = dsd_test_capture_stderr_end(&cap);
    const int err_rc = dsd_test_capture_stderr_read(&cap, err, err_size);
    const int read_rc = read_file_to_buffer(path, out, out_size);
    (void)dsd_remove_file(path);
    const int full = strlen(out) + 1U >= out_size || strlen(err) + 1U >= err_size;
    return (read_rc == 0 && end_rc == 0 && err_rc == 0 && !full) ? rc : -100;
}

/* parse_capturing_in() on a session of its own, freed after. */
static int
parse_capturing(const char* const* args, int* exit_rc, char* out, size_t out_size, char* err, size_t err_size) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -100;
    }
    const int rc = parse_capturing_in(args, opts, state, exit_rc, out, out_size, err, err_size);
    freeState(state);
    free(opts);
    free(state);
    return rc;
}

/* --src-csv imports its list as it is parsed: the control imports one alias and says so; the same argv with a refused
   -o after it imports nothing. */
static int
src_csv_refusal_imports_nothing(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "runtime_cli_argv_check_src") != 0) {
        return 1;
    }
    FILE* fp = dsd_fopen_private("src.csv", "wb");
    int rc = fp != NULL && fputs("id,name,tags\n1201,Unit 1201,Ops\n", fp) >= 0 ? 0 : 1;
    if (fp != NULL && fclose(fp) != 0) {
        rc = 1;
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    static char out[65536];
    static char err[8192];
    if (opts != NULL && state != NULL) {
        int exit_rc = -1;
        const char* const good[] = {"--src-csv", "./src.csv", NULL};
        const int good_rc = parse_capturing_in(good, opts, state, &exit_rc, out, sizeof out, err, sizeof err);
        if (good_rc != DSD_PARSE_CONTINUE || dsd_source_alias_count(state) != 1U
            || strstr(err, "Imported source ID list") == NULL) {
            DSD_FPRINTF(stderr, "control: --src-csv imported nothing (rc %d)\n%s\n", good_rc, err);
            rc = 1;
        }
        freeState(state);
        const char* const bad[] = {"--src-csv", "./src.csv", "-o", "bogus", NULL};
        const int bad_rc = parse_capturing_in(bad, opts, state, &exit_rc, out, sizeof out, err, sizeof err);
        if (bad_rc != DSD_PARSE_ERROR || exit_rc != 1 || opts->src_in_file[0] != '\0'
            || dsd_source_alias_loaded(state) != 0 || dsd_source_alias_count(state) != 0U
            || strstr(err, "Imported source ID list") != NULL || strstr(err, "-o: no such output") == NULL) {
            DSD_FPRINTF(stderr, "--src-csv FILE -o bogus: rc %d exit %d\n%s\n", bad_rc, exit_rc, err);
            rc = 1;
        }
        freeState(state);
    } else {
        rc = 1;
    }
    free(opts);
    free(state);
    (void)dsd_remove_file("src.csv");
    rc |= dsd_test_temp_cwd_leave(&cwd) == 0 ? 0 : 1;
    return rc;
}

/* --iq-capture .json names an empty data file: the value pass leaves it to the capture's own refusal, which says
   why. Before, the pass called it too long. */
static int test_iq_capture_suffix_left_to_the_capture(const char* name);

static int
test_iq_capture_json_left_to_the_capture(void) {
    int rc = test_iq_capture_suffix_left_to_the_capture(".json");
    rc |= test_iq_capture_suffix_left_to_the_capture(".JSON"); /* the capture reads the suffix in any case */
    return rc;
}

static int
test_iq_capture_suffix_left_to_the_capture(const char* name) {
    const char* const args[] = {"--iq-capture", name, "--print-config", NULL};
    static char storage[ARGS_MAX + 1][ARG_BYTES];
    char* argv[ARGS_MAX + 2];
    const int argc = build_argv(args, storage, argv);
    dsd_cli_argv_check chk;
    DSD_MEMSET(&chk, 0, sizeof chk);
    int rc = argc > 0 && dsd_cli_check_argv(argc, argv, &chk) == DSD_CLI_ARGV_OK
                     && dsd_cli_check_values(argc, argv, &chk) == DSD_CLI_ARGV_OK
                 ? 0
                 : 1;
    static char out[65536];
    static char err[8192];
    int exit_rc = -1;
    const int prc = parse_capturing(args, &exit_rc, out, sizeof out, err, sizeof err);
    if (rc != 0 || prc != DSD_PARSE_ERROR || exit_rc != 1
        || strstr(err, "Invalid --iq-capture path: derived data path is empty") == NULL
        || strstr(err, "too long") != NULL) {
        DSD_FPRINTF(stderr, "--iq-capture %s: value pass %d, rc %d exit %d\n%s\n", name, (int)chk.status, prc, exit_rc,
                    err);
        rc = 1;
    }
    return rc;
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
    static char out[65536]; /* the usage text the refusal prints is about 38 kB */
    static char err[8192];
    int exit_rc = -1;
    const char* const control[] = {"--calc-lcn", csv, NULL};
    const int control_rc = parse_capturing(control, &exit_rc, out, sizeof out, err, sizeof err);
    if (control_rc != DSD_PARSE_ONE_SHOT || exit_rc != 0 || strstr(out, "450000000") == NULL) {
        DSD_FPRINTF(stderr, "control: the calculator did not run (rc %d exit %d)\n%s\n", control_rc, exit_rc, out);
        rc = 1;
    }
    const char* const refused[] = {"--calc-lcn", csv, "-J", NULL};
    const int refused_rc = parse_capturing(refused, &exit_rc, out, sizeof out, err, sizeof err);
    if (refused_rc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(out, "450000000") != NULL
        || strstr(err, "Option -J requires an argument") == NULL || strstr(out, "Usage") == NULL) {
        DSD_FPRINTF(stderr, "--calc-lcn CSV -J: rc %d exit %d, the calculator ran\n%s\n", refused_rc, exit_rc, out);
        rc = 1;
    }
    /* A refused value (issue #1037) runs it no more than a refused structure: nothing of the value printed. */
    const char* const bad_value[] = {"--calc-lcn", csv, "-J", "-HSENTINEL8", NULL};
    const int value_rc = parse_capturing(bad_value, &exit_rc, out, sizeof out, err, sizeof err);
    if (value_rc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(out, "450000000") != NULL
        || strstr(err, "-J: a file or folder name starting with '-'") == NULL || strstr(out, "SENTINEL") != NULL
        || strstr(err, "SENTINEL") != NULL) {
        DSD_FPRINTF(stderr, "--calc-lcn CSV -J -HSENTINEL8: rc %d exit %d\n%s\n%s\n", value_rc, exit_rc, out, err);
        rc = 1;
    }
    (void)dsd_remove_file(csv);

    /* --iq-info prints a recording's metadata (the control), and nothing when a value is refused. */
    static const char k_fixture[] = DSD_NEO_TEST_IQ_FIXTURE_DIR "/am_tone_synth.iq.json";
    const char* const info[] = {"--iq-info", k_fixture, NULL};
    const int info_rc = parse_capturing(info, &exit_rc, out, sizeof out, err, sizeof err);
    char printed[sizeof out];
    DSD_SNPRINTF(printed, sizeof printed, "%s", out);
    if (info_rc != DSD_PARSE_ONE_SHOT || exit_rc != 0 || printed[0] == '\0') {
        DSD_FPRINTF(stderr, "control: --iq-info printed nothing (rc %d exit %d)\n%s\n", info_rc, exit_rc, err);
        rc = 1;
    }
    const char* const info_bad[] = {"--iq-info", k_fixture, "-o", "bogus", NULL};
    const int info_bad_rc = parse_capturing(info_bad, &exit_rc, out, sizeof out, err, sizeof err);
    if (info_bad_rc != DSD_PARSE_ERROR || exit_rc != 1 || out[0] != '\0' || strstr(err, "-o: no such output") == NULL) {
        DSD_FPRINTF(stderr, "--iq-info FILE -o bogus: rc %d exit %d\n%s\n%s\n", info_bad_rc, exit_rc, out, err);
        rc = 1;
    }

    /* -w only names its WAV, which the run opens when it starts (issue #1023): a parse leaves an existing file as it was
       and makes none, whether it is accepted or refused. */
    char wav[DSD_TEST_PATH_MAX];
    const int wav_fd = dsd_test_mkstemp(wav, sizeof wav, "runtime_cli_argv_check_wav");
    if (wav_fd < 0) {
        return 1;
    }
    static const char k_kept[] = "NOT-A-WAV\n";
    rc |= (size_t)dsd_write(wav_fd, k_kept, sizeof k_kept - 1U) == sizeof k_kept - 1U ? 0 : 1;
    dsd_close(wav_fd);
    char absent[DSD_TEST_PATH_MAX + 8];
    DSD_SNPRINTF(absent, sizeof absent, "%s.new", wav);
    /* Parsed with a good -o, -w keeps the path for the run and opens nothing: no handle, no open attempt (the file is
       not a WAV, so one would fail and say so), no notice, the file as it was. The open's failure is the run's
       (CLI_OUTPUTS_UNTOUCHED). */
    {
        dsd_opts* w_opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
        dsd_state* w_state = (dsd_state*)calloc(1, sizeof(dsd_state));
        if (!w_opts || !w_state) {
            free(w_opts);
            free(w_state);
            return 1;
        }
        const char* const w_good[] = {"-w", wav, "-o", "null", NULL};
        const int good_rc = parse_capturing_in(w_good, w_opts, w_state, &exit_rc, out, sizeof out, err, sizeof err);
        if (good_rc != DSD_PARSE_CONTINUE || strcmp(w_opts->wav_out_file, wav) != 0 || w_opts->static_wav_file != 1
            || w_opts->wav_out_f != NULL || !file_holds(wav, k_kept) || strstr(err, "could not open") != NULL
            || strstr(err, "Static WAV output") != NULL) {
            DSD_FPRINTF(stderr, "-w FILE -o null: rc %d, path kept %d, opened %d\n%s\n", good_rc,
                        strcmp(w_opts->wav_out_file, wav) == 0, w_opts->wav_out_f != NULL, err);
            rc = 1;
        }
        freeState(w_state);
        free(w_opts);
        free(w_state);
    }
    const char* const wavs[2] = {wav, absent};
    for (int k = 0; k < 2; k++) {
        const char* const w_bad[] = {"-w", wavs[k], "-o", "bogus", NULL};
        const int w_rc = parse_capturing(w_bad, &exit_rc, out, sizeof out, err, sizeof err);
        dsd_stat_t st;
        const int intact = k == 0 ? file_holds(wav, k_kept) : dsd_stat_path(absent, &st) != 0;
        if (w_rc != DSD_PARSE_ERROR || exit_rc != 1 || !intact || strstr(err, "could not open") != NULL
            || strstr(err, "Static WAV output") != NULL) {
            DSD_FPRINTF(stderr, "-w %s -o bogus: rc %d exit %d, file left as it was %d\n%s\n",
                        k == 0 ? "existing" : "absent", w_rc, exit_rc, intact, err);
            rc = 1;
        }
    }
    (void)dsd_remove_file(absent);
    (void)dsd_remove_file(wav);
    return rc | src_csv_refusal_imports_nothing();
}

/* Gate r2: --print-config under a comma-decimal locale writes the input threshold with a '.', and that text loads
   back as the same value (it printed "-40,05.0", which the loader refused). Skipped, with a note, when no
   comma-decimal locale is installed. */
static int
test_print_config_under_a_comma_locale(void) {
    static const char* const comma_locales[] = {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8", "de_DE"};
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
        printf("RUNTIME_CLI_ARGV_CHECK: no comma-decimal locale installed; the --print-config check is skipped\n");
        return 0;
    }
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    const char* const args[] = {"--input-level-warn-db", "-40.05", "--print-config", NULL};
    int system_id = 0;
    int rc = 0;
    if (!run || bootstrap_args(args, run, &system_id) != 0 || strstr(run->out, "input_warn_db = -40.05\n") == NULL) {
        DSD_FPRINTF(stderr, "--print-config under %s:\n%s\n", chosen, run ? run->out : "");
        rc = 1;
    }
    char path[DSD_TEST_PATH_MAX];
    const int fd = run != NULL && rc == 0 ? dsd_test_mkstemp(path, sizeof path, "runtime_cli_argv_check_ini") : -1;
    if (fd >= 0) {
        const size_t len = strlen(run->out);
        rc |= (size_t)dsd_write(fd, run->out, len) == len ? 0 : 1;
        dsd_close(fd);
        dsdneoUserConfig back;
        if (dsd_user_config_load(path, &back) != 0 || !back.input_warn_db_is_set
            || !(fabs(back.input_warn_db - -40.05) <= 1e-12)) {
            DSD_FPRINTF(stderr, "the printed config did not load back under %s\n", chosen);
            rc = 1;
        }
        (void)dsd_remove_file(path);
    }
    /* Gate r9: an input spec's frequency reads the "C" locale's '.' too: it printed 451000000 for 451.0125M. */
    const char* const rtl[] = {"-i", "rtl:0:451.0125M", "--print-config", NULL};
    if (run != NULL && (bootstrap_args(rtl, run, &system_id) != 0 || strstr(run->out, "451012500") == NULL)) {
        DSD_FPRINTF(stderr, "-i rtl:0:451.0125M --print-config under %s:\n%s\n%s\n", chosen, run->out, run->err);
        rc = 1;
    }
    free(run);
    (void)setlocale(LC_NUMERIC, "C");
    return rc;
}

/* Gate r9: --print-config whose effective config holds a number with no text that reads back (an initialised
   session's NaN threshold), in round-to-nearest: exit 1, no INI, the export's own diagnostic. Its startup-refusal
   control (FE_DOWNWARD) is test_print_config_fails_without_a_number(). */
static int
test_print_config_fails_on_a_nan_threshold(void) {
    boot_session session;
    if (boot_session_open(&session) != 0) {
        return 1;
    }
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    int rc = 0;
    if (run == NULL) {
        boot_session_close(&session);
        return 1;
    }
    session.opts->input_warn_db = NAN;
    static const char* const args[] = {"--print-config", NULL};
    if (bootstrap_args_in(&session, args, run) != 0 || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1
        || strchr(run->out, '[') != NULL || strstr(run->err, "the effective config was not printed") == NULL
        || strstr(run->err, "input_warn_db") == NULL) {
        DSD_FPRINTF(stderr, "--print-config with a NaN threshold: boot %d exit %d\nstdout:\n%s\nstderr:\n%s\n",
                    run->boot, run->exit_rc, run->out, run->err);
        rc = 1;
    }
    free(run);
    boot_session_close(&session);
    return rc;
}

/* ---- The DMR Tier III calculator's outcomes (issue #1037 part 2, D3) ---- */

/* Gate r5, r7: --print-config under FE_DOWNWARD, where -40.05 has no text that reads back as itself, prints nothing
   and exits 1 (it printed the config without input_warn_db and exited 0, and loading that export brought back the
   default threshold): the start stops before reading a number, as the rounding mode is not round-to-nearest. */
static int
test_print_config_fails_without_a_number(void) {
#if defined(FE_DOWNWARD)
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_argv_check_warn_ini");
    if (fd < 0) {
        return 1;
    }
    static const char k_ini[] = "[input]\nsource = \"pulse\"\ninput_warn_db = -40.05\n";
    int rc = (size_t)dsd_write(fd, k_ini, sizeof k_ini - 1U) == sizeof k_ini - 1U ? 0 : 1;
    dsd_close(fd);
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL) {
        (void)dsd_remove_file(path);
        return 1;
    }
    const char* const args[] = {"--config", path, "--print-config", NULL};
    int system_id = 0;
    const int saved_round = fegetround();
    (void)fesetround(FE_DOWNWARD);
    const int ran = bootstrap_args(args, run, &system_id);
    (void)fesetround(saved_round);
    if (ran != 0 || run->boot == DSD_BOOTSTRAP_CONTINUE || run->exit_rc != 1 || strchr(run->out, '[') != NULL
        || strstr(run->err, "rounding mode is not round-to-nearest") == NULL) {
        DSD_FPRINTF(stderr, "--print-config without a number: boot %d exit %d\nstdout:\n%s\nstderr:\n%s\n", run->boot,
                    run->exit_rc, run->out, run->err);
        rc = 1;
    }
    free(run);
    (void)dsd_remove_file(path);
    return rc;
#else
    return 0;
#endif
}

typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char csv[DSD_TEST_PATH_MAX];     /* 451000000, 451012500, 451037500: a map from LCN 1 */
    char dollar[DSD_TEST_PATH_MAX];  /* "<dir>/$B.csv": 452000000 only */
    char other[DSD_TEST_PATH_MAX];   /* "<dir>/other.csv": 453000000 only */
    char missing[DSD_TEST_PATH_MAX]; /* no such file */
} calc_files;

static int
write_small_file(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (fp == NULL) {
        return -1;
    }
    const size_t len = strlen(text);
    const int ok = fwrite(text, 1U, len, fp) == len;
    return (fclose(fp) == 0 && ok) ? 0 : -1;
}

static void
calc_env_clear(void) {
    static const char* const names[] = {"DSD_NEO_DMR_T3_CALC_CSV", "DSD_NEO_DMR_T3_STEP_HZ",   "DSD_NEO_DMR_T3_CC_FREQ",
                                        "DSD_NEO_DMR_T3_CC_LCN",   "DSD_NEO_DMR_T3_START_LCN", "DSD_NEO_TEST_CALC_A",
                                        "DSD_NEO_TEST_CALC_B"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        (void)dsd_test_unsetenv(names[i]);
    }
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
}

static int
calc_files_make(calc_files* f) {
    DSD_MEMSET(f, 0, sizeof *f);
    if (!dsd_test_mkdtemp(f->dir, sizeof f->dir, "runtime_cli_calc")
        || dsd_test_path_join(f->csv, sizeof f->csv, f->dir, "F.csv")
        || dsd_test_path_join(f->dollar, sizeof f->dollar, f->dir, "$DSD_NEO_TEST_CALC_B.csv")
        || dsd_test_path_join(f->other, sizeof f->other, f->dir, "other.csv")
        || dsd_test_path_join(f->missing, sizeof f->missing, f->dir, "missing.csv")) {
        return -1;
    }
    if (write_small_file(f->csv, "freq\n451000000\n451012500\n451037500\n") != 0
        || write_small_file(f->dollar, "freq\n452000000\n") != 0
        || write_small_file(f->other, "freq\n453000000\n") != 0) {
        return -1;
    }
    return 0;
}

static int
calc_files_remove(const calc_files* f) {
    static const char* const names[] = {"F.csv", "$DSD_NEO_TEST_CALC_B.csv", "other.csv", NULL};
    return dsd_test_remove_temp_dir(f->dir, names);
}

/* @p args with "{csv}", "{missing}", "{dollar}" and "{iq}" replaced by the paths, into @p storage. */
static void
calc_args(const calc_files* f, const char* const* args, char storage[][DSD_TEST_PATH_MAX + 16], const char** out) {
    static const char k_iq[] = DSD_NEO_TEST_IQ_FIXTURE_DIR "/dmr_t3_cc.iq.json";
    int n = 0;
    for (; args[n] != NULL; n++) {
        const char* a = args[n];
        if (strcmp(a, "{csv}") == 0) {
            a = f->csv;
        } else if (strcmp(a, "{missing}") == 0) {
            a = f->missing;
        } else if (strcmp(a, "{iq}") == 0) {
            a = k_iq;
        }
        if (strcmp(args[n], "--iq-info={iq}") == 0) {
            DSD_SNPRINTF(storage[n], DSD_TEST_PATH_MAX + 16, "--iq-info=%s", k_iq);
        } else {
            DSD_SNPRINTF(storage[n], DSD_TEST_PATH_MAX + 16, "%s", a);
        }
        out[n] = storage[n];
    }
    out[n] = NULL;
}

/* What each line comes to: a refusal (exit 1, no map), the calculator's own result (its exit code; the map from LCN 1
   when it is 0), or another one-shot or the session continuing. */
static int
test_calculator_outcomes(void) {
    calc_files f;
    if (calc_files_make(&f) != 0) {
        return 1;
    }

    enum { WANT_REFUSED = 0, WANT_MAP, WANT_CALC_EXIT, WANT_IQ, WANT_CONTINUE, WANT_USAGE };

    static const struct {
        const char* env_csv; /* DSD_NEO_DMR_T3_CALC_CSV, "{csv}" or "{missing}"; NULL unset */
        const char* env_name;
        const char* env_value;
        const char* args[10];
        int want;
        int calc_exit;
        const char* says;
    } cases[] = {
        /* B4: a side option without --calc-lcn was ignored */
        {NULL,
         NULL,
         NULL,
         {"--calc-step", "12500", "-h", NULL},
         WANT_REFUSED,
         0,
         "--calc-step (argument 1): needs --calc-lcn on the same command line"},
        {NULL,
         NULL,
         NULL,
         {"--calc-cc-freq", "451.0", "-o", "null", NULL},
         WANT_REFUSED,
         0,
         "--calc-cc-freq (argument 1): needs --calc-lcn on the same command line"},
        {"{csv}",
         NULL,
         NULL,
         {"--calc-start-lcn", "8", "-o", "null", NULL},
         WANT_REFUSED,
         0,
         "--calc-start-lcn (argument 1): needs --calc-lcn on the same command line"},
        /* whichever comes first: the unpaired option or the first value refused */
        {NULL,
         NULL,
         NULL,
         {"--calc-step", "12500", "-t", "nan", NULL},
         WANT_REFUSED,
         0,
         "--calc-step (argument 1): needs --calc-lcn"},
        {NULL,
         NULL,
         NULL,
         {"--calc-step", "12500", "-t", "nan", "--calc-lcn", "{csv}", NULL},
         WANT_REFUSED,
         0,
         "-t (argument 3): must be"},
        {NULL, NULL, NULL, {"-t", "nan", "--calc-step", "12500", NULL}, WANT_REFUSED, 0, "-t (argument 1): must be"},
        /* --api-token takes --calc-lcn as its value: there is no calculator here */
        {NULL,
         NULL,
         NULL,
         {"--api-token", "--calc-lcn", "--calc-step", "12500", "-h", NULL},
         WANT_REFUSED,
         0,
         "--calc-step (argument 3): needs --calc-lcn"},
        /* refused before another one-shot runs */
        {NULL,
         NULL,
         NULL,
         {"--calc-step", "1", "--iq-info", "{iq}", NULL},
         WANT_REFUSED,
         0,
         "--calc-step (argument 1): needs --calc-lcn"},
        {NULL,
         NULL,
         NULL,
         {"--calc-lcn", "{csv}", "--calc-step", "junk", "--iq-info", "{iq}", NULL},
         WANT_REFUSED,
         0,
         "--calc-step (argument 3): must be"},
        /* B11: an earlier bad setting is not hidden by a later good one */
        {NULL,
         NULL,
         NULL,
         {"--calc-lcn", "{csv}", "--calc-step", "junk", "--calc-step", "12500", NULL},
         WANT_REFUSED,
         0,
         "--calc-step (argument 3): must be"},
        {NULL,
         NULL,
         NULL,
         {"--calc-lcn", "{csv}", "--calc-cc-lcn", "4095", "--calc-cc-lcn", "10", NULL},
         WANT_REFUSED,
         0,
         "--calc-cc-lcn (argument 3): must be"},
        /* an unresolved CSV */
        {NULL, NULL, NULL, {"--calc-lcn", "{missing}", NULL}, WANT_REFUSED, 0, "--calc-lcn must name an existing"},
        /* controls: paired in either order, with -h, a side option that replaces an invalid environment one */
        {NULL, NULL, NULL, {"--calc-step", "12500", "--calc-lcn", "{csv}", NULL}, WANT_MAP, 0, NULL},
        {NULL, NULL, NULL, {"--calc-lcn", "{csv}", "-h", NULL}, WANT_MAP, 0, NULL},
        {NULL, "DSD_NEO_DMR_T3_STEP_HZ", "0", {"--calc-lcn", "{csv}", "--calc-step", "12500", NULL}, WANT_MAP, 0, NULL},
        {NULL, "DSD_NEO_DMR_T3_STEP_HZ", "0", {"--calc-lcn", "{csv}", NULL}, WANT_CALC_EXIT, 3, NULL},
        {"{missing}", NULL, NULL, {"--calc-lcn", "{csv}", NULL}, WANT_MAP, 0, NULL},
        /* the environment's calculator: its own settings only */
        {"{csv}", NULL, NULL, {"-h", NULL}, WANT_MAP, 0, NULL},
        {"{csv}", "DSD_NEO_DMR_T3_START_LCN", "5000", {"-o", "null", NULL}, WANT_CALC_EXIT, 3, NULL},
        /* B8: an anchored run checks the start LCN too, and the anchor's LCN is 1..4094 at parse */
        {"{csv}", "DSD_NEO_DMR_T3_START_LCN", "99999", {"-o", "null", NULL}, WANT_CALC_EXIT, 3, NULL},
        {"{missing}", NULL, NULL, {"-h", NULL}, WANT_REFUSED, 0, "DSD_NEO_DMR_T3_CALC_CSV must name an existing"},
        /* --iq-info, before any calculator */
        {"{csv}", NULL, NULL, {"--iq-info", "{iq}", NULL}, WANT_IQ, 0, NULL},
        {NULL, NULL, NULL, {"--calc-lcn", "{missing}", "--calc-step", "1", "--iq-info={iq}", NULL}, WANT_IQ, 0, NULL},
    };

    int rc = 0;
    static char out[65536];
    static char err[8192];
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        calc_env_clear();
        if (cases[i].env_csv != NULL) {
            (void)dsd_test_setenv("DSD_NEO_DMR_T3_CALC_CSV", strcmp(cases[i].env_csv, "{csv}") == 0 ? f.csv : f.missing,
                                  1);
        }
        if (cases[i].env_name != NULL) {
            (void)dsd_test_setenv(cases[i].env_name, cases[i].env_value, 1);
        }
        if (cases[i].env_value != NULL && strcmp(cases[i].env_value, "99999") == 0) { /* the anchored row */
            (void)dsd_test_setenv("DSD_NEO_DMR_T3_CC_FREQ", "451.0", 1);
            (void)dsd_test_setenv("DSD_NEO_DMR_T3_CC_LCN", "10", 1);
        }
        static char storage[12][DSD_TEST_PATH_MAX + 16];
        const char* args[12];
        calc_args(&f, cases[i].args, storage, args);
        int exit_rc = -1;
        const int prc = parse_capturing(args, &exit_rc, out, sizeof out, err, sizeof err);
        const int mapped = strstr(out, "lcn,freq") != NULL;
        int ok = 0;
        switch (cases[i].want) {
            case WANT_REFUSED:
                ok = prc == DSD_PARSE_ERROR && exit_rc == 1 && !mapped && strstr(err, cases[i].says) != NULL;
                break;
            case WANT_MAP:
                ok = prc == DSD_PARSE_ONE_SHOT && exit_rc == 0 && strstr(out, "lcn,freq\n1,451000000\n") != NULL;
                break;
            case WANT_CALC_EXIT: ok = prc == DSD_PARSE_ONE_SHOT && exit_rc == cases[i].calc_exit && !mapped; break;
            case WANT_IQ: ok = prc == DSD_PARSE_ONE_SHOT && exit_rc == 0 && !mapped && out[0] != '\0'; break;
            default: break;
        }
        if (!ok) {
            DSD_FPRINTF(stderr, "calculator case %zu (%s %s): rc %d exit %d map %d\n%s\n", i, cases[i].args[0],
                        cases[i].args[1] ? cases[i].args[1] : "", prc, exit_rc, mapped, err);
            rc = 1;
        }
    }

    /* Through the bootstrap: the calculator runs before --print-config and --validate-config (controls), and an
       unpaired setting is refused before the validation runs. */
    static const struct {
        const char* args[6];
        int want_map;
    } boots[] = {
        {{"--calc-lcn", "{csv}", "--print-config", NULL}, 1},
        {{"--calc-lcn", "{csv}", "--validate-config", "{missing}", NULL}, 1},
        {{"--calc-step", "1", "--validate-config", "{missing}", NULL}, 0},
    };

    for (size_t i = 0; i < sizeof boots / sizeof boots[0]; i++) {
        calc_env_clear();
        static char storage[12][DSD_TEST_PATH_MAX + 16];
        const char* args[12];
        calc_args(&f, boots[i].args, storage, args);
        boot_run* run = (boot_run*)calloc(1, sizeof *run);
        int system_id = 0;
        if (!run || bootstrap_args(args, run, &system_id) != 0) {
            free(run);
            rc = 1;
            continue;
        }
        const int mapped = strstr(run->out, "lcn,freq\n1,451000000\n") != NULL;
        const int ok = boots[i].want_map ? (run->boot == DSD_BOOTSTRAP_EXIT && run->exit_rc == 0 && mapped)
                                         : (run->boot == DSD_BOOTSTRAP_ERROR && run->exit_rc == 1 && !mapped
                                            && strstr(run->err, "--calc-step (argument 1): needs --calc-lcn") != NULL);
        if (!ok) {
            DSD_FPRINTF(stderr, "bootstrap calculator case %zu: boot %d exit %d map %d\n%s\n", i, run->boot,
                        run->exit_rc, mapped, run->err);
            rc = 1;
        }
        free(run);
    }

    /* S6: the file the calculator reads is the one resolved, never a second expansion of its name: "$A" names
       "<dir>/$DSD_NEO_TEST_CALC_B.csv", which a second expansion turned into "<dir>/other.csv". Both selectors. */
    for (int env_branch = 0; env_branch < 2; env_branch++) {
        calc_env_clear();
        (void)dsd_test_setenv("DSD_NEO_TEST_CALC_A", f.dollar, 1);
        (void)dsd_test_setenv("DSD_NEO_TEST_CALC_B", "other", 1);
        const char* const cli_args[] = {"--calc-lcn", "$DSD_NEO_TEST_CALC_A", NULL};
        const char* const env_args[] = {"-h", NULL};
        if (env_branch) {
            (void)dsd_test_setenv("DSD_NEO_DMR_T3_CALC_CSV", "$DSD_NEO_TEST_CALC_A", 1);
        }
        int exit_rc = -1;
        const int prc = parse_capturing(env_branch ? env_args : cli_args, &exit_rc, out, sizeof out, err, sizeof err);
        if (prc != DSD_PARSE_ONE_SHOT || exit_rc != 0 || strstr(out, "452000000") == NULL
            || strstr(out, "453000000") != NULL) {
            DSD_FPRINTF(stderr, "%s selector: the calculator read another file (rc %d exit %d)\n%s\n%s\n",
                        env_branch ? "environment" : "command-line", prc, exit_rc, out, err);
            rc = 1;
        }
    }
    calc_env_clear();
    rc |= calc_files_remove(&f) == 0 ? 0 : 1;
    return rc;
}

#if !DSD_PLATFORM_WIN_NATIVE
/* B7: an environment CSV path of 1024 bytes or more is refused (it was cut to the 1023 bytes the config holds, and the
   calculator ran whatever file that named). The file at the first 1023 bytes exists; with one more byte it does not.
   POSIX only: a 1023-byte path needs the long paths Windows does not give a test. */
static int
test_calculator_overlong_env_csv(void) {
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "runtime_cli_calc_long")) {
        return 1;
    }
    static char path[2048];
    static char dirs[8][2048];
    int ndirs = 0;
    size_t len = (size_t)DSD_SNPRINTF(path, sizeof path, "%s", dir);
    while (len + 201U < 1023U - 8U && ndirs < 8) {
        path[len++] = '/';
        DSD_MEMSET(path + len, 'd', 200U);
        len += 200U;
        path[len] = '\0';
        if (dsd_mkdir(path, 0700) != 0) {
            return 1;
        }
        DSD_SNPRINTF(dirs[ndirs++], sizeof dirs[0], "%s", path);
    }
    path[len++] = '/';
    while (len < 1023U) {
        path[len++] = 'f';
    }
    path[len] = '\0';
    int rc = write_small_file(path, "freq\n451000000\n451012500\n") == 0 ? 0 : 1;
    static char longer[2048];
    DSD_SNPRINTF(longer, sizeof longer, "%sZ", path);
    rc |= strlen(path) == 1023U && strlen(longer) == 1024U ? 0 : 1;

    static char out[65536];
    static char err[8192];

    const struct {
        const char* env;
        int want_refused;
    } rows[] = {{path, 0}, {longer, 1}};

    for (size_t i = 0; i < 2; i++) {
        calc_env_clear();
        (void)dsd_test_setenv("DSD_NEO_DMR_T3_CALC_CSV", rows[i].env, 1);
        const char* const args[] = {"-h", NULL};
        int exit_rc = -1;
        const int prc = parse_capturing(args, &exit_rc, out, sizeof out, err, sizeof err);
        const int mapped = strstr(out, "lcn,freq") != NULL;
        const int ok = rows[i].want_refused
                           ? (prc == DSD_PARSE_ERROR && exit_rc == 1 && !mapped
                              && strstr(err, "DSD_NEO_DMR_T3_CALC_CSV is longer than 1023 bytes") != NULL)
                           : (prc == DSD_PARSE_ONE_SHOT && exit_rc == 0 && mapped);
        if (!ok) {
            DSD_FPRINTF(stderr, "environment CSV of %zu bytes: rc %d exit %d map %d\n%s\n", strlen(rows[i].env), prc,
                        exit_rc, mapped, err);
            rc = 1;
        }
    }
    /* An overlong environment CSV does not get in the way of --iq-info or a command-line CSV. */
    calc_files f;
    if (calc_files_make(&f) != 0) {
        return 1;
    }
    for (int k = 0; k < 2; k++) {
        calc_env_clear();
        (void)dsd_test_setenv("DSD_NEO_DMR_T3_CALC_CSV", longer, 1);
        static char storage[12][DSD_TEST_PATH_MAX + 16];
        const char* args[12];
        const char* const iq_args[] = {"--calc-lcn", "{missing}", "--calc-step", "1", "--iq-info={iq}", NULL};
        const char* const cli_args[] = {"--calc-lcn", "{csv}", NULL};
        calc_args(&f, k == 0 ? iq_args : cli_args, storage, args);
        int exit_rc = -1;
        const int prc = parse_capturing(args, &exit_rc, out, sizeof out, err, sizeof err);
        const int mapped = strstr(out, "lcn,freq\n1,451000000\n") != NULL;
        if (prc != DSD_PARSE_ONE_SHOT || exit_rc != 0 || (k == 0 ? mapped : !mapped)) {
            DSD_FPRINTF(stderr, "overlong environment CSV with %s: rc %d exit %d\n%s\n",
                        k == 0 ? "--iq-info" : "--calc-lcn", prc, exit_rc, err);
            rc = 1;
        }
    }
    calc_env_clear();
    rc |= calc_files_remove(&f) == 0 ? 0 : 1;
    rc |= remove(path) == 0 ? 0 : 1;
    while (ndirs > 0) {
        rc |= dsd_test_rmdir(dirs[--ndirs]) == 0 ? 0 : 1;
    }
    rc |= dsd_test_rmdir(dir) == 0 ? 0 : 1;
    return rc;
}
#endif

/* B6: a calculator setting the session cannot take is a refusal, never a map made with the settings it had. The host
   layer is filled, so no new name fits. */
static int
test_calculator_refused_when_a_setting_cannot_be_set(void) {
    calc_files f;
    if (calc_files_make(&f) != 0) {
        return 1;
    }
    calc_env_clear();
    static char names[DSD_ENV_MAX_NAMES][32];
    for (int n = 0; n < DSD_ENV_MAX_NAMES; n++) {
        DSD_SNPRINTF(names[n], sizeof names[n], "DSD_NEO_TEST_CALC_FILL_%03d", n);
        (void)dsd_env_set(DSD_ENV_LAYER_HOST, names[n], "1");
    }
    static char storage[12][DSD_TEST_PATH_MAX + 16];
    const char* args[12];
    const char* const in[] = {"--calc-lcn", "{csv}", "--calc-step", "25000", NULL};
    calc_args(&f, in, storage, args);
    static char out[65536];
    static char err[8192];
    int exit_rc = -1;
    const int prc = parse_capturing(args, &exit_rc, out, sizeof out, err, sizeof err);
    int rc = 0;
    if (prc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(out, "lcn,freq") != NULL
        || strstr(err, "Could not set DSD_NEO_DMR_T3_STEP_HZ for this session") == NULL) {
        DSD_FPRINTF(stderr, "a full store: rc %d exit %d\n%s\n%s\n", prc, exit_rc, out, err);
        rc = 1;
    }
    calc_env_clear();
    rc |= calc_files_remove(&f) == 0 ? 0 : 1;
    return rc;
}

/* B5: a direct parse continues its session. A command-line calculator leaves its side settings there but no CSV
   selector, so the next parse in the same session runs no calculator of its own: with no CSV anywhere, with a host
   CSV (that one is the host's own selector, and runs), and with the host hiding an exported one. A bootstrap still
   starts a fresh session. */
static int
test_calculator_leaves_no_selector_in_the_session(void) {
    calc_files f;
    if (calc_files_make(&f) != 0) {
        return 1;
    }
    static char out[65536];
    static char err[8192];
    int rc = 0;
    for (int host = 0; host < 3; host++) {
        calc_env_clear();
        if (host == 1) {
            (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_DMR_T3_CALC_CSV", f.other);
        } else if (host == 2) {
            (void)dsd_test_setenv("DSD_NEO_DMR_T3_CALC_CSV", f.other, 1);
            (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_DMR_T3_CALC_CSV", NULL);
        }
        static char storage[12][DSD_TEST_PATH_MAX + 16];
        const char* args[12];
        const char* const first[] = {"--calc-lcn", "{csv}", "--calc-step", "12500", NULL};
        calc_args(&f, first, storage, args);
        g_parse_keeps_session = 1;
        int exit_rc = -1;
        int prc = parse_capturing(args, &exit_rc, out, sizeof out, err, sizeof err);
        if (prc != DSD_PARSE_ONE_SHOT || exit_rc != 0 || strstr(out, "lcn,freq\n1,451000000\n") == NULL) {
            DSD_FPRINTF(stderr, "host %d: the first calculator did not run (rc %d exit %d)\n%s\n", host, prc, exit_rc,
                        err);
            rc = 1;
        }
        char buf[64];
        const char* step = dsd_env_read("DSD_NEO_DMR_T3_STEP_HZ", buf, sizeof buf);
        if (step == NULL || strcmp(step, "12500") != 0) {
            DSD_FPRINTF(stderr, "host %d: the side setting left the session\n", host);
            rc = 1;
        }
        char csv_now[DSD_TEST_PATH_MAX];
        const char* csv_read = dsd_env_read("DSD_NEO_DMR_T3_CALC_CSV", csv_now, sizeof csv_now);
        if ((host == 1) ? (csv_read == NULL || strcmp(csv_read, f.other) != 0) : (csv_read != NULL)) {
            DSD_FPRINTF(stderr, "host %d: the session holds a CSV selector (%s)\n", host, csv_read ? csv_read : "-");
            rc = 1;
        }
        const char* const second[] = {"-o", "null", NULL};
        prc = parse_capturing(second, &exit_rc, out, sizeof out, err, sizeof err);
        g_parse_keeps_session = 0;
        const int ran = strstr(out, "lcn,freq") != NULL;
        if (host == 1 ? (prc != DSD_PARSE_ONE_SHOT || strstr(out, "453000000") == NULL)
                      : (prc != DSD_PARSE_CONTINUE || ran)) {
            DSD_FPRINTF(stderr, "host %d: the next parse: rc %d, calculator %d\n%s\n", host, prc, ran, err);
            rc = 1;
        }
    }
    /* a bootstrap clears the session: the side setting is gone */
    calc_env_clear();
    (void)dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_DMR_T3_STEP_HZ", "12500");
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    const char* const boot[] = {"-o", "null", "--frontend", "none", NULL};
    int system_id = 0;
    if (!run || bootstrap_args(boot, run, &system_id) != 0
        || dsd_env_read("DSD_NEO_DMR_T3_STEP_HZ", out, sizeof out) != NULL) {
        DSD_FPRINTF(stderr, "a bootstrap kept the earlier session's side setting\n");
        rc = 1;
    }
    free(run);
    calc_env_clear();
    rc |= calc_files_remove(&f) == 0 ? 0 : 1;
    return rc;
}

/* A refused value runs nothing before it (issue #1037): an empty short-option value and a bad -X are refused before
   getopt reaches -6 or -c, which open (and truncate) their file as they are parsed; the file keeps its bytes. Before,
   the parser refused them only once -6 or -c had opened the file. The refusal holds no part of the -X value. */
static int
test_value_refusal_leaves_files_alone(void) {
    static const char k_bytes[] = "ORIGINAL-BYTES\n";
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "runtime_cli_argv_check_kept");
    if (fd < 0) {
        return 1;
    }
    const int wrote = (size_t)dsd_write(fd, k_bytes, sizeof k_bytes - 1U) == sizeof k_bytes - 1U;
    dsd_close(fd);

    static const struct {
        const char* args[ARGS_MAX];
        const char* says;
    } cases[] = {
        {{"-6", "{ini}", "-s", "", NULL}, "Option -s requires a non-empty argument"},
        {{"-c", "{ini}", "-X", "-1ABC123DEF", NULL}, "-X expects exactly 11 hex chars (WACN[5]+SYSID[3]+NAC[3])"},
        {{"-c", "{ini}", "-X", "", NULL}, "Option -X requires a non-empty argument"},
        {{"-c", "{ini}", "-M", "{m17long}", NULL}, "-M value is longer than 49 bytes"},
    };

    long_values_init();
    int rc = wrote ? 0 : 1;
    static char out[65536];
    static char err[8192];
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* args[ARGS_MAX];
        fill_args(cases[i].args, path, path, args);
        int exit_rc = -1;
        const int prc = parse_capturing(args, &exit_rc, out, sizeof out, err, sizeof err);
        if (prc != DSD_PARSE_ERROR || exit_rc != 1 || strstr(err, cases[i].says) == NULL || strstr(err, "1ABC") != NULL
            || !file_holds(path, k_bytes)) {
            DSD_FPRINTF(stderr, "file case %zu: rc %d exit %d, file kept %d\n%s\n", i, prc, exit_rc,
                        file_holds(path, k_bytes), err);
            rc = 1;
        }
    }
    (void)dsd_remove_file(path);
    return rc;
}

/* A file -r plays is named in 1023 bytes (issue #1037): a longer name is refused, naming the argument. Before, it was
   cut to 1023 bytes when played, and a file of the cut name played instead; one is made here where the platform's
   paths allow it. */
static int
test_long_playback_name_refused(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "runtime_cli_argv_check_long") != 0) {
        return 1;
    }
    /* Four folders of 200 bytes and a file of 219: 1023 bytes, which the 1024-byte argument starts with. */
    char name[1025];
    char dirs[4][1024];
    size_t len = 0;
    for (int d = 0; d < 4; d++) {
        DSD_MEMSET(name + len, 'd', 200U);
        len += 200U;
        name[len] = '\0';
        DSD_SNPRINTF(dirs[d], sizeof dirs[d], "%s", name);
        name[len++] = '/';
    }
    DSD_MEMSET(name + len, 'f', 1023U - len);
    name[1023] = '\0';
    int rc = 0;
    int made = 0;
#if !DSD_PLATFORM_WIN_NATIVE
    made = 1;
    for (int d = 0; d < 4 && made; d++) {
        made = dsd_mkdir(dirs[d], 0700) == 0;
    }
    FILE* fp = made ? dsd_fopen_private(name, "wb") : NULL;
    made = fp != NULL && fputs("AMBE", fp) >= 0;
    if (fp != NULL && fclose(fp) != 0) {
        made = 0;
    }
    rc |= made ? 0 : 1;
#endif
    name[1023] = 'x';
    name[1024] = '\0';
    const char* const args[] = {"-r", name, NULL};
    static char out[65536];
    static char err[8192];
    int exit_rc = -1;
    const int prc = parse_capturing(args, &exit_rc, out, sizeof out, err, sizeof err);
    if (prc != DSD_PARSE_ERROR || exit_rc != 1
        || strstr(err, "argument 2: the file name is longer than 1023 bytes") == NULL) {
        DSD_FPRINTF(stderr, "long -r file: rc %d exit %d\n%s\n", prc, exit_rc, err);
        rc = 1;
    }
    if (made) {
        name[1023] = '\0';
        (void)dsd_remove_file(name);
    }
    for (int d = 3; d >= 0; d--) {
        (void)dsd_test_rmdir(dirs[d]);
    }
    rc |= dsd_test_temp_cwd_leave(&cwd) == 0 ? 0 : 1;
    return rc;
}

/* A control character in -o is refused (issue #1037), and its text reaches neither stream: before, a Pulse sink or
   UDP host holding one was accepted, and the start's notices printed it (a forged log line, a terminal escape). */
static int
test_output_control_byte_never_printed(void) {
    static const struct {
        const char* args[ARGS_MAX];
    } cases[] = {
        {{"-o", "pulse:SINK\nSENTINEL", "--print-config", NULL}},
        {{"-o", "udp:h\x1b[2JSENTINEL:1", "--print-config", NULL}},
        {{"--frontend", "none", "-o", "null\x01SENTINEL", NULL}},
    };

    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL) {
        return 1;
    }
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int system_id = 0;
        if (bootstrap_args(cases[i].args, run, &system_id) != 0 || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1
            || strstr(run->err, "-o: the value holds a control character") == NULL
            || strstr(run->err, "SENTINEL") != NULL || strstr(run->out, "SENTINEL") != NULL
            || strchr(run->err, '\x1b') != NULL || strchr(run->out, '\x1b') != NULL) {
            DSD_FPRINTF(stderr, "-o control case %zu: boot %d exit %d\n%s\n", i, run->boot, run->exit_rc, run->err);
            rc = 1;
        }
    }
    free(run);
    return rc;
}

/* A lone .ini argument is --config's value (issue #1037), checked as that value is: one holding a control character is
   refused, by the option, with nothing of it printed. Before, it was checked as nothing, and the load's warning printed
   it whole. */
static int
test_lone_ini_is_checked_as_config(void) {
    static const char* const args[] = {"a\nSENTINEL9.ini", NULL};
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL) {
        return 1;
    }
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = 0;
    int system_id = 0;
    if (bootstrap_args(args, run, &system_id) != 0 || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1
        || strstr(run->err, "--config: the value holds a control character") == NULL
        || strstr(run->err, "SENTINEL") != NULL || strstr(run->out, "SENTINEL") != NULL) {
        DSD_FPRINTF(stderr, "lone .ini with a newline: boot %d exit %d\n%s\n", run->boot, run->exit_rc, run->err);
        rc = 1;
    }
    free(run);
    return rc;
}

/* A --profile name is printed only when it may be (issue #1037): one starting with '-' (here a swallowed token) is
   "named by --profile". Before, the missing-profile error quoted it. A printable name keeps its quote. */
static int
test_profile_name_shown_only_printable(void) {
    char ini[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(ini, sizeof ini, "runtime_cli_argv_check_profile");
    if (fd < 0) {
        return 1;
    }
    static const char k_ini[] = "[recording]\nrdio_system_id = 77\n";
    const int wrote = (size_t)dsd_write(fd, k_ini, sizeof k_ini - 1U) == sizeof k_ini - 1U;
    dsd_close(fd);
    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL) {
        (void)dsd_remove_file(ini);
        return 1;
    }
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = wrote ? 0 : 1;
    int system_id = 0;
    const char* const swallowed[] = {"--config", ini, "--profile", "--api-token=SENTINEL7", NULL};
    if (bootstrap_args(swallowed, run, &system_id) != 0 || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1
        || strstr(run->err, "Profile named by --profile not found") == NULL || strstr(run->err, "SENTINEL") != NULL
        || strstr(run->out, "SENTINEL") != NULL) {
        DSD_FPRINTF(stderr, "--profile token: boot %d exit %d\n%s\n", run->boot, run->exit_rc, run->err);
        rc = 1;
    }
    const char* const missing[] = {"--config", ini, "--profile", "missing", NULL};
    if (bootstrap_args(missing, run, &system_id) != 0 || run->boot != DSD_BOOTSTRAP_ERROR
        || strstr(run->err, "Profile 'missing' not found") == NULL) {
        DSD_FPRINTF(stderr, "--profile missing: boot %d\n%s\n", run->boot, run->err);
        rc = 1;
    }
    free(run);
    (void)dsd_remove_file(ini);
    return rc;
}

/* The check the Android service runs before it takes a receiver (dsd_runtime_check_start_argv()): the lone .ini
   shortcut in any case, empty words, a NULL argv, and a value-free message. */
static int
test_start_argv_check(void) {
    static const struct {
        const char* args[ARGS_MAX];
        int want_refused;
        const char* want_text;
    } cases[] = {
        {{"saved.INI", NULL}, 0, ""},
        {{"saved.ini", "-h", NULL}, 1, "argument 1 is an unexpected file name"},
        {{"stray", NULL}, 1, "argument 1 is an unexpected file name"},
        {{"", NULL}, 1, "argument 1 is an unexpected file name"},
        {{"--api-token", "", "-i", "rtl", NULL}, 0, ""},
        {{"-i", "rtl", "--frame-log", "--print-config", NULL},
         1,
         "--frame-log needs a value, but an option follows it"},
        /* a lone .ini is --config's value, checked as one (issue #1037) */
        {{"a\nb.ini", NULL}, 1, "--config: the value holds a control character"},
        {{"x.ini", NULL}, 0, ""},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static char storage[ARGS_MAX + 1][ARG_BYTES];
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage, argv);
        char msg[256];
        if (argc < 0) {
            rc = 1;
            continue;
        }
        const int refused = dsd_runtime_check_start_argv(argc, argv, msg, sizeof msg);
        if (refused != cases[i].want_refused || strstr(msg, cases[i].want_text) == NULL
            || (!refused && msg[0] != '\0')) {
            DSD_FPRINTF(stderr, "start case %zu: refused %d \"%s\"\n", i, refused, msg);
            rc = 1;
        }
    }
    char msg[256];
    if (dsd_runtime_check_start_argv(0, NULL, msg, sizeof msg) != 1 || strstr(msg, "could not be read") == NULL) {
        DSD_FPRINTF(stderr, "a NULL argv is not refused: \"%s\"\n", msg);
        rc = 1;
    }
    /* A NULL element inside argc is refused before anything reads it (the bootstrap's pre-scan would). */
    char prog[] = "dsd-neo";
    char config[] = "--config";
    char* holed[] = {prog, config, NULL, NULL};
    if (dsd_runtime_check_start_argv(3, holed, msg, sizeof msg) != 1 || strstr(msg, "could not be read") == NULL) {
        DSD_FPRINTF(stderr, "a NULL element is not refused: \"%s\"\n", msg);
        rc = 1;
    }
    return rc;
}

/* Issue #1043: the start check refuses a --profile with no config to read it from, with DSD_NEO_CONFIG as the session it
   would start reads it: a host or the process environment counts, the running session's own override or hide does not
   (the bootstrap clears those first), and an empty value is none. The running session's layer is left as it was. */
static int
test_start_argv_profile_source(void) {
    static const char k_needs[] = "--profile (argument 1): needs a config file to read the profile from";

    static const struct {
        const char* process; /* the process environment's value, NULL unset */
        const char* host;    /* "-": hidden; NULL: none */
        const char* session; /* "-": hidden; NULL: none */
        int want_refused;
    } cases[] = {
        {NULL, NULL, NULL, 1},    {"", NULL, NULL, 1},      {"c.ini", NULL, NULL, 0},
        {NULL, "c.ini", NULL, 0}, {NULL, NULL, "c.ini", 1}, /* a running session's own: the next one does not have it */
        {"c.ini", NULL, "-", 0},                            /* a running session's hide: the next one reads it again */
        {"c.ini", "-", NULL, 1},                            /* a host hide holds */
        {NULL, "c.ini", "-", 0},
    };

    char prog[] = "dsd-neo";
    char profile[] = "--profile";
    char name[] = "p";
    char* argv[] = {prog, profile, name, NULL};
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (cases[i].process != NULL) {
            (void)dsd_test_setenv("DSD_NEO_CONFIG", cases[i].process, 1);
        } else {
            (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
        }
        if (cases[i].host != NULL) {
            (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG",
                              strcmp(cases[i].host, "-") == 0 ? NULL : cases[i].host);
        }
        if (cases[i].session != NULL) {
            (void)dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_CONFIG",
                              strcmp(cases[i].session, "-") == 0 ? NULL : cases[i].session);
        }
        char before[64];
        const size_t before_need = dsd_env_copy("DSD_NEO_CONFIG", before, sizeof before);
        char msg[256];
        const int refused = dsd_runtime_check_start_argv(3, argv, msg, sizeof msg);
        char after[64];
        const size_t after_need = dsd_env_copy("DSD_NEO_CONFIG", after, sizeof after);
        if (refused != cases[i].want_refused || (refused && strstr(msg, k_needs) == NULL) || before_need != after_need
            || strcmp(before, after) != 0) {
            DSD_FPRINTF(stderr, "profile source start case %zu: refused %d \"%s\"\n", i, refused, msg);
            rc = 1;
        }
        dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
        dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
    }
    (void)dsd_test_unsetenv("DSD_NEO_CONFIG");
    /* --validate-config naming another file than the profile's, refused at the start check too */
    char config[] = "--config";
    char ini[] = "c.ini";
    char validate[] = "--validate-config";
    char other[] = "d.ini";
    char* mismatch[] = {prog, config, ini, profile, name, validate, other, NULL};
    char msg[256];
    if (dsd_runtime_check_start_argv(7, mismatch, msg, sizeof msg) != 1
        || strstr(msg, "--validate-config (argument 5): with --profile it checks the config") == NULL) {
        DSD_FPRINTF(stderr, "a validation of another file passed the start check: \"%s\"\n", msg);
        rc = 1;
    }
    return rc;
}

/* Issue #1138: where a value carries a quote mark the shell left in. */
static int
test_quote_edge(void) {
    static const struct {
        const char* value;
        int edge;
    } cases[] = {
        {NULL, DSD_CLI_QUOTE_NONE},     {"", DSD_CLI_QUOTE_NONE},        {"'", DSD_CLI_QUOTE_LEADING},
        {"\"", DSD_CLI_QUOTE_LEADING},  {"'a", DSD_CLI_QUOTE_LEADING},   {"'a'", DSD_CLI_QUOTE_LEADING},
        {"a'", DSD_CLI_QUOTE_TRAILING}, {"a\"", DSD_CLI_QUOTE_TRAILING}, {"it's", DSD_CLI_QUOTE_NONE},
        {"a\"b", DSD_CLI_QUOTE_NONE},   {"-H'0B", DSD_CLI_QUOTE_NONE},   {"-H'0B'", DSD_CLI_QUOTE_TRAILING},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (dsd_cli_quote_edge(cases[i].value) != cases[i].edge) {
            DSD_FPRINTF(stderr, "quote edge case %zu: got %d, want %d\n", i, dsd_cli_quote_edge(cases[i].value),
                        cases[i].edge);
            rc = 1;
        }
    }
    return rc;
}

/* Issue #1138: the note after a refusal when a quote mark reached dsd-neo as text, as Windows cmd passes a single
   quote on (-H '<hex> <hex>' typed as the help once showed it arrives as several arguments). It follows an unexpected
   operand, naming the first argument that begins or ends with a quote by its position on the command line as given
   (long options before it included), and a refused vendor key whose value does, by the option. No other refusal has
   one, and the note never holds an argument's text. */
static int
test_quote_note(void) {
    static const struct {
        const char* args[ARGS_MAX];
        const char* refusal;
        const char* note; /* "" for none */
    } cases[] = {
        /* the reporter's line, with made-up digits */
        {{"-H", "'1111AAAA22222222", "3333BBBB44444444", "5555CCCC66666666", "7777DDDD88888888'", NULL},
         "argument 3 is an unexpected file name",
         "argument 2 begins with a quote mark that reached dsd-neo as text; in Windows cmd, put a value that holds "
         "spaces in double quotes, or write a hex key as one unbroken run of digits"},
        {{"--frontend", "none", "-N", "-H", "'1111AAAA22222222", "3333BBBB44444444'", NULL},
         "argument 6 is an unexpected file name",
         "argument 5 begins with a quote mark"},
        {{"-H", "1111AAAA22222222", "3333BBBB44444444'", NULL},
         "argument 3 is an unexpected file name",
         "argument 3 ends with a quote mark"},
        {{"-H", "\"1111AAAA22222222", "3333BBBB44444444\"", NULL},
         "argument 3 is an unexpected file name",
         "argument 2 begins with a quote mark"},
        {{"-H'1111AAAA22222222", "3333BBBB44444444'", NULL},
         "argument 2 is an unexpected file name",
         "argument 2 ends with a quote mark"},
        {{"", "x'", NULL}, "argument 1 is an unexpected file name", "argument 2 ends with a quote mark"},
        {{"-5", "'1111AAAA222222223333BBBB44444444'", NULL},
         "-5 (argument 1): must be 32 hex digits",
         "-5: the value begins with a quote mark that reached dsd-neo as text"},
        {{"-N5'1111AAAA222222223333BBBB44444444", NULL}, "-5 (argument 1): must be", "-5: the value begins with"},
        {{"-!", "1111AAAA222222223333BBBB44444444'", NULL}, "-! (argument 1): must be", "-!: the value ends with"},
        /* no quote mark at an edge, or another refusal: no note */
        {{"-H", "1111AAAA22222222", "3333BBBB44444444", NULL}, "argument 3 is an unexpected file name", ""},
        {{"stray", "it's", NULL}, "argument 1 is an unexpected file name", ""},
        {{"-5", "zz", NULL}, "-5 (argument 1): must be", ""},
        {{"-o", "'bogus'", NULL}, "-o", ""},
        {{"'x'", "-J", "--frame-log", "log", NULL}, "-J needs a value, but an option follows it", ""},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char* argv[ARGS_MAX + 2];
        const int argc = build_argv(cases[i].args, storage_for_wording, argv);
        dsd_cli_argv_check chk;
        if (argc < 0) {
            return 1;
        }
        if (dsd_cli_check_argv(argc, argv, &chk) == DSD_CLI_ARGV_OK) {
            (void)dsd_cli_check_values(argc, argv, &chk);
        }
        char refusal[256];
        char note[256];
        (void)dsd_cli_format_argv_refusal(&chk, refusal, sizeof refusal);
        const int noted = dsd_cli_format_quote_note(argc, argv, &chk, note, sizeof note);
        const int want_note = cases[i].note[0] != '\0';
        if (strstr(refusal, cases[i].refusal) == NULL || noted != want_note
            || (want_note && strncmp(note, cases[i].note, strlen(cases[i].note)) != 0) || (!want_note && note[0])
            || strstr(note, "1111") != NULL || strstr(note, "3333") != NULL || strstr(note, "bogus") != NULL) {
            DSD_FPRINTF(stderr, "quote note case %zu: refusal \"%s\", note %d \"%s\"\n", i, refusal, noted, note);
            rc = 1;
        }
    }
    return rc;
}

/* Count of @p needle in @p hay. */
static int
count_text(const char* hay, const char* needle) {
    int n = 0;
    for (const char* p = strstr(hay, needle); p != NULL; p = strstr(p + 1, needle)) {
        n++;
    }
    return n;
}

/* The refusal @p says once on stderr, followed by the note @p note once ("" for none: no note at all), and neither on
   stdout (issue #1138). */
static int
boot_refusal_then_note(const boot_run* run, const char* says, const char* note) {
    const char* says_at = strstr(run->err, says);
    if (says_at == NULL || count_text(run->err, says) != 1 || strstr(run->out, says) != NULL
        || strstr(run->out, "quote mark") != NULL) {
        return 0;
    }
    if (note[0] == '\0') {
        return count_text(run->err, "quote mark") == 0;
    }
    const char* note_at = strstr(run->err, note);
    return note_at != NULL && note_at > says_at && count_text(run->err, "quote mark") == 1;
}

/* Whether either stream holds one of the @p count fragments of @p secret (NULL ends the list early). */
static int
boot_fragments_printed(const boot_run* run, const char* const* secret, size_t count) {
    for (size_t f = 0; f < count && secret[f] != NULL; f++) {
        if (strstr(run->err, secret[f]) != NULL || strstr(run->out, secret[f]) != NULL) {
            return 1;
        }
    }
    return 0;
}

/* Issue #1138 through the start: the note follows its refusal once, for the structural check, for a vendor key the
   value pass refuses, and for a key the parser refuses (-H, -1, -b, -R and the long key options are read only there),
   and neither stream holds any of the case's digits, with --show-keys too. */
static int
test_quote_note_through_bootstrap(void) {
    static const struct {
        const char* args[ARGS_MAX];
        const char* says;
        const char* note;
        const char* secret[3]; /* each fragment of the value, none of which may be printed */
    } cases[] = {
        {{"--show-keys", "-H", "'9A8B7C6D5E4F3A2B", "1C0D9E8F7A6B5C4D'", NULL},
         "argument 4 is an unexpected file name",
         "argument 3 begins with a quote mark",
         {"9A8B7C6D5E4F3A2B", "1C0D9E8F7A6B5C4D", NULL}},
        {{"--frontend", "none", "-H", "'9A8B7C6D5E'", NULL},
         "-H expects 10, 32, or 64 hex digits",
         "-H: the value begins with a quote mark",
         {"9A8B7C6D5E", NULL, NULL}},
        {{"-HE1F2A3B4C5'", "--show-keys", NULL},
         "-H expects 10, 32, or 64 hex digits",
         "-H: the value ends with",
         {"E1F2A3B4C5", NULL, NULL}},
        {{"-1", "'D4C3B2A190'", NULL}, "-1 expects 1..16 hex digits", "-1: the value begins with", {"D4C3B2A190"}},
        {{"--show-keys", "-b", "'219'", NULL}, "-b expects decimal 0..255", "-b: the value begins with", {"219"}},
        {{"-R", "29871'", NULL}, "-R expects decimal 0..32767", "-R: the value ends with", {"29871"}},
        {{"--show-keys", "-5", "'5F4E3D2C1B0A99887766554433221100'", NULL},
         "-5 (argument 2): must be 32 hex digits",
         "-5: the value begins with",
         {"5F4E3D2C1B0A99887766554433221100", "5F4E3D2C", NULL}},
        {{"-N@", "A1B2C3D4E5F60718293A4B5C6D7E8F90'", NULL},
         "-@ (argument 1): must be",
         "-@: the value ends with",
         {"A1B2C3D4E5F60718293A4B5C6D7E8F90", "A1B2C3D4", NULL}},
        {{"--m17-aes-key", "'B7A6958473625140B7A6958473625140'", NULL},
         "--m17-aes-key expects",
         "--m17-aes-key: the value begins with",
         {"B7A6958473625140", NULL, NULL}},
        {{"--m17-scrambler-key", "'C3B2A1'", NULL},
         "--m17-scrambler-key expects",
         "--m17-scrambler-key: the value begins with",
         {"C3B2A1", NULL, NULL}},
        {{"--tetra-key", "'901,1,F7E6D5C4B3A291807F6E'", NULL},
         "--tetra-key requires",
         "--tetra-key: the value",
         {"F7E6D5C4B3A291807F6E", NULL, NULL}},
        {{"-H", "9A8B7C6D5Q", NULL}, "-H expects 10, 32, or 64 hex digits", "", {"9A8B7C6D5Q", NULL, NULL}},
        {{"-5", "zz5F4E3D2C", NULL}, "-5 (argument 1): must be", "", {"zz5F4E3D2C", NULL, NULL}},
    };

    boot_run* run = (boot_run*)calloc(1, sizeof *run);
    if (run == NULL) {
        return 1;
    }
    (void)dsd_test_setenv("DSD_NEO_NO_BOOTSTRAP", "1", 1);
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int system_id = 0;
        const int ok = bootstrap_args(cases[i].args, run, &system_id) == 0;
        const int notes = count_text(run->err, "quote mark");
        const int leaked = boot_fragments_printed(run, cases[i].secret, 3U);
        if (!ok || run->boot != DSD_BOOTSTRAP_ERROR || run->exit_rc != 1
            || !boot_refusal_then_note(run, cases[i].says, cases[i].note) || leaked) {
            DSD_FPRINTF(stderr, "quote note bootstrap case %zu: boot %d exit %d notes %d leaked %d\n%s\n", i, run->boot,
                        run->exit_rc, notes, leaked, run->err);
            rc = 1;
        }
    }
    free(run);
    return rc;
}

int
main(void) {
    /* The calculator's variables, which an exported one would add to every calculator run here, and the warning
       threshold, which would win over the INI's in the --print-config checks (issue #1037). */
    static const char* const exported[] = {"DSD_NEO_DMR_T3_CALC_CSV",  "DSD_NEO_DMR_T3_STEP_HZ",
                                           "DSD_NEO_DMR_T3_CC_FREQ",   "DSD_NEO_DMR_T3_CC_LCN",
                                           "DSD_NEO_DMR_T3_START_LCN", "DSD_NEO_INPUT_WARN_DB"};
    for (size_t i = 0; i < sizeof exported / sizeof exported[0]; i++) {
        (void)dsd_test_unsetenv(exported[i]);
    }
    int rc = 0;
    rc |= test_check_verdicts();
    rc |= test_messages_carry_no_argument_text();
    rc |= test_missing_value_wording();
    rc |= test_value_verdicts();
    rc |= test_value_wording();
    rc |= test_every_path_option();
    rc |= test_value_walk_trace();
    rc |= test_compaction_puts_options_before_files();
    rc |= test_refusal_comes_before_any_side_effect();
    rc |= test_refusal_output_holds_no_secret();
    rc |= test_bootstrap_keeps_the_playback_files();
    rc |= test_playback_without_a_file_is_refused();
    rc |= test_refusal_runs_no_one_shot();
    rc |= test_calculator_outcomes();
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= test_calculator_overlong_env_csv();
#endif
    rc |= test_calculator_refused_when_a_setting_cannot_be_set();
    rc |= test_calculator_leaves_no_selector_in_the_session();
    rc |= test_print_config_under_a_comma_locale();
    rc |= test_print_config_fails_without_a_number();
    rc |= test_print_config_fails_on_a_nan_threshold();
    rc |= test_start_argv_check();
    rc |= test_start_argv_profile_source();
    rc |= test_value_refusal_leaves_files_alone();
    rc |= test_long_playback_name_refused();
    rc |= test_output_control_byte_never_printed();
    rc |= test_lone_ini_is_checked_as_config();
    rc |= test_profile_name_shown_only_printable();
    rc |= test_iq_capture_json_left_to_the_capture();
    rc |= test_quote_edge();
    rc |= test_quote_note();
    rc |= test_quote_note_through_bootstrap();
    if (rc == 0) {
        printf("RUNTIME_CLI_ARGV_CHECK: OK\n");
    }
    return rc;
}
