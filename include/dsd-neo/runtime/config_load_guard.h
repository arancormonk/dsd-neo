// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The exit autosave's hold for config file loads that did not apply (issue #1024).
 *
 * Every live load of a config file (terminal Config > Load, a profile load) takes a ticket before it reads the file. The
 * decoder settles a ticket only when its load is applied in full and adopted, or when a save names a file as the
 * autosave target (Save as). While a ticket taken is not settled, the exit autosave writes nothing: a load that was
 * refused anywhere (its read, the decoder's checks, Signal search, a queue that dropped it, a Quit before it ran) leaves
 * every config file as it is. A later load that applies settles every ticket before its own: the session then matches
 * the file that loaded, which is the autosave target.
 *
 * Tickets are numbered from 1 in the order they are taken (0 is no ticket), so a settle covers every ticket up to its
 * own. That order is exact for one thread that takes a ticket and submits its load in turn (the terminal's UI thread,
 * the only frontend that loads files); two threads loading files at once are not ordered by it. The hold is per
 * session: dsd_runtime_bootstrap() resets it before any frontend can load.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_CONFIG_LOAD_GUARD_H_
#define DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_CONFIG_LOAD_GUARD_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Take the next ticket for a config file load about to start (or one that failed before it could). Never 0. */
uint64_t dsd_config_load_guard_begin(void);

/** @brief The last ticket taken, 0 for none: what a save that names the autosave target settles (taken at its entry). */
uint64_t dsd_config_load_guard_last(void);

/** @brief Settle every ticket up to @p ticket (0 settles nothing): its load applied, or a save named the target. */
void dsd_config_load_guard_settle(uint64_t ticket);

/** @brief 1 while a ticket taken is not settled: the exit autosave is held. */
int dsd_config_load_guard_held(void);

/** @brief A new session: no ticket taken, none held. */
void dsd_config_load_guard_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_RUNTIME_CONFIG_LOAD_GUARD_H_ */
