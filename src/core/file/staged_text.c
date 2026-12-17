// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/staged_text.h>
#include <stdio.h>
#include <stdlib.h>
#include "staged_text_internal.h"
#include "staged_text_test_support.h"

/* Decoder thread only (see the header), so no lock. */
static struct {
    int staging;
    int overflowed;
    size_t bytes;
    dsd_staged_text_record* head;
    dsd_staged_text_record* tail;
    unsigned long dropped[DSD_STAGED_TEXT_SINK_COUNT];
} g_staged_text;

static dsd_staged_text_test_alloc_fn g_staged_text_alloc;

void
dsd_staged_text_test_set_alloc(dsd_staged_text_test_alloc_fn alloc) {
    g_staged_text_alloc = alloc;
}

/* The retained text logs' buffering: line buffered, unless a test asks for another mode. */
static int g_log_buffer_mode = -1;

void
dsd_staged_text_test_set_log_buffer_mode(int mode) {
    g_log_buffer_mode = mode;
}

int
dsd_text_log_buffer_mode(void) {
    return g_log_buffer_mode >= 0 ? g_log_buffer_mode : _IOLBF;
}

static int
staged_text_sink_valid(dsd_staged_text_sink sink) {
    return ((int)sink >= 0 && sink < DSD_STAGED_TEXT_SINK_COUNT) ? 1 : 0;
}

void
dsd_staged_text_discard(void) {
    dsd_staged_text_record* rec = g_staged_text.head;
    while (rec != NULL) {
        dsd_staged_text_record* next = rec->next;
        free(rec);
        rec = next;
    }
    DSD_MEMSET(&g_staged_text, 0, sizeof g_staged_text);
}

void
dsd_staged_text_begin(void) {
    dsd_staged_text_discard();
    g_staged_text.staging = 1;
}

int
dsd_staged_text_is_staging(void) {
    return g_staged_text.staging;
}

void
dsd_staged_text_note_lost(dsd_staged_text_sink sink) {
    if (!g_staged_text.staging || !staged_text_sink_valid(sink)) {
        return;
    }
    g_staged_text.overflowed = 1;
    g_staged_text.dropped[sink]++;
}

void
dsd_staged_text_append(dsd_staged_text_sink sink, const char* record, size_t len) {
    if (!g_staged_text.staging || !staged_text_sink_valid(sink) || record == NULL) {
        return;
    }
    /* Once one record is lost every later one is too, so the queue stays a prefix of what was logged. */
    if (g_staged_text.overflowed || len > DSD_STAGED_TEXT_LIMIT_BYTES - g_staged_text.bytes) {
        dsd_staged_text_note_lost(sink);
        return;
    }
    const size_t size = sizeof(dsd_staged_text_record) + len;
    dsd_staged_text_record* rec = g_staged_text_alloc != NULL ? g_staged_text_alloc(size) : malloc(size);
    if (rec == NULL) {
        dsd_staged_text_note_lost(sink);
        return;
    }
    rec->next = NULL;
    rec->sink = sink;
    rec->len = len;
    if (len > 0) {
        DSD_MEMCPY((char*)(rec + 1), record, len);
    }
    if (g_staged_text.tail != NULL) {
        g_staged_text.tail->next = rec;
    } else {
        g_staged_text.head = rec;
    }
    g_staged_text.tail = rec;
    g_staged_text.bytes += len;
}

const dsd_staged_text_record*
dsd_staged_text_records(void) {
    return g_staged_text.head;
}

unsigned long
dsd_staged_text_dropped(dsd_staged_text_sink sink) {
    return staged_text_sink_valid(sink) ? g_staged_text.dropped[sink] : 0UL;
}

void
dsd_staged_text_leave_staging(void) {
    g_staged_text.staging = 0;
}
