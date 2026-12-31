// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_RUNTIME_PATH_POLICY_H
#define DSD_NEO_RUNTIME_PATH_POLICY_H

/**
 * @file
 * @brief Filesystem path policy for explicit user-selected paths.
 *
 * CLI arguments, environment variables, UI prompts, and config file values are
 * explicit local user intent. Protocol and network payloads must not be routed
 * here unless a user option first selected them as paths.
 */

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Expand a user-selected path using config-style expansion.
 *
 * Supports the same ~, $VAR, and ${VAR} expansion as config path values.
 *
 * @param requested User-supplied path.
 * @param out       Output buffer for the expanded path.
 * @param out_size  Output buffer size.
 * @return 0 on success, -1 on error with errno set.
 */
int dsd_path_expand_user(const char* requested, char* out, size_t out_size);

/** Longest path, terminator included, that the CSV readers open once it is expanded. */
#define DSD_PATH_USER_READ_MAX 2048

/**
 * @brief Whether the file that @p named stands for, as an option, a row or a target list gives it, is the file @p path.
 *
 * @p named is taken as it is written, which is how a list is saved, and as the readers open it, expanded once. An
 * option whose variable was changed since the file was read stands for another file than was read. A link is the file
 * it leads to.
 * @return 1 or 0; 0 for an empty name.
 */
int dsd_path_user_names_file(const char* named, const char* path);

/**
 * @brief Return non-zero when path is absolute on the current platform.
 */
int dsd_path_is_absolute(const char* path);

/**
 * @brief Resolve a possibly relative path against the directory of a base file.
 *
 * Absolute paths remain absolute. Relative paths are joined to the directory of
 * base_file_path when it names a directory-containing path; otherwise they stay
 * relative to the current working directory.
 *
 * @param base_file_path Path of the containing file.
 * @param requested      User-supplied path to resolve.
 * @param out            Output buffer.
 * @param out_size       Output buffer size.
 * @return 0 on success, -1 on error with errno set.
 */
int dsd_path_resolve_relative_to_file(const char* base_file_path, const char* requested, char* out, size_t out_size);

/**
 * @brief Resolve a user path to an existing regular file.
 *
 * The final path component is opened without following symlinks/reparse points
 * where the platform exposes that protection.
 *
 * @param requested User-supplied path.
 * @param out       Output buffer for the expanded path.
 * @param out_size  Output buffer size.
 * @return 0 on success, -1 on error with errno set.
 */
int dsd_path_resolve_user_read_file(const char* requested, char* out, size_t out_size);

/**
 * @brief Open an existing regular file selected by the user.
 *
 * @param requested User-supplied path.
 * @param out       Output buffer for the expanded path actually opened.
 * @param out_size  Output buffer size.
 * @return Read stream, or NULL on error with errno set.
 */
FILE* dsd_path_fopen_user_read_file(const char* requested, char* out, size_t out_size);

/**
 * @brief Open an existing regular file at a path already expanded, as dsd_path_fopen_user_read_file() opens it,
 * expanding nothing: `~` and `$NAME` in @p resolved are part of the name.
 *
 * @param resolved  Path as expanded once (dsd_path_expand_user()).
 * @param out       Output buffer for the path opened (@p resolved).
 * @param out_size  Output buffer size.
 * @return Read stream, or NULL on error with errno set (ENOENT or ENOTDIR when the file is not there).
 */
FILE* dsd_path_fopen_resolved_read_file(const char* resolved, char* out, size_t out_size);

/** @brief Whether the file @p path, which could not be opened or looked at just now, may be another time: it is a regular
 * file (no right, a disk error, too little memory, held by somebody), or nobody can tell what it is. Not so for a link,
 * a folder or a device, which none of these functions opens, nor for a name that is too long or none on this file system,
 * nor for nothing at all. */
int dsd_path_may_open_later(const char* path);

#ifdef DSD_NEO_TEST_HOOKS
/* How many opens dsd_path_fopen_resolved_read_file() (and so dsd_path_fopen_user_read_file() and
   dsd_path_resolve_user_read_file()) has tried. */
int dsd_path_test_read_opens(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_RUNTIME_PATH_POLICY_H */
