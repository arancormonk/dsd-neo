// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A folder that only this user can enter (private_dir.h) on Windows: a list of its own, protected from what the folder
 * above hands down, with full access for this user and for the system.
 *
 * SetSecurityInfo() is the usual call for a file's list, but it also rewrites the lists of everything below, which this
 * must not touch, and what it does at a junction in there is not documented. SetKernelObjectSecurity() changes the one
 * object the handle is open on. The list is read back.
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/private_dir.h>

#if DSD_PLATFORM_WIN_NATIVE

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

#include <aclapi.h>

#include "file_compat_internal.h"

/* Room for a list of two grants. */
#define DSD_PRIVATE_ACL_BYTES                                                                                          \
    (sizeof(ACL) + (2U * (sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD) + (size_t)SECURITY_MAX_SID_SIZE)))

/* Who may own a private folder; the user and the system are also the only ones with rights. */
typedef struct {
    DWORD user_info[(sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE + sizeof(DWORD) - 1U) / sizeof(DWORD)];
    DWORD system[(SECURITY_MAX_SID_SIZE + sizeof(DWORD) - 1U) / sizeof(DWORD)];
    DWORD admins[(SECURITY_MAX_SID_SIZE + sizeof(DWORD) - 1U) / sizeof(DWORD)];
    PSID user;
} dsd_private_sids;

/* A private list and what carries it to a call; the parts point into each other, so it is not copied. */
typedef struct {
    DWORD acl[(DSD_PRIVATE_ACL_BYTES + sizeof(DWORD) - 1U) / sizeof(DWORD)];
    SECURITY_DESCRIPTOR sd;
    SECURITY_ATTRIBUTES attributes; /* of a handle no child process inherits */
} dsd_private_list;

static int
dsd_win32_fail(DWORD err) {
    errno = dsd_win32_file_errno(err);
    return -1;
}

static int
dsd_private_sids_load(dsd_private_sids* sids) {
    DSD_MEMSET(sids, 0, sizeof *sids);
    HANDLE token = NULL;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return dsd_win32_fail(GetLastError());
    }
    DWORD size = 0;
    const BOOL got = GetTokenInformation(token, TokenUser, sids->user_info, sizeof sids->user_info, &size);
    const DWORD err = got ? ERROR_SUCCESS : GetLastError();
    CloseHandle(token);
    if (!got) {
        return dsd_win32_fail(err);
    }
    sids->user = ((const TOKEN_USER*)(const void*)sids->user_info)->User.Sid;
    DWORD system_size = sizeof sids->system;
    DWORD admins_size = sizeof sids->admins;
    if (!CreateWellKnownSid(WinLocalSystemSid, NULL, sids->system, &system_size)
        || !CreateWellKnownSid(WinBuiltinAdministratorsSid, NULL, sids->admins, &admins_size)) {
        return dsd_win32_fail(GetLastError());
    }
    return 0;
}

/* The list a private folder has. 0, or -1 with errno. */
static int
dsd_private_list_make(const dsd_private_sids* sids, dsd_private_list* list) {
    const DWORD flags = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
    const SECURITY_DESCRIPTOR_CONTROL inherit = SE_DACL_AUTO_INHERIT_REQ | SE_DACL_AUTO_INHERITED;
    PACL acl = (PACL)(void*)list->acl;
    DSD_MEMSET(list, 0, sizeof *list);
    if (!InitializeAcl(acl, sizeof list->acl, ACL_REVISION)
        || !AddAccessAllowedAceEx(acl, ACL_REVISION, flags, FILE_ALL_ACCESS, sids->user)
        || !AddAccessAllowedAceEx(acl, ACL_REVISION, flags, FILE_ALL_ACCESS, (PSID)sids->system)
        || !InitializeSecurityDescriptor(&list->sd, SECURITY_DESCRIPTOR_REVISION)
        || !SetSecurityDescriptorDacl(&list->sd, TRUE, acl, FALSE)
        || !SetSecurityDescriptorControl(&list->sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED)
        || !SetSecurityDescriptorControl(&list->sd, inherit, inherit)) {
        return dsd_win32_fail(GetLastError());
    }
    list->attributes.nLength = sizeof list->attributes;
    list->attributes.lpSecurityDescriptor = &list->sd;
    list->attributes.bInheritHandle = FALSE;
    return 0;
}

/* Whether @p acl holds the two entries of @p wanted, flags and rights included, and nothing else. */
static int
dsd_private_acl_equal(PACL acl, PACL wanted) {
    if (!acl || acl->AceCount != wanted->AceCount) {
        return 0;
    }
    for (DWORD i = 0; i < wanted->AceCount; ++i) {
        LPVOID have = NULL;
        LPVOID want = NULL;
        if (!GetAce(acl, i, &have) || !GetAce(wanted, i, &want)) {
            return 0;
        }
        const WORD size = ((const ACE_HEADER*)want)->AceSize;
        if (((const ACE_HEADER*)have)->AceSize != size || memcmp(have, want, size) != 0) {
            return 0;
        }
    }
    return 1;
}

/* Whether what @p h is open on has the list @p wanted: 1; 0 when it has another one; -1 with errno when it cannot be
   read or somebody else owns it, who could give out rights again at any time. */
static int
dsd_private_handle_fits(HANDLE h, const dsd_private_sids* sids, dsd_private_list* wanted) {
    PSID owner = NULL;
    PACL acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    const DWORD err = GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
                                      NULL, &acl, NULL, &sd);
    if (err != ERROR_SUCCESS) {
        return dsd_win32_fail(err);
    }
    int fits = -1;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!owner
        || (!EqualSid(owner, sids->user) && !EqualSid(owner, (PSID)sids->system)
            && !EqualSid(owner, (PSID)sids->admins))) {
        errno = EPERM;
    } else if (!GetSecurityDescriptorControl(sd, &control, &revision)) {
        errno = dsd_win32_file_errno(GetLastError());
    } else {
        fits = (control & SE_DACL_PROTECTED) != 0 && dsd_private_acl_equal(acl, (PACL)(void*)wanted->acl);
    }
    const int saved_errno = errno;
    LocalFree(sd);
    errno = saved_errno;
    return fits;
}

/* Give what @p h is open on the list @p wanted, unless it has it, and read it back. 0, or -1 with errno. */
static int
dsd_private_handle_fix(HANDLE h, const dsd_private_sids* sids, dsd_private_list* wanted) {
    int fits = dsd_private_handle_fits(h, sids, wanted);
    if (fits == 0) {
        if (!SetKernelObjectSecurity(h, DACL_SECURITY_INFORMATION, &wanted->sd)) {
            return dsd_win32_fail(GetLastError());
        }
        fits = dsd_private_handle_fits(h, sids, wanted);
        errno = fits == 0 ? EPERM : errno;
    }
    return fits > 0 ? 0 : -1;
}

/* Open the folder at @p path with @p access and @p flags; what it holds is not asked for, so how other programs share it
   does not matter. */
static HANDLE
dsd_private_open(const wchar_t* path, DWORD access, DWORD flags) {
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | flags, NULL);
}

/* Whether @p h is open on a volume of this computer. Only such a one has a volume GUID path: a network share has none,
   nor has a volume of a driver that does not say what it is. */
static int
dsd_private_volume_is_local(HANDLE h) {
    return GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_OPENED | VOLUME_NAME_GUID) > 0;
}

/* Whether the folder above @p path, an absolute path, is on a volume of this computer, wherever links lead to it. */
static int
dsd_private_parent_is_local(const wchar_t* path) {
    const wchar_t* cut = wcsrchr(path, L'\\');
    if (!cut) {
        return 0;
    }
    const size_t len = (size_t)(cut - path) + 1U;
    wchar_t* parent = (wchar_t*)calloc(len + 1U, sizeof(wchar_t));
    if (!parent) {
        return 0;
    }
    DSD_MEMCPY(parent, path, len * sizeof(wchar_t));
    HANDLE h = dsd_private_open(parent, FILE_READ_ATTRIBUTES, 0);
    free(parent);
    if (h == INVALID_HANDLE_VALUE) {
        return 0;
    }
    const int local = dsd_private_volume_is_local(h);
    CloseHandle(h);
    return local;
}

/* 0 when @p h is open on a folder; -1 with errno for a file or a reparse point, or when it cannot be read. */
static int
dsd_private_check_folder(HANDLE h) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) {
        return dsd_win32_fail(GetLastError());
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        errno = ELOOP;
        return -1;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        errno = ENOTDIR;
        return -1;
    }
    return 0;
}

/* The answer (private_dir.h) for the one open as @p h; @p may_set: the handle has the right to set a list. */
static int
dsd_private_folder_answer(HANDLE h, int may_set, const dsd_private_sids* sids, dsd_private_list* wanted) {
    if (dsd_private_check_folder(h) != 0) {
        return -1;
    }
    if (!dsd_private_volume_is_local(h)) {
        return 1;
    }
    DWORD features = 0;
    if (!GetVolumeInformationByHandleW(h, NULL, 0, NULL, NULL, &features, NULL, 0)) {
        return dsd_win32_fail(GetLastError());
    }
    if ((features & FILE_PERSISTENT_ACLS) == 0) {
        return 1;
    }
    return may_set ? dsd_private_handle_fix(h, sids, wanted) : dsd_win32_fail(ERROR_ACCESS_DENIED);
}

/* @p path for the calls here: absolute, so that the folder above is named in it, and without a separator at the end,
   which would make the system follow a link before it. NULL with errno; the caller frees it. */
static wchar_t*
dsd_private_path_wide(const char* path) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return NULL;
    }
    wchar_t* wide = NULL;
    if (dsd_win32_path_any_wide(path, 0, &wide) != 0) {
        return NULL;
    }
    size_t len = wcslen(wide);
    while (len > 1U && (wide[len - 1U] == L'\\' || wide[len - 1U] == L'/') && wide[len - 2U] != L':') {
        wide[--len] = L'\0';
    }
    return wide;
}

/* With @p make make the folder, with its list from the start where that is right, or find one there, and give its
   answer. */
static int
dsd_private_dir_wide(const wchar_t* path, int make, const dsd_private_sids* sids) {
    dsd_private_list list;
    if (dsd_private_list_make(sids, &list) != 0) {
        return -1;
    }
    if (make && !CreateDirectoryW(path, dsd_private_parent_is_local(path) ? &list.attributes : NULL)) {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) {
            return dsd_win32_fail(err);
        }
    }
    int may_set = 1;
    HANDLE h = dsd_private_open(path, FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC, FILE_FLAG_OPEN_REPARSE_POINT);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
        may_set = 0; /* no fault on a volume where nothing is set */
        h = dsd_private_open(path, FILE_READ_ATTRIBUTES, FILE_FLAG_OPEN_REPARSE_POINT);
    }
    if (h == INVALID_HANDLE_VALUE) {
        return dsd_win32_fail(GetLastError());
    }
    const int answer = dsd_private_folder_answer(h, may_set, sids, &list);
    const int saved_errno = errno;
    CloseHandle(h);
    errno = saved_errno;
    return answer;
}

static int
dsd_private_dir_answer(const char* path, int make) {
    wchar_t* wide = dsd_private_path_wide(path);
    if (!wide) {
        return -1;
    }
    dsd_private_sids sids;
    const int answer = dsd_private_sids_load(&sids) == 0 ? dsd_private_dir_wide(wide, make, &sids) : -1;
    const int saved_errno = errno;
    free(wide);
    errno = saved_errno;
    return answer;
}

int
dsd_private_dir(const char* path) {
    return dsd_private_dir_answer(path, 1);
}

int
dsd_private_dir_there(const char* path) {
    return dsd_private_dir_answer(path, 0);
}

int
dsd_path_is_own(const char* path) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    const int there = dsd_path_exists_nofollow(path);
    if (there == 0) {
        errno = ENOENT;
    }
    return there > 0 ? 1 : -1;
}

#endif /* DSD_PLATFORM_WIN_NATIVE */
