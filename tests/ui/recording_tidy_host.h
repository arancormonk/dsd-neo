// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What APP_CONTROL_RECORDING_TIDY_* asks of the system besides recording_folder_host.h, and the calls of the code under
   test that go through the test (tests/CMakeLists.txt): each is the real one until a case has it be another. */
#ifndef DSD_NEO_TESTS_UI_RECORDING_TIDY_HOST_H
#define DSD_NEO_TESTS_UI_RECORDING_TIDY_HOST_H

#include <dsd-neo/platform/file_compat.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Shares the config folder @p config with the other programs, and lets go of what cannot be removed on Windows while
 * this program has it. */
void tidy_host_share(const char* config);
void tidy_host_leave(const char* config);
/** Sets when the file @p path was last written, in seconds since the Unix epoch. */
void tidy_host_set_time(const char* path, int64_t seconds);

/** Paths that end in @p end cannot be opened to be read, with @p error; NULL: all can. */
void tidy_host_fail_open(const char* end, int error);
/** Calls @p hook once, before the next file whose path ends in @p end is opened to be read. */
void tidy_host_before_open(const char* end, void (*hook)(void));
/** Paths that end in @p end cannot be removed, with @p error; NULL: all can. */
void tidy_host_fail_remove(const char* end, int error);
/** What is at paths that end in @p end cannot be told, with @p error; NULL: all can. In the same way what a name is of,
 * a file by its size and time, and the names in a folder, of which some were given by then. */
void tidy_host_fail_object(const char* end, int error);
/** What is at paths that end in @p end is told by another kind of number, which does not compare with the usual one;
 * NULL: all by the usual one. */
void tidy_host_other_kind(const char* end);
void tidy_host_fail_type(const char* end, int error);
void tidy_host_fail_mark(const char* end, int error);
void tidy_host_fail_list(const char* end, int error);
/** How often the names in a folder were asked for. */
int tidy_host_lists(void);
/** The upload asks this for each file: whether it is uploaded. It is asked last before the looks at a file that is
 * about to go, so a case changes that file here. NULL: none is. */
void tidy_host_uploads(int (*holds)(const char* path));
/** The clock stands still, and is @p ms further from now on; -1: it is the real one. */
void tidy_host_later(int64_t ms);

/* What the code under test calls in the place of the functions that tests/CMakeLists.txt names. */
FILE* test_open(const char* path, const char* mode);
int test_remove(const char* path);
int test_path_object(const char* path, dsd_file_object_t* out);
int test_path_type(const char* path, dsd_path_type* out_type);
int test_path_mark(const char* path, dsd_file_mark_t* out);
int test_list_all(const char* dir, dsd_dir_list_cb cb, void* user);
int test_upload_holds(const char* path);
uint64_t test_mono_ns(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_UI_RECORDING_TIDY_HOST_H */
