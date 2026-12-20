// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The soft metrics of the dibits a DMR decoder reads back from the payload buffer, as the frame sync hunt leaves them.
 *
 * At an accepted DMR sync the thresholds are set from the sync word and the 66 dibits before it are sliced again from
 * the symbol history (dmr_resample_on_sync()). Each of the 66 then carries the soft metric of its own symbol on those
 * thresholds, both LLRs and their lower magnitude, as digitize() gives the dibits it slices
 * (dsd_dibit_soft_from_symbol()), whatever the input: live, a float symbol file (a stand-in for an unusable symbol
 * included) or a symbol-capture replay, whose recorded metrics describe the decisions the capture made, not the ones
 * re-sliced. The sync word's 24 and anything older stay as they were.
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
#include <dsd-neo/dsp/symbol_levels.h>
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

/* Pushes @p count symbols into the history, oldest first: filler, then the 66 before the sync word, then the word
   itself at its levels, the symbol clock ticking for each as getSymbol() ticks it. Fewer than READBACK + filler
   symbols drop the oldest. The read of the symbol @p in_epoch before the word's end (-1: none) finds a stream flush,
   which dsd_symbol.c's readers note before they count the symbol (dsd_state_begin_symbol_epoch()). */
static void
push_history_flushed(rig* r, const char* sync, int count, int in_epoch) {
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
    for (int i = total - count; i < total; i++) {
        if (total - i == in_epoch) {
            dsd_state_begin_symbol_epoch(r->state);
        }
        dsd_symbol_history_push(r->state, symbols[i]);
        r->state->symbol_clock++;
    }
}

static void
push_history(rig* r, const char* sync, int count) {
    push_history_flushed(r, sync, count, -1);
}

/* Pushes a legacy capture's replay into the history, oldest first: the dibits seed_payload() seeds, then the sync word,
   each at the level the capture's reader gives its dibit (dsd_symbol_level_from_dibit()). */
static void
push_legacy_history(rig* r, const char* sync) {
    for (int i = 0; i < SEEDED - SYNC; i++) {
        dsd_symbol_history_push(r->state, dsd_symbol_level_from_dibit((uint8_t)((i * 3 + 1) & 3)));
        r->state->symbol_clock++;
    }
    for (int i = 0; i < SYNC; i++) {
        dsd_symbol_history_push(r->state, dsd_symbol_level_from_dibit(sync[i] == '1' ? 1U : 3U));
        r->state->symbol_clock++;
    }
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

/* A float symbol file holding no usable amplitude for the symbol @p unusable_back back of the newest: its reader gave
   0 there (the history keeps that stand-in) and marked it. The re-read slices that 0 and measures it like any other
   symbol, and every other entry keeps its own symbol's metric: none is erased. */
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
    r.state->symbol_history[(r.state->symbol_history_head + DSD_SYMBOL_HISTORY_SIZE - 1 - unusable_back)
                            % DSD_SYMBOL_HISTORY_SIZE] = 0.0f;
    seed_payload(&r, SEEDED + 5, NULL);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: no BS voice sync\n", what);
        rig_free(&r);
        return 1;
    }
    if (dsd_symbol_history_get_back(r.state, unusable_back) != 0.0f) {
        DSD_FPRINTF(stderr, "%s: the stand-in is not %d back\n", what, unusable_back);
        rc = 1;
    }
    int uneven = 0;
    rc |= check_reread_entries(what, &r, &uneven);
    rc |= check_outside_reread_unchanged(what, &r);
    rig_free(&r);
    return rc;
}

static int
test_float_symbol_file_unusable_symbol_rereads_like_any_other(void) {
    int rc = 0;
    rc |= run_float_symbol_file_unusable("unusable symbol inside the re-read", 50);
    rc |= run_float_symbol_file_unusable("unusable symbol at the oldest re-read one", READBACK - 1);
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

/* Erasures: the capture had no confidence in them; the re-read measures its own symbols for them as for any other. */
static dsd_dibit_soft_t
erased_soft(int i) {
    (void)i;
    dsd_dibit_soft_t s;
    s.reliability = 0U;
    s.llr[0] = 0;
    s.llr[1] = 0;
    return s;
}

/* A capture's recorded metric for the dibit seeded in entry @p i, which the re-read slices again: two magnitudes of its
   own at the signs of the seeded dibit, so an entry kept as recorded would describe another decision than the one
   re-sliced. */
static dsd_dibit_soft_t
recorded_for_seeded_soft(int i) {
    const int d = (i * 3 + 1) & 3;
    dsd_dibit_soft_t s;
    s.reliability = 132U;
    s.llr[0] = (int16_t)((d & 2) ? 140 : -140);
    s.llr[1] = (int16_t)((d & 1) ? 132 : -132);
    return s;
}

/* A symbol-capture replay of @p format rebuilds every one of the 66 entries from its own re-read symbol as live input
   does, whatever the capture recorded there: the re-read sliced their decisions again on the sync word's thresholds,
   and a recorded metric describes the decision the capture made, which need not be the new one. A legacy capture's
   symbols are its dibits' levels (push_legacy_history()), whose metrics on the thresholds the sync word sets are not a
   hard decision's 255 either. */
static int
run_replay_accept(const char* what, uint8_t format, dsd_dibit_soft_t (*soft_of)(int i)) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_SYMBOL_BIN)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    r.state->symbol_replay_format = format;
    if (format == DSD_SYMBOL_REPLAY_FORMAT_LEGACY) {
        push_legacy_history(&r, DMR_BS_VOICE_SYNC);
    } else {
        push_history(&r, DMR_BS_VOICE_SYNC, READBACK + 10);
    }
    seed_payload(&r, SEEDED + 5, soft_of);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: no BS voice sync\n", what);
        rig_free(&r);
        return 1;
    }
    int uneven = 0;
    rc |= check_reread_entries(what, &r, &uneven);
    rc |= check_outside_reread_unchanged(what, &r);
    /* No re-sliced decision carries a metric of the other decision. */
    const int* dibits = r.state->dmr_payload_p - READBACK;
    const dsd_dibit_soft_t* soft = r.state->dmr_soft_p - READBACK;
    for (int i = 0; i < REREAD; i++) {
        if ((soft[i].llr[0] > 0) != ((dibits[i] & 2) != 0) || (soft[i].llr[1] > 0) != ((dibits[i] & 1) != 0)) {
            DSD_FPRINTF(stderr, "%s: re-read %d dibit %d carries llr %d/%d\n", what, i, dibits[i], soft[i].llr[0],
                        soft[i].llr[1]);
            rc = 1;
        }
    }
    rig_free(&r);
    return rc;
}

static int
test_replay_accept_rebuilds_every_reread_metric(void) {
    int rc = 0;
    rc |= run_replay_accept("legacy capture", DSD_SYMBOL_REPLAY_FORMAT_LEGACY, legacy_soft);
    rc |= run_replay_accept("recorded capture", DSD_SYMBOL_REPLAY_FORMAT_SOFT, recorded_soft);
    rc |= run_replay_accept("recorded for the decision before the re-read", DSD_SYMBOL_REPLAY_FORMAT_SOFT,
                            recorded_for_seeded_soft);
    rc |= run_replay_accept("erasures", DSD_SYMBOL_REPLAY_FORMAT_SOFT, erased_soft);
    return rc;
}

/* A replay 28 dibits after a clear: the 62 re-read entries below the floor, which hold the clear's zeros, and the 4
   above it, which hold the capture's, all get their own symbols' metrics; the sync word's keep the capture's. */
static int
test_replay_accept_across_a_clear_rebuilds_every_reread_metric(void) {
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
    int uneven = 0;
    rc |= check_reread_entries("replay across a clear", &r, &uneven);
    const dsd_dibit_soft_t* sync_soft = r.state->dmr_soft_p - SYNC;
    for (int i = 0; i < SYNC; i++) {
        if (!soft_equal(sync_soft[i], r.seeded_soft[SEEDED - SYNC + i])) {
            DSD_FPRINTF(stderr, "replay across a clear: sync entry %d changed\n", i);
            rc = 1;
        }
    }
    rig_free(&r);
    return rc;
}

/* A stream flush @p in_epoch symbols before the sync word's end (-1: none), on a stream that ran long before the
   @p history symbols the history holds: READBACK + 10, so the 66 before the sync are re-read, or fewer than READBACK,
   so none is (an acquisition reset emptied the history since). The flush leaves the payload buffer and the history as
   they were, so the oldest 90 - @p in_epoch of the 90 read back are from before it, re-read or not: not the stream's,
   though no clear left the buffer short. The re-read itself is as without the flush. */
static int
run_flush_accept(const char* what, int history, int in_epoch, unsigned want_invalid) {
    rig r;
    int rc = 0;
    if (!rig_init(&r, AUDIO_IN_WAV)) {
        DSD_FPRINTF(stderr, "allocation failed\n");
        rig_free(&r);
        return 1;
    }
    r.state->symbol_clock = 1000U;
    push_history_flushed(&r, DMR_BS_VOICE_SYNC, history, in_epoch);
    seed_payload(&r, SEEDED + 5, NULL);
    if (dsd_frame_sync_test_try_protocol_matches(r.opts, r.state, DMR_BS_VOICE_SYNC, SYNC)
        != DSD_SYNC_DMR_BS_VOICE_POS) {
        DSD_FPRINTF(stderr, "%s: no BS voice sync\n", what);
        rig_free(&r);
        return 1;
    }
    if (dsd_state_sync_readback_invalid(r.state) != want_invalid) {
        DSD_FPRINTF(stderr, "%s: %u read-back dibits not the stream's, want %u\n", what,
                    dsd_state_sync_readback_invalid(r.state), want_invalid);
        rc = 1;
    }
    if (history >= READBACK) {
        int uneven = 0;
        rc |= check_reread_entries(what, &r, &uneven);
        rc |= check_outside_reread_unchanged(what, &r);
    } else {
        const int* dibits = r.state->dmr_payload_p - SEEDED;
        for (int i = 0; i < SEEDED; i++) {
            if (dibits[i] != r.seeded_dibits[i]) {
                DSD_FPRINTF(stderr, "%s: entry %d back changed\n", what, SEEDED - i);
                rc = 1;
            }
        }
    }
    rig_free(&r);
    return rc;
}

static int
test_readback_from_before_a_flush_is_not_the_streams(void) {
    int rc = 0;
    rc |= run_flush_accept("re-read, no flush", READBACK + 10, -1, 0U);
    rc |= run_flush_accept("re-read, flush 60 before the sync's end", READBACK + 10, 60, 30U);
    rc |= run_flush_accept("re-read, flush 90 before the sync's end", READBACK + 10, 90, 0U);
    rc |= run_flush_accept("re-read, flush 89 before the sync's end", READBACK + 10, 89, 1U);
    rc |= run_flush_accept("not re-read, no flush", READBACK - 10, -1, 0U);
    rc |= run_flush_accept("not re-read, flush 60 before the sync's end", READBACK - 10, 60, 30U);
    rc |= run_flush_accept("not re-read, flush 24 before the sync's end", READBACK - 10, 24, 66U);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_live_bs_and_ms_accepts_rebuild_every_reread_metric();
    rc |= test_float_symbol_file_accept_rebuilds_every_reread_metric();
    rc |= test_float_symbol_file_unusable_symbol_rereads_like_any_other();
    rc |= test_short_history_rebuilds_nothing();
    rc |= test_live_accept_across_a_clear_rebuilds_every_reread_metric();
    rc |= test_replay_accept_rebuilds_every_reread_metric();
    rc |= test_replay_accept_across_a_clear_rebuilds_every_reread_metric();
    rc |= test_readback_from_before_a_flush_is_not_the_streams();
    if (rc == 0) {
        DSD_FPRINTF(stdout, "FRAME_SYNC_DMR_REREAD_SOFT: OK\n");
    }
    return rc;
}
