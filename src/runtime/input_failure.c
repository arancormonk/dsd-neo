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
/* Writes to failure (dsd_input_failure_generation()), under failure_mutex: every write goes through
   dsd_input_failure_report(). */
static unsigned int failure_generation;
/* dsd_input_failure_commit_receiver_end(), under failure_mutex; cleared with the latch. */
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

void
dsd_input_failure_report(dsd_input_failure_kind kind, int code) {
    lock_failure();
    failure.kind = kind;
    failure.native_code = code;
    ++failure_generation;
    dsd_mutex_unlock(&failure_mutex);
}

void
dsd_input_failure_clear(void) {
    lock_failure();
    failure.kind = DSD_INPUT_FAILURE_NONE;
    failure.native_code = 0;
    ++failure_generation;
    receiver_ended = 0;
    dsd_mutex_unlock(&failure_mutex);
}

void
dsd_input_failure_commit_receiver_end(void) {
    lock_failure();
    receiver_ended = 1;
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
