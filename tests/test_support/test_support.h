// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_TESTS_TEST_SUPPORT_TEST_SUPPORT_H_
#define DSD_NEO_TESTS_TEST_SUPPORT_TEST_SUPPORT_H_

/*
 * Small helpers for making unit tests portable across Linux/macOS/Windows.
 *
 * Keep this header dependency-light and usable from both C and C++ tests.
 */

#include <dsd-neo/platform/console_line.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include "test_env.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if DSD_PLATFORM_WIN_NATIVE
#include <direct.h>
#else
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifndef DSD_TEST_PATH_MAX
#define DSD_TEST_PATH_MAX 1024
#endif

static inline int
dsd_test_is_path_sep(char c) {
    return c == '/' || c == '\\';
}

static inline char
dsd_test_path_sep(void) {
#if DSD_PLATFORM_WIN_NATIVE
    return '\\';
#else
    return '/';
#endif
}

static inline int
dsd_test_path_join(char* out, size_t out_sz, const char* dir, const char* leaf) {
    if (!out || out_sz == 0 || !leaf) {
        errno = EINVAL;
        return -1;
    }

    if (!dir || dir[0] == '\0') {
        size_t leaf_len = strlen(leaf);
        if (leaf_len + 1 > out_sz) {
            errno = ENAMETOOLONG;
            return -1;
        }
        DSD_MEMCPY(out, leaf, leaf_len + 1);
        return 0;
    }

    size_t dir_len = strlen(dir);
    size_t leaf_len = strlen(leaf);
    int need_sep = (dir_len > 0 && !dsd_test_is_path_sep(dir[dir_len - 1]));

    size_t total = dir_len + (need_sep ? 1u : 0u) + leaf_len + 1u;
    if (total > out_sz) {
        errno = ENAMETOOLONG;
        return -1;
    }

    DSD_MEMCPY(out, dir, dir_len);
    size_t pos = dir_len;
    if (need_sep) {
        out[pos++] = dsd_test_path_sep();
    }
    DSD_MEMCPY(out + pos, leaf, leaf_len + 1);
    return 0;
}

/* Where tests put temp files: DSD_NEO_TEST_TMPDIR, then TEMP/TMP on Windows or TMPDIR elsewhere. Without TMPDIR
 * the POSIX fallback is /tmp, not the working directory: a test run from a checkout that aborts before its cleanup
 * would leave its files there for the next commit to pick up. Windows always sets TEMP. */
static inline const char*
dsd_test_tmpdir(void) {
    const char* v = getenv("DSD_NEO_TEST_TMPDIR");
    if (v && v[0] != '\0') {
        return v;
    }

#if DSD_PLATFORM_WIN_NATIVE
    v = getenv("TEMP");
    if (v && v[0] != '\0') {
        return v;
    }
    v = getenv("TMP");
    if (v && v[0] != '\0') {
        return v;
    }
    return ".";
#else
    v = getenv("TMPDIR");
    if (v && v[0] != '\0') {
        return v;
    }
    return "/tmp";
#endif
}

static inline int
dsd_test_make_temp_template(char* out, size_t out_sz, const char* prefix) {
    if (!out || out_sz == 0 || !prefix || prefix[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    char leaf[256];
    int n = DSD_SNPRINTF(leaf, sizeof(leaf), "%s_XXXXXX", prefix);
    if (n < 0 || (size_t)n >= sizeof(leaf)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    return dsd_test_path_join(out, out_sz, dsd_test_tmpdir(), leaf);
}

static inline int
dsd_test_mkstemp(char* out_path, size_t out_sz, const char* prefix) {
    if (!out_path || out_sz == 0) {
        errno = EINVAL;
        return -1;
    }
    DSD_MEMSET(out_path, 0, out_sz);
    if (dsd_test_make_temp_template(out_path, out_sz, prefix) != 0) {
        return -1;
    }
    return dsd_mkstemp(out_path);
}

static inline char*
dsd_test_mkdtemp(char* out_path, size_t out_sz, const char* prefix) {
    if (!out_path || out_sz == 0) {
        errno = EINVAL;
        return NULL;
    }
    DSD_MEMSET(out_path, 0, out_sz);
    if (dsd_test_make_temp_template(out_path, out_sz, prefix) != 0) {
        return NULL;
    }
    return dsd_mkdtemp(out_path);
}

static inline char*
dsd_test_getcwd(char* buf, size_t size) {
#if DSD_PLATFORM_WIN_NATIVE
    return _getcwd(buf, (int)size);
#else
    return getcwd(buf, size);
#endif
}

static inline int
dsd_test_chdir(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    return _chdir(path);
#else
    return chdir(path);
#endif
}

static inline int
dsd_test_rmdir(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    /* Wide or ANSI as dsd_win32_path_wide() chooses, like the platform helpers that made the folder. */
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : _rmdir(path);
    }
    const int rc = _wrmdir(wide);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return rc;
#else
    return rmdir(path);
#endif
}

/** @brief fdopen(), which the Windows CRT spells _fdopen(). */
static inline FILE*
dsd_test_fdopen(int fd, const char* mode) {
#if DSD_PLATFORM_WIN_NATIVE
    return _fdopen(fd, mode);
#else
    return fdopen(fd, mode);
#endif
}

/**
 * @brief Remove the files a test left in a temp directory, then the directory itself.
 *
 * @p files is a NULL-terminated list of names inside @p dir; one that does not exist is skipped. Remove a
 * subdirectory with its own call first. The directory goes only once it is empty, so a file the list misses, including
 * one the code under test wrote there, makes this fail: check the result.
 *
 * @return 0 once @p dir is removed, -1 otherwise.
 */
static inline int
dsd_test_remove_temp_dir(const char* dir, const char* const* files) {
    if (!dir || dir[0] == '\0' || !files) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0; files[i] != NULL; i++) {
        char path[DSD_TEST_PATH_MAX];
        if (dsd_test_path_join(path, sizeof(path), dir, files[i]) == 0) {
            (void)remove(path);
        }
    }
    return dsd_test_rmdir(dir);
}

/**
 * @brief A fresh temp directory used as the working directory for part of a test.
 *
 * Code that writes relative to the working directory (the DSP output service creates ./DSP) would
 * otherwise leave files wherever the test binary was launched, including the source tree.
 */
typedef struct dsd_test_temp_cwd {
    char saved_cwd[DSD_TEST_PATH_MAX];
    char dir[DSD_TEST_PATH_MAX];
} dsd_test_temp_cwd;

/**
 * @brief Create a temp directory and make it the working directory.
 *
 * @return 0 on success, -1 otherwise. On failure the working directory is unchanged.
 */
static inline int
dsd_test_temp_cwd_enter(dsd_test_temp_cwd* cwd, const char* prefix) {
    if (!cwd) {
        errno = EINVAL;
        return -1;
    }
    cwd->saved_cwd[0] = '\0';
    cwd->dir[0] = '\0';

    if (!dsd_test_getcwd(cwd->saved_cwd, sizeof(cwd->saved_cwd))) {
        return -1;
    }
    if (!dsd_test_mkdtemp(cwd->dir, sizeof(cwd->dir), prefix)) {
        return -1;
    }
    if (dsd_test_chdir(cwd->dir) != 0) {
        int saved_errno = errno;
        (void)dsd_test_rmdir(cwd->dir);
        errno = saved_errno;
        return -1;
    }
    return 0;
}

/**
 * @brief Return to the working directory saved by dsd_test_temp_cwd_enter() and remove the temp directory.
 *
 * The test must first remove everything it created in the temp directory; a leftover file makes this fail.
 *
 * @return 0 on success, -1 if the working directory could not be restored or the temp directory not removed.
 */
static inline int
dsd_test_temp_cwd_leave(const dsd_test_temp_cwd* cwd) {
    if (!cwd || cwd->saved_cwd[0] == '\0' || cwd->dir[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    if (dsd_test_chdir(cwd->saved_cwd) != 0) {
        return -1;
    }
    return dsd_test_rmdir(cwd->dir);
}

static inline const char*
dsd_test_home_dir(void) {
    const char* v = NULL;

#if DSD_PLATFORM_WIN_NATIVE
    v = getenv("USERPROFILE");
    if (v && v[0] != '\0') {
        return v;
    }
    const char* d = getenv("HOMEDRIVE");
    const char* p = getenv("HOMEPATH");
    if (d && d[0] != '\0' && p && p[0] != '\0') {
        static char buf[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(buf, sizeof(buf), "%s%s", d, p);
        buf[sizeof(buf) - 1] = '\0';
        return buf;
    }
#else
    v = getenv("HOME");
    if (v && v[0] != '\0') {
        return v;
    }
    const struct passwd* pw = getpwuid(getuid());
    if (pw && pw->pw_dir && pw->pw_dir[0] != '\0') {
        return pw->pw_dir;
    }
#endif

    return NULL;
}

typedef struct dsd_test_capture_stderr {
    int saved_fd;
    dsd_console_line_state saved_line_state;
    char path[DSD_TEST_PATH_MAX];
} dsd_test_capture_stderr;

/* dsd_console_redirect() callback: points stderr's descriptor at *(const int*)ctx. */
static inline int
dsd_test_stderr_to_fd(const void* ctx) {
    return dsd_dup2(*(const int*)ctx, DSD_STDERR_FILENO) < 0 ? -1 : 0;
}

static inline int
dsd_test_capture_stderr_begin(dsd_test_capture_stderr* cap, const char* prefix) {
    if (!cap) {
        errno = EINVAL;
        return -1;
    }
    cap->saved_fd = -1;
    cap->saved_line_state = DSD_CONSOLE_LINE_CLOSED;
    cap->path[0] = '\0';

    int saved = dsd_dup(DSD_STDERR_FILENO);
    if (saved < 0) {
        return -1;
    }

    int fd = dsd_test_mkstemp(cap->path, sizeof(cap->path), prefix);
    if (fd < 0) {
        dsd_close(saved);
        return -1;
    }

    /* The capture file starts on a fresh line, whatever the line before it held. */
    if (dsd_console_redirect(dsd_test_stderr_to_fd, &fd, DSD_CONSOLE_LINE_CLOSED, &cap->saved_line_state) != 0) {
        dsd_close(fd);
        dsd_close(saved);
        (void)remove(cap->path);
        cap->path[0] = '\0';
        return -1;
    }
    dsd_close(fd);

    cap->saved_fd = saved;
    return 0;
}

/**
 * @brief Read what a finished capture collected into @p buf and delete the capture file.
 *
 * Call after dsd_test_capture_stderr_end(). @p buf is always NUL-terminated; output longer than
 * @p buf_size - 1 is truncated. The capture file is deleted even when it cannot be read.
 *
 * @return 0 on success, -1 otherwise.
 */
static inline int
dsd_test_capture_stderr_read(const dsd_test_capture_stderr* cap, char* buf, size_t buf_size) {
    if (!cap || !buf || buf_size == 0U) {
        errno = EINVAL;
        return -1;
    }
    DSD_MEMSET(buf, 0, buf_size);

    FILE* f = fopen(cap->path, "rb");
    if (!f) {
        int saved_errno = errno;
        (void)remove(cap->path);
        errno = saved_errno;
        return -1;
    }
    /* buf was zeroed above, so the bytes read end in a NUL whatever their count: the count, which comes from the
       file, never indexes the caller's buffer. */
    const size_t read_count = fread(buf, 1U, buf_size - 1U, f);
    (void)read_count;
    (void)fclose(f);
    (void)remove(cap->path);
    return 0;
}

static inline int
dsd_test_capture_stderr_end(dsd_test_capture_stderr* cap) {
    if (!cap) {
        errno = EINVAL;
        return -1;
    }

    if (cap->saved_fd >= 0) {
        (void)dsd_console_redirect(dsd_test_stderr_to_fd, &cap->saved_fd, cap->saved_line_state, NULL);
        (void)dsd_close(cap->saved_fd);
        cap->saved_fd = -1;
    } else {
        (void)fflush(stderr);
    }
    return 0;
}

/**
 * @brief stderr sent to the null device: for a test that drops what the code under test prints there.
 *
 * Unlike a capture, it writes no file, so there is nothing to remove afterwards.
 */
typedef struct dsd_test_quiet_stderr {
    int saved_fd;
    dsd_console_line_state saved_line_state;
} dsd_test_quiet_stderr;

/** @return 0 once stderr goes to the null device, -1 otherwise, with stderr unchanged. */
static inline int
dsd_test_quiet_stderr_begin(dsd_test_quiet_stderr* quiet) {
    if (!quiet) {
        errno = EINVAL;
        return -1;
    }
    quiet->saved_fd = -1;
    quiet->saved_line_state = DSD_CONSOLE_LINE_CLOSED;
    (void)fflush(stderr);

    int saved = dsd_dup(DSD_STDERR_FILENO);
    if (saved < 0) {
        return -1;
    }
    FILE* sink = dsd_fopen_private(dsd_null_device(), "w");
    if (!sink) {
        dsd_close(saved);
        return -1;
    }
    int sink_fd = dsd_fileno(sink);
    const int rc =
        dsd_console_redirect(dsd_test_stderr_to_fd, &sink_fd, DSD_CONSOLE_LINE_CLOSED, &quiet->saved_line_state);
    (void)fclose(sink);
    if (rc < 0) {
        dsd_close(saved);
        return -1;
    }
    quiet->saved_fd = saved;
    return 0;
}

/** Restore the stderr dsd_test_quiet_stderr_begin() replaced; harmless after a failed begin. */
static inline int
dsd_test_quiet_stderr_end(dsd_test_quiet_stderr* quiet) {
    if (!quiet) {
        errno = EINVAL;
        return -1;
    }
    if (quiet->saved_fd >= 0) {
        (void)dsd_console_redirect(dsd_test_stderr_to_fd, &quiet->saved_fd, quiet->saved_line_state, NULL);
        (void)dsd_close(quiet->saved_fd);
        quiet->saved_fd = -1;
    } else {
        (void)fflush(stderr);
    }
    return 0;
}

/**
 * Whether @p name is a published conventional analog per-call recording of mode word @p mode (`NFM`, `AM`, or
 * `ANALOG` on audio input; issue #667),
 * `<date>_<time>_<5 digits>_<mode>_<freq Hz | FREQ_UNKNOWN>[_<tone>][_SVC_<service>].wav` (issues #637, #668): no
 * talkgroup, source or call type. @p freq is the frequency's digits, or NULL for FREQ_UNKNOWN. @p tone is the tone part
 * without its leading '_' (`CTCSS_141.3`, `DCS_D023N`), or NULL for none. @p service is the sanitized service
 * component, or NULL for none.
 */
static inline int
dsd_test_analog_recording_name_is(const char* name, const char* mode, const char* freq, const char* tone,
                                  const char* service) {
    static const char shape[] = "dddddddd_dddddd_ddddd_";
    if (!name || !mode) {
        return 0;
    }
    for (size_t i = 0; i < sizeof shape - 1U; i++) {
        const char c = name[i];
        if (shape[i] == 'd' ? (c < '0' || c > '9') : c != shape[i]) {
            return 0;
        }
    }
    const char* rest = name + sizeof shape - 1U;
    const char* parts[4] = {mode, freq ? freq : "FREQ_UNKNOWN", tone, service};
    const char* const lead[4] = {"", "_", "_", "_SVC_"};
    for (int i = 0; i < 4; i++) {
        if (!parts[i]) {
            continue;
        }
        const size_t lead_length = strlen(lead[i]);
        const size_t length = strlen(parts[i]);
        if (strncmp(rest, lead[i], lead_length) != 0 || strncmp(rest + lead_length, parts[i], length) != 0) {
            return 0;
        }
        rest += lead_length + length;
    }
    return strcmp(rest, ".wav") == 0;
}

/** dsd_test_analog_recording_name_is() for the NFM mode word. */
static inline int
dsd_test_nfm_recording_name_is(const char* name, const char* freq, const char* tone, const char* service) {
    return dsd_test_analog_recording_name_is(name, "NFM", freq, tone, service);
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DSD_NEO_TESTS_TEST_SUPPORT_TEST_SUPPORT_H_ */
