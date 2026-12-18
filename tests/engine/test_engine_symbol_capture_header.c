// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A symbol capture input (-i file.bin) whose DSDNSYM2 header the reader cannot use refuses the run's start (issue
 * #1023): an unsupported version, an unsupported record size or a header cut short. The header used to be checked at
 * the first symbol read, after the frontends had started, and the run ended with exit status 0. Now the engine's
 * setup checks it on the input it has just opened, so the start hook is never called, nothing is read, the run
 * returns 1 and the input failure is a file's. A headerless (legacy) capture and a valid soft capture still decode
 * every symbol they hold.
 */

#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_env.h"
#include "test_support.h"

enum {
    CAPTURE_SYMBOLS = 240,
    CAPTURE_BYTES_MAX = DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE + CAPTURE_SYMBOLS * DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE,
};

typedef struct {
    int start_calls;
    int stop_calls;
} hook_counts;

static int
count_start(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    ((hook_counts*)context)->start_calls++;
    return 0;
}

static void
count_stop(dsd_opts* opts, dsd_state* state, void* context) {
    (void)opts;
    (void)state;
    ((hook_counts*)context)->stop_calls++;
}

typedef struct {
    unsigned char bytes[CAPTURE_BYTES_MAX];
    size_t len;
} capture_bytes;

static void
put_soft_header(capture_bytes* cap, uint8_t version, uint8_t record_size, size_t len) {
    unsigned char header[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE];
    DSD_MEMSET(header, 0, sizeof header);
    DSD_MEMCPY(header, DSD_SYMBOL_CAPTURE_SOFT_MAGIC, 8);
    header[8] = version;
    header[9] = record_size;
    DSD_MEMCPY(cap->bytes, header, len);
    cap->len = len;
}

/* A soft record of dibit @p dibit at its nominal level, little-endian, as the writer stores it. */
static void
put_soft_record(capture_bytes* cap, uint8_t dibit) {
    static const uint32_t kLevelBits[4] = {0x3F800000u, 0x40400000u, 0xBF800000u, 0xC0400000u}; /* 1, 3, -1, -3 */
    unsigned char* record = cap->bytes + cap->len;
    DSD_MEMSET(record, 0, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE);
    record[0] = dibit;
    record[1] = 200;
    for (int i = 0; i < 4; i++) {
        record[6 + i] = (unsigned char)((kLevelBits[dibit & 3U] >> (8 * i)) & 0xFFu);
    }
    cap->len += DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE;
}

static int
write_capture(const capture_bytes* cap, char* path, size_t path_size) {
    int fd = dsd_test_mkstemp(path, path_size, "dsdneo_symcap_hdr");
    if (fd < 0) {
        return -1;
    }
    FILE* file = dsd_test_fdopen(fd, "wb");
    if (file == NULL) {
        (void)dsd_close(fd);
        (void)remove(path);
        return -1;
    }
    const size_t wrote = fwrite(cap->bytes, 1, cap->len, file);
    if (fclose(file) != 0 || wrote != cap->len) {
        (void)remove(path);
        return -1;
    }
    /* The engine opens a symbol capture by its .bin extension. */
    char bin_path[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(bin_path, sizeof bin_path, "%s.bin", path);
    (void)remove(bin_path);
    if (rename(path, bin_path) != 0) {
        (void)remove(path);
        return -1;
    }
    DSD_SNPRINTF(path, path_size, "%s", bin_path);
    return 0;
}

typedef struct {
    int rc;
    hook_counts hooks;
    uint32_t symbols_read;
    uint32_t soft_records;
    int format;
    int input_processed;
    dsd_input_failure failure;
    int symbolfile_open;
    char err[4096];
    /* The first error the run logged, as formatted: stderr gets it after the logger's ASCII fallback, which would
       change a path's non-ASCII characters. */
    char logged[4096];
} run_result;

static int
run_capture(const capture_bytes* cap, char* path, size_t path_size, run_result* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    if (write_capture(cap, path, path_size) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not write the capture\n");
        return -1;
    }
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(opts);
        free(state);
        (void)remove(path);
        return -1;
    }
    initOpts(opts);
    initState(state);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", path);
    DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "null");
    opts->audio_out_type = 9;

    dsd_test_capture_stderr cap_err;
    const int capturing = dsd_test_capture_stderr_begin(&cap_err, "dsdneo_symcap_hdr_err") == 0;
    const dsd_engine_lifecycle_hooks hooks = {.start = count_start, .stop = count_stop, .context = &out->hooks};
    dsd_neo_log_capture_error(out->logged, sizeof out->logged);
    out->rc = dsd_engine_run_with_lifecycle(opts, state, &hooks);
    dsd_neo_log_capture_error(NULL, 0);
    if (capturing) {
        (void)dsd_test_capture_stderr_end(&cap_err);
        (void)dsd_test_capture_stderr_read(&cap_err, out->err, sizeof out->err);
    }

    out->symbols_read = state->symbolcnt;
    out->soft_records = state->symbol_replay_soft_records;
    out->format = state->symbol_replay_format;
    out->input_processed = dsd_input_processing_started();
    dsd_input_failure_get(&out->failure);
    out->symbolfile_open = opts->symbolfile != NULL;
    if (opts->symbolfile != NULL) {
        fclose(opts->symbolfile);
        opts->symbolfile = NULL;
    }
    freeState(state);
    free(state);
    free(opts);
    (void)remove(path);
    return capturing ? 0 : -1;
}

static int
expect(int cond, const char* label, const char* what, const run_result* r) {
    if (cond) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL: %s: %s (rc %d, start %d, stop %d, symbols %u, soft %u)\n%s\n", label, what, r->rc,
                r->hooks.start_calls, r->hooks.stop_calls, (unsigned)r->symbols_read, (unsigned)r->soft_records,
                r->err);
    return 1;
}

/* A recognized header the reader cannot use: the start is refused before anything runs. */
static int
check_refused(const capture_bytes* cap, const char* label) {
    char path[DSD_TEST_PATH_MAX];
    run_result r;
    if (run_capture(cap, path, sizeof path, &r) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: run could not be set up\n", label);
        return 1;
    }
    char message[DSD_TEST_PATH_MAX + 64];
    DSD_SNPRINTF(message, sizeof message, "Unsupported symbol capture header in %s", path);
    int rc = 0;
    rc |= expect(r.rc == 1, label, "the run fails", &r);
    rc |= expect(r.hooks.start_calls == 0, label, "the start hook is never called", &r);
    rc |= expect(r.hooks.stop_calls == 0, label, "the stop hook is never called", &r);
    rc |= expect(r.symbols_read == 0U, label, "no symbol is read", &r);
    rc |= expect(r.soft_records == 0U, label, "no record is read", &r);
    rc |= expect(r.input_processed == 0, label, "the input is never processed", &r);
    rc |= expect(r.failure.kind == DSD_INPUT_FAILURE_FILE, label, "the input failure is a file's", &r);
    rc |= expect(!r.symbolfile_open, label, "the capture is closed", &r);
    rc |= expect(strstr(r.logged, message) == r.logged, label, "the refusal is logged as an error naming the capture",
                 &r);
    rc |=
        expect(strstr(r.err, "Unsupported symbol capture header in ") != NULL, label, "the refusal reaches stderr", &r);
    return rc;
}

/* A capture the reader takes: the run starts and reads every symbol it holds. */
static int
check_decodes(const capture_bytes* cap, int format, uint32_t soft_records, const char* label) {
    char path[DSD_TEST_PATH_MAX];
    run_result r;
    if (run_capture(cap, path, sizeof path, &r) != 0) {
        DSD_FPRINTF(stderr, "FAIL: %s: run could not be set up\n", label);
        return 1;
    }
    int rc = 0;
    rc |= expect(r.rc == 0, label, "the run succeeds", &r);
    rc |= expect(r.hooks.start_calls == 1, label, "the start hook is called once", &r);
    rc |= expect(r.hooks.stop_calls == 1, label, "the stop hook is called once", &r);
    rc |= expect(r.symbols_read >= (uint32_t)CAPTURE_SYMBOLS, label, "every symbol is read", &r);
    rc |= expect(r.soft_records == soft_records, label, "every soft record is read", &r);
    rc |= expect(r.format == format, label, "the capture's format is the one probed", &r);
    rc |= expect(r.input_processed == 1, label, "the input is processed", &r);
    rc |= expect(r.failure.kind == DSD_INPUT_FAILURE_NONE, label, "no input failure", &r);
    rc |= expect(strstr(r.err, "Unsupported symbol capture header") == NULL, label, "no refusal", &r);
    rc |= expect(strstr(r.err, "Error reading symbol capture") == NULL, label, "no read error", &r);
    return rc;
}

/* dsd_test_isolate_env() leaves no variable the decoder would read as a DSD_NEO_* override: one with a name longer
   than most, and on Windows, whose C library looks names up case-insensitively, one in mixed case. */
static int
check_isolation_removes_overrides(void) {
    char long_name[300];
    DSD_MEMSET(long_name, 'X', sizeof long_name);
    DSD_MEMCPY(long_name, "DSD_NEO_", 8U);
    long_name[sizeof long_name - 1U] = '\0';
    if (dsd_test_setenv("DSD_NEO_TEST_ISOLATION", "1", 1) != 0 || dsd_test_setenv(long_name, "1", 1) != 0) {
        return -1;
    }
#if DSD_PLATFORM_WIN_NATIVE
    if (dsd_test_setenv("dsd_Neo_Test_Isolation_Mixed", "1", 1) != 0) {
        return -1;
    }
#endif
    char scratch[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(scratch, sizeof scratch, "dsdneo_isolation_check") == NULL) {
        return -1;
    }
    const int rc = dsd_test_isolate_env(scratch);
    (void)dsd_test_rmdir(scratch);
    if (rc != 0 || getenv("DSD_NEO_TEST_ISOLATION") != NULL || getenv(long_name) != NULL
        || getenv("DSD_NEO_TEST_ISOLATION_MIXED") != NULL) {
        DSD_FPRINTF(stderr, "FAIL: dsd_test_isolate_env() left a DSD_NEO_* variable\n");
        return -1;
    }
    return 0;
}

int
main(void) {
    int rc = 0;
    static capture_bytes cap;

    /* No config, override or API setting of the caller's reaches the runs; without that, nothing runs. */
    char home[DSD_TEST_PATH_MAX];
    if (dsd_test_mkdtemp(home, sizeof home, "dsdneo_symcap_home") == NULL) {
        DSD_FPRINTF(stderr, "FAIL: isolated home folder\n");
        return 1;
    }
    if (check_isolation_removes_overrides() != 0 || dsd_test_isolate_env(home) != 0) {
        DSD_FPRINTF(stderr, "FAIL: isolated environment\n");
        (void)dsd_test_rmdir(home);
        return 1;
    }

    put_soft_header(&cap, 3U, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE);
    put_soft_record(&cap, 1U);
    rc |= check_refused(&cap, "unsupported version");

    put_soft_header(&cap, 2U, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE + 1U, DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE);
    put_soft_record(&cap, 1U);
    rc |= check_refused(&cap, "unsupported record size");

    put_soft_header(&cap, 2U, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, 8U);
    rc |= check_refused(&cap, "header of the magic alone");

    put_soft_header(&cap, 2U, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE - 1U);
    rc |= check_refused(&cap, "header one byte short");

    /* Controls: a headerless capture of dibits and a soft capture both decode as before. */
    cap.len = 0;
    for (int i = 0; i < CAPTURE_SYMBOLS; i++) {
        cap.bytes[cap.len++] = (unsigned char)((i * 7) & 3);
    }
    rc |= check_decodes(&cap, DSD_SYMBOL_REPLAY_FORMAT_LEGACY, 0U, "legacy capture");

    put_soft_header(&cap, 2U, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE);
    for (int i = 0; i < CAPTURE_SYMBOLS; i++) {
        put_soft_record(&cap, (uint8_t)((i * 7) & 3));
    }
    rc |= check_decodes(&cap, DSD_SYMBOL_REPLAY_FORMAT_SOFT, (uint32_t)CAPTURE_SYMBOLS, "soft capture");

    if (dsd_test_rmdir(home) != 0) {
        DSD_FPRINTF(stderr, "FAIL: the isolated home folder holds files the runs left\n");
        rc |= 1;
    }
    if (rc == 0) {
        DSD_FPRINTF(stderr, "ENGINE_SYMBOL_CAPTURE_HEADER: OK\n");
    }
    return rc;
}
