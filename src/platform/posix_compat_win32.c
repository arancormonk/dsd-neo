// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>

#if DSD_PLATFORM_WIN_NATIVE

#include <direct.h>
#if !DSD_COMPILER_MSVC
#include <getopt.h> /* the MinGW CRT's optind (dsd_getopt_reset()) */
#endif
#include <dsd-neo/platform/nonce.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <wchar.h>
#include <windows.h>

#include "file_compat_internal.h"
#include "win32_temp_name_internal.h"

#if DSD_COMPILER_MSVC
/* Minimal getopt(3) implementation for MSVC builds. */
char* optarg = NULL;
int optind = 1;
int opterr = 1;
int optopt = 0;

/* optind = 0 starts a new parse (dsd_getopt_reset()). optind = 1 is not a request: it is also where a parse stands
   while it reads the options clustered in argv[1], and starting over there read "-Ni" as -N forever. */
static void
getopt_reset_if_requested(int* optpos) {
    if (optind <= 0) {
        optind = 1;
        *optpos = 1;
    }
}

static void
getopt_advance_position(char* arg, int* optpos) {
    (*optpos)++;
    if (arg[*optpos] == '\0') {
        optind++;
        *optpos = 1;
    }
}

static int
getopt_next_option_char(int argc, char* const argv[], int* optpos, char** arg_out, char* option_out) {
    while (1) {
        if (optind >= argc) {
            return -1;
        }

        *arg_out = argv[optind];
        if (*arg_out == NULL) {
            return -1;
        }

        if (*optpos == 1) {
            if ((*arg_out)[0] != '-' || (*arg_out)[1] == '\0') {
                return -1;
            }
            if ((*arg_out)[1] == '-' && (*arg_out)[2] == '\0') {
                optind++;
                return -1;
            }
        }

        *option_out = (*arg_out)[*optpos];
        if (*option_out != '\0') {
            return 0;
        }

        optind++;
        *optpos = 1;
    }
}

static int
getopt_handle_required_argument(int argc, char* const argv[], char* arg, int* optpos, const char* optstring) {
    if (arg[*optpos + 1] != '\0') {
        optarg = &arg[*optpos + 1];
        optind++;
        *optpos = 1;
        return 0;
    }

    if (optind + 1 < argc && argv[optind + 1] != NULL) {
        optarg = argv[optind + 1];
        optind += 2;
        *optpos = 1;
        return 0;
    }

    getopt_advance_position(arg, optpos);
    return (optstring[0] == ':') ? ':' : '?';
}

int
getopt(int argc, char* const argv[], const char* optstring) {
    static int optpos = 1;
    char* arg = NULL;
    char c = '\0';

    if (argv == NULL || optstring == NULL) {
        return -1;
    }

    /* A caller starts a new parse with dsd_getopt_reset() (optind = 0). */
    getopt_reset_if_requested(&optpos);
    optarg = NULL;

    if (getopt_next_option_char(argc, argv, &optpos, &arg, &c) != 0) {
        return -1;
    }

    optopt = (unsigned char)c;
    const char* spec = strchr(optstring, c);
    if (spec == NULL || c == ':') {
        /* Unknown option */
        getopt_advance_position(arg, &optpos);
        return '?';
    }

    if (spec[1] == ':') {
        int arg_result = getopt_handle_required_argument(argc, argv, arg, &optpos, optstring);
        if (arg_result != 0) {
            return arg_result;
        }
    } else {
        getopt_advance_position(arg, &optpos);
    }

    return (int)c;
}
#endif /* DSD_COMPILER_MSVC */

void
dsd_getopt_reset(void) {
    optind = 0; /* the MSVC implementation above and the MinGW CRT's both start over at 0 */
}

int
dsd_mkdir(const char* path, int mode) {
    (void)mode; /* Windows ignores mode */
    /* Wide or ANSI as dsd_win32_path_wide() chooses (file_compat.h's note), never both. A folder's limit is lower. */
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide_limit(path, DSD_WIN32_MKDIR_LIMIT, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : _mkdir(path);
    }
    const int rc = _wmkdir(wide);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return rc;
}

int
dsd_rmdir(const char* path) {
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
}

int
dsd_open_serial_write(const char* path) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    /* Serial control is not supported on Windows: openSerial() reports that and never opens a port. */
    errno = ENOSYS;
    return -1;
}

void*
dsd_aligned_alloc(size_t alignment, size_t size) {
    return _aligned_malloc(size, alignment);
}

void
dsd_aligned_free(void* ptr) {
    _aligned_free(ptr);
}

/* Names to try before reporting EEXIST: a collision among 36^6 names is already rare. */
#define DSD_WIN32_TEMP_NAME_ATTEMPTS 100

/* Overwrite the six characters at suffix with a fresh draw of [a-z0-9]; Windows file names ignore case. */
static void
dsd_win32_temp_name_fill(char* suffix) {
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    unsigned char draw[6];
    dsd_nonce_fill(draw, sizeof draw);
    for (size_t i = 0; i < sizeof draw; i++) {
        suffix[i] = kChars[draw[i] % (sizeof kChars - 1U)];
    }
}

/* Create @p path exclusively, wide or ANSI as dsd_win32_path_wide() chooses. */
static int
dsd_win32_temp_create(const char* path, int flags) {
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : _open(path, flags | _O_CREAT | _O_EXCL, _S_IREAD | _S_IWRITE);
    }
    const int fd = _wopen(wide, flags | _O_CREAT | _O_EXCL, _S_IREAD | _S_IWRITE);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return fd;
}

int
dsd_win32_temp_open(const char* path, char* suffix, int flags) {
    for (int attempt = 0; attempt < DSD_WIN32_TEMP_NAME_ATTEMPTS; attempt++) {
        dsd_win32_temp_name_fill(suffix);
        int fd = dsd_win32_temp_create(path, flags);
        if (fd >= 0 || errno != EEXIST) {
            return fd;
        }
    }
    errno = EEXIST;
    return -1;
}

int
dsd_mkstemp(char* tmpl) {
    if (tmpl == NULL) {
        errno = EINVAL;
        return -1;
    }

    size_t len = strlen(tmpl);
    if (len < 6) {
        errno = EINVAL;
        return -1;
    }

    /* Verify template ends with XXXXXX */
    if (strcmp(tmpl + len - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return -1;
    }

    return dsd_win32_temp_open(tmpl, tmpl + len - 6, _O_RDWR | _O_BINARY);
}

char*
dsd_mkdtemp(char* tmpl) {
    if (tmpl == NULL) {
        errno = EINVAL;
        return NULL;
    }

    size_t len = strlen(tmpl);
    if (len < 6) {
        errno = EINVAL;
        return NULL;
    }

    /* Verify template ends with XXXXXX */
    if (strcmp(tmpl + len - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return NULL;
    }

    /* dsd_mkdir() fails with EEXIST on a name already taken; draw another one then. */
    for (int attempt = 0; attempt < DSD_WIN32_TEMP_NAME_ATTEMPTS; attempt++) {
        dsd_win32_temp_name_fill(tmpl + len - 6);
        if (dsd_mkdir(tmpl, 0700) == 0) {
            return tmpl;
        }
        if (errno != EEXIST) {
            return NULL;
        }
    }
    errno = EEXIST;
    return NULL;
}

#endif /* DSD_PLATFORM_WIN_NATIVE */
