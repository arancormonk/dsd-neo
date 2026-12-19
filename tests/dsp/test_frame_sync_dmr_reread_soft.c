// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The soft metrics of the dibits a DMR decoder reads back from the payload buffer, as the frame sync hunt leaves them.
 *
 * At an accepted DMR sync the thresholds are set from the sync word and the 66 dibits before it are sliced again from
 * the symbol history (dmr_resample_on_sync()). On live input each of the 66 then carries the soft metric of its own
 * symbol on those thresholds, both LLRs and their lower magnitude, as digitize() gives the dibits it slices
 * (dsd_dibit_soft_from_symbol()); the sync word's 24 and anything older stay as they were. A symbol-capture replay
 * rebuilds only the entries below the buffer's clear floor, as before, and those no longer in step with the symbol
 * history: a symbol read with no soft entry written for it (a two-level read, a pointer reset or wrap) leaves every
 * older entry paired with an older symbol, and an epoch change since it leaves none to compare. The rest keep what
 * they hold, the capture's recorded metrics where a frame reader wrote them (the symbol history does not keep them)
 * and the hunt's own values where it wrote them.
 *
 * Driven through the real matchers (dsd_frame_sync_test_try_protocol_matches()) with the real dibit slicer.
 */

#include <dsd-neo/core/call_state.h>
#include <dsd-neo/core/dibit.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "frame_sync_test_support.h"

enum {
    BUF_LEN = 1000001,
    FLOOR = DSD_ROLLING_DIBIT_FLOOR,
    READBACK = 90,
    REREAD = 66,
    SYNC = 24,
    /* Dibits written since the clear in the cases that read back across it. */
    WRITTEN_PAST_CLEAR = 28,
    /* Payload entries seeded above the floor: the 90 read back and 10 older ones. */
    SEEDED = READBACK + 10,
};

/* The datascope's call line, which no case here prints. */
int
dsd_call_state_get(const dsd_state* state, uint8_t slot, dsd_call_snapshot* out) {
    (void)state;
    (void)slot;
    (void)out;
    return -1;
}

typedef struct {
    dsd_opts* opts;
    dsd_state* state;
    /* The entries as seeded, from SEEDED back of dmr_payload_p to it. */
    int seeded_dibits[SEEDED];
    dsd_dibit_soft_t seeded_soft[SEEDED];
} rig;

static int
rig_init(rig* r, int audio_in_type) {
    DSD_MEMSET(r, 0, sizeof(*r));
    r->opts = (dsd_opts*)calloc(1, sizeof(*r->opts));
    r->state = (dsd_state*)calloc(1, sizeof(*r->state));
    if (r->opts == NULL || r->state == NULL) {
        return 0;
    }
    dsd_state* st = r->state;
    st->dibit_buf = (int*)calloc(BUF_LEN, sizeof(int));
    st->dmr_payload_buf = (int*)calloc(BUF_LEN, sizeof(int));
    st->dmr_soft_buf = (dsd_dibit_soft_t*)calloc(BUF_LEN, sizeof(dsd_dibit_soft_t));
    st->symbol_history = (float*)calloc(DSD_SYMBOL_HISTORY_SIZE, sizeof(float));
    if (st->dibit_buf == NULL || st->dmr_payload_buf == NULL || st->dmr_soft_buf == NULL
        || st->symbol_history == NULL) {
        return 0;
    }
    st->symbol_history_size = DSD_SYMBOL_HISTORY_SIZE;
    st->dibit_buf_p = st->dibit_buf + FLOOR;
    st->dmr_payload_p = st->dmr_payload_buf + FLOOR;
    st->dmr_soft_p = st->dmr_soft_buf + FLOOR;
    r->opts->audio_in_type = audio_in_type;
    r->opts->frame_dmr = 1;
    r->opts->msize = 0; /* no rolling min/max buffers to prefill at the warm start */
    st->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    st->rf_mod = 0;
    /* Stale thresholds, for +-3 about 0: the sync word's warm start moves them. */
    st->max = 3.0f;
    st->min = -3.0f;
    st->center = 0.0f;
    st->umid = 1.875f;
    st->lmid = -1.875f;
    st->maxref = 2.4f;
    st->minref = -2.4f;
    return 1;
}

static void
rig_free(rig* r) {
    if (r->state != NULL) {
        free(r->state->dibit_buf);
        free(r->state->dmr_payload_buf);
        free(r->state->dmr_soft_buf);
        free(r->state->symbol_history);
    }
    free(r->state);
    free(r->opts);
    r->state = NULL;
    r->opts = NULL;
}

/* The received signal: gain 1.4 and offset +0.5 on the nominal levels, so the thresholds the sync word sets
   (centre 0.5, outer levels -3.7 and +4.7) are not the stale ones. */
static float
received_level(float nominal) {
    return 0.5f + (1.4f * nominal);
}

/* The 66 symbols before the sync word: each of the four levels pulled inward or pushed outward by a varying fraction,
   so the two bits of a dibit are seldom equally sure, and some sit near a threshold. */
static float
prefix_symbol(int i) {
    static const float k_levels[4] = {3.0f, 1.0f, -1.0f, -3.0f};
    const float scale = 0.55f + (0.13f * (float)(i % 7));
    return received_level(k_levels[i % 4] * scale);
}

/* No symbol read through the two-level path, no epoch change (push_history_with_gap()). */
#define NO_GAP (-1)

/* Pushes @p count symbols into the history, oldest first: filler, then the 66 before the sync word, then the word
   itself at its levels, the symbol clock ticking for each as getSymbol() ticks it (dsd_state_note_symbol_epoch()). Fewer than READBACK + filler symbols
   drop the oldest. The @p gap_count symbols from @p gap_newest_back back of the newest on are also read through the
   two-level path, as a D-STAR decoder reads them (digitize() on a D-STAR sync type), which writes no DMR soft entry.
   The epoch moves on before the symbol @p epoch_back back of the newest (NO_GAP: never). */
static void
push_history_with_gap(rig* r, const char* sync, int count, int gap_newest_back, int gap_count, int epoch_back) {
    float symbols[READBACK + 10];
    for (int i = 0; i < 10; i++) {
        symbols[i] = received_level((i & 1) ? 1.0f : -1.0f);
    }
    for (int i = 0; i < REREAD; i++) {
        symbols[10 + i] = prefix_symbol(i);
    }
    for (int i = 0; i < SYNC; i++) {
        symbols[10 + REREAD + i] = received_level(sync[i] == '1' ? 3.0f : -3.0f);
    }
    const int total = (int)(sizeof(symbols) / sizeof(symbols[0]));
    dsd_state* st = r->state;
    const int synctype = st->synctype;
    for (int i = total - count; i < total; i++) {
        const int back = total - 1 - i;
        if (back == epoch_back) {
            st->symbol_clock_epoch++;
        }
        dsd_symbol_history_push(st, symbols[i]);
        st->symbol_clock++;
        dsd_state_note_symbol_epoch(st);
        if (gap_count > 0 && back >= gap_newest_back && back < gap_newest_back + gap_count) {
            st->synctype = DSD_SYNC_DSTAR_VOICE_POS;
            (void)digitize(r->opts, st, symbols[i]);
            st->synctype = synctype;
        }
    }
}

static void
push_history(rig* r, const char* sync, int count) {
    push_history_with_gap(r, sync, count, NO_GAP, 0, NO_GAP);
}

/* A stale, recognisable metric for seeded entry @p i: the two LLRs of different magnitudes. */
static dsd_dibit_soft_t
stale_soft(int i) {
    dsd_dibit_soft_t s;
    s.reliability = (uint8_t)(7 + i);
    s.llr[0] = (int16_t)(-(300 + i));
    s.llr[1] = (int16_t)(500 + (2 * i));
    return s;
}

/* Seeds the SEEDED entries back of dmr_payload_p, which first moves @p written past the floor, with @p soft_of (NULL:
   stale_soft()). Entries below the floor (when @p written < SEEDED) are left as the clear left them, zero. */
static void
seed_payload(rig* r, int written, dsd_dibit_soft_t (*soft_of)(int i)) {
    dsd_state* st = r->state;
    st->dmr_payload_p = st->dmr_payload_buf + FLOOR + written;
    st->dmr_soft_p = st->dmr_soft_buf + FLOOR + written;
    int* dibits = st->dmr_payload_p - SEEDED;
    dsd_dibit_soft_t* soft = st->dmr_soft_p - SEEDED;
    for (int i = 0; i < SEEDED; i++) {
        if (dibits + i >= st->dmr_payload_buf + FLOOR) {
            dibits[i] = (i * 3 + 1) & 3;
            soft[i] = soft_of != NULL ? soft_of(i) : stale_soft(i);
        }
        r->seeded_dibits[i] = dibits[i];
        r->seeded_soft[i] = soft[i];
    }
}

static int
soft_equal(dsd_dibit_soft_t a, dsd_dibit_soft_t b) {
    return a.reliability == b.reliability && a.llr[0] == b.llr[0] && a.llr[1] == b.llr[1];
}

static int
abs16(int16_t v) {
    return v < 0 ? -(int)v : (int)v;
}

/* The dibit of @p symbol on the thresholds @p st holds, at the polarity received (dmr_resample_cach()). */
static int
slice_adaptive(const dsd_state* st, float symbol) {
    if (symbol > st->center) {
        return symbol > st->umid ? 1 : 0;
    }
    return symbol < st->lmid ? 3 : 2;
}

/* The entries outside the re-read, the sync word's 24 and the 10 before the 90, as seeded. */
static int
check_outside_reread_unchanged(const char* what, const rig* r) {
    const int* dibits = r->state->dmr_payload_p - SEEDED;
    const dsd_dibit_soft_t* soft = r->state->dmr_soft_p - SEEDED;
    int rc = 0;
    for (int i = 0; i < SEEDED; i++) {
        const int reread = i >= SEEDED - READBACK && i < SEEDED - SYNC;
        if (reread) {
            continue;
        }
        if (dibits[i] != r->seeded_dibits[i] || !soft_equal(soft[i], r->seeded_soft[i])) {
            DSD_FPRINTF(stderr, "%s: entry %d back changed: dibit %d rel %u llr %d/%d, seeded %d rel %u llr %d/%d\n",
                        what, SEEDED - i, dibits[i], soft[i].reliability, soft[i].llr[0], soft[i].llr[1],
                        r->seeded_dibits[i], r->seeded_soft[i].reliability, r->seeded_soft[i].llr[0],
                        r->seeded_soft[i].llr[1]);
            rc = 1;
        }
    }
    return rc;
}

/* Each of the 66 re-read entries: the dibit its own symbol slices to on the thresholds the accept set, and that
   symbol's soft metric for it, per bit. Counts the entries whose two bits differ in confidence into @p uneven. */
static int
check_reread_entries(const char* what, const rig* r, int* uneven) {
    const dsd_state* st = r->state;
    const int* dibits = st->dmr_payload_p - READBACK;
    const dsd_dibit_soft_t* soft = st->dmr_soft_p - READBACK;
    int rc = 0;
    *uneven = 0;
    for (int i = 0; i < REREAD; i++) {
        const float symbol = dsd_symbol_history_get_back(st, READBACK - 1 - i);
        const int want_dibit = slice_adaptive(st, symbol);
        dsd_dibit_soft_t want;
        dsd_dibit_soft_from_symbol(st, symbol, want_dibit, DSD_DIBIT_SLICER_ADAPTIVE, &want);
        const int lower = abs16(want.llr[0]) < abs16(want.llr[1]) ? abs16(want.llr[0]) : abs16(want.llr[1]);
        if (dibits[i] != want_dibit || !soft_equal(soft[i], want) || (int)want.reliability != lower) {
            DSD_FPRINTF(stderr, "%s: re-read %d (symbol %.4f): dibit %d rel %u llr %d/%d, want %d rel %u llr %d/%d\n",
                        what, i, (double)symbol, dibits[i], soft[i].reliability, soft[i].llr[0], soft[i].llr[1],
                        want_dibit, want.reliability, want.llr[0], want.llr[1]);
            rc = 1;
        }
        if (abs16(want.llr[0]) != abs16(want.llr[1])) {
            (*uneven)++;
        }
    }
    return rc;
}

/* The thresholds the sync word's warm start set: not the stale ones. */
static int
check_thresholds_moved(const char* what, const dsd_state* st) {
    if (st->center < 0.4f || st->center > 0.6f || st->max < 4.6f || st->min > -3.6f) {
        DSD_FPRINTF(stderr, "%s: thresholds not set from the sync word: centre %.4f max %.4f min %.4f\n", what,
                    (double)st->center, (double)st->max, (double)st->min);
        return 1;
    }
    return 0;
}

/* A live DMR sync accept with the whole read-back above the floor and stale metrics in every entry. */
static int
run_live_accept(const char* what, const char* sync, int inverted, int want_sync) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_WAV)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    r.opts->inverted_dmr = inverted;
    push_history(&r, sync, READBACK + 10);
    seed_payload(&r, SEEDED + 5, NULL);
    const int got = dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, sync, SYNC);
    if (got != want_sync) {
        DSD_FPRINTF(stderr, "%s: sync %d, want %d\n", what, got, want_sync);
        rig_free(&r);
        return 1;
    }
    rc |= check_thresholds_moved(what, r.state);
    int uneven = 0;
    rc |= check_reread_entries(what, &r, &uneven);
    if (uneven < REREAD / 2) {
        DSD_FPRINTF(stderr, "%s: only %d of the 66 symbols give their two bits different confidences\n", what, uneven);
        rc = 1;
    }
    rc |= check_outside_reread_unchanged(what, &r);
    rig_free(&r);
    return rc;
}

static int
test_live_bs_and_ms_accepts_rebuild_every_reread_metric(void) {
    int rc = 0;
    rc |= run_live_accept("BS voice", DMR_BS_VOICE_SYNC, 0, DSD_SYNC_DMR_BS_VOICE_POS);
    rc |= run_live_accept("BS data", DMR_BS_DATA_SYNC, 0, DSD_SYNC_DMR_BS_DATA_POS);
    rc |= run_live_accept("MS voice", DMR_MS_VOICE_SYNC, 0, DSD_SYNC_DMR_MS_VOICE);
    rc |= run_live_accept("MS data", DMR_MS_DATA_SYNC, 0, DSD_SYNC_DMR_MS_DATA);
    /* Inverted input: the dibits and their metrics stay at the polarity received. */
    rc |= run_live_accept("MS voice word, inverted", DMR_MS_VOICE_SYNC, 1, DSD_SYNC_DMR_MS_DATA);
    return rc;
}

/* A float symbol file is live input too: the re-read rebuilds its metrics. */
static int
test_float_symbol_file_accept_rebuilds_every_reread_metric(void) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_SYMBOL_FLT)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    push_history(&r, DMR_BS_VOICE_SYNC, READBACK + 10);
    seed_payload(&r, SEEDED + 5, NULL);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "float symbol file: no BS voice sync\n");
        rig_free(&r);
        return 1;
    }
    int uneven = 0;
    rc |= check_reread_entries("float symbol file", &r, &uneven);
    rc |= check_outside_reread_unchanged("float symbol file", &r);
    rig_free(&r);
    return rc;
}

/* A float symbol file whose reader found the symbol @p unusable_back back of the newest unusable (NaN) and stood 0 in
   for it (dsd_state::symbol_replay_unusable_clock): the history does not say which symbols were, so the re-read gives
   that symbol's entry and every older one no confidence, both LLRs and the reliability 0, at the dibit re-sliced; the
   newer ones keep their measurements. */
static int
run_float_symbol_file_unusable(const char* what, int unusable_back) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_SYMBOL_FLT)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    push_history(&r, DMR_BS_VOICE_SYNC, READBACK + 10);
    r.state->symbol_replay_unusable_clock = r.state->symbol_clock - (uint64_t)unusable_back;
    seed_payload(&r, SEEDED + 5, NULL);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: no BS voice sync\n", what);
        rig_free(&r);
        return 1;
    }
    const dsd_state* st = r.state;
    const int* dibits = st->dmr_payload_p - READBACK;
    const dsd_dibit_soft_t* soft = st->dmr_soft_p - READBACK;
    int erased = 0;
    for (int i = 0; i < REREAD; i++) {
        const int back = READBACK - 1 - i;
        const float symbol = dsd_symbol_history_get_back(st, back);
        const int want_dibit = slice_adaptive(st, symbol);
        dsd_dibit_soft_t want;
        dsd_dibit_soft_from_symbol(st, symbol, want_dibit, DSD_DIBIT_SLICER_ADAPTIVE, &want);
        if (back >= unusable_back) {
            want.reliability = 0U;
            want.llr[0] = 0;
            want.llr[1] = 0;
            erased++;
        }
        if (dibits[i] != want_dibit || !soft_equal(soft[i], want)) {
            DSD_FPRINTF(stderr, "%s: re-read %d (%d back): dibit %d rel %u llr %d/%d, want %d rel %u llr %d/%d\n", what,
                        i, back, dibits[i], soft[i].reliability, soft[i].llr[0], soft[i].llr[1], want_dibit,
                        want.reliability, want.llr[0], want.llr[1]);
            rc = 1;
        }
    }
    rc |= check_outside_reread_unchanged(what, &r);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "%s: %d of the 66 re-read entries should carry no confidence\n", what, erased);
    }
    rig_free(&r);
    return rc;
}

static int
test_float_symbol_file_unusable_symbol_erases_the_reread(void) {
    int rc = 0;
    rc |= run_float_symbol_file_unusable("unusable symbol inside the re-read", 50);
    rc |= run_float_symbol_file_unusable("unusable symbol inside the sync word", 10);
    rc |= run_float_symbol_file_unusable("unusable symbol before the read-back", READBACK + 3);
    return rc;
}

/* A history shorter than the 90 read back: nothing is re-read, so every entry keeps its dibit and metric. */
static int
test_short_history_rebuilds_nothing(void) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_WAV)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    push_history(&r, DMR_BS_VOICE_SYNC, READBACK - 1);
    seed_payload(&r, SEEDED + 5, NULL);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "short history: no BS voice sync\n");
        rig_free(&r);
        return 1;
    }
    const dsd_dibit_soft_t* soft = r.state->dmr_soft_p - SEEDED;
    const int* dibits = r.state->dmr_payload_p - SEEDED;
    for (int i = 0; i < SEEDED; i++) {
        if (dibits[i] != r.seeded_dibits[i] || !soft_equal(soft[i], r.seeded_soft[i])) {
            DSD_FPRINTF(stderr, "short history: entry %d back changed\n", SEEDED - i);
            rc = 1;
        }
    }
    rig_free(&r);
    return rc;
}

/* Live, 28 dibits after a clear: the 62 re-read below the floor and the 4 above it all get their own metrics. */
static int
test_live_accept_across_a_clear_rebuilds_every_reread_metric(void) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_WAV)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    push_history(&r, DMR_BS_VOICE_SYNC, READBACK + 10);
    seed_payload(&r, WRITTEN_PAST_CLEAR, NULL);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "across a clear: no BS voice sync\n");
        rig_free(&r);
        return 1;
    }
    if (dsd_state_sync_readback_invalid(r.state) != 0U) {
        DSD_FPRINTF(stderr, "across a clear: %u read-back dibits not the stream's\n",
                    dsd_state_sync_readback_invalid(r.state));
        rc = 1;
    }
    int uneven = 0;
    rc |= check_reread_entries("across a clear", &r, &uneven);
    const dsd_dibit_soft_t* sync_soft = r.state->dmr_soft_p - SYNC;
    for (int i = 0; i < SYNC; i++) {
        if (!soft_equal(sync_soft[i], r.seeded_soft[SEEDED - SYNC + i])) {
            DSD_FPRINTF(stderr, "across a clear: sync entry %d changed\n", i);
            rc = 1;
        }
    }
    rig_free(&r);
    return rc;
}

/* A legacy capture's dibits weigh 255 each, the LLR signs those of the dibit. */
static dsd_dibit_soft_t
legacy_soft(int i) {
    const int d = (i * 3 + 1) & 3;
    dsd_dibit_soft_t s;
    s.reliability = 255U;
    s.llr[0] = (int16_t)((d & 2) ? 255 : -255);
    s.llr[1] = (int16_t)((d & 1) ? 255 : -255);
    return s;
}

/* A DSDNSYM2 capture's recorded metrics, two LLRs of different magnitudes beside the reliability recorded. */
static dsd_dibit_soft_t
recorded_soft(int i) {
    (void)i;
    dsd_dibit_soft_t s;
    s.reliability = 17U;
    s.llr[0] = 123;
    s.llr[1] = -456;
    return s;
}

/* Erasures: the capture had no confidence in them, which no re-read may give them. */
static dsd_dibit_soft_t
erased_soft(int i) {
    (void)i;
    dsd_dibit_soft_t s;
    s.reliability = 0U;
    s.llr[0] = 0;
    s.llr[1] = 0;
    return s;
}

/* A symbol-capture replay: the metrics above the floor (here the capture's, as a frame reader writes them) stay as they
   are. */
static int
run_replay_accept(const char* what, dsd_dibit_soft_t (*soft_of)(int i)) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_SYMBOL_BIN)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    push_history(&r, DMR_BS_VOICE_SYNC, READBACK + 10);
    seed_payload(&r, SEEDED + 5, soft_of);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: no BS voice sync\n", what);
        rig_free(&r);
        return 1;
    }
    const dsd_dibit_soft_t* soft = r.state->dmr_soft_p - SEEDED;
    for (int i = 0; i < SEEDED; i++) {
        if (!soft_equal(soft[i], r.seeded_soft[i])) {
            DSD_FPRINTF(stderr, "%s: entry %d back rel %u llr %d/%d, the capture's rel %u llr %d/%d\n", what,
                        SEEDED - i, soft[i].reliability, soft[i].llr[0], soft[i].llr[1], r.seeded_soft[i].reliability,
                        r.seeded_soft[i].llr[0], r.seeded_soft[i].llr[1]);
            rc = 1;
        }
    }
    /* The dibits are re-read all the same. */
    const int* dibits = r.state->dmr_payload_p - READBACK;
    for (int i = 0; i < REREAD; i++) {
        const float symbol = dsd_symbol_history_get_back(r.state, READBACK - 1 - i);
        if (dibits[i] != slice_adaptive(r.state, symbol)) {
            DSD_FPRINTF(stderr, "%s: re-read %d dibit %d, want %d\n", what, i, dibits[i],
                        slice_adaptive(r.state, symbol));
            rc = 1;
        }
    }
    rig_free(&r);
    return rc;
}

static int
test_replay_accept_keeps_the_captures_metrics(void) {
    int rc = 0;
    rc |= run_replay_accept("legacy capture", legacy_soft);
    rc |= run_replay_accept("recorded capture", recorded_soft);
    rc |= run_replay_accept("erasures", erased_soft);
    return rc;
}

/* A replay 28 dibits after a clear: the entries below the floor, which hold the clear's zeros, get one computed value
   for both bits from the re-read symbol, as before; those above it keep the capture's. */
static int
test_replay_accept_across_a_clear_rebuilds_only_below_the_floor(void) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_SYMBOL_BIN)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    push_history(&r, DMR_BS_VOICE_SYNC, READBACK + 10);
    seed_payload(&r, WRITTEN_PAST_CLEAR, recorded_soft);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "replay across a clear: no BS voice sync\n");
        rig_free(&r);
        return 1;
    }
    const dsd_state* st = r.state;
    const int* dibits = st->dmr_payload_p - READBACK;
    const dsd_dibit_soft_t* soft = st->dmr_soft_p - READBACK;
    const int* floor = st->dmr_payload_buf + FLOOR;
    for (int i = 0; i < READBACK; i++) {
        dsd_dibit_soft_t want = r.seeded_soft[SEEDED - READBACK + i];
        if (i < REREAD && dibits + i < floor) {
            const float symbol = dsd_symbol_history_get_back(st, READBACK - 1 - i);
            const uint8_t rel = dmr_compute_reliability(st, symbol, DSD_DIBIT_SLICER_ADAPTIVE);
            want.reliability = rel;
            want.llr[0] = (int16_t)((dibits[i] & 2) ? rel : -(int)rel);
            want.llr[1] = (int16_t)((dibits[i] & 1) ? rel : -(int)rel);
        }
        if (!soft_equal(soft[i], want)) {
            DSD_FPRINTF(stderr, "replay across a clear: entry %d rel %u llr %d/%d, want rel %u llr %d/%d\n", i,
                        soft[i].reliability, soft[i].llr[0], soft[i].llr[1], want.reliability, want.llr[0],
                        want.llr[1]);
            rc = 1;
        }
    }
    rig_free(&r);
    return rc;
}

/* A replay whose history holds symbols read with no soft entry written for them, the newest of them @p gap_back back
   of the newest symbol (NO_GAP: none), or an epoch change before the symbol @p epoch_back back, the first of the new
   epoch, whose entries pair with the symbols read in it: each of the 66 re-read entries at or older than the gap's
   newest symbol, or older than the epoch's first, gets one computed value for both bits from its re-read symbol, as an
   entry below the floor does; the newer ones keep the capture's metrics, the sync word's and the older entries are
   not touched. A gap noted in an earlier epoch counts for nothing. */
static int
run_replay_gap(const char* what, int gap_back, int gap_count, int epoch_back) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_SYMBOL_BIN)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    push_history_with_gap(&r, DMR_BS_VOICE_SYNC, READBACK + 10, gap_back, gap_count, epoch_back);
    seed_payload(&r, SEEDED + 5, recorded_soft);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: no BS voice sync\n", what);
        rig_free(&r);
        return 1;
    }
    const dsd_state* st = r.state;
    const int* dibits = st->dmr_payload_p - READBACK;
    const dsd_dibit_soft_t* soft = st->dmr_soft_p - READBACK;
    int rebuilt = 0;
    for (int i = 0; i < REREAD; i++) {
        const int back = READBACK - 1 - i;
        const float symbol = dsd_symbol_history_get_back(st, back);
        dsd_dibit_soft_t want = r.seeded_soft[SEEDED - READBACK + i];
        const int stale = epoch_back != NO_GAP ? back > epoch_back : (gap_back != NO_GAP && back >= gap_back);
        if (stale) {
            const uint8_t rel = dmr_compute_reliability(st, symbol, DSD_DIBIT_SLICER_ADAPTIVE);
            want.reliability = rel;
            want.llr[0] = (int16_t)((dibits[i] & 2) ? rel : -(int)rel);
            want.llr[1] = (int16_t)((dibits[i] & 1) ? rel : -(int)rel);
            rebuilt++;
        }
        if (dibits[i] != slice_adaptive(st, symbol) || !soft_equal(soft[i], want)) {
            DSD_FPRINTF(stderr, "%s: re-read %d (%d back): dibit %d rel %u llr %d/%d, want %d rel %u llr %d/%d\n", what,
                        i, back, dibits[i], soft[i].reliability, soft[i].llr[0], soft[i].llr[1],
                        slice_adaptive(st, symbol), want.reliability, want.llr[0], want.llr[1]);
            rc = 1;
        }
    }
    rc |= check_outside_reread_unchanged(what, &r);
    if (rc != 0) {
        DSD_FPRINTF(stderr, "%s: %d of the 66 re-read entries should be rebuilt\n", what, rebuilt);
    }
    rig_free(&r);
    return rc;
}

static int
test_replay_accept_rebuilds_entries_out_of_step_with_the_history(void) {
    int rc = 0;
    /* Five symbols read by a D-STAR decoder in the middle of the 66: the 40 entries at and before the newest of them
       are rebuilt, the 26 after it keep the capture's. */
    rc |= run_replay_gap("two-level reads inside the re-read", 50, 5, NO_GAP);
    /* The newest such symbol is the oldest re-read one: only its entry is rebuilt. */
    rc |= run_replay_gap("gap at the oldest re-read symbol", READBACK - 1, 3, NO_GAP);
    /* Just before the re-read: nothing in it is out of step. */
    rc |= run_replay_gap("gap before the re-read", READBACK, 3, NO_GAP);
    /* Inside the sync word: all 66 are rebuilt, the sync word's entries stay as they are. */
    rc |= run_replay_gap("gap inside the sync word", 10, 1, NO_GAP);
    /* An epoch change since a gap long before the re-read: the symbol before the epoch's first is the gap, and the
       clock is no measure across the change. The 41 symbols of the new epoch pair with their entries: 49 of the 66 are
       rebuilt, the 17 newest keep the capture's. */
    rc |= run_replay_gap("epoch change since the gap", 98, 1, 40);
    /* The same with 90 symbols in the new epoch, as many as the read-back: every entry pairs, none is rebuilt. With
       one fewer the oldest re-read entry is. Neither needs a gap noted in the new epoch: a replay notes its first
       before the first symbol moves the epoch (the input opened), and none after. */
    rc |= run_replay_gap("epoch change at the read-back's oldest symbol", 98, 1, READBACK - 1);
    rc |= run_replay_gap("epoch change one symbol into the read-back", 98, 1, READBACK - 2);
    rc |= run_replay_gap("epoch change in the re-read, no gap", NO_GAP, 0, 60);
    return rc;
}

/* A wrap of the soft pointer, by the hunt's store (@p hunt) or digitize()'s: the symbol being stored is the first one
   written at the new place, so it and every later one is in step with the history, and nothing before it. */
static int
run_wrap(const char* what, int hunt) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_SYMBOL_BIN)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    dsd_state* st = r.state;
    st->dmr_payload_p = st->dmr_payload_buf + 900001;
    st->dmr_soft_p = st->dmr_soft_buf + 900001;
    st->synctype = DSD_SYNC_DMR_BS_VOICE_POS;
    /* Symbols read before, all with their entries. */
    st->symbol_clock = 1000U;
    for (int i = 0; i < 3; i++) {
        const float symbol = received_level((i & 1) ? 3.0f : -1.0f);
        dsd_symbol_history_push(st, symbol);
        st->symbol_clock++;
        dsd_state_note_symbol_epoch(st);
        if (hunt) {
            (void)dsd_frame_sync_test_process_dibit_and_payload(r.opts, st, symbol);
        } else {
            (void)digitize(r.opts, st, symbol);
        }
    }
    if (st->dmr_soft_p != st->dmr_soft_buf + FLOOR + 3) {
        DSD_FPRINTF(stderr, "%s: the soft pointer did not wrap\n", what);
        rc = 1;
    }
    for (int back = 0; back < 3; back++) {
        if (!dsd_state_dmr_soft_in_step(st, back)) {
            DSD_FPRINTF(stderr, "%s: the entry %d back, written after the wrap, is not in step\n", what, back);
            rc = 1;
        }
    }
    if (dsd_state_dmr_soft_in_step(st, 3)) {
        DSD_FPRINTF(stderr, "%s: the entry before the wrap's place is in step\n", what);
        rc = 1;
    }
    rig_free(&r);
    return rc;
}

static int
test_soft_pointer_wraps_break_the_step(void) {
    int rc = 0;
    rc |= run_wrap("hunt wrap", 1);
    rc |= run_wrap("digitizer wrap", 0);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_live_bs_and_ms_accepts_rebuild_every_reread_metric();
    rc |= test_float_symbol_file_accept_rebuilds_every_reread_metric();
    rc |= test_float_symbol_file_unusable_symbol_erases_the_reread();
    rc |= test_short_history_rebuilds_nothing();
    rc |= test_live_accept_across_a_clear_rebuilds_every_reread_metric();
    rc |= test_replay_accept_keeps_the_captures_metrics();
    rc |= test_replay_accept_across_a_clear_rebuilds_only_below_the_floor();
    rc |= test_replay_accept_rebuilds_entries_out_of_step_with_the_history();
    rc |= test_soft_pointer_wraps_break_the_step();
    if (rc == 0) {
        DSD_FPRINTF(stdout, "FRAME_SYNC_DMR_REREAD_SOFT: OK\n");
    }
    return rc;
}
