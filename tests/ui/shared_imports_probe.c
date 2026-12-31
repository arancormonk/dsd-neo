// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The answers of file_system_probe.h and test_env.h, which are C, for the C++ of UI_QT_SHARED_IMPORTS. */

#include "shared_imports_probe.h"
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include "test_env.h"

#include "file_system_probe.h"

int
shared_imports_has_locks(const char* folder) {
    return dsd_test_fs_has_locks(folder);
}

int
shared_imports_link(const char* target, const char* name) {
    return dsd_test_make_link(target, name, 1);
}

void
shared_imports_unlink(const char* name) {
    if (dsd_remove_file(name) != 0) { /* on Windows a link to a folder goes as one */
        (void)dsd_rmdir(name);
    }
}

int
shared_imports_set_home(const char* folder) {
    return dsd_test_setenv("HOME", folder, 1) == 0 && dsd_test_setenv("USERPROFILE", folder, 1) == 0 ? 0 : -1;
}

int
shared_imports_not_checked(const char* what) {
    return dsd_test_not_checked(what);
}
