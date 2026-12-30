// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_POSIX_COMPAT_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_POSIX_COMPAT_H_H

/**
 * @file
 * @brief POSIX compatibility wrappers for Windows portability.
 *
 * This header provides cross-platform wrappers for POSIX APIs that are
 * not available on Windows/MSVC. Include this header instead of using
 * POSIX-specific functions directly.
 */

#include <dsd-neo/platform/platform.h>
#include <stdint.h>
#include <string.h> // IWYU pragma: keep

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * String Functions (strdup, strtok_r, strcasecmp, strncasecmp)
 * ============================================================================ */

#if DSD_PLATFORM_WIN_NATIVE
#define dsd_strdup                        _strdup
#define dsd_strtok_r(str, delim, saveptr) strtok_s(str, delim, saveptr)
#else
#define dsd_strdup   strdup
#define dsd_strtok_r strtok_r
#endif

/* Case folding in ASCII, whatever the locale. tolower(), strcasecmp() and _stricmp() follow LC_CTYPE, which dsd-neo
 * sets from the environment for its Unicode output: under a Turkish or Azerbaijani locale they leave 'I' and 'i'
 * apart, so "INPUT" no longer matched "input". dsd-neo compares ASCII keywords, suffixes, host names and environment
 * names, so only A-Z fold. */

/** @brief @p c with A-Z lowered, every other value as it is (an unsigned char value or EOF, as for tolower()). */
static inline int
dsd_ascii_tolower(int c) {
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

/** @brief @p c with a-z raised, every other value as it is (see dsd_ascii_tolower()). */
static inline int
dsd_ascii_toupper(int c) {
    return (c >= 'a' && c <= 'z') ? c - ('a' - 'A') : c;
}

/** @brief Nonzero for an ASCII letter, whatever the locale (isalpha() can count bytes above 0x7F). */
static inline int
dsd_ascii_isalpha(int c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/** @brief Nonzero for an ASCII letter or digit, whatever the locale. */
static inline int
dsd_ascii_isalnum(int c) {
    return dsd_ascii_isalpha(c) || (c >= '0' && c <= '9');
}

/** @brief Nonzero for an ASCII control character (0x00-0x1F, 0x7F), whatever the locale: a single-byte locale's
 * iscntrl() can count 0x80-0x9F too, which are bytes of UTF-8 text. */
static inline int
dsd_ascii_iscntrl(int c) {
    return (c >= 0 && c < 0x20) || c == 0x7F;
}

/** @brief Nonzero for the C locale's white space (space, \t, \n, \v, \f, \r), whatever the locale: a single-byte
 * locale's isspace() can count a byte above 0x7F too (0xA0, no-break space, in ISO 8859-1). */
static inline int
dsd_ascii_isspace(int c) {
    return c == ' ' || (c >= '\t' && c <= '\r');
}

/**
 * @brief Compares at most @p n bytes of @p a and @p b, folding A-Z only (see dsd_ascii_tolower()).
 * @return Less than, equal to or greater than zero as @p a sorts before, with or after @p b.
 */
static inline int
dsd_strncasecmp(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        const unsigned char ua = (unsigned char)a[i];
        const unsigned char ub = (unsigned char)b[i];
        const int ca = dsd_ascii_tolower(ua);
        const int cb = dsd_ascii_tolower(ub);
        /* Either string's end stops the walk on its own byte, so neither is read past its terminator. */
        if (ca != cb || ua == '\0' || ub == '\0') {
            return ca - cb;
        }
    }
    return 0;
}

/** @brief Compares @p a and @p b, folding A-Z only (see dsd_ascii_tolower()). */
static inline int
dsd_strcasecmp(const char* a, const char* b) {
    return dsd_strncasecmp(a, b, (size_t)-1);
}

/* ============================================================================
 * getopt (MSVC)
 * ============================================================================ */

/* MSVC does not ship getopt/optarg/optind. Provide declarations for our
 * compatibility implementation in src/platform/posix_compat_win32.c. */
#if DSD_COMPILER_MSVC
extern char* optarg;
extern int optind;
extern int opterr;
extern int optopt;
int getopt(int argc, char* const argv[], const char* optstring);
#endif

/**
 * @brief Make the next getopt() call start a new parse from argv[1].
 *
 * Each C library asks for this its own way: optind = 0 for glibc, musl, the MinGW CRT and the MSVC implementation in
 * posix_compat_win32.c, optreset on the BSDs and macOS. In the MSVC implementation optind = 1 is also where a parse
 * stands while it reads the options clustered in argv[1] ("-Ni"), so only optind = 0 starts it over.
 */
void dsd_getopt_reset(void);

/* ============================================================================
 * Directory Creation (mkdir)
 * ============================================================================ */

/**
 * @brief Create a directory.
 *
 * @param path  Path to create.
 * @param mode  Permission bits (ignored on Windows).
 * @return 0 on success, -1 on error.
 */
int dsd_mkdir(const char* path, int mode);

/**
 * @brief Remove an empty directory.
 *
 * @param path  Path to remove.
 * @return 0 on success, -1 on error with errno set.
 */
int dsd_rmdir(const char* path);

/**
 * @brief Open a serial/control device for write-only output.
 *
 * A NULL or empty path fails with errno EINVAL on every platform. Serial control is not supported on Windows, so there
 * any other path fails with errno ENOSYS.
 *
 * @param path Device path selected by the user.
 * @return File descriptor on success, -1 on error.
 */
int dsd_open_serial_write(const char* path);

/* ============================================================================
 * Aligned Memory Allocation
 * ============================================================================ */

/**
 * @brief Allocate aligned memory.
 *
 * @param alignment Required alignment (must be power of 2).
 * @param size      Size in bytes.
 * @return Pointer to aligned memory, or NULL on failure.
 */
void* dsd_aligned_alloc(size_t alignment, size_t size);

/**
 * @brief Free aligned memory.
 *
 * @param ptr   Pointer returned by dsd_aligned_alloc.
 */
void dsd_aligned_free(void* ptr);

/* ============================================================================
 * Temporary Files (mkstemp, mkdtemp)
 * ============================================================================ */

/**
 * @brief Create a unique temporary file.
 *
 * @param tmpl  Template ending in "XXXXXX" (modified in place).
 * @return File descriptor on success, -1 on error.
 */
int dsd_mkstemp(char* tmpl);

/**
 * @brief Create a unique temporary directory.
 *
 * @param tmpl  Template ending in "XXXXXX" (modified in place).
 * @return tmpl on success, NULL on error.
 */
char* dsd_mkdtemp(char* tmpl);

/* ============================================================================
 * GCC Builtin Compatibility (__builtin_popcountll)
 * ============================================================================ */

#if DSD_COMPILER_MSVC
#include <intrin.h>

static inline int
dsd_popcount64(uint64_t x) {
    return (int)__popcnt64(x);
}
#else
static inline int
dsd_popcount64(uint64_t x) {
    return __builtin_popcountll(x);
}
#endif

/* ============================================================================
 * File Status Macros (S_ISDIR, S_ISREG) and stat() compatibility
 * ============================================================================ */

#if DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
/* MSVC uses _stat/_stat64 instead of POSIX stat; provide alias */
#if DSD_COMPILER_MSVC
#define stat _stat
#endif
#endif

#ifdef __cplusplus
}
#endif
#endif /* DSD_NEO_INCLUDE_DSD_NEO_PLATFORM_POSIX_COMPAT_H_H */
