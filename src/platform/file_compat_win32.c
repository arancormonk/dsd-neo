// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/platform/file_compat.h>

#if DSD_PLATFORM_WIN_NATIVE

#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <wchar.h>
#include <windows.h>

#include "file_compat_internal.h"
#include "win32_temp_name_internal.h"
#include "write_frames_internal.h"

/*
 * The CRT treats a negative descriptor as a caller bug: it raises the invalid-parameter handler, which ends the
 * process. POSIX reports EBADF instead, and -1 is the usual "no descriptor" value, so the descriptor wrappers answer it
 * the POSIX way before the CRT sees it.
 */
static int
dsd_fd_is_negative(int fd) {
    if (fd < 0) {
        errno = EBADF;
        return 1;
    }
    return 0;
}

int
dsd_fileno(FILE* fp) {
    return fp ? _fileno(fp) : -1;
}

int
dsd_isatty(int fd) {
    if (dsd_fd_is_negative(fd)) {
        return 0;
    }
    return _isatty(fd);
}

int
dsd_fd_is_console(int fd) {
    DWORD mode = 0;
    return dsd_isatty(fd) != 0 && GetConsoleMode((HANDLE)_get_osfhandle(fd), &mode) != 0;
}

int
dsd_set_binary_mode(int fd) {
    if (dsd_fd_is_negative(fd)) {
        return -1;
    }
    return _setmode(fd, _O_BINARY) < 0 ? -1 : 0;
}

int
dsd_dup(int oldfd) {
    if (dsd_fd_is_negative(oldfd)) {
        return -1;
    }
    return _dup(oldfd);
}

int
dsd_dup2(int oldfd, int newfd) {
    if (dsd_fd_is_negative(oldfd) || dsd_fd_is_negative(newfd)) {
        return -1;
    }
    /* _dup2 returns 0 on success; POSIX dup2 returns the new descriptor. */
    if (_dup2(oldfd, newfd) != 0) {
        return -1;
    }
    return newfd;
}

int
dsd_close(int fd) {
    if (dsd_fd_is_negative(fd)) {
        return -1;
    }
    return _close(fd);
}

int
dsd_fsync(int fd) {
    if (dsd_fd_is_negative(fd)) {
        return -1;
    }
    /* _commit is Windows equivalent of fsync */
    return _commit(fd);
}

int
dsd_fstat(int fd, dsd_stat_t* st) {
    if (dsd_fd_is_negative(fd)) {
        return -1;
    }
    return _fstat64(fd, st);
}

/* Every path below goes through one call, wide or ANSI, as dsd_win32_path_wide() chooses (file_compat.h's note). */
int
dsd_stat_path(const char* path, dsd_stat_t* st) {
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : _stat64(path, st);
    }
    const int rc = _wstat64(wide, st);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return rc;
}

/* The POSIX errno for a failed path call (GetDiskFreeSpaceExW(), CreateFile()), as POSIX would set it for the same
   path. */
static int
dsd_path_errno(DWORD err) {
    switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND: return ENOENT;
        case ERROR_ACCESS_DENIED: return EACCES;
        case ERROR_DIRECTORY: return ENOTDIR;
        case ERROR_INVALID_NAME: return EINVAL;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY: return ENOMEM;
        default: return EIO;
    }
}

/* @p path, already known to be well-formed UTF-8, as UTF-16; NULL when memory runs out. */
static wchar_t*
dsd_win32_utf8_to_wide_checked(const char* path) {
    const int wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (wide_len <= 0) {
        return NULL;
    }
    wchar_t* wide = (wchar_t*)calloc((size_t)wide_len, sizeof(wchar_t));
    if (!wide) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, wide_len) <= 0) {
        free(wide);
        return NULL;
    }
    return wide;
}

wchar_t*
dsd_win32_utf8_path_to_wide(const char* path) {
    return dsd_utf8_is_valid(path) ? dsd_win32_utf8_to_wide_checked(path) : NULL;
}

static int
dsd_win32_path_sep(wchar_t c) {
    return c == L'\\' || c == L'/';
}

/* Whether @p wide is already extended: "\\?\", or its older spelling "\??\". It is taken as it is written, which Windows
   does for these characters only: it resolves "//?/". */
static int
dsd_win32_path_is_extended(const wchar_t* wide) {
    return wcsncmp(wide, L"\\\\?\\", 4) == 0 || wcsncmp(wide, L"\\??\\", 4) == 0;
}

/* Whether @p wide is a device path ("\\.\"), which has no longer form. */
static int
dsd_win32_path_is_device(const wchar_t* wide) {
    return dsd_win32_path_sep(wide[0]) && dsd_win32_path_sep(wide[1]) && wide[2] == L'.' && dsd_win32_path_sep(wide[3]);
}

/* @p wide made absolute, with "." and ".." resolved and every '/' as '\', as a plain call would read it. 1 with
   @p out_full (the caller frees it), 0 when Windows gives none, -1 when memory runs out. */
static int
dsd_win32_full_path(const wchar_t* wide, wchar_t** out_full) {
    *out_full = NULL;
    DWORD size = GetFullPathNameW(wide, 0, NULL, NULL);
    while (size > 0) {
        wchar_t* full = (wchar_t*)calloc(size, sizeof(wchar_t));
        if (!full) {
            return -1;
        }
        const DWORD got = GetFullPathNameW(wide, size, full, NULL);
        if (got > 0 && got < size) {
            *out_full = full;
            return 1;
        }
        free(full);
        size = got > 0 ? got + 1U : 0; /* another thread moved to a longer current folder in between, or a failure */
    }
    return 0;
}

/* The length a plain call checks against its limit: before it resolves any "..", and with the folder a path that is not
   absolute is joined to: the root of the current drive or share ("\name"), the current folder of the drive it names
   ("C:name") or the process's. 0 with @p out_len, or -1 when memory runs out. */
static int
dsd_win32_path_counted_length(const wchar_t* wide, size_t* out_len) {
    wchar_t start[] = L"?:.";
    const wchar_t* base = L".";
    const wchar_t* rest = wide;
    *out_len = wcslen(wide);
    if (dsd_win32_path_sep(wide[0])) {
        if (dsd_win32_path_sep(wide[1])) {
            return 0;
        }
        base = L"\\";
        rest = wide + 1;
    } else if (wide[0] != L'\0' && wide[1] == L':') {
        if (dsd_win32_path_sep(wide[2])) {
            return 0;
        }
        start[0] = wide[0];
        base = start;
        rest = wide + 2;
    }
    wchar_t* folder = NULL;
    if (dsd_win32_full_path(base, &folder) < 0) {
        return -1;
    }
    if (folder) {
        const size_t len = wcslen(folder);
        *out_len = len + (len > 0U && dsd_win32_path_sep(folder[len - 1U]) ? 0U : 1U) + wcslen(rest);
    }
    free(folder);
    return 0;
}

/* Whether a name in @p wide ends in a dot or a space, "." and ".." aside. A plain call can drop those, an extended one
   never does, and "name." can lie beside "name". */
static int
dsd_win32_path_has_trimmed_name(const wchar_t* wide) {
    const wchar_t* p = wide[0] != L'\0' && wide[1] == L':' ? wide + 2 : wide;
    while (*p != L'\0') {
        const size_t len = wcscspn(p, L"\\/");
        const int dots = len <= 2U && wcsncmp(p, L"..", len) == 0; /* 0, 1 or 2 of them */
        if (!dots && (p[len - 1U] == L'.' || p[len - 1U] == L' ')) {
            return 1;
        }
        p += len;
        p += *p != L'\0' ? 1 : 0;
    }
    return 0;
}

/* Whether a plain call would count @p limit characters or more in @p wide: 1, 0, or -1 with errno set. EINVAL is a path
   that long with a name dsd_win32_path_has_trimmed_name() finds: it is refused, since its two forms can name two
   entries and the wrong one could be opened or removed. */
static int
dsd_win32_path_is_long(const wchar_t* wide, size_t limit) {
    size_t len = 0;
    if (dsd_win32_path_counted_length(wide, &len) != 0) {
        errno = ENOMEM;
        return -1;
    }
    if (len < limit) {
        return 0;
    }
    if (dsd_win32_path_has_trimmed_name(wide)) {
        errno = EINVAL;
        return -1;
    }
    return 1;
}

int
dsd_win32_extend_long_path(wchar_t** wide, size_t limit) {
    if (dsd_win32_path_is_extended(*wide) || dsd_win32_path_is_device(*wide)) {
        return 0;
    }
    const int is_long = dsd_win32_path_is_long(*wide, limit);
    if (is_long <= 0) {
        return is_long;
    }
    wchar_t* full = NULL;
    const int rc = dsd_win32_full_path(*wide, &full);
    if (rc <= 0) {
        errno = ENOMEM;
        return rc;
    }
    if (dsd_win32_path_is_device(full)) {
        free(full); /* a device's name (NUL) */
        return 0;
    }
    if (dsd_win32_path_is_extended(full)) {
        free(*wide); /* joined to a current folder that is extended itself, or "//?/" */
        *wide = full;
        return 0;
    }
    const int unc = dsd_win32_path_sep(full[0]);
    const wchar_t* prefix = unc ? L"\\\\?\\UNC" : L"\\\\?\\";
    const wchar_t* rest = unc ? full + 1 : full; /* UNC keeps one leading separator: "\\?\UNC" "\server..." */
    const size_t prefix_len = wcslen(prefix);
    const size_t rest_len = wcslen(rest);
    wchar_t* out = (wchar_t*)calloc(prefix_len + rest_len + 1U, sizeof(wchar_t));
    if (out) {
        DSD_MEMCPY(out, prefix, prefix_len * sizeof(wchar_t));
        DSD_MEMCPY(out + prefix_len, rest, rest_len * sizeof(wchar_t));
    }
    free(full);
    if (!out) {
        errno = ENOMEM;
        return -1;
    }
    free(*wide);
    *wide = out;
    return 0;
}

int
dsd_win32_path_wide_limit(const char* path, size_t limit, wchar_t** out_wide) {
    if (out_wide) {
        *out_wide = NULL;
    }
    if (!path || !out_wide) {
        errno = EINVAL;
        return -1;
    }
    if (!dsd_utf8_is_valid(path)) {
        return 0;
    }
    *out_wide = dsd_win32_utf8_to_wide_checked(path);
    if (!*out_wide) {
        errno = ENOMEM;
        return -1;
    }
    if (dsd_win32_extend_long_path(out_wide, limit) != 0) {
        const int saved_errno = errno;
        free(*out_wide);
        *out_wide = NULL;
        errno = saved_errno;
        return -1;
    }
    return 1;
}

int
dsd_win32_path_wide(const char* path, wchar_t** out_wide) {
    return dsd_win32_path_wide_limit(path, MAX_PATH, out_wide);
}

/* @p path read in the ANSI code page, or NULL with errno set; the caller frees it. */
static wchar_t*
dsd_win32_ansi_to_wide(const char* path) {
    const int len = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (len <= 0) {
        errno = EINVAL;
        return NULL;
    }
    wchar_t* wide = (wchar_t*)calloc((size_t)len, sizeof(wchar_t));
    if (!wide) {
        errno = ENOMEM;
        return NULL;
    }
    if (MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, path, -1, wide, len) <= 0) {
        free(wide);
        errno = EINVAL;
        return NULL;
    }
    return wide;
}

int
dsd_win32_path_any_wide(const char* path, size_t limit, wchar_t** out_wide) {
    const int kind = dsd_win32_path_wide_limit(path, limit, out_wide);
    if (kind != 0) {
        return kind < 0 ? -1 : 0;
    }
    wchar_t* wide = dsd_win32_ansi_to_wide(path);
    if (!wide) {
        return -1;
    }
    if (dsd_win32_extend_long_path(&wide, limit) != 0) {
        const int saved_errno = errno;
        free(wide);
        errno = saved_errno;
        return -1;
    }
    *out_wide = wide;
    return 0;
}

int
dsd_remove_file(const char* path) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : remove(path);
    }
    const int rc = _wremove(wide);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return rc;
}

int64_t
dsd_path_free_bytes(const char* path) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind < 0) {
        return -1;
    }
    ULARGE_INTEGER available;
    available.QuadPart = 0;
    /* GetDiskFreeSpaceEx() takes a folder: a file's path fails with ERROR_DIRECTORY (ENOTDIR). */
    const BOOL ok = kind > 0 ? GetDiskFreeSpaceExW(wide, &available, NULL, NULL)
                             : GetDiskFreeSpaceExA(path, &available, NULL, NULL);
    const DWORD err = ok ? ERROR_SUCCESS : GetLastError();
    free(wide);
    if (!ok) {
        errno = dsd_path_errno(err);
        return -1;
    }
    return available.QuadPart > (ULONGLONG)INT64_MAX ? INT64_MAX : (int64_t)available.QuadPart;
}

int
dsd_fseek64(FILE* fp, int64_t offset, int whence) {
    if (!fp) {
        errno = EINVAL;
        return -1;
    }
    return _fseeki64(fp, (__int64)offset, whence) == 0 ? 0 : -1;
}

int64_t
dsd_ftell64(FILE* fp) {
    if (!fp) {
        errno = EINVAL;
        return -1;
    }
    const __int64 pos = _ftelli64(fp);
    return pos < 0 ? -1 : (int64_t)pos;
}

int
dsd_stat_is_regular(const dsd_stat_t* st) {
    return st && ((st->st_mode & _S_IFMT) == _S_IFREG);
}

int
dsd_fchmod(int fd, int mode) {
    (void)fd;
    (void)mode;
    /* Windows lacks descriptor-based chmod; treat as no-op */
    return 0;
}

static int
dsd_private_open_flags(const char* mode) {
    if (!mode || mode[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    int flags = _O_NOINHERIT;
    switch (mode[0]) {
        case 'w': flags |= _O_CREAT | _O_TRUNC; break;
        case 'a': flags |= _O_CREAT | _O_APPEND; break;
        default: errno = EINVAL; return -1;
    }

    flags |= (strchr(mode, '+') != NULL) ? _O_RDWR : _O_WRONLY;
    flags |= (strchr(mode, 'b') != NULL) ? _O_BINARY : _O_TEXT;
    if (strchr(mode, 'x') != NULL) {
        /* C11's exclusive create: only a "w" mode creates, and an existing file is left untouched (EEXIST). */
        if (mode[0] != 'w') {
            errno = EINVAL;
            return -1;
        }
        flags |= _O_EXCL;
    }
    return flags;
}

/* The mode for the stream over an opened descriptor: _fdopen() has no use for 'x', the descriptor already exists. */
static int
dsd_private_stream_mode(const char* mode, char* out, size_t out_size) {
    size_t n = 0;
    for (const char* p = mode; *p != '\0'; ++p) {
        if (*p == 'x') {
            continue;
        }
        if (n + 1U >= out_size) {
            errno = EINVAL;
            return -1;
        }
        out[n++] = *p;
    }
    out[n] = '\0';
    return 0;
}

int
dsd_win32_file_errno(unsigned long err) {
    static const struct {
        DWORD win_error;
        int posix_error;
    } errors[] = {
        {ERROR_FILE_EXISTS, EEXIST},         {ERROR_ALREADY_EXISTS, EEXIST},
        {ERROR_FILE_NOT_FOUND, ENOENT},      {ERROR_PATH_NOT_FOUND, ENOENT},
        {ERROR_INVALID_DRIVE, ENOENT},       {ERROR_ACCESS_DENIED, EACCES},
        {ERROR_SHARING_VIOLATION, EACCES},   {ERROR_LOCK_VIOLATION, EACCES},
        {ERROR_TOO_MANY_OPEN_FILES, EMFILE}, {ERROR_DISK_FULL, ENOSPC},
        {ERROR_HANDLE_DISK_FULL, ENOSPC},    {ERROR_NOT_ENOUGH_MEMORY, ENOMEM},
        {ERROR_OUTOFMEMORY, ENOMEM},         {ERROR_FILENAME_EXCED_RANGE, ENAMETOOLONG},
        {ERROR_INVALID_NAME, EINVAL},        {ERROR_INVALID_PARAMETER, EINVAL},
        {ERROR_DIRECTORY, ENOTDIR},          {ERROR_NOT_SAME_DEVICE, EXDEV},
        {ERROR_WRITE_PROTECT, EROFS},
    };

    for (size_t i = 0; i < sizeof errors / sizeof errors[0]; ++i) {
        if (errors[i].win_error == err) {
            return errors[i].posix_error;
        }
    }
    return EIO;
}

/* CreateFile(CREATE_NEW) of the final name itself, never a link's target. On a failure errno is set. */
static HANDLE
dsd_private_create_new(const char* path, DWORD access) {
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    const DWORD attrs = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT;
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind < 0) {
        return INVALID_HANDLE_VALUE;
    }
    HANDLE handle = kind > 0 ? CreateFileW(wide, access, share, NULL, CREATE_NEW, attrs, NULL)
                             : CreateFileA(path, access, share, NULL, CREATE_NEW, attrs, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        errno = dsd_win32_file_errno(GetLastError());
    }
    free(wide);
    return handle;
}

static int
dsd_private_create_exclusive(const char* path, int flags, int* out_opened) {
    DWORD access = GENERIC_WRITE;
    if ((flags & _O_RDWR) != 0) {
        access |= GENERIC_READ;
    }
    /* _open(_O_CREAT | _O_EXCL) follows dangling symlinks on Windows. Claim the final name itself atomically, as
       POSIX O_CREAT | O_EXCL does, instead of creating a missing link target. */
    HANDLE handle = dsd_private_create_new(path, access);
    if (handle == INVALID_HANDLE_VALUE) {
        return -1;
    }
    if (out_opened) {
        *out_opened = 1;
    }
    int fd = _open_osfhandle((intptr_t)handle, flags & (_O_WRONLY | _O_RDWR | _O_BINARY | _O_TEXT | _O_NOINHERIT));
    if (fd < 0) {
        int saved_errno = errno;
        CloseHandle(handle);
        errno = saved_errno;
    }
    return fd;
}

/* _open() of a write mode. */
static int
dsd_private_open_path(const char* path, int flags) {
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : _open(path, flags, _S_IREAD | _S_IWRITE);
    }
    const int fd = _wopen(wide, flags, _S_IREAD | _S_IWRITE);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return fd;
}

/* fopen() of a read mode; the mode is ASCII, widened character by character for _wfopen(). */
static FILE*
dsd_private_open_read(const char* path, const char* mode) {
    wchar_t wide_mode[8];
    size_t n = 0;
    for (; mode[n] != '\0'; ++n) {
        if (n + 1U >= sizeof wide_mode / sizeof wide_mode[0]) {
            errno = EINVAL;
            return NULL;
        }
        wide_mode[n] = (wchar_t)(unsigned char)mode[n];
    }
    wide_mode[n] = L'\0';
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind <= 0) {
        return kind < 0 ? NULL : fopen(path, mode);
    }
    FILE* fp = _wfopen(wide, wide_mode);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return fp;
}

FILE*
dsd_fopen_private_ex(const char* path, const char* mode, int* out_opened) {
    if (out_opened) {
        *out_opened = 0;
    }
    if (!path || !mode) {
        errno = EINVAL;
        return NULL;
    }
    if (mode[0] == 'r') {
        FILE* fp = dsd_private_open_read(path, mode);
        if (out_opened) {
            *out_opened = fp != NULL;
        }
        return fp;
    }

    int flags = dsd_private_open_flags(mode);
    if (flags < 0) {
        return NULL;
    }
    char stream_mode[8];
    if (dsd_private_stream_mode(mode, stream_mode, sizeof stream_mode) != 0) {
        return NULL;
    }

    int fd = (flags & _O_EXCL) != 0 ? dsd_private_create_exclusive(path, flags, out_opened)
                                    : dsd_private_open_path(path, flags);
    if (fd < 0) {
        return NULL;
    }
    /* The file is created or emptied now, whatever becomes of the stream over it. */
    if (out_opened) {
        *out_opened = 1;
    }

    FILE* fp = _fdopen(fd, stream_mode);
    if (!fp) {
        int saved_errno = errno ? errno : EINVAL;
        _close(fd);
        errno = saved_errno;
    }
    return fp;
}

FILE*
dsd_fopen_private(const char* path, const char* mode) {
    return dsd_fopen_private_ex(path, mode, NULL);
}

FILE*
dsd_fopen_append_existing(const char* path) {
    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    const int fd = dsd_private_open_path(path, dsd_private_open_flags("a") & ~_O_CREAT);
    if (fd < 0) {
        return NULL;
    }
    FILE* fp = _fdopen(fd, "a");
    if (!fp) {
        const int saved_errno = errno ? errno : EINVAL;
        _close(fd);
        errno = saved_errno;
    }
    return fp;
}

static int
dsd_existing_regular_mode_flags(const char* mode, int* out_flags) {
    if (!mode || mode[0] != 'r' || strchr(mode, '+') != NULL || !out_flags) {
        errno = EINVAL;
        return -1;
    }
    *out_flags = _O_RDONLY | _O_NOINHERIT | ((strchr(mode, 'b') != NULL) ? _O_BINARY : _O_TEXT);
    return 0;
}

/* @p attrs straight from GetFileAttributes(), whose GetLastError() this reads on a failure. */
static int
dsd_existing_regular_attrs_ok(DWORD attrs) {
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        /* Report a missing file as open() does on POSIX: callers tell "not there yet" (ENOENT) from "unusable". */
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
            errno = ENOENT;
        } else if (err == ERROR_ACCESS_DENIED) {
            errno = EACCES;
        } else {
            errno = EINVAL;
        }
        return -1;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}

/* The attribute check, then the open. */
static int
dsd_open_existing_regular_path(const char* path, int flags) {
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind <= 0) {
        if (kind < 0 || dsd_existing_regular_attrs_ok(GetFileAttributesA(path)) != 0) {
            return -1;
        }
        return _open(path, flags);
    }
    int fd = -1;
    if (dsd_existing_regular_attrs_ok(GetFileAttributesW(wide)) == 0) {
        fd = _wopen(wide, flags);
    }
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return fd;
}

static int
dsd_open_existing_regular_fd_win32(const char* path, const char* mode) {
    if (!path || path[0] == '\0' || !mode || mode[0] != 'r' || strchr(mode, '+') != NULL) {
        errno = EINVAL;
        return -1;
    }

    int flags = 0;
    if (dsd_existing_regular_mode_flags(mode, &flags) != 0) {
        return -1;
    }
    int fd = dsd_open_existing_regular_path(path, flags);
    if (fd < 0) {
        return -1;
    }

    dsd_stat_t st;
    if (_fstat64(fd, &st) != 0) {
        int saved_errno = errno ? errno : EINVAL;
        _close(fd);
        errno = saved_errno;
        return -1;
    }
    if (!dsd_stat_is_regular(&st)) {
        _close(fd);
        errno = EINVAL;
        return -1;
    }
    return fd;
}

FILE*
dsd_fopen_existing_regular_file(const char* path, const char* mode) {
    int fd = dsd_open_existing_regular_fd_win32(path, mode);
    if (fd < 0) {
        return NULL;
    }

    FILE* fp = _fdopen(fd, mode);
    if (!fp) {
        int saved_errno = errno ? errno : EINVAL;
        _close(fd);
        errno = saved_errno;
    }
    return fp;
}

FILE*
dsd_fopen_append_existing_regular(const char* path) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return NULL;
    }
    /* The name must be a regular file, never a folder or a reparse point (a link is not followed). A device name the
       open still reaches is refused by the check after it. */
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    const int present = dsd_path_type_nofollow(path, &type);
    if (present < 0) {
        return NULL;
    }
    if (present == 0 || type != DSD_PATH_TYPE_FILE) {
        errno = present == 0 ? ENOENT : EINVAL;
        return NULL;
    }
    int fd = dsd_private_open_path(path, _O_WRONLY | _O_APPEND | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) {
        return NULL;
    }
    dsd_stat_t st;
    if (_fstat64(fd, &st) != 0) {
        int saved_errno = errno ? errno : EINVAL;
        _close(fd);
        errno = saved_errno;
        return NULL;
    }
    if (!dsd_stat_is_regular(&st)) {
        _close(fd);
        errno = EINVAL;
        return NULL;
    }

    FILE* fp = _fdopen(fd, "ab");
    if (!fp) {
        int saved_errno = errno ? errno : EINVAL;
        _close(fd);
        errno = saved_errno;
    }
    return fp;
}

FILE*
dsd_fopen_private_temp_for_replace(const char* final_path, char* tmp_path, size_t tmp_path_size, const char* mode) {
    if (!final_path || final_path[0] == '\0' || !tmp_path || tmp_path_size == 0 || !mode || mode[0] == 'r') {
        errno = EINVAL;
        return NULL;
    }

    int n = DSD_SNPRINTF(tmp_path, tmp_path_size, "%s.tmp.XXXXXX", final_path);
    if (n < 0 || (size_t)n >= tmp_path_size) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    int flags = dsd_private_open_flags(mode);
    if (flags < 0) {
        return NULL;
    }

    int fd = dsd_win32_temp_open(tmp_path, tmp_path + n - 6, flags);
    if (fd < 0) {
        return NULL;
    }

    FILE* fp = _fdopen(fd, mode);
    if (!fp) {
        int saved_errno = errno ? errno : EINVAL;
        _close(fd);
        (void)dsd_remove_file(tmp_path);
        errno = saved_errno;
        return NULL;
    }
    return fp;
}

void
dsd_fsync_parent_dir(const char* path) {
    (void)path;
}

/* The rule for the two names of a move: 1 when both are UTF-8 (the wide call, with both wide copies, which the caller
   frees), 0 when either is not (the ANSI call with both, as a command line's pair in the ANSI code page is), -1 with
   errno set. */
static int
dsd_win32_path_pair_wide(const char* a, const char* b, wchar_t** out_a, wchar_t** out_b) {
    *out_b = NULL;
    const int kind_a = dsd_win32_path_wide(a, out_a);
    if (kind_a <= 0) {
        return kind_a;
    }
    const int kind_b = dsd_win32_path_wide(b, out_b);
    if (kind_b <= 0) {
        free(*out_a);
        *out_a = NULL;
    }
    return kind_b;
}

/* A directory source is refused before any move (see the POSIX helper). The name is looked up as the move reads it
   (dsd_win32_path_wide()'s one call); a link to a folder is a link, not a folder, as lstat() reports it. */
static int
dsd_move_source_is_directory(const char* path) {
    dsd_path_type type = DSD_PATH_TYPE_OTHER;
    return dsd_path_type_nofollow(path, &type) == 1 && type == DSD_PATH_TYPE_DIR;
}

/* One move of the pair, through the one call dsd_win32_path_pair_wide() picks. @p flags never holds
   MOVEFILE_COPY_ALLOWED: another volume fails with ERROR_NOT_SAME_DEVICE. 0; -1 with errno set when the pair could not
   be widened or is refused; 1 when the move failed, with the native error in @p out_err. */
static int
dsd_win32_move(const char* from, const char* to, DWORD flags, DWORD* out_err) {
    wchar_t* wide_from = NULL;
    wchar_t* wide_to = NULL;
    *out_err = ERROR_SUCCESS;
    const int kind = dsd_win32_path_pair_wide(from, to, &wide_from, &wide_to);
    if (kind < 0) {
        return -1;
    }
    const BOOL moved = kind > 0 ? MoveFileExW(wide_from, wide_to, flags) : MoveFileExA(from, to, flags);
    *out_err = moved ? ERROR_SUCCESS : GetLastError();
    free(wide_from);
    free(wide_to);
    return moved ? 0 : 1;
}

/* The move of dsd_replace_file_with_temp() alone, answering as dsd_win32_move() does. */
static int
dsd_replace_move(const char* tmp_path, const char* final_path, DWORD* out_err) {
    *out_err = ERROR_SUCCESS;
    if (!tmp_path || tmp_path[0] == '\0' || !final_path || final_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    if (dsd_move_source_is_directory(tmp_path)) {
        errno = EISDIR;
        return -1;
    }
    return dsd_win32_move(tmp_path, final_path, MOVEFILE_REPLACE_EXISTING, out_err);
}

int
dsd_replace_file_with_temp(const char* tmp_path, const char* final_path) {
    DWORD err = ERROR_SUCCESS;
    const int rc = dsd_replace_move(tmp_path, final_path, &err);
    if (rc > 0) {
        /* Never a copy: another volume is a failure the caller can tell from a denial. */
        errno = err == ERROR_NOT_SAME_DEVICE ? EXDEV : err == ERROR_NOT_ENOUGH_MEMORY ? ENOMEM : EACCES;
    }
    return rc == 0 ? 0 : -1;
}

/* Whether one call reads @p a and @p b as each is looked up by itself: 0, or -1 with errno set, EINVAL for a UTF-8 name
   beside one in the ANSI code page. A name in ASCII is the same in both. */
static int
dsd_win32_pair_check(const char* a, const char* b) {
    wchar_t* wide_a = NULL;
    wchar_t* wide_b = NULL;
    const int kind_a = dsd_win32_path_wide(a, &wide_a);
    const int kind_b = kind_a < 0 ? -1 : dsd_win32_path_wide(b, &wide_b);
    free(wide_a);
    free(wide_b);
    const char* p = kind_a > 0 ? a : b;
    while (kind_b >= 0 && kind_a != kind_b && (unsigned char)*p - 1U < 0x7FU) {
        p++;
    }
    if (kind_b >= 0 && kind_a != kind_b && *p != '\0') {
        errno = EINVAL;
        return -1;
    }
    return kind_b < 0 ? -1 : 0;
}

int
dsd_move_over(const char* from, const char* to) {
    if (dsd_move_source_check(from, DSD_PATH_TYPE_FILE) != 0 || dsd_win32_pair_check(from, to) != 0) {
        return -1;
    }
    return dsd_replace_file_with_temp(from, to); /* which syncs no folder here */
}

dsd_replace_status
dsd_replace_file_with_temp_report(const char* tmp_path, const char* final_path, dsd_replace_error* error) {
    DWORD err = ERROR_SUCCESS;
    const int rc = dsd_replace_move(tmp_path, final_path, &err);
    int code = ENOTSUP; /* moved, and Windows has no call that syncs a folder */
    if (rc < 0) {
        code = errno;
    } else if (rc > 0) {
        /* Somebody has one of the two files open, which passes: apart from a denial, unlike dsd_win32_file_errno(). */
        code = err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION ? EBUSY : dsd_win32_file_errno(err);
    }
    if (error) {
        error->code = code;
        error->native = (uint32_t)err;
    }
    errno = code;
    return rc == 0 ? DSD_REPLACE_UNSYNCED : DSD_REPLACE_FAILED;
}

int
dsd_rename_noreplace(const char* from, const char* to, int* out_source_left) {
    if (out_source_left) {
        *out_source_left = 0;
    }
    if (!from || from[0] == '\0' || !to || to[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    if (dsd_move_source_is_directory(from)) {
        errno = EISDIR;
        return -1;
    }
    /* Not the CRT's rename(): it converts through the process code page, which is not UTF-8 in the Qt app, and the UCRT
       moves with MOVEFILE_COPY_ALLOWED, so another volume would copy the whole file instead of failing. MoveFileEx()
       without MOVEFILE_REPLACE_EXISTING refuses an existing @p to (ERROR_ALREADY_EXISTS or ERROR_FILE_EXISTS, so
       EEXIST) and, within one volume, renames a link itself. */
    DWORD err = ERROR_SUCCESS;
    const int rc = dsd_win32_move(from, to, 0, &err);
    if (rc > 0) {
        errno = dsd_win32_file_errno(err);
    }
    return rc == 0 ? 0 : -1;
}

int
dsd_move_to_free(const char* from, const char* to, dsd_path_type type) {
    if (dsd_move_source_check(from, type) != 0 || dsd_win32_pair_check(from, to) != 0) {
        return -1;
    }
    /* It moves folders as it does files, while nobody has a file in them open. */
    DWORD err = ERROR_SUCCESS;
    const int rc = dsd_win32_move(from, to, 0, &err);
    if (rc > 0) {
        errno = dsd_win32_file_errno(err);
    }
    return rc == 0 ? 0 : -1;
}

int
dsd_hard_link(const char* existing, const char* new_path) {
    if (!existing || existing[0] == '\0' || !new_path || new_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    wchar_t* wide_existing = NULL;
    wchar_t* wide_new = NULL;
    const int kind = dsd_win32_path_pair_wide(existing, new_path, &wide_existing, &wide_new);
    if (kind < 0) {
        return -1;
    }
    /* CreateHardLink() takes the new name first. An existing name fails with ERROR_ALREADY_EXISTS (EEXIST). */
    const BOOL linked =
        kind > 0 ? CreateHardLinkW(wide_new, wide_existing, NULL) : CreateHardLinkA(new_path, existing, NULL);
    const DWORD err = linked ? ERROR_SUCCESS : GetLastError();
    free(wide_existing);
    free(wide_new);
    if (err != ERROR_SUCCESS) {
        errno = dsd_win32_file_errno(err);
        return -1;
    }
    return 0;
}

/* dsd_path_type_nofollow()'s answer from one GetFileAttributes() result, whose GetLastError() this reads on a
   failure. GetFileAttributes() describes a link or junction itself, never its target. */
static int
dsd_path_type_answer(DWORD attrs, dsd_path_type* out_type) {
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        errno = dsd_win32_file_errno(GetLastError());
        return (errno == ENOENT || errno == ENOTDIR) ? 0 : -1;
    }
    if (out_type) {
        *out_type = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) ? DSD_PATH_TYPE_LINK
                    : (attrs & FILE_ATTRIBUTE_DIRECTORY)   ? DSD_PATH_TYPE_DIR
                    : (attrs & FILE_ATTRIBUTE_DEVICE)      ? DSD_PATH_TYPE_OTHER
                                                           : DSD_PATH_TYPE_FILE;
    }
    return 1;
}

int
dsd_path_type_nofollow(const char* path, dsd_path_type* out_type) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : dsd_path_type_answer(GetFileAttributesA(path), out_type);
    }
    const int answer = dsd_path_type_answer(GetFileAttributesW(wide), out_type);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return answer;
}

int
dsd_path_exists_nofollow(const char* path) {
    return dsd_path_type_nofollow(path, NULL);
}

/* @p wide copied. NULL when memory runs out; the caller frees it. */
static wchar_t*
dsd_win32_path_copy(const wchar_t* wide) {
    const size_t len = wcslen(wide);
    wchar_t* out = (wchar_t*)calloc(len + 1U, sizeof(wchar_t));
    if (out) {
        DSD_MEMCPY(out, wide, len * sizeof(wchar_t));
    }
    return out;
}

/* Whether @p full, an absolute path, names something: 0, or -1 with errno set. */
static int
dsd_win32_full_path_exists(const wchar_t* full) {
    wchar_t* wide = dsd_win32_path_copy(full);
    if (!wide) {
        errno = ENOMEM;
        return -1;
    }
    struct _stat64 st;
    const int rc = dsd_win32_extend_long_path(&wide, MAX_PATH) == 0 ? _wstat64(wide, &st) : -1;
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return rc;
}

/* The canonical form of a UTF-8 path, @p wide as it was given, back in UTF-8: the plain form at any length, never the
   extended one the lookup may take. Resolved once, so the name given back is the one that was looked up. */
static int
dsd_path_canonical_wide(const wchar_t* wide, char* out, size_t out_size) {
    wchar_t* full = NULL;
    if (dsd_win32_path_is_extended(wide)) {
        full = dsd_win32_path_copy(wide);
    } else if (dsd_win32_path_is_long(wide, MAX_PATH) < 0) {
        return -1;
    } else if (dsd_win32_full_path(wide, &full) == 0) {
        errno = EINVAL;
        return -1;
    }
    if (!full) {
        errno = ENOMEM;
        return -1;
    }
    if (dsd_win32_full_path_exists(full) != 0) {
        const int saved_errno = errno;
        free(full);
        errno = saved_errno;
        return -1;
    }
    const int cap = out_size > (size_t)INT_MAX ? INT_MAX : (int)out_size;
    const int written = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full, -1, out, cap, NULL, NULL);
    const DWORD err = written > 0 ? ERROR_SUCCESS : GetLastError();
    free(full);
    if (written <= 0) {
        out[0] = '\0';
        errno = err == ERROR_INSUFFICIENT_BUFFER ? ENAMETOOLONG : EINVAL;
        return -1;
    }
    return 0;
}

static int
dsd_path_canonical_ansi(const char* path, char* out, size_t out_size) {
    char full[_MAX_PATH];
    if (_fullpath(full, path, sizeof full) == NULL) {
        errno = ENAMETOOLONG;
        return -1;
    }
    struct _stat64 st;
    if (_stat64(full, &st) != 0) {
        return -1;
    }
    const int n = DSD_SNPRINTF(out, out_size, "%s", full);
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int
dsd_path_canonical(const char* path, char* out, size_t out_size) {
    if (!path || path[0] == '\0' || !out || out_size == 0) {
        errno = EINVAL;
        return -1;
    }
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide_limit(path, DSD_WIN32_PATH_AS_GIVEN, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : dsd_path_canonical_ansi(path, out, out_size);
    }
    const int rc = dsd_path_canonical_wide(wide, out, out_size);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return rc;
}

/* Which file @p h is open on: the volume serial number and 128-bit file id FileIdInfo gives (kind 2), exact on ReFS,
   whose ids do not fit 64 bits; or, where FileIdInfo is not supported (before Windows 8, some file systems), the volume
   serial number and 64-bit file index GetFileInformationByHandle() gives, held in the low bytes of @c id (kind 1). The
   two kinds carry the volume serial number at different widths, so only two of one kind compare. */
static int
dsd_handle_object(HANDLE h, dsd_file_object_t* out) {
    FILE_ID_INFO info;
    if (GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof info)) {
        out->kind = 2;
        out->volume = info.VolumeSerialNumber;
        DSD_MEMCPY(out->id, info.FileId.Identifier, sizeof out->id);
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION legacy;
    if (!GetFileInformationByHandle(h, &legacy)) {
        errno = dsd_path_errno(GetLastError());
        return -1;
    }
    const ULONGLONG index = ((ULONGLONG)legacy.nFileIndexHigh << 32) | legacy.nFileIndexLow;
    out->kind = 1;
    out->volume = legacy.dwVolumeSerialNumber;
    DSD_MEMCPY(out->id, &index, sizeof index);
    return 0;
}

/* A handle for the attributes of what @p path names, a link followed; INVALID_HANDLE_VALUE with errno set when there is
   none. It shares every access, so it never stands in the way of a writer or a delete. */
static HANDLE
dsd_open_attributes(const char* path) {
    /* Wide or ANSI as dsd_win32_path_wide() chooses (file_compat.h's note), never both. */
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind < 0) {
        return INVALID_HANDLE_VALUE;
    }
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE h =
        kind > 0
            ? CreateFileW(wide, FILE_READ_ATTRIBUTES, share, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL)
            : CreateFileA(path, FILE_READ_ATTRIBUTES, share, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    const DWORD err = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    free(wide);
    if (h == INVALID_HANDLE_VALUE) {
        errno = dsd_path_errno(err);
    }
    return h;
}

int
dsd_path_is_readable_file(const char* path) {
    if (!path || path[0] == '\0') {
        return 0;
    }
    HANDLE h = dsd_open_attributes(path);
    if (h == INVALID_HANDLE_VALUE) {
        return errno == ENOMEM ? -1 : 0;
    }
    BY_HANDLE_FILE_INFORMATION info;
    int answer = 0;
    if (GetFileType(h) == FILE_TYPE_DISK) {
        if (GetFileInformationByHandle(h, &info)) {
            answer = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ? 1 : 0;
        } else if (dsd_path_errno(GetLastError()) == ENOMEM) {
            answer = -1;
        }
    }
    CloseHandle(h);
    if (answer < 0) {
        errno = ENOMEM;
    }
    return answer;
}

/* The path opens from any spelling of its name. */
int
dsd_path_object(const char* path, dsd_file_object_t* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof *out);
    }
    if (!path || path[0] == '\0' || !out) {
        errno = EINVAL;
        return -1;
    }
    HANDLE h = dsd_open_attributes(path);
    if (h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    const int rc = dsd_handle_object(h, out);
    const int saved_errno = errno;
    CloseHandle(h);
    errno = saved_errno;
    return rc;
}

int
dsd_stream_object(FILE* fp, dsd_file_object_t* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof *out);
    }
    const int fd = fp ? _fileno(fp) : -1;
    const HANDLE h = fd >= 0 ? (HANDLE)_get_osfhandle(fd) : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE || !out) {
        errno = EINVAL;
        return -1;
    }
    return dsd_handle_object(h, out);
}

int
dsd_path_same_file(const char* a, const char* b, int* same) {
    if (same) {
        *same = 0;
    }
    if (!a || a[0] == '\0' || !b || b[0] == '\0' || !same) {
        errno = EINVAL;
        return -1;
    }
    dsd_file_object_t object_a;
    dsd_file_object_t object_b;
    if (dsd_path_object(a, &object_a) != 0 || dsd_path_object(b, &object_b) != 0) {
        return -1;
    }
    /* Two kinds do not compare: the caller compares the paths instead. One volume gives every file the same kind. */
    const int answer = dsd_file_object_same(&object_a, &object_b);
    if (answer < 0) {
        return -1;
    }
    *same = answer;
    return 0;
}

/* The identity of the regular file open at @p h (attributes only): its size and last write time; 0, or -1 with errno,
   leaving @p out as it is. */
static int
dsd_handle_file_identity(HANDLE h, dsd_file_identity_t* out) {
    /* A device or a pipe opens under a name too (NUL, CON): read, and known to be no file. ENODEV, as POSIX gives. */
    const DWORD type = GetFileType(h);
    const DWORD type_err = type == FILE_TYPE_UNKNOWN ? GetLastError() : NO_ERROR;
    if (type != FILE_TYPE_DISK) {
        errno = type_err != NO_ERROR ? dsd_path_errno(type_err) : ENODEV;
        return -1;
    }
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) {
        errno = dsd_path_errno(GetLastError());
        return -1;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        errno = ELOOP; /* first: a folder link or junction carries the folder bit too, and is a link */
        return -1;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        errno = EISDIR;
        return -1;
    }
    out->kind = 1;
    out->size = (int64_t)(((ULONGLONG)info.nFileSizeHigh << 32) | info.nFileSizeLow);
    /* FILETIME counts 100 ns from 1601-01-01: whole seconds and the rest apart, so no date overflows. */
    const ULONGLONG ticks = ((ULONGLONG)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime;
    out->mtime_s = (int64_t)(ticks / 10000000ULL) - 11644473600LL;
    out->mtime_ns = (int32_t)((ticks % 10000000ULL) * 100ULL);
    return 0;
}

/* Whether the folder @p path (wide when @p kind > 0, else ANSI) names is in is a plain folder, not a reparse point. The
   folder itself is opened (backup semantics, never through a reparse point) and its attributes read from the handle:
   that works on a share's root (\\server\share\) too, where an attribute lookup by name fails. A bare name's folder
   is the current one. */
static int
dsd_win32_parent_is_folder(int kind, const wchar_t* wide, const char* path) {
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (kind > 0) {
        size_t cut = wcslen(wide);
        while (cut > 0 && wide[cut - 1] != L'\\' && wide[cut - 1] != L'/') {
            cut--;
        }
        if (cut == 0) {
            return 1;
        }
        wchar_t* parent = (wchar_t*)malloc((cut + 1) * sizeof(wchar_t));
        if (!parent) {
            return 0;
        }
        DSD_MEMCPY(parent, wide, cut * sizeof(wchar_t));
        parent[cut] = L'\0';
        h = CreateFileW(parent, FILE_READ_ATTRIBUTES, share, NULL, OPEN_EXISTING, flags, NULL);
        free(parent);
    } else {
        size_t cut = strlen(path);
        while (cut > 0 && path[cut - 1] != '\\' && path[cut - 1] != '/') {
            cut--;
        }
        if (cut == 0) {
            return 1;
        }
        char* parent = (char*)malloc(cut + 1);
        if (!parent) {
            return 0;
        }
        DSD_MEMCPY(parent, path, cut);
        parent[cut] = '\0';
        h = CreateFileA(parent, FILE_READ_ATTRIBUTES, share, NULL, OPEN_EXISTING, flags, NULL);
        free(parent);
    }
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    BY_HANDLE_FILE_INFORMATION info;
    const int folder = GetFileInformationByHandle(h, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0
                       && (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    CloseHandle(h);
    return folder;
}

/* The errno for a failed open of the name itself (dsd_path_file_identity()): a parent reparse loop is EMLINK (the
   name's type never read), a parent missing or no plain folder ENOTDIR, ENOENT only for a name not in a folder that is
   there. */
static int
dsd_win32_identity_errno(DWORD err, int kind, const wchar_t* wide, const char* path) {
    if (err == ERROR_CANT_RESOLVE_FILENAME) {
        return EMLINK;
    }
    if (err == ERROR_PATH_NOT_FOUND) {
        return ENOTDIR;
    }
    if (err == ERROR_FILE_NOT_FOUND) {
        return dsd_win32_parent_is_folder(kind, wide, path) ? ENOENT : ENOTDIR;
    }
    return dsd_path_errno(err);
}

/* The mark of the regular file open at @p h, zero-filled when either half cannot be read; keeps errno. */
static int
dsd_handle_file_mark(HANDLE h, dsd_file_mark_t* out) {
    if (dsd_handle_file_identity(h, &out->identity) == 0 && dsd_handle_object(h, &out->object) == 0) {
        return 0;
    }
    const int saved_errno = errno;
    DSD_MEMSET(out, 0, sizeof *out);
    errno = saved_errno;
    return -1;
}

int
dsd_path_file_mark(const char* path, dsd_file_mark_t* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof *out);
    }
    if (!path || path[0] == '\0' || !out) {
        errno = EINVAL;
        return -1;
    }
    /* Wide or ANSI as dsd_win32_path_wide() chooses (file_compat.h's note), never both; the name itself, not what a
       reparse point at it names. */
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(path, &wide);
    if (kind < 0) {
        return -1;
    }
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE h = kind > 0 ? CreateFileW(wide, FILE_READ_ATTRIBUTES, share, NULL, OPEN_EXISTING, flags, NULL)
                        : CreateFileA(path, FILE_READ_ATTRIBUTES, share, NULL, OPEN_EXISTING, flags, NULL);
    const DWORD err = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    if (h == INVALID_HANDLE_VALUE) {
        /* Only the name itself not found in a folder that is there is a missing name: a parent missing, a file or a
           reparse point (ERROR_PATH_NOT_FOUND, or a parent that is no plain folder) never looked the name up. */
        errno = dsd_win32_identity_errno(err, kind, wide, path);
        free(wide);
        return -1;
    }
    free(wide);
    const int rc = dsd_handle_file_mark(h, out);
    const int saved_errno = errno;
    CloseHandle(h);
    errno = saved_errno;
    return rc;
}

int
dsd_file_stream_mark(FILE* fp, dsd_file_mark_t* out) {
    if (out) {
        DSD_MEMSET(out, 0, sizeof *out);
    }
    const int fd = fp ? _fileno(fp) : -1;
    const HANDLE h = fd >= 0 ? (HANDLE)_get_osfhandle(fd) : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE || !out) {
        errno = EINVAL;
        return -1;
    }
    return dsd_handle_file_mark(h, out);
}

int
dsd_file_identity_equal(const dsd_file_identity_t* a, const dsd_file_identity_t* b) {
    return a != NULL && b != NULL && a->kind != 0 && b->kind != 0 && a->size == b->size && a->mtime_s == b->mtime_s
           && a->mtime_ns == b->mtime_ns;
}

static int
dsd_local_file_name_is_unsafe(const char* requested) {
    return requested == NULL || requested[0] == '\0' || requested[0] == '/' || requested[0] == '\\'
           || strchr(requested, '/') != NULL || strchr(requested, '\\') != NULL || strstr(requested, "..") != NULL;
}

static int
dsd_copy_resolved_local_name(const char* name, char* out, size_t out_size) {
    int n = DSD_SNPRINTF(out, out_size, "%s", name);
    if (n < 0 || (size_t)n >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static FILE*
dsd_open_resolved_local_entry(const struct _finddata_t* data, char* out, size_t out_size, int* saved_errno) {
    if ((data->attrib & _A_SUBDIR) != 0) {
        *saved_errno = EINVAL;
        return NULL;
    }
    DWORD attrs = GetFileAttributesA(data->name);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        *saved_errno = EINVAL;
        return NULL;
    }
    if (dsd_copy_resolved_local_name(data->name, out, out_size) != 0) {
        *saved_errno = errno;
        return NULL;
    }

    FILE* result = fopen(out, "r");
    *saved_errno = result ? 0 : (errno ? errno : EINVAL);
    return result;
}

/* The walk's end: a failed close drops the stream it found, else errno is the walk's answer. */
static FILE*
dsd_local_find_finish(intptr_t handle, FILE* result, int saved_errno) {
    if (_findclose(handle) != 0 && result) {
        int close_errno = errno;
        fclose(result);
        errno = close_errno;
        return NULL;
    }
    errno = saved_errno;
    return result;
}

/* A name in the current folder as the wide calls open it, extended when the two together are too long for a plain call.
   NULL with errno set when memory runs out or the name is refused (dsd_win32_path_is_long()); the caller frees it. */
static wchar_t*
dsd_win32_local_name(const wchar_t* name) {
    const size_t len = wcslen(name);
    wchar_t* wide = (wchar_t*)calloc(len + 1U, sizeof(wchar_t));
    if (!wide) {
        errno = ENOMEM;
        return NULL;
    }
    DSD_MEMCPY(wide, name, len * sizeof(wchar_t));
    if (dsd_win32_extend_long_path(&wide, MAX_PATH) != 0) {
        const int saved_errno = errno;
        free(wide);
        errno = saved_errno;
        return NULL;
    }
    return wide;
}

/* A UTF-8 name, matched among the current folder's entries by its UTF-16 form. */
static FILE*
dsd_open_resolved_local_entry_wide(const struct _wfinddata_t* data, const char* requested, char* out, size_t out_size,
                                   int* saved_errno) {
    if ((data->attrib & _A_SUBDIR) != 0) {
        *saved_errno = EINVAL;
        return NULL;
    }
    wchar_t* name = dsd_win32_local_name(data->name);
    if (!name) {
        *saved_errno = errno;
        return NULL;
    }
    FILE* result = NULL;
    const DWORD attrs = GetFileAttributesW(name);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        *saved_errno = EINVAL;
    } else if (dsd_copy_resolved_local_name(requested, out, out_size) != 0) {
        *saved_errno = errno;
    } else {
        result = _wfopen(name, L"r");
        *saved_errno = result ? 0 : (errno ? errno : EINVAL);
    }
    free(name);
    return result;
}

static FILE*
dsd_fopen_existing_local_wide(const wchar_t* wide_requested, const char* requested, char* out, size_t out_size) {
    wchar_t* pattern = dsd_win32_local_name(L"*");
    if (!pattern) {
        return NULL;
    }
    struct _wfinddata_t data;
    intptr_t handle = _wfindfirst(pattern, &data);
    const int find_errno = errno;
    free(pattern);
    if (handle == -1) {
        errno = find_errno;
        return NULL;
    }

    FILE* result = NULL;
    int saved_errno = ENOENT;
    do {
        if (wcscmp(data.name, wide_requested) != 0) {
            continue;
        }
        result = dsd_open_resolved_local_entry_wide(&data, requested, out, out_size, &saved_errno);
        break;
    } while (_wfindnext(handle, &data) == 0);
    return dsd_local_find_finish(handle, result, saved_errno);
}

static FILE*
dsd_fopen_existing_local_ansi(const char* requested, char* out, size_t out_size) {
    struct _finddata_t data;
    intptr_t handle = _findfirst("*", &data);
    if (handle == -1) {
        return NULL;
    }

    FILE* result = NULL;
    int saved_errno = ENOENT;
    do {
        if (strcmp(data.name, requested) != 0) {
            continue;
        }
        result = dsd_open_resolved_local_entry(&data, out, out_size, &saved_errno);
        break;
    } while (_findnext(handle, &data) == 0);
    return dsd_local_find_finish(handle, result, saved_errno);
}

FILE*
dsd_fopen_existing_local_file(const char* requested, char* out, size_t out_size) {
    if (!out || out_size == 0 || dsd_local_file_name_is_unsafe(requested)) {
        errno = EINVAL;
        return NULL;
    }
    out[0] = '\0';

    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide_limit(requested, DSD_WIN32_PATH_AS_GIVEN, &wide);
    if (kind <= 0) {
        return kind < 0 ? NULL : dsd_fopen_existing_local_ansi(requested, out, out_size);
    }
    /* Matched among the folder's entries as it is given, but refused as every long path is. */
    FILE* result = dsd_win32_path_is_long(wide, MAX_PATH) < 0
                       ? NULL
                       : dsd_fopen_existing_local_wide(wide, requested, out, out_size);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return result;
}

int
dsd_resolve_existing_local_file(const char* requested, char* out, size_t out_size) {
    FILE* fp = dsd_fopen_existing_local_file(requested, out, out_size);
    if (!fp) {
        return -1;
    }
    return fclose(fp);
}

typedef enum { DSD_DIR_FILES, DSD_DIR_FOLDERS, DSD_DIR_ALL } dsd_dir_what;

// What a walk of a folder reports, and to whom.
typedef struct {
    dsd_dir_what what;
    dsd_dir_list_cb cb;
    void* user;
} dsd_dir_wanted;

// Whether an entry is to be reported: no link to a folder is a folder, and "." and ".." are nothing.
static int
dsd_dir_is_wanted(const dsd_dir_wanted* wanted, int is_folder, int is_link, const char* name) {
    if (wanted->what == DSD_DIR_FILES) {
        return !is_folder;
    }
    return strcmp(name, ".") != 0 && strcmp(name, "..") != 0
           && (wanted->what == DSD_DIR_ALL || (is_folder && !is_link));
}

// Split out of dsd_dir_list() to keep it under the CCN ceiling tools/lizard.sh
// enforces, the same way dsd_dir_entry_is_regular_file() is split out on the
// POSIX side; it carries the per-entry rejection the walk applies.
//
// @return 0 to keep walking, non-zero when the callback asked to stop.
static int
dsd_dir_report_entry(const struct _finddata_t* data, const dsd_dir_wanted* wanted) {
    // _A_SUBDIR also covers "." and "..".
    return dsd_dir_is_wanted(wanted, (data->attrib & _A_SUBDIR) != 0,
                             (data->attrib & FILE_ATTRIBUTE_REPARSE_POINT) != 0, data->name)
               ? wanted->cb(data->name, wanted->user)
               : 0;
}

// The wide walk's entry, reported by its UTF-8 name. A name with no UTF-8 form
// (an unpaired surrogate) is skipped, no UTF-8 path could open it, or, where
// every name is wanted, ends the walk with -1.
static int
dsd_dir_report_wide_entry(const WIN32_FIND_DATAW* data, const dsd_dir_wanted* wanted) {
    // cFileName holds MAX_PATH UTF-16 units, NUL included; each takes at most 3 UTF-8 bytes.
    char name[MAX_PATH * 3];
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, data->cFileName, -1, name, (int)sizeof name, NULL, NULL)
        <= 0) {
        return wanted->what == DSD_DIR_ALL ? -1 : 0;
    }
    // FILE_ATTRIBUTE_DIRECTORY also covers "." and "..".
    return dsd_dir_is_wanted(wanted, (data->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
                             (data->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0, name)
           && wanted->cb(name, wanted->user) != 0;
}

wchar_t*
dsd_dir_list_wide_pattern(const wchar_t* wide_dir) {
    const size_t len = wcslen(wide_dir);
    const int ends_in_separator = len > 0U && (wide_dir[len - 1U] == L'\\' || wide_dir[len - 1U] == L'/');
    wchar_t* pattern = (wchar_t*)calloc(len + 3U, sizeof(wchar_t));
    if (pattern) {
        DSD_MEMCPY(pattern, wide_dir, len * sizeof(wchar_t));
        size_t at = len;
        if (!ends_in_separator) {
            pattern[at++] = L'\\';
        }
        pattern[at] = L'*';
    }
    return pattern;
}

// Whether @p dir, in the ANSI code page, ends in a separator: its last character, found by stepping over each lead
// byte with its trail byte from the start, is a single backslash or slash.
static int
dsd_ansi_path_ends_in_separator(const char* dir) {
    const char* last = NULL;
    for (const char* p = dir; *p != '\0';) {
        last = p;
        p += (IsDBCSLeadByteEx(CP_ACP, (BYTE)*p) && p[1] != '\0') ? 2 : 1;
    }
    return last != NULL && last[1] == '\0' && (*last == '\\' || *last == '/');
}

int
dsd_dir_list_ansi_pattern(const char* dir, char* out, size_t out_size) {
    // "\\*" in the source is one backslash and a star at runtime.
    const char* tail = dsd_ansi_path_ends_in_separator(dir) ? "*" : "\\*";
    const int n = DSD_SNPRINTF(out, out_size, "%s%s", dir, tail);
    if (n < 0 || (size_t)n >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

// A UTF-8 folder (the app's own, named in any script) is walked with the wide
// calls and its entries reported by UTF-8 names, whatever the ANSI code page.
static int
dsd_dir_list_wide(const wchar_t* wide_dir, const dsd_dir_wanted* wanted) {
    wchar_t* pattern = dsd_dir_list_wide_pattern(wide_dir);
    // The pattern is two characters longer than the folder, so it can need the extended form when the folder did not.
    if (!pattern) {
        errno = ENOMEM;
        return -1;
    }
    if (dsd_win32_extend_long_path(&pattern, MAX_PATH) != 0) {
        const int saved_errno = errno;
        free(pattern);
        errno = saved_errno;
        return -1;
    }
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW(pattern, &data);
    const DWORD first_err = handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    free(pattern);
    if (handle == INVALID_HANDLE_VALUE) {
        errno = dsd_win32_file_errno(first_err);
        return -1;
    }

    int list_errno = 0;
    for (;;) {
        const int reported = dsd_dir_report_wide_entry(&data, wanted);
        if (reported != 0) {
            list_errno = reported < 0 ? EILSEQ : 0; // stopped by the callback it is not an error
            break;
        }
        if (!FindNextFileW(handle, &data)) {
            // ERROR_NO_MORE_FILES is the clean end; anything else a read that failed part-way.
            const DWORD err = GetLastError();
            list_errno = err == ERROR_NO_MORE_FILES ? 0 : dsd_win32_file_errno(err);
            break;
        }
    }
    if (!FindClose(handle) && list_errno == 0) {
        list_errno = dsd_win32_file_errno(GetLastError());
    }
    errno = list_errno;
    return list_errno == 0 ? 0 : -1;
}

// A folder named in the ANSI code page (a command line's): ANSI names.
static int
dsd_dir_list_ansi(const char* dir, const dsd_dir_wanted* wanted) {
    char pattern[1024];
    if (dsd_dir_list_ansi_pattern(dir, pattern, sizeof pattern) != 0) {
        return -1;
    }

    struct _finddata_t data;
    intptr_t handle = _findfirst(pattern, &data);
    if (handle == -1) {
        return -1;
    }

    int list_errno = 0;
    for (;;) {
        if (dsd_dir_report_entry(&data, wanted) != 0) {
            break; // the callback stopped the walk; not an error
        }
        // Cleared per iteration so a callback's own errno cannot be mistaken for a
        // _findnext() failure on the next pass, mirroring the readdir() loop in
        // file_compat_posix.c.
        errno = 0;
        if (_findnext(handle, &data) != 0) {
            // ENOENT is the clean end of the directory; anything else is a real
            // read failure and the header promises -1 for one ("reading it failed
            // part-way"). Treating them alike would report a truncated listing as
            // a complete one, which is how the Imported Systems browser decides
            // whether files are missing or simply absent.
            list_errno = (errno == ENOENT) ? 0 : errno;
            break;
        }
    }

    if (_findclose(handle) != 0 && list_errno == 0) {
        list_errno = errno ? errno : EINVAL;
    }
    errno = list_errno;
    return list_errno == 0 ? 0 : -1;
}

static int
dsd_dir_walk(const char* dir, const dsd_dir_wanted* wanted) {
    if (!dir || dir[0] == '\0' || !wanted->cb) {
        errno = EINVAL;
        return -1;
    }
    wchar_t* wide = NULL;
    const int kind = dsd_win32_path_wide(dir, &wide);
    if (kind <= 0) {
        return kind < 0 ? -1 : dsd_dir_list_ansi(dir, wanted);
    }
    const int rc = dsd_dir_list_wide(wide, wanted);
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return rc;
}

// Cppcheck 2.21 loses the final prototype name after a callback typedef parameter.
// cppcheck-suppress-begin funcArgNamesDifferentUnnamed
int
dsd_dir_list(const char* dir, dsd_dir_list_cb cb, void* user) {
    const dsd_dir_wanted files = {.what = DSD_DIR_FILES, .cb = cb, .user = user};
    return dsd_dir_walk(dir, &files);
}

// cppcheck-suppress-end funcArgNamesDifferentUnnamed

int
dsd_dir_list_folders(const char* dir, dsd_dir_list_cb cb, void* user) {
    const dsd_dir_wanted folders = {.what = DSD_DIR_FOLDERS, .cb = cb, .user = user};
    return dsd_dir_walk(dir, &folders);
}

int
dsd_dir_list_all(const char* dir, dsd_dir_list_cb cb, void* user) {
    const dsd_dir_wanted all = {.what = DSD_DIR_ALL, .cb = cb, .user = user};
    return dsd_dir_walk(dir, &all);
}

ssize_t
dsd_read(int fd, void* buf, size_t count) {
    if (dsd_fd_is_negative(fd)) {
        return -1;
    }
    return (ssize_t)_read(fd, buf, (unsigned int)count);
}

/* Windows has no wait on a CRT descriptor. An anonymous pipe (stdin from another program) reports the bytes it holds
   (PeekNamedPipe()), so it is polled in short sleeps up to the bound; a pipe whose writer has gone fails the peek and
   counts as ready, so the read reports its end. Any other handle (a console, a regular file) is ready at once, and the
   read that follows may block. */
enum { DSD_FD_WAIT_PIPE_SLICE_MS = 5 };

int
dsd_fd_wait_readable(int fd, unsigned int timeout_ms) {
    if (dsd_fd_is_negative(fd)) {
        return -1;
    }
    const HANDLE handle = (HANDLE)_get_osfhandle(fd);
    if (handle == INVALID_HANDLE_VALUE) {
        return -1;
    }
    if (GetFileType(handle) != FILE_TYPE_PIPE) {
        return 1;
    }
    const ULONGLONG start_ms = GetTickCount64();
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(handle, NULL, 0, NULL, &available, NULL) || available > 0) {
            return 1;
        }
        const ULONGLONG waited_ms = GetTickCount64() - start_ms;
        if (waited_ms >= (ULONGLONG)timeout_ms) {
            return 0;
        }
        const ULONGLONG left_ms = (ULONGLONG)timeout_ms - waited_ms;
        Sleep(left_ms < DSD_FD_WAIT_PIPE_SLICE_MS ? (DWORD)left_ms : (DWORD)DSD_FD_WAIT_PIPE_SLICE_MS);
    }
}

int
dsd_fd_is_stream(int fd) {
    if (dsd_fd_is_negative(fd)) {
        return 0;
    }
    const HANDLE handle = (HANDLE)_get_osfhandle(fd);
    return (handle != INVALID_HANDLE_VALUE && GetFileType(handle) == FILE_TYPE_PIPE) ? 1 : 0;
}

int
dsd_fd_read_unbounded(int fd) {
    if (dsd_fd_is_negative(fd)) {
        return 0;
    }
    const HANDLE handle = (HANDLE)_get_osfhandle(fd);
    return (handle != INVALID_HANDLE_VALUE && GetFileType(handle) == FILE_TYPE_CHAR) ? 1 : 0;
}

long
dsd_fd_readable_bytes(int fd) {
    if (!dsd_fd_is_stream(fd)) {
        return -1;
    }
    DWORD available = 0;
    if (!PeekNamedPipe((HANDLE)_get_osfhandle(fd), NULL, 0, NULL, &available, NULL)) {
        return -1;
    }
    return available > (DWORD)LONG_MAX ? LONG_MAX : (long)available;
}

ssize_t
dsd_write(int fd, const void* buf, size_t count) {
    if (dsd_fd_is_negative(fd)) {
        return -1;
    }
    return (ssize_t)_write(fd, buf, (unsigned int)count);
}

static ssize_t
// cppcheck-suppress constParameterCallback -- signature fixed by dsd_write_frames_ops
write_frames_win32_write(void* ctx, const void* buf, size_t count) {
    const int fd = *(const int*)ctx;
    if (dsd_fd_is_negative(fd)) {
        return -1;
    }
    if (count > (size_t)INT_MAX) {
        count = (size_t)INT_MAX;
    }
    return (ssize_t)_write(fd, buf, (unsigned int)count);
}

dsd_write_frames_status
dsd_write_frames(int fd, const void* buf, size_t bytes, size_t frame_bytes, size_t* written) {
    int fd_copy = fd;
    /* The CRT descriptors block, and there is no SIGPIPE: a closed pipe is a plain write error. */
    const dsd_write_frames_ops ops = {write_frames_win32_write, NULL, &fd_copy};
    return dsd_write_frames_loop(&ops, buf, bytes, frame_bytes, written);
}

const char*
dsd_null_device(void) {
    return "NUL";
}

#endif /* DSD_PLATFORM_WIN_NATIVE */
