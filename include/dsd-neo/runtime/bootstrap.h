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

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_BOOTSTRAP_H_ */
