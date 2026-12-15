// SPDX-License-Identifier: GPL-3.0-or-later
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/platform.h>
#if DSD_PLATFORM_WIN_NATIVE
#include <dsd-neo/platform/sockets.h>
#endif
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/input_failure.h>
#include <errno.h>

static dsd_mutex_t failure_mutex;
static atomic_int mutex_state = 0;
static dsd_input_failure failure;
/* 1 when a failed open reported the failure latched (dsd_input_failure_report_open()), under failure_mutex. */
static int failure_open;
/* Accepted writes to failure (dsd_input_failure_generation()), under failure_mutex. */
static unsigned int failure_generation;
/* dsd_input_failure_report_receiver_end(), under failure_mutex; cleared with the latch. */
static int receiver_ended;
/* dsd_input_processing_note_started(): written by the decoder thread, read at the run's end on the same thread. */
static atomic_int processing_started = 0;

static void
lock_failure(void) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&mutex_state, &expected, 1)) {
        (void)dsd_mutex_init(&failure_mutex);
        atomic_store(&mutex_state, 2);
    } else {
        while (atomic_load(&mutex_state) != 2) {
            dsd_thread_yield();
        }
    }
    dsd_mutex_lock(&failure_mutex);
}

/* Whether the latch holds a failure no later write may replace (failure_mutex held): one that is not an open's. */
static int
failure_held_locked(void) {
    return failure.kind != DSD_INPUT_FAILURE_NONE && !failure_open;
}

/* Write the latch (failure_mutex held) unless it holds a non-open failure. Returns 1 when it wrote. */
static int
failure_write_locked(int kind, int code, int open_failure) {
    if (failure_held_locked()) {
        return 0;
    }
    failure.kind = kind;
    failure.native_code = code;
    failure_open = open_failure ? 1 : 0;
    ++failure_generation;
    return 1;
}

void
dsd_input_failure_report(dsd_input_failure_kind kind, int code) {
    lock_failure();
    (void)failure_write_locked((int)kind, code, 0);
    dsd_mutex_unlock(&failure_mutex);
}

void
dsd_input_failure_report_open(dsd_input_failure_kind kind, int code) {
    lock_failure();
    (void)failure_write_locked((int)kind, code, 1);
    dsd_mutex_unlock(&failure_mutex);
}

void
dsd_input_failure_open_succeeded(void) {
    lock_failure();
    if (failure.kind != DSD_INPUT_FAILURE_NONE && failure_open) {
        (void)failure_write_locked(DSD_INPUT_FAILURE_NONE, 0, 0);
    }
    dsd_mutex_unlock(&failure_mutex);
}

void
dsd_input_failure_report_receiver_end(dsd_input_failure_kind kind, int code) {
    lock_failure();
    (void)failure_write_locked((int)kind, code, 0);
    receiver_ended = 1;
    dsd_mutex_unlock(&failure_mutex);
}

int
dsd_input_failure_restore_if_unchanged(unsigned int expected_generation, const dsd_input_failure_record* record,
                                       int also_over_clear, unsigned int* out_generation) {
    lock_failure();
    int wrote = 0;
    if (record
        && (failure_generation == expected_generation || (also_over_clear && failure.kind == DSD_INPUT_FAILURE_NONE))) {
        wrote = failure_write_locked(record->kind, record->native_code, record->open_failure);
    }
    if (out_generation) {
        *out_generation = failure_generation;
    }
    dsd_mutex_unlock(&failure_mutex);
    return wrote;
}

void
dsd_input_failure_clear(void) {
    lock_failure();
    failure.kind = DSD_INPUT_FAILURE_NONE;
    failure.native_code = 0;
    failure_open = 0;
    ++failure_generation;
    receiver_ended = 0;
    dsd_mutex_unlock(&failure_mutex);
}

int
dsd_input_failure_receiver_ended(void) {
    lock_failure();
    const int ended = receiver_ended;
    dsd_mutex_unlock(&failure_mutex);
    return ended;
}

void
dsd_input_failure_get_record(dsd_input_failure_record* out) {
    if (!out) {
        return;
    }
    lock_failure();
    out->kind = failure.kind;
    out->native_code = failure.native_code;
    out->open_failure = failure_open;
    out->generation = failure_generation;
    dsd_mutex_unlock(&failure_mutex);
}

void
dsd_input_failure_get(dsd_input_failure* out) {
    if (!out) {
        return;
    }
    lock_failure();
    *out = failure;
    dsd_mutex_unlock(&failure_mutex);
}

unsigned int
dsd_input_failure_generation(void) {
    lock_failure();
    const unsigned int generation = failure_generation;
    dsd_mutex_unlock(&failure_mutex);
    return generation;
}

void
dsd_input_processing_reset(void) {
    atomic_store(&processing_started, 0);
}

void
dsd_input_processing_note_started(void) {
    atomic_store(&processing_started, 1);
}

int
dsd_input_processing_started(void) {
    return atomic_load(&processing_started);
}

dsd_input_failure_kind
dsd_input_failure_classify_socket(int code) {
#if DSD_PLATFORM_WIN_NATIVE
    if (code == WSAECONNREFUSED) {
        return DSD_INPUT_FAILURE_REFUSED;
    }
    if (code == WSAETIMEDOUT) {
        return DSD_INPUT_FAILURE_TIMEOUT;
    }
#else
    if (code == ECONNREFUSED) {
        return DSD_INPUT_FAILURE_REFUSED;
    }
    if (code == ETIMEDOUT) {
        return DSD_INPUT_FAILURE_TIMEOUT;
    }
#endif
    return DSD_INPUT_FAILURE_NETWORK;
}
