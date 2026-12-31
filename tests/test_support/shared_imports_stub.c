// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The browser and the picker for shared files, in a test of those for everybody else: nothing is shared there, so
   neither is ever opened. UI_SHARED_IMPORTS_* tests them. */

#include <dsd-neo/core/safe_api.h>
#include <stdio.h>
#include <stdlib.h>

#include "csv_picker.h"
#include "rr_browse.h"

void
rr_shared_browse_open(void) {
    DSD_FPRINTF(stderr, "the browser for shared files was opened\n");
    abort();
}

void
ui_csv_shared_picker_open(const UiCsvPickerRequest* request) {
    (void)request;
    DSD_FPRINTF(stderr, "the picker for shared files was opened\n");
    abort();
}
