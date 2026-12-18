// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief A configured session that never runs opens no output, and its release leaves none open (#782 gate r2 H3,
 * issue #1023).
 *
 * The Android host configures a session (dsd_runtime_bootstrap()), and can then give it up before nativeRun():
 * DecoderService retires a start that a newer one superseded, a configure fails part way, or the service frees the
 * options. The bootstrap only records the outputs the options ask for (-c, -w, -6, -d, -P): a run opens them when it
 * starts (issue #1023), so the configure opens and creates nothing, and an existing file keeps its bytes. The release
 * still closes whatever stream the options hold (a host can attach one by hand, a run can leave one): with real handles
 * attached, dsd_engine_release_outputs() as the host's discard calls it closes every stream: the pointers are
 * cleared, the symbol header reached the file, no per-call WAV is left in the -7 folder and the directory can be
 * removed (which an open file prevents on Windows), and on Linux the process holds no more descriptors than before. It
 * also drops the run's requests (the capture request and the slot retry bits).
 */

#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

#if defined(__linux__)
#include <dirent.h>
#endif

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", tag);
        return 1;
    }
    return 0;
}

/* The descriptors the process holds, or -1 where that cannot be read. */
static int
open_descriptor_count(void) {
#if defined(__linux__)
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) {
        return -1;
    }
    int count = 0;
    while (readdir(dir) != NULL) {
        count++;
    }
    (void)closedir(dir);
    return count;
#else
    return -1;
#endif
}

static long
file_size(const char* path) {
    FILE* fp = dsd_fopen_private(path, "rb");
    if (!fp) {
        return -1;
    }
    long size = -1;
    if (fseek(fp, 0, SEEK_END) == 0) {
        size = ftell(fp);
    }
    (void)fclose(fp);
    return size;
}

static int
new_session(dsd_opts** opts_out, dsd_state** state_out) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return -1;
    }
    initOpts(opts);
    initState(state);
    *opts_out = opts;
    *state_out = state;
    return 0;
}

static void
free_session(dsd_opts* opts, dsd_state* state) {
    freeState(state);
    free(opts);
    free(state);
}

static int
write_bytes(const char* path, const char* bytes) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    const size_t len = strlen(bytes);
    const int ok = fwrite(bytes, 1, len, fp) == len;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

static int
path_exists(const char* path) {
    dsd_stat_t st;
    return dsd_stat_path(path, &st) == 0;
}

/* -c, -w, -6 and -d: the configure records them and opens or creates nothing; real handles attached afterwards are
   closed by the release, twice over harmlessly. */
static int
static_outputs_close(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    char symbols[DSD_TEST_PATH_MAX];
    char wav[DSD_TEST_PATH_MAX];
    char raw[DSD_TEST_PATH_MAX];
    char mbe[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_release_static")
        || dsd_test_path_join(symbols, sizeof symbols, dir, "symbols.bin") != 0
        || dsd_test_path_join(wav, sizeof wav, dir, "static.wav") != 0
        || dsd_test_path_join(raw, sizeof raw, dir, "raw.wav") != 0
        || dsd_test_path_join(mbe, sizeof mbe, dir, "mbe") != 0) {
        return expect_true("temp paths", 0);
    }
    static const char k_saved[] = "an earlier capture, longer than a symbol header";
    static const char k_raw[] = "not a WAV: kept as it is";
    if (write_bytes(symbols, k_saved) != 0 || write_bytes(raw, k_raw) != 0) {
        return expect_true("fixtures", 0);
    }
    const int before = open_descriptor_count();
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (new_session(&opts, &state) != 0) {
        return expect_true("alloc", 0);
    }
    char* argv[] = {"dsd-neo", "-i", "-", "-c", symbols, "-w", wav, "-6", raw, "-d", mbe, NULL};
    int exit_rc = 1;
    rc |= expect_true("the static outputs configure",
                      dsd_runtime_bootstrap(11, argv, opts, state, NULL, &exit_rc) == DSD_BOOTSTRAP_CONTINUE);
    rc |= expect_true("the configure opens none of them",
                      opts->symbol_out_f == NULL && opts->wav_out_f == NULL && opts->wav_out_raw == NULL);
    rc |= expect_true("the configure records the capture for the run", opts->symbol_out_open_at_start == 1);
    rc |= expect_true("the capture keeps its bytes", file_size(symbols) == (long)(sizeof k_saved - 1U));
    rc |= expect_true("the raw WAV keeps its bytes", file_size(raw) == (long)(sizeof k_raw - 1U));
    rc |= expect_true("no static WAV is created", !path_exists(wav));
    rc |= expect_true("no MBE folder is created", !path_exists(mbe));

    /* Real streams, as a run or a host leaves them: the release closes each. */
    rc |= expect_true("a capture opens", openSymbolOutFile(opts, state) == 0);
    openWavOutFileLR(opts, state);
    openWavOutFileRaw(opts, state);
    rc |= expect_true("all three are open",
                      opts->symbol_out_f != NULL && opts->wav_out_f != NULL && opts->wav_out_raw != NULL);
    dsd_engine_release_outputs(opts, state);
    rc |= expect_true("the release closes them",
                      opts->symbol_out_f == NULL && opts->wav_out_f == NULL && opts->wav_out_raw == NULL);
    rc |= expect_true("the release drops the capture request", opts->symbol_out_open_at_start == 0);
    rc |= expect_true("the symbol header reached its file", file_size(symbols) == 16);
    dsd_engine_release_outputs(opts, state);
    rc |= expect_true("a second release finds nothing", opts->symbol_out_f == NULL && opts->wav_out_f == NULL);
    free_session(opts, state);
    if (before >= 0) {
        rc |= expect_true("no descriptor stays open", open_descriptor_count() == before);
    }
    static const char* const kFiles[] = {"symbols.bin", "static.wav", "raw.wav", NULL};
    rc |= expect_true("the directory can be removed", dsd_test_remove_temp_dir(dir, kFiles) == 0);
    return rc;
}

/* -P: the configure only selects per-call mode; the slot files open at the run's start, so none is left behind. */
static int
per_call_outputs_close(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_release_per_call")) {
        return expect_true("temp dir", 0);
    }
    const int before = open_descriptor_count();
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (new_session(&opts, &state) != 0) {
        return expect_true("alloc", 0);
    }
    char* argv[] = {"dsd-neo", "-i", "-", "-7", dir, "-P", NULL};
    int exit_rc = 1;
    rc |= expect_true("the per-call outputs configure",
                      dsd_runtime_bootstrap(6, argv, opts, state, NULL, &exit_rc) == DSD_BOOTSTRAP_CONTINUE);
    rc |= expect_true("the configure selects per-call mode", opts->dmr_stereo_wav == 1);
    rc |= expect_true("the configure opens no slot", opts->wav_out_f == NULL && opts->wav_out_fR == NULL);

    /* Retry bits alone open a slot at a call's end: the release drops them with the session. */
    opts->wav_out_reopen = 3;
    dsd_engine_release_outputs(opts, state);
    rc |= expect_true("the release closes both", opts->wav_out_f == NULL && opts->wav_out_fR == NULL);
    rc |= expect_true("the release drops the slots' retry bits", opts->wav_out_reopen == 0);
    free_session(opts, state);
    if (before >= 0) {
        rc |= expect_true("no descriptor stays open", open_descriptor_count() == before);
    }
    static const char* const kNone[] = {NULL};
    rc |= expect_true("no recording is left behind", dsd_test_remove_temp_dir(dir, kNone) == 0);
    return rc;
}

int
main(void) {
    int rc = static_outputs_close();
    rc |= per_call_outputs_close();
    if (rc == 0) {
        printf("ENGINE_RELEASE_OUTPUTS: OK\n");
    }
    return rc;
}
