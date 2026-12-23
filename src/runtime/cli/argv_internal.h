// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * The argv walk the structural check and the value pass share (issue #1037): argv_check.c reads the argv as the two
 * parser passes read it, and hands each value it finds, in argument order, to the value pass (argv_values.c). The
 * parser's -2 installer (tyt_bp_install.c) is declared here too.
 */
#ifndef DSD_NEO_SRC_RUNTIME_CLI_ARGV_INTERNAL_H
#define DSD_NEO_SRC_RUNTIME_CLI_ARGV_INTERNAL_H

#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/cli.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** One value on the command line, as the parser will apply it. */
typedef struct {
    char option[48];   /**< canonical name ("-J", "--frame-log"); "" for an operand (an MBE file -r plays) */
    int owner_index;   /**< argv index of the option (of the operand itself for an operand) */
    int value_index;   /**< argv index of the element holding the value */
    const char* value; /**< the value: the next element, the rest of a short cluster, or what follows `=`; NULL for
                            an option whose value may be left out given without one (a bare `--config`), whose
                            value_index is then its own index */
    int attached;      /**< 1 when the value is inside the option's own element (`-Jfile`, `--name=value`) */
    int operand;       /**< 1 for an operand */
} dsd_cli_argv_occurrence;

/** The value pass's look at one value: 0 to go on, nonzero with the refusal set in @p out. */
typedef int (*dsd_cli_argv_visit_fn)(void* ctx, const dsd_cli_argv_occurrence* occ, dsd_cli_argv_check* out);

/** dsd_cli_check_argv()'s walk, handing each value to @p visit (NULL for the structural check alone). Values reach
 * @p visit in argument order; run it on an argv the structural check found sound, where every operand is a file -r
 * plays. */
dsd_cli_argv_status dsd_cli_argv_walk(int argc, char** argv, dsd_cli_argv_check* out, dsd_cli_argv_visit_fn visit,
                                      void* visit_ctx);

/** After the parser refused the value @p value of the key option @p option: when it begins or ends with a quote mark
 * (dsd_cli_quote_edge()), log the note dsd_cli_format_quote_note() words for the option (issue #1138). Never the value.
 */
void dsd_cli_note_quoted_value(const char* option, const char* value);

/** The message for a DSD_CLI_ARGV_TOO_LONG refusal, in the option's own words (argv_values.c). */
void dsd_cli_format_too_long(const dsd_cli_argv_check* chk, char* out, size_t out_size);

/** Nonzero when @p option is a numeric option the value pass checks (dsd_cli_parse_number_value()). */
int dsd_cli_is_number_option(const char* option);

/**
 * @p text as the numeric option @p option takes it, the one rule the value pass and the parser share (issue #1037
 * part 2): the parser's grammar for its kind (strtod for a real number, so leading blanks and hex floats still read;
 * strtol base 10 for a whole one), no trailing text, no range error, and then finite, nonzero only when normal (a
 * subnormal would serialise to text the runtime refuses), inside the option's range and representable in what holds
 * it. A --calc-cc-freq below 100000 is MHz, checked in Hz before rounding; *@p out keeps the value as written.
 *
 * @return 1 with *@p out set when it is taken; 0 when refused or @p option is no numeric option.
 */
int dsd_cli_parse_number_value(const char* option, const char* text, double* out);

/** The message for a DSD_CLI_ARGV_BAD_NUMBER refusal: "<opt> (argument N): must be <what it takes>", the position
 * left out when @p chk->index is 0 (argv_values.c). */
void dsd_cli_format_bad_number(const dsd_cli_argv_check* chk, char* out, size_t out_size);

/** The message for a DSD_CLI_ARGV_BAD_KEY refusal: "<opt> (argument N): must be <what the key takes>", the position
 * left out when @p chk->index is 0; for -S, a reason other than the spec's shape is said in the parser's fixed words,
 * "<opt> (argument N): <reason> (format bits:hex[:offset[:step]])". Never the value (argv_values.c). */
void dsd_cli_format_bad_key(const dsd_cli_argv_check* chk, char* out, size_t out_size);

/** The message for a DSD_CLI_ARGV_BAD_REFERENCE refusal: "<opt> (argument N): must be " DSD_KEY_PROFILE_REF_PHRASE, the
 * position left out when @p chk->index is 0. Never the value (argv_values.c). */
void dsd_cli_format_bad_reference(const dsd_cli_argv_check* chk, char* out, size_t out_size);

/** The message for a DSD_CLI_ARGV_BAD_PROFILE_NAME, DSD_CLI_ARGV_PROFILE_NEEDS_CONFIG,
 * DSD_CLI_ARGV_VALIDATE_OTHER_CONFIG or DSD_CLI_ARGV_CONFIG_ENV_TOO_LONG refusal, value-free, the position left out when @p chk->index is 0
 * (argv_values.c). */
void dsd_cli_format_profile_refusal(const dsd_cli_argv_check* chk, char* out, size_t out_size);

/** -2, the TYT Basic Privacy key (tyt_bp_install.c): @p text is parsed first, so a value -2 does not take changes
 * nothing and prints nothing (the caller refuses it). Then dsd_state::tyt_bp_key takes the key, tyt_bp arms it and the
 * notice says so (redacted unless @p show_keys). No other key field changes: the Hytera key (-H), a key file and the
 * talkgroup key autoload keep their own words, and none of them writes this one. The local copies are wiped on both
 * paths. Returns 1 when loaded, 0 when refused. */
int dsd_cli_install_tyt_bp(const char* text, int show_keys, dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_RUNTIME_CLI_ARGV_INTERNAL_H */
