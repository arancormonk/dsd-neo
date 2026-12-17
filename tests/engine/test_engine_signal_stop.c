// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The engine's interrupt-signal handler: the first signal of a run asks it to stop, a second one while that stop
 * is pending ends the process (issue #1023). The handler is called directly through the engine's test seam, with the
 * process-ending action replaced by a recorder, so no signal is sent to the test process. Signals that arrive together
 * on several threads: exactly one stops gracefully. A run clears the latch as it begins (before its input's set-up)
 * and as it ends, so an earlier run's stop never makes a later run's first signal a second one; outside a run, and in
 * a run with the engine's handlers turned off, no signal ends the process. A signal taken between the run's boundary
 * and its reset of the exit flag still stops the run (GNU-style linkers only, which can wrap the socket layer's start).
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/log.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "engine_test_support.h"
#include "test_env.h"
#include "test_support.h"

static int g_failures = 0;
static atomic_int g_ends;
static atomic_int g_end_signal;

static void
check(const char* label, int ok) {
    if (!ok) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_failures++;
    }
}

static void
record_end(int sgnl) {
    atomic_store(&g_end_signal, sgnl);
    (void)atomic_fetch_add(&g_ends, 1);
}

static int
ends(void) {
    return atomic_load(&g_ends);
}

/* The first signal raises the exit flag and ends nothing; each later one ends the process with its own signal. */
static void
test_second_signal_ends_the_process(void) {
    dsd_engine_test_signal_reset(1);
    dsd_exitflag_store(0);
    atomic_store(&g_ends, 0);
    dsd_engine_test_signal(SIGINT);
    check("first signal: asks the run to stop", dsd_exitflag_load() == 1);
    check("first signal: the process goes on", ends() == 0);
    dsd_engine_test_signal(SIGINT);
    check("second signal: ends the process with that signal", ends() == 1 && atomic_load(&g_end_signal) == SIGINT);
    dsd_engine_test_signal(SIGTERM);
    check("a third signal: ends it with its own", ends() == 2 && atomic_load(&g_end_signal) == SIGTERM);
}

/* A stop raised another way (the host's Stop, the input's end) is no signal: the first signal after it still only asks
   the run to stop, and so does the first one after the signals taken are forgotten (a run's boundary). */
static void
test_only_signals_count(void) {
    dsd_engine_test_signal_reset(1);
    dsd_exitflag_store(1);
    atomic_store(&g_ends, 0);
    dsd_engine_test_signal(SIGTERM);
    check("stop pending another way: the first signal ends nothing", ends() == 0 && dsd_exitflag_load() == 1);
    dsd_engine_test_signal_reset(1);
    dsd_exitflag_store(0);
    dsd_engine_test_signal(SIGINT);
    check("after a reset: the first signal ends nothing", ends() == 0 && dsd_exitflag_load() == 1);
}

/* Outside a run that owns the handlers (a host that ran one and goes on, with the handlers it installed still in
   place), signals only raise the exit flag: none ends the process. */
static void
test_no_termination_outside_a_run(void) {
    dsd_engine_test_signal_reset(0);
    dsd_exitflag_store(0);
    atomic_store(&g_ends, 0);
    dsd_engine_test_signal(SIGINT);
    dsd_engine_test_signal(SIGINT);
    dsd_engine_test_signal(SIGTERM);
    check("outside a run: signals only raise the exit flag", ends() == 0 && dsd_exitflag_load() == 1);
    dsd_exitflag_store(0);
}

enum { RACE_THREADS = 4, RACE_ROUNDS = 500 };

static atomic_int g_race_go;

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    signal_when_released(void* arg) {
    (void)arg;
    while (atomic_load(&g_race_go) == 0) {}
    dsd_engine_test_signal(SIGINT);
    DSD_THREAD_RETURN;
}

/* Signals taken on several threads at once: in every round exactly one stops gracefully, the others end the process. */
static void
test_signals_together_stop_once(void) {
    int bad_rounds = 0;
    for (int round = 0; round < RACE_ROUNDS; round++) {
        dsd_engine_test_signal_reset(1);
        dsd_exitflag_store(0);
        atomic_store(&g_ends, 0);
        atomic_store(&g_race_go, 0);
        dsd_thread_t threads[RACE_THREADS];
        int started = 0;
        for (; started < RACE_THREADS; started++) {
            if (dsd_thread_create(&threads[started], signal_when_released, NULL) != 0) {
                break;
            }
        }
        atomic_store(&g_race_go, 1);
        for (int i = 0; i < started; i++) {
            (void)dsd_thread_join(threads[i]);
        }
        if (started != RACE_THREADS) {
            check("signals together: threads start", 0);
            return;
        }
        if (ends() != RACE_THREADS - 1 || dsd_exitflag_load() != 1) {
            bad_rounds++;
        }
    }
    check("signals together: exactly one stops gracefully in every round", bad_rounds == 0);
}

/* The run's set-up logs an error (its input is missing); at its first error line the tap sends g_setup_signal_count
   signals. */
static int g_setup_signal_count = 1;
static int g_setup_signals = 0;
static int g_ends_at_setup_signal = -1;

static void
signal_at_setup_error(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)text;
    (void)ctx;
    if (level == LOG_LEVEL_ERROR && g_setup_signals == 0) {
        for (int i = 0; i < g_setup_signal_count; i++) {
            g_setup_signals++;
            dsd_engine_test_signal(SIGINT);
        }
        g_ends_at_setup_signal = ends();
    }
}

/* A session configured with `-i missing -o null` and @p extra (NULL-terminated, at most 4). */
static int
configure(dsd_opts* opts, dsd_state* state, const char* input, const char* const* extra) {
    initOpts(opts);
    initState(state);
    char storage[10][256];
    char* argv[11];
    int argc = 0;
    const char* base[] = {"dsd-neo", "-i", input, "-o", "null"};
    for (size_t i = 0; i < sizeof base / sizeof base[0]; i++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", base[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    for (int i = 0; extra != NULL && extra[i] != NULL && argc < 9; i++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", extra[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    argv[argc] = NULL;
    int exit_rc = 0;
    return dsd_runtime_bootstrap(argc, argv, opts, state, NULL, &exit_rc) == DSD_BOOTSTRAP_CONTINUE ? 0 : -1;
}

/* A run after a stop by signal: its first signal, during its input's set-up, only stops it; and once it ended, the
   next signal only stops too. */
static void
test_each_run_counts_its_own_signals(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    if (opts == NULL || state == NULL) {
        check("run: alloc", 0);
        free(opts);
        free(state);
        return;
    }
    check("run: configures", configure(opts, state, "dsd-signal-stop-missing-input.wav", NULL) == 0);

    dsd_engine_test_signal_reset(1);
    atomic_store(&g_ends, 0);
    g_setup_signal_count = 1;
    g_setup_signals = 0;
    dsd_engine_test_signal(SIGINT); /* the stop that ended an earlier run */
    dsd_exitflag_store(0);
    dsd_neo_log_set_tap(signal_at_setup_error, NULL);
    const int rc = dsd_engine_run_with_lifecycle(opts, state, NULL);
    dsd_neo_log_set_tap(NULL, NULL);
    check("run: fails on its missing input", rc != 0);
    check("run: a signal came during its set-up", g_setup_signals == 1);
    check("run: that first signal of the run only stopped it", g_ends_at_setup_signal == 0);
    dsd_exitflag_store(0);
    dsd_engine_test_signal(SIGINT);
    dsd_engine_test_signal(SIGINT);
    check("after the run: signals only stop, none ends the process", ends() == 0 && dsd_exitflag_load() == 1);
    dsd_exitflag_store(0);

    /* A run with the engine's handlers turned off never ends the process, even on two signals in its set-up (the
       handlers an earlier run installed are still in place). */
    if (dsd_test_setenv("DSD_NEO_NO_SIGNAL_HANDLERS", "1", 1) == 0) {
        dsd_neo_config_init();
        g_setup_signal_count = 2;
        g_setup_signals = 0;
        g_ends_at_setup_signal = -1;
        dsd_neo_log_set_tap(signal_at_setup_error, NULL);
        (void)dsd_engine_run_with_lifecycle(opts, state, NULL);
        dsd_neo_log_set_tap(NULL, NULL);
        check("handlers off: two signals came during the set-up", g_setup_signals == 2);
        check("handlers off: neither ended the process", g_ends_at_setup_signal == 0 && ends() == 0);
        (void)dsd_test_unsetenv("DSD_NEO_NO_SIGNAL_HANDLERS");
        dsd_neo_config_init();
    } else {
        check("handlers off: environment", 0);
    }
    dsd_exitflag_store(0);
    g_setup_signal_count = 1;
    freeState(state);
    free(state);
    free(opts);
}

#ifdef DSD_NEO_TEST_SOCKET_INIT_WRAP
/* GNU ld --wrap binds these names; the C names are the test's own. */
extern int real_socket_init(void) __asm__("__real_dsd_socket_init");
extern int signalled_socket_init(void) __asm__("__wrap_dsd_socket_init");

static int g_signal_at_socket_init = 0;

/* The socket layer's start, between the run's boundary and its reset of the exit flag: a signal there, when asked. */
extern int
signalled_socket_init(void) {
    if (g_signal_at_socket_init) {
        g_signal_at_socket_init = 0;
        dsd_engine_test_signal(SIGINT);
    }
    return real_socket_init();
}

static int
count_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    (*(int*)context)++;
    return 0;
}

static const char k_capture[] = "an earlier capture\n";

/* A 16-bit mono 48 kHz WAV of @p frames silent samples. */
static int
write_silent_wav(const char* path, uint32_t frames) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    const uint32_t rate = 48000U;
    const uint32_t data_bytes = frames * 2U;
    uint8_t header[44];
    DSD_MEMSET(header, 0, sizeof header);
    DSD_MEMCPY(header, "RIFF", 4);
    DSD_MEMCPY(header + 8, "WAVEfmt ", 8);
    DSD_MEMCPY(header + 36, "data", 4);
    const uint32_t riff = 36U + data_bytes;
    for (int i = 0; i < 4; i++) {
        header[4 + i] = (uint8_t)(riff >> (8 * i));
        header[16 + i] = (uint8_t)(16U >> (8 * i));
        header[24 + i] = (uint8_t)(rate >> (8 * i));
        header[28 + i] = (uint8_t)((rate * 2U) >> (8 * i));
        header[40 + i] = (uint8_t)(data_bytes >> (8 * i));
    }
    header[20] = 1U; /* PCM */
    header[22] = 1U; /* mono */
    header[32] = 2U; /* block align */
    header[34] = 16U;
    int rc = fwrite(header, 1, sizeof header, fp) == sizeof header ? 0 : -1;
    for (uint32_t i = 0; rc == 0 && i < data_bytes; i++) {
        rc = fputc(0, fp) == EOF ? -1 : 0;
    }
    if (fclose(fp) != 0) {
        rc = -1;
    }
    return rc;
}

static int
capture_kept(const char* path) {
    char buf[64] = {0};
    FILE* fp = dsd_fopen_private(path, "rb");
    if (!fp) {
        return 0;
    }
    const size_t n = fread(buf, 1, sizeof buf - 1U, fp);
    (void)fclose(fp);
    return n == sizeof k_capture - 1U && memcmp(buf, k_capture, n) == 0;
}

/* A signal taken after the run's boundary and before its reset of the exit flag still stops the run: its start hook
   is never called and its -c capture is left as it was. */
static void
test_signal_during_the_reset_stops_the_run(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_signal_stop_reset") != 0) {
        check("reset: temp working directory", 0);
        return;
    }
    FILE* cap = dsd_fopen_private("cap.bin", "wb");
    const int cap_ok = cap != NULL && fputs(k_capture, cap) >= 0;
    check("reset: fixtures", cap != NULL && fclose(cap) == 0 && cap_ok && write_silent_wav("in.wav", 480U) == 0);
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* state = (dsd_state*)calloc(1, sizeof *state);
    static const char* const extra[] = {"-c", "cap.bin", NULL};
    if (opts != NULL && state != NULL && configure(opts, state, "in.wav", extra) == 0) {
        atomic_store(&g_ends, 0);
        int starts = 0;
        const dsd_engine_lifecycle_hooks hooks = {.start = count_start, .context = &starts};
        dsd_exitflag_store(0);
        g_signal_at_socket_init = 1;
        (void)dsd_engine_run_with_lifecycle(opts, state, &hooks);
        g_signal_at_socket_init = 0;
        check("reset: the signal came", ends() == 0);
        check("reset: the run stopped before its start hook", starts == 0);
        check("reset: the capture kept its bytes", capture_kept("cap.bin"));
        freeState(state);
    } else {
        check("reset: configures", 0);
    }
    free(state);
    free(opts);
    dsd_exitflag_store(0);
    (void)remove("cap.bin");
    (void)remove("in.wav");
    check("reset: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}
#endif

int
main(void) {
    dsd_engine_test_set_signal_end(record_end);
    test_second_signal_ends_the_process();
    test_only_signals_count();
    test_no_termination_outside_a_run();
    test_signals_together_stop_once();
    test_each_run_counts_its_own_signals();
#ifdef DSD_NEO_TEST_SOCKET_INIT_WRAP
    test_signal_during_the_reset_stops_the_run();
#endif
    dsd_engine_test_set_signal_end(NULL);
    dsd_engine_test_signal_reset(0);
    dsd_exitflag_store(0);
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d signal stop check(s) failed\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "ENGINE_SIGNAL_STOP: OK\n");
    return 0;
}
