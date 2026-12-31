// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the wizard saves with shared files, in the test of the wizard for everybody else: nothing is shared there, so no
   job is ever made. UI_SHARED_WIZARD_* tests them. */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_refresh.h>
#include <stdio.h>
#include <stdlib.h>

#include "rr_shared_wizard.h"

static void
never(const char* what) {
    DSD_FPRINTF(stderr, "%s was called, and nothing is shared\n", what);
    abort();
}

RrSharedImport*
rr_shared_import_new(void) {
    never("rr_shared_import_new()");
    return NULL;
}

void
rr_shared_import_free(RrSharedImport* job) {
    (void)job;
    never("rr_shared_import_free()");
}

int
rr_shared_import_start(RrSharedImport* job) {
    (void)job;
    never("rr_shared_import_start()");
    return -1;
}

void
rr_shared_import_error(const RrSharedImport* job, char* out, size_t out_sz) {
    (void)job;
    (void)out;
    (void)out_sz;
    never("rr_shared_import_error()");
}

RrSharedRefresh*
rr_shared_refresh_new(void) {
    never("rr_shared_refresh_new()");
    return NULL;
}

/* The wizard drops whatever refresh there is; here that is none. */
void
rr_shared_refresh_free(RrSharedRefresh* job) {
    if (job != NULL) {
        never("rr_shared_refresh_free()");
    }
}

int
rr_shared_refresh_allowed(const RrSharedRefresh* job, char* out, size_t out_sz) {
    (void)job;
    (void)out;
    (void)out_sz;
    never("rr_shared_refresh_allowed()");
    return 0;
}

size_t
rr_shared_refresh_build(RrSharedRefresh* job, const dsd_rr_refresh_system* system, char* out, size_t out_sz) {
    (void)job;
    (void)system;
    (void)out;
    (void)out_sz;
    never("rr_shared_refresh_build()");
    return 0U;
}

int
rr_shared_refresh_start(RrSharedRefresh* job) {
    (void)job;
    never("rr_shared_refresh_start()");
    return -1;
}

int
rr_shared_refresh_text(const RrSharedRefresh* job, char* out, size_t out_sz) {
    (void)job;
    (void)out;
    (void)out_sz;
    never("rr_shared_refresh_text()");
    return 0;
}

dsd_rr_encrypted_tg_policy
rr_shared_next_policy(dsd_rr_encrypted_tg_policy policy) {
    never("rr_shared_next_policy()");
    return policy;
}
