// SPDX-License-Identifier: ISC
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */
/*-------------------------------------------------------------------------------
 * EDACS-FME
 * A program for decoding EDACS (ported to DSD-FME)
 * https://github.com/lwvmobile/edacs-fm
 *
 * Portions of this software originally from:
 * https://github.com/sp5wwp/ledacs
 * XTAL Labs
 * 30 IV 2016
 * Many thanks to SP5WWP for permission to use and modify this software
 *
 * Encoder/decoder for binary BCH codes in C (Version 3.1)
 * Robert Morelos-Zaragoza
 * 1994-7
 *
 * LWVMOBILE
 * 2023-11 Version EDACS-FM Florida Man Edition
 *
 * ilyacodes
 * 2024-03 rewrite EDACS standard parsing to spec, add reverse-engineered EA messages
 *-----------------------------------------------------------------------------*/

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_activity.h>
#include <dsd-neo/core/audio_sink.h>
#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/edacs_session.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/input_level.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/received_identity.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/dsp/analog_audio.h>
#include <dsd-neo/dsp/analog_rx.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/rate_converter.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/protocol/edacs/edacs.h>
#include <dsd-neo/protocol/edacs/edacs_bch.h>
#include <dsd-neo/runtime/colors.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/net_audio_input_hooks.h>
#include <dsd-neo/runtime/rigctl_query_hooks.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/shutdown.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/telemetry.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <dsd-neo/runtime/udp_audio_hooks.h>
#include <sndfile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "edacs_internal.h"

#include <dsd-neo/runtime/number_text.h>
#include <math.h>
#ifdef USE_RADIO
#include <dsd-neo/runtime/rtl_stream_io_hooks.h>
#endif

/* The per-call recording latches failed at its first short write (issue #708); a static WAV logs each one. */
static void
edacs_write_wav_short_block(SNDFILE* file, const short* samples, sf_count_t sample_count, const char* context) {
    if (sample_count <= 0) {
        return;
    }
    dsd_wav_segment_write(file, samples, (size_t)sample_count, context);
}

static void
edacs_print_group_label(const dsd_state* state, uint32_t id) {
    char name[DSD_SOURCE_ALIAS_NAME_MAX];
    if (id != 0U && dsd_tg_policy_lookup_group_label(state, id, NULL, 0, name, sizeof(name))) {
        DSD_FPRINTF(stderr, " [%s]", name);
    }
}

/* An RTL sample, or a sample converted to 48 kHz (issue #633), saturated to int16. */
static inline short
clip_float_to_short(float v) {
    if (v > 32767.0f) {
        return 32767;
    }
    if (v < -32768.0f) {
        return -32768;
    }
    return (short)lrintf(v);
}

static int
hamming_weight_u64(uint64_t v) {
    int n = 0;
    while (v != 0ULL) {
        n += (int)(v & 1ULL);
        v >>= 1;
    }
    return n;
}

static int
is_dotting_sequence_candidate(uint64_t sr) {
    const uint64_t a = 0xAAAAAAAAAAAAAAAAULL;
    const uint64_t b = 0x5555555555555555ULL;
    const int max_bit_errors = 6; // tolerate modest slicer noise on dotting
    int da = hamming_weight_u64(sr ^ a);
    int db = hamming_weight_u64(sr ^ b);
    return (da <= max_bit_errors || db <= max_bit_errors) ? 1 : 0;
}

const char*
edacs_lcn_status_string(int lcn) {
    if (lcn == 26 || lcn == 27) {
        return "[Reserved LCN Status]";
    }
    if (lcn == 28) {
        return "[Convert To Callee]";
    } else if (lcn == 29) {
        return "[Call Queued]";
    } else if (lcn == 30) {
        return "[System Busy]";
    } else if (lcn == 31) {
        return "[Call Denied]";
    } else {
        return "";
    }
}

static int
isAgencyCallGroup(int afs, const dsd_state* state) {
    int fs_mask = state->edacs_s_mask | (state->edacs_f_mask << state->edacs_f_shift);
    return (afs & fs_mask) == 0;
}

static int
isFleetCallGroup(int afs, const dsd_state* state) {
    if (isAgencyCallGroup(afs, state)) {
        return 0;
    }

    return (afs & state->edacs_s_mask) == 0;
}

//Bitwise vote-compare the three copies of a message received. Note that fr_2 and fr_5 are transmitted inverted.
unsigned long long
edacs_vote_frames(unsigned long long fr_1_4, unsigned long long fr_2_5, unsigned long long fr_3_6) {
    fr_2_5 = (~fr_2_5) & 0xFFFFFFFFFF;

    unsigned long long int msg_result = 0;
    for (int i = 0; i < 40; i++) {
        int bit_1 = (fr_1_4 >> i) & 1;
        int bit_2 = (fr_2_5 >> i) & 1;
        int bit_3 = (fr_3_6 >> i) & 1;

        //Vote: the value of the bit that we see the most is what we assume is correct
        if (bit_1 + bit_2 + bit_3 > 1) {
            // Note that we have to specify long long on the literal 1 to shift it more than 32 bits left
            msg_result |= (1ll << i);
        }
    }

    return msg_result & 0xFFFFFFFFFF;
}

short
edacs_apply_input_volume(const dsd_opts* opts, short sample) {
    if (opts->input_volume_multiplier <= 1) {
        return sample;
    }

    int v = (int)sample * opts->input_volume_multiplier;
    if (v > 32767) {
        v = 32767;
    } else if (v < -32768) {
        v = -32768;
    }
    return (short)v;
}

/* The audio input level of the triplet being collected (edacs_analog_publish_input_level()): the input samples it
   read, as they were read, before any rate conversion, whose filter can overshoot the rails or round off the input's
   peaks; and whether a read of it failed (an audio backend error or disconnect, dsd_audio_read() not returning its
   frame), which leaves samples that were never captured in it: such a triplet publishes no level. Held by the call,
   reset as each triplet starts; NULL where nothing measures. */
typedef struct {
    dsd_input_level_pcm16_moments moments;
    uint8_t read_failed;
} edacs_triplet_level;

static inline void
edacs_level_note(edacs_triplet_level* level, short sample) {
    if (level) {
        dsd_input_level_pcm16_moments_add(&level->moments, (int16_t)sample);
    }
}

/* edacs_level_note() for a sample whose read (@p read nonzero) returned it. */
static inline void
edacs_level_note_read(edacs_triplet_level* level, int read, short sample) {
    if (read) {
        edacs_level_note(level, sample);
    }
}

/* One audio backend (Pulse) sample into *@p raw, before the input volume: 1 when the read returned its frame. One that
   does not (a backend error or disconnect) leaves *@p raw as it was, which plays as before, and marks the triplet's
   level. */
static inline int
edacs_read_audio_raw(dsd_opts* opts, edacs_triplet_level* level, short* raw) {
    if (dsd_audio_read(opts->audio_in_stream, raw, 1) == 1) {
        return 1;
    }
    if (level) {
        level->read_failed = 1U;
    }
    return 0;
}

static void
edacs_fill_analog_block_pulse(dsd_opts* opts, edacs_triplet_level* level, short* block) {
    short sample = 0;
    for (int i = 0; i < 960; i++) {
        const int read = edacs_read_audio_raw(opts, level, &sample);
        block[i] = edacs_apply_input_volume(opts, sample);
        edacs_level_note_read(level, read, block[i]);
    }
}

/* An analog call starts with nothing owed from an earlier one's outage or quiet spell. */
static void
edacs_no_stream_reset(dsd_state* state) {
    state->edacs_no_stream_active = 0U;
    state->edacs_no_stream_seen = 0U;
    state->edacs_no_stream_owed = 0U;
    state->edacs_no_stream_paid = 0U;
}

#ifdef DSD_NEO_TEST_HOOKS
static uint64_t (*g_edacs_quiet_test_clock)(void) = NULL;

void
edacs_test_set_quiet_clock(uint64_t (*now_ms)(void)) {
    g_edacs_quiet_test_clock = now_ms;
}
#endif

/* The real-time clock a network quiet spell is measured on. */
static uint64_t
edacs_quiet_now_ms(void) {
#ifdef DSD_NEO_TEST_HOOKS
    if (g_edacs_quiet_test_clock) {
        return g_edacs_quiet_test_clock();
    }
#endif
    return dsd_realtime_mono_ms();
}

/* How long one TCP or UDP wait lasts: the decoder's input wait slice. */
enum { EDACS_NET_WAIT_SLICE_MS = 100 };

/* A TCP or UDP sender that went quiet (a squelched network audio source sends nothing, issue #667 D12): once the quiet
   spell, which began at @p since_ms on its first wait, has lasted a stream pause (DSD_ANALOG_STREAM_PAUSE_MIN_MS, as
   the decoder and the M17 encoder take it), all of it comes out as silent samples at the rate the input is read at,
   as a missing RTL stream's time does (edacs_no_stream_pay()). Its triplets have no power, so the call ends on its own
   squelch count, release marker or no-squelch watchdog, and the decoder goes back to the control channel. A shorter
   stall (a network hiccup while the sender still transmits) pays nothing: the read waits it out, as it always did. */
static void
edacs_net_quiet_pay(const dsd_opts* opts, dsd_state* state, uint64_t since_ms) {
    if (!state->edacs_no_stream_active) {
        state->edacs_no_stream_active = 1U;
        state->edacs_no_stream_since_ms = since_ms;
        state->edacs_no_stream_paid = 0U;
    }
    const uint64_t now_ms = edacs_quiet_now_ms();
    const uint64_t elapsed_ms =
        now_ms > state->edacs_no_stream_since_ms ? now_ms - state->edacs_no_stream_since_ms : 0U;
    if (elapsed_ms < (uint64_t)DSD_ANALOG_STREAM_PAUSE_MIN_MS) {
        return;
    }
    const uint64_t due = (elapsed_ms * (uint64_t)edacs_analog_input_rate_hz(opts)) / 1000U;
    if (due > state->edacs_no_stream_paid) {
        state->edacs_no_stream_owed += due - state->edacs_no_stream_paid;
        state->edacs_no_stream_paid = due;
    }
}

/* A bounded read of the TCP or UDP input: 1 with a sample, 0 when the input ended, -1 when none came in time. */
typedef int (*edacs_net_read_wait_fn)(dsd_opts* opts, int16_t* out, unsigned int timeout_ms);

static int
edacs_tcp_read_wait(dsd_opts* opts, int16_t* out, unsigned int timeout_ms) {
    return dsd_net_audio_input_hook_tcp_read_sample_wait(opts->tcp_in_ctx, out, timeout_ms);
}

/* One network sample, with the input volume, through @p read_wait: a quiet spell plays as silence
   (edacs_net_quiet_pay()). Returns 1 with a sample, 0 when the input ended (the caller's to say how) and -1 when
   shutdown was asked for meanwhile. */
static int
edacs_read_sample_net(dsd_opts* opts, dsd_state* state, short* out, edacs_net_read_wait_fn read_wait) {
    for (;;) {
        if (state->edacs_no_stream_owed > 0U) {
            state->edacs_no_stream_owed--;
            state->edacs_no_stream_seen = 1U;
            *out = 0;
            return 1;
        }
        const uint64_t wait_from_ms = edacs_quiet_now_ms();
        int16_t sample = 0;
        const int got = read_wait(opts, &sample, EDACS_NET_WAIT_SLICE_MS);
        if (got > 0) {
            state->edacs_no_stream_active = 0U;
            *out = edacs_apply_input_volume(opts, sample);
            return 1;
        }
        if (got == 0) {
            return 0;
        }
        if (dsd_exitflag_load() == 1) {
            return -1;
        }
        edacs_net_quiet_pay(opts, state, wait_from_ms);
    }
}

/* One TCP sample: 0 when the connection closed or failed, which closes it and asks for shutdown, as before, or when
   shutdown was asked for during a quiet spell. */
static inline int
edacs_read_sample_tcp(dsd_opts* opts, dsd_state* state, short* out) {
    const int got = edacs_read_sample_net(opts, state, out, edacs_tcp_read_wait);
    if (got == 0) {
        dsd_net_audio_input_hook_tcp_close(opts->tcp_in_ctx);
        opts->tcp_in_ctx = NULL;
        DSD_DIAG_FPRINTF(stderr, "Connection to TCP Server Disconnected (EDACS Analog).\n");
        DSD_DIAG_FPRINTF(stderr, "Closing DSD-neo.\n");
        dsd_request_shutdown(opts, state);
    }
    return got > 0;
}

/* One UDP sample: 0 when the input stopped, which asks for shutdown, as before, or when shutdown was asked for during
   a quiet spell. */
static inline int
edacs_read_sample_udp(dsd_opts* opts, dsd_state* state, short* out) {
    const int got = edacs_read_sample_net(opts, state, out, dsd_net_audio_input_hook_udp_read_sample_wait);
    if (got == 0) {
        dsd_request_shutdown(opts, state);
    }
    return got > 0;
}

static int
edacs_fill_analog_block_tcp(dsd_opts* opts, dsd_state* state, edacs_triplet_level* level, short* block) {
    for (int i = 0; i < 960; i++) {
        if (!edacs_read_sample_tcp(opts, state, &block[i])) {
            return 0;
        }
        edacs_level_note(level, block[i]);
    }
    return 1;
}

static int
edacs_fill_analog_block_udp(dsd_opts* opts, dsd_state* state, edacs_triplet_level* level, short* block) {
    for (int i = 0; i < 960; i++) {
        if (!edacs_read_sample_udp(opts, state, &block[i])) {
            return 0;
        }
        edacs_level_note(level, block[i]);
    }
    return 1;
}

#ifdef USE_RADIO
/* A read that found the RTL device with no stream (issue #518 D4: a USB stall recovery runs, rtl_tcp is not connected;
   DSD_RTL_READ_NO_STREAM): the silent samples the time since the run of such reads began pays for at the rate the
   stream is read at, less those already paid. The call loop is entered on a grant and holds the decoder until its call
   ends, so it does not wait the outage out: it plays the time that passes as closed squelch, and its own timers end
   the call (edacs_read_sample_rtl()). */
static void
edacs_no_stream_pay(const dsd_opts* opts, dsd_state* state) {
    const uint64_t now_ms = dsd_realtime_mono_ms();
    if (!state->edacs_no_stream_active) {
        state->edacs_no_stream_active = 1U;
        const uint64_t since_ms = dsd_rtl_stream_io_hook_no_stream_since_ms();
        state->edacs_no_stream_since_ms = since_ms != 0U && since_ms <= now_ms ? since_ms : now_ms;
        state->edacs_no_stream_paid = 0U;
    }
    const uint64_t rate_hz = (uint64_t)edacs_analog_input_rate_hz(opts);
    const uint64_t due = ((now_ms - state->edacs_no_stream_since_ms) * rate_hz) / 1000U;
    if (due > state->edacs_no_stream_paid) {
        state->edacs_no_stream_owed += due - state->edacs_no_stream_paid;
        state->edacs_no_stream_paid = due;
    }
}

/* One sample of the RTL stream, with its squelch flag into @p flag (or NULL) and its voice-lane sample into @p voice (or
   NULL); 0 when it ended, which asks for shutdown. While the device has no stream (DSD_RTL_READ_NO_STREAM), the time
   that passes comes out as silent samples with the squelch closed (edacs_no_stream_pay()), never as an end: the triplet
   that holds any has no RF power either (edacs_rtl_triplet_pwr()), so the level squelch closes whatever the stream last
   measured, and the call ends on its own hang timer whatever the squelch mode. */
static inline int
edacs_read_sample_rtl(dsd_opts* opts, dsd_state* state, short* out, float* voice, uint8_t* flag) {
    float rtl_sample = 0.0f;
    float voice_sample = 0.0f;
    if (!state->rtl_ctx) {
        dsd_request_shutdown(opts, state);
        return 0;
    }
    for (;;) {
        if (state->edacs_no_stream_owed > 0U) {
            state->edacs_no_stream_owed--;
            state->edacs_no_stream_seen = 1U;
            *out = 0;
            if (voice) {
                *voice = 0.0f;
            }
            if (flag) {
                *flag = DSD_SQUELCH_FLAG_CLOSED;
            }
            return 1;
        }
        int got = 0;
        const int read_rc =
            voice ? dsd_rtl_stream_io_hook_read_lanes(state, &rtl_sample, &voice_sample, flag, 1, &got,
                                                      DSD_RTL_READ_WANT_NO_STREAM)
                  : dsd_rtl_stream_io_hook_read_ex2(state, &rtl_sample, flag, 1, &got, DSD_RTL_READ_WANT_NO_STREAM);
        if (read_rc == DSD_RTL_READ_NO_STREAM) {
            edacs_no_stream_pay(opts, state);
            continue;
        }
        if (read_rc < 0 || got != 1) {
            dsd_request_shutdown(opts, state);
            return 0;
        }
        break;
    }
    /* The stream delivers: a later outage is paced from its own start. */
    state->edacs_no_stream_active = 0U;
    /* A gap in the stream (issue #518 D5: a USB recovery, an rtl_tcp reconnect): the analog call loop reads the stream
       itself, so it takes the gap up here, and the symbol reader never raises it again. The loop sees the count move
       across the triplet and plays that triplet as silence (edacs_analog_call()). */
    const uint64_t gap_seq = dsd_rtl_stream_metrics_hook_read_discontinuity_seq(state->rtl_stream_gap_seq);
    if (gap_seq != state->rtl_stream_gap_seq) {
        state->rtl_stream_gap_seq = gap_seq;
    }
    /* An I/Q replay's sample runs the decode clock to its capture time (issue #572) and notes the centre it was
       captured on (issue #575). */
    uint32_t replay_center_hz = 0U;
    (void)dsd_rtl_stream_metrics_hook_replay_advance_decode_clock(&replay_center_hz);
    if (dsd_opts_iq_replay_center_is_new(opts, replay_center_hz)) {
        dsd_frame_sync_note_replay_center(opts, state, replay_center_hz);
    }
    /* EDACS keeps the stream on the digital family, so this is the FSK discriminator output, on the modem's fixed
       scale (fsk_modem.h): the PCM range holds +/-6553 Hz, past EDACS voice's 5 kHz, and noise beyond it saturates;
       the release register reads it. The monitor's volume trim is not applied to it (nor to any FSK direct output,
       symbol_read_sample_rtl()): doubled, the upper half of the waveform would clip. */
    *out = clip_float_to_short(rtl_sample);
    /* The voice lane is the RTL monitor's audio (issue #518): float, so the trim scales it as it scales the monitor's
       (symbol_read_sample_rtl()), with nothing to clip, and the chain's RTL monitor source gain sets the level. */
    if (voice) {
        *voice = voice_sample * (float)opts->rtl_volume_multiplier;
    }
    return 1;
}

/* One block of the RTL stream, with each sample's squelch flag into @p flags and its voice-lane sample into @p voice
   (960 of each, or NULL). */
static int
edacs_fill_analog_block_rtl(dsd_opts* opts, dsd_state* state, short* block, float* voice, uint8_t* flags) {
    for (int i = 0; i < 960; i++) {
        if (!edacs_read_sample_rtl(opts, state, &block[i], voice ? &voice[i] : NULL, flags ? &flags[i] : NULL)) {
            return 0;
        }
    }
    return 1;
}
#endif

/* The input a converted block reads from, one sample at a time (issue #633). */
typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    edacs_triplet_level* level;
} edacs_analog_reader;

static int
edacs_read_converted_sample(void* ctx, float* sample, uint8_t* tag) {
#ifndef USE_RADIO
    (void)tag; /* Only the RTL stream carries squelch flags. */
#endif
    edacs_analog_reader* reader = (edacs_analog_reader*)ctx;
    short s = 0;
    int ok = 0;
    switch (reader->opts->audio_in_type) {
        case AUDIO_IN_TCP:
            ok = edacs_read_sample_tcp(reader->opts, reader->state, &s);
            edacs_level_note_read(reader->level, ok, s);
            break;
        case AUDIO_IN_UDP:
            ok = edacs_read_sample_udp(reader->opts, reader->state, &s);
            edacs_level_note_read(reader->level, ok, s);
            break;
        case AUDIO_IN_PULSE: {
            const int read = edacs_read_audio_raw(reader->opts, reader->level, &s);
            s = edacs_apply_input_volume(reader->opts, s);
            edacs_level_note_read(reader->level, read, s);
            ok = 1;
            break;
        }
#ifdef USE_RADIO
        case AUDIO_IN_RTL: ok = edacs_read_sample_rtl(reader->opts, reader->state, &s, NULL, tag); break;
#endif
        default: ok = 0; break;
    }
    *sample = (float)s;
    return ok;
}

#ifdef USE_RADIO
/* edacs_read_converted_sample() on the RTL stream with its voice lane: the sample into @p sample, its voice-lane
   sample into @p voice. */
static int
edacs_read_converted_rtl_pair(void* ctx, float* sample, float* voice, uint8_t* tag) {
    edacs_analog_reader* reader = (edacs_analog_reader*)ctx;
    short s = 0;
    const int ok = edacs_read_sample_rtl(reader->opts, reader->state, &s, voice, tag);
    *sample = (float)s;
    return ok;
}
#endif

/* A block of 960 samples at EDACS_ANALOG_RATE_HZ from an input at another rate, through @p conv: the symbol register,
   the audio chain, the sinks and the WAVs all count 48 kHz (issue #633). Each sample's squelch flag goes into @p flags
   (960, or NULL): the flag of the newest input sample it was made from. With @p voice (960, or NULL; RTL input only),
   the voice lane goes through @p voice_conv beside it, made from the same input samples. */
static int
edacs_fill_analog_block_converted(dsd_opts* opts, dsd_state* state, edacs_triplet_level* level,
                                  dsd_rate_converter* conv, dsd_rate_converter* voice_conv, short* block, float* voice,
                                  uint8_t* flags) {
    float out[960];
    edacs_analog_reader reader = {opts, state, level};
#ifdef USE_RADIO
    if (voice) {
        if (voice_conv == NULL
            || dsd_rate_converter_fill_pair(conv, voice_conv, out, voice, flags, 960U, edacs_read_converted_rtl_pair,
                                            &reader)
                   != 960) {
            return 0;
        }
    } else if (dsd_rate_converter_fill(conv, out, flags, 960U, edacs_read_converted_sample, &reader) != 960) {
        return 0;
    }
#else
    (void)voice_conv;
    (void)voice;
    if (dsd_rate_converter_fill(conv, out, flags, 960U, edacs_read_converted_sample, &reader) != 960) {
        return 0;
    }
#endif
    for (int i = 0; i < 960; i++) {
        block[i] = clip_float_to_short(out[i]);
    }
    return 1;
}

#ifdef USE_RADIO
/* The RF power of an RTL triplet: none when it holds silence for a missing stream (edacs_read_sample_rtl()), not the
   stream's last measurement, which stays where the carrier left it. */
static double
edacs_rtl_triplet_pwr(const dsd_state* state) {
    return state->edacs_no_stream_seen ? 0.0 : dsd_rtl_stream_io_hook_return_pwr(state);
}
#endif

/* The part of a triplet-long buffer (@p buf, or NULL) block @p i of a triplet fills. */
static uint8_t*
edacs_block_flags(uint8_t* buf, int i) {
    return buf ? buf + ((size_t)i * EDACS_ANALOG_BLOCK_SAMPLES) : NULL;
}

static float*
edacs_block_voice(float* buf, int i) {
    return buf ? buf + ((size_t)i * EDACS_ANALOG_BLOCK_SAMPLES) : NULL;
}

static int
edacs_collect_converted_triplet(dsd_opts* opts, dsd_state* state, edacs_triplet_level* level, dsd_rate_converter* conv,
                                dsd_rate_converter* voice_conv, short* const analog[3], float* voice, uint8_t* flags,
                                double* pwr) {
    for (int i = 0; i < 3; i++) {
        if (!edacs_fill_analog_block_converted(opts, state, level, conv, voice_conv, analog[i],
                                               edacs_block_voice(voice, i), edacs_block_flags(flags, i))) {
            return 0;
        }
    }
#ifdef USE_RADIO
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        *pwr = edacs_rtl_triplet_pwr(state);
        return 1;
    }
#endif
    *pwr = raw_pwr(analog[2], 960, 1);
    return 1;
}

static int
edacs_analog_triplet_args_valid(const dsd_opts* opts, const dsd_state* state, const short* analog1,
                                const short* analog2, const short* analog3) {
    return opts != NULL && state != NULL && analog1 != NULL && analog2 != NULL && analog3 != NULL;
}

static void
edacs_collect_pulse_triplet(dsd_opts* opts, edacs_triplet_level* level, short* analog1, short* analog2, short* analog3,
                            double* pwr) {
    edacs_fill_analog_block_pulse(opts, level, analog1);
    edacs_fill_analog_block_pulse(opts, level, analog2);
    edacs_fill_analog_block_pulse(opts, level, analog3);
    *pwr = raw_pwr(analog3, 960, 1);
}

static int
edacs_collect_udp_triplet(dsd_opts* opts, dsd_state* state, edacs_triplet_level* level, short* analog1, short* analog2,
                          short* analog3, double* pwr) {
    if (!edacs_fill_analog_block_udp(opts, state, level, analog1)
        || !edacs_fill_analog_block_udp(opts, state, level, analog2)
        || !edacs_fill_analog_block_udp(opts, state, level, analog3)) {
        return 0;
    }
    *pwr = raw_pwr(analog3, 960, 1);
    return 1;
}

static int
edacs_collect_tcp_triplet(dsd_opts* opts, dsd_state* state, edacs_triplet_level* level, short* analog1, short* analog2,
                          short* analog3, double* pwr) {
    if (!edacs_fill_analog_block_tcp(opts, state, level, analog1)) {
        return 0;
    }
    if (!edacs_fill_analog_block_tcp(opts, state, level, analog2)) {
        return 0;
    }
    if (!edacs_fill_analog_block_tcp(opts, state, level, analog3)) {
        return 0;
    }
    *pwr = raw_pwr(analog3, 960, 1);
    return 1;
}

#ifdef USE_RADIO
static int
edacs_collect_rtl_triplet(dsd_opts* opts, dsd_state* state, short* const analog[3], float* voice, uint8_t* flags,
                          double* pwr) {
    for (int i = 0; i < 3; i++) {
        if (!edacs_fill_analog_block_rtl(opts, state, analog[i], edacs_block_voice(voice, i),
                                         edacs_block_flags(flags, i))) {
            return 0;
        }
    }
    *pwr = edacs_rtl_triplet_pwr(state);
    return 1;
}
#endif

/* Whether EDACS reads analog voice from @p audio_in_type: Pulse, TCP, UDP and, with radio support, RTL. */
static int
edacs_analog_input_readable(dsd_audio_in_type audio_in_type) {
    switch (audio_in_type) {
        case AUDIO_IN_PULSE:
        case AUDIO_IN_TCP:
        case AUDIO_IN_UDP:
#ifdef USE_RADIO
        case AUDIO_IN_RTL:
#endif
            return 1;
        default: return 0;
    }
}

/* The triplet from the input, its RTL voice lane into @p rtl_voice (2880, or NULL; RTL input only). */
static int
edacs_collect_input_triplet(dsd_opts* opts, dsd_state* state, edacs_triplet_level* level, dsd_rate_converter* conv,
                            dsd_rate_converter* voice_conv, short* const analog[3], float* rtl_voice, uint8_t* flags,
                            double* pwr) {
    if (conv != NULL && conv->mode == DSD_RATE_CONVERTER_CONVERTING) {
        return edacs_analog_input_readable(opts->audio_in_type)
                   ? edacs_collect_converted_triplet(opts, state, level, conv, voice_conv, analog, rtl_voice, flags,
                                                     pwr)
                   : 0;
    }
    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE: edacs_collect_pulse_triplet(opts, level, analog[0], analog[1], analog[2], pwr); return 1;
        case AUDIO_IN_TCP: return edacs_collect_tcp_triplet(opts, state, level, analog[0], analog[1], analog[2], pwr);
        case AUDIO_IN_UDP: return edacs_collect_udp_triplet(opts, state, level, analog[0], analog[1], analog[2], pwr);
        case AUDIO_IN_RTL:
#ifdef USE_RADIO
            return edacs_collect_rtl_triplet(opts, state, analog, rtl_voice, flags, pwr);
#else
            return 0;
#endif
        default: return 0;
    }
}

/* The triplet's samples as its voice: audio input's, or an RTL stream's FSK output where the stream carries no voice
   lane (edacs_analog_voice_source()). */
static void
edacs_samples_as_voice(short* const analog[3], float* voice) {
    for (int b = 0; b < 3; b++) {
        float* block_voice = edacs_block_voice(voice, b);
        for (int i = 0; i < EDACS_ANALOG_BLOCK_SAMPLES; i++) {
            block_voice[i] = (float)analog[b][i];
        }
    }
}

/* edacs_collect_analog_triplet_lanes() into the three blocks @p analog, with the triplet's audio input level into
   @p level (or NULL), which starts over here. */
static int
edacs_collect_analog_triplet_level(dsd_opts* opts, dsd_state* state, edacs_triplet_level* level,
                                   dsd_rate_converter* conv, dsd_rate_converter* voice_conv, short* const analog[3],
                                   float* voice, uint8_t* flags, double* pwr) {
    if (!edacs_analog_triplet_args_valid(opts, state, analog[0], analog[1], analog[2]) || pwr == NULL) {
        return 0;
    }
    if (level) {
        dsd_input_level_pcm16_moments_reset(&level->moments);
        level->read_failed = 0U;
    }
    /* Audio input carries no flags: every sample reads open. */
    if (flags && opts->audio_in_type != AUDIO_IN_RTL) {
        DSD_MEMSET(flags, 0, (size_t)EDACS_ANALOG_TRIPLET_SAMPLES);
    }
    state->edacs_no_stream_seen = 0U;
    /* A rigctl peer's confirmed retune left the frequency left's samples queued in the input (issue #834): this
       reader is the decoder thread's next input read on an EDACS voice channel. */
    dsd_frame_sync_take_off_thread_unflushed_retunes(opts, state);
    if (state->input_drop_pending) {
        dsd_symbol_apply_input_drop(opts, state);
    }
    const int rtl = opts->audio_in_type == AUDIO_IN_RTL;
    if (!edacs_collect_input_triplet(opts, state, level, conv, voice_conv, analog, rtl ? voice : NULL, flags, pwr)) {
        return 0;
    }
    /* Audio input is its own voice: the samples as they are. */
    if (voice && !rtl) {
        edacs_samples_as_voice(analog, voice);
    }
    return 1;
}

int
edacs_collect_analog_triplet_lanes(dsd_opts* opts, dsd_state* state, dsd_rate_converter* conv,
                                   dsd_rate_converter* voice_conv, short* analog1, short* analog2, short* analog3,
                                   float* voice, uint8_t* flags, double* pwr) {
    short* const analog[3] = {analog1, analog2, analog3};
    return edacs_collect_analog_triplet_level(opts, state, NULL, conv, voice_conv, analog, voice, flags, pwr);
}

int
edacs_collect_analog_triplet_flags(dsd_opts* opts, dsd_state* state, dsd_rate_converter* conv, short* analog1,
                                   short* analog2, short* analog3, uint8_t* flags, double* pwr) {
    return edacs_collect_analog_triplet_lanes(opts, state, conv, NULL, analog1, analog2, analog3, NULL, flags, pwr);
}

int
edacs_collect_analog_triplet(dsd_opts* opts, dsd_state* state, dsd_rate_converter* conv, short* analog1, short* analog2,
                             short* analog3, double* pwr) {
    return edacs_collect_analog_triplet_flags(opts, state, conv, analog1, analog2, analog3, NULL, pwr);
}

int
edacs_analog_sql_kind(const dsd_opts* opts, int gate_running) {
    if (opts == NULL) {
        return EDACS_ANALOG_SQL_NONE;
    }
    if (dsd_squelch_mode_is_dynamic(opts->rtl_squelch_mode)) {
        /* The stream's per-sample gate, on a radio input whose demodulator runs it (the 9600 bit/s FSK path, NOISE as
           AUTO): a tracker with no plan keeps every flag open, and audio input carries none (issue #625). */
        return (dsd_squelch_input_kind(opts) == DSD_SQUELCH_INPUT_RADIO && gate_running) ? EDACS_ANALOG_SQL_GATE
                                                                                         : EDACS_ANALOG_SQL_NONE;
    }
    return dsd_squelch_level_in_force(opts) > 0.0 ? EDACS_ANALOG_SQL_LEVEL : EDACS_ANALOG_SQL_NONE;
}

size_t
edacs_gate_closed_run(size_t run, const uint8_t* flags, size_t count) {
    if (flags == NULL) {
        return 0U;
    }
    for (size_t i = 0; i < count; i++) {
        run = (flags[i] & DSD_SQUELCH_FLAG_CLOSED) ? run + 1U : 0U;
    }
    return run;
}

size_t
edacs_gate_hold_samples(int rate_hz) {
    const size_t hold = (size_t)4U * (size_t)EDACS_ANALOG_TRIPLET_SAMPLES;
    if (rate_hz <= 0) {
        return hold;
    }
    const size_t delay = (size_t)(((int64_t)DSD_SQUELCH_CLOSE_DELAY_MS * (int64_t)rate_hz + 999) / 1000);
    const size_t floor = (size_t)(((int64_t)EDACS_ANALOG_GATE_MIN_HOLD_MS * (int64_t)rate_hz + 999) / 1000);
    if (delay >= hold || hold - delay < floor) {
        return floor;
    }
    return hold - delay;
}

int
edacs_gate_count(size_t run, size_t hold) {
    if (run >= hold) {
        return 0;
    }
    const size_t closed_triplets = run / (size_t)EDACS_ANALOG_TRIPLET_SAMPLES;
    return closed_triplets >= 4U ? 1 : 5 - (int)closed_triplets;
}

unsigned long long
edacs_build_symbol_register(const dsd_opts* opts, dsd_state* state, const short* analog1) {
    if (opts == NULL || state == NULL || analog1 == NULL) {
        return 0ULL;
    }
    unsigned long long int sr = 0;
    for (int i = 0; i < 960; i += 5) {
        sr = sr << 1;
        sr += digitize(opts, state, (float)analog1[i]);
    }
    return sr;
}

void
edacs_reset_digitize_overflow(dsd_state* state) {
    if (state == NULL) {
        return;
    }
    if (state->dibit_buf_p > state->dibit_buf + 900000) {
        state->dibit_buf_p = state->dibit_buf + 200;
    }
    if (state->dmr_payload_p > state->dmr_payload_buf + 900000) {
        state->dmr_payload_p = state->dmr_payload_buf + 200;
    }
}

/* The rate EDACS analog voice is read at (issue #633): the RTL stream's output rate, the raw PCM rate of TCP and UDP
   input (read here directly, ahead of the input staging that brings 8-24 kHz up to 48 kHz for the decoder), or
   Pulse's. */
int
edacs_analog_input_rate_hz(const dsd_opts* opts) {
    if (!opts) {
        return EDACS_ANALOG_RATE_HZ;
    }
    switch (opts->audio_in_type) {
#ifdef USE_RADIO
        case AUDIO_IN_RTL: {
            const unsigned int rtl_rate = dsd_rtl_stream_metrics_hook_output_rate_hz();
            return rtl_rate > 0U ? (int)rtl_rate : EDACS_ANALOG_RATE_HZ;
        }
#endif
        case AUDIO_IN_TCP:
        case AUDIO_IN_UDP: return opts->wav_sample_rate > 0 ? opts->wav_sample_rate : EDACS_ANALOG_RATE_HZ;
        case AUDIO_IN_PULSE: return opts->pulse_digi_rate_in > 0 ? opts->pulse_digi_rate_in : EDACS_ANALOG_RATE_HZ;
        default: return EDACS_ANALOG_RATE_HZ;
    }
}

/* The analog voice chain (voice band-pass, legacy filters, then a fixed gain or the AGC) over a triplet's voice, in
   place, in one call, so the AGC places each sample's time exactly for its new-reception rule (issue #518). On an RTL
   input the voice is the stream's voice lane, FM monitor audio at the monitor's scale (rtl_stream_read_lanes()), never
   the FSK discriminator output the release register reads; on audio input it is the samples themselves.

   Each sample learns as the squelch the call runs heard it: with @p sql_flags (2880, the dynamic squelch's) by its own
   gate, else by @p heard (the level squelch's power test, 1 with no squelch). What plays or records the call, its
   talkgroup mute included, has no say in what the AGC learns, so a call the mute silences but the record policy keeps
   records at the level the AGC takes it to. @p first_of_call starts the chain over for another channel's call. The
   samples @p sql_flags closes then play silence, as the level squelch's zeroed I/Q silences a closed block. @p source
   is where the voice came from (edacs_analog_voice_source()). Returns 1 when any sample plays: one the dynamic squelch
   heard, or any at all without @p sql_flags. */
static int
edacs_process_analog_triplet(const dsd_opts* opts, dsd_state* state, float* voice, dsd_analog_audio_source source,
                             const uint8_t* sql_flags, int heard, int first_of_call, int rate_hz) {
    uint8_t learn[EDACS_ANALOG_TRIPLET_SAMPLES];
    int any_heard = 0;
    for (int i = 0; i < EDACS_ANALOG_TRIPLET_SAMPLES; i++) {
        learn[i] = sql_flags ? (uint8_t)((sql_flags[i] & DSD_SQUELCH_FLAG_CLOSED) == 0U) : (uint8_t)(heard != 0);
        any_heard |= learn[i];
    }
    (void)dsd_analog_audio_process_runs_f(opts, state, DSD_ANALOG_AUDIO_CHAIN_EDACS, voice,
                                          (size_t)EDACS_ANALOG_TRIPLET_SAMPLES, source, rate_hz,
                                          first_of_call ? DSD_ANALOG_AUDIO_RESET : 0U, learn);
    if (!sql_flags) {
        return 1;
    }
    for (int i = 0; i < EDACS_ANALOG_TRIPLET_SAMPLES; i++) {
        if (!learn[i]) {
            voice[i] = 0.0f;
        }
    }
    return any_heard;
}

/* The triplet's played voice into the three int16 blocks the outputs take, saturating (the AGC's limiter keeps it
   under). */
static void
edacs_voice_to_blocks(const float* voice, short* analog1, short* analog2, short* analog3) {
    short* const blocks[3] = {analog1, analog2, analog3};
    for (int b = 0; b < 3; b++) {
        const float* block_voice = voice + ((size_t)b * EDACS_ANALOG_BLOCK_SAMPLES);
        for (int i = 0; i < EDACS_ANALOG_BLOCK_SAMPLES; i++) {
            blocks[b][i] = clip_float_to_short(block_voice[i]);
        }
    }
}

// The mixers write to no output type while muted (audio_out 0) or with slot 1 switched off, so neither do these.
static int
edacs_analog_output_enabled(const dsd_opts* opts) {
    return opts->audio_out == 1 && opts->slot1_on == 1;
}

static int
edacs_should_emit_pulse_audio(const dsd_opts* opts) {
    return edacs_analog_output_enabled(opts) && opts->audio_out_type == 0;
}

static void
edacs_emit_pulse_audio(dsd_opts* opts, const short* analog1, const short* analog2, const short* analog3) {
    (void)dsd_audio_sink_write_device(DSD_AUDIO_SINK_RAW, opts->audio_raw_out, analog1, 960);
    (void)dsd_audio_sink_write_device(DSD_AUDIO_SINK_RAW, opts->audio_raw_out, analog2, 960);
    (void)dsd_audio_sink_write_device(DSD_AUDIO_SINK_RAW, opts->audio_raw_out, analog3, 960);
}

static int
edacs_should_emit_udp_audio(const dsd_opts* opts) {
    return edacs_analog_output_enabled(opts) && opts->audio_out_type == 8;
}

static void
edacs_emit_udp_audio(const dsd_opts* opts, dsd_state* state, const short* analog1, const short* analog2,
                     const short* analog3) {
    dsd_udp_audio_hook_blast_analog(opts, state, (size_t)960u * sizeof(short), analog1);
    dsd_udp_audio_hook_blast_analog(opts, state, (size_t)960u * sizeof(short), analog2);
    dsd_udp_audio_hook_blast_analog(opts, state, (size_t)960u * sizeof(short), analog3);
}

static int
edacs_should_emit_fd_audio(const dsd_opts* opts) {
    return edacs_analog_output_enabled(opts) && opts->audio_out_type == 1 && opts->floating_point == 0;
}

// Whether an output below receives the triplet: the writers' own gate (the mute and slot 1), then the stamp's shared
// output rule on the raw (analog) stream, the raw fd taking 16-bit output only. The audible-audio stamp follows only a
// triplet an output receives.
static int
edacs_analog_output_writes(const dsd_opts* opts) {
    return edacs_analog_output_enabled(opts)
           && dsd_audio_activity_output_plays(opts, opts->audio_raw_out, opts->floating_point == 0);
}

static void
edacs_emit_fd_audio(const dsd_opts* opts, const short* analog1, const short* analog2, const short* analog3) {
    (void)dsd_audio_sink_write_fd(opts->audio_out_fd, analog1, (size_t)960u * sizeof(short), sizeof(short));
    (void)dsd_audio_sink_write_fd(opts->audio_out_fd, analog2, (size_t)960u * sizeof(short), sizeof(short));
    (void)dsd_audio_sink_write_fd(opts->audio_out_fd, analog3, (size_t)960u * sizeof(short), sizeof(short));
}

// Analog voice never reaches the vocoder output gates, so its talkgroup gate is
// applied here: the active call on slot 0, as every other output path asks.
static int
edacs_analog_call_muted(const dsd_opts* opts, const dsd_state* state) {
    dsd_call_snapshot call;
    unsigned long target = 0UL;
    if (dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE
        && call.ota_target_id <= UINT32_MAX) {
        target = (unsigned long)call.ota_target_id;
    }
    int muted = 0;
    (void)dsd_audio_group_gate_mono(opts, state, target, 0, &muted);
    return muted;
}

void
edacs_emit_analog_audio(dsd_opts* opts, dsd_state* state, const short* analog1, const short* analog2,
                        const short* analog3, int squelch_open) {
    if (!edacs_analog_triplet_args_valid(opts, state, analog1, analog2, analog3)) {
        return;
    }
    if (edacs_analog_call_muted(opts, state)) {
        return;
    }
    if (dsd_audio_activity_armed() && squelch_open && edacs_analog_output_writes(opts)) {
        dsd_audio_activity_note();
    }
    if (edacs_should_emit_pulse_audio(opts)) {
        edacs_emit_pulse_audio(opts, analog1, analog2, analog3);
    }

    if (edacs_should_emit_udp_audio(opts)) {
        edacs_emit_udp_audio(opts, state, analog1, analog2, analog3);
    }

    if (edacs_should_emit_fd_audio(opts)) {
        edacs_emit_fd_audio(opts, analog1, analog2, analog3);
    }
}

int
edacs_build_static_wav_block(const short* src, short* out, size_t out_count) {
    if (src == NULL || out == NULL || out_count < 320U) {
        return -1;
    }
    for (int i = 0; i < 160; i++) {
        out[((size_t)i * 2) + 0] = src[(size_t)i * 6];
        out[((size_t)i * 2) + 1] = src[(size_t)i * 6];
    }
    return 0;
}

static void
edacs_write_static_wav_block(SNDFILE* wav, const short* src) {
    short ss[320];
    DSD_MEMSET(ss, 0, sizeof(ss));
    (void)edacs_build_static_wav_block(src, ss, sizeof(ss) / sizeof(ss[0]));
    edacs_write_wav_short_block(wav, ss, 320, "edacs static WAV");
}

void
edacs_write_analog_wav(dsd_opts* opts, const dsd_state* state, const short* analog1, const short* analog2,
                       const short* analog3) {
    int allow = 0;
    if (dsd_audio_record_policy_gate_slot(opts, state, 0, &allow) != 0 || !allow) {
        return;
    }
    if (opts->wav_out_f != NULL && opts->dmr_stereo_wav == 1) {
        edacs_write_wav_short_block(opts->wav_out_f, analog1, 960, "edacs WAV analog1");
        edacs_write_wav_short_block(opts->wav_out_f, analog2, 960, "edacs WAV analog2");
        edacs_write_wav_short_block(opts->wav_out_f, analog3, 960, "edacs WAV analog3");
    } else if (opts->wav_out_f != NULL && opts->static_wav_file == 1) {
        edacs_write_static_wav_block(opts->wav_out_f, analog1);
        edacs_write_static_wav_block(opts->wav_out_f, analog2);
        edacs_write_static_wav_block(opts->wav_out_f, analog3);
    }
}

int
edacs_update_squelch_count(double pwr, double sql, int count) {
    if (pwr < sql) {
        return count - 1;
    }
    return 5;
}

/* Whom the analog call on the air is to. An all-call is to every radio and a private call to one, which has no agency,
   fleet and subfleet: under standard addressing only a group's number has those. */
static void
edacs_print_analog_target(const dsd_state* state, int target, unsigned char lcn) {
    dsd_call_snapshot call;
    const int have = dsd_call_state_get(state, 0U, &call) > 0 && call.phase == DSD_CALL_PHASE_ACTIVE;
    if (have && dsd_call_snapshot_is_edacs_all_call(&call)) {
        DSD_FPRINTF(stderr, " TGT [ SYSTEM ] LCN [%02d] All-Call", lcn);
    } else if (state->ea_mode == 0 && !(have && call.kind == DSD_CALL_KIND_PRIVATE_VOICE)) {
        int a = (target >> state->edacs_a_shift) & state->edacs_a_mask;
        int f = (target >> state->edacs_f_shift) & state->edacs_f_mask;
        int s = target & state->edacs_s_mask;
        DSD_FPRINTF(stderr, " AFS [%03d] [%02d-%02d%01d] LCN [%02d]", target, a, f, s, lcn);
    } else {
        DSD_FPRINTF(stderr, " TGT [%08d] LCN [%02d]", target, lcn);
    }
}

static void
edacs_print_analog_status(const dsd_opts* opts, dsd_state* state, int afs, unsigned char lcn, double pwr, double sql,
                          int sql_kind, int gate_heard) {
    printFrameSync(opts, state, " EDACS", 0, "A");

    const int open = sql_kind == EDACS_ANALOG_SQL_GATE ? gate_heard : pwr > sql;
    if (open) {
        DSD_FPRINTF(stderr, "%s", KGRN);
    } else {
        DSD_FPRINTF(stderr, "%s", KRED);
    }
    /* The measurement is always a number; the threshold says "off" when this channel is not being gated at all (the
     * watchdog case below), and names the dynamic setting whose gate ends the call (issue #625: NOISE runs as AUTO). */
    char sql_text[DSD_SQUELCH_TEXT_SIZE + 12];
    if (sql_kind == EDACS_ANALOG_SQL_GATE) {
        const dsd_squelch_setting setting = dsd_squelch_setting_of_opts(opts);
        char setting_text[DSD_SQUELCH_TEXT_SIZE];
        (void)dsd_squelch_setting_format(&setting, setting_text, sizeof setting_text);
        DSD_SNPRINTF(sql_text, sizeof sql_text, "%s%s", setting_text,
                     setting.mode == DSD_SQUELCH_MODE_NOISE ? " (as auto)" : "");
    } else {
        (void)dsd_squelch_format(sql, " dB", sql_text, sizeof sql_text);
    }
    char pwr_text[32];
    (void)dsd_number_text(pwr_text, sizeof pwr_text, pwr_to_dB(pwr), 0, 1, 0);
    DSD_FPRINTF(stderr, " Analog PWR: %s dB SQL: %s", pwr_text, sql_text);

    edacs_print_analog_target(state, afs, lcn);

    if (opts->floating_point == 1) {
        DSD_FPRINTF(stderr, "Analog Floating Point Output Not Supported");
    }

    if (dsd_telemetry_is_active()) {
        /* Frame sync, which publishes the squelch's status, does not run during a call. */
        dsd_squelch_publish_status(opts, state);
        dsd_telemetry_publish_both_and_redraw(opts, state);
    }
}

int
edacs_should_release_voice(unsigned long long int sr, int sql_disabled, time_t start_time, double no_sql_watchdog_s) {
    if (is_dotting_sequence_candidate(sr)) {
        return 1;
    }
    if (sql_disabled && difftime(dsd_decode_time(), start_time) >= no_sql_watchdog_s) {
        LOG_WARN("edacs_analog: forcing VC release after %.0fs (SQL disabled, no release marker).\n",
                 no_sql_watchdog_s);
        return 1;
    }
    return 0;
}

double
edacs_no_sql_watchdog_window(double trunk_hangtime) {
    double no_sql_watchdog_s = trunk_hangtime * 10.0;
    if (no_sql_watchdog_s < 20.0) {
        no_sql_watchdog_s = 20.0;
    } else if (no_sql_watchdog_s > 60.0) {
        no_sql_watchdog_s = 60.0;
    }
    return no_sql_watchdog_s;
}

static void
edacs_print_sql_hit_counter(int count) {
#ifdef PRETTY_COLORS
    UNUSED(count);
#else
    DSD_FPRINTF(stderr, "SQL HIT: %d; ", 5 - count);
#endif
}

static void edacs_analog(dsd_opts* opts, dsd_state* state, int afs, unsigned char lcn, uint64_t tune_request);
static uint32_t edacs_radio_frequency(const dsd_opts* opts);
static long int edacs_heard_frequency(const dsd_opts* opts, uint32_t radio_hz);

void
edacs_update_lcn_count(dsd_state* state, int lcn) {
    // LCNs >= 26 are reserved status values (queued, busy, denied, etc).
    if (lcn > state->edacs_lcn_count && lcn < 26) {
        state->edacs_lcn_count = lcn;
    }
}

_Static_assert(DSD_RECENT_ACTIVITY_COUNT >= 26, "every EDACS channel LCN has a recent-activity row");

/* An assignment's LCN field names a channel only below 26: 26-31 are status values (reserved, convert to callee,
   queued, system busy, denied; edacs_lcn_status_string()). A status is no grant, so it gets no recent-activity row. */
static int
edacs_lcn_names_channel(int lcn) {
    return lcn >= 0 && lcn < 26;
}

static int
edacs_lcn_is_tunable(const dsd_state* state, int lcn) {
    return lcn > 0 && lcn < 26 && state->edacs_cc_lcn != 0 && state->trunk_lcn_freq[lcn - 1] != 0;
}

static void
edacs_prepare_voice_wav_output(dsd_opts* opts, dsd_state* state, int is_digital) {
    if (opts->dmr_stereo_wav != 1 || (opts->use_rigctl != 1 && opts->audio_in_type != AUDIO_IN_RTL)
        || is_digital == 1) {
        return;
    }

    opts->wav_out_f = close_and_publish_call_wav(opts->wav_out_f, opts, state, 0, opts->wav_out_file, opts->wav_out_dir,
                                                 opts->wav_out_open_time);
    opts->wav_out_f =
        open_wav_file(opts->wav_out_dir, opts->wav_out_file, sizeof opts->wav_out_file, EDACS_ANALOG_RATE_HZ, 0);
    opts->wav_out_open_time = dsd_decode_time();
    /* A slot 1 file that did not open opens again at the call's end, as the event layer's rotation reopens one
       (issue #708). */
    opts->wav_out_reopen = opts->wav_out_f != NULL ? (opts->wav_out_reopen & ~1) : (opts->wav_out_reopen | 1);
}

static int
edacs_tune_to_lcn(dsd_opts* opts, dsd_state* state, int lcn, uint64_t* request_id) {
    // LCN index is zero-based in trunk_lcn_freq[].
    dsd_trunk_tune_result tune_result =
        dsd_trunk_tuning_hook_tune_to_freq(opts, state, state->trunk_lcn_freq[lcn - 1], 0, request_id);
    if (!dsd_trunk_tune_result_is_ok(tune_result)) {
        return 0;
    }
    state->edacs_tuned_lcn = lcn;
    /* A tune accepted in flight can still fail: edacs_trunk_tick() watches it until it lands. */
    state->edacs_tune_request = tune_result == DSD_TRUNK_TUNE_RESULT_PENDING ? *request_id : 0U;
    state->edacs_tune_carrier_seq = state->carrier_seq;
    return 1;
}

/* The voice channel's state a return to the control channel drops. */
static void
edacs_clear_tuned_state(dsd_opts* opts, dsd_state* state) {
    opts->trunk_is_tuned = 0;
    state->payload_algid = 0;
    state->payload_keyid = 0;
    state->payload_miP = 0;
    state->edacs_tuned_lcn = -1;
    state->edacs_tune_request = 0U;
    state->p25_vc_freq[0] = state->p25_vc_freq[1] = 0;
    state->trunk_vc_freq[0] = state->trunk_vc_freq[1] = 0;
}

enum { EDACS_CC_RETURN_NONE = 0, EDACS_CC_RETURN_DONE = 1, EDACS_CC_RETURN_REFUSED = -1 };

static long int
edacs_cc_freq(const dsd_state* state) {
    return (state->trunk_cc_freq != 0) ? state->trunk_cc_freq : state->p25_cc_freq;
}

/* Ask the tuner for the control channel; a tune accepted in flight is watched (edacs_trunk_tick()) until it lands. */
static dsd_trunk_tune_result
edacs_tune_to_cc(dsd_opts* opts, dsd_state* state, long int cc) {
    uint64_t request = 0U;
    // Use centralized io/control tuning API
    const dsd_trunk_tune_result tune_result = dsd_trunk_tuning_hook_tune_to_cc(opts, state, cc, 0, &request);
    state->edacs_cc_return_request = tune_result == DSD_TRUNK_TUNE_RESULT_PENDING ? request : 0U;
    state->edacs_cc_return_carrier_seq = state->carrier_seq;
    return tune_result;
}

/* Who settles the failure of EDACS's tune @p request, asked for on carrier @p carrier_seq (discussion #717). */
enum {
    /* Not EDACS: the session is no longer a trunked EDACS one (trunking off, another mode), a reset tuning ledger (an
       input or device switch) no longer holds the request, or another owner has tuned since (a trunk-scan park, a
       channel step, another protocol's grant). The record is left to that owner, or to the engine, which reconciles
       the tuner frequency with the radio before it retires a failure no trunking owns. EDACS forgets its reference. */
    EDACS_FAILURE_HANDED_OVER = 0,
    /* EDACS holds the record, but a carrier boundary since (a typed tune, a stream restart) moved the receiver, whose
       new carrier its owner set: no other owner will settle the record, so EDACS lets it go, and touches nothing of the
       new carrier's. */
    EDACS_FAILURE_RECORD_ONLY = 1,
    /* EDACS owns the receiver's recovery: it rolls its own state back, and retunes when the tuner is free for it. */
    EDACS_FAILURE_OWNED = 2,
};

/* Read while @p request still gates frames, before anything lets it go. */
static int
edacs_tune_failure_owner(const dsd_opts* opts, const dsd_state* state, uint64_t request, uint32_t carrier_seq) {
    if (opts->trunk_enable != 1 || !dsd_edacs_session(opts, state) || dsd_trunk_tuning_last_request() != request
        || dsd_trunk_tuning_pending_request() != request) {
        return EDACS_FAILURE_HANDED_OVER;
    }
    return state->carrier_seq == carrier_seq ? EDACS_FAILURE_OWNED : EDACS_FAILURE_RECORD_ONLY;
}

/* Tune a trunked session that is on a voice channel back to the control channel and drop the voice channel's state.
   NONE when there is nothing to return from or to (trunking off, not tuned, no control channel known); REFUSED, with
   the session left as it was, when the tune was not accepted. */
static int
edacs_return_to_cc(dsd_opts* opts, dsd_state* state) {
    const long int cc = edacs_cc_freq(state);
    if ((opts->trunk_enable != 1) || cc == 0 || (opts->trunk_is_tuned != 1)) {
        return EDACS_CC_RETURN_NONE;
    }
    if (!dsd_trunk_tune_result_is_ok(edacs_tune_to_cc(opts, state, cc))) {
        return EDACS_CC_RETURN_REFUSED;
    }
    edacs_clear_tuned_state(opts, state);
    return EDACS_CC_RETURN_DONE;
}

/* A grant's tune that was accepted in flight failed (issue #717): the radio reads the control channel again. Where
   EDACS owns the recovery, the call the grant opened ends, as on any retune away from it, the failed request is let go,
   since nothing is left staged for it (it no longer withholds the control channel's frames), and the session returns
   to the control channel when the tuner is free for it; otherwise, or where no control-channel tune is accepted, the
   receiver stays where it is, so only the voice channel's state goes. A failure EDACS no longer owns (see
   edacs_tune_failure_owner()) touches nothing but EDACS's own tracking: the call, the tuned flag, the frequencies and
   the crypto in force may be another owner's by now. */
static void
edacs_grant_tune_failed(dsd_opts* opts, dsd_state* state, uint64_t tune_request) {
    const int owner = edacs_tune_failure_owner(opts, state, tune_request, state->edacs_tune_carrier_seq);
    if (owner != EDACS_FAILURE_OWNED) {
        if (owner == EDACS_FAILURE_RECORD_ONLY) {
            dsd_trunk_tuning_request_disown(tune_request);
        }
        state->edacs_tune_request = 0U;
        state->edacs_tuned_lcn = -1;
        return;
    }
    LOG_WARN("EDACS: the tune to LCN %d failed; back to the control channel.\n", state->edacs_tuned_lcn);
    const double nowm = dsd_decode_now_mono_s();
    if (dsd_call_state_end_ex(state, 0U, nowm, DSD_CALL_END_EXPLICIT) != 0) {
        dsd_event_sync_slot(opts, state, 0);
    }
    dsd_trunk_tuning_request_disown(tune_request);
    if (!dsd_trunk_tuning_hook_tuner_free(opts, state) || edacs_return_to_cc(opts, state) != EDACS_CC_RETURN_DONE) {
        edacs_clear_tuned_state(opts, state);
    }
    state->last_cc_sync_time = dsd_decode_time();
    state->last_cc_sync_time_m = nowm;
}

/* A return to the control channel that was accepted in flight (discussion #717). One that fails left the radio where
   it was and withholds every frame until an owner settles it, and the session already reads as on the control channel,
   so nothing else would: it is let go and, while EDACS still owns the recovery and the tuner is free for it, asked for
   again, as long as the tuner takes the request. Otherwise, or after a refusal, the receiver stays where it is,
   decoding. A failure handed over to another owner (edacs_tune_failure_owner()) stays in the ledger for that owner or
   the engine, which reconciles the tuner frequency before it retires it; EDACS only forgets it. */
static void
edacs_cc_return_tick(dsd_opts* opts, dsd_state* state) {
    const uint64_t request = state->edacs_cc_return_request;
    const dsd_trunk_tune_result status = dsd_trunk_tuning_request_status(request, NULL);
    if (status == DSD_TRUNK_TUNE_RESULT_PENDING) {
        return;
    }
    state->edacs_cc_return_request = 0U;
    if (status == DSD_TRUNK_TUNE_RESULT_OK) {
        return;
    }
    const int owner = edacs_tune_failure_owner(opts, state, request, state->edacs_cc_return_carrier_seq);
    if (owner == EDACS_FAILURE_HANDED_OVER) {
        return;
    }
    dsd_trunk_tuning_request_disown(request);
    const long int cc = edacs_cc_freq(state);
    if (owner == EDACS_FAILURE_OWNED && cc != 0 && opts->trunk_is_tuned != 1
        && dsd_trunk_tuning_hook_tuner_free(opts, state)) {
        LOG_WARN("EDACS: the return to the control channel failed; asking for it again.\n");
        (void)edacs_tune_to_cc(opts, state, cc);
    }
}

void
edacs_trunk_tick(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    if (state->edacs_cc_return_request != 0U) {
        edacs_cc_return_tick(opts, state);
    }
    if (state->edacs_tune_request == 0U) {
        return;
    }
    const uint64_t tune_request = state->edacs_tune_request;
    if (opts->trunk_is_tuned != 1 || state->edacs_tuned_lcn <= 0) {
        /* The session left the voice channel another way (eot_cc(), the hangtime return): nothing to watch. */
        state->edacs_tune_request = 0U;
        return;
    }
    const dsd_trunk_tune_result status = dsd_trunk_tuning_request_status(tune_request, NULL);
    if (status == DSD_TRUNK_TUNE_RESULT_PENDING) {
        return;
    }
    if (status == DSD_TRUNK_TUNE_RESULT_OK) {
        /* Landed: not asked again, so its record leaving the bounded history cannot read as a failure later. */
        state->edacs_tune_request = 0U;
        return;
    }
    edacs_grant_tune_failed(opts, state, tune_request);
}

/* An all-call is a one-to-many call, so a group call: the policy judges it as one on group 0, and it is shown, stored
   and recorded as one. What tells it from a call to group 0 is its flag (dsd_call_snapshot_is_edacs_all_call()). */
static dsd_call_kind
edacs_voice_call_kind(uint16_t call_flags) {
    if ((call_flags & (EDACS_IS_GROUP | EDACS_IS_ALL_CALL)) != 0) {
        return DSD_CALL_KIND_GROUP_VOICE;
    }
    if ((call_flags & EDACS_IS_INDIVIDUAL) != 0) {
        return DSD_CALL_KIND_PRIVATE_VOICE;
    }
    return DSD_CALL_KIND_VOICE;
}

static int
edacs_observation_protocol(const dsd_state* state, int is_digital) {
    int sync = state != NULL ? state->synctype : DSD_SYNC_NONE;
    if (!DSD_SYNC_IS_EDACS(sync) && state != NULL) {
        sync = state->lastsynctype;
    }
    const int inverted = sync == DSD_SYNC_EDACS_NEG || sync == DSD_SYNC_PROVOICE_NEG;
    if (is_digital) {
        return inverted ? DSD_SYNC_PROVOICE_NEG : DSD_SYNC_PROVOICE_POS;
    }
    return inverted ? DSD_SYNC_EDACS_NEG : DSD_SYNC_EDACS_POS;
}

static dsd_call_observation
edacs_voice_observation(const dsd_state* state, int lcn, int is_digital, uint64_t target, uint64_t source,
                        dsd_call_kind kind, uint16_t call_flags) {
    dsd_call_observation observation = {
        .protocol = edacs_observation_protocol(state, is_digital),
        .slot = 0U,
        .kind = kind,
        .ota_target_id = target,
        .policy_target_id = target,
        .ota_source_id = source,
        .channel = lcn > 0 ? (uint32_t)lcn : 0U,
        .frequency_hz = lcn > 0 && lcn < 26 ? state->trunk_lcn_freq[lcn - 1] : 0,
        .service_options = call_flags,
        .emergency = (uint8_t)((call_flags & EDACS_IS_EMERGENCY) != 0),
        .has_service_metadata = 1U,
    };
    if ((call_flags & EDACS_IS_ALL_CALL) != 0) {
        DSD_SNPRINTF(observation.target_text, sizeof observation.target_text, "%s",
                     DSD_CALL_EDACS_ALL_CALL_TARGET_TEXT);
    } else if ((call_flags & EDACS_IS_GROUP) != 0 && target == 0U) {
        DSD_SNPRINTF(observation.target_text, sizeof observation.target_text, "%s",
                     DSD_CALL_EDACS_GROUP_ZERO_TARGET_TEXT);
    }
    return observation;
}

static void
edacs_publish_voice_grant(dsd_state* state, int lcn, int is_digital, uint64_t target, uint64_t source,
                          dsd_call_kind kind, const dsd_call_observation* observation) {
    char notice[DSD_RECENT_ACTIVITY_TEXT_SIZE];
    const char* mode = is_digital ? "Digital" : "Analog";
    if ((observation->service_options & EDACS_IS_ALL_CALL) != 0) {
        DSD_SNPRINTF(notice, sizeof notice, "%s all-call grant SRC %llu", mode, (unsigned long long)source);
    } else if ((observation->service_options & EDACS_IS_INTERCONNECT) != 0) {
        /* A telephone call names one party, a group or the radio it is with. */
        const int to_group = kind == DSD_CALL_KIND_GROUP_VOICE;
        DSD_SNPRINTF(notice, sizeof notice, "%s interconnect grant %s %llu", mode, to_group ? "TGT" : "SRC",
                     (unsigned long long)(to_group ? target : source));
    } else {
        DSD_SNPRINTF(notice, sizeof notice, "%s %s grant TGT %llu SRC %llu", mode,
                     kind == DSD_CALL_KIND_PRIVATE_VOICE ? "private" : "group", (unsigned long long)target,
                     (unsigned long long)source);
    }
    if (edacs_lcn_names_channel(lcn)) {
        (void)dsd_recent_activity_publish(state, (uint8_t)lcn, observation, notice, 0U);
    }
}

/* An analog call on an RTL input plays the stream's voice lane (issue #518): asked for before its tune, so the voice
   channel's samples all carry it, and stopped when the call ends or its tune is refused. A stream that cannot carry
   it is not asked, since the lane's work would go nowhere (edacs_analog_voice_source()). */
static void
edacs_voice_lane_set(const dsd_opts* opts, int is_digital, int enable) {
#ifdef USE_RADIO
    if (is_digital == 0 && opts->audio_in_type == AUDIO_IN_RTL
        && (enable == 0 || dsd_rtl_stream_io_hook_voice_lane_available())) {
        dsd_rtl_stream_io_hook_set_voice_lane(enable);
    }
#else
    (void)opts;
    (void)is_digital;
    (void)enable;
#endif
}

/* The source a voice call is judged and published with: 0 (not known) for none. Every caller passes a source field it
   decoded (a 14-bit standard or 20-bit EA LID), so 0x800 is radio 2048, kept: it was once dropped as a placeholder no
   message stores any more, which hid that radio from a Hold on it and from the radio list. Admission and the call's
   publication use this one value, so the policy that tunes a call judges the source the audio gate later sees. */
static uint32_t
edacs_call_source(int call_source) {
    return call_source > 0 && call_source != 999999999 ? (uint32_t)call_source : 0U;
}

/* What became of the return to the control channel EDACS last kept (edacs_reception::return_state). */
enum {
    EDACS_RETURN_SERVES = 0,  /* the control channel named last */
    EDACS_RETURN_ROTATED = 1, /* the site has named another since */
    EDACS_RETURN_LEFT = 2,    /* it is of a reception that ended */
};

/* The EDACS reception (DSD_STATE_EXT_PROTO_EDACS_RECEPTION): a stay of the receiver at one site, as the site's own messages
   name it. It is kept apart from the received identity (dsd_state::rx_id), which a sync of another protocol, true or not,
   and a change of settings start over. */
typedef struct {
    dsd_state* state;  /* the state it is an extension of */
    uint32_t move_seq; /* dsd_state::rx_move_seq */
    int ea_mode;       /* dsd_state::ea_mode */
    /* What the site named, the number + 1; 0 not yet. */
    uint32_t system;
    uint32_t area;
    uint32_t site;
    int cc_lcn;           /* its control channel; 0 not yet */
    uint32_t cc_radio_hz; /* where a radio input heard that; 0 off one */
    int cc_read_lcn;    /* the control channel an imported list holds at 0 whose frequency a rigctl peer gave; 0 none */
    long int return_hz; /* the return to the control channel (trunk_cc_freq) EDACS last kept; 0 none */
    int return_state;   /* EDACS_RETURN_* */
    uint64_t list_rev;  /* the list learned into (dsd_state::lcn_list_rev) */
    long int learned_hz[25]; /* what was learned over the air for each of its rows; 0 none */
} edacs_reception;

static edacs_reception*
edacs_reception_held(const dsd_state* state) {
    return DSD_STATE_EXT_GET_AS(edacs_reception, state, DSD_STATE_EXT_PROTO_EDACS_RECEPTION);
}

/* Keep @p cc as the control channel calls return to. */
static void
edacs_keep_return(dsd_state* state, long int cc) {
    edacs_reception* held = edacs_reception_held(state);
    if (held != NULL) {
        held->return_hz = cc;
        held->return_state = EDACS_RETURN_SERVES;
    }
    state->p25_cc_freq = cc;
    state->trunk_cc_freq = cc;
}

/* The control channel for a grant's call to return to where the one kept does not serve: none is kept, as for a site heard
   before trunking was turned on, or the site has left it. The listed frequency of the LCN the site named, else where the
   receiver is, which reads the grant there: a radio input's, or a rigctl peer's, asked before the tune. 0 to leave the
   return as it is: the one kept serves, the site named none, or a radio input is no longer where it was named. */
static long int
edacs_grant_return(const dsd_opts* opts, const dsd_state* state) {
    const edacs_reception* held = edacs_reception_held(state);
    const long int kept = edacs_cc_freq(state);
    if (held == NULL || (kept != 0 && !(held->return_state != EDACS_RETURN_SERVES && kept == held->return_hz))
        || held->cc_lcn <= 0 || held->cc_lcn > 25) {
        return 0L;
    }
    const uint32_t radio_hz = edacs_radio_frequency(opts);
    if (held->cc_radio_hz != 0U && radio_hz != 0U && held->cc_radio_hz != radio_hz) {
        return 0L;
    }
    const long int listed = state->trunk_lcn_freq[held->cc_lcn - 1];
    return listed != 0 ? listed : edacs_heard_frequency(opts, radio_hz);
}

static void
edacs_try_tune_voice_call(dsd_opts* opts, dsd_state* state, int lcn, int is_digital, int call_target, int call_source,
                          uint16_t call_flags, int tune_allowed) {
    const uint64_t target = call_target > 0 && call_target != 999999999 ? (uint64_t)call_target : 0U;
    const uint64_t source = edacs_call_source(call_source);
    const dsd_call_kind kind = edacs_voice_call_kind(call_flags);
    const dsd_call_observation observation =
        edacs_voice_observation(state, lcn, is_digital, target, source, kind, call_flags);
    edacs_publish_voice_grant(state, lcn, is_digital, target, source, kind, &observation);

    if (!tune_allowed || opts->trunk_enable != 1 || !edacs_lcn_is_tunable(state, lcn)) {
        return;
    }

    const long int grant_return = edacs_grant_return(opts, state);
    uint64_t tune_request = 0U;
    edacs_voice_lane_set(opts, is_digital, 1);
    if (!edacs_tune_to_lcn(opts, state, lcn, &tune_request)) {
        edacs_voice_lane_set(opts, is_digital, 0);
        return;
    }
    if (grant_return != 0) {
        edacs_keep_return(state, grant_return);
    }
    /* Audio in the slot file that no active call owns closes before the grant's call is observed (issue #888): the
       tune flushes it only when it moves the receiver, and the grant's row would otherwise name it, published and
       exported by the analog rotation below or by the digital call's commit. It closes as the ended epoch's that has
       yet to commit, else as no row's, unexported. An active outgoing call keeps it: the commit this observation
       brings closes it under its row. */
    dsd_event_flush_orphan_recordings(opts, state);
    if (dsd_call_state_observe(state, &observation, DSD_CALL_BOUNDARY_CONTINUE) > 0) {
        dsd_event_sync_slot(opts, state, 0U);
    }
    edacs_prepare_voice_wav_output(opts, state, is_digital);
    if (is_digital == 0) {
        edacs_analog(opts, state, call_target, (unsigned char)lcn, tune_request);
    }
    edacs_voice_lane_set(opts, is_digital, 0);
}

static void
edacs_publish_data_activity(dsd_state* state, int lcn, uint64_t target, uint64_t source, const char* notice) {
    dsd_call_observation observation =
        dsd_call_observation_data(edacs_observation_protocol(state, 0), 0U, source, target);
    observation.channel = lcn > 0 ? (uint32_t)lcn : 0U;
    observation.frequency_hz = lcn > 0 && lcn < 26 ? state->trunk_lcn_freq[lcn - 1] : 0;
    if (edacs_lcn_names_channel(lcn)) {
        (void)dsd_recent_activity_publish(state, (uint8_t)lcn, &observation, notice, 0U);
    }
}

/* A test call (an individual call with no parties) is the site checking its equipment: no radio made it and nobody
   speaks. Its channel shows as busy, and that is all: no voice grant and no tune. */
static void
edacs_publish_test_call(dsd_state* state, int lcn, int is_update) {
    edacs_publish_data_activity(state, lcn, 0U, 0U,
                                is_update ? "EDACS test-call update" : "EDACS test-call assignment");
}

/* Why no squelch decides an analog call, once each time that starts: the fallback watchdog then releases it. */
static void
edacs_log_no_squelch(const dsd_opts* opts, double no_sql_watchdog_s) {
    if (!dsd_squelch_mode_is_dynamic(opts->rtl_squelch_mode)) {
        LOG_WARN("edacs_analog: SQL disabled (<=0). Enabling %.0fs fallback release watchdog.\n", no_sql_watchdog_s);
    } else if (dsd_squelch_input_kind(opts) != DSD_SQUELCH_INPUT_RADIO) {
        LOG_WARN("edacs_analog: --squelch %s runs on a radio input only. Enabling %.0fs fallback release watchdog.\n",
                 opts->rtl_squelch_mode == DSD_SQUELCH_MODE_NOISE ? "noise" : "auto", no_sql_watchdog_s);
    } else {
        LOG_WARN("edacs_analog: the auto squelch is not running on this channel (no channel plan). Enabling %.0fs "
                 "fallback release watchdog.\n",
                 no_sql_watchdog_s);
    }
}

/* The reception a triplet is read in (issue #633): the trunk-tuning generation, the RTL stream generation (RTL input)
   and the PCM input stream generation, as dsd_analog_audio_block_begin() notes them for the audio chain. */
typedef struct {
    uint64_t tune_generation;
    uint32_t rtl_generation;
    uint32_t pcm_generation;
} edacs_analog_reception;

static edacs_analog_reception
edacs_analog_reception_now(const dsd_opts* opts) {
    edacs_analog_reception r;
    r.tune_generation = dsd_trunk_tuning_generation();
#ifdef USE_RADIO
    r.rtl_generation = opts->audio_in_type == AUDIO_IN_RTL ? dsd_rtl_stream_metrics_hook_stream_generation() : 0U;
#else
    r.rtl_generation = 0U;
#endif
    r.pcm_generation = opts->pcm_input_generation;
    return r;
}

static int
edacs_analog_reception_equal(const edacs_analog_reception* a, const edacs_analog_reception* b) {
    return a->tune_generation == b->tune_generation && a->rtl_generation == b->rtl_generation
           && a->pcm_generation == b->pcm_generation;
}

enum { EDACS_TUNE_LEAVE = -1, EDACS_TUNE_WAIT = 0, EDACS_TUNE_PLAY = 1 };

/* What the call's tune allows the triplet just read (issue #633). A tune that failed (the radio reads the previous
   channel again) leaves the call; one still in flight, or any other unresolved retune (the gate the monitor uses),
   discards the triplet. A tune seen landed is not asked again, so its record leaving the bounded history cannot read
   as a failure later in the call; nor is it watched any more (edacs_trunk_tick()). */
static int
edacs_analog_tune_gate(dsd_state* state, uint64_t tune_request, int* tune_landed) {
    if (tune_request != 0U && !*tune_landed) {
        const dsd_trunk_tune_result status = dsd_trunk_tuning_request_status(tune_request, NULL);
        if (status == DSD_TRUNK_TUNE_RESULT_FAILED || status == DSD_TRUNK_TUNE_RESULT_TIMEOUT) {
            return EDACS_TUNE_LEAVE;
        }
        if (status == DSD_TRUNK_TUNE_RESULT_OK) {
            *tune_landed = 1;
            if (state->edacs_tune_request == tune_request) {
                state->edacs_tune_request = 0U;
            }
        }
    }
    return dsd_trunk_tuning_pending_request() != 0U ? EDACS_TUNE_WAIT : EDACS_TUNE_PLAY;
}

/* TCP and UDP analog voice is read straight off the socket, past the input staging that brings 8-24 kHz up to 48 kHz
   for the decoder (issue #633). What the staging held from before the call is stale once it ends: the next staged
   sample starts it over (dsd_pcm_input_stage_resample() primes its filter again). */
static void
edacs_analog_leave_input_staging(dsd_opts* opts) {
    if (opts->audio_in_type == AUDIO_IN_TCP || opts->audio_in_type == AUDIO_IN_UDP) {
        dsd_opts_reset_input_upsample_state(opts);
    }
}

/* One analog call's state across its triplets (issue #633). */
typedef struct {
    int afs;
    unsigned char lcn;
    uint64_t tune_request;
    int tune_landed;
    /* The squelch the triplet runs (EDACS_ANALOG_SQL_*) and the level in force, decided per triplet so a live change
       takes effect within one; the kind the no-squelch notice was last given for; and the dynamic squelch's closed run,
       in samples at the chain's rate (issue #625). */
    int sql_kind;
    int logged_kind;
    double sql;
    size_t gate_closed_run;
    double no_sql_watchdog_s;
    time_t start;
    /* The input converted to EDACS_ANALOG_RATE_HZ where it runs at another rate, its RTL voice lane beside it (the two
       converters are configured and cleared together, so they stay in step), and the rate they are set for. */
    dsd_rate_converter conv;
    dsd_rate_converter voice_conv;
    int conv_in_hz;
    edacs_analog_reception last_reception;
    int have_reception;
    int discarding;
    time_t discard_since;
    int first_of_call;
    /* Where the call's voice comes from, decided at its start (edacs_analog_voice_source()), and the triplet's voice
       (issue #518): the RTL stream's voice lane, its FSK output where it carries no lane, or the audio input's
       samples. */
    dsd_analog_audio_source voice_source;
    float voice[EDACS_ANALOG_TRIPLET_SAMPLES];
    /* The triplet's audio input level (edacs_analog_publish_input_level()). */
    edacs_triplet_level level;
} edacs_analog_ctx;

/* Both converters drop what they hold: the samples and their voice lane start over together. */
static void
edacs_analog_clear_converters(edacs_analog_ctx* call) {
    dsd_rate_converter_clear(&call->conv);
    dsd_rate_converter_clear(&call->voice_conv);
}

/* Sets the call's converter for the rate the input is read at now; 0 when that rate cannot be converted. */
static int
edacs_analog_track_rate(const dsd_opts* opts, edacs_analog_ctx* call) {
    const int in_hz = edacs_analog_input_rate_hz(opts);
    if (in_hz == call->conv_in_hz) {
        return 1;
    }
    const int mode = dsd_rate_converter_configure(&call->conv, in_hz, EDACS_ANALOG_RATE_HZ);
    if (mode != DSD_RATE_CONVERTER_IDENTITY && mode != DSD_RATE_CONVERTER_CONVERTING) {
        LOG_ERROR("edacs_analog: analog voice at %d Hz cannot be converted to %d Hz; leaving the call.\n", in_hz,
                  EDACS_ANALOG_RATE_HZ);
        return 0;
    }
    /* On an RTL input the voice lane converts beside the samples, alike; audio input is its own voice. */
    if (opts->audio_in_type == AUDIO_IN_RTL
        && dsd_rate_converter_configure(&call->voice_conv, in_hz, EDACS_ANALOG_RATE_HZ) != mode) {
        LOG_ERROR("edacs_analog: no memory to convert the voice lane from %d Hz; leaving the call.\n", in_hz);
        return 0;
    }
    call->conv_in_hz = in_hz;
    return 1;
}

/* The reception a triplet was read in, against the one it started in and the one the last triplet ended in: the
   converter carries no samples across a retune, whether it landed between triplets or during this one. Returns 1 when
   it landed during this one. */
static int
edacs_analog_note_reception(const dsd_opts* opts, edacs_analog_ctx* call, const edacs_analog_reception* before) {
    const edacs_analog_reception after = edacs_analog_reception_now(opts);
    const int moved = !edacs_analog_reception_equal(before, &after);
    if (moved) {
        edacs_analog_clear_converters(call);
    }
    call->last_reception = after;
    call->have_reception = 1;
    return moved;
}

/* The squelch the triplet just read runs, and the no-squelch notice each time none starts deciding the call. */
static void
edacs_analog_note_squelch(const dsd_opts* opts, const dsd_state* state, edacs_analog_ctx* call) {
    call->sql_kind = edacs_analog_sql_kind(opts, dsd_squelch_stream_gate_running(opts, state));
    if (call->sql_kind == EDACS_ANALOG_SQL_NONE && call->logged_kind != EDACS_ANALOG_SQL_NONE) {
        edacs_log_no_squelch(opts, call->no_sql_watchdog_s);
    }
    call->logged_kind = call->sql_kind;
    call->sql = dsd_squelch_level_in_force(opts);
}

/* A triplet partly or wholly another channel's: nothing of it is heard, recorded or decoded -- its release register
   could hold the old channel's dotting -- and neither its power nor its squelch flags move the squelch count. Only the
   no-squelch watchdog runs, and a run of such triplets as long as its window leaves the call. Returns the squelch
   count. */
static int
edacs_analog_discard_triplet(edacs_analog_ctx* call, int count) {
    if (!call->discarding) {
        call->discarding = 1;
        call->discard_since = dsd_decode_time();
    }
    if (edacs_should_release_voice(0ULL, call->sql_kind == EDACS_ANALOG_SQL_NONE, call->start, call->no_sql_watchdog_s)
        || difftime(dsd_decode_time(), call->discard_since) >= call->no_sql_watchdog_s) {
        return 0;
    }
    return count;
}

/* The squelch count after a played triplet: the dynamic squelch's closed run against its hold at the chain's rate
   (@p gate_heard says whether the gate heard any of it), else the level squelch's power test. */
static int
edacs_analog_squelch_count(edacs_analog_ctx* call, const uint8_t* sql_flags, int rate_hz, double pwr, int count,
                           int* gate_heard) {
    *gate_heard = 0;
    if (call->sql_kind != EDACS_ANALOG_SQL_GATE) {
        call->gate_closed_run = 0U;
        return edacs_update_squelch_count(pwr, call->sql, count);
    }
    call->gate_closed_run =
        edacs_gate_closed_run(call->gate_closed_run, sql_flags, (size_t)EDACS_ANALOG_TRIPLET_SAMPLES);
    *gate_heard = call->gate_closed_run < (size_t)EDACS_ANALOG_TRIPLET_SAMPLES;
    return edacs_gate_count(call->gate_closed_run, edacs_gate_hold_samples(rate_hz));
}

/* A triplet a gap in the RTL stream cut (issue #518 D5): what it holds from either side of the gap is not one signal,
   so it stands as silence: no sound, every sample closed to the dynamic squelch and no RF power for the level squelch,
   so it counts toward the call's end as a silent triplet would. The converter drops what it held from before the gap,
   and the analog chain starts over at the next triplet (edacs_analog_call()). */
static void
edacs_analog_gap_triplet(edacs_analog_ctx* call, short* analog1, short* analog2, short* analog3, uint8_t* sql_flags,
                         double* pwr) {
    DSD_MEMSET(analog1, 0, (size_t)EDACS_ANALOG_BLOCK_SAMPLES * sizeof(short));
    DSD_MEMSET(analog2, 0, (size_t)EDACS_ANALOG_BLOCK_SAMPLES * sizeof(short));
    DSD_MEMSET(analog3, 0, (size_t)EDACS_ANALOG_BLOCK_SAMPLES * sizeof(short));
    DSD_MEMSET(call->voice, 0, sizeof(call->voice));
    DSD_MEMSET(sql_flags, DSD_SQUELCH_FLAG_CLOSED, (size_t)EDACS_ANALOG_TRIPLET_SAMPLES);
    *pwr = 0.0;
    edacs_analog_clear_converters(call);
}

/* A triplet of the call: decoded for the release marker, played, recorded and counted. Returns the squelch count. */
static int
edacs_analog_play_triplet(dsd_opts* opts, dsd_state* state, edacs_analog_ctx* call, short* analog1, short* analog2,
                          short* analog3, const uint8_t* sql_flags, double pwr, int count) {
    call->discarding = 0;
    unsigned long long int sr = edacs_build_symbol_register(opts, state, analog1);
    const int rate_hz = dsd_rate_converter_output_hz(&call->conv);

    edacs_reset_digitize_overflow(state);
    const int level_open = call->sql_kind == EDACS_ANALOG_SQL_LEVEL ? pwr > call->sql : 1;
    const int heard = edacs_process_analog_triplet(opts, state, call->voice, call->voice_source,
                                                   call->sql_kind == EDACS_ANALOG_SQL_GATE ? sql_flags : NULL,
                                                   level_open, call->first_of_call, rate_hz);
    call->first_of_call = 0;
    /* The blocks played and recorded from here on are the voice; the release register above read the samples. */
    edacs_voice_to_blocks(call->voice, analog1, analog2, analog3);
    edacs_emit_analog_audio(opts, state, analog1, analog2, analog3,
                            call->sql_kind == EDACS_ANALOG_SQL_LEVEL ? level_open : heard);
    (void)dsd_call_state_update_media(state, 0U, 1, 0.0);

    opts->rtl_pwr = pwr;
    int gate_heard = 0;
    count = edacs_analog_squelch_count(call, sql_flags, rate_hz, pwr, count, &gate_heard);
    edacs_print_analog_status(opts, state, call->afs, call->lcn, pwr, call->sql, call->sql_kind, gate_heard);
    edacs_write_analog_wav(opts, state, analog1, analog2, analog3);

    if (edacs_should_release_voice(sr, call->sql_kind == EDACS_ANALOG_SQL_NONE, call->start, call->no_sql_watchdog_s)) {
        count = 0;
    }

    DSD_FPRINTF(stderr, "%s", KNRM);
    edacs_print_sql_hit_counter(count);

    if (count > 0) {
        DSD_FPRINTF(stderr, "\n");
    }
    return count;
}

/* Where an analog call's voice comes from (issue #518): on an RTL input the stream's voice lane, at the RTL monitor's
   calibration. A stream that cannot carry the lane (its buffer was not allocated on a device short of memory, or no
   reader of it is installed) would give silence, so the call plays the FSK output it read before the lane, as FSK
   audio, and the log says so once. On audio input, the samples. */
static dsd_analog_audio_source
edacs_analog_voice_source(const dsd_opts* opts) {
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return DSD_ANALOG_AUDIO_SOURCE_PCM16;
    }
#ifdef USE_RADIO
    if (dsd_rtl_stream_io_hook_voice_lane_available()) {
        return DSD_ANALOG_AUDIO_SOURCE_RTL_MONITOR;
    }
    static int s_fsk_voice_logged = 0;
    if (!s_fsk_voice_logged) {
        s_fsk_voice_logged = 1;
        LOG_WARN("EDACS: the RTL stream has no separate voice audio (low memory?); analog calls play the FSK audio "
                 "instead, without de-emphasis.\n");
    }
#endif
    return DSD_ANALOG_AUDIO_SOURCE_RTL_FSK;
}

/* A triplet of the call with its voice (edacs_collect_analog_triplet_lanes()): from the stream's voice lane, or, where
   the call plays the FSK output (edacs_analog_voice_source()), the samples themselves. */
static int
edacs_analog_collect(dsd_opts* opts, dsd_state* state, edacs_analog_ctx* call, short* const analog[3],
                     uint8_t* sql_flags, double* pwr) {
    const int fsk_voice = call->voice_source == DSD_ANALOG_AUDIO_SOURCE_RTL_FSK;
    if (!edacs_collect_analog_triplet_level(opts, state, &call->level, &call->conv, &call->voice_conv, analog,
                                            fsk_voice ? NULL : call->voice, sql_flags, pwr)) {
        return 0;
    }
    if (fsk_voice) {
        edacs_samples_as_voice(analog, call->voice);
    }
    return 1;
}

/* The input level on the voice channel: the call loop reads its input itself and never runs getSymbol(), whose symbol
   path publishes it (every 64 symbols on a radio input, every monitor block on an audio input), so it publishes it here
   once per triplet it plays (2880 samples, 60 ms of the call at 48 kHz), before the triplet plays. A radio input
   publishes the stream's own measurement, which the stream takes once per block it delivers. An audio input publishes
   the level of the input samples the triplet read, every one of them, at the input's own rate and before any rate
   conversion (edacs_triplet_level), as the symbol path measures its block, and warns about LOW, HOT and CLIP alike; a
   triplet in which an audio read failed holds samples nobody captured and publishes nothing. On an audio input dsd_input_level_publish() also sets opts->rtl_pwr from that measurement, but the call's
   level squelch reads its own triplet power, and the triplet sets opts->rtl_pwr to it before anything reads it
   (edacs_analog_play_triplet()), so the squelch is unchanged. A triplet a stream gap cut, or one that holds silence
   for a missing stream or a quiet network sender (edacs_no_stream_seen), describes no signal: it publishes nothing,
   as a moved or discarded one does not reach here. */
static void
edacs_analog_publish_input_level(dsd_opts* opts, dsd_state* state, const edacs_analog_ctx* call, int gap) {
    if (gap || state->edacs_no_stream_seen) {
        return;
    }
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        dsd_input_level_publish_radio(opts, state);
        return;
    }
    dsd_input_level_snapshot snapshot;
    if (!call->level.read_failed
        && dsd_input_level_metrics_from_pcm16_moments(&call->level.moments, DSD_INPUT_LEVEL_SOURCE_PCM, &snapshot)
               == 0) {
        dsd_input_level_publish(opts, state, &snapshot, DSD_INPUT_LEVEL_NOTIFY_ALL);
    }
}

//listening to and playing back analog audio
static void
edacs_analog_call(dsd_opts* opts, dsd_state* state, int afs, unsigned char lcn, uint64_t tune_request) {
    const time_t now = dsd_decode_time();
    const double nowm = dsd_decode_now_mono_s();
    int count = 5;
    short analog1[960];
    short analog2[960];
    short analog3[960];
    short* const analog[3] = {analog1, analog2, analog3};
    uint8_t sql_flags[EDACS_ANALOG_TRIPLET_SAMPLES];

    state->last_cc_sync_time = now;
    state->last_vc_sync_time = now;
    state->last_cc_sync_time_m = nowm;
    state->last_vc_sync_time_m = nowm;

    DSD_MEMSET(analog1, 0, sizeof(analog1));
    DSD_MEMSET(analog2, 0, sizeof(analog2));
    DSD_MEMSET(analog3, 0, sizeof(analog3));
    DSD_MEMSET(sql_flags, 0, sizeof(sql_flags));

    edacs_analog_ctx call;
    DSD_MEMSET(&call, 0, sizeof(call));
    call.afs = afs;
    call.lcn = lcn;
    call.tune_request = tune_request;
    call.logged_kind = -1;
    call.sql = dsd_squelch_level_in_force(opts);
    call.no_sql_watchdog_s = edacs_no_sql_watchdog_window(opts->trunk_hangtime);
    call.start = now;
    call.first_of_call = 1;
    call.voice_source = edacs_analog_voice_source(opts);
    dsd_rate_converter_init(&call.conv);
    dsd_rate_converter_init(&call.voice_conv);
    edacs_no_stream_reset(state);
    double pwr = call.sql + 1e-3; // small offset for initial loop phase

    DSD_FPRINTF(stderr, "\n");

    while (!dsd_exitflag_load() && count > 0) {
        /* The reception first, then the rate: a retune that lands while the rate is read or the triplet collected
           moves the reception, and the triplet is discarded, whatever ratio the converter ran. */
        const edacs_analog_reception before = edacs_analog_reception_now(opts);
        if (!edacs_analog_track_rate(opts, &call)) {
            break;
        }
        if (call.have_reception && !edacs_analog_reception_equal(&before, &call.last_reception)) {
            edacs_analog_clear_converters(&call);
        }
        /* The audio chain notes the reception the triplet begins in, so a retune landing while it is collected drops
           all three blocks rather than play the old channel's samples (dsd_analog_audio_process_f()). */
        dsd_analog_audio_block_begin(opts, state, DSD_ANALOG_AUDIO_CHAIN_EDACS);
        const uint64_t gap_seq = state->rtl_stream_gap_seq;
        if (!edacs_analog_collect(opts, state, &call, analog, sql_flags, &pwr)) {
            break;
        }
        const int gap = state->rtl_stream_gap_seq != gap_seq;
        if (gap) {
            edacs_analog_gap_triplet(&call, analog1, analog2, analog3, sql_flags, &pwr);
        }
        /* The tune gate before the reception: a tune that completes after the gate moves the generation, so the
           triplet it was collected under still reads as moved. */
        const int tune = edacs_analog_tune_gate(state, call.tune_request, &call.tune_landed);
        if (tune == EDACS_TUNE_LEAVE) {
            /* The radio reads the previous channel again: the session goes back to the control channel. */
            edacs_grant_tune_failed(opts, state, call.tune_request);
            break;
        }
        const int moved = edacs_analog_note_reception(opts, &call, &before);
        edacs_analog_note_squelch(opts, state, &call);
        if (moved || tune == EDACS_TUNE_WAIT) {
            count = edacs_analog_discard_triplet(&call, count);
        } else {
            edacs_analog_publish_input_level(opts, state, &call, gap);
            count = edacs_analog_play_triplet(opts, state, &call, analog1, analog2, analog3, sql_flags, pwr, count);
        }
        if (gap) {
            call.first_of_call = 1;
        }
    }
    dsd_rate_converter_free(&call.conv);
    dsd_rate_converter_free(&call.voice_conv);
    edacs_analog_leave_input_staging(opts);
}

/* An analog call, which the readout marks while it plays (dsd_state::squelch_edacs_call, issue #625). */
static void
edacs_analog(dsd_opts* opts, dsd_state* state, int afs, unsigned char lcn, uint64_t tune_request) {
    state->squelch_edacs_call = 1U;
    edacs_analog_call(opts, state, afs, lcn, tune_request);
    state->squelch_edacs_call = 0U;
}

static void
edacs_print_optional_payload_if_needed(const dsd_opts* opts, unsigned long long int msg_1,
                                       unsigned long long int msg_2) {
    if (opts->payload == 1) {
        return;
    }
    DSD_FPRINTF(stderr, " ::");
    DSD_FPRINTF(stderr, " MSG_1 [%07llX]", msg_1);
    DSD_FPRINTF(stderr, " MSG_2 [%07llX]", msg_2);
}

static void
edacs_print_unknown_command(const dsd_opts* opts, unsigned long long int msg_1, unsigned long long int msg_2) {
    DSD_FPRINTF(stderr, "%s", KWHT);
    DSD_FPRINTF(stderr, " Unknown Command");
    DSD_FPRINTF(stderr, "%s", KNRM);
    edacs_print_optional_payload_if_needed(opts, msg_1, msg_2);
}

/* The frequency a radio input is on, read without I/O: a replay's centre, else the one the controller last applied, which a
   retune the options never saw (the UDP retune control) moves too, else the one asked for. 0 off a radio input. The
   controller can move it at any time, so one message reads it once. */
static uint32_t
edacs_radio_frequency(const dsd_opts* opts) {
    const uint32_t tuned_hz = dsd_opts_tuned_freq_hz(opts);
    uint32_t applied_hz = 0U;
    if (tuned_hz != 0U && opts->iq_replay_center_freq == 0U
        && dsd_rtl_stream_metrics_hook_applied_center_freq(&applied_hz) == 0 && applied_hz != 0U) {
        return applied_hz;
    }
    return tuned_hz;
}

/* The frequency the receiver is on: the radio input's (@p radio_hz, edacs_radio_frequency()), else the rigctl peer's, which
   is a query on the decoder thread; 0 with neither, or for one no trunking channel can have. */
static long int
edacs_heard_frequency(const dsd_opts* opts, uint32_t radio_hz) {
    const int64_t heard = radio_hz != 0U          ? (int64_t)radio_hz
                          : opts->use_rigctl == 1 ? (int64_t)dsd_rigctl_query_hook_get_current_freq_hz(opts)
                                                  : 0;
    return heard > 0 && heard <= DSD_TRUNK_FREQ_MAX_HZ ? (long int)heard : 0L;
}

/* Take the channels learned over the air out of the list, as the next site's LCNs number other channels: only the rows
   that still hold what was learned, as another writer's are not this decoder's to drop. */
static void
edacs_retire_learned(dsd_state* state, edacs_reception* held) {
    for (int row = 0; row < 25; row++) {
        if (held->learned_hz[row] != 0 && state->trunk_lcn_freq[row] == held->learned_hz[row]) {
            (void)dsd_state_trunk_lcn_freq_write(state, row, 0L);
        }
        held->learned_hz[row] = 0;
    }
}

/* The state lets its extensions go, and can run again: with no reception left to end them, the learned channels go now. */
static void
edacs_reception_free(void* reception) {
    edacs_reception* held = (edacs_reception*)reception;
    if (held->list_rev == held->state->lcn_list_rev) {
        edacs_retire_learned(held->state, held);
    }
    free(held);
}

/* The reception held, begun at the first valid message. NULL when it cannot be kept. */
static edacs_reception*
edacs_reception_begin(dsd_state* state) {
    edacs_reception* held = edacs_reception_held(state);
    if (held != NULL) {
        return held;
    }
    edacs_reception* begun = (edacs_reception*)calloc(1, sizeof(*begun));
    if (begun == NULL) {
        return NULL;
    }
    begun->state = state;
    begun->move_seq = state->rx_move_seq;
    begun->ea_mode = state->ea_mode;
    begun->list_rev = state->lcn_list_rev;
    if (dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_EDACS_RECEPTION, begun, edacs_reception_free) != 0) {
        free(begun);
        return NULL;
    }
    return begun;
}

/* The receiver left the site of @p held: the channels learned over the air there go, but a trunk-scan target's map is its
   own. The return kept stands until this decoder knows a better one. */
static void
edacs_end_reception(const dsd_opts* opts, dsd_state* state, edacs_reception* held) {
    held->move_seq = state->rx_move_seq;
    held->ea_mode = state->ea_mode;
    held->system = held->area = held->site = 0U;
    held->cc_lcn = 0;
    held->cc_radio_hz = 0U;
    held->cc_read_lcn = 0;
    held->return_state = held->return_hz != 0 ? EDACS_RETURN_LEFT : EDACS_RETURN_SERVES;
    if (dsd_trunk_scan_owns_tuner(opts, state)) {
        return;
    }
    edacs_retire_learned(state, held);
}

/* Follow the reception, before a message is acted on: it ends when the receiver moved, which the trunking's own tunes do
   not count as (dsd_state::rx_move_seq), or the addressing mode changed. A user's Return to CC ends it where the return
   kept is not of the control channel it names, but of a site left. A list that replaced the one learned into holds nothing
   of this decoder's. */
static void
edacs_follow_reception(const dsd_opts* opts, dsd_state* state) {
    edacs_reception* held = edacs_reception_begin(state);
    if (held == NULL) {
        return;
    }
    if (held->list_rev != state->lcn_list_rev && !dsd_trunk_scan_owns_tuner(opts, state)) {
        held->list_rev = state->lcn_list_rev;
        DSD_MEMSET(held->learned_hz, 0, sizeof(held->learned_hz));
    }
    const int returned = state->rx_returned != 0U; /* and nothing moved the receiver since */
    state->rx_returned = 0U;
    if (held->move_seq != state->rx_move_seq || held->ea_mode != state->ea_mode
        || (returned && held->return_state == EDACS_RETURN_LEFT)) {
        edacs_end_reception(opts, state, held);
    }
    if (returned) {
        held->return_state = EDACS_RETURN_SERVES; /* the user chose it, until the site names another */
    }
}

/* A site named its @p system, @p area and @p site, each the number + 1, 0 for one the message does not carry: another than
   the reception's ends it. */
static void
edacs_reception_name(const dsd_opts* opts, dsd_state* state, uint32_t system, uint32_t area, uint32_t site) {
    edacs_reception* held = edacs_reception_held(state);
    if (held == NULL) {
        return;
    }
    if ((system != 0U && held->system != 0U && system != held->system)
        || (area != 0U && held->area != 0U && area != held->area)
        || (site != 0U && held->site != 0U && site != held->site)) {
        edacs_end_reception(opts, state, held);
    }
    held->system = system != 0U ? system : held->system;
    held->area = area != 0U ? area : held->area;
    held->site = site != 0U ? site : held->site;
}

/* The frequency of a control channel an imported list holds at 0: the list is positional, its 0 a row skipped or parked on
   purpose, which the site never fills, but the channel is still the one heard. Read once per reception, until the control
   channel is another, when only a rigctl query can tell: the same LCN's next messages do no I/O on this thread. 0 to keep
   the one in force. */
static long int
edacs_unlisted_cc_frequency(const dsd_opts* opts, const dsd_state* state, edacs_reception* held, int lcn,
                            uint32_t radio_hz) {
    if (radio_hz == 0U && held->cc_read_lcn == lcn && held->return_state == EDACS_RETURN_SERVES && held->return_hz != 0
        && state->trunk_cc_freq == held->return_hz) {
        return 0L;
    }
    const long int heard = edacs_heard_frequency(opts, radio_hz);
    held->cc_read_lcn = heard != 0 ? lcn : 0;
    return heard;
}

/* The frequency of the control channel @p lcn with no list imported: its row's, which is learned from the frequency heard.
   A row that holds one is kept, unless it was learned here and the radio input says it is on another; one that cannot be
   read is tried again at the next message. */
static long int
edacs_learned_cc_frequency(const dsd_opts* opts, dsd_state* state, edacs_reception* held, int lcn, uint32_t radio_hz) {
    const long int row_hz = state->trunk_lcn_freq[lcn - 1];
    if (row_hz != 0 && (held->learned_hz[lcn - 1] != row_hz || radio_hz == 0U || (long int)radio_hz == row_hz)) {
        return row_hz;
    }
    const long int heard = edacs_heard_frequency(opts, radio_hz);
    (void)dsd_state_trunk_lcn_freq_write(state, lcn - 1, heard);
    if (!dsd_trunk_scan_owns_tuner(opts, state)) {
        held->learned_hz[lcn - 1] = heard;
    }
    return heard;
}

/* The site of @p held named @p lcn as its control channel, heard with a radio input on @p radio_hz (0 off one). */
static void
edacs_reception_name_cc(edacs_reception* held, int lcn, uint32_t radio_hz) {
    if (held->cc_read_lcn != lcn) {
        held->cc_read_lcn = 0;
    }
    if (held->cc_lcn != lcn || held->cc_radio_hz != radio_hz) {
        /* The control channel is another, trunking or not. */
        if (held->return_hz != 0 && held->return_state == EDACS_RETURN_SERVES) {
            held->return_state = EDACS_RETURN_ROTATED;
        }
    }
    held->cc_lcn = lcn;
    held->cc_radio_hz = radio_hz;
}

/* A site named @p lcn as its control channel, heard with a radio input on @p radio_hz: learn its frequency and, trunking,
   keep it for the returns to it. */
static void
edacs_learn_control_channel(const dsd_opts* opts, dsd_state* state, int lcn, uint32_t radio_hz) {
    if (lcn <= 0 || lcn > 25) {
        return;
    }
    const int trunking = opts->trunk_enable == 1;
    long int cc = state->trunk_lcn_freq[lcn - 1];
    edacs_reception* held = edacs_reception_held(state);
    if (held == NULL) {
        /* No reception to end what would be learned: the return alone. */
        cc = cc == 0 && trunking ? edacs_heard_frequency(opts, radio_hz) : cc;
        if (trunking && cc != 0) {
            edacs_keep_return(state, cc);
        }
        return;
    }
    edacs_reception_name_cc(held, lcn, radio_hz);
    if (!dsd_state_trunk_lcn_user_list_present(opts, state)) {
        cc = edacs_learned_cc_frequency(opts, state, held, lcn, radio_hz);
    } else if (cc == 0 && trunking) {
        cc = edacs_unlisted_cc_frequency(opts, state, held, lcn, radio_hz);
    }
    if (trunking && cc != 0) {
        edacs_keep_return(state, cc);
    }
}

static void
edacs_print_dynamic_regroup_plan(int bank, int resident, int active) {
    DSD_FPRINTF(stderr, " :: Plan Bank [%1d] Resident [", bank);

    int plan = bank * 8;
    int first = 1;
    while (resident != 0) {
        if ((resident & 0x1) == 1) {
            if (first == 1) {
                first = 0;
                DSD_FPRINTF(stderr, "%d", plan);
            } else {
                DSD_FPRINTF(stderr, ", %d", plan);
            }
        }
        resident >>= 1;
        plan++;
    }

    DSD_FPRINTF(stderr, "] Active [");

    plan = bank * 8;
    first = 1;
    while (active != 0) {
        if ((active & 0x1) == 1) {
            if (first == 1) {
                first = 0;
                DSD_FPRINTF(stderr, "%d", plan);
            } else {
                DSD_FPRINTF(stderr, ", %d", plan);
            }
        }
        active >>= 1;
        plan++;
    }

    DSD_FPRINTF(stderr, "]");
}

static void
edacs_print_unit_enable_disable_qualifier(int qualifier) {
    if (qualifier == 0x0) {
        DSD_FPRINTF(stderr, " [Temporary Disable]");
    } else if (qualifier == 0x1) {
        DSD_FPRINTF(stderr, " [Corrupt Personality]");
    } else if (qualifier == 0x2) {
        DSD_FPRINTF(stderr, " [Revoke Logical ID]");
    } else {
        DSD_FPRINTF(stderr, " [Re-enable Unit]");
    }
}

static void
edacs_print_adjacent_site_definition(int site_id, int site_index) {
    if (site_id == 0 && site_index == 0) {
        DSD_FPRINTF(stderr, " [Adjacency Table Reset]");
    } else if (site_id != 0 && site_index == 0) {
        DSD_FPRINTF(stderr, " [Priority System Definition]");
    } else if (site_id == 0 && site_index != 0) {
        DSD_FPRINTF(stderr, " [Adjacencies Table Length Definition]");
    } else {
        DSD_FPRINTF(stderr, " [Adjacent System Definition]");
    }
}

static void
edacs_handle_extended_mt2_initiate_test_call(dsd_state* state, unsigned long long int msg_1) {
    int cc_lcn = (msg_1 & 0x3E000) >> 13;
    int wc_lcn = (msg_1 & 0xF80) >> 7;

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Initiate Test Call :: CC LCN [%02d] WC LCN [%02d]", cc_lcn, wc_lcn);
    DSD_FPRINTF(stderr, "%s", KNRM);

    edacs_publish_data_activity(state, wc_lcn, 0U, 0U, "EDACS test-call assignment");
}

static void
edacs_handle_extended_mt2_adjacent_site(unsigned long long int msg_1) {
    int adj_lcn = (msg_1 & 0x1F000) >> 12;
    int adj_idx = (msg_1 & 0xF00) >> 8;
    int adj_site = (msg_1 & 0xFF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Adjacent Site");
    if (adj_site > 0) {
        DSD_FPRINTF(stderr, " :: Site ID [%02X][%03d] Index [%d] on CC LCN [%02d]%s", adj_site, adj_site, adj_idx,
                    adj_lcn, edacs_lcn_status_string(0));
    } else {
        DSD_FPRINTF(stderr, " :: Total Indexed [%d]", adj_idx);
    }

    edacs_print_adjacent_site_definition(adj_site, adj_idx);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_extended_mt2_status_message(unsigned long long int msg_1, unsigned long long int msg_2) {
    int status = msg_1 & 0xFF;
    int source = msg_2 & 0xFFFFF;

    DSD_FPRINTF(stderr, "%s", KBLU);
    if (status == 248) {
        DSD_FPRINTF(stderr, " Status Request :: Target [%08d]", source);
    } else {
        DSD_FPRINTF(stderr, " Message Acknowledgement :: Status [%03d] Source [%08d]", status, source);
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_extended_mt2_unit_enable_disable(unsigned long long int msg_2) {
    int qualifier = (msg_2 & 0xC000000) >> 26;
    int target = (msg_2 & 0xFFFFF);

    DSD_FPRINTF(stderr, "%s", KBLU);
    DSD_FPRINTF(stderr, " Unit Enable/Disable ::");
    edacs_print_unit_enable_disable_qualifier(qualifier);
    DSD_FPRINTF(stderr, " Target [%08d]", target);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_extended_mt2_system_info(const dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                                      unsigned long long int msg_2) {
    int system = msg_1 & 0xFFFF;
    int lcn = msg_2 & 0x1F;

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " System Information");
    if (lcn != 0) {
        /* Every caller holds a frame both of whose messages re-derived their BCH (edacs_process_valid_frame()): the
           received identity takes the system and the control channel's LCN, and this carrier as that control
           channel, before anything here retunes. */
        if (system != 0) {
            dsd_rxid_note_edacs_system(state, (uint16_t)system);
        }
        dsd_rxid_note_edacs_cc_lcn(state, (uint16_t)lcn);
        const uint32_t radio_hz = edacs_radio_frequency(opts);
        dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_EDACS, radio_hz);
        state->edacs_cc_lcn = lcn;
        edacs_update_lcn_count(state, lcn);
        DSD_FPRINTF(stderr, " :: System ID [%04X] CC LCN [%02d]%s", system, state->edacs_cc_lcn,
                    edacs_lcn_status_string(lcn));

        if (system != 0) {
            state->edacs_sys_id = system;
        }

        edacs_reception_name(opts, state, system != 0 ? (uint32_t)system + 1U : 0U, 0U, 0U);
        edacs_learn_control_channel(opts, state, state->edacs_cc_lcn, radio_hz);
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_extended_mt2_site_id(const dsd_opts* opts, dsd_state* state, unsigned long long int msg_1) {
    unsigned long long int site_id = ((msg_1 & 0x7000) >> 7) | (msg_1 & 0x1F);
    int area = (msg_1 & 0xFE0) >> 5;

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Extended Addressing :: Site ID [%02llX][%03lld] Area [%02X][%03d]", site_id, site_id, area,
                area);
    DSD_FPRINTF(stderr, "%s", KNRM);
    state->edacs_site_id = site_id;
    state->edacs_area_code = area;
    dsd_rxid_note_edacs_site(state, (uint16_t)site_id);
    dsd_rxid_note_edacs_area(state, (uint16_t)area);
    edacs_reception_name(opts, state, 0U, (uint32_t)area + 1U, (uint32_t)site_id + 1U);
}

static void
edacs_handle_extended_mt2_regroup_plan_bitmap(const dsd_opts* opts, unsigned long long int msg_1,
                                              unsigned long long int msg_2) {
    int bank_1 = (msg_1 & 0x10000) >> 16;
    int resident_1 = (msg_1 & 0xFF00) >> 8;
    int active_1 = (msg_1 & 0xFF);
    int bank_2 = (msg_2 & 0x10000) >> 16;
    int resident_2 = (msg_2 & 0xFF00) >> 8;
    int active_2 = (msg_2 & 0xFF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " System Dynamic Regroup Plan Bitmap");

    if (opts->payload == 1) {
        edacs_print_dynamic_regroup_plan(bank_1, resident_1, active_1);
        edacs_print_dynamic_regroup_plan(bank_2, resident_2, active_2);
    }

    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_extended_mt2_dynamic_regroup(unsigned long long int msg_1, unsigned long long int msg_2) {
    int tga = (msg_1 & 0x70000) >> 16;
    int unk1 = (msg_1 & 0xFF00) >> 8;
    int sgid = (msg_1 & 0xFF);
    int ssn = (msg_2 & 0xF800000) >> 23;
    int unk2 = (msg_2 & 0x700000) >> 20;
    int target = (msg_2 & 0xFFFFF);
    int unk3 = (msg_1 & 0x7FF00) >> 8;
    int unk4 = (msg_2 & 0x7FF00) >> 8;

    DSD_FPRINTF(stderr, "%s", KWHT);
    DSD_FPRINTF(stderr, " System Dynamic Regroup :: SP-WGID: %03d; Target: %07d;", sgid, target);

    if (sgid != target) {
        DSD_FPRINTF(stderr, " Patch");
        if (tga & 1) {
            DSD_FPRINTF(stderr, " Active;");
        } else {
            DSD_FPRINTF(stderr, " Delete;");
        }

        DSD_FPRINTF(stderr, " OPT: %01X;", tga);
        if (unk1) {
            DSD_FPRINTF(stderr, " UNK1: %01X;", unk1);
        }
        if (unk2) {
            DSD_FPRINTF(stderr, " UNK2: %02X;", unk2);
        }
        DSD_FPRINTF(stderr, " SSN: %02X;", ssn);
    } else {
        DSD_FPRINTF(stderr, " Patch Delete;");
        if (unk3) {
            DSD_FPRINTF(stderr, " UNK3: %01X;", unk3);
        }
        if (unk4) {
            DSD_FPRINTF(stderr, " UNK4: %02X;", unk4);
        }
    }

    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_extended_mt2_serial_number_request(void) {
    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Serial Number Request");
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static int
edacs_handle_extended_mt2(const dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                          unsigned long long int msg_2, unsigned char mt2) {
    switch (mt2) {
        case 0x0: edacs_handle_extended_mt2_initiate_test_call(state, msg_1); return 1;
        case 0x1: edacs_handle_extended_mt2_adjacent_site(msg_1); return 1;
        case 0x4: edacs_handle_extended_mt2_status_message(msg_1, msg_2); return 1;
        case 0x7: edacs_handle_extended_mt2_unit_enable_disable(msg_2); return 1;
        case 0x8: edacs_handle_extended_mt2_system_info(opts, state, msg_1, msg_2); return 1;
        case 0xA: edacs_handle_extended_mt2_site_id(opts, state, msg_1); return 1;
        case 0xB: edacs_handle_extended_mt2_regroup_plan_bitmap(opts, msg_1, msg_2); return 1;
        case 0xC: edacs_handle_extended_mt2_dynamic_regroup(msg_1, msg_2); return 1;
        case 0xD: edacs_handle_extended_mt2_serial_number_request(); return 1;
        default: return 0;
    }
}

static void
edacs_handle_extended_mt1_tdma_group_call(unsigned long long int msg_1, unsigned long long int msg_2) {
    unsigned char lcn = (msg_1 & 0x3E0000) >> 17;
    int group = (msg_1 & 0xFFFF);
    int source = (msg_2 & 0xFFFFF);

    DSD_FPRINTF(stderr, "%s", KGRN);
    DSD_FPRINTF(stderr, " TDMA Group Call :: Group [%05d] Source [%08d] LCN [%02d]%s", group, source, lcn,
                edacs_lcn_status_string(lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_extended_mt1_data_group_call(unsigned long long int msg_1, unsigned long long int msg_2) {
    unsigned char lcn = (msg_1 & 0x3E0000) >> 17;
    int group = (msg_1 & 0xFFFF);
    int source = (msg_2 & 0xFFFFF);

    DSD_FPRINTF(stderr, "%s", KBLU);
    DSD_FPRINTF(stderr, " Data Group Call :: Group [%05d] Source [%08d] LCN [%02d]%s", group, source, lcn,
                edacs_lcn_status_string(lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_extended_mt1_voice_group_call(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                                           unsigned long long int msg_2, unsigned char mt1) {
    int lcn = (msg_1 & 0x3E0000) >> 17;
    edacs_update_lcn_count(state, lcn);

    int is_digital = (mt1 == 0x3) ? 1 : 0;
    int is_update = (msg_1 & 0x10000) >> 16;
    int group = (msg_1 & 0xFFFF);
    int is_tx_trunking = (msg_2 & 0x200000) >> 21;
    int is_emergency = (msg_2 & 0x100000) >> 20;
    int source = (msg_2 & 0xFFFFF);

    uint16_t call_flags = EDACS_IS_VOICE | EDACS_IS_GROUP;
    if (is_digital == 1) {
        call_flags |= EDACS_IS_DIGITAL;
    }
    if (is_emergency == 1) {
        call_flags |= EDACS_IS_EMERGENCY;
    }

    DSD_FPRINTF(stderr, "%s", KGRN);
    if (is_digital == 0) {
        DSD_FPRINTF(stderr, " Analog Group Call");
    } else {
        DSD_FPRINTF(stderr, " Digital Group Call");
    }
    if (is_update == 0) {
        DSD_FPRINTF(stderr, " Assignment");
    } else {
        DSD_FPRINTF(stderr, " Update");
    }
    DSD_FPRINTF(stderr, " :: Group [%05d] Source [%08d] LCN [%02d]%s", group, source, lcn,
                edacs_lcn_status_string(lcn));
    if (is_tx_trunking == 0) {
        DSD_FPRINTF(stderr, " [Message Trunking]");
    }
    if (is_emergency == 1) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, " [EMERGENCY]");
    }
    DSD_FPRINTF(stderr, "%s", KNRM);

    dsd_tg_policy_decision decision;
    int policy_ok;

    edacs_print_group_label(state, (uint32_t)group);
    policy_ok =
        (dsd_tg_policy_evaluate_group_call(opts, state, (uint32_t)group, edacs_call_source(source), 0, 0, &decision)
             == 0
         && decision.tune_allowed);

    edacs_try_tune_voice_call(opts, state, lcn, is_digital, group, source, call_flags,
                              opts->trunk_tune_group_calls == 1 && policy_ok);
}

static void
edacs_handle_extended_mt1_icall_update(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                                       unsigned long long int msg_2) {
    int lcn = (msg_2 & 0x1F00000) >> 20;
    edacs_update_lcn_count(state, lcn);

    int is_digital = (msg_1 & 0x200000) >> 21;
    int is_update = (msg_1 & 0x100000) >> 20;
    int target = (msg_1 & 0xFFFFF);
    int source = (msg_2 & 0xFFFFF);

    if (target == 0 && source == 0) {
        DSD_FPRINTF(stderr, "%s", KMAG);
        DSD_FPRINTF(stderr, " Test Call");
        if (is_update == 0) {
            DSD_FPRINTF(stderr, " Assignment");
        } else {
            DSD_FPRINTF(stderr, " Update");
        }
        DSD_FPRINTF(stderr, " :: LCN [%02d]%s", lcn, edacs_lcn_status_string(lcn));
        DSD_FPRINTF(stderr, "%s", KNRM);
        edacs_publish_test_call(state, lcn, is_update);
        return;
    }

    uint16_t call_flags = EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL;
    if (is_digital == 1) {
        call_flags |= EDACS_IS_DIGITAL;
    }

    DSD_FPRINTF(stderr, "%s", KCYN);
    if (is_digital == 0) {
        DSD_FPRINTF(stderr, " Analog I-Call");
    } else {
        DSD_FPRINTF(stderr, " Digital I-Call");
    }
    if (is_update == 0) {
        DSD_FPRINTF(stderr, " Assignment");
    } else {
        DSD_FPRINTF(stderr, " Update");
    }

    DSD_FPRINTF(stderr, " :: Target [%08d] Source [%08d] LCN [%02d]%s", target, source, lcn,
                edacs_lcn_status_string(lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);

    dsd_tg_policy_decision decision;
    int policy_ok =
        (dsd_tg_policy_evaluate_private_call(opts, state, edacs_call_source(source), (uint32_t)target, 0, 0, &decision)
             == 0
         && decision.tune_allowed);

    edacs_try_tune_voice_call(opts, state, lcn, is_digital, target, source, call_flags,
                              opts->trunk_tune_private_calls == 1 && policy_ok);
}

static void
edacs_handle_extended_mt1_channel_assignment(dsd_state* state, unsigned long long int msg_2) {
    int lcn = (msg_2 & 0x1F00000) >> 20;
    int source = (msg_2 & 0xFFFFF);

    DSD_FPRINTF(stderr, "%s", KBLU);
    DSD_FPRINTF(stderr, " Channel Assignment (Unknown Data) :: Source [%08d] LCN [%02d]%s", source, lcn,
                edacs_lcn_status_string(lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);
    edacs_update_lcn_count(state, lcn);

    edacs_publish_data_activity(state, lcn, 0U, source, "EDACS unknown channel assignment");
}

/* Whether an all-call from @p source is admitted. An all-call names no talkgroup, so the allow list admits it; that
   reprieve (dsd_tg_policy_lift_allow_list(), which the media gates apply too) lifts a refusal for the allow list alone: an explicit row for 0 with a blocking mode, a radio the radio list
   blocks, and a Hold (which no all-call matches: it has no talkgroup, and a group call never matches by its source)
   still refuse it, as the audio gate then mutes it. */
static int
edacs_all_call_policy_ok(const dsd_opts* opts, const dsd_state* state, int source) {
    dsd_tg_policy_decision decision;
    if (dsd_tg_policy_evaluate_group_call(opts, state, 0, edacs_call_source(source), 0, 0, &decision) != 0) {
        return 0;
    }
    dsd_tg_policy_lift_allow_list(&decision);
    return decision.tune_allowed;
}

static void
edacs_handle_extended_mt1_system_all_call(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                                          unsigned long long int msg_2) {
    int lcn = (msg_1 & 0x3E0000) >> 17;
    edacs_update_lcn_count(state, lcn);

    int is_digital = (msg_1 & 0x10000) >> 16;
    int is_update = (msg_1 & 0x8000) >> 15;
    int source = (msg_2 & 0xFFFFF);

    uint16_t call_flags = EDACS_IS_VOICE | EDACS_IS_ALL_CALL;
    if (is_digital == 1) {
        call_flags |= EDACS_IS_DIGITAL;
    }

    DSD_FPRINTF(stderr, "%s", KMAG);
    if (is_digital == 0) {
        DSD_FPRINTF(stderr, " Analog System All-Call");
    } else {
        DSD_FPRINTF(stderr, " Digital System All-Call");
    }
    if (is_update == 0) {
        DSD_FPRINTF(stderr, " Assignment");
    } else {
        DSD_FPRINTF(stderr, " Update");
    }

    DSD_FPRINTF(stderr, " :: Source [%08d] LCN [%02d]%s", source, lcn, edacs_lcn_status_string(lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);

    edacs_try_tune_voice_call(opts, state, lcn, is_digital, 0, source, call_flags,
                              opts->trunk_tune_group_calls == 1 && edacs_all_call_policy_ok(opts, state, source));
}

static void
edacs_handle_extended_mt1_login(unsigned long long int msg_1, unsigned long long int msg_2) {
    int group = (msg_1 & 0xFFFF);
    int source = (msg_2 & 0xFFFFF);

    DSD_FPRINTF(stderr, "%s", KBLU);
    DSD_FPRINTF(stderr, " Login :: Group [%05d] Source [%08d]", group, source);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static int
edacs_handle_extended_mt1(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1, unsigned long long int msg_2,
                          unsigned char mt1, unsigned char mt2) {
    switch (mt1) {
        case 0x1F: return edacs_handle_extended_mt2(opts, state, msg_1, msg_2, mt2);
        case 0x1: edacs_handle_extended_mt1_tdma_group_call(msg_1, msg_2); return 1;
        case 0x2: edacs_handle_extended_mt1_data_group_call(msg_1, msg_2); return 1;
        case 0x3:
        case 0x6: edacs_handle_extended_mt1_voice_group_call(opts, state, msg_1, msg_2, mt1); return 1;
        case 0x10: edacs_handle_extended_mt1_icall_update(opts, state, msg_1, msg_2); return 1;
        case 0x12: edacs_handle_extended_mt1_channel_assignment(state, msg_2); return 1;
        case 0x16: edacs_handle_extended_mt1_system_all_call(opts, state, msg_1, msg_2); return 1;
        case 0x19: edacs_handle_extended_mt1_login(msg_1, msg_2); return 1;
        default: return 0;
    }
}

static void
edacs_handle_extended_mode(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                           unsigned long long int msg_2) {
    unsigned char mt1 = (msg_1 & 0xF800000) >> 23;
    unsigned char mt2 = (msg_1 & 0x780000) >> 19;

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, " MSG_1 [%07llX]", msg_1);
        DSD_FPRINTF(stderr, " MSG_2 [%07llX]", msg_2);
        DSD_FPRINTF(stderr, " (MT1: %02X", mt1);
        if (mt1 == 0x1F) {
            DSD_FPRINTF(stderr, "; MT2: %X) ", mt2);
        } else {
            DSD_FPRINTF(stderr, ")         ");
        }
    }

    if (!edacs_handle_extended_mt1(opts, state, msg_1, msg_2, mt1, mt2)) {
        edacs_print_unknown_command(opts, msg_1, msg_2);
    }
}

static void
edacs_print_reserved_command(const dsd_opts* opts, const char* message, unsigned long long int msg_1,
                             unsigned long long int msg_2) {
    DSD_FPRINTF(stderr, "%s", KWHT);
    DSD_FPRINTF(stderr, " %s", message);
    DSD_FPRINTF(stderr, "%s", KNRM);
    edacs_print_optional_payload_if_needed(opts, msg_1, msg_2);
}

static void
edacs_standard_mt_a_voice_group_print(int is_digital, int is_emergency, int is_tx_trunk, int group, int lid, int lcn,
                                      int is_agency_call, int is_fleet_call) {
    DSD_FPRINTF(stderr, "%s", KGRN);
    DSD_FPRINTF(stderr, " Voice Group Channel Assignment ::");
    if (is_digital == 0) {
        DSD_FPRINTF(stderr, " Analog");
    } else {
        DSD_FPRINTF(stderr, " Digital");
    }
    DSD_FPRINTF(stderr, " Group [%04d] LID [%05d] LCN [%02d]%s", group, lid, lcn, edacs_lcn_status_string(lcn));
    if (is_agency_call == 1) {
        DSD_FPRINTF(stderr, " [Agency]");
    } else if (is_fleet_call == 1) {
        DSD_FPRINTF(stderr, " [Fleet]");
    }
    if (is_tx_trunk == 0) {
        DSD_FPRINTF(stderr, " [Message Trunking]");
    }
    if (is_emergency == 1) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, " [EMERGENCY]");
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static uint16_t
edacs_standard_mt_a_voice_group_set_state(dsd_state* state, int is_digital, int is_emergency, int group, int lid,
                                          int lcn, int is_agency_call, int is_fleet_call) {
    UNUSED2(group, lid);
    edacs_update_lcn_count(state, lcn);
    uint16_t call_flags = EDACS_IS_VOICE | EDACS_IS_GROUP;
    if (is_digital == 1) {
        call_flags |= EDACS_IS_DIGITAL;
    }
    if (is_emergency == 1) {
        call_flags |= EDACS_IS_EMERGENCY;
    }
    if (is_agency_call) {
        call_flags |= EDACS_IS_AGENCY_CALL;
    } else if (is_fleet_call) {
        call_flags |= EDACS_IS_FLEET_CALL;
    }
    return call_flags;
}

static void
edacs_handle_standard_mt_a_voice_group_assignment(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                                                  unsigned long long int msg_2, unsigned char mt_a) {
    int is_digital = (mt_a == 0x2 || mt_a == 0x3) ? 1 : 0;
    int is_emergency = (mt_a == 0x1 || mt_a == 0x3) ? 1 : 0;
    int lid = ((msg_1 & 0x1FC0000) >> 11) | ((msg_2 & 0xFE0000) >> 17);
    int lcn = (msg_1 & 0x1F000) >> 12;
    int is_tx_trunk = (msg_1 & 0x800) >> 11;
    int group = (msg_1 & 0x7FF);
    int is_agency_call = isAgencyCallGroup(group, state);
    int is_fleet_call = isFleetCallGroup(group, state);

    edacs_standard_mt_a_voice_group_print(is_digital, is_emergency, is_tx_trunk, group, lid, lcn, is_agency_call,
                                          is_fleet_call);
    uint16_t call_flags = edacs_standard_mt_a_voice_group_set_state(state, is_digital, is_emergency, group, lid, lcn,
                                                                    is_agency_call, is_fleet_call);

    dsd_tg_policy_decision decision;
    int policy_ok =
        (dsd_tg_policy_evaluate_group_call(opts, state, (uint32_t)group, edacs_call_source(lid), 0, 0, &decision) == 0
         && decision.tune_allowed);

    edacs_try_tune_voice_call(opts, state, lcn, is_digital, group, lid, call_flags,
                              opts->trunk_tune_group_calls == 1 && policy_ok);
}

static void
edacs_handle_standard_mt_a_data_call(dsd_state* state, unsigned long long int msg_1, unsigned long long int msg_2) {
    int is_individual_call = (msg_1 & 0x1000000) >> 24;
    int is_from_lid = (msg_1 & 0x800000) >> 23;
    int port = ((msg_1 & 0x700000) >> 17) | ((msg_2 & 0x700000) >> 20);
    int lcn = (msg_1 & 0xF8000) >> 15;
    int is_individual_id = (msg_1 & 0x4000) >> 14;
    int lid = (msg_1 & 0x3FFF);
    int group = (msg_1 & 0x7FF);
    int target = (is_individual_id == 0) ? group : lid;

    DSD_FPRINTF(stderr, "%s", KBLU);
    DSD_FPRINTF(stderr, " Data Call Channel Assignment :: Type");
    if (is_individual_call == 1) {
        DSD_FPRINTF(stderr, " [Individual]");
    } else {
        DSD_FPRINTF(stderr, " [Group]");
    }
    if (is_individual_id == 1) {
        DSD_FPRINTF(stderr, " LID [%05d]", target);
    } else {
        DSD_FPRINTF(stderr, " Group [%04d]", target);
    }
    if (is_from_lid == 1) {
        DSD_FPRINTF(stderr, " -->");
    } else {
        DSD_FPRINTF(stderr, " <--");
    }
    DSD_FPRINTF(stderr, " Port [%02d] LCN [%02d]%s", port, lcn, edacs_lcn_status_string(lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);
    edacs_update_lcn_count(state, lcn);

    edacs_publish_data_activity(state, lcn, (uint64_t)target, 0U, "EDACS data-call assignment");
}

static void
edacs_handle_standard_mt_a_login_acknowledge(unsigned long long int msg_1) {
    int group = (msg_1 & 0x1FFC000) >> 14;
    int lid = (msg_1 & 0x3FFF);

    DSD_FPRINTF(stderr, "%s", KBLU);
    DSD_FPRINTF(stderr, " Login Acknowledgement :: Group [%04d] LID [%05d]", group, lid);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_b_status_message(unsigned long long int msg_1) {
    int status = (msg_1 & 0x3FC000) >> 14;
    int lid = (msg_1 & 0x3FFF);

    DSD_FPRINTF(stderr, "%s", KBLU);
    if (status == 248) {
        DSD_FPRINTF(stderr, " Status Request :: LID [%05d]", lid);
    } else {
        DSD_FPRINTF(stderr, " Message Acknowledgement :: Status [%03d] LID [%05d]", status, lid);
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_b_interconnect_assignment(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1) {
    int mt_c = (msg_1 & 0x300000) >> 20;
    int lcn = (msg_1 & 0xF8000) >> 15;
    int is_individual_id = (msg_1 & 0x4000) >> 14;
    int lid = (msg_1 & 0x3FFF);
    int group = (msg_1 & 0x7FF);
    int target = (is_individual_id == 0) ? group : lid;
    int is_digital = (mt_c == 2 || mt_c == 3) ? 1 : 0;

    DSD_FPRINTF(stderr, "%s", KMAG);
    DSD_FPRINTF(stderr, " Interconnect Channel Assignment :: Type");
    if (is_digital == 0) {
        DSD_FPRINTF(stderr, " Analog");
    } else {
        DSD_FPRINTF(stderr, " Digital");
    }
    if (is_individual_id == 1) {
        DSD_FPRINTF(stderr, " LID [%05d]", target);
    } else {
        DSD_FPRINTF(stderr, " Group [%04d]", target);
    }
    DSD_FPRINTF(stderr, " LCN [%02d]%s", lcn, edacs_lcn_status_string(lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);
    edacs_update_lcn_count(state, lcn);

    uint16_t call_flags = EDACS_IS_VOICE | EDACS_IS_INTERCONNECT;
    if (is_digital == 1) {
        call_flags |= EDACS_IS_DIGITAL;
    }
    if (is_individual_id == 0) {
        // A group assignment names the group as its target and no source.
        edacs_try_tune_voice_call(opts, state, lcn, is_digital, group, 0, call_flags | EDACS_IS_GROUP, 0);
    } else {
        edacs_try_tune_voice_call(opts, state, lcn, is_digital, 0, lid, call_flags, 0);
    }
}

static uint16_t
edacs_standard_channel_update_set_call_type(int is_individual, int is_digital, int is_emergency, int is_agency_call,
                                            int is_fleet_call) {
    uint16_t call_flags = EDACS_IS_VOICE;
    if (is_individual == 0) {
        call_flags |= EDACS_IS_GROUP;
    } else {
        call_flags |= EDACS_IS_INDIVIDUAL;
    }
    if (is_digital == 1) {
        call_flags |= EDACS_IS_DIGITAL;
    }
    if (is_emergency == 1) {
        call_flags |= EDACS_IS_EMERGENCY;
    }
    if (is_agency_call) {
        call_flags |= EDACS_IS_AGENCY_CALL;
    } else if (is_fleet_call) {
        call_flags |= EDACS_IS_FLEET_CALL;
    }
    return call_flags;
}

/* Whether a channel update's call may be tuned: its kind is followed at all, and the policy allows it. A group update
   names no source; an individual one is judged by both of its decoded parties, as its assignment is. */
static int
edacs_standard_channel_update_policy_ok(const dsd_opts* opts, const dsd_state* state, int is_individual, int target,
                                        int source) {
    dsd_tg_policy_decision decision;

    if ((is_individual == 0 ? opts->trunk_tune_group_calls : opts->trunk_tune_private_calls) != 1) {
        return 0;
    }
    if (is_individual == 0) {
        return (dsd_tg_policy_evaluate_group_call(opts, state, (uint32_t)target, 0, 0, 0, &decision) == 0
                && decision.tune_allowed);
    }

    int policy_ok =
        dsd_tg_policy_evaluate_private_call(opts, state, edacs_call_source(source), (uint32_t)target, 0, 0, &decision)
            == 0
        && decision.tune_allowed;
    if (opts->trunk_use_allow_list == 1) {
        policy_ok = 0;
    }
    return policy_ok;
}

static void
edacs_standard_channel_update_print(int is_individual, int is_test_call, int is_digital, int is_tx_trunk,
                                    int is_emergency, int target, int source, int lcn, int is_agency_call,
                                    int is_fleet_call) {
    if (is_individual == 0) {
        DSD_FPRINTF(stderr, "%s", KGRN);
        DSD_FPRINTF(stderr, " Voice Group Channel Update ::");
    } else if (is_test_call == 0) {
        DSD_FPRINTF(stderr, "%s", KCYN);
        DSD_FPRINTF(stderr, " Voice Individual Channel Update ::");
    } else {
        DSD_FPRINTF(stderr, "%s", KMAG);
        DSD_FPRINTF(stderr, " Voice Test Channel Update ::");
    }

    if (is_digital == 0) {
        DSD_FPRINTF(stderr, " Analog");
    } else {
        DSD_FPRINTF(stderr, " Digital");
    }
    if (is_individual == 0) {
        DSD_FPRINTF(stderr, " Group [%04d]", target);
    } else if (is_test_call == 0) {
        DSD_FPRINTF(stderr, " Callee [%05d] Caller [%05d]", target, source);
    }

    DSD_FPRINTF(stderr, " LCN [%02d]%s", lcn, edacs_lcn_status_string(lcn));
    if (is_agency_call == 1) {
        DSD_FPRINTF(stderr, " [Agency]");
    } else if (is_fleet_call == 1) {
        DSD_FPRINTF(stderr, " [Fleet]");
    }
    if (is_tx_trunk == 0) {
        DSD_FPRINTF(stderr, " [Message Trunking]");
    }
    if (is_emergency == 1) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, " [EMERGENCY]");
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_b_channel_update(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                                          unsigned long long int msg_2) {
    int mt_c = (msg_1 & 0x300000) >> 20;
    int lcn = (msg_1 & 0xF8000) >> 15;
    int is_individual = (msg_1 & 0x4000) >> 14;
    int is_emergency = (is_individual == 0) ? (msg_1 & 0x2000) >> 13 : 0;
    int group = (msg_1 & 0x7FF);
    int lid = (msg_1 & 0x3FFF);
    int source = is_individual != 0 ? (msg_2 & 0x3FFF) : 0;
    int is_agency_call = is_individual == 0 && isAgencyCallGroup(group, state);
    int is_fleet_call = is_individual == 0 && isFleetCallGroup(group, state);
    int target = (is_individual == 0) ? group : lid;
    /* An individual call with no parties. A group update never names a source, and 0 is a group ID like any other. */
    int is_test_call = is_individual != 0 && target == 0 && source == 0;
    int is_tx_trunk = (mt_c == 2 || mt_c == 3) ? 1 : 0;
    int is_digital = (mt_c == 1 || mt_c == 3) ? 1 : 0;

    edacs_standard_channel_update_print(is_individual, is_test_call, is_digital, is_tx_trunk, is_emergency, target,
                                        source, lcn, is_agency_call, is_fleet_call);
    edacs_update_lcn_count(state, lcn);
    if (is_test_call) {
        edacs_publish_test_call(state, lcn, 1);
        return;
    }
    uint16_t call_flags = edacs_standard_channel_update_set_call_type(is_individual, is_digital, is_emergency,
                                                                      is_agency_call, is_fleet_call);

    edacs_try_tune_voice_call(opts, state, lcn, is_digital, target, source, call_flags,
                              edacs_standard_channel_update_policy_ok(opts, state, is_individual, target, source));
}

static void
edacs_handle_standard_mt_b_system_assigned_id(unsigned long long int msg_1) {
    int sgid = (msg_1 & 0x3FF800) >> 11;
    int group = (msg_1 & 0x7FF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " System Assigned ID :: SGID [%04d] Group [%04d]", sgid, group);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_b_individual_assignment(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                                                 unsigned long long int msg_2) {
    int is_tx_trunk = (msg_1 & 0x200000) >> 21;
    int lcn = (msg_1 & 0xF8000) >> 15;
    int is_digital = (msg_1 & 0x4000) >> 14;
    int target = (msg_1 & 0x3FFF);
    int source = (msg_2 & 0x3FFF);

    if (target == 0 && source == 0) {
        DSD_FPRINTF(stderr, "%s", KMAG);
        DSD_FPRINTF(stderr, " Test Call Channel Assignment ::");
        DSD_FPRINTF(stderr, " LCN [%02d]%s", lcn, edacs_lcn_status_string(lcn));
        DSD_FPRINTF(stderr, "%s", KNRM);
        edacs_update_lcn_count(state, lcn);
        edacs_publish_test_call(state, lcn, 0);
        return;
    }
    DSD_FPRINTF(stderr, "%s", KCYN);
    DSD_FPRINTF(stderr, " Voice Individual Channel Assignment ::");
    if (is_digital == 0) {
        DSD_FPRINTF(stderr, " Analog");
    } else {
        DSD_FPRINTF(stderr, " Digital");
    }
    DSD_FPRINTF(stderr, " Callee [%05d] Caller [%05d] LCN [%02d]%s", target, source, lcn, edacs_lcn_status_string(lcn));
    if (is_tx_trunk == 0) {
        DSD_FPRINTF(stderr, " [Message Trunking]");
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
    edacs_update_lcn_count(state, lcn);

    uint16_t call_flags = EDACS_IS_VOICE | EDACS_IS_INDIVIDUAL;
    if (is_digital == 1) {
        call_flags |= EDACS_IS_DIGITAL;
    }

    dsd_tg_policy_decision decision;
    int policy_ok =
        (dsd_tg_policy_evaluate_private_call(opts, state, edacs_call_source(source), (uint32_t)target, 0, 0, &decision)
             == 0
         && decision.tune_allowed);
    if (opts->trunk_use_allow_list == 1) {
        policy_ok = 0;
    }

    edacs_try_tune_voice_call(opts, state, lcn, is_digital, target, source, call_flags,
                              opts->trunk_tune_private_calls == 1 && policy_ok);
}

static void
edacs_handle_standard_mt_b_console_unkey_drop(unsigned long long int msg_1) {
    int is_drop = (msg_1 & 0x80000) >> 19;
    int lcn = (msg_1 & 0x7C000) >> 14;
    int lid = (msg_1 & 0x3FFF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Console ");
    if (is_drop == 0) {
        DSD_FPRINTF(stderr, " Unkey");
    } else {
        DSD_FPRINTF(stderr, " Drop");
    }
    DSD_FPRINTF(stderr, " :: LID [%05d] LCN [%02d]%s", lid, lcn, edacs_lcn_status_string(lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_d_cancel_dynamic_regroup(unsigned long long int msg_1) {
    int knob = (msg_1 & 0x1C000) >> 14;
    int lid = (msg_1 & 0x3FFF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Cancel Dynamic Regroup :: LID [%05d] Knob position [%1d]", lid, knob + 1);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_d_adjacent_site_cc(unsigned long long int msg_1) {
    int adj_cc_lcn = (msg_1 & 0x1F000) >> 12;
    int adj_site_index = (msg_1 & 0xE00) >> 9;
    int adj_site_id = (msg_1 & 0x1F0) >> 4;

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Adjacent Site Control Channel :: Site ID [%02X][%03d] Index [%1d] LCN [%02d]%s", adj_site_id,
                adj_site_id, adj_site_index, adj_cc_lcn, edacs_lcn_status_string(adj_cc_lcn));
    edacs_print_adjacent_site_definition(adj_site_id, adj_site_index);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_d_extended_site_options(unsigned long long int msg_1) {
    int msg_num = (msg_1 & 0xE000) >> 13;
    int data = (msg_1 & 0x1FFF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Extended Site Options :: Message Num [%1d] Data [%04X]", msg_num, data);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_d_regroup_plan_bitmap(const dsd_opts* opts, unsigned long long int msg_1) {
    int bank = (msg_1 & 0x10000) >> 16;
    int resident = (msg_1 & 0xFF00) >> 8;
    int active = (msg_1 & 0xFF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " System Dynamic Regroup Plan Bitmap");
    if (opts->payload == 1) {
        edacs_print_dynamic_regroup_plan(bank, resident, active);
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_d_aux_cc_assignment(unsigned long long int msg_1) {
    int aux_cc_lcn = (msg_1 & 0x1F000) >> 12;
    int group = (msg_1 & 0x7FF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Assignment to Auxiliary CC :: Group [%04d] Aux CC LCN [%02d]%s", group, aux_cc_lcn,
                edacs_lcn_status_string(aux_cc_lcn));
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_d_initiate_test_call(unsigned long long int msg_1) {
    int cc_lcn = (msg_1 & 0x1F000) >> 12;
    int wc_lcn = (msg_1 & 0xF80) >> 7;

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Initiate Test Call Command :: CC LCN [%02d] WC LCN [%02d]", cc_lcn, wc_lcn);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_d_unit_enable_disable(unsigned long long int msg_1) {
    int qualifier = (msg_1 & 0xC000) >> 14;
    int target = (msg_1 & 0x3FFF);

    DSD_FPRINTF(stderr, "%s", KBLU);
    DSD_FPRINTF(stderr, " Unit Enable/Disable ::");
    edacs_print_unit_enable_disable_qualifier(qualifier);
    DSD_FPRINTF(stderr, " LID [%05d]", target);
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static void
edacs_handle_standard_mt_d_site_id(const dsd_opts* opts, dsd_state* state, unsigned long long int msg_1) {
    int cc_lcn = (msg_1 & 0x1F000) >> 12;
    int priority = (msg_1 & 0xE00) >> 9;
    int is_scat = (msg_1 & 0x80) >> 7;
    int is_failsoft = (msg_1 & 0x40) >> 6;
    int is_auxiliary = (msg_1 & 0x20) >> 5;
    int site_id = (msg_1 & 0x1F);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr, " Standard/Networked :: Site ID [%02X][%03d] Priority [%1d] CC LCN [%02d]%s", site_id, site_id,
                priority, cc_lcn, edacs_lcn_status_string(cc_lcn));
    if (is_failsoft == 1) {
        DSD_FPRINTF(stderr, "%s", KRED);
        DSD_FPRINTF(stderr, " [FAILSOFT]");
        DSD_FPRINTF(stderr, "%s", KYEL);
    }
    if (is_scat == 1) {
        DSD_FPRINTF(stderr, " [SCAT]");
    }
    if (is_auxiliary == 1) {
        DSD_FPRINTF(stderr, " [Auxiliary]");
    }
    DSD_FPRINTF(stderr, "%s", KNRM);

    state->edacs_site_id = site_id;
    edacs_update_lcn_count(state, cc_lcn);
    /* The received identity: the site, with the control channel's LCN and this carrier as that control channel unless
       the message names an auxiliary one, before anything here retunes. */
    dsd_rxid_note_edacs_site(state, (uint16_t)site_id);
    edacs_reception_name(opts, state, 0U, 0U, (uint32_t)site_id + 1U);

    if (is_auxiliary == 0) {
        dsd_rxid_note_edacs_cc_lcn(state, (uint16_t)cc_lcn);
        const uint32_t radio_hz = edacs_radio_frequency(opts);
        dsd_rxid_note_cc_freq(state, DSD_RXID_FAMILY_EDACS, radio_hz);
        state->edacs_cc_lcn = cc_lcn;
        edacs_learn_control_channel(opts, state, cc_lcn, radio_hz);
    }
}

static void
edacs_handle_standard_mt_d_system_all_call(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                                           unsigned long long int msg_2) {
    int lcn = (msg_1 & 0x1F000) >> 12;
    int is_digital = (msg_1 & 0x800) >> 11;
    int is_update = (msg_1 & 0x400) >> 10;
    int is_tx_trunk = (msg_1 & 0x200) >> 9;
    int lid = (msg_1 & 0x7F) | ((msg_2 & 0xFE) << 6);

    DSD_FPRINTF(stderr, "%s", KMAG);
    DSD_FPRINTF(stderr, " System All-Call Channel");
    if (is_update == 0) {
        DSD_FPRINTF(stderr, " Assignment");
    } else {
        DSD_FPRINTF(stderr, " Update");
    }
    DSD_FPRINTF(stderr, " ::");
    if (is_digital == 0) {
        DSD_FPRINTF(stderr, " Analog");
    } else {
        DSD_FPRINTF(stderr, " Digital");
    }
    DSD_FPRINTF(stderr, " LID [%05d] LCN [%02d]%s", lid, lcn, edacs_lcn_status_string(lcn));
    if (is_tx_trunk == 0) {
        DSD_FPRINTF(stderr, " [Message Trunking]");
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
    edacs_update_lcn_count(state, lcn);

    uint16_t call_flags = EDACS_IS_VOICE | EDACS_IS_ALL_CALL;
    if (is_digital == 1) {
        call_flags |= EDACS_IS_DIGITAL;
    }

    edacs_try_tune_voice_call(opts, state, lcn, is_digital, 0, lid, call_flags,
                              opts->trunk_tune_group_calls == 1 && edacs_all_call_policy_ok(opts, state, lid));
}

static void
edacs_handle_standard_mt_d_dynamic_regrouping(unsigned long long int msg_1, unsigned long long int msg_2) {
    int fleet_bits = (msg_1 & 0x1C000) >> 14;
    int lid = (msg_1 & 0x3FFF);
    int plan = (msg_2 & 0x1E0000) >> 17;
    int type = (msg_2 & 0x18000) >> 15;
    int knob = (msg_2 & 0x7000) >> 12;
    int group = (msg_2 & 0x7FF);

    DSD_FPRINTF(stderr, "%s", KYEL);
    DSD_FPRINTF(stderr,
                " Dynamic Regrouping :: Plan [%02d] Knob position [%1d] LID [%05d] Group [%04d] Fleet bits [%1d]", plan,
                knob + 1, lid, group, fleet_bits);
    if (type == 0) {
        DSD_FPRINTF(stderr, " [Forced select, no deselect]");
    } else if (type == 1) {
        DSD_FPRINTF(stderr, " [Forced select, optional deselect]");
    } else if (type == 2) {
        DSD_FPRINTF(stderr, " [Reserved]");
    } else {
        DSD_FPRINTF(stderr, " [Optional select]");
    }
    DSD_FPRINTF(stderr, "%s", KNRM);
}

static int
edacs_handle_standard_mt_d(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1, unsigned long long int msg_2,
                           unsigned char mt_d) {
    switch (mt_d) {
        case 0x00: edacs_handle_standard_mt_d_cancel_dynamic_regroup(msg_1); return 1;
        case 0x01: edacs_handle_standard_mt_d_adjacent_site_cc(msg_1); return 1;
        case 0x02: edacs_handle_standard_mt_d_extended_site_options(msg_1); return 1;
        case 0x04: edacs_handle_standard_mt_d_regroup_plan_bitmap(opts, msg_1); return 1;
        case 0x05: edacs_handle_standard_mt_d_aux_cc_assignment(msg_1); return 1;
        case 0x06: edacs_handle_standard_mt_d_initiate_test_call(msg_1); return 1;
        case 0x07: edacs_handle_standard_mt_d_unit_enable_disable(msg_1); return 1;
        case 0x08:
        case 0x09:
        case 0x0A:
        case 0x0B: edacs_handle_standard_mt_d_site_id(opts, state, msg_1); return 1;
        case 0x0F: edacs_handle_standard_mt_d_system_all_call(opts, state, msg_1, msg_2); return 1;
        case 0x10: edacs_handle_standard_mt_d_dynamic_regrouping(msg_1, msg_2); return 1;
        default: return 0;
    }
}

static int
edacs_handle_standard_mt_b(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1, unsigned long long int msg_2,
                           unsigned char mt_b, unsigned char mt_d) {
    switch (mt_b) {
        case 0x0: edacs_handle_standard_mt_b_status_message(msg_1); return 1;
        case 0x1: edacs_handle_standard_mt_b_interconnect_assignment(opts, state, msg_1); return 1;
        case 0x3: edacs_handle_standard_mt_b_channel_update(opts, state, msg_1, msg_2); return 1;
        case 0x4: edacs_handle_standard_mt_b_system_assigned_id(msg_1); return 1;
        case 0x5: edacs_handle_standard_mt_b_individual_assignment(opts, state, msg_1, msg_2); return 1;
        case 0x6: edacs_handle_standard_mt_b_console_unkey_drop(msg_1); return 1;
        case 0x7:
            if (!edacs_handle_standard_mt_d(opts, state, msg_1, msg_2, mt_d)) {
                edacs_print_reserved_command(opts, "Reserved Command (MT-D)", msg_1, msg_2);
            }
            return 1;
        default: return 0;
    }
}

static int
edacs_handle_standard_mt_a(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1, unsigned long long int msg_2,
                           unsigned char mt_a, unsigned char mt_b, unsigned char mt_d) {
    switch (mt_a) {
        case 0x0:
        case 0x1:
        case 0x2:
        case 0x3: edacs_handle_standard_mt_a_voice_group_assignment(opts, state, msg_1, msg_2, mt_a); return 1;
        case 0x5: edacs_handle_standard_mt_a_data_call(state, msg_1, msg_2); return 1;
        case 0x6: edacs_handle_standard_mt_a_login_acknowledge(msg_1); return 1;
        case 0x7:
            if (!edacs_handle_standard_mt_b(opts, state, msg_1, msg_2, mt_b, mt_d)) {
                edacs_print_reserved_command(opts, "Reserved Command (MT-B)", msg_1, msg_2);
            }
            return 1;
        default: return 0;
    }
}

static void
edacs_handle_standard_mode(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                           unsigned long long int msg_2) {
    unsigned char mt_a = (msg_1 & 0xE000000) >> 25;
    unsigned char mt_b = (msg_1 & 0x1C00000) >> 22;
    unsigned char mt_d = (msg_1 & 0x3E0000) >> 17;

    if (opts->payload == 1) {
        DSD_FPRINTF(stderr, " MSG_1 [%07llX]", msg_1);
        DSD_FPRINTF(stderr, " MSG_2 [%07llX]", msg_2);
        DSD_FPRINTF(stderr, " (MT-A: %X", mt_a);
        if (mt_a == 0x7) {
            DSD_FPRINTF(stderr, "; MT-B: %X", mt_b);
            if (mt_b == 0x7) {
                DSD_FPRINTF(stderr, "; MT-D: %02X) ", mt_d);
            } else {
                DSD_FPRINTF(stderr, ")           ");
            }
        } else {
            DSD_FPRINTF(stderr, ")                    ");
        }
    }

    if (!edacs_handle_standard_mt_a(opts, state, msg_1, msg_2, mt_a, mt_b, mt_d)) {
        edacs_print_reserved_command(opts, "Reserved Command (MT-A)", msg_1, msg_2);
    }
}

static void
edacs_print_mode_selection_hint(unsigned long long int msg_1, unsigned long long int msg_2) {
    DSD_FPRINTF(stderr, " Detected EDACS: Use -fh, -fH, -fe, or -fE for std, esk, ea, or ea-esk to specify the type");
    DSD_FPRINTF(stderr, "\n");
    DSD_FPRINTF(stderr, " MSG_1 [%07llX]", msg_1);
    DSD_FPRINTF(stderr, " MSG_2 [%07llX]", msg_2);
}

static void
edacs_init_afs_layout(dsd_state* state) {
    if ((state->edacs_a_bits + state->edacs_f_bits + state->edacs_s_bits) != 11) {
        state->edacs_a_bits = 4;
        state->edacs_f_bits = 4;
        state->edacs_s_bits = 3;
    }

    state->edacs_a_shift = state->edacs_f_bits + state->edacs_s_bits;
    state->edacs_f_shift = state->edacs_s_bits;
    state->edacs_a_mask = (1 << state->edacs_a_bits) - 1;
    state->edacs_f_mask = (1 << state->edacs_f_bits) - 1;
    state->edacs_s_mask = (1 << state->edacs_s_bits) - 1;
}

static void
edacs_collect_bits(dsd_opts* opts, dsd_state* state, int edacs_bit[241]) {
    for (int i = 0; i < 240; i++) {
        edacs_bit[i] = get_dibit_and_analog_signal(opts, state, NULL);
    }
}

void
edacs_build_raw_frames(const int* edacs_bit, unsigned long long int* fr_1, unsigned long long int* fr_2,
                       unsigned long long int* fr_3, unsigned long long int* fr_4, unsigned long long int* fr_5,
                       unsigned long long int* fr_6) {
    *fr_1 = 0;
    *fr_2 = 0;
    *fr_3 = 0;
    *fr_4 = 0;
    *fr_5 = 0;
    *fr_6 = 0;
    for (int i = 0; i < 40; i++) {
        *fr_1 = (*fr_1 << 1) | (unsigned long long int)edacs_bit[i];
        *fr_2 = (*fr_2 << 1) | (unsigned long long int)edacs_bit[i + 40];
        *fr_3 = (*fr_3 << 1) | (unsigned long long int)edacs_bit[i + 80];
        *fr_4 = (*fr_4 << 1) | (unsigned long long int)edacs_bit[i + 120];
        *fr_5 = (*fr_5 << 1) | (unsigned long long int)edacs_bit[i + 160];
        *fr_6 = (*fr_6 << 1) | (unsigned long long int)edacs_bit[i + 200];
    }
}

void
edacs_process_valid_frame(dsd_opts* opts, dsd_state* state, unsigned long long int msg_1,
                          unsigned long long int msg_2) {
    edacs_init_afs_layout(state);
    edacs_follow_reception(opts, state);
    unsigned long long int fr_esk_mask = ((unsigned long long int)state->esk_mask) << 20;
    msg_1 ^= fr_esk_mask;
    msg_2 ^= fr_esk_mask;

    if (state->ea_mode == 1) {
        edacs_handle_extended_mode(opts, state, msg_1, msg_2);
        return;
    }
    if (state->ea_mode == 0) {
        edacs_handle_standard_mode(opts, state, msg_1, msg_2);
        return;
    }
    edacs_print_mode_selection_hint(msg_1, msg_2);
}

/**
 * @brief Vote the six raw 40-bit copies and re-derive each message's 12-bit BCH.
 *
 * Pure: the caller's 240 collected bits in, the two error-corrected 40-bit codewords and a
 * pass/fail out. Split out of edacs() so the trunk_is_tuned early-out, which forgoes acting
 * on the message but has already paid for the symbols, can still report whether the frame
 * checked out (#391).
 *
 * @return 1 when both voted codewords re-derived their own BCH, 0 otherwise.
 */
int
edacs_frame_bch_verdict(const int* edacs_bit, unsigned long long int* msg_1_ec_out,
                        unsigned long long int* msg_2_ec_out) {
    unsigned long long int fr_1 = 0;
    unsigned long long int fr_2 = 0;
    unsigned long long int fr_3 = 0;
    unsigned long long int fr_4 = 0;
    unsigned long long int fr_5 = 0;
    unsigned long long int fr_6 = 0;
    edacs_build_raw_frames(edacs_bit, &fr_1, &fr_2, &fr_3, &fr_4, &fr_5, &fr_6);

    //Take our 3 copies of the first and second message and vote them to extract the two "error-corrected" messages
    const unsigned long long int msg_1_ec = edacs_vote_frames(fr_1, fr_2, fr_3);
    const unsigned long long int msg_2_ec = edacs_vote_frames(fr_4, fr_5, fr_6);

    if (msg_1_ec_out != NULL) {
        *msg_1_ec_out = msg_1_ec;
    }
    if (msg_2_ec_out != NULL) {
        *msg_2_ec_out = msg_2_ec;
    }

    //Take the message and create a new crc for it. If the newly crc-ed message matches the old one, we have a good frame.
    const unsigned long long int msg_1_ec_new_bch = edacs_bch(msg_1_ec >> 12) & 0xFFFFFFFFFF;
    const unsigned long long int msg_2_ec_new_bch = edacs_bch(msg_2_ec >> 12) & 0xFFFFFFFFFF;

    return (msg_1_ec == msg_1_ec_new_bch && msg_2_ec == msg_2_ec_new_bch) ? 1 : 0;
}

int
edacs(dsd_opts* opts, dsd_state* state) {
    edacs_init_afs_layout(state);
    int decoded = 0;

    int edacs_bit[241] = {0}; //zero out bit array and collect bits into it.
    const uint32_t carrier_seq = state->carrier_seq;
    edacs_collect_bits(opts, state, edacs_bit);
    unsigned long long int msg_1_ec = 0;
    unsigned long long int msg_2_ec = 0;
    if (dsd_state_frame_read_lost(state, carrier_seq)) {
        /* The carrier boundary moved the carrier count while the frame was read (issue #575). The vote can take two
           copies of each message read before the move, so the carrier left's message would decode and act after the
           boundary: the frame is dropped, as on a sync loss, with no verdict. So is a frame an input interruption cut:
           the vote could take the copies read before it over the erasures standing in for the rest. */
        goto EDACS_END;
    }

    /* Vote and check before the tuned early-out below. The 240 dibits are already read, so
     * the vote and two BCH re-derivations cost nothing next to them, and their answer is
     * this frame's verdict whether or not the call goes on to act on the message. Deciding
     * not to decode must not read as the check having failed (#391). */
    decoded = edacs_frame_bch_verdict(edacs_bit, &msg_1_ec, &msg_2_ec);

    // If we have executed a tune to a channel, then we will forego decoding any more edacs until we return from the voice channel
    // Once tuned away from the control channel, do not decode stale control symbols as a new source identity.
    if (opts->trunk_is_tuned == 1) {
        goto EDACS_END;
    }

    if (!decoded) {
        DSD_FPRINTF(stderr, " BCH FAIL ");
    } else {
        // Rename the message variables (sans BCH) at the point of use.
        unsigned long long int msg_1 = msg_1_ec >> 12;
        unsigned long long int msg_2 = msg_2_ec >> 12;
        edacs_process_valid_frame(opts, state, msg_1, msg_2);
    }

EDACS_END:

    DSD_FPRINTF(stderr, "\n");

    //when on a CC, rotate the symbol out file every hour, if enabled
    rotate_symbol_out_file(opts, state);

    /* The BCH verdict on the frame that was read, on both paths: a tuned trunk declines to
     * act on the message, but the frame it declined to act on still either checked out or
     * did not, and the SPS hunt is owed that answer rather than a blanket zero. */
    return decoded;
}

void
eot_cc(dsd_opts* opts, dsd_state* state) {
    const time_t now = dsd_decode_time();
    const double nowm = dsd_decode_now_mono_s();

    DSD_FPRINTF(stderr, "EOT; \n");

    // Give the control channel time to cancel the grant before retuning back to it.
    skipDibit(opts, state, 240 * 8);

    //watchdog event at this point. The EOT dotting sequence decoded over the air is positive end
    //evidence, so the event layer can keep an audible epoch the EOT closed.
    state->lastsynctype = DSD_SYNC_EDACS_NEG;
    (void)dsd_call_state_end_ex(state, 0U, nowm, DSD_CALL_END_TERMINATOR);
    dsd_event_sync_slot(opts, state, 0);
    /* Its ProVoice capture and speech end here too: the return below may be refused, and another transmission follow. */
    dsd_mbe_out_close_protocol(opts, state, DSD_MBE_OUT_SLOT1, DSD_SYNC_EDACS_POS);
    dsd_mbe_end_voice(state, 0, DSD_VOICE_PROTOCOL_PROVOICE);

    //jump back to CC here
    if (edacs_return_to_cc(opts, state) == EDACS_CC_RETURN_REFUSED) {
        return;
    }

    //set here so that when returning to the CC, it doesn't go into an immediate hunt if not immediately acquired
    state->last_cc_sync_time = now;
    state->last_vc_sync_time = now;
    state->last_cc_sync_time_m = nowm;
    state->last_vc_sync_time_m = nowm;
}
