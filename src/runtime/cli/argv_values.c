// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * The value pass of a command line (issue #1037 part 2): see dsd_cli_check_values() in <dsd-neo/runtime/cli.h>. It
 * runs after the structural check, over the same walk (argv_check.c), and refuses what the argv alone shows to be
 * wrong before bootstrap loads a config, prints a notice, opens a file or runs a one-shot.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/crypto/vendor_key_grammar.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/c_numeric.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/cli.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/key_profile_ref.h>

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "argv_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/iq_types.h"

#define OPTS_FIELD_SIZE(field) sizeof(((dsd_opts*)0)->field)
/* A config path a start keeps whole (the autosave's), its NUL included. */
#define OPTS_CONFIG_PATH_SIZE  sizeof(((dsd_state*)0)->config_autosave_path)

/* How an over-long value of an option is said: in the words the parser has always used for it. */
enum {
    VALUE_LONG_NONE = 0,   /* no raw limit here: the option resolves or derives its path where it is applied */
    VALUE_LONG_PATH,       /* "<opt> path is too long" */
    VALUE_LONG_VALUE,      /* "<opt> value is too long" */
    VALUE_LONG_FOLDER,     /* "<opt>: the folder path is longer than N bytes" */
    VALUE_LONG_INVALID,    /* "Invalid <opt> value" */
    VALUE_LONG_DEVICE,     /* "<opt>: the device name after pulse: is longer than N bytes" */
    VALUE_LONG_IQ_REPLAY,  /* "--iq-replay path is too long" (its iqreplay: spec must fit -i's value) */
    VALUE_LONG_CONFIG,     /* "Config path is too long (at most N bytes)" (the autosave keeps the path as given) */
    VALUE_LONG_IQ_CAPTURE, /* "Invalid --iq-capture path: <why>" (its data and sidecar names must fit) */
    VALUE_LONG_OPERAND,    /* "argument N: the file name is longer than N bytes" (a file -r plays) */
    VALUE_LONG_M17,        /* "-M value is longer than N bytes" */
    VALUE_LONG_TARGET_ID,  /* "<opt> target id is too long" */
    VALUE_LONG_TOKEN,      /* "<opt> must be 1 to N bytes" */
};

/* Values other than paths whose size the parser checks against what holds them, each in its own words: checked here
   so no option the parser reads before them (an output it opens, -h) runs first. */
static const struct {
    const char* option;
    size_t capacity;
    int too_long;
} k_sized_options[] = {
    {"-M", sizeof(((dsd_state*)0)->m17dat), VALUE_LONG_M17},
    {"--trunk-scan-hold", OPTS_FIELD_SIZE(trunk_scan_hold_id), VALUE_LONG_TARGET_ID},
    {"--rdio-api-url", OPTS_FIELD_SIZE(rdio_api_url), VALUE_LONG_VALUE},
    {"--api-token", OPTS_FIELD_SIZE(api_token), VALUE_LONG_TOKEN},
};

/* Every option whose value names a file or folder (issue #1037: such a value never starts with '-', so a swallowed
   option, an attached key or an `--api-token=` token can never become a file name that is printed or saved), with
   what it holds. */
static const struct {
    const char* option;
    size_t capacity; /* the bytes the option's value is kept in, its NUL included; 0 for no raw limit */
    int too_long;    /* VALUE_LONG_* */
} k_path_options[] = {
    {"-J", OPTS_FIELD_SIZE(event_out_file), VALUE_LONG_PATH},
    {"-L", OPTS_FIELD_SIZE(lrrp_out_file), VALUE_LONG_PATH},
    {"-c", OPTS_FIELD_SIZE(symbol_out_file), VALUE_LONG_PATH},
    {"-w", OPTS_FIELD_SIZE(wav_out_file), VALUE_LONG_PATH},
    {"-6", OPTS_FIELD_SIZE(wav_out_file_raw), VALUE_LONG_PATH},
    {"-7", OPTS_FIELD_SIZE(wav_out_dir), VALUE_LONG_FOLDER},
    {"-d", OPTS_FIELD_SIZE(mbe_out_dir), VALUE_LONG_FOLDER},
    {"-Q", 1024U, VALUE_LONG_PATH}, /* args.c's dsp_filename */
    {"-C", OPTS_FIELD_SIZE(chan_in_file), VALUE_LONG_PATH},
    {"-G", OPTS_FIELD_SIZE(group_in_file), VALUE_LONG_PATH},
    {"-K", OPTS_FIELD_SIZE(key_in_file), VALUE_LONG_PATH},
    {"-k", OPTS_FIELD_SIZE(key_in_file), VALUE_LONG_PATH},
    {"--frame-log", OPTS_FIELD_SIZE(frame_log_file), VALUE_LONG_PATH},
    {"--p25-sm-log", OPTS_FIELD_SIZE(p25_sm_log_file), VALUE_LONG_PATH},
    {"--wav-journal", OPTS_FIELD_SIZE(wav_journal_file), VALUE_LONG_PATH},
    {"--p25-bandplan-export", OPTS_FIELD_SIZE(p25_bandplan_export_file), VALUE_LONG_INVALID},
    {"--trunk-scan", OPTS_FIELD_SIZE(trunk_scan_lists[0].path), VALUE_LONG_PATH},
    {"--trunk-scan-off", OPTS_FIELD_SIZE(trunk_scan_lists[0].path), VALUE_LONG_PATH},
    {"--dmr-chan-overrides", OPTS_FIELD_SIZE(dmr_chan_overrides_file), VALUE_LONG_PATH},
    {"--dmr-vertex-ks-csv", 0U, VALUE_LONG_NONE},
    {"--dmr-tg-key-csv", 0U, VALUE_LONG_NONE},
    {"--p25-bandplan", 0U, VALUE_LONG_NONE},
    {"--src-csv", 0U, VALUE_LONG_NONE},
    {"--api-token-file", 0U, VALUE_LONG_NONE},
    {"--calc-lcn", 0U, VALUE_LONG_NONE},
    {"--iq-capture", 0U, VALUE_LONG_IQ_CAPTURE},
    {"--iq-info", 2048U, VALUE_LONG_PATH}, /* a .json metadata path is read whole into 2048 bytes */
    {"--iq-replay", 0U, VALUE_LONG_IQ_REPLAY},
    /* Their value is a config file; one starting with '-' is never their value (the structural check), and an empty
       one is refused here (a bare --config reads the default path). */
    {"--config", sizeof(((dsd_state*)0)->config_autosave_path), VALUE_LONG_CONFIG}, /* the autosave keeps it */
    {"--validate-config", 0U, VALUE_LONG_NONE}, /* its length counts once expanded, where bootstrap resolves it */
};

/* How a numeric option's value is read and what holds it. */
enum {
    NUMBER_REAL = 0, /* a double */
    NUMBER_FLOAT,    /* a double that narrows to a float setting: past FLT_MAX it would be infinite */
    NUMBER_WHOLE,    /* strtol, base 10 */
    NUMBER_FREQ,     /* a frequency: below 100000 it is MHz; checked in Hz, before rounding */
};

/* Every numeric option the value pass checks, each occurrence where it stands (issue #1037 part 2): what it takes and
   the words a refusal says it in. The parser reads them with the same rule (dsd_cli_parse_number_value()) and applies
   each where it always has: the P25 options and the SNR at each pre-scan occurrence, --input-level-warn-db and the
   calculator settings at their last, -s/-B/-t as getopt reaches each one. */
static const struct {
    const char* option;
    int kind;
    double min;
    double max;
    const char* takes;
} k_number_options[] = {
    {"-t", NUMBER_FLOAT, 0.0, FLT_MAX, "a number of seconds, 0 or more"},
    {"-s", NUMBER_WHOLE, 8000.0, 192000.0, "a whole number from 8000 to 192000 Hz"},
    /* -B keeps no upper bound of its own (-B 48000 is a use); a negative one still means 0, past int is refused */
    {"-B", NUMBER_WHOLE, (double)INT_MIN, (double)INT_MAX, "a whole number of Hz"},
    {"--p25-vc-grace", NUMBER_REAL, 0.0, 10.0, "a number from 0 to 10 seconds"},
    {"--p25-mac-hold", NUMBER_REAL, 0.0, 10.0, "a number from 0 to 10 seconds"},
    {"--p25-cc-grace", NUMBER_REAL, 0.0, 30.0, "a number from 0 to 30 seconds"},
    {"--p25-grant-voice-timeout", NUMBER_REAL, 0.0, 120.0, "a number from 0 to 120 seconds"},
    {"--p25-p1-err-hold-pct", NUMBER_REAL, 0.0, 100.0, "a number from 0 to 100 percent"},
    {"--p25-p1-err-hold-sec", NUMBER_REAL, 0.0, 120.0, "a number from 0 to 120 seconds"},
    {"--p25-min-follow-dwell", NUMBER_REAL, 0.0, 120.0, "a number from 0 to 120 seconds"},
    {"--p25-force-release-extra", NUMBER_REAL, 0.0, 120.0, "a number from 0 to 120 seconds"},
    {"--p25-force-release-margin", NUMBER_REAL, 0.0, 120.0, "a number from 0 to 120 seconds"},
    {"--input-level-warn-db", NUMBER_REAL, -200.0, 0.0, "a number from -200 to 0 dBFS"},
    {"--auto-ppm-snr", NUMBER_REAL, 0.0, 60.0, "a number from 0 to 60 dB"},
    {"--calc-step", NUMBER_WHOLE, 1.0, 1000000000.0, "a whole number from 1 to 1000000000 Hz"},
    {"--calc-cc-lcn", NUMBER_WHOLE, 1.0, 4094.0, "a whole number from 1 to 4094"},
    {"--calc-start-lcn", NUMBER_WHOLE, 1.0, 4094.0, "a whole number from 1 to 4094"},
    {"--calc-cc-freq", NUMBER_FREQ, 0.5, (double)DSD_TRUNK_FREQ_MAX_HZ,
     "a frequency in Hz, or in MHz below 100000, up to 2147483647 Hz"},
};

static int
number_row(const char* option) {
    for (size_t k = 0; k < sizeof k_number_options / sizeof k_number_options[0]; k++) {
        if (strcmp(option, k_number_options[k].option) == 0) {
            return (int)k;
        }
    }
    return -1;
}

int
dsd_cli_is_number_option(const char* option) {
    return option != NULL && number_row(option) >= 0;
}

/* A whole number as strtol base 10 reads it, inside [min, max]. */
static int
number_parse_whole(const char* text, double min, double max, double* out) {
    errno = 0;
    char* end = NULL;
    const long v = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || (double)v < min || (double)v > max) {
        return 0;
    }
    *out = (double)v;
    return 1;
}

/* A real number as strtod reads it: finite, zero or normal. This file keeps IEEE semantics (src/runtime/CMakeLists.txt),
   so the checks hold in fast-math builds. */
static int
number_parse_real(const char* text, double* out) {
    errno = 0;
    char* end = NULL;
    const double v = dsd_strtod_c(text, &end); /* the "C" locale's '.', whatever LC_NUMERIC the host set */
    if (errno != 0 || end == text || *end != '\0') {
        return 0;
    }
    /* Finite, and zero or normal: a subnormal (0x1p-1074) would be written to the session as text strtod refuses with
       ERANGE. Told by the bits, never by a comparison, which denormals-are-zero changes. Once it is normal, the range
       comparisons below are exact in any mode. */
    const dsd_double_kind kind = dsd_double_kind_of(v, NULL);
    if (kind != DSD_DOUBLE_ZERO && kind != DSD_DOUBLE_NORMAL) {
        return 0;
    }
    *out = v;
    return 1;
}

int
dsd_cli_parse_number_value(const char* option, const char* text, double* out) {
    const int row = option != NULL ? number_row(option) : -1;
    if (row < 0 || text == NULL || text[0] == '\0' || out == NULL) {
        return 0;
    }
    const double min = k_number_options[row].min;
    const double max = k_number_options[row].max;
    if (k_number_options[row].kind == NUMBER_WHOLE) {
        return number_parse_whole(text, min, max, out);
    }
    double v = 0.0;
    if (!number_parse_real(text, &v)) {
        return 0;
    }
    const double checked = (k_number_options[row].kind == NUMBER_FREQ && v < 1e5) ? v * 1000000.0 : v;
    if (!(checked >= min && checked <= max)) {
        return 0;
    }
    *out = v;
    return 1;
}

void
dsd_cli_format_bad_number(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    const int row = number_row(chk->option);
    const char* takes = row >= 0 ? k_number_options[row].takes : "a number it takes";
    if (chk->index > 0) {
        DSD_SNPRINTF(out, out_size, "%s (argument %d): must be %s", chk->option, chk->index, takes);
    } else {
        DSD_SNPRINTF(out, out_size, "%s: must be %s", chk->option, takes);
    }
}

int
dsd_cli_value_is_printable(const char* value) {
    if (value == NULL || value[0] == '-') {
        return 0;
    }
    for (const unsigned char* p = (const unsigned char*)value; *p != '\0'; p++) {
        if (*p < 0x20U || *p > 0x7EU) {
            return 0;
        }
    }
    return 1;
}

/* The DMR vendor key options (issue #1037 B1), each read by its loader with the grammar of its kind. */
static const struct {
    const char* option;
    dsd_vendor_key_kind kind;
} k_key_options[] = {
    {"-5", DSD_VENDOR_KEY_TYT_EP},  {"-!", DSD_VENDOR_KEY_TYT_AP},     {"-@", DSD_VENDOR_KEY_RETEVIS_AP},
    {"-9", DSD_VENDOR_KEY_KENWOOD}, {"-A", DSD_VENDOR_KEY_ANYTONE_BP}, {"-2", DSD_VENDOR_KEY_TYT_BP},
    {"-S", DSD_VENDOR_KEY_STATIC},
};

/* The row of @p option in k_key_options, or -1. */
static int
key_row(const char* option) {
    for (size_t k = 0; k < sizeof k_key_options / sizeof k_key_options[0]; k++) {
        if (strcmp(option, k_key_options[k].option) == 0) {
            return (int)k;
        }
    }
    return -1;
}

void
dsd_cli_format_bad_key(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    const int row = key_row(chk->option);
    const dsd_vendor_key_kind kind = row >= 0 ? k_key_options[row].kind : DSD_VENDOR_KEY_KIND_COUNT;
    const char* phrase = dsd_vendor_key_grammar_phrase(kind);
    char where[64];
    if (chk->index > 0) {
        DSD_SNPRINTF(where, sizeof where, "%s (argument %d)", chk->option, chk->index);
    } else {
        DSD_SNPRINTF(where, sizeof where, "%s", chk->option);
    }
    /* -S says which part of the spec is wrong, in the parser's own fixed words; never the value */
    if (kind == DSD_VENDOR_KEY_STATIC && chk->detail != (int)DSD_STATIC_KS_SHAPE && chk->detail != 0) {
        DSD_SNPRINTF(out, out_size, "%s: %s (format %s)", where, dsd_static_ks_reason_text(chk->detail), phrase);
    } else {
        DSD_SNPRINTF(out, out_size, "%s: must be %s", where, phrase);
    }
}

void
dsd_cli_format_bad_reference(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    if (chk->index > 0) {
        DSD_SNPRINTF(out, out_size, "%s (argument %d): must be %s", chk->option, chk->index,
                     DSD_KEY_PROFILE_REF_PHRASE);
    } else {
        DSD_SNPRINTF(out, out_size, "%s: must be %s", chk->option, DSD_KEY_PROFILE_REF_PHRASE);
    }
}

/* What a profile refusal @p status says after its option. */
static const char*
profile_refusal_text(dsd_cli_argv_status status) {
    if (status == DSD_CLI_ARGV_BAD_PROFILE_NAME) {
        return "no config section can have this name: at most 55 bytes, no ']' or line feed, no white space at the "
               "end";
    }
    if (status == DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG) {
        return "needs a config file to read the profile from; add --config [PATH] or set DSD_NEO_CONFIG";
    }
    return "with --profile it checks the config the profile loads from; leave out its path, or write it exactly as "
           "the config path is written";
}

void
dsd_cli_format_profile_refusal(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    if (chk->status == DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG) {
        /* The bootstrap's own words for a config path too long to keep (DSD_NEO_CONFIG's, never quoted). */
        DSD_SNPRINTF(out, out_size, "Config path is too long (at most %d bytes)", (int)OPTS_CONFIG_PATH_SIZE - 1);
        return;
    }
    const char* what = profile_refusal_text(chk->status);
    if (chk->index > 0) {
        DSD_SNPRINTF(out, out_size, "%s (argument %d): %s", chk->option, chk->index, what);
    } else {
        DSD_SNPRINTF(out, out_size, "%s: %s", chk->option, what);
    }
}

/* Whether a [profile.NAME] section can have the name @p name (issue #1043): the loader reads a header's name as the
   text between '[' and the first ']', ASCII white space trimmed at both ends, at most 63 bytes with "profile." (55
   for the name), and a line ends at a line feed. Leading white space, a tab, a CR, any other byte stays possible. */
static int
values_profile_name_holdable(const char* name) {
    const size_t len = strlen(name);
    return len <= 55U && (len == 0U || !dsd_ascii_isspace((unsigned char)name[len - 1U])) && strchr(name, ']') == NULL
           && strchr(name, '\n') == NULL;
}

/* Refuse the occurrence @p occ with @p status: by its option's name, or by its position for an operand. -1. */
static int
values_refuse(const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out, dsd_cli_argv_status status, int detail) {
    out->status = status;
    out->index = occ->owner_index;
    out->detail = detail;
    DSD_SNPRINTF(out->option, sizeof out->option, "%s", occ->operand ? "" : occ->option);
    out->quote_edge = status == DSD_CLI_ARGV_BAD_KEY ? dsd_cli_quote_edge(occ->value) : DSD_CLI_QUOTE_NONE;
    return -1;
}

static int
values_path_too_long(const char* value, size_t capacity, int too_long) {
    const size_t len = strlen(value);
    if (too_long == VALUE_LONG_IQ_REPLAY) {
        return !dsd_opts_iqreplay_path_fits(len);
    }
    if (too_long == VALUE_LONG_IQ_CAPTURE) {
        /* The capture's data file and its .json sidecar, derived from the path as the capture names them. */
        char data_path[OPTS_FIELD_SIZE(iq_capture_path)];
        char meta_path[OPTS_FIELD_SIZE(iq_capture_path)];
        char err[8];
        /* An empty derived name (`--iq-capture .json`) is the capture's own refusal, said where it is applied. */
        return dsd_iq_capture_derive_paths(value, data_path, sizeof data_path, meta_path, sizeof meta_path, err,
                                           sizeof err)
                   != DSD_IQ_OK
               && dsd_strcasecmp(value, ".json") != 0;
    }
    return capacity != 0U && len >= capacity;
}

/* A file or folder value: not empty, no control character, no leading '-', and short enough to keep. */
static int
values_check_path(const dsd_cli_argv_occurrence* occ, size_t capacity, int too_long, dsd_cli_argv_check* out) {
    const char* v = occ->value;
    if (v[0] == '\0') {
        return values_refuse(occ, out, DSD_CLI_ARGV_EMPTY_VALUE, 0);
    }
    if (dsd_text_has_control_byte(v)) {
        return values_refuse(occ, out, DSD_CLI_ARGV_CONTROL_BYTE, 0);
    }
    if (v[0] == '-') {
        return values_refuse(occ, out, DSD_CLI_ARGV_DASH_PATH, 0);
    }
    if (values_path_too_long(v, capacity, too_long)) {
        return values_refuse(occ, out, DSD_CLI_ARGV_TOO_LONG, too_long);
    }
    return 0;
}

/* -i: '-' alone is stdin; any other value starting with '-' is refused (a file is written ./-name); a value no input
   holds, or a pulse: device name longer than a device is opened by, is refused as the parser refuses it. */
static int
values_check_input(const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out) {
    const char* v = occ->value;
    if (strcmp(v, "-") == 0) {
        return 0;
    }
    if (v[0] == '\0') {
        return values_refuse(occ, out, DSD_CLI_ARGV_EMPTY_VALUE, 0);
    }
    if (dsd_text_has_control_byte(v)) {
        return values_refuse(occ, out, DSD_CLI_ARGV_CONTROL_BYTE, 0);
    }
    if (v[0] == '-') {
        return values_refuse(occ, out, DSD_CLI_ARGV_DASH_PATH, 0);
    }
    if (dsd_strncasecmp(v, "pulse:", 6) == 0 && strlen(v + 6) > DSD_AUDIO_DEVICE_NAME_MAX) {
        return values_refuse(occ, out, DSD_CLI_ARGV_TOO_LONG, VALUE_LONG_DEVICE);
    }
    if (strlen(v) >= OPTS_FIELD_SIZE(audio_in_dev)) {
        return values_refuse(occ, out, DSD_CLI_ARGV_TOO_LONG, VALUE_LONG_VALUE);
    }
    return 0;
}

static int
values_check_output(const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out) {
    /* A sink or host holding a control character is refused here, from the command line, where a forged or swallowed
       value comes from; a config's or a host's own name is taken as it is. */
    if (dsd_text_has_control_byte(occ->value)) {
        return values_refuse(occ, out, DSD_CLI_ARGV_CONTROL_BYTE, 0);
    }
    const dsd_output_spec_status st = dsd_output_spec_classify(occ->value, NULL);
    if (st == DSD_OUTPUT_SPEC_OK) {
        return 0;
    }
    if (st == DSD_OUTPUT_SPEC_EMPTY) {
        return values_refuse(occ, out, DSD_CLI_ARGV_EMPTY_VALUE, 0);
    }
    return values_refuse(occ, out, DSD_CLI_ARGV_BAD_OUTPUT, (int)st);
}

/* Every other value: a short option's may not be empty (the parser refuses one only once getopt reaches it, after an
   earlier option may have opened its file; a long option's is refused in the long-option pass, before getopt runs),
   -X is eleven hex digits, and a vendor key is one its loader takes (checked here, so no key loads, no earlier key is
   replaced and nothing runs on a line that holds a bad one). */
static int
values_check_other(const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out) {
    if (occ->value[0] == '\0' && occ->option[1] != '-') {
        return values_refuse(occ, out, DSD_CLI_ARGV_EMPTY_VALUE, 0);
    }
    if (strcmp(occ->option, "-X") == 0
        && (strlen(occ->value) != 11U || strspn(occ->value, "0123456789abcdefABCDEF") != 11U)) {
        return values_refuse(occ, out, DSD_CLI_ARGV_BAD_IDENTITY, 0);
    }
    /* -M's fields are printed when the encoder starts: no control character in them. */
    if (strcmp(occ->option, "-M") == 0 && dsd_text_has_control_byte(occ->value)) {
        return values_refuse(occ, out, DSD_CLI_ARGV_CONTROL_BYTE, 0);
    }
    for (size_t k = 0; k < sizeof k_sized_options / sizeof k_sized_options[0]; k++) {
        if (strcmp(occ->option, k_sized_options[k].option) == 0 && strlen(occ->value) >= k_sized_options[k].capacity) {
            return values_refuse(occ, out, DSD_CLI_ARGV_TOO_LONG, k_sized_options[k].too_long);
        }
    }
    const int key = key_row(occ->option);
    if (key >= 0) {
        int reason = 0;
        return dsd_vendor_key_check(k_key_options[key].kind, occ->value, &reason) == 0
                   ? 0
                   : values_refuse(occ, out, DSD_CLI_ARGV_BAD_KEY, reason);
    }
    double number = 0.0;
    if (dsd_cli_is_number_option(occ->option) && !dsd_cli_parse_number_value(occ->option, occ->value, &number)) {
        return values_refuse(occ, out, DSD_CLI_ARGV_BAD_NUMBER, 0);
    }
    return 0;
}

/* One value's checks: 0, or nonzero with the refusal in @p out. */
static int
values_check(const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out) {
    if (occ->operand) {
        return values_check_path(occ, OPTS_FIELD_SIZE(mbe_in_file), VALUE_LONG_OPERAND, out); /* a file -r plays */
    }
    if (strcmp(occ->option, "-i") == 0) {
        return values_check_input(occ, out);
    }
    if (strcmp(occ->option, "-o") == 0) {
        return values_check_output(occ, out);
    }
    /* Free in structure (an option after it is its value, so nothing after it reads anew), then the reference grammar
       (issue #1037 B4): such a value, or "", is refused here, before it could be taken as the reference. */
    if (strcmp(occ->option, "--key-profile-ref") == 0) {
        return dsd_key_profile_ref_valid(occ->value) ? 0 : values_refuse(occ, out, DSD_CLI_ARGV_BAD_REFERENCE, 0);
    }
    if (strcmp(occ->option, "--profile") == 0) {
        return values_profile_name_holdable(occ->value) ? 0 : values_refuse(occ, out, DSD_CLI_ARGV_BAD_PROFILE_NAME, 0);
    }
    /* Refused here, before a config is loaded or a receiver taken for a start that cannot be the window's. */
    if (strcmp(occ->option, "--frontend") == 0 && dsd_strcasecmp(occ->value, "gui") == 0) {
        return values_refuse(occ, out, DSD_CLI_ARGV_WINDOW_NOT_ALONE, 0);
    }
    for (size_t k = 0; k < sizeof k_path_options / sizeof k_path_options[0]; k++) {
        if (strcmp(occ->option, k_path_options[k].option) == 0) {
            return values_check_path(occ, k_path_options[k].capacity, k_path_options[k].too_long, out);
        }
    }
    return values_check_other(occ, out);
}

/* The calculator's settings (issue #1037 D3): only a --calc-lcn on the same line reads them. */
static int
values_is_calc_setting(const char* option) {
    return strcmp(option, "--calc-step") == 0 || strcmp(option, "--calc-cc-freq") == 0
           || strcmp(option, "--calc-cc-lcn") == 0 || strcmp(option, "--calc-start-lcn") == 0;
}

/* What the walk found: the first value refused, the first calculator setting, and whether a --calc-lcn value was
   seen. The walk goes to the end even past a refusal: a --calc-lcn after them decides which one is reported. */
typedef struct {
    dsd_cli_argv_check refused; /* DSD_CLI_ARGV_OK until a value is refused */
    dsd_cli_argv_check setting; /* DSD_CLI_ARGV_OK until a calculator setting is seen */
    int calc_selected;
} values_walk;

static int
values_visit(void* ctx, const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out) {
    (void)out;
    values_walk* vw = (values_walk*)ctx;
    if (occ->value == NULL) {
        return 0;
    }
    if (!occ->operand && strcmp(occ->option, "--calc-lcn") == 0) {
        vw->calc_selected = 1; /* before its path is checked: a refused path is still a selector */
    }
    if (!occ->operand && vw->setting.status == DSD_CLI_ARGV_OK && values_is_calc_setting(occ->option)) {
        (void)values_refuse(occ, &vw->setting, DSD_CLI_ARGV_CALC_UNPAIRED, 0);
    }
    if (vw->refused.status == DSD_CLI_ARGV_OK) {
        (void)values_check(occ, &vw->refused);
    }
    return 0;
}

dsd_cli_argv_status
dsd_cli_check_values(int argc, char** argv, dsd_cli_argv_check* out) {
    dsd_cli_argv_check scratch;
    dsd_cli_argv_check* const result = out != NULL ? out : &scratch;
    values_walk vw;
    DSD_MEMSET(&vw, 0, sizeof vw);
    vw.refused.status = DSD_CLI_ARGV_OK;
    vw.setting.status = DSD_CLI_ARGV_OK;
    if (dsd_cli_argv_walk(argc, argv, result, values_visit, &vw) != DSD_CLI_ARGV_OK) {
        return result->status; /* a structural refusal comes first */
    }
    const dsd_cli_argv_check* chosen = vw.refused.status != DSD_CLI_ARGV_OK ? &vw.refused : NULL;
    if (!vw.calc_selected && vw.setting.status != DSD_CLI_ARGV_OK
        && (chosen == NULL || vw.setting.index < chosen->index)) {
        chosen = &vw.setting;
    }
    if (chosen != NULL) {
        *result = *chosen;
    }
    return result->status;
}

/* The bytes a too-long @p option's value holds, NUL included (0 when the table has no limit for it). */
static size_t
values_capacity_of(const char* option) {
    for (size_t k = 0; k < sizeof k_path_options / sizeof k_path_options[0]; k++) {
        if (strcmp(option, k_path_options[k].option) == 0) {
            return k_path_options[k].capacity;
        }
    }
    for (size_t k = 0; k < sizeof k_sized_options / sizeof k_sized_options[0]; k++) {
        if (strcmp(option, k_sized_options[k].option) == 0) {
            return k_sized_options[k].capacity;
        }
    }
    return 0U;
}

void
dsd_cli_format_too_long(const dsd_cli_argv_check* chk, char* out, size_t out_size) {
    const char* opt = chk->option;
    switch (chk->detail) {
        case VALUE_LONG_VALUE: DSD_SNPRINTF(out, out_size, "%s value is too long", opt); return;
        case VALUE_LONG_FOLDER:
            DSD_SNPRINTF(out, out_size, "%s: the folder path is longer than %d bytes", opt,
                         (int)values_capacity_of(opt) - 1);
            return;
        case VALUE_LONG_INVALID: DSD_SNPRINTF(out, out_size, "Invalid %s value", opt); return;
        case VALUE_LONG_DEVICE:
            DSD_SNPRINTF(out, out_size, "%s: the device name after pulse: is longer than %d bytes", opt,
                         DSD_AUDIO_DEVICE_NAME_MAX);
            return;
        case VALUE_LONG_CONFIG:
            DSD_SNPRINTF(out, out_size, "Config path is too long (at most %d bytes)", (int)values_capacity_of(opt) - 1);
            return;
        case VALUE_LONG_IQ_CAPTURE:
            DSD_SNPRINTF(out, out_size, "Invalid %s path: its data or sidecar file name is too long", opt);
            return;
        case VALUE_LONG_OPERAND:
            DSD_SNPRINTF(out, out_size, "argument %d: the file name is longer than %d bytes", chk->index,
                         (int)OPTS_FIELD_SIZE(mbe_in_file) - 1);
            return;
        case VALUE_LONG_M17:
            DSD_SNPRINTF(out, out_size, "%s value is longer than %d bytes", opt, (int)values_capacity_of(opt) - 1);
            return;
        case VALUE_LONG_TARGET_ID: DSD_SNPRINTF(out, out_size, "%s target id is too long", opt); return;
        case VALUE_LONG_TOKEN:
            DSD_SNPRINTF(out, out_size, "%s must be 1 to %d bytes", opt, (int)values_capacity_of(opt) - 1);
            return;
        case VALUE_LONG_PATH:
        case VALUE_LONG_IQ_REPLAY:
        default: DSD_SNPRINTF(out, out_size, "%s path is too long", opt); return;
    }
}

/* What dsd_cli_check_profile_source() reads off the walk: the last --profile, whether a --config is given, the last
   --config value, and the last --validate-config value. */
typedef struct {
    int profile_index;
    int config_given;
    const char* config_value;
    int validate_index;
    const char* validate_value;
} profile_source_walk;

static int
profile_source_visit(void* ctx, const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out) {
    (void)out;
    profile_source_walk* pw = (profile_source_walk*)ctx;
    if (occ->operand) {
        return 0;
    }
    if (strcmp(occ->option, "--profile") == 0 && occ->value != NULL && occ->value[0] != '\0') {
        pw->profile_index = occ->owner_index;
    } else if (strcmp(occ->option, "--config") == 0) {
        pw->config_given = 1;
        if (occ->value != NULL) {
            pw->config_value = occ->value; /* a later bare --config keeps it, as the bootstrap does */
        }
    } else if (strcmp(occ->option, "--validate-config") == 0 && occ->value != NULL) {
        pw->validate_index = occ->owner_index;
        pw->validate_value = occ->value;
    }
    return 0;
}

/* Set @p out to the refusal @p status of @p option at @p index. */
static dsd_cli_argv_status
profile_source_refuse(dsd_cli_argv_check* out, dsd_cli_argv_status status, const char* option, int index) {
    out->status = status;
    out->index = index;
    out->detail = 0;
    DSD_SNPRINTF(out->option, sizeof out->option, "%s", option);
    return status;
}

dsd_cli_argv_status
dsd_cli_check_profile_source(int argc, char** argv, const char* config_env, int config_env_too_long,
                             dsd_cli_argv_check* out) {
    dsd_cli_argv_check scratch;
    dsd_cli_argv_check* const result = out != NULL ? out : &scratch;
    profile_source_walk pw;
    DSD_MEMSET(&pw, 0, sizeof pw);
    if (dsd_cli_argv_walk(argc, argv, result, profile_source_visit, &pw) != DSD_CLI_ARGV_OK) {
        return result->status;
    }
    const int env_set = config_env != NULL && config_env[0] != '\0';
    if (env_set && config_env_too_long && pw.config_value == NULL) {
        return profile_source_refuse(result, DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG, "DSD_NEO_CONFIG", 0);
    }
    if (pw.profile_index == 0) {
        return DSD_CLI_ARGV_OK;
    }
    if (!pw.config_given && !env_set) {
        return profile_source_refuse(result, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, "--profile", pw.profile_index);
    }
    if (pw.validate_value != NULL) {
        /* The path the load reads, as written: --config's, else DSD_NEO_CONFIG's (the bootstrap's choice); NULL for
           the default config. */
        const char* load_path = pw.config_value != NULL ? pw.config_value : (env_set ? config_env : NULL);
        if (load_path == NULL || strcmp(load_path, pw.validate_value) != 0) {
            return profile_source_refuse(result, DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG, "--validate-config",
                                         pw.validate_index);
        }
    }
    return DSD_CLI_ARGV_OK;
}

dsd_cli_argv_status
dsd_cli_check_start_profile_source(int argc, char** argv, dsd_cli_argv_check* out) {
    char config_env[DSD_ENV_PATH_MAX];
    const size_t need = dsd_env_copy_below(DSD_ENV_LAYER_SESSION, "DSD_NEO_CONFIG", config_env, sizeof config_env);
    /* Its length is the start's to judge (a decided limit: the apps never set it). */
    return dsd_cli_check_profile_source(argc, argv, need > 1U ? config_env : NULL, 0, out);
}
