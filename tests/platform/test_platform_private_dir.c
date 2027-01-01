// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A folder that only this user can enter (dsd-neo/platform/private_dir.h) on POSIX: modes, owners, links and inherited
 * access lists. One case per run, named by the first argument. A case this user or the file system cannot show ends
 * with 77, which CTest reports as skipped. Windows: test_platform_private_dir_win32.c; answers a system rarely gives:
 * test_platform_shared_file_seams.c.
 */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/private_dir.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/xattr.h>
#elif defined(__APPLE__)
#include <membership.h>
#include <sys/acl.h>
#include <uuid/uuid.h>
#endif

#include "file_system_probe.h"
#include "test_support.h"

static char g_dir[DSD_TEST_PATH_MAX];  /* the test's own */
static char g_home[DSD_TEST_PATH_MAX]; /* the folder a case works on, in it */

static void
join(char* out, size_t out_size, const char* dir, const char* name) {
    assert(dsd_test_path_join(out, out_size, dir, name) == 0);
}

/* The access bits alone: a folder can hand down its setgid bit. */
static unsigned
mode_of(const char* path) {
    struct stat st;
    assert(lstat(path, &st) == 0);
    return (unsigned)(st.st_mode & 0777);
}

static void
make_folder(const char* path, unsigned mode) {
    assert(mkdir(path, 0700) == 0);
    assert(chmod(path, (mode_t)mode) == 0);
    assert(mode_of(path) == mode);
}

static void
make_file(const char* path, unsigned mode) {
    FILE* fp = dsd_fopen_private(path, "wb");
    assert(fp != NULL);
    assert(fclose(fp) == 0);
    assert(chmod(path, (mode_t)mode) == 0);
    assert(mode_of(path) == mode);
}

/* The folder @p path must be answered with -1, and a reason. */
static void
expect_not_private(const char* path) {
    errno = 0;
    assert(dsd_private_dir(path) == -1);
    assert(errno != 0);
}

static int
case_new_folder(void) {
    const mode_t before = umask(0); /* one that takes nothing away */
    assert(dsd_private_dir(g_home) == 0);
    (void)umask(before);
    assert(mode_of(g_home) == 0700);
    assert(dsd_private_dir(g_home) == 0); /* and again on the one that is there */
    return 0;
}

static int
case_wide_folder(void) {
    static const unsigned k_modes[][2] = {{0777, 0700}, {0755, 0700}, {0710, 0700}, {0701, 0700}, {0550, 0500}};
    for (size_t i = 0; i < sizeof k_modes / sizeof k_modes[0]; i++) {
        make_folder(g_home, k_modes[i][0]);
        assert(dsd_private_dir(g_home) == 0);
        assert(mode_of(g_home) == k_modes[i][1]); /* never wider for its owner than it was */
        assert(rmdir(g_home) == 0);
    }
    return 0;
}

/* The form for a folder that is there makes none, and is the same for one that is. */
static int
case_there(void) {
    assert(dsd_private_dir_there(g_home) == -1 && errno == ENOENT);
    assert(dsd_path_exists_nofollow(g_home) == 0);
    make_folder(g_home, 0755);
    assert(dsd_private_dir_there(g_home) == 0);
    assert(mode_of(g_home) == 0700);
    return 0;
}

/* Whose something is, by its owner alone. */
static int
case_own(void) {
    char link_name[DSD_TEST_PATH_MAX];
    join(link_name, sizeof link_name, g_dir, "link");
    assert(dsd_path_is_own(g_home) == -1 && errno == ENOENT);
    assert(dsd_path_is_own("") == -1 && errno == EINVAL && dsd_path_is_own(NULL) == -1 && errno == EINVAL);
    make_folder(g_home, 0500);
    assert(dsd_path_is_own(g_home) == 1 && mode_of(g_home) == 0500);
    assert(symlink(g_home, link_name) == 0 && dsd_path_is_own(link_name) == 1 && unlink(link_name) == 0);
    struct stat root;
    assert(stat("/", &root) == 0 && dsd_path_is_own("/") == (root.st_uid == geteuid()));
    return 0;
}

static int
case_contents_untouched(void) {
    char file[DSD_TEST_PATH_MAX];
    make_folder(g_home, 0755);
    join(file, sizeof file, g_home, "file");
    make_file(file, 0644);
    assert(dsd_private_dir(g_home) == 0);
    assert(mode_of(g_home) == 0700);
    assert(mode_of(file) == 0644); /* the folder itself only */
    assert(unlink(file) == 0);
    return 0;
}

static int
case_other_owner(void) {
    struct stat st;
    if (stat("/", &st) != 0 || st.st_uid == geteuid()) {
        return dsd_test_not_checked("a folder of another user: this user owns the root folder");
    }
    const unsigned before = mode_of("/");
    expect_not_private("/");
    assert(mode_of("/") == before);
    return 0;
}

static int
case_not_a_folder(void) {
    char path[DSD_TEST_PATH_MAX];
    char below[DSD_TEST_PATH_MAX];
    join(path, sizeof path, g_dir, "file");
    make_file(path, 0644);
    expect_not_private(path);
    assert(mode_of(path) == 0644);
    join(below, sizeof below, path, "below");
    expect_not_private(below);
    join(below, sizeof below, g_home, "below");
    expect_not_private(below); /* the folder above is missing */
    expect_not_private("");
    expect_not_private(NULL);
    assert(unlink(path) == 0);
    return 0;
}

static int
case_link(void) {
    char target[DSD_TEST_PATH_MAX];
    char link_name[DSD_TEST_PATH_MAX];
    char slash[DSD_TEST_PATH_MAX];
    join(target, sizeof target, g_dir, "target");
    join(link_name, sizeof link_name, g_dir, "link");
    join(slash, sizeof slash, g_dir, "link//");
    if (!dsd_test_make_link(target, link_name, 1)) {
        return dsd_test_not_checked("links: none can be made here");
    }
    expect_not_private(link_name);
    assert(dsd_path_exists_nofollow(target) == 0); /* not made through the link */
    make_folder(target, 0755);
    expect_not_private(link_name);
    expect_not_private(slash); /* a separator at the end does not make it a folder */
    assert(mode_of(target) == 0755);
    assert(rmdir(target) == 0 && unlink(link_name) == 0);
    return 0;
}

#if defined(__linux__)
/* A default access list as the kernel stores it (linux/posix_acl_xattr.h): the owner everything, one named user
   everything, the group and others nothing, and a mask that lets the named one through. */
typedef struct {
    uint16_t tag;
    uint16_t perm;
    uint32_t id;
} acl_entry;

typedef struct {
    uint32_t version;
    acl_entry entries[5];
} acl_list;

/* What the mask of @p path's access list still lets a named user do. */
static unsigned
named_rights(const char* path) {
    acl_list list;
    DSD_MEMSET(&list, 0, sizeof list);
    assert(getxattr(path, "system.posix_acl_access", &list, sizeof list) == (ssize_t)sizeof list);
    assert(list.entries[1].tag == 0x02 && list.entries[3].tag == 0x10);
    return (unsigned)(list.entries[1].perm & list.entries[3].perm);
}

static int
case_inherited_grants(void) {
    /* The named user is this one: another number need not exist in a container. */
    const acl_list open_list = {2,
                                {{0x01, 7, UINT32_MAX},
                                 {0x02, 7, (uint32_t)geteuid()},
                                 {0x04, 0, UINT32_MAX},
                                 {0x10, 7, UINT32_MAX},
                                 {0x20, 0, UINT32_MAX}}};
    const uint16_t probe = 1;
    unsigned char low = 0;
    DSD_MEMCPY(&low, &probe, 1);
    if (low != 1U) {
        return dsd_test_not_checked("inherited grants: the list here is written for the other byte order");
    }
    if (setxattr(g_dir, "system.posix_acl_default", &open_list, sizeof open_list, 0) != 0) {
        assert(dsd_test_errno_is_unsupported(errno));
        return dsd_test_not_checked("inherited grants: no access lists here");
    }
    /* One that is there already has the grant in force until it is made private. */
    assert(mkdir(g_home, 0770) == 0);
    assert(chmod(g_home, 0770) == 0);
    assert(named_rights(g_home) == 7U);
    assert(dsd_private_dir(g_home) == 0);
    assert(named_rights(g_home) == 0U);
    assert(mode_of(g_home) == 0700);
    assert(rmdir(g_home) == 0);

    assert(dsd_private_dir(g_home) == 0); /* a new one inherits it, without effect */
    assert(named_rights(g_home) == 0U);
    return 0;
}
#elif defined(__APPLE__)
/* Let everyone list and search @p path, and whatever is made in it. 0, or -1 when there are no lists here. */
static int
add_grant(const char* path) {
    uuid_t everyone;
    acl_entry_t entry = NULL;
    acl_permset_t perms = NULL;
    acl_flagset_t flags = NULL;
    acl_t acl = acl_init(1);
    assert(acl != NULL);
    const int made = mbr_gid_to_uuid(12, everyone) == 0 && acl_create_entry(&acl, &entry) == 0
                     && acl_set_tag_type(entry, ACL_EXTENDED_ALLOW) == 0 && acl_set_qualifier(entry, everyone) == 0
                     && acl_get_permset(entry, &perms) == 0 && acl_add_perm(perms, ACL_LIST_DIRECTORY) == 0
                     && acl_add_perm(perms, ACL_SEARCH) == 0 && acl_set_permset(entry, perms) == 0
                     && acl_get_flagset_np(entry, &flags) == 0 && acl_add_flag_np(flags, ACL_ENTRY_FILE_INHERIT) == 0
                     && acl_add_flag_np(flags, ACL_ENTRY_DIRECTORY_INHERIT) == 0
                     && acl_set_flagset_np(entry, flags) == 0;
    assert(made);
    const int set = acl_set_file(path, ACL_TYPE_EXTENDED, acl) == 0;
    assert(set || dsd_test_errno_is_unsupported(errno));
    (void)acl_free(acl);
    return set ? 0 : -1;
}

static int
has_grant(const char* path) {
    acl_t acl = acl_get_file(path, ACL_TYPE_EXTENDED);
    acl_entry_t entry = NULL;
    const int has = acl != NULL && acl_get_entry(acl, ACL_FIRST_ENTRY, &entry) == 0;
    if (acl != NULL) {
        (void)acl_free(acl);
    }
    return has;
}

static int
case_inherited_grants(void) {
    char file[DSD_TEST_PATH_MAX];
    if (add_grant(g_dir) != 0) {
        return dsd_test_not_checked("inherited grants: no access lists here");
    }
    assert(has_grant(g_dir));
    assert(mkdir(g_home, 0700) == 0);
    assert(has_grant(g_home)); /* mode 0700, and everyone can list it */
    assert(dsd_private_dir(g_home) == 0);
    assert(!has_grant(g_home));
    join(file, sizeof file, g_home, "file");
    make_file(file, 0600);
    assert(!has_grant(file)); /* nothing is handed on any more */
    assert(unlink(file) == 0);
    return 0;
}
#else
static int
case_inherited_grants(void) {
    return dsd_test_not_checked("inherited grants: this test cannot set an access list on this system");
}
#endif

typedef struct {
    const char* name;
    int (*run)(void);
} dir_case;

static const dir_case k_cases[] = {
    {"new_folder", case_new_folder},
    {"wide_folder", case_wide_folder},
    {"there", case_there},
    {"own", case_own},
    {"contents_untouched", case_contents_untouched},
    {"other_owner", case_other_owner},
    {"not_a_folder", case_not_a_folder},
    {"link", case_link},
    {"inherited_grants", case_inherited_grants},
};

/* What has no permissions, or permissions somebody makes up, must not be called private. */
static int
modes_are_kept(void) {
    if (dsd_test_fs_keeps_modes(g_dir)) {
        return 1;
    }
    assert(dsd_private_dir(g_home) != 0);
    assert(rmdir(g_home) == 0);
    return 0;
}

int
main(int argc, char** argv) {
    for (size_t i = 0; argc == 2 && i < sizeof k_cases / sizeof k_cases[0]; i++) {
        if (strcmp(argv[1], k_cases[i].name) != 0) {
            continue;
        }
        assert(dsd_test_mkdtemp(g_dir, sizeof g_dir, "dsd_neo_private_dir") != NULL);
        join(g_home, sizeof g_home, g_dir, "home");
        const int rc =
            modes_are_kept() ? k_cases[i].run() : dsd_test_not_checked("modes: this file system does not keep them");
        (void)rmdir(g_home);
        assert(rmdir(g_dir) == 0);
        return rc;
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}
