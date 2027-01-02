// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-unix.Errno)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <sys/stat.h>

#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/platform/platform.h"
#include "file_compat_internal.h"
#include "test_support.h"
#if DSD_PLATFORM_WIN_NATIVE
#include <direct.h>
#include <locale.h>
#include <stdlib.h>
#include <wchar.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

/* Issue #708: a private open (a log, a capture, the recording journal, held for a whole run) is closed on exec, so no
   child process inherits it. */
static int
expect_private_open_closes_on_exec(void) {
#if DSD_PLATFORM_WIN_NATIVE
    return 0;
#else
    const char* name = "dsd_neo_cloexec_test.tmp";
    (void)remove(name);
    int rc = 0;
    static const char* const modes[] = {"wb", "a+b", "wx"};
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        (void)remove(name);
        FILE* fp = dsd_fopen_private(name, modes[i]);
        if (!fp) {
            DSD_FPRINTF(stderr, "cloexec: open %s failed\n", modes[i]);
            rc = 1;
            continue;
        }
        const int fd_flags = fcntl(dsd_fileno(fp), F_GETFD);
        if (fd_flags < 0 || (fd_flags & FD_CLOEXEC) == 0) {
            DSD_FPRINTF(stderr, "cloexec: %s descriptor is inherited by exec\n", modes[i]);
            rc = 1;
        }
        (void)fclose(fp);
    }
    (void)remove(name);
    return rc;
#endif
}

/* Issue #708: dsd_path_canonical() resolves an existing folder to one absolute form, and refuses a missing path or a
   buffer too small for the answer. */
static int
expect_path_canonical(void) {
    int rc = 0;
    char cwd[DSD_TEST_PATH_MAX];
    char dot[DSD_TEST_PATH_MAX];
    if (dsd_path_canonical(".", cwd, sizeof cwd) != 0 || cwd[0] == '\0') {
        DSD_FPRINTF(stderr, "canonical: . did not resolve\n");
        return 1;
    }
    const char* sub = "dsd_neo_canonical_dir";
    (void)dsd_test_rmdir(sub);
    if (dsd_mkdir(sub, 0700) != 0) {
        DSD_FPRINTF(stderr, "canonical: mkdir failed\n");
        return 1;
    }
    char via_dots[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(via_dots, sizeof via_dots, "%s%c..%c%s", sub, dsd_test_path_sep(), dsd_test_path_sep(), sub);
    char direct[DSD_TEST_PATH_MAX];
    char folded[DSD_TEST_PATH_MAX];
    rc |= dsd_path_canonical(sub, direct, sizeof direct) == 0 ? 0 : 1;
    rc |= dsd_path_canonical(via_dots, folded, sizeof folded) == 0 ? 0 : 1;
    if (rc == 0 && (strcmp(direct, folded) != 0 || strncmp(direct, cwd, strlen(cwd)) != 0)) {
        DSD_FPRINTF(stderr, "canonical: %s and %s differ or lie outside %s\n", direct, folded, cwd);
        rc = 1;
    }
    errno = 0;
    rc |= dsd_path_canonical(sub, dot, 2) == -1 && errno == ENAMETOOLONG ? 0 : 1;
    (void)dsd_test_rmdir(sub);
    rc |= dsd_path_canonical(sub, dot, sizeof dot) == -1 ? 0 : 1;
    errno = 0;
    rc |= dsd_path_canonical(NULL, dot, sizeof dot) == -1 && errno == EINVAL ? 0 : 1;
    if (rc) {
        DSD_FPRINTF(stderr, "canonical: error cases\n");
    }
    return rc;
}

/* Issue #708: dsd_path_free_bytes() reads the free space of a folder's volume, and refuses a missing folder (ENOENT),
   an empty path and NULL. Only folders are passed, which is the contract on every platform (Windows refuses a file). */
static int
expect_path_free_bytes(void) {
    int rc = 0;
    const char* folder = "dsd_neo_free_bytes_dir";
    (void)dsd_test_rmdir(folder);
    if (dsd_mkdir(folder, 0700) != 0) {
        DSD_FPRINTF(stderr, "free bytes: mkdir %s failed\n", folder);
        return 1;
    }
    const int64_t free_bytes = dsd_path_free_bytes(folder);
    if (free_bytes < 0) {
        DSD_FPRINTF(stderr, "free bytes: %s read %lld (errno %d)\n", folder, (long long)free_bytes, errno);
        rc = 1;
    }
    (void)dsd_test_rmdir(folder);
    errno = 0;
    rc |= dsd_path_free_bytes("dsd_neo_free_bytes_missing_dir") == -1 && errno == ENOENT ? 0 : 1;
    errno = 0;
    rc |= dsd_path_free_bytes("") == -1 && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_path_free_bytes(NULL) == -1 && errno == EINVAL ? 0 : 1;
    if (rc) {
        DSD_FPRINTF(stderr, "free bytes: error cases\n");
    }
    return rc;
}

static int
expect_posix_compat_wrappers(void) {
    int rc = 0;

    errno = 0;
    rc |= dsd_open_serial_write(NULL) == -1 && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_open_serial_write("") == -1 && errno == EINVAL ? 0 : 1;

    const char* name = "dsd_neo_serial_open_write_test.tmp";
    (void)remove(name);
    FILE* fp = dsd_fopen_private(name, "w");
    if (!fp) {
        return 1;
    }
    rc |= fclose(fp) == 0 ? 0 : 1;
    errno = 0;
    int fd = dsd_open_serial_write(name);
#if DSD_PLATFORM_WIN_NATIVE
    /* Serial control is not supported on Windows: any valid path is refused as such. */
    rc |= fd == -1 && errno == ENOSYS ? 0 : 1;
#else
    if (fd < 0) {
        rc = 1;
    } else {
        rc |= dsd_close(fd) == 0 ? 0 : 1;
    }
#endif
    (void)remove(name);

    void* ptr = dsd_aligned_alloc(sizeof(void*), 64);
    rc |= ptr != NULL ? 0 : 1;
    dsd_aligned_free(ptr);

    char file_tmpl[] = "dsd_neo_mkstemp_test_XXXXXX";
    fd = dsd_mkstemp(file_tmpl);
    if (fd < 0) {
        rc = 1;
    } else {
        rc |= dsd_close(fd) == 0 ? 0 : 1;
        rc |= strstr(file_tmpl, "XXXXXX") == NULL ? 0 : 1;
        (void)remove(file_tmpl);
    }

    char dir_tmpl[] = "dsd_neo_mkdtemp_test_XXXXXX";
    char* dir = dsd_mkdtemp(dir_tmpl);
    if (!dir) {
        rc = 1;
    } else {
        dsd_stat_t st;
        rc |= dsd_stat_path(dir, &st) == 0 && !dsd_stat_is_regular(&st) ? 0 : 1;
        rc |= dsd_test_rmdir(dir) == 0 ? 0 : 1;
    }

    return rc;
}

/* Temp names must be unpredictable and never reused while a file holds them, as POSIX mkstemp() gives. Windows'
 * _mktemp_s() gave one letter plus the process ID: 26 names per template, and a name back as soon as its file was
 * removed or renamed, so a second temp file renamed to the same target collided. */
enum { kManyTempNames = 40 };

static int
expect_many_unique_temp_files(void) {
    int rc = 0;
    static char names[kManyTempNames][64];
    int made = 0;
    for (int i = 0; i < kManyTempNames; i++) {
        DSD_SNPRINTF(names[i], sizeof names[i], "%s", "dsd_neo_mkstemp_many_XXXXXX");
        int fd = dsd_mkstemp(names[i]);
        if (fd < 0) {
            rc = 1;
            break;
        }
        rc |= dsd_close(fd) == 0 ? 0 : 1;
        made++;
    }
    for (int i = 0; i < made; i++) {
        for (int j = i + 1; j < made; j++) {
            rc |= strcmp(names[i], names[j]) != 0 ? 0 : 1;
        }
    }
    for (int i = 0; i < made; i++) {
        (void)remove(names[i]);
    }

    made = 0;
    for (int i = 0; i < kManyTempNames; i++) {
        DSD_SNPRINTF(names[i], sizeof names[i], "%s", "dsd_neo_mkdtemp_many_XXXXXX");
        if (!dsd_mkdtemp(names[i])) {
            rc = 1;
            break;
        }
        made++;
    }
    for (int i = 0; i < made; i++) {
        rc |= dsd_test_rmdir(names[i]) == 0 ? 0 : 1;
    }

    static FILE* streams[kManyTempNames];
    static char tmp_names[kManyTempNames][96];
    made = 0;
    for (int i = 0; i < kManyTempNames; i++) {
        streams[i] =
            dsd_fopen_private_temp_for_replace("dsd_neo_replace_many.csv", tmp_names[i], sizeof tmp_names[i], "w");
        if (!streams[i]) {
            rc = 1;
            break;
        }
        made++;
    }
    for (int i = 0; i < made; i++) {
        rc |= fclose(streams[i]) == 0 ? 0 : 1;
        (void)remove(tmp_names[i]);
    }
    return rc;
}

static int
expect_temp_name_not_reused_after_rename(void) {
    int rc = 0;
    char renamed[2][80] = {{0}};
    for (int round = 0; round < 2; round++) {
        char tmpl[64] = "dsd_neo_mkstemp_rename_XXXXXX";
        int fd = dsd_mkstemp(tmpl);
        if (fd < 0) {
            rc = 1;
            continue;
        }
        rc |= dsd_close(fd) == 0 ? 0 : 1;
        DSD_SNPRINTF(renamed[round], sizeof renamed[round], "%s.ini", tmpl);
        if (rename(tmpl, renamed[round]) != 0) {
            rc = 1;
            (void)remove(tmpl);
            renamed[round][0] = '\0';
        }
    }
    for (int round = 0; round < 2; round++) {
        if (renamed[round][0] != '\0') {
            (void)remove(renamed[round]);
        }
    }
    return rc;
}

/* -1 is the usual "no descriptor" value. POSIX answers it with EBADF; the Windows CRT treats it as a caller bug and ends
 * the process from its invalid-parameter handler, so the wrappers must answer it before the CRT sees it. */
static int
expect_negative_descriptor_wrappers(void) {
    int rc = 0;
    char buf[1] = {0};
    dsd_stat_t st;

    errno = 0;
    rc |= dsd_isatty(-1) == 0 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_set_binary_mode(-1) == -1 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_dup(-1) == -1 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_dup2(-1, 0) == -1 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_dup2(0, -1) == -1 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_close(-1) == -1 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_fsync(-1) == -1 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_fstat(-1, &st) == -1 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_read(-1, buf, sizeof(buf)) == -1 && errno == EBADF ? 0 : 1;
    errno = 0;
    rc |= dsd_write(-1, buf, sizeof(buf)) == -1 && errno == EBADF ? 0 : 1;
    return rc;
}

/* The null device is a terminal for dsd_isatty() on Windows, and nobody can look at it. */
static int
expect_null_device_is_no_console(void) {
    FILE* sink = dsd_fopen_private(dsd_null_device(), "w");
    if (sink == NULL) {
        return 1;
    }
    const int is_console = dsd_fd_is_console(dsd_fileno(sink));
    return fclose(sink) != 0 || is_console ? 1 : 0;
}

static int
expect_descriptor_wrappers(void) {
    const char* name = "dsd_neo_descriptor_wrappers_test.tmp";
    (void)remove(name);

    FILE* fp = dsd_fopen_private(name, "w+");
    if (!fp) {
        return 1;
    }
    int fd = dsd_fileno(fp);
    int ok = fd >= 0 && dsd_fileno(NULL) == -1 && dsd_isatty(-1) == 0 && dsd_fd_is_console(-1) == 0;
    if (dsd_write(fd, "abc", 3) != 3 || dsd_fsync(fd) != 0) {
        ok = 0;
    }

    dsd_stat_t st;
    if (dsd_fstat(fd, &st) != 0 || !dsd_stat_is_regular(&st)) {
        ok = 0;
    }
    if (dsd_fchmod(fd, 0600) != 0) {
        ok = 0;
    }

    int dupfd = dsd_dup(fd);
    if (dupfd < 0) {
        ok = 0;
    } else {
        int target_fd = dsd_dup2(dupfd, dupfd);
        if (target_fd != dupfd) {
            ok = 0;
        }
        if (dsd_close(dupfd) != 0) {
            ok = 0;
        }
    }

    rewind(fp);
    char buf[4] = {0};
    if (dsd_read(fd, buf, 3) != 3 || strcmp(buf, "abc") != 0) {
        ok = 0;
    }
    if (fclose(fp) != 0) {
        ok = 0;
    }
    (void)remove(name);
    return ok ? 0 : 1;
}

static int
expect_private_open_modes_and_read_fallback(void) {
    const char* name = "dsd_neo_private_modes_test.tmp";
    (void)remove(name);

    errno = 0;
    if (dsd_fopen_private(NULL, "w") != NULL || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_fopen_private(name, NULL) != NULL || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_fopen_private(name, "") != NULL || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_fopen_private(name, "x") != NULL || errno != EINVAL) {
        return 1;
    }

    FILE* fp = dsd_fopen_private(name, "w");
    if (!fp) {
        return 1;
    }
    int ok = fputs("first\n", fp) >= 0 && fclose(fp) == 0;

    fp = dsd_fopen_private(name, "a+");
    if (!fp) {
        (void)remove(name);
        return 1;
    }
    ok = ok && fputs("second\n", fp) >= 0 && fclose(fp) == 0;

    fp = dsd_fopen_private(name, "r");
    if (!fp) {
        (void)remove(name);
        return 1;
    }
    char line[16];
    ok = ok && fgets(line, sizeof line, fp) != NULL && strcmp(line, "first\n") == 0;
    ok = ok && fclose(fp) == 0;
    (void)remove(name);
    return ok ? 0 : 1;
}

/* Issue #578: dsd_fopen_private_ex() says whether it opened the path, which a write mode creates or empties: 0 for
   arguments it refuses and a path it cannot open, 1 for a path it opened, written or read. */
static int
expect_private_open_reports_the_open(void) {
    const char* name = "dsd_neo_private_opened_test.tmp";
    (void)remove(name);
    int opened = -1;
    errno = 0;
    if (dsd_fopen_private_ex(NULL, "wb", &opened) != NULL || errno != EINVAL || opened != 0) {
        return 1;
    }
    opened = -1;
    if (dsd_fopen_private_ex(name, "x", &opened) != NULL || opened != 0) {
        return 1;
    }
    opened = -1;
    if (dsd_fopen_private_ex("dsd_neo_missing_private_dir/opened.tmp", "wb", &opened) != NULL || opened != 0) {
        return 1;
    }
    opened = -1;
    FILE* fp = dsd_fopen_private_ex(name, "wb", &opened);
    if (!fp) {
        return 1;
    }
    int ok = opened == 1 && fputs("probe\n", fp) >= 0;
    ok = fclose(fp) == 0 && ok;
    opened = -1;
    fp = dsd_fopen_private_ex(name, "r", &opened);
    ok = ok && fp != NULL && opened == 1;
    if (fp) {
        ok = fclose(fp) == 0 && ok;
    }
    fp = dsd_fopen_private_ex(name, "w", NULL);
    ok = ok && fp != NULL;
    if (fp) {
        ok = fclose(fp) == 0 && ok;
    }
    (void)remove(name);
    return ok ? 0 : 1;
}

static int
write_probe_file(const char* path) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    int rc = fputs("probe\n", fp) < 0 ? -1 : 0;
    if (fclose(fp) != 0) {
        rc = -1;
    }
    return rc;
}

static int
expect_existing_regular_file_guards(void) {
    const char* name = "dsd_neo_existing_regular_test.tmp";
    const char* dir_name = "dsd_neo_existing_regular_dir.tmp";
    (void)remove(name);
    (void)dsd_test_rmdir(dir_name);
    if (write_probe_file(name) != 0) {
        return 1;
    }

    int rc = 0;
    errno = 0;
    rc |= dsd_fopen_existing_regular_file(NULL, "r") == NULL && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_fopen_existing_regular_file("", "r") == NULL && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_fopen_existing_regular_file(name, NULL) == NULL && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_fopen_existing_regular_file(name, "w") == NULL && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_fopen_existing_regular_file(name, "r+") == NULL && errno == EINVAL ? 0 : 1;
    /* A missing file is ENOENT on every platform; callers create the file on that answer and refuse anything else. */
    const char* missing = "dsd_neo_existing_regular_missing.tmp";
    (void)remove(missing);
    errno = 0;
    rc |= dsd_fopen_existing_regular_file(missing, "r") == NULL && errno == ENOENT ? 0 : 1;

    FILE* fp = dsd_fopen_existing_regular_file(name, "rb");
    if (!fp) {
        rc = 1;
    } else {
        char line[16];
        rc |= fgets(line, sizeof line, fp) != NULL && strcmp(line, "probe\n") == 0 ? 0 : 1;
        rc |= fclose(fp) == 0 ? 0 : 1;
    }

    if (dsd_mkdir(dir_name, 0700) != 0) {
        rc = 1;
    } else {
        errno = 0;
        fp = dsd_fopen_existing_regular_file(dir_name, "r");
        const int open_errno = errno;
        if (fp) {
            fclose(fp);
            rc = 1;
        }
        rc |= open_errno == EINVAL ? 0 : 1;
    }

    (void)remove(name);
    (void)dsd_test_rmdir(dir_name);
    return rc;
}

/* The appending open for text writes lines as "a" does, and never makes the file. */
static int
expect_append_existing(void) {
    const char* name = "dsd_neo_append_existing_test.tmp";
    const char* same = "dsd_neo_append_existing_same.tmp";
    (void)remove(name);
    (void)remove(same);
    int rc = 0;
    errno = 0;
    rc |= dsd_fopen_append_existing(NULL) == NULL && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_fopen_append_existing(name) == NULL && errno == ENOENT ? 0 : 1;
    rc |= dsd_path_exists_nofollow(name) == 0 ? 0 : 1;
    char got[2][16] = {{0}};
    for (int i = 0; i < 2; ++i) {
        const char* const path = i == 0 ? name : same;
        for (int line = 0; line < 2; ++line) {
            FILE* out = line == 0 ? dsd_fopen_private(path, "w")
                        : i == 0  ? dsd_fopen_append_existing(path)
                                  : dsd_fopen_private(path, "a");
            if (!out) {
                rc = 1;
                continue;
            }
            rc |= fputs(line == 0 ? "one\n" : "two\n", out) >= 0 ? 0 : 1;
            rc |= fclose(out) == 0 ? 0 : 1;
        }
        FILE* in = dsd_fopen_existing_regular_file(path, "rb");
        rc |= in && fread(got[i], 1, sizeof got[i] - 1, in) >= 8 ? 0 : 1;
        rc |= in && fclose(in) == 0 ? 0 : 1;
        (void)remove(path);
    }
    rc |= strcmp(got[0], got[1]) == 0 ? 0 : 1; /* to the byte, with the line ends of the platform */
    return rc;
}

/* The appending open adds to a regular file and never makes one; a folder at the name is refused. */
static int
expect_append_regular(void) {
    const char* name = "dsd_neo_append_regular_test.tmp";
    const char* dir_name = "dsd_neo_append_regular_dir.tmp";
    (void)remove(name);
    (void)dsd_test_rmdir(dir_name);

    int rc = 0;
    errno = 0;
    rc |= dsd_fopen_append_existing_regular(NULL) == NULL && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_fopen_append_existing_regular("") == NULL && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_fopen_append_existing_regular(name) == NULL && errno == ENOENT ? 0 : 1;
    rc |= dsd_path_exists_nofollow(name) == 0 ? 0 : 1;
    for (int i = 0; i < 2; ++i) {
        FILE* out = i == 0 ? dsd_fopen_private(name, "wb") : dsd_fopen_append_existing_regular(name);
        if (!out) {
            rc = 1;
            continue;
        }
        rc |= fputs(i == 0 ? "one\n" : "two\n", out) >= 0 ? 0 : 1;
        rc |= fclose(out) == 0 ? 0 : 1;
    }
    FILE* fp = dsd_fopen_existing_regular_file(name, "rb");
    if (!fp) {
        rc = 1;
    } else {
        char got[16] = {0};
        rc |= fread(got, 1, sizeof got - 1, fp) == 8 && strcmp(got, "one\ntwo\n") == 0 ? 0 : 1;
        rc |= fclose(fp) == 0 ? 0 : 1;
    }

    if (dsd_mkdir(dir_name, 0700) != 0) {
        rc = 1;
    } else {
        errno = 0;
        fp = dsd_fopen_append_existing_regular(dir_name);
        if (fp) {
            fclose(fp);
            rc = 1;
        } else {
            rc |= errno == EINVAL || errno == EISDIR ? 0 : 1;
        }
    }

    (void)remove(name);
    (void)dsd_test_rmdir(dir_name);
    return rc;
}

static int
expect_resolves_existing_file(void) {
    const char* name = "dsd_neo_resolve_existing_local_test.tmp";
    (void)remove(name);
    if (write_probe_file(name) != 0) {
        return 1;
    }

    char resolved[1024];
    int rc = dsd_resolve_existing_local_file(name, resolved, sizeof resolved);
    (void)remove(name);
    if (rc != 0) {
        return 1;
    }
    return strcmp(resolved, name) == 0 ? 0 : 1;
}

static int
expect_opens_existing_file(void) {
    const char* name = "dsd_neo_open_existing_local_test.tmp";
    (void)remove(name);
    if (write_probe_file(name) != 0) {
        return 1;
    }

    char resolved[1024];
    FILE* fp = dsd_fopen_existing_local_file(name, resolved, sizeof resolved);
    if (!fp) {
        (void)remove(name);
        return 1;
    }

    char line[16];
    int ok = fgets(line, sizeof line, fp) != NULL && strcmp(line, "probe\n") == 0 && strcmp(resolved, name) == 0;
    if (fclose(fp) != 0) {
        ok = 0;
    }
    (void)remove(name);
    return ok ? 0 : 1;
}

static int
expect_rejects_unsafe_name(const char* name) {
    char resolved[1024];
    errno = 0;
    int rc = dsd_resolve_existing_local_file(name, resolved, sizeof resolved);
    return rc == -1 && errno == EINVAL ? 0 : 1;
}

static int
expect_rejects_missing_file(void) {
    const char* name = "dsd_neo_resolve_missing_local_test.tmp";
    char resolved[1024];
    (void)remove(name);
    errno = 0;
    int rc = dsd_resolve_existing_local_file(name, resolved, sizeof resolved);
    return rc == -1 && errno != 0 ? 0 : 1;
}

static int
expect_rejects_small_buffer(void) {
    const char* name = "dsd_neo_resolve_small_buffer_test.tmp";
    (void)remove(name);
    if (write_probe_file(name) != 0) {
        return 1;
    }

    char resolved[4];
    errno = 0;
    int rc = dsd_resolve_existing_local_file(name, resolved, sizeof resolved);
    (void)remove(name);
    return rc == -1 && errno == ENAMETOOLONG ? 0 : 1;
}

static int
expect_private_temp_replace(void) {
    const char* name = "dsd_neo_atomic_replace_test.tmp";
    char tmp[1024];
    (void)remove(name);

    FILE* fp = dsd_fopen_private_temp_for_replace(name, tmp, sizeof tmp, "wb");
    if (!fp) {
        return 1;
    }
    int ok = strcmp(tmp, name) != 0 && strstr(tmp, ".tmp.") != NULL;
    if (fputs("replacement\n", fp) < 0) {
        ok = 0;
    }
    if (fflush(fp) != 0) {
        ok = 0;
    }
    int fd = dsd_fileno(fp);
    if (fd < 0 || dsd_fsync(fd) != 0) {
        ok = 0;
    }
    if (fclose(fp) != 0) {
        ok = 0;
    }
    if (!ok || dsd_replace_file_with_temp(tmp, name) != 0) {
        (void)remove(tmp);
        (void)remove(name);
        return 1;
    }

    dsd_stat_t st;
    if (dsd_stat_path(tmp, &st) == 0) {
        (void)remove(tmp);
        (void)remove(name);
        return 1;
    }
    if (dsd_stat_path(name, &st) != 0 || !dsd_stat_is_regular(&st)) {
        (void)remove(name);
        return 1;
    }
#if !DSD_PLATFORM_WIN_NATIVE
    if ((st.st_mode & 0777) != 0600) {
        (void)remove(name);
        return 1;
    }
#endif

    FILE* in = fopen(name, "rb");
    if (!in) {
        (void)remove(name);
        return 1;
    }
    char line[32];
    ok = fgets(line, sizeof line, in) != NULL && strcmp(line, "replacement\n") == 0;
    if (fclose(in) != 0) {
        ok = 0;
    }
    (void)remove(name);
    return ok ? 0 : 1;
}

static int
expect_private_temp_rejects_invalid_arguments(void) {
    char tmp[32];
    errno = 0;
    if (dsd_fopen_private_temp_for_replace(NULL, tmp, sizeof tmp, "w") != NULL || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_fopen_private_temp_for_replace("", tmp, sizeof tmp, "w") != NULL || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_fopen_private_temp_for_replace("final.tmp", NULL, sizeof tmp, "w") != NULL || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_fopen_private_temp_for_replace("final.tmp", tmp, 0, "w") != NULL || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_fopen_private_temp_for_replace("final.tmp", tmp, sizeof tmp, "r") != NULL || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_fopen_private_temp_for_replace("this_name_is_too_long_for_the_tmp_buffer", tmp, sizeof tmp, "w") != NULL
        || errno != ENAMETOOLONG) {
        return 1;
    }
    return 0;
}

static int
expect_replace_rejects_invalid_arguments_and_missing_tmp(void) {
    errno = 0;
    if (dsd_replace_file_with_temp(NULL, "final.tmp") != -1 || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_replace_file_with_temp("", "final.tmp") != -1 || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_replace_file_with_temp("missing.tmp", NULL) != -1 || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_replace_file_with_temp("missing.tmp", "") != -1 || errno != EINVAL) {
        return 1;
    }
    errno = 0;
    if (dsd_replace_file_with_temp("missing_dsd_neo_replace.tmp", "final.tmp") != -1 || errno == 0) {
        (void)remove("final.tmp");
        return 1;
    }
    (void)remove("final.tmp");
    return 0;
}

static int
expect_null_device_is_readable(void) {
    const char* path = dsd_null_device();
    if (!path || path[0] == '\0') {
        return 1;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return 1;
    }
    return fclose(fp) == 0 ? 0 : 1;
}

#if !DSD_PLATFORM_WIN_NATIVE
static int
expect_rejects_symlink(void) {
    const char* target = "dsd_neo_resolve_symlink_target.tmp";
    const char* link_name = "dsd_neo_resolve_symlink_local_test.tmp";
    (void)remove(link_name);
    (void)remove(target);
    if (write_probe_file(target) != 0) {
        return 1;
    }
    if (symlink(target, link_name) != 0) {
        (void)remove(target);
        return 1;
    }

    char resolved[1024];
    errno = 0;
    FILE* fp = dsd_fopen_existing_local_file(link_name, resolved, sizeof resolved);
    if (fp) {
        fclose(fp);
    }
    (void)remove(link_name);
    (void)remove(target);
    return fp == NULL && errno != 0 ? 0 : 1;
}
#endif

static int
write_text_file_mode(const char* path, const char* mode, const char* text) {
    FILE* fp = dsd_fopen_private(path, mode);
    if (!fp) {
        return 1;
    }
    int ok = fputs(text, fp) >= 0;
    ok = fclose(fp) == 0 && ok;
    return ok ? 0 : 1;
}

static int
write_text_file(const char* path, const char* text) {
    return write_text_file_mode(path, "wb", text);
}

/* The test's own reads and folder calls reach a UTF-8 name by its real characters on Windows (the wide CRT calls), so a
   helper that took the bytes in the ANSI code page instead lands on another name and the check sees it. While this is
   set they take the bytes in the ANSI code page, as a command line's path is. */
#if DSD_PLATFORM_WIN_NATIVE
static int g_test_ansi_names;
#endif

static FILE*
test_fopen_read(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    if (g_test_ansi_names) {
        return fopen(path, "rb");
    }
    wchar_t* wide = dsd_win32_utf8_path_to_wide(path);
    if (!wide) {
        return NULL;
    }
    FILE* fp = _wfopen(wide, L"rb");
    free(wide);
    return fp;
#else
    return fopen(path, "rb");
#endif
}

static int
test_mkdir(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    if (g_test_ansi_names) {
        return _mkdir(path);
    }
    wchar_t* wide = dsd_win32_utf8_path_to_wide(path);
    if (!wide) {
        return -1;
    }
    const int rc = _wmkdir(wide);
    free(wide);
    return rc;
#else
    return dsd_mkdir(path, 0700);
#endif
}

static int
test_rmdir(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    if (g_test_ansi_names) {
        return _rmdir(path);
    }
    wchar_t* wide = dsd_win32_utf8_path_to_wide(path);
    if (!wide) {
        return -1;
    }
    const int rc = _wrmdir(wide);
    free(wide);
    return rc;
#else
    return dsd_test_rmdir(path);
#endif
}

static int
test_is_dir(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    DWORD attrs = INVALID_FILE_ATTRIBUTES;
    if (g_test_ansi_names) {
        attrs = GetFileAttributesA(path);
    } else {
        wchar_t* wide = dsd_win32_utf8_path_to_wide(path);
        if (!wide) {
            return 0;
        }
        attrs = GetFileAttributesW(wide);
        free(wide);
    }
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

/* The test's working folder, saved while it works inside a test folder. */
typedef struct {
#if DSD_PLATFORM_WIN_NATIVE
    wchar_t dir[DSD_TEST_PATH_MAX];
#else
    char dir[DSD_TEST_PATH_MAX];
#endif
} test_saved_cwd;

static int
test_cwd_enter(test_saved_cwd* saved, const char* dir) {
#if DSD_PLATFORM_WIN_NATIVE
    if (_wgetcwd(saved->dir, DSD_TEST_PATH_MAX) == NULL) {
        return -1;
    }
    if (g_test_ansi_names) {
        return _chdir(dir);
    }
    wchar_t* wide = dsd_win32_utf8_path_to_wide(dir);
    if (!wide) {
        return -1;
    }
    const int rc = _wchdir(wide);
    free(wide);
    return rc;
#else
    if (getcwd(saved->dir, sizeof saved->dir) == NULL) {
        return -1;
    }
    return chdir(dir);
#endif
}

static int
test_cwd_leave(const test_saved_cwd* saved) {
#if DSD_PLATFORM_WIN_NATIVE
    return _wchdir(saved->dir);
#else
    return chdir(saved->dir);
#endif
}

static int
file_text_is(const char* path, const char* text) {
    FILE* fp = test_fopen_read(path);
    if (!fp) {
        return 0;
    }
    char buf[64];
    size_t n = fread(buf, 1, sizeof buf - 1U, fp);
    buf[n] = '\0';
    (void)fclose(fp);
    return strcmp(buf, text) == 0;
}

static int
file_exists(const char* path) {
    FILE* fp = test_fopen_read(path);
    if (!fp) {
        return 0;
    }
    (void)fclose(fp);
    return 1;
}

/* Issue #661: "x" after a write mode creates exclusively. An existing file fails with EEXIST and keeps its bytes, so a
   capture whose name is taken never truncates an earlier one. */
static int
expect_private_exclusive_create(void) {
    const char* name = "dsd_neo_private_exclusive_test.tmp";
    (void)remove(name);
    int ok = 1;
    const char* modes[] = {"wx", "wbx", "w+x", "w+bx"};
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
        int opened = -1;
        FILE* fp = dsd_fopen_private_ex(name, modes[i], &opened);
        ok = ok && fp != NULL && opened == 1;
        if (fp) {
            ok = fputs("keep\n", fp) >= 0 && ok;
            if (strchr(modes[i], '+') != NULL) {
                char buf[16] = {0};
                ok = dsd_fseek64(fp, 0, SEEK_SET) == 0 && ok;
                ok = fgets(buf, sizeof buf, fp) != NULL && ok;
                ok = strcmp(buf, "keep\n") == 0 && ok;
            }
            ok = fclose(fp) == 0 && ok;
        }
        opened = -1;
        errno = 0;
        fp = dsd_fopen_private_ex(name, modes[i], &opened);
        ok = ok && fp == NULL && errno == EEXIST && opened == 0;
        if (fp) {
            (void)fclose(fp);
        }
        const char* expected = "keep\n";
#if DSD_PLATFORM_WIN_NATIVE
        if (strchr(modes[i], 'b') == NULL) {
            expected = "keep\r\n";
        }
#endif
        ok = ok && file_text_is(name, expected);
        ok = remove(name) == 0 && ok;
    }
    errno = 0;
    FILE* fp = dsd_fopen_private(name, "ax");
    ok = ok && fp == NULL && errno == EINVAL;
    if (fp) {
        (void)fclose(fp);
    }
    int opened = -1;
    errno = 0;
    fp = dsd_fopen_private_ex("dsd_neo_missing_private_dir/exclusive.tmp", "wbx", &opened);
    ok = ok && fp == NULL && errno == ENOENT && opened == 0;
    if (fp) {
        (void)fclose(fp);
    }
    (void)remove(name);
    return ok ? 0 : 1;
}

/* Issue #661: a no-replace rename never writes over an existing name: EEXIST, both files as they were. */
static int
expect_rename_noreplace_in(const char* dir) {
    char from[512];
    char taken[512];
    char to[512];
    DSD_SNPRINTF(from, sizeof from, "%s%sdsd_neo_noreplace_from.tmp", dir, dir[0] ? "/" : "");
    DSD_SNPRINTF(taken, sizeof taken, "%s%sdsd_neo_noreplace_taken.tmp", dir, dir[0] ? "/" : "");
    DSD_SNPRINTF(to, sizeof to, "%s%sdsd_neo_noreplace_to.tmp", dir, dir[0] ? "/" : "");
    (void)dsd_remove_file(from);
    (void)dsd_remove_file(taken);
    (void)dsd_remove_file(to);
    if (write_text_file(from, "from") != 0 || write_text_file(taken, "taken") != 0) {
        (void)dsd_remove_file(from);
        (void)dsd_remove_file(taken);
        return 1;
    }
    int ok = 1;
    int left = -1;
    errno = 0;
    ok = ok && dsd_rename_noreplace(from, taken, &left) == -1 && errno == EEXIST && left == 0;
    ok = ok && file_text_is(from, "from") && file_text_is(taken, "taken");
    left = -1;
    ok = ok && dsd_rename_noreplace(from, to, &left) == 0 && left == 0;
    ok = ok && !file_exists(from) && file_text_is(to, "from");
    (void)dsd_remove_file(from);
    (void)dsd_remove_file(taken);
    (void)dsd_remove_file(to);
    return ok ? 0 : 1;
}

#if DSD_PLATFORM_WIN_NATIVE
#ifndef FILE_SUPPORTS_HARD_LINKS
#define FILE_SUPPORTS_HARD_LINKS 0x00400000
#endif
/* The flags of the volume holding @p dir, asked through the wide or the ANSI call as dsd_hard_link() picks it
   (dsd_win32_path_wide()). The folder's full path is asked, not @p dir as given: for a relative path
   GetVolumePathName() answers the boot volume, not the working folder's. 0 when it cannot be asked. */
static int
win_volume_flags(const char* dir, DWORD* flags) {
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(dir, &wide);
    int known = 0;
    if (kind > 0) {
        wchar_t full[DSD_TEST_PATH_MAX];
        wchar_t root[MAX_PATH + 1];
        const DWORD n = GetFullPathNameW(wide, DSD_TEST_PATH_MAX, full, NULL);
        known = n > 0 && n < DSD_TEST_PATH_MAX && GetVolumePathNameW(full, root, MAX_PATH + 1)
                && GetVolumeInformationW(root, NULL, 0, NULL, NULL, flags, NULL, 0);
    } else if (kind == 0) {
        char full[DSD_TEST_PATH_MAX];
        char root[MAX_PATH + 1];
        const DWORD n = GetFullPathNameA(dir, DSD_TEST_PATH_MAX, full, NULL);
        known = n > 0 && n < DSD_TEST_PATH_MAX && GetVolumePathNameA(full, root, MAX_PATH + 1)
                && GetVolumeInformationA(root, NULL, 0, NULL, NULL, flags, NULL, 0);
    }
    free(wide);
    return known;
}
#endif

/* dir_takes_hard_links() answers besides yes (1) and no (0). */
enum {
    DIR_LINKS_NAMES_TOO_LONG = -1, /* a probe name does not fit */
    DIR_LINKS_UNKNOWN = -2,        /* the volume cannot be asked (Windows) */
};

/* Whether the filesystem holding @p dir, a folder the test made, takes hard links, asked of the platform itself: some
   (FAT-like, exFAT, some FUSE, some shares) do not, and the fallbacks then claim the name or copy instead. On Windows
   its volume says so (win_volume_flags()), DIR_LINKS_UNKNOWN when it cannot be asked; on POSIX a link is tried between
   names the probe makes in @p dir, and only what it made is removed. DIR_LINKS_NAMES_TOO_LONG when a probe name does
   not fit, before any file is touched. */
static int
dir_takes_hard_links(const char* dir) {
#if DSD_PLATFORM_WIN_NATIVE
    DWORD flags = 0;
    if (!win_volume_flags(dir, &flags)) {
        return DIR_LINKS_UNKNOWN;
    }
    return (flags & FILE_SUPPORTS_HARD_LINKS) != 0;
#else
    char a[DSD_TEST_PATH_MAX];
    char b[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(a, sizeof a, dir, "link_probe.a") != 0
        || dsd_test_path_join(b, sizeof b, dir, "link_probe.b") != 0) {
        return DIR_LINKS_NAMES_TOO_LONG;
    }
    int opened = 0;
    FILE* fp = dsd_fopen_private_ex(a, "wbx", &opened);
    if (fp == NULL) {
        if (opened) {
            (void)remove(a);
        }
        return 0;
    }
    (void)fclose(fp);
    const int ok = link(a, b) == 0;
    if (ok) {
        (void)remove(b);
    }
    (void)remove(a);
    return ok;
#endif
}

/* Issue #888: a hard link names the same file under a second name, never over an existing one (EEXIST, both files as
   they were), and keeps every byte once the first name is removed; a missing source fails with ENOENT and makes no
   name, asked against an unused one so a taken name cannot answer first. Where the filesystem takes none (the exporter
   then copies), a link over an existing name, and a link from a missing source, are refused with the files as they
   were, whatever the reason given: such a volume (FAT, exFAT) can refuse the link before it looks at the name, and a
   runner whose policy denies link() refuses it (EPERM) before the source is looked up. Where the volume cannot be
   asked (DIR_LINKS_UNKNOWN), only what holds either way is: neither refused link changes or makes a file. A fixture
   name that does not fit fails the test before any file is touched. */
static int
expect_hard_link_in(const char* dir) {
    char from[DSD_TEST_PATH_MAX];
    char taken[DSD_TEST_PATH_MAX];
    char to[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(from, sizeof from, dir, "dsd_neo_link_from.tmp") != 0
        || dsd_test_path_join(taken, sizeof taken, dir, "dsd_neo_link_taken.tmp") != 0
        || dsd_test_path_join(to, sizeof to, dir, "dsd_neo_link_to.tmp") != 0) {
        DSD_FPRINTF(stderr, "hard link: the fixture names do not fit under %s\n", dir);
        return 1;
    }
    const int links = dir_takes_hard_links(dir);
    if (links == DIR_LINKS_NAMES_TOO_LONG) {
        DSD_FPRINTF(stderr, "hard link: the probe names do not fit under %s\n", dir);
        return 1;
    }
    const int known = links >= 0;
    (void)dsd_remove_file(from);
    (void)dsd_remove_file(taken);
    (void)dsd_remove_file(to);
    if (write_text_file(from, "from") != 0 || write_text_file(taken, "taken") != 0) {
        (void)dsd_remove_file(from);
        (void)dsd_remove_file(taken);
        return 1;
    }
    int ok = 1;
    int same = 0;
    errno = 0;
    ok = ok && dsd_hard_link(from, taken) == -1 && (links != 1 || errno == EEXIST);
    ok = ok && file_text_is(from, "from") && file_text_is(taken, "taken");
    if (links == 1) {
        ok = ok && dsd_hard_link(from, to) == 0 && file_text_is(to, "from");
        ok = ok && dsd_path_same_file(from, to, &same) == 0 && same == 1;
    } else if (known) {
        ok = ok && dsd_hard_link(from, to) == -1 && !file_exists(to);
    }
    ok = ok && dsd_remove_file(from) == 0;
    ok = ok && (links == 1 ? file_text_is(to, "from") : !file_exists(to));
    ok = ok && (links != 1 || dsd_remove_file(to) == 0);
    errno = 0;
    ok = ok && dsd_hard_link(from, to) == -1 && (links != 1 || errno == ENOENT) && !file_exists(to)
         && !file_exists(from);
    (void)dsd_remove_file(from);
    (void)dsd_remove_file(taken);
    (void)dsd_remove_file(to);
    return ok ? 0 : 1;
}

static int
expect_hard_link(void) {
    int rc = 0;
    errno = 0;
    rc |= dsd_hard_link(NULL, "x") == -1 && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_hard_link("x", "") == -1 && errno == EINVAL ? 0 : 1;
    /* In a folder of the test's own, so no file of the caller's working folder is touched. */
    char dir[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_hard_link") == NULL) {
        return 1;
    }
    rc |= expect_hard_link_in(dir);
    rc |= dsd_test_rmdir(dir) == 0 ? 0 : 1;
    return rc;
}

static int
expect_rename_noreplace(void) {
    int rc = 0;
    errno = 0;
    rc |= dsd_rename_noreplace(NULL, "x", NULL) == -1 && errno == EINVAL ? 0 : 1;
    errno = 0;
    rc |= dsd_rename_noreplace("x", "", NULL) == -1 && errno == EINVAL ? 0 : 1;
    rc |= expect_rename_noreplace_in("");
    return rc;
}

/* Issue #828: the app's own files live under the user's profile folder, which can be named in any script. Every
   path helper reaches a UTF-8 name by its real characters under the default C locale: on Windows through the wide
   calls, where the narrow ones read the bytes in the ANSI code page and land on another name. */
typedef struct {
    const char* want;
    int seen_want;
    int seen_other;
} dir_list_probe;

static int
dir_list_probe_entry(const char* name, void* user) {
    dir_list_probe* probe = (dir_list_probe*)user;
    if (strcmp(name, probe->want) == 0) {
        probe->seen_want++;
    } else {
        probe->seen_other++;
    }
    return 0;
}

static int
expect_non_ascii_private_opens(const char* file, const char* excl) {
    int rc = 0;
    if (write_text_file_mode(file, "wb", "one") != 0 || write_text_file_mode(file, "ab", "two") != 0
        || !file_text_is(file, "onetwo")) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_fopen_private wb/ab did not write the named file\n");
        rc = 1;
    }
    int opened = -1;
    errno = 0;
    FILE* fp = dsd_fopen_private_ex(file, "wbx", &opened);
    if (fp || errno != EEXIST || opened != 0 || !file_text_is(file, "onetwo")) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_fopen_private wbx did not refuse the existing file\n");
        rc = 1;
    }
    if (fp) {
        (void)fclose(fp);
    }
    if (write_text_file_mode(excl, "wbx", "new") != 0 || !file_text_is(excl, "new")) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_fopen_private wbx did not create the named file\n");
        rc = 1;
    }
    return rc;
}

static int
expect_non_ascii_stat_and_open(const char* file) {
    int rc = 0;
    dsd_stat_t st;
    if (dsd_stat_path(file, &st) != 0 || !dsd_stat_is_regular(&st) || st.st_size != 6) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_stat_path did not find the file\n");
        rc = 1;
    }
    FILE* fp = dsd_fopen_existing_regular_file(file, "rb");
    char buf[16] = {0};
    if (!fp || fread(buf, 1, sizeof buf - 1U, fp) != 6U || strcmp(buf, "onetwo") != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_fopen_existing_regular_file did not read the file\n");
        rc = 1;
    }
    if (fp) {
        (void)fclose(fp);
    }
    return rc;
}

static int
expect_non_ascii_dir_list(const char* dir, const char* leaf) {
    dir_list_probe probe = {leaf, 0, 0};
    if (dsd_dir_list(dir, dir_list_probe_entry, &probe) != 0 || probe.seen_want != 1 || probe.seen_other != 1) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_dir_list did not list the folder by UTF-8 names (%d, %d)\n",
                    probe.seen_want, probe.seen_other);
        return 1;
    }
    return 0;
}

static int
expect_non_ascii_exists(const char* dir, const char* file, const char* missing) {
    int ok = dsd_path_exists_nofollow(dir) == 1 && dsd_path_exists_nofollow(file) == 1;
    errno = 0;
    ok = ok && dsd_path_exists_nofollow(missing) == 0 && errno == ENOENT;
    dsd_path_type dir_type = DSD_PATH_TYPE_OTHER, file_type = DSD_PATH_TYPE_OTHER;
    ok = ok && dsd_path_type_nofollow(dir, &dir_type) == 1 && dir_type == DSD_PATH_TYPE_DIR;
    ok = ok && dsd_path_type_nofollow(file, &file_type) == 1 && file_type == DSD_PATH_TYPE_FILE;
    if (!ok) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_path_exists_nofollow did not tell the names apart\n");
        return 1;
    }
    return 0;
}

static int
expect_non_ascii_read_and_canonical(const char* dir, const char* file) {
    int rc = 0;
    FILE* fp = dsd_fopen_private(file, "rb");
    char buf[16] = {0};
    if (!fp || fread(buf, 1, sizeof buf - 1U, fp) != 6U || strcmp(buf, "onetwo") != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_fopen_private rb did not read the file\n");
        rc = 1;
    }
    if (fp) {
        (void)fclose(fp);
    }
    char canonical[DSD_TEST_PATH_MAX];
    const size_t dir_len = strlen(dir);
    if (dsd_path_canonical(dir, canonical, sizeof canonical) != 0 || strlen(canonical) <= dir_len
        || strcmp(canonical + strlen(canonical) - dir_len, dir) != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_path_canonical did not resolve the folder\n");
        rc = 1;
    }
    return rc;
}

static int
expect_non_ascii_local_file(const char* dir, const char* leaf) {
    test_saved_cwd saved;
    if (test_cwd_enter(&saved, dir) != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: the test could not enter its folder\n");
        return 1;
    }
    char resolved[DSD_TEST_PATH_MAX];
    FILE* fp = dsd_fopen_existing_local_file(leaf, resolved, sizeof resolved);
    char buf[16] = {0};
    int ok = fp != NULL && fread(buf, 1, sizeof buf - 1U, fp) == 6U && strcmp(buf, "onetwo") == 0;
    ok = ok && strcmp(resolved, leaf) == 0;
    if (fp) {
        (void)fclose(fp);
    }
    if (!ok) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_fopen_existing_local_file did not open the file\n");
    }
    if (test_cwd_leave(&saved) != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: the test could not leave its folder\n");
        ok = 0;
    }
    return ok ? 0 : 1;
}

static int
expect_non_ascii_folders(const char* dir) {
    char sub[DSD_TEST_PATH_MAX];
    char tmpl[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(sub, sizeof sub, dir, "sub") != 0
        || dsd_test_path_join(tmpl, sizeof tmpl, dir, "t_XXXXXX") != 0) {
        return 1;
    }
    int rc = 0;
    if (dsd_mkdir(sub, 0700) != 0 || !test_is_dir(sub)) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_mkdir did not make the folder\n");
        rc = 1;
    }
    if (dsd_test_rmdir(sub) != 0 || test_is_dir(sub)) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_test_rmdir did not remove the folder\n");
        rc = 1;
    }
    if (!dsd_mkdtemp(tmpl) || !test_is_dir(tmpl) || dsd_test_rmdir(tmpl) != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_mkdtemp did not make the folder\n");
        rc = 1;
    }
    if (dsd_path_free_bytes(dir) < 0) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_path_free_bytes did not read the folder's volume\n");
        rc = 1;
    }
    return rc;
}

static int
expect_named_dir_helpers(const char* dir, const char* leaf, const char* excl_leaf) {
    char file[DSD_TEST_PATH_MAX];
    char excl[DSD_TEST_PATH_MAX];
    char missing[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(file, sizeof file, dir, leaf) != 0
        || dsd_test_path_join(excl, sizeof excl, dir, excl_leaf) != 0
        || dsd_test_path_join(missing, sizeof missing, dir, "missing.tmp") != 0) {
        return 1;
    }
    (void)dsd_remove_file(file);
    (void)dsd_remove_file(excl);
    (void)test_rmdir(dir);
    if (test_mkdir(dir) != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: the test could not make its folder\n");
        return 1;
    }
    int rc = expect_non_ascii_private_opens(file, excl);
    rc |= expect_non_ascii_stat_and_open(file);
    rc |= expect_non_ascii_dir_list(dir, leaf);
    rc |= expect_non_ascii_exists(dir, file, missing);
    rc |= expect_non_ascii_read_and_canonical(dir, file);
    rc |= expect_non_ascii_local_file(dir, leaf);
    rc |= expect_non_ascii_folders(dir);
    if (expect_rename_noreplace_in(dir) != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_rename_noreplace failed in the folder\n");
        rc = 1;
    }
    if (expect_hard_link_in(dir) != 0) {
        DSD_FPRINTF(stderr, "non-ASCII: dsd_hard_link failed in the folder\n");
        rc = 1;
    }
    (void)dsd_remove_file(file);
    (void)dsd_remove_file(excl);
    rc |= test_rmdir(dir) == 0 ? 0 : 1;
    return rc;
}

/* Latin and CJK, then Hangul: on a double-byte ANSI code page (949, Korean) the narrow calls read a Hangul UTF-8 path
   as an invalid name, so a missing file there must still answer "confirmed absent" through the wide call alone. */
static int
expect_non_ascii_dir_helpers(void) {
    int rc = expect_named_dir_helpers("dsd_neo_wide_\xC3\xBC\xE6\x97\xA5", "f_\xC3\xA9.tmp", "x_\xC3\xA9.tmp");
    rc |= expect_named_dir_helpers("dsd_neo_wide_\xEB\xB0\x95\xEC\xA7\x80\xEB\xAF\xBC", "f_\xEB\xB0\x95.tmp",
                                   "x_\xEB\xB0\x95.tmp");
    return rc;
}

#if DSD_PLATFORM_WIN_NATIVE
/* A path that is not UTF-8 (a command line's, in the ANSI code page) reaches its file through the ANSI calls. Code page
   1252 (the CI runner's) names it: \xE9 is "é" there and no UTF-8. */
static int
expect_ansi_dir_helpers(void) {
    if (GetACP() != 1252U) {
        return 0;
    }
    g_test_ansi_names = 1;
    const int rc = expect_named_dir_helpers("dsd_neo_ansi_\xE9", "f_\xE9.tmp", "x_\xE9.tmp");
    g_test_ansi_names = 0;
    return rc;
}

/* Never both: a UTF-8 path the wide call finds nothing at is not read again in the ANSI code page, where the same bytes
   name another folder (code page 1252 reads the UTF-8 "u umlaut" as A-tilde and a 1/4 sign) or, on a double-byte code
   page, split the path apart. */
static int
expect_utf8_path_never_read_as_ansi(void) {
    if (GetACP() != 1252U) {
        return 0;
    }
    const char* ansi_dir = "dsd_neo_ansi_\xC3\xBC";
    (void)_rmdir(ansi_dir);
    if (_mkdir(ansi_dir) != 0) {
        return 1;
    }
    dsd_stat_t st;
    errno = 0;
    int ok = dsd_path_exists_nofollow(ansi_dir) == 0 && errno == ENOENT;
    errno = 0;
    ok = ok && dsd_stat_path(ansi_dir, &st) != 0 && errno == ENOENT;
    ok = _rmdir(ansi_dir) == 0 && ok;
    if (!ok) {
        DSD_FPRINTF(stderr, "a UTF-8 path was read again in the ANSI code page\n");
    }
    return ok ? 0 : 1;
}
#endif

#if DSD_PLATFORM_WIN_NATIVE
static int
count_dir_entry(const char* name, void* user) {
    (void)name;
    ++*(int*)user;
    return 0;
}

/* Issue #828: a folder that already ends in a separator, as a drive root (C:\) does, gets no second one in its search
   pattern (C:\*, not C:\\*). Windows folds a doubled separator, so the listing alone cannot show it. In code page 932 a
   backslash byte can be a double-byte character's trail byte, which ends no folder name. */
static int
expect_dir_list_patterns(void) {
    static const struct {
        const wchar_t* dir;
        const wchar_t* pattern;
    } wide[] = {
        {L"C:\\", L"C:\\*"},           {L"C:/", L"C:/*"},   {L"C:\\dsd", L"C:\\dsd\\*"},
        {L"C:\\dsd\\", L"C:\\dsd\\*"}, {L"dsd", L"dsd\\*"},
    };

    static const struct {
        const char* dir;
        const char* pattern;
    } ansi[] = {
        {"C:\\", "C:\\*"},
        {"C:/", "C:/*"},
        {"C:\\dsd", "C:\\dsd\\*"},
        {"C:\\dsd\\", "C:\\dsd\\*"},
    };

    int ok = 1;
    for (size_t i = 0; i < sizeof wide / sizeof wide[0]; ++i) {
        wchar_t* pattern = dsd_dir_list_wide_pattern(wide[i].dir);
        if (!pattern || wcscmp(pattern, wide[i].pattern) != 0) {
            DSD_FPRINTF(stderr, "wide pattern %u is wrong\n", (unsigned)i);
            ok = 0;
        }
        free(pattern);
    }
    char out[64];
    for (size_t i = 0; i < sizeof ansi / sizeof ansi[0]; ++i) {
        if (dsd_dir_list_ansi_pattern(ansi[i].dir, out, sizeof out) != 0 || strcmp(out, ansi[i].pattern) != 0) {
            DSD_FPRINTF(stderr, "ANSI pattern of %s: %s\n", ansi[i].dir, out);
            ok = 0;
        }
    }
    errno = 0;
    ok = ok && dsd_dir_list_ansi_pattern("C:\\dsd", out, 8) == -1 && errno == ENAMETOOLONG;
    if (GetACP() == 932U) {
        // "dsd" and the kanji 0x95 0x5C: its trail byte is no separator.
        ok = ok && dsd_dir_list_ansi_pattern("dsd\x95\x5C", out, sizeof out) == 0 && strcmp(out, "dsd\x95\x5C\\*") == 0;
        ok = ok && dsd_dir_list_ansi_pattern("dsd\x95\x5C\\", out, sizeof out) == 0
             && strcmp(out, "dsd\x95\x5C\\*") == 0;
    }
    // The drive root of the working folder lists.
    char root[4] = {0};
    char cwd[DSD_TEST_PATH_MAX];
    int entries = 0;
    ok = ok && _getcwd(cwd, (int)sizeof cwd) != NULL && cwd[1] == ':';
    if (ok) {
        DSD_MEMCPY(root, cwd, 2);
        root[2] = '\\';
        ok = dsd_dir_list(root, count_dir_entry, &entries) == 0;
    }
    if (!ok) {
        DSD_FPRINTF(stderr, "dir list pattern or drive root listing failed\n");
    }
    return ok ? 0 : 1;
}
#endif

/* Issue #828: the existence probe answers for the name itself, never a link's target: 1 for a file, a folder or a
   dangling link, 0 only for a confirmed absence (ENOENT, ENOTDIR), -1 with errno when it cannot tell. */
static int
expect_path_exists_nofollow(void) {
    const char* file = "dsd_neo_exists_file.tmp";
    const char* dir = "dsd_neo_exists_dir.tmp";
    const char* missing = "dsd_neo_exists_missing.tmp";
    char under_file[DSD_TEST_PATH_MAX];
    (void)dsd_test_path_join(under_file, sizeof under_file, file, "x");
    (void)remove(file);
    (void)remove(missing);
    (void)dsd_test_rmdir(dir);
    int ok = write_text_file(file, "x") == 0 && dsd_mkdir(dir, 0700) == 0;
    errno = 0;
    ok = ok && dsd_path_exists_nofollow(NULL) == -1 && errno == EINVAL;
    errno = 0;
    ok = ok && dsd_path_exists_nofollow("") == -1 && errno == EINVAL;
    ok = ok && dsd_path_exists_nofollow(file) == 1 && dsd_path_exists_nofollow(dir) == 1;
    errno = 0;
    ok = ok && dsd_path_exists_nofollow(missing) == 0 && errno == ENOENT;
    /* The type probe answers alike, says what the name is, and leaves the type alone when there is no name. */
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    ok = ok && dsd_path_type_nofollow(file, &type) == 1 && type == DSD_PATH_TYPE_FILE;
    ok = ok && dsd_path_type_nofollow(dir, &type) == 1 && type == DSD_PATH_TYPE_DIR;
    ok = ok && dsd_path_type_nofollow(dir, NULL) == 1;
    type = DSD_PATH_TYPE_LINK;
    errno = 0;
    ok = ok && dsd_path_type_nofollow(missing, &type) == 0 && errno == ENOENT && type == DSD_PATH_TYPE_LINK;
    errno = 0;
    ok = ok && dsd_path_type_nofollow("", &type) == -1 && errno == EINVAL && type == DSD_PATH_TYPE_LINK;
    errno = 0;
#if DSD_PLATFORM_WIN_NATIVE
    /* Windows names a file used as a folder as a missing path. */
    ok = ok && dsd_path_exists_nofollow(under_file) == 0 && (errno == ENOENT || errno == ENOTDIR);
#else
    ok = ok && dsd_path_exists_nofollow(under_file) == 0 && errno == ENOTDIR;
#endif
    (void)remove(file);
    ok = dsd_test_rmdir(dir) == 0 && ok;
    return ok ? 0 : 1;
}

/* Whether a file is at @p path, a UTF-8 name: on Windows looked up through the wide call, as dsd_win32_path_wide() picks
   for a UTF-8 name. */
static int
utf8_name_exists(const char* path) {
    return dsd_path_exists_nofollow(path) == 1;
}

/* Gate r1 (#832): UTF-8 names move under those names whatever the process code page. The Qt app keeps the "C" locale,
   where the CRT's rename() read the bytes in the ANSI code page and published a mangled name (two characters for the
   accented letter). The file goes from an ASCII name to UTF-8 names and back, so its bytes are read through the ASCII
   name. */
static int
expect_rename_noreplace_utf8_names(void) {
#if DSD_PLATFORM_WIN_NATIVE
    (void)setlocale(LC_CTYPE, "C");
#endif
    const char* const plain = "dsd_neo_utf8_plain.tmp";
    const char* const back = "dsd_neo_utf8_back.tmp";
    const char* const from = "dsd_neo_caf\xC3\xA9_from.tmp";
    const char* const taken = "dsd_neo_caf\xC3\xA9_taken.tmp";
    const char* const to = "dsd_neo_caf\xC3\xA9.tmp";
    const char* const all[] = {plain, back, from, taken, to};
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        (void)dsd_remove_file(all[i]);
    }
    int left = -1;
    int ok = write_text_file(plain, "taken") == 0 && dsd_rename_noreplace(plain, taken, &left) == 0;
    ok = ok && write_text_file(plain, "from") == 0 && dsd_rename_noreplace(plain, from, &left) == 0 && left == 0;
    ok = ok && utf8_name_exists(from) && utf8_name_exists(taken) && !file_exists(plain);
    errno = 0;
    ok = ok && dsd_rename_noreplace(from, taken, &left) == -1 && errno == EEXIST;
    ok = ok && dsd_rename_noreplace(from, to, &left) == 0 && left == 0;
    ok = ok && !utf8_name_exists(from) && utf8_name_exists(to);
#if DSD_PLATFORM_WIN_NATIVE
    /* Through the ANSI code page the UTF-8 bytes name another file, which must not have been made. The test's reads
       take a UTF-8 name by its real characters, so this one is looked up in the ANSI code page. */
    g_test_ansi_names = 1;
    const int ansi_name_made = file_exists(to);
    g_test_ansi_names = 0;
    ok = ok && (GetACP() == CP_UTF8 || !ansi_name_made);
#endif
    ok = ok && dsd_rename_noreplace(to, back, &left) == 0 && file_text_is(back, "from");
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        (void)dsd_remove_file(all[i]);
    }
    return ok ? 0 : 1;
}

/* Issue #832: the move helpers carry a regular file between directories of one volume (the import staging folder to
   the imports folder), never write over a taken name, and refuse a directory source before anything moves. */
static int
expect_move_helpers_across_directories(void) {
    const char* const dir_a = "dsd_neo_move_a";
    const char* const dir_b = "dsd_neo_move_b";
    const char* const a_file = "dsd_neo_move_a/f.tmp";
    const char* const a_tmp = "dsd_neo_move_a/t.tmp";
    const char* const b_file = "dsd_neo_move_b/x";
    const char* const sub = "dsd_neo_move_a/sub";
    (void)dsd_remove_file(a_file);
    (void)dsd_remove_file(a_tmp);
    (void)dsd_remove_file(b_file);
    (void)dsd_mkdir(dir_a, 0700);
    (void)dsd_mkdir(dir_b, 0700);
    (void)dsd_mkdir(sub, 0700);
    int ok = write_text_file(a_file, "first") == 0;
    int left = -1;
    ok = ok && dsd_rename_noreplace(a_file, b_file, &left) == 0 && left == 0;
    ok = ok && !file_exists(a_file) && file_text_is(b_file, "first");
    /* A second move onto the taken name fails and leaves both files. */
    ok = ok && write_text_file(a_file, "second") == 0;
    errno = 0;
    ok = ok && dsd_rename_noreplace(a_file, b_file, &left) == -1 && errno == EEXIST;
    ok = ok && file_text_is(a_file, "second") && file_text_is(b_file, "first");
    /* The replace helper overwrites it atomically from another directory. */
    ok = ok && write_text_file(a_tmp, "third") == 0;
    ok = ok && dsd_replace_file_with_temp(a_tmp, b_file) == 0;
    ok = ok && !file_exists(a_tmp) && file_text_is(b_file, "third");
    /* A directory source is refused by both helpers and stays where it is. */
    errno = 0;
    ok = ok && dsd_rename_noreplace(sub, "dsd_neo_move_b/sub", &left) == -1 && errno == EISDIR;
    errno = 0;
    ok = ok && dsd_replace_file_with_temp(sub, "dsd_neo_move_b/sub") == -1 && errno == EISDIR;
    ok = ok && !file_exists("dsd_neo_move_b/sub") && dsd_test_rmdir(sub) == 0;
    (void)dsd_remove_file(a_file);
    (void)dsd_remove_file(b_file);
    ok = dsd_test_rmdir(dir_a) == 0 && ok;
    ok = dsd_test_rmdir(dir_b) == 0 && ok;
    return ok ? 0 : 1;
}

/* The moves that sync nothing, @p to_free being dsd_move_to_free() or its fallback: a file or a whole folder only to
   where nothing is, a file over what is there, and each other kind of source refused. The names are no ASCII. */
static int
expect_moves_in(const char* dir, int (*to_free)(const char* from, const char* to, dsd_path_type type)) {
    enum { size = 128 };

    static const char* const k_names[] = {"/f", "/g", "/\xC3\xA4 folder", "/moved", "/full", "/moved/in", "/full/in"};
    char at[sizeof k_names / sizeof k_names[0]][size];
    char inside[size];
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        DSD_SNPRINTF(at[i], size, "%s%s", dir, k_names[i]);
    }
    const char* f = at[0];
    const char* g = at[1];
    const char* folder = at[2];
    const char* moved = at[3];
    const char* full = at[4];
    DSD_SNPRINTF(inside, sizeof inside, "%s/in", folder);
    int ok = dsd_mkdir(dir, 0700) == 0 && dsd_mkdir(folder, 0700) == 0 && dsd_mkdir(full, 0700) == 0;
    ok = ok && write_text_file(f, "f") == 0 && write_text_file(g, "g") == 0 && write_text_file(inside, "in") == 0
         && write_text_file(at[6], "full") == 0;
    ok = ok && to_free(f, g, DSD_PATH_TYPE_FILE) == -1 && errno == EEXIST && file_text_is(f, "f")
         && file_text_is(g, "g");
    ok = ok && dsd_move_over(f, g) == 0 && file_text_is(g, "f") && !dsd_path_exists_nofollow(f);
    ok = ok && to_free(g, f, DSD_PATH_TYPE_FILE) == 0 && file_text_is(f, "f") && !dsd_path_exists_nofollow(g);
    ok = ok && to_free(folder, full, DSD_PATH_TYPE_DIR) == -1 && errno == EEXIST && file_text_is(at[6], "full");
    ok = ok && to_free(folder, moved, DSD_PATH_TYPE_DIR) == 0 && file_text_is(at[5], "in")
         && !dsd_path_exists_nofollow(folder);
    ok = ok && dsd_move_over(moved, f) == -1 && errno == EISDIR;
    ok = ok && dsd_move_to_free(moved, g, DSD_PATH_TYPE_FILE) == -1 && errno == EISDIR;
    ok = ok && dsd_move_to_free(f, g, DSD_PATH_TYPE_DIR) == -1 && errno == ENOTDIR && !dsd_path_exists_nofollow(g);
    ok = ok && dsd_move_to_free("", g, DSD_PATH_TYPE_FILE) == -1 && errno == EINVAL;
    ok = ok && dsd_move_to_free(f, NULL, DSD_PATH_TYPE_FILE) == -1 && errno == EINVAL;
    ok = ok && file_text_is(f, "f") && file_text_is(at[5], "in");
    ok = dsd_remove_tree(dir) == 0 && ok;
    return ok && !dsd_path_exists_nofollow(dir) ? 0 : 1;
}

/* Whether @p ok, saying @p what when not. */
static int
tree_step(int ok, const char* what) {
    if (!ok) {
        DSD_FPRINTF(stderr, "moves and trees: %s (errno %d)\n", what, errno);
    }
    return ok ? 0 : 1;
}

static int
expect_moves_without_sync(void) {
    int rc = tree_step(expect_moves_in("dsd_neo_moves", dsd_move_to_free) == 0, "moves");
#if !DSD_PLATFORM_WIN_NATIVE
    rc |= tree_step(expect_moves_in("dsd_neo_moves", dsd_move_to_free_by_look) == 0, "moves without the system's");
    /* Every kind of thing there is in the way of every other, and of itself. */
    rc |= tree_step(dsd_mkdir("dsd_neo_a", 0700) == 0 && dsd_mkdir("dsd_neo_b", 0700) == 0
                        && write_text_file("dsd_neo_f", "f") == 0,
                    "setup");
    const char* const ways[][2] = {{"dsd_neo_a", "dsd_neo_b"}, {"dsd_neo_a", "dsd_neo_f"}, {"dsd_neo_a", "dsd_neo_a"}};
    for (size_t i = 0; i < sizeof ways / sizeof ways[0]; i++) {
        errno = 0;
        rc |= tree_step(dsd_move_to_free_by_look(ways[i][0], ways[i][1], DSD_PATH_TYPE_DIR) == -1 && errno == EEXIST,
                        ways[i][1]);
    }
    (void)dsd_rmdir("dsd_neo_a");
    (void)dsd_rmdir("dsd_neo_b");
    (void)dsd_remove_file("dsd_neo_f");
#else
    /* One name that is UTF-8 and one that is not have no call in common that reads both. */
    rc |= tree_step(write_text_file("dsd_neo_\xC3\xA9", "f") == 0, "setup");
    errno = 0;
    rc |= tree_step(dsd_move_to_free("dsd_neo_\xC3\xA9", "dsd_neo_\xE9", DSD_PATH_TYPE_FILE) == -1 && errno == EINVAL,
                    "a pair in two encodings");
    errno = 0;
    rc |= tree_step(dsd_move_over("dsd_neo_\xC3\xA9", "dsd_neo_\xE9") == -1 && errno == EINVAL,
                    "a pair in two encodings, over");
    rc |= tree_step(dsd_remove_file("dsd_neo_\xC3\xA9") == 0, "the file stays");
#endif
    errno = 0;
    rc |= tree_step(dsd_move_to_free("dsd_neo_none", "dsd_neo_to", DSD_PATH_TYPE_DIR) == -1 && errno == ENOENT,
                    "a folder that is not there");
    errno = 0;
    rc |= tree_step(dsd_move_to_free("dsd_neo_none", "dsd_neo_to", DSD_PATH_TYPE_FILE) == -1 && errno == ENOENT,
                    "a file that is not there");
    return rc;
}

/* Everything in a folder, by name; all of it synced; all of it removed. */
static int
expect_trees(void) {
    const char* const root = "dsd_neo_tree";
    dir_list_probe probe = {"\xC3\xA4", 0, 0};
    int ok = dsd_mkdir(root, 0700) == 0 && dsd_mkdir("dsd_neo_tree/\xC3\xA4", 0700) == 0;
    ok = ok && dsd_mkdir("dsd_neo_tree/b", 0700) == 0 && dsd_mkdir("dsd_neo_tree/b/c", 0700) == 0;
    ok = ok && write_text_file("dsd_neo_tree/file", "1") == 0 && write_text_file("dsd_neo_tree/b/c/file", "2") == 0;
    ok = ok && dsd_dir_list_all(root, dir_list_probe_entry, &probe) == 0 && probe.seen_want == 1
         && probe.seen_other == 2;
    ok = ok && dsd_sync_tree(root) == 0 && dsd_sync_tree("dsd_neo_tree/") == 0;
    ok = ok && file_text_is("dsd_neo_tree/b/c/file", "2");
    ok = ok && dsd_sync_tree("dsd_neo_tree/none") == -1 && dsd_remove_tree("dsd_neo_tree/none") == -1;
    ok = ok && dsd_sync_tree("dsd_neo_tree/file") == -1 && dsd_remove_tree("dsd_neo_tree/file") == -1;
    ok = dsd_remove_tree("dsd_neo_tree/") == 0 && ok;
    return tree_step(ok && !dsd_path_exists_nofollow(root), "a tree");
}

/* The folder @p depth levels below the working one, each called @p name, made or, not @p make, named. */
static int
tree_deep(char* out, size_t size, const char* name, int depth, int make) {
    size_t at = 0;
    for (int i = 0; i < depth; i++) {
        const int n = DSD_SNPRINTF(out + at, size - at, "%s%s", i > 0 ? "/" : "", name);
        if (n <= 0 || (size_t)n >= size - at) {
            errno = ENAMETOOLONG;
            return -1;
        }
        at += (size_t)n;
        if (make && dsd_mkdir(out, 0700) != 0) {
            return -1;
        }
    }
    return 0;
}

/* Nothing in it is left out in silence: not for its long path, nor for how deep it lies. */
static int
expect_trees_whole(void) {
    static char path[4096];
    static char name[201];
    int rc = tree_step(tree_deep(path, sizeof path, "dsd_neo_d", 20, 1) == 0, "deep folders");
    rc |= tree_step(dsd_sync_tree("dsd_neo_d") == -1 && dsd_remove_tree("dsd_neo_d") == -1, "too deep");
    rc |= tree_step(dsd_path_exists_nofollow(path) == 1, "too deep, and as it was");
    rc |= tree_step(tree_deep(path, sizeof path, "dsd_neo_d", 10, 0) == 0 && dsd_remove_tree(path) == 0
                        && dsd_remove_tree("dsd_neo_d") == 0,
                    "deep folders removed");
    DSD_MEMSET(name, 'n', sizeof name - 1U);
    /* Longer than the 1,024 characters dsd_dir_list() looks at, and, where the system takes it, than any path here. */
    for (int depth = 6; depth <= 11; depth += 5) {
        const int made = tree_deep(path, sizeof path, name, depth, 1) == 0;
        if (!made) {
            (void)tree_step(errno == ENAMETOOLONG || errno == ENOENT, "a long path that cannot be made");
        }
        const int fits = depth == 6;
        rc |= tree_step(!made || (dsd_sync_tree(name) == 0) == fits, "a long path synced");
        rc |= tree_step((!fits && made) || dsd_remove_tree(name) == 0, "a long path removed");
        if (!fits && made) {
            rc |= tree_step(dsd_remove_tree(name) == -1 && errno == ENAMETOOLONG, "a path that is too long");
            for (int left = depth; left > 0; left--) {
                rc |= tree_step(tree_deep(path, sizeof path, name, left, 0) == 0 && dsd_rmdir(path) == 0,
                                "its folders, one by one");
            }
        }
    }
    return rc;
}

#if !DSD_PLATFORM_WIN_NATIVE
/* No link is followed, however it is spelled, nor passed over; and what cannot be looked at is an error. */
static int
expect_trees_and_links(void) {
    int rc = tree_step(dsd_mkdir("dsd_neo_other", 0700) == 0 && write_text_file("dsd_neo_other/file", "3") == 0
                           && dsd_mkdir("dsd_neo_tree", 0700) == 0 && dsd_mkdir("dsd_neo_tree/b", 0700) == 0
                           && symlink("dsd_neo_other", "dsd_neo_link") == 0,
                       "setup");
    static const char* const spellings[] = {"dsd_neo_link",   "dsd_neo_link/",   "dsd_neo_link//",
                                            "dsd_neo_link/.", "dsd_neo_link/./", "dsd_neo_link/b/.."};
    for (size_t i = 0; i < sizeof spellings / sizeof spellings[0]; i++) {
        errno = 0;
        const int refused = i < 3U ? ENOTDIR : EINVAL; /* the name of the link, or no name of its own */
        rc |= tree_step(dsd_remove_tree(spellings[i]) == -1 && errno == refused, spellings[i]);
        errno = 0;
        rc |= tree_step(dsd_sync_tree(spellings[i]) == -1 && errno == refused, spellings[i]);
    }
    rc |= tree_step(unlink("dsd_neo_link") == 0 && file_text_is("dsd_neo_other/file", "3"), "the link's folder");
    rc |= tree_step(symlink("../../dsd_neo_other", "dsd_neo_tree/b/link") == 0, "setup");
    rc |= tree_step(dsd_sync_tree("dsd_neo_tree") == -1 && dsd_remove_tree("dsd_neo_tree") == -1, "a link inside");
    rc |= tree_step(unlink("dsd_neo_tree/b/link") == 0 && file_text_is("dsd_neo_other/file", "3"), "its folder");
    if (geteuid() != 0) {
        rc |=
            tree_step(write_text_file("dsd_neo_tree/b/file", "4") == 0 && chmod("dsd_neo_tree/b", 0400) == 0, "setup");
        rc |= tree_step(dsd_sync_tree("dsd_neo_tree") == -1 && dsd_remove_tree("dsd_neo_tree") == -1,
                        "a folder whose entries cannot be looked at");
        rc |= tree_step(chmod("dsd_neo_tree/b", 0700) == 0 && file_text_is("dsd_neo_tree/b/file", "4"), "its file");
    }
    rc |= tree_step(dsd_remove_tree("dsd_neo_tree") == 0 && dsd_remove_tree("dsd_neo_other") == 0, "all of it removed");
    return rc;
}
#endif

#if DSD_PLATFORM_WIN_NATIVE
#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif
/* A symbolic link to a folder is a reparse point, a link, not a folder. Creating one needs the privilege or developer
   mode; without either the case is skipped. */
static int
expect_path_type_reparse_point(void) {
    const wchar_t* folder = L"dsd_neo_type_folder.tmp";
    const wchar_t* link_name = L"dsd_neo_type_link.tmp";
    (void)RemoveDirectoryW(link_name);
    (void)RemoveDirectoryW(folder);
    if (!CreateDirectoryW(folder, NULL)) {
        return 1;
    }
    int ok = 1;
    if (CreateSymbolicLinkW(link_name, folder,
                            SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        dsd_path_type type = DSD_PATH_TYPE_DIR;
        ok = dsd_path_type_nofollow("dsd_neo_type_link.tmp", &type) == 1 && type == DSD_PATH_TYPE_LINK;
        ok = RemoveDirectoryW(link_name) && ok;
    } else {
        DSD_FPRINTF(stderr, "skipping the reparse point type case: no symbolic link (error %lu)\n",
                    (unsigned long)GetLastError());
    }
    ok = RemoveDirectoryW(folder) && ok;
    return ok ? 0 : 1;
}
#endif

#if !DSD_PLATFORM_WIN_NATIVE
/* Across volumes both helpers fail with EXDEV and leave the source alone: never a copy. Skipped where no second
   volume is at hand (/dev/shm on another device than the working directory). */
static int
expect_move_helpers_refuse_other_volume(void) {
    struct stat here;
    struct stat there;
    if (stat(".", &here) != 0 || stat("/dev/shm", &there) != 0 || here.st_dev == there.st_dev) {
        return 0;
    }
    const char* const from = "dsd_neo_xdev_from.tmp";
    char to[128];
    DSD_SNPRINTF(to, sizeof to, "/dev/shm/dsd_neo_xdev_%ld.tmp", (long)getpid());
    (void)remove(to);
    int left = -1;
    int ok = write_text_file(from, "stay") == 0;
    errno = 0;
    ok = ok && dsd_rename_noreplace(from, to, &left) == -1 && errno == EXDEV;
    ok = ok && file_text_is(from, "stay") && !file_exists(to);
    errno = 0;
    ok = ok && dsd_replace_file_with_temp(from, to) == -1 && errno == EXDEV;
    ok = ok && file_text_is(from, "stay") && !file_exists(to);
    (void)remove(from);
    (void)remove(to);
    return ok ? 0 : 1;
}

#endif

/* Issue #697: dsd_path_same_file() names one file however the path spells it (another spelling, a hard link; a symbolic
   link on POSIX, another case of the name on Windows), tells two files apart, and refuses a missing file or an empty
   argument. */
static int
expect_path_same_file(void) {
    const char* dir = "dsd_neo_same_file";
    const char* file = "dsd_neo_same_file/a.csv";
    const char* spelled = "dsd_neo_same_file/./../dsd_neo_same_file/a.csv";
    const char* hard = "dsd_neo_same_file/hard.csv";
    const char* other = "dsd_neo_same_file/b.csv";
    const char* missing = "dsd_neo_same_file/missing.csv";
    (void)dsd_mkdir(dir, 0700);
    int ok = write_text_file(file, "a") == 0 && write_text_file(other, "a") == 0;
    int same = -1;
    ok = ok && dsd_path_same_file(file, file, &same) == 0 && same == 1;
    same = -1;
    ok = ok && dsd_path_same_file(file, spelled, &same) == 0 && same == 1;
    same = -1;
    ok = ok && dsd_path_same_file(file, other, &same) == 0 && same == 0;
#if DSD_PLATFORM_WIN_NATIVE
    /* NTFS ignores case and takes a backslash; a hard link, unlike a symbolic one, needs no privilege. */
    same = -1;
    ok = ok && dsd_path_same_file(file, "DSD_NEO_SAME_FILE\\A.CSV", &same) == 0 && same == 1;
    same = -1;
    ok = ok && CreateHardLinkA(hard, file, NULL) && dsd_path_same_file(hard, file, &same) == 0 && same == 1;
#else
    const char* soft = "dsd_neo_same_file/soft.csv";
    same = -1;
    ok = ok && symlink("a.csv", soft) == 0 && dsd_path_same_file(soft, file, &same) == 0 && same == 1;
    if (dir_takes_hard_links(dir)) {
        same = -1;
        ok = ok && link(file, hard) == 0 && dsd_path_same_file(hard, file, &same) == 0 && same == 1;
    }
#endif
    same = -1;
    errno = 0;
    ok = ok && dsd_path_same_file(file, missing, &same) == -1 && errno == ENOENT && same == 0;
    same = -1;
    errno = 0;
    ok = ok && dsd_path_same_file(missing, file, &same) == -1 && errno == ENOENT && same == 0;
    same = -1;
    errno = 0;
    ok = ok && dsd_path_same_file("", file, &same) == -1 && errno == EINVAL && same == 0;
    errno = 0;
    ok = ok && dsd_path_same_file(file, NULL, &same) == -1 && errno == EINVAL;
    errno = 0;
    ok = ok && dsd_path_same_file(file, file, NULL) == -1 && errno == EINVAL;
    if (!ok) {
        DSD_FPRINTF(stderr, "same file: a path, its spellings or links, or the error cases\n");
    }
#if !DSD_PLATFORM_WIN_NATIVE
    (void)remove(soft);
#endif
    (void)remove(hard);
    (void)remove(other);
    (void)remove(file);
    ok = dsd_test_rmdir(dir) == 0 && ok;
    return ok ? 0 : 1;
}

/* dsd_path_is_readable_file() takes a file and a link to one, and nothing else. */
static int
expect_readable_file(void) {
    const char* dir = "dsd_neo_readable";
    const char* file = "dsd_neo_readable/a.csv";
    if (dsd_mkdir(dir, 0700) != 0) {
        DSD_FPRINTF(stderr, "readable file: %s cannot be made, or is there already\n", dir);
        return 1;
    }
    int ok = write_text_file(file, "a") == 0 && dsd_path_is_readable_file(file) == 1;
    ok = ok && dsd_path_is_readable_file("dsd_neo_readable/./../dsd_neo_readable/a.csv") == 1;
    ok = ok && dsd_path_is_readable_file(dir) == 0;
    ok = ok && dsd_path_is_readable_file("dsd_neo_readable/missing.csv") == 0;
    ok = ok && dsd_path_is_readable_file("dsd_neo_readable/a.csv/under") == 0;
    ok = ok && dsd_path_is_readable_file("") == 0 && dsd_path_is_readable_file(NULL) == 0;
#if DSD_PLATFORM_WIN_NATIVE
    ok = ok && dsd_path_is_readable_file("NUL") == 0;
#else
    const char* soft = "dsd_neo_readable/soft.csv";
    const char* dangling = "dsd_neo_readable/dangling.csv";
    const char* folder = "dsd_neo_readable/folder";
    ok = ok && symlink("a.csv", soft) == 0 && dsd_path_is_readable_file(soft) == 1;
    ok = ok && symlink("nowhere", dangling) == 0 && dsd_path_is_readable_file(dangling) == 0;
    ok = ok && symlink(".", folder) == 0 && dsd_path_is_readable_file(folder) == 0;
    /* A privileged account may read it all the same. */
    ok = ok && chmod(file, 0) == 0;
    FILE* const opened = fopen(file, "rb");
    ok = ok && dsd_path_is_readable_file(file) == (opened != NULL ? 1 : 0);
    if (opened) {
        (void)fclose(opened);
    }
    (void)remove(folder);
    (void)remove(dangling);
    (void)remove(soft);
#endif
    (void)remove(file);
    ok = dsd_test_rmdir(dir) == 0 && ok;
    if (!ok) {
        DSD_FPRINTF(stderr, "readable file: a file, a link, or what is neither\n");
    }
    return ok ? 0 : 1;
}

/* Set @p path's modification time to @p seconds since the Unix epoch (and access time with it), the file and its size
   left as they are. 0 on success; 1, setting nothing, when this build's time_t cannot hold @p seconds. */
static int
set_file_mtime(const char* path, int64_t seconds) {
#if DSD_PLATFORM_WIN_NATIVE
    HANDLE h = CreateFileA(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    const ULONGLONG ticks = (ULONGLONG)(seconds + 11644473600LL) * 10000000ULL;
    FILETIME when;
    when.dwLowDateTime = (DWORD)(ticks & 0xFFFFFFFFULL);
    when.dwHighDateTime = (DWORD)(ticks >> 32);
    const int ok = SetFileTime(h, NULL, &when, &when) != 0;
    CloseHandle(h);
    return ok ? 0 : -1;
#else
    const time_t when = (time_t)seconds;
    if ((int64_t)when != seconds) {
        return 1; /* a 32-bit time_t: the date would land elsewhere */
    }
    struct timespec times[2];
    times[0].tv_sec = when;
    times[0].tv_nsec = 0;
    times[1] = times[0];
    return utimensat(AT_FDCWD, path, times, 0);
#endif
}

/* @p path's modification time in whole seconds as the file system stored it, read apart from dsd_path_file_identity()
   (stat() on POSIX; GetFileAttributesExA() on Windows, whose _stat64() under Wine wraps a date past 2038): a file
   system may clamp a date it cannot keep. */
static int
stored_mtime(const char* path, int64_t* seconds) {
#if DSD_PLATFORM_WIN_NATIVE
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &data)) {
        return -1;
    }
    const ULONGLONG ticks = ((ULONGLONG)data.ftLastWriteTime.dwHighDateTime << 32) | data.ftLastWriteTime.dwLowDateTime;
    *seconds = (int64_t)(ticks / 10000000ULL) - 11644473600LL;
#else
    struct stat st;
    if (stat(path, &st) != 0) {
        return -1;
    }
    *seconds = (int64_t)st.st_mtime;
#endif
    return 0;
}

/* Issue #902: dsd_path_file_identity() reads one regular file's identity. Read twice it is equal; written to, or another
   file renamed over its name, it is not; another file's of another size is not, while one of the same size and time
   is (the decided limit); a folder, a link (POSIX), a FIFO (POSIX) or a device (Windows), a missing name and an empty
   argument have none. */
static int
expect_path_file_identity(void) {
    const char* dir = "dsd_neo_file_identity";
    const char* file = "dsd_neo_file_identity/a.wav";
    const char* other = "dsd_neo_file_identity/b.wav";
    const char* missing = "dsd_neo_file_identity/missing.wav";
    const char* twin = "dsd_neo_file_identity/twin.wav";
    // Only in a folder this run made: a name already there is left alone, never written or removed.
    if (dsd_mkdir(dir, 0700) != 0) {
        DSD_FPRINTF(stderr, "file identity: could not make %s (left from an earlier run?)\n", dir);
        return 1;
    }
    int ok = write_text_file(file, "aaaa") == 0 && write_text_file(other, "bbbbbb") == 0
             && write_text_file(twin, "cccc") == 0;
    dsd_file_identity_t first = {0};
    dsd_file_identity_t again = {0};
    dsd_file_identity_t moved = {0};
    ok = ok && dsd_path_file_identity(file, &first) == 0 && first.kind != 0 && first.size == 4;
    ok = ok && dsd_path_file_identity(file, &again) == 0 && dsd_file_identity_equal(&first, &again);
    ok =
        ok && dsd_path_file_identity(other, &moved) == 0 && moved.size == 6 && !dsd_file_identity_equal(&first, &moved);
    /* Written to in place: the same size, only its modification time moved, set explicitly a day apart rather than
       left to two writes landing on different file-system clock ticks. */
    ok = ok && set_file_mtime(file, 1700000000) == 0 && dsd_path_file_identity(file, &first) == 0
         && first.mtime_s == 1700000000 && first.mtime_ns == 0;
    ok = ok && set_file_mtime(file, 1700086400) == 0 && dsd_path_file_identity(file, &again) == 0
         && again.size == first.size && !dsd_file_identity_equal(&first, &again);
    if (!ok) {
        DSD_FPRINTF(stderr, "file identity: the modification time alone tells a rewrite apart\n");
    }
    /* The decided limit: no device, inode or file id is compared (FAT renumbers a file, a remount a volume), so
       another file with exactly the same size and modification time reads as the same one. */
    dsd_file_identity_t twins[2] = {{0}};
    ok = ok && set_file_mtime(file, 1700000000) == 0 && set_file_mtime(twin, 1700000000) == 0
         && dsd_path_file_identity(file, &twins[0]) == 0 && dsd_path_file_identity(twin, &twins[1]) == 0
         && dsd_file_identity_equal(&twins[0], &twins[1]);
    if (!ok) {
        DSD_FPRINTF(stderr, "file identity: another file of the same size and time reads as the same\n");
    }
    /* A date past 2262, where nanoseconds since 1970 would overflow 64 bits, reads whole (2300-01-01): asked only where
       time_t holds it and the file system stored it as set (one may clamp it), read back on its own first. */
    const int64_t year_2300 = 10413792000LL;
    int64_t stored = 0;
    dsd_file_identity_t late = {0};
    if (set_file_mtime(file, year_2300) == 0 && stored_mtime(file, &stored) == 0 && stored == year_2300) {
        ok = ok && dsd_path_file_identity(file, &late) == 0 && late.mtime_s == year_2300 && late.mtime_ns == 0;
    } else {
        DSD_FPRINTF(stdout, "SKIP file identity: this build or file system keeps no date in 2300\n");
    }
    ok = ok && dsd_path_file_identity(file, &first) == 0 && dsd_path_file_identity(other, &moved) == 0;
    ok = ok && dsd_replace_file_with_temp(other, file) == 0 && dsd_path_file_identity(file, &again) == 0
         && !dsd_file_identity_equal(&first, &again) && dsd_file_identity_equal(&moved, &again);
    // Starts as a file's so each failure's kind == 0 shows the call cleared it.
    dsd_file_identity_t none = {.kind = 1, .size = 1};
    errno = 0;
    ok = ok && dsd_path_file_identity(missing, &none) == -1 && errno == ENOENT && none.kind == 0;
    errno = 0;
    ok = ok && dsd_path_file_identity(dir, &none) == -1 && errno == EISDIR && none.kind == 0;
    // A name under a regular file, or under a folder that is not there, was never looked up: ENOTDIR, never the
    // ENOENT of a name missing from a folder that is there.
    errno = 0;
    ok = ok && dsd_path_file_identity("dsd_neo_file_identity/a.wav/r.wav", &none) == -1 && errno == ENOTDIR;
    errno = 0;
    ok = ok && dsd_path_file_identity("dsd_neo_file_identity/none/r.wav", &none) == -1 && errno == ENOTDIR;
    errno = 0;
    ok = ok && dsd_path_file_identity("dsd_neo_file_identity/none.wav", &none) == -1 && errno == ENOENT;
#if !DSD_PLATFORM_WIN_NATIVE
    const char* soft = "dsd_neo_file_identity/soft.wav";
    errno = 0;
    ok = ok && symlink("a.wav", soft) == 0 && dsd_path_file_identity(soft, &none) == -1 && errno == ELOOP;
    /* Read, and no file: ENODEV, never EIO (which a failed read gives, and says nothing about the name). */
    // A parent that does not resolve (a link to itself: too many links on the way) is a lookup that failed (EMLINK),
    // never read as a link at the name (ELOOP).
    // ENOENT only for a name not in a folder that is there: under a dangling link the name was never looked up
    // (ENOTDIR), as under a regular file.
    const char* dangling = "dsd_neo_file_identity/dangling";
    errno = 0;
    ok = ok && symlink("nowhere", dangling) == 0
         && dsd_path_file_identity("dsd_neo_file_identity/dangling/r.wav", &none) == -1 && errno == ENOTDIR;
    const char* loop = "dsd_neo_file_identity/loop";
    errno = 0;
    ok = ok && symlink("loop", loop) == 0 && dsd_path_file_identity("dsd_neo_file_identity/loop/r.wav", &none) == -1
         && errno == EMLINK && none.kind == 0;
    const char* fifo = "dsd_neo_file_identity/fifo.wav";
    errno = 0;
    ok =
        ok && mkfifo(fifo, 0600) == 0 && dsd_path_file_identity(fifo, &none) == -1 && errno == ENODEV && none.kind == 0;
#else
    /* A device opens under a name too: read, and no file. */
    errno = 0;
    ok = ok && dsd_path_file_identity("NUL", &none) == -1 && errno == ENODEV && none.kind == 0;
#endif
    errno = 0;
    ok = ok && dsd_path_file_identity("", &none) == -1 && errno == EINVAL;
    errno = 0;
    ok = ok && dsd_path_file_identity(file, NULL) == -1 && errno == EINVAL;
    DSD_MEMSET(&none, 0, sizeof none);
    ok = ok && !dsd_file_identity_equal(&none, &none) && !dsd_file_identity_equal(NULL, &first);
    if (!ok) {
        DSD_FPRINTF(stderr, "file identity: equal, changed, replaced, another file, or the error cases\n");
    }
#if !DSD_PLATFORM_WIN_NATIVE
    (void)remove(fifo);
    (void)remove(loop);
    (void)remove(dangling);
    (void)remove(soft);
#endif
    (void)remove(twin);
    (void)remove(other);
    (void)remove(file);
    ok = dsd_test_rmdir(dir) == 0 && ok;
    return ok ? 0 : 1;
}

/* Issue #902: dsd_file_stream_identity() reads what was opened: the same identity as the name's, and on POSIX still the
   opened file's once another file takes the name (an export checks the file it copies, not the name again). */
static int
expect_file_stream_identity(void) {
    const char* dir = "dsd_neo_stream_identity";
    const char* file = "dsd_neo_stream_identity/a.wav";
    const char* other = "dsd_neo_stream_identity/b.wav";
    // Only in a folder this run made: a name already there is left alone, never written or removed.
    if (dsd_mkdir(dir, 0700) != 0) {
        DSD_FPRINTF(stderr, "file identity: could not make %s (left from an earlier run?)\n", dir);
        return 1;
    }
    int ok = write_text_file(file, "aaaa") == 0 && write_text_file(other, "bbbbbb") == 0;
    dsd_file_identity_t named = {0};
    dsd_file_identity_t opened = {0};
    FILE* fp = ok ? dsd_fopen_existing_regular_file(file, "rb") : NULL;
    ok = ok && fp != NULL && dsd_path_file_identity(file, &named) == 0 && dsd_file_stream_identity(fp, &opened) == 0
         && dsd_file_identity_equal(&named, &opened);
#if !DSD_PLATFORM_WIN_NATIVE
    dsd_file_identity_t after = {0};
    ok = ok && dsd_replace_file_with_temp(other, file) == 0 && dsd_file_stream_identity(fp, &after) == 0
         && dsd_file_identity_equal(&opened, &after) && after.size == 4;
#endif
    if (fp) {
        (void)fclose(fp);
    }
    // Starts as a file's so each failure's kind == 0 shows the call cleared it.
    dsd_file_identity_t none = {.kind = 1, .size = 1};
    errno = 0;
    ok = ok && dsd_file_stream_identity(NULL, &none) == -1 && errno == EINVAL && none.kind == 0;
    if (!ok) {
        DSD_FPRINTF(stderr, "stream identity: the opened file's, or the error case\n");
    }
    (void)remove(other);
    (void)remove(file);
    ok = dsd_test_rmdir(dir) == 0 && ok;
    return ok ? 0 : 1;
}

/* Issue #902: a recording under an absolute path longer than MAX_PATH (Qt lists those on Windows) has an identity, and
   opens as a regular file: on Windows both take it in extended-length form. The file is made without the helpers. */
#if DSD_PLATFORM_WIN_NATIVE
/* "\\?\" + @p path, '/' as '\\': the test makes and removes the deep tree itself, past what plain calls reach. */
static wchar_t*
long_path_wide(const char* path) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    // A share's path (\\server\share\...) takes the extended UNC form (\\?\UNC\server\share\...), as the
    // production converter makes it; a drive path takes \\?\ before it.
    const int unc = (path[0] == '\\' || path[0] == '/') && (path[1] == '\\' || path[1] == '/');
    const wchar_t* prefix = unc ? L"\\\\?\\UNC" : L"\\\\?\\";
    const size_t prefix_len = wcslen(prefix);
    wchar_t* out = n > 0 ? (wchar_t*)malloc((size_t)n * sizeof(wchar_t) + prefix_len * sizeof(wchar_t)) : NULL;
    if (!out) {
        return NULL;
    }
    DSD_MEMCPY(out, prefix, prefix_len * sizeof(wchar_t));
    (void)MultiByteToWideChar(CP_UTF8, 0, unc ? path + 1 : path, -1, out + prefix_len, n);
    for (wchar_t* c = out + prefix_len; *c != L'\0'; c++) {
        *c = *c == L'/' ? L'\\' : *c;
    }
    return out;
}

static int
long_path_op(const char* path, int op) {
    wchar_t* wide = long_path_wide(path);
    if (!wide) {
        return -1;
    }
    BOOL done = FALSE;
    if (op == 0) {
        done = CreateDirectoryW(wide, NULL);
    } else if (op == 1) {
        HANDLE h = CreateFileW(wide, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD wrote = 0;
        done = h != INVALID_HANDLE_VALUE && WriteFile(h, "long", 4, &wrote, NULL) && wrote == 4;
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    } else if (op == 2) {
        done = DeleteFileW(wide);
    } else {
        done = RemoveDirectoryW(wide);
    }
    free(wide);
    return done ? 0 : -1;
}
#else
static int
long_path_op(const char* path, int op) {
    if (op == 0) {
        return dsd_mkdir(path, 0700);
    }
    if (op == 1) {
        return write_text_file(path, "long");
    }
    return op == 2 ? remove(path) : dsd_test_rmdir(path);
}
#endif

static int
expect_long_path_identity(void) {
    char cwd[DSD_TEST_PATH_MAX];
    if (dsd_path_canonical(".", cwd, sizeof cwd) != 0) {
        DSD_FPRINTF(stderr, "long path identity: . did not resolve\n");
        return 1;
    }

    enum { kLevels = 5 };

    char dirs[kLevels][DSD_TEST_PATH_MAX];
    const char* part = "dsd_neo_long_identity_aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    int made = 0;
    int ok = 1;
    for (int i = 0; i < kLevels && ok; i++) {
        DSD_SNPRINTF(dirs[i], sizeof dirs[i], "%s/%s", i == 0 ? cwd : dirs[i - 1], part);
        ok = long_path_op(dirs[i], 0) == 0;
        made += ok;
    }
    /* The file only once every level is there, and each removed only when this run made it. */
    char file[DSD_TEST_PATH_MAX] = "";
    int created = 0;
    if (ok && made == kLevels) {
        DSD_SNPRINTF(file, sizeof file, "%s/r.wav", dirs[kLevels - 1]);
        created = strlen(file) > 260 && long_path_op(file, 1) == 0;
    }
    ok = ok && created;
    dsd_file_identity_t id = {0};
    dsd_file_identity_t opened = {0};
    ok = ok && dsd_path_file_identity(file, &id) == 0 && id.size == 4;
    FILE* fp = ok ? dsd_fopen_existing_regular_file(file, "rb") : NULL;
    ok = ok && fp != NULL && dsd_file_stream_identity(fp, &opened) == 0 && dsd_file_identity_equal(&id, &opened);
    if (fp) {
        (void)fclose(fp);
    }
    if (!ok) {
        DSD_FPRINTF(stderr, "long path identity: a file past MAX_PATH has none, or does not open\n");
    }
    if (created) {
        ok = long_path_op(file, 2) == 0 && ok;
    }
    for (int i = made - 1; i >= 0; i--) {
        ok = long_path_op(dirs[i], 3) == 0 && ok;
    }
    return ok ? 0 : 1;
}

/* Paths about MAX_PATH long. Windows refuses a plain one of 260 characters or more (a folder it creates, of 248 or
   more), counted before ".." is resolved, so the helpers hand those over in extended-length form. Elsewhere the same
   lengths are nothing special, and the same calls must work. */
enum { LONG_TREE_FOLDERS = 12, LONG_TREE_STEP = 50 };

typedef struct {
    char folders[LONG_TREE_FOLDERS][DSD_TEST_PATH_MAX]; /* made, outermost first */
    int made;
    char plain[DSD_TEST_PATH_MAX];  /* the first file's absolute name */
    char folder[DSD_TEST_PATH_MAX]; /* the innermost folder and two names in it, as the helpers are given them */
    char file[DSD_TEST_PATH_MAX];
    char other[DSD_TEST_PATH_MAX];
} long_tree;

/* Whether all of it is gone: a folder left would fail every later run in this folder. */
static int
long_tree_remove(const long_tree* tree) {
    int ok = 1;
    for (int i = tree->made - 1; i >= 0; i--) {
        if (dsd_test_rmdir(tree->folders[i]) != 0) {
            DSD_FPRINTF(stderr, "long paths: %s was left: %s\n", tree->folders[i], strerror(errno));
            ok = 0;
        }
    }
    return ok;
}

/* Append '/' and @p count of @p c to @p path (DSD_TEST_PATH_MAX). */
static int
long_path_append(char* path, char c, size_t count) {
    const size_t len = strlen(path);
    if (len + count + 2U > DSD_TEST_PATH_MAX) {
        return -1;
    }
    path[len] = '/';
    DSD_MEMSET(path + len + 1U, c, count);
    path[len + count + 1U] = '\0';
    return 0;
}

/* How many bytes @p path has more than characters as the system counts them: UTF-16 units on Windows. */
static size_t
long_path_extra_bytes(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    wchar_t* wide = dsd_win32_utf8_path_to_wide(path);
    const size_t extra = wide ? strlen(path) - wcslen(wide) : 0U;
    free(wide);
    return extra;
#else
    (void)path;
    return 0;
#endif
}

/* Folders under @p base until a file name there makes a path of exactly @p length characters. 1 when @p base itself
   leaves no room for one: a build folder that deep cannot hold the case. */
static int
long_tree_make(long_tree* tree, const char* base, size_t length) {
    DSD_MEMSET(tree, 0, sizeof *tree);
    char* path = tree->folder;
    DSD_SNPRINTF(path, DSD_TEST_PATH_MAX, "%s/lp%u", base, (unsigned)length);
    length += long_path_extra_bytes(base);
    if (strlen(path) + 3U > length) {
        DSD_FPRINTF(stderr, "long paths: no room for a path of %u bytes under %s, left out\n", (unsigned)length, base);
        return 1;
    }
    for (;;) {
        if (tree->made == LONG_TREE_FOLDERS || dsd_mkdir(path, 0700) != 0) {
            DSD_FPRINTF(stderr, "long paths: no folder of %u characters: %s\n", (unsigned)strlen(path),
                        strerror(errno));
            return -1;
        }
        DSD_SNPRINTF(tree->folders[tree->made++], DSD_TEST_PATH_MAX, "%s", path);
        if (strlen(path) + LONG_TREE_STEP + 10U >= length) {
            break;
        }
        if (long_path_append(path, 'd', LONG_TREE_STEP - 1U) != 0) {
            return -1;
        }
    }
    const size_t used = strlen(path);
    DSD_SNPRINTF(tree->plain, sizeof tree->plain, "%s", path);
    if (long_path_append(tree->plain, 'f', length - used - 1U) != 0) {
        return -1;
    }
    DSD_SNPRINTF(tree->file, sizeof tree->file, "%s", tree->plain);
    DSD_SNPRINTF(tree->other, sizeof tree->other, "%s", tree->plain);
    tree->other[length - 1U] = 'g';
    return 0;
}

static int
long_file_text_is(const char* path, const char* text) {
    char buf[32] = {0};
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (!fp) {
        return 0;
    }
    const size_t n = fread(buf, 1, sizeof buf - 1U, fp);
    (void)fclose(fp);
    dsd_stat_t st;
    DSD_MEMSET(&st, 0, sizeof st);
    return n == strlen(text) && strcmp(buf, text) == 0 && dsd_stat_path(path, &st) == 0 && dsd_stat_is_regular(&st)
           && (size_t)st.st_size == n;
}

static int
long_step(int done, const char* step, const long_tree* tree) {
    if (!done) {
        DSD_FPRINTF(stderr, "long paths: %s failed (errno %d) for the %u characters of %s\n", step, errno,
                    (unsigned)strlen(tree->file), tree->file);
    }
    return done;
}

static int
long_tree_open(const long_tree* tree) {
    int ok = long_step(write_text_file(tree->file, "one") == 0, "create", tree);
    ok = ok && long_step(long_file_text_is(tree->file, "one"), "read or stat", tree);
    FILE* fp = ok ? dsd_fopen_private(tree->file, "rb") : NULL;
    ok = ok && long_step(fp != NULL, "open to read", tree);
    if (fp) {
        (void)fclose(fp);
    }
    errno = 0;
    fp = ok ? dsd_fopen_private(tree->file, "wbx") : NULL;
    ok = ok && long_step(fp == NULL && errno == EEXIST, "refusing an exclusive create", tree);
    if (fp) {
        (void)fclose(fp);
    }
    fp = ok ? dsd_fopen_append_existing_regular(tree->file) : NULL;
    ok = ok && long_step(fp != NULL, "open to append", tree);
    if (fp) {
        const int wrote = fputs("+", fp) >= 0;
        ok = fclose(fp) == 0 && wrote && ok;
    }
    return ok && long_step(long_file_text_is(tree->file, "one+"), "append", tree);
}

static int
long_tree_move(const long_tree* tree) {
    int left = -1;
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    int ok = long_step(dsd_rename_noreplace(tree->file, tree->other, &left) == 0 && left == 0, "rename", tree);
    ok = ok && long_step(dsd_path_exists_nofollow(tree->file) == 0, "absence after the rename", tree);
    ok = ok
         && long_step(dsd_path_type_nofollow(tree->other, &type) == 1 && type == DSD_PATH_TYPE_FILE, "path type", tree);
    ok = ok && long_step(long_file_text_is(tree->other, "one+"), "read after the rename", tree);

    char temp[DSD_TEST_PATH_MAX] = {0};
    FILE* fp = ok ? dsd_fopen_private_temp_for_replace(tree->other, temp, sizeof temp, "wb") : NULL;
    ok = ok && long_step(fp != NULL, "temp file", tree);
    if (fp) {
        const int wrote = fputs("two", fp) >= 0;
        ok = fclose(fp) == 0 && wrote && ok;
        if (!long_step(dsd_replace_file_with_temp(temp, tree->other) == 0, "replace", tree)) {
            (void)dsd_remove_file(temp);
            ok = 0;
        }
    }
    return ok && long_step(long_file_text_is(tree->other, "two"), "read after the replace", tree);
}

static int
long_count_entry(const char* name, void* user) {
    (void)name;
    ++*(int*)user;
    return 0;
}

/* Whether @p a and @p b are one text, either separator taken for the other. */
static int
long_same_text(const char* a, const char* b) {
    size_t i = 0;
    while (a[i] != '\0' && (a[i] == b[i] || (dsd_test_is_path_sep(a[i]) && dsd_test_is_path_sep(b[i])))) {
        i++;
    }
    return a[i] == '\0' && b[i] == '\0';
}

/* The calls that answer about a path, with a file at both names; then a remove and a hard link. */
static int
long_tree_look(const long_tree* tree) {
    int ok = long_step(write_text_file(tree->file, "three") == 0, "create", tree);
    char full[DSD_TEST_PATH_MAX] = {0};
    ok = ok
         && long_step(dsd_path_canonical(tree->file, full, sizeof full) == 0 && long_same_text(full, tree->plain),
                      "canonical path", tree);
    int same = -1;
    ok = ok && long_step(dsd_path_same_file(tree->file, tree->plain, &same) == 0 && same == 1, "same file", tree);
    ok = ok && long_step(dsd_path_same_file(tree->file, tree->other, &same) == 0 && same == 0, "other file", tree);
    int entries = 0;
    ok = ok
         && long_step(dsd_dir_list(tree->folder, long_count_entry, &entries) == 0 && entries == 2, "folder list", tree);
    ok = ok && long_step(dsd_path_free_bytes(tree->folder) >= 0, "free space", tree);
    ok = long_step(dsd_remove_file(tree->other) == 0, "remove", tree) && ok;
    if (ok && dir_takes_hard_links(tree->folders[0]) == 1) {
        ok = long_step(dsd_hard_link(tree->file, tree->other) == 0 && long_file_text_is(tree->other, "three"),
                       "hard link", tree);
        ok = long_step(dsd_remove_file(tree->other) == 0, "remove", tree) && ok;
    }
    return ok;
}

static int
long_tree_run(const long_tree* tree) {
    const int ok = long_tree_open(tree) && long_tree_move(tree) && long_tree_look(tree);
    const int removed = long_step(dsd_remove_file(tree->file) == 0 || !ok, "remove", tree)
                        && long_step(dsd_path_exists_nofollow(tree->file) == 0, "absence after the remove", tree);
    if (!ok) {
        (void)dsd_remove_file(tree->other);
    }
    return ok && removed;
}

/* The tree's names again, through "up/.." often enough to pass MAX_PATH while the file's own path is short. */
static int
long_tree_run_dotted(const char* base) {
    static long_tree tree;
    const size_t extra = long_path_extra_bytes(base);
    int ok = long_tree_make(&tree, base, strlen(base) - extra + 80U) == 0;
    char up[DSD_TEST_PATH_MAX] = {0};
    DSD_SNPRINTF(up, sizeof up, "%s/up", tree.folder);
    ok = ok && dsd_mkdir(up, 0700) == 0;
    if (ok) {
        const char* leaf = strrchr(tree.plain, '/');
        size_t len = strlen(tree.folder);
        while (len - extra < 300U) {
            len += (size_t)DSD_SNPRINTF(tree.folder + len, sizeof tree.folder - len, "/up/..");
        }
        DSD_SNPRINTF(tree.file, sizeof tree.file, "%s%s", tree.folder, leaf);
        DSD_SNPRINTF(tree.other, sizeof tree.other, "%s%s", tree.folder, leaf);
        tree.other[strlen(tree.other) - 1U] = 'g';
        ok = long_tree_run(&tree);
        ok = dsd_test_rmdir(up) == 0 && ok;
    }
    ok = long_tree_remove(&tree) && ok;
    return ok;
}

/* The tree's names again, relative to the working folder, which Windows counts too. */
static int
long_tree_run_relative(const char* base, size_t length) {
    static long_tree tree;
    const int made = long_tree_make(&tree, base, length);
    int ok = made >= 0;
    if (made == 0) {
        const size_t skip = strlen(base) + 1U;
        char absolute[DSD_TEST_PATH_MAX];
        char* const names[] = {tree.folder, tree.file, tree.other};
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
            DSD_SNPRINTF(absolute, sizeof absolute, "%s", names[i]);
            DSD_SNPRINTF(names[i], DSD_TEST_PATH_MAX, "%s", absolute + skip);
        }
        ok = long_tree_run(&tree);
    }
    ok = long_tree_remove(&tree) && ok;
    return ok;
}

static int
expect_long_path_files(void) {
    char base[DSD_TEST_PATH_MAX];
    if (dsd_path_canonical(".", base, sizeof base) != 0) {
        DSD_FPRINTF(stderr, "long paths: . did not resolve\n");
        return 1;
    }
    static const size_t lengths[] = {259U, 260U, 400U};
    static long_tree tree;
    int ok = 1;
    for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; i++) {
        const int made = long_tree_make(&tree, base, lengths[i]);
        ok = (made == 1 || (made == 0 && long_tree_run(&tree))) && ok;
        ok = long_tree_remove(&tree) && ok;
        ok = long_tree_run_relative(base, lengths[i]) && ok;
    }
    return long_tree_run_dotted(base) && ok ? 0 : 1;
}

/* Folders made at both limits, one at a time: each is there, lists as empty and takes a temporary folder. */
static int
expect_long_path_folders(void) {
    char base[DSD_TEST_PATH_MAX];
    if (dsd_path_canonical(".", base, sizeof base) != 0) {
        DSD_FPRINTF(stderr, "long path folders: . did not resolve\n");
        return 1;
    }
    static const size_t lengths[] = {247U, 248U, 257U, 258U, 259U, 260U};
    static long_tree tree;
    int ok = 1;
    for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; i++) {
        dsd_path_type type = DSD_PATH_TYPE_OTHER;
        int entries = 0;
        const int made = long_tree_make(&tree, base, lengths[i]);
        if (made == 1) {
            continue;
        }
        int done = made == 0 && long_step(dsd_mkdir(tree.file, 0700) == 0, "mkdir", &tree);
        if (done) {
            done = dsd_path_type_nofollow(tree.file, &type) == 1 && type == DSD_PATH_TYPE_DIR;
            done = long_step(done, "folder type", &tree);
            done = long_step(dsd_dir_list(tree.file, long_count_entry, &entries) == 0 && entries == 0, "folder list",
                             &tree)
                   && done;
            char temp[DSD_TEST_PATH_MAX] = {0};
            DSD_SNPRINTF(temp, sizeof temp, "%s/t_XXXXXX", tree.file);
            done = long_step(dsd_mkdtemp(temp) != NULL && dsd_test_rmdir(temp) == 0, "temp folder", &tree) && done;
            done = long_step(dsd_test_rmdir(tree.file) == 0, "rmdir", &tree) && done;
        }
        ok = long_tree_remove(&tree) && ok;
        ok = done && ok;
    }
    return ok ? 0 : 1;
}

#if DSD_PLATFORM_WIN_NATIVE
/* @p head, @p count of 'a', then @p tail. */
static void
long_form_text(char* out, const char* head, size_t count, const char* tail) {
    const size_t len = strlen(head);
    DSD_SNPRINTF(out, DSD_TEST_PATH_MAX, "%s", head);
    DSD_MEMSET(out + len, 'a', count);
    DSD_SNPRINTF(out + len + count, DSD_TEST_PATH_MAX - len - count, "%s", tail);
}

/* What the wide calls are given for a path, checked as text: Wine opens a plain path of any length, so only this shows
   there that a long one is extended, and that a shorter one is handed over untouched. */
static int
expect_long_path_wide_form(void) {
    static const struct {
        const char* head;
        size_t count;
        const char* tail;
        size_t limit;
        const char* want_head;
        size_t want_count;
        const char* want_tail;
    } cases[] = {
        {"C:/", 256, "", MAX_PATH, "C:/", 256, ""},
        {"C:/", 257, "", MAX_PATH, "\\\\?\\C:\\", 257, ""},
        {"C:/x/./y//", 390, "/z.csv", MAX_PATH, "\\\\?\\C:\\x\\y\\", 390, "\\z.csv"},
        {"C:/", 247, "/../x.csv", MAX_PATH, "C:/", 247, "/../x.csv"},
        {"C:/", 248, "/../x.csv", MAX_PATH, "\\\\?\\C:\\", 0, "x.csv"},
        {"//server/share/", 300, "/x.csv", MAX_PATH, "\\\\?\\UNC\\server\\share\\", 300, "\\x.csv"},
        {"\\\\?\\C:\\", 300, "", MAX_PATH, "\\\\?\\C:\\", 300, ""},
        {"\\\\.\\pipe\\", 300, "", MAX_PATH, "\\\\.\\pipe\\", 300, ""},
        {"C:/", 244, "", DSD_WIN32_MKDIR_LIMIT, "C:/", 244, ""},
        {"C:/", 245, "", DSD_WIN32_MKDIR_LIMIT, "\\\\?\\C:\\", 245, ""},
        {"C:/", 300, "", DSD_WIN32_PATH_AS_GIVEN, "C:/", 300, ""},
        {"\\??\\C:\\", 300, "", MAX_PATH, "\\??\\C:\\", 300, ""},
    };

    int ok = 1;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char path[DSD_TEST_PATH_MAX];
        char want[DSD_TEST_PATH_MAX];
        long_form_text(path, cases[i].head, cases[i].count, cases[i].tail);
        long_form_text(want, cases[i].want_head, cases[i].want_count, cases[i].want_tail);
        wchar_t* wide = NULL;
        wchar_t* want_wide = dsd_win32_utf8_path_to_wide(want);
        if (dsd_win32_path_wide_limit(path, cases[i].limit, &wide) != 1 || !want_wide || wcscmp(wide, want_wide) != 0) {
            DSD_FPRINTF(stderr, "long path form %u is wrong: %u characters, not %u\n", (unsigned)i,
                        wide ? (unsigned)wcslen(wide) : 0U, (unsigned)strlen(want));
            ok = 0;
        }
        free(wide);
        free(want_wide);
    }
    /* A device's name at the end of a long path is the device where this Windows takes it for one, never a file. */
    char device[DSD_TEST_PATH_MAX];
    wchar_t full[DSD_TEST_PATH_MAX] = {0};
    long_form_text(device, "C:/", 253, "/NUL");
    wchar_t* device_wide = dsd_win32_utf8_path_to_wide(device);
    const int is_device = device_wide != NULL && GetFullPathNameW(device_wide, DSD_TEST_PATH_MAX, full, NULL) > 0
                          && wcsncmp(full, L"\\\\.\\", 4) == 0;
    free(device_wide);
    device_wide = NULL;
    if (dsd_win32_path_wide(device, &device_wide) != 1 || (wcsncmp(device_wide, L"\\\\?\\", 4) == 0) == is_device) {
        DSD_FPRINTF(stderr, "long path form of a device's name is wrong\n");
        ok = 0;
    }
    free(device_wide);
    /* A relative name is counted with the folder it is joined to. */
    char name[DSD_TEST_PATH_MAX];
    long_form_text(name, "", 258, "");
    wchar_t* wide = NULL;
    if (dsd_win32_path_wide(name, &wide) != 1 || wcsncmp(wide, L"\\\\?\\", 4) != 0 || wcslen(wide) <= 258U + 4U) {
        DSD_FPRINTF(stderr, "long path form of a relative name is wrong: %u characters\n",
                    wide ? (unsigned)wcslen(wide) : 0U);
        ok = 0;
    }
    free(wide);
    return ok ? 0 : 1;
}

/* "D:name" is counted with D:'s own current folder: the process's, when it is on D:. In a folder deep enough, a short name
   makes a long path. */
static int
expect_long_path_drive_relative_form(void) {
    char base[DSD_TEST_PATH_MAX];
    static long_tree tree;
    if (dsd_path_canonical(".", base, sizeof base) != 0) {
        return 1;
    }
    if (base[1] != ':') {
        return 0; /* a share has no drive */
    }
    const int made = long_tree_make(&tree, base, 240U);
    int ok = made >= 0;
    if (made == 0) {
        const size_t folder_units = strlen(tree.folder) - long_path_extra_bytes(tree.folder);
        const size_t name_units = 259U - folder_units; /* with the separator between them, 260 */
        const char drive[] = {base[0], ':', '\0'};
        char text[DSD_TEST_PATH_MAX];
        char want[DSD_TEST_PATH_MAX];
        long_form_text(text, drive, name_units, "");
        DSD_SNPRINTF(want, sizeof want, "\\\\?\\%s\\%s", tree.folder, text + 2);
        for (char* c = want; *c != '\0'; c++) {
            *c = *c == '/' ? '\\' : *c;
        }
        wchar_t* folder = dsd_win32_utf8_path_to_wide(tree.folder);
        wchar_t* back = dsd_win32_utf8_path_to_wide(base);
        wchar_t* want_wide = dsd_win32_utf8_path_to_wide(want);
        wchar_t* wide = NULL;
        ok = folder && back && want_wide && SetCurrentDirectoryW(folder) != 0;
        if (ok) {
            ok = dsd_win32_path_wide(text, &wide) == 1 && wcscmp(wide, want_wide) == 0;
            text[strlen(text) - 1U] = '\0'; /* one shorter fits, and stays as it is */
            free(wide);
            wide = NULL;
            ok = dsd_win32_path_wide(text, &wide) == 1 && wide[1] == L':' && wide[2] == L'a' && ok;
            ok = SetCurrentDirectoryW(back) != 0 && ok;
        }
        if (!ok) {
            DSD_FPRINTF(stderr, "long path form of a drive-relative name is wrong: %u characters in a folder of %u\n",
                        wide ? (unsigned)wcslen(wide) : 0U, (unsigned)folder_units);
        }
        free(folder);
        free(back);
        free(want_wide);
        free(wide);
    }
    return long_tree_remove(&tree) && ok ? 0 : 1;
}

/* A long path with a name that ends in a dot or a space is refused by every call, however it is spelled, and the entry
   without it, which a plain call would reach, stays as it was. So is a folder of 248 characters or more: made in one
   form, it would be looked up in the other. */
static int
expect_long_path_refused_names(void) {
    char base[DSD_TEST_PATH_MAX];
    static long_tree tree;
    if (dsd_path_canonical(".", base, sizeof base) != 0 || long_tree_make(&tree, base, 400U) < 0) {
        (void)long_tree_remove(&tree);
        return 1;
    }
    if (tree.made == 0) {
        return 0;
    }
    int ok = long_step(write_text_file(tree.file, "plain") == 0, "create", &tree);
    char temp[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(temp, sizeof temp, "%s/temp", tree.folder);
    ok = long_step(write_text_file(temp, "temp") == 0, "create", &tree) && ok;
    static const char* const middles[] = {"/", "/./"};
    static const char* const tails[] = {".", " ", "/x.", " /../"};
    for (size_t i = 0; i < 8U; i++) {
        char path[DSD_TEST_PATH_MAX];
        char out[DSD_TEST_PATH_MAX] = {0};
        dsd_stat_t st;
        DSD_SNPRINTF(path, sizeof path, "%s%s%s%s", tree.folder, middles[i / 4U], strrchr(tree.file, '/') + 1,
                     tails[i % 4U]);
        errno = 0;
        FILE* fp = dsd_fopen_private(path, "wb");
        ok = long_step(fp == NULL && errno == EINVAL, "refusing to create", &tree) && ok;
        if (fp) {
            (void)fclose(fp);
        }
        fp = dsd_fopen_existing_regular_file(path, "rb");
        ok = long_step(fp == NULL, "refusing to open", &tree) && ok;
        if (fp) {
            (void)fclose(fp);
        }
        ok = long_step(dsd_remove_file(path) != 0 && dsd_stat_path(path, &st) != 0 && dsd_mkdir(path, 0700) != 0
                           && dsd_path_canonical(path, out, sizeof out) != 0,
                       "refusing a look, a remove or a folder", &tree)
             && ok;
        int left = -1;
        errno = 0;
        int refused = dsd_rename_noreplace(temp, path, &left) == -1 && errno == EINVAL;
        errno = 0;
        refused = dsd_replace_file_with_temp(temp, path) == -1 && errno == EINVAL && refused;
        ok = long_step(refused, "refusing a move onto it", &tree) && ok;
        ok = long_step(long_file_text_is(tree.file, "plain") && long_file_text_is(temp, "temp"),
                       "the entries beside it", &tree)
             && ok;
    }
    (void)dsd_remove_file(temp);
    (void)dsd_remove_file(tree.file);
    ok = long_tree_remove(&tree) && ok;

    char text[DSD_TEST_PATH_MAX];
    wchar_t* wide = NULL;
    long_form_text(text, "C:/", 244, ".");
    errno = 0;
    const int folder = dsd_win32_path_wide_limit(text, DSD_WIN32_MKDIR_LIMIT, &wide);
    ok = long_step(folder == -1 && errno == EINVAL && wide == NULL, "refusing a folder of 248", &tree) && ok;
    free(wide);
    /* "\name" is counted with the root alone, whose separator is its own: that of a drive here, not of a share. */
    long_form_text(text, "/", 250, "/name.");
    wide = NULL;
    ok = long_step(base[1] != ':' || (dsd_win32_path_wide(text, &wide) == 1 && wide[0] == L'/'), "a rooted path of 259",
                   &tree)
         && ok;
    free(wide);
    /* "//?/" is resolved, and so extended already once it is. */
    long_form_text(text, "//?/C:/x/../", 300, "");
    wide = NULL;
    ok = long_step(dsd_win32_path_wide(text, &wide) == 1 && wcsncmp(wide, L"\\\\?\\C:\\aaa", 10) == 0,
                   "a resolved \"//?/\"", &tree)
         && ok;
    free(wide);
    return ok ? 0 : 1;
}

/* Windows resolves a "\\.\" path too, so its canonical form holds no "..". */
static int
expect_device_path_canonical(void) {
    char base[DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    char want[DSD_TEST_PATH_MAX];
    char full[DSD_TEST_PATH_MAX] = {0};
    if (dsd_path_canonical(".", base, sizeof base) != 0) {
        return 1;
    }
    if (base[1] != ':') {
        return 0; /* a share, whose device spelling is another */
    }
    if (dsd_mkdir("dsd_neo_device_sub", 0700) != 0) {
        return 1;
    }
    DSD_SNPRINTF(want, sizeof want, "\\\\.\\%s", base);
    DSD_SNPRINTF(path, sizeof path, "%s\\dsd_neo_device_sub\\..", want);
    const int ok = dsd_path_canonical(path, full, sizeof full) == 0 && long_same_text(full, want);
    (void)dsd_test_rmdir("dsd_neo_device_sub");
    if (!ok) {
        DSD_FPRINTF(stderr, "canonical form of a device path is wrong: %s\n", full);
    }
    return ok ? 0 : 1;
}
#endif

#if !DSD_PLATFORM_WIN_NATIVE
/* The hard-link fallback: EEXIST on a taken name, and a link whose source cannot be unlinked still publishes, reporting
   the source left behind. */
static int
expect_rename_noreplace_link_fallback(void) {
    const char* src_dir = "dsd_neo_noreplace_link_src";
    const char* dst_dir = "dsd_neo_noreplace_link_dst";
    const char* from = "dsd_neo_noreplace_link_src/f.tmp";
    const char* to = "dsd_neo_noreplace_link_dst/f.tmp";
    (void)remove(from);
    (void)remove(to);
    (void)dsd_mkdir(src_dir, 0700);
    (void)dsd_mkdir(dst_dir, 0700);
    int ok = write_text_file(from, "data") == 0 && write_text_file(to, "taken") == 0;
    int left = -1;
    errno = 0;
    ok = ok && dsd_rename_noreplace_by_link(from, to, &left) == -1 && errno == EEXIST && left == 0;
    ok = ok && file_text_is(from, "data") && file_text_is(to, "taken");
    (void)remove(to);
    if (geteuid() != 0 && dir_takes_hard_links(src_dir)) {
        /* A read-only source directory: the link lands, the unlink cannot. Without hard links there is no link to land
           (the rename onto the claim fails like the unlink), so this needs them. */
        ok = ok && chmod(src_dir, 0500) == 0;
        left = -1;
        ok = ok && dsd_rename_noreplace_by_link(from, to, &left) == 0 && left == 1;
        ok = ok && file_text_is(to, "data") && file_text_is(from, "data");
        (void)chmod(src_dir, 0700);
    }
    left = -1;
    (void)remove(to);
    ok = ok && dsd_rename_noreplace_by_link(from, to, &left) == 0 && left == 0;
    ok = ok && !file_exists(from) && file_text_is(to, "data");
    (void)remove(from);
    (void)remove(to);
    ok = dsd_test_rmdir(src_dir) == 0 && ok;
    ok = dsd_test_rmdir(dst_dir) == 0 && ok;
    return ok ? 0 : 1;
}

/* The fallback with no hard links: an exclusive create claims the name, so a taken name fails with EEXIST and keeps
   both files, a free one is published, and a rename that fails takes its claim back. */
static int
expect_rename_noreplace_reservation_fallback(void) {
    const char* dir = "dsd_neo_noreplace_claim";
    const char* from = "dsd_neo_noreplace_claim/f.tmp";
    const char* to = "dsd_neo_noreplace_claim/f.wav";
    const char* missing = "dsd_neo_noreplace_claim/missing.tmp";
    (void)remove(from);
    (void)remove(to);
    (void)dsd_mkdir(dir, 0700);
    int ok = write_text_file(from, "data") == 0 && write_text_file(to, "taken") == 0;
    errno = 0;
    ok = ok && dsd_rename_noreplace_by_reservation(from, to) == -1 && errno == EEXIST;
    ok = ok && file_text_is(from, "data") && file_text_is(to, "taken");

    (void)remove(to);
    ok = ok && dsd_rename_noreplace_by_reservation(from, to) == 0;
    ok = ok && !file_exists(from) && file_text_is(to, "data");

    (void)remove(to);
    errno = 0;
    ok = ok && dsd_rename_noreplace_by_reservation(missing, to) == -1 && errno == ENOENT;
    ok = ok && !file_exists(to);
    (void)remove(from);
    (void)remove(to);
    ok = dsd_test_rmdir(dir) == 0 && ok;
    return ok ? 0 : 1;
}

/* A dangling link exists as a name (lstat, never its target), and a folder that cannot be searched leaves the answer
   unknown (-1, EACCES), never absent. */
static int
expect_path_exists_nofollow_links_and_unknown(void) {
    const char* link_name = "dsd_neo_exists_dangling.tmp";
    const char* locked = "dsd_neo_exists_locked";
    const char* inside = "dsd_neo_exists_locked/x";
    (void)remove(link_name);
    int ok = symlink("dsd_neo_exists_no_target.tmp", link_name) == 0;
    ok = ok && dsd_path_exists_nofollow(link_name) == 1;
    dsd_path_type type = DSD_PATH_TYPE_FILE;
    ok = ok && dsd_path_type_nofollow(link_name, &type) == 1 && type == DSD_PATH_TYPE_LINK;
    (void)remove(link_name);
    /* A link to a folder is a link, and a FIFO is neither a file nor a folder. */
    const char* folder = "dsd_neo_exists_folder.tmp";
    const char* fifo = "dsd_neo_exists_fifo.tmp";
    (void)dsd_test_rmdir(folder);
    (void)remove(fifo);
    ok = ok && dsd_mkdir(folder, 0700) == 0 && symlink(folder, link_name) == 0;
    type = DSD_PATH_TYPE_FILE;
    ok = ok && dsd_path_type_nofollow(link_name, &type) == 1 && type == DSD_PATH_TYPE_LINK;
    ok = ok && mkfifo(fifo, 0600) == 0 && dsd_path_type_nofollow(fifo, &type) == 1 && type == DSD_PATH_TYPE_OTHER;
    (void)remove(link_name);
    (void)remove(fifo);
    ok = dsd_test_rmdir(folder) == 0 && ok;
    if (geteuid() != 0) {
        (void)dsd_test_rmdir(locked);
        ok = ok && dsd_mkdir(locked, 0700) == 0 && chmod(locked, 0600) == 0;
        errno = 0;
        ok = ok && dsd_path_exists_nofollow(inside) == -1 && errno == EACCES;
        (void)chmod(locked, 0700);
        ok = dsd_test_rmdir(locked) == 0 && ok;
    }
    return ok ? 0 : 1;
}

/* A FIFO given as the audio input (-i): the stat the input check makes says FIFO, and dsd_open_stream_device_read()
   opens it, a writer already there so the open does not wait, and reads what is written. A regular file, a folder
   and a link to the FIFO are refused on the descriptor or by name, and a character device opens. */
static int
expect_stream_device_open(void) {
    char dir[DSD_TEST_PATH_MAX];
    char fifo[DSD_TEST_PATH_MAX];
    char plain[DSD_TEST_PATH_MAX];
    char link_name[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(dir, sizeof dir, "dsd_neo_stream_device") == NULL
        || dsd_test_path_join(fifo, sizeof fifo, dir, "pipe") != 0
        || dsd_test_path_join(plain, sizeof plain, dir, "plain.bin") != 0
        || dsd_test_path_join(link_name, sizeof link_name, dir, "link") != 0) {
        DSD_FPRINTF(stderr, "FAIL: stream device: temp folder\n");
        return 1;
    }
    int ok = mkfifo(fifo, 0600) == 0 && write_probe_file(plain) == 0 && symlink("pipe", link_name) == 0;

    dsd_stat_t st;
    ok = ok && dsd_stat_path(fifo, &st) == 0 && S_ISFIFO(st.st_mode) && !dsd_stat_is_regular(&st);
    /* A writer is opened before the opener under test, so its blocking read-only open returns at once: a nonblocking
       reader first (POSIX leaves O_RDWR on a FIFO undefined), then a nonblocking writer, which then has a reader. */
    const int holder = ok ? open(fifo, O_RDONLY | O_NONBLOCK) : -1;
    const int writer = holder >= 0 ? open(fifo, O_WRONLY | O_NONBLOCK) : -1;
    ok = ok && holder >= 0 && writer >= 0;
    const int fd = ok ? dsd_open_stream_device_read(fifo) : -1;
    ok = ok && fd >= 0;
    ok = ok && dsd_fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode);
    char got = 0;
    ok = ok && write(writer, "s", 1) == 1 && read(fd, &got, 1) == 1 && got == 's';
    if (fd >= 0) {
        (void)close(fd);
    }
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: stream device: a FIFO did not stat or open as one: %s\n", strerror(errno));
    }

    /* The writer stays open through the refusals: were the link followed, the open would return instead of waiting
       for a writer, and the check below would report it. */
    int refused = 1;
    int opened = -1;
    errno = 0;
    refused = refused && (opened = dsd_open_stream_device_read(plain)) == -1 && errno == EINVAL;
    errno = 0;
    refused = refused && (opened = dsd_open_stream_device_read(dir)) == -1 && errno == EINVAL;
    errno = 0;
    refused = refused && (opened = dsd_open_stream_device_read(link_name)) == -1
              && (errno == ELOOP || errno == EMLINK); // EMLINK: BSD
    if (opened >= 0) {
        (void)close(opened);
    }
    if (writer >= 0) {
        (void)close(writer);
    }
    if (holder >= 0) {
        (void)close(holder);
    }
    if (!refused) {
        DSD_FPRINTF(stderr, "FAIL: stream device: a file, folder or link was not refused: %s\n", strerror(errno));
        ok = 0;
    }
    const int dev = dsd_open_stream_device_read("/dev/null");
    if (dev < 0 || dsd_fstat(dev, &st) != 0 || !S_ISCHR(st.st_mode)) {
        DSD_FPRINTF(stderr, "FAIL: stream device: /dev/null did not open as a character device\n");
        ok = 0;
    }
    if (dev >= 0) {
        (void)close(dev);
    }

    static const char* const kLeft[] = {"pipe", "plain.bin", "link", NULL};
    ok = dsd_test_remove_temp_dir(dir, kLeft) == 0 && ok;
    return ok ? 0 : 1;
}
#endif

int
main(void) {
    /* Everything here is made in a folder of its own: what it finds in another one is not its to remove. */
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsd_neo_file_compat") != 0) {
        return 1;
    }
    int rc = 0;
    rc |= expect_posix_compat_wrappers();
    rc |= expect_private_open_closes_on_exec();
    rc |= expect_path_canonical();
    rc |= expect_path_free_bytes();
    rc |= expect_many_unique_temp_files();
    rc |= expect_temp_name_not_reused_after_rename();
    rc |= expect_descriptor_wrappers();
    rc |= expect_null_device_is_no_console();
    rc |= expect_negative_descriptor_wrappers();
    rc |= expect_private_open_modes_and_read_fallback();
    rc |= expect_private_open_reports_the_open();
    rc |= expect_existing_regular_file_guards();
    rc |= expect_append_existing();
    rc |= expect_append_regular();
    rc |= expect_resolves_existing_file();
    rc |= expect_opens_existing_file();
    rc |= expect_rejects_unsafe_name("");
    rc |= expect_rejects_unsafe_name("../config.ini");
    rc |= expect_rejects_unsafe_name("dir/config.ini");
    rc |= expect_rejects_unsafe_name("config..ini");
    rc |= expect_rejects_missing_file();
    rc |= expect_rejects_small_buffer();
    rc |= expect_private_temp_replace();
    rc |= expect_private_temp_rejects_invalid_arguments();
    rc |= expect_replace_rejects_invalid_arguments_and_missing_tmp();
    rc |= expect_null_device_is_readable();
    rc |= expect_private_exclusive_create();
    rc |= expect_rename_noreplace();
    rc |= expect_hard_link();
    rc |= expect_non_ascii_dir_helpers();
    rc |= expect_rename_noreplace_utf8_names();
    rc |= expect_move_helpers_across_directories();
    rc |= expect_moves_without_sync();
    rc |= expect_trees();
    rc |= expect_trees_whole();
    rc |= expect_path_exists_nofollow();
    rc |= expect_path_same_file();
    rc |= expect_readable_file();
    rc |= expect_path_file_identity();
    rc |= expect_file_stream_identity();
    rc |= expect_long_path_identity();
    rc |= expect_long_path_files();
    rc |= expect_long_path_folders();
#if DSD_PLATFORM_WIN_NATIVE
    rc |= expect_path_type_reparse_point();
    rc |= expect_ansi_dir_helpers();
    rc |= expect_utf8_path_never_read_as_ansi();
    rc |= expect_dir_list_patterns();
    rc |= expect_long_path_wide_form();
    rc |= expect_long_path_drive_relative_form();
    rc |= expect_long_path_refused_names();
    rc |= expect_device_path_canonical();
#else
    rc |= expect_path_exists_nofollow_links_and_unknown();
    rc |= expect_stream_device_open();
    rc |= expect_rejects_symlink();
    rc |= expect_trees_and_links();
    rc |= expect_move_helpers_refuse_other_volume();
    rc |= expect_rename_noreplace_link_fallback();
    rc |= expect_rename_noreplace_reservation_fallback();
#endif
    rc |= dsd_test_temp_cwd_leave(&cwd) == 0 ? 0 : 1; /* nothing is left in it */
    return rc;
}

// NOLINTEND(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-unix.Errno)
