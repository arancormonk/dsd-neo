// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Where start() (library_start.h) is, for a test that stops it there.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_START_STEPS_H_
#define DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_START_STEPS_H_

namespace dsd_library {

/** What was just done, each before anything of it is used. "Shared" and "Alone" are about `library.takeover.lock`. */
enum class StartStep {
    Folder,       /**< the config folder is there */
    Looked,       /**< for a library, with no lock */
    Shared,       /**< the lock was taken shared */
    SharedLooked, /**< and it was looked for a library again */
    LetGo,        /**< the shared lock was given back, to try it alone */
    Alone,        /**< the lock was taken alone */
    AloneLooked,  /**< and it was looked for a library again */
    Made,         /**< a library was put in place, or could not be */
    BroughtBack,  /**< `library.before` was, or could not be */
    Shares,       /**< dsd_managed_share() was called */
    Noted,        /**< `library.made` is there */
    Loaded,       /**< the library was loaded */
    Decided       /**< all is settled, and the lock given back unless it is kept */
};

#ifdef DSD_NEO_TEST_HOOKS
/** Called at each step; null for nothing. */
void start_hook_for_test(void (*hook)(StartStep step));
/** Forgets what was decided, and gives the lock back. */
void start_forget_for_test();
#endif

} // namespace dsd_library

#endif /* DSD_NEO_SRC_APP_CONTROL_LIBRARY_LIBRARY_START_STEPS_H_ */
