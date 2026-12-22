// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the frame-sync tests' write_symbol_capture_record() stub (frame_sync_dibit_stubs.c) was last given. */

#ifndef DSD_NEO_TESTS_FRAME_SYNC_DIBIT_STUBS_H
#define DSD_NEO_TESTS_FRAME_SYNC_DIBIT_STUBS_H

typedef struct {
    int calls;    /* records written since the test last cleared this */
    int dibit;    /* the last record's dibit */
    float symbol; /* and its amplitude */
} frame_sync_capture_stub_log;

extern frame_sync_capture_stub_log g_frame_sync_capture_stub;

#endif
