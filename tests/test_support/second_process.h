// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_SECOND_PROCESS_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_SECOND_PROCESS_H_

/*
 * A second real process for a test of what two programs do to each other.
 *
 * The test starts itself again with other arguments, and hands those to the part the second one plays. The two take turns through marks, empty files in a folder both know: one sets a mark when it has got
 * somewhere, the other waits for it. A wait polls and only gives up after DSD_TEST_TURN_LIMIT_MS, far beyond what a
 * loaded machine needs, so no test depends on how long anything takes, and a second process whose test has died ends by
 * itself.
 */

#include <dsd-neo/platform/platform.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DSD_TEST_TURN_LIMIT_MS 60000
#define DSD_TEST_PROCESS_ARGS  8

typedef struct dsd_test_process dsd_test_process;

/** What the second process runs: main(), or what main() hands its arguments to. */
typedef int (*dsd_test_process_main)(int argc, char** argv);

/**
 * @brief Start this test again as another process.
 *
 * Windows starts the executable, whose main() must come to @p entry with the same arguments. POSIX starts it with
 * fork(): the new process calls @p entry and ends with its result, and first closes every descriptor marked
 * close-on-exec, so that it has what a started program would have. So start it before this process has other threads.
 * It gets this process's standard streams. Qt does not run in it on macOS: tests/ui/second_window_check.py starts a
 * program that needs it.
 *
 * @param entry  What it runs.
 * @param args   Its arguments after argv[0], ended by NULL, at most DSD_TEST_PROCESS_ARGS.
 * @return The process, for one dsd_test_process_wait() or dsd_test_process_kill(); NULL when it did not start.
 */
dsd_test_process* dsd_test_process_start(dsd_test_process_main entry, const char* const* args);

/** @brief Wait until it has ended and forget it. @return Its exit code, or -1 when it did not end by itself in time (it is
 * killed then) or was killed. */
int dsd_test_process_wait(dsd_test_process* process);

/** @brief End it without giving it a chance to clean up, wait until it is gone, and forget it. 0, or -1 when it had
 * ended by itself; it is forgotten then too. */
int dsd_test_process_kill(dsd_test_process* process);

#if !DSD_PLATFORM_WIN_NATIVE
/** @brief Stop it as Ctrl+Z does (SIGSTOP), and wait until it is stopped. 0, or -1. */
int dsd_test_process_stop(const dsd_test_process* process);

/** @brief Let a stopped one go on. 0, or -1. */
int dsd_test_process_continue(const dsd_test_process* process);
#endif

/** @brief Set the mark @p name in @p dir. 0, or -1. Nobody has the file open once the mark can be seen, so whoever sees it
 * can remove it. */
int dsd_test_mark_set(const char* dir, const char* name);

/** @brief Whether the mark @p name is set in @p dir. */
int dsd_test_mark_is_set(const char* dir, const char* name);

/** @brief Wait for the mark @p name in @p dir. 0, or -1 when it was not set in time. */
int dsd_test_mark_await(const char* dir, const char* name);

/** @brief Remove the mark @p name from @p dir, set or not. */
void dsd_test_mark_clear(const char* dir, const char* name);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_SECOND_PROCESS_H_ */
