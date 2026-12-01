// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Runtime hook table for optional rigctl queries.
 *
 * Protocol code should not depend on IO headers directly. The engine installs
 * real hook functions at startup; without an installed query hook, the
 * current frequency is reported as unknown (zero).
 */
#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_RIGCTL_QUERY_HOOKS_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_RIGCTL_QUERY_HOOKS_H_

#include <dsd-neo/core/opts_fwd.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** What dsd_rigctl_query_hook_sent_freq_unconfirmed() reports when the client's record cannot be read just now
 * (another thread holds it): neither confirmed nor known to be contradicted. */
#define DSD_RIGCTL_CONFIRMATION_BUSY (-1)

/** The passband dsd_rigctl_query_hook_get_passband_hz() reports when the rigctl peer's is not known (no width was
 * asked of it, or a request's reply was lost). */
#define DSD_RIGCTL_PASSBAND_UNKNOWN  INT32_MIN
/** The passband dsd_rigctl_query_hook_get_passband_hz() reports when it cannot be read just now (another thread holds
 * the client's record of the peer); the one read last still stands. */
#define DSD_RIGCTL_PASSBAND_BUSY     (INT32_MIN + 1)

typedef struct {
    long int (*get_current_freq_hz)(const dsd_opts* opts);
    /* The passband the rigctl peer runs as far as the client knows, without I/O: Hz, 0 for the peer's own,
       DSD_RIGCTL_PASSBAND_UNKNOWN, or DSD_RIGCTL_PASSBAND_BUSY. */
    int32_t (*get_passband_hz)(const dsd_opts* opts);
    /* Whether the client no longer confirms the frequency last sent (dsd_opts::rigctl_sent_freq_hz), without I/O: 1
       after a readback contradicted it (or a lost reply), DSD_RIGCTL_CONFIRMATION_BUSY when the client's record cannot
       be read just now, 0 otherwise. */
    int (*sent_freq_unconfirmed)(const dsd_opts* opts);
} dsd_rigctl_query_hooks;

void dsd_rigctl_query_hooks_set(dsd_rigctl_query_hooks hooks);

long int dsd_rigctl_query_hook_get_current_freq_hz(const dsd_opts* opts);

/**
 * @brief The passband the rigctl peer runs as far as the client knows (issue #628): Hz, 0 for the peer's own (and with
 * no rigctl, or no hook installed), DSD_RIGCTL_PASSBAND_UNKNOWN when no width was asked of the peer or a request's
 * reply was lost, or DSD_RIGCTL_PASSBAND_BUSY when the client's record cannot be read just now.
 */
int32_t dsd_rigctl_query_hook_get_passband_hz(const dsd_opts* opts);

/**
 * @brief Whether the rigctl client no longer confirms the frequency last sent to the peer: 1 when it does not (a
 * readback contradicted it: the rig was moved with its own controls), DSD_RIGCTL_CONFIRMATION_BUSY when it cannot say
 * just now (a reader that attributes blocks treats that as unconfirmed; one that judges a leave keeps what it knew), 0
 * when it still confirms it, and with no hook installed. Reads no peer.
 */
int dsd_rigctl_query_hook_sent_freq_unconfirmed(const dsd_opts* opts);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_RIGCTL_QUERY_HOOKS_H_ */
