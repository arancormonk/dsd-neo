// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The desktop window's data folder without Qt (dsd-neo/runtime/user_data_dir.h). UI_QT_RECORDING_FOLDER compares it
   with Qt's own answer; this one holds in a build without Qt as well. */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/user_data_dir.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "test_env.h"
#include "test_support.h"

#define NAMES "/dsd-neo/DSD-neo"

static void
set_or_unset(const char* name, const char* value) {
    assert((value != NULL ? dsd_test_setenv(name, value, 1) : dsd_test_unsetenv(name)) == 0);
}

/* The folder with these variables, NULL being unset, is @p want. */
static void
expect_folder(const char* data_home, const char* home, const char* want) {
    char got[DSD_ENV_PATH_MAX];
    set_or_unset("XDG_DATA_HOME", data_home);
    set_or_unset("HOME", home);
    set_or_unset("APPDATA", data_home);
    assert(dsd_user_data_dir(got, sizeof got) == 0);
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "\"%s\", not \"%s\"\n", got, want);
        assert(0);
    }
}

int
main(void) {
    char dir[DSD_TEST_PATH_MAX];
    char want[DSD_TEST_PATH_MAX + 64];
    char given[DSD_TEST_PATH_MAX + 32];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "dsd_neo_user_data") != NULL);
#if DSD_PLATFORM_WIN_NATIVE || defined(__APPLE__)
    /* The system's own answer, whatever the environment says. */
    assert(dsd_user_data_dir(want, sizeof want) == 0);
    assert(strlen(want) > strlen(NAMES) && strcmp(want + strlen(want) - strlen(NAMES), NAMES) == 0);
    assert(strchr(want, '\\') == NULL);
    expect_folder(dir, dir, want);
    expect_folder(NULL, NULL, want);
    expect_folder("", "", want);
    expect_folder("relative", "relative", want);
    (void)given;
#else
    DSD_SNPRINTF(given, sizeof given, "%s/not there", dir);
    DSD_SNPRINTF(want, sizeof want, "%s/not there" NAMES, dir);
    expect_folder(given, "/home/me", want);
    assert(dsd_path_exists_nofollow(given) == 0); /* nothing is made by asking */
    DSD_SNPRINTF(want, sizeof want, "%s/not there/.local/share" NAMES, dir);
    expect_folder(NULL, given, want);
    assert(dsd_path_exists_nofollow(given) == 0);
    expect_folder("", "/home/me", "/home/me/.local/share" NAMES);
    expect_folder("relative", "/home/me/", "/home/me/.local/share" NAMES);
    expect_folder("~/data", "/home/me", "/home/me/.local/share" NAMES);
    expect_folder("/data//", "/home/me", "/data" NAMES);
    expect_folder("/", "/home/me", NAMES);
    expect_folder("/Zo\xC3\xAB \"a\"", NULL, "/Zo\xC3\xAB \"a\"" NAMES);
    expect_folder(NULL, NULL, "/.local/share" NAMES);
    expect_folder(NULL, "", "/.local/share" NAMES);
    expect_folder(NULL, "/", "/.local/share" NAMES);
    expect_folder(NULL, "relative", "relative/.local/share" NAMES);
    /* A relative one does not count however long it is; an absolute one that does not fit is no reason to go elsewhere.
       */
    static char huge[2 * DSD_ENV_PATH_MAX];
    DSD_MEMSET(huge, 'r', sizeof huge - 1U);
    expect_folder(huge, "/home/me", "/home/me/.local/share" NAMES);
    huge[0] = '/';
    set_or_unset("XDG_DATA_HOME", huge);
    assert(dsd_user_data_dir(given, sizeof given) == -1 && errno == ENAMETOOLONG);
    /* What this program sets for itself does not move the window's folder. */
    assert(dsd_env_set(DSD_ENV_LAYER_HOST, "XDG_DATA_HOME", "/host") == 0);
    assert(dsd_env_set(DSD_ENV_LAYER_SESSION, "XDG_DATA_HOME", "/session") == 0);
    expect_folder("/data", "/home/me", "/data" NAMES);
    dsd_env_clear_layer(DSD_ENV_LAYER_SESSION);
    dsd_env_clear_layer(DSD_ENV_LAYER_HOST);
    DSD_SNPRINTF(want, sizeof want, "%s", "/data" NAMES);
#endif
    /* Where the window has its settings by the system's word. */
    char settings[DSD_TEST_PATH_MAX + 64];
#if DSD_PLATFORM_WIN_NATIVE || defined(__APPLE__)
    assert(dsd_user_settings_dir(settings, sizeof settings) == 0);
    const size_t names = strlen("/dsd-neo");
    assert(strlen(settings) > names && strcmp(settings + strlen(settings) - names, "/dsd-neo") == 0);
    assert(strncmp(settings, want, 2) == 0 && strchr(settings, '\\') == NULL);
#else
    assert(dsd_user_settings_dir(settings, sizeof settings) == -1 && errno == ENOTSUP && settings[0] == '\0');
#endif
    assert(dsd_user_settings_dir(NULL, sizeof settings) == -1 && errno == EINVAL);
    /* Whole or not at all. */
    char small[DSD_TEST_PATH_MAX + 64];
    DSD_MEMSET(small, 'x', sizeof small);
    assert(dsd_user_data_dir(small, strlen(want)) == -1 && errno == ENAMETOOLONG && small[0] == '\0');
    assert(dsd_user_data_dir(small, strlen(want) + 1U) == 0 && strcmp(small, want) == 0);
    assert(dsd_user_data_dir(small, 0U) == -1 && errno == EINVAL);
    assert(dsd_user_data_dir(NULL, sizeof small) == -1 && errno == EINVAL);
    assert(dsd_test_rmdir(dir) == 0);
    return 0;
}
