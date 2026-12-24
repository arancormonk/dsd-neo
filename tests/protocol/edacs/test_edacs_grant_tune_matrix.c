// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// or invalid-value negative vectors to exercise guarded behavior.
// NOLINTBEGIN(bugprone-implicit-widening-of-multiplication-result)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * EDACS/ProVoice grant tune matrix.
 *
 * Drives the private canonical valid-frame dispatcher with already-decoded
 * 28-bit message words. Grant cases are
 * intentionally digital so the shared tune path is exercised without entering
 * the analog audio loop, except the analog-call cases (issue #625), which play
 * an analog call on a fake RTL stream and check when its squelch ends it.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/tg_hold.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/rate_converter.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/protocol/edacs/edacs.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#ifdef USE_RADIO
#include <dsd-neo/dsp/squelch_floor.h>
#include <dsd-neo/runtime/rtl_stream_io_hooks.h>
#include <stdlib.h>
#endif
#include <math.h>
#include <sndfile.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "../../test_support/radio_policy_test.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "edacs_internal.h"
#include "speech_synth.h"
#include "test_support.h"

typedef struct {
    const char* name;
    unsigned long long int msg_1;
    unsigned long long int msg_2;
    long freq_hz;
    int ea_mode;
    int lcn;
    int expected_flags;
    int expected_lasttg;
    int expected_lastsrc;
} edacs_grant_case;

typedef enum {
    EDACS_GUARD_GROUP_DISABLED = 0,
    EDACS_GUARD_PRIVATE_DISABLED,
    EDACS_GUARD_ALLOWLIST_BLOCK,
    EDACS_GUARD_MISSING_FREQUENCY,
    EDACS_GUARD_MISSING_CC_LCN,
    EDACS_GUARD_TRUNK_DISABLED,
} edacs_no_tune_guard;

static dsd_opts g_opts;
static dsd_state g_state;
static dsd_trunk_tune_result g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
static dsd_trunk_tune_result g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
static int g_vc_tune_count = 0;
static int g_cc_tune_count = 0;
static int g_skip_dibit_count = 0;
static long g_last_vc_freq = 0;
static long g_last_cc_freq = 0;
static uint64_t g_last_cc_request = 0U;
static long g_rigctl_current_freq = 0;
static int g_rigctl_freq_queries = 0;
static int g_tcp_read_count = 0;
static int g_tcp_close_count = 0;
static int g_tcp_fail_at = -1;
static int g_udp_read_count = 0;
static int g_udp_fail_every = 0;
static int g_udp_blast_count = 0;
/* The highest analog gain readout (aout_gainA) any played block left. */
static float g_udp_blast_max_gain_db = -1000.0f;
static size_t g_udp_blast_bytes[3];
static short g_udp_blast_first[3];

/* Issue #633: what the fake TCP input carries, and the events it fires at given samples. */
/* EDACS_TCP_CLIP: a 700 Hz square at full scale, every sample on a rail; EDACS_TCP_QUIET: the 700 Hz tone at 10 peak,
   about -73 dBFS RMS; EDACS_TCP_NEAR_RAILS: the square at 32000 peak, -0.2 dBFS, which never reaches a rail. */
enum {
    EDACS_TCP_RAMP = 0,
    EDACS_TCP_DOTTING = 1,
    EDACS_TCP_TONE = 2,
    EDACS_TCP_SPEECH = 3,
    EDACS_TCP_CLIP = 4,
    EDACS_TCP_QUIET = 5,
    EDACS_TCP_NEAR_RAILS = 6
};

/* With EDACS_TCP_SPEECH: running speech (speech_synth.h) at 48 kHz, as many samples as it holds, silence after. */
enum { EDACS_SPEECH_SAMPLES = 60 * 2880 };

static float g_tcp_speech[EDACS_SPEECH_SAMPLES];

static int g_tcp_signal = EDACS_TCP_RAMP;
static int g_tcp_signal_rate_hz = 48000;
/* With EDACS_TCP_TONE: dotting below g_tcp_dotting_until and from g_tcp_dotting_from, silence from g_tcp_silence_from. */
static int g_tcp_dotting_until = 0;
static int g_tcp_dotting_from = -1;
static int g_tcp_silence_from = -1;
/* A stop (shutdown asked for) at this TCP read, during an analog call; -1 for none. */
static int g_tcp_stop_at = -1;
static int g_tcp_retune_at = -1;
static int g_tcp_publish_at = -1;
static dsd_trunk_tune_result g_tcp_publish_result = DSD_TRUNK_TUNE_RESULT_OK;
static uint64_t g_last_vc_request = 0U;
static int g_retune_after_blast = -1;
/* Every sample the UDP analog socket was handed, up to 12 blocks. */
static short g_udp_blast_samples[12][960];
static Event_History_I g_eot_history[2];
static max_align_t g_wav_sentinel;
static int g_close_wav_count = 0;
/* The state and slot the last close_and_publish_call_wav() named: the closer that journals it pending (issue #708). */
static const dsd_state* g_close_wav_state = NULL;
static int g_close_wav_slot = -1;
/* Closes through the event layer's rotation (close_and_rename_wav_file_ex()). */
static int g_close_wav_ex_count = 0;
static int g_open_wav_count = 0;
/* Set: every per-call open fails, as on a full disk (issue #708). */
static int g_open_wav_fail = 0;
#ifdef USE_RADIO
static int g_rtl_read_count = 0;
/* When above 0, every fake RTL read returns this sample instead of the counting ramp. */
static float g_rtl_read_value = 0.0f;
static int g_rtl_return_pwr_count = 0;
static int g_rtl_fail_at = -1;
#endif

// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __wrap_skipDibit(dsd_opts* opts, dsd_state* state, int count);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __wrap_watchdog_event_history(dsd_opts* opts, dsd_state* state, uint8_t slot);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __wrap_watchdog_event_current(const dsd_opts* opts, dsd_state* state, uint8_t slot);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
SNDFILE* __wrap_close_and_publish_call_wav(SNDFILE* wav_file, const dsd_opts* opts, dsd_state* state, uint8_t slot,
                                           const char* wav_out_filename, const char* dir, time_t opened);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
SNDFILE* __wrap_close_and_rename_wav_file_ex(SNDFILE* wav_file, const dsd_opts* opts, const char* wav_out_filename,
                                             const char* dir, const Event_History_I* event_struct, time_t opened,
                                             int export_call, const dsd_wav_owner* owner);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
SNDFILE* __wrap_open_wav_file(char* dir, char* temp_filename, size_t temp_filename_size, uint16_t sample_rate,
                              uint8_t ext);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __real_dsd_audio_write(dsd_audio_stream* stream, const int16_t* buffer, size_t frames);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_dsd_audio_write(dsd_audio_stream* stream, const int16_t* buffer, size_t frames);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __real_dsd_audio_output_health_get(dsd_audio_stream* stream, dsd_audio_output_health* out);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_dsd_audio_output_health_get(dsd_audio_stream* stream, dsd_audio_output_health* out);

// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __real_dsd_analog_audio_process_runs_f(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain,
                                           float* buf, size_t n, dsd_analog_audio_source source, int rate_hz,
                                           unsigned int flags, const uint8_t* learn);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_dsd_analog_audio_process_runs_f(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain,
                                           float* buf, size_t n, dsd_analog_audio_source source, int rate_hz,
                                           unsigned int flags, const uint8_t* learn);

// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __real_dsd_audio_group_gate_mono(const dsd_opts* opts, const dsd_state* state, unsigned long tg, int enc_in,
                                     int* enc_out);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_dsd_audio_group_gate_mono(const dsd_opts* opts, const dsd_state* state, unsigned long tg, int enc_in,
                                     int* enc_out);

/* Issue #518 B10: while set, the talkgroup gate mutes every call, whatever the record gate (which this leaves alone)
   says: the two are separate verdicts (edacs_analog_call_muted(), edacs_write_analog_wav()). */
static int g_force_tg_mute = 0;

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_audio_group_gate_mono(const dsd_opts* opts, const dsd_state* state, unsigned long tg, int enc_in,
                                 int* enc_out) {
    const int rc = __real_dsd_audio_group_gate_mono(opts, state, tg, enc_in, enc_out);
    if (g_force_tg_mute && enc_out != NULL) {
        *enc_out = 1;
    }
    return rc;
}

/* Issue #518 D5: the analog chain's triplets while g_process_watch is set, in order: whether each started the chain
   over, and whether it held any sound. */
enum { EDACS_PROCESS_LOG_CAP = 64 };

static int g_process_watch = 0;
static int g_process_count = 0;
#ifdef USE_RADIO
/* The rate converter clears at the first RTL stream gap while g_process_watch is set, and how many left it clean. */
static int g_gap_converter_clears = 0;
static int g_gap_converter_clean = 0;
#endif

// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __real_dsd_rate_converter_clear(dsd_rate_converter* converter);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
void __wrap_dsd_rate_converter_clear(dsd_rate_converter* converter);

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_rate_converter_clear(dsd_rate_converter* converter) {
    __real_dsd_rate_converter_clear(converter);
#ifdef USE_RADIO
    if (g_process_watch && g_state.rtl_stream_gap_seq == 1U && converter->mode == DSD_RATE_CONVERTER_CONVERTING) {
        g_gap_converter_clears++;
        int clean = converter->carry_len == 0 && converter->carry_pos == 0 && converter->carry_tag == 0U
                    && converter->rs.phase == 0 && converter->rs.hist_head == 0;
        for (int i = 0; i < converter->rs.taps_per_phase * 2; i++) {
            clean &= fabsf(converter->rs.hist[i]) < 1.0e-9f;
        }
        g_gap_converter_clean += clean;
    }
#endif
}

/* The audio input level measurements taken while g_level_watch is set, and the input samples each one covered. */
static int g_level_watch = 0;
static long g_level_measures = 0;
static uint64_t g_level_samples = 0U;

// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __real_dsd_input_level_metrics_from_pcm16_moments(const dsd_input_level_pcm16_moments* moments,
                                                      dsd_input_level_source source, dsd_input_level_snapshot* out);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_dsd_input_level_metrics_from_pcm16_moments(const dsd_input_level_pcm16_moments* moments,
                                                      dsd_input_level_source source, dsd_input_level_snapshot* out);

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_input_level_metrics_from_pcm16_moments(const dsd_input_level_pcm16_moments* moments,
                                                  dsd_input_level_source source, dsd_input_level_snapshot* out) {
    if (g_level_watch) {
        g_level_measures++;
        g_level_samples += moments != NULL ? moments->count : 0U;
    }
    return __real_dsd_input_level_metrics_from_pcm16_moments(moments, source, out);
}

/* A Pulse input while g_pulse_fake is set: a 700 Hz tone at 1000 peak (-30 dBFS RMS) at g_pulse_rate_hz, whose reads
   from g_pulse_fail_from up to g_pulse_fail_to fail as a backend error or disconnect does (-1, nothing written), and
   which asks for shutdown from read g_pulse_stop_at, so the call ends after that triplet. */
static int g_pulse_fake = 0;
static long g_pulse_reads = 0;
static long g_pulse_fail_from = -1;
static long g_pulse_fail_to = -1;
static long g_pulse_stop_at = -1;
static int g_pulse_rate_hz = 48000;

// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __real_dsd_audio_read(dsd_audio_stream* stream, int16_t* buffer, size_t frames);
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
int __wrap_dsd_audio_read(dsd_audio_stream* stream, int16_t* buffer, size_t frames);

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_audio_read(dsd_audio_stream* stream, int16_t* buffer, size_t frames) {
    if (!g_pulse_fake) {
        return __real_dsd_audio_read(stream, buffer, frames);
    }
    int got = 0;
    for (size_t k = 0U; k < frames; k++) {
        const long index = g_pulse_reads++;
        if (g_pulse_stop_at >= 0 && index >= g_pulse_stop_at) {
            dsd_exitflag_store(1);
        }
        if (index >= g_pulse_fail_from && index < g_pulse_fail_to) {
            return -1;
        }
        buffer[k] = (int16_t)lround(
            1000.0 * sin(2.0 * 3.14159265358979323846 * 700.0 * (double)index / (double)g_pulse_rate_hz));
        got++;
    }
    return got;
}

static unsigned char g_process_reset[EDACS_PROCESS_LOG_CAP];
static unsigned char g_process_loud[EDACS_PROCESS_LOG_CAP];
#ifdef USE_RADIO
/* Issue #518 B10: the source the chain last ran (-1: none since it was cleared). */
static int g_process_last_source = -1;
#endif

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_analog_audio_process_runs_f(const dsd_opts* opts, dsd_state* state, dsd_analog_audio_chain chain, float* buf,
                                       size_t n, dsd_analog_audio_source source, int rate_hz, unsigned int flags,
                                       const uint8_t* learn) {
#ifdef USE_RADIO
    g_process_last_source = (int)source;
#endif
    if (g_process_watch && g_process_count < EDACS_PROCESS_LOG_CAP) {
        int loud = 0;
        for (size_t i = 0; i < n && buf != NULL; i++) {
            loud |= fabsf(buf[i]) > 0.0f;
        }
        g_process_reset[g_process_count] = (flags & DSD_ANALOG_AUDIO_RESET) != 0U;
        g_process_loud[g_process_count] = (unsigned char)loud;
        g_process_count++;
    }
    return __real_dsd_analog_audio_process_runs_f(opts, state, chain, buf, n, source, rate_hz, flags, learn);
}

/* Issue #574: the blocks written to the local output while g_audio_write_capture is set. */
static int g_audio_write_capture = 0;
static int g_audio_write_count = 0;

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_skipDibit(dsd_opts* opts, dsd_state* state, int count) {
    (void)opts;
    (void)state;
    g_skip_dibit_count += count;
}

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_watchdog_event_history(dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

void
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_watchdog_event_current(const dsd_opts* opts, dsd_state* state, uint8_t slot) {
    (void)opts;
    (void)state;
    (void)slot;
}

SNDFILE*
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_close_and_publish_call_wav(SNDFILE* wav_file, const dsd_opts* opts, dsd_state* state, uint8_t slot,
                                  const char* wav_out_filename, const char* dir, time_t opened) {
    (void)wav_file;
    (void)opts;
    (void)wav_out_filename;
    (void)dir;
    (void)opened;
    g_close_wav_state = state;
    g_close_wav_slot = slot;
    g_close_wav_count++;
    return NULL;
}

SNDFILE*
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_close_and_rename_wav_file_ex(SNDFILE* wav_file, const dsd_opts* opts, const char* wav_out_filename,
                                    const char* dir, const Event_History_I* event_struct, time_t opened,
                                    int export_call, const dsd_wav_owner* owner) {
    (void)wav_file;
    (void)opts;
    (void)wav_out_filename;
    (void)dir;
    (void)event_struct;
    (void)opened;
    (void)export_call;
    (void)owner;
    /* The event layer's rotation: counted as a close, without touching the pending closer's capture. */
    g_close_wav_count++;
    g_close_wav_ex_count++;
    return NULL;
}

SNDFILE*
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_open_wav_file(char* dir, char* temp_filename, size_t temp_filename_size, uint16_t sample_rate, uint8_t ext) {
    (void)dir;
    (void)temp_filename;
    (void)temp_filename_size;
    (void)sample_rate;
    (void)ext;
    g_open_wav_count++;
    return g_open_wav_fail ? NULL : (SNDFILE*)&g_wav_sentinel;
}

int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_audio_write(dsd_audio_stream* stream, const int16_t* buffer, size_t frames) {
    if (!g_audio_write_capture) {
        return __real_dsd_audio_write(stream, buffer, frames);
    }
    g_audio_write_count++;
    return (int)frames;
}

/* The audio sink asks the stream's device health after each write (issue #659); the captured stream is a sentinel. */
int
// NOLINTNEXTLINE(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp, misc-use-internal-linkage)
__wrap_dsd_audio_output_health_get(dsd_audio_stream* stream, dsd_audio_output_health* out) {
    if (!g_audio_write_capture) {
        return __real_dsd_audio_output_health_get(stream, out);
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    return 0;
}

static dsd_trunk_tune_result
edacs_hook_tune_to_freq(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    g_last_vc_request = request_id;
    (void)ted_sps;
    g_vc_tune_count++;
    g_last_vc_freq = freq;
    if (dsd_trunk_tune_result_is_ok(g_vc_result)) {
        if (opts) {
            opts->trunk_is_tuned = 1;
        }
        if (state) {
            state->p25_vc_freq[0] = freq;
            state->p25_vc_freq[1] = freq;
            state->trunk_vc_freq[0] = freq;
            state->trunk_vc_freq[1] = freq;
        }
    }
    return g_vc_result;
}

static dsd_trunk_tune_result
edacs_hook_tune_to_cc(dsd_opts* opts, dsd_state* state, long int freq, int ted_sps, uint64_t request_id) {
    (void)opts;
    (void)ted_sps;
    g_last_cc_request = request_id;
    g_cc_tune_count++;
    g_last_cc_freq = freq;
    if (dsd_trunk_tune_result_is_ok(g_cc_result) && state) {
        state->trunk_cc_freq = freq;
    }
    return g_cc_result;
}

static long int
edacs_hook_get_current_freq_hz(const dsd_opts* opts) {
    (void)opts;
    g_rigctl_freq_queries++;
    return g_rigctl_current_freq;
}

static void
edacs_install_hooks(void) {
    dsd_trunk_tuning_hooks hooks = {0};
    hooks.tune_to_freq_request = edacs_hook_tune_to_freq;
    hooks.tune_to_cc_request = edacs_hook_tune_to_cc;
    dsd_trunk_tuning_hooks_set(hooks);
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){
        .get_current_freq_hz = edacs_hook_get_current_freq_hz,
    });
}

/* EDACS dotting at 9600 baud, sampled at @p rate_hz: alternating bits, each 1/9600 s long. */
static int16_t
edacs_dotting_sample(int index, int rate_hz) {
    return (int16_t)((((int64_t)index * 9600) / rate_hz) % 2 == 0 ? 8000 : -8000);
}

static int
edacs_fake_tcp_read_sample(tcp_input_ctx* ctx, int16_t* out, unsigned int timeout_ms) {
    (void)ctx;
    (void)timeout_ms;
    const int index = g_tcp_read_count++;
    if (out == NULL || (g_tcp_fail_at >= 0 && index == g_tcp_fail_at)) {
        return 0;
    }
    if (g_tcp_retune_at >= 0 && index == g_tcp_retune_at) {
        dsd_trunk_tuning_generation_advance();
    }
    if (g_tcp_stop_at >= 0 && index == g_tcp_stop_at) {
        dsd_exitflag_store(1);
    }
    if (g_tcp_publish_at >= 0 && index == g_tcp_publish_at) {
        dsd_trunk_tuning_request_publish(g_last_vc_request, g_tcp_publish_result);
    }
    switch (g_tcp_signal) {
        case EDACS_TCP_DOTTING: *out = edacs_dotting_sample(index, g_tcp_signal_rate_hz); break;
        case EDACS_TCP_TONE:
            if (index < g_tcp_dotting_until || (g_tcp_dotting_from >= 0 && index >= g_tcp_dotting_from)) {
                *out = edacs_dotting_sample(index, g_tcp_signal_rate_hz);
            } else if (g_tcp_silence_from >= 0 && index >= g_tcp_silence_from) {
                *out = 0;
            } else {
                *out = (int16_t)lround(
                    8000.0 * sin(2.0 * 3.14159265358979323846 * 700.0 * (double)index / (double)g_tcp_signal_rate_hz));
            }
            break;
        case EDACS_TCP_SPEECH:
            if (g_tcp_dotting_from >= 0 && index >= g_tcp_dotting_from) {
                *out = edacs_dotting_sample(index, g_tcp_signal_rate_hz);
            } else {
                *out = index < EDACS_SPEECH_SAMPLES ? (int16_t)lrintf(g_tcp_speech[index]) : 0;
            }
            break;
        case EDACS_TCP_CLIP: *out = ((index * 700 * 2) / g_tcp_signal_rate_hz) % 2 == 0 ? 32767 : -32768; break;
        case EDACS_TCP_NEAR_RAILS: *out = ((index * 700 * 2) / g_tcp_signal_rate_hz) % 2 == 0 ? 32000 : -32000; break;
        case EDACS_TCP_QUIET:
            *out = (int16_t)lround(
                10.0 * sin(2.0 * 3.14159265358979323846 * 700.0 * (double)index / (double)g_tcp_signal_rate_hz));
            break;
        default: *out = (int16_t)(1000 + index); break;
    }
    return 1;
}

static void
edacs_fake_tcp_close(tcp_input_ctx* ctx) {
    (void)ctx;
    g_tcp_close_count++;
}

static int
edacs_fake_udp_read_sample(dsd_opts* opts, int16_t* out) {
    (void)opts;
    const int index = g_udp_read_count++;
    if (out == NULL || (g_udp_fail_every > 0 && (index % g_udp_fail_every) == 0)) {
        return 0;
    }
    *out = (int16_t)(2000 + index);
    return 1;
}

static void
edacs_install_net_audio_hooks(void) {
    dsd_net_audio_input_hooks hooks = {0};
    hooks.tcp_read_sample_wait = edacs_fake_tcp_read_sample;
    hooks.tcp_close = edacs_fake_tcp_close;
    hooks.udp_read_sample = edacs_fake_udp_read_sample;
    dsd_net_audio_input_hooks_set(&hooks);
}

static void
edacs_fake_blast_analog(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    if (state != NULL && state->aout_gainA > g_udp_blast_max_gain_db) {
        g_udp_blast_max_gain_db = state->aout_gainA;
    }
    if (g_udp_blast_count < 3) {
        g_udp_blast_bytes[g_udp_blast_count] = nsam;
        g_udp_blast_first[g_udp_blast_count] = data != NULL ? ((const short*)data)[0] : 0;
    }
    if (g_udp_blast_count < 12 && data != NULL && nsam == sizeof(g_udp_blast_samples[0])) {
        DSD_MEMCPY(g_udp_blast_samples[g_udp_blast_count], data, nsam);
    }
    g_udp_blast_count++;
    if (g_retune_after_blast >= 0 && g_udp_blast_count == g_retune_after_blast) {
        dsd_trunk_tuning_generation_advance();
    }
}

static void
edacs_install_udp_output_hooks(void) {
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){
        .blast_analog = edacs_fake_blast_analog,
    });
}

#ifdef USE_RADIO
static int
edacs_fake_rtl_read(void* rtl_ctx, float* out, size_t count, int* out_got) {
    (void)rtl_ctx;
    const int index = g_rtl_read_count++;
    if (out_got != NULL) {
        *out_got = 0;
    }
    if (out == NULL || out_got == NULL || count != 1U || (g_rtl_fail_at >= 0 && index == g_rtl_fail_at)) {
        return -1;
    }
    out[0] = g_rtl_read_value > 0.0f ? g_rtl_read_value : 100.0f + (float)index;
    *out_got = 1;
    return 0;
}

static double
edacs_fake_rtl_return_pwr(const void* rtl_ctx) {
    (void)rtl_ctx;
    g_rtl_return_pwr_count++;
    return 77.25;
}

static void
edacs_install_rtl_stream_hooks(void) {
    dsd_rtl_stream_io_hooks_set(&(dsd_rtl_stream_io_hooks){
        .read = edacs_fake_rtl_read,
        .return_pwr = edacs_fake_rtl_return_pwr,
    });
}

static unsigned int g_rtl_output_rate_hz = 0U;
static uint32_t g_rtl_generation = 1U;
/* The read of the output rate (counted from 1) that lands a retune to g_rtl_switch_rate_hz, a new stream generation,
   as the rate is read (issue #633); 0 lands none. */
static int g_rtl_rate_reads = 0;
static int g_rtl_switch_at_rate_read = 0;
static unsigned int g_rtl_switch_rate_hz = 0U;

static unsigned int
edacs_fake_rtl_output_rate_hz(void) {
    const unsigned int rate = g_rtl_output_rate_hz;
    if (++g_rtl_rate_reads == g_rtl_switch_at_rate_read) {
        g_rtl_output_rate_hz = g_rtl_switch_rate_hz;
        g_rtl_generation++;
    }
    return rate;
}

/* The first generation read after this many RTL reads publishes the call tune's completion: it lands right after a
   triplet was collected, as an asynchronous completion can (issue #633). 0 publishes none. */
static int g_rtl_publish_after_reads = 0;

static uint32_t
edacs_fake_rtl_generation(void) {
    if (g_rtl_publish_after_reads > 0 && g_rtl_read_count >= g_rtl_publish_after_reads) {
        g_rtl_publish_after_reads = 0;
        dsd_trunk_tuning_request_publish(g_last_vc_request, DSD_TRUNK_TUNE_RESULT_OK);
    }
    return g_rtl_generation;
}

/* The RTL stream's output rate EDACS reads analog voice at (issue #633), and its generation; 0 removes the hooks. */
static void
edacs_install_rtl_rate_hook(unsigned int rate_hz) {
    g_rtl_output_rate_hz = rate_hz;
    g_rtl_rate_reads = 0;
    g_rtl_switch_at_rate_read = 0;
    g_rtl_publish_after_reads = 0;
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    if (rate_hz > 0U) {
        hooks.output_rate_hz = edacs_fake_rtl_output_rate_hz;
        hooks.stream_generation = edacs_fake_rtl_generation;
    }
    dsd_rtl_stream_metrics_hooks_set(&hooks);
}
#endif

static void
edacs_reset_audio_hook_state(void) {
    g_tcp_read_count = 0;
    g_tcp_close_count = 0;
    g_tcp_fail_at = -1;
    g_tcp_signal = EDACS_TCP_RAMP;
    g_tcp_signal_rate_hz = 48000;
    g_tcp_dotting_until = 0;
    g_tcp_dotting_from = -1;
    g_tcp_silence_from = -1;
    g_tcp_stop_at = -1;
    g_tcp_retune_at = -1;
    g_tcp_publish_at = -1;
    g_tcp_publish_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_retune_after_blast = -1;
    DSD_MEMSET(g_udp_blast_samples, 0, sizeof(g_udp_blast_samples));
    g_udp_read_count = 0;
    g_udp_fail_every = 0;
    g_udp_blast_count = 0;
    g_udp_blast_max_gain_db = -1000.0f;
    DSD_MEMSET(g_udp_blast_bytes, 0, sizeof(g_udp_blast_bytes));
    DSD_MEMSET(g_udp_blast_first, 0, sizeof(g_udp_blast_first));
    dsd_net_audio_input_hooks_set(NULL);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
#ifdef USE_RADIO
    g_rtl_read_count = 0;
    g_rtl_return_pwr_count = 0;
    g_rtl_fail_at = -1;
    dsd_rtl_stream_io_hooks_set(NULL);
#endif
    dsd_exitflag_store(0);
}

static int
edacs_expect(int cond, const char* test_case, const char* result_name, const char* check) {
    if (cond) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL case=%s result=%s check=%s\n", test_case, result_name, check);
    return 1;
}

static int
edacs_expect_recent(int lcn, dsd_call_kind kind, uint64_t target, uint64_t source, uint16_t service_options,
                    const char* test_case, const char* result_name) {
    dsd_recent_activity_snapshot recent = {0};
    int rc = 0;
    rc |= edacs_expect(lcn >= 0 && lcn < DSD_RECENT_ACTIVITY_COUNT, test_case, result_name,
                       "recent activity index is valid");
    if (lcn < 0 || lcn >= DSD_RECENT_ACTIVITY_COUNT) {
        return rc;
    }
    rc |= edacs_expect(dsd_recent_activity_copy_snapshot(&g_state, &recent) > 0, test_case, result_name,
                       "recent activity snapshot exists");
    const dsd_recent_activity_entry* entry = &recent.entries[lcn];
    rc |= edacs_expect(entry->notice[0] != '\0', test_case, result_name, "recent activity notice exists");
    rc |= edacs_expect(entry->observation.channel == (uint32_t)lcn, test_case, result_name,
                       "recent activity channel matches LCN");
    rc |= edacs_expect(entry->observation.kind == kind, test_case, result_name, "recent activity kind");
    rc |= edacs_expect(entry->observation.ota_target_id == target && entry->observation.ota_source_id == source,
                       test_case, result_name, "recent activity target/source");
    rc |= edacs_expect(entry->observation.service_options == service_options, test_case, result_name,
                       "recent activity service flags");
    rc |= edacs_expect(entry->observation.emergency == ((service_options & EDACS_IS_EMERGENCY) != 0), test_case,
                       result_name, "recent activity emergency flag");
    return rc;
}

static int
edacs_expect_active(const edacs_grant_case* test_case, int active, const char* result_name) {
    dsd_call_snapshot call = {0};
    const int got = dsd_call_state_get(&g_state, 0U, &call);
    if (!active) {
        return edacs_expect(got <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE, test_case->name, result_name,
                            "grant did not create an active call");
    }

    const dsd_call_kind kind =
        (test_case->expected_flags & EDACS_IS_GROUP) != 0
            ? DSD_CALL_KIND_GROUP_VOICE
            : ((test_case->expected_flags & EDACS_IS_INDIVIDUAL) != 0 ? DSD_CALL_KIND_PRIVATE_VOICE
                                                                      : DSD_CALL_KIND_VOICE);
    int rc = 0;
    rc |= edacs_expect(got > 0 && call.phase == DSD_CALL_PHASE_ACTIVE, test_case->name, result_name,
                       "accepted grant created an active call");
    rc |= edacs_expect(call.kind == kind, test_case->name, result_name, "active call kind");
    rc |= edacs_expect(call.channel == (uint32_t)test_case->lcn && call.frequency_hz == test_case->freq_hz,
                       test_case->name, result_name, "active call channel/frequency");
    rc |= edacs_expect(call.ota_target_id == (uint64_t)test_case->expected_lasttg
                           && call.ota_source_id == (uint64_t)test_case->expected_lastsrc,
                       test_case->name, result_name, "active call target/source");
    rc |= edacs_expect(call.service_options == (uint16_t)test_case->expected_flags, test_case->name, result_name,
                       "active call service flags");
    return rc;
}

static int
edacs_expect_recent_only(int lcn, dsd_call_kind kind, uint64_t target, uint64_t source, uint16_t service_options,
                         const char* test_case) {
    int rc = edacs_expect_recent(lcn, kind, target, source, service_options, test_case, "state");
    dsd_call_snapshot call = {0};
    rc |= edacs_expect(dsd_call_state_get(&g_state, 0U, &call) <= 0 || call.phase != DSD_CALL_PHASE_ACTIVE, test_case,
                       "state", "control-channel activity did not create a voice call");
    return rc;
}

static unsigned long long int
edacs_standard_group_msg1(int mt_a, int lcn, int group, int source_lid) {
    unsigned long long int msg = ((unsigned long long int)(mt_a & 0x7) << 25U);
    msg |= ((unsigned long long int)(source_lid & 0x3F80) << 11U);
    msg |= ((unsigned long long int)(lcn & 0x1F) << 12U);
    msg |= (1ULL << 11U);
    msg |= (unsigned long long int)(group & 0x7FF);
    return msg;
}

static unsigned long long int
edacs_standard_group_msg2(int source_lid) {
    return (unsigned long long int)(source_lid & 0x7F) << 17U;
}

static unsigned long long int
edacs_standard_individual_msg1(int lcn, int target, int is_digital) {
    unsigned long long int msg = (7ULL << 25U) | (5ULL << 22U);
    msg |= 1ULL << 21U;
    msg |= (unsigned long long int)(lcn & 0x1F) << 15U;
    msg |= (unsigned long long int)(is_digital ? 1U : 0U) << 14U;
    msg |= (unsigned long long int)(target & 0x3FFF);
    return msg;
}

static unsigned long long int
edacs_extended_group_msg1(int mt1, int lcn, int group) {
    unsigned long long int msg = (unsigned long long int)(mt1 & 0x1F) << 23U;
    msg |= (unsigned long long int)(lcn & 0x1F) << 17U;
    msg |= (unsigned long long int)(group & 0xFFFF);
    return msg;
}

static unsigned long long int
edacs_extended_group_update_msg1(int mt1, int lcn, int group, int is_update) {
    unsigned long long int msg = edacs_extended_group_msg1(mt1, lcn, group);
    msg |= (unsigned long long int)(is_update ? 1U : 0U) << 16U;
    return msg;
}

static unsigned long long int
edacs_extended_group_msg2(int source, int is_emergency, int is_tx_trunking) {
    unsigned long long int msg = (unsigned long long int)(source & 0xFFFFF);
    msg |= (unsigned long long int)(is_emergency ? 1U : 0U) << 20U;
    msg |= (unsigned long long int)(is_tx_trunking ? 1U : 0U) << 21U;
    return msg;
}

static unsigned long long int
edacs_extended_icall_msg1(int target) {
    unsigned long long int msg = 0x10ULL << 23U;
    msg |= 1ULL << 21U;
    msg |= (unsigned long long int)(target & 0xFFFFF);
    return msg;
}

static unsigned long long int
edacs_extended_icall_msg2(int lcn, int source) {
    unsigned long long int msg = (unsigned long long int)(lcn & 0x1F) << 20U;
    msg |= (unsigned long long int)(source & 0xFFFFF);
    return msg;
}

static unsigned long long int
edacs_standard_data_msg1(int is_individual_call, int lcn, int target, int is_individual_id) {
    unsigned long long int msg = 5ULL << 25U;
    msg |= (unsigned long long int)(is_individual_call ? 1U : 0U) << 24U;
    msg |= 1ULL << 23U;
    msg |= (unsigned long long int)(lcn & 0x1F) << 15U;
    msg |= (unsigned long long int)(is_individual_id ? 1U : 0U) << 14U;
    msg |= (unsigned long long int)(target & 0x3FFF);
    return msg;
}

static unsigned long long int
edacs_standard_data_msg2(int port) {
    return (unsigned long long int)(port & 0x7) << 20U;
}

static unsigned long long int
edacs_standard_interconnect_msg1(int mt_c, int lcn, int target, int is_individual_id) {
    unsigned long long int msg = (7ULL << 25U) | (1ULL << 22U);
    msg |= (unsigned long long int)(mt_c & 0x3) << 20U;
    msg |= (unsigned long long int)(lcn & 0x1F) << 15U;
    msg |= (unsigned long long int)(is_individual_id ? 1U : 0U) << 14U;
    msg |= (unsigned long long int)(target & 0x3FFF);
    return msg;
}

static unsigned long long int
edacs_standard_channel_update_msg1(int mt_c, int lcn, int group, int is_emergency) {
    unsigned long long int msg = (7ULL << 25U) | (3ULL << 22U);
    msg |= (unsigned long long int)(mt_c & 0x3) << 20U;
    msg |= (unsigned long long int)(lcn & 0x1F) << 15U;
    msg |= (unsigned long long int)(is_emergency ? 1U : 0U) << 13U;
    msg |= (unsigned long long int)(group & 0x7FF);
    return msg;
}

static unsigned long long int
edacs_standard_channel_update_individual_msg1(int mt_c, int lcn, int lid) {
    unsigned long long int msg = (7ULL << 25U) | (3ULL << 22U);
    msg |= (unsigned long long int)(mt_c & 0x3) << 20U;
    msg |= (unsigned long long int)(lcn & 0x1F) << 15U;
    msg |= 1ULL << 14U;
    msg |= (unsigned long long int)(lid & 0x3FFF);
    return msg;
}

static unsigned long long int
edacs_standard_mt_d_msg1(int mt_d) {
    return (7ULL << 25U) | (7ULL << 22U) | ((unsigned long long int)(mt_d & 0x1F) << 17U);
}

static unsigned long long int
edacs_standard_site_id_msg1(int cc_lcn, int priority, int site_id, int is_auxiliary) {
    unsigned long long int msg = edacs_standard_mt_d_msg1(0x08);
    msg |= (unsigned long long int)(cc_lcn & 0x1F) << 12U;
    msg |= (unsigned long long int)(priority & 0x7) << 9U;
    msg |= (unsigned long long int)(is_auxiliary ? 1U : 0U) << 5U;
    msg |= (unsigned long long int)(site_id & 0x1F);
    return msg;
}

static unsigned long long int
edacs_standard_all_call_msg1(int lcn, int is_digital, int lid) {
    unsigned long long int msg = edacs_standard_mt_d_msg1(0x0F);
    msg |= (unsigned long long int)(lcn & 0x1F) << 12U;
    msg |= (unsigned long long int)(is_digital ? 1U : 0U) << 11U;
    msg |= 1ULL << 9U;
    msg |= (unsigned long long int)(lid & 0x7F);
    return msg;
}

static unsigned long long int
edacs_standard_all_call_msg2(int lid) {
    return (unsigned long long int)((lid >> 7U) & 0x7F) << 1U;
}

static unsigned long long int
edacs_extended_mt2_msg1(int mt2) {
    return (0x1FULL << 23U) | ((unsigned long long int)(mt2 & 0xF) << 19U);
}

static unsigned long long int
edacs_extended_system_info_msg1(int system) {
    return edacs_extended_mt2_msg1(0x8) | (unsigned long long int)(system & 0xFFFF);
}

static unsigned long long int
edacs_extended_site_id_msg1(int site_id, int area) {
    unsigned long long int msg = edacs_extended_mt2_msg1(0xA);
    msg |= (unsigned long long int)(site_id & 0xE0) << 7U;
    msg |= (unsigned long long int)(area & 0x7F) << 5U;
    msg |= (unsigned long long int)(site_id & 0x1F);
    return msg;
}

static unsigned long long int
edacs_extended_test_call_msg1(int cc_lcn, int wc_lcn) {
    unsigned long long int msg = edacs_extended_mt2_msg1(0x0);
    msg |= (unsigned long long int)(cc_lcn & 0x1F) << 13U;
    msg |= (unsigned long long int)(wc_lcn & 0x1F) << 7U;
    return msg;
}

static unsigned long long int
edacs_extended_channel_assignment_msg2(int lcn, int source) {
    unsigned long long int msg = (unsigned long long int)(lcn & 0x1F) << 20U;
    msg |= (unsigned long long int)(source & 0xFFFFF);
    return msg;
}

static unsigned long long int
edacs_extended_all_call_msg1(int lcn, int is_digital, int is_update) {
    unsigned long long int msg = 0x16ULL << 23U;
    msg |= (unsigned long long int)(lcn & 0x1F) << 17U;
    msg |= (unsigned long long int)(is_digital ? 1U : 0U) << 16U;
    msg |= (unsigned long long int)(is_update ? 1U : 0U) << 15U;
    return msg;
}

static void
edacs_setup_fixture(const edacs_grant_case* test_case) {
    dsd_state_ext_free_all(&g_state);
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));

    g_opts.trunk_enable = 1;
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_tune_private_calls = 1;
    g_opts.trunk_hangtime = 1.0f;
    g_state.ea_mode = test_case->ea_mode;
    g_state.edacs_cc_lcn = 1;
    g_state.edacs_tuned_lcn = -1;
    g_state.trunk_lcn_freq[0] = 851012500L;
    g_state.p25_cc_freq = g_state.trunk_lcn_freq[0];
    g_state.trunk_cc_freq = g_state.trunk_lcn_freq[0];
    g_state.trunk_lcn_freq[test_case->lcn - 1] = test_case->freq_hz;

    g_vc_tune_count = 0;
    g_cc_tune_count = 0;
    g_skip_dibit_count = 0;
    g_last_vc_freq = 0;
    g_last_cc_freq = 0;
    g_rigctl_current_freq = 0;
    g_rigctl_freq_queries = 0;
}

static void
edacs_setup_state_fixture(int ea_mode) {
    dsd_state_ext_free_all(&g_state);
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));

    g_opts.trunk_enable = 1;
    g_state.ea_mode = ea_mode;
    g_state.edacs_cc_lcn = 1;
    g_state.edacs_tuned_lcn = -1;
    g_state.trunk_lcn_freq[0] = 851012500L;
    g_state.trunk_lcn_freq[3] = 852762500L;
    g_state.trunk_lcn_freq[8] = 854012500L;
    g_state.p25_cc_freq = g_state.trunk_lcn_freq[0];
    g_state.trunk_cc_freq = g_state.trunk_lcn_freq[0];

    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_vc_tune_count = 0;
    g_cc_tune_count = 0;
    g_skip_dibit_count = 0;
    g_last_vc_freq = 0;
    g_last_cc_freq = 0;
    g_rigctl_current_freq = 0;
    g_rigctl_freq_queries = 0;
    edacs_install_hooks();
}

static int
edacs_run_inverted_polarity_cases(const edacs_grant_case* voice_case) {
    int rc = 0;
    dsd_call_snapshot call = {0};
    dsd_recent_activity_snapshot recent = {0};

    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_setup_fixture(voice_case);
    g_state.synctype = DSD_SYNC_EDACS_NEG;
    edacs_install_hooks();
    edacs_process_valid_frame(&g_opts, &g_state, voice_case->msg_1, voice_case->msg_2);

    rc |= edacs_expect(dsd_call_state_get(&g_state, 0U, &call) > 0, "inverted-polarity", "voice",
                       "digital grant created canonical call");
    rc |= edacs_expect(call.protocol == DSD_SYNC_PROVOICE_NEG, "inverted-polarity", "voice",
                       "canonical digital grant preserved inverted polarity");
    rc |= edacs_expect(dsd_recent_activity_copy_snapshot(&g_state, &recent) > 0, "inverted-polarity", "voice",
                       "digital grant published recent activity");
    rc |= edacs_expect(recent.entries[voice_case->lcn].observation.protocol == DSD_SYNC_PROVOICE_NEG,
                       "inverted-polarity", "voice", "recent digital grant preserved inverted polarity");

    edacs_setup_state_fixture(0);
    g_state.synctype = DSD_SYNC_EDACS_NEG;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_data_msg1(0, 4, 777, 0), edacs_standard_data_msg2(5));

    DSD_MEMSET(&recent, 0, sizeof(recent));
    rc |= edacs_expect(dsd_recent_activity_copy_snapshot(&g_state, &recent) > 0, "inverted-polarity", "data",
                       "data grant published recent activity");
    rc |= edacs_expect(recent.entries[4].observation.protocol == DSD_SYNC_EDACS_NEG, "inverted-polarity", "data",
                       "recent data grant preserved inverted polarity");
    return rc;
}

static int
edacs_run_grant_result_case(const edacs_grant_case* test_case, dsd_trunk_tune_result result, const char* result_name) {
    g_vc_result = result;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_setup_fixture(test_case);
    edacs_install_hooks();

    edacs_process_valid_frame(&g_opts, &g_state, test_case->msg_1, test_case->msg_2);

    const int accepted = dsd_trunk_tune_result_is_ok(result);
    int rc = 0;
    rc |= edacs_expect(g_vc_tune_count == 1, test_case->name, result_name, "voice tune attempted once");
    rc |= edacs_expect(g_last_vc_freq == test_case->freq_hz, test_case->name, result_name,
                       "voice tune frequency matches LCN map");
    const dsd_call_kind kind =
        (test_case->expected_flags & EDACS_IS_GROUP) != 0 ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
    rc |= edacs_expect_recent(test_case->lcn, kind, (uint64_t)test_case->expected_lasttg,
                              (uint64_t)test_case->expected_lastsrc, (uint16_t)test_case->expected_flags,
                              test_case->name, result_name);
    rc |= edacs_expect_active(test_case, accepted, result_name);

    if (accepted) {
        rc |= edacs_expect(g_state.edacs_tuned_lcn == test_case->lcn, test_case->name, result_name,
                           "accepted tune set tuned LCN");
        rc |= edacs_expect(g_opts.trunk_is_tuned == 1, test_case->name, result_name, "accepted tune set tuned flags");
        rc |=
            edacs_expect(g_state.trunk_vc_freq[0] == test_case->freq_hz && g_state.p25_vc_freq[0] == test_case->freq_hz,
                         test_case->name, result_name, "accepted tune set VC frequencies");
    } else {
        rc |= edacs_expect(g_state.edacs_tuned_lcn == -1, test_case->name, result_name,
                           "rejected tune left tuned LCN clear");
        rc |= edacs_expect(g_opts.trunk_is_tuned == 0, test_case->name, result_name,
                           "rejected tune left tuned flags clear");
        rc |= edacs_expect(g_state.trunk_vc_freq[0] == 0 && g_state.p25_vc_freq[0] == 0, test_case->name, result_name,
                           "rejected tune left VC frequencies clear");
    }
    return rc;
}

static void
edacs_apply_no_tune_guard(const edacs_grant_case* test_case, edacs_no_tune_guard guard) {
    switch (guard) {
        case EDACS_GUARD_GROUP_DISABLED: g_opts.trunk_tune_group_calls = 0; break;
        case EDACS_GUARD_PRIVATE_DISABLED: g_opts.trunk_tune_private_calls = 0; break;
        case EDACS_GUARD_ALLOWLIST_BLOCK: g_opts.trunk_use_allow_list = 1; break;
        case EDACS_GUARD_MISSING_FREQUENCY: g_state.trunk_lcn_freq[test_case->lcn - 1] = 0; break;
        case EDACS_GUARD_MISSING_CC_LCN: g_state.edacs_cc_lcn = 0; break;
        case EDACS_GUARD_TRUNK_DISABLED: g_opts.trunk_enable = 0; break;
    }
}

static int
edacs_run_no_tune_guard_case(const edacs_grant_case* test_case, edacs_no_tune_guard guard, const char* guard_name) {
    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_setup_fixture(test_case);
    edacs_apply_no_tune_guard(test_case, guard);
    edacs_install_hooks();

    edacs_process_valid_frame(&g_opts, &g_state, test_case->msg_1, test_case->msg_2);

    int rc = 0;
    rc |= edacs_expect(g_vc_tune_count == 0, test_case->name, guard_name, "guard did not attempt tune");
    rc |= edacs_expect(g_last_vc_freq == 0, test_case->name, guard_name, "guard left tune frequency clear");
    rc |= edacs_expect(g_state.edacs_tuned_lcn == -1, test_case->name, guard_name, "guard left tuned LCN clear");
    rc |= edacs_expect(g_opts.trunk_is_tuned == 0, test_case->name, guard_name, "guard left tuned flags clear");
    rc |= edacs_expect(g_state.trunk_vc_freq[0] == 0 && g_state.p25_vc_freq[0] == 0, test_case->name, guard_name,
                       "guard left VC frequencies clear");
    const dsd_call_kind kind =
        (test_case->expected_flags & EDACS_IS_GROUP) != 0 ? DSD_CALL_KIND_GROUP_VOICE : DSD_CALL_KIND_PRIVATE_VOICE;
    rc |= edacs_expect_recent(test_case->lcn, kind, (uint64_t)test_case->expected_lasttg,
                              (uint64_t)test_case->expected_lastsrc, (uint16_t)test_case->expected_flags,
                              test_case->name, guard_name);
    rc |= edacs_expect_active(test_case, 0, guard_name);
    return rc;
}

static int
edacs_run_retry_after_reject_case(const edacs_grant_case* test_case, dsd_trunk_tune_result first_result,
                                  const char* result_name) {
    g_vc_result = first_result;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_setup_fixture(test_case);
    edacs_install_hooks();

    edacs_process_valid_frame(&g_opts, &g_state, test_case->msg_1, test_case->msg_2);

    int rc = 0;
    rc |= edacs_expect(g_vc_tune_count == 1, test_case->name, result_name, "rejected tune attempted once");
    rc |=
        edacs_expect(g_state.edacs_tuned_lcn == -1, test_case->name, result_name, "rejected tune left tuned LCN clear");
    rc |=
        edacs_expect(g_opts.trunk_is_tuned == 0, test_case->name, result_name, "rejected tune left tuned flags clear");

    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_process_valid_frame(&g_opts, &g_state, test_case->msg_1, test_case->msg_2);

    rc |= edacs_expect(g_vc_tune_count == 2, test_case->name, result_name, "later grant retried tune");
    rc |= edacs_expect(g_last_vc_freq == test_case->freq_hz, test_case->name, result_name,
                       "retried tune frequency matches LCN map");
    rc |= edacs_expect(g_state.edacs_tuned_lcn == test_case->lcn, test_case->name, result_name,
                       "retried tune set tuned LCN");
    rc |= edacs_expect(g_opts.trunk_is_tuned == 1, test_case->name, result_name, "retried tune set tuned flags");
    rc |= edacs_expect(g_state.trunk_vc_freq[0] == test_case->freq_hz && g_state.p25_vc_freq[0] == test_case->freq_hz,
                       test_case->name, result_name, "retried tune set VC frequencies");
    return rc;
}

static void
edacs_setup_eot_fixture(void) {
    dsd_state_ext_free_all(&g_state);
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));

    g_opts.trunk_enable = 1;
    g_opts.trunk_is_tuned = 1;
    g_state.p25_cc_freq = 851012500L;
    g_state.trunk_cc_freq = 851012500L;
    g_state.p25_vc_freq[0] = 852012500L;
    g_state.p25_vc_freq[1] = 852012500L;
    g_state.trunk_vc_freq[0] = 852012500L;
    g_state.trunk_vc_freq[1] = 852012500L;
    g_state.edacs_tuned_lcn = 5;
    g_state.payload_algid = 0x84;
    g_state.payload_keyid = 0x1234;
    g_state.payload_miP = 0x5678;

    const dsd_call_observation observation = {
        .protocol = DSD_SYNC_PROVOICE_POS,
        .slot = 0U,
        .kind = DSD_CALL_KIND_GROUP_VOICE,
        .ota_target_id = 1201U,
        .policy_target_id = 1201U,
        .ota_source_id = 42001U,
        .channel = 5U,
        .frequency_hz = 852012500L,
        .service_options = EDACS_IS_VOICE | EDACS_IS_GROUP | EDACS_IS_DIGITAL,
        .has_service_metadata = 1U,
    };
    (void)dsd_call_state_observe(&g_state, &observation, DSD_CALL_BOUNDARY_BEGIN);
    (void)dsd_call_state_update_crypto(&g_state, 0U, DSD_SYNC_PROVOICE_POS,
                                       &(dsd_call_crypto_update){
                                           .classification = DSD_CALL_CRYPTO_ENCRYPTED,
                                           .algid = 0x84,
                                           .kid = 0x1234,
                                           .mi = 0x5678,
                                       });
    (void)dsd_recent_activity_publish(&g_state, 5U, &observation, "EDACS active grant", 0U);

    g_vc_tune_count = 0;
    g_cc_tune_count = 0;
    g_skip_dibit_count = 0;
    g_last_vc_freq = 0;
    g_last_cc_freq = 0;
}

static int
edacs_run_eot_result_case(dsd_trunk_tune_result result, const char* result_name) {
    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_cc_result = result;
    edacs_setup_eot_fixture();
    edacs_install_hooks();

    eot_cc(&g_opts, &g_state);

    const int accepted = dsd_trunk_tune_result_is_ok(result);
    int rc = 0;
    rc |= edacs_expect(g_cc_tune_count == 1, "eot-cc", result_name, "CC tune attempted once");
    rc |= edacs_expect(g_last_cc_freq == 851012500L, "eot-cc", result_name, "CC tune frequency");
    rc |= edacs_expect(g_skip_dibit_count == (240 * 8), "eot-cc", result_name, "EOT dibit skip was bounded");
    dsd_call_snapshot call = {0};
    rc |= edacs_expect(dsd_call_state_get(&g_state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ENDED, "eot-cc",
                       result_name, "EOT ended canonical call before retuning");
    rc |= edacs_expect(call.ota_target_id == 1201U && call.ota_source_id == 42001U, "eot-cc", result_name,
                       "ended call retained identity");
    rc |= edacs_expect_recent(5, DSD_CALL_KIND_GROUP_VOICE, 1201U, 42001U,
                              EDACS_IS_VOICE | EDACS_IS_GROUP | EDACS_IS_DIGITAL, "eot-cc", result_name);

    if (accepted) {
        rc |= edacs_expect(g_opts.trunk_is_tuned == 0, "eot-cc", result_name, "accepted CC return cleared tuned flags");
        rc |=
            edacs_expect(g_state.edacs_tuned_lcn == -1, "eot-cc", result_name, "accepted CC return cleared tuned LCN");
        rc |= edacs_expect(g_state.p25_vc_freq[0] == 0 && g_state.trunk_vc_freq[0] == 0, "eot-cc", result_name,
                           "accepted CC return cleared VC frequencies");
        rc |= edacs_expect(g_state.payload_algid == 0 && g_state.payload_keyid == 0 && g_state.payload_miP == 0,
                           "eot-cc", result_name, "accepted CC return cleared payload metadata");
    } else {
        rc |=
            edacs_expect(g_opts.trunk_is_tuned == 1, "eot-cc", result_name, "rejected CC return preserved tuned flags");
        rc |=
            edacs_expect(g_state.edacs_tuned_lcn == 5, "eot-cc", result_name, "rejected CC return preserved tuned LCN");
        rc |= edacs_expect(g_state.p25_vc_freq[0] == 852012500L && g_state.trunk_vc_freq[0] == 852012500L, "eot-cc",
                           result_name, "rejected CC return preserved VC frequencies");
        rc |= edacs_expect(g_state.payload_algid == 0x84 && g_state.payload_keyid == 0x1234
                               && g_state.payload_miP == 0x5678,
                           "eot-cc", result_name, "rejected CC return preserved payload metadata");
    }
    return rc;
}

static int
edacs_run_eot_retry_after_reject_case(dsd_trunk_tune_result first_result, const char* result_name) {
    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_cc_result = first_result;
    edacs_setup_eot_fixture();
    edacs_install_hooks();

    g_state.mbe_voice_held[0].owner = (uint8_t)DSD_VOICE_PROTOCOL_PROVOICE;
    g_state.mbe_voice_held[0].codec = (uint8_t)DSD_MBE_CODEC_IMBE_4400;
    eot_cc(&g_opts, &g_state);

    int rc = 0;
    /* Refused or not, the transmission's speech is over. */
    rc |= edacs_expect(g_state.mbe_voice_held[0].codec == (uint8_t)DSD_MBE_CODEC_NONE, "eot-retry", result_name,
                       "EOT ended the ProVoice speech");
    rc |= edacs_expect(g_cc_tune_count == 1, "eot-retry", result_name, "rejected CC tune attempted once");
    rc |= edacs_expect(g_opts.trunk_is_tuned == 1, "eot-retry", result_name, "rejected CC tune preserved tuned flags");
    rc |= edacs_expect(g_state.edacs_tuned_lcn == 5, "eot-retry", result_name, "rejected CC tune preserved tuned LCN");

    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    eot_cc(&g_opts, &g_state);

    rc |= edacs_expect(g_cc_tune_count == 2, "eot-retry", result_name, "later EOT retried CC tune");
    rc |= edacs_expect(g_opts.trunk_is_tuned == 0, "eot-retry", result_name, "retried CC tune cleared tuned flags");
    rc |= edacs_expect(g_state.edacs_tuned_lcn == -1, "eot-retry", result_name, "retried CC tune cleared tuned LCN");
    rc |= edacs_expect(g_state.p25_vc_freq[0] == 0 && g_state.trunk_vc_freq[0] == 0, "eot-retry", result_name,
                       "retried CC tune cleared VC frequencies");
    return rc;
}

static int
edacs_run_eot_wav_rotation_case(void) {
    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_setup_eot_fixture();
    edacs_install_hooks();

    DSD_MEMSET(g_eot_history, 0, sizeof(g_eot_history));
    init_event_history(&g_eot_history[0], 0U, 255U);
    init_event_history(&g_eot_history[1], 0U, 255U);
    g_state.event_history_s = g_eot_history;
    g_opts.dmr_stereo_wav = 1;
    g_opts.static_wav_file = 0;
    g_opts.wav_out_f = (SNDFILE*)&g_wav_sentinel;
    g_close_wav_count = 0;
    g_open_wav_count = 0;

    eot_cc(&g_opts, &g_state);

    int rc = edacs_expect(g_close_wav_count == 1, "eot-wav", "dynamic", "EOT closed the call WAV once");
    rc |= edacs_expect(g_open_wav_count == 1, "eot-wav", "dynamic", "EOT opened the next WAV once");
    rc |= edacs_expect(g_opts.wav_out_f == (SNDFILE*)&g_wav_sentinel, "eot-wav", "dynamic",
                       "EOT retained the newly opened WAV");
    return rc;
}

static int
edacs_run_retune_after_eot_case(const edacs_grant_case* test_case) {
    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_setup_fixture(test_case);
    edacs_install_hooks();

    edacs_process_valid_frame(&g_opts, &g_state, test_case->msg_1, test_case->msg_2);

    int rc = 0;
    rc |= edacs_expect(g_vc_tune_count == 1, test_case->name, "retune-after-eot", "initial grant tuned once");
    rc |= edacs_expect(g_state.edacs_tuned_lcn == test_case->lcn, test_case->name, "retune-after-eot",
                       "initial grant set tuned LCN");

    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_cc_tune_count == 1, test_case->name, "retune-after-eot", "EOT returned to CC once");
    rc |= edacs_expect(g_opts.trunk_is_tuned == 0, test_case->name, "retune-after-eot", "EOT cleared tuned flags");
    rc |= edacs_expect(g_state.edacs_tuned_lcn == -1, test_case->name, "retune-after-eot", "EOT cleared tuned LCN");

    edacs_process_valid_frame(&g_opts, &g_state, test_case->msg_1, test_case->msg_2);
    rc |= edacs_expect(g_vc_tune_count == 2, test_case->name, "retune-after-eot", "post-EOT grant retuned");
    rc |= edacs_expect(g_last_vc_freq == test_case->freq_hz, test_case->name, "retune-after-eot",
                       "post-EOT tune frequency matches LCN map");
    rc |=
        edacs_expect(g_opts.trunk_is_tuned == 1, test_case->name, "retune-after-eot", "post-EOT grant set tuned flags");
    rc |= edacs_expect(g_state.edacs_tuned_lcn == test_case->lcn, test_case->name, "retune-after-eot",
                       "post-EOT grant set tuned LCN");
    return rc;
}

/* The site of the fixture names its control channel, heard with trunking off. */
static void
edacs_name_fixture_cc(const edacs_grant_case* test_case) {
    const int trunking = g_opts.trunk_enable;
    const int lcn = g_state.edacs_cc_lcn;
    g_opts.trunk_enable = 0;
    if (test_case->ea_mode == 1) {
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_system_info_msg1(0x1234), (unsigned int)lcn);
    } else {
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(lcn, 1, 5, 0), 0);
    }
    g_opts.trunk_enable = trunking;
}

/* A site heard with trunking off names its control channel LCN and leaves no frequency to return to. With trunking then
   turned on, a grant read before the site names itself again keeps the LCN's, and the call's end returns there. An LCN
   left by a site the receiver has moved from (not @p named) is no return, nor is a readback. */
static int
edacs_run_trunking_started_mid_site_case(const edacs_grant_case* test_case, int named, const char* name) {
    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_setup_fixture(test_case);
    edacs_install_hooks();
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    g_opts.use_rigctl = 1;
    g_rigctl_current_freq = 852L;
    edacs_name_fixture_cc(test_case);
    if (!named) {
        dsd_rxid_reset(&g_state);
    }
    const long want = named ? g_state.trunk_lcn_freq[g_state.edacs_cc_lcn - 1] : 0L;

    edacs_process_valid_frame(&g_opts, &g_state, test_case->msg_1, test_case->msg_2);
    int rc = edacs_expect(g_vc_tune_count == 1, test_case->name, name, "the grant tuned");
    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_cc_tune_count == named && g_last_cc_freq == want, test_case->name, name,
                       "the call's end returned to the control channel");
    rc |= edacs_expect(g_opts.trunk_is_tuned == !named, test_case->name, name,
                       "the call's end cleared the tuned flag with a return");
    return rc;
}

/* An extended site that differs in its area alone is another: the control channel the last one named is no return there,
   though an imported list still holds its frequency. */
static int
edacs_run_another_area_is_no_return_case(void) {
    int rc = 0;
    for (int area = 1; area <= 2; area++) {
        const char* name = area == 1 ? "same-area" : "another-area";
        edacs_setup_state_fixture(1);
        DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
        g_opts.trunk_enable = 0;
        g_opts.trunk_tune_group_calls = 1;
        g_state.p25_cc_freq = 0;
        g_state.trunk_cc_freq = 0;
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(5, 1), 0);
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_system_info_msg1(0x1234), 4);
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(5, area), 0);
        g_opts.trunk_enable = 1;
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_all_call_msg1(9, 1, 0), 1010U);
        rc |= edacs_expect(g_vc_tune_count == 1, "mid-site", name, "the grant tuned");
        rc |= edacs_expect(g_state.trunk_cc_freq == (area == 1 ? 852762500L : 0L), "mid-site", name,
                           "the return is this site's or none");
    }
    return rc;
}

static void
edacs_hear_all_call(int ea, int lcn) {
    if (ea) {
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_all_call_msg1(lcn, 1, 0), 1010U);
    } else {
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_all_call_msg1(lcn, 1, 1010),
                                  edacs_standard_all_call_msg2(1010));
    }
}

/* A grant names a return only where none is kept: a kept one stands, and a refused grant keeps none. */
static int
edacs_run_grant_keeps_the_return_case(const edacs_grant_case* test_case, dsd_trunk_tune_result result, long kept_hz,
                                      const char* name) {
    g_vc_result = result;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    edacs_setup_fixture(test_case);
    edacs_install_hooks();
    g_state.p25_cc_freq = kept_hz;
    g_state.trunk_cc_freq = kept_hz;
    edacs_name_fixture_cc(test_case); /* what the grant could keep */

    edacs_process_valid_frame(&g_opts, &g_state, test_case->msg_1, test_case->msg_2);
    int rc = edacs_expect(g_vc_tune_count == 1, test_case->name, name, "the grant asked for a tune");
    rc |= edacs_expect(g_state.trunk_cc_freq == kept_hz && g_state.p25_cc_freq == kept_hz, test_case->name, name,
                       "the return stays as it was");
    return rc;
}

static uint32_t g_applied_center_hz = 0U;

/* What every read after the first adds: a retune landing while a message is acted on. */
static uint32_t g_applied_center_step_hz = 0U;

static int
edacs_fake_applied_center_freq(uint32_t* out_freq_hz) {
    *out_freq_hz = g_applied_center_hz;
    g_applied_center_hz += g_applied_center_step_hz;
    return 0;
}

/* Hear a site's name on @p hz, on a rigctl peer: a standard site ID, or with @p system an extended system message. */
static void
edacs_hear_site(int cc_lcn, int site, int system, long hz) {
    g_rigctl_current_freq = hz;
    if (system != 0) {
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_system_info_msg1(system), (unsigned int)cc_lcn);
    } else {
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(cc_lcn, 1, site, 0), 0);
    }
}

static void
edacs_setup_learning_fixture(int ea_mode) {
    edacs_setup_state_fixture(ea_mode);
    DSD_MEMSET(g_state.trunk_lcn_freq, 0, sizeof(g_state.trunk_lcn_freq));
    g_state.edacs_cc_lcn = 0;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    g_opts.use_rigctl = 1;
}

/* With no list imported, a control channel's frequency is learned at the first message that names it since the receiver
   came to the site, with one query. A move (the received identity starts over) ends it, whatever the next site names, and a
   frequency that cannot be read is asked for again, never taken from the site left. */
static int
edacs_run_learned_lcn_ends_with_the_move_cases(void) {
    const long first_hz = 855012500L;
    const long next_hz = 857012500L;
    int rc = 0;

    edacs_setup_learning_fixture(0);
    g_opts.trunk_enable = 0;
    edacs_hear_site(13, 5, 0, first_hz);
    edacs_hear_site(13, 5, 0, first_hz);
    rc |= edacs_expect(g_state.trunk_lcn_freq[12] == first_hz && g_rigctl_freq_queries == 1, "learned-lcn", "first",
                       "learned at one query");
    dsd_rxid_reset(&g_state); /* a move */
    edacs_hear_site(13, 5, 0, 0);
    rc |= edacs_expect(g_state.trunk_lcn_freq[12] == 0, "learned-lcn", "unread", "none with no reading");
    g_opts.trunk_enable = 1;
    g_rigctl_freq_queries = 0;
    edacs_hear_site(13, 5, 0, 0);
    rc |= edacs_expect(g_rigctl_freq_queries == 1, "learned-lcn", "unread", "one query for a message");
    g_rigctl_freq_queries = 0;
    edacs_hear_site(13, 5, 0, next_hz);
    edacs_hear_site(13, 5, 0, next_hz);
    rc |= edacs_expect(g_state.trunk_lcn_freq[12] == next_hz && g_rigctl_freq_queries == 1, "learned-lcn", "moved",
                       "learned again at one query");
    return rc;
}

/* The channels learned at a site go when another site or system names itself with no move seen (a peer retuned by its own
   controls), site 0 included; the same site's stay while its control channel rotates, and an imported list's always do. */
static int
edacs_run_left_site_channels_cases(void) {
    static const struct {
        const char* name;
        int ea;
        int site[2];
        int system[2];
    } cases[] = {{"site", 0, {5, 6}, {0, 0}},
                 {"from-site-0", 0, {0, 6}, {0, 0}},
                 {"to-site-0", 0, {6, 0}, {0, 0}},
                 {"system", 1, {0, 0}, {0x1234, 0x4321}}};

    int rc = 0;
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        for (int listed = 0; listed < 2; listed++) {
            edacs_setup_learning_fixture(cases[c].ea);
            if (listed) {
                DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
                g_state.trunk_lcn_freq[3] = 852762500L;
            }
            edacs_hear_site(4, cases[c].site[0], cases[c].system[0], 852762500L);
            edacs_hear_site(9, cases[c].site[0], cases[c].system[0], 854012500L);
            rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 852762500L, "left-site", cases[c].name,
                               "the same site's stay");
            edacs_hear_site(9, cases[c].site[1], cases[c].system[1], 857012500L);
            rc |= edacs_expect(g_state.trunk_lcn_freq[3] == (listed ? 852762500L : 0L), "left-site", cases[c].name,
                               "another's learned ones go, a list's stay");
            rc |= edacs_expect(g_state.trunk_cc_freq == 857012500L, "left-site", cases[c].name,
                               "the control channel heard");
        }
    }

    /* So do they when only the area of an extended site, or the addressing mode, is another. */
    for (int mode = 0; mode < 2; mode++) {
        edacs_setup_learning_fixture(!mode);
        if (mode) {
            edacs_hear_site(4, 5, 0, 852762500L);
            g_state.ea_mode = 1;
        } else {
            edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(5, 1), 0);
            edacs_hear_site(4, 0, 0x1234, 852762500L);
        }
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(5, 2), 0);
        rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 0, "left-site", mode ? "addressing-mode" : "area",
                           "another's learned ones go");
    }

    /* An extended system message with no system ID still says which addressing mode it was read in: the standard site's
       channels go before it is learned from, and its own stays when the site message follows. */
    edacs_setup_learning_fixture(0);
    edacs_hear_site(4, 5, 0, 852762500L);
    g_state.ea_mode = 1;
    g_rigctl_current_freq = 854012500L;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_system_info_msg1(0), 9);
    rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 0, "left-site", "mode-by-lcn", "the standard site's go");
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(5, 1), 0);
    rc |= edacs_expect(g_state.trunk_lcn_freq[8] == 854012500L, "left-site", "mode-by-lcn", "its own stays");

    /* A list that replaced the one learned into is its writer's, also where it holds the same frequency. */
    for (int imported = 0; imported < 2; imported++) {
        edacs_setup_learning_fixture(0);
        edacs_hear_site(4, 5, 0, 852762500L);
        dsd_state_trunk_lcn_replace_begin(&g_state);
        (void)dsd_state_trunk_lcn_freq_write(&g_state, 3, 852762500L);
        if (imported) {
            DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
        }
        edacs_hear_site(9, 6, 0, 857012500L);
        rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 852762500L, "left-site",
                           imported ? "imported-since" : "replaced-since", "the new list's row stays");
    }

    /* An extended system message names the next system's control channel before the site message that follows. */
    edacs_setup_learning_fixture(1);
    edacs_hear_site(4, 0, 0x1234, 852762500L);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(1, 1), 0);
    edacs_hear_site(9, 0, 0x5678, 857012500L);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(2, 1), 0);
    rc |= edacs_expect(g_state.trunk_lcn_freq[8] == 857012500L && g_state.trunk_lcn_freq[3] == 0, "left-site",
                       "system-then-site", "the next system's own channel stays");

    /* A grant heard before the next site names itself tunes none of the channels of the site left. */
    for (int moved = 0; moved < 2; moved++) {
        edacs_setup_learning_fixture(0);
        g_opts.trunk_tune_group_calls = 1;
        edacs_hear_site(9, 5, 0, 854012500L);
        edacs_hear_site(4, 5, 0, 852762500L);
        if (moved) {
            dsd_rxid_reset(&g_state);
        }
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_all_call_msg1(9, 1, 1010),
                                  edacs_standard_all_call_msg2(1010));
        rc |= edacs_expect(g_vc_tune_count == !moved, "left-site", moved ? "grant-after-a-move" : "grant",
                           "tuned at its own site only");
    }

    /* Another protocol's sync on the same carrier, which a weak word can fake, is no move. */
    edacs_setup_learning_fixture(0);
    edacs_hear_site(4, 5, 0, 852762500L);
    dsd_rxid_note_sync(&g_state, DSD_SYNC_NXDN_POS);
    edacs_hear_site(9, 5, 0, 854012500L);
    rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 852762500L, "left-site", "false-sync", "the learned ones stay");

    /* Another site that named itself in a message with no control channel is known also when such a sync follows it. */
    for (int ea = 0; ea < 2; ea++) {
        edacs_setup_learning_fixture(ea);
        g_opts.trunk_tune_group_calls = 1;
        if (ea) {
            edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(1, 1), 0);
        }
        edacs_hear_site(9, 5, ea ? 0x1234 : 0, 854012500L);
        edacs_hear_site(4, 5, ea ? 0x1234 : 0, 852762500L);
        edacs_process_valid_frame(&g_opts, &g_state,
                                  ea ? edacs_extended_site_id_msg1(2, 1) : edacs_standard_site_id_msg1(7, 1, 6, 1), 0);
        dsd_rxid_note_sync(&g_state, DSD_SYNC_NXDN_POS);
        dsd_rxid_note_sync(&g_state, DSD_SYNC_EDACS_POS);
        rc |= edacs_expect(g_state.trunk_lcn_freq[8] == 0 && g_state.trunk_lcn_freq[3] == 0, "left-site",
                           ea ? "extended-site-then-sync" : "auxiliary-site-then-sync", "the site left's go");
    }

    /* A row another protocol wrote since is not dropped. */
    edacs_setup_learning_fixture(0);
    edacs_hear_site(1, 5, 0, 852762500L);
    (void)dsd_state_trunk_lcn_freq_write(&g_state, 0, 453012500L);
    dsd_rxid_reset(&g_state);
    edacs_hear_site(9, 6, 0, 854012500L);
    rc |= edacs_expect(g_state.trunk_lcn_freq[0] == 453012500L, "left-site", "other-writer", "its row stays");
    return rc;
}

/* An imported list that holds the control channel's LCN at 0: its frequency is read once per reception, asked for again
   until it is read, so a call never returns to the site left once the receiver can say where it is. */
static int
edacs_run_listed_zero_cc_cases(void) {
    int rc = 0;
    edacs_setup_learning_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    edacs_hear_site(9, 5, 0, 854012500L);
    dsd_rxid_reset(&g_state);
    edacs_hear_site(9, 5, 0, 0);
    g_rigctl_freq_queries = 0;
    edacs_hear_site(9, 5, 0, 857012500L);
    edacs_hear_site(9, 5, 0, 857012500L);
    rc |= edacs_expect(g_state.trunk_cc_freq == 857012500L && g_rigctl_freq_queries == 1, "listed-zero",
                       "unread-then-read", "read again, once");
    rc |= edacs_expect(g_state.trunk_lcn_freq[8] == 0, "listed-zero", "unread-then-read", "the list keeps its 0");

    /* The control channel rotates to an LCN the list holds and back: the one read has to be read again. */
    edacs_setup_learning_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_state.trunk_lcn_freq[3] = 852762500L;
    edacs_hear_site(9, 5, 0, 854012500L);
    edacs_hear_site(4, 5, 0, 852762500L);
    rc |= edacs_expect(g_state.trunk_cc_freq == 852762500L, "listed-zero", "rotation", "the listed one");
    edacs_hear_site(9, 5, 0, 854012500L);
    rc |= edacs_expect(g_state.trunk_cc_freq == 854012500L && g_rigctl_freq_queries == 2, "listed-zero", "rotation",
                       "the one heard again");

    /* The same with trunking off while it was another. */
    edacs_setup_learning_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    edacs_hear_site(9, 5, 0, 854012500L);
    g_opts.trunk_enable = 0;
    edacs_hear_site(4, 5, 0, 852762500L);
    g_opts.trunk_enable = 1;
    edacs_hear_site(9, 5, 0, 857012500L);
    rc |= edacs_expect(g_state.trunk_cc_freq == 857012500L, "listed-zero", "rotation-trunking-off",
                       "the one heard again");
    return rc;
}

/* Trunk scan gives each target its own map: a target switch, which starts the received identity over, drops none of it. */
static int
edacs_run_trunk_scan_keeps_its_map_case(void) {
    edacs_setup_learning_fixture(0);
    edacs_hear_site(4, 5, 0, 852762500L);
    g_opts.trunk_scan_enabled = 1;
    if (!dsd_trunk_scan_owns_tuner(&g_opts, &g_state)) {
        return edacs_expect(0, "left-site", "trunk-scan", "the scan owns the tuner");
    }
    dsd_rxid_reset(&g_state);
    edacs_hear_site(9, 6, 0, 854012500L);
    return edacs_expect(g_state.trunk_lcn_freq[3] == 852762500L, "left-site", "trunk-scan", "the map is the target's");
}

/* On an RTL input the frequency heard is the one the radio controller applied, which a retune the options never saw
   (the UDP retune control) moves, also between messages of one site; the received control channel frequency is the same. */
static int
edacs_run_learned_lcn_applied_center_case(void) {
    int rc = 0;
    edacs_setup_learning_fixture(0);
    g_opts.use_rigctl = 0;
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 855012500U;
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.applied_center_freq = edacs_fake_applied_center_freq;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    for (uint32_t hz = 857012500U; hz <= 858012500U; hz += 1000000U) {
        g_applied_center_hz = hz;
        edacs_hear_site(13, 5, 0, 0);
        rc |= edacs_expect(g_state.trunk_lcn_freq[12] == (long)hz && g_state.trunk_cc_freq == (long)hz
                               && g_state.rx_id.cc_freq_hz == hz,
                           "learned-lcn", "applied-center", "the frequency applied, not the one asked for");
    }

    /* One message is one reading. */
    for (int ea = 0; ea < 2; ea++) {
        edacs_setup_learning_fixture(ea);
        g_opts.use_rigctl = 0;
        g_opts.audio_in_type = AUDIO_IN_RTL;
        g_opts.rtlsdr_center_freq = 855012500U;
        g_applied_center_hz = 857012500U;
        g_applied_center_step_hz = 1000000U;
        edacs_hear_site(13, 5, ea ? 0x1234 : 0, 0);
        g_applied_center_step_hz = 0U;
        rc |= edacs_expect(g_state.rx_id.cc_freq_hz == 857012500U && g_state.trunk_lcn_freq[12] == 857012500L
                               && g_state.trunk_cc_freq == 857012500L,
                           "learned-lcn", ea ? "one-reading-extended" : "one-reading", "the same frequency throughout");
    }

    /* Trunking turned on, and a grant heard where the radio was moved to unseen: the site left is no return. */
    for (int moved = 0; moved < 2; moved++) {
        edacs_setup_learning_fixture(0);
        g_opts.trunk_enable = 0;
        g_opts.trunk_tune_group_calls = 1;
        g_opts.use_rigctl = 0;
        g_opts.audio_in_type = AUDIO_IN_RTL;
        g_opts.rtlsdr_center_freq = 855012500U;
        g_applied_center_hz = 854012500U;
        edacs_hear_site(9, 5, 0, 0);
        g_applied_center_hz = 852762500U;
        edacs_hear_site(4, 5, 0, 0);
        g_opts.trunk_enable = 1;
        g_applied_center_hz = moved ? 857012500U : 852762500U;
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_all_call_msg1(9, 1, 1010),
                                  edacs_standard_all_call_msg2(1010));
        rc |= edacs_expect(g_vc_tune_count == 1 && g_state.trunk_cc_freq == (moved ? 0L : 852762500L), "learned-lcn",
                           moved ? "grant-after-an-unseen-move" : "grant", "the return is the site heard or none");
    }
    dsd_rtl_stream_metrics_hooks_set(NULL);
    return rc;
}

/* What a reception holds is its own: a return kept at a site left gives way to the control channel the next one named, a
   sync of another protocol takes nothing away, and nor does a change of settings add to it. */
static int
edacs_run_reception_holds_its_own_cases(void) {
    int rc = 0;

    /* A return kept mid-site, then a move with trunking off to a site that names another control channel. */
    edacs_setup_state_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(4, 1, 5, 0), 0);
    g_opts.trunk_enable = 1;
    edacs_hear_all_call(0, 9);
    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_last_cc_freq == 852762500L, "reception", "return", "the first site's");
    g_opts.trunk_enable = 0;
    dsd_rxid_reset(&g_state);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(1, 1, 6, 0), 0);
    g_opts.trunk_enable = 1;
    edacs_hear_all_call(0, 9);
    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_last_cc_freq == 851012500L, "reception", "return", "the next site's");

    /* A control channel an imported list holds at 0, heard by a radio with trunking off. */
    edacs_setup_state_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 856012500U;
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(13, 1, 5, 0), 0);
    g_opts.trunk_enable = 1;
    edacs_hear_all_call(0, 9);
    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_cc_tune_count == 1 && g_last_cc_freq == 856012500L && g_state.trunk_lcn_freq[12] == 0,
                       "reception", "listed-zero", "the return is where it was heard");

    /* The addressing mode changed by a setting, which forgets the received identity: no grant tunes the other mode's. */
    edacs_setup_learning_fixture(0);
    g_opts.trunk_tune_group_calls = 1;
    edacs_hear_site(9, 5, 0, 854012500L);
    edacs_hear_site(4, 5, 0, 852762500L);
    g_state.ea_mode = 1;
    dsd_rxid_restart(&g_state);
    edacs_hear_all_call(1, 9);
    rc |=
        edacs_expect(g_vc_tune_count == 0, "reception", "addressing-setting", "the other mode's channel is not tuned");

    /* A sync of another protocol between a site's messages: the site named first is still known when another follows. */
    edacs_setup_learning_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(5, 1), 0);
    dsd_rxid_note_sync(&g_state, DSD_SYNC_NXDN_POS);
    edacs_hear_site(4, 0, 0x1234, 852762500L);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(6, 1), 0);
    rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 0, "reception", "site-first", "the site left's go");

    /* So is its area, and the control channel it named is no return at the next. */
    edacs_setup_state_fixture(1);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_enable = 0;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(5, 1), 0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_system_info_msg1(0x1234), 4);
    dsd_rxid_note_sync(&g_state, DSD_SYNC_NXDN_POS);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_system_info_msg1(0x1234), 4);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(5, 2), 0);
    g_opts.trunk_enable = 1;
    edacs_hear_all_call(1, 9);
    rc |= edacs_expect(g_vc_tune_count == 1 && g_state.trunk_cc_freq == 0, "reception", "area-after-sync",
                       "no return to the site left");
    return rc;
}

/* A return EDACS kept gives way once the site has moved its control channel, trunking or not, and one whose frequency could
   not be read is asked for once more by the grant, while the receiver is still on the control channel. */
static int
edacs_run_return_at_the_grant_cases(void) {
    int rc = 0;

    /* The control channel rotates while trunking is off. */
    edacs_setup_state_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_opts.trunk_tune_group_calls = 1;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(1, 1, 5, 0), 0);
    g_opts.trunk_enable = 0;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(4, 1, 5, 0), 0);
    g_opts.trunk_enable = 1;
    edacs_hear_all_call(0, 9);
    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_last_cc_freq == 852762500L, "grant-return", "rotation", "the control channel named last");

    /* A user's Return to CC, trunking on again, to the site left: the control channel named elsewhere since is not its. */
    edacs_setup_learning_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_opts.trunk_tune_group_calls = 1;
    g_state.trunk_lcn_freq[0] = 851012500L;
    g_state.trunk_lcn_freq[3] = 852762500L;
    g_state.trunk_lcn_freq[8] = 854012500L;
    edacs_hear_site(1, 5, 0, 851012500L);
    g_opts.trunk_enable = 0;
    dsd_rxid_reset(&g_state);
    edacs_hear_site(4, 6, 0, 852762500L);
    g_opts.trunk_enable = 1;
    dsd_rxid_restart(&g_state);
    edacs_hear_all_call(0, 9);
    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_last_cc_freq == 851012500L, "grant-return", "return-to-cc", "the return the user chose");

    /* With no list, what the other site taught ends with it: a grant at the site returned to tunes none of it. The same
       when the user first returned and then moved there, before anything was heard. */
    for (int before = 0; before < 2; before++) {
        const char* name = before ? "return-move-return" : "return-from-another-site";
        edacs_setup_learning_fixture(0);
        g_opts.trunk_tune_group_calls = 1;
        edacs_hear_site(1, 5, 0, 851012500L);
        if (before) {
            dsd_rxid_restart(&g_state);
        }
        g_opts.trunk_enable = 0;
        dsd_rxid_reset(&g_state);
        edacs_hear_site(9, 6, 0, 854012500L);
        g_opts.trunk_enable = 1;
        dsd_rxid_restart(&g_state);
        edacs_hear_all_call(0, 9);
        rc |= edacs_expect(g_vc_tune_count == 0 && g_state.trunk_cc_freq == 851012500L, "grant-return", name,
                           "the site left's channel is not tuned");
    }

    /* One at the site itself keeps what it taught. */
    edacs_setup_learning_fixture(0);
    edacs_hear_site(9, 5, 0, 854012500L);
    edacs_hear_site(4, 5, 0, 852762500L);
    dsd_rxid_restart(&g_state);
    edacs_hear_site(4, 5, 0, 852762500L);
    rc |=
        edacs_expect(g_state.trunk_lcn_freq[8] == 854012500L, "grant-return", "return-to-cc", "the learned ones stay");

    /* So does one after the site's control channel rotated with trunking off and came back, whether the site has named it
       since or the user alone knows. */
    for (int i = 0; i < 4; i++) {
        const int ea = i & 1;
        const int named = (i & 2) != 0;
        const int system = ea ? 0x1234 : 0;
        const char* name = named ? "rotated-and-back" : "rotated-and-back-unnamed";
        edacs_setup_learning_fixture(ea);
        g_opts.trunk_tune_group_calls = 1;
        edacs_hear_site(4, 5, system, 852762500L);
        g_opts.trunk_enable = 0;
        edacs_hear_site(9, 5, system, 854012500L);
        if (named) {
            edacs_hear_site(4, 5, system, 852762500L);
        }
        g_opts.trunk_enable = 1;
        dsd_rxid_restart(&g_state);
        edacs_hear_all_call(ea, 9);
        rc |= edacs_expect(g_vc_tune_count == 1 && g_last_vc_freq == 854012500L, "grant-return", name,
                           "the learned channel is tuned");
        eot_cc(&g_opts, &g_state);
        rc |= edacs_expect(g_last_cc_freq == 852762500L, "grant-return", name, "and its call returns");
    }

    /* A radio moved unseen, trunking off, to where the same site and LCN are named. */
    edacs_setup_learning_fixture(0);
    g_opts.trunk_tune_group_calls = 1;
    g_opts.use_rigctl = 0;
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 852762500U;
    g_state.trunk_lcn_freq[8] = 854012500L;
    edacs_hear_site(4, 5, 0, 0);
    g_opts.trunk_enable = 0;
    g_opts.rtlsdr_center_freq = 857012500U;
    edacs_hear_site(4, 5, 0, 0);
    g_opts.trunk_enable = 1;
    edacs_hear_all_call(0, 9);
    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_last_cc_freq == 857012500L, "grant-return", "frequency", "where it was named last");

    /* Not read when the site named it, or not asked for with trunking off. */
    for (int listed = 0; listed < 2; listed++) {
        edacs_setup_learning_fixture(0);
        g_opts.trunk_tune_group_calls = 1;
        g_state.trunk_lcn_freq[8] = 854012500L;
        if (listed) {
            DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
            g_opts.trunk_enable = 0;
        }
        edacs_hear_site(12, 5, 0, 0);
        g_opts.trunk_enable = 1;
        g_rigctl_current_freq = 856012500L;
        g_rigctl_freq_queries = 0;
        edacs_hear_all_call(0, 9);
        rc |= edacs_expect(g_rigctl_freq_queries == 1, "grant-return", listed ? "listed-zero" : "unread", "asked once");
        eot_cc(&g_opts, &g_state);
        rc |= edacs_expect(g_cc_tune_count == 1 && g_last_cc_freq == 856012500L, "grant-return",
                           listed ? "listed-zero" : "unread", "the channel the grant was heard on");
    }
    return rc;
}

/* What ends the learned channels when no message or move does. */
static int
edacs_run_learned_channels_end_cases(void) {
    int rc = 0;

    /* A state its host runs again: the extension goes with the run, and the channels with it. */
    edacs_setup_learning_fixture(0);
    edacs_hear_site(4, 5, 0, 852762500L);
    dsd_state_ext_free_all(&g_state);
    rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 0, "learned-lcn", "state-reused", "gone with the run");
    edacs_hear_site(4, 6, 0, 857012500L);
    rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 857012500L, "learned-lcn", "state-reused", "the next run's own");

    /* The addressing mode changed and put back between two messages. */
    edacs_setup_learning_fixture(0);
    g_opts.frame_provoice = 1;
    edacs_hear_site(4, 5, 0, 852762500L);
    g_state.ea_mode = 1;
    dsd_rxid_note_decoder_settings(&g_opts, &g_state);
    g_state.ea_mode = 0;
    dsd_rxid_note_decoder_settings(&g_opts, &g_state);
    edacs_hear_all_call(0, 4);
    rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 0, "learned-lcn", "addressing-and-back", "gone with the change");

    /* A reading past any trunking frequency is none, and is asked for again. */
    if (sizeof(long) > 4U) {
        edacs_setup_learning_fixture(0);
        edacs_hear_site(4, 5, 0, (long)(8570125000LL));
        rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 0 && g_state.trunk_cc_freq == 0, "learned-lcn",
                           "past-the-limit", "not learned");
        edacs_hear_site(4, 5, 0, 857012500L);
        rc |= edacs_expect(g_state.trunk_lcn_freq[3] == 857012500L, "learned-lcn", "past-the-limit", "asked again");
    }
    return rc;
}

static int
edacs_run_standard_state_cases(void) {
    int rc = 0;

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_data_msg1(0, 4, 777, 0), edacs_standard_data_msg2(5));
    rc |= edacs_expect_recent_only(4, DSD_CALL_KIND_DATA, 777U, 0U, 0U, "standard-data-group");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_data_msg1(1, 9, 12345, 1), edacs_standard_data_msg2(3));
    rc |= edacs_expect_recent_only(9, DSD_CALL_KIND_DATA, 12345U, 0U, 0U, "standard-data-individual");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_interconnect_msg1(3, 4, 3210, 1), 0);
    rc |= edacs_expect_recent_only(4, DSD_CALL_KIND_VOICE, 0U, 3210U,
                                   EDACS_IS_VOICE | EDACS_IS_INTERCONNECT | EDACS_IS_DIGITAL, "standard-interconnect");

    // A group interconnect assignment names the group as its target and no source; it is not tuned, as before.
    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_interconnect_msg1(3, 4, 345, 0), 0);
    rc |= edacs_expect_recent_only(4, DSD_CALL_KIND_GROUP_VOICE, 345U, 0U,
                                   EDACS_IS_VOICE | EDACS_IS_GROUP | EDACS_IS_INTERCONNECT | EDACS_IS_DIGITAL,
                                   "standard-interconnect-group");
    rc |= edacs_expect(g_vc_tune_count == 0 && g_state.edacs_tuned_lcn == -1, "standard-interconnect-group", "state",
                       "interconnect assignment not tuned");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_msg1(1, 4, 654, 1), 0x2AAAU);
    rc |= edacs_expect_recent_only(4, DSD_CALL_KIND_GROUP_VOICE, 654U, 0U,
                                   EDACS_IS_VOICE | EDACS_IS_GROUP | EDACS_IS_DIGITAL | EDACS_IS_EMERGENCY,
                                   "standard-channel-update");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_group_msg1(1, 6, 0x080, 3000),
                              edacs_standard_group_msg2(3000));
    rc |= edacs_expect_recent_only(6, DSD_CALL_KIND_GROUP_VOICE, 0x080U, 3000U,
                                   EDACS_IS_VOICE | EDACS_IS_GROUP | EDACS_IS_EMERGENCY | EDACS_IS_AGENCY_CALL,
                                   "standard-analog-agency-emergency");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_msg1(0, 7, 0x088, 0), 0);
    rc |= edacs_expect_recent_only(7, DSD_CALL_KIND_GROUP_VOICE, 0x088U, 0U,
                                   EDACS_IS_VOICE | EDACS_IS_GROUP | EDACS_IS_FLEET_CALL,
                                   "standard-channel-update-fleet");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_individual_msg1(3, 8, 4321), 1234);
    rc |= edacs_expect_recent_only(8, DSD_CALL_KIND_PRIVATE_VOICE, 4321U, 1234U,
                                   EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL | EDACS_IS_DIGITAL,
                                   "standard-channel-update-individual");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_individual_msg1(0, 9, 0), 0);
    rc |= edacs_expect_recent_only(9, DSD_CALL_KIND_DATA, 0U, 0U, 0U, "standard-channel-update-test-call");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_individual_msg1(10, 0, 1), 0);
    rc |= edacs_expect_recent_only(10, DSD_CALL_KIND_DATA, 0U, 0U, 0U, "standard-individual-test-call");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(4, 2, 0x1B, 0), 0);
    rc |= edacs_expect(g_state.edacs_site_id == 0x1B, "standard-site-id", "state", "tracked site id");
    rc |= edacs_expect(g_state.edacs_cc_lcn == 4, "standard-site-id", "state", "tracked CC LCN");
    rc |= edacs_expect(g_state.p25_cc_freq == 852762500L && g_state.trunk_cc_freq == 852762500L, "standard-site-id",
                       "state", "updated CC frequency from LCN map");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(9, 3, 0x0C, 1), 0);
    rc |= edacs_expect(g_state.edacs_site_id == 0x0C, "standard-aux-site-id", "state", "tracked auxiliary site id");
    rc |= edacs_expect(g_state.edacs_cc_lcn == 1, "standard-aux-site-id", "state",
                       "auxiliary site did not replace CC LCN");
    rc |= edacs_expect(g_state.trunk_cc_freq == 851012500L, "standard-aux-site-id", "state",
                       "auxiliary site preserved CC frequency");

    edacs_setup_state_fixture(0);
    g_opts.use_rigctl = 1;
    g_rigctl_current_freq = 855262500L;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(12, 1, 0x12, 0), 0);
    rc |= edacs_expect(g_state.edacs_site_id == 0x12, "standard-site-id-rigctl-capture", "state", "tracked site id");
    rc |= edacs_expect(g_state.edacs_cc_lcn == 12, "standard-site-id-rigctl-capture", "state", "tracked rigctl CC LCN");
    rc |= edacs_expect(g_state.trunk_lcn_freq[11] == 855262500L, "standard-site-id-rigctl-capture", "state",
                       "captured missing LCN frequency from rigctl");
    rc |= edacs_expect(g_state.p25_cc_freq == 855262500L && g_state.trunk_cc_freq == 855262500L,
                       "standard-site-id-rigctl-capture", "state", "updated CC frequency from captured rigctl LCN");

    edacs_setup_state_fixture(0);
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 856012500U;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(13, 1, 0x13, 0), 0);
    rc |= edacs_expect(g_state.edacs_cc_lcn == 13, "standard-site-id-rtl-capture", "state", "tracked RTL CC LCN");
    rc |= edacs_expect(g_state.trunk_lcn_freq[12] == 856012500L, "standard-site-id-rtl-capture", "state",
                       "captured missing LCN frequency from RTL center frequency");
    rc |= edacs_expect(g_state.p25_cc_freq == 856012500L && g_state.trunk_cc_freq == 856012500L,
                       "standard-site-id-rtl-capture", "state", "updated CC frequency from captured RTL LCN");

    /* A -Y list's placeholder row (frequency 0, parked on purpose) whose number is the site's CC LCN: an imported
       list is the user's, and the site never writes into it. */
    edacs_setup_state_fixture(0);
    g_opts.trunk_enable = 0;
    g_opts.scanner_mode = 1;
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "scan.csv");
    g_state.lcn_freq_count = 13;
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 856012500U;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(13, 1, 0x13, 0), 0);
    rc |= edacs_expect(g_state.edacs_cc_lcn == 13, "standard-site-id-user-list", "state", "tracked CC LCN");
    rc |= edacs_expect(g_state.trunk_lcn_freq[12] == 0 && g_state.lcn_freq_count == 13, "standard-site-id-user-list",
                       "state", "placeholder row of an imported list left at 0");

    /* The same placeholder under -T: the list keeps its 0, the control channel is the frequency heard, and the end
       of a call returns to it. */
    edacs_setup_state_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_state.lcn_freq_count = 13;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 856012500U;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(13, 1, 0x13, 0), 0);
    rc |= edacs_expect(g_state.trunk_lcn_freq[12] == 0 && g_state.lcn_freq_count == 13,
                       "standard-site-id-user-list-trunked", "state", "placeholder row of an imported list left at 0");
    rc |=
        edacs_expect(g_state.p25_cc_freq == 856012500L && g_state.trunk_cc_freq == 856012500L,
                     "standard-site-id-user-list-trunked", "state", "control channel learned from the frequency heard");
    g_opts.trunk_is_tuned = 1;
    eot_cc(&g_opts, &g_state);
    rc |= edacs_expect(g_cc_tune_count == 1 && g_last_cc_freq == 856012500L, "standard-site-id-user-list-trunked",
                       "state", "end of call returns to the learned control channel");

    /* The same during an I/Q replay whose capture recorded a retune: the control channel is the centre being decoded,
       not the capture's opening one. */
    edacs_setup_state_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_state.lcn_freq_count = 13;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 856012500U;
    g_opts.iq_replay_center_freq = 857012500U;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(13, 1, 0x13, 0), 0);
    rc |= edacs_expect(g_state.trunk_cc_freq == 857012500L && g_state.trunk_lcn_freq[12] == 0,
                       "standard-site-id-user-list-replay", "state", "control channel is the replay's tuned centre");

    /* A rigctl peer and no radio input: the control channel's frequency is a query on the decoder thread, asked once
       for that control channel, not at every site message on the same carrier. */
    edacs_setup_state_fixture(0);
    DSD_SNPRINTF(g_opts.chan_in_file, sizeof g_opts.chan_in_file, "%s", "site.csv");
    g_state.lcn_freq_count = 13;
    g_state.p25_cc_freq = 0;
    g_state.trunk_cc_freq = 0;
    g_opts.use_rigctl = 1;
    g_rigctl_current_freq = 855262500L;
    for (int message = 0; message < 3; message++) {
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(12, 1, 0x12, 0), 0);
    }
    rc |= edacs_expect(g_state.trunk_cc_freq == 855262500L && g_state.trunk_lcn_freq[11] == 0,
                       "standard-site-id-user-list-rigctl", "state", "control channel learned from the rigctl peer");
    rc |= edacs_expect(g_rigctl_freq_queries == 1, "standard-site-id-user-list-rigctl", "state",
                       "one frequency query for the control channel");

    edacs_setup_state_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_all_call_msg1(9, 1, 1010),
                              edacs_standard_all_call_msg2(1010));
    rc |= edacs_expect_recent_only(9, DSD_CALL_KIND_GROUP_VOICE, 0U, 1010U,
                                   EDACS_IS_VOICE | EDACS_IS_ALL_CALL | EDACS_IS_DIGITAL, "standard-all-call");

    return rc;
}

/* Issue #672: the control-channel LCN capture fills a 0 Hz row of the map in place with the tuned frequency. That keeps
   the list's identity (lcn_list_rev) and moves its content revision (lcn_avoid_rev) only when the row is avoided, so an
   avoid list that shows the row refreshes and no other does. */
static int
edacs_run_lcn_capture_stamp_cases(void) {
    int rc = 0;
    for (int avoided = 0; avoided < 2; avoided++) {
        const char* name = avoided ? "lcn-capture-avoided-row" : "lcn-capture-unavoided-row";
        edacs_setup_state_fixture(0);
        g_opts.audio_in_type = AUDIO_IN_RTL;
        g_opts.rtlsdr_center_freq = 856012500U;
        if (avoided) {
            rc |= edacs_expect(dsd_state_trunk_lcn_avoid_set(&g_state, 12U, 1) == 0, name, "state", "avoided row 13");
        }
        const uint64_t list_rev = g_state.lcn_list_rev;
        const uint64_t avoid_rev = g_state.lcn_avoid_rev;
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_site_id_msg1(13, 1, 0x13, 0), 0);
        rc |= edacs_expect(g_state.trunk_lcn_freq[12] == 856012500L, name, "state", "captured the 0 Hz row");
        rc |= edacs_expect(g_state.lcn_list_rev == list_rev, name, "state", "kept the list identity");
        rc |= edacs_expect((g_state.lcn_avoid_rev != avoid_rev) == (avoided != 0), name, "state",
                           "moved the content revision only for an avoided row");
        dsd_state_trunk_lcn_free(&g_state);
    }
    return rc;
}

static int
seed_exact_row(dsd_state* st, uint32_t id) {
    dsd_tg_policy_entry row;
    if (dsd_tg_policy_make_exact_entry(id, "A", "LISTED", DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0) {
        return -1;
    }
    return dsd_tg_policy_append_exact(st, &row);
}

/* D5: an EDACS voice grant naming a radio the radio list blocks is not tuned: a group call by its source, and an
   all-call too, which the allow list (-W) otherwise always admits (radio rows never admit, and an all-call's allow-list
   reprieve never lifts a radio block). */
static int
edacs_run_radio_policy_cases(void) {
    int rc = 0;
    for (int blocked = 0; blocked <= 1; blocked++) {
        for (int kind = 0; kind < 3; kind++) {
            edacs_setup_state_fixture(kind == 0 ? 0 : 1);
            g_opts.trunk_tune_group_calls = 1;
            g_opts.trunk_use_allow_list = kind == 2 ? 0 : 1;
            const int source = kind == 0 ? 1010 : 0x4567;
            if (kind == 2) {
                rc |= edacs_expect(seed_exact_row(&g_state, 0x2222U) == 0, "radio-policy", "seed", "listed group");
            }
            if (blocked) {
                rc |= edacs_expect(dsd_test_install_radio_policy(&g_state, (uint32_t)source, "B", 0, 0, 0) == 0,
                                   "radio-policy", "seed", "radio list");
            }
            if (kind == 0) {
                edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_all_call_msg1(9, 1, source),
                                          edacs_standard_all_call_msg2(source));
            } else if (kind == 1) {
                edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_all_call_msg1(4, 1, 0),
                                          (unsigned long long int)source);
            } else {
                edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_group_msg1(0x3, 4, 0x2222),
                                          edacs_extended_group_msg2(source, 0, 1));
            }
            const char* name = kind == 0   ? "radio-policy-standard-all-call"
                               : kind == 1 ? "radio-policy-extended-all-call"
                                           : "radio-policy-extended-group";
            rc |= edacs_expect(g_vc_tune_count == (blocked ? 0 : 1), name, blocked ? "blocked" : "allowed",
                               blocked ? "a blocked radio's grant is not tuned" : "the grant is tuned");
        }
    }
    return rc;
}

/* Set by a case that wants an explicit row for 0 (mode B) in the policy store edacs_hold_message_tunes() sets up. */
static int g_blocked_row_zero = 0;
/* Set by a case that wants the radio list to turn recording off for the message's source (mode A, record off). */
static int g_record_off_source = 0;

typedef enum {
    EDACS_HOLD_STANDARD_ASSIGNMENT = 0,
    EDACS_HOLD_STANDARD_UPDATE,
    EDACS_HOLD_EA_ASSIGNMENT,
    EDACS_HOLD_STANDARD_ALL_CALL,
    EDACS_HOLD_EA_ALL_CALL,
} edacs_hold_message;

/* Whether one digital voice message under Hold @p hold (0 none) tunes its channel. Individual calls go from @p source
   to @p target; an all-call names @p source alone. */
static int
edacs_hold_message_tunes(edacs_hold_message message, int target, int source, uint32_t hold, int allow_list) {
    const int ea = message == EDACS_HOLD_EA_ASSIGNMENT || message == EDACS_HOLD_EA_ALL_CALL;
    edacs_setup_state_fixture(ea);
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_tune_private_calls = 1;
    g_opts.trunk_use_allow_list = allow_list;
    g_state.tg_hold = hold;
    if (g_blocked_row_zero) {
        dsd_tg_policy_entry row;
        if (dsd_tg_policy_make_exact_entry(0U, "B", "BLOCKED ALL", DSD_TG_POLICY_SOURCE_IMPORTED, &row) != 0
            || dsd_tg_policy_append_exact(&g_state, &row) != 0) {
            DSD_FPRINTF(stderr, "FAIL: could not seed a blocking row for 0\n");
            return -1;
        }
    }
    if (g_record_off_source && dsd_test_install_radio_policy(&g_state, (uint32_t)source, "A", 1, 0, 1) != 0) {
        DSD_FPRINTF(stderr, "FAIL: could not seed a record-off radio row\n");
        return -1;
    }
    switch (message) {
        case EDACS_HOLD_STANDARD_ASSIGNMENT:
            edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_individual_msg1(9, target, 1),
                                      (unsigned long long int)source);
            break;
        case EDACS_HOLD_STANDARD_UPDATE:
            edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_individual_msg1(3, 9, target),
                                      (unsigned long long int)source);
            break;
        case EDACS_HOLD_EA_ASSIGNMENT:
            edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_icall_msg1(target),
                                      edacs_extended_icall_msg2(9, source));
            break;
        case EDACS_HOLD_STANDARD_ALL_CALL:
            edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_all_call_msg1(9, 1, source),
                                      edacs_standard_all_call_msg2(source));
            break;
        case EDACS_HOLD_EA_ALL_CALL:
        default:
            edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_all_call_msg1(9, 1, 0),
                                      (unsigned long long int)source);
            break;
    }
    const int tuned = g_vc_tune_count == 1 && g_last_vc_freq == g_state.trunk_lcn_freq[8];
    g_state.tg_hold = 0U;
    return tuned;
}

/* Tuning applies Hold as the audio gate does: an individual call (assignment or channel update, standard or EA) is
   held by either party, its caller or its callee, and refused when neither is held. An all-call names no talkgroup:
   no Hold matches it, not even on its source, and the allow list's reprieve for it never lifts a Hold. */
static int
edacs_run_tg_hold_tune_cases(void) {
    static const struct {
        edacs_hold_message message;
        const char* name;
        int target;
        int source;
    } individual[] = {
        {EDACS_HOLD_STANDARD_ASSIGNMENT, "hold-standard-assignment", 4321, 1234},
        {EDACS_HOLD_STANDARD_UPDATE, "hold-standard-update", 4321, 1234},
        {EDACS_HOLD_EA_ASSIGNMENT, "hold-ea-assignment", 654321, 45678},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(individual) / sizeof(individual[0]); i++) {
        const int target = individual[i].target;
        const int source = individual[i].source;
        const char* name = individual[i].name;
        rc |= edacs_expect(edacs_hold_message_tunes(individual[i].message, target, source, 0U, 0) == 1, name, "no-hold",
                           "tuned without a hold");
        rc |= edacs_expect(edacs_hold_message_tunes(individual[i].message, target, source, (uint32_t)source, 0) == 1,
                           name, "caller", "a held caller's call is tuned");
        rc |= edacs_expect(edacs_hold_message_tunes(individual[i].message, target, source, (uint32_t)target, 0) == 1,
                           name, "callee", "a held callee's call is tuned");
        rc |= edacs_expect(edacs_hold_message_tunes(individual[i].message, target, source, 999U, 0) == 0
                               && g_vc_tune_count == 0,
                           name, "neither", "a call of neither held party is not tuned");
    }

    static const struct {
        edacs_hold_message message;
        const char* name;
        int source;
    } all_calls[] = {
        {EDACS_HOLD_STANDARD_ALL_CALL, "hold-standard-all-call", 1010},
        {EDACS_HOLD_EA_ALL_CALL, "hold-ea-all-call", 0x4567},
    };

    for (size_t i = 0; i < sizeof(all_calls) / sizeof(all_calls[0]); i++) {
        for (int allow_list = 0; allow_list <= 1; allow_list++) {
            const edacs_hold_message message = all_calls[i].message;
            const int source = all_calls[i].source;
            const char* result = allow_list ? "allow-list" : "no-allow-list";
            rc |= edacs_expect(edacs_hold_message_tunes(message, 0, source, 0U, allow_list) == 1, all_calls[i].name,
                               result, "an all-call is tuned without a hold");
            rc |= edacs_expect(edacs_hold_message_tunes(message, 0, source, 999U, allow_list) == 0
                                   && g_vc_tune_count == 0,
                               all_calls[i].name, result, "an all-call is not tuned under a hold");
            rc |= edacs_expect(edacs_hold_message_tunes(message, 0, source, (uint32_t)source, allow_list) == 0
                                   && g_vc_tune_count == 0,
                               all_calls[i].name, result, "an all-call's source does not match a hold");
        }
    }

    /* Source 0x800 is radio 2048 (every caller passes a decoded LID): a hold on it tunes its call, and the call is
       published with it, so the audio gate judges the same radio. */
    rc |= edacs_expect(edacs_hold_message_tunes(EDACS_HOLD_STANDARD_ASSIGNMENT, 4321, 0x800, 0x800U, 0) == 1,
                       "hold-standard-source-0x800", "caller", "a held radio 2048's call is tuned");
    rc |= edacs_expect_recent(9, DSD_CALL_KIND_PRIVATE_VOICE, 4321U, 0x800U,
                              EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL | EDACS_IS_DIGITAL, "hold-standard-source-0x800",
                              "state");
    rc |= edacs_expect(edacs_hold_message_tunes(EDACS_HOLD_STANDARD_ASSIGNMENT, 4321, 0x800, 4321U, 0) == 1,
                       "hold-standard-source-0x800", "callee", "the held callee's call is tuned");

    /* The all-call reprieve lifts an allow-list refusal alone: an explicit row for 0 whose mode blocks it keeps the
       all-call refused under -W, as the audio gate then mutes it. */
    for (int ea = 0; ea <= 1; ea++) {
        const edacs_hold_message message = ea ? EDACS_HOLD_EA_ALL_CALL : EDACS_HOLD_STANDARD_ALL_CALL;
        const char* name = ea ? "all-call-blocked-row-ea" : "all-call-blocked-row-standard";
        /* 1 tuned to the call's channel, 0 not tuned, -1 a fixture that could not be set up: compared exactly, so a
           fixture failure never reads as either outcome. */
        g_blocked_row_zero = 1;
        rc |= edacs_expect(edacs_hold_message_tunes(message, 0, ea ? 0x4567 : 1010, 0U, 1) == 0 && g_vc_tune_count == 0,
                           name, "allow-list", "an all-call a blocking row names is not tuned");
        g_blocked_row_zero = 0;
        rc |= edacs_expect(edacs_hold_message_tunes(message, 0, ea ? 0x4567 : 1010, 0U, 1) == 1, name, "no-row",
                           "an all-call the allow list alone refuses is tuned");
        /* A media restriction denies no tuning: a sender whose radio row turns recording off is still followed. */
        g_record_off_source = 1;
        rc |= edacs_expect(edacs_hold_message_tunes(message, 0, ea ? 0x4567 : 1010, 0U, 1) == 1, name, "record-off",
                           "an all-call from a radio that is not recorded is tuned");
        g_record_off_source = 0;
    }
    return rc;
}

/* An all-call on the channel a private grant just used offers no hold (dsd_tg_hold_id_of_snapshot()), neither that
   grant's target nor its sender, as it matches none. */
static int
edacs_run_all_call_offers_no_hold_case(void) {
    int rc = 0;
    edacs_setup_state_fixture(0);
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_tune_private_calls = 1;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_individual_msg1(9, 4321, 1), 1234ULL);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_all_call_msg1(9, 1, 1234),
                              edacs_standard_all_call_msg2(1234));
    dsd_call_snapshot call = {0};
    const int have = dsd_call_state_get(&g_state, 0U, &call) > 0;
    rc |= edacs_expect(have && (call.service_options & EDACS_IS_ALL_CALL) != 0U, "all-call-hold-id", "state",
                       "the channel's call is the all-call");
    rc |= edacs_expect(dsd_tg_hold_id_of_snapshot(&call, g_state.ea_mode) == 0U, "all-call-hold-id", "hold",
                       "an all-call offers no hold");
    return rc;
}

/* What a grant's recent-activity notice says: whom the call is to, and no talkgroup 0 for a call that names none (an
   all-call, a radio's telephone interconnect call). */
static int
edacs_run_grant_notice_cases(void) {
    const struct {
        const char* name;
        int ea;
        unsigned long long int msg_1;
        unsigned long long int msg_2;
        const char* want;
    } cases[] = {
        {"standard-all-call", 0, edacs_standard_all_call_msg1(9, 1, 1010), edacs_standard_all_call_msg2(1010),
         "Digital all-call grant SRC 1010"},
        {"ea-all-call", 1, edacs_extended_all_call_msg1(9, 0, 0), 0x4567U, "Analog all-call grant SRC 17767"},
        {"interconnect-radio", 0, edacs_standard_interconnect_msg1(3, 9, 3210, 1), 0U,
         "Digital interconnect grant SRC 3210"},
        {"interconnect-group", 0, edacs_standard_interconnect_msg1(3, 9, 345, 0), 0U,
         "Digital interconnect grant TGT 345"},
        {"group", 0, edacs_standard_group_msg1(2, 9, 321, 1234), edacs_standard_group_msg2(1234),
         "Digital group grant TGT 321 SRC 1234"},
        {"private", 0, edacs_standard_individual_msg1(9, 4321, 1), 1234U, "Digital private grant TGT 4321 SRC 1234"},
    };

    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        edacs_setup_state_fixture(cases[i].ea);
        edacs_process_valid_frame(&g_opts, &g_state, cases[i].msg_1, cases[i].msg_2);
        dsd_recent_activity_snapshot recent = {0};
        const int have = dsd_recent_activity_copy_snapshot(&g_state, &recent) > 0;
        rc |= edacs_expect(have && strcmp(recent.entries[9].notice, cases[i].want) == 0, "grant-notice", cases[i].name,
                           "notice text");
    }
    return rc;
}

/* The calls the identity cases send on LCN 9, all from one radio: standard or extended addressing, all digital. */
typedef enum {
    EDACS_CALL_PRIVATE = 0,
    EDACS_CALL_GROUP,
    EDACS_CALL_GROUP_ZERO, /* a group call to group 0, a group ID like any other */
    EDACS_CALL_ALL_CALL,
    EDACS_CALL_COUNT,
} edacs_identity_call;

typedef struct {
    const char* name;
    dsd_call_kind kind;
    uint64_t target;
    uint16_t class_flag;
    const char* text;
} edacs_identity_want;

static edacs_identity_want
edacs_identity_call_want(int ea, edacs_identity_call which) {
    switch (which) {
        case EDACS_CALL_PRIVATE:
            return (edacs_identity_want){"private", DSD_CALL_KIND_PRIVATE_VOICE, ea ? 654321U : 4321U,
                                         EDACS_IS_INDIVIDUAL, ""};
        case EDACS_CALL_GROUP:
            return (edacs_identity_want){"group", DSD_CALL_KIND_GROUP_VOICE, ea ? 0x2222U : 321U, EDACS_IS_GROUP, ""};
        case EDACS_CALL_GROUP_ZERO:
            return (edacs_identity_want){"group-0", DSD_CALL_KIND_GROUP_VOICE, 0U, EDACS_IS_GROUP, "Group 0"};
        case EDACS_CALL_ALL_CALL:
        default: return (edacs_identity_want){"all-call", DSD_CALL_KIND_GROUP_VOICE, 0U, EDACS_IS_ALL_CALL, "All call"};
    }
}

static int
edacs_identity_source(int ea) {
    return ea ? 0x4567 : 1234;
}

static void
edacs_send_identity_call(int ea, edacs_identity_call which) {
    const int source = edacs_identity_source(ea);
    const int target = (int)edacs_identity_call_want(ea, which).target;
    unsigned long long int msg_1 = 0U;
    unsigned long long int msg_2 = (unsigned long long int)source;
    if (which == EDACS_CALL_PRIVATE) {
        msg_1 = ea ? edacs_extended_icall_msg1(target) : edacs_standard_individual_msg1(9, target, 1);
        msg_2 = ea ? edacs_extended_icall_msg2(9, source) : msg_2;
    } else if (which == EDACS_CALL_ALL_CALL) {
        msg_1 = ea ? edacs_extended_all_call_msg1(9, 1, 0) : edacs_standard_all_call_msg1(9, 1, source);
        msg_2 = ea ? msg_2 : edacs_standard_all_call_msg2(source);
    } else {
        msg_1 = ea ? edacs_extended_group_msg1(0x3, 9, target) : edacs_standard_group_msg1(2, 9, target, source);
        msg_2 = ea ? edacs_extended_group_msg2(source, 0, 1) : edacs_standard_group_msg2(source);
    }
    edacs_process_valid_frame(&g_opts, &g_state, msg_1, msg_2);
}

static void
edacs_setup_identity_fixture(int ea) {
    edacs_setup_state_fixture(ea);
    g_opts.trunk_tune_group_calls = 1;
    g_opts.trunk_tune_private_calls = 1;
}

/* The active call holds exactly what message @p which names, nothing of an earlier call. */
static int
edacs_expect_identity_call(int ea, edacs_identity_call which, const dsd_call_snapshot* call, const char* test_case,
                           const char* result) {
    const edacs_identity_want want = edacs_identity_call_want(ea, which);
    const uint16_t classes = EDACS_IS_GROUP | EDACS_IS_INDIVIDUAL | EDACS_IS_ALL_CALL | EDACS_IS_TEST_CALL;
    int rc = 0;
    rc |= edacs_expect(call->phase == DSD_CALL_PHASE_ACTIVE, test_case, result, "call active");
    rc |= edacs_expect(call->kind == want.kind, test_case, result, "kind");
    rc |= edacs_expect(call->ota_target_id == want.target && call->policy_target_id == want.target, test_case, result,
                       "target");
    rc |= edacs_expect(call->ota_source_id == (uint64_t)edacs_identity_source(ea), test_case, result, "source");
    rc |= edacs_expect((call->service_options & classes) == want.class_flag, test_case, result, "call class");
    rc |= edacs_expect(strcmp(call->target_text, want.text) == 0, test_case, result, "target text");
    return rc;
}

/* One call after another on one channel from one radio, the first still active or lost to a fade moments ago. */
static int
edacs_run_call_identity_case(int ea, edacs_identity_call first, edacs_identity_call second, int faded) {
    char name[96];
    DSD_SNPRINTF(name, sizeof name, "identity-%s-%s-then-%s%s", ea ? "ea" : "standard",
                 edacs_identity_call_want(ea, first).name, edacs_identity_call_want(ea, second).name,
                 faded ? "-after-fade" : "");
    edacs_setup_identity_fixture(ea);
    dsd_call_snapshot before = {0};
    dsd_call_snapshot after = {0};
    int rc = 0;
    edacs_send_identity_call(ea, first);
    rc |= edacs_expect(dsd_call_state_get(&g_state, 0U, &before) > 0, name, "first", "call exists");
    rc |= edacs_expect_identity_call(ea, first, &before, name, "first");
    if (faded) {
        rc |= edacs_expect(dsd_call_state_end_ex(&g_state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS) == 1, name, "first",
                           "call lost");
    }
    edacs_send_identity_call(ea, second);
    rc |= edacs_expect(dsd_call_state_get(&g_state, 0U, &after) > 0, name, "second", "call exists");
    rc |= edacs_expect_identity_call(ea, second, &after, name, "second");
    const int same_call = first == second;
    rc |= edacs_expect((after.epoch == before.epoch) == (same_call && !faded), name, "second",
                       "only a repeat continues the active call");
    rc |= edacs_expect((dsd_call_snapshot_transmission(&after) == dsd_call_snapshot_transmission(&before)) == same_call,
                       name, "second", "only a repeat is the same transmission");
    return rc;
}

/* Issue #1009: a grant's message states its call type and target in full, so another type or target on the channel is
   another call, whichever comes first and whether the first is active or was just lost; a repeat is the same call. */
static int
edacs_run_call_identity_cases(void) {
    int rc = 0;
    for (int ea = 0; ea <= 1; ea++) {
        for (int first = 0; first < EDACS_CALL_COUNT; first++) {
            for (int second = 0; second < EDACS_CALL_COUNT; second++) {
                rc |= edacs_run_call_identity_case(ea, (edacs_identity_call)first, (edacs_identity_call)second, 0);
                rc |= edacs_run_call_identity_case(ea, (edacs_identity_call)first, (edacs_identity_call)second, 1);
            }
        }
    }

    /* A standard group update names no source: it repeats the group call, which keeps the one it knows. */
    dsd_call_snapshot before = {0};
    dsd_call_snapshot after = {0};
    edacs_setup_identity_fixture(0);
    edacs_send_identity_call(0, EDACS_CALL_GROUP);
    (void)dsd_call_state_get(&g_state, 0U, &before);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_msg1(3, 9, 321, 0), 0U);
    (void)dsd_call_state_get(&g_state, 0U, &after);
    rc |= edacs_expect(after.epoch == before.epoch && after.ota_source_id == 1234U, "identity-group-update", "state",
                       "an update with no source continues the call");

    /* Nor does an update to group 0 name a source: 0 names its call all the same, so a repeat heals a fade. */
    edacs_setup_identity_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_msg1(3, 9, 0, 0), 0U);
    (void)dsd_call_state_get(&g_state, 0U, &before);
    (void)dsd_call_state_end_ex(&g_state, 0U, 0.0, DSD_CALL_END_SYNC_LOSS);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_msg1(3, 9, 0, 0), 0U);
    (void)dsd_call_state_get(&g_state, 0U, &after);
    rc |= edacs_expect(after.epoch != before.epoch
                           && dsd_call_snapshot_transmission(&after) == dsd_call_snapshot_transmission(&before),
                       "identity-group-0-update-fade", "state", "a repeated update heals the fade");

    /* The vocoder's media mark carries no grant's metadata: it continues the all-call it is heard on. */
    edacs_setup_identity_fixture(0);
    edacs_send_identity_call(0, EDACS_CALL_ALL_CALL);
    (void)dsd_call_state_get(&g_state, 0U, &before);
    const dsd_call_observation media = {.protocol = DSD_SYNC_PROVOICE_POS, .slot = 0U, .kind = DSD_CALL_KIND_VOICE};
    rc |= edacs_expect(dsd_call_state_observe(&g_state, &media, DSD_CALL_BOUNDARY_CONTINUE) == 0,
                       "identity-all-call-media", "state", "a media mark continues the all-call");
    (void)dsd_call_state_get(&g_state, 0U, &after);
    rc |= edacs_expect(after.epoch == before.epoch, "identity-all-call-media", "state", "one epoch");
    rc |= edacs_expect_identity_call(0, EDACS_CALL_ALL_CALL, &after, "identity-all-call-media", "state");

    /* What the merge did to the listener: an all-call after a private call on the held radio played under that Hold. */
    edacs_setup_identity_fixture(0);
    edacs_send_identity_call(0, EDACS_CALL_PRIVATE);
    edacs_send_identity_call(0, EDACS_CALL_ALL_CALL);
    (void)dsd_call_state_get(&g_state, 0U, &after);
    g_state.tg_hold = 4321U;
    int muted = -1;
    rc |= edacs_expect(dsd_audio_group_gate_mono(&g_opts, &g_state, (unsigned long)after.ota_target_id, 0, &muted) == 0
                           && muted == 1,
                       "identity-all-call-hold", "audio", "a Hold on the earlier callee mutes the all-call");
    g_state.tg_hold = 0U;
    return rc;
}

/* The audio and recording verdicts on the all-call just tuned. */
static int
edacs_expect_all_call_media(const char* test_case, const char* result, int plays, int records) {
    int muted = -1;
    int record = -1;
    int rc = 0;
    rc |= edacs_expect(dsd_audio_group_gate_mono(&g_opts, &g_state, 0UL, 0, &muted) == 0 && muted == !plays, test_case,
                       result, plays ? "the all-call plays" : "the all-call is muted");
    rc |= edacs_expect(dsd_audio_record_policy_gate_slot(&g_opts, &g_state, 0, &record) == 0 && record == records,
                       test_case, result, records ? "the all-call is recorded" : "the all-call is not recorded");
    return rc;
}

/* An allow list (-W) admits an all-call, which names no talkgroup, so it plays and records it too. What else can
   silence it still does, set here once the call is on: a Hold, a blocking row for 0, its radio's row. */
static int
edacs_run_allow_list_all_call_cases(void) {
    int rc = 0;
    for (int ea = 0; ea <= 1; ea++) {
        const char* name = ea ? "allow-list-all-call-ea" : "allow-list-all-call-standard";
        const uint32_t source = (uint32_t)edacs_identity_source(ea);
        for (int restriction = 0; restriction < 5; restriction++) {
            edacs_setup_identity_fixture(ea);
            g_opts.trunk_use_allow_list = 1;
            edacs_send_identity_call(ea, EDACS_CALL_ALL_CALL);
            rc |= edacs_expect(g_vc_tune_count == 1, name, "tune", "the all-call is tuned");
            rc |= edacs_expect_all_call_media(name, "unrestricted", 1, 1);
            if (restriction == 1) {
                g_state.tg_hold = 999U;
                rc |= edacs_expect_all_call_media(name, "hold", 0, 0);
                g_state.tg_hold = 0U;
            } else if (restriction == 2) {
                rc |= edacs_expect(dsd_tg_policy_set_mode(&g_state, 0U, 0U, "B") == 0, name, "row-0", "row added");
                rc |= edacs_expect_all_call_media(name, "row-0", 0, 0);
            } else if (restriction == 3) {
                rc |= edacs_expect(dsd_test_install_radio_policy(&g_state, source, "B", 0, 0, 0) == 0, name, "radio",
                                   "radio list");
                rc |= edacs_expect_all_call_media(name, "blocked-radio", 0, 0);
            } else if (restriction == 4) {
                rc |= edacs_expect(dsd_test_install_radio_policy(&g_state, source, "A", 1, 0, 1) == 0, name, "radio",
                                   "radio list");
                rc |= edacs_expect_all_call_media(name, "record-off-radio", 1, 0);
            }
        }
        /* The exception is the all-call's alone: a group call to group 0 with no row is refused by the list. */
        edacs_setup_identity_fixture(ea);
        edacs_send_identity_call(ea, EDACS_CALL_GROUP_ZERO);
        g_opts.trunk_use_allow_list = 1;
        rc |= edacs_expect_all_call_media(name, "group-0", 0, 0);
    }
    return rc;
}

/* A test call is the site checking its equipment: no radio calls and nobody speaks. Each message form shows the channel
   as busy, tunes nothing, leaves the call on the channel alone and publishes no voice grant (three forms published one
   on LCN 0, the fourth was tuned). */
static int
edacs_run_test_call_cases(void) {
    static const char* const names[] = {"test-call-standard-assignment", "test-call-standard-update",
                                        "test-call-ea-assignment"};
    int rc = 0;
    for (int form = 0; form < 3; form++) {
        const int ea = form == 2;
        edacs_setup_identity_fixture(ea);
        edacs_send_identity_call(ea, EDACS_CALL_PRIVATE);
        dsd_call_snapshot before = {0};
        dsd_call_snapshot after = {0};
        (void)dsd_call_state_get(&g_state, 0U, &before);
        rc |= edacs_expect(g_vc_tune_count == 1, names[form], "before", "the private call is tuned");
        if (form == 0) {
            edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_individual_msg1(9, 0, 1), 0U);
        } else if (form == 1) {
            edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_individual_msg1(3, 9, 0), 0U);
        } else {
            edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_icall_msg1(0), edacs_extended_icall_msg2(9, 0));
        }
        (void)dsd_call_state_get(&g_state, 0U, &after);
        rc |= edacs_expect(g_vc_tune_count == 1, names[form], "after", "the test call is not tuned");
        rc |= edacs_expect(after.epoch == before.epoch && after.revision == before.revision, names[form], "after",
                           "the call on the channel is left alone");
        rc |= edacs_expect_recent(9, DSD_CALL_KIND_DATA, 0U, 0U, 0U, names[form], "after");
        dsd_recent_activity_snapshot recent = {0};
        rc |= edacs_expect(dsd_recent_activity_copy_snapshot(&g_state, &recent) > 0
                               && recent.entries[0].notice[0] == '\0',
                           names[form], "after", "no grant on LCN 0");
    }

    /* A group update to group 0 names no source, so its parties are 0 and 0 too: a call, not a test. */
    edacs_setup_identity_fixture(0);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_channel_update_msg1(3, 9, 0, 0), 0U);
    rc |= edacs_expect(g_vc_tune_count == 1, "test-call-group-0-update", "state", "a group 0 update is tuned");
    return rc;
}

/* No recent-activity row on any channel, and no tune: what an assignment carrying a status LCN must leave. */
static int
edacs_expect_no_recent(const char* test_case) {
    dsd_recent_activity_snapshot recent = {0};
    const int have = dsd_recent_activity_copy_snapshot(&g_state, &recent) > 0;
    int rc = 0;
    for (int i = 0; i < DSD_RECENT_ACTIVITY_COUNT; i++) {
        if (have && recent.entries[i].notice[0] != '\0') {
            DSD_FPRINTF(stderr, "FAIL case=%s row=%d notice=\"%s\"\n", test_case, i, recent.entries[i].notice);
            rc = 1;
        }
    }
    rc |= edacs_expect(g_vc_tune_count == 0, test_case, "state", "status LCN tuned nothing");
    return rc;
}

/* An assignment whose LCN field holds a status (26-31: reserved, convert to callee, queued, system busy, denied; the
 * decoder's own reserved-LCN table, edacs_lcn_status_string()) names no channel: nothing was granted, so no
 * recent-activity row stands for it, voice or data, standard or extended addressing (regression: main published LCNs
 * 26-30 as grants on a 0 Hz channel). */
static int
edacs_run_status_lcn_cases(void) {
    int rc = 0;
    char name[64];
    for (int lcn = 26; lcn <= 31; lcn++) {
        edacs_setup_state_fixture(0);
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_group_msg1(2, lcn, 321, 1234),
                                  edacs_standard_group_msg2(1234));
        DSD_SNPRINTF(name, sizeof(name), "standard-group-status-lcn-%d", lcn);
        rc |= edacs_expect_no_recent(name);

        edacs_setup_state_fixture(0);
        edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_data_msg1(0, lcn, 777, 0),
                                  edacs_standard_data_msg2(5));
        DSD_SNPRINTF(name, sizeof(name), "standard-data-status-lcn-%d", lcn);
        rc |= edacs_expect_no_recent(name);

        edacs_setup_state_fixture(1);
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_group_msg1(0x3, lcn, 0x2222),
                                  edacs_extended_group_msg2(0x45678, 0, 1));
        DSD_SNPRINTF(name, sizeof(name), "extended-group-status-lcn-%d", lcn);
        rc |= edacs_expect_no_recent(name);

        edacs_setup_state_fixture(1);
        edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_icall_msg1(654321),
                                  edacs_extended_icall_msg2(lcn, 45678));
        DSD_SNPRINTF(name, sizeof(name), "extended-icall-status-lcn-%d", lcn);
        rc |= edacs_expect_no_recent(name);
    }
    return rc;
}

static int
edacs_run_extended_state_cases(void) {
    int rc = 0;

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_system_info_msg1(0x4567), 9);
    rc |= edacs_expect(g_state.edacs_sys_id == 0x4567, "extended-system-info", "state", "tracked system id");
    rc |= edacs_expect(g_state.edacs_cc_lcn == 9, "extended-system-info", "state", "tracked CC LCN");
    rc |= edacs_expect(g_state.p25_cc_freq == 854012500L && g_state.trunk_cc_freq == 854012500L, "extended-system-info",
                       "state", "updated CC frequency from LCN map");

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_site_id_msg1(0xA5, 0x34), 0);
    rc |= edacs_expect(g_state.edacs_site_id == 0xA5, "extended-site-id", "state", "tracked site id");
    rc |= edacs_expect(g_state.edacs_area_code == 0x34, "extended-site-id", "state", "tracked area code");

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_test_call_msg1(4, 9), 0);
    rc |= edacs_expect_recent_only(9, DSD_CALL_KIND_DATA, 0U, 0U, 0U, "extended-test-call");

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, 0x12ULL << 23U, edacs_extended_channel_assignment_msg2(4, 0xABCDE));
    rc |= edacs_expect_recent_only(4, DSD_CALL_KIND_DATA, 0U, 0xABCDEU, 0U, "extended-channel-assignment");

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_all_call_msg1(4, 1, 1), 0xBCDEF);
    rc |= edacs_expect_recent_only(4, DSD_CALL_KIND_GROUP_VOICE, 0U, 0xBCDEFU,
                                   EDACS_IS_VOICE | EDACS_IS_ALL_CALL | EDACS_IS_DIGITAL, "extended-all-call");

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_group_update_msg1(0x6, 5, 0x3456, 1),
                              edacs_extended_group_msg2(0x45678, 1, 1));
    rc |= edacs_expect_recent_only(5, DSD_CALL_KIND_GROUP_VOICE, 0x3456U, 0x45678U,
                                   EDACS_IS_VOICE | EDACS_IS_GROUP | EDACS_IS_EMERGENCY,
                                   "extended-analog-group-emergency-update");

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_group_msg1(0x3, 0, 0x2222),
                              edacs_extended_group_msg2(0, 0, 1));
    rc |=
        edacs_expect_recent_only(0, DSD_CALL_KIND_GROUP_VOICE, 0x2222U, 0U,
                                 EDACS_IS_VOICE | EDACS_IS_GROUP | EDACS_IS_DIGITAL, "extended-zero-lcn-source-group");

    edacs_setup_state_fixture(1);
    g_state.edacs_sys_id = 0x1111;
    g_state.edacs_cc_lcn = 6;
    g_state.p25_cc_freq = 852512500L;
    g_state.trunk_cc_freq = 852512500L;
    edacs_process_valid_frame(&g_opts, &g_state, edacs_extended_system_info_msg1(0x7777), 0);
    rc |= edacs_expect(g_state.edacs_sys_id == 0x1111, "extended-system-info-zero-lcn", "state",
                       "zero LCN preserved previous system id");
    rc |= edacs_expect(g_state.edacs_cc_lcn == 6, "extended-system-info-zero-lcn", "state",
                       "zero LCN preserved previous CC LCN");
    rc |= edacs_expect(g_state.p25_cc_freq == 852512500L && g_state.trunk_cc_freq == 852512500L,
                       "extended-system-info-zero-lcn", "state", "zero LCN preserved CC frequencies");

    return rc;
}

static int
edacs_run_helper_contract_cases(void) {
    int rc = 0;
    static dsd_state state;
    static dsd_opts volume_opts;
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(&volume_opts, 0, sizeof(volume_opts));

    rc |= edacs_expect(strcmp(edacs_lcn_status_string(26), "[Reserved LCN Status]") == 0, "helpers", "lcn-status",
                       "reserved status label");
    rc |= edacs_expect(strcmp(edacs_lcn_status_string(28), "[Convert To Callee]") == 0, "helpers", "lcn-status",
                       "convert-to-callee label");
    rc |= edacs_expect(strcmp(edacs_lcn_status_string(31), "[Call Denied]") == 0, "helpers", "lcn-status",
                       "call-denied label");
    rc |= edacs_expect(edacs_lcn_status_string(12)[0] == '\0', "helpers", "lcn-status",
                       "ordinary LCN has no status label");

    volume_opts.input_volume_multiplier = 0;
    rc |= edacs_expect(edacs_apply_input_volume(&volume_opts, 1234) == 1234, "helpers", "input-volume",
                       "disabled multiplier preserves sample");
    volume_opts.input_volume_multiplier = 3;
    rc |= edacs_expect(edacs_apply_input_volume(&volume_opts, 12000) == 32767, "helpers", "input-volume",
                       "positive multiplier clamps high");
    volume_opts.input_volume_multiplier = 4;
    rc |= edacs_expect(edacs_apply_input_volume(&volume_opts, -12000) == -32768, "helpers", "input-volume",
                       "positive multiplier clamps low");
    volume_opts.input_volume_multiplier = 2;
    rc |= edacs_expect(edacs_apply_input_volume(&volume_opts, 1000) == 2000, "helpers", "input-volume",
                       "positive multiplier scales in range");

    const unsigned long long int frame_a = 0x00F0F0F0F0ULL;
    const unsigned long long int frame_b_inverted = (~0x00F0F0F0F1ULL) & 0xFFFFFFFFFFULL;
    const unsigned long long int frame_c = 0x00F0F0F0F0ULL;
    rc |= edacs_expect(edacs_vote_frames(frame_a, frame_b_inverted, frame_c) == frame_a, "helpers", "vote",
                       "majority vote repairs inverted copy bit");

    rc |= edacs_expect(edacs_update_squelch_count(1.0, 2.0, 5) == 4, "helpers", "squelch",
                       "below-squelch decrements countdown");
    rc |= edacs_expect(edacs_update_squelch_count(3.0, 2.0, 1) == 5, "helpers", "squelch",
                       "above-squelch resets countdown");

    rc |= edacs_expect(edacs_should_release_voice(0xAAAAAAAAAAAAAAAAULL, 0, time(NULL), 20.0) == 1, "helpers",
                       "release", "dotting sequence releases voice");
    rc |= edacs_expect(edacs_should_release_voice(0x0000000000000000ULL, 0, time(NULL), 20.0) == 0, "helpers",
                       "release", "non-dotting with squelch enabled stays active");
    rc |= edacs_expect(edacs_should_release_voice(0x0000000000000000ULL, 1, time(NULL) - 30, 20.0) == 1, "helpers",
                       "release", "disabled-squelch watchdog releases voice");

    edacs_update_lcn_count(&state, 5);
    rc |= edacs_expect(state.edacs_lcn_count == 5, "helpers", "lcn-count", "valid LCN raises count");
    edacs_update_lcn_count(&state, 31);
    rc |= edacs_expect(state.edacs_lcn_count == 5, "helpers", "lcn-count", "reserved status LCN does not raise count");
    edacs_update_lcn_count(&state, 4);
    rc |= edacs_expect(state.edacs_lcn_count == 5, "helpers", "lcn-count", "lower LCN preserves count");

    static const unsigned long long int words[6] = {
        0x0123456789ULL, 0x0FEDCBA987ULL, 0x055AA55AA5ULL, 0x0AA55AA55AULL, 0x0000000000ULL, 0x0FFFFFFFFFULL,
    };
    int edacs_bit[241];
    DSD_MEMSET(edacs_bit, 0, sizeof(edacs_bit));
    for (size_t word = 0U; word < 6U; word++) {
        for (int bit = 0; bit < 40; bit++) {
            edacs_bit[(word * 40U) + (size_t)bit] = (int)((words[word] >> (39 - bit)) & 1ULL);
        }
    }

    unsigned long long int fr_1 = 0ULL;
    unsigned long long int fr_2 = 0ULL;
    unsigned long long int fr_3 = 0ULL;
    unsigned long long int fr_4 = 0ULL;
    unsigned long long int fr_5 = 0ULL;
    unsigned long long int fr_6 = 0ULL;
    edacs_build_raw_frames(edacs_bit, &fr_1, &fr_2, &fr_3, &fr_4, &fr_5, &fr_6);
    rc |= edacs_expect(fr_1 == words[0], "helpers", "raw-frame-build", "first raw frame packed from bits");
    rc |= edacs_expect(fr_2 == words[1], "helpers", "raw-frame-build", "second raw frame packed from bits");
    rc |= edacs_expect(fr_3 == words[2], "helpers", "raw-frame-build", "third raw frame packed from bits");
    rc |= edacs_expect(fr_4 == words[3], "helpers", "raw-frame-build", "fourth raw frame packed from bits");
    rc |= edacs_expect(fr_5 == words[4], "helpers", "raw-frame-build", "fifth raw frame packed from bits");
    rc |= edacs_expect(fr_6 == words[5], "helpers", "raw-frame-build", "sixth raw frame packed from bits");

    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    static int dibit_buf[900256];
    static int payload_buf[900256];
    DSD_MEMSET(dibit_buf, 0, sizeof(dibit_buf));
    DSD_MEMSET(payload_buf, 0, sizeof(payload_buf));
    state.dibit_buf = dibit_buf;
    state.dmr_payload_buf = payload_buf;
    state.synctype = DSD_SYNC_EDACS_POS;
    state.center = 0;
    state.dibit_buf_p = state.dibit_buf;
    state.dmr_payload_p = state.dmr_payload_buf;
    static short analog[960];
    unsigned long long int expected_sr = 0ULL;
    for (int sample = 0; sample < 960; sample++) {
        analog[sample] = 0;
    }
    for (int bit = 0; bit < 192; bit++) {
        const int value = (bit % 3) == 0 ? 700 : -700;
        analog[bit * 5] = (short)value;
        expected_sr = (expected_sr << 1U) | (unsigned long long int)(value > state.center ? 0U : 1U);
    }

    const unsigned long long int sr = edacs_build_symbol_register(&opts, &state, analog);
    rc |= edacs_expect(sr == expected_sr, "helpers", "symbol-register", "register packed digitized analog symbols");
    rc |= edacs_expect(state.dibit_buf_p == state.dibit_buf + 192, "helpers", "symbol-register",
                       "digitizer advanced dibit buffer once per symbol");
    for (int bit = 0; bit < 192; bit++) {
        const int want_stored_dibit = analog[bit * 5] > state.center ? 1 : 3;
        rc |= edacs_expect(state.dibit_buf[bit] == want_stored_dibit, "helpers", "symbol-register",
                           "stored two-level EDACS dibit");
    }
    rc |= edacs_expect(edacs_build_symbol_register(NULL, &state, analog) == 0ULL, "helpers", "symbol-register",
                       "null opts guard returns zero");

    state.dibit_buf_p = state.dibit_buf + 900001;
    state.dmr_payload_p = state.dmr_payload_buf + 900005;
    edacs_reset_digitize_overflow(&state);
    rc |= edacs_expect(state.dibit_buf_p == state.dibit_buf + 200, "helpers", "overflow-reset",
                       "large dibit pointer reset to guard offset");
    rc |= edacs_expect(state.dmr_payload_p == state.dmr_payload_buf + 200, "helpers", "overflow-reset",
                       "large payload pointer reset to guard offset");
    state.dibit_buf_p = state.dibit_buf + 199;
    state.dmr_payload_p = state.dmr_payload_buf + 199;
    edacs_reset_digitize_overflow(&state);
    rc |= edacs_expect(state.dibit_buf_p == state.dibit_buf + 199, "helpers", "overflow-reset",
                       "in-range dibit pointer preserved");
    rc |= edacs_expect(state.dmr_payload_p == state.dmr_payload_buf + 199, "helpers", "overflow-reset",
                       "in-range payload pointer preserved");

    return rc;
}

static int
edacs_run_analog_loop_helper_cases(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static short analog1[960];
    static short analog2[960];
    static short analog3[960];
    double pwr = -1.0;
    static int tcp_ctx_token;
    tcp_ctx_token = 0xEAA5;

    edacs_reset_audio_hook_state();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    DSD_MEMSET(analog1, 0, sizeof(analog1));
    DSD_MEMSET(analog2, 0, sizeof(analog2));
    DSD_MEMSET(analog3, 0, sizeof(analog3));
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.input_volume_multiplier = 2;
    opts.tcp_in_ctx = (tcp_input_ctx*)&tcp_ctx_token;
    edacs_install_net_audio_hooks();

    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, NULL, analog1, analog2, analog3, &pwr) == 1,
                       "analog-helpers", "tcp-collect", "TCP triplet collection succeeded");
    rc |= edacs_expect(g_tcp_read_count == 2880, "analog-helpers", "tcp-collect", "TCP read exactly three blocks");
    rc |= edacs_expect(g_tcp_close_count == 0, "analog-helpers", "tcp-collect", "TCP success did not close input");
    rc |= edacs_expect(analog1[0] == 2000 && analog1[959] == 3918 && analog2[0] == 3920 && analog3[959] == 7758,
                       "analog-helpers", "tcp-collect", "TCP samples preserved block ordering and volume scaling");
    rc |= edacs_expect(pwr > 0.0, "analog-helpers", "tcp-collect", "TCP collection updated power");

    edacs_reset_audio_hook_state();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_UDP;
    edacs_install_net_audio_hooks();
    pwr = -1.0;
    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, NULL, analog1, analog2, analog3, &pwr) == 1,
                       "analog-helpers", "udp-collect", "UDP triplet collection succeeded");
    rc |= edacs_expect(g_udp_read_count == 2880, "analog-helpers", "udp-collect", "UDP read exactly three blocks");
    rc |= edacs_expect(analog1[0] == 2000 && analog1[1] == 2001 && analog2[0] == 2960, "analog-helpers", "udp-collect",
                       "UDP samples preserve block ordering");
    rc |= edacs_expect(pwr > 0.0, "analog-helpers", "udp-collect", "UDP collection updated power");

    edacs_reset_audio_hook_state();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_UDP;
    g_udp_fail_every = 4;
    edacs_install_net_audio_hooks();
    pwr = -1.0;
    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, NULL, analog1, analog2, analog3, &pwr) == 0,
                       "analog-helpers", "udp-stop", "stopped UDP input is rejected");
    rc |= edacs_expect(g_udp_read_count == 1 && dsd_exitflag_load() != 0, "analog-helpers", "udp-stop",
                       "stopped UDP input requests shutdown immediately");

    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    for (size_t i = 0; i < 960U; i++) {
        analog1[i] = 111;
        analog2[i] = 222;
        analog3[i] = 333;
    }
    opts.audio_in_type = AUDIO_IN_WAV;
    pwr = -1.0;
    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, NULL, analog1, analog2, analog3, &pwr) == 0,
                       "analog-helpers", "unsupported-input", "unsupported input is rejected");
    rc |= edacs_expect(analog1[0] == 111 && analog2[0] == 222 && analog3[0] == 333 && pwr == -1.0, "analog-helpers",
                       "unsupported-input", "rejected input leaves outputs unchanged");

#ifdef USE_RADIO
    edacs_reset_audio_hook_state();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_volume_multiplier = 2;
    state.rtl_ctx = (struct RtlSdrContext*)&tcp_ctx_token;
    edacs_install_rtl_stream_hooks();
    pwr = -1.0;
    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, NULL, analog1, analog2, analog3, &pwr) == 1,
                       "analog-helpers", "rtl-collect", "RTL triplet collection succeeded");
    rc |= edacs_expect(g_rtl_read_count == 2880, "analog-helpers", "rtl-collect", "RTL read exactly three blocks");
    rc |= edacs_expect(g_rtl_return_pwr_count == 1 && pwr == 77.25, "analog-helpers", "rtl-collect",
                       "RTL collection used squelch power hook");
    rc |= edacs_expect(analog1[0] == 100 && analog2[0] == 1060 && analog3[959] == 2979, "analog-helpers", "rtl-collect",
                       "RTL samples preserved block ordering, with no volume trim on the FSK output");
    /* The FSK discriminator output peaks near +/-30000, which fits int16: the volume trim (2 here) used to double it
       and clip the upper half of the waveform before the analog audio chain saw it (issue #616). */
    edacs_reset_audio_hook_state();
    g_rtl_read_value = 30000.0f;
    edacs_install_rtl_stream_hooks();
    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, NULL, analog1, analog2, analog3, &pwr) == 1,
                       "analog-helpers", "rtl-unclipped", "RTL triplet collection succeeded");
    rc |= edacs_expect(analog1[0] == 30000 && analog2[480] == 30000 && analog3[959] == 30000, "analog-helpers",
                       "rtl-unclipped", "an FSK peak near full scale reaches the chain unclipped");
    g_rtl_read_value = 0.0f;
#endif

    static short wav_src[960];
    static short wav_out[320];
    for (int i = 0; i < 960; i++) {
        wav_src[i] = (short)i;
    }
    DSD_MEMSET(wav_out, 0, sizeof(wav_out));
    rc |= edacs_expect(edacs_build_static_wav_block(wav_src, wav_out, 320U) == 0, "analog-helpers", "static-wav",
                       "static WAV downsample helper accepted full output");
    rc |= edacs_expect(wav_out[0] == 0 && wav_out[1] == 0 && wav_out[2] == 6 && wav_out[3] == 6 && wav_out[318] == 954
                           && wav_out[319] == 954,
                       "analog-helpers", "static-wav", "static WAV helper picked every sixth sample as stereo");
    wav_out[0] = -123;
    rc |= edacs_expect(edacs_build_static_wav_block(wav_src, wav_out, 319U) == -1 && wav_out[0] == -123,
                       "analog-helpers", "static-wav", "short output buffer is rejected without mutation");

    rc |= edacs_expect(edacs_no_sql_watchdog_window(0.5) == 20.0, "analog-helpers", "watchdog",
                       "No-SQL watchdog clamps low hangtime");
    rc |= edacs_expect(edacs_no_sql_watchdog_window(4.5) == 45.0, "analog-helpers", "watchdog",
                       "No-SQL watchdog preserves midrange hangtime");
    rc |= edacs_expect(edacs_no_sql_watchdog_window(8.0) == 60.0, "analog-helpers", "watchdog",
                       "No-SQL watchdog clamps high hangtime");
    rc |= edacs_expect(edacs_should_release_voice(0x0000000000000000ULL, 1, time(NULL) - 5, 20.0) == 0,
                       "analog-helpers", "watchdog", "No-SQL watchdog does not release before window");

    static short out1[960];
    static short out2[960];
    static short out3[960];
    for (int i = 0; i < 960; i++) {
        out1[i] = (short)(11 + i);
        out2[i] = (short)(22 + i);
        out3[i] = (short)(33 + i);
    }

    edacs_reset_audio_hook_state();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_out = 1;
    opts.audio_out_type = 8;
    opts.slot1_on = 1;
    edacs_install_udp_output_hooks();
    edacs_emit_analog_audio(&opts, &state, out1, out2, out3, 1);
    rc |= edacs_expect(g_udp_blast_count == 3, "analog-helpers", "udp-output", "UDP output emitted three blocks");
    rc |= edacs_expect(g_udp_blast_bytes[0] == 1920U && g_udp_blast_bytes[1] == 1920U && g_udp_blast_bytes[2] == 1920U,
                       "analog-helpers", "udp-output", "UDP output emitted 960 short samples per block");
    rc |= edacs_expect(g_udp_blast_first[0] == 11 && g_udp_blast_first[1] == 22 && g_udp_blast_first[2] == 33,
                       "analog-helpers", "udp-output", "UDP output preserved block order");

    char raw_path[] = "dsdneo_edacs_raw_XXXXXX";
    int raw_fd = dsd_mkstemp(raw_path);
    if (raw_fd < 0) {
        rc |= edacs_expect(0, "analog-helpers", "raw-output", "created temporary raw output");
    } else {
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.audio_out_type = 1;
        opts.audio_out = 1;
        opts.floating_point = 0;
        opts.slot1_on = 1;
        opts.audio_out_fd = raw_fd;
        edacs_emit_analog_audio(&opts, &state, out1, out2, out3, 1);
        dsd_stat_t st;
        DSD_MEMSET(&st, 0, sizeof(st));
        rc |= edacs_expect(dsd_fstat(raw_fd, &st) == 0 && (long long)st.st_size == 5760LL, "analog-helpers",
                           "raw-output", "raw fd output wrote three 960-sample blocks");
        (void)dsd_close(raw_fd);
        FILE* fp = fopen(raw_path, "rb");
        if (fp == NULL) {
            rc |= edacs_expect(0, "analog-helpers", "raw-output", "reopened raw output for verification");
        } else {
            short first1 = 0;
            short first2 = 0;
            short first3 = 0;
            rc |= edacs_expect(fread(&first1, sizeof(first1), 1U, fp) == 1U, "analog-helpers", "raw-output",
                               "read first raw block sample");
            rc |= edacs_expect(fseek(fp, (long)(960U * sizeof(short)), SEEK_SET) == 0
                                   && fread(&first2, sizeof(first2), 1U, fp) == 1U,
                               "analog-helpers", "raw-output", "read second raw block sample");
            rc |= edacs_expect(fseek(fp, (long)(1920U * sizeof(short)), SEEK_SET) == 0
                                   && fread(&first3, sizeof(first3), 1U, fp) == 1U,
                               "analog-helpers", "raw-output", "read third raw block sample");
            rc |= edacs_expect(first1 == 11 && first2 == 22 && first3 == 33, "analog-helpers", "raw-output",
                               "raw fd output preserved block order");
            (void)fclose(fp);
        }
        (void)remove(raw_path);
    }

    edacs_reset_audio_hook_state();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.tcp_in_ctx = (tcp_input_ctx*)&tcp_ctx_token;
    g_tcp_fail_at = 5;
    edacs_install_net_audio_hooks();
    pwr = 123.0;
    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, NULL, analog1, analog2, analog3, &pwr) == 0,
                       "analog-helpers", "tcp-cleanup", "TCP read failure aborts collection");
    rc |= edacs_expect(g_tcp_read_count == 6 && g_tcp_close_count == 1 && opts.tcp_in_ctx == NULL, "analog-helpers",
                       "tcp-cleanup", "TCP read failure closes and clears input context");
    rc |=
        edacs_expect(dsd_exitflag_load() == 1, "analog-helpers", "tcp-cleanup", "TCP read failure requested shutdown");

#ifdef USE_RADIO
    edacs_reset_audio_hook_state();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_volume_multiplier = 1;
    state.rtl_ctx = (struct RtlSdrContext*)&tcp_ctx_token;
    g_rtl_fail_at = 3;
    edacs_install_rtl_stream_hooks();
    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, NULL, analog1, analog2, analog3, &pwr) == 0,
                       "analog-helpers", "rtl-cleanup", "RTL read failure aborts collection");
    rc |= edacs_expect(g_rtl_read_count == 4 && dsd_exitflag_load() == 1, "analog-helpers", "rtl-cleanup",
                       "RTL read failure requested shutdown after bounded reads");
#endif

    edacs_reset_audio_hook_state();
    return rc;
}

/* Analog voice never passes the vocoder output gates, so EDACS applies the
 * talkgroup policy at its own output: a blocked call is neither played nor
 * recorded, an allowed one is both. Recording only unknown talkgroups (issue
 * #708), a listed one plays but is not recorded and an unlisted one is both. */
static int
test_edacs_analog_media_honors_talkgroup_policy(void) {
    static dsd_opts opts;
    static dsd_state state;
    static short analog1[960];
    static short analog2[960];
    static short analog3[960];
    for (int i = 0; i < 960; i++) {
        analog1[i] = (short)(11 + i);
        analog2[i] = (short)(22 + i);
        analog3[i] = (short)(33 + i);
    }
    int rc = 0;
    /* 0 a blocked row, 1 a listed row recording only unknown talkgroups, 2 no row recording only unknown talkgroups,
       3 no row. */
    for (int policy = 0; policy < 4; ++policy) {
        const int blocked = policy == 0;
        const int recorded = policy >= 2;
        edacs_reset_audio_hook_state();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.audio_out = 1;
        opts.audio_out_type = 8;
        opts.slot1_on = 1;
        opts.record_unknown_only = policy == 1 || policy == 2;
        edacs_install_udp_output_hooks();
        const dsd_call_observation call = {.protocol = DSD_SYNC_EDACS_POS,
                                           .slot = 0U,
                                           .kind = DSD_CALL_KIND_GROUP_VOICE,
                                           .ota_target_id = 321U,
                                           .policy_target_id = 321U,
                                           .ota_source_id = 1234U};
        rc |= edacs_expect(dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1, "analog-policy", "call",
                           "seeded the analog call");
        if (blocked) {
            rc |= edacs_expect(dsd_tg_policy_set_mode(&state, 321, 321, "B") == 0, "analog-policy", "row",
                               "blocked the analog talkgroup");
        } else if (policy == 1) {
            rc |= edacs_expect(dsd_tg_policy_set_mode(&state, 321, 321, "A") == 0, "analog-policy", "row",
                               "listed the analog talkgroup");
        }
        edacs_emit_analog_audio(&opts, &state, analog1, analog2, analog3, 1);
        rc |= edacs_expect(g_udp_blast_count == (blocked ? 0 : 3), "analog-policy", "audio",
                           blocked ? "blocked analog call is not played" : "allowed analog call plays");

        char wav_path[] = "dsdneo_edacs_policy_wav_XXXXXX";
        const int wav_fd = dsd_mkstemp(wav_path);
        if (wav_fd < 0) {
            rc |= edacs_expect(0, "analog-policy", "wav", "created temporary wav");
            dsd_state_ext_free_all(&state);
            continue;
        }
        (void)dsd_close(wav_fd);
        SF_INFO info;
        DSD_MEMSET(&info, 0, sizeof(info));
        info.samplerate = 48000;
        info.channels = 1;
        info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
        opts.wav_out_f = sf_open(wav_path, SFM_WRITE, &info);
        opts.dmr_stereo_wav = 1;
        rc |= edacs_expect(opts.wav_out_f != NULL, "analog-policy", "wav", "opened temporary wav");
        if (opts.wav_out_f != NULL) {
            edacs_write_analog_wav(&opts, &state, analog1, analog2, analog3);
            sf_close(opts.wav_out_f);
            opts.wav_out_f = NULL;
            DSD_MEMSET(&info, 0, sizeof(info));
            SNDFILE* written = sf_open(wav_path, SFM_READ, &info);
            if (written != NULL) {
                sf_close(written);
            }
            rc |= edacs_expect((written != NULL && info.frames > 0) == recorded, "analog-policy", "wav",
                               recorded ? "allowed analog call records" : "analog call kept out of the recording");
        }
        (void)remove(wav_path);
        dsd_state_ext_free_all(&state);
    }
    edacs_reset_audio_hook_state();
    return rc;
}

/* Issue #574: EDACS analog voice stamps audible audio when it emits a triplet carrying squelch-open samples, after its
   talkgroup, mute and slot gates and before it picks the output: the local stream, the raw fd and UDP alike. A triplet
   whose every sample the squelch closed is still written, as silence, and stamps nothing. */
static int
test_edacs_analog_emit_stamps_open_reception(void) {
    static const struct {
        const char* tag;
        int squelch_open;
        int blocked;
        int audio_out;
        int slot1_on;
        int want_blocks;
        int want_stamp;
    } cases[] = {
        {"open triplet", 1, 0, 1, 1, 3, 1},      {"closed triplet", 0, 0, 1, 1, 3, 0},
        {"blocked talkgroup", 1, 1, 1, 1, 0, 0}, {"muted", 1, 0, 0, 1, 0, 0},
        {"slot off", 1, 0, 1, 0, 0, 0},
    };

    static const int out_types[] = {0, 1, 8};
    static dsd_opts opts;
    static dsd_state state;
    static short analog1[960];
    static short analog2[960];
    static short analog3[960];
    int rc = 0;
    dsd_audio_activity_arm();
    for (size_t o = 0U; o < sizeof(out_types) / sizeof(out_types[0]); o++) {
        for (size_t c = 0U; c < sizeof(cases) / sizeof(cases[0]); c++) {
            edacs_reset_audio_hook_state();
            DSD_MEMSET(&opts, 0, sizeof(opts));
            DSD_MEMSET(&state, 0, sizeof(state));
            opts.audio_out = cases[c].audio_out;
            opts.slot1_on = cases[c].slot1_on;
            opts.audio_out_type = out_types[o];
            /* The local stream is open; the capture takes its writes. */
            opts.audio_raw_out = out_types[o] == 0 ? (dsd_audio_stream*)&g_audio_write_capture : NULL;
            edacs_install_udp_output_hooks();
            if (cases[c].blocked) {
                const dsd_call_observation call = {.protocol = DSD_SYNC_EDACS_POS,
                                                   .slot = 0U,
                                                   .kind = DSD_CALL_KIND_GROUP_VOICE,
                                                   .ota_target_id = 321U,
                                                   .policy_target_id = 321U,
                                                   .ota_source_id = 1234U};
                rc |= edacs_expect(dsd_call_state_observe(&state, &call, DSD_CALL_BOUNDARY_BEGIN) == 1, "analog-stamp",
                                   "call", "seeded the analog call");
                rc |= edacs_expect(dsd_tg_policy_set_mode(&state, 321, 321, "B") == 0, "analog-stamp", "row",
                                   "blocked the analog talkgroup");
            }
            char raw_path[DSD_TEST_PATH_MAX];
            int raw_fd = -1;
            if (out_types[o] == 1) {
                raw_fd = dsd_test_mkstemp(raw_path, sizeof(raw_path), "dsdneo_edacs_stamp");
                if (raw_fd < 0) {
                    rc |= edacs_expect(0, "analog-stamp", "fd", "created temporary raw output");
                    dsd_state_ext_free_all(&state);
                    continue;
                }
                opts.audio_out_fd = raw_fd;
            }
            g_audio_write_count = 0;
            g_audio_write_capture = out_types[o] == 0;
            dsd_audio_activity_reset();

            edacs_emit_analog_audio(&opts, &state, analog1, analog2, analog3, cases[c].squelch_open);

            g_audio_write_capture = 0;
            int blocks = 0;
            if (out_types[o] == 0) {
                blocks = g_audio_write_count;
            } else if (out_types[o] == 8) {
                blocks = g_udp_blast_count;
            } else {
                dsd_stat_t st;
                DSD_MEMSET(&st, 0, sizeof(st));
                if (dsd_fstat(raw_fd, &st) == 0) {
                    blocks = (int)((long long)st.st_size / (long long)(960U * sizeof(short)));
                }
                (void)dsd_close(raw_fd);
                (void)remove(raw_path);
            }
            uint64_t stamp = 0U;
            dsd_audio_activity_read(&stamp, NULL);
            if (blocks != cases[c].want_blocks || (stamp != 0U) != cases[c].want_stamp) {
                DSD_FPRINTF(stderr, "output %d %s: %d blocks (want %d), stamp %d (want %d)\n", out_types[o],
                            cases[c].tag, blocks, cases[c].want_blocks, stamp != 0U, cases[c].want_stamp);
            }
            rc |= edacs_expect(blocks == cases[c].want_blocks, "analog-stamp", cases[c].tag,
                               "the triplet reaches the output its gates allow");
            rc |= edacs_expect((stamp != 0U) == cases[c].want_stamp, "analog-stamp", cases[c].tag,
                               "only an emitted triplet with open samples stamps");
            dsd_state_ext_free_all(&state);
        }
    }
    edacs_reset_audio_hook_state();
    dsd_audio_activity_reset();
    return rc;
}

/* Issue #574: an open triplet stamps only where an output receives it. The raw fd takes 16-bit samples only, so with
   float output selected (floating_point 1) it writes nothing and nothing stamps, while the local stream and UDP write
   and stamp in either format; an output type none of the three serves (the null output, 9) writes and stamps nothing
   either, nor does a local stream that is not open, whose writes the platform refuses. */
static int
test_edacs_analog_stamp_follows_the_writer(void) {
    static const struct {
        int out_type;
        int floating_point;
        int stream_open;
        int want_blocks;
    } cases[] = {
        {0, 0, 1, 3}, {0, 1, 1, 3}, {0, 0, 0, 0}, {1, 0, 1, 3}, {1, 1, 1, 0}, {8, 0, 1, 3}, {8, 1, 1, 3}, {9, 0, 1, 0},
    };

    static dsd_opts opts;
    static dsd_state state;
    static short analog1[960];
    static short analog2[960];
    static short analog3[960];
    int rc = 0;
    dsd_audio_activity_arm();
    for (size_t c = 0U; c < sizeof(cases) / sizeof(cases[0]); c++) {
        edacs_reset_audio_hook_state();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.audio_out = 1;
        opts.slot1_on = 1;
        opts.audio_out_type = cases[c].out_type;
        opts.floating_point = cases[c].floating_point;
        /* An open local stream's writes go to the capture; with none, the platform's own write refuses them. */
        opts.audio_raw_out = cases[c].stream_open ? (dsd_audio_stream*)&g_audio_write_capture : NULL;
        edacs_install_udp_output_hooks();
        char raw_path[DSD_TEST_PATH_MAX];
        int raw_fd = -1;
        if (cases[c].out_type == 1) {
            raw_fd = dsd_test_mkstemp(raw_path, sizeof(raw_path), "dsdneo_edacs_writer");
            if (raw_fd < 0) {
                rc |= edacs_expect(0, "analog-stamp-writer", "fd", "created temporary raw output");
                continue;
            }
            opts.audio_out_fd = raw_fd;
        }
        g_audio_write_count = 0;
        g_audio_write_capture = cases[c].out_type == 0 && cases[c].stream_open;
        dsd_audio_activity_reset();

        edacs_emit_analog_audio(&opts, &state, analog1, analog2, analog3, 1);

        g_audio_write_capture = 0;
        int blocks = g_audio_write_count + g_udp_blast_count;
        if (raw_fd >= 0) {
            dsd_stat_t st;
            DSD_MEMSET(&st, 0, sizeof(st));
            if (dsd_fstat(raw_fd, &st) == 0) {
                blocks += (int)((long long)st.st_size / (long long)(960U * sizeof(short)));
            }
            (void)dsd_close(raw_fd);
            (void)remove(raw_path);
        }
        uint64_t stamp = 0U;
        dsd_audio_activity_read(&stamp, NULL);
        const int want_stamp = cases[c].want_blocks > 0;
        if (blocks != cases[c].want_blocks || (stamp != 0U) != want_stamp) {
            DSD_FPRINTF(stderr,
                        "output %d, floating point %d, stream open %d: %d blocks (want %d), stamp %d (want %d)\n",
                        cases[c].out_type, cases[c].floating_point, cases[c].stream_open, blocks, cases[c].want_blocks,
                        stamp != 0U, want_stamp);
        }
        rc |= edacs_expect(blocks == cases[c].want_blocks, "analog-stamp-writer", "blocks",
                           "the triplet reaches each output that takes its format");
        rc |= edacs_expect((stamp != 0U) == want_stamp, "analog-stamp-writer", "stamp",
                           "only a triplet some output writes stamps");
        dsd_state_ext_free_all(&state);
    }
    edacs_reset_audio_hook_state();
    dsd_audio_activity_reset();
    return rc;
}

/* Issue #574: the mixers write to no output type while muted (audio_out 0) or while slot 1 is switched off
   (dsd_output_*_block() and the mono mixers), so each of EDACS's analog outputs -- the local stream, the raw fd and the
   UDP socket -- applies both, as one rule. */
static int
test_edacs_analog_output_honors_mute_and_slot(void) {
    static const struct {
        const char* tag;
        int audio_out;
        int slot1_on;
    } gates[] = {
        {"on", 1, 1},
        {"muted", 0, 1},
        {"slot off", 1, 0},
    };

    static dsd_opts opts;
    static dsd_state state;
    static short analog1[960];
    static short analog2[960];
    static short analog3[960];
    for (int i = 0; i < 960; i++) {
        analog1[i] = (short)(11 + i);
        analog2[i] = (short)(22 + i);
        analog3[i] = (short)(33 + i);
    }
    static const int out_types[] = {0, 1, 8};
    int rc = 0;
    for (size_t o = 0U; o < sizeof(out_types) / sizeof(out_types[0]); o++) {
        for (size_t g = 0U; g < sizeof(gates) / sizeof(gates[0]); g++) {
            edacs_reset_audio_hook_state();
            DSD_MEMSET(&opts, 0, sizeof(opts));
            DSD_MEMSET(&state, 0, sizeof(state));
            opts.audio_out = gates[g].audio_out;
            opts.slot1_on = gates[g].slot1_on;
            opts.audio_out_type = out_types[o];
            edacs_install_udp_output_hooks();
            char raw_path[DSD_TEST_PATH_MAX];
            int raw_fd = -1;
            if (out_types[o] == 1) {
                raw_fd = dsd_test_mkstemp(raw_path, sizeof(raw_path), "dsdneo_edacs_gate");
                if (raw_fd < 0) {
                    rc |= edacs_expect(0, "analog-574", "gate", "created temporary raw output");
                    continue;
                }
                opts.audio_out_fd = raw_fd;
            }
            /* The local stream is open (a sentinel the write wrap counts): the sink writes no stream that is not. */
            opts.audio_raw_out = out_types[o] == 0 ? (dsd_audio_stream*)&g_audio_write_capture : NULL;
            g_audio_write_count = 0;
            g_audio_write_capture = out_types[o] == 0;

            edacs_emit_analog_audio(&opts, &state, analog1, analog2, analog3, 1);

            g_audio_write_capture = 0;
            int blocks = 0;
            if (out_types[o] == 0) {
                blocks = g_audio_write_count;
            } else if (out_types[o] == 8) {
                blocks = g_udp_blast_count;
            } else {
                dsd_stat_t st;
                DSD_MEMSET(&st, 0, sizeof(st));
                if (dsd_fstat(raw_fd, &st) == 0) {
                    blocks = (int)((long long)st.st_size / (long long)(960U * sizeof(short)));
                }
                (void)dsd_close(raw_fd);
                (void)remove(raw_path);
            }
            const int want = gates[g].audio_out == 1 && gates[g].slot1_on == 1 ? 3 : 0;
            if (blocks != want) {
                DSD_FPRINTF(stderr, "output %d %s: %d blocks, want %d\n", out_types[o], gates[g].tag, blocks, want);
            }
            rc |= edacs_expect(blocks == want, "analog-574", gates[g].tag,
                               "each analog output plays only while unmuted with slot 1 on");
            dsd_state_ext_free_all(&state);
        }
    }
    edacs_reset_audio_hook_state();
    return rc;
}

/* The analog-call squelch helpers (issue #625). */
static int
edacs_run_analog_sql_helper_cases(void) {
    int rc = 0;
    const uint8_t c = DSD_SQUELCH_FLAG_CLOSED;
    const uint8_t open_then_closed[4] = {0U, c, c, c};
    const uint8_t closed2[2] = {c, c};
    rc |= edacs_expect(edacs_gate_closed_run(9U, open_then_closed, 4U) == 3U, "analog-sql", "run",
                       "an open sample restarts the closed run");
    rc |= edacs_expect(edacs_gate_closed_run(5U, closed2, 2U) == 7U, "analog-sql", "run",
                       "closed samples carry the run across triplets");
    rc |= edacs_expect(edacs_gate_closed_run(5U, NULL, 2U) == 0U, "analog-sql", "run", "no flags, no run");
    const size_t triplet = (size_t)EDACS_ANALOG_TRIPLET_SAMPLES;
    rc |= edacs_expect(edacs_gate_hold_samples(48000) == 4U * triplet - 4080U, "analog-sql", "hold",
                       "four triplets less 85 ms at 48 kHz");
    rc |= edacs_expect(edacs_gate_hold_samples(24000) == 4U * triplet - 2040U, "analog-sql", "hold",
                       "four triplets less 85 ms at 24 kHz");
    rc |= edacs_expect(edacs_gate_hold_samples(0) == 4U * triplet, "analog-sql", "hold", "no rate, no delay");
    rc |= edacs_expect(edacs_gate_hold_samples(125000) == 10000U, "analog-sql", "hold",
                       "at 125 kHz the floor holds two windows (80 ms)");
    rc |= edacs_expect(edacs_gate_hold_samples(1000000) == 80000U, "analog-sql", "hold", "never under two windows");
    const size_t hold = edacs_gate_hold_samples(48000);
    rc |= edacs_expect(edacs_gate_count(0U, hold) == 5 && edacs_gate_count(triplet, hold) == 4
                           && edacs_gate_count(hold - 1U, hold) == 3 && edacs_gate_count(hold, hold) == 0,
                       "analog-sql", "count", "the level path's count from the closed run");

    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    rc |= edacs_expect(edacs_analog_sql_kind(&opts, 1) == EDACS_ANALOG_SQL_GATE, "analog-sql", "kind",
                       "AUTO on a radio input whose stream runs the gate");
    rc |= edacs_expect(edacs_analog_sql_kind(&opts, 0) == EDACS_ANALOG_SQL_NONE, "analog-sql", "kind",
                       "AUTO with no gate running: none");
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    rc |= edacs_expect(edacs_analog_sql_kind(&opts, 1) == EDACS_ANALOG_SQL_GATE, "analog-sql", "kind",
                       "NOISE runs as AUTO's gate");
    opts.audio_in_type = AUDIO_IN_UDP;
    rc |= edacs_expect(edacs_analog_sql_kind(&opts, 1) == EDACS_ANALOG_SQL_NONE, "analog-sql", "kind",
                       "a dynamic setting on audio input: none");
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    opts.rtl_squelch_level = dB_to_pwr(-60.0);
    rc |= edacs_expect(edacs_analog_sql_kind(&opts, 0) == EDACS_ANALOG_SQL_LEVEL, "analog-sql", "kind",
                       "a level above 0");
    opts.rtl_squelch_level = 0.0;
    rc |=
        edacs_expect(edacs_analog_sql_kind(&opts, 1) == EDACS_ANALOG_SQL_NONE, "analog-sql", "kind", "level off: none");
    rc |= edacs_expect(edacs_analog_sql_kind(NULL, 1) == EDACS_ANALOG_SQL_NONE, "analog-sql", "kind", "NULL");
    return rc;
}

/* The hashes of a 48 kHz call's outputs (edacs_golden_call()). First taken from the code before issue #633; since the
   analog chain moved to the speech AGC (issue #518) they are a snapshot of the same 48 kHz path at the AGC's level,
   taken from that code itself, and retaken when the AGC's target, range and startup step changed: they hold the path to
   what it did then, not to independent code. Linux (glibc) only, like the test. */
#define EDACS_GOLDEN_UDP_WAV    0x8B6FFE7B691327C7ULL
#define EDACS_GOLDEN_STATIC_WAV 0x2F7BC001CF8FC273ULL
#define EDACS_GOLDEN_FD         0x17CE57C091A48E32ULL

/* --- Issue #633: EDACS analog voice runs at 48 kHz, whatever rate it is read at --- */

static int g_edacs_dibit_buf[900256];
static int g_edacs_payload_buf[900256];
static int g_edacs_tcp_token = 0xEAA5;

static void
edacs_attach_dibit_buffers(dsd_state* state) {
    state->dibit_buf = g_edacs_dibit_buf;
    state->dmr_payload_buf = g_edacs_payload_buf;
    state->dibit_buf_p = state->dibit_buf + 200;
    state->dmr_payload_p = state->dmr_payload_buf + 200;
    state->synctype = DSD_SYNC_EDACS_POS;
    state->center = 0;
}

/* The converting collector reads the input at its own rate and hands back three blocks of 960 at 48 kHz: half as many
   reads at 24 kHz, 2646 at 44.1 kHz (the ramp input comes out with the slope scaled to match), and the 9600-baud
   dotting the release register looks for survives the conversion from 44.1 and 96 kHz. */
static int
edacs_run_converted_collect_cases(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    static short analog1[960];
    static short analog2[960];
    static short analog3[960];

    static const struct {
        int rate_hz;
        int want_reads;
        double want_slope;
    } ramps[] = {{24000, 1440, 0.5}, {44100, 2646, 44100.0 / 48000.0}};

    for (size_t r = 0; r < sizeof(ramps) / sizeof(ramps[0]); r++) {
        edacs_reset_audio_hook_state();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        opts.audio_in_type = AUDIO_IN_TCP;
        opts.wav_sample_rate = ramps[r].rate_hz;
        opts.tcp_in_ctx = (tcp_input_ctx*)&g_edacs_tcp_token;
        edacs_install_net_audio_hooks();
        rc |= edacs_expect(edacs_analog_input_rate_hz(&opts) == ramps[r].rate_hz, "analog-633", "input-rate",
                           "TCP analog voice is read at the raw input rate, not the staged one");
        dsd_rate_converter conv;
        dsd_rate_converter_init(&conv);
        rc |= edacs_expect(dsd_rate_converter_configure(&conv, ramps[r].rate_hz, EDACS_ANALOG_RATE_HZ)
                               == DSD_RATE_CONVERTER_CONVERTING,
                           "analog-633", "converter", "the input rate converts to 48 kHz");
        double pwr = -1.0;
        rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, &conv, analog1, analog2, analog3, &pwr) == 1,
                           "analog-633", "collect", "converted triplet collected");
        rc |= edacs_expect(g_tcp_read_count == ramps[r].want_reads, "analog-633", "collect",
                           "three 48 kHz blocks read as many inputs as they span");
        const double slope = (double)(analog2[600] - analog2[100]) / 500.0;
        rc |= edacs_expect(fabs(slope - ramps[r].want_slope) < 0.01, "analog-633", "collect",
                           "the input ramp comes out at the 48 kHz slope");
        rc |= edacs_expect(pwr > 0.0, "analog-633", "collect", "converted collection updated power");
        dsd_rate_converter_free(&conv);
    }

    static const int dotting_rates[] = {44100, 96000};
    for (size_t r = 0; r < sizeof(dotting_rates) / sizeof(dotting_rates[0]); r++) {
        edacs_reset_audio_hook_state();
        DSD_MEMSET(&opts, 0, sizeof(opts));
        DSD_MEMSET(&state, 0, sizeof(state));
        edacs_attach_dibit_buffers(&state);
        opts.audio_in_type = AUDIO_IN_TCP;
        opts.wav_sample_rate = dotting_rates[r];
        opts.tcp_in_ctx = (tcp_input_ctx*)&g_edacs_tcp_token;
        g_tcp_signal = EDACS_TCP_DOTTING;
        g_tcp_signal_rate_hz = dotting_rates[r];
        edacs_install_net_audio_hooks();
        dsd_rate_converter conv;
        dsd_rate_converter_init(&conv);
        (void)dsd_rate_converter_configure(&conv, dotting_rates[r], EDACS_ANALOG_RATE_HZ);
        double pwr = 0.0;
        rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, &conv, analog1, analog2, analog3, &pwr) == 1,
                           "analog-633", "dotting", "converted dotting collected");
        const unsigned long long int sr = edacs_build_symbol_register(&opts, &state, analog2);
        rc |= edacs_expect(edacs_should_release_voice(sr, 0, time(NULL), 20.0) == 1, "analog-633", "dotting",
                           "dotting read at 44.1 or 96 kHz still releases the call");
        dsd_rate_converter_free(&conv);
    }

    DSD_MEMSET(&opts, 0, sizeof(opts));
    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.pulse_digi_rate_in = 48000;
    rc |= edacs_expect(edacs_analog_input_rate_hz(&opts) == EDACS_ANALOG_RATE_HZ, "analog-633", "input-rate",
                       "Pulse analog voice is read at 48 kHz");
#ifdef USE_RADIO
    edacs_reset_audio_hook_state();
    DSD_MEMSET(&opts, 0, sizeof(opts));
    DSD_MEMSET(&state, 0, sizeof(state));
    opts.audio_in_type = AUDIO_IN_RTL;
    state.rtl_ctx = (struct RtlSdrContext*)&g_edacs_tcp_token;
    edacs_install_rtl_stream_hooks();
    edacs_install_rtl_rate_hook(24000U);
    rc |= edacs_expect(edacs_analog_input_rate_hz(&opts) == 24000, "analog-633", "rtl-rate",
                       "RTL analog voice is read at the stream's output rate");
    dsd_rate_converter conv;
    dsd_rate_converter_init(&conv);
    (void)dsd_rate_converter_configure(&conv, edacs_analog_input_rate_hz(&opts), EDACS_ANALOG_RATE_HZ);
    double pwr = 0.0;
    rc |= edacs_expect(edacs_collect_analog_triplet(&opts, &state, &conv, analog1, analog2, analog3, &pwr) == 1
                           && g_rtl_read_count == 1440,
                       "analog-633", "rtl-rate", "a 24 kHz RTL stream reads 1440 samples a triplet");
    dsd_rate_converter_free(&conv);
    edacs_install_rtl_rate_hook(0U);
#endif
    edacs_reset_audio_hook_state();
    return rc;
}

/* An analog individual call on LCN 6 over TCP input at @p rate_hz, through the grant: the tune lands with
   @p tune_result. edacs_start_tcp_analog_call() sends the grant; edacs_analog() then reads triplets until it releases,
   leaves, or the input ends at g_tcp_fail_at. Between the two a case may adjust g_opts. */
static const edacs_grant_case*
edacs_prepare_tcp_analog_call(int rate_hz, dsd_trunk_tune_result tune_result) {
    static edacs_grant_case call;
    call = (edacs_grant_case){"analog-individual",
                              edacs_standard_individual_msg1(6, 4321, 0),
                              2345ULL,
                              852512500L,
                              0,
                              6,
                              EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL,
                              4321,
                              2345};
    g_vc_result = tune_result;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_requests_reset();
    edacs_setup_fixture(&call);
    edacs_install_hooks();
    edacs_attach_dibit_buffers(&g_state);
    g_opts.audio_in_type = AUDIO_IN_TCP;
    g_opts.wav_sample_rate = rate_hz;
    g_opts.tcp_in_ctx = (tcp_input_ctx*)&g_edacs_tcp_token;
    g_opts.audio_out = 1;
    g_opts.audio_out_type = 8;
    g_opts.slot1_on = 1;
    edacs_install_net_audio_hooks();
    edacs_install_udp_output_hooks();
    return &call;
}

static void
edacs_start_tcp_analog_call(const edacs_grant_case* call) {
    edacs_process_valid_frame(&g_opts, &g_state, call->msg_1, call->msg_2);
}

static void
edacs_run_tcp_analog_call(int rate_hz, dsd_trunk_tune_result tune_result) {
    edacs_start_tcp_analog_call(edacs_prepare_tcp_analog_call(rate_hz, tune_result));
}

static int
edacs_blast_is_silent(int blast) {
    for (int i = 0; i < 960; i++) {
        if (g_udp_blast_samples[blast][i] != 0) {
            return 0;
        }
    }
    return 1;
}

/* The audio input's level during an analog call: the call loop reads the input itself and never runs getSymbol(),
   whose symbol path measures each block, so it measures the input samples each triplet it plays read, at the input's
   own @p rate_hz and before any conversion to 48 kHz, and publishes them with every warning an audio input has. Audio
   that clips warns CLIP, a quiet input LOW (against a -40 dBFS warning level), audio just below the rails HOT, never
   CLIP (the converter's filter would overshoot the rails with it at 8 or 24 kHz), each with the volume advice. There
   is at most one measurement per triplet the call read, and none covers more input samples than the call read. The
   carrier the grant came on is locked (a TCP input that has none warns about nothing,
   input_level_should_suppress_tcp_pcm_toast()). */
static int
edacs_run_audio_level_case(int signal, int rate_hz, dsd_input_level_status want, const char* advice, const char* name) {
    edacs_reset_audio_hook_state();
    const long triplet_reads = (2880L * (long)rate_hz) / 48000L;
    g_tcp_signal = signal;
    g_tcp_signal_rate_hz = rate_hz;
    g_tcp_fail_at = (int)(6L * triplet_reads);
    const edacs_grant_case* call = edacs_prepare_tcp_analog_call(rate_hz, DSD_TRUNK_TUNE_RESULT_OK);
    g_opts.input_warn_db = -40.0;
    g_state.carrier = 1;
    g_level_measures = 0;
    g_level_samples = 0U;
    g_level_watch = 1;
    edacs_start_tcp_analog_call(call);
    g_level_watch = 0;
    const long triplets = (long)g_tcp_read_count / triplet_reads;
    if (g_level_measures <= 0 || g_level_measures > triplets || g_state.input_level.status != want) {
        DSD_FPRINTF(stderr, "  %s: %ld measurements over %ld triplets, status %d rms %.1f peak %.2f clip %.2f%%\n",
                    name, g_level_measures, triplets, (int)g_state.input_level.status, g_state.input_level.rms_dbfs,
                    g_state.input_level.peak_dbfs, g_state.input_level.clip_pct);
    }
    int rc = 0;
    rc |= edacs_expect(triplets >= 5L && g_udp_blast_count >= 3, name, "call", "the call reads and plays its triplets");
    rc |= edacs_expect(g_level_measures > 0 && g_level_measures <= triplets
                           && g_level_samples <= (uint64_t)g_tcp_read_count,
                       name, "measures", "the call measures the input samples once per triplet at most");
    rc |= edacs_expect(g_state.input_level.status == want && g_state.input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM,
                       name, "level", "the call publishes the input's level");
    rc |= edacs_expect(g_state.input_level_last_toast_time != 0 && g_state.input_level_last_toast_status == want
                           && g_state.input_level_last_toast_source == DSD_INPUT_LEVEL_SOURCE_PCM
                           && strstr(g_state.ui_msg, advice) != NULL,
                       name, "warning", "the level warns and toasts the volume advice");
    dsd_state_ext_free_all(&g_state);
    edacs_reset_audio_hook_state();
    return rc;
}

static int
edacs_run_audio_level_cases(void) {
    int rc = 0;
    rc |= edacs_run_audio_level_case(EDACS_TCP_CLIP, 48000, DSD_INPUT_LEVEL_CLIPPING, "lower source/input volume",
                                     "audio-level-clip");
    rc |= edacs_run_audio_level_case(EDACS_TCP_QUIET, 48000, DSD_INPUT_LEVEL_LOW, "raise source/input volume",
                                     "audio-level-low");
    rc |= edacs_run_audio_level_case(EDACS_TCP_CLIP, 24000, DSD_INPUT_LEVEL_CLIPPING, "lower source/input volume",
                                     "audio-level-clip-24k");
    rc |= edacs_run_audio_level_case(EDACS_TCP_NEAR_RAILS, 24000, DSD_INPUT_LEVEL_HOT, "lower source/input volume",
                                     "audio-level-near-rails-24k");
    rc |= edacs_run_audio_level_case(EDACS_TCP_CLIP, 8000, DSD_INPUT_LEVEL_CLIPPING, "lower source/input volume",
                                     "audio-level-clip-8k");
    rc |= edacs_run_audio_level_case(EDACS_TCP_NEAR_RAILS, 8000, DSD_INPUT_LEVEL_HOT, "lower source/input volume",
                                     "audio-level-near-rails-8k");
    return rc;
}

/* A Pulse input whose reads fail for most of the call's second triplet (a backend error or an Android audio
   disconnect: dsd_audio_read() writes nothing). That triplet holds samples nobody captured, so it publishes no level:
   no LOW warning for the silence the failed reads leave. The triplets read whole publish the input's own -30 dBFS, OK,
   at 48 kHz and on a 24 kHz input EDACS converts. Playback is unchanged: the failed reads play as before. */
static int
edacs_run_audio_read_failure_case(int rate_hz, const char* name) {
    edacs_reset_audio_hook_state();
    const long triplet_reads = (2880L * (long)rate_hz) / 48000L;
    const edacs_grant_case* call = edacs_prepare_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    g_opts.audio_in_type = AUDIO_IN_PULSE;
    g_opts.pulse_digi_rate_in = rate_hz;
    g_opts.tcp_in_ctx = NULL;
    g_opts.input_warn_db = -40.0;
    g_state.carrier = 1;
    g_pulse_fake = 1;
    g_pulse_reads = 0;
    g_pulse_rate_hz = rate_hz;
    g_pulse_fail_from = triplet_reads + 10L;
    g_pulse_fail_to = (2L * triplet_reads) - 10L;
    g_pulse_stop_at = 5L * triplet_reads;
    g_level_measures = 0;
    g_level_samples = 0U;
    g_level_watch = 1;
    edacs_start_tcp_analog_call(call);
    g_level_watch = 0;
    g_pulse_fake = 0;
    const long triplets = g_pulse_reads / triplet_reads;
    if (g_state.input_level_last_toast_time != 0 || g_state.input_level.status != DSD_INPUT_LEVEL_OK) {
        DSD_FPRINTF(stderr, "  %s: %ld measurements over %ld triplets, status %d rms %.1f dBFS, toast %d\n", name,
                    g_level_measures, triplets, (int)g_state.input_level.status, g_state.input_level.rms_dbfs,
                    (int)g_state.input_level_last_toast_status);
    }
    int rc = 0;
    rc |= edacs_expect(triplets >= 5L && g_udp_blast_count >= 9, name, "call", "the call reads and plays its triplets");
    rc |= edacs_expect(g_state.input_level_last_toast_time == 0, name, "no-warning",
                       "a triplet with failed reads warns about nothing");
    rc |= edacs_expect(g_level_measures >= 1 && g_level_measures < triplets, name, "measures",
                       "the triplets read whole publish, the one with failed reads does not");
    rc |= edacs_expect(g_state.input_level.status == DSD_INPUT_LEVEL_OK
                           && g_state.input_level.source == DSD_INPUT_LEVEL_SOURCE_PCM,
                       name, "level", "the input's own level is published");
    dsd_state_ext_free_all(&g_state);
    edacs_reset_audio_hook_state();
    return rc;
}

static int
edacs_run_audio_read_failure_cases(void) {
    int rc = 0;
    rc |= edacs_run_audio_read_failure_case(48000, "audio-read-failure");
    rc |= edacs_run_audio_read_failure_case(24000, "audio-read-failure-24k");
    return rc;
}

/* End to end at 96 kHz: the dotting that ends the call is found in the first triplet, which plays as three 48 kHz
   blocks, and the call ends there. Before the fix the release register read the 96 kHz samples as 48 kHz ones, found
   no dotting, and the call ran on until the input ended. TCP input staged before the call is dropped when it ends. */
static int
edacs_run_analog_call_cases(void) {
    int rc = 0;
    edacs_reset_audio_hook_state();
    g_tcp_signal = EDACS_TCP_DOTTING;
    g_tcp_signal_rate_hz = 96000;
    g_tcp_fail_at = 4 * 5760;
    const edacs_grant_case* call = edacs_prepare_tcp_analog_call(96000, DSD_TRUNK_TUNE_RESULT_OK);
    g_opts.input_upsample_len = 3;
    g_opts.input_upsample_pos = 1;
    g_opts.input_upsample_prev_valid = 1;
    edacs_start_tcp_analog_call(call);
    rc |= edacs_expect(g_udp_blast_count == 3, "analog-633", "96k-call", "the first triplet played, then released");
    rc |= edacs_expect(g_udp_blast_bytes[0] == 1920U && g_udp_blast_bytes[1] == 1920U && g_udp_blast_bytes[2] == 1920U,
                       "analog-633", "96k-call", "each block went out as 960 samples at 48 kHz");
    rc |= edacs_expect(g_tcp_read_count >= 5759 && g_tcp_read_count <= 5760, "analog-633", "96k-call",
                       "the call read one triplet's worth of 96 kHz input");
    rc |= edacs_expect(g_opts.input_upsample_len == 0 && g_opts.input_upsample_prev_valid == 0, "analog-633", "staging",
                       "the staging held from before the call was dropped");

    /* The same when the input fails part-way through the first triplet. */
    edacs_reset_audio_hook_state();
    g_tcp_fail_at = 100;
    call = edacs_prepare_tcp_analog_call(24000, DSD_TRUNK_TUNE_RESULT_OK);
    g_opts.input_upsample_len = 2;
    g_opts.input_upsample_prev_valid = 1;
    edacs_start_tcp_analog_call(call);
    rc |=
        edacs_expect(g_udp_blast_count == 0 && g_opts.input_upsample_len == 0 && g_opts.input_upsample_prev_valid == 0,
                     "analog-633", "staging", "the staging is dropped on a failed read too");
    edacs_reset_audio_hook_state();
    return rc;
}

/* What an analog call's status line prints, for a call of @p msg_1 / @p msg_2 on LCN 6. */
static int
edacs_capture_analog_status(unsigned long long int msg_1, unsigned long long int msg_2, char* out, size_t out_size) {
    edacs_reset_audio_hook_state();
    g_tcp_fail_at = 2 * 2880;
    (void)edacs_prepare_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    g_state.edacs_a_shift = 7;
    g_state.edacs_f_shift = 3;
    g_state.edacs_a_mask = 0xF;
    g_state.edacs_f_mask = 0xF;
    g_state.edacs_s_mask = 0x7;
    dsd_test_capture_stderr cap;
    if (dsd_test_capture_stderr_begin(&cap, "dsdneo_edacs_status") != 0) {
        return -1;
    }
    edacs_process_valid_frame(&g_opts, &g_state, msg_1, msg_2);
    (void)dsd_test_capture_stderr_end(&cap);
    edacs_reset_audio_hook_state();
    return dsd_test_capture_stderr_read(&cap, out, out_size);
}

/* The analog status line names an all-call as one under standard addressing, as it does under extended; it printed
   talkgroup 0. A private call's parties are radios, which have no agency, fleet and subfleet. */
static int
edacs_run_analog_status_cases(void) {
    static char text[65536];
    int rc = 0;
    rc |= edacs_expect(edacs_capture_analog_status(edacs_standard_all_call_msg1(6, 0, 1010),
                                                   edacs_standard_all_call_msg2(1010), text, sizeof text)
                           == 0,
                       "analog-status", "all-call", "captured");
    rc |= edacs_expect(strstr(text, "TGT [ SYSTEM ] LCN [06] All-Call") != NULL && strstr(text, "AFS [") == NULL,
                       "analog-status", "all-call", "named as an all-call");
    rc |= edacs_expect(edacs_capture_analog_status(edacs_standard_group_msg1(0, 6, 0x123, 1010),
                                                   edacs_standard_group_msg2(1010), text, sizeof text)
                           == 0,
                       "analog-status", "group", "captured");
    rc |= edacs_expect(strstr(text, "AFS [291] [02-043] LCN [06]") != NULL, "analog-status", "group",
                       "named by its agency, fleet and subfleet");
    rc |= edacs_expect(edacs_capture_analog_status(edacs_standard_individual_msg1(6, 4321, 0), 2345U, text, sizeof text)
                           == 0,
                       "analog-status", "private", "captured");
    rc |= edacs_expect(strstr(text, "TGT [00004321] LCN [06]") != NULL && strstr(text, "AFS [") == NULL,
                       "analog-status", "private", "named by its radio");
    return rc;
}

/* A retune that lands while a converted triplet is read discards that triplet, and the converter starts the next one
   from silence: no tail of the old channel. The same for a retune that lands between triplets. */
static int
edacs_run_analog_retune_cases(void) {
    int rc = 0;
    edacs_reset_audio_hook_state();
    g_tcp_signal = EDACS_TCP_TONE;
    g_tcp_signal_rate_hz = 44100;
    g_tcp_silence_from = 2646;
    g_tcp_retune_at = 2646 - 100;
    g_tcp_fail_at = 2 * 2646 + 10;
    edacs_run_tcp_analog_call(44100, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect(g_udp_blast_count == 3, "analog-633", "late-retune", "only the triplet after the retune played");
    rc |= edacs_expect(edacs_blast_is_silent(0) && edacs_blast_is_silent(1) && edacs_blast_is_silent(2), "analog-633",
                       "late-retune", "the triplet after the retune carries no old-channel tail");

    edacs_reset_audio_hook_state();
    g_tcp_signal = EDACS_TCP_TONE;
    g_tcp_signal_rate_hz = 44100;
    g_tcp_silence_from = 2646;
    g_retune_after_blast = 3;
    g_tcp_fail_at = 2 * 2646 + 10;
    edacs_run_tcp_analog_call(44100, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect(g_udp_blast_count == 6, "analog-633", "between-retune", "both triplets played");
    rc |= edacs_expect(!edacs_blast_is_silent(2), "analog-633", "between-retune", "the first triplet carried the tone");
    rc |= edacs_expect(edacs_blast_is_silent(3) && edacs_blast_is_silent(4) && edacs_blast_is_silent(5), "analog-633",
                       "between-retune", "the triplet after the retune starts from silence");
    edacs_reset_audio_hook_state();
    return rc;
}

/* A stop (shutdown asked for) during an analog call ends it at the next triplet boundary, with the input left open: the
   loop's own exit-flag check. The tone plays on and the input never fails before the bound, so nothing else ends the
   call. The loop runs inside processFrame(), under the P25 SM tick guard, so it pumps no other command (#554), and
   leaving it early ends the call for good, so other commands wait for the call to end (issue #637). */
static int
edacs_run_analog_stop_cases(void) {
    edacs_reset_audio_hook_state();
    g_tcp_signal = EDACS_TCP_TONE;
    g_tcp_signal_rate_hz = 48000;
    g_tcp_fail_at = 20 * 2880;
    g_tcp_stop_at = 2 * 2880 - 1;
    edacs_run_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    int rc = edacs_expect(g_tcp_read_count >= 2 * 2880 && g_tcp_read_count <= 3 * 2880, "analog-667", "stop",
                          "the call left within one triplet of the stop");
    rc |= edacs_expect(g_tcp_close_count == 0 && dsd_exitflag_load() == 1, "analog-667", "stop",
                       "the stop left the input open and the shutdown asked for");
    edacs_reset_audio_hook_state();
    return rc;
}

/* Issue #708: an analog grant's slot 1 file that does not open is marked to open again at the call's end, as the event
   layer's rotation marks one, and a later grant's open clears the mark. */
static int
edacs_run_analog_wav_reopen_mark_cases(void) {
    int rc = 0;
    for (int fail = 1; fail >= 0; fail--) {
        edacs_reset_audio_hook_state();
        g_tcp_signal = EDACS_TCP_DOTTING;
        g_tcp_signal_rate_hz = 48000;
        g_tcp_fail_at = 4 * 2880;
        const edacs_grant_case* call = edacs_prepare_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
        g_opts.use_rigctl = 1;
        g_opts.dmr_stereo_wav = 1;
        g_opts.static_wav_file = 0;
        g_opts.wav_out_f = NULL;
        g_opts.wav_out_reopen = fail ? 0 : 1;
        g_open_wav_fail = fail;
        g_open_wav_count = 0;
        g_close_wav_state = NULL;
        g_close_wav_slot = -1;
        g_close_wav_count = 0;
        g_close_wav_ex_count = 0;
        edacs_start_tcp_analog_call(call);
        rc |= edacs_expect(g_open_wav_count >= 1, "analog-708", fail ? "open-fails" : "open-works",
                           "the analog grant opened slot 1's file");
        rc |= edacs_expect(g_close_wav_state == &g_state && g_close_wav_slot == 0, "analog-708",
                           fail ? "open-fails" : "open-works",
                           "the grant closed slot 1's file as the synced call's, for the recording journal");
        rc |= edacs_expect(g_close_wav_count - g_close_wav_ex_count >= 1, "analog-708",
                           fail ? "open-fails" : "open-works", "that close is the pending closer's, not a rotation's");
        rc |= edacs_expect((g_opts.wav_out_reopen & 1) == fail, "analog-708", fail ? "open-fails" : "open-works",
                           fail ? "a failed open is marked to reopen" : "an open clears the reopen mark");
        g_open_wav_fail = 0;
        g_opts.wav_out_f = NULL;
        g_opts.use_rigctl = 0;
        g_opts.dmr_stereo_wav = 0;
        g_opts.wav_out_reopen = 0;
    }
    edacs_reset_audio_hook_state();
    return rc;
}

/* A tune still in flight plays nothing, and one that fails leaves the call: the radio reads the previous channel again,
   so nothing it delivers is the new call's. Before the fix EDACS played whatever arrived. A tune that lands plays from
   the triplet after the one it landed in. A triplet a retune cut through decides nothing: the old channel's dotting in
   it does not end the new call. */
static int
edacs_run_analog_tune_gate_cases(void) {
    int rc = 0;
    edacs_reset_audio_hook_state();
    g_tcp_publish_at = 1000;
    g_tcp_publish_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    g_tcp_fail_at = 4 * 2880;
    const edacs_grant_case* failed_grant = edacs_prepare_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_PENDING);
    g_opts.frame_provoice = 1; /* an EDACS session, which owns the failed tune's recovery */
    edacs_start_tcp_analog_call(failed_grant);
    rc |= edacs_expect(g_udp_blast_count == 0, "analog-633", "failed-tune", "nothing of the failed tune played");
    rc |= edacs_expect(g_tcp_read_count == 2880, "analog-633", "failed-tune",
                       "the call left at the first triplet after the failure");
    /* Discussion #717. The PENDING tune was accepted, so it set trunk_is_tuned (the engine's
       dsd_engine_update_vc_tune_state() does the same; the hook here mirrors it). The tune then failed and the call
       left: the radio reads the previous channel, the control channel, again. Left set, trunk_is_tuned makes edacs()
       skip every control-channel message (its trunk_is_tuned early-out), so no later grant is followed; the hangtime
       return only runs from noCarrier(), which a control channel that keeps syncing never reaches, and with trunking
       on the engine never retires the failed request (engine_trunk_tuning_owner_active()), so its frames stay
       withheld too. The call's leaving returns the session to the control channel and lets the failure go. */
    rc |= edacs_expect(g_opts.trunk_is_tuned == 0, "analog-717", "failed-tune",
                       "the failed tune left the session back on the control channel (trunk_is_tuned cleared)");
    rc |= edacs_expect(g_state.edacs_tuned_lcn == -1 && g_state.edacs_tune_request == 0U, "analog-717", "failed-tune",
                       "the failed tune left no tuned LCN or watched request behind");
    rc |= edacs_expect(g_cc_tune_count == 1 && g_last_cc_freq == 851012500L, "analog-717", "failed-tune",
                       "the control channel was tuned again once");
    rc |= edacs_expect(dsd_trunk_tuning_pending_request() == 0U, "analog-717", "failed-tune",
                       "the rolled-back failure no longer withholds frames");
    dsd_call_snapshot failed_call = {0};
    rc |= edacs_expect(dsd_call_state_get(&g_state, 0U, &failed_call) > 0 && failed_call.phase == DSD_CALL_PHASE_ENDED,
                       "analog-717", "failed-tune", "the grant's call ended with the failed tune");

    edacs_reset_audio_hook_state();
    g_tcp_publish_at = 4000;
    g_tcp_publish_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_tcp_fail_at = 3 * 2880 + 10;
    edacs_run_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_PENDING);
    rc |= edacs_expect(g_udp_blast_count == 3, "analog-633", "pending-tune",
                       "only the triplet after the tune landed played");

    edacs_reset_audio_hook_state();
    g_tcp_signal = EDACS_TCP_TONE;
    g_tcp_dotting_until = 960;
    g_tcp_retune_at = 2 * 960 + 100;
    g_tcp_fail_at = 2 * 2880 + 10;
    edacs_run_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect(g_tcp_read_count > 2880, "analog-633", "discarded-triplet",
                       "the old channel's dotting in a cut triplet did not end the call");
    rc |= edacs_expect(g_udp_blast_count == 3, "analog-633", "discarded-triplet", "the cut triplet did not play");
    dsd_trunk_tuning_requests_reset();
    edacs_reset_audio_hook_state();
    return rc;
}

/*
 * Discussion #717, a digital (ProVoice) grant. It never enters the analog loop, so nothing in the grant sees
 * its in-flight tune fail: edacs_trunk_tick(), which the engine runs between frames (withheld ones too), rolls it back
 * to the control channel. A tune that lands is only forgotten, so its record leaving the bounded history later cannot
 * read as a failure.
 */
static int
edacs_run_digital_failed_tune_cases(void) {
    int rc = 0;
    for (int fails = 1; fails >= 0; fails--) {
        const char* const label = fails ? "failed-tune" : "landed-tune";
        const edacs_grant_case call = {"digital-individual",
                                       edacs_standard_individual_msg1(6, 4321, 1),
                                       2345ULL,
                                       852512500L,
                                       0,
                                       6,
                                       EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL | EDACS_IS_DIGITAL,
                                       4321,
                                       2345};
        g_vc_result = DSD_TRUNK_TUNE_RESULT_PENDING;
        g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
        dsd_trunk_tuning_requests_reset();
        edacs_setup_fixture(&call);
        g_opts.frame_provoice = 1;
        edacs_install_hooks();
        edacs_process_valid_frame(&g_opts, &g_state, call.msg_1, call.msg_2);
        const uint64_t request = g_last_vc_request;
        rc |= edacs_expect(g_opts.trunk_is_tuned == 1 && g_state.edacs_tuned_lcn == 6 && request != 0U
                               && g_state.edacs_tune_request == request,
                           "digital-717", label, "the grant's tune was accepted in flight and is watched");
        edacs_trunk_tick(&g_opts, &g_state);
        rc |= edacs_expect(g_opts.trunk_is_tuned == 1 && g_state.edacs_tune_request == request && g_cc_tune_count == 0,
                           "digital-717", label, "a tune still in flight is waited for");
        dsd_trunk_tuning_request_mark_ready(request);
        dsd_trunk_tuning_request_publish(request, fails ? DSD_TRUNK_TUNE_RESULT_FAILED : DSD_TRUNK_TUNE_RESULT_OK);
        edacs_trunk_tick(&g_opts, &g_state);
        rc |= edacs_expect(g_state.edacs_tune_request == 0U, "digital-717", label, "the request is no longer watched");
        rc |= edacs_expect(dsd_trunk_tuning_pending_request() == 0U, "digital-717", label, "no frame is withheld");
        if (fails) {
            rc |= edacs_expect(g_opts.trunk_is_tuned == 0 && g_state.edacs_tuned_lcn == -1
                                   && g_state.trunk_vc_freq[0] == 0,
                               "digital-717", label, "the session is back on the control channel");
            rc |= edacs_expect(g_cc_tune_count == 1 && g_last_cc_freq == 851012500L, "digital-717", label,
                               "the control channel was tuned again once");
            dsd_call_snapshot snap = {0};
            rc |= edacs_expect(dsd_call_state_get(&g_state, 0U, &snap) > 0 && snap.phase == DSD_CALL_PHASE_ENDED,
                               "digital-717", label, "the grant's call ended");
        } else {
            rc |= edacs_expect(g_opts.trunk_is_tuned == 1 && g_state.edacs_tuned_lcn == 6 && g_cc_tune_count == 0,
                               "digital-717", label, "a landed tune stays on the voice channel");
        }
    }
    dsd_trunk_tuning_requests_reset();
    return rc;
}

/* A digital grant whose in-flight tune failed, rolled back with the control-channel tune answering @p cc_result. */
static void
edacs_roll_back_failed_grant(dsd_trunk_tune_result cc_result) {
    const edacs_grant_case call = {"digital-individual",
                                   edacs_standard_individual_msg1(6, 4321, 1),
                                   2345ULL,
                                   852512500L,
                                   0,
                                   6,
                                   EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL | EDACS_IS_DIGITAL,
                                   4321,
                                   2345};
    g_vc_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_requests_reset();
    edacs_setup_fixture(&call);
    g_opts.frame_provoice = 1;
    edacs_install_hooks();
    g_last_cc_request = 0U;
    edacs_process_valid_frame(&g_opts, &g_state, call.msg_1, call.msg_2);
    dsd_trunk_tuning_request_publish(g_last_vc_request, DSD_TRUNK_TUNE_RESULT_FAILED);
    g_cc_result = cc_result;
    edacs_trunk_tick(&g_opts, &g_state);
}

/* Settle the control-channel request @p request with @p result and tick, the retry (if one is asked for) answering
   @p retry_result. */
static void
edacs_settle_cc_return(uint64_t request, dsd_trunk_tune_result result, dsd_trunk_tune_result retry_result) {
    g_cc_result = retry_result;
    dsd_trunk_tuning_request_publish(request, result);
    edacs_trunk_tick(&g_opts, &g_state);
}

static int
edacs_expect_settled(const char* label, int cc_tunes) {
    int rc = 0;
    rc |= edacs_expect(g_opts.trunk_is_tuned == 0 && g_state.edacs_tuned_lcn == -1, "cc-return-717", label,
                       "the session reads as on the control channel");
    rc |= edacs_expect(g_state.edacs_cc_return_request == 0U, "cc-return-717", label, "nothing is watched any more");
    rc |= edacs_expect(dsd_trunk_tuning_pending_request() == 0U, "cc-return-717", label, "no frame is withheld");
    rc |= edacs_expect(g_cc_tune_count == cc_tunes, "cc-return-717", label, "the control channel was asked for");
    return rc;
}

/*
 * Discussion #717: the return to the control channel a failed grant's rollback (or eot_cc()) asks for can itself be
 * accepted in flight and then fail. The session already reads as on the control channel, so nothing else would settle
 * that failure, and it would withhold every frame for good. It is watched, asked for again while the tuner takes the
 * request, and let go when the tuner refuses: on a radio (in flight) and on rigctl or PCM-style tuning (answered at
 * once).
 */
static int
edacs_run_cc_return_failure_cases(void) {
    int rc = 0;

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_PENDING);
    const uint64_t first = g_last_cc_request;
    rc |= edacs_expect(first != 0U && g_state.edacs_cc_return_request == first, "cc-return-717", "pending-ok",
                       "the return in flight is watched");
    rc |= edacs_expect(dsd_trunk_tuning_pending_request() == first, "cc-return-717", "pending-ok",
                       "only the return in flight withholds frames");
    edacs_settle_cc_return(first, DSD_TRUNK_TUNE_RESULT_OK, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect_settled("pending-ok", 1);

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_PENDING);
    const uint64_t failed = g_last_cc_request;
    edacs_settle_cc_return(failed, DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_PENDING);
    const uint64_t retry = g_last_cc_request;
    rc |= edacs_expect(retry != failed && g_state.edacs_cc_return_request == retry && g_cc_tune_count == 2,
                       "cc-return-717", "pending-failed", "a failed return is asked for again");
    rc |= edacs_expect(dsd_trunk_tuning_pending_request() == retry, "cc-return-717", "pending-failed",
                       "the failed return no longer withholds frames, only the retry in flight");
    edacs_settle_cc_return(retry, DSD_TRUNK_TUNE_RESULT_OK, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect_settled("pending-failed", 2);

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_PENDING);
    edacs_settle_cc_return(g_last_cc_request, DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_FAILED);
    rc |= edacs_expect_settled("pending-failed-retry-refused", 2);

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_FAILED);
    rc |= edacs_expect_settled("refused-at-once", 1);

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect_settled("answered-at-once", 1);

    /* The end of a call's return (eot_cc()) is the same request: accepted in flight, failed, asked for again. */
    g_vc_result = DSD_TRUNK_TUNE_RESULT_OK;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    dsd_trunk_tuning_requests_reset();
    edacs_setup_eot_fixture();
    g_opts.frame_provoice = 1;
    edacs_install_hooks();
    eot_cc(&g_opts, &g_state);
    const uint64_t eot_return = g_last_cc_request;
    rc |= edacs_expect(eot_return != 0U && g_state.edacs_cc_return_request == eot_return, "cc-return-717", "eot",
                       "the end of a call's return in flight is watched");
    edacs_settle_cc_return(eot_return, DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect(g_cc_tune_count == 2 && g_state.edacs_cc_return_request == 0U
                           && dsd_trunk_tuning_pending_request() == 0U,
                       "cc-return-717", "eot", "a failed end-of-call return is asked for again and lands");

    dsd_trunk_tuning_requests_reset();
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    return rc;
}

static int
edacs_hook_tuner_taken(const dsd_opts* opts, const dsd_state* state) {
    (void)opts;
    (void)state;
    return 0;
}

/* The receiver handed to another owner while EDACS waits on its control-channel return: nothing is asked for again
   when that return then fails, the failure is let go, and nothing stays watched. */
static int
edacs_expect_handed_over(const char* label) {
    int rc = 0;
    rc |= edacs_expect(g_cc_tune_count == 1, "handover-717", label, "the old control channel was not asked for again");
    rc |= edacs_expect(g_state.edacs_cc_return_request == 0U, "handover-717", label, "nothing is watched any more");
    return rc;
}

/* An EDACS digital grant to LCN 6 whose tune is in flight, in a trunked EDACS session. */
static uint64_t
edacs_start_pending_grant(void) {
    const edacs_grant_case call = {"digital-individual",
                                   edacs_standard_individual_msg1(6, 4321, 1),
                                   2345ULL,
                                   852512500L,
                                   0,
                                   6,
                                   EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL | EDACS_IS_DIGITAL,
                                   4321,
                                   2345};
    g_vc_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_requests_reset();
    edacs_setup_fixture(&call);
    g_opts.frame_provoice = 1;
    edacs_install_hooks();
    edacs_process_valid_frame(&g_opts, &g_state, call.msg_1, call.msg_2);
    return g_last_vc_request;
}

/*
 * Discussion #717: a failure EDACS no longer owns is not EDACS's to settle. (1) A mode change and a newer tune between
 * frames: the failed grant's tune was retired by the newer one's success, and the call now in slot 0, the tuned flag,
 * the frequencies and the crypto are the new owner's; EDACS forgets its grant and touches none of them. (2) Trunking
 * turned off while a tune is in flight: its failure stays in the tuning ledger for the engine, which reconciles the
 * tuner frequency with the radio before it retires a failure no trunking owns; EDACS only forgets it, and does not
 * come back to it.
 */
static int
edacs_run_handed_over_teardown_cases(void) {
    int rc = 0;

    const uint64_t grant = edacs_start_pending_grant();
    dsd_trunk_tuning_request_publish(grant, DSD_TRUNK_TUNE_RESULT_FAILED);
    g_opts.frame_provoice = 0;                               /* another mode */
    const uint64_t newer = dsd_trunk_tuning_request_begin(); /* its retune, which lands */
    dsd_trunk_tuning_request_mark_ready(newer);
    dsd_trunk_tuning_request_publish(newer, DSD_TRUNK_TUNE_RESULT_OK);
    g_state.trunk_vc_freq[0] = 853000000L; /* the new owner's call */
    g_state.payload_algid = 0x84;
    edacs_trunk_tick(&g_opts, &g_state);
    dsd_call_snapshot slot0 = {0};
    rc |= edacs_expect(g_opts.trunk_is_tuned == 1 && g_state.trunk_vc_freq[0] == 853000000L
                           && g_state.payload_algid == 0x84,
                       "handover-717", "mode-change", "the new owner's tuned state, frequency and crypto stand");
    rc |= edacs_expect(dsd_call_state_get(&g_state, 0U, &slot0) > 0 && slot0.phase == DSD_CALL_PHASE_ACTIVE,
                       "handover-717", "mode-change", "the call in slot 0 was not ended");
    rc |= edacs_expect(g_state.edacs_tune_request == 0U && g_cc_tune_count == 0, "handover-717", "mode-change",
                       "EDACS forgot its grant and tuned nothing");

    const uint64_t off_grant = edacs_start_pending_grant();
    g_opts.trunk_enable = 0;
    dsd_trunk_tuning_request_publish(off_grant, DSD_TRUNK_TUNE_RESULT_FAILED);
    edacs_trunk_tick(&g_opts, &g_state);
    rc |= edacs_expect(dsd_trunk_tuning_pending_request() == off_grant && g_state.edacs_tune_request == 0U
                           && g_cc_tune_count == 0,
                       "handover-717", "trunking-off-grant", "the failed grant is left for the engine and forgotten");

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_PENDING);
    const uint64_t off_return = g_last_cc_request;
    g_opts.trunk_enable = 0;
    edacs_settle_cc_return(off_return, DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect(dsd_trunk_tuning_pending_request() == off_return && g_state.edacs_cc_return_request == 0U
                           && g_cc_tune_count == 1,
                       "handover-717", "trunking-off-return", "the failed return is left for the engine and forgotten");
    dsd_trunk_tuning_retire_failed_requests_through(off_return); /* the engine's reconcile and retire */
    edacs_trunk_tick(&g_opts, &g_state);
    rc |= edacs_expect(dsd_trunk_tuning_pending_request() == 0U && g_cc_tune_count == 1, "handover-717",
                       "trunking-off-return", "EDACS does not come back to it");
    return rc;
}

/*
 * Discussion #717: a return to the control channel EDACS is waiting on belongs to the receiver it was asked of. When
 * the receiver is handed to another owner before that return fails, EDACS must not retune it to the old control
 * channel: an input or device switch (the tuning ledger reset), a typed tune (a carrier boundary; the io_control leg
 * leaves the ledger alone), a trunk-scan park (another owner's newer request), or a tuner a scan or a manual tune owns.
 * Nor does a grant whose tune the ledger no longer knows retune anything.
 */
static int
edacs_run_handed_over_recovery_cases(void) {
    int rc = 0;

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_PENDING);
    dsd_trunk_tuning_requests_reset(); /* an input or device switch */
    edacs_trunk_tick(&g_opts, &g_state);
    rc |= edacs_expect_handed_over("input-switch");

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_PENDING);
    g_state.carrier_seq++; /* a typed tune's carrier boundary */
    edacs_settle_cc_return(g_last_cc_request, DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect_handed_over("typed-tune");
    rc |= edacs_expect(dsd_trunk_tuning_pending_request() == 0U, "handover-717", "typed-tune",
                       "the failed return no longer withholds frames");

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_PENDING);
    const uint64_t pending_return = g_last_cc_request;
    const uint64_t park = dsd_trunk_tuning_request_begin(); /* a trunk-scan park to another target */
    dsd_trunk_tuning_request_mark_ready(park);
    dsd_trunk_tuning_request_publish(park, DSD_TRUNK_TUNE_RESULT_OK);
    edacs_settle_cc_return(pending_return, DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect_handed_over("trunk-scan-park");

    edacs_roll_back_failed_grant(DSD_TRUNK_TUNE_RESULT_PENDING);
    dsd_trunk_tuning_hooks taken = {0};
    taken.tune_to_freq_request = edacs_hook_tune_to_freq;
    taken.tune_to_cc_request = edacs_hook_tune_to_cc;
    taken.tuner_free_for_protocol = edacs_hook_tuner_taken; /* a trunk scan, a -Y scan or a manual tune owns it */
    dsd_trunk_tuning_hooks_set(taken);
    edacs_settle_cc_return(g_last_cc_request, DSD_TRUNK_TUNE_RESULT_FAILED, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect_handed_over("tuner-taken");
    edacs_install_hooks();

    /* A grant in flight across an input switch: its failure is no longer EDACS's to roll back with a retune. */
    const edacs_grant_case call = {"digital-individual",
                                   edacs_standard_individual_msg1(6, 4321, 1),
                                   2345ULL,
                                   852512500L,
                                   0,
                                   6,
                                   EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL | EDACS_IS_DIGITAL,
                                   4321,
                                   2345};
    g_vc_result = DSD_TRUNK_TUNE_RESULT_PENDING;
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    dsd_trunk_tuning_requests_reset();
    edacs_setup_fixture(&call);
    g_opts.frame_provoice = 1;
    edacs_install_hooks();
    edacs_process_valid_frame(&g_opts, &g_state, call.msg_1, call.msg_2);
    dsd_trunk_tuning_requests_reset(); /* the switch drops the grant's request */
    edacs_trunk_tick(&g_opts, &g_state);
    rc |=
        edacs_expect(g_cc_tune_count == 0 && g_state.edacs_tune_request == 0U && g_state.edacs_cc_return_request == 0U,
                     "handover-717", "grant-across-switch", "no control channel was asked for, nothing is watched");

    rc |= edacs_run_handed_over_teardown_cases();
    dsd_trunk_tuning_requests_reset();
    g_cc_result = DSD_TRUNK_TUNE_RESULT_OK;
    return rc;
}

#ifdef USE_RADIO
/* An analog call on a fake RTL stream (issue #625): a 1 kHz tone up to g_call_drop samples, noise after, with each
   sample's squelch flag closed from g_call_drop + g_call_flag_delay (or from g_call_flags), except over a blip that
   inverts it. Reads past g_call_cap fail, which shuts the loop down: a call no squelch ends runs to it. */
static long g_call_drop = 0;
static long g_call_cap = 0;
static long g_call_flag_delay = 0;
static const uint8_t* g_call_flags = NULL;
static long g_call_flags_len = 0;
static long g_call_blip_at = -1;
static long g_call_blip_len = 0;
static int g_call_status_active = 1;
static unsigned int g_call_rate_hz = 48000U;
static uint32_t g_call_noise = 1U;
/* An open carrier with no modulation: silence up to g_call_drop. */
static int g_call_unmodulated = 0;
static long g_call_blasted = 0;
static long g_call_loud_after_close = 0;
static long g_call_loud_before_drop = 0;

static uint8_t
edacs_call_flag(long i) {
    if (g_call_flags) {
        return i < g_call_flags_len ? g_call_flags[i] : (uint8_t)DSD_SQUELCH_FLAG_CLOSED;
    }
    int closed = i >= g_call_drop + g_call_flag_delay;
    if (g_call_blip_at >= 0 && i >= g_call_blip_at && i < g_call_blip_at + g_call_blip_len) {
        closed = !closed;
    }
    return closed ? (uint8_t)DSD_SQUELCH_FLAG_CLOSED : 0U;
}

static float
edacs_call_sample(long i) {
    if (i < g_call_drop) {
        if (g_call_unmodulated) {
            return 0.0f;
        }
        return 8000.0f * (float)sin(2.0 * 3.14159265358979323846 * 1000.0 * (double)i / (double)g_call_rate_hz);
    }
    g_call_noise = (g_call_noise * 1664525U) + 1013904223U;
    return (float)((int)(g_call_noise >> 16) - 32768) * 0.25f;
}

static int
edacs_call_read_ex(void* rtl_ctx, float* out, uint8_t* flags, size_t count, int* out_got) {
    (void)rtl_ctx;
    const long index = (long)g_rtl_read_count;
    if (out_got != NULL) {
        *out_got = 0;
    }
    if (out == NULL || out_got == NULL || count != 1U || index >= g_call_cap) {
        return -1;
    }
    g_rtl_read_count++;
    out[0] = edacs_call_sample(index);
    if (flags != NULL) {
        flags[0] = edacs_call_flag(index);
    }
    *out_got = 1;
    return 0;
}

static int
edacs_call_read(void* rtl_ctx, float* out, size_t count, int* out_got) {
    return edacs_call_read_ex(rtl_ctx, out, NULL, count, out_got);
}

/* Issue #518 B10: while set, the stream's lanes carry unrelated signals: the voice lane the reference signal, 1 kHz at
   3 kHz deviation at the monitor's scale (0.125 peak, before the `vol` trim), the normalised samples a 1.7 kHz tone at
   20000 peak. */
static int g_call_reference = 0;

/* Issue #518: a stream that cannot carry the voice lane. Under g_call_no_read_lanes no read_lanes hook is installed;
   under g_call_lane_unavailable the stream says it has no lane buffer (the ring's allocation failed), and its voice
   lane reads 0 as the real ring's does then. */
static int g_call_no_read_lanes = 0;
static int g_call_lane_unavailable = 0;

static int
edacs_call_voice_lane_available(void) {
    return g_call_lane_unavailable ? 0 : 1;
}

/* The stream's voice lane beside it (issue #518): the same signal at the RTL monitor's scale, where the 8000 peak tone
   reads 0.25; or, under g_call_reference, the reference beside an unrelated normalised signal. */
static int
edacs_call_read_lanes(void* rtl_ctx, float* out, float* voice, uint8_t* flags, size_t count, int* out_got,
                      int want_no_stream) {
    (void)want_no_stream;
    const int rc = edacs_call_read_ex(rtl_ctx, out, flags, count, out_got);
    if (rc != 0) {
        return rc;
    }
    const double t = (double)(g_rtl_read_count - 1) / (double)g_call_rate_hz;
    if (g_call_reference) {
        out[0] = (float)(20000.0 * sin(2.0 * 3.14159265358979323846 * 1700.0 * t));
    }
    if (voice != NULL) {
        voice[0] =
            g_call_reference ? (float)(0.125 * sin(2.0 * 3.14159265358979323846 * 1000.0 * t)) : out[0] / 32000.0f;
        if (g_call_lane_unavailable) {
            voice[0] = 0.0f;
        }
    }
    return rc;
}

/* Issue #518 B10: each voice-lane request (1 on, 0 off) and the stream reads made by then; a call whose tune is
   refused at once; the call's RTL `vol` trim and analog gain (`-n`, 0 auto). */
static int g_call_tune_refused = 0;
static int g_call_volume = 2;
static float g_call_gain_a = 0.0f;
static int g_lane_requests[8];
static long g_lane_request_reads[8];
static int g_lane_request_count = 0;

static void
edacs_call_set_voice_lane(int enable) {
    if (g_lane_request_count < 8) {
        g_lane_requests[g_lane_request_count] = enable;
        g_lane_request_reads[g_lane_request_count] = (long)g_rtl_read_count;
    }
    g_lane_request_count++;
}

static double
edacs_call_return_pwr(const void* rtl_ctx) {
    (void)rtl_ctx;
    return (long)g_rtl_read_count > g_call_drop ? 1e-9 : 1.0;
}

static int
edacs_call_squelch_status(const void* rtl_ctx, dsd_rtl_squelch_status* out) {
    (void)rtl_ctx;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->active = g_call_status_active;
    out->plan_valid = 1;
    return 0;
}

static unsigned int
edacs_call_output_rate_hz(void) {
    return g_call_rate_hz;
}

/* The UDP analog output: each 960-sample block in order, whether it played anything after the gate closed, and
   whether the call before the drop played at all. The output runs at 48 kHz whatever rate the stream is read at (issue
   #633), so output sample @p at is input time at * rate / 48000. */
/* Issue #518 B10: what the UDP output played after its first triplet: sum of squares, count and peak. */
static double g_call_played_sum_sq = 0.0;
static long g_call_played_count = 0;
static int g_call_played_peak = 0;

static void
edacs_call_blast_analog(const dsd_opts* opts, dsd_state* state, size_t nsam, const void* data) {
    (void)opts;
    (void)state;
    const short* block = (const short*)data;
    const long count = (long)(nsam / sizeof(short));
    for (long k = 0; k < count && block != NULL && g_call_blasted >= (long)EDACS_ANALOG_TRIPLET_SAMPLES; k++) {
        g_call_played_sum_sq += (double)block[k] * (double)block[k];
        g_call_played_peak = abs(block[k]) > g_call_played_peak ? abs(block[k]) : g_call_played_peak;
        g_call_played_count++;
    }
    for (long k = 0; k < count && block != NULL; k++) {
        const int64_t at = (int64_t)(g_call_blasted + k) * (int64_t)g_call_rate_hz;
        const int loud = block[k] != 0;
        if (loud && at >= (int64_t)(g_call_drop + g_call_flag_delay) * EDACS_ANALOG_RATE_HZ && g_call_blip_len == 0
            && g_call_flags == NULL) {
            g_call_loud_after_close++;
        }
        if (loud && at < (int64_t)g_call_drop * EDACS_ANALOG_RATE_HZ) {
            g_call_loud_before_drop++;
        }
    }
    g_call_blasted += count;
}

typedef struct {
    long reads;
    int released;
} edacs_call_result;

/* The stream's input level while g_call_level_hook is set: a fresh clipping reading off an RTL dongle, as the stream
   publishes it once per block; each read counted. */
static int g_call_level_hook = 0;
static long g_call_level_reads = 0;

static int
edacs_call_input_level(dsd_input_level_snapshot* out) {
    g_call_level_reads++;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->source = DSD_INPUT_LEVEL_SOURCE_RTL_CU8;
    out->status = DSD_INPUT_LEVEL_CLIPPING;
    out->rms_dbfs = -3.0;
    out->peak_dbfs = 0.0;
    out->clip_pct = 12.5;
    out->sample_count = 65536U;
    out->updated_ms = dsd_realtime_mono_ms();
    return 0;
}

/* One analog group call under squelch @p mode, granted on LCN 4 and played to its end. */
static edacs_call_result
edacs_run_analog_call(int mode) {
    static int call_dibit_buf[900256];
    static int call_payload_buf[900256];
    static int rtl_ctx_token;
    edacs_reset_audio_hook_state();
    edacs_setup_state_fixture(0);
    if (g_call_tune_refused) {
        g_vc_result = DSD_TRUNK_TUNE_RESULT_FAILED;
    }
    g_opts.trunk_tune_group_calls = 1;
    g_opts.audio_in_type = AUDIO_IN_RTL;
    /* The monitor's default trim, which the voice lane runs under as the monitor's audio does (issue #518). */
    g_opts.rtl_volume_multiplier = g_call_volume;
    g_opts.audio_gainA = g_call_gain_a;
    g_opts.audio_out = 1;
    g_opts.audio_out_type = 8;
    g_opts.slot1_on = 1;
    g_opts.rtl_squelch_mode = mode;
    g_opts.rtl_squelch_margin_db = 10;
    g_opts.rtl_squelch_level = mode == DSD_SQUELCH_MODE_LEVEL ? dB_to_pwr(-60.0) : 0.0;
    g_state.rtl_ctx = (struct RtlSdrContext*)&rtl_ctx_token;
    g_state.synctype = DSD_SYNC_EDACS_POS;
    g_state.dibit_buf = call_dibit_buf;
    g_state.dmr_payload_buf = call_payload_buf;
    g_state.dibit_buf_p = call_dibit_buf + 200;
    g_state.dmr_payload_p = call_payload_buf + 200;
    dsd_rtl_stream_io_hooks_set(&(dsd_rtl_stream_io_hooks){
        .read = edacs_call_read,
        .return_pwr = edacs_call_return_pwr,
        .read_ex = edacs_call_read_ex,
        .squelch_status = edacs_call_squelch_status,
        .read_lanes = g_call_no_read_lanes ? NULL : edacs_call_read_lanes,
        .set_voice_lane = edacs_call_set_voice_lane,
        .voice_lane_available = edacs_call_voice_lane_available,
    });
    g_lane_request_count = 0;
    dsd_rtl_stream_metrics_hooks rates;
    DSD_MEMSET(&rates, 0, sizeof(rates));
    rates.output_rate_hz = edacs_call_output_rate_hz;
    rates.input_level = g_call_level_hook ? edacs_call_input_level : NULL;
    g_call_level_reads = 0;
    dsd_rtl_stream_metrics_hooks_set(&rates);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast_analog = edacs_call_blast_analog});
    g_call_noise = 1U;
    g_call_blasted = 0;
    g_call_loud_after_close = 0;
    g_call_loud_before_drop = 0;
    g_call_played_sum_sq = 0.0;
    g_call_played_count = 0;
    g_call_played_peak = 0;
    g_process_last_source = -1;

    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_group_msg1(0, 4, 321, 1234),
                              edacs_standard_group_msg2(1234));
    edacs_call_result result = {(long)g_rtl_read_count, !dsd_exitflag_load()};
    dsd_exitflag_store(0);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    edacs_reset_audio_hook_state();
    dsd_state_ext_free_all(&g_state);
    return result;
}

/* The stream samples a triplet reads at @p rate_hz: a triplet is 2880 samples at EDACS_ANALOG_RATE_HZ, the rate EDACS
   analog voice runs at whatever rate it is read at (issue #633), so 1440 at 24 kHz. */
static long
edacs_triplet_reads(unsigned int rate_hz) {
    return ((long)EDACS_ANALOG_TRIPLET_SAMPLES * (long)rate_hz) / (long)EDACS_ANALOG_RATE_HZ;
}

/* The stream samples a closed run of @p run samples at EDACS_ANALOG_RATE_HZ spans at @p rate_hz. */
static long
edacs_run_reads(long run, unsigned int rate_hz) {
    return (run * (long)rate_hz) / (long)EDACS_ANALOG_RATE_HZ;
}

/* Where the level squelch releases a call read at @p rate_hz (24 or 48 kHz, where a triplet reads a whole number of
   samples) whose carrier drops at sample @p drop: it reads the power once per triplet's end, and five closed readings
   end the call. */
static long
edacs_level_release(long drop, unsigned int rate_hz) {
    const long t = edacs_triplet_reads(rate_hz);
    return ((drop / t) + 5) * t;
}

static void
edacs_call_defaults(long drop, unsigned int rate_hz) {
    g_call_drop = drop;
    g_call_cap = drop + (12L * EDACS_ANALOG_TRIPLET_SAMPLES);
    g_call_flag_delay = 0;
    g_call_flags = NULL;
    g_call_flags_len = 0;
    g_call_blip_at = -1;
    g_call_blip_len = 0;
    g_call_status_active = 1;
    g_call_rate_hz = rate_hz;
    g_call_unmodulated = 0;
}

/* The RF level warning during an analog call: the call loop reads the stream itself, never through getSymbol(), whose
   symbol path publishes the stream's level every 64 symbols, so the loop publishes it once per triplet it plays. A
   stream that reports clipping warns and toasts with the RF advice, from at most one level read per triplet the call
   read (never one per sample), at 48 kHz and on a 24 kHz stream EDACS converts. On audio input nothing reads the
   stream's level. */
static int
edacs_run_rf_level_warning_cases(void) {
    static const unsigned int rates[2] = {48000U, 24000U};
    int rc = 0;
    for (int r = 0; r < 2; r++) {
        edacs_call_defaults(8L * edacs_triplet_reads(rates[r]), rates[r]);
        g_call_level_hook = 1;
        const edacs_call_result call = edacs_run_analog_call(DSD_SQUELCH_MODE_LEVEL);
        g_call_level_hook = 0;
        const long triplets = call.reads / edacs_triplet_reads(rates[r]);
        const char* name = r == 0 ? "rf-level" : "rf-level-converted";
        if (g_call_level_reads <= 0 || g_call_level_reads > triplets) {
            DSD_FPRINTF(stderr, "  %s: %ld level reads over %ld stream reads (%ld triplets)\n", name,
                        g_call_level_reads, call.reads, triplets);
        }
        rc |= edacs_expect(call.released && triplets >= 8L, name, "call", "the call plays and ends on its squelch");
        rc |= edacs_expect(g_call_level_reads > 0 && g_call_level_reads <= triplets, name, "reads",
                           "the call reads the stream's level once per triplet at most");
        rc |= edacs_expect(g_state.input_level.status == DSD_INPUT_LEVEL_CLIPPING
                               && g_state.input_level.source == DSD_INPUT_LEVEL_SOURCE_RTL_CU8,
                           name, "level", "the call publishes the stream's level");
        rc |= edacs_expect(g_state.input_level_last_toast_time != 0
                               && g_state.input_level_last_toast_status == DSD_INPUT_LEVEL_CLIPPING
                               && g_state.input_level_last_toast_source == DSD_INPUT_LEVEL_SOURCE_RTL_CU8
                               && strstr(g_state.ui_msg, "lower RF gain") != NULL,
                           name, "warning", "clipping on the voice channel warns and toasts the RF advice");
    }

    edacs_reset_audio_hook_state();
    dsd_rtl_stream_metrics_hooks levels;
    DSD_MEMSET(&levels, 0, sizeof(levels));
    levels.input_level = edacs_call_input_level;
    dsd_rtl_stream_metrics_hooks_set(&levels);
    g_call_level_reads = 0;
    g_tcp_signal = EDACS_TCP_DOTTING;
    g_tcp_fail_at = 4 * 2880;
    edacs_run_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect(g_call_level_reads == 0, "rf-level-audio", "reads", "a call on audio input reads no RF level");
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(&g_state);
    edacs_reset_audio_hook_state();
    return rc;
}

/* Issue #518 B10: an analog call on an RTL input asks for the stream's voice lane before its tune, so every sample of
   the voice channel carries it, and stops it when the call ends; a tune refused at once stops it again; a digital
   call, or one on audio input, never asks for it. */
static int
edacs_run_voice_lane_request_cases(void) {
    int rc = 0;
    edacs_call_defaults(4L * edacs_triplet_reads(48000U), 48000U);
    const edacs_call_result call = edacs_run_analog_call(DSD_SQUELCH_MODE_LEVEL);
    rc |= edacs_expect(
        call.released && g_lane_request_count == 2 && g_lane_requests[0] == 1 && g_lane_request_reads[0] == 0
            && g_lane_requests[1] == 0 && g_lane_request_reads[1] == call.reads,
        "analog-b10", "voice-lane", "the call asks for the lane before it reads and stops it at its end");

    edacs_call_defaults(4L * edacs_triplet_reads(48000U), 48000U);
    g_call_tune_refused = 1;
    const edacs_call_result refused = edacs_run_analog_call(DSD_SQUELCH_MODE_LEVEL);
    g_call_tune_refused = 0;
    rc |= edacs_expect(refused.reads == 0 && g_lane_request_count == 2 && g_lane_requests[0] == 1
                           && g_lane_requests[1] == 0,
                       "analog-b10", "voice-lane", "a refused tune stops the lane it asked for");

    edacs_reset_audio_hook_state();
    dsd_rtl_stream_io_hooks_set(&(dsd_rtl_stream_io_hooks){.set_voice_lane = edacs_call_set_voice_lane});
    g_lane_request_count = 0;
    g_tcp_signal = EDACS_TCP_DOTTING;
    g_tcp_fail_at = 2880;
    edacs_run_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    rc |= edacs_expect(g_lane_request_count == 0, "analog-b10", "voice-lane", "a call on audio input never asks");
    dsd_state_ext_free_all(&g_state);
    edacs_reset_audio_hook_state();
    return rc;
}

/* Issue #518 B10: on an RTL input an analog call plays the stream's voice lane at the RTL monitor's calibration, never
   the normalised samples the release register reads. At a fixed `-n 50` the reference signal on the lane (0.125 peak,
   at the default `vol` 2) plays at -12 dBFS peak and -15 dBFS RMS, whatever the normalised samples carry (here an
   unrelated tone at another level), 6 dB lower at `vol` 1, at 48 kHz and on a 24 kHz stream EDACS converts, through
   the chain's RTL monitor source. The fake publishes no de-emphasis gain, so the chain's is 1. */
static int
edacs_run_voice_lane_level_cases(void) {
    static const unsigned int rates[2] = {48000U, 24000U};
    static const int volumes[2] = {2, 1};
    int rc = 0;
    for (int r = 0; r < 2; r++) {
        for (int v = 0; v < 2; v++) {
            const long reads = 10L * edacs_triplet_reads(rates[r]);
            edacs_call_defaults(reads, rates[r]);
            g_call_cap = reads;
            g_call_reference = 1;
            g_call_volume = volumes[v];
            g_call_gain_a = 50.0f;
            (void)edacs_run_analog_call(DSD_SQUELCH_MODE_LEVEL);
            g_call_reference = 0;
            g_call_volume = 2;
            g_call_gain_a = 0.0f;
            const double rms_db =
                g_call_played_count > 0
                    ? 10.0 * log10(g_call_played_sum_sq / (double)g_call_played_count / (32768.0 * 32768.0))
                    : -200.0;
            const double peak_db = 20.0 * log10(((double)g_call_played_peak + 1e-9) / 32768.0);
            const double want_drop = v == 0 ? 0.0 : 6.0206;
            const int ok = g_call_played_count > 2L * EDACS_ANALOG_TRIPLET_SAMPLES
                           && fabs(rms_db - (-15.0 - want_drop)) < 0.2 && fabs(peak_db - (-12.0 - want_drop)) < 0.2;
            if (!ok) {
                DSD_FPRINTF(stderr, "  %u Hz, vol %d: played %.2f dBFS RMS, %.2f dBFS peak over %ld samples\n",
                            rates[r], volumes[v], rms_db, peak_db, g_call_played_count);
            }
            rc |=
                edacs_expect(ok, "analog-b10", "voice-lane-level",
                             "the lane's reference plays at -n 50's level, -12 dBFS peak at vol 2, 6 dB down at vol 1");
            rc |= edacs_expect(g_process_last_source == (int)DSD_ANALOG_AUDIO_SOURCE_RTL_MONITOR, "analog-b10",
                               "voice-lane-level", "the chain runs the lane as RTL monitor audio");
        }
    }
    return rc;
}

/* Issue #518: where the stream cannot carry the voice lane (no read_lanes hook, or a lane buffer that was not
   allocated) an analog call plays the FSK samples it read before the lane, through the chain as FSK audio, never the
   silence the missing lane reads. At a fixed `-n 50` the stream's 1 kHz tone at 8000 peak plays at the FSK source's
   level, 48 kHz in and out; and the lane is not asked for, since its work would go nowhere. */
static int
edacs_run_voice_lane_fallback_cases(void) {
    int rc = 0;
    for (int c = 0; c < 2; c++) {
        const long reads = 10L * edacs_triplet_reads(48000U);
        edacs_call_defaults(reads, 48000U);
        g_call_cap = reads;
        g_call_no_read_lanes = c == 0;
        g_call_lane_unavailable = c == 1;
        g_call_gain_a = 50.0f;
        (void)edacs_run_analog_call(DSD_SQUELCH_MODE_LEVEL);
        g_call_no_read_lanes = 0;
        g_call_lane_unavailable = 0;
        g_call_gain_a = 0.0f;
        const char* why = c == 0 ? "no read_lanes hook" : "no lane buffer";
        const double rms_db =
            g_call_played_count > 0
                ? 10.0 * log10((g_call_played_sum_sq / (double)g_call_played_count) / (32768.0 * 32768.0))
                : -200.0;
        const double want_db =
            20.0
            * log10((8000.0 * dsd_analog_audio_source_gain(DSD_ANALOG_AUDIO_SOURCE_RTL_FSK)) / (sqrt(2.0) * 32768.0));
        const int ok = g_call_played_count > 2L * EDACS_ANALOG_TRIPLET_SAMPLES && fabs(rms_db - want_db) < 0.5;
        if (!ok) {
            DSD_FPRINTF(stderr, "  %s: played %.2f dBFS RMS over %ld samples, want %.2f\n", why, rms_db,
                        g_call_played_count, want_db);
        }
        rc |= edacs_expect(ok, "analog-b10", "voice-lane-fallback",
                           "without a voice lane the call plays its FSK samples at the FSK source's level");
        rc |= edacs_expect(g_process_last_source == (int)DSD_ANALOG_AUDIO_SOURCE_RTL_FSK, "analog-b10",
                           "voice-lane-fallback", "the chain runs the FSK samples as FSK audio");
        int asked = 0;
        for (int i = 0; i < g_lane_request_count && i < 8; i++) {
            asked |= g_lane_requests[i];
        }
        rc |= edacs_expect(asked == 0, "analog-b10", "voice-lane-fallback", "a stream without the lane is not asked");
    }
    return rc;
}

/* Under AUTO and NOISE an analog call ends on the gate within the level squelch's time of its carrier dropping, at
   every drop phase and closing delay up to the bound, and its tail plays silence. A 24 kHz stream runs at 48 kHz too
   (issue #633): its triplets, the gate's hold and the level squelch's readings all count 48 kHz samples. */
static int
edacs_run_analog_call_release_cases(void) {
    int rc = 0;
    const double phases[4] = {0.0, 0.25, 0.5, 0.99};
    const unsigned int rates[2] = {24000U, 48000U};
    const int modes[2] = {DSD_SQUELCH_MODE_AUTO, DSD_SQUELCH_MODE_NOISE};
    for (int r = 0; r < 2; r++) {
        const long t = edacs_triplet_reads(rates[r]);
        const long bound = (DSD_SQUELCH_CLOSE_DELAY_MS * (long)rates[r]) / 1000L;
        const long hold = edacs_run_reads((long)edacs_gate_hold_samples(EDACS_ANALOG_RATE_HZ), rates[r]);
        for (int f = 0; f < 4; f++) {
            const long drop = (4L * t) + (long)(phases[f] * (double)t);
            edacs_call_defaults(drop, rates[r]);
            const edacs_call_result level = edacs_run_analog_call(DSD_SQUELCH_MODE_LEVEL);
            rc |= edacs_expect(level.released && level.reads == edacs_level_release(drop, rates[r]), "analog-call",
                               "level", "the level squelch ends the call on its fifth closed reading");
            for (int m = 0; m < 2; m++) {
                for (int d = 0; d < 3; d++) {
                    edacs_call_defaults(drop, rates[r]);
                    g_call_flag_delay = (bound * d) / 2;
                    const edacs_call_result gate = edacs_run_analog_call(modes[m]);
                    const int in_time =
                        gate.released && gate.reads >= drop + g_call_flag_delay + hold && gate.reads <= level.reads;
                    if (!in_time) {
                        DSD_FPRINTF(stderr,
                                    "  %s at %u Hz, drop %ld, delay %ld: released %d after %ld samples (level %ld)\n",
                                    modes[m] == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto", rates[r], drop,
                                    g_call_flag_delay, gate.released, gate.reads, level.reads);
                    }
                    rc |= edacs_expect(in_time, "analog-call", modes[m] == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto",
                                       "the gate ends the call within the level squelch's time");
                    rc |= edacs_expect(g_call_loud_before_drop > 0 && g_call_loud_after_close == 0, "analog-call",
                                       "audio", "the call plays and its closed tail is silence");
                }
            }
        }
    }
    return rc;
}

/* Issue #574: through a whole analog call the stamp follows the squelch the call runs, never the audio's level: a
   granted channel whose every sample the dynamic squelch closes (an empty channel) stamps nothing, nor does one whose
   power stays under the level squelch, while an open carrier with no modulation stamps as a modulated one does. */
static int
edacs_run_analog_call_stamp_cases(void) {
    static const struct {
        const char* tag;
        int mode;
        long drop_triplets;
        int unmodulated;
        int want_stamp;
    } cases[] = {
        {"empty channel under the dynamic squelch", DSD_SQUELCH_MODE_AUTO, 0, 0, 0},
        {"empty channel under the level squelch", DSD_SQUELCH_MODE_LEVEL, 0, 0, 0},
        {"unmodulated carrier under the dynamic squelch", DSD_SQUELCH_MODE_AUTO, 4, 1, 1},
        {"unmodulated carrier under the level squelch", DSD_SQUELCH_MODE_LEVEL, 4, 1, 1},
        {"modulated carrier under the dynamic squelch", DSD_SQUELCH_MODE_AUTO, 4, 0, 1},
    };

    int rc = 0;
    dsd_audio_activity_arm();
    for (size_t c = 0U; c < sizeof(cases) / sizeof(cases[0]); c++) {
        edacs_call_defaults(cases[c].drop_triplets * EDACS_ANALOG_TRIPLET_SAMPLES, 48000U);
        g_call_unmodulated = cases[c].unmodulated;
        dsd_audio_activity_reset();
        const edacs_call_result call = edacs_run_analog_call(cases[c].mode);
        uint64_t stamp = 0U;
        dsd_audio_activity_read(&stamp, NULL);
        rc |= edacs_expect(call.released, "analog-call-stamp", cases[c].tag, "the call ended on its squelch");
        if ((stamp != 0U) != cases[c].want_stamp) {
            DSD_FPRINTF(stderr, "  %s: stamp %d, want %d\n", cases[c].tag, stamp != 0U, cases[c].want_stamp);
        }
        rc |= edacs_expect((stamp != 0U) == cases[c].want_stamp, "analog-call-stamp", cases[c].tag,
                           "the call stamps exactly when its squelch opened");
    }
    edacs_call_defaults(0, 48000U);
    dsd_audio_activity_reset();
    return rc;
}

/* A false open in the tail restarts the hold; a false close inside the call never ends it; a stream whose status
   says no gate runs ends nothing on its flags. */
static int
edacs_run_analog_call_disturbance_cases(void) {
    int rc = 0;
    const long t = EDACS_ANALOG_TRIPLET_SAMPLES;
    const long ms = 48;
    const long hold = (long)edacs_gate_hold_samples(48000);
    const long blips[2] = {20L * ms, 40L * ms};
    for (int b = 0; b < 2; b++) {
        const long drop = (4L * t) + (t / 2);
        edacs_call_defaults(drop, 48000U);
        g_call_blip_at = drop + t;
        g_call_blip_len = blips[b];
        const edacs_call_result tail = edacs_run_analog_call(DSD_SQUELCH_MODE_AUTO);
        rc |= edacs_expect(tail.released && tail.reads >= g_call_blip_at + g_call_blip_len + hold, "analog-call",
                           "tail-burst", "an open burst in the tail restarts the hold");

        const long late_drop = 9L * t;
        edacs_call_defaults(late_drop, 48000U);
        g_call_blip_at = 3L * t;
        g_call_blip_len = blips[b];
        const edacs_call_result mid = edacs_run_analog_call(DSD_SQUELCH_MODE_AUTO);
        rc |= edacs_expect(mid.released && mid.reads >= late_drop + hold, "analog-call", "mid-blip",
                           "a closed blip inside the call does not end it");
    }

    edacs_call_defaults((4L * t) + (t / 2), 48000U);
    g_call_status_active = 0;
    const edacs_call_result inactive = edacs_run_analog_call(DSD_SQUELCH_MODE_AUTO);
    rc |= edacs_expect(!inactive.released && inactive.reads == g_call_cap, "analog-call", "no-gate",
                       "with no gate running the flags end nothing (the watchdog's case)");
    return rc;
}

/* One call on the flags the real tracker makes at @p rate_hz on a carrier that lands while it is still learning (the
   landing mid-carrier a call always starts with) and drops @p phase_ms into one of its 40 ms windows. The call ends no
   later than the same call under the level squelch, also on an unresampled 125 kHz replay, which EDACS runs at 48 kHz
   too (issue #633). Never before the drop: the call's own first window, closed while the tracker decides, is not its
   end. */
static int
edacs_run_analog_call_real_tracker_case(int rate, int phase_ms) {
    const long t = edacs_triplet_reads((unsigned int)rate);
    dsd_squelch_floor_plan plan;
    if (dsd_squelch_floor_plan_design(&plan, NULL, 0, NULL, 0, rate) != 0) {
        return edacs_expect(0, "analog-call", "tracker", "designed the plan");
    }
    const long drop = (long)rate + ((long)phase_ms * rate) / 1000L;
    const long total = drop + (8L * t) + ((long)rate / 4L);
    float* iq = (float*)calloc((size_t)total * 2U, sizeof(float));
    uint8_t* flags = (uint8_t*)calloc((size_t)total, sizeof(uint8_t));
    dsd_squelch_floor* tracker = (dsd_squelch_floor*)calloc(1U, sizeof(dsd_squelch_floor));
    if (!iq || !flags || !tracker) {
        free(iq);
        free(flags);
        free(tracker);
        return edacs_expect(0, "analog-call", "tracker", "allocated");
    }
    uint32_t lcg = 7U + (uint32_t)phase_ms + (uint32_t)rate;
    for (long i = 0; i < total; i++) {
        /* Complex Gaussian noise (Box-Muller), as a receiver's noise is behind its channel filter: 20 dB under the
           carrier. */
        lcg = (lcg * 1664525U) + 1013904223U;
        const double u1 = ((double)(lcg >> 8) + 1.0) / 16777217.0;
        lcg = (lcg * 1664525U) + 1013904223U;
        const double u2 = (double)(lcg >> 8) / 16777216.0;
        const double radius = 0.1 * sqrt(-log(u1));
        double re = radius * cos(2.0 * 3.14159265358979323846 * u2);
        double im = radius * sin(2.0 * 3.14159265358979323846 * u2);
        if (i < drop) {
            const double ph = 2.5 * sin(2.0 * 3.14159265358979323846 * 1000.0 * (double)i / (double)rate);
            re += cos(ph);
            im += sin(ph);
        }
        iq[(size_t)i * 2U] = (float)re;
        iq[((size_t)i * 2U) + 1U] = (float)im;
    }
    dsd_squelch_floor_set_plan(tracker, &plan);
    dsd_squelch_floor_set_margin(tracker, 10);
    dsd_squelch_floor_reset(tracker);
    dsd_squelch_floor_process(tracker, iq, (int)total, flags);
    free(iq);
    free(tracker);
    edacs_call_defaults(drop, (unsigned int)rate);
    g_call_cap = total;
    const edacs_call_result level = edacs_run_analog_call(DSD_SQUELCH_MODE_LEVEL);
    edacs_call_defaults(drop, (unsigned int)rate);
    g_call_cap = total;
    g_call_flags = flags;
    g_call_flags_len = total;
    const edacs_call_result gate = edacs_run_analog_call(DSD_SQUELCH_MODE_AUTO);
    free(flags);
    g_call_flags = NULL;
    const long latest = level.released ? level.reads : 0L;
    if (!(gate.released && gate.reads <= latest && gate.reads >= drop)) {
        DSD_FPRINTF(stderr, "  real tracker at %d Hz, drop at %d ms of a window: released %d after %ld (latest %ld)\n",
                    rate, phase_ms, gate.released, gate.reads, latest);
        return 1;
    }
    return 0;
}

static int
edacs_run_analog_call_real_tracker_cases(void) {
    int rc = 0;
    for (int phase = 0; phase < 40; phase += 2) {
        rc |= edacs_run_analog_call_real_tracker_case(48000, phase);
    }
    /* An unresampled 125 kHz replay (DSD_NEO_RESAMP=off), converted to 48 kHz. */
    for (int phase = 0; phase < 40; phase += 8) {
        rc |= edacs_run_analog_call_real_tracker_case(125000, phase);
    }
    return edacs_expect(rc == 0, "analog-call", "tracker",
                        "the real tracker's flags end the call within the level squelch's time at 48 and 125 kHz");
}
#endif

#ifdef USE_RADIO
/* Samples [@p from, @p from + @p n) of a channel for the real tracker: complex Gaussian noise 20 dB under the carrier,
   with an FM 1 kHz tone at 2.5 rad on it over samples [@p carrier_from, @p carrier_to), into @p iq. */
static void
edacs_tracker_iq(float* iq, long from, long n, long carrier_from, long carrier_to, int rate, uint32_t* lcg) {
    for (long k = 0; k < n; k++) {
        const long i = from + k;
        *lcg = (*lcg * 1664525U) + 1013904223U;
        const double u1 = ((double)(*lcg >> 8) + 1.0) / 16777217.0;
        *lcg = (*lcg * 1664525U) + 1013904223U;
        const double u2 = (double)(*lcg >> 8) / 16777216.0;
        const double radius = 0.1 * sqrt(-log(u1));
        double re = radius * cos(2.0 * 3.14159265358979323846 * u2);
        double im = radius * sin(2.0 * 3.14159265358979323846 * u2);
        if (i >= carrier_from && i < carrier_to) {
            const double ph = 2.5 * sin(2.0 * 3.14159265358979323846 * 1000.0 * (double)i / (double)rate);
            re += cos(ph);
            im += sin(ph);
        }
        iq[(size_t)k * 2U] = (float)re;
        iq[((size_t)k * 2U) + 1U] = (float)im;
    }
}

/* The flags the real tracker makes at @p rate over a new stream after a warm restart (issue #899 B9): before it, a
   second of noise for a floor, then @p before_carrier samples of carrier (the gate open as the old stream ended), then
   dsd_squelch_floor_stream_restart(); after it, @p carrier samples of carrier, then noise, @p total samples in all.
   NULL when the tracker found no floor before the restart. */
static uint8_t*
edacs_restart_flags(int rate, long before_carrier, long carrier, long total, uint32_t seed) {
    dsd_squelch_floor_plan plan;
    const long before = (long)rate + before_carrier;
    const long most = before > total ? before : total;
    float* iq = (float*)calloc((size_t)most * 2U, sizeof(float));
    uint8_t* flags = (uint8_t*)calloc((size_t)most, sizeof(uint8_t));
    dsd_squelch_floor* tracker = (dsd_squelch_floor*)calloc(1U, sizeof(dsd_squelch_floor));
    int ok = iq && flags && tracker && dsd_squelch_floor_plan_design(&plan, NULL, 0, NULL, 0, rate) == 0;
    if (ok) {
        uint32_t lcg = seed;
        dsd_squelch_floor_set_plan(tracker, &plan);
        dsd_squelch_floor_set_margin(tracker, 10);
        dsd_squelch_floor_reset(tracker);
        edacs_tracker_iq(iq, 0, before, (long)rate, before, rate, &lcg);
        dsd_squelch_floor_process(tracker, iq, (int)before, flags);
        dsd_squelch_floor_status st;
        dsd_squelch_floor_get_status(tracker, &st);
        ok = st.state == DSD_SQUELCH_FLOOR_KNOWN && st.gate_open == (before_carrier > 0);
        dsd_squelch_floor_stream_restart(tracker);
        edacs_tracker_iq(iq, 0, total, 0, carrier, rate, &lcg);
        dsd_squelch_floor_process(tracker, iq, (int)total, flags);
    }
    free(iq);
    free(tracker);
    if (!ok) {
        free(flags);
        return NULL;
    }
    return flags;
}

/* Issue #899 B9 through the EDACS analog call's release: a call granted right after a warm restart. On an idle channel
   the restart's closed start plays and stamps nothing, though the old stream ended with the gate open on a carrier,
   and the gate ends the call no later than the level squelch; a wanted carrier that goes on through the restart is not
   ended by the closed start, plays, and ends no later than the level squelch after it drops. */
static int
edacs_run_analog_call_restart_cases(void) {
    const int rate = 48000;
    const long t = edacs_triplet_reads((unsigned int)rate);
    int rc = 0;
    dsd_audio_activity_arm();
    for (int wanted = 0; wanted < 2; wanted++) {
        const long drop = wanted ? (4L * t) + (t / 2) : 0L;
        const long total = drop + (8L * t) + ((long)rate / 4L);
        uint8_t* flags = edacs_restart_flags(rate, rate / 2, drop, total, 0x899E0U + (uint32_t)wanted);
        if (!flags) {
            rc |= edacs_expect(0, "analog-call-restart", "tracker", "a floor and the gate as the stream ended");
            continue;
        }
        long opens = 0;
        for (long i = 0; i < total; i++) {
            opens += (flags[i] & DSD_SQUELCH_FLAG_CLOSED) == 0U;
        }
        edacs_call_defaults(drop, (unsigned int)rate);
        g_call_cap = total;
        const edacs_call_result level = edacs_run_analog_call(DSD_SQUELCH_MODE_LEVEL);
        edacs_call_defaults(drop, (unsigned int)rate);
        g_call_cap = total;
        g_call_flags = flags;
        g_call_flags_len = total;
        dsd_audio_activity_reset();
        const edacs_call_result gate = edacs_run_analog_call(DSD_SQUELCH_MODE_AUTO);
        uint64_t stamp = 0U;
        dsd_audio_activity_read(&stamp, NULL);
        g_call_flags = NULL;
        free(flags);
        const int in_time = gate.released && level.released && gate.reads >= drop && gate.reads <= level.reads;
        if (!in_time || (stamp != 0U) != wanted || (opens > 0) != wanted) {
            DSD_FPRINTF(stderr, "  restart, %s: %ld open, released %d after %ld (level %ld), stamp %d\n",
                        wanted ? "carrier on" : "idle", opens, gate.released, gate.reads, level.reads, stamp != 0U);
        }
        rc |= edacs_expect(in_time, "analog-call-restart", wanted ? "carrier" : "idle",
                           "the gate ends the call after the carrier and within the level squelch's time");
        rc |= edacs_expect((stamp != 0U) == wanted && (opens > 0) == wanted, "analog-call-restart",
                           wanted ? "carrier" : "idle", "the call plays exactly when a carrier is on");
    }
    edacs_call_defaults(0, 48000U);
    dsd_audio_activity_reset();
    return rc;
}
#endif

#ifdef USE_RADIO
/* A retune that lands as the RTL output rate is read, from 48 to 96 kHz (issue #633): the triplet read then is
   discarded, whatever ratio the converter ran, and the next one is converted at the new rate. The reception is taken
   before the rate, so the retune always shows in it. Before, the converter could stay at the old ratio for a triplet
   read at the new rate and play it at half speed. */
static int
edacs_run_rtl_rate_switch_case(void) {
    static int rtl_token = 0x5A;
    edacs_reset_audio_hook_state();
    const edacs_grant_case* call = edacs_prepare_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.tcp_in_ctx = NULL;
    g_state.rtl_ctx = (struct RtlSdrContext*)&rtl_token;
    g_rtl_read_value = 0.0f;
    edacs_install_rtl_stream_hooks();
    edacs_install_rtl_rate_hook(48000U);
    g_rtl_switch_at_rate_read = 2;
    g_rtl_switch_rate_hz = 96000U;
    g_rtl_fail_at = 2880 + (2 * 5760);
    edacs_start_tcp_analog_call(call);
    int rc = 0;
    rc |= edacs_expect(g_udp_blast_count == 6, "analog-633", "rtl-rate-switch",
                       "the triplet read across the retune did not play");
    rc |= edacs_expect(g_rtl_read_count == 2880 + (2 * 5760) + 1, "analog-633", "rtl-rate-switch",
                       "the triplets after the retune read 96 kHz input");
    edacs_install_rtl_rate_hook(0U);
    edacs_reset_audio_hook_state();
    return rc;
}

/* A pending tune that completes right after a triplet was collected under it: the triplet still decides nothing. The
   gate is read before the reception, so a completion after the gate shows as a moved reception. Before, the reception
   was read first, and a completion between the two let the triplet collected while tuning play and decide. */
static int
edacs_run_tune_completion_race_case(void) {
    static int rtl_token = 0x5B;
    edacs_reset_audio_hook_state();
    const edacs_grant_case* call = edacs_prepare_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_PENDING);
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.tcp_in_ctx = NULL;
    g_state.rtl_ctx = (struct RtlSdrContext*)&rtl_token;
    g_rtl_read_value = 0.0f;
    edacs_install_rtl_stream_hooks();
    edacs_install_rtl_rate_hook(48000U);
    g_rtl_publish_after_reads = 2880;
    g_rtl_fail_at = 2 * 2880;
    edacs_start_tcp_analog_call(call);
    int rc = edacs_expect(g_udp_blast_count == 3, "analog-633", "tune-completion-race",
                          "only the triplet after the tune completed played");
    edacs_install_rtl_rate_hook(0U);
    dsd_trunk_tuning_requests_reset();
    edacs_reset_audio_hook_state();
    return rc;
}
#endif

#ifdef USE_RADIO
/* The sample index the stream's gap sits before (issue #518 D5): the stream's count moves before that sample can be
   read, so the read that returns it sees the count moved. -1: no gap. */
static long g_call_gap_at = -1;

static uint64_t
edacs_call_discontinuity_seq(void) {
    return (g_call_gap_at >= 0 && (long)g_rtl_read_count > g_call_gap_at) ? 1U : 0U;
}

/* Issue #518 D5: a gap in the RTL stream (a USB recovery, an rtl_tcp reconnect) during an analog call. The call loop
   reads the stream itself, so it takes the gap up there, and the symbol reader never raises it again: the triplet the
   gap cut plays as silence, the first one after it starts the analog chain over, and the call goes on to the end of
   the stream, the gap counting as no more than silence. */
static int
edacs_run_analog_gap_case(unsigned int rate_hz) {
    static int call_dibit_buf[900256];
    static int call_payload_buf[900256];
    static int rtl_ctx_token;
    edacs_reset_audio_hook_state();
    edacs_setup_state_fixture(0);
    edacs_call_defaults(5L * edacs_triplet_reads(rate_hz), rate_hz);
    g_call_cap = g_call_drop;
    g_call_gap_at = edacs_triplet_reads(rate_hz) + 1000L;
    g_opts.trunk_tune_group_calls = 1;
    g_opts.audio_in_type = AUDIO_IN_RTL;
    /* The monitor's default trim, which the voice lane runs under as the monitor's audio does (issue #518). */
    g_opts.rtl_volume_multiplier = 2;
    g_opts.audio_out = 1;
    g_opts.audio_out_type = 8;
    g_opts.slot1_on = 1;
    g_opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    g_opts.rtl_squelch_level = dB_to_pwr(-60.0);
    g_state.rtl_ctx = (struct RtlSdrContext*)&rtl_ctx_token;
    g_state.synctype = DSD_SYNC_EDACS_POS;
    g_state.dibit_buf = call_dibit_buf;
    g_state.dmr_payload_buf = call_payload_buf;
    g_state.dibit_buf_p = call_dibit_buf + 200;
    g_state.dmr_payload_p = call_payload_buf + 200;
    g_state.rtl_stream_gap_seq = 0U;
    dsd_rtl_stream_io_hooks_set(&(dsd_rtl_stream_io_hooks){
        .read = edacs_call_read,
        .return_pwr = edacs_call_return_pwr,
        .read_ex = edacs_call_read_ex,
        .squelch_status = edacs_call_squelch_status,
        .read_lanes = edacs_call_read_lanes,
    });
    dsd_rtl_stream_metrics_hooks hooks;
    DSD_MEMSET(&hooks, 0, sizeof(hooks));
    hooks.output_rate_hz = edacs_call_output_rate_hz;
    hooks.discontinuity_seq = edacs_call_discontinuity_seq;
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast_analog = edacs_call_blast_analog});
    g_call_noise = 1U;
    g_call_blasted = 0;
    g_process_count = 0;
    g_process_watch = 1;
    g_gap_converter_clears = 0;
    g_gap_converter_clean = 0;

    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_group_msg1(0, 4, 321, 1234),
                              edacs_standard_group_msg2(1234));

    g_process_watch = 0;
    int resets = 0;
    int first_loud_after = -1;
    /* One chain call per triplet: the first, the gap's (silent), then the first after the gap. */
    for (int i = 0; i < g_process_count; i++) {
        resets += g_process_reset[i];
        if (i >= 1 && first_loud_after < 0 && g_process_loud[i]) {
            first_loud_after = i;
        }
    }
    int rc = 0;
    if (rate_hz != EDACS_ANALOG_RATE_HZ) {
        /* Both lanes' converters: the samples' and the voice lane's (issue #518). */
        rc |= edacs_expect(g_gap_converter_clears == 2 && g_gap_converter_clean == 2, "analog-gap", "converter",
                           "the gap clears carried outputs, filter history and phase before sound resumes");
    }
    rc |= edacs_expect(g_state.rtl_stream_gap_seq == 1U && g_state.input_interrupted == 0, "analog-gap", "taken-up",
                       "the call loop takes the gap up itself, leaving no interruption for the symbol reader");
    rc |= edacs_expect((long)g_rtl_read_count == g_call_cap, "analog-gap", "call-goes-on",
                       "the gap ends no call: it reads on to the end of the stream");
    rc |= edacs_expect(first_loud_after >= 2 && g_process_reset[first_loud_after], "analog-gap", "silence-then-reset",
                       "the triplet the gap cut plays no sound, and the first sound after it starts the chain over");
    rc |=
        edacs_expect(resets == 2, "analog-gap", "resets", "the chain starts over at the call's start and the gap only");
    dsd_exitflag_store(0);
    g_call_gap_at = -1;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    edacs_reset_audio_hook_state();
    dsd_state_ext_free_all(&g_state);
    return rc;
}
#endif

#ifdef USE_RADIO
/* Issue #518 D4: the RTL device loses its stream (a USB stall recovery runs, rtl_tcp disconnects) at sample
   g_call_drop of an analog call. The call loop asks for DSD_RTL_READ_NO_STREAM, which the stream then returns once per
   wait slice (2 ms here). A plain read would wait for a stream that is not coming: here it fails after 3 s, as the
   session would end. After 5000 slices (about 10 s) the fake fails the read too, so a call that never ends fails the
   test instead of hanging it. The stream's last RF measurement stays where the carrier left it, above the level
   squelch. */
static int g_no_stream_asks = 0;
static int g_no_stream_returned = 0;
static int g_plain_reads_after_drop = 0;
static uint64_t g_no_stream_from_ms = 0U;
static uint64_t g_first_slice_paid = 0U;

static uint64_t
edacs_no_stream_since_ms(void) {
    return g_no_stream_from_ms;
}

static int
edacs_no_stream_read_ex2(void* rtl_ctx, float* out, uint8_t* flags, size_t count, int* out_got, int want_no_stream) {
    if (g_no_stream_returned == 1) {
        g_first_slice_paid = g_state.edacs_no_stream_paid;
    }
    if (want_no_stream) {
        g_no_stream_asks++;
    }
    if ((long)g_rtl_read_count < g_call_drop) {
        return edacs_call_read_ex(rtl_ctx, out, flags, count, out_got);
    }
    if (out_got != NULL) {
        *out_got = 0;
    }
    if (g_no_stream_from_ms == 0U) {
        g_no_stream_from_ms = dsd_realtime_mono_ms();
    }
    /* A call that never ends on it (10 s of it) fails, as the session would end, rather than hang the test. */
    if (want_no_stream && g_no_stream_returned < 5000) {
        dsd_sleep_ms(2);
        g_no_stream_returned++;
        return DSD_RTL_READ_NO_STREAM;
    }
    g_plain_reads_after_drop++;
    dsd_sleep_ms(3000);
    return -1;
}

static int
edacs_no_stream_read_ex(void* rtl_ctx, float* out, uint8_t* flags, size_t count, int* out_got) {
    return edacs_no_stream_read_ex2(rtl_ctx, out, flags, count, out_got, 0);
}

static int
edacs_no_stream_read(void* rtl_ctx, float* out, size_t count, int* out_got) {
    return edacs_no_stream_read_ex2(rtl_ctx, out, NULL, count, out_got, 0);
}

/* The stream's last RF measurement, held as the carrier left it: above the level squelch's -60 dB. */
static double
edacs_no_stream_stale_pwr(const void* rtl_ctx) {
    (void)rtl_ctx;
    return 1.0;
}

/* edacs_analog_no_stream_ends_call_with_stale_rf_above_squelch: an analog call whose stream goes away at @p rate_hz
   (48 kHz plain, else rate-converted) under squelch @p mode. NO_STREAM reaches the triplet collectors as closed squelch
   with no RF power, paced by the time that passes, so the call's own hang timer ends it (the level squelch's five
   closed readings, the gate's closed run) though the stale measurement stands above the squelch. The loop never asks
   for shutdown for it, and returns to the engine, which then applies queued commands. */
static int
edacs_run_no_stream_case(unsigned int rate_hz, int mode, const char* name) {
    static int call_dibit_buf[900256];
    static int call_payload_buf[900256];
    static int rtl_ctx_token;
    edacs_reset_audio_hook_state();
    edacs_setup_state_fixture(0);
    edacs_call_defaults(edacs_triplet_reads(rate_hz) * 4L, rate_hz);
    g_opts.trunk_tune_group_calls = 1;
    g_opts.audio_in_type = AUDIO_IN_RTL;
    /* The monitor's default trim, which the voice lane runs under as the monitor's audio does (issue #518). */
    g_opts.rtl_volume_multiplier = 2;
    g_opts.audio_out = 1;
    g_opts.audio_out_type = 8;
    g_opts.slot1_on = 1;
    g_opts.rtl_squelch_mode = mode;
    g_opts.rtl_squelch_margin_db = 10;
    g_opts.rtl_squelch_level = mode == DSD_SQUELCH_MODE_LEVEL ? dB_to_pwr(-60.0) : 0.0;
    g_state.rtl_ctx = (struct RtlSdrContext*)&rtl_ctx_token;
    g_state.synctype = DSD_SYNC_EDACS_POS;
    g_state.dibit_buf = call_dibit_buf;
    g_state.dmr_payload_buf = call_payload_buf;
    g_state.dibit_buf_p = call_dibit_buf + 200;
    g_state.dmr_payload_p = call_payload_buf + 200;
    dsd_rtl_stream_io_hooks_set(&(dsd_rtl_stream_io_hooks){
        .read = edacs_no_stream_read,
        .return_pwr = edacs_no_stream_stale_pwr,
        .read_ex = edacs_no_stream_read_ex,
        .squelch_status = edacs_call_squelch_status,
        .read_ex2 = edacs_no_stream_read_ex2,
        .no_stream_since_ms = edacs_no_stream_since_ms,
    });
    dsd_rtl_stream_metrics_hooks rates;
    DSD_MEMSET(&rates, 0, sizeof(rates));
    rates.output_rate_hz = edacs_call_output_rate_hz;
    rates.input_level = edacs_call_input_level;
    g_call_level_reads = 0;
    dsd_rtl_stream_metrics_hooks_set(&rates);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){.blast_analog = edacs_call_blast_analog});
    g_call_noise = 1U;
    g_call_blasted = 0;
    g_no_stream_asks = 0;
    g_no_stream_returned = 0;
    g_plain_reads_after_drop = 0;
    g_no_stream_from_ms = 0U;
    g_first_slice_paid = 0U;

    edacs_process_valid_frame(&g_opts, &g_state, edacs_standard_group_msg1(0, 4, 321, 1234),
                              edacs_standard_group_msg2(1234));
    const uint64_t ended_ms = dsd_realtime_mono_ms();
    const uint64_t outage_ms = g_no_stream_from_ms != 0U ? ended_ms - g_no_stream_from_ms : 0U;

    int rc = 0;
    rc |= edacs_expect(g_first_slice_paid >= (uint64_t)rate_hz * 2U / 1000U, name, "first-slice",
                       "the first wait slice pays for silence before another read");
    rc |= edacs_expect(g_no_stream_asks > 0 && g_plain_reads_after_drop == 0, name, "asks",
                       "the call loop reads the stream asking for DSD_RTL_READ_NO_STREAM");
    rc |= edacs_expect(dsd_exitflag_load() == 0, name, "no-shutdown",
                       "no stream is no end of the session: the loop asks for no shutdown");
    rc |= edacs_expect(g_no_stream_returned > 0 && (long)g_rtl_read_count == g_call_drop, name, "ended",
                       "the call ended while the stream was missing, on its own timers");
    /* The silence is paced by the time that passes: the call ends no sooner than its hang timer runs in real time, five
       closed triplets (300 ms) for the level squelch, the gate's hold for the dynamic squelch (both counted at the
       chain's 48 kHz, whatever rate the stream is read at). */
    const uint64_t hang_ms =
        mode == DSD_SQUELCH_MODE_LEVEL
            ? (uint64_t)(5 * EDACS_ANALOG_TRIPLET_SAMPLES * 1000 / EDACS_ANALOG_RATE_HZ)
            : (uint64_t)(edacs_gate_hold_samples(EDACS_ANALOG_RATE_HZ) * 1000U / (size_t)EDACS_ANALOG_RATE_HZ);
    rc |= edacs_expect(outage_ms + 5U >= hang_ms && outage_ms < 20000U, name, "paced",
                       "the time without a stream, not the reads, pays for the silent samples");
    /* Four triplets of the call carry the stream's samples; every later one holds silence for the missing stream, and
       the stream's level, which stands where the stream left it, is not read for those. */
    rc |= edacs_expect(g_call_level_reads <= 4L, name, "input-level",
                       "no RF level is published for the silence a missing stream plays");
    if (rc != 0) {
        DSD_FPRINTF(stderr, "  %s: asks %d no-stream %d plain-after-drop %d reads %ld outage %llu ms (hang %llu ms)\n",
                    name, g_no_stream_asks, g_no_stream_returned, g_plain_reads_after_drop, (long)g_rtl_read_count,
                    (unsigned long long)outage_ms, (unsigned long long)hang_ms);
    }
    dsd_exitflag_store(0);
    dsd_rtl_stream_metrics_hooks_set(NULL);
    edacs_reset_audio_hook_state();
    dsd_state_ext_free_all(&g_state);
    return rc;
}

static int
edacs_run_no_stream_cases(void) {
    int rc = 0;
    rc |= edacs_run_no_stream_case(48000U, DSD_SQUELCH_MODE_LEVEL, "no-stream-level");
    rc |= edacs_run_no_stream_case(24000U, DSD_SQUELCH_MODE_LEVEL, "no-stream-level-converted");
    rc |= edacs_run_no_stream_case(48000U, DSD_SQUELCH_MODE_AUTO, "no-stream-gate");
    rc |= edacs_run_no_stream_case(24000U, DSD_SQUELCH_MODE_AUTO, "no-stream-gate-converted");
    return rc;
}
#endif

/* FNV-1a over @p n bytes. */
static uint64_t
edacs_fnv1a(uint64_t h, const void* data, size_t n) {
    const unsigned char* p = (const unsigned char*)data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t
edacs_fnv1a_file(uint64_t h, const char* path) {
    FILE* fp = fopen(path, "rb");
    if (fp == NULL) {
        return h ^ 0xDEADULL;
    }
    unsigned char buf[4096];
    for (;;) {
        const size_t got = fread(buf, 1U, sizeof(buf), fp);
        h = edacs_fnv1a(h, buf, got);
        if (got < sizeof(buf)) {
            break;
        }
    }
    (void)fclose(fp);
    return h;
}

/* A 48 kHz call that ends on its own (dotting in the third triplet), with output @p out: 0 the UDP socket and a
   per-call WAV, 1 the static WAV, 2 the stdout fd. Returns the hash of everything it wrote. */
static uint64_t
edacs_golden_call(int out) {
    edacs_reset_audio_hook_state();
    g_tcp_signal = EDACS_TCP_TONE;
    g_tcp_dotting_from = 2 * 2880;
    g_tcp_fail_at = 6 * 2880;
    const edacs_grant_case* call = edacs_prepare_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    char path[] = "dsdneo_edacs_golden_XXXXXX";
    const int fd = dsd_mkstemp(path);
    if (fd < 0) {
        return 0ULL;
    }
    if (out == 2) {
        g_opts.audio_out_type = 1;
        g_opts.slot1_on = 1;
        g_opts.audio_out_fd = fd;
    } else {
        (void)dsd_close(fd);
        SF_INFO info;
        DSD_MEMSET(&info, 0, sizeof(info));
        info.samplerate = out == 0 ? 48000 : 8000;
        info.channels = out == 0 ? 1 : 2;
        info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
        g_opts.wav_out_f = sf_open(path, SFM_WRITE, &info);
        g_opts.dmr_stereo_wav = out == 0 ? 1 : 0;
        g_opts.static_wav_file = out == 1 ? 1 : 0;
    }
    edacs_start_tcp_analog_call(call);
    if (out == 2) {
        (void)dsd_close(fd);
    } else if (g_opts.wav_out_f != NULL) {
        sf_close(g_opts.wav_out_f);
        g_opts.wav_out_f = NULL;
    }
    uint64_t h = 1469598103934665603ULL;
    const int blasts = g_udp_blast_count;
    h = edacs_fnv1a(h, &blasts, sizeof(blasts));
    h = edacs_fnv1a(h, &g_tcp_read_count, sizeof(g_tcp_read_count));
    h = edacs_fnv1a(h, g_udp_blast_samples, sizeof(g_udp_blast_samples));
    h = edacs_fnv1a_file(h, path);
    (void)remove(path);
    dsd_state_ext_free_all(&g_state);
    edacs_reset_audio_hook_state();
    return h;
}

/* At 48 kHz nothing changes: the audio, the per-call and static WAVs and the stdout stream of a whole call are byte for
   byte the snapshot above (the path issue #633 kept unchanged, at the speech AGC's level). */
static int
edacs_run_golden_48k_cases(void) {
    static const uint64_t want[3] = {EDACS_GOLDEN_UDP_WAV, EDACS_GOLDEN_STATIC_WAV, EDACS_GOLDEN_FD};
    int rc = 0;
    for (int out = 0; out < 3; out++) {
        const uint64_t got = edacs_golden_call(out);
        if (got != want[out]) {
            DSD_FPRINTF(stderr, "golden %d: got 0x%016llXULL\n", out, (unsigned long long)got);
        }
        rc |= edacs_expect(got == want[out], "analog-633", "golden-48k", "a 48 kHz call is byte-identical");
    }
    return rc;
}

/* Issue #518 B10: one call of a quiet talker (P.56 near -45 dBFS) on 48 kHz TCP input, recorded to the per-call WAV
   and played on UDP, ended by dotting once the speech is over; @p tg_muted has the talkgroup gate mute it, which leaves
   the record gate alone. What it recorded, how many blocks it played, the gain the AGC left and the highest gain a
   played block showed (the readout at the call's end includes the limiter, which holds the loud dotting after the
   speech down). */
typedef struct {
    uint64_t wav_hash;
    int blasts;
    float gain_db;
    int ok;
    float max_played_gain_db;
} edacs_speech_call_result;

static edacs_speech_call_result
edacs_speech_call(int tg_muted) {
    edacs_speech_call_result r = {0ULL, 0, 0.0f, 0, -1000.0f};
    edacs_reset_audio_hook_state();
    dsd_test_speech_params speech;
    dsd_test_speech_defaults(&speech, 0x518B10ULL);
    speech.level_dbfs = -45.0;
    if (dsd_test_synth_speech(g_tcp_speech, EDACS_SPEECH_SAMPLES, 48000, &speech) != 0) {
        return r;
    }
    g_tcp_signal = EDACS_TCP_SPEECH;
    g_tcp_dotting_from = EDACS_SPEECH_SAMPLES;
    g_tcp_fail_at = EDACS_SPEECH_SAMPLES + (4 * 2880);
    const edacs_grant_case* call = edacs_prepare_tcp_analog_call(48000, DSD_TRUNK_TUNE_RESULT_OK);
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof(path), "dsdneo_edacs_b10");
    if (fd < 0) {
        return r;
    }
    (void)dsd_close(fd);
    SF_INFO info;
    DSD_MEMSET(&info, 0, sizeof(info));
    info.samplerate = 48000;
    info.channels = 1;
    info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
    g_opts.wav_out_f = sf_open(path, SFM_WRITE, &info);
    g_opts.dmr_stereo_wav = 1;
    g_force_tg_mute = tg_muted;
    edacs_start_tcp_analog_call(call);
    g_force_tg_mute = 0;
    if (g_opts.wav_out_f != NULL) {
        sf_close(g_opts.wav_out_f);
        g_opts.wav_out_f = NULL;
        r.ok = 1;
    }
    r.wav_hash = edacs_fnv1a_file(1469598103934665603ULL, path);
    (void)remove(path);
    r.blasts = g_udp_blast_count;
    r.gain_db = g_state.aout_gainA;
    r.max_played_gain_db = g_udp_blast_max_gain_db;
    dsd_state_ext_free_all(&g_state);
    edacs_reset_audio_hook_state();
    return r;
}

/* A call the talkgroup gate mutes but the record policy keeps records at the level the AGC takes it to: what the AGC
   learns follows the reception, never the mute or the outputs. The muted call plays nothing and records byte for byte
   what the heard call records, and the quiet talker moved the gain well up from its start. Before, the muted call
   never taught the AGC and recorded at the start gain. */
static int
edacs_run_muted_recorded_case(void) {
    const edacs_speech_call_result heard = edacs_speech_call(0);
    const edacs_speech_call_result muted = edacs_speech_call(1);
    int rc = 0;
    rc |= edacs_expect(heard.ok && muted.ok, "analog-b10", "muted-recorded", "both calls recorded a WAV");
    rc |= edacs_expect(heard.blasts > 0 && muted.blasts == 0, "analog-b10", "muted-recorded",
                       "the heard call plays and the muted one does not");
    rc |= edacs_expect(heard.max_played_gain_db > DSD_ANALOG_AUDIO_START_GAIN_FM_NARROW_DB + 3.0f, "analog-b10",
                       "muted-recorded", "the quiet talker moved the gain up from its start");
    rc |= edacs_expect(fabsf(muted.gain_db - heard.gain_db) < 1e-6f && muted.wav_hash == heard.wav_hash, "analog-b10",
                       "muted-recorded", "the muted call records at the level the AGC takes the heard one to");
    if (rc != 0) {
        DSD_FPRINTF(stderr, "  heard: gain %.2f dB, %d blocks played; muted: gain %.2f dB, %d blocks played\n",
                    (double)heard.gain_db, heard.blasts, (double)muted.gain_db, muted.blasts);
    }
    return rc;
}

/* The received identity record (dsd_state::rx_id): each EDACS message variant notes the parts it carries on its own. A
   standard site ID names the site with its control channel's LCN, and the control channel where the receiver is tuned;
   an extended system information message names the system and the LCN; an extended site ID the site and the area. */
static int
edacs_run_received_identity_cases(void) {
    int rc = 0;
    const dsd_received_identity* id = &g_state.rx_id;
    /* Standard MT-A/MT-B 7, MT-D 0x0B: CC LCN 5, site 13. */
    const unsigned long long std_site = 0xE000000ULL | 0x1C00000ULL | (0x0BULL << 17) | (5ULL << 12) | 13ULL;
    /* Extended MT1 0x1F, MT2 0x8 (system 0x1234, CC LCN 3) and MT2 0xA (area 0x12, site 9). */
    const unsigned long long ext_system = (0x1FULL << 23) | (0x8ULL << 19) | 0x1234ULL;
    const unsigned long long ext_site = (0x1FULL << 23) | (0xAULL << 19) | (0x12ULL << 5) | 9ULL;

    edacs_setup_state_fixture(0);
    g_opts.audio_in_type = AUDIO_IN_RTL;
    g_opts.rtlsdr_center_freq = 851012500U;
    edacs_process_valid_frame(&g_opts, &g_state, std_site, 0ULL);
    rc |= edacs_expect(id->family == (uint8_t)DSD_RXID_FAMILY_EDACS, "rx-id", "standard", "family");
    rc |= edacs_expect(id->valid == (DSD_RXID_EDACS_SITE | DSD_RXID_EDACS_CC_LCN | DSD_RXID_CC_FREQ), "rx-id",
                       "standard", "site, cc lcn and control channel");
    rc |= edacs_expect(id->edacs_site == 13U && id->edacs_cc_lcn == 5U, "rx-id", "standard", "values");
    rc |= edacs_expect(id->cc_freq_hz == 851012500U, "rx-id", "standard", "control channel frequency");

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, ext_system, 3ULL);
    rc |= edacs_expect(id->valid == (DSD_RXID_EDACS_SYSTEM | DSD_RXID_EDACS_CC_LCN), "rx-id", "extended-system",
                       "system and cc lcn alone");
    rc |= edacs_expect(id->edacs_system == 0x1234U && id->edacs_cc_lcn == 3U, "rx-id", "extended-system", "values");
    edacs_process_valid_frame(&g_opts, &g_state, ext_site, 0ULL);
    rc |= edacs_expect(
        id->valid == (DSD_RXID_EDACS_SYSTEM | DSD_RXID_EDACS_CC_LCN | DSD_RXID_EDACS_SITE | DSD_RXID_EDACS_AREA),
        "rx-id", "extended-site", "site and area join the system");
    rc |= edacs_expect(id->edacs_site == 9U && id->edacs_area == 0x12U, "rx-id", "extended-site", "values");

    edacs_setup_state_fixture(1);
    edacs_process_valid_frame(&g_opts, &g_state, ext_site, 0ULL);
    rc |= edacs_expect(id->valid == (DSD_RXID_EDACS_SITE | DSD_RXID_EDACS_AREA), "rx-id", "extended-site-alone",
                       "site and area alone");
    edacs_setup_state_fixture(0);
    return rc;
}

int
main(void) {
    int rc = 0;
    const int std_group = 321;
    const int std_group_src = 1234;
    const int std_indiv_target = 4321;
    const int std_indiv_src = 2345;
    const int ea_group = 54321;
    const int ea_group_src = 34567;
    const int ea_icall_target = 654321;
    const int ea_icall_src = 45678;

    static const struct {
        const char* name;
        dsd_trunk_tune_result result;
    } results[] = {
        {"ok", DSD_TRUNK_TUNE_RESULT_OK},
        {"pending", DSD_TRUNK_TUNE_RESULT_PENDING},
        {"deferred", DSD_TRUNK_TUNE_RESULT_DEFERRED},
        {"failed", DSD_TRUNK_TUNE_RESULT_FAILED},
        {"timeout", DSD_TRUNK_TUNE_RESULT_TIMEOUT},
    };

    const edacs_grant_case cases[] = {
        {"standard-digital-group", edacs_standard_group_msg1(2, 5, std_group, std_group_src),
         edacs_standard_group_msg2(std_group_src), 852012500L, 0, 5, EDACS_IS_VOICE | EDACS_IS_DIGITAL | EDACS_IS_GROUP,
         std_group, std_group_src},
        {"standard-digital-individual", edacs_standard_individual_msg1(6, std_indiv_target, 1),
         (unsigned long long int)std_indiv_src, 852512500L, 0, 6,
         EDACS_IS_VOICE | EDACS_IS_DIGITAL | EDACS_IS_INDIVIDUAL, std_indiv_target, std_indiv_src},
        {"ea-digital-group", edacs_extended_group_msg1(3, 7, ea_group), (unsigned long long int)ea_group_src,
         853012500L, 1, 7, EDACS_IS_VOICE | EDACS_IS_DIGITAL | EDACS_IS_GROUP, ea_group, ea_group_src},
        {"ea-digital-icall", edacs_extended_icall_msg1(ea_icall_target), edacs_extended_icall_msg2(8, ea_icall_src),
         853512500L, 1, 8, EDACS_IS_VOICE | EDACS_IS_DIGITAL | EDACS_IS_INDIVIDUAL, ea_icall_target, ea_icall_src},
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        for (size_t r = 0; r < sizeof(results) / sizeof(results[0]); r++) {
            rc |= edacs_run_grant_result_case(&cases[c], results[r].result, results[r].name);
        }
    }

    static const struct {
        size_t case_index;
        edacs_no_tune_guard guard;
        const char* name;
    } guard_cases[] = {
        {0U, EDACS_GUARD_GROUP_DISABLED, "group-disabled"},
        {1U, EDACS_GUARD_PRIVATE_DISABLED, "private-disabled"},
        {2U, EDACS_GUARD_GROUP_DISABLED, "ea-group-disabled"},
        {3U, EDACS_GUARD_PRIVATE_DISABLED, "ea-private-disabled"},
        {0U, EDACS_GUARD_ALLOWLIST_BLOCK, "group-allowlist-block"},
        {1U, EDACS_GUARD_ALLOWLIST_BLOCK, "private-allowlist-block"},
        {2U, EDACS_GUARD_ALLOWLIST_BLOCK, "ea-group-allowlist-block"},
        {3U, EDACS_GUARD_ALLOWLIST_BLOCK, "ea-private-allowlist-block"},
        {2U, EDACS_GUARD_MISSING_FREQUENCY, "missing-frequency"},
        {2U, EDACS_GUARD_MISSING_CC_LCN, "missing-cc-lcn"},
        {3U, EDACS_GUARD_TRUNK_DISABLED, "trunk-disabled"},
    };

    for (size_t g = 0; g < sizeof(guard_cases) / sizeof(guard_cases[0]); g++) {
        rc |=
            edacs_run_no_tune_guard_case(&cases[guard_cases[g].case_index], guard_cases[g].guard, guard_cases[g].name);
    }

    rc |= edacs_run_retry_after_reject_case(&cases[0], DSD_TRUNK_TUNE_RESULT_DEFERRED, "retry-after-deferred");
    rc |= edacs_run_retry_after_reject_case(&cases[1], DSD_TRUNK_TUNE_RESULT_FAILED, "retry-after-failed");
    rc |= edacs_run_retry_after_reject_case(&cases[2], DSD_TRUNK_TUNE_RESULT_TIMEOUT, "retry-after-timeout");
    rc |= edacs_run_inverted_polarity_cases(&cases[0]);
    rc |= edacs_run_received_identity_cases();

    for (size_t r = 0; r < sizeof(results) / sizeof(results[0]); r++) {
        rc |= edacs_run_eot_result_case(results[r].result, results[r].name);
    }
    rc |= edacs_run_eot_retry_after_reject_case(DSD_TRUNK_TUNE_RESULT_DEFERRED, "deferred-then-ok");
    rc |= edacs_run_eot_retry_after_reject_case(DSD_TRUNK_TUNE_RESULT_FAILED, "failed-then-ok");
    rc |= edacs_run_eot_retry_after_reject_case(DSD_TRUNK_TUNE_RESULT_TIMEOUT, "timeout-then-ok");
    rc |= edacs_run_eot_wav_rotation_case();
    rc |= edacs_run_retune_after_eot_case(&cases[3]);
    rc |= edacs_run_trunking_started_mid_site_case(&cases[3], 1, "mid-site");
    rc |= edacs_run_trunking_started_mid_site_case(&cases[3], 0, "mid-site-after-a-move");
    rc |= edacs_run_grant_keeps_the_return_case(&cases[3], DSD_TRUNK_TUNE_RESULT_OK, 855262500L, "return-kept");
    rc |= edacs_run_grant_keeps_the_return_case(&cases[3], DSD_TRUNK_TUNE_RESULT_FAILED, 0L, "return-refused-grant");
    rc |= edacs_run_standard_state_cases();
    rc |= edacs_run_learned_lcn_ends_with_the_move_cases();
    rc |= edacs_run_left_site_channels_cases();
    rc |= edacs_run_listed_zero_cc_cases();
    rc |= edacs_run_another_area_is_no_return_case();
    rc |= edacs_run_reception_holds_its_own_cases();
    rc |= edacs_run_return_at_the_grant_cases();
    rc |= edacs_run_learned_channels_end_cases();
    rc |= edacs_run_trunk_scan_keeps_its_map_case();
    rc |= edacs_run_learned_lcn_applied_center_case();
    rc |= edacs_run_lcn_capture_stamp_cases();
    rc |= edacs_run_extended_state_cases();
    rc |= edacs_run_status_lcn_cases();
    rc |= edacs_run_radio_policy_cases();
    rc |= edacs_run_tg_hold_tune_cases();
    rc |= edacs_run_all_call_offers_no_hold_case();
    rc |= edacs_run_grant_notice_cases();
    rc |= edacs_run_call_identity_cases();
    rc |= edacs_run_allow_list_all_call_cases();
    rc |= edacs_run_test_call_cases();
    rc |= edacs_run_helper_contract_cases();
    rc |= edacs_run_analog_loop_helper_cases();
    rc |= test_edacs_analog_media_honors_talkgroup_policy();
    rc |= test_edacs_analog_output_honors_mute_and_slot();
    rc |= test_edacs_analog_emit_stamps_open_reception();
    rc |= test_edacs_analog_stamp_follows_the_writer();
    rc |= edacs_run_analog_sql_helper_cases();
    rc |= edacs_run_converted_collect_cases();
    rc |= edacs_run_analog_call_cases();
    rc |= edacs_run_analog_status_cases();
    rc |= edacs_run_audio_level_cases();
    rc |= edacs_run_audio_read_failure_cases();
    rc |= edacs_run_analog_retune_cases();
    rc |= edacs_run_analog_stop_cases();
    rc |= edacs_run_analog_wav_reopen_mark_cases();
    rc |= edacs_run_analog_tune_gate_cases();
    rc |= edacs_run_digital_failed_tune_cases();
    rc |= edacs_run_cc_return_failure_cases();
    rc |= edacs_run_handed_over_recovery_cases();
    rc |= edacs_run_golden_48k_cases();
    rc |= edacs_run_muted_recorded_case();
#ifdef USE_RADIO
    rc |= edacs_run_analog_call_release_cases();
    rc |= edacs_run_analog_call_disturbance_cases();
    rc |= edacs_run_analog_call_stamp_cases();
    rc |= edacs_run_analog_call_real_tracker_cases();
    rc |= edacs_run_analog_call_restart_cases();
    rc |= edacs_run_rtl_rate_switch_case();
    rc |= edacs_run_tune_completion_race_case();
    rc |= edacs_run_voice_lane_request_cases();
    rc |= edacs_run_rf_level_warning_cases();
    rc |= edacs_run_voice_lane_level_cases();
    rc |= edacs_run_voice_lane_fallback_cases();
    rc |= edacs_run_analog_gap_case(48000U);
    rc |= edacs_run_analog_gap_case(24000U);
    rc |= edacs_run_no_stream_cases();
#endif

    dsd_trunk_tuning_hooks_set((dsd_trunk_tuning_hooks){0});
    dsd_rigctl_query_hooks_set((dsd_rigctl_query_hooks){0});
    dsd_net_audio_input_hooks_set(NULL);
    dsd_udp_audio_hooks_set((dsd_udp_audio_hooks){0});
#ifdef USE_RADIO
    dsd_rtl_stream_io_hooks_set(NULL);
#endif
    if (rc == 0) {
        printf("EDACS_GRANT_TUNE_MATRIX: OK\n");
    }
    dsd_state_ext_free_all(&g_state);
    return rc;
}

// NOLINTEND(bugprone-implicit-widening-of-multiplication-result)
