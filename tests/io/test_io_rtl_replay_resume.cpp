// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A run-time re-plan reopens an I/Q replay where the stopped stream left it (issue #701).
 *
 * A 48 kHz cu8 capture with the fs/4 shift, a MUTE that omits an odd number of samples, a RETUNE and RESET, and a
 * second MUTE. A replay is stopped part way through; rtl_stream_replay_checkpoint() then gives where its reader stood
 * after the last chunk it handed the demodulator, and a new stream started with that checkpoint
 * (dsd_opts::iq_replay_resume) goes on from it:
 *
 * - Stopped after the first MUTE: the checkpoint lies past the MUTE and before the RETUNE, with the MUTE applied (event
 *   index 1) and its omitted samples on the media timeline. The resumed replay's blocks are the straight replay's
 *   blocks from the checkpoint on, sample for sample (the fs/4 phase goes on as well), with the same media spans, so
 *   its media time continues and never goes behind what the stopped stream delivered; it applies the RETUNE, the RESET
 *   and the second MUTE, and opens on the opening centre.
 * - Stopped after the RETUNE: the resumed replay opens on the centre the RETUNE moved to.
 * - Under --iq-loop, stopped on the second pass: the checkpoint counts the completed pass, and the resumed replay's
 *   blocks, pass count included, are the straight looping replay's.
 * - Resumed at another rate: an explicit 24 kHz DSP bandwidth on the 48 kHz capture runs at base decimation 2 (the
 *   demod at 24 kHz) on the same capture blocks, and TETRA resamples to 72 kHz; both go on from the checkpoint's media
 *   time.
 * - A receiver's IF recording (issue #947, --iq-replay-if): a two-channel 16-bit WAV of a real 12 kHz IF, converted to
 *   complex baseband by the replay device. Resumed from a checkpoint, the converter starts its filter's length early
 *   and drops that output, so the resumed blocks are the straight replay's sample for sample; and each --iq-loop pass
 *   starts the converter over, so every pass's blocks are the first pass's.
 */

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/io/iq_capture.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "dsd-neo/core/input_level.h"
#include "dsd-neo/core/iq_replay_checkpoint.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/real_if_settings.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/io/iq_types.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "rtl_stream_test_support.h"
#include "test_env.h"
#include "test_support.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace {

constexpr uint32_t kRateHz = 48000U;
constexpr uint64_t kCenterHz = 851375000ULL;
constexpr uint64_t kSecondCenterHz = 852000000ULL;
constexpr size_t kCaptureSamples = 48000U;
constexpr uint64_t kMute1At = 20002U;
constexpr uint64_t kMute1Bytes = 3074U; /* 1537 samples */
constexpr uint64_t kRetuneAt = 50010U;
constexpr uint64_t kMute2At = 70000U;
constexpr uint64_t kMute2Bytes = 2048U;

struct Block {
    uint64_t sequence;
    uint64_t media_start_ns;
    uint64_t media_end_ns;
    uint32_t loop_pass;
    std::vector<float> floats;
};

struct BlockLog {
    std::vector<Block> blocks;
};

std::vector<std::string> g_dirs;

int
expect_true(const char* label, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        return 1;
    }
    return 0;
}

void
block_hook(const rtl_stream_test_replay_block* block, void* ctx) {
    BlockLog* log = static_cast<BlockLog*>(ctx);
    Block b;
    b.sequence = block->sequence;
    b.media_start_ns = block->media_start_ns;
    b.media_end_ns = block->media_end_ns;
    rtl_stream_test_replay_state state;
    DSD_MEMSET(&state, 0, sizeof(state));
    (void)dsd_rtl_stream_test_get_replay_state(&state);
    b.loop_pass = state.replay_loop_restart_count;
    b.floats.assign(block->p1, block->p1 + block->n1);
    if (block->p2 && block->n2 > 0U) {
        b.floats.insert(b.floats.end(), block->p2, block->p2 + block->n2);
    }
    log->blocks.push_back(std::move(b));
}

std::vector<uint8_t>
tone_payload(size_t samples) {
    std::vector<uint8_t> payload(samples * 2U);
    uint32_t lcg = 0x7654321U;
    for (size_t i = 0; i < samples; i++) {
        const double phase = 2.0 * M_PI * 9100.0 * (double)i / (double)kRateHz;
        lcg = lcg * 1664525U + 1013904223U;
        const int ni = (int)((lcg >> 24) & 0xFU) - 8;
        lcg = lcg * 1664525U + 1013904223U;
        const int nq = (int)((lcg >> 24) & 0xFU) - 8;
        const long vi = lrint(127.5 + 80.0 * std::cos(phase)) + ni;
        const long vq = lrint(127.5 + 80.0 * std::sin(phase)) + nq;
        payload[2U * i] = (uint8_t)(vi < 0 ? 0 : (vi > 255 ? 255 : vi));
        payload[2U * i + 1U] = (uint8_t)(vq < 0 ? 0 : (vq > 255 ? 255 : vq));
    }
    return payload;
}

int
record_event(dsd_iq_capture_writer* writer, dsd_iq_event_kind kind, uint64_t mute_bytes, uint64_t center_hz) {
    dsd_iq_event ev;
    DSD_MEMSET(&ev, 0, sizeof(ev));
    ev.kind = kind;
    if (kind == DSD_IQ_EVENT_MUTE) {
        ev.duration_bytes = mute_bytes;
        DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "driver_overflow");
    } else {
        ev.center_frequency_hz = center_hz;
        ev.capture_center_frequency_hz = center_hz + kRateHz / 4U;
        ev.sample_rate_hz = kRateHz;
        DSD_SNPRINTF(ev.reason, sizeof(ev.reason), "%s", "frequency");
    }
    return dsd_iq_capture_record_event(writer, &ev) == DSD_IQ_OK ? 0 : 1;
}

/* The 48 kHz cu8 capture with its events; @p out_meta gets the sidecar's path. */
int
write_capture(const std::vector<uint8_t>& payload, char* out_meta, size_t out_size) {
    char dir[DSD_TEST_PATH_MAX];
    char data_path[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof(dir), "dsdneo_replay_resume")) {
        DSD_FPRINTF(stderr, "FAIL: could not create a fixture directory\n");
        return 1;
    }
    g_dirs.push_back(dir);
    if (dsd_test_path_join(data_path, sizeof(data_path), dir, "capture.iq") != 0
        || dsd_test_path_join(out_meta, out_size, dir, "capture.iq.json") != 0) {
        return 1;
    }
    dsd_iq_capture_config cfg;
    DSD_MEMSET(&cfg, 0, sizeof(cfg));
    DSD_SNPRINTF(cfg.data_path, sizeof(cfg.data_path), "%s", data_path);
    DSD_SNPRINTF(cfg.metadata_path, sizeof(cfg.metadata_path), "%s", out_meta);
    cfg.format = DSD_IQ_FORMAT_CU8;
    DSD_SNPRINTF(cfg.capture_stage, sizeof(cfg.capture_stage), "%s", "post_mute_pre_widen");
    cfg.sample_rate_hz = kRateHz;
    cfg.center_frequency_hz = kCenterHz;
    cfg.capture_center_frequency_hz = kCenterHz + kRateHz / 4U;
    cfg.tuner_gain_tenth_db = 270;
    cfg.rtl_dsp_bw_khz = 48;
    cfg.base_decimation = 1U;
    cfg.post_downsample = 1U;
    cfg.demod_rate_hz = kRateHz;
    cfg.fs4_shift_enabled = 1;
    cfg.combine_rotate_enabled = 1;
    cfg.muted_bytes_excluded = 1;
    DSD_SNPRINTF(cfg.source_backend, sizeof(cfg.source_backend), "%s", "rtl");
    DSD_SNPRINTF(cfg.source_args, sizeof(cfg.source_args), "%s", "dev=0");
    dsd_iq_capture_writer* writer = NULL;
    char err[256] = {0};
    if (dsd_iq_capture_open(&cfg, &writer, err, sizeof(err)) != DSD_IQ_OK || !writer) {
        DSD_FPRINTF(stderr, "FAIL: capture writer: %s\n", err);
        return 1;
    }
    int rc = dsd_iq_capture_submit(writer, payload.data(), (size_t)kMute1At);
    rc |= record_event(writer, DSD_IQ_EVENT_MUTE, kMute1Bytes, 0U);
    rc |= dsd_iq_capture_submit(writer, payload.data() + kMute1At, (size_t)(kRetuneAt - kMute1At));
    rc |= record_event(writer, DSD_IQ_EVENT_RETUNE, 0U, kSecondCenterHz);
    rc |= record_event(writer, DSD_IQ_EVENT_RESET, 0U, kSecondCenterHz);
    rc |= dsd_iq_capture_submit(writer, payload.data() + kRetuneAt, (size_t)(kMute2At - kRetuneAt));
    rc |= record_event(writer, DSD_IQ_EVENT_MUTE, kMute2Bytes, 0U);
    rc |= dsd_iq_capture_submit(writer, payload.data() + kMute2At, payload.size() - (size_t)kMute2At);
    if (rc != DSD_IQ_OK) {
        DSD_FPRINTF(stderr, "FAIL: could not write the capture\n");
        dsd_iq_capture_abort(writer);
        return 1;
    }
    dsd_iq_capture_final_stats stats;
    DSD_MEMSET(&stats, 0, sizeof(stats));
    dsd_iq_capture_close(writer, &stats);
    return 0;
}

/* How a replay runs: its mode and bandwidth, where it stops, and where it resumes from. */
struct RunSpec {
    int tetra = 0;
    int real_if = 0;         /* the recording is a receiver's real IF (--iq-replay-if) */
    uint8_t if_lane = 0;     /* ... read from this channel (--if-channel) */
    uint32_t if_hz = 12000U; /* ... centred here (--if-hz) */
    uint32_t centre_hz = 0U; /* --iq-replay-freq, when not 0 */
    int bw_khz = 0;          /* an explicit DSP bandwidth, or 0 for none */
    int loop = 0;
    int realtime = 0;
    uint64_t stop_after_sequence = 0U; /* stop once the decoder read a batch of this chunk; 0 runs to the end */
    uint32_t stop_after_passes = 0U;   /* under --iq-loop: ... on this pass (passes completed) */
    uint32_t run_passes = 0U;          /* under --iq-loop with no stop: run until this many passes completed */
    const dsd_iq_replay_checkpoint* resume = nullptr;
};

struct Run {
    BlockLog log;
    uint64_t last_read_media_ns = 0U; /* the latest media time the decoder read */
    rtl_stream_test_replay_state state{};
    int demod_rate_hz = 0;
    uint32_t center_hz = 0U;
    int have_checkpoint = 0;
    dsd_iq_replay_checkpoint checkpoint{};
    uint32_t center_hz_end = 0U; /* ... and when it stopped */
    int have_level = 0;
    dsd_input_level_snapshot level{}; /* the last input level the replay published */
};

int
replay(const char* path, const RunSpec& spec, Run* out) {
    std::unique_ptr<BlockLog> log(new BlockLog());
    std::unique_ptr<dsd_opts> opts(new dsd_opts());
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    opts->iq_replay_rate_mode = spec.realtime ? DSD_IQ_REPLAY_RATE_REALTIME : DSD_IQ_REPLAY_RATE_FAST;
    opts->iq_replay_loop = spec.loop ? 1 : 0;
    opts->frame_tetra = spec.tetra ? 1 : 0;
    if (spec.bw_khz > 0) {
        dsd_opts_set_rtl_dsp_bw(opts.get(), spec.bw_khz, DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    }
    if (spec.resume) {
        opts->iq_replay_resume_pending = 1;
        opts->iq_replay_resume = *spec.resume;
    }
    dsd_real_if_settings_default(&opts->real_if);
    opts->iq_replay_real_if = spec.real_if ? 1U : 0U;
    opts->real_if.lane = spec.if_lane;
    opts->real_if.if_hz = spec.if_hz;
    opts->iq_replay_freq_set = spec.centre_hz != 0U ? 1U : 0U;
    opts->iq_replay_freq_hz = spec.centre_hz;
    DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", path);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", path);

    rtl_stream_test_set_replay_block_hook(block_hook, log.get());
    RtlSdrContext* ctx = NULL;
    int rc = 0;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not start the replay of %s\n", path);
        rc = 1;
    } else {
        (void)rtl_stream_get_last_applied_freq(&out->center_hz);
        float audio[2048];
        const uint64_t start_ns = dsd_time_monotonic_ns();
        for (;;) {
            int got = 0;
            if (rtl_stream_read(ctx, audio, sizeof(audio) / sizeof(audio[0]), &got) != 0) {
                break;
            }
            rtl_stream_replay_batch batch;
            if (got > 0 && rtl_stream_get_replay_batch(&batch) == 0) {
                const uint64_t end_ns = batch.media_start_ns + batch.media_duration_ns;
                if (end_ns > out->last_read_media_ns) {
                    out->last_read_media_ns = end_ns;
                }
                rtl_stream_test_replay_state st;
                DSD_MEMSET(&st, 0, sizeof(st));
                (void)dsd_rtl_stream_test_get_replay_state(&st);
                if (spec.stop_after_sequence > 0U && batch.chunk_sequence >= spec.stop_after_sequence
                    && st.replay_loop_restart_count >= spec.stop_after_passes) {
                    break;
                }
                if (spec.run_passes > 0U && st.replay_loop_restart_count >= spec.run_passes) {
                    break;
                }
            }
            if (dsd_time_monotonic_ns() - start_ns > 120000000000ULL) {
                DSD_FPRINTF(stderr, "FAIL: timed out reading the replay of %s\n", path);
                rc = 1;
                break;
            }
        }
        DSD_MEMSET(&out->state, 0, sizeof(out->state));
        (void)dsd_rtl_stream_test_get_replay_state(&out->state);
        out->demod_rate_hz = rtl_stream_get_demod_rate_hz();
        out->have_level = rtl_stream_test_input_level_read(&out->level) == 1;
        (void)rtl_stream_get_last_applied_freq(&out->center_hz_end);
        (void)rtl_stream_stop(ctx);
    }
    if (ctx) {
        (void)rtl_stream_destroy(ctx);
    }
    rtl_stream_test_set_replay_block_hook(NULL, NULL);
    out->have_checkpoint = rtl_stream_replay_checkpoint(&out->checkpoint) == 0;
    out->log = std::move(*log);
    return rc;
}

/* The media time of @p samples capture samples at 48 kHz, as the replay reader counts it. */
uint64_t
media_ns(uint64_t samples) {
    return (samples / kRateHz) * 1000000000ULL + ((samples % kRateHz) * 1000000000ULL) / kRateHz;
}

/* The media time a replay resumed from @p c starts at: the checkpoint's, past what a MUTE at the checkpoint's offset
 * omits (the resumed reader applies it first). */
uint64_t
resume_media_ns(const dsd_iq_replay_checkpoint& c) {
    uint64_t samples = c.timeline_samples;
    if (c.data_offset == kMute1At && c.event_index == 0U) {
        samples += kMute1Bytes / 2U;
    } else if (c.data_offset == kMute2At && c.event_index == 3U) {
        samples += kMute2Bytes / 2U;
    }
    return media_ns(samples);
}

/* The index of the straight replay's block that starts at @p media_start_ns on pass @p pass, or -1. */
long
find_block(const std::vector<Block>& blocks, uint64_t media_start_ns, uint32_t pass) {
    for (size_t i = 0; i < blocks.size(); i++) {
        if (blocks[i].media_start_ns == media_start_ns && blocks[i].loop_pass == pass) {
            return (long)i;
        }
    }
    return -1;
}

/* The resumed replay's blocks are the straight replay's from @p from on: samples (with @p compare_floats), media spans
 * and passes; with @p whole, to the straight replay's end. */
int
expect_continues(const char* label, const std::vector<Block>& straight, long from, const std::vector<Block>& resumed,
                 int compare_floats, int whole) {
    if (from < 0 || resumed.empty()) {
        DSD_FPRINTF(stderr,
                    "FAIL: %s: the resumed replay (first block at %llu ns, pass %u) starts at no block of the "
                    "straight one\n",
                    label, resumed.empty() ? 0ULL : (unsigned long long)resumed[0].media_start_ns,
                    resumed.empty() ? 0U : (unsigned)resumed[0].loop_pass);
        return 1;
    }
    const size_t left = straight.size() - (size_t)from;
    const size_t n = resumed.size() < left ? resumed.size() : left;
    if (n == 0U || (whole && resumed.size() != left)) {
        DSD_FPRINTF(stderr, "FAIL: %s: %zu blocks resumed, %zu left in the straight replay\n", label, resumed.size(),
                    left);
        return 1;
    }
    for (size_t i = 0; i < n; i++) {
        const Block& a = straight[(size_t)from + i];
        const Block& b = resumed[i];
        if (a.media_start_ns != b.media_start_ns || a.media_end_ns != b.media_end_ns || a.loop_pass != b.loop_pass
            || (compare_floats && a.floats != b.floats)) {
            DSD_FPRINTF(stderr, "FAIL: %s: resumed block %zu (%llu..%llu ns, pass %u) is not straight block %zu\n",
                        label, i, (unsigned long long)b.media_start_ns, (unsigned long long)b.media_end_ns,
                        (unsigned)b.loop_pass, (size_t)from + i);
            return 1;
        }
    }
    return 0;
}

int
test_resume_after_mute(const char* meta) {
    int rc = 0;
    Run straight;
    Run stopped;
    RunSpec spec;
    rc |= replay(meta, spec, &straight);
    spec.stop_after_sequence = 60U; /* 60 chunks of 512 bytes: past the first MUTE, before the RETUNE */
    rc |= replay(meta, spec, &stopped);
    if (rc != 0) {
        return rc;
    }
    const dsd_iq_replay_checkpoint& c = stopped.checkpoint;
    rc |= expect_true("a stopped replay leaves a checkpoint", stopped.have_checkpoint);
    rc |= expect_true("the checkpoint lies past the first MUTE and before the RETUNE",
                      c.data_offset > kMute1At && c.data_offset < kRetuneAt);
    rc |= expect_true("the checkpoint's next event is the RETUNE", c.event_index == 1U);
    rc |= expect_true("the checkpoint's media timeline counts the MUTE's omitted samples",
                      c.timeline_samples == c.data_offset / 2U + kMute1Bytes / 2U);
    rc |= expect_true("the checkpoint's pass position counts them too", c.pass_samples == c.timeline_samples);
    rc |= expect_true("the checkpoint is on the first pass", c.loop_pass == 0U);
    rc |= expect_true("the checkpoint's fs/4 phase follows the samples and the MUTE",
                      c.fs4_phase == (int32_t)(c.pass_samples & 3U));
    rc |= expect_true("the stopped stream's decoder read no further than the checkpoint",
                      stopped.last_read_media_ns <= media_ns(c.timeline_samples));
    if (rc != 0) {
        return rc;
    }

    Run resumed;
    spec = RunSpec();
    spec.resume = &c;
    rc |= replay(meta, spec, &resumed);
    if (rc != 0) {
        return rc;
    }
    rc |= expect_true("the resumed replay opens on the opening centre", resumed.center_hz == (uint32_t)kCenterHz);
    rc |= expect_true("the resumed replay's media time starts at the checkpoint",
                      resumed.log.blocks[0].media_start_ns == resume_media_ns(c));
    rc |= expect_true("the decode time never goes behind what the stopped stream delivered",
                      resumed.log.blocks[0].media_start_ns >= stopped.last_read_media_ns);
    rc |= expect_true("the resumed replay applies the RETUNE, the RESET and the second MUTE only",
                      resumed.state.replay_event_retune_count == 1U && resumed.state.replay_event_reset_count == 1U
                          && resumed.state.replay_event_mute_count == 1U
                          && resumed.state.replay_event_last_mute_bytes == kMute2Bytes);
    const long from = find_block(straight.log.blocks, resume_media_ns(c), 0U);
    rc |= expect_continues("resumed after the MUTE", straight.log.blocks, from, resumed.log.blocks, 1, 1);
    if (from >= 0) {
        uint64_t bytes = 0U;
        for (const Block& b : resumed.log.blocks) {
            bytes += b.floats.size(); /* cu8: one byte per float */
        }
        rc |= expect_true("the resumed replay delivered the capture's bytes from the checkpoint on",
                          bytes == kCaptureSamples * 2U - c.data_offset);
    }

    /* The same checkpoint at another rate: an explicit 24 kHz DSP bandwidth decimates the same capture blocks by 2,
       and TETRA resamples them to 72 kHz; the media time goes on from the checkpoint either way. */
    Run narrow;
    spec = RunSpec();
    spec.bw_khz = 24;
    spec.resume = &c;
    rc |= replay(meta, spec, &narrow);
    rc |= expect_true("24 kHz runs the chain from the capture's 48 kHz", narrow.state.dongle_rate_hz == kRateHz);
    rc |= expect_true("24 kHz runs the demodulator at 24 kHz", narrow.demod_rate_hz == 24000);
    rc |= expect_continues("resumed at 24 kHz", straight.log.blocks, from, narrow.log.blocks, 1, 1);

    Run tetra;
    spec = RunSpec();
    spec.tetra = 1;
    spec.resume = &c;
    rc |= replay(meta, spec, &tetra);
    rc |= expect_true("TETRA resamples the resumed replay to 72 kHz", tetra.state.dongle_rate_hz == 72000U);
    rc |= expect_true("TETRA's resumed media time starts at the checkpoint",
                      !tetra.log.blocks.empty() && tetra.log.blocks[0].media_start_ns == resume_media_ns(c));
    rc |= expect_continues("resumed under TETRA", straight.log.blocks, from, tetra.log.blocks, 0, 1);
    return rc;
}

int
test_resume_after_retune(const char* meta) {
    int rc = 0;
    Run stopped;
    RunSpec spec;
    spec.stop_after_sequence = 110U; /* past the RETUNE and RESET, before the second MUTE */
    rc |= replay(meta, spec, &stopped);
    if (rc != 0) {
        return rc;
    }
    const dsd_iq_replay_checkpoint& c = stopped.checkpoint;
    rc |= expect_true("the checkpoint lies past the RETUNE and before the second MUTE",
                      c.data_offset > kRetuneAt && c.data_offset < kMute2At && c.event_index == 3U);
    Run resumed;
    spec = RunSpec();
    spec.resume = &c;
    rc |= replay(meta, spec, &resumed);
    rc |= expect_true("the resumed replay opens on the centre the RETUNE moved to",
                      resumed.center_hz == (uint32_t)kSecondCenterHz);
    rc |= expect_true("the resumed replay applies the second MUTE only",
                      resumed.state.replay_event_retune_count == 0U && resumed.state.replay_event_mute_count == 1U);
    return rc;
}

int
test_resume_after_loop(const char* meta) {
    int rc = 0;
    Run straight;
    Run stopped;
    RunSpec spec;
    spec.loop = 1;
    spec.run_passes = 3U;
    rc |= replay(meta, spec, &straight);
    spec = RunSpec();
    spec.loop = 1;
    spec.stop_after_passes = 1U;
    spec.stop_after_sequence = 230U; /* some 40 chunks into the second pass */
    rc |= replay(meta, spec, &stopped);
    if (rc != 0) {
        return rc;
    }
    const dsd_iq_replay_checkpoint& c = stopped.checkpoint;
    rc |= expect_true("the checkpoint counts the completed pass", c.loop_pass == 1U);
    rc |= expect_true("the checkpoint's media timeline counts the whole first pass",
                      c.timeline_samples > kCaptureSamples + (kMute1Bytes + kMute2Bytes) / 2U
                          && c.timeline_samples == kCaptureSamples + (kMute1Bytes + kMute2Bytes) / 2U + c.pass_samples);
    Run resumed;
    spec = RunSpec();
    spec.loop = 1;
    spec.run_passes = 3U;
    spec.resume = &c;
    rc |= replay(meta, spec, &resumed);
    if (rc != 0) {
        return rc;
    }
    rc |= expect_true("the resumed loop goes on counting passes",
                      !resumed.log.blocks.empty() && resumed.log.blocks[0].loop_pass == 1U);
    const long from = find_block(straight.log.blocks, resume_media_ns(c), 1U);
    rc |= expect_continues("resumed on the second pass", straight.log.blocks, from, resumed.log.blocks, 1, 0);
    return rc;
}

/* A replay opened on an explicit bandwidth request (a menu, API or config bandwidth, the startup INI's included) runs
 * at it, not at the 48 kHz its sidecar recorded. */
int
test_explicit_request_beats_the_recording(const char* meta) {
    int rc = 0;
    Run run;
    RunSpec spec;
    spec.bw_khz = 24;
    spec.stop_after_sequence = 4U;
    rc |= replay(meta, spec, &run);
    rc |= expect_true("an explicit 24 kHz request runs the demodulator at 24 kHz", run.demod_rate_hz == 24000);
    return rc;
}

/* Issue #1027: the running stream reports the digital resample policy its demodulator was configured with
 * (rtl_stream_get_digital_resample_mode()), which a config apply compares with the options to reopen a replay on a new
 * one; with no stream it reports none. */
int
test_running_resample_policy(const char* meta) {
    int rc = 0;
    for (int mode = 0; mode <= 2; mode++) {
        std::unique_ptr<dsd_opts> opts(new dsd_opts());
        opts->audio_in_type = AUDIO_IN_RTL;
        opts->iq_replay_requested = 1;
        opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
        opts->digital_resample_mode = mode;
        DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", meta);
        DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", meta);
        RtlSdrContext* ctx = NULL;
        if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0) {
            DSD_FPRINTF(stderr, "FAIL: could not start the replay of %s\n", meta);
            if (ctx) {
                (void)rtl_stream_destroy(ctx);
            }
            return 1;
        }
        rc |= expect_true("the running stream reports the policy it was configured with",
                          rtl_stream_get_digital_resample_mode() == mode);
        (void)rtl_stream_stop(ctx);
        (void)rtl_stream_destroy(ctx);
        rc |= expect_true("no stream reports no policy", rtl_stream_get_digital_resample_mode() == -1);
    }
    return rc;
}

/* The running replay's re-plan check (rtl_stream_replay_replan_check()): the options it runs plan the chain it runs;
 * TETRA plans 72 kHz, resampled; an explicit 24 kHz plans 24 kHz by decimation, as the same requests asked about before
 * the options hold them (rtl_stream_replay_replan_check_request()) do; with the stream stopped there is no replay to
 * re-plan. */
int
test_replan_check(const char* meta) {
    std::unique_ptr<dsd_opts> opts(new dsd_opts());
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
    DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", meta);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", meta);
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not start the replay of %s\n", meta);
        if (ctx) {
            (void)rtl_stream_destroy(ctx);
        }
        return 1;
    }
    int rc = 0;
    uint32_t rate = 0U;
    int resampled = -1;
    char why[160];
    rc |= expect_true("the options the replay runs plan its chain",
                      rtl_stream_replay_replan_check(opts.get(), &rate, &resampled, why, sizeof(why))
                          == RTL_STREAM_REPLAN_SAME);
    std::unique_ptr<dsd_opts> tetra(new dsd_opts(*opts));
    tetra->frame_tetra = 1;
    rc |= expect_true("TETRA plans another chain",
                      rtl_stream_replay_replan_check(tetra.get(), &rate, &resampled, why, sizeof(why))
                          == RTL_STREAM_REPLAN_DIFFERS);
    rc |= expect_true("TETRA's chain is resampled to 72 kHz", rate == 72000U && resampled == 1);
    std::unique_ptr<dsd_opts> narrow(new dsd_opts(*opts));
    dsd_opts_set_rtl_dsp_bw(narrow.get(), 24, DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    rc |= expect_true("an explicit 24 kHz plans another chain",
                      rtl_stream_replay_replan_check(narrow.get(), &rate, &resampled, why, sizeof(why))
                          == RTL_STREAM_REPLAN_DIFFERS);
    rc |= expect_true("24 kHz decimates without resampling", rate == 24000U && resampled == 0);
    std::unique_ptr<dsd_opts> preset(new dsd_opts(*opts));
    dsd_opts_set_rtl_dsp_bw(preset.get(), 24, DSD_RTL_DSP_BW_SOURCE_PRESET);
    rc |= expect_true("a preset's 24 kHz keeps the recorded chain",
                      rtl_stream_replay_replan_check(preset.get(), &rate, &resampled, why, sizeof(why))
                          == RTL_STREAM_REPLAN_SAME);
    /* A request the options do not hold yet plans as the options holding it would. */
    const rtl_stream_replay_request tetra_req = {opts->rtl_dsp_bw_khz, opts->rtl_dsp_bw_source, 1, 0};
    rc |=
        expect_true("a TETRA request plans TETRA's chain",
                    rtl_stream_replay_replan_check_request(opts.get(), &tetra_req, &rate, &resampled, why, sizeof(why))
                            == RTL_STREAM_REPLAN_DIFFERS
                        && rate == 72000U && resampled == 1);
    const rtl_stream_replay_request narrow_req = {24, DSD_RTL_DSP_BW_SOURCE_EXPLICIT, 0, 0};
    rc |=
        expect_true("an explicit 24 kHz request plans 24 kHz",
                    rtl_stream_replay_replan_check_request(opts.get(), &narrow_req, &rate, &resampled, why, sizeof(why))
                            == RTL_STREAM_REPLAN_DIFFERS
                        && rate == 24000U && resampled == 0);
    rc |= expect_true("no request, no replay to re-plan",
                      rtl_stream_replay_replan_check_request(opts.get(), NULL, &rate, &resampled, why, sizeof(why))
                          == RTL_STREAM_REPLAN_NO_REPLAY);
    (void)rtl_stream_stop(ctx);
    (void)rtl_stream_destroy(ctx);
    rc |= expect_true("a stopped stream has no replay to re-plan",
                      rtl_stream_replay_replan_check(opts.get(), &rate, &resampled, why, sizeof(why))
                          == RTL_STREAM_REPLAN_NO_REPLAY);
    return rc;
}

/* How write_if_wav() fills a recording. */
enum class IfWav {
    TONE_RIGHT, /* two channels: a tone 3.1 kHz above a 12 kHz IF on the right, quieter noise on the left */
    TONE_MONO,  /* one channel: the right channel's samples */
    DC_ONLY,    /* two channels holding nothing but opposite offsets, +0.5 and -0.5 of full scale */
    DC_LEFT,    /* TONE_RIGHT with the left channel holding only an offset of +0.5 of full scale */
    TONE_ODD,   /* TONE_RIGHT one frame longer, so a pass ends mid-period of a 12 kHz IF's mixer (48000 / 12000 = 4) */
    CLIP_SPLIT, /* at 192 kHz: a full-scale spike every 1024 frames on the left (under the clip share), the right at
                   +-0.99 of full scale on every frame (clipping all through) */
};

/* A 16-bit WAV of a receiver's real IF at 48 kHz, named @p name, laid out as @p kind says. @p out_path gets its path. */
int
write_if_wav(const char* name, IfWav kind, char* out_path, size_t out_size) {
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof(dir), "dsdneo_replay_resume_if")) {
        return 1;
    }
    g_dirs.push_back(dir);
    if (dsd_test_path_join(out_path, out_size, dir, name) != 0) {
        return 1;
    }
    const unsigned channels = kind == IfWav::TONE_MONO ? 1U : 2U;
    const uint32_t rate = kind == IfWav::CLIP_SPLIT ? 192000U : kRateHz;
    /* The split-clipping recording is whole 1024-frame chunks (its replay's chunk at 192 kHz), each holding one spike. */
    size_t frames = kCaptureSamples;
    if (kind == IfWav::CLIP_SPLIT) {
        frames = (size_t)47U * 1024U;
    } else if (kind == IfWav::TONE_ODD) {
        frames = kCaptureSamples + 1U;
    }
    std::vector<uint8_t> b;
    auto u16 = [&b](unsigned v) {
        b.push_back((uint8_t)(v & 0xFFU));
        b.push_back((uint8_t)((v >> 8) & 0xFFU));
    };
    auto u32 = [&u16](uint32_t v) {
        u16(v & 0xFFFFU);
        u16(v >> 16);
    };
    auto id = [&b](const char* s) { b.insert(b.end(), s, s + 4); };
    const uint32_t data_bytes = (uint32_t)(frames * 2U * channels);
    id("RIFF");
    u32(36U + data_bytes);
    id("WAVE");
    id("fmt ");
    u32(16U);
    u16(1U);
    u16(channels);
    u32(rate);
    u32(rate * 2U * channels);
    u16(2U * channels);
    u16(16U);
    id("data");
    u32(data_bytes);
    uint32_t lcg = 0x1234567U;
    for (size_t i = 0; i < frames; i++) {
        lcg = lcg * 1664525U + 1013904223U;
        const int noise = (int)((lcg >> 20) & 0x7FFU) - 1024;
        const double tone = 9000.0 * std::cos(2.0 * M_PI * 15100.0 * (double)i / (double)kRateHz);
        const int16_t right = (int16_t)lrint(tone + (double)noise / 4.0);
        if (kind == IfWav::CLIP_SPLIT) {
            u16((unsigned)(uint16_t)(int16_t)((i % 1024U) == 0U ? 32767 : 100));
            u16((unsigned)(uint16_t)(int16_t)((i & 1U) ? 32439 : -32439));
        } else if (kind == IfWav::DC_ONLY) {
            u16((unsigned)(uint16_t)(int16_t)16384);
            u16((unsigned)(uint16_t)(int16_t)-16384);
        } else if (kind == IfWav::DC_LEFT) {
            u16((unsigned)(uint16_t)(int16_t)16384);
            u16((unsigned)(uint16_t)right);
        } else if (kind == IfWav::TONE_MONO) {
            u16((unsigned)(uint16_t)right);
        } else {
            u16((unsigned)(uint16_t)(int16_t)noise);
            u16((unsigned)(uint16_t)right);
        }
    }
    FILE* fp = dsd_fopen_private(out_path, "wb");
    if (fp == nullptr) {
        return 1;
    }
    const int ok = fwrite(b.data(), 1, b.size(), fp) == b.size();
    return (fclose(fp) == 0 && ok) ? 0 : 1;
}

/* The magnitude of the complex blocks' content at @p freq_hz, over @p count samples from @p first on (a correlation
 * with e^(+j 2 pi f n / fs), normalized by the count): the tone a converter mixed to baseband shows at its offset. */
double
tone_magnitude(const std::vector<Block>& blocks, size_t first, size_t count, double freq_hz) {
    double re = 0.0;
    double im = 0.0;
    size_t n = 0U;
    for (const Block& blk : blocks) {
        for (size_t k = 0; k + 1U < blk.floats.size() && n < first + count; k += 2U, n++) {
            if (n < first) {
                continue;
            }
            const double ph = -2.0 * M_PI * freq_hz * (double)n / (double)kRateHz;
            const double i = blk.floats[k];
            const double q = blk.floats[k + 1U];
            re += i * std::cos(ph) - q * std::sin(ph);
            im += i * std::sin(ph) + q * std::cos(ph);
        }
    }
    return n > first ? std::sqrt(re * re + im * im) / (double)(n - first) : 0.0;
}

/* Stopped part way through an IF recording and resumed from its checkpoint (an odd frame, so the converter's phase is
 * not the frame 0 one): the blocks go on sample for sample, the preroll's output dropped and uncounted. */
int
test_if_resume(const char* wav) {
    int rc = 0;
    Run straight;
    Run stopped;
    RunSpec spec;
    spec.real_if = 1;
    spec.if_hz = 11000U; /* the mixer's period is 48 frames, so a chunk boundary can land mid-period */
    rc |= replay(wav, spec, &straight);
    /* The recording's 15.1 kHz tone, mixed at 11 kHz, sits at +4.1 kHz; at 12 kHz it would sit at +3.1 kHz. */
    const double at_11k = tone_magnitude(straight.log.blocks, 480U, 4800U, 4100.0);
    const double at_12k = tone_magnitude(straight.log.blocks, 480U, 4800U, 3100.0);
    rc |= expect_true("IF: mixed at the 11 kHz the options set", at_11k > 0.01 && at_11k > 10.0 * at_12k);
    spec.stop_after_sequence = 40U;
    rc |= replay(wav, spec, &stopped);
    if (rc != 0) {
        return rc;
    }
    const dsd_iq_replay_checkpoint& c = stopped.checkpoint;
    rc |= expect_true("IF: a stopped replay leaves a checkpoint", stopped.have_checkpoint);
    rc |= expect_true("IF: the checkpoint lies inside the recording",
                      c.data_offset > 0U && c.data_offset < kCaptureSamples * 8U);
    rc |= expect_true("IF: the checkpoint's frame is not at the mixer's phase 0",
                      ((c.data_offset / 8U) * 11000U) % kRateHz != 0U);
    Run resumed;
    spec = RunSpec();
    spec.real_if = 1;
    spec.if_hz = 11000U;
    spec.resume = &c;
    rc |= replay(wav, spec, &resumed);
    if (rc != 0) {
        return rc;
    }
    const long from = find_block(straight.log.blocks, media_ns(c.timeline_samples), 0U);
    rc |= expect_continues("IF: resumed through the converter's preroll", straight.log.blocks, from, resumed.log.blocks,
                           1, 1);
    uint64_t floats = 0U;
    for (const Block& blk : resumed.log.blocks) {
        floats += blk.floats.size();
    }
    rc |= expect_true("IF: the resumed replay delivered the frames from the checkpoint on, the preroll's none",
                      floats == (kCaptureSamples - c.data_offset / 8U) * 2U);
    return rc;
}

/* An IF recording's level is measured on the channels the IF is read from, before they are mixed: the right channel's
 * tone, at a peak of 9000 + noise / 4 of 32768 (-11.2 dBFS), shows whole under mix, which reads both channels, although
 * the mix itself would halve it; the left, alone, is the quiet noise. */
int
test_if_level(const char* wav) {
    int rc = 0;
    RunSpec spec;
    spec.real_if = 1;
    Run mix;
    rc |= replay(wav, spec, &mix);
    rc |= expect_true("IF level: published", mix.have_level);
    rc |= expect_true("IF level: named the receiver's IF", mix.level.source == DSD_INPUT_LEVEL_SOURCE_RECEIVER_IF);
    rc |= expect_true("IF level: a recording's", mix.level.replay == 1U);
    rc |= expect_true("IF level: mix reads the louder channel's peak", std::fabs(mix.level.peak_dbfs - (-11.2)) < 0.3);
    spec.if_lane = DSD_REAL_IF_SETTINGS_LANE_LEFT;
    Run left;
    rc |= replay(wav, spec, &left);
    rc |= expect_true("IF level: the left channel alone is the quiet one",
                      left.have_level && left.level.peak_dbfs < -29.0);
    return rc;
}

/* Two channels whose only content is opposite offsets mix to silence, and read as it: each channel's own mean comes
 * off before its RMS. One mean over both, +0.5 and -0.5 interleaved, would read -6 dBFS of a signal that is not there. */
int
test_if_level_offsets(const char* wav) {
    int rc = 0;
    RunSpec spec;
    spec.real_if = 1;
    Run run;
    rc |= replay(wav, spec, &run);
    rc |= expect_true("IF offsets: published", run.have_level);
    rc |= expect_true("IF offsets: no signal in the RMS", run.level.rms_dbfs < -60.0);
    rc |= expect_true("IF offsets: the peak is the offset", std::fabs(run.level.peak_dbfs - (-6.02)) < 0.1);
    return rc;
}

/* Under mix an offset on one channel (the higher peak, no signal) does not read the other's healthy IF as quiet: the
 * peak is the offset's, the RMS the tone's (9000 of 32768 peak, -14.2 dBFS). */
int
test_if_level_offset_beside_signal(const char* wav) {
    int rc = 0;
    RunSpec spec;
    spec.real_if = 1;
    Run run;
    rc |= replay(wav, spec, &run);
    rc |= expect_true("IF offset beside a signal: published", run.have_level);
    rc |= expect_true("IF offset beside a signal: the peak is the offset",
                      std::fabs(run.level.peak_dbfs - (-6.02)) < 0.1);
    rc |= expect_true("IF offset beside a signal: the RMS is the signal's",
                      std::fabs(run.level.rms_dbfs - (-14.2)) < 1.0);
    /* --if-channel right meters the right channel alone: the tone's peak (-11.2 dBFS), not the offset's. */
    spec.if_lane = DSD_REAL_IF_SETTINGS_LANE_RIGHT;
    Run right;
    rc |= replay(wav, spec, &right);
    rc |= expect_true("IF right: published", right.have_level);
    rc |= expect_true("IF right: the right channel's peak", std::fabs(right.level.peak_dbfs - (-11.2)) < 0.3);
    rc |= expect_true("IF right: the right channel's RMS", std::fabs(right.level.rms_dbfs - (-14.2)) < 1.0);
    return rc;
}

/* --if-channel right converts the right channel alone: its tone (the left holds only quieter noise) reaches baseband
 * at twice the size mix gives it, which halves the two channels' sum. */
int
test_if_lane_right(const char* wav) {
    int rc = 0;
    RunSpec spec;
    spec.real_if = 1;
    Run mix;
    rc |= replay(wav, spec, &mix);
    spec.if_lane = DSD_REAL_IF_SETTINGS_LANE_RIGHT;
    Run right;
    rc |= replay(wav, spec, &right);
    const double at_mix = tone_magnitude(mix.log.blocks, 480U, 4800U, 3100.0);
    const double at_right = tone_magnitude(right.log.blocks, 480U, 4800U, 3100.0);
    rc |= expect_true("IF right: the right channel alone, at twice mix's size",
                      at_mix > 0.01 && std::fabs(at_right / at_mix - 2.0) < 0.05);
    return rc;
}

/* Under mix the channel that clips stands, though the other's lone full-scale spike peaks higher: a chunk of 1024
 * frames holds one spike (0.098 %, under the clip share), while the right channel clips on every frame. */
int
test_if_level_clip_split(const char* wav) {
    int rc = 0;
    RunSpec spec;
    spec.real_if = 1;
    Run run;
    rc |= replay(wav, spec, &run);
    rc |= expect_true("IF clip split: published", run.have_level);
    dsd_input_level_snapshot classified = run.level;
    dsd_input_level_classify(&classified, 0.0);
    rc |= expect_true("IF clip split: a chunk of 1024 frames", run.level.sample_count == 1024U);
    rc |= expect_true("IF clip split: the clipping channel's reading",
                      classified.status == DSD_INPUT_LEVEL_CLIPPING && run.level.clip_pct > 99.0);
    return rc;
}

/* A run-time re-plan reads a one-channel IF recording's metadata as an IF recording's: read as I/Q, a one-channel WAV
 * is refused, and a bandwidth or mode change could not plan. */
int
test_if_replan_check(const char* wav) {
    std::unique_ptr<dsd_opts> opts(new dsd_opts());
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
    opts->iq_replay_real_if = 1U;
    dsd_real_if_settings_default(&opts->real_if);
    DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", wav);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", wav);
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) != 0 || !ctx || rtl_stream_start(ctx) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not start the IF replay of %s\n", wav);
        if (ctx) {
            (void)rtl_stream_destroy(ctx);
        }
        return 1;
    }
    int rc = 0;
    uint32_t rate = 0U;
    int resampled = -1;
    char why[160] = {0};
    rc |= expect_true("IF: the options the replay runs plan its chain",
                      rtl_stream_replay_replan_check(opts.get(), &rate, &resampled, why, sizeof(why))
                          == RTL_STREAM_REPLAN_SAME);
    std::unique_ptr<dsd_opts> narrow(new dsd_opts(*opts));
    dsd_opts_set_rtl_dsp_bw(narrow.get(), 24, DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    rc |= expect_true("IF: an explicit 24 kHz plans another chain",
                      rtl_stream_replay_replan_check(narrow.get(), &rate, &resampled, why, sizeof(why))
                              == RTL_STREAM_REPLAN_DIFFERS
                          && rate == 24000U && resampled == 0);
    /* The band the recording carries (20 kHz at 48 kHz with a 12 kHz IF) holds a live analog request while it runs. */
    rc |= expect_true("IF: a 20 kHz NFM channel fits the band",
                      rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 20000) == 0);
    rc |= expect_true("IF: a 25 kHz NFM channel does not",
                      rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 25000) == -1);
    (void)rtl_stream_stop(ctx);
    (void)rtl_stream_destroy(ctx);
    rc |= expect_true("IF: with the replay stopped, no band holds a request",
                      rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 25000) == 0);
    return rc;
}

/* Two IF replays in turn, each with its own band, refuse the same live width: each refusal is logged, with that
 * recording's band (a refusal logs once per kind, width and rate, and a new band re-arms it). */
int
test_if_refusal_log_per_recording(const char* wav) {
    static const uint32_t kIfHz[2] = {12000U, 9000U};
    char out[8192] = {0};
    dsd_test_capture_stderr capture;
    if (dsd_test_capture_stderr_begin(&capture, "if_refusals") != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not capture stderr\n");
        return 1;
    }
    int started = 0;
    int refused = 0;
    for (size_t k = 0; k < 2U; k++) {
        std::unique_ptr<dsd_opts> opts(new dsd_opts());
        opts->audio_in_type = AUDIO_IN_RTL;
        opts->iq_replay_requested = 1;
        opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
        opts->iq_replay_real_if = 1U;
        dsd_real_if_settings_default(&opts->real_if);
        opts->real_if.if_hz = kIfHz[k];
        DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", wav);
        DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", wav);
        RtlSdrContext* ctx = NULL;
        if (rtl_stream_create(opts.get(), &ctx) == 0 && ctx && rtl_stream_start(ctx) == 0) {
            started++;
            refused += rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 25000) == -1;
            (void)rtl_stream_stop(ctx);
        }
        if (ctx) {
            (void)rtl_stream_destroy(ctx);
        }
    }
    const int ended = dsd_test_capture_stderr_end(&capture);
    const int read = dsd_test_capture_stderr_read(&capture, out, sizeof out);
    int rc = expect_true("IF refusal log: both replays ran and refused", started == 2 && refused == 2);
    rc |= expect_true("IF refusal log: the capture", ended == 0 && read == 0);
    rc |= expect_true("IF refusal log: the first recording's band", strstr(out, "wider than the 20 kHz") != nullptr);
    rc |=
        expect_true("IF refusal log: the second recording's own band", strstr(out, "wider than the 15 kHz") != nullptr);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "captured:\n%s\n", out);
    }
    return rc;
}

/* --iq-replay-freq is the centre in force when the device reopens the recording to resume it, and after each --iq-loop
 * rewind restores the opening state. */
int
test_if_centre_override(const char* wav) {
    int rc = 0;
    const uint32_t centre = 851012500U;
    RunSpec spec;
    spec.real_if = 1;
    spec.centre_hz = centre;
    spec.stop_after_sequence = 40U;
    Run stopped;
    rc |= replay(wav, spec, &stopped);
    rc |= expect_true("IF centre: the override at the start", stopped.center_hz == centre);
    rc |= expect_true("IF centre: a checkpoint", stopped.have_checkpoint);
    if (rc != 0) {
        return rc;
    }
    Run resumed;
    spec.stop_after_sequence = 0U;
    spec.resume = &stopped.checkpoint;
    rc |= replay(wav, spec, &resumed);
    rc |= expect_true("IF centre: the override after the device reopened it", resumed.center_hz == centre);
    Run looped;
    RunSpec loop_spec;
    loop_spec.real_if = 1;
    loop_spec.centre_hz = centre;
    loop_spec.loop = 1;
    loop_spec.run_passes = 2U;
    rc |= replay(wav, loop_spec, &looped);
    rc |= expect_true("IF centre: the override after a loop rewind", looped.center_hz_end == centre);
    return rc;
}

/* Whether an analog (or the M17 encoder's) monitor starts on the IF recording @p wav, read at @p if_hz, at an explicit
 * DSP bandwidth of @p bw_khz with NFM width @p nfm_width_hz (0: the default). */
int
if_monitor_starts(const char* wav, uint32_t if_hz, int bw_khz, int nfm_width_hz, int m17_encoder) {
    std::unique_ptr<dsd_opts> opts(new dsd_opts());
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
    opts->iq_replay_real_if = 1U;
    dsd_real_if_settings_default(&opts->real_if);
    opts->real_if.if_hz = if_hz;
    DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", wav);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", wav);
    dsd_opts_set_rtl_dsp_bw(opts.get(), bw_khz, DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    if (m17_encoder) {
        opts->m17encoder = 1;
    } else {
        opts->analog_only = 1;
        opts->monitor_input_audio = 1;
        opts->analog_demod = DSD_ANALOG_DEMOD_FM;
        opts->analog_nfm_bandwidth_hz = nfm_width_hz;
    }
    RtlSdrContext* ctx = NULL;
    const int started = rtl_stream_create(opts.get(), &ctx) == 0 && ctx && rtl_stream_start(ctx) == 0;
    if (ctx) {
        if (started) {
            (void)rtl_stream_stop(ctx);
        }
        (void)rtl_stream_destroy(ctx);
    }
    return started;
}

/* Below a 20 kHz DSP bandwidth the channel filter is off by default, and a monitor that keeps that default (the unset
 * NFM width, the M17 encoder's) takes the whole DSP band: on an IF recording that band must fit what the recording
 * carries. A 10 kHz IF at 48 kHz carries 16.67 kHz: an 18 kHz DSP band does not fit it, a 16 kHz one does, and an
 * explicit width turns the filter on and is held to the band itself. */
int
test_if_band_without_filter(const char* wav) {
    int rc = 0;
    rc |= expect_true("IF no filter: the whole 18 kHz DSP band past a 16.67 kHz IF band is refused",
                      !if_monitor_starts(wav, 10000U, 18, 0, 0));
    rc |= expect_true("IF no filter: the M17 encoder's monitor too", !if_monitor_starts(wav, 10000U, 18, 0, 1));
    rc |= expect_true("IF no filter: a 16 kHz DSP band fits", if_monitor_starts(wav, 10000U, 16, 0, 0));
    rc |= expect_true("IF no filter: an explicit 12.5 kHz width turns the filter on and fits",
                      if_monitor_starts(wav, 10000U, 18, 12500, 0));
    rc |= expect_true("IF no filter: at the default IF an 18 kHz DSP band fits the 20 kHz",
                      if_monitor_starts(wav, 12000U, 18, 0, 0));
    /* With the filter forced on at a 12 kHz DSP bandwidth, the unset NFM default cannot realize its 16 kHz design and
       runs the legacy WIDE plan, about 9.6 kHz there, as the M17 encoder's monitor always does: within the 15 kHz a
       9 kHz IF carries, so both run (the nominal 16 kHz would not fit). */
    (void)dsd_test_setenv("DSD_NEO_CHANNEL_LPF", "1", 1);
    dsd_neo_config_init();
    rc |= expect_true("IF filter on at 12 kHz: the unset NFM default's WIDE plan fits",
                      if_monitor_starts(wav, 9000U, 12, 0, 0));
    rc |=
        expect_true("IF filter on at 12 kHz: the M17 encoder's monitor fits", if_monitor_starts(wav, 9000U, 12, 0, 1));
    (void)dsd_test_unsetenv("DSD_NEO_CHANNEL_LPF");
    dsd_neo_config_init();
    /* A live request while a digital replay runs there is held the same way, at the rate the stream published. */
    std::unique_ptr<dsd_opts> opts(new dsd_opts());
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
    opts->iq_replay_real_if = 1U;
    dsd_real_if_settings_default(&opts->real_if);
    opts->real_if.if_hz = 10000U;
    DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", wav);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", wav);
    dsd_opts_set_rtl_dsp_bw(opts.get(), 18, DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    RtlSdrContext* ctx = NULL;
    if (rtl_stream_create(opts.get(), &ctx) == 0 && ctx && rtl_stream_start(ctx) == 0) {
        rc |= expect_true("IF no filter: a live default NFM request is refused",
                          rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 0) == -1);
        rc |= expect_true("IF no filter: a live 12.5 kHz NFM request fits",
                          rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 12500) == 0);
        (void)rtl_stream_stop(ctx);
    } else {
        rc |= expect_true("IF no filter: the digital replay starts", 0);
    }
    if (ctx) {
        (void)rtl_stream_destroy(ctx);
    }
    return rc;
}

/* An IF replay whose open fails before the stream exists (its input ring fails to initialize) leaves nothing behind: no
 * band to hold later requests, and (under ASan) none of the output ring, demod or controller it had built. */
int
test_if_band_after_failed_open(const char* wav) {
    std::unique_ptr<dsd_opts> opts(new dsd_opts());
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
    opts->iq_replay_real_if = 1U;
    dsd_real_if_settings_default(&opts->real_if);
    DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", wav);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", wav);
    rtl_stream_test_fail_input_ring_init(1);
    RtlSdrContext* ctx = NULL;
    const int started = rtl_stream_create(opts.get(), &ctx) == 0 && ctx && rtl_stream_start(ctx) == 0;
    rtl_stream_test_fail_input_ring_init(0);
    if (ctx) {
        (void)rtl_stream_destroy(ctx);
    }
    int rc = expect_true("IF: the open failed", !started);
    rc |= expect_true("IF: no band holds a request after the failed open",
                      rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, DSD_ANALOG_DEMOD_FM, 25000) == 0);
    return rc;
}

/* Under --iq-loop each pass of an IF recording starts the converter over: pass 2 is pass 1, block for block. The
 * recording ends one frame past a whole mixer period, so a rewind that kept the oscillator's phase would turn the
 * second pass a quarter turn. */
int
test_if_loop(const char* wav) {
    int rc = 0;
    Run run;
    RunSpec spec;
    spec.real_if = 1;
    spec.loop = 1;
    spec.run_passes = 2U;
    rc |= replay(wav, spec, &run);
    if (rc != 0) {
        return rc;
    }
    std::vector<const Block*> pass[2];
    for (const Block& b : run.log.blocks) {
        if (b.loop_pass < 2U) {
            pass[b.loop_pass].push_back(&b);
        }
    }
    rc |= expect_true("IF loop: both passes ran", !pass[0].empty() && pass[1].size() >= pass[0].size());
    for (size_t i = 0; rc == 0 && i < pass[0].size(); i++) {
        rc |= expect_true("IF loop: the second pass repeats the first", pass[0][i]->floats == pass[1][i]->floats);
    }
    return rc;
}

} // namespace

/* A replay whose open fails before the stream exists (its input ring fails to initialize) fails cleanly: under ASan
 * nothing it built (the output ring, the demod, the controller) is left behind, and the next open of the same
 * recording runs. */
static int
test_open_fails_before_the_stream(const char* meta) {
    std::unique_ptr<dsd_opts> opts(new dsd_opts());
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->iq_replay_requested = 1;
    opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
    DSD_SNPRINTF(opts->iq_replay_path, sizeof(opts->iq_replay_path), "%s", meta);
    DSD_SNPRINTF(opts->audio_in_dev, sizeof(opts->audio_in_dev), "iqreplay:%s", meta);
    int rc = 0;
    for (int fail = 1; fail >= 0; fail--) {
        rtl_stream_test_fail_input_ring_init(fail);
        RtlSdrContext* ctx = NULL;
        const int started = rtl_stream_create(opts.get(), &ctx) == 0 && ctx && rtl_stream_start(ctx) == 0;
        rtl_stream_test_fail_input_ring_init(0);
        if (ctx) {
            if (started) {
                (void)rtl_stream_stop(ctx);
            }
            (void)rtl_stream_destroy(ctx);
        }
        rc |= expect_true(fail ? "an open whose input ring fails, fails" : "the next open runs", started == !fail);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    const std::vector<uint8_t> payload = tone_payload(kCaptureSamples);
    char meta[DSD_TEST_PATH_MAX];
    if (write_capture(payload, meta, sizeof(meta)) != 0) {
        return 1;
    }
    rc |= test_resume_after_mute(meta);
    rc |= test_resume_after_retune(meta);
    rc |= test_resume_after_loop(meta);
    rc |= test_explicit_request_beats_the_recording(meta);
    rc |= test_replan_check(meta);
    rc |= test_running_resample_policy(meta);
    rc |= test_open_fails_before_the_stream(meta);
    char wav[DSD_TEST_PATH_MAX];
    char mono[DSD_TEST_PATH_MAX];
    char offsets[DSD_TEST_PATH_MAX];
    char clip_split[DSD_TEST_PATH_MAX];
    char odd[DSD_TEST_PATH_MAX];
    char dc_left[DSD_TEST_PATH_MAX];
    if (write_if_wav("if.wav", IfWav::TONE_RIGHT, wav, sizeof(wav)) != 0
        || write_if_wav("if_mono.wav", IfWav::TONE_MONO, mono, sizeof(mono)) != 0
        || write_if_wav("if_dc.wav", IfWav::DC_ONLY, offsets, sizeof(offsets)) != 0
        || write_if_wav("if_clip.wav", IfWav::CLIP_SPLIT, clip_split, sizeof(clip_split)) != 0
        || write_if_wav("if_odd.wav", IfWav::TONE_ODD, odd, sizeof(odd)) != 0
        || write_if_wav("if_dc_left.wav", IfWav::DC_LEFT, dc_left, sizeof(dc_left)) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not write the IF recordings\n");
        rc = 1;
    } else {
        rc |= test_if_resume(wav);
        rc |= test_if_loop(odd);
        rc |= test_if_level(wav);
        rc |= test_if_level_offsets(offsets);
        rc |= test_if_level_clip_split(clip_split);
        rc |= test_if_level_offset_beside_signal(dc_left);
        rc |= test_if_lane_right(wav);
        rc |= test_if_centre_override(wav);
        rc |= test_if_refusal_log_per_recording(wav);
        rc |= test_if_band_after_failed_open(wav);
        rc |= test_if_band_without_filter(wav);
        rc |= test_if_replan_check(mono);
    }
    static const char* const kFiles[] = {"capture.iq",  "capture.iq.json", "if.wav",         "if_mono.wav", "if_dc.wav",
                                         "if_clip.wav", "if_odd.wav",      "if_dc_left.wav", NULL};
    for (const std::string& dir : g_dirs) {
        if (dsd_test_remove_temp_dir(dir.c_str(), kFiles) != 0) {
            DSD_FPRINTF(stderr, "FAIL: could not remove %s\n", dir.c_str());
            rc = 1;
        }
    }
    if (rc == 0) {
        printf("IO_RTL_REPLAY_RESUME: OK\n");
    }
    return rc;
}
