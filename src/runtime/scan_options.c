// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/key_profile_ref.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/squelch.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MODE_BIT(m)   (1U << (m))
#define DMR           MODE_BIT(DSD_SCAN_MODE_DMR)
#define P25           MODE_BIT(DSD_SCAN_MODE_P25)
#define NXDN          (MODE_BIT(DSD_SCAN_MODE_NXDN48) | MODE_BIT(DSD_SCAN_MODE_NXDN96))
#define DPMR          MODE_BIT(DSD_SCAN_MODE_DPMR)
#define NFM           MODE_BIT(DSD_SCAN_MODE_NFM)
#define AM            MODE_BIT(DSD_SCAN_MODE_AM)
#define TETRA_DMO     MODE_BIT(DSD_SCAN_MODE_TETRA_DMO)
/* Blank rows and every digital class: INHERIT through M17, and TETRA DMO, appended after the analog classes (issue
 * #890), so the mask skips their bits. */
#define DIGITAL_MODES (0x1FFU | TETRA_DMO)
/* The analog classes (issue #526): no frames, keys, talkgroups or voice verdicts. */
#define ANALOG_MODES  (NFM | AM)
/* The digital classes that take keys of their own (issue #890 key matrix, dsd_scan_mode_key_capability()): every one but
 * M17 (the session's keys apply) and D-STAR, YSF and TETRA DMO (no decryption). dPMR among them, for its scoped -R
 * scrambler key and the switches a legacy NXDN-scrambler system carries with it. */
#define KEYED_MODES                                                                                                    \
    (DIGITAL_MODES                                                                                                     \
     & ~(MODE_BIT(DSD_SCAN_MODE_M17) | MODE_BIT(DSD_SCAN_MODE_DSTAR) | MODE_BIT(DSD_SCAN_MODE_YSF) | TETRA_DMO))
/* The fields that carry keys or say how keys are used, which a class taking no keys of its own refuses by name. */
#define KEY_FIELDS                                                                                                     \
    (DSD_SCAN_OPT_DIRECT | DSD_SCAN_OPT_FILES | DSD_SCAN_OPT_DMR_MAP | DSD_SCAN_OPT_CLEAR_KEYS                         \
     | DSD_SCAN_OPT_KEY_PROFILE_REF | DSD_SCAN_OPT_FORCE)
/* Every class a row or target can declare. An option that is meaningful whatever the class
 * (squelch, the visit cap) uses this; DIGITAL_MODES keeps key, CRC, force, group, call-policy and
 * voice-gate switches off the analog classes. */
#define ANY_MODES (DIGITAL_MODES | ANALOG_MODES)

_Static_assert((DIGITAL_MODES & ANALOG_MODES) == 0U, "a class is digital or analog, never both");
_Static_assert((KEYED_MODES & DPMR) != 0U && (KEYED_MODES & TETRA_DMO) == 0U, "the key matrix's keyed classes");
_Static_assert(ANY_MODES == (MODE_BIT(DSD_SCAN_MODE_LAST) * 2U) - 1U,
               "ANY_MODES covers every class up to the last one");

typedef struct scan_option_spec scan_option_spec;

/* Store one accepted switch into the parse result. Returns 0, or -1 when the value is invalid. */
typedef int (*scan_option_setter)(const scan_option_spec* spec, const char* argument, unsigned int mode,
                                  dsd_scan_options* parsed);

struct scan_option_spec {
    const char* name;
    uint32_t field;
    unsigned int modes;
    int argument;
    int conventional;
    int value;
    /* The separate-token value may be a negative number: a minus sign, a digit, then only
     * number characters (^-[0-9][0-9.eE+-]*$), so -60 is taken and a malformed -5.5 reaches the
     * setter's own diagnostic. Every other switch refuses a following token that starts with
     * '-', so a missing value never swallows the next switch; this flag narrows that rule for
     * one numeric switch only. The digit switches -0, -1 and -4 match the pattern, so after this
     * switch they are read as its value (0, -1 and -4 dB), never as switches; every other
     * switch-like token is still refused as a missing value. */
    int signed_numeric;
    /* Fixed explanation for an invalid value; NULL reads "invalid value". */
    const char* hint;
    scan_option_setter set;
};

static int option_set_none(const scan_option_spec* spec, const char* argument, unsigned int mode,
                           dsd_scan_options* parsed);
static int option_set_flag(const scan_option_spec* spec, const char* argument, unsigned int mode,
                           dsd_scan_options* parsed);
static int option_set_force(const scan_option_spec* spec, const char* argument, unsigned int mode,
                            dsd_scan_options* parsed);
static int option_set_hex(const scan_option_spec* spec, const char* argument, unsigned int mode,
                          dsd_scan_options* parsed);
static int option_set_bp(const scan_option_spec* spec, const char* argument, unsigned int mode,
                         dsd_scan_options* parsed);
static int option_set_scrambler(const scan_option_spec* spec, const char* argument, unsigned int mode,
                                dsd_scan_options* parsed);
static int option_set_voice_ms(const scan_option_spec* spec, const char* argument, unsigned int mode,
                               dsd_scan_options* parsed);
static int option_set_max_visit(const scan_option_spec* spec, const char* argument, unsigned int mode,
                                dsd_scan_options* parsed);
static int option_set_squelch(const scan_option_spec* spec, const char* argument, unsigned int mode,
                              dsd_scan_options* parsed);
static int option_set_squelch_setting(const scan_option_spec* spec, const char* argument, unsigned int mode,
                                      dsd_scan_options* parsed);
static int option_set_bandwidth(const scan_option_spec* spec, const char* argument, unsigned int mode,
                                dsd_scan_options* parsed);
static int option_set_tone(const scan_option_spec* spec, const char* argument, unsigned int mode,
                           dsd_scan_options* parsed);
static int option_set_path(const scan_option_spec* spec, const char* argument, unsigned int mode,
                           dsd_scan_options* parsed);

/* The range is DSD_SCAN_ROW_SQUELCH_DB_MIN..0. */
#define SQUELCH_HINT "expects whole dB from -120 to 0 (0 = off)"
#define SQUELCH_SETTING_HINT                                                                                           \
    "expects off, whole dB from -120 to 0, auto[+N] (nfm and am rows) or noise[+N] (nfm rows), N from 3 to 30"
/* The reference grammar (<dsd-neo/runtime/key_profile_ref.h>), never the value. */
#define KEY_PROFILE_REF_HINT "expects " DSD_KEY_PROFILE_REF_PHRASE
#define OPTION_TEXT(x)       #x
#define OPTION_HZ(x)         OPTION_TEXT(x)
#define NFM_BANDWIDTH_HINT                                                                                             \
    "expects whole Hz from " OPTION_HZ(DSD_ANALOG_NFM_WIDTH_MIN_HZ) " to " OPTION_HZ(DSD_ANALOG_NFM_WIDTH_MAX_HZ)
#define AM_BANDWIDTH_HINT                                                                                              \
    "expects whole Hz from " OPTION_HZ(DSD_ANALOG_AM_WIDTH_MIN_HZ) " to " OPTION_HZ(DSD_ANALOG_AM_WIDTH_MAX_HZ)

static const scan_option_spec specifications[] = {
    {"--slot-allow", DSD_SCAN_OPT_SLOT, DMR | P25, 1, 0, 0, 0, NULL, NULL},
    {"--slot-block", DSD_SCAN_OPT_SLOT, DMR | P25, 1, 0, 0, 0, NULL, NULL},
    {"--no-slot-filter", DSD_SCAN_OPT_SLOT, DMR | P25, 0, 0, 0, 0, NULL, NULL},
    {"--dcc-allow", DSD_SCAN_OPT_DCC, DMR, 1, 0, 0, 0, NULL, NULL},
    {"--dcc-block", DSD_SCAN_OPT_DCC, DMR, 1, 0, 0, 0, NULL, NULL},
    {"--no-dcc-filter", DSD_SCAN_OPT_DCC, DMR, 0, 0, 0, 0, NULL, NULL},
    {"--ran-allow", DSD_SCAN_OPT_RAN, NXDN, 1, 0, 0, 0, NULL, NULL},
    {"--ran-block", DSD_SCAN_OPT_RAN, NXDN, 1, 0, 0, 0, NULL, NULL},
    {"--no-ran-filter", DSD_SCAN_OPT_RAN, NXDN, 0, 0, 0, 0, NULL, NULL},
    {"--nac-allow", DSD_SCAN_OPT_NAC, P25, 1, 0, 0, 0, NULL, NULL},
    {"--nac-block", DSD_SCAN_OPT_NAC, P25, 1, 0, 0, 0, NULL, NULL},
    {"--no-nac-filter", DSD_SCAN_OPT_NAC, P25, 0, 0, 0, 0, NULL, NULL},
    {"--slot-name", DSD_SCAN_OPT_NAMES, DMR | P25, 1, 0, 0, 0, NULL, NULL},
    {"--dcc-name", DSD_SCAN_OPT_NAMES, DMR, 1, 0, 0, 0, NULL, NULL},
    {"--ran-name", DSD_SCAN_OPT_NAMES, NXDN, 1, 0, 0, 0, NULL, NULL},
    {"--nac-name", DSD_SCAN_OPT_NAMES, P25, 1, 0, 0, 0, NULL, NULL},
    {"--tone-name", DSD_SCAN_OPT_NAMES, NFM, 1, 0, 0, 0, NULL, NULL},
    {"--no-service-names", DSD_SCAN_OPT_NAMES, ANY_MODES, 0, 0, 0, 0, NULL, NULL},
    {"-b", DSD_SCAN_OPT_BP, DMR, 1, 0, 0, 0, NULL, option_set_bp},
    {"-H", DSD_SCAN_OPT_HYTERA, DMR | P25 | NXDN, 1, 0, 0, 0, NULL, option_set_hex},
    {"-1", DSD_SCAN_OPT_SCALAR, DMR | P25 | NXDN, 1, 0, 0, 0, NULL, option_set_hex},
    {"-R", DSD_SCAN_OPT_SCRAMBLER, NXDN | DPMR, 1, 0, 0, 0, NULL, option_set_scrambler},
    {"-K", DSD_SCAN_OPT_HEX_FILE, DMR | P25 | NXDN, 1, 0, 0, 0, NULL, option_set_path},
    {"-k", DSD_SCAN_OPT_DEC_FILE, DMR | P25 | NXDN, 1, 0, 0, 0, NULL, option_set_path},
    {"-G", DSD_SCAN_OPT_GROUP, DIGITAL_MODES, 1, 0, 0, 0, NULL, option_set_path},
    {"--dmr-tg-key-csv", DSD_SCAN_OPT_DMR_MAP, DMR, 1, 0, 0, 0, NULL, option_set_path},
    {"--dmr-tg-key-clear", DSD_SCAN_OPT_DMR_MAP, DMR, 0, 0, 0, 0, NULL, option_set_path},
    /* Recognised here and acted on elsewhere: neither carries a value of its own to store. */
    {"--no-decryption-keys", DSD_SCAN_OPT_CLEAR_KEYS, KEYED_MODES, 0, 0, 0, 0, NULL, option_set_none},
    {"--key-profile-ref", DSD_SCAN_OPT_KEY_PROFILE_REF, KEYED_MODES, 1, 0, 0, 0, KEY_PROFILE_REF_HINT, option_set_path},
    {"-4", DSD_SCAN_OPT_FORCE, DMR | NXDN | DPMR, 0, 0, 1, 0, NULL, option_set_force},
    {"-0", DSD_SCAN_OPT_FORCE, DMR, 0, 0, 0x21, 0, NULL, option_set_force},
    {"--dmr-force-algid", DSD_SCAN_OPT_FORCE, DMR, 1, 0, 0, 0, NULL, option_set_force},
    {"--no-force-key", DSD_SCAN_OPT_FORCE, KEYED_MODES, 0, 0, 0, 0, NULL, option_set_force},
    {"-F", DSD_SCAN_OPT_CRC, DMR | P25 | MODE_BIT(DSD_SCAN_MODE_M17), 0, 0, 0, 0, NULL, option_set_flag},
    {"--strict-crc", DSD_SCAN_OPT_CRC, DIGITAL_MODES, 0, 0, 1, 0, NULL, option_set_flag},
    {"-^", DSD_SCAN_OPT_P25_CANDIDATES, P25, 0, 0, 1, 0, NULL, option_set_none},
    {"-e", DSD_SCAN_OPT_DATA, DIGITAL_MODES, 0, 0, 1, 0, NULL, option_set_flag},
    {"--no-data-calls", DSD_SCAN_OPT_DATA, DIGITAL_MODES, 0, 0, 0, 0, NULL, option_set_flag},
    {"--enc-follow", DSD_SCAN_OPT_ENC, DIGITAL_MODES, 0, 0, 1, 0, NULL, option_set_flag},
    {"--enc-lockout", DSD_SCAN_OPT_ENC, DIGITAL_MODES, 0, 0, 0, 0, NULL, option_set_flag},
    {"--scan-voice-only", DSD_SCAN_OPT_VOICE, DIGITAL_MODES, 0, 1, 1, 0, NULL, option_set_flag},
    {"--no-scan-voice-only", DSD_SCAN_OPT_VOICE, DIGITAL_MODES, 0, 1, 0, 0, NULL, option_set_flag},
    {"--scan-voice-qualify-ms", DSD_SCAN_OPT_QUALIFY, DIGITAL_MODES, 1, 1, 0, 0, NULL, option_set_voice_ms},
    {"--scan-voice-hold-ms", DSD_SCAN_OPT_HOLD, DIGITAL_MODES, 1, 1, 0, 0, NULL, option_set_voice_ms},
    /* The per-visit cap applies to every trunk-scan target type, so unlike the voice-gate
     * switches above it is not conventional-only. */
    {"--scan-max-visit-ms", DSD_SCAN_OPT_MAX_VISIT, ANY_MODES, 1, 0, 0, 0, NULL, option_set_max_visit},
    /* Squelch is a receiver setting, so it is legal on every class and target type, trunked
     * control channels included (issue #521). Units and range are rtl_sql's. */
    {"--squelch-db", DSD_SCAN_OPT_SQUELCH, ANY_MODES, 1, 0, 0, 1, SQUELCH_HINT, option_set_squelch},
    /* The same option in the squelch grammar (issue #518 follow-up): a level in whole dB, off, auto[+N], a margin over
     * the floor the demodulator learns for the channel, which only the analog monitor shows, or noise[+N], the FM
     * discriminator's quieting, which only an nfm row has. One squelch per row: naming both spellings is a
     * duplicate. */
    {"--squelch", DSD_SCAN_OPT_SQUELCH, ANY_MODES, 1, 0, 0, 1, SQUELCH_SETTING_HINT, option_set_squelch_setting},
    /* The channel width of the analog demodulator the row runs (issue #526), spelled per kind and
     * in whole Hz; a row carries one width, and each spelling is its own class's only. */
    {"--nfm-bandwidth-hz", DSD_SCAN_OPT_BANDWIDTH, NFM, 1, 0, 0, 0, NFM_BANDWIDTH_HINT, option_set_bandwidth},
    {"--am-bandwidth-hz", DSD_SCAN_OPT_BANDWIDTH, AM, 1, 0, 0, 0, AM_BANDWIDTH_HINT, option_set_bandwidth},
    /* The CTCSS/DCS receive policy (issue #527): one option in three spellings, so a row names one of them once, and
     * only on nfm rows and targets, the analog FM monitor that hears tones. The value is the policy. */
    {"--tone-allow", DSD_SCAN_OPT_TONE, NFM, 1, 0, DSD_TONE_FILTER_ALLOW, 0, NULL, option_set_tone},
    {"--tone-block", DSD_SCAN_OPT_TONE, NFM, 1, 0, DSD_TONE_FILTER_BLOCK, 0, NULL, option_set_tone},
    {"--no-tone-filter", DSD_SCAN_OPT_TONE, NFM, 0, 0, DSD_TONE_FILTER_OFF, 0, NULL, option_set_tone},
};

static int
option_error(char* error, size_t size, const char* name, const char* reason) {
    if (error && size) {
        DSD_SNPRINTF(error, size, "%s: %s", name, reason);
    }
    return -1;
}

static int
option_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

/* Copy one argument, removing grouping quotes without interpreting escapes. */
static const char*
option_skip_space(const char* cursor) {
    while (option_space((unsigned char)*cursor)) {
        cursor++;
    }
    return cursor;
}

static int
option_token(const char** cursor, char* out, size_t size) {
    const char* p = option_skip_space(*cursor);
    if (!*p) {
        *cursor = p;
        return 0;
    }
    size_t used = 0;
    char quote = 0;
    while (*p && (quote || !option_space((unsigned char)*p))) {
        char c = *p++;
        if (c == quote) {
            quote = 0;
            continue;
        }
        if (!quote && (c == '\'' || c == '"')) {
            quote = c;
            continue;
        }
        if (used + 1 >= size) {
            return -1;
        }
        out[used++] = c;
    }
    if (quote) {
        return -1;
    }
    out[used] = '\0';
    *cursor = p;
    return 1;
}

static const scan_option_spec*
option_find(const char* name) {
    for (size_t i = 0; i < sizeof(specifications) / sizeof(specifications[0]); i++) {
        if (strcmp(name, specifications[i].name) == 0) {
            return &specifications[i];
        }
    }
    return NULL;
}

static int
option_decimal(const char* text, unsigned long max, unsigned long* out) {
    if (!text || !*text) {
        return -1;
    }
    for (const char* p = text; *p; p++) {
        if (*p < '0' || *p > '9') {
            return -1;
        }
    }
    errno = 0;
    char* end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (errno || !end || *end || value > max) {
        return -1;
    }
    *out = value;
    return 0;
}

static int
option_hex(const char* text, uint64_t words[4], unsigned int* digits) {
    char hex[65] = {0};
    size_t n = 0;
    while (option_space((unsigned char)*text)) {
        text++;
    }
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text += 2;
    }
    int rc = -1;
    for (; *text; text++) {
        if (option_space((unsigned char)*text)) {
            continue;
        }
        if (n == sizeof(hex) - 1) {
            goto done;
        }
        hex[n++] = *text;
    }
    if (!n) {
        goto done;
    }
    for (size_t offset = 0; offset < n; offset += 16) {
        size_t width = n - offset < 16 ? n - offset : 16;
        if (dsd_parse_hex_u64_n(hex + offset, width, &words[offset / 16]) != 0) {
            goto done;
        }
    }
    *digits = (unsigned int)n;
    rc = 0;
done:
    DSD_SECURE_ZERO(hex, sizeof(hex));
    return rc;
}

static int
option_hytera_width(unsigned int digits, unsigned int mode) {
    if (digits != 10 && digits != 32 && digits != 64) {
        return 0;
    }
    if (mode == DSD_SCAN_MODE_P25 && digits == 10) {
        return 0;
    }
    return !(MODE_BIT(mode) & NXDN) || digits == 64;
}

static int
option_set_hex(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    uint64_t words[4] = {0};
    unsigned int digits = 0;
    int rc = option_hex(argument, words, &digits);
    if (rc == 0 && spec->field == DSD_SCAN_OPT_HYTERA) {
        if (!option_hytera_width(digits, mode)) {
            rc = -1;
        }
        if (rc == 0) {
            DSD_MEMCPY(parsed->hytera, words, sizeof(words));
            parsed->hytera_digits = digits;
        }
    } else if (rc == 0 && spec->field == DSD_SCAN_OPT_SCALAR) {
        if (digits > 16) {
            rc = -1;
        } else {
            parsed->scalar = words[0];
        }
    } else if (rc == 0) {
        if (digits > 2 || words[0] == 1 || words[0] == 0x16) {
            rc = -1;
        } else {
            parsed->values.force = (int)words[0];
        }
    }
    DSD_SECURE_ZERO(words, sizeof(words));
    return rc;
}

static int
option_set_none(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)spec;
    (void)argument;
    (void)mode;
    (void)parsed;
    return 0;
}

/* The plain on/off switches: the spec already carries the value the row asked for, so there is
 * nothing to parse. */
static int
option_set_flag(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)argument;
    (void)mode;
    switch (spec->field) {
        case DSD_SCAN_OPT_CRC: parsed->values.strict_crc = spec->value; return 0;
        case DSD_SCAN_OPT_VOICE: parsed->values.voice_only = spec->value; return 0;
        case DSD_SCAN_OPT_DATA: parsed->values.tune_data_calls = spec->value; return 0;
        case DSD_SCAN_OPT_ENC: parsed->values.tune_enc_calls = spec->value; return 0;
        default: return -1;
    }
}

static int
option_set_force(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    if (spec->argument) {
        return option_set_hex(spec, argument, mode, parsed);
    }
    parsed->values.force = spec->value;
    return 0;
}

static int
option_set_bp(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)spec;
    (void)mode;
    unsigned long number = 0;
    if (option_decimal(argument, 255UL, &number)) {
        return -1;
    }
    parsed->bp = number;
    return 0;
}

static int
option_set_scrambler(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)spec;
    (void)mode;
    unsigned long number = 0;
    if (option_decimal(argument, 32767UL, &number)) {
        return -1;
    }
    parsed->scalar = number;
    return 0;
}

static int
option_set_voice_ms(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)mode;
    unsigned long number = 0;
    if (option_decimal(argument, 600000UL, &number) || number < 100) {
        return -1;
    }
    if (spec->field == DSD_SCAN_OPT_QUALIFY) {
        parsed->values.qualify_ms = (int)number;
    } else {
        parsed->values.hold_ms = (int)number;
    }
    return 0;
}

static int
option_set_max_visit(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)spec;
    (void)mode;
    unsigned long number = 0;
    /* A row disables the cap outright with 0; any other value is a real cap and shares the
     * CLI bounds, so the voice-gate bounds do not apply. */
    if (option_decimal(argument, 3600000UL, &number) || (number != 0UL && number < 1000UL)) {
        return -1;
    }
    parsed->values.max_visit_ms = (int)number;
    return 0;
}

/* Digits with an optional leading minus and nothing else: no '+', spaces, exponent or fraction. */
static int
option_signed_integer(const char* text) {
    const char* digits = text[0] == '-' ? text + 1 : text;
    return digits[0] != '\0' && strspn(digits, "0123456789") == strlen(digits);
}

static int
option_set_squelch(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)spec;
    (void)mode;
    int db = 0;
    /* Whole dB, rtl_sql's own range. A positive number was a linear mean power in the legacy
     * CLI contract; it is refused here rather than read in a second unit. */
    if (!option_signed_integer(argument)
        || dsd_parse_int_strict(argument, 10, DSD_SCAN_ROW_SQUELCH_DB_MIN, 0, &db) != 0) {
        return -1;
    }
    parsed->values.squelch_db = db;
    parsed->values.squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    return 0;
}

/* --squelch: auto[+N] on an analog row, noise[+N] on an nfm row, else what --squelch-db takes (off is 0). */
static int
option_set_squelch_setting(const scan_option_spec* spec, const char* argument, unsigned int mode,
                           dsd_scan_options* parsed) {
    dsd_squelch_setting setting;
    if (dsd_squelch_setting_parse(argument, &setting, NULL, 0U) != 0) {
        return -1;
    }
    if (dsd_squelch_setting_is_dynamic(&setting)) {
        const int kind = dsd_scan_mode_analog_kind((dsd_scan_mode)mode);
        if (kind < 0 || (setting.mode == DSD_SQUELCH_MODE_NOISE && kind != DSD_ANALOG_DEMOD_FM)) {
            return -1;
        }
        parsed->values.squelch_db = 0;
        parsed->values.squelch_mode = setting.mode;
        parsed->values.squelch_margin_db = setting.margin_db;
        return 0;
    }
    if (dsd_squelch_setting_is_off(&setting)) {
        parsed->values.squelch_db = 0;
        parsed->values.squelch_mode = DSD_SQUELCH_MODE_LEVEL;
        return 0;
    }
    return option_set_squelch(spec, argument, mode, parsed);
}

/* The width's range is the kind's -- the demodulator of the one class the spelling is legal on -- and
 * only the strict decimal spelling is taken. The rate it has to fit is not known here:
 * dsd_scan_option_width_check() holds it to one. */
static int
option_set_bandwidth(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)spec;
    const int kind = dsd_scan_mode_analog_kind((dsd_scan_mode)mode);
    int width_hz = 0;
    if (kind < 0 || dsd_analog_width_parse(kind, argument, &width_hz, NULL, 0U) != 0) {
        return -1;
    }
    parsed->values.channel_bw_hz = width_hz;
    parsed->values.channel_bw_kind = kind;
    return 0;
}

/* A tone list for --tone-allow/--tone-block, none for --no-tone-filter, whose empty list turns the policy off. Why a
 * list was refused is option_invalid()'s to say. */
static int
option_set_tone(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)mode;
    dsd_tone_set set;
    DSD_MEMSET(&set, 0, sizeof(set));
    if (spec->argument && dsd_tone_set_parse(argument, &set, NULL, 0) != 0) {
        return -1;
    }
    parsed->values.tone_filter = spec->value;
    parsed->values.tone_set = set;
    return 0;
}

/* Whether @p argument fits the field @p field keeps it in (option_set_path()): not empty, shorter than the field. The
   file visitor applies the same rule, so no reader of a cell takes an operand the loader refuses (issue #1037 B4). */
static int
option_path_fits(uint32_t field, const char* argument) {
    size_t capacity = sizeof(((dsd_scan_options*)0)->values.group_file);
    if (field == DSD_SCAN_OPT_KEY_PROFILE_REF) {
        capacity = sizeof(((dsd_scan_options*)0)->values.key_profile_ref);
    } else if (field == DSD_SCAN_OPT_DMR_MAP) {
        capacity = sizeof(((dsd_scan_options*)0)->values.dmr_map_file);
    } else if (field == DSD_SCAN_OPT_HEX_FILE) {
        capacity = sizeof(((dsd_scan_options*)0)->hex_file);
    } else if (field == DSD_SCAN_OPT_DEC_FILE) {
        capacity = sizeof(((dsd_scan_options*)0)->dec_file);
    }
    return argument[0] != '\0' && strlen(argument) < capacity;
}

static int
option_set_path(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed) {
    (void)mode;
    char* path = parsed->values.group_file;
    size_t capacity = sizeof(parsed->values.group_file);
    if (spec->field == DSD_SCAN_OPT_KEY_PROFILE_REF) {
        path = parsed->values.key_profile_ref;
        capacity = sizeof(parsed->values.key_profile_ref);
        if (!dsd_key_profile_ref_valid(argument)) {
            return -1;
        }
    }
    if (spec->field == DSD_SCAN_OPT_DMR_MAP) {
        path = parsed->values.dmr_map_file;
        capacity = sizeof(parsed->values.dmr_map_file);
        if (!spec->argument) {
            path[0] = '\0';
            return 0;
        }
    }
    if (spec->field == DSD_SCAN_OPT_HEX_FILE) {
        path = parsed->hex_file;
        capacity = sizeof(parsed->hex_file);
    } else if (spec->field == DSD_SCAN_OPT_DEC_FILE) {
        path = parsed->dec_file;
        capacity = sizeof(parsed->dec_file);
    }
    if (!option_path_fits(spec->field, argument)) {
        return -1;
    }
    DSD_SNPRINTF(path, capacity, "%s", argument);
    return 0;
}

/* One parse's state: the force spellings seen, and whether references are judged as the quoting of a cell is decided
   (option_legacy_reads()). */
typedef struct {
    const scan_option_spec* first;
    int alias_used;
    int legacy_references;
} scan_parse_state;

/* The only redundant spelling allowed is -0 paired once with --dmr-force-algid 21. */
static int
option_force_alias(const scan_option_spec* first, const scan_option_spec* next, int force) {
    return force == 0x21
           && ((strcmp(first->name, "-0") == 0 && strcmp(next->name, "--dmr-force-algid") == 0)
               || (strcmp(first->name, "--dmr-force-algid") == 0 && strcmp(next->name, "-0") == 0));
}

/* The diagnostic for a value a setter refused: a tone list says which entry and why, never repeating the text; every
 * other switch has its fixed hint. */
static int
option_invalid(const scan_option_spec* spec, const char* argument, char* error, size_t error_size) {
    if (spec->field == DSD_SCAN_OPT_TONE) {
        char why[DSD_TONE_LIST_ERROR_SIZE];
        dsd_tone_set unused;
        if (dsd_tone_set_parse(argument, &unused, why, sizeof(why)) != 0) {
            return option_error(error, error_size, spec->name, why);
        }
    }
    return option_error(error, error_size, spec->name, spec->hint ? spec->hint : "invalid value");
}

/* @p spec's setter. Which quoting a cell is read by (option_legacy_reads()) judges a key profile reference by the rule
   that decided it before the reference grammar (issue #1037 B4): a run of letters, digits, '_' or '-' that fits. The
   grammar then refuses the reference in the reading the cell gets, so it never moves a cell to the other quoting,
   where a service name could swallow the cell's keys. */
static int
option_set(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed,
           const scan_parse_state* state) {
    if (spec->field != DSD_SCAN_OPT_KEY_PROFILE_REF || !state->legacy_references) {
        return spec->set(spec, argument, mode, parsed);
    }
    const size_t length = strlen(argument);
    if (length == 0U || length >= sizeof(parsed->values.key_profile_ref)
        || strspn(argument, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != length) {
        return -1;
    }
    DSD_SNPRINTF(parsed->values.key_profile_ref, sizeof(parsed->values.key_profile_ref), "%s", argument);
    return 0;
}

static int
option_apply(const scan_option_spec* spec, const char* argument, unsigned int mode, dsd_scan_options* parsed,
             scan_parse_state* forces, char* error, size_t error_size) {
    if (spec->field & DSD_SCAN_OPT_RECEIVE) {
        if (dsd_receive_option_apply(&parsed->values.receive, &parsed->receive_seen, spec->name, argument, error,
                                     error_size)
            != 0) {
            return -1;
        }
        parsed->values.present |= spec->field;
        return 1;
    }
    const int old_force = parsed->values.force;
    if ((parsed->values.present & spec->field) && spec->field != DSD_SCAN_OPT_FORCE) {
        return option_error(error, error_size, spec->name, "duplicate option");
    }
    if (option_set(spec, argument, mode, parsed, forces)) {
        return option_invalid(spec, argument, error, error_size);
    }
    if ((parsed->values.present & DSD_SCAN_OPT_FORCE) && spec->field == DSD_SCAN_OPT_FORCE
        && old_force != parsed->values.force) {
        return option_error(error, error_size, spec->name, "conflicting force settings");
    }
    if (spec->field == DSD_SCAN_OPT_FORCE) {
        if (forces->first) {
            if (forces->alias_used || !option_force_alias(forces->first, spec, parsed->values.force)) {
                return option_error(error, error_size, spec->name, "duplicate force setting");
            }
            forces->alias_used = 1;
        } else {
            forces->first = spec;
        }
    }
    parsed->values.present |= spec->field;
    return 1;
}

/* Whether a separate token reads as a negative number, well formed (-60) or not (-5.5, -.25, -1e1):
 * a minus sign, a digit (or '.' and a digit), then only digits, '.', 'e', 'E', '+' or '-'. */
static int
option_negative_number(const char* text) {
    const char* lead = text[0] == '-' && text[1] == '.' ? text + 2 : text + 1;
    return text[0] == '-' && lead[0] >= '0' && lead[0] <= '9'
           && strspn(text + 1, "0123456789.eE+-") == strlen(text + 1);
}

/* A missing value cannot consume the following switch as a file path. A signed_numeric switch
 * may take a negative number instead, and its setter judges it; this is the one place the rule
 * lives, and both the parser and the file visitor come through it, so the two always agree on a
 * row. */
static int
option_argument(const scan_option_spec* spec, const char** cursor, char* argument, size_t size) {
    if (option_token(cursor, argument, size) != 1) {
        return 0;
    }
    return argument[0] != '-' || (spec->signed_numeric && option_negative_number(argument));
}

/* Whether @p spec may appear on a row of class @p mode. An analog-only switch on another class says
 * which classes take it; every other refusal reads the same, so the classes a digital switch serves
 * stay out of the diagnostic. */
static int
option_mode_allowed(const scan_option_spec* spec, unsigned int mode, int conventional, char* error, size_t error_size) {
    if ((spec->modes & MODE_BIT(mode)) && (!spec->conventional || conventional)) {
        return 1;
    }
    /* A digital class that takes no keys of its own says why (issue #890 key matrix): M17 rows use the session's keys,
       D-STAR, YSF and TETRA DMO rows decrypt nothing. */
    const dsd_scan_key_capability keys = dsd_scan_mode_key_capability((dsd_scan_mode)mode);
    if ((spec->field & KEY_FIELDS) != 0U && (MODE_BIT(mode) & DIGITAL_MODES) != 0U
        && (keys == DSD_SCAN_KEYS_SESSION || keys == DSD_SCAN_KEYS_NONE)) {
        char reason[96];
        DSD_SNPRINTF(reason, sizeof(reason), "a %s row or target takes no key setting: %s",
                     dsd_scan_mode_name((dsd_scan_mode)mode), dsd_scan_mode_key_refusal((dsd_scan_mode)mode));
        (void)option_error(error, error_size, spec->name, reason);
        return 0;
    }
    if ((spec->modes & ~ANALOG_MODES) != 0U || (MODE_BIT(mode) & ANALOG_MODES) != 0U) {
        (void)option_error(error, error_size, spec->name, "not supported for this mode/target");
        return 0;
    }
    char reason[64] = "needs mode";
    const char* separator = " ";
    for (unsigned int analog = 0; analog <= DSD_SCAN_MODE_LAST; analog++) {
        if (spec->modes & ANALOG_MODES & MODE_BIT(analog)) {
            const size_t used = strlen(reason);
            DSD_SNPRINTF(reason + used, sizeof(reason) - used, "%s%s", separator,
                         dsd_scan_mode_name((dsd_scan_mode)analog));
            separator = " or ";
        }
    }
    (void)option_error(error, error_size, spec->name, reason);
    return 0;
}

uint32_t
dsd_scan_options_fields_for_mode(unsigned int mode, int conventional) {
    uint32_t fields = 0U;
    if (mode > DSD_SCAN_MODE_LAST) {
        return 0U;
    }
    for (size_t i = 0; i < sizeof(specifications) / sizeof(specifications[0]); i++) {
        const scan_option_spec* spec = &specifications[i];
        if ((spec->modes & MODE_BIT(mode)) && (!spec->conventional || conventional)) {
            fields |= spec->field;
        }
    }
    return fields;
}

static int
option_read(const char** cursor, unsigned int mode, int conventional, dsd_scan_options* parsed,
            scan_parse_state* forces, char* error, size_t error_size) {
    char token[DSD_RECEIVE_LIST_MAX + 33] = {0};
    char argument[DSD_SCAN_OPTIONS_KEY_PATH_MAX] = {0};
    int rc = option_token(cursor, token, sizeof(token));
    if (rc <= 0) {
        if (rc < 0) {
            option_error(error, error_size, "options", "invalid quoting or oversized argument");
        }
        goto done;
    }
    char* equals = strncmp(token, "--", 2) == 0 ? strchr(token, '=') : NULL;
    if (equals) {
        *equals++ = '\0';
    }
    const scan_option_spec* spec = option_find(token);
    rc = -1;
    if (!spec) {
        option_error(error, error_size, "options", "unsupported switch or positional argument");
        goto done;
    }
    if (!option_mode_allowed(spec, mode, conventional, error, error_size)) {
        goto done;
    }
    if (equals && !spec->argument) {
        option_error(error, error_size, spec->name, "takes no argument");
        goto done;
    }
    if (spec->argument && !equals && !option_argument(spec, cursor, argument, sizeof(argument))) {
        option_error(error, error_size, spec->name, "requires a valid argument");
        goto done;
    }
    rc = option_apply(spec, equals ? equals : argument, mode, parsed, forces, error, error_size);
done:
    DSD_SECURE_ZERO(token, sizeof(token));
    DSD_SECURE_ZERO(argument, sizeof(argument));
    return rc;
}

/* Where the visitor reports, and how it says why it refused the cell's own text (error may be NULL). */
typedef struct {
    dsd_scan_option_file_cb callback;
    void* context;
    char* error;
    size_t error_size;
} option_file_visit;

/* One option's @p value in a cell the visitor walks, @p length bytes at @p offset (@p whole: written as name=value). A
   key profile reference its loader refuses (option_set_path()) is refused here too, in its words, so no reader of the
   cell takes one; a file operand goes to the callback. 1 to go on, -1 to stop. */
static int
option_file_visit_value(const scan_option_spec* spec, const char* value, size_t offset, size_t length, int whole,
                        const option_file_visit* visit) {
    if (spec->field == DSD_SCAN_OPT_KEY_PROFILE_REF && !dsd_key_profile_ref_valid(value)) {
        return option_error(visit->error, visit->error_size, spec->name, KEY_PROFILE_REF_HINT);
    }
    if (!spec->argument || (spec->field & (DSD_SCAN_OPT_FILES | DSD_SCAN_OPT_GROUP | DSD_SCAN_OPT_DMR_MAP)) == 0U) {
        return 1;
    }
    /* An operand its setter refuses (empty, longer than it holds) is refused in the setter's words, before the callback
       hears of it: a companion picked for it could otherwise stand in for an option the loader refuses. */
    if (!option_path_fits(spec->field, value)) {
        return option_error(visit->error, visit->error_size, spec->name, spec->hint ? spec->hint : "invalid value");
    }
    return visit->callback(visit->context, spec->name, value, offset, length, whole) != 0 ? -1 : 1;
}

/* One option of @p text at *@p cursor: 1 to go on, 0 at the end, -1 refused, saying why in the parser's own words
   (option_read()) when the cell's text is at fault. */
static int
option_file_read(const char* text, const char** cursor, const option_file_visit* visit) {
    *cursor = option_skip_space(*cursor);
    const char* start = *cursor;
    char token[DSD_RECEIVE_LIST_MAX + 33] = {0};
    char argument[DSD_SCAN_OPTIONS_KEY_PATH_MAX] = {0};
    int rc = option_token(cursor, token, sizeof(token));
    if (rc < 0) {
        option_error(visit->error, visit->error_size, "options", "invalid quoting or oversized argument");
    }
    if (rc <= 0) {
        goto done;
    }
    char* equals = strncmp(token, "--", 2) == 0 ? strchr(token, '=') : NULL;
    if (equals) {
        *equals++ = '\0';
    }
    const scan_option_spec* spec = option_find(token);
    rc = -1;
    if (!spec) {
        option_error(visit->error, visit->error_size, "options", "unsupported switch or positional argument");
        goto done;
    }
    if (equals && !spec->argument) {
        option_error(visit->error, visit->error_size, spec->name, "takes no argument");
        goto done;
    }
    if (spec->argument && !equals) {
        *cursor = option_skip_space(*cursor);
        start = *cursor;
        if (!option_argument(spec, cursor, argument, sizeof(argument))) {
            option_error(visit->error, visit->error_size, spec->name, "requires a valid argument");
            goto done;
        }
    }
    rc = option_file_visit_value(spec, equals ? equals : argument, (size_t)(start - text), (size_t)(*cursor - start),
                                 equals != NULL, visit);
done:
    DSD_SECURE_ZERO(token, sizeof(token));
    DSD_SECURE_ZERO(argument, sizeof(argument));
    return rc;
}

static int
option_visit_text(const char* text, const option_file_visit* visit) {
    if (visit->error && visit->error_size) {
        visit->error[0] = '\0';
    }
    if (!text || !visit->callback) {
        return -1;
    }
    const char* cursor = text;
    int rc;
    do {
        rc = option_file_read(text, &cursor, visit);
    } while (rc > 0);
    return rc;
}

int
dsd_scan_options_visit_files(const char* text, void* context, dsd_scan_option_file_cb callback) {
    const option_file_visit visit = {callback, context, NULL, 0U};
    return option_visit_text(text, &visit);
}

static int
option_sources_valid(uint32_t present, char* error, size_t size) {
    if ((present & DSD_SCAN_OPT_CLEAR_KEYS) && (present & (DSD_SCAN_OPT_DIRECT | DSD_SCAN_OPT_FILES))) {
        return option_error(error, size, "options", "no-keys cannot be combined with key material");
    }
    if ((present & DSD_SCAN_OPT_DIRECT) && (present & DSD_SCAN_OPT_FILES)) {
        return option_error(error, size, "options", "direct keys cannot be combined with key files");
    }
    if ((present & DSD_SCAN_OPT_SCALAR) && (present & DSD_SCAN_OPT_SCRAMBLER)) {
        return option_error(error, size, "options", "scalar key families conflict");
    }
    return 0;
}

/* dsd_scan_options_parse(), with @p legacy_references for the quoting decision alone (option_set()). */
static int
option_parse(const char* text, unsigned int mode, int conventional, dsd_scan_options* out, char* error,
             size_t error_size, int legacy_references) {
    if (!out || mode > DSD_SCAN_MODE_LAST) {
        return option_error(error, error_size, "options", "invalid argument");
    }
    dsd_scan_options parsed = {0};
    const char* cursor = text ? text : "";
    int rc;
    scan_parse_state forces = {0};
    forces.legacy_references = legacy_references;
    do {
        rc = option_read(&cursor, mode, conventional, &parsed, &forces, error, error_size);
    } while (rc > 0);
    if (rc == 0) {
        rc = option_sources_valid(parsed.values.present, error, error_size);
    }
    if (rc == 0) {
        /* Every accepted direct switch arms decryption, including zero-valued keys.
         * Legacy material-only columns never acquire this policy override. The DMR encrypted-audio mute stays the
         * session's: a call the row's key decrypts plays by the vocoder's verdict (issue #655). */
        if (parsed.values.present & DSD_SCAN_OPT_DIRECT) {
            parsed.values.present |= DSD_SCAN_OPT_MUTE_P25;
        }
        *out = parsed;
    }
    DSD_SECURE_ZERO(&parsed, sizeof(parsed));
    return rc;
}

int
dsd_scan_options_parse(const char* text, unsigned int mode, int conventional, dsd_scan_options* out, char* error,
                       size_t error_size) {
    return option_parse(text, mode, conventional, out, error, error_size, 0);
}

/* Whether the @p length bytes at @p content, the inside of a cell wrapped in double quotes, are spreadsheet (RFC 4180)
   quoting: every double quote among them is one of a doubled pair. */
static int
option_csv_quoting(const char* content, size_t length) {
    size_t i = 0;
    while (i < length) {
        if (content[i] != '"') {
            i++;
        } else if (i + 1 < length && content[i + 1] == '"') {
            i += 2;
        } else {
            return 0;
        }
    }
    return 1;
}

/* Whether @p legacy parses for some row class: a cell any class accepts keeps the reading it has always had, so the
   reading never depends on the row's mode, nor on the reference grammar (option_set()). */
static int
option_legacy_reads(const char* legacy) {
    for (unsigned int mode = 0; mode <= DSD_SCAN_MODE_LAST; mode++) {
        for (int conventional = 0; conventional <= 1; conventional++) {
            dsd_scan_options parsed;
            const int rc = option_parse(legacy, mode, conventional, &parsed, NULL, 0, 1);
            DSD_SECURE_ZERO(&parsed, sizeof(parsed));
            if (rc == 0) {
                return 1;
            }
        }
    }
    return 0;
}

int
dsd_scan_options_cell_csv_quoted(const char* legacy, const char* content, size_t length) {
    return legacy && content && option_csv_quoting(content, length) && !option_legacy_reads(legacy);
}

/* A spreadsheet-quoted cell's content with each doubled quote read as one, NUL-terminated, in a new buffer of
   @p length + 1 bytes the caller wipes and frees; when @p map is not NULL, it receives (@p length + 1 entries) the
   content offset each decoded byte starts at, and after the last one @p length. NULL when out of memory. */
static char*
option_csv_decode(const char* content, size_t length, size_t* map) {
    char* text = (char*)malloc(length + 1);
    if (!text) {
        return NULL;
    }
    size_t used = 0;
    size_t i = 0;
    while (i < length) {
        if (map) {
            map[used] = i;
        }
        text[used++] = content[i];
        /* A doubled quote is one quote: its second half is skipped. */
        i += content[i] == '"' ? 2U : 1U;
    }
    if (map) {
        map[used] = length;
    }
    text[used] = '\0';
    return text;
}

int
dsd_scan_options_parse_cell(const char* legacy, const char* content, size_t length, unsigned int mode, int conventional,
                            dsd_scan_options* out, char* error, size_t error_size) {
    int rc = dsd_scan_options_parse(legacy, mode, conventional, out, error, error_size);
    if (rc == 0 || !dsd_scan_options_cell_csv_quoted(legacy, content, length)) {
        return rc;
    }
    char* text = option_csv_decode(content, length, NULL);
    if (!text) {
        return option_error(error, error_size, "options", "out of memory");
    }
    rc = dsd_scan_options_parse(text, mode, conventional, out, error, error_size);
    DSD_SECURE_ZERO(text, length + 1);
    free(text);
    return rc;
}

/* A spreadsheet-quoted cell's visit: the decoded text's offsets mapped back to the cell's content. */
typedef struct {
    dsd_scan_option_file_cb callback;
    void* context;
    const size_t* map;
} option_csv_visit;

static int
// cppcheck-suppress constParameterCallback -- signature fixed by dsd_scan_option_file_cb
option_csv_visit_file(void* context, const char* option, const char* path, size_t offset, size_t length,
                      int includes_option) {
    const option_csv_visit* visit = (const option_csv_visit*)context;
    return visit->callback(visit->context, option, path, visit->map[offset],
                           visit->map[offset + length] - visit->map[offset], includes_option);
}

int
dsd_scan_options_visit_cell_files(const char* legacy, const char* content, size_t length, void* context,
                                  dsd_scan_option_file_cb callback, int* csv_quoted) {
    return dsd_scan_options_visit_cell_files_reason(legacy, content, length, context, callback, csv_quoted, NULL, 0U);
}

int
dsd_scan_options_visit_cell_files_reason(const char* legacy, const char* content, size_t length, void* context,
                                         dsd_scan_option_file_cb callback, int* csv_quoted, char* error,
                                         size_t error_size) {
    const int quoted = dsd_scan_options_cell_csv_quoted(legacy, content, length);
    if (csv_quoted) {
        *csv_quoted = quoted;
    }
    if (!quoted) {
        const option_file_visit visit = {callback, context, error, error_size};
        return option_visit_text(legacy, &visit);
    }
    if (error && error_size) {
        error[0] = '\0';
    }
    size_t* map = (size_t*)calloc(length + 1, sizeof(*map));
    char* text = map ? option_csv_decode(content, length, map) : NULL;
    int rc = -1;
    if (text && callback) {
        option_csv_visit csv = {callback, context, map};
        const option_file_visit visit = {option_csv_visit_file, &csv, error, error_size};
        rc = option_visit_text(text, &visit);
    }
    if (text) {
        DSD_SECURE_ZERO(text, length + 1);
        free(text);
    }
    free(map);
    return rc;
}

/* The tone switch whose list is the last argument of @p text (--tone-allow or --tone-block, its list separate or after
 * '='), or NULL: none, another switch or argument after it, or text the tokenizer refuses (its parse says why). */
static const scan_option_spec*
option_trailing_tone_list(const char* text) {
    const scan_option_spec* last = NULL;
    const scan_option_spec* awaiting = NULL;
    const char* cursor = text;
    char token[DSD_RECEIVE_LIST_MAX + 33];
    int rc;
    while ((rc = option_token(&cursor, token, sizeof(token))) == 1) {
        if (awaiting) {
            /* This token is the list of the switch before it. */
            last = awaiting;
            awaiting = NULL;
            continue;
        }
        last = NULL;
        char* equals = strncmp(token, "--", 2) == 0 ? strchr(token, '=') : NULL;
        if (equals) {
            *equals = '\0';
        }
        const scan_option_spec* spec = option_find(token);
        if (spec && (spec->field & (DSD_SCAN_OPT_TONE | DSD_SCAN_OPT_RECEIVE)) && spec->argument) {
            if (equals) {
                last = spec;
            } else {
                awaiting = spec;
            }
        }
    }
    /* A cell may carry direct keys: nothing of it outlives the scan. */
    DSD_SECURE_ZERO(token, sizeof(token));
    return rc < 0 ? NULL : last;
}

/* Whether @p text, after the spaces it starts with, starts with a row option's switch, alone or with its argument after
 * '=' ("--squelch-db -60", "--nfm-bandwidth-hz=12500"): what an options cell goes on with. */
static int
option_starts_switch(const char* text) {
    const char* cursor = option_skip_space(text);
    const size_t len = strcspn(cursor, "= \t\r\n\v\f");
    char name[32];
    if (len <= 2U || len >= sizeof(name) || strncmp(cursor, "--", 2) != 0) {
        return 0;
    }
    DSD_MEMCPY(name, cursor, len);
    name[len] = '\0';
    return option_find(name) != NULL;
}

/* The receive filter kind (DSD_RECEIVE_SLOT..NAC) a switch's list names, or -1 for any other switch. */
static int
option_receive_filter_kind(const scan_option_spec* spec) {
    for (int kind = 0; spec && kind < DSD_RECEIVE_FILTER_COUNT; kind++) {
        if (spec->field == ((uint32_t)DSD_SCAN_OPT_SLOT << kind)) {
            return kind;
        }
    }
    return -1;
}

/* Whether @p text, a field of the file's own columns, can only be the rest of @p spec's list a comma cut off: one run of
 * '/'-separated entries with no space in it ("67.0", "100/D023N", "d047i/161.0" for a tone list; "370", "4/7" for a
 * receive filter), the first an entry that list takes, alone or followed by a row option's switch, the rest of the
 * options cell the same comma cut off ("67.0 --squelch-db -60"). A column's own text is left alone: a value no list
 * takes (an RTL gain), a lone number after a receive filter's list (a gain of 7 after "--dcc-allow 4"), and anything
 * else with a space in it, such as a name that starts with a number or a code ("100 Main St", "D023 Repeater"). */
static int
option_is_list_rest(const scan_option_spec* spec, const char* text) {
    size_t len = strlen(text);
    while (len > 0U && option_space((unsigned char)text[len - 1U])) {
        len--;
    }
    const size_t first = strcspn(text, "/ \t\r\n\v\f");
    const size_t run = strcspn(text, " \t\r\n\v\f");
    char entry[16];
    if (first == 0U || first >= sizeof(entry) || (run < len && !option_starts_switch(text + run))) {
        return 0;
    }
    DSD_MEMCPY(entry, text, first);
    entry[first] = '\0';
    if (spec->field == DSD_SCAN_OPT_TONE) {
        dsd_tone_set unused;
        return dsd_tone_set_parse(entry, &unused, NULL, 0) == 0;
    }
    const int kind = option_receive_filter_kind(spec);
    /* A receive filter's entries are bare numbers, which a numeric column (an RTL gain) takes too: a lone one is that
       column's own value (issue #637). Only a '/' run or the rest of the options cell after it shows the cut list. */
    if (kind >= 0 && first == len) {
        return 0;
    }
    unsigned int unused = 0;
    return kind >= 0 && dsd_receive_value_parse(kind, entry, &unused) == 0;
}

int
dsd_scan_options_tone_list_split(const char* options, const char* next, int next_past_header, char* error,
                                 size_t error_size) {
    if (!options || !next) {
        return 0;
    }
    const char* rest = option_skip_space(next);
    if (rest[0] == '\0') {
        return 0;
    }
    const scan_option_spec* spec = option_trailing_tone_list(options);
    /* Past the header any field is the comma's doing; within it only text the cut list takes (a service name's rest
       cannot be told from a column's own text). */
    if (!spec || (!next_past_header && !option_is_list_rest(spec, rest))) {
        return 0;
    }
    (void)option_error(error, error_size, spec->name,
                       spec->field == DSD_SCAN_OPT_NAMES ? "commas are not supported in service names"
                                                         : "use / between entries, not commas");
    return 1;
}

int
dsd_scan_option_width_check(unsigned int mode, const dsd_scan_option_values* values, int rate_hz, char* error,
                            size_t error_size) {
    if (error && error_size) {
        error[0] = '\0';
    }
    /* Only the analog classes parse a width; any other class has none to hold. */
    const int kind = mode <= DSD_SCAN_MODE_LAST ? dsd_scan_mode_analog_kind((dsd_scan_mode)mode) : -1;
    if (!values || !(values->present & DSD_SCAN_OPT_BANDWIDTH) || rate_hz <= 0 || kind < 0) {
        return 0;
    }
    return dsd_analog_width_check(kind, values->channel_bw_hz, rate_hz, error, error_size) == 0 ? 0 : -1;
}

int
dsd_scan_option_tone_summary(const dsd_scan_option_values* values, char* list, size_t list_size) {
    if (list && list_size) {
        list[0] = '\0';
    }
    if (!values || !(values->present & DSD_SCAN_OPT_TONE)) {
        return -1;
    }
    if (values->tone_filter != DSD_TONE_FILTER_OFF) {
        (void)dsd_tone_set_format_display(&values->tone_set, list, list_size);
    }
    return values->tone_filter;
}

static void
receive_summary_set(int kind, const dsd_receive_set* set, const char* empty, char* out, size_t capacity) {
    unsigned int count = 0;
    size_t used = 0;
    out[0] = '\0';
    for (unsigned int v = 0; v < 4096; v++) {
        if (!dsd_receive_set_contains(set, v)) {
            continue;
        }
        count++;
        if (count <= 6) {
            char value[16];
            (void)dsd_receive_value_format(kind, v, value, sizeof value);
            int n = DSD_SNPRINTF(out + used, capacity - used, "%s%s", used ? "/" : "", value);
            if (n < 0 || (size_t)n >= capacity - used) {
                return;
            }
            used += (size_t)n;
        }
    }
    if (count > 6) {
        DSD_SNPRINTF(out + used, capacity - used, " (+%u more)", count - 6);
    } else if (!count) {
        DSD_SNPRINTF(out, capacity, "%s", empty);
    }
}

void
dsd_scan_option_receive_summary(const dsd_scan_option_values* values, char* out, size_t capacity) {
    if (!out || !capacity) {
        return;
    }
    out[0] = '\0';
    size_t used = 0;
    static const char* const names[] = {"Slot", "DCC", "RAN", "NAC"};
    for (int kind = 0; values && kind < DSD_RECEIVE_FILTER_COUNT; kind++) {
        if (!(values->present & (DSD_SCAN_OPT_SLOT << kind))) {
            continue;
        }
        const dsd_receive_filter* filter = &values->receive.filters[kind];
        char allowed[64], blocked[64];
        receive_summary_set(kind, &filter->allow, "all known", allowed, sizeof allowed);
        receive_summary_set(kind, &filter->block, "none", blocked, sizeof blocked);
        const int written = DSD_SNPRINTF(out + used, capacity - used, "%s%s %s (allow %s; block %s)", used ? "; " : "",
                                         names[kind], filter->enabled ? "on" : "off", allowed, blocked);
        if (written < 0 || (size_t)written >= capacity - used) {
            return;
        }
        used += (size_t)written;
    }
    if (values && (values->present & DSD_SCAN_OPT_NAMES)) {
        DSD_SNPRINTF(out + used, capacity - used, "%sService names: %u", used ? "; " : "", values->receive.names.count);
    } else if (!used) {
        DSD_SNPRINTF(out, capacity, "%s", "Receive filters and names: default");
    }
}

void
dsd_scan_option_baseline_configured(const dsd_opts* opts, const dsd_state* state, dsd_scan_option_baseline* out) {
    if (!out) {
        return;
    }
    dsd_scan_mode_configured_receive(opts, state, &out->receive);
    dsd_scan_mode_configured_tone_policy(opts, state, &out->tone_filter, &out->tone_set);
}

int
dsd_scan_option_unreachable_names(const dsd_scan_option_values* values, const dsd_scan_option_baseline* baseline,
                                  char* out, size_t capacity) {
    dsd_scan_option_baseline policy;
    if (baseline) {
        policy = *baseline;
    } else {
        DSD_MEMSET(&policy, 0, sizeof(policy));
    }
    /* As a row's options apply (dsd_scan_mode_options()): each filter kind and the naming table it sets replace the
       configured ones, and an nfm row's tone policy the configured tone filter. */
    for (int kind = 0; values && kind < DSD_RECEIVE_FILTER_COUNT; kind++) {
        if (values->present & (DSD_SCAN_OPT_SLOT << kind)) {
            policy.receive.filters[kind] = values->receive.filters[kind];
        }
    }
    if (values && (values->present & DSD_SCAN_OPT_NAMES)) {
        policy.receive.names = values->receive.names;
    }
    if (values && (values->present & DSD_SCAN_OPT_TONE)) {
        policy.tone_filter = values->tone_filter;
        policy.tone_set = values->tone_set;
    }
    const int count =
        dsd_receive_names_unreachable(&policy.receive, policy.tone_filter, &policy.tone_set, out, capacity);
    DSD_SECURE_ZERO(&policy, sizeof(policy));
    return count;
}

void
dsd_scan_option_receive_summary_against(const dsd_scan_option_values* values, const dsd_scan_option_baseline* baseline,
                                        char* out, size_t capacity) {
    dsd_scan_option_receive_summary(values, out, capacity);
    /* Whole identifiers, ending in "..." when more are left out; the summary gives way to the note if both do not fit. */
    char names[96];
    if (out && capacity && dsd_scan_option_unreachable_names(values, baseline, names, sizeof names) > 0) {
        char note[sizeof names + 32];
        DSD_SNPRINTF(note, sizeof note, "; never shown (filtered out): %s", names);
        dsd_receive_note_append(out, capacity, note);
    }
}

int
dsd_scan_option_receive_differs(const dsd_scan_option_values* before, const dsd_scan_option_values* after) {
    const unsigned int b = before ? (before->present & DSD_SCAN_OPT_RECEIVE) : 0U;
    const unsigned int a = after ? (after->present & DSD_SCAN_OPT_RECEIVE) : 0U;
    if (a != b) {
        return 1;
    }
    if (!a) {
        return 0;
    }
    for (int kind = 0; kind < DSD_RECEIVE_FILTER_COUNT; kind++) {
        if ((a & (DSD_SCAN_OPT_SLOT << kind))
            && !dsd_receive_filter_equal(&before->receive.filters[kind], &after->receive.filters[kind])) {
            return 1;
        }
    }
    return (a & DSD_SCAN_OPT_NAMES) && !dsd_receive_names_equal(&before->receive.names, &after->receive.names);
}
