// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/staged_text.h>
#include <dsd-neo/runtime/log.h>
#include <stddef.h>
#include "staged_text_internal.h"

static void
staged_text_write(dsd_opts* opts, dsd_staged_text_sink sink, const char* record, size_t len) {
    switch (sink) {
        case DSD_STAGED_TEXT_P25_SM_LOG: (void)dsd_p25_sm_log_write_record(opts, record, len); break;
        case DSD_STAGED_TEXT_EVENT_LOG: dsd_event_log_write_record(opts, record, len); break;
        case DSD_STAGED_TEXT_FRAME_LOG: (void)dsd_frame_log_write_record(opts, record, len); break;
        default: break;
    }
}

/* The event log closes its file after every record; the other two keep a buffered stream open. */
static void
staged_text_flush(dsd_opts* opts, dsd_staged_text_sink sink) {
    if (sink == DSD_STAGED_TEXT_P25_SM_LOG) {
        dsd_p25_sm_log_flush_checked(opts);
    } else if (sink == DSD_STAGED_TEXT_FRAME_LOG) {
        dsd_frame_log_flush_checked(opts);
    }
}

/* Through the sink's own logging call (DIRECT by now), so the marker takes that sink's format and stamp. */
static void
staged_text_write_marker(dsd_opts* opts, dsd_staged_text_sink sink, unsigned long dropped) {
    char text[96];
    DSD_SNPRINTF(text, sizeof text, DSD_STAGED_TEXT_DROPPED_FORMAT, dropped);
    switch (sink) {
        case DSD_STAGED_TEXT_P25_SM_LOG:
            dsd_p25_sm_logf(opts, "event=log_staging_overflow dropped=%lu", dropped);
            break;
        case DSD_STAGED_TEXT_EVENT_LOG: dsd_event_log_write_notice(opts, text); break;
        case DSD_STAGED_TEXT_FRAME_LOG: dsd_frame_logf(opts, "%s", text); break;
        default: break;
    }
    staged_text_flush(opts, sink);
}

void
dsd_staged_text_activate(dsd_opts* opts) {
    if (!dsd_staged_text_is_staging()) {
        return;
    }
    if (opts == NULL) {
        dsd_staged_text_discard();
        return;
    }
    dsd_staged_text_leave_staging();
    for (const dsd_staged_text_record* rec = dsd_staged_text_records(); rec != NULL; rec = rec->next) {
        staged_text_write(opts, rec->sink, (const char*)(rec + 1), rec->len);
        if (rec->next == NULL || rec->next->sink != rec->sink) {
            staged_text_flush(opts, rec->sink);
        }
    }
    unsigned long total = 0;
    for (int i = 0; i < DSD_STAGED_TEXT_SINK_COUNT; i++) {
        const unsigned long dropped = dsd_staged_text_dropped((dsd_staged_text_sink)i);
        if (dropped > 0) {
            staged_text_write_marker(opts, (dsd_staged_text_sink)i, dropped);
            total += dropped;
        }
    }
    if (total > 0) {
        LOG_WARN("%lu log records were dropped before decoding started\n", total);
    }
    dsd_staged_text_discard();
}
