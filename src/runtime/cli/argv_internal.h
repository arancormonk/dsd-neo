// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*
 * The argv walk the structural check and the value pass share (issue #1037): argv_check.c reads the argv as the two
 * parser passes read it, and hands each value it finds, in argument order, to the value pass (argv_values.c).
 */
#ifndef DSD_NEO_SRC_RUNTIME_CLI_ARGV_INTERNAL_H
#define DSD_NEO_SRC_RUNTIME_CLI_ARGV_INTERNAL_H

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
    const char* value; /**< the value: the next element, the rest of a short cluster, or what follows `=` */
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

/** The message for a DSD_CLI_ARGV_TOO_LONG refusal, in the option's own words (argv_values.c). */
void dsd_cli_format_too_long(const dsd_cli_argv_check* chk, char* out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_RUNTIME_CLI_ARGV_INTERNAL_H */
