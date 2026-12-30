// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief dsd_path_is_readable_file() when the system cannot say: too little memory is no answer, any other error means
 * that no such file can be read. The build compiles file_identity_posix.c into this program with its access() renamed.
 */

#include <assert.h>
#include <dsd-neo/platform/file_compat.h>
#include <errno.h>
#include <unistd.h>

#include "test_support.h"

/* What access() fails with; 0 lets it succeed. */
static int g_access_error = 0;

/* The build renames this and the call of it in file_identity_posix.c. */
int
access(const char* path, int mode) {
    (void)path;
    (void)mode;
    errno = g_access_error;
    return g_access_error != 0 ? -1 : 0;
}

int
main(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "readable_file");
    assert(fd >= 0 && dsd_close(fd) == 0);
    assert(dsd_path_is_readable_file(path) == 1);
    g_access_error = EACCES;
    assert(dsd_path_is_readable_file(path) == 0);
    g_access_error = ENOMEM;
    assert(dsd_path_is_readable_file(path) == -1 && errno == ENOMEM);
    assert(dsd_remove_file(path) == 0);
    /* What is not there is not asked about any further. */
    assert(dsd_path_is_readable_file(path) == 0);
    return 0;
}
