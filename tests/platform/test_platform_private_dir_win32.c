// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A folder that only this user can enter (dsd-neo/platform/private_dir.h) on Windows: the lists of the folder and of
 * what is made in it, read back by name. The source under test is taken in below with some of its calls led through
 * here. One case per run, named by the first argument. A case this user or the file system cannot show ends with 77,
 * which CTest reports as skipped.
 */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/private_dir.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

#include <aclapi.h>

#include "file_system_probe.h"
#include "test_support.h"

#define SID_DWORDS ((SECURITY_MAX_SID_SIZE / sizeof(DWORD)) + 1U)

static int g_set_calls;   /* lists that were set */
static int g_list_given;  /* folders made with a list from the start */
static int g_is_remote;   /* every volume is one of another computer */
static int g_no_list_set; /* nothing opens with the right to set a list */

static BOOL WINAPI
seam_set_list(HANDLE h, SECURITY_INFORMATION what, PSECURITY_DESCRIPTOR sd) {
    g_set_calls++;
    return SetKernelObjectSecurity(h, what, sd);
}

static BOOL WINAPI
seam_make_folder(LPCWSTR path, LPSECURITY_ATTRIBUTES attributes) {
    g_list_given += attributes != NULL ? 1 : 0;
    return CreateDirectoryW(path, attributes);
}

static DWORD WINAPI
seam_final_path(HANDLE h, LPWSTR path, DWORD size, DWORD flags) {
    if (g_is_remote) {
        SetLastError(ERROR_PATH_NOT_FOUND); /* what Windows documents for a network share */
        return 0;
    }
    return GetFinalPathNameByHandleW(h, path, size, flags);
}

static HANDLE WINAPI
seam_open(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES attributes, DWORD how, DWORD flags, HANDLE t) {
    if (g_no_list_set && (access & WRITE_DAC) != 0) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    return CreateFileW(path, access, share, attributes, how, flags, t);
}

#undef SetKernelObjectSecurity
#undef CreateDirectoryW
#undef GetFinalPathNameByHandleW
#undef CreateFileW
#define SetKernelObjectSecurity   seam_set_list
#define CreateDirectoryW          seam_make_folder
#define GetFinalPathNameByHandleW seam_final_path
#define CreateFileW               seam_open
#include "../../src/platform/private_dir_win32.c"
#undef SetKernelObjectSecurity
#undef CreateDirectoryW
#undef GetFinalPathNameByHandleW
#undef CreateFileW

static char g_dir[DSD_TEST_PATH_MAX];  /* the test's own */
static char g_home[DSD_TEST_PATH_MAX]; /* the folder a case works on, in it */
static DWORD g_user_info[(sizeof(TOKEN_USER) / sizeof(DWORD)) + SID_DWORDS];
static DWORD g_system[SID_DWORDS];
static DWORD g_everyone[SID_DWORDS];
static PSID g_user;

/* What a list says, counted. */
typedef struct {
    int is_protected; /* takes nothing from the folder above */
    int user_full;    /* grants of everything to this user, for the object itself */
    int system_full;  /* and to the system */
    int handed_down;  /* of those two, how many are for what is made inside too */
    int denials;      /* entries that take rights away */
    int others;       /* grants to anybody else, or of a kind not read here */
    int own;          /* entries that were not inherited */
} list_facts;

static void
join(char* out, size_t out_size, const char* dir, const char* name) {
    assert(dsd_test_path_join(out, out_size, dir, name) == 0);
}

static void
load_sids(void) {
    HANDLE token = NULL;
    DWORD size = 0;
    assert(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    assert(GetTokenInformation(token, TokenUser, g_user_info, sizeof g_user_info, &size));
    CloseHandle(token);
    g_user = ((const TOKEN_USER*)(const void*)g_user_info)->User.Sid;
    size = sizeof g_system;
    assert(CreateWellKnownSid(WinLocalSystemSid, NULL, g_system, &size));
    size = sizeof g_everyone;
    assert(CreateWellKnownSid(WinWorldSid, NULL, g_everyone, &size));
}

static void
count_entry(const ACE_HEADER* header, list_facts* facts) {
    facts->own += (header->AceFlags & INHERITED_ACE) == 0 ? 1 : 0;
    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
        facts->denials += header->AceType == ACCESS_DENIED_ACE_TYPE ? 1 : 0;
        facts->others += header->AceType != ACCESS_DENIED_ACE_TYPE ? 1 : 0;
        return;
    }
    const ACCESS_ALLOWED_ACE* ace = (const ACCESS_ALLOWED_ACE*)(const void*)header;
    PSID sid = (PSID)&ace->SidStart;
    const int to_user = EqualSid(sid, g_user) != 0;
    const int to_system = EqualSid(sid, (PSID)g_system) != 0;
    if (!to_user && !to_system) {
        facts->others++;
        return;
    }
    const int full = (ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS && (header->AceFlags & INHERIT_ONLY_ACE) == 0;
    const BYTE down = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
    facts->user_full += full && to_user ? 1 : 0;
    facts->system_full += full && to_system ? 1 : 0;
    facts->handed_down += (header->AceFlags & (down | NO_PROPAGATE_INHERIT_ACE)) == down ? 1 : 0;
}

static list_facts
facts_of(const char* path) {
    list_facts facts;
    DSD_MEMSET(&facts, 0, sizeof facts);
    PACL acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    assert(GetNamedSecurityInfoA(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &acl, NULL, &sd)
           == ERROR_SUCCESS);
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    assert(GetSecurityDescriptorControl(sd, &control, &revision));
    facts.is_protected = (control & SE_DACL_PROTECTED) != 0;
    facts.others = acl ? 0 : 1; /* no list: everybody */
    for (DWORD i = 0; acl && i < acl->AceCount; i++) {
        LPVOID ace = NULL;
        assert(GetAce(acl, i, &ace));
        count_entry((const ACE_HEADER*)ace, &facts);
    }
    LocalFree(sd);
    DSD_FPRINTF(stderr, "%s: protected %d, user %d, system %d, handed down %d, denials %d, others %d, own %d\n", path,
                facts.is_protected, facts.user_full, facts.system_full, facts.handed_down, facts.denials, facts.others,
                facts.own);
    return facts;
}

/* An entry of a list a test sets. */
typedef struct {
    int denies;
    DWORD flags;
    DWORD rights;
    PSID who;
} list_entry;

/* Give @p path a list of its own, protected or not. */
static void
set_list(const char* path, int is_protected, const list_entry* entries, size_t count) {
    DWORD buffer[(sizeof(ACL) + (3U * (sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE))) / sizeof(DWORD)];
    PACL acl = (PACL)(void*)buffer;
    assert(InitializeAcl(acl, sizeof buffer, ACL_REVISION));
    for (size_t i = 0; i < count; i++) {
        const list_entry* e = &entries[i];
        assert(e->denies ? AddAccessDeniedAceEx(acl, ACL_REVISION, e->flags, e->rights, e->who)
                         : AddAccessAllowedAceEx(acl, ACL_REVISION, e->flags, e->rights, e->who));
    }
    char name[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(name, sizeof name, "%s", path);
    const DWORD protect =
        (DWORD)(is_protected ? PROTECTED_DACL_SECURITY_INFORMATION : UNPROTECTED_DACL_SECURITY_INFORMATION);
    assert(SetNamedSecurityInfoA(name, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | protect, NULL, NULL, acl, NULL)
           == ERROR_SUCCESS);
}

#define HANDED_ON ((DWORD)(OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE))

/* Everything for this user and for everyone, handed on. */
static void
open_to_everyone(const char* path, int is_protected) {
    const list_entry entries[] = {
        {0, HANDED_ON, FILE_ALL_ACCESS, g_user},
        {0, HANDED_ON, FILE_ALL_ACCESS, (PSID)g_everyone},
    };
    set_list(path, is_protected, entries, 2);
}

static void
make_file(const char* path) {
    FILE* fp = dsd_fopen_private(path, "wb");
    assert(fp != NULL);
    assert(fclose(fp) == 0);
}

static void
expect_folder_private(const char* path) {
    const list_facts facts = facts_of(path);
    assert(facts.is_protected && facts.others == 0 && facts.denials == 0);
    assert(facts.user_full == 1 && facts.system_full == 1 && facts.handed_down == 2);
}

/* What something in the folder has to be: only what the folder hands down. */
static void
expect_entry_private(const char* path) {
    const list_facts facts = facts_of(path);
    assert(!facts.is_protected && facts.others == 0 && facts.denials == 0 && facts.own == 0);
    assert(facts.user_full == 1 && facts.system_full == 1);
}

static int
case_new_folder(void) {
    char file[DSD_TEST_PATH_MAX];
    char sub[DSD_TEST_PATH_MAX];
    open_to_everyone(g_dir, 0); /* a parent that hands on a grant to everyone */
    assert(dsd_private_dir(g_home) == 0);
    assert(g_list_given == 1 && g_set_calls == 0); /* never open, not for a moment */
    expect_folder_private(g_home);
    join(file, sizeof file, g_home, "file");
    join(sub, sizeof sub, g_home, "sub");
    make_file(file);
    assert(CreateDirectoryA(sub, NULL));
    expect_entry_private(file);
    expect_entry_private(sub);
    assert(dsd_remove_file(file) == 0 && dsd_test_rmdir(sub) == 0);
    return 0;
}

static int
case_open_folder(void) {
    open_to_everyone(g_dir, 0);
    assert(CreateDirectoryA(g_home, NULL)); /* inherits the grant */
    assert(facts_of(g_home).others > 0);
    assert(dsd_private_dir(g_home) == 0);
    expect_folder_private(g_home);
    open_to_everyone(g_home, 1); /* has it itself */
    assert(dsd_private_dir(g_home) == 0);
    expect_folder_private(g_home);
    return 0;
}

/* Lists that come close to the one that is promised. */
static int
case_other_lists(void) {
    const PSID system = (PSID)g_system;
    const list_entry denies[] = {{1, HANDED_ON, FILE_ADD_FILE, g_user},
                                 {0, HANDED_ON, FILE_ALL_ACCESS, g_user},
                                 {0, HANDED_ON, FILE_ALL_ACCESS, system}};
    const list_entry no_system[] = {{0, HANDED_ON, FILE_ALL_ACCESS, g_user}};
    const list_entry stops[] = {{0, HANDED_ON | NO_PROPAGATE_INHERIT_ACE, FILE_ALL_ACCESS, g_user},
                                {0, HANDED_ON | NO_PROPAGATE_INHERIT_ACE, FILE_ALL_ACCESS, system}};
    const list_entry reads[] = {{0, HANDED_ON, FILE_GENERIC_READ | WRITE_DAC, g_user},
                                {0, HANDED_ON, FILE_ALL_ACCESS, system}};

    const list_entry one_more[] = {{0, HANDED_ON, FILE_ALL_ACCESS, g_user},
                                   {0, HANDED_ON, FILE_ALL_ACCESS, system},
                                   {0, HANDED_ON, FILE_GENERIC_READ, (PSID)g_everyone}};

    const struct {
        const list_entry* entries;
        size_t count;
    } lists[] = {{denies, 3}, {no_system, 1}, {stops, 2}, {reads, 2}, {one_more, 3}};

    assert(CreateDirectoryA(g_home, NULL));
    for (size_t i = 0; i < sizeof lists / sizeof lists[0]; i++) {
        set_list(g_home, 1, lists[i].entries, lists[i].count);
        assert(dsd_private_dir(g_home) == 0);
        expect_folder_private(g_home);
    }
    g_set_calls = 0;
    assert(dsd_private_dir(g_home) == 0 && g_set_calls == 0); /* the right one is left alone */
    return 0;
}

static int
case_contents_untouched(void) {
    char file[DSD_TEST_PATH_MAX];
    assert(CreateDirectoryA(g_home, NULL));
    join(file, sizeof file, g_home, "file");
    make_file(file);
    open_to_everyone(file, 0);
    const list_facts before = facts_of(file);
    assert(before.others > 0);
    assert(dsd_private_dir(g_home) == 0);
    const list_facts after = facts_of(file);
    assert(after.others == before.others && after.own == before.own); /* the folder itself only */
    assert(dsd_remove_file(file) == 0);
    return 0;
}

/* Whether the test's folder is on a volume of this computer that has lists at all. */
static int
volume_has_lists(void) {
    char root[DSD_TEST_PATH_MAX];
    DWORD features = 0;
    assert(GetVolumePathNameA(g_dir, root, sizeof root));
    assert(GetVolumeInformationA(root, NULL, 0, NULL, NULL, &features, NULL, 0));
    return GetDriveTypeA(root) != DRIVE_REMOTE && (features & FILE_PERSISTENT_ACLS) != 0;
}

/* Where a list naming this computer's user could shut that user out, none is set. */
static int
case_other_computer(void) {
    g_is_remote = 1;
    assert(dsd_private_dir(g_home) == 1); /* a new one */
    assert(dsd_private_dir(g_home) == 1); /* and one that is there */
    g_no_list_set = 1;                    /* the server lets this user change the content only */
    assert(dsd_private_dir(g_home) == 1);
    assert(g_list_given == 0 && g_set_calls == 0);
    assert(!facts_of(g_home).is_protected);
    g_is_remote = 0;
    if (volume_has_lists()) {
        errno = 0;
        assert(dsd_private_dir(g_home) == -1 && errno == EACCES); /* here it is a fault */
    }
    return 0;
}

static int
case_link(void) {
    char target[DSD_TEST_PATH_MAX];
    join(target, sizeof target, g_dir, "target");
    assert(CreateDirectoryA(target, NULL));
    open_to_everyone(target, 1);
    if (!dsd_test_make_link(target, g_home, 1)) {
        assert(dsd_test_rmdir(target) == 0);
        return dsd_test_not_checked("links: this user can make none");
    }
    errno = 0;
    assert(dsd_private_dir(g_home) == -1);
    assert(errno == ELOOP);
    assert(facts_of(target).others > 0);
    assert(dsd_test_rmdir(g_home) == 0 && dsd_test_rmdir(target) == 0);
    return 0;
}

static int
case_not_a_folder(void) {
    char path[DSD_TEST_PATH_MAX];
    join(path, sizeof path, g_dir, "file");
    make_file(path);
    errno = 0;
    assert(dsd_private_dir(path) == -1);
    assert(errno == ENOTDIR);
    assert(dsd_remove_file(path) == 0);
    join(path, sizeof path, g_home, "below");
    assert(dsd_private_dir(path) == -1); /* the folder above is missing */
    assert(errno == ENOENT);
    assert(dsd_private_dir("") == -1);
    assert(dsd_private_dir(NULL) == -1);
    return 0;
}

typedef struct {
    const char* name;
    int needs_lists; /* nothing to see where lists are not kept */
    int (*run)(void);
} dir_case;

/* The form for a folder that is there makes none, and is the same for one that is. */
static int
case_there(void) {
    assert(dsd_private_dir_there(g_home) == -1 && errno == ENOENT);
    assert(dsd_path_exists_nofollow(g_home) == 0);
    assert(CreateDirectoryA(g_home, NULL));
    open_to_everyone(g_home, 1);
    assert(dsd_private_dir_there(g_home) == 0);
    expect_folder_private(g_home);
    return 0;
}

/* Nobody works as another user in the same console here: all that is there is this user's. */
static int
case_own(void) {
    assert(dsd_path_is_own(g_home) == -1 && errno == ENOENT);
    assert(dsd_path_is_own("") == -1 && errno == EINVAL && dsd_path_is_own(NULL) == -1 && errno == EINVAL);
    assert(CreateDirectoryA(g_home, NULL));
    assert(dsd_path_is_own(g_home) == 1 && dsd_path_is_own("C:\\") == 1);
    char link_name[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(link_name, sizeof link_name, g_dir, "link") == 0);
    if (dsd_test_make_link(g_home, link_name, 1)) { /* the link counts for what it leads to */
        assert(dsd_path_is_own(link_name) == 1 && dsd_test_rmdir(g_home) == 0);
        assert(dsd_path_is_own(link_name) == -1 && RemoveDirectoryA(link_name));
    }
    return 0;
}

static const dir_case k_cases[] = {
    {"new_folder", 1, case_new_folder},
    {"open_folder", 1, case_open_folder},
    {"other_lists", 1, case_other_lists},
    {"there", 1, case_there},
    {"own", 0, case_own},
    {"contents_untouched", 1, case_contents_untouched},
    {"link", 1, case_link},
    {"other_computer", 0, case_other_computer},
    {"not_a_folder", 0, case_not_a_folder},
};

/* Whether a protected list comes back as it was set: not on FAT, and not where another system makes lists up. */
static int
lists_are_kept(void) {
    if (!volume_has_lists()) {
        assert(dsd_private_dir(g_home) == 1);
        assert(dsd_test_rmdir(g_home) == 0);
        return 0;
    }
    assert(CreateDirectoryA(g_home, NULL));
    open_to_everyone(g_home, 1);
    const list_facts facts = facts_of(g_home);
    const int kept = facts.is_protected && facts.others == 1 && facts.own == 2;
    if (!kept) {
        const int answer = dsd_private_dir(g_home);
        DSD_FPRINTF(stderr, "lists are not kept here; the answer is %d\n", answer);
        assert(answer != 0); /* what it is not, it must not be called */
    }
    assert(dsd_test_rmdir(g_home) == 0);
    return kept;
}

int
main(int argc, char** argv) {
    load_sids();
    for (size_t i = 0; argc == 2 && i < sizeof k_cases / sizeof k_cases[0]; i++) {
        if (strcmp(argv[1], k_cases[i].name) != 0) {
            continue;
        }
        assert(dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsd_neo_private_dir") != NULL);
        join(g_home, sizeof g_home, g_dir, "home");
        const int rc = k_cases[i].needs_lists && !lists_are_kept()
                           ? dsd_test_not_checked("lists: this system does not keep them")
                           : k_cases[i].run();
        (void)dsd_test_rmdir(g_home);
        assert(dsd_test_rmdir(g_dir) == 0);
        return rc;
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}
