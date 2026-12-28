// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com> */

#include <assert.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/tetra_publication.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/analog_tones.h>
#include <dsd-neo/runtime/channel_scan_hooks.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/receive_policy.h>
#include <dsd-neo/runtime/rtl_stream_metrics_hooks.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/squelch.h>
#include <locale.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "locale_test_support.h"

static void
test_p25_modulation_helpers(dsd_opts* opts, dsd_state* state) {
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P2, DSD_DECODE_PRESET_PROFILE_CLI, opts, state) == 0);
    opts->mod_cli_lock = 1;
    opts->mod_p25p2_profile_lock = 1;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    assert(opts->mod_p25p2_profile_lock && state->samplesPerSymbol == 8);
    assert(dsd_scan_mode_effective_profile(opts, state).symbol_rate_hz == 6000);
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_DMR) == 0);
    assert(!opts->mod_p25p2_profile_lock && state->samplesPerSymbol == 10);
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    assert(opts->mod_p25p2_profile_lock && state->samplesPerSymbol == 8);
    dsd_scan_mode_leave(opts, state);
    opts->mod_p25p2_profile_lock = 0;
    opts->mod_p25p2_c4fm = 1;
    opts->mod_c4fm = 1;
    opts->mod_qpsk = 0;
    state->rf_mod = 0;
    state->samplesPerSymbol = 10;
    state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_4800_4;
    assert(dsd_scan_mode_enter(opts, state, DSD_SCAN_MODE_P25) == 0);
    assert(opts->mod_p25p2_c4fm && state->samplesPerSymbol == 10 && state->rf_mod == 0);
    /* An explicit trunk-target modulation still takes precedence over the helper. */
    dsd_scan_mode_target_modulation(state, DSD_SCAN_MODULATION_AUTO);
    assert(dsd_scan_mode_suspend(opts, state));
    (void)dsd_scan_mode_resume(opts, state);
    assert(!opts->mod_p25p2_c4fm);
    dsd_scan_mode_leave(opts, state);
    assert(opts->mod_p25p2_c4fm && opts->mod_cli_lock);
}

/* Row-scoped options are policy, not acquisition. An operator edit to any of them beneath
 * a parked row must take effect without tearing the row down, and the equality that gates
 * restaging a tune must ignore them. */
static void
test_row_option_edits_are_not_acquisition_changes(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->frame_dmr = 1;
    o->dmr_mute_encL = o->dmr_mute_encR = 1;
    o->aggressive_framesync = 1;
    o->scan_voice_hold_ms = 2000;
    o->trunk_tune_data_calls = 0;
    o->trunk_tune_enc_calls = 1;
    DSD_SNPRINTF(o->group_in_file, sizeof(o->group_in_file), "%s", "global.csv");
    s->M = 0;
    const dsd_scan_option_values none = {0};
    assert(dsd_scan_mode_options(o, s, &none) == -1); /* no scope yet: nothing to apply */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    /* Every install stamps the options and the state alike, with a new number each time, so a frontend can tell the
       two snapshots are of one row's scope (issue #518). */
    const uint32_t first_stamp = o->scan_row_scope_seq;
    assert(first_stamp != 0U && s->scan_row_scope_seq == first_stamp);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->scan_row_scope_seq != first_stamp && s->scan_row_scope_seq == o->scan_row_scope_seq);
    dsd_scan_settings before;
    dsd_scan_settings_capture(o, s, &before);

    assert(dsd_scan_mode_suspend(o, s));
    /* The row's class stays readable while an update has the scope suspended: the one the resume reapplies. */
    assert(dsd_scan_mode_active(s) == DSD_SCAN_MODE_INHERIT && dsd_scan_mode_row(s) == DSD_SCAN_MODE_DMR);
    o->dmr_mute_encL = o->dmr_mute_encR = 0;
    o->aggressive_framesync = 0;
    o->dmr_crc_relaxed_default = 1;
    o->scan_voice_only = 1;
    o->scan_voice_hold_ms = 4000;
    o->unmute_encrypted_p25 = 1;
    s->M = 1;
    DSD_SNPRINTF(o->group_in_file, sizeof(o->group_in_file), "%s", "edited.csv");
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->dmr_mute_encL == 0 && o->dmr_mute_encR == 0 && o->aggressive_framesync == 0
           && o->dmr_crc_relaxed_default == 1 && o->scan_voice_only == 1 && o->scan_voice_hold_ms == 4000
           && o->unmute_encrypted_p25 == 1 && s->M == 1);
    assert(strcmp(o->group_in_file, "edited.csv") == 0);
    dsd_scan_settings after;
    dsd_scan_settings_capture(o, s, &after);
    assert(dsd_scan_settings_equal(&before, &after, 1));
    assert(after.dmr_mute_encL == 0 && after.force_key == 1 && after.scan_voice_hold_ms == 4000);

    /* Call-policy overrides survive baseline edits without restarting acquisition. */
    const dsd_scan_option_values policy = {
        .present = DSD_SCAN_OPT_DATA | DSD_SCAN_OPT_ENC, .tune_data_calls = 1, .tune_enc_calls = 0};
    assert(dsd_scan_mode_options(o, s, &policy) == 0);
    assert(o->trunk_tune_data_calls == 1 && o->trunk_tune_enc_calls == 0);
    dsd_scan_settings_capture(o, s, &after);
    assert(dsd_scan_settings_equal(&before, &after, 1));
    assert(dsd_scan_mode_suspend(o, s));
    assert(o->trunk_tune_data_calls == 0 && o->trunk_tune_enc_calls == 1);
    o->trunk_tune_data_calls = 1;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->trunk_tune_data_calls == 1 && o->trunk_tune_enc_calls == 0);
    dsd_scan_mode_leave(o, s);
    assert(o->trunk_tune_data_calls == 1 && o->trunk_tune_enc_calls == 1);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);

    /* A row override layered over the edited baseline still yields to a decoder change. */
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_HOLD | DSD_SCAN_OPT_MUTE_DMR | DSD_SCAN_OPT_FORCE;
    row.hold_ms = 3000;
    row.mute_dmr = 1;
    row.force = 0x21;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->scan_voice_hold_ms == 3000 && o->dmr_mute_encL == 1 && s->M == 0x21);
    assert(dsd_scan_mode_suspended_effective(s) == NULL);
    assert(dsd_scan_mode_suspend(o, s));
    assert(o->scan_voice_hold_ms == 4000 && o->dmr_mute_encL == 0 && s->M == 1);
    /* While an update has the scope suspended, the settings in force before it (the row over the baseline) stay
       readable apart from the configured ones the options now hold. */
    const dsd_scan_settings* ran = dsd_scan_mode_suspended_effective(s);
    assert(ran && ran->scan_voice_hold_ms == 3000 && ran->dmr_mute_encL == 1 && ran->force_key == 0x21);
    assert(ran->frame_dmr == 1);
    o->scan_voice_hold_ms = 5000;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(dsd_scan_mode_suspended_effective(s) == NULL);
    assert(o->scan_voice_hold_ms == 3000 && o->dmr_mute_encL == 1 && s->M == 0x21);
    assert(dsd_scan_mode_suspend(o, s));
    o->inverted_dmr = !o->inverted_dmr;
    assert(dsd_scan_mode_resume(o, s) == 1);
    dsd_scan_mode_leave(o, s);
    assert(o->scan_voice_hold_ms == 5000 && o->dmr_mute_encL == 0 && s->M == 1);
    assert(dsd_scan_mode_row(s) == DSD_SCAN_MODE_INHERIT);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* The per-visit cap (issue #507) is a row-scoped override: it reaches dsd_opts so the
 * scanner sees it, never the configured baseline a save would persist, and it can never
 * restage the parked tune. */
static void
test_max_visit_row_override_scope(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->frame_dmr = 1;
    o->scan_max_visit_ms = 45000; /* the configured global */
    assert(dsd_scan_mode_begin(o, s) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(o->scan_max_visit_ms == 45000);

    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_MAX_VISIT;
    row.max_visit_ms = 5000;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->scan_max_visit_ms == 5000);
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(s);
    assert(configured && configured->scan_max_visit_ms == 45000);

    /* A row value is policy, not acquisition: changing it must not restage the tune. */
    dsd_scan_settings before;
    dsd_scan_settings_capture(o, s, &before);
    row.max_visit_ms = 7000;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->scan_max_visit_ms == 7000);
    dsd_scan_settings after;
    dsd_scan_settings_capture(o, s, &after);
    assert(dsd_scan_settings_equal(&before, &after, 1));

    /* An explicit row 0 disables the cap for that row even though the global is set. */
    row.max_visit_ms = 0;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->scan_max_visit_ms == 0);
    /* A row without the bit inherits the global again, as does clearing the row options. */
    row.present = 0;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->scan_max_visit_ms == 45000);
    row.present = DSD_SCAN_OPT_MAX_VISIT;
    row.max_visit_ms = 5000;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->scan_max_visit_ms == 5000);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->scan_max_visit_ms == 45000);

    /* An operator edit beneath the row survives the row override, and leaving the scope
     * restores the configured global. */
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_scan_mode_suspend(o, s));
    assert(o->scan_max_visit_ms == 45000);
    o->scan_max_visit_ms = 60000;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->scan_max_visit_ms == 5000);
    assert(dsd_scan_mode_configured_view(s)->scan_max_visit_ms == 60000);

    /* A row update installed while the scope is suspended is recorded and takes effect at
     * resume, which restores the new row value rather than the pre-suspend one. */
    assert(dsd_scan_mode_suspend(o, s));
    assert(o->scan_max_visit_ms == 60000);
    row.max_visit_ms = 9000;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->scan_max_visit_ms == 60000);
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->scan_max_visit_ms == 9000);
    dsd_scan_mode_leave(o, s);
    assert(o->scan_max_visit_ms == 60000);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* --- Issue #527: per-row tone policy --- */

static dsd_tone_set
tone_list(const char* text) {
    dsd_tone_set set;
    assert(dsd_tone_set_parse(text, &set, NULL, 0) == 0);
    return set;
}

static int
tone_policy_is(const dsd_opts* o, int mode, const char* list) {
    const dsd_tone_set want = tone_list(list);
    return o->analog_tone_filter == mode && dsd_tone_set_equal(&o->analog_tone_set, &want);
}

/* A row's tone policy is policy carried beside the acquisition settings, like the squelch: an omitted value inherits
 * the configured one, the explicit --no-tone-filter turns it off for the row, it never restages a tune, an operator
 * edit made while the row is on air lands in the configured view, and leaving restores the configured policy. */
static void
test_tone_row_override_scope(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->analog_tone_filter = DSD_TONE_FILTER_BLOCK;
    o->analog_tone_set = tone_list("67.0");
    assert(dsd_scan_mode_begin(o, s) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(tone_policy_is(o, DSD_TONE_FILTER_BLOCK, "67.0"));

    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_TONE;
    row.tone_filter = DSD_TONE_FILTER_ALLOW;
    row.tone_set = tone_list("100.0/D023N");
    dsd_scan_settings before;
    dsd_scan_settings_capture(o, s, &before);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(tone_policy_is(o, DSD_TONE_FILTER_ALLOW, "100.0/D023N"));
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(s);
    assert(configured && configured->analog_tone_filter == DSD_TONE_FILTER_BLOCK);
    int mode = -1;
    dsd_tone_set set;
    dsd_scan_mode_configured_tone_policy(o, s, &mode, &set);
    const dsd_tone_set configured_set = tone_list("67.0");
    assert(mode == DSD_TONE_FILTER_BLOCK && dsd_tone_set_equal(&set, &configured_set));
    /* Policy, not acquisition. */
    dsd_scan_settings after;
    dsd_scan_settings_capture(o, s, &after);
    assert(dsd_scan_settings_equal(&before, &after, 1));
    assert(after.analog_tone_filter == DSD_TONE_FILTER_ALLOW);

    /* The explicit row disable, then a row without the option: off, then the configured policy again. */
    row.tone_filter = DSD_TONE_FILTER_OFF;
    DSD_MEMSET(&row.tone_set, 0, sizeof(row.tone_set));
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->analog_tone_filter == DSD_TONE_FILTER_OFF);
    row.present = 0;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(tone_policy_is(o, DSD_TONE_FILTER_BLOCK, "67.0"));

    /* An operator edit while a row's own policy is on air lands in the configured view, and the row keeps its own. */
    row.present = DSD_SCAN_OPT_TONE;
    row.tone_filter = DSD_TONE_FILTER_ALLOW;
    row.tone_set = tone_list("100.0");
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_scan_mode_suspend(o, s));
    assert(tone_policy_is(o, DSD_TONE_FILTER_BLOCK, "67.0"));
    o->analog_tone_filter = DSD_TONE_FILTER_ALLOW;
    o->analog_tone_set = tone_list("71.9");
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(tone_policy_is(o, DSD_TONE_FILTER_ALLOW, "100.0"));
    dsd_scan_mode_configured_tone_policy(o, s, &mode, &set);
    const dsd_tone_set edited = tone_list("71.9");
    assert(mode == DSD_TONE_FILTER_ALLOW && dsd_tone_set_equal(&set, &edited));
    /* A frontend snapshot sees the same configured policy. */
    dsd_state* copy = (dsd_state*)calloc(1, sizeof(*copy));
    assert(copy);
    dsd_scan_mode_copy_snapshot(copy, s);
    dsd_scan_mode_configured_tone_policy(o, copy, &mode, &set);
    assert(mode == DSD_TONE_FILTER_ALLOW && dsd_tone_set_equal(&set, &edited));
    assert(dsd_scan_mode_option_fields(copy) & DSD_SCAN_OPT_TONE);
    dsd_state_ext_free_all(copy);
    free(copy);

    /* Departure restores the configured policy, the edit included. */
    dsd_scan_mode_leave(o, s);
    assert(tone_policy_is(o, DSD_TONE_FILTER_ALLOW, "71.9"));
    /* Without a scope the configured policy is dsd_opts' own. */
    dsd_scan_mode_configured_tone_policy(o, s, &mode, &set);
    assert(mode == DSD_TONE_FILTER_ALLOW && dsd_tone_set_equal(&set, &edited));
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* Whether the scope's configured view holds @p mode with @p list. */
static int
configured_tone_policy_is(const dsd_state* s, int mode, const char* list) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(s);
    const dsd_tone_set want = tone_list(list);
    return configured && configured->analog_tone_filter == mode
           && dsd_tone_set_equal(&configured->analog_tone_set, &want);
}

/* The live tone-filter editor's setter edits the configured policy without suspending the scope, as the squelch and
 * width setters do: with no scope, or a suspended one, dsd_opts holds the configured policy and takes it; under a live
 * scope the configured view takes it, and dsd_opts too unless the row on air sets its own policy (DSD_SCAN_OPT_TONE),
 * which stays in force until the row leaves. No acquisition setting is compared or touched. */
static void
test_configured_tone_policy_edit(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    const dsd_tone_set block_67 = tone_list("67.0");
    const dsd_tone_set allow_100 = tone_list("100.0/D023I");
    assert(dsd_scan_mode_set_configured_tone_policy(NULL, s, DSD_TONE_FILTER_BLOCK, &block_67) == -1);
    assert(dsd_scan_mode_set_configured_tone_policy(o, s, DSD_TONE_FILTER_BLOCK, NULL) == -1);
    /* No scope: dsd_opts is the configured policy. */
    assert(dsd_scan_mode_set_configured_tone_policy(o, s, DSD_TONE_FILTER_BLOCK, &block_67) == 1);
    assert(tone_policy_is(o, DSD_TONE_FILTER_BLOCK, "67.0"));
    assert(dsd_scan_mode_set_configured_tone_policy(o, NULL, DSD_TONE_FILTER_ALLOW, &allow_100) == 1);
    assert(tone_policy_is(o, DSD_TONE_FILTER_ALLOW, "100.0/D023I"));

    /* A P25 row whose live acquisition has moved on (a detected Phase 2 polarity): the edit reaches the configured view
       and dsd_opts, and the live setting stays where acquisition put it. */
    assert(dsd_scan_mode_begin(o, s) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    o->inverted_p2 = 1;
    assert(dsd_scan_mode_set_configured_tone_policy(o, s, DSD_TONE_FILTER_BLOCK, &block_67) == 1);
    assert(tone_policy_is(o, DSD_TONE_FILTER_BLOCK, "67.0"));
    assert(configured_tone_policy_is(s, DSD_TONE_FILTER_BLOCK, "67.0"));
    assert(o->inverted_p2 == 1);
    assert(dsd_scan_mode_active(s) == DSD_SCAN_MODE_P25);

    /* An nfm row with its own policy on air shadows the edit: the configured view takes it, the row keeps its own. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_TONE;
    row.tone_filter = DSD_TONE_FILTER_ALLOW;
    row.tone_set = tone_list("D754N");
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(tone_policy_is(o, DSD_TONE_FILTER_ALLOW, "D754N"));
    assert(dsd_scan_mode_set_configured_tone_policy(o, s, DSD_TONE_FILTER_ALLOW, &allow_100) == 0);
    assert(tone_policy_is(o, DSD_TONE_FILTER_ALLOW, "D754N"));
    assert(configured_tone_policy_is(s, DSD_TONE_FILTER_ALLOW, "100.0/D023I"));
    /* Off keeps the list it is given. */
    assert(dsd_scan_mode_set_configured_tone_policy(o, s, DSD_TONE_FILTER_OFF, &allow_100) == 0);
    assert(configured_tone_policy_is(s, DSD_TONE_FILTER_OFF, "100.0/D023I"));
    /* The row's --no-tone-filter shadows it too. */
    row.tone_filter = DSD_TONE_FILTER_OFF;
    DSD_MEMSET(&row.tone_set, 0, sizeof(row.tone_set));
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_scan_mode_set_configured_tone_policy(o, s, DSD_TONE_FILTER_BLOCK, &block_67) == 0);
    assert(o->analog_tone_filter == DSD_TONE_FILTER_OFF);
    assert(configured_tone_policy_is(s, DSD_TONE_FILTER_BLOCK, "67.0"));
    /* The next row without a policy of its own runs the edited one. */
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(tone_policy_is(o, DSD_TONE_FILTER_BLOCK, "67.0"));
    assert(dsd_scan_mode_options(o, s, &row) == 0);

    /* A suspended scope: dsd_opts holds the configured values, and the resume keeps the edit as the configured one. */
    assert(dsd_scan_mode_suspend(o, s));
    assert(dsd_scan_mode_set_configured_tone_policy(o, s, DSD_TONE_FILTER_ALLOW, &allow_100) == 1);
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->analog_tone_filter == DSD_TONE_FILTER_OFF);
    assert(configured_tone_policy_is(s, DSD_TONE_FILTER_ALLOW, "100.0/D023I"));

    /* Departure restores the configured policy, the edits included. */
    dsd_scan_mode_leave(o, s);
    assert(tone_policy_is(o, DSD_TONE_FILTER_ALLOW, "100.0/D023I"));
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* --- Issue #521: per-row squelch overrides --- */

static int g_squelch_pushes;
static double g_squelch_pushed = -1.0;

static void
record_squelch_push(double mean_power) {
    g_squelch_pushes++;
    g_squelch_pushed = mean_power;
}

static int
level_is(double got, double want) {
    return fabs(got - want) <= 1e-12 + 1e-9 * fabs(want);
}

/* Every captured field matches. dsd_scan_settings_equal() covers acquisition and timing but
 * leaves out the leading row-option block, so that block is checked here as well: the squelch
 * double with a tolerance, and its integer and group-file fields byte for byte. It leaves out the
 * symbol rate the timing records too (issue #1027), compared here. */
static int
settings_identical(const dsd_scan_settings* a, const dsd_scan_settings* b) {
    const size_t row_begin = offsetof(dsd_scan_settings, force_key);
    const size_t row_end = offsetof(dsd_scan_settings, frame_dstar);
    return dsd_scan_settings_equal(a, b, 1) && level_is(a->rtl_squelch_level, b->rtl_squelch_level)
           && memcmp((const char*)a + row_begin, (const char*)b + row_begin, row_end - row_begin) == 0
           && a->state_symbol_timing_symbol_rate_hz == b->state_symbol_timing_symbol_rate_hz;
}

/* The auto squelch (issue #518 follow-up) travels the same way as a row level: a row's auto[+N] replaces the configured
 * setting while the row is on air, the demod hears the whole setting once per change, a configured AUTO is restored
 * at leave, and none of it is acquisition. */
static int g_setting_pushes;
static dsd_squelch_setting g_setting_pushed;

static void
record_setting_push(const dsd_squelch_setting* setting) {
    g_setting_pushes++;
    g_setting_pushed = *setting;
}

/* The gate the engine's settle resolves for the channel on air when a scope entry point hands the receiver its squelch
   (dsd_receiver_gate_settle_hook_run(), issue #899). */
static int g_settles;
static dsd_squelch_setting g_settled;

static void
record_settle(const dsd_opts* opts, const dsd_state* state) {
    g_settles++;
    g_settled = dsd_scan_mode_channel_squelch(opts, state);
}

/* Issue #899 (review round 6, P2): a command suspends the scope of an nfm row with its own -40 dB, edits the session's
   squelch to -25 dB, and leaves the scan (a config that changes the squelch and turns -Y off). The leave resolves the
   session's gate from the options the command left, -25 dB: before the fix it resolved it from the configured copy
   taken before the command ran (-80 dB), and wrote that old threshold. */
static void
test_suspended_leave_resolves_the_edited_session(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_RTL;
    o->rtl_dsp_bw_khz = 48;
    o->rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    o->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    o->rtl_squelch_margin_db = DSD_SQUELCH_MARGIN_DEFAULT_DB;
    dsd_receiver_gate_settle_hook_set(record_settle);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_SQUELCH;
    row.squelch_db = -40;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_scan_mode_suspend(o, s) == 1);
    o->rtl_squelch_level = dsd_squelch_level_from_sql(-25.0);
    g_settles = 0;
    dsd_scan_mode_leave(o, s);
    assert(g_settles == 1 && g_settled.mode == DSD_SQUELCH_MODE_LEVEL
           && level_is(g_settled.level, dsd_squelch_level_from_sql(-25.0)));
    assert(level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-25.0)));
    dsd_receiver_gate_settle_hook_set(NULL);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

static void
test_auto_squelch_row_and_default(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_RTL;
    o->rtl_dsp_bw_khz = 48;
    const double configured = dsd_squelch_level_from_sql(-80.0);
    o->rtl_squelch_level = configured;
    o->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    o->rtl_squelch_margin_db = DSD_SQUELCH_MARGIN_DEFAULT_DB;
    const dsd_rtl_stream_metrics_hooks hooks = {.set_channel_squelch_setting = record_setting_push};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_setting_pushes = 0;

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_SQUELCH;
    row.squelch_mode = DSD_SQUELCH_MODE_AUTO;
    row.squelch_margin_db = 6;
    dsd_scan_settings before;
    dsd_scan_settings_capture(o, s, &before);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO && o->rtl_squelch_margin_db == 6);
    /* The level stays, for a switch back. */
    assert(level_is(o->rtl_squelch_level, configured));
    assert(g_setting_pushes == 1 && g_setting_pushed.mode == DSD_SQUELCH_MODE_AUTO && g_setting_pushed.margin_db == 6);
    dsd_scan_settings after;
    dsd_scan_settings_capture(o, s, &after);
    assert(dsd_scan_settings_equal(&before, &after, 1) && after.rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO);
    /* The same setting again: nothing. Another margin: once. */
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_setting_pushes == 1);
    row.squelch_margin_db = 8;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_setting_pushes == 2 && g_setting_pushed.margin_db == 8);
    /* The noise squelch at the same N is another setting: once, as NOISE. */
    row.squelch_mode = DSD_SQUELCH_MODE_NOISE;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_NOISE && o->rtl_squelch_margin_db == 8);
    assert(g_setting_pushes == 3 && g_setting_pushed.mode == DSD_SQUELCH_MODE_NOISE && g_setting_pushed.margin_db == 8);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_setting_pushes == 3);
    row.squelch_mode = DSD_SQUELCH_MODE_AUTO;
    /* A row that inherits hands the demod the configured level. */
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL && g_setting_pushes == 4);
    assert(g_setting_pushed.mode == DSD_SQUELCH_MODE_LEVEL && level_is(g_setting_pushed.level, configured));

    /* An AUTO default beneath an inheriting row is in force at once; beneath a row's own squelch it waits. */
    const dsd_squelch_setting auto10 = dsd_squelch_setting_auto(10);
    assert(dsd_scan_mode_set_configured_squelch_setting(o, s, &auto10) == 1);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO && o->rtl_squelch_margin_db == 10);
    assert(dsd_scan_mode_configured_view(s)->rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO);
    row.squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    row.squelch_db = -60;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL && level_is(o->rtl_squelch_level, 1e-6));
    const dsd_squelch_setting auto12 = dsd_squelch_setting_auto(12);
    assert(dsd_scan_mode_set_configured_squelch_setting(o, s, &auto12) == 0);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL);
    assert(dsd_scan_mode_configured_view(s)->rtl_squelch_margin_db == 12);
    /* Leaving restores the configured AUTO and tells the demod. */
    const int pushes = g_setting_pushes;
    dsd_scan_mode_leave(o, s);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_AUTO && o->rtl_squelch_margin_db == 12);
    assert(g_setting_pushes == pushes + 1 && g_setting_pushed.mode == DSD_SQUELCH_MODE_AUTO);
    /* A NOISE default is stored as NOISE. */
    const dsd_squelch_setting noise9 = dsd_squelch_setting_noise(9);
    assert(dsd_scan_mode_set_configured_squelch_setting(o, s, &noise9) == 1);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_NOISE && o->rtl_squelch_margin_db == 9);
    /* The level setter is the LEVEL setting. */
    assert(dsd_scan_mode_set_configured_squelch(o, s, configured) == 1);
    assert(o->rtl_squelch_mode == DSD_SQUELCH_MODE_LEVEL && level_is(o->rtl_squelch_level, configured));
    assert(dsd_scan_mode_set_configured_squelch_setting(o, s, NULL) == -1);

    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(s);
    free(o);
    free(s);
}

/* A row squelch is policy carried beside the acquisition settings: an omitted value inherits,
 * 0 switches the gate off for that row alone, and a threshold replaces the configured one only
 * while the row is on air. The RTL demodulator hears about it at the scope's entry points and
 * nowhere else -- never from prepare, which works on a temporary scope. */
static void
test_squelch_row_override_scope(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_RTL;
    o->rtl_dsp_bw_khz = 48;
    o->frame_dmr = 1;
    const double configured = dsd_squelch_level_from_sql(-80.0);
    const double row_level = dsd_squelch_level_from_sql(-60.0);
    o->rtl_squelch_level = configured;
    const dsd_rtl_stream_metrics_hooks hooks = {.set_channel_squelch = record_squelch_push};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_squelch_pushes = 0;

    dsd_scan_settings prepared;
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_P25, NULL, &prepared) == 0);
    assert(level_is(prepared.rtl_squelch_level, configured));
    assert(g_squelch_pushes == 0);
    /* Entering a row that carries no squelch leaves the demod where it already is. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(g_squelch_pushes == 0 && dsd_scan_mode_row_options(s) != NULL);

    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_SQUELCH;
    row.squelch_db = -60;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(level_is(o->rtl_squelch_level, row_level));
    assert(g_squelch_pushes == 1 && level_is(g_squelch_pushed, row_level));
    assert(level_is(dsd_scan_mode_configured_view(s)->rtl_squelch_level, configured));
    assert((dsd_scan_mode_option_fields(s) & DSD_SCAN_OPT_SQUELCH) != 0);
    assert(dsd_scan_mode_row_options(s)->squelch_db == -60);
    /* Reinstalling the same threshold is not a change the demod needs to hear about. */
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_squelch_pushes == 1);

    /* The row value is policy, not acquisition: it never restages a tune. */
    dsd_scan_settings before;
    dsd_scan_settings after;
    dsd_scan_settings_capture(o, s, &before);
    row.squelch_db = 0;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_squelch_is_off(o->rtl_squelch_level));
    assert(g_squelch_pushes == 2 && dsd_squelch_is_off(g_squelch_pushed));
    dsd_scan_settings_capture(o, s, &after);
    assert(dsd_scan_settings_equal(&before, &after, 1));
    assert(!level_is(before.rtl_squelch_level, after.rtl_squelch_level));

    /* A row without the bit inherits the configured threshold again. */
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(level_is(o->rtl_squelch_level, configured));
    assert(g_squelch_pushes == 3 && level_is(g_squelch_pushed, configured));

    /* prepare runs on a temporary scope and restores the live values: nothing is pushed. */
    row.squelch_db = -60;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_squelch_pushes == 4);
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_P25, NULL, &prepared) == 0);
    assert(level_is(prepared.rtl_squelch_level, configured));
    assert(level_is(o->rtl_squelch_level, row_level) && g_squelch_pushes == 4);

    /* An operator edit beneath the row changes the configured default and survives the row;
     * resume always re-pushes the effective level, because the edit itself may have pushed
     * the new default straight to the demod while the scope was suspended. */
    assert(dsd_scan_mode_suspend(o, s));
    assert(level_is(o->rtl_squelch_level, configured) && g_squelch_pushes == 4);
    const double edited = dsd_squelch_level_from_sql(-75.0);
    o->rtl_squelch_level = edited;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(level_is(o->rtl_squelch_level, row_level));
    assert(g_squelch_pushes == 5 && level_is(g_squelch_pushed, row_level));
    assert(level_is(dsd_scan_mode_configured_view(s)->rtl_squelch_level, edited));

    /* A row update installed while suspended is recorded and takes effect at resume. */
    assert(dsd_scan_mode_suspend(o, s));
    row.squelch_db = -50;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(level_is(o->rtl_squelch_level, edited) && g_squelch_pushes == 5);
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-50.0)));
    assert(g_squelch_pushes == 6 && level_is(g_squelch_pushed, dsd_squelch_level_from_sql(-50.0)));

    /* Frontend snapshots carry the row values without sharing live storage. */
    dsd_state* copy = (dsd_state*)calloc(1, sizeof(*copy));
    assert(copy);
    dsd_scan_mode_copy_snapshot(copy, s);
    assert(dsd_scan_mode_row_options(copy) != dsd_scan_mode_row_options(s));
    assert(dsd_scan_mode_row_options(copy)->squelch_db == -50);
    dsd_state_ext_free_all(copy);
    free(copy);

    /* Entering the next row drops the outgoing override, but the demod hears only the net
     * change once the row's own options are in: never the configured default in between. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(level_is(o->rtl_squelch_level, edited));
    assert(g_squelch_pushes == 6);
    row.squelch_db = -40;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_squelch_pushes == 7 && level_is(g_squelch_pushed, dsd_squelch_level_from_sql(-40.0)));
    /* A row with the same override hands the demod nothing at all. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_squelch_pushes == 7);
    /* A row that inherits hands it the default, once. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(g_squelch_pushes == 8 && level_is(g_squelch_pushed, edited));
    /* Two enters before the options still judge against what the demod held before the first. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(g_squelch_pushes == 8);
    /* Leaving restores the configured value; the demod already holds it. */
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_squelch_pushes == 9);
    dsd_scan_mode_leave(o, s);
    assert(level_is(o->rtl_squelch_level, edited));
    assert(g_squelch_pushes == 10 && level_is(g_squelch_pushed, edited));
    assert(dsd_scan_mode_row_options(s) == NULL);
    /* An enter whose options never came still settles against the pre-enter level on leave. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_squelch_pushes == 11);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    dsd_scan_mode_leave(o, s);
    assert(g_squelch_pushes == 12 && level_is(g_squelch_pushed, edited));

    /* A command that ends the scan while the scope is suspended for it (CONFIG_APPLY stopping the
     * scanner) leaves from the configured values already in dsd_opts. The demod was last told the
     * row's threshold, so leaving has to tell it the default even though dsd_opts did not move. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(level_is(g_squelch_pushed, dsd_squelch_level_from_sql(-40.0)));
    assert(dsd_scan_mode_suspend(o, s));
    const int before_suspended_leave = g_squelch_pushes;
    dsd_scan_mode_leave(o, s);
    assert(level_is(o->rtl_squelch_level, edited));
    assert(g_squelch_pushes == before_suspended_leave + 1 && level_is(g_squelch_pushed, edited));
    /* Entering a row while a command holds the scope suspended is the same story: the row's
     * options push even though dsd_opts reads the default before and after. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_scan_mode_suspend(o, s));
    const int before_suspended_enter = g_squelch_pushes;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(g_squelch_pushes == before_suspended_enter);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(g_squelch_pushes == before_suspended_enter + 1 && level_is(g_squelch_pushed, edited));
    dsd_scan_mode_leave(o, s);
    assert(g_squelch_pushes == before_suspended_enter + 1);

    /* A PCM input has no demodulator to push to, but the row still owns the threshold the
     * analog input monitor (-8) and its carrier stamp read from dsd_opts. */
    const int before_pcm = g_squelch_pushes;
    o->audio_in_type = AUDIO_IN_WAV;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-40.0)));
    assert(dsd_scan_mode_suspend(o, s));
    assert(dsd_scan_mode_resume(o, s) == 0);
    dsd_scan_mode_leave(o, s);
    assert(level_is(o->rtl_squelch_level, edited));
    assert(g_squelch_pushes == before_pcm);

    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* An operator squelch edit changes the configured default without suspending the scope. A row
 * override keeps its threshold (0); anything else takes the edit at once (1), and the caller
 * hands it to the demod. Nothing is pushed, and no acquisition setting is compared, either way. */
static void
test_configured_squelch_edit(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_RTL;
    o->frame_dmr = 1;
    o->rtl_squelch_level = dsd_squelch_level_from_sql(-80.0);
    const dsd_rtl_stream_metrics_hooks hooks = {.set_channel_squelch = record_squelch_push};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_squelch_pushes = 0;

    assert(dsd_scan_mode_set_configured_squelch(NULL, s, 0.0) == -1);
    /* No scope: dsd_opts is the configured default. */
    assert(dsd_scan_mode_set_configured_squelch(o, s, dsd_squelch_level_from_sql(-70.0)) == 1);
    assert(level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-70.0)));
    assert(dsd_scan_mode_set_configured_squelch(o, NULL, dsd_squelch_level_from_sql(-72.0)) == 1);
    assert(level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-72.0)));

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_SQUELCH;
    row.squelch_db = -60;
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_squelch_pushes == 1);
    /* Shadowed: the row keeps dsd_opts, the baseline takes the edit, the demod hears nothing. */
    assert(dsd_scan_mode_set_configured_squelch(o, s, dsd_squelch_level_from_sql(-75.0)) == 0);
    assert(level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-60.0)));
    assert(level_is(dsd_scan_mode_configured_view(s)->rtl_squelch_level, dsd_squelch_level_from_sql(-75.0)));
    assert(dsd_scan_mode_updating(s) == 0 && g_squelch_pushes == 1);
    /* The next row that inherits gets the edited default. */
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-75.0)));
    assert(g_squelch_pushes == 2 && level_is(g_squelch_pushed, dsd_squelch_level_from_sql(-75.0)));
    /* In force: both take it, and pushing is left to the caller. */
    assert(dsd_scan_mode_set_configured_squelch(o, s, 0.0) == 1);
    assert(dsd_squelch_is_off(o->rtl_squelch_level));
    assert(dsd_squelch_is_off(dsd_scan_mode_configured_view(s)->rtl_squelch_level));
    assert(g_squelch_pushes == 2);
    /* An edit between a row's enter and its options (the caller pushed it) is what the demod
     * holds when the options judge the change: a row overriding with that level pushes nothing. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_set_configured_squelch(o, s, dsd_squelch_level_from_sql(-60.0)) == 1);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(g_squelch_pushes == 2);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(g_squelch_pushes == 2 && level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-60.0)));
    /* Suspended: dsd_opts holds the configured values, and resume recaptures the edit. */
    assert(dsd_scan_mode_suspend(o, s));
    assert(dsd_scan_mode_set_configured_squelch(o, s, dsd_squelch_level_from_sql(-50.0)) == 1);
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(level_is(dsd_scan_mode_configured_view(s)->rtl_squelch_level, dsd_squelch_level_from_sql(-50.0)));
    dsd_scan_mode_leave(o, s);
    assert(level_is(o->rtl_squelch_level, dsd_squelch_level_from_sql(-50.0)));

    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* --- Issue #526: the NFM scan class --- */

_Static_assert(DSD_SCAN_MODE_NFM == 9, "nfm is reserved as class 9");

/* "nfm" is the one spelling: trimmed and case-insensitive like every class, with no aliases, and
 * the analog classes follow M17 so the bounds that used to stop at M17 now stop at the last one. */
static void
test_nfm_class_names(void) {
    dsd_scan_mode parsed = DSD_SCAN_MODE_INHERIT;
    assert(dsd_scan_mode_parse(" NfM ", &parsed) == 0 && parsed == DSD_SCAN_MODE_NFM);
    assert(strcmp(dsd_scan_mode_name(DSD_SCAN_MODE_NFM), "nfm") == 0);
    static const char* const aliases[] = {"fm", "analog", "wfm", "nbfm", "fm-conventional"};
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++) {
        assert(dsd_scan_mode_parse(aliases[i], &parsed) == -1);
    }
    assert(dsd_scan_mode_is_analog(DSD_SCAN_MODE_NFM));
    for (int m = DSD_SCAN_MODE_INHERIT; m <= DSD_SCAN_MODE_M17; m++) {
        assert(!dsd_scan_mode_is_analog((dsd_scan_mode)m));
    }
    assert(!dsd_scan_mode_is_analog((dsd_scan_mode)(DSD_SCAN_MODE_LAST + 1)));
    assert(strcmp(dsd_scan_mode_name((dsd_scan_mode)(DSD_SCAN_MODE_LAST + 1)), "") == 0);
}

static void
nfm_fixture(dsd_opts* o, dsd_state* s) {
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->pulse_digi_out_channels = 2;
    o->pulse_digi_rate_out = 8000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    o->analog_nfm_bandwidth_hz = 0;
    o->analog_am_bandwidth_hz = 7000;
    s->symbol_timing_symbol_rate_hz = 1234; /* no row records it: a leave must put it back */
}

/* An NFM row runs the analog FM monitor on a digital session and puts the digital decoders back
 * when it ends; the audio sink layout and the configured widths are never touched. */
static void
test_nfm_class_enters_analog_monitor(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    dsd_scan_settings baseline;
    dsd_scan_settings_capture(o, s, &baseline);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(dsd_scan_mode_active(s) == DSD_SCAN_MODE_NFM);
    assert(o->analog_only == 1 && o->monitor_input_audio == 1 && o->analog_demod == DSD_ANALOG_DEMOD_FM);
    assert(dsd_opts_is_analog_family(o));
    assert(!o->frame_dmr && !o->frame_p25p1 && !o->frame_nxdn48 && !o->frame_dstar && !o->frame_m17);
    assert(o->pulse_digi_out_channels == 2 && o->pulse_digi_rate_out == 8000);
    assert(o->analog_nfm_bandwidth_hz == 0 && o->analog_am_bandwidth_hz == 7000);
    /* The configured view still describes the digital session. */
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(s);
    assert(configured && configured->analog_only == 0 && configured->frame_dmr == 1);
    assert(dsd_scan_mode_configured_preset(o, s) == DSDCFG_MODE_DMR);
    /* NFM -> DMR -> NFM moves between the families through the scope alone. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_only == 0 && o->monitor_input_audio == 0 && o->frame_dmr == 1);
    assert(s->symbol_timing_symbol_rate_hz == 4800); /* the DMR row's timing records its symbol rate */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    dsd_scan_mode_leave(o, s);
    dsd_scan_settings restored;
    dsd_scan_settings_capture(o, s, &restored);
    assert(settings_identical(&baseline, &restored));
    assert(o->analog_only == 0 && o->frame_dmr == 1);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* The row width is an acquisition setting: it is applied with the row, a different width
 * restages the tune, and the configured width -- what a save would write -- never moves. */
static void
test_nfm_row_width_scope(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    o->analog_nfm_bandwidth_hz = 20000;
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_BANDWIDTH | DSD_SCAN_OPT_SQUELCH;
    row.channel_bw_hz = 12500;
    row.squelch_db = -60;

    /* prepare tunes with the row width and leaves nothing behind. */
    dsd_scan_settings prepared;
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_NFM, &row, &prepared) == 0);
    assert(prepared.analog_only == 1 && prepared.analog_nfm_bandwidth_hz == 12500);
    assert(o->analog_only == 0 && o->analog_nfm_bandwidth_hz == 20000);
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_NFM, NULL, &prepared) == 0);
    assert(prepared.analog_nfm_bandwidth_hz == 20000);
    /* A digital row ignores a width it cannot use (the parser never lets one through). */
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_DMR, NULL, &prepared) == 0);
    assert(prepared.analog_only == 0 && prepared.analog_nfm_bandwidth_hz == 20000);

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->analog_nfm_bandwidth_hz == 12500);
    assert(dsd_scan_mode_configured_view(s)->analog_nfm_bandwidth_hz == 20000);
    assert(dsd_scan_mode_option_fields(s) & DSD_SCAN_OPT_BANDWIDTH);
    dsd_scan_settings with_width;
    dsd_scan_settings_capture(o, s, &with_width);
    /* Unlike squelch, a width change is an acquisition change. */
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_nfm_bandwidth_hz == 20000);
    dsd_scan_settings without_width;
    dsd_scan_settings_capture(o, s, &without_width);
    assert(!dsd_scan_settings_equal(&with_width, &without_width, 0));
    without_width.analog_nfm_bandwidth_hz = 12500;
    assert(dsd_scan_settings_equal(&with_width, &without_width, 0));
    /* Only the width of the analog kind in force is (issue #524): the AM width filters nothing on an NFM row. */
    without_width.analog_am_bandwidth_hz = 5000;
    assert(dsd_scan_settings_equal(&with_width, &without_width, 0));
    /* A digital row runs its own channel profile: the widths it carries for the leave are no acquisition setting. */
    dsd_scan_settings digital_a;
    dsd_scan_settings digital_b;
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_DMR, NULL, &digital_a) == 0);
    digital_b = digital_a;
    digital_b.analog_nfm_bandwidth_hz = 8000;
    digital_b.analog_am_bandwidth_hz = 5000;
    assert(digital_a.analog_only == 0 && dsd_scan_settings_equal(&digital_a, &digital_b, 1));
    /* The symbol rate the timing records is no acquisition setting either (issue #1027). */
    digital_b = digital_a;
    digital_b.state_symbol_timing_symbol_rate_hz = digital_a.state_symbol_timing_symbol_rate_hz + 1234;
    assert(dsd_scan_settings_equal(&digital_a, &digital_b, 0) && dsd_scan_settings_equal(&digital_a, &digital_b, 1));
    assert(!settings_identical(&digital_a, &digital_b));

    /* Suspended, dsd_opts holds the configured width; resume puts the row's back, and an edit
     * the row shadows is no acquisition change. */
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_scan_mode_suspend(o, s));
    assert(o->analog_nfm_bandwidth_hz == 20000 && o->analog_only == 0);
    o->analog_nfm_bandwidth_hz = 18000;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->analog_nfm_bandwidth_hz == 12500);
    assert(dsd_scan_mode_configured_view(s)->analog_nfm_bandwidth_hz == 18000);
    /* Without a row width the configured edit reaches the row, and the tune must follow it. */
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_nfm_bandwidth_hz == 18000);
    assert(dsd_scan_mode_suspend(o, s));
    o->analog_nfm_bandwidth_hz = 16000;
    assert(dsd_scan_mode_resume(o, s) == 1);
    assert(o->analog_nfm_bandwidth_hz == 16000 && o->analog_only == 1);
    /* A digital row keeps the configured width in dsd_opts, and the next NFM row gets its own. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_nfm_bandwidth_hz == 16000 && o->analog_only == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(o->analog_nfm_bandwidth_hz == 16000);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->analog_nfm_bandwidth_hz == 12500);
    dsd_scan_mode_leave(o, s);
    assert(o->analog_nfm_bandwidth_hz == 16000 && o->analog_am_bandwidth_hz == 7000 && o->analog_only == 0);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* On an analog (-fA) session a typed digital row leaves the monitor and an NFM row returns to
 * it at the configured width unless the row sets its own; leave restores the analog session. */
static void
test_nfm_class_on_analog_session(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    o->analog_nfm_bandwidth_hz = 11250;
    dsd_scan_settings baseline;
    dsd_scan_settings_capture(o, s, &baseline);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_only == 0 && o->frame_p25p1 == 1);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_only == 1 && o->analog_nfm_bandwidth_hz == 11250);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_INHERIT) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_only == 1 && o->analog_nfm_bandwidth_hz == 11250);
    dsd_scan_mode_leave(o, s);
    dsd_scan_settings restored;
    dsd_scan_settings_capture(o, s, &restored);
    assert(settings_identical(&baseline, &restored));
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* An AM session (analog_demod AM, as the AM preset sets it, with its own AM width): an nfm row runs the FM demodulator at
 * its own width or the configured NFM width, and leaves the AM width alone; a typed digital row and an untyped row in
 * between switch AM -> NFM -> digital -> AM -> NFM, and the leave puts the AM session back with both widths. */
static void
test_nfm_class_on_am_session(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    o->analog_demod = DSD_ANALOG_DEMOD_AM;
    o->analog_am_bandwidth_hz = 10000;
    o->analog_nfm_bandwidth_hz = 11250;
    dsd_scan_settings baseline;
    dsd_scan_settings_capture(o, s, &baseline);
    assert(dsd_opts_analog_width_hz(o) == 10000);

    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_BANDWIDTH;
    row.channel_bw_hz = 12500;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->analog_only == 1 && o->analog_demod == DSD_ANALOG_DEMOD_FM && dsd_opts_analog_width_hz(o) == 12500);
    assert(o->analog_am_bandwidth_hz == 10000);
    assert(dsd_scan_mode_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM) == 10000);
    assert(dsd_scan_mode_configured_analog_width(o, s, DSD_ANALOG_DEMOD_FM) == 11250);

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_only == 0 && o->frame_p25p1 == 1);

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_INHERIT) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_only == 1 && o->analog_demod == DSD_ANALOG_DEMOD_AM && dsd_opts_analog_width_hz(o) == 10000);

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_FM && dsd_opts_analog_width_hz(o) == 11250);
    assert(o->analog_am_bandwidth_hz == 10000);

    dsd_scan_mode_leave(o, s);
    dsd_scan_settings restored;
    dsd_scan_settings_capture(o, s, &restored);
    assert(settings_identical(&baseline, &restored));
    assert(o->analog_demod == DSD_ANALOG_DEMOD_AM && dsd_opts_analog_width_hz(o) == 10000);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* The NFM width command edits the configured width without suspending the scope, like the squelch
 * setter: a row that sets its own width keeps it (0) while the baseline takes the edit, which the
 * next row without a width and the leave put in force; anything else takes it at once (1). */
static void
test_configured_nfm_width_edit(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    o->analog_nfm_bandwidth_hz = 20000;

    assert(dsd_scan_mode_set_configured_nfm_bandwidth(NULL, s, 12500) == -1);
    /* No scope: dsd_opts is the configured width. */
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(o, s, 18000) == 1 && o->analog_nfm_bandwidth_hz == 18000);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(o, NULL, 20000) == 1 && o->analog_nfm_bandwidth_hz == 20000);

    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_BANDWIDTH;
    row.channel_bw_hz = 12500;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    /* Shadowed: the row keeps its width in dsd_opts, the baseline takes the edit, nothing is suspended. */
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(o, s, 16000) == 0);
    assert(o->analog_nfm_bandwidth_hz == 12500);
    assert(dsd_scan_mode_configured_view(s)->analog_nfm_bandwidth_hz == 16000);
    assert(dsd_scan_mode_updating(s) == 0);
    /* The next row without a width runs the edited default. */
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_nfm_bandwidth_hz == 16000);
    /* In force: both take it, and the AM width is never touched. */
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(o, s, 0) == 1);
    assert(o->analog_nfm_bandwidth_hz == 0 && dsd_scan_mode_configured_view(s)->analog_nfm_bandwidth_hz == 0);
    assert(o->analog_am_bandwidth_hz == 7000);
    /* A digital row carries the configured width too, for the leave. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(o, s, 11250) == 1 && o->analog_nfm_bandwidth_hz == 11250);
    /* Suspended: dsd_opts holds the configured values, and resume recaptures the edit. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_scan_mode_suspend(o, s));
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(o, s, 8000) == 1 && o->analog_nfm_bandwidth_hz == 8000);
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->analog_nfm_bandwidth_hz == 12500);
    assert(dsd_scan_mode_configured_view(s)->analog_nfm_bandwidth_hz == 8000);
    dsd_scan_mode_leave(o, s);
    assert(o->analog_nfm_bandwidth_hz == 8000 && o->analog_only == 0 && o->frame_dmr == 1);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* Issue #524: the AM width command edits the configured AM width the same way. An nfm row sets no AM width of its own,
 * so under one the edit is not shadowed (1): under a live scope the baseline takes it as well as dsd_opts, so the next
 * row's options and the leave keep it rather than put back the width from before the edit, and an nfm row's own NFM
 * width is left as it is. (An am row's own width shadows it: test_am_row_width_scope().) */
static void
test_configured_am_width_edit(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    o->analog_demod = DSD_ANALOG_DEMOD_AM;
    o->analog_am_bandwidth_hz = 10000;
    o->analog_nfm_bandwidth_hz = 11250;

    assert(dsd_scan_mode_set_configured_analog_width(NULL, s, DSD_ANALOG_DEMOD_AM, 8000) == -1);
    /* No scope: dsd_opts is the configured width, and the NFM setter is this one for NFM. */
    assert(dsd_scan_mode_set_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM, 8000) == 1);
    assert(o->analog_am_bandwidth_hz == 8000 && o->analog_nfm_bandwidth_hz == 11250);
    assert(dsd_scan_mode_set_configured_analog_width(o, NULL, DSD_ANALOG_DEMOD_FM, 12500) == 1);
    assert(o->analog_nfm_bandwidth_hz == 12500 && o->analog_am_bandwidth_hz == 8000);

    /* An nfm row with its own width on the AM session: the AM edit is in force at once, the row keeps its width. */
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_BANDWIDTH;
    row.channel_bw_hz = 20000;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_FM && o->analog_nfm_bandwidth_hz == 20000);
    assert(dsd_scan_mode_set_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM, 15000) == 1);
    assert(o->analog_am_bandwidth_hz == 15000 && o->analog_nfm_bandwidth_hz == 20000);
    assert(dsd_scan_mode_configured_view(s)->analog_am_bandwidth_hz == 15000);
    assert(dsd_scan_mode_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM) == 15000);
    assert(dsd_scan_mode_updating(s) == 0);
    /* The next row's options restore the configured widths: the edit stays. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_INHERIT) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_AM && dsd_opts_analog_width_hz(o) == 15000);
    /* A typed digital row carries it for the leave. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(dsd_scan_mode_set_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM, 0) == 1);
    assert(o->analog_am_bandwidth_hz == 0 && dsd_scan_mode_configured_view(s)->analog_am_bandwidth_hz == 0);
    /* Suspended: dsd_opts holds the configured values, and resume recaptures the edit, which the digital row, filtering
       with no analog width, keeps in dsd_opts too. */
    assert(dsd_scan_mode_suspend(o, s));
    assert(dsd_scan_mode_set_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM, 5000) == 1);
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(dsd_scan_mode_configured_view(s)->analog_am_bandwidth_hz == 5000);
    assert(o->analog_am_bandwidth_hz == 5000 && o->analog_only == 0);
    dsd_scan_mode_leave(o, s);
    assert(o->analog_only == 1 && o->analog_demod == DSD_ANALOG_DEMOD_AM && o->analog_am_bandwidth_hz == 5000);
    assert(o->analog_nfm_bandwidth_hz == 12500);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* Issue #524: only the channel width of the analog kind in force filters the row, so only that width is an acquisition
 * setting. An nfm row runs the NFM width, on an AM session too, so an AM width a scoped command edits under it (a config
 * apply's am_bandwidth_hz) is no acquisition change: the resume leaves the row alone, and dsd_opts keeps the edit as the
 * baseline does. On a blank row of the AM session the AM width is in force and the NFM width the idle one, and a typed
 * digital row runs neither. */
static void
test_idle_analog_width_is_no_acquisition_change(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_ANALOG, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    o->analog_demod = DSD_ANALOG_DEMOD_AM;
    o->analog_am_bandwidth_hz = 10000;
    o->analog_nfm_bandwidth_hz = 11250;

    /* The comparison itself: the AM session's settings count the AM width only. */
    dsd_scan_settings am_a;
    dsd_scan_settings am_b;
    dsd_scan_settings_capture(o, s, &am_a);
    am_b = am_a;
    am_b.analog_nfm_bandwidth_hz = 16000;
    assert(dsd_scan_settings_equal(&am_a, &am_b, 1));
    am_b.analog_am_bandwidth_hz = 8000;
    assert(!dsd_scan_settings_equal(&am_a, &am_b, 1));

    /* An nfm row without a width of its own: the AM width is idle there, its NFM width is not. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_FM && dsd_opts_analog_width_hz(o) == 11250);
    assert(dsd_scan_mode_suspend(o, s));
    o->analog_am_bandwidth_hz = 15000;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_FM && dsd_opts_analog_width_hz(o) == 11250);
    assert(o->analog_am_bandwidth_hz == 15000);
    assert(dsd_scan_mode_configured_view(s)->analog_am_bandwidth_hz == 15000);
    assert(dsd_scan_mode_suspend(o, s));
    o->analog_nfm_bandwidth_hz = 12500;
    assert(dsd_scan_mode_resume(o, s) == 1);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_FM && dsd_opts_analog_width_hz(o) == 12500);

    /* A blank row of the AM session: the other way round. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_INHERIT) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_AM && dsd_opts_analog_width_hz(o) == 15000);
    assert(dsd_scan_mode_suspend(o, s));
    o->analog_nfm_bandwidth_hz = 16000;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->analog_nfm_bandwidth_hz == 16000 && dsd_opts_analog_width_hz(o) == 15000);
    assert(dsd_scan_mode_suspend(o, s));
    o->analog_am_bandwidth_hz = 8000;
    assert(dsd_scan_mode_resume(o, s) == 1);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_AM && dsd_opts_analog_width_hz(o) == 8000);

    /* A typed digital row runs neither width. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(dsd_scan_mode_suspend(o, s));
    o->analog_nfm_bandwidth_hz = 20000;
    o->analog_am_bandwidth_hz = 6000;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->analog_only == 0 && o->analog_nfm_bandwidth_hz == 20000 && o->analog_am_bandwidth_hz == 6000);
    dsd_scan_mode_leave(o, s);
    assert(o->analog_only == 1 && o->analog_demod == DSD_ANALOG_DEMOD_AM);
    assert(o->analog_am_bandwidth_hz == 6000 && o->analog_nfm_bandwidth_hz == 20000);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* --- Issue #526: the AM scan class --- */

_Static_assert(DSD_SCAN_MODE_AM == 10, "am is reserved as class 10");

/* "am" is the one spelling, trimmed and case-insensitive, with no aliases; it is an analog class whose demodulator is
 * the AM envelope detector, as nfm's is the FM discriminator, and the digital classes run neither. */
static void
test_am_class_names(void) {
    dsd_scan_mode parsed = DSD_SCAN_MODE_INHERIT;
    assert(dsd_scan_mode_parse(" aM ", &parsed) == 0 && parsed == DSD_SCAN_MODE_AM);
    assert(strcmp(dsd_scan_mode_name(DSD_SCAN_MODE_AM), "am") == 0);
    assert(dsd_scan_mode_is_analog(DSD_SCAN_MODE_AM) && dsd_scan_mode_is_analog(DSD_SCAN_MODE_NFM));
    assert(dsd_scan_mode_analog_kind(DSD_SCAN_MODE_AM) == DSD_ANALOG_DEMOD_AM);
    assert(dsd_scan_mode_analog_kind(DSD_SCAN_MODE_NFM) == DSD_ANALOG_DEMOD_FM);
    for (int m = DSD_SCAN_MODE_INHERIT; m <= DSD_SCAN_MODE_M17; m++) {
        assert(dsd_scan_mode_analog_kind((dsd_scan_mode)m) == -1);
    }
    assert(dsd_scan_mode_analog_kind((dsd_scan_mode)(DSD_SCAN_MODE_LAST + 1)) == -1);
    static const char* const refused[] = {"am-conventional", "a m", "amfm", "am2"};
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        assert(dsd_scan_mode_parse(refused[i], &parsed) == -1);
        assert(dsd_scan_mode_alias_hint(refused[i]) == NULL);
    }
    assert(dsd_scan_mode_alias_hint("am") == NULL);
    char names[128];
    assert(dsd_scan_mode_names_list(names, sizeof names) == 0);
    assert(strcmp(names, "p25, dmr, nxdn96, nxdn48, dpmr, dstar, ysf, m17, nfm, am, tetra-dmo") == 0);
}

/* An am row runs the AM monitor (the -fM preset: analog family, AM demodulator) over the saved baseline, whatever the
 * session: a digital one, an analog FM (-fA) one, where its leave returns to the FM monitor, and an AM (-fM) one. The
 * audio sink layout and both configured widths are never touched, and AM <-> NFM <-> digital rows move between the
 * demodulators and families through the scope alone. */
static void
test_am_class_enters_am_monitor(void) {
    static const dsdneoUserDecodeMode sessions[] = {DSDCFG_MODE_DMR, DSDCFG_MODE_ANALOG, DSDCFG_MODE_AM};
    for (size_t i = 0; i < sizeof(sessions) / sizeof(sessions[0]); i++) {
        dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
        dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
        assert(o && s);
        nfm_fixture(o, s);
        assert(dsd_apply_decode_mode_preset(sessions[i], DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
        o->analog_nfm_bandwidth_hz = 11250;
        const int sink_channels = o->pulse_digi_out_channels;
        const int sink_rate = o->pulse_digi_rate_out;
        dsd_scan_settings baseline;
        dsd_scan_settings_capture(o, s, &baseline);
        assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_AM) == 0);
        assert(dsd_scan_mode_options(o, s, NULL) == 0);
        assert(dsd_scan_mode_active(s) == DSD_SCAN_MODE_AM);
        assert(o->analog_only == 1 && o->monitor_input_audio == 1 && o->analog_demod == DSD_ANALOG_DEMOD_AM);
        assert(dsd_opts_is_analog_family(o) && dsd_opts_analog_width_hz(o) == 7000);
        assert(!o->frame_dmr && !o->frame_p25p1 && !o->frame_nxdn48 && !o->frame_dstar && !o->frame_m17);
        assert(o->pulse_digi_out_channels == sink_channels && o->pulse_digi_rate_out == sink_rate);
        assert(o->analog_nfm_bandwidth_hz == 11250 && o->analog_am_bandwidth_hz == 7000);
        assert(dsd_scan_mode_configured_preset(o, s) == sessions[i]);
        /* AM -> NFM -> DMR -> AM: each row runs its own demodulator at the configured width of its kind. */
        assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
        assert(dsd_scan_mode_options(o, s, NULL) == 0);
        assert(o->analog_only == 1 && o->analog_demod == DSD_ANALOG_DEMOD_FM && dsd_opts_analog_width_hz(o) == 11250);
        assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
        assert(dsd_scan_mode_options(o, s, NULL) == 0);
        assert(o->analog_only == 0 && o->analog_demod == DSD_ANALOG_DEMOD_FM && o->frame_dmr == 1);
        assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_AM) == 0);
        assert(dsd_scan_mode_options(o, s, NULL) == 0);
        assert(o->analog_only == 1 && o->analog_demod == DSD_ANALOG_DEMOD_AM && !o->frame_dmr);
        dsd_scan_mode_leave(o, s);
        dsd_scan_settings restored;
        dsd_scan_settings_capture(o, s, &restored);
        assert(settings_identical(&baseline, &restored));
        assert(dsd_infer_decode_mode_preset(o) == sessions[i]);
        dsd_state_ext_free_all(s);
        free(s);
        free(o);
    }
}

/* An am row's own width (--am-bandwidth-hz) is the AM width's, as an nfm row's is the NFM width's: prepare tunes with
 * it, the row runs it over the configured AM width, and the configured view -- what a save writes and the width
 * controls edit -- keeps the configured one. It shadows an edit of the configured AM width (0: the baseline takes it,
 * the row keeps its own until it leaves) but not one of the NFM width, which it does not run; a width change is an
 * acquisition change, and the leave puts the configured widths back, edits included. */
static void
test_am_row_width_scope(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    o->analog_nfm_bandwidth_hz = 20000;
    dsd_scan_option_values row = {0};
    row.present = DSD_SCAN_OPT_BANDWIDTH | DSD_SCAN_OPT_SQUELCH;
    row.channel_bw_hz = 8333;
    row.channel_bw_kind = DSD_ANALOG_DEMOD_AM;
    row.squelch_db = -60;

    dsd_scan_settings prepared;
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_AM, &row, &prepared) == 0);
    assert(prepared.analog_only == 1 && prepared.analog_demod == DSD_ANALOG_DEMOD_AM);
    assert(prepared.analog_am_bandwidth_hz == 8333 && prepared.analog_nfm_bandwidth_hz == 20000);
    assert(o->analog_only == 0 && o->analog_am_bandwidth_hz == 7000);
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_AM, NULL, &prepared) == 0);
    assert(prepared.analog_am_bandwidth_hz == 7000);

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_AM) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->analog_am_bandwidth_hz == 8333 && o->analog_nfm_bandwidth_hz == 20000
           && dsd_opts_analog_width_hz(o) == 8333);
    assert(dsd_scan_mode_configured_view(s)->analog_am_bandwidth_hz == 7000);
    assert(dsd_scan_mode_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM) == 7000);
    dsd_scan_settings with_width;
    dsd_scan_settings_capture(o, s, &with_width);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_am_bandwidth_hz == 7000);
    dsd_scan_settings without_width;
    dsd_scan_settings_capture(o, s, &without_width);
    assert(!dsd_scan_settings_equal(&with_width, &without_width, 0));
    without_width.analog_nfm_bandwidth_hz = 12500;
    without_width.analog_am_bandwidth_hz = 8333;
    assert(dsd_scan_settings_equal(&with_width, &without_width, 0));

    /* The row's own AM width shadows an AM edit and none of the NFM width. */
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(dsd_scan_mode_set_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM, 10000) == 0);
    assert(o->analog_am_bandwidth_hz == 8333 && dsd_scan_mode_configured_view(s)->analog_am_bandwidth_hz == 10000);
    assert(dsd_scan_mode_updating(s) == 0);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(o, s, 16000) == 1 && o->analog_nfm_bandwidth_hz == 16000);
    /* A suspended edit: dsd_opts holds the configured widths, and resume puts the row's back. */
    assert(dsd_scan_mode_suspend(o, s));
    assert(o->analog_am_bandwidth_hz == 10000 && o->analog_only == 0);
    o->analog_am_bandwidth_hz = 12000;
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(o->analog_am_bandwidth_hz == 8333 && dsd_scan_mode_configured_view(s)->analog_am_bandwidth_hz == 12000);
    /* A row without a width of its own runs the edited default, and a nfm row after it its own NFM width. */
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->analog_am_bandwidth_hz == 12000);
    dsd_scan_option_values nfm_row = {0};
    nfm_row.present = DSD_SCAN_OPT_BANDWIDTH;
    nfm_row.channel_bw_hz = 12500;
    nfm_row.channel_bw_kind = DSD_ANALOG_DEMOD_FM;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_options(o, s, &nfm_row) == 0);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_FM && o->analog_nfm_bandwidth_hz == 12500);
    assert(o->analog_am_bandwidth_hz == 12000);
    /* The nfm row shadows an NFM edit and no AM edit. */
    assert(dsd_scan_mode_set_configured_analog_width(o, s, DSD_ANALOG_DEMOD_AM, 9000) == 1);
    assert(dsd_scan_mode_set_configured_nfm_bandwidth(o, s, 18000) == 0 && o->analog_nfm_bandwidth_hz == 12500);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_AM) == 0);
    assert(dsd_scan_mode_options(o, s, &row) == 0);
    assert(o->analog_demod == DSD_ANALOG_DEMOD_AM && o->analog_am_bandwidth_hz == 8333);
    assert(o->analog_nfm_bandwidth_hz == 18000);
    dsd_scan_mode_leave(o, s);
    assert(o->analog_only == 0 && o->frame_dmr == 1);
    assert(o->analog_am_bandwidth_hz == 9000 && o->analog_nfm_bandwidth_hz == 18000);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* --- Issue #583: the landing decision a row's timing used, which the engine attaches the digital family by --- */

/* What the stream answers for whether the work outstanding lands a family, and how often it was asked. */
static int g_after_pending_answer;
static int g_after_pending_reads;

static int
fake_family_landing_after_pending(void) {
    g_after_pending_reads++;
    return g_after_pending_answer;
}

/* A front end on CQPSK at 78125 Hz, where the FSK discriminator is resampled to 48 kHz, whether the digital family lands
 * or a profile takes it there. */
static unsigned int
fake_live_output_rate(void) {
    return 78125U;
}

static unsigned int
fake_output_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz, int cqpsk_explicit) {
    (void)symbol_rate_hz;
    (void)cqpsk_explicit;
    if (family != DSD_RX_FAMILY_DIGITAL) {
        return 0U;
    }
    return cqpsk_enable > 0 ? 78125U : 48000U;
}

/* A row timed while analog work is outstanding is timed for the digital family's landing and records it; its later
 * timings keep that landing without asking the stream again, even once the work has failed, until the engine spends
 * the decision on the row's retune. Entering or staging a row starts a new decision; an analog row, a row off RTL
 * input and a row whose tune lands no family record 0, the last timed for the output its profile runs; a resume re-times the row and records what it used. */
static void
test_row_timing_records_its_landing_decision(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_RTL;
    o->rtl_dsp_bw_khz = 48;
    o->frame_dmr = 1;
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = fake_live_output_rate,
                                                .family_landing_after_pending = fake_family_landing_after_pending,
                                                .output_rate_for_family = fake_output_rate_for_family};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    assert(dsd_scan_mode_timed_digital_family(s) == 0 && dsd_scan_mode_take_timed_digital_family(s) == 0);

    g_after_pending_answer = 1;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(s->samplesPerSymbol == 10 && dsd_scan_mode_timed_digital_family(s) == 1);
    /* The outstanding analog work fails before the row's retune is prepared. */
    g_after_pending_answer = 0;
    g_after_pending_reads = 0;
    assert(dsd_scan_mode_symbol_timing_rate_hz(o, s, 4800, 0) == 48000);
    assert(g_after_pending_reads == 0 && dsd_scan_mode_timed_digital_family(s) == 1);
    assert(dsd_scan_mode_suspend(o, s));
    (void)dsd_scan_mode_resume(o, s);
    assert(s->samplesPerSymbol == 10 && dsd_scan_mode_timed_digital_family(s) == 1);
    assert(dsd_scan_mode_take_timed_digital_family(s) == 1);
    assert(dsd_scan_mode_timed_digital_family(s) == 0 && dsd_scan_mode_take_timed_digital_family(s) == 0);
    /* Spent: the row's next timing asks the stream again, and with no family to land times it for the discriminator its
       own profile takes the front end to, not for the CQPSK output that runs. */
    assert(dsd_scan_mode_symbol_timing_rate_hz(o, s, 4800, 0) == 48000);
    assert(g_after_pending_reads == 1 && dsd_scan_mode_timed_digital_family(s) == 0);
    o->m17encoder = 1; /* its monitor takes no digital profile */
    assert(dsd_scan_mode_symbol_timing_rate_hz(o, s, 4800, 0) == 78125);
    o->m17encoder = 0;

    /* A decision no retune spent does not outlive its row. */
    g_after_pending_answer = 1;
    assert(dsd_scan_mode_symbol_timing_rate_hz(o, s, 4800, 0) == 48000 && dsd_scan_mode_timed_digital_family(s) == 1);
    g_after_pending_answer = 0;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(s->samplesPerSymbol == 10 && dsd_scan_mode_timed_digital_family(s) == 0);
    /* The same row on CQPSK keeps the complex rate. */
    assert(dsd_scan_mode_symbol_timing_rate_hz(o, s, 4800, 1) == 78125);
    /* A -Y row staged for its tune records its decision in the live scope, for the retune prepared next. */
    g_after_pending_answer = 1;
    dsd_scan_settings prepared;
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_DMR, NULL, &prepared) == 0);
    assert(prepared.state_samplesPerSymbol == 10 && dsd_scan_mode_timed_digital_family(s) == 1);
    /* An analog row has no symbol clock, and a blank row no timing of its own. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    assert(dsd_scan_mode_timed_digital_family(s) == 0);
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_DMR, NULL, &prepared) == 0);
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_INHERIT, NULL, &prepared) == 0);
    assert(dsd_scan_mode_timed_digital_family(s) == 0);
    /* Off RTL input the input's rate times the row. */
    o->audio_in_type = AUDIO_IN_WAV;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_timed_digital_family(s) == 0);
    dsd_scan_mode_leave(o, s);
    assert(dsd_scan_mode_timed_digital_family(s) == 0 && dsd_scan_mode_take_timed_digital_family(s) == 0);

    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* Issue #1195: a typed digital row lands the digital family on an analog session too, -fA or -fM, so it is timed for
 * that landing and records the decision, staged for its tune and committed, and its resume times it there again. The
 * session's own monitor and an nfm row have no symbol clock and record nothing. */
static void
test_digital_row_on_an_analog_session_is_timed_for_the_digital_landing(dsdneoUserDecodeMode session) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_RTL;
    o->rtl_dsp_bw_khz = 48;
    assert(dsd_apply_decode_mode_preset(session, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    assert(dsd_opts_is_analog_family(o));
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = fake_live_output_rate,
                                                .family_landing_after_pending = fake_family_landing_after_pending,
                                                .output_rate_for_family = fake_output_rate_for_family};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_after_pending_answer = 1;
    assert(dsd_scan_mode_symbol_timing_rate_hz(o, s, 4800, 0) == 78125);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0 && dsd_scan_mode_timed_digital_family(s) == 0);

    dsd_scan_settings prepared;
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_DMR, NULL, &prepared) == 0);
    assert(prepared.state_samplesPerSymbol == 10 && dsd_scan_mode_timed_digital_family(s) == 1);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(s->samplesPerSymbol == 10 && dsd_scan_mode_timed_digital_family(s) == 1);
    assert(dsd_scan_mode_suspend(o, s));
    (void)dsd_scan_mode_resume(o, s);
    assert(s->samplesPerSymbol == 10 && dsd_scan_mode_take_timed_digital_family(s) == 1);
    /* On the digital family the row's next timing takes the rate its profile runs, and lands no family. */
    g_after_pending_answer = 0;
    assert(dsd_scan_mode_symbol_timing_rate_hz(o, s, 4800, 0) == 48000 && dsd_scan_mode_timed_digital_family(s) == 0);
    dsd_scan_mode_leave(o, s);
    assert(dsd_opts_is_analog_family(o));

    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* DSD_NEO_CQPSK as the fake front end below applies it where the digital family lands: -1 unset, else the CQPSK state
 * it forces unless the choice is a trunk-scan target's own. */
static int g_fake_cqpsk_env = -1;

/* A front end left on CQPSK at 78125 Hz: a landing on CQPSK runs there, one on the FSK discriminator is resampled to
 * 48 kHz. */
static unsigned int
fake_cqpsk_landing_rate_for_family(int family, int cqpsk_enable, int symbol_rate_hz, int cqpsk_explicit) {
    (void)symbol_rate_hz;
    if (family != DSD_RX_FAMILY_DIGITAL) {
        return 0U;
    }
    const int landing_cqpsk = (g_fake_cqpsk_env >= 0 && !cqpsk_explicit) ? g_fake_cqpsk_env : cqpsk_enable;
    return landing_cqpsk > 0 ? 78125U : 48000U;
}

/* Issue #583: a P25 trunk-scan target with modulation=auto that learned CQPSK is timed on resume for the CQPSK it runs,
 * the state dsd_scan_mode_resume() puts back, not for the preset's C4FM the scope applies on the way. With a retune
 * that carries the digital family still outstanding the row is timed for that family's landing, where the target's
 * own choice stands over DSD_NEO_CQPSK=1: timed with the preset's C4FM it would get the FSK discriminator's 48 kHz
 * (10 samples per 4800 Bd symbol) where it runs CQPSK at 78125 Hz (16), and on its Phase 2 channel 8 samples per 6000
 * Bd symbol where it gets 13. A scoped command (the DMR inversion edited under the suspended scope) changes the row, so
 * the resume keeps the timing it computed. */
static void
test_resume_times_the_learned_modulation(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_RTL;
    o->rtl_dsp_bw_khz = 48;
    o->trunk_scan_enabled = 1;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_P25P1, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = fake_live_output_rate,
                                                .family_landing_after_pending = fake_family_landing_after_pending,
                                                .output_rate_for_family = fake_cqpsk_landing_rate_for_family};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_fake_cqpsk_env = 1;
    g_after_pending_answer = 1;

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    dsd_scan_mode_target_modulation(s, DSD_SCAN_MODULATION_AUTO);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    /* The target learned CQPSK on its control channel, and its switch timed it for that (trunk_scan.c). */
    s->rf_mod = 1;
    s->samplesPerSymbol = 16;
    s->symbolCenter = dsd_opts_symbol_center(16);
    assert(dsd_scan_mode_suspend(o, s));
    o->inverted_dmr = !o->inverted_dmr;
    assert(dsd_scan_mode_resume(o, s) == 1);
    assert(s->rf_mod == 1);
    assert(s->samplesPerSymbol == 16 && s->symbolCenter == dsd_opts_symbol_center(16));
    assert(dsd_scan_mode_timed_digital_family(s) == 1);

    /* On its Phase 2 channel the resume keeps the 6000 Bd profile, timed for the same CQPSK. */
    s->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
    s->samplesPerSymbol = 13;
    assert(dsd_scan_mode_suspend(o, s));
    o->inverted_dmr = !o->inverted_dmr;
    assert(dsd_scan_mode_resume(o, s) == 1);
    assert(s->rf_mod == 1 && s->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    assert(s->samplesPerSymbol == 13);

    dsd_scan_mode_leave(o, s);
    g_fake_cqpsk_env = -1;
    g_after_pending_answer = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* The scope's rule for a trunk-scan target's own CQPSK choice (issue #583), which a live republish of the row asks
 * with dsd_scan_mode_cqpsk_explicit(): P25 with a modulation value, and DMR or NXDN at either rate, under
 * --trunk-scan; not a P25 target with no modulation, an analog row, a -Y row, nor without a scope or options. With it
 * comes the CQPSK state the row lands with: a P25 target's is the modulation its decoder runs, a DMR or NXDN target's
 * is CQPSK off whatever rf_mod a -mq lock left it on (the FSK its GFSK chain always lands), and a row that makes no
 * choice of its own lands with the decoder's, which DSD_NEO_CQPSK then overrides when set. */
static void
test_scope_cqpsk_explicit_rule(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->trunk_scan_enabled = 1;
    int cqpsk = -1;
    assert(dsd_scan_mode_cqpsk_explicit(o, s, &cqpsk) == 0 && cqpsk == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    s->rf_mod = 1;
    assert(dsd_scan_mode_cqpsk_explicit(o, s, &cqpsk) == 0 && cqpsk == 1);
    static const dsd_scan_modulation own[] = {DSD_SCAN_MODULATION_AUTO, DSD_SCAN_MODULATION_C4FM,
                                              DSD_SCAN_MODULATION_CQPSK};
    for (size_t i = 0; i < sizeof own / sizeof own[0]; i++) {
        dsd_scan_mode_target_modulation(s, own[i]);
        for (int rf_mod = 0; rf_mod <= 1; rf_mod++) {
            s->rf_mod = rf_mod;
            cqpsk = -1;
            assert(dsd_scan_mode_cqpsk_explicit(o, s, &cqpsk) == 1 && cqpsk == rf_mod);
        }
    }
    assert(dsd_scan_mode_cqpsk_explicit(o, s, NULL) == 1);
    assert(dsd_scan_mode_cqpsk_explicit(NULL, s, &cqpsk) == 0);
    static const dsd_scan_mode gfsk[] = {DSD_SCAN_MODE_DMR,  DSD_SCAN_MODE_NXDN96, DSD_SCAN_MODE_NXDN48,
                                         DSD_SCAN_MODE_DPMR, DSD_SCAN_MODE_DSTAR,  DSD_SCAN_MODE_YSF,
                                         DSD_SCAN_MODE_M17};
    for (size_t i = 0; i < sizeof gfsk / sizeof gfsk[0]; i++) {
        assert(dsd_scan_mode_enter(o, s, gfsk[i]) == 0);
        s->rf_mod = 1;
        cqpsk = -1;
        assert(dsd_scan_mode_cqpsk_explicit(o, s, &cqpsk) == 1 && cqpsk == 0);
    }
    /* Issue #890: a TETRA DMO target lands the CQPSK chain, whatever modulation the decoder is on. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_TETRA_DMO) == 0);
    for (int rf_mod = 0; rf_mod <= 2; rf_mod++) {
        s->rf_mod = rf_mod;
        cqpsk = -1;
        assert(dsd_scan_mode_cqpsk_explicit(o, s, &cqpsk) == 1 && cqpsk == 1);
    }
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NFM) == 0);
    s->rf_mod = 1;
    assert(dsd_scan_mode_cqpsk_explicit(o, s, &cqpsk) == 0 && cqpsk == 1);
    o->trunk_scan_enabled = 0;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    s->rf_mod = 1;
    assert(dsd_scan_mode_cqpsk_explicit(o, s, &cqpsk) == 0 && cqpsk == 1);
    dsd_scan_mode_leave(o, s);
    o->trunk_scan_enabled = 1;
    s->rf_mod = 0;
    assert(dsd_scan_mode_cqpsk_explicit(o, s, &cqpsk) == 0 && cqpsk == 0);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* Issue #583: a DMR or NXDN trunk-scan target runs the FSK discriminator, the CQPSK choice the engine's GFSK chain
 * makes its own, also when a -mq lock leaves the decoder's rf_mod on CQPSK (a target with no modulation). With a
 * retune that carries the digital family outstanding, on a front end left on CQPSK at 78125 Hz under DSD_NEO_CQPSK=0,
 * the target's entry and a scoped command's resume time it for the FSK discriminator's 48 kHz landing (10 samples per
 * 4800 Bd symbol, 20 per 2400 Bd one), not for CQPSK at 78125 Hz (16 or 33): the rate the target's GFSK retune lands
 * and the republish after the resume asks for. A caller's own CQPSK state gives way to the target's choice, so whatever
 * state it times the target with, the timing is the one that landing runs at. */
static void
test_gfsk_target_timed_for_its_fsk_landing(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_RTL;
    o->rtl_dsp_bw_khz = 48;
    o->trunk_scan_enabled = 1;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    /* -mq */
    dsd_scan_mode_apply_modulation(o, DSD_SCAN_MODE_P25, DSD_SCAN_MODULATION_CQPSK);
    s->rf_mod = 1;
    const dsd_rtl_stream_metrics_hooks hooks = {.output_rate_hz = fake_live_output_rate,
                                                .family_landing_after_pending = fake_family_landing_after_pending,
                                                .output_rate_for_family = fake_cqpsk_landing_rate_for_family};
    dsd_rtl_stream_metrics_hooks_set(&hooks);
    g_fake_cqpsk_env = 0;
    g_after_pending_answer = 1;

    static const struct {
        dsd_scan_mode mode;
        int symbol_rate_hz;
    } targets[] = {
        {DSD_SCAN_MODE_DMR, 4800},
        {DSD_SCAN_MODE_NXDN96, 4800},
        {DSD_SCAN_MODE_NXDN48, 2400},
    };

    for (size_t i = 0; i < sizeof targets / sizeof targets[0]; i++) {
        const int fsk_sps = dsd_opts_compute_sps_rate(o, targets[i].symbol_rate_hz, 48000);
        assert(fsk_sps != dsd_opts_compute_sps_rate(o, targets[i].symbol_rate_hz, 78125));
        assert(dsd_scan_mode_enter(o, s, targets[i].mode) == 0);
        assert(dsd_scan_mode_options(o, s, NULL) == 0);
        /* The -mq lock keeps the decoder on CQPSK: only the target's own choice says FSK. */
        assert(s->rf_mod == 1);
        assert(s->samplesPerSymbol == fsk_sps && dsd_scan_mode_timed_digital_family(s) == 1);
        assert(dsd_scan_mode_symbol_timing_rate_hz(o, s, targets[i].symbol_rate_hz, 1) == 48000);
        assert(dsd_scan_mode_suspend(o, s));
        o->inverted_dmr = !o->inverted_dmr;
        (void)dsd_scan_mode_resume(o, s);
        assert(s->rf_mod == 1);
        assert(s->samplesPerSymbol == fsk_sps && s->symbolCenter == dsd_opts_symbol_center(fsk_sps));
    }

    dsd_scan_mode_leave(o, s);
    g_fake_cqpsk_env = -1;
    g_after_pending_answer = 0;
    dsd_rtl_stream_metrics_hooks_set(NULL);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* A TETRA session (-fT) whose conventional scan visits a typed row, which clears frame_tetra, decodes TETRA again on an
 * inherited row and once the scan ends: frame_tetra is a decoder flag like the others, captured, restored and compared
 * with them. */
static void
test_tetra_session_survives_typed_rows(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->pulse_digi_out_channels = 1;
    o->pulse_digi_rate_out = 8000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    assert(o->frame_tetra == 1 && o->frame_dmr == 0);
    dsd_scan_settings baseline;
    dsd_scan_settings_capture(o, s, &baseline);

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->frame_tetra == 0 && o->frame_dmr == 1);
    assert(dsd_scan_mode_configured_preset(o, s) == DSDCFG_MODE_TETRA);
    dsd_scan_settings dmr_row;
    dsd_scan_settings_capture(o, s, &dmr_row);
    assert(!dsd_scan_settings_equal(&baseline, &dmr_row, 0));

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_INHERIT) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->frame_tetra == 1 && o->frame_dmr == 0);

    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    dsd_scan_mode_leave(o, s);
    dsd_scan_settings restored;
    dsd_scan_settings_capture(o, s, &restored);
    assert(o->frame_tetra == 1 && o->frame_dmr == 0 && settings_identical(&baseline, &restored));

    /* Only frame_tetra differs: another decoder set, which re-acquires. */
    o->frame_tetra = 0;
    dsd_scan_settings without;
    dsd_scan_settings_capture(o, s, &without);
    assert(!dsd_scan_settings_equal(&baseline, &without, 0));
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* --- Issue #890: the TETRA DMO scan class --- */

_Static_assert(DSD_SCAN_MODE_TETRA_DMO == 11 && DSD_SCAN_MODE_LAST == DSD_SCAN_MODE_TETRA_DMO,
               "tetra-dmo is appended as class 11, the last one");

/* "tetra-dmo" is the one spelling, trimmed and case-insensitive; a digital class (no analog demodulator) on TETRA's own
 * profile, 18000 sym/s over four levels, which an inherited row parked on that hunt profile recovers too. */
static void
test_tetra_dmo_class_names(void) {
    dsd_scan_mode parsed = DSD_SCAN_MODE_INHERIT;
    assert(dsd_scan_mode_parse(" TETRA-dmo ", &parsed) == 0 && parsed == DSD_SCAN_MODE_TETRA_DMO);
    assert(strcmp(dsd_scan_mode_name(DSD_SCAN_MODE_TETRA_DMO), "tetra-dmo") == 0);
    static const char* const refused[] = {"tetra", "tetra-dmo-conventional", "tetradmo", "dmo"};
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        assert(dsd_scan_mode_parse(refused[i], &parsed) == -1);
    }
    assert(!dsd_scan_mode_is_analog(DSD_SCAN_MODE_TETRA_DMO));
    assert(dsd_scan_mode_analog_kind(DSD_SCAN_MODE_TETRA_DMO) == -1);
    const dsd_decode_mode_profile profile = dsd_scan_mode_profile(DSD_SCAN_MODE_TETRA_DMO);
    assert(profile.symbol_rate_hz == 18000 && profile.levels == 4
           && profile.sps_profile_index == DSD_FRAME_SYNC_SPS_PROFILE_18000_4);
}

/* A tetra-dmo row runs the TETRA preset over the saved baseline: the TETRA decoder and its CQPSK modulation, timed for
 * 18000 sym/s, and its leave puts the configured DMR session back; on a TETRA session the row keeps what the decoder
 * holds, which every other typed row leaves. */
static void
test_tetra_dmo_class_enters_tetra(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 72000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->pulse_digi_out_channels = 2;
    o->pulse_digi_rate_out = 8000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DMR, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    dsd_scan_settings baseline;
    dsd_scan_settings_capture(o, s, &baseline);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_TETRA_DMO) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(dsd_scan_mode_active(s) == DSD_SCAN_MODE_TETRA_DMO);
    assert(o->frame_tetra == 1 && o->frame_dmr == 0 && o->frame_p25p1 == 0 && o->analog_only == 0);
    assert(o->mod_qpsk == 1 && s->rf_mod == 1);
    assert(s->samplesPerSymbol == 4 && s->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_18000_4);
    assert(dsd_scan_mode_effective_profile(o, s).symbol_rate_hz == 18000);
    assert(o->pulse_digi_out_channels == 2 && o->pulse_digi_rate_out == 8000);
    assert(dsd_scan_mode_configured_preset(o, s) == DSDCFG_MODE_DMR);
    dsd_scan_mode_leave(o, s);
    dsd_scan_settings restored;
    dsd_scan_settings_capture(o, s, &restored);
    assert(o->frame_tetra == 0 && o->frame_dmr == 1 && settings_identical(&baseline, &restored));

    /* On a TETRA session the row keeps the decoder's state extension. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    static int marker = 0; /* outlives the state slot that points at it */
    assert(dsd_state_ext_set(s, DSD_STATE_EXT_PROTO_TETRA, &marker, NULL) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_TETRA_DMO) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->frame_tetra == 1 && DSD_STATE_EXT_GET_AS(int, s, DSD_STATE_EXT_PROTO_TETRA) == &marker);
    dsd_scan_mode_leave(o, s);
    assert(o->frame_tetra == 1 && DSD_STATE_EXT_GET_AS(int, s, DSD_STATE_EXT_PROTO_TETRA) == &marker);
    (void)dsd_state_ext_set(s, DSD_STATE_EXT_PROTO_TETRA, NULL, NULL);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* Issue #890 B2: a target's modulation auto starts each class on the class's own modulation, not GFSK for every class
 * but P25: C4FM for P25, YSF, M17 and dPMR, GFSK for DMR, NXDN and D-STAR, QPSK for TETRA DMO. Auto releases a -m lock,
 * as it always has. */
static void
test_auto_modulation_is_the_class_own(void) {
    static const struct {
        dsd_scan_mode mode;
        int rf_mod;
    } classes[] = {
        {DSD_SCAN_MODE_P25, 0},    {DSD_SCAN_MODE_YSF, 0},   {DSD_SCAN_MODE_M17, 0},
        {DSD_SCAN_MODE_DPMR, 0},   {DSD_SCAN_MODE_DMR, 2},   {DSD_SCAN_MODE_NXDN96, 2},
        {DSD_SCAN_MODE_NXDN48, 2}, {DSD_SCAN_MODE_DSTAR, 2}, {DSD_SCAN_MODE_TETRA_DMO, 1},
    };

    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    assert(o);
    for (size_t i = 0; i < sizeof classes / sizeof classes[0]; i++) {
        assert(dsd_scan_mode_auto_rf_mod(classes[i].mode) == classes[i].rf_mod);
        o->mod_cli_lock = 1;
        o->mod_c4fm = classes[i].rf_mod != 0;
        o->mod_qpsk = classes[i].rf_mod != 1;
        o->mod_gfsk = classes[i].rf_mod != 2;
        dsd_scan_mode_apply_modulation(o, classes[i].mode, DSD_SCAN_MODULATION_AUTO);
        assert(o->mod_cli_lock == 0);
        assert(o->mod_c4fm == (classes[i].rf_mod == 0) && o->mod_qpsk == (classes[i].rf_mod == 1)
               && o->mod_gfsk == (classes[i].rf_mod == 2));
        assert(dsd_opts_modulation(o) == classes[i].rf_mod);
    }
    /* An explicit value stands whatever the class. */
    dsd_scan_mode_apply_modulation(o, DSD_SCAN_MODE_YSF, DSD_SCAN_MODULATION_GFSK);
    assert(o->mod_cli_lock == 1 && o->mod_gfsk == 1 && o->mod_c4fm == 0);
    free(o);
}

/* Issue #890: a session whose decoder set no preset names (TETRA beside DMR), captured while the hunt was parked on
 * TETRA's 18000/4 profile, restores that profile, as the other hunt profiles are restored, not the 4800/4 default an
 * unnamed set gets. */
static void
test_inherited_tetra_profile_recovered(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->frame_tetra = 1;
    o->frame_dmr = 1;
    assert(dsd_infer_decode_mode_preset(o) == DSDCFG_MODE_AUTO);
    s->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_18000_4;
    const dsd_decode_mode_profile profile = dsd_scan_mode_effective_profile(o, s);
    assert(profile.symbol_rate_hz == 18000 && profile.sps_profile_index == DSD_FRAME_SYNC_SPS_PROFILE_18000_4);
    free(s);
    free(o);
}

static int g_tetra_ext_cleanups;

static void
count_tetra_ext_cleanup(void* ptr) {
    g_tetra_ext_cleanups++;
    free(ptr);
}

/* A typed row staged for its tune (dsd_scan_mode_prepare(), as channel_scan_start_row() stages it before preparation
 * steps and a tune that can still fail) leaves the TETRA session whole: the staged settings run no TETRA decoder, but
 * the session keeps its decoder flag, its state extension, the burst the frame sync captured for it and its
 * publication until the row commits (dsd_scan_mode_enter()), which leaves TETRA as the row's preset does. A transition
 * that fails before its commit therefore goes back to the TETRA session as it was. */
static void
test_tetra_session_survives_row_staging(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    int* ext = (int*)calloc(1, sizeof(int));
    assert(o && s && ext);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->pulse_digi_out_channels = 1;
    o->pulse_digi_rate_out = 8000;
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_TETRA, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    assert(dsd_state_ext_set(s, DSD_STATE_EXT_PROTO_TETRA, ext, count_tetra_ext_cleanup) == 0);
    g_tetra_ext_cleanups = 0;
    s->tetra_sync.polarity = 1;
    s->tetra_pub.generation = 4U;
    s->tetra_pub.mode = DSD_TETRA_MODE_TMO_DOWNLINK;

    dsd_scan_settings staged;
    assert(dsd_scan_mode_prepare(o, s, DSD_SCAN_MODE_DMR, NULL, &staged) == 0);
    assert(staged.frame_tetra == 0 && staged.frame_dmr == 1);
    assert(o->frame_tetra == 1 && o->frame_dmr == 0);
    assert(dsd_state_ext_get(s, DSD_STATE_EXT_PROTO_TETRA) == ext && g_tetra_ext_cleanups == 0);
    assert(s->tetra_sync.polarity == 1 && s->tetra_pub.mode == DSD_TETRA_MODE_TMO_DOWNLINK
           && s->tetra_pub.generation == 4U);

    /* The commit: the row runs, TETRA is left. */
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(o->frame_tetra == 0 && o->frame_dmr == 1);
    assert(dsd_state_ext_get(s, DSD_STATE_EXT_PROTO_TETRA) == NULL && g_tetra_ext_cleanups == 1);
    assert(s->tetra_sync.polarity == 0 && s->tetra_pub.mode == DSD_TETRA_MODE_NONE && s->tetra_pub.generation == 5U);
    dsd_scan_mode_leave(o, s);
    assert(o->frame_tetra == 1 && o->frame_dmr == 0);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* The policies a preview or an edit notice judges service names against are the configured ones, not the scan row's
 * on air (issue #637): a row that blocks a code the configured names name leaves the configured policies whole. */
static void
test_baseline_is_configured_under_a_row(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->analog_tone_filter = DSD_TONE_FILTER_BLOCK;
    o->analog_tone_set = tone_list("67.0");
    char error[160];
    assert(dsd_receive_names_parse("--dcc-name 7=Hospital", &o->receive.names, error, sizeof(error)) == 0);
    assert(dsd_scan_mode_begin(o, s) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    dsd_scan_options row;
    DSD_MEMSET(&row, 0, sizeof(row));
    assert(dsd_scan_options_parse("--dcc-block 7", DSD_SCAN_MODE_DMR, 1, &row, error, sizeof(error)) == 0);
    assert(dsd_scan_mode_options(o, s, &row.values) == 0);
    assert(o->receive.filters[DSD_RECEIVE_DCC].enabled);
    dsd_scan_option_baseline baseline;
    dsd_scan_option_baseline_configured(o, s, &baseline);
    assert(!baseline.receive.filters[DSD_RECEIVE_DCC].enabled && baseline.receive.names.count == 1);
    assert(baseline.tone_filter == DSD_TONE_FILTER_BLOCK);
    char out[64];
    assert(dsd_scan_option_unreachable_names(NULL, &baseline, out, sizeof(out)) == 0);
    assert(dsd_receive_names_unreachable(&o->receive, DSD_TONE_FILTER_OFF, NULL, out, sizeof(out)) == 1);
    /* The row judged over them strands the name, as on air. */
    assert(dsd_scan_option_unreachable_names(&row.values, &baseline, out, sizeof(out)) == 1);
    dsd_scan_mode_leave(o, s);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

/* Issue #1042: a class is trimmed of ASCII white space only, whatever the locale. */
static void
test_trim_is_ascii_in_any_locale(void) {
    dsd_scan_mode parsed = DSD_SCAN_MODE_INHERIT;
    assert(dsd_scan_mode_parse("\xA0nfm", &parsed) == -1 && dsd_scan_mode_parse("nfm\xA0", &parsed) == -1);
    if (dsd_test_use_latin1_locale()) {
        assert(dsd_scan_mode_parse("\xA0nfm", &parsed) == -1 && dsd_scan_mode_parse("nfm\xA0", &parsed) == -1);
        assert(dsd_scan_mode_parse(" NfM ", &parsed) == 0 && parsed == DSD_SCAN_MODE_NFM);
        (void)setlocale(LC_CTYPE, "C");
    }
}

/* Issue #1027: the settings carry the symbol rate the timing records with the pair, a row's timing records its row's
   symbol rate, and the leave puts the session's back. */
static void
test_settings_carry_the_recorded_symbol_rate(void) {
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    assert(o && s);
    nfm_fixture(o, s);
    s->samplesPerSymbol = 20;
    s->symbolCenter = 9;
    s->symbol_timing_symbol_rate_hz = 2400;
    dsd_scan_settings saved;
    dsd_scan_settings_capture(o, s, &saved);
    assert(saved.state_samplesPerSymbol == 20 && saved.state_symbol_timing_symbol_rate_hz == 2400);
    s->samplesPerSymbol = 8;
    s->symbolCenter = 3;
    s->symbol_timing_symbol_rate_hz = 6000;
    dsd_scan_settings_restore(&saved, o, s);
    assert(s->samplesPerSymbol == 20 && s->symbolCenter == 9 && s->symbol_timing_symbol_rate_hz == 2400);

    s->symbol_timing_symbol_rate_hz = 1234;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NXDN48) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(s->symbol_timing_symbol_rate_hz == 2400);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_scan_mode_options(o, s, NULL) == 0);
    assert(s->symbol_timing_symbol_rate_hz == 4800);
    dsd_scan_mode_leave(o, s);
    assert(s->samplesPerSymbol == 20 && s->symbolCenter == 9 && s->symbol_timing_symbol_rate_hz == 1234);
    dsd_state_ext_free_all(s);
    free(s);
    free(o);
}

int
main(void) {
    test_trim_is_ascii_in_any_locale();
    test_tetra_dmo_class_names();
    test_tetra_dmo_class_enters_tetra();
    test_auto_modulation_is_the_class_own();
    test_inherited_tetra_profile_recovered();
    test_tetra_session_survives_typed_rows();
    test_tetra_session_survives_row_staging();
    test_nfm_class_names();
    test_configured_nfm_width_edit();
    test_configured_am_width_edit();
    test_idle_analog_width_is_no_acquisition_change();
    test_nfm_class_enters_analog_monitor();
    test_settings_carry_the_recorded_symbol_rate();
    test_nfm_row_width_scope();
    test_nfm_class_on_analog_session();
    test_nfm_class_on_am_session();
    test_am_class_names();
    test_am_class_enters_am_monitor();
    test_am_row_width_scope();
    test_row_option_edits_are_not_acquisition_changes();
    test_max_visit_row_override_scope();
    test_squelch_row_override_scope();
    test_auto_squelch_row_and_default();
    test_suspended_leave_resolves_the_edited_session();
    test_tone_row_override_scope();
    test_configured_tone_policy_edit();
    test_baseline_is_configured_under_a_row();
    test_configured_squelch_edit();
    test_row_timing_records_its_landing_decision();
    test_digital_row_on_an_analog_session_is_timed_for_the_digital_landing(DSDCFG_MODE_ANALOG);
    test_digital_row_on_an_analog_session_is_timed_for_the_digital_landing(DSDCFG_MODE_AM);
    test_resume_times_the_learned_modulation();
    test_scope_cqpsk_explicit_rule();
    test_gfsk_target_timed_for_its_fsk_landing();
    dsd_opts* o = (dsd_opts*)calloc(1, sizeof(*o));
    dsd_state* s = (dsd_state*)calloc(1, sizeof(*s));
    dsd_state* copy = (dsd_state*)calloc(1, sizeof(*copy));
    assert(o && s && copy);
    o->pulse_digi_out_channels = 1;
    o->pulse_digi_rate_out = 44100;
    o->wav_sample_rate = 48000;
    o->audio_in_type = AUDIO_IN_WAV;
    o->frame_dstar = 2;
    o->frame_p25p1 = 1;
    o->mod_gfsk = 1;
    o->mod_cli_lock = 1;
    o->inverted_p2 = 3;
    o->use_cosine_filter = 1;
    o->ssize = 47;
    o->msize = 12;
    s->rf_mod = 2;
    s->samplesPerSymbol = 13;
    s->symbolCenter = 5;
    dsd_scan_settings baseline;
    dsd_scan_settings restored;
    dsd_scan_settings_capture(o, s, &baseline);
    const int rates[] = {4800, 4800, 4800, 4800, 2400, 2400, 4800, 4800, 4800};
    for (int m = DSD_SCAN_MODE_P25; m <= DSD_SCAN_MODE_M17; m++) {
        dsd_scan_mode parsed;
        assert(dsd_scan_mode_parse(dsd_scan_mode_name((dsd_scan_mode)m), &parsed) == 0 && parsed == (dsd_scan_mode)m);
        dsd_scan_settings prepared;
        assert(dsd_scan_mode_prepare(o, s, parsed, NULL, &prepared) == 0);
        assert(dsd_scan_mode_active(s) == DSD_SCAN_MODE_INHERIT);
        assert(dsd_scan_mode_enter(o, s, parsed) == 0);
        assert(dsd_scan_mode_active(s) == parsed);
        assert(dsd_scan_mode_effective_profile(o, s).symbol_rate_hz == rates[m]);
        assert(dsd_scan_mode_effective_profile(o, s).levels == (m == DSD_SCAN_MODE_DSTAR ? 2 : 4));
        assert(s->samplesPerSymbol == 48000 / rates[m]);
        assert(s->rf_mod == 2 && o->mod_gfsk == 1 && o->mod_cli_lock == 1);
        assert(o->pulse_digi_out_channels == 1 && o->pulse_digi_rate_out == 44100);
        assert(o->frame_x2tdma == 0 && o->frame_provoice == 0);
        assert(o->frame_p25p1 == (m == DSD_SCAN_MODE_P25));
        assert(o->frame_p25p2 == (m == DSD_SCAN_MODE_P25));
        assert(o->frame_dmr == (m == DSD_SCAN_MODE_DMR));
        assert(o->frame_nxdn48 == (m == DSD_SCAN_MODE_NXDN48));
        assert(o->frame_nxdn96 == (m == DSD_SCAN_MODE_NXDN96));
        assert(o->frame_dpmr == (m == DSD_SCAN_MODE_DPMR));
        assert(o->frame_dstar == (m == DSD_SCAN_MODE_DSTAR));
        assert(o->frame_ysf == (m == DSD_SCAN_MODE_YSF));
        assert(o->frame_m17 == (m == DSD_SCAN_MODE_M17));
        if (m == DSD_SCAN_MODE_DMR) {
            assert(o->dmr_stereo == 1 && o->dmr_mono == 0);
        }
        /* No row's preset touches the matched-filter switch, M17's included (issue #834). */
        assert(o->use_cosine_filter == 1);
        dsd_scan_mode_configured(o, s, &restored);
        assert(settings_identical(&baseline, &restored));
        dsd_scan_mode_copy_snapshot(copy, s);
        assert(copy->state_ext[6] != s->state_ext[6]);
        dsd_scan_mode_leave(o, s);
        dsd_scan_settings_capture(o, s, &restored);
        assert(settings_identical(&baseline, &restored));
        assert(dsd_scan_mode_active(copy) == parsed);
    }
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_M17) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_NXDN96) == 0);
    assert(o->use_cosine_filter == 1 && s->samplesPerSymbol == 10);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    s->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
    assert(dsd_scan_mode_effective_profile(o, s).symbol_rate_hz == 6000);
    assert(dsd_scan_mode_suspend(o, s));
    assert(o->frame_dstar == 2 && o->ssize == 47);
    assert(dsd_scan_mode_resume(o, s) == 0);
    assert(s->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4);
    assert(dsd_scan_mode_suspend(o, s));
    o->mod_gfsk = 0;
    o->mod_qpsk = 1;
    assert(dsd_scan_mode_resume(o, s) == 1);
    assert(s->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4 && s->samplesPerSymbol == 8);
    assert(s->rf_mod == 1);
    assert(dsd_scan_mode_suspend(o, s));
    o->frame_dstar = 0;
    o->frame_ysf = 1;
    (void)dsd_scan_mode_resume(o, s);
    assert(o->frame_p25p1 && !o->frame_ysf);
    dsd_scan_mode_leave(o, s);
    assert(o->frame_ysf && !o->frame_dstar);
    /* Presets overwrite only the visible label. A different suffix after its NUL
     * is not an effective setting change and must not interrupt a parked row. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_NXDN96, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    assert(dsd_scan_mode_suspend(o, s));
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_DSTAR, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    assert(dsd_scan_mode_resume(o, s) == 0);
    dsd_scan_mode_leave(o, s);
    assert(o->frame_dstar && !o->frame_p25p1);
    dsd_scan_mode parsed;
    assert(dsd_scan_mode_parse("  NxDn48 ", &parsed) == 0 && parsed == DSD_SCAN_MODE_NXDN48);
    assert(dsd_scan_mode_parse("   ", &parsed) == 0 && parsed == DSD_SCAN_MODE_INHERIT);
    assert(dsd_scan_mode_parse("NXDN", &parsed) == -1);
    assert(dsd_scan_mode_parse("analog", &parsed) == -1);
    assert(dsd_scan_mode_parse("p25p1", &parsed) == -1);
    /* AUTO may be captured on any of its hunt profiles (every one but TETRA's 18 ksym/s profile, which only -fT
     * selects). Leaving a typed row must publish the restored clock and slicer levels, not AUTO's starting preset. */
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    const int profile_rates[] = {4800, 2400, 9600, 6000, 4800};
    const int profile_levels[] = {4, 4, 2, 4, 2};
    _Static_assert(sizeof profile_rates / sizeof profile_rates[0] == DSD_FRAME_SYNC_SPS_PROFILE_18000_4,
                   "every hunt profile before TETRA's is an AUTO profile");
    for (int i = 0; i < DSD_FRAME_SYNC_SPS_PROFILE_18000_4; i++) {
        s->sps_hunt_idx = i;
        s->samplesPerSymbol = 48000 / profile_rates[i];
        s->symbolCenter = dsd_opts_symbol_center(s->samplesPerSymbol);
        assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
        dsd_scan_mode_leave(o, s);
        const dsd_decode_mode_profile profile = dsd_scan_mode_effective_profile(o, s);
        assert(profile.symbol_rate_hz == profile_rates[i]);
        assert(profile.levels == profile_levels[i]);
        assert((int)profile.sps_profile_index == i);
        assert(s->samplesPerSymbol == 48000 / profile.symbol_rate_hz);
    }
    test_p25_modulation_helpers(o, s);
    assert(dsd_apply_decode_mode_preset(DSDCFG_MODE_AUTO, DSD_DECODE_PRESET_PROFILE_CLI, o, s) == 0);
    dsd_scan_settings_capture(o, s, &baseline);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_INHERIT) == 0);
    /* AUTO acquisition on a blank row may move the live clock and modulation. */
    s->samplesPerSymbol = 20;
    s->symbolCenter = 9;
    s->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_2400_4;
    s->rf_mod = 2;
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_P25) == 0);
    dsd_scan_mode_leave(o, s);
    dsd_scan_settings_capture(o, s, &restored);
    assert(dsd_scan_settings_equal(&baseline, &restored, 1));
    /* Persistence must retain custom decoder combinations and the configured
     * modulation/slot policy without allocating a whole options copy. */
    o->frame_x2tdma = 0;
    o->mod_cli_lock = 1;
    o->mod_c4fm = 0;
    o->mod_qpsk = 1;
    o->mod_gfsk = 0;
    o->dmr_mono = 1;
    assert(dsd_infer_decode_mode_preset_exact(o) == DSDCFG_MODE_UNSET);
    assert(dsd_scan_mode_enter(o, s, DSD_SCAN_MODE_DMR) == 0);
    dsdneoUserConfig config;
    dsd_snapshot_opts_to_user_config(o, s, &config);
    assert(config.decode_mode == DSDCFG_MODE_UNSET && config.dmr_mono == 1);
    assert(config.has_demod && config.demod_path == DSDCFG_DEMOD_QPSK);
    dsd_scan_mode_leave(o, s);
    dsd_state_ext_free_all(copy);
    dsd_state_ext_free_all(s);
    free(copy);
    free(s);
    free(o);
    return 0;
}
