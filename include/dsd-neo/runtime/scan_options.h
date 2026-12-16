// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

/** @file @brief Import-time scanner options. This is a restricted argument grammar, never a command. */
#ifndef DSD_NEO_RUNTIME_SCAN_OPTIONS_H
#define DSD_NEO_RUNTIME_SCAN_OPTIONS_H
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/** The lowest level, in whole dB, a row's or target's squelch takes (--squelch-db, --squelch, a session edit); the
 * range is -120..0, 0 = off (issue #899: deep enough for the CLI's -110 dB default and the frontends' -120 floor). The
 * diagnostics that state the range spell this number out. */
#define DSD_SCAN_ROW_SQUELCH_DB_MIN (-120)

enum {
    DSD_SCAN_OPT_FORCE = 1U << 0,
    DSD_SCAN_OPT_CRC = 1U << 1,
    DSD_SCAN_OPT_VOICE = 1U << 2,
    DSD_SCAN_OPT_QUALIFY = 1U << 3,
    DSD_SCAN_OPT_HOLD = 1U << 4,
    DSD_SCAN_OPT_BP = 1U << 5,
    DSD_SCAN_OPT_HYTERA = 1U << 6,
    DSD_SCAN_OPT_SCALAR = 1U << 7,
    DSD_SCAN_OPT_SCRAMBLER = 1U << 8,
    DSD_SCAN_OPT_HEX_FILE = 1U << 9,
    DSD_SCAN_OPT_DEC_FILE = 1U << 10,
    DSD_SCAN_OPT_GROUP = 1U << 11,
    /** The row decides DMR encrypted-audio muting (`mute_dmr`), applied on entry and restored on exit. Direct keys
     * (`-b`/`-H`/`-1`/`-R`) no longer set it: the vocoder's verdict plays what a key decrypts (issue #655). */
    DSD_SCAN_OPT_MUTE_DMR = 1U << 12,
    DSD_SCAN_OPT_DATA = 1U << 13,
    DSD_SCAN_OPT_ENC = 1U << 14,
    /** Direct option text mutes undecodable P25 audio; material-only sources do not. */
    DSD_SCAN_OPT_MUTE_P25 = 1U << 15,
    /** Prefer learned P25 control-channel candidates (-^). */
    DSD_SCAN_OPT_P25_CANDIDATES = 1U << 16,
    DSD_SCAN_OPT_DMR_MAP = 1U << 17,
    DSD_SCAN_OPT_CLEAR_KEYS = 1U << 18,
    DSD_SCAN_OPT_KEY_PROFILE_REF = 1U << 19,
    /** The row caps how long one scan-target visit may last (issue #507). */
    DSD_SCAN_OPT_MAX_VISIT = 1U << 20,
    /** The row sets its own squelch threshold (--squelch-db, issue #521). */
    DSD_SCAN_OPT_SQUELCH = 1U << 21,
    /** The analog row sets its own channel width (--nfm-bandwidth-hz on nfm, --am-bandwidth-hz on am; issue #526). */
    DSD_SCAN_OPT_BANDWIDTH = 1U << 22,
    /** The nfm row sets its own CTCSS/DCS receive policy (--tone-allow, --tone-block or --no-tone-filter: one
     * option in three spellings, issue #527). */
    DSD_SCAN_OPT_TONE = 1U << 23,
    DSD_SCAN_OPT_SLOT = 1U << 24,
    DSD_SCAN_OPT_DCC = 1U << 25,
    DSD_SCAN_OPT_RAN = 1U << 26,
    DSD_SCAN_OPT_NAC = 1U << 27,
    DSD_SCAN_OPT_NAMES = 1U << 28,
    DSD_SCAN_OPT_RECEIVE = DSD_SCAN_OPT_SLOT | DSD_SCAN_OPT_DCC | DSD_SCAN_OPT_RAN | DSD_SCAN_OPT_NAC
        | DSD_SCAN_OPT_NAMES,
    DSD_SCAN_OPT_DIRECT = DSD_SCAN_OPT_BP | DSD_SCAN_OPT_HYTERA | DSD_SCAN_OPT_SCALAR | DSD_SCAN_OPT_SCRAMBLER,
    DSD_SCAN_OPT_FILES = DSD_SCAN_OPT_HEX_FILE | DSD_SCAN_OPT_DEC_FILE
};

/** Key-file path capacity, matching the legacy keys_hex_csv/keys_dec_csv column limit (CSV_IMPORT_PATH_MAX). */
#define DSD_SCAN_OPTIONS_KEY_PATH_MAX   2048
/** Group-file path capacity; must equal the capacity of dsd_opts::group_in_file, which it overrides. */
#define DSD_SCAN_OPTIONS_GROUP_PATH_MAX 1024

/** Nonsecret overrides copied into runtime/frontend scan scopes. A field is meaningful only when its
 * DSD_SCAN_OPT_* bit is set in `present`. Direct option text (DSD_SCAN_OPT_MUTE_P25) always mutes undecodable P25 audio,
 * as the CLI switch does, so it carries no value here. A field or switch added here must be added to the trunk scan's
 * comparison of two rows of one target id (`k_scan_option_columns` in src/engine/trunk_scan.c, issue #697) and to its
 * flip test, or two rows differing in it would merge into one target silently; `present` stays the first member. */
typedef struct {
    uint32_t present;
    int force;
    int strict_crc;
    int voice_only;
    int qualify_ms;
    int hold_ms;
    /** 0 = explicit per-row disable */
    int max_visit_ms;
    /** Whole dB from DSD_SCAN_ROW_SQUELCH_DB_MIN to 0 in the rtl_sql convention; 0 = explicit per-row off. The LEVEL
     * value. */
    int squelch_db;
    /** The row's squelch mode (dsd_squelch_mode): LEVEL (squelch_db, --squelch-db or --squelch <dB>), AUTO
     * (--squelch auto[+N], nfm and am rows and targets only) or NOISE (--squelch noise[+N], nfm rows and targets only),
     * whose margin or threshold is squelch_margin_db. */
    int squelch_mode;
    int squelch_margin_db;
    /** Full RF channel width in Hz for the row's analog demodulator (runtime/analog_channel.h ranges). */
    int channel_bw_hz;
    /** The analog demodulator (dsd_analog_demod) channel_bw_hz is a width of: DSD_ANALOG_DEMOD_FM for
     * --nfm-bandwidth-hz, DSD_ANALOG_DEMOD_AM for --am-bandwidth-hz. Meaningful with DSD_SCAN_OPT_BANDWIDTH only. */
    int channel_bw_kind;
    /** The row's tone policy (dsd_tone_filter_mode; OFF for --no-tone-filter, the explicit row disable). */
    int tone_filter;
    /** Its list: every entry a supported tone or code, held once (core/analog_tone.h); empty with --no-tone-filter. */
    dsd_tone_set tone_set;
    dsd_receive_policy receive;
    int mute_dmr;
    int tune_data_calls;
    int tune_enc_calls;
    char group_file[DSD_SCAN_OPTIONS_GROUP_PATH_MAX];
    /** Empty with DSD_SCAN_OPT_DMR_MAP set explicitly clears the row mapping. */
    char dmr_map_file[DSD_SCAN_OPTIONS_KEY_PATH_MAX];
    char key_profile_ref[64];
} dsd_scan_option_values;

/** Compact display summary of row-local receive filters and names. */
void dsd_scan_option_receive_summary(const dsd_scan_option_values* values, char* out, size_t capacity);
int dsd_scan_option_receive_differs(const dsd_scan_option_values* before, const dsd_scan_option_values* after);

/** The configured policies a row's options run over: the receive policy and the analog tone filter (issue #637). */
typedef struct dsd_scan_option_baseline {
    dsd_receive_policy receive;
    int tone_filter; /* dsd_tone_filter_mode */
    dsd_tone_set tone_set;
} dsd_scan_option_baseline;

/** The configured policies, not a scan row's (dsd_scan_mode_configured_receive(), _configured_tone_policy()). */
void dsd_scan_option_baseline_configured(const dsd_opts* opts, const dsd_state* state, dsd_scan_option_baseline* out);
/** The name rules a row leaves unreachable (dsd_receive_names_unreachable()) when its options @p values (NULL: none)
 * run over @p baseline (NULL: none, judging the row's own alone): each filter kind and the naming table the row sets
 * replace the configured ones, and its tone policy the configured tone filter, as the row's options apply. */
int dsd_scan_option_unreachable_names(const dsd_scan_option_values* values, const dsd_scan_option_baseline* baseline,
                                      char* out, size_t capacity);
/** dsd_scan_option_receive_summary(), with "; never shown (filtered out): DCC 7" when the row leaves names
 * unreachable over @p baseline (dsd_scan_option_unreachable_names()). */
void dsd_scan_option_receive_summary_against(const dsd_scan_option_values* values,
                                             const dsd_scan_option_baseline* baseline, char* out, size_t capacity);

/** Parsed import metadata. Wipe after materializing; never publish this object to a frontend. */
typedef struct {
    dsd_scan_option_values values;
    unsigned int receive_seen; /* parser bookkeeping, never part of the live policy */
    uint64_t bp;
    uint64_t scalar;
    uint64_t hytera[4];
    unsigned int hytera_digits;
    char hex_file[DSD_SCAN_OPTIONS_KEY_PATH_MAX];
    char dec_file[DSD_SCAN_OPTIONS_KEY_PATH_MAX];
} dsd_scan_options;

/** Parse and validate against a dsd_scan_mode value and conventional/trunk context.
 * Empty text inherits everything. Protocol-specific options require a declared mode.
 * On failure out is unchanged; error contains only fixed option names and explanations.
 * Single/double quotes group arguments; backslashes are literal. No CSV comma escaping. */
int dsd_scan_options_parse(const char* text, unsigned int mode, int conventional, dsd_scan_options* out, char* error,
                           size_t error_size);

/** Visit file operands using the scoped-option tokenizer and registry. Offsets
 * cover the complete operand token, or the complete option token for --name=value.
 * In the latter case prefix is the canonical option name followed by '='.
 * Strings expire on callback return. No direct key operands are exposed.
 * Returns -1 on malformed input or callback failure; callbacks may precede failure. */
typedef int (*dsd_scan_option_file_cb)(void* context, const char* option, const char* path, size_t offset,
                                       size_t length, int includes_option);
int dsd_scan_options_visit_files(const char* text, void* context, dsd_scan_option_file_cb callback);

/** Spreadsheet-quoted options cells (issue #637). A spreadsheet saves a cell that holds a double quote wrapped in
 * double quotes, each quote inside doubled (RFC 4180): `"--dcc-name ""7=St Mary's"""`. @p legacy is the cell as its
 * loader has always read it (a trunk-scan target's without one pair of outer quotes, a channel-map row's as split);
 * @p content (@p length bytes), when not NULL, is the inside of a cell wrapped in double quotes. The cell reads as
 * spreadsheet quoting, its content with each doubled quote read as one, only when every quote in @p content is doubled
 * and @p legacy parses for no row class; any other cell keeps its legacy reading, so a cell accepted before keeps its
 * meaning and the reading never depends on the row's mode. */
int dsd_scan_options_cell_csv_quoted(const char* legacy, const char* content, size_t length);
/** dsd_scan_options_parse() of the cell as it reads (dsd_scan_options_cell_csv_quoted()). */
int dsd_scan_options_parse_cell(const char* legacy, const char* content, size_t length, unsigned int mode,
                                int conventional, dsd_scan_options* out, char* error, size_t error_size);
/** dsd_scan_options_visit_files() of the cell as it reads. Offsets are into @p content when the cell reads as
 * spreadsheet quoting (@p csv_quoted, when not NULL, says which) and cover the operand's doubled quotes; otherwise
 * into @p legacy. */
int dsd_scan_options_visit_cell_files(const char* legacy, const char* content, size_t length, void* context,
                                      dsd_scan_option_file_cb callback, int* csv_quoted);
/** dsd_scan_options_visit_cell_files() that says why it refuses the cell's own text (issue #1037 B4): @p error (when
 * not NULL) gets the parser's words for the first option it refuses, "<option>: <reason>" as dsd_scan_options_parse()
 * says it, never a value; "" when it takes the cell or a callback refused. */
int dsd_scan_options_visit_cell_files_reason(const char* legacy, const char* content, size_t length, void* context,
                                             dsd_scan_option_file_cb callback, int* csv_quoted, char* error,
                                             size_t error_size);

/** Whether a row's options cell lost the rest of a tone list to a comma (issue #527). The CSV splitters end a cell at
 * every unquoted comma, so `--tone-allow 100.0,67.0` reaches dsd_scan_options_parse() as `--tone-allow 100.0` and
 * leaves `67.0` in the field after the cell. @p options is the cell, @p next the raw field after it (NULL when the row
 * has none) and @p next_past_header whether that field lies past the header's columns, where nothing reads it.
 * A cell that ends with a --tone-allow/--tone-block list is refused when the field after it goes on with it: any
 * text past the header, or, in one of the file's own columns, a field that can only be the rest of a list -- one run
 * of '/'-separated entries with no space in it, starting with a supported CTCSS tone or DCS code ("67.0",
 * "67.0/D023N"), alone or followed by a row option's switch, the rest of the cell the comma cut off too ("67.0
 * --squelch-db -60"). An RTL gain, and any other name with a space in it ("100 Main St", "D023 Repeater"), are that
 * column's own; a one-word name that is itself a supported tone or code ("100") reads as the list's rest.
 * A receive filter list (--slot/dcc/ran/nac-allow or -block, issue #637) is judged the same way, by the values that
 * filter takes ("370", "4/7"); a service name (--*-name) only past the header, since the rest of a name cannot be told
 * from a column's own text.
 * Returns 1 with "--tone-allow: use / between entries, not commas" in @p error when refused, else 0. Never echoes the
 * cell or the field. */
int dsd_scan_options_tone_list_split(const char* options, const char* next, int next_past_header, char* error,
                                     size_t error_size);

/** The DSD_SCAN_OPT_* fields a row of class @p mode (dsd_scan_mode) may set in its `options` cell: the fields of every
 * switch dsd_scan_options_parse() takes on that class, the conventional-only ones only when @p conventional. */
uint32_t dsd_scan_options_fields_for_mode(unsigned int mode, int conventional);

/** Hold a row's channel width (DSD_SCAN_OPT_BANDWIDTH) to the DSP rate it would run at, for the
 * demodulator its class @p mode uses. Returns 0 when the row carries no width, @p rate_hz is not known
 * (<= 0) or the width fits; otherwise -1 with dsd_analog_width_check()'s message, which names the width,
 * the rate, the widest width that rate fits and the fix. The width's range was checked when it parsed. */
int dsd_scan_option_width_check(unsigned int mode, const dsd_scan_option_values* values, int rate_hz, char* error,
                                size_t error_size);

/** A row's own tone policy (DSD_SCAN_OPT_TONE, issue #527) as the import previews show it: returns its
 * dsd_tone_filter_mode (OFF for --no-tone-filter) and writes its list as displayed
 * (dsd_tone_set_format_display(): "100.0 Hz/D023N", the entries past the room counted) to @p list, "" for OFF.
 * Returns -1 with "" when the row runs the configured policy (@p values NULL or without the option). @p list must
 * hold at least 24 bytes. */
int dsd_scan_option_tone_summary(const dsd_scan_option_values* values, char* list, size_t list_size);
#ifdef __cplusplus
}
#endif
#endif
