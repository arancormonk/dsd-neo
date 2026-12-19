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
 * runs of them long enough to mute, and each trip is run once more with the records' marks taken away, which must
 * then differ: without that, a round trip of frames that all simply play would prove nothing.
 */

#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/core/voice_chain.h>
#include <dsd-neo/platform/posix_compat.h>
#include <mbelib-neo/mbelib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/audio/voice_chain_internal.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "test_support.h"

enum {
    TRACE_MAX = 320,      /* the most frames one trace holds */
    AMBE_RECORD_BYTES = 8 /* the error byte, six of the frame, its last bit under the marks */
};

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
    char status[TRACE_MAX][32];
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
        n += memcmp(a->samples[i], b->samples[i], sizeof(a->samples[0])) != 0 || a->media[i] != b->media[i]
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
        if (memcmp(got->samples[i], want->samples[i], sizeof(got->samples[0])) != 0) {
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

/* The seed of the noise generator for frame @p index of @p slot, the same live and on replay. */
static uint32_t
frame_seed(int slot, int index) {
    return 0x51270000U + ((uint32_t)slot << 12) + (uint32_t)index;
}

static int
live_decode(const trip_case* c, voice_trace live[2], capture_bytes caps[2]) {
    FILE* out[2] = {tmpfile(), c->slots == 2 ? tmpfile() : NULL};
    if (!out[0] || (c->slots == 2 && !out[1])) {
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
    trace_tap tap = {NULL, &g_state, 0, 0, 0U};
    dsd_voice_chain_set_observer_for_test(trace_observe, &tap);
    for (int index = 0; index < SEQ_FRAMES; index++) {
        for (int slot = 0; slot < c->slots; slot++) {
            ambe_frame f;
            rc |= sequence_frame(&f, c->dstar, 1 + (slot * 5), index, &rng[slot]);
            g_state.currentslot = slot;
            tap.trace = &live[slot];
            tap.status_slot = slot;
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
        fclose(out[slot]);
    }
    g_opts.mbe_out_f = NULL;
    g_opts.mbe_out_fR = NULL;
    dsd_state_ext_free_all(&g_state);
    return rc;
}

/* Plays @p len bytes of records behind @p cookie with -r's code into @p replayed, seeded as @p slot was live. */
static int
replay_records(const char* cookie, const unsigned char* records, size_t len, int slot, voice_trace* replayed) {
    char path[256];
    const int n = DSD_SNPRINTF(path, sizeof(path), "./mbe_record_replay_XXXXXX");
    if (n < 0 || (size_t)n >= sizeof(path)) {
        return 1;
    }
    const int fd = dsd_mkstemp(path);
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
    init_vocoder_state(&g_state, &g_storage);
    g_state.optind = 1;
    DSD_MEMSET(replayed, 0, sizeof(*replayed));
    trace_tap tap = {replayed, &g_state, 0, 1, frame_seed(slot, 0)};
    dsd_voice_chain_set_observer_for_test(trace_observe, &tap);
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

int
main(void) {
    int rc = 0;
    rc |= test_round_trips();
    rc |= test_tail_marks_on_replay();
    rc |= test_dmb_error_level_follows_the_mark();
    rc |= test_rejected_frame_with_no_counted_error();
    return rc;
}
