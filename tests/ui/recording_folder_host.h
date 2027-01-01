// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What APP_CONTROL_RECORDING_FOLDER_* asks of the system, and the calls of the code under test that go through the test
   (tests/CMakeLists.txt): each is the real one until a case has it fail. */
#ifndef DSD_NEO_TESTS_UI_RECORDING_FOLDER_HOST_H
#define DSD_NEO_TESTS_UI_RECORDING_FOLDER_HOST_H

#include <dsd-neo/platform/file_lock.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Makes a temporary folder, or, given one, goes on in that. */
void host_make(void);
void host_in(const char* temporary);
/** The temporary folder; marks are set in it. */
const char* host_dir(void);
/** Removes @p path with all in it, links as well. */
void host_remove(const char* path);

int host_has_locks(void);
/** Makes the link @p name to the folder or file @p target; 0 when there can be none. */
int host_link(const char* target, const char* name, int folder);
/** Says what is left out. @return CTest's code for that. */
int host_not_checked(const char* what);

/** From now on a lock fails with @p error, ENOTSUP being a file system without locks; 0: the real ones. */
void host_fail_locks(int error);
/** The @p nth folder made from now on, the first being 1, is not, with @p error. -1: all are; 0: nothing is counted,
 * here and by host_waits(), which several threads need. */
void host_fail_mkdir(int nth, int error);
/** How many folders were asked for since host_fail_mkdir(). */
int host_mkdirs(void);
/** Calls @p hook once, before the next folder is made; NULL for none. */
void host_before_mkdir(void (*hook)(void));
/** How often a lock was asked for that could be waited for. */
int host_waits(void);
/** The longest that was to be waited for `shared-with.lock`. */
uint64_t host_longest_pairing_wait_ns(void);
/** Calls @p hook once, before the next lock is asked for, but for `shared-with.lock`. */
void host_before_lock(void (*hook)(void));

/* dsd_file_lock_take() and dsd_mkdir() as the code under test calls them. */
dsd_file_lock_status test_lock_take(const char* path, int shared, uint64_t deadline_ns, dsd_file_lock** out);
int test_mkdir(const char* path, int mode);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_UI_RECORDING_FOLDER_HOST_H */
