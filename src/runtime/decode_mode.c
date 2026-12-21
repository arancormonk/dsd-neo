// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/tetra_publication.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <stddef.h>
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/runtime/config.h"

/* The -f selectors that are decode presets. The others (ProVoice/EDACS, the M17 encoder and the like) are handled by
   the CLI itself; 'r' (single-slot DMR) reaches here as 's'. A table, so a new preset adds a row. */
static const struct {
    char selector;
    dsdneoUserDecodeMode mode;
} k_cli_presets[] = {
    {'a', DSDCFG_MODE_AUTO},   {'A', DSDCFG_MODE_ANALOG}, {'M', DSDCFG_MODE_AM},     {'d', DSDCFG_MODE_DSTAR},
    {'x', DSDCFG_MODE_X2TDMA}, {'t', DSDCFG_MODE_TDMA},   {'1', DSDCFG_MODE_P25P1},  {'2', DSDCFG_MODE_P25P2},
    {'s', DSDCFG_MODE_DMR},    {'i', DSDCFG_MODE_NXDN48}, {'n', DSDCFG_MODE_NXDN96}, {'y', DSDCFG_MODE_YSF},
    {'m', DSDCFG_MODE_DPMR},   {'z', DSDCFG_MODE_M17},    {'T', DSDCFG_MODE_TETRA},
};

int
dsd_decode_mode_from_cli_preset(char preset, dsdneoUserDecodeMode* out_mode) {
    if (!out_mode) {
        return -1;
    }
    for (size_t i = 0; i < sizeof k_cli_presets / sizeof k_cli_presets[0]; i++) {
        if (k_cli_presets[i].selector == preset) {
            *out_mode = k_cli_presets[i].mode;
            return 0;
        }
    }
    return -1;
}

dsd_decode_mode_profile
dsd_decode_mode_profile_for(dsdneoUserDecodeMode mode) {
    dsd_decode_mode_profile profile = {4800, 4, DSD_FRAME_SYNC_SPS_PROFILE_4800_4};

    switch (mode) {
        case DSDCFG_MODE_TETRA:
            profile.symbol_rate_hz = 18000;
            profile.sps_profile_index = DSD_FRAME_SYNC_SPS_PROFILE_18000_4;
            break;
        case DSDCFG_MODE_P25P2:
            profile.symbol_rate_hz = 6000;
            profile.sps_profile_index = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
            break;
        case DSDCFG_MODE_NXDN48:
        case DSDCFG_MODE_DPMR:
            profile.symbol_rate_hz = 2400;
            profile.sps_profile_index = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
            break;
        case DSDCFG_MODE_EDACS_PV:
            profile.symbol_rate_hz = 9600;
            profile.levels = 2;
            profile.sps_profile_index = DSD_FRAME_SYNC_SPS_PROFILE_9600_2;
            break;
        case DSDCFG_MODE_DSTAR:
            /* Two levels, not four. Left on the 4800/4 default the published
               profile asks the front end for the P25 C4FM filter and parks the
               hunt on an index frame_sync_sps_profile_has_candidate() never
               offers a D-STAR-only session -- so it cannot sync until the hunt
               dwells out and rotates away from what it was just told. */
            profile.levels = 2;
            profile.sps_profile_index = DSD_FRAME_SYNC_SPS_PROFILE_4800_2;
            break;
        /* X2-TDMA belongs here too (discussion #717): Motorola's two-slot TDMA reuses the P25 Phase 1 modulation and its
           9600 bit/s, so 4800 sym/s over four levels, not P25 Phase 2's 6000. */
        /* NXDN96 belongs here and not with NXDN48: 9600 bps over four levels is
           4800 sym/s. The hunt agrees -- frame_sync_sps_profile_has_candidate()
           offers NXDN96 only at 4800_4, so a mode put on 2400_4 would search a
           profile that can never match it. */
        default: break;
    }

    return profile;
}

int
dsd_rtl_channel_profile_for(const dsd_opts* opts, int symbol_rate_hz, int levels, int rf_mod) {
    if (symbol_rate_hz == 18000) {
        /* TETRA's own profile describes its CQPSK receive chain; a request for the FSK discriminator gets WIDE, the
           filter TETRA runs there, so the TETRA profile never lands on the discriminator. */
        return rf_mod == 1 ? DSD_RTL_STREAM_CHANNEL_PROFILE_TETRA : DSD_RTL_STREAM_CHANNEL_PROFILE_WIDE;
    }
    if (symbol_rate_hz == 2400 || (symbol_rate_hz == 4800 && levels == 2)) {
        return DSD_RTL_STREAM_CHANNEL_PROFILE_6K25;
    }
    if (symbol_rate_hz == 9600) {
        return DSD_RTL_STREAM_CHANNEL_PROFILE_PROVOICE;
    }
    if (rf_mod == 1) {
        return DSD_RTL_STREAM_CHANNEL_PROFILE_P25_CQPSK;
    }
    if (symbol_rate_hz == 6000 || rf_mod == 2 || dsd_opts_uses_wide_4800_profile(opts)) {
        return DSD_RTL_STREAM_CHANNEL_PROFILE_12K5;
    }
    return DSD_RTL_STREAM_CHANNEL_PROFILE_P25_C4FM;
}

/* The decode presets (k_decode_mode_presets, below the functions they apply). */
typedef struct decode_mode_preset decode_mode_preset;
static const decode_mode_preset* decode_mode_preset_find(dsdneoUserDecodeMode mode);

/**
 * @brief The symbol timing a preset starts a mode off on, at 48 kHz.
 *
 * Each is 48000 over the mode's symbol rate (dsd_decode_mode_profile_for()), rounded for TETRA. NXDN96 runs at
 * 4800 symbols/s (NXDN TS 1-A table 2.3-1: 9600 bit/s over four levels), so it starts at 10 like every other
 * 4800 mode. It used to start at 20, the 2400 timing: on an audio input a single-profile hunt never retimes, so
 * `-fn` never synchronized there (issue #1027).
 */
static void
decode_mode_base_symbol_timing(dsdneoUserDecodeMode mode, int* out_sps, int* out_center) {
    int sps = 10;

    switch (mode) {
        case DSDCFG_MODE_P25P2: sps = 8; break;
        case DSDCFG_MODE_NXDN48:
        case DSDCFG_MODE_DPMR: sps = 20; break;
        case DSDCFG_MODE_EDACS_PV: sps = 5; break;
        case DSDCFG_MODE_TETRA: sps = 3; break;
        default: sps = 10; break;
    }

    if (out_sps) {
        *out_sps = sps;
    }
    if (out_center) {
        *out_center = dsd_opts_symbol_center(sps);
    }
}

int
dsd_decode_mode_has_preset(dsdneoUserDecodeMode mode) {
    return decode_mode_preset_find(mode) != NULL ? 1 : 0;
}

int
dsd_apply_decode_mode_symbol_timing(dsdneoUserDecodeMode mode, int effective_input_rate_hz, dsd_state* state) {
    if (!state || !decode_mode_preset_find(mode)) {
        return -1;
    }

    int base_sps = 10;
    int base_center = 4;
    decode_mode_base_symbol_timing(mode, &base_sps, &base_center);
    dsd_state_set_symbol_timing(state, base_sps, base_center, dsd_decode_mode_profile_for(mode).symbol_rate_hz);
    state->symbol_timing_rate_hz = 48000;

    if (effective_input_rate_hz <= 0 || effective_input_rate_hz == 48000) {
        return 0;
    }

    dsd_state_rescale_symbol_timing(state, 48000, effective_input_rate_hz);
    return 0;
}

int
dsd_decode_mode_has_own_symbol_rate(dsdneoUserDecodeMode mode) {
    switch (mode) {
        case DSDCFG_MODE_AUTO:
        case DSDCFG_MODE_TDMA:
        case DSDCFG_MODE_ANALOG:
        case DSDCFG_MODE_AM: return 0;
        default: return decode_mode_preset_find(mode) != NULL ? 1 : 0;
    }
}

/* Whether a decoder @p o enables runs at the symbol rate @p sps48 samples per symbol at 48 kHz stand for: the base
   timings of decode_mode_base_symbol_timing(), by decoder. */
static int
decode_mode_enabled_decoder_starts_at(const dsd_opts* o, int sps48) {
    switch (sps48) {
        case 10:
            return o->frame_p25p1 || o->frame_dmr || o->frame_ysf || o->frame_m17 || o->frame_dstar || o->frame_x2tdma
                   || o->frame_nxdn96;
        case 8: return o->frame_p25p2 != 0;
        case 20: return o->frame_nxdn48 || o->frame_dpmr;
        case 5: return o->frame_provoice != 0;
        default: return 0;
    }
}

/* The symbol rate @p sps48 samples per symbol at 48 kHz stand for, for the base timings a decoder starts at
   (decode_mode_enabled_decoder_starts_at()). */
static int
decode_mode_base_symbol_rate(int sps48) {
    switch (sps48) {
        case 8: return 6000;
        case 20: return 2400;
        case 5: return 9600;
        default: return 4800;
    }
}

int
dsd_decode_mode_set_start_symbol_timing(dsdneoUserDecodeMode mode, const dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return 0;
    }
    if (dsd_decode_mode_has_own_symbol_rate(mode)) {
        (void)dsd_apply_decode_mode_symbol_timing(mode, 48000, state);
        return 1;
    }
    if (mode != DSDCFG_MODE_AUTO && mode != DSDCFG_MODE_TDMA) {
        return 0;
    }
    /* A multi-rate preset keeps a start profile one of its decoders runs at. The timing in force is read at the rate
       it is in: base values at 48 kHz, or on a state an earlier session used, that session's rate. */
    const int rate_hz = dsd_state_symbol_timing_rate(state);
    const int sps48 = (int)(((long long)state->samplesPerSymbol * 48000LL + (rate_hz / 2)) / rate_hz);
    if (decode_mode_enabled_decoder_starts_at(opts, sps48)) {
        if (rate_hz == 48000) {
            return 0;
        }
        /* Kept, as that profile's own 48 kHz values: the next open rounds them once, not the rounded value again. */
        dsd_state_set_symbol_timing(state, sps48, dsd_opts_symbol_center(sps48), decode_mode_base_symbol_rate(sps48));
    } else {
        dsd_state_set_symbol_timing(state, 10, 4, 4800);
    }
    state->symbol_timing_rate_hz = 48000;
    return 1;
}

/* A preset's own modulation, unless a -m lock already names one. The lock is the operator naming the demodulator, "no
 * auto override", and it holds whichever side of the preset it is written on: `-mq -f1` is `-f1 -mq`. The mid-session
 * path releases the lock before it applies a preset (decode_mode_stage_preset()). A config's [mode] demod applies after
 * the preset; without one the lock stands, so `-mq` then a config `decode = "p25p1"` runs P25p1 on QPSK. */
static void
decode_mode_preset_modulation(dsd_opts* o, dsd_state* s, int rf_mod) {
    if (o->mod_cli_lock) {
        return;
    }
    o->mod_c4fm = rf_mod == 0;
    o->mod_qpsk = rf_mod == 1;
    o->mod_gfsk = rf_mod == 2;
    s->rf_mod = rf_mod;
}

static void
decode_mode_apply_auto(dsdDecodePresetProfile p, dsd_opts* o, dsd_state* s) {
    /* AUTO means "hunt every digital protocol", and it means that from all three entry points. It is
       also the default: initOpts() starts every session on this decoder set and on the CLI-only
       modulation and audio layout below, so a session that names no -f runs exactly -fa. The config
       and interactive paths used to skip this block entirely -- a behavior-preserving carve-out from
       when their preset code was separate -- which left `decode = "auto"` and the wizard's Auto
       decoding only the old dsd_init default set, no NXDN, dPMR, ProVoice or M17. It also broke the
       autosave round trip: a -fa session saves as `auto` and came back narrower than it went out. The
       audio layout and modulation below stay CLI-only, because the config path owns those through
       [mode] demod and its output keys, and the interactive path through the wizard's own answers. */
    o->frame_dstar = 1;
    o->frame_x2tdma = 1;
    o->frame_p25p1 = 1;
    o->frame_p25p2 = 1;
    o->inverted_p2 = 0;
    o->frame_nxdn48 = 1;
    o->frame_nxdn96 = 1;
    o->frame_dmr = 1;
    o->frame_dpmr = 1;
    o->frame_provoice = 1;
    o->frame_ysf = 1;
    o->frame_m17 = 1;
    if (p == DSD_DECODE_PRESET_PROFILE_CLI) {
        /* Cleared together, like every sibling preset does. Applied mid-session
         * (the Qt radio panel's decode chips), a preset that leaves the previous
         * one's GFSK flag set publishes mod_c4fm=1 && mod_gfsk=1 -- an opts pair
         * the demodulator and the UI's modulation readout then disagree about.
         *
         * Skipped under mod_cli_lock, as decode_mode_apply_dmr() already does:
         * the lock means the operator named a modulation on the command line, and
         * frame_sync_apply_cli_mod_lock() re-derives rf_mod from these flags on
         * every pass -- so clearing mod_gfsk here would turn `-mg -fa` into a
         * permanent C4FM lock the SPS hunt is then forbidden to correct. The
         * mid-session path clears the lock before it applies a preset. On the config
         * path the lock is set by [mode] demod, which apply_demod_config() applies
         * after this preset, so that key wins there regardless. */
        if (!o->mod_cli_lock) {
            o->mod_c4fm = 1;
            o->mod_qpsk = 0;
            o->mod_gfsk = 0;
            s->rf_mod = 0;
        }
        o->dmr_stereo = 1;
        o->dmr_mono = 0;
        o->pulse_digi_rate_out = 8000;
        o->pulse_digi_out_channels = 2;
    }
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "AUTO");
}

static void
decode_mode_apply_p25p1(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 1;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    o->dmr_stereo = 0;
    s->dmr_stereo = 0;
    decode_mode_preset_modulation(o, s, 0);
    o->dmr_mono = 0;
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    o->ssize = 36;
    o->msize = 15;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "P25p1");
}

static void
decode_mode_apply_p25p2(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 1;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    dsd_state_set_symbol_timing(s, 8, 3, 6000);
    decode_mode_preset_modulation(o, s, 1);
    o->dmr_stereo = 1;
    s->dmr_stereo = 0;
    o->dmr_mono = 0;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "P25p2");
}

static void
decode_mode_apply_dmr(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->inverted_p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 1;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    if (!o->mod_cli_lock) {
        o->mod_c4fm = 0;
        o->mod_qpsk = 0;
        o->mod_gfsk = 1;
        s->rf_mod = 2;
    }
    o->dmr_stereo = 1;
    o->dmr_mono = 0;
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 2;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "DMR");
}

static void
decode_mode_apply_dmr_mono(dsd_opts* o, dsd_state* s) {
    decode_mode_apply_dmr(o, s);
    o->dmr_stereo = 0;
    s->dmr_stereo = 0;
    o->dmr_mono = 1;
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 2;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "DMR-Mono");
}

static void
decode_mode_apply_nxdn48(dsdDecodePresetProfile p, dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 1;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    dsd_state_set_symbol_timing(s, 20, 9, 2400);
    decode_mode_preset_modulation(o, s, 0);
    o->dmr_stereo = 0;
    if (p != DSD_DECODE_PRESET_PROFILE_CONFIG) {
        s->dmr_stereo = 0;
        o->dmr_mono = 0;
    }
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "NXDN48");
}

static void
decode_mode_apply_nxdn96(dsdDecodePresetProfile p, dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 1;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    dsd_state_set_symbol_timing(s, 10, 4, 4800); /* 4800 symbols/s: decode_mode_base_symbol_timing() */
    decode_mode_preset_modulation(o, s, 0);
    o->dmr_stereo = 0;
    if (p != DSD_DECODE_PRESET_PROFILE_CONFIG) {
        s->dmr_stereo = 0;
        o->dmr_mono = 0;
    }
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "NXDN96");
}

static void
decode_mode_apply_x2tdma(dsdDecodePresetProfile p, dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 1;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    decode_mode_preset_modulation(o, s, 0);
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = (p == DSD_DECODE_PRESET_PROFILE_INTERACTIVE) ? 1 : 2;
    o->dmr_stereo = 0;
    o->dmr_mono = 0;
    s->dmr_stereo = 0;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "X2-TDMA");
}

static void
decode_mode_apply_ysf(dsdDecodePresetProfile p, dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 1;
    o->frame_m17 = 0;
    decode_mode_preset_modulation(o, s, 0);
    o->dmr_mono = 0;
    o->pulse_digi_rate_out = 8000;
    if (p != DSD_DECODE_PRESET_PROFILE_CONFIG) {
        o->dmr_stereo = 0;
        s->dmr_stereo = 0;
        o->pulse_digi_out_channels = 1;
    } else {
        o->dmr_stereo = 1;
        o->pulse_digi_out_channels = 2;
    }
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "YSF");
}

static void
decode_mode_apply_dstar(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 1;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    o->dmr_stereo = 0;
    o->dmr_mono = 0;
    s->dmr_stereo = 0;
    /* Set alongside rf_mod, not left to whatever the last preset chose: applied
     * mid-session, a stale flag here contradicts rf_mod and strands the UI's
     * modulation control on a value the demodulator is not on. Skipped under
     * mod_cli_lock for the reason decode_mode_apply_auto() spells out: the lock
     * makes these flags the operator's own answer, and rewriting them pins the
     * session to a modulation nothing can move it off.
     *
     * GFSK, not C4FM: D-STAR is GMSK over two levels, which is what its 4800/2
     * symbol profile says and what frame_sync_apply_sps_hunt_profile() normalises
     * rf_mod to the moment the hunt lands on that profile. Naming C4FM here only
     * put the flags a pass behind the demodulator. */
    if (!o->mod_cli_lock) {
        o->mod_c4fm = 0;
        o->mod_qpsk = 0;
        o->mod_gfsk = 1;
        s->rf_mod = 2;
    }
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "DSTAR");
}

static void
decode_mode_apply_edacs_pv(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 1;
    s->ea_mode = 0;
    s->esk_mask = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    dsd_state_set_symbol_timing(s, 5, 2, 9600);
    decode_mode_preset_modulation(o, s, 2);
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    o->dmr_stereo = 0;
    o->dmr_mono = 0;
    s->dmr_stereo = 0;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "EDACS/PV");
}

static void
decode_mode_apply_dpmr(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_provoice = 0;
    o->frame_dpmr = 1;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    dsd_state_set_symbol_timing(s, 20, 9, 2400);
    decode_mode_preset_modulation(o, s, 0);
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    o->dmr_stereo = 0;
    o->dmr_mono = 0;
    s->dmr_stereo = 0;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "dPMR");
}

static void
decode_mode_apply_m17(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_provoice = 0;
    o->frame_dpmr = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 1;
    decode_mode_preset_modulation(o, s, 0);
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    o->dmr_stereo = 0;
    o->dmr_mono = 0;
    s->dmr_stereo = 0;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "M17");
}

static void
decode_mode_apply_tdma(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 1;
    o->frame_p25p2 = 1;
    o->inverted_p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 1;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    decode_mode_preset_modulation(o, s, 0);
    o->dmr_stereo = 1;
    o->dmr_mono = 0;
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 2;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "TDMA");
}

static void
decode_mode_apply_tetra(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    o->frame_tetra = 1;
    dsd_state_set_symbol_timing(s, 3, 1, 18000);
    decode_mode_preset_modulation(o, s, 1);
    o->dmr_stereo = 0;
    s->dmr_stereo = 0;
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "TETRA");
}

static void
decode_mode_apply_analog(dsd_opts* o, dsd_state* s) {
    o->frame_dstar = 0;
    o->frame_x2tdma = 0;
    o->frame_p25p1 = 0;
    o->frame_p25p2 = 0;
    o->frame_nxdn48 = 0;
    o->frame_nxdn96 = 0;
    o->frame_dmr = 0;
    o->frame_dpmr = 0;
    o->frame_provoice = 0;
    o->frame_ysf = 0;
    o->frame_m17 = 0;
    o->pulse_digi_rate_out = 8000;
    o->pulse_digi_out_channels = 1;
    o->dmr_stereo = 0;
    s->dmr_stereo = 0;
    o->dmr_mono = 0;
    /* As in the other presets: rf_mod and the mod_* flags are one answer, and
     * leaving half of it behind makes them disagree on a live session -- and, as
     * there, the operator's own `-m` answer outranks the preset's. */
    if (!o->mod_cli_lock) {
        o->mod_c4fm = 1;
        o->mod_qpsk = 0;
        o->mod_gfsk = 0;
        s->rf_mod = 0;
    }
    o->monitor_input_audio = 1;
    o->analog_only = 1;
    o->analog_demod = DSD_ANALOG_DEMOD_FM;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "Analog Monitor");
}

/* AM (issue #524): the analog monitor with the AM envelope detector, which only an IQ radio input can run. The CLI,
   config, wizard and command paths refuse it on PCM input, or fall back to Analog, before they get here
   (dsd_decode_mode_runs_on_input(), and dsd_decode_mode_input_spec_is_iq() before the input opens). */
static void
decode_mode_apply_am(dsd_opts* o, dsd_state* s) {
    decode_mode_apply_analog(o, s);
    o->analog_demod = DSD_ANALOG_DEMOD_AM;
    DSD_SNPRINTF(o->output_name, sizeof o->output_name, "%s", "AM Monitor");
}

/* Every decode preset. The profiled ones (AUTO, NXDN48, NXDN96, X2-TDMA, YSF) read the caller's profile, the rest
   apply the same way from every entry point. One table, so a mode is refused before anything changes
   (dsd_apply_decode_mode_preset()) by the same lookup that applies it. */
struct decode_mode_preset {
    dsdneoUserDecodeMode mode;
    void (*apply)(dsd_opts* o, dsd_state* s);
    void (*apply_profiled)(dsdDecodePresetProfile p, dsd_opts* o, dsd_state* s);
};

static const decode_mode_preset k_decode_mode_presets[] = {
    {DSDCFG_MODE_AUTO, NULL, decode_mode_apply_auto},
    {DSDCFG_MODE_NXDN48, NULL, decode_mode_apply_nxdn48},
    {DSDCFG_MODE_NXDN96, NULL, decode_mode_apply_nxdn96},
    {DSDCFG_MODE_X2TDMA, NULL, decode_mode_apply_x2tdma},
    {DSDCFG_MODE_YSF, NULL, decode_mode_apply_ysf},
    {DSDCFG_MODE_P25P1, decode_mode_apply_p25p1, NULL},
    {DSDCFG_MODE_P25P2, decode_mode_apply_p25p2, NULL},
    {DSDCFG_MODE_DMR, decode_mode_apply_dmr, NULL},
    {DSDCFG_MODE_DMR_MONO, decode_mode_apply_dmr_mono, NULL},
    {DSDCFG_MODE_DSTAR, decode_mode_apply_dstar, NULL},
    {DSDCFG_MODE_EDACS_PV, decode_mode_apply_edacs_pv, NULL},
    {DSDCFG_MODE_DPMR, decode_mode_apply_dpmr, NULL},
    {DSDCFG_MODE_M17, decode_mode_apply_m17, NULL},
    {DSDCFG_MODE_TDMA, decode_mode_apply_tdma, NULL},
    {DSDCFG_MODE_TETRA, decode_mode_apply_tetra, NULL},
    {DSDCFG_MODE_ANALOG, decode_mode_apply_analog, NULL},
    {DSDCFG_MODE_AM, decode_mode_apply_am, NULL},
};

/* The preset that applies @p mode, or NULL for a mode no preset implements (DSDCFG_MODE_UNSET among them). */
static const decode_mode_preset*
decode_mode_preset_find(dsdneoUserDecodeMode mode) {
    for (size_t i = 0; i < sizeof k_decode_mode_presets / sizeof k_decode_mode_presets[0]; i++) {
        if (k_decode_mode_presets[i].mode == mode) {
            return &k_decode_mode_presets[i];
        }
    }
    return NULL;
}

void
dsd_decode_mode_leave_tetra(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return;
    }
    opts->frame_tetra = 0;
    /* A scan session that holds the extension keeps it for its next TETRA row, which starts it cold (issue #890). */
    if (!state->tetra_ext_scan_held) {
        (void)dsd_state_ext_set(state, DSD_STATE_EXT_PROTO_TETRA, NULL, NULL);
    }
    DSD_MEMSET(&state->tetra_sync, 0, sizeof(state->tetra_sync));
    dsd_tetra_publication_reset(&state->tetra_pub);
}

void
dsd_decode_mode_commit_tetra(dsd_opts* opts, dsd_state* state) {
    if (opts && state && opts->frame_tetra == 0) {
        dsd_decode_mode_leave_tetra(opts, state);
    }
}

int
dsd_stage_decode_mode_preset(dsdneoUserDecodeMode mode, dsdDecodePresetProfile profile, dsd_opts* opts,
                             dsd_state* state) {
    /* A mode no preset implements (DSDCFG_MODE_UNSET: a config's [mode] without a decode key) is refused before
       anything changes, the TETRA decoder flag included, so the session keeps the decoders it runs. */
    const decode_mode_preset* preset = decode_mode_preset_find(mode);
    if (!opts || !state || !preset) {
        return -1;
    }

    /* Every preset but TETRA's runs no TETRA decoder. What the TETRA decoder holds is the commit's to drop
       (dsd_decode_mode_commit_tetra()): settings staged and then put back bring the session back whole. */
    if (mode != DSDCFG_MODE_TETRA) {
        opts->frame_tetra = 0;
    }

    if (preset->apply_profiled) {
        preset->apply_profiled(profile, opts, state);
    } else if (preset->apply) {
        preset->apply(opts, state);
    }

    /* EDACS addressing (and its ESK) belongs to the EDACS session: every preset but EDACS/ProVoice's, which selects
       standard addressing, and Auto's, which keeps it (dsd_edacs_session()), leaves it. Left selected, EDACS, then DMR,
       then Auto would be an EDACS session again. A scan row's preset keeps the configured addressing
       (scan_scope_apply_row_decoder()). */
    if (mode != DSDCFG_MODE_EDACS_PV && mode != DSDCFG_MODE_AUTO) {
        state->ea_mode = -1;
        state->esk_mask = 0;
    }

    /* Analog monitor is a mode like any other, so leaving it is part of choosing a
       different one. With nothing clearing analog_only,
       dsd_infer_decode_mode_preset() answers ANALOG forever: the CLI becomes
       order-dependent, and every decode chip in the Qt radio panel renders
       unselected because the engine reports a mode none of them carry. The CLI used
       to clear it at its own `-f` case; it belongs to the presets, which is where
       every caller gets it. An unsupported mode was refused above, so it changes
       nothing at all.

       monitor_input_audio only follows analog_only out. Unlike analog_only --
       which nothing but this preset and `-fA` ever set -- it is also the `-8`
       flag and the menu's "Toggle Source Audio Monitor", and this helper runs on
       every runtime config apply with the mode the session is already in
       (snapshot_mode_config() always stamps has_mode). Clearing it
       unconditionally would switch a monitor the operator turned on by hand off
       again on the next unrelated settings change. analog_only is what marks the
       analog preset as the one that set it. */
    if (mode != DSDCFG_MODE_ANALOG && mode != DSDCFG_MODE_AM) {
        if (opts->analog_only) {
            opts->monitor_input_audio = 0;
        }
        opts->analog_only = 0;
        /* The analog kind belongs to the analog presets; a digital session never carries one it did not choose. */
        opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    }
    return 0;
}

int
dsd_apply_decode_mode_preset(dsdneoUserDecodeMode mode, dsdDecodePresetProfile profile, dsd_opts* opts,
                             dsd_state* state) {
    if (dsd_stage_decode_mode_preset(mode, profile, opts, state) != 0) {
        return -1;
    }
    dsd_decode_mode_commit_tetra(opts, state);
    return 0;
}

dsdneoUserDecodeMode
dsd_infer_decode_mode_preset_exact(const dsd_opts* opts) {
    enum {
        DSD_MODE_BIT_DSTAR = 1u << 0,
        DSD_MODE_BIT_X2TDMA = 1u << 1,
        DSD_MODE_BIT_P25P1 = 1u << 2,
        DSD_MODE_BIT_P25P2 = 1u << 3,
        DSD_MODE_BIT_NXDN48 = 1u << 4,
        DSD_MODE_BIT_NXDN96 = 1u << 5,
        DSD_MODE_BIT_DMR = 1u << 6,
        DSD_MODE_BIT_DPMR = 1u << 7,
        DSD_MODE_BIT_PROVOICE = 1u << 8,
        DSD_MODE_BIT_YSF = 1u << 9,
        DSD_MODE_BIT_M17 = 1u << 10,
        DSD_MODE_BIT_TETRA = 1u << 11,
    };

    if (!opts) {
        return DSDCFG_MODE_UNSET;
    }

    if (opts->analog_only && opts->monitor_input_audio) {
        return opts->analog_demod == DSD_ANALOG_DEMOD_AM ? DSDCFG_MODE_AM : DSDCFG_MODE_ANALOG;
    }

    unsigned mask = 0;
    mask |= ((unsigned)(opts->frame_dstar != 0) << 0);
    mask |= ((unsigned)(opts->frame_x2tdma != 0) << 1);
    mask |= ((unsigned)(opts->frame_p25p1 != 0) << 2);
    mask |= ((unsigned)(opts->frame_p25p2 != 0) << 3);
    mask |= ((unsigned)(opts->frame_nxdn48 != 0) << 4);
    mask |= ((unsigned)(opts->frame_nxdn96 != 0) << 5);
    mask |= ((unsigned)(opts->frame_dmr != 0) << 6);
    mask |= ((unsigned)(opts->frame_dpmr != 0) << 7);
    mask |= ((unsigned)(opts->frame_provoice != 0) << 8);
    mask |= ((unsigned)(opts->frame_ysf != 0) << 9);
    mask |= ((unsigned)(opts->frame_m17 != 0) << 10);
    mask |= ((unsigned)(opts->frame_tetra != 0) << 11);

    if (mask == DSD_MODE_BIT_DMR && opts->dmr_mono == 1) {
        return DSDCFG_MODE_DMR_MONO;
    }

    static const struct {
        unsigned mask;
        dsdneoUserDecodeMode mode;
    } map[] = {
        {DSD_MODE_BIT_DSTAR | DSD_MODE_BIT_X2TDMA | DSD_MODE_BIT_P25P1 | DSD_MODE_BIT_P25P2 | DSD_MODE_BIT_NXDN48
             | DSD_MODE_BIT_NXDN96 | DSD_MODE_BIT_DMR | DSD_MODE_BIT_DPMR | DSD_MODE_BIT_PROVOICE | DSD_MODE_BIT_YSF
             | DSD_MODE_BIT_M17,
         DSDCFG_MODE_AUTO},
        {DSD_MODE_BIT_P25P1 | DSD_MODE_BIT_P25P2 | DSD_MODE_BIT_DMR, DSDCFG_MODE_TDMA},
        {DSD_MODE_BIT_DMR, DSDCFG_MODE_DMR},
        {DSD_MODE_BIT_P25P1, DSDCFG_MODE_P25P1},
        {DSD_MODE_BIT_P25P2, DSDCFG_MODE_P25P2},
        {DSD_MODE_BIT_NXDN48, DSDCFG_MODE_NXDN48},
        {DSD_MODE_BIT_NXDN96, DSDCFG_MODE_NXDN96},
        {DSD_MODE_BIT_X2TDMA, DSDCFG_MODE_X2TDMA},
        {DSD_MODE_BIT_YSF, DSDCFG_MODE_YSF},
        {DSD_MODE_BIT_DSTAR, DSDCFG_MODE_DSTAR},
        {DSD_MODE_BIT_PROVOICE, DSDCFG_MODE_EDACS_PV},
        {DSD_MODE_BIT_DPMR, DSDCFG_MODE_DPMR},
        {DSD_MODE_BIT_M17, DSDCFG_MODE_M17},
        {DSD_MODE_BIT_TETRA, DSDCFG_MODE_TETRA},
    };

    for (int i = 0; i < (int)(sizeof(map) / sizeof(map[0])); i++) {
        if (mask == map[i].mask) {
            return map[i].mode;
        }
    }

    return DSDCFG_MODE_UNSET;
}

dsdneoUserDecodeMode
dsd_infer_decode_mode_preset(const dsd_opts* opts) {
    const dsdneoUserDecodeMode mode = dsd_infer_decode_mode_preset_exact(opts);
    return mode == DSDCFG_MODE_UNSET ? DSDCFG_MODE_AUTO : mode;
}

const char*
dsd_decode_mode_display_name(dsdneoUserDecodeMode mode) {
    static const struct {
        dsdneoUserDecodeMode mode;
        const char* name;
    } names[] = {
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

    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (names[i].mode == mode) {
            return names[i].name;
        }
    }
    return "Unknown";
}

int
dsd_decode_mode_input_is_iq(const dsd_opts* opts) {
    return dsd_opts_input_is_radio(opts);
}

int
dsd_decode_mode_input_spec_is_iq(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    const char* dev = opts->audio_in_dev;
    return (opts->audio_in_type == AUDIO_IN_RTL || dsd_opts_audio_in_dev_is_rtl_spec(dev)
            || dsd_opts_audio_in_dev_is_rtltcp_spec(dev) || dsd_opts_audio_in_dev_is_soapy_spec(dev)
            || dsd_opts_audio_in_dev_is_airspy_spec(dev) || dsd_opts_audio_in_dev_is_iqreplay_spec(dev)
            || dsd_opts_audio_in_dev_is_fixed_stream_spec(dev))
               ? 1
               : 0;
}

const char*
dsd_decode_mode_needs_iq_text(dsdneoUserDecodeMode mode) {
    switch (mode) {
        case DSDCFG_MODE_AM: return DSD_DECODE_MODE_AM_NEEDS_IQ_TEXT;
        case DSDCFG_MODE_TETRA: return DSD_DECODE_MODE_TETRA_NEEDS_IQ_TEXT;
        default: return NULL;
    }
}

int
dsd_decode_mode_runs_on_input(dsdneoUserDecodeMode mode, const dsd_opts* opts) {
    if (mode == DSDCFG_MODE_AM) {
        return dsd_decode_mode_input_is_iq(opts);
    }
    if (mode == DSDCFG_MODE_TETRA) {
        return (dsd_decode_mode_input_is_iq(opts)
                || (opts && (opts->audio_in_type == AUDIO_IN_SYMBOL_BIN || opts->audio_in_type == AUDIO_IN_SYMBOL_FLT)))
                   ? 1
                   : 0;
    }
    return 1;
}

int
dsd_decode_mode_runs_on_input_spec(dsdneoUserDecodeMode mode, const dsd_opts* opts) {
    if (mode == DSDCFG_MODE_AM) {
        return dsd_decode_mode_input_spec_is_iq(opts);
    }
    if (mode == DSDCFG_MODE_TETRA) {
        return (dsd_decode_mode_input_spec_is_iq(opts)
                || (opts && dsd_opts_audio_in_dev_is_symbol_capture(opts->audio_in_dev)))
                   ? 1
                   : 0;
    }
    return 1;
}

/* How long the toast stays: a start sets it before any frontend is up to show it. */
#define DSD_DECODE_MODE_KEEP_SAVED_AM_TOAST_S 30

int
dsd_decode_mode_keep_saved_am(dsd_state* state) {
    if (!state || !state->config_autosave_enabled) {
        return 0;
    }
    state->config_autosave_enabled = 0;
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "%s",
                 "Decoding Analog: AM needs an I/Q radio input. Autosave is off this session to keep decode = am");
    dsd_state_toast_publish(state, dsd_realtime_time() + DSD_DECODE_MODE_KEEP_SAVED_AM_TOAST_S);
    return 1;
}
