// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/runtime/cli.h>

#include <string.h>

static int
compact_matches_exact(const char* arg, const char* const* options, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(arg, options[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static int
compact_matches_prefix(const char* arg, const char* const* options, size_t count) {
    for (size_t i = 0; i < count; i++) {
        size_t n = strlen(options[i]);
        if (strncmp(arg, options[i], n) == 0) {
            return 1;
        }
    }
    return 0;
}

static int
compact_has_next_nonnull(int i, int argc, char** argv) {
    return (i + 1 < argc && argv[i + 1] != NULL);
}

static int
compact_has_next_non_option(int i, int argc, char** argv) {
    return (i + 1 < argc && argv[i + 1] != NULL && argv[i + 1][0] != '-');
}

static int
compact_copy_terminator_tail_or_stop(int start, int argc, char** argv, int* out_w) {
    if (argv[start] == NULL) {
        return 1;
    }
    if (strcmp(argv[start], "--") != 0) {
        return 0;
    }
    for (int i = start; i < argc; ++i) {
        if (argv[i] == NULL) {
            break;
        }
        argv[(*out_w)++] = argv[i];
    }
    return 1;
}

static const char* const k_skip_exact_no_arg[] = {
    "--airspy-list",
    "--auto-ppm",
    "--rtltcp-autotune",
    "--iq-loop",
    "--iq-replay-if",
    "--tetra-uplink",
    "--rdio-api-delete-after-upload",
    "--enc-lockout",
    "--enc-follow",
    "--tg-lockout-session",
    "--tg-lockout-persist",
    "--no-config",
    "--print-config",
    "--interactive-setup",
    "--dump-config-template",
    "--strict-config",
    "--list-profiles",
    "--no-force-key",
    "--no-decryption-keys",
    "--dmr-tg-key-clear",
    "--strict-crc",
    "--no-scan-voice-only",
    "--dmr-debug-burst",
    "--dmr-debug-unsynced",
    "--show-keys",
    "--scan-voice-only",
    "--no-tone-filter",
    "--no-slot-filter",
    "--no-dcc-filter",
    "--no-ran-filter",
    "--no-nac-filter",
    "--no-service-names",
    "--record-unknown-only",
    "--scan-skip-silent",
    "--no-scan-skip-silent",
    "--rtl-list",
    "--rdio-system-by-frequency",
    "--no-rdio-system-by-frequency",
};

static const char* const k_skip_exact_next_any[] = {
    "--airspy-serial",
    "--airspy-sample-rate",
    "--airspy-gain-mode",
    "--airspy-sensitivity-gain",
    "--airspy-linearity-gain",
    "--airspy-lna-gain",
    "--airspy-mixer-gain",
    "--airspy-vga-gain",
    "--airspy-lna-agc",
    "--airspy-mixer-agc",
    "--airspy-bias-tee",
    "--input-volume",
    "--input-level-warn-db",
    "--frame-log",
    "--p25-sm-log",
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
    "--analog-record-max-gap-ms",
    "--analog-record-preroll-ms",
    "--dmr-baofeng-pc5",
    "--dmr-csi-ee72",
    "--dmr-hytera-ota-key",
    "--dmr-vertex-ks-csv",
    "--p25-bandplan-export",
    "--dmr-force-algid",
    "--m17-signature-public-key",
    "--m17-scrambler-key",
    "--m17-aes-key",
    "--key-profile-ref",
    "--auto-ppm-snr",
    "--frontend",
    "--profile",
    "--p25-vc-grace",
    "--p25-min-follow-dwell",
    "--p25-grant-voice-timeout",
    "--p25-mac-hold",
    "--p25-cc-grace",
    "--p25-force-release-extra",
    "--p25-force-release-margin",
    "--p25-p1-err-hold-pct",
    "--p25-p1-err-hold-sec",
    "--trunk-scan",
    "--trunk-scan-off",
    "--trunk-scan-dwell-ms",
    "--trunk-scan-activity-hold-ms",
    "--scan-voice-qualify-ms",
    "--scan-voice-hold-ms",
    "--scan-max-visit-ms",
    "--scan-skip-silent-ms",
    "--nfm-bandwidth-hz",
    "--am-bandwidth-hz",
    "--squelch",
    "--squelch-analog-default",
    "--tone-allow",
    "--slot-allow",
    "--slot-block",
    "--dcc-allow",
    "--dcc-block",
    "--ran-allow",
    "--ran-block",
    "--nac-allow",
    "--nac-block",
    "--slot-name",
    "--dcc-name",
    "--ran-name",
    "--nac-name",
    "--tone-name",
    "--tone-block",
    "--calc-lcn",
    "--calc-step",
    "--calc-cc-freq",
    "--calc-cc-lcn",
    "--calc-start-lcn",
    /* The parser takes these values whatever they start with, and validates them (a port, an IPv4 address, a TETRA
       network or key): a value starting with '-' fails the parse, and is never read as an option meanwhile, so
       --api -T --api 0 turns no trunking on (issue #931). */
    "--lrrp-extra-port",
    "--dmr-udp-comp-port",
    "--rtl-udp-control",
    "--rtl-udp-control-bind",
    "--api",
    "--api-bind",
    "--tetra-net",
    "--tetra-key",
};

/* Their value is taken whatever it starts with, as is that of a free-value option (an API token or a target id may
   begin with '-' and must not reach getopt; see dsd_cli_option_takes_free_value()). */
static const char* const k_skip_exact_next_nonnull[] = {
    "--iq-capture", "--iq-capture-format", "--iq-capture-max-mb", "--symbol-capture-format",
    "--iq-replay",  "--iq-replay-rate",    "--iq-info",
};

/* Options that take the next argument only when it does not start with '-': bootstrap's own (bootstrap.c), so
   "--config --print-config" loads the default config and prints it, and an IF recording's settings, none of which
   starts with '-' (args.c refuses each without its value), so "--if-channel -- --config x.ini" ends the options. */
static const char* const k_skip_exact_next_nonopt[] = {
    "--config", "--validate-config", "--iq-replay-freq", "--if-hz", "--if-spectrum", "--if-channel",
};

/* Of those, the ones that do without a value: each then reads its default path (bootstrap.c). */
static const char* const k_skip_exact_next_nonopt_optional[] = {
    "--config",
    "--validate-config",
};

static const char* const k_skip_prefix[] = {
    "--airspy-serial=",
    "--airspy-sample-rate=",
    "--airspy-gain-mode=",
    "--airspy-sensitivity-gain=",
    "--airspy-linearity-gain=",
    "--airspy-lna-gain=",
    "--airspy-mixer-gain=",
    "--airspy-vga-gain=",
    "--airspy-lna-agc=",
    "--airspy-mixer-agc=",
    "--airspy-bias-tee=",

    "--lrrp-extra-port=",
    "--dmr-udp-comp-port=",
    "--rtl-udp-control=",
    "--rtl-udp-control-bind=",
    "--api=",
    "--api-bind=",
    "--api-token=",
    "--api-token-file=",
    "--iq-capture=",
    "--iq-capture-format=",
    "--iq-capture-max-mb=",
    "--symbol-capture-format=",
    "--iq-replay=",
    "--iq-replay-rate=",
    "--iq-replay-freq=",
    "--if-hz=",
    "--if-spectrum=",
    "--if-channel=",
    "--iq-info=",
    "--tetra-net=",
    "--tetra-key=",
    "--dmr-baofeng-pc5=",
    "--dmr-csi-ee72=",
    "--dmr-hytera-ota-key=",
    "--dmr-vertex-ks-csv=",
    "--dmr-tg-key-csv=",
    "--dmr-chan-overrides=",
    "--p25-bandplan=",
    "--src-csv=",
    "--p25-bandplan-export=",
    "--dmr-force-algid=",
    "--m17-signature-public-key=",
    "--m17-scrambler-key=",
    "--m17-aes-key=",
    "--key-profile-ref=",
    "--trunk-scan=",
    "--trunk-scan-off=",
    "--trunk-scan-hold=",
    "--trunk-scan-dwell-ms=",
    "--trunk-scan-activity-hold-ms=",
    "--scan-voice-qualify-ms=",
    "--scan-voice-hold-ms=",
    "--scan-max-visit-ms=",
    "--scan-skip-silent-ms=",
    "--nfm-bandwidth-hz=",
    "--am-bandwidth-hz=",
    "--squelch=",
    "--squelch-analog-default=",
    "--tone-allow=",
    "--slot-allow=",
    "--slot-block=",
    "--dcc-allow=",
    "--dcc-block=",
    "--ran-allow=",
    "--ran-block=",
    "--nac-allow=",
    "--nac-block=",
    "--slot-name=",
    "--dcc-name=",
    "--ran-name=",
    "--nac-name=",
    "--tone-name=",
    "--tone-block=",
    "--frontend=",
    "--analog-record-max-gap-ms=",
    "--analog-record-preroll-ms=",
};

int
dsd_cli_option_takes_free_value(const char* arg) {
    /* Their value is a name, a secret or a path the user picks, documented as taken whatever it starts with: the
       structural check (dsd_cli_check_argv()) lets an option stand as their value (issue #1037), so nothing after
       it reads anew. The value pass then refuses a --key-profile-ref that is no reference (issue #1037 B4). */
    static const char* const k_free_value_options[] = {
        "--api-token",       "--api-token-file",     "--rdio-api-key",   "--profile",      "--key-profile-ref",
        "--trunk-scan-hold", "--dmr-chan-overrides", "--dmr-tg-key-csv", "--p25-bandplan", "--src-csv",
    };
    return arg != NULL
           && compact_matches_exact(arg, k_free_value_options,
                                    sizeof(k_free_value_options) / sizeof(k_free_value_options[0]));
}

dsd_cli_long_arity
dsd_cli_long_option_arity(const char* arg) {
    if (arg == NULL) {
        return DSD_CLI_LONG_UNKNOWN;
    }
    if (compact_matches_prefix(arg, k_skip_prefix, sizeof(k_skip_prefix) / sizeof(k_skip_prefix[0]))
        || compact_matches_exact(arg, k_skip_exact_no_arg,
                                 sizeof(k_skip_exact_no_arg) / sizeof(k_skip_exact_no_arg[0]))) {
        return DSD_CLI_LONG_ALONE;
    }
    if (compact_matches_exact(arg, k_skip_exact_next_nonopt,
                              sizeof(k_skip_exact_next_nonopt) / sizeof(k_skip_exact_next_nonopt[0]))) {
        return DSD_CLI_LONG_NEXT_NON_OPTION;
    }
    if (dsd_cli_option_takes_free_value(arg)
        || compact_matches_exact(arg, k_skip_exact_next_nonnull,
                                 sizeof(k_skip_exact_next_nonnull) / sizeof(k_skip_exact_next_nonnull[0]))
        || compact_matches_exact(arg, k_skip_exact_next_any,
                                 sizeof(k_skip_exact_next_any) / sizeof(k_skip_exact_next_any[0]))) {
        return DSD_CLI_LONG_NEXT;
    }
    return DSD_CLI_LONG_UNKNOWN;
}

int
dsd_cli_long_option_span(int argc, char** argv, int i) {
    if (argv == NULL || i < 0 || i >= argc) {
        return 0;
    }
    const dsd_cli_long_arity arity = dsd_cli_long_option_arity(argv[i]);
    if (arity == DSD_CLI_LONG_UNKNOWN) {
        return 0;
    }
    if ((arity == DSD_CLI_LONG_NEXT && compact_has_next_nonnull(i, argc, argv))
        || (arity == DSD_CLI_LONG_NEXT_NON_OPTION && compact_has_next_non_option(i, argc, argv))) {
        return 2;
    }
    return 1;
}

int
dsd_cli_long_option_value_optional(const char* arg) {
    return arg != NULL
           && compact_matches_exact(arg, k_skip_exact_next_nonopt_optional,
                                    sizeof(k_skip_exact_next_nonopt_optional)
                                        / sizeof(k_skip_exact_next_nonopt_optional[0]));
}

/* getopt's option string for the parser (args.c): a letter followed by ':' takes a value. */
static const char k_short_options[] =
    ":~yhaepPqs:t:v:z:i:o:d:c:g:n:w:B:C:R:f:m:x:A:S:M:G:D:L:V:U:YK:b:H:X:Q:WrlZTF@:!:01:2:345:6:7:_:89:Ek:I:J:O^Nj";

const char*
dsd_cli_short_options(void) {
    return k_short_options;
}

int
dsd_cli_short_option_takes_value(char letter) {
    if (letter == '\0' || letter == ':') {
        return 0;
    }
    const char* at = strchr(k_short_options, letter);
    return at != NULL && at[1] == ':';
}

static void
compact_reverse(char** argv, int from, int to) {
    for (--to; from < to; ++from, --to) {
        char* t = argv[from];
        argv[from] = argv[to];
        argv[to] = t;
    }
}

/* argv[from..mid) and argv[mid..to) swapped in place, each keeping its order. */
static void
compact_rotate(char** argv, int from, int mid, int to) {
    compact_reverse(argv, from, mid);
    compact_reverse(argv, mid, to);
    compact_reverse(argv, from, to);
}

/* How many elements the short cluster at argv[i] spans for getopt: 2 when its last letter takes a value it does not
   carry attached and an element follows, else 1. */
static int
compact_short_unit_span(int i, int w, char** argv) {
    for (const char* p = argv[i] + 1; *p != '\0'; p++) {
        if (dsd_cli_short_option_takes_value(*p)) {
            return (p[1] == '\0' && i + 1 < w) ? 2 : 1;
        }
    }
    return 1;
}

/* Whether the short cluster at @p i ends with a value letter that has no argument after it (`-J` last). */
static int
compact_short_unit_incomplete(int i, int w, char** argv) {
    for (const char* p = argv[i] + 1; *p != '\0'; p++) {
        if (dsd_cli_short_option_takes_value(*p)) {
            return p[1] == '\0' && i + 1 >= w;
        }
    }
    return 0;
}

/* The compacted argv[1..w) stably partitioned (issue #1037): every short option with its separate value first, in
   order, then getopt's `--` when one is reached as no value, then every operand in order. Every getopt (glibc,
   POSIXLY_CORRECT, MSVC, macOS, musl, bionic) then reads all options, and playback's files are the suffix. A last
   cluster missing its value stays where it is, after the operands, so it never takes one of them as its value. In
   place, allocation-free. */
static void
compact_partition_operands(int w, char** argv) {
    int out = 1;
    for (int i = 1; i < w;) {
        const char* a = argv[i];
        if (strcmp(a, "--") == 0) {
            compact_rotate(argv, out, i, i + 1);
            return;
        }
        if (a[0] == '-' && a[1] != '\0') {
            if (compact_short_unit_incomplete(i, w, argv)) {
                return;
            }
            const int span = compact_short_unit_span(i, w, argv);
            compact_rotate(argv, out, i, i + span);
            out += span;
            i += span;
            continue;
        }
        i++;
    }
}

int
dsd_cli_compact_args(int argc, char** argv) {
    if (argc <= 0 || argv == NULL) {
        return 0;
    }

    // Remove recognized long options so short-option getopt() sees remaining tokens.
    // Keep argv[0] as the program name and compact in place for downstream parsing phases.
    int w = 1;
    for (int i = 1, advance = 1; i < argc; i += advance) {
        advance = 1;
        if (compact_copy_terminator_tail_or_stop(i, argc, argv, &w)) {
            break;
        }
        const char* arg = argv[i];
        if (compact_matches_prefix(arg, k_skip_prefix, sizeof(k_skip_prefix) / sizeof(k_skip_prefix[0]))) {
            continue;
        }
        if (compact_matches_exact(arg, k_skip_exact_no_arg,
                                  sizeof(k_skip_exact_no_arg) / sizeof(k_skip_exact_no_arg[0]))) {
            continue;
        }
        if (compact_matches_exact(arg, k_skip_exact_next_nonopt,
                                  sizeof(k_skip_exact_next_nonopt) / sizeof(k_skip_exact_next_nonopt[0]))) {
            if (compact_has_next_non_option(i, argc, argv)) {
                advance = 2;
            }
            continue;
        }
        if (dsd_cli_option_takes_free_value(arg)
            || compact_matches_exact(arg, k_skip_exact_next_nonnull,
                                     sizeof(k_skip_exact_next_nonnull) / sizeof(k_skip_exact_next_nonnull[0]))) {
            if (compact_has_next_nonnull(i, argc, argv)) {
                advance = 2;
            }
            continue;
        }
        if (compact_matches_exact(arg, k_skip_exact_next_any,
                                  sizeof(k_skip_exact_next_any) / sizeof(k_skip_exact_next_any[0]))) {
            if (i + 1 < argc) {
                advance = 2;
            }
            continue;
        }
        argv[w++] = argv[i];
    }
    argv[w] = NULL;
    compact_partition_operands(w, argv);
    return w;
}
