// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_APP_CONTROL_COMMAND_FILES_H_
#define DSD_NEO_SRC_APP_CONTROL_COMMAND_FILES_H_

#include <dsd-neo/core/managed_share.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Put the managed files the command @p id with this payload loads on the session's lease, and see what is where it
   exports to, until dsd_managed_unreserve() takes @p out: NULL when it names none, and while files are not shared between
   programs. On the submitting thread, with no lock held: it can wait a second for another program. 0, or -1, logged,
   when a file could not be protected or a name has no end: the command is not sent. */
int dsd_app_command_files_reserve(int id, const void* payload, size_t size, dsd_managed_command** out);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_APP_CONTROL_COMMAND_FILES_H_ */
