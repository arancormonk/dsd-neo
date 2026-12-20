// SPDX-License-Identifier: GPL-3.0-or-later
// Coverage fixtures intentionally use private-source inclusion, synthetic sentinels,
// invalid-value negative vectors, or wrapper symbols to exercise guarded behavior.
// NOLINTBEGIN(clang-analyzer-optin.performance.Padding)
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/tetra_publication.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/config.h"

/* Every AUTO entry point enables the same decoder set; only the CLI one also resets modulation
   and the audio layout, which the config and interactive paths own through their own keys. */
static int
expect_auto_enables_every_decoder(const char* label, const dsd_opts* opts) {
    if (!(opts->frame_dstar == 1 && opts->frame_x2tdma == 1 && opts->frame_p25p1 == 1 && opts->frame_p25p2 == 1
          && opts->frame_nxdn48 == 1 && opts->frame_nxdn96 == 1 && opts->frame_dmr == 1 && opts->frame_dpmr == 1
          && opts->frame_provoice == 1 && opts->frame_ysf == 1 && opts->frame_m17 == 1)) {
        DSD_FPRINTF(stderr, "%s AUTO should enable all digital frame flags\n", label);
        return 1;
    }
    if (strcmp(opts->output_name, "AUTO") != 0) {
        DSD_FPRINTF(stderr, "%s AUTO output_name mismatch: %s\n", label, opts->output_name);
        return 1;
    }
    return 0;
}

static int
test_auto_profile_differences(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};

    opts.frame_dstar = 0;
    opts.frame_dmr = 0;
    opts.pulse_digi_out_channels = 7;
    state.rf_mod = 2;

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "interactive AUTO apply failed\n");
        return 1;
    }
    if (expect_auto_enables_every_decoder("interactive", &opts) != 0) {
        return 1;
    }
    /* Audio layout and modulation stay with the caller on the non-CLI paths. */
    if (opts.pulse_digi_out_channels != 7 || state.rf_mod != 2) {
        DSD_FPRINTF(stderr, "interactive AUTO should preserve audio layout and modulation\n");
        return 1;
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.frame_p25p2 = 1;
    opts.frame_nxdn48 = 1;
    opts.frame_dstar = 0;
    opts.frame_provoice = 0;
    opts.pulse_digi_out_channels = 3;
    state.rf_mod = 2;
    state.samplesPerSymbol = 17;
    state.symbolCenter = 7;
    state.sps_hunt_idx = 3;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CONFIG, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "config AUTO apply failed\n");
        return 1;
    }
    if (expect_auto_enables_every_decoder("config", &opts) != 0) {
        return 1;
    }
    /* [mode] demod and the output keys are applied after the preset, so it must not touch
       modulation, the audio layout, or symbol timing on the config path. */
    if (!(opts.pulse_digi_out_channels == 3 && state.rf_mod == 2 && state.samplesPerSymbol == 17
          && state.symbolCenter == 7 && state.sps_hunt_idx == 3)) {
        DSD_FPRINTF(stderr, "config AUTO should preserve modulation, audio layout, and timing state\n");
        return 1;
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.frame_dstar = 0;
    opts.frame_dmr = 0;
    opts.frame_ysf = 0;
    opts.frame_provoice = 0;
    opts.pulse_digi_out_channels = 1;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "cli AUTO apply failed\n");
        return 1;
    }
    if (expect_auto_enables_every_decoder("cli", &opts) != 0) {
        return 1;
    }
    if (opts.pulse_digi_out_channels != 2 || opts.dmr_stereo != 1 || opts.dmr_mono != 0) {
        DSD_FPRINTF(stderr, "cli AUTO audio settings mismatch channels=%d stereo=%d mono=%d\n",
                    opts.pulse_digi_out_channels, opts.dmr_stereo, opts.dmr_mono);
        return 1;
    }

    return 0;
}

static int
test_p25p2_prefers_qpsk(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P2, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "cli P25P2 apply failed\n");
        return 1;
    }
    if (!(opts.frame_p25p2 == 1 && opts.frame_p25p1 == 0 && opts.frame_x2tdma == 0)) {
        DSD_FPRINTF(stderr, "cli P25P2 frame flags mismatch\n");
        return 1;
    }
    if (!(opts.mod_c4fm == 0 && opts.mod_qpsk == 1 && opts.mod_gfsk == 0 && state.rf_mod == 1)) {
        DSD_FPRINTF(stderr, "cli P25P2 should select QPSK demod (mod=%d/%d/%d rf_mod=%d)\n", opts.mod_c4fm,
                    opts.mod_qpsk, opts.mod_gfsk, state.rf_mod);
        return 1;
    }
    if (!(state.samplesPerSymbol == 8 && state.symbolCenter == 3)) {
        DSD_FPRINTF(stderr, "cli P25P2 symbol timing mismatch sps=%d center=%d\n", state.samplesPerSymbol,
                    state.symbolCenter);
        return 1;
    }
    return 0;
}

static int
test_dmr_prefers_gfsk(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "cli DMR apply failed\n");
        return 1;
    }
    if (!(opts.frame_dmr == 1 && opts.frame_dstar == 0 && opts.frame_p25p1 == 0 && opts.frame_p25p2 == 0)) {
        DSD_FPRINTF(stderr, "cli DMR frame flags mismatch\n");
        return 1;
    }
    if (!(opts.mod_c4fm == 0 && opts.mod_qpsk == 0 && opts.mod_gfsk == 1 && state.rf_mod == 2)) {
        DSD_FPRINTF(stderr, "cli DMR should select GFSK demod (mod=%d/%d/%d rf_mod=%d)\n", opts.mod_c4fm, opts.mod_qpsk,
                    opts.mod_gfsk, state.rf_mod);
        return 1;
    }
    return 0;
}

static int
test_dmr_mono_preset_restores_single_slot_decoder(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};

    opts.dmr_stereo = 1;
    state.dmr_stereo = 1;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR_MONO, DSD_DECODE_PRESET_PROFILE_CONFIG, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "config DMR mono apply failed\n");
        return 1;
    }
    if (!(opts.frame_dmr == 1 && opts.frame_dstar == 0 && opts.frame_p25p1 == 0 && opts.frame_p25p2 == 0
          && opts.dmr_mono == 1 && opts.dmr_stereo == 0 && state.dmr_stereo == 0 && opts.pulse_digi_rate_out == 8000
          && opts.pulse_digi_out_channels == 2 && strcmp(opts.output_name, "DMR-Mono") == 0)) {
        DSD_FPRINTF(stderr,
                    "config DMR mono settings mismatch frame=%d mono=%d stereo=%d state_stereo=%d rate=%d "
                    "channels=%d output=%s\n",
                    opts.frame_dmr, opts.dmr_mono, opts.dmr_stereo, state.dmr_stereo, opts.pulse_digi_rate_out,
                    opts.pulse_digi_out_channels, opts.output_name);
        return 1;
    }
    return 0;
}

static int
test_dmr_preserves_manual_c4fm_lock(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};

    opts.mod_cli_lock = 1;
    opts.mod_c4fm = 1;
    opts.mod_qpsk = 0;
    opts.mod_gfsk = 0;
    state.rf_mod = 0;

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "cli DMR apply failed\n");
        return 1;
    }
    if (!(opts.frame_dmr == 1 && opts.mod_cli_lock == 1 && opts.mod_c4fm == 1 && opts.mod_qpsk == 0
          && opts.mod_gfsk == 0 && state.rf_mod == 0)) {
        DSD_FPRINTF(stderr, "cli DMR should preserve manual C4FM lock (mod=%d/%d/%d lock=%d rf_mod=%d)\n",
                    opts.mod_c4fm, opts.mod_qpsk, opts.mod_gfsk, opts.mod_cli_lock, state.rf_mod);
        return 1;
    }
    return 0;
}

static int
test_interactive_x2_and_ysf_behavior(void) {
    static dsd_opts opts = {0};
    static dsd_state state = {0};

    opts.mod_c4fm = 0;
    opts.mod_qpsk = 1;
    opts.mod_gfsk = 1;
    state.rf_mod = 2;

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_X2TDMA, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "interactive X2 apply failed\n");
        return 1;
    }
    if (!(opts.frame_x2tdma == 1 && opts.frame_dstar == 0 && opts.frame_dmr == 0)) {
        DSD_FPRINTF(stderr, "interactive X2 frame flags mismatch\n");
        return 1;
    }
    if (!(opts.mod_c4fm == 1 && opts.mod_qpsk == 0 && opts.mod_gfsk == 0 && state.rf_mod == 0)) {
        DSD_FPRINTF(stderr, "interactive X2 should reset demod mode to C4FM (mod=%d/%d/%d rf_mod=%d)\n", opts.mod_c4fm,
                    opts.mod_qpsk, opts.mod_gfsk, state.rf_mod);
        return 1;
    }
    if (opts.pulse_digi_out_channels != 1) {
        DSD_FPRINTF(stderr, "interactive X2 should use 1 output channel, got %d\n", opts.pulse_digi_out_channels);
        return 1;
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_YSF, DSD_DECODE_PRESET_PROFILE_CONFIG, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "config YSF apply failed\n");
        return 1;
    }
    if (!(opts.pulse_digi_out_channels == 2 && opts.dmr_stereo == 1 && opts.dmr_mono == 0)) {
        DSD_FPRINTF(stderr, "config YSF audio settings mismatch channels=%d stereo=%d mono=%d\n",
                    opts.pulse_digi_out_channels, opts.dmr_stereo, opts.dmr_mono);
        return 1;
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_YSF, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "interactive YSF apply failed\n");
        return 1;
    }
    if (!(opts.pulse_digi_out_channels == 1 && opts.dmr_stereo == 0 && state.dmr_stereo == 0 && opts.dmr_mono == 0)) {
        DSD_FPRINTF(stderr, "interactive YSF audio settings mismatch channels=%d stereo=%d state_stereo=%d mono=%d\n",
                    opts.pulse_digi_out_channels, opts.dmr_stereo, state.dmr_stereo, opts.dmr_mono);
        return 1;
    }
    return 0;
}

static int
test_cli_preset_mapping_and_guards(void) {
    static const struct {
        char preset;
        dsdneoUserDecodeMode mode;
    } cases[] = {
        {'a', DSDCFG_MODE_AUTO},   {'A', DSDCFG_MODE_ANALOG}, {'d', DSDCFG_MODE_DSTAR}, {'x', DSDCFG_MODE_X2TDMA},
        {'t', DSDCFG_MODE_TDMA},   {'1', DSDCFG_MODE_P25P1},  {'2', DSDCFG_MODE_P25P2}, {'s', DSDCFG_MODE_DMR},
        {'i', DSDCFG_MODE_NXDN48}, {'n', DSDCFG_MODE_NXDN96}, {'y', DSDCFG_MODE_YSF},   {'m', DSDCFG_MODE_DPMR},
        {'z', DSDCFG_MODE_M17},    {'M', DSDCFG_MODE_AM},     {'T', DSDCFG_MODE_TETRA},
    };

    dsdneoUserDecodeMode mode = DSDCFG_MODE_UNSET;
    if (dsd_decode_mode_from_cli_preset('a', NULL) != -1) {
        DSD_FPRINTF(stderr, "NULL output preset parse should fail\n");
        return 1;
    }
    if (dsd_decode_mode_from_cli_preset('?', &mode) != -1 || mode != DSDCFG_MODE_UNSET) {
        DSD_FPRINTF(stderr, "invalid preset parse should fail without changing mode\n");
        return 1;
    }
    /* The selectors handled outside the preset helper (and 'r', which the CLI maps to 's') are not presets here. */
    static const char not_presets[] = {'p', 'h', 'H', 'e', 'E', 'Z', 'B', 'P', 'U', 'r', 'f', '\0'};
    for (size_t i = 0; i < sizeof not_presets; i++) {
        mode = DSDCFG_MODE_UNSET;
        if (dsd_decode_mode_from_cli_preset(not_presets[i], &mode) != -1 || mode != DSDCFG_MODE_UNSET) {
            DSD_FPRINTF(stderr, "selector 0x%02x should not map to a preset\n", (unsigned)not_presets[i]);
            return 1;
        }
    }

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        mode = DSDCFG_MODE_UNSET;
        if (dsd_decode_mode_from_cli_preset(cases[i].preset, &mode) != 0 || mode != cases[i].mode) {
            DSD_FPRINTF(stderr, "preset %c mapped to %d, expected %d\n", cases[i].preset, (int)mode,
                        (int)cases[i].mode);
            return 1;
        }
    }

    return 0;
}

static int
test_remaining_preset_modes(void) {
    static const struct {
        dsdneoUserDecodeMode mode;
        dsdDecodePresetProfile profile;
        const char* name;
        int frame_dstar;
        int frame_x2tdma;
        int frame_p25p1;
        int frame_p25p2;
        int frame_nxdn48;
        int frame_nxdn96;
        int frame_dmr;
        int frame_dpmr;
        int frame_provoice;
        int frame_ysf;
        int frame_m17;
        int samples_per_symbol;
        int symbol_center;
        int rf_mod;
        int pulse_channels;
    } cases[] = {
        {DSDCFG_MODE_P25P1, DSD_DECODE_PRESET_PROFILE_CLI, "P25p1", 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
        /* 10 samples per symbol: NXDN96 runs at 4800 symbols/s (it started on NXDN48's 20, issue #1027). */
        {DSDCFG_MODE_NXDN96, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, "NXDN96", 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 10, 4, 0,
         1},
        /* GFSK, like the other two-level mode below it: D-STAR is GMSK, its symbol
           profile is 4800/2, and frame_sync_apply_sps_hunt_profile() normalises
           rf_mod to GFSK the moment the hunt reaches that profile. C4FM here only
           left the preset a pass behind the demodulator. */
        {DSDCFG_MODE_DSTAR, DSD_DECODE_PRESET_PROFILE_CLI, "DSTAR", 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 1},
        {DSDCFG_MODE_EDACS_PV, DSD_DECODE_PRESET_PROFILE_CLI, "EDACS/PV", 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 5, 2, 2, 1},
        {DSDCFG_MODE_DPMR, DSD_DECODE_PRESET_PROFILE_CLI, "dPMR", 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 20, 9, 0, 1},
        {DSDCFG_MODE_M17, DSD_DECODE_PRESET_PROFILE_CLI, "M17", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1},
        {DSDCFG_MODE_TDMA, DSD_DECODE_PRESET_PROFILE_CLI, "TDMA", 0, 0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 2},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        static dsd_opts opts;
        static dsd_state state;
        DSD_MEMSET(&opts, 0, sizeof opts);
        DSD_MEMSET(&state, 0, sizeof state);
        state.samplesPerSymbol = -1;
        state.symbolCenter = -1;
        opts.use_cosine_filter = 1;

        if (dsd_apply_decode_mode_preset(cases[i].mode, cases[i].profile, &opts, &state) != 0) {
            DSD_FPRINTF(stderr, "preset %s apply failed\n", cases[i].name);
            return 1;
        }
        if (strcmp(opts.output_name, cases[i].name) != 0) {
            DSD_FPRINTF(stderr, "preset output name mismatch: got %s expected %s\n", opts.output_name, cases[i].name);
            return 1;
        }
        if (!(opts.frame_dstar == cases[i].frame_dstar && opts.frame_x2tdma == cases[i].frame_x2tdma
              && opts.frame_p25p1 == cases[i].frame_p25p1 && opts.frame_p25p2 == cases[i].frame_p25p2
              && opts.frame_nxdn48 == cases[i].frame_nxdn48 && opts.frame_nxdn96 == cases[i].frame_nxdn96
              && opts.frame_dmr == cases[i].frame_dmr && opts.frame_dpmr == cases[i].frame_dpmr
              && opts.frame_provoice == cases[i].frame_provoice && opts.frame_ysf == cases[i].frame_ysf
              && opts.frame_m17 == cases[i].frame_m17)) {
            DSD_FPRINTF(stderr, "preset %s frame flags mismatch\n", cases[i].name);
            return 1;
        }
        if (cases[i].samples_per_symbol > 0
            && !(state.samplesPerSymbol == cases[i].samples_per_symbol
                 && state.symbolCenter == cases[i].symbol_center)) {
            DSD_FPRINTF(stderr, "preset %s timing mismatch sps=%d center=%d\n", cases[i].name, state.samplesPerSymbol,
                        state.symbolCenter);
            return 1;
        }
        if (state.rf_mod != cases[i].rf_mod || opts.pulse_digi_out_channels != cases[i].pulse_channels) {
            DSD_FPRINTF(stderr, "preset %s rf/audio mismatch rf_mod=%d channels=%d\n", cases[i].name, state.rf_mod,
                        opts.pulse_digi_out_channels);
            return 1;
        }
        /* No preset owns the matched-filter switch: M17 has its filter like every other mode (issue #834). */
        if (opts.use_cosine_filter != 1) {
            DSD_FPRINTF(stderr, "preset %s changed the matched-filter switch\n", cases[i].name);
            return 1;
        }
        if (cases[i].mode == DSDCFG_MODE_EDACS_PV && (state.ea_mode != 0 || state.esk_mask != 0)) {
            DSD_FPRINTF(stderr, "EDACS/PV should clear EA/ESK state\n");
            return 1;
        }
    }

    static dsd_opts opts = {0};
    static dsd_state state = {0};
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P1, DSD_DECODE_PRESET_PROFILE_CLI, NULL, &state) != -1
        || dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P1, DSD_DECODE_PRESET_PROFILE_CLI, &opts, NULL) != -1
        || dsd_apply_decode_mode_preset(DSDCFG_MODE_UNSET, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != -1) {
        DSD_FPRINTF(stderr, "preset apply guards should reject NULL/unknown modes\n");
        return 1;
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.dmr_mono = 1;
    state.dmr_stereo = 1;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_NXDN96, DSD_DECODE_PRESET_PROFILE_CONFIG, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "config NXDN96 apply failed\n");
        return 1;
    }
    if (opts.dmr_mono != 1 || state.dmr_stereo != 1) {
        DSD_FPRINTF(stderr, "config NXDN96 should preserve mono/state stereo settings\n");
        return 1;
    }

    return 0;
}

/* Issue #1027: a preset applied before the input opens starts on its own timing. One with a single symbol rate sets
   its base values, in 48 kHz units, also the presets whose own code writes none, over whatever a selector before it
   left (another preset's, or -m2's), and records them as 48 kHz values for the open to convert. AUTO and TDMA have
   none of their own: they keep timing one of their decoders runs at (the start profile chosen before them), read at
   the rate the state records it at, and take the 4800 default when none does, which a modulation lock would
   otherwise hold the hunt to. The analog presets leave everything. */
static int
test_start_symbol_timing(void) {
    static const struct {
        int mode;    /* dsdneoUserDecodeMode */
        int rate_hz; /* the rate the state records for the timing in force before */
        int sps;
        int center;
        int want_set;
        int want_sps;
        int want_center;
        int want_rate_hz;
    } k_rows[] = {
        {DSDCFG_MODE_DMR, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_DMR, 96000, 40, 18, 1, 10, 4, 48000}, /* a state an earlier session left at 96 kHz */
        {DSDCFG_MODE_DMR, 48000, 8, 3, 1, 10, 4, 48000},   /* after -m2 */
        {DSDCFG_MODE_DMR_MONO, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_P25P1, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_P25P2, 48000, 10, 4, 1, 8, 3, 48000},
        {DSDCFG_MODE_NXDN48, 48000, 10, 4, 1, 20, 9, 48000},
        {DSDCFG_MODE_NXDN96, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_DPMR, 48000, 10, 4, 1, 20, 9, 48000},
        {DSDCFG_MODE_DSTAR, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_YSF, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_M17, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_X2TDMA, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_EDACS_PV, 48000, 10, 4, 1, 5, 2, 48000},
        {DSDCFG_MODE_TETRA, 48000, 10, 4, 1, 3, 1, 48000},
        /* AUTO decodes at 4800, 6000, 2400 and 9600 symbols/s; not at TETRA's rate */
        {DSDCFG_MODE_AUTO, 48000, 10, 4, 0, 10, 4, 48000},
        {DSDCFG_MODE_AUTO, 48000, 8, 3, 0, 8, 3, 48000},
        {DSDCFG_MODE_AUTO, 48000, 20, 9, 0, 20, 9, 48000},
        {DSDCFG_MODE_AUTO, 48000, 5, 2, 0, 5, 2, 48000},
        {DSDCFG_MODE_AUTO, 48000, 3, 1, 1, 10, 4, 48000},
        {DSDCFG_MODE_AUTO, 0, 20, 9, 0, 20, 9, 0}, /* no rate recorded reads as 48 kHz */
        {DSDCFG_MODE_AUTO, 96000, 40, 18, 1, 20, 9,
         48000}, /* NXDN48 at 96 kHz, from an earlier session: kept, as its 48 kHz values */
        /* TDMA decodes at 4800 and 6000 */
        {DSDCFG_MODE_TDMA, 48000, 10, 4, 0, 10, 4, 48000},
        {DSDCFG_MODE_TDMA, 48000, 8, 3, 0, 8, 3, 48000},
        {DSDCFG_MODE_TDMA, 48000, 20, 9, 1, 10, 4, 48000},
        {DSDCFG_MODE_TDMA, 48000, 5, 2, 1, 10, 4, 48000},
        {DSDCFG_MODE_TDMA, 96000, 20, 8, 1, 10, 4, 48000},  /* DMR at 96 kHz, from an earlier session: kept */
        {DSDCFG_MODE_TDMA, 96000, 16, 6, 1, 8, 3, 48000},   /* P25 Phase 2 at 96 kHz: kept */
        {DSDCFG_MODE_TDMA, 44100, 9, 4, 1, 10, 4, 48000},   /* DMR at 44100: its 48 kHz values, not 9 rounded again */
        {DSDCFG_MODE_TDMA, 96000, 40, 18, 1, 10, 4, 48000}, /* NXDN48 at 96 kHz: no TDMA decoder runs at 2400 */
        {DSDCFG_MODE_ANALOG, 48000, 20, 9, 0, 20, 9, 48000},
        {DSDCFG_MODE_AM, 48000, 3, 1, 0, 3, 1, 48000},
    };

    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    for (size_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
        const dsdneoUserDecodeMode mode = (dsdneoUserDecodeMode)k_rows[i].mode;
        const int own_rate = mode != DSDCFG_MODE_AUTO && mode != DSDCFG_MODE_TDMA && mode != DSDCFG_MODE_ANALOG
                             && mode != DSDCFG_MODE_AM;
        if (dsd_decode_mode_has_own_symbol_rate(mode) != own_rate) {
            DSD_FPRINTF(stderr, "mode %d: own symbol rate should be %d\n", k_rows[i].mode, own_rate);
            rc = 1;
        }
        DSD_MEMSET(opts, 0, sizeof *opts);
        DSD_MEMSET(state, 0, sizeof *state);
        (void)dsd_apply_decode_mode_preset(mode, DSD_DECODE_PRESET_PROFILE_CLI, opts, state);
        state->samplesPerSymbol = k_rows[i].sps;
        state->symbolCenter = k_rows[i].center;
        state->symbol_timing_rate_hz = k_rows[i].rate_hz;
        const int set = dsd_decode_mode_set_start_symbol_timing(mode, opts, state);
        if (set != k_rows[i].want_set || state->samplesPerSymbol != k_rows[i].want_sps
            || state->symbolCenter != k_rows[i].want_center || state->symbol_timing_rate_hz != k_rows[i].want_rate_hz) {
            DSD_FPRINTF(stderr, "row %zu, mode %d over %d/%d at %d: set=%d %d/%d at %d, want %d %d/%d at %d\n", i,
                        k_rows[i].mode, k_rows[i].sps, k_rows[i].center, k_rows[i].rate_hz, set,
                        state->samplesPerSymbol, state->symbolCenter, state->symbol_timing_rate_hz, k_rows[i].want_set,
                        k_rows[i].want_sps, k_rows[i].want_center, k_rows[i].want_rate_hz);
            rc = 1;
        }
    }
    if (dsd_decode_mode_has_own_symbol_rate(DSDCFG_MODE_UNSET) != 0
        || dsd_decode_mode_set_start_symbol_timing(DSDCFG_MODE_DMR, opts, NULL) != 0
        || dsd_decode_mode_set_start_symbol_timing(DSDCFG_MODE_DMR, NULL, state) != 0) {
        DSD_FPRINTF(stderr, "start timing without a mode, options or a state should do nothing\n");
        rc = 1;
    }
    /* The preset timing records the rate it leaves the timing at. */
    (void)dsd_apply_decode_mode_symbol_timing(DSDCFG_MODE_DMR, 96000, state);
    if (state->samplesPerSymbol != 20 || state->symbol_timing_rate_hz != 96000) {
        DSD_FPRINTF(stderr, "preset timing at 96 kHz: %d at %d\n", state->samplesPerSymbol,
                    state->symbol_timing_rate_hz);
        rc = 1;
    }
    free(opts);
    free(state);
    return rc;
}

static int
test_symbol_timing_and_inference(void) {
    static const struct {
        dsdneoUserDecodeMode mode;
        int expected_sps;
        int expected_center;
    } timing_cases[] = {
        {DSDCFG_MODE_P25P2, 16, 6},    {DSDCFG_MODE_NXDN48, 40, 18}, {DSDCFG_MODE_DPMR, 40, 18},
        {DSDCFG_MODE_EDACS_PV, 10, 4}, {DSDCFG_MODE_DMR, 20, 8},     {DSDCFG_MODE_DMR_MONO, 20, 8},
        {DSDCFG_MODE_NXDN96, 20, 8}, /* 4800 symbols/s, like DMR (issue #1027) */
    };

    static const struct {
        unsigned int bit;
        dsdneoUserDecodeMode expected;
    } infer_cases[] = {
        {1u << 6, DSDCFG_MODE_DMR},    {1u << 2, DSDCFG_MODE_P25P1},  {1u << 3, DSDCFG_MODE_P25P2},
        {1u << 4, DSDCFG_MODE_NXDN48}, {1u << 5, DSDCFG_MODE_NXDN96}, {1u << 1, DSDCFG_MODE_X2TDMA},
        {1u << 9, DSDCFG_MODE_YSF},    {1u << 0, DSDCFG_MODE_DSTAR},  {1u << 8, DSDCFG_MODE_EDACS_PV},
        {1u << 7, DSDCFG_MODE_DPMR},   {1u << 10, DSDCFG_MODE_M17},
    };

    if (dsd_apply_decode_mode_symbol_timing(DSDCFG_MODE_DMR, 96000, NULL) != -1) {
        DSD_FPRINTF(stderr, "symbol timing without a state should be refused\n");
        return 1;
    }

    for (size_t i = 0; i < sizeof timing_cases / sizeof timing_cases[0]; i++) {
        static dsd_state state;
        DSD_MEMSET(&state, 0, sizeof state);
        if (dsd_apply_decode_mode_symbol_timing(timing_cases[i].mode, 96000, &state) != 0) {
            DSD_FPRINTF(stderr, "timing mode %d refused\n", (int)timing_cases[i].mode);
            return 1;
        }
        if (state.samplesPerSymbol != timing_cases[i].expected_sps
            || state.symbolCenter != timing_cases[i].expected_center || state.jitter != -1) {
            DSD_FPRINTF(stderr, "timing mode %d mismatch sps=%d center=%d jitter=%d\n", (int)timing_cases[i].mode,
                        state.samplesPerSymbol, state.symbolCenter, state.jitter);
            return 1;
        }
    }

    static dsd_state state;
    DSD_MEMSET(&state, 0, sizeof state);
    dsd_apply_decode_mode_symbol_timing(DSDCFG_MODE_DMR, 48000, &state);
    if (state.samplesPerSymbol != 10 || state.symbolCenter != 4) {
        DSD_FPRINTF(stderr, "48000 timing should keep base DMR timing\n");
        return 1;
    }
    /* No preset ran for DSDCFG_MODE_UNSET (a [mode] without a decode key), so it has no preset timing: the session's
       own stays. */
    state.samplesPerSymbol = 8;
    state.symbolCenter = 3;
    if (dsd_apply_decode_mode_symbol_timing(DSDCFG_MODE_UNSET, 96000, &state) != -1 || state.samplesPerSymbol != 8
        || state.symbolCenter != 3) {
        DSD_FPRINTF(stderr, "an unset mode should leave the symbol timing alone: sps=%d center=%d\n",
                    state.samplesPerSymbol, state.symbolCenter);
        return 1;
    }

    if (dsd_infer_decode_mode_preset(NULL) != DSDCFG_MODE_AUTO) {
        DSD_FPRINTF(stderr, "NULL infer should return AUTO\n");
        return 1;
    }

    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_ANALOG) {
        DSD_FPRINTF(stderr, "analog monitor infer mismatch\n");
        return 1;
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.frame_p25p1 = 1;
    opts.frame_p25p2 = 1;
    opts.frame_dmr = 1;
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_TDMA) {
        DSD_FPRINTF(stderr, "TDMA infer mismatch\n");
        return 1;
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.frame_dmr = 1;
    opts.dmr_mono = 1;
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_DMR_MONO) {
        DSD_FPRINTF(stderr, "DMR mono infer mismatch\n");
        return 1;
    }

    for (size_t i = 0; i < sizeof infer_cases / sizeof infer_cases[0]; i++) {
        DSD_MEMSET(&opts, 0, sizeof opts);
        opts.frame_dstar = (infer_cases[i].bit & (1u << 0)) != 0;
        opts.frame_x2tdma = (infer_cases[i].bit & (1u << 1)) != 0;
        opts.frame_p25p1 = (infer_cases[i].bit & (1u << 2)) != 0;
        opts.frame_p25p2 = (infer_cases[i].bit & (1u << 3)) != 0;
        opts.frame_nxdn48 = (infer_cases[i].bit & (1u << 4)) != 0;
        opts.frame_nxdn96 = (infer_cases[i].bit & (1u << 5)) != 0;
        opts.frame_dmr = (infer_cases[i].bit & (1u << 6)) != 0;
        opts.frame_dpmr = (infer_cases[i].bit & (1u << 7)) != 0;
        opts.frame_provoice = (infer_cases[i].bit & (1u << 8)) != 0;
        opts.frame_ysf = (infer_cases[i].bit & (1u << 9)) != 0;
        opts.frame_m17 = (infer_cases[i].bit & (1u << 10)) != 0;
        if (dsd_infer_decode_mode_preset(&opts) != infer_cases[i].expected) {
            DSD_FPRINTF(stderr, "infer bit %u mismatch\n", infer_cases[i].bit);
            return 1;
        }
    }

    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.frame_dstar = 1;
    opts.frame_dmr = 1;
    opts.dmr_mono = 1;
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_AUTO) {
        DSD_FPRINTF(stderr, "mixed unsupported mono infer should return AUTO\n");
        return 1;
    }

    /* The AUTO decoder set is now a mask a preset actually reproduces, so both spellings agree. */
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.frame_dstar = 1;
    opts.frame_x2tdma = 1;
    opts.frame_p25p1 = 1;
    opts.frame_p25p2 = 1;
    opts.frame_nxdn48 = 1;
    opts.frame_nxdn96 = 1;
    opts.frame_dmr = 1;
    opts.frame_dpmr = 1;
    opts.frame_provoice = 1;
    opts.frame_ysf = 1;
    opts.frame_m17 = 1;
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_AUTO
        || dsd_infer_decode_mode_preset_exact(&opts) != DSDCFG_MODE_AUTO) {
        DSD_FPRINTF(stderr, "all-decoder mask should infer AUTO exactly\n");
        return 1;
    }

    /* A narrowed set matches no preset: here the pre-Auto default (no NXDN, dPMR, ProVoice or M17;
       initOpts() now installs the AUTO set, which RUNTIME_CLI_PARSE pins). The lossy spelling still
       answers AUTO for the UI's mode label, but the exact one must say UNSET so autosave does not
       write `decode = "auto"` for it -- reloading that would widen the session to every decoder. */
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.frame_dstar = 1;
    opts.frame_x2tdma = 1;
    opts.frame_p25p1 = 1;
    opts.frame_p25p2 = 1;
    opts.frame_dmr = 1;
    opts.frame_ysf = 1;
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_AUTO) {
        DSD_FPRINTF(stderr, "narrowed mask should still label as AUTO\n");
        return 1;
    }
    if (dsd_infer_decode_mode_preset_exact(&opts) != DSDCFG_MODE_UNSET) {
        DSD_FPRINTF(stderr, "narrowed mask should not infer an exact preset\n");
        return 1;
    }

    /* An exact single-preset match answers the same both ways. */
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.frame_nxdn48 = 1;
    if (dsd_infer_decode_mode_preset_exact(&opts) != DSDCFG_MODE_NXDN48) {
        DSD_FPRINTF(stderr, "nxdn48 mask should infer NXDN48 exactly\n");
        return 1;
    }

    return 0;
}

/*
 * Analog monitor has to be a mode you can leave. Nothing but the analog preset
 * sets analog_only/monitor_input_audio, so if the other presets do not clear them
 * dsd_infer_decode_mode_preset() keeps answering ANALOG -- which is what makes
 * every decode chip in the Qt radio panel render unselected after one visit.
 */
static int
test_analog_monitor_is_not_a_one_way_door(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_only != 1 || opts.monitor_input_audio != 1) {
        DSD_FPRINTF(stderr, "analog preset should select analog monitor\n");
        return 1;
    }
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_ANALOG) {
        DSD_FPRINTF(stderr, "analog preset should read back as analog\n");
        return 1;
    }

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_only != 0 || opts.monitor_input_audio != 0) {
        DSD_FPRINTF(stderr, "a later preset should leave analog monitor\n");
        return 1;
    }
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_DMR) {
        DSD_FPRINTF(stderr, "a later preset should read back as itself\n");
        return 1;
    }

    /* The profiled presets go through a different arm of the dispatch. */
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_only != 0 || opts.monitor_input_audio != 0) {
        DSD_FPRINTF(stderr, "the auto preset should leave analog monitor\n");
        return 1;
    }

    /* A mode the presets do not implement must change nothing, analog included. */
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0) {
        DSD_FPRINTF(stderr, "analog preset reapply failed\n");
        return 1;
    }
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_UNSET, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != -1
        || opts.analog_only != 1 || opts.monitor_input_audio != 1) {
        DSD_FPRINTF(stderr, "a rejected mode should not half-leave analog monitor\n");
        return 1;
    }

    return 0;
}

/*
 * The analog demodulator kind is owned by the presets: the analog preset asks for
 * FM, and leaving analog for any other mode puts it back to FM so no digital
 * session carries an analog kind it never chose. The configured widths are not a
 * preset's business and survive both directions.
 */
static int
test_analog_demod_follows_the_preset(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    opts.analog_nfm_bandwidth_hz = 12500;
    opts.analog_am_bandwidth_hz = 8000;

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_demod != DSD_ANALOG_DEMOD_FM) {
        DSD_FPRINTF(stderr, "analog preset should select the FM analog demodulator\n");
        return 1;
    }
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_demod != DSD_ANALOG_DEMOD_FM) {
        DSD_FPRINTF(stderr, "leaving analog should reset the analog demodulator to FM\n");
        return 1;
    }
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_demod != DSD_ANALOG_DEMOD_FM) {
        DSD_FPRINTF(stderr, "the profiled presets should reset the analog demodulator too\n");
        return 1;
    }
    /* A refused mode changes nothing, the kind included. */
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_UNSET, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != -1
        || opts.analog_demod != DSD_ANALOG_DEMOD_AM) {
        DSD_FPRINTF(stderr, "a rejected mode should leave the analog demodulator alone\n");
        return 1;
    }
    if (opts.analog_nfm_bandwidth_hz != 12500 || opts.analog_am_bandwidth_hz != 8000) {
        DSD_FPRINTF(stderr, "presets must not touch the configured analog widths\n");
        return 1;
    }
    return 0;
}

/*
 * AM (issue #524) is its own preset: the analog monitor with the AM detector. It
 * reads back as AM (not as Analog, which is the FM monitor), Analog after it puts
 * the detector back to FM, and any other preset leaves both, the widths untouched.
 */
static int
test_am_preset(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.analog_nfm_bandwidth_hz = 12500;
    opts.analog_am_bandwidth_hz = 8000;
    opts.frame_dmr = 1;

    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_AM, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_only != 1 || opts.monitor_input_audio != 1 || opts.analog_demod != DSD_ANALOG_DEMOD_AM
        || opts.frame_dmr != 0) {
        DSD_FPRINTF(stderr, "AM preset should select the analog monitor with the AM detector\n");
        return 1;
    }
    if (dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_AM
        || dsd_infer_decode_mode_preset_exact(&opts) != DSDCFG_MODE_AM) {
        DSD_FPRINTF(stderr, "AM preset should read back as AM\n");
        return 1;
    }
    if (strcmp(opts.output_name, "AM Monitor") != 0) {
        DSD_FPRINTF(stderr, "AM preset output name: %s\n", opts.output_name);
        return 1;
    }
    /* Re-applying AM (a config apply with the mode already in force) keeps it. */
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_AM, DSD_DECODE_PRESET_PROFILE_CONFIG, &opts, &state) != 0
        || opts.analog_only != 1 || opts.analog_demod != DSD_ANALOG_DEMOD_AM) {
        DSD_FPRINTF(stderr, "re-applying AM should keep the AM monitor\n");
        return 1;
    }
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_only != 1 || opts.analog_demod != DSD_ANALOG_DEMOD_FM
        || dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_ANALOG) {
        DSD_FPRINTF(stderr, "Analog after AM should be the FM monitor\n");
        return 1;
    }
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_AM, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, &opts, &state) != 0
        || dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, &opts, &state) != 0
        || opts.analog_only != 0 || opts.monitor_input_audio != 0 || opts.analog_demod != DSD_ANALOG_DEMOD_FM
        || dsd_infer_decode_mode_preset(&opts) != DSDCFG_MODE_DMR) {
        DSD_FPRINTF(stderr, "leaving AM should leave the analog monitor and its detector\n");
        return 1;
    }
    if (opts.analog_nfm_bandwidth_hz != 12500 || opts.analog_am_bandwidth_hz != 8000) {
        DSD_FPRINTF(stderr, "the AM preset must not touch the configured analog widths\n");
        return 1;
    }
    return 0;
}

/*
 * Where AM can run (issue #524). Before the engine opens the input its spec decides (or --iq-replay, which sets the RTL
 * input type while the options are parsed); once one is open the input type alone does, so a live switch to TCP audio
 * that keeps the old RTL spec, or a replay session switched to Pulse, is PCM.
 */
static int
test_am_input_rules(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    static const char* const iq_specs[] = {"rtl",    "rtl:0:118.1M:22:0:48", "rtltcp:127.0.0.1:1234", "soapy:driver=x",
                                           "airspy", "iqreplay:/tmp/x.iq"};
    static const char* const pcm_specs[] = {"pulse", "pulse:x", "-", "/tmp/a.wav", "tcp:127.0.0.1:7355", "udp", ""};
    opts.audio_in_type = AUDIO_IN_PULSE;
    for (size_t i = 0; i < sizeof iq_specs / sizeof iq_specs[0]; i++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", iq_specs[i]);
        if (!dsd_decode_mode_input_spec_is_iq(&opts)) {
            DSD_FPRINTF(stderr, "spec %s should be I/Q before the input opens\n", iq_specs[i]);
            return 1;
        }
        if (dsd_decode_mode_input_is_iq(&opts) || dsd_decode_mode_runs_on_input(DSDCFG_MODE_AM, &opts)) {
            DSD_FPRINTF(stderr, "spec %s on an open Pulse input should not be I/Q\n", iq_specs[i]);
            return 1;
        }
    }
    for (size_t i = 0; i < sizeof pcm_specs / sizeof pcm_specs[0]; i++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", pcm_specs[i]);
        if (dsd_decode_mode_input_spec_is_iq(&opts)) {
            DSD_FPRINTF(stderr, "spec '%s' should be PCM\n", pcm_specs[i]);
            return 1;
        }
    }
    /* --iq-replay: the RTL input type is set while the spec is not yet written. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "pulse");
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.iq_replay_requested = 1;
    if (!dsd_decode_mode_input_spec_is_iq(&opts) || !dsd_decode_mode_input_is_iq(&opts)
        || !dsd_decode_mode_runs_on_input(DSDCFG_MODE_AM, &opts)) {
        DSD_FPRINTF(stderr, "an RTL input type should be I/Q\n");
        return 1;
    }
    /* The replay session switched to TCP audio: the request and the old spec stay, the input is PCM. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "iqreplay:/tmp/x.iq");
    opts.audio_in_type = AUDIO_IN_TCP;
    if (dsd_decode_mode_input_is_iq(&opts) || dsd_decode_mode_runs_on_input(DSDCFG_MODE_AM, &opts)) {
        DSD_FPRINTF(stderr, "an open TCP input should not run AM whatever the spec and request say\n");
        return 1;
    }
    /* Every other preset runs anywhere. */
    for (int m = (int)DSDCFG_MODE_UNSET; m < (int)DSDCFG_MODE_AM; m++) {
        if (!dsd_decode_mode_runs_on_input((dsdneoUserDecodeMode)m, &opts)) {
            DSD_FPRINTF(stderr, "mode %d should run on PCM input\n", m);
            return 1;
        }
    }
    if (dsd_decode_mode_input_is_iq(NULL) || dsd_decode_mode_input_spec_is_iq(NULL)
        || dsd_decode_mode_runs_on_input(DSDCFG_MODE_AM, NULL)) {
        DSD_FPRINTF(stderr, "no options should read as no I/Q\n");
        return 1;
    }
    return 0;
}

/* TETRA reads its pi/4-DQPSK symbols from an I/Q radio input's CQPSK demodulator, or from a symbol capture of them; on
 * any other input (Pulse, a WAV file, stdin, TCP or UDP audio) the audio arrives demodulated and is refused, before the
 * input opens (from its spec) and after (from its type). AM and TETRA name their reasons; the other modes run anywhere. */
static int
test_tetra_input_rules(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    static const int runs[] = {AUDIO_IN_RTL, AUDIO_IN_SYMBOL_BIN, AUDIO_IN_SYMBOL_FLT};
    static const int refused[] = {AUDIO_IN_PULSE, AUDIO_IN_WAV, AUDIO_IN_STDIN, AUDIO_IN_TCP, AUDIO_IN_UDP};
    for (size_t i = 0; i < sizeof runs / sizeof runs[0]; i++) {
        opts.audio_in_type = runs[i];
        if (!dsd_decode_mode_runs_on_input(DSDCFG_MODE_TETRA, &opts)) {
            DSD_FPRINTF(stderr, "TETRA should run on input type %d\n", runs[i]);
            return 1;
        }
    }
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        opts.audio_in_type = refused[i];
        if (dsd_decode_mode_runs_on_input(DSDCFG_MODE_TETRA, &opts)) {
            DSD_FPRINTF(stderr, "TETRA should not run on input type %d\n", refused[i]);
            return 1;
        }
    }
    opts.audio_in_type = AUDIO_IN_SYMBOL_BIN;
    if (dsd_decode_mode_runs_on_input(DSDCFG_MODE_AM, &opts)) {
        DSD_FPRINTF(stderr, "AM should not run on a symbol capture\n");
        return 1;
    }

    static const char* const spec_runs[] = {
        "rtl:0:420.1M:22:0:72", "rtltcp:127.0.0.1:1234", "soapy:driver=x", "airspy",
        "iqreplay:/tmp/x.iq",   "/tmp/cap.bin",          "cap.raw",        "cap.sym",
        "a.b/cap.bin"};
    static const char* const spec_refused[] = {"pulse", "/tmp/a.wav",        "-",     "tcp:127.0.0.1:7355", "udp",
                                               "",      "/tmp/cap.binx.wav", "cap.bi"};
    opts.audio_in_type = AUDIO_IN_PULSE;
    for (size_t i = 0; i < sizeof spec_runs / sizeof spec_runs[0]; i++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", spec_runs[i]);
        if (!dsd_decode_mode_runs_on_input_spec(DSDCFG_MODE_TETRA, &opts)) {
            DSD_FPRINTF(stderr, "TETRA should run on spec %s\n", spec_runs[i]);
            return 1;
        }
    }
    for (size_t i = 0; i < sizeof spec_refused / sizeof spec_refused[0]; i++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", spec_refused[i]);
        if (dsd_decode_mode_runs_on_input_spec(DSDCFG_MODE_TETRA, &opts)) {
            DSD_FPRINTF(stderr, "TETRA should not run on spec '%s'\n", spec_refused[i]);
            return 1;
        }
    }
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "/tmp/cap.bin");
    if (dsd_decode_mode_runs_on_input_spec(DSDCFG_MODE_AM, &opts)
        || !dsd_decode_mode_runs_on_input_spec(DSDCFG_MODE_DMR, &opts)) {
        DSD_FPRINTF(stderr, "AM should not run on a symbol capture spec, DMR should\n");
        return 1;
    }
    if (dsd_decode_mode_runs_on_input(DSDCFG_MODE_TETRA, NULL)
        || dsd_decode_mode_runs_on_input_spec(DSDCFG_MODE_TETRA, NULL)) {
        DSD_FPRINTF(stderr, "no options should not run TETRA\n");
        return 1;
    }
    if (strcmp(dsd_decode_mode_needs_iq_text(DSDCFG_MODE_AM), DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT) != 0
        || strcmp(dsd_decode_mode_needs_iq_text(DSDCFG_MODE_TETRA), DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT) != 0
        || dsd_decode_mode_needs_iq_text(DSDCFG_MODE_DMR) != NULL) {
        DSD_FPRINTF(stderr, "the I/Q reasons are AM's and TETRA's only\n");
        return 1;
    }
    return 0;
}

/* TETRA's symbols are timed at a whole number of samples per symbol, so only a DSP rate that is a multiple of 18 kHz runs
 * it. Elsewhere the advice names the rate and the fix for the input in force, in a full form for the log and a brief one
 * a toast holds. */
static int
expect_tetra_advice(const char* label, const dsd_opts* opts, int rate_hz, int brief, const char* want) {
    char out[DSD_TETRA_RATE_ADVICE_MAX];
    const int rc = dsd_tetra_dsp_rate_advice(opts, rate_hz, brief, out, sizeof out);
    if (rc != (want[0] ? 1 : 0) || strcmp(out, want) != 0) {
        DSD_FPRINTF(stderr, "%s: rc=%d \"%s\", want \"%s\"\n", label, rc, out, want);
        return 1;
    }
    if (brief && strlen(out) >= DSD_TETRA_RATE_ADVICE_BRIEF_MAX) {
        DSD_FPRINTF(stderr, "%s: the brief text is %zu characters\n", label, strlen(out));
        return 1;
    }
    return 0;
}

static int
test_tetra_rate_rules(void) {
    int rc = 0;
    static const int runs[] = {36000, 54000, 72000, 144000};
    static const int stalls[] = {0, -18000, 18000, 24000, 48000, 50000, 62500, 78125, 93750, 96000, 162000, 180000};
    for (size_t i = 0; i < sizeof runs / sizeof runs[0]; i++) {
        if (!dsd_tetra_dsp_rate_runs(runs[i])) {
            DSD_FPRINTF(stderr, "TETRA should run at %d Hz\n", runs[i]);
            rc = 1;
        }
    }
    for (size_t i = 0; i < sizeof stalls / sizeof stalls[0]; i++) {
        if (dsd_tetra_dsp_rate_runs(stalls[i])) {
            DSD_FPRINTF(stderr, "TETRA should not run at %d Hz\n", stalls[i]);
            rc = 1;
        }
    }

    /* Issue #806: every live radio runs at its DSP bandwidth (a SoapySDR or Airspy device's capture rate is stepped
       to it), so the fix on each is the 72 kHz bandwidth in its own spec form, which dsd-neo never sets on its own (D3
       (a)): TETRA switched on below it stays selected and the text says the bandwidth is the operator's to change.
       Before, an Airspy was told no Airspy rate runs TETRA, and a SoapySDR device that it needed 1.152 MS/s. */
    static const struct {
        const char* dev;
        const char* spec;
    } live[] = {
        {"rtl:0:420.1M:30:0:48", "-i rtl:dev:freq:gain:ppm:72"},
        {"rtltcp:127.0.0.1:1234", "-i rtltcp:host:port:freq:gain:ppm:72"},
        {"soapy:driver=sdrplay", "-i soapy:args:freq:gain:ppm:72"},
        {"airspy:serial=0123456789abcdef", "-i airspy:freq:72"},
        {"airspy", "-i airspy:freq:72"},
    };

    static const int below_72[] = {4, 6, 8, 12, 16, 24, 48};
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    for (size_t d = 0; d < sizeof live / sizeof live[0]; d++) {
        DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", live[d].dev);
        for (size_t b = 0; b < sizeof below_72 / sizeof below_72[0]; b++) {
            char label[96];
            char want[DSD_TETRA_RATE_ADVICE_MAX];
            DSD_SNPRINTF(label, sizeof label, "%s at %d kHz", live[d].dev, below_72[b]);
            DSD_SNPRINTF(
                want, sizeof want,
                "TETRA needs a 72 kHz DSP bandwidth, not %d kHz; dsd-neo does not change it on its own, so set "
                "it to 72 kHz (%s)",
                below_72[b], live[d].spec);
            rc |= expect_tetra_advice(label, &opts, below_72[b] * 1000, 0, want);
            DSD_SNPRINTF(label, sizeof label, "%s at %d kHz, brief", live[d].dev, below_72[b]);
            DSD_SNPRINTF(want, sizeof want, "needs a 72 kHz DSP bandwidth; it stays %d kHz until you set it",
                         below_72[b]);
            rc |= expect_tetra_advice(label, &opts, below_72[b] * 1000, 1, want);
        }
        char label[96];
        DSD_SNPRINTF(label, sizeof label, "%s at 72 kHz", live[d].dev);
        rc |= expect_tetra_advice(label, &opts, 72000, 0, "");
        DSD_SNPRINTF(label, sizeof label, "%s, rate not known yet", live[d].dev);
        rc |= expect_tetra_advice(label, &opts, 0, 1, "");
    }
    rc |= expect_tetra_advice("no options read as an RTL-SDR", NULL, 48000, 1,
                              "needs a 72 kHz DSP bandwidth; it stays 48 kHz until you set it");
    rc |=
        expect_tetra_advice("no options, full", NULL, 24000, 0,
                            "TETRA needs a 72 kHz DSP bandwidth, not 24 kHz; dsd-neo does not change it on its own, so "
                            "set it to 72 kHz (-i rtl:dev:freq:gain:ppm:72)");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "iqreplay:/tmp/tetra.iq.json");
    rc |= expect_tetra_advice(
        "replay at 50 kHz", &opts, 50000, 0,
        "TETRA needs a DSP rate that is a multiple of 18 kHz from 36 to 144 kHz, not 50 kHz: this replay's capture "
        "cannot be resampled to a TETRA rate");
    rc |= expect_tetra_advice("replay at 162 kHz, brief", &opts, 162000, 1,
                              "DSP rate 162 kHz is outside 36 to 144 kHz, and this replay cannot be resampled to one");
    rc |= expect_tetra_advice("replay, brief", &opts, 50000, 1,
                              "DSP rate 50 kHz is no multiple of 18 kHz, and this replay cannot be resampled to one");
    /* Issue #743: a raw I/Q stream re-plans to TETRA's rate through a restart, so only a rate no plan resamples to one
       reaches the advice, which names the sending program's rate as the fix, never a DSP bandwidth in a spec. */
    opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "iqtcp:127.0.0.1:1234:240000:cs16");
    rc |= expect_tetra_advice("stream at 48 kHz", &opts, 48000, 0,
                              "TETRA cannot decode at this I/Q stream's sample rate; set the sending program's sample "
                              "rate to 48 or 96 kHz");
    rc |= expect_tetra_advice("stream at 48 kHz, brief", &opts, 48000, 1,
                              "TETRA cannot use this I/Q stream's rate; send 48 or 96 kHz instead");
    rc |= expect_tetra_advice("stream at 72 kHz", &opts, 72000, 0, "");
    opts.audio_in_type = AUDIO_IN_PULSE;
    /* Issue #743 (B14): a session started as a replay keeps its replay flags after a config apply moves it onto a live
       rtl_tcp radio. That radio gets the live advice, never the replay's. */
    opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof opts.audio_in_dev, "%s", "rtltcp:127.0.0.1:1234");
    opts.iq_replay_requested = 1;
    opts.iq_replay_active = 1;
    rc |=
        expect_tetra_advice("live rtl_tcp after a replay", &opts, 48000, 0,
                            "TETRA needs a 72 kHz DSP bandwidth, not 48 kHz; dsd-neo does not change it on its own, so "
                            "set it to 72 kHz (-i rtltcp:host:port:freq:gain:ppm:72)");
    char tiny[1];
    if (dsd_tetra_dsp_rate_advice(&opts, 48000, 0, NULL, 8U) != -1
        || dsd_tetra_dsp_rate_advice(&opts, 48000, 0, tiny, 0U) != -1) {
        DSD_FPRINTF(stderr, "a missing buffer should be refused\n");
        rc = 1;
    }
    return rc;
}

/*
 * The menu's mode picker and the label that reads the mode back both come from
 * this table; every preset needs a name and nothing outside the enum may crash.
 */
static int
test_display_names(void) {
    static const struct {
        dsdneoUserDecodeMode mode;
        const char* name;
    } cases[] = {
        {DSDCFG_MODE_UNSET, "Unset"},
        {DSDCFG_MODE_AUTO, "Auto"},
        {DSDCFG_MODE_P25P1, "P25 Phase 1"},
        {DSDCFG_MODE_P25P2, "P25 Phase 2"},
        {DSDCFG_MODE_TDMA, "P25 (Phase 1 + 2)"},
        {DSDCFG_MODE_DMR, "DMR"},
        {DSDCFG_MODE_DMR_MONO, "DMR (single slot)"},
        {DSDCFG_MODE_NXDN48, "NXDN48"},
        {DSDCFG_MODE_NXDN96, "NXDN96"},
        {DSDCFG_MODE_X2TDMA, "X2-TDMA"},
        {DSDCFG_MODE_YSF, "YSF"},
        {DSDCFG_MODE_DSTAR, "D-STAR"},
        {DSDCFG_MODE_EDACS_PV, "EDACS / ProVoice"},
        {DSDCFG_MODE_DPMR, "dPMR"},
        {DSDCFG_MODE_M17, "M17"},
        {DSDCFG_MODE_ANALOG, "Analog"},
        {DSDCFG_MODE_AM, "AM"},
        {DSDCFG_MODE_TETRA, "TETRA"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* got = dsd_decode_mode_display_name(cases[i].mode);
        if (got == NULL || strcmp(got, cases[i].name) != 0) {
            DSD_FPRINTF(stderr, "display name for mode %d: got %s want %s\n", (int)cases[i].mode, got ? got : "(null)",
                        cases[i].name);
            return 1;
        }
    }
    /* Every enumerator between UNSET and the last preset (TETRA) is covered by the table above. */
    for (int m = (int)DSDCFG_MODE_UNSET; m <= (int)DSDCFG_MODE_TETRA; m++) {
        if (strcmp(dsd_decode_mode_display_name((dsdneoUserDecodeMode)m), "Unknown") == 0) {
            DSD_FPRINTF(stderr, "mode %d has no display name\n", m);
            return 1;
        }
    }
    if (strcmp(dsd_decode_mode_display_name((dsdneoUserDecodeMode)99), "Unknown") != 0
        || strcmp(dsd_decode_mode_display_name((dsdneoUserDecodeMode)-1), "Unknown") != 0) {
        DSD_FPRINTF(stderr, "out-of-range modes should name as Unknown\n");
        return 1;
    }
    return 0;
}

/* Leaving the TETRA preset drops what the TETRA decoder published for the frontends (bumping its generation), as it
   drops the decoder's state; staying on TETRA keeps it. */
static int
test_leaving_tetra_clears_its_publication(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    int rc = 0;
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) != 0
        || opts->frame_tetra != 1) {
        DSD_FPRINTF(stderr, "TETRA preset did not enable the TETRA decoder\n");
        rc = 1;
    }
    state->tetra_pub.generation = 4U;
    state->tetra_pub.mode = DSD_TETRA_MODE_TMO_DOWNLINK;
    state->tetra_pub.mcc = 262U;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) != 0
        || state->tetra_pub.mode != DSD_TETRA_MODE_TMO_DOWNLINK || state->tetra_pub.generation != 4U) {
        DSD_FPRINTF(stderr, "re-applying TETRA should keep its publication\n");
        rc = 1;
    }
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) != 0
        || opts->frame_tetra != 0 || state->tetra_pub.mode != DSD_TETRA_MODE_NONE || state->tetra_pub.mcc != 0U
        || state->tetra_pub.generation != 5U) {
        DSD_FPRINTF(stderr, "leaving TETRA should clear its publication: mode %u generation %u\n",
                    (unsigned)state->tetra_pub.mode, (unsigned)state->tetra_pub.generation);
        rc = 1;
    }
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

static int g_tetra_ext_cleanups;

static void
count_tetra_ext_cleanup(void* ptr) {
    g_tetra_ext_cleanups++;
    free(ptr);
}

/* A mode no preset implements (UNSET, which a config's [mode] without a decode key passes) is refused before anything
   changes: a TETRA session keeps its decoder flag, its state extension, the burst the frame sync captured for it and
   its publication. */
static int
test_refused_mode_keeps_tetra(void) {
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    int* ext = (int*)calloc(1U, sizeof(int));
    int rc = 0;
    if (!opts || !state || !ext) {
        free(ext);
        free(opts);
        free(state);
        return 1;
    }
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) != 0
        || dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_TETRA, ext, count_tetra_ext_cleanup) != 0) {
        DSD_FPRINTF(stderr, "TETRA session setup failed\n");
        free(ext);
        dsd_state_ext_free_all(state);
        free(state);
        free(opts);
        return 1;
    }
    g_tetra_ext_cleanups = 0;
    state->tetra_sync.polarity = 1;
    state->tetra_pub.generation = 4U;
    state->tetra_pub.mode = DSD_TETRA_MODE_TMO_DOWNLINK;
    if (dsd_apply_decode_mode_preset(DSDCFG_MODE_UNSET, DSD_DECODE_PRESET_PROFILE_CONFIG, opts, state) != -1) {
        DSD_FPRINTF(stderr, "an unset mode should be refused\n");
        rc = 1;
    }
    if (opts->frame_tetra != 1 || dsd_state_ext_get(state, DSD_STATE_EXT_PROTO_TETRA) != ext
        || g_tetra_ext_cleanups != 0 || state->tetra_sync.polarity != 1
        || state->tetra_pub.mode != DSD_TETRA_MODE_TMO_DOWNLINK || state->tetra_pub.generation != 4U) {
        DSD_FPRINTF(stderr, "a refused mode changed the TETRA session: frame_tetra %d cleanups %d\n", opts->frame_tetra,
                    g_tetra_ext_cleanups);
        rc = 1;
    }
    dsd_state_ext_free_all(state);
    free(state);
    free(opts);
    return rc;
}

/* Issue #1027: the presets whose own code writes a timing record the symbol rate it stands for, right after the
   preset, from a state that records another. */
static int
test_preset_bodies_record_their_symbol_rate(void) {
    static const struct {
        dsdneoUserDecodeMode mode;
        dsdDecodePresetProfile profile;
        int want_symbol_rate_hz;
    } k_rows[] = {
        {DSDCFG_MODE_P25P2, DSD_DECODE_PRESET_PROFILE_CLI, 6000},
        {DSDCFG_MODE_NXDN48, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, 2400},
        {DSDCFG_MODE_NXDN96, DSD_DECODE_PRESET_PROFILE_INTERACTIVE, 4800},
        {DSDCFG_MODE_EDACS_PV, DSD_DECODE_PRESET_PROFILE_CLI, 9600},
        {DSDCFG_MODE_DPMR, DSD_DECODE_PRESET_PROFILE_CLI, 2400},
        {DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, 18000},
    };

    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    for (size_t i = 0; i < sizeof k_rows / sizeof k_rows[0]; i++) {
        DSD_MEMSET(opts, 0, sizeof *opts);
        DSD_MEMSET(state, 0, sizeof *state);
        state->samplesPerSymbol = 7;
        state->symbolCenter = 3;
        state->symbol_timing_symbol_rate_hz = 1234;
        if (dsd_apply_decode_mode_preset(k_rows[i].mode, k_rows[i].profile, opts, state) != 0
            || state->symbol_timing_symbol_rate_hz != k_rows[i].want_symbol_rate_hz) {
            DSD_FPRINTF(stderr, "preset %d records %d symbols/s at %d/%d, want %d\n", (int)k_rows[i].mode,
                        state->symbol_timing_symbol_rate_hz, state->samplesPerSymbol, state->symbolCenter,
                        k_rows[i].want_symbol_rate_hz);
            rc = 1;
        }
        dsd_state_ext_free_all(state);
    }
    free(opts);
    free(state);
    return rc;
}

/* Issue #1027: the preset timing (dsd_apply_decode_mode_symbol_timing()) records the mode's symbol rate, kept through
   its rescale; the start timing records the rate of the 48 kHz values it keeps or falls back to, and leaves the record
   where it writes nothing. Each from a state that records another. */
static int
test_start_symbol_timing_records_the_symbol_rate(void) {
    static const struct {
        dsdneoUserDecodeMode mode;
        int rate_hz;
        int want_symbol_rate_hz;
    } k_preset_rows[] = {
        {DSDCFG_MODE_DMR, 48000, 4800},    {DSDCFG_MODE_DMR, 96000, 4800},      {DSDCFG_MODE_P25P1, 96000, 4800},
        {DSDCFG_MODE_P25P2, 96000, 6000},  {DSDCFG_MODE_NXDN48, 96000, 2400},   {DSDCFG_MODE_NXDN96, 96000, 4800},
        {DSDCFG_MODE_DPMR, 44100, 2400},   {DSDCFG_MODE_EDACS_PV, 96000, 9600}, {DSDCFG_MODE_DSTAR, 96000, 4800},
        {DSDCFG_MODE_YSF, 96000, 4800},    {DSDCFG_MODE_M17, 96000, 4800},      {DSDCFG_MODE_X2TDMA, 96000, 4800},
        {DSDCFG_MODE_TETRA, 48000, 18000}, {DSDCFG_MODE_DMR_MONO, 96000, 4800},
    };

    static const struct {
        dsdneoUserDecodeMode mode;
        int rate_hz;
        int sps;
        int center;
        int want_symbol_rate_hz;
    } k_start_rows[] = {
        /* the four kept values, from an earlier session's rate */
        {DSDCFG_MODE_AUTO, 96000, 10, 4, 9600},
        {DSDCFG_MODE_TDMA, 96000, 16, 6, 6000},
        {DSDCFG_MODE_TDMA, 96000, 20, 8, 4800},
        {DSDCFG_MODE_AUTO, 96000, 40, 18, 2400},
        /* the fallback */
        {DSDCFG_MODE_AUTO, 48000, 3, 1, 4800},
        {DSDCFG_MODE_TDMA, 48000, 20, 9, 4800},
        /* the early return: a timing one of the decoders runs at, already at 48 kHz */
        {DSDCFG_MODE_AUTO, 48000, 8, 3, 1234},
        {DSDCFG_MODE_TDMA, 48000, 10, 4, 1234},
        /* a mode with its own symbol rate */
        {DSDCFG_MODE_P25P2, 48000, 10, 4, 6000},
        {DSDCFG_MODE_TETRA, 48000, 10, 4, 18000},
        /* no timing of its own */
        {DSDCFG_MODE_ANALOG, 48000, 20, 9, 1234},
    };

    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1, sizeof(dsd_opts));
    dsd_state* state = (dsd_state*)calloc(1, sizeof(dsd_state));
    if (!opts || !state) {
        free(opts);
        free(state);
        return 1;
    }
    for (size_t i = 0; i < sizeof k_preset_rows / sizeof k_preset_rows[0]; i++) {
        DSD_MEMSET(state, 0, sizeof *state);
        state->symbol_timing_symbol_rate_hz = 1234;
        if (dsd_apply_decode_mode_symbol_timing(k_preset_rows[i].mode, k_preset_rows[i].rate_hz, state) != 0
            || state->symbol_timing_symbol_rate_hz != k_preset_rows[i].want_symbol_rate_hz) {
            DSD_FPRINTF(stderr, "preset timing, mode %d at %d: records %d symbols/s, want %d\n",
                        (int)k_preset_rows[i].mode, k_preset_rows[i].rate_hz, state->symbol_timing_symbol_rate_hz,
                        k_preset_rows[i].want_symbol_rate_hz);
            rc = 1;
        }
    }
    for (size_t i = 0; i < sizeof k_start_rows / sizeof k_start_rows[0]; i++) {
        DSD_MEMSET(opts, 0, sizeof *opts);
        DSD_MEMSET(state, 0, sizeof *state);
        (void)dsd_apply_decode_mode_preset(k_start_rows[i].mode, DSD_DECODE_PRESET_PROFILE_CLI, opts, state);
        state->samplesPerSymbol = k_start_rows[i].sps;
        state->symbolCenter = k_start_rows[i].center;
        state->symbol_timing_rate_hz = k_start_rows[i].rate_hz;
        state->symbol_timing_symbol_rate_hz = 1234;
        (void)dsd_decode_mode_set_start_symbol_timing(k_start_rows[i].mode, opts, state);
        if (state->symbol_timing_symbol_rate_hz != k_start_rows[i].want_symbol_rate_hz) {
            DSD_FPRINTF(stderr, "start timing, mode %d over %d/%d at %d: records %d symbols/s at %d/%d, want %d\n",
                        (int)k_start_rows[i].mode, k_start_rows[i].sps, k_start_rows[i].center, k_start_rows[i].rate_hz,
                        state->symbol_timing_symbol_rate_hz, state->samplesPerSymbol, state->symbolCenter,
                        k_start_rows[i].want_symbol_rate_hz);
            rc = 1;
        }
        dsd_state_ext_free_all(state);
    }
    free(opts);
    free(state);
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_display_names();
    rc |= test_leaving_tetra_clears_its_publication();
    rc |= test_refused_mode_keeps_tetra();
    rc |= test_auto_profile_differences();
    rc |= test_p25p2_prefers_qpsk();
    rc |= test_dmr_prefers_gfsk();
    rc |= test_dmr_mono_preset_restores_single_slot_decoder();
    rc |= test_dmr_preserves_manual_c4fm_lock();
    rc |= test_interactive_x2_and_ysf_behavior();
    rc |= test_cli_preset_mapping_and_guards();
    rc |= test_remaining_preset_modes();
    rc |= test_start_symbol_timing();
    rc |= test_preset_bodies_record_their_symbol_rate();
    rc |= test_start_symbol_timing_records_the_symbol_rate();
    rc |= test_symbol_timing_and_inference();
    rc |= test_analog_monitor_is_not_a_one_way_door();
    rc |= test_analog_demod_follows_the_preset();
    rc |= test_am_preset();
    rc |= test_am_input_rules();
    rc |= test_tetra_rate_rules();
    rc |= test_tetra_input_rules();
    return rc;
}

// NOLINTEND(clang-analyzer-optin.performance.Padding)
