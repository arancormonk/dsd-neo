// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Path expansion for configuration values.
 *
 * Supports shell-like expansion:
 *   ~       -> $HOME or platform home directory
 *   $VAR    -> environment variable VAR
 *   ${VAR}  -> environment variable VAR (braced form)
 *
 * Missing variables expand to empty string (no error).
 */

#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/config.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <errno.h>
#include <pwd.h>
#include <unistd.h>

#include "home_dir_internal.h"
#endif

/* Room for a home directory path, terminator included. */
enum { DSD_HOME_DIR_CAP = 1024 };

#if defined(_MSC_VER)
#define DSD_EXPAND_TLS __declspec(thread)
#else
#define DSD_EXPAND_TLS _Thread_local
#endif

/* Nonzero while this thread expands paths with the environment below the session layer
   (dsd_config_expand_set_session_free()). */
static DSD_EXPAND_TLS int t_session_free;

int
dsd_config_expand_set_session_free(int on) {
    const int was = t_session_free;
    t_session_free = on ? 1 : 0;
    return was;
}

/* A variable's value as this thread's expansions read it, with the result dsd_env_copy() gives. */
static size_t
expand_env_copy(const char* name, char* buf, size_t cap) {
    return t_session_free ? dsd_env_copy_below(DSD_ENV_LAYER_SESSION, name, buf, cap) : dsd_env_copy(name, buf, cap);
}

/* A variable's non-empty value into out: 1, 0 when unset or empty, -1 when it does not fit (a cut path would name
   another directory). */
static int
home_dir_from_env(const char* name, char* out, size_t cap) {
    const size_t need = expand_env_copy(name, out, cap);
    if (need <= 1U) {
        return 0;
    }
    return need <= cap ? 1 : -1;
}

#if !defined(_WIN32)
/* Copy @p dir into @p out: 1 when it fits, -1 when it does not (a cut path would name another directory). */
static int
home_dir_copy(const char* dir, char* out, size_t cap) {
    const size_t len = strlen(dir);
    if (len >= cap) {
        return -1;
    }
    DSD_MEMCPY(out, dir, len + 1U);
    return 1;
}

/* The passwd entry's home directory, through the reentrant lookup: expansion runs on any thread (the control API
   applies configuration from its session threads), and getpwuid() returns a shared static record. */
int
dsd_home_dir_from_passwd(char* out, size_t cap) {
    size_t len = 4096U;
    for (int attempt = 0; attempt < 5; attempt++) {
        char* buf = (char*)malloc(len);
        if (buf == NULL) {
            return 0;
        }
        struct passwd pw;
        struct passwd* found = NULL;
        const int rc = getpwuid_r(getuid(), &pw, buf, len, &found);
        int result = 0;
        if (rc == 0 && found != NULL && found->pw_dir != NULL && found->pw_dir[0] != '\0') {
            result = home_dir_copy(found->pw_dir, out, cap);
        }
        free(buf);
        if (rc != ERANGE) {
            return result;
        }
        len *= 2U;
    }
    return 0;
}
#endif

/**
 * @brief Get the user's home directory.
 *
 * Resolved at every call, never cached: callers on different threads share no
 * state, and a changed environment is followed.
 *
 * @return 1 with the path in @p out, 0 when there is none, -1 when it does not fit.
 */
static int
get_home_dir(char* out, size_t cap) {
#if defined(_WIN32)
    /* Try USERPROFILE first, then HOMEDRIVE+HOMEPATH */
    const int profile = home_dir_from_env("USERPROFILE", out, cap);
    if (profile != 0) {
        return profile;
    }

    char drive_text[DSD_ENV_PATH_MAX];
    char path_text[DSD_ENV_PATH_MAX];
    const size_t drive_need = expand_env_copy("HOMEDRIVE", drive_text, sizeof drive_text);
    const size_t path_need = expand_env_copy("HOMEPATH", path_text, sizeof path_text);
    if (drive_need > 0U && drive_need <= sizeof drive_text && path_need > 0U && path_need <= sizeof path_text) {
        const int n = DSD_SNPRINTF(out, cap, "%s%s", drive_text, path_text);
        return (n >= 0 && (size_t)n < cap) ? 1 : -1;
    }
    return 0;
#else
    /* Try $HOME first */
    const int home = home_dir_from_env("HOME", out, cap);
    if (home != 0) {
        return home;
    }

    /* Fall back to passwd entry */
    return dsd_home_dir_from_passwd(out, cap);
#endif
}

/**
 * @brief Check if character is valid in an environment variable name.
 */
static int
is_var_char(char c) {
    return dsd_ascii_isalnum((unsigned char)c) || c == '_';
}

static int
copy_span_checked(char** dst, const char* dst_end, const char* src, size_t src_len) {
    if ((*dst + src_len) > dst_end) {
        return -1;
    }
    DSD_MEMCPY(*dst, src, src_len);
    *dst += src_len;
    return 0;
}

static int
is_tilde_expandable(const char* input, const char* src) {
    if (*src != '~') {
        return 0;
    }
    if (!(src == input || src[-1] == '/' || src[-1] == '\\')) {
        return 0;
    }

    char next = src[1];
    return (next == '\0' || next == '/' || next == '\\');
}

static int
try_expand_tilde(const char* input, const char** src, char** dst, const char* dst_end) {
    if (!is_tilde_expandable(input, *src)) {
        return 0;
    }

    char home[DSD_HOME_DIR_CAP];
    const int found = get_home_dir(home, sizeof home);
    if (found < 0) {
        return -1;
    }
    if (found > 0 && copy_span_checked(dst, dst_end, home, strlen(home)) != 0) {
        return -1;
    }

    (*src)++;
    return 1;
}

static int
parse_env_reference(const char* src, const char** var_start, const char** var_end, int* braced) {
    *braced = 0;
    if (src[1] == '{') {
        *braced = 1;
        *var_start = src + 2;
        *var_end = strchr(*var_start, '}');
        if (!*var_end) {
            return 0;
        }
        return 1;
    }

    if (!is_var_char(src[1])) {
        return -1;
    }

    *var_start = src + 1;
    *var_end = *var_start;
    while (**var_end && is_var_char(**var_end)) {
        (*var_end)++;
    }
    return 1;
}

static int
copy_env_value(char** dst, const char* dst_end, const char* var_start, size_t var_len) {
    if (var_len == 0 || var_len >= 256) {
        return 0;
    }

    char var_name[256];
    DSD_MEMCPY(var_name, var_start, var_len);
    var_name[var_len] = '\0';

    /* Copied straight into the output: a value longer than the room left fails the expansion, as before. */
    const size_t room = (size_t)(dst_end - *dst);
    const size_t need = expand_env_copy(var_name, NULL, 0);
    if (need == 0) {
        return 0;
    }
    if (need - 1U > room) {
        return -1;
    }
    char* value = (char*)malloc(need);
    if (value == NULL) {
        return -1;
    }
    const size_t got = expand_env_copy(var_name, value, need);
    const int rc = got == 0 ? 0 : (got > need ? -1 : copy_span_checked(dst, dst_end, value, got - 1U));
    DSD_SECURE_ZERO(value, need);
    free(value);
    return rc;
}

static int
try_expand_env(const char** src, char** dst, const char* dst_end) {
    if (**src != '$') {
        return 0;
    }

    const char* var_start = NULL;
    const char* var_end = NULL;
    int braced = 0;
    int parsed = parse_env_reference(*src, &var_start, &var_end, &braced);
    if (parsed <= 0) {
        *(*dst)++ = *(*src)++;
        return 1;
    }

    if (copy_env_value(dst, dst_end, var_start, (size_t)(var_end - var_start)) != 0) {
        return -1;
    }

    *src = braced ? (var_end + 1) : var_end;
    return 1;
}

int
dsd_config_path_names_variable(const char* input, const char* prefix) {
    if (!input || !prefix) {
        return 0;
    }
    const size_t prefix_len = strlen(prefix);
    const char* src = input;
    while (*src != '\0') {
        const char* var_start = NULL;
        const char* var_end = NULL;
        int braced = 0;
        if (*src != '$' || parse_env_reference(src, &var_start, &var_end, &braced) <= 0) {
            src++; /* read as itself, as try_expand_env() copies it */
            continue;
        }
        if ((size_t)(var_end - var_start) >= prefix_len && dsd_strncasecmp(var_start, prefix, prefix_len) == 0) {
            return 1;
        }
        src = braced ? (var_end + 1) : var_end;
    }
    return 0;
}

int
dsd_config_expand_path(const char* input, char* output, size_t output_size) {
    if (!input || !output || output_size == 0) {
        return -1;
    }

    const char* src = input;
    char* dst = output;
    char* dst_end = output + output_size - 1; /* leave room for NUL */

    while (*src && dst < dst_end) {
        int rc = try_expand_tilde(input, &src, &dst, dst_end);
        if (rc < 0) {
            output[output_size - 1] = '\0';
            return -1;
        }
        if (rc > 0) {
            continue;
        }

        rc = try_expand_env(&src, &dst, dst_end);
        if (rc < 0) {
            output[output_size - 1] = '\0';
            return -1;
        }
        if (rc > 0) {
            continue;
        }

        *dst++ = *src++;
    }

    *dst = '\0';

    /* Check for truncation */
    if (*src != '\0') {
        return -1;
    }

    return 0;
}
