// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Which stored CSVs the running session uses, for what may not happen to one meanwhile. */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/runtime/path_policy.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <stddef.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "services.h"

int
svc_session_uses_file(const dsd_opts* opts, const dsd_state* state, const char* path) {
    if (!opts || !state || !path || path[0] == '\0') {
        return 0;
    }
    /* What a row's own settings stand over for now; NULL without a scan. */
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    if (dsd_path_user_names_file(opts->group_in_file, path) || dsd_path_user_names_file(opts->chan_in_file, path)
        || (configured && dsd_path_user_names_file(configured->group_in_file, path))
        || dsd_engine_trunk_scan_uses_file(state, path)) {
        return 1;
    }
    for (int i = 0; i < state->lcn_freq_count; i++) {
        const dsd_scan_row_profile* row = dsd_channel_profile_get(state, (size_t)i);
        if (row && (row->values.present & DSD_SCAN_OPT_GROUP)
            && dsd_path_user_names_file(row->values.group_file, path)) {
            return 1;
        }
    }
    return 0;
}
