// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Files held for the session before they are compared and used. See import_hold.h. */

#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_hold.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <stddef.h>

static int
is_as_seen(const dsd_app_import_use* use) {
    dsd_app_import_seen now;
    return use->seen == NULL
           || (dsd_app_import_look(use->path, NULL, &now) == 0 && dsd_file_mark_same(&now.file, &use->seen->file) == 1
               && dsd_file_mark_same(&now.record, &use->seen->record) == 1);
}

dsd_app_import_hold_outcome
dsd_app_import_hold(const dsd_app_import_use* uses, size_t count, dsd_managed_command** hold) {
    const char* paths[DSD_APP_IMPORT_HOLD_MAX] = {NULL};
    *hold = NULL;
    for (size_t i = 0; i < count && i < DSD_APP_IMPORT_HOLD_MAX; i++) {
        paths[i] = uses[i].path;
    }
    if (count > DSD_APP_IMPORT_HOLD_MAX || dsd_managed_reserve(paths, count, NULL, hold) != 0) {
        return DSD_APP_IMPORT_HOLD_REFUSED;
    }
    for (size_t i = 0; i < count; i++) {
        if (!is_as_seen(&uses[i])) {
            dsd_app_import_hold_end(*hold);
            *hold = NULL;
            return DSD_APP_IMPORT_HOLD_CHANGED;
        }
    }
    return DSD_APP_IMPORT_HELD;
}

void
dsd_app_import_hold_end(dsd_managed_command* hold) {
    if (hold != NULL) {
        dsd_managed_unreserve(hold);
        dsd_managed_tidy();
    }
}
