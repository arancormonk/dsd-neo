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

#include <dsd-neo/app_control/library_systems.h>
#include <stdbool.h>
#include <stddef.h>

/** @brief Whether the programs of this user work on the shared library: without it there is nothing to list. */
bool systems_offered(const void* ctx);

/** @brief Open the list. */
void act_systems(void* v);

/** The row behind the systems, with what is set for all of them. */
#define SYSTEMS_FOR_ALL  ((size_t)-1)
/** The row behind that, with what was left out of the library, while there is something. */
#define SYSTEMS_LEFT_OUT ((size_t)-2)

/** @brief Back to the list, which is read again, on the system @p uid, or on row @p row where that is gone. @p answered:
 * the status line says what the user's answer came to, which stays. */
void systems_reopen(const char* uid, size_t row, int answered);

/** @brief Take the line for the end away: a name in it can mean another system now. It comes back with the next list, if
 * its system is there. */
void systems_forget_line(void);

/** @brief Put @p text into @p out, cut to @p width cells and, with @p fill, in exactly so many. It is cut in the middle:
 * names that begin alike differ at their end. */
void systems_put_cells(const char* text, int width, int fill, char* out, size_t out_sz);

/** @brief Open the form of the system @p index of @p systems, which the user calls @p name; with the count of them as
 * @p index, the form of what is set for all. It copies what it needs, and ends with systems_reopen(). */
void systems_edit(const dsd_app_systems* systems, size_t index, const char* name);

/** @brief Whether something was left out of the library, or it lost something. On a job's thread. */
int systems_left_is_there(void);

/** @brief Open "What was left out"; it ends with systems_reopen(). */
void systems_left_open(void);

#ifdef DSD_NEO_TEST_HOOKS
/** @brief How many contexts of the list, of what was left out, and of the form, were not freed yet. */
int ui_systems_live_contexts_for_test(void);
int ui_systems_live_left_for_test(void);
int ui_systems_live_forms_for_test(void);
#endif

#endif /* DSD_NEO_SRC_UI_TERMINAL_SYSTEMS_MENU_H_ */
