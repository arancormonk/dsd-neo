// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "storage_limit.h"

#include <dsd-neo/app_control/recording_tidy.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/user_data_dir.h>
#include <stdint.h>
#include <stdlib.h>

/* How long after a pass the next one can come. */
#ifndef DSD_STORAGE_LIMIT_PERIOD_MS
#define DSD_STORAGE_LIMIT_PERIOD_MS 60000U
#endif

typedef enum {
    LIMIT_RUNS = 0, /* the session runs */
    LIMIT_LAST,     /* it is over: one more pass */
    LIMIT_LEFT,     /* nobody waits for it any more: no more removals, and it frees itself */
} limit_phase;

struct dsd_storage_limit {
    dsd_mutex_t mu; /* for the next four */
    dsd_cond_t changed;
    limit_phase phase;
    int ended;
    dsd_storage_input input;
    int last_pass; /* the thread's own: it makes the one that was asked for at the end */
    dsd_thread_t thread;
    char* root;
    char* data_dir;
    char* journal;
    char* played;
};

static void
limit_free(dsd_storage_limit* limit) {
    (void)dsd_cond_destroy(&limit->changed);
    (void)dsd_mutex_destroy(&limit->mu);
    free(limit->root);
    free(limit->data_dir);
    free(limit->journal);
    free(limit->played);
    free(limit);
}

static limit_phase
limit_now(dsd_storage_limit* limit) {
    dsd_mutex_lock(&limit->mu);
    const limit_phase phase = limit->phase;
    dsd_mutex_unlock(&limit->mu);
    return phase;
}

static dsd_storage_input
limit_input(dsd_storage_limit* limit) {
    dsd_mutex_lock(&limit->mu);
    const dsd_storage_input input = limit->input;
    dsd_mutex_unlock(&limit->mu);
    return input;
}

/* dsd_app_tidy_request::stop */
static int
limit_stops(void* user) {
    dsd_storage_limit* limit = (dsd_storage_limit*)user;
    const limit_phase phase = limit_now(limit);
    return phase == LIMIT_LEFT || limit_input(limit) != DSD_STORAGE_INPUT_SAME
           || (!limit->last_pass && (phase != LIMIT_RUNS || dsd_exitflag_load() != 0));
}

/* dsd_app_tidy_request::played */
static int
limit_played(void* user, dsd_app_tidy_path_fn add, void* to) {
    dsd_storage_limit* limit = (dsd_storage_limit*)user;
    if (limit_now(limit) == LIMIT_LEFT || limit_input(limit) != DSD_STORAGE_INPUT_SAME) {
        return -1; /* nothing more goes */
    }
    if (limit->played[0] != '\0') {
        add(to, limit->played);
    }
    return 0;
}

static dsd_app_tidy_answer
limit_pass(dsd_storage_limit* limit) {
    const dsd_app_tidy_request request = {.root = limit->root,
                                          .data_dir = limit->data_dir,
                                          .limit = DSD_APP_TIDY_SHARED_LIMIT,
                                          .played = limit_played,
                                          .stop = limit_stops,
                                          .user = limit};
    return dsd_app_recording_tidy(&request, NULL);
}

/* Waits for the next time a pass can come, or for the end of the session or of its limit. @return The phase then. */
static limit_phase
limit_wait(dsd_storage_limit* limit) {
    const uint64_t until = dsd_realtime_mono_ns() + (uint64_t)DSD_STORAGE_LIMIT_PERIOD_MS * 1000000U;
    dsd_mutex_lock(&limit->mu);
    int rc = 0;
    while (limit->phase == LIMIT_RUNS && limit->input != DSD_STORAGE_INPUT_OTHER && rc == 0) {
        rc = dsd_cond_timedwait_monotonic(&limit->changed, &limit->mu, until);
    }
    const limit_phase phase = limit->phase;
    dsd_mutex_unlock(&limit->mu);
    return phase;
}

/* The passes while the session runs. @return Whether there is a last one: not without locks in the root, nor on another
   input. */
static int
limit_keep(dsd_storage_limit* limit) {
    int due = 1;
    dsd_file_mark_t seen;
    DSD_MEMSET(&seen, 0, sizeof seen);
    do {
        dsd_file_mark_t now;
        DSD_MEMSET(&now, 0, sizeof now);
        const int recorded = dsd_path_file_mark(limit->journal, &now) == 0 && dsd_file_mark_same(&seen, &now) != 1;
        if ((due || recorded) && dsd_exitflag_load() == 0 && limit_input(limit) == DSD_STORAGE_INPUT_SAME) {
            const dsd_app_tidy_answer answer = limit_pass(limit);
            if (answer == DSD_APP_TIDY_NO_LOCKS) {
                return 0;
            }
            due = answer != DSD_APP_TIDY_DONE;
            seen = now;
        }
    } while (limit_wait(limit) == LIMIT_RUNS && limit_input(limit) != DSD_STORAGE_INPUT_OTHER);
    return limit_input(limit) != DSD_STORAGE_INPUT_OTHER;
}

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    limit_thread(void* arg) {
    dsd_storage_limit* limit = (dsd_storage_limit*)arg;
    if (limit_keep(limit) && limit_now(limit) == LIMIT_LAST) {
        limit->last_pass = 1;
        (void)limit_pass(limit);
    }
    dsd_mutex_lock(&limit->mu);
    const int left = limit->phase == LIMIT_LEFT;
    limit->ended = 1;
    (void)dsd_cond_broadcast(&limit->changed);
    dsd_mutex_unlock(&limit->mu);
    if (left) {
        limit_free(limit);
    }
    DSD_THREAD_RETURN;
}

/* One with its mutex and its condition; NULL for none. */
static dsd_storage_limit*
limit_new(void) {
    dsd_storage_limit* limit = (dsd_storage_limit*)calloc(1, sizeof *limit);
    if (limit == NULL || dsd_mutex_init(&limit->mu) != 0) {
        free(limit);
        return NULL;
    }
    if (dsd_cond_init_monotonic(&limit->changed) != 0) {
        (void)dsd_mutex_destroy(&limit->mu);
        free(limit);
        return NULL;
    }
    return limit;
}

dsd_storage_limit*
dsd_storage_limit_begin(const char* root, const char* journal, const char* played) {
    dsd_storage_limit* limit = limit_new();
    if (limit != NULL) {
        char data_dir[4096];
        /* Without it nobody can tell whose the recordings are, and none goes. */
        limit->data_dir = dsd_strdup(dsd_user_data_dir(data_dir, sizeof data_dir) == 0 ? data_dir : "");
        limit->root = dsd_strdup(root);
        limit->journal = dsd_strdup(journal);
        limit->played = dsd_strdup(played);
        if (limit->root != NULL && limit->data_dir != NULL && limit->journal != NULL && limit->played != NULL
            && dsd_thread_create(&limit->thread, limit_thread, limit) == 0) {
            return limit;
        }
        limit_free(limit);
    }
    LOG_WARN("The storage limit of the call recordings is not kept in this session: no thread or no memory for it.\n");
    return NULL;
}

void
dsd_storage_limit_input(dsd_storage_limit* limit, dsd_storage_input input) {
    dsd_mutex_lock(&limit->mu);
    if (limit->input != DSD_STORAGE_INPUT_OTHER) {
        limit->input = input;
        (void)dsd_cond_broadcast(&limit->changed);
    }
    dsd_mutex_unlock(&limit->mu);
}

void
dsd_storage_limit_end(dsd_storage_limit* limit, unsigned wait_ms) {
    if (limit == NULL) {
        return;
    }
    const uint64_t until = dsd_realtime_mono_ns() + (uint64_t)wait_ms * 1000000U;
    dsd_mutex_lock(&limit->mu);
    limit->phase = LIMIT_LAST;
    (void)dsd_cond_broadcast(&limit->changed);
    int rc = 0;
    while (!limit->ended && rc == 0) {
        rc = dsd_cond_timedwait_monotonic(&limit->changed, &limit->mu, until);
    }
    const int ended = limit->ended;
    const dsd_thread_t thread = limit->thread;
    limit->phase = ended ? limit->phase : LIMIT_LEFT;
    dsd_mutex_unlock(&limit->mu); /* the thread may free it from here on, unless it has ended */
    if (ended) {
        (void)dsd_thread_join(thread);
        limit_free(limit);
    } else {
        (void)dsd_thread_detach(thread);
    }
}
