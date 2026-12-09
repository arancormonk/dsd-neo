// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Issue #947: the fixed live stream predicates and the words that name one. A fixed live stream is a live radio input
 * whose one channel a device outside DSD-neo picks: the raw I/Q stream (`iqtcp:` / `iqudp:`) or a receiver's IF audio
 * (`ifaudio`). Each predicate answers for every input as the I/Q stream's and the IF audio input's own do together;
 * the I/Q stream's words are its wording, byte for byte, as every refusal printed it before the rules moved onto the
 * fixed live stream, and the IF audio input's point at the receiver.
 */

#include <assert.h>
#include <dsd-neo/core/opts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"

static const char* const k_devs[] = {
    "iqtcp:127.0.0.1:5555:240k:cs16",
    "iqtcp:sdr.local:5555:1.152M:cf32:851012500",
    "iqtcp",
    "iqudp:0.0.0.0:7356:48k:cu8",
    "iqudp",
    "iqtcpx:127.0.0.1:5555:240k:cs16",
    "iqudp6:0.0.0.0:7356:48k:cu8",
    "IQTCP:127.0.0.1:5555:240k:cs16",
    "ifaudio",
    "ifaudio:851.0125M",
    "ifaudio::Receiver: USB Audio CODEC",
    "ifaudiox",
    "IFAUDIO",
    "./ifaudio",
    "iqreplay:capture.iq.json",
    "iqreplay",
    "rtl",
    "rtl:0:851.0125M",
    "rtltcp:127.0.0.1:1234",
    "soapy:driver=airspy",
    "airspy",
    "pulse",
    "tcp:127.0.0.1:7355",
    "udp:127.0.0.1:7355",
    "m17udp:127.0.0.1:17000",
    "-",
    "capture.wav",
    "capture.bin",
    "",
};

static const int k_types[] = {
    AUDIO_IN_RTL, AUDIO_IN_WAV, AUDIO_IN_PULSE, AUDIO_IN_TCP, AUDIO_IN_UDP, AUDIO_IN_NULL, AUDIO_IN_STDIN,
};

static int
expect_eq(const char* what, const char* dev, int type, int got, int want) {
    if (got == want) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL %s: dev \"%s\" type %d: got %d want %d\n", what, dev, type, got, want);
    return 1;
}

static int
expect_str(const char* what, const char* got, const char* want) {
    if (got != NULL && strcmp(got, want) == 0) {
        return 0;
    }
    DSD_FPRINTF(stderr, "FAIL %s: got \"%s\" want \"%s\"\n", what, got ? got : "(null)", want);
    return 1;
}

/* Every spec, under every input type: the fixed live stream is the I/Q stream, and the predicates built on it (fixed
   tuning, a source-set rate, radio tunability, a radio spec, the effective input rate) answer as they did when they
   read the I/Q stream. */
static int
test_predicates_match_the_streams(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    int rc = 0;
    for (size_t d = 0; d < sizeof k_devs / sizeof k_devs[0]; d++) {
        const char* dev = k_devs[d];
        const int iq_spec = dsd_opts_audio_in_dev_is_iq_stream_spec(dev);
        const int if_spec = strcmp(dev, "ifaudio") == 0 || strncmp(dev, "ifaudio:", 8) == 0;
        const int stream_spec = iq_spec || if_spec;
        rc |= expect_eq("IF audio spec", dev, -1, dsd_opts_audio_in_dev_is_if_audio_spec(dev), if_spec);
        rc |= expect_eq("fixed stream spec", dev, -1, dsd_opts_audio_in_dev_is_fixed_stream_spec(dev), stream_spec);
        rc |= expect_eq("fixed stream kind", dev, -1, (int)dsd_opts_audio_in_dev_fixed_stream_kind(dev),
                        iq_spec   ? (int)DSD_FIXED_STREAM_IQ
                        : if_spec ? (int)DSD_FIXED_STREAM_IF_AUDIO
                                  : (int)DSD_FIXED_STREAM_NONE);
        const int radio_spec = dsd_opts_audio_in_dev_is_rtl_spec(dev) || dsd_opts_audio_in_dev_is_rtltcp_spec(dev)
                               || dsd_opts_audio_in_dev_is_airspy_spec(dev) || dsd_opts_audio_in_dev_is_soapy_spec(dev)
                               || dsd_opts_audio_in_dev_is_iqreplay_spec(dev)
                               || dsd_opts_audio_in_dev_is_iqtcp_spec(dev) || dsd_opts_audio_in_dev_is_iqudp_spec(dev)
                               || if_spec;
        rc |= expect_eq("radio spec", dev, -1, dsd_opts_audio_in_dev_is_radio_spec(dev), radio_spec);
        for (size_t t = 0; t < sizeof k_types / sizeof k_types[0]; t++) {
            DSD_MEMSET(opts, 0, sizeof(*opts));
            opts->audio_in_type = k_types[t];
            DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", dev);
            const int if_audio = dsd_opts_input_is_radio(opts) && if_spec;
            rc |= expect_eq("input is IF audio", dev, k_types[t], dsd_opts_input_is_if_audio(opts), if_audio);
            const int stream = dsd_opts_input_is_iq_stream(opts) || if_audio;
            const int fixed = dsd_opts_input_is_iq_replay(opts) || stream;
            rc |= expect_eq("input is live", dev, k_types[t], dsd_opts_input_is_live(opts) || !stream, 1);
            rc |= expect_eq("input is fixed stream", dev, k_types[t], dsd_opts_input_is_fixed_stream(opts), stream);
            rc |= expect_eq("fixed tuning", dev, k_types[t], dsd_opts_input_has_fixed_tuning(opts), fixed);
            rc |= expect_eq("rate fixed", dev, k_types[t], dsd_opts_input_rate_is_fixed(opts), fixed);
            rc |= expect_eq("radio can tune", dev, k_types[t], dsd_opts_radio_can_tune(opts),
                            dsd_opts_input_is_radio(opts) && !fixed);
            if (stream_spec) {
                /* A stream times its decoders from the demodulator's rate, never the PCM input rate. */
                rc |= expect_eq("effective input rate", dev, k_types[t],
                                dsd_opts_source_uses_effective_input_rate(opts), 0);
            }
        }
    }
    free(opts);
    return rc;
}

static int
test_null(void) {
    int rc = 0;
    rc |= expect_eq("NULL spec", "(null)", -1, dsd_opts_audio_in_dev_is_fixed_stream_spec(NULL), 0);
    rc |= expect_eq("NULL kind", "(null)", -1, (int)dsd_opts_audio_in_dev_fixed_stream_kind(NULL),
                    (int)DSD_FIXED_STREAM_NONE);
    rc |= expect_eq("NULL opts", "(null)", -1, dsd_opts_input_is_fixed_stream(NULL), 0);
    /* The words are never NULL: no input, and an input that is no fixed live stream, read the I/Q stream's. */
    rc |= expect_eq("NULL opts words", "(null)", -1, dsd_opts_fixed_stream_words(NULL) != NULL, 1);
    rc |= expect_eq("NONE words", "(null)", -1,
                    dsd_fixed_stream_words_of(DSD_FIXED_STREAM_NONE) == dsd_fixed_stream_words_of(DSD_FIXED_STREAM_IQ),
                    1);
    return rc;
}

/* The I/Q stream's words, as the refusals printed them before (issue #743). */
static int
test_iq_stream_words(void) {
    const dsd_fixed_stream_words* w = dsd_fixed_stream_words_of(DSD_FIXED_STREAM_IQ);
    int rc = 0;
    rc |= expect_str("name", w->name, "I/Q stream");
    rc |= expect_str("a_name", w->a_name, "an I/Q stream");
    rc |= expect_str("a_input", w->a_input, "an I/Q stream input");
    rc |= expect_str("picker", w->picker, "the sending program");
    rc |= expect_str("channel", w->channel, "the channel the sending program streams");
    rc |= expect_str("cannot_retune", w->cannot_retune,
                     "An I/Q stream cannot retune: change the channel in the sending program.");
    rc |= expect_str("no_tuner", w->no_tuner,
                     "An I/Q stream has no tuner controls: adjust the radio in the sending program.");
    rc |= expect_str("tuner_advice", w->tuner_advice, "adjust the radio in the sending program");
    rc |= expect_str("freq_key", w->freq_key, "iq_freq");
    rc |= expect_str("record_advice", w->record_advice, "record it in the sending program instead");
    rc |= expect_str("record_hint", w->record_hint, "an SDR++ baseband WAV plays back with --iq-replay");
    rc |= expect_str("restarts", w->restarts, "the stream reconnects");
    rc |= expect_str("restarted", w->restarted, "reconnected");

    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "iqudp:0.0.0.0:7356:48k:cu8");
    rc |= expect_eq("opts words", opts->audio_in_dev, AUDIO_IN_RTL, dsd_opts_fixed_stream_words(opts) == w, 1);
    free(opts);
    return rc;
}

/* The IF audio input's words point at the receiver, whose own controls pick and tune its channel (issue #947). */
static int
test_if_audio_words(void) {
    const dsd_fixed_stream_words* w = dsd_fixed_stream_words_of(DSD_FIXED_STREAM_IF_AUDIO);
    int rc = 0;
    rc |= expect_str("name", w->name, "IF audio input");
    rc |= expect_str("a_name", w->a_name, "an IF audio input");
    rc |= expect_str("a_input", w->a_input, "an IF audio input");
    rc |= expect_str("picker", w->picker, "the receiver");
    rc |= expect_str("channel", w->channel, "the channel the receiver is tuned to");
    rc |= expect_str("cannot_retune", w->cannot_retune,
                     "An IF audio input cannot retune: tune the channel on the receiver.");
    rc |= expect_str("no_tuner", w->no_tuner, "An IF audio input has no tuner controls: adjust the receiver itself.");
    rc |= expect_str("tuner_advice", w->tuner_advice, "adjust the receiver itself");
    rc |= expect_str("freq_key", w->freq_key, "if_freq");
    rc |= expect_str("record_advice", w->record_advice, "record the receiver's IF output as a WAV instead");
    rc |= expect_str("record_hint", w->record_hint, "it plays back with --iq-replay FILE --iq-replay-if");
    rc |= expect_str("restarts", w->restarts, "the input reopens");
    rc |= expect_str("restarted", w->restarted, "reopened");
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    assert(opts != NULL);
    opts->audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "ifaudio:851M:Receiver");
    rc |= expect_eq("opts words", opts->audio_in_dev, AUDIO_IN_RTL, dsd_opts_fixed_stream_words(opts) == w, 1);
    free(opts);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_predicates_match_the_streams();
    rc |= test_null();
    rc |= test_iq_stream_words();
    rc |= test_if_audio_words();
    if (rc == 0) {
        printf("CORE_OPTS_FIXED_STREAM: OK\n");
    }
    return rc;
}
