// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief "Systems...": the saved systems of the shared library, how to start one, and its removal.
 *
 * This header is internal to src/ui/terminal/ and should NOT be installed. It names no curses type.
 */
#ifndef DSD_NEO_SRC_UI_TERMINAL_SYSTEMS_MENU_H_
#define DSD_NEO_SRC_UI_TERMINAL_SYSTEMS_MENU_H_

#include <stdbool.h>

/** @brief Whether the programs of this user work on the shared library: without it there is nothing to list. */
bool systems_offered(const void* ctx);

/** @brief Open the list. */
void act_systems(void* v);

#ifdef DSD_NEO_TEST_HOOKS
/** @brief How many contexts of the list were not freed yet. */
int ui_systems_live_contexts_for_test(void);
#endif

#endif /* DSD_NEO_SRC_UI_TERMINAL_SYSTEMS_MENU_H_ */
