// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Give the running session exactly the files that somebody picked or installed, for programs that share their
 * files (<dsd-neo/core/managed_share.h>).
 *
 *     dsd_app_import_hold(uses, count, &hold);   on the session's lease, and then: still what was seen?
 *     dsd_app_command_set_...();                 the command finds them there
 *     dsd_app_import_hold_end(hold);             it has a hold of its own by now
 *
 * A file that is looked at first and held then can be another one by the time the session opens it. Once it is on the
 * lease no other program that shares it changes it any more, until the command has a hold of its own and beyond that.
 * What this program itself writes there later, while the command still waits in the queue, is in the order it was asked
 * for: an export or an import of the same file that was sent first comes first. An edit by somebody who asks nobody is
 * seen up to the comparison.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_HOLD_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_HOLD_H_

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/core/managed_share.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A file that a command is about to name. */
typedef struct {
    const char* path;
    const dsd_app_import_seen* seen; /**< the file and the record it has to be; NULL for a path the user typed */
} dsd_app_import_use;

typedef enum {
    DSD_APP_IMPORT_HELD = 0,
    DSD_APP_IMPORT_HOLD_REFUSED, /**< they could not be protected: dsd_managed_refusal() says why */
    DSD_APP_IMPORT_HOLD_CHANGED, /**< one is not what it has to be */
} dsd_app_import_hold_outcome;

/** Most files of one command. */
#define DSD_APP_IMPORT_HOLD_MAX 4U

/**
 * @brief Put @p uses on the lease of the session that runs, and compare them. Waits up to a second for other programs:
 * not on the thread that draws, nor on the one that decodes.
 * @param hold Receives what dsd_app_import_hold_end() takes, and has to: NULL when there is nothing to hold, after
 *             anything but HELD and for files that are the user's own. Without a session nothing is on a lease, and
 *             there is something to end all the same.
 */
dsd_app_import_hold_outcome dsd_app_import_hold(const dsd_app_import_use* uses, size_t count,
                                                dsd_managed_command** hold);

/** @brief Let go of @p hold (NULL is nothing): what no command holds by now leaves the lease. On the same threads. */
void dsd_app_import_hold_end(dsd_managed_command* hold);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_IMPORT_HOLD_H_ */
