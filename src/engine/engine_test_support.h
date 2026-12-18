// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#ifndef DSD_NEO_SRC_ENGINE_ENGINE_TEST_SUPPORT_H_
#define DSD_NEO_SRC_ENGINE_ENGINE_TEST_SUPPORT_H_

#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/state_fwd.h>

/* The live loop's synced-frames pass, run on the sync in state->synctype until it drops, as live_scanner_main_loop()
   runs it after a hunt found sync: for tests that stand in for the hunt (getFrameSync()) and the frame decoder
   (processFrame()). */
void dsd_engine_test_process_synced_frames(dsd_opts* opts, dsd_state* state);

/* Up to @p max_passes passes of the live loop (live_scanner_main_loop()'s own pass), fewer once the exit flag is set:
   for tests that run the real hunt, symbol reader and interruption routing over scripted inputs (issue #834). */
void dsd_engine_test_live_scanner_run(dsd_opts* opts, dsd_state* state, int max_passes);

/* Called on the decoder thread right after a run opened its outputs (engine_activate_outputs()), before the run reads
   its first input (playback: before the first file that plays commits): the point where a test sees what the start
   opened. NULL removes it. The count is how many runs in this process opened their outputs (issue #1023). */
typedef void (*dsd_engine_test_outputs_observer)(dsd_opts* opts, dsd_state* state, void* context);
void dsd_engine_test_set_outputs_observer(dsd_engine_test_outputs_observer fn, void* context);
unsigned dsd_engine_test_outputs_activations(void);

/* The engine's interrupt-signal handler (dsd_engine_signal_handler()), called directly with @p sgnl, no signal sent:
   the first call raises the exit flag, a later one calls the process-ending action while a run owns the handlers.
   dsd_engine_test_set_signal_end() replaces that action (NULL restores the real one: the default action, raised
   again); dsd_engine_test_signal_reset() forgets the signals taken, as a run's boundary does, and sets whether a run
   owns the handlers (@p run_owns). */
void dsd_engine_test_signal(int sgnl);
void dsd_engine_test_set_signal_end(void (*end)(int sgnl));
void dsd_engine_test_signal_reset(int run_owns);

#endif
