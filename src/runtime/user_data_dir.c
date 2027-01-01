// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Where the desktop window keeps its data (user_data_dir.h), by the rules of Qt's qstandardpaths_unix.cpp, _mac.mm and
   _win.cpp. UI_QT_RECORDING_FOLDER compares the two on each system. */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/user_data_dir.h>
#include <errno.h>
#include <stddef.h>

#if DSD_PLATFORM_WIN_NATIVE
#include <windows.h>

#include <combaseapi.h>
#include <knownfolders.h>
#include <shlobj.h>
#elif !defined(__ANDROID__)
#include <dsd-neo/platform/env.h>
#if defined(__APPLE__)
#include "home_dir_internal.h"
#else
#include <string.h>
#endif
#endif

#if !defined(__ANDROID__)

/* What the window's program calls itself, organization and application (apps/dsd-gui/main.cpp). */
#define USER_DATA_NAMES "/dsd-neo/DSD-neo"

/* @p base with @p below and @p names at its end. */
static int
dir_put(const char* base, const char* below, const char* names, char* out, size_t out_size) {
    const int n = DSD_SNPRINTF(out, out_size, "%s%s%s", base, below, names);
    if (n < 0 || (size_t)n >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}
#endif

#if DSD_PLATFORM_WIN_NATIVE

/* The user's roaming application data, with '/'. */
static int
roaming_dir_find(char* base, size_t cap) {
    wchar_t* wide = NULL;
    const HRESULT got = SHGetKnownFolderPath(&FOLDERID_RoamingAppData, KF_FLAG_DONT_VERIFY, NULL, &wide);
    const int size =
        SUCCEEDED(got) ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, base, (int)cap, NULL, NULL) : 0;
    CoTaskMemFree(wide);
    if (size <= 1) {
        errno = ENOENT;
        return -1;
    }
    for (int i = 0; i < size; i++) {
        base[i] = (char)(base[i] == '\\' ? '/' : base[i]);
    }
    return 0;
}

static int
data_dir_find(char* out, size_t out_size) {
    char base[4096];
    return roaming_dir_find(base, sizeof base) == 0 ? dir_put(base, "", USER_DATA_NAMES, out, out_size) : -1;
}

static int
settings_dir_find(char* out, size_t out_size) {
    char base[4096];
    return roaming_dir_find(base, sizeof base) == 0 ? dir_put(base, "", "/dsd-neo", out, out_size) : -1;
}

#elif defined(__ANDROID__)

static int
data_dir_find(char* out, size_t out_size) {
    (void)out;
    (void)out_size;
    errno = ENOTSUP;
    return -1;
}

#elif defined(__APPLE__)

/* @p below and @p names in the home folder, which is the account's, as NSHomeDirectory() has it, whatever HOME says. */
static int
home_dir_put(const char* below, const char* names, char* out, size_t out_size) {
    char home[DSD_ENV_PATH_MAX];
    const int found = dsd_home_dir_from_passwd(home, sizeof home);
    if (found <= 0) {
        errno = found < 0 ? ENAMETOOLONG : ENOENT;
        return -1;
    }
    return dir_put(home, below, names, out, out_size);
}

static int
data_dir_find(char* out, size_t out_size) {
    return home_dir_put("/Library/Application Support", USER_DATA_NAMES, out, out_size);
}

static int
settings_dir_find(char* out, size_t out_size) {
    return home_dir_put("/.config", "/dsd-neo", out, out_size);
}

#else

/* The variable @p name as the program was given it, without '/' at its end, so "" for "/": 1; 0 when it is unset or
   empty; -1 when it does not fit. */
static int
data_dir_variable(const char* name, char* out, size_t cap) {
    const size_t need = dsd_env_copy_below(DSD_ENV_LAYER_HOST, name, out, cap);
    if (need > cap) {
        return -1;
    }
    if (need <= 1U) {
        return 0;
    }
    size_t len = strlen(out);
    while (len > 0U && out[len - 1U] == '/') {
        out[--len] = '\0';
    }
    return 1;
}

static int
data_dir_find(char* out, size_t out_size) {
    char base[DSD_ENV_PATH_MAX];
    int found = data_dir_variable("XDG_DATA_HOME", base, sizeof base);
    if (found > 0 && (base[0] == '/' || base[0] == '\0')) {
        return dir_put(base, "", USER_DATA_NAMES, out, out_size);
    }
    if (base[0] != '/') { /* unset or relative, whatever its length */
        found = data_dir_variable("HOME", base, sizeof base);
    }
    if (found < 0) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return dir_put(found > 0 ? base : "", "/.local/share", USER_DATA_NAMES, out, out_size);
}

#endif

#if !DSD_PLATFORM_WIN_NATIVE && !defined(__APPLE__)
static int
settings_dir_find(char* out, size_t out_size) {
    (void)out;
    (void)out_size;
    errno = ENOTSUP;
    return -1;
}
#endif

/* What @p find says, and "" when it is nothing. */
static int
dir_of(int (*find)(char* out, size_t out_size), char* out, size_t out_size) {
    if (out == NULL || out_size == 0U) {
        errno = EINVAL;
        return -1;
    }
    if (find(out, out_size) != 0) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

int
dsd_user_data_dir(char* out, size_t out_size) {
    return dir_of(data_dir_find, out, out_size);
}

int
dsd_user_settings_dir(char* out, size_t out_size) {
    return dir_of(settings_dir_find, out, out_size);
}
