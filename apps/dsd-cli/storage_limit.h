// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief Keeps the storage limit of the call recordings while one session runs, on a thread of its own
 * (<dsd-neo/app_control/recording_tidy.h>). */

#ifndef DSD_NEO_APPS_DSD_CLI_STORAGE_LIMIT_H_
#define DSD_NEO_APPS_DSD_CLI_STORAGE_LIMIT_H_

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dsd_storage_limit dsd_storage_limit;

/**
 * @brief Applies the limit of the shared settings in @p root now, and then once a minute when @p journal is another file
 * than it was or the last pass asks for one. None begins once the exit flag is up, and one that runs then stops.
 *
 * @param journal The journal of this session's recordings.
 * @param played  The file that the session plays, which stays; "" for none.
 * @return NULL when there is no thread or no memory for it: then the limit is not kept, and that is logged.
 */
dsd_storage_limit* dsd_storage_limit_begin(const char* root, const char* journal, const char* played);

/** The input of the session beside the one it was started with. */
typedef enum {
    DSD_STORAGE_INPUT_SAME = 0,
    DSD_STORAGE_INPUT_IN_A_COMMAND, /**< A command runs, which can change it: nothing is removed until it is through. */
    DSD_STORAGE_INPUT_OTHER,        /**< It is another one: the limit is over for this session, whatever comes later. */
} dsd_storage_input;

/**
 * @brief Tells what became of the session's input. It waits for no disk.
 *
 * After the first OTHER no pass goes on, none begins and there is none at the end: the next session applies the limit, or
 * the window. What no program knows of is not protected: a recording that is picked in the very moment in which it is
 * removed (on Linux and macOS it plays to its end, on Windows one of the two fails), and one that another terminal plays
 * from its menu.
 */
void dsd_storage_limit_input(dsd_storage_limit* limit, dsd_storage_input input);

/**
 * @brief One more pass, for when the last upload is through, and the end of the thread. NULL is none.
 *
 * Waits @p wait_ms at most. A pass that takes longer stops before its next removal, and is left to itself: a folder on a
 * network that does not answer does not hold the program up here. A removal that has begun goes through. What else the
 * session has on such a disk can still hold the end up, as it does after any start.
 */
void dsd_storage_limit_end(dsd_storage_limit* limit, unsigned wait_ms);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_APPS_DSD_CLI_STORAGE_LIMIT_H_ */
