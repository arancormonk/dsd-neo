// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/call_view.h>
#include <dsd-neo/app_control/input_view.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/synctype_ids.h>
#include <stddef.h>
#include <stdint.h>

int
dsd_app_input_plays_files(const dsd_opts* opts) {
    return (opts != NULL && opts->playfiles == 1) ? 1 : 0;
}

int
dsd_app_input_is_radio(const dsd_opts* opts) {
    return (!dsd_app_input_plays_files(opts) && dsd_opts_input_is_radio(opts)) ? 1 : 0;
}

int
dsd_app_input_is_iq_replay(const dsd_opts* opts) {
    return (!dsd_app_input_plays_files(opts) && dsd_opts_input_is_iq_replay(opts)) ? 1 : 0;
}

int
dsd_app_input_radio_can_tune(const dsd_opts* opts) {
    return (!dsd_app_input_plays_files(opts) && dsd_opts_radio_can_tune(opts)) ? 1 : 0;
}

uint32_t
dsd_app_input_tuned_freq_hz(const dsd_opts* opts) {
    return dsd_app_input_plays_files(opts) ? 0U : dsd_opts_tuned_freq_hz(opts);
}

int
dsd_app_input_trunking(const dsd_opts* opts) {
    return (opts != NULL && opts->trunk_enable == 1 && !dsd_app_input_plays_files(opts)) ? 1 : 0;
}

void
dsd_app_shown_sync_reset(dsd_app_shown_sync* shown) {
    if (shown != NULL) {
        shown->type = DSD_SYNC_NONE;
        shown->seen_m = 0.0;
    }
}

void
dsd_app_shown_sync_update(dsd_app_shown_sync* shown, int synctype, int plays_files, double now_m) {
    if (shown == NULL) {
        return;
    }
    if (synctype != DSD_SYNC_NONE || plays_files) {
        shown->type = synctype;
        shown->seen_m = now_m;
    } else if (shown->type != DSD_SYNC_NONE && (now_m - shown->seen_m) > DSD_APP_SYNC_HOLD_S) {
        shown->type = DSD_SYNC_NONE;
    }
}
