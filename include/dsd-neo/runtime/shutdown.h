// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Runtime shutdown request API.
 *
 * Provides a non-exiting way for library code to request a graceful shutdown.
 * The caller is responsible for returning/breaking out of its control flow
 * after requesting shutdown.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_SHUTDOWN_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_SHUTDOWN_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

#ifdef __cplusplus
extern "C" {
#endif

void dsd_request_shutdown(dsd_opts* opts, dsd_state* state);

/**
 * A host's stop for the session it is starting (issue #1023). dsd_engine_run_with_lifecycle() clears the exit flag on
 * entry, so a host that drives the engine from its own thread and can take a stop before that reset latches it here:
 * dsd_host_stop_latch() latches it and raises the exit flag, and the run's reset (dsd_exitflag_reset_for_run()) raises
 * the flag again when it finds the latch, before its setup (a radio receiver's start wait) can outlive the stop. The
 * host clears the latch when it configures its next session; a host that never latches one (the CLI) is not affected.
 *
 * Ordering: the latch, the host's raise of the flag, the run's clear of the flag and its read of the latch are all
 * sequentially consistent. In their one total order, either the run reads the latch after the host latched it and
 * raises the flag again, or the run cleared the flag before the host raised it; a stop that races the reset is never
 * lost.
 */
void dsd_host_stop_latch(void);
void dsd_host_stop_clear(void);
/** A run's reset of the exit flag: clears it, then raises it again when a host stop is latched. Returns 1 then, else
 * 0. */
int dsd_exitflag_reset_for_run(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_SHUTDOWN_H_ */
