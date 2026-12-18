// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_CORE_FILE_STAGED_TEXT_INTERNAL_H_
#define DSD_NEO_SRC_CORE_FILE_STAGED_TEXT_INTERNAL_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/staged_text.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The queue (staged_text.c) and its activation (staged_text_activate.c) are separate objects: the sinks link only the
   queue, so a program that links one sink does not link the other two through it. */

/* One queued record; its bytes follow the header in the same allocation. */
typedef struct dsd_staged_text_record {
    struct dsd_staged_text_record* next;
    dsd_staged_text_sink sink;
    size_t len;
} dsd_staged_text_record;

/* For activation: the queue in order, the records each sink lost, and the switch to DIRECT (the queue stays until
   dsd_staged_text_discard()). */
const dsd_staged_text_record* dsd_staged_text_records(void);
unsigned long dsd_staged_text_dropped(dsd_staged_text_sink sink);
void dsd_staged_text_leave_staging(void);

/* Each sink's normal writer for one finished record: it opens the file lazily and handles a write error exactly as
   the sink's own logging call does. The retained streams' writers return 0 when the record was accepted (perhaps only
   into the stream's buffer), else -1; they leave the sink's write-failure report latched either way, which the caller
   clears: the sink's own logging call after an accepted write, the replay after a checked flush that worked. */
int dsd_p25_sm_log_write_record(dsd_opts* opts, const char* record, size_t len);
int dsd_frame_log_write_record(dsd_opts* opts, const char* record, size_t len);
void dsd_event_log_write_record(const dsd_opts* opts, const char* record, size_t len);

/* The buffering mode the retained text logs open with: _IOLBF (staged_text_test_support.h can change it). */
int dsd_text_log_buffer_mode(void);

/* Flush a retained stream, a failure counting as a write error (reported once, stream closed); a flush that worked
   clears the sink's write-failure report latch. No-op when closed. */
void dsd_p25_sm_log_flush_checked(dsd_opts* opts);
void dsd_frame_log_flush_checked(dsd_opts* opts);

/* One event-log line in the log's own notice format: the decode clock's stamp, then @p text. */
void dsd_event_log_write_notice(const dsd_opts* opts, const char* text);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_SRC_CORE_FILE_STAGED_TEXT_INTERNAL_H_ */
