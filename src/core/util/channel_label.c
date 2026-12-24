// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Resolver for the label of the channel currently being listened to.
 */

#include <dsd-neo/core/channel_label.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/runtime/tuner_owner.h>

#include <stddef.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"

/*
 * Both candidates are DSD_CHANNEL_LABEL_SIZE char arrays owned by dsd_state, so
 * the returned pointer stays valid for the caller's copy and is bounded by that
 * size even if a writer ever fills one to the brim.
 */
/* Whether the active --trunk-scan target names the channel; it outranks the -Y scan list. None does while MBE files
   play: no scan runs then, whatever is configured, and a reused state can still hold the last one's. */
static int
channel_label_trunk_scan_names(const dsd_opts* opts, const dsd_state* state) {
    return opts->playfiles != 1 && dsd_trunk_scan_owns_tuner(opts, state) && state->trunk_scan_active_id[0] != '\0';
}

static const char*
channel_label_pick(const dsd_opts* opts, const dsd_state* state, dsd_channel_label_source* source) {
    *source = DSD_CHANNEL_LABEL_SOURCE_NONE;
    if (channel_label_trunk_scan_names(opts, state)) {
        *source = DSD_CHANNEL_LABEL_SOURCE_TRUNK_SCAN;
        /* The id, not the target's display label: the label is the channel's identity in history, and two targets
         * may share a display name (issue #782). Frontends name an id for display (the Qt channel-name map). */
        return state->trunk_scan_active_id;
    }
    /* The row heard, not the one before the cursor (issue #666): a step moves lcn_freq_roll before its row lands, and
     * the calls of the row it leaves end after that (at the carrier boundary), so roll - 1 would name them after a row
     * skipped over, or none after a wrap. A row whose frequency is 0 -- the placeholder an importer writes to keep the
     * file's numbering -- is stepped over without a retune, so the receiver is still on the row heard for that whole
     * hangtime and the placeholder's name would credit the wrong channel. */
    const int heard = dsd_channel_label_scan_list_row(opts, state);
    if (heard >= 0) {
        const char* name = dsd_state_trunk_lcn_name_get(state, (size_t)heard);
        if (name && name[0] != '\0') {
            *source = DSD_CHANNEL_LABEL_SOURCE_SCAN_LIST;
        }
        return name;
    }
    return NULL;
}

int
dsd_channel_label_scan_list_row(const dsd_opts* opts, const dsd_state* state) {
    if (!opts || !state || opts->playfiles == 1 || channel_label_trunk_scan_names(opts, state)
        || opts->scanner_mode != 1) {
        return -1;
    }
    return dsd_state_lcn_heard_row(state);
}

dsd_channel_label_source
dsd_channel_label_current_source(const dsd_opts* opts, const dsd_state* state) {
    dsd_channel_label_source source = DSD_CHANNEL_LABEL_SOURCE_NONE;
    if (opts && state) {
        (void)channel_label_pick(opts, state, &source);
    }
    return source;
}

int
dsd_channel_label_current(const dsd_opts* opts, const dsd_state* state, char* out, size_t out_sz) {
    if (out && out_sz > 0) {
        out[0] = '\0';
    }
    if (!opts || !state) {
        return 0;
    }
    dsd_channel_label_source source = DSD_CHANNEL_LABEL_SOURCE_NONE;
    const char* label = channel_label_pick(opts, state, &source);
    if (source == DSD_CHANNEL_LABEL_SOURCE_NONE || !label || label[0] == '\0') {
        return 0;
    }
    if (out && out_sz > 0) {
        DSD_SNPRINTF(out, out_sz, "%.*s", (int)(DSD_CHANNEL_LABEL_SIZE - 1), label);
    }
    return 1;
}
