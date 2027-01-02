// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the terminal, which is C, says once about the shared library, what was left out of it or was lost, and
 * going on without that (<dsd-neo/app_control/library_notices.h> and <dsd-neo/app_control/library_owners.h>, C++).
 *
 *     left = dsd_app_left_new();
 *     dsd_app_left_read(left);                   then the notices, and the rows of "What was left out"
 *     dsd_app_left_told(left, i);                once the user has seen the notice i
 *     dsd_app_left_accept(left);                 after the question dsd_app_left_question()
 *     dsd_app_left_free(left);
 *
 * Reading, telling and accepting wait for other programs and for the disk: on a thread that may. It belongs to one
 * thread at a time. Texts are UTF-8 and good until the next call that is not const.
 */
#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_LEFT_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_LEFT_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dsd_app_left dsd_app_left;

/** @return NULL for too little memory. */
dsd_app_left* dsd_app_left_new(void);

/** @brief Forget @p left (NULL is nothing). */
void dsd_app_left_free(dsd_app_left* left);

/** @brief Look at the library now, and note that it is used with the data folder of this user (pair_folder()).
 * @return 1; 0 when it cannot be read, and dsd_app_left_said() says why. */
int dsd_app_left_read(dsd_app_left* left);

/** @brief What was not told in the terminal yet, a sentence each. */
size_t dsd_app_left_notice_count(const dsd_app_left* left);
const char* dsd_app_left_notice(const dsd_app_left* left, size_t index);

/** @brief Note that the user has seen the notice @p index. It stays in the list until the next reading.
 * @return 0 when that could not be saved: it comes once more then. */
int dsd_app_left_told(dsd_app_left* left, size_t index);

/** @brief What was left out or lost, a row each: "Metro: config.ini names the receiver by its number". */
size_t dsd_app_left_count(const dsd_app_left* left);
const char* dsd_app_left_row(const dsd_app_left* left, size_t index);

/** @brief What was lost, a line each, and then what going on with what is here means; "" when there is nothing to go on
 * from: nothing was lost, and the data folder is used with this library alone. */
const char* dsd_app_left_question(const dsd_app_left* left);

/** @brief Go on with what is here (Library::accept(), take_folder()).
 * @return 1; 0 when something else was lost by now or it could not be saved, and dsd_app_left_said() says why. */
int dsd_app_left_accept(dsd_app_left* left);

/** @brief The sentence of the last answer; "" when there is nothing to say. */
const char* dsd_app_left_said(const dsd_app_left* left);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_LIBRARY_LEFT_H_ */
