// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief --p25-bandplan-export is written only by a run that processed its input (issue #1023, B3 and B7).
 *
 * A run that ends before it processed anything (its input does not open) has learned nothing, so it does not replace
 * the export, even when an imported band plan (--p25-bandplan) gives it rows; the same run on an input it processes does
 * (the control). A processed run that learned nothing and imported nothing says so once, from the exporter.
 */

#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/log.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

#ifndef DSD_NEO_TEST_EXAMPLES_DIR
#error "DSD_NEO_TEST_EXAMPLES_DIR must name examples/"
#endif

static int g_failures = 0;

static void
check(const char* label, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_failures++;
    }
}

static int
write_text(const char* path, const char* text) {
    FILE* fp = dsd_fopen_private(path, "wb");
    if (!fp) {
        return -1;
    }
    const size_t len = strlen(text);
    const int ok = fwrite(text, 1, len, fp) == len;
    return fclose(fp) == 0 && ok ? 0 : -1;
}

/* The file's text (at most @p cap - 1 bytes), or "" when it cannot be read. */
static const char*
read_text(const char* path, char* buf, size_t cap) {
    buf[0] = '\0';
    FILE* fp = dsd_fopen_existing_regular_file(path, "rb");
    if (fp) {
        const size_t n = fread(buf, 1, cap - 1U, fp);
        buf[n] = '\0';
        (void)fclose(fp);
    }
    return buf;
}

static int
holds_text(const char* path, const char* text) {
    char buf[4096];
    return strcmp(read_text(path, buf, sizeof buf), text) == 0;
}

static int
path_exists(const char* path) {
    dsd_stat_t st;
    return dsd_stat_path(path, &st) == 0;
}

/* A 16-bit mono WAV of @p frames silent samples at 48 kHz. */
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

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
} session;

static session
session_new(void) {
    session s;
    s.opts = (dsd_opts*)calloc(1, sizeof(*s.opts));
    s.state = (dsd_state*)calloc(1, sizeof(*s.state));
    if (s.opts != NULL && s.state != NULL) {
        initOpts(s.opts);
        initState(s.state);
    }
    return s;
}

static void
session_free(session* s) {
    if (s->state != NULL) {
        freeState(s->state);
    }
    free(s->state);
    free(s->opts);
    s->state = NULL;
    s->opts = NULL;
}

/* The bootstrap of the NULL-terminated @p args (after "dsd-neo") on @p s, as the CLI and the Android host make it. */
static int
bootstrap(const session* s, const char* const* args) {
    static char storage[24][DSD_TEST_PATH_MAX];
    char* argv[25];
    int argc = 0;
    DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", "dsd-neo");
    argv[argc] = storage[argc];
    argc++;
    for (int i = 0; args[i] != NULL && argc < 24; i++) {
        DSD_SNPRINTF(storage[argc], sizeof storage[argc], "%s", args[i]);
        argv[argc] = storage[argc];
        argc++;
    }
    argv[argc] = NULL;
    int exit_rc = 0;
    dsd_exitflag_store(0);
    return dsd_runtime_bootstrap(argc, argv, s->opts, s->state, NULL, &exit_rc);
}

static int g_bandplan_empty_warnings = 0;
static int g_bandplan_nothing_warnings = 0;

static void
count_bandplan_warnings(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (strstr(text, "no identifier has been learned yet") != NULL) {
        g_bandplan_empty_warnings++;
    }
    if (strstr(text, "wrote nothing") != NULL) {
        g_bandplan_nothing_warnings++;
    }
}

/* --p25-bandplan-export: a run whose input never opened does not replace the export, though the imported band plan
   gives it rows; the same run on an input it processes does (the control). A processed run that learned nothing and
   imported nothing says so once. */
static void
test_bandplan_export_needs_a_processed_run(void) {
    dsd_test_temp_cwd cwd;
    if (dsd_test_temp_cwd_enter(&cwd, "dsdneo_output_activation_bandplan") != 0) {
        check("temp working directory", 0);
        return;
    }
    /* No config, override or API setting of the caller's: the processed run would autosave over their config. Without
       that, nothing runs. */
    if (dsd_test_isolate_env(cwd.dir) != 0) {
        check("isolated environment", 0);
        (void)dsd_test_temp_cwd_leave(&cwd);
        return;
    }
    static const char k_export[] = "an earlier export\n";
    check("fixtures", write_silent_wav("in.wav", 480U) == 0 && write_text("export.csv", k_export) == 0);
    static const char k_plan[] = DSD_NEO_TEST_EXAMPLES_DIR "/p25_bandplan.csv";
    for (int processed = 0; processed < 2; processed++) {
        session s = session_new();
        const char* const args[] = {"-i",
                                    processed ? "in.wav" : "missing.wav",
                                    "-o",
                                    "null",
                                    "--p25-bandplan",
                                    k_plan,
                                    "--p25-bandplan-export",
                                    "export.csv",
                                    NULL};
        check("export: configure", s.opts != NULL && bootstrap(&s, args) == DSD_BOOTSTRAP_CONTINUE);
        if (s.opts != NULL) {
            const int rc = dsd_engine_run_with_lifecycle(s.opts, s.state, NULL);
            if (processed) {
                check("export: the processed run ends cleanly", rc == 0);
                /* A readable plan holding the identifiers the import seeded, not merely a file the sentinel left (line
                   ends not compared: the exporter writes text). */
                char got[4096];
                read_text("export.csv", got, sizeof got);
                check("export: the processed run replaces the export with the imported identifiers",
                      strstr(got, "iden,base_hz,spacing_hz,type,tx_offset_hz,bandwidth_hz,wacn,sysid") == got
                          && strstr(got, "0,851006250,6250,1,-45000000,12500,,") != NULL
                          && strstr(got, "1,762006250,6250,1,-30000000,12500,,") != NULL
                          && strstr(got, k_export) == NULL);
            } else {
                check("export: the unprocessed run fails", rc != 0);
                check("export: the unprocessed run leaves the export as it was", holds_text("export.csv", k_export));
            }
        }
        session_free(&s);
    }

    session s = session_new();
    static const char* const empty_args[] = {"-i", "in.wav", "-o", "null", "--p25-bandplan-export", "new.csv", NULL};
    check("export: configure with nothing to export",
          s.opts != NULL && bootstrap(&s, empty_args) == DSD_BOOTSTRAP_CONTINUE);
    if (s.opts != NULL) {
        g_bandplan_empty_warnings = 0;
        g_bandplan_nothing_warnings = 0;
        dsd_neo_log_set_tap(count_bandplan_warnings, NULL);
        check("export: the run with nothing learned ends cleanly",
              dsd_engine_run_with_lifecycle(s.opts, s.state, NULL) == 0);
        dsd_neo_log_set_tap(NULL, NULL);
        check("export: an empty plan is said once", g_bandplan_empty_warnings == 1 && g_bandplan_nothing_warnings == 0);
        check("export: an empty plan writes no file", !path_exists("new.csv"));
    }
    session_free(&s);
    (void)remove("new.csv"); /* only there when the check above failed */
    (void)remove("export.csv");
    (void)remove("in.wav");
    check("export: nothing else left in the folder", dsd_test_temp_cwd_leave(&cwd) == 0);
}

int
main(void) {
    test_bandplan_export_needs_a_processed_run();
    if (g_failures != 0) {
        DSD_FPRINTF(stderr, "%d band plan export check(s) failed\n", g_failures);
        return 1;
    }
    DSD_FPRINTF(stderr, "ENGINE_BANDPLAN_EXPORT_GATE: OK\n");
    return 0;
}
