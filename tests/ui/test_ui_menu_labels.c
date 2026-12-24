// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Deterministic contracts for terminal UI menu label helpers.
 *
 * Every label follows one grammar: `Noun [State]` for toggles (On/Off),
 * `Noun... [current]` for rows that open a prompt, `Prefix: value` for
 * read-only status rows.
 */

#include <dsd-neo/app_control/frontend.h>
#include <dsd-neo/app_control/history.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/dsp/demod_pipeline.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/call_alert.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/fp_mode.h>
#include <dsd-neo/runtime/radioreference.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/unicode.h>
#include <locale.h>
#include <math.h>
#include <sndfile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../test_support/scan_mode_label_stubs.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/sockets.h"
#include "locale_test_support.h"
#include "menu_env.h"
#include "menu_internal.h"
#include "menu_labels.h"
#include "ui_text.h"

static dsdneoRuntimeConfig g_cfg;
static int g_cfg_valid = 1;
static int g_stat_path_rc = -1;
static int g_rr_available = 1;
static char g_rr_builtin_key[64];
static double g_env_double_value;
static int g_env_double_has_value;
static dsdneoUserDecodeMode g_infer_mode = DSDCFG_MODE_AUTO;
static int g_history_mode = 1;

/* The text model's output preference (ui_text.c): UTF-8 when a case asks for it, which ncurses also needs a UTF-8
   locale for. */
static int g_unicode_wanted;

const char*
dsd_unicode_or_ascii(const char* unicode_str, const char* ascii_str) {
    return g_unicode_wanted ? unicode_str : ascii_str;
}

const dsdneoRuntimeConfig*
dsd_neo_get_config(void) {
    return g_cfg_valid ? &g_cfg : NULL;
}

/* The analog width view's reading of the unset NFM default where the channel filter runs but the rate cannot realize
   the default: the legacy WIDE plan's passband, which no rate these cases run at falls back on. */
int
dsd_channel_lpf_legacy_wide_width_hz(int rate_hz) {
    (void)rate_hz;
    return 0;
}

double
env_get_double(const char* name, double defv) {
    (void)name;
    return g_env_double_has_value ? g_env_double_value : defv;
}

int
dsd_stat_path(const char* path, dsd_stat_t* st) {
    (void)path;
    if (st) {
        DSD_MEMSET(st, 0, sizeof(*st));
    }
    return g_stat_path_rc;
}

int
dsd_rr_available(void) {
    return g_rr_available;
}

/* The Avoids rows read only the scan avoid view's summary (issue #672); its list half, which reads the -Y store, links
   against these. */
int
dsd_state_trunk_lcn_avoid_get(const dsd_state* state, size_t index) {
    (void)state;
    (void)index;
    return 0;
}

const char*
dsd_state_trunk_lcn_name_get(const dsd_state* state, size_t index) {
    (void)state;
    (void)index;
    return "";
}

/* menu_labels.c reaches dsd_user_imports_dir() from rr_imports_available(); this
 * target links no libraries at all, so the runtime definition is stubbed here. */
static const char* g_imports_dir = "/tmp/dsd-neo-imports";

const char*
dsd_user_imports_dir(void) {
    return g_imports_dir;
}

const char*
dsd_rr_builtin_app_key(void) {
    return g_rr_builtin_key;
}

/* The decoder-mode label reads the live preset back through the runtime; both
 * halves are stubbed so the test pins the label's shape, not the inference. */
dsdneoUserDecodeMode
dsd_infer_decode_mode_preset(const dsd_opts* opts) {
    (void)opts;
    return g_infer_mode;
}

const char*
dsd_decode_mode_display_name(dsdneoUserDecodeMode mode) {
    switch (mode) {
        case DSDCFG_MODE_AUTO: return "Auto";
        case DSDCFG_MODE_DMR: return "DMR";
        default: return "Other";
    }
}

int
dsd_app_frontend_history_get_mode(void) {
    return g_history_mode;
}

/* The channels the running IF audio input opened, as dsd_app_frontend_if_audio_state() hands them to the Source line. */
static int g_if_audio_channels;

const char*
dsd_app_frontend_if_audio_state(const dsd_opts* opts, int* out_channels) {
    (void)opts;
    if (out_channels) {
        *out_channels = g_if_audio_channels;
    }
    return g_if_audio_channels ? "receiving" : NULL;
}

static int
expect_int(const char* tag, int got, int want) {
    if (got != want) {
        DSD_FPRINTF(stderr, "%s: got %d want %d\n", tag, got, want);
        return 1;
    }
    return 0;
}

static int
expect_str(const char* tag, const char* got, const char* want) {
    if (strcmp(got, want) != 0) {
        DSD_FPRINTF(stderr, "%s: got '%s' want '%s'\n", tag, got, want);
        return 1;
    }
    return 0;
}

static void
reset_fixture(dsd_opts* opts, dsd_state* state, UiCtx* ctx) {
    DSD_MEMSET(opts, 0, sizeof(*opts));
    DSD_MEMSET(state, 0, sizeof(*state));
    DSD_MEMSET(&g_cfg, 0, sizeof(g_cfg));
    g_cfg_valid = 1;
    g_stat_path_rc = -1;
    g_rr_available = 1;
    g_rr_builtin_key[0] = '\0';
    g_env_double_value = 0.0;
    g_env_double_has_value = 0;
    g_infer_mode = DSDCFG_MODE_AUTO;
    g_history_mode = 1;
    dsd_test_scan_labels_frame(opts, state);
    ctx->opts = opts;
    ctx->state = state;
}

/* Issue #1093: while -r plays files the Input menu names the playback, whatever input is configured, and offers nothing
   that tunes, squelches or sets up that input. */
static int
test_mbe_playback_rows(void) {
    int rc = 0;
    dsd_opts* opts = (dsd_opts*)calloc(1U, sizeof(*opts));
    dsd_state* state = (dsd_state*)calloc(1U, sizeof(*state));
    if (opts == NULL || state == NULL) {
        free(state);
        free(opts);
        return 1;
    }
    UiCtx ctx;
    char b[160];
    reset_fixture(opts, state, &ctx);
    g_unicode_wanted = 0;

    static const struct {
        int type;
        const char* dev;
    } k_inputs[] = {
        {AUDIO_IN_PULSE, "pulse"},   {AUDIO_IN_TCP, "tcp"}, {AUDIO_IN_UDP, "udp"},
        {AUDIO_IN_WAV, "voice.wav"}, {AUDIO_IN_STDIN, "-"}, {AUDIO_IN_RTL, "rtl:0:851012500"},
    };

    DSD_SNPRINTF(opts->tcp_hostname, sizeof opts->tcp_hostname, "%s", "tcp.example");
    opts->tcp_portno = 7355;
    opts->tcp_in_ctx = (tcp_input_ctx*)0x1;
    opts->rtlsdr_center_freq = 851012500U;
    opts->use_rigctl = 1;
    opts->rigctl_sockfd = (dsd_socket_t)5;
    opts->rigctl_sent_freq_hz = 851012500U;
    opts->trunk_enable = 1;
    for (size_t i = 0; i < sizeof k_inputs / sizeof k_inputs[0]; i++) {
        opts->audio_in_type = k_inputs[i].type;
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", k_inputs[i].dev);
        const char* tag = k_inputs[i].dev;
        opts->playfiles = 0;
        rc |= expect_int(tag, trunk_enabled(&ctx), 1);
        rc |= expect_str(tag, lbl_trunk(&ctx, b, sizeof b), "Trunking [On]");
        rc |= expect_int(tag, input_freq_offered(&ctx), 1);
        rc |= expect_str(tag, lbl_input_freq(&ctx, b, sizeof b), "Frequency... [851.012500 MHz]");
        opts->playfiles = 1;
        opts->mbe_in_file[0] = '\0';
        rc |= expect_int(tag, trunk_enabled(&ctx), 0);
        rc |= expect_str(tag, lbl_trunk(&ctx, b, sizeof b), "Trunking [Off]");
        rc |= expect_str(tag, lbl_current_input(&ctx, b, sizeof b), "Source: MBE file");
        DSD_SNPRINTF(opts->mbe_in_file, sizeof opts->mbe_in_file, "%s", "/data/calls/one.mbe");
        rc |= expect_str(tag, lbl_current_input(&ctx, b, sizeof b), "Source: MBE file one.mbe");
        rc |= expect_int(tag, input_freq_offered(&ctx), 0);
        rc |= expect_str(tag, lbl_input_freq(&ctx, b, sizeof b), "Frequency... [-]");
        rc |= expect_int(tag, io_rtl_active(&ctx), 0);
        rc |= expect_int(tag, io_squelch_offered(&ctx), 0);
        rc |= expect_str(tag, lbl_tcp(&ctx, b, sizeof b), "TCP audio: tcp.example:7355 [Off]");
        rc |= expect_str(tag, lbl_stop_symbol_playback(&ctx, b, sizeof b), "Stop replay [Off]");
    }
    DSD_SNPRINTF(opts->mbe_in_file, sizeof opts->mbe_in_file, "%s", "calls/20240101_120000_Example\x1b_TO_1234.mbe");
    rc |= expect_str("a long file name is cut", lbl_current_input(&ctx, b, sizeof b),
                     "Source: MBE file 20240101_120000_Examp...");
    DSD_SNPRINTF(opts->mbe_in_file, sizeof opts->mbe_in_file, "%s", "calls/a\x1b[2J.mbe");
    rc |= expect_str("an undrawable byte is a ?", lbl_current_input(&ctx, b, sizeof b), "Source: MBE file a?[2J.mbe");
    dsd_test_scan_labels_frame(NULL, NULL);
    free(state);
    free(opts);
    return rc;
}

static int
test_predicates(void) {
    int rc = 0;
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    rc |= expect_int("rtl active null ctx", io_rtl_active(NULL), 0);
    opts.audio_in_type = AUDIO_IN_RTL;
    rc |= expect_int("rtl active input", io_rtl_active(&ctx), 1);

    /* The squelch row: radio and audio input, not a symbol file (issue #628). */
    rc |= expect_int("squelch row null ctx", io_squelch_offered(NULL), 0);
    rc |= expect_int("squelch row on rtl", io_squelch_offered(&ctx), 1);
    opts.audio_in_type = AUDIO_IN_TCP;
    rc |= expect_int("squelch row on tcp audio", io_squelch_offered(&ctx), 1);
    opts.audio_in_type = AUDIO_IN_SYMBOL_BIN;
    rc |= expect_int("squelch row hidden on a symbol file", io_squelch_offered(&ctx), 0);
    opts.audio_in_type = AUDIO_IN_RTL;

    rc |= expect_int("trunk predicate null ctx", trunk_enabled(NULL), 0);
    rc |= expect_int("trunk predicate off", trunk_enabled(&ctx), 0);
    opts.trunk_enable = 1;
    rc |= expect_int("trunk predicate trunking", trunk_enabled(&ctx), 1);
    opts.trunk_enable = 0;
    opts.scanner_mode = 1;
    rc |= expect_int("trunk predicate scanner", trunk_enabled(&ctx), 1);
    /* A conventional trunk-scan target parks with trunk_enable off, yet Next channel still
       has somewhere to go: the next target. */
    opts.scanner_mode = 0;
    opts.trunk_scan_enabled = 1;
    rc |= expect_int("trunk predicate trunk scan", trunk_enabled(&ctx), 1);
    /* A paused trunk scan refuses Next channel (issue #671): the row goes with the rotation. */
    state.trunk_scan_paused = 1;
    rc |= expect_int("trunk predicate paused trunk scan", trunk_enabled(&ctx), 0);
    state.trunk_scan_paused = 0;
    opts.trunk_scan_enabled = 0;

    /* Hold and avoid rows need a rotation to act on: -Y or --trunk-scan, not plain -T. */
    rc |= expect_int("scan rotation null ctx", scan_rotation_active(NULL), 0);
    rc |= expect_int("scan rotation off", scan_rotation_active(&ctx), 0);
    opts.trunk_enable = 1;
    rc |= expect_int("scan rotation plain trunking", scan_rotation_active(&ctx), 0);
    opts.trunk_enable = 0;
    opts.scanner_mode = 1;
    rc |= expect_int("scan rotation scanner", scan_rotation_active(&ctx), 1);
    opts.scanner_mode = 0;
    opts.trunk_scan_enabled = 1;
    rc |= expect_int("scan rotation trunk scan", scan_rotation_active(&ctx), 1);
    /* A paused scan has no rotation on air: hold and avoid are refused there (issue #671). The list and Clear avoids
       stay offered while avoids are left (issue #672 D3), below. */
    state.trunk_scan_paused = 1;
    rc |= expect_int("scan rotation paused trunk scan", scan_rotation_active(&ctx), 0);
    state.trunk_scan_paused = 0;
    opts.trunk_scan_enabled = 0;
    state.lcn_scan_paused = 1;
    rc |= expect_int("scan rotation paused -Y", scan_rotation_active(&ctx), 0);
    state.lcn_scan_paused = 0;

    /* The Avoids list and Clear rows (issue #672 D2/D3): offered while a rotation runs, and outside one while avoids
       are left -- a stopped -Y list, -T, a paused scan -- or while the copy is incomplete. B1: with -Y stopped they
       were hidden while its avoids still kept rows out of the -T hunts. */
    state.scan_avoids_complete = 1;
    rc |= expect_int("avoids rows null ctx", scan_avoids_manageable(NULL), 0);
    rc |= expect_int("avoids rows without a scanner", scan_avoids_manageable(&ctx), 0);
    opts.scanner_mode = 1;
    rc |= expect_int("avoids rows while -Y runs", scan_avoids_manageable(&ctx), 1);
    opts.scanner_mode = 0;
    state.lcn_freq_count = 3;
    rc |= expect_int("avoids rows: stopped list, none avoided", scan_avoids_manageable(&ctx), 0);
    state.lcn_avoid_count = 2;
    state.lcn_avoid_total = 2;
    rc |= expect_int("avoids rows: stopped list with avoids", scan_avoids_manageable(&ctx), 1);
    rc |= expect_int("avoid row: stopped list", scan_rotation_active(&ctx), 0);
    opts.trunk_enable = 1;
    rc |= expect_int("avoids rows under -T", scan_avoids_manageable(&ctx), 1);
    rc |= expect_int("avoid row under -T", scan_rotation_active(&ctx), 0);
    opts.trunk_enable = 0;
    state.lcn_scan_paused = 1;
    rc |= expect_int("avoids rows while -Y is paused", scan_avoids_manageable(&ctx), 1);
    state.lcn_scan_paused = 0;
    state.lcn_avoid_count = 0;
    state.lcn_avoid_total = 0;
    state.scan_avoids_complete = 0;
    rc |= expect_int("avoids rows: incomplete copy keeps Clear", scan_avoids_manageable(&ctx), 1);
    state.scan_avoids_complete = 1;
    opts.trunk_scan_enabled = 1;
    state.trunk_scan_avoids_ok = 1;
    rc |= expect_int("avoids rows while a trunk scan runs", scan_avoids_manageable(&ctx), 1);
    state.trunk_scan_paused = 1;
    rc |= expect_int("avoids rows: paused trunk scan, none avoided", scan_avoids_manageable(&ctx), 0);
    state.trunk_scan_avoid_count = 1;
    rc |= expect_int("avoids rows: paused trunk scan with avoids", scan_avoids_manageable(&ctx), 1);
    state.trunk_scan_avoid_count = 0;
    state.trunk_scan_paused = 0;
    state.trunk_scan_avoids_ok = 0;
    opts.trunk_scan_enabled = 0;
    state.lcn_freq_count = 0;
    state.scan_avoids_complete = 0;

    /* The frequency row (Input, issue #671) is offered where a tune can land: a radio input, or any input but a
       replay with a live rigctl peer. A scan no longer hides it: an accepted tune pauses the scan. */
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;
    rc |= expect_int("frequency row null ctx", input_freq_offered(NULL), 0);
    rc |= expect_int("frequency row null options", freq_entry_offered(NULL), 0);
    rc |= expect_int("frequency row on a radio input", input_freq_offered(&ctx), 1);
    opts.scanner_mode = 1;
    rc |= expect_int("frequency row under -Y", input_freq_offered(&ctx), 1);
    opts.scanner_mode = 0;
    opts.trunk_scan_enabled = 1;
    rc |= expect_int("frequency row under trunk scan", input_freq_offered(&ctx), 1);
    state.trunk_scan_paused = 1;
    rc |= expect_int("frequency row under a paused trunk scan", input_freq_offered(&ctx), 1);
    state.trunk_scan_paused = 0;
    opts.trunk_scan_enabled = 0;
    /* An I/Q replay plays the tuning its capture recorded and refuses every manual tune (issue #670), a rigctl peer's
       included. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:capture.iq.json");
    rc |= expect_int("frequency row hidden during an I/Q replay", input_freq_offered(&ctx), 0);
    opts.use_rigctl = 1;
    opts.rigctl_sockfd = (dsd_socket_t)5;
    rc |= expect_int("frequency row hidden during an I/Q replay with rigctl", input_freq_offered(&ctx), 0);
    opts.use_rigctl = 0;
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;
    opts.audio_in_dev[0] = '\0';
    rc |= expect_int("frequency row back on a live radio", input_freq_offered(&ctx), 1);
    /* Audio input tunes only through a connected rigctl peer: in every build, the radio pipeline or not. */
    opts.audio_in_type = AUDIO_IN_PULSE;
    rc |= expect_int("frequency row hidden on audio input", input_freq_offered(&ctx), 0);
    opts.use_rigctl = 1;
    rc |= expect_int("frequency row hidden with a dropped rigctl peer", input_freq_offered(&ctx), 0);
    opts.rigctl_sockfd = (dsd_socket_t)0; /* socket 0 is a socket */
    rc |= expect_int("frequency row on audio input with a rigctl peer", input_freq_offered(&ctx), 1);
    opts.audio_in_type = AUDIO_IN_TCP;
    rc |= expect_int("frequency row on tcp audio with a rigctl peer", input_freq_offered(&ctx), 1);
    opts.use_rigctl = 0;
    rc |= expect_int("frequency row hidden with rigctl off", input_freq_offered(&ctx), 0);
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;
    opts.audio_in_type = AUDIO_IN_RTL;

    rc |= expect_int("provoice predicate null ctx", provoice_active(NULL), 0);
    rc |= expect_int("provoice predicate off", provoice_active(&ctx), 0);
    opts.frame_provoice = 1;
    rc |= expect_int("provoice predicate on", provoice_active(&ctx), 1);

    return rc;
}

static int
test_decoder_labels(void) {
    int rc = 0;
    char b[160];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    rc |= expect_str("decode mode auto", lbl_decode_mode(&ctx, b, sizeof(b)), "Mode... [Auto]");
    g_infer_mode = DSDCFG_MODE_DMR;
    rc |= expect_str("decode mode dmr", lbl_decode_mode(&ctx, b, sizeof(b)), "Mode... [DMR]");
    dsd_test_scan_labels_set(DSD_SCAN_MODE_P25);
    rc |= expect_str("decode mode with row override", lbl_decode_mode(&ctx, b, sizeof(b)), "Mode... [DMR; scan p25]");
    /* Issue #526: an nfm row reads as its class, beside the configured digital mode it will return to. */
    dsd_test_scan_labels_set(DSD_SCAN_MODE_NFM);
    rc |= expect_str("decode mode on an nfm row", lbl_decode_mode(&ctx, b, sizeof(b)), "Mode... [DMR; scan nfm]");
    /* ...and an am row as its own class, not as NFM. */
    dsd_test_scan_labels_set(DSD_SCAN_MODE_AM);
    rc |= expect_str("decode mode on an am row", lbl_decode_mode(&ctx, b, sizeof(b)), "Mode... [DMR; scan am]");
    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    rc |= expect_str("decode mode null ctx is auto", lbl_decode_mode(NULL, b, sizeof(b)), "Mode... [Auto]");

    state.rf_mod = 1;
    rc |= expect_str("modulation from the frame's state", lbl_modulation(&ctx, b, sizeof(b)), "Modulation [QPSK]");
    state.rf_mod = 2;
    rc |= expect_str("modulation gfsk", lbl_modulation(&ctx, b, sizeof(b)), "Modulation [GFSK]");
    state.rf_mod = 7;
    opts.mod_c4fm = 1;
    rc |= expect_str("modulation falls back to opts", lbl_modulation(&ctx, b, sizeof(b)), "Modulation [C4FM]");

    /* The lock reads which modulation is in force, not opts.mod_p25p2_c4fm: the toggle
       behind this row clears that flag on every press and says C4FM through rf_mod. */
    rc |= expect_str("p2 lock off", lbl_p25p2_mod_lock(&ctx, b, sizeof(b)), "P25 Phase 2 modulation lock [Off]");
    opts.mod_p25p2_profile_lock = 1;
    state.rf_mod = 1;
    rc |= expect_str("p2 lock qpsk", lbl_p25p2_mod_lock(&ctx, b, sizeof(b)), "P25 Phase 2 modulation lock [QPSK]");
    state.rf_mod = 0;
    rc |= expect_str("p2 lock c4fm after second press", lbl_p25p2_mod_lock(&ctx, b, sizeof(b)),
                     "P25 Phase 2 modulation lock [C4FM]");
    /* The CLI's -m3 spelling sets the flag without the profile lock; still a lock. */
    opts.mod_p25p2_profile_lock = 0;
    opts.mod_p25p2_c4fm = 1;
    state.rf_mod = 1;
    rc |= expect_str("p2 lock c4fm from cli flag", lbl_p25p2_mod_lock(&ctx, b, sizeof(b)),
                     "P25 Phase 2 modulation lock [C4FM]");
    opts.mod_p25p2_c4fm = 0;
    state.rf_mod = 7;

    dsd_test_scan_labels_set(DSD_SCAN_MODE_P25);
    dsd_scan_settings configured = {0};
    configured.state_rf_mod = 1;
    configured.mod_qpsk = 1;
    configured.mod_p25p2_profile_lock = 1;
    dsd_test_scan_labels_configured(&configured);
    state.rf_mod = 2;
    rc |= expect_str("modulation reads configured snapshot", lbl_modulation(&ctx, b, sizeof(b)), "Modulation [QPSK]");
    rc |= expect_str("p2 lock reads configured snapshot", lbl_p25p2_mod_lock(&ctx, b, sizeof(b)),
                     "P25 Phase 2 modulation lock [QPSK]");
    configured.state_rf_mod = 0;
    configured.mod_p25p2_c4fm = 1;
    dsd_test_scan_labels_configured(&configured);
    rc |= expect_str("modulation follows configured toggle", lbl_modulation(&ctx, b, sizeof(b)), "Modulation [C4FM]");
    rc |= expect_str("configured cli p2 lock", lbl_p25p2_mod_lock(&ctx, b, sizeof(b)),
                     "P25 Phase 2 modulation lock [C4FM]");
    dsd_test_scan_labels_configured(NULL);
    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    state.rf_mod = 1;
    rc |= expect_str("modulation uses the frame's state", lbl_modulation(&ctx, b, sizeof(b)), "Modulation [QPSK]");

    opts.use_lpf = 1;
    opts.use_hpf = 0;
    opts.use_pbf = 1;
    opts.use_hpf_d = 0;
    rc |= expect_str("lpf on", lbl_lpf(&ctx, b, sizeof(b)), "Low-pass filter (960 Hz) [On]");
    rc |= expect_str("hpf off", lbl_hpf(&ctx, b, sizeof(b)), "High-pass filter (960 Hz) [Off]");
    rc |= expect_str("pbf on", lbl_pbf(&ctx, b, sizeof(b)), "Voice band-pass [On]");
    rc |= expect_str("hpf digital off", lbl_hpf_d(&ctx, b, sizeof(b)), "Digital high-pass filter [Off]");
    /* The M17 row can disable the effective filter while the configured value
     * shown by this toggle remains enabled. */
    opts.use_cosine_filter = 1;
    rc |= expect_str("cosine on", lbl_cosine(&ctx, b, sizeof(b)), "Cosine filter [On]");

    opts.aggressive_framesync = 0;
    rc |= expect_str("crc relaxed on", lbl_crc_relax(&ctx, b, sizeof(b)), "Relaxed CRC checks [On]");
    opts.aggressive_framesync = 1;
    rc |= expect_str("crc relaxed off", lbl_crc_relax(&ctx, b, sizeof(b)), "Relaxed CRC checks [Off]");

    opts.dmr_le = 1;
    rc |= expect_str("dmr le on", lbl_dmr_le(&ctx, b, sizeof(b)), "DMR late entry [On]");
    opts.slot1_on = 1;
    opts.slot2_on = 0;
    rc |= expect_str("slot 1 on", lbl_slot1(&ctx, b, sizeof(b)), "Slot 1 audio [On]");
    rc |= expect_str("slot 2 off", lbl_slot2(&ctx, b, sizeof(b)), "Slot 2 audio [Off]");
    opts.slot_preference = 0;
    rc |= expect_str("slot pref one", lbl_slotpref(&ctx, b, sizeof(b)), "Slot preference... [1]");
    opts.slot_preference = 1;
    rc |= expect_str("slot pref two", lbl_slotpref(&ctx, b, sizeof(b)), "Slot preference... [2]");
    opts.slot_preference = 5;
    rc |= expect_str("slot pref auto", lbl_slotpref(&ctx, b, sizeof(b)), "Slot preference... [Auto]");
    state.esk_mask = 0xA0;
    state.ea_mode = 0;
    rc |= expect_str("provoice esk on", lbl_provoice_esk(&ctx, b, sizeof(b)), "ProVoice ESK mask [On]");
    rc |= expect_str("provoice ea off", lbl_provoice_mode(&ctx, b, sizeof(b)), "ProVoice EA mode [Off]");

    opts.inverted_dmr = 1;
    opts.inverted_x2tdma = 0;
    rc |= expect_str("invert all on", lbl_invert_all(&ctx, b, sizeof(b)), "Invert signal [On]");
    rc |= expect_str("invert x2 off", lbl_inv_x2(&ctx, b, sizeof(b)), "Invert X2-TDMA [Off]");
    rc |= expect_str("invert dmr on", lbl_inv_dmr(&ctx, b, sizeof(b)), "Invert DMR [On]");
    rc |= expect_str("invert dpmr off", lbl_inv_dpmr(&ctx, b, sizeof(b)), "Invert dPMR [Off]");
    rc |= expect_str("invert m17 off", lbl_inv_m17(&ctx, b, sizeof(b)), "Invert M17 [Off]");

    rc |=
        expect_str("m17 user data unset", lbl_m17_user_data(&ctx, b, sizeof(b)), "M17 encoder user data... [<unset>]");
    DSD_SNPRINTF(state.m17dat, sizeof(state.m17dat), "%s", "unit test");
    rc |= expect_str("m17 user data", lbl_m17_user_data(&ctx, b, sizeof(b)), "M17 encoder user data... [unit test]");

    return rc;
}

static int
test_trunking_labels(void) {
    int rc = 0;
    char b[160];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    opts.trunk_enable = 1;
    rc |= expect_str("trunk on", lbl_trunk(&ctx, b, sizeof(b)), "Trunking [On]");
    opts.scanner_mode = 0;
    rc |= expect_str("scanner off", lbl_scan(&ctx, b, sizeof(b)), "Conventional scanning [Off]");
    /* The y row reads the shared scan state (issue #671): -Y on, paused (a resume waiting on its row's tune included),
       and under --trunk-scan, which y pauses and resumes rather than stops, the trunk scan's own state. */
    opts.scanner_mode = 1;
    rc |= expect_str("scanner on", lbl_scan(&ctx, b, sizeof(b)), "Conventional scanning [On]");
    opts.scanner_mode = 0;
    state.lcn_scan_paused = 1;
    rc |= expect_str("scanner paused", lbl_scan(&ctx, b, sizeof(b)), "Conventional scanning [Paused]");
    state.lcn_scan_resume_pending = 1;
    rc |= expect_str("scanner resume pending", lbl_scan(&ctx, b, sizeof(b)), "Conventional scanning [Paused]");
    state.lcn_scan_paused = 0;
    state.lcn_scan_resume_pending = 0;
    opts.trunk_scan_enabled = 1;
    rc |= expect_str("trunk scan running", lbl_scan(&ctx, b, sizeof(b)), "Trunk scan [Running]");
    state.trunk_scan_paused = 1;
    rc |= expect_str("trunk scan paused", lbl_scan(&ctx, b, sizeof(b)), "Trunk scan [Paused]");
    state.trunk_scan_paused = 0;
    opts.trunk_scan_enabled = 0;
    rc |= expect_str("scanner null ctx", lbl_scan(NULL, b, sizeof(b)), "Conventional scanning [Off]");

    /* The hold and avoid labels read whichever scanner is running. */
    rc |= expect_str("scan hold null ctx", lbl_scan_hold(NULL, b, sizeof(b)), "Scan hold [Off]");
    rc |= expect_str("scan hold off", lbl_scan_hold(&ctx, b, sizeof(b)), "Scan hold [Off]");
    rc |= expect_str("avoid clear null ctx", lbl_scan_avoid_clear(NULL, b, sizeof(b)), "Clear avoids [0]");
    rc |= expect_str("avoid list null ctx", lbl_scan_avoid_list(NULL, b, sizeof(b)), "Avoided channels... [0]");
    rc |= expect_str("avoid clear none", lbl_scan_avoid_clear(&ctx, b, sizeof(b)), "Clear avoids [0]");
    rc |= expect_str("avoid list none", lbl_scan_avoid_list(&ctx, b, sizeof(b)), "Avoided channels... [0]");
    /* Both counts read the scan avoid view (issue #672 B6): the exact total past the 65,535 lcn_avoid_count saturates
       at, from the frame's pair. */
    state.scan_avoids_complete = 1;
    opts.scanner_mode = 1;
    state.lcn_scan_hold = 1;
    state.lcn_avoid_count = 65535;
    state.lcn_avoid_total = 65537;
    state.trunk_scan_hold = 0;
    state.trunk_scan_avoided_count = 7;
    state.trunk_scan_avoid_count = 7;
    state.trunk_scan_avoids_ok = 1;
    rc |= expect_str("scan hold -Y", lbl_scan_hold(&ctx, b, sizeof(b)), "Scan hold [On]");
    rc |= expect_str("avoid clear -Y", lbl_scan_avoid_clear(&ctx, b, sizeof(b)), "Clear avoids [65537]");
    rc |= expect_str("avoid list -Y", lbl_scan_avoid_list(&ctx, b, sizeof(b)), "Avoided channels... [65537]");
    /* A copy that could not hold the whole store (B2) does not know how many: "?", not the saturating count. */
    state.scan_avoids_complete = 0;
    rc |= expect_str("avoid clear -Y incomplete", lbl_scan_avoid_clear(&ctx, b, sizeof(b)), "Clear avoids [?]");
    rc |= expect_str("avoid list -Y incomplete", lbl_scan_avoid_list(&ctx, b, sizeof(b)), "Avoided channels... [?]");
    state.scan_avoids_complete = 1;
    opts.scanner_mode = 0;
    opts.trunk_scan_enabled = 1;
    rc |= expect_str("scan hold trunk scan", lbl_scan_hold(&ctx, b, sizeof(b)), "Scan hold [Off]");
    rc |= expect_str("avoid clear trunk scan", lbl_scan_avoid_clear(&ctx, b, sizeof(b)), "Clear avoids [7]");
    rc |= expect_str("avoid list trunk scan", lbl_scan_avoid_list(&ctx, b, sizeof(b)), "Avoided channels... [7]");
    /* The coordinator could not allocate the list it published: its count is not the list's. */
    state.trunk_scan_avoids_ok = 0;
    rc |= expect_str("avoid list trunk scan unpublished", lbl_scan_avoid_list(&ctx, b, sizeof(b)),
                     "Avoided channels... [?]");
    state.trunk_scan_avoids_ok = 1;
    state.trunk_scan_hold = 1;
    rc |= expect_str("scan hold trunk scan on", lbl_scan_hold(&ctx, b, sizeof(b)), "Scan hold [On]");
    opts.trunk_scan_enabled = 0;
    state.lcn_scan_hold = 0;
    state.lcn_avoid_count = 0;
    state.lcn_avoid_total = 0;
    state.trunk_scan_hold = 0;
    state.trunk_scan_avoided_count = 0;
    state.trunk_scan_avoid_count = 0;
    state.scan_avoids_complete = 0;
    opts.p25_lcw_retune = 1;
    rc |= expect_str("lcw on", lbl_lcw(&ctx, b, sizeof(b)), "LCW explicit retune [On]");
    opts.trunk_use_allow_list = 1;
    rc |= expect_str("allow on", lbl_allow(&ctx, b, sizeof(b)), "Allow-list mode [On]");
    opts.trunk_tune_group_calls = 1;
    opts.trunk_tune_private_calls = 0;
    opts.trunk_tune_data_calls = 1;
    rc |= expect_str("group calls on", lbl_tune_group(&ctx, b, sizeof(b)), "Group calls [On]");
    rc |= expect_str("private calls off", lbl_tune_priv(&ctx, b, sizeof(b)), "Private calls [Off]");
    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    rc |= expect_str("data calls on", lbl_tune_data(&ctx, b, sizeof(b)), "Data calls [On]");
    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    opts.reverse_mute = 1;
    opts.p25_prefer_candidates = 1;
    rc |= expect_str("reverse mute on", lbl_rev_mute(&ctx, b, sizeof(b)), "Reverse mute [On]");
    rc |= expect_str("prefer cc on", lbl_pref_cc(&ctx, b, sizeof(b)), "Prefer CC candidates [On]");

    state.tg_hold = 0;
    dsd_test_tg_avoids(3, 42);
    rc |= expect_str("temporary avoids count", lbl_tg_session_avoid_clear(&ctx, b, sizeof b),
                     "Clear temporary TG avoids - current list [3]");
    opts.persist_tg_lockouts = 1;
    rc |= expect_str("save lockouts enabled", lbl_tg_lockout_persist(&ctx, b, sizeof b), "Save user TG lockouts [On]");
    opts.persist_tg_lockouts = 0;
    rc |=
        expect_str("save lockouts disabled", lbl_tg_lockout_persist(&ctx, b, sizeof b), "Save user TG lockouts [Off]");
    dsd_test_tg_avoids(0, 0);
    rc |= expect_str("tg hold none", lbl_tg_hold(&ctx, b, sizeof(b)), "Talkgroup hold... [none]");
    state.tg_hold = 4242;
    rc |= expect_str("tg hold set", lbl_tg_hold(&ctx, b, sizeof(b)), "Talkgroup hold... [4242]");
    opts.trunk_hangtime = 2.75f;
    rc |= expect_str("hangtime", lbl_hangtime(&ctx, b, sizeof(b)), "Hangtime... [2.8 s]");
    opts.trunk_hangtime = -0.0f;
    rc |= expect_str("hangtime -0", lbl_hangtime(&ctx, b, sizeof(b)), "Hangtime... [0.0 s]");
    opts.trunk_hangtime = 2.75f;
    rc |= expect_str("voice-only null ctx", lbl_scan_voice_only(NULL, b, sizeof(b)), "Voice-only scan [Off]");
    opts.scan_voice_only = 0;
    rc |= expect_str("voice-only off", lbl_scan_voice_only(&ctx, b, sizeof(b)), "Voice-only scan [Off]");
    opts.scan_voice_only = 1;
    rc |= expect_str("voice-only on", lbl_scan_voice_only(&ctx, b, sizeof(b)), "Voice-only scan [On]");
    opts.scan_voice_only = 0;
    rc |= expect_str("voice qualify null ctx", lbl_scan_voice_qualify(NULL, b, sizeof(b)), "Voice qualify... [0 ms]");
    opts.scan_voice_qualify_ms = 1500;
    rc |= expect_str("voice qualify", lbl_scan_voice_qualify(&ctx, b, sizeof(b)), "Voice qualify... [1500 ms]");
    rc |= expect_str("voice hold null ctx", lbl_scan_voice_hold(NULL, b, sizeof(b)), "Voice hold... [0 ms]");
    opts.scan_voice_hold_ms = 2500;
    rc |= expect_str("voice hold", lbl_scan_voice_hold(&ctx, b, sizeof(b)), "Voice hold... [2500 ms]");
    rc |= expect_str("skip-silent null ctx", lbl_scan_skip_silent(NULL, b, sizeof(b)), "Silent channel skip [Off]");
    opts.scan_skip_silent = 0;
    rc |= expect_str("skip-silent off", lbl_scan_skip_silent(&ctx, b, sizeof(b)), "Silent channel skip [Off]");
    opts.scan_skip_silent = 1;
    rc |= expect_str("skip-silent on", lbl_scan_skip_silent(&ctx, b, sizeof(b)), "Silent channel skip [On]");

    opts.use_rigctl = 1;
    opts.rigctl_sockfd = 4;
    DSD_SNPRINTF(opts.rigctlhostname, sizeof(opts.rigctlhostname), "%s", "rig.local");
    opts.rigctlportno = 4532;
    rc |= expect_str("rigctl on", lbl_rigctl(&ctx, b, sizeof(b)), "Rigctl: rig.local:4532 [On]");
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;
    rc |= expect_str("rigctl off", lbl_rigctl(&ctx, b, sizeof(b)), "Rigctl: rig.local:4532 [Off]");
    opts.rigctlhostname[0] = '\0';
    rc |= expect_str("rigctl unconfigured", lbl_rigctl(&ctx, b, sizeof(b)), "Rigctl... [Off]");

    /* Issue #1037: the rows show the settings in force (the published runtime config), never the raw variable, in text
       that reads back as the same value. An unset or refused variable shows the default the decoder uses: VC grace
       0.75 s, the Phase 1 error hold off. */
    g_env_double_has_value = 1;
    g_env_double_value = 9.0; /* the raw variable: not what the rows show */
    g_cfg.p25_vc_grace_s = 0.75;
    rc |= expect_str("p25 vc grace default in use", lbl_p25_vc_grace(NULL, b, sizeof(b)), "VC grace... [0.75 s]");
    rc |= expect_str("p25p1 err pct off", lbl_p25_p1_err_pct(NULL, b, sizeof(b)), "Phase 1 error hold... [0%]");
    rc |= expect_str("p25p1 err sec off", lbl_p25_p1_err_sec(NULL, b, sizeof(b)), "Phase 1 error hold time... [0 s]");
    g_cfg.p25_vc_grace_s = 1.5;
    g_cfg.p25p1_err_hold_pct = 12.345678901234567;
    g_cfg.p25p1_err_hold_s = 0.1;
    rc |= expect_str("p25 vc grace", lbl_p25_vc_grace(NULL, b, sizeof(b)), "VC grace... [1.5 s]");
    rc |= expect_str("p25p1 err pct unset reads off", lbl_p25_p1_err_pct(NULL, b, sizeof(b)),
                     "Phase 1 error hold... [0%]");
    g_cfg.p25p1_err_hold_pct_is_set = 1;
    g_cfg.p25p1_err_hold_s_is_set = 1;
    rc |= expect_str("p25p1 err pct", lbl_p25_p1_err_pct(NULL, b, sizeof(b)),
                     "Phase 1 error hold... [12.345678901234567%]");
    rc |= expect_str("p25p1 err sec", lbl_p25_p1_err_sec(NULL, b, sizeof(b)), "Phase 1 error hold time... [0.1 s]");
    /* The environment takes -0 (it is inside 0..10); a zero reads without a sign (issue #669). */
    g_cfg.p25_vc_grace_s = -0.0;
    rc |= expect_str("p25 vc grace -0", lbl_p25_vc_grace(NULL, b, sizeof(b)), "VC grace... [0 s]");
    g_cfg_valid = 0;
    rc |= expect_str("p25 vc grace no config", lbl_p25_vc_grace(NULL, b, sizeof(b)), "VC grace... [0.75 s]");
    g_cfg_valid = 1;

    return rc;
}

static int
test_encryption_labels(void) {
    int rc = 0;
    char b[160];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    opts.dmr_mute_encL = 1;
    opts.dmr_mute_encR = 1;
    opts.unmute_encrypted_p25 = 0;
    rc |= expect_str("muting on", lbl_muting(&ctx, b, sizeof(b)), "Mute encrypted audio [On]");
    opts.unmute_encrypted_p25 = 1;
    rc |= expect_str("muting off", lbl_muting(&ctx, b, sizeof(b)), "Mute encrypted audio [Off]");

    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    opts.trunk_tune_enc_calls = 0;
    rc |= expect_str("enc lockout on", lbl_p25_enc_lockout(&ctx, b, sizeof(b)), "Lock out encrypted calls [On]");
    opts.trunk_tune_enc_calls = 1;
    rc |= expect_str("enc lockout off", lbl_p25_enc_lockout(&ctx, b, sizeof(b)), "Lock out encrypted calls [Off]");
    dsd_test_scan_labels_set(DSD_SCAN_MODE_INHERIT);
    rc |= expect_str("enc lockout clear count", lbl_enc_lockout_clear(&ctx, b, sizeof(b)), "Clear lockouts [0]");

    state.M = 1;
    rc |= expect_str("force bp on", lbl_key_force_bp(&ctx, b, sizeof(b)), "Force basic/scrambler key [On]");
    rc |= expect_str("force rc4 off", lbl_key_force_rc4(&ctx, b, sizeof(b)), "Force RC4 key [Off]");
    state.M = 0x21;
    rc |= expect_str("force bp off", lbl_key_force_bp(&ctx, b, sizeof(b)), "Force basic/scrambler key [Off]");
    rc |= expect_str("force rc4 on", lbl_key_force_rc4(&ctx, b, sizeof(b)), "Force RC4 key [On]");
    dsd_scan_settings configured = {0};
    configured.force_key = 1;
    configured.dmr_mute_encL = configured.dmr_mute_encR = 1;
    configured.aggressive_framesync = 1;
    configured.scan_voice_only = 1;
    configured.scan_voice_hold_ms = 4000;
    configured.trunk_tune_data_calls = 0;
    configured.trunk_tune_enc_calls = 1;
    opts.trunk_tune_data_calls = 1;
    opts.trunk_tune_enc_calls = 0;
    dsd_test_scan_labels_configured(&configured);
    rc |= expect_str("muting configured", lbl_muting(&ctx, b, sizeof(b)), "Mute encrypted audio [On]");
    rc |= expect_str("force BP configured", lbl_key_force_bp(&ctx, b, sizeof(b)), "Force basic/scrambler key [On]");
    rc |= expect_str("force RC4 configured", lbl_key_force_rc4(&ctx, b, sizeof(b)), "Force RC4 key [Off]");
    rc |= expect_str("CRC configured", lbl_crc_relax(&ctx, b, sizeof(b)), "Relaxed CRC checks [Off]");
    rc |= expect_str("voice gate configured", lbl_scan_voice_only(&ctx, b, sizeof(b)), "Voice-only scan [On]");
    rc |= expect_str("voice hold configured", lbl_scan_voice_hold(&ctx, b, sizeof(b)), "Voice hold... [4000 ms]");
    /* Session-wide (#834): an entered row's configured view never holds it, so the row shows the live value. */
    opts.scan_skip_silent = 1;
    rc |= expect_str("skip-silent ignores the configured view", lbl_scan_skip_silent(&ctx, b, sizeof(b)),
                     "Silent channel skip [On]");
    rc |= expect_str("data calls target override", lbl_tune_data(&ctx, b, sizeof(b)), "Data calls [Off] (target: On)");
    rc |= expect_str("enc lockout target override", lbl_p25_enc_lockout(&ctx, b, sizeof(b)),
                     "Lock out encrypted calls [Off] (target: On)");
    configured.trunk_tune_data_calls = 1;
    configured.trunk_tune_enc_calls = 0;
    dsd_test_scan_labels_configured(&configured);
    rc |= expect_str("data calls baseline matches target", lbl_tune_data(&ctx, b, sizeof(b)), "Data calls [On]");
    rc |= expect_str("enc lockout baseline matches target", lbl_p25_enc_lockout(&ctx, b, sizeof(b)),
                     "Lock out encrypted calls [On]");
    opts.trunk_tune_data_calls = 0;
    opts.trunk_tune_enc_calls = 1;
    rc |= expect_str("data calls target disabled", lbl_tune_data(&ctx, b, sizeof(b)), "Data calls [On] (target: Off)");
    rc |= expect_str("enc lockout target disabled", lbl_p25_enc_lockout(&ctx, b, sizeof(b)),
                     "Lock out encrypted calls [On] (target: Off)");
    dsd_test_scan_labels_configured(NULL);
    rc |= expect_str("data calls unscoped snapshot", lbl_tune_data(&ctx, b, sizeof(b)), "Data calls [Off]");
    rc |= expect_str("enc lockout unscoped snapshot", lbl_p25_enc_lockout(&ctx, b, sizeof(b)),
                     "Lock out encrypted calls [Off]");

    rc |= expect_str("hytera unset", lbl_key_hytera(&ctx, b, sizeof(b)), "Hytera privacy key (hex)...");
    state.H = 0x1234U;
    state.K1 = 0x11U;
    state.hytera_key_segments = 1;
    rc |= expect_str("hytera 40 bit", lbl_key_hytera(&ctx, b, sizeof(b)), "Hytera privacy key (hex)... [40-bit]");
    state.hytera_key_segments = 2;
    state.K2 = 0x22U;
    rc |= expect_str("hytera 128 bit", lbl_key_hytera(&ctx, b, sizeof(b)), "Hytera privacy key (hex)... [128-bit]");
    state.hytera_key_segments = 4;
    state.K3 = 0x33U;
    state.K4 = 0x44U;
    rc |= expect_str("hytera 256 bit", lbl_key_hytera(&ctx, b, sizeof(b)), "Hytera privacy key (hex)... [256-bit]");
    /* A key whose first word is zero is loaded all the same, and the TYT Basic key (-2) beside it hides nothing. */
    state.H = state.K1 = 0U;
    state.tyt_bp = 1;
    state.tyt_bp_key = 0xBEEFU;
    rc |= expect_str("hytera zero first word", lbl_key_hytera(&ctx, b, sizeof(b)),
                     "Hytera privacy key (hex)... [256-bit]");
    /* An all-zero key is a key; three segments are an M17 AES-192 key, no Hytera one. */
    state.hytera_key_segments = 3;
    rc |= expect_str("hytera not an m17 key", lbl_key_hytera(&ctx, b, sizeof(b)), "Hytera privacy key (hex)...");
    state.K2 = state.K3 = state.K4 = 0U;
    state.hytera_key_segments = 1;
    rc |= expect_str("hytera all zero", lbl_key_hytera(&ctx, b, sizeof(b)), "Hytera privacy key (hex)... [40-bit]");
    state.tyt_bp = 0;
    state.tyt_bp_key = 0U;

    /* A talkgroup's key the autoload put in the working key is its call's, not a key the user loaded. */
    const unsigned long long autoloaded[6] = {0x33ULL, 0x33ULL, 0ULL, 0ULL, 0ULL, 0x33ULL};
    state.K = 0x33U;
    state.K1 = state.H = 0x33U;
    state.K2 = state.K3 = state.K4 = 0U;
    state.basic_key_present = 1U;
    state.hytera_key_segments = 1U;
    for (int i = 0; i < 6; i++) {
        state.dmr_tg_autoload.installed[i] = autoloaded[i];
        state.dmr_tg_autoload.baseline[i] = 0ULL;
    }
    state.dmr_tg_autoload.installed_flags[0] = state.dmr_tg_autoload.installed_flags[1] = 1U;
    state.dmr_tg_autoload.baseline_flags[0] = state.dmr_tg_autoload.baseline_flags[1] = 0U;
    state.dmr_tg_autoload.active = 1U;
    rc |= expect_str("hytera autoloaded", lbl_key_hytera(&ctx, b, sizeof(b)), "Hytera privacy key (hex)...");
    DSD_MEMSET(&state.dmr_tg_autoload, 0, sizeof(state.dmr_tg_autoload));

    return rc;
}

static int
test_input_and_audio_labels(void) {
    int rc = 0;
    char b[192];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    rc |= expect_str("source null", lbl_current_input(NULL, b, sizeof(b)), "Source: ?");
    opts.audio_out_type = 0;
    rc |= expect_str("output pulse default", lbl_current_output(&ctx, b, sizeof(b)), "Output: Pulse [default]");
    DSD_SNPRINTF(opts.pa_output_idx, sizeof(opts.pa_output_idx), "%s", "alsa_output.monitor");
    rc |=
        expect_str("output pulse index", lbl_current_output(&ctx, b, sizeof(b)), "Output: Pulse [alsa_output.monitor]");
    opts.audio_out_type = 8;
    DSD_SNPRINTF(opts.udp_hostname, sizeof(opts.udp_hostname), "%s", "239.1.2.3");
    opts.udp_portno = 23456;
    rc |= expect_str("output udp", lbl_current_output(&ctx, b, sizeof(b)), "Output: UDP 239.1.2.3:23456");

    opts.audio_in_type = AUDIO_IN_TCP;
    DSD_SNPRINTF(opts.tcp_hostname, sizeof(opts.tcp_hostname), "%s", "tcp.example");
    opts.tcp_portno = 7355;
    rc |= expect_str("source tcp", lbl_current_input(&ctx, b, sizeof(b)), "Source: TCP tcp.example:7355");
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.udp_in_portno = 7356;
    rc |= expect_str("source udp default addr", lbl_current_input(&ctx, b, sizeof(b)), "Source: UDP 127.0.0.1:7356");
    opts.audio_in_type = AUDIO_IN_WAV;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "capture.wav");
    rc |= expect_str("source file", lbl_current_input(&ctx, b, sizeof(b)), "Source: capture.wav");
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtl_dev_index = 2;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "rtl");
    rc |= expect_str("source rtl", lbl_current_input(&ctx, b, sizeof(b)), "Source: RTL-SDR dev 2");
    /* An RTL-SDR chosen by USB serial names its serial, as an Airspy does. */
    DSD_SNPRINTF(opts.rtl_dev_serial, sizeof(opts.rtl_dev_serial), "%s", "00000001");
    rc |= expect_str("source rtl by serial", lbl_current_input(&ctx, b, sizeof(b)), "Source: RTL-SDR SN 00000001");
    opts.rtl_dev_serial[0] = '\0';
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "soapy:driver=test");
    rc |= expect_str("source soapy", lbl_current_input(&ctx, b, sizeof(b)), "Source: SoapySDR [driver=test]");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "soapy");
    rc |= expect_str("source soapy bare", lbl_current_input(&ctx, b, sizeof(b)), "Source: SoapySDR");
    /* Issue #743 (B5): each radio input by its own kind, where rtl_tcp, Airspy and a replay read "RTL-SDR dev N". */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "rtltcp:radio.example:1234");
    DSD_SNPRINTF(opts.rtltcp_hostname, sizeof(opts.rtltcp_hostname), "%s", "radio.example");
    opts.rtltcp_portno = 1234;
    rc |= expect_str("source rtl_tcp", lbl_current_input(&ctx, b, sizeof(b)), "Source: rtl_tcp radio.example:1234");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "airspy");
    rc |= expect_str("source airspy", lbl_current_input(&ctx, b, sizeof(b)), "Source: Airspy");
    DSD_SNPRINTF(opts.airspy_info.serial, sizeof(opts.airspy_info.serial), "%s", "0123456789abcdef");
    rc |= expect_str("source airspy serial", lbl_current_input(&ctx, b, sizeof(b)), "Source: Airspy 0123456789abcdef");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:/data/captures/capture.iq.json");
    rc |= expect_str("source replay", lbl_current_input(&ctx, b, sizeof(b)), "Source: I/Q replay capture.iq.json");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqtcp:127.0.0.1:1234:240000:cs16:851012500");
    rc |= expect_str("source stream tcp", lbl_current_input(&ctx, b, sizeof(b)),
                     "Source: I/Q stream 127.0.0.1:1234 (cs16, 240 kHz)");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqudp:0.0.0.0:7355:48254:cf32");
    rc |= expect_str("source stream udp", lbl_current_input(&ctx, b, sizeof(b)),
                     "Source: I/Q stream UDP :7355 (cf32, 48.254 kHz)");
    /* Issue #947: the IF audio input by its sound card and IF, the lane it reads; after the mono fallback, mono. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "ifaudio:851012500:Receiver");
    dsd_real_if_settings_default(&opts.real_if);
    opts.real_if.lane = DSD_REAL_IF_SETTINGS_LANE_RIGHT;
    g_if_audio_channels = 2;
    rc |= expect_str("source if audio", lbl_current_input(&ctx, b, sizeof(b)),
                     "Source: IF audio Receiver (12 kHz IF, 48 kHz, right)");
    g_if_audio_channels = 1;
    rc |= expect_str("source if audio mono", lbl_current_input(&ctx, b, sizeof(b)),
                     "Source: IF audio Receiver (12 kHz IF, 48 kHz, mono)");
    g_if_audio_channels = 0;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqudp:192.0.2.20:7355:1152000:cu8");
    rc |= expect_str("source stream udp bound", lbl_current_input(&ctx, b, sizeof(b)),
                     "Source: I/Q stream UDP 192.0.2.20:7355 (cu8, 1152 kHz)");
    /* A label too narrow for the host cuts the host, so the samples after it stay. */
    char narrow[48];
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s",
                 "iqtcp:a-sending-program-host-with-a-long-name.example:1234:240000:cs16");
    rc |= expect_str("source stream long host", lbl_current_input(&ctx, narrow, sizeof(narrow)),
                     "Source: I/Q stream a-sending... (cs16, 240 kHz)");

    /* Input > Switch source's radio row names the input it opens: an RTL-SDR plainly, a remembered stream or rtl_tcp
       server by its kind. */
    opts.audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "pulse");
    opts.radio_in_dev[0] = '\0';
    rc |= expect_str("switch row with no context", lbl_src_rtl(NULL, b, sizeof(b)), "RTL-SDR");
    rc |= expect_str("radio submenu with no context", lbl_input_rtl(NULL, b, sizeof(b)), "RTL-SDR");
    rc |= expect_str("switch row rtl", lbl_src_rtl(&ctx, b, sizeof(b)), "RTL-SDR");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof(opts.radio_in_dev), "%s", "rtl:1:851.0125M");
    rc |= expect_str("switch row remembered rtl", lbl_src_rtl(&ctx, b, sizeof(b)), "RTL-SDR");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof(opts.radio_in_dev), "%s", "iqtcp:127.0.0.1:1234:240000:cs16");
    rc |= expect_str("switch row remembered stream", lbl_src_rtl(&ctx, b, sizeof(b)),
                     "I/Q stream 127.0.0.1:1234 (cs16, 240 kHz)");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof(opts.radio_in_dev), "%s", "rtltcp:radio.example:1235:851.0125M");
    rc |= expect_str("switch row remembered rtl_tcp", lbl_src_rtl(&ctx, b, sizeof(b)), "rtl_tcp radio.example:1235");
    DSD_SNPRINTF(opts.radio_in_dev, sizeof(opts.radio_in_dev), "%s", "airspy");
    rc |= expect_str("switch row skips a remembered airspy", lbl_src_rtl(&ctx, b, sizeof(b)), "RTL-SDR");
    opts.radio_in_dev[0] = '\0';

    /* Input's radio submenu is named for the input it sets up. */
    opts.audio_in_type = AUDIO_IN_RTL;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "rtl:0:851.0125M");
    rc |= expect_str("radio submenu rtl", lbl_input_rtl(&ctx, b, sizeof(b)), "RTL-SDR");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "rtltcp:radio.example:1234");
    rc |= expect_str("radio submenu rtl_tcp", lbl_input_rtl(&ctx, b, sizeof(b)), "RTL-SDR");
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqtcp:127.0.0.1:1234:240000:cs16");
    rc |= expect_str("radio submenu stream", lbl_input_rtl(&ctx, b, sizeof(b)), "I/Q stream");
    rc |= expect_int("rigctl connect hidden on a stream", rigctl_connect_offered(&ctx), 0);
    rc |= expect_int("rigctl setmod hidden on a stream", rigctl_setmod_offered(&ctx), 0);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqudp:0.0.0.0:7355:48000:cu8");
    rc |= expect_int("rigctl connect hidden on a UDP stream", rigctl_connect_offered(&ctx), 0);
    rc |= expect_int("rigctl setmod hidden on a UDP stream", rigctl_setmod_offered(&ctx), 0);
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:capture.iq.json");
    rc |= expect_str("radio submenu replay", lbl_input_rtl(&ctx, b, sizeof(b)), "I/Q replay");
    rc |= expect_int("rigctl connect hidden on a replay", rigctl_connect_offered(&ctx), 0);
    rc |= expect_int("rigctl setmod kept on a replay", rigctl_setmod_offered(&ctx), 1);
    opts.audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "pulse");
    rc |= expect_int("rigctl connect kept on audio input", rigctl_connect_offered(&ctx), 1);
    rc |= expect_int("rigctl setmod kept on audio input", rigctl_setmod_offered(&ctx), 1);
    rc |= expect_int("rigctl rows with no context", rigctl_connect_offered(NULL) && rigctl_setmod_offered(NULL), 1);
    opts.audio_in_type = AUDIO_IN_PULSE;
    rc |= expect_str("source pulse", lbl_current_input(&ctx, b, sizeof(b)), "Source: Pulse");
    opts.audio_in_type = AUDIO_IN_STDIN;
    rc |= expect_str("source stdin", lbl_current_input(&ctx, b, sizeof(b)), "Source: STDIN");

    opts.audio_out = 0;
    rc |= expect_str("output muted", lbl_out_mute(&ctx, b, sizeof(b)), "Mute [On]");
    opts.audio_out = 1;
    rc |= expect_str("output unmuted", lbl_out_mute(&ctx, b, sizeof(b)), "Mute [Off]");
    opts.monitor_input_audio = 1;
    rc |= expect_str("monitor on", lbl_monitor(&ctx, b, sizeof(b)), "Source audio monitor [On]");
    opts.input_volume_multiplier = 0;
    rc |=
        expect_str("input volume clamps display minimum", lbl_input_volume(&ctx, b, sizeof(b)), "Input volume... [1X]");
    opts.input_volume_multiplier = 4;
    rc |= expect_str("input volume", lbl_input_volume(&ctx, b, sizeof(b)), "Input volume... [4X]");
    opts.input_warn_db = -33.5;
    rc |= expect_str("input warn from opts", lbl_input_warn(&ctx, b, sizeof(b)), "Low-input warning... [-33.5 dBFS]");
    g_env_double_has_value = 1;
    g_env_double_value = -22.25;
    rc |= expect_str("input warn from env default path", lbl_input_warn(NULL, b, sizeof(b)),
                     "Low-input warning... [-22.2 dBFS]");

    opts.audio_gain = 0.0f;
    opts.audio_gainA = 50.0f;
    rc |= expect_str("digital gain auto", lbl_gain_dig(&ctx, b, sizeof(b)), "Digital gain... [auto]");
    opts.audio_gain = 12.0f;
    rc |= expect_str("digital gain set", lbl_gain_dig(&ctx, b, sizeof(b)), "Digital gain... [x12]");
    rc |= expect_str("analog gain", lbl_gain_ana(&ctx, b, sizeof(b)), "Analog gain... [50]");
    /* B5/B6 (issue #518 voice level): the label shows the setting as set, fractions kept (it used to print (int)g, so
       -g 0.5 read [0]); NaN, which no surface accepts any more, reads auto instead of an undefined (int) cast. */
    opts.audio_gain = 0.5f;
    rc |= expect_str("digital gain fraction", lbl_gain_dig(&ctx, b, sizeof(b)), "Digital gain... [x0.5]");
    opts.audio_gain = 0.001f;
    rc |= expect_str("digital gain minimum", lbl_gain_dig(&ctx, b, sizeof(b)), "Digital gain... [x0.001]");
    opts.audio_gain = 0.0011f;
    rc |= expect_str("digital gain near the minimum", lbl_gain_dig(&ctx, b, sizeof(b)), "Digital gain... [x0.0011]");
    opts.audio_gain = 50.0f;
    rc |= expect_str("digital gain maximum", lbl_gain_dig(&ctx, b, sizeof(b)), "Digital gain... [x50]");
    opts.audio_gain = NAN;
    rc |= expect_str("digital gain NaN reads auto", lbl_gain_dig(&ctx, b, sizeof(b)), "Digital gain... [auto]");
    opts.audio_gain = 12.0f;
    opts.audio_gainA = 37.5f;
    rc |= expect_str("analog gain fraction", lbl_gain_ana(&ctx, b, sizeof(b)), "Analog gain... [37.5]");
    opts.audio_gainA = 50.0f;
    /* 0 is auto, the analog AGC (the default since issue #518). */
    opts.audio_gainA = 0.0f;
    rc |= expect_str("analog gain auto", lbl_gain_ana(&ctx, b, sizeof(b)), "Analog gain... [auto]");
    opts.audio_gainA = 50.0f;

    /* The label reads the snapshot's context pointer without following it: the decoder frees the context a reconnect
       or a switch replaces (issue #634). A disconnected input has none. */
    opts.audio_in_type = AUDIO_IN_TCP;
    opts.tcp_in_ctx = (tcp_input_ctx*)0x1;
    rc |= expect_str("tcp on", lbl_tcp(&ctx, b, sizeof(b)), "TCP audio: tcp.example:7355 [On]");
    opts.tcp_in_ctx = NULL;
    rc |= expect_str("tcp off", lbl_tcp(&ctx, b, sizeof(b)), "TCP audio: tcp.example:7355 [Off]");
    opts.tcp_hostname[0] = '\0';
    rc |= expect_str("tcp unconfigured", lbl_tcp(&ctx, b, sizeof(b)), "TCP audio... [Off]");

    g_cfg.deemph_mode = DSD_NEO_DEEMPH_NFM;
    rc |= expect_str("deemphasis nfm", lbl_deemph(NULL, b, sizeof(b)), "Deemphasis [NFM]");
    rc |= expect_str("audio lpf off", lbl_audio_lpf(NULL, b, sizeof(b)), "Audio low-pass... [Off]");
    g_cfg.audio_lpf_is_set = 1;
    g_cfg.audio_lpf_cutoff_hz = 4200;
    rc |= expect_str("audio lpf set", lbl_audio_lpf(NULL, b, sizeof(b)), "Audio low-pass... [4200 Hz]");

    opts.call_alert = 0;
    opts.call_alert_events = DSD_CALL_ALERT_EVENT_ALL;
    rc |= expect_str("call alert off", lbl_call_alert(&ctx, b, sizeof(b)), "Call alert beep [Off]");
    rc |= expect_str("call alert events off when disabled", lbl_call_alert_events(&ctx, b, sizeof(b)),
                     "Alert on... [Off]");
    opts.call_alert = 1;
    opts.call_alert_events = 0;
    rc |= expect_str("call alert zero mask defaults to all", lbl_call_alert_events(&ctx, b, sizeof(b)),
                     "Alert on... [All]");
    opts.call_alert_events = DSD_CALL_ALERT_EVENT_VOICE_START | DSD_CALL_ALERT_EVENT_DATA;
    rc |= expect_str("call alert start data", lbl_call_alert_events(&ctx, b, sizeof(b)), "Alert on... [Start+Data]");

    /* Input > Squelch names the configured setting it edits (issue #518 follow-up), on audio input as on a radio input
       (issue #628). */
    dsd_scan_settings configured = {0};
    opts.audio_in_type = AUDIO_IN_UDP;
    opts.rtl_squelch_level = 0.0;
    rc |= expect_str("squelch off", lbl_input_sql(&ctx, b, sizeof(b)), "Squelch... [off]");
    opts.rtl_squelch_level = dsd_squelch_level_from_sql(-60.0);
    rc |= expect_str("squelch level", lbl_input_sql(&ctx, b, sizeof(b)), "Squelch... [-60.0 dB]");
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 10;
    rc |= expect_str("squelch auto", lbl_input_sql(&ctx, b, sizeof(b)), "Squelch... [auto +10 dB]");
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_NOISE;
    opts.rtl_squelch_margin_db = 14;
    rc |= expect_str("squelch noise", lbl_input_sql(&ctx, b, sizeof(b)), "Squelch... [noise +14 dB]");
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_AUTO;
    opts.rtl_squelch_margin_db = 10;
    /* Under a scan row, the default beneath it. */
    configured.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    configured.rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    dsd_test_scan_labels_configured(&configured);
    rc |= expect_str("squelch under a row", lbl_input_sql(&ctx, b, sizeof(b)), "Squelch... [-80.0 dB]");
    dsd_test_scan_labels_configured(NULL);
    opts.rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    rc |= expect_str("squelch null ctx", lbl_input_sql(NULL, b, sizeof(b)), "Squelch... [off]");

    return rc;
}

/*
 * Input > NFM bandwidth... and AM bandwidth... (issues #524, #525) name the configured width they edit, a setting
 * rather than a reading: an explicit width as set, the unset default as "default" (the status line shows what that
 * gives), and under a live scan scope the configured width beneath a row's own (issue #526). In every build, and on
 * audio input with a rigctl peer (-U), where the width is the passband the peer is asked for (issue #621): the rows say
 * so, and an unset NFM width reads as what stands in for it, -B or the peer's own passband.
 */
static int
test_input_width_labels(void) {
    int rc = 0;
    char b[160];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    /* A radio input: the channel filter. */
    opts.audio_in_type = AUDIO_IN_RTL;
    rc |= expect_str("nfm bandwidth default", lbl_input_nfm_bw(&ctx, b, sizeof(b)), "NFM bandwidth... [default]");
    opts.analog_nfm_bandwidth_hz = 12500;
    rc |= expect_str("nfm bandwidth explicit", lbl_input_nfm_bw(&ctx, b, sizeof(b)), "NFM bandwidth... [12.5 kHz]");
    opts.analog_nfm_bandwidth_hz = 16000;
    rc |= expect_str("nfm bandwidth explicit default value", lbl_input_nfm_bw(&ctx, b, sizeof(b)),
                     "NFM bandwidth... [16 kHz]");
    opts.analog_nfm_bandwidth_hz = 11250;
    rc |= expect_str("nfm bandwidth 11.25", lbl_input_nfm_bw(&ctx, b, sizeof(b)), "NFM bandwidth... [11.25 kHz]");
    /* Under an nfm scan row with its own width, dsd_opts holds the row's 12.5 kHz; the row names the configured width,
       the one it edits. */
    dsd_scan_settings configured = {0};
    configured.analog_nfm_bandwidth_hz = 20000;
    dsd_test_scan_labels_configured(&configured);
    opts.analog_nfm_bandwidth_hz = 12500;
    rc |= expect_str("nfm bandwidth under a width row", lbl_input_nfm_bw(&ctx, b, sizeof(b)),
                     "NFM bandwidth... [20 kHz]");
    dsd_test_scan_labels_configured(NULL);
    opts.analog_nfm_bandwidth_hz = 0;
    rc |= expect_str("am bandwidth default", lbl_input_am_bw(&ctx, b, sizeof(b)), "AM bandwidth... [default]");
    opts.analog_am_bandwidth_hz = 12500;
    rc |= expect_str("am bandwidth explicit", lbl_input_am_bw(&ctx, b, sizeof(b)), "AM bandwidth... [12.5 kHz]");
    configured.analog_nfm_bandwidth_hz = 0;
    configured.analog_am_bandwidth_hz = 8000;
    dsd_test_scan_labels_configured(&configured);
    rc |= expect_str("am bandwidth under a scan row", lbl_input_am_bw(&ctx, b, sizeof(b)), "AM bandwidth... [8 kHz]");
    dsd_test_scan_labels_configured(NULL);
    opts.analog_am_bandwidth_hz = 0;
    rc |= expect_str("nfm bandwidth null ctx", lbl_input_nfm_bw(NULL, b, sizeof(b)), "NFM bandwidth... [default]");
    rc |= expect_str("am bandwidth null ctx", lbl_input_am_bw(NULL, b, sizeof(b)), "AM bandwidth... [default]");

    /* A radio input with a live rigctl peer: the peer only follows the frequency, so the rows stay the channel filter,
       and -B stands in for nothing. */
    opts.use_rigctl = 1;
    opts.rigctl_sockfd = (dsd_socket_t)5;
    opts.setmod_bw = 12500;
    rc |= expect_str("nfm bandwidth on a radio with a peer", lbl_input_nfm_bw(&ctx, b, sizeof(b)),
                     "NFM bandwidth... [default]");
    rc |= expect_str("am bandwidth on a radio with a peer", lbl_input_am_bw(&ctx, b, sizeof(b)),
                     "AM bandwidth... [default]");

    /* Audio input with a rigctl peer: the passband the peer is asked for; -B stands in for an unset NFM width. */
    opts.audio_in_type = AUDIO_IN_UDP;
    rc |= expect_str("nfm passband -B", lbl_input_nfm_bw(&ctx, b, sizeof(b)), "NFM passband... [-B 12.5 kHz]");
    opts.setmod_bw = 0;
    rc |= expect_str("nfm passband peer's own", lbl_input_nfm_bw(&ctx, b, sizeof(b)), "NFM passband... [peer's own]");
    opts.analog_nfm_bandwidth_hz = 12500;
    rc |= expect_str("nfm passband explicit", lbl_input_nfm_bw(&ctx, b, sizeof(b)), "NFM passband... [12.5 kHz]");
    opts.analog_nfm_bandwidth_hz = 0;
    opts.setmod_bw = 12500;
    rc |= expect_str("am passband default", lbl_input_am_bw(&ctx, b, sizeof(b)), "AM passband... [default]");
    opts.analog_am_bandwidth_hz = 8000;
    rc |= expect_str("am passband explicit", lbl_input_am_bw(&ctx, b, sizeof(b)), "AM passband... [8 kHz]");
    opts.analog_am_bandwidth_hz = 0;
    /* Audio input without a live peer edits nothing the session uses: the rows keep the plain wording. */
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;
    rc |= expect_str("nfm bandwidth peer gone", lbl_input_nfm_bw(&ctx, b, sizeof(b)), "NFM bandwidth... [default]");
    opts.rigctl_sockfd = (dsd_socket_t)5;
    opts.use_rigctl = 0;
    rc |= expect_str("nfm bandwidth rigctl off", lbl_input_nfm_bw(&ctx, b, sizeof(b)), "NFM bandwidth... [default]");
    return rc;
}

/*
 * Audio > Tone filter... reads the policy the configuration sets, from the shared app-control view the Call Info line
 * and the Qt monitor read: "off", or the mode and its list, and while a scan row's own policy is on air that policy
 * with the configured one it shadows, "(row; default X)". A long list's overflow mark is ASCII here, as every menu
 * label is. It reads the frame's snapshot pair, the pair its picker opens on (issue #672, B9).
 */
static int
test_tone_filter_label(void) {
    int rc = 0;
    char b[192];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_OFF, NULL);
    rc |= expect_str("tone filter off", lbl_tone_filter(&ctx, b, sizeof(b)), "Tone filter... [off]");
    dsd_tone_set set;
    DSD_MEMSET(&set, 0, sizeof(set));
    (void)dsd_tone_set_parse("D023N/100", &set, NULL, 0);
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_ALLOW, &set);
    rc |= expect_str("tone filter allow", lbl_tone_filter(&ctx, b, sizeof(b)), "Tone filter... [allow 100.0 Hz/D023N]");
    /* Off keeps its list, and reads off. */
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_OFF, &set);
    rc |= expect_str("tone filter off with a list", lbl_tone_filter(&ctx, b, sizeof(b)), "Tone filter... [off]");

    /* An nfm row with its own policy on air: dsd_opts holds the row's, the configured view the default. */
    dsd_scan_settings configured = {0};
    configured.analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    configured.analog_tone_set = set;
    dsd_test_scan_labels_configured(&configured);
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_TONE;
    row.tone_filter = DSD_TONE_FILTER_BLOCK;
    (void)dsd_tone_set_parse("67.0", &row.tone_set, NULL, 0);
    dsd_test_scan_labels_row_options(&row);
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_BLOCK, &row.tone_set);
    rc |= expect_str("tone filter under a row", lbl_tone_filter(&ctx, b, sizeof(b)),
                     "Tone filter... [block 67.0 Hz (row; default allow 100.0 Hz/D023N)]");
    dsd_test_scan_labels_row_options(NULL);
    dsd_test_scan_labels_configured(NULL);

    /* A long list says how much it left out, in ASCII. */
    (void)dsd_tone_set_parse("67/69.3/71.9/74.4/77/79.7/82.5/85.4/88.5/91.5/94.8/97.4/100/103.5/D023/D025/D026", &set,
                             NULL, 0);
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_BLOCK, &set);
    const char* label = lbl_tone_filter(&ctx, b, sizeof(b));
    rc |= expect_int("tone filter long list",
                     strncmp(label, "Tone filter... [block 67.0 Hz/69.3 Hz/", 38) == 0 && strstr(label, "...+") != NULL
                         && strstr(label, "\xE2\x80\xA6") == NULL && label[strlen(label) - 1U] == ']',
                     1);
    dsd_test_scan_labels_tone_policy(DSD_TONE_FILTER_OFF, NULL);

    rc |= expect_str("tone filter without a context", lbl_tone_filter(NULL, b, sizeof(b)), "Tone filter... [off]");
    return rc;
}

static int
test_recording_labels(void) {
    int rc = 0;
    char b[192];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    rc |= expect_str("record symbols off", lbl_sym_save(&ctx, b, sizeof(b)), "Record symbols... [Off]");
    rc |= expect_str("stop recording off", lbl_stop_symbol_capture(&ctx, b, sizeof(b)), "Stop recording [Off]");
    opts.symbol_out_f = (FILE*)0x1;
    DSD_SNPRINTF(opts.symbol_out_file, sizeof(opts.symbol_out_file), "%s", "symbols.bin");
    rc |= expect_str("record symbols on", lbl_sym_save(&ctx, b, sizeof(b)), "Record symbols... [symbols.bin]");
    rc |= expect_str("stop recording on", lbl_stop_symbol_capture(&ctx, b, sizeof(b)), "Stop recording [symbols.bin]");

    rc |= expect_str("per call wav off", lbl_per_call_wav(&ctx, b, sizeof(b)), "Per-call WAV [Off]");
    opts.dmr_stereo_wav = 1;
    opts.wav_out_f = (SNDFILE*)0x1;
    rc |= expect_str("per call wav on", lbl_per_call_wav(&ctx, b, sizeof(b)), "Per-call WAV [On]");
    /* The label is the mode the toggle reads (issue #708): on while a slot whose open failed waits to reopen, off with a
       handle the mode does not cover. */
    opts.wav_out_f = NULL;
    rc |= expect_str("per call wav on with no file open", lbl_per_call_wav(&ctx, b, sizeof(b)), "Per-call WAV [On]");
    opts.dmr_stereo_wav = 0;
    opts.wav_out_f = (SNDFILE*)0x1;
    rc |= expect_str("per call wav off with a handle", lbl_per_call_wav(&ctx, b, sizeof(b)), "Per-call WAV [Off]");
    opts.dmr_stereo_wav = 1;

    /* The analog pause hold (issues #756 and #667): 200 ms or less is off, whatever value is stored. */
    rc |= expect_str("analog pause hold null ctx", lbl_analog_record_max_gap(NULL, b, sizeof(b)),
                     "Analog pause hold... [Off]");
    const int k_gap_off[] = {0, 150, 200};
    for (size_t i = 0; i < sizeof k_gap_off / sizeof k_gap_off[0]; i++) {
        opts.analog_record_max_gap_ms = k_gap_off[i];
        rc |= expect_str("analog pause hold off", lbl_analog_record_max_gap(&ctx, b, sizeof(b)),
                         "Analog pause hold... [Off]");
    }
    opts.analog_record_max_gap_ms = 201;
    rc |= expect_str("analog pause hold just on", lbl_analog_record_max_gap(&ctx, b, sizeof(b)),
                     "Analog pause hold... [201 ms]");
    opts.analog_record_max_gap_ms = 10000;
    rc |= expect_str("analog pause hold max", lbl_analog_record_max_gap(&ctx, b, sizeof(b)),
                     "Analog pause hold... [10000 ms]");
    opts.analog_record_max_gap_ms = 200;

    /* The NFM pre-roll (issue #668): Off at 0 only, any other value as stored. */
    rc |= expect_str("nfm pre-roll null ctx", lbl_analog_record_preroll(NULL, b, sizeof(b)), "NFM pre-roll... [Off]");
    opts.analog_record_preroll_ms = 0;
    rc |= expect_str("nfm pre-roll off", lbl_analog_record_preroll(&ctx, b, sizeof(b)), "NFM pre-roll... [Off]");
    opts.analog_record_preroll_ms = 1;
    rc |= expect_str("nfm pre-roll just on", lbl_analog_record_preroll(&ctx, b, sizeof(b)), "NFM pre-roll... [1 ms]");
    opts.analog_record_preroll_ms = 200;
    rc |= expect_str("nfm pre-roll 200", lbl_analog_record_preroll(&ctx, b, sizeof(b)), "NFM pre-roll... [200 ms]");
    opts.analog_record_preroll_ms = 1000;
    rc |= expect_str("nfm pre-roll max", lbl_analog_record_preroll(&ctx, b, sizeof(b)), "NFM pre-roll... [1000 ms]");
    opts.analog_record_preroll_ms = 0;

    rc |= expect_str("stop replay off", lbl_stop_symbol_playback(&ctx, b, sizeof(b)), "Stop replay [Off]");
    opts.symbolfile = (FILE*)0x2;
    opts.audio_in_type = AUDIO_IN_SYMBOL_BIN;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "last.bin");
    rc |= expect_str("stop replay on", lbl_stop_symbol_playback(&ctx, b, sizeof(b)), "Stop replay [last.bin]");
    /* A WAV file is a playback the row stops too (issue #634). */
    opts.symbolfile = NULL;
    opts.audio_in_type = AUDIO_IN_WAV;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "voice.wav");
    rc |= expect_str("stop replay on a wav", lbl_stop_symbol_playback(&ctx, b, sizeof(b)), "Stop replay [voice.wav]");
    opts.audio_in_type = AUDIO_IN_PULSE;
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "pulse");
    rc |= expect_str("stop replay off on pulse", lbl_stop_symbol_playback(&ctx, b, sizeof(b)), "Stop replay [Off]");
    /* Replay last names the last capture closed, not the input: a file that exists by the input's name is no
       capture (issue #634). */
    g_stat_path_rc = 0;
    rc |= expect_str("replay last none", lbl_replay_last(&ctx, b, sizeof(b)), "Replay last capture [none]");
    DSD_SNPRINTF(opts.symbol_capture_last, sizeof(opts.symbol_capture_last), "%s", "last.bin");
    rc |= expect_str("replay last available", lbl_replay_last(&ctx, b, sizeof(b)), "Replay last capture [last.bin]");
    g_stat_path_rc = -1;
    opts.symbol_capture_last[0] = '\0';

    rc |= expect_str("event log off", lbl_event_log(&ctx, b, sizeof(b)), "Event log file... [off]");
    DSD_SNPRINTF(opts.event_out_file, sizeof(opts.event_out_file), "%s", "events.log");
    rc |= expect_str("event log set", lbl_event_log(&ctx, b, sizeof(b)), "Event log file... [events.log]");
    opts.payload = 0;
    rc |= expect_str("payload off", lbl_toggle_payload(&ctx, b, sizeof(b)), "Payload logging to console [Off]");

    rc |= expect_str("lrrp off", lbl_lrrp_current(&ctx, b, sizeof(b)), "LRRP output: off");
    opts.lrrp_file_output = 1;
    DSD_SNPRINTF(opts.lrrp_out_file, sizeof(opts.lrrp_out_file), "%s", "lrrp.log");
    rc |= expect_str("lrrp on", lbl_lrrp_current(&ctx, b, sizeof(b)), "LRRP output: lrrp.log");

    return rc;
}

static int
test_display_and_advanced_labels(void) {
    int rc = 0;
    char b[192];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    opts.frontend_display.show_p25_metrics = 1;
    opts.frontend_display.show_p25_group_affiliations = 1;
    opts.frontend_display.show_channels = 1;
    rc |= expect_str("p25 metrics on", lbl_ui_p25_metrics(&ctx, b, sizeof(b)), "P25 metrics [On]");
    rc |= expect_str("p25 affiliations off", lbl_ui_p25_affil(&ctx, b, sizeof(b)), "P25 affiliations [Off]");
    rc |= expect_str("p25 group affiliation on", lbl_ui_p25_ga(&ctx, b, sizeof(b)), "P25 group affiliation [On]");
    rc |= expect_str("p25 neighbors off", lbl_ui_p25_neighbors(&ctx, b, sizeof(b)), "P25 neighbors [Off]");
    rc |= expect_str("p25 iden off", lbl_ui_p25_iden(&ctx, b, sizeof(b)), "P25 IDEN plan [Off]");
    rc |= expect_str("p25 cc candidates off", lbl_ui_p25_ccc(&ctx, b, sizeof(b)), "P25 CC candidates [Off]");
    rc |= expect_str("p25 callsign off", lbl_ui_p25_callsign(&ctx, b, sizeof(b)), "P25 callsign decode [Off]");
    rc |= expect_str("channels on", lbl_ui_channels(&ctx, b, sizeof(b)), "Channels [On]");
    rc |= expect_str("unit activity off", lbl_ui_unit_activity(&ctx, b, sizeof(b)), "Unit activity [Off]");
    opts.frontend_display.show_unit_activity = 1;
    rc |= expect_str("unit activity on", lbl_ui_unit_activity(&ctx, b, sizeof(b)), "Unit activity [On]");
    rc |= expect_str("compact view off", lbl_ui_compact(&ctx, b, sizeof(b)), "Compact view [Off]");
    opts.frontend_terminal_display.terminal_compact = 1;
    rc |= expect_str("compact view on", lbl_ui_compact(&ctx, b, sizeof(b)), "Compact view [On]");
    rc |= expect_str("mouse wheel off", lbl_ui_mouse_wheel(&ctx, b, sizeof(b)), "Mouse wheel steps channels [Off]");
    opts.frontend_terminal_display.mouse_wheel = 1;
    rc |= expect_str("mouse wheel on", lbl_ui_mouse_wheel(&ctx, b, sizeof(b)), "Mouse wheel steps channels [On]");

    opts.frontend_display.constellation = 1;
    opts.frontend_display.const_norm_mode = 0;
    opts.frontend_display.eye_view = 1;
    opts.frontend_terminal_display.eye_unicode = 1;
    opts.frontend_terminal_display.eye_color = 0;
    opts.frontend_display.fsk_hist_view = 0;
    opts.frontend_display.spectrum_view = 1;
    rc |= expect_str("constellation on", lbl_vis_const(&ctx, b, sizeof(b)), "Constellation [On]");
    /* Two named modes, not on/off: 0 is radial p99 and is still normalizing. */
    rc |= expect_str("constellation norm radial", lbl_vis_const_norm(&ctx, b, sizeof(b)),
                     "Constellation normalization [Radial]");
    opts.frontend_display.const_norm_mode = 1;
    rc |= expect_str("constellation norm unit", lbl_vis_const_norm(&ctx, b, sizeof(b)),
                     "Constellation normalization [Unit circle]");
    opts.frontend_display.const_norm_mode = 0;
    rc |= expect_str("eye on", lbl_vis_eye(&ctx, b, sizeof(b)), "Eye diagram [On]");
    rc |= expect_str("eye unicode on", lbl_vis_eye_unicode(&ctx, b, sizeof(b)), "Eye diagram Unicode [On]");
    rc |= expect_str("eye color off", lbl_vis_eye_color(&ctx, b, sizeof(b)), "Eye diagram color [Off]");
    rc |= expect_str("fsk hist off", lbl_vis_fsk(&ctx, b, sizeof(b)), "FSK histogram [Off]");
    rc |= expect_str("spectrum on", lbl_vis_spectrum(&ctx, b, sizeof(b)), "Spectrum analyzer [On]");

    g_history_mode = 0;
    rc |= expect_str("history mode off", lbl_history_mode(&ctx, b, sizeof(b)), "Mode [Off]");
    g_history_mode = 1;
    rc |= expect_str("history mode short", lbl_history_mode(&ctx, b, sizeof(b)), "Mode [Short]");
    g_history_mode = 2;
    rc |= expect_str("history mode long", lbl_history_mode(&ctx, b, sizeof(b)), "Mode [Long]");
    state.eh_slot = 0;
    rc |= expect_str("history slot 1", lbl_history_slot(&ctx, b, sizeof(b)), "Slot [1]");
    state.eh_slot = 1;
    rc |= expect_str("history slot 2", lbl_history_slot(&ctx, b, sizeof(b)), "Slot [2]");
    /* The third state is the startup default, and used to read exactly like slot 1. */
    state.eh_slot = 2;
    rc |= expect_str("history slot both", lbl_history_slot(&ctx, b, sizeof(b)), "Slot [1+2]");

    /* Issue #1037: the auto-PPM rows show what the controller uses (the published runtime config), never the raw
       variable, in text that reads back as the same value. */
    g_env_double_has_value = 1;
    /* Issue #1037 (gate r12): the SNR label reads the published threshold, the 6 dB default when the runtime publishes
       none (an override the runtime refused reads 0 from the environment). */
    g_env_double_value = 0.0;
    g_cfg.auto_ppm_snr_db_is_set = 0;
    g_cfg.auto_ppm_snr_db = 6.0;
    rc |= expect_str("auto ppm snr unpublished", lbl_auto_ppm_snr(NULL, b, sizeof(b)),
                     "Auto-PPM SNR threshold... [6 dB]");
    g_cfg.auto_ppm_snr_db_is_set = 1;
    g_cfg.auto_ppm_snr_db = 22.25;
    rc |= expect_str("auto ppm snr published", lbl_auto_ppm_snr(NULL, b, sizeof(b)),
                     "Auto-PPM SNR threshold... [22.25 dB]");
    g_cfg.auto_ppm_snr_db_is_set = 0;
    g_env_double_value = 50.0; /* the raw variable: not what the rows show */
    g_cfg.auto_ppm_snr_db = 6.0;
    g_cfg.auto_ppm_pwr_db = -80.0;
    g_cfg.auto_ppm_zerolock_ppm = 0.6;
    g_cfg.auto_ppm_zerolock_hz = 60;
    rc |= expect_str("auto ppm snr default", lbl_auto_ppm_snr(NULL, b, sizeof(b)), "Auto-PPM SNR threshold... [6 dB]");
    rc |=
        expect_str("auto ppm pwr default", lbl_auto_ppm_pwr(NULL, b, sizeof(b)), "Auto-PPM minimum power... [-80 dB]");
    rc |= expect_str("auto ppm zeroppm default", lbl_auto_ppm_zeroppm(NULL, b, sizeof(b)),
                     "Auto-PPM zero-lock PPM... [0.6]");
    rc |=
        expect_str("auto ppm zerohz default", lbl_auto_ppm_zerohz(NULL, b, sizeof(b)), "Auto-PPM zero-lock Hz... [60]");
    g_cfg.auto_ppm_snr_db = 12.345678901234567;
    g_cfg.auto_ppm_pwr_db = -22.25;
    g_cfg.auto_ppm_zerolock_ppm = 0.75;
    g_cfg.auto_ppm_zerolock_hz = 125;
    rc |= expect_str("auto ppm snr", lbl_auto_ppm_snr(NULL, b, sizeof(b)),
                     "Auto-PPM SNR threshold... [12.345678901234567 dB]");
    rc |= expect_str("auto ppm pwr", lbl_auto_ppm_pwr(NULL, b, sizeof(b)), "Auto-PPM minimum power... [-22.25 dB]");
    rc |= expect_str("auto ppm zeroppm", lbl_auto_ppm_zeroppm(NULL, b, sizeof(b)), "Auto-PPM zero-lock PPM... [0.75]");
    rc |= expect_str("auto ppm zerohz", lbl_auto_ppm_zerohz(NULL, b, sizeof(b)), "Auto-PPM zero-lock Hz... [125]");
    /* A zero reads without a sign (issue #669): the runtime takes -0 for the minimum power. Small values keep their
       digits rather than rounding to a zero they are not. */
    g_cfg.auto_ppm_pwr_db = -0.0;
    rc |= expect_str("auto ppm pwr -0", lbl_auto_ppm_pwr(NULL, b, sizeof(b)), "Auto-PPM minimum power... [0 dB]");
    g_cfg.auto_ppm_pwr_db = -0.04;
    rc |=
        expect_str("auto ppm pwr small", lbl_auto_ppm_pwr(NULL, b, sizeof(b)), "Auto-PPM minimum power... [-0.04 dB]");
    g_cfg_valid = 0;
    rc |=
        expect_str("auto ppm snr no config", lbl_auto_ppm_snr(NULL, b, sizeof(b)), "Auto-PPM SNR threshold... [6 dB]");
    rc |= expect_str("auto ppm zerohz no config", lbl_auto_ppm_zerohz(NULL, b, sizeof(b)),
                     "Auto-PPM zero-lock Hz... [60]");
    g_cfg_valid = 1;
    g_env_double_value = -0.04;
    /* A zero SNR reads without a sign too (the environment takes -0 inside 0..60). */
    g_cfg.auto_ppm_snr_db = -0.0;
    rc |= expect_str("auto ppm snr -0", lbl_auto_ppm_snr(NULL, b, sizeof(b)), "Auto-PPM SNR threshold... [0 dB]");
    rc |= expect_str("input warn -0", lbl_input_warn(NULL, b, sizeof(b)), "Low-input warning... [0.0 dBFS]");
    /* Issue #1037: the rtl_tcp rows show the settings a stream opens with, never the raw variable. */
    g_cfg.tcp_prebuf_ms = 1000;
    g_cfg.tcp_rcvbuf_bytes = 4 * 1024 * 1024;
    g_cfg.tcp_rcvtimeo_ms = 2000;
    rc |= expect_str("tcp prebuffer default", lbl_tcp_prebuf(NULL, b, sizeof(b)), "rtl_tcp prebuffer... [1000 ms]");
    rc |= expect_str("tcp rcvbuf default", lbl_tcp_rcvbuf(NULL, b, sizeof(b)), "rtl_tcp SO_RCVBUF... [4194304 bytes]");
    rc |= expect_str("tcp rcvtimeo default", lbl_tcp_rcvtimeo(NULL, b, sizeof(b)), "rtl_tcp SO_RCVTIMEO... [2000 ms]");
    g_cfg.tcp_prebuf_ms = 75;
    g_cfg.tcp_rcvbuf_bytes = 65536;
    g_cfg.tcp_rcvtimeo_ms = 1500;
    rc |= expect_str("tcp prebuffer", lbl_tcp_prebuf(NULL, b, sizeof(b)), "rtl_tcp prebuffer... [75 ms]");
    rc |= expect_str("tcp rcvbuf", lbl_tcp_rcvbuf(NULL, b, sizeof(b)), "rtl_tcp SO_RCVBUF... [65536 bytes]");
    rc |= expect_str("tcp rcvtimeo", lbl_tcp_rcvtimeo(NULL, b, sizeof(b)), "rtl_tcp SO_RCVTIMEO... [1500 ms]");
    g_cfg_valid = 0;
    rc |= expect_str("tcp prebuffer no config", lbl_tcp_prebuf(NULL, b, sizeof(b)), "rtl_tcp prebuffer... [1000 ms]");
    rc |=
        expect_str("tcp rcvbuf no config", lbl_tcp_rcvbuf(NULL, b, sizeof(b)), "rtl_tcp SO_RCVBUF... [4194304 bytes]");
    rc |=
        expect_str("tcp rcvtimeo no config", lbl_tcp_rcvtimeo(NULL, b, sizeof(b)), "rtl_tcp SO_RCVTIMEO... [2000 ms]");
    g_cfg_valid = 1;

    g_cfg.window_freeze_is_set = 1;
    g_cfg.window_freeze = 1;
    rc |= expect_str("window freeze on", lbl_window_freeze(NULL, b, sizeof(b)), "Freeze symbol window [On]");
    g_cfg.auto_ppm_freeze_enable = 1;
    rc |= expect_str("auto ppm freeze on", lbl_auto_ppm_freeze(NULL, b, sizeof(b)), "Auto-PPM freeze [On]");
    g_cfg.tcp_waitall_enable = 1;
    rc |= expect_str("tcp waitall on", lbl_tcp_waitall(NULL, b, sizeof(b)), "rtl_tcp MSG_WAITALL [On]");
    g_cfg.rt_sched_enable = 1;
    rc |= expect_str("rt sched on", lbl_rt_sched(NULL, b, sizeof(b)), "Realtime scheduling [On]");

    /* A start-time setting: the row reports the mode the run started with, never the (re-parsed) config. */
    g_cfg.ftz_daz_is_set = 1;
    g_cfg.ftz_daz_enable = 1;
    if (dsd_runtime_fp_mode_supported()) {
        dsd_runtime_fp_mode_publish(DSD_FP_MODE_INHERIT);
        rc |= expect_str("ftz default", lbl_ftz_daz(NULL, b, sizeof(b)),
                         "SSE FTZ/DAZ [Default] (set DSD_NEO_FTZ_DAZ before start)");
        dsd_runtime_fp_mode_publish(DSD_FP_MODE_ON);
        rc |= expect_str("ftz on", lbl_ftz_daz(NULL, b, sizeof(b)),
                         "SSE FTZ/DAZ [On] (set DSD_NEO_FTZ_DAZ before start)");
        dsd_runtime_fp_mode_publish(DSD_FP_MODE_OFF);
        rc |= expect_str("ftz off", lbl_ftz_daz(NULL, b, sizeof(b)),
                         "SSE FTZ/DAZ [Off] (set DSD_NEO_FTZ_DAZ before start)");
        dsd_runtime_fp_mode_publish(DSD_FP_MODE_INHERIT);
    } else {
        rc |= expect_str("ftz unavailable", lbl_ftz_daz(NULL, b, sizeof(b)), "SSE FTZ/DAZ [Unavailable]");
    }
    g_cfg.ftz_daz_is_set = 0;
    g_cfg.ftz_daz_enable = 0;

    return rc;
}

static int
use_utf8_locale(void) {
    static const char* const names[] = {"C.UTF-8", "C.utf8", "en_US.UTF-8", "en_US.utf8"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (setlocale(LC_CTYPE, names[i]) != NULL) {
            return 1;
        }
    }
    return 0;
}

/* Reload group list (discussion #748): the configured group file's name, after its last '/' or '\\', cut to 24 cells
   and 48 bytes with the text model's marker; shown only while a file is configured, and under a -Y row's own list the
   configured file, which is the one the reload re-reads. */
static int
test_group_list_reload_row(void) {
    int rc = 0;
    char b[160];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);
    g_unicode_wanted = 0;

    rc |= expect_int("reload hidden without a group file", group_list_reload_offered(&ctx) ? 1 : 0, 0);
    DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "/home/u/lists/groups.csv");
    rc |= expect_int("reload offered with a group file", group_list_reload_offered(&ctx) ? 1 : 0, 1);
    rc |= expect_str("the configured file without a scan scope", menu_configured_group_file(&ctx),
                     "/home/u/lists/groups.csv");
    rc |=
        expect_str("reload names the file", lbl_group_list_reload(&ctx, b, sizeof b), "Reload group list [groups.csv]");
    DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "C:\\Users\\me\\Radio\\county.csv");
    rc |= expect_str("reload names a Windows path's file", lbl_group_list_reload(&ctx, b, sizeof b),
                     "Reload group list [county.csv]");
    DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "C:\\a/b\\mixed.csv");
    rc |= expect_str("reload splits on either separator", lbl_group_list_reload(&ctx, b, sizeof b),
                     "Reload group list [mixed.csv]");
    DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "groups.csv");
    rc |= expect_str("reload names a bare file", lbl_group_list_reload(&ctx, b, sizeof b),
                     "Reload group list [groups.csv]");
    DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "/imports/Washington OSCCR Kittitas group.csv");
    rc |= expect_str("reload cuts a long name to 24 cells", lbl_group_list_reload(&ctx, b, sizeof b),
                     "Reload group list [Washington OSCCR Kitt...]");
    DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "/home/u/Z\xC3\xBCrich.csv");
    rc |= expect_str("reload shows what ASCII output cannot draw as ?", lbl_group_list_reload(&ctx, b, sizeof b),
                     "Reload group list [Z?rich.csv]");

    /* A -Y row's own list is on air: the configured file is the one reloaded, and none hides the row. */
    dsd_scan_settings configured;
    DSD_MEMSET(&configured, 0, sizeof configured);
    DSD_SNPRINTF(configured.group_in_file, sizeof configured.group_in_file, "%s", "/home/u/global.csv");
    DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "/home/u/row.csv");
    dsd_test_scan_labels_configured(&configured);
    rc |= expect_str("reload names the configured file under a row list", lbl_group_list_reload(&ctx, b, sizeof b),
                     "Reload group list [global.csv]");
    rc |= expect_str("the configured file under a row list", menu_configured_group_file(&ctx), "/home/u/global.csv");
    configured.group_in_file[0] = '\0';
    dsd_test_scan_labels_configured(&configured);
    rc |= expect_int("reload hidden when only a row has a list", group_list_reload_offered(&ctx) ? 1 : 0, 0);
    dsd_test_scan_labels_configured(NULL);

    g_unicode_wanted = 1;
    // The label draws UTF-8 only where the library does: never under a narrow PDCurses (ui_text_unicode_output()).
    if (use_utf8_locale() && ui_text_unicode_output()) {
        DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", "/home/u/Z\xC3\xBCrich.csv");
        rc |= expect_str("reload keeps a drawable name", lbl_group_list_reload(&ctx, b, sizeof b),
                         "Reload group list [Z\xC3\xBCrich.csv]");
        DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s",
                     "/imports/Washington OSCCR Kittitas group.csv");
        rc |= expect_str("reload cuts with the ellipsis", lbl_group_list_reload(&ctx, b, sizeof b),
                         "Reload group list [Washington OSCCR Kittit\xE2\x80\xA6]");
        DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s",
                     "/x/\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1"
                     "\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1");
#if defined(DSD_USE_PDCURSES)
        /* PDCurses draws every character in one cell (ui_text.c): thirteen characters, 13 cells and 39 bytes, fit. */
        rc |= expect_str("reload keeps wide characters PDCurses draws in one cell",
                         lbl_group_list_reload(&ctx, b, sizeof b),
                         "Reload group list [\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1"
                         "\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1"
                         "\xE6\x9D\xB1\xE6\x9D\xB1]");
#else
        /* Thirteen two-cell characters (26 cells): eleven and the marker fit 24. */
        rc |= expect_str("reload cuts wide characters by cells", lbl_group_list_reload(&ctx, b, sizeof b),
                         "Reload group list [\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1"
                         "\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1\xE6\x9D\xB1"
                         "\xE2\x80\xA6]");
#endif
        /* Twenty one-cell, three-byte characters fit 24 cells but not 48 bytes: fifteen and the marker do. */
        char thai[128] = "/x/";
        for (int i = 0; i < 20; i++) {
            DSD_SNPRINTF(thai + strlen(thai), sizeof thai - strlen(thai), "%s", "\xE0\xB8\x81");
        }
        DSD_SNPRINTF(opts.group_in_file, sizeof opts.group_in_file, "%s", thai);
        char want[128] = "Reload group list [";
        for (int i = 0; i < 15; i++) {
            DSD_SNPRINTF(want + strlen(want), sizeof want - strlen(want), "%s", "\xE0\xB8\x81");
        }
        DSD_SNPRINTF(want + strlen(want), sizeof want - strlen(want), "%s", "\xE2\x80\xA6]");
        rc |= expect_str("reload keeps a name within 48 bytes", lbl_group_list_reload(&ctx, b, sizeof b), want);
    } else {
        DSD_FPRINTF(stderr, "no UTF-8 locale or UTF-8 output; skipping the UTF-8 reload label cases\n");
    }
    g_unicode_wanted = 0;
    (void)setlocale(LC_CTYPE, "C");
    return rc;
}

static int
test_radioreference_labels_and_predicates(void) {
    int rc = 0;
    char b[160];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);

    g_rr_available = 1;
    rc |= expect_int("rr feature available", rr_feature_available(&ctx), 1);
    g_rr_available = 0;
    rc |= expect_int("rr feature unavailable", rr_feature_available(&ctx), 0);
    g_rr_available = 1;

    g_rr_builtin_key[0] = '\0';
    rc |= expect_int("rr key prompt offered without baked key", rr_key_prompt_offered(&ctx), 1);
    rc |= expect_int("rr key prompt offered and feature", rr_key_prompt_offered_and_feature(&ctx), 1);
    DSD_SNPRINTF(g_rr_builtin_key, sizeof g_rr_builtin_key, "%s", "BAKED");
    rc |= expect_int("rr key prompt hidden with baked key", rr_key_prompt_offered(&ctx), 0);
    rc |= expect_int("rr key prompt hidden and feature", rr_key_prompt_offered_and_feature(&ctx), 0);
    g_rr_builtin_key[0] = '\0';

    /* The predicate reports whether an imports directory resolves, not whether
       any import exists there. */
    g_imports_dir = "/tmp/dsd-neo-imports";
    rc |= expect_int("rr refresh enabled when the imports dir resolves", rr_imports_available(&ctx), 1);
    rc |= expect_int("rr imports and feature", rr_imports_available_and_feature(&ctx), 1);
    g_imports_dir = NULL;
    rc |= expect_int("rr refresh disabled without a config dir", rr_imports_available(&ctx), 0);
    g_imports_dir = "";
    rc |= expect_int("rr refresh disabled on an empty imports dir", rr_imports_available(&ctx), 0);
    g_imports_dir = "/tmp/dsd-neo-imports";

    /* Inside the Channels & groups submenu each RadioReference row gates itself. */
    g_rr_available = 0;
    rc |= expect_int("rr imports hidden without the feature", rr_imports_available_and_feature(&ctx), 0);
    rc |= expect_int("rr key hidden without the feature", rr_key_prompt_offered_and_feature(&ctx), 0);
    g_rr_available = 1;

    rc |= expect_str("rr account unset", lbl_rr_account(&ctx, b, sizeof(b)), "RadioReference username... [(not set)]");
    DSD_SNPRINTF(opts.rr_username, sizeof opts.rr_username, "%s", "kb1abc");
    rc |= expect_str("rr account set", lbl_rr_account(&ctx, b, sizeof(b)), "RadioReference username... [kb1abc]");
    return rc;
}

/* The Input > Frequency... row (issue #671): in every build, the tuned frequency on a radio input, and on audio input
   with a rigctl peer the frequency last sent to the peer, never the made-up startup centre. */
static int
test_input_freq_label(void) {
    int rc = 0;
    char b[160];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;

    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtlsdr_center_freq = 769768750U;
    rc |= expect_str("frequency", lbl_input_freq(&ctx, b, sizeof(b)), "Frequency... [769.768750 MHz]");
    /* The tuned frequency every frontend shows (issue #670): during an I/Q replay the capture's centre, which follows
       its recorded retunes, not the opening centre rtlsdr_center_freq keeps. */
    DSD_SNPRINTF(opts.audio_in_dev, sizeof(opts.audio_in_dev), "%s", "iqreplay:capture.iq.json");
    opts.rtlsdr_center_freq = 851012500U;
    opts.iq_replay_center_freq = 851500000U;
    rc |= expect_str("frequency replay centre", lbl_input_freq(&ctx, b, sizeof(b)), "Frequency... [851.500000 MHz]");
    opts.iq_replay_center_freq = 0U;
    opts.audio_in_dev[0] = '\0';
    /* Nothing tuned to show: no number and no unit. */
    opts.audio_in_type = AUDIO_IN_PULSE;
    rc |= expect_str("frequency off a radio input", lbl_input_freq(&ctx, b, sizeof(b)), "Frequency... [-]");
    opts.audio_in_type = AUDIO_IN_RTL;
    opts.rtlsdr_center_freq = 0U;
    rc |= expect_str("frequency none tuned", lbl_input_freq(&ctx, b, sizeof(b)), "Frequency... [-]");
    rc |= expect_str("frequency null ctx", lbl_input_freq(NULL, b, sizeof(b)), "Frequency... [-]");

    /* Audio input with a rigctl peer: the 850 MHz centre initOpts() makes up is no frequency the peer was sent. */
    opts.audio_in_type = AUDIO_IN_PULSE;
    opts.rtlsdr_center_freq = 850000000U;
    opts.use_rigctl = 1;
    opts.rigctl_sockfd = (dsd_socket_t)5;
    rc |= expect_str("rigctl frequency nothing sent", lbl_input_freq(&ctx, b, sizeof(b)), "Frequency... [-]");
    opts.rigctl_sent_freq_hz = 146520000U;
    rc |= expect_str("rigctl frequency last sent", lbl_input_freq(&ctx, b, sizeof(b)), "Frequency... [146.520000 MHz]");
    /* A dropped peer was sent nothing this row can tune again. */
    opts.rigctl_sockfd = DSD_INVALID_SOCKET;
    rc |= expect_str("rigctl frequency dropped peer", lbl_input_freq(&ctx, b, sizeof(b)), "Frequency... [-]");
    return rc;
}

/* Scan lists... (issue #697): offered only while a running trunk scan has two or more lists, and its label counts
   the lists on from the published lists. */
static int
test_scan_lists_row(void) {
    int rc = 0;
    char b[96];
    static dsd_opts opts;
    static dsd_state state;
    UiCtx ctx;
    reset_fixture(&opts, &state, &ctx);
    rc |= expect_int("scan lists null ctx", scan_lists_offered(NULL), 0);
    rc |= expect_str("scan lists label null ctx", lbl_scan_lists(NULL, b, sizeof b), "Scan lists... [0 of 0 on]");
    rc |= expect_int("scan lists without a trunk scan", scan_lists_offered(&ctx), 0);
    opts.trunk_scan_enabled = 1;
    state.trunk_scan_session = 4;
    state.trunk_scan_list_count = 1;
    state.trunk_scan_lists[0].enabled = 1;
    rc |= expect_int("scan lists: one list", scan_lists_offered(&ctx), 0);
    state.trunk_scan_list_count = 3;
    state.trunk_scan_lists[1].enabled = 0;
    state.trunk_scan_lists[2].enabled = 1;
    rc |= expect_int("scan lists: three lists, running", scan_lists_offered(&ctx), 1);
    rc |= expect_str("scan lists label", lbl_scan_lists(&ctx, b, sizeof b), "Scan lists... [2 of 3 on]");
    state.trunk_scan_paused = 1;
    rc |= expect_int("scan lists: paused hides the row", scan_lists_offered(&ctx), 0);
    rc |= expect_str("scan lists label while paused", lbl_scan_lists(&ctx, b, sizeof b), "Scan lists... [2 of 3 on]");
    state.trunk_scan_paused = 0;
    opts.trunk_scan_enabled = 0;
    rc |= expect_int("scan lists: lists left behind by a scan that is off", scan_lists_offered(&ctx), 0);
    rc |= expect_str("scan lists label: no scan", lbl_scan_lists(&ctx, b, sizeof b), "Scan lists... [0 of 0 on]");
    return rc;
}

/* Issue #1037 (review): the numeric rows' labels keep the "C" locale's '.' while a decimal-comma locale is active. */
static int
test_numeric_labels_in_a_comma_locale(void) {
    const char* chosen = dsd_test_use_comma_numeric_locale();
    if (chosen == NULL) {
        printf("UI_MENU_LABELS: no comma-decimal locale installed; the comma label check is skipped\n");
        return 0;
    }
    int rc = 0;
    char b[160];
    DSD_MEMSET(&g_cfg, 0, sizeof g_cfg);
    g_cfg_valid = 1;
    g_cfg.p25_vc_grace_s = 0.75;
    g_cfg.p25p1_err_hold_pct_is_set = 1;
    g_cfg.p25p1_err_hold_pct = 12.5;
    g_cfg.p25p1_err_hold_s_is_set = 1;
    g_cfg.p25p1_err_hold_s = 0.1;
    g_cfg.auto_ppm_snr_db = 12.345678901234567;
    g_cfg.auto_ppm_pwr_db = -22.25;
    g_cfg.auto_ppm_zerolock_ppm = 0.6;
    rc |= expect_str("comma vc grace", lbl_p25_vc_grace(NULL, b, sizeof(b)), "VC grace... [0.75 s]");
    rc |= expect_str("comma p1 pct", lbl_p25_p1_err_pct(NULL, b, sizeof(b)), "Phase 1 error hold... [12.5%]");
    rc |= expect_str("comma p1 sec", lbl_p25_p1_err_sec(NULL, b, sizeof(b)), "Phase 1 error hold time... [0.1 s]");
    rc |= expect_str("comma snr", lbl_auto_ppm_snr(NULL, b, sizeof(b)),
                     "Auto-PPM SNR threshold... [12.345678901234567 dB]");
    rc |= expect_str("comma pwr", lbl_auto_ppm_pwr(NULL, b, sizeof(b)), "Auto-PPM minimum power... [-22.25 dB]");
    rc |= expect_str("comma zeroppm", lbl_auto_ppm_zeroppm(NULL, b, sizeof(b)), "Auto-PPM zero-lock PPM... [0.6]");
    (void)setlocale(LC_NUMERIC, "C");
    if (rc != 0) {
        DSD_FPRINTF(stderr, "(under %s)\n", chosen);
    }
    return rc;
}

int
main(void) {
    int rc = 0;
    rc |= test_predicates();
    rc |= test_mbe_playback_rows();
    rc |= test_scan_lists_row();
    rc |= test_decoder_labels();
    rc |= test_trunking_labels();
    rc |= test_input_freq_label();
    rc |= test_encryption_labels();
    rc |= test_numeric_labels_in_a_comma_locale();
    rc |= test_input_and_audio_labels();
    rc |= test_input_width_labels();
    rc |= test_tone_filter_label();
    rc |= test_recording_labels();
    rc |= test_display_and_advanced_labels();
    rc |= test_radioreference_labels_and_predicates();
    rc |= test_group_list_reload_row();
    return rc ? 1 : 0;
}
