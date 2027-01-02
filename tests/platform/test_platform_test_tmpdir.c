// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Test temp files go to the temp directory, never the working directory, when no temp variable is set: a test run
 * from a checkout that aborted before its cleanup used to leave dsdneo_* files in the repository root. And ctest gives
 * each test folders of its own for settings, data and caches, so that none reaches the user's. */

#include <assert.h>
#include <dsd-neo/platform/file_compat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/platform/platform.h"
#include "test_env.h"
#include "test_support.h"

/* Whether @p name is a folder of this test's own temp folder. Started without ctest, there is nothing to look at. */
static void
check_home(const char* name) {
    const char* const own = getenv("DSD_NEO_TEST_TMPDIR");
    const char* const home = getenv(name);
    if (own != NULL) {
        assert(home != NULL && strncmp(home, own, strlen(own)) == 0 && strlen(home) > strlen(own));
    }
}

int
main(void) {
    check_home("XDG_CONFIG_HOME");
    check_home("APPDATA"); /* which names the config folder on Windows */
    check_home("XDG_DATA_HOME");
    check_home("XDG_CACHE_HOME");
    check_home("DSD_NEO_CACHE_DIR");
    const char* const config = getenv("DSD_NEO_CONFIG");
    assert(getenv("DSD_NEO_TEST_TMPDIR") == NULL || config == NULL || config[0] == '\0');
    assert(dsd_test_unsetenv("DSD_NEO_TEST_TMPDIR") == 0);

#if DSD_PLATFORM_WIN_NATIVE
    assert(dsd_test_setenv("TEMP", "C:\\dsdneo-temp", 1) == 0);
    assert(strcmp(dsd_test_tmpdir(), "C:\\dsdneo-temp") == 0);
#else
    assert(dsd_test_unsetenv("TMPDIR") == 0);
    assert(strcmp(dsd_test_tmpdir(), "/tmp") == 0);

    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof(path), "dsdneo_test_tmpdir");
    assert(fd >= 0);
    assert(strncmp(path, "/tmp/dsdneo_test_tmpdir_", strlen("/tmp/dsdneo_test_tmpdir_")) == 0);
    assert(dsd_close(fd) == 0);
    assert(remove(path) == 0);

    assert(dsd_test_setenv("TMPDIR", "/var/dsdneo-tmp", 1) == 0);
    assert(strcmp(dsd_test_tmpdir(), "/var/dsdneo-tmp") == 0);
#endif

    assert(dsd_test_setenv("DSD_NEO_TEST_TMPDIR", "dsdneo-override", 1) == 0);
    assert(strcmp(dsd_test_tmpdir(), "dsdneo-override") == 0);

    printf("PLATFORM_TEST_TMPDIR: OK\n");
    return 0;
}
