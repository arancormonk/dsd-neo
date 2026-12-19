// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <dsd-neo/core/ambe_interleave.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/vocoder.h>
#include <dsd-neo/protocol/nxdn/nxdn_voice.h>

#include <stdint.h>
#include <stdio.h>

static int g_hard_calls;
static int g_soft_calls;
static int g_play_ms_calls;
static char g_last_hard[4][24];
static dsd_vocoder_soft_bit g_last_soft[4][24];
/* Every soft frame of a call, in order. */
static dsd_vocoder_soft_bit g_soft_frames[4][4][24];
static dsd_opts g_opts;
static dsd_state g_state;

static int
expect_int(const char* label, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", label, got, want);
        return 1;
    }
    return 0;
}

static void
reset_spies(void) {
    g_hard_calls = 0;
    g_soft_calls = 0;
    g_play_ms_calls = 0;
    DSD_MEMSET(g_last_hard, 0, sizeof(g_last_hard));
    DSD_MEMSET(g_last_soft, 0, sizeof(g_last_soft));
    DSD_MEMSET(g_soft_frames, 0xA5, sizeof(g_soft_frames));
}

static void
reset_decoder_objects(void) {
    DSD_MEMSET(&g_opts, 0, sizeof(g_opts));
    DSD_MEMSET(&g_state, 0, sizeof(g_state));
}

static void
fill_dibits(uint8_t dbuf[182], uint8_t reliab[182]) {
    for (int i = 0; i < 182; i++) {
        dbuf[i] = (uint8_t)(((i & 1) << 1) | ((i >> 1) & 1));
        reliab[i] = (uint8_t)(200 - i);
    }
}

void
processMbeFrame(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, char imbe_fr[8][23], char ambe_fr[4][24],
                char imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_NXDN);
    (void)opts;
    (void)state;
    (void)imbe_fr;
    (void)imbe7100_fr;
    g_hard_calls++;
    DSD_MEMCPY(g_last_hard, ambe_fr, sizeof(g_last_hard));
}

void
processMbeFrameSoft(dsd_opts* opts, dsd_state* state, dsd_voice_protocol protocol, dsd_vocoder_soft_bit imbe_fr[8][23],
                    dsd_vocoder_soft_bit ambe_fr[4][24], dsd_vocoder_soft_bit imbe7100_fr[7][24]) {
    assert(protocol == DSD_VOICE_PROTOCOL_NXDN);
    (void)opts;
    (void)state;
    (void)imbe_fr;
    (void)imbe7100_fr;
    if (g_soft_calls < 4) {
        DSD_MEMCPY(g_soft_frames[g_soft_calls], ambe_fr, sizeof(g_soft_frames[0]));
    }
    g_soft_calls++;
    DSD_MEMCPY(g_last_soft, ambe_fr, sizeof(g_last_soft));
}

void
playSynthesizedVoiceMS(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_play_ms_calls++;
}

static int
test_hard_voice_modes(void) {
    int err = 0;
    uint8_t dbuf[182];
    uint8_t reliab[182];

    reset_decoder_objects();
    fill_dibits(dbuf, reliab);

    reset_spies();
    nxdn_voice(&g_opts, &g_state, 1, dbuf, NULL);
    err |= expect_int("voice 1 hard frames", g_hard_calls, 2);
    err |= expect_int("voice 1 short playback", g_play_ms_calls, 2);
    err |= expect_int("voice 1 final high bit", g_last_hard[0][23], (dbuf[74] >> 1) & 1);
    err |= expect_int("voice 1 final low bit", g_last_hard[0][5], dbuf[74] & 1);

    reset_spies();
    reset_decoder_objects();
    nxdn_voice(&g_opts, &g_state, 2, dbuf, NULL);
    err |= expect_int("voice 2 hard frames", g_hard_calls, 2);
    err |= expect_int("voice 2 starts at second half high bit", g_last_hard[0][23], (dbuf[146] >> 1) & 1);
    err |= expect_int("voice 2 starts at second half low bit", g_last_hard[0][5], dbuf[146] & 1);

    reset_spies();
    reset_decoder_objects();
    // Float output (-y) plays through the same mono mixer (#652).
    g_opts.floating_point = 1;
    nxdn_voice(&g_opts, &g_state, 3, dbuf, NULL);
    err |= expect_int("voice 3 hard frames", g_hard_calls, 4);
    err |= expect_int("voice 3 float output plays the mono mixer", g_play_ms_calls, 4);

    reset_spies();
    nxdn_voice(&g_opts, &g_state, 0, dbuf, NULL);
    err |= expect_int("voice 0 does not decode", g_hard_calls, 0);
    err |= expect_int("voice 0 does not play", g_play_ms_calls, 0);

    return err;
}

/* A frame body and each dibit's two confidences ([0] its high bit's, [1] its low bit's), every one of them its own and
   the two of a dibit always apart; passed through a const view, as the frame reader passes its own. */
typedef struct {
    uint8_t dbuf[182];
    uint8_t bit_reliab[182][2];
} nxdn_voice_fixture;

static void
fill_fixture(nxdn_voice_fixture* fx) {
    uint8_t unused[182];
    fill_dibits(fx->dbuf, unused);
    for (int i = 0; i < 182; i++) {
        fx->bit_reliab[i][0] = (uint8_t)(i + 1);
        fx->bit_reliab[i][1] = (uint8_t)((i + 101) & 0xFF);
    }
}

/* Whether soft frame @p got is voice frame @p frame (0..3, 36 dibits each after the 8 LICH and 30 SACCH dibits) of
   @p fx: every bit in its AMBE 2450 cell with its own bit's confidence, the unreached cells bit 0 at confidence 0. */
static int
expect_soft_frame(const char* label, const dsd_vocoder_soft_bit got[4][24], const nxdn_voice_fixture* fx, int frame) {
    dsd_vocoder_soft_bit want[4][24];
    DSD_MEMSET(want, 0, sizeof(want));
    for (int i = 0; i < DSD_AMBE_2450_DIBITS; i++) {
        const dsd_ambe_2450_dibit_map_entry* map = &dsd_ambe_2450_dibit_map[i];
        const int at = 38 + (frame * 36) + i;
        want[map->high_row][map->high_col].bit = (uint8_t)((fx->dbuf[at] >> 1) & 1);
        want[map->high_row][map->high_col].reliability = fx->bit_reliab[at][0];
        want[map->low_row][map->low_col].bit = (uint8_t)(fx->dbuf[at] & 1);
        want[map->low_row][map->low_col].reliability = fx->bit_reliab[at][1];
    }
    int err = 0;
    for (int row = 0; row < 4; row++) {
        for (int col = 0; col < 24; col++) {
            if (got[row][col].bit != want[row][col].bit || got[row][col].reliability != want[row][col].reliability) {
                DSD_FPRINTF(stderr, "%s: frame %d cell [%d][%d] got bit %u conf %u want bit %u conf %u\n", label, frame,
                            row, col, got[row][col].bit, got[row][col].reliability, want[row][col].bit,
                            want[row][col].reliability);
                err = 1;
            }
        }
    }
    return err;
}

/* Issue #1123: each voice bit takes its own bit's confidence, the high bit of a dibit the first and the low bit the
   second, in every voice mode; mode 0 decodes nothing. */
static int
test_soft_reliability_is_per_bit(void) {
    int err = 0;

    static const struct {
        int voice;
        int first;
        int frames;
    } k_modes[] = {{1, 0, 2}, {2, 2, 2}, {3, 0, 4}, {0, 0, 0}};

    static nxdn_voice_fixture fx;
    fill_fixture(&fx);
    const nxdn_voice_fixture* view = &fx;

    for (size_t m = 0; m < sizeof(k_modes) / sizeof(k_modes[0]); m++) {
        char label[64];
        reset_decoder_objects();
        reset_spies();
        nxdn_voice(&g_opts, &g_state, k_modes[m].voice, fx.dbuf, view->bit_reliab);
        DSD_SNPRINTF(label, sizeof(label), "voice %d soft frames", k_modes[m].voice);
        err |= expect_int(label, g_soft_calls, k_modes[m].frames);
        DSD_SNPRINTF(label, sizeof(label), "voice %d no hard frames", k_modes[m].voice);
        err |= expect_int(label, g_hard_calls, 0);
        DSD_SNPRINTF(label, sizeof(label), "voice %d playback", k_modes[m].voice);
        err |= expect_int(label, g_play_ms_calls, k_modes[m].frames);
        for (int f = 0; f < k_modes[m].frames && f < g_soft_calls; f++) {
            DSD_SNPRINTF(label, sizeof(label), "voice %d frame %d", k_modes[m].voice, f);
            err |= expect_soft_frame(label, (const dsd_vocoder_soft_bit(*)[24])g_soft_frames[f], view,
                                     k_modes[m].first + f);
        }
    }
    return err;
}

int
main(void) {
    int err = 0;

    err |= test_hard_voice_modes();
    err |= test_soft_reliability_is_per_bit();

    if (err == 0) {
        DSD_FPRINTF(stdout, "NXDN_VOICE_MAPPING: OK\n");
    }
    return err;
}
