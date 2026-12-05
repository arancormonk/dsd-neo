// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The order of dsd_engine_cleanup() around the receiver (issue #979). The radio stream is stopped and destroyed before
 * the rdio upload queue is drained, which can wait on the network with no bound: a host that ends its process soon
 * after a stop must not leave the receiver running behind the uploads. What the session wrote is final before the
 * receiver's close, as it was: the recording journal is closed (a recording still waiting for its row is unlinked)
 * and the session's output files are closed when the stream's stop begins.
 *
 * The stream's stop and destroy and the upload shutdown are stood in for through GNU ld --wrap, which records their
 * order and looks at the session from inside the stop.
 */

#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/file_compat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "test_support.h"
#include "wav_journal.h"

static int g_failures;

static void
expect(const char* what, int ok) {
    if (!ok) {
        g_failures++;
        DSD_FPRINTF(stderr, "FAIL: %s\n", what);
    }
}

/* The session under cleanup, for the stand-ins, and what they saw. */
static dsd_opts* g_opts;
static char g_journal_path[DSD_TEST_PATH_MAX];
static int g_calls;        /* stand-ins called so far */
static int g_stop_at;      /* the stream's stop, as the nth call (1-based); 0: never */
static int g_destroy_at;   /* the stream's destroy */
static int g_uploads_at;   /* the upload queue's first shutdown */
static int g_uploads;      /* how often the upload queue was shut down */
static int g_outputs_open; /* the session's output file was still open when the stop began */
static int g_journal_on;   /* the journal was still being written then */
static int g_unlinked;     /* the pending recording was unlinked in the journal by then */
static const char* const k_pending_id = "0123456789ABCDEF-7";
static const char* const k_output_name = "capture.bin";

/* Whether the journal file holds an `unlink` record of the pending recording. */
static int
journal_unlinked_pending(void) {
    FILE* f = dsd_fopen_private(g_journal_path, "rb");
    if (!f) {
        return 0;
    }
    char line[1024];
    int found = 0;
    while (fgets(line, (int)sizeof(line), f)) {
        if (strstr(line, "\"type\":\"unlink\"") && strstr(line, k_pending_id)) {
            found = 1;
        }
    }
    (void)fclose(f);
    return found;
}

// GNU ld --wrap requires these exact external symbol names.
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_rtl_stream_stop(RtlSdrContext* ctx);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_rtl_stream_destroy(RtlSdrContext* ctx);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __wrap_dsd_rdio_upload_shutdown(void);

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_rtl_stream_stop(RtlSdrContext* ctx) {
    (void)ctx;
    g_stop_at = ++g_calls;
    g_outputs_open = g_opts->symbol_out_f != NULL;
    g_journal_on = dsd_wav_journal_state_get() == DSD_WAV_JOURNAL_ON;
    g_unlinked = journal_unlinked_pending();
    return 0;
}

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_rtl_stream_destroy(RtlSdrContext* ctx) {
    (void)ctx;
    g_destroy_at = ++g_calls;
    return 0;
}

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_rdio_upload_shutdown(void) {
    ++g_calls;
    if (g_uploads++ == 0) {
        g_uploads_at = g_calls;
    }
}

int
main(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_engine_cleanup_order") != 0) {
        DSD_FPRINTF(stderr, "could not enter a temp directory\n");
        return 1;
    }
    /* dsd_state is multi-megabyte; keep it off the stack. */
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        DSD_FPRINTF(stderr, "alloc-failed: runtime\n");
        free(opts);
        free(state);
        (void)dsd_test_temp_cwd_leave(&cwd);
        return 1;
    }
    initOpts(opts);
    initState(state);
    g_opts = opts;

    /* A session with a radio stream, an open output file and a recording still waiting for its row. The stream
     * context is never dereferenced here: its stop and destroy are the stand-ins above. */
    static char stream_stand_in;
    opts->rtl_started = 1;
    state->rtl_ctx = (struct RtlSdrContext*)(void*)&stream_stand_in;
    opts->symbol_out_f = dsd_fopen_private(k_output_name, "wb");
    expect("the output file opened", opts->symbol_out_f != NULL);
    (void)DSD_SNPRINTF(g_journal_path, sizeof(g_journal_path), "%s", "recordings.journal");
    expect("the journal opened", dsd_wav_journal_open(g_journal_path) == 0);
    wav_journal_publish_record rec;
    DSD_MEMSET(&rec, 0, sizeof(rec));
    rec.id = k_pending_id;
    rec.path = "call.wav";
    rec.dir = "";
    rec.owner.kind = DSD_WAV_OWNER_PENDING;
    rec.owner.slot = 0;
    rec.owner.epoch = 3;
    wav_journal_publish(&rec);
    expect("the recording is pending, not unlinked yet", !journal_unlinked_pending());

    dsd_engine_cleanup(opts, state);

    expect("the stream was stopped", g_stop_at > 0);
    expect("the stream was destroyed after its stop", g_destroy_at > g_stop_at);
    /* Once, and only after the destroy: a drain before the radio's close as well would hold the receiver running. */
    expect("the upload queue was shut down once", g_uploads == 1);
    expect("the upload queue was drained after the stream was destroyed", g_uploads_at > g_destroy_at);
    expect("the output file was closed before the stream's stop", !g_outputs_open);
    expect("the journal was closed before the stream's stop", !g_journal_on);
    expect("the pending recording was unlinked before the stream's stop", g_unlinked);
    expect("the stream context is gone", state->rtl_ctx == NULL);

    /* What initState() allocated beyond the struct, which dsd_engine_cleanup() leaves to its caller. */
    freeState(state);
    free(opts);
    free(state);
    /* Everything the session wrote: the output file and the journal. The directory goes only when it is empty. */
    (void)remove(k_output_name);
    (void)remove(g_journal_path);
    expect("the temp directory was left empty and removed", dsd_test_temp_cwd_leave(&cwd) == 0);
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d expectation(s) failed\n", g_failures);
        return 1;
    }
    return 0;
}
