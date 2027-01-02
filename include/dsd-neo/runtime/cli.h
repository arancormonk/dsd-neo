// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief CLI surface for parsing args/env into dsd_opts/dsd_state.
 *
 * For high-level startup orchestration (config discovery/one-shots/interactive
 * bootstrap decisions), see `include/dsd-neo/runtime/bootstrap.h`.
 */
#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_CLI_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_CLI_H_H

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dsd_fp_mode_scope;

/** Return codes for dsd_parse_args. */
#define DSD_PARSE_CONTINUE 0
#define DSD_PARSE_ONE_SHOT 1
#define DSD_PARSE_ERROR    2

/**
 * @brief Parse CLI arguments and environment into opts/state.
 *
 * Populates opts/state, compacts argv for downstream processing, and handles
 * one-shot helpers (calculators/listings). Returns DSD_PARSE_ONE_SHOT when a
 * one-shot was executed and DSD_PARSE_ERROR when an error occurred. When
 * returning ONE_SHOT or ERROR, out_exit_rc (when non-NULL) receives the desired
 * process exit code.
 *
 * A direct call continues the current session: it clears none of the session's
 * environment overrides (dsd_runtime_bootstrap() starts a fresh session), so an
 * earlier direct parse's settings stay unless this one sets them again; a
 * --calc-lcn run leaves its --calc-* settings there but never a calculator CSV.
 * On every successful return (CONTINUE or ONE_SHOT) it publishes the runtime
 * config its options set (dsd_neo_config_init_checked()), so the caller reads
 * what it parsed; a config that cannot be published is DSD_PARSE_ERROR, exit 1.
 * It loads no config file and runs none of the bootstrap's print or validate
 * actions (issue #1037).
 *
 * @param argc Argument count.
 * @param argv Argument vector.
 * @param opts Decoder options to populate.
 * @param state Decoder state to populate.
 * @param out_argc [out] Effective argc after compaction (may be NULL).
 * @param out_exit_rc [out] Process exit code when returning ONE_SHOT or ERROR (may be NULL).
 * @return DSD_PARSE_CONTINUE to run decoder; DSD_PARSE_ONE_SHOT when handled; DSD_PARSE_ERROR on failure.
 */
int dsd_parse_args(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* out_argc, int* out_exit_rc);

/**
 * @brief Compact argv in-place by removing recognized long options.
 *
 * Removes runtime long options (including `--config` and related flags) so that
 * short-option parsing can be handled by `getopt()` without tripping on unknown
 * `--*` tokens. Then moves every short option, with its separate value, ahead of
 * the operands, in order (getopt's `--`, when one is reached as no value, stays
 * between them), so every getopt reads all options and -r's files are the suffix
 * (issue #1037). In place, allocation-free. Always keeps `argv[0]` as the program
 * name and terminates the resulting argv list with a NULL pointer.
 *
 * @param argc Argument count.
 * @param argv Argument vector (modified in-place).
 * @return New effective argc (including argv[0]).
 */
int dsd_cli_compact_args(int argc, char** argv);

/**
 * @brief Nonzero when @p arg is an option whose separate value may be any text.
 *
 * An API token (`--api-token`), its file (`--api-token-file`), an Rdio API key
 * (`--rdio-api-key`), a profile name (`--profile`), a key profile reference
 * (`--key-profile-ref`), a trunk-scan target id (`--trunk-scan-hold`) or a CSV file
 * to read (`--dmr-chan-overrides`, `--dmr-tg-key-csv`, `--p25-bandplan`, `--src-csv`)
 * can read like an option of its own ("--print-config", "--trunk-scan"). The parser
 * and dsd_cli_compact_args() take such a value whatever it starts with, and the
 * structural check (dsd_cli_check_argv()) lets an option's name stand as it; a
 * pre-scan of the raw argv steps over it, and over every other long option's value,
 * by dsd_cli_long_option_span(). The value pass (dsd_cli_check_values()) then refuses a
 * key profile reference that is no reference, an option's name among them.
 */
int dsd_cli_option_takes_free_value(const char* arg);

/** @brief How the parser reads a long option's value (dsd_cli_long_option_arity()). */
typedef enum {
    DSD_CLI_LONG_UNKNOWN = 0,         /**< not a long option the parser knows */
    DSD_CLI_LONG_ALONE = 1,           /**< takes no separate value: a switch, or its "--name=value" form */
    DSD_CLI_LONG_NEXT = 2,            /**< takes the next argument, whatever it is */
    DSD_CLI_LONG_NEXT_NON_OPTION = 3, /**< takes the next argument unless that starts with '-' */
} dsd_cli_long_arity;

/**
 * @brief How the parser reads the long option @p arg, from the same tables dsd_cli_compact_args() steps by.
 *
 * A frontend that builds an argv around options a user typed walks them with this and
 * dsd_cli_short_option_takes_value(), so it reads each token as an option or as a value exactly as the decoder will.
 */
dsd_cli_long_arity dsd_cli_long_option_arity(const char* arg);

/**
 * @brief How many elements of @p argv the long option at @p argv[@p i] spans as the parser reads it: 2 when it takes
 * the next element as its value (dsd_cli_long_option_arity()), 1 when it takes none there, 0 when it is no long option
 * the parser knows (or @p i is out of range).
 *
 * Every pass over the raw argv (bootstrap's pre-parse and inherited-trunk-scan check, the one-shot check) steps by it,
 * so no option's value is ever read as an option of its own: `--rdio-api-key --print-config` is a key (issue #931).
 */
int dsd_cli_long_option_span(int argc, char** argv, int i);

/**
 * @brief Nonzero when the DSD_CLI_LONG_NEXT_NON_OPTION option @p arg does without its value (`--config`,
 * `--validate-config`, which then read the default path); every other such option needs one, and the parser refuses it
 * without (issue #899). 0 for any other argument.
 */
int dsd_cli_long_option_value_optional(const char* arg);

/** @brief The getopt option string the parser reads short options with. */
const char* dsd_cli_short_options(void);

/** @brief Nonzero when the short option @p letter takes a value (attached, or else the next argument). */
int dsd_cli_short_option_takes_value(char letter);

/** @brief What dsd_cli_check_argv() found wrong with an argv's structure (issue #1037). */
typedef enum {
    DSD_CLI_ARGV_OK = 0,
    DSD_CLI_ARGV_MISSING_VALUE,  /**< the option at index takes a value and has none */
    DSD_CLI_ARGV_EMPTY_PROFILE,  /**< `--profile ""` */
    DSD_CLI_ARGV_COLLISION,      /**< the option at index takes a value, and the next argument is an option */
    DSD_CLI_ARGV_MALFORMED,      /**< a known option at index spelled as the parser does not take it (`--name=` form) */
    DSD_CLI_ARGV_TAKES_NO_VALUE, /**< a switch at index given `=value` */
    DSD_CLI_ARGV_UNKNOWN_LONG,   /**< the `--word` at index is no option the parser knows */
    DSD_CLI_ARGV_UNKNOWN_SHORT,  /**< the short option letter in the cluster at index is none the parser knows */
    DSD_CLI_ARGV_OPERAND,        /**< the argument at index is no option or value, and no -r plays files */
    /* Values (dsd_cli_check_values(), issue #1037 part 2): */
    DSD_CLI_ARGV_EMPTY_VALUE,   /**< the option at index was given "" for a value it needs (or an empty -r file) */
    DSD_CLI_ARGV_DASH_PATH,     /**< a file or folder value starting with '-' (write ./-name); -i/-o take '-' alone */
    DSD_CLI_ARGV_CONTROL_BYTE,  /**< a file, folder, -o or -M value holding a control character */
    DSD_CLI_ARGV_TOO_LONG,      /**< a value longer than the option holds; detail says which wording */
    DSD_CLI_ARGV_BAD_OUTPUT,    /**< an -o value that is no output; detail is the dsd_output_spec_status */
    DSD_CLI_ARGV_BAD_IDENTITY,  /**< an -X value that is not eleven hex digits */
    DSD_CLI_ARGV_BAD_NUMBER,    /**< a numeric option's value outside what it takes (its range, finite, its type) */
    DSD_CLI_ARGV_CALC_UNPAIRED, /**< a --calc-* setting on a command line with no --calc-lcn value */
    /* Structure, appended so no value above is renumbered (issue #1037 part 2): */
    DSD_CLI_ARGV_NO_PLAYBACK_FILE, /**< -r (at index, the first one) with no file to play */
    /* Values, appended (issue #1037 part 2, B1): */
    DSD_CLI_ARGV_BAD_KEY, /**< a DMR vendor key (-5 -! -@ -9 -A -2 -S) its option does not take; for -S, detail is the
                               dsd_static_ks_reason */
    /* Values, appended (issue #1037 part 2, B4): */
    DSD_CLI_ARGV_BAD_REFERENCE, /**< a --key-profile-ref value outside the reference grammar
                                     (<dsd-neo/runtime/key_profile_ref.h>), "" included */
    /* Profiles, appended (issue #1043): */
    DSD_CLI_ARGV_BAD_PROFILE_NAME,      /**< a --profile name no [profile.NAME] section can have: longer than 55 bytes,
                                             ending in ASCII white space, or holding ']' or a line feed */
    DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG,  /**< --profile (the last, at index) on a command line that loads no config:
                                             no --config and no DSD_NEO_CONFIG (dsd_cli_check_profile_source()) */
    DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG, /**< --validate-config PATH (at index) with --profile, PATH not written as the
                                             config path the profile loads from is, or that config the default one */
    DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG,   /**< the config path the start loads is DSD_NEO_CONFIG's, and it is longer than
                                             a start keeps (1023 bytes; index 0) */
    /* Values, appended: */
    DSD_CLI_ARGV_WINDOW_NOT_ALONE, /**< `--frontend gui`, which dsd-neo takes only as the whole command line, before the
                                        parser: it opens the desktop window, a program with settings of its own */
} dsd_cli_argv_status;

/** @brief dsd_cli_check_argv()'s verdict: never a raw argument's text, only its index and a name from the tables. */
typedef struct {
    dsd_cli_argv_status status;
    int index;  /**< argv index of the argument at fault; 0 when OK */
    int detail; /**< what the status needs besides (the -o refusal, the too-long wording, the -S reason); 0 otherwise */
    char option[48]; /**< the option's canonical name ("-J", "--frame-log"), or "" when only the index is safe */
    int quote_edge;  /**< DSD_CLI_ARGV_BAD_KEY: dsd_cli_quote_edge() of the refused value; 0 otherwise */
} dsd_cli_argv_check;

/** @brief Where a value carries a quote mark the shell passed on as text (issue #1138). */
enum {
    DSD_CLI_QUOTE_NONE = 0,
    DSD_CLI_QUOTE_LEADING = 1,  /**< it begins with ' or " */
    DSD_CLI_QUOTE_TRAILING = 2, /**< it ends with one (and does not begin with one) */
};

/** @brief DSD_CLI_QUOTE_LEADING or DSD_CLI_QUOTE_TRAILING when @p value begins or ends with an ASCII ' or ", else
 * DSD_CLI_QUOTE_NONE (NULL and "" included). */
int dsd_cli_quote_edge(const char* value);

/**
 * @brief Check the structure of @p argv as the parser will read it, before anything runs (issue #1037).
 *
 * Pure: no I/O, no globals, no getopt. It reads the long options as the long pre-scan does (by the arity tables,
 * from argv[1] until a `--` that is no long option's value) and the rest as getopt does (a value letter takes the
 * rest of its cluster or the next argument, which may be that `--`; the first `--` reached as no value ends options),
 * and finds, in argument order: a missing value (`-J` last; a `NEXT_NON_OPTION` option followed by a word starting
 * with '-'; `--profile ""`), an option where a value belongs (the next argument of a short value slot, or of a long
 * one that is no free-value option, is a supported long option), a known option in a form the parser does not take
 * (`--frame-log=x`, `--no-slot-filter=`, a non-canonical `--airspy-` spelling, `--config=`), an unknown option, and
 * then an operand when no `-r` plays files, then `-r` with no file to play (DSD_CLI_ARGV_NO_PLAYBACK_FILE, at the
 * first `-r`; `-r --` too). An unknown `--word` in a value slot stays a value. A structural refusal comes before any
 * value refusal, any notice, the config, any output opened and any one-shot (`-r -h` and `-r --print-config` are
 * refused).
 *
 * @return @p out->status (DSD_CLI_ARGV_OK when the argv is sound); @p out may be NULL.
 */
dsd_cli_argv_status dsd_cli_check_argv(int argc, char** argv, dsd_cli_argv_check* out);

/**
 * @brief The message for a refusal @p chk (value-free) into @p out; "" for DSD_CLI_ARGV_OK.
 * @return 1 when the parser also prints the usage for it (an unknown option, a missing short value), else 0.
 */
int dsd_cli_format_argv_refusal(const dsd_cli_argv_check* chk, char* out, size_t out_size);

/**
 * @brief The line said after the refusal @p chk of @p argv when a quote mark reached dsd-neo as text (issue #1138), as
 * Windows cmd passes a single quote on: for an unexpected operand, the first argument of @p argv that begins or ends
 * with one, by its position; for a refused key value (DSD_CLI_ARGV_BAD_KEY) that does, by the option. Never the text.
 * @p argv is the command line as given, before compaction. Pure.
 * @return 1 with the note in @p out, else 0 and "" (no note for any other refusal).
 */
int dsd_cli_format_quote_note(int argc, char** argv, const dsd_cli_argv_check* chk, char* out, size_t out_size);

/**
 * @brief Check the values of a structurally sound @p argv (dsd_cli_check_argv() first) as far as the argv alone
 * decides them, before anything runs (issue #1037 part 2).
 *
 * Pure, as dsd_cli_check_argv(): every value is visited in argument order as the parser will apply it (a separate
 * value, the rest of a short cluster, what follows `=` in a supported `--name=value` form, each file -r plays), and the
 * first refused is reported. It checks: a file or folder value (empty, starting with '-' -- write `./-name` --,
 * holding a control character, longer than its option holds); -i and -o ('-' alone is stdin and stdout, any other
 * value starting with '-' refused, a control character refused; -o only the outputs dsd_output_spec_classify()
 * accepts); a short option's empty value; -X (exactly 11 hex digits); -M (a control character, its size); the sizes
 * of --trunk-scan-hold, --rdio-api-url and --api-token; a lone .ini argument as --config's value; and every
 * occurrence of the numeric options -t, -s, -B, the P25 timing options, --input-level-warn-db, --auto-ppm-snr and
 * the --calc-* settings (DSD_CLI_ARGV_BAD_NUMBER: a finite number of the option's type inside its range, an empty or
 * subnormal one refused; the parser applies the same rule); and a --calc-step, --calc-cc-freq, --calc-cc-lcn or
 * --calc-start-lcn with no --calc-lcn value on the same line (DSD_CLI_ARGV_CALC_UNPAIRED: only that calculator reads
 * them); and every occurrence of the DMR vendor keys -5, -!, -@, -9, -A, -2 and -S (DSD_CLI_ARGV_BAD_KEY: the grammar
 * of <dsd-neo/crypto/vendor_key_grammar.h>, which their loaders parse with, so an earlier valid key is never replaced
 * by a line that also holds a bad one); and every --key-profile-ref, either form (DSD_CLI_ARGV_BAD_REFERENCE: the
 * grammar of <dsd-neo/runtime/key_profile_ref.h>, "" refused); and every --profile (DSD_CLI_ARGV_BAD_PROFILE_NAME: a
 * name no [profile.NAME] section can have, longer than 55 bytes, ending in ASCII white space, or holding ']' or a line
 * feed; issue #1043); and `--frontend gui` in either form (DSD_CLI_ARGV_WINDOW_NOT_ALONE: dsd-neo opens the desktop
 * window for it before it gets here, when nothing else is on the line). The walk goes on past a refused value, so whichever of the first refused value
 * and the first unpaired setting comes first in the line is reported; a structural refusal comes before both. Nothing
 * else: any other number, a choice, any other key or another long option's empty value is the parser's to refuse, so
 * DSD_CLI_ARGV_OK does not mean the parser will accept the line. A lone `.ini` argument (bootstrap's config shortcut) is checked as --config's value
 * only by dsd_runtime_check_start_argv() and the bootstrap, which hand it here as `--config PATH`; given here as it is,
 * it is a stray word for dsd_cli_check_argv().
 *
 * @return @p out->status (DSD_CLI_ARGV_OK when every value passes); @p out may be NULL.
 */
dsd_cli_argv_status dsd_cli_check_values(int argc, char** argv, dsd_cli_argv_check* out);

/**
 * @brief Check where the --profile of a sound @p argv (dsd_cli_check_argv() and dsd_cli_check_values() first) reads
 * its profile from, as the bootstrap will (issue #1043).
 *
 * Pure but for @p config_env, the value of DSD_NEO_CONFIG the start would read (NULL or "" for none; a pre-check reads
 * it with dsd_env_copy_below(DSD_ENV_LAYER_SESSION, ...), as the session it would start sees it). Only a command line
 * that selects a profile (a --profile value) is checked: with no --config (bare or with a path) and no @p config_env
 * it is refused as DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG, at the last --profile; and a --validate-config PATH is refused as
 * DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG unless PATH is byte for byte the path the config loads from as written (the last
 * --config value, else @p config_env), so the validation reads the files the profile was loaded from; a profile loaded
 * from the default config takes a bare --validate-config only. The options are read by their arity, so a --config that
 * is another option's value (`--profile --config`) requests nothing. Before both, with or without a profile: when the
 * start would load DSD_NEO_CONFIG's path (no --config value) and @p config_env_too_long says it is longer than a
 * start keeps, DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG (a cut path would name another file).
 *
 * @return @p out->status (DSD_CLI_ARGV_OK when it passes); @p out may be NULL.
 */
dsd_cli_argv_status dsd_cli_check_profile_source(int argc, char** argv, const char* config_env, int config_env_too_long,
                                                 dsd_cli_argv_check* out);

/**
 * @brief dsd_cli_check_profile_source() with DSD_NEO_CONFIG as the session a start runs reads it: below the session
 * layer, which the bootstrap clears first (dsd_env_copy_below()), so a frontend's start check and the bootstrap judge
 * the same value, and the running session's own overrides are neither read nor touched (issue #1043). It does not
 * judge the value's length (the start refuses one too long; the apps never set it): a decided limit.
 */
dsd_cli_argv_status dsd_cli_check_start_profile_source(int argc, char** argv, dsd_cli_argv_check* out);

/**
 * @brief Nonzero when a value from the command line may be printed in a diagnostic: it holds only printable ASCII
 * ("" included) and does not start with '-', so it can be no option the command line swallowed (an attached key, an
 * `--api-token=` token) and no control sequence. Decide on the whole original value, before splitting or converting it.
 */
int dsd_cli_value_is_printable(const char* value);

/**
 * @brief Check @p argv's structure (dsd_cli_check_argv()) and then its values (dsd_cli_check_values()); when it is
 * refused, log the message (and the usage where the parser prints it) and set *@p out_exit_rc to 1.
 * @return 1 when refused, 0 when the argv is sound.
 */
int dsd_cli_refuse_malformed_argv(int argc, char** argv, int* out_exit_rc);

/** @brief Print the CLI usage/help text. */
void dsd_cli_usage(void);

/** @brief Has the usage text name --systems, --system and --list-systems, for a program that takes them: they are the
 * program's own, and unknown to the parser. */
void dsd_cli_usage_with_systems(void);

/**
 * @brief Run the DMR TIII LCN calculator one-shot utility.
 *
 * Parses frequencies from a CSV file and emits an LCN mapping to stdout.
 * Uses environment variables for optional configuration:
 *   - DSD_NEO_DMR_T3_STEP_HZ: Override inferred channel step
 *   - DSD_NEO_DMR_T3_CC_FREQ: Anchor CC frequency
 *   - DSD_NEO_DMR_T3_CC_LCN: Anchor CC LCN
 *   - DSD_NEO_DMR_T3_START_LCN: Starting LCN when no anchor
 *
 * @param path Path to CSV file containing frequencies, as the user wrote it (`~` and `$NAME` expanded once).
 * @return 0 when the map was printed; 1 when the file cannot be opened or read, or no runtime config can be
 *         published to read the settings from; 2 when it holds no frequency; 3 for
 *         an unusable setting (checked before the file is opened), a half anchor, or a map off the grid or outside
 *         1..4094. Nothing is printed on stdout unless it returns 0.
 */
int dsd_cli_calc_dmr_t3_lcn_from_csv(const char* path);

/**
 * @brief dsd_cli_calc_dmr_t3_lcn_from_csv() of a path already expanded (dsd_path_resolve_user_read_file()), opened as
 * it is: `~` and `$NAME` in @p resolved are part of the name (issue #1037), so the file read is the one resolved.
 */
int dsd_cli_calc_dmr_t3_lcn_from_resolved(const char* resolved);

/** @brief Resolve DSD_NEO_FTZ_DAZ into the run's floating-point mode and apply it to the calling (decoder) thread;
 * see <dsd-neo/runtime/fp_mode.h>. Called once at the start of each run, before any stream or watchdog thread.
 * @p caller (may be NULL) keeps the thread's own MXCSR: dsd_runtime_fp_mode_scope_leave() puts it back when the run
 * returns. */
void dsd_bootstrap_apply_fp_mode(struct dsd_fp_mode_scope* caller);
/** @brief Select default audio output device when not explicitly set. */
void dsd_bootstrap_choose_audio_output(dsd_opts* opts);
/** @brief Select default audio input device when not explicitly set. */
void dsd_bootstrap_choose_audio_input(dsd_opts* opts);
/** @brief Run the interactive bootstrap wizard when no CLI args/config are present.
 * @return 0, or -1 when the setup stopped (a channel map that failed to import): the start is refused. */
int dsd_bootstrap_interactive(dsd_opts* opts, dsd_state* state);

/** Who has something to show with the setup's first question. */
typedef struct {
    void (*before)(void* user);   /**< right before it, behind the banner and the setup's introduction */
    void (*answered)(void* user); /**< somebody typed an answer, after @c before; once. The end of the input is none */
    void* user;
} dsd_bootstrap_first_question;

/** @brief Has the next dsd_bootstrap_interactive() call @p hook, until NULL is given. On the thread that asks. */
void dsd_bootstrap_on_first_question(const dsd_bootstrap_first_question* hook);

/** @brief Print @p question and read the answer, a line without its end, as the setup does. What does not fit @p buf is
 * dropped. @return @p buf, or NULL at the end of the input. */
char* dsd_bootstrap_ask_line(const char* question, char* buf, int size);

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_CLI_H_H */
