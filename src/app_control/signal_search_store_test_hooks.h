// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file Failure seams and stopping points of the Signal search store, defined only with DSD_NEO_TEST_HOOKS: an open or read error is the
 * only portable way to get one (Windows has no unreadable mode, and root reads everything). @p which is a
 * dsd_app_search_store_file. */
#ifndef DSD_NEO_APP_CONTROL_SIGNAL_SEARCH_STORE_TEST_HOOKS_H
#define DSD_NEO_APP_CONTROL_SIGNAL_SEARCH_STORE_TEST_HOOKS_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/** The next opens of @p which fail with @p err; 0 opens normally again. */
void dsd_app_signal_search_store_test_fail_open(int which, int err);
/** Reads of @p which fail once @p after bytes were read, with the stream's own error; -1 reads normally again. */
void dsd_app_signal_search_store_test_fail_read(int which, long after);
/** Checking kept name @p n ("….unreadable-<n>") cannot tell whether it exists; 0 checks normally again. */
void dsd_app_signal_search_store_test_fail_probe(int n);
/** The next record written stops after @p after bytes and its write fails, as on full storage; 0 for none. */
void dsd_app_signal_search_store_test_tear_append(long after);
/** What ages are judged against, in ms since the Unix epoch; 0 for the real clock. */
void dsd_app_signal_search_store_test_now(uint64_t ms);
/** The rows the load last took from the journal: those the limits chose. */
size_t dsd_app_signal_search_store_test_rows_read(void);
/** The most detections that waited for a write at once since the store was opened. */
size_t dsd_app_signal_search_store_test_pending_most(void);
/** The history's rows, and those that waited for a write, as the last write's requests counted as served. */
void dsd_app_signal_search_store_test_served(size_t* rows, size_t* pending);
/** The flushes that returned before what they waited for was served: none. */
int dsd_app_signal_search_store_test_flushes_unserved(void);
/** The limits in force when the store was last opened. */
void dsd_app_signal_search_store_test_start_limits(size_t* rows, int* days);
/** Whether every request the store accepted is served: what a flush made now would wait for. */
int dsd_app_signal_search_store_test_idle(void);
/** Writes no longer wait for the storage (1), for a case that makes hundreds; 0 waits again. */
void dsd_app_signal_search_store_test_no_sync(int on);
/** The folder the temp sweep lists for a store file at @p path, into @p out. */
void dsd_app_signal_search_store_test_folder_of(const char* path, char* out, size_t cap);
/** Called on the worker right after a file was renamed aside, with its path and its kept path; NULL for none. */
void dsd_app_signal_search_store_test_after_aside(void (*fn)(const char* path, const char* kept));

/** Points of dsd_app_signal_search_store_test_at(), each reached by the worker with no lock held unless said otherwise. */
enum {
    DSD_SEARCH_STORE_TEST_LOAD_INDEXED = 1, /**< the journal is read once and no row chosen yet */
    DSD_SEARCH_STORE_TEST_LOAD_READ,        /**< the rows are chosen and read, and not yet installed */
    DSD_SEARCH_STORE_TEST_LOAD_CLOSES,      /**< the load is over but for closing the journal */
    DSD_SEARCH_STORE_TEST_WRITE_TAKEN,      /**< a write's rows and limits are taken, no file touched */
    DSD_SEARCH_STORE_TEST_WRITE_DONE,       /**< the files are written, their results not yet recorded */
    DSD_SEARCH_STORE_TEST_WRITE_SETTLED, /**< their results are recorded and flushes served, nothing more taken yet */
    DSD_SEARCH_STORE_TEST_STOPPED,       /**< the worker takes nothing more and is about to end */
    DSD_SEARCH_STORE_TEST_CLOSING,       /**< a close's caller, no lock on the rows: the worker was told to stop */
    DSD_SEARCH_STORE_TEST_FLUSH_WAITS,   /**< a flush's caller, holding the store's lock: it waits next */
    DSD_SEARCH_STORE_TEST_POINTS
};

/** Called with each point as a thread reaches it; NULL for none. */
void dsd_app_signal_search_store_test_at(void (*fn)(int point));
#ifdef __cplusplus
}
#endif
#endif
