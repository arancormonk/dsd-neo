// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * dsd_rename_noreplace_by_reservation() after a rename() that is reported as failed (GNU ld --wrap): its own empty claim
 * goes, and nothing else at the name does: not the moved file, when the rename did happen, nor what someone wrote there.
 */

#include <assert.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "file_compat_internal.h"
#include "test_platform_rename_claim.h"
#include "test_support.h"

enum { NOTHING, MOVES, WRITTEN_TO, TAKEN };

static int g_meanwhile;
static int g_free_fd; /* the first free descriptor before the call */

static int
next_descriptor(void) {
    const int fd = dup(0);
    assert(fd >= 0 && close(fd) == 0);
    return fd;
}

static void
write_text(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    assert(fp != NULL && fputs(text, fp) >= 0 && fclose(fp) == 0);
}

int
seam_rename(const char* from, const char* to) {
    assert(next_descriptor() > g_free_fd); /* the claim is still open, so its number is not another file's */
    if (g_meanwhile == MOVES) {
        assert(real_rename(from, to) == 0);
    } else if (g_meanwhile == WRITTEN_TO) {
        write_text(to, "theirs");
    } else if (g_meanwhile == TAKEN) {
        char beside[DSD_TEST_PATH_MAX + 8];
        DSD_SNPRINTF(beside, sizeof beside, "%s.new", to);
        write_text(beside, "");
        assert(real_rename(beside, to) == 0);
    }
    errno = EIO;
    return -1;
}

static int
holds(const char* path, const char* text) {
    char buf[32];
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp == NULL) {
        return 0;
    }
    const size_t n = fread(buf, 1U, sizeof buf, fp);
    assert(fclose(fp) == 0);
    return n == strlen(text) && memcmp(buf, text, n) == 0;
}

int
main(void) {
    char dir[DSD_TEST_PATH_MAX];
    char from[DSD_TEST_PATH_MAX];
    char to[DSD_TEST_PATH_MAX];
    assert(dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_rename_claim") != NULL);
    assert(dsd_test_path_join(from, sizeof from, dir, "from") == 0);
    assert(dsd_test_path_join(to, sizeof to, dir, "to") == 0);
    for (g_meanwhile = NOTHING; g_meanwhile <= TAKEN; g_meanwhile++) {
        write_text(from, "moved");
        g_free_fd = next_descriptor();
        errno = 0;
        assert(dsd_rename_noreplace_by_reservation(from, to) == -1 && errno == EIO);
        assert(next_descriptor() == g_free_fd);
        assert(holds(from, "moved") == (g_meanwhile != MOVES));
        if (g_meanwhile == NOTHING) {
            assert(dsd_path_exists_nofollow(to) == 0);
            continue;
        }
        assert(holds(to, g_meanwhile == MOVES ? "moved" : g_meanwhile == WRITTEN_TO ? "theirs" : ""));
        assert(remove(to) == 0);
    }
    (void)remove(from);
    assert(dsd_test_rmdir(dir) == 0);
    printf("PLATFORM_RENAME_CLAIM: OK\n");
    return 0;
}
