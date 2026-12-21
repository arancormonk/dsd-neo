// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/sync_patterns.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/runtime/frame_sync_hooks.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "frame_sync_internal.h"
#include "frame_sync_state_buffers.h"

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#endif

static size_t g_symbol_index;
static const char* g_sync_pattern = DMR_BS_DATA_SYNC;
/* The symbol a carrier boundary runs at, SIZE_MAX for none: inside its read (an I/Q replay retune, which the real
   reader runs while that symbol's samples are read, so the symbol straddles the two carriers), or, with
   g_boundary_between, just before its read (an input switch or a menu tune the engine runs between reads). */
static size_t g_boundary_at = SIZE_MAX;
static int g_boundary_between;
static int g_count_symbols;
/* A read that commits no symbol (a live read whose samples did not make one): the count stays, the hunt goes on. */
static size_t g_uncounted_at = SIZE_MAX;

static float
symbol_level_for_dibit(char dibit) {
    return (dibit == '3') ? -3.0f : 3.0f;
}

float
getSymbol(dsd_opts* opts, dsd_state* state, int have_sync) { // NOLINT(misc-use-internal-linkage)
    (void)opts;
    (void)have_sync;

    if (g_symbol_index == g_boundary_at) {
        state->symbol_read_active = g_boundary_between ? 0U : 1U;
        dsd_state_note_carrier_change(state);
        state->symbol_read_active = 0U;
    }
    const size_t pattern_len = strlen(g_sync_pattern);
    char dibit = (g_symbol_index < pattern_len) ? g_sync_pattern[g_symbol_index] : '1';
    g_symbol_index++;

    float symbol = symbol_level_for_dibit(dibit);
    dsd_symbol_history_push(state, symbol);
    state->symbol_clock++;
    if (g_count_symbols && g_symbol_index != g_uncounted_at) {
        state->symbolcnt++; /* as the real reader counts them; the cases that predate this keep it fixed */
    }
    return symbol;
}

typedef struct {
    const char* label;
    const char* pattern;
    const char* expected_ftype;
    int frame_dmr;
    int frame_dstar;
    int frame_provoice;
    int frame_x2tdma;
    int frame_ysf;
    int frame_dpmr;
    int frame_nxdn48;
    int frame_nxdn96;
    int inverted_x2tdma;
    int inverted_dpmr;
    int profile_index;
    int initial_lastsynctype;
    int expected_sync;
    int expected_inverted_ysf;
} SymbolSyncCase;

typedef struct {
    const char* label;
    const char* pattern;
    int inverted_dmr;
    int initial_lastsynctype;
    int expected_sync;
    int expected_directmode;
    int expected_firstframe;
    const char* expected_ftype;
} DmrSyncCase;

static void
init_common_wav_opts_state(dsd_opts* opts, dsd_state* state) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));

    opts->audio_in_type = AUDIO_IN_WAV;
    opts->wav_sample_rate = 96000;
    opts->wav_decimator = 48000;
    opts->mod_cli_lock = 1;
    opts->mod_gfsk = 1;
    opts->msize = 1;
    opts->ssize = 128;
    opts->frame_dstar = 1;
    opts->frame_x2tdma = 1;
    opts->frame_p25p1 = 1;
    opts->frame_p25p2 = 1;
    opts->frame_nxdn48 = 1;
    opts->frame_nxdn96 = 1;
    opts->frame_dmr = 1;
    opts->frame_dpmr = 1;
    opts->frame_provoice = 1;
    opts->frame_ysf = 1;
    opts->frame_m17 = 1;

    state->rf_mod = 2;
    state->samplesPerSymbol = 20;
    state->symbolCenter = 9;
    state->p25_p2_active_slot = -1;
    state->center = 0.0f;
    state->min = -3.0f;
    state->max = 3.0f;
    state->lmid = -2.0f;
    state->umid = 2.0f;
    state->minref = -2.4f;
    state->maxref = 2.4f;
}

static void
set_profile_timing(const dsd_opts* opts, dsd_state* state, int profile_index) {
    static const int symbol_rates[] = {4800, 2400, 9600, 6000, 4800};
    const int profile_count = (int)(sizeof(symbol_rates) / sizeof(symbol_rates[0]));
    const int safe_profile_index = (profile_index >= 0 && profile_index < profile_count) ? profile_index : 0;
    const int demod_rate = dsd_opts_current_input_timing_rate(opts);
    state->samplesPerSymbol = dsd_opts_compute_sps_rate(opts, symbol_rates[safe_profile_index], demod_rate);
    state->symbolCenter = dsd_opts_symbol_center(state->samplesPerSymbol);
}

static int
run_symbol_sync_case(const SymbolSyncCase* tc) {
    static dsd_opts opts;
    static dsd_state state;
    init_common_wav_opts_state(&opts, &state);

    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate frame-sync state buffers\n");
        return 1;
    }

    opts.inverted_x2tdma = tc->inverted_x2tdma;
    opts.inverted_dpmr = tc->inverted_dpmr;
    state.sps_hunt_idx = tc->profile_index;
    set_profile_timing(&opts, &state, tc->profile_index);
    state.lastsynctype = tc->initial_lastsynctype;
    g_symbol_index = 0U;
    g_sync_pattern = tc->pattern;
    dsd_frame_sync_reset_mod_state();

    int sync = getFrameSync(&opts, &state);
    int rc = 0;
    if (sync != tc->expected_sync) {
        DSD_FPRINTF(stderr, "%s returned %d, expected %d\n", tc->label, sync, tc->expected_sync);
        rc = 1;
    }
    if (state.lastsynctype != tc->expected_sync) {
        DSD_FPRINTF(stderr, "%s lastsynctype %d, expected %d\n", tc->label, state.lastsynctype, tc->expected_sync);
        rc = 1;
    }
    if (state.carrier != 1) {
        DSD_FPRINTF(stderr, "%s did not set carrier lock\n", tc->label);
        rc = 1;
    }
    if (tc->expected_ftype && strcmp(state.ftype, tc->expected_ftype) != 0) {
        DSD_FPRINTF(stderr, "%s ftype '%s', expected '%s'\n", tc->label, state.ftype, tc->expected_ftype);
        rc = 1;
    }
    if (tc->frame_ysf && opts.inverted_ysf != tc->expected_inverted_ysf) {
        DSD_FPRINTF(stderr, "%s inverted_ysf %d, expected %d\n", tc->label, opts.inverted_ysf,
                    tc->expected_inverted_ysf);
        rc = 1;
    }

    free_state_buffers(&state);
    return rc;
}

static int
run_dmr_sync_case(const DmrSyncCase* tc) {
    static dsd_opts opts;
    static dsd_state state;
    init_common_wav_opts_state(&opts, &state);

    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate DMR frame-sync state buffers\n");
        return 1;
    }

    opts.frame_dmr = 1;
    opts.inverted_dmr = tc->inverted_dmr;
    state.lastsynctype = tc->initial_lastsynctype;
    g_symbol_index = 0U;
    g_sync_pattern = tc->pattern;
    dsd_frame_sync_reset_mod_state();

    int sync = getFrameSync(&opts, &state);
    int rc = 0;
    if (sync != tc->expected_sync) {
        DSD_FPRINTF(stderr, "%s returned %d, expected %d\n", tc->label, sync, tc->expected_sync);
        rc = 1;
    }
    if (state.lastsynctype != tc->expected_sync) {
        DSD_FPRINTF(stderr, "%s lastsynctype %d, expected %d\n", tc->label, state.lastsynctype, tc->expected_sync);
        rc = 1;
    }
    if (state.directmode != tc->expected_directmode) {
        DSD_FPRINTF(stderr, "%s directmode %d, expected %d\n", tc->label, state.directmode, tc->expected_directmode);
        rc = 1;
    }
    if (state.firstframe != tc->expected_firstframe) {
        DSD_FPRINTF(stderr, "%s firstframe %d, expected %d\n", tc->label, state.firstframe, tc->expected_firstframe);
        rc = 1;
    }
    if (state.carrier != 1) {
        DSD_FPRINTF(stderr, "%s did not set carrier lock\n", tc->label);
        rc = 1;
    }
    if (tc->expected_ftype && strcmp(state.ftype, tc->expected_ftype) != 0) {
        DSD_FPRINTF(stderr, "%s ftype '%s', expected '%s'\n", tc->label, state.ftype, tc->expected_ftype);
        rc = 1;
    }

    free_state_buffers(&state);
    return rc;
}

static int
run_dmr_wav_rate_case(void) {
    SymbolSyncCase tc = {
        .label = "DMR WAV sync",
        .pattern = DMR_BS_DATA_SYNC,
        .frame_dmr = 1,
        .expected_sync = DSD_SYNC_DMR_BS_DATA_POS,
    };
    int rc = run_symbol_sync_case(&tc);
    if (rc != 0) {
        return rc;
    }

    static dsd_opts opts;
    static dsd_state state;
    init_common_wav_opts_state(&opts, &state);
    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate DMR timing frame-sync state buffers\n");
        return 1;
    }
    opts.frame_dmr = 1;
    g_symbol_index = 0U;
    g_sync_pattern = DMR_BS_DATA_SYNC;
    dsd_frame_sync_reset_mod_state();
    state.symbol_timing_symbol_rate_hz = 1234;
    (void)getFrameSync(&opts, &state);
    if (state.samplesPerSymbol != 20 || state.symbolCenter != 9) {
        DSD_FPRINTF(stderr, "DMR WAV timing changed to sps=%d center=%d, expected 20/9\n", state.samplesPerSymbol,
                    state.symbolCenter);
        rc = 1;
    }
    /* DMR's sync handler times the decoder for 4800 symbols/s and records it (issue #1027). */
    if (state.symbol_timing_symbol_rate_hz != 4800) {
        DSD_FPRINTF(stderr, "DMR WAV timing records %d symbols/s, expected 4800\n", state.symbol_timing_symbol_rate_hz);
        rc = 1;
    }
    free_state_buffers(&state);
    return rc;
}

static int
run_dmr_sync_variant_matrix(void) {
    static const DmrSyncCase cases[] = {
        {
            .label = "DMR MS data",
            .pattern = DMR_MS_DATA_SYNC,
            .expected_sync = DSD_SYNC_DMR_MS_DATA,
            .expected_directmode = 0,
            .expected_firstframe = 0,
            .expected_ftype = "DMR MS",
        },
        {
            .label = "DMR MS voice inverted",
            .pattern = DMR_MS_VOICE_SYNC,
            .inverted_dmr = 1,
            .expected_sync = DSD_SYNC_DMR_MS_DATA,
            .expected_directmode = 0,
            .expected_firstframe = 0,
            .expected_ftype = "DMR MS",
        },
        {
            .label = "DMR BS voice",
            .pattern = DMR_BS_VOICE_SYNC,
            .initial_lastsynctype = DSD_SYNC_NONE,
            .expected_sync = DSD_SYNC_DMR_BS_VOICE_POS,
            .expected_directmode = 0,
            .expected_firstframe = 1,
            .expected_ftype = "DMR ",
        },
        {
            .label = "DMR BS voice inverted",
            .pattern = DMR_BS_VOICE_SYNC,
            .inverted_dmr = 1,
            .expected_sync = DSD_SYNC_DMR_BS_DATA_NEG,
            .expected_directmode = 0,
            .expected_firstframe = 0,
            .expected_ftype = "DMR ",
        },
        {
            .label = "DMR direct TS1 data",
            .pattern = DMR_DIRECT_MODE_TS1_DATA_SYNC,
            .expected_sync = DSD_SYNC_DMR_MS_DATA,
            .expected_directmode = 1,
            .expected_firstframe = 0,
            .expected_ftype = "DMR ",
        },
        {
            .label = "DMR direct TS2 data inverted",
            .pattern = DMR_DIRECT_MODE_TS2_DATA_SYNC,
            .inverted_dmr = 1,
            .initial_lastsynctype = DSD_SYNC_NONE,
            .expected_sync = DSD_SYNC_DMR_MS_VOICE,
            .expected_directmode = 1,
            .expected_firstframe = 1,
            .expected_ftype = "DMR ",
        },
        {
            .label = "DMR direct TS1 voice",
            .pattern = DMR_DIRECT_MODE_TS1_VOICE_SYNC,
            .initial_lastsynctype = DSD_SYNC_NONE,
            .expected_sync = DSD_SYNC_DMR_MS_VOICE,
            .expected_directmode = 1,
            .expected_firstframe = 1,
            .expected_ftype = "DMR ",
        },
        {
            .label = "DMR direct TS2 voice inverted",
            .pattern = DMR_DIRECT_MODE_TS2_VOICE_SYNC,
            .inverted_dmr = 1,
            .expected_sync = DSD_SYNC_DMR_MS_DATA,
            .expected_directmode = 1,
            .expected_firstframe = 0,
            .expected_ftype = "DMR ",
        },
    };

    int rc = 0;
    for (size_t i = 0; i < (sizeof(cases) / sizeof(cases[0])); i++) {
        rc |= run_dmr_sync_case(&cases[i]);
    }
    return rc;
}

static int
run_wav_protocol_sync_matrix(void) {
    static const SymbolSyncCase cases[] = {
        {
            .label = "P25 Phase 1 positive",
            .pattern = P25P1_SYNC,
            .expected_sync = DSD_SYNC_P25P1_POS,
            .expected_ftype = "P25 Phase 1",
        },
        {
            .label = "P25 Phase 1 negative",
            .pattern = INV_P25P1_SYNC,
            .expected_sync = DSD_SYNC_P25P1_NEG,
            .expected_ftype = "P25 Phase 1",
        },
        {
            .label = "P25 Phase 2 positive",
            .pattern = P25P2_SYNC,
            .profile_index = 3,
            .expected_sync = DSD_SYNC_P25P2_POS,
        },
        {
            .label = "P25 Phase 2 negative",
            .pattern = INV_P25P2_SYNC,
            .profile_index = 3,
            .expected_sync = DSD_SYNC_P25P2_NEG,
        },
        {
            .label = "DSTAR voice positive",
            .pattern = DSTAR_SYNC,
            .frame_dstar = 1,
            .profile_index = 4,
            .expected_sync = DSD_SYNC_DSTAR_VOICE_POS,
            .expected_ftype = "DSTAR ",
        },
        {
            .label = "DSTAR voice negative",
            .pattern = INV_DSTAR_SYNC,
            .frame_dstar = 1,
            .profile_index = 4,
            .expected_sync = DSD_SYNC_DSTAR_VOICE_NEG,
            .expected_ftype = "DSTAR ",
        },
        {
            .label = "DSTAR header positive",
            .pattern = DSTAR_HD,
            .frame_dstar = 1,
            .profile_index = 4,
            .expected_sync = DSD_SYNC_DSTAR_HD_POS,
            .expected_ftype = "DSTAR_HD ",
        },
        {
            .label = "DSTAR header negative",
            .pattern = INV_DSTAR_HD,
            .frame_dstar = 1,
            .profile_index = 4,
            .expected_sync = DSD_SYNC_DSTAR_HD_NEG,
            .expected_ftype = " DSTAR_HD",
        },
        {
            .label = "ProVoice positive",
            .pattern = PROVOICE_SYNC,
            .frame_provoice = 1,
            .profile_index = 2,
            .expected_sync = DSD_SYNC_PROVOICE_POS,
            .expected_ftype = "ProVoice ",
        },
        {
            .label = "ProVoice negative",
            .pattern = INV_PROVOICE_SYNC,
            .frame_provoice = 1,
            .profile_index = 2,
            .expected_sync = DSD_SYNC_PROVOICE_NEG,
            .expected_ftype = "ProVoice ",
        },
        {
            .label = "EDACS positive",
            .pattern = INV_EDACS_SYNC,
            .frame_provoice = 1,
            .profile_index = 2,
            .expected_sync = DSD_SYNC_EDACS_POS,
        },
        {
            .label = "EDACS negative",
            .pattern = EDACS_SYNC,
            .frame_provoice = 1,
            .profile_index = 2,
            .expected_sync = DSD_SYNC_EDACS_NEG,
        },
    };

    int rc = 0;
    for (size_t i = 0; i < (sizeof(cases) / sizeof(cases[0])); i++) {
        rc |= run_symbol_sync_case(&cases[i]);
    }
    return rc;
}

static int
run_wav_protocol_extended_sync_matrix(void) {
    static const SymbolSyncCase cases[] = {
        {
            .label = "X2-TDMA BS data",
            .pattern = X2TDMA_BS_DATA_SYNC,
            .frame_x2tdma = 1,
            .profile_index = 0, /* 4800/4, the P25 Phase 1 rate X2-TDMA runs at (discussion #717) */
            .expected_sync = DSD_SYNC_X2TDMA_DATA_POS,
            .expected_ftype = "X2-TDMA",
        },
        {
            .label = "X2-TDMA BS voice inverted maps to data-neg",
            .pattern = X2TDMA_BS_VOICE_SYNC,
            .frame_x2tdma = 1,
            .inverted_x2tdma = 1,
            .profile_index = 0,
            .expected_sync = DSD_SYNC_X2TDMA_DATA_NEG,
            .expected_ftype = "X2-TDMA",
        },
        {
            .label = "YSF positive",
            .pattern = FUSION_SYNC,
            .frame_ysf = 1,
            .initial_lastsynctype = DSD_SYNC_YSF_POS,
            .expected_sync = DSD_SYNC_YSF_POS,
            .expected_inverted_ysf = 0,
        },
        {
            .label = "YSF negative",
            .pattern = INV_FUSION_SYNC,
            .frame_ysf = 1,
            .initial_lastsynctype = DSD_SYNC_YSF_NEG,
            .expected_sync = DSD_SYNC_YSF_NEG,
            .expected_inverted_ysf = 1,
        },
        {
            .label = "dPMR FS2 positive",
            .pattern = DPMR_FRAME_SYNC_2,
            .frame_dpmr = 1,
            .profile_index = 1,
            .expected_sync = DSD_SYNC_DPMR_FS2_POS,
            .expected_ftype = "dPMR ",
        },
        {
            .label = "dPMR FS2 negative",
            .pattern = INV_DPMR_FRAME_SYNC_2,
            .frame_dpmr = 1,
            .inverted_dpmr = 1,
            .profile_index = 1,
            .expected_sync = DSD_SYNC_DPMR_FS2_NEG,
            .expected_ftype = "dPMR ",
        },
    };

    int rc = 0;
    for (size_t i = 0; i < (sizeof(cases) / sizeof(cases[0])); i++) {
        rc |= run_symbol_sync_case(&cases[i]);
    }
    return rc;
}

static int
run_nxdn_two_pass_case(const char* label, const char* pattern, int frame_nxdn48, int frame_nxdn96, int expected_sync) {
    static dsd_opts opts;
    static dsd_state state;
    init_common_wav_opts_state(&opts, &state);

    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate NXDN frame-sync state buffers\n");
        return 1;
    }

    state.sps_hunt_idx = frame_nxdn48 ? 1 : (frame_nxdn96 ? 0 : state.sps_hunt_idx);
    set_profile_timing(&opts, &state, state.sps_hunt_idx);
    dsd_frame_sync_reset_mod_state();

    g_symbol_index = 0U;
    g_sync_pattern = pattern;
    const uint32_t first_pass_start = state.symbolcnt;
    int sync = getFrameSync(&opts, &state);
    const uint32_t first_pass_symbols = state.symbolcnt - first_pass_start;
    int rc = 0;
    if (sync != DSD_SYNC_NONE) {
        DSD_FPRINTF(stderr, "%s first pass returned %d, expected no confirmed sync\n", label, sync);
        rc = 1;
    }
    if (state.lastsynctype != expected_sync) {
        DSD_FPRINTF(stderr, "%s first pass lastsynctype %d, expected staged %d\n", label, state.lastsynctype,
                    expected_sync);
        rc = 1;
    }

    /* NXDN96's second FSW counts only a frame after the first: the pass reads as far as the first did, so start it
       where its sync word lands 192 symbols on. */
    const int passes = 2;
    for (int pass = 2; pass <= passes; pass++) {
        g_symbol_index = 0U;
        if (frame_nxdn96) {
            const uint8_t last_hit =
                (uint8_t)((state.nxdn96_sync.hits.next + DSD_SYNC_HIT_HISTORY_LEN - 1U) % DSD_SYNC_HIT_HISTORY_LEN);
            state.symbolcnt =
                state.nxdn96_sync.hits.symbolcnt[last_hit] + DSD_FRAME_SYNC_NXDN_FRAME_SYMBOLS - first_pass_symbols;
        }
        sync = getFrameSync(&opts, &state);
        const int want = pass == passes ? expected_sync : DSD_SYNC_NONE;
        if (sync != want) {
            DSD_FPRINTF(stderr, "%s pass %d returned %d, expected %d\n", label, pass, sync, want);
            rc = 1;
        }
    }
    if (state.lastsynctype != expected_sync) {
        DSD_FPRINTF(stderr, "%s second pass lastsynctype %d, expected %d\n", label, state.lastsynctype, expected_sync);
        rc = 1;
    }
    if (state.offset <= 0) {
        DSD_FPRINTF(stderr, "%s did not record a positive sync offset\n", label);
        rc = 1;
    }

    free_state_buffers(&state);
    return rc;
}

static int
run_nxdn_sync_confirmation_matrix(void) {
    int rc = 0;
    rc |= run_nxdn_two_pass_case("NXDN48 positive FSW", NXDN_FSW, 1, 0, DSD_SYNC_NXDN_POS);
    rc |= run_nxdn_two_pass_case("NXDN96 negative FSW", INV_NXDN_FSW, 0, 1, DSD_SYNC_NXDN_NEG);
    return rc;
}

/* A carrier boundary while the hunt reads (an I/Q replay retune inside getSymbol()): a sync word that ends soon after
   it heads a frame whose decoder reads back from before the sync (DMR's 66 buffered dibits, X2-TDMA's 144, TETRA's
   block 1) what the carrier left sent, so such a sync is held until everything that protocol reads back is the new
   carrier's; the next one is taken. A protocol that reads nothing before its sync (P25 Phase 1) takes a sync word of
   the new carrier at once: holding it would lose the frame (an HDU's call and encryption metadata). */
static int
run_boundary_sync(const char* label, const char* sync, int expected_sync, int profile_index, size_t lead_fill,
                  size_t boundary_at, size_t want_at) {
    static dsd_opts opts;
    static dsd_state state;
    static char pattern[160 + 24 + 200 + 24 + 1];
    const size_t sync_len = strlen(sync);
    DSD_MEMSET(pattern, '1', lead_fill);
    DSD_MEMCPY(pattern + lead_fill, sync, sync_len);
    DSD_MEMSET(pattern + lead_fill + sync_len, '1', 200U);
    DSD_MEMCPY(pattern + lead_fill + sync_len + 200U, sync, sync_len);
    pattern[lead_fill + (2U * sync_len) + 200U] = '\0';

    init_common_wav_opts_state(&opts, &state);
    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate frame-sync state buffers\n");
        return 1;
    }
    opts.frame_dstar = opts.frame_x2tdma = opts.frame_p25p1 = opts.frame_p25p2 = opts.frame_dmr = 0;
    opts.frame_nxdn48 = opts.frame_nxdn96 = opts.frame_dpmr = opts.frame_provoice = 0;
    opts.frame_ysf = opts.frame_m17 = 0;
    if (DSD_SYNC_IS_DMR(expected_sync)) {
        opts.frame_dmr = 1;
    } else if (DSD_SYNC_IS_P25P1(expected_sync)) {
        opts.frame_p25p1 = 1;
    } else {
        opts.frame_x2tdma = 1;
    }
    state.sps_hunt_idx = profile_index;
    set_profile_timing(&opts, &state, profile_index);
    g_symbol_index = 0U;
    g_sync_pattern = pattern;
    g_boundary_at = boundary_at;
    dsd_frame_sync_reset_mod_state();

    const int got = getFrameSync(&opts, &state);
    int rc = 0;
    if (got != expected_sync || g_symbol_index != want_at) {
        DSD_FPRINTF(stderr, "%s: sync %d after %zu symbols, expected %d after %zu\n", label, got, g_symbol_index,
                    expected_sync, want_at);
        rc = 1;
    }
    free_state_buffers(&state);
    g_boundary_at = SIZE_MAX;
    return rc;
}

static int
run_sync_after_carrier_boundary_case(void) {
    int rc = 0;
    rc |= run_boundary_sync("dmr, no boundary", DMR_BS_DATA_SYNC, DSD_SYNC_DMR_BS_DATA_POS, 0, 0U, SIZE_MAX, 24U);
    rc |= run_boundary_sync("dmr, boundary inside the first sync", DMR_BS_DATA_SYNC, DSD_SYNC_DMR_BS_DATA_POS, 0, 0U,
                            10U, 248U);
    rc |= run_boundary_sync("p25 phase 1 right after a boundary", P25P1_SYNC, DSD_SYNC_P25P1_POS, 0, 32U, 30U, 56U);
    /* At the exact edge: a sync word whose 24 symbols all follow a change between reads is taken; one whose first
       symbol was being read when the change ran is not (the next is), and one that starts on the symbol after is. */
    g_boundary_between = 1;
    rc |= run_boundary_sync("p25 sync right after a change between reads", P25P1_SYNC, DSD_SYNC_P25P1_POS, 0, 30U, 30U,
                            54U);
    g_boundary_between = 0;
    rc |= run_boundary_sync("p25 sync from the symbol a change ran inside", P25P1_SYNC, DSD_SYNC_P25P1_POS, 0, 30U, 30U,
                            278U);
    rc |= run_boundary_sync("p25 sync right after the symbol a change ran inside", P25P1_SYNC, DSD_SYNC_P25P1_POS, 0,
                            30U, 29U, 54U);
    rc |= run_boundary_sync("x2-tdma right after a boundary", X2TDMA_BS_DATA_SYNC, DSD_SYNC_X2TDMA_DATA_POS, 3, 32U,
                            30U, 280U);
    /* Each burst by what its own decoder reads back: an X2-TDMA data burst 90 dibits, a voice burst 144. A data sync
       whose 90 are all the new carrier's is taken; a voice sync there is not (the next is). */
    g_boundary_between = 1;
    rc |= run_boundary_sync("x2-tdma data after 90 new symbols", X2TDMA_BS_DATA_SYNC, DSD_SYNC_X2TDMA_DATA_POS, 3, 100U,
                            34U, 124U);
    rc |= run_boundary_sync("x2-tdma voice after 90 new symbols", X2TDMA_BS_VOICE_SYNC, DSD_SYNC_X2TDMA_VOICE_POS, 3,
                            100U, 34U, 348U);
    g_boundary_between = 0;
    /* NXDN reads its frame forward from its 10-symbol sync word: one wholly the new carrier's is taken at once (its
       first sighting stages it). */
    g_boundary_at = 0U;
    g_boundary_between = 1;
    rc |= run_nxdn_two_pass_case("NXDN48 sync right after a change", NXDN_FSW, 1, 0, DSD_SYNC_NXDN_POS);
    g_boundary_at = SIZE_MAX;
    g_boundary_between = 0;
    return rc;
}

static int g_no_carrier_calls;

static void
count_no_carrier(dsd_opts* opts, dsd_state* state) {
    (void)opts;
    (void)state;
    g_no_carrier_calls++;
}

/* A P25p1 CQPSK trial that has decoded nothing hands the rest of its dwell back to C4FM halfway through it. The dwell
   goes on: getFrameSync() rebuilds its window and keeps hunting, rather than returning no-sync, which the engine's
   reception loop answers with noCarrier() (live_scanner_main_loop()) -- ending calls and resetting frame state
   halfway through a dwell that has not expired. Driven the way that loop drives it: a no-sync return is answered with
   the installed no_carrier hook, which is what the engine installs noCarrier() as. A DMR carrier a few symbols after
   the handback is taken on the C4FM chain inside the same call. So too when the handback point falls on the symbol the
   matchless-pass timeout fires on (@p lead symbols of nothing, the counter that many short of it: a frame whose NID
   failed left it there), which steps the hunt itself. */
static int
run_cqpsk_handback_keeps_hunting_case(int lead) {
    static dsd_opts opts;
    static dsd_state state;
    static char pattern[DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS + 64];
    init_common_wav_opts_state(&opts, &state);
    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate handback state buffers\n");
        return 1;
    }
    opts.mod_cli_lock = 0;
    opts.mod_gfsk = 0;
    state.sps_hunt_idx = 0;
    set_profile_timing(&opts, &state, 0);
    dsd_frame_sync_reset_mod_state();
    state.rf_mod = 1;
    state.p25_p1_mod_probe_active = 1;
    const int dwell = dsd_frame_sync_sps_hunt_dwell_passes(&opts, &state) * DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS;
    state.sps_hunt_counter = dwell / 2 - (lead == 40 ? 5 : lead);

    DSD_MEMSET(pattern, '1', (size_t)lead);
    DSD_MEMCPY(pattern + lead, DMR_BS_DATA_SYNC, strlen(DMR_BS_DATA_SYNC) + 1);
    g_sync_pattern = pattern;
    g_symbol_index = 0U;
    g_no_carrier_calls = 0;
    dsd_frame_sync_hooks_set(&(dsd_frame_sync_hooks){.no_carrier = count_no_carrier});

    int sync = getFrameSync(&opts, &state);
    for (int calls = 1; sync == -1 && calls < 4; calls++) {
        dsd_frame_sync_hook_no_carrier(&opts, &state); /* the reception loop's noCarrier() after a no-sync return */
        sync = getFrameSync(&opts, &state);
    }
    dsd_frame_sync_hooks_set(NULL);
    g_sync_pattern = DMR_BS_DATA_SYNC;

    int rc = 0;
    if (state.p25_p1_mod_probe_active != 0 || state.rf_mod == 1) {
        DSD_FPRINTF(stderr, "CQPSK handback did not happen: probe=%d rf_mod=%d\n", state.p25_p1_mod_probe_active,
                    state.rf_mod);
        rc = 1;
    }
    if (g_no_carrier_calls != 0) {
        DSD_FPRINTF(stderr, "CQPSK handback (lead %d) ran noCarrier() %d time(s) inside the dwell\n", lead,
                    g_no_carrier_calls);
        rc = 1;
    }
    if (sync != DSD_SYNC_DMR_BS_DATA_POS) {
        DSD_FPRINTF(stderr, "CQPSK handback: getFrameSync() returned %d, expected the DMR sync\n", sync);
        rc = 1;
    }
    free_state_buffers(&state);
    return rc;
}

/* A P25p1 chain comparison whose other chain cannot sync the carrier at all -- an LSM simulcast carrier the C4FM chain
   is deaf to, against a CQPSK incumbent -- reaches the end of that chain's pass inside one getFrameSync() call, on
   the same symbol the matchless-pass timeout would fire. The comparison ends there, as a CQPSK trial's handback does:
   the incumbent gets the profile back, the window is rebuilt in place and the hunt goes on, rather than a no-sync
   return the engine answers with noCarrier() on a carrier that is still decoding. The incumbent's next frame is taken
   inside the same call. So too when a read in the pass committed no symbol, and the timeout's count of the symbols
   searched runs a symbol ahead of the comparison's count of those read (@p uncounted_at). */
static int
run_compare_trial_pass_keeps_hunting_case(size_t uncounted_at) {
    static dsd_opts opts;
    static dsd_state state;
    static int fake_rtl_context;

    enum { LEAD = DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS + 40 };

    static char pattern[LEAD + 32];
    init_common_wav_opts_state(&opts, &state);
    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate comparison state buffers\n");
        return 1;
    }
    opts.mod_cli_lock = 0;
    opts.mod_gfsk = 0;
    opts.audio_in_type = AUDIO_IN_RTL;
    state.rtl_ctx = (struct RtlSdrContext*)&fake_rtl_context;
    state.sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    set_profile_timing(&opts, &state, 0);
    dsd_frame_sync_reset_mod_state();
    state.symbolcnt = 50000U;
    /* CQPSK opened the comparison and read two frames after it with a gap; the C4FM pass starts now. */
    state.rf_mod = 0;
    state.p25_p1_mod_probe_active = 1;
    state.p25_p1_validated_rf_mod = 1;
    state.p25_p1_validated_symbolcnt = 49000U;
    dsd_p25p1_mod_compare* cmp = &state.p25_p1_mod_compare;
    cmp->phase = 2;
    cmp->incumbent_rf_mod = 1;
    cmp->incumbent_frames = 2;
    cmp->incumbent_read = 3U * 134U;
    cmp->trial_read = 0U;
    cmp->window_start = state.symbolcnt;
    cmp->counter_at_trial = state.sps_hunt_counter;
    cmp->seen_symbolcnt = state.p25_p1_validated_symbolcnt;
    cmp->carrier_seq = state.carrier_seq;

    DSD_MEMSET(pattern, '1', LEAD);
    DSD_MEMCPY(pattern + LEAD, P25P1_SYNC, strlen(P25P1_SYNC) + 1);
    g_sync_pattern = pattern;
    g_symbol_index = 0U;
    g_no_carrier_calls = 0;
    g_count_symbols = 1;
    g_uncounted_at = uncounted_at;
    dsd_frame_sync_hooks_set(&(dsd_frame_sync_hooks){.no_carrier = count_no_carrier});

    int sync = getFrameSync(&opts, &state);
    for (int calls = 1; sync == -1 && calls < 4; calls++) {
        dsd_frame_sync_hook_no_carrier(&opts, &state); /* the reception loop's noCarrier() after a no-sync return */
        sync = getFrameSync(&opts, &state);
    }
    dsd_frame_sync_hooks_set(NULL);
    g_sync_pattern = DMR_BS_DATA_SYNC;
    g_count_symbols = 0;
    g_uncounted_at = SIZE_MAX;

    int rc = 0;
    if (g_no_carrier_calls != 0) {
        DSD_FPRINTF(stderr, "comparison trial pass (uncounted read %zu) ran noCarrier() %d time(s) on a live carrier\n",
                    uncounted_at, g_no_carrier_calls);
        rc = 1;
    }
    if (cmp->phase != 0 || state.rf_mod != 1 || state.p25_p1_validated_rf_mod != 1 || !cmp->verdict_valid
        || cmp->verdict_rf_mod != 1) {
        DSD_FPRINTF(stderr, "comparison trial pass: phase=%d rf_mod=%d learned=%d verdict=%d/%d, expected CQPSK kept\n",
                    cmp->phase, state.rf_mod, state.p25_p1_validated_rf_mod, cmp->verdict_valid, cmp->verdict_rf_mod);
        rc = 1;
    }
    if (sync != DSD_SYNC_P25P1_POS || g_symbol_index != (size_t)LEAD + strlen(P25P1_SYNC)) {
        DSD_FPRINTF(stderr, "comparison trial pass: getFrameSync() returned %d after %zu symbols, expected P25p1\n",
                    sync, g_symbol_index);
        rc = 1;
    }
    free_state_buffers(&state);
    return rc;
}

/* A modulation lock applied live (a config's demod = "qpsk", the UI's modulation chip) while a CQPSK probe, or a chain
   comparison, is in flight ends it: the lock owns the demodulator, so the trial's handback, which would put the decoder
   and the front end on C4FM halfway through the dwell, does not run, and neither does the comparison's next pass. */
static int
run_lock_ends_probe_case(int comparing) {
    static dsd_opts opts;
    static dsd_state state;
    static void* fake_ctx[2];
    static char pattern[128];
    init_common_wav_opts_state(&opts, &state);
    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate lock state buffers\n");
        return 1;
    }
    opts.mod_cli_lock = 0;
    opts.mod_gfsk = 0;
    opts.audio_in_type = AUDIO_IN_RTL;
    state.rtl_ctx = (struct RtlSdrContext*)fake_ctx;
    state.sps_hunt_idx = 0;
    set_profile_timing(&opts, &state, 0);
    dsd_frame_sync_reset_mod_state();
    state.rf_mod = 1;
    state.p25_p1_mod_probe_active = 1;
    if (comparing) {
        state.p25_p1_mod_compare.phase = 1;
        state.p25_p1_mod_compare.incumbent_rf_mod = 1;
        state.p25_p1_mod_compare.carrier_seq = state.carrier_seq;
        state.p25_p1_validated_rf_mod = 1;
    }
    const int dwell = dsd_frame_sync_sps_hunt_dwell_passes(&opts, &state) * DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS;
    state.sps_hunt_counter = dwell / 2 - 5;
    /* The lock arrives: -mq. */
    opts.mod_cli_lock = 1;
    opts.mod_qpsk = 1;
    opts.mod_c4fm = 0;

    DSD_MEMSET(pattern, '1', 40);
    DSD_MEMCPY(pattern + 40, DMR_BS_DATA_SYNC, strlen(DMR_BS_DATA_SYNC) + 1);
    g_sync_pattern = pattern;
    g_symbol_index = 0U;
    (void)getFrameSync(&opts, &state);
    g_sync_pattern = DMR_BS_DATA_SYNC;

    int rc = 0;
    if (state.rf_mod != 1 || state.p25_p1_mod_probe_active != 0 || state.p25_p1_mod_compare.phase != 0) {
        DSD_FPRINTF(stderr,
                    "lock mid-%s: rf_mod=%d probe=%d phase=%d, expected the lock's CQPSK and nothing in flight\n",
                    comparing ? "comparison" : "probe", state.rf_mod, state.p25_p1_mod_probe_active,
                    state.p25_p1_mod_compare.phase);
        rc = 1;
    }
    state.rtl_ctx = NULL;
    free_state_buffers(&state);
    return rc;
}

/* A CQPSK probe on a trunked voice channel the engine tuned (standalone Auto trunking: the probe's first validated
   frame carried the grant) keeps the chain the grant's tune chose: the trial's handback refuses there, as a full dwell
   expiry does, so 2700 matchless symbols of grace or hangtime do not put the granted CQPSK channel on C4FM. */
static int
run_tuned_voice_channel_keeps_its_chain_case(void) {
    static dsd_opts opts;
    static dsd_state state;
    static char pattern[DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS + 64];
    init_common_wav_opts_state(&opts, &state);
    if (!init_state_buffers(&state)) {
        DSD_FPRINTF(stderr, "failed to allocate tuned voice channel state buffers\n");
        return 1;
    }
    opts.mod_cli_lock = 0;
    opts.mod_gfsk = 0;
    opts.trunk_enable = 1;
    opts.trunk_is_tuned = 1;
    state.sps_hunt_idx = 0;
    set_profile_timing(&opts, &state, 0);
    dsd_frame_sync_reset_mod_state();
    state.rf_mod = 1;
    state.p25_p1_mod_probe_active = 1;
    const int dwell = dsd_frame_sync_sps_hunt_dwell_passes(&opts, &state) * DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS;
    state.sps_hunt_counter = dwell / 2 - 5;
    /* Grace or hangtime: nothing to sync on, past the handback point and up to the matchless-pass timeout. */
    DSD_MEMSET(pattern, '1', DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS + 50);
    pattern[DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS + 50] = '\0';
    g_sync_pattern = pattern;
    g_symbol_index = 0U;
    (void)getFrameSync(&opts, &state);
    g_sync_pattern = DMR_BS_DATA_SYNC;
    int rc = 0;
    if (state.rf_mod != 1) {
        DSD_FPRINTF(stderr, "tuned voice channel handed back to C4FM: rf_mod=%d\n", state.rf_mod);
        rc = 1;
    }
    free_state_buffers(&state);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= run_dmr_wav_rate_case();
    rc |= run_dmr_sync_variant_matrix();
    rc |= run_wav_protocol_sync_matrix();
    rc |= run_wav_protocol_extended_sync_matrix();
    rc |= run_nxdn_sync_confirmation_matrix();
    rc |= run_sync_after_carrier_boundary_case();
    rc |= run_cqpsk_handback_keeps_hunting_case(40);
    rc |= run_cqpsk_handback_keeps_hunting_case(DSD_FRAME_SYNC_NO_SYNC_PASS_SYMBOLS);
    rc |= run_tuned_voice_channel_keeps_its_chain_case();
    rc |= run_lock_ends_probe_case(0);
    rc |= run_lock_ends_probe_case(1);
    rc |= run_compare_trial_pass_keeps_hunting_case(SIZE_MAX);
    rc |= run_compare_trial_pass_keeps_hunting_case(100U);
    return rc;
}

#if defined(__GNUC__) && !defined(__cplusplus)
#pragma GCC diagnostic pop
#endif
