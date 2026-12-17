// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/shutdown.h>

#include <stdio.h>

static int
expect(const char* label, int cond) {
    if (!cond) {
        (void)fputs("FAIL: ", stderr);
        (void)fputs(label, stderr);
        (void)fputs("\n", stderr);
        return 1;
    }
    return 0;
}

/* Issue #1023: a host's stop latched before a run's reset survives it, and the latch raises the flag by itself. */
static int
test_host_stop_latch(void) {
    int rc = 0;
    dsd_host_stop_clear();
    dsd_exitflag_store(1);
    rc |= expect("no latch: the reset clears the flag", dsd_exitflag_reset_for_run() == 0 && dsd_exitflag_load() == 0);
    dsd_host_stop_latch();
    rc |= expect("the latch raises the flag", dsd_exitflag_load() == 1);
    rc |= expect("a latched stop survives the reset", dsd_exitflag_reset_for_run() == 1 && dsd_exitflag_load() == 1);
    dsd_host_stop_clear();
    rc |= expect("a cleared latch: the reset clears the flag",
                 dsd_exitflag_reset_for_run() == 0 && dsd_exitflag_load() == 0);
    return rc;
}

/* A run's reset and a host's stop released together, as many times as kRaces: whichever comes first, the flag ends
 * raised. Both threads start from one handshake (no sleeps); the assertion holds for every interleaving the ordering
 * in shutdown.h allows. */
enum { kRaces = 4000 };

struct race {
    atomic_int ready;
    atomic_int go;
};

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    run_reset(void* arg) {
    struct race* r = (struct race*)arg;
    (void)atomic_fetch_add(&r->ready, 1);
    while (atomic_load(&r->go) == 0) {
        dsd_thread_yield();
    }
    (void)dsd_exitflag_reset_for_run();
    DSD_THREAD_RETURN;
}

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    host_stop(void* arg) {
    struct race* r = (struct race*)arg;
    (void)atomic_fetch_add(&r->ready, 1);
    while (atomic_load(&r->go) == 0) {
        dsd_thread_yield();
    }
    dsd_host_stop_latch();
    DSD_THREAD_RETURN;
}

static int
test_reset_racing_a_host_stop(void) {
    int lost = 0;
    for (int i = 0; i < kRaces; i++) {
        dsd_host_stop_clear();
        dsd_exitflag_store(1); /* what the previous run's end leaves */
        struct race r;
        atomic_init(&r.ready, 0);
        atomic_init(&r.go, 0);
        dsd_thread_t a;
        dsd_thread_t b;
        if (dsd_thread_create(&a, run_reset, &r) != 0) {
            return expect("threads start", 0);
        }
        if (dsd_thread_create(&b, host_stop, &r) != 0) {
            atomic_store(&r.go, 1);
            (void)dsd_thread_join(a);
            return expect("threads start", 0);
        }
        while (atomic_load(&r.ready) < 2) {
            dsd_thread_yield();
        }
        atomic_store(&r.go, 1);
        (void)dsd_thread_join(a);
        (void)dsd_thread_join(b);
        if (dsd_exitflag_load() != 1) {
            lost++;
        }
    }
    dsd_host_stop_clear();
    dsd_exitflag_store(0);
    return expect("a host stop racing a run's reset is never lost", lost == 0);
}

int
main(void) {
    int rc = 0;
    exitflag = 0;
    dsd_request_shutdown(NULL, NULL);
    rc |= expect("dsd_request_shutdown raises the flag", exitflag == 1);
    rc |= test_host_stop_latch();
    rc |= test_reset_racing_a_host_stop();
    return rc;
}
