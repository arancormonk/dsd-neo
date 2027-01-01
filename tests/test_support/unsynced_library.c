// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the library syncs is not synced: waiting for the disk is most of the time of a test that saves often, and no case
 * ends in a power cut. */

#include <dsd-neo/platform/file_compat.h>
#include <stddef.h>

/* The header declares both by these names here (tests/CMakeLists.txt, dsd-neo_test_unsynced_library). */
int
test_fsync(int fd) {
    (void)fd;
    return 0;
}

dsd_replace_status
test_replace_unsynced(const char* tmp_path, const char* final_path, dsd_replace_error* error) {
    if (error != NULL) {
        error->code = 0;
        error->native = 0U;
    }
    return dsd_move_over(tmp_path, final_path) == 0 ? DSD_REPLACE_SYNCED : DSD_REPLACE_FAILED;
}
