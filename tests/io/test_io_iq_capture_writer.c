// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(clang-analyzer-optin.core.EnumCastOutOfRange)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/iq_replay.h>
#include <dsd-neo/platform/atomic_compat.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/threading.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <errno.h>
#include <inttypes.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/io/iq_types.h"
#include "locale_test_support.h"
#include "test_support.h"

#if DSD_PLATFORM_WIN_NATIVE
#include <direct.h>
#else
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

static int
expect_true(const char* label, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        return 1;
    }
    return 0;
}

static int
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got=%d want=%d\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
expect_u64(const char* label, uint64_t got, uint64_t want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "FAIL: %s: got=%" PRIu64 " want=%" PRIu64 "\n", label, got, want);
        return 1;
    }
    return 0;
}

static int
mk_temp_dir(char* out_dir, size_t out_dir_size) {
    if (!out_dir || out_dir_size == 0) {
        return -1;
    }
    if (!dsd_test_mkdtemp(out_dir, out_dir_size, "dsdneo_iq_capture_writer")) {
        return -1;
    }
    return 0;
}

static int
path_join(char* out, size_t out_size, const char* a, const char* b) {
    return dsd_test_path_join(out, out_size, a, b);
}

/*
 * Remove a capture's files, and its temp directory once it is empty.
 *
 * Every test here calls mk_temp_dir, so without this each run leaves another
 * mkdtemp directory (and its .iq payload) behind in the build tree. Pass a NULL
 * dir when a test writes several captures into one directory and only the last
 * call should try to remove it.
 */
static void
cleanup_capture(const char* dir, const char* data_path, const char* metadata_path) {
    if (data_path && data_path[0] != '\0') {
        (void)remove(data_path);
    }
    if (metadata_path && metadata_path[0] != '\0') {
        (void)remove(metadata_path);
    }
    if (dir && dir[0] != '\0') {
#if DSD_PLATFORM_WIN_NATIVE
        (void)_rmdir(dir);
#else
        (void)rmdir(dir);
#endif
    }
}

static int
read_file_all(const char* path, uint8_t* out, size_t out_cap, size_t* out_n) {
    if (!path || !out || !out_n) {
        return -1;
    }
    FILE* fp = fopen(path, "rb");
    if (!fp) {
        return -1;
    }
    size_t n = fread(out, 1, out_cap, fp);
    fclose(fp);
    *out_n = n;
    return 0;
}

static int g_size_limit_calls;
static uint64_t g_size_limit_max_bytes;

static void
count_size_limit(void* user, uint64_t max_bytes) {
    (void)user;
    g_size_limit_calls++;
    g_size_limit_max_bytes = max_bytes;
}

static void
fill_base_capture_cfg(dsd_iq_capture_config* cfg, const char* data_path, const char* metadata_path,
                      dsd_iq_sample_format fmt) {
    DSD_MEMSET(cfg, 0, sizeof(*cfg));
    DSD_SNPRINTF(cfg->data_path, sizeof(cfg->data_path), "%s", data_path);
    DSD_SNPRINTF(cfg->metadata_path, sizeof(cfg->metadata_path), "%s", metadata_path);
    cfg->format = fmt;
    DSD_SNPRINTF(cfg->capture_stage, sizeof(cfg->capture_stage), "%s", "post_mute_pre_widen");
    cfg->sample_rate_hz = 1536000;
    cfg->center_frequency_hz = 851375000ULL;
    cfg->capture_center_frequency_hz = 851759000ULL;
    cfg->ppm = 0;
    cfg->tuner_gain_tenth_db = 270;
    cfg->rtl_dsp_bw_khz = 48;
    cfg->base_decimation = 32;
    cfg->post_downsample = 1;
    cfg->demod_rate_hz = 48000;
    cfg->offset_tuning_enabled = 0;
    cfg->fs4_shift_enabled = 1;
    cfg->combine_rotate_enabled = 1;
    cfg->muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg->source_backend, sizeof(cfg->source_backend), "%s", "rtl");
    DSD_SNPRINTF(cfg->source_args, sizeof(cfg->source_args), "%s", "dev=0");
}

static int
test_submit_small_blocks_and_contents(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "small.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "small.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 8;
    cfg.queue_block_count = 4;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    {
        uint8_t b1[4] = {1, 2, 3, 4};
        uint8_t b2[4] = {5, 6, 7, 8};
        rc |= expect_int("submit b1", dsd_iq_capture_submit(writer, b1, sizeof(b1)), DSD_IQ_OK);
        rc |= expect_int("submit b2", dsd_iq_capture_submit(writer, b2, sizeof(b2)), DSD_IQ_OK);
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        uint8_t got[32];
        size_t got_n = 0;
        uint8_t want[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        rc |= expect_int("read file", read_file_all(data_path, got, sizeof(got), &got_n), 0);
        rc |= expect_u64("small file bytes", got_n, 8);
        rc |= expect_true("small file payload", got_n == sizeof(want) && memcmp(got, want, sizeof(want)) == 0);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_max_bytes_alignment_cu8_and_cf32(void) {
    int rc = 0;
    char dir[256];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }

    {
        char data_path[512];
        char metadata_path[512];
        path_join(data_path, sizeof(data_path), dir, "max_cu8.iq");
        path_join(metadata_path, sizeof(metadata_path), dir, "max_cu8.iq.json");

        dsd_iq_capture_config cfg;
        fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
        cfg.max_bytes = 5; /* should align down to 4 */
        cfg.queue_block_bytes = 4;
        cfg.queue_block_count = 2;

        dsd_iq_capture_writer* writer = NULL;
        rc |= expect_int("open cu8", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
        if (!writer) {
            cleanup_capture(dir, data_path, metadata_path);
            return rc;
        }

        uint8_t payload[8] = {0, 1, 2, 3, 4, 5, 6, 7};
        rc |= expect_int("submit cu8", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);

        dsd_stat_t st;
        rc |= expect_true("stat cu8", dsd_stat_path(data_path, &st) == 0);
        if (dsd_stat_path(data_path, &st) == 0) {
            rc |= expect_u64("cu8 max aligned bytes", (uint64_t)st.st_size, 4);
        }
        cleanup_capture(NULL, data_path, metadata_path);
    }

    {
        char data_path[512];
        char metadata_path[512];
        path_join(data_path, sizeof(data_path), dir, "max_cf32.iq");
        path_join(metadata_path, sizeof(metadata_path), dir, "max_cf32.iq.json");

        dsd_iq_capture_config cfg;
        fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CF32);
        DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_driver_cf32_pre_ring");
        cfg.max_bytes = 11; /* should align down to 8 */
        cfg.queue_block_bytes = 8;
        cfg.queue_block_count = 2;

        dsd_iq_capture_writer* writer = NULL;
        rc |= expect_int("open cf32", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
        if (!writer) {
            cleanup_capture(dir, data_path, metadata_path);
            return rc;
        }

        uint8_t payload[16] = {0};
        rc |= expect_int("submit cf32", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);

        dsd_stat_t st;
        rc |= expect_true("stat cf32", dsd_stat_path(data_path, &st) == 0);
        if (dsd_stat_path(data_path, &st) == 0) {
            rc |= expect_u64("cf32 max aligned bytes", (uint64_t)st.st_size, 8);
        }
        cleanup_capture(dir, data_path, metadata_path);
    }

    return rc;
}

static int
test_odd_cu8_preserves_iq_alignment(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "odd.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "odd.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 2;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open odd", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    {
        uint8_t a[1] = {10};
        uint8_t b[3] = {11, 12, 13};
        rc |= expect_int("submit odd a", dsd_iq_capture_submit(writer, a, sizeof(a)), DSD_IQ_OK);
        rc |= expect_int("submit odd b", dsd_iq_capture_submit(writer, b, sizeof(b)), DSD_IQ_OK);
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        dsd_stat_t st;
        rc |= expect_true("stat odd", dsd_stat_path(data_path, &st) == 0);
        if (dsd_stat_path(data_path, &st) == 0) {
            rc |= expect_true("odd file aligned to iq pair", (((uint64_t)st.st_size) % 2ULL) == 0ULL);
        }
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/*
 * A burst of submissions far smaller than one queue block must be packed into
 * blocks rather than consuming a block each. The burst is an exact multiple of
 * the block size, so every block is published by the fill path; the close-time
 * flush of a partial block is covered by test_partial_trailing_block_is_flushed.
 *
 * The assertion is timing-independent: with packing, a burst no larger than the
 * whole pool (block_bytes * block_count) can always be staged even if the writer
 * thread never runs, so zero drops is guaranteed. Before packing, each of the
 * 1024 submissions claimed a whole block from a 4-block pool, which made real
 * captures drop roughly half of a 3 MB/s RTL stream.
 */
static int
test_small_submissions_pack_into_blocks(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    enum { kBlockBytes = 4096, kBlockCount = 4, kChunk = 16 };

    enum { kTotal = kBlockBytes * kBlockCount };

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "packed.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "packed.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = kBlockBytes;
    cfg.queue_block_count = kBlockCount;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open packed", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    static uint8_t expected[kTotal];
    for (size_t i = 0; i < (size_t)kTotal; i++) {
        expected[i] = (uint8_t)(i & 0xFFU);
    }
    for (size_t off = 0; off < (size_t)kTotal; off += (size_t)kChunk) {
        if (dsd_iq_capture_submit(writer, expected + off, (size_t)kChunk) != DSD_IQ_OK) {
            rc |= expect_true("submit packed chunk", 0);
            break;
        }
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        static uint8_t got[kTotal + 64];
        size_t got_n = 0;
        rc |= expect_int("read packed file", read_file_all(data_path, got, sizeof(got), &got_n), 0);
        rc |= expect_u64("packed file bytes", got_n, (uint64_t)kTotal);
        rc |=
            expect_true("packed payload order", got_n == (size_t)kTotal && memcmp(got, expected, (size_t)kTotal) == 0);
    }

    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("packed metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                         DSD_IQ_OK);
        rc |= expect_u64("packed drops", meta.capture_drops, 0);
        rc |= expect_u64("packed drop blocks", meta.capture_drop_blocks, 0);
        rc |= expect_u64("packed data bytes", meta.data_bytes, (uint64_t)kTotal);
        dsd_iq_replay_config_clear(&meta);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/*
 * Hitting --iq-capture-max-mb is not data loss, so it must not inflate
 * capture_drops. A capped capture that reports drops reads as corrupt, and the
 * warning callback firing for the rest of the run hides real writer overruns.
 */
static int
test_size_limit_is_not_counted_as_drops(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "capped.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "capped.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.max_bytes = 64;
    cfg.queue_block_bytes = 4096;
    cfg.queue_block_count = 4;
    g_size_limit_calls = 0;
    g_size_limit_max_bytes = 0;
    cfg.size_limit_cb = count_size_limit;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open capped", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    {
        /* Far more than the cap, submitted the way a dongle does: many small runs. */
        uint8_t payload[256];
        DSD_MEMSET(payload, 0x5a, sizeof(payload));
        for (int i = 0; i < 64; i++) {
            rc |= expect_int("submit capped", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
        }
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        /* The capped bytes only reach the file through the close-time flush, so
         * check the file itself and not just the counter echoed into the JSON. */
        uint8_t got[256];
        size_t got_n = 0;
        rc |= expect_int("read capped file", read_file_all(data_path, got, sizeof(got), &got_n), 0);
        rc |= expect_u64("capped file bytes", got_n, 64);
    }

    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("capped metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                         DSD_IQ_OK);
        rc |= expect_u64("capped data bytes", meta.data_bytes, 64);
        rc |= expect_u64("capped drops", meta.capture_drops, 0);
        rc |= expect_u64("capped drop blocks", meta.capture_drop_blocks, 0);
        /* Zero drops is only readable as "healthy" if something else says the
         * capture ended on purpose. */
        rc |= expect_int("capped size_limit_reached", meta.size_limit_reached, 1);
        dsd_iq_replay_config_clear(&meta);
    }

    rc |= expect_int("capped size limit callback fires once", g_size_limit_calls, 1);
    rc |= expect_u64("capped size limit callback max_bytes", g_size_limit_max_bytes, 64);

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/*
 * A capture that never reaches its limit must not claim it did, and one with no
 * limit at all must report the field as false rather than omitting it.
 */
static int
test_size_limit_not_reached_reports_false(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "under_cap.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "under_cap.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.max_bytes = 4096;
    cfg.queue_block_bytes = 512;
    cfg.queue_block_count = 4;
    g_size_limit_calls = 0;
    cfg.size_limit_cb = count_size_limit;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open under cap", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    {
        uint8_t payload[64];
        DSD_MEMSET(payload, 0x11, sizeof(payload));
        rc |= expect_int("submit under cap", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("under cap metadata parse",
                         dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)), DSD_IQ_OK);
        rc |= expect_u64("under cap data bytes", meta.data_bytes, 64);
        rc |= expect_int("under cap size_limit_reached", meta.size_limit_reached, 0);
        dsd_iq_replay_config_clear(&meta);
    }

    rc |= expect_int("under cap size limit callback silent", g_size_limit_calls, 0);

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/*
 * A partial trailing SAMPLE is different from a size-limit truncation. cf32 and
 * cs16 have no carry byte, so the fragment is discarded outright and the stream
 * loses sample alignment -- that is real data loss and must stay in
 * capture_drops even though a capped capture must not.
 */
static int
test_unaligned_tail_is_counted_as_a_drop(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "unaligned.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "unaligned.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CF32);
    DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_driver_cf32_pre_ring");
    cfg.queue_block_bytes = 4096;
    cfg.queue_block_count = 2;
    /* No size limit, so the only thing that can shorten the write is alignment. */
    cfg.max_bytes = 0;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open unaligned", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    {
        uint8_t payload[12];
        DSD_MEMSET(payload, 0x3c, sizeof(payload));
        rc |= expect_int("submit unaligned", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("unaligned metadata parse",
                         dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)), DSD_IQ_OK);
        rc |= expect_u64("unaligned data bytes", meta.data_bytes, 8);
        rc |= expect_u64("unaligned drops", meta.capture_drops, 4);
        rc |= expect_u64("unaligned drop blocks", meta.capture_drop_blocks, 1);
        dsd_iq_replay_config_clear(&meta);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/*
 * The shape of every real capture: several full blocks published by the fill
 * path, then a remainder that never fills its block and only reaches the file
 * through the close-time flush. Both halves have to land, in order.
 *
 * Deterministic: kTotal is smaller than the whole pool, so the burst stages
 * even if the writer thread never runs before close.
 */
static int
test_partial_trailing_block_is_flushed(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    enum { kBlockBytes = 64, kBlockCount = 8, kChunk = 10, kTotal = 250 };

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "partial.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "partial.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = kBlockBytes;
    cfg.queue_block_count = kBlockCount;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open partial", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t payload[kTotal];
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(0xA0U ^ (i & 0xFFU));
    }
    for (size_t off = 0; off < sizeof(payload); off += (size_t)kChunk) {
        size_t n = sizeof(payload) - off;
        if (n > (size_t)kChunk) {
            n = (size_t)kChunk;
        }
        if (dsd_iq_capture_submit(writer, payload + off, n) != DSD_IQ_OK) {
            rc |= expect_true("submit partial chunk", 0);
            break;
        }
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        uint8_t got[kTotal + 64];
        size_t got_n = 0;
        rc |= expect_int("read partial file", read_file_all(data_path, got, sizeof(got), &got_n), 0);
        /* 250 = 3 full 64-byte blocks published + a 58-byte tail flushed at close. */
        rc |= expect_u64("partial file bytes", got_n, sizeof(payload));
        rc |= expect_true("partial payload", got_n == sizeof(payload) && memcmp(got, payload, sizeof(payload)) == 0);
    }

    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("partial metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                         DSD_IQ_OK);
        rc |= expect_u64("partial data bytes", meta.data_bytes, (uint64_t)sizeof(payload));
        rc |= expect_u64("partial drops", meta.capture_drops, 0);
        dsd_iq_replay_config_clear(&meta);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_queue_overflow_updates_drop_counters(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "overflow.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "overflow.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 2;
    cfg.queue_block_count = 1;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open overflow", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    {
        uint8_t payload[4096];
        DSD_MEMSET(payload, 0x7f, sizeof(payload));
        rc |= expect_int("submit overflow", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        stats.input_ring_drops = 123;
        dsd_iq_capture_close(writer, &stats);
    }

    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                         DSD_IQ_OK);
        rc |= expect_true("overflow dropped bytes > 0", meta.capture_drops > 0);
        rc |= expect_true("overflow dropped blocks > 0", meta.capture_drop_blocks > 0);
        rc |= expect_u64("final input ring drops", meta.input_ring_drops, 123);
        rc |= expect_int("contains_retunes false", meta.contains_retunes, 0);
        rc |= expect_int("capture_retune_count", (int)meta.capture_retune_count, 0);
        dsd_iq_replay_config_clear(&meta);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_retune_stats_without_events_marks_not_replayable(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "retune_stats.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "retune_stats.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open retune stats", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t payload[4] = {1, 2, 3, 4};
    rc |= expect_int("submit retune stats", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    stats.retune_count = 1;
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("retune stats metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_int("retune stats metadata remains v1", (int)meta.metadata_version, 1);
    rc |= expect_int("retune stats contains_retunes true", meta.contains_retunes, 1);
    rc |= expect_int("retune stats capture_retune_count", (int)meta.capture_retune_count, 1);
    rc |= expect_int("retune stats event_count", (int)meta.event_count, 0);
    dsd_iq_replay_config_clear(&meta);

    dsd_iq_replay_source* replay = NULL;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("retune stats replay open rejected",
                     dsd_iq_replay_open(metadata_path, &meta, &replay, err, sizeof(err)), DSD_IQ_ERR_RETUNE_REJECT);
    rc |= expect_true("retune stats replay source null", replay == NULL);
    dsd_iq_replay_config_clear(&meta);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_open_resolves_single_capture_path(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }

    path_join(data_path, sizeof(data_path), dir, "data_only.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "data_only.iq.json");
    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, "", DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open data-only path", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (writer) {
        uint8_t payload[2] = {1, 2};
        rc |= expect_int("submit data-only path", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }
    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("data-only metadata parse",
                         dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)), DSD_IQ_OK);
        rc |= expect_true("data-only metadata data_path", strcmp(meta.data_path, data_path) == 0);
        dsd_iq_replay_config_clear(&meta);
    }
    cleanup_capture(NULL, data_path, metadata_path);

    path_join(data_path, sizeof(data_path), dir, "metadata_only.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "metadata_only.iq.json");
    fill_base_capture_cfg(&cfg, "", metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;
    writer = NULL;
    rc |= expect_int("open metadata-only path", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (writer) {
        uint8_t payload[2] = {3, 4};
        rc |=
            expect_int("submit metadata-only path", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }
    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("metadata-only parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                         DSD_IQ_OK);
        rc |= expect_true("metadata-only derived data path", strcmp(meta.data_path, data_path) == 0);
        dsd_iq_replay_config_clear(&meta);
    }
    cleanup_capture(dir, data_path, metadata_path);

    fill_base_capture_cfg(&cfg, "", "", DSD_IQ_FORMAT_CU8);
    writer = NULL;
    rc |= expect_int("open rejects empty paths", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_true("empty paths leaves writer null", writer == NULL);
    return rc;
}

static int
test_rejects_unaligned_mute_event(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "bad_mute.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "bad_mute.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open bad mute", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t payload[2] = {1, 2};
    rc |= expect_int("submit bad mute", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    rc |= expect_int("reject zero-length mute", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_INVALID_ARG);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    ev.duration_bytes = 1;
    rc |= expect_int("reject unaligned mute", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_ALIGNMENT);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("bad mute metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_int("bad mute event_count", (int)meta.event_count, 0);
    dsd_iq_replay_config_clear(&meta);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_rejects_event_control_bytes_and_unknown_kind(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "bad_event_meta.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "bad_event_meta.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open bad event meta", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t payload[2] = {1, 2};
    rc |= expect_int("submit bad event meta", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    ev.duration_bytes = 2;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "bad\nreason");
    rc |= expect_int("reject mute control reason", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_INVALID_META);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_RETUNE;
    ev.center_frequency_hz = 851500000ULL;
    ev.capture_center_frequency_hz = 851884000ULL;
    ev.sample_rate_hz = cfg.sample_rate_hz;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "bad\treason");
    rc |= expect_int("reject retune control reason", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_INVALID_META);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = (dsd_iq_event_kind)99;
    rc |= expect_int("reject unknown event kind", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_INVALID_ARG);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("bad event meta metadata parse",
                     dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)), DSD_IQ_OK);
    rc |= expect_int("bad event meta event_count", (int)meta.event_count, 0);
    dsd_iq_replay_config_clear(&meta);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_rejects_unreplayable_retune_reset_events(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "bad_reconfig_events.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "bad_reconfig_events.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open bad reconfig events", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t payload[2] = {1, 2};
    rc |= expect_int("submit bad reconfig events", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_RETUNE;
    ev.capture_center_frequency_hz = 851884000ULL;
    ev.sample_rate_hz = cfg.sample_rate_hz;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "frequency");
    rc |= expect_int("reject zero retune center", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_INVALID_ARG);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_RESET;
    ev.center_frequency_hz = 851500000ULL;
    ev.capture_center_frequency_hz = 851884000ULL;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "frequency");
    rc |= expect_int("reject zero reset sample rate", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_INVALID_ARG);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_RETUNE;
    ev.center_frequency_hz = 851500000ULL;
    ev.capture_center_frequency_hz = 851884000ULL;
    ev.sample_rate_hz = cfg.sample_rate_hz / 2U;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "frequency");
    rc |=
        expect_int("reject retune sample-rate change", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_RATE_CHAIN);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("bad reconfig metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_int("bad reconfig event_count", (int)meta.event_count, 0);
    dsd_iq_replay_config_clear(&meta);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_same_offset_mute_events_merge_duration(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "mute_merge.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "mute_merge.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open mute merge", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t payload[2] = {1, 2};
    rc |= expect_int("submit mute merge", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

    /* Two MUTEs for the same reason at one offset (a retune's settle hold, block after block) merge into one. */
    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    ev.duration_bytes = 2;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "retune_mute");
    rc |= expect_int("record first merge mute", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    ev.duration_bytes = 4;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "retune_mute");
    rc |= expect_int("record second merge mute", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    /* A MUTE for another reason at the same offset stays its own event (issue #806 X12): merged into the settle MUTE,
       a driver overflow lost its reason, and the replay did not reset at the gap it marks. */
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    ev.duration_bytes = 2;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "driver_overflow");
    rc |= expect_int("record overflow mute", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("mute merge metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_int("mute merge event_count", (int)meta.event_count, 2);
    if (meta.event_count == 2) {
        rc |= expect_int("mute merge kind", (int)meta.events[0].kind, (int)DSD_IQ_EVENT_MUTE);
        rc |= expect_u64("mute merge offset", meta.events[0].byte_offset, 2);
        rc |= expect_u64("mute merge duration", meta.events[0].duration_bytes, 6);
        rc |= expect_true("mute merge reason", strcmp(meta.events[0].reason, "retune_mute") == 0);
        rc |= expect_int("overflow mute kind", (int)meta.events[1].kind, (int)DSD_IQ_EVENT_MUTE);
        rc |= expect_u64("overflow mute offset", meta.events[1].byte_offset, 2);
        rc |= expect_u64("overflow mute duration", meta.events[1].duration_bytes, 2);
        rc |= expect_true("overflow mute keeps its reason", strcmp(meta.events[1].reason, "driver_overflow") == 0);
    }
    dsd_iq_replay_config_clear(&meta);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_retune_event_orders_before_same_offset_mute(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "event_order.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "event_order.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open event order", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t payload[2] = {1, 2};
    rc |= expect_int("submit event order", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    ev.duration_bytes = 2;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "retune_reconfigure");
    rc |= expect_int("record same-offset mute", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_RETUNE;
    ev.center_frequency_hz = 851500000ULL;
    ev.capture_center_frequency_hz = 851884000ULL;
    ev.sample_rate_hz = 1536000;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "frequency");
    rc |= expect_int("record same-offset retune", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("event order metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_int("event order count", (int)meta.event_count, 2);
    if (meta.event_count == 2) {
        rc |= expect_int("retune ordered first", (int)meta.events[0].kind, (int)DSD_IQ_EVENT_RETUNE);
        rc |= expect_int("mute ordered second", (int)meta.events[1].kind, (int)DSD_IQ_EVENT_MUTE);
        rc |= expect_u64("same offset retained", meta.events[0].byte_offset, meta.events[1].byte_offset);
    }
    dsd_iq_replay_config_clear(&meta);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_event_boundary_drops_pending_cu8_carry(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "carry_event.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "carry_event.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4;
    cfg.queue_block_count = 2;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open carry event", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t one_byte[1] = {0x80};
    rc |= expect_int("submit carry byte", dsd_iq_capture_submit(writer, one_byte, sizeof(one_byte)), DSD_IQ_OK);

    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_RESET;
    ev.center_frequency_hz = cfg.center_frequency_hz;
    ev.capture_center_frequency_hz = cfg.capture_center_frequency_hz;
    ev.sample_rate_hz = cfg.sample_rate_hz;
    DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "event_boundary");
    rc |= expect_int("record carry boundary reset", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);

    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);

    dsd_stat_t st;
    rc |= expect_true("carry event data stat", dsd_stat_path(data_path, &st) == 0);
    if (dsd_stat_path(data_path, &st) == 0) {
        rc |= expect_u64("carry event writes no partial pair", (uint64_t)st.st_size, 0);
    }

    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("carry event metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_u64("carry event dropped byte", meta.capture_drops, 1);
    rc |= expect_u64("carry event drop block", meta.capture_drop_blocks, 1);
    rc |= expect_int("carry event event_count", (int)meta.event_count, 1);
    if (meta.event_count == 1) {
        rc |= expect_int("carry event kind", (int)meta.events[0].kind, (int)DSD_IQ_EVENT_RESET);
        rc |= expect_u64("carry event offset", meta.events[0].byte_offset, 0);
    }
    dsd_iq_replay_config_clear(&meta);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

static int
test_abort_removes_metadata(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "abort.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "abort.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open abort", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    {
        uint8_t payload[8] = {0};
        rc |= expect_int("submit abort", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
    }

    dsd_iq_capture_abort(writer);

    {
        dsd_stat_t st;
        rc |= expect_true("metadata removed", dsd_stat_path(metadata_path, &st) != 0);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/*
 * Packing makes a partly filled block wait for more data. On a stream that goes
 * quiet -- a muted channel, a reconfigure hold -- that wait is otherwise
 * unbounded, and everything staged is lost if the process is killed. The writer
 * thread has to age the block out on its own: no further submission, no close.
 */
static int
test_idle_partial_block_reaches_the_file_before_close(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    /* kWaitMs is a wall-clock bound, not a count of sleeps: a hosted Windows
     * runner has stalled this binary for tens of seconds, longer than the few
     * seconds 200 short sleeps came to. The wait ends as soon as the block
     * lands, so a passing run pays nothing for the headroom. */
    enum { kPayload = 8, kFlushMs = 20, kPollMs = 5, kWaitMs = 30000 };

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "idle.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "idle.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    /* A block far larger than the payload, so only the age-out can publish it. */
    cfg.queue_block_bytes = 4096;
    cfg.queue_block_count = 4;
    cfg.queue_flush_interval_ms = kFlushMs;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open idle", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    uint8_t payload[kPayload] = {1, 2, 3, 4, 5, 6, 7, 8};
    rc |= expect_int("submit idle", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

    {
        /* Poll rather than sleep once: the assertion is "it lands without any
         * further help", not "it lands within exactly one interval". */
        uint64_t size_before_close = 0;
        const uint64_t deadline_ms = dsd_time_monotonic_ms() + (uint64_t)kWaitMs;
        for (;;) {
            dsd_stat_t st;
            if (dsd_stat_path(data_path, &st) == 0 && st.st_size >= 0
                && (uint64_t)st.st_size >= (uint64_t)sizeof(payload)) {
                size_before_close = (uint64_t)st.st_size;
                break;
            }
            if (dsd_time_monotonic_ms() >= deadline_ms) {
                break;
            }
            dsd_sleep_ms(kPollMs);
        }
        rc |= expect_u64("idle block flushed while still capturing", size_before_close, sizeof(payload));
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        uint8_t got[64];
        size_t got_n = 0;
        rc |= expect_int("read idle file", read_file_all(data_path, got, sizeof(got), &got_n), 0);
        rc |= expect_u64("idle file bytes", got_n, sizeof(payload));
        rc |= expect_true("idle payload", got_n == sizeof(payload) && memcmp(got, payload, sizeof(payload)) == 0);
    }

    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("idle metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                         DSD_IQ_OK);
        /* Ageing a block out early must not look like a drop. */
        rc |= expect_u64("idle drops", meta.capture_drops, 0);
        rc |= expect_u64("idle data bytes", meta.data_bytes, sizeof(payload));
        dsd_iq_replay_config_clear(&meta);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/*
 * A submission larger than the whole pool overruns it: the producer never blocks
 * (see writer_submit_bytes), so the tail past block_bytes * block_count is
 * dropped rather than waited on. What must still hold is the bookkeeping --
 * every byte written or counted exactly once, and the file a clean prefix of the
 * submission rather than an interleaved mess.
 *
 * Deliberately not asserted: how much survives. That depends on whether the
 * writer thread got scheduled during the copy, and in practice for a 64 KiB
 * memcpy against a 1 KiB pool it does not.
 */
static int
test_submission_larger_than_pool_stays_accounted(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    enum { kBlockBytes = 512, kBlockCount = 2, kPoolBytes = kBlockBytes * kBlockCount, kTotal = 64 * 1024 };

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "oversize.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "oversize.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = kBlockBytes;
    cfg.queue_block_count = kBlockCount;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open oversize", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    static uint8_t payload[kTotal];
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)((i * 7U) & 0xFFU);
    }
    rc |= expect_int("submit oversize", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("oversize metadata parse", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                         DSD_IQ_OK);
        rc |= expect_u64("oversize bytes all accounted", meta.data_bytes + meta.capture_drops, (uint64_t)kTotal);
        rc |= expect_true("oversize keeps at least the whole pool", meta.data_bytes >= (uint64_t)kPoolBytes);

        {
            static uint8_t got[kTotal];
            size_t got_n = 0;
            rc |= expect_int("read oversize file", read_file_all(data_path, got, sizeof(got), &got_n), 0);
            rc |= expect_u64("oversize file matches data_bytes", (uint64_t)got_n, meta.data_bytes);
            rc |= expect_true("oversize file is a prefix of the submission",
                              got_n <= sizeof(payload) && memcmp(got, payload, got_n) == 0);
        }
        dsd_iq_replay_config_clear(&meta);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

#if !DSD_PLATFORM_WIN_NATIVE && defined(RLIMIT_FSIZE)
/*
 * A capture whose writes start failing part-way through -- the disk filling up
 * mid-run, reproduced here with RLIMIT_FSIZE.
 *
 * Two things used to go wrong. fwrite() is buffered, so bytes it reported as
 * written were counted into data_bytes whether or not they ever reached the
 * disk, leaving metadata that claimed a larger file than exists. And event
 * byte_offset is stamped from accepted bytes, so an event recorded after the
 * failure sat past data_bytes and made iq_replay reject the whole metadata file
 * -- taking the readable part of the capture down with it.
 */
static int
test_write_failure_is_counted_and_metadata_stays_readable(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    enum { kFileLimit = 4096, kChunk = 512, kMaxChunks = 200 };

    struct rlimit saved;
    struct rlimit capped;
    if (getrlimit(RLIMIT_FSIZE, &saved) != 0) {
        return 0; /* cannot set up the fixture; not a product failure */
    }
    if (saved.rlim_max != RLIM_INFINITY && saved.rlim_max < (rlim_t)kFileLimit) {
        return 0;
    }

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "nospace.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "nospace.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = kChunk;
    cfg.queue_block_count = 8;
    cfg.queue_flush_interval_ms = 10;

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open nospace", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }

    /* Exceeding RLIMIT_FSIZE raises SIGXFSZ as well as failing the write; the
     * metadata JSON stays well under the limit, so it is unaffected. */
    void (*saved_xfsz)(int) = signal(SIGXFSZ, SIG_IGN);
    capped = saved;
    capped.rlim_cur = (rlim_t)kFileLimit;
    if (setrlimit(RLIMIT_FSIZE, &capped) != 0) {
        (void)signal(SIGXFSZ, saved_xfsz);
        dsd_iq_capture_abort(writer);
        cleanup_capture(dir, data_path, metadata_path);
        return 0;
    }

    int submit_refused = 0;
    {
        uint8_t payload[kChunk];
        DSD_MEMSET(payload, 0x2b, sizeof(payload));
        for (int i = 0; i < kMaxChunks; i++) {
            if (dsd_iq_capture_submit(writer, payload, sizeof(payload)) != DSD_IQ_OK) {
                submit_refused = 1;
                break;
            }
            dsd_sleep_ms(1);
        }
    }
    rc |= expect_true("nospace capture stops accepting data", submit_refused);

    {
        /* Stamped from accepted bytes, so this lands past whatever reached the
         * file -- exactly the offset that used to poison the metadata. */
        dsd_iq_event ev;
        DSD_MEMSET(&ev, 0, sizeof(ev));
        ev.kind = DSD_IQ_EVENT_RESET;
        ev.center_frequency_hz = cfg.center_frequency_hz;
        ev.capture_center_frequency_hz = cfg.capture_center_frequency_hz;
        ev.sample_rate_hz = cfg.sample_rate_hz;
        DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "after_write_failure");
        rc |= expect_int("record nospace event", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);
    }

    {
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    (void)setrlimit(RLIMIT_FSIZE, &saved);
    (void)signal(SIGXFSZ, saved_xfsz);

    {
        uint64_t on_disk = 0;
        dsd_stat_t st;
        rc |= expect_true("nospace stat", dsd_stat_path(data_path, &st) == 0);
        if (dsd_stat_path(data_path, &st) == 0 && st.st_size >= 0) {
            on_disk = (uint64_t)st.st_size;
        }

        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("nospace metadata stays readable",
                         dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)), DSD_IQ_OK);
        rc |= expect_u64("nospace data_bytes matches the file", meta.data_bytes, on_disk);
        rc |= expect_true("nospace reports drops", meta.capture_drops > 0);
        rc |= expect_int("nospace event survives", (int)meta.event_count, 1);
        if (meta.event_count == 1) {
            rc |= expect_true("nospace event offset within data", meta.events[0].byte_offset <= meta.data_bytes);
        }
        dsd_iq_replay_config_clear(&meta);
    }

    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}
#endif /* !DSD_PLATFORM_WIN_NATIVE && RLIMIT_FSIZE */

/*
 * A bare --iq-capture name must land on disk as <name>.iq / <name>.iq.json, and
 * replay/--iq-info must find that sidecar from the bare name. Captures written
 * before the .iq default (<name> / <name>.json) must still resolve.
 */
static int
test_bare_name_roundtrip_and_legacy_resolution(void) {
    int rc = 0;
    char dir[256];
    char bare[512];
    char data_path[512];
    char metadata_path[512];
    char err[256];

    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(bare, sizeof(bare), dir, "mycap");

    rc |= expect_int("derive bare capture",
                     dsd_iq_capture_derive_paths(bare, data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_OK);

    {
        char want_data[512];
        char want_meta[512];
        path_join(want_data, sizeof(want_data), dir, "mycap.iq");
        path_join(want_meta, sizeof(want_meta), dir, "mycap.iq.json");
        rc |= expect_true("bare capture data path", strcmp(data_path, want_data) == 0);
        rc |= expect_true("bare capture metadata path", strcmp(metadata_path, want_meta) == 0);
    }

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);

    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("open bare capture", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }
    {
        uint8_t payload[4] = {1, 2, 3, 4};
        rc |= expect_int("submit bare capture", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
        dsd_iq_capture_final_stats stats;
        DSD_MEMSET(&stats, 0, sizeof(stats));
        dsd_iq_capture_close(writer, &stats);
    }

    /* The payload really landed under the .iq name, not the bare one. */
    {
        uint8_t got[16];
        size_t got_n = 0;
        uint8_t want[4] = {1, 2, 3, 4};
        rc |= expect_int("read .iq data file", read_file_all(data_path, got, sizeof(got), &got_n), 0);
        rc |= expect_u64("bare capture bytes", got_n, 4);
        rc |= expect_true("bare capture payload", got_n == sizeof(want) && memcmp(got, want, sizeof(want)) == 0);
        rc |= expect_true("bare name itself is not a file", read_file_all(bare, got, sizeof(got), &got_n) != 0);
    }

    /* The bare name the user typed still resolves, via the .iq.json fallback. */
    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("resolve sidecar from bare name", dsd_iq_replay_read_metadata(bare, &meta, err, sizeof(err)),
                         DSD_IQ_OK);
        rc |= expect_true("bare name resolves to .iq data", strcmp(meta.data_path, data_path) == 0);
        dsd_iq_replay_config_clear(&meta);
    }

    /* So does the data path itself. */
    {
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("resolve sidecar from data path",
                         dsd_iq_replay_read_metadata(data_path, &meta, err, sizeof(err)), DSD_IQ_OK);
        rc |= expect_true("data path resolves to .iq data", strcmp(meta.data_path, data_path) == 0);
        dsd_iq_replay_config_clear(&meta);
    }

    cleanup_capture(NULL, data_path, metadata_path);

    /* Back-compat: a pre-.iq capture pair named <name> / <name>.json. */
    {
        char legacy_data[512];
        char legacy_meta[512];
        path_join(legacy_data, sizeof(legacy_data), dir, "legacy");
        path_join(legacy_meta, sizeof(legacy_meta), dir, "legacy.json");

        dsd_iq_capture_config legacy_cfg;
        fill_base_capture_cfg(&legacy_cfg, legacy_data, legacy_meta, DSD_IQ_FORMAT_CU8);

        dsd_iq_capture_writer* legacy_writer = NULL;
        rc |= expect_int("open legacy capture", dsd_iq_capture_open(&legacy_cfg, &legacy_writer, err, sizeof(err)),
                         DSD_IQ_OK);
        if (legacy_writer) {
            uint8_t payload[4] = {5, 6, 7, 8};
            rc |= expect_int("submit legacy capture", dsd_iq_capture_submit(legacy_writer, payload, sizeof(payload)),
                             DSD_IQ_OK);
            dsd_iq_capture_final_stats stats;
            DSD_MEMSET(&stats, 0, sizeof(stats));
            dsd_iq_capture_close(legacy_writer, &stats);

            dsd_iq_replay_config meta;
            DSD_MEMSET(&meta, 0, sizeof(meta));
            rc |= expect_int("resolve legacy sidecar from bare name",
                             dsd_iq_replay_read_metadata(legacy_data, &meta, err, sizeof(err)), DSD_IQ_OK);
            rc |= expect_true("legacy bare name resolves", strcmp(meta.data_path, legacy_data) == 0);
            dsd_iq_replay_config_clear(&meta);
        }
        cleanup_capture(dir, legacy_data, legacy_meta);
    }

    return rc;
}

static int
test_public_error_contracts(void) {
    int rc = 0;
    char data_path[32];
    char metadata_path[32];
    char err[256];
    dsd_iq_capture_writer* writer = NULL;

    DSD_MEMSET(err, 0, sizeof(err));
    rc |= expect_int("derive rejects null path",
                     dsd_iq_capture_derive_paths(NULL, data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_true("derive null path sets error", err[0] != '\0');

    rc |= expect_int("derive json suffix",
                     dsd_iq_capture_derive_paths("capture.iq.json", data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive json data path", strcmp(data_path, "capture.iq") == 0);
    rc |= expect_true("derive json metadata path", strcmp(metadata_path, "capture.iq.json") == 0);

    rc |= expect_int("derive rejects empty json data",
                     dsd_iq_capture_derive_paths(".json", data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_int(
        "derive rejects tiny data buffer",
        dsd_iq_capture_derive_paths("capture.iq", data_path, 4, metadata_path, sizeof(metadata_path), err, sizeof(err)),
        DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_int(
        "derive rejects tiny metadata buffer",
        dsd_iq_capture_derive_paths("capture.iq", data_path, sizeof(data_path), metadata_path, 4, err, sizeof(err)),
        DSD_IQ_ERR_INVALID_ARG);

    /* A path with no extension gains the conventional ".iq" so a capture is
       self-describing however the name was typed. */
    rc |= expect_int("derive defaults bare name to .iq",
                     dsd_iq_capture_derive_paths("mycap", data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive bare data path", strcmp(data_path, "mycap.iq") == 0);
    rc |= expect_true("derive bare metadata path", strcmp(metadata_path, "mycap.iq.json") == 0);

    /* An extension the caller supplied is never second-guessed. */
    rc |= expect_int("derive keeps .iq",
                     dsd_iq_capture_derive_paths("mycap.iq", data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive .iq data path", strcmp(data_path, "mycap.iq") == 0);
    rc |= expect_true("derive .iq metadata path", strcmp(metadata_path, "mycap.iq.json") == 0);

    rc |= expect_int("derive keeps foreign extension",
                     dsd_iq_capture_derive_paths("mycap.cu8", data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive cu8 data path", strcmp(data_path, "mycap.cu8") == 0);
    rc |= expect_true("derive cu8 metadata path", strcmp(metadata_path, "mycap.cu8.json") == 0);

    /* A leading dot belongs to the name, not an extension. */
    rc |= expect_int("derive treats leading dot as name",
                     dsd_iq_capture_derive_paths(".hidden", data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive hidden data path", strcmp(data_path, ".hidden.iq") == 0);
    rc |= expect_true("derive hidden metadata path", strcmp(metadata_path, ".hidden.iq.json") == 0);

    /* A dot in a directory must not suppress the default on the file itself. */
    rc |= expect_int("derive ignores dotted directory",
                     dsd_iq_capture_derive_paths("caps.v2/mycap", data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive dotted dir data path", strcmp(data_path, "caps.v2/mycap.iq") == 0);
    rc |= expect_true("derive dotted dir metadata path", strcmp(metadata_path, "caps.v2/mycap.iq.json") == 0);

    /* Windows names the same sidecar case-insensitively; ".JSON" must not grow a
       second ".json". */
    rc |= expect_int("derive accepts uppercase json suffix",
                     dsd_iq_capture_derive_paths("mycap.iq.JSON", data_path, sizeof(data_path), metadata_path,
                                                 sizeof(metadata_path), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive uppercase json data path", strcmp(data_path, "mycap.iq") == 0);
    rc |= expect_true("derive uppercase json metadata path", strcmp(metadata_path, "mycap.iq.JSON") == 0);

    /* The added suffix is accounted for before the copy, not after. */
    rc |= expect_int(
        "derive rejects buffer too small for added suffix",
        dsd_iq_capture_derive_paths("mycap", data_path, 6, metadata_path, sizeof(metadata_path), err, sizeof(err)),
        DSD_IQ_ERR_INVALID_ARG);

    /* capture_open_resolve_paths passes one buffer as both input and output; both
       aliasing forms must agree with the non-aliased result. */
    char alias_data[64];
    char alias_meta[64];

    DSD_SNPRINTF(alias_data, sizeof(alias_data), "%s", "mycap");
    alias_meta[0] = '\0';
    rc |= expect_int("derive alias on data buffer",
                     dsd_iq_capture_derive_paths(alias_data, alias_data, sizeof(alias_data), alias_meta,
                                                 sizeof(alias_meta), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive alias data result", strcmp(alias_data, "mycap.iq") == 0);
    rc |= expect_true("derive alias data metadata result", strcmp(alias_meta, "mycap.iq.json") == 0);

    DSD_SNPRINTF(alias_meta, sizeof(alias_meta), "%s", "mycap.iq.json");
    alias_data[0] = '\0';
    rc |= expect_int("derive alias on metadata buffer",
                     dsd_iq_capture_derive_paths(alias_meta, alias_data, sizeof(alias_data), alias_meta,
                                                 sizeof(alias_meta), err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_true("derive alias metadata data result", strcmp(alias_data, "mycap.iq") == 0);
    rc |= expect_true("derive alias metadata result", strcmp(alias_meta, "mycap.iq.json") == 0);

    rc |= expect_int("open rejects null cfg", dsd_iq_capture_open(NULL, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_INVALID_ARG);

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, "data.iq", "data.iq.json", DSD_IQ_FORMAT_CU8);
    rc |=
        expect_int("open rejects null out", dsd_iq_capture_open(&cfg, NULL, err, sizeof(err)), DSD_IQ_ERR_INVALID_ARG);

    dsd_iq_capture_config bad;
    bad = cfg;
    bad.sample_rate_hz = 0;
    rc |= expect_int("open rejects zero sample rate", dsd_iq_capture_open(&bad, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_true("zero sample rate leaves writer null", writer == NULL);

    bad = cfg;
    bad.base_decimation = 3;
    rc |= expect_int("open rejects non-power-two base decimation", dsd_iq_capture_open(&bad, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_RATE_CHAIN);

    bad = cfg;
    bad.post_downsample = 0;
    rc |= expect_int("open rejects zero post downsample", dsd_iq_capture_open(&bad, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_RATE_CHAIN);

    bad = cfg;
    bad.demod_rate_hz = 0;
    rc |= expect_int("open rejects zero demod rate", dsd_iq_capture_open(&bad, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_RATE_CHAIN);

    bad = cfg;
    bad.demod_rate_hz = 24000;
    rc |= expect_int("open rejects inconsistent demod rate", dsd_iq_capture_open(&bad, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_RATE_CHAIN);

    bad = cfg;
    bad.format = DSD_IQ_FORMAT_UNKNOWN;
    rc |= expect_int("open rejects unsupported format", dsd_iq_capture_open(&bad, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_UNSUPPORTED_FMT);

    bad = cfg;
    bad.capture_stage[0] = '\0';
    rc |= expect_int("open rejects empty capture stage", dsd_iq_capture_open(&bad, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_INVALID_META);

    bad = cfg;
    bad.source_backend[0] = '\0';
    rc |= expect_int("open rejects empty source backend", dsd_iq_capture_open(&bad, &writer, err, sizeof(err)),
                     DSD_IQ_ERR_INVALID_META);

    return rc;
}

/* The size of the file at @p path, or -1 when it cannot be opened for reading. */
static long
file_size_or_missing(const char* path) {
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

/*
 * Issue #578: the open reports whether it opened the data file for writing, which ends what an earlier capture recorded
 * there. One that fails before that (its configuration, or a data path it cannot open for writing) leaves the path as
 * it found it, removing nothing it did not open: the recording at the data path survives an invalid configuration, and
 * a directory standing at the data path survives the failed open. One that opened the file and then failed (its
 * metadata sidecar cannot replace a directory at that path) reports the open, and removes the file it emptied.
 */
static int
test_open_reports_whether_it_opened_the_data_file(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];
    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "rec.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "rec.iq.json");
    FILE* recording = dsd_fopen_private(data_path, "wb");
    rc |= expect_true("recording written", recording != NULL);
    if (recording) {
        static const unsigned char k_recorded[512] = {0};
        rc |= expect_true("recording filled", fwrite(k_recorded, 1, sizeof k_recorded, recording) == sizeof k_recorded);
        (void)fclose(recording);
    }

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    dsd_iq_capture_writer* writer = NULL;
    int opened = -1;
    dsd_iq_capture_config bad = cfg;
    bad.sample_rate_hz = 0;
    rc |= expect_int("invalid config fails", dsd_iq_capture_open_ex(&bad, &writer, &opened, err, sizeof(err)),
                     DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_int("invalid config: not opened", opened, 0);
    rc |= expect_true("invalid config: recording intact", file_size_or_missing(data_path) == 512);

    /* A directory at the data path: the open for writing fails, and the path is not the writer's to remove. */
    char dir_data_path[512];
    char dir_metadata_path[512];
    path_join(dir_data_path, sizeof(dir_data_path), dir, "busy.iq");
    path_join(dir_metadata_path, sizeof(dir_metadata_path), dir, "busy.iq.json");
    rc |= expect_int("data path directory made", dsd_mkdir(dir_data_path, 0700), 0);
    dsd_iq_capture_config unopenable;
    fill_base_capture_cfg(&unopenable, dir_data_path, dir_metadata_path, DSD_IQ_FORMAT_CU8);
    opened = -1;
    rc |= expect_int("unopenable data path fails",
                     dsd_iq_capture_open_ex(&unopenable, &writer, &opened, err, sizeof(err)), DSD_IQ_ERR_IO);
    rc |= expect_int("unopenable data path: not opened", opened, 0);
    rc |= expect_int("unopenable data path: left as found", dsd_test_rmdir(dir_data_path), 0);

    /* A directory at the metadata path: the data file was opened, emptying the recording, before the sidecar failed. */
    rc |= expect_int("metadata path directory made", dsd_mkdir(metadata_path, 0700), 0);
    opened = -1;
    rc |= expect_int("sidecar failure fails", dsd_iq_capture_open_ex(&cfg, &writer, &opened, err, sizeof(err)),
                     DSD_IQ_ERR_IO);
    rc |= expect_int("sidecar failure: opened", opened, 1);
    rc |= expect_true("sidecar failure: the emptied file removed", file_size_or_missing(data_path) == -1);
    rc |= expect_int("metadata path directory removed", dsd_test_rmdir(metadata_path), 0);

    opened = -1;
    rc |= expect_int("open succeeds", dsd_iq_capture_open_ex(&cfg, &writer, &opened, err, sizeof(err)), DSD_IQ_OK);
    rc |= expect_int("open succeeds: opened", opened, 1);
    if (writer) {
        dsd_iq_capture_close(writer, NULL);
    }
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/* Whether the sidecar at @p path names @p reason as its capture_end_reason (0: it has none, -1: unreadable). */
static int
sidecar_end_reason_is(const char* path, const char* reason) {
    uint8_t text[8192];
    size_t n = 0;
    if (read_file_all(path, text, sizeof(text) - 1U, &n) != 0) {
        return -1;
    }
    text[n] = '\0';
    const char* field = strstr((const char*)text, "\"capture_end_reason\"");
    if (!field) {
        return 0;
    }
    char want[96];
    DSD_SNPRINTF(want, sizeof(want), "\"capture_end_reason\": \"%s\"", reason);
    return strncmp(field, want, strlen(want)) == 0 ? 1 : -1;
}

static void
fill_retune_event(dsd_iq_event* ev, dsd_iq_event_kind kind, uint32_t rate_hz) {
    DSD_MEMSET(ev, 0, sizeof(*ev));
    ev->kind = kind;
    ev->center_frequency_hz = 851500000ULL;
    ev->capture_center_frequency_hz = 851884000ULL;
    ev->sample_rate_hz = rate_hz;
    DSD_SNPRINTF(ev->reason, sizeof(ev->reason), "%s", "frequency");
}

/*
 * Issue #806 X9: a retune that changes the device rate while a capture runs. The writer used to refuse the event and
 * keep taking samples, so the file went on at the new rate under a sidecar naming the old one. Now the event seals it:
 * the file ends with what came before (the partly packed block included), every later submission and event is refused
 * with DSD_IQ_ERR_SEALED, the sidecar reports the stream's counts at the seal (dsd_iq_capture_freeze_final_stats()),
 * not the later totals close is given, and names its end, and the capture still replays. A RESET at another rate seals
 * as a RETUNE does.
 */
static int
test_rate_change_seals_capture(dsd_iq_event_kind sealing_kind) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];
    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "sealed.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "sealed.iq.json");

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.queue_block_bytes = 4096;
    cfg.queue_block_count = 4;
    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("seal: open", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }
    const uint8_t before[6] = {10, 11, 12, 13, 14, 15};
    const uint8_t after[4] = {90, 91, 92, 93};
    dsd_iq_event ev;
    rc |= expect_int("seal: submit before", dsd_iq_capture_submit(writer, before, 4), DSD_IQ_OK);
    fill_retune_event(&ev, DSD_IQ_EVENT_RETUNE, cfg.sample_rate_hz);
    rc |= expect_int("seal: same-rate retune taken", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_OK);
    rc |= expect_int("seal: submit packed", dsd_iq_capture_submit(writer, before + 4, 2), DSD_IQ_OK);
    const dsd_iq_capture_final_stats early = {1U, 1U};
    rc |= expect_int("seal: freeze before the seal refused", dsd_iq_capture_freeze_final_stats(writer, &early),
                     DSD_IQ_ERR_INVALID_ARG);

    fill_retune_event(&ev, sealing_kind, 2000000U);
    rc |= expect_int("seal: the rate change seals", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_RATE_CHAIN);
    const dsd_iq_capture_final_stats at_seal = {5U, 1U};
    rc |= expect_int("seal: counts frozen", dsd_iq_capture_freeze_final_stats(writer, &at_seal), DSD_IQ_OK);
    rc |= expect_int("seal: frozen once", dsd_iq_capture_freeze_final_stats(writer, &at_seal), DSD_IQ_ERR_INVALID_ARG);
    rc |= expect_int("seal: samples after refused", dsd_iq_capture_submit(writer, after, sizeof(after)),
                     DSD_IQ_ERR_SEALED);
    fill_retune_event(&ev, DSD_IQ_EVENT_RETUNE, cfg.sample_rate_hz);
    rc |= expect_int("seal: a retune after refused", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_SEALED);
    fill_retune_event(&ev, DSD_IQ_EVENT_RESET, 2000000U);
    rc |= expect_int("seal: a reset after refused", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_SEALED);
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = DSD_IQ_EVENT_MUTE;
    ev.duration_bytes = 2;
    rc |= expect_int("seal: a mute after refused", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_SEALED);

    /* The stream's totals at its end count retunes and drops after the seal: the sidecar does not. */
    const dsd_iq_capture_final_stats at_end = {99U, 50U};
    dsd_iq_capture_close(writer, &at_end);

    uint8_t data[64];
    size_t n = 0;
    rc |= expect_int("seal: data readable", read_file_all(data_path, data, sizeof(data), &n), 0);
    rc |= expect_u64("seal: the file holds the samples before the seal", (uint64_t)n, sizeof(before));
    rc |= expect_true("seal: the partly packed block was written",
                      n == sizeof(before) && memcmp(data, before, sizeof(before)) == 0);
    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("seal: sidecar replays", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                     DSD_IQ_OK);
    rc |= expect_u64("seal: data_bytes", meta.data_bytes, sizeof(before));
    rc |= expect_int("seal: the rate is the capture's", (int)meta.sample_rate_hz, (int)cfg.sample_rate_hz);
    rc |= expect_int("seal: only the event before the seal", (int)meta.event_count, 1);
    rc |= expect_int("seal: retunes at the seal", (int)meta.capture_retune_count, 1);
    rc |= expect_u64("seal: ring drops at the seal", meta.input_ring_drops, 5U);
    dsd_iq_replay_config_clear(&meta);
    rc |= expect_int("seal: capture_end_reason", sidecar_end_reason_is(metadata_path, DSD_IQ_CAPTURE_END_RATE_CHANGED),
                     1);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/* A capture that ran to its stream's end has no capture_end_reason. */
static int
test_unsealed_capture_has_no_end_reason(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];
    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "plain.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "plain.iq.json");
    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("plain: open", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (writer) {
        const uint8_t payload[4] = {1, 2, 3, 4};
        rc |= expect_int("plain: submit", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
        const dsd_iq_capture_final_stats stats = {3U, 0U};
        rc |= expect_int("plain: nothing to freeze", dsd_iq_capture_freeze_final_stats(writer, &stats),
                         DSD_IQ_ERR_INVALID_ARG);
        dsd_iq_capture_close(writer, &stats);
        rc |= expect_int("plain: no capture_end_reason", sidecar_end_reason_is(metadata_path, "rate_changed"), 0);
    }
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/* Producers submitting samples and events on their own threads while another seals the writer (run under TSan by the
 * tsan-debug preset): every submission is either taken whole before the seal or refused after it, the file holds
 * exactly the bytes taken, every event recorded lies inside them, and the sidecar names the end. */
struct seal_race {
    dsd_iq_capture_writer* writer;
    atomic_int go;
    atomic_int sealed_seen;
    uint64_t taken_bytes;
    uint32_t events_taken;
};

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    seal_race_samples(void* arg) {
    struct seal_race* race = (struct seal_race*)arg;
    float block[64];
    for (size_t i = 0; i < 64U; i++) {
        block[i] = (float)i * 0.01f;
    }
    while (!atomic_load(&race->go)) {
        dsd_thread_yield();
    }
    for (int i = 0; i < 50000000; i++) {
        const size_t bytes = (size_t)(8 * (1 + (i % 32)));
        const int src = dsd_iq_capture_submit(race->writer, block, bytes);
        if (src == DSD_IQ_ERR_SEALED) {
            atomic_store(&race->sealed_seen, 1);
            break;
        }
        if (src == DSD_IQ_OK) {
            race->taken_bytes += bytes;
        }
    }
    DSD_THREAD_RETURN;
}

static DSD_THREAD_RETURN_TYPE
#if DSD_PLATFORM_WIN_NATIVE
    __stdcall
#endif
    seal_race_events(void* arg) {
    struct seal_race* race = (struct seal_race*)arg;
    while (!atomic_load(&race->go)) {
        dsd_thread_yield();
    }
    for (int i = 0; i < 50000000; i++) {
        dsd_iq_event ev;
        if (i % 3 == 0) {
            DSD_MEMSET(&ev, 0, sizeof(ev));
            ev.kind = DSD_IQ_EVENT_MUTE;
            ev.duration_bytes = 16;
            DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "driver_overflow");
        } else {
            fill_retune_event(&ev, (i % 3 == 1) ? DSD_IQ_EVENT_RETUNE : DSD_IQ_EVENT_RESET, 1536000U);
        }
        const int erc = dsd_iq_capture_record_event(race->writer, &ev);
        if (erc == DSD_IQ_ERR_SEALED) {
            break;
        }
        if (erc == DSD_IQ_OK) {
            race->events_taken++;
        }
    }
    DSD_THREAD_RETURN;
}

static int
test_concurrent_submissions_and_seal(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];
    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "race.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "race.iq.json");
    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CF32);
    DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_driver_cf32_pre_ring");
    cfg.queue_block_bytes = 4096;
    cfg.queue_block_count = 64;
    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("race: open", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (!writer) {
        cleanup_capture(dir, data_path, metadata_path);
        return rc;
    }
    struct seal_race race;
    DSD_MEMSET(&race, 0, sizeof(race));
    race.writer = writer;
    atomic_store(&race.go, 0);
    atomic_store(&race.sealed_seen, 0);
    dsd_thread_t samples_thread;
    dsd_thread_t events_thread;
    rc |= expect_int("race: sample producer", dsd_thread_create(&samples_thread, seal_race_samples, &race), 0);
    rc |= expect_int("race: event producer", dsd_thread_create(&events_thread, seal_race_events, &race), 0);
    atomic_store(&race.go, 1);
    dsd_sleep_ms(5);
    dsd_iq_event ev;
    fill_retune_event(&ev, DSD_IQ_EVENT_RETUNE, 2000000U);
    rc |= expect_int("race: the rate change seals", dsd_iq_capture_record_event(writer, &ev), DSD_IQ_ERR_RATE_CHAIN);
    dsd_thread_join(samples_thread);
    dsd_thread_join(events_thread);
    const dsd_iq_capture_final_stats stats = {0U, 0U};
    dsd_iq_capture_close(writer, &stats);

    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("race: sidecar replays", dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)),
                     DSD_IQ_OK);
    /* A writer thread that fell behind drops what it had no block for, and counts it: never the seal's doing. */
    rc |= expect_u64("race: the bytes taken are written or counted dropped", meta.data_bytes + meta.capture_drops,
                     race.taken_bytes);
    rc |= expect_true("race: the file holds data_bytes", file_size_or_missing(data_path) == (long)meta.data_bytes);
    rc |= expect_true("race: the producer saw the seal", atomic_load(&race.sealed_seen) == 1);
    rc |= expect_int("race: every event taken is recorded", (int)meta.event_count, (int)race.events_taken);
    for (uint32_t i = 0; i < meta.event_count; i++) {
        rc |= expect_true("race: events inside the data", meta.events[i].byte_offset <= meta.data_bytes);
    }
    dsd_iq_replay_config_clear(&meta);
    rc |= expect_int("race: capture_end_reason", sidecar_end_reason_is(metadata_path, DSD_IQ_CAPTURE_END_RATE_CHANGED),
                     1);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

#if defined(DSD_TEST_FAULT_FDOPEN)
/* The next fdopen() fails once (ENOMEM), after the descriptor it is handed was opened: a private open for writing has
   then already created or emptied the file. */
static int g_fail_next_fdopen;

// GNU ld --wrap requires these exact external symbol names.
// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
FILE* __real_fdopen(int fd, const char* mode);
FILE* __wrap_fdopen(int fd, const char* mode);

FILE*
__wrap_fdopen(int fd, const char* mode) {
    if (g_fail_next_fdopen) {
        g_fail_next_fdopen = 0;
        errno = ENOMEM;
        return NULL;
    }
    return __real_fdopen(fd, mode);
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

/*
 * Issue #578: the data file is emptied when its descriptor opens for writing, before the stream over it is made. An
 * open whose fdopen() then fails has ended the recording at the data path all the same: it reports the data file
 * opened, so a rollback's log never calls that recording kept, and removes the file it emptied, as after a later
 * failure.
 */
static int
test_open_reports_a_data_file_it_emptied_without_a_stream(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256];
    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "rec.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "rec.iq.json");
    FILE* recording = dsd_fopen_private(data_path, "wb");
    rc |= expect_true("fdopen: recording written", recording != NULL);
    if (recording) {
        static const unsigned char k_recorded[512] = {0};
        rc |= expect_true("fdopen: recording filled",
                          fwrite(k_recorded, 1, sizeof k_recorded, recording) == sizeof k_recorded);
        (void)fclose(recording);
    }

    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    dsd_iq_capture_writer* writer = NULL;
    int opened = -1;
    g_fail_next_fdopen = 1;
    rc |= expect_int("fdopen failure fails", dsd_iq_capture_open_ex(&cfg, &writer, &opened, err, sizeof(err)),
                     DSD_IQ_ERR_IO);
    rc |= expect_int("fdopen failure: the stream was asked for", g_fail_next_fdopen, 0);
    g_fail_next_fdopen = 0;
    rc |= expect_int("fdopen failure: opened", opened, 1);
    rc |= expect_true("fdopen failure: no writer", writer == NULL);
    rc |= expect_true("fdopen failure: the emptied file removed", file_size_or_missing(data_path) == -1);
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}
#endif

/* ---------------- The live rate chain's scalars (issue #806) ---------------- */

/* The chain a live stream records: the nominal rate, the forced flag, the DSP rate after the step and its ratio. */
static dsd_iq_rate_chain
live_chain(uint32_t nominal_hz, int forced, uint32_t dsp_hz, uint32_t L, uint32_t M, double approx_ppm) {
    dsd_iq_rate_chain chain;
    DSD_MEMSET(&chain, 0, sizeof(chain));
    chain.has_nominal = 1;
    chain.nominal_rate_hz = nominal_hz;
    chain.has_forced = 1;
    chain.device_forced = forced;
    chain.has_step = 1;
    chain.dsp_rate_hz = dsp_hz;
    chain.step_l = L;
    chain.step_m = M;
    chain.step_approx_ppm = approx_ppm;
    return chain;
}

typedef struct {
    const char* name;
    const char* want_err; /* a refusal names this */
    dsd_iq_rate_chain chain;
    uint32_t sample_rate_hz;
    uint32_t base;
    int bw_khz;
    int want_rc; /* the open's result */
} chain_case;

/* Open a capture of @p c's chain, and for one the writer takes, read it back: the reader gets the chain as written. */
static int
check_chain_case(const chain_case* c) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256] = {0};
    char label[192];
    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "chain.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "chain.iq.json");
    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CF32);
    DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_driver_cf32_pre_ring");
    DSD_SNPRINTF(cfg.source_backend, sizeof(cfg.source_backend), "%s", "airspy");
    cfg.sample_rate_hz = c->sample_rate_hz;
    cfg.base_decimation = c->base;
    cfg.rtl_dsp_bw_khz = c->bw_khz;
    cfg.demod_rate_hz = c->sample_rate_hz / c->base;
    cfg.rate_chain = c->chain;
    dsd_iq_capture_writer* writer = NULL;
    const int orc = dsd_iq_capture_open(&cfg, &writer, err, sizeof(err));
    DSD_SNPRINTF(label, sizeof(label), "%s: open", c->name);
    rc |= expect_int(label, orc, c->want_rc);
    if (c->want_err) {
        DSD_SNPRINTF(label, sizeof(label), "%s: the refusal names '%s' (%s)", c->name, c->want_err, err);
        rc |= expect_true(label, strstr(err, c->want_err) != NULL);
    }
    if (writer) {
        const float iq[4] = {0.1f, -0.1f, 0.2f, -0.2f};
        rc |= expect_int("chain: submit", dsd_iq_capture_submit(writer, iq, sizeof(iq)), DSD_IQ_OK);
        const dsd_iq_capture_final_stats stats = {0U, 0U};
        dsd_iq_capture_close(writer, &stats);
        dsd_iq_replay_config meta;
        DSD_MEMSET(&meta, 0, sizeof(meta));
        DSD_SNPRINTF(label, sizeof(label), "%s: the reader takes it", c->name);
        rc |= expect_int(label, dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)), DSD_IQ_OK);
        const dsd_iq_rate_chain* got = &meta.rate_chain;
        const dsd_iq_rate_chain* want = &c->chain;
        DSD_SNPRINTF(label, sizeof(label), "%s: the chain reads back as written", c->name);
        rc |= expect_true(label, got->has_nominal == want->has_nominal && got->nominal_rate_hz == want->nominal_rate_hz
                                     && got->has_forced == want->has_forced && got->device_forced == want->device_forced
                                     && got->has_step == want->has_step && got->dsp_rate_hz == want->dsp_rate_hz
                                     && got->step_l == want->step_l && got->step_m == want->step_m
                                     && fabs(got->step_approx_ppm - want->step_approx_ppm) <= 1e-6);
        DSD_SNPRINTF(label, sizeof(label), "%s: the legacy demod rate is the truncated one", c->name);
        rc |= expect_true(label, meta.demod_rate_hz == c->sample_rate_hz / c->base);
        dsd_iq_replay_config_clear(&meta);
    }
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/* The writer records the live chain and refuses one that does not agree with itself, which the reader would refuse. */
static int
test_rate_chain_written_and_checked(void) {
    const dsd_iq_rate_chain none = {0, 0U, 0, 0, 0, 0U, 0U, 0U, 0.0};
    const chain_case k_cases[] = {
        {"Airspy 2.5 MS/s base 32 at 48 kHz", NULL, live_chain(2500000U, 1, 48000U, 384U, 625U, 0.0), 2500000U, 32U, 48,
         DSD_IQ_OK},
        {"Airspy 2.5 MS/s base 64 at 24 kHz", NULL, live_chain(2500000U, 1, 24000U, 384U, 625U, 0.0), 2500000U, 64U, 24,
         DSD_IQ_OK},
        {"Airspy Mini 3 MS/s base 32 at 72 kHz", NULL, live_chain(3000000U, 1, 72000U, 96U, 125U, 0.0), 3000000U, 32U,
         72, DSD_IQ_OK},
        /* The tolerance boundary: an RTL-SDR read back 1 Hz under 1.536 MS/s runs the 1.536 MS/s chain exactly. */
        {"RTL read back 1535999", NULL, live_chain(1536000U, 0, 48000U, 0U, 0U, 0.0), 1535999U, 32U, 48, DSD_IQ_OK},
        /* 100 ppm of 1536000 is 153.6 Hz: 153 Hz is in, 154 Hz out. */
        {"RTL read back 153 Hz over", NULL, live_chain(1536000U, 0, 48000U, 0U, 0U, 0.0), 1536153U, 32U, 48, DSD_IQ_OK},
        {"RTL read back 154 Hz over", "nominal_rate_hz", live_chain(1536000U, 0, 48000U, 0U, 0U, 0.0), 1536154U, 32U,
         48, DSD_IQ_ERR_RATE_CHAIN},
        /* A SoapySDR device at 1536200 Hz: out of tolerance, and 7680/7681 has no ratio within 5 ppm in 4096 terms. */
        {"Soapy 1536200 against a 1536000 nominal", "nominal_rate_hz", live_chain(1536000U, 1, 48000U, 0U, 0U, 0.0),
         1536200U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        {"Soapy 1536200 stepped 7680/7681", "no step takes", live_chain(1536200U, 1, 48000U, 7680U, 7681U, 0.0),
         1536200U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        /* The approximation the planner accepts: 2000001 Hz to 48 kHz by 96/125, 0.5 ppm off. */
        {"Soapy 2000001 approximated", NULL, live_chain(2000001U, 1, 48000U, 96U, 125U, 0.5), 2000001U, 32U, 48,
         DSD_IQ_OK},
        {"Soapy 2000001 approximated, ppm wrong", "iq_step_approx_ppm", live_chain(2000001U, 1, 48000U, 96U, 125U, 0.0),
         2000001U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        {"a ratio that is not the planner's", "384/625", live_chain(2500000U, 1, 48000U, 384U, 624U, 0.0), 2500000U,
         32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        {"a step with half a ratio", "both", live_chain(2500000U, 1, 48000U, 384U, 0U, 0.0), 2500000U, 32U, 48,
         DSD_IQ_ERR_RATE_CHAIN},
        {"a step on a chain not forced", "capture_rate_device_forced", live_chain(2500000U, 0, 48000U, 384U, 625U, 0.0),
         2500000U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        {"no step but a DSP rate off the half-band output", "dsp_rate_hz", live_chain(1536000U, 0, 47999U, 0U, 0U, 0.0),
         1536000U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        {"a step where the half-band chain lands on the DSP rate", "with no step",
         live_chain(1536000U, 1, 48000U, 1U, 1U, 0.0), 1536000U, 32U, 48, DSD_IQ_ERR_RATE_CHAIN},
        /* A capture with no live plan writes none, as before. */
        {"no chain", NULL, none, 1536000U, 32U, 48, DSD_IQ_OK},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        rc |= check_chain_case(&k_cases[i]);
    }
    return rc;
}

/* A host that sets LC_NUMERIC from the system (Qt does, issue #1037) still gets a sidecar the reader takes: the
   approximated step's ppm is written with a '.', not the locale's ','. Without a comma locale installed the case runs
   in "C", where it passes either way. */
static int
test_rate_chain_written_in_a_comma_locale(void) {
    const chain_case c = {"Soapy 2000001 approximated, comma locale",
                          NULL,
                          live_chain(2000001U, 1, 48000U, 96U, 125U, 0.5),
                          2000001U,
                          32U,
                          48,
                          DSD_IQ_OK};
    const char* name = dsd_test_use_comma_numeric_locale();
    if (!name) {
        DSD_FPRINTF(stderr, "note: no comma-decimal locale installed; the comma case runs in \"C\"\n");
    }
    const int rc = check_chain_case(&c);
    (void)setlocale(LC_NUMERIC, "C");
    return rc;
}

/* The pre-#806 replay planner (src/io/iq/iq_replay.c at b08406ebc, rate_plan_keep() and dsd_iq_replay_plan_rate()),
   frozen here by hand as that code reads, for the cases below (no post decimation): what a reader from before the rate chain's scalars plans for a capture, from its legacy fields. Fills the
   DSP input rate, base and demod rate; returns 1 when it kept the recorded chain. */
static int
old_reader_plan(uint32_t fs, uint32_t base, uint32_t demod, uint32_t target_hz, int tetra, uint32_t* dsp_in,
                uint32_t* out_base, uint32_t* out_demod) {
    if (fs / base == demod && (!tetra || dsd_tetra_dsp_rate_runs((int)(fs / base)))) {
        *dsp_in = fs;
        *out_base = base;
        *out_demod = demod;
        return 1;
    }
    uint32_t k = 0U;
    while (k < 10U && ((uint64_t)target_hz << (k + 1U)) <= (uint64_t)fs) {
        k++;
    }
    *dsp_in = target_hz << k;
    *out_base = 1U << k;
    *out_demod = target_hz;
    return 0;
}

/* Whether the top-level JSON object @p text holds only scalars (an old reader refuses a nested value). */
static int
sidecar_is_flat(const char* text) {
    const char* first = strchr(text, '{');
    return first && !strchr(first + 1, '{') && !strchr(text, '[');
}

/* An old reader reads a capture this writer makes with its own policy (spec D2): the new scalars are flat scalars it
   ignores, the legacy fields it checks still agree, so it keeps an FSK chain at the forced 78,125 Hz and re-plans TETRA
   to a reader-resampled 72 kHz, where a reader since issue #806 runs the live step. A reader ignores a scalar it does
   not know, as an old one ignores these. */
static int
test_old_reader_golden(void) {
    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    char err[256] = {0};
    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "old_reader.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "old_reader.iq.json");
    dsd_iq_capture_config cfg;
    fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
    cfg.sample_rate_hz = 2500000U;
    cfg.base_decimation = 32U;
    cfg.demod_rate_hz = 78125U;
    cfg.rate_chain = live_chain(2500000U, 1, 48000U, 384U, 625U, 0.0);
    dsd_iq_capture_writer* writer = NULL;
    rc |= expect_int("old reader: open", dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
    if (writer) {
        const uint8_t payload[4] = {127, 128, 129, 126};
        rc |= expect_int("old reader: submit", dsd_iq_capture_submit(writer, payload, sizeof(payload)), DSD_IQ_OK);
        const dsd_iq_capture_final_stats stats = {0U, 0U};
        dsd_iq_capture_close(writer, &stats);
    }
    uint8_t text[8192];
    size_t n = 0;
    rc |= expect_int("old reader: read the sidecar", read_file_all(metadata_path, text, sizeof(text) - 1U, &n), 0);
    text[n] = '\0';
    const char* json = (const char*)text;
    rc |= expect_true("old reader: version 1 or 2", strstr(json, "\"version\": 1,") || strstr(json, "\"version\": 2,"));
    rc |= expect_true("old reader: the new fields are flat scalars", sidecar_is_flat(json));
    rc |= expect_true("old reader: the legacy demod rate is the truncated chain",
                      strstr(json, "\"demod_rate_hz\": 78125,") != NULL);
    rc |= expect_true("old reader: the step is recorded", strstr(json, "\"iq_step_l\": 384,") != NULL);

    /* The frozen old policy, from the legacy fields alone. */
    uint32_t dsp_in = 0U;
    uint32_t base = 0U;
    uint32_t demod = 0U;
    rc |= expect_true("old reader: FSK keeps the chain",
                      old_reader_plan(2500000U, 32U, 78125U, 48000U, 0, &dsp_in, &base, &demod));
    rc |= expect_true("old reader: FSK at 78125 Hz", dsp_in == 2500000U && base == 32U && demod == 78125U);
    rc |= expect_true("old reader: TETRA re-plans",
                      !old_reader_plan(2500000U, 32U, 78125U, 72000U, 1, &dsp_in, &base, &demod));
    rc |= expect_true("old reader: TETRA resampled to 2.304 MS/s, 72 kHz",
                      dsp_in == 2304000U && base == 32U && demod == 72000U);

    /* This reader: the live step for both. */
    dsd_iq_replay_config meta;
    DSD_MEMSET(&meta, 0, sizeof(meta));
    rc |= expect_int("old reader: this reader takes it",
                     dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)), DSD_IQ_OK);
    dsd_iq_replay_rate_plan plan;
    rc |= expect_int("this reader: FSK plan",
                     dsd_iq_replay_plan_rate(&meta, 48000U, 0U, 0, 0U, &plan, err, sizeof(err)), DSD_IQ_OK);
    rc |= expect_true("this reader: FSK steps to 48 kHz",
                      plan.chain.step.enabled && plan.complex_rate_hz == 48000U && !plan.resample);
    rc |= expect_int("this reader: TETRA plan",
                     dsd_iq_replay_plan_rate(&meta, 72000U, 18000U, 0, 0U, &plan, err, sizeof(err)), DSD_IQ_OK);
    rc |= expect_true("this reader: TETRA steps to 72 kHz",
                      plan.chain.step.enabled && plan.complex_rate_hz == 72000U && !plan.resample);
    dsd_iq_replay_config_clear(&meta);

    /* An unknown scalar, an integer or not, is ignored: the rule old readers apply to these fields. The fallthrough
       that ignores it (metadata_parse_field_value() in src/io/iq/iq_replay.c: neither handled nor nested) is unchanged
       since b08406ebc, so this reader runs it as an old one does. */
    char* end = strrchr((char*)text, '}');
    if (end) {
        DSD_SNPRINTF(end, sizeof(text) - (size_t)(end - (char*)text), "%s", ",\n  \"a_later_field\": 1.25\n}\n");
        FILE* fp = dsd_fopen_private(metadata_path, "wb");
        if (fp) {
            (void)fwrite(json, 1, strlen(json), fp);
            fclose(fp);
        }
        DSD_MEMSET(&meta, 0, sizeof(meta));
        rc |= expect_int("an unknown scalar is ignored",
                         dsd_iq_replay_read_metadata(metadata_path, &meta, err, sizeof(err)), DSD_IQ_OK);
        dsd_iq_replay_config_clear(&meta);
    }
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

/* B8: the writer records the tuner's gain mode beside its gain, as flat scalars an old reader skips. Automatic writes
   no gain reading, even when it is handed the stale gain librtlsdr still reports under automatic gain. */
static int
test_tuner_gain_mode_written(void) {
    static const struct {
        const char* name;
        int auto_gain;
        int unknown;
        int tenths;
        const char* want;
    } k_cases[] = {
        {"automatic", 1, 1, 0,
         "  \"tuner_gain_tenth_db\": 0,\n  \"tuner_gain_known\": false,\n  \"tuner_gain_auto\": true,\n"},
        {"automatic over a stale gain", 1, 0, 297,
         "  \"tuner_gain_tenth_db\": 0,\n  \"tuner_gain_known\": false,\n  \"tuner_gain_auto\": true,\n"},
        {"manual", 0, 0, 297,
         "  \"tuner_gain_tenth_db\": 297,\n  \"tuner_gain_known\": true,\n  \"tuner_gain_auto\": false,\n"},
        {"unknown", 0, 1, 0,
         "  \"tuner_gain_tenth_db\": 0,\n  \"tuner_gain_known\": false,\n  \"tuner_gain_auto\": false,\n"},
    };

    int rc = 0;
    char dir[256];
    char data_path[512];
    char metadata_path[512];
    if (mk_temp_dir(dir, sizeof(dir)) != 0) {
        return 1;
    }
    path_join(data_path, sizeof(data_path), dir, "gain_mode.iq");
    path_join(metadata_path, sizeof(metadata_path), dir, "gain_mode.iq.json");
    for (size_t i = 0; i < sizeof(k_cases) / sizeof(k_cases[0]); i++) {
        dsd_iq_capture_config cfg;
        fill_base_capture_cfg(&cfg, data_path, metadata_path, DSD_IQ_FORMAT_CU8);
        cfg.tuner_gain_auto = k_cases[i].auto_gain;
        cfg.tuner_gain_unknown = k_cases[i].unknown;
        cfg.tuner_gain_tenth_db = k_cases[i].tenths;
        char label[128];
        char err[256] = {0};
        dsd_iq_capture_writer* writer = NULL;
        DSD_SNPRINTF(label, sizeof(label), "gain mode (%s): open", k_cases[i].name);
        rc |= expect_int(label, dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)), DSD_IQ_OK);
        if (!writer) {
            continue;
        }
        const dsd_iq_capture_final_stats stats = {0U, 0U};
        dsd_iq_capture_close(writer, &stats);
        uint8_t text[8192];
        size_t n = 0;
        DSD_SNPRINTF(label, sizeof(label), "gain mode (%s): sidecar", k_cases[i].name);
        rc |= expect_int(label, read_file_all(metadata_path, text, sizeof(text) - 1U, &n), 0);
        text[n] = '\0';
        DSD_SNPRINTF(label, sizeof(label), "gain mode (%s): written", k_cases[i].name);
        rc |= expect_true(label, strstr((const char*)text, k_cases[i].want) != NULL);
        DSD_SNPRINTF(label, sizeof(label), "gain mode (%s): flat", k_cases[i].name);
        rc |= expect_true(label, sidecar_is_flat((const char*)text));
    }
    cleanup_capture(dir, data_path, metadata_path);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_submit_small_blocks_and_contents();
    rc |= test_small_submissions_pack_into_blocks();
    rc |= test_size_limit_is_not_counted_as_drops();
    rc |= test_size_limit_not_reached_reports_false();
    rc |= test_unaligned_tail_is_counted_as_a_drop();
    rc |= test_partial_trailing_block_is_flushed();
    rc |= test_idle_partial_block_reaches_the_file_before_close();
    rc |= test_submission_larger_than_pool_stays_accounted();
    rc |= test_max_bytes_alignment_cu8_and_cf32();
    rc |= test_odd_cu8_preserves_iq_alignment();
    rc |= test_queue_overflow_updates_drop_counters();
    rc |= test_retune_stats_without_events_marks_not_replayable();
    rc |= test_open_resolves_single_capture_path();
    rc |= test_rejects_unaligned_mute_event();
    rc |= test_rejects_event_control_bytes_and_unknown_kind();
    rc |= test_rejects_unreplayable_retune_reset_events();
    rc |= test_same_offset_mute_events_merge_duration();
    rc |= test_retune_event_orders_before_same_offset_mute();
    rc |= test_event_boundary_drops_pending_cu8_carry();
    rc |= test_abort_removes_metadata();
#if !DSD_PLATFORM_WIN_NATIVE && defined(RLIMIT_FSIZE)
    rc |= test_write_failure_is_counted_and_metadata_stays_readable();
#endif
    rc |= test_bare_name_roundtrip_and_legacy_resolution();
    rc |= test_public_error_contracts();
    rc |= test_open_reports_whether_it_opened_the_data_file();
    rc |= test_rate_change_seals_capture(DSD_IQ_EVENT_RETUNE);
    rc |= test_rate_change_seals_capture(DSD_IQ_EVENT_RESET);
    rc |= test_unsealed_capture_has_no_end_reason();
    rc |= test_concurrent_submissions_and_seal();
    rc |= test_rate_chain_written_and_checked();
    rc |= test_rate_chain_written_in_a_comma_locale();
    rc |= test_old_reader_golden();
    rc |= test_tuner_gain_mode_written();
#if defined(DSD_TEST_FAULT_FDOPEN)
    rc |= test_open_reports_a_data_file_it_emptied_without_a_stream();
#endif
    return rc ? 1 : 0;
}

// NOLINTEND(clang-analyzer-optin.core.EnumCastOutOfRange)
