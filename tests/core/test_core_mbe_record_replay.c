// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * A saved frame replays as it was decoded (issue #1127).
 *
 * mbelib-neo judges a frame by more than its parameter bits: the error counts, whether they came from soft decisions,
 * and, from 2.6.16, its soft frame decoders' verdict on a frame whose code words contradict too much of what was
 * received (MBE_PROCESS_FLAG_SOFT_REJECTED), which then plays as a lost frame whatever its counts are. A capture (-d)
 * record keeps all of it, so -r hands the synthesis what the live decode handed it.
 *
 * Each round trip here decodes a sequence of frames live with an attached capture, plays the capture back with -r's
 * own code, and compares the two frame by frame at the point where the vocoder hands its samples to the voice chain:
 * the samples, what the vocoder said they are, and its status marks. The sequences hold frames the decoders reject and
 * runs of them long enough to mute, and each trip is run once more with the records as an older capture holds them
 * (the marks taken away, or as .imb), which must then differ: without that, a round trip of frames that all simply
 * play would prove nothing. Two trips are controls the other way, where the older record already held all the live
 * decode had, and must replay the same: hard-decision NXDN (its decode is all in its counts) and P25 Phase 1 under
 * RC4 (the keystream leaves the synthesis no context).
 */

#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/voice_chain.h>
#include <mbelib-neo/mbelib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/audio/voice_chain_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/file_compat.h"
#include "test_support.h"

enum {
    TRACE_MAX = 320,      /* the most frames one trace holds */
    AMBE_RECORD_BYTES = 8 /* the error byte, six of the frame, its last bit under the marks */
};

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

static int
expect_int(const char* tag, long got, long want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %ld want %ld\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_true(const char* tag, int cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "%s: condition failed\n", tag);
        return 1;
    }
    return 0;
}

/* What the vocoder handed the voice chain, frame after frame, before the chain changed anything. */
typedef struct {
    int frames;
    float samples[TRACE_MAX][160];
    int media[TRACE_MAX];
    char status[TRACE_MAX][96];
} voice_trace;

typedef struct {
    voice_trace* trace;
    const dsd_state* state;
    int status_slot; /* whose status marks the frame's are: 0 dsd_state::err_str, 1 err_strR */
    int reseed;      /* -r plays a whole file in one call: seed the noise generator for the frame after each one */
    uint32_t seed;
} trace_tap;

static void
trace_observe(void* ctx, int slot, const float* frame, const dsd_voice_frame_info* info) {
    trace_tap* tap = (trace_tap*)ctx;
    voice_trace* t = tap->trace;
    (void)slot;
    if (t->frames < TRACE_MAX) {
        const char* status = tap->status_slot == 1 ? tap->state->err_strR : tap->state->err_str;
        DSD_MEMCPY(t->samples[t->frames], frame, sizeof(t->samples[0]));
        t->media[t->frames] = info != NULL ? (int)info->media : -1;
        DSD_SNPRINTF(t->status[t->frames], sizeof(t->status[0]), "%s", status);
    }
    t->frames++;
    if (tap->reseed) {
        mbe_setThreadRngSeed(tap->seed + (uint32_t)t->frames);
    }
}

/* Whether two frames of samples are the same, bit for bit: a replay calls the same synthesis with the same inputs
   as the live decode did, so it is the frame's own bytes that are compared, not values within a tolerance. */
static int
same_samples(const void* a, const void* b) {
    return memcmp(a, b, 160U * sizeof(float)) == 0;
}

static int
trace_count_status(const voice_trace* t, char mark) {
    int n = 0;
    for (int i = 0; i < t->frames && i < TRACE_MAX; i++) {
        n += strchr(t->status[i], mark) != NULL;
    }
    return n;
}

/* The first frame of @p t whose status carries @p mark, or -1. */
static int
trace_first_status(const voice_trace* t, char mark) {
    for (int i = 0; i < t->frames && i < TRACE_MAX; i++) {
        if (strchr(t->status[i], mark) != NULL) {
            return i;
        }
    }
    return -1;
}

/* How many frames of the two traces differ in samples, media or status; -1 when their lengths differ. */
static int
trace_frames_differing(const voice_trace* a, const voice_trace* b) {
    if (a->frames != b->frames || a->frames > TRACE_MAX) {
        return -1;
    }
    int n = 0;
    for (int i = 0; i < a->frames; i++) {
        n += !same_samples(a->samples[i], b->samples[i]) || a->media[i] != b->media[i]
             || strcmp(a->status[i], b->status[i]) != 0;
    }
    return n;
}

static int
expect_traces_equal(const char* tag, const voice_trace* got, const voice_trace* want) {
    char label[160];
    int rc = 0;
    DSD_SNPRINTF(label, sizeof(label), "%s: frames replayed", tag);
    rc |= expect_int(label, got->frames, want->frames);
    if (rc || got->frames > TRACE_MAX) {
        return 1;
    }
    for (int i = 0; i < got->frames; i++) {
        if (strcmp(got->status[i], want->status[i]) != 0) {
            DSD_FPRINTF(stderr, "%s: frame %d status replayed '%s', live '%s'\n", tag, i, got->status[i],
                        want->status[i]);
            rc = 1;
        }
        if (got->media[i] != want->media[i]) {
            DSD_FPRINTF(stderr, "%s: frame %d media replayed %d, live %d\n", tag, i, got->media[i], want->media[i]);
            rc = 1;
        }
        if (!same_samples(got->samples[i], want->samples[i])) {
            DSD_FPRINTF(stderr, "%s: frame %d samples differ from the live decode\n", tag, i);
            rc = 1;
        }
    }
    return rc;
}

/* The chain passes the frame through: a fixed gain of 1 and no high-pass, so nothing in it depends on history. */
static void
pass_through_voice_chain(dsd_opts* opts) {
    opts->audio_gain = -1.0f;
    opts->audio_gainR = -1.0f;
    opts->use_hpf_d = 0;
}

typedef struct {
    mbe_parms cur;
    mbe_parms prev;
    mbe_parms prev_enhanced;
    mbe_parms cur2;
    mbe_parms prev2;
    mbe_parms prev_enhanced2;
    short out_l[100 + (160 * 256)];
    short out_r[100 + (160 * 256)];
} vocoder_storage;

static void
init_vocoder_state(dsd_state* state, vocoder_storage* v) {
    dsd_state_ext_free_all(state);
    DSD_MEMSET(state, 0, sizeof(*state));
    mbe_initMbeParms(&v->cur, &v->prev, &v->prev_enhanced);
    mbe_initMbeParms(&v->cur2, &v->prev2, &v->prev_enhanced2);
    state->cur_mp = &v->cur;
    state->prev_mp = &v->prev;
    state->prev_mp_enhanced = &v->prev_enhanced;
    state->cur_mp2 = &v->cur2;
    state->prev_mp2 = &v->prev2;
    state->prev_mp_enhanced2 = &v->prev_enhanced2;
    state->audio_out_buf = v->out_l;
    state->audio_out_buf_p = v->out_l + 100;
    state->audio_out_bufR = v->out_r;
    state->audio_out_buf_pR = v->out_r + 100;
}

/* ---- The frames ------------------------------------------------------------------------------------------------- */

typedef struct {
    char hard[4][24];
    dsd_vocoder_soft_bit soft[4][24];
} ambe_frame;

static uint32_t
lcg_next(uint32_t* rng) {
    *rng = (*rng * 1664525U) + 1013904223U;
    return *rng;
}

static void
frame_confidence(ambe_frame* f, uint8_t reliability) {
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            f->soft[row][bit].bit = (uint8_t)f->hard[row][bit];
            f->soft[row][bit].reliability = reliability;
        }
    }
}

/* Random bits at random confidence: what a channel with no signal hands the decoder. */
static void
frame_random(ambe_frame* f, uint32_t* rng) {
    for (int row = 0; row < 4; row++) {
        for (int bit = 0; bit < 24; bit++) {
            const uint32_t r = lcg_next(rng);
            f->hard[row][bit] = (char)((r >> 31) & 1U);
            f->soft[row][bit].bit = (uint8_t)f->hard[row][bit];
            f->soft[row][bit].reliability = (uint8_t)(1U + ((r >> 8) % 255U));
        }
    }
}

static void
voice_params(char ambe_d[49], int variant) {
    for (int i = 0; i < 49; i++) {
        ambe_d[i] = (char)((((i * 7) + variant) % 3) == 1);
    }
    ambe_d[0] = 0;
}

/* A clean voice frame of the codec: D-STAR's AMBE 2400 or the rate-33 AMBE 2450. */
static int
frame_voice(ambe_frame* f, int dstar, int variant) {
    char ambe_d[49];
    voice_params(ambe_d, variant);
    DSD_MEMSET(f, 0, sizeof(*f));
    const int ret =
        dstar ? mbe_encodeAmbe3600x2400Frame(ambe_d, f->hard) : mbe_encodeAmbe3600x2450Frame(ambe_d, f->hard);
    frame_confidence(f, 200U);
    return ret < 0;
}

/* Four of the eight cells in which a C0 word differs from its neighbour through the top data bit (cells 0, 2, 4, 5,
   6, 10, 11 and 23, in either codec). With one confidence in every cell the received word is as near the one word as
   the other and C1 cannot choose between them: the soft decoders reject the frame, whatever that confidence is. For
   the hard D-STAR decoder the word is uncorrectable (four errors); the hard rate-33 decoder counts four C0 errors,
   which repeat the frame by its count. */
static void
frame_tie_c0(ambe_frame* f) {
    static const int cells[4] = {0, 2, 4, 5};
    for (int i = 0; i < 4; i++) {
        f->hard[0][cells[i]] ^= 1;
        f->soft[0][cells[i]].bit ^= 1U;
    }
}

/* Three errors in each code word at full confidence: the code corrects them, and the hard decoders play the frame;
   the soft decoders do not trust words that far from what was received. */
static void
frame_three_each(ambe_frame* f) {
    static const int c0[3] = {7, 15, 20};
    static const int c1[3] = {3, 9, 17};
    for (int i = 0; i < 3; i++) {
        f->hard[0][c0[i]] ^= 1;
        f->hard[1][c1[i]] ^= 1;
    }
    frame_confidence(f, 255U);
}

/* A D-STAR tone frame (tone index 18) with four C0 errors in cells of low confidence: the soft decoder recovers it at
   no counted cost and trusts it, so the tone plays; the hard decoder calls its C0 word uncorrectable. */
static int
frame_dstar_weak_tone(ambe_frame* f) {
    char ambe_d[49] = {0};
    for (int i = 0; i < 6; i++) {
        ambe_d[i] = 1;
    }
    ambe_d[8] = 1;
    ambe_d[9] = 1;
    ambe_d[10] = 1;
    for (int i = 12; i < 16; i++) {
        ambe_d[i] = 1;
    }
    DSD_MEMSET(f, 0, sizeof(*f));
    const int ret = mbe_encodeAmbe3600x2400Frame(ambe_d, f->hard);
    for (int bit = 0; bit < 4; bit++) {
        f->hard[0][bit] ^= 1;
    }
    frame_confidence(f, 200U);
    for (int bit = 0; bit < 4; bit++) {
        f->soft[0][bit].reliability = 8U;
    }
    return ret < 0;
}

enum {
    SEQ_RANDOM_FIRST = 1,
    SEQ_RANDOM_LAST = 6,
    SEQ_TONE = 7,
    SEQ_TIED_FIRST = 8,
    SEQ_TIED_LAST = 13,
    SEQ_THREE_FIRST = 17,
    SEQ_THREE_LAST = 22,
    SEQ_FRAMES = 27
};

/* Frame @p index of the damaged sequence, for the voice @p variant a slot carries: a clean frame, random frames, (for
   D-STAR) the weak tone, six frames tied in C0, clean frames, six with three errors a word, clean frames. Both runs of
   six pass the repeat limit (the 4th repeat in a row mutes), and the frames after each say whether the decoder comes
   out of it as it did live. */
static int
sequence_frame(ambe_frame* f, int dstar, int variant, int index, uint32_t* rng) {
    if (index >= SEQ_RANDOM_FIRST && index <= SEQ_RANDOM_LAST) {
        frame_random(f, rng);
        return 0;
    }
    if (dstar && index == SEQ_TONE) {
        return frame_dstar_weak_tone(f);
    }
    int rc = frame_voice(f, dstar, variant + index);
    if (index >= SEQ_TIED_FIRST && index <= SEQ_TIED_LAST) {
        frame_tie_c0(f);
    } else if (index >= SEQ_THREE_FIRST && index <= SEQ_THREE_LAST) {
        frame_three_each(f);
    }
    return rc;
}

/* ---- Live decode with an attached capture, and its replay ------------------------------------------------------- */

typedef struct {
    const char* tag;
    int synctype;
    dsd_voice_protocol protocol;
    int dstar;     /* the codec is AMBE 2400 */
    int slots;     /* 1, or 2: a TDMA pair decoded in turn, one capture each */
    int soft;      /* decoded from soft decisions */
    int scrambled; /* NXDN Scramble (cipher 1) with a key: the frame's bits change after the channel decode */
    const char* cookie;
} trip_case;

typedef struct {
    unsigned char bytes[SEQ_FRAMES * AMBE_RECORD_BYTES];
    size_t len;
} capture_bytes;

static dsd_opts g_opts;
static dsd_state g_state;
static vocoder_storage g_storage;
/* The observer's context: file-scope, since the voice chain keeps its address until the observer is removed. */
static trace_tap g_tap;

/* The seed of the noise generator for frame @p index of @p slot, the same live and on replay. */
static uint32_t
frame_seed(int slot, int index) {
    return 0x51270000U + ((uint32_t)slot << 12) + (uint32_t)index;
}

static int
live_decode(const trip_case* c, voice_trace live[2], capture_bytes caps[2]) {
    temp_stream streams[2] = {{NULL, {0}}, {NULL, {0}}};
    FILE* out[2] = {temp_stream_open(&streams[0], "mbe_capture_slot1"),
                    c->slots == 2 ? temp_stream_open(&streams[1], "mbe_capture_slot2") : NULL};
    if (!out[0] || (c->slots == 2 && !out[1])) {
        temp_stream_close(&streams[0]);
        temp_stream_close(&streams[1]);
        return 1;
    }
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    pass_through_voice_chain(&g_opts);
    g_opts.floating_point = 1;
    g_opts.slot1_on = 1;
    g_opts.slot2_on = 1;
    g_opts.dmr_stereo = c->slots == 2 ? 1 : 0;
    g_opts.dmr_mute_encL = 1;
    g_opts.dmr_mute_encR = 1;
    g_opts.mbe_out_f = out[0];
    g_opts.mbe_out_fR = out[1];
    init_vocoder_state(&g_state, &g_storage);
    g_state.synctype = c->synctype;
    g_state.lastsynctype = c->synctype;
    g_state.dmr_stereo = g_opts.dmr_stereo;
    for (int slot = 0; slot < 2; slot++) {
        /* P25 Phase 2: a clear call its decode gate admits, on a system whose identity is known. */
        g_state.p25_crypto_state[slot] = DSD_P25_CRYPTO_CLEAR;
        g_state.p25_p2_audio_allowed[slot] = 1;
    }
    g_state.p2_wacn = 0xBEE00;
    g_state.p2_sysid = 0x123;
    g_state.p2_cc = 0x456;
    if (c->scrambled) {
        g_state.nxdn_cipher_type = 0x01;
        g_state.R = 0x12345ULL;
    }

    int rc = 0;
    uint32_t rng[2] = {0x5990U, 0x1127U};
    g_tap = (trace_tap){NULL, &g_state, 0, 0, 0U};
    dsd_voice_chain_set_observer_for_test(trace_observe, &g_tap);
    for (int index = 0; index < SEQ_FRAMES; index++) {
        for (int slot = 0; slot < c->slots; slot++) {
            ambe_frame f;
            rc |= sequence_frame(&f, c->dstar, 1 + (slot * 5), index, &rng[slot]);
            g_state.currentslot = slot;
            g_tap.trace = &live[slot];
            g_tap.status_slot = slot;
            mbe_setThreadRngSeed(frame_seed(slot, index));
            if (c->soft) {
                processMbeFrameSoft(&g_opts, &g_state, c->protocol, NULL, f.soft, NULL);
            } else {
                processMbeFrame(&g_opts, &g_state, c->protocol, NULL, f.hard, NULL);
            }
        }
    }
    dsd_voice_chain_set_observer_for_test(NULL, NULL);

    for (int slot = 0; slot < c->slots; slot++) {
        caps[slot].len = 0U;
        if (fflush(out[slot]) == 0 && fseek(out[slot], 0, SEEK_SET) == 0) {
            caps[slot].len = fread(caps[slot].bytes, 1U, sizeof(caps[slot].bytes), out[slot]);
        }
        temp_stream_close(&streams[slot]);
    }
    g_opts.mbe_out_f = NULL;
    g_opts.mbe_out_fR = NULL;
    dsd_state_ext_free_all(&g_state);
    return rc;
}

/* Plays @p len bytes of records behind @p cookie with -r's code into @p replayed, seeded as @p slot was live. */
static int
replay_records(const char* cookie, const unsigned char* records, size_t len, int slot, voice_trace* replayed) {
    char path[DSD_TEST_PATH_MAX];
    const int fd = dsd_test_mkstemp(path, sizeof(path), "mbe_record_replay");
    if (fd < 0) {
        return 1;
    }
    FILE* f = dsd_test_fdopen(fd, "wb");
    if (!f) {
        dsd_close(fd);
        (void)remove(path);
        return 1;
    }
    int rc = fwrite(cookie, 1U, 4U, f) == 4U ? 0 : 1;
    rc |= fwrite(records, 1U, len, f) == len ? 0 : 1;
    rc |= fclose(f) != 0;

    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    pass_through_voice_chain(&g_opts);
    g_opts.floating_point = 1;
    g_opts.audio_out_type = 9; /* -o null: what is decoded is checked, not when */
    init_vocoder_state(&g_state, &g_storage);
    g_state.optind = 1;
    DSD_MEMSET(replayed, 0, sizeof(*replayed));
    g_tap = (trace_tap){replayed, &g_state, 0, 1, frame_seed(slot, 0)};
    dsd_voice_chain_set_observer_for_test(trace_observe, &g_tap);
    mbe_setThreadRngSeed(frame_seed(slot, 0));
    char program[] = "dsd-neo";
    char* argv[] = {program, path};
    playMbeFiles(&g_opts, &g_state, 2, argv);
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    dsd_state_ext_free_all(&g_state);
    (void)remove(path);
    return rc;
}

static int
count_marks(const capture_bytes* cap, unsigned mark) {
    int n = 0;
    for (size_t i = 0; (i + 1U) * AMBE_RECORD_BYTES <= cap->len; i++) {
        n += (cap->bytes[(i * AMBE_RECORD_BYTES) + 7U] & mark) != 0U;
    }
    return n;
}

/* One case there and back, each slot's capture against that slot's live decode. */
static int
run_trip(const trip_case* c) {
    static voice_trace live[2];
    static voice_trace replayed;
    static capture_bytes caps[2];
    char label[160];
    DSD_MEMSET(live, 0, sizeof(live));
    int rc = live_decode(c, live, caps);
    DSD_SNPRINTF(label, sizeof(label), "%s: fixtures", c->tag);
    rc |= expect_int(label, rc, 0);

    for (int slot = 0; slot < c->slots; slot++) {
        char tag[96];
        DSD_SNPRINTF(tag, sizeof(tag), "%s slot %d", c->tag, slot + 1);
        DSD_SNPRINTF(label, sizeof(label), "%s: every frame reached the voice chain", tag);
        rc |= expect_int(label, live[slot].frames, SEQ_FRAMES);
        DSD_SNPRINTF(label, sizeof(label), "%s: every frame was captured", tag);
        rc |= expect_int(label, (long)caps[slot].len, (long)SEQ_FRAMES * AMBE_RECORD_BYTES);

        /* What the records say of the decode. */
        DSD_SNPRINTF(label, sizeof(label), "%s: every record is marked", tag);
        rc |= expect_int(label, count_marks(&caps[slot], DSD_MBE_AMB_TAIL_MARKED), SEQ_FRAMES);
        DSD_SNPRINTF(label, sizeof(label), "%s: records say how they were decoded", tag);
        rc |= expect_int(label, count_marks(&caps[slot], DSD_MBE_AMB_TAIL_SOFT), c->soft ? SEQ_FRAMES : 0);
        const int rejected = count_marks(&caps[slot], DSD_MBE_AMB_TAIL_REJECTED);
        DSD_SNPRINTF(label, sizeof(label), "%s: rejected frames are marked (%d)", tag, rejected);
        if (c->soft) {
            /* The six tied frames and the six with three errors a word at least; random frames add their own. */
            rc |= expect_true(label, rejected >= 12);
        } else if (c->dstar) {
            /* The hard D-STAR decoder's verdict: four errors in C0 (the tone, the six tied frames). */
            rc |= expect_true(label, rejected >= 7);
        } else {
            /* The hard rate-33 decoder has no verdict of its own: its four C0 errors are in the count. */
            rc |= expect_int(label, rejected, 0);
        }
        DSD_SNPRINTF(label, sizeof(label), "%s: the live decode repeated frames", tag);
        rc |= expect_true(label, trace_count_status(&live[slot], 'R') >= 6);
        DSD_SNPRINTF(label, sizeof(label), "%s: the live decode reached a mute", tag);
        rc |= expect_true(label, trace_count_status(&live[slot], 'M') >= 1);

        /* The replay is the live decode. */
        rc |= replay_records(c->cookie, caps[slot].bytes, caps[slot].len, slot, &replayed);
        rc |= expect_traces_equal(tag, &replayed, &live[slot]);

        /* The same records as a capture without the marks keeps them: wherever a frame was rejected by more than its
           counts say, the replay plays it as decoded. (The hard rate-33 decode is all in its counts.) */
        capture_bytes bare = caps[slot];
        for (size_t i = 0; (i + 1U) * AMBE_RECORD_BYTES <= bare.len; i++) {
            bare.bytes[(i * AMBE_RECORD_BYTES) + 7U] &= (unsigned char)DSD_MBE_AMB_TAIL_BIT;
        }
        rc |= replay_records(c->cookie, bare.bytes, bare.len, slot, &replayed);
        const int differing = trace_frames_differing(&replayed, &live[slot]);
        DSD_SNPRINTF(label, sizeof(label), "%s: without the marks %d frames differ", tag, differing);
        if (c->soft || c->dstar) {
            rc |= expect_true(label, differing >= 6);
        } else {
            rc |= expect_int(label, differing, 0);
        }
    }
    return rc;
}

static int
test_round_trips(void) {
    static const trip_case cases[] = {
        {"D-STAR soft", DSD_SYNC_DSTAR_VOICE_POS, DSD_VOICE_PROTOCOL_DSTAR, 1, 1, 1, 0, ".dmb"},
        {"D-STAR hard", DSD_SYNC_DSTAR_VOICE_POS, DSD_VOICE_PROTOCOL_DSTAR, 1, 1, 0, 0, ".dmb"},
        {"NXDN soft", DSD_SYNC_NXDN_POS, DSD_VOICE_PROTOCOL_NXDN, 0, 1, 1, 0, ".amb"},
        {"NXDN hard", DSD_SYNC_NXDN_POS, DSD_VOICE_PROTOCOL_NXDN, 0, 1, 0, 0, ".amb"},
        {"NXDN soft, scrambled", DSD_SYNC_NXDN_POS, DSD_VOICE_PROTOCOL_NXDN, 0, 1, 1, 1, ".amb"},
        {"P25 Phase 2 soft", DSD_SYNC_P25P2_POS, DSD_VOICE_PROTOCOL_P25P2, 0, 2, 1, 0, ".amb"},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rc |= run_trip(&cases[i]);
    }
    return rc;
}

/* ---- Records by hand: what each mark does on replay, and what an unmarked record still does --------------------- */

static void
pack_record(unsigned char rec[AMBE_RECORD_BYTES], unsigned char err, const char bits[49], unsigned tail_marks) {
    DSD_MEMSET(rec, 0, AMBE_RECORD_BYTES);
    rec[0] = err;
    for (int i = 0; i < 48; i++) {
        rec[1 + (i / 8)] |= (unsigned char)((bits[i] & 1) << (7 - (i % 8)));
    }
    rec[7] = (unsigned char)(((unsigned)bits[48] & DSD_MBE_AMB_TAIL_BIT) | tail_marks);
}

/* @p count copies of one record replayed. */
static int
replay_repeated(const char* cookie, const unsigned char rec[AMBE_RECORD_BYTES], int count, voice_trace* replayed) {
    static unsigned char file[TRACE_MAX * AMBE_RECORD_BYTES];
    if (count > TRACE_MAX) {
        return 1;
    }
    for (int i = 0; i < count; i++) {
        DSD_MEMCPY(&file[(size_t)i * AMBE_RECORD_BYTES], rec, AMBE_RECORD_BYTES);
    }
    return replay_records(cookie, file, (size_t)count * AMBE_RECORD_BYTES, 0, replayed);
}

/* The marks of a record's last byte, one at a time, on a clean voice frame of each codec. */
static int
test_tail_marks_on_replay(void) {
    static voice_trace t;

    static const struct {
        const char* tag;
        unsigned marks;
        int lost; /* the frame plays as a lost one */
    } cases[] = {
        {"unmarked", 0U, 0},
        {"marked hard", DSD_MBE_AMB_TAIL_MARKED, 0},
        {"marked soft", DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT, 0},
        {"marked soft, rejected", DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT | DSD_MBE_AMB_TAIL_REJECTED, 1},
        {"marked hard, rejected", DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_REJECTED, 1},
        /* The two marks count only behind DSD_MBE_AMB_TAIL_MARKED. */
        {"rejected bit without the marker", DSD_MBE_AMB_TAIL_REJECTED, 0},
        {"soft and rejected bits without the marker", DSD_MBE_AMB_TAIL_SOFT | DSD_MBE_AMB_TAIL_REJECTED, 0},
        /* Bits 4 to 1 are not read, with the marker or without it. */
        {"reserved bits", 0x1EU, 0},
        {"marked, reserved bits", DSD_MBE_AMB_TAIL_MARKED | 0x1EU, 0},
        {"marked soft and rejected, reserved bits",
         DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT | DSD_MBE_AMB_TAIL_REJECTED | 0x1EU, 1},
    };

    int rc = 0;
    for (int dstar = 0; dstar < 2; dstar++) {
        char bits[49];
        voice_params(bits, 2);
        bits[48] = 1;
        /* An .amb error byte with C0 context and no errors; a .dmb one with none. */
        const unsigned char err = dstar ? 0U : (unsigned char)DSD_MBE_AMB_ERR_FLAG;
        static voice_trace plain;
        unsigned char rec[AMBE_RECORD_BYTES];
        pack_record(rec, err, bits, 0U);
        rc |= replay_repeated(dstar ? ".dmb" : ".amb", rec, 2, &plain);
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            char label[160];
            pack_record(rec, err, bits, cases[i].marks);
            rc |= replay_repeated(dstar ? ".dmb" : ".amb", rec, 2, &t);
            DSD_SNPRINTF(label, sizeof(label), "%s %s: frames", dstar ? ".dmb" : ".amb", cases[i].tag);
            rc |= expect_int(label, t.frames, 2);
            DSD_SNPRINTF(label, sizeof(label), "%s %s: plays as a lost frame", dstar ? ".dmb" : ".amb", cases[i].tag);
            rc |= expect_int(label, strchr(t.status[1], 'R') != NULL, cases[i].lost);
            rc |= expect_int(label, t.media[1] == (int)DSD_VOICE_MEDIA_CONCEALED, cases[i].lost);
            if (!cases[i].lost) {
                /* The frame's last bit is read under the marks: the frame plays as the unmarked record does. */
                DSD_SNPRINTF(label, sizeof(label), "%s %s: plays the frame", dstar ? ".dmb" : ".amb", cases[i].tag);
                rc |= expect_int(label, trace_frames_differing(&t, &plain), 0);
            }
        }
    }
    return rc;
}

/* AMBE 2400 mutes on its error level only when the frame was decoded from hard decisions: six errors a frame pass the
   level of 510 after some three seconds. A record marked hard replays that; one marked soft never mutes, as live
   D-STAR voice does not; and a record without the marks plays as soft input, as it always has. */
static int
test_dmb_error_level_follows_the_mark(void) {
    static voice_trace t;
    char bits[49];
    for (int i = 0; i < 49; i++) {
        bits[i] = (char)(((i * 7) + 3) & 1);
    }
    unsigned char rec[AMBE_RECORD_BYTES];
    int rc = 0;

    pack_record(rec, 6U, bits, DSD_MBE_AMB_TAIL_MARKED);
    rc |= replay_repeated(".dmb", rec, 300, &t);
    rc |= expect_int("dmb marked hard: frames", t.frames, 300);
    const int first_mute = trace_first_status(&t, 'M');
    if (first_mute < 150 || first_mute > 230) {
        DSD_FPRINTF(stderr, "dmb marked hard: first mute at frame %d, want one near 189\n", first_mute);
        rc = 1;
    }

    pack_record(rec, 6U, bits, DSD_MBE_AMB_TAIL_MARKED | DSD_MBE_AMB_TAIL_SOFT);
    rc |= replay_repeated(".dmb", rec, 300, &t);
    rc |= expect_int("dmb marked soft: frames", t.frames, 300);
    rc |= expect_int("dmb marked soft: never mutes", trace_count_status(&t, 'M'), 0);

    pack_record(rec, 6U, bits, 0U);
    rc |= replay_repeated(".dmb", rec, 300, &t);
    rc |= expect_int("dmb unmarked: frames", t.frames, 300);
    rc |= expect_int("dmb unmarked: never mutes", trace_count_status(&t, 'M'), 0);
    return rc;
}

/* A rate-33 frame the soft decoder rejected with nothing in its counts to say so: zero parameters, every cell at a
   confidence of 8, and four cells of C0 changed that leave the word level with its neighbour. Its record is the only
   thing that tells the replay, and the same cells one place over are a frame the decoder trusts. */
static int
test_rejected_frame_with_no_counted_error(void) {
    int rc = 0;
    for (int tied = 0; tied < 2; tied++) {
        static const int tie_cells[4] = {0, 2, 4, 5};
        static const int other_cells[4] = {0, 1, 2, 3};
        const int* cells = tied ? tie_cells : other_cells;
        char ambe_d[49] = {0};
        char fr[4][24];
        mbe_soft_bit soft[4][24];
        mbe_process_result result;
        rc |= expect_true("rate 33 zero frame encodes", mbe_encodeAmbe3600x2450Frame(ambe_d, fr) >= 0);
        for (int i = 0; i < 4; i++) {
            fr[0][cells[i]] ^= 1;
        }
        for (int row = 0; row < 4; row++) {
            for (int bit = 0; bit < 24; bit++) {
                soft[row][bit].bit = (uint8_t)fr[row][bit];
                soft[row][bit].reliability = 8U;
            }
        }
        rc |= expect_true("rate 33 soft frame decodes",
                          mbe_decodeAmbe3600x2450SoftFrame((const mbe_soft_bit(*)[24])soft, ambe_d, &result) >= 0);
        rc |= expect_int("rate 33 weak cells cost nothing", result.total_errors, 0);
        rc |= expect_int("rate 33 tied word is rejected", (result.flags & MBE_PROCESS_FLAG_SOFT_REJECTED) != 0U, tied);
    }
    return rc;
}

/* ---- IMBE: P25 Phase 1, YSF full rate and ProVoice -------------------------------------------------------------- */

enum {
    IMBE_RECORD_BYTES = 13, /* the total, eleven of the frame, the context byte */
    IMBE_SEQ_FRAMES = 30
};

/* One frame of either IMBE framing: P25's 8 words of 23 cells, or ProVoice's 7 of 24. */
typedef struct {
    char p25[8][23];
    dsd_vocoder_soft_bit p25_soft[8][23];
    char pv[7][24];
    dsd_vocoder_soft_bit pv_soft[7][24];
} imbe_frame;

static void
imbe_confidence(imbe_frame* f, uint8_t reliability) {
    for (int row = 0; row < 8; row++) {
        for (int bit = 0; bit < 23; bit++) {
            f->p25_soft[row][bit].bit = (uint8_t)f->p25[row][bit];
            f->p25_soft[row][bit].reliability = reliability;
        }
    }
    for (int row = 0; row < 7; row++) {
        for (int bit = 0; bit < 24; bit++) {
            f->pv_soft[row][bit].bit = (uint8_t)f->pv[row][bit];
            f->pv_soft[row][bit].reliability = reliability;
        }
    }
}

/* A clean P25 voice frame: parameter bits of a pitch in range, through mbelib-neo's own frame encoder. */
static int
imbe_p25_voice(imbe_frame* f, int variant) {
    char imbe_d[88];
    uint32_t rng = 0x4400U + (uint32_t)variant;
    for (int i = 0; i < 88; i++) {
        imbe_d[i] = (char)((lcg_next(&rng) >> 30) & 1U);
    }
    imbe_d[0] = 0;
    DSD_MEMSET(f, 0, sizeof(*f));
    const int ret = mbe_encodeImbe7200x4400Frame(imbe_d, f->p25);
    imbe_confidence(f, 200U);
    return ret < 0;
}

/* A clean ProVoice frame (issue #588): with C0 zero the PN sequence is fixed and the demodulator is an XOR with it, so
   mbelib-neo's own demodulator applied to the wanted code words gives the frame to send. C1 to C3 carry the all-ones
   Golay word, and the uncoded last word a pattern that @p variant moves. */
static int
imbe_provoice_voice(imbe_frame* f, int variant) {
    DSD_MEMSET(f, 0, sizeof(*f));
    for (int bit = 1; bit < 24; bit++) {
        f->pv[1][bit] = 1;
    }
    for (int row = 2; row < 4; row++) {
        for (int bit = 0; bit < 23; bit++) {
            f->pv[row][bit] = 1;
        }
    }
    const int ret = mbe_demodulateImbe7100x4400Data(f->pv);
    for (int bit = 0; bit < 23; bit++) {
        f->pv[6][bit] = (char)(((bit + variant) % 3) == 1);
    }
    imbe_confidence(f, 200U);
    return ret < 0;
}

/* @p count cells of word @p row changed, from cell @p first on, in either framing. */
static void
imbe_flip(imbe_frame* f, int row, int first, int count) {
    for (int i = 0; i < count; i++) {
        f->p25[row][first + i] ^= 1;
        f->p25_soft[row][first + i].bit ^= 1U;
        if (row < 7) {
            f->pv[row][first + i] ^= 1;
            f->pv_soft[row][first + i].bit ^= 1U;
        }
    }
}

/* A P25 frame of zero parameters with 56 data cells changed at a confidence of 2 beside parity cells at 254: eleven in
   each of the four Golay words and four in each of the three Hamming words. The soft decoder gives the frame back
   whole and counts every changed bit, 11 of them in C0: a total no hard decode reaches, which a record has to keep
   whole for the error rate that mutes. */
static int
imbe_p25_many_weak_cells(imbe_frame* f) {
    char zero[88] = {0};
    DSD_MEMSET(f, 0, sizeof(*f));
    /* Zero parameters are all-zero code words, so the encoder's frame is the modulation sequence itself. */
    const int ret = mbe_encodeImbe7200x4400Frame(zero, f->p25);
    imbe_confidence(f, 254U);
    for (int row = 0; row < 7; row++) {
        const int first = row < 4 ? 11 : 0;
        const int count = row < 4 ? 11 : 4;
        for (int i = 0; i < count; i++) {
            f->p25[row][first + i] ^= 1;
            f->p25_soft[row][first + i].bit ^= 1U;
            f->p25_soft[row][first + i].reliability = 2U;
        }
    }
    return ret < 0;
}

typedef struct {
    const char* tag;
    int synctype;
    dsd_voice_protocol protocol;
    int provoice; /* IMBE 7100x4400 frames */
    int soft;
    int rc4; /* P25 RC4 with a key: the keystream changes the frame's bits after the channel decode */
} imbe_trip_case;

/* Frame @p index of the IMBE sequence. Frames 1 to 4: two errors in each of three words, six in all and none in C0,
   which the live decode plays and a replay by the total alone repeats. 5 and 6: noise. 9 to 14: three errors in C0 and
   eight more, which repeat by TIA-102.BABA's rule and reach the mute. 18: an error in C4, which only the context
   tells from one elsewhere. 21 to 26, P25 soft: the 56 weak cells; otherwise the repeated frames again. */
static int
imbe_sequence_frame(imbe_frame* f, const imbe_trip_case* c, int index, uint32_t* rng) {
    if (index == 5 || index == 6) {
        DSD_MEMSET(f, 0, sizeof(*f));
        for (int i = 0; i < 8 * 23; i++) {
            const uint32_t r = lcg_next(rng);
            f->p25[i / 23][i % 23] = (char)((r >> 31) & 1U);
            f->p25_soft[i / 23][i % 23].bit = (uint8_t)f->p25[i / 23][i % 23];
            f->p25_soft[i / 23][i % 23].reliability = (uint8_t)(1U + ((r >> 8) % 255U));
        }
        for (int i = 0; i < 7 * 24; i++) {
            const uint32_t r = lcg_next(rng);
            f->pv[i / 24][i % 24] = (char)((r >> 31) & 1U);
            f->pv_soft[i / 24][i % 24].bit = (uint8_t)f->pv[i / 24][i % 24];
            f->pv_soft[i / 24][i % 24].reliability = (uint8_t)(1U + ((r >> 8) % 255U));
        }
        return 0;
    }
    const int weak_run = index >= 21 && index <= 26;
    if (weak_run && c->soft && !c->provoice) {
        return imbe_p25_many_weak_cells(f);
    }
    const int rc = c->provoice ? imbe_provoice_voice(f, index) : imbe_p25_voice(f, index);
    /* Cells 11 and up of a Golay word are its data bits, the ones the decoders count. */
    if (index >= 1 && index <= 4) {
        imbe_flip(f, 1, 12, 2);
        imbe_flip(f, 2, 15, 2);
        imbe_flip(f, 3, 18, 2);
    } else if ((index >= 9 && index <= 14) || weak_run) {
        imbe_flip(f, 0, 12, 3);
        imbe_flip(f, 1, 14, 3);
        imbe_flip(f, 2, 17, 3);
        imbe_flip(f, 3, 20, 2);
    } else if (index == 18) {
        imbe_flip(f, 4, 6, 1);
        imbe_flip(f, 1, 12, 2);
        imbe_flip(f, 2, 15, 2);
    }
    return rc;
}

static int
live_decode_imbe(const imbe_trip_case* c, voice_trace* live, unsigned char* cap, size_t cap_size, size_t* cap_len) {
    temp_stream stream;
    FILE* out = temp_stream_open(&stream, "mbe_capture_imbe");
    if (!out) {
        return 1;
    }
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    pass_through_voice_chain(&g_opts);
    g_opts.floating_point = 1;
    g_opts.slot1_on = 1;
    g_opts.slot2_on = 1;
    g_opts.dmr_mute_encL = 1;
    g_opts.dmr_mute_encR = 1;
    g_opts.mbe_out_f = out;
    init_vocoder_state(&g_state, &g_storage);
    g_state.synctype = c->synctype;
    g_state.lastsynctype = c->synctype;
    g_state.p25_crypto_state[0] = DSD_P25_CRYPTO_CLEAR;
    if (c->rc4) {
        g_state.payload_algid = 0xAA;
        g_state.R = 0x0102030405ULL;
        g_state.payload_miP = 0x1122334455667788ULL;
        g_state.p25_crypto_state[0] = DSD_P25_CRYPTO_DECRYPTABLE;
    }

    int rc = 0;
    uint32_t rng = 0x7100U;
    g_tap = (trace_tap){live, &g_state, 0, 0, 0U};
    dsd_voice_chain_set_observer_for_test(trace_observe, &g_tap);
    for (int index = 0; index < IMBE_SEQ_FRAMES; index++) {
        static imbe_frame f;
        rc |= imbe_sequence_frame(&f, c, index, &rng);
        /* YSF full rate decodes each frame through the P25 Phase 1 decoder, as ysf.c sets it. */
        g_state.synctype = c->synctype;
        mbe_setThreadRngSeed(frame_seed(0, index));
        if (c->provoice) {
            if (c->soft) {
                processMbeFrameSoft(&g_opts, &g_state, c->protocol, NULL, NULL, f.pv_soft);
            } else {
                processMbeFrame(&g_opts, &g_state, c->protocol, NULL, NULL, f.pv);
            }
        } else if (c->soft) {
            processMbeFrameSoft(&g_opts, &g_state, c->protocol, f.p25_soft, NULL, NULL);
        } else {
            processMbeFrame(&g_opts, &g_state, c->protocol, f.p25, NULL, NULL);
        }
    }
    dsd_voice_chain_set_observer_for_test(NULL, NULL);
    *cap_len = 0U;
    if (fflush(out) == 0 && fseek(out, 0, SEEK_SET) == 0) {
        *cap_len = fread(cap, 1U, cap_size, out);
    }
    temp_stream_close(&stream);
    g_opts.mbe_out_f = NULL;
    dsd_state_ext_free_all(&g_state);
    return rc;
}

/* Record @p index of a capture's bytes. */
static const unsigned char*
imbe_record_at(const unsigned char* cap, size_t index) {
    return cap + (index * (size_t)IMBE_RECORD_BYTES);
}

static int
count_context(const unsigned char* cap, size_t len, unsigned bit) {
    int n = 0;
    for (size_t i = 0; (i + 1U) * IMBE_RECORD_BYTES <= len; i++) {
        n += (cap[(i * IMBE_RECORD_BYTES) + 12U] & bit) != 0U;
    }
    return n;
}

static int
run_imbe_trip(const imbe_trip_case* c) {
    static voice_trace live;
    static voice_trace replayed;
    static unsigned char cap[IMBE_SEQ_FRAMES * IMBE_RECORD_BYTES];
    static unsigned char legacy[IMBE_SEQ_FRAMES * 12];
    size_t len = 0U;
    char label[160];
    DSD_MEMSET(&live, 0, sizeof(live));
    int rc = live_decode_imbe(c, &live, cap, sizeof(cap), &len);
    DSD_SNPRINTF(label, sizeof(label), "%s: fixtures", c->tag);
    rc |= expect_int(label, rc, 0);
    DSD_SNPRINTF(label, sizeof(label), "%s: every frame reached the voice chain", c->tag);
    rc |= expect_int(label, live.frames, IMBE_SEQ_FRAMES);
    DSD_SNPRINTF(label, sizeof(label), "%s: every frame was captured", c->tag);
    rc |= expect_int(label, (long)len, (long)IMBE_SEQ_FRAMES * IMBE_RECORD_BYTES);
    DSD_SNPRINTF(label, sizeof(label), "%s: the first frame is speech", c->tag);
    rc |= expect_int(label, live.media[0], (int)DSD_VOICE_MEDIA_SPEECH);

    /* What the records say of the decode. A keystream that changed a frame's bits left the synthesis no context, and
       the record says so. */
    DSD_SNPRINTF(label, sizeof(label), "%s: records say how they were decoded", c->tag);
    rc |= expect_int(label, count_context(cap, len, DSD_MBE_IMC_SOFT), c->soft ? IMBE_SEQ_FRAMES : 0);
    DSD_SNPRINTF(label, sizeof(label), "%s: records say what the frame is", c->tag);
    rc |= expect_int(label, count_context(cap, len, DSD_MBE_IMC_PROVOICE), c->provoice ? IMBE_SEQ_FRAMES : 0);
    DSD_SNPRINTF(label, sizeof(label), "%s: records keep the context the synthesis had", c->tag);
    rc |= expect_int(label, count_context(cap, len, DSD_MBE_IMC_CONTEXT), c->rc4 ? 0 : IMBE_SEQ_FRAMES);
    if (!c->rc4) {
        DSD_SNPRINTF(label, sizeof(label), "%s: the frame with a C4 error says so", c->tag);
        rc |= expect_true(label, (imbe_record_at(cap, 18U)[12] & DSD_MBE_IMC_C4) != 0U);
        DSD_SNPRINTF(label, sizeof(label), "%s: a clean frame has none", c->tag);
        rc |= expect_true(label, (imbe_record_at(cap, 19U)[12] & DSD_MBE_IMC_C4) == 0U);
        DSD_SNPRINTF(label, sizeof(label), "%s: the live decode repeated frames", c->tag);
        rc |= expect_true(label, trace_count_status(&live, 'R') >= 3);
        DSD_SNPRINTF(label, sizeof(label), "%s: three errors in C0 and eleven in all repeat (%s)", c->tag,
                     live.status[9]);
        rc |= expect_true(label, strchr(live.status[9], 'R') != NULL);
        DSD_SNPRINTF(label, sizeof(label), "%s: six errors outside C0 play (%s)", c->tag, live.status[2]);
        rc |= expect_true(label, strchr(live.status[2], 'R') == NULL);
    }
    if (c->soft && !c->provoice && !c->rc4) {
        DSD_SNPRINTF(label, sizeof(label), "%s: the weak-cell frame's total is kept whole", c->tag);
        rc |= expect_int(label, imbe_record_at(cap, 21U)[0], 56);
        DSD_SNPRINTF(label, sizeof(label), "%s: and its C0 count", c->tag);
        rc |= expect_int(label, imbe_record_at(cap, 21U)[12] & DSD_MBE_IMC_C0_MAX, 11);
        /* Six such frames carry the error rate past the level that mutes. */
        DSD_SNPRINTF(label, sizeof(label), "%s: the live decode reached a mute", c->tag);
        rc |= expect_true(label, trace_count_status(&live, 'M') >= 1);
    }

    /* The replay is the live decode. */
    rc |= replay_records(".imc", cap, len, 0, &replayed);
    rc |= expect_traces_equal(c->tag, &replayed, &live);

    /* The same frames as an .imb file holds them, the total alone, play as P25 frames by mbelib-neo's rule for a frame
       without context. That is the live decode only where the live decode had no context either. */
    size_t legacy_len = 0U;
    for (size_t i = 0; (i + 1U) * IMBE_RECORD_BYTES <= len; i++) {
        DSD_MEMCPY(&legacy[legacy_len], &cap[i * IMBE_RECORD_BYTES], 12U);
        legacy_len += 12U;
    }
    rc |= replay_records(".imb", legacy, legacy_len, 0, &replayed);
    const int differing = trace_frames_differing(&replayed, &live);
    DSD_SNPRINTF(label, sizeof(label), "%s: as an .imb file %d frames differ", c->tag, differing);
    if (c->rc4) {
        rc |= expect_int(label, differing, 0);
    } else if (c->provoice) {
        rc |= expect_true(label, differing >= IMBE_SEQ_FRAMES - 2);
    } else {
        rc |= expect_true(label, differing >= 4);
        DSD_SNPRINTF(label, sizeof(label), "%s: as an .imb file six errors outside C0 repeat (%s)", c->tag,
                     replayed.status[2]);
        rc |= expect_true(label, strchr(replayed.status[2], 'R') != NULL);
    }
    return rc;
}

static int
test_imbe_round_trips(void) {
    static const imbe_trip_case cases[] = {
        {"P25 Phase 1 soft", DSD_SYNC_P25P1_POS, DSD_VOICE_PROTOCOL_P25P1, 0, 1, 0},
        {"P25 Phase 1 hard", DSD_SYNC_P25P1_POS, DSD_VOICE_PROTOCOL_P25P1, 0, 0, 0},
        {"P25 Phase 1 soft, RC4", DSD_SYNC_P25P1_POS, DSD_VOICE_PROTOCOL_P25P1, 0, 1, 1},
        {"YSF full rate", DSD_SYNC_P25P1_POS, DSD_VOICE_PROTOCOL_YSF, 0, 0, 0},
        {"ProVoice soft", DSD_SYNC_PROVOICE_POS, DSD_VOICE_PROTOCOL_PROVOICE, 1, 1, 0},
        {"ProVoice hard", DSD_SYNC_PROVOICE_POS, DSD_VOICE_PROTOCOL_PROVOICE, 1, 0, 0},
    };
    int rc = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        rc |= run_imbe_trip(&cases[i]);
    }
    return rc;
}

/* The weak-cell frame is what its comment says: the decoder gives back the zero frame and counts 56 changed bits. */
static int
test_weak_cell_frame_counts(void) {
    static imbe_frame f;
    mbe_soft_bit soft[8][23];
    char imbe_d[88];
    mbe_process_result result;
    int rc = expect_int("weak-cell frame builds", imbe_p25_many_weak_cells(&f), 0);
    for (int row = 0; row < 8; row++) {
        for (int bit = 0; bit < 23; bit++) {
            soft[row][bit].bit = f.p25_soft[row][bit].bit;
            soft[row][bit].reliability = f.p25_soft[row][bit].reliability;
        }
    }
    rc |= expect_true("weak-cell frame decodes",
                      mbe_decodeImbe7200x4400SoftFrame((const mbe_soft_bit(*)[23])soft, imbe_d, &result) >= 0);
    int ones = 0;
    for (int i = 0; i < 88; i++) {
        ones += imbe_d[i] != 0;
    }
    rc |= expect_int("weak-cell frame decodes to the zero frame", ones, 0);
    rc |= expect_int("weak-cell frame total", result.total_errors, 56);
    rc |= expect_int("weak-cell frame C0 count", result.c0_errors, 11);
    return rc;
}

/* An .imc record of @p imbe_d with @p total errors behind @p context. */
static void
pack_imbe_record(unsigned char rec[IMBE_RECORD_BYTES], unsigned char total, const char imbe_d[88], unsigned context) {
    DSD_MEMSET(rec, 0, IMBE_RECORD_BYTES);
    rec[0] = total;
    for (int i = 0; i < 88; i++) {
        rec[1 + (i / 8)] |= (unsigned char)((imbe_d[i] & 1) << (7 - (i % 8)));
    }
    rec[12] = (unsigned char)context;
}

/* A file cut inside its first record plays nothing, whatever its record size; one cut inside a later record plays the
   whole ones before it. */
static int
test_cut_imc_files(void) {
    static voice_trace t;
    static imbe_frame f;
    unsigned char rec[2 * IMBE_RECORD_BYTES];
    int rc = expect_int("cut file: fixture", imbe_p25_voice(&f, 3), 0);
    char imbe_d[88];
    mbe_process_result result;
    rc |= expect_true("cut file: fixture decodes",
                      mbe_decodeImbe7200x4400Frame((const char (*)[23])f.p25, imbe_d, &result) >= 0);
    pack_imbe_record(rec, 0U, imbe_d, DSD_MBE_IMC_CONTEXT);
    pack_imbe_record(rec + IMBE_RECORD_BYTES, 0U, imbe_d, DSD_MBE_IMC_CONTEXT);
    /* Twelve bytes are a whole .imb record and no .imc record. */
    rc |= replay_records(".imc", rec, 12U, 0, &t);
    rc |= expect_int("an .imc file of 12 bytes plays nothing", t.frames, 0);
    rc |= replay_records(".imb", rec, 12U, 0, &t);
    rc |= expect_int("an .imb file of 12 bytes plays its frame", t.frames, 1);
    rc |= replay_records(".imc", rec, IMBE_RECORD_BYTES, 0, &t);
    rc |= expect_int("an .imc file of 13 bytes plays its frame", t.frames, 1);
    rc |= replay_records(".imc", rec, IMBE_RECORD_BYTES + 12U, 0, &t);
    rc |= expect_int("an .imc file cut in its second record plays the first", t.frames, 1);
    rc |= replay_records(".imc", rec, sizeof(rec), 0, &t);
    rc |= expect_int("an .imc file of two records plays both", t.frames, 2);
    return rc;
}

/* Whether the C4 word had errors is something only the record's context says, and it changes what plays: mbelib-neo's
   adaptive smoothing spares a frame at a low error rate only when C4 was clean. One frame with five errors in all and
   none in C0, replayed with and without the C4 mark, against mbelib-neo's own synthesis of each. */
static int
test_c4_mark_reaches_the_synthesis(void) {
    static const unsigned char payload[11] = {0x06, 0x39, 0xCE, 0x5F, 0x78, 0x2A, 0x49, 0x70, 0x1C, 0x7F, 0x9C};
    static voice_trace replayed[2];
    static mbe_parms cur, prev, prev_enhanced;
    char imbe_d[88];
    for (int i = 0; i < 88; i++) {
        imbe_d[i] = (char)((payload[i / 8] >> (7 - (i % 8))) & 1U);
    }
    int rc = 0;
    for (int c4 = 0; c4 <= 1; c4++) {
        unsigned char rec[IMBE_RECORD_BYTES];
        pack_imbe_record(rec, 5U, imbe_d, DSD_MBE_IMC_CONTEXT | (c4 ? DSD_MBE_IMC_C4 : 0U));
        rc |= replay_records(".imc", rec, sizeof(rec), 0, &replayed[c4]);
        rc |= expect_int("C4 mark: the frame plays", replayed[c4].frames, 1);

        float want[160];
        mbe_process_result result;
        mbe_initProcessResult(&result);
        result.flags = MBE_PROCESS_FLAG_C0_VALID | MBE_PROCESS_FLAG_C4_VALID;
        result.c4_errors = c4;
        result.total_errors = 5;
        result.protected_errors = 5;
        mbe_initMbeParms(&cur, &prev, &prev_enhanced);
        mbe_setThreadRngSeed(frame_seed(0, 0));
        rc |= expect_true("C4 mark: the library synthesizes the frame",
                          mbe_processImbe4400Dataf(want, &result, imbe_d, &cur, &prev, &prev_enhanced) >= 0);
        dsd_mbe_float_to_pcm16_scale(want);
        rc |= expect_true(c4 ? "C4 mark: a record with it replays as a frame with C4 errors"
                             : "C4 mark: a record without it replays as a frame with a clean C4",
                          same_samples(replayed[c4].samples[0], want));
    }
    rc |= expect_true("C4 mark: the two frames sound different",
                      !same_samples(replayed[0].samples[0], replayed[1].samples[0]));
    return rc;
}

/* A total no frame can have, in a damaged .imc record: mbelib-neo refuses a count above an IMBE frame's 184 cells,
   and the frame would play as silence that was never judged. It is read as a frame with every cell wrong, which the
   library conceals. The largest total a frame can have goes to the synthesis as it is. */
static int
test_imc_total_out_of_range_is_concealed(void) {
    static voice_trace t;
    static imbe_frame f;
    char imbe_d[88];
    mbe_process_result result;
    int rc = expect_int("imc total: fixture", imbe_p25_voice(&f, 3), 0);
    rc |= expect_true("imc total: fixture decodes",
                      mbe_decodeImbe7200x4400Frame((const char (*)[23])f.p25, imbe_d, &result) >= 0);
    static const unsigned char totals[] = {DSD_MBE_IMC_TOTAL_MAX, DSD_MBE_IMC_TOTAL_MAX + 1, 255};
    for (size_t i = 0; i < sizeof(totals); i++) {
        unsigned char recs[2 * IMBE_RECORD_BYTES];
        /* A good frame first, so a concealed one has something to repeat. */
        pack_imbe_record(recs, 0U, imbe_d, DSD_MBE_IMC_CONTEXT);
        pack_imbe_record(recs + IMBE_RECORD_BYTES, totals[i], imbe_d, DSD_MBE_IMC_CONTEXT);
        rc |= replay_records(".imc", recs, sizeof(recs), 0, &t);
        rc |= expect_int("imc total: both frames play", t.frames, 2);
        rc |= expect_int("imc total: the good frame is speech", t.media[0], (int)DSD_VOICE_MEDIA_SPEECH);
        if (totals[i] > DSD_MBE_IMC_TOTAL_MAX) {
            rc |= expect_int("imc total: a frame past the bound is concealed, not refused", t.media[1],
                             (int)DSD_VOICE_MEDIA_CONCEALED);
        } else {
            /* With its context (no C0 error) the library judges it as it would live. */
            rc |=
                expect_true("imc total: a frame at the bound is synthesized", t.media[1] != (int)DSD_VOICE_MEDIA_NONE);
        }
    }
    return rc;
}

/* X2-TDMA writes both timeslots into one file (issue #1125 is that they then replay through one history). Each record
   is its own frame's: slot 2's counts and marks come from slot 2's synthesis, not from whatever slot 1 left in
   dsd_state. Slot 1 carries clean frames, slot 2 frames with two C0 errors. */
static int
test_x2tdma_records_are_each_frames_own(void) {
    temp_stream stream;
    FILE* out = temp_stream_open(&stream, "mbe_capture_x2");
    if (!out) {
        return 1;
    }
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    pass_through_voice_chain(&g_opts);
    g_opts.floating_point = 1;
    g_opts.slot1_on = 1;
    g_opts.slot2_on = 1;
    g_opts.mbe_out_f = out;
    init_vocoder_state(&g_state, &g_storage);
    g_state.synctype = DSD_SYNC_X2TDMA_VOICE_POS;
    g_state.lastsynctype = DSD_SYNC_X2TDMA_VOICE_POS;
    g_state.x2tdma_slot_crypto[0] = DSD_X2TDMA_CRYPTO_CLEAR;
    g_state.x2tdma_slot_crypto[1] = DSD_X2TDMA_CRYPTO_CLEAR;
    int rc = 0;

    enum { X2_FRAMES = 3 };

    for (int index = 0; index < X2_FRAMES; index++) {
        for (int slot = 0; slot < 2; slot++) {
            ambe_frame f;
            rc |= frame_voice(&f, 0, 1 + index + (slot * 7));
            if (slot == 1) {
                f.hard[0][7] ^= 1;
                f.hard[0][15] ^= 1;
            }
            g_state.currentslot = slot;
            processMbeFrame(&g_opts, &g_state, DSD_VOICE_PROTOCOL_X2TDMA, NULL, f.hard, NULL);
        }
    }
    unsigned char cap[2 * X2_FRAMES * AMBE_RECORD_BYTES];
    size_t len = 0U;
    if (fflush(out) == 0 && fseek(out, 0, SEEK_SET) == 0) {
        len = fread(cap, 1U, sizeof(cap), out);
    }
    temp_stream_close(&stream);
    g_opts.mbe_out_f = NULL;
    dsd_state_ext_free_all(&g_state);
    rc |= expect_int("X2-TDMA: every frame of both slots was captured", (long)len, (long)sizeof(cap));
    for (size_t i = 0; (i + 1U) * AMBE_RECORD_BYTES <= len; i++) {
        const unsigned char* rec = &cap[i * AMBE_RECORD_BYTES];
        const int slot = (int)(i % 2U);
        /* C0 and total behind the flag: 0 and 0 on slot 1, 2 and 2 on slot 2. */
        const unsigned char want_err =
            slot ? (unsigned char)(DSD_MBE_AMB_ERR_FLAG | (2U << DSD_MBE_AMB_ERR_C0_SHIFT) | 2U)
                 : (unsigned char)DSD_MBE_AMB_ERR_FLAG;
        rc |= expect_int(slot ? "X2-TDMA: slot 2's record has slot 2's counts"
                              : "X2-TDMA: slot 1's record has slot 1's counts",
                         rec[0], want_err);
        rc |= expect_int("X2-TDMA: the record carries the marks of a hard decode",
                         (int)(rec[7] & ~DSD_MBE_AMB_TAIL_BIT), (int)DSD_MBE_AMB_TAIL_MARKED);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_round_trips();
    rc |= test_weak_cell_frame_counts();
    rc |= test_imbe_round_trips();
    rc |= test_cut_imc_files();
    rc |= test_c4_mark_reaches_the_synthesis();
    rc |= test_imc_total_out_of_range_is_concealed();
    rc |= test_x2tdma_records_are_each_frames_own();
    rc |= test_tail_marks_on_replay();
    rc |= test_dmb_error_level_follows_the_mark();
    rc |= test_rejected_frame_with_no_counted_error();
    return rc;
}
