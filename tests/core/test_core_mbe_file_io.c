// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-optin.performance.Padding,clang-analyzer-unix.Errno,clang-analyzer-unix.Stream)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#if defined(DSD_TEST_STREAM_FAULTS)
#define _GNU_SOURCE 1
#endif
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/analog_mode.h>
#include <dsd-neo/core/bit_packing.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/parse.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/time_format.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/dsp/speech_agc.h>
#include <dsd-neo/fec/block_codes.h>
#include <dsd-neo/fec/dmr_late_entry.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/rdio_export.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <errno.h>
#include <math.h>
#include <mbelib-neo/mbelib.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if DSD_PLATFORM_WIN_NATIVE
#include <direct.h>
#else
#include <unistd.h>
#endif
#include "core/audio/voice_chain_internal.h"
#include "core/file/mbe_file_internal.h"
#include "core/file/sdrtrunk_test_support.h"
#include "core/util/call_state_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "dsd-neo/platform/platform.h"
#include "dsd-neo/platform/posix_compat.h"
#include "speech_synth.h"
#include "test_support.h"

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_byte(const char* tag, unsigned char got, unsigned char want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%02X want 0x%02X\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u16(const char* tag, uint16_t got, uint16_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %u want %u\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u64(const char* tag, uint64_t got, uint64_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got 0x%llX want 0x%llX\n", tag, (unsigned long long)got, (unsigned long long)want);
        return 1;
    }
    return 0;
}

static int
expect_true(const char* tag, int condition) {
    if (!condition) {
        DSD_FPRINTF(stderr, "%s: condition failed\n", tag);
        return 1;
    }
    return 0;
}

static int
expect_u8_bits(const char* tag, const uint8_t* got, const uint8_t* want, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (got[i] != want[i]) {
            DSD_FPRINTF(stderr, "%s[%zu]: got %u want %u\n", tag, i, got[i], want[i]);
            return 1;
        }
    }
    return 0;
}

static int
expect_bits(const char* tag, const char* got, const char* want, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (got[i] != want[i]) {
            DSD_FPRINTF(stderr, "%s[%zu]: got %d want %d\n", tag, i, got[i], want[i]);
            return 1;
        }
    }
    return 0;
}

static int
remove_dir(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    return _rmdir(path);
#else
    return rmdir(path);
#endif
}

static char*
test_getcwd(char* buf, size_t size) {
#if DSD_PLATFORM_WIN_NATIVE
    return _getcwd(buf, (int)size);
#else
    return getcwd(buf, size);
#endif
}

static int
test_chdir(const char* path) {
#if DSD_PLATFORM_WIN_NATIVE
    return _chdir(path);
#else
    return chdir(path);
#endif
}

static int
has_suffix(const char* text, const char* suffix) {
    size_t text_len = strlen(text);
    size_t suffix_len = strlen(suffix);
    return text_len >= suffix_len && memcmp(text + text_len - suffix_len, suffix, suffix_len) == 0;
}

static int
read_file_prefix(const char* path, char* out, size_t out_size) {
    if (!path || !out || out_size == 0) {
        return 1;
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        DSD_FPRINTF(stderr, "fopen(%s) failed: %s\n", path, strerror(errno));
        return 1;
    }
    size_t n = fread(out, 1, out_size - 1, f);
    if (n == 0 && ferror(f)) {
        DSD_FPRINTF(stderr, "fread(%s) failed: %s\n", path, strerror(errno));
        fclose(f);
        return 1;
    }
    out[n] = '\0';
    fclose(f);
    return 0;
}

static int
read_file_exact(const char* path, unsigned char* out, size_t out_size, size_t* got) {
    if (!path || !out || !got) {
        return 1;
    }
    *got = 0;
    FILE* f = fopen(path, "rb");
    if (!f) {
        DSD_FPRINTF(stderr, "fopen(%s) failed: %s\n", path, strerror(errno));
        return 1;
    }
    *got = fread(out, 1, out_size, f);
    if (ferror(f)) {
        DSD_FPRINTF(stderr, "fread(%s) failed: %s\n", path, strerror(errno));
        fclose(f);
        return 1;
    }
    if (*got == out_size) {
        int extra = fgetc(f);
        if (extra != EOF) {
            DSD_FPRINTF(stderr, "%s has more than %zu bytes\n", path, out_size);
            fclose(f);
            return 1;
        }
        if (ferror(f)) {
            DSD_FPRINTF(stderr, "fgetc(%s) failed: %s\n", path, strerror(errno));
            fclose(f);
            return 1;
        }
    }
    fclose(f);
    return 0;
}

static int
read_file_bytes_prefix(const char* path, unsigned char* out, size_t want) {
    if (!path || !out || want == 0) {
        return 1;
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        DSD_FPRINTF(stderr, "fopen(%s) failed: %s\n", path, strerror(errno));
        return 1;
    }
    size_t got = fread(out, 1, want, f);
    if (got != want) {
        DSD_FPRINTF(stderr, "fread(%s) got %zu want %zu\n", path, got, want);
        fclose(f);
        return 1;
    }
    fclose(f);
    return 0;
}

/* A frame as saveAmbe2450Data() writes it: the error count, six packed bytes, then the final bit. It holds LF, CR and
 * Ctrl-Z, which a text-mode stream on Windows would expand (LF to CRLF) or read as end of file. */
static const unsigned char kBinaryProbeFrame[8] = {0x0A, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0xFF, 0x01};

static void
binary_probe_ambe_bits(char* ambe_d) {
    for (int byte = 0; byte < 6; byte++) {
        for (int bit = 0; bit < 8; bit++) {
            ambe_d[(byte * 8) + bit] = (char)((kBinaryProbeFrame[1 + byte] >> (7 - bit)) & 1U);
        }
    }
    ambe_d[48] = (char)kBinaryProbeFrame[7];
}

/* The probe frame's counts as an .amb record packs them: C0 2 and total 10 behind DSD_MBE_AMB_ERR_FLAG. A .dmb record
   keeps the total alone, the probe frame's LF. */
#define BINARY_PROBE_AMB_C0  2
#define BINARY_PROBE_AMB_ERR 0xAAU

/* The MBE file holds exactly its four-byte header, the error byte @p err and the rest of the probe frame. */
static int
expect_mbe_file_bytes(const char* label, const char* path, const char* header, unsigned char err) {
    unsigned char bytes[12];
    size_t got = 0;
    if (read_file_exact(path, bytes, sizeof bytes, &got) != 0) {
        return 1;
    }
    int ok = got == sizeof bytes && memcmp(bytes, header, 4) == 0 && bytes[4] == err
             && memcmp(bytes + 5, kBinaryProbeFrame + 1, sizeof kBinaryProbeFrame - 1U) == 0;
    return expect_true(label, ok);
}

static long
file_size_or_negative(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        DSD_FPRINTF(stderr, "fopen(%s) failed: %s\n", path, strerror(errno));
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        DSD_FPRINTF(stderr, "fseek(%s) failed: %s\n", path, strerror(errno));
        fclose(f);
        return -1;
    }
    long size = ftell(f);
    fclose(f);
    return size;
}

typedef struct {
    int count;
    char last[256];
} dir_count_ctx;

static int
count_dir_entry(const char* name, void* user) {
    dir_count_ctx* ctx = (dir_count_ctx*)user;
    ctx->count++;
    DSD_SNPRINTF(ctx->last, sizeof ctx->last, "%s", name);
    return 0;
}

static int
count_dir_files(const char* dir) {
    dir_count_ctx ctx;
    DSD_MEMSET(&ctx, 0, sizeof ctx);
    if (dsd_dir_list(dir, count_dir_entry, &ctx) != 0) {
        return -1;
    }
    return ctx.count;
}

/* Remove every regular file in dir, then dir. */
static int
remove_dir_files_cb(const char* name, void* user) {
    const char* dir = (const char*)user;
    char path[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(path, sizeof path, "%s%c%s", dir, dsd_test_path_sep(), name);
    (void)remove(path);
    return 0;
}

static void
remove_dir_tree(const char* dir) {
    (void)dsd_dir_list(dir, remove_dir_files_cb, (void*)dir);
    (void)remove_dir(dir);
}

typedef struct {
    char names[8][256];
    long sizes[8];
    int count;
    const char* dir;
} dir_files_ctx;

static int
collect_dir_file(const char* name, void* user) {
    dir_files_ctx* ctx = (dir_files_ctx*)user;
    if (ctx->count >= 8) {
        return 1;
    }
    DSD_SNPRINTF(ctx->names[ctx->count], sizeof ctx->names[0], "%s", name);
    char path[DSD_TEST_PATH_MAX * 2];
    DSD_SNPRINTF(path, sizeof path, "%s/%s", ctx->dir, name);
    ctx->sizes[ctx->count] = file_size_or_negative(path);
    ctx->count++;
    return 0;
}

/* How many files in dir end in ext, and the bytes they hold together. */
static int
count_capture_files(const char* dir, const char* ext, long* total_size) {
    dir_files_ctx ctx;
    DSD_MEMSET(&ctx, 0, sizeof ctx);
    ctx.dir = dir;
    (void)dsd_dir_list(dir, collect_dir_file, &ctx);
    int count = 0;
    long total = 0;
    for (int i = 0; i < ctx.count; i++) {
        if (has_suffix(ctx.names[i], ext)) {
            count++;
            total += ctx.sizes[i];
        }
    }
    if (total_size) {
        *total_size = total;
    }
    return count;
}

static int
expect_wav_header(const char* tag, const char* path) {
    unsigned char header[12];
    if (read_file_bytes_prefix(path, header, sizeof header) != 0) {
        return 1;
    }
    int rc = 0;
    rc |= expect_true(tag, memcmp(header, "RIFF", 4) == 0);
    rc |= expect_true(tag, memcmp(header + 8, "WAVE", 4) == 0);
    return rc;
}

static int
find_wav_rename_output_for_string_event(char* out, size_t out_size, const char* dir, const Event_History* item) {
    if (!out || out_size == 0 || !dir || !item) {
        return 0;
    }

    char datestr[9];
    char timestr[7];
    (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_DATE_COMPACT, datestr, sizeof datestr);
    (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_TIME_COMPACT, timestr, sizeof timestr);

    for (unsigned int n = 0; n <= UINT16_MAX; n++) {
        DSD_SNPRINTF(out, out_size, "%s/%s_%s_%05u_%s_%s_TGT_%s_SRC_%s.wav", dir, datestr, timestr, n,
                     item->sysid_string, item->gi == 1 ? "PRIVATE" : "GROUP", item->tgt_str, item->src_str);
        FILE* f = fopen(out, "rb");
        if (f) {
            fclose(f);
            return 1;
        }
    }
    out[0] = '\0';
    return 0;
}

static int
find_wav_rename_output_for_numeric_event(char* out, size_t out_size, const char* dir, const Event_History* item) {
    if (!out || out_size == 0 || !dir || !item) {
        return 0;
    }

    char datestr[9];
    char timestr[7];
    (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_DATE_COMPACT, datestr, sizeof datestr);
    (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_TIME_COMPACT, timestr, sizeof timestr);

    for (unsigned int n = 0; n <= UINT16_MAX; n++) {
        DSD_SNPRINTF(out, out_size, "%s/%s_%s_%05u_%s_%s_TGT_%u_SRC_%u.wav", dir, datestr, timestr, n,
                     item->sysid_string, item->gi == 1 ? "PRIVATE" : "GROUP", item->target_id, item->source_id);
        FILE* f = fopen(out, "rb");
        if (f) {
            fclose(f);
            return 1;
        }
    }
    out[0] = '\0';
    return 0;
}

static int
make_rdio_sidecar_path(const char* wav_path, char* out, size_t out_size) {
    if (!wav_path || !out || out_size == 0) {
        return 1;
    }
    int written = DSD_SNPRINTF(out, out_size, "%s", wav_path);
    if (written < 0 || (size_t)written >= out_size) {
        return 1;
    }
    char* dot = strrchr(out, '.');
    if (dot && strcmp(dot, ".wav") == 0) {
        *dot = '\0';
    }
    size_t base_len = strlen(out);
    written = DSD_SNPRINTF(out + base_len, out_size - base_len, "%s", ".json");
    return (written < 0 || (size_t)written >= out_size - base_len) ? 1 : 0;
}

static int
write_wav_test_samples(SNDFILE* wav) {
    const short samples[] = {1000, -1000, 500, -500};
    sf_count_t written = sf_write_short(wav, samples, (sf_count_t)(sizeof samples / sizeof samples[0]));
    return written == (sf_count_t)(sizeof samples / sizeof samples[0]);
}

static void
set_bits_from_bytes(char* bits, const unsigned char* bytes, size_t nbytes) {
    size_t k = 0;
    for (size_t i = 0; i < nbytes; i++) {
        for (int bit = 7; bit >= 0; bit--) {
            bits[k++] = (char)((bytes[i] >> bit) & 1u);
        }
    }
}

static int
read_bytes(FILE* f, unsigned char* out, size_t want) {
    if (fseek(f, 0, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "fseek failed\n");
        return 1;
    }
    clearerr(f);
    size_t got = fread(out, 1, want, f);
    if (got != want) {
        if (ferror(f)) {
            DSD_FPRINTF(stderr, "fread failed\n");
        } else {
            DSD_FPRINTF(stderr, "fread got %zu want %zu\n", got, want);
        }
        return 1;
    }
    return 0;
}

static int
write_sdrtrunk_json_input(FILE** out, const char* json) {
    if (!out || !json) {
        return 1;
    }
    *out = tmpfile();
    if (!*out) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        return 1;
    }
    const size_t len = strlen(json);
    if (fwrite(json, 1, len, *out) != len) {
        DSD_FPRINTF(stderr, "failed to write SDRTrunk JSON input\n");
        fclose(*out);
        *out = NULL;
        return 1;
    }
    if (fseek(*out, 0L, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "failed to rewind SDRTrunk JSON input: %s\n", strerror(errno));
        fclose(*out);
        *out = NULL;
        return 1;
    }
    return 0;
}

/* The output buffers the gain stage (dsd_voice_chain_run()) and short staging write, for a zeroed state: JSON playback
   runs it for every frame in either output format (issue #652). Each run starts them over. */
static void
prepare_gain_stage(dsd_state* state) {
    static short out_buf[100 + (160 * 512)];
    state->audio_out_buf = out_buf;
    state->audio_out_buf_p = out_buf + 100;
    state->audio_out_idx = 0;
    state->audio_out_idx2 = 0;
}

static int
run_sdrtrunk_json(const char* json, dsd_opts* opts, dsd_state* state) {
    prepare_gain_stage(state);
    FILE* in = NULL;
    if (write_sdrtrunk_json_input(&in, json) != 0) {
        return 1;
    }
    // Match openMbeInFile()'s four-byte cookie probe, including compact JSON.
    if (fseek(in, 4L, SEEK_SET) != 0) {
        fclose(in);
        return 1;
    }
    opts->mbe_in_f = in;
    read_sdrtrunk_json_format(opts, state);
    fclose(in);
    opts->mbe_in_f = NULL;
    return 0;
}

/* A run's opts and state, as the engine sets them up, for --playfiles; NULL both on failure. */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    short* own_buf;
    short* own_buf_p;
} sdrtrunk_run;

static int
sdrtrunk_run_open(sdrtrunk_run* run) {
    run->opts = (dsd_opts*)calloc(1, sizeof(*run->opts));
    run->state = (dsd_state*)calloc(1, sizeof(*run->state));
    if (run->opts == NULL || run->state == NULL) {
        free(run->opts);
        free(run->state);
        run->opts = NULL;
        run->state = NULL;
        return 1;
    }
    dsd_decode_clock_use_test(1800000000ULL * 1000000000ULL);
    initOpts(run->opts);
    initState(run->state);
    run->opts->playfiles = 1;
    run->opts->audio_out = 0;
    /* run_sdrtrunk_json() points the output buffers at its own; the state's go back before it is freed. */
    run->own_buf = run->state->audio_out_buf;
    run->own_buf_p = run->state->audio_out_buf_p;
    return 0;
}

static void
sdrtrunk_run_close(sdrtrunk_run* run) {
    if (run->state != NULL) {
        run->state->audio_out_buf = run->own_buf;
        run->state->audio_out_buf_p = run->own_buf_p;
        freeState(run->state);
    }
    free(run->state);
    free(run->opts);
    dsd_decode_clock_use_system();
}

/* A valid voice frame of each length the reader plays: 36 hex digits for P25 Phase 1 (IMBE), 18 for AMBE. */
#define K_P25P1_FRAME "000000000000000000000000000000000000"
#define K_AMBE_FRAME  "3ABF032D9ADEE4CB50"

/* @p json played through the private player (dsd_sdrtrunk_json_play(), as read_sdrtrunk_json_format() plays it), the
   FEC tables set up first as playback needs (file_io.h): the file's result in *@p out. Nonzero when it could not run. */
static int
play_sdrtrunk_json(const char* json, dsd_opts* opts, dsd_state* state, dsd_mbe_file_result* out) {
    out->outcome = DSD_MBE_FILE_UNREADABLE;
    out->frames_played = 0U;
    out->first_offset = -1;
    out->first_protocol = -1;
    InitAllFecFunction();
    prepare_gain_stage(state);
    FILE* in = NULL;
    if (write_sdrtrunk_json_input(&in, json) != 0) {
        return 1;
    }
    // Match the cookie probe, as run_sdrtrunk_json() does.
    if (fseek(in, 4L, SEEK_SET) != 0) {
        fclose(in);
        return 1;
    }
    opts->mbe_in_f = in;
    *out = dsd_sdrtrunk_json_play(opts, state, in, "", DSD_SDRTRUNK_CALLER_DIRECT, NULL);
    fclose(in);
    opts->mbe_in_f = NULL;
    return 0;
}

/* play_sdrtrunk_json(), and that it played @p want frames. */
static int
play_sdrtrunk_json_frames(const char* tag, const char* json, dsd_opts* opts, dsd_state* state, uint64_t want) {
    dsd_mbe_file_result result;
    int rc = play_sdrtrunk_json(json, opts, state, &result);
    if (result.frames_played != want) {
        DSD_FPRINTF(stderr, "%s: played %llu frames, want %llu\n", tag, (unsigned long long)result.frames_played,
                    (unsigned long long)want);
        rc = 1;
    }
    return rc;
}

static int
test_imbe_save_read_roundtrip(void) {
    int rc = 0;
    static const unsigned char payload[11] = {0x00, 0xFF, 0x81, 0x7E, 0xA5, 0x5A, 0x3C, 0xC3, 0x18, 0xE7, 0x42};
    char imbe_bits[88] = {0};
    char decoded[88] = {0};
    unsigned char bytes[12] = {0};
    static dsd_opts opts;
    static dsd_state state;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.errs2 = 0x35;
    set_bits_from_bytes(imbe_bits, payload, sizeof payload);

    FILE* out = tmpfile();
    if (!out) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        return 1;
    }
    opts.mbe_out_f = out;
    saveImbe4400Data(&opts, &state, imbe_bits);
    fflush(out);
    rc |= read_bytes(out, bytes, sizeof bytes);
    rc |= expect_byte("imbe-err", bytes[0], 0x35);
    for (size_t i = 0; i < sizeof payload; i++) {
        char tag[32];
        DSD_SNPRINTF(tag, sizeof tag, "imbe-byte-%zu", i);
        rc |= expect_byte(tag, bytes[i + 1], payload[i]);
    }

    rewind(out);
    DSD_MEMSET(decoded, 0x55, sizeof decoded);
    state.errs = 0;
    state.errs2 = 0;
    opts.mbe_in_f = out;
    rc |= expect_int("read-imbe", readImbe4400Data(&opts, &state, decoded), 0);
    rc |= expect_int("imbe-state-errs", state.errs, 0x35);
    rc |= expect_int("imbe-state-errs2", state.errs2, 0x35);
    rc |= expect_bits("imbe-roundtrip", decoded, imbe_bits, sizeof decoded);

    fclose(out);
    opts.mbe_in_f = NULL;
    opts.mbe_out_f = NULL;
    return rc;
}

static int
test_ambe_save_read_roundtrip_and_slot2(void) {
    int rc = 0;
    static const unsigned char payload[6] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
    char ambe_bits[49] = {0};
    char decoded[49] = {0};
    unsigned char bytes[8] = {0};
    static dsd_opts opts;
    static dsd_state state;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    /* The record packs the C0 error count (errs) and the total (errs2) behind DSD_MBE_AMB_ERR_FLAG. */
    state.errs = 2;
    state.errs2 = 5;
    state.errsR = 1;
    state.errs2R = 3;
    set_bits_from_bytes(ambe_bits, payload, sizeof payload);
    ambe_bits[48] = 1;

    FILE* out = tmpfile();
    FILE* out_r = tmpfile();
    if (!out || !out_r) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        if (out) {
            fclose(out);
        }
        if (out_r) {
            fclose(out_r);
        }
        return 1;
    }

    opts.mbe_out_f = out;
    saveAmbe2450Data(&opts, &state, ambe_bits);
    fflush(out);
    rc |= read_bytes(out, bytes, sizeof bytes);
    rc |= expect_byte("ambe-err", bytes[0], 0xA5);
    for (size_t i = 0; i < sizeof payload; i++) {
        char tag[32];
        DSD_SNPRINTF(tag, sizeof tag, "ambe-byte-%zu", i);
        rc |= expect_byte(tag, bytes[i + 1], payload[i]);
    }
    rc |= expect_byte("ambe-tail", bytes[7], 1);

    rewind(out);
    DSD_MEMSET(decoded, 0x55, sizeof decoded);
    state.errs = 0;
    state.errs2 = 0;
    opts.mbe_in_f = out;
    rc |= expect_int("read-ambe", readAmbe2450Data(&opts, &state, decoded), 0);
    rc |= expect_int("ambe-state-errs", state.errs, 2);
    rc |= expect_int("ambe-state-errs2", state.errs2, 5);
    rc |= expect_int("ambe-state-c0-valid", state.mbe_file_c0_valid, 1);
    rc |= expect_bits("ambe-roundtrip", decoded, ambe_bits, sizeof decoded);

    DSD_MEMSET(bytes, 0, sizeof bytes);
    opts.mbe_out_fR = out_r;
    saveAmbe2450DataR(&opts, &state, ambe_bits);
    fflush(out_r);
    rc |= read_bytes(out_r, bytes, sizeof bytes);
    rc |= expect_byte("ambe-r-err", bytes[0], 0x93);

    /* A byte without the flag is a total alone (older captures, other tools): no C0 count. */
    rewind(out);
    if (fputc(0x04, out) == EOF || fflush(out) != 0) {
        rc = 1;
    }
    rewind(out);
    rc |= expect_int("read-legacy-ambe", readAmbe2450Data(&opts, &state, decoded), 0);
    rc |= expect_int("legacy-ambe-errs", state.errs, 4);
    rc |= expect_int("legacy-ambe-errs2", state.errs2, 4);
    rc |= expect_int("legacy-ambe-c0-valid", state.mbe_file_c0_valid, 0);
    rc |= expect_byte("ambe-r-tail", bytes[7], 1);

    fclose(out);
    fclose(out_r);
    opts.mbe_in_f = NULL;
    opts.mbe_out_f = NULL;
    opts.mbe_out_fR = NULL;
    return rc;
}

static int
test_bit_packing_helpers_roundtrip(void) {
    int rc = 0;
    const uint8_t bits[16] = {1, 0, 1, 0, 0, 1, 0, 1, 0, 1, 0, 1, 1, 0, 1, 0};
    const uint8_t want_bytes[2] = {0xA5, 0x5A};
    uint8_t packed[2] = {0};
    uint8_t unpacked[16] = {0};

    rc |= expect_u64("convert bits to output", convert_bits_into_output(bits, 16), 0xA55AULL);

    DSD_PACK_ARRAY_TO_BYTES(bits, packed, 2);
    rc |= expect_byte("pack byte 0", packed[0], want_bytes[0]);
    rc |= expect_byte("pack byte 1", packed[1], want_bytes[1]);

    DSD_UNPACK_ARRAY_TO_BITS(packed, unpacked, 2);
    rc |= expect_u8_bits("unpack byte bits", unpacked, bits, sizeof bits);

    rc |= expect_u64("CRC-CCITT bit array", dsd_crc_ccitt16_bits(bits, sizeof bits), 0xE6CBU);
    rc |= expect_u64("CRC-CCITT empty bit array", dsd_crc_ccitt16_bits(bits, 0U), 0xFFFFU);
    rc |= expect_u64("CRC-CCITT null input", dsd_crc_ccitt16_bits(NULL, sizeof bits), 0U);

    return rc;
}

static int
test_ambe_pack_unpack_49_bits_roundtrip(void) {
    int rc = 0;
    char ambe[49] = {0};
    char decoded[49] = {0};
    uint8_t packed[7] = {0};

    for (size_t i = 0; i < sizeof ambe; i++) {
        ambe[i] = (char)(((i * 7u) + 3u) & 1u);
    }
    ambe[48] = 1;

    pack_ambe(ambe, packed, (int)sizeof ambe);
    rc |= expect_true("ambe tail stored in high bit", (packed[6] & 0x80u) != 0);
    rc |= expect_true("ambe tail padding zeroed", (packed[6] & 0x7Fu) == 0);

    unpack_ambe(packed, decoded);
    rc |= expect_bits("ambe pack/unpack", decoded, ambe, sizeof ambe);

    return rc;
}

static int
test_parse_raw_user_string_guards_and_bounds(void) {
    int rc = 0;
    uint8_t out[4] = {0xEE, 0xEE, 0xEE, 0xEE};

    rc |= expect_u16("parse null input", parse_raw_user_string(NULL, out, sizeof out), 0);
    rc |= expect_u16("parse null output", parse_raw_user_string("00", NULL, sizeof out), 0);
    rc |= expect_u16("parse zero cap", parse_raw_user_string("00", out, 0), 0);
    rc |= expect_u16("parse empty", parse_raw_user_string("", out, sizeof out), 0);
    rc |= expect_byte("parse guards preserve byte 0", out[0], 0xEE);

    DSD_MEMSET(out, 0xEE, sizeof out);
    rc |= expect_u16("parse even hex count", parse_raw_user_string("0a1Bff", out, sizeof out), 3);
    rc |= expect_byte("parse hex byte 0", out[0], 0x0A);
    rc |= expect_byte("parse hex byte 1", out[1], 0x1B);
    rc |= expect_byte("parse hex byte 2", out[2], 0xFF);
    rc |= expect_byte("parse keeps spare byte", out[3], 0xEE);

    DSD_MEMSET(out, 0xEE, sizeof out);
    rc |= expect_u16("parse caps output", parse_raw_user_string("abcdef", out, 2), 2);
    rc |= expect_byte("parse capped byte 0", out[0], 0xAB);
    rc |= expect_byte("parse capped byte 1", out[1], 0xCD);
    rc |= expect_byte("parse capped spare byte", out[2], 0xEE);

    DSD_MEMSET(out, 0xEE, sizeof out);
    rc |= expect_u16("parse invalid pair count", parse_raw_user_string("0g", out, sizeof out), 1);
    rc |= expect_byte("parse invalid pair zeroes byte", out[0], 0x00);
    rc |= expect_byte("parse invalid pair preserves spare", out[1], 0xEE);

    DSD_MEMSET(out, 0xEE, sizeof out);
    rc |= expect_u16("parse odd hex count", parse_raw_user_string("a5f", out, sizeof out), 2);
    rc |= expect_byte("parse odd hex first byte", out[0], 0xA5);
    rc |= expect_byte("parse odd hex padded high nibble", out[1], 0xF0);
    rc |= expect_byte("parse odd hex preserves spare", out[2], 0xEE);

    return rc;
}

/* The header's protocol, call type and IDs, and the row stamped from its frame's "time" (a voice frame's member, as
   SDRTrunk writes it: the record itself carries none). The frame plays (issue #1037 part 2: a file with none is not
   played at all). */
static int
test_sdrtrunk_json_metadata_protocols_and_time(void) {
    int rc = 0;

    struct {
        const char* protocol;
        const char* frame;
        int want_synctype;
    } cases[] = {
        {"APCO25-PHASE1", K_P25P1_FRAME, DSD_SYNC_P25P1_POS},
        {"APCO25-PHASE2", K_AMBE_FRAME, DSD_SYNC_P25P2_POS},
        {"DMR", K_AMBE_FRAME, DSD_SYNC_DMR_BS_DATA_POS},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char json[320];
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            return expect_true("sdrtrunk protocol: allocated", 0);
        }
        dsd_state* const state = run.state;
        DSD_SNPRINTF(json, sizeof json,
                     "{\"version\":\"2\",\"protocol\":\"%s\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
                     "\"to\":\"1234\",\"from\":\"5678\",\"frames\":[{\"time\":\"1700000000000\",\"hex\":\"%s\"}]}",
                     cases[i].protocol, cases[i].frame);

        rc |= play_sdrtrunk_json_frames("sdrtrunk protocol: the frame plays", json, run.opts, state, 1U);
        rc |= expect_int("sdrtrunk protocol synctype", state->synctype, cases[i].want_synctype);
        rc |= expect_int("sdrtrunk protocol lastsynctype", state->lastsynctype, cases[i].want_synctype);
        dsd_call_snapshot call = {0};
        rc |= expect_true("sdrtrunk canonical call available", dsd_call_state_get(state, 0U, &call) > 0);
        rc |= expect_int("sdrtrunk group call", (int)call.kind, DSD_CALL_KIND_GROUP_VOICE);
        rc |= expect_u64("sdrtrunk target id", call.ota_target_id, 1234U);
        rc |= expect_u64("sdrtrunk policy target id", call.policy_target_id, 1234U);
        rc |= expect_u64("sdrtrunk source id", call.ota_source_id, 5678U);
        rc |= expect_u64("sdrtrunk event time", (uint64_t)state->event_history_s[0].Event_History_Items[0].event_time,
                         1700000000ULL);
        sdrtrunk_run_close(&run);
    }

    return rc;
}

/* Issue #1041: a played P25 recording whose "from" is a P25 special address ($FFFFFC-$FFFFFF) has no source, as a live
   call's; DMR keeps the same number (it is not a P25 address). */
static int
test_sdrtrunk_json_p25_special_source(void) {
    int rc = 0;

    struct {
        const char* protocol;
        const char* frame;
        uint64_t want_source;
    } cases[] = {
        {"APCO25-PHASE1", K_P25P1_FRAME, 0U},
        {"APCO25-PHASE2", K_AMBE_FRAME, 0U},
        {"DMR", K_AMBE_FRAME, 16777213U},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char json[320];
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            return expect_true("sdrtrunk special source: allocated", 0);
        }
        DSD_SNPRINTF(json, sizeof json,
                     "{\"version\":\"2\",\"protocol\":\"%s\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
                     "\"to\":\"1234\",\"from\":\"16777213\",\"frames\":[{\"time\":\"1700000000000\",\"hex\":\"%s\"}]}",
                     cases[i].protocol, cases[i].frame);
        rc |= play_sdrtrunk_json_frames("sdrtrunk special source: the frame plays", json, run.opts, run.state, 1U);
        dsd_call_snapshot call = {0};
        rc |= expect_true("sdrtrunk special source call", dsd_call_state_get(run.state, 0U, &call) > 0);
        rc |= expect_u64("sdrtrunk special source target", call.ota_target_id, 1234U);
        rc |= expect_u64("sdrtrunk special source", call.ota_source_id, cases[i].want_source);
        sdrtrunk_run_close(&run);
    }
    return rc;
}

/* Issue #888 B21: a played recording's row is stamped from its first frame "time" that is a whole Unix-millisecond
   integer, and later frames leave it. A value with trailing text, one too long for 64 bits (whose first ten digits
   once passed for seconds) and one under a second name no start and are skipped. */
static int
test_sdrtrunk_json_time_is_the_first_valid_frame(void) {
    /* Each export plays one frame (issue #1037 part 2: a file with none is not played), in a fresh run. */
    static const struct {
        const char* tag;
        const char* json;
        time_t seeded; /* the staged row's stamp before the run */
        uint64_t want;
    } k_cases[] = {
        {"sdrtrunk start is the first valid frame's second",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\","
         "\"encrypted\":false,\"frames\":[{\"time\":1700000000000x},{\"time\":170000000000000000000000},"
         "{\"time\":999},{\"time\":1700000123456},{\"time\":1700000125456},{\"time\":1700000127456,"
         "\"hex\":\"" K_AMBE_FRAME "\"}]}",
         0, 1700000123ULL},
        /* A file whose stamps all fail keeps none, not the row's earlier one. */
        {"sdrtrunk stamps that all fail leave no start",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\","
         "\"to\":\"1234\",\"encrypted\":false,\"frames\":[{\"time\":12x},{\"time\":999,\"hex\":\"" K_AMBE_FRAME "\"}]}",
         (time_t)1700000123, 0ULL},
        /* The key is "time" exactly, and its value the whole scalar: a "timestamp" key, and a quoted value with text
           after its digits, name no start; a quoted whole number does. */
        {"sdrtrunk start is the first whole \"time\" value",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\","
         "\"encrypted\":false,\"frames\":[{\"timestamp\":1700000000000},{\"time\":\"1700000050000 junk\"},"
         "{\"time\":\"1700000123456\"},{\"time\":1700000125456,\"hex\":\"" K_AMBE_FRAME "\"}]}",
         0, 1700000123ULL},
        /* A time is decimal digits only: a quoted value with a sign or a leading space (which strtoull() would skip,
           and wrap " -1" to UINT64_MAX) names no start, and the next valid frame's does. */
        {"sdrtrunk start skips signed and spaced times",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\","
         "\"encrypted\":false,\"frames\":[{\"time\":\" -1\"},{\"time\":\"+1700000050000\"},"
         "{\"time\":\" 1700000060000\"},{\"time\":1700000123456,\"hex\":\"" K_AMBE_FRAME "\"}]}",
         0, 1700000123ULL},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof k_cases / sizeof k_cases[0]; i++) {
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            return expect_true("sdrtrunk start: allocated", 0);
        }
        Event_History* staged = &run.state->event_history_s[0].Event_History_Items[0];
        staged->event_time = k_cases[i].seeded;
        rc |= play_sdrtrunk_json_frames(k_cases[i].tag, k_cases[i].json, run.opts, run.state, 1U);
        rc |= expect_u64(k_cases[i].tag, (uint64_t)staged->event_time, k_cases[i].want);
        sdrtrunk_run_close(&run);
    }
    return rc;
}

/* Issue #888: a quoted string is one value, escapes and all, and only a string before a ':' is a key. Words inside a
   value ("time", "protocol", "to") are never read as keys: a system name with "time 2000" in it does not stamp the row
   at second 2, nor does an escaped "time" in a note; a site named "protocol NXDN" does not make a DMR record NXDN, and
   an alias "to 99" names no target. */
static int
test_sdrtrunk_json_words_in_values_are_not_keys(void) {
    static const struct {
        const char* label;
        const char* field; /* one header member, before the record's own "to" and "from" */
    } k_cases[] = {
        {"a system name with a time in it", "\"system\":\"Local time 2000\","},
        {"an escaped time in a note", "\"note\":\"a \\\"time\\\": 3000 \\\\\","},
        {"a site named for a protocol", "\"site\":\"protocol NXDN\","},
        {"an alias with a target in it", "\"alias\":\"to 99\","},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        char json[512];
        DSD_SNPRINTF(json, sizeof json,
                     "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\",%s"
                     "\"encrypted\":false,\"frames\":[{\"time\":1700000123456,\"hex\":\"" K_AMBE_FRAME
                     "\"},{\"time\":1700000125456}]}",
                     k_cases[c].field);
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            return expect_true("sdrtrunk values: allocated", 0);
        }
        dsd_state* const state = run.state;
        char tag[160];
        DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk values, %s: the frame plays", k_cases[c].label);
        rc |= play_sdrtrunk_json_frames(tag, json, run.opts, state, 1U);
        DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk values, %s: the frame's time stamps the row", k_cases[c].label);
        rc |= expect_u64(tag, (uint64_t)state->event_history_s[0].Event_History_Items[0].event_time, 1700000123ULL);
        DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk values, %s: the protocol stays DMR", k_cases[c].label);
        rc |= expect_int(tag, state->synctype, DSD_SYNC_DMR_BS_DATA_POS);
        dsd_call_snapshot call = {0};
        DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk values, %s: the call's target", k_cases[c].label);
        rc |= expect_true(tag, dsd_call_state_get(state, 0U, &call) > 0 && call.ota_target_id == 1234U
                                   && call.ota_source_id == 5678U);
        sdrtrunk_run_close(&run);
    }
    return rc;
}

/* The committed history row whose target is @p tg, or NULL. */
static const Event_History*
sdrtrunk_committed_row(const dsd_state* state, uint32_t tg) {
    for (int i = 1; i < DSD_EVENT_HISTORY_LEN; i++) {
        const Event_History* row = &state->event_history_s[0].Event_History_Items[i];
        if (row->target_id == tg) {
            return row;
        }
    }
    return NULL;
}

/* A played file is one call, as SDRTrunk writes them, and is played as one stream: the event layer is synced at the
   file's start and end only. A second record naming another call opens a new call in the call-state layer, as an
   identity change does on air, and that call's row is stamped from its own first valid frame, not left with the first
   call's stamp. The first call is never rendered on its own: no row of it is committed. */
static int
test_sdrtrunk_json_time_is_each_calls_own(void) {
    static const char json[] =
        "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\","
        "\"encrypted\":false,\"frames\":[{\"time\":1700000100250,\"hex\":\"3ABF032D9ADEE4CB50\"},"
        "{\"time\":1700000101250,\"hex\":\"3ABF032D9ADEE4CB50\"}]}\n"
        "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"777\",\"to\":\"4321\","
        "\"encrypted\":false,\"frames\":[{\"time\":12x,\"hex\":\"3ABF032D9ADEE4CB50\"},"
        "{\"time\":1700000200750,\"hex\":\"3ABF032D9ADEE4CB50\"},"
        "{\"time\":1700000203750,\"hex\":\"3ABF032D9ADEE4CB50\"}]}";
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk two calls: allocated", 0);
    }
    int rc = run_sdrtrunk_json(json, run.opts, run.state);
    rc |= expect_true("sdrtrunk two calls: the first call has no row of its own",
                      sdrtrunk_committed_row(run.state, 1234U) == NULL);
    const Event_History* staged = &run.state->event_history_s[0].Event_History_Items[0];
    rc |= expect_u64("sdrtrunk two calls: the second call's row is current", staged->target_id, 4321U);
    rc |= expect_u64("sdrtrunk two calls: the second call's start is its own first valid frame",
                     (uint64_t)staged->event_time, 1700000200ULL);
    sdrtrunk_run_close(&run);
    return rc;
}

/* SDRTrunk carries a call's encryption on each voice frame: the call's row carries what its frames carried -- its
   algorithm and key id, in its row and its event text -- once the file's end syncs the event layer. */
static int
test_sdrtrunk_json_call_keeps_its_frames_crypto(void) {
    static const char json[] =
        "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":36,\"encryption_key_id\":5,"
        "\"encryption_mi\":\"0011223344556677\",\"time\":1700000100250,\"hex\":\"3ABF032D9ADEE4CB50\"},"
        "{\"encryption_algorithm\":36,\"encryption_key_id\":5,\"encryption_mi\":\"0011223344556677\","
        "\"time\":1700000100270,\"hex\":\"3ABF032D9ADEE4CB50\"}]}";
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk frame crypto: allocated", 0);
    }
    int rc = run_sdrtrunk_json(json, run.opts, run.state);
    const Event_History* row = &run.state->event_history_s[0].Event_History_Items[0];
    rc |= expect_u64("sdrtrunk frame crypto: the call's row", row->target_id, 1234U);
    rc |= expect_true("sdrtrunk frame crypto: the call is encrypted", row->enc != 0);
    rc |= expect_u64("sdrtrunk frame crypto: the call's algorithm", row->enc_alg, 0x24U);
    rc |= expect_u64("sdrtrunk frame crypto: the call's key id", row->enc_key, 5U);
    rc |= expect_true("sdrtrunk frame crypto: the call's event text names them",
                      strstr(row->event_string, "ENC; ALG: 24; KID: 05;") != NULL);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "  call's event: %s\n", row->event_string);
    }
    sdrtrunk_run_close(&run);
    return rc;
}

/* Issue #995: a recording's key ID is the call's when the recording names it -- an explicit "encryption_key_id": 0
   included -- and none when it names none; a P25 clear tuple (0x80) withdraws it, and a later frame naming only an
   algorithm does not bring the earlier key ID back. */
static int
test_sdrtrunk_json_key_id_is_what_the_recording_names(void) {
    static const char* const jsons[8] = {
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":132,\"encryption_key_id\":0,"
        "\"time\":1700000100250,\"hex\":\"" K_P25P1_FRAME "\"}]}",
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":132,"
        "\"time\":1700000100250,\"hex\":\"" K_P25P1_FRAME "\"}]}",
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":128,\"encryption_key_id\":0,"
        "\"time\":1700000100250,\"hex\":\"" K_P25P1_FRAME "\"},{\"encryption_algorithm\":132,"
        "\"time\":1700000100270,\"hex\":\"" K_P25P1_FRAME "\"}]}",
        /* A frame naming its key ID before its algorithm, after a clear frame: the key goes with the frame's own
           algorithm, whatever order its members come in. */
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":128,\"encryption_key_id\":0,"
        "\"time\":1700000100250,\"hex\":\"" K_P25P1_FRAME "\"},{\"encryption_key_id\":7,\"encryption_algorithm\":132,"
        "\"time\":1700000100270,\"hex\":\"" K_P25P1_FRAME "\"}]}",
        /* The key ID as a frame's last member: the value read passes the frame's closing brace, the member is still
           the frame's. */
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
        "\"encrypted\":true,\"frames\":[{\"time\":1700000100250,\"hex\":\"" K_P25P1_FRAME "\","
        "\"encryption_algorithm\":132,\"encryption_key_id\":7}]}",
        /* A clear algorithm as a frame's last member withdraws the earlier frame's key ID. */
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":132,\"encryption_key_id\":7,"
        "\"time\":1700000100250,\"hex\":\"" K_P25P1_FRAME "\"},{\"time\":1700000100270,"
        "\"hex\":\"" K_P25P1_FRAME "\",\"encryption_algorithm\":128}]}",
        /* The next record's call, whose frames name no key ID, takes none of the previous record's. */
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":132,\"encryption_key_id\":7,"
        "\"time\":1700000100250,\"hex\":\"" K_P25P1_FRAME "\"}]}\n"
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"67\",\"to\":\"56\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":132,"
        "\"time\":1700000200250,\"hex\":\"" K_P25P1_FRAME "\"}]}",
        /* A frame naming only its key ID after a clear frame: the key ID is the frame's own, with no algorithm of the
           earlier frame's. */
        "{\"protocol\":\"APCO25-PHASE1\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"66\",\"to\":\"55\","
        "\"encrypted\":true,\"frames\":[{\"encryption_algorithm\":128,\"time\":1700000100250,"
        "\"hex\":\"" K_P25P1_FRAME "\"},{\"encryption_key_id\":7,\"time\":1700000100270,"
        "\"hex\":\"" K_P25P1_FRAME "\"}]}",
    };
    static const int want_shown[8] = {1, 0, 0, 1, 1, 0, 0, 1};
    static const uint16_t want_kid[8] = {0U, 0U, 0U, 7U, 7U, 0U, 0U, 7U};
    /* Every frame is a P25 Phase 1 frame of 36 digits, which plays (an 18-digit one would be a lost frame). */
    static const uint64_t want_frames[8] = {1U, 1U, 2U, 2U, 1U, 2U, 2U, 2U};
    int rc = 0;
    for (int i = 0; i < 8; i++) {
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            return expect_true("sdrtrunk key id: allocated", 0);
        }
        rc |= play_sdrtrunk_json_frames("sdrtrunk key id: its frames play", jsons[i], run.opts, run.state,
                                        want_frames[i]);
        dsd_call_snapshot call = {0};
        uint16_t kid = 0xBEEFU;
        rc |= expect_true("sdrtrunk key id: call", dsd_call_state_get(run.state, 0U, &call) > 0);
        rc |= expect_int("sdrtrunk key id: named or not", dsd_call_snapshot_key_id(&call, &kid), want_shown[i]);
        if (want_shown[i]) {
            rc |= expect_int("sdrtrunk key id: the frame's own", kid, want_kid[i]);
            rc |= expect_int("sdrtrunk key id: from metadata", call.kid_evidence, DSD_CALL_KID_EVIDENCE_METADATA);
        }
        sdrtrunk_run_close(&run);
    }
    return rc;
}

/* Issue #637: an SDRTrunk DMR recording carries no colour code, so playback never stands one in: an enabled DCC
   filter stays Checking and no DCC service name is given, whatever placeholder the reader starts from. */
static int
test_sdrtrunk_json_dmr_has_no_colour_code(void) {
    int rc = 0;
    static const char json[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
        "\"to\":\"1234\",\"from\":\"5678\",\"time\":\"1700000000000\",\"frames\":[{\"hex\":\"" K_AMBE_FRAME "\"}]}";

    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk dmr colour code: allocated", 0);
    }
    dsd_opts* const opts = run.opts;
    dsd_state* const state = run.state;
    /* initState() starts from 16 already: seed a received colour code, which the reader must take back to none. */
    state->dmr_color_code = 0U;
    rc |= expect_int("sdrtrunk dmr colour code seeded", (int)state->dmr_color_code, 0);
    rc |= expect_true("dcc allow parsed",
                      dsd_receive_edit_parse(&opts->receive, DSD_RECEIVE_DCC, 1, "0", "", "", NULL, 0) == 0);
    rc |= expect_true("dcc name parsed",
                      dsd_receive_names_parse("--dcc-name '0=Placeholder'", &opts->receive.names, NULL, 0) == 0);
    rc |= play_sdrtrunk_json_frames("sdrtrunk dmr colour code: the frame plays", json, opts, state, 1U);
    rc |= expect_int("sdrtrunk dmr colour code is none", (int)state->dmr_color_code, 16);
    dsd_call_state_refresh_receive(opts, state, 0U);
    dsd_call_snapshot call = {0};
    rc |= expect_true("sdrtrunk dmr call available", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_int("sdrtrunk dmr call is checking", (int)call.receive_verdict, DSD_RECEIVE_CHECKING);
    rc |= expect_true("sdrtrunk dmr call takes no dcc name", call.service_label[0] == '\0');
    sdrtrunk_run_close(&run);
    return rc;
}

static int
test_sdrtrunk_json_encryption_metadata_updates_payload_state(void) {
    int rc = 0;
    static const char json[] =
        "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"129\",\"encryption_key_id\":\"4660\","
        "\"encryption_mi\":\"001122334455667788\",\"to\":\"55\",\"from\":\"66\",\"time\":\"1700000000000\","
        "\"hex\":\"" K_P25P1_FRAME "\"}";

    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk encrypted: allocated", 0);
    }
    dsd_opts* const opts = run.opts;
    dsd_state* const state = run.state;

    rc |= play_sdrtrunk_json_frames("sdrtrunk encrypted: the frame plays", json, opts, state, 1U);
    rc |= expect_int("sdrtrunk encrypted synctype", state->synctype, DSD_SYNC_P25P1_POS);
    rc |= expect_int("sdrtrunk encrypted current slot", state->currentslot, 0);
    rc |= expect_int("sdrtrunk encrypted algid", state->payload_algid, 0x81);
    rc |= expect_u16("sdrtrunk encrypted key id", state->payload_keyid, 4660);
    rc |= expect_u64("sdrtrunk encrypted mi truncates 18-char value", state->payload_mi, 0x0011223344556677ULL);
    dsd_call_snapshot call = {0};
    rc |= expect_true("sdrtrunk encrypted canonical call available", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_u64("sdrtrunk encrypted target id", call.ota_target_id, 55U);
    rc |= expect_u64("sdrtrunk encrypted source id", call.ota_source_id, 66U);
    rc |= expect_int("sdrtrunk encrypted canonical algid", call.algid, 0x81);
    rc |= expect_u16("sdrtrunk encrypted canonical key id", call.kid, 4660U);
    rc |= expect_u64("sdrtrunk encrypted canonical mi", call.mi, 0x0011223344556677ULL);
    sdrtrunk_run_close(&run);

    return rc;
}

// --dmr-tg-key-csv was a complete no-op for sdrtrunk JSON replay: that path activated keys
// directly and never reached the voice-frame prep where the map used to be applied.
//
// state->R is the wrong thing to assert on here, and asserting on it is what let the AES sub-case
// stay silently inert: the replay keystream builders index rkey_array by *key id* and consult
// state->R only as a fallback when that index is empty, and sdrtrunk_build_aes_keystream_bytes()
// never reads state->R at all. What actually decrypts is ctx->ks, which ambe2_str_to_decode()
// XORs into each voice frame before saveAmbe2450Data() writes it -- so these cases pin the MBE
// records the replay produced.
//
// Each JSON record is replayed three times: once with the map (signaled key id 0x03, row
// TG 123 -> 0x7B), once with 0x7B signaled directly and no map (the bytes the mapped run must
// reproduce), and once with 0x03 signaled and no map (the bytes it must not). The third run is
// what makes the second load-bearing: a builder that ignored the key id entirely would satisfy
// the equality alone.
//
// JSON object field order is not a contract, and the neighbouring P25 fixtures in this file
// (and the DMR late-entry fixture below) all put "encryption_mi" ahead of "to"/"from" --
// sdrtrunk_json_handle_mi() alone would see ctx->target_id still 0 in that order and build the
// keystream from the signaled key id. sdrtrunk_json_apply_dmr_tg_key_map() runs on every token
// and rebuilds it once target_id is known, the same way sdrtrunk_json_apply_forced_algid()'s own
// fallback already re-activates, so both field orders must reach the same records.
enum {
    SDRTRUNK_MAP_SIGNALED_KID = 0x03,
    SDRTRUNK_MAP_MAPPED_KID = 0x7B,
    SDRTRUNK_MAP_TG = 123,
    SDRTRUNK_MAP_RECORD_CAP = 128,
};

// Distinguishable material at both key ids, on every segment the builders read. rkey_array[kid]
// doubles as the RC4/DES scalar and as the AES A1 segment, exactly as
// keyring_activate_slot_with_kid() treats it; the remaining three offsets are AES-only, and
// AES-256 is the only algorithm that reaches the last two.
static void
seed_sdrtrunk_dmr_replay_keys(dsd_state* state) {
    static const unsigned long long int material[2][4] = {
        {0xA1A2A3A4A5ULL, 0xA6A7A8A9AAABACADULL, 0xAEAFB0B1B2B3B4B5ULL, 0xB6B7B8B9BABBBCBDULL},
        {0xC1C2C3C4C5ULL, 0xC6C7C8C9CACBCCCDULL, 0xCECFD0D1D2D3D4D5ULL, 0xD6D7D8D9DADBDCDDULL},
    };
    static const int segment_offset[4] = {0x000, 0x101, 0x201, 0x301};
    static const int kids[2] = {SDRTRUNK_MAP_SIGNALED_KID, SDRTRUNK_MAP_MAPPED_KID};

    state->keyloader = 1;
    for (size_t k = 0; k < 2U; k++) {
        for (size_t s = 0; s < 4U; s++) {
            const int index = kids[k] + segment_offset[s];
            state->rkey_array[index] = material[k][s];
            state->rkey_array_loaded[index] = 1U;
        }
    }
}

static int
capture_sdrtrunk_replay_records(const char* tag, const char* json, dsd_state* state, unsigned char* out, size_t out_cap,
                                size_t* out_len) {
    int rc = 0;
    static dsd_opts opts;
    static Event_History_I history[2];

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(history, 0, sizeof history);
    DSD_MEMSET(out, 0, out_cap);
    *out_len = 0;
    opts.playfiles = 1;
    opts.floating_point = 1;
    state->event_history_s = history;

    FILE* f = tmpfile();
    if (!f) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        return 1;
    }
    opts.mbe_out_f = f;
    rc |= run_sdrtrunk_json(json, &opts, state);
    rc |= expect_int(tag, fflush(f), 0);
    if (fseek(f, 0, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "fseek(%s) failed\n", tag);
        rc = 1;
    }
    clearerr(f);
    *out_len = fread(out, 1, out_cap, f);
    if (ferror(f)) {
        DSD_FPRINTF(stderr, "fread(%s) failed\n", tag);
        rc = 1;
    }
    fclose(f);
    opts.mbe_out_f = NULL;
    return rc;
}

// Three all-zero AMBE frames follow the metadata: the decoded record body is then purely a
// function of the keystream window each frame consumed, so a wrong key changes every byte after
// the error count. addr_before/addr_after place "to"/"from" on either side of the crypto fields
// without changing anything else about the record.
static void
build_sdrtrunk_map_json(char* out, size_t cap, const char* addr_before, const char* addr_after, unsigned alg_id,
                        unsigned key_id) {
    DSD_SNPRINTF(out, cap,
                 "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",%s\"encrypted\":\"true\","
                 "\"encryption_algorithm\":\"%u\",\"encryption_key_id\":\"%u\","
                 "\"encryption_mi\":\"001122334455667788\",%s\"time\":\"1700000000000\","
                 "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\"}",
                 addr_before, alg_id, key_id, addr_after);
}

static int
test_sdrtrunk_json_dmr_tg_key_map_overrides_signaled_kid(void) {
    int rc = 0;

    struct {
        const char* label;
        const char* addr_before;
        const char* addr_after;
    } orders[] = {
        {"encryption_mi before to/from", "", "\"to\":\"123\",\"from\":\"456\","},
        {"to/from before encryption_mi", "\"to\":\"123\",\"from\":\"456\",", ""},
    };

    struct {
        const char* name;
        unsigned alg_id;
    } algs[] = {
        {"rc4", 0x21U},
        {"aes128", 0x89U},
        {"aes256", 0x84U},
    };

    for (size_t o = 0; o < sizeof orders / sizeof orders[0]; o++) {
        for (size_t a = 0; a < sizeof algs / sizeof algs[0]; a++) {
            static dsd_state state;
            unsigned char mapped[SDRTRUNK_MAP_RECORD_CAP];
            unsigned char want[SDRTRUNK_MAP_RECORD_CAP];
            unsigned char signaled[SDRTRUNK_MAP_RECORD_CAP];
            size_t mapped_len = 0;
            size_t want_len = 0;
            size_t signaled_len = 0;
            char json[512];
            char tag[128];

            // Mapped: the record signals 0x03, the map points TG 123 at 0x7B.
            build_sdrtrunk_map_json(json, sizeof json, orders[o].addr_before, orders[o].addr_after, algs[a].alg_id,
                                    (unsigned)SDRTRUNK_MAP_SIGNALED_KID);
            DSD_MEMSET(&state, 0, sizeof state);
            seed_sdrtrunk_dmr_replay_keys(&state);
            state.dmr_tg_key_map_tg[0] = SDRTRUNK_MAP_TG;
            state.dmr_tg_key_map_kid[0] = SDRTRUNK_MAP_MAPPED_KID;
            state.dmr_tg_key_map_count = 1;
            DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk map replay %s (%s)", algs[a].name, orders[o].label);
            rc |= capture_sdrtrunk_replay_records(tag, json, &state, mapped, sizeof mapped, &mapped_len);
            // The OTA key id stays the truth in state, as it does on every other path.
            DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk ota key id untouched %s (%s)", algs[a].name, orders[o].label);
            rc |= expect_int(tag, state.payload_keyid, SDRTRUNK_MAP_SIGNALED_KID);
            dsd_state_ext_free_all(&state);

            // Reference: 0x7B signaled directly, no map row.
            build_sdrtrunk_map_json(json, sizeof json, orders[o].addr_before, orders[o].addr_after, algs[a].alg_id,
                                    (unsigned)SDRTRUNK_MAP_MAPPED_KID);
            DSD_MEMSET(&state, 0, sizeof state);
            seed_sdrtrunk_dmr_replay_keys(&state);
            DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk mapped-key reference %s (%s)", algs[a].name, orders[o].label);
            rc |= capture_sdrtrunk_replay_records(tag, json, &state, want, sizeof want, &want_len);
            dsd_state_ext_free_all(&state);

            // Decoy: 0x03 signaled, no map row -- what the map must move the output away from.
            build_sdrtrunk_map_json(json, sizeof json, orders[o].addr_before, orders[o].addr_after, algs[a].alg_id,
                                    (unsigned)SDRTRUNK_MAP_SIGNALED_KID);
            DSD_MEMSET(&state, 0, sizeof state);
            seed_sdrtrunk_dmr_replay_keys(&state);
            DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk signaled-key decoy %s (%s)", algs[a].name, orders[o].label);
            rc |= capture_sdrtrunk_replay_records(tag, json, &state, signaled, sizeof signaled, &signaled_len);
            dsd_state_ext_free_all(&state);

            DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk map replay wrote records %s (%s)", algs[a].name, orders[o].label);
            rc |= expect_true(tag, mapped_len >= 24U && want_len == mapped_len && signaled_len == mapped_len);
            DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk map keyed the keystream %s (%s)", algs[a].name, orders[o].label);
            rc |= expect_u8_bits(tag, mapped, want, mapped_len < want_len ? mapped_len : want_len);
            DSD_SNPRINTF(tag, sizeof tag, "sdrtrunk keys are distinguishable %s (%s)", algs[a].name, orders[o].label);
            rc |= expect_true(tag, mapped_len != signaled_len || memcmp(mapped, signaled, mapped_len) != 0);
        }
    }
    return rc;
}

// Task 3 (commit 17040e67) made sdrtrunk_json_apply_dmr_tg_key_map()'s gate depend on
// dsd_dmr_alg_key_need(ctx->alg_id), so a map row now only satisfies the material check once
// ctx->alg_id is known -- a row can now only apply once the "encryption_algorithm" token has been
// seen. sdrtrunk_json_apply_dmr_tg_key_map() still runs on every token and self-corrects once
// alg_id lands (see its own comment above), and sdrtrunk_json_rekey_slot0() rebuilds the keystream
// whenever ks_built==0 or ks_key_id != kid, so both orderings are expected to settle on the same
// mapped key by the time "hex" is reached.
//
// This pins that seam specifically: the "encryption_mi before/after to from" cases above move the
// whole encrypted/algorithm/key_id/mi block as one unit, which happens to carry
// "encryption_algorithm" along with it -- build_sdrtrunk_map_json()'s "to/from before
// encryption_mi" order IS "encryption_algorithm after to/from", the ordering Task 3 made
// load-bearing, so no new fixture is needed: reusing the helper's existing two orders and
// asserting their MAPPED outputs match each other (not just each its own same-order reference)
// is what the earlier matrix test never checked directly.
static int
test_sdrtrunk_json_dmr_tg_key_map_settles_regardless_of_algorithm_order(void) {
    int rc = 0;
    char algorithm_first[512];
    char addressing_first[512];
    static dsd_state state;
    unsigned char algorithm_first_out[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char addressing_first_out[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char signaled_out[SDRTRUNK_MAP_RECORD_CAP];
    size_t algorithm_first_len = 0;
    size_t addressing_first_len = 0;
    size_t signaled_len = 0;

    // "encryption_algorithm" (bundled with key_id/mi) ahead of "to"/"from".
    build_sdrtrunk_map_json(algorithm_first, sizeof algorithm_first, "", "\"to\":\"123\",\"from\":\"456\",", 0x21U,
                            (unsigned)SDRTRUNK_MAP_SIGNALED_KID);
    // "to"/"from" ahead of "encryption_algorithm" -- ctx->alg_id is still 0 (dsd_dmr_alg_key_need()
    // reads DSD_KEY_NEED_NONE) when target_id lands, so the map cannot apply on that token; it must
    // catch up once "encryption_algorithm" itself is parsed.
    build_sdrtrunk_map_json(addressing_first, sizeof addressing_first, "\"to\":\"123\",\"from\":\"456\",", "", 0x21U,
                            (unsigned)SDRTRUNK_MAP_SIGNALED_KID);

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.dmr_tg_key_map_tg[0] = SDRTRUNK_MAP_TG;
    state.dmr_tg_key_map_kid[0] = SDRTRUNK_MAP_MAPPED_KID;
    state.dmr_tg_key_map_count = 1;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk map algorithm before to/from", algorithm_first, &state,
                                          algorithm_first_out, sizeof algorithm_first_out, &algorithm_first_len);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.dmr_tg_key_map_tg[0] = SDRTRUNK_MAP_TG;
    state.dmr_tg_key_map_kid[0] = SDRTRUNK_MAP_MAPPED_KID;
    state.dmr_tg_key_map_count = 1;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk map to/from before algorithm", addressing_first, &state,
                                          addressing_first_out, sizeof addressing_first_out, &addressing_first_len);
    dsd_state_ext_free_all(&state);

    // No map row loaded: the signaled key alone. Proves the equality below is not vacuous -- i.e.
    // that the map genuinely applied in both orders rather than in neither.
    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    rc |= capture_sdrtrunk_replay_records("sdrtrunk map algorithm-order signaled reference", algorithm_first, &state,
                                          signaled_out, sizeof signaled_out, &signaled_len);
    dsd_state_ext_free_all(&state);

    rc |= expect_true("sdrtrunk map algorithm-order records wrote output",
                      algorithm_first_len >= 24U && addressing_first_len == algorithm_first_len
                          && signaled_len == algorithm_first_len);
    rc |= expect_u8_bits("sdrtrunk map settles on the mapped key regardless of algorithm order", addressing_first_out,
                         algorithm_first_out, algorithm_first_len);
    rc |= expect_true("sdrtrunk map algorithm-order still moved the keystream off the signaled key",
                      memcmp(algorithm_first_out, signaled_out, algorithm_first_len) != 0);
    return rc;
}

// A private call's destination is a RADIO ID, and DMR radio ids share the talkgroup's 24-bit
// space, so a map row must never key one. The map is resolved on every token because JSON field
// order is not a contract, which means it can be applied on a partially-parsed record and then
// have to be taken back out again: here "call_type" arrives after the crypto fields, so the map
// applies against the still-default GROUP reading first and the later PRIVATE reading has to undo
// it. The reference run signals the same key id with no map row loaded at all.
static int
test_sdrtrunk_json_private_call_never_keeps_a_map_row(void) {
    int rc = 0;
    // "call_type" last: every earlier token sees the DSD_CALL_KIND_VOICE default, which reads as
    // group. The destination radio id equals the mapped talkgroup number on purpose.
    static const char json[] = "{\"version\":\"2\",\"protocol\":\"DMR\",\"encrypted\":\"true\","
                               "\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"3\","
                               "\"encryption_mi\":\"001122334455667788\",\"to\":\"123\",\"from\":\"456\","
                               "\"call_type\":\"PRIVATE\",\"time\":\"1700000000000\","
                               "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\","
                               "\"hex\":\"000000000000000000\"}";
    static dsd_state state;
    unsigned char with_map[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char without_map[SDRTRUNK_MAP_RECORD_CAP];
    size_t with_map_len = 0;
    size_t without_map_len = 0;

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.dmr_tg_key_map_tg[0] = SDRTRUNK_MAP_TG;
    state.dmr_tg_key_map_kid[0] = SDRTRUNK_MAP_MAPPED_KID;
    state.dmr_tg_key_map_count = 1;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk private call with map", json, &state, with_map, sizeof with_map,
                                          &with_map_len);
    // The map must leave no trace in the slot key either.
    rc |= expect_true("sdrtrunk private call slot key is the signaled one",
                      state.R == state.rkey_array[SDRTRUNK_MAP_SIGNALED_KID]);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    rc |= capture_sdrtrunk_replay_records("sdrtrunk private call without map", json, &state, without_map,
                                          sizeof without_map, &without_map_len);
    dsd_state_ext_free_all(&state);

    rc |= expect_true("sdrtrunk private call wrote records", with_map_len >= 24U);
    rc |= expect_true("sdrtrunk private call ignores the map row",
                      with_map_len == without_map_len && memcmp(with_map, without_map, with_map_len) == 0);
    return rc;
}

// sdrtrunk_json_apply_forced_algid() builds its own RC4 keystream from a payload_mi-derived IV,
// on every token, and that build wins over the one sdrtrunk_json_handle_mi() made -- so the
// resolved key id has to reach it too. With --dmr-force-algid set (state.M) and no
// "encryption_algorithm" field, this is the only build that runs, which is what keeps this
// fixture pointed at that one call site instead of at handle_mi's.
//
// The talkgroup is 4567 rather than 123 on purpose: 123 == 0x7B is also the mapped key id, so
// this branch's implicit rkey_array[target_id] fallback would collide with the map's own index
// and mask which of the two produced the keystream. rkey_array[4567] is left empty so the
// fallback cannot fire at all here.
static int
test_sdrtrunk_json_dmr_tg_key_map_keys_forced_algid_keystream(void) {
    int rc = 0;
    static const char json_signaled_kid[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_key_id\":\"3\",\"encryption_mi\":\"001122334455667788\","
        "\"to\":\"4567\",\"from\":\"456\",\"time\":\"1700000000000\","
        "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\"}";
    static const char json_mapped_kid[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_key_id\":\"123\",\"encryption_mi\":\"001122334455667788\","
        "\"to\":\"4567\",\"from\":\"456\",\"time\":\"1700000000000\","
        "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\"}";
    static dsd_state state;
    unsigned char mapped[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char want[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char signaled[SDRTRUNK_MAP_RECORD_CAP];
    size_t mapped_len = 0;
    size_t want_len = 0;
    size_t signaled_len = 0;

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.M = 0x21;
    state.dmr_tg_key_map_tg[0] = 4567U;
    state.dmr_tg_key_map_kid[0] = SDRTRUNK_MAP_MAPPED_KID;
    state.dmr_tg_key_map_count = 1;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk forced-algid map replay", json_signaled_kid, &state, mapped,
                                          sizeof mapped, &mapped_len);
    rc |= expect_int("sdrtrunk forced-algid ota key id untouched", state.payload_keyid, SDRTRUNK_MAP_SIGNALED_KID);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.M = 0x21;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk forced-algid mapped-key reference", json_mapped_kid, &state, want,
                                          sizeof want, &want_len);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.M = 0x21;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk forced-algid signaled-key decoy", json_signaled_kid, &state,
                                          signaled, sizeof signaled, &signaled_len);
    dsd_state_ext_free_all(&state);

    rc |= expect_true("sdrtrunk forced-algid replay wrote records",
                      mapped_len >= 24U && want_len == mapped_len && signaled_len == mapped_len);
    rc |= expect_u8_bits("sdrtrunk forced-algid map keyed the keystream", mapped, want,
                         mapped_len < want_len ? mapped_len : want_len);
    rc |= expect_true("sdrtrunk forced-algid keys are distinguishable",
                      mapped_len != signaled_len || memcmp(mapped, signaled, mapped_len) != 0);
    return rc;
}

// sdrtrunk_json_apply_forced_algid() runs on every token, and its RC4 branch only rebuilds a
// keystream when both a key (state->R) and an IV (state->payload_mi) are known. Before this fix,
// when that guard failed, the PREVIOUS token's ctx->ks_available simply stayed in force, so the
// decoder kept reporting a record decryptable using a keystream it no longer had grounds to trust.
//
// For a genuinely unseeded key id, self-correction depends on "encryption_mi" landing before
// "hex" -- true of every fixture in this file: sdrtrunk_json_handle_mi() unconditionally
// activates the signaled id *and* rebuilds ctx->ks_available in the same call, so state->R and
// ctx->ks_available land back in sync before "hex" is reached. (A "hex" token that arrives before
// its own "encryption_mi" does not get this protection -- the guard's success branch, which this
// fix does not touch, still falls back to whatever state->R currently holds, so a still-active
// previous key can decode it under a signaled-but-unseeded id; that is a separate, unaddressed
// leak.) The guard's failure survives to a later "hex" token only when state->R stays valid (a
// properly imported key) while state->payload_mi alone goes to zero: an all-zero "encryption_mi"
// is exactly that -- a real, importable key with no usable IV. handle_mi()'s own build succeeds
// anyway (RC4 does not reject a zero IV), latching ctx->ks_available=1 from a keystream built with
// a bogus, all-zero IV; the very next token's guard check then sees payload_mi==0 and, pre-fix,
// left that latch alone instead of reporting "no keystream." Both records below signal the SAME
// key id (3, imported by seed_sdrtrunk_dmr_replay_keys()) so state->R is genuinely valid
// throughout -- the only thing the second record lacks is its own IV.
//
// Each record below carries a single all-zero AMBE frame (build_sdrtrunk_map_json()'s comment
// covers the three-frame version of this same property), so the decoded body is purely a function
// of the keystream window that one frame consumes; a blocked record must therefore write nothing
// at all rather than merely differing bytes.
static int
test_sdrtrunk_forced_rc4_reports_no_keystream_without_an_iv(void) {
    int rc = 0;
    /* A normal, fully decryptable forced-RC4 record: kid 3, a real MI. */
    static const char json_keyed[] = "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\","
                                     "\"encrypted\":\"true\",\"encryption_key_id\":\"3\","
                                     "\"encryption_mi\":\"001122334455667788\",\"to\":\"4567\","
                                     "\"from\":\"456\",\"time\":\"1700000000000\","
                                     "\"hex\":\"000000000000000000\"}";
    /* SAME key id 3 (still a valid, imported key) but an all-zero MI -- no usable IV. */
    static const char json_no_iv[] = "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\","
                                     "\"encrypted\":\"true\",\"encryption_key_id\":\"3\","
                                     "\"encryption_mi\":\"000000000000000000\",\"to\":\"4567\","
                                     "\"from\":\"456\",\"time\":\"1700000001000\","
                                     "\"hex\":\"000000000000000000\"}";
    char pair[1024];
    static dsd_state state;
    unsigned char keyed[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char both[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char alone[SDRTRUNK_MAP_RECORD_CAP];
    size_t keyed_len = 0;
    size_t both_len = 0;
    size_t alone_len = 0;

    DSD_SNPRINTF(pair, sizeof pair, "%s\n%s", json_keyed, json_no_iv);

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.M = 0x21; /* --dmr-force-algid 21 */
    rc |= capture_sdrtrunk_replay_records("sdrtrunk forced rc4 keyed reference", json_keyed, &state, keyed,
                                          sizeof keyed, &keyed_len);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.M = 0x21;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk forced rc4 keyed then no-iv pair", pair, &state, both, sizeof both,
                                          &both_len);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    seed_sdrtrunk_dmr_replay_keys(&state);
    state.M = 0x21;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk forced rc4 no-iv alone", json_no_iv, &state, alone, sizeof alone,
                                          &alone_len);
    dsd_state_ext_free_all(&state);

    rc |= expect_true("sdrtrunk forced rc4 keyed record wrote a record", keyed_len >= 8U);
    rc |= expect_true("sdrtrunk forced rc4 record with no iv writes nothing alone", alone_len == 0U);
    rc |=
        expect_true("sdrtrunk forced rc4 record with no iv writes nothing after a keyed record", both_len == keyed_len);
    rc |= expect_u8_bits("sdrtrunk forced rc4 keyed record unaffected by the trailing no-iv record", both, keyed,
                         both_len < keyed_len ? both_len : keyed_len);
    return rc;
}

// With no matching row, the pre-existing implicit "key indexed by talkgroup" replay behavior
// must be untouched -- replay workflows depend on it. That convention lives only in
// sdrtrunk_json_apply_forced_algid()'s DMRA branch (state.M in 0x21..0x25): handle_mi has no
// rkey_array[target_id] fallback of its own -- an unmapped target there activates the
// *signaled* key id, not the target-keyed one -- so this fixture forces state.M and drops
// encryption_mi from the token stream entirely, keeping the assertion pointed at the one path
// that implements the behavior it names.
static int
test_sdrtrunk_json_without_map_row_keeps_target_keyed_lookup(void) {
    int rc = 0;
    static const char json[] = "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
                               "\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"3\","
                               "\"to\":\"123\",\"from\":\"456\",\"time\":\"1700000000000\","
                               "\"hex\":\"" K_AMBE_FRAME "\"}";

    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk implicit lookup: allocated", 0);
    }
    dsd_opts* const opts = run.opts;
    dsd_state* const state = run.state;
    state->M = 0x21;

    state->keyloader = 1;
    state->rkey_array[0x03] = 0xAAAAAULL;
    state->rkey_array_loaded[0x03] = 1U;
    // No map row for 123; the implicit lookup keys R off the target id itself.
    state->rkey_array[123] = 0xCCCCCULL;
    state->rkey_array_loaded[123] = 1U;

    rc |= play_sdrtrunk_json_frames("sdrtrunk implicit lookup: the frame plays", json, opts, state, 1U);
    rc |= expect_u64("sdrtrunk implicit lookup preserved", state->R, 0xCCCCCULL);
    sdrtrunk_run_close(&run);
    return rc;
}

// An imported zero key is a key: the implicit talkgroup-keyed lookup loads it, and the RC4 replay keystream is built
// from it (the records decrypt and are written), where a key ID nothing was imported for loads nothing and its
// records stay undecrypted (none written).
static int
test_sdrtrunk_json_imported_zero_key_is_a_key(void) {
    int rc = 0;
    static dsd_state state;
    static const char json_target[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"3\","
        "\"to\":\"123\",\"from\":\"456\",\"time\":\"1700000000000\",\"hex\":\"" K_AMBE_FRAME "\"}";
    static const char json_rc4[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"3\","
        "\"encryption_mi\":\"001122334455667788\",\"to\":\"123\",\"from\":\"456\",\"time\":\"1700000000000\","
        "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\"}";
    unsigned char keyed[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char unkeyed[SDRTRUNK_MAP_RECORD_CAP];
    size_t keyed_len = 0;
    size_t unkeyed_len = 0;

    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk implicit lookup: allocated", 0);
    }
    run.state->M = 0x21;
    run.state->keyloader = 1;
    run.state->R = 0x5555ULL;
    run.state->rkey_array_loaded[123] = 1U;
    rc |= play_sdrtrunk_json_frames("sdrtrunk implicit lookup: the frame plays", json_target, run.opts, run.state, 1U);
    rc |= expect_u64("sdrtrunk implicit lookup loads an imported zero key", run.state->R, 0ULL);
    rc |= expect_int("sdrtrunk implicit lookup marks the zero key present", run.state->scalar_key_present[0], 1);
    sdrtrunk_run_close(&run);

    DSD_MEMSET(&state, 0, sizeof state);
    state.keyloader = 1;
    state.rkey_array_loaded[3] = 1U;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk rc4 imported zero key", json_rc4, &state, keyed, sizeof keyed,
                                          &keyed_len);
    dsd_state_ext_free_all(&state);
    DSD_MEMSET(&state, 0, sizeof state);
    state.keyloader = 1;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk rc4 absent key", json_rc4, &state, unkeyed, sizeof unkeyed,
                                          &unkeyed_len);
    dsd_state_ext_free_all(&state);
    rc |= expect_true("sdrtrunk rc4 imported zero key decrypts the records", keyed_len >= 24U);
    rc |= expect_true("sdrtrunk rc4 absent key leaves them undecrypted", unkeyed_len == 0U);
    return rc;
}

// A P25 AES-256 replay record needs the whole key: with all four segments imported (zero values allowed) the
// records decrypt and are written; with three of them they stay undecrypted and none is.
static int
test_sdrtrunk_json_incomplete_aes_key_refused(void) {
    int rc = 0;
    static dsd_state state;
    static const char json[] =
        "{\"version\":\"1\",\"protocol\":\"APCO25-PHASE1\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"132\",\"encryption_key_id\":\"7\",\"encryption_mi\":\"0011223344556677\","
        "\"hex\":\"000000000000000000000000000000000000\"}";
    static const int offsets[4] = {0x000, 0x101, 0x201, 0x301};
    unsigned char out[SDRTRUNK_MAP_RECORD_CAP];
    size_t complete_len = 0;
    size_t partial_len = 0;
    for (int segments = 4; segments >= 3; segments--) {
        DSD_MEMSET(&state, 0, sizeof state);
        state.keyloader = 1;
        for (int seg = 0; seg < segments; seg++) {
            state.rkey_array_loaded[7 + offsets[seg]] = 1U;
        }
        rc |= capture_sdrtrunk_replay_records(segments == 4 ? "sdrtrunk aes256 complete" : "sdrtrunk aes256 partial",
                                              json, &state, out, sizeof out,
                                              segments == 4 ? &complete_len : &partial_len);
        dsd_state_ext_free_all(&state);
    }
    rc |= expect_true("sdrtrunk aes256 complete key decrypts the records", complete_len >= 12U);
    rc |= expect_true("sdrtrunk aes256 three segments leave them undecrypted", partial_len == 0U);
    return rc;
}

// sdrtrunk_json_handle_mi() also serves P25 replay, where ctx->key_id (a uint16_t; P25 signals a
// full 16-bit KID) must reach keyring_activate_slot_with_kid() at full width, not narrowed to
// the DMR resolver's uint8_t. Neither P25 fixture above sets state.keyloader = 1, so nothing
// else in this file exercises this activation block on the P25 path. rkey_array is seeded at
// both the real key id (4660) and the 8-bit-truncated one (4660 & 0xFF == 0x34) with
// distinguishable material so a reintroduced narrowing cast lands on the wrong value instead of
// silently matching.
static int
test_sdrtrunk_json_p25_replay_keyloader_uses_full_width_key_id(void) {
    int rc = 0;
    static const char json[] =
        "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"129\",\"encryption_key_id\":\"4660\","
        "\"encryption_mi\":\"001122334455667788\",\"to\":\"55\",\"from\":\"66\",\"time\":\"1700000000000\","
        "\"hex\":\"" K_P25P1_FRAME "\"}";

    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk p25 keyloader: allocated", 0);
    }
    dsd_opts* const opts = run.opts;
    dsd_state* const state = run.state;

    state->keyloader = 1;
    state->rkey_array[4660] = 0xDDDDDULL;
    state->rkey_array_loaded[4660] = 1U;
    // Decoy at the 8-bit-truncated index: a reintroduced (uint8_t) cast would land here instead.
    state->rkey_array[0x34] = 0xEEEEEULL;
    state->rkey_array_loaded[0x34] = 1U;

    rc |= play_sdrtrunk_json_frames("sdrtrunk p25 keyloader: the frame plays", json, opts, state, 1U);
    rc |= expect_u64("sdrtrunk p25 keyloader full-width key id", state->R, 0xDDDDDULL);
    sdrtrunk_run_close(&run);
    return rc;
}

// The DMR branch of that same block narrows the key id to the resolver's uint8_t, so a record
// whose "encryption_key_id" does not fit a byte has to skip the resolver rather than be truncated
// into rkey_array[id & 0xFF]. DMR signals a byte-wide KEY ID, so only a malformed record gets
// here -- and a malformed record the map does not cover has to behave exactly as it did before
// the map existed. The reference run signals 52 (== 4660 & 0xFF) against the same seeded keyring:
// under a reintroduced narrowing the two runs would decrypt identically instead of differing.
static int
test_sdrtrunk_json_dmr_replay_oversized_key_id_keeps_full_width(void) {
    int rc = 0;
    static dsd_state state;
    static const char json_wide[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"4660\","
        "\"encryption_mi\":\"001122334455667788\",\"to\":\"123\",\"from\":\"456\",\"time\":\"1700000000000\","
        "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\"}";
    static const char json_truncated[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"52\","
        "\"encryption_mi\":\"001122334455667788\",\"to\":\"123\",\"from\":\"456\",\"time\":\"1700000000000\","
        "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\"}";
    unsigned char wide[SDRTRUNK_MAP_RECORD_CAP];
    unsigned char truncated[SDRTRUNK_MAP_RECORD_CAP];
    size_t wide_len = 0;
    size_t truncated_len = 0;

    DSD_MEMSET(&state, 0, sizeof state);
    state.keyloader = 1;
    state.rkey_array[4660] = 0xD1D2D3D4D5ULL;
    state.rkey_array_loaded[4660] = 1U;
    // Decoy at the 8-bit-truncated index (4660 & 0xFF == 0x34 == 52).
    state.rkey_array[0x34] = 0xE1E2E3E4E5ULL;
    state.rkey_array_loaded[0x34] = 1U;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk dmr oversized key id", json_wide, &state, wide, sizeof wide,
                                          &wide_len);
    rc |= expect_u64("sdrtrunk dmr oversized key id activates full width", state.R, 0xD1D2D3D4D5ULL);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&state, 0, sizeof state);
    state.keyloader = 1;
    state.rkey_array[4660] = 0xD1D2D3D4D5ULL;
    state.rkey_array_loaded[4660] = 1U;
    state.rkey_array[0x34] = 0xE1E2E3E4E5ULL;
    state.rkey_array_loaded[0x34] = 1U;
    rc |= capture_sdrtrunk_replay_records("sdrtrunk dmr truncated key id", json_truncated, &state, truncated,
                                          sizeof truncated, &truncated_len);
    dsd_state_ext_free_all(&state);

    rc |= expect_true("sdrtrunk dmr oversized key id wrote records", wide_len >= 24U && truncated_len == wide_len);
    rc |= expect_true("sdrtrunk dmr oversized key id is not the truncated one",
                      wide_len != truncated_len || memcmp(wide, truncated, wide_len) != 0);
    return rc;
}

// sdrtrunk_json_apply_dmr_tg_key_map() keys its lookup on ctx->target_id alone --
// keyring_dmr_effective_kid() never reads signaled_kid to decide whether a row matches, only as
// the unmapped fallback value -- so an oversized signaled key id does not, by itself, stop a real
// map row for the record's own talkgroup from being found. Only the <= 0xFF width guard does that,
// by leaving `mapped` at 0 before the lookup ever runs. Without the guard, this function re-runs
// once "to" lands (it runs on every token) and would apply the mapped key's material, overwriting
// the full-width activation test_..._keeps_full_width() above already pins for handle_mi's own
// path -- the exact same-file publish/gate divergence the design exists to prevent. This is that
// test with a matching map row added: the row must still be refused, and state->R must still come
// from the full-width signaled key, not the mapped one.
static int
test_sdrtrunk_json_dmr_replay_oversized_key_id_ignores_a_matching_map_row(void) {
    int rc = 0;
    static dsd_state state;
    static const char json_wide[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"4660\","
        "\"encryption_mi\":\"001122334455667788\",\"to\":\"123\",\"from\":\"456\",\"time\":\"1700000000000\","
        "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\"}";
    unsigned char out[SDRTRUNK_MAP_RECORD_CAP];
    size_t out_len = 0;

    DSD_MEMSET(&state, 0, sizeof state);
    state.keyloader = 1;
    state.rkey_array[4660] = 0xD1D2D3D4D5ULL;
    state.rkey_array_loaded[4660] = 1U;
    // Decoy at the 8-bit-truncated index (4660 & 0xFF == 0x34).
    state.rkey_array[0x34] = 0xE1E2E3E4E5ULL;
    state.rkey_array_loaded[0x34] = 1U;
    // A real row for the talkgroup this record signals ("to":"123" == SDRTRUNK_MAP_TG). It would
    // win if the width guard were missing, since the map lookup does not consult signaled_kid.
    state.rkey_array[SDRTRUNK_MAP_MAPPED_KID] = 0xF1F2F3F4F5ULL;
    state.rkey_array_loaded[SDRTRUNK_MAP_MAPPED_KID] = 1U;
    state.dmr_tg_key_map_tg[0] = SDRTRUNK_MAP_TG;
    state.dmr_tg_key_map_kid[0] = SDRTRUNK_MAP_MAPPED_KID;
    state.dmr_tg_key_map_count = 1;

    rc |= capture_sdrtrunk_replay_records("sdrtrunk dmr oversized key id ignores map row", json_wide, &state, out,
                                          sizeof out, &out_len);
    rc |= expect_u64("sdrtrunk dmr oversized key id row refused, full width kept", state.R, 0xD1D2D3D4D5ULL);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_sdrtrunk_json_p25p2_encryption_metadata_updates_event(void) {
    int rc = 0;
    static const char json[] =
        "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE2\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"132\",\"encryption_key_id\":\"8738\","
        "\"encryption_mi\":\"0011223344556677\",\"to\":\"55\",\"from\":\"66\",\"time\":\"1700000000000\","
        "\"hex\":\"" K_AMBE_FRAME "\"}";

    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk p25p2: allocated", 0);
    }
    dsd_opts* const opts = run.opts;
    dsd_state* const state = run.state;

    rc |= play_sdrtrunk_json_frames("sdrtrunk p25p2: the frame plays", json, opts, state, 1U);
    const Event_History* item = &state->event_history_s[0].Event_History_Items[0];
    rc |= expect_int("sdrtrunk p25p2 crypto state", state->p25_crypto_state[0], DSD_P25_CRYPTO_BLOCKED);
    rc |= expect_int("sdrtrunk p25p2 event encrypted", item->enc, 1);
    rc |= expect_int("sdrtrunk p25p2 event algid", item->enc_alg, 0x84);
    rc |= expect_u16("sdrtrunk p25p2 event key id", item->enc_key, 0x2222);
    rc |= expect_u64("sdrtrunk p25p2 event mi", item->mi, 0x0011223344556677ULL);

    sdrtrunk_run_close(&run);
    return rc;
}

static int
test_sdrtrunk_json_invalid_numeric_fields_reset_to_zero(void) {
    int rc = 0;
    static const char json[] =
        "{\"protocol\":\"DMR\",\"call_type\":\"PRIVATE\",\"encrypted\":\"false\",\"to\":\"notnum\","
        "\"from\":\"bad\",\"frames\":[{\"time\":\"bad0000000\",\"hex\":\"" K_AMBE_FRAME "\"}]}";

    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("sdrtrunk invalid fields: allocated", 0);
    }
    dsd_opts* const opts = run.opts;
    dsd_state* const state = run.state;

    const dsd_call_observation seeded = {
        .protocol = DSD_SYNC_DMR_BS_DATA_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 111U,
        .policy_target_id = 111U,
        .ota_source_id = 222U,
    };
    rc |= expect_true("sdrtrunk seed prior canonical call",
                      dsd_call_state_observe(state, &seeded, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_call_snapshot prior = {0};
    rc |= expect_true("sdrtrunk prior canonical call available", dsd_call_state_get(state, 0U, &prior) > 0);

    rc |= play_sdrtrunk_json_frames("sdrtrunk invalid fields: the frame plays", json, opts, state, 1U);
    dsd_call_snapshot call = {0};
    rc |= expect_true("sdrtrunk invalid canonical call available", dsd_call_state_get(state, 0U, &call) > 0);
    rc |= expect_true("sdrtrunk invalid fields begin fresh epoch", call.epoch != prior.epoch);
    rc |= expect_u64("sdrtrunk invalid target zero", call.ota_target_id, 0U);
    rc |= expect_u64("sdrtrunk invalid source zero", call.ota_source_id, 0U);
    rc |= expect_int("sdrtrunk private call", (int)call.kind, DSD_CALL_KIND_PRIVATE_VOICE);
    rc |= expect_u64("sdrtrunk invalid time zero",
                     (uint64_t)state->event_history_s[0].Event_History_Items[0].event_time, 0ULL);
    sdrtrunk_run_close(&run);

    return rc;
}

/* Issue #661: a protocol token creates no capture; the first voice frame recorded under it does. A token with no voice
   behind it leaves the folder empty. */
static int
test_sdrtrunk_json_protocol_token_alone_creates_no_capture(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static const char json[] = "{\"protocol\":\"DMR\",\"encrypted\":\"false\"}";

    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_sdrtrunk_mbe")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof opts.mbe_out_dir, "%s%c", dir, dsd_test_path_sep());
    opts.playfiles = 1;
    state.event_history_s = history;

    rc |= run_sdrtrunk_json(json, &opts, &state);
    rc |= expect_int("sdrtrunk token only: no capture flag", opts.mbe_out, 0);
    rc |= expect_true("sdrtrunk token only: no handle", opts.mbe_out_f == NULL);
    rc |= expect_int("sdrtrunk token only: folder empty", count_dir_files(dir), 0);

    dsd_state_ext_free_all(&state);
    remove_dir_tree(dir);
    return rc;
}

/* Issue #1127: the SDRTrunk replay writers record each frame from the result it was synthesized with. A clear P25
   Phase 1 frame's .imc record has the C0 and C4 context of its hard-decision decode; the same frame under an RC4
   keystream, which changes its bits after the channel decode and so leaves the synthesis no context, has none. A
   clear DMR frame's .amb record has its C0 count behind the flag and the marks of a hard decode. */
static int
test_sdrtrunk_json_capture_records_carry_the_decode(void) {
    static const char json_p25[] =
        "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
        "\"hex\":\"000000000000000000000000000000000000\",\"hex\":\"000000000000000000000000000000000000\"}";
    static const char json_p25_rc4[] =
        "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"to\":\"1\",\"from\":\"2\","
        "\"encrypted\":\"true\",\"encryption_algorithm\":\"170\",\"encryption_key_id\":\"7\","
        "\"encryption_mi\":\"0011223344556677\",\"frames\":[{\"hex\":\"000000000000000000000000000000000000\"},"
        "{\"hex\":\"000000000000000000000000000000000000\"}]}";
    static const char json_dmr[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
        "\"hex\":\"000000000000000000\",\"hex\":\"000000000000000000\"}";

    static const struct {
        const char* tag;
        const char* json;
        size_t record;
        int keyed;
    } cases[] = {
        {"sdrtrunk records: P25 Phase 1", json_p25, 13U, 0},
        {"sdrtrunk records: P25 Phase 1 RC4", json_p25_rc4, 13U, 1},
        {"sdrtrunk records: DMR", json_dmr, 8U, 0},
    };

    int rc = 0;
    unsigned char clear_p25[2U * 13U];
    DSD_MEMSET(clear_p25, 0, sizeof clear_p25);
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        unsigned char records[4U * 13U];
        size_t size = 0;
        static mbe_parms cur, prev, prev_enhanced;
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (state == NULL) {
            return 1;
        }
        /* The frames are synthesized: a record of a synthesis that failed keeps nothing. */
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        state->cur_mp = &cur;
        state->prev_mp = &prev;
        state->prev_mp_enhanced = &prev_enhanced;
        if (cases[c].keyed) {
            state->R = 0x0102030405ULL;
        }
        rc |= capture_sdrtrunk_replay_records(cases[c].tag, cases[c].json, state, records, sizeof records, &size);
        rc |= expect_true(cases[c].tag, size == 2U * cases[c].record);
        for (size_t i = 0; i < 2U && size == 2U * cases[c].record; i++) {
            const unsigned char* rec = &records[i * cases[c].record];
            if (cases[c].record == 8U) {
                rc |= expect_true("sdrtrunk records: amb C0 count kept", (rec[0] & DSD_MBE_AMB_ERR_FLAG) != 0U);
                rc |= expect_int("sdrtrunk records: amb marks of a hard decode",
                                 (int)(rec[7] & (unsigned char)~DSD_MBE_AMB_TAIL_BIT), (int)DSD_MBE_AMB_TAIL_MARKED);
            } else if (!cases[c].keyed) {
                rc |= expect_int("sdrtrunk records: imc context of a hard decode",
                                 (int)(rec[12] & (DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT | DSD_MBE_IMC_PROVOICE)),
                                 (int)DSD_MBE_IMC_CONTEXT);
                DSD_MEMCPY(&clear_p25[i * 13U], rec, 13U);
            } else {
                rc |= expect_true("sdrtrunk records: the keystream changed the frame",
                                  memcmp(rec + 1, &clear_p25[(i * 13U) + 1U], 11U) != 0);
                rc |= expect_byte("sdrtrunk records: a decrypted frame's record has no context", rec[12], 0x00);
            }
        }
        dsd_state_ext_free_all(state);
        free(state);
    }
    return rc;
}

/* A second protocol token in one file starts a capture of its own, in its own format, even before any dispatch has
   ever run (the frame's protocol is the token's). */
static int
test_sdrtrunk_json_second_protocol_gets_its_own_capture(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static const char json_formats[] =
        "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
        "\"hex\":\"000000000000000000000000000000000000\",\"protocol\":\"DMR\",\"hex\":\"000000000000000000\"}";
    static const char json_owners[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
        "\"hex\":\"000000000000000000\",\"protocol\":\"APCO25-PHASE2\",\"hex\":\"000000000000000000\"}";

    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_sdrtrunk_two")) {
        return 1;
    }
    long size = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof opts.mbe_out_dir, "%s", dir);
    opts.playfiles = 1;
    opts.floating_point = 1;
    state.event_history_s = history;
    rc |= run_sdrtrunk_json(json_formats, &opts, &state);
    rc |= expect_true("sdrtrunk two formats: closed at eof", opts.mbe_out_f == NULL);
    rc |= expect_int("sdrtrunk two formats: one imc", count_capture_files(dir, ".imc", &size), 1);
    rc |= expect_true("sdrtrunk two formats: imc holds the imbe record", size == 4 + 13);
    rc |= expect_int("sdrtrunk two formats: no imb", count_capture_files(dir, ".imb", NULL), 0);
    rc |= expect_int("sdrtrunk two formats: one amb", count_capture_files(dir, ".amb", &size), 1);
    rc |= expect_true("sdrtrunk two formats: amb holds the ambe record", size == 4 + 8);
    remove_dir_tree(dir);
    (void)dsd_mkdir(dir, 0700);
    dsd_state_ext_free_all(&state);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof opts.mbe_out_dir, "%s", dir);
    opts.playfiles = 1;
    opts.floating_point = 1;
    state.event_history_s = history;
    rc |= run_sdrtrunk_json(json_owners, &opts, &state);
    rc |= expect_int("sdrtrunk two owners: two amb", count_capture_files(dir, ".amb", &size), 2);
    rc |= expect_true("sdrtrunk two owners: one record each", size == 2L * (4 + 8));

    dsd_state_ext_free_all(&state);
    remove_dir_tree(dir);
    return rc;
}

static int
test_sdrtrunk_json_hex_voice_writes_unencrypted_mbe_records(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static const char json[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
        "\"hex\":\"000000000000000000\"}";
    unsigned char bytes[8] = {0};
    size_t got = 0;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    opts.playfiles = 1;
    opts.floating_point = 1;
    state.event_history_s = history;

    FILE* out = tmpfile();
    if (!out) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        return 1;
    }
    opts.mbe_out_f = out;

    rc |= run_sdrtrunk_json(json, &opts, &state);
    fflush(out);
    if (fseek(out, 0, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "fseek(sdrtrunk hex output) failed\n");
        rc = 1;
    }
    clearerr(out);
    got = fread(bytes, 1, sizeof bytes, out);
    if (ferror(out)) {
        DSD_FPRINTF(stderr, "fread(sdrtrunk hex output) failed\n");
        rc = 1;
    }
    rc |= expect_u16("sdrtrunk hex ambe record size", (uint16_t)got, 8);
    rc |= expect_int("sdrtrunk hex dmr synctype", state.synctype, DSD_SYNC_DMR_BS_DATA_POS);
    rc |= expect_int("sdrtrunk hex dmr slot", state.currentslot, 0);

    fclose(out);
    opts.mbe_out_f = NULL;
    return rc;
}

/* A clean AMBE 3600x2450 voice frame, as SDRTrunk records DMR voice: 36 dibits
 * in transmit order, two per hex digit. Sent twice from a fresh vocoder state it
 * decodes, with no corrected errors, to voice peaking near 7200 on the int16
 * scale. It is 49 parameter bits packed with mbelib-neo's
 * mbe_quality_frame_from_data() (tools/quality) and mapped to dibits through
 * dsd_ambe_2450_dibit_map. */
static const char k_sdrtrunk_dmr_voice_hex[] = "3ABF032D9ADEE4CB50";

/* SDRTrunk JSON playback runs every frame it synthesizes through the voice chain as soon as it is made, as the vocoder
 * does, so a frame it then withholds (encrypted, no key) still moves the filter and the gain on (issue #653): when
 * playback turns decryptable partway (DMR AES late entry), the chain picks up from the call, not from stale state. */
static int
test_sdrtrunk_json_withheld_frames_run_the_voice_chain(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static mbe_parms cur, prev, prev_enhanced;
    int rc = 0;

    char json[320];
    DSD_SNPRINTF(json, sizeof json,
                 "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
                 "\"encryption_algorithm\":\"36\",\"encryption_key_id\":\"9\","
                 "\"frames\":[{\"hex\":\"%s\"},{\"hex\":\"%s\"}]}",
                 k_sdrtrunk_dmr_voice_hex, k_sdrtrunk_dmr_voice_hex);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    opts.playfiles = 1;
    opts.floating_point = 1;
    opts.use_hpf_d = 1;
    state.event_history_s = history;
    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    state.cur_mp = &cur;
    state.prev_mp = &prev;
    state.prev_mp_enhanced = &prev_enhanced;

    rc |= run_sdrtrunk_json(json, &opts, &state);
    rc |= expect_true("sdrtrunk withheld frames move the high-pass",
                      fabs(state.voice_hpf[0].s1) > 1e-9 || fabs(state.voice_hpf[0].s2) > 1e-9);
    // They run the speech AGC as frames it cannot decode: its gain and limiter apply, and nothing learns from them.
    const dsd_speech_agc* agc = dsd_voice_level_agc(&state, 0);
    rc |= expect_true("sdrtrunk withheld frames run the speech AGC as undecodable",
                      agc != NULL && agc->frames == 2U && agc->decodable_prev == 0 && agc->learned.commits == 0);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* mbelib-neo's float PCM is int16 / 7. SDRTrunk JSON playback scales each frame
 * to the int16 scale its WAV writers expect, as live decode does, so a per-call
 * WAV holds the PCM mbe_floattoshort() makes of the frames, not a 7th of it. */
static int
test_sdrtrunk_json_voice_wav_is_pcm16_scale(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    int rc = 0;

    char ambe_fr[4][24];
    DSD_MEMSET(ambe_fr, 0, sizeof ambe_fr);
    for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
        const int nibble = dsd_hex_nibble_value((unsigned char)k_sdrtrunk_dmr_voice_hex[i / 2U]);
        if (nibble < 0) {
            DSD_FPRINTF(stderr, "sdrtrunk pcm16 frame: bad hex digit\n");
            return 1;
        }
        const unsigned dibit = ((unsigned)nibble >> ((i % 2U) ? 0U : 2U)) & 0x3U;
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        ambe_fr[map->high_row][map->high_col] = (char)((dibit >> 1U) & 1U);
        ambe_fr[map->low_row][map->low_col] = (char)(dibit & 1U);
    }
    short want[320];
    static mbe_parms cur, prev, prev_enhanced;
    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    int peak = 0;
    for (size_t frame = 0; frame < 2U; frame++) {
        char ambe_d[49] = {0};
        float audio[160] = {0};
        mbe_process_result result;
        rc |= expect_int("sdrtrunk pcm16 reference decode",
                         mbe_decodeAmbe3600x2450Frame((const char (*)[24])ambe_fr, ambe_d, &result), 0);
        rc |= expect_true("sdrtrunk pcm16 reference synthesis",
                          mbe_processAmbe2450Dataf(audio, &result, ambe_d, &cur, &prev, &prev_enhanced) >= 0);
        mbe_floattoshort(audio, want + (frame * 160U));
    }
    for (int i = 0; i < 320; i++) {
        const int magnitude = want[i] < 0 ? -want[i] : want[i];
        peak = magnitude > peak ? magnitude : peak;
    }
    rc |= expect_true("sdrtrunk pcm16 reference is audible", peak >= 4000);

    char json[256];
    DSD_SNPRINTF(json, sizeof json,
                 "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"encrypted\":false,"
                 "\"frames\":[{\"hex\":\"%s\"},{\"hex\":\"%s\"}]}",
                 k_sdrtrunk_dmr_voice_hex, k_sdrtrunk_dmr_voice_hex);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    opts.playfiles = 1;
    opts.floating_point = 1;
    opts.dmr_stereo_wav = 1;
    // A fixed unity gain with the high-pass off leaves the voice chain (issue #653) a pass-through, so the WAV shows
    // the scale alone.
    opts.audio_gain = 1.0f;
    opts.audio_gainR = 1.0f;
    state.event_history_s = history;
    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    state.cur_mp = &cur;
    state.prev_mp = &prev;
    state.prev_mp_enhanced = &prev_enhanced;

    char wav_path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(wav_path, sizeof wav_path, "sdrtrunk_json_pcm16");
    if (fd < 0) {
        return 1;
    }
    dsd_close(fd);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    info.samplerate = 8000;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    opts.wav_out_f = sf_open(wav_path, SFM_WRITE, &info);
    if (!opts.wav_out_f) {
        (void)remove(wav_path);
        return 1;
    }

    rc |= run_sdrtrunk_json(json, &opts, &state);
    sf_close(opts.wav_out_f);
    opts.wav_out_f = NULL;

    short got[320];
    DSD_MEMSET(got, 0, sizeof got);
    DSD_MEMSET(&info, 0, sizeof info);
    SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
    rc |= expect_true("sdrtrunk pcm16 wav readable", written != NULL);
    if (written) {
        rc |= expect_int("sdrtrunk pcm16 wav frames", (int)sf_read_short(written, got, 320), 320);
        sf_close(written);
    }
    int worst = 0;
    for (int i = 0; i < 320; i++) {
        const int difference = (int)got[i] - (int)want[i];
        const int magnitude = difference < 0 ? -difference : difference;
        worst = magnitude > worst ? magnitude : worst;
    }
    rc |= expect_true("sdrtrunk voice wav matches mbe_floattoshort", worst <= 1);
    dsd_state_ext_free_all(&state);
    (void)remove(wav_path);
    return rc;
}

/* The talkgroup policies a recording test replays its call (talkgroup 1234) under, in order: two that block recording,
 * then two that record. --record-unknown-only (issue #708) blocks a talkgroup with a row and records one without. */
enum {
    RECORD_POLICY_MODE_B,
    RECORD_POLICY_KNOWN_UNKNOWN_ONLY,
    RECORD_POLICY_UNKNOWN_UNKNOWN_ONLY,
    RECORD_POLICY_NO_ROW,
    RECORD_POLICY_CASES
};

static int
apply_record_policy(dsd_opts* opts, dsd_state* state, int policy) {
    opts->record_unknown_only =
        policy == RECORD_POLICY_KNOWN_UNKNOWN_ONLY || policy == RECORD_POLICY_UNKNOWN_UNKNOWN_ONLY;
    if (policy == RECORD_POLICY_MODE_B) {
        return expect_int("record policy blocked row", dsd_tg_policy_set_mode(state, 1234, 1234, "B"), 0);
    }
    if (policy == RECORD_POLICY_KNOWN_UNKNOWN_ONLY) {
        return expect_int("record policy listed row", dsd_tg_policy_set_mode(state, 1234, 1234, "A"), 0);
    }
    return 0;
}

/* A replayed DMR call to 1234 from 5678 in SDRTrunk's shape (one record, its members in the writer's order). */
static const char k_sdrtrunk_policy_json[] =
    "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\","
    "\"encrypted\":false,\"frames\":[{\"hex\":\"000000000000000000\"}]}";
/* The same call in a shape SDRTrunk never writes: a string "version" and "encrypted", a record-level "hex". */
static const char k_sdrtrunk_nonstandard_json[] =
    "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
    "\"to\":\"1234\",\"from\":\"5678\",\"hex\":\"000000000000000000\"}";

/* SDRTrunk JSON playback writes its static and per-call WAVs itself; both
 * honour the replayed call's talkgroup policy, as live decode does. A file not in
 * SDRTrunk's shape (issue #888) writes its static WAV as before, but none of its
 * audio reaches the per-call WAV, whatever the policy allows. Before, it was
 * written there and removed only when the recording closed. */
static int
test_sdrtrunk_json_wav_honors_talkgroup_policy(void) {
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    int rc = 0;
    /* Static and per-call WAVs of the file in SDRTrunk's shape, then of the one in no shape of SDRTrunk's. */
    for (int leg = 0; leg < 4; ++leg) {
        const int per_call = leg % 2;
        const int nonstandard = leg >= 2;
        const char* json = nonstandard ? k_sdrtrunk_nonstandard_json : k_sdrtrunk_policy_json;
        for (int policy = 0; policy < RECORD_POLICY_CASES; ++policy) {
            const int blocked = policy <= RECORD_POLICY_KNOWN_UNKNOWN_ONLY || (nonstandard && per_call);
            DSD_MEMSET(&opts, 0, sizeof opts);
            DSD_MEMSET(&state, 0, sizeof state);
            DSD_MEMSET(history, 0, sizeof history);
            opts.playfiles = 1;
            opts.floating_point = 1;
            state.event_history_s = history;
            char wav_path[DSD_TEST_PATH_MAX];
            const int fd = dsd_test_mkstemp(wav_path, sizeof wav_path, "sdrtrunk_json_wav");
            if (fd < 0) {
                return 1;
            }
            dsd_close(fd);
            SF_INFO info;
            DSD_MEMSET(&info, 0, sizeof info);
            info.samplerate = 8000;
            info.channels = per_call ? 1 : 2;
            info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
            opts.wav_out_f = sf_open(wav_path, SFM_WRITE, &info);
            if (!opts.wav_out_f) {
                (void)remove(wav_path);
                return 1;
            }
            if (per_call) {
                opts.dmr_stereo_wav = 1;
            } else {
                opts.static_wav_file = 1;
            }
            rc |= apply_record_policy(&opts, &state, policy);

            rc |= run_sdrtrunk_json(json, &opts, &state);
            sf_close(opts.wav_out_f);
            opts.wav_out_f = NULL;

            DSD_MEMSET(&info, 0, sizeof info);
            SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
            rc |= expect_true("sdrtrunk wav readable", written != NULL);
            if (written) {
                sf_close(written);
            }
            const char* what =
                blocked ? "sdrtrunk wav omits blocked talkgroup" : "sdrtrunk wav records allowed talkgroup";
            if (nonstandard && per_call) {
                what = "sdrtrunk per-call wav omits a file not in SDRTrunk's shape";
            }
            rc |= expect_int(what, info.frames > 0, !blocked);
            dsd_state_ext_free_all(&state);
            (void)remove(wav_path);
        }
    }
    return rc;
}

/* SDRTrunk JSON playback's MBE capture answers to the replayed call's talkgroup
 * policy like its WAVs. */
static int
test_sdrtrunk_json_mbe_capture_honors_talkgroup_policy(void) {
    static const char json[] =
        "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"false\","
        "\"to\":\"1234\",\"from\":\"5678\",\"hex\":\"000000000000000000\"}";
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    int rc = 0;
    for (int policy = 0; policy < RECORD_POLICY_CASES; ++policy) {
        const int blocked = policy <= RECORD_POLICY_KNOWN_UNKNOWN_ONLY;
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        DSD_MEMSET(history, 0, sizeof history);
        opts.playfiles = 1;
        opts.floating_point = 1;
        state.event_history_s = history;
        FILE* out = tmpfile();
        if (!out) {
            return 1;
        }
        opts.mbe_out_f = out;
        rc |= apply_record_policy(&opts, &state, policy);
        rc |= run_sdrtrunk_json(json, &opts, &state);
        (void)fflush(out);
        (void)fseek(out, 0, SEEK_END);
        rc |= expect_int(blocked ? "sdrtrunk capture omits blocked talkgroup"
                                 : "sdrtrunk capture keeps allowed talkgroup",
                         ftell(out) > 0, !blocked);
        fclose(out);
        opts.mbe_out_f = NULL;
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

static int
test_sdrtrunk_json_hex_voice_blocks_encrypted_without_keystream(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    static const char json[] =
        "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"encrypted\":\"true\","
        "\"encryption_algorithm\":\"129\",\"encryption_key_id\":\"7\",\"encryption_mi\":\"0011223344556677\","
        "\"hex\":\"000000000000000000000000000000000000\"}";
    unsigned char byte = 0xFF;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    opts.playfiles = 1;
    opts.floating_point = 1;
    state.event_history_s = history;

    FILE* out = tmpfile();
    if (!out) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        return 1;
    }
    opts.mbe_out_f = out;

    rc |= run_sdrtrunk_json(json, &opts, &state);
    fflush(out);
    if (fseek(out, 0, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "fseek(sdrtrunk encrypted output) failed\n");
        rc = 1;
    }
    clearerr(out);
    int empty_check = fgetc(out);
    if (empty_check == EOF && ferror(out)) {
        DSD_FPRINTF(stderr, "fgetc(sdrtrunk encrypted output) failed\n");
        rc = 1;
    }
    rc |= expect_int("sdrtrunk encrypted hex writes no mbe record", empty_check, EOF);
    rc |= expect_byte("sdrtrunk encrypted hex sentinel unchanged", byte, 0xFF);
    rc |= expect_int("sdrtrunk encrypted hex p25 synctype", state.synctype, DSD_SYNC_P25P1_POS);
    rc |= expect_int("sdrtrunk encrypted hex algid", state.payload_algid, 0x81);
    rc |= expect_u16("sdrtrunk encrypted hex key id", state.payload_keyid, 7);
    rc |= expect_u64("sdrtrunk encrypted hex mi", state.payload_mi, 0x0011223344556677ULL);

    fclose(out);
    opts.mbe_out_f = NULL;
    return rc;
}

static int
run_sdrtrunk_voice_record_case(const char* tag, const char* json, dsd_state* state, size_t min_record_bytes) {
    int rc = 0;
    static dsd_opts opts;
    static Event_History_I history[2];

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(history, 0, sizeof history);
    opts.playfiles = 1;
    opts.floating_point = 1;
    opts.slot1_on = 1;
    state->event_history_s = history;

    FILE* out = tmpfile();
    if (!out) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        return 1;
    }
    opts.mbe_out_f = out;

    rc |= run_sdrtrunk_json(json, &opts, state);
    rc |= expect_int(tag, fflush(out), 0);
    if (fseek(out, 0, SEEK_SET) != 0) {
        DSD_FPRINTF(stderr, "fseek(%s) failed\n", tag);
        rc = 1;
    }
    clearerr(out);
    int first = fgetc(out);
    if (first == EOF && ferror(out)) {
        DSD_FPRINTF(stderr, "fgetc(%s) failed\n", tag);
        rc = 1;
    }
    rc |= expect_true(tag, first != EOF);
    if (first != EOF) {
        size_t bytes = 1;
        while (fgetc(out) != EOF) {
            bytes++;
        }
        if (ferror(out)) {
            DSD_FPRINTF(stderr, "fgetc(%s) failed\n", tag);
            rc = 1;
        }
        rc |= expect_true(tag, bytes >= min_record_bytes);
    }

    fclose(out);
    opts.mbe_out_f = NULL;
    return rc;
}

static int
test_sdrtrunk_json_encrypted_keystreams_write_voice_records(void) {
    int rc = 0;

    struct {
        const char* tag;
        const char* json;
        unsigned long long r;
        unsigned long long k1;
        unsigned long long k2;
        unsigned long long k3;
        unsigned long long k4;
        int forced_m;
        unsigned long long forced_k;
        int want_algid;
        size_t min_record_bytes;
    } cases[] = {
        {"sdrtrunk p25 rc4 record",
         "{\"version\":\"1\",\"protocol\":\"APCO25-PHASE1\",\"encrypted\":\"true\","
         "\"encryption_algorithm\":\"170\",\"encryption_key_id\":\"7\",\"encryption_mi\":\"0011223344556677\","
         "\"hex\":\"000000000000000000000000000000000000\"}",
         0x0102030405ULL, 0, 0, 0, 0, 0, 0, 0xAA, 12},
        {"sdrtrunk p25 des record",
         "{\"version\":\"1\",\"protocol\":\"APCO25-PHASE1\",\"encrypted\":\"true\","
         "\"encryption_algorithm\":\"129\",\"encryption_key_id\":\"7\",\"encryption_mi\":\"0011223344556677\","
         "\"hex\":\"000000000000000000000000000000000000\"}",
         0x0102030405ULL, 0, 0, 0, 0, 0, 0, 0x81, 12},
        {"sdrtrunk p25 aes record",
         "{\"version\":\"1\",\"protocol\":\"APCO25-PHASE1\",\"encrypted\":\"true\","
         "\"encryption_algorithm\":\"137\",\"encryption_key_id\":\"7\",\"encryption_mi\":\"0011223344556677\","
         "\"hex\":\"000000000000000000000000000000000000\"}",
         0, 0x0011223344556677ULL, 0x8899AABBCCDDEEFFULL, 0x1021324354657687ULL, 0x98A9BACBDCEDFE0FULL, 0, 0, 0x89, 12},
        {"sdrtrunk dmr forced bp record",
         "{\"version\":\"2\",\"protocol\":\"DMR\",\"encrypted\":\"false\",\"hex\":\"000000000000000000\"}", 0, 0, 0, 0,
         0, 1, 42, 0, 8},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static dsd_state state;
        DSD_MEMSET(&state, 0, sizeof state);
        state.R = cases[i].r;
        state.K1 = cases[i].k1;
        state.K2 = cases[i].k2;
        state.K3 = cases[i].k3;
        state.K4 = cases[i].k4;
        state.M = cases[i].forced_m;
        state.K = cases[i].forced_k;

        rc |= run_sdrtrunk_voice_record_case(cases[i].tag, cases[i].json, &state, cases[i].min_record_bytes);
        if (cases[i].want_algid != 0) {
            rc |= expect_int(cases[i].tag, state.payload_algid, cases[i].want_algid);
        }
        dsd_state_ext_free_all(&state);
    }

    return rc;
}

// NXDN TS 1-D v1.3 §§7.2.1.1–7.2.1.3: published EHR 1031 Hz tone vectors.
// https://www.qsl.net/kb9mwr/projects/dv/nxdn/NXDN-TS-1-D_v0103.pdf
// Ciphertext bytes also cross-checked against tylerwatt12/known-key-mbe-samples.
static const char nxdn_scrambler_frames[][19] = {
    "2AACF8C7CCA0847464", "EC8EFFD1275856A48A", "A080D29DACE081EC62", "9F14FDC32D06B1644D",
    "B77DA530F731390CC8", "ACCC99F75320B0A406", "C1D05F6188840165EF", "F50AFDC53C4A556850",
    "907962D490353263B8", "957B840478E876CE6C", "E286A4E7CEA481202E", "128CBD810B03F4A7E8",
    "F55FF21A199D644020", "4F489C91B0A7882FDA", "DE2756A9C28A23CB8D", "0E8CBD835C2F1C3664",
};

static const char nxdn_des_ofb_frames[][19] = {
    "5A15117BC1A2267FA5", "FDB29C8B16A43BFC9B", "12119A8C7ED5F4712D", "5CD92943840389B3E7", "667F483093AE6E8012",
    "2C7778404A1AC1299B", "EA0ABC8435BC2943A1", "403684D936BA5D8B82", "9046C209B217777E56", "45CCC260D1E3FE98CA",
    "46AF37612AF2F3C919", "85B75E23B79D259597", "AE7A6D5784C22E53D7", "D6563E77F8652DF7D4", "98942BDC8857F4F52E",
    "959829B3C31A9086D9", "7F9929683AC175A994", "8A5F512DD6F904E6D2", "BC1679CE445EE2B490", "4B7E315EEC9B1C534E",
    "F27899AB1451775575", "0D5D2214E38AFC1CC4", "EAF96DA3D359FA44FB", "BC659A00CE74428F3E", "86A31BAC528074E403",
    "0B621F54051A13994D", "31C5FB690EABA11D71", "3D2F3CFB6AD5A2C740", "57DE8320BE6E3F66E6", "ACFE50291649E11832",
    "3F88465CD4C8440FF4", "D827718948CC6A04B1",
};

static const char nxdn_aes256_frames[][19] = {
    "BD4503BDC7F187AF31", "72FFC7506DB58330D0", "5C0BC6F1471DDE572B", "17D7202AF5EA342472", "4AEF6528DA8145E9BD",
    "916D09EC70C2D7E5FC", "15A25D968FD1A7F14E", "DB6E471655BBA93502", "6579296763DCF3F8CD", "4E97E1AB77B9C8E5C8",
    "A1390C285695DB3667", "BBAE0D4F69A2FC8AFF", "2D60701DF171C735B7", "F40E8FB1BB3F9A558D", "7485751FE484A653BB",
    "644E705B916A310BCF", "50DD37B40C5EBD3638", "6CB7C18B179DB8F2CB", "49245FCEB8D050735F", "7E2D9F89A6ED1FA25F",
    "E894C53A4D7B5AFBBF", "2CB7A7B4B827B6BD42", "D1F438BC58B930432B", "664A0B0155CBE78BBC", "C683C9BAE6002F0D04",
    "E8D8D9ACDA07ADE722", "79B5E87D9E41418C13", "E220F3E27131907C6B", "2948D6C1C2EFA230C0", "73B3D3BCFA3E3BB0C7",
    "00D78E91160FD8FA75", "0FA9A6E8D5160D1F3C",
};

static dsd_state*
nxdn_replay_test_state(unsigned cipher) {
    static const unsigned long long keys[3][4] = {
        {0x0000000000000001ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL},
        {0xABCDEF0123456789ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL},
        {0xABCDEF0123456789ULL, 0xCDEF0123456789ABULL, 0xEF0123456789ABCDULL, 0x0123456789ABCDEFULL}};
    static const unsigned offsets[4] = {0, 0x101, 0x201, 0x301};
    dsd_state* state = calloc(1, sizeof(*state));
    if (state) {
        state->keyloader = 1;
        for (unsigned i = 0; i < 4U; i++) {
            state->rkey_array[1U + offsets[i]] = keys[cipher - 1U][i];
            state->rkey_array_loaded[1U + offsets[i]] = 1;
        }
    }
    return state;
}

/* Whether the seven payload bytes of an AMBE record a capture wrote (@p payload, the record past its error byte) are
   the frame @p frame holds as six packed bytes and its 49th bit, behind the marks @p marks a record of its decode
   carries in the last byte (issue #1127): DSD_MBE_AMB_TAIL_MARKED alone for the hard-decision decodes of SDRTrunk's
   frames. */
static int
ambe_capture_payload_is(const unsigned char* payload, const unsigned char frame[7], unsigned marks) {
    return memcmp(payload, frame, 6U) == 0 && payload[6] == (unsigned char)((frame[6] & DSD_MBE_AMB_TAIL_BIT) | marks);
}

static int
expect_nxdn_tone_records(const unsigned char* records, size_t size, size_t frames) {
    static const unsigned char tone[7] = {0xFE, 0xE2, 0x12, 0x12, 0x12, 0x10, 0x00};
    int rc = expect_true("NXDN decoded frame count", size == frames * 8U);
    if (rc) {
        return rc;
    }
    for (size_t i = 0; i < frames; i++) {
        rc |= expect_true("NXDN decrypted 1031 Hz tone bits",
                          ambe_capture_payload_is(records + i * 8U + 1U, tone, DSD_MBE_AMB_TAIL_MARKED));
    }
    return rc;
}

static int
test_sdrtrunk_nxdn_published_voice_vectors(void) {
    static const struct {
        const char (*frames)[19];
        size_t count;
        size_t repeat;
    } vectors[] = {
        {nxdn_scrambler_frames, 16, 4},
        {nxdn_des_ofb_frames, 32, 1},
        {nxdn_aes256_frames, 32, 1},
    };

    int rc = 0;
    for (unsigned c = 0; c < 3U; c++) {
        dsd_state* state = nxdn_replay_test_state(c + 1U);
        if (!state) {
            return 1;
        }
        char json[12000];
        size_t off = (size_t)DSD_SNPRINTF(json, sizeof(json),
                                          "{\"protocol\":\"NXDN\",\"version\":2,\"encrypted\":true,"
                                          "\"encryption_algorithm\":%u,\"encryption_key_id\":1,",
                                          c + 1U);
        if (c != 0U) {
            off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "\"encryption_mi\":\"ABCDEF1234567890\",");
        }
        off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "\"frames\":[");
        const size_t total = vectors[c].count * vectors[c].repeat;
        for (size_t i = 0; i < total; i++) {
            off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "%s{", i ? "," : "");
            if (i % 4U == 0U) {
                off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "\"tag\":\"SACCH %u\",",
                                            (unsigned)((i / 4U) % 4U + 1U));
            }
            off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "\"hex\":\"%s\"}",
                                        vectors[c].frames[i % vectors[c].count]);
        }
        (void)DSD_SNPRINTF(json + off, sizeof(json) - off, "]}");
        unsigned char records[64U * 8U];
        size_t size = 0;
        rc |= capture_sdrtrunk_replay_records("NXDN published vector", json, state, records, sizeof(records), &size);
        rc |= expect_nxdn_tone_records(records, size, total);
        // A manual key disarms the keyloader without clearing the old CSV contents.
        // Stale indexed material must not override the newly selected manual key.
        state->R = state->rkey_array[1];
        state->K1 = state->rkey_array[1];
        state->K2 = state->rkey_array[1 + 0x101];
        state->K3 = state->rkey_array[1 + 0x201];
        state->K4 = state->rkey_array[1 + 0x301];
        state->rkey_array[1] ^= 0x10U;
        state->keyloader = 0;
        rc |= capture_sdrtrunk_replay_records("NXDN manual key overrides stale CSV", json, state, records,
                                              sizeof(records), &size);
        rc |= expect_nxdn_tone_records(records, size, total);
        dsd_state_ext_free_all(state);
        free(state);
    }
    return rc;
}

static int
test_sdrtrunk_nxdn_missing_context_and_sacch_alignment(void) {
    static const char missing_iv[] = "{\"protocol\":\"NXDN\",\"version\":2,\"encrypted\":true,"
                                     "\"encryption_algorithm\":3,\"encryption_key_id\":1,"
                                     "\"hex\":\"BD4503BDC7F187AF31\"}";
    static const char missing_key[] = "{\"protocol\":\"NXDN\",\"version\":2,\"encrypted\":true,"
                                      "\"encryption_algorithm\":3,\"encryption_key_id\":1,"
                                      "\"encryption_mi\":\"ABCDEF1234567890\",\"frames\":["
                                      "{\"hex\":\"BD4503BDC7F187AF31\"},"
                                      "{\"encryption_key_id\":2,\"hex\":\"72FFC7506DB58330D0\"}]}";
    dsd_state* state = nxdn_replay_test_state(3);
    if (!state) {
        return 1;
    }
    unsigned char records[32];
    size_t size = 0;
    int rc = capture_sdrtrunk_replay_records("NXDN missing IV", missing_iv, state, records, sizeof(records), &size);
    rc |= expect_true("NXDN missing IV stays muted", size == 0U);
    rc |= capture_sdrtrunk_replay_records("NXDN changed to unloaded key", missing_key, state, records, sizeof(records),
                                          &size);
    rc |= expect_nxdn_tone_records(records, size, 1U);
    dsd_state_ext_free_all(state);
    free(state);

    dsd_state* scrambler_state = nxdn_replay_test_state(1);
    if (!scrambler_state) {
        return 1;
    }
    char json[512];
    DSD_SNPRINTF(json, sizeof(json),
                 "{\"protocol\":\"NXDN\",\"version\":2,\"encrypted\":true,"
                 "\"encryption_algorithm\":1,\"encryption_key_id\":1,\"frames\":["
                 "{\"tag\":\"SACCH 1\",\"hex\":\"%s\"},"
                 "{\"tag\":\"SACCH 3\",\"hex\":\"%s\"}]}",
                 nxdn_scrambler_frames[0], nxdn_scrambler_frames[8]);
    rc |= capture_sdrtrunk_replay_records("NXDN skipped SACCH positions", json, scrambler_state, records,
                                          sizeof(records), &size);
    rc |= expect_nxdn_tone_records(records, size, 2U);
    dsd_state_ext_free_all(scrambler_state);
    free(scrambler_state);
    return rc;
}

enum { LOST_FRAME_COUNT = 4, LOST_FRAME_AT = 1 };

/* An encrypted export of LOST_FRAME_COUNT all-zero voice frames of @p digits hex digits after @p head (the record's
   members up to "frames":[), the one at @p lost (-1: none) given @p bad as its "hex" value instead (NULL: a string of
   as many characters that are no hex digit). */
static void
build_lost_frame_json(char* out, size_t cap, const char* head, size_t digits, int lost, const char* bad) {
    char good[40];
    char text[40];
    if (cap == 0U) {
        return;
    }
    if (digits >= sizeof good) {
        out[0] = '\0';
        return;
    }
    DSD_MEMSET(good, '0', digits);
    good[digits] = '\0';
    DSD_MEMSET(text, 'Z', digits);
    text[digits] = '\0';
    size_t off = (size_t)DSD_SNPRINTF(out, cap, "%s", head);
    for (int i = 0; i < LOST_FRAME_COUNT && off < cap; i++) {
        if (i == lost && bad != NULL) {
            off += (size_t)DSD_SNPRINTF(out + off, cap - off, "%s{\"hex\":%s}", i ? "," : "", bad);
        } else {
            off +=
                (size_t)DSD_SNPRINTF(out + off, cap - off, "%s{\"hex\":\"%s\"}", i ? "," : "", i == lost ? text : good);
        }
    }
    if (off < cap) {
        (void)DSD_SNPRINTF(out + off, cap - off, "]}");
    }
}

/* One case of test_sdrtrunk_json_lost_frame_keeps_the_keystream_place(): the call played whole, then with frame @p at
   given @p bad as its "hex" (build_lost_frame_json()). Each pass has a state of its own. */
static int
lost_frame_case_at(const char* label, const char* head, size_t digits, size_t rec, int dmr_keys, const char* bad,
                   int at) {
    unsigned char whole[LOST_FRAME_COUNT * 13];
    unsigned char lost[LOST_FRAME_COUNT * 13];
    size_t whole_len = 0;
    size_t lost_len = 0;
    char json[1024];
    char name[160];
    char tag[200];
    DSD_SNPRINTF(name, sizeof name, "%s, the lost frame's hex %s", label, bad ? bad : "no hex");
    int rc = 0;
    for (int pass = 0; pass < 2; pass++) {
        dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
        if (state == NULL) {
            return expect_true("lost frame: state allocated", 0);
        }
        if (dmr_keys) {
            seed_sdrtrunk_dmr_replay_keys(state);
        } else {
            state->R = 0x0102030405ULL;
        }
        build_lost_frame_json(json, sizeof json, head, digits, pass ? at : -1, bad);
        DSD_SNPRINTF(tag, sizeof tag, "lost frame: %s%s", name, pass ? ", one lost" : ", whole");
        rc |= capture_sdrtrunk_replay_records(tag, json, state, pass ? lost : whole, sizeof whole,
                                              pass ? &lost_len : &whole_len);
        dsd_state_ext_free_all(state);
        free(state);
    }
    DSD_SNPRINTF(tag, sizeof tag, "lost frame: %s: a record for each frame played", name);
    rc |= expect_true(tag, whole_len == LOST_FRAME_COUNT * rec && lost_len == (LOST_FRAME_COUNT - 1) * rec);
    if (whole_len != LOST_FRAME_COUNT * rec || lost_len != (LOST_FRAME_COUNT - 1) * rec) {
        DSD_FPRINTF(stderr, "  %s: %zu and %zu bytes\n", name, whole_len, lost_len);
        return rc;
    }
    const size_t lost_at = (size_t)at;
    DSD_SNPRINTF(tag, sizeof tag, "lost frame: %s: the frames' keystreams differ", name);
    /* The frames' own bits: the bytes after a record's error byte, six of an AMBE record and eleven of an IMBE one,
       without the byte that says how the frame was decoded. */
    const size_t frame_bytes = rec == 13U ? 11U : 6U;
    rc |= expect_true(tag, memcmp(whole + lost_at * rec + 1U, whole + (lost_at + 1U) * rec + 1U, frame_bytes) != 0);
    DSD_SNPRINTF(tag, sizeof tag, "lost frame: %s: the frame before it", name);
    rc |= expect_u8_bits(tag, lost, whole, lost_at * rec);
    DSD_SNPRINTF(tag, sizeof tag, "lost frame: %s: the frames after it, with their own bits", name);
    rc |= expect_u8_bits(tag, lost + lost_at * rec, whole + (lost_at + 1U) * rec,
                         (LOST_FRAME_COUNT - 1U - lost_at) * rec);
    return rc;
}

static int
lost_frame_case(const char* label, const char* head, size_t digits, size_t rec, int dmr_keys, const char* bad) {
    return lost_frame_case_at(label, head, digits, rec, dmr_keys, bad, LOST_FRAME_AT);
}

/* Issue #888: a malformed voice frame of a decryptable call is a lost frame. It plays and records nothing, but it
   takes its place in the call: its keystream bits and its count in the frame sequence go by, so each later frame is
   decrypted with its own bits. The records after it are those of the same frames in the call played whole. A "hex"
   that is an array or an object is such a frame too, and an object's own members are not read as the call's. Before,
   the rejected frame took no keystream, so every later frame was decrypted with the bits of the one before it; an
   array or an object took none even once a malformed string did. NXDN's published DES-OFB vectors, with one lost,
   still decrypt to their tone. */
static int
test_sdrtrunk_json_lost_frame_keeps_the_keystream_place(void) {
    static const struct {
        const char* label;
        const char* head;
        size_t digits;
        size_t record;
        int dmr_keys;
    } k_cases[] = {
        {"P25 Phase 1 v2 RC4",
         "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"to\":\"1\",\"from\":\"2\","
         "\"encrypted\":\"true\",\"encryption_algorithm\":\"170\",\"encryption_key_id\":\"7\","
         "\"encryption_mi\":\"0011223344556677\",\"frames\":[",
         36, 13, 0},
        {"P25 Phase 1 v1 RC4",
         "{\"version\":\"1\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"to\":\"1\",\"from\":\"2\","
         "\"encrypted\":\"true\",\"encryption_algorithm\":\"170\",\"encryption_key_id\":\"7\","
         "\"encryption_mi\":\"0011223344556677\",\"frames\":[",
         36, 13, 0},
        {"P25 Phase 2 RC4",
         "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE2\",\"call_type\":\"GROUP\",\"to\":\"1\",\"from\":\"2\","
         "\"encrypted\":\"true\",\"encryption_algorithm\":\"170\",\"encryption_key_id\":\"7\","
         "\"encryption_mi\":\"0011223344556677\",\"frames\":[",
         18, 8, 0},
        {"DMR RC4",
         "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"to\":\"1\",\"from\":\"2\","
         "\"encrypted\":\"true\",\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"123\","
         "\"encryption_mi\":\"001122334455667788\",\"frames\":[",
         18, 8, 1},
    };

    /* The lost frame's "hex": no hex digits, an array, an object (whose own "hex" is no frame of the call). */
    static const char* const k_bad[] = {NULL, "[]", "{\"hex\":\"000000000000000000000000000000000000\"}"};
    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        for (size_t b = 0; b < sizeof k_bad / sizeof k_bad[0]; b++) {
            rc |= lost_frame_case(k_cases[c].label, k_cases[c].head, k_cases[c].digits, k_cases[c].record,
                                  k_cases[c].dmr_keys, k_bad[b]);
        }
    }

    dsd_state* nxdn = nxdn_replay_test_state(2);
    if (!nxdn) {
        return 1;
    }
    char json[8000];
    size_t off = (size_t)DSD_SNPRINTF(json, sizeof json,
                                      "{\"protocol\":\"NXDN\",\"version\":2,\"encrypted\":true,"
                                      "\"encryption_algorithm\":2,\"encryption_key_id\":1,"
                                      "\"encryption_mi\":\"ABCDEF1234567890\",\"frames\":[");
    for (size_t i = 0; i < 32U && off < sizeof json; i++) {
        off += (size_t)DSD_SNPRINTF(json + off, sizeof json - off, "%s{", i ? "," : "");
        if (i % 4U == 0U) {
            off += (size_t)DSD_SNPRINTF(json + off, sizeof json - off, "\"tag\":\"SACCH %u\",",
                                        (unsigned)((i / 4U) % 4U + 1U));
        }
        off += (size_t)DSD_SNPRINTF(json + off, sizeof json - off, "\"hex\":\"%s\"}",
                                    i == 5U ? "ZZZZZZZZZZZZZZZZZZ" : nxdn_des_ofb_frames[i]);
    }
    if (off < sizeof json) {
        (void)DSD_SNPRINTF(json + off, sizeof json - off, "]}");
    }
    unsigned char records[32U * 8U];
    size_t size = 0;
    rc |= capture_sdrtrunk_replay_records("lost frame: NXDN DES-OFB", json, nxdn, records, sizeof records, &size);
    rc |= expect_nxdn_tone_records(records, size, 31U);
    dsd_state_ext_free_all(nxdn);
    free(nxdn);
    return rc;
}

/* The shape check's looks at the exit flag (dsd_sdrtrunk_test_set_shape_poll_hook()): how many, the widest gap
   between two (and from the file's start to the first), the last one's offset; and the offset past which a look
   raises Stop (0: never). */
static struct {
    int polls;
    size_t last;
    size_t widest;
    size_t stop_after;
} g_shape_polls;

static void
shape_poll_hook(size_t offset) {
    const size_t gap = offset - g_shape_polls.last;
    g_shape_polls.widest = gap > g_shape_polls.widest ? gap : g_shape_polls.widest;
    g_shape_polls.last = offset;
    g_shape_polls.polls++;
    if (g_shape_polls.stop_after != 0U && offset > g_shape_polls.stop_after) {
        dsd_exitflag_store(1);
    }
}

/* The read hook's calls (dsd_sdrtrunk_test_set_read_hook()): it raises Stop, after the bytes read so far. */
static size_t g_read_hook_at;
static int g_read_hook_calls;

static void
read_stop_hook(size_t offset) {
    g_read_hook_calls++;
    g_read_hook_at = offset;
    dsd_exitflag_store(1);
}

/* Issue #888: Stop while an export is being read ends the read between two chunks of at most 1 MiB, and the part read
   is dropped: nothing of the file plays. Before, the reader read the whole file (up to 64 MiB) before it looked at the
   exit flag. The Stop is raised from the read hook after the first MiB, before the reader looks at the flag (issue
   #1037 part 2): the read ends there, and the processed-input marker stays clear. */
static int
test_sdrtrunk_json_stop_during_the_read(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_sdrtrunk_stop");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "stop during the read: no temp file: %s\n", strerror(errno));
        return 1;
    }
    (void)dsd_close(fd);
    FILE* in = dsd_fopen_private(path, "w+b");
    if (in == NULL) {
        DSD_FPRINTF(stderr, "stop during the read: %s not opened: %s\n", path, strerror(errno));
        (void)dsd_remove_file(path);
        return 1;
    }
    int rc = fputs("{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"to\":\"1234\",\"frames\":[", in) < 0;
    static char spaces[4096];
    DSD_MEMSET(spaces, ' ', sizeof spaces);
    for (int i = 0; i < 3 * 256; i++) {
        rc |= fwrite(spaces, 1, sizeof spaces, in) != sizeof spaces;
    }
    rc |= fputs("{\"hex\":\"3ABF032D9ADEE4CB50\"}]}", in) < 0;
    rc |= fflush(in) != 0 || fseek(in, 4L, SEEK_SET) != 0;
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        (void)fclose(in);
        (void)dsd_remove_file(path);
        return expect_true("stop during the read: allocated", 0);
    }
    run.state->synctype = DSD_SYNC_NONE;
    run.opts->mbe_in_f = in;
    g_read_hook_calls = 0;
    g_read_hook_at = 0U;
    dsd_input_processing_reset();
    dsd_sdrtrunk_test_set_read_hook(read_stop_hook);
    read_sdrtrunk_json_format(run.opts, run.state);
    dsd_sdrtrunk_test_set_read_hook(NULL);
    dsd_exitflag_store(0);
    const long at = ftell(in);
    rc |= expect_true("stop during the read: the hook ran once, after the first MiB",
                      g_read_hook_calls == 1 && g_read_hook_at == 0x100000U);
    rc |= expect_true("stop during the read: the first MiB read, no more", at == 0x100000L);
    rc |= expect_int("stop during the read: nothing played", run.state->synctype, DSD_SYNC_NONE);
    rc |= expect_true("stop during the read: the marker stays clear", !dsd_input_processing_started());
    if (at != 0x100000L) {
        DSD_FPRINTF(stderr, "  stop during the read: read to %ld\n", at);
    }
    run.opts->mbe_in_f = NULL;
    sdrtrunk_run_close(&run);
    rc |= fclose(in) != 0;
    rc |= expect_int("stop during the read: its input removed", dsd_remove_file(path), 0);
    return rc;
}

/* Issue #888: Stop after the read, while the file's shape is checked, ends the file before anything of it changes: the
   call an earlier input left on the slot goes on, and nothing plays. Before, the check ran to its end, and the reader
   then ended that call. */
static int
test_sdrtrunk_json_stop_during_the_shape_check(void) {
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("stop during the shape check: allocated", 0);
    }
    const dsd_call_observation earlier = {
        .protocol = DSD_SYNC_DMR_BS_DATA_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 77U,
        .policy_target_id = 77U,
    };
    int rc = expect_int("stop during the shape check: an earlier call",
                        dsd_call_state_observe(run.state, &earlier, DSD_CALL_BOUNDARY_BEGIN), 1);
    dsd_call_snapshot before;
    DSD_MEMSET(&before, 0, sizeof before);
    (void)dsd_call_state_get(run.state, 0U, &before);
    run.state->synctype = DSD_SYNC_NONE;
    /* Raised from the shape check's own look past its start (its last, at the end of the text). */
    DSD_MEMSET(&g_shape_polls, 0, sizeof g_shape_polls);
    g_shape_polls.stop_after = 1U;
    dsd_sdrtrunk_test_set_shape_poll_hook(shape_poll_hook);
    rc |= run_sdrtrunk_json("{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"to\":\"1234\","
                            "\"frames\":[{\"hex\":\"3ABF032D9ADEE4CB50\"}]}",
                            run.opts, run.state);
    dsd_sdrtrunk_test_set_shape_poll_hook(NULL);
    dsd_exitflag_store(0);
    rc |= expect_true("stop during the shape check: raised past the start",
                      g_shape_polls.polls >= 2 && g_shape_polls.last > 1U);
    dsd_call_snapshot after;
    DSD_MEMSET(&after, 0, sizeof after);
    (void)dsd_call_state_get(run.state, 0U, &after);
    rc |=
        expect_true("stop during the shape check: the earlier call goes on",
                    after.epoch == before.epoch && after.phase == DSD_CALL_PHASE_ACTIVE && after.ota_target_id == 77U);
    rc |= expect_int("stop during the shape check: nothing played", run.state->synctype, DSD_SYNC_NONE);
    sdrtrunk_run_close(&run);
    return rc;
}

/* Issue #888: an export the reader refuses (here one byte over DSD_SDRTRUNK_JSON_MAX_BYTES) plays nothing and changes
   nothing: the call an earlier input left on the slot goes on, its row not committed. Before, the refusal ended that
   call as a read file's boundary does. */
static int
test_sdrtrunk_json_refused_file_leaves_the_earlier_call(void) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "dsdneo_sdrtrunk_over_cap");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "refused file: no temp file: %s\n", strerror(errno));
        return 1;
    }
    (void)dsd_close(fd);
    FILE* in = dsd_fopen_private(path, "w+b");
    if (in == NULL) {
        DSD_FPRINTF(stderr, "refused file: %s not opened: %s\n", path, strerror(errno));
        (void)dsd_remove_file(path);
        return 1;
    }
    int rc =
        fputs("{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"to\":\"1234\",\"frames\":[]}", in) < 0;
    rc |= fseek(in, (long)DSD_SDRTRUNK_JSON_MAX_BYTES, SEEK_SET) != 0 || fputc(' ', in) == EOF;
    rc |= fflush(in) != 0 || fseek(in, 0L, SEEK_END) != 0;
    rc |= expect_true("refused file: one byte over the cap", ftell(in) == (long)DSD_SDRTRUNK_JSON_MAX_BYTES + 1L);
    rc |= fseek(in, 4L, SEEK_SET) != 0;
    sdrtrunk_run run;
    if (rc != 0 || sdrtrunk_run_open(&run) != 0) {
        (void)fclose(in);
        (void)dsd_remove_file(path);
        return expect_true("refused file: written and allocated", 0);
    }
    const dsd_call_observation earlier = {
        .protocol = DSD_SYNC_DMR_BS_DATA_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 77U,
        .policy_target_id = 77U,
    };
    rc |= expect_int("refused file: an earlier call",
                     dsd_call_state_observe(run.state, &earlier, DSD_CALL_BOUNDARY_BEGIN), 1);
    dsd_event_sync_slot(run.opts, run.state, 0U);
    dsd_call_snapshot before;
    DSD_MEMSET(&before, 0, sizeof before);
    (void)dsd_call_state_get(run.state, 0U, &before);
    run.state->synctype = DSD_SYNC_NONE;
    run.opts->mbe_in_f = in;
    read_sdrtrunk_json_format(run.opts, run.state);
    dsd_call_snapshot after;
    DSD_MEMSET(&after, 0, sizeof after);
    (void)dsd_call_state_get(run.state, 0U, &after);
    rc |=
        expect_true("refused file: the earlier call goes on",
                    after.epoch == before.epoch && after.phase == DSD_CALL_PHASE_ACTIVE && after.ota_target_id == 77U);
    rc |= expect_true("refused file: the earlier call's row not committed",
                      sdrtrunk_committed_row(run.state, 77U) == NULL);
    rc |= expect_int("refused file: nothing played", run.state->synctype, DSD_SYNC_NONE);
    rc |= expect_true("refused file: the borrowed stream is still open", ftell(in) >= 0L);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "  refused file: phase %u, epoch %llu (was %llu)\n", (unsigned)after.phase,
                    (unsigned long long)after.epoch, (unsigned long long)before.epoch);
    }
    run.opts->mbe_in_f = NULL;
    sdrtrunk_run_close(&run);
    rc |= fclose(in) != 0;
    rc |= expect_int("refused file: its input removed", dsd_remove_file(path), 0);
    return rc;
}

/* One call with a 2 MiB "system" name of six-byte \\u escapes and 2 MiB of white space after it, at the heap buffer it
   returns (NULL when it cannot be allocated), the record's length in *@p record_len. */
static char*
sdrtrunk_json_long_spans(size_t* record_len) {
    enum { SPAN = 2 * 1024 * 1024 };

    static const char k_head[] =
        "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"to\":\"1234\",\"system\":\"";
    static const char k_tail[] = "\",\"frames\":[{\"hex\":\"3ABF032D9ADEE4CB50\"}]}";
    const size_t head = sizeof k_head - 1U;
    const size_t tail = sizeof k_tail - 1U;
    char* json = (char*)malloc(head + SPAN + tail + SPAN + 1U);
    if (json == NULL) {
        return NULL;
    }
    DSD_MEMCPY(json, k_head, head);
    for (size_t i = 0; i + 6U <= (size_t)SPAN; i += 6U) {
        DSD_MEMCPY(json + head + i, "\\u00e9", 6U);
    }
    DSD_MEMSET(json + head + ((size_t)SPAN / 6U) * 6U, 'n', (size_t)SPAN % 6U);
    DSD_MEMCPY(json + head + SPAN, k_tail, tail);
    DSD_MEMSET(json + head + SPAN + tail, ' ', SPAN);
    json[head + SPAN + tail + SPAN] = '\0';
    *record_len = head + SPAN + tail;
    return json;
}

/* Writes @p json to @p leaf in @p dir, its path at @p path; 0 when written. */
static int
sdrtrunk_write_named_input(const char* dir, const char* leaf, const char* json, char* path, size_t cap) {
    if (dsd_test_path_join(path, cap, dir, leaf) != 0) {
        return 1;
    }
    FILE* f = dsd_fopen_private(path, "wb");
    if (f == NULL) {
        return 1;
    }
    const size_t len = strlen(json);
    int rc = fwrite(json, 1, len, f) != len;
    rc |= fclose(f) != 0;
    return rc;
}

/* Issue #888: -r first.mbe next.mbe through playMbeFiles(), the run's entry point: a Stop while next.mbe's shape is
   checked (in the white space after its record) leaves the call first.mbe left open as it was, ACTIVE and its row not
   committed; with no Stop, next.mbe's boundary ends it and its row commits. Before, the playlist ended first.mbe's call
   at the file boundary, before next.mbe was read or checked. */
static int
test_sdrtrunk_json_playlist_stop_during_the_shape_check(void) {
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_sdrtrunk_playlist_stop")) {
        return expect_true("playlist stop: temp folder", 0);
    }
    size_t record_len = 0;
    char* next_json = sdrtrunk_json_long_spans(&record_len);
    char first[DSD_TEST_PATH_MAX * 2];
    char next[DSD_TEST_PATH_MAX * 2];
    int rc = expect_true("playlist stop: allocated", next_json != NULL);
    if (next_json != NULL) {
        rc |= expect_int("playlist stop: inputs written",
                         sdrtrunk_write_named_input(dir, "first.mbe",
                                                    "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\","
                                                    "\"from\":\"5678\",\"to\":\"77\",\"frames\":[{\"hex\":"
                                                    "\"3ABF032D9ADEE4CB50\"}]}",
                                                    first, sizeof first)
                             | sdrtrunk_write_named_input(dir, "next.mbe", next_json, next, sizeof next),
                         0);
    }
    /* The speech decoder's state first.mbe leaves, played alone: not the state a reset leaves. */
    mbe_parms reference;
    DSD_MEMSET(&reference, 0, sizeof reference);
    if (rc == 0) {
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            rc |= expect_true("playlist stop: reference run allocated", 0);
        } else {
            prepare_gain_stage(run.state);
            char* argv[2] = {"dsd-neo", first};
            run.state->optind = 1;
            playMbeFiles(run.opts, run.state, 2, argv);
            reference = *run.state->prev_mp;
            mbe_parms cur;
            mbe_parms fresh;
            mbe_parms fresh_enhanced;
            mbe_initMbeParms(&cur, &fresh, &fresh_enhanced);
            rc |= expect_true("playlist stop: first.mbe moves the speech decoder", reference.L != fresh.L);
            sdrtrunk_run_close(&run);
        }
    }
    for (int stop = 1; rc == 0 && stop >= 0; stop--) {
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            rc |= expect_true("playlist stop: run allocated", 0);
            break;
        }
        prepare_gain_stage(run.state);
        DSD_MEMSET(&g_shape_polls, 0, sizeof g_shape_polls);
        g_shape_polls.stop_after = stop ? record_len : 0U;
        char* argv[3] = {"dsd-neo", first, next};
        run.state->optind = 1;
        dsd_sdrtrunk_test_set_shape_poll_hook(shape_poll_hook);
        playMbeFiles(run.opts, run.state, 3, argv);
        dsd_sdrtrunk_test_set_shape_poll_hook(NULL);
        dsd_exitflag_store(0);
        dsd_call_snapshot after;
        DSD_MEMSET(&after, 0, sizeof after);
        (void)dsd_call_state_get(run.state, 0U, &after);
        const int first_on = after.phase == DSD_CALL_PHASE_ACTIVE && after.ota_target_id == 77U;
        if (stop) {
            rc |= expect_true("playlist stop: Stop in next.mbe's check leaves first.mbe's call on", first_on);
            rc |= expect_true("playlist stop: first.mbe's row not committed",
                              sdrtrunk_committed_row(run.state, 77U) == NULL);
            const mbe_parms* prev = run.state->prev_mp;
            rc |=
                expect_true("playlist stop: the speech decoder kept as first.mbe left it",
                            prev->L == reference.L && prev->K == reference.K && fabsf(prev->w0 - reference.w0) < 1e-6f);
            if (prev->L != reference.L) {
                DSD_FPRINTF(stderr, "  playlist stop: speech decoder L %d, first.mbe left %d\n", prev->L, reference.L);
            }
        } else {
            rc |= expect_true("playlist stop: with no Stop, next.mbe ends first.mbe's call", !first_on);
            rc |= expect_true("playlist stop: with no Stop, first.mbe's row commits",
                              sdrtrunk_committed_row(run.state, 77U) != NULL);
        }
        if (rc != 0) {
            DSD_FPRINTF(stderr, "  playlist stop (stop %d): phase %u, target %u\n", stop, (unsigned)after.phase,
                        (unsigned)after.ota_target_id);
        }
        sdrtrunk_run_close(&run);
    }
    free(next_json);
    remove_dir_tree(dir);
    return rc;
}

/* Issue #888: the shape check looks at the exit flag at least once each MiB of the file it passes, inside a long
   string of escapes and a long run of white space too, through the white space after the record; a Stop that comes
   while it passes the white space after the record ends the file before anything of it changes. Before, it looked only
   at the start, before each frame and before that last white space, so a Stop in a long span went unseen and the
   reader ended the earlier call; and then it looked only once past each MiB, so an escape that crossed the MiB put two
   looks more than a MiB apart. */
static int
test_sdrtrunk_json_stop_in_a_long_span(void) {
    size_t record_len = 0;
    char* json = sdrtrunk_json_long_spans(&record_len);
    if (json == NULL) {
        return expect_true("stop in a long span: allocated", 0);
    }
    const size_t size = strlen(json);
    int rc = 0;
    for (int stop = 0; stop <= 1; stop++) {
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            free(json);
            return expect_true("stop in a long span: run allocated", 0);
        }
        const dsd_call_observation earlier = {
            .protocol = DSD_SYNC_DMR_BS_DATA_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 77U,
            .policy_target_id = 77U,
        };
        (void)dsd_call_state_observe(run.state, &earlier, DSD_CALL_BOUNDARY_BEGIN);
        dsd_call_snapshot before;
        DSD_MEMSET(&before, 0, sizeof before);
        (void)dsd_call_state_get(run.state, 0U, &before);
        DSD_MEMSET(&g_shape_polls, 0, sizeof g_shape_polls);
        g_shape_polls.stop_after = stop ? record_len : 0U;
        dsd_sdrtrunk_test_set_shape_poll_hook(shape_poll_hook);
        rc |= run_sdrtrunk_json(json, run.opts, run.state);
        dsd_sdrtrunk_test_set_shape_poll_hook(NULL);
        dsd_exitflag_store(0);
        dsd_call_snapshot after;
        DSD_MEMSET(&after, 0, sizeof after);
        (void)dsd_call_state_get(run.state, 0U, &after);
        const int earlier_on =
            after.epoch == before.epoch && after.phase == DSD_CALL_PHASE_ACTIVE && after.ota_target_id == 77U;
        if (stop) {
            rc |= expect_true("stop in a long span: Stop in the white space after the record leaves the earlier call",
                              earlier_on);
        } else {
            rc |= expect_true("stop in a long span: a look each MiB", g_shape_polls.widest <= 0x100000U);
            rc |= expect_true("stop in a long span: a look in the last MiB", size - g_shape_polls.last <= 0x100000U);
            rc |= expect_true("stop in a long span: the file played", !earlier_on);
        }
        if (rc != 0) {
            DSD_FPRINTF(stderr, "  stop in a long span (stop %d): %d looks, widest gap %zu, last at %zu of %zu\n", stop,
                        g_shape_polls.polls, g_shape_polls.widest, g_shape_polls.last, size);
        }
        sdrtrunk_run_close(&run);
    }
    free(json);
    return rc;
}

/* An IMBE record as the capture writes it for a caller with counts alone: the error count and eleven packed bytes,
 * LF, CR and Ctrl-Z among them, as in the AMBE probe, then the context byte of an .imc record, which says nothing of a
 * frame that came with no synthesis result. */
static const unsigned char kBinaryProbeImbe[13] = {0x0A, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0xFF,
                                                   0x01, 0x0D, 0x0A, 0x1A, 0x80, 0x00};

static void
binary_probe_imbe_bits(char* imbe_d) {
    for (int byte = 0; byte < 11; byte++) {
        for (int bit = 0; bit < 8; bit++) {
            imbe_d[(byte * 8) + bit] = (char)((kBinaryProbeImbe[1 + byte] >> (7 - bit)) & 1U);
        }
    }
}

static int
expect_imbe_file_bytes(const char* label, const char* path) {
    unsigned char bytes[4 + sizeof kBinaryProbeImbe];
    size_t got = 0;
    if (read_file_exact(path, bytes, sizeof bytes, &got) != 0) {
        return 1;
    }
    int ok = got == sizeof bytes && memcmp(bytes, ".imc", 4) == 0
             && memcmp(bytes + 4, kBinaryProbeImbe, sizeof kBinaryProbeImbe) == 0;
    return expect_true(label, ok);
}

static void
mbe_out_test_reset(dsd_opts* opts, dsd_state* state, const char* dir) {
    DSD_MEMSET(opts, 0, sizeof *opts);
    DSD_MEMSET(state, 0, sizeof *state);
    if (dir) {
        DSD_SNPRINTF(opts->mbe_out_dir, sizeof opts->mbe_out_dir, "%s", dir);
    }
    state->frame_dispatch_synctype = DSD_SYNC_NONE;
}

/* A read-write stream on a file of its own in the test's temporary folder (tmpfile() puts its file where the C
   runtime likes, which an ordinary user cannot always write), and its end: closed and the file removed. */
typedef struct {
    FILE* f;
    char path[DSD_TEST_PATH_MAX];
} temp_stream;

static FILE*
temp_stream_open(temp_stream* t, const char* prefix) {
    t->f = NULL;
    const int fd = dsd_test_mkstemp(t->path, sizeof(t->path), prefix);
    if (fd < 0) {
        return NULL;
    }
    t->f = dsd_test_fdopen(fd, "w+b");
    if (t->f == NULL) {
        (void)dsd_close(fd);
        (void)remove(t->path);
    }
    return t->f;
}

static void
temp_stream_close(temp_stream* t) {
    if (t->f != NULL) {
        (void)fclose(t->f);
        t->f = NULL;
        (void)remove(t->path);
    }
}

/* Issue #1127: a record the capture writes from a frame's synthesis result keeps what mbelib-neo judged the frame by.
   The error byte: an .amb record's C0 count and total behind DSD_MBE_AMB_ERR_FLAG when the synthesis had C0 context,
   the total alone below the flag when it had none; a .dmb record's total. The last byte: the frame's 49th bit under
   the marks of the decode, which come from the decoder's context flags and never from what the synthesis then did.
   Each record is read back as -r reads it. A caller with counts alone (dsd_mbe_out_write()) still writes the record
   as it always was. */
static int
test_ambe_result_records_carry_the_decode(void) {
    static const struct {
        const char* tag;
        dsd_mbe_out_format format;
        int c0;
        int total;
        unsigned flags;
        unsigned char want_err;
        unsigned want_marks;
        int want_c0_valid;
        int want_c0;
        int want_total;
    } cases[] = {
        {"amb hard", DSD_MBE_OUT_FORMAT_AMBE, 2, 5, MBE_PROCESS_FLAG_C0_VALID, 0xA5, DSD_MBE_AMB_TAIL_MARKED, 1, 2, 5},
        {"amb soft", DSD_MBE_OUT_FORMAT_AMBE, 1, 3, MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_SOFT_INPUT, 0x93,
         DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT, 1, 1, 3},
        {"amb soft rejected", DSD_MBE_OUT_FORMAT_AMBE, 0, 0,
         MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_SOFT_INPUT | MBE_PROCESS_FLAG_SOFT_REJECTED
             | MBE_PROCESS_FLAG_REPEAT,
         0x80, DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT | DSD_MBE_AMB_TAIL_REJECTED, 1, 0, 0},
        /* A repeat or a mute the synthesis made of the counts is no verdict of the frame decoder. */
        {"amb hard, repeated and muted", DSD_MBE_OUT_FORMAT_AMBE, 4, 7,
         MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_REPEAT | MBE_PROCESS_FLAG_MUTE | MBE_PROCESS_FLAG_ERASURE, 0xC7,
         DSD_MBE_AMB_TAIL_MARKED, 1, 4, 7},
        /* No C0 context (YSF V/D type 2): the total alone, which the flag never covers. */
        {"amb total alone", DSD_MBE_OUT_FORMAT_AMBE, 0, 5, 0U, 0x05, DSD_MBE_AMB_TAIL_MARKED, 0, 5, 5},
        {"amb total alone, large", DSD_MBE_OUT_FORMAT_AMBE, 0, 200, 0U, 0x7F, DSD_MBE_AMB_TAIL_MARKED, 0, 127, 127},
        {"amb counts past their fields", DSD_MBE_OUT_FORMAT_AMBE, 9, 40, MBE_PROCESS_FLAG_C0_VALID, 0xFF,
         DSD_MBE_AMB_TAIL_MARKED, 1, 7, 15},
        {"dmb soft", DSD_MBE_OUT_FORMAT_DSTAR, 2, 6, MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_SOFT_INPUT, 0x06,
         DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT, 0, 6, 6},
        {"dmb soft rejected", DSD_MBE_OUT_FORMAT_DSTAR, 0, 0,
         MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_SOFT_INPUT | MBE_PROCESS_FLAG_SOFT_REJECTED, 0x00,
         DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT | DSD_MBE_AMB_TAIL_REJECTED, 0, 0, 0},
        {"dmb hard uncorrectable", DSD_MBE_OUT_FORMAT_DSTAR, 4, 4,
         MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_C0_UNCORRECTABLE, 0x04,
         DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_REJECTED, 0, 4, 4},
        {"dmb hard", DSD_MBE_OUT_FORMAT_DSTAR, 1, 3, MBE_PROCESS_FLAG_C0_VALID, 0x03, DSD_MBE_AMB_TAIL_MARKED, 0, 3, 3},
        /* A byte from DSD_MBE_AMB_ERR_FLAG up reads as packed counts in a .dmb file too: the total stays below. */
        {"dmb total past its field", DSD_MBE_OUT_FORMAT_DSTAR, 0, 300, MBE_PROCESS_FLAG_SOFT_INPUT, 0x7F,
         DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT, 0, 127, 127},
    };

    const unsigned char payload[6] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int last = 0; last < 2; last++) {
            for (int slot = 0; slot < 2; slot++) {
                if (slot == 1 && cases[i].format == DSD_MBE_OUT_FORMAT_DSTAR) {
                    continue; /* D-STAR is FDMA */
                }
                char tag[96];
                DSD_SNPRINTF(tag, sizeof tag, "%s, last bit %d, slot %d", cases[i].tag, last, slot + 1);
                temp_stream out_stream;
                FILE* out = temp_stream_open(&out_stream, "mbe_record_bytes");
                if (!out) {
                    return 1;
                }
                mbe_out_test_reset(&opts, &state, NULL);
                state.synctype =
                    cases[i].format == DSD_MBE_OUT_FORMAT_DSTAR ? DSD_SYNC_DSTAR_VOICE_POS : DSD_SYNC_DMR_BS_VOICE_POS;
                /* The counts in state are another frame's: the record must not read them. */
                state.errs = 6;
                state.errs2 = 14;
                state.errsR = 6;
                state.errs2R = 14;
                if (slot == 1) {
                    opts.mbe_out_fR = out;
                } else {
                    opts.mbe_out_f = out;
                }
                char bits[49];
                set_bits_from_bytes(bits, payload, sizeof payload);
                bits[48] = (char)last;
                mbe_process_result result;
                mbe_initProcessResult(&result);
                result.c0_errors = cases[i].c0;
                result.total_errors = cases[i].total;
                result.protected_errors = cases[i].total - cases[i].c0;
                result.flags = cases[i].flags;
                dsd_mbe_out_write_result(&opts, &state, slot, slot, cases[i].format, bits, &result);
                fflush(out);
                unsigned char bytes[8] = {0};
                rc |= read_bytes(out, bytes, sizeof bytes);
                rc |= expect_byte(tag, bytes[0], cases[i].want_err);
                rc |= expect_true(tag, memcmp(bytes + 1, payload, sizeof payload) == 0);
                rc |= expect_byte(tag, bytes[7], (unsigned char)((unsigned)last | cases[i].want_marks));

                /* As -r takes it. */
                dsd_mbe_file_record rec;
                DSD_MEMSET(&rec, 0, sizeof rec);
                DSD_MEMCPY(rec.bytes, bytes, sizeof bytes);
                rec.len = sizeof bytes;
                char decoded[49];
                dsd_mbe_record_context context;
                DSD_MEMSET(&context, 0x55, sizeof context);
                dsd_mbe_file_take_ambe(&opts, &state, &rec, decoded, &context);
                rc |= expect_bits(tag, decoded, bits, sizeof decoded);
                rc |= expect_int(tag, context.marked, 1);
                rc |= expect_int(tag, context.soft, (cases[i].want_marks & DSD_MBE_AMB_TAIL_SOFT) != 0U);
                rc |= expect_int(tag, context.rejected, (cases[i].want_marks & DSD_MBE_AMB_TAIL_REJECTED) != 0U);
                rc |= expect_int(tag, context.c0_valid, cases[i].want_c0_valid);
                rc |= expect_int(tag, context.c0, cases[i].want_c0);
                rc |= expect_int(tag, context.total, cases[i].want_total);
                /* The fields an AMBE record has nothing to say about read 0, whatever the caller's struct held. */
                rc |= expect_int(tag, context.c4_errors, 0);
                rc |= expect_int(tag, context.provoice, 0);
                temp_stream_close(&out_stream);
                opts.mbe_out_f = NULL;
                opts.mbe_out_fR = NULL;
            }
        }
    }

    /* Counts alone: the record of a caller that has no result, as it has always been written, and what its last byte
       says to a reader of the marks: nothing, whatever its other bits hold. */
    temp_stream out_stream;
    FILE* out = temp_stream_open(&out_stream, "mbe_record_bytes");
    if (!out) {
        return 1;
    }
    mbe_out_test_reset(&opts, &state, NULL);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.errs = 2;
    state.errs2 = 5;
    opts.mbe_out_f = out;
    char bits[49];
    set_bits_from_bytes(bits, payload, sizeof payload);
    bits[48] = 1;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, bits);
    fflush(out);
    unsigned char bytes[8] = {0};
    rc |= read_bytes(out, bytes, sizeof bytes);
    rc |= expect_byte("counts alone: error byte", bytes[0], 0xA5);
    rc |= expect_byte("counts alone: last byte unmarked", bytes[7], 1);
    temp_stream_close(&out_stream);
    opts.mbe_out_f = NULL;
    static const unsigned char unmarked_tails[] = {0x00, 0x01, 0x21, 0x40, 0x61, 0x7F};
    for (size_t i = 0; i < sizeof(unmarked_tails); i++) {
        dsd_mbe_file_record rec;
        DSD_MEMSET(&rec, 0, sizeof rec);
        DSD_MEMCPY(rec.bytes, bytes, sizeof bytes);
        rec.bytes[7] = unmarked_tails[i];
        rec.len = sizeof bytes;
        char decoded[49];
        dsd_mbe_record_context context;
        DSD_MEMSET(&context, 0x55, sizeof context);
        dsd_mbe_file_take_ambe(&opts, &state, &rec, decoded, &context);
        rc |= expect_int("unmarked tail: the frame's last bit", decoded[48], unmarked_tails[i] & 1);
        rc |= expect_int("unmarked tail: not marked", context.marked, 0);
        rc |= expect_int("unmarked tail: not soft", context.soft, 0);
        rc |= expect_int("unmarked tail: not rejected", context.rejected, 0);
        rc |= expect_int("unmarked tail: C0 count kept", context.c0_valid, 1);
        rc |= expect_int("unmarked tail: no IMBE field set", context.c4_errors + context.provoice, 0);
    }
    return rc;
}

/* Issue #1127: an IMBE capture record (.imc) is the frame's total, its eleven bytes and a context byte that says what
   else mbelib-neo judged the frame by: whether the synthesis had the C0 and C4 counts, the C0 count, whether C4 had
   errors, whether the frame was decoded from soft decisions, and whether it is a ProVoice frame. Each record is read
   back as -r reads it; a 12-byte .imb record still reads as a total alone. */
static int
test_imbe_context_records(void) {
    const unsigned both = MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_C4_VALID;

    const struct {
        const char* tag;
        int c0;
        int c4;
        int total;
        unsigned flags;
        unsigned char want_total;
        unsigned char want_context;
    } cases[] = {
        {"hard, clean", 0, 0, 0, both, 0, DSD_MBE_IMC_CONTEXT},
        {"hard, C0 and C4 errors", 3, 1, 9, both, 9, DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_C4 | 3U},
        {"soft", 1, 0, 6, both | MBE_PROCESS_FLAG_SOFT_INPUT, 6, DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT | 1U},
        /* Soft counts are changed bits: a total far past what a hard decode can report is kept whole, a C0 count
           past its field stays at the field's most, and a C4 count is kept as "not 0". */
        {"soft, many changed bits", 11, 4, 56, both | MBE_PROCESS_FLAG_SOFT_INPUT, 56,
         DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT | DSD_MBE_IMC_C4 | 11U},
        {"soft, C0 past its field", 19, 0, 70, both | MBE_PROCESS_FLAG_SOFT_INPUT, 70,
         DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT | (unsigned)DSD_MBE_IMC_C0_MAX},
        /* A total is bounded by the frame's cells, the largest count mbelib-neo takes. */
        {"total at its bound", 2, 0, DSD_MBE_IMC_TOTAL_MAX, both, DSD_MBE_IMC_TOTAL_MAX, DSD_MBE_IMC_CONTEXT | 2U},
        {"total past its bound", 2, 0, 300, both, DSD_MBE_IMC_TOTAL_MAX, DSD_MBE_IMC_CONTEXT | 2U},
        {"ProVoice, soft", 2, 1, 5, both | MBE_PROCESS_FLAG_SOFT_INPUT | MBE_PROCESS_FLAG_PROVOICE, 5,
         DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_SOFT | DSD_MBE_IMC_PROVOICE | DSD_MBE_IMC_C4 | 2U},
        /* A keystream changed the frame's bits and the context was dropped: the total alone. */
        {"no context", 0, 0, 7, MBE_PROCESS_FLAG_SOFT_INPUT, 7, DSD_MBE_IMC_SOFT},
        /* One count without the other is no context the synthesis could have had. */
        {"C0 context alone", 2, 0, 7, MBE_PROCESS_FLAG_C0_VALID, 7, 0U},
        /* What the synthesis then did is no part of the record. */
        {"hard, repeated and muted", 2, 0, 12, both | MBE_PROCESS_FLAG_REPEAT | MBE_PROCESS_FLAG_MUTE, 12,
         DSD_MBE_IMC_CONTEXT | 2U},
    };

    const unsigned char payload[11] = {0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0, 0x0D, 0x0A, 0x1A};
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    char bits[88];
    set_bits_from_bytes(bits, payload, sizeof payload);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        temp_stream out_stream;
        FILE* out = temp_stream_open(&out_stream, "mbe_record_bytes");
        if (!out) {
            return 1;
        }
        mbe_out_test_reset(&opts, &state, NULL);
        state.synctype = DSD_SYNC_P25P1_POS;
        /* The counts in state are another frame's: the record must not read them. */
        state.errs = 1;
        state.errs2 = 33;
        opts.mbe_out_f = out;
        mbe_process_result result;
        mbe_initProcessResult(&result);
        result.c0_errors = cases[i].c0;
        result.c4_errors = cases[i].c4;
        result.total_errors = cases[i].total;
        result.protected_errors = cases[i].total - cases[i].c0;
        result.flags = cases[i].flags;
        dsd_mbe_out_write_result(&opts, &state, 0, 0, DSD_MBE_OUT_FORMAT_IMBE, bits, &result);
        fflush(out);
        unsigned char bytes[13] = {0};
        rc |= read_bytes(out, bytes, sizeof bytes);
        rc |= expect_byte(cases[i].tag, bytes[0], cases[i].want_total);
        rc |= expect_true(cases[i].tag, memcmp(bytes + 1, payload, sizeof payload) == 0);
        rc |= expect_byte(cases[i].tag, bytes[12], cases[i].want_context);
        temp_stream_close(&out_stream);
        opts.mbe_out_f = NULL;

        /* As -r takes it. */
        dsd_mbe_file_record rec;
        DSD_MEMSET(&rec, 0, sizeof rec);
        DSD_MEMCPY(rec.bytes, bytes, sizeof bytes);
        rec.len = sizeof bytes;
        char decoded[88];
        dsd_mbe_record_context context;
        DSD_MEMSET(&context, 0x55, sizeof context);
        dsd_mbe_file_take_imbe(&opts, &state, &rec, decoded, &context);
        const int has_context = (cases[i].want_context & DSD_MBE_IMC_CONTEXT) != 0U;
        rc |= expect_bits(cases[i].tag, decoded, bits, sizeof decoded);
        rc |= expect_int(cases[i].tag, context.total, cases[i].want_total);
        rc |= expect_int(cases[i].tag, context.c0_valid, has_context);
        rc |= expect_int(cases[i].tag, context.c0,
                         has_context ? (int)(cases[i].want_context & (unsigned)DSD_MBE_IMC_C0_MAX)
                                     : (int)cases[i].want_total);
        rc |= expect_int(cases[i].tag, context.c4_errors, (cases[i].want_context & DSD_MBE_IMC_C4) != 0U);
        rc |= expect_int(cases[i].tag, context.soft, (cases[i].want_context & DSD_MBE_IMC_SOFT) != 0U);
        rc |= expect_int(cases[i].tag, context.provoice, (cases[i].want_context & DSD_MBE_IMC_PROVOICE) != 0U);
        rc |= expect_int(cases[i].tag, context.rejected, 0);
        /* The counts a replay shows: the first block's when the record has it, as live; else the total in both. */
        rc |= expect_int(cases[i].tag, state.errs, context.c0);
        rc |= expect_int(cases[i].tag, state.errs2, cases[i].want_total);
    }

    /* A context byte whose counts cannot be one frame's gives no context: the frame is judged by its total. */
    static const struct {
        const char* tag;
        unsigned char total;
        unsigned char context;
        int valid;
    } read_cases[] = {
        /* A total no frame can have (a damaged record) is read as the largest one, with no context: mbelib-neo
           refuses a larger count, and the frame would play silent instead of concealed. */
        {"total at its bound", DSD_MBE_IMC_TOTAL_MAX, DSD_MBE_IMC_CONTEXT | 2U, 1},
        {"total one past its bound", DSD_MBE_IMC_TOTAL_MAX + 1, DSD_MBE_IMC_CONTEXT | 2U, 0},
        {"total of 255", 255, DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_C4 | 2U, 0},
        {"C0 above the total", 2, DSD_MBE_IMC_CONTEXT | 3U, 0},
        {"C0 and C4 above the total", 2, DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_C4 | 2U, 0},
        {"C4 errors in a frame with none", 0, DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_C4, 0},
        {"C0 and C4 make the total", 3, DSD_MBE_IMC_CONTEXT | DSD_MBE_IMC_C4 | 2U, 1},
        /* The counts mean nothing without DSD_MBE_IMC_CONTEXT. */
        {"counts without the context bit", 9, DSD_MBE_IMC_C4 | 2U, 0},
    };

    for (size_t i = 0; i < sizeof(read_cases) / sizeof(read_cases[0]); i++) {
        dsd_mbe_file_record rec;
        DSD_MEMSET(&rec, 0, sizeof rec);
        rec.bytes[0] = read_cases[i].total;
        rec.bytes[12] = read_cases[i].context;
        rec.len = 13U;
        char decoded[88];
        dsd_mbe_record_context context;
        mbe_out_test_reset(&opts, &state, NULL);
        dsd_mbe_file_take_imbe(&opts, &state, &rec, decoded, &context);
        const int want_total =
            read_cases[i].total > DSD_MBE_IMC_TOTAL_MAX ? DSD_MBE_IMC_TOTAL_MAX : (int)read_cases[i].total;
        rc |= expect_int(read_cases[i].tag, context.c0_valid, read_cases[i].valid);
        rc |= expect_int(read_cases[i].tag, context.total, want_total);
        rc |= expect_int(read_cases[i].tag, state.errs2, want_total);
        rc |= expect_int(read_cases[i].tag, context.c4_errors,
                         read_cases[i].valid && (read_cases[i].context & DSD_MBE_IMC_C4) != 0U);
    }

    /* A 12-byte .imb record (older captures, other tools, saveImbe4400Data()): the total alone, in both counts. */
    temp_stream out_stream;
    FILE* out = temp_stream_open(&out_stream, "mbe_record_bytes");
    if (!out) {
        return 1;
    }
    mbe_out_test_reset(&opts, &state, NULL);
    state.errs2 = 9;
    opts.mbe_out_f = out;
    saveImbe4400Data(&opts, &state, bits);
    fflush(out);
    (void)fseek(out, 0, SEEK_END);
    rc |= expect_int("legacy imb record: 12 bytes", (int)ftell(out), 12);
    dsd_mbe_file_record rec;
    DSD_MEMSET(&rec, 0xFF, sizeof rec);
    rc |= read_bytes(out, rec.bytes, 12U);
    rec.len = 12U;
    temp_stream_close(&out_stream);
    opts.mbe_out_f = NULL;
    char decoded[88];
    dsd_mbe_record_context context;
    DSD_MEMSET(&context, 0x55, sizeof context);
    state.errs = 0;
    state.errs2 = 0;
    dsd_mbe_file_take_imbe(&opts, &state, &rec, decoded, &context);
    rc |= expect_bits("legacy imb record: the frame", decoded, bits, sizeof decoded);
    rc |= expect_int("legacy imb record: total", context.total, 9);
    rc |= expect_int("legacy imb record: no context", context.c0_valid, 0);
    rc |= expect_int("legacy imb record: says nothing of the decode", context.marked + context.soft + context.provoice,
                     0);
    rc |= expect_int("legacy imb record: the total shows in both counts", state.errs == 9 && state.errs2 == 9, 1);

    /* The public readers, one per record: readImbeContextData() takes an .imc file's 13 bytes, readImbe4400Data()
       an .imb file's 12; two records in turn, each whole, and no part of a cut one. openMbeInFile() names the file's
       type for the caller to choose the reader by. */
    for (int imc = 0; imc <= 1; imc++) {
        const size_t record = imc ? 13U : 12U;
        for (size_t cut = 0; cut <= 1; cut++) {
            char path[DSD_TEST_PATH_MAX];
            unsigned char two[26];
            DSD_MEMSET(two, 0, sizeof two);
            for (size_t r = 0; r < 2U; r++) {
                two[r * record] = (unsigned char)(3U + r);
                DSD_MEMCPY(&two[(r * record) + 1U], payload, sizeof payload);
                two[(r * record) + 1U] ^= (unsigned char)(r << 7);
                if (imc) {
                    two[(r * record) + 12U] = (unsigned char)(DSD_MBE_IMC_CONTEXT | (1U + r));
                }
            }
            const int fd = dsd_test_mkstemp(path, sizeof path, "mbe_in_imbe_records");
            FILE* f = fd >= 0 ? dsd_test_fdopen(fd, "wb") : NULL;
            if (!f) {
                if (fd >= 0) {
                    (void)dsd_close(fd);
                    (void)remove(path);
                }
                return 1;
            }
            const size_t body = (2U * record) - cut;
            const int wrote = fwrite(imc ? ".imc" : ".imb", 1, 4, f) == 4 && fwrite(two, 1, body, f) == body;
            if (fclose(f) != 0 || !wrote) {
                (void)remove(path);
                return 1;
            }
            mbe_out_test_reset(&opts, &state, NULL);
            DSD_SNPRINTF(opts.mbe_in_file, sizeof opts.mbe_in_file, "%s", path);
            openMbeInFile(&opts, &state);
            const char* tag = imc ? (cut ? "public reader: imc, cut" : "public reader: imc")
                                  : (cut ? "public reader: imb, cut" : "public reader: imb");
            rc |= expect_int(tag, state.mbe_file_type, imc ? DSD_MBE_FILE_IMC : DSD_MBE_FILE_IMB);
            rc |= expect_true(tag, opts.mbe_in_f != NULL);
            if (opts.mbe_in_f != NULL) {
                char first[88];
                char second[88];
                int (*const read_record)(dsd_opts*, dsd_state*, char*) = imc ? readImbeContextData : readImbe4400Data;
                rc |= expect_int(tag, read_record(&opts, &state, first), 0);
                rc |= expect_int(tag, state.errs2, 3);
                rc |= expect_int(tag, state.errs, imc ? 1 : 3);
                rc |= expect_bits(tag, first, bits, sizeof first);
                /* The second record: whole, or cut one byte short and then not read at all. */
                state.errs = -1;
                state.errs2 = -1;
                rc |= expect_int(tag, read_record(&opts, &state, second), cut ? 1 : 0);
                if (!cut) {
                    rc |= expect_int(tag, state.errs2, 4);
                    rc |= expect_int(tag, state.errs, imc ? 2 : 4);
                    rc |= expect_int(tag, second[0] != bits[0], 1);
                    rc |= expect_bits(tag, second + 1, bits + 1, sizeof second - 1U);
                    rc |= expect_int(tag, read_record(&opts, &state, second), 1);
                } else {
                    rc |= expect_int(tag, state.errs2, -1);
                }
                fclose(opts.mbe_in_f);
                opts.mbe_in_f = NULL;
            }
            (void)remove(path);
        }
    }

    /* A stream a caller attached: what the capture writes to it, three frames with their results, reads back whole
       with readImbeContextData(), whatever file type an earlier playback left in state. And the old records
       (saveImbe4400Data()) read back with readImbe4400Data() the same way. */
    for (int old_records = 0; old_records <= 1; old_records++) {
        temp_stream attached;
        FILE* stream = temp_stream_open(&attached, "mbe_attached_stream");
        if (!stream) {
            return 1;
        }
        mbe_out_test_reset(&opts, &state, NULL);
        state.synctype = DSD_SYNC_P25P1_POS;
        opts.mbe_out_f = stream;
        for (int n = 0; n < 3; n++) {
            char frame[88];
            DSD_MEMCPY(frame, bits, sizeof frame);
            frame[n] = (char)!frame[n];
            if (old_records) {
                state.errs2 = 2 + n;
                saveImbe4400Data(&opts, &state, frame);
            } else {
                mbe_process_result result;
                mbe_initProcessResult(&result);
                result.flags = both;
                result.c0_errors = 1;
                result.total_errors = 2 + n;
                result.protected_errors = 1 + n;
                dsd_mbe_out_write_result(&opts, &state, 0, 0, DSD_MBE_OUT_FORMAT_IMBE, frame, &result);
            }
        }
        fflush(stream);
        rc |= expect_int(old_records ? "attached stream: three imb records" : "attached stream: three imc records",
                         (int)ftell(stream), old_records ? 36 : 39);
        rewind(stream);
        opts.mbe_out_f = NULL;
        opts.mbe_in_f = stream;
        /* The type of a file played before is not this stream's. */
        state.mbe_file_type = old_records ? DSD_MBE_FILE_IMC : DSD_MBE_FILE_IMB;
        for (int n = 0; n < 3; n++) {
            char frame[88];
            char got[88];
            DSD_MEMCPY(frame, bits, sizeof frame);
            frame[n] = (char)!frame[n];
            const int read_rc =
                old_records ? readImbe4400Data(&opts, &state, got) : readImbeContextData(&opts, &state, got);
            rc |= expect_int("attached stream: a record is read", read_rc, 0);
            rc |= expect_bits("attached stream: the frame written", got, frame, sizeof got);
            rc |= expect_int("attached stream: its total", state.errs2, 2 + n);
            rc |= expect_int("attached stream: its first count", state.errs, old_records ? 2 + n : 1);
        }
        char past[88];
        rc |= expect_int("attached stream: then the end",
                         old_records ? readImbe4400Data(&opts, &state, past) : readImbeContextData(&opts, &state, past),
                         1);
        temp_stream_close(&attached);
        opts.mbe_in_f = NULL;
    }

    /* The record sizes -r reads by file type. */
    rc |= expect_int("record size: imb", (int)dsd_mbe_record_size(dsd_mbe_file_record_format(DSD_MBE_FILE_IMB)), 12);
    rc |= expect_int("record size: imc", (int)dsd_mbe_record_size(dsd_mbe_file_record_format(DSD_MBE_FILE_IMC)), 13);
    rc |= expect_int("record size: amb", (int)dsd_mbe_record_size(dsd_mbe_file_record_format(DSD_MBE_FILE_AMB)), 8);
    rc |= expect_int("record size: dmb", (int)dsd_mbe_record_size(dsd_mbe_file_record_format(DSD_MBE_FILE_DMB)), 8);
    return rc;
}

/* Issue #661: the capture writer creates each slot's file with its first frame, in the folder (-d without a trailing
   separator included), in the frame's record format, and the closers clear what it recorded. */
static int
test_mbe_out_write_creates_slot_files_and_closes(void) {
    int rc = 0;

    struct {
        int synctype;
        dsd_mbe_out_format format;
        const char* suffix;
        const char* header;
    } slot1_cases[] = {
        {DSD_SYNC_P25P1_POS, DSD_MBE_OUT_FORMAT_IMBE, "_S1.imc", ".imc"},
        {DSD_SYNC_DSTAR_VOICE_POS, DSD_MBE_OUT_FORMAT_DSTAR, "_S1.dmb", ".dmb"},
        {DSD_SYNC_DMR_BS_VOICE_POS, DSD_MBE_OUT_FORMAT_AMBE, "_S1.amb", ".amb"},
    };

    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_mbe_out")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    for (size_t i = 0; i < sizeof slot1_cases / sizeof slot1_cases[0]; i++) {
        static dsd_opts opts;
        static dsd_state state;
        mbe_out_test_reset(&opts, &state, dir);
        state.synctype = slot1_cases[i].synctype;
        state.tgcount = 7;
        state.tg[3][2] = 9;

        rc |= expect_true("slot1 capture enabled by the folder", dsd_mbe_out_enabled(&opts, 0));
        rc |= expect_true("slot1 no file before the first frame", opts.mbe_out_f == NULL);
        char bits[88];
        DSD_MEMSET(bits, 0, sizeof bits);
        if (slot1_cases[i].format == DSD_MBE_OUT_FORMAT_IMBE) {
            binary_probe_imbe_bits(bits);
            state.errs2 = kBinaryProbeImbe[0];
        } else {
            binary_probe_ambe_bits(bits);
            state.errs = BINARY_PROBE_AMB_C0;
            state.errs2 = kBinaryProbeFrame[0];
        }
        dsd_mbe_out_write(&opts, &state, 0, slot1_cases[i].format, bits);
        rc |= expect_int("slot1 open flag", opts.mbe_out, 1);
        rc |= expect_true("slot1 file handle opened", opts.mbe_out_f != NULL);
        rc |= expect_int("slot1 owner", opts.mbe_out_owner, dsd_mbe_out_owner_of(slot1_cases[i].synctype));
        rc |= expect_int("slot1 format", opts.mbe_out_format, (int)slot1_cases[i].format);
        rc |= expect_true("slot1 filename suffix", has_suffix(opts.mbe_out_file, slot1_cases[i].suffix));
        char want_path[DSD_TEST_PATH_MAX * 2];
        DSD_SNPRINTF(want_path, sizeof want_path, "%s/%s", dir, opts.mbe_out_file);
        rc |= expect_true("slot1 file inside the folder", strcmp(opts.mbe_out_path, want_path) == 0);
        rc |= expect_int("slot1 tgcount reset", state.tgcount, 0);
        rc |= expect_int("slot1 tg table reset", state.tg[3][2], 0);

        closeMbeOutFile(&opts, &state);
        rc |= expect_int("slot1 close clears flag", opts.mbe_out, 0);
        rc |= expect_true("slot1 close clears handle", opts.mbe_out_f == NULL);
        rc |= expect_int("slot1 close clears owner", opts.mbe_out_owner, 0);
        rc |= expect_int("slot1 close clears format", opts.mbe_out_format, DSD_MBE_OUT_FORMAT_NONE);

        if (slot1_cases[i].format == DSD_MBE_OUT_FORMAT_IMBE) {
            rc |= expect_imbe_file_bytes("slot1 header and binary imbe record", opts.mbe_out_path);
        } else {
            const unsigned char err =
                slot1_cases[i].format == DSD_MBE_OUT_FORMAT_AMBE ? BINARY_PROBE_AMB_ERR : kBinaryProbeFrame[0];
            rc |= expect_mbe_file_bytes("slot1 header and binary frame", opts.mbe_out_path, slot1_cases[i].header, err);
        }
        (void)remove(opts.mbe_out_path);
    }

    static dsd_opts opts;
    static dsd_state state;
    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.tgcount = 5;
    state.tg[4][3] = 8;

    char probe_bits[49];
    binary_probe_ambe_bits(probe_bits);
    state.errsR = BINARY_PROBE_AMB_C0;
    state.errs2R = kBinaryProbeFrame[0];
    dsd_mbe_out_write(&opts, &state, 1, DSD_MBE_OUT_FORMAT_AMBE, probe_bits);
    rc |= expect_int("slot2 open flag", opts.mbe_outR, 1);
    rc |= expect_true("slot2 file handle opened", opts.mbe_out_fR != NULL);
    rc |= expect_true("slot2 leaves slot1 alone", opts.mbe_out_f == NULL);
    rc |= expect_true("slot2 filename suffix", has_suffix(opts.mbe_out_fileR, "_S2.amb"));
    rc |= expect_true("slot2 path contains filename", strstr(opts.mbe_out_path, opts.mbe_out_fileR) != NULL);
    rc |= expect_int("slot2 tgcount reset", state.tgcount, 0);
    rc |= expect_int("slot2 tg table reset", state.tg[4][3], 0);

    closeMbeOutFileR(&opts, &state);
    rc |= expect_int("slot2 close clears flag", opts.mbe_outR, 0);
    rc |= expect_true("slot2 close clears handle", opts.mbe_out_fR == NULL);

    rc |= expect_mbe_file_bytes("slot2 header and binary frame", opts.mbe_out_path, ".amb", BINARY_PROBE_AMB_ERR);
    (void)remove(opts.mbe_out_path);
    (void)remove_dir(dir);
    return rc;
}

/* A folder given with its trailing separator gets no second one. */
static int
test_mbe_out_folder_with_separator_is_not_doubled(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_mbe_sep")) {
        return 1;
    }
    static dsd_opts opts;
    static dsd_state state;
    mbe_out_test_reset(&opts, &state, NULL);
    DSD_SNPRINTF(opts.mbe_out_dir, sizeof opts.mbe_out_dir, "%s/", dir);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    char bits[49] = {0};
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, bits);
    char want_path[DSD_TEST_PATH_MAX * 2];
    DSD_SNPRINTF(want_path, sizeof want_path, "%s/%s", dir, opts.mbe_out_file);
    rc |= expect_true("separator not doubled", strcmp(opts.mbe_out_path, want_path) == 0);
    closeMbeOutFile(&opts, &state);
    rc |= expect_int("one file in the folder", count_dir_files(dir), 1);
    remove_dir_tree(dir);
    return rc;
}

/* What the writer refuses creates nothing: a frame read across a carrier boundary during its dispatch, and a YSF frame
   before a FICH has verified the transmission on this carrier. */
static int
test_mbe_out_refuses_unconfirmed_and_carrier_crossing_frames(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_mbe_refuse")) {
        return 1;
    }
    static dsd_opts opts;
    static dsd_state state;
    char bits[49] = {0};

    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.frame_dispatch_active = 1;
    state.frame_dispatch_synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.frame_dispatch_carrier_seq = 4U;
    state.carrier_seq = 5U;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, bits);
    rc |= expect_true("carrier-crossing frame creates nothing", opts.mbe_out_f == NULL);

    /* Nor a frame read after an input interruption cut it (a Signal search's yield, or a stalled live read): its rest is
       erasures getSymbol() stood in. */
    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.frame_dispatch_active = 1;
    state.frame_dispatch_synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    state.frame_dispatch_carrier_seq = 4U;
    state.carrier_seq = 4U;
    state.input_interrupted = 1;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, bits);
    rc |= expect_true("frame read after an input interruption creates nothing", opts.mbe_out_f == NULL);
    state.input_interrupted = 0;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, bits);
    rc |= expect_true("the next whole frame creates the capture", opts.mbe_out_f != NULL);
    closeMbeOutFile(&opts, &state);
    remove_dir_tree(dir);
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_mbe_refuse")) {
        return 1;
    }

    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_YSF_POS;
    state.ysf_fich_confirmed = 0;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, bits);
    rc |= expect_true("unconfirmed ysf frame creates nothing", opts.mbe_out_f == NULL);
    /* Borrowing the NXDN decoder changes nothing: the dispatch says YSF. */
    state.synctype = DSD_SYNC_NXDN_POS;
    state.frame_dispatch_active = 1;
    state.frame_dispatch_synctype = DSD_SYNC_YSF_POS;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, bits);
    rc |= expect_true("unconfirmed borrowed ysf frame creates nothing", opts.mbe_out_f == NULL);
    rc |= expect_int("nothing in the folder", count_dir_files(dir), 0);

    state.ysf_fich_confirmed = 1;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, bits);
    rc |= expect_true("confirmed ysf frame creates the capture", opts.mbe_out_f != NULL);
    rc |= expect_int("borrowed frame owned by ysf", opts.mbe_out_owner, dsd_mbe_out_owner_of(DSD_SYNC_YSF_POS));
    closeMbeOutFile(&opts, &state);
    remove_dir_tree(dir);
    return rc;
}

/* A capture holds one owner's frames in one format: a frame of another format or owner closes it, on either slot,
   before the next capture is created. A TDMA pair of one owner and format stays open side by side. */
static int
test_mbe_out_rotates_on_owner_and_format(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_mbe_rotate")) {
        return 1;
    }
    static dsd_opts opts;
    static dsd_state state;
    char ambe[49] = {0};
    char imbe[88] = {0};
    long size = 0;

    /* YSF V/D2 then full rate: one .amb, one .imc. */
    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_YSF_POS;
    state.ysf_fich_confirmed = 1;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_IMBE, imbe);
    rc |= expect_int("format change: open capture is imbe", opts.mbe_out_format, DSD_MBE_OUT_FORMAT_IMBE);
    closeMbeOutFile(&opts, &state);
    rc |= expect_int("format change: one amb", count_capture_files(dir, ".amb", &size), 1);
    rc |= expect_true("format change: amb holds two records", size == 4 + (2 * 8));
    rc |= expect_int("format change: one imc", count_capture_files(dir, ".imc", &size), 1);
    rc |= expect_true("format change: imc holds one record", size == 4 + 13);
    remove_dir_tree(dir);
    (void)dsd_mkdir(dir, 0700);

    /* DMR then NXDN, both AMBE: two files. */
    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    state.synctype = DSD_SYNC_NXDN_POS;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    rc |=
        expect_int("owner change: open capture is nxdn's", opts.mbe_out_owner, dsd_mbe_out_owner_of(DSD_SYNC_NXDN_POS));
    closeMbeOutFile(&opts, &state);
    rc |= expect_int("owner change: two amb files", count_capture_files(dir, ".amb", NULL), 2);
    remove_dir_tree(dir);
    (void)dsd_mkdir(dir, 0700);

    /* DMR slots 1 and 2 side by side. */
    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    dsd_mbe_out_write(&opts, &state, 1, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    rc |= expect_true("dmr pair: both slots open", opts.mbe_out_f != NULL && opts.mbe_out_fR != NULL);
    closeMbeOutFile(&opts, &state);
    closeMbeOutFileR(&opts, &state);
    rc |= expect_int("dmr pair: two files", count_capture_files(dir, ".amb", NULL), 2);
    remove_dir_tree(dir);
    (void)dsd_mkdir(dir, 0700);

    /* P25 Phase 2 slot 2, then Phase 1 (IMBE on slot 1), then Phase 2 slot 2 again: the Phase 1 frame retires the
       slot 2 capture, so the second Phase 2 burst starts a new one. */
    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_P25P2_POS;
    dsd_mbe_out_write(&opts, &state, 1, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    char first_slot2[1024];
    DSD_SNPRINTF(first_slot2, sizeof first_slot2, "%s", opts.mbe_out_fileR);
    state.synctype = DSD_SYNC_P25P1_POS;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_IMBE, imbe);
    rc |= expect_true("phase change: slot 2 retired", opts.mbe_out_fR == NULL);
    state.synctype = DSD_SYNC_P25P2_POS;
    dsd_mbe_out_write(&opts, &state, 1, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    rc |= expect_true("phase change: imc retired by the amb burst", opts.mbe_out_f == NULL);
    rc |= expect_true("phase change: fresh slot 2 capture", opts.mbe_out_fR != NULL);
    closeMbeOutFileR(&opts, &state);
    rc |= expect_int("phase change: two amb", count_capture_files(dir, ".amb", NULL), 2);
    rc |= expect_int("phase change: one imc", count_capture_files(dir, ".imc", NULL), 1);
    remove_dir_tree(dir);
    (void)dsd_mkdir(dir, 0700);

    /* P25 Phase 2 slot 2, then YSF on slot 1: another owner retires the slot 2 capture. */
    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_P25P2_POS;
    dsd_mbe_out_write(&opts, &state, 1, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    state.synctype = DSD_SYNC_YSF_POS;
    state.ysf_fich_confirmed = 1;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    rc |= expect_true("owner change: slot 2 retired", opts.mbe_out_fR == NULL);
    closeMbeOutFile(&opts, &state);
    rc |= expect_int("owner change: two amb", count_capture_files(dir, ".amb", NULL), 2);
    remove_dir_tree(dir);
    return rc;
}

/* A handle a caller attached (owner 0) takes every frame as it is: never rotated, never replaced. */
static int
test_mbe_out_attached_handle_is_written_as_is(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    mbe_out_test_reset(&opts, &state, NULL);
    FILE* out = tmpfile();
    if (!out) {
        return 1;
    }
    opts.mbe_out_f = out;
    char ambe[49] = {0};
    char imbe[88] = {0};
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    state.synctype = DSD_SYNC_P25P1_POS;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_IMBE, imbe);
    rc |= expect_true("attached handle kept", opts.mbe_out_f == out);
    fflush(out);
    (void)fseek(out, 0, SEEK_END);
    rc |= expect_true("attached handle took both records", ftell(out) == 8 + 13);
    fclose(out);
    opts.mbe_out_f = NULL;
    return rc;
}

/* A handle a caller attached keeps its frames, but the frame it takes still ends the other slot's capture when that
   capture is another protocol's: the P25 segment does not run on across the YSF frame. */
static int
test_mbe_out_attached_handle_retires_the_other_slot(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_mbe_attached")) {
        return 1;
    }
    static dsd_opts opts;
    static dsd_state state;
    mbe_out_test_reset(&opts, &state, dir);
    char ambe[49] = {0};
    char imbe[88] = {0};
    state.synctype = DSD_SYNC_P25P2_POS;
    dsd_mbe_out_write(&opts, &state, 1, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    rc |= expect_true("P25 Phase 2 slot 2 capture created", opts.mbe_out_fR != NULL);

    FILE* out = tmpfile();
    if (!out) {
        closeMbeOutFileR(&opts, &state);
        remove_dir_tree(dir);
        return 1;
    }
    opts.mbe_out_f = out;
    state.synctype = DSD_SYNC_YSF_POS;
    state.ysf_fich_confirmed = 1;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_IMBE, imbe);
    rc |= expect_true("attached handle kept", opts.mbe_out_f == out);
    rc |= expect_true("the other protocol's slot 2 capture closed", opts.mbe_out_fR == NULL);
    fflush(out);
    (void)fseek(out, 0, SEEK_END);
    rc |= expect_true("attached handle took the record", ftell(out) == 13);
    fclose(out);
    opts.mbe_out_f = NULL;
    closeMbeOutFileR(&opts, &state);
    remove_dir_tree(dir);
    return rc;
}

/* A folder that refuses files costs one creation attempt a second and one error per run of failures. */
static int
test_mbe_out_failed_creation_is_throttled_and_logged_once(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_mbe_fail")) {
        return 1;
    }
    char missing[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(missing, sizeof missing, "%s/missing", dir);
    static dsd_opts opts;
    static dsd_state state;
    mbe_out_test_reset(&opts, &state, missing);
    state.synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    char ambe[49] = {0};

    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_mbe_fail_log") != 0) {
        remove_dir_tree(dir);
        return 1;
    }
    const double before = dsd_realtime_mono_s();
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    const double retry_at = opts.mbe_out_retry_at;
    /* The retry time passes: one more attempt, still failing, still no second error. */
    opts.mbe_out_retry_at = 0.0;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    (void)dsd_test_capture_stderr_end(&cap);
    char log[4096];
    (void)dsd_test_capture_stderr_read(&cap, log, sizeof log);

    rc |= expect_true("failed creation leaves no handle", opts.mbe_out_f == NULL);
    rc |= expect_true("failed creation sets a retry time ahead", retry_at > before + 0.5);
    rc |= expect_int("failed creation reported", opts.mbe_out_fail_logged, 1);
    int reports = 0;
    for (const char* p = strstr(log, "couldn't create an MBE capture"); p != NULL;
         p = strstr(p + 1, "couldn't create an MBE capture")) {
        reports++;
    }
    rc |= expect_int("one error for the run of failures", reports, 1);
    rc |= expect_int("failed creation leaves the folder unshown", opts.mbe_out_dir_ready, 0);

    /* The folder appears, but the retry time is still ahead: the frame waits for it rather than creating the file. */
    (void)dsd_mkdir(missing, 0700);
    opts.mbe_out_retry_at = dsd_realtime_mono_s() + 3600.0;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    rc |= expect_true("creation waits for the retry time", opts.mbe_out_f == NULL);

    opts.mbe_out_retry_at = 0.0;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    rc |= expect_true("creation succeeds once the folder exists", opts.mbe_out_f != NULL);
    rc |= expect_int("success ends the run of failures", opts.mbe_out_fail_logged, 0);
    rc |= expect_int("success shows the folder in the frontends (issue #1023)", opts.mbe_out_dir_ready, 1);
    closeMbeOutFile(&opts, &state);
    remove_dir_tree(missing);
    remove_dir_tree(dir);
    return rc;
}

/* Each protocol's closer closes its own captures and a caller's attached handle, never another protocol's. */
static int
test_mbe_out_close_protocol_closes_only_its_own(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_mbe_close")) {
        return 1;
    }
    static dsd_opts opts;
    static dsd_state state;
    char ambe[49] = {0};
    mbe_out_test_reset(&opts, &state, dir);
    state.synctype = DSD_SYNC_YSF_NEG;
    state.ysf_fich_confirmed = 1;
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_AMBE, ambe);

    static const int others[] = {DSD_SYNC_DPMR_FS1_POS, DSD_SYNC_NXDN_POS,        DSD_SYNC_DMR_BS_DATA_POS,
                                 DSD_SYNC_DMR_MS_DATA,  DSD_SYNC_X2TDMA_DATA_POS, DSD_SYNC_EDACS_POS,
                                 DSD_SYNC_P25P1_POS,    DSD_SYNC_P25P2_POS,       DSD_SYNC_DSTAR_HD_POS};
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        dsd_mbe_out_close_protocol(&opts, &state, DSD_MBE_OUT_BOTH, others[i]);
    }
    rc |= expect_true("ysf capture survives other protocols' closers", opts.mbe_out_f != NULL);
    dsd_mbe_out_close_protocol(&opts, &state, DSD_MBE_OUT_BOTH, DSD_SYNC_YSF_POS);
    rc |= expect_true("ysf closer closes it, either polarity", opts.mbe_out_f == NULL);

    /* P25's closers act for both phases; ProVoice's capture is EDACS's to close. */
    state.synctype = DSD_SYNC_P25P2_NEG;
    dsd_mbe_out_write(&opts, &state, 1, DSD_MBE_OUT_FORMAT_AMBE, ambe);
    dsd_mbe_out_close_protocol(&opts, &state, DSD_MBE_OUT_SLOT2, DSD_SYNC_P25P1_POS);
    rc |= expect_true("p25 closer closes a phase 2 capture", opts.mbe_out_fR == NULL);
    state.synctype = DSD_SYNC_PROVOICE_POS;
    char imbe[88] = {0};
    dsd_mbe_out_write(&opts, &state, 0, DSD_MBE_OUT_FORMAT_IMBE, imbe);
    dsd_mbe_out_close_protocol(&opts, &state, DSD_MBE_OUT_SLOT1, DSD_SYNC_EDACS_NEG);
    rc |= expect_true("edacs closer closes a provoice capture", opts.mbe_out_f == NULL);

    FILE* attached = tmpfile();
    if (attached) {
        opts.mbe_out_f = attached;
        opts.mbe_out = 1;
        dsd_mbe_out_close_protocol(&opts, &state, DSD_MBE_OUT_SLOT1, DSD_SYNC_NXDN_POS);
        rc |= expect_true("any closer closes an attached handle", opts.mbe_out_f == NULL);
    }
    remove_dir_tree(dir);
    return rc;
}

static int
test_truncated_reads_fail(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    char bits[88] = {0};

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    FILE* empty = tmpfile();
    FILE* short_imbe = tmpfile();
    FILE* short_ambe = tmpfile();
    if (!empty || !short_imbe || !short_ambe) {
        DSD_FPRINTF(stderr, "tmpfile failed: %s\n", strerror(errno));
        if (empty) {
            fclose(empty);
        }
        if (short_imbe) {
            fclose(short_imbe);
        }
        if (short_ambe) {
            fclose(short_ambe);
        }
        return 1;
    }

    opts.mbe_in_f = empty;
    rc |= expect_int("empty-imbe", readImbe4400Data(&opts, &state, bits), 1);

    fputc(0x22, short_imbe);
    fputc(0xAA, short_imbe);
    rewind(short_imbe);
    opts.mbe_in_f = short_imbe;
    rc |= expect_int("short-imbe", readImbe4400Data(&opts, &state, bits), 1);

    fputc(0x33, short_ambe);
    for (int i = 0; i < 6; i++) {
        fputc(0xAA, short_ambe);
    }
    rewind(short_ambe);
    opts.mbe_in_f = short_ambe;
    rc |= expect_int("short-ambe-tail", readAmbe2450Data(&opts, &state, bits), 1);

    fclose(empty);
    fclose(short_imbe);
    fclose(short_ambe);
    opts.mbe_in_f = NULL;
    return rc;
}

static int
write_cookie_file(char* path, size_t path_size, const char* prefix, const char cookie[4]) {
    int fd = dsd_test_mkstemp(path, path_size, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        return 1;
    }
    FILE* f = dsd_test_fdopen(fd, "wb");
    if (!f) {
        DSD_FPRINTF(stderr, "fdopen failed: %s\n", strerror(errno));
        (void)dsd_close(fd);
        (void)remove(path);
        return 1;
    }
    if (fwrite(cookie, 1, 4, f) != 4) {
        DSD_FPRINTF(stderr, "fwrite(%s) failed\n", path);
        fclose(f);
        (void)remove(path);
        return 1;
    }
    fclose(f);
    return 0;
}

static int
write_short_cookie_file(char* path, size_t path_size, const char* prefix) {
    int fd = dsd_test_mkstemp(path, path_size, prefix);
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        return 1;
    }
    FILE* f = dsd_test_fdopen(fd, "wb");
    if (!f) {
        DSD_FPRINTF(stderr, "fdopen failed: %s\n", strerror(errno));
        (void)dsd_close(fd);
        (void)remove(path);
        return 1;
    }
    if (fwrite(".a", 1, 2, f) != 2) {
        DSD_FPRINTF(stderr, "fwrite(%s) failed\n", path);
        fclose(f);
        (void)remove(path);
        return 1;
    }
    fclose(f);
    return 0;
}

static int
test_open_mbe_in_file_classifies_cookies(void) {
    int rc = 0;

    struct {
        const char* prefix;
        char cookie[4];
        int want_type;
    } cases[] = {
        {"mbe_in_amb", {'.', 'a', 'm', 'b'}, 1},  {"mbe_in_imb", {'.', 'i', 'm', 'b'}, 0},
        {"mbe_in_imc", {'.', 'i', 'm', 'c'}, 4},  {"mbe_in_dmb", {'.', 'd', 'm', 'b'}, 2},
        {"mbe_in_bad", {'n', 'o', 'p', 'e'}, -1},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char path[DSD_TEST_PATH_MAX];
        static dsd_opts opts;
        static dsd_state state;

        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);

        if (write_cookie_file(path, sizeof path, cases[i].prefix, cases[i].cookie) != 0) {
            return 1;
        }
        DSD_SNPRINTF(opts.mbe_in_file, sizeof opts.mbe_in_file, "%s", path);

        openMbeInFile(&opts, &state);
        rc |= expect_int(cases[i].prefix, state.mbe_file_type, cases[i].want_type);
        if (cases[i].want_type < 0) {
            rc |= expect_true("mbe bad cookie closes handle", opts.mbe_in_f == NULL);
        }

        if (opts.mbe_in_f) {
            fclose(opts.mbe_in_f);
            opts.mbe_in_f = NULL;
        }
        (void)remove(path);
    }

    return rc;
}

static int
test_open_mbe_in_file_accepts_sdrtrunk_extension(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    char path[DSD_TEST_PATH_MAX];
    static dsd_opts opts;
    static dsd_state state;

    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_sdrtrunk_input")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    if (dsd_test_path_join(path, sizeof path, dir, "call.mbe") != 0) {
        (void)remove_dir(dir);
        return 1;
    }
    FILE* f = dsd_fopen_private(path, "wb");
    if (!f) {
        DSD_FPRINTF(stderr, "dsd_fopen_private(%s) failed: %s\n", path, strerror(errno));
        (void)remove_dir(dir);
        return 1;
    }
    if (fwrite("{}\n", 1, 3, f) != 3) {
        DSD_FPRINTF(stderr, "fwrite(%s) failed\n", path);
        fclose(f);
        (void)remove(path);
        (void)remove_dir(dir);
        return 1;
    }
    fclose(f);

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.mbe_in_file, sizeof opts.mbe_in_file, "%s", path);

    openMbeInFile(&opts, &state);
    rc |= expect_int("sdrtrunk mbe extension", state.mbe_file_type, 3);
    rc |= expect_true("sdrtrunk mbe handle remains open", opts.mbe_in_f != NULL);

    if (opts.mbe_in_f) {
        fclose(opts.mbe_in_f);
        opts.mbe_in_f = NULL;
    }
    (void)remove(path);
    (void)remove_dir(dir);
    return rc;
}

static int
test_open_mbe_in_file_rejects_short_cookie_without_handle(void) {
    int rc = 0;
    char path[DSD_TEST_PATH_MAX];
    static dsd_opts opts;
    static dsd_state state;

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    state.mbe_file_type = 99;

    if (write_short_cookie_file(path, sizeof path, "mbe_in_short") != 0) {
        return 1;
    }
    DSD_SNPRINTF(opts.mbe_in_file, sizeof opts.mbe_in_file, "%s", path);

    openMbeInFile(&opts, &state);
    rc |= expect_int("mbe short cookie rejected", state.mbe_file_type, -1);
    rc |= expect_true("mbe short cookie closes handle", opts.mbe_in_f == NULL);

    if (opts.mbe_in_f) {
        fclose(opts.mbe_in_f);
        opts.mbe_in_f = NULL;
    }
    (void)remove(path);
    return rc;
}

static int
test_symbol_capture_open_writes_expected_headers(void) {
    static const unsigned char soft_header[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE] = {
        'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', 2, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, 0, 0, 0, 0, 0, 0,
    };
    int rc = 0;

    char path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(path, sizeof path, "symbol_soft");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(path);

    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.symbol_out_file, sizeof opts.symbol_out_file, "%s", path);

    rc |= expect_int("symbol file opens", openSymbolOutFile(&opts, &state), 0);
    rc |= expect_true("symbol file handle opened", opts.symbol_out_f != NULL);
    closeSymbolOutFile(&opts, &state);
    rc |= expect_true("symbol close clears handle", opts.symbol_out_f == NULL);

    unsigned char bytes[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE];
    size_t got = 0;
    if (read_file_exact(path, bytes, sizeof bytes, &got) != 0) {
        rc = 1;
    } else {
        rc |= expect_int("symbol file size", (int)got, (int)sizeof soft_header);
        rc |= expect_true("symbol soft header bytes", memcmp(bytes, soft_header, sizeof soft_header) == 0);
    }
    (void)remove(path);

    return rc;
}

static int
test_symbol_capture_auto_rotation_reopens_and_logs_event(void) {
    static const unsigned char soft_header[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE] = {
        'D', 'S', 'D', 'N', 'S', 'Y', 'M', '2', 2, DSD_SYMBOL_CAPTURE_SOFT_RECORD_SIZE, 0, 0, 0, 0, 0, 0,
    };
    int rc = 0;
    char cwd[DSD_TEST_PATH_MAX];
    char dir[DSD_TEST_PATH_MAX];
    char old_path[DSD_TEST_PATH_MAX];
    char new_path[DSD_TEST_PATH_MAX];

    if (!test_getcwd(cwd, sizeof cwd)) {
        DSD_FPRINTF(stderr, "getcwd failed: %s\n", strerror(errno));
        return 1;
    }
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_symbol_rotate")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    if (dsd_test_path_join(old_path, sizeof old_path, dir, "old_symbol_capture.bin") != 0) {
        (void)remove_dir(dir);
        return 1;
    }

    // Seed an auto-rotated soft symbol capture with a known old filename and event history.
    static dsd_opts opts;
    static dsd_state state;
    static Event_History_I history[2];
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_MEMSET(history, 0, sizeof history);
    state.event_history_s = history;
    DSD_SNPRINTF(opts.symbol_out_file, sizeof opts.symbol_out_file, "%s", old_path);
    const dsd_call_observation active_observation = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 4321U,
        .policy_target_id = 4321U,
        .ota_source_id = 1234U,
    };
    rc |= expect_true("rotation seeds active canonical call",
                      dsd_call_state_observe(&state, &active_observation, DSD_CALL_BOUNDARY_BEGIN) > 0);
    dsd_call_snapshot active_before = {0};
    rc |= expect_true("rotation canonical call available before notice",
                      dsd_call_state_get(&state, 0U, &active_before) > 0);

    rc |= expect_int("rotation source opens", openSymbolOutFile(&opts, &state), 0);
    rc |= expect_true("rotation source handle opened", opts.symbol_out_f != NULL);
    /* An automatic capture an hour old; a manual open leaves automatic mode off, so it is set after the open. */
    opts.symbol_out_file_is_auto = 1;
    opts.symbol_out_file_creation_time = time(NULL) - 4000;
    if (opts.symbol_out_f) {
        rc |= expect_true("rotation old file marker written", fputc(0xA5, opts.symbol_out_f) != EOF);
        rc |= expect_int("rotation old file flushed", fflush(opts.symbol_out_f), 0);
    }

    // Rotate from inside the capture directory so generated relative paths can be checked.
    time_t before = time(NULL);
    if (test_chdir(dir) != 0) {
        DSD_FPRINTF(stderr, "chdir(%s) failed: %s\n", dir, strerror(errno));
        closeSymbolOutFile(&opts, &state);
        (void)remove(old_path);
        (void)remove_dir(dir);
        return 1;
    }
    rotate_symbol_out_file(&opts, &state);
    time_t after = time(NULL);
    if (test_chdir(cwd) != 0) {
        DSD_FPRINTF(stderr, "chdir(%s) restore failed: %s\n", cwd, strerror(errno));
        closeSymbolOutFile(&opts, &state);
        return 1;
    }

    rc |= expect_true("rotation keeps handle open", opts.symbol_out_f != NULL);
    rc |= expect_true("rotation generated capture name", has_suffix(opts.symbol_out_file, "_dibit_capture.bin"));
    rc |= expect_true("rotation updates creation time", opts.symbol_out_file_creation_time >= before);
    rc |= expect_true("rotation creation time bounded", opts.symbol_out_file_creation_time <= after + 1);
    dsd_call_snapshot active_after = {0};
    rc |= expect_true("rotation canonical call available after notice",
                      dsd_call_state_get(&state, 0U, &active_after) > 0);
    rc |= expect_int("rotation preserves active call phase", (int)active_after.phase, DSD_CALL_PHASE_ACTIVE);
    rc |= expect_u64("rotation preserves active call epoch", active_after.epoch, active_before.epoch);
    rc |= expect_u64("rotation preserves active call source", active_after.ota_source_id, 1234U);

    // The user-visible event should name the generated capture without being attributed to radio data.
    Event_History* rotated = &state.event_history_s[0].Event_History_Items[1];
    rc |= expect_int("rotation event category", rotated->category, DSD_EVENT_CATEGORY_SYSTEM);
    rc |= expect_int("rotation event source", (int)rotated->source_id, 0);
    rc |= expect_int("rotation event target", (int)rotated->target_id, 0);
    rc |= expect_true("rotation event string", strstr(rotated->event_string, "Dibit Capture File Rotated") != NULL);
    rc |= expect_true("rotation event names capture", strstr(rotated->event_string, opts.symbol_out_file) != NULL);

    closeSymbolOutFile(&opts, &state);
    rc |= expect_true("rotation close clears handle", opts.symbol_out_f == NULL);

    // Both old and new files should retain soft-capture headers; the old file keeps its marker.
    unsigned char old_bytes[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE + 1];
    size_t got = 0;
    if (read_file_exact(old_path, old_bytes, sizeof old_bytes, &got) != 0) {
        rc = 1;
    } else {
        rc |= expect_int("rotation old file size", (int)got, (int)sizeof old_bytes);
        rc |= expect_true("rotation old file header", memcmp(old_bytes, soft_header, sizeof soft_header) == 0);
        rc |= expect_byte("rotation old file marker", old_bytes[sizeof soft_header], 0xA5);
    }

    if (dsd_test_path_join(new_path, sizeof new_path, dir, opts.symbol_out_file) == 0) {
        unsigned char new_bytes[DSD_SYMBOL_CAPTURE_SOFT_HEADER_SIZE];
        got = 0;
        if (read_file_exact(new_path, new_bytes, sizeof new_bytes, &got) != 0) {
            rc = 1;
        } else {
            rc |= expect_int("rotation new file size", (int)got, (int)sizeof new_bytes);
            rc |= expect_true("rotation new file header", memcmp(new_bytes, soft_header, sizeof soft_header) == 0);
        }
        (void)remove(new_path);
    } else {
        rc = 1;
    }

    (void)remove(old_path);
    (void)remove_dir(dir);
    dsd_state_ext_free_all(&state);
    return rc;
}

static int
test_wav_output_helpers_create_temp_and_raw_files(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_out")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    rc |= expect_true("open wav null filename rejects", open_wav_file(dir, NULL, 64, 8000, 0) == NULL);
    char too_small[8] = {0};
    rc |= expect_true("open wav short filename rejects",
                      open_wav_file(dir, too_small, sizeof too_small, 8000, 0) == NULL);

    struct {
        uint8_t ext;
        int wants_suffix;
    } cases[] = {
        {0, 0},
        {1, 1},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char path[DSD_TEST_PATH_MAX];
        DSD_MEMSET(path, 0, sizeof path);
        SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, cases[i].ext);
        rc |= expect_true("open wav returns handle", wav != NULL);
        rc |= expect_true("open wav writes temp path", strstr(path, "TEMP_") != NULL);
        rc |= expect_true("open wav path in dir", strstr(path, dir) == path);
        rc |= expect_int("open wav suffix policy", has_suffix(path, ".wav"), cases[i].wants_suffix);
        if (wav) {
            wav = close_wav_file(wav);
            rc |= expect_true("close wav returns null", wav == NULL);
            rc |= expect_wav_header("open wav RIFF/WAVE header", path);
            rc |= expect_true("open wav header-only size", file_size_or_negative(path) >= 44);
        }
        (void)remove(path);
    }

    char raw_path[DSD_TEST_PATH_MAX];
    int fd = dsd_test_mkstemp(raw_path, sizeof raw_path, "raw_wav");
    if (fd < 0) {
        DSD_FPRINTF(stderr, "dsd_test_mkstemp failed: %s\n", strerror(errno));
        (void)remove_dir(dir);
        return 1;
    }
    (void)dsd_close(fd);
    (void)remove(raw_path);

    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    DSD_SNPRINTF(opts.wav_out_file_raw, sizeof opts.wav_out_file_raw, "%s", raw_path);

    openWavOutFileRaw(&opts, &state);
    rc |= expect_true("raw wav handle opened", opts.wav_out_raw != NULL);
    if (opts.wav_out_raw) {
        opts.wav_out_raw = close_wav_file(opts.wav_out_raw);
        rc |= expect_true("raw wav close clears handle", opts.wav_out_raw == NULL);
        rc |= expect_wav_header("raw wav RIFF/WAVE header", raw_path);
        rc |= expect_true("raw wav header-only size", file_size_or_negative(raw_path) >= 44);
        /* The analog sink rate, which every block is converted to (issue #633); a zeroed opts has no raw output rate
           set, so it is the 48 kHz default. */
        SF_INFO raw_info;
        DSD_MEMSET(&raw_info, 0, sizeof raw_info);
        SNDFILE* raw = sf_open(raw_path, SFM_READ, &raw_info);
        rc |= expect_true("raw wav reopens", raw != NULL);
        if (raw) {
            sf_close(raw);
        }
        rc |= expect_true("raw wav runs at the analog sink rate", raw_info.samplerate == 48000);
    }
    (void)remove(raw_path);
    (void)remove_dir(dir);
    return rc;
}

static int
test_close_and_rename_wav_removes_header_only_files(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_close")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    rc |= expect_true("close rename null filename rejects",
                      close_and_rename_wav_file_ex(NULL, NULL, NULL, dir, NULL, 0, 1, NULL) == NULL);
    rc |= expect_true("close rename empty filename rejects",
                      close_and_rename_wav_file_ex(NULL, NULL, "", dir, NULL, 0, 1, NULL) == NULL);

    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 1);
    rc |= expect_true("close rename source wav opened", wav != NULL);
    if (wav) {
        rc |= expect_true("close rename header-only returns null",
                          close_and_rename_wav_file_ex(wav, NULL, path, dir, NULL, 0, 1, NULL) == NULL);
        rc |= expect_true("close rename header-only removed source", file_size_or_negative(path) < 0);
    }

    (void)remove(path);
    (void)remove_dir(dir);
    return rc;
}

static int
test_close_and_rename_wav_preserves_nonempty_event_file(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_rename")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 0);
    rc |= expect_true("close rename nonempty source wav opened", wav != NULL);
    if (wav) {
        rc |= expect_true("close rename wrote pcm samples", write_wav_test_samples(wav));

        static Event_History_I history;
        DSD_MEMSET(&history, 0, sizeof history);
        Event_History* item = &history.Event_History_Items[0];
        item->event_time = (time_t)1700000000;
        item->gi = 1;
        item->source_id = 98765U;
        item->target_id = 12345U;
        DSD_SNPRINTF(item->sysid_string, sizeof item->sysid_string, "%s", "SYS-A");
        DSD_SNPRINTF(item->src_str, sizeof item->src_str, "%s", "SRCUNIT");
        DSD_SNPRINTF(item->tgt_str, sizeof item->tgt_str, "%s", "TGTUNIT");

        rc |= expect_true("close rename nonempty returns null",
                          close_and_rename_wav_file_ex(wav, NULL, path, dir, &history, 0, 1, NULL) == NULL);
        rc |= expect_true("close rename nonempty removed temp source", file_size_or_negative(path) < 0);

        char renamed[DSD_TEST_PATH_MAX];
        rc |= expect_true("close rename nonempty creates event filename",
                          find_wav_rename_output_for_string_event(renamed, sizeof renamed, dir, item));
        if (renamed[0] != '\0') {
            rc |= expect_true("close rename filename has system", strstr(renamed, "SYS-A") != NULL);
            rc |= expect_true("close rename filename has private tag", strstr(renamed, "_PRIVATE_") != NULL);
            rc |= expect_true("close rename filename has target string", strstr(renamed, "TGT_TGTUNIT") != NULL);
            rc |= expect_true("close rename filename has source string", strstr(renamed, "SRC_SRCUNIT") != NULL);
            rc |= expect_wav_header("close rename final RIFF/WAVE header", renamed);
            rc |= expect_true("close rename final has audio data", file_size_or_negative(renamed) > 44);
            (void)remove(renamed);
        }
    }

    (void)remove(path);
    (void)remove_dir(dir);
    return rc;
}

/* Issue #903: each party in a WAV name by its text where it has one, else by its number, else nothing (issue #888 B9):
 * a Type-D call named by its target message alone keeps the target's prefix with no source decoded. */
static int
test_close_and_rename_wav_names_each_party(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_party")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 0);
    rc |= expect_true("party rename source wav opened", wav != NULL);
    if (wav) {
        rc |= expect_true("party rename wrote pcm samples", write_wav_test_samples(wav));
        static Event_History_I history;
        DSD_MEMSET(&history, 0, sizeof history);
        Event_History* item = &history.Event_History_Items[0];
        item->event_time = (time_t)1700002000;
        item->gi = 0;
        item->target_id = 5U;
        DSD_SNPRINTF(item->sysid_string, sizeof item->sysid_string, "%s", "SYS-D");
        DSD_SNPRINTF(item->tgt_str, sizeof item->tgt_str, "%s", "03-0005");
        rc |= expect_true("party rename returns null",
                          close_and_rename_wav_file_ex(wav, NULL, path, dir, &history, 0, 1, NULL) == NULL);
        char renamed[DSD_TEST_PATH_MAX];
        renamed[0] = '\0';
        char datestr[9];
        char timestr[7];
        (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_DATE_COMPACT, datestr, sizeof datestr);
        (void)dsd_format_local_datetime(item->event_time, DSD_LOCAL_DATETIME_TIME_COMPACT, timestr, sizeof timestr);
        int found = 0;
        for (unsigned int n = 0; n <= UINT16_MAX && !found; n++) {
            DSD_SNPRINTF(renamed, sizeof renamed, "%s/%s_%s_%05u_SYS-D_GROUP_TGT_03-0005_SRC_.wav", dir, datestr,
                         timestr, n);
            found = file_size_or_negative(renamed) > 0;
        }
        rc |= expect_true("party rename keeps the target text and names no source", found);
        if (found) {
            (void)remove(renamed);
        }
    }
    (void)remove(path);
    (void)remove_dir(dir);
    return rc;
}

static int
test_close_and_rename_wav_numeric_and_failure_paths(void) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_numeric")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 0);
    rc |= expect_true("numeric rename source wav opened", wav != NULL);
    if (wav) {
        rc |= expect_true("numeric rename wrote pcm samples", write_wav_test_samples(wav));

        static Event_History_I history;
        DSD_MEMSET(&history, 0, sizeof history);
        Event_History* item = &history.Event_History_Items[0];
        item->event_time = (time_t)1700001000;
        item->gi = 0;
        item->source_id = 222U;
        item->target_id = 333U;
        DSD_SNPRINTF(item->sysid_string, sizeof item->sysid_string, "%s", "SYS-N");

        rc |= expect_true("numeric rename returns null",
                          close_and_rename_wav_file_ex(wav, NULL, path, dir, &history, 0, 1, NULL) == NULL);
        rc |= expect_true("numeric rename removed temp source", file_size_or_negative(path) < 0);

        char renamed[DSD_TEST_PATH_MAX];
        rc |= expect_true("numeric rename creates event filename",
                          find_wav_rename_output_for_numeric_event(renamed, sizeof renamed, dir, item));
        if (renamed[0] != '\0') {
            rc |= expect_true("numeric rename filename has system", strstr(renamed, "SYS-N") != NULL);
            rc |= expect_true("numeric rename filename has group tag", strstr(renamed, "_GROUP_") != NULL);
            rc |= expect_true("numeric rename filename has target id", strstr(renamed, "TGT_333") != NULL);
            rc |= expect_true("numeric rename filename has source id", strstr(renamed, "SRC_222") != NULL);
            rc |= expect_wav_header("numeric rename final RIFF/WAVE header", renamed);
            rc |= expect_true("numeric rename final has audio data", file_size_or_negative(renamed) > 44);
            (void)remove(renamed);
        }
    }

    char fail_path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(fail_path, 0, sizeof fail_path);
    wav = open_wav_file(dir, fail_path, sizeof fail_path, 8000, 0);
    rc |= expect_true("rename failure source wav opened", wav != NULL);
    if (wav) {
        rc |= expect_true("rename failure wrote pcm samples", write_wav_test_samples(wav));
        char missing_dir[DSD_TEST_PATH_MAX];
        DSD_SNPRINTF(missing_dir, sizeof missing_dir, "%s%cmissing", dir, dsd_test_path_sep());
        rc |= expect_true("rename failure returns null",
                          close_and_rename_wav_file_ex(wav, NULL, fail_path, missing_dir, NULL, 0, 1, NULL) == NULL);
        rc |= expect_true("rename failure keeps original temp wav", file_size_or_negative(fail_path) > 44);
    }

    (void)remove(path);
    (void)remove(fail_path);
    (void)remove_dir(dir);
    return rc;
}

// The sidecar files a recording at its call's start (event_start_time), or at the WAV's open time when per-call WAV
// was switched on after the call began; close_and_rename_wav_file_ex() hands the exporter that open time.
static int
close_and_rename_rdio_case(const char* label, time_t opened, time_t want_start) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_rdio")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 0);
    rc |= expect_true("rdio rename source wav opened", wav != NULL);
    if (wav) {
        rc |= expect_true("rdio rename wrote pcm samples", write_wav_test_samples(wav));

        static dsd_opts opts;
        static Event_History_I history;
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&history, 0, sizeof history);
        opts.rdio_mode = DSD_RDIO_MODE_DIRWATCH;
        opts.rdio_system_id = 48;
        opts.rdio_upload_timeout_ms = 5000;
        opts.rdio_upload_retries = 1;

        Event_History* item = &history.Event_History_Items[0];
        // A 10-second call, closed at its end: event_time is the row's last activity.
        item->event_start_time = (time_t)1700001990;
        item->event_time = (time_t)1700002000;
        item->gi = 0;
        item->source_id = 660045U;
        item->target_id = 1201U;
        // The sidecar's freq is the frequency the call was heard on, never the trunk channel number.
        item->channel = 0x10C8U;
        item->freq_hz = 851012500;
        item->enc = 1;
        DSD_SNPRINTF(item->sysid_string, sizeof item->sysid_string, "%s", "P25_TEST");
        DSD_SNPRINTF(item->t_name, sizeof item->t_name, "%s", "FIRE DISP");

        rc |= expect_true("rdio rename returns null",
                          close_and_rename_wav_file_ex(wav, &opts, path, dir, &history, opened, 1, NULL) == NULL);
        rc |= expect_true("rdio rename removed temp source", file_size_or_negative(path) < 0);

        // The file is still named for the row's last activity (event_time); only the sidecar files the call by
        // its start.
        char renamed[DSD_TEST_PATH_MAX];
        rc |= expect_true("rdio rename creates event filename",
                          find_wav_rename_output_for_numeric_event(renamed, sizeof renamed, dir, item));
        if (renamed[0] != '\0') {
            char sidecar[DSD_TEST_PATH_MAX];
            char body[4096];
            if (make_rdio_sidecar_path(renamed, sidecar, sizeof sidecar) != 0
                || read_file_prefix(sidecar, body, sizeof body) != 0) {
                rc = 1;
            } else {
                // Four samples round down to no length, so the recording stops where it starts.
                char want[64];
                DSD_SNPRINTF(want, sizeof want, "\"start_time\": %lld,", (long long)want_start);
                rc |= expect_true(label, strstr(body, want) != NULL);
                DSD_SNPRINTF(want, sizeof want, "\"stop_time\": %lld,", (long long)want_start);
                rc |= expect_true(label, strstr(body, want) != NULL);
                rc |= expect_true("rdio sidecar talkgroup", strstr(body, "\"talkgroup\": 1201") != NULL);
                rc |=
                    expect_true("rdio sidecar talkgroup tag", strstr(body, "\"talkgroup_tag\": \"FIRE DISP\"") != NULL);
                rc |= expect_true("rdio sidecar source",
                                  strstr(body, "\"srcList\": [{\"pos\":0,\"src\":660045}]") != NULL);
                rc |= expect_true("rdio sidecar frequency", strstr(body, "\"freq\": 851012500") != NULL);
                rc |= expect_true("rdio sidecar system", strstr(body, "\"system\": 48") != NULL);
                rc |= expect_true("rdio sidecar short name", strstr(body, "\"short_name\": \"P25_TEST\"") != NULL);
                rc |= expect_true("rdio sidecar encrypted", strstr(body, "\"encrypted\": true") != NULL);
            }
            (void)remove(sidecar);
            (void)remove(renamed);
        }
    }

    (void)remove(path);
    (void)remove_dir(dir);
    return rc;
}

/*
 * Issue #708: a radio identity can hold characters a file name cannot. M17's base-40 callsigns have '/' and '.', and a
 * D-STAR callsign carries its suffix after a '/'. The recording is published under a name with them replaced, as a
 * service name's are; the call's row keeps the identity as received, and so does the rdio-scanner sidecar.
 */
static int
publish_unsafe_identity_case(const char* label, const char* sys, const char* tgt, const char* src, uint32_t target_id,
                             const char* want_name_tail) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_identity")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 0);
    rc |= expect_true(label, wav != NULL);
    if (wav) {
        rc |= expect_true(label, write_wav_test_samples(wav));

        static dsd_opts opts;
        static Event_History_I history;
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&history, 0, sizeof history);
        opts.rdio_mode = DSD_RDIO_MODE_DIRWATCH;
        opts.rdio_system_id = 17;
        opts.rdio_upload_timeout_ms = 5000;
        opts.rdio_upload_retries = 1;
        Event_History* item = &history.Event_History_Items[0];
        item->event_start_time = (time_t)1700003000;
        item->event_time = (time_t)1700003005;
        item->gi = 0;
        item->target_id = target_id;
        DSD_SNPRINTF(item->sysid_string, sizeof item->sysid_string, "%s", sys);
        DSD_SNPRINTF(item->tgt_str, sizeof item->tgt_str, "%s", tgt);
        DSD_SNPRINTF(item->src_str, sizeof item->src_str, "%s", src);

        rc |= expect_true(label, close_and_rename_wav_file_ex(wav, &opts, path, dir, &history, 0, 1, NULL) == NULL);
        rc |= expect_true(label, strcmp(item->sysid_string, sys) == 0 && strcmp(item->tgt_str, tgt) == 0
                                     && strcmp(item->src_str, src) == 0);

        dir_files_ctx files;
        DSD_MEMSET(&files, 0, sizeof files);
        files.dir = dir;
        (void)dsd_dir_list(dir, collect_dir_file, &files);
        int recordings = 0;
        int temps = 0;
        char renamed[DSD_TEST_PATH_MAX] = {0};
        for (int i = 0; i < files.count; i++) {
            if (strncmp(files.names[i], "TEMP_", 5) == 0) {
                temps++;
            } else if (has_suffix(files.names[i], ".wav")) {
                recordings++;
                DSD_SNPRINTF(renamed, sizeof renamed, "%s/%s", dir, files.names[i]);
                rc |= expect_true(label, has_suffix(files.names[i], want_name_tail));
            }
        }
        if (temps != 0 || recordings != 1) {
            DSD_FPRINTF(stderr, "%s: %d recordings published, %d left under a temp name\n", label, recordings, temps);
            rc = 1;
        }
        if (renamed[0] != '\0') {
            rc |= expect_wav_header(label, renamed);
            char sidecar[DSD_TEST_PATH_MAX];
            char body[4096];
            if (target_id != 0U) {
                char want[256];
                DSD_SNPRINTF(want, sizeof want, "\"talkgroup_tag\": \"%s\"", tgt);
                if (make_rdio_sidecar_path(renamed, sidecar, sizeof sidecar) != 0
                    || read_file_prefix(sidecar, body, sizeof body) != 0) {
                    DSD_FPRINTF(stderr, "%s: no rdio sidecar\n", label);
                    rc = 1;
                } else {
                    rc |= expect_true(label, strstr(body, want) != NULL);
                    DSD_SNPRINTF(want, sizeof want, "\"short_name\": \"%s\"", sys);
                    rc |= expect_true(label, strstr(body, want) != NULL);
                }
                (void)remove(sidecar);
            }
        }
    }

    remove_dir_tree(dir);
    return rc;
}

static int
test_close_and_rename_wav_replaces_unsafe_identity_characters(void) {
    int rc = publish_unsafe_identity_case("D-STAR callsign with a suffix", "DSTAR", "CQCQCQ", "N0CALL/ID51", 0U,
                                          "_DSTAR_GROUP_TGT_CQCQCQ_SRC_N0CALL_ID51.wav");
    rc |= publish_unsafe_identity_case("M17 callsigns with '/' and '.'", "M17_CAN_7", "M17-M17 C", "AB1CD/P.2", 4021U,
                                       "_M17_CAN_7_GROUP_TGT_M17-M17_C_SRC_AB1CD_P_2.wav");
    /* The system component is sanitized the same way; the sidecar's short_name keeps the system as received. */
    rc |= publish_unsafe_identity_case("a system name with '/', ' ' and '.'", "SYS/A B.1", "100", "7", 100U,
                                       "_SYS_A_B_1_GROUP_TGT_100_SRC_7.wav");
    return rc;
}

/*
 * Issue #888 B9 and B14: how a digital recording names its two endpoints. When either endpoint has text, each one is
 * its text, else its number when it has one, else empty: a dPMR row with called-ID text and no source text is named by
 * that text, not TGT_0_SRC_0. A wholly numeric row keeps TGT_<n>_SRC_<n>, 0 included, and prints a 32-bit ID unsigned.
 */
typedef struct {
    const char* label;
    const char* tgt;
    const char* src;
    uint32_t target_id;
    uint32_t source_id;
    const char* want_tail;
} endpoint_name_case;

static int
endpoint_name_case_run(const endpoint_name_case* c) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_endpoints")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 0);
    rc |= expect_true(c->label, wav != NULL && write_wav_test_samples(wav));
    if (wav) {
        static Event_History_I history;
        DSD_MEMSET(&history, 0, sizeof history);
        Event_History* item = &history.Event_History_Items[0];
        item->event_time = (time_t)1700004000;
        item->gi = 0;
        item->target_id = c->target_id;
        item->source_id = c->source_id;
        DSD_SNPRINTF(item->sysid_string, sizeof item->sysid_string, "%s", "SYS");
        DSD_SNPRINTF(item->tgt_str, sizeof item->tgt_str, "%s", c->tgt);
        DSD_SNPRINTF(item->src_str, sizeof item->src_str, "%s", c->src);
        rc |= expect_true(c->label, close_and_rename_wav_file_ex(wav, NULL, path, dir, &history, 0, 0, NULL) == NULL);
        dir_files_ctx files;
        DSD_MEMSET(&files, 0, sizeof files);
        files.dir = dir;
        (void)dsd_dir_list(dir, collect_dir_file, &files);
        const int one = files.count == 1 && has_suffix(files.names[0], c->want_tail);
        if (!one) {
            DSD_FPRINTF(stderr, "%s: want one recording ending %s, have %d (%s)\n", c->label, c->want_tail, files.count,
                        files.count > 0 ? files.names[0] : "");
            rc = 1;
        }
    }
    remove_dir_tree(dir);
    return rc;
}

static int
test_close_and_rename_wav_names_each_endpoint(void) {
    static const endpoint_name_case cases[] = {
        {"dPMR called-ID text, no source", "1234567", "", 0U, 0U, "_SYS_GROUP_TGT_1234567_SRC_.wav"},
        {"target text, numeric source", "CQCQCQ", "", 0U, 4021U, "_SYS_GROUP_TGT_CQCQCQ_SRC_4021.wav"},
        {"source text, numeric target", "", "N0CALL", 100U, 0U, "_SYS_GROUP_TGT_100_SRC_N0CALL.wav"},
        {"text over a number", "ROOM", "N0CALL", 100U, 7U, "_SYS_GROUP_TGT_ROOM_SRC_N0CALL.wav"},
        {"text beside the top 32-bit ID", "ROOM", "", 0U, 4294967295U, "_SYS_GROUP_TGT_ROOM_SRC_4294967295.wav"},
        {"wholly numeric, zero", "", "", 0U, 0U, "_SYS_GROUP_TGT_0_SRC_0.wav"},
        {"wholly numeric, top 32-bit IDs", "", "", 4294967295U, 2147483648U,
         "_SYS_GROUP_TGT_4294967295_SRC_2147483648.wav"},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= endpoint_name_case_run(&cases[i]);
    }
    return rc;
}

static int
test_close_and_rename_wav_exports_rdio_sidecar(void) {
    int rc = close_and_rename_rdio_case("recording opened before the call starts at the call", (time_t)1700001900,
                                        (time_t)1700001990);
    rc |= close_and_rename_rdio_case("recording opened mid-call starts when it opened", (time_t)1700001995,
                                     (time_t)1700001995);
    return rc;
}

// Issue #773 D7: a row whose stream verdict is off keeps its recording but is not exported to rdio-scanner -- no
// DirWatch sidecar and no upload, which share the one export call -- on both close entry points: the event layer's
// rotation (close_and_rename_wav_file_ex()) and the closes before the row commits (close_and_publish_call_wav(): WAV
// stop, analog calls, EDACS, the last close), which read the slot's staged row.
static int
close_and_rename_stream_case(const char* label, uint8_t stream_export, int use_ex) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_wav_stream")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }

    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 8000, 0);
    rc |= expect_true(label, wav != NULL);
    if (wav) {
        rc |= expect_true(label, write_wav_test_samples(wav));

        static dsd_opts opts;
        static Event_History_I history;
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&history, 0, sizeof history);
        opts.rdio_mode = DSD_RDIO_MODE_DIRWATCH;
        opts.rdio_system_id = 48;

        Event_History* item = &history.Event_History_Items[0];
        item->event_start_time = (time_t)1700003990;
        item->event_time = (time_t)1700004000;
        item->gi = 0;
        item->source_id = 42U;
        item->target_id = 1201U;
        item->policy_target_id = 1201U;
        item->stream_blocked = stream_export ? 0U : 1U;
        DSD_SNPRINTF(item->sysid_string, sizeof item->sysid_string, "%s", "DMR_TEST");

        dsd_state* state = calloc(1, sizeof(*state));
        rc |= expect_true(label, state != NULL);
        if (state) {
            state->event_history_s = &history;
        }
        SNDFILE* closed = use_ex ? close_and_rename_wav_file_ex(wav, &opts, path, dir, &history, 0, 1, NULL)
                                 : close_and_publish_call_wav(wav, &opts, state, 0, path, dir, 0);
        free(state);
        rc |= expect_true(label, closed == NULL);
        rc |= expect_true(label, file_size_or_negative(path) < 0);

        char renamed[DSD_TEST_PATH_MAX];
        const int published = find_wav_rename_output_for_numeric_event(renamed, sizeof renamed, dir, item);
        char want[160];
        DSD_SNPRINTF(want, sizeof want, "%s: the recording is published", label);
        rc |= expect_true(want, published && file_size_or_negative(renamed) > 44);
        if (published) {
            char sidecar[DSD_TEST_PATH_MAX];
            if (make_rdio_sidecar_path(renamed, sidecar, sizeof sidecar) != 0) {
                rc = 1;
            } else {
                DSD_SNPRINTF(want, sizeof want, "%s: the rdio-scanner sidecar is %s", label,
                             stream_export ? "written" : "not written");
                rc |= expect_true(want, (file_size_or_negative(sidecar) >= 0) == (stream_export != 0U));
                (void)remove(sidecar);
            }
            (void)remove(renamed);
        }
    }

    (void)remove(path);
    (void)remove_dir(dir);
    return rc;
}

static int
test_close_and_rename_wav_stream_off_skips_export(void) {
    int rc = close_and_rename_stream_case("stream off, event rotation close", 0U, 1);
    rc |= close_and_rename_stream_case("stream off, toggle/shutdown/analog/EDACS close", 0U, 0);
    rc |= close_and_rename_stream_case("stream on, event rotation close", 1U, 1);
    rc |= close_and_rename_stream_case("stream on, toggle/shutdown/analog/EDACS close", 1U, 0);
    return rc;
}

// Issue #668: a conventional NFM recording is named by its mode, frequency and received tone, then its service:
// `<date>_<time>_<nnnnn>_NFM_<freq Hz | FREQ_UNKNOWN>[_CTCSS_<x.y> | _DCS_D<nnn><N|I>][_SVC_<service>].wav`.
typedef struct {
    const char* label;
    int64_t freq_hz;
    uint8_t kind;  /* DSD_RECEIVE_*; DSD_RECEIVE_NONE with known = 1 is a confirmed untoned call. */
    uint8_t known; /* receive_identity.known */
    uint16_t value;
    const char* service;
    const char* want_freq;
    const char* want_tone;
    const char* want_service;
    const char* mode; /* the row's mode word (sysid_string); NULL for NFM */
} nfm_name_case;

static int
nfm_name_case_run(const nfm_name_case* c) {
    int rc = 0;
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_nfm_name")) {
        DSD_FPRINTF(stderr, "dsd_test_mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    DSD_MEMSET(path, 0, sizeof path);
    SNDFILE* wav = open_wav_file(dir, path, sizeof path, 48000, 0);
    rc |= expect_true(c->label, wav != NULL && write_wav_test_samples(wav));
    if (wav) {
        static Event_History_I history;
        DSD_MEMSET(&history, 0, sizeof history);
        Event_History* item = &history.Event_History_Items[0];
        item->event_time = (time_t)1700000000;
        item->systype = DSD_SYNC_ANALOG;
        item->analog_mode = DSD_ANALOG_MODE_NFM; /* an empty mode word falls back to it (issue #667) */
        item->freq_hz = c->freq_hz;
        item->receive_identity.kind = c->kind;
        item->receive_identity.known = c->known;
        item->receive_identity.value = c->value;
        DSD_SNPRINTF(item->sysid_string, sizeof item->sysid_string, "%s", c->mode ? c->mode : "NFM");
        if (c->service) {
            DSD_SNPRINTF(item->service_label, sizeof item->service_label, "%s", c->service);
        }
        rc |= expect_true(c->label, close_and_rename_wav_file_ex(wav, NULL, path, dir, &history, 0, 0, NULL) == NULL);
        dir_count_ctx found;
        DSD_MEMSET(&found, 0, sizeof found);
        (void)dsd_dir_list(dir, count_dir_entry, &found);
        rc |= expect_true(c->label, found.count == 1);
        const char* want_mode = c->mode && c->mode[0] ? c->mode : "NFM";
        if (!dsd_test_analog_recording_name_is(found.last, want_mode, c->want_freq, c->want_tone, c->want_service)) {
            DSD_FPRINTF(stderr, "%s: unexpected name %s\n", c->label, found.last);
            rc = 1;
        }
    }
    remove_dir_tree(dir);
    return rc;
}

/* A mode word of 160 characters, which the name's system part holds: the analog part keeps it whole (issue #668). On
   Windows a path stays under MAX_PATH (260), which the runner's temp directory and a 160-character word pass, so the
   rename would fail there; the word is 80 characters, still well past the 48 the analog part once had. */
#if DSD_PLATFORM_WIN_NATIVE
static const char k_long_mode[] = "LONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODE";
#else
static const char k_long_mode[] = "LONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODE"
                                  "LONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODELONGMODE";
#endif

static int
test_close_and_rename_wav_names_an_nfm_recording(void) {
    const nfm_name_case cases[] = {
        {
            "frequency, CTCSS and service",
            154430000,
            DSD_RECEIVE_CTCSS,
            1,
            1000,
            "Fire North",
            "154430000",
            "CTCSS_100.0",
            "Fire_North",
            NULL,
        },
        {
            "CTCSS keeps its decimal",
            462562500,
            DSD_RECEIVE_CTCSS,
            1,
            1413,
            NULL,
            "462562500",
            "CTCSS_141.3",
            NULL,
            NULL,
        },
        {"DCS normal", 154430000, DSD_RECEIVE_DCS, 1, 047 * 2, NULL, "154430000", "DCS_D047N", NULL, NULL},
        {"DCS inverted", 154430000, DSD_RECEIVE_DCS, 1, 023 * 2 + 1, NULL, "154430000", "DCS_D023I", NULL, NULL},
        {"known no tone", 154430000, DSD_RECEIVE_NONE, 1, 0, NULL, "154430000", NULL, NULL, NULL},
        {"tone not known", 154430000, DSD_RECEIVE_CTCSS, 0, 1000, NULL, "154430000", NULL, NULL, NULL},
        {"no frequency", 0, DSD_RECEIVE_CTCSS, 1, 1000, "Traveler", NULL, "CTCSS_100.0", "Traveler", NULL},
        {"no frequency, no tone", 0, DSD_RECEIVE_NONE, 0, 0, NULL, NULL, NULL, NULL, NULL},
        {"an empty mode word is the row's mode", 154430000, DSD_RECEIVE_NONE, 0, 0, NULL, "154430000", NULL, NULL, ""},
        {"a mode word of its own", 118100000, DSD_RECEIVE_NONE, 0, 0, NULL, "118100000", NULL, NULL, "AM"},
        {
            "a long mode word kept whole",
            154430000,
            DSD_RECEIVE_CTCSS,
            1,
            1000,
            NULL,
            "154430000",
            "CTCSS_100.0",
            NULL,
            k_long_mode,
        },
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        rc |= nfm_name_case_run(&cases[i]);
    }
    // The teardown close has no row: it is named from the parts the call kept, or ANALOG_FREQ_UNKNOWN with none.
    static const dsd_analog_wav_name k_kept = {
        154437500, {1413, DSD_RECEIVE_CTCSS, 1, 0, 0}, "Traveler /West?", DSD_ANALOG_MODE_NFM};
    const dsd_analog_wav_name* const names[] = {NULL, &k_kept};
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_nfm_name")) {
        return 1;
    }
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char path[DSD_TEST_PATH_MAX];
        DSD_MEMSET(path, 0, sizeof path);
        SNDFILE* wav = open_wav_file(dir, path, sizeof path, 48000, 0);
        rc |= expect_true("teardown", wav != NULL && write_wav_test_samples(wav));
        if (!wav) {
            continue;
        }
        rc |= expect_true("teardown", close_and_rename_analog_wav_file(wav, path, dir, names[i]) == NULL);
        dir_count_ctx found;
        DSD_MEMSET(&found, 0, sizeof found);
        (void)dsd_dir_list(dir, count_dir_entry, &found);
        const int named =
            names[i] ? dsd_test_nfm_recording_name_is(found.last, "154437500", "CTCSS_141.3", "Traveler__West_")
                     : dsd_test_analog_recording_name_is(found.last, "ANALOG", NULL, NULL, NULL);
        rc |= expect_true(names[i] ? "teardown names the kept parts" : "teardown names ANALOG_FREQ_UNKNOWN",
                          found.count == 1 && named);
        char done[DSD_TEST_PATH_MAX * 2];
        if (found.count == 1 && dsd_test_path_join(done, sizeof done, dir, found.last) == 0) {
            (void)remove(done);
        }
    }
    remove_dir_tree(dir);
    return rc;
}

// Baofeng DM-32 captures from tylerwatt12/known-key-mbe-samples, revision
// 2e15b86e305b7a3c71d52873518e2908747f6e09. Expected AMBE bits independently
// checked with OpenSSL-backed AES/OFB and an RFC 6229-checked RC4 reference.
static const char dmr_aes128_capture[][19] = {
    "67282ED2DE24B6ADF5", "E63B68A8256257D9FF", "2A10FDEAAE02A6F5F2", "EEAC6AF93E74715054", "4E25455B03288D2BC6",
    "FD0E031C4F91AA0D54", "E2B8C59F9C7CDC481A", "A9A128BA109CB802EA", "0854F0218F90E7DDC5", "95EE50B6FD6A8A28CC",
    "151C7C77FC2C194CA2", "2DD813AD248AB7A3B2", "DB5E4E3C706AB0FCFC", "E6E88A8DA3B4F1DF95", "E4978DD01A68808530",
    "5CE3185C5B63DC1F06", "B25E4C67FE32AE2398", "AFBC1307A022CBD958", "598F77265446FDE5AB", "D4C7D9F7FAA268298C",
    "79147ED9DBA532751A", "137AE51A7FAA8C0309", "62325649F9DB6D0AFC", "6CA9FF606927809373", "E5EC46EA7B2A07AB1E",
    "DD199288FB2F4D6177", "ED6971CA7069161497", "CEC9EC8B7106F7187C", "FA47C6EBFF75B2892E", "1206C57D5395E60EC1",
    "71C26BC6B446E52FAB", "09628FE7FB6DE843BD", "439C6365FF2D2BDB29", "7621D886390BE1F388", "7E2B61BDF800F8E1E3",
    "843DF668456D309A94", "AAD4F6D67093A12D30", "49387969E3FE39DE4B", "43BCB888EC466A071E", "978F4C7E153592F35B",
};

static const char dmr_aes256_capture[][19] = {
    "978497BE91C3112AF3", "751981A381ECFA91A5", "ACBDA449FD0AEE79E3", "003DE8D7681FAD7C0D", "C1DB62EAF8E674E290",
    "DAAC06D3CA7F9789FA", "C80E054A8493E2C62E", "D8D4EB84F13667157E", "DA225992D2933978CC", "EDB245AA13F7B04A82",
    "002713273747005632", "8A114DFB40B4E7BA7E", "D9C915BCBC3313154B", "21ABC85FF93CA3C079", "B939503297C6F17A24",
    "D9CA5689F2E9C4DA71", "372F4659F8FA01E51C", "C82EFB1FD7974B7752", "E9DAF61ACFCB0A05D3", "9FDDDC39FA86BD3327",
    "6AFD22D1C1132F3C9F", "C744C4DDAF1B4E3E95",
};

static const char dmr_arc4_capture[][19] = {
    "542736E0D4F0548357", "275B21BDD1608A9BFB", "BF1B30FD161795772D", "463A5B0984D5AA49B7", "8C927784D5A40DFA75",
    "88E6419929FEF1D9DC", "D113059D16A11466B8", "D5DC079A0484A27742", "2B69FE8E947D8B9D2D", "42FD131D5A07057E07",
    "64A28364FCFA6DBBDC", "74E5C37B433C58ED23", "429DB9FDFB010A627E", "84FB372BF8629C2F2D", "5184E1CB3183167254",
    "A72307D35CC1855B27", "D21DF08AF8007CD964", "BEB17DCDA7607460FC", "DFE2B135BEAA505159", "808BD61CFA059EE7B5",
    "C131FC61728C069AEC", "B273815A2711EC43A9", "891D325727C63830AB", "85EF4296E959EE0FE9", "09095BFF30D45477D6",
    "B06A21C6FC8FC19AF7", "0FF29FB4DFCF7FFE1F", "0C743687174D931747", "49E531DA41DFEB6B45", "6DF906A6C189696753",
    "9CA46D9E2BED68B77E", "A5D0BCAAA308BD49EC", "5079D0168EA801829B", "33CBFA0400BE38FB28", "191078C0E10EE6360A",
    "A946685C02A19B3B80", "8A31C9A73B9DE058B6", "2AAB8886FEB03F7B98", "C9B9536F7A6480AA39", "DB91186FD0C2FD9C67",
};

static int
test_sdrtrunk_dmr_capture_and_late_entry(void) {
    static const struct {
        const char (*frames)[19];
        size_t first;
        unsigned alg;
        unsigned kid;
        uint32_t mi;
        unsigned long long key[4];
        unsigned char plaintext[4][7];
    } cases[] = {{dmr_aes128_capture,
                  36,
                  0x24,
                  0x0002,
                  0xAA6A4E7FU,
                  {0x0000000000000000ULL, 0xBCDEFA1234567890ULL, 0x0000000000000000ULL, 0x0000000000000000ULL},
                  {{0xE8, 0x12, 0x6E, 0x67, 0x87, 0x2A, 0x00},
                   {0xE8, 0x10, 0xDF, 0x89, 0xE7, 0x77, 0x01},
                   {0xF8, 0x28, 0xF0, 0x51, 0x8C, 0xCA, 0x00},
                   {0xF8, 0x2B, 0x06, 0x5E, 0x04, 0x7D, 0x00}}},
                 {dmr_aes256_capture,
                  18,
                  0x25,
                  0x0001,
                  0x090A47B6U,
                  {0x0000000000000000ULL, 0x0000000000000000ULL, 0x0000000000000000ULL, 0xABCDEF1234567890ULL},
                  {{0xF8, 0x1D, 0xF9, 0x9D, 0xAC, 0xA7, 0x01},
                   {0xF8, 0x1D, 0xF3, 0xC1, 0xAC, 0x0D, 0x01},
                   {0xF8, 0x1D, 0xF3, 0xC1, 0xAC, 0x28, 0x01},
                   {0xF8, 0x16, 0x73, 0xC1, 0xA4, 0x3D, 0x00}}},
                 {dmr_arc4_capture,
                  36,
                  0x21,
                  0x0003,
                  0xEA7E9D12U,
                  {0x000000CDEFAB1234ULL, 0, 0, 0},
                  {{0xF8, 0x1B, 0x10, 0x90, 0xEC, 0xB0, 0x00},
                   {0xF8, 0x1D, 0x20, 0x90, 0xED, 0xA3, 0x01},
                   {0xF8, 0x1D, 0x20, 0x90, 0xEC, 0xB6, 0x01},
                   {0xF8, 0x17, 0x30, 0x90, 0xEC, 0xB6, 0x00}}}};

    static const unsigned offsets[4] = {0, 0x101, 0x201, 0x301};
    int rc = 0;
    InitAllFecFunction();
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        for (int legacy = 0; legacy < 2; legacy++) {
            dsd_state* state = calloc(1, sizeof(*state));
            if (!state) {
                return 1;
            }
            state->keyloader = legacy ? 0 : 1;
            // Explicit metadata must override a conflicting forced fallback.
            state->M = legacy ? (int)cases[c].alg : (cases[c].alg == 0x24 ? 0x25 : 0x24);
            state->K1 = cases[c].key[0];
            state->K2 = cases[c].key[1];
            state->K3 = cases[c].key[2];
            state->K4 = cases[c].key[3];
            state->R = cases[c].key[0];
            for (unsigned k = 0; k < 4U; k++) {
                state->rkey_array[cases[c].kid + offsets[k]] = cases[c].key[k];
                state->rkey_array_loaded[cases[c].kid + offsets[k]] = 1;
            }
            char json[4096];
            size_t off =
                (size_t)DSD_SNPRINTF(json, sizeof(json), "{\"protocol\":\"DMR\",\"version\":2,\"encrypted\":true,");
            if (!legacy) {
                // Metadata order differs from the producer: MI can precede ALG/KID.
                off += (size_t)DSD_SNPRINTF(
                    json + off, sizeof(json) - off,
                    "\"encryption_mi\":\"%08X\",\"encryption_algorithm\":%u,\"encryption_key_id\":%u,", cases[c].mi,
                    cases[c].alg, cases[c].kid);
            }
            off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "\"frames\":[");
            const size_t start = legacy ? 0U : cases[c].first;
            for (size_t i = start; i < cases[c].first + 4U; i++) {
                off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "%s{\"hex\":\"%s\"}", i == start ? "" : ",",
                                            cases[c].frames[i]);
            }
            (void)DSD_SNPRINTF(json + off, sizeof(json) - off, "]}");
            unsigned char records[4U * 8U];
            size_t size = 0;
            rc |= capture_sdrtrunk_replay_records("DMR capture", json, state, records, sizeof(records), &size);
            rc |= expect_true("DMR suppresses pre-context frames", size == sizeof(records));
            for (size_t i = 0; i < 4U && size == sizeof(records); i++) {
                rc |= expect_true(
                    "DMR capture plaintext",
                    ambe_capture_payload_is(records + i * 8U + 1U, cases[c].plaintext[i], DSD_MBE_AMB_TAIL_MARKED));
            }
            if (!legacy && cases[c].alg != 0x21) {
                // An algorithm arriving after many context-less frames must not index
                // past the LE fragment matrix and corrupt keys for later valid audio.
                state->M = 0;
                off = (size_t)DSD_SNPRINTF(json, sizeof(json),
                                           "{\"protocol\":\"DMR\",\"version\":2,\"encrypted\":true,\"frames\":[");
                for (unsigned i = 0; i < 45U; i++) {
                    off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "{\"hex\":\"000000000000000000\"},");
                }
                off += (size_t)DSD_SNPRINTF(
                    json + off, sizeof(json) - off,
                    "{\"encryption_algorithm\":%u,\"encryption_key_id\":%u,\"hex\":\"FFFFFFFFFFFFFFFFFF\"},",
                    cases[c].alg, cases[c].kid);
                for (unsigned i = 0; i < 3U; i++) {
                    off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "{\"hex\":\"FFFFFFFFFFFFFFFFFF\"},");
                }
                off +=
                    (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, "{\"encryption_mi\":\"%08X\",\"hex\":\"%s\"}",
                                         cases[c].mi, cases[c].frames[cases[c].first]);
                for (size_t i = 1; i < 4U; i++) {
                    off += (size_t)DSD_SNPRINTF(json + off, sizeof(json) - off, ",{\"hex\":\"%s\"}",
                                                cases[c].frames[cases[c].first + i]);
                }
                (void)DSD_SNPRINTF(json + off, sizeof(json) - off, "]}");
                rc |= capture_sdrtrunk_replay_records("late AES context", json, state, records, sizeof(records), &size);
                rc |= expect_true("late AES context remains muted until IV", size == sizeof(records));
                for (size_t i = 0; i < 4U && size == sizeof(records); i++) {
                    rc |= expect_true(
                        "late AES context preserves subsequent plaintext",
                        ambe_capture_payload_is(records + i * 8U + 1U, cases[c].plaintext[i], DSD_MBE_AMB_TAIL_MARKED));
                }
            }
            dsd_state_ext_free_all(state);
            free(state);
        }
    }
    return rc;
}

/* The late-entry MI fragment each frame of an 18-frame DMR superframe carries for MI @p mi, as
   dsd_dmr_late_entry_decode() reads them: Golay word t holds MI bits 12t..12t+11 (word 2's last four the CRC), its data
   in frames t, t+3 and t+6 and its parity in frames 9+t, 12+t and 15+t, four bits a frame. */
static void
dmr_late_entry_nibbles(uint32_t mi, uint8_t nibbles[18]) {
    uint8_t bits[36];
    for (unsigned i = 0; i < 32U; i++) {
        bits[i] = (uint8_t)((mi >> (31U - i)) & 1U);
    }
    const uint8_t crc = dsd_dmr_crc4(bits, 32U);
    for (unsigned i = 0; i < 4U; i++) {
        bits[32U + i] = (uint8_t)((crc >> (3U - i)) & 1U);
    }
    for (unsigned t = 0; t < 3U; t++) {
        unsigned char msg[12];
        unsigned char word[24];
        for (unsigned b = 0; b < 12U; b++) {
            msg[b] = bits[t * 12U + b];
        }
        Golay_24_12_encode(msg, word);
        for (unsigned row = 0; row < 3U; row++) {
            uint8_t data = 0;
            uint8_t parity = 0;
            for (unsigned k = 0; k < 4U; k++) {
                data = (uint8_t)((data << 1U) | word[row * 4U + k]);
                parity = (uint8_t)((parity << 1U) | word[12U + row * 4U + k]);
            }
            nibbles[t + 3U * row] = data;
            nibbles[9U + t + 3U * row] = parity;
        }
    }
}

/* An AMBE frame's 18 hex digits, as SDRTrunk writes them, whose C3 word starts with @p nibble (its late-entry MI
   fragment) and is otherwise all zero. */
static void
dmr_fragment_frame_hex(uint8_t nibble, char hex[19]) {
    static const char k_digits[] = "0123456789ABCDEF";
    char frame[4][24];
    DSD_MEMSET(frame, 0, sizeof frame);
    for (unsigned k = 0; k < 4U; k++) {
        frame[3][k] = (char)((nibble >> (3U - k)) & 1U);
    }
    uint8_t dibits[DSD_AMBE_2450_DIBITS];
    for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        dibits[i] = (uint8_t)((frame[map->high_row][map->high_col] << 1) | frame[map->low_row][map->low_col]);
    }
    for (size_t j = 0; j < 18U; j++) {
        hex[j] = k_digits[(dibits[2U * j] << 2) | dibits[2U * j + 1U]];
    }
    hex[18] = '\0';
}

/* The payload MI after a played DMR superframe of @p head's call (members up to "frames":[) whose 18 frames carry
   @p nibbles as their late-entry fragments, Golay word 0's six frames lost (malformed) when @p lost; -M @p forced_alg
   (0: none). 0 with the MI in *@p mi. */
static int
late_entry_mi_after(const char* head, int forced_alg, const uint8_t nibbles[18], int lost, unsigned long long* mi) {
    char json[2048];
    size_t off = (size_t)DSD_SNPRINTF(json, sizeof json, "%s", head);
    for (unsigned k = 0; k < 18U && off < sizeof json; k++) {
        char hex[19];
        dmr_fragment_frame_hex(nibbles[k], hex);
        off += (size_t)DSD_SNPRINTF(json + off, sizeof json - off, "%s{\"hex\":\"%s\"}", k ? "," : "",
                                    lost && k % 3U == 0U ? "ZZZZZZZZZZZZZZZZZZ" : hex);
    }
    if (off < sizeof json) {
        (void)DSD_SNPRINTF(json + off, sizeof json - off, "]}");
    }
    dsd_state* state = (dsd_state*)calloc(1, sizeof(*state));
    if (state == NULL) {
        return 1;
    }
    state->M = forced_alg;
    unsigned char records[18U * 8U];
    size_t size = 0;
    const int rc = capture_sdrtrunk_replay_records("late-entry MI", json, state, records, sizeof records, &size);
    *mi = state->payload_mi;
    dsd_state_ext_free_all(state);
    free(state);
    return rc;
}

/* Issue #888: a DMR late-entry MI is assembled only from fragments that were received, as the live decoder's
   dmr_late_entry_mi() requires all six bursts: in an AES call (the export's metadata) and in a call played with a
   forced RC4 algorithm (-M 0x21, no metadata), whose MI comes from the late entry alone. An MI whose first Golay word
   is all zero is carried by a superframe; with the six frames of that word lost (malformed), the fragments that
   remain, the missing ones read as zero, would decode to the same MI with a matching CRC. That incomplete MI is not
   installed for the next superframe; the whole superframe's is. Before, a lost frame's fragment was stored as zero,
   received evidence. */
static int
test_sdrtrunk_json_dmr_aes_incomplete_late_entry_mi(void) {
    static const uint32_t k_mi = 0x0004D2A7U; /* MI bits 0..11 zero: Golay word 0 is the all-zero codeword */

    static const struct {
        const char* label;
        const char* head;
        int forced_alg;
    } k_cases[] = {
        {"AES",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\","
         "\"encrypted\":true,\"encryption_algorithm\":36,\"encryption_key_id\":5,\"encryption_mi\":\"12345678\","
         "\"frames\":[",
         0},
        {"forced RC4",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"5678\",\"to\":\"1234\","
         "\"encrypted\":true,\"frames\":[",
         0x21},
    };

    uint8_t nibbles[18];
    dmr_late_entry_nibbles(k_mi, nibbles);
    uint64_t fragments[8][3];
    DSD_MEMSET(fragments, 0, sizeof fragments);
    for (unsigned k = 0; k < 18U; k++) {
        fragments[k / 3U + 1U][k % 3U] = nibbles[k];
    }
    dsd_dmr_late_entry_result decoded = {0};
    int rc = expect_true("incomplete late-entry MI: the superframe carries the MI",
                         dsd_dmr_late_entry_decode(&fragments[0][0], &decoded) && decoded.crc_ok && decoded.mi == k_mi);
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        char tag[160];
        for (int lost = 0; lost < 2; lost++) {
            unsigned long long mi = 0;
            DSD_SNPRINTF(tag, sizeof tag, "incomplete late-entry MI, %s: played", k_cases[c].label);
            rc |= expect_int(tag, late_entry_mi_after(k_cases[c].head, k_cases[c].forced_alg, nibbles, lost, &mi), 0);
            if (lost) {
                DSD_SNPRINTF(tag, sizeof tag, "incomplete late-entry MI, %s: six fragments lost, the MI is not taken",
                             k_cases[c].label);
                rc |= expect_true(tag, mi != (unsigned long long)k_mi);
            } else {
                DSD_SNPRINTF(tag, sizeof tag, "incomplete late-entry MI, %s: the whole superframe's MI is taken",
                             k_cases[c].label);
                rc |= expect_u64(tag, mi, k_mi);
            }
        }
    }
    return rc;
}

/* ---------------------------------------------------------------------------------------------------------------
 * What MBE file playback and SDRTrunk JSON playback tell the voice chain about each frame (dsd_voice_frame_info).
 * ------------------------------------------------------------------------------------------------------------- */

#define FILE_INFO_SEEN_MAX 8

static dsd_voice_frame_info g_file_info_seen[FILE_INFO_SEEN_MAX];
static int g_file_info_count;
static int g_file_info_bad_calls; /* runs on slot 1, or without an info */

static void
file_info_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    (void)ctx;
    (void)frame;
    if (slot != 0 || !info) {
        g_file_info_bad_calls++;
        return;
    }
    if (g_file_info_count < FILE_INFO_SEEN_MAX) {
        g_file_info_seen[g_file_info_count] = *info;
    }
    g_file_info_count++;
}

static void
file_info_reset(void) {
    DSD_MEMSET(g_file_info_seen, 0, sizeof g_file_info_seen);
    g_file_info_count = 0;
    g_file_info_bad_calls = 0;
}

/* Frame @p i of the run told the chain exactly this. */
static int
expect_file_info(const char* tag, int i, int media, int decodable) {
    const dsd_voice_frame_info* seen = &g_file_info_seen[i];
    if (i >= g_file_info_count || g_file_info_bad_calls != 0 || seen->media != media || seen->decodable != decodable
        || seen->admitted != 1U || seen->talkspurt != 0U) {
        DSD_FPRINTF(stderr,
                    "%s: frame %d of %d (%d bad runs): media %u decodable %u admitted %u talkspurt %u; want media %d "
                    "decodable %d admitted 1\n",
                    tag, i, g_file_info_count, g_file_info_bad_calls, (unsigned)seen->media, (unsigned)seen->decodable,
                    (unsigned)seen->admitted, (unsigned)seen->talkspurt, media, decodable);
        return 1;
    }
    return 0;
}

/* AMBE 3600x2450 parameters: a voiced frame (pitch index 40), AMBE silence (b0 124) and a tone frame (tone ID 18). */
static void
file_info_ambe_d(int kind, char ambe_d[49]) {
    DSD_MEMSET(ambe_d, 0, 49);
    int b0 = kind == 1 ? 124 : 40;
    if (kind == 2) {
        for (int i = 0; i < 6; i++) {
            ambe_d[i] = 1; /* the tone identifier (TIA-102.BABA-1 7) */
        }
        for (int i = 0; i < 8; i++) {
            ambe_d[12 + i] = (char)((18 >> (7 - i)) & 1); /* tone ID 18 in U1[0..7] */
        }
        return;
    }
    ambe_d[0] = (char)((b0 >> 6) & 1);
    ambe_d[1] = (char)((b0 >> 5) & 1);
    ambe_d[2] = (char)((b0 >> 4) & 1);
    ambe_d[3] = (char)((b0 >> 3) & 1);
    ambe_d[37] = (char)((b0 >> 2) & 1);
    ambe_d[38] = (char)((b0 >> 1) & 1);
    ambe_d[39] = (char)((b0 >> 0) & 1);
    ambe_d[8] = 1;
    ambe_d[10] = 1;
}

/* One .amb/.dmb record of @p ambe_d behind error byte @p err (readAmbe2450Data()'s layout). */
static int
write_ambe_record(FILE* f, const char ambe_d[49], unsigned char err) {
    unsigned char record[8] = {err, 0, 0, 0, 0, 0, 0, (unsigned char)(ambe_d[48] & 1)};
    for (int i = 0; i < 48; i++) {
        record[1 + (i / 8)] |= (unsigned char)((ambe_d[i] & 1) << (7 - (i % 8)));
    }
    return fwrite(record, 1, sizeof record, f) == sizeof record ? 0 : 1;
}

/* Play @p path with -r, the chain observed. */
static void
file_info_play(const char* path) {
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur, prev, prev_enhanced;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.audio_gain = 1.0f;
    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    state.cur_mp = &cur;
    state.prev_mp = &prev;
    state.prev_mp_enhanced = &prev_enhanced;
    state.optind = 1;
    char path_arg[DSD_TEST_PATH_MAX];
    DSD_SNPRINTF(path_arg, sizeof path_arg, "%s", path);
    char* argv[] = {"dsd-neo", path_arg};
    file_info_reset();
    dsd_voice_chain_set_observer_for_test(file_info_observe, NULL);
    playMbeFiles(&opts, &state, 2, argv);
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(&state);
}

/* -r playback: every frame is decodable and admitted, its media what its decode made. An .amb file of a voiced frame,
   a tone, AMBE silence and a voiced frame whose recorded C0 count (4) is past correction, so it repeats; a .dmb
   (D-STAR) frame and an .imb (IMBE) frame decode as speech. */
static int
test_play_mbe_files_tell_the_chain_each_frame(void) {
    int rc = 0;
    char path[DSD_TEST_PATH_MAX];
    char ambe_d[49];

    static const struct {
        int kind;
        unsigned char err;
        int media;
    } amb[] = {
        {0, 0U, DSD_VOICE_MEDIA_SPEECH},
        {2, 0U, DSD_VOICE_MEDIA_TONE},
        {1, 0U, DSD_VOICE_MEDIA_CONCEALED},
        {0, (unsigned char)(DSD_MBE_AMB_ERR_FLAG | (4U << DSD_MBE_AMB_ERR_C0_SHIFT) | 4U), DSD_VOICE_MEDIA_CONCEALED},
    };

    const size_t n_amb = sizeof amb / sizeof amb[0];
    for (int type = 0; type < 3; type++) {
        static const char* const cookies[] = {".amb", ".dmb", ".imb"};
        int fd = dsd_test_mkstemp(path, sizeof path, "voice_info_play");
        FILE* f = fd >= 0 ? dsd_test_fdopen(fd, "wb") : NULL;
        if (!f) {
            DSD_FPRINTF(stderr, "voice info playback file: %s\n", strerror(errno));
            if (fd >= 0) {
                dsd_close(fd);
                (void)remove(path);
            }
            return 1;
        }
        int wrc = fwrite(cookies[type], 1, 4, f) == 4 ? 0 : 1;
        if (type == 0) {
            for (size_t i = 0; i < n_amb; i++) {
                file_info_ambe_d(amb[i].kind, ambe_d);
                wrc |= write_ambe_record(f, ambe_d, amb[i].err);
            }
        } else if (type == 1) {
            DSD_MEMSET(ambe_d, 0, sizeof ambe_d);
            ambe_d[2] = 1; /* a voiced AMBE 2400 pitch */
            ambe_d[9] = 1;
            wrc |= write_ambe_record(f, ambe_d, 0U);
        } else {
            unsigned char record[12] = {0x00, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xA0, 0xB0};
            wrc |= fwrite(record, 1, sizeof record, f) == sizeof record ? 0 : 1;
        }
        wrc |= fclose(f) != 0;
        rc |= expect_int("voice info playback file written", wrc, 0);
        file_info_play(path);
        (void)remove(path);
        if (type == 0) {
            rc |= expect_int("voice info amb frames", g_file_info_count, (int)n_amb);
            for (size_t i = 0; i < n_amb; i++) {
                char tag[64];
                DSD_SNPRINTF(tag, sizeof tag, "voice info amb frame %zu", i);
                rc |= expect_file_info(tag, (int)i, amb[i].media, 1);
            }
        } else {
            rc |= expect_int(type == 1 ? "voice info dmb frames" : "voice info imb frames", g_file_info_count, 1);
            rc |= expect_file_info(type == 1 ? "voice info dmb frame" : "voice info imb frame", 0,
                                   DSD_VOICE_MEDIA_SPEECH, 1);
        }
    }
    return rc;
}

/* Each -r file is a reception of its own (issue #518): its first frame plays at the start gain, whatever the speech
   AGC learned before it. The slot first learns quiet speech, which lifts its gain; a three-frame .amb (too short for
   the AGC to commit anything) then finds it back at the start, nothing learned. */
static int
test_play_mbe_files_start_each_file_at_the_start_gain(void) {
    enum { TEACH = 3 * 8000 };

    static float speech[TEACH];
    static dsd_opts opts;
    static dsd_state state;
    static mbe_parms cur, prev, prev_enhanced;
    dsd_test_speech_params sp;
    dsd_test_speech_defaults(&sp, 31U);
    sp.level_dbfs = -45.0;
    int rc = expect_int("file start: speech material", dsd_test_synth_speech(speech, TEACH, 8000, &sp), 0);
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    mbe_initMbeParms(&cur, &prev, &prev_enhanced);
    state.cur_mp = &cur;
    state.prev_mp = &prev;
    state.prev_mp_enhanced = &prev_enhanced;
    const dsd_voice_frame_info learn = {(uint8_t)DSD_VOICE_MEDIA_SPEECH, 1U, 1U, 0U};
    for (int off = 0; off + 160 <= TEACH; off += 160) {
        DSD_MEMCPY(state.audio_out_temp_buf, speech + off, 160 * sizeof(float));
        dsd_voice_chain_run(&opts, &state, 0, state.audio_out_temp_buf, &learn);
    }
    const dsd_speech_agc* agc = dsd_voice_level_agc(&state, 0);
    rc |= expect_int("file start: the speech taught the slot",
                     agc != NULL && agc->learned.commits > 0 && dsd_speech_agc_gain_db(agc) > 6.0f, 1);

    char path[DSD_TEST_PATH_MAX];
    char ambe_d[49];
    int fd = dsd_test_mkstemp(path, sizeof path, "voice_level_file_start");
    FILE* f = fd >= 0 ? dsd_test_fdopen(fd, "wb") : NULL;
    if (!f) {
        if (fd >= 0) {
            dsd_close(fd);
            (void)remove(path);
        }
        dsd_state_ext_free_all(&state);
        return 1;
    }
    int wrc = fwrite(".amb", 1, 4, f) == 4 ? 0 : 1;
    file_info_ambe_d(0, ambe_d);
    for (int i = 0; i < 3; i++) {
        wrc |= write_ambe_record(f, ambe_d, 0U);
    }
    wrc |= fclose(f) != 0;
    rc |= expect_int("file start: file written", wrc, 0);
    state.optind = 1;
    char* argv[] = {"dsd-neo", path};
    playMbeFiles(&opts, &state, 2, argv);
    (void)remove(path);
    agc = dsd_voice_level_agc(&state, 0);
    rc |= expect_int("file start: the file opened a new reception at the opening gain, nothing learned",
                     agc != NULL && agc->learned.commits == 0 && agc->frames == ((uint64_t)TEACH / 160U) + 3U
                         && fabsf(dsd_speech_agc_gain_db(agc) - DSD_VOICE_LEVEL_OPEN_GAIN_DB) < 1e-4f
                         && fabsf(state.aout_gain - DSD_VOICE_LEVEL_OPEN_GAIN_DB) < 1e-4f,
                     1);
    dsd_state_ext_free_all(&state);
    return rc;
}

/* SDRTrunk JSON frame @p ambe_fr as the export's hex: its 36 dibits in transmit order, two per hex digit. */
static void
sdrtrunk_hex_of(const char ambe_fr[4][24], char hex[19]) {
    static const char digits[] = "0123456789ABCDEF";
    unsigned nibble = 0U;
    for (size_t i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        const unsigned dibit = ((unsigned)(ambe_fr[map->high_row][map->high_col] & 1) << 1U)
                               | (unsigned)(ambe_fr[map->low_row][map->low_col] & 1);
        nibble = (nibble << 2U) | dibit;
        if (i % 2U == 1U) {
            hex[i / 2U] = digits[nibble & 0xFU];
            nibble = 0U;
        }
    }
    hex[18] = '\0';
}

/* SDRTrunk JSON playback: a clear export's frames are decodable, an encrypted one's with no key are not (they still run
   the chain, withheld after it); each frame's media is what its decode made: speech, AMBE silence, and a frame whose
   four C0 errors make it repeat. */
static int
test_sdrtrunk_json_tells_the_chain_each_frame(void) {
    int rc = 0;
    char ambe_d[49];
    char ambe_fr[4][24];
    char speech_hex[19];
    char silence_hex[19];
    char repeat_hex[19];
    file_info_ambe_d(0, ambe_d);
    DSD_MEMSET(ambe_fr, 0, sizeof ambe_fr);
    (void)mbe_encodeAmbe3600x2450Frame(ambe_d, ambe_fr);
    sdrtrunk_hex_of((const char (*)[24])ambe_fr, speech_hex);
    for (size_t bit = 0; bit < 4U; bit++) {
        ambe_fr[0][bit * 5U] ^= 1;
    }
    sdrtrunk_hex_of((const char (*)[24])ambe_fr, repeat_hex);
    file_info_ambe_d(1, ambe_d);
    DSD_MEMSET(ambe_fr, 0, sizeof ambe_fr);
    (void)mbe_encodeAmbe3600x2450Frame(ambe_d, ambe_fr);
    sdrtrunk_hex_of((const char (*)[24])ambe_fr, silence_hex);

    for (int encrypted = 0; encrypted <= 1; encrypted++) {
        static dsd_opts opts;
        static dsd_state state;
        static Event_History_I history[2];
        static mbe_parms cur, prev, prev_enhanced;
        char json[512];
        DSD_SNPRINTF(json, sizeof json,
                     "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"encrypted\":\"%s\",%s"
                     "\"frames\":[{\"hex\":\"%s\"},{\"hex\":\"%s\"},{\"hex\":\"%s\"}]}",
                     encrypted ? "true" : "false",
                     encrypted ? "\"encryption_algorithm\":\"36\",\"encryption_key_id\":\"9\"," : "", speech_hex,
                     silence_hex, repeat_hex);
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        DSD_MEMSET(history, 0, sizeof history);
        opts.playfiles = 1;
        opts.audio_gain = 1.0f;
        state.event_history_s = history;
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        state.cur_mp = &cur;
        state.prev_mp = &prev;
        state.prev_mp_enhanced = &prev_enhanced;
        file_info_reset();
        dsd_voice_chain_set_observer_for_test(file_info_observe, NULL);
        rc |= run_sdrtrunk_json(json, &opts, &state);
        dsd_voice_chain_set_observer_for_test(NULL, NULL);
        rc |= expect_int(encrypted ? "voice info json encrypted frames" : "voice info json clear frames",
                         g_file_info_count, 3);
        rc |= expect_file_info(encrypted ? "voice info json encrypted speech" : "voice info json clear speech", 0,
                               DSD_VOICE_MEDIA_SPEECH, !encrypted);
        rc |= expect_file_info(encrypted ? "voice info json encrypted silence" : "voice info json clear silence", 1,
                               DSD_VOICE_MEDIA_CONCEALED, !encrypted);
        rc |= expect_file_info(encrypted ? "voice info json encrypted repeat" : "voice info json clear repeat", 2,
                               DSD_VOICE_MEDIA_CONCEALED, !encrypted);
        rc |= expect_true("voice info json repeat is the decode's", strchr(state.err_str, 'R') != NULL);
        dsd_state_ext_free_all(&state);
    }
    return rc;
}

/* ---------------------------------------------------------------------------------------------------------------
 * The outcome of a played file (issue #1037 part 2): a file is opened, staged and only then committed; one that does
 * not commit changes nothing.
 * ------------------------------------------------------------------------------------------------------------- */

/* The log tap main() installs: Stop raised when a logged line holds g_tap_stop_on (NULL: never). */
static const char* g_tap_stop_on;
static int g_tap_stops;

static void
playback_log_tap(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (g_tap_stop_on != NULL && text != NULL && strstr(text, g_tap_stop_on) != NULL) {
        g_tap_stops++;
        dsd_exitflag_store(1);
    }
}

#if defined(DSD_TEST_STREAM_FAULTS)
#include <sys/types.h>

/* A stream of @c bytes that fails with EIO once a read reaches @c fault_at; a read returns at most the bytes before it,
   whatever size stdio asks for. */
typedef struct {
    const unsigned char* bytes;
    size_t fault_at;
    size_t offset;
} record_fault_stream;

static ssize_t
record_fault_read(void* cookie, char* buf, size_t size) {
    record_fault_stream* s = (record_fault_stream*)cookie;
    if (s->offset >= s->fault_at) {
        errno = EIO;
        return -1;
    }
    size_t n = s->fault_at - s->offset;
    if (n > size) {
        n = size;
    }
    DSD_MEMCPY(buf, s->bytes + s->offset, n);
    s->offset += n;
    return (ssize_t)n;
}
#endif

/* A read-write stream on a new file in the test's temp folder (its path in @p path, which the caller removes after
   closing it), or NULL, with nothing left behind. */
static FILE*
open_scratch_stream(char* path, size_t cap, const char* prefix) {
    const int fd = dsd_test_mkstemp(path, cap, prefix);
    if (fd < 0) {
        return NULL;
    }
    (void)dsd_close(fd);
    FILE* f = dsd_fopen_private(path, "w+b");
    if (f == NULL) {
        (void)dsd_remove_file(path);
    }
    return f;
}

/* dsd_mbe_file_read_record() tells a whole record, the end, a record cut short and a read error apart (C3), and writes
   nothing but the record; a public reader given less than a record writes nothing. The error rows read streams that
   fail at a chosen offset, where glibc's fopencookie() is there. */
static int
test_mbe_file_read_record_tells_the_ends_apart(void) {
    static const unsigned char bytes[17] = {0x35, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0x12, 13, 14, 15, 16};
    int rc = 0;
    dsd_mbe_file_record rec;
    char path[DSD_TEST_PATH_MAX];
    FILE* f = open_scratch_stream(path, sizeof path, "dsdneo_read_record");
    if (f == NULL) {
        return expect_true("read record: a scratch file opened", 0);
    }
    rc |= expect_true("read record: written",
                      fwrite(bytes, 1, sizeof bytes, f) == sizeof bytes && fseek(f, 0, SEEK_SET) == 0);
    rc |= expect_int("read record: a whole IMBE record", dsd_mbe_file_read_record(f, DSD_MBE_RECORD_IMBE_4400, &rec),
                     DSD_MBE_READ_OK);
    rc |= expect_true("read record: its bytes", rec.len == 12U && memcmp(rec.bytes, bytes, 12U) == 0);
    rc |= expect_int("read record: part of one", dsd_mbe_file_read_record(f, DSD_MBE_RECORD_IMBE_4400, &rec),
                     DSD_MBE_READ_SHORT);
    rc |= expect_true("read record: the part's length", rec.len == 5U);
    rc |= expect_int("read record: then the end", dsd_mbe_file_read_record(f, DSD_MBE_RECORD_IMBE_4400, &rec),
                     DSD_MBE_READ_END);
    rc |= expect_true("read record: no byte at the end", rec.len == 0U);
    rc |= expect_true("read record: AMBE from the start", fseek(f, 0, SEEK_SET) == 0);
    rc |= expect_int("read record: a whole AMBE record", dsd_mbe_file_read_record(f, DSD_MBE_RECORD_AMBE_2450, &rec),
                     DSD_MBE_READ_OK);
    rc |= expect_true("read record: eight bytes", rec.len == 8U);
    /* A public reader given part of a record writes nothing. */
    dsd_opts* const opts = (dsd_opts*)calloc(1, sizeof *opts);
    dsd_state* const state = (dsd_state*)calloc(1, sizeof *state);
    rc |= expect_true("read record: fixtures allocated", opts != NULL && state != NULL);
    if (opts != NULL && state != NULL) {
        char imbe_d[88];
        DSD_MEMSET(imbe_d, 0x55, sizeof imbe_d);
        state->errs2 = 0x77;
        rc |= expect_true("read record: part of a record", fseek(f, 12, SEEK_SET) == 0);
        opts->mbe_in_f = f;
        rc |= expect_int("read record: the public reader refuses it", readImbe4400Data(opts, state, imbe_d), 1);
        rc |= expect_true("read record: and writes nothing",
                          state->errs2 == 0x77 && imbe_d[0] == 0x55 && imbe_d[87] == 0x55);
        opts->mbe_in_f = NULL;
    }
    free(state);
    free(opts);
    (void)fclose(f);
    rc |= expect_int("read record: its scratch file removed", dsd_remove_file(path), 0);
#if defined(DSD_TEST_STREAM_FAULTS)
    static const struct {
        const char* tag;
        size_t fault_at;
        int whole_first; /* one whole record read before the failing one */
        size_t failing_len;
    } k_rows[] = {
        {"read record: a read error at once", 0U, 0, 0U},
        {"read record: a whole record, then a read error", 12U, 1, 0U},
        {"read record: a whole record, part of one, then a read error (no short record)", 17U, 1, 5U},
    };

    int ran = 0;
    for (size_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
        record_fault_stream s = {bytes, k_rows[i].fault_at, 0U};
        cookie_io_functions_t io = {record_fault_read, NULL, NULL, NULL};
        FILE* fs = fopencookie(&s, "rb", io);
        if (fs == NULL) {
            rc |= expect_true(k_rows[i].tag, 0);
            continue;
        }
        if (k_rows[i].whole_first) {
            rc |= expect_int(k_rows[i].tag, dsd_mbe_file_read_record(fs, DSD_MBE_RECORD_IMBE_4400, &rec),
                             DSD_MBE_READ_OK);
        }
        rc |=
            expect_int(k_rows[i].tag, dsd_mbe_file_read_record(fs, DSD_MBE_RECORD_IMBE_4400, &rec), DSD_MBE_READ_ERROR);
        rc |= expect_true(k_rows[i].tag, rec.len == k_rows[i].failing_len && rec.err == EIO);
        (void)fclose(fs);
        ran++;
    }
    printf("CORE_MBE_FILE_IO: direct read-error rows ran (%d)\n", ran);
#else
    printf("CORE_MBE_FILE_IO: direct read-error rows not built in this configuration\n");
#endif
    return rc;
}

/* How many times @p needle occurs in the file at @p path (0 when it cannot be read). */
static int
count_in_file(const char* path, const char* needle) {
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    if (f == NULL) {
        return 0;
    }
    static char text[65536];
    const size_t n = fread(text, 1, sizeof text - 1U, f);
    (void)fclose(f);
    text[n] = '\0';
    int count = 0;
    for (const char* p = strstr(text, needle); p != NULL; p = strstr(p + 1, needle)) {
        count++;
    }
    return count;
}

/* Writes the @p len bytes at @p bytes to @p leaf in @p dir, its path at @p path; 0 when written. */
static int
write_named_bytes(const char* dir, const char* leaf, const void* bytes, size_t len, char* path, size_t cap) {
    if (dsd_test_path_join(path, cap, dir, leaf) != 0) {
        return 1;
    }
    FILE* f = dsd_fopen_private(path, "wb");
    if (f == NULL) {
        return 1;
    }
    int rc = len != 0U && fwrite(bytes, 1, len, f) != len;
    rc |= fclose(f) != 0;
    return rc;
}

/* The files the outcome tests play, in one folder. */
enum {
    PB_GOOD_AMB = 0,
    PB_TRUNC_AMB,
    PB_PART_AMB,
    PB_COOKIE_IMB,
    PB_SHORT_AMB,
    PB_BAD_AMB,
    PB_MISSING_AMB,
    PB_GOOD_MBE,
    PB_META_MBE,
    PB_MAL_MBE,
    PB_UNSUP_MBE,
    PB_SHORTC_MBE,
    PB_FILES
};

typedef struct {
    char dir[DSD_TEST_PATH_MAX];
    char path[PB_FILES][DSD_TEST_PATH_MAX * 2];
} pb_files;

static const unsigned char k_pb_good_amb[20] = {'.', 'a', 'm', 'b', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const unsigned char k_pb_trunc_amb[15] = {'.', 'a', 'm', 'b', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const unsigned char k_pb_part_amb[9] = {'.', 'a', 'm', 'b', 0, 0, 0, 0, 0};

static int
pb_files_open(pb_files* f) {
    static const struct {
        const char* leaf;
        const void* bytes;
        size_t len;
    } k_files[PB_FILES] = {
        {"good.amb", k_pb_good_amb, sizeof k_pb_good_amb},
        {"trunc.amb", k_pb_trunc_amb, sizeof k_pb_trunc_amb},
        {"part.amb", k_pb_part_amb, sizeof k_pb_part_amb},
        {"cookie.imb", ".imb", 4U},
        {"short.amb", ".am", 3U},
        {"bad.amb", "junkjunk", 8U},
        {"missing.amb", NULL, 0U},
        {"good.mbe",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"9\",\"to\":\"88\","
         "\"frames\":[{\"hex\":\"" K_AMBE_FRAME "\"}]}",
         0U},
        {"meta.mbe",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"9\",\"to\":\"88\","
         "\"frames\":[]}",
         0U},
        {"mal.mbe",
         "{\"protocol\":\"DMR\",\"version\":2,\"call_type\":\"GROUP\",\"from\":\"9\",\"to\":\"88\","
         "\"frames\":[{\"hex\":\"00zz\"}]}",
         0U},
        {"unsup.mbe", "{\"protocol\":\"LTR\",\"frames\":[{\"hex\":\"" K_AMBE_FRAME "\"}]}", 0U},
        {"shortc.mbe", "{}", 0U},
    };

    DSD_MEMSET(f, 0, sizeof *f);
    if (!dsd_test_mkdtemp(f->dir, sizeof f->dir, "dsdneo_playback_outcome")) {
        return 1;
    }
    int rc = 0;
    for (int i = 0; i < PB_FILES; i++) {
        if (k_files[i].bytes == NULL) {
            rc |= dsd_test_path_join(f->path[i], sizeof f->path[i], f->dir, k_files[i].leaf) != 0;
            continue;
        }
        const size_t len = k_files[i].len != 0U ? k_files[i].len : strlen((const char*)k_files[i].bytes);
        rc |= write_named_bytes(f->dir, k_files[i].leaf, k_files[i].bytes, len, f->path[i], sizeof f->path[i]);
    }
    return rc;
}

/* Plays the @p n files @p idx of @p f with dsd_mbe_play_files() on @p run: the failures it counted. */
static int
pb_play(sdrtrunk_run* run, pb_files* f, const int* idx, int n) {
    char* argv[8];
    argv[0] = "dsd-neo";
    for (int i = 0; i < n && i < 7; i++) {
        argv[i + 1] = f->path[idx[i]];
    }
    run->state->optind = 1;
    prepare_gain_stage(run->state);
    InitAllFecFunction();
    return dsd_mbe_play_files(run->opts, run->state, n + 1, argv);
}

/* Each kind of file through the checked opener and the playlist (C1-C6): its status, its outcome as a failure count,
   and the run's file left as the last committed one after every file that does not commit (its name, stream and type),
   with the processed-input marker clear; the opener's Stop policy; openMbeInFile() with the exit flag left set; the
   borrowed stream of the public SDRTrunk reader left open on each of its paths; and a playlist of a missing, a good and
   a bad file failing twice with the good one played. */
static int
test_playback_file_outcomes(void) {
    pb_files f;
    int rc = expect_int("outcomes: files written", pb_files_open(&f), 0);
    if (rc != 0) {
        remove_dir_tree(f.dir);
        return rc;
    }

    static const struct {
        int file;
        dsd_mbe_open_status status;
        int type;
    } k_opens[] = {
        {PB_GOOD_AMB, DSD_MBE_OPEN_OK, 1},           {PB_COOKIE_IMB, DSD_MBE_OPEN_OK, 0},
        {PB_SHORT_AMB, DSD_MBE_OPEN_NO_CONTENT, -1}, {PB_BAD_AMB, DSD_MBE_OPEN_NO_CONTENT, -1},
        {PB_MISSING_AMB, DSD_MBE_OPEN_UNOPENED, -1}, {PB_GOOD_MBE, DSD_MBE_OPEN_OK, 3},
        {PB_SHORTC_MBE, DSD_MBE_OPEN_OK, 3},
    };

    for (size_t i = 0; i < sizeof k_opens / sizeof k_opens[0]; i++) {
        char tag[160];
        DSD_SNPRINTF(tag, sizeof tag, "outcomes: open of file %d", k_opens[i].file);
        dsd_mbe_open o = dsd_mbe_file_open_checked(f.path[k_opens[i].file], DSD_MBE_STOP_HONOURED);
        rc |= expect_int(tag, (int)o.status, (int)k_opens[i].status);
        rc |= expect_int(tag, o.type, k_opens[i].type);
        rc |= expect_true(tag, (o.f != NULL) == (k_opens[i].status == DSD_MBE_OPEN_OK));
        if (o.f != NULL) {
            (void)fclose(o.f);
        }
    }
    /* Stop: the playlist's opener sees it, openMbeInFile()'s never does. */
    dsd_exitflag_store(1);
    dsd_mbe_open stopped = dsd_mbe_file_open_checked(f.path[PB_GOOD_AMB], DSD_MBE_STOP_HONOURED);
    rc |= expect_true("outcomes: a Stop ends the playlist's open",
                      stopped.status == DSD_MBE_OPEN_STOPPED && stopped.f == NULL);
    dsd_opts* const o_opts = (dsd_opts*)calloc(1, sizeof *o_opts);
    dsd_state* const o_state = (dsd_state*)calloc(1, sizeof *o_state);
    if (o_opts == NULL || o_state == NULL) {
        free(o_state);
        free(o_opts);
        dsd_exitflag_store(0);
        remove_dir_tree(f.dir);
        return expect_true("outcomes: fixtures allocated", 0);
    }

    static const struct {
        int file;
        int type;
    } k_public[] = {{PB_GOOD_AMB, 1}, {PB_SHORT_AMB, -1}, {PB_BAD_AMB, -1}, {PB_SHORTC_MBE, 3}};

    for (size_t i = 0; i < sizeof k_public / sizeof k_public[0]; i++) {
        DSD_MEMSET(o_opts, 0, sizeof *o_opts);
        DSD_MEMSET(o_state, 0, sizeof *o_state);
        DSD_SNPRINTF(o_opts->mbe_in_file, sizeof o_opts->mbe_in_file, "%s", f.path[k_public[i].file]);
        openMbeInFile(o_opts, o_state);
        rc |= expect_int("outcomes: openMbeInFile() with the exit flag set classifies as with it clear",
                         o_state->mbe_file_type, k_public[i].type);
        rc |= expect_true("outcomes: openMbeInFile() hands over a stream only for a known file",
                          (o_opts->mbe_in_f != NULL) == (k_public[i].type >= 0));
        if (o_opts->mbe_in_f != NULL) {
            (void)fclose(o_opts->mbe_in_f);
        }
    }
    free(o_state);
    free(o_opts);
    dsd_exitflag_store(0);

    /* The playlist, one file at a time, the run's file seeded as an earlier one's. */
    static const struct {
        int file;
        int failed;
        int frames;
        int type; /* the run's type after it: the earlier file's (1) when it did not commit */
    } k_plays[] = {
        {PB_PART_AMB, 1, 0, 1},    {PB_COOKIE_IMB, 1, 0, 1}, {PB_SHORT_AMB, 1, 0, 1}, {PB_BAD_AMB, 1, 0, 1},
        {PB_MISSING_AMB, 1, 0, 1}, {PB_META_MBE, 1, 0, 1},   {PB_MAL_MBE, 1, 0, 1},   {PB_UNSUP_MBE, 1, 0, 1},
        {PB_SHORTC_MBE, 1, 0, 1},  {PB_GOOD_AMB, 0, 2, 1},   {PB_TRUNC_AMB, 0, 1, 1}, {PB_GOOD_MBE, 0, 1, 3},
    };

    for (size_t i = 0; i < sizeof k_plays / sizeof k_plays[0]; i++) {
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            rc |= expect_true("outcomes: run allocated", 0);
            break;
        }
        char tag[160];
        DSD_SNPRINTF(tag, sizeof tag, "outcomes: play of file %d", k_plays[i].file);
        char log[DSD_TEST_PATH_MAX * 2];
        DSD_SNPRINTF(log, sizeof log, "%s%cframes%zu.log", f.dir, dsd_test_path_sep(), i);
        DSD_SNPRINTF(run.opts->frame_log_file, sizeof run.opts->frame_log_file, "%s", log);
        /* The earlier file's stream, a real one: a file that does not commit must leave it the run's. */
        char sentinel_path[DSD_TEST_PATH_MAX];
        const int sentinel_fd = dsd_test_mkstemp(sentinel_path, sizeof sentinel_path, "dsdneo_playback_sentinel");
        FILE* sentinel = NULL;
        if (sentinel_fd >= 0) {
            (void)dsd_close(sentinel_fd);
            sentinel = dsd_fopen_private(sentinel_path, "r+b");
        }
        if (sentinel == NULL) {
            rc |= expect_true("outcomes: the sentinel stream opened", 0);
            if (sentinel_fd >= 0) {
                (void)dsd_remove_file(sentinel_path);
            }
            sdrtrunk_run_close(&run);
            continue;
        }
        DSD_SNPRINTF(run.opts->mbe_in_file, sizeof run.opts->mbe_in_file, "%s", "earlier.amb");
        run.opts->mbe_in_f = sentinel;
        run.state->mbe_file_type = 1;
        dsd_input_processing_reset();
        const int idx[1] = {k_plays[i].file};
        rc |= expect_int(tag, pb_play(&run, &f, idx, 1), k_plays[i].failed);
        dsd_frame_log_close(run.opts);
        rc |= expect_int(tag, count_in_file(log, "FRAME "), k_plays[i].frames);
        rc |= expect_int(tag, dsd_input_processing_started(), k_plays[i].frames > 0);
        rc |= expect_int(tag, run.state->mbe_file_type, k_plays[i].type);
        if (k_plays[i].failed) {
            rc |= expect_true(tag, strcmp(run.opts->mbe_in_file, "earlier.amb") == 0 && run.opts->mbe_in_f == sentinel);
        } else {
            rc |= expect_true(tag, strcmp(run.opts->mbe_in_file, f.path[k_plays[i].file]) == 0
                                       && run.opts->mbe_in_f == NULL);
        }
        (void)fclose(sentinel);
        (void)dsd_remove_file(sentinel_path);
        run.opts->mbe_in_f = NULL;
        (void)dsd_remove_file(log);
        sdrtrunk_run_close(&run);
    }

    /* missing, good, bad: two failures, the good file played. */
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) == 0) {
        char log[DSD_TEST_PATH_MAX * 2];
        DSD_SNPRINTF(log, sizeof log, "%s%cframes.log", f.dir, dsd_test_path_sep());
        DSD_SNPRINTF(run.opts->frame_log_file, sizeof run.opts->frame_log_file, "%s", log);
        const int idx[3] = {PB_MISSING_AMB, PB_GOOD_AMB, PB_BAD_AMB};
        rc |= expect_int("outcomes: missing, good, bad fail twice", pb_play(&run, &f, idx, 3), 2);
        dsd_frame_log_close(run.opts);
        rc |= expect_int("outcomes: the good file plays", count_in_file(log, "FRAME "), 2);
        (void)dsd_remove_file(log);
        sdrtrunk_run_close(&run);
    }

    /* The public SDRTrunk reader borrows the stream and leaves it open: on a good file, a stopped one and one with no
       frame (the refused one: test_sdrtrunk_json_refused_file_leaves_the_earlier_call()). */
    static const struct {
        int file;
        int stop;
    } k_borrow[] = {{PB_GOOD_MBE, 0}, {PB_GOOD_MBE, 1}, {PB_META_MBE, 0}};

    for (size_t i = 0; i < sizeof k_borrow / sizeof k_borrow[0]; i++) {
        if (sdrtrunk_run_open(&run) != 0) {
            break;
        }
        FILE* in = dsd_fopen_existing_regular_file(f.path[k_borrow[i].file], "rb");
        rc |= expect_true("outcomes: borrowed stream opened", in != NULL);
        if (in != NULL) {
            run.opts->mbe_in_f = in;
            prepare_gain_stage(run.state);
            InitAllFecFunction();
            dsd_exitflag_store(k_borrow[i].stop);
            read_sdrtrunk_json_format(run.opts, run.state);
            dsd_exitflag_store(0);
            rc |= expect_true("outcomes: the borrowed stream is still open", ftell(in) >= 0L);
            rc |= expect_int("outcomes: the caller closes it", fclose(in), 0);
            run.opts->mbe_in_f = NULL;
        }
        sdrtrunk_run_close(&run);
    }
    remove_dir_tree(f.dir);
    return rc;
}

/* The offset of the @p n-th (1-based) occurrence of "hex" (with its quotes) in @p json, plus one: its key's first
   character; -1 for none. */
static int64_t
nth_hex_key(const char* json, size_t len, int n) {
    int seen = 0;
    for (size_t i = 0; i + 5U <= len; i++) {
        if (memcmp(json + i, "\"hex\"", 5U) == 0 && ++seen == n) {
            return (int64_t)i + 1;
        }
    }
    return -1;
}

/* An export of @p len bytes (embedded NULs kept) through the direct player; the file's result in *@p out. */
static int
play_sdrtrunk_json_len(const char* json, size_t len, dsd_opts* opts, dsd_state* state, dsd_mbe_file_result* out) {
    out->outcome = DSD_MBE_FILE_UNREADABLE;
    out->frames_played = 0U;
    out->first_offset = -1;
    out->first_protocol = -1;
    InitAllFecFunction();
    prepare_gain_stage(state);
    char path[DSD_TEST_PATH_MAX];
    FILE* in = open_scratch_stream(path, sizeof path, "dsdneo_sdrtrunk_len");
    if (in == NULL) {
        return 1;
    }
    int rc = 0;
    if (fwrite(json, 1, len, in) != len || fseek(in, 4L, SEEK_SET) != 0) {
        rc = 1;
    } else {
        opts->mbe_in_f = in;
        *out = dsd_sdrtrunk_json_play(opts, state, in, "", DSD_SDRTRUNK_CALLER_DIRECT, NULL);
        opts->mbe_in_f = NULL;
    }
    rc |= fclose(in) != 0;
    rc |= dsd_remove_file(path) != 0;
    return rc;
}

#define GOLDEN_DMR(body) "{\"protocol\":\"DMR\"," body "}"
#define F18              "\"" K_AMBE_FRAME "\""
#define F36              "\"" K_P25P1_FRAME "\""

/* One golden row: the export, its length (0: strlen), the walk's outcome, which "hex" occurrence is the first frame
   played (0: none), the protocol it is read under, the frames played. Each is given apart from the code: a defect in the
   shared member reader would make the check and the walk agree on a wrong answer. */
typedef struct {
    const char* label;
    const char* json;
    size_t len;
    dsd_mbe_file_outcome outcome;
    int hex_at;
    dsd_sdrtrunk_proto_id protocol;
    uint64_t frames;
} golden_row;

static const char k_golden_nul[] = "{\"protocol\":\"DMR\",\"x\":\"a\0b\",\"frames\":[{\"hex\":" F18 "}]}";

static const golden_row k_golden[] = {
    /* Each member kind takes the value "hex" (no frame): its guard holds. */
    {"version takes its value", GOLDEN_DMR("\"version\":\"hex\":" F18), 0, DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"a record's protocol takes its value", GOLDEN_DMR("\"protocol\":\"hex\":" F18), 0, DSD_MBE_FILE_NO_CONTENT, 0, 0,
     0},
    {"a record's call_type takes its value", GOLDEN_DMR("\"call_type\":\"hex\":" F18), 0, DSD_MBE_FILE_NO_CONTENT, 0, 0,
     0},
    {"encrypted takes its value", GOLDEN_DMR("\"encrypted\":\"hex\":" F18), 0, DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"a record's to takes its value", GOLDEN_DMR("\"to\":\"hex\":" F18), 0, DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"a record's from takes its value", GOLDEN_DMR("\"from\":\"hex\":" F18), 0, DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"encryption_algorithm takes its value", GOLDEN_DMR("\"frames\":[{\"encryption_algorithm\":\"hex\":" F18 "}]"), 0,
     DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"encryption_key_id takes its value", GOLDEN_DMR("\"frames\":[{\"encryption_key_id\":\"hex\":" F18 "}]"), 0,
     DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"encryption_mi takes its value", GOLDEN_DMR("\"frames\":[{\"encryption_mi\":\"hex\":" F18 "}]"), 0,
     DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"an NXDN tag takes its value", "{\"protocol\":\"NXDN\",\"frames\":[{\"tag\":\"hex\":" F18 "}]}", 0,
     DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"hex takes its value", GOLDEN_DMR("\"hex\":\"hex\":" F18), 0, DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"a frame's time takes its value", GOLDEN_DMR("\"frames\":[{\"time\":\"hex\":" F18 "}]"), 0,
     DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    /* ... and where its guard does not hold, the "hex" after it is a key: a frame. */
    {"protocol below the record", GOLDEN_DMR("\"x\":{\"protocol\":\"hex\":" F18 "}"), 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_DMR, 1},
    {"call_type below the record", GOLDEN_DMR("\"x\":{\"call_type\":\"hex\":" F18 "}"), 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_DMR, 1},
    {"to below the record", GOLDEN_DMR("\"x\":{\"to\":\"hex\":" F18 "}"), 0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1,
     DSD_SDRTRUNK_PROTO_DMR, 1},
    {"from below the record", GOLDEN_DMR("\"x\":{\"from\":\"hex\":" F18 "}"), 0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1,
     DSD_SDRTRUNK_PROTO_DMR, 1},
    {"a tag outside NXDN", GOLDEN_DMR("\"frames\":[{\"tag\":\"hex\":" F18 "}]"), 0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1,
     DSD_SDRTRUNK_PROTO_DMR, 1},
    {"a time outside a voice frame", GOLDEN_DMR("\"time\":\"hex\":" F18), 0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1,
     DSD_SDRTRUNK_PROTO_DMR, 1},
    {"frames takes no value", GOLDEN_DMR("\"frames\":\"hex\":" F18), 0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1,
     DSD_SDRTRUNK_PROTO_DMR, 1},
    /* A time's value, then an object holding a frame. */
    {"a frame's time, then an object's hex", GOLDEN_DMR("\"frames\":[{\"time\":\"hex\":{\"hex\":" F18 "}}]"), 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 2, DSD_SDRTRUNK_PROTO_DMR, 1},
    /* A "hex" holding an object takes it whole: its own "hex" is no frame. */
    {"a hex holding an object", GOLDEN_DMR("\"frames\":[{\"hex\":{\"hex\":" F18 "}}]"), 0, DSD_MBE_FILE_NO_CONTENT, 0,
     0, 0},
    /* Protocols: unknown text inherits the protocol read before it; each record's own frames are read under its. */
    {"DMR with no frames, then LTR with one",
     "{\"protocol\":\"DMR\",\"frames\":[]}\n{\"protocol\":\"LTR\",\"hex\":" F18 "}", 0, DSD_MBE_FILE_PLAYED_NONSTANDARD,
     1, DSD_SDRTRUNK_PROTO_DMR, 1},
    {"LTR with a frame, then DMR with one",
     "{\"protocol\":\"LTR\",\"hex\":" F18 "}\n{\"protocol\":\"DMR\",\"hex\":" F18 "}", 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 2, DSD_SDRTRUNK_PROTO_DMR, 1},
    {"DMR with no frames, then P25 Phase 2 with one",
     "{\"protocol\":\"DMR\",\"frames\":[]}\n{\"protocol\":\"APCO25-PHASE2\",\"hex\":" F18 "}", 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_P25P2, 1},
    {"P25 Phase 2 with no frames, then DMR with one",
     "{\"protocol\":\"APCO25-PHASE2\",\"frames\":[]}\n{\"protocol\":\"DMR\",\"hex\":" F18 "}", 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_DMR, 1},
    {"DMRX is DMR", "{\"protocol\":\"DMRX\",\"hex\":" F18 "}", 0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1,
     DSD_SDRTRUNK_PROTO_DMR, 1},
    {"APCO25-PHASE1X is P25 Phase 1", "{\"protocol\":\"APCO25-PHASE1X\",\"hex\":" F36 "}", 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_P25P1, 1},
    {"APCO25-PHASE2X is P25 Phase 2", "{\"protocol\":\"APCO25-PHASE2X\",\"hex\":" F18 "}", 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_P25P2, 1},
    {"NXDN48 is no protocol", "{\"protocol\":\"NXDN48\",\"hex\":" F18 "}", 0, DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"nxdn is no protocol", "{\"protocol\":\"nxdn\",\"hex\":" F18 "}", 0, DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"NXDN after DMR", "{\"protocol\":\"DMR\",\"frames\":[]}\n{\"protocol\":\"NXDN\",\"hex\":" F18 "}", 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_NXDN, 1},
    {"a 36-digit frame is no AMBE frame", "{\"protocol\":\"DMR\",\"hex\":" F36 "}", 0, DSD_MBE_FILE_NO_CONTENT, 0, 0,
     0},
    {"an 18-digit frame is no P25 Phase 1 frame", "{\"protocol\":\"APCO25-PHASE1\",\"hex\":" F18 "}", 0,
     DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    /* Which "hex" is the first played. */
    {"record-level frames: the first valid", GOLDEN_DMR("\"hex\":\"00zz\",\"hex\":" F18 ",\"hex\":" F18), 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 2, DSD_SDRTRUNK_PROTO_DMR, 2},
    {"two frames in one frame object: the first", GOLDEN_DMR("\"frames\":[{\"hex\":" F18 ",\"hex\":" F18 "}]"), 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_DMR, 2},
    {"a nested hex", GOLDEN_DMR("\"frames\":[{\"x\":{\"hex\":" F18 "}}]"), 0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1,
     DSD_SDRTRUNK_PROTO_DMR, 1},
    {"a record-level hex", GOLDEN_DMR("\"hex\":" F18), 0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_DMR,
     1},
    {"a malformed frame before a good one", GOLDEN_DMR("\"frames\":[{\"hex\":\"00zz\"},{\"hex\":" F18 "}]"), 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 2, DSD_SDRTRUNK_PROTO_DMR, 1},
    {"a metadata object's frames and time first",
     GOLDEN_DMR("\"metadata\":{\"frames\":[{\"time\":1700000000000}]},\"frames\":[{\"time\":1700000123456,\"hex\":" F18
                "}]"),
     0, DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_DMR, 1},
    {"a top-level array of records",
     "[{\"protocol\":\"DMR\",\"frames\":[{\"hex\":" F18 "}]},{\"protocol\":\"DMR\",\"frames\":[{\"hex\":" F18 "}]}]", 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_DMR, 2},
    {"frames written with an escape", GOLDEN_DMR("\"fr\\u0061mes\":[{\"hex\":" F18 "}]"), 0,
     DSD_MBE_FILE_PLAYED_NONSTANDARD, 1, DSD_SDRTRUNK_PROTO_DMR, 1},
    {"an embedded NUL before the first frame", k_golden_nul, sizeof k_golden_nul - 1U, DSD_MBE_FILE_NO_CONTENT, 0, 0,
     0},
    {"no frames", GOLDEN_DMR("\"frames\":[]"), 0, DSD_MBE_FILE_NO_CONTENT, 0, 0, 0},
    {"a standard export", GOLDEN_DMR("\"frames\":[{\"hex\":" F18 "}]"), 0, DSD_MBE_FILE_PLAYED, 1,
     DSD_SDRTRUNK_PROTO_DMR, 1},
};

/* The member reader both passes use (C7, T4, T5, U3, U4): for each golden row, the check pass's verdict (and that it
   writes nothing) and the walk's (its outcome, first frame's offset and protocol, frames played); a file with no frame
   leaves the earlier call, its row, and the processed-input marker as they were. */
static int
test_sdrtrunk_json_member_golden(void) {
    int rc = 0;
    for (size_t i = 0; i < sizeof k_golden / sizeof k_golden[0]; i++) {
        const golden_row* row = &k_golden[i];
        const size_t len = row->len != 0U ? row->len : strlen(row->json);
        const int64_t want_offset = row->hex_at != 0 ? nth_hex_key(row->json, len, row->hex_at) : -1;
        char tag[200];
        char* text = (char*)malloc(len + 1U);
        if (text == NULL) {
            return expect_true("golden: allocated", 0);
        }
        DSD_MEMCPY(text, row->json, len);
        text[len] = '\0';
        const dsd_sdrtrunk_check_result check = dsd_sdrtrunk_json_check_text(text, len);
        DSD_SNPRINTF(tag, sizeof tag, "golden '%s': the check pass", row->label);
        rc |= expect_int(tag, (int)check.status,
                         row->hex_at != 0 ? DSD_SDRTRUNK_CHECK_ELIGIBLE : DSD_SDRTRUNK_CHECK_NO_CONTENT);
        rc |= expect_true(tag, check.offset == want_offset && (int)check.protocol == (int)row->protocol);
        rc |= expect_true(tag, memcmp(text, row->json, len) == 0);
        if (check.offset != want_offset || (int)check.protocol != (int)row->protocol) {
            DSD_FPRINTF(stderr, "  %s: offset %lld protocol %d, want %lld %d\n", tag, (long long)check.offset,
                        (int)check.protocol, (long long)want_offset, (int)row->protocol);
        }
        free(text);

        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            return expect_true("golden: run allocated", 0);
        }
        const dsd_call_observation earlier = {
            .protocol = DSD_SYNC_DMR_BS_DATA_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 77U,
            .policy_target_id = 77U,
        };
        (void)dsd_call_state_observe(run.state, &earlier, DSD_CALL_BOUNDARY_BEGIN);
        dsd_call_snapshot before;
        DSD_MEMSET(&before, 0, sizeof before);
        (void)dsd_call_state_get(run.state, 0U, &before);
        dsd_input_processing_reset();
        dsd_mbe_file_result result;
        rc |= play_sdrtrunk_json_len(row->json, len, run.opts, run.state, &result);
        DSD_SNPRINTF(tag, sizeof tag, "golden '%s': the walk", row->label);
        rc |= expect_int(tag, (int)result.outcome, (int)row->outcome);
        rc |= expect_true(tag, result.frames_played == row->frames && result.first_offset == want_offset
                                   && result.first_protocol == (int)row->protocol);
        if (result.frames_played != row->frames || result.first_offset != want_offset
            || result.first_protocol != (int)row->protocol) {
            DSD_FPRINTF(stderr, "  %s: %llu frames, offset %lld protocol %d\n", tag,
                        (unsigned long long)result.frames_played, (long long)result.first_offset,
                        result.first_protocol);
        }
        if (row->outcome == DSD_MBE_FILE_NO_CONTENT) {
            dsd_call_snapshot after;
            DSD_MEMSET(&after, 0, sizeof after);
            (void)dsd_call_state_get(run.state, 0U, &after);
            DSD_SNPRINTF(tag, sizeof tag, "golden '%s': nothing changed", row->label);
            rc |= expect_true(tag, after.epoch == before.epoch && after.phase == DSD_CALL_PHASE_ACTIVE
                                       && after.ota_target_id == 77U && sdrtrunk_committed_row(run.state, 77U) == NULL
                                       && !dsd_input_processing_started());
        }
        if (strcmp(row->label, "a metadata object's frames and time first") == 0) {
            rc |= expect_u64("golden: the row is stamped from the real frame's time",
                             (uint64_t)run.state->event_history_s[0].Event_History_Items[0].event_time, 1700000123ULL);
        }
        sdrtrunk_run_close(&run);
    }
    return rc;
}

/* What a run leaves that a file which does not commit must not change. */
typedef struct {
    int failed;
    int frames_logged;
    int captures;
    uint64_t capture_sum;
    long capture_bytes;
    uint64_t epoch;
    int phase;
    uint64_t pending;
    int speech_l;
    int speech_k;
    float speech_w0;
    int file_type;
    int synctype;
    int payload_algid;
    int payload_keyid;
    unsigned long long payload_mi;
    unsigned long long key_r;
    int chain_frames;
    double chain_sum;
    char log[4096];
} pb_snapshot;

static double g_chain_sum;
static int g_chain_frames;

static void
pb_chain_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    (void)ctx;
    (void)info;
    g_chain_frames++;
    for (int i = 0; frame != NULL && i < 160; i++) {
        g_chain_sum += (double)frame[i] * (double)(slot + 1) * (double)(i + 1);
    }
}

typedef struct {
    uint64_t sum;
    long bytes;
    int count;
    const char* dir;
} pb_capture_ctx;

static int
pb_capture_entry(const char* name, void* user) {
    pb_capture_ctx* c = (pb_capture_ctx*)user;
    if (!has_suffix(name, ".amb") && !has_suffix(name, ".imc") && !has_suffix(name, ".dmb")) {
        return 0;
    }
    char path[DSD_TEST_PATH_MAX * 2];
    DSD_SNPRINTF(path, sizeof path, "%s%c%s", c->dir, dsd_test_path_sep(), name);
    FILE* f = dsd_fopen_existing_regular_file(path, "rb");
    if (f == NULL) {
        return 0;
    }
    int ch;
    uint64_t at = 1U;
    while ((ch = fgetc(f)) != EOF) {
        c->sum += (uint64_t)(unsigned char)ch * at++;
        c->bytes++;
    }
    (void)fclose(f);
    c->count++;
    return 0;
}

/* Plays first.mbe, then @p next (-1: none) of @p f, with the frame log and the MBE capture on in @p work, and takes
   what the run left. */
static int
pb_snapshot_run(pb_files* f, int first, int next, const char* work, pb_snapshot* out) {
    DSD_MEMSET(out, 0, sizeof *out);
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return 1;
    }
    char log[DSD_TEST_PATH_MAX * 2];
    char cap[DSD_TEST_PATH_MAX * 2];
    DSD_SNPRINTF(log, sizeof log, "%s%cframes.log", work, dsd_test_path_sep());
    DSD_SNPRINTF(cap, sizeof cap, "%s%ccap", work, dsd_test_path_sep());
    (void)dsd_mkdir(cap, 0700);
    DSD_SNPRINTF(run.opts->frame_log_file, sizeof run.opts->frame_log_file, "%s", log);
    DSD_SNPRINTF(run.opts->mbe_out_dir, sizeof run.opts->mbe_out_dir, "%s%c", cap, dsd_test_path_sep());
    g_chain_sum = 0.0;
    g_chain_frames = 0;
    dsd_voice_chain_set_observer_for_test(pb_chain_observe, NULL);
    const int idx[2] = {first, next};
    out->failed = pb_play(&run, f, idx, next >= 0 ? 2 : 1);
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    out->chain_frames = g_chain_frames;
    out->chain_sum = g_chain_sum;
    if (run.opts->mbe_out_f != NULL) {
        closeMbeOutFile(run.opts, run.state);
    }
    dsd_frame_log_close(run.opts);
    FILE* lf = dsd_fopen_existing_regular_file(log, "rb");
    if (lf != NULL) {
        const size_t n = fread(out->log, 1, sizeof out->log - 1U, lf);
        out->log[n] = '\0';
        (void)fclose(lf);
    }
    out->frames_logged = count_in_file(log, "FRAME ");
    pb_capture_ctx c = {0U, 0L, 0, cap};
    (void)dsd_dir_list(cap, pb_capture_entry, &c);
    out->captures = c.count;
    out->capture_sum = c.sum;
    out->capture_bytes = c.bytes;
    dsd_call_snapshot call;
    DSD_MEMSET(&call, 0, sizeof call);
    (void)dsd_call_state_get(run.state, 0U, &call);
    out->epoch = call.epoch;
    out->phase = (int)call.phase;
    out->pending = dsd_call_state_pending_row_epoch(run.state, 0U);
    out->speech_l = run.state->prev_mp->L;
    out->speech_k = run.state->prev_mp->K;
    out->speech_w0 = run.state->prev_mp->w0;
    out->file_type = run.state->mbe_file_type;
    out->synctype = run.state->synctype;
    out->payload_algid = run.state->payload_algid;
    out->payload_keyid = run.state->payload_keyid;
    out->payload_mi = run.state->payload_mi;
    out->key_r = run.state->R;
    sdrtrunk_run_close(&run);
    (void)dsd_remove_file(log);
    remove_dir_tree(cap);
    return 0;
}

static int
pb_snapshot_same(const char* tag, const pb_snapshot* a, const pb_snapshot* b) {
    const int same = a->frames_logged == b->frames_logged && strcmp(a->log, b->log) == 0 && a->captures == b->captures
                     && a->capture_sum == b->capture_sum && a->capture_bytes == b->capture_bytes && a->epoch == b->epoch
                     && a->phase == b->phase && a->pending == b->pending && a->speech_l == b->speech_l
                     && a->speech_k == b->speech_k && fabsf(a->speech_w0 - b->speech_w0) < 1e-6f
                     && a->file_type == b->file_type && a->synctype == b->synctype
                     && a->payload_algid == b->payload_algid && a->payload_keyid == b->payload_keyid
                     && a->payload_mi == b->payload_mi && a->key_r == b->key_r && a->chain_frames == b->chain_frames
                     && fabs(a->chain_sum - b->chain_sum) < 1e-6;
    if (!same) {
        DSD_FPRINTF(stderr,
                    "%s: frames %d/%d captures %d/%d (%ld/%ld bytes) epoch %llu/%llu phase %d/%d pending %llu/%llu "
                    "speech L %d/%d type %d/%d sync %d/%d chain %d/%d\n",
                    tag, a->frames_logged, b->frames_logged, a->captures, b->captures, a->capture_bytes,
                    b->capture_bytes, (unsigned long long)a->epoch, (unsigned long long)b->epoch, a->phase, b->phase,
                    (unsigned long long)a->pending, (unsigned long long)b->pending, a->speech_l, b->speech_l,
                    a->file_type, b->file_type, a->synctype, b->synctype, a->chain_frames, b->chain_frames);
    }
    return expect_true(tag, same);
}

/* The check hook's looks (dsd_sdrtrunk_test_set_check_hook()): how many, and the offset at or past which one raises
   Stop (SIZE_MAX: never). */
static struct {
    int calls;
    size_t last;
    size_t stop_at;
} g_check_polls;

static void
check_poll_hook(size_t offset) {
    g_check_polls.calls++;
    g_check_polls.last = offset;
    if (offset >= g_check_polls.stop_at) {
        dsd_exitflag_store(1);
    }
}

/* A file that holds nothing the reader plays changes nothing (T11, U7): first.mbe then the file leaves what first.mbe
   alone leaves -- the frame log, the capture files, slot 0's call and pending row, the speech decoder, the file type,
   the protocol, the payload and key fields, and what the voice chain was given -- and fails once. Played alone, with
   the marker reset first, each leaves the marker clear, and so does each Stop before an export commits. */
static int
test_playback_unplayable_file_changes_nothing(void) {
    pb_files f;
    int rc = expect_int("changes nothing: files written", pb_files_open(&f), 0);
    char work[DSD_TEST_PATH_MAX];
    if (rc != 0 || dsd_test_path_join(work, sizeof work, f.dir, "") != 0) {
        remove_dir_tree(f.dir);
        return 1;
    }
    pb_snapshot alone;
    rc |= pb_snapshot_run(&f, PB_GOOD_MBE, -1, f.dir, &alone);
    rc |= expect_int("changes nothing: first.mbe alone plays", alone.failed, 0);
    rc |= expect_true("changes nothing: first.mbe alone logs and captures its frame",
                      alone.frames_logged == 1 && alone.captures == 1 && alone.chain_frames == 1);
    static const int k_unplayable[] = {PB_COOKIE_IMB, PB_PART_AMB, PB_META_MBE, PB_MAL_MBE, PB_UNSUP_MBE};
    for (size_t i = 0; i < sizeof k_unplayable / sizeof k_unplayable[0]; i++) {
        char tag[160];
        DSD_SNPRINTF(tag, sizeof tag, "changes nothing: first.mbe then file %d", k_unplayable[i]);
        pb_snapshot then;
        rc |= pb_snapshot_run(&f, PB_GOOD_MBE, k_unplayable[i], f.dir, &then);
        rc |= expect_int(tag, then.failed, 1);
        rc |= pb_snapshot_same(tag, &alone, &then);
        /* Alone, with the marker reset: still clear. */
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) == 0) {
            dsd_input_processing_reset();
            const int idx[1] = {k_unplayable[i]};
            rc |= expect_int(tag, pb_play(&run, &f, idx, 1), 1);
            rc |= expect_true(tag, !dsd_input_processing_started());
            sdrtrunk_run_close(&run);
        }
    }
    /* Each Stop before an export commits: in its shape check (its last look) and in its check pass (its first); a Stop
       in its read: test_sdrtrunk_json_stop_during_the_read(). */
    for (int phase = 0; phase < 2; phase++) {
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            break;
        }
        dsd_input_processing_reset();
        DSD_MEMSET(&g_shape_polls, 0, sizeof g_shape_polls);
        DSD_MEMSET(&g_check_polls, 0, sizeof g_check_polls);
        g_shape_polls.stop_after = phase == 0 ? 1U : 0U;
        g_check_polls.stop_at = phase == 1 ? 0U : SIZE_MAX;
        dsd_sdrtrunk_test_set_shape_poll_hook(shape_poll_hook);
        dsd_sdrtrunk_test_set_check_hook(check_poll_hook);
        const int idx[1] = {PB_GOOD_MBE};
        const char* tag =
            phase == 0 ? "changes nothing: Stop in the shape check" : "changes nothing: Stop in the check";
        rc |= expect_int(tag, pb_play(&run, &f, idx, 1), 0);
        dsd_sdrtrunk_test_set_shape_poll_hook(NULL);
        dsd_sdrtrunk_test_set_check_hook(NULL);
        dsd_exitflag_store(0);
        rc |= expect_true(tag, !dsd_input_processing_started() && run.opts->mbe_in_file[0] == '\0'
                                   && (phase == 0 ? g_check_polls.calls == 0 : g_check_polls.calls > 0));
        sdrtrunk_run_close(&run);
    }
    remove_dir_tree(f.dir);
    return rc;
}

/* The check pass looks at Stop after each member it reads, the eligible member and the end of the text included: a
   Stop raised from its hook there ends the file before anything of it changes (the earlier call goes on, the marker
   stays clear), with no Stop from the shape check; and a file stopped there fails nothing, so a playlist of a missing
   file and it fails once. */
static int
test_sdrtrunk_json_check_pass_stops(void) {
    static const char k_eligible[] = GOLDEN_DMR("\"version\":2,\"frames\":[{\"hex\":" F18 "}]");
    static const char k_none[] = GOLDEN_DMR("\"version\":2,\"frames\":[]");
    int rc = 0;
    for (int row = 0; row < 2; row++) {
        const char* json = row == 0 ? k_eligible : k_none;
        const size_t len = strlen(json);
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            return expect_true("check pass stops: allocated", 0);
        }
        const dsd_call_observation earlier = {
            .protocol = DSD_SYNC_DMR_BS_DATA_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 77U,
            .policy_target_id = 77U,
        };
        (void)dsd_call_state_observe(run.state, &earlier, DSD_CALL_BOUNDARY_BEGIN);
        dsd_call_snapshot before;
        DSD_MEMSET(&before, 0, sizeof before);
        (void)dsd_call_state_get(run.state, 0U, &before);
        DSD_MEMSET(&g_check_polls, 0, sizeof g_check_polls);
        DSD_MEMSET(&g_shape_polls, 0, sizeof g_shape_polls);
        /* At the eligible frame: the look after its member (its value's closing quote passed); at the end: the
           text's size. */
        g_check_polls.stop_at = row == 0 ? (size_t)(strstr(json, K_AMBE_FRAME) - json) + 18U + 1U : len;
        dsd_sdrtrunk_test_set_check_hook(check_poll_hook);
        dsd_sdrtrunk_test_set_shape_poll_hook(shape_poll_hook);
        dsd_input_processing_reset();
        dsd_mbe_file_result result;
        rc |= play_sdrtrunk_json(json, run.opts, run.state, &result);
        dsd_sdrtrunk_test_set_check_hook(NULL);
        dsd_sdrtrunk_test_set_shape_poll_hook(NULL);
        dsd_exitflag_store(0);
        const char* tag = row == 0 ? "check pass stops at the eligible frame" : "check pass stops at the end of text";
        rc |= expect_int(tag, (int)result.outcome, DSD_MBE_FILE_STOPPED);
        rc |= expect_true(tag, g_check_polls.calls > 0 && g_check_polls.last == g_check_polls.stop_at
                                   && g_shape_polls.polls > 0 && result.frames_played == 0U
                                   && !dsd_input_processing_started());
        dsd_call_snapshot after;
        DSD_MEMSET(&after, 0, sizeof after);
        (void)dsd_call_state_get(run.state, 0U, &after);
        rc |= expect_true(tag, after.epoch == before.epoch && after.phase == DSD_CALL_PHASE_ACTIVE
                                   && after.ota_target_id == 77U);
        sdrtrunk_run_close(&run);
    }
    /* missing.amb, then a file stopped in its check pass: one failure. */
    pb_files f;
    rc |= expect_int("check pass stops: files written", pb_files_open(&f), 0);
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) == 0) {
        DSD_MEMSET(&g_check_polls, 0, sizeof g_check_polls);
        g_check_polls.stop_at = 0U;
        dsd_sdrtrunk_test_set_check_hook(check_poll_hook);
        const int idx[2] = {PB_MISSING_AMB, PB_GOOD_MBE};
        rc |= expect_int("check pass stops: missing, then stopped: one failure", pb_play(&run, &f, idx, 2), 1);
        dsd_sdrtrunk_test_set_check_hook(NULL);
        dsd_exitflag_store(0);
        sdrtrunk_run_close(&run);
    }
    remove_dir_tree(f.dir);
    return rc;
}

/* A playlist's readiness function (dsd_mbe_play_files_when_ready(), issue #1023): how often it was asked, what it saw
   then, and what it does. It answers @c answer, raising the exit flag first when @c raise_stop is set (as the engine's
   does on a Stop) and opening @c static_wav as the static WAV when it is set (as the engine's activation does). */
static struct {
    int calls;
    int context_ok;
    int committed_at_call;  /* the run's file was no longer the seeded earlier one when it was asked */
    int processing_at_call; /* the processed-input mark was set when it was asked */
    dsd_mbe_play_readiness answer;
    int raise_stop;
    const char* static_wav;
} g_ready;

static dsd_mbe_play_readiness
ready_hook(dsd_opts* opts, dsd_state* state, void* context) {
    g_ready.calls++;
    g_ready.context_ok = context == &g_ready;
    g_ready.committed_at_call |= strcmp(opts->mbe_in_file, "earlier.amb") != 0 || state->mbe_file_type != 2;
    g_ready.processing_at_call |= dsd_input_processing_started();
    if (g_ready.static_wav != NULL) {
        opts->static_wav_file = 1;
        opts->wav_out_f = open_static_wav_file(g_ready.static_wav);
    }
    if (g_ready.raise_stop) {
        dsd_exitflag_store(1);
    }
    return g_ready.answer;
}

/* pb_play() through dsd_mbe_play_files_when_ready() with ready_hook(), the run's file seeded as an earlier one's
   (earlier.amb, a .dmb) and the processed-input mark cleared. */
static int
pb_play_ready(sdrtrunk_run* run, pb_files* f, const int* idx, int n) {
    char* argv[8];
    argv[0] = "dsd-neo";
    for (int i = 0; i < n && i < 7; i++) {
        argv[i + 1] = f->path[idx[i]];
    }
    run->state->optind = 1;
    prepare_gain_stage(run->state);
    InitAllFecFunction();
    DSD_SNPRINTF(run->opts->mbe_in_file, sizeof run->opts->mbe_in_file, "%s", "earlier.amb");
    run->state->mbe_file_type = 2;
    dsd_input_processing_reset();
    return dsd_mbe_play_files_when_ready(run->opts, run->state, n + 1, argv, ready_hook, &g_ready);
}

/* Readiness is asked once, by the first file a reader accepts, before that file commits: never for a list of files that
   play nothing, nor for a file stopped in its check; once for a list whose first playable file is raw or an SDRTrunk
   export, with every later file playing unasked. */
static int
test_playback_readiness_asked_once(void) {
    pb_files f;
    int rc = expect_int("readiness: files written", pb_files_open(&f), 0);
    if (rc != 0) {
        remove_dir_tree(f.dir);
        return rc;
    }

    static const struct {
        const char* label;
        int idx[6];
        int n;
        int failed;
        int calls;
        int frames;
    } k_lists[] = {
        {"readiness: no file plays",
         {PB_MISSING_AMB, PB_BAD_AMB, PB_COOKIE_IMB, PB_META_MBE, PB_MAL_MBE, PB_SHORT_AMB},
         6,
         6,
         0,
         0},
        {"readiness: a raw file plays first", {PB_COOKIE_IMB, PB_GOOD_AMB, PB_GOOD_MBE, PB_GOOD_AMB}, 4, 1, 1, 5},
        {"readiness: an SDRTrunk export plays first", {PB_META_MBE, PB_GOOD_MBE, PB_GOOD_AMB}, 3, 1, 1, 3},
    };

    for (size_t i = 0; i < sizeof k_lists / sizeof k_lists[0]; i++) {
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            rc |= expect_true("readiness: run allocated", 0);
            break;
        }
        char log[DSD_TEST_PATH_MAX * 2];
        DSD_SNPRINTF(log, sizeof log, "%s%cready%zu.log", f.dir, dsd_test_path_sep(), i);
        DSD_SNPRINTF(run.opts->frame_log_file, sizeof run.opts->frame_log_file, "%s", log);
        DSD_MEMSET(&g_ready, 0, sizeof g_ready);
        g_ready.answer = DSD_MBE_PLAY_PROCEED;
        rc |= expect_int(k_lists[i].label, pb_play_ready(&run, &f, k_lists[i].idx, k_lists[i].n), k_lists[i].failed);
        dsd_frame_log_close(run.opts);
        rc |= expect_int(k_lists[i].label, g_ready.calls, k_lists[i].calls);
        rc |= expect_int(k_lists[i].label, count_in_file(log, "FRAME "), k_lists[i].frames);
        rc |= expect_true(k_lists[i].label, g_ready.calls == 0 || g_ready.context_ok);
        rc |= expect_true(k_lists[i].label, !g_ready.committed_at_call && !g_ready.processing_at_call);
        rc |= expect_true(k_lists[i].label, dsd_exitflag_load() == 0);
        (void)dsd_remove_file(log);
        sdrtrunk_run_close(&run);
    }
    /* A Stop in an export's check pass ends it, and the list, before its commit boundary: not asked. */
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) == 0) {
        DSD_MEMSET(&g_ready, 0, sizeof g_ready);
        DSD_MEMSET(&g_check_polls, 0, sizeof g_check_polls);
        g_check_polls.stop_at = 0U;
        dsd_sdrtrunk_test_set_check_hook(check_poll_hook);
        const int idx[2] = {PB_GOOD_MBE, PB_GOOD_AMB};
        rc |= expect_int("readiness: stopped in the check", pb_play_ready(&run, &f, idx, 2), 0);
        dsd_sdrtrunk_test_set_check_hook(NULL);
        dsd_exitflag_store(0);
        rc |= expect_int("readiness: not asked for a stopped file", g_ready.calls, 0);
        sdrtrunk_run_close(&run);
    }
    remove_dir_tree(f.dir);
    return rc;
}

/* Readiness that answers stopped, with the exit flag raised (a Stop) or not (a run that declined): the first playable
   file, raw or an export, ends stopped with nothing of it committed -- no "playing" line, the earlier file's identity,
   type and call left as they were, no frame logged, the processed-input mark clear -- no file fails, the list ends and
   the exit flag is left set. */
static int
test_playback_readiness_stopped_commits_nothing(void) {
    pb_files f;
    int rc = expect_int("readiness stopped: files written", pb_files_open(&f), 0);
    if (rc != 0) {
        remove_dir_tree(f.dir);
        return rc;
    }
    for (int row = 0; row < 4; row++) {
        const int first = row < 2 ? PB_GOOD_AMB : PB_GOOD_MBE;
        char tag[160];
        DSD_SNPRINTF(tag, sizeof tag, "readiness stopped: %s, %s", row < 2 ? "raw" : "export",
                     row % 2 == 0 ? "Stop" : "declined");
        sdrtrunk_run run;
        if (sdrtrunk_run_open(&run) != 0) {
            rc |= expect_true(tag, 0);
            break;
        }
        char log[DSD_TEST_PATH_MAX * 2];
        DSD_SNPRINTF(log, sizeof log, "%s%cstopped%d.log", f.dir, dsd_test_path_sep(), row);
        DSD_SNPRINTF(run.opts->frame_log_file, sizeof run.opts->frame_log_file, "%s", log);
        const dsd_call_observation earlier = {
            .protocol = DSD_SYNC_DMR_BS_DATA_POS,
            .slot = 0U,
            .kind = DSD_CALL_KIND_GROUP_VOICE,
            .ota_target_id = 77U,
            .policy_target_id = 77U,
        };
        (void)dsd_call_state_observe(run.state, &earlier, DSD_CALL_BOUNDARY_BEGIN);
        dsd_call_snapshot before;
        DSD_MEMSET(&before, 0, sizeof before);
        (void)dsd_call_state_get(run.state, 0U, &before);
        DSD_MEMSET(&g_ready, 0, sizeof g_ready);
        g_ready.answer = DSD_MBE_PLAY_STOPPED;
        g_ready.raise_stop = row % 2 == 0;
        dsd_test_capture_stderr cap;
        const int captured = dsd_test_capture_stderr_begin(&cap, "dsdneo_ready_stopped") == 0;
        const int idx[2] = {first, PB_GOOD_AMB};
        const int failed = pb_play_ready(&run, &f, idx, 2);
        char err[4096] = {0};
        if (captured) {
            (void)dsd_test_capture_stderr_end(&cap);
            (void)dsd_test_capture_stderr_read(&cap, err, sizeof err);
        }
        const int stop_left = dsd_exitflag_load();
        dsd_exitflag_store(0);
        dsd_frame_log_close(run.opts);
        rc |= expect_int(tag, failed, 0);
        rc |= expect_int(tag, g_ready.calls, 1);
        rc |= expect_true(tag, captured && strstr(err, " playing ") == NULL);
        rc |= expect_true(tag, strcmp(run.opts->mbe_in_file, "earlier.amb") == 0 && run.opts->mbe_in_f == NULL
                                   && run.state->mbe_file_type == 2);
        rc |= expect_true(tag, !dsd_input_processing_started() && count_in_file(log, "FRAME ") == 0);
        dsd_call_snapshot after;
        DSD_MEMSET(&after, 0, sizeof after);
        (void)dsd_call_state_get(run.state, 0U, &after);
        rc |= expect_true(tag, after.epoch == before.epoch && after.phase == DSD_CALL_PHASE_ACTIVE
                                   && after.ota_target_id == 77U);
        rc |= expect_int(tag, stop_left, 1);
        (void)dsd_remove_file(log);
        sdrtrunk_run_close(&run);
    }
    remove_dir_tree(f.dir);
    return rc;
}

/* A static WAV that readiness opens (as the engine's activation does at the first file that plays) takes the audio of
   every file after it, not only its header: whether playback writes it is read after readiness. */
static int
test_playback_readiness_static_wav_takes_audio(void) {
    pb_files f;
    int rc = expect_int("readiness static WAV: files written", pb_files_open(&f), 0);
    /* Static: g_ready keeps the path at file scope. */
    static char wav[DSD_TEST_PATH_MAX * 2];
    sdrtrunk_run run;
    if (rc != 0 || dsd_test_path_join(wav, sizeof wav, f.dir, "static.wav") != 0 || sdrtrunk_run_open(&run) != 0) {
        remove_dir_tree(f.dir);
        return expect_true("readiness static WAV: set up", 0);
    }
    DSD_MEMSET(&g_ready, 0, sizeof g_ready);
    g_ready.answer = DSD_MBE_PLAY_PROCEED;
    g_ready.static_wav = wav;
    const int idx[2] = {PB_GOOD_AMB, PB_GOOD_AMB};
    rc |= expect_int("readiness static WAV: both files play", pb_play_ready(&run, &f, idx, 2), 0);
    rc |= expect_int("readiness static WAV: asked once", g_ready.calls, 1);
    rc |= expect_true("readiness static WAV: opened", run.opts->wav_out_f != NULL);
    if (run.opts->wav_out_f != NULL) {
        (void)sf_close(run.opts->wav_out_f);
        run.opts->wav_out_f = NULL;
    }
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof info);
    SNDFILE* written = sf_open(wav, SFM_READ, &info);
    rc |= expect_true("readiness static WAV: readable", written != NULL);
    if (written != NULL) {
        /* Two frames from each file, 160 samples each at 8 kHz. */
        rc |= expect_true("readiness static WAV: holds the audio of both files", info.frames == (sf_count_t)4 * 160);
        (void)sf_close(written);
    }
    sdrtrunk_run_close(&run);
    remove_dir_tree(f.dir);
    return rc;
}

/* The documented limit (C7): a Stop that comes after an export commits and before its first frame plays -- here
   raised by the malformed-frame warning in front of its good frame -- ends the file as the walk always has: STOPPED,
   no failure, no frame played, and the earlier call ended. */
static int
test_sdrtrunk_json_stop_after_the_commit(void) {
    static const char json[] = GOLDEN_DMR("\"version\":2,\"frames\":[{\"hex\":\"00zz\"},{\"hex\":" F18 "}]");
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        return expect_true("stop after the commit: allocated", 0);
    }
    const dsd_call_observation earlier = {
        .protocol = DSD_SYNC_DMR_BS_DATA_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 77U,
        .policy_target_id = 77U,
    };
    (void)dsd_call_state_observe(run.state, &earlier, DSD_CALL_BOUNDARY_BEGIN);
    dsd_call_snapshot before;
    DSD_MEMSET(&before, 0, sizeof before);
    (void)dsd_call_state_get(run.state, 0U, &before);
    g_tap_stops = 0;
    g_tap_stop_on = "Skipping malformed SDRTrunk MBE voice frame";
    dsd_mbe_file_result result;
    int rc = play_sdrtrunk_json(json, run.opts, run.state, &result);
    g_tap_stop_on = NULL;
    dsd_exitflag_store(0);
    rc |= expect_int("stop after the commit: the warning raised it", g_tap_stops, 1);
    rc |= expect_int("stop after the commit: stopped", (int)result.outcome, DSD_MBE_FILE_STOPPED);
    rc |= expect_true("stop after the commit: not a failure", !dsd_mbe_file_outcome_failed(result.outcome));
    rc |= expect_true("stop after the commit: no frame played", result.frames_played == 0U);
    dsd_call_snapshot after;
    DSD_MEMSET(&after, 0, sizeof after);
    (void)dsd_call_state_get(run.state, 0U, &after);
    rc |=
        expect_true("stop after the commit: the earlier call ended",
                    after.epoch != before.epoch || after.phase != DSD_CALL_PHASE_ACTIVE || after.ota_target_id != 77U);
    sdrtrunk_run_close(&run);
    return rc;
}

/* The lost-frame comparison with the lost frame first (T17): the frames after it decrypt with their own bits, as in the
   call played whole. P25 Phase 1 v1 and v2 RC4, DMR RC4, NXDN DES-OFB, and DMR AES-128 from its late-entry MI. */
static int
test_sdrtrunk_json_lost_frame_at_zero(void) {
    InitAllFecFunction();

    static const struct {
        const char* label;
        const char* head;
        size_t digits;
        size_t record;
        int dmr_keys;
    } k_cases[] = {
        {"P25 Phase 1 v2 RC4",
         "{\"version\":\"2\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"to\":\"1\",\"from\":\"2\","
         "\"encrypted\":\"true\",\"encryption_algorithm\":\"170\",\"encryption_key_id\":\"7\","
         "\"encryption_mi\":\"0011223344556677\",\"frames\":[",
         36, 13, 0},
        {"P25 Phase 1 v1 RC4",
         "{\"version\":\"1\",\"protocol\":\"APCO25-PHASE1\",\"call_type\":\"GROUP\",\"to\":\"1\",\"from\":\"2\","
         "\"encrypted\":\"true\",\"encryption_algorithm\":\"170\",\"encryption_key_id\":\"7\","
         "\"encryption_mi\":\"0011223344556677\",\"frames\":[",
         36, 13, 0},
        {"DMR RC4",
         "{\"version\":\"2\",\"protocol\":\"DMR\",\"call_type\":\"GROUP\",\"to\":\"1\",\"from\":\"2\","
         "\"encrypted\":\"true\",\"encryption_algorithm\":\"33\",\"encryption_key_id\":\"123\","
         "\"encryption_mi\":\"001122334455667788\",\"frames\":[",
         18, 8, 1},
    };

    int rc = 0;
    for (size_t c = 0; c < sizeof k_cases / sizeof k_cases[0]; c++) {
        rc |= lost_frame_case_at(k_cases[c].label, k_cases[c].head, k_cases[c].digits, k_cases[c].record,
                                 k_cases[c].dmr_keys, NULL, 0);
    }

    dsd_state* nxdn = nxdn_replay_test_state(2);
    if (!nxdn) {
        return 1;
    }
    char json[8000];
    size_t off = (size_t)DSD_SNPRINTF(json, sizeof json,
                                      "{\"protocol\":\"NXDN\",\"version\":2,\"encrypted\":true,"
                                      "\"encryption_algorithm\":2,\"encryption_key_id\":1,"
                                      "\"encryption_mi\":\"ABCDEF1234567890\",\"frames\":[");
    for (size_t i = 0; i < 32U && off < sizeof json; i++) {
        off += (size_t)DSD_SNPRINTF(json + off, sizeof json - off, "%s{", i ? "," : "");
        if (i % 4U == 0U) {
            off += (size_t)DSD_SNPRINTF(json + off, sizeof json - off, "\"tag\":\"SACCH %u\",",
                                        (unsigned)((i / 4U) % 4U + 1U));
        }
        off += (size_t)DSD_SNPRINTF(json + off, sizeof json - off, "\"hex\":\"%s\"}",
                                    i == 0U ? "ZZZZZZZZZZZZZZZZZZ" : nxdn_des_ofb_frames[i]);
    }
    if (off < sizeof json) {
        (void)DSD_SNPRINTF(json + off, sizeof json - off, "]}");
    }
    unsigned char records[32U * 8U];
    size_t size = 0;
    rc |=
        capture_sdrtrunk_replay_records("lost frame at zero: NXDN DES-OFB", json, nxdn, records, sizeof records, &size);
    rc |= expect_nxdn_tone_records(records, size, 31U);
    dsd_state_ext_free_all(nxdn);
    free(nxdn);

    /* DMR AES-128, its MI and algorithm named: the superframe's first frame lost, the next three decrypt to theirs. */
    static const unsigned char k_plain[3][7] = {{0xE8, 0x10, 0xDF, 0x89, 0xE7, 0x77, 0x01},
                                                {0xF8, 0x28, 0xF0, 0x51, 0x8C, 0xCA, 0x00},
                                                {0xF8, 0x2B, 0x06, 0x5E, 0x04, 0x7D, 0x00}};
    dsd_state* aes = (dsd_state*)calloc(1, sizeof *aes);
    if (aes == NULL) {
        return 1;
    }
    static const unsigned k_offsets[4] = {0, 0x101, 0x201, 0x301};
    static const unsigned long long k_key[4] = {0ULL, 0xBCDEFA1234567890ULL, 0ULL, 0ULL};
    aes->keyloader = 1;
    aes->K1 = k_key[0];
    aes->K2 = k_key[1];
    aes->K3 = k_key[2];
    aes->K4 = k_key[3];
    for (unsigned k = 0; k < 4U; k++) {
        aes->rkey_array[2U + k_offsets[k]] = k_key[k];
        aes->rkey_array_loaded[2U + k_offsets[k]] = 1;
    }
    off = (size_t)DSD_SNPRINTF(
        json, sizeof json,
        "{\"protocol\":\"DMR\",\"version\":2,\"encrypted\":true,\"encryption_mi\":\"AA6A4E7F\","
        "\"encryption_algorithm\":36,\"encryption_key_id\":2,\"frames\":[{\"hex\":\"ZZZZZZZZZZZZZZZZZZ\"}");
    for (size_t i = 37; i < 40U; i++) {
        off += (size_t)DSD_SNPRINTF(json + off, sizeof json - off, ",{\"hex\":\"%s\"}", dmr_aes128_capture[i]);
    }
    (void)DSD_SNPRINTF(json + off, sizeof json - off, "]}");
    unsigned char aes_records[3U * 8U];
    rc |= capture_sdrtrunk_replay_records("lost frame at zero: DMR AES-128", json, aes, aes_records, sizeof aes_records,
                                          &size);
    rc |= expect_true("lost frame at zero: DMR AES-128 plays the three after it", size == sizeof aes_records);
    for (size_t i = 0; i < 3U && size == sizeof aes_records; i++) {
        rc |= expect_true("lost frame at zero: DMR AES-128 frames with their own bits",
                          ambe_capture_payload_is(aes_records + i * 8U + 1U, k_plain[i], DSD_MBE_AMB_TAIL_MARKED));
    }
    dsd_state_ext_free_all(aes);
    free(aes);
    return rc;
}

/* A playable export whose first record's protocol has no frame captures only the later protocol's frame (control):
   the capture is created by the first frame recorded under a protocol. */
static int
test_sdrtrunk_json_capture_waits_for_a_later_protocols_frame(void) {
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "dsdneo_sdrtrunk_later_capture")) {
        return expect_true("later capture: temp folder", 0);
    }
    sdrtrunk_run run;
    if (sdrtrunk_run_open(&run) != 0) {
        remove_dir_tree(dir);
        return expect_true("later capture: allocated", 0);
    }
    DSD_SNPRINTF(run.opts->mbe_out_dir, sizeof run.opts->mbe_out_dir, "%s%c", dir, dsd_test_path_sep());
    int rc = play_sdrtrunk_json_frames(
        "later capture: the DMR frame plays",
        "{\"protocol\":\"APCO25-PHASE1\",\"frames\":[]}\n{\"protocol\":\"DMR\",\"frames\":[{\"hex\":" F18 "}]}",
        run.opts, run.state, 1U);
    if (run.opts->mbe_out_f != NULL) {
        closeMbeOutFile(run.opts, run.state);
    }
    rc |= expect_int("later capture: one AMBE capture", count_capture_files(dir, ".amb", NULL), 1);
    rc |= expect_int("later capture: no IMBE capture", count_capture_files(dir, ".imc", NULL), 0);
    sdrtrunk_run_close(&run);
    remove_dir_tree(dir);
    return rc;
}

int
main(void) {
    int rc = 0;
    dsd_neo_log_set_tap(playback_log_tap, NULL);

    rc |= test_imbe_save_read_roundtrip();
    rc |= test_ambe_save_read_roundtrip_and_slot2();
    rc |= test_ambe_result_records_carry_the_decode();
    rc |= test_imbe_context_records();
    rc |= test_bit_packing_helpers_roundtrip();
    rc |= test_ambe_pack_unpack_49_bits_roundtrip();
    rc |= test_parse_raw_user_string_guards_and_bounds();
    rc |= test_sdrtrunk_json_capture_records_carry_the_decode();
    rc |= test_sdrtrunk_json_metadata_protocols_and_time();
    rc |= test_sdrtrunk_json_p25_special_source();
    rc |= test_sdrtrunk_json_dmr_has_no_colour_code();
    rc |= test_sdrtrunk_json_encryption_metadata_updates_payload_state();
    rc |= test_sdrtrunk_json_dmr_tg_key_map_overrides_signaled_kid();
    rc |= test_sdrtrunk_json_dmr_tg_key_map_settles_regardless_of_algorithm_order();
    rc |= test_sdrtrunk_json_dmr_tg_key_map_keys_forced_algid_keystream();
    rc |= test_sdrtrunk_forced_rc4_reports_no_keystream_without_an_iv();
    rc |= test_sdrtrunk_json_private_call_never_keeps_a_map_row();
    rc |= test_sdrtrunk_json_without_map_row_keeps_target_keyed_lookup();
    rc |= test_sdrtrunk_json_imported_zero_key_is_a_key();
    rc |= test_sdrtrunk_json_incomplete_aes_key_refused();
    rc |= test_sdrtrunk_json_p25_replay_keyloader_uses_full_width_key_id();
    rc |= test_sdrtrunk_json_dmr_replay_oversized_key_id_keeps_full_width();
    rc |= test_sdrtrunk_json_dmr_replay_oversized_key_id_ignores_a_matching_map_row();
    rc |= test_sdrtrunk_json_p25p2_encryption_metadata_updates_event();
    rc |= test_sdrtrunk_json_invalid_numeric_fields_reset_to_zero();
    rc |= test_sdrtrunk_json_time_is_the_first_valid_frame();
    rc |= test_sdrtrunk_json_words_in_values_are_not_keys();
    rc |= test_sdrtrunk_json_time_is_each_calls_own();
    rc |= test_sdrtrunk_json_call_keeps_its_frames_crypto();
    rc |= test_sdrtrunk_json_key_id_is_what_the_recording_names();
    rc |= test_sdrtrunk_json_protocol_token_alone_creates_no_capture();
    rc |= test_sdrtrunk_json_second_protocol_gets_its_own_capture();
    rc |= test_sdrtrunk_json_hex_voice_writes_unencrypted_mbe_records();
    rc |= test_sdrtrunk_json_voice_wav_is_pcm16_scale();
    rc |= test_sdrtrunk_json_withheld_frames_run_the_voice_chain();
    rc |= test_sdrtrunk_json_wav_honors_talkgroup_policy();
    rc |= test_sdrtrunk_json_mbe_capture_honors_talkgroup_policy();
    rc |= test_sdrtrunk_json_hex_voice_blocks_encrypted_without_keystream();
    rc |= test_sdrtrunk_json_encrypted_keystreams_write_voice_records();
    rc |= test_sdrtrunk_nxdn_published_voice_vectors();
    rc |= test_sdrtrunk_nxdn_missing_context_and_sacch_alignment();
    rc |= test_sdrtrunk_json_lost_frame_keeps_the_keystream_place();
    rc |= test_sdrtrunk_json_stop_during_the_read();
    rc |= test_sdrtrunk_json_stop_during_the_shape_check();
    rc |= test_sdrtrunk_json_stop_in_a_long_span();
    rc |= test_sdrtrunk_json_playlist_stop_during_the_shape_check();
    rc |= test_sdrtrunk_json_refused_file_leaves_the_earlier_call();
    rc |= test_sdrtrunk_dmr_capture_and_late_entry();
    rc |= test_sdrtrunk_json_dmr_aes_incomplete_late_entry_mi();
    rc |= test_sdrtrunk_json_tells_the_chain_each_frame();
    rc |= test_play_mbe_files_tell_the_chain_each_frame();
    rc |= test_play_mbe_files_start_each_file_at_the_start_gain();
    rc |= test_mbe_out_write_creates_slot_files_and_closes();
    rc |= test_mbe_out_folder_with_separator_is_not_doubled();
    rc |= test_mbe_out_refuses_unconfirmed_and_carrier_crossing_frames();
    rc |= test_mbe_out_rotates_on_owner_and_format();
    rc |= test_mbe_out_attached_handle_is_written_as_is();
    rc |= test_mbe_out_attached_handle_retires_the_other_slot();
    rc |= test_mbe_out_failed_creation_is_throttled_and_logged_once();
    rc |= test_mbe_out_close_protocol_closes_only_its_own();
    rc |= test_truncated_reads_fail();
    rc |= test_open_mbe_in_file_classifies_cookies();
    rc |= test_open_mbe_in_file_accepts_sdrtrunk_extension();
    rc |= test_open_mbe_in_file_rejects_short_cookie_without_handle();
    rc |= test_symbol_capture_open_writes_expected_headers();
    rc |= test_symbol_capture_auto_rotation_reopens_and_logs_event();
    rc |= test_wav_output_helpers_create_temp_and_raw_files();
    rc |= test_close_and_rename_wav_removes_header_only_files();
    rc |= test_close_and_rename_wav_preserves_nonempty_event_file();
    rc |= test_close_and_rename_wav_numeric_and_failure_paths();
    rc |= test_close_and_rename_wav_names_each_party();
    rc |= test_close_and_rename_wav_exports_rdio_sidecar();
    rc |= test_close_and_rename_wav_replaces_unsafe_identity_characters();
    rc |= test_close_and_rename_wav_names_each_endpoint();
    rc |= test_close_and_rename_wav_stream_off_skips_export();
    rc |= test_close_and_rename_wav_names_an_nfm_recording();
    /* Issue #1037 part 2: the outcome of a played file. */
    rc |= test_mbe_file_read_record_tells_the_ends_apart();
    rc |= test_playback_file_outcomes();
    rc |= test_sdrtrunk_json_member_golden();
    rc |= test_playback_unplayable_file_changes_nothing();
    rc |= test_sdrtrunk_json_check_pass_stops();
    rc |= test_sdrtrunk_json_stop_after_the_commit();
    rc |= test_playback_readiness_asked_once();
    rc |= test_playback_readiness_stopped_commits_nothing();
    rc |= test_playback_readiness_static_wav_takes_audio();
    rc |= test_sdrtrunk_json_lost_frame_at_zero();
    rc |= test_sdrtrunk_json_capture_waits_for_a_later_protocols_frame();

    if (rc == 0) {
        printf("CORE_MBE_FILE_IO: OK\n");
    }
    return rc;
}

// NOLINTEND(bugprone-unsafe-functions,cert-msc24-c,cert-msc33-c,clang-analyzer-optin.performance.Padding,clang-analyzer-unix.Errno,clang-analyzer-unix.Stream)
