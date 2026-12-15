// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * The squelch setting's grammar, text and resolution (issue #518 follow-up): off, a level in dB or as a linear power,
 * auto with a margin and noise with a threshold; the dynamic settings resolving to off without a radio input or on a
 * digital channel, and NOISE to AUTO on an AM channel. On audio input (issue #628) NOISE runs on an FM monitor while
 * the PCM noise squelch is available, AUTO stays off, and the status publication is the PCM squelch's own.
 */

#include <assert.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <dsd-neo/runtime/rtl_stream_io_hooks.h>
#include <dsd-neo/runtime/squelch.h>
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
#include <xmmintrin.h>
#endif
#include "locale_test_support.h"

static void
parses_to(const char* text, int mode, double level, int margin_db) {
    dsd_squelch_setting s;
    char err[128] = {0};
    if (dsd_squelch_setting_parse(text, &s, err, sizeof err) != 0) {
        DSD_FPRINTF(stderr, "'%s' refused: %s\n", text, err);
        assert(0);
    }
    assert(s.mode == mode);
    if (dsd_squelch_mode_is_dynamic(mode)) {
        assert(s.margin_db == margin_db);
    } else if (level <= 0.0) {
        assert(dsd_squelch_is_off(s.level));
    } else {
        assert(fabs(s.level - level) <= 1e-12 * level);
    }
}

static void
refused(const char* text, const char* why) {
    dsd_squelch_setting s = dsd_squelch_setting_auto(7);
    char err[128] = {0};
    assert(dsd_squelch_setting_parse(text, &s, err, sizeof err) == -1);
    if (!strstr(err, why)) {
        DSD_FPRINTF(stderr, "'%s' refused as '%s', want '%s'\n", text, err, why);
        assert(0);
    }
    /* Untouched. */
    assert(s.mode == DSD_SQUELCH_MODE_AUTO && s.margin_db == 7);
}

static void
test_grammar(void) {
    parses_to("off", DSD_SQUELCH_MODE_LEVEL, 0.0, 0);
    parses_to(" OFF ", DSD_SQUELCH_MODE_LEVEL, 0.0, 0);
    parses_to("0", DSD_SQUELCH_MODE_LEVEL, 0.0, 0);
    parses_to("-60", DSD_SQUELCH_MODE_LEVEL, dsd_squelch_level_from_sql(-60.0), 0);
    parses_to(" -47.5 ", DSD_SQUELCH_MODE_LEVEL, dsd_squelch_level_from_sql(-47.5), 0);
    /* A positive value is a linear power, as the legacy sql contract has it. */
    parses_to("0.001", DSD_SQUELCH_MODE_LEVEL, 0.001, 0);
    parses_to("auto", DSD_SQUELCH_MODE_AUTO, 0.0, DSD_SQUELCH_MARGIN_DEFAULT_DB);
    parses_to("AUTO", DSD_SQUELCH_MODE_AUTO, 0.0, DSD_SQUELCH_MARGIN_DEFAULT_DB);
    parses_to("auto+6", DSD_SQUELCH_MODE_AUTO, 0.0, 6);
    parses_to("Auto + 6", DSD_SQUELCH_MODE_AUTO, 0.0, 6);
    parses_to("auto+3", DSD_SQUELCH_MODE_AUTO, 0.0, 3);
    parses_to("auto+30", DSD_SQUELCH_MODE_AUTO, 0.0, 30);

    refused("auto+2", "3 to 30");
    refused("auto+31", "3 to 30");
    refused("auto+", "auto+N");
    refused("auto6", "auto+N");
    refused("auto-6", "auto+N");
    refused("auto+6dB", "auto+N");
    refused("auto+6.5", "auto+N");
    parses_to("noise", DSD_SQUELCH_MODE_NOISE, 0.0, DSD_SQUELCH_MARGIN_DEFAULT_DB);
    parses_to(" Noise + 12 ", DSD_SQUELCH_MODE_NOISE, 0.0, 12);
    parses_to("NOISE+3", DSD_SQUELCH_MODE_NOISE, 0.0, 3);
    parses_to("noise+30", DSD_SQUELCH_MODE_NOISE, 0.0, 30);
    refused("noise+2", "noise threshold");
    refused("noise+31", "3 to 30");
    refused("noise+", "noise+N");
    refused("noise10", "noise+N");
    refused("noise-10", "noise+N");
    refused("noisy", "expected off");
    refused("noise3", "noise+N");
    refused("", "empty");
    refused("   ", "empty");
    refused("loud", "expected off");
    /* The text is never repeated back. */
    char err_text[128] = {0};
    dsd_squelch_setting untouched;
    assert(dsd_squelch_setting_parse("SECRET", &untouched, err_text, sizeof err_text) == -1);
    assert(err_text[0] != '\0' && !strstr(err_text, "SECRET"));
    assert(dsd_squelch_setting_parse("auto+SECRET", &untouched, err_text, sizeof err_text) == -1);
    assert(err_text[0] != '\0' && !strstr(err_text, "SECRET"));
    assert(dsd_squelch_setting_parse("noise+SECRET", &untouched, err_text, sizeof err_text) == -1);
    assert(err_text[0] != '\0' && !strstr(err_text, "SECRET"));
    refused("-", "expected off");
    refused("-60dB", "expected off");
    refused("1e999", "expected off");
    refused("nan", "expected off");
    refused("inf", "expected off");
    refused("-inf", "expected off");
    char err[16];
    dsd_squelch_setting s;
    assert(dsd_squelch_setting_parse(NULL, &s, err, sizeof err) == -1);
    assert(dsd_squelch_setting_parse("auto", NULL, err, sizeof err) == -1);
    assert(dsd_squelch_setting_parse("auto", &s, NULL, 0U) == 0 && s.mode == DSD_SQUELCH_MODE_AUTO);
}

static void
formats_as(const dsd_squelch_setting* s, const char* want) {
    char out[DSD_SQUELCH_TEXT_SIZE];
    assert(dsd_squelch_setting_format(s, out, sizeof out) == 0);
    if (strcmp(out, want) != 0) {
        DSD_FPRINTF(stderr, "formatted '%s', want '%s'\n", out, want);
        assert(0);
    }
    /* And it reads back as the same setting (a level within the one-place rounding). */
    dsd_squelch_setting back;
    assert(dsd_squelch_setting_parse(strcmp(want, "off") == 0 ? "off" : want, &back, NULL, 0U) == 0
           || strstr(want, " dB") != NULL);
}

static void
test_format(void) {
    dsd_squelch_setting s = dsd_squelch_setting_of_level(0.0);
    formats_as(&s, "off");
    s = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-60.0));
    formats_as(&s, "-60.0 dB");
    s = dsd_squelch_setting_of_level(0.001);
    formats_as(&s, "-30.0 dB");
    /* A level just below full scale (-0.04 dB) rounds to zero: no negative zero (issue #669). */
    s = dsd_squelch_setting_of_level(dsd_squelch_level_from_sql(-0.04));
    formats_as(&s, "0.0 dB");
    s = dsd_squelch_setting_auto(10);
    formats_as(&s, "auto +10 dB");
    s = dsd_squelch_setting_auto(99);
    formats_as(&s, "auto +30 dB");
    s = dsd_squelch_setting_noise(12);
    formats_as(&s, "noise +12 dB");
    s = dsd_squelch_setting_noise(0);
    formats_as(&s, "noise +3 dB");
    char out[DSD_SQUELCH_TEXT_SIZE];
    assert(dsd_squelch_setting_format(NULL, out, sizeof out) == -1 && out[0] == '\0');
    assert(dsd_squelch_setting_format(&s, NULL, 4U) == -1);
    /* Round trips through the grammar. */
    dsd_squelch_setting back;
    assert(dsd_squelch_setting_parse("auto +6 dB", &back, NULL, 0U) == -1);
    s = dsd_squelch_setting_auto(6);
    assert(dsd_squelch_setting_format(&s, out, sizeof out) == 0);
    char trimmed[DSD_SQUELCH_TEXT_SIZE];
    DSD_SNPRINTF(trimmed, sizeof trimmed, "auto+%d", s.margin_db);
    assert(dsd_squelch_setting_parse(trimmed, &back, NULL, 0U) == 0 && dsd_squelch_setting_equal(&s, &back));
    s = dsd_squelch_setting_noise(14);
    DSD_SNPRINTF(trimmed, sizeof trimmed, "noise+%d", s.margin_db);
    assert(dsd_squelch_setting_parse(trimmed, &back, NULL, 0U) == 0 && dsd_squelch_setting_equal(&s, &back));
}

static void
test_predicates_and_equality(void) {
    dsd_squelch_setting off = dsd_squelch_setting_of_level(0.0);
    dsd_squelch_setting neg = dsd_squelch_setting_of_level(-1.0);
    dsd_squelch_setting lvl = dsd_squelch_setting_of_level(1e-6);
    dsd_squelch_setting lvl2 = dsd_squelch_setting_of_level(1e-6 * (1.0 + 1e-12));
    dsd_squelch_setting lvl3 = dsd_squelch_setting_of_level(2e-6);
    dsd_squelch_setting a10 = dsd_squelch_setting_auto(10);
    dsd_squelch_setting a6 = dsd_squelch_setting_auto(6);
    assert(dsd_squelch_setting_is_off(&off) && dsd_squelch_setting_is_off(&neg) && dsd_squelch_setting_is_off(NULL));
    assert(!dsd_squelch_setting_is_off(&lvl) && !dsd_squelch_setting_is_off(&a10));
    assert(dsd_squelch_setting_is_dynamic(&a10) && !dsd_squelch_setting_is_dynamic(&lvl));
    assert(!dsd_squelch_setting_is_dynamic(NULL));
    assert(dsd_squelch_setting_equal(&off, &neg));
    assert(dsd_squelch_setting_equal(&lvl, &lvl2) && !dsd_squelch_setting_equal(&lvl, &lvl3));
    assert(!dsd_squelch_setting_equal(&off, &lvl));
    assert(!dsd_squelch_setting_equal(&a10, &a6) && !dsd_squelch_setting_equal(&a10, &lvl));
    assert(!dsd_squelch_setting_equal(&a10, NULL));
    assert(dsd_squelch_setting_auto(1).margin_db == DSD_SQUELCH_MARGIN_MIN_DB);

    /* NOISE is dynamic, never off, and differs from AUTO at the same N. */
    const dsd_squelch_setting n10 = dsd_squelch_setting_noise(10);
    const dsd_squelch_setting n10b = dsd_squelch_setting_dynamic(DSD_SQUELCH_MODE_NOISE, 10);
    assert(dsd_squelch_setting_is_dynamic(&n10) && !dsd_squelch_setting_is_off(&n10));
    assert(dsd_squelch_setting_equal(&n10, &n10b) && !dsd_squelch_setting_equal(&n10, &a10));
    assert(dsd_squelch_setting_noise(99).margin_db == DSD_SQUELCH_MARGIN_MAX_DB);
    assert(dsd_squelch_setting_dynamic(DSD_SQUELCH_MODE_AUTO, 6).mode == DSD_SQUELCH_MODE_AUTO);
    assert(dsd_squelch_setting_dynamic(DSD_SQUELCH_MODE_LEVEL, 6).mode == DSD_SQUELCH_MODE_AUTO);
    assert(dsd_squelch_mode_is_dynamic(DSD_SQUELCH_MODE_NOISE) && !dsd_squelch_mode_is_dynamic(DSD_SQUELCH_MODE_LEVEL));
    assert(dsd_squelch_mode_or_level(DSD_SQUELCH_MODE_NOISE) == DSD_SQUELCH_MODE_NOISE);
    assert(dsd_squelch_mode_or_level(7) == DSD_SQUELCH_MODE_LEVEL);
}

static void
test_resolve(void) {
    const dsd_squelch_setting a10 = dsd_squelch_setting_auto(10);
    const dsd_squelch_setting lvl = dsd_squelch_setting_of_level(1e-6);
    dsd_squelch_setting out;
    assert(dsd_squelch_setting_resolve(&a10, 1, 0, 0, &out) == DSD_SQUELCH_RESOLVED_AS_SET);
    assert(dsd_squelch_setting_equal(&out, &a10));
    assert(dsd_squelch_setting_resolve(&a10, 1, 0, 1, &out) == DSD_SQUELCH_RESOLVED_AS_SET);
    assert(dsd_squelch_setting_equal(&out, &a10));
    assert(dsd_squelch_setting_resolve(&a10, 0, 0, 0, &out) == DSD_SQUELCH_RESOLVED_NO_RADIO);
    assert(dsd_squelch_setting_is_off(&out) && !dsd_squelch_setting_is_dynamic(&out));
    assert(dsd_squelch_setting_resolve(&a10, 1, 1, 0, &out) == DSD_SQUELCH_RESOLVED_DIGITAL);
    assert(dsd_squelch_setting_is_off(&out));
    /* A level runs as written anywhere, digital and audio input included. */
    assert(dsd_squelch_setting_resolve(&lvl, 0, 1, 1, &out) == DSD_SQUELCH_RESOLVED_AS_SET);
    assert(dsd_squelch_setting_equal(&out, &lvl));
    assert(dsd_squelch_setting_resolve(NULL, 1, 0, 0, &out) == DSD_SQUELCH_RESOLVED_AS_SET);
    assert(dsd_squelch_setting_is_off(&out));
    assert(dsd_squelch_setting_resolve(&a10, 0, 0, 0, NULL) == DSD_SQUELCH_RESOLVED_NO_RADIO);

    /* NOISE runs on FM, as AUTO with the same N on AM, and off where AUTO is. */
    const dsd_squelch_setting n12 = dsd_squelch_setting_noise(12);
    const dsd_squelch_setting a12 = dsd_squelch_setting_auto(12);
    assert(dsd_squelch_setting_resolve(&n12, 1, 0, 0, &out) == DSD_SQUELCH_RESOLVED_AS_SET);
    assert(dsd_squelch_setting_equal(&out, &n12));
    assert(dsd_squelch_setting_resolve(&n12, 1, 0, 1, &out) == DSD_SQUELCH_RESOLVED_AM_AUTO);
    assert(dsd_squelch_setting_equal(&out, &a12));
    assert(dsd_squelch_setting_resolve(&n12, 0, 0, 1, &out) == DSD_SQUELCH_RESOLVED_NO_RADIO);
    assert(dsd_squelch_setting_is_off(&out));
    assert(dsd_squelch_setting_resolve(&n12, 1, 1, 0, &out) == DSD_SQUELCH_RESOLVED_DIGITAL);
    assert(dsd_squelch_setting_is_off(&out));

    /* The input kinds: 1 is a radio input and 0 neither (as before); audio input runs NOISE on an FM monitor, keeps
       it off on AM audio (no discriminator to measure, and no auto to stand in) and on digital, and AUTO off. */
    _Static_assert(DSD_SQUELCH_INPUT_RADIO == 1 && DSD_SQUELCH_INPUT_OTHER == 0, "the input kinds keep 1 and 0");
    assert(dsd_squelch_setting_resolve(&n12, DSD_SQUELCH_INPUT_AUDIO, 0, 0, &out) == DSD_SQUELCH_RESOLVED_AS_SET);
    assert(dsd_squelch_setting_equal(&out, &n12));
    assert(dsd_squelch_setting_resolve(&n12, DSD_SQUELCH_INPUT_AUDIO, 0, 1, &out) == DSD_SQUELCH_RESOLVED_AUDIO_AM);
    assert(dsd_squelch_setting_is_off(&out));
    assert(dsd_squelch_setting_resolve(&n12, DSD_SQUELCH_INPUT_AUDIO, 1, 0, &out) == DSD_SQUELCH_RESOLVED_DIGITAL);
    assert(dsd_squelch_setting_is_off(&out));
    assert(dsd_squelch_setting_resolve(&a10, DSD_SQUELCH_INPUT_AUDIO, 0, 0, &out) == DSD_SQUELCH_RESOLVED_NO_RADIO);
    assert(dsd_squelch_setting_is_off(&out));
    assert(dsd_squelch_setting_resolve(&n12, DSD_SQUELCH_INPUT_OTHER, 0, 0, &out) == DSD_SQUELCH_RESOLVED_NO_RADIO);
    assert(dsd_squelch_setting_resolve(&lvl, DSD_SQUELCH_INPUT_AUDIO, 0, 0, &out) == DSD_SQUELCH_RESOLVED_AS_SET);
}

/* The gate helpers the decoder's squelch comparisons go through. */
static void
test_gate_helpers(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    opts.rtl_squelch_level = 1e-6;
    opts.rtl_pwr = 2e-6;
    assert(!dsd_squelch_dynamic_in_force(&opts, NULL));
    assert(fabs(dsd_squelch_level_in_force(&opts) - 1e-6) <= 1e-18);
    assert(dsd_squelch_level_open(&opts));
    /* Under LEVEL the flags mean nothing. */
    assert(dsd_squelch_gate_open(&opts, NULL, 0U) && dsd_squelch_gate_open(&opts, NULL, DSD_SQUELCH_FLAG_CLOSED));
    opts.rtl_pwr = 5e-7;
    assert(!dsd_squelch_level_open(&opts) && !dsd_squelch_gate_open(&opts, NULL, 0U));

    /* AUTO on radio input: the flags decide, and the level is off whatever it holds. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    assert(dsd_squelch_dynamic_in_force(&opts, NULL));
    assert(dsd_squelch_level_in_force(&opts) <= 0.0 && dsd_squelch_level_open(&opts));
    assert(dsd_squelch_gate_open(&opts, NULL, 0U) && !dsd_squelch_gate_open(&opts, NULL, DSD_SQUELCH_FLAG_CLOSED));
    assert(!dsd_squelch_gate_open(&opts, NULL, (uint8_t)(DSD_SQUELCH_FLAG_CLOSED | 0x80U)));

    /* NOISE gates the same way. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    assert(dsd_squelch_dynamic_in_force(&opts, NULL));
    assert(dsd_squelch_level_in_force(&opts) <= 0.0 && dsd_squelch_level_open(&opts));
    assert(dsd_squelch_gate_open(&opts, NULL, 0U) && !dsd_squelch_gate_open(&opts, NULL, DSD_SQUELCH_FLAG_CLOSED));

    /* A dynamic setting on any other input resolves to off: no flags, no level. */
    opts.audio_in_type = AUDIO_IN_WAV;
    assert(!dsd_squelch_dynamic_in_force(&opts, NULL));
    assert(dsd_squelch_level_in_force(&opts) <= 0.0 && dsd_squelch_level_open(&opts));
    assert(dsd_squelch_gate_open(&opts, NULL, DSD_SQUELCH_FLAG_CLOSED));
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    assert(!dsd_squelch_dynamic_in_force(&opts, NULL) && dsd_squelch_gate_open(&opts, NULL, DSD_SQUELCH_FLAG_CLOSED));

    assert(!dsd_squelch_dynamic_in_force(NULL, NULL) && dsd_squelch_level_in_force(NULL) <= 0.0);
    assert(!dsd_squelch_level_open(NULL) && !dsd_squelch_gate_open(NULL, NULL, 0U));
}

/* Issue #625: where a dynamic setting has an analog channel off the analog family, and whether a stream runs its gate
   for a reader of its own (EDACS analog voice, the M17 encoder). */
static int g_stream_status_rc = 0;
static int g_stream_status_active = 1;
static int g_stream_status_plan = 1;

static int
fake_stream_status(const void* rtl_ctx, dsd_rtl_squelch_status* out) {
    (void)rtl_ctx;
    DSD_MEMSET(out, 0, sizeof(*out));
    out->active = g_stream_status_active;
    out->plan_valid = g_stream_status_plan;
    return g_stream_status_rc;
}

static void
test_paths_off_the_analog_family(void) {
    static dsd_opts opts;
    static dsd_state state;
    static int token;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.frame_dmr = 1;
    assert(dsd_squelch_channel_digital(&opts, &state) && !dsd_squelch_edacs_analog_voice(&opts, &state));
    opts.m17encoder = 1;
    assert(!dsd_squelch_channel_digital(&opts, &state));
    opts.m17encoder = 0;
    opts.frame_provoice = 1;
    assert(dsd_squelch_channel_digital(&opts, &state) && !dsd_squelch_edacs_analog_voice(&opts, &state));
    opts.trunk_enable = 1;
    assert(!dsd_squelch_channel_digital(&opts, &state) && dsd_squelch_edacs_analog_voice(&opts, &state));
    assert(dsd_squelch_dynamic_input_kind(&opts, &state) == DSD_SQUELCH_INPUT_RADIO);
    opts.audio_in_type = AUDIO_IN_UDP;
    assert(dsd_squelch_dynamic_input_kind(&opts, &state) == DSD_SQUELCH_INPUT_OTHER);
    /* Auto trunking with no EDACS addressing selected: ProVoice is one decoder of many, and no EDACS session. With
       EDACS addressing selected (-fh -fa) it is one; ProVoice alone (-fp) is one without it. */
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.frame_p25p1 = opts.frame_nxdn48 = opts.frame_m17 = 1;
    state.ea_mode = -1;
    assert(dsd_squelch_channel_digital(&opts, &state) && !dsd_squelch_edacs_analog_voice(&opts, &state));
    assert(!dsd_squelch_edacs_analog_voice(&opts, NULL));
    state.ea_mode = 0;
    assert(!dsd_squelch_channel_digital(&opts, &state) && dsd_squelch_edacs_analog_voice(&opts, &state));
    opts.frame_p25p1 = opts.frame_nxdn48 = opts.frame_m17 = opts.frame_dmr = 0;
    state.ea_mode = -1;
    assert(!dsd_squelch_channel_digital(&opts, &state) && dsd_squelch_edacs_analog_voice(&opts, &state));
    opts.frame_dmr = 1;
    state.ea_mode = 0;
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.frame_provoice = 0;
    opts.m17encoder = 1;
    assert(dsd_squelch_dynamic_input_kind(&opts, &state) == DSD_SQUELCH_INPUT_OTHER);
    opts.m17encoder = 0;
    opts.analog_only = 1;
    assert(dsd_squelch_dynamic_input_kind(&opts, &state) == DSD_SQUELCH_INPUT_AUDIO
           && !dsd_squelch_channel_digital(&opts, &state));
    assert(dsd_squelch_channel_digital(NULL, NULL) && !dsd_squelch_edacs_analog_voice(NULL, NULL));

    /* The stream's gate runs for a reader of its own: a dynamic setting on a radio input, status active with a plan. */
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    state.rtl_ctx = (struct RtlSdrContext*)&token;
    dsd_rtl_stream_io_hooks_set(&(dsd_rtl_stream_io_hooks){.squelch_status = fake_stream_status});
    assert(dsd_squelch_stream_gate_running(&opts, &state));
    g_stream_status_plan = 0;
    assert(!dsd_squelch_stream_gate_running(&opts, &state));
    g_stream_status_plan = 1;
    g_stream_status_active = 0;
    assert(!dsd_squelch_stream_gate_running(&opts, &state));
    g_stream_status_active = 1;
    g_stream_status_rc = -1;
    assert(!dsd_squelch_stream_gate_running(&opts, &state));
    g_stream_status_rc = 0;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    assert(!dsd_squelch_stream_gate_running(&opts, &state));
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.audio_in_type = AUDIO_IN_UDP;
    assert(!dsd_squelch_stream_gate_running(&opts, &state));
    assert(!dsd_squelch_stream_gate_running(NULL, &state) && !dsd_squelch_stream_gate_running(&opts, NULL));
    dsd_rtl_stream_io_hooks_set(NULL);
}

/* NOISE on audio input (issue #628): it gates per sample on the FM monitor while the PCM noise squelch is available
   (learning, or holding a reference), and runs the level path -- level off, with its silence floor -- when the source
   has no band above voice or no room for one, its flags (open from then on) still carrying the monitor's gate. AUTO,
   the AM monitor and digital decoding never run it. */
static void
test_pcm_noise_helpers(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.audio_in_type = AUDIO_IN_WAV;
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.rtl_squelch_margin_db = 10;
    opts.rtl_pwr = 1e-9;

    assert(dsd_squelch_input_kind(&opts) == DSD_SQUELCH_INPUT_AUDIO);
    assert(dsd_squelch_pcm_noise_in_force(&opts));
    /* Not running yet, or not published: not gating, though its flags (shut until it runs) carry the gate. */
    assert(!dsd_squelch_dynamic_in_force(&opts, &state) && !dsd_squelch_dynamic_in_force(&opts, NULL));
    assert(dsd_squelch_flags_in_force(&opts, &state));
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_LEARNING;
    assert(dsd_squelch_dynamic_in_force(&opts, &state));
    assert(!dsd_squelch_gate_open(&opts, &state, DSD_SQUELCH_FLAG_CLOSED) && dsd_squelch_gate_open(&opts, &state, 0U));
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_PROVISIONAL;
    assert(dsd_squelch_dynamic_in_force(&opts, &state));
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_KNOWN;
    assert(dsd_squelch_dynamic_in_force(&opts, &state));
    assert(dsd_squelch_flags_in_force(&opts, &state));
    /* No band or no room: not gating (the level, off under NOISE, is what the scan's carrier test reads), but the
       flags still carry the gate, which reads open from the decision on: a sample the squelch shut before it stays
       shut. */
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_NO_BAND;
    assert(!dsd_squelch_dynamic_in_force(&opts, &state) && dsd_squelch_flags_in_force(&opts, &state));
    assert(dsd_squelch_level_in_force(&opts) <= 0.0 && dsd_squelch_level_open(&opts));
    assert(!dsd_squelch_gate_open(&opts, &state, DSD_SQUELCH_FLAG_CLOSED) && dsd_squelch_gate_open(&opts, &state, 0U));
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_NO_ROOM;
    assert(!dsd_squelch_dynamic_in_force(&opts, &state) && dsd_squelch_flags_in_force(&opts, &state));
    /* LEVEL on the same input: no flags, the level decides. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    assert(!dsd_squelch_flags_in_force(&opts, &state));
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;

    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_KNOWN;
    /* Every audio input kind; not a symbol file. */
    static const int audio[] = {AUDIO_IN_PULSE, AUDIO_IN_STDIN, AUDIO_IN_UDP, AUDIO_IN_TCP};
    for (size_t i = 0; i < sizeof audio / sizeof audio[0]; i++) {
        opts.audio_in_type = audio[i];
        assert(dsd_squelch_input_kind(&opts) == DSD_SQUELCH_INPUT_AUDIO && dsd_squelch_pcm_noise_in_force(&opts));
    }
    opts.audio_in_type = AUDIO_IN_SYMBOL_BIN;
    assert(dsd_squelch_input_kind(&opts) == DSD_SQUELCH_INPUT_OTHER && !dsd_squelch_pcm_noise_in_force(&opts));
    opts.audio_in_type = AUDIO_IN_RTL;
    assert(dsd_squelch_input_kind(&opts) == DSD_SQUELCH_INPUT_RADIO && !dsd_squelch_pcm_noise_in_force(&opts));
    assert(dsd_squelch_input_kind(NULL) == DSD_SQUELCH_INPUT_OTHER && !dsd_squelch_pcm_noise_in_force(NULL));
    opts.audio_in_type = AUDIO_IN_TCP;

    /* AUTO, the AM monitor and digital decoding: never. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    assert(!dsd_squelch_pcm_noise_in_force(&opts) && !dsd_squelch_dynamic_in_force(&opts, &state));
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    assert(!dsd_squelch_pcm_noise_in_force(&opts) && !dsd_squelch_dynamic_in_force(&opts, &state));
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.analog_only = 0;
    assert(!dsd_squelch_pcm_noise_in_force(&opts) && !dsd_squelch_dynamic_in_force(&opts, &state));
}

/* The status publication: the RTL stream's on radio input (none here: not running), the PCM noise squelch's own on
   audio input while it is in force (it writes the fields on the decoder thread; nothing here touches them), and
   cleared everywhere else, so nothing a previous input or setting left reads on. */
static void
test_publish_status_sources(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    state.squelch_auto_active = 1U;
    state.squelch_auto_gate_open = 1U;
    state.squelch_noise_active = 1U;
    state.squelch_noise_measured = 1U;
    state.squelch_noise_quieting_cdb = 2300;
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_KNOWN;
    dsd_squelch_publish_status(&opts, &state);
    assert(state.squelch_noise_active == 1U && state.squelch_noise_quieting_cdb == 2300);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_KNOWN && state.squelch_auto_gate_open == 1U);

    /* A level setting on the same input: cleared. */
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    dsd_squelch_publish_status(&opts, &state);
    assert(state.squelch_noise_active == 0U && state.squelch_auto_active == 0U
           && state.squelch_noise_quieting_cdb == 0);
    assert(state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_NONE && state.squelch_auto_gate_open == 0U);

    /* Radio input with no stream running: the stream's (not running), and no PCM state left over. */
    state.squelch_noise_state = DSD_SQUELCH_NOISE_STATE_KNOWN;
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    dsd_squelch_publish_status(&opts, &state);
    assert(state.squelch_noise_active == 0U && state.squelch_noise_state == DSD_SQUELCH_NOISE_STATE_NONE);
    dsd_squelch_publish_status(NULL, &state);
    dsd_squelch_publish_status(&opts, NULL);
}

/* The setting in dsd_opts, and an input spec's field under --squelch. */
static void
test_opts_store_and_spec_field(void) {
    static dsd_opts opts;
    DSD_MEMSET(&opts, 0, sizeof opts);
    opts.rtl_squelch_level = 1e-6;
    const dsd_squelch_setting auto6 = dsd_squelch_setting_auto(6);
    dsd_squelch_setting_store(&opts, &auto6);
    assert(opts.rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO && opts.rtl_squelch_margin_db == 6);
    /* The level stays, for a switch back. */
    assert(fabs(opts.rtl_squelch_level - 1e-6) <= 1e-18);
    dsd_squelch_setting back = dsd_squelch_setting_of_opts(&opts);
    assert(dsd_squelch_setting_equal(&back, &auto6));
    const dsd_squelch_setting level = dsd_squelch_setting_of_level(2e-6);
    dsd_squelch_setting_store(&opts, &level);
    back = dsd_squelch_setting_of_opts(&opts);
    assert(opts.rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL && dsd_squelch_setting_equal(&back, &level));
    assert(opts.rtl_squelch_margin_db == 6);
    dsd_squelch_setting_store(&opts, NULL);
    dsd_squelch_setting_store(NULL, &level);
    back = dsd_squelch_setting_of_opts(NULL);
    assert(dsd_squelch_setting_is_off(&back));

    const dsd_squelch_setting noise14 = dsd_squelch_setting_noise(14);
    dsd_squelch_setting_store(&opts, &noise14);
    assert(opts.rtl_squelch_mode == DSD_SQUELCH_MODE_NOISE && opts.rtl_squelch_margin_db == 14);
    back = dsd_squelch_setting_of_opts(&opts);
    assert(dsd_squelch_setting_equal(&back, &noise14));
    assert(dsd_squelch_spec_field_apply(&opts, "noise+9") == 0 && opts.rtl_squelch_mode == DSD_SQUELCH_MODE_NOISE
           && opts.rtl_squelch_margin_db == 9);

    assert(dsd_squelch_spec_field_apply(&opts, "auto+8") == 0 && opts.rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO);
    assert(dsd_squelch_spec_field_apply(&opts, "loud") == -1 && opts.rtl_squelch_margin_db == 8);
    assert(dsd_squelch_spec_field_apply(&opts, NULL) == -1 && dsd_squelch_spec_field_apply(NULL, "off") == -1);
    opts.rtl_squelch_cli_set = 1;
    assert(dsd_squelch_spec_field_apply(&opts, "-60") == 1 && opts.rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO);
}

/* Issue #899 B15: the whole-dB form a level saves as. An active level is never 0 (off): -0.25 dB and a linear 1 (0 dB)
   are -1 dB, a level under -120 dB is -120, and a fractional one is the nearest whole dB. Off is 0. Only Off and a
   whole dB from -120 to -1 have that form exactly. */
static void
test_level_whole_db(void) {
    static const struct {
        double level;
        int db;
        int exact;
    } cases[] = {
        {0.0, 0, 1},       {-1.0, 0, 1},                      /* at or below 0 is off */
        {1.0, -1, 0},                                         /* linear 1 is 0 dB: active, so -1 */
        {301.0, -1, 0},    {INFINITY, -1, 0}, {-0.25, -1, 0}, /* from here on dB figures, but the last */
        {-4.49, -4, 0},    {-65.5, -66, 0},   {-60.0, -60, 1},  {-1.0, -1, 1},
        {-120.0, -120, 1}, {-160.0, -120, 0}, {1e-16, -120, 0}, /* linear: -160 dB */
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        double level = cases[i].level;
        if (i >= 5U && i + 1U < sizeof cases / sizeof cases[0]) {
            level = dsd_squelch_level_from_sql(cases[i].level);
        }
        int db = 12345;
        if (dsd_squelch_level_whole_db(level, &db) != 0 || db != cases[i].db) {
            DSD_FPRINTF(stderr, "whole dB case %zu: got %d, want %d\n", i, db, cases[i].db);
            assert(0);
        }
        int exact_db = 12345;
        if (dsd_squelch_level_is_whole_db(level, &exact_db) != cases[i].exact
            || (cases[i].exact && exact_db != cases[i].db)) {
            DSD_FPRINTF(stderr, "exact whole dB case %zu: got %d (%d)\n", i, dsd_squelch_level_is_whole_db(level, NULL),
                        exact_db);
            assert(0);
        }
    }
    /* Exact means within 1e-9 dB of the level a whole dB makes: a hair off -60 is still -60, 1e-6 dB off is not. */
    assert(dsd_squelch_level_is_whole_db(dsd_squelch_level_from_sql(-60.0) * (1.0 + 1e-13), NULL) == 1);
    assert(dsd_squelch_level_is_whole_db(dsd_squelch_level_from_sql(-60.000001), NULL) == 0);
    int db = 0;
    assert(dsd_squelch_level_whole_db(dsd_squelch_level_from_sql(-60.0), NULL) == -1);
    assert(dsd_squelch_level_whole_db(NAN, &db) == 0 && db == 0); /* not a number reads as off, as everywhere */
}

/* A frontend's level must be a finite number; an AUTO setting's level is not in force. */
static void
test_level_finite(void) {
    dsd_squelch_setting s = dsd_squelch_setting_of_level(1e-6);
    assert(dsd_squelch_setting_level_finite(&s));
    s.level = NAN;
    assert(!dsd_squelch_setting_level_finite(&s));
    s.level = INFINITY;
    assert(!dsd_squelch_setting_level_finite(&s));
    s.mode = DSD_SQUELCH_MODE_AUTO;
    assert(dsd_squelch_setting_level_finite(&s));
    s.mode = DSD_SQUELCH_MODE_NOISE;
    assert(dsd_squelch_setting_level_finite(&s));
    assert(!dsd_squelch_setting_level_finite(NULL));
}

/* The AM monitor on its own has no FM channel for a NOISE setting (a radio input runs it as AUTO, audio input refuses
   it); a scan running AM rows runs it as AUTO there. A paused trunk scan runs no row: its manual AM session is on its
   own (issue #671). */
static void
test_noise_has_no_fm(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.analog_only = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    assert(dsd_squelch_noise_has_no_fm(&opts, &state) == 1);
    assert(dsd_squelch_noise_has_no_fm(&opts, NULL) == 1);
    opts.scanner_mode = 1;
    assert(dsd_squelch_noise_has_no_fm(&opts, &state) == 0);
    opts.scanner_mode = 0;
    opts.trunk_scan_enabled = 1;
    assert(dsd_squelch_noise_has_no_fm(&opts, &state) == 0);
    assert(dsd_squelch_noise_has_no_fm(&opts, NULL) == 0);
    state.trunk_scan_paused = 1U;
    assert(dsd_squelch_noise_has_no_fm(&opts, &state) == 1);
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    assert(dsd_squelch_noise_has_no_fm(&opts, &state) == 0);
    assert(dsd_squelch_noise_has_no_fm(NULL, &state) == 0);
}

/* Issue #667 D2: analog calls on a radio input need a squelch that closes on the receiver's noise: a level above the
   startup default (-110 dB, the default itself and off pausing them), a dynamic squelch, or on the FM monitor a tone
   allow list with tones in it (a block list or an empty one passes noise, and AM has no tone to list). Audio input is
   never paused, whatever its squelch. */
static void
test_analog_calls_allowed(void) {
    static dsd_opts opts;
    static dsd_state state;
    DSD_MEMSET(&opts, 0, sizeof opts);
    DSD_MEMSET(&state, 0, sizeof state);
    opts.analog_only = 1;
    opts.monitor_input_audio = 1;
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    opts.rtl_squelch_level = dsd_squelch_level_from_sql((double)DSD_SQUELCH_STARTUP_DB);
    assert(!dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.rtl_squelch_level = 0.0;
    assert(!dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-120.0);
    assert(!dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-109.0);
    assert(dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.rtl_squelch_level = 0.0;
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    assert(dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    assert(dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;

    opts.analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    assert(!dsd_squelch_analog_calls_allowed(&opts, &state)); /* an empty list */
    assert(dsd_tone_set_parse("100.0/D023N", &opts.analog_tone_set, NULL, 0) == 0);
    assert(dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.analog_tone_filter = DSD_TONE_FILTER_BLOCK;
    assert(!dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    opts.analog_demod = DSD_ANALOG_DEMOD_AM;
    assert(!dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.analog_demod = DSD_ANALOG_DEMOD_FM;
    opts.monitor_input_audio = 0; /* no detection runs the list */
    assert(!dsd_squelch_analog_calls_allowed(&opts, &state));
    opts.monitor_input_audio = 1;
    opts.analog_tone_filter = DSD_TONE_FILTER_OFF;

    static const int audio_inputs[] = {AUDIO_IN_STDIN, AUDIO_IN_WAV, AUDIO_IN_UDP, AUDIO_IN_TCP, AUDIO_IN_PULSE};
    for (size_t i = 0; i < sizeof audio_inputs / sizeof audio_inputs[0]; i++) {
        opts.audio_in_type = audio_inputs[i];
        assert(dsd_squelch_analog_calls_allowed(&opts, &state));
    }
    assert(!dsd_squelch_analog_calls_allowed(NULL, &state));
}

/* Issue #1042: a setting is trimmed of ASCII white space only, whatever the locale: a no-break space (0xA0, which some
   C libraries' ISO 8859-1 locales count as space) is no part of the grammar in a single-byte locale either. */
static void
test_trim_is_ascii_in_any_locale(void) {
    refused("\xA0noise+6", "");
    refused("noise\xA0+6", "");
    refused("-40\xA0", "");
    if (dsd_test_use_latin1_locale()) {
        refused("\xA0noise+6", "");
        refused("noise\xA0+6", "");
        refused("-40\xA0", "");
        (void)setlocale(LC_CTYPE, "C");
    }
}

/* Issue #1037: a subnormal level is refused by its bits, with denormals-are-zero off and on: it read as -1 dB, and as
   0 (off) under DAZ. */
static void
test_subnormal_level_refused(void) {
    static const char* const texts[] = {"-0x1.0p-1023", "0x1p-1074"};
    for (int daz = 0; daz < 2; daz++) {
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        const unsigned int saved_csr = _mm_getcsr();
        if (daz) {
            _mm_setcsr(saved_csr | DSD_RUNTIME_FP_MODE_FTZ_DAZ_BITS);
        }
#else
        if (daz) {
            break;
        }
#endif
        int refused = 1;
        for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++) {
            dsd_squelch_setting s;
            DSD_MEMSET(&s, 0, sizeof s);
            char err[128] = {0};
            refused &= dsd_squelch_setting_parse(texts[i], &s, err, sizeof err) == -1;
        }
#if DSD_RUNTIME_FP_MODE_HAVE_MXCSR
        _mm_setcsr(saved_csr);
#endif
        if (!refused) {
            DSD_FPRINTF(stderr, "a subnormal squelch level was taken (DAZ %d)\n", daz);
        }
        assert(refused);
    }
}

/* Issue #1037: a level reads the "C" locale's '.', whatever LC_NUMERIC a host set ("-65.5" was refused). */
static void
test_level_in_a_comma_locale(void) {
    if (dsd_test_use_comma_numeric_locale() == 0) {
        printf("RUNTIME_SQUELCH: no comma-decimal locale installed; the comma-locale check is skipped\n");
        return;
    }
    dsd_squelch_setting s;
    DSD_MEMSET(&s, 0, sizeof s);
    char err[128] = {0};
    const int rc = dsd_squelch_setting_parse("-65.5", &s, err, sizeof err);
    /* Gate r11: and the setting is written back with the same '.'. */
    char text[64] = {0};
    const int frc = rc == 0 ? dsd_squelch_setting_format(&s, text, sizeof text) : -1;
    (void)setlocale(LC_NUMERIC, "C");
    if (rc != 0 || frc != 0 || strcmp(text, "-65.5 dB") != 0) {
        DSD_FPRINTF(stderr, "'-65.5' under a comma locale: %s, written '%s'\n", err, text);
    }
    assert(rc == 0 && s.mode == DSD_SQUELCH_MODE_LEVEL);
    assert(frc == 0 && strcmp(text, "-65.5 dB") == 0);
}

int
main(void) {
    test_trim_is_ascii_in_any_locale();
    test_level_in_a_comma_locale();
    test_subnormal_level_refused();
    test_grammar();
    test_noise_has_no_fm();
    test_level_finite();
    test_level_whole_db();
    test_opts_store_and_spec_field();
    test_gate_helpers();
    test_paths_off_the_analog_family();
    test_pcm_noise_helpers();
    test_publish_status_sources();
    test_format();
    test_predicates_and_equality();
    test_resolve();
    test_analog_calls_allowed();
    printf("RUNTIME_SQUELCH: OK\n");
    return 0;
}
