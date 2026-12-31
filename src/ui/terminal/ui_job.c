// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* One piece of work at a time beside the thread that draws. See ui_job.h. */

#include "ui_job.h"

#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <stddef.h>

typedef struct {
    const UiJobKind* kind; /* NULL: none */
    void* job;
    dsd_thread_t thread;
} UiJob;

static UiJob g_job;
static atomic_int g_job_has_run;
static atomic_int g_job_has_sent;
static int g_decoder_spoke; /* since then, while the job is not handed over */
static int g_was_answered;  /* the same of the job that was handed over last */

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    ui_job_main(void* arg) {
    (void)arg;
    g_job.kind->run(g_job.job); /* the UI thread leaves both alone until this is through */
    atomic_store(&g_job_has_run, 1);
    DSD_THREAD_RETURN;
}

#ifdef DSD_NEO_TEST_HOOKS
static int g_fail_next_start;

void
ui_job_fail_next_start_for_test(void) {
    g_fail_next_start = 1;
}

static int
ui_job_start_fails(void) {
    const int fails = g_fail_next_start;
    g_fail_next_start = 0;
    return fails;
}
#else
static int
ui_job_start_fails(void) {
    return 0;
}
#endif

int
ui_job_start(const UiJobKind* kind, void* job) {
    if (g_job.kind != NULL || ui_job_start_fails()) {
        return -1;
    }
    atomic_store(&g_job_has_run, 0);
    atomic_store(&g_job_has_sent, 0);
    g_decoder_spoke = 0;
    g_job.kind = kind;
    g_job.job = job;
    if (dsd_thread_create(&g_job.thread, ui_job_main, NULL) != 0) {
        g_job.kind = NULL;
        g_job.job = NULL;
        return -1;
    }
    return 0;
}

int
ui_job_active(void) {
    return g_job.kind != NULL;
}

void
ui_job_sends(void) {
    atomic_store(&g_job_has_sent, 1);
}

void
ui_job_decoder_spoke(void) {
    if (g_job.kind != NULL && atomic_load(&g_job_has_sent)) {
        g_decoder_spoke = 1;
    }
}

int
ui_job_was_answered(void) {
    return g_was_answered;
}

/* Wait for the thread, and give the place free for the next job before this one is handed over. */
static UiJob
ui_job_take(void) {
    const UiJob job = g_job;
    (void)dsd_thread_join(job.thread);
    g_job.kind = NULL;
    g_job.job = NULL;
    return job;
}

void
ui_job_tick(void) {
    if (g_job.kind != NULL && atomic_load(&g_job_has_run)) {
        const UiJob job = ui_job_take();
        g_was_answered = g_decoder_spoke;
        job.kind->done(job.job);
    }
}

void
ui_job_shutdown(void) {
    if (g_job.kind != NULL) {
        const UiJob job = ui_job_take();
        job.kind->drop(job.job);
    }
}
