// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* How much detection history the Signal search store keeps, and what its worker does meanwhile (#1052): the row and age
   limits at the load and while running, when the journal is rewritten and when it is appended to, and what a load, a
   rewrite, a flush and a close owe each other. The cases that need the worker stopped part way hold it at a point of the
   store's DSD_NEO_TEST_HOOKS seam (gate_*); none waits on a time. */

#include <assert.h>
#include <dsd-neo/app_control/signal_search.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/signal_search.h>
#include <dsd-neo/runtime/signal_search_avoids.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "signal_search_store_test_hooks.h"
#include "test_support.h"

/* The clock the age cases run at (2026-11-07), and a day. */
#define NOW_MS UINT64_C(1794060202418)
#define DAY_MS UINT64_C(86400000)

static char g_root[DSD_TEST_PATH_MAX];

typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char journal[DSD_TEST_PATH_MAX]; // the path the store opens
    char v2[DSD_TEST_PATH_MAX];      // the journal it writes
    char kept[DSD_TEST_PATH_MAX];    // where an unreadable one is kept
} store_paths;

static void
suffixed(char* out, size_t cap, const char* path, const char* suffix) {
    const int n = DSD_SNPRINTF(out, cap, "%s%s", path, suffix);
    assert(n > 0 && (size_t)n < cap);
}

/* ---- The gate: where the worker is held, and what has been reached ---- */

static dsd_mutex_t g_gate_lock;
static dsd_cond_t g_gate_changed;
static int g_gate_hold;                               // the point that stops its thread, 0 for none
static int g_gate_seen[DSD_SEARCH_STORE_TEST_POINTS]; // arrivals at each point since gate_reset()
static int g_gate_let;                                // arrivals at the held point that may go on

static void
gate_point(int point) {
    dsd_mutex_lock(&g_gate_lock);
    const int arrival = ++g_gate_seen[point];
    dsd_cond_broadcast(&g_gate_changed);
    while (g_gate_hold == point && arrival > g_gate_let) {
        dsd_cond_wait(&g_gate_changed, &g_gate_lock);
    }
    dsd_mutex_unlock(&g_gate_lock);
}

/* From here on every arrival at @p point stops there. */
static void
gate_hold(int point) {
    dsd_mutex_lock(&g_gate_lock);
    dsd_cond_broadcast(&g_gate_changed); // a thread stopped at another point goes on
    DSD_MEMSET(g_gate_seen, 0, sizeof(g_gate_seen));
    g_gate_let = 0;
    g_gate_hold = point;
    dsd_mutex_unlock(&g_gate_lock);
    dsd_app_signal_search_store_test_at(gate_point);
}

static void
gate_wait(int point, int arrivals) {
    dsd_mutex_lock(&g_gate_lock);
    while (g_gate_seen[point] < arrivals) {
        dsd_cond_wait(&g_gate_changed, &g_gate_lock);
    }
    dsd_mutex_unlock(&g_gate_lock);
}

/* Lets the thread stopped at the held point go on; the next arrival stops again. */
static void
gate_step(void) {
    dsd_mutex_lock(&g_gate_lock);
    ++g_gate_let;
    dsd_cond_broadcast(&g_gate_changed);
    dsd_mutex_unlock(&g_gate_lock);
}

static void
gate_open(void) {
    dsd_mutex_lock(&g_gate_lock);
    g_gate_hold = 0;
    dsd_cond_broadcast(&g_gate_changed);
    dsd_mutex_unlock(&g_gate_lock);
}

static int
gate_seen(int point) {
    dsd_mutex_lock(&g_gate_lock);
    const int seen = g_gate_seen[point];
    dsd_mutex_unlock(&g_gate_lock);
    return seen;
}

/* A flush or a close on a thread of its own. */
typedef struct {
    dsd_thread_t thread;
    void (*call)(void);
} caller;

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    caller_run(void* arg) {
    ((caller*)arg)->call();
    DSD_THREAD_RETURN;
}

static void
call_start(caller* c, void (*call)(void)) {
    c->call = call;
    assert(dsd_thread_create(&c->thread, caller_run, c) == 0);
}

static void
call_join(const caller* c) {
    assert(dsd_thread_join(c->thread) == 0);
}

/* Publishes with @p publish_one and flushes, with the flush waiting before the write's result is recorded: it sees that
   attempt and asks for no other. */
static void
flush_first_attempt(void (*publish_one)(uint64_t id), uint64_t id) {
    caller flusher;
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_DONE);
    publish_one(id);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_DONE, 1);
    call_start(&flusher, dsd_app_signal_search_store_flush);
    gate_wait(DSD_SEARCH_STORE_TEST_FLUSH_WAITS, 1);
    gate_open();
    call_join(&flusher);
}

/* ---- Detections and journals ---- */

static dsd_signal_search_hit
hit_at(uint64_t id, uint64_t started_ms) {
    dsd_signal_search_hit h;
    DSD_MEMSET(&h, 0, sizeof(h));
    h.session_id = 23;
    h.hit_id = id;
    h.frequency_hz = 462550000U + (uint32_t)(id % 1000U) * 25000U;
    h.bandwidth_hz = 12500;
    h.started_ms = started_ms;
    return h;
}

static void
publish_hit(const dsd_signal_search_hit* hit) {
    dsd_signal_search_status s;
    DSD_MEMSET(&s, 0, sizeof(s));
    s.session_id = hit->session_id;
    s.revision = hit->hit_id;
    s.phase = DSD_SEARCH_LISTENING;
    s.hit = *hit;
    dsd_app_signal_search_publish(&s, &s.hit, NULL);
}

static void
publish(uint64_t id) {
    const dsd_signal_search_hit h = hit_at(id, 1000U * id);
    publish_hit(&h);
}

static void
publish_changed(uint64_t id, const char* protocol) {
    dsd_signal_search_hit h = hit_at(id, 1000U * id);
    DSD_SNPRINTF(h.protocol, sizeof(h.protocol), "%s", protocol);
    publish_hit(&h);
}

static void
publish_started(uint64_t id, uint64_t started_ms) {
    const dsd_signal_search_hit h = hit_at(id, started_ms);
    publish_hit(&h);
}

static void
limits(size_t rows, int days) {
    assert(dsd_app_signal_search_history_limits(rows, days) == 0);
}

static void
open_store(const store_paths* p) {
    assert(dsd_app_signal_search_store_open(p->journal) == 0);
}

static void
open_loaded(const store_paths* p) {
    open_store(p);
    dsd_app_signal_search_store_flush();
    assert(!dsd_app_signal_search_history_loading());
}

/* A folder of its own for one case, with the default limits and the real clock. */
static void
begin(store_paths* p, const char* leaf) {
    assert(dsd_test_path_join(p->dir, sizeof(p->dir), g_root, leaf) == 0);
    assert(dsd_mkdir(p->dir, 0700) == 0);
    assert(dsd_test_path_join(p->journal, sizeof(p->journal), p->dir, "history") == 0);
    suffixed(p->v2, sizeof(p->v2), p->journal, ".v2");
    suffixed(p->kept, sizeof(p->kept), p->v2, ".unreadable-1");
    limits(DSD_SEARCH_HISTORY_LIMIT, 0);
}

static void
end(const store_paths* p) {
    static const char* const files[] = {"history.v2", "history.v2.unreadable-1", "history.avoids.json", NULL};
    dsd_app_signal_search_store_test_at(NULL);
    dsd_app_signal_search_store_close();
    dsd_app_signal_search_store_test_now(0);
    assert(dsd_test_remove_temp_dir(p->dir, files) == 0);
}

static long
file_size(const char* path) {
    FILE* f = dsd_fopen_private(path, "rb");
    if (!f) {
        return -1;
    }
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) {
        size = ftell(f);
    }
    (void)fclose(f);
    return size;
}

/* One journal record, header included, as the store writes it: measured once. */
static long g_record;

/* The records in the journal; -1 when it does not end at a record. */
static long
records(const store_paths* p) {
    const long size = file_size(p->v2);
    return size >= 0 && size % g_record == 0 ? size / g_record : -1;
}

/* The stored detections are @p ids, newest first, @p n of them. */
static int
history_is(const uint64_t* ids, size_t n) {
    static dsd_signal_search_hit hits[32];
    assert(n < 32);
    if (dsd_app_signal_search_history_count() != n || dsd_app_signal_search_history_get(hits, 32) != n) {
        return 0;
    }
    for (size_t i = 0; i < n; ++i) {
        if (hits[i].hit_id != ids[i]) {
            return 0;
        }
    }
    return 1;
}

#define HISTORY_IS(...)                                                                                                \
    history_is((const uint64_t[]){__VA_ARGS__}, sizeof((const uint64_t[]){__VA_ARGS__}) / sizeof(uint64_t))

static const dsd_signal_search_hit*
history_row(size_t i) {
    static dsd_signal_search_hit hits[32];
    const size_t n = dsd_app_signal_search_history_get(hits, 32);
    assert(i < n);
    return &hits[i];
}

/* Closes and opens the store: the same detections come back, in the same order and with the same details, as the limits
   in force keep them. What is written is what is shown. */
static void
reopen_shows_the_same(const store_paths* p) {
    static dsd_signal_search_hit before[32], after[32];
    dsd_app_signal_search_store_flush();
    const size_t n = dsd_app_signal_search_history_get(before, 32);
    assert(n < 32 && n == dsd_app_signal_search_history_count());
    dsd_app_signal_search_store_close();
    open_loaded(p);
    assert(dsd_app_signal_search_history_count() == n && dsd_app_signal_search_history_get(after, 32) == n);
    for (size_t i = 0; i < n; ++i) {
        assert(before[i].hit_id == after[i].hit_id && strcmp(before[i].protocol, after[i].protocol) == 0);
    }
}

static int
write_owed(void) {
    int failed = -1;
    assert(dsd_app_signal_search_store_file_state(DSD_APP_SEARCH_STORE_HISTORY, NULL, &failed, NULL, 0) == 0);
    return failed;
}

static dsd_app_search_file_load
load_state(void) {
    dsd_app_search_file_load state = DSD_APP_SEARCH_FILE_OK;
    assert(dsd_app_signal_search_store_file_state(DSD_APP_SEARCH_STORE_HISTORY, &state, NULL, NULL, 0) == 0);
    return state;
}

/* A journal of detections 1 to @p n, saved and closed: one record each. */
static void
journal_of(const store_paths* p, uint64_t n) {
    open_loaded(p);
    for (uint64_t id = 1; id <= n; ++id) {
        publish(id);
        dsd_app_signal_search_store_flush();
    }
    dsd_app_signal_search_store_close();
    assert(records(p) == (long)n);
}

/* Appends @p count records to the journal by the store's own record of one detection: ids from @p first, each
   @p copies times, all started at @p started_ms. */
static void
append_records(const store_paths* p, uint64_t first, uint64_t count, int copies, uint64_t started_ms) {
    static unsigned char record[4096];
    assert(g_record > 0 && (size_t)g_record < sizeof(record));
    char sample[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(sample, sizeof(sample), g_root, "record") == 0);
    FILE* f = dsd_fopen_private(sample, "rb");
    assert(f && fread(record, 1, (size_t)g_record, f) == (size_t)g_record);
    (void)fclose(f);
    f = dsd_fopen_private(p->v2, "ab");
    assert(f);
    for (uint64_t id = first; id < first + count; ++id) {
        for (unsigned i = 0; i < 8; ++i) {
            record[12 + 8 + i] = (unsigned char)(id >> (8 * i));
            record[12 + 16 + i] = (unsigned char)(started_ms >> (8 * i));
        }
        uint32_t sum = 2166136261U;
        for (long i = 12; i < g_record; ++i) {
            sum = (sum ^ record[i]) * 16777619U;
        }
        for (unsigned i = 0; i < 4; ++i) {
            record[8 + i] = (unsigned char)(sum >> (8 * i));
        }
        for (int c = 0; c < copies; ++c) {
            assert(fwrite(record, 1, (size_t)g_record, f) == (size_t)g_record);
        }
    }
    assert(fclose(f) == 0);
}

/* The size of a record, and one kept for append_records(). */
static void
measure_record(void) {
    store_paths p;
    begin(&p, "measure");
    open_loaded(&p);
    publish(1);
    dsd_app_signal_search_store_flush();
    dsd_app_signal_search_store_close();
    g_record = file_size(p.v2);
    assert(g_record > 12);
    char sample[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(sample, sizeof(sample), g_root, "record") == 0);
    assert(rename(p.v2, sample) == 0);
    end(&p);
}

/* ---- The load ---- */

/* While the history loads, the store says so and holds only what was published since; a flush waits. A detection
   published meanwhile wins over its own record and stays live, the file's others are ended, and all of it is saved. */
static void
load_keeps_publications(void) {
    store_paths p;
    begin(&p, "loadpublish");
    journal_of(&p, 3);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    assert(dsd_app_signal_search_history_loading() && dsd_app_signal_search_history_count() == 0);
    const uint64_t revision = dsd_app_signal_search_history_revision();
    publish_changed(2, "DMR");
    publish(4);
    assert(HISTORY_IS(4, 2));
    caller flusher;
    call_start(&flusher, dsd_app_signal_search_store_flush);
    gate_wait(DSD_SEARCH_STORE_TEST_FLUSH_WAITS, 1);
    assert(gate_seen(DSD_SEARCH_STORE_TEST_WRITE_TAKEN) == 0);
    gate_open();
    call_join(&flusher);
    assert(!dsd_app_signal_search_history_loading() && dsd_app_signal_search_history_revision() > revision + 2);
    assert(HISTORY_IS(4, 2, 3, 1)); // a detection stands where it was last stored
    assert(!history_row(0)->ended && history_row(2)->ended && history_row(3)->ended);
    assert(!history_row(1)->ended && strcmp(history_row(1)->protocol, "DMR") == 0);
    assert(records(&p) == 5); // the two were appended, one of them a second record of detection 2
    reopen_shows_the_same(&p);
    end(&p);
}

/* Every publication made during the load is merged, not only those the limit then in force left on show: a limit raised
   before the install finds them, with a journal there or none. */
static void
load_merges_every_publication(void) {
    for (int journal = 0; journal < 2; ++journal) {
        store_paths p;
        begin(&p, journal ? "loadmerge" : "loadmergenew");
        if (journal) {
            journal_of(&p, 1);
        }
        limits(1, 0);
        gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
        open_store(&p);
        gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
        publish_changed(1, "DMR");
        publish(2);
        assert(HISTORY_IS(2));
        limits(2, 0);
        gate_open();
        dsd_app_signal_search_store_flush();
        assert(HISTORY_IS(2, 1) && strcmp(history_row(1)->protocol, "DMR") == 0 && !history_row(1)->ended);
        reopen_shows_the_same(&p);
        end(&p);
    }
}

/* What is published during a load is bounded at the most any limit keeps. */
static void
load_bounds_publications(void) {
    store_paths p;
    begin(&p, "loadbound");
    append_records(&p, 1, 1, 1, 1000);
    limits(DSD_SEARCH_HISTORY_MAX, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    for (uint64_t id = 2; id <= DSD_SEARCH_HISTORY_MAX + 6U; ++id) {
        publish(id);
    }
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(dsd_app_signal_search_history_count() == DSD_SEARCH_HISTORY_MAX);
    assert(dsd_app_signal_search_store_test_pending_most() == DSD_SEARCH_HISTORY_MAX);
    end(&p);
}

/* The same whichever comes last: a detection the count alone would have passed over is there when a later record shows
   that another one has expired. */
static void
load_finds_the_row_an_expired_one_leaves(void) {
    store_paths p;
    begin(&p, "loadlate");
    dsd_app_signal_search_store_test_now(NOW_MS);
    append_records(&p, 1, DSD_SEARCH_HISTORY_MAX + 1U, 1, NOW_MS - DAY_MS);
    append_records(&p, 2, 1, 1, NOW_MS - 8 * DAY_MS);
    limits(DSD_SEARCH_HISTORY_MAX, 7);
    open_loaded(&p);
    assert(dsd_app_signal_search_history_count() == DSD_SEARCH_HISTORY_MAX);
    end(&p);
}

/* A load judges every age by one reading of the clock. */
static void
load_reads_the_clock_once(void) {
    store_paths p;
    begin(&p, "loadclock");
    dsd_app_signal_search_store_test_now(NOW_MS);
    append_records(&p, 1, DSD_SEARCH_HISTORY_MAX, 1, NOW_MS - DAY_MS);
    append_records(&p, DSD_SEARCH_HISTORY_MAX + 1U, 1, 1, NOW_MS - 7 * DAY_MS);
    limits(DSD_SEARCH_HISTORY_MAX, 7);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    dsd_app_signal_search_store_test_now(NOW_MS + 1);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(dsd_app_signal_search_history_count() == DSD_SEARCH_HISTORY_MAX);
    end(&p);
}

/* A record that has changed by the time its row is read is a damaged one: the others load, and the file is kept aside. */
static void
load_checks_a_row_again(void) {
    store_paths p;
    begin(&p, "loadchanged");
    journal_of(&p, 3);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_INDEXED);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_INDEXED, 1);
    FILE* f = dsd_fopen_private(p.v2, "r+b");
    assert(f && fseek(f, g_record + 100, SEEK_SET) == 0 && fputc('#', f) == '#' && fclose(f) == 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(load_state() == DSD_APP_SEARCH_FILE_UNREADABLE && HISTORY_IS(3, 1));
    publish(4);
    dsd_app_signal_search_store_flush();
    assert(load_state() == DSD_APP_SEARCH_FILE_KEPT && records(&p) == 3 && file_size(p.kept) == 3 * g_record);
    reopen_shows_the_same(&p);
    end(&p);
}

/* An expired record that replaces an earlier one takes its place away at once, so it does not push an eligible
   detection out of the bounded read. */
static void
load_drops_an_expired_replacement(void) {
    store_paths p;
    begin(&p, "loadreplaced");
    dsd_app_signal_search_store_test_now(NOW_MS);
    append_records(&p, 1, DSD_SEARCH_HISTORY_MAX, 1, NOW_MS - DAY_MS);
    append_records(&p, 2, 1, 1, NOW_MS - 8 * DAY_MS);
    append_records(&p, DSD_SEARCH_HISTORY_MAX + 1U, 1, 1, NOW_MS - DAY_MS);
    limits(DSD_SEARCH_HISTORY_MAX, 7);
    open_loaded(&p);
    assert(dsd_app_signal_search_history_count() == DSD_SEARCH_HISTORY_MAX);
    dsd_signal_search_hit* rows = calloc(DSD_SEARCH_HISTORY_MAX, sizeof(*rows));
    assert(rows && dsd_app_signal_search_history_get(rows, DSD_SEARCH_HISTORY_MAX) == DSD_SEARCH_HISTORY_MAX);
    assert(rows[DSD_SEARCH_HISTORY_MAX - 1].hit_id == 1 && rows[DSD_SEARCH_HISTORY_MAX - 2].hit_id == 3);
    free(rows);
    end(&p);
}

/* A chosen row that does not read again is no reason to write: the file stays as it is until something is saved, and is
   kept aside then. */
static void
load_that_misses_a_row_writes_nothing(void) {
    store_paths p;
    begin(&p, "loadmissed");
    journal_of(&p, 5);
    limits(2, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_INDEXED);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_INDEXED, 1);
    FILE* f = dsd_fopen_private(p.v2, "r+b");
    assert(f && fseek(f, 3 * g_record + 100, SEEK_SET) == 0 && fputc('#', f) == '#' && fclose(f) == 0);
    gate_open();
    dsd_app_signal_search_store_flush(); // the load
    dsd_app_signal_search_store_flush(); // and anything it asked for
    assert(HISTORY_IS(5) && load_state() == DSD_APP_SEARCH_FILE_UNREADABLE);
    assert(records(&p) == 5 && file_size(p.kept) == -1);
    publish(6);
    dsd_app_signal_search_store_flush();
    assert(file_size(p.kept) == 5 * g_record && records(&p) == 2 && HISTORY_IS(6, 5));
    end(&p);
}

/* The load is reported done once its file is closed: whoever waited may remove it, which Windows refuses for an open
   one. */
static void
load_is_done_when_its_file_is_closed(void) {
    store_paths p;
    begin(&p, "loadcloses");
    journal_of(&p, 2);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_CLOSES);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_CLOSES, 1);
    assert(!dsd_app_signal_search_store_test_idle());
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(dsd_app_signal_search_store_test_idle() && HISTORY_IS(2, 1));
    end(&p);
}

/* What is published during a load is bounded by its count alone: an age limit that may be another by the end of the load
   drops nothing before. */
static void
load_bounds_publications_whatever_their_age(void) {
    store_paths p;
    begin(&p, "loadboundage");
    dsd_app_signal_search_store_test_now(NOW_MS);
    limits(DSD_SEARCH_HISTORY_MAX, 7);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    for (uint64_t id = 1; id <= DSD_SEARCH_HISTORY_MAX; ++id) {
        publish_started(id, NOW_MS - 6 * DAY_MS);
    }
    dsd_app_signal_search_store_test_now(NOW_MS + 2 * DAY_MS);
    publish_started(DSD_SEARCH_HISTORY_MAX + 1U, NOW_MS + 2 * DAY_MS);
    limits(DSD_SEARCH_HISTORY_MAX, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(dsd_app_signal_search_history_count() == DSD_SEARCH_HISTORY_MAX);
    end(&p);
}

/* A close during the load finishes it and saves what was published. */
static void
close_waits_for_load(void) {
    store_paths p;
    begin(&p, "loadclose");
    journal_of(&p, 2);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    publish(3);
    caller closer;
    call_start(&closer, dsd_app_signal_search_store_close);
    gate_wait(DSD_SEARCH_STORE_TEST_CLOSING, 2); // the open stopped the store too, before it started this worker
    gate_open();
    call_join(&closer);
    assert(records(&p) == 3);
    open_loaded(&p);
    assert(HISTORY_IS(3, 2, 1));
    end(&p);
}

/* The row limit is the one in force when the history is installed, whichever way it moved during the load. */
static void
load_takes_current_rows(void) {
    store_paths p;
    begin(&p, "loadrows");
    journal_of(&p, 6);
    limits(2, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    limits(5, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(6, 5, 4, 3, 2));
    dsd_app_signal_search_store_close();
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    limits(3, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(6, 5, 4));
    assert(gate_seen(DSD_SEARCH_STORE_TEST_LOAD_READ) == 2); // the rows were chosen again
    assert(dsd_app_signal_search_store_test_rows_read() == 3);
    // Opening alone writes nothing, and neither does the next detection's append.
    assert(records(&p) == 6);
    publish(7);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(7, 6, 5) && records(&p) == 7);
    end(&p);
}

/* An age limit changed during the load is applied by reading again: what the first read passed over is not lost. */
static void
load_restarts_on_age(void) {
    store_paths p;
    begin(&p, "loadage");
    dsd_app_signal_search_store_test_now(NOW_MS);
    append_records(&p, 1, 2, 1, NOW_MS - 8 * DAY_MS);
    append_records(&p, 3, 2, 1, NOW_MS - DAY_MS);
    limits(1000, 7);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    limits(1000, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(gate_seen(DSD_SEARCH_STORE_TEST_LOAD_READ) == 2);
    assert(HISTORY_IS(4, 3, 2, 1));
    dsd_app_signal_search_store_close();
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    limits(1000, 7);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(4, 3));
    end(&p);
}

/* The age limit goes first, then the newest rows: detections the limits keep are not pushed out by expired ones that
   follow them in the file. Whatever the file holds, no more rows are kept than the largest limit. */
static void
load_ages_before_it_counts(void) {
    store_paths p;
    begin(&p, "loadmany");
    dsd_app_signal_search_store_test_now(NOW_MS);
    append_records(&p, 1, 5, 1, NOW_MS - DAY_MS);
    append_records(&p, 6, DSD_SEARCH_HISTORY_MAX, 1, NOW_MS - 30 * DAY_MS);
    limits(DSD_SEARCH_HISTORY_MAX, 7);
    open_loaded(&p);
    assert(HISTORY_IS(5, 4, 3, 2, 1));
    dsd_app_signal_search_store_close();
    limits(DSD_SEARCH_HISTORY_MAX, 0);
    open_loaded(&p);
    assert(dsd_app_signal_search_history_count() == DSD_SEARCH_HISTORY_MAX);
    assert(history_row(0)->hit_id == DSD_SEARCH_HISTORY_MAX + 5U);
    // Only what a limit chooses is ever read into memory.
    assert(dsd_app_signal_search_store_test_rows_read() == DSD_SEARCH_HISTORY_MAX);
    limits(3, 0);
    dsd_app_signal_search_store_close();
    open_loaded(&p);
    assert(dsd_app_signal_search_history_count() == 3 && dsd_app_signal_search_store_test_rows_read() == 3);
    dsd_app_signal_search_store_close();
    limits(DSD_SEARCH_HISTORY_MAX, 0);
    open_loaded(&p);
    // A full history of the largest size is appended to, one record a detection.
    const long before = records(&p);
    for (uint64_t i = 1; i <= 3; ++i) {
        publish(DSD_SEARCH_HISTORY_MAX + 5U + i);
        dsd_app_signal_search_store_flush();
        assert(records(&p) == before + (long)i);
        assert(dsd_app_signal_search_history_count() == DSD_SEARCH_HISTORY_MAX);
    }
    end(&p);
}

/* What is shown is always the newest detections by when each was last stored, and what is written gives the same: checked
   against a plain list over many publications, a detection the limit had dropped coming back included. */
static void
order_is_when_last_stored(void) {
    store_paths p;
    begin(&p, "order");
    limits(5, 0);
    open_loaded(&p);
    uint64_t want[5];
    size_t n = 0;
    uint32_t pick = 7;
    for (int step = 0; step < 400; ++step) {
        pick = pick * 1103515245U + 12345U;
        const uint64_t id = 1U + (pick >> 16) % 12U;
        char protocol[16];
        DSD_SNPRINTF(protocol, sizeof(protocol), "step %d", step);
        publish_changed(id, protocol);
        const uint64_t revision = dsd_app_signal_search_history_revision();
        publish_changed(id, protocol); // the same content again changes nothing
        assert(dsd_app_signal_search_history_revision() == revision);
        size_t at = 0;
        while (at < n && want[at] != id) {
            ++at;
        }
        if (at == n && n < 5) {
            ++n;
        }
        for (size_t k = at < n ? at : n - 1; k > 0; --k) {
            want[k] = want[k - 1];
        }
        want[0] = id;
        assert(history_is(want, n) && strcmp(history_row(0)->protocol, protocol) == 0);
        if (step % 50 == 49) {
            reopen_shows_the_same(&p);
        }
    }
    end(&p);
}

/* The age limit goes first at every publication too: a full history gives up its expired detection, not a valid one
   that stands before it. */
static void
publishing_ages_before_it_counts(void) {
    store_paths p;
    begin(&p, "publishage");
    dsd_app_signal_search_store_test_now(NOW_MS);
    limits(3, 7);
    open_loaded(&p);
    publish_started(1, 0);
    publish_started(2, NOW_MS - 6 * DAY_MS);
    publish_started(3, NOW_MS);
    dsd_app_signal_search_store_flush();
    dsd_app_signal_search_store_test_now(NOW_MS + 2 * DAY_MS);
    publish_started(4, NOW_MS + 2 * DAY_MS);
    assert(HISTORY_IS(4, 3, 1));
    reopen_shows_the_same(&p);
    end(&p);
}

/* ---- When the journal is rewritten ---- */

/* A clean open rewrites nothing, and neither does the run's first detection: its record goes after the others, a
   repeated one included. */
static void
first_write_appends(void) {
    store_paths p;
    begin(&p, "firstwrite");
    journal_of(&p, 2);
    append_records(&p, 2, 1, 2, 2000);
    assert(records(&p) == 4);
    open_loaded(&p);
    assert(HISTORY_IS(2, 1) && records(&p) == 4);
    publish(3);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(3, 2, 1) && records(&p) == 5);
    end(&p);
}

/* The journal is rewritten once it holds more than 3,000 records over the rows kept, or more than twice the rows. */
static void
rewrite_threshold(void) {
    static const struct {
        size_t rows;
        uint64_t spare;
    } cases[] = {{1000, 3000}, {5000, 5000}};

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        store_paths p;
        begin(&p, i == 0 ? "threshold1000" : "threshold5000");
        const uint64_t rows = cases[i].rows;
        limits(cases[i].rows, 0);
        append_records(&p, 1, 1, (int)cases[i].spare, 1000); // every spare record but one is a repeat
        append_records(&p, 2, rows - 1, 1, 1000);
        const long full = (long)(rows + cases[i].spare);
        assert(records(&p) == full - 1);
        open_loaded(&p);
        assert(dsd_app_signal_search_history_count() == rows);
        publish(rows + 1);
        dsd_app_signal_search_store_flush();
        assert(records(&p) == full);
        publish(rows + 2);
        dsd_app_signal_search_store_flush();
        assert(records(&p) == (long)rows);
        publish(rows + 3);
        dsd_app_signal_search_store_flush();
        assert(records(&p) == (long)rows + 1 && dsd_app_signal_search_history_count() == rows);
        end(&p);
    }
}

/* A journal that is gone by the next write is written whole, not begun again with that write's detections only. */
static void
missing_journal_is_rewritten(void) {
    store_paths p;
    begin(&p, "gone");
    journal_of(&p, 3);
    open_loaded(&p);
    assert(remove(p.v2) == 0);
    publish(4);
    dsd_app_signal_search_store_flush();
    assert(!write_owed() && records(&p) == 4 && HISTORY_IS(4, 3, 2, 1));
    reopen_shows_the_same(&p);
    // Again once it was written: the store appends to it from then on, and finds it gone the same way.
    publish(5);
    dsd_app_signal_search_store_flush();
    assert(records(&p) == 5 && remove(p.v2) == 0);
    publish(6);
    dsd_app_signal_search_store_flush();
    assert(!write_owed() && records(&p) == 6);
    reopen_shows_the_same(&p);
    end(&p);
}

/* While a write is held up, no more detections wait for the next one than the history keeps: one that leaves the history
   is no longer waited for, and never reaches the file. */
static void
waiting_detections_are_bounded(void) {
    store_paths p;
    begin(&p, "bounded");
    limits(3, 0);
    journal_of(&p, 3);
    open_loaded(&p);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(4);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    for (uint64_t id = 5; id <= 7; ++id) {
        publish(id);
    }
    gate_step(); // three wait: appended
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 2);
    assert(records(&p) == 4);
    for (uint64_t id = 8; id <= 40; ++id) {
        publish(id);
    }
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(40, 39, 38) && records(&p) == 4 + 3 + 3);
    assert(dsd_app_signal_search_store_test_pending_most() == 3);
    reopen_shows_the_same(&p);
    end(&p);
}

/* Many more detections than the limit are published while a rewrite cuts rows to it: the newest stay, and only those are
   written after it. */
static void
many_publications_during_a_cut(void) {
    store_paths p;
    begin(&p, "cutmany");
    limits(5, 0);
    journal_of(&p, 5);
    open_loaded(&p);
    limits(3, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(6);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    for (uint64_t id = 7; id <= 20; ++id) {
        publish(id);
    }
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(20, 19, 18) && records(&p) == 3 + 3);
    reopen_shows_the_same(&p);
    end(&p);
}

/* The journal is appended to only while it is the one the store knows: emptied, cut short or grown by someone else, it is
   written whole. */
static void
changed_journal_is_rewritten(void) {
    for (int change = 0; change < 3; ++change) {
        static const char* const leaf[] = {"emptied", "shortened", "grown"};
        store_paths p;
        begin(&p, leaf[change]);
        journal_of(&p, 3);
        open_loaded(&p);
        if (change == 2) {
            append_records(&p, 9, 1, 1, 1000);
        } else {
            static unsigned char bytes[4096];
            const size_t keep = change == 0 ? 0 : (size_t)g_record;
            FILE* f = dsd_fopen_private(p.v2, "rb");
            assert(f && fread(bytes, 1, keep, f) == keep && fclose(f) == 0);
            f = dsd_fopen_private(p.v2, "wb");
            assert(f && fwrite(bytes, 1, keep, f) == keep && fclose(f) == 0);
        }
        publish(4);
        dsd_app_signal_search_store_flush();
        assert(!write_owed() && records(&p) == 4 && HISTORY_IS(4, 3, 2, 1));
        reopen_shows_the_same(&p);
        end(&p);
    }
}

/* A write that fails part way leaves a cut record in the journal; what follows it would never load. So the next write
   replaces the journal, with every detection, those queued since included. */
static void
torn_append_is_replaced(void) {
    store_paths p;
    begin(&p, "torn");
    journal_of(&p, 3);
    open_loaded(&p);
    dsd_app_signal_search_store_test_tear_append(100);
    flush_first_attempt(publish, 4);
    assert(write_owed() && file_size(p.v2) == 3 * g_record + 100);
    assert(HISTORY_IS(4, 3, 2, 1));
    publish(5);
    dsd_app_signal_search_store_flush();
    assert(!write_owed() && records(&p) == 5);
    // Settled: the next one is appended.
    publish_changed(5, "DMR");
    dsd_app_signal_search_store_flush();
    assert(records(&p) == 6);
    reopen_shows_the_same(&p);
    assert(load_state() == DSD_APP_SEARCH_FILE_OK && HISTORY_IS(5, 4, 3, 2, 1));
    end(&p);
}

/* An append that failed without leaving a trace in the file: its detections are in the next write all the same. */
static void
failed_append_loses_nothing(void) {
    store_paths p;
    begin(&p, "noappend");
    journal_of(&p, 3);
    open_loaded(&p);
    char away[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(away, sizeof(away), g_root, "noappend-away") == 0);
    assert(rename(p.v2, away) == 0 && dsd_mkdir(p.v2, 0700) == 0);
    flush_first_attempt(publish, 4);
    assert(write_owed());
    assert(dsd_test_rmdir(p.v2) == 0 && rename(away, p.v2) == 0);
    dsd_app_signal_search_store_flush();
    assert(!write_owed() && records(&p) == 4);
    reopen_shows_the_same(&p);
    end(&p);
}

/* ---- Limits changed while the store runs ---- */

/* A lowered limit waits for the next write, which replaces the journal: until that has worked, every row is still
   shown and stored. A raised one applies at once. */
static void
lowering_waits_for_the_rewrite(void) {
    store_paths p;
    begin(&p, "lower");
    limits(8, 0);
    journal_of(&p, 8);
    open_loaded(&p);
    const uint64_t revision = dsd_app_signal_search_history_revision();
    limits(3, 0);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(8, 7, 6, 5, 4, 3, 2, 1) && records(&p) == 8);
    assert(dsd_app_signal_search_history_revision() == revision);
    // The rewrite fails: nothing is dropped, and the write and the trim stay owed.
    dsd_app_signal_search_store_test_tear_append(100);
    flush_first_attempt(publish, 9);
    assert(write_owed() && records(&p) == 8);
    assert(HISTORY_IS(9, 8, 7, 6, 5, 4, 3, 2)); // still the eight newest: the old limit
    dsd_app_signal_search_store_flush();
    assert(!write_owed() && records(&p) == 3 && HISTORY_IS(9, 8, 7));
    // Once settled, new detections are appended and the limit holds.
    publish(10);
    dsd_app_signal_search_store_flush();
    assert(records(&p) == 4 && HISTORY_IS(10, 9, 8));
    // A raised one needs no save to be in force.
    limits(5, 0);
    publish(11);
    publish(12);
    dsd_app_signal_search_store_flush();
    assert(records(&p) == 6 && HISTORY_IS(12, 11, 10, 9, 8));
    // Raised and lowered again with no save between: the lowered one is all that counts, and its save is a rewrite.
    limits(20, 0);
    limits(6, 0);
    publish(13);
    dsd_app_signal_search_store_flush();
    assert(records(&p) == 6 && HISTORY_IS(13, 12, 11, 10, 9, 8));
    publish(14);
    dsd_app_signal_search_store_flush();
    assert(records(&p) == 7 && HISTORY_IS(14, 13, 12, 11, 10, 9));
    reopen_shows_the_same(&p);
    end(&p);
}

/* A rewrite that worked settles its limit, however much was published meanwhile: raising the limit after the next one
   failed finds nothing more. */
static void
cut_settles_under_many_publications(void) {
    store_paths p;
    begin(&p, "settlemany");
    limits(5, 0);
    journal_of(&p, 5);
    open_loaded(&p);
    limits(3, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_DONE);
    publish(6);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_DONE, 1);
    for (uint64_t id = 7; id <= 12; ++id) {
        publish(id);
    }
    dsd_app_signal_search_store_test_tear_append(100);
    gate_step();
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_DONE, 2);
    assert(HISTORY_IS(12, 11, 10));
    limits(5, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(12, 11, 10));
    reopen_shows_the_same(&p);
    end(&p);
}

/* An update that comes for a detection while a rewrite drops it for its age is dropped with it: the file does not get it
   back. */
static void
update_of_a_detection_being_aged_out(void) {
    store_paths p;
    begin(&p, "agedupdate");
    dsd_app_signal_search_store_test_now(NOW_MS);
    open_loaded(&p);
    publish_started(1, NOW_MS - 8 * DAY_MS);
    dsd_app_signal_search_store_flush();
    limits(1000, 7);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish_started(2, NOW_MS);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    dsd_signal_search_hit ended = hit_at(1, NOW_MS - 8 * DAY_MS);
    ended.ended = 1;
    publish_hit(&ended);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(2) && records(&p) == 1);
    reopen_shows_the_same(&p);
    end(&p);
}

/* A limit changed while a save is under way, either way, is not that save's: it is in force once the next one worked. */
static void
limits_changed_during_a_save_wait(void) {
    store_paths p;
    begin(&p, "duringsave");
    journal_of(&p, 5);
    open_loaded(&p);
    limits(3, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(6);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    limits(1000, 0);
    publish(7);
    publish_changed(6, "DMR");
    assert(HISTORY_IS(6, 7, 5, 4, 3, 2, 1));
    gate_step();
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 2);
    assert(HISTORY_IS(6, 7, 5)); // cut to three, with what came meanwhile
    gate_open();
    dsd_app_signal_search_store_flush();
    publish(8);
    dsd_app_signal_search_store_flush();
    publish(9);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(9, 8, 6, 7, 5)); // and from the next save on, a thousand
    // During an append too: what comes meanwhile goes by the limits in force.
    limits(3, 0);
    publish(10);
    dsd_app_signal_search_store_flush();
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(11);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    limits(1000, 0);
    publish(12);
    assert(HISTORY_IS(12, 11, 10));
    gate_open();
    dsd_app_signal_search_store_flush();
    publish(13);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(13, 12, 11, 10));
    end(&p);
}

/* A limit raised while a save is under way is in force once a later save worked, not once one was tried. */
static void
raise_waits_for_a_save_that_worked(void) {
    store_paths p;
    begin(&p, "raisefails");
    limits(1, 0);
    open_loaded(&p);
    publish(1);
    dsd_app_signal_search_store_flush();
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(2);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    limits(5, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    dsd_app_signal_search_store_test_tear_append(100);
    flush_first_attempt(publish, 3);
    assert(write_owed());
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(4);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    assert(HISTORY_IS(4));
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(!write_owed() && HISTORY_IS(4));
    publish(5);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(5, 4));
    reopen_shows_the_same(&p);
    end(&p);
}

/* An append that finds its journal gone writes it whole by the limits it began with; one asked for meanwhile waits. */
static void
recovery_keeps_the_limits_of_its_save(void) {
    store_paths p;
    begin(&p, "recovery");
    journal_of(&p, 3);
    open_loaded(&p);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(4);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    assert(remove(p.v2) == 0);
    limits(1, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(4, 3, 2, 1) && records(&p) == 4);
    publish(5);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(5) && records(&p) == 1);
    reopen_shows_the_same(&p);
    end(&p);
}

/* That recovery judges ages by the reading of the clock its save began with, as the trim after it does. */
static void
recovery_keeps_the_clock_of_its_save(void) {
    store_paths p;
    begin(&p, "recoveryclock");
    dsd_app_signal_search_store_test_now(NOW_MS);
    append_records(&p, 1, 1, 1, NOW_MS - 7 * DAY_MS);
    limits(1000, 7);
    open_loaded(&p);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish_started(2, NOW_MS);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    assert(remove(p.v2) == 0);
    dsd_app_signal_search_store_test_now(NOW_MS + 1);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(2, 1) && records(&p) == 2);
    end(&p);
}

/* A save by new limits keeps what those keep, also a detection the limits before them have just let go. */
static void
save_goes_by_its_own_limits(void) {
    store_paths p;
    begin(&p, "ownlimits");
    dsd_app_signal_search_store_test_now(NOW_MS);
    limits(5000, 7);
    open_loaded(&p);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_SETTLED);
    publish_started(1, NOW_MS - 7 * DAY_MS);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_SETTLED, 1);
    limits(1000, 30);
    publish_started(2, NOW_MS);
    dsd_app_signal_search_store_test_now(NOW_MS + 1);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(2, 1) && records(&p) == 2);
    reopen_shows_the_same(&p);
    end(&p);
}

/* What is asked for during that recovery still gets a save, by the limits asked for by then. */
static void
recovery_leaves_later_requests_their_save(void) {
    for (int raise = 0; raise < 2; ++raise) {
        store_paths p;
        begin(&p, "recoverylater");
        limits(3, 0);
        journal_of(&p, 3);
        open_loaded(&p);
        gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
        publish(4);
        gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
        assert(remove(p.v2) == 0);
        limits(raise ? 5 : 2, 0);
        publish(5);
        gate_open();
        dsd_app_signal_search_store_flush();
        if (raise) {
            publish(6);
            assert(HISTORY_IS(6, 5, 4, 3));
        } else {
            assert(HISTORY_IS(5, 4) && records(&p) == 2);
        }
        end(&p);
    }
}

/* A detection that got too old while it waited is not written, by an append either. */
static void
append_leaves_out_what_expired(void) {
    store_paths p;
    begin(&p, "appendage");
    dsd_app_signal_search_store_test_now(NOW_MS);
    limits(1000, 7);
    open_loaded(&p);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_SETTLED);
    publish_started(1, NOW_MS);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_SETTLED, 1);
    publish_started(2, NOW_MS - 7 * DAY_MS);
    publish_started(3, NOW_MS);
    dsd_app_signal_search_store_test_now(NOW_MS + 1);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(3, 1) && records(&p) == 2);
    end(&p);
}

/* The file is rewritten for what it holds beyond the rows kept, not beyond the rows allowed. */
static void
rewrite_threshold_counts_the_rows_kept(void) {
    store_paths p;
    begin(&p, "thresholdfew");
    limits(5000, 0);
    append_records(&p, 1, 1, 3001, 1000);
    open_loaded(&p);
    assert(HISTORY_IS(1) && records(&p) == 3001);
    publish_changed(1, "DMR");
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(1) && records(&p) == 1);
    end(&p);
}

/* The permanent avoids are there when the open returns, for the store and for a search, however long the history loads. */
static void
avoids_do_not_wait_for_the_history(void) {
    store_paths p;
    begin(&p, "avoidsfirst");
    char path[DSD_TEST_PATH_MAX];
    assert(dsd_test_path_join(path, sizeof(path), p.dir, "history.avoids.json") == 0);
    FILE* f = dsd_fopen_private(path, "wb");
    assert(f && fputs("[462700000]\n", f) >= 0);
    assert(fclose(f) == 0);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    uint32_t avoids[2] = {0, 0};
    uint64_t revision = 0;
    assert(dsd_app_signal_search_avoids_get(avoids, 2) == 1 && avoids[0] == 462700000U);
    avoids[0] = 0;
    assert(dsd_signal_search_avoids_permanent_snapshot(avoids, 2, &revision) == 1 && avoids[0] == 462700000U);
    gate_open();
    end(&p);
}

/* Every search numbers its detections from 1: the session and the number name one. */
static void
one_number_in_two_sessions(void) {
    store_paths p;
    begin(&p, "sessions");
    open_loaded(&p);
    dsd_signal_search_hit first = hit_at(1, 1000), second = hit_at(1, 2000);
    second.session_id = first.session_id + 1U;
    publish_hit(&first);
    publish_hit(&second);
    DSD_SNPRINTF(first.protocol, sizeof(first.protocol), "%s", "DMR");
    publish_hit(&first);
    for (int reopened = 0; reopened < 2; ++reopened) {
        assert(HISTORY_IS(1, 1));
        assert(history_row(0)->session_id == first.session_id && strcmp(history_row(0)->protocol, "DMR") == 0);
        assert(history_row(1)->session_id == second.session_id && history_row(1)->protocol[0] == '\0');
        dsd_app_signal_search_store_close();
        open_loaded(&p);
    }
    end(&p);
}

/* A limit that applies at once is seen at once: while the history loads, where the load still chooses from everything
   published, and in a closed store. */
static void
immediate_limits_show_at_once(void) {
    store_paths p;
    begin(&p, "atonce");
    limits(4, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_LOAD_READ);
    open_store(&p);
    gate_wait(DSD_SEARCH_STORE_TEST_LOAD_READ, 1);
    for (uint64_t id = 1; id <= 3; ++id) {
        publish(id);
    }
    const uint64_t revision = dsd_app_signal_search_history_revision();
    limits(1, 0);
    assert(HISTORY_IS(3) && dsd_app_signal_search_history_revision() > revision);
    limits(4, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(3, 2, 1) && records(&p) == 3);
    dsd_app_signal_search_store_close();
    limits(2, 0);
    assert(HISTORY_IS(3, 2));
    end(&p);
}

/* A limit lowered while a rewrite runs is not that rewrite's: it stays owed until the next one. */
static void
lower_during_a_rewrite(void) {
    store_paths p;
    begin(&p, "loweragain");
    journal_of(&p, 8);
    open_loaded(&p);
    limits(6, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(9);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    limits(2, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(9, 8, 7, 6, 5, 4) && records(&p) == 6);
    publish(10);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(10, 9) && records(&p) == 2);
    reopen_shows_the_same(&p);
    end(&p);
}

/* The next file renamed aside finds a folder at its old name, so its replacement fails. */
static void
block_after_aside(const char* path, const char* kept) {
    (void)kept;
    assert(dsd_mkdir(path, 0700) == 0);
}

/* A damaged journal's first write, with a detection queued and the limit lowered while it runs, fails after the file was
   kept aside. Every detection stays; the retry writes them under the lowered limit, and the kept file is kept once. */
static void
failure_after_keep_aside(void) {
    store_paths p;
    begin(&p, "aside");
    journal_of(&p, 3);
    {
        FILE* f = dsd_fopen_private(p.v2, "ab");
        assert(f && fwrite("DSS", 1, 3, f) == 3 && fclose(f) == 0);
    }
    open_loaded(&p);
    assert(load_state() == DSD_APP_SEARCH_FILE_UNREADABLE && HISTORY_IS(3, 2, 1));
    dsd_app_signal_search_store_test_after_aside(block_after_aside);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(4);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    limits(2, 0);
    gate_step();
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_DONE, 1);
    dsd_app_signal_search_store_test_after_aside(NULL);
    assert(file_size(p.kept) == 3 * g_record + 3);
    publish(5);
    // The retry finds the folder gone.
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 2);
    assert(load_state() == DSD_APP_SEARCH_FILE_KEPT && write_owed() && HISTORY_IS(5, 4, 3, 2, 1));
    assert(dsd_test_rmdir(p.v2) == 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(!write_owed() && HISTORY_IS(5, 4) && records(&p) == 2);
    reopen_shows_the_same(&p);
    assert(file_size(p.kept) == 3 * g_record + 3);
    end(&p);
}

/* ---- Ages ---- */

/* Every row is judged, not only the oldest: a missing or a future start is kept, exactly the limit's age too, and an
   expired row behind any of those goes. */
static void
ages_at_the_load(void) {
    store_paths p;
    begin(&p, "ages");
    dsd_app_signal_search_store_test_now(NOW_MS);
    append_records(&p, 1, 1, 1, 0);
    append_records(&p, 2, 1, 1, NOW_MS + DAY_MS);
    append_records(&p, 3, 1, 1, NOW_MS - 7 * DAY_MS - 1);
    append_records(&p, 4, 1, 1, NOW_MS - 7 * DAY_MS);
    append_records(&p, 5, 1, 1, NOW_MS - 40 * DAY_MS);
    append_records(&p, 6, 1, 1, NOW_MS - 1);
    limits(1000, 7);
    open_loaded(&p);
    assert(HISTORY_IS(6, 4, 2, 1));
    // The count comes after the age: the two newest of those left.
    dsd_app_signal_search_store_close();
    limits(2, 7);
    open_loaded(&p);
    assert(HISTORY_IS(6, 4) && records(&p) == 6);
    dsd_app_signal_search_store_close();
    // 90 days in milliseconds does not fit 32 bits.
    append_records(&p, 7, 1, 1, NOW_MS - 89 * DAY_MS);
    append_records(&p, 8, 1, 1, NOW_MS - 91 * DAY_MS);
    limits(1000, 90);
    open_loaded(&p);
    assert(HISTORY_IS(7, 6, 5, 4, 3, 2, 1));
    end(&p);
}

/* Time passing drops rows from memory with the next detection, without a rewrite; the file loses them at its next one. */
static void
ages_while_running(void) {
    store_paths p;
    begin(&p, "aging");
    dsd_app_signal_search_store_test_now(NOW_MS);
    limits(1000, 7);
    open_loaded(&p);
    publish_started(1, 0);
    publish_started(2, NOW_MS - 6 * DAY_MS);
    publish_started(3, NOW_MS);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(3, 2, 1) && records(&p) == 3);
    dsd_app_signal_search_store_test_now(NOW_MS + 2 * DAY_MS);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(3, 2, 1));
    const uint64_t revision = dsd_app_signal_search_history_revision();
    publish_started(4, NOW_MS + 2 * DAY_MS);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(4, 3, 1) && records(&p) == 4);
    assert(dsd_app_signal_search_history_revision() > revision);
    // A longer age limit is in force at once; a shorter one waits for the write, and that is a rewrite.
    dsd_app_signal_search_store_test_now(NOW_MS + 8 * DAY_MS);
    limits(1000, 30);
    publish_started(5, NOW_MS + 8 * DAY_MS);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(5, 4, 3, 1) && records(&p) == 5);
    limits(1000, 7);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(5, 4, 3, 1));
    publish_started(6, NOW_MS + 8 * DAY_MS);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(6, 5, 4, 1) && records(&p) == 4);
    reopen_shows_the_same(&p);
    end(&p);
}

/* A rewrite and the trim after it go by one reading of the clock: set back meanwhile, it leaves no detection on show that
   the file no longer has. */
static void
save_reads_the_clock_once(void) {
    store_paths p;
    begin(&p, "saveclock");
    dsd_app_signal_search_store_test_now(NOW_MS);
    open_loaded(&p);
    publish_started(1, NOW_MS - 7 * DAY_MS - 1);
    publish_started(2, NOW_MS);
    dsd_app_signal_search_store_flush();
    limits(1000, 7);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish_started(3, NOW_MS);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    dsd_app_signal_search_store_test_now(NOW_MS - 10);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(3, 2) && records(&p) == 2);
    reopen_shows_the_same(&p);
    end(&p);
}

/* A rewrite takes out what is too old before it counts: an older detection is not lost for an expired newer one. */
static void
rewrite_ages_before_it_counts(void) {
    store_paths p;
    begin(&p, "rewriteages");
    dsd_app_signal_search_store_test_now(NOW_MS);
    open_loaded(&p);
    publish_started(1, NOW_MS);
    publish_started(2, NOW_MS);
    publish_started(3, NOW_MS - 8 * DAY_MS);
    dsd_app_signal_search_store_flush();
    limits(2, 7);
    publish_started(4, NOW_MS);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(4, 2) && records(&p) == 2);
    reopen_shows_the_same(&p);
    end(&p);
}

/* A detection already too old when it is published leaves the history and the file alone, however often it comes; the
   status it came with is still the store's. */
static void
expired_when_published(void) {
    store_paths p;
    begin(&p, "expired");
    dsd_app_signal_search_store_test_now(NOW_MS);
    limits(1000, 7);
    open_loaded(&p);
    publish_started(1, NOW_MS);
    dsd_app_signal_search_store_flush();
    const uint64_t revision = dsd_app_signal_search_history_revision();
    for (int i = 0; i < 3; ++i) {
        publish_started(2, NOW_MS - 8 * DAY_MS);
        dsd_app_signal_search_store_flush();
    }
    assert(HISTORY_IS(1) && records(&p) == 1);
    assert(dsd_app_signal_search_history_revision() == revision);
    dsd_signal_search_status status;
    dsd_app_signal_search_status_get(&status, NULL, 0);
    assert(status.hit.hit_id == 2 && status.phase == DSD_SEARCH_LISTENING);
    end(&p);
}

/* A detection held past the age limit leaves the history the next time it comes, once: its later publications, its end
   included, change nothing and write nothing. */
static void
held_past_the_age_limit(void) {
    store_paths p;
    begin(&p, "held");
    dsd_app_signal_search_store_test_now(NOW_MS);
    limits(1000, 7);
    open_loaded(&p);
    publish_started(1, 0);
    publish_started(2, NOW_MS);
    dsd_app_signal_search_store_flush();
    dsd_app_signal_search_store_test_now(NOW_MS + 7 * DAY_MS + 1);
    const uint64_t revision = dsd_app_signal_search_history_revision();
    publish_started(2, NOW_MS);
    assert(HISTORY_IS(1));
    assert(dsd_app_signal_search_history_revision() == revision + 1);
    for (int i = 0; i < 3; ++i) {
        publish_started(2, NOW_MS);
    }
    dsd_signal_search_hit ended = hit_at(2, NOW_MS);
    ended.ended = 1;
    ended.ended_ms = NOW_MS + 7 * DAY_MS + 1;
    publish_hit(&ended);
    dsd_app_signal_search_store_flush();
    assert(dsd_app_signal_search_history_revision() == revision + 1 && records(&p) == 2);
    reopen_shows_the_same(&p);
    end(&p);

    // Still shown while a new age limit waits for its rewrite, so its end is still stored; then it goes with the write.
    begin(&p, "heldwaiting");
    dsd_app_signal_search_store_test_now(NOW_MS);
    open_loaded(&p);
    publish_started(1, NOW_MS - 8 * DAY_MS);
    publish_started(2, NOW_MS);
    dsd_app_signal_search_store_flush();
    limits(1000, 7);
    ended = hit_at(1, NOW_MS - 8 * DAY_MS);
    ended.ended = 1;
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish_hit(&ended);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    assert(HISTORY_IS(1, 2) && history_row(0)->ended);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(2) && records(&p) == 1);
    publish_hit(&ended);
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(2) && records(&p) == 1);
    reopen_shows_the_same(&p);
    end(&p);
}

static void
limits_out_of_range(void) {
    store_paths p;
    begin(&p, "range");
    limits(2, 0);
    open_loaded(&p);
    assert(dsd_app_signal_search_history_limits(0, 0) == -1);
    assert(dsd_app_signal_search_history_limits(DSD_SEARCH_HISTORY_MAX + 1U, 0) == -1);
    assert(dsd_app_signal_search_history_limits(1000, -1) == -1);
    assert(dsd_app_signal_search_history_limits(1000, 36501) == -1);
    for (uint64_t id = 1; id <= 4; ++id) {
        publish(id);
    }
    assert(HISTORY_IS(4, 3));
    limits(2, 36500);
    end(&p);
}

/* ---- Against a plain list ---- */

/* The rules, said once more in the simplest way, for detections as a search makes them: each starts after the one before
   it, and only the newest is updated. */
typedef struct {
    uint64_t id, started_ms;
    int tag;   // stands for the rest of the detection
    int ended; // read from the file
} model_row;

typedef struct {
    model_row rows[64]; // oldest first
    size_t n, most;
    int days;
    uint64_t now, id, started_ms; // the clock; the newest detection
    uint32_t pick;
} model;

static uint32_t
model_pick(model* m, uint32_t below) {
    m->pick = m->pick * 1103515245U + 12345U;
    return (m->pick >> 16) % below;
}

static int
model_expired(const model* m, uint64_t started_ms) {
    return m->days > 0 && m->now - started_ms > (uint64_t)m->days * DAY_MS;
}

static void
model_drop_oldest(model* m) {
    for (size_t i = 1; i < m->n; ++i) {
        m->rows[i - 1] = m->rows[i];
    }
    --m->n;
}

/* None too old, then the newest: in this order of dates, both take the oldest. */
static void
model_retain(model* m) {
    while (m->n > 0 && (m->n > m->most || model_expired(m, m->rows[0].started_ms))) {
        model_drop_oldest(m);
    }
}

/* The next detection, or with @p again the newest once more. */
static void
both_publish(model* m, int again, int tag) {
    if (!again || m->id == 0) {
        ++m->id;
        m->started_ms = m->now;
    }
    dsd_signal_search_hit h = hit_at(m->id, m->started_ms);
    DSD_SNPRINTF(h.protocol, sizeof(h.protocol), "%d", tag);
    publish_hit(&h);
    model_row* last = m->n > 0 && m->rows[m->n - 1].id == m->id ? &m->rows[m->n - 1] : NULL;
    if (model_expired(m, m->started_ms)) {
        model_retain(m);
    } else if (last) {
        last->tag = tag;
        last->ended = 0; // live again
    } else {
        const model_row row = {m->id, m->started_ms, tag, 0};
        m->rows[m->n++] = row;
        model_retain(m);
    }
}

static void
both_agree(const model* m, uint32_t seed, int step) {
    static dsd_signal_search_hit hits[64];
    const size_t n = dsd_app_signal_search_history_get(hits, 64);
    int same = n == m->n && !write_owed();
    for (size_t i = 0; same && i < n; ++i) {
        const model_row* row = &m->rows[m->n - 1 - i];
        char tag[16];
        DSD_SNPRINTF(tag, sizeof(tag), "%d", row->tag);
        same = hits[i].hit_id == row->id && strcmp(hits[i].protocol, tag) == 0 && hits[i].ended == row->ended;
    }
    if (!same) {
        DSD_FPRINTF(stderr, "seed %u step %d: %u detections, the list has %u\n", (unsigned)seed, step, (unsigned)n,
                    (unsigned)m->n);
    }
    assert(same);
}

/* Some detections, new and updated, then a save that worked. Now and then it fails first, or the journal has been emptied
   or removed. */
static void
both_burst(const store_paths* p, model* m, int step) {
    const uint32_t trouble = model_pick(m, 12);
    if (trouble == 0) {
        (void)remove(p->v2);
    } else if (trouble == 1) {
        FILE* f = dsd_fopen_private(p->v2, "wb");
        assert(f && fclose(f) == 0);
    } else if (trouble == 2) {
        dsd_app_signal_search_store_test_tear_append(1 + (long)model_pick(m, 1000));
    }
    both_publish(m, 0, step * 10 + 9);
    for (uint32_t i = model_pick(m, 8); i-- > 0;) {
        both_publish(m, model_pick(m, 3) != 0, model_pick(m, 4) ? step * 10 + (int)i : 1);
    }
    dsd_app_signal_search_store_flush(); // finds a failed write
    dsd_app_signal_search_store_flush(); // and has it made again
}

/* Detections, limits either way, passing time, trouble with the file and reopens, in an order each seed fixes: the store
   shows what the list has after every one. A raised limit may find more in the file at a reopen, so that comes only once
   a lowered one has had the file rewritten. */
static void
agrees_with_a_plain_list(void) {
    static const size_t rows[] = {1, 3, 5, 8, 20};
    static const int days[] = {1, 3, 7, 0};
    dsd_app_signal_search_store_test_no_sync(1);
    for (uint32_t seed = 1; seed <= 12; ++seed) {
        store_paths p;
        begin(&p, "model");
        static model m;
        DSD_MEMSET(&m, 0, sizeof(m));
        m.pick = seed * 7919U;
        m.now = NOW_MS;
        m.most = 5;
        size_t age = 3;
        int raised = 0;
        dsd_app_signal_search_store_test_now(m.now);
        limits(m.most, m.days);
        open_loaded(&p);
        for (int step = 1; step <= 150; ++step) {
            const uint32_t op = model_pick(&m, 10);
            if (op < 4) {
                both_burst(&p, &m, step);
            } else if (op < 7) {
                const size_t most = rows[model_pick(&m, 5)], next_age = model_pick(&m, 4);
                const int by_rows = (int)model_pick(&m, 2);
                const int lowers = by_rows ? most < m.most : next_age < age;
                raised = !lowers && (raised || (by_rows ? most > m.most : next_age > age));
                m.most = by_rows ? most : m.most;
                age = by_rows ? age : next_age;
                m.days = days[age];
                limits(m.most, m.days);
                both_burst(&p, &m, step);
            } else if (op < 9) {
                m.now += model_pick(&m, 48) * (DAY_MS / 24U);
                dsd_app_signal_search_store_test_now(m.now);
            } else if (!raised) {
                dsd_app_signal_search_store_close();
                open_loaded(&p);
                model_retain(&m);
                for (size_t i = 0; i < m.n; ++i) {
                    m.rows[i].ended = 1;
                }
            }
            both_agree(&m, seed, step);
        }
        end(&p);
    }
    dsd_app_signal_search_store_test_no_sync(0);
}

/* The same events with nothing waited for, so the worker is anywhere in its passes, a load included, when each comes.
   What is on show then depends on when it wrote. Once a last lowered limit had its save, a reopen shows the same. */
static void
reopens_the_same_whatever_the_timing(void) {
    static const size_t rows[] = {4, 7, 12, 20};
    static const int days[] = {0, 3, 7};
    dsd_app_signal_search_store_test_no_sync(1);
    for (uint32_t seed = 1; seed <= 12; ++seed) {
        store_paths p;
        begin(&p, "timing");
        static model m;
        DSD_MEMSET(&m, 0, sizeof(m));
        m.pick = seed * 104729U;
        m.now = NOW_MS;
        dsd_app_signal_search_store_test_now(m.now);
        open_store(&p);
        for (int round = 1; round <= 40; ++round) {
            limits(20, 0);
            for (uint32_t i = 5U + model_pick(&m, 60); i-- > 0;) {
                const uint32_t op = model_pick(&m, 40);
                if (op < 2) {
                    limits(rows[model_pick(&m, 4)], days[model_pick(&m, 3)]);
                } else if (op == 2) {
                    dsd_app_signal_search_store_test_tear_append(1 + (long)model_pick(&m, 1000));
                } else if (op == 3) {
                    dsd_app_signal_search_store_close();
                    open_store(&p); // publishing goes on while it loads
                } else {
                    both_publish(&m, op < 25, round * 100 + (int)i);
                    m.n = 0; // no list to compare with
                }
            }
            limits(3, 1); // lower than any above
            both_publish(&m, 0, round);
            m.n = 0;
            dsd_app_signal_search_store_flush();
            dsd_app_signal_search_store_flush();
            reopen_shows_the_same(&p);
            m.now += model_pick(&m, 24) * (DAY_MS / 24U);
            dsd_app_signal_search_store_test_now(m.now);
        }
        end(&p);
    }
    dsd_app_signal_search_store_test_no_sync(0);
}

/* ---- Flush and close ---- */

/* A flush waits for what was accepted before it, the write under way included, and for nothing accepted later. */
static void
flush_waits_for_its_own(void) {
    store_paths p;
    begin(&p, "flush");
    open_loaded(&p);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(1);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    caller flusher;
    call_start(&flusher, dsd_app_signal_search_store_flush);
    gate_wait(DSD_SEARCH_STORE_TEST_FLUSH_WAITS, 1);
    publish(2);
    assert(file_size(p.v2) == -1); // the write is still held
    gate_step();
    call_join(&flusher); // with the write of detection 2 held
    assert(records(&p) == 1);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(records(&p) == 2);
    end(&p);
}

/* A write that fails while the store closes gets its one more attempt. */
static void
close_retries_a_write_that_failed_meanwhile(void) {
    store_paths p;
    begin(&p, "closefail");
    journal_of(&p, 1);
    open_loaded(&p);
    dsd_app_signal_search_store_test_tear_append(100);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_DONE);
    publish(2);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_DONE, 1);
    caller closer;
    call_start(&closer, dsd_app_signal_search_store_close);
    gate_wait(DSD_SEARCH_STORE_TEST_CLOSING, 1); // before the failure is recorded
    gate_open();
    call_join(&closer);
    assert(!write_owed() && records(&p) == 2);
    end(&p);
}

/* Work accepted during that attempt gets one of its own when it fails too. */
static void
close_retries_each_failure(void) {
    store_paths p;
    begin(&p, "closefails");
    journal_of(&p, 1);
    open_loaded(&p);
    dsd_app_signal_search_store_test_tear_append(100);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_DONE);
    publish(2);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_DONE, 1);
    caller closer;
    call_start(&closer, dsd_app_signal_search_store_close);
    gate_wait(DSD_SEARCH_STORE_TEST_CLOSING, 1);
    gate_step();
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_DONE, 2); // detection 2's second attempt has worked
    dsd_app_signal_search_store_test_tear_append(100);
    publish(3);
    gate_open(); // its first attempt fails
    call_join(&closer);
    assert(!write_owed() && records(&p) == 3);
    open_loaded(&p);
    assert(HISTORY_IS(3, 2, 1));
    end(&p);
}

/* A flush that waited for a trim finds it done, in the history and in what still waits for a write: a limit raised right
   after brings none of it back. */
static void
flush_waits_for_the_trim(void) {
    store_paths p;
    begin(&p, "trimflush");
    limits(8, 0);
    journal_of(&p, 8);
    open_loaded(&p);
    limits(3, 0);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_DONE);
    publish(9);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_DONE, 1);
    caller flusher;
    call_start(&flusher, dsd_app_signal_search_store_flush);
    gate_wait(DSD_SEARCH_STORE_TEST_FLUSH_WAITS, 1);
    for (uint64_t id = 10; id <= 14; ++id) {
        publish(id);
    }
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_SETTLED);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_SETTLED, 1);
    call_join(&flusher); // served, and the worker has taken nothing since
    size_t rows = 0, waiting = 0;
    dsd_app_signal_search_store_test_served(&rows, &waiting);
    assert(rows == 3 && waiting == 3); // by the time it was served
    assert(HISTORY_IS(14, 13, 12));
    limits(8, 0);
    gate_open();
    dsd_app_signal_search_store_flush();
    assert(HISTORY_IS(14, 13, 12) && records(&p) == 3 + 3);
    end(&p);
}

/* A save that keeps failing is tried once for each request, and once more at the close: not over and over, and a close
   ends. A limit raised meanwhile asks for nothing. */
static void
failing_save_is_tried_once_a_request(void) {
    store_paths p;
    begin(&p, "failing");
    limits(2, 0);
    open_loaded(&p);
    for (uint64_t id = 1; id <= 3; ++id) {
        publish(id);
        dsd_app_signal_search_store_flush();
    }
    assert(remove(p.v2) == 0 && dsd_mkdir(p.v2, 0700) == 0);
    flush_first_attempt(publish, 4);
    assert(write_owed()); // that attempt's failure is recorded
    limits(4, 0);
    gate_hold(0);
    dsd_app_signal_search_store_flush();
    assert(write_owed() && gate_seen(DSD_SEARCH_STORE_TEST_WRITE_TAKEN) == 1);
    gate_hold(0);
    dsd_app_signal_search_store_close();
    assert(write_owed() && gate_seen(DSD_SEARCH_STORE_TEST_WRITE_TAKEN) == 1);
    assert(dsd_test_rmdir(p.v2) == 0);
    end(&p);
}

/* A flush that comes while the store closes is served or let go: before the worker's last look it waits for the write,
   and once the worker has stopped there is nothing to wait for. A detection published then is not queued for a worker
   that is gone. */
static void
flush_against_close(void) {
    store_paths p;
    begin(&p, "flushclose");
    open_loaded(&p);
    gate_hold(DSD_SEARCH_STORE_TEST_WRITE_TAKEN);
    publish(1);
    gate_wait(DSD_SEARCH_STORE_TEST_WRITE_TAKEN, 1);
    caller closer, flusher;
    call_start(&closer, dsd_app_signal_search_store_close);
    gate_wait(DSD_SEARCH_STORE_TEST_CLOSING, 1);
    publish(2); // accepted while closing, so written
    call_start(&flusher, dsd_app_signal_search_store_flush);
    gate_wait(DSD_SEARCH_STORE_TEST_FLUSH_WAITS, 1);
    gate_open();
    call_join(&flusher);
    call_join(&closer);
    assert(records(&p) == 2 && dsd_app_signal_search_store_test_flushes_unserved() == 0);

    open_loaded(&p);
    assert(remove(p.v2) == 0 && dsd_mkdir(p.v2, 0700) == 0);
    publish(3);
    dsd_app_signal_search_store_flush();
    assert(write_owed()); // so the flush below asks for another attempt
    gate_hold(DSD_SEARCH_STORE_TEST_STOPPED);
    call_start(&closer, dsd_app_signal_search_store_close);
    gate_wait(DSD_SEARCH_STORE_TEST_STOPPED, 1);
    dsd_app_signal_search_store_flush();
    publish(4);
    dsd_app_signal_search_store_flush();
    gate_open();
    call_join(&closer);
    assert(dsd_test_rmdir(p.v2) == 0);
    end(&p);
}

/* Publishing, flushing, changing limits and closing from threads of their own, over and over: every call returns, and
   each reopened journal reads whole. */
static store_paths g_busy;
static int g_busy_rounds;

static void
busy_publish(void) {
    for (int i = 0; i < 40 * g_busy_rounds; ++i) {
        publish(1U + (uint64_t)i % 60U);
        limits(i % 3 ? 20 : 10, i % 5 ? 0 : 30);
    }
}

static void
busy_flush(void) {
    for (int i = 0; i < 10 * g_busy_rounds; ++i) {
        dsd_app_signal_search_store_flush();
        (void)dsd_app_signal_search_history_count();
        (void)dsd_app_signal_search_history_loading();
    }
}

static void
busy_close(void) {
    for (int i = 0; i < g_busy_rounds; ++i) {
        dsd_app_signal_search_store_close();
        open_store(&g_busy);
    }
}

static void
every_call_returns(void) {
    begin(&g_busy, "busy");
    dsd_app_signal_search_store_test_now(NOW_MS);
    g_busy_rounds = 25;
    open_store(&g_busy);
    caller callers[5];
    call_start(&callers[0], busy_publish);
    call_start(&callers[1], busy_flush);
    call_start(&callers[2], busy_flush);
    call_start(&callers[3], busy_close);
    call_start(&callers[4], busy_close);
    for (size_t i = 0; i < 5; ++i) {
        call_join(&callers[i]);
    }
    limits(1000, 0);
    dsd_app_signal_search_store_close();
    open_loaded(&g_busy);
    assert(load_state() != DSD_APP_SEARCH_FILE_UNREADABLE && !write_owed());
    end(&g_busy);
}

typedef struct {
    const char* name;
    void (*run)(void);
} test_case;

#define CASE(fn) {#fn, fn}
static const test_case cases[] = {
    CASE(load_keeps_publications),
    CASE(load_merges_every_publication),
    CASE(load_bounds_publications),
    CASE(close_waits_for_load),
    CASE(load_that_misses_a_row_writes_nothing),
    CASE(load_is_done_when_its_file_is_closed),
    CASE(load_bounds_publications_whatever_their_age),
    CASE(load_takes_current_rows),
    CASE(load_restarts_on_age),
    CASE(load_ages_before_it_counts),
    CASE(load_drops_an_expired_replacement),
    CASE(load_finds_the_row_an_expired_one_leaves),
    CASE(load_reads_the_clock_once),
    CASE(load_checks_a_row_again),
    CASE(order_is_when_last_stored),
    CASE(publishing_ages_before_it_counts),
    CASE(first_write_appends),
    CASE(rewrite_threshold),
    CASE(torn_append_is_replaced),
    CASE(failed_append_loses_nothing),
    CASE(missing_journal_is_rewritten),
    CASE(changed_journal_is_rewritten),
    CASE(waiting_detections_are_bounded),
    CASE(many_publications_during_a_cut),
    CASE(lowering_waits_for_the_rewrite),
    CASE(cut_settles_under_many_publications),
    CASE(update_of_a_detection_being_aged_out),
    CASE(lower_during_a_rewrite),
    CASE(limits_changed_during_a_save_wait),
    CASE(raise_waits_for_a_save_that_worked),
    CASE(recovery_keeps_the_limits_of_its_save),
    CASE(recovery_keeps_the_clock_of_its_save),
    CASE(save_goes_by_its_own_limits),
    CASE(recovery_leaves_later_requests_their_save),
    CASE(append_leaves_out_what_expired),
    CASE(one_number_in_two_sessions),
    CASE(rewrite_threshold_counts_the_rows_kept),
    CASE(avoids_do_not_wait_for_the_history),
    CASE(immediate_limits_show_at_once),
    CASE(failure_after_keep_aside),
    CASE(ages_at_the_load),
    CASE(ages_while_running),
    CASE(save_reads_the_clock_once),
    CASE(rewrite_ages_before_it_counts),
    CASE(expired_when_published),
    CASE(held_past_the_age_limit),
    CASE(limits_out_of_range),
    CASE(agrees_with_a_plain_list),
    CASE(reopens_the_same_whatever_the_timing),
    CASE(flush_waits_for_its_own),
    CASE(flush_waits_for_the_trim),
    CASE(close_retries_a_write_that_failed_meanwhile),
    CASE(close_retries_each_failure),
    CASE(failing_save_is_tried_once_a_request),
    CASE(flush_against_close),
    CASE(every_call_returns),
};

/* Every case, or those named. */
int
main(int argc, char** argv) {
    assert(dsd_test_mkdtemp(g_root, sizeof(g_root), "dsdneo_search_history") != NULL);
    assert(dsd_mutex_init(&g_gate_lock) == 0 && dsd_cond_init(&g_gate_changed) == 0);
    measure_record();
    int ran = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        int wanted = argc < 2;
        for (int a = 1; a < argc; ++a) {
            wanted |= strcmp(argv[a], cases[i].name) == 0;
        }
        if (wanted) {
            cases[i].run();
            ++ran;
        }
    }
    assert(ran > 0);
    static const char* const files[] = {"record", NULL};
    assert(dsd_test_remove_temp_dir(g_root, files) == 0);
    (void)dsd_cond_destroy(&g_gate_changed);
    (void)dsd_mutex_destroy(&g_gate_lock);
    return 0;
}
