// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * The structural check of a command line, run before bootstrap or the parser does anything (issue #1037): see
 * dsd_cli_check_argv() in <dsd-neo/runtime/cli.h>. It reads the argv once, left to right, as the two parser passes
 * read it: the long pre-scan while it lasts, getopt's view of the short clusters throughout.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>

#include <string.h>

#include "argv_internal.h"

/* What a `--word` is to the parser. */
typedef enum {
    ARGV_LONG_SUPPORTED = 0, /* the complete token is in the arity tables (a supported `=` form included) */
    ARGV_LONG_MALFORMED,     /* a known option with a value, given in a `--name=` form the parser does not take */
    ARGV_LONG_NO_VALUE,      /* a known switch given `=value` */
    ARGV_LONG_NONCANONICAL,  /* an `--airspy-` spelling the tables do not have (the pre-scan would still apply it) */
    ARGV_LONG_UNKNOWN,       /* no option the parser knows */
} argv_long_kind;

typedef struct {
    int argc;
    char** argv;
    int long_active;   /* the long pre-scan still reads options (until a `--` that is no long option's value) */
    int ended;         /* getopt reached its `--`: the rest are operands */
    int pending_short; /* argv index of a short cluster waiting for its value, 0 for none */
    char pending_letter;
    int playback;      /* argv index of the first -r read as an option (its cluster's), 0 for none */
    int first_operand; /* argv index of the first operand, 0 for none */
    dsd_cli_argv_check* out;
    dsd_cli_argv_visit_fn visit; /* the value pass (argv_values.c); NULL for the structural check alone */
    void* visit_ctx;
} argv_walk;

static int
argv_is_long_token(const char* a) {
    return a[0] == '-' && a[1] == '-' && a[2] != '\0';
}

static argv_long_kind
argv_classify_long(const char* token) {
    if (dsd_cli_long_option_arity(token) != DSD_CLI_LONG_UNKNOWN) {
        return ARGV_LONG_SUPPORTED;
    }
    const char* eq = strchr(token, '=');
    if (eq != NULL) {
        char base[64];
        const size_t n = (size_t)(eq - token);
        if (n < sizeof base) {
            DSD_MEMCPY(base, token, n);
            base[n] = '\0';
            const dsd_cli_long_arity arity = dsd_cli_long_option_arity(base);
            DSD_SECURE_ZERO(base, sizeof base); /* a mistyped option can hold a credential */
            if (arity == DSD_CLI_LONG_ALONE) {
                return ARGV_LONG_NO_VALUE;
            }
            if (arity != DSD_CLI_LONG_UNKNOWN) {
                return ARGV_LONG_MALFORMED;
            }
        }
    }
    return strncmp(token, "--airspy-", 9) == 0 ? ARGV_LONG_NONCANONICAL : ARGV_LONG_UNKNOWN;
}

static void
argv_set(argv_walk* w, dsd_cli_argv_status status, int index, const char* option, size_t option_len) {
    w->out->status = status;
    w->out->index = index;
    w->out->option[0] = '\0';
    if (option != NULL) {
        if (option_len >= sizeof w->out->option) {
            option_len = 0; /* no canonical name is that long: say the index alone */
        }
        DSD_MEMCPY(w->out->option, option, option_len);
        w->out->option[option_len] = '\0';
    }
}

static void
argv_set_short(argv_walk* w, dsd_cli_argv_status status, int index, char letter) {
    const char name[3] = {'-', letter, '\0'};
    argv_set(w, status, index, name, 2U);
}

/* Hand one value to the value pass, when one runs: @p option is its canonical name ("-J", "--frame-log"; NULL for an
   operand), @p owner its argv index, @p value_index the element holding the value. 0, or -1 when the pass refused it
   (the refusal is set). */
static int
argv_visit(argv_walk* w, const char* option, size_t option_len, int owner, int value_index, const char* value,
           int attached) {
    if (w->visit == NULL) {
        return 0;
    }
    dsd_cli_argv_occurrence occ;
    DSD_MEMSET(&occ, 0, sizeof occ);
    if (option != NULL) {
        if (option_len >= sizeof occ.option) {
            option_len = 0U;
        }
        DSD_MEMCPY(occ.option, option, option_len);
        occ.option[option_len] = '\0';
    }
    occ.owner_index = owner;
    occ.value_index = value_index;
    occ.value = value;
    occ.attached = attached;
    occ.operand = option == NULL;
    return w->visit(w->visit_ctx, &occ, w->out) == 0 ? 0 : -1;
}

static int
argv_visit_short(argv_walk* w, char letter, int owner, int value_index, const char* value, int attached) {
    const char name[3] = {'-', letter, '\0'};
    return argv_visit(w, name, 2U, owner, value_index, value, attached);
}

/* A `--word` at @p index that is no supported option, refused by what it is: the known base name for a malformed form,
   the index alone otherwise. */
static void
argv_refuse_long(argv_walk* w, int index, argv_long_kind kind) {
    const char* token = w->argv[index];
    const size_t base_len = strcspn(token, "=");
    if (kind == ARGV_LONG_MALFORMED) {
        argv_set(w, DSD_CLI_ARGV_MALFORMED, index, token, base_len);
    } else if (kind == ARGV_LONG_NO_VALUE) {
        argv_set(w, DSD_CLI_ARGV_TAKES_NO_VALUE, index, token, base_len);
    } else {
        argv_set(w, DSD_CLI_ARGV_UNKNOWN_LONG, index, NULL, 0U);
    }
}

/* The value of the short cluster waiting for one, at @p index. 0, or -1 with the refusal set. */
static int
argv_take_short_value(argv_walk* w, int index) {
    const char* v = w->argv[index];
    const int owner = w->pending_short;
    w->pending_short = 0;
    if (argv_visit_short(w, w->pending_letter, owner, index, v, 0) != 0) {
        return -1;
    }
    if (!w->long_active) {
        return 0;
    }
    if (strcmp(v, "--") == 0) {
        w->long_active = 0; /* the long pre-scan stops at a `--` that is no long option's value */
        return 0;
    }
    if (!argv_is_long_token(v)) {
        return 0;
    }
    const argv_long_kind kind = argv_classify_long(v);
    if (kind == ARGV_LONG_SUPPORTED) {
        argv_set_short(w, DSD_CLI_ARGV_COLLISION, owner, w->pending_letter);
        return -1;
    }
    if (kind != ARGV_LONG_UNKNOWN) {
        argv_refuse_long(w, index, kind);
        return -1;
    }
    return 0; /* an unknown `--word` is a value (`-J --my.log`) */
}

/* The value of a long option of DSD_CLI_LONG_NEXT arity at @p index: its span (2), or -1 with the refusal set. */
static int
argv_long_next_value(argv_walk* w, int index) {
    const char* opt = w->argv[index];
    const size_t opt_len = strlen(opt);
    if (index + 1 >= w->argc || w->argv[index + 1] == NULL) {
        argv_set(w, DSD_CLI_ARGV_MISSING_VALUE, index, opt, opt_len);
        return -1;
    }
    const char* v = w->argv[index + 1];
    if (v[0] == '\0' && strcmp(opt, "--profile") == 0) {
        argv_set(w, DSD_CLI_ARGV_EMPTY_PROFILE, index, opt, opt_len);
        return -1;
    }
    if (dsd_cli_option_takes_free_value(opt) || !argv_is_long_token(v)) {
        return argv_visit(w, opt, opt_len, index, index + 1, v, 0) != 0 ? -1 : 2;
    }
    const argv_long_kind kind = argv_classify_long(v);
    if (kind == ARGV_LONG_SUPPORTED) {
        argv_set(w, DSD_CLI_ARGV_COLLISION, index, opt, opt_len);
        return -1;
    }
    if (kind == ARGV_LONG_MALFORMED || kind == ARGV_LONG_NO_VALUE) {
        argv_refuse_long(w, index + 1, kind);
        return -1;
    }
    /* An unknown `--word`, an `--airspy-` one included, is the value: this option takes it before the Airspy setter
       could see it (`--frame-log --airspy-trace.log`). */
    return argv_visit(w, opt, opt_len, index, index + 1, v, 0) != 0 ? -1 : 2;
}

/* A `--word` at @p index while the long pre-scan reads options: how many arguments it spans, or -1 with the refusal
   set. */
static int
argv_long_option(argv_walk* w, int index) {
    const char* opt = w->argv[index];
    const dsd_cli_long_arity arity = dsd_cli_long_option_arity(opt);
    if (arity == DSD_CLI_LONG_UNKNOWN) {
        argv_refuse_long(w, index, argv_classify_long(opt));
        return -1;
    }
    if (arity == DSD_CLI_LONG_ALONE) {
        /* A supported `--name=value` form: its value is what follows the first '='. */
        const char* eq = strchr(opt, '=');
        if (eq != NULL && argv_visit(w, opt, (size_t)(eq - opt), index, index, eq + 1, 1) != 0) {
            return -1;
        }
        return 1;
    }
    if (arity == DSD_CLI_LONG_NEXT) {
        return argv_long_next_value(w, index);
    }
    /* DSD_CLI_LONG_NEXT_NON_OPTION: the value is the next argument unless it starts with '-'. */
    if (index + 1 < w->argc && w->argv[index + 1] != NULL && w->argv[index + 1][0] != '-') {
        return argv_visit(w, opt, strlen(opt), index, index + 1, w->argv[index + 1], 0) != 0 ? -1 : 2;
    }
    if (dsd_cli_long_option_value_optional(opt)) {
        /* Given alone (a bare --config): visited with no value, so a check that asks whether it is there sees it. */
        return argv_visit(w, opt, strlen(opt), index, index, NULL, 0) != 0 ? -1 : 1;
    }
    argv_set(w, DSD_CLI_ARGV_MISSING_VALUE, index, opt, strlen(opt));
    return -1;
}

/* A short cluster at @p index, as getopt reads it. 0, or -1 with the refusal set. */
static int
argv_short_cluster(argv_walk* w, int index) {
    const char* known = dsd_cli_short_options();
    for (const char* p = w->argv[index] + 1; *p != '\0'; p++) {
        const char c = *p;
        if (c == ':' || strchr(known, c) == NULL) {
            if (c > ' ' && c < 0x7F) {
                argv_set_short(w, DSD_CLI_ARGV_UNKNOWN_SHORT, index, c);
            } else {
                /* A control byte or one byte of a UTF-8 character: named by its position, never copied. */
                argv_set(w, DSD_CLI_ARGV_UNKNOWN_SHORT, index, NULL, 0U);
            }
            return -1;
        }
        if (c == 'r' && !w->playback) {
            w->playback = index;
        }
        if (dsd_cli_short_option_takes_value(c)) {
            if (p[1] == '\0') {
                w->pending_short = index;
                w->pending_letter = c;
                return 0; /* the next argument is its value */
            }
            return argv_visit_short(w, c, index, index, p + 1, 1); /* the rest of the cluster is its value */
        }
    }
    return 0;
}

/* One argument at @p index: how many it spans, or -1 with the refusal set. */
static int
argv_step(argv_walk* w, int index) {
    const char* a = w->argv[index];
    if (w->ended) {
        w->first_operand = w->first_operand ? w->first_operand : index;
        return argv_visit(w, NULL, 0U, index, index, a, 0) != 0 ? -1 : 1;
    }
    if (w->pending_short) {
        return argv_take_short_value(w, index) < 0 ? -1 : 1;
    }
    if (strcmp(a, "--") == 0) {
        w->long_active = 0;
        w->ended = 1;
        return 1;
    }
    if (argv_is_long_token(a)) {
        if (!w->long_active) {
            argv_set(w, DSD_CLI_ARGV_UNKNOWN_LONG, index, NULL, 0U); /* getopt reads no long option */
            return -1;
        }
        return argv_long_option(w, index);
    }
    if (a[0] == '-' && a[1] != '\0') {
        return argv_short_cluster(w, index) < 0 ? -1 : 1;
    }
    w->first_operand = w->first_operand ? w->first_operand : index;
    return argv_visit(w, NULL, 0U, index, index, a, 0) != 0 ? -1 : 1;
}

dsd_cli_argv_status
dsd_cli_argv_walk(int argc, char** argv, dsd_cli_argv_check* out, dsd_cli_argv_visit_fn visit, void* visit_ctx) {
    dsd_cli_argv_check scratch;
    argv_walk w;
    DSD_MEMSET(&w, 0, sizeof w);
    w.argc = argc;
    w.argv = argv;
    w.long_active = 1;
    w.visit = visit;
    w.visit_ctx = visit_ctx;
    w.out = out != NULL ? out : &scratch;
    w.out->status = DSD_CLI_ARGV_OK;
    w.out->index = 0;
    w.out->detail = 0;
    w.out->option[0] = '\0';
    w.out->quote_edge = DSD_CLI_QUOTE_NONE;
    if (argv == NULL) {
        return DSD_CLI_ARGV_OK;
    }
    /* The first refusal in argument order is the one reported, and the walk stops there. A stray word is reported only
       when nothing else is wrong: whether it is one depends on a -r anywhere, which only a sound line can tell. */
    for (int i = 1; i < argc && argv[i] != NULL;) {
        const int span = argv_step(&w, i);
        if (span < 0) {
            return w.out->status;
        }
        i += span;
    }
    if (w.pending_short) {
        argv_set_short(&w, DSD_CLI_ARGV_MISSING_VALUE, w.pending_short, w.pending_letter);
    } else if (w.first_operand && !w.playback) {
        argv_set(&w, DSD_CLI_ARGV_OPERAND, w.first_operand, NULL, 0U);
    } else if (w.playback && !w.first_operand) {
        argv_set(&w, DSD_CLI_ARGV_NO_PLAYBACK_FILE, w.playback, "-r", 2U);
    }
    return w.out->status;
}

dsd_cli_argv_status
dsd_cli_check_argv(int argc, char** argv, dsd_cli_argv_check* out) {
    return dsd_cli_argv_walk(argc, argv, out, NULL, NULL);
}

/* What a long option needs, in the words the parser has always used for it given without its value (they are checked
   here first now, issue #1037); every other option "requires a value". */
static const struct {
    const char* option;
    const char* what;
} k_missing_value_words[] = {
    {"--squelch", "a setting: off, a level in dB, auto[+N] or noise[+N]"},
    {"--squelch-analog-default", "a setting: auto[+N] or noise[+N]"},
    {"--tone-allow", "a '/'-separated list of CTCSS tones and DCS codes (e.g. 67.0/100.0/D023N)"},
    {"--tone-block", "a '/'-separated list of CTCSS tones and DCS codes (e.g. 67.0/100.0/D023N)"},
    {"--trunk-scan", "a target CSV path"},
    {"--trunk-scan-off", "a target CSV path"},
    {"--trunk-scan-hold", "a target id"},
    {"--lrrp-extra-port", "a port value"},
    {"--dmr-udp-comp-port", "an <index>=<port> value"},
    {"--rtl-udp-control", "a port value"},
    {"--rtl-udp-control-bind", "a numeric IPv4 address"},
    {"--api", "a port value"},
    {"--api-bind", "a numeric IPv4 address"},
    {"--api-token-file", "a path"},
    {"--iq-capture", "a path value"},
    {"--iq-capture-max-mb", "a decimal value"},
    {"--iq-replay", "a path value"},
    {"--iq-info", "a path value"},
    {"--tetra-key", "a key (see -h)"},
    {"--trunk-scan-dwell-ms", "a millisecond value"},
    {"--trunk-scan-activity-hold-ms", "a millisecond value"},
    {"--scan-skip-silent-ms", "a millisecond value"},
    {"--scan-voice-qualify-ms", "a millisecond value"},
    {"--scan-voice-hold-ms", "a millisecond value"},
    {"--scan-max-visit-ms", "a millisecond value"},
    {"--analog-record-max-gap-ms", "a millisecond value"},
    {"--analog-record-preroll-ms", "a millisecond value"},
    {"--dmr-baofeng-pc5", "a hex key value"},
    {"--dmr-csi-ee72", "a hex key value"},
    {"--dmr-hytera-ota-key", "a hex key value"},
    {"--dmr-vertex-ks-csv", "a CSV path"},
    {"--dmr-tg-key-csv", "a CSV path"},
    {"--dmr-chan-overrides", "a CSV path"},
    {"--p25-bandplan", "a CSV path"},
    {"--p25-bandplan-export", "an output CSV path"},
    {"--src-csv", "a CSV path"},
    {"--dmr-force-algid", "a hex ALGID value"},
    {"--m17-signature-public-key", "a 64-byte hex P-256 public key"},
    {"--frontend", "a value (none|terminal|gui|native)"},
    {"--iq-capture-format", "a value (cu8|cf32|auto)"},
    {"--symbol-capture-format", "a value (soft|legacy)"},
    {"--iq-replay-rate", "a value (fast|realtime)"},
    {"--tetra-net", "mcc,mnc,colour (for example 262,1001,0x19)"},
    /* worded with their own verb: "expects" */
    {"--m17-aes-key", "expects a nonzero 32/48/64-digit hex key"},
    {"--m17-scrambler-key", "expects a nonzero 2/4/6-digit hex seed"},
};

static void
argv_format_missing_long(const char* option, char* out, size_t out_size) {
    if (strcmp(option, "--nfm-bandwidth-hz") == 0 || strcmp(option, "--am-bandwidth-hz") == 0) {
        const int kind = option[2] == 'n' ? DSD_ANALOG_DEMOD_FM : DSD_ANALOG_DEMOD_AM;
        DSD_SNPRINTF(out, out_size, "%s requires a width in Hz (%d to %d)", option, dsd_analog_width_min_hz(kind),
                     dsd_analog_width_max_hz(kind));
        return;
    }
    for (size_t i = 0; i < sizeof k_missing_value_words / sizeof k_missing_value_words[0]; i++) {
        if (strcmp(option, k_missing_value_words[i].option) == 0) {
            const char* what = k_missing_value_words[i].what;
            const char* verb = strncmp(what, "expects ", 8) == 0 ? "" : "requires ";
            DSD_SNPRINTF(out, out_size, "%s %s%s", option, verb, what);
            return;
        }
    }
    DSD_SNPRINTF(out, out_size, "%s requires a value", option);
}

/* What an empty value of these options has always been refused with, in the parser's own words. */
static const struct {
    const char* option;
    const char* says;
} k_empty_value_words[] = {
    {"-m", "-m takes one of a, c, g, q, 2, 3 or 4; see dsd-neo -h"},
    {"-x", "-x takes one of x, r, d or z; see dsd-neo -h"},
    {"-M", "-M takes M17:CAN:SRC:DST[:INPUT_RATE[:VOX]]"},
};

/* An empty value: an -r file by its position, a long option in the words it is missing its value with. */
static void
argv_format_empty_value(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    for (size_t k = 0; k < sizeof k_empty_value_words / sizeof k_empty_value_words[0]; k++) {
        if (strcmp(chk->option, k_empty_value_words[k].option) == 0) {
            DSD_SNPRINTF(out, out_size, "%s", k_empty_value_words[k].says);
            return;
        }
    }
    if (chk->option[0] == '\0') {
        DSD_SNPRINTF(out, out_size, "argument %d is an empty file name", chk->index);
    } else if (strcmp(chk->option, "--config") == 0 || strcmp(chk->option, "--validate-config") == 0) {
        DSD_SNPRINTF(out, out_size, "%s was given an empty path; give it alone for the default config", chk->option);
    } else if (chk->option[1] == '-') {
        argv_format_missing_long(chk->option, out, out_size);
    } else {
        DSD_SNPRINTF(out, out_size, "Option %s requires a non-empty argument", chk->option);
    }
}

/* A file or folder value starting with '-' (issue #1037): never echoed, the way to write it said. */
static void
argv_format_dash_path(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    if (chk->option[0] == '\0') {
        DSD_SNPRINTF(out, out_size, "argument %d: a file name starting with '-' is written as ./<name> for -r",
                     chk->index);
    } else if (strcmp(chk->option, "-i") == 0) {
        DSD_SNPRINTF(
            out, out_size, "%s",
            "-i: a value starting with '-' is no input; '-' alone is stdin, and a file is written as ./<name>");
    } else {
        DSD_SNPRINTF(out, out_size, "%s: a file or folder name starting with '-' is written as ./<name>", chk->option);
    }
}

static void
argv_format_bad_output(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    if (chk->detail == (int)DSD_OUTPUT_SPEC_TOO_LONG) {
        DSD_SNPRINTF(out, out_size, "%s value is too long", chk->option);
        return;
    }
    DSD_SNPRINTF(out, out_size, "%s: %s", chk->option, dsd_output_spec_refusal((dsd_output_spec_status)chk->detail));
}

/* A value refusal (dsd_cli_check_values()); 0 when @p chk is none. */
static int
argv_format_value_refusal(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    switch (chk->status) {
        case DSD_CLI_ARGV_EMPTY_VALUE: argv_format_empty_value(chk, out, out_size); return 1;
        case DSD_CLI_ARGV_DASH_PATH: argv_format_dash_path(chk, out, out_size); return 1;
        case DSD_CLI_ARGV_CONTROL_BYTE:
            if (chk->option[0] == '\0') {
                DSD_SNPRINTF(out, out_size, "argument %d holds a control character", chk->index);
            } else {
                DSD_SNPRINTF(out, out_size, "%s: the value holds a control character", chk->option);
            }
            return 1;
        case DSD_CLI_ARGV_TOO_LONG: dsd_cli_format_too_long(chk, out, out_size); return 1;
        case DSD_CLI_ARGV_BAD_OUTPUT: argv_format_bad_output(chk, out, out_size); return 1;
        case DSD_CLI_ARGV_BAD_IDENTITY:
            DSD_SNPRINTF(out, out_size, "%s",
                         "-X expects exactly 11 hex chars (WACN[5]+SYSID[3]+NAC[3]), e.g., BEE00ABC123");
            return 1;
        case DSD_CLI_ARGV_BAD_NUMBER: dsd_cli_format_bad_number(chk, out, out_size); return 1;
        case DSD_CLI_ARGV_BAD_KEY: dsd_cli_format_bad_key(chk, out, out_size); return 1;
        case DSD_CLI_ARGV_BAD_REFERENCE: dsd_cli_format_bad_reference(chk, out, out_size); return 1;
        case DSD_CLI_ARGV_WINDOW_NOT_ALONE:
            DSD_SNPRINTF(out, out_size, "%s", "--frontend gui opens the desktop window and takes no other options");
            return 1;
        case DSD_CLI_ARGV_CALC_UNPAIRED:
            if (chk->index > 0) {
                DSD_SNPRINTF(out, out_size, "%s (argument %d): needs --calc-lcn on the same command line", chk->option,
                             chk->index);
            } else {
                DSD_SNPRINTF(out, out_size, "%s: needs --calc-lcn on the same command line", chk->option);
            }
            return 1;
        default: return 0;
    }
}

/* A refusal dsd_cli_format_argv_refusal() does not word itself: a word where the structure wants none (by its
   position, never its text), -r with nothing to play, or a value refusal. */
static void
argv_format_other_refusal(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    if (chk->status == DSD_CLI_ARGV_NO_PLAYBACK_FILE) {
        DSD_SNPRINTF(out, out_size, "%s", "-r needs at least one MBE file to play");
    } else if (chk->status == DSD_CLI_ARGV_OPERAND) {
        DSD_SNPRINTF(out, out_size, "argument %d is an unexpected file name; use -r for MBE playback", chk->index);
    } else if (chk->status == DSD_CLI_ARGV_BAD_PROFILE_NAME || chk->status == DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG
               || chk->status == DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG
               || chk->status == DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG) {
        dsd_cli_format_profile_refusal(chk, out, out_size); /* issue #1043 */
    } else {
        (void)argv_format_value_refusal(chk, out, out_size);
    }
}

/* An unknown short option: by its letter, or by its position when it is no printable ASCII letter. */
static void
argv_format_unknown_short(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    if (chk->option[0] == '\0') {
        DSD_SNPRINTF(out, out_size, "Unrecognized option (argument %d)", chk->index);
    } else {
        DSD_SNPRINTF(out, out_size, "Unrecognized option '%s'", chk->option);
    }
}

int
dsd_cli_format_argv_refusal(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        return 0;
    }
    out[0] = '\0';
    if (chk == NULL) {
        return 0;
    }
    const int short_opt = chk->option[0] == '-' && chk->option[1] != '-';
    switch (chk->status) {
        case DSD_CLI_ARGV_MISSING_VALUE:
            if (short_opt) {
                DSD_SNPRINTF(out, out_size, "Option %s requires an argument", chk->option);
                return 1;
            }
            argv_format_missing_long(chk->option, out, out_size);
            return 0;
        case DSD_CLI_ARGV_EMPTY_PROFILE:
            DSD_SNPRINTF(out, out_size, "%s requires a profile name", chk->option);
            return 0;
        case DSD_CLI_ARGV_COLLISION:
            DSD_SNPRINTF(out, out_size, "%s needs a value, but an option follows it", chk->option);
            return 0;
        case DSD_CLI_ARGV_MALFORMED:
            DSD_SNPRINTF(out, out_size, "%s takes its value as the next argument, not after '='", chk->option);
            return 0;
        case DSD_CLI_ARGV_TAKES_NO_VALUE: DSD_SNPRINTF(out, out_size, "%s takes no value", chk->option); return 0;
        case DSD_CLI_ARGV_UNKNOWN_LONG:
            DSD_SNPRINTF(out, out_size, "Unrecognized option (argument %d)", chk->index);
            return 1;
        case DSD_CLI_ARGV_UNKNOWN_SHORT: argv_format_unknown_short(chk, out, out_size); return 1;
        case DSD_CLI_ARGV_OK: return 0;
        default: argv_format_other_refusal(chk, out, out_size); return 0;
    }
}

int
dsd_cli_quote_edge(const char* value) {
    if (value == NULL || value[0] == '\0') {
        return DSD_CLI_QUOTE_NONE;
    }
    if (value[0] == '\'' || value[0] == '"') {
        return DSD_CLI_QUOTE_LEADING;
    }
    const char last = value[strlen(value) - 1U];
    return (last == '\'' || last == '"') ? DSD_CLI_QUOTE_TRAILING : DSD_CLI_QUOTE_NONE;
}

/* What the note says after naming the argument or option (issue #1138). */
static const char*
quote_note_text(int edge) {
    return edge == DSD_CLI_QUOTE_LEADING
               ? "begins with a quote mark that reached dsd-neo as text; in Windows cmd, put a value that holds "
                 "spaces in double quotes, or write a hex key as one unbroken run of digits"
               : "ends with a quote mark that reached dsd-neo as text; in Windows cmd, put a value that holds "
                 "spaces in double quotes, or write a hex key as one unbroken run of digits";
}

int
dsd_cli_format_quote_note(int argc, char** argv, const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        return 0;
    }
    out[0] = '\0';
    if (chk == NULL) {
        return 0;
    }
    if (chk->status == DSD_CLI_ARGV_BAD_KEY && chk->quote_edge != DSD_CLI_QUOTE_NONE && chk->option[0] != '\0') {
        DSD_SNPRINTF(out, out_size, "%s: the value %s", chk->option, quote_note_text(chk->quote_edge));
        return 1;
    }
    if (chk->status != DSD_CLI_ARGV_OPERAND || argv == NULL) {
        return 0;
    }
    for (int i = 1; i < argc && argv[i] != NULL; i++) {
        const int edge = dsd_cli_quote_edge(argv[i]);
        if (edge != DSD_CLI_QUOTE_NONE) {
            DSD_SNPRINTF(out, out_size, "argument %d %s", i, quote_note_text(edge));
            return 1;
        }
    }
    return 0;
}

void
dsd_cli_note_quoted_value(const char* option, const char* value) {
    const int edge = dsd_cli_quote_edge(value);
    if (option != NULL && edge != DSD_CLI_QUOTE_NONE) {
        LOG_ERROR("%s: the value %s\n", option, quote_note_text(edge));
    }
}

int
dsd_cli_refuse_malformed_argv(int argc, char** argv, int* out_exit_rc) {
    dsd_cli_argv_check chk;
    if (dsd_cli_check_argv(argc, argv, &chk) == DSD_CLI_ARGV_OK
        && dsd_cli_check_values(argc, argv, &chk) == DSD_CLI_ARGV_OK) {
        return 0;
    }
    char msg[256];
    const int usage = dsd_cli_format_argv_refusal(&chk, msg, sizeof msg);
    LOG_ERROR("%s\n", msg);
    if (dsd_cli_format_quote_note(argc, argv, &chk, msg, sizeof msg)) {
        LOG_ERROR("%s\n", msg);
    }
    if (usage) {
        dsd_cli_usage();
    }
    if (out_exit_rc != NULL) {
        *out_exit_rc = 1;
    }
    return 1;
}
