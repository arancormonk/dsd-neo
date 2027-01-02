// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Runtime bootstrap orchestration for the CLI frontend.
 */
#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_BOOTSTRAP_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_BOOTSTRAP_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Return codes for dsd_runtime_bootstrap (not process exit codes). */
#define DSD_BOOTSTRAP_CONTINUE 0
#define DSD_BOOTSTRAP_EXIT     1
#define DSD_BOOTSTRAP_ERROR    2

/**
 * @brief Orchestrate startup policy for the CLI frontend.
 *
 * Handles user config discovery/loading, CLI parsing/compaction, env mapping,
 * one-shot flows, and interactive bootstrap decisions.
 *
 * The function return value indicates whether to continue into the engine. It
 * is not the process exit code; when returning EXIT/ERROR, out_exit_rc (when
 * non-NULL) receives the desired process exit code.
 *
 * @param argc Original argument count.
 * @param argv Original argument vector (may be compacted in-place).
 * @param opts Decoder options (must be initialized by caller).
 * @param state Decoder state (must be initialized by caller).
 * @param out_argc_effective [out] Effective argc after compaction (may be NULL).
 * @param out_exit_rc [out] Desired process exit code when returning EXIT/ERROR (may be NULL).
 * @return DSD_BOOTSTRAP_CONTINUE, DSD_BOOTSTRAP_EXIT, or DSD_BOOTSTRAP_ERROR.
 */
int dsd_runtime_bootstrap(int argc, char** argv, dsd_opts* opts, dsd_state* state, int* out_argc_effective,
                          int* out_exit_rc);

/** What a start comes from, which decides about config files. */
typedef enum {
    /** A command line, as typed: the config it asks for, or DSD_NEO_CONFIG's, and the autosave into that where a typed
        start has one. */
    DSD_START_TYPED = 0,
    /** A config file that was chosen from a list. The file has to load, with its profile and all that it includes, or
        the start is refused. */
    DSD_START_LISTED_CONFIG,
    /** An entry of the shared library: no config file has a part in the start. */
    DSD_START_LIBRARY
} dsd_start_kind;

/** What a start comes from, with the file of a DSD_START_LISTED_CONFIG. */
typedef struct {
    dsd_start_kind kind;
    const char* config_path;    /**< as a --config has it: expanded once */
    const char* config_profile; /**< NULL or "" for none */
} dsd_start_policy;

/**
 * @brief dsd_runtime_bootstrap() for a start that comes from what @p policy says; NULL is DSD_START_TYPED, for which it
 * does just that.
 *
 * For the other two kinds DSD_NEO_CONFIG chooses no file, and it stays as it is for everybody else. An option of the
 * bootstrap's own in @p argv (a config or profile, their checks and lists, the setup) refuses the start, and nothing is
 * ever asked. The autosave is off, and no load and no save in the session turns it on. No save writes over a file
 * (dsd_app_config_save()). A config that the user loads once the session runs is loaded as in any other.
 *
 * They take @p opts and @p state as initOpts() and initState() leave them: what an earlier session set there stays. A
 * start that is refused may have changed both, which are of no use then.
 *
 * The arguments of a DSD_START_LISTED_CONFIG are what the program itself decides, its front end and its output. They
 * come after the config, and leave the trunking and the scan of it alone, which a typed command line can turn off.
 */
int dsd_runtime_bootstrap_as(const dsd_start_policy* policy, int argc, char** argv, dsd_opts* opts, dsd_state* state,
                             int* out_argc_effective, int* out_exit_rc);

/**
 * @brief The start's argv checked as dsd_runtime_bootstrap() checks it first (issue #1037): a lone `.ini` argument is
 * the config's path, and the rest must pass dsd_cli_check_argv(), dsd_cli_check_values() and then
 * dsd_cli_check_start_profile_source() (issue #1043: a --profile needs a config, and a --validate-config with it checks
 * that config). No config is read and nothing is printed; DSD_NEO_CONFIG is read as the session it would start sees
 * it, below the session layer, and the running session's environment is left as it is.
 *
 * A host that must decide before it opens a receiver (the Android service) calls it with the argv it will hand the
 * bootstrap.
 *
 * @param argc Argument count, the program name included.
 * @param argv Argument vector.
 * @param msg [out] The refusal's value-free message, or "" (may be NULL).
 * @param msg_size Size of @p msg.
 * @return 0 when the argv's structure and values are sound, 1 when it is refused (also for argc < 1 or a NULL @p argv).
 */
int dsd_runtime_check_start_argv(int argc, char** argv, char* msg, size_t msg_size);

/** @brief What a typed start will come to, as far as its command line tells before it begins. */
typedef struct {
    int ends_by_itself; /**< it prints or works something out and is over, without a session: help, the lists of devices
                           and profiles, the checks and prints of a config, --iq-info and the LCN calculator, also when
                           DSD_NEO_DMR_T3_CALC_CSV asks for that */
    int asks_setup;     /**< --interactive-setup */
} dsd_start_outlook;

/**
 * @brief Look at a typed start before it begins, for who has to decide something by it.
 *
 * It reads the line as the bootstrap and the parser do. Nothing is logged, printed, made or set, so the start can come
 * after it as if it had not been. That it is not refused here does not say that a session comes of it: the parser can
 * refuse what it finds in a value, and a config or a file that is named can be wrong.
 *
 * @param out [out] Zero-filled for a line that is refused.
 * @return 0, or 1 when the line is refused (dsd_runtime_check_start_argv()): no session comes of it then.
 */
int dsd_runtime_read_start(int argc, char** argv, dsd_start_outlook* out);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_BOOTSTRAP_H_ */
