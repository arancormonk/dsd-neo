// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief One ordered queue that holds the text logs' records until a run's outputs open.
 *
 * The P25 SM log (`--p25-sm-log`), the event log (`-J`) and the frame log (`--frame-log`) write their first records
 * during a run's set-up, before the run knows it will decode. While staging, each sink formats a record exactly as it
 * would write it (timestamp, sanitising) and hands the finished bytes to this queue instead of opening its file.
 * Activation replays the queue in order through each sink's normal writer, which opens the file lazily as before;
 * discarding drops it, so a run that never starts creates and writes none of these files.
 *
 * DIRECT is the default: until dsd_staged_text_begin() is called, every sink writes through at once.
 *
 * The queue is process-wide and has no lock: begin, append, activate and discard run on the decoder thread only, the
 * thread that owns `dsd_opts` and writes these logs. A sink's path does not change while staging (commands drain only
 * after activation, and config applies before the run), so a record carries its sink and not its path.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_STAGED_TEXT_H_
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_STAGED_TEXT_H_

#include <dsd-neo/core/opts_fwd.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** The sink a staged record belongs to. */
typedef enum {
    DSD_STAGED_TEXT_P25_SM_LOG = 0,
    DSD_STAGED_TEXT_EVENT_LOG = 1,
    DSD_STAGED_TEXT_FRAME_LOG = 2,
    DSD_STAGED_TEXT_SINK_COUNT = 3,
} dsd_staged_text_sink;

/** The marker's wording, for a sink whose format has room for a sentence (an unsigned long count). */
#define DSD_STAGED_TEXT_DROPPED_FORMAT "%lu records were dropped before decoding started"

/**
 * Bytes of record text the queue keeps. The first record that does not fit latches overflow: it and every later
 * record of the staging period are dropped and counted per sink, so the queue holds a prefix of complete records.
 */
#define DSD_STAGED_TEXT_LIMIT_BYTES    ((size_t)256U * 1024U)

/** Start staging: drop any old queue and overflow state, then hold every record until activation or discard. */
void dsd_staged_text_begin(void);

/** 1 while staging, 0 in DIRECT mode. A sink checks this once per record. */
int dsd_staged_text_is_staging(void);

/**
 * Queue one complete record of @p sink (@p len bytes, its line ends included). Only meaningful while staging. A
 * record that does not fit, or whose copy cannot be allocated, latches overflow and is counted.
 */
void dsd_staged_text_append(dsd_staged_text_sink sink, const char* record, size_t len);

/** Count one record of @p sink that its sink could not render (out of memory) as dropped, and latch overflow. */
void dsd_staged_text_note_lost(dsd_staged_text_sink sink);

/**
 * Write the queue in order through each sink's normal writer, then one marker record per sink that dropped records
 * (in that sink's own format) and one warning, and return to DIRECT. A retained stream (frame log, SM log) is flushed
 * and checked before the next record goes to another sink and after the last one, so sinks that share one file keep
 * the queue's order on disk. The replay is not interrupted: a stop (the exit flag) raised while it runs lets every
 * record, marker and warning be written, and the caller ends the run after it. Does nothing unless staging.
 */
void dsd_staged_text_activate(dsd_opts* opts);

/** Drop the queue and its counters without writing anything, and return to DIRECT. */
void dsd_staged_text_discard(void);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_STAGED_TEXT_H_ */
