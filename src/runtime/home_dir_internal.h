// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_RUNTIME_HOME_DIR_INTERNAL_H
#define DSD_NEO_SRC_RUNTIME_HOME_DIR_INTERNAL_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The home directory in the user's passwd entry, whatever HOME says: 1 with it in @p out, 0 when there is none, -1 when
   it does not fit. Not on Windows. In config_expand.c. */
int dsd_home_dir_from_passwd(char* out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_RUNTIME_HOME_DIR_INTERNAL_H */
