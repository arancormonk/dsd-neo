// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_PLATFORM_FILE_COMPAT_INTERNAL_H
#define DSD_NEO_SRC_PLATFORM_FILE_COMPAT_INTERNAL_H

#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>

/* Whether @p from is something that can be moved as @p type (dsd_move_to_free()): 0, or -1 with errno, that of the look
 * when it is not there or cannot be told. In dir_tree.c. */
int dsd_move_source_check(const char* from, dsd_path_type type);

#if !DSD_PLATFORM_WIN_NATIVE
/*
 * dsd_rename_noreplace()'s fallbacks where the filesystem has no no-replace rename: a hard link then an unlink, and
 * where it has no hard links either, a reservation (below). Module-private; their own entry points so tests reach the
 * fallbacks on filesystems whose no-replace rename works.
 */
int dsd_rename_noreplace_by_link(const char* from, const char* to, int* out_source_left);

/*
 * Claim @p to with an exclusive create (EEXIST when taken), then rename @p from onto that empty claim. Only a process
 * that deletes the claim before the rename can still be replaced. On a failed rename the claim is removed again.
 */
int dsd_rename_noreplace_by_reservation(const char* from, const char* to);

/* dsd_move_to_free() on a file system without a rename that spares what is there. */
int dsd_move_to_free_by_look(const char* from, const char* to, dsd_path_type type);

/* Whether the descriptor @p fd is open on a regular file: 0 when it is, -1 with errno otherwise (EINVAL for anything
 * else, the system's errno when it cannot be read). In file_identity_posix.c, built with 64-bit time as well as the
 * 64-bit file offsets every POSIX file has, so a file dated past 2038 is read too, whatever the caller's time_t is. */
int dsd_fd_regular_file_internal(int fd);

/* Whether the name @p path, not followed if it is a link, is the file @p fd is open on: 1, 0 when it is another one or
 * nothing at all, -1 with errno when it cannot be read. In file_identity_posix.c, for the same reason. */
int dsd_fd_is_at_path_internal(int fd, const char* path);

/* The lock file at @p path (file_lock_posix.c), made with mode 0600 when it is missing: a descriptor open for reading
 * and writing (an exclusive flock() over NFS needs that), or -1 with errno. Never through a link, never waiting on a
 * FIFO, and only a regular file (EINVAL otherwise). */
int dsd_open_lock_file_internal(const char* path);

/* The folder @p path (private_dir_posix.c), open for reading; -1 with errno, for a link at the name too. */
int dsd_open_folder_nofollow_internal(const char* path);
#endif

#if DSD_PLATFORM_WIN_NATIVE
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

/*
 * Long paths. A wide call refuses a path of MAX_PATH (260) characters or more, NUL included, unless both the process's
 * manifest and a system setting opt in; it counts them before it resolves "..", and counts the current folder a
 * relative path is joined to. The extended-length form ("\\?\C:\...", "\\?\UNC\server\share\...") has no such limit,
 * but is taken as it is: absolute, only backslashes, no "." or "..".
 */

/* From this many characters on, NUL not counted, CreateDirectory() refuses a plain path: it keeps room for an 8.3 name
   (MAX_PATH - 12). */
#define DSD_WIN32_MKDIR_LIMIT   ((size_t)248)
/* dsd_win32_path_wide_limit() without the extended form, for a path that is compared or given back, not opened. */
#define DSD_WIN32_PATH_AS_GIVEN SIZE_MAX

/*
 * Replace *@p wide (from malloc(), freed when replaced) with its extended-length form when a plain call would count
 * @p limit characters or more in it, as GetFullPathNameW() resolves it. A shorter one stays as it is, and so do one
 * already extended, a device path or name ("\\.\", NUL) and one Windows gives no full path for. 0, or -1 with errno set and
 * *@p wide unchanged: ENOMEM, or EINVAL for one that long with a name that ends in a dot or a space, which a plain call
 * drops and the extended form keeps, so the two can name two entries.
 */
int dsd_win32_extend_long_path(wchar_t** wide, size_t limit);

/* dsd_win32_path_wide() for a call whose limit is not MAX_PATH. */
int dsd_win32_path_wide_limit(const char* path, size_t limit, wchar_t** out_wide);

/* @p path for a wide call whatever its encoding: as dsd_win32_path_wide_limit() gives it, or read in the ANSI code page
   when it is not UTF-8, which is how the ANSI call would read it. 0 with *@p out_wide (the caller frees it), or -1 with
   errno set. */
int dsd_win32_path_any_wide(const char* path, size_t limit, wchar_t** out_wide);

/* The POSIX errno for a Win32 error from a file call (create, move, find, attributes, lock); EIO for one with none. */
int dsd_win32_file_errno(unsigned long err);

/*
 * dsd_dir_list()'s search patterns: "<dir>\*", with no second separator when @p dir already ends in one, as a drive
 * root ("C:\") does. Module-private; their own entry points so tests check the pattern, which Windows would otherwise
 * hide by folding a doubled separator.
 */

/* The pattern for a folder named in UTF-16; NULL when memory runs out. The caller frees it. */
wchar_t* dsd_dir_list_wide_pattern(const wchar_t* wide_dir);

/* The pattern for a folder named in the ANSI code page, whose last character is told apart from a double-byte one's
   trail byte (0x5C, the backslash, is one in code page 932). 0, or -1 with errno ENAMETOOLONG when @p out is too
   small. */
int dsd_dir_list_ansi_pattern(const char* dir, char* out, size_t out_size);
#endif

#endif /* DSD_NEO_SRC_PLATFORM_FILE_COMPAT_INTERNAL_H */
