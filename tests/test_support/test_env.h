// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_TEST_ENV_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_TEST_ENV_H_

/*
 * Process-environment writers for tests only (#782).
 *
 * Production code never writes the process environment: a running program overrides a variable through
 * <dsd-neo/platform/env.h>, and Semgrep bans the writers outside tests. A test still seeds the real environment,
 * the input a user exports, before it starts any thread that reads it. Each write moves the store's generation
 * (dsd_env_note_process_change()), so a reader that caches by it reads again.
 */

#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief setenv(): 0 on success, -1 on error. */
static inline int
dsd_test_setenv(const char* name, const char* value, int overwrite) {
    if (name == NULL || value == NULL) {
        errno = EINVAL;
        return -1;
    }
#if DSD_PLATFORM_WIN_NATIVE
    if (!overwrite) {
        size_t required = 0;
        if (getenv_s(&required, NULL, 0, name) == 0 && required > 0) {
            return 0;
        }
    }
    const int rc = _putenv_s(name, value) == 0 ? 0 : -1;
#else
    const int rc = setenv(name, value, overwrite);
#endif
    dsd_env_note_process_change();
    return rc;
}

/** @brief unsetenv(): 0 on success, -1 on error. */
static inline int
dsd_test_unsetenv(const char* name) {
    if (name == NULL) {
        errno = EINVAL;
        return -1;
    }
#if DSD_PLATFORM_WIN_NATIVE
    /* An empty value removes the variable. */
    const int rc = _putenv_s(name, "") == 0 ? 0 : -1;
#else
    const int rc = unsetenv(name);
#endif
    dsd_env_note_process_change();
    return rc;
}

/* Whether the environment entry @p entry ("NAME=value") names a DSD_NEO_* variable: case-insensitively on Windows,
   whose C library looks names up that way (as env_name_equal() in src/platform/env.c does), exactly elsewhere. */
static inline int
dsd_test_env_entry_is_dsd_neo(const char* entry) {
    static const char k_prefix[] = "DSD_NEO_";
    for (size_t i = 0; i + 1U < sizeof k_prefix; i++) {
        char c = entry[i];
#if DSD_PLATFORM_WIN_NATIVE
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
#endif
        if (c != k_prefix[i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * @brief Isolate a test that bootstraps or runs the decoder from the caller's settings: remove every `DSD_NEO_*`
 * variable (the config path, the API settings, the DSP and file overrides; any case on Windows) and point `HOME`,
 * `XDG_CONFIG_HOME` and `APPDATA` at @p home, so no config file of the caller's is read or autosaved and no override of
 * theirs applies.
 *
 * @return 0 on success; -1 when a variable could not be removed or set, and then the caller must not bootstrap or run
 *         anything (some of the caller's settings may still apply).
 */
static inline int
dsd_test_isolate_env(const char* home) {
    if (home == NULL || home[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    /* One at a time, scanning again after each removal: removing an entry may move the others. A removal that does not
       take would find the same entry again; the bound turns that into a failure instead of a loop. */
    for (int removed = 0;; removed++) {
#if DSD_PLATFORM_WIN_NATIVE
        char** entries = _environ;
#else
        extern char** environ;
        char** entries = environ;
#endif
        const char* found = NULL;
        for (size_t i = 0; entries != NULL && entries[i] != NULL; i++) {
            if (dsd_test_env_entry_is_dsd_neo(entries[i])) {
                found = entries[i];
                break;
            }
        }
        if (found == NULL) {
            break;
        }
        if (removed >= 4096) {
            return -1;
        }
        char name[1024];
        size_t n = 0;
        while (found[n] != '\0' && found[n] != '=' && n + 1U < sizeof name) {
            name[n] = found[n];
            n++;
        }
        name[n] = '\0';
        if (found[n] != '=' || dsd_test_unsetenv(name) != 0) {
            return -1;
        }
    }
    static const char* const k_home_vars[] = {"HOME", "XDG_CONFIG_HOME", "APPDATA"};
    for (size_t i = 0; i < sizeof k_home_vars / sizeof k_home_vars[0]; i++) {
        if (dsd_test_setenv(k_home_vars[i], home, 1) != 0) {
            return -1;
        }
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_TEST_ENV_H_ */
