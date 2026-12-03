// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* ENGINE_NO_CARRIER_RESET cases: the live decode loop: -Y quiet checks, P25 beats, trunk scan quiet targets. */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/scan_profile.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/protocol_dispatch.h>
#include <dsd-neo/engine/scan_voice_gate.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/protocol/tetra/tetra.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/trunk_scan_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "analog_call_test_support.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/io/rtl_stream_fwd.h"
#include "no_carrier_reset_fixture.h"
#include "test_support.h"

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/frontend_runtime.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/io/signal_measure.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <dsd-neo/runtime/rtl_stream_io_hooks.h>
#include "../../src/app_control/commands_internal.h"
#include "checked_media_test_support.h"
#include "engine_hooks_install.h"
#include "scan_landing.h"
#include "scan_owner.h"
#include "scan_quiet.h"
#include "scan_step_untyped.h"
#endif

#ifdef DSD_NEO_TEST_RTL_WRAP
#include "engine_test_support.h"
#endif

#if defined(USE_RADIO) && defined(DSD_NEO_TEST_RTL_WRAP)
/*
 * Issue #834 (B1, B2): the live loop (dsd_engine_test_live_scanner_run()) over an input that goes silent, with the real
 * frame-sync hunt, the real symbol reader, the engine's frame-sync hooks and the real interruption routing, on the TEST
 * decode clock. A silent UDP input waits in its slices on the fake realtime clock (__wrap_dsd_sleep_ms()), each one
 * moving the decode clock by its length too, so the PCM read's realtime stream pause is the decode time it spans and
 * takes no real time; a stalled RTL stream comes back DSD_RTL_READ_IDLE
 * to a read that asks for the bound, 100 ms of decode time each, and a read that does not ask waits, as the real one
 * does, until the stall ends. A scan step or a command the silence held back shows by when it happened: before the
 * input came back, or only after.
 */
#define LIVE_T0_NS        1800000000000000000ULL
#define LIVE_NS_PER_MS    1000000ULL
#define LIVE_SAMPLE_NS    20833ULL /* one 48 kHz sample */
#define LIVE_RTL_READ_MAX 480U
#define LIVE_PASS_CAP     200
#define LIVE_UDP          (-1) /* the input is UDP, not an RTL output kind (RTL_STREAM_OUTPUT_AUDIO_MONITOR is 0) */
#define LIVE_RTL_IDLE_NS  (100ULL * LIVE_NS_PER_MS)

static struct {
    uint64_t now_ns;
    uint64_t silent_until_ns; /* the input delivers nothing until the decode clock reaches this */
    uint64_t command_at_ns;   /* once the decode clock reaches this in the silence, command_id is queued (0: none) */
    int command_id;
    int command_queued;
    int monitor_idle; /* the stalled RTL read is an idle analog monitor's: success with 0 samples, every 100 ms */
    int bounded_reads;
    /* What a case watches for (live_run_until()), asked at every read and after every pass, and the decode time (ms
       from LIVE_T0_NS) it first answered 1 at, or -1. */
    int (*watch)(const dsd_opts* opts, const dsd_state* state);
    const dsd_opts* opts;
    const dsd_state* state;
    int64_t seen_ms;
    int tunes_when_seen; /* the tunes made by then (live_tunes()) */
} g_live;

/* The tunes the scan made: rigctl's on a PCM input, the RTL stream's on a radio one. */
static int
live_tunes(void) {
    return g_live.opts && g_live.opts->audio_in_type == AUDIO_IN_RTL ? g_rtl_tune_calls : g_rigctl_setfreq_calls;
}

static void
live_clock_set(uint64_t now_ns) {
    g_live.now_ns = now_ns;
    dsd_decode_clock_test_set_ns(now_ns);
}

static uint64_t
live_elapsed_ms(void) {
    return (g_live.now_ns - LIVE_T0_NS) / LIVE_NS_PER_MS;
}

static void
live_watch(void) {
    if (g_live.watch && g_live.seen_ms < 0 && g_live.watch(g_live.opts, g_live.state)) {
        g_live.seen_ms = (int64_t)live_elapsed_ms();
        g_live.tunes_when_seen = live_tunes();
    }
}

/* The command a frontend posts while the input is silent, once its time came. */
static void
live_queue_command_if_due(void) {
    if (g_live.command_at_ns != 0U && !g_live.command_queued && g_live.now_ns >= g_live.command_at_ns) {
        g_live.command_queued = dsd_app_command_action(g_live.command_id) > 0;
    }
}

static int
live_udp_read_sample_wait(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    (void)opts;
    live_watch();
    if (g_live.now_ns < g_live.silent_until_ns) {
        dsd_sleep_ms(timeout_ms);
        live_clock_set(g_live.now_ns + (uint64_t)timeout_ms * LIVE_NS_PER_MS);
        live_queue_command_if_due();
        return -1;
    }
    *out = 0;
    live_clock_set(g_live.now_ns + LIVE_SAMPLE_NS);
    return 1;
}

static int
live_rtl_read_ex2(void* rtl_ctx, float* out, uint8_t* flags, size_t count, int* out_got, int wants) {
    (void)rtl_ctx;
    *out_got = 0;
    live_watch();
    if (g_live.now_ns < g_live.silent_until_ns) {
        if (g_live.monitor_idle) {
            live_clock_set(g_live.now_ns + LIVE_RTL_IDLE_NS);
            live_queue_command_if_due();
            return 0;
        }
        if ((wants & DSD_RTL_READ_WANT_IDLE_BOUND) != 0) {
            g_live.bounded_reads++;
            live_clock_set(g_live.now_ns + LIVE_RTL_IDLE_NS);
            live_queue_command_if_due();
            return DSD_RTL_READ_IDLE;
        }
        /* A read that does not ask for the bound waits for the stream, as the real one does. */
        live_clock_set(g_live.silent_until_ns);
        live_queue_command_if_due();
    }
    const size_t n = count < LIVE_RTL_READ_MAX ? count : LIVE_RTL_READ_MAX;
    for (size_t i = 0; i < n; i++) {
        out[i] = 0.0f;
        if (flags) {
            flags[i] = 0U;
        }
    }
    live_clock_set(g_live.now_ns + (uint64_t)n * LIVE_SAMPLE_NS);
    *out_got = (int)n;
    return 0;
}

static int
live_rtl_read_ex(void* rtl_ctx, float* out, uint8_t* flags, size_t count, int* out_got) {
    return live_rtl_read_ex2(rtl_ctx, out, flags, count, out_got, 0);
}

static int
live_rtl_read(void* rtl_ctx, float* out, size_t count, int* out_got) {
    return live_rtl_read_ex2(rtl_ctx, out, NULL, count, out_got, 0);
}

static double
live_rtl_pwr(const void* rtl_ctx) {
    (void)rtl_ctx;
    return 0.0;
}

static int g_live_output_kind = RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR;

static int
live_output_kind(void) {
    return g_live_output_kind;
}

static unsigned int
live_output_rate_hz(void) {
    return 48000U;
}

static int
live_symbol_profile(int* out_symbol_rate_hz, int* out_levels, int* out_channel_profile) {
    if (out_symbol_rate_hz) {
        *out_symbol_rate_hz = g_live_output_kind == RTL_STREAM_OUTPUT_AUDIO_MONITOR ? 0 : 4800;
    }
    if (out_levels) {
        *out_levels = 2;
    }
    if (out_channel_profile) {
        *out_channel_profile = 0;
    }
    return 0;
}

static uint32_t
live_stream_generation(void) {
    return 1U;
}

/* The live loop's session: the engine's frame-sync hooks, the frontend runtime (the command queue the pump drains), the
   TEST decode clock at LIVE_T0_NS, an input silent for @p silent_ms, and the input: UDP (@p output_kind LIVE_UDP, on
   the fake realtime clock), or a live RTL stream of @p output_kind. */
static void
live_session_start(dsd_opts* opts, dsd_state* state, int output_kind, uint64_t silent_ms) {
    DSD_MEMSET(&g_live, 0, sizeof g_live);
    g_live.opts = opts;
    g_live.state = state;
    g_live.seen_ms = -1;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    dsd_decode_clock_use_test(LIVE_T0_NS);
    live_clock_set(LIVE_T0_NS);
    g_live.silent_until_ns = LIVE_T0_NS + silent_ms * LIVE_NS_PER_MS;
    dsd_engine_frame_sync_hooks_install();
    if (output_kind == LIVE_UDP) {
        g_live_realtime_ms = __real_dsd_realtime_mono_ms();
        g_live_fake_realtime = 1;
        opts->audio_in_type = AUDIO_IN_UDP;
        dsd_net_audio_input_hooks_set(&(dsd_net_audio_input_hooks){.udp_read_sample_wait = live_udp_read_sample_wait});
    } else {
        g_live_output_kind = output_kind;
        opts->audio_in_type = AUDIO_IN_RTL;
        state->rtl_ctx = (RtlSdrContext*)state;
        dsd_rtl_stream_io_hooks_set(&(dsd_rtl_stream_io_hooks){.read = live_rtl_read,
                                                               .return_pwr = live_rtl_pwr,
                                                               .read_ex = live_rtl_read_ex,
                                                               .read_ex2 = live_rtl_read_ex2});
        static const dsd_rtl_stream_metrics_hooks metrics = {
            .output_rate_hz = live_output_rate_hz,
            .output_kind = live_output_kind,
            .symbol_profile = live_symbol_profile,
            .stream_generation = live_stream_generation,
        };
        dsd_rtl_stream_metrics_hooks_set(&metrics);
    }
    dsd_app_frontend_runtime_start(opts, state);
}

static void
live_session_stop(dsd_opts* opts, dsd_state* state) {
    g_live_fake_realtime = 0;
    dsd_app_frontend_runtime_stop();
    dsd_frame_sync_hooks_set(NULL);
    dsd_net_audio_input_hooks_set(NULL);
    dsd_rtl_stream_io_hooks_set(NULL);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_trunk_tuning_requests_reset();
    g_rigctl_setfreq_ok = 0;
    g_live_output_kind = RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR;
    state->rtl_ctx = NULL;
    dsd_decode_clock_use_system();
    free_test_runtime(opts, state);
}

/* Run the live loop pass by pass until @p moved answers 1 (asked at every read and after every pass), until 2 s of
   decode time past the silence, or for LIVE_PASS_CAP passes. Returns the decode time (ms from LIVE_T0_NS) @p moved
   first answered 1 at, or -1. */
static int64_t
live_run_until(dsd_opts* opts, dsd_state* state, int (*moved)(const dsd_opts* opts, const dsd_state* state)) {
    g_live.watch = moved;
    g_live.seen_ms = -1;
    const uint64_t give_up_ms = (g_live.silent_until_ns - LIVE_T0_NS) / LIVE_NS_PER_MS + 2000U;
    for (int pass = 0; pass < LIVE_PASS_CAP && g_live.seen_ms < 0 && live_elapsed_ms() <= give_up_ms; pass++) {
        dsd_engine_test_live_scanner_run(opts, state, 1);
        live_watch();
    }
    g_live.watch = NULL;
    return g_live.seen_ms;
}

/* An untyped -Y list of two rows over the input, its hangtime (whole seconds) counted from LIVE_T0_NS. */
static void
live_y_list(dsd_opts* opts, dsd_state* state, long int base_hz) {
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 1;
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        opts->use_rigctl = 1;
        opts->rigctl_sockfd = DSD_INVALID_SOCKET;
        opts->setmod_bw = 0;
        g_rigctl_setfreq_ok = 1;
        g_rigctl_setfreq_calls = 0;
    }
    state->trunk_lcn_freq[0] = base_hz;
    state->trunk_lcn_freq[1] = base_hz + 1000000L;
    state->lcn_freq_count = 2;
    state->lcn_freq_roll = 0;
    state->last_cc_sync_time = dsd_decode_time();
    seed_visit_anchor(state, dsd_decode_now_mono_s());
}

static int
live_y_stepped(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return live_tunes() > 0;
}

/* The dwell live_trunk_scan() writes for its targets. */
static int g_live_trunk_dwell_ms = 250;

/* A trunk scan of two digital conventional targets at the shortest dwell (g_live_trunk_dwell_ms) over the input; the
   first is on air. */
static int
live_trunk_scan(dsd_opts* opts, dsd_state* state, char* path, size_t path_size, long int base_hz) {
    const int fd = dsd_test_mkstemp(path, path_size, "live-trunk-scan-");
    if (fd < 0) {
        return -1;
    }
    dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        return -1;
    }
    DSD_FPRINTF(fp,
                "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                "first,dmr-conventional,%ld,,%d,250,\n"
                "second,dmr-conventional,%ld,,%d,250,\n",
                base_hz, g_live_trunk_dwell_ms, base_hz + 1000000L, g_live_trunk_dwell_ms);
    (void)fclose(fp);
    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){.tune_to_freq_request = dsd_engine_trunk_tune_to_freq_request,
                                                        .tune_to_cc_request = dsd_engine_trunk_tune_to_cc_request,
                                                        .return_to_cc_request = dsd_engine_return_to_cc_request});
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        opts->use_rigctl = 1;
        opts->rigctl_sockfd = DSD_INVALID_SOCKET;
        opts->setmod_bw = 0;
        g_rigctl_setfreq_ok = 1;
    }
    opts->trunk_scan_enabled = 1;
    DSD_SNPRINTF(opts->trunk_scan_lists[0].path, sizeof opts->trunk_scan_lists[0].path, "%s", path);
    opts->trunk_scan_list_count = 1;
    char err[256] = {0};
    if (dsd_engine_trunk_scan_init(opts, state, err, sizeof err) != 0) {
        DSD_FPRINTF(stderr, "live trunk scan init: %s\n", err);
        return -1;
    }
    g_rtl_tune_calls = 0;
    g_rigctl_setfreq_calls = 0;
    return 0;
}

static long int g_live_second_hz = 0;

static int
live_trunk_scan_advanced(const dsd_opts* opts, const dsd_state* state) {
    (void)state;
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        return g_rtl_tune_calls > 0 && g_rtl_tune_freq == (uint32_t)g_live_second_hz;
    }
    return g_rigctl_setfreq_calls > 0 && g_rigctl_setfreq_freq == g_live_second_hz;
}

/*
 * A P25 watchdog beat met in a hunt read: the live loop over a scripted C4FM PCM input on UDP, with the engine's hooks
 * and the real P25 trunk state machine following a voice channel it is told to release. The beat is posted at a
 * scripted read inside the hunt, and that read finds nothing buffered, so its tick runs there, on this (the decoder)
 * thread, and tunes back to the control channel. The stream goes on with the control channel's P25p1 word. The first
 * frame after the return dispatches (the frame-sync gate takes the generation after the tune), and the control
 * channel's sync stamp it carries is no earlier than the return.
 */
enum {
    WD6_SPS = 10,          /* 48 kHz over 4800 symbols/s */
    WD6_BEAT_SYMBOL = 150, /* the read the beat is posted at: before the hunt's 300-symbol checkpoint */
    WD6_WORD_GAP = 12,     /* the control channel's word starts this many symbols after the beat */
    WD6_STREAM_SYMBOLS = 900,
    WD6_VOICE_CHANNEL = 0x1234,
};

static const long int WD6_CC_HZ = 851000000L;
static const long int WD6_VC_HZ = 852000000L;

static struct {
    long sample;
    int beat_posted;
    int beat_reads;
    int returned;
    double return_s;
    long return_sample;
    uint64_t return_realtime_ms;
    int frames;
    int first_sync;
    double first_cc_stamp_s;
} g_wd6;

static _Thread_local int t_wd6_decoder = 0;
static dsd_state* g_wd6_state = NULL;
static int g_wd6_off_thread_tunes = 0;

/* The voice channel's word the between-frame case dispatches first (WD_PENDING_BEAT_IN_FRAME), before the beat. */
enum { WD6_VC_WORD_SYMBOL = 60 };

static int g_wd6_vc_word = 0;

/* Where the control channel's word starts: WD6_WORD_GAP symbols after the beat, or at the beat's own symbol (the zero-gap
   cases: the word's first symbol is the one the handed-back read never committed). */
static long g_wd6_word_symbol = WD6_BEAT_SYMBOL + WD6_WORD_GAP;

static int
wd6_level(long symbol) {
    if (symbol >= g_wd6_word_symbol && symbol < g_wd6_word_symbol + 24) {
        return P25P1_SYNC[symbol - g_wd6_word_symbol] == '1' ? 3 : -3;
    }
    if (g_wd6_vc_word && symbol >= WD6_VC_WORD_SYMBOL && symbol < WD6_VC_WORD_SYMBOL + 24) {
        return P25P1_SYNC[symbol - WD6_VC_WORD_SYMBOL] == '1' ? 3 : -3;
    }
    /* Data: a fixed scramble of the four levels. */
    static const int k_levels[4] = {3, 1, -1, -3};
    const uint32_t h = (uint32_t)symbol * 2654435761U;
    return k_levels[(h >> 13) & 3U];
}

/* A return the receiver answers PENDING (an RTL retune applied on the stream's own thread), which lands at the first
   sleep or read on the decoder thread after it: a decoder that hunted on would read the new carrier's samples under the
   tuning generation it took before the landing. */
static struct {
    int pending_returns;
    uint64_t request;
    int landed;
    int fail_first; /* the first return lands failed, and the state machine's next tick makes another */
    int failed;
} g_wd7;

static dsd_trunk_tune_result
wd7_return_to_cc(dsd_opts* opts, dsd_state* state, uint64_t request_id) {
    (void)opts;
    (void)state;
    if (!g_wd7.pending_returns) {
        return DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    g_wd7.request = request_id;
    return DSD_TRUNK_TUNE_RESULT_PENDING;
}

static dsd_trunk_tune_result
wd7_tune_to_cc(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)freq;
    (void)ted_sps;
    return wd7_return_to_cc(opts, state, request_id);
}

static void
wd7_land(void) {
    if (g_wd7.request == 0U) {
        return;
    }
    const uint64_t request = g_wd7.request;
    g_wd7.request = 0U;
    if (g_wd7.fail_first && !g_wd7.failed) {
        g_wd7.failed = 1;
        dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_FAILED);
        return;
    }
    g_wd7.landed++;
    g_wd6.returned = 1;
    g_wd6.return_s = dsd_decode_now_mono_s();
    g_wd6.return_sample = g_wd6.sample;
    dsd_trunk_tuning_request_publish(request, DSD_TRUNK_TUNE_RESULT_OK);
}

static int
wd6_udp_read(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    (void)opts;
    /* A return still in flight lands before any read after it: the receiver applies it on its own time, and every
       sample read after that is the new carrier's. */
    wd7_land();
    const long symbol = g_wd6.sample / WD6_SPS;
    if (symbol == WD6_BEAT_SYMBOL && !g_wd6.beat_posted) {
        /* The release the beat's tick makes, asked for here (on the decoder thread, which owns the field) so the
           decoder's own once-a-second tick at the hunt's entry has nothing to release before the beat. */
        g_wd6.beat_posted = 1;
        g_wd6_state->p25_sm_force_release = 1;
        p25_sm_watchdog_request_tick();
    }
    /* The read at the beat finds nothing buffered while the beat stands (a short pause in the sender). */
    if (g_wd6.beat_posted && p25_sm_watchdog_tick_wanted() && g_wd6.beat_reads < 4) {
        g_wd6.beat_reads++;
        dsd_sleep_ms(timeout_ms);
        live_clock_set(g_live.now_ns + (uint64_t)timeout_ms * LIVE_NS_PER_MS);
        return -1;
    }
    if (symbol >= WD6_STREAM_SYMBOLS) {
        dsd_exitflag_store(1);
        return -1;
    }
    *out = (int16_t)(wd6_level(symbol) * 3000);
    g_wd6.sample++;
    live_clock_set(g_live.now_ns + LIVE_SAMPLE_NS);
    return 1;
}

static void
wd6_setfreq(long int freq) {
    if (!t_wd6_decoder) {
        g_wd6_off_thread_tunes++;
    }
    if (freq == WD6_CC_HZ && !g_wd6.returned) {
        g_wd6.returned = 1;
        g_wd6.return_s = dsd_decode_now_mono_s();
        g_wd6.return_sample = g_wd6.sample;
        g_wd6.return_realtime_ms = g_live_realtime_ms;
    }
}

static int
wd6_process_frame(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    if (g_wd6_vc_word && !g_wd6.beat_posted) {
        /* The voice channel's frame: a beat the watchdog posts while it decodes, with the release it makes, serviced
           between frames (live_scanner_process_synced_frames()). */
        g_wd6.beat_posted = 1;
        g_wd6_state->p25_sm_force_release = 1;
        p25_sm_watchdog_request_tick();
        return 1;
    }
    if (g_wd6.returned && g_wd6.frames++ == 0) {
        g_wd6.first_sync = state->synctype;
        g_wd6.first_cc_stamp_s = state->last_cc_sync_time_m;
        dsd_exitflag_store(1);
    }
    return 1; /* the frame is noted, not decoded */
}

enum { WD_RIGCTL = 0, WD_PENDING = 1, WD_PENDING_BEAT_IN_FRAME = 2, WD_PENDING_REPLACED = 3, WD_DEVICE_STALL = 4 };

/* A sound card that stops delivering at the beat's read for 3 s of real time (a suspended source, a capture timeout):
   dsd_audio_read_held() holds nothing while it stalls, and a blocking dsd_audio_read() waits the stall out. */
struct wd8_card_state g_wd8;

/* A hunt read on a card that holds its samples reads none of the clock for them: a deadline is for a wait. */
void
wd8_note_clock_read(void) {
    if (g_wd8.active && g_live_realtime_ms >= g_wd8.stall_until_ms) {
        g_wd8.ready_clock_reads++;
    }
}

int
wd8_device_next(int16_t* out, int blocking) {
    const long symbol = g_wd6.sample / WD6_SPS;
    if (symbol == WD6_BEAT_SYMBOL && !g_wd6.beat_posted) {
        g_wd6.beat_posted = 1;
        g_wd6_state->p25_sm_force_release = 1;
        p25_sm_watchdog_request_tick();
        g_wd8.stall_until_ms = g_live_realtime_ms + 3000U;
    }
    if (g_live_realtime_ms < g_wd8.stall_until_ms) {
        if (!blocking) {
            return 0;
        }
        live_clock_set(g_live.now_ns + (g_wd8.stall_until_ms - g_live_realtime_ms) * LIVE_NS_PER_MS);
        g_live_realtime_ms = g_wd8.stall_until_ms;
    }
    if (symbol >= WD6_STREAM_SYMBOLS) {
        dsd_exitflag_store(1);
        *out = 0;
        return 1;
    }
    *out = (int16_t)(wd6_level(symbol) * 3000);
    g_wd6.sample++;
    live_clock_set(g_live.now_ns + LIVE_SAMPLE_NS);
    return 1;
}

static int
run_live_p25_beat_in_a_read(int mode) {
    const int pending_return = mode != WD_RIGCTL && mode != WD_DEVICE_STALL;
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, LIVE_UDP, 0U);
    dsd_net_audio_input_hooks_set(&(dsd_net_audio_input_hooks){.udp_read_sample_wait = wd6_udp_read});
    DSD_MEMSET(&g_wd8, 0, sizeof g_wd8);
    if (mode == WD_DEVICE_STALL) {
        g_wd8.active = 1;
        opts->audio_in_type = AUDIO_IN_PULSE;
        opts->audio_in_stream = (dsd_audio_stream*)&g_wd8; /* opaque to the fakes */
    }
    DSD_MEMSET(&g_wd6, 0, sizeof g_wd6);
    g_wd6.first_sync = DSD_SYNC_NONE;
    g_wd6_off_thread_tunes = 0;
    t_wd6_decoder = 1;
    opts->frame_dstar = opts->frame_x2tdma = opts->frame_p25p2 = opts->frame_nxdn48 = opts->frame_nxdn96 = 0;
    opts->frame_dmr = opts->frame_provoice = opts->frame_dpmr = opts->frame_ysf = opts->frame_m17 = 0;
    opts->frame_tetra = 0;
    opts->frame_p25p1 = 1;
    opts->trunk_enable = 1;
    opts->trunk_tune_group_calls = 1;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->setmod_bw = 0;
    g_rigctl_setfreq_ok = 1;
    state->p25_cc_freq = state->trunk_cc_freq = WD6_CC_HZ;
    state->trunk_chan_map[WD6_VOICE_CHANNEL] = WD6_VC_HZ;
    dsd_trunk_recovery_note_protocol(state, DSD_TRUNK_RECOVERY_P25);
    dsd_engine_trunk_tuning_hooks_install();
    DSD_MEMSET(&g_wd7, 0, sizeof g_wd7);
    g_wd6_vc_word = mode == WD_PENDING_BEAT_IN_FRAME;
    g_wd7.fail_first = mode == WD_PENDING_REPLACED;
    if (pending_return) {
        g_wd7.pending_returns = 1;
        dsd_trunk_tuning_hooks_set(
            (dsd_trunk_tuning_hooks){.tune_to_freq_request = dsd_engine_trunk_tune_to_freq_request,
                                     .tune_to_cc_request = wd7_tune_to_cc,
                                     .return_to_cc_request = wd7_return_to_cc});
    }
    dsd_engine_set_decoder_thread(1);

    /* A followed voice channel. */
    p25_sm_ctx_t* ctx = p25_sm_get_ctx();
    p25_sm_init_ctx(ctx, opts, state);
    p25_sm_event_t grant = p25_sm_ev_group_grant(WD6_VOICE_CHANNEL, WD6_VC_HZ, 1234, 42, 0);
    p25_sm_tick_guard_enter();
    p25_sm_event(ctx, opts, state, &grant);
    p25_sm_tick_guard_leave();
    g_wd6_state = state;
    const int followed = ctx->state == P25_SM_TUNED && g_rigctl_setfreq_freq == WD6_VC_HZ;

    g_setfreq_observer = pending_return ? NULL : wd6_setfreq;
    g_sleep_observer = pending_return ? wd7_land : NULL;
    g_process_frame_observer = wd6_process_frame;
    dsd_exitflag_store(0);
    for (int pass = 0; pass < LIVE_PASS_CAP && dsd_exitflag_load() == 0; pass++) {
        dsd_engine_test_live_scanner_run(opts, state, 1);
    }
    dsd_exitflag_store(0);
    g_setfreq_observer = NULL;
    g_sleep_observer = NULL;
    g_process_frame_observer = NULL;
    g_wd6_vc_word = 0;
    g_wd8.active = 0;
    opts->audio_in_stream = NULL;
    t_wd6_decoder = 0;
    g_wd6_state = NULL;

    int rc = 0;
    if (!followed) {
        DSD_FPRINTF(stderr, "FAIL: the grant was not followed (state %d)\n", (int)ctx->state);
        rc = 1;
    }
    static const char* const k_mode[] = {"rigctl return", "pending return", "pending return from a beat in a frame",
                                         "pending return replacing a failed one", "return on a stalled sound card"};
    const int in_read = mode == WD_RIGCTL || mode == WD_PENDING || mode == WD_DEVICE_STALL;
    if (mode == WD_DEVICE_STALL && (g_wd8.held_samples == 0UL || g_wd8.ready_clock_reads * 10UL > g_wd8.held_samples)) {
        DSD_FPRINTF(stderr,
                    "FAIL: the hunt read the clock %lu times for %lu samples a sound card held ready (a deadline is "
                    "for a wait)\n",
                    g_wd8.ready_clock_reads, g_wd8.held_samples);
        rc = 1;
    }
    if (mode == WD_DEVICE_STALL && (!g_wd6.returned || g_wd6.return_realtime_ms >= g_wd8.stall_until_ms)) {
        DSD_FPRINTF(stderr,
                    "FAIL: a stalled sound card held the beat's return until it resumed (returned %d at %llu ms, "
                    "the stall ended at %llu ms)\n",
                    g_wd6.returned, (unsigned long long)g_wd6.return_realtime_ms,
                    (unsigned long long)g_wd8.stall_until_ms);
        rc = 1;
    }
    if (!g_wd6.returned || (in_read && g_wd6.return_sample / WD6_SPS != WD6_BEAT_SYMBOL)
        || (pending_return && g_wd7.landed != 1) || (mode == WD_PENDING_REPLACED && !g_wd7.failed)) {
        DSD_FPRINTF(stderr,
                    "FAIL: the beat's tick did not return where expected (%s, returned %d, symbol %ld, landed %d, "
                    "failed %d)\n",
                    k_mode[mode], g_wd6.returned, g_wd6.return_sample / WD6_SPS, g_wd7.landed, g_wd7.failed);
        rc = 1;
    }
    if (g_wd6_off_thread_tunes != 0) {
        DSD_FPRINTF(stderr, "FAIL: a tune ran off the decoder thread\n");
        rc = 1;
    }
    if (g_wd6.frames == 0 || !DSD_SYNC_IS_P25P1(g_wd6.first_sync)) {
        DSD_FPRINTF(stderr,
                    "FAIL: the control channel's first frame after the %s was not dispatched (frames %d, sync %d)\n",
                    k_mode[mode], g_wd6.frames, g_wd6.first_sync);
        rc = 1;
    } else if (g_wd6.first_cc_stamp_s + 1e-6 < g_wd6.return_s) {
        DSD_FPRINTF(stderr,
                    "FAIL: the first frame after the return carried a sync stamp of %.6f s, before the return at "
                    "%.6f s\n",
                    g_wd6.first_cc_stamp_s, g_wd6.return_s);
        rc = 1;
    }
    dsd_engine_set_decoder_thread(0);
    p25_sm_init_ctx(ctx, opts, state);
    live_session_stop(opts, state);
    return rc;
}

static int
test_live_p25_beat_in_a_read(void) {
    return run_live_p25_beat_in_a_read(WD_RIGCTL);
}

/* The same return answered PENDING, landing on the receiver's own time after the hand-back: the hunt after it takes the
   tuning generation of the landing, and the control channel's first frame dispatches. */
static int
test_live_p25_beat_pending_return_lands_before_the_next_hunt(void) {
    return run_live_p25_beat_in_a_read(WD_PENDING);
}

/* A beat posted while a frame decodes is serviced between frames (live_scanner_process_synced_frames()), and its
   return answered PENDING: the inner loop starts no hunt either until it lands. */
static int
test_live_p25_beat_in_a_frame_pending_return_lands_before_the_next_hunt(void) {
    return run_live_p25_beat_in_a_read(WD_PENDING_BEAT_IN_FRAME);
}

/* The first return lands failed, and the state machine's next tick makes another, PENDING too: the hunt waits for the
   one in flight, not the one the hand-back carried. */
static int
test_live_p25_replaced_pending_return_lands_before_the_next_hunt(void) {
    return run_live_p25_beat_in_a_read(WD_PENDING_REPLACED);
}

/* A sound card that stops delivering while the hunt reads it: the hunt read waits in bounded slices on what the device
   holds (dsd_audio_read_held()), so the beat's tick still runs, and returns the receiver to the control channel during
   the stall, not once the card resumes. A sample the card holds ready costs no clock read. */
static int
test_live_p25_beat_on_a_stalled_sound_card(void) {
    return run_live_p25_beat_in_a_read(WD_DEVICE_STALL);
}

/* A read the return handed back committed no symbol: the carrier boundary is the last symbol it did commit, so a word
   whose first symbol is the next one read (no gap after the return) is whole on the new carrier and dispatches, on a
   rigctl return, a pending one, and one on a stalled sound card. */
static int
test_live_p25_word_at_once_after_a_return_in_a_read(void) {
    static const int k_modes[] = {WD_RIGCTL, WD_PENDING, WD_DEVICE_STALL};
    int rc = 0;
    g_wd6_word_symbol = WD6_BEAT_SYMBOL;
    for (size_t i = 0; i < sizeof k_modes / sizeof k_modes[0]; i++) {
        rc |= run_live_p25_beat_in_a_read(k_modes[i]);
    }
    g_wd6_word_symbol = WD6_BEAT_SYMBOL + WD6_WORD_GAP;
    return rc;
}

static int
live_expect_between(const char* label, int64_t got_ms, int64_t min_ms, int64_t max_ms) {
    if (got_ms < min_ms || got_ms > max_ms) {
        DSD_FPRINTF(stderr, "FAIL: %s at %lld ms, want [%lld, %lld] ms\n", label, (long long)got_ms, (long long)min_ms,
                    (long long)max_ms);
        return 1;
    }
    return 0;
}

/* B1/B2: -Y over an input that went silent steps at its hangtime (more than one whole second since the row's last
   sync: two seconds from LIVE_T0_NS), within one bounded pass, long before the input comes back. */
static int
test_live_y_steps_over_a_silent_input(int output_kind, const char* what, uint64_t silent_ms) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, output_kind, silent_ms);
    live_y_list(opts, state, output_kind != LIVE_UDP ? 991012500L : 992012500L);
    const int64_t stepped_ms = live_run_until(opts, state, live_y_stepped);
    char label[128];
    DSD_SNPRINTF(label, sizeof label, "-Y over a silent %s steps at its hangtime", what);
    int rc = live_expect_between(label, stepped_ms, 1000, 3000);
    live_session_stop(opts, state);
    return rc;
}

/* B1/B2: a trunk scan over an input that went silent advances at its dwell (250 ms), within one bounded pass. */
static int
test_live_trunk_scan_advances_over_a_silent_input(int output_kind, const char* what, uint64_t silent_ms) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, output_kind, silent_ms);
    char path[DSD_TEST_PATH_MAX];
    const long int base_hz = output_kind != LIVE_UDP ? 993012500L : 994012500L;
    g_live_second_hz = base_hz + 1000000L;
    int rc = expect_true("live trunk scan set up", live_trunk_scan(opts, state, path, sizeof path, base_hz) == 0);
    if (rc == 0) {
        const int64_t advanced_ms = live_run_until(opts, state, live_trunk_scan_advanced);
        char label[128];
        DSD_SNPRINTF(label, sizeof label, "a trunk scan over a silent %s advances at its dwell", what);
        rc |= live_expect_between(label, advanced_ms, 250, 1500);
        dsd_engine_trunk_scan_shutdown(opts, state);
    }
    (void)remove(path);
    live_session_stop(opts, state);
    return rc;
}

static int
live_y_released(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    return state->lcn_scan_hold == 0;
}

/* B1/B2: a held -Y scan over an input that went silent takes the release a frontend sends during the silence, then
   steps at its hangtime, before the input comes back. Nothing steps while it is held. */
static int
test_live_held_y_released_over_a_silent_input(int output_kind, const char* what, uint64_t silent_ms) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, output_kind, silent_ms);
    live_y_list(opts, state, output_kind != LIVE_UDP ? 995012500L : 996012500L);
    state->lcn_scan_hold = 1;
    g_live.command_id = DSD_APP_CMD_SCAN_HOLD_TOGGLE;
    g_live.command_at_ns = LIVE_T0_NS + 2500ULL * LIVE_NS_PER_MS;
    char label[128];
    const int64_t released_ms = live_run_until(opts, state, live_y_released);
    DSD_SNPRINTF(label, sizeof label, "a held -Y scan over a silent %s takes the release", what);
    int rc = live_expect_between(label, released_ms, 2500, 3500);
    DSD_SNPRINTF(label, sizeof label, "a held -Y scan over a silent %s does not step while held", what);
    rc |= expect_true(label, released_ms >= 0 && g_live.tunes_when_seen == 0);
    const int64_t stepped_ms = live_run_until(opts, state, live_y_stepped);
    DSD_SNPRINTF(label, sizeof label, "a released -Y scan over a silent %s steps before the input comes back", what);
    rc |= live_expect_between(label, stepped_ms, released_ms, (int64_t)silent_ms - 1);
    live_session_stop(opts, state);
    return rc;
}

static int
live_payload_toggled(const dsd_opts* opts, const dsd_state* state) {
    (void)state;
    return opts->payload == 1;
}

/* B2: with no scan, a connected RTL stream that stops delivering no longer holds a queued command until it delivers
   again: the hunt read gives way to it within the bound. With nothing queued and no scan, the hunt reads on. */
static int
test_live_command_applied_over_a_stalled_rtl_stream(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, 20000U);
    opts->payload = 0;
    g_live.command_id = DSD_APP_CMD_PAYLOAD_TOGGLE;
    g_live.command_at_ns = LIVE_T0_NS + 1000ULL * LIVE_NS_PER_MS;
    const int64_t applied_ms = live_run_until(opts, state, live_payload_toggled);
    int rc = live_expect_between("a command queued during an RTL stall is applied", applied_ms, 1000, 1500);
    rc |= expect_true("the stalled hunt read asked for the bound", g_live.bounded_reads > 0);
    live_session_stop(opts, state);
    return rc;
}

/* B2: an analog -Y row on an RTL monitor that stalls (each read an idle monitor's empty one) steps at its hangtime:
   the idle read under the scan ends the pass, and noCarrier() runs. */
static int
test_live_analog_y_steps_over_an_idle_monitor(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, RTL_STREAM_OUTPUT_AUDIO_MONITOR, 20000U);
    g_live.monitor_idle = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    live_y_list(opts, state, 997012500L);
    const int64_t stepped_ms = live_run_until(opts, state, live_y_stepped);
    int rc =
        live_expect_between("an analog -Y row on an idle RTL monitor steps at its hangtime", stepped_ms, 1000, 3000);
    live_session_stop(opts, state);
    return rc;
}

/* A paused scan owns nothing (engine_scan_owns_hunt()): the operator holds the tuner. A trunk scan paused in place
   (trunk_scan_paused) or a paused -Y list (lcn_scan_paused, scanner_mode off, no resume pending) over an input that
   went silent raises no scan-idle interruption: the hunt keeps waiting until the input comes back, tuning nothing, and
   a command queued meanwhile still takes the decoder back (with no reason of its own). */
static int
test_live_paused_scan_keeps_waiting(int output_kind, const char* what, int trunk) {
    int rc = 0;
    for (int command = 0; command <= 1; command++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        live_session_start(opts, state, output_kind, 3000U);
        char path[DSD_TEST_PATH_MAX] = {0};
        const long int base_hz = 998012500L + (output_kind != LIVE_UDP ? 4000000L : 0L) + (trunk ? 2000000L : 0L);
        if (trunk) {
            g_live_second_hz = base_hz + 1000000L;
            rc |= expect_true("paused live trunk scan set up",
                              live_trunk_scan(opts, state, path, sizeof path, base_hz) == 0);
            p25_sm_tick_guard_enter();
            rc |= expect_true("live trunk scan paused in place",
                              dsd_engine_trunk_scan_pause_locked(opts, state, DSD_TRUNK_SCAN_PAUSE_IN_PLACE) == 0
                                  && state->trunk_scan_paused == 1U);
            p25_sm_tick_guard_leave();
            g_rtl_tune_calls = 0;
            g_rigctl_setfreq_calls = 0;
        } else {
            live_y_list(opts, state, base_hz);
            opts->scanner_mode = 0;
            state->lcn_scan_paused = 1;
        }
        char label[160];
        if (command) {
            opts->payload = 0;
            g_live.command_id = DSD_APP_CMD_PAYLOAD_TOGGLE;
            g_live.command_at_ns = LIVE_T0_NS + 1000ULL * LIVE_NS_PER_MS;
            const int64_t applied_ms = live_run_until(opts, state, live_payload_toggled);
            DSD_SNPRINTF(label, sizeof label, "a paused %s over a silent %s still takes a command",
                         trunk ? "trunk scan" : "-Y", what);
            rc |= live_expect_between(label, applied_ms, 1000, 1600);
        } else {
            dsd_engine_test_live_scanner_run(opts, state, 1);
            DSD_SNPRINTF(label, sizeof label, "a paused %s over a silent %s keeps its hunt waiting for the input",
                         trunk ? "trunk scan" : "-Y", what);
            rc |= live_expect_between(label, (int64_t)live_elapsed_ms(), 3000, 5000);
        }
        DSD_SNPRINTF(label, sizeof label, "a paused %s over a silent %s tunes nothing", trunk ? "trunk scan" : "-Y",
                     what);
        rc |= expect_true(label, live_tunes() == 0);
        if (trunk) {
            dsd_engine_trunk_scan_shutdown(opts, state);
            (void)remove(path);
        }
        live_session_stop(opts, state);
    }
    return rc;
}

int
test_live_scan_over_silent_inputs(void) {
    int rc = 0;
    rc |= test_live_y_steps_over_a_silent_input(LIVE_UDP, "UDP input", 5000U);
    rc |= test_live_trunk_scan_advances_over_a_silent_input(LIVE_UDP, "UDP input", 3000U);
    rc |= test_live_held_y_released_over_a_silent_input(LIVE_UDP, "UDP input", 7000U);
    rc |= test_live_y_steps_over_a_silent_input(RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, "RTL stream", 20000U);
    rc |= test_live_trunk_scan_advances_over_a_silent_input(RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, "RTL stream", 20000U);
    rc |= test_live_held_y_released_over_a_silent_input(RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, "RTL stream", 20000U);
    rc |= test_live_command_applied_over_a_stalled_rtl_stream();
    rc |= test_live_analog_y_steps_over_an_idle_monitor();
    rc |= test_live_paused_scan_keeps_waiting(LIVE_UDP, "UDP input", 0);
    rc |= test_live_paused_scan_keeps_waiting(LIVE_UDP, "UDP input", 1);
    rc |= test_live_paused_scan_keeps_waiting(RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, "RTL stream", 0);
    rc |= test_live_paused_scan_keeps_waiting(RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, "RTL stream", 1);
    return rc;
}

/*
 * Issue #834: the -Y step's skip decision through the real noCarrier(), and the end-to-end skip through the live loop,
 * over a fake signal tap (the rtl_signal_* calls the scan quiet check makes, link-wrapped). The tap's capture follows
 * the tuner: centred where the fake RTL tune last went, on a stream generation that moves with every tune, as the real
 * stream's does. A request is answered at once: quiet, or busy.
 */
static struct {
    int active;
    int real_widths;   /* judge the analog width with the shipped admission table rather than accept every width */
    int centred;       /* the capture has no Fs/4 rotation (a native Airspy, issue #834 R6) */
    int native;        /* a native Airspy's capture: centred, under the AIRSPY_CENTRED policy */
    int rate_refused;  /* the capture's rate is one the calibration did not validate */
    uint32_t rate_hz;  /* the capture's rate (0: the RTL chain's 1.536 MS/s) */
    uint8_t receiver;  /* the capture's receiver (dsd_signal_capture_receiver) */
    int quiet;         /* the answer: quiet (1) or busy (0) */
    uint32_t gen_base; /* the stream generation is gen_base + the tunes made */
    /* When set, the stream's generation moves on while the check judges a capture's rate: the RTL thread opened a new
       generation between the check's validation of that capture and its refusal of it. */
    int bump_in_rate_check;
    int requests;
    uint32_t ticket;
    uint32_t next_ticket;
    /* When set, the decoder thread stops for pause_ms of real time, once, as the hunt in progress asks for an answer
       having read this many symbols: a host scheduling pause while the stream it reads stands still. */
    int pause_at_symbols;
    unsigned int pause_ms;
    int paused;
    /* When set, a request is answered only once the hunt in progress has read this many symbols
       (hunt_watch_symbols()), and once one is, no later request is ever answered. */
    int answer_after_symbols;
    uint32_t answered_ticket;
    int held; /* when set, no outstanding request is answered */
    /* The requests cancelled, the last one's ticket and what it asked; and a cancelled request whose answer, quiet,
       arrives after its cancel (0: none), and how often it was taken. */
    int cancels;
    uint32_t cancelled_ticket;
    dsd_signal_quiet_request cancelled;
    uint32_t late_ticket;
    int late_takes;
    dsd_signal_quiet_request last;
    int notices;
    char notice[192];
    int warns; /* the silent-channel skip's WARN lines (issue #834 R6) */
    char warn[512];
} g_yq;

// NOLINTBEGIN(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)
int __real_rtl_signal_capture_get(dsd_signal_capture* capture);
int __wrap_rtl_signal_capture_get(dsd_signal_capture* capture);
uint32_t __real_rtl_signal_capture_seq(void);
uint32_t __wrap_rtl_signal_capture_seq(void);
int __real_rtl_signal_capture_get_seq(dsd_signal_capture* capture, uint32_t* seq);
int __wrap_rtl_signal_capture_get_seq(dsd_signal_capture* capture, uint32_t* seq);
int __real_rtl_signal_quiet_request(const dsd_signal_quiet_request* request, uint32_t* ticket,
                                    dsd_signal_request_failure* out_failure);
int __wrap_rtl_signal_quiet_request(const dsd_signal_quiet_request* request, uint32_t* ticket,
                                    dsd_signal_request_failure* out_failure);
int __real_rtl_signal_quiet_status(uint32_t ticket);
int __wrap_rtl_signal_quiet_status(uint32_t ticket);
int __real_rtl_signal_quiet_take(uint32_t ticket, dsd_signal_quiet_result* result);
int __wrap_rtl_signal_quiet_take(uint32_t ticket, dsd_signal_quiet_result* result);
void __real_rtl_signal_quiet_cancel(uint32_t ticket);
void __wrap_rtl_signal_quiet_cancel(uint32_t ticket);
int __real_dsd_signal_quiet_rate_supported(uint32_t rate_hz);
int __wrap_dsd_signal_quiet_rate_supported(uint32_t rate_hz);
int __real_dsd_signal_quiet_analog_supported(int kind, uint32_t width_hz, uint32_t rate_hz);
int __wrap_dsd_signal_quiet_analog_supported(int kind, uint32_t width_hz, uint32_t rate_hz);

static uint32_t
yq_stream_gen(void) {
    return g_yq.gen_base + (uint32_t)g_rtl_tune_calls;
}

int
__wrap_rtl_signal_capture_get(dsd_signal_capture* capture) {
    if (!g_yq.active) {
        return __real_rtl_signal_capture_get(capture);
    }
    if (!capture || g_rtl_tune_freq == 0U) {
        return 0;
    }
    DSD_MEMSET(capture, 0, sizeof *capture);
    capture->generation = yq_stream_gen();
    /* The RTL chain's: tuned Fs/4 above the channel and rotated back. */
    capture->rate_hz = g_yq.rate_hz != 0U ? g_yq.rate_hz : 1536000U;
    const uint32_t shift = (g_yq.centred || g_yq.native) ? 0U : capture->rate_hz / 4U;
    if (g_yq.native) {
        capture->geometry = DSD_SIGNAL_GEOMETRY_AIRSPY_CENTRED;
    }
    capture->capture_hz = g_rtl_tune_freq + shift;
    capture->rotation_hz = (int32_t)shift;
    capture->capture_offset_hz = (int32_t)shift;
    capture->receiver = g_yq.receiver;
    capture->gain = 20;
    return 1;
}

/* The tap's capture word under the fake: it moves with every tune, as the fake's capture generation does. */
uint32_t
__wrap_rtl_signal_capture_seq(void) {
    if (!g_yq.active) {
        return __real_rtl_signal_capture_seq();
    }
    return yq_stream_gen() ^ g_rtl_tune_freq;
}

int
__wrap_rtl_signal_capture_get_seq(dsd_signal_capture* capture, uint32_t* seq) {
    if (!g_yq.active) {
        return __real_rtl_signal_capture_get_seq(capture, seq);
    }
    if (seq) {
        *seq = __wrap_rtl_signal_capture_seq();
    }
    return __wrap_rtl_signal_capture_get(capture);
}

int
__wrap_rtl_signal_quiet_request(const dsd_signal_quiet_request* request, uint32_t* ticket,
                                dsd_signal_request_failure* out_failure) {
    if (!g_yq.active) {
        return __real_rtl_signal_quiet_request(request, ticket, out_failure);
    }
    g_yq.requests++;
    g_yq.last = *request;
    g_yq.ticket = ++g_yq.next_ticket;
    *ticket = g_yq.ticket;
    return 0;
}

/* Whether the outstanding request @p ticket has its answer: at once, or under g_yq.answer_after_symbols. */
static int
yq_answered(uint32_t ticket) {
    if (g_yq.answer_after_symbols <= 0) {
        return 1;
    }
    if (g_yq.answered_ticket != 0U) {
        return ticket == g_yq.answered_ticket;
    }
    const int read = hunt_watch_symbols();
    if (g_yq.pause_at_symbols > 0 && !g_yq.paused && read >= g_yq.pause_at_symbols) {
        g_yq.paused = 1;
        __real_dsd_sleep_ms(g_yq.pause_ms);
    }
    if (read < g_yq.answer_after_symbols) {
        return 0;
    }
    g_yq.answered_ticket = ticket;
    g_hunt_watch.answered_in_call = 1;
    g_hunt_watch.answered_at = read;
    return 1;
}

int
__wrap_rtl_signal_quiet_status(uint32_t ticket) {
    if (!g_yq.active) {
        return __real_rtl_signal_quiet_status(ticket);
    }
    if (g_yq.late_ticket != 0U && ticket == g_yq.late_ticket) {
        return 1;
    }
    if (ticket == 0U || ticket != g_yq.ticket) {
        return -1;
    }
    return g_yq.held ? 0 : yq_answered(ticket);
}

int
__wrap_rtl_signal_quiet_take(uint32_t ticket, dsd_signal_quiet_result* result) {
    if (!g_yq.active) {
        return __real_rtl_signal_quiet_take(ticket, result);
    }
    const int late = g_yq.late_ticket != 0U && ticket == g_yq.late_ticket;
    if (!late && ticket != 0U && ticket == g_yq.ticket && (g_yq.held || !yq_answered(ticket))) {
        return 0;
    }
    DSD_MEMSET(result, 0, sizeof *result);
    if (!late && (ticket == 0U || ticket != g_yq.ticket)) {
        result->failure = DSD_SIGNAL_MEASURE_SUPERSEDED;
        return -1;
    }
    const dsd_signal_quiet_request* answered = late ? &g_yq.cancelled : &g_yq.last;
    if (late) {
        g_yq.late_takes++;
        g_yq.late_ticket = 0U;
    } else {
        g_yq.ticket = 0U;
    }
    result->request_id = answered->request_id;
    result->capture = answered->capture;
    result->failure = DSD_SIGNAL_MEASURE_OK;
    result->valid = 1U;
    result->quiet = g_yq.quiet ? 1U : 0U;
    result->power_dbfs = -97.25f;
    result->floor_dbfs = -98.75f;
    result->max_ratio_db = 1.5f;
    return 1;
}

void
__wrap_rtl_signal_quiet_cancel(uint32_t ticket) {
    if (!g_yq.active) {
        __real_rtl_signal_quiet_cancel(ticket);
        return;
    }
    g_yq.cancels++;
    g_yq.cancelled_ticket = ticket;
    if (ticket == g_yq.ticket) {
        g_yq.cancelled = g_yq.last;
        g_yq.ticket = 0U;
    }
}

int
__wrap_dsd_signal_quiet_rate_supported(uint32_t rate_hz) {
    if (g_yq.active && g_yq.bump_in_rate_check) {
        g_yq.bump_in_rate_check = 0;
        g_yq.gen_base++;
    }
    return g_yq.active ? (rate_hz != 0U && !g_yq.rate_refused) : __real_dsd_signal_quiet_rate_supported(rate_hz);
}

int
__wrap_dsd_signal_quiet_analog_supported(int kind, uint32_t width_hz, uint32_t rate_hz) {
    if (!g_yq.active || g_yq.real_widths) {
        return __real_dsd_signal_quiet_analog_supported(kind, width_hz, rate_hz);
    }
    return width_hz != 0U && rate_hz != 0U;
}

// NOLINTEND(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp,misc-use-internal-linkage)

static void
yq_count_notice(dsd_neo_log_level_t level, const char* text, void* ctx) {
    (void)level;
    (void)ctx;
    if (text && strncmp(text, "NOTICE: scan: skipped quiet", 27) == 0) {
        g_yq.notices++;
        DSD_SNPRINTF(g_yq.notice, sizeof g_yq.notice, "%s", text);
    }
    if (text && strncmp(text, "WARNING: scan: silent channel skip", 34) == 0) {
        g_yq.warns++;
        DSD_SNPRINTF(g_yq.warn, sizeof g_yq.warn, "%s", text);
    }
}

/* Set while a yq case runs on the TEST decode clock yq_start() put it on; yq_finish() returns it to SYSTEM. */
static int g_yq_owns_decode_clock = 0;

/* The fake tap on (answering @p quiet), its stream generation hook, a fixed fake realtime clock, a fixed TEST decode
   clock and the NOTICE tap. The hangtime, a PARTIAL verdict's hold, the voice gate's qualification and hold and a
   trunk target's dwell run on the decode clock, so with it frozen a host pause anywhere in a case runs none of them
   out. A live session's own TEST decode clock (live_session_start()) is left as it is. */
static void
yq_start(int quiet) {
    DSD_MEMSET(&g_yq, 0, sizeof g_yq);
    g_yq.active = 1;
    g_yq.quiet = quiet;
    g_yq.gen_base = 1U;
    static const dsd_rtl_stream_metrics_hooks hooks = {.stream_generation = yq_stream_gen};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_live_realtime_ms = 5000000U;
    g_live_fake_realtime = 1;
    g_yq_owns_decode_clock = dsd_decode_clock_source() != DSD_DECODE_CLOCK_TEST;
    if (g_yq_owns_decode_clock) {
        dsd_decode_clock_use_test(FROZEN_DECODE_T0_NS);
    }
    dsd_neo_log_set_tap(yq_count_notice, NULL);
}

static void
yq_stop(void) {
    dsd_neo_log_set_tap(NULL, NULL);
    g_live_fake_realtime = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    g_yq.active = 0;
}

/* The -8 analog monitor yq_dmr_only() leaves on beside DMR, at this configured NFM width; -1 for none. */
static int g_yq_monitor_nfm_hz = -1;

/* yq_dmr_only() decodes P25 Phase 1 instead of DMR when set (issue #834 follow-up: the DMR floor of a shortened
   reading follows the decoder set an inheriting row runs). */
static int g_yq_p25_instead = 0;

/* Only DMR decoded (or only P25 Phase 1, with g_yq_p25_instead): an untyped row is judged in the 12.5 kHz class. */
static void
yq_dmr_only(dsd_opts* opts) {
    opts->frame_p25p1 = g_yq_p25_instead ? 1 : 0;
    opts->frame_p25p2 = 0;
    opts->frame_dmr = g_yq_p25_instead ? 0 : 1;
    opts->frame_nxdn48 = 0;
    opts->frame_nxdn96 = 0;
    opts->frame_dstar = 0;
    opts->frame_dpmr = 0;
    opts->frame_provoice = 0;
    opts->frame_x2tdma = 0;
    opts->frame_ysf = 0;
    opts->frame_m17 = 0;
    opts->frame_tetra = 0;
    opts->analog_only = 0;
    opts->monitor_input_audio = g_yq_monitor_nfm_hz >= 0 ? 1 : 0;
    if (g_yq_monitor_nfm_hz >= 0) {
        opts->analog_demod = DSD_ANALOG_DEMOD_FM;
        opts->analog_nfm_bandwidth_hz = g_yq_monitor_nfm_hz;
    }
}

/* A -Y list of @p rows rows on RTL input, 10 s hangtime, skip-silent @p on, typed DMR rows when @p typed; the first
   step is taken (the hangtime long run out) and lands row 0. Returns 0 when it did. */
static int
yq_list(dsd_opts* opts, dsd_state* state, int rows, int typed, int on, long int base_hz) {
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 10;
    opts->scan_skip_silent = on;
    yq_dmr_only(opts);
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = rows;
    for (int row = 0; row < rows; row++) {
        state->trunk_lcn_freq[row] = base_hz + (long int)row * 1000000L;
        const dsd_scan_mode mode = typed == 2 ? DSD_SCAN_MODE_INHERIT : DSD_SCAN_MODE_DMR;
        if (typed && dsd_channel_mode_set(state, (size_t)row, mode) != 0) {
            return 1;
        }
    }
    state->lcn_freq_roll = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    state->last_cc_sync_time = dsd_decode_time() - 11;
    noCarrier(opts, state);
    /* The stream generation stays where the landing's tune left it while the tune count starts again from 0. */
    g_yq.gen_base += (uint32_t)g_rtl_tune_calls;
    g_rtl_tune_calls = 0;
    return (dsd_engine_scan_landing_is_row(state, 0) && g_rtl_tune_freq == (uint32_t)base_hz) ? 0 : 1;
}

/* A decoded call on the stay (issue #834): content its protocol's CRC/FEC gate passed, which the call store begins a
   call to @p target from. Returns 0 once the call began. */
static int
yq_call_begins(const dsd_opts* opts, dsd_state* state, uint32_t target) {
    dsd_frame_sync_hook_content_evidence(opts, state, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
    const dsd_call_observation call = {.protocol = DSD_SYNC_DMR_BS_VOICE_POS,
                                       .slot = 0U,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = target,
                                       .policy_target_id = target,
                                       .ota_source_id = 99U};
    return expect_true("the call begins", dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1);
}

static void
yq_finish(dsd_opts* opts, dsd_state* state) {
    yq_stop();
    opts->scan_skip_silent = 0;
    dsd_engine_channel_scan_leave(opts, state);
    state->rtl_ctx = NULL;
    free_test_runtime(opts, state);
    dsd_trunk_tuning_requests_reset();
    if (g_yq_owns_decode_clock) {
        dsd_decode_clock_use_system();
        g_yq_owns_decode_clock = 0;
    }
}

/* -Y: a landed row is measured as it lands (issue #834 R3): the noCarrier() whose step landed it leaves its check
   REQUESTED, with no further noCarrier(), and the next pass steps off it for its quiet result, long before its 10 s
   hangtime, with one NOTICE line naming the row; typed and untyped. Collecting the result writes no hangtime anchor.
   With the setting off nothing is asked and nothing steps. */
static int
test_y_quiet_skips_a_landed_row(int typed, int on) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 461012500L + (typed ? 4000000L : 0L) + (on ? 0L : 8000000L);
    char label[96];
    DSD_SNPRINTF(label, sizeof label, "%s -Y, skip-silent %s", typed ? "typed" : "untyped", on ? "on" : "off");
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, typed, on, base_hz) == 0);
    const time_t anchor = state->last_cc_sync_time;
    rc |= expect_true(label, g_yq.requests == (on ? 1 : 0) && g_rtl_tune_calls == 0
                                 && scan_quiet_phase_get(state) == (on ? SCAN_QUIET_REQUESTED : SCAN_QUIET_SUSPENDED));
    if (on) {
        rc |= expect_true("the request names the row", g_yq.last.frequency_hz == (uint32_t)base_hz
                                                           && g_yq.last.classes == DSD_SIGNAL_QUIET_CLASS_12K5);
        rc |= expect_true("the hunt collects the quiet result",
                          dsd_engine_scan_quiet_service(opts, state) == DSD_SCAN_QUIET_HAND_BACK);
    }
    rc |= expect_true("the measurement writes no hangtime anchor", state->last_cc_sync_time == anchor);
    noCarrier(opts, state);
    if (on) {
        rc |= expect_true("a quiet row steps at once", g_rtl_tune_calls == 1
                                                           && g_rtl_tune_freq == (uint32_t)(base_hz + 1000000L)
                                                           && state->lcn_freq_roll == 2);
        char want[192];
        (void)scan_quiet_format_skip(want, sizeof want, NULL, 0, (uint32_t)base_hz, -97.25f, -98.75f, 1.5f);
        rc |= expect_true("one NOTICE line naming the row", g_yq.notices == 1 && strcmp(g_yq.notice, want) == 0);
    } else {
        rc |= expect_true("off: nothing steps before the hangtime", g_rtl_tune_calls == 0 && g_yq.notices == 0);
    }
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: %s\n", label);
    }
    return rc;
}

/* Issue #834 follow-up: the hunt's event service, not its 300-symbol point, collects the answer of a row measured as
   it lands and hands back at once; the noCarrier() that follows steps off the row with one tune and one NOTICE line;
   typed and untyped. An event service asked again hands nothing back twice. */
static int
test_y_quiet_event_skips_a_landed_row(int typed) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 471012500L + (typed ? 4000000L : 0L);
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, typed, 1, base_hz) == 0);
    rc |=
        expect_true("measured as it lands", g_yq.requests == 1 && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED);
    rc |= expect_true("the event service collects the answer and hands back",
                      dsd_engine_scan_quiet_event_service(opts, state) == DSD_SCAN_QUIET_HAND_BACK);
    rc |= expect_true("once", dsd_engine_scan_quiet_event_service(opts, state) == DSD_SCAN_QUIET_LIVE);
    rc |= expect_true("the request carries the 10 ms lead", g_yq.last.lead_pairs == 1536000U / 100U);
    noCarrier(opts, state);
    rc |=
        expect_true("one tune off the row", g_rtl_tune_calls == 1 && g_rtl_tune_freq == (uint32_t)(base_hz + 1000000L));
    char want[192];
    (void)scan_quiet_format_skip(want, sizeof want, NULL, 0, (uint32_t)base_hz, -97.25f, -98.75f, 1.5f);
    rc |= expect_true("one NOTICE line", g_yq.notices == 1 && strcmp(g_yq.notice, want) == 0);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y event skip, %s\n", typed ? "typed" : "untyped");
    }
    return rc;
}

/* Issue #834 follow-up, D3: a 30 ms reading (three sub-windows) on -Y rows. A row that can carry DMR keeps the DMR floor
   of six: a typed DMR row (with the -8 monitor beside it too), and an untyped row or a typed one in mode inherit
   under a DMR decoder set; under a P25-only set it reads three. When an inheriting row's decoder set turns DMR-capable
   after a three-sub-window answer, that answer is not applied. */
enum { YQ_FLOOR_TYPED_DMR = 0, YQ_FLOOR_TYPED_DMR_MONITOR, YQ_FLOOR_UNTYPED, YQ_FLOOR_INHERIT, YQ_FLOOR_P25_TURNS_DMR };

static int
yq_reading_floor_case(int which) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    g_yq_monitor_nfm_hz = which == YQ_FLOOR_TYPED_DMR_MONITOR ? 12500 : -1;
    g_yq_p25_instead = which == YQ_FLOOR_P25_TURNS_DMR;
    opts->scan_skip_silent_ms = 30;
    const int typed = which <= YQ_FLOOR_TYPED_DMR_MONITOR ? 1 : (which == YQ_FLOOR_UNTYPED ? 0 : 2);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 481012500L + (long int)which * 4000000L;
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, typed, 1, base_hz) == 0);
    const uint32_t want = which == YQ_FLOOR_P25_TURNS_DMR ? 3U : 6U;
    rc |= expect_true("measured with its reading", g_yq.requests == 1 && g_yq.last.windows == want);
    if (which == YQ_FLOOR_P25_TURNS_DMR) {
        rc |= expect_true("the answer hands back",
                          dsd_engine_scan_quiet_event_service(opts, state) == DSD_SCAN_QUIET_HAND_BACK);
        opts->frame_dmr = 1;
        noCarrier(opts, state);
        rc |= expect_true("the row turned DMR-capable: the three-sub-window answer is not applied",
                          g_rtl_tune_calls == 0 && g_yq.notices == 0);
    }
    g_yq_monitor_nfm_hz = -1;
    g_yq_p25_instead = 0;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y reading floor case %d\n", which);
    }
    return rc;
}

static int
test_y_quiet_reading_floor(void) {
    int rc = 0;
    for (int which = YQ_FLOOR_TYPED_DMR; which <= YQ_FLOOR_P25_TURNS_DMR; which++) {
        rc |= yq_reading_floor_case(which);
    }
    return rc;
}

/* The session's [trunking] with scan_skip_silent_ms set to @p ms, written out and read back by the config loader as a
   loaded file is, and applied through the decoder-thread command queue as a frontend's config is. Returns 0 once it
   was applied. */
static int
yq_apply_skip_silent_ms(dsd_opts* opts, dsd_state* state, int ms) {
    static dsdneoUserConfig cfg;
    DSD_MEMSET(&cfg, 0, sizeof cfg);
    dsd_snapshot_opts_to_user_config(opts, state, &cfg);
    cfg.has_input = cfg.has_output = cfg.has_mode = cfg.has_dmr_mono = cfg.has_edacs_variant = cfg.has_demod = 0;
    cfg.has_radioreference = cfg.has_trunk_scan = cfg.has_logging = cfg.has_alerts = cfg.has_recording = 0;
    cfg.has_dsp = cfg.has_receive = cfg.has_analog = 0;
    cfg.has_trunking = 1;
    cfg.trunk_scan_skip_silent_ms = ms;
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof path, "yq-skip-silent-ms-");
    if (fd < 0) {
        return 1;
    }
    dsd_close(fd);
    FILE* fp = dsd_fopen_private(path, "w");
    if (!fp) {
        (void)remove(path);
        return 1;
    }
    dsd_user_config_render_ini(&cfg, fp);
    (void)fclose(fp);
    const int loaded = dsd_user_config_load(path, &cfg);
    (void)remove(path);
    if (loaded != 0 || !cfg.has_trunking || cfg.has_input || cfg.trunk_scan_skip_silent_ms != ms) {
        return 1;
    }
    return dsd_app_command_apply_config(&cfg) > 0 && dsd_app_drain_cmds(opts, state) == 1 ? 0 : 1;
}

/* Issue #834 follow-up, D3: a live apply that changes only the reading length ([trunking] scan_skip_silent_ms, 30 ms
   to @p after_ms) while a -Y row's request is outstanding, through the config loader and the command queue. The apply
   cancels the outstanding request. Its answer, arriving after the apply and quiet, is never taken and never skips the
   row. The row's next request reads the new length: ceil(ms / 10) sub-windows, never fewer than the DMR floor of six on
   a row that can carry DMR. That answer, once it comes, skips the row with one tune and one NOTICE line. Rows in mode
   inherit, under P25 only (30 ms to 60 ms: three sub-windows to six) and under DMR (30 ms to 75 ms: the floor of six
   to eight). */
static int
yq_length_apply_case(int dmr, int after_ms) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    g_yq.held = 1;
    g_yq_p25_instead = !dmr;
    opts->scan_skip_silent_ms = 30;
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 563012500L + (long int)dmr * 4000000L;
    const uint32_t before = dmr ? 6U : 3U;
    const uint32_t after = dmr ? 8U : 6U;
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, 2, 1, base_hz) == 0);
    /* The engine's frame-sync hooks, which carry the apply's setting change to the check, and the frontend runtime,
       whose command queue a frontend submits to. */
    dsd_engine_frame_sync_hooks_install();
    dsd_app_frontend_runtime_start(opts, state);
    rc |= expect_true("measured with the 30 ms reading", g_yq.requests == 1 && g_yq.last.windows == before
                                                             && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED);
    const uint32_t old_ticket = g_yq.ticket;
    noCarrier(opts, state);
    rc |= expect_true("no answer yet: the row stays", g_rtl_tune_calls == 0 && g_yq.notices == 0);
    rc |= expect_true("the length-only config is applied", yq_apply_skip_silent_ms(opts, state, after_ms) == 0);
    rc |= expect_true("only the length changed", opts->scan_skip_silent_ms == after_ms && opts->scan_skip_silent == 1
                                                     && opts->scanner_mode == 1 && g_rtl_tune_calls == 0
                                                     && dsd_engine_scan_landing_is_row(state, 0));
    rc |= expect_true("the outstanding request is cancelled",
                      old_ticket != 0U && g_yq.cancels == 1 && g_yq.cancelled_ticket == old_ticket);
    g_yq.late_ticket = old_ticket; /* the old reading's answer, quiet, arrives after the apply */
    noCarrier(opts, state);
    noCarrier(opts, state);
    rc |= expect_true("the old answer is never taken and never skips",
                      g_yq.late_takes == 0 && g_rtl_tune_calls == 0 && g_yq.notices == 0);
    rc |= expect_true("the next request reads the new length",
                      g_yq.requests == 2 && g_yq.ticket != 0U && g_yq.ticket != old_ticket && g_yq.last.windows == after
                          && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED);
    g_yq.held = 0;
    noCarrier(opts, state);
    rc |= expect_true("its answer skips the row: one tune, one NOTICE",
                      g_rtl_tune_calls == 1 && g_rtl_tune_freq == (uint32_t)(base_hz + 1000000L) && g_yq.notices == 1);
    g_yq_p25_instead = 0;
    dsd_app_frontend_runtime_stop();
    dsd_frame_sync_hooks_set(NULL);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y length-only apply with a request out, %s\n", dmr ? "DMR" : "P25 only");
    }
    return rc;
}

static int
test_y_quiet_length_apply_with_a_request_out(void) {
    return yq_length_apply_case(0, 60) | yq_length_apply_case(1, 75);
}

/* issue #834 R3: every committed -Y landing publishes its row at once, so its check is REQUESTED with one request and
   no further noCarrier(); a landing that failed or was superseded arms nothing. Each case lands row 0 first (the
   timed step, measured as it lands), then takes row 1 another way. */
enum {
    YQ_LAND_TYPED_LATE = 0, /* a typed step whose tune timed out, completed by dsd_engine_channel_scan_pending() */
    YQ_LAND_TYPED_LATE_FAILED,
    YQ_LAND_TYPED_LATE_STALE, /* completed OK after the list was replaced under it */
    YQ_LAND_UNTYPED_LATE,     /* an untyped step whose RTL tune timed out, landed by dsd_engine_scan_untyped_poll() */
    YQ_LAND_UNTYPED_LATE_FAILED,
    YQ_LAND_UNTYPED_LATE_DROPPED, /* superseded by another tune */
    YQ_LAND_WALK,                 /* a Next the scan owns, landed within its call */
    YQ_LAND_WALK_LATE,            /* a Next the scan owns whose RTL tune timed out, landed late */
    YQ_LAND_WALK_REFUSED,
    YQ_LAND_TYPED_MANUAL, /* a typed Next */
    YQ_LAND_RESUME,       /* an untyped resume of the paused scan */
};

/* Row 1's tune for @p which: started (timed out, for the late ones) and settled. */
static void
yq_land_row_1(dsd_opts* opts, dsd_state* state, int which) {
    const int late = which <= YQ_LAND_UNTYPED_LATE_DROPPED || which == YQ_LAND_WALK_LATE;
    g_rtl_timeout_outstanding = late && which > YQ_LAND_TYPED_LATE_STALE;
    g_rtl_tune_result =
        late ? RTL_STREAM_TUNE_TIMEOUT : (which == YQ_LAND_WALK_REFUSED ? RTL_STREAM_TUNE_FAILED : RTL_STREAM_TUNE_OK);
    g_yq.requests = 0; /* what row 1's own landing asks from here */
    if (which <= YQ_LAND_UNTYPED_LATE_DROPPED) {
        noCarrier(opts, state); /* row 0's quiet result steps it */
    } else if (which == YQ_LAND_WALK || which == YQ_LAND_WALK_LATE || which == YQ_LAND_WALK_REFUSED) {
        (void)dsd_engine_channel_scan_walk_row(opts, state, 1, 1);
    } else if (which == YQ_LAND_TYPED_MANUAL) {
        (void)dsd_engine_channel_scan_step_manual(opts, state);
    } else {
        (void)dsd_engine_channel_scan_pause(opts, state, 0);
        (void)dsd_engine_channel_scan_resume(opts, state);
    }
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    if (which <= YQ_LAND_TYPED_LATE_STALE) {
        const uint64_t request = dsd_trunk_tuning_pending_request();
        if (which == YQ_LAND_TYPED_LATE_STALE) {
            dsd_state_trunk_lcn_replace_begin(state);
        }
        dsd_trunk_tuning_request_publish(request, which == YQ_LAND_TYPED_LATE_FAILED ? DSD_TRUNK_TUNE_RESULT_FAILED
                                                                                     : DSD_TRUNK_TUNE_RESULT_OK);
        (void)dsd_engine_channel_scan_pending(opts, state);
    } else if (late) {
        if (which == YQ_LAND_UNTYPED_LATE_DROPPED) {
            dsd_engine_manual_tune_supersede(state);
        } else {
            land_outstanding_tune(&g_retune_in_flight, which == YQ_LAND_UNTYPED_LATE_FAILED
                                                           ? DSD_TRUNK_TUNE_RESULT_FAILED
                                                           : DSD_TRUNK_TUNE_RESULT_OK);
        }
        (void)dsd_engine_scan_untyped_poll(opts, state);
    }
}

static int
yq_landing_case(int which) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 1101012500L + (long int)which * 10000000L;
    const int typed = which <= YQ_LAND_TYPED_LATE_STALE || which == YQ_LAND_TYPED_MANUAL;
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, typed, 1, base_hz) == 0);
    rc |= expect_true("row 0 is measured as it lands",
                      g_yq.requests == 1 && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED);
    yq_land_row_1(opts, state, which);
    const int lands = which != YQ_LAND_TYPED_LATE_FAILED && which != YQ_LAND_TYPED_LATE_STALE
                      && which != YQ_LAND_UNTYPED_LATE_FAILED && which != YQ_LAND_UNTYPED_LATE_DROPPED
                      && which != YQ_LAND_WALK_REFUSED;
    if (lands) {
        rc |= expect_true("row 1 landed", dsd_engine_scan_landing_is_row(state, 1));
        rc |= expect_true("row 1 is measured as it lands, once",
                          g_yq.requests == 1 && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED
                              && g_yq.last.frequency_hz == (uint32_t)(base_hz + 1000000L));
    } else {
        rc |= expect_true("no row 1 landing", !dsd_engine_scan_landing_is_row(state, 1));
        rc |= expect_true("a landing that failed or was superseded arms nothing",
                          g_yq.requests == 0 && dsd_engine_scan_quiet_service(opts, state) == DSD_SCAN_QUIET_NONE
                              && g_yq.requests == 0);
    }
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y landing case %d\n", which);
    }
    return rc;
}

/* issue #834 R6: the -Y timing publication says what the check does on the row on air. A typed row measured as it
   lands, its hangtime running: Quiet check. An untyped row under a decoder set holding ProVoice: No check: modes, with
   one WARN line naming the row however many ticks follow. */
static int
yq_expect_quiet(const dsd_state* state, const char* stage, unsigned stay, unsigned status, unsigned reason) {
    const dsd_scan_timing_publication* t = &state->scan_timing;
    if ((unsigned)t->reason != stay || (unsigned)t->quiet_status != status || (unsigned)t->quiet_reason != reason) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y %s: stay %u, quiet %u/%u, want %u, %u/%u\n", stage, (unsigned)t->reason,
                    (unsigned)t->quiet_status, (unsigned)t->quiet_reason, stay, status, reason);
        return 1;
    }
    return 0;
}

static void
yq_timing_tick(const dsd_opts* opts, dsd_state* state) {
    dsd_engine_scan_y_timing_tick(opts, state, dsd_decode_now_mono_s(), dsd_decode_now_realtime_s());
}

static int
test_y_quiet_timing_says_why(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    const long int base_hz = 481012500L;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, base_hz) == 0);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "a typed row measured in its hangtime", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_CHECKING, DSD_SCAN_QUIET_REASON_NONE);
    rc |= expect_true("no WARN line for a row it checks", g_yq.warns == 0);
    yq_finish(opts, state);

    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    const long int untyped_hz = 491012500L;
    rc |= expect_true("the first step lands untyped row 0", yq_list(opts, state, 3, 0, 1, untyped_hz) == 0);
    opts->frame_provoice = 1;
    dsd_engine_scan_quiet_publish_row(opts, state);
    for (int tick = 0; tick < 3; tick++) {
        yq_timing_tick(opts, state);
    }
    rc |= yq_expect_quiet(state, "an untyped row under ProVoice", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_MODES);
    char want[512];
    (void)scan_quiet_format_warn(want, sizeof want, DSD_SCAN_QUIET_REASON_MODES, SCAN_QUIET_WARN_PROVOICE, 0U, NULL, 0,
                                 (uint32_t)untyped_hz, 0, 0U);
    rc |= expect_true("one WARN line naming the row and ProVoice", g_yq.warns == 1 && strcmp(g_yq.warn, want) == 0);
    rc |= expect_true("a row it cannot check requests nothing", g_yq.requests == 1);
    /* Another decoder set without a known width: another key, logged again; naming both. */
    opts->frame_x2tdma = 1;
    dsd_engine_scan_quiet_publish_row(opts, state);
    yq_timing_tick(opts, state);
    (void)scan_quiet_format_warn(want, sizeof want, DSD_SCAN_QUIET_REASON_MODES,
                                 SCAN_QUIET_WARN_PROVOICE | SCAN_QUIET_WARN_X2TDMA, 0U, NULL, 0, (uint32_t)untyped_hz,
                                 0, 0U);
    rc |= expect_true("another decoder set: logged again", g_yq.warns == 2 && strcmp(g_yq.warn, want) == 0);
    /* An X2-TDMA call on the row: processFrame() notes each frame its decoder took (scan_y_unchecked_seq and
       scan_y_call_seq, which ENGINE_PROTOCOL_DISPATCH pins); the call explains the visit, so nothing is said of the
       check. */
    state->scan_y_unchecked_seq++;
    state->scan_y_call_seq++;
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "an X2-TDMA call on the row", DSD_SCAN_STAY_HANGTIME, DSD_SCAN_QUIET_STATUS_NONE,
                          DSD_SCAN_QUIET_REASON_NONE);
    opts->frame_x2tdma = 0;
    opts->frame_provoice = 0;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y timing says why (warns %d, last '%s')\n", g_yq.warns, g_yq.warn);
    }
    return rc;
}

/* issue #834 R6: each no-check cause through the real -Y timing writer, on an unsynced row in its hangtime, then the
   same row once it synced (a call on it) reads nothing of the check. */
enum { YQ_CAUSE_INPUT = 0, YQ_CAUSE_TUNER, YQ_CAUSE_RATE, YQ_CAUSE_WIDTH, YQ_CAUSE_NO_WIDTH, YQ_CAUSE_COUNT };

static int
yq_cause_case(int which) {
    static const unsigned k_reason[YQ_CAUSE_COUNT] = {DSD_SCAN_QUIET_REASON_INPUT, DSD_SCAN_QUIET_REASON_TUNER,
                                                      DSD_SCAN_QUIET_REASON_RATE, DSD_SCAN_QUIET_REASON_WIDTH,
                                                      DSD_SCAN_QUIET_REASON_NO_WIDTH};
    if (which < 0 || which >= YQ_CAUSE_COUNT) {
        return expect_true("a known no-check cause", 0);
    }
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    g_yq.centred = which == YQ_CAUSE_TUNER;
    g_yq.rate_refused = which == YQ_CAUSE_RATE;
    g_yq.real_widths = which == YQ_CAUSE_WIDTH;
    g_yq_monitor_nfm_hz = which == YQ_CAUSE_WIDTH ? 13500 : (which == YQ_CAUSE_NO_WIDTH ? 0 : -1);
    const long int base_hz = 501012500L + (long int)which * 10000000L;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, base_hz) == 0);
    if (which == YQ_CAUSE_INPUT) {
        /* The input switched to audio after the landing measured the row: published again, it has no check. */
        opts->audio_in_type = AUDIO_IN_PULSE;
        dsd_engine_scan_quiet_publish_row(opts, state);
        g_yq.requests = 0;
    }
    yq_timing_tick(opts, state);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "an unsynced row it cannot check", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NO_CHECK, k_reason[which]);
    rc |= expect_true("one WARN line, nothing requested", g_yq.warns == 1 && g_yq.requests == 0);
    /* Raw syncs with no content (NXDN48 noise passes its sync word several times a second), and the hangtime anchor
       stamped again by the scan itself (a hold released): no call, so the status stays. */
    for (int sync = 0; sync < 5; sync++) {
        dsd_engine_scan_quiet_note_frame_sync(state);
        dsd_engine_scan_quiet_frame_end(state);
    }
    state->last_cc_sync_time += 1;
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "raw syncs and a re-armed anchor", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NO_CHECK, k_reason[which]);
    /* A decoded call: content its protocol's CRC/FEC gate passed, which the call store begins a call from. */
    rc |= yq_call_begins(opts, state, 9U);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "a decoded call", DSD_SCAN_STAY_HANGTIME, DSD_SCAN_QUIET_STATUS_NONE,
                          DSD_SCAN_QUIET_REASON_NONE);
    opts->audio_in_type = AUDIO_IN_RTL;
    g_yq_monitor_nfm_hz = -1;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y cause %d (warns %d, last '%s')\n", which, g_yq.warns, g_yq.warn);
    }
    return rc;
}

/* issue #834: a SoapySDR receiver's reason reaches the -Y WARN line: a SoapySDR Airspy (@p receiver
   DSD_SIGNAL_RECEIVER_SOAPY_AIRSPY) and a SoapySDR device that may be one, at the 2.5 MS/s an Airspy runs, have no check
   (No check: rate), and the one WARN line says which, pointing to the native Airspy input. */
static int
yq_soapy_receiver_case(uint8_t receiver, int detail) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    g_yq.rate_hz = 2500000U;
    g_yq.receiver = receiver;
    const long int base_hz = 561012500L + (long int)receiver * 10000000L;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, base_hz) == 0);
    yq_timing_tick(opts, state);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "a SoapySDR receiver it cannot check", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_RATE);
    char want[512];
    (void)scan_quiet_format_warn(want, sizeof want, DSD_SCAN_QUIET_REASON_RATE, detail, 2500000U, NULL, 0, 0U, 0, 0U);
    rc |= expect_true("one WARN line saying which receiver, nothing requested",
                      g_yq.warns == 1 && strcmp(g_yq.warn, want) == 0 && g_yq.requests == 0);
    rc |= expect_true("it points to the native Airspy input",
                      strstr(g_yq.warn, "-i airspy") != NULL && strstr(g_yq.warn, "soapy:") == NULL);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y SoapySDR receiver %u (warns %d, last '%s')\n", (unsigned)receiver,
                    g_yq.warns, g_yq.warn);
    }
    return rc;
}

/* Three NFM -Y rows on RTL-family input, row 0 at @p row0_width_hz (0: no width set), skip-silent on; the first step
   is taken and lands row 0. Returns 0 when it did. */
static int
yq_nfm_rows_land(dsd_opts* opts, dsd_state* state, long int base_hz, int row0_width_hz) {
    int rc = 0;
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 10;
    opts->scan_skip_silent = 1;
    yq_dmr_only(opts);
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        state->trunk_lcn_freq[row] = base_hz + (long int)row * 1000000L;
        rc |= expect_true("an NFM row", dsd_channel_mode_set(state, (size_t)row, DSD_SCAN_MODE_NFM) == 0);
    }
    if (row0_width_hz > 0) {
        /* The row takes the profile (the state frees it). */
        dsd_scan_row_profile* profile = NULL;
        rc |= expect_true("row profile", dsd_scan_profile_ensure(&profile) == 0 && profile);
        if (profile) {
            profile->values.present = DSD_SCAN_OPT_BANDWIDTH;
            profile->values.channel_bw_hz = row0_width_hz;
            rc |= expect_true("row 0's width", dsd_channel_profile_set(state, 0, profile) == 0);
        }
    }
    state->lcn_freq_roll = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    state->last_cc_sync_time = dsd_decode_time() - 11;
    noCarrier(opts, state);
    g_yq.gen_base += (uint32_t)g_rtl_tune_calls;
    g_rtl_tune_calls = 0;
    rc |= expect_true("the first step lands NFM row 0",
                      dsd_engine_scan_landing_is_row(state, 0) && g_rtl_tune_freq == (uint32_t)base_hz);
    return rc;
}

/* issue #834: the user's case on a native Airspy through -Y (the trunk scan's twin is
   test_scan_quiet_trunk_native_airspy_users_case()): a typed NFM row at 15 kHz on the Airspy's centred capture at
   2.5 MS/s is measured as it lands (Quiet check), and an NFM row with no width set has No check: width with one WARN
   line; at a rate the centred calibration did not validate, a row has No check: rate and the native Airspy's rate
   line. @p which: 0 the 15 kHz row, 1 no width, 2 the 5 MS/s rate. */
static int
yq_native_airspy_case(int which) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    g_yq.native = 1;
    g_yq.real_widths = 1;
    g_yq.rate_hz = which == 2 ? 5000000U : 2500000U;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "airspy");
    opts->analog_nfm_bandwidth_hz = 0;
    const long int base_hz = 591012500L + (long int)which * 10000000L;
    int rc = yq_nfm_rows_land(opts, state, base_hz, which != 1 ? 15000 : 0);
    yq_timing_tick(opts, state);
    yq_timing_tick(opts, state);
    if (which == 0) {
        rc |= yq_expect_quiet(state, "a native Airspy: the 15 kHz NFM row is measured", DSD_SCAN_STAY_HANGTIME,
                              DSD_SCAN_QUIET_STATUS_CHECKING, DSD_SCAN_QUIET_REASON_NONE);
        rc |= expect_true("on the Airspy's centred capture, at 15 kHz",
                          g_yq.requests == 1 && g_yq.last.capture.geometry == DSD_SIGNAL_GEOMETRY_AIRSPY_CENTRED
                              && g_yq.last.classes == DSD_SIGNAL_QUIET_CLASS_ANALOG
                              && g_yq.last.analog_width_hz == 15000U);
        rc |= expect_true("a checked row logs nothing", g_yq.warns == 0);
    } else {
        const unsigned reason = which == 1 ? DSD_SCAN_QUIET_REASON_NO_WIDTH : DSD_SCAN_QUIET_REASON_RATE;
        rc |= yq_expect_quiet(state, "a native Airspy row it cannot check", DSD_SCAN_STAY_HANGTIME,
                              DSD_SCAN_QUIET_STATUS_NO_CHECK, reason);
        char want[512];
        if (which == 1) {
            (void)scan_quiet_format_warn(want, sizeof want, DSD_SCAN_QUIET_REASON_NO_WIDTH, 0, 0U, NULL, 0,
                                         (uint32_t)base_hz, DSD_ANALOG_DEMOD_FM, 0U);
        } else {
            (void)scan_quiet_format_warn(want, sizeof want, DSD_SCAN_QUIET_REASON_RATE, SCAN_QUIET_WARN_AIRSPY_RATE,
                                         5000000U, NULL, 0, 0U, 0, 0U);
        }
        rc |= expect_true("one WARN line, nothing requested",
                          g_yq.warns == 1 && strcmp(g_yq.warn, want) == 0 && g_yq.requests == 0);
    }
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y native Airspy case %d (warns %d, last '%s')\n", which, g_yq.warns,
                    g_yq.warn);
    }
    return rc;
}

/* issue #834: on audio input a -Y session has no check, so its stay shows "No check: input" while it carries no call
   and hides it only while a call is heard: on a landed row, from the landing; with no row landing in force, from the
   stay's own start: the run's start (the start frequency before the first step), or a landing forgotten (a step whose
   rigctl leg failed after it forgot the landing, an input switch) while the receiver stays where it was. */
static int
test_y_quiet_input_shows_until_a_call(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    const long int base_hz = 581012500L;
    /* The run starts on its start frequency, a -Y list configured, audio input: no row has landed yet. */
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 10;
    opts->scan_skip_silent = 1;
    yq_dmr_only(opts);
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        state->trunk_lcn_freq[row] = base_hz + (long int)row * 1000000L;
    }
    state->lcn_freq_roll = 0;
    yq_call_begins(opts, state, 301U); /* an earlier run's call */
    dsd_engine_note_run_start(opts, state);
    state->last_cc_sync_time = dsd_decode_time();
    yq_timing_tick(opts, state);
    int rc = expect_true("no row has landed", !dsd_engine_scan_landing_is_row(state, 0));
    rc |= yq_expect_quiet(state, "audio input, idle before the first landing", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_INPUT);
    rc |= yq_call_begins(opts, state, 302U);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "audio input, a call before the first landing", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE);
    /* A row lands: its visit has heard no call yet, then a call on it hides the status, as before. */
    dsd_engine_scan_landing_note_row(state, 0, base_hz, 0U);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "audio input, the row landed", DSD_SCAN_STAY_HANGTIME, DSD_SCAN_QUIET_STATUS_NO_CHECK,
                          DSD_SCAN_QUIET_REASON_INPUT);
    rc |= yq_call_begins(opts, state, 303U);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "audio input, a call on the landed row", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE);
    /* The landing is forgotten and the receiver stays where it was: a new stay, idle until a call. */
    dsd_engine_scan_landing_forget(state);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "audio input, idle after the landing was forgotten", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_INPUT);
    state->scan_y_unchecked_seq++; /* an X2-TDMA frame its decoder took, as processFrame() notes it */
    state->scan_y_call_seq++;
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "audio input, a call after the landing was forgotten", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE);
    opts->audio_in_type = AUDIO_IN_RTL;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y on audio input shows its status until a call\n");
    }
    return rc;
}

/* One admitted NFM call heard on the stay: a reception of DSD_ANALOG_CALL_MIN_MS (an open carrier, its tone locked),
   then its end. */
static int
yq_hear_analog_call(dsd_opts* opts, dsd_state* state) {
    static float block[960];
    for (int i = 0; i < 960; i++) {
        block[i] = 2000.0f;
    }
    state->analog_rx.carrier_open = 1;
    for (int i = 0; i < DSD_ANALOG_CALL_MIN_MS / 20; i++) {
        dsd_test_analog_call_feed(opts, state, block, 960, 48000, 1);
    }
    const int heard = dsd_engine_analog_call_active(state);
    dsd_engine_analog_call_end(opts, state);
    state->analog_rx.carrier_open = 0;
    return heard;
}

/* issue #834: an admitted NFM call on a -Y stay explains it as a digital call's checked content does: once one was
   heard, the stay shows no "No check: input" for the rest of -t, after the call closed as while it ran. On a landed
   row and on a stay no landing is in force for (the run's start frequency). */
static int
test_y_quiet_analog_call_explains_the_stay(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    const long int base_hz = 583012500L;
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 10;
    opts->scan_skip_silent = 1;
    opts->analog_only = 1;
    opts->monitor_input_audio = 1;
    state->lcn_freq_count = 3;
    for (int row = 0; row < 3; row++) {
        state->trunk_lcn_freq[row] = base_hz + (long int)row * 1000000L;
    }
    state->lcn_freq_roll = 0;
    dsd_engine_note_run_start(opts, state);
    state->last_cc_sync_time = dsd_decode_time();
    yq_timing_tick(opts, state);
    int rc = yq_expect_quiet(state, "nfm: idle before the first landing", DSD_SCAN_STAY_HANGTIME,
                             DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_INPUT);
    rc |= expect_true("nfm: a call is admitted before the first landing", yq_hear_analog_call(opts, state));
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "nfm: a call was heard before the first landing", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE);
    dsd_engine_scan_landing_note_row(state, 0, base_hz, 0U);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "nfm: the row landed", DSD_SCAN_STAY_HANGTIME, DSD_SCAN_QUIET_STATUS_NO_CHECK,
                          DSD_SCAN_QUIET_REASON_INPUT);
    rc |= expect_true("nfm: a call is admitted on the landed row", yq_hear_analog_call(opts, state));
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "nfm: a call was heard on the landed row", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE);
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->analog_only = 0;
    opts->monitor_input_audio = 0;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: an NFM call explains the -Y stay\n");
    }
    return rc;
}

/* issue #834: a -Y row refused for its width shows "No check: width" while its visit has carried no call. A short
   carrier that ends before its tone check admits a call is activity, which ends the visit's measurement, but no call:
   the status stays until a call is heard there (docs/trunk-scan.md), or until an edit changes the facts the visit was
   refused on (@p edited), as its check is over for the visit. */
static int
test_y_quiet_no_check_outlasts_an_unqualified_carrier(int edited) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    g_yq.real_widths = 1;
    g_yq_monitor_nfm_hz = 13500;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, 512012500L) == 0);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "a row refused for its width", DSD_SCAN_STAY_HANGTIME, DSD_SCAN_QUIET_STATUS_NO_CHECK,
                          DSD_SCAN_QUIET_REASON_WIDTH);
    /* A carrier heard, which ends before any call is admitted: the visit's measurement is over. */
    dsd_engine_scan_quiet_note_activity(state);
    dsd_engine_scan_quiet_publish_row(opts, state);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "a short unqualified carrier ended", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_WIDTH);
    if (edited) {
        dsd_engine_scan_quiet_note_change(state);
    } else {
        state->scan_y_call_seq++; /* an admitted call explains the visit */
    }
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, edited ? "an edit since" : "a call was heard", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NONE, DSD_SCAN_QUIET_REASON_NONE);
    g_yq_monitor_nfm_hz = -1;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y no-check status after an unqualified carrier, edited %d\n", edited);
    }
    return rc;
}

/* issue #834: checked control traffic with no call on it (a P25 control channel's TSDUs, whose NID passes its BCH
   check) is evidence for the quiet check and the hangtime, but no call: "No check" stays until a call is heard there,
   a call the call store begins (docs/trunk-scan.md). */
static int
test_y_quiet_no_check_outlasts_checked_control_traffic(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    g_yq.real_widths = 1;
    g_yq_monitor_nfm_hz = 13500;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, 514512500L) == 0);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "a row refused for its width", DSD_SCAN_STAY_HANGTIME, DSD_SCAN_QUIET_STATUS_NO_CHECK,
                          DSD_SCAN_QUIET_REASON_WIDTH);
    /* Idle control traffic: content a gate passed, no call. */
    state->scan_y_content_seq++;
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "checked control traffic is no call", DSD_SCAN_STAY_HANGTIME,
                          DSD_SCAN_QUIET_STATUS_NO_CHECK, DSD_SCAN_QUIET_REASON_WIDTH);
    /* A call: the store begins it. */
    const dsd_call_observation call = {.protocol = DSD_SYNC_P25P1_POS,
                                       .slot = 0U,
                                       .kind = DSD_CALL_KIND_GROUP_VOICE,
                                       .ota_target_id = 300U,
                                       .policy_target_id = 300U,
                                       .ota_source_id = 30U};
    rc |= expect_true("a call begins", dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1);
    yq_timing_tick(opts, state);
    rc |= yq_expect_quiet(state, "a call was heard", DSD_SCAN_STAY_HANGTIME, DSD_SCAN_QUIET_STATUS_NONE,
                          DSD_SCAN_QUIET_REASON_NONE);
    g_yq_monitor_nfm_hz = -1;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y no-check status through checked control traffic\n");
    }
    return rc;
}

/* Issue #834: a call heard on a stay explains it, a call going on as much as one begun. A step the radio refused
   moved no carrier but began a new stay; the call it left going on is heard on it through its checked observations
   (CONTINUE, no new call), and the stay shows no "No check". */
static int
test_y_continuing_call_explains_a_new_stay(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    const dsd_call_observation call = {
        .protocol = DSD_SYNC_DMR_BS_VOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 100U,
        .policy_target_id = 100U,
        .ota_source_id = 1000U,
    };
    int rc = expect_true("the call begins", dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1);
    dsd_call_snapshot before;
    (void)dsd_call_state_get(state, 0U, &before);
    dsd_engine_scan_y_stay_begin(state); /* the refused step's new stay */
    (void)dsd_call_state_observe(state, &call, DSD_CALL_BOUNDARY_CONTINUE);
    dsd_call_snapshot after;
    (void)dsd_call_state_get(state, 0U, &after);
    rc |= expect_true("the same call goes on", after.epoch == before.epoch);
    rc |= expect_true("and is heard on the new stay", state->scan_y_call_seq != state->scan_y_stay_call_seq);
    /* Its voice may come with no further observation: the vocoder's media update of the call explains a stay too, and
       an update that says no media does not. */
    dsd_engine_scan_y_stay_begin(state);
    (void)decoded_media(state, 0U, 0, 0.0);
    rc |= expect_true("no media explains nothing", state->scan_y_call_seq == state->scan_y_stay_call_seq);
    (void)decoded_media(state, 0U, 1, 0.0);
    rc |=
        expect_true("the call's media is heard on the new stay", state->scan_y_call_seq != state->scan_y_stay_call_seq);
    free_test_runtime(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y continuing call\n");
    }
    return rc;
}

/* Issue #834: a -Y stay's frame evidence is its own. A row that lands, and a stay that begins (the -Y scan's start, a
   landing forgotten), clear what the frames before them noted: the time of the last checked or unchecked frame, and
   checked content no frame boundary has read yet (with -Y off nothing reads it). Either left would hold the new stay's
   row for -t after frames that carry nothing on it. */
static int
test_y_stay_starts_without_the_last_stays_frames(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    int rc = expect_true("the first step lands untyped row 0", yq_list(opts, state, 3, 0, 0, 523012500L) == 0);
    opts->trunk_hangtime = 1;
    char label[160];
    /* Row 0's last frame was checked content just now; row 1 lands. */
    state->scan_y_content_m = dsd_decode_now_mono_s();
    state->scan_y_unchecked_m = dsd_decode_now_mono_s();
    dsd_engine_scan_landing_note_row(state, 1, 523025000L, 0U);
    state->last_cc_sync_time = dsd_decode_time() - 2;
    state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 2.0;
    run_synced_frames(opts, state, 5, -1);
    DSD_SNPRINTF(label, sizeof label, "a landed row's empty frames yield past -t (frames %d)", g_frame_count);
    rc |= expect_true(label, g_frame_count == 1);
    /* Checked content no frame boundary read, then a new stay begins. */
    state->scan_y_content_seq += 3U;
    state->scan_y_unchecked_seq += 2U;
    dsd_engine_scan_y_stay_begin(state);
    /* An anchor of its own: a stay's frame boundary yields once per anchor. */
    state->last_cc_sync_time = dsd_decode_time() - 3;
    state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 3.0;
    run_synced_frames(opts, state, 5, -1);
    DSD_SNPRINTF(label, sizeof label, "a new stay's empty frames yield past -t (frames %d)", g_frame_count);
    rc |= expect_true(label, g_frame_count == 1);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y stay frame evidence\n");
    }
    return rc;
}

/* Issue #834: one hangtime deadline for the frame boundary, noCarrier() and the countdown: the anchor's whole-second
   rule (-t 1.8 lets a row go at the second wall-clock tick after it landed), never a second, sub-second count on the
   monotonic clock that only the frame boundary added. A row that landed late in a second (here 0.6 s before its
   second tick, on the monotonic clock 1.4 s ago) with frames carrying nothing leaves at that tick. */
static int
test_y_one_hangtime_deadline(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    int rc = expect_true("the first step lands untyped row 0", yq_list(opts, state, 3, 0, 0, 521012500L) == 0);
    opts->trunk_hangtime = 1.8f;
    state->last_cc_sync_time = dsd_decode_time() - 2; /* two wall-clock ticks: the rule lets it go */
    state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 1.4;
    yq_timing_tick(opts, state);
    const double left_s = state->scan_timing.deadline_m - dsd_decode_now_mono_s();
    run_synced_frames(opts, state, 5, -1);
    char label[160];
    DSD_SNPRINTF(label, sizeof label,
                 "the countdown is out (%.2f s left) and the frame boundary yields with it (frames %d)", left_s,
                 g_frame_count);
    rc |= expect_true(label, left_s <= 0.0 && g_frame_count == 1);
    noCarrier(opts, state);
    rc |= expect_true("and the step leaves the row", g_rtl_tune_calls == 1);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y one hangtime deadline\n");
    }
    return rc;
}

/* Issue #834: with -t 0 a row's call holds it frame after frame: a frame whose content passed its check is judged at
   the time it was noted, so the clock moving on between the note and the judgement never makes the frame that just
   proved the call too old to hold the row. On a clock that moves (the system's). */
static int
test_y_zero_hangtime_keeps_a_proven_call(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    int rc = expect_true("the first step lands untyped row 0", yq_list(opts, state, 3, 0, 0, 519012500L) == 0);
    opts->trunk_hangtime = 0;
    dsd_decode_clock_use_system();
    state->last_cc_sync_time = dsd_decode_time() - 2; /* landed 2 s ago */
    state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 2.0;
    run_synced_frames_noting(opts, state, 5, -1, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "-t 0, every frame proven: all 6 frames run, no step (frames %d, tunes %d)",
                 g_frame_count, g_rtl_tune_calls);
    rc |= expect_true(label, g_frame_count == 6 && g_rtl_tune_calls == 0);
    dsd_decode_clock_use_test(FROZEN_DECODE_T0_NS);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y zero hangtime\n");
    }
    return rc;
}

/* Issue #834: the -Y hangtime countdown is the one the step keeps: checked content inside -t holds the row past the
   hangtime anchor's -t, and an open verdict's hold until its end, so the published deadline runs to the later of them,
   on the decode clock the step reads. */
static int
test_y_hangtime_publishes_the_deadline_the_step_keeps(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    int rc = expect_true("the first step lands untyped row 0", yq_list(opts, state, 3, 0, 0, 518012500L) == 0);
    const double now_m = dsd_decode_now_mono_s();
    state->last_cc_sync_time = dsd_decode_time() - 11; /* the anchor's -t (10 s) ran out */
    state->last_cc_sync_time_m = now_m - 11.0;
    state->scan_y_content_m = now_m - 2.0; /* checked content 2 s ago: 8 s left */
    yq_timing_tick(opts, state);
    const double left_s = state->scan_timing.deadline_m - now_m;
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "content 2 s old: the countdown has %.2f s left (want 8)", left_s);
    rc |= expect_true(label, state->scan_timing.reason == DSD_SCAN_STAY_HANGTIME && left_s > 7.9 && left_s < 8.1);
    state->scan_y_content_m = now_m - 11.0;
    state->scan_y_partial_until_m = now_m + 0.5; /* an open verdict's hold */
    yq_timing_tick(opts, state);
    const double hold_left_s = state->scan_timing.deadline_m - now_m;
    DSD_SNPRINTF(label, sizeof label, "an open verdict's hold: the countdown has %.2f s left (want 0.5)", hold_left_s);
    rc |= expect_true(label, hold_left_s > 0.4 && hold_left_s < 0.6);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y hangtime countdown\n");
    }
    return rc;
}

/* issue #834 R10: a refusal of a capture is cached against that capture's stream generation, never the one the stream
   reads when the refusal is stored: the RTL thread may open a new generation (Fs/4 rotation back on) between the
   check's validation of a capture and its refusal (here of its rate). A publication on that new generation, whose
   rate is validated again, then measures the row instead of holding the stale "No check: rate". */
static int
test_y_quiet_refusal_keeps_the_refused_capture_generation(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    g_yq.rate_refused = 1;
    g_yq.bump_in_rate_check = 1;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, 513012500L) == 0);
    rc |= expect_true("the capture's rate is refused", scan_quiet_phase_get(state) == SCAN_QUIET_SUSPENDED
                                                           && g_yq.requests == 0 && !g_yq.bump_in_rate_check);
    g_yq.rate_refused = 0; /* the new generation runs a validated rate */
    dsd_engine_scan_quiet_publish_row(opts, state);
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "the new generation is measured (requests %d, phase %d)", g_yq.requests,
                 (int)scan_quiet_phase_get(state));
    rc |= expect_true(label, g_yq.requests == 1);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y refusal cached against the refused capture's generation\n");
    }
    return rc;
}

/* issue #834 R10: a capture refused on one stream generation is checked again once the stream runs another (the radio
   worker applied a supported rate or rotation just after the refusal), even with no revision moved: under syncs that
   keep the frame loop running, the frame boundary owes one republication per new generation, and the republication
   measures the row. */
static int
test_y_quiet_refused_row_republished_on_a_new_generation(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    g_yq.rate_refused = 1;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, 514012500L) == 0);
    rc |= expect_true("the capture's rate is refused",
                      scan_quiet_phase_get(state) == SCAN_QUIET_SUSPENDED && g_yq.requests == 0);
    rc |= expect_true("nothing owed on the same generation", dsd_engine_scan_quiet_take_republish(opts, state, 2) == 0);
    g_yq.rate_refused = 0;
    g_yq.gen_base++; /* the radio worker applied a supported rate */
    const int first_take = dsd_engine_scan_quiet_take_republish(opts, state, 2);
    const int second_take = dsd_engine_scan_quiet_take_republish(opts, state, 2);
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "the new generation owes one republication (takes %d, %d)", first_take,
                 second_take);
    rc |= expect_true(label, first_take == 1 && second_take == 0);
    dsd_engine_scan_quiet_publish_row(opts, state);
    rc |= expect_true("the republication measures the row", g_yq.requests == 1);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y refused row republished on a new generation\n");
    }
    return rc;
}

/* issue #834 R10: a -Y row refused for its width starts again on the same visit once the width is edited, through the
   frame boundary's owed republication (syncs that keep the frame loop running let no noCarrier() publish it), owed
   once per change. */
static int
test_y_quiet_refused_row_restarts_after_an_edit(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    g_yq.real_widths = 1;
    g_yq_monitor_nfm_hz = 13500;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, 511012500L) == 0);
    rc |=
        expect_true("refused for its width", scan_quiet_phase_get(state) == SCAN_QUIET_SUSPENDED && g_yq.requests == 0);
    rc |= expect_true("nothing owed before an edit", dsd_engine_scan_quiet_take_republish(opts, state, 2) == 0);
    opts->analog_nfm_bandwidth_hz = 12500;
    const int first_take = dsd_engine_scan_quiet_take_republish(opts, state, 2);
    const int second_take = dsd_engine_scan_quiet_take_republish(opts, state, 2);
    rc |= expect_true("the edit owes one republication", first_take == 1 && second_take == 0);
    /* Taken but not republished: back to the width published, then the edit again, owes again. */
    opts->analog_nfm_bandwidth_hz = 13500;
    rc |= expect_true("back as published: nothing owed", dsd_engine_scan_quiet_take_republish(opts, state, 2) == 0);
    opts->analog_nfm_bandwidth_hz = 12500;
    rc |= expect_true("the same edit again owes again", dsd_engine_scan_quiet_take_republish(opts, state, 2) == 1);
    dsd_engine_scan_quiet_publish_row(opts, state);
    rc |= expect_true("the same visit is measured at the new width", scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED
                                                                         && g_yq.requests == 1
                                                                         && g_yq.last.analog_width_hz == 12500U);
    g_yq_monitor_nfm_hz = -1;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y refused row restarts after an edit\n");
    }
    return rc;
}

/* issue #834 R6: the widths the WARN line names as checked are exactly the admitted ones, NFM and AM. */
static int
test_y_quiet_warn_widths_are_the_admitted_ones(void) {
    int rc = 0;
    static const int kinds[] = {DSD_ANALOG_DEMOD_FM, DSD_ANALOG_DEMOD_AM};
    for (size_t k = 0; k < sizeof kinds / sizeof kinds[0]; k++) {
        size_t count = 0U;
        const uint32_t* named = scan_quiet_warn_widths(kinds[k], &count);
        for (uint32_t hz = 1000U; hz <= 40000U; hz++) {
            int listed = 0;
            for (size_t i = 0; i < count; i++) {
                listed |= named[i] == hz;
            }
            if (listed != (__real_dsd_signal_quiet_analog_supported(kinds[k], hz, 1536000U) != 0)) {
                DSD_FPRINTF(stderr, "FAIL #834: kind %d width %u Hz: named %d, admitted %d\n", kinds[k], (unsigned)hz,
                            listed, !listed);
                rc = 1;
            }
        }
    }
    return rc;
}

/* -Y on an RTL capture (1.536 Msps, the shipped admission table): a typed row with the -8 monitor at an NFM width the
   calibration validated on its own (10, 12 and 15 kHz) is measured, one between the validated widths is not and gets
   no check (issue #834). */
static int
test_y_quiet_validated_nfm_width(int nfm_hz, int checked) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    g_yq.real_widths = 1;
    g_yq_monitor_nfm_hz = nfm_hz;
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 471012500L + (long int)nfm_hz * 1000L;
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, base_hz) == 0);
    if (checked) {
        rc |= expect_true("the width is checked in both classes",
                          g_yq.requests == 1
                              && g_yq.last.classes == (DSD_SIGNAL_QUIET_CLASS_12K5 | DSD_SIGNAL_QUIET_CLASS_ANALOG)
                              && g_yq.last.analog_width_hz == (uint32_t)nfm_hz);
    } else {
        noCarrier(opts, state);
        noCarrier(opts, state);
        rc |= expect_true("a width between the validated ones: no check", g_yq.requests == 0 && g_rtl_tune_calls == 0);
    }
    g_yq_monitor_nfm_hz = -1;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y validated NFM width %d\n", nfm_hz);
    }
    return rc;
}

/* -Y: the -8 analog monitor plays beside a typed digital row's decoder, so the row is judged in the monitor's class too,
   at the configured width; an unset NFM width (no definite channel) gets the row no check, as for an untyped row. */
static int
test_y_quiet_typed_row_judges_the_monitor(int nfm_hz) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    g_yq_monitor_nfm_hz = nfm_hz;
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 489012500L + (nfm_hz ? 0L : 4000000L);
    int rc = expect_true("the first step lands typed row 0", yq_list(opts, state, 3, 1, 1, base_hz) == 0);
    rc |= expect_true("the monitor plays on the typed row", opts->monitor_input_audio == 1 && opts->frame_dmr == 1);
    if (nfm_hz) {
        rc |= expect_true("the typed row is judged in both classes at the configured width",
                          g_yq.requests == 1
                              && g_yq.last.classes == (DSD_SIGNAL_QUIET_CLASS_12K5 | DSD_SIGNAL_QUIET_CLASS_ANALOG)
                              && g_yq.last.analog_width_hz == (uint32_t)nfm_hz);
    } else {
        noCarrier(opts, state);
        noCarrier(opts, state);
        rc |= expect_true("an unset NFM width: no check", g_yq.requests == 0 && g_rtl_tune_calls == 0);
    }
    g_yq_monitor_nfm_hz = -1;
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y typed row with the monitor, NFM width %d\n", nfm_hz);
    }
    return rc;
}

/* -Y: a row landed mid-transmission counts its checked content from its tune's issue. The row is measured as it
   lands (issue #834 R3); checked frames after the landing end its check: the row keeps its hangtime. With no frames
   the next pass steps on its quiet result, and the row it lands on is measured as it lands. */
static int
test_y_quiet_counts_from_the_landing(int heard) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 481012500L + (heard ? 0L : 4000000L);
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, 0, 1, base_hz) == 0);
    rc |= expect_true("measured as it lands", g_yq.requests == 1);
    if (heard) {
        g_frame_sync_type = DSD_SYNC_DMR_BS_VOICE_POS;
        run_synced_frames_noting(opts, state, 2, -1, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
        g_frame_sync_type = DSD_SYNC_NXDN_POS;
        noCarrier(opts, state);
        noCarrier(opts, state);
        rc |= expect_true("frames after the landing: no further request, no step",
                          g_yq.requests == 1 && g_rtl_tune_calls == 0 && g_yq.notices == 0
                              && scan_quiet_phase_get(state) == SCAN_QUIET_DONE);
    } else {
        noCarrier(opts, state);
        rc |= expect_true("no frames: stepped, and the next row measured as it lands",
                          g_yq.requests == 2 && g_rtl_tune_calls == 1 && g_yq.notices == 1);
    }
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y counts from the landing, heard %d\n", heard);
    }
    return rc;
}

/* -Y, issue #834 R1: syncs that keep coming and that their protocol's gate rejects (NXDN48 or dPMR noise) keep the
   synced-frames loop running, so the row never reaches noCarrier() through a no-sync hunt. The loop's frame-boundary
   yield collects the quiet result after the first rejected frame and leaves, and the next noCarrier() steps the row
   with its NOTICE, long before the hangtime; typed and untyped. A frame that left a PARTIAL verdict holds the yield
   until the frame after it, which completes it (PROVEN): the row keeps its hangtime. */
static int
test_y_quiet_noise_syncs_still_step(int typed) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 1820012500L + (typed ? 40000000L : 0L);
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, typed, 1, base_hz) == 0);
    rc |= expect_true("the landed row is measured as it lands", g_yq.requests == 1 && g_rtl_tune_calls == 0);
    run_synced_frames(opts, state, 5, -1);
    rc |= expect_true("the loop yields at the first rejected frame's boundary", g_frame_count == 1);
    noCarrier(opts, state);
    rc |= expect_true("the row steps on its quiet result", g_rtl_tune_calls == 1 && g_yq.notices == 1);
    yq_finish(opts, state);

    /* A PARTIAL frame, then the frame that completes it: no yield, no step. */
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    rc |= expect_true("the first step lands row 0", yq_list(opts, state, 3, typed, 1, base_hz + 20000000L) == 0);
    /* The longest hold, on the system decode clock: the steps below run well inside it. Three frames, each one's
       verdict PARTIAL: with no yield the loop decodes all three (a yield would leave after the first). */
    run_synced_frames_noting(opts, state, 2, -1, DSD_CONTENT_EVIDENCE_PARTIAL, SCAN_QUIET_PENDING_MAX_MS);
    rc |= expect_true("PARTIAL frames: no yield, every frame decoded, the check held",
                      g_frame_count == 3 && scan_quiet_phase_get(state) == SCAN_QUIET_READY);
    noCarrier(opts, state);
    rc |= expect_true("noCarrier() while the verdict is pending: no step, READY kept",
                      g_rtl_tune_calls == 0 && g_yq.notices == 0 && scan_quiet_phase_get(state) == SCAN_QUIET_READY);
    run_synced_frames_noting(opts, state, 0, -1, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
    noCarrier(opts, state);
    rc |= expect_true("completed: the row keeps its hangtime", g_rtl_tune_calls == 0 && g_yq.notices == 0);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y noise syncs, typed %d\n", typed);
    }
    return rc;
}

/* -Y: a row counts its checked content from its tune's issue. A Next whose RTL tune timed out lands while a frame
   decodes, and the checked frame the new channel carries comes before the outer pass notes the landing: it ends the
   row's check at its landing's publication, so the tap is never asked for the row and it keeps its hangtime. With
   nothing heard the row is measured as its landing is noted (issue #834 R3) and the next pass steps. */
static int
test_y_quiet_counts_from_the_walk_tune(int heard) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 529012500L + (heard ? 0L : 4000000L);
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, 0, 1, base_hz) == 0);
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("the Next walks into a timeout",
                      dsd_engine_channel_scan_walk_row(opts, state, 1, 1) == DSD_SCAN_WALK_PENDING);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    if (heard) {
        g_frame_sync_type = DSD_SYNC_DMR_BS_VOICE_POS;
        /* The tune lands while frame 0 decodes; the next frame is row 1's, and its gate passes it. */
        run_synced_frames_noting(opts, state, 1, 0, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
        g_frame_sync_type = DSD_SYNC_NXDN_POS;
    } else {
        land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    }
    g_yq.requests = 0; /* row 0's measurement, made as it landed */
    rc |= expect_true("the walk lands", dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED
                                            && dsd_engine_scan_landing_is_row(state, 1));
    g_yq.gen_base += (uint32_t)g_rtl_tune_calls;
    g_rtl_tune_calls = 0;
    if (heard) {
        noCarrier(opts, state);
        noCarrier(opts, state);
        rc |= expect_true("checked content between the walk's tune and its landing's note: no request, no step",
                          g_yq.requests == 0 && g_rtl_tune_calls == 0 && g_yq.notices == 0);
    } else {
        rc |= expect_true("nothing heard since the walk's tune: measured as its landing is noted",
                          g_yq.requests == 1 && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED);
        noCarrier(opts, state);
        rc |= expect_true("nothing heard since the walk's tune: stepped, the next row measured as it lands",
                          g_yq.requests == 2 && g_rtl_tune_calls == 1 && g_yq.notices == 1);
    }
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y counts from the walk's tune, heard %d\n", heard);
    }
    return rc;
}

/* -Y: a sync heard while a landed row's check was suspended (here a live-loop YSF sync after an invalidation) ends the
   row's check when it is published again: nothing more is requested and the row keeps its hangtime. With nothing heard
   the restarted check measures and the row steps on its quiet result. */
static int
test_y_quiet_sync_while_suspended_ends_the_check(int heard) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 471012500L + (heard ? 0L : 4000000L);
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, 0, 1, base_hz) == 0);
    rc |= expect_true("the landed row is measured as it lands", g_yq.requests == 1 && g_rtl_tune_calls == 0);
    dsd_engine_scan_quiet_note_change(state);
    if (heard) {
        g_frame_sync_type = DSD_SYNC_YSF_POS;
        run_synced_frames_noting(opts, state, 1, -1, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
        g_frame_sync_type = DSD_SYNC_NXDN_POS;
    }
    noCarrier(opts, state);
    noCarrier(opts, state);
    if (heard) {
        rc |= expect_true("a sync while suspended: no new request, no step",
                          g_yq.requests == 1 && g_rtl_tune_calls == 0 && g_yq.notices == 0
                              && scan_quiet_phase_get(state) == SCAN_QUIET_DONE);
    } else {
        rc |=
            expect_true("nothing heard while suspended: measured again and stepped, the next row measured as it lands",
                        g_yq.requests == 3 && g_rtl_tune_calls == 1 && g_yq.notices == 1);
    }
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y sync while suspended, heard %d\n", heard);
    }
    return rc;
}

/* -Y: a check that starts again 2 s after its row's landing (here after an invalidation, as a hold released, an edit or
   a config apply makes) measures the landed capture, and the row steps on its quiet result. */
static int
test_y_quiet_restart_late_in_the_visit_measures(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* A frequency unique to this case: engine.c caches its last tune in file statics. */
    const long int base_hz = 521012500L;
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, 0, 1, base_hz) == 0);
    rc |= expect_true("the landed row is measured as it lands", g_yq.requests == 1 && g_rtl_tune_calls == 0);
    dsd_engine_scan_quiet_note_change(state);
    g_live_realtime_ms += 2000U;
    noCarrier(opts, state);
    noCarrier(opts, state);
    rc |= expect_true("restarted 2 s after the landing: measured again and stepped, the next row measured as it lands",
                      g_yq.requests == 3 && g_rtl_tune_calls == 1 && g_yq.notices == 1);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y check restarted late in the visit\n");
    }
    return rc;
}

/* -Y: turning the setting on while a row is on air (from the menu, the API or a config apply) does not check that row:
   a call it heard while the setting was off moved nothing, so the setting applies from the next visit. The row keeps
   its hangtime. */
static int
test_y_quiet_turned_on_mid_visit_keeps_the_row(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* A frequency unique to this case: engine.c caches its last tune in file statics. */
    const long int base_hz = 525012500L;
    int rc =
        expect_true("the first step lands row 0 with the setting off", yq_list(opts, state, 3, 0, 0, base_hz) == 0);
    noCarrier(opts, state);
    opts->scan_skip_silent = 1;
    dsd_engine_scan_quiet_setting_changed(state, 1, 1);
    noCarrier(opts, state);
    noCarrier(opts, state);
    rc |= expect_true("on mid-visit: the row is not measured and keeps its hangtime",
                      g_yq.requests == 0 && g_rtl_tune_calls == 0 && g_yq.notices == 0
                          && scan_quiet_phase_get(state) == SCAN_QUIET_DONE);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y setting turned on mid-visit\n");
    }
    return rc;
}

/* -Y: the setting applies from the next tune. A Next issued while it was off (its RTL tune timed out) lands on its row
   before the setting turns on, and the outer poll notes the landing only after: that row is not measured and keeps its
   hangtime, since a call it carried while the setting was off moved nothing. The next Next, tuned with the setting on,
   is measured and steps on its quiet result. */
static int
test_y_quiet_turned_on_after_the_walk_tune(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* A frequency unique to this case: engine.c caches its last tune in file statics. */
    const long int base_hz = 537012500L;
    int rc =
        expect_true("the first step lands row 0 with the setting off", yq_list(opts, state, 3, 0, 0, base_hz) == 0);
    g_rtl_timeout_outstanding = 1;
    g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
    rc |= expect_true("the Next walks into a timeout",
                      dsd_engine_channel_scan_walk_row(opts, state, 1, 1) == DSD_SCAN_WALK_PENDING);
    g_rtl_timeout_outstanding = 0;
    g_rtl_tune_result = RTL_STREAM_TUNE_OK;
    land_outstanding_tune(&g_retune_in_flight, DSD_TRUNK_TUNE_RESULT_OK);
    opts->scan_skip_silent = 1;
    dsd_engine_scan_quiet_setting_changed(state, 1, 1);
    rc |= expect_true("the walk lands after the setting turned on",
                      dsd_engine_scan_untyped_poll(opts, state) == DSD_MANUAL_TUNE_LANDED
                          && dsd_engine_scan_landing_is_row(state, 1));
    g_yq.gen_base += (uint32_t)g_rtl_tune_calls;
    g_rtl_tune_calls = 0;
    noCarrier(opts, state);
    noCarrier(opts, state);
    rc |= expect_true("a row tuned before the setting turned on: not measured, keeps its hangtime",
                      g_yq.requests == 0 && g_rtl_tune_calls == 0 && g_yq.notices == 0
                          && scan_quiet_phase_get(state) == SCAN_QUIET_DONE);
    rc |= expect_true("the next Next is tuned with the setting on",
                      dsd_engine_channel_scan_walk_row(opts, state, 2, 1) == DSD_SCAN_WALK_LANDED
                          && dsd_engine_scan_landing_is_row(state, 2));
    g_yq.gen_base += (uint32_t)g_rtl_tune_calls;
    g_rtl_tune_calls = 0;
    rc |= expect_true("the next tune's row is measured as it lands",
                      g_yq.requests == 1 && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED);
    noCarrier(opts, state);
    rc |= expect_true("the next tune's row steps, and the row it lands on is measured",
                      g_yq.requests == 2 && g_rtl_tune_calls == 1 && g_yq.notices == 1);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y setting turned on after the walk's tune\n");
    }
    return rc;
}

/* -Y keep timing: a busy row, an operator hold, a single-row list, and heard voice under the voice gate never
   skip; a row the voice gate is still qualifying skips on a quiet result, and with the check busy its qualification
   expiry still steps. The rules a step would stay for are part of the row's conditions, so none is measured and no
   skip is logged that the step would not take: an avoided row whose paced departure is not due, a walk the scan owns
   still waiting on its tune, and a typed step still in flight (which also leaves no landing). Each case runs a few
   passes after the landing, up to its first step. */
enum {
    YQ_BUSY = 0,
    YQ_HOLD,
    YQ_SINGLE_ROW,
    YQ_VOICE_HEARD,
    YQ_QUALIFYING,
    YQ_QUALIFYING_BUSY,
    YQ_AVOIDED,
    YQ_WALK_AWAITED,
    YQ_STEP_IN_FLIGHT,
};

/* The keep cases a step would stay for: set up after the landing, which measured the row as it landed (issue #834 R3),
   so only the requests made once they are in force count. */
static void
yq_keep_stay(dsd_opts* opts, dsd_state* state, int which, long int base_hz, double now_m) {
    if (which == YQ_HOLD || which == YQ_AVOIDED || which == YQ_WALK_AWAITED) {
        g_yq.requests = 0;
    }
    if (which == YQ_HOLD) {
        state->lcn_scan_hold = 1;
    } else if (which == YQ_AVOIDED) {
        (void)dsd_state_trunk_lcn_avoid_set(state, 0U, 1);
        state->lcn_avoid_depart_m = now_m + 100.0;
    } else if (which == YQ_WALK_AWAITED) {
        dsd_engine_manual_tune_note_lcn_cycle(state, 4243U, (uint32_t)(base_hz + 1000000L), (uint32_t)base_hz, 1, 1, 1);
    } else if (which == YQ_STEP_IN_FLIGHT) {
        g_rtl_tune_result = RTL_STREAM_TUNE_TIMEOUT;
        state->last_cc_sync_time = dsd_decode_time() - 11;
        noCarrier(opts, state);
        g_rtl_tune_result = RTL_STREAM_TUNE_OK;
        g_rtl_tune_calls = 0;
        g_yq.requests = 0; /* the landed row's own measurement, made as it landed */
    }
}

static void
yq_keep_stay_clear(dsd_state* state, int which) {
    if (which == YQ_AVOIDED) {
        (void)dsd_state_trunk_lcn_avoid_set(state, 0U, 0);
    } else if (which == YQ_WALK_AWAITED) {
        dsd_engine_manual_tune_supersede(state);
        while (dsd_engine_manual_tune_poll(NULL, NULL) != DSD_MANUAL_TUNE_NONE) {}
    }
}

static int
yq_keep_case(int which) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(which != YQ_BUSY && which != YQ_QUALIFYING_BUSY);
    const long int base_hz = 481012500L + (long int)which * 4000000L;
    int rc =
        expect_true("the first step lands row 0",
                    yq_list(opts, state, which == YQ_SINGLE_ROW ? 1 : 3, which == YQ_STEP_IN_FLIGHT, 1, base_hz) == 0);
    const double now_m = dsd_decode_now_mono_s();
    yq_keep_stay(opts, state, which, base_hz, now_m);
    if (which >= YQ_VOICE_HEARD) {
        opts->scan_voice_only = 1;
        opts->scan_voice_qualify_ms = 1000;
        opts->scan_voice_hold_ms = 2000;
        seed_visit_anchor(state, now_m);
        state->scan_voice_gate_sync_m = now_m; /* a sync at the landing, before any request */
        if (which == YQ_VOICE_HEARD) {
            state->scan_voice_gate_voice_m = now_m;
        }
    }
    /* Up to the first step: the row a step lands on is measured as it lands (issue #834 R3), and would skip too. */
    for (int pass = 0; pass < 3 && g_rtl_tune_calls == 0; pass++) {
        noCarrier(opts, state);
    }
    const int skipped = g_rtl_tune_calls != 0;
    const int requested = g_yq.requests;
    switch (which) {
        case YQ_BUSY: rc |= expect_true("a busy row stays", !skipped && requested == 1); break;
        case YQ_HOLD: rc |= expect_true("a held row is never measured", !skipped && requested == 0); break;
        case YQ_SINGLE_ROW: rc |= expect_true("a single-row list never measures", !skipped && requested == 0); break;
        case YQ_VOICE_HEARD:
            rc |= expect_true("heard voice: the quiet result is never used, and declined",
                              !skipped && requested == 1 && g_yq.notices == 0
                                  && scan_quiet_phase_get(state) == SCAN_QUIET_DONE
                                  && dsd_engine_scan_quiet_service(opts, state) == 0);
            break;
        case YQ_QUALIFYING: rc |= expect_true("qualifying: a quiet result steps", skipped && g_yq.notices == 1); break;
        case YQ_AVOIDED:
        case YQ_WALK_AWAITED:
        case YQ_STEP_IN_FLIGHT:
            rc |= expect_true("a row a step would stay on is never measured, and no skip is logged",
                              !skipped && requested == 0 && g_yq.notices == 0);
            break;
        default:
            rc |= expect_true("qualifying, busy: no step before the expiry", !skipped && requested == 1);
            state->scan_voice_gate_sync_m = now_m - 2.0;
            noCarrier(opts, state);
            rc |= expect_true("qualifying, busy: the expiry still steps", g_rtl_tune_calls == 1 && g_yq.notices == 0);
            break;
    }
    opts->scan_voice_only = 0;
    state->lcn_scan_hold = 0;
    yq_keep_stay_clear(state, which);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y keep case %d\n", which);
    }
    return rc;
}

/* -Y: an analog row whose carrier opened (the tone gate off) after its quiet result came stays: the result is
   declined, nothing steps, and the visit asks no more. */
static int
test_y_quiet_open_analog_carrier_stays(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    opts->scanner_mode = 1;
    mark_scan_list_imported(opts);
    opts->trunk_hangtime = 30;
    opts->scan_skip_silent = 1;
    opts->analog_nfm_bandwidth_hz = 12500;
    state->rtl_ctx = (RtlSdrContext*)state;
    state->lcn_freq_count = 2;
    state->trunk_lcn_freq[0] = 154655000L;
    state->trunk_lcn_freq[1] = 154665000L;
    int rc = expect_true("nfm row 0", dsd_channel_mode_set(state, 0, DSD_SCAN_MODE_NFM) == 0);
    rc |= expect_true("nfm row 1", dsd_channel_mode_set(state, 1, DSD_SCAN_MODE_NFM) == 0);
    state->last_cc_sync_time = dsd_decode_time() - 40;
    noCarrier(opts, state);
    g_yq.gen_base += (uint32_t)g_rtl_tune_calls;
    g_rtl_tune_calls = 0;
    rc |= expect_true("the nfm row on air", state->lcn_freq_roll == 1 && opts->analog_only == 1);
    rc |= expect_true("the nfm row is measured in the analog class as it lands",
                      g_yq.requests == 1 && g_yq.last.classes == DSD_SIGNAL_QUIET_CLASS_ANALOG
                          && g_yq.last.analog_width_hz == 12500U);
    state->analog_rx.carrier_open = 1;
    state->analog_rx.gate = DSD_ANALOG_TONE_GATE_OFF;
    noCarrier(opts, state);
    noCarrier(opts, state);
    rc |= expect_true("an open carrier stays",
                      g_rtl_tune_calls == 0 && state->lcn_freq_roll == 1 && g_yq.notices == 0 && g_yq.requests == 1);
    state->analog_rx.carrier_open = 0;
    yq_finish(opts, state);
    return rc;
}

/* live_run_until() with a decode-time limit of its own, @p limit_ms after LIVE_T0_NS: the cases here run on a flowing
   stream, which live_run_until() gives up on 2 s after. */
static int64_t
yq_live_run_until(dsd_opts* opts, dsd_state* state, int (*moved)(const dsd_opts* opts, const dsd_state* state),
                  uint64_t limit_ms) {
    g_live.watch = moved;
    g_live.seen_ms = -1;
    for (int pass = 0; pass < 400 && g_live.seen_ms < 0 && live_elapsed_ms() <= limit_ms; pass++) {
        dsd_engine_test_live_scanner_run(opts, state, 1);
        live_watch();
    }
    g_live.watch = NULL;
    return g_live.seen_ms;
}

static int
yq_tuned_twice(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_rtl_tune_calls >= 2;
}

static int
yq_tuned_once(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_rtl_tune_calls >= 1;
}

/* End to end through the live loop (the real hunt over a flowing RTL stream, its 300-symbol quiet service, the real
   interruption routing and noCarrier()): a -Y row whose channel is quiet is left within a few passes of its landing,
   long before its hangtime; with skip-silent off it waits the hangtime out. */
static int
test_live_y_skips_a_quiet_row(int on) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, 0U);
    yq_start(1);
    g_live_fake_realtime = 0; /* the live RTL path runs on the real realtime clock */
    static const dsd_rtl_stream_metrics_hooks metrics = {
        .output_rate_hz = live_output_rate_hz,
        .output_kind = live_output_kind,
        .symbol_profile = live_symbol_profile,
        .stream_generation = yq_stream_gen,
    };
    dsd_rtl_stream_metrics_hooks_set(&metrics);
    live_y_list(opts, state, on ? 474012500L : 484012500L);
    opts->trunk_hangtime = 2;
    state->last_cc_sync_time = dsd_decode_time() - 10; /* the first step at once */
    opts->scan_skip_silent = on;
    yq_dmr_only(opts);
    const int64_t landed_ms = yq_live_run_until(opts, state, yq_tuned_once, 2000U);
    const int64_t left_ms = yq_live_run_until(opts, state, yq_tuned_twice, 6000U);
    int rc = expect_true("live -Y: the first row lands", landed_ms >= 0);
    if (on) {
        rc |= live_expect_between("live -Y: a quiet row is left soon after its landing", left_ms - landed_ms, 0, 600);
        rc |= expect_true("live -Y: one skip, one NOTICE", g_yq.requests >= 1 && g_yq.notices == 1);
    } else {
        rc |= live_expect_between("live -Y off: the row waits its hangtime out", left_ms - landed_ms, 2000, 4000);
        rc |= expect_true("live -Y off: nothing asked", g_yq.requests == 0 && g_yq.notices == 0);
    }
    yq_stop();
    live_session_stop(opts, state);
    return rc;
}

static int
live_trunk_quiet_left(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return g_rtl_tune_calls > 0 && g_rtl_tune_freq == (uint32_t)g_live_second_hz;
}

/* The same through the live loop for a trunk scan: its pass's tick publishes the target on air, the hunt collects the
   quiet result, and the next pass's tick skips the target long before its 3 s dwell. */
static int
test_live_trunk_scan_skips_a_quiet_target(int on) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, 0U);
    yq_start(1);
    g_live_fake_realtime = 0;
    static const dsd_rtl_stream_metrics_hooks metrics = {
        .output_rate_hz = live_output_rate_hz,
        .output_kind = live_output_kind,
        .symbol_profile = live_symbol_profile,
        .stream_generation = yq_stream_gen,
    };
    dsd_rtl_stream_metrics_hooks_set(&metrics);
    char path[DSD_TEST_PATH_MAX];
    const long int base_hz = on ? 476012500L : 478012500L;
    g_live_second_hz = base_hz + 1000000L;
    g_live_trunk_dwell_ms = 3000;
    yq_dmr_only(opts);
    opts->scan_skip_silent = on;
    int rc = expect_true("live quiet trunk scan set up", live_trunk_scan(opts, state, path, sizeof path, base_hz) == 0);
    g_live_trunk_dwell_ms = 250;
    g_yq.gen_base = 100U; /* the landing's capture is newer than the generation read at its tune */
    if (rc == 0) {
        const int64_t left_ms = yq_live_run_until(opts, state, live_trunk_quiet_left, 5000U);
        if (on) {
            rc |= live_expect_between("live trunk scan: a quiet target is left at once", left_ms, 0, 600);
            rc |= expect_true("live trunk scan: one skip, one NOTICE", g_yq.requests >= 1 && g_yq.notices == 1);
        } else {
            rc |= live_expect_between("live trunk scan off: the dwell runs", left_ms, 3000, 4000);
            rc |= expect_true("live trunk scan off: nothing asked", g_yq.requests == 0);
        }
        dsd_engine_trunk_scan_shutdown(opts, state);
    }
    (void)remove(path);
    yq_stop();
    live_session_stop(opts, state);
    return rc;
}

/* Issue #834 follow-up: the early hand-back end to end, for a -Y row (@p trunk 0) and a trunk-scan conventional target
   (@p trunk 1). The live loop runs the real hunt over a flowing RTL stream, with the engine's hooks installed. The fake
   tap answers the landed visit's request, quiet, only once the hunt in progress has read YQ_EARLY_ANSWER_SYMBOLS
   symbols, between its 300- and 600-symbol points, and never answers a later visit's. The hunt hands back at once,
   having read no symbol past the answer, instead of at its 600-symbol point; the owner's next pass skips the visit
   with one tune and one NOTICE line, and the next visit, never answered, keeps the tuner.

   The check's request deadline (400 ms) and its READY age (250 ms) run on the realtime clock, kept apart from the
   stream's decode clock. The case keeps yq_start()'s fake realtime clock from landing to hand-back: on this thread
   only a sleep moves it, so a host pause cannot run either out while the simulated stream stands still. A real
   pause of YQ_HOST_PAUSE_MS after YQ_HOST_PAUSE_SYMBOLS symbols, longer than the deadline, shows it. */
enum {
    YQ_EARLY_ANSWER_SYMBOLS = 400,
    YQ_HUNT_POINT_SYMBOLS = 300,
    YQ_HOST_PAUSE_SYMBOLS = 200,
    YQ_HOST_PAUSE_MS = 450,
};

static int
live_quiet_early_hand_back_case(int trunk) {
    const char* what = trunk ? "live trunk scan" : "live -Y";
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    live_session_start(opts, state, RTL_STREAM_OUTPUT_FSK_DISCRIMINATOR, 0U);
    yq_start(1); /* its fake realtime clock stays on to the end */
    static const dsd_rtl_stream_metrics_hooks metrics = {
        .output_rate_hz = live_output_rate_hz,
        .output_kind = live_output_kind,
        .symbol_profile = live_symbol_profile,
        .stream_generation = yq_stream_gen,
    };
    dsd_rtl_stream_metrics_hooks_set(&metrics);
    g_yq.answer_after_symbols = YQ_EARLY_ANSWER_SYMBOLS;
    g_yq.pause_at_symbols = YQ_HOST_PAUSE_SYMBOLS;
    g_yq.pause_ms = YQ_HOST_PAUSE_MS;
    hunt_watch_arm(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = trunk ? 492012500L : 490012500L;
    const long int next_hz = base_hz + 1000000L;
    char path[DSD_TEST_PATH_MAX] = {0};
    int rc = 0;
    int64_t left_ms = -1;
    if (trunk) {
        g_live_second_hz = next_hz;
        g_live_trunk_dwell_ms = 3000; /* nothing but the skip leaves a target */
        yq_dmr_only(opts);
        opts->scan_skip_silent = 1;
        rc |= expect_true("live trunk scan set up", live_trunk_scan(opts, state, path, sizeof path, base_hz) == 0);
        g_live_trunk_dwell_ms = 250;
        g_yq.gen_base = 100U; /* the landing's capture is newer than the generation read at its tune */
        if (rc == 0) {
            left_ms = yq_live_run_until(opts, state, live_trunk_quiet_left, 2000U);
        }
    } else {
        live_y_list(opts, state, base_hz);
        opts->trunk_hangtime = 30;                         /* nothing but the skip leaves a row */
        state->last_cc_sync_time = dsd_decode_time() - 40; /* the first step at once */
        opts->scan_skip_silent = 1;
        yq_dmr_only(opts);
        /* The landing's tune, then the skip's. */
        left_ms = yq_live_run_until(opts, state, yq_tuned_twice, 2000U);
    }
    /* The next visit, never answered, keeps the tuner for two more passes. */
    for (int pass = 0; rc == 0 && pass < 2; pass++) {
        dsd_engine_test_live_scanner_run(opts, state, 1);
    }
    if (rc == 0) {
        rc |= expect_true("the visit is left", left_ms >= 0);
        if (g_hunt_watch.answered_at != YQ_EARLY_ANSWER_SYMBOLS || g_hunt_watch.returned_at != YQ_EARLY_ANSWER_SYMBOLS
            || g_hunt_watch.returned_sync != DSD_SYNC_NONE) {
            DSD_FPRINTF(stderr,
                        "FAIL: %s: the hunt saw the answer after %d symbols and returned %d after %d; want both after "
                        "%d (before its %d-symbol point), with no sync\n",
                        what, g_hunt_watch.answered_at, g_hunt_watch.returned_sync, g_hunt_watch.returned_at,
                        YQ_EARLY_ANSWER_SYMBOLS, 2 * YQ_HUNT_POINT_SYMBOLS);
            rc |= 1;
        }
        rc |= expect_true("exactly one tune, to the next visit",
                          g_rtl_tune_calls == (trunk ? 1 : 2) && g_rtl_tune_freq == (uint32_t)next_hz);
        rc |= expect_true("exactly one skip NOTICE", g_yq.notices == 1);
        rc |= expect_true("the host paused inside the hunt", g_yq.paused == 1);
    }
    if (trunk) {
        dsd_engine_trunk_scan_shutdown(opts, state);
        (void)remove(path);
    }
    hunt_watch_arm(0);
    yq_stop();
    live_session_stop(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: %s early hand-back between hunt points\n", what);
    }
    return rc;
}

static int
test_live_quiet_early_hand_back(void) {
    return live_quiet_early_hand_back_case(0) | live_quiet_early_hand_back_case(1);
}

/* Issue #834 R1, trunk scan: a target whose noise keeps passing a sync word its protocol's gate rejects (NXDN48 or dPMR
   noise) keeps the synced-frames loop running, so the hunt's 300-symbol service never comes and the outer pass that
   publishes the target never runs. The loop's frame-boundary service collects the quiet result after the first
   rejected frame, and the per-frame tick skips the target with its NOTICE, long before its 3 s dwell. That tick tuned
   the next target, so it publishes it too (issue #834 R4): the next target is measured at once, and the frame
   boundary after it skips it in turn, still with no outer pass. With the setting off nothing is asked and the target
   stays. */
/* A trunk scan of two DMR conventional targets on RTL input over the fake tap, skip-silent @p on, whose one outer pass
   notes target 0's landing and publishes it (the tap asked, with the setting on). Returns 0 when it did. */
static int
trunk_quiet_one_pass(dsd_opts* opts, dsd_state* state, char* path, size_t path_size, long int base_hz, int on) {
    yq_start(1);
    reset_rtl_profile_fakes();
    dsd_trunk_tuning_requests_reset();
    opts->audio_in_type = AUDIO_IN_RTL;
    state->rtl_ctx = (RtlSdrContext*)state;
    yq_dmr_only(opts);
    opts->scan_skip_silent = on;
    g_live_trunk_dwell_ms = 3000;
    int rc = expect_true("trunk scan set up", live_trunk_scan(opts, state, path, path_size, base_hz) == 0);
    g_live_trunk_dwell_ms = 250;
    g_yq.gen_base = 100U; /* the landing's capture is newer than the generation read at its tune */
    /* One outer pass: its tick notes target 0's landing and publishes it, and the tap is asked. No pass after it
       collects the answer: only the frame boundaries can. */
    if (on) {
        dsd_engine_trunk_scan_quiet_service_pass(state);
    }
    dsd_trunk_scan_hook_tick(opts, state);
    rc |= expect_true("target 0 landed and, on, measured",
                      g_rtl_tune_freq == (uint32_t)base_hz && g_yq.requests == (on ? 1 : 0)
                          && scan_quiet_phase_get(state) == (on ? SCAN_QUIET_REQUESTED : SCAN_QUIET_SUSPENDED));
    return rc;
}

static int
test_trunk_quiet_noise_syncs_still_skip(int on) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = on ? 1301012500L : 1311012500L;
    int rc = trunk_quiet_one_pass(opts, state, path, sizeof path, base_hz, on);
    const int tunes = g_rtl_tune_calls;
    run_synced_frames(opts, state, 0, -1);
    if (on) {
        rc |= expect_true("the per-frame tick skips the target at the first rejected frame's boundary",
                          g_rtl_tune_calls == tunes + 1 && g_rtl_tune_freq == (uint32_t)(base_hz + 1000000L)
                              && g_yq.notices == 1);
        rc |= expect_true("the tick that advanced publishes the next target: measured at once",
                          g_yq.requests == 2 && g_yq.last.frequency_hz == (uint32_t)(base_hz + 1000000L)
                              && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED);
        run_synced_frames(opts, state, 0, -1);
        rc |= expect_true("the next rejected frame's boundary skips it in turn, with no outer pass",
                          g_rtl_tune_calls == tunes + 2 && g_rtl_tune_freq == (uint32_t)base_hz && g_yq.notices == 2);
    } else {
        run_synced_frames(opts, state, 5, -1);
        rc |= expect_true("off: nothing asked, the target stays",
                          g_rtl_tune_calls == tunes && g_yq.requests == 0 && g_yq.notices == 0);
    }
    dsd_engine_trunk_scan_shutdown(opts, state);
    (void)remove(path);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: trunk scan noise syncs, skip-silent %d\n", on);
    }
    return rc;
}

/* Issue #834 R5: a check suspended while its landing is still in force (here a note of change; on air, a receive request
   the stream numbered) is published again at the next frame boundary, once, though the syncs keep coming and no outer
   pass or noCarrier() runs: measured again, then skipped at the boundary after, for the trunk scan and for -Y. */
static int
test_trunk_quiet_suspended_target_republished(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    char path[DSD_TEST_PATH_MAX];
    /* A frequency unique to this case: engine.c caches its last tune in file statics. */
    const long int base_hz = 1321012500L;
    int rc = trunk_quiet_one_pass(opts, state, path, sizeof path, base_hz, 1);
    const int tunes = g_rtl_tune_calls;
    dsd_engine_scan_quiet_note_change(state);
    run_synced_frames(opts, state, 0, -1);
    rc |= expect_true("trunk: suspended, then published again at the frame boundary and measured",
                      g_yq.requests == 2 && scan_quiet_phase_get(state) == SCAN_QUIET_REQUESTED
                          && g_rtl_tune_calls == tunes);
    run_synced_frames(opts, state, 0, -1);
    rc |= expect_true("trunk: skipped at the boundary after", g_rtl_tune_calls == tunes + 1 && g_yq.notices == 1);
    dsd_engine_trunk_scan_shutdown(opts, state);
    (void)remove(path);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: trunk scan suspended target republished\n");
    }
    return rc;
}

static int
test_y_quiet_suspended_row_republished(int typed) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 1331012500L + (typed ? 10000000L : 0L);
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, typed, 1, base_hz) == 0);
    rc |= expect_true("measured as it lands", g_yq.requests == 1);
    dsd_engine_scan_quiet_note_change(state);
    run_synced_frames(opts, state, 5, -1);
    rc |= expect_true("-Y: published again at the first boundary, measured, and the loop yields at the next",
                      g_yq.requests == 2 && g_frame_count == 2 && g_rtl_tune_calls == 0);
    noCarrier(opts, state);
    rc |= expect_true("-Y: the row steps on its quiet result", g_rtl_tune_calls == 1 && g_yq.notices == 1);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y suspended row republished, typed %d\n", typed);
    }
    return rc;
}

/* The operator's `Y`, as app-control applies it: every hold change on the -Y scan notes a quiet-check change first
   (dsd_engine_channel_scan_entry_cancel()). */
static void
yq_operator_hold(dsd_state* state, int on) {
    dsd_engine_channel_scan_entry_cancel(state);
    state->lcn_scan_hold = on ? 1U : 0U;
}

/* Issue #834: a -Y row published under an operator hold is SUSPENDED with no reason to show (a hold is the visit's own
   condition). Releasing the hold moves only the quiet-check change number, and under syncs that keep the frame loop
   running no noCarrier() publishes the row: the frame boundary owes it one republication, so the same visit is
   measured and skipped, not left unchecked for the rest of its hangtime. */
static int
test_y_quiet_released_hold_republished(void) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(1);
    /* A frequency unique to this case: engine.c caches its last tune in file statics. */
    int rc = expect_true("the first step lands row 0", yq_list(opts, state, 3, 0, 1, 1351012500L) == 0);
    rc |= expect_true("measured as it lands", g_yq.requests == 1);
    yq_operator_hold(state, 1);
    run_synced_frames(opts, state, 2, -1);
    rc |= expect_true("held: suspended at the boundary, republished under the hold, no check, no step",
                      scan_quiet_phase_get(state) == SCAN_QUIET_SUSPENDED && g_yq.requests == 1 && g_frame_count == 3
                          && g_rtl_tune_calls == 0);
    rc |= expect_true("held: nothing more owed while the hold stands",
                      dsd_engine_scan_quiet_take_republish(opts, state, SCAN_QUIET_OWNER_Y) == 0);
    yq_operator_hold(state, 0);
    run_synced_frames(opts, state, 5, -1);
    char label[160];
    DSD_SNPRINTF(label, sizeof label,
                 "released: published again at the first boundary, measured, and the loop yields at the next "
                 "(requests %d, frames %d, tunes %d)",
                 g_yq.requests, g_frame_count, g_rtl_tune_calls);
    rc |= expect_true(label, g_yq.requests == 2 && g_frame_count == 2 && g_rtl_tune_calls == 0);
    noCarrier(opts, state);
    rc |= expect_true("released: the row steps on its quiet result", g_rtl_tune_calls == 1 && g_yq.notices == 1);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y released hold republished\n");
    }
    return rc;
}

/* Issue #834 item 3: frames that keep coming never let noCarrier(), where the -Y step is decided, run. A row whose frames
   carry no content a protocol's CRC/FEC gate passed (NXDN48 noise) leaves at a frame boundary once -t has run out, with
   skip-silent on or off and no visit cap; a real call, whose checks pass, keeps the row; the protocols whose hunt stamps
   the hangtime anchor on raw syncs keep it as before; and no stay is overridden. Each case lands row 0, then makes the
   row's -t (10 s) run out by moving its anchors back. */
enum {
    YC_NOISE = 0,     /* rejected syncs: yields at the first boundary, noCarrier() steps */
    YC_CALL,          /* every frame's content passes its gate: no yield; then the content stops: yields */
    YC_ANCHOR_FRESH,  /* the hangtime anchor fresh (a DMR or P25 hunt stamps it on raw syncs): no yield */
    YC_HOLD,          /* an operator hold */
    YC_WALK_AWAITED,  /* a walk the scan owns waiting on its tune */
    YC_SINGLE_ROW,    /* nowhere else to go */
    YC_VOICE_GATE,    /* --scan-voice-only owns the step */
    YC_UNCHECKED_SET, /* the default set (-fa: X2-TDMA and ProVoice in it) with rejected NXDN48 syncs: steps */
    YC_ONCE,          /* a noCarrier() that did not step: no second yield for the same anchor */
    YC_QUIET_FIRST,   /* skip-silent on, a quiet row inside -t: the quiet yield steps it with its NOTICE */
    YC_PARTIAL,       /* verdicts still open (PARTIAL): no yield until the latest hold, capped at 1 s, is -t old */
    YC_STALE_NOTES,   /* a check, an open verdict and an unchecked frame the row left noted: the landing forgets all */
    YC_UNCHECKED_FRAMES,  /* X2-TDMA frames, which no check can prove: held while they come, then steps */
    YC_UNLANDED,          /* rejected syncs on a stay no row landing is in force for (the scan's start frequency, a
                            placeholder row): yields at the first boundary, noCarrier() steps */
    YC_PARTIAL_DEADLINE,  /* an open verdict's hold is a deadline: once it ended, with the anchors -t old, it yields at
                            once, not -t later */
    YC_SYNC_LOST_CONTENT, /* the sync lost mid-call (an M17 or D-STAR call whose syncs stamp no anchor): noCarrier()
                             keeps the row while its last checked content is inside -t, then steps */
    YC_LISTENING,         /* the whole-second -t since the landing run out, but the input came back from the retune's
                             mute under -t ago: no yield (none spent) until -t since then has run out, then steps */
    YC_PROOF_ENDS_HOLD,   /* an open verdict's hold, then a frame whose checks pass resolves it: the hold ends there,
                             so once that content is -t old the row yields at once, not at the old deadline */
    YC_PROOF_SAME_FRAME,  /* one frame noting an open verdict and passing checks: proof dominates, no hold starts */
};

/* The row's -t run out: the hangtime anchor and the last checked content 11 s back (the rig's -t is 10 s). */
static void
yc_age(dsd_state* state, int anchor_too) {
    if (anchor_too) {
        state->last_cc_sync_time = dsd_decode_time() - 11;
        state->last_cc_sync_time_m = dsd_decode_now_mono_s() - 11.0;
    }
    state->scan_y_content_m = dsd_decode_now_mono_s() - 11.0;
}

static void
yc_setup(dsd_opts* opts, dsd_state* state, int which, long int base_hz) {
    if (which == YC_HOLD) {
        state->lcn_scan_hold = 1;
    } else if (which == YC_WALK_AWAITED) {
        dsd_engine_manual_tune_note_lcn_cycle(state, 4343U, (uint32_t)(base_hz + 1000000L), (uint32_t)base_hz, 1, 1, 1);
    } else if (which == YC_VOICE_GATE) {
        opts->scan_voice_only = 1;
        opts->scan_voice_qualify_ms = 60000;
        opts->scan_voice_hold_ms = 60000;
        seed_visit_anchor(state, dsd_decode_now_mono_s());
    } else if (which == YC_UNCHECKED_SET || which == YC_UNCHECKED_FRAMES) {
        opts->frame_x2tdma = 1;
        opts->frame_provoice = 1;
    }
    if (which == YC_UNLANDED) {
        dsd_engine_scan_landing_forget(state);
    }
    if (which == YC_LISTENING) {
        g_rtl_listening_rc = 1;
        g_rtl_listening_since_ns = (uint64_t)((dsd_decode_now_mono_s() - 2.0) * 1e9);
    }
    if (which != YC_QUIET_FIRST) { /* a quiet row steps on its result long before -t runs out */
        yc_age(state, which != YC_ANCHOR_FRESH);
    }
}

static void
yc_clear(dsd_opts* opts, dsd_state* state, int which) {
    state->lcn_scan_hold = 0;
    opts->scan_voice_only = 0;
    opts->frame_x2tdma = 0;
    opts->frame_provoice = 0;
    g_rtl_listening_rc = 0;
    if (which == YC_WALK_AWAITED) {
        dsd_engine_manual_tune_supersede(state);
        while (dsd_engine_manual_tune_poll(NULL, NULL) != DSD_MANUAL_TUNE_NONE) {}
    }
}

/* The cases whose frames hold the row, then let it go once what held it is -t old: open verdicts and unchecked
   frames. */
static int
yc_check_held_then_steps(dsd_opts* opts, dsd_state* state, int which) {
    int rc = 0;
    const double now_m = dsd_decode_now_mono_s();
    if (which == YC_PARTIAL) {
        rc |= expect_true("open verdicts: no yield, no step", g_frame_count == 6 && g_rtl_tune_calls == 0);
        rc |= expect_true("open verdicts: never content",
                          state->scan_y_content_seq == 0U && state->scan_y_content_m < now_m - 10.0);
        rc |= expect_true("open verdicts: the hold capped at 1 s",
                          state->scan_y_partial_until_m > now_m + 0.5 && state->scan_y_partial_until_m <= now_m + 1.01);
        state->scan_y_partial_until_m = now_m - 11.0; /* the latest hold ended -t ago */
    } else {
        rc |= expect_true("unchecked frames: no yield, no step", g_frame_count == 6 && g_rtl_tune_calls == 0);
        rc |= expect_true("unchecked frames: never content", state->scan_y_content_seq == 0U);
        state->scan_y_unchecked_m = now_m - 11.0; /* the last of them -t ago */
    }
    run_synced_frames(opts, state, 5, -1);
    rc |= expect_true("what held the row is -t old: yields", g_frame_count == 1);
    noCarrier(opts, state);
    rc |= expect_true("and steps", g_rtl_tune_calls == 1);
    return rc;
}

/* Issue #834: the -Y hangtime is one rule at a frame boundary and in noCarrier(): -t since the latest of the landing or
   hangtime anchor, the last checked content and the last unchecked protocol's frame, and past an open verdict's hold,
   a deadline of its own (docs/trunk-scan.md). */
static int
yc_check_one_rule(dsd_opts* opts, dsd_state* state, int which) {
    int rc = 0;
    const double now_m = dsd_decode_now_mono_s();
    if (which == YC_PARTIAL_DEADLINE) {
        rc |=
            expect_true("open verdict deadline: held while the hold runs", g_frame_count == 6 && g_rtl_tune_calls == 0);
        state->scan_y_partial_until_m = now_m - 0.05; /* the hold just ended; everything else is -t old */
        run_synced_frames(opts, state, 5, -1);
        char label[160];
        DSD_SNPRINTF(label, sizeof label, "open verdict deadline: yields once the hold ended, not -t later (frames %d)",
                     g_frame_count);
        rc |= expect_true(label, g_frame_count == 1);
        noCarrier(opts, state);
        rc |= expect_true("open verdict deadline: and steps", g_rtl_tune_calls == 1);
        return rc;
    }
    /* YC_SYNC_LOST_CONTENT: the frames' checked content is fresh, the hangtime anchor -t old, and the sync is lost. */
    state->scan_y_content_m = now_m;
    noCarrier(opts, state);
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "sync lost mid-call: checked content 0 s old keeps the row (tunes %d)",
                 g_rtl_tune_calls);
    rc |= expect_true(label, g_rtl_tune_calls == 0);
    state->scan_y_content_m = now_m - 11.0;
    noCarrier(opts, state);
    rc |= expect_true("sync lost mid-call: the content -t old, it steps", g_rtl_tune_calls == 1);
    return rc;
}

/* YC_LISTENING: rejected syncs keep coming on a row whose input came back from the retune's mute 2 s ago, after the
   landing 11 s ago. noCarrier() would refuse to step before -t since then, so the frame loop does not yield for it (a
   yield spent there is owed no second time for this landing and anchor); once -t since the input's return has run out
   it yields and noCarrier() steps. */
static int
yc_check_listening(dsd_opts* opts, dsd_state* state) {
    int rc = 0;
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "listening under -t: no yield, no step (frames %d, tunes %d)", g_frame_count,
                 g_rtl_tune_calls);
    rc |= expect_true(label, g_frame_count == 6 && g_rtl_tune_calls == 0);
    noCarrier(opts, state);
    rc |= expect_true("listening under -t: noCarrier() keeps the row", g_rtl_tune_calls == 0);
    /* The input came back 10.5 s ago, still after the landing: -t since then has run out. */
    g_rtl_listening_since_ns = (uint64_t)((dsd_decode_now_mono_s() - 10.5) * 1e9);
    run_synced_frames(opts, state, 5, -1);
    DSD_SNPRINTF(label, sizeof label, "listened for -t: yields at the first boundary (frames %d)", g_frame_count);
    rc |= expect_true(label, g_frame_count == 1);
    noCarrier(opts, state);
    rc |= expect_true("listened for -t: and steps", g_rtl_tune_calls == 1);
    return rc;
}

/* YC_PROOF_ENDS_HOLD, YC_PROOF_SAME_FRAME: checked content resolves the open verdict, as the quiet check's own note
   does (dsd_engine_scan_quiet_note_evidence()): no hold is left, so once the content and the anchor are -t old the
   frames yield at the first boundary and noCarrier() steps, with no wait for the deadline the verdict asked for. */
static int
yc_check_proof_ends_hold(dsd_opts* opts, dsd_state* state, int which) {
    const char* what =
        which == YC_PROOF_ENDS_HOLD ? "proof after an open verdict" : "proof in the open verdict's frame";
    char label[160];
    DSD_SNPRINTF(label, sizeof label, "%s: no hold left (until %.3f, now %.3f)", what, state->scan_y_partial_until_m,
                 dsd_decode_now_mono_s());
    int rc = expect_true(label, state->scan_y_partial_until_m < 0.0 && g_rtl_tune_calls == 0);
    yc_age(state, 1);
    run_synced_frames(opts, state, 5, -1);
    DSD_SNPRINTF(label, sizeof label, "%s: the content -t old, yields at the first boundary (frames %d)", what,
                 g_frame_count);
    rc |= expect_true(label, g_frame_count == 1);
    noCarrier(opts, state);
    DSD_SNPRINTF(label, sizeof label, "%s: and steps", what);
    rc |= expect_true(label, g_rtl_tune_calls == 1);
    return rc;
}

/* What the case expects once its frames ran: 1 when a yield and a step are owed. */
static int
yc_check(dsd_opts* opts, dsd_state* state, int which) {
    int rc = 0;
    if (which == YC_LISTENING) {
        return yc_check_listening(opts, state);
    }
    if (which == YC_PROOF_ENDS_HOLD || which == YC_PROOF_SAME_FRAME) {
        return yc_check_proof_ends_hold(opts, state, which);
    }
    if (which == YC_PARTIAL || which == YC_UNCHECKED_FRAMES) {
        return yc_check_held_then_steps(opts, state, which);
    }
    if (which == YC_PARTIAL_DEADLINE || which == YC_SYNC_LOST_CONTENT) {
        return yc_check_one_rule(opts, state, which);
    }
    if (which == YC_NOISE || which == YC_UNCHECKED_SET || which == YC_UNLANDED) {
        rc |= expect_true("noise: yields at the first boundary past -t", g_frame_count == 1);
        noCarrier(opts, state);
        rc |= expect_true("noise: noCarrier() steps, with no quiet NOTICE", g_rtl_tune_calls == 1 && g_yq.notices == 0);
    } else if (which == YC_CALL) {
        rc |= expect_true("a call's checked frames: no yield, no step", g_frame_count == 6 && g_rtl_tune_calls == 0);
        yc_age(state, 1);
        run_synced_frames(opts, state, 5, -1);
        rc |= expect_true("the content stopped -t ago: yields", g_frame_count == 1);
        noCarrier(opts, state);
        rc |= expect_true("and steps", g_rtl_tune_calls == 1);
    } else if (which == YC_ONCE) {
        rc |= expect_true("once: the first yield", g_frame_count == 1);
        run_synced_frames(opts, state, 5, -1); /* no noCarrier() between: as if it had kept the row */
        rc |= expect_true("once: no second yield for the same anchor", g_frame_count == 6 && g_rtl_tune_calls == 0);
    } else if (which == YC_STALE_NOTES) {
        rc |= expect_true("stale notes: no hold left after the frames", state->scan_y_partial_until_m < 0.0);
        rc |= expect_true("stale notes: yields at the first boundary past -t", g_frame_count == 1);
        noCarrier(opts, state);
        rc |= expect_true("stale notes: noCarrier() steps", g_rtl_tune_calls == 1);
    } else if (which == YC_QUIET_FIRST) {
        rc |= expect_true("quiet first: yields at the first boundary", g_frame_count == 1);
        noCarrier(opts, state);
        rc |= expect_true("quiet first: steps on its quiet result", g_rtl_tune_calls == 1 && g_yq.notices == 1);
    } else {
        rc |= expect_true("a stay keeps the row: no yield", g_frame_count == 6 && g_rtl_tune_calls == 0);
    }
    return rc;
}

/* Noted on the row left, and not read at a frame boundary before the step: a PROVEN note, an X2-TDMA frame
   (processFrame()'s unchecked note), and a verdict still open whose hold the row left turned into an end already, the
   end reached as the step comes (a hold still running keeps the row it was noted on, noCarrier() included). */
static void
yc_stage_stale_notes(dsd_state* state) {
    state->scan_y_content_seq++;
    state->scan_y_unchecked_seq++;
    state->scan_y_partial_seq++;
    state->scan_y_partial_hold_ms = 900U;
    state->scan_y_partial_until_m = dsd_decode_now_mono_s();
}

/* The row's frames for the case: checked, unchecked, open verdicts, or rejected syncs. */
static void
yc_run_frames(dsd_opts* opts, dsd_state* state, int which) {
    if (which == YC_CALL) {
        run_synced_frames_noting(opts, state, 5, -1, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
    } else if (which == YC_UNCHECKED_FRAMES) {
        g_frame_unchecked = 1;
        run_synced_frames(opts, state, 5, -1);
        g_frame_unchecked = 0;
    } else if (which == YC_SYNC_LOST_CONTENT) {
        /* no frame: the sync is lost */
    } else if (which == YC_PARTIAL || which == YC_PARTIAL_DEADLINE) {
        /* A hold longer than any gate's: the rule caps it at SCAN_QUIET_PENDING_MAX_MS. */
        run_synced_frames_noting(opts, state, 5, -1, DSD_CONTENT_EVIDENCE_PARTIAL, 5000U);
    } else if (which == YC_PROOF_ENDS_HOLD) {
        /* A late-entry D-STAR superframe's open verdict (840 ms), then the frame that resolves it. */
        run_synced_frames_noting(opts, state, 2, -1, DSD_CONTENT_EVIDENCE_PARTIAL, 840U);
        run_synced_frames_noting(opts, state, 0, -1, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
    } else if (which == YC_PROOF_SAME_FRAME) {
        /* The frame's open verdict, noted beside its passing checks before the boundary reads either. */
        state->scan_y_partial_seq++;
        state->scan_y_partial_hold_ms = 840U;
        run_synced_frames_noting(opts, state, 0, -1, DSD_CONTENT_EVIDENCE_PROVEN, 0U);
    } else {
        run_synced_frames(opts, state, 5, -1);
    }
}

static int
yc_case(int which, int on) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    /* With the setting on, a busy channel (DONE) leaves the step to the hangtime rule, except where the quiet yield is
       the point. */
    yq_start(which == YC_QUIET_FIRST);
    if (which == YC_STALE_NOTES) {
        yc_stage_stale_notes(state);
    }
    /* Frequencies unique to each case: engine.c caches its last tune in file statics. */
    const long int base_hz = 1401012500L + (long int)which * 10000000L + (on ? 200000000L : 0L);
    int rc = expect_true("the first step lands row 0",
                         yq_list(opts, state, which == YC_SINGLE_ROW ? 1 : 3, 0, on, base_hz) == 0);
    if (which == YC_STALE_NOTES) {
        /* Before any frame boundary of the new row could read them. */
        rc |= expect_true("stale notes: forgotten as the row lands",
                          state->scan_y_content_seen == state->scan_y_content_seq
                              && state->scan_y_unchecked_seen == state->scan_y_unchecked_seq
                              && state->scan_y_partial_seen == state->scan_y_partial_seq
                              && state->scan_y_partial_hold_ms == 0U && state->scan_y_partial_until_m < 0.0);
    }
    if (on && which != YC_QUIET_FIRST) {
        (void)dsd_engine_scan_quiet_service(opts, state); /* the busy answer: DONE */
    }
    yc_setup(opts, state, which, base_hz);
    yc_run_frames(opts, state, which);
    rc |= yc_check(opts, state, which);
    yc_clear(opts, state, which);
    yq_finish(opts, state);
    if (rc) {
        DSD_FPRINTF(stderr, "FAIL #834: -Y frames with no checked content, case %d, skip-silent %d\n", which, on);
    }
    return rc;
}

static int
test_y_frames_with_no_checked_content_leave(void) {
    int rc = 0;
    for (int which = YC_NOISE; which <= YC_PROOF_SAME_FRAME; which++) {
        if (which != YC_QUIET_FIRST) {
            rc |= yc_case(which, 0);
        }
        rc |= yc_case(which, 1);
    }
    return rc;
}

/* Issue #890: TETRA bursts on an untyped -Y row, decoded for real, with -fT in the decoder set and skip-silent on or
   off. A TETRA frame is no longer one the -Y step credits unchecked: a row holds on what its bursts' CRCs checked.
   Checked TMO content (a BSCH and SYSINFO) keeps the row past -t while it comes, and lets it go -t after it stops; a
   failed burst, a DSB only the soft decision decoded and a DSB carrying DM-RESERVED give no fresh hangtime, so the row
   leaves at the first frame boundary once its -t has run out. */
static int
yt_case(int burst, int on) {
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    yq_start(0);
    const long int base_hz = 1871012500L + (long int)burst * 10000000L + (on ? 100000000L : 0L);
    int rc = expect_true("TETRA -Y: the first step lands row 0", yq_list(opts, state, 3, 0, on, base_hz) == 0);
    opts->frame_tetra = 1;
    if (on) {
        (void)dsd_engine_scan_quiet_service(opts, state);
    }
    yc_age(state, 1);
    g_frame_sync_type = DSD_SYNC_TETRA_SB_POS;
    g_frame_tetra = burst;
    run_synced_frames(opts, state, 5, -1);
    char label[200];
    if (burst == YT_TMO) {
        DSD_SNPRINTF(label, sizeof label,
                     "TETRA -Y, skip-silent %d: checked TMO content holds the row (frames %d, "
                     "content %u, unchecked %u, tunes %d)",
                     on, g_frame_count, (unsigned)state->scan_y_content_seq, (unsigned)state->scan_y_unchecked_seq,
                     g_rtl_tune_calls);
        rc |= expect_true(label, g_frame_count == 6 && g_rtl_tune_calls == 0 && state->scan_y_content_seq == 6U
                                     && state->scan_y_unchecked_seq == 0U);
        /* The content stops: the failed bursts after it hold nothing. */
        yc_age(state, 1);
        g_frame_tetra = YT_FAILED;
        run_synced_frames(opts, state, 5, -1);
    }
    DSD_SNPRINTF(label, sizeof label,
                 "TETRA -Y burst %d, skip-silent %d: nothing checked, yields at the first boundary "
                 "past -t (frames %d, content %u, unchecked %u)",
                 burst, on, g_frame_count, (unsigned)state->scan_y_content_seq, (unsigned)state->scan_y_unchecked_seq);
    rc |= expect_true(label, g_frame_count == 1 && state->scan_y_unchecked_seq == 0U
                                 && state->scan_y_content_seq == (burst == YT_TMO ? 6U : 0U));
    noCarrier(opts, state);
    DSD_SNPRINTF(label, sizeof label, "TETRA -Y burst %d, skip-silent %d: and noCarrier() steps", burst, on);
    rc |= expect_true(label, g_rtl_tune_calls == 1);
    g_frame_tetra = YT_NONE;
    g_frame_sync_type = DSD_SYNC_NXDN_POS;
    opts->frame_tetra = 0;
    yq_finish(opts, state);
    return rc;
}

static int
test_y_tetra_holds_only_on_checked_content(void) {
    int rc = 0;
    for (int burst = YT_TMO; burst <= YT_RESERVED; burst++) {
        rc |= yt_case(burst, 0);
        rc |= yt_case(burst, 1);
    }
    return rc;
}

/* Issue #890: a typed simplex -Y row holds on what the scan's policy table admits, as a target of its type does
   (docs/trunk-scan.md): on a typed tetra-dmo row under the default --no-data-calls, frames whose checked content is
   CRC-valid short data (each a PROVEN note and a data report the table refuses) give no fresh hangtime, so the row
   leaves at the first frame boundary past -t and noCarrier() steps; frames whose report is a clear voice call the
   table admits hold it while they come. With @p partial the refused frames note an open verdict instead (an M17
   packet's chunks, whose CRC only its last frame checks): a transmission the table already refused renews no wait, so
   the row leaves the same way; with @p partial 2 the refused call ends after its first frame and the frames after it
   are a later call's open verdicts, which keep the row past -t, as for any row (the refusal was that call's); with
   @p partial 3 the refused frame is a checked (PROVEN) one and another call begins at the next frame, whose open
   verdicts keep the row too (the refusal binds at its own frame's boundary, never to the call after it); with
   @p partial 4 the refused report's frame observes no call while an earlier transmission's call is still active (its
   end missed), and the open verdicts keep the row (a refusal binds only to a call its own frame observed); with
   @p partial 5 the decoder also refreshes that stale call's media at the refused frame, which is no observation, and
   the row is kept the same way. So does
   a voice call the table would admit but the protocol's own receive filter refused (@p receive_refused: M17's CAN
   filter, reported refused rather than not at all): the row leaves the same way. */
static const dsd_trunk_scan_activity_identity* g_y_admit_identity = NULL;

/* The refused transmission's call (issue #890: a refusal is that transmission's alone, bound to its call): with
   g_y_admit_call, the observer opens the refused report's call on slot 0 at the first frame, and with
   g_y_admit_call_ends it ends that call at the second, as a protocol ends a transmission, ages the row's -t and makes
   no more reports, so the frames after it are a later call's, whose open verdicts the -Y rule waits on. */
static dsd_state* g_y_admit_state = NULL;
static int g_y_admit_call = 0;
static int g_y_admit_call_ends = 0;
/* A call an earlier transmission left active (its end missed): the observer opens it at the first frame, a checked one
   with no report; the refused report comes at the second frame, which observes no call of its own, and the row's -t
   runs out there, the frames from it on noting open verdicts. */
static int g_y_admit_stale_call = 0;

static int
y_admit_observer(const dsd_opts* opts, const dsd_state* state) {
    dsd_state* st = g_y_admit_state;
    if (st && g_y_admit_stale_call && g_frame_count == 0) {
        dsd_call_observation stale = dsd_call_observation_data(DSD_SYNC_TETRA_SB_POS, 0U, 99U, 299U);
        stale.observed_m = dsd_decode_now_mono_s();
        (void)dsd_call_state_observe(st, &stale, DSD_CALL_BOUNDARY_BEGIN);
        return 0;
    }
    if (st && g_y_admit_stale_call && g_frame_count == 1) {
        yc_age(st, 1);
        g_frame_evidence = DSD_CONTENT_EVIDENCE_PARTIAL;
        g_frame_evidence_hold_ms = 80U;
    }
    if (st && g_y_admit_stale_call == 2 && g_frame_count >= 1) {
        /* The decoder still refreshes the old call's media (M17's retained CAN: m17_mark_stream_media()), which is no
           observation of the reported transmission. */
        (void)dsd_call_state_update_media(st, 0U, 1, dsd_decode_now_mono_s());
    }
    if (st && g_y_admit_call && g_frame_count == 0) {
        dsd_call_observation call = dsd_call_observation_data(DSD_SYNC_TETRA_SB_POS, 0U, 100U, 300U);
        call.observed_m = dsd_decode_now_mono_s();
        (void)dsd_call_state_observe(st, &call, DSD_CALL_BOUNDARY_BEGIN);
    }
    if (st && g_y_admit_call_ends && g_frame_count == 1) {
        (void)dsd_call_state_end(st, 0U, dsd_decode_now_mono_s());
        yc_age(st, 1);
        g_y_admit_identity = NULL;
        if (g_y_admit_call_ends == 2) {
            /* Another transmission right after: its own call, whose frames only open verdicts. */
            dsd_call_observation next = dsd_call_observation_data(DSD_SYNC_TETRA_SB_POS, 0U, 101U, 301U);
            next.observed_m = dsd_decode_now_mono_s();
            (void)dsd_call_state_observe(st, &next, DSD_CALL_BOUNDARY_BEGIN);
            g_frame_evidence = DSD_CONTENT_EVIDENCE_PARTIAL;
            g_frame_evidence_hold_ms = 80U;
        }
    }
    if (g_y_admit_identity) {
        dsd_trunk_scan_hook_digital_conventional_activity(opts, state, DSD_SYNC_TETRA_SB_POS, -1, g_y_admit_identity);
    }
    return 0;
}

static int
y_admit_case(int voice, int partial, int receive_refused) {
    const char* what = receive_refused ? "typed -Y TETRA row, a voice call its receive filter refused, open verdicts"
                       : voice         ? "typed -Y TETRA row, an admitted voice call"
                       : partial == 5  ? "typed -Y TETRA row, a refused report beside a stale call's media refresh"
                       : partial == 4  ? "typed -Y TETRA row, a refused report with no call of its own"
                       : partial == 3  ? "typed -Y TETRA row, a new call after a refused checked frame"
                       : partial == 2  ? "typed -Y TETRA row, a later call after refused data"
                       : partial       ? "typed -Y TETRA row, refused data with open verdicts"
                                       : "typed -Y TETRA row, refused short data";
    dsd_opts* opts = NULL;
    dsd_state* state = NULL;
    if (init_test_runtime(&opts, &state) != 0) {
        return 1;
    }
    int rc = y_tetra_start(opts, state, what);
    y_tetra_published(4, 0);
    /* The open verdicts' holds (80 ms after each frame) and the -t the cases age run on the decode clock: frozen from
       here, a host pause between the frames cannot end a hold before the next frame renews it. Frozen at the wall time
       the fixture's landing stamped its hangtime anchor with (time(NULL)), so that anchor reads as it did; the stamps
       of the monotonic clock before it read as long past, as the cases' own aging makes them. */
    dsd_decode_clock_use_test((uint64_t)dsd_realtime_time() * 1000000000ULL);
    dsd_trunk_scan_row_activity_hook_set(dsd_engine_scan_y_typed_activity);
    static dsd_trunk_scan_activity_identity id; /* the observer reads it through g_y_admit_identity */
    DSD_MEMSET(&id, 0, sizeof id);
    id.known = DSD_SCAN_ACTIVITY_KNOWN_SOURCE | DSD_SCAN_ACTIVITY_KNOWN_TARGET | DSD_SCAN_ACTIVITY_KNOWN_DATA
               | DSD_SCAN_ACTIVITY_KNOWN_ENCRYPTED | (voice ? DSD_SCAN_ACTIVITY_KNOWN_PARTY : 0U);
    id.source = 100U;
    id.target = voice ? 0x800001U : 300U;
    id.data_call = (uint8_t)(voice ? 0U : 1U);
    id.receive_refused = (uint8_t)(receive_refused ? 1U : 0U);
    g_y_admit_identity = &id;
    g_y_admit_state = state;
    g_y_admit_call = partial != 0 && partial < 4;
    g_y_admit_stale_call = partial == 5 ? 2 : partial == 4;
    g_y_admit_call_ends = partial == 3 ? 2 : partial == 2;
    g_process_frame_observer = y_admit_observer;
    if (partial < 2) {
        yc_age(state, 1);
    }
    g_frame_sync_type = DSD_SYNC_TETRA_SB_POS;
    const int tunes = g_rtl_tune_calls;
    const int noted_partial = partial == 1 || partial == 2;
    run_synced_frames_noting(opts, state, 5, -1,
                             noted_partial ? DSD_CONTENT_EVIDENCE_PARTIAL : DSD_CONTENT_EVIDENCE_PROVEN,
                             noted_partial ? 80U : 0U);
    char label[200];
    DSD_SNPRINTF(label, sizeof label, "%s: frames %d (content %u, open %u), tunes %d", what, g_frame_count,
                 (unsigned)state->scan_y_content_seq, (unsigned)state->scan_y_partial_seq, g_rtl_tune_calls - tunes);
    if ((voice && !receive_refused) || partial >= 2) {
        rc |= expect_true(label, g_frame_count == 6 && g_rtl_tune_calls == tunes && state->scan_row_index == 1);
    } else {
        rc |= expect_true(label, g_frame_count == 1
                                     && (partial ? state->scan_y_partial_seq > 0U : state->scan_y_content_seq > 0U));
        noCarrier(opts, state);
        DSD_SNPRINTF(label, sizeof label, "%s: and noCarrier() steps off the row (row %d)", what,
                     state->scan_row_index);
        rc |= expect_true(label, g_rtl_tune_calls == tunes + 1 && state->scan_row_index == 2);
    }
    g_process_frame_observer = NULL;
    g_y_admit_identity = NULL;
    g_y_admit_state = NULL;
    g_y_admit_call = 0;
    g_y_admit_call_ends = 0;
    g_y_admit_stale_call = 0;
    dsd_trunk_scan_row_activity_hook_set(NULL);
    g_frame_sync_type = DSD_SYNC_NXDN_POS;
    y_tetra_finish(opts, state);
    dsd_decode_clock_use_system();
    return rc;
}

static int
test_y_typed_row_holds_on_admitted_activity(void) {
    return y_admit_case(0, 0, 0) | y_admit_case(1, 0, 0) | y_admit_case(0, 1, 0) | y_admit_case(0, 2, 0)
           | y_admit_case(0, 3, 0) | y_admit_case(0, 4, 0) | y_admit_case(0, 5, 0) | y_admit_case(1, 1, 1);
}

/* Issue #890: a TETRA synchronisation burst whose BSCH passed, dispatched through the real processFrame(), with a carrier
   boundary (a replay retune) or an input interruption inside its block 2 read. The decoder drops it (TETRA_BURST_CUT
   pins what it leaves), and the frame settles as any frame cut so (process_frame_settle_verdict()): UNPRODUCTIVE across
   the boundary, WITHHELD for the interruption, never PROFILE_PROVEN, with no proof and no checked content noted. Uncut,
   the same burst is PROFILE_PROVEN and checked TMO content. */
static int
test_tetra_cut_burst_settles_unproven(void) {
    int rc = 0;
    for (int cut = 0; cut <= 2; cut++) {
        dsd_opts* opts = NULL;
        dsd_state* state = NULL;
        if (init_test_runtime(&opts, &state) != 0) {
            return 1;
        }
        opts->frame_tetra = 1;
        g_frame_tetra = YT_TMO;
        g_yt_cut_at = cut == 0 ? -1 : 15 + 40;
        g_yt_cut_interrupt = cut == 2;
        yt_process_burst(opts, state);
        g_yt_cut_at = -1;
        g_yt_cut_interrupt = 0;
        g_frame_tetra = YT_NONE;
        const int want = cut == 0   ? DSD_FRAME_VERDICT_PROFILE_PROVEN
                         : cut == 1 ? DSD_FRAME_VERDICT_UNPRODUCTIVE
                                    : DSD_FRAME_VERDICT_WITHHELD;
        const int proven = cut == 0;
        char label[200];
        DSD_SNPRINTF(label, sizeof label,
                     "TETRA burst cut %d settles: verdict %d (want %d), proof %d, content %u, unchecked %u", cut,
                     state->sps_hunt_last_frame_verdict, want, (int)tetra_burst_proof(state),
                     (unsigned)state->scan_y_content_seq, (unsigned)state->scan_y_unchecked_seq);
        rc |= expect_true(
            label, state->sps_hunt_last_frame_verdict == want
                       && tetra_burst_proof(state) == (proven ? DSD_TETRA_BURST_PROOF_TMO : DSD_TETRA_BURST_PROOF_NONE)
                       && state->scan_y_content_seq == (proven ? 1U : 0U) && state->scan_y_unchecked_seq == 0U);
        free_test_runtime(opts, state);
    }
    return rc;
}

int
test_scan_quiet_decisions(void) {
    int rc = 0;
    for (int typed = 0; typed <= 1; typed++) {
        rc |= test_y_quiet_skips_a_landed_row(typed, 1);
        rc |= test_y_quiet_skips_a_landed_row(typed, 0);
        rc |= test_y_quiet_event_skips_a_landed_row(typed);
        if (typed) {
            rc |= test_y_quiet_reading_floor();
            rc |= test_y_quiet_length_apply_with_a_request_out();
        }
    }
    for (int which = YQ_BUSY; which <= YQ_STEP_IN_FLIGHT; which++) {
        rc |= yq_keep_case(which);
    }
    for (int which = YQ_LAND_TYPED_LATE; which <= YQ_LAND_RESUME; which++) {
        rc |= yq_landing_case(which);
    }
    rc |= test_y_quiet_timing_says_why();
    for (int which = YQ_CAUSE_INPUT; which < YQ_CAUSE_COUNT; which++) {
        rc |= yq_cause_case(which);
    }
    rc |= yq_soapy_receiver_case(DSD_SIGNAL_RECEIVER_SOAPY_AIRSPY, SCAN_QUIET_WARN_SOAPY_AIRSPY);
    rc |= yq_soapy_receiver_case(DSD_SIGNAL_RECEIVER_SOAPY_UNKNOWN, SCAN_QUIET_WARN_SOAPY_UNKNOWN);
    for (int which = 0; which < 3; which++) {
        rc |= yq_native_airspy_case(which);
    }
    rc |= test_y_quiet_input_shows_until_a_call();
    rc |= test_y_quiet_analog_call_explains_the_stay();
    rc |= test_y_quiet_refused_row_restarts_after_an_edit();
    rc |= test_y_quiet_refusal_keeps_the_refused_capture_generation();
    rc |= test_y_quiet_refused_row_republished_on_a_new_generation();
    rc |= test_y_quiet_no_check_outlasts_an_unqualified_carrier(0);
    rc |= test_y_quiet_no_check_outlasts_an_unqualified_carrier(1);
    rc |= test_y_quiet_no_check_outlasts_checked_control_traffic();
    rc |= test_y_hangtime_publishes_the_deadline_the_step_keeps();
    rc |= test_y_zero_hangtime_keeps_a_proven_call();
    rc |= test_y_one_hangtime_deadline();
    rc |= test_y_stay_starts_without_the_last_stays_frames();
    rc |= test_y_continuing_call_explains_a_new_stay();
    rc |= test_y_quiet_warn_widths_are_the_admitted_ones();
    rc |= test_trunk_quiet_noise_syncs_still_skip(1);
    rc |= test_trunk_quiet_noise_syncs_still_skip(0);
    rc |= test_trunk_quiet_suspended_target_republished();
    rc |= test_y_quiet_suspended_row_republished(0);
    rc |= test_y_quiet_suspended_row_republished(1);
    rc |= test_y_quiet_released_hold_republished();
    rc |= test_y_frames_with_no_checked_content_leave();
    rc |= test_y_tetra_holds_only_on_checked_content();
    rc |= test_y_typed_row_holds_on_admitted_activity();
    rc |= test_tetra_cut_burst_settles_unproven();
    rc |= test_y_quiet_open_analog_carrier_stays();
    rc |= test_y_quiet_typed_row_judges_the_monitor(12500);
    rc |= test_y_quiet_typed_row_judges_the_monitor(0);
    rc |= test_y_quiet_validated_nfm_width(10000, 1);
    rc |= test_y_quiet_validated_nfm_width(12000, 1);
    rc |= test_y_quiet_validated_nfm_width(15000, 1);
    rc |= test_y_quiet_validated_nfm_width(13500, 0);
    rc |= test_y_quiet_sync_while_suspended_ends_the_check(1);
    rc |= test_y_quiet_sync_while_suspended_ends_the_check(0);
    rc |= test_y_quiet_restart_late_in_the_visit_measures();
    rc |= test_y_quiet_turned_on_mid_visit_keeps_the_row();
    rc |= test_y_quiet_turned_on_after_the_walk_tune();
    rc |= test_y_quiet_noise_syncs_still_step(0);
    rc |= test_y_quiet_noise_syncs_still_step(1);
    rc |= test_y_quiet_counts_from_the_landing(1);
    rc |= test_y_quiet_counts_from_the_landing(0);
    rc |= test_y_quiet_counts_from_the_walk_tune(1);
    rc |= test_y_quiet_counts_from_the_walk_tune(0);
    rc |= test_live_y_skips_a_quiet_row(1);
    rc |= test_live_y_skips_a_quiet_row(0);
    rc |= test_live_trunk_scan_skips_a_quiet_target(1);
    rc |= test_live_trunk_scan_skips_a_quiet_target(0);
    rc |= test_live_quiet_early_hand_back();
    rc |= test_live_p25_beat_in_a_read();
    rc |= test_live_p25_beat_pending_return_lands_before_the_next_hunt();
    rc |= test_live_p25_beat_in_a_frame_pending_return_lands_before_the_next_hunt();
    rc |= test_live_p25_replaced_pending_return_lands_before_the_next_hunt();
    rc |= test_live_p25_beat_on_a_stalled_sound_card();
    rc |= test_live_p25_word_at_once_after_a_return_in_a_read();
    return rc;
}
#endif
