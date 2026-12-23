// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/app_control/analog_width_view.h>
#include <dsd-neo/app_control/radio_source_view.h>
#include <dsd-neo/app_control/rtl_device_view.h>
#include <dsd-neo/app_control/rtl_gain_view.h>
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/audio_input_switch.h>
#include <dsd-neo/core/channel_mode.h>
#include <dsd-neo/core/constants.h>
#include <dsd-neo/core/csv_import.h>
#include <dsd-neo/core/csv_validate.h>
#include <dsd-neo/core/edacs_session.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/file_io.h>
#include <dsd-neo/core/iq_replay_checkpoint.h>
#include <dsd-neo/core/key_presence.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/nxdn_channel_access.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/source_alias.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/string_utils.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/dsp/frame_sync.h>
#include <dsd-neo/dsp/real_if.h>
#include <dsd-neo/dsp/symbol.h>
#include <dsd-neo/engine/analog_call.h>
#include <dsd-neo/engine/channel_scan.h>
#include <dsd-neo/engine/engine.h>
#include <dsd-neo/engine/frame_processing.h>
#include <dsd-neo/engine/manual_tune.h>
#include <dsd-neo/engine/p25_bandplan_export.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/engine/trunk_tuning.h>
#include <dsd-neo/io/control.h>
#include <dsd-neo/io/iq_net_spec.h>
#include <dsd-neo/io/rtl_device.h>
#include <dsd-neo/io/rtl_stream_c.h>
#include <dsd-neo/io/udp_socket_connect.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/input_backlog.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/protocol/dmr/dmr_t3_channels.h>
#include <dsd-neo/protocol/dmr/dmr_trunk_sm.h>
#include <dsd-neo/protocol/p25/p25_cc_candidates.h>
#include <dsd-neo/protocol/p25/p25_frequency.h>
#include <dsd-neo/protocol/p25/p25_sm_watchdog.h>
#include <dsd-neo/protocol/p25/p25_trunk_sm.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/input_spec.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <dsd-neo/runtime/trunk_tuning_hooks.h>
#include <dsd-neo/runtime/tuner_owner.h>
#include <limits.h>
#include <math.h>
#include <sndfile.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "commands_internal.h"
#include "dsd-neo/core/key_set.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/sockets.h"
#include "next_start_check.h"
#include "services.h"

/* Radio streams svc_rtl_restart_locked() started (svc_rtl_start_count()). Decoder thread only, as every restart is. */
static unsigned int g_svc_rtl_starts;

#ifdef USE_RADIO

static int
svc_radio_source_is_soapy(const dsd_opts* opts) {
    const char* dev = opts ? opts->audio_in_dev : NULL;
    if (!dev) {
        return 0;
    }
    return (strcmp(dev, "soapy") == 0) || (strncmp(dev, "soapy:", 6) == 0);
}
#endif

unsigned int
svc_rtl_start_count(void) {
    return g_svc_rtl_starts;
}

int
svc_tune_in_progress(void) {
#ifdef USE_RADIO
    if (rtl_stream_tune_outstanding()) {
        return 1;
    }
#endif
    return dsd_trunk_tuning_pending_request() != 0U || dsd_engine_manual_tune_unlanded();
}

int
svc_toggle_all_mutes(dsd_opts* opts) {
    if (!opts) {
        return -1;
    }
    opts->unmute_encrypted_p25 = !opts->unmute_encrypted_p25;
    opts->dmr_mute_encL = !opts->dmr_mute_encL;
    opts->dmr_mute_encR = !opts->dmr_mute_encR;
    return 0;
}

/* Close and remove an output a transition opened and does not keep: it holds nothing yet. */
static void
svc_discard_new_wav(SNDFILE* wav, const char* path) {
    if (wav != NULL) {
        (void)close_wav_file(wav);
        (void)dsd_remove_file(path);
    }
}

void
svc_recording_current(const dsd_opts* opts, svc_recording_target* out) {
    if (!out) {
        return;
    }
    DSD_MEMSET(out, 0, sizeof(*out));
    if (!opts) {
        return;
    }
    out->mode = opts->dmr_stereo_wav == 1 ? SVC_RECORDING_PER_CALL
                                          : (opts->static_wav_file == 1 ? SVC_RECORDING_STATIC : SVC_RECORDING_OFF);
    DSD_SNPRINTF(out->dir, sizeof out->dir, "%s", opts->wav_out_dir);
    if (out->mode == SVC_RECORDING_STATIC) {
        DSD_SNPRINTF(out->static_path, sizeof out->static_path, "%s", opts->wav_out_file);
    }
    DSD_SNPRINTF(out->raw_path, sizeof out->raw_path, "%s", opts->wav_out_file_raw);
}

/* The new outputs a transition opens before it changes anything. */
typedef struct {
    SNDFILE* left;
    SNDFILE* right;
    SNDFILE* static_wav;
    SNDFILE* raw;
    int static_created; /* the static file did not exist before its open: a rollback removes it */
    char left_name[sizeof(((dsd_opts*)0)->wav_out_file)];
    char right_name[sizeof(((dsd_opts*)0)->wav_out_fileR)];
} svc_recording_opened;

static void
svc_recording_discard(svc_recording_opened* o, const svc_recording_target* target) {
    svc_discard_new_wav(o->left, o->left_name);
    svc_discard_new_wav(o->right, o->right_name);
    if (o->static_wav != NULL) {
        (void)close_wav_file(o->static_wav);
        if (o->static_created) {
            (void)dsd_remove_file(target->static_path);
        }
    }
    (void)close_wav_file(o->raw);
}

/* Publish the per-call files under their slots' rows in the folder they were opened in (the options' folder until a
   transition installs another), and the NFM call's recording in its own folder. With per-call recording still on
   (a folder change), the NFM call's next block opens a new recording in the target's folder; with it off, a held NFM call
   ends at its next block or tick. */
static void
svc_publish_per_call_files(dsd_opts* opts, dsd_state* state) {
    if (opts->wav_out_f != NULL) {
        opts->wav_out_f = close_and_publish_call_wav(opts->wav_out_f, opts, state, 0, opts->wav_out_file,
                                                     opts->wav_out_dir, opts->wav_out_open_time);
    }
    if (opts->wav_out_fR != NULL) {
        opts->wav_out_fR = close_and_publish_call_wav(opts->wav_out_fR, opts, state, 1, opts->wav_out_fileR,
                                                      opts->wav_out_dir, opts->wav_out_open_timeR);
    }
    if (state) {
        dsd_engine_analog_call_stop_recording(opts, state);
    }
}

static void
svc_note_failed(char* failed, size_t failed_size, const char* what) {
    if (failed && failed_size > 0 && failed[0] == '\0') {
        DSD_SNPRINTF(failed, failed_size, "%s", what);
    }
}

/* What a recording transition keeps, opens and changes, decided before it touches anything. */
typedef struct {
    int want_per_call;
    int want_static;
    int keep_per_call;
    int open_left;
    int open_right;
    int keep_static;
    int raw_change;
    int raw_restart;
} svc_recording_plan;

static void
svc_recording_plan_per_call(const dsd_opts* opts, const svc_recording_target* target, const svc_recording_target* cur,
                            svc_recording_plan* plan) {
    plan->want_per_call = target->mode == SVC_RECORDING_PER_CALL;
    const int same_dir = strcmp(target->dir, opts->wav_out_dir) == 0;
    /* Per-call files keep running only in their own folder; a handle open with recording off is a per-call one the
       mode no longer covers (a static WAV's is the static mode's). */
    plan->keep_per_call = plan->want_per_call && cur->mode == SVC_RECORDING_PER_CALL && same_dir;
    const int keep_left = plan->keep_per_call && opts->wav_out_f != NULL;
    const int keep_right = plan->keep_per_call && opts->wav_out_fR != NULL;
    plan->open_left = plan->want_per_call && !keep_left && (!plan->keep_per_call || target->reopen_missing);
    plan->open_right = plan->want_per_call && !keep_right && (!plan->keep_per_call || target->reopen_missing);
}

static void
svc_recording_plan_static_raw(const dsd_opts* opts, const svc_recording_target* target, const svc_recording_target* cur,
                              svc_recording_plan* plan) {
    plan->want_static = target->mode == SVC_RECORDING_STATIC;
    /* The static WAV at the same path is unchanged, open or not; a static open asks for one that is not open. */
    plan->keep_static = plan->want_static && cur->mode == SVC_RECORDING_STATIC
                        && strcmp(target->static_path, cur->static_path) == 0
                        && (opts->wav_out_f != NULL || !target->reopen_missing);
    plan->raw_change = strcmp(target->raw_path, opts->wav_out_file_raw) != 0;
    plan->raw_restart = !plan->raw_change && target->raw_restart && target->raw_path[0] != '\0';
}

/* The new per-call files, in the target's folder; -1, with nothing left open, when one does not open. */
static int
svc_recording_open_per_call(const svc_recording_target* target, const svc_recording_plan* plan, svc_recording_opened* o,
                            char* failed, size_t failed_size) {
    if (!plan->open_left && !plan->open_right) {
        return 0;
    }
    dsd_stat_t st;
    if (dsd_stat_path(target->dir, &st) == -1) {
        LOG_INFO("NOTICE: %s wav file directory does not exist\n", target->dir);
        LOG_INFO("NOTICE: Creating directory %s to save decoded wav files\n", target->dir);
        dsd_mkdir(target->dir, 0700);
    }
    char dir[sizeof(((dsd_opts*)0)->wav_out_dir)];
    DSD_SNPRINTF(dir, sizeof dir, "%s", target->dir);
    if (plan->open_left) {
        o->left = open_wav_file(dir, o->left_name, sizeof o->left_name, 8000, 0);
    }
    if (plan->open_right && (!plan->open_left || o->left != NULL)) {
        o->right = open_wav_file(dir, o->right_name, sizeof o->right_name, 8000, 0);
    }
    if ((plan->open_left && o->left == NULL) || (plan->open_right && o->right == NULL)) {
        char what[sizeof target->dir + 32];
        DSD_SNPRINTF(what, sizeof what, "per-call WAV in %s", target->dir);
        svc_note_failed(failed, failed_size, what);
        svc_recording_discard(o, target);
        return -1;
    }
    return 0;
}

/* The new static WAV; -1, with nothing left open, when it does not open. */
static int
svc_recording_open_static(const svc_recording_target* target, const svc_recording_plan* plan, svc_recording_opened* o,
                          char* failed, size_t failed_size) {
    if (!plan->want_static || plan->keep_static) {
        return 0;
    }
    dsd_stat_t st;
    o->static_created = dsd_stat_path(target->static_path, &st) == -1;
    o->static_wav = target->static_path[0] ? open_static_wav_file(target->static_path) : NULL;
    if (o->static_wav == NULL) {
        svc_note_failed(failed, failed_size, target->static_path);
        svc_recording_discard(o, target);
        return -1;
    }
    return 0;
}

/* Last: an existing raw WAV at the path is truncated by its open. A raw open of the path the raw WAV records
   restarts it, closed first since the open truncates it: that one open cannot leave the old file running. -1, with
   nothing new left open, when it does not open. */
static int
svc_recording_open_raw(dsd_opts* opts, const svc_recording_target* target, const svc_recording_plan* plan,
                       svc_recording_opened* o, char* failed, size_t failed_size) {
    if (!((plan->raw_change && target->raw_path[0] != '\0') || plan->raw_restart)) {
        return 0;
    }
    if (plan->raw_restart) {
        opts->wav_out_raw = close_wav_file(opts->wav_out_raw);
    }
    o->raw = open_raw_wav_file(opts, target->raw_path);
    if (o->raw == NULL) {
        svc_note_failed(failed, failed_size, target->raw_path);
        svc_recording_discard(o, target);
        return -1;
    }
    return 0;
}

/* Everything new is open: the old outputs go as their own kind, and the new raw WAV goes in. */
static void
svc_recording_close_old(dsd_opts* opts, dsd_state* state, int cur_mode, const svc_recording_plan* plan,
                        const svc_recording_opened* o, const svc_recording_target* target) {
    if (!plan->keep_per_call && (cur_mode == SVC_RECORDING_PER_CALL || cur_mode == SVC_RECORDING_OFF)) {
        svc_publish_per_call_files(opts, state);
    }
    if (cur_mode == SVC_RECORDING_STATIC && !plan->keep_static) {
        opts->wav_out_f = close_wav_file(opts->wav_out_f);
        opts->wav_out_fR = close_wav_file(opts->wav_out_fR);
    }
    if (plan->raw_change || plan->raw_restart) {
        opts->wav_out_raw = close_wav_file(opts->wav_out_raw);
        opts->wav_out_raw = o->raw;
        DSD_SNPRINTF(opts->wav_out_file_raw, sizeof opts->wav_out_file_raw, "%s", target->raw_path);
    }
}

static void
svc_recording_install_per_call(dsd_opts* opts, const svc_recording_plan* plan, const svc_recording_opened* o) {
    if (!plan->keep_per_call) {
        opts->wav_out_file[0] = '\0';
        opts->wav_out_fileR[0] = '\0';
        opts->wav_out_reopen = 0;
    }
    // Switched on mid-call, the recordings hold only what follows: their sidecars start now, not at the call's start.
    const time_t opened = dsd_decode_time();
    if (o->left != NULL) {
        opts->wav_out_f = o->left;
        DSD_SNPRINTF(opts->wav_out_file, sizeof opts->wav_out_file, "%s", o->left_name);
        opts->wav_out_open_time = opened;
        opts->wav_out_reopen &= ~1;
    }
    if (o->right != NULL) {
        opts->wav_out_fR = o->right;
        DSD_SNPRINTF(opts->wav_out_fileR, sizeof opts->wav_out_fileR, "%s", o->right_name);
        opts->wav_out_open_timeR = opened;
        opts->wav_out_reopen &= ~2;
    }
    if (o->left != NULL || o->right != NULL) {
        DSD_FPRINTF(stderr, "\n Per Call Wav File Enabled to Directory: %s;.\n", opts->wav_out_dir);
    }
    opts->dmr_stereo_wav = 1;
    opts->static_wav_file = 0;
}

/* The new outputs go in, in the folder the target names. */
static void
svc_recording_install(dsd_opts* opts, const svc_recording_target* target, const svc_recording_plan* plan,
                      const svc_recording_opened* o) {
    DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", target->dir);
    if (plan->want_per_call) {
        svc_recording_install_per_call(opts, plan, o);
    } else if (plan->want_static) {
        if (!plan->keep_static) {
            opts->wav_out_f = o->static_wav;
            opts->wav_out_fR = NULL;
            DSD_SNPRINTF(opts->wav_out_file, sizeof opts->wav_out_file, "%s", target->static_path);
            opts->wav_out_fileR[0] = '\0';
        }
        opts->wav_out_reopen = 0;
        opts->dmr_stereo_wav = 0;
        opts->static_wav_file = 1;
    } else {
        opts->wav_out_file[0] = '\0';
        opts->wav_out_fileR[0] = '\0';
        opts->wav_out_reopen = 0;
        opts->dmr_stereo_wav = 0;
        opts->static_wav_file = 0;
    }
}

/*
 * The one transition of the recording outputs (issue #708): per-call WAVs (with the folder they go in), a static WAV,
 * and the raw WAV. A component the target does not change is left alone. Every new output opens first, in the target's
 * folder; if one does not open, those that did are closed again and nothing changes (mode, folder, paths, handles), and
 * -1 says which in @p failed. Only once all are open do the old outputs close as their own kind: per-call files
 * published in the folder they were opened in (a handle open with recording off is one too), a static WAV closed as a
 * static file, the raw WAV closed. Then the new ones are installed. Decoder thread, under the P25 SM tick guard.
 */
int
svc_recording_transition(dsd_opts* opts, dsd_state* state, const svc_recording_target* target, char* failed,
                         size_t failed_size) {
    if (failed && failed_size > 0) {
        failed[0] = '\0';
    }
    if (!opts || !target) {
        return -1;
    }
    svc_recording_target cur;
    svc_recording_current(opts, &cur);
    svc_recording_plan plan;
    svc_recording_plan_per_call(opts, target, &cur, &plan);
    svc_recording_plan_static_raw(opts, target, &cur, &plan);

    svc_recording_opened o;
    DSD_MEMSET(&o, 0, sizeof o);
    if (svc_recording_open_per_call(target, &plan, &o, failed, failed_size) != 0
        || svc_recording_open_static(target, &plan, &o, failed, failed_size) != 0
        || svc_recording_open_raw(opts, target, &plan, &o, failed, failed_size) != 0) {
        return -1;
    }

    svc_recording_close_old(opts, state, cur.mode, &plan, &o, target);
    svc_recording_install(opts, target, &plan, &o);
    return 0;
}

/* WAV_START: per-call recording in the folder the options name, a slot file that is missing opened again. */
int
svc_enable_per_call_wav(dsd_opts* opts, dsd_state* state) {
    if (!opts) {
        return -1;
    }
    svc_recording_target target;
    svc_recording_current(opts, &target);
    target.mode = SVC_RECORDING_PER_CALL;
    target.static_path[0] = '\0';
    target.reopen_missing = 1;
    return svc_recording_transition(opts, state, &target, NULL, 0);
}

/* WAV_STOP: no static or per-call recording; the raw WAV is not this command's. */
int
svc_stop_wav_recording(dsd_opts* opts, dsd_state* state) {
    if (!opts) {
        return -1;
    }
    svc_recording_target target;
    svc_recording_current(opts, &target);
    target.mode = SVC_RECORDING_OFF;
    target.static_path[0] = '\0';
    return svc_recording_transition(opts, state, &target, NULL, 0);
}

int
svc_open_symbol_out(dsd_opts* opts, dsd_state* state, const char* filename) {
    if (!opts || !state || !filename || !*filename) {
        return -1;
    }
    DSD_SNPRINTF(opts->symbol_out_file, sizeof opts->symbol_out_file, "%s", filename);
    /* A manual capture: it leaves automatic mode, so the hourly rotation never replaces it (issue #1023). */
    return openSymbolOutFile(opts, state) == 0 ? 0 : -1;
}

#ifdef USE_RADIO
static void svc_rtl_stop_locked(dsd_opts* opts, dsd_state* state);
#endif

/* Run an input switch (issue #634) for an app-control service. A switch away from a receiver's IF audio input (issue
   #947) stops the IF input and joins its reader first, whatever the new input is: a Pulse input may be the same sound
   card, which some hosts open once, and an IF reader left running behind a file or UDP input would still hold the card
   when a later switch opens it. TCP audio connects first (svc_tcp_connect_audio()): a connection that fails never gets
   here, and the IF input runs on. A request refused by a check that needs no device (dsd_audio_switch_input_check())
   is refused before the IF input stops, so it keeps running. A new input that does not open then leaves no input,
   reported as lost (DSD_AUDIO_INPUT_LOST); choosing the IF input again reopens it. Callers leaving the IF input hold the
   P25 SM tick guard, as a stop needs (every command handler of an input switch does). */
static int
svc_switch_input_request_impl(dsd_opts* opts, dsd_state* state, const dsd_audio_input_request* request) {
#ifdef USE_RADIO
    if (!dsd_opts_input_is_if_audio(opts) || !state->rtl_ctx) {
        return dsd_audio_switch_input(opts, state, request);
    }
    if (dsd_audio_switch_input_check(opts, request) != 0) {
        return DSD_AUDIO_INPUT_KEPT;
    }
    svc_rtl_stop_locked(opts, state);
    const int rc = dsd_audio_switch_input(opts, state, request);
    if (rc == DSD_AUDIO_INPUT_SWITCHED || opts->audio_in_type != AUDIO_IN_RTL) {
        return rc;
    }
    LOG_ERROR("Input switch: the new input did not open, and the IF audio input it replaced is stopped; no input runs. "
              "Choose the IF audio input again to reopen it.\n");
    return DSD_AUDIO_INPUT_LOST;
#else
    return dsd_audio_switch_input(opts, state, request);
#endif
}

int
svc_switch_input_request(dsd_opts* opts, dsd_state* state, const dsd_audio_input_request* request) {
    if (!opts || !state || !request) {
        return DSD_AUDIO_INPUT_KEPT;
    }
    const int rc = svc_switch_input_request_impl(opts, state, request);
    /* The PCM input opened (issue #1027 B1): a failure an earlier open reported (a switch to a receiver that did not
       open) is no longer the session's, as a radio open takes it back. Only with no radio stream running behind the
       PCM input, whose receiver can still report and end the run; a failure that is not an open's always stays. */
    if (rc == DSD_AUDIO_INPUT_SWITCHED && state->rtl_ctx == NULL) {
        dsd_input_failure_open_succeeded();
    }
    return rc;
}

static int
svc_switch_input(dsd_opts* opts, dsd_state* state, dsd_audio_input_kind kind, const char* path, const char* host,
                 int port) {
    dsd_audio_input_request request;
    DSD_MEMSET(&request, 0, sizeof request);
    request.kind = kind;
    request.path = path;
    request.host = host;
    request.port = port;
    request.tcp_sockfd = DSD_INVALID_SOCKET;
    return svc_switch_input_request(opts, state, &request);
}

const char*
svc_fixed_tuning_reason(const dsd_opts* opts) {
    if (!opts || !dsd_opts_input_has_fixed_tuning(opts)) {
        return NULL;
    }
    return dsd_opts_input_is_iq_replay(opts) ? "An I/Q replay cannot retune: it plays the tuning it recorded."
                                             : dsd_opts_fixed_stream_words(opts)->cannot_retune;
}

const char*
svc_fixed_tuner_reason(const dsd_opts* opts) {
    if (!opts || !dsd_opts_input_has_fixed_tuning(opts)) {
        return NULL;
    }
    return dsd_opts_input_is_iq_replay(opts) ? "An I/Q replay has no tuner controls: it plays what was recorded."
                                             : dsd_opts_fixed_stream_words(opts)->no_tuner;
}

const char*
svc_input_switch_unsupported(const dsd_opts* opts) {
    if (!opts) {
        return "no session";
    }
    if (opts->playfiles == 1) {
        return "MBE playback reads no audio input";
    }
    if (opts->m17decoderip == 1) {
        return "the M17 IP frame receiver reads no audio input";
    }
    if (opts->m17encoderbrt == 1 || opts->m17encoderpkt == 1) {
        return "the M17 encoder reads no audio input";
    }
    if (opts->m17encoder == 1) {
        /* Its decimation and filter are set from the input rate it started on (m17_encoder_input_init()). */
        return "the M17 stream encoder keeps the input it started on";
    }
    return NULL;
}

int
svc_playback_running(const dsd_opts* opts) {
    return opts
           && (opts->audio_in_type == AUDIO_IN_WAV || opts->audio_in_type == AUDIO_IN_SYMBOL_BIN
               || opts->audio_in_type == AUDIO_IN_SYMBOL_FLT);
}

int
svc_open_audio_file_in(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!path || !*path) {
        return DSD_AUDIO_INPUT_KEPT;
    }
    return svc_switch_input(opts, state, dsd_audio_path_input_kind(path), path, NULL, 0);
}

int
svc_open_symbol_stream_in(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!path || !*path) {
        return DSD_AUDIO_INPUT_KEPT;
    }
    return svc_switch_input(opts, state, DSD_AUDIO_INPUT_SYMBOL_FLT, path, NULL, 0);
}

int
svc_open_symbol_in(dsd_opts* opts, dsd_state* state, const char* filename) {
    if (!filename || !*filename) {
        return DSD_AUDIO_INPUT_KEPT;
    }
    return svc_switch_input(opts, state, DSD_AUDIO_INPUT_SYMBOL_BIN, filename, NULL, 0);
}

int
svc_udp_input_config(dsd_opts* opts, dsd_state* state, const char* bindaddr, int port) {
    return svc_switch_input(opts, state, DSD_AUDIO_INPUT_UDP, NULL, bindaddr, port);
}

int
svc_stop_playback(dsd_opts* opts, dsd_state* state) {
    /* The configured Pulse device (NULL): the one the session runs Pulse on. */
    return svc_switch_input(opts, state, DSD_AUDIO_INPUT_PULSE, NULL, NULL, 0);
}

int
svc_lrrp_set_home(dsd_opts* opts) {
    if (!opts) {
        return -1;
    }
    char path[1024];
    if (dsd_config_expand_path("~/lrrp.txt", path, sizeof path) != 0 || !path[0]) {
        return -1;
    }
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", path);
    opts->lrrp_file_output = 1;
    return 0;
}

int
svc_lrrp_set_dsdp(dsd_opts* opts) {
    if (!opts) {
        return -1;
    }
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", "DSDPlus.LRRP");
    opts->lrrp_file_output = 1;
    return 0;
}

int
svc_lrrp_set_custom(dsd_opts* opts, const char* filename) {
    if (!opts || !filename || !*filename) {
        return -1;
    }
    DSD_SNPRINTF(opts->lrrp_out_file, sizeof opts->lrrp_out_file, "%s", filename);
    opts->lrrp_file_output = 1;
    return 0;
}

void
svc_lrrp_disable(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    opts->lrrp_file_output = 0;
    opts->lrrp_out_file[0] = 0;
}

void
svc_reset_event_history(dsd_state* state) {
    dsd_event_history_reset(state);
}

void
svc_set_p2_params(dsd_state* state, unsigned long long wacn, unsigned long long sysid, unsigned long long cc) {
    if (!state) {
        return;
    }
    wacn = (wacn > 0xFFFFF) ? 0xFFFFF : wacn;
    sysid = (sysid > 0xFFF) ? 0xFFF : sysid;
    if (wacn != 0ULL || sysid != 0ULL) {
        (void)p25_update_system_identity(state, wacn, sysid);
    } else {
        state->p2_wacn = 0ULL;
        state->p2_sysid = 0ULL;
    }
    state->p2_cc = (cc > 0xFFF) ? 0xFFF : cc;
    dsd_state_forget_p2_proof(state); // a seed set by hand proves nothing until a burst decodes with it (issue #575)
    state->p2_hardset = (state->p2_wacn != 0 && state->p2_sysid != 0 && state->p2_cc != 0) ? 1 : 0;
}

// Logging & file outputs ----------------------------------------------------
int
svc_set_event_log(dsd_opts* opts, const char* path) {
    if (!opts || !path || !*path) {
        return -1;
    }
    DSD_STRNCPY(opts->event_out_file, path, sizeof opts->event_out_file - 1);
    opts->event_out_file[sizeof opts->event_out_file - 1] = '\0';
    return 0;
}

void
svc_disable_event_log(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    opts->event_out_file[0] = '\0';
}

int
svc_open_static_wav(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!opts || !state || !path || !*path) {
        return -1;
    }
    svc_recording_target target;
    svc_recording_current(opts, &target);
    target.mode = SVC_RECORDING_STATIC;
    DSD_SNPRINTF(target.static_path, sizeof target.static_path, "%s", path);
    target.reopen_missing = 1;
    return svc_recording_transition(opts, state, &target, NULL, 0);
}

int
svc_open_raw_wav(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!opts || !state || !path || !*path) {
        return -1;
    }
    svc_recording_target target;
    svc_recording_current(opts, &target);
    DSD_SNPRINTF(target.raw_path, sizeof target.raw_path, "%s", path);
    target.raw_restart = 1;
    return svc_recording_transition(opts, state, &target, NULL, 0);
}

int
svc_set_dsp_output_file(dsd_opts* opts, const char* filename) {
    if (!opts || !filename || !*filename) {
        return -1;
    }
    char dir[1024];
    DSD_SNPRINTF(dir, sizeof dir, "./DSP");
    dsd_stat_t st;
    if (dsd_stat_path(dir, &st) == -1) {
        dsd_mkdir(dir, 0700);
    }
    DSD_SNPRINTF(opts->dsp_out_file, sizeof opts->dsp_out_file, "%s/%s", dir, filename);
    opts->use_dsp_output = 1;
    return 0;
}

// Pulse/UDP helpers ---------------------------------------------------------
int
svc_set_pulse_output(dsd_opts* opts, const char* index) {
    /* A name too long for the output is refused before anything changes, never cut. */
    if (!opts || !index || strlen(index) > DSD_AUDIO_DEVICE_NAME_MAX) {
        return -1;
    }
    /* A bare device name (the chooser's, pulse_out_set's), whole: it is no `pulse:` spec, so a leading ':' is part of
       the name. "" names the default device, as the input command takes it. The running output moves to it (issue
       #1020), or stays where it plays when the device does not open; on success the options name it as a saved config
       reopens it (issue #1028). */
    return dsd_audio_switch_output_device(opts, index);
}

int
svc_set_pulse_input(dsd_opts* opts, dsd_state* state, const char* device) {
    if (!device) {
        return DSD_AUDIO_INPUT_KEPT;
    }
    return svc_switch_input(opts, state, DSD_AUDIO_INPUT_PULSE, device, NULL, 0);
}

int
svc_m17_ip_receiver_runs(const dsd_opts* opts) {
    return opts && opts->m17decoderip == 1 && opts->playfiles != 1 && opts->m17encoder != 1 && opts->m17encoderbrt != 1
           && opts->m17encoderpkt != 1;
}

int
svc_udp_output_config(dsd_opts* opts, const dsd_state* state, const char* host, int port) {
    if (!opts || !state || !host) {
        return -1;
    }
    /* The UDP output of a -fU session stays the one it started with (docs/api.md, udp_out_cfg). The receiver has a
       socket of its own (m17_ip_rx_sock), so this is the command's rule, not a shared socket. */
    if (svc_m17_ip_receiver_runs(opts)) {
        return SVC_UDP_OUTPUT_M17_RECEIVER;
    }
    /* Both sockets, digital and analog (port + 2), are made for the new target before the old ones close, whatever the
       mode writes now (a scan row may have displaced the configured family): a target refused (a port out of range
       included, which it logs) changes nothing, and the output sends where it did. */
    if (udp_audio_retarget(opts, host, port) != 0) {
        return -1;
    }
    opts->audio_out_type = 8;
    /* As at startup (`-fh -T -8 -o udp`): a trunked EDACS session on UDP output turns the -8 monitor off. */
    (void)dsd_edacs_session_trunked_monitor_off(opts, state);
    /* The local device streams have no writer now; a switch back to Pulse opens them again. */
    closeAudioOutput(opts);
    return 0;
}

// Trunking & control --------------------------------------------------------

/*
 * Adopt an imported channel map wholesale. The importer is additive
 * (lcn_freq_count only grows, stale trunk_chan_map slots survive), so a
 * runtime re-import must replace the previous map rather than append to it.
 *
 * Replace, deliberately, and not a merge: what the protocol layer learned on
 * the air (dmr_csbk, p25_frequency, edacs-fme) is discarded along with the old
 * CSV's entries, so a grant for an LCN the new file omits resolves to 0 Hz
 * until the site re-announces it. A merge was considered and rejected -- "apply
 * this file" would stop meaning the map is what the file says, a re-import
 * could no longer shrink a map, and correcting a wrong frequency in the CSV
 * would not take on a site that had already announced it. Emptying the map is
 * svc_clear_channel_map()'s job, so nothing needs the merge to express it.
 *
 * dmr_lcn_trust is provenance for the map, not a separate table: leaving it
 * behind would let a stale "learned off the control channel, unconfirmed" byte
 * refuse an off-CC tune to a frequency the new CSV asserts (lpcn_is_trusted()
 * acts on an imported mapping anywhere). Clearing it matches what -C produces
 * at startup, and dmr_t3_chan_learn() records provenance again for any LCN the
 * new map leaves empty. lcn_freq_roll indexes trunk_lcn_freq, so a
 * shorter list has to restart the hunt rather than resume mid-way.
 *
 * The per-row name store is part of the map for the same reason: names are
 * positional, so keeping the old file's names beside the new file's frequencies
 * would label a row with a channel it no longer holds. It is moved rather than
 * copied -- src is the caller's throwaway import state, about to be freed -- so
 * the adopt cannot fail for want of memory after it has already replaced the
 * live map, and the caller's dsd_state_trunk_lcn_free(src) then has nothing left
 * to release. A refused adopt returns before the move, leaving the live store
 * untouched and the imported one for that same call to free exactly once.
 */
static int
chan_map_adopt(dsd_opts* opts, dsd_state* dst, dsd_state* src) {
    // src is an arbitrary dsd_state*, so the sign and the tail are checked here rather
    // than inherited from the importer: a negative count would become a huge size_t.
    const int src_count = src->lcn_freq_count > 0 ? src->lcn_freq_count : 0;
    if (src_count > DSD_TRUNK_LCN_EMBEDDED && src->trunk_lcn_freq_ext == NULL) {
        LOG_ERROR("channel map adopt has no scan-list tail for %d entries\n", src_count);
        return -1;
    }
    if (dsd_state_trunk_lcn_reserve(dst, (size_t)src_count) != 0) {
        LOG_ERROR("channel map adopt out of memory\n");
        return -1;
    }
    (void)svc_leave_channel_scan(opts, dst);
    dsd_scan_keys_leave(dst);
    // A new list: session avoids index rows that no longer exist, and LCN identities taken on the old one go stale.
    dsd_state_trunk_lcn_replace_begin(dst);
    DSD_MEMCPY(dst->trunk_chan_map, src->trunk_chan_map, sizeof dst->trunk_chan_map);
    DSD_MEMCPY(dst->trunk_chan_map_used, src->trunk_chan_map_used, sizeof dst->trunk_chan_map_used);
    dst->trunk_chan_map_used_count = src->trunk_chan_map_used_count;
    DSD_MEMCPY(dst->trunk_lcn_freq, src->trunk_lcn_freq, sizeof dst->trunk_lcn_freq);
    if (src_count > DSD_TRUNK_LCN_EMBEDDED) {
        DSD_MEMCPY(dst->trunk_lcn_freq_ext, src->trunk_lcn_freq_ext,
                   (size_t)(src_count - DSD_TRUNK_LCN_EMBEDDED) * sizeof(dst->trunk_lcn_freq_ext[0]));
    }
    dsd_channel_modes_move(dst, src);
    dsd_state_trunk_lcn_name_free(dst);
    dst->trunk_lcn_name = src->trunk_lcn_name;
    dst->trunk_lcn_name_capacity = src->trunk_lcn_name_capacity;
    src->trunk_lcn_name = NULL;
    src->trunk_lcn_name_capacity = 0;
    // The per-row key store moves with the map the same way: the next hop
    // re-applies from the new store, so no leave is needed here.
    dsd_state_trunk_lcn_keys_free(dst);
    dst->trunk_lcn_keys = src->trunk_lcn_keys;
    dst->trunk_lcn_keys_capacity = src->trunk_lcn_keys_capacity;
    src->trunk_lcn_keys = NULL;
    src->trunk_lcn_keys_capacity = 0;
    dst->lcn_freq_count = src_count;
    dst->lcn_freq_roll = 0;
    dsd_state_lcn_nav_reset(dst);
    // The scan hold indexes rows that no longer exist, as the avoids did; an entry hold's mark goes with it.
    dst->lcn_scan_hold = 0;
    dst->lcn_scan_entry_hold = 0;
    // The visit the per-visit cap was measuring belonged to a row that no longer exists.
    dst->scan_visit_since_m = -1.0;
    dst->scan_visit_roll_seen = 0;
    dst->scan_visit_rearm_pending = 0U;
    DSD_MEMSET(dst->dmr_lcn_trust, 0, sizeof dst->dmr_lcn_trust);
    // And the DMR rows' origins: every row the file sets is the file's, which nothing over the air overwrites.
    dmr_t3_chan_note_map_loaded(dst);
    // So is the NXDN DFA record: the rows it named went with the old map, and a row the new file sets is the file's.
    dsd_nxdn_dfa_disown_all(dst);
    dst->trunk_chan_map_seq++;
    return 0;
}

int
svc_check_next_start(const dsd_opts* opts, const dsd_state* state, svc_next_start_change_fn change, const void* ctx,
                     char* why, size_t why_size) {
    return app_check_next_start(opts, state, change, ctx, why, why_size);
}

/* An import the next start would refuse (svc_check_next_start()): the rule, without its advice, fits the status line
   ("Channel map not imported: <rule>"); the log has both. */
static int
svc_refuse_import_for_next_start(dsd_state* state, const char* what, char* why) {
    LOG_WARN("%s not imported: %s.\n", what, why);
    why[strcspn(why, ";")] = '\0';
    DSD_SNPRINTF(state->ui_msg, sizeof state->ui_msg, "%s not imported: %s", what, why);
    dsd_state_toast_publish(state, dsd_realtime_time() + 5);
    return SVC_REFUSED_FOR_NEXT_START;
}

static void
svc_next_start_p25_bandplan(dsdneoUserConfig* save, const void* ctx) {
    DSD_SNPRINTF(save->trunk_p25_bandplan_csv, sizeof save->trunk_p25_bandplan_csv, "%s", (const char*)ctx);
}

/*
 * Whether an imported map has a row to load: a channel row with a frequency, or a positional (hunt list) slot with
 * one. A Tier III control frequency seeded under key 0 (CHNULL) names no channel, so only its slot counts (issue
 * #900); a zero-frequency placeholder counts for neither.
 */
static int
chan_map_has_usable_row(const dsd_state* imported) {
    if (imported->trunk_chan_map_used_count > 0U) {
        return 1;
    }
    int slots = imported->lcn_freq_count > 0 ? imported->lcn_freq_count : 0;
    if (slots > DSD_TRUNK_LCN_EMBEDDED && imported->trunk_lcn_freq_ext == NULL) {
        slots = DSD_TRUNK_LCN_EMBEDDED; // chan_map_adopt() refuses this shape; read only what exists
    }
    for (int i = 0; i < slots; i++) {
        if (*dsd_state_trunk_lcn_slot_const(imported, i) != 0) {
            return 1;
        }
    }
    return 0;
}

int
svc_import_channel_map(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!opts || !state || !path || !*path) {
        return -1;
    }
    // Same invariant the CLI enforces for -C: a trunk-scan run gets its channel
    // maps per target, and adopting a global one here would wipe the target's.
    if (opts->trunk_scan_enabled == 1) {
        return -1;
    }
    /* Nor beside a trunk scan a config left for the next start: the save would write both, which startup refuses. */
    char why[256];
    if (svc_check_next_start(opts, state, app_next_start_load_channel_map, path, why, sizeof why) != 0) {
        return svc_refuse_import_for_next_start(state, "Channel map", why);
    }
    char old_path[sizeof(opts->chan_in_file)];
    DSD_MEMCPY(old_path, opts->chan_in_file, sizeof(old_path));
    DSD_STRNCPY(opts->chan_in_file, path, sizeof opts->chan_in_file - 1);
    opts->chan_in_file[sizeof opts->chan_in_file - 1] = '\0';

    // Import into throwaway heap state (dsd_state is multi-megabyte) so a
    // failed import leaves the live map untouched. The allocation is large and
    // this runs on the decoder thread, but it happens once per user import
    // rather than per frame.
    dsd_state* imported = (dsd_state*)calloc(1, sizeof(*imported));
    if (!imported) {
        DSD_MEMCPY(opts->chan_in_file, old_path, sizeof(old_path));
        return -1;
    }
    const int import_rc = csvChanImport(opts, imported);
    // The importer reports success for any file it could open, so a mispicked
    // CSV (a talkgroup list, a header-only file) parses to an empty map. Adopting
    // that would replace the live map with zeros; refuse instead, which is what
    // the additive import used to do by doing nothing. A file whose only rows are
    // positional (a hunt list) is not empty.
    const int mapped_any = chan_map_has_usable_row(imported);
    const int adopted = (import_rc == 0 && mapped_any && chan_map_adopt(opts, state, imported) == 0);
    if (adopted) {
        dsd_scan_row_keys_warn_if_unused(state, opts->scanner_mode);
        /* The adopted rows over the configured policies of the live state, not the scratch state's view of a row the
           scan may be running now (issue #637). */
        dsd_scan_option_baseline configured;
        dsd_scan_option_baseline_configured(opts, state, &configured);
        csvChanWarnUnreachableNames(state, &configured);
    }
    dsd_state_ext_free_all(imported);
    dsd_state_trunk_lcn_free(imported);
    free(imported);
    if (adopted) {
        /* The map runs now, and a save writes it, not one a config left for the next start (issue #671). */
        opts->next_start.pending &= ~(uint32_t)DSD_NEXT_START_CHANNEL_MAP;
        return 0;
    }
    DSD_MEMCPY(opts->chan_in_file, old_path, sizeof(old_path));
    return -1;
}

int
svc_import_p25_bandplan(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!opts || !state || !path || !*path) {
        return -1;
    }
    // Same invariant the CLI enforces for --p25-bandplan: a trunk-scan run gets
    // its band plans per target (p25_bandplan_csv), and a global one adopted
    // here would be overwritten by the next target's anyway.
    if (opts->trunk_scan_enabled == 1) {
        LOG_WARN("P25 band plan import refused under trunk scan; set p25_bandplan_csv on the target instead.\n");
        return -1;
    }
    char why[256];
    if (svc_check_next_start(opts, state, svc_next_start_p25_bandplan, path, why, sizeof why) != 0) {
        return svc_refuse_import_for_next_start(state, "P25 band plan", why);
    }
    // Dry run before touching the live plan: the importer replaces the stored
    // rows wholesale, so a file that opens but carries no usable row (a
    // talkgroup list, a header-only file) would otherwise empty it.
    dsd_csv_validation stats = {0, 0, 0};
    if (dsd_csv_validate_p25_bandplan_file(path, &stats) != 0 || stats.accepted == 0U) {
        LOG_WARN("P25 band plan import refused: %s has no usable row.\n", path);
        return -1;
    }
    if (csvP25BandplanImportPath(path, state) != 0) {
        return -1;
    }
    DSD_SNPRINTF(opts->p25_bandplan_in_file, sizeof opts->p25_bandplan_in_file, "%s", path);
    /* The plan runs now, and a save writes it, as svc_check_next_start() judged (issue #671). */
    opts->next_start.pending &= ~(uint32_t)DSD_NEXT_START_BAND_PLAN;
    // Announcements parked for want of an IDEN can resolve against the seeded tables now.
    p25_resolve_pending_announcements(opts, state);
    return 0;
}

int
svc_export_p25_bandplan(const dsd_opts* opts, const dsd_state* state, const char* path) {
    if (!opts || !state || !path || !*path) {
        return -1;
    }
    return dsd_engine_p25_bandplan_export(opts, state, path);
}

int
svc_clear_channel_map(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    // The same invariant svc_import_channel_map() enforces: under trunk scan the
    // per-target maps are not this frontend's to empty.
    if (opts->trunk_scan_enabled == 1) {
        return -1;
    }
    // Clearing the map leaves -Y: first, while the map is still the scan's, so a running list's calls end under the
    // row heard and its keys (issue #644), then the foreground keyring goes back to the globals.
    (void)svc_leave_channel_scan(opts, state);
    dsd_scan_keys_leave(state);
    opts->chan_in_file[0] = '\0';
    opts->next_start.pending &= ~(uint32_t)DSD_NEXT_START_CHANNEL_MAP;
    DSD_MEMSET(state->trunk_chan_map, 0, sizeof state->trunk_chan_map);
    DSD_MEMSET(state->trunk_chan_map_used, 0, sizeof state->trunk_chan_map_used);
    state->trunk_chan_map_used_count = 0;
    DSD_MEMSET(state->trunk_lcn_freq, 0, sizeof state->trunk_lcn_freq);
    // Releases the per-row name, avoid and key stores along with the scan-list heap tail.
    dsd_state_trunk_lcn_replace_begin(state);
    dsd_state_trunk_lcn_free(state);
    state->lcn_freq_count = 0;
    state->lcn_freq_roll = 0;
    dsd_state_lcn_nav_reset(state);
    state->lcn_scan_hold = 0;
    state->lcn_scan_entry_hold = 0;
    // Nothing left to visit, so the per-visit cap has nothing to measure from.
    state->scan_visit_since_m = -1.0;
    state->scan_visit_roll_seen = 0;
    state->scan_visit_rearm_pending = 0U;
    // Provenance goes with the map, exactly as in chan_map_adopt(): a surviving
    // "learned off the control channel, unconfirmed" byte would refuse an off-CC
    // tune to whatever frequency is mapped there next.
    DSD_MEMSET(state->dmr_lcn_trust, 0, sizeof state->dmr_lcn_trust);
    dmr_t3_chan_note_map_cleared(state);
    dsd_nxdn_dfa_disown_all(state);
    state->trunk_chan_map_seq++;
    return 0;
}

int
svc_clear_group_list(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    // The path goes only with the rows: a failed clear keeps the list, and the file it is saved to.
    if (dsd_tg_policy_clear(state) != 0) {
        return -1;
    }
    opts->group_in_file[0] = '\0';
    return 0;
}

int
svc_clear_keys(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    // One keyring behind both CSV kinds, so one clear covers dec and hex. No talkgroup key of it stays the working key
    // or a slot's shown copy.
    opts->key_in_file[0] = '\0';
    dsd_dmr_tg_autoload_keyring_replaced(state);
    DSD_MEMSET(state->rkey_array, 0, sizeof state->rkey_array);
    DSD_MEMSET(state->rkey_array_loaded, 0, sizeof state->rkey_array_loaded);
    // The TG->key ID override map indexes into the keyring, so it goes with it. One
    // implementation, not a copy: tests/ui/test_ui_menu_services.c compiles this TU standalone and
    // links src/core/vocoder/keyring.c alongside it.
    keyring_dmr_tg_map_reset(state);
    // Disarm the keyring the way svc_import_keys_dec() arms it. Leaving it set
    // would keep every consumer treating the now-zeroed array as loaded keys.
    state->keyloader = 0;
    return 0;
}

int
svc_import_src_list(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!opts || !state || !path || !*path) {
        return -1;
    }
    dsd_source_alias_store* candidate = NULL;
    if (dsd_source_alias_load(path, &candidate) != 0) {
        return -1;
    }
    dsd_source_alias_install(state, candidate);
    DSD_SNPRINTF(opts->src_in_file, sizeof opts->src_in_file, "%s", path);
    return 0;
}

int
svc_clear_src_list(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    opts->src_in_file[0] = '\0';
    return dsd_source_alias_clear(state);
}

/* Why the core refused a file, from what its read found. */
static svc_group_list_status
group_list_refusal(const dsd_tg_policy_load_report* rows) {
    if (rows->not_found) {
        return SVC_GROUP_LIST_NOT_FOUND;
    }
    if (rows->unreadable) {
        return SVC_GROUP_LIST_UNREADABLE;
    }
    if (rows->failed == 0u && rows->accepted == 0u && rows->skipped > 0u) {
        return SVC_GROUP_LIST_NO_USABLE_ROWS;
    }
    return SVC_GROUP_LIST_NO_MEMORY;
}

int
svc_load_group_list(const dsd_opts* opts, const char* path, dsd_tg_policy_store** out, svc_group_list_result* result) {
    svc_group_list_result local;
    svc_group_list_result* r = result ? result : &local;
    DSD_MEMSET(r, 0, sizeof *r);
    if (!opts || !path || !*path || !out || strlen(path) >= sizeof opts->group_in_file) {
        r->status = SVC_GROUP_LIST_BAD_PATH;
        return -1;
    }
    if (dsd_tg_policy_load_group_file(path, out, &r->rows) != 0) {
        r->status = group_list_refusal(&r->rows);
        return -1;
    }
    return 0;
}

void
svc_install_group_list(dsd_opts* opts, dsd_state* state, const char* path, dsd_tg_policy_store* loaded) {
    if (!opts || !state || !path || !loaded) {
        return;
    }
    // The retained table and its save destination change together.
    DSD_SNPRINTF(opts->group_in_file, sizeof opts->group_in_file, "%s", path);
    dsd_tg_policy_adopt_group_file(state, loaded);
}

int
svc_import_group_list(dsd_opts* opts, dsd_state* state, const char* path, svc_group_list_result* result) {
    svc_group_list_result local;
    svc_group_list_result* r = result ? result : &local;
    dsd_tg_policy_store* loaded = NULL;
    // The load already refuses data rows none of which loaded; a file with no data rows at all is a list emptied on
    // purpose, taken as startup takes it.
    if (svc_load_group_list(state ? opts : NULL, path, &loaded, r) != 0) {
        return -1;
    }
    r->cleared_temporary =
        dsd_tg_policy_session_avoid_count(state, 0u, UINT32_MAX) > 0u || !dsd_tg_policy_call_skip_empty(state);
    svc_install_group_list(opts, state, path, loaded);
    dsd_tg_policy_release(loaded);
    return 0;
}

int
svc_import_keys_dec(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!opts || !state || !path || !*path) {
        return -1;
    }
    DSD_STRNCPY(opts->key_in_file, path, sizeof opts->key_in_file - 1);
    opts->key_in_file[sizeof opts->key_in_file - 1] = '\0';
    // Prepared on a copy of the global keyring and committed only when the file loads; a success arms the keyring as
    // -k does (every consumer -- dsd_mbe, P25/NXDN crypto -- gates on keyloader). A parked keyed row keeps its keys.
    return dsd_scan_keys_import_csv(state, path, 0);
}

int
svc_import_keys_hex(dsd_opts* opts, dsd_state* state, const char* path) {
    if (!opts || !state || !path || !*path) {
        return -1;
    }
    DSD_STRNCPY(opts->key_in_file, path, sizeof opts->key_in_file - 1);
    opts->key_in_file[sizeof opts->key_in_file - 1] = '\0';
    return dsd_scan_keys_import_csv(state, path, 1); // see svc_import_keys_dec
}

void
svc_set_tg_hold(dsd_state* state, unsigned tg) {
    if (!state) {
        return;
    }
    state->tg_hold = tg;
}

void
svc_set_hangtime(dsd_opts* opts, double seconds) {
    if (!opts) {
        return;
    }
    if (seconds < 0.0) {
        seconds = 0.0;
    }
    opts->trunk_hangtime = seconds;
}

void
svc_set_rigctl_setmod_bw(dsd_opts* opts, int hz) {
    if (!opts) {
        return;
    }
    if (hz < 0) {
        hz = 0;
    }
    if (hz > 25000) {
        hz = 25000;
    }
    opts->setmod_bw = hz;
}

void
svc_toggle_reverse_mute(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    opts->reverse_mute = !opts->reverse_mute;
}

void
svc_toggle_lcw_retune(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    opts->p25_lcw_retune = !opts->p25_lcw_retune;
}

void
svc_toggle_dmr_le(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    opts->dmr_le = !opts->dmr_le;
}

void
svc_set_slot_pref(dsd_opts* opts, int pref) {
    if (!opts) {
        return;
    }
    if (pref < 0) {
        pref = 0;
    }
    if (pref > 2) {
        pref = 2;
    }
    opts->slot_preference = pref;
}

void
svc_set_slots_onoff(dsd_opts* opts, int mask) {
    if (!opts) {
        return;
    }
    opts->slot1_on = (mask & 1) ? 1 : 0;
    opts->slot2_on = (mask & 2) ? 1 : 0;
}

void
svc_set_scan_voice_only(dsd_opts* opts, int on) {
    if (!opts) {
        return;
    }
    // Turning the gate off leaves phase cleanup to the engine tick, which
    // notices the flag and resets the gate on its next pass.
    opts->scan_voice_only = on ? 1 : 0;
}

void
svc_set_scan_skip_silent(dsd_opts* opts, int on) {
    if (!opts) {
        return;
    }
    opts->scan_skip_silent = on ? 1 : 0;
}

void
svc_set_scan_voice_qualify_ms(dsd_opts* opts, int ms) {
    if (!opts) {
        return;
    }
    if (ms < 100) {
        ms = 100;
    }
    if (ms > 600000) {
        ms = 600000;
    }
    opts->scan_voice_qualify_ms = ms;
}

void
svc_set_scan_voice_hold_ms(dsd_opts* opts, int ms) {
    if (!opts) {
        return;
    }
    if (ms < 100) {
        ms = 100;
    }
    if (ms > 600000) {
        ms = 600000;
    }
    opts->scan_voice_hold_ms = ms;
}

// Inversion toggles ---------------------------------------------------------
void
svc_toggle_inv_x2(dsd_opts* opts) {
    if (opts) {
        opts->inverted_x2tdma = !opts->inverted_x2tdma;
    }
}

void
svc_toggle_inv_dmr(dsd_opts* opts) {
    if (opts) {
        opts->inverted_dmr = !opts->inverted_dmr;
    }
}

void
svc_toggle_inv_dpmr(dsd_opts* opts) {
    if (opts) {
        opts->inverted_dpmr = !opts->inverted_dpmr;
    }
}

void
svc_toggle_inv_m17(dsd_opts* opts) {
    if (opts) {
        opts->inverted_m17 = !opts->inverted_m17;
    }
}

int
svc_airspy_settings_reopen(const dsd_airspy_config* previous, const dsd_airspy_config* next, int previous_bw_khz,
                           int next_bw_khz) {
    if (!previous || !next) {
        return 1;
    }
    /* The sample rate and serial pick the device and its capture rate; the DSP bandwidth is copied when the stream
       opens. */
    return previous->sample_rate != next->sample_rate || strcmp(previous->serial, next->serial) != 0
           || previous_bw_khz != next_bw_khz;
}

/* Analog channel width --------------------------------------------------------------------------------------------- */

static void svc_why(char* why, size_t why_size, const char* fmt, ...) DSD_ATTR_FORMAT(printf, 3, 4);

static void
svc_why(char* why, size_t why_size, const char* fmt, ...) {
    if (!why || why_size == 0U) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)DSD_VSNPRINTF(why, why_size, fmt, ap);
    va_end(ap);
}

/* 0 (the default) or a width inside the kind's range; the reason names the value and the range otherwise. */
static int
svc_analog_width_in_range(int kind, int width_hz, char* why, size_t why_size) {
    if (width_hz == 0 || dsd_analog_width_in_range(kind, width_hz)) {
        return 1;
    }
    char width[DSD_ANALOG_WIDTH_TEXT_MAX];
    char min[DSD_ANALOG_WIDTH_TEXT_MAX];
    char max[DSD_ANALOG_WIDTH_TEXT_MAX];
    if (width_hz < 0 || dsd_analog_width_format(width_hz, width, sizeof width) != 0) {
        DSD_SNPRINTF(width, sizeof width, "%d Hz", width_hz);
    }
    (void)dsd_analog_width_format(dsd_analog_width_min_hz(kind), min, sizeof min);
    (void)dsd_analog_width_format(dsd_analog_width_max_hz(kind), max, sizeof max);
    svc_why(why, why_size, "%s bandwidth %s is outside %s to %s", dsd_analog_demod_label(kind), width, min, max);
    return 0;
}

/* The width a DSP rate holds for analog @p kind configured at @p width_hz (0 = the kind's default): an explicit width
   as it is, and the unset AM default as its 6 kHz, since AM always runs its channel filter (issue #524). 0 for the
   unset NFM default, which keeps its legacy filter rule and which no rate refuses. */
static int
svc_analog_held_width_hz(int kind, int width_hz) {
    if (width_hz > 0) {
        return width_hz;
    }
    return kind == DSD_ANALOG_DEMOD_AM ? dsd_analog_width_default_hz(DSD_ANALOG_DEMOD_AM) : 0;
}

/* "NFM 25 kHz does not fit the 24 kHz DSP rate (max 20.4 kHz); use a 48 kHz DSP bandwidth": short enough for a
   toast, with both values, the limit and the fix. Every input's rate follows the DSP bandwidth, so the fix names the
   bandwidths that fit: a live radio runs at it (an RTL-SDR's cascade lands on it, a SoapySDR or Airspy device is
   stepped to it, issue #806), and a bandwidth change re-plans an I/Q replay's rate (issue #701). */
static void
svc_analog_rate_refusal(int kind, int width_hz, int rate_hz, char* why, size_t why_size) {
    char width[DSD_ANALOG_WIDTH_TEXT_MAX];
    char rate[DSD_ANALOG_WIDTH_TEXT_MAX];
    char max[DSD_ANALOG_WIDTH_TEXT_MAX];
    char fix[96];
    (void)dsd_analog_width_format(width_hz, width, sizeof width);
    (void)dsd_analog_width_format(rate_hz, rate, sizeof rate);
    char fits[32];
    (void)dsd_analog_width_fitting_rtl_bandwidths(width_hz, fits, sizeof fits);
    DSD_SNPRINTF(fix, sizeof fix, "use %s %s kHz DSP bandwidth", fits[0] == '8' ? "an" : "a", fits);
    const int max_hz = dsd_analog_width_max_for_rate(rate_hz);
    if (max_hz > 0 && dsd_analog_width_format(max_hz, max, sizeof max) == 0) {
        svc_why(why, why_size, "%s %s does not fit the %s DSP rate (max %s); %s", dsd_analog_demod_label(kind), width,
                rate, max, fix);
    } else {
        svc_why(why, why_size, "%s %s cannot be filtered at the %s DSP rate; %s", dsd_analog_demod_label(kind), width,
                rate, fix);
    }
}

/* DSD_NEO_CHANNEL_LPF=0 turns off the channel filter every explicit width, and the unset AM default, need
   (dsd_analog_channel_lpf_off_check()), whatever the rate. A change that commits to a stream start (a reopen, an input
   switch, the next start) is held to it first, so the running input is not torn down for a start that refuses the
   width. @p width_hz is the configured width (0 = the kind's default). The toast is short; the full text, with the
   fix, goes to the log unless @p log_refusal is 0 (a start that refused the width has logged it already). */
static int
svc_analog_width_env_rule(int kind, int width_hz, int log_refusal, char* why, size_t why_size) {
    const dsdneoRuntimeConfig* env = dsd_neo_get_config();
    const int lpf_off = (env && env->channel_lpf_is_set && env->channel_lpf_enable == 0) ? 1 : 0;
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    if (svc_analog_held_width_hz(kind, width_hz) <= 0
        || dsd_analog_channel_lpf_off_check(kind, width_hz, lpf_off, err, sizeof err) == 0) {
        return 1;
    }
    char width[DSD_ANALOG_WIDTH_TEXT_MAX];
    if (width_hz > 0 && dsd_analog_width_format(width_hz, width, sizeof width) == 0) {
        svc_why(why, why_size, "%s %s needs the channel filter, which DSD_NEO_CHANNEL_LPF=0 turns off",
                dsd_analog_demod_label(kind), width);
    } else {
        svc_why(why, why_size, "%s needs the channel filter, which DSD_NEO_CHANNEL_LPF=0 turns off",
                dsd_analog_demod_label(kind));
    }
    if (log_refusal) {
        LOG_WARN("%s.\n", err);
    }
    return 0;
}

static int
svc_analog_width_env_allows(int kind, int width_hz, char* why, size_t why_size) {
    return svc_analog_width_env_rule(kind, width_hz, 1, why, why_size);
}

/* An explicit analog width held to an RTL-SDR or rtl_tcp input's DSP bandwidth @p rate_hz (0: no rate to hold it to).
   A refusal gives the toast text and logs the validator's full message, which names every DSP bandwidth that would
   fit, as the front end logs its own. */
static int
svc_analog_width_fits_rtl_rate(int kind, int width_hz, int rate_hz, char* why, size_t why_size) {
    if (rate_hz <= 0 || dsd_analog_width_realizable(width_hz, rate_hz)) {
        return 1;
    }
    svc_analog_rate_refusal(kind, width_hz, rate_hz, why, why_size);
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    if (dsd_analog_width_check(kind, width_hz, rate_hz, err, sizeof err) != 0) {
        LOG_WARN("%s.\n", err);
    }
    return 0;
}

#ifdef USE_RADIO
/* The DSP rate an RTL DSP bandwidth gives this input: the bandwidth itself on every live radio, an RTL-SDR, rtl_tcp,
   SoapySDR or Airspy one, and the planned target on a raw I/Q stream (dsd_app_analog_rtl_bw_rate_hz(),
   dsd_input_dsp_rate_policy()). 0 elsewhere: an I/Q replay runs at its capture's, a stream no plan takes to the
   target has none, and PCM has none. */
static int
svc_rtl_bw_dsp_rate_hz(const dsd_opts* opts, int rtl_bw_khz) {
    return dsd_app_analog_rtl_bw_rate_hz(opts->audio_in_dev, opts->audio_in_type, rtl_bw_khz);
}

static int
svc_rtl_stream_running(const dsd_opts* opts, const dsd_state* state) {
    return opts->audio_in_type == AUDIO_IN_RTL && state && state->rtl_ctx;
}

/* A running fixed live stream (issues #743, #947): the rate its source rate plans to for the request, when that is not
   the one it runs. A stream records no bandwidth, so only the request and TETRA move its target. */
static int
svc_fixed_stream_planned_rate_hz(const dsd_opts* opts, int bw_khz, int frame_tetra) {
    uint32_t rate_hz = 0U;
    if (dsd_input_dsp_stream_plan_check(opts->audio_in_dev, bw_khz, frame_tetra, &rate_hz, NULL, 0U) != 0
        || (int)rate_hz == rtl_stream_get_request_rate_hz()) {
        return 0;
    }
    return rate_hz > (uint32_t)INT_MAX ? INT_MAX : (int)rate_hz;
}

/* The words a refused re-plan of a running IF audio input says, as a live config load's refusal says them. */
static const char k_if_audio_rate_refusal[] = "the IF audio input's DSP rate changes only at a restart";

int
svc_if_audio_replan_refused(const dsd_opts* opts, const dsd_state* state, int bw_khz, int frame_tetra, char* why,
                            size_t why_size) {
    if (!opts || !dsd_opts_input_is_if_audio(opts) || !svc_rtl_stream_running(opts, state)) {
        return 0;
    }
    const int rate_hz = svc_fixed_stream_planned_rate_hz(opts, bw_khz, frame_tetra);
    if (rate_hz <= 0) {
        return 0;
    }
    LOG_WARN("IF audio: the change needs a %d Hz DSP rate, and the IF audio input keeps the %d Hz its start planned "
             "until a restart.\n",
             rate_hz, rtl_stream_get_request_rate_hz());
    svc_why(why, why_size, "%s", k_if_audio_rate_refusal);
    return 1;
}

int
svc_if_audio_planned_band_refusal(const dsd_opts* opts, const char* spec, int kind, int width_hz, int dsp_bw_khz,
                                  int tetra_after, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    uint32_t rate_hz = 0U;
    if (!opts || !spec || !dsd_opts_audio_in_dev_is_if_audio_spec(spec)
        || dsd_input_dsp_stream_plan_check(spec, dsp_bw_khz, tetra_after ? 1 : 0, &rate_hz, NULL, 0U) != 0
        || rate_hz > (uint32_t)INT_MAX) {
        return 0;
    }
    const int band_hz = (int)dsd_real_if_usable_hz(DSD_IF_AUDIO_RATE_HZ, opts->real_if.if_hz);
    char text[256];
    if (rtl_stream_analog_fits_band(kind, width_hz, (int)rate_hz, band_hz, 1, text, sizeof text)) {
        return 0;
    }
    LOG_WARN("%s.\n", text);
    text[strcspn(text, ";")] = '\0';
    svc_why(why, why_size, "%s", text);
    return 1;
}

int
svc_replay_planned_rate_hz(const dsd_opts* opts, const dsd_state* state, int bw_khz, int bw_source, int frame_tetra,
                           int analog_family) {
    if (opts && dsd_opts_input_is_fixed_stream(opts) && svc_rtl_stream_running(opts, state)) {
        return svc_fixed_stream_planned_rate_hz(opts, bw_khz, frame_tetra);
    }
    if (!opts || !dsd_opts_input_is_iq_replay(opts) || !svc_rtl_stream_running(opts, state)) {
        return 0;
    }
    const rtl_stream_replay_request req = {bw_khz, bw_source, frame_tetra ? 1 : 0, analog_family ? 1 : 0};
    uint32_t rate_hz = 0U;
    if (rtl_stream_replay_replan_check_request(opts, &req, &rate_hz, NULL, NULL, 0U) != RTL_STREAM_REPLAN_DIFFERS) {
        return 0;
    }
    return rate_hz > (uint32_t)INT_MAX ? INT_MAX : (int)rate_hz;
}

#endif

int
svc_tetra_rate_advice(const dsd_opts* opts, const dsd_state* state, int brief, char* out, size_t out_size) {
    int rate_hz = 0;
#ifdef USE_RADIO
    if (opts) {
        rate_hz = svc_rtl_stream_running(opts, state) ? rtl_stream_get_request_rate_hz() : 0;
        /* A stream that does not run yet opens at the rate its spec plans to under the session's TETRA setting (issue
           #743), where TETRA's own rate is planned: not the analog bandwidth's rate. */
        if (rate_hz <= 0) {
            rate_hz = dsd_opts_input_is_fixed_stream(opts) ? dsd_input_dsp_rate_policy(opts).rate_hz
                                                           : svc_rtl_bw_dsp_rate_hz(opts, opts->rtl_dsp_bw_khz);
        }
    }
#else
    (void)state;
#endif
    return dsd_tetra_dsp_rate_advice(opts, rate_hz, brief, out, out_size);
}

int
svc_channel_map_refused_rows(const dsd_opts* opts, const dsd_state* state, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts || !state) {
        return 0;
    }
    int rate_hz = 0;
#ifdef USE_RADIO
    rate_hz = svc_rtl_stream_running(opts, state) ? rtl_stream_get_request_rate_hz() : 0;
    if (rate_hz <= 0) {
        rate_hz = svc_rtl_bw_dsp_rate_hz(opts, opts->rtl_dsp_bw_khz);
    }
#endif
    int first_row = -1;
    char brief[DSD_ANALOG_ERROR_TEXT_MAX];
    const int refused = dsd_engine_channel_scan_refused_rows(opts, state, rate_hz, &first_row, brief, sizeof brief);
    if (refused <= 0) {
        return 0;
    }
    /* Numbered as the scan names its rows ("Scan channel 3"). */
    char text[sizeof brief + 64];
    if (refused == 1) {
        DSD_SNPRINTF(text, sizeof text, "scan channel %d is skipped at every visit: %s", first_row + 1, brief);
    } else {
        DSD_SNPRINTF(text, sizeof text, "scan channel %d and %d more are skipped at every visit: %s", first_row + 1,
                     refused - 1, brief);
    }
    svc_why(why, why_size, "%s", text);
    LOG_WARN("WARNING: Channel map %s: %s.\n", opts->chan_in_file, text);
    return refused;
}

int
svc_store_analog_width_setting(dsd_opts* opts, const dsd_state* state, int kind, int width_hz) {
    return dsd_scan_mode_set_configured_analog_width(opts, state, kind, width_hz) == 1 ? 1 : 0;
}

void
svc_describe_analog_refusal(const dsd_opts* opts, int kind, int width_hz, char* why, size_t why_size) {
    /* The unset AM default is the 6 kHz filter AM runs; the unset NFM default refuses for no rate, so its text is the
       default's own width. */
    const int held_hz = svc_analog_held_width_hz(kind, width_hz);
    const int shown_hz = held_hz > 0 ? held_hz : dsd_analog_width_default_hz(kind);
    const char* label = dsd_analog_demod_label(kind);
    char width[DSD_ANALOG_WIDTH_TEXT_MAX];
    (void)dsd_analog_width_format(shown_hz, width, sizeof width);
    if (!opts) {
        svc_why(why, why_size, "the RTL front end refused %s %s (see log)", label, width);
        return;
    }
#ifdef USE_RADIO
    const int rtl_rate_hz = svc_rtl_bw_dsp_rate_hz(opts, opts->rtl_dsp_bw_khz);
    const int rate_hz = rtl_rate_hz > 0 ? rtl_rate_hz : rtl_stream_get_demod_rate_hz();
    if (rate_hz > 0 && held_hz > 0 && !dsd_analog_width_realizable(held_hz, rate_hz)) {
        svc_analog_rate_refusal(kind, held_hz, rate_hz, why, why_size);
        return;
    }
#endif
    svc_why(why, why_size, "the RTL front end refused %s %s (see log)", label, width);
}

/* What the monitor runs after a refused return to it (@p runs_hz, svc_describe_monitor_return_refusal()), for the end
   of its toast: the width it kept, the kind's default, or, when the default was refused too, @p default_refused (said
   only when the refused width, @p width_hz, was not that default). */
static void
svc_monitor_return_runs(const char* label, int width_hz, int runs_hz, const char* default_refused, char* runs,
                        size_t runs_size) {
    runs[0] = '\0';
    if (runs_hz > 0) {
        char kept[DSD_ANALOG_WIDTH_TEXT_MAX];
        (void)dsd_analog_width_format(runs_hz, kept, sizeof kept);
        DSD_SNPRINTF(runs, runs_size, "; the monitor keeps %s %s", label, kept);
    } else if (runs_hz == 0) {
        DSD_SNPRINTF(runs, runs_size, "; the monitor is back on the %s default", label);
    } else if (width_hz > 0) {
        DSD_SNPRINTF(runs, runs_size, "; the %s default %s", label, default_refused);
    }
}

void
svc_describe_monitor_return_refusal(const dsd_opts* opts, int kind, int width_hz, int runs_hz, char* why,
                                    size_t why_size) {
    const int held_hz = svc_analog_held_width_hz(kind, width_hz);
    const char* label = dsd_analog_demod_label(kind);
    char width[DSD_ANALOG_WIDTH_TEXT_MAX];
    (void)dsd_analog_width_format(held_hz > 0 ? held_hz : dsd_analog_width_default_hz(kind), width, sizeof width);
    char runs[DSD_ANALOG_WIDTH_TEXT_MAX + 48];
#ifdef USE_RADIO
    /* The rate the scan left the front end on, which a row's retune can have moved off the DSP bandwidth: the one the
       stream holds requests to from the moment a retune or start settles it (rtl_stream_get_request_rate_hz()), not
       the one rtl_dsp_bw_khz gives (svc_describe_analog_refusal()), nor the metrics rate, which follows only with the
       next I/Q block. */
    const int rate_hz = (opts && opts->audio_in_type == AUDIO_IN_RTL) ? rtl_stream_get_request_rate_hz() : 0;
    if (rate_hz > 0 && held_hz > 0 && !dsd_analog_width_realizable(held_hz, rate_hz)) {
        char rate[DSD_ANALOG_WIDTH_TEXT_MAX];
        (void)dsd_analog_width_format(rate_hz, rate, sizeof rate);
        svc_monitor_return_runs(label, width_hz, runs_hz, "does not fit it either", runs, sizeof runs);
        svc_why(why, why_size, "%s %s does not fit the %s DSP rate%s", label, width, rate, runs);
        return;
    }
#else
    (void)opts;
#endif
    /* A refusal the rate does not explain (no rate published, or one the width fits) points at the log. */
    svc_monitor_return_runs(label, width_hz, runs_hz, "is refused too", runs, sizeof runs);
    svc_why(why, why_size, "the RTL front end refused %s %s (see log)%s", label, width, runs);
}

/* Whether the scan row on air sets its own width of analog @p kind (--nfm-bandwidth-hz on an nfm row, --am-bandwidth-hz
   on an am row, issue #526), which is in force over the configured one until the row leaves. */
static int
svc_row_sets_width(const dsd_state* state, int kind) {
    const dsd_scan_option_values* row = dsd_scan_mode_row_options(state);
    return row && (row->present & DSD_SCAN_OPT_BANDWIDTH) != 0U
           && (row->channel_bw_kind == DSD_ANALOG_DEMOD_AM) == (kind == DSD_ANALOG_DEMOD_AM);
}

/* Whether the scan has an analog row or target of @p kind that sets no width of its own, and so runs the configured
   width of that kind whenever it is on air (issue #526): dsd_engine_scan_runs_configured_nfm_width() or _am_width(). */
static int
svc_scan_runs_configured_width(const dsd_opts* opts, const dsd_state* state, int kind) {
    return kind == DSD_ANALOG_DEMOD_AM ? dsd_engine_scan_runs_configured_am_width(opts, state)
                                       : dsd_engine_scan_runs_configured_nfm_width(opts, state);
}

/* The width of analog @p kind is in use while the configured analog preset runs that kind (the scan scope's configured
   view: a typed digital row on an analog session returns to the monitor when it ends), and on any session while the
   scan has an nfm or am row or target of that kind that sets no width of its own (issue #526), which runs it whenever
   it is on air: an edit made while another row is on air is held to the rate as well, rather than accepted and the row
   skipped at every visit. Only a scanner puts such a row on air, from the map or list it visits, and it leaves the row
   before that map or list changes, so the scanner's answer covers the row on air too
   (svc_scan_runs_configured_width()). The M17 encoder's monitor path never uses it. */
static int
svc_analog_width_in_use(const dsd_opts* opts, const dsd_state* state, int kind) {
    const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
    const int analog_only = configured ? configured->analog_only : opts->analog_only;
    const int configured_kind = configured ? configured->analog_demod : opts->analog_demod;
    if (analog_only == 1 && opts->m17encoder != 1 && configured_kind == kind) {
        return 1;
    }
    return svc_scan_runs_configured_width(opts, state, kind);
}

static void svc_restore_analog_width_now(dsd_opts* opts, const dsd_state* state, int kind, int kept_hz,
                                         int configured_before_hz);

void
svc_restore_analog_width(dsd_opts* opts, const dsd_state* state, int kind, int kept_hz, int configured_before_hz) {
    if (!opts || !dsd_analog_demod_is_valid(kind)) {
        return;
    }
    const int configured_before = dsd_scan_mode_configured_analog_width(opts, state, kind);
    const int in_force_before = dsd_app_analog_width_setting_hz(opts, kind);
    svc_restore_analog_width_now(opts, state, kind, kept_hz, configured_before_hz);
    /* A width that changed back is a setting put back (issue #1024); one already where the front end kept it is not. */
    if (dsd_scan_mode_configured_analog_width(opts, state, kind) != configured_before
        || dsd_app_analog_width_setting_hz(opts, kind) != in_force_before) {
        svc_note_setting_put_back();
    }
}

static void
svc_restore_analog_width_now(dsd_opts* opts, const dsd_state* state, int kind, int kept_hz, int configured_before_hz) {
    if (!dsd_scan_mode_configured_view(state)) {
        (void)svc_store_analog_width_setting(opts, state, kind, kept_hz);
        return;
    }
    /* Under a scan row the width the front end kept can be a row's own (the row on air's, or the one a retune in flight
       had not moved it off yet): the configured width only goes back to its own value from before the change. */
    if (configured_before_hz >= 0) {
        (void)svc_store_analog_width_setting(opts, state, kind, configured_before_hz);
    }
    if (svc_row_sets_width(state, kind)) {
        /* The row's own width was the one refused: the configured one never reached the front end. */
        if (kind == DSD_ANALOG_DEMOD_AM) {
            opts->analog_am_bandwidth_hz = kept_hz;
        } else {
            opts->analog_nfm_bandwidth_hz = kept_hz;
        }
    }
}

int
svc_check_analog_bandwidth(const dsd_opts* opts, const dsd_state* state, int kind, int width_hz, char* why,
                           size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts || !dsd_analog_demod_is_valid(kind) || !svc_analog_width_in_range(kind, width_hz, why, why_size)) {
        return -1;
    }
#ifdef USE_RADIO
    /* The IF audio input selected but stopped (issue #1027): no stream asks the front end, and its start would refuse a
       monitor its IF band cannot carry at the rate it is planned to, the default (0) included. Analog runs TETRA off. */
    if (dsd_opts_input_is_if_audio(opts) && !svc_rtl_stream_running(opts, state)
        && svc_if_audio_planned_band_refusal(opts, opts->audio_in_dev, kind, width_hz, opts->rtl_dsp_bw_khz, 0, why,
                                             why_size)) {
        return -1;
    }
#endif
    const int held_hz = svc_analog_held_width_hz(kind, width_hz);
    if (held_hz == 0) {
        return 0; /* the unset NFM default keeps the historical filter rule and is never refused for its rate */
    }
    /* No channel filter runs on PCM input, which takes the width as stored and unused (as a PCM start does): only a
       radio input needs the filter DSD_NEO_CHANNEL_LPF=0 turns off and runs at a DSP rate, and a switch onto one holds
       the width to both (svc_check_rtl_input_analog_width(), and svc_check_airspy_input_analog_width() for an Airspy,
       which runs at its DSP bandwidth too). A PCM input a live switch put an RTL session on keeps
       the RTL device string, whose DSP bandwidth is no rate that input runs at. */
    if (!dsd_opts_input_is_radio(opts)) {
        return 0;
    }
    if (!svc_analog_width_env_allows(kind, width_hz, why, why_size)) {
        return -1;
    }
#ifdef USE_RADIO
    if (svc_rtl_stream_running(opts, state)) {
        /* The front end logs a refusal with the validator's text itself. */
        if (rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, kind, width_hz) == 0) {
            return 0;
        }
        svc_describe_analog_refusal(opts, kind, width_hz, why, why_size);
        return -1;
    }
    if (!svc_analog_width_fits_rtl_rate(kind, held_hz, svc_rtl_bw_dsp_rate_hz(opts, opts->rtl_dsp_bw_khz), why,
                                        why_size)) {
        return -1;
    }
#else
    (void)state;
#endif
    return 0;
}

int
svc_check_analog_bandwidth_any_rate(int kind, int width_hz, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    return (dsd_analog_demod_is_valid(kind) && svc_analog_width_in_range(kind, width_hz, why, why_size)
            && svc_analog_width_env_allows(kind, width_hz, why, why_size))
               ? 0
               : -1;
}

int
svc_check_analog_bandwidth_for_rtl_bw(int kind, int width_hz, int rtl_bw_khz, char* why, size_t why_size) {
    if (svc_check_analog_bandwidth_any_rate(kind, width_hz, why, why_size) != 0) {
        return -1;
    }
    /* The reopened device is an RTL-SDR or rtl_tcp one, whose rate is its DSP bandwidth: saturated, never overflowed,
       for an out-of-range bandwidth, which no width then fits. */
    const int rate_hz = dsd_app_analog_rtl_bw_rate_hz("rtl", AUDIO_IN_RTL, rtl_bw_khz);
    const int held_hz = svc_analog_held_width_hz(kind, width_hz);
    if (held_hz == 0 || rate_hz <= 0 || dsd_analog_width_realizable(held_hz, rate_hz)) {
        return 0;
    }
    if (rtl_bw_khz > DSD_ANALOG_RTL_DSP_BW_MAX_KHZ) {
        /* Above every selectable DSP bandwidth, the rate it would give is no DSP rate to name: the setting is what is
           wrong. */
        char fits[32];
        char text[128];
        (void)dsd_analog_width_fitting_rtl_bandwidths(held_hz, fits, sizeof fits);
        DSD_SNPRINTF(text, sizeof text, "rtl_bw_khz %d is not a DSP bandwidth; use a %s kHz DSP bandwidth", rtl_bw_khz,
                     fits);
        svc_why(why, why_size, "%s", text);
        LOG_WARN("%s.\n", text);
        return -1;
    }
    return svc_analog_width_fits_rtl_rate(kind, held_hz, rate_hz, why, why_size) ? 0 : -1;
}

int
svc_check_analog_bandwidth_at_rate(int kind, int width_hz, int rate_hz, char* why, size_t why_size) {
    if (svc_check_analog_bandwidth_any_rate(kind, width_hz, why, why_size) != 0) {
        return -1;
    }
    const int held_hz = svc_analog_held_width_hz(kind, width_hz);
    if (held_hz == 0) {
        return 0;
    }
    return svc_analog_width_fits_rtl_rate(kind, held_hz, rate_hz, why, why_size) ? 0 : -1;
}

/* svc_note_setting_put_back(): written and read on the decoder thread. */
static unsigned int g_setting_put_backs;

void
svc_note_setting_put_back(void) {
    g_setting_put_backs++;
}

unsigned int
svc_setting_put_back_count(void) {
    return g_setting_put_backs;
}

int
svc_set_analog_bandwidth(dsd_opts* opts, const dsd_state* state, int kind, int width_hz, int guarded, char* why,
                         size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts || !state || !dsd_analog_demod_is_valid(kind)
        || !svc_analog_width_in_range(kind, width_hz, why, why_size)) {
        return -1;
    }
    if (svc_analog_width_in_use(opts, state, kind)
        && svc_check_analog_bandwidth(opts, state, kind, width_hz, why, why_size) != 0) {
        return -1;
    }
    const svc_rigctl_session before = svc_rigctl_session_now(opts, state);
    const int previous_hz = dsd_scan_mode_configured_analog_width(opts, state, kind);
    /* The configured width, without suspending a scan row (issue #526): a row that sets its own width keeps it in force
       until it leaves, and nothing reaches the front end until then. */
    if (svc_store_analog_width_setting(opts, state, kind, width_hz) == 1
        && svc_publish_analog_bandwidth(opts, state, kind, previous_hz) != 0) {
        /* The front end refused the request after all: the rate moved since the check (a retune). */
        (void)svc_store_analog_width_setting(opts, state, kind, previous_hz);
        if (width_hz != previous_hz) {
            svc_note_setting_put_back(); /* a retry of the width in force changed nothing back */
        }
        svc_describe_analog_refusal(opts, kind, width_hz, why, why_size);
        return -1;
    }
    /* On audio input a rigctl peer demodulates, and the width is the passband it is asked for while the monitor of
       that kind runs (issue #621): asked at once, as the front end is, rather than at the next retune, and asked again
       when resubmitted unchanged, since a refused transition can have left the peer off it. */
    if (svc_rigctl_follow_edit(opts, state, &before, kind, guarded) >= 0) {
        return 0;
    }
    /* Refused, or the reply lost: the width goes back, and the peer, which may run either passband, is asked for the
       one the session runs again. Asked as the edit was, whether or not the request changed: a retry of the width in
       force goes back to the very same request, and only the peer record knows whether the peer runs it (it does not
       after a lost reply). */
    const svc_rigctl_session refused = svc_rigctl_session_now(opts, state);
    (void)svc_store_analog_width_setting(opts, state, kind, previous_hz);
    if (width_hz != previous_hz) {
        svc_note_setting_put_back(); /* a retry of the width in force changed nothing back */
    }
    (void)svc_rigctl_follow_edit(opts, state, &refused, kind, guarded);
    char setting[DSD_APP_ANALOG_WIDTH_TEXT_MAX];
    (void)dsd_app_analog_width_setting_format(width_hz, setting, sizeof setting);
    svc_why(why, why_size, "%s bandwidth -> %s: the rigctl peer refused the passband", dsd_analog_demod_label(kind),
            setting);
    return -1;
}

int
svc_apply_rigctl_setmod_bw(dsd_opts* opts, const dsd_state* state, int hz, int guarded, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts) {
        svc_why(why, why_size, "%s", "Rigctl setmod BW: no decoder options to set it in");
        return -1;
    }
    const svc_rigctl_session before = svc_rigctl_session_now(opts, state);
    const int previous_hz = opts->setmod_bw;
    svc_set_rigctl_setmod_bw(opts, hz);
    /* -B is what the FM monitor asks a rigctl peer for while no NFM width is in force (issue #621), asked whenever it
       is edited there; elsewhere -B waits for the next tune. */
    if (svc_rigctl_follow_edit(opts, state, &before, SVC_RIGCTL_EDIT_SETMOD_BW, guarded) >= 0) {
        return 0;
    }
    /* As for a width: -B goes back, and the peer is asked again as the edit was, a retry of the -B in force
       included. */
    const int refused_hz = opts->setmod_bw;
    const svc_rigctl_session refused = svc_rigctl_session_now(opts, state);
    opts->setmod_bw = previous_hz;
    if (refused_hz != previous_hz) {
        svc_note_setting_put_back(); /* a retry of the -B in force changed nothing back */
    }
    (void)svc_rigctl_follow_edit(opts, state, &refused, SVC_RIGCTL_EDIT_SETMOD_BW, guarded);
    svc_why(why, why_size, "Rigctl setmod BW -> %d Hz: the rigctl peer refused the passband", refused_hz);
    return -1;
}

#ifdef USE_RADIO

/* Whether an analog width is held to a DSP rate: 1 with its kind and configured width (0 = the kind's default), which
   svc_analog_held_width_hz() turns into the width a DSP rate is held to. The configured analog preset's own kind and
   width (app_control's analog width view shows the preset), so a scan row on an analog session, whose leave returns to
   the monitor, still holds it: a typed digital row, or an nfm row (issue #526) on a session whose preset runs another
   demodulator (AM), which runs FM at a width of its own meanwhile and is held to the rate apart. On any other session,
   the configured NFM width while the scan has an nfm row or target without a width of its own, which runs it when it
   comes on air. 0 otherwise, with the unset NFM default, which holds nothing. The configured AM width the scan's am
   rows or targets run is held beside whichever this returns (svc_scan_width_beside_preset(), issue #526). */
static int
svc_configured_analog_width(const dsd_opts* opts, const dsd_state* state, int* kind, int* configured_hz) {
    dsd_app_analog_width_view view;
    (void)dsd_app_analog_width_view_get(opts, state, NULL, &view);
    if (view.shown) {
        const dsd_scan_settings* configured = dsd_scan_mode_configured_view(state);
        *kind = configured ? configured->analog_demod : opts->analog_demod;
        *configured_hz = dsd_scan_mode_configured_analog_width(opts, state, *kind);
        return 1;
    }
    *kind = DSD_ANALOG_DEMOD_FM;
    *configured_hz = 0;
    if (!dsd_engine_scan_runs_configured_nfm_width(opts, state)) {
        return 0;
    }
    *configured_hz = dsd_scan_mode_configured_analog_width(opts, state, DSD_ANALOG_DEMOD_FM);
    return 1;
}

/* Whether a DSP rate holds the configured width of analog @p row_kind beside the configured preset's own width
   (@p preset_kind, which holds its own): on a session whose preset runs another kind (AM, issue #524) or none, the
   scan's nfm or am rows or targets without a width of their own run the configured width of their kind whenever they
   come on air (svc_scan_runs_configured_width()), the AM default included, which AM holds as its 6 kHz. */
static int
svc_scan_width_beside_preset(const dsd_opts* opts, const dsd_state* state, int preset_kind, int row_kind) {
    return row_kind != preset_kind && svc_scan_runs_configured_width(opts, state, row_kind);
}

/* Whether analog width @p configured_hz of @p kind (0 = the kind's default) can open at @p rate_hz (0: no rate to hold
   it to, only the rules every rate shares). The unset NFM default always can. */
static int
svc_input_width_fits(int kind, int configured_hz, int rate_hz, char* why, size_t why_size) {
    const int held_hz = svc_analog_held_width_hz(kind, configured_hz);
    return held_hz <= 0
           || (svc_analog_width_env_allows(kind, configured_hz, why, why_size)
               && svc_analog_width_fits_rtl_rate(kind, held_hz, rate_hz, why, why_size));
}

/* The analog widths an input switch opens a stream with, held to @p rate_hz, the rate the RTL DSP bandwidth gives the
   device it opens (0: an I/Q replay, against whose rate its start checks the width in force; only the rules every rate
   shares). */
static int
svc_check_input_analog_width_at(const dsd_opts* opts, const dsd_state* state, int rate_hz, char* why, size_t why_size) {
    int kind = DSD_ANALOG_DEMOD_FM;
    int configured_hz = 0;
    (void)svc_configured_analog_width(opts, state, &kind, &configured_hz);
    /* Only the configured width: the radio rows refuse a switch while a scan is in force (ui_input_switch_refused(),
       issue #671), so no scan row's width, and no row width in force, meets a switch. */
    return svc_input_width_fits(kind, configured_hz, rate_hz, why, why_size) ? 0 : -1;
}

void
svc_rtl_row_destination(const dsd_opts* opts, char* out, size_t out_size) {
    /* The terminal's row names the same device (dsd_app_radio_source_name()), so the rule lives in the view. */
    dsd_app_radio_row_destination(opts, out, out_size);
}

int
svc_check_rtl_input_analog_width(const dsd_opts* opts, const dsd_state* state, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts) {
        return -1;
    }
    /* Input > Switch source > RTL-SDR opens the device svc_rtl_row_destination() names at its DSP bandwidth: an
       RTL-SDR, rtl_tcp or SoapySDR one (the SoapySDR device stepped to it, issue #806). A replay runs at its capture's
       rate, which its start checks. */
    char dev[sizeof opts->audio_in_dev];
    svc_rtl_row_destination(opts, dev, sizeof dev);
    return svc_check_input_analog_width_at(
        opts, state, dsd_app_analog_rtl_bw_rate_hz(dev, AUDIO_IN_RTL, opts->rtl_dsp_bw_khz), why, why_size);
}

int
svc_check_airspy_input_analog_width(const dsd_opts* opts, const dsd_state* state, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts) {
        return -1;
    }
    /* The Airspy runs at the DSP bandwidth, which the live rate step lands its capture rate on (issue #806). */
    return svc_check_input_analog_width_at(
        opts, state, dsd_app_analog_rtl_bw_rate_hz("airspy", AUDIO_IN_RTL, opts->rtl_dsp_bw_khz), why, why_size);
}

const char*
svc_radio_input_label(const dsd_opts* opts) {
    if (!opts) {
        return "RTL-SDR";
    }
    const char* dev = opts->audio_in_dev;
    if (dsd_opts_audio_in_dev_is_airspy_spec(dev)) {
        return "Airspy";
    }
    if (dsd_opts_audio_in_dev_is_soapy_spec(dev)) {
        return "SoapySDR";
    }
    if (dsd_opts_audio_in_dev_is_rtltcp_spec(dev)) {
        return "rtl_tcp";
    }
    if (dsd_opts_audio_in_dev_is_iqreplay_spec(dev)) {
        return "I/Q replay";
    }
    if (dsd_opts_audio_in_dev_is_if_audio_spec(dev)) {
        /* Its words' name is "IF audio input", which "the %s input" would double (issue #1027 B2). */
        return "IF audio";
    }
    if (dsd_opts_audio_in_dev_is_fixed_stream_spec(dev)) {
        return dsd_fixed_stream_words_of(dsd_opts_audio_in_dev_fixed_stream_kind(dev))->name;
    }
    return "RTL-SDR";
}

/* Why the input @p opts describes refused analog @p kind at @p width_hz (0 = the kind's default) at @p rate_hz, the DSP
   rate it delivers (0: none known), which its stream logged in full: the width's range, the environment rule, or the
   width against that rate with the fix for what sets it; a width the rate fits, refused for a reason the log gives (a
   replay that decimates after the demodulator), points at the log. */
static void
svc_describe_input_width_refusal(const dsd_opts* opts, int kind, int width_hz, int rate_hz, char* why,
                                 size_t why_size) {
    if (!svc_analog_width_in_range(kind, width_hz, why, why_size)
        || !svc_analog_width_env_rule(kind, width_hz, 0, why, why_size)) {
        return;
    }
    const int held_hz = svc_analog_held_width_hz(kind, width_hz);
    if (held_hz > 0 && rate_hz > 0 && !dsd_analog_width_realizable(held_hz, rate_hz)) {
        svc_analog_rate_refusal(kind, held_hz, rate_hz, why, why_size);
        return;
    }
    char width[DSD_ANALOG_WIDTH_TEXT_MAX];
    (void)dsd_analog_width_format(held_hz > 0 ? held_hz : dsd_analog_width_default_hz(kind), width, sizeof width);
    svc_why(why, why_size, "the %s input refused %s %s (see log)", svc_radio_input_label(opts),
            dsd_analog_demod_label(kind), width);
}

int
svc_describe_start_failure(const dsd_opts* opts, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts) {
        return 0;
    }
    int kind = DSD_ANALOG_DEMOD_FM;
    int width_hz = 0;
    int rate_hz = 0;
    if (rtl_stream_start_analog_refusal(&kind, &width_hz, &rate_hz) != 1) {
        svc_why(why, why_size, "the %s input did not start (see log)", svc_radio_input_label(opts));
        return 0;
    }
    svc_describe_input_width_refusal(opts, kind, width_hz, rate_hz, why, why_size);
    return 1;
}

int
svc_check_started_stream_analog(const dsd_opts* opts, int kind, int width_hz, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts || !dsd_analog_demod_is_valid(kind)) {
        return -1;
    }
    /* The stream logs a refusal with the validator's text itself. */
    if (rtl_stream_check_analog_profile(DSD_RX_FAMILY_ANALOG, kind, width_hz) == 0) {
        return 0;
    }
    /* The rate the new stream published when it started: the demod thread's metrics rate can still be the stream's
       before it until its first block. */
    svc_describe_input_width_refusal(opts, kind, width_hz, rtl_stream_get_request_rate_hz(), why, why_size);
    return -1;
}

int
svc_rtl_enable_input_locked(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    opts->audio_in_type = AUDIO_IN_RTL;
    /* Ensure an RTL stream is ready immediately when switching inputs. */
    return svc_rtl_restart_locked(opts, state);
}

int
svc_rtl_restart(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    /* P25 retunes hold this guard through their synchronous wait and
     * orchestrator bookkeeping. Quiesce them before destroying the stream's
     * wait primitives or replacing the context they use. */
    p25_sm_tick_guard_enter();
    const int result = svc_rtl_restart_locked(opts, state);
    p25_sm_tick_guard_leave();
    return result;
}

/* Stop and destroy any existing stream context. An I/Q replay stopped here restarts from the capture's first sample, if
   at all, so its decode time can no longer follow the capture: the decode clock goes back to the system clock with the
   stream stopped (issue #572). When the input is still that replay, the restart replays it on the system clock, which
   is logged once, at the leave. The replay centre the decoder last read goes with the stream (issue #575): every stop,
   restart, input switch and rollback comes here, so a live radio that replaces the replay reads its own centre. A
   run-time re-plan (svc_rtl_replay_replan_locked(), issue #701) passes @p keep_replay_clock: the replay it reopens
   resumes where this one stopped and its media time goes on from there, so decode time stays on the capture. */
static void
svc_rtl_stop_ex_locked(dsd_opts* opts, dsd_state* state, int keep_replay_clock) {
    if (state->rtl_ctx) {
        /* A tune still pending, which the stop drops, lands if a restart's new stream opens on its target (issue
           #644): the scans note it here, and svc_rtl_restart_locked(), or the recovery after a restart whose start
           failed (svc_rtl_restart_recovery_locked()), tells them where the stream reopened. */
        dsd_engine_manual_tune_stream_stopping(opts, state);
        dsd_engine_channel_scan_stream_stopping(opts, state);
        dsd_engine_trunk_scan_stream_stopping(opts, state);
        rtl_stream_stop(state->rtl_ctx);
        rtl_stream_destroy(state->rtl_ctx);
        state->rtl_ctx = NULL;
    }
    opts->rtl_started = 0;
    opts->rtl_needs_restart = 0;
    dsd_opts_forget_iq_replay_center(opts);
    if (keep_replay_clock) {
        return;
    }
    const int leaves_replay = dsd_decode_clock_source() == DSD_DECODE_CLOCK_REPLAY;
    dsd_engine_decode_clock_leave_replay(opts, state);
    if (leaves_replay && dsd_opts_input_is_iq_replay(opts)) {
        LOG_INFO("IQ replay restarted mid-run; decode timestamps now follow the system clock.\n");
    }
}

static void
svc_rtl_stop_locked(dsd_opts* opts, dsd_state* state) {
    svc_rtl_stop_ex_locked(opts, state, 0);
}

/* A stream opens with the operator's last tuner autogain setting or the environment default. Under --trunk-scan the
   scan's configured setting rules instead, as every retune's gain profile applies it: off under a manual gain, the
   configured one under AGC (issue #518 follow-up), so a restart leaves the supervisor as the gain readout says. It is
   enforced for the scan only (rtl_stream_enforce_tuner_autogain()), never recorded as the operator's setting. Airspy
   runs no supervisor. */
static void
svc_apply_scan_autogain(const dsd_opts* opts, const dsd_state* state) {
    int configured = 0;
    if (dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)
        || !dsd_engine_trunk_scan_saved_tuner_autogain(state, &configured)) {
        return;
    }
    rtl_stream_enforce_tuner_autogain(opts->rtl_gain_value > 0 ? 0 : configured);
}

/* The decode mode a Phase 2 call belongs to: the decoders on, the analog monitor and the M17 encoder, and the modulation
   choice. */
enum { SVC_RTL_MODE_KEY_FIELDS = 20 };

static void
svc_rtl_mode_key(const dsd_opts* opts, int out[SVC_RTL_MODE_KEY_FIELDS]) {
    const int key[SVC_RTL_MODE_KEY_FIELDS] = {
        opts->frame_dstar,
        opts->frame_x2tdma,
        opts->frame_p25p1,
        opts->frame_p25p2,
        opts->frame_nxdn48,
        opts->frame_nxdn96,
        opts->frame_dmr,
        opts->frame_dpmr,
        opts->frame_provoice,
        opts->frame_ysf,
        opts->frame_m17,
        opts->frame_tetra,
        opts->analog_only,
        opts->m17encoder,
        opts->mod_c4fm,
        opts->mod_qpsk,
        opts->mod_gfsk,
        opts->mod_cli_lock,
        opts->mod_p25p2_profile_lock,
        opts->mod_p25p2_c4fm,
    };
    DSD_MEMCPY(out, key, sizeof key);
}

/* What the radio stream ran as the command that may restart it began (svc_rtl_hold_running_stream()). Decoder thread
   only, as every restart is. */
static struct {
    int known;
    char dev[sizeof(((dsd_opts*)0)->audio_in_dev)];
    uint64_t source_key;
    uint32_t options_hz;  /* the frequency the options named then */
    int adopted;          /* the options were given receiver_hz since: what they name from there on is the command's */
    uint32_t receiver_hz; /* where the receiver was tuned */
    int mode_key[SVC_RTL_MODE_KEY_FIELDS];
    int p25p2;           /* a settled P25 Phase 2 call, on that receiver, frequency and mode */
    int opened_on_p25p2; /* the last start opened on it */
    int carrier_left;    /* the boundary of a frequency the options did not name has run */
} g_svc_rtl_ran;

/* Whether a scan has the receiver: a -Y list, typed or not, running or resuming, or a scan row's scope. A paused one does
   not. */
static int
svc_rtl_scan_runs(const dsd_opts* opts, const dsd_state* state) {
    return dsd_channel_scan_owns_tuner(opts, state) || dsd_scan_mode_updating(state)
           || dsd_scan_mode_configured_view(state) != NULL;
}

/* Where the receiver is tuned: the options' frequency, or the one the receiver last applied when a tune DSD-neo did not
   make (--rtl-udp-control) moved it alone. The options' stands beside rigctl, whose peer holds the channel, on a stream
   DSD-neo cannot tune, during a tune, whose target they name already, and while a scan runs, whose row they name with the
   row's settings and label. */
static uint32_t
svc_rtl_receiver_hz(const dsd_opts* opts, const dsd_state* state, int tuning) {
    uint32_t applied_hz = 0U;
    if (opts->use_rigctl == 1 || dsd_opts_input_has_fixed_tuning(opts) || tuning || svc_rtl_scan_runs(opts, state)
        || rtl_stream_get_last_applied_freq(&applied_hz) != 0 || applied_hz == 0U) {
        return opts->rtlsdr_center_freq;
    }
    return applied_hz;
}

/* Whether the P25 machine follows a Phase 2 (TDMA) voice grant on the receiver's frequency, and the options name it. */
static int
svc_rtl_follows_p25p2_grant(const dsd_opts* opts) {
    const p25_sm_ctx_t* sm = p25_sm_get_ctx();
    return dsd_opts_trunk_vc_followed(opts) && sm && sm->state == P25_SM_TUNED && sm->vc_is_tdma == 1
           && sm->vc_freq_hz == (long)g_svc_rtl_ran.receiver_hz
           && opts->rtlsdr_center_freq == g_svc_rtl_ran.receiver_hz;
}

/* Whether the receiver runs the Phase 2 profile, 6000 sym/s on four levels through the CQPSK chain, with no receive
   request waiting to change it. */
static int
svc_rtl_receives_p25p2(void) {
    int symbol_rate_hz = 0;
    int levels = 0;
    int cqpsk = 0;
    return rtl_stream_receive_request_outcome(rtl_stream_receive_request_seq()) != RTL_STREAM_RX_REQUEST_PENDING
           && rtl_stream_get_symbol_profile_full(&symbol_rate_hz, &levels, NULL) == 0
           && rtl_stream_get_cqpsk_status(&cqpsk, NULL) == 0 && symbol_rate_hz == 6000 && levels == 4 && cqpsk != 0;
}

/* Whether a Phase 2 (TDMA) voice grant is followed on the frequency the options name, with the receiver and the decoder both
   on its profile: 6000 sym/s on the CQPSK chain, which the grant picked and no option of a Phase 1 and 2 session names.
   Nothing may be on its way to change that: no tune in progress (@p tuning) and no receive request waiting. Not while a
   scan runs, whose row publishes its own profile. Any other profile, a control channel tried on Phase 2 included, is left
   to the options' default at a restart, and found again. */
static int
svc_rtl_runs_p25p2_call(const dsd_opts* opts, const dsd_state* state, int tuning) {
    return !tuning && !svc_rtl_scan_runs(opts, state) && svc_rtl_follows_p25p2_grant(opts) && opts->frame_p25p2 == 1
           && opts->analog_only != 1 && state->sps_hunt_idx == DSD_FRAME_SYNC_SPS_PROFILE_6000_4 && state->rf_mod == 1
           && svc_rtl_receives_p25p2();
}

void
svc_rtl_hold_running_stream(const dsd_opts* opts, const dsd_state* state) {
    DSD_MEMSET(&g_svc_rtl_ran, 0, sizeof g_svc_rtl_ran);
    if (!opts || !state || opts->audio_in_type != AUDIO_IN_RTL || !state->rtl_ctx) {
        return;
    }
    const int tuning = svc_tune_in_progress();
    g_svc_rtl_ran.known = 1;
    DSD_MEMCPY(g_svc_rtl_ran.dev, opts->audio_in_dev, sizeof g_svc_rtl_ran.dev);
    g_svc_rtl_ran.source_key = dsd_engine_stream_source_key(opts);
    g_svc_rtl_ran.options_hz = opts->rtlsdr_center_freq;
    g_svc_rtl_ran.receiver_hz = svc_rtl_receiver_hz(opts, state, tuning);
    svc_rtl_mode_key(opts, g_svc_rtl_ran.mode_key);
    g_svc_rtl_ran.p25p2 = svc_rtl_runs_p25p2_call(opts, state, tuning);
}

void
svc_rtl_release_running_stream(void) {
    DSD_MEMSET(&g_svc_rtl_ran, 0, sizeof g_svc_rtl_ran);
}

/* Name the receiver's own frequency in @p opts. One a tune DSD-neo did not make put it on is another carrier than the
   decoder was on: what was followed and heard there ends, the tuning has moved, and the frequency tuned last is forgotten
   (dsd_engine_legacy_tune_caches_forget(), the boundary's). Caller holds the P25 SM tick guard. */
static void
svc_rtl_name_receiver_frequency(dsd_opts* opts, dsd_state* state) {
    if (opts->rtlsdr_center_freq == g_svc_rtl_ran.receiver_hz) {
        return;
    }
    opts->rtlsdr_center_freq = g_svc_rtl_ran.receiver_hz;
    if (!g_svc_rtl_ran.carrier_left) {
        /* Once for the command: a rollback puts the options' old frequency back before the recovery start. */
        g_svc_rtl_ran.carrier_left = 1;
        svc_operator_carrier_boundary(opts, state, 1);
        dsd_state_note_tuning_change(state);
    }
}

void
svc_rtl_adopt_receiver_frequency(dsd_opts* opts, dsd_state* state) {
    if (opts && state && g_svc_rtl_ran.known) {
        svc_rtl_name_receiver_frequency(opts, state);
        g_svc_rtl_ran.adopted = 1;
    }
}

/* The dongle the device field of @p spec opens, an empty field as index 0. */
static dsd_rtl_dev_kind
svc_rtl_spec_dongle(const char* spec, int* index, char* serial, size_t serial_size) {
    *index = 0;
    serial[0] = '\0';
    const dsd_rtl_dev_kind kind = dsd_rtl_spec_device(spec, index, serial, serial_size);
    return kind == DSD_RTL_DEV_EMPTY ? DSD_RTL_DEV_INDEX : kind;
}

/* Whether the `rtl` specs @p a and @p b open one dongle, however each writes it: the same serial (`00000001` or
   `serial=00000001`), or the same index (dsd_rtl_spec_select_device()). 0 when either is no `rtl` spec. */
static int
svc_rtl_specs_name_one_dongle(const char* a, const char* b) {
    int index_a = 0;
    int index_b = 0;
    char serial_a[DSD_RTL_SERIAL_MAX + 1];
    char serial_b[DSD_RTL_SERIAL_MAX + 1];
    const dsd_rtl_dev_kind kind = svc_rtl_spec_dongle(a, &index_a, serial_a, sizeof serial_a);
    return kind != DSD_RTL_DEV_INVALID && kind == svc_rtl_spec_dongle(b, &index_b, serial_b, sizeof serial_b)
           && index_a == index_b && strcmp(serial_a, serial_b) == 0;
}

/* Whether the options open the receiver that ran. A local dongle is the one the spec names: the options' own index and
   serial are the last opened one's until the open has selected the new one. */
static int
svc_rtl_opens_the_receiver_that_ran(const dsd_opts* opts) {
    if (!g_svc_rtl_ran.known) {
        return 0;
    }
    const int ran_dongle = svc_rtl_specs_name_one_dongle(g_svc_rtl_ran.dev, g_svc_rtl_ran.dev);
    const int next_dongle = svc_rtl_specs_name_one_dongle(opts->audio_in_dev, opts->audio_in_dev);
    if (ran_dongle || next_dongle) {
        return svc_rtl_specs_name_one_dongle(g_svc_rtl_ran.dev, opts->audio_in_dev);
    }
    return g_svc_rtl_ran.source_key == dsd_engine_stream_source_key(opts);
}

/* A start opens where the receiver that ran was tuned, on that receiver or another DSD-neo tunes, unless the options name
   another frequency since. Returns whether it opens on the P25 Phase 2 call that ran, on that receiver, on that frequency
   and in that mode: an I/Q replay that starts over, not where it stopped, does so on its first channel, not the call's. */
static int
svc_rtl_open_where_it_ran(dsd_opts* opts, dsd_state* state) {
    g_svc_rtl_ran.opened_on_p25p2 = 0;
    if (g_svc_rtl_ran.known && !g_svc_rtl_ran.adopted && opts->rtlsdr_center_freq == g_svc_rtl_ran.options_hz
        && !dsd_opts_input_has_fixed_tuning(opts)) {
        svc_rtl_name_receiver_frequency(opts, state);
    }
    if (!svc_rtl_opens_the_receiver_that_ran(opts)) {
        return 0;
    }
    int mode_key[SVC_RTL_MODE_KEY_FIELDS];
    svc_rtl_mode_key(opts, mode_key);
    const int rewinds = dsd_opts_input_is_iq_replay(opts) && !opts->iq_replay_resume_pending;
    g_svc_rtl_ran.opened_on_p25p2 = g_svc_rtl_ran.p25p2 && !rewinds
                                    && opts->rtlsdr_center_freq == g_svc_rtl_ran.receiver_hz
                                    && memcmp(mode_key, g_svc_rtl_ran.mode_key, sizeof mode_key) == 0;
    return g_svc_rtl_ran.opened_on_p25p2;
}

/* The stream opened on the Phase 2 call that ran: the decoder goes on with it, whatever preset the command staged over it,
   timed for the output rate the stream delivers, which a DSP bandwidth or the digital resample policy moves. The symbol
   reader rescales only at its next symbol, and the hunt reads the timing before that: 3 samples per symbol, 6000 sym/s at
   16 kHz, are nearest Phase 1's 4800 at 12 kHz. After any other start the decoder is left to the command and frame sync. */
static void
svc_rtl_follow_started_stream(const dsd_opts* opts, dsd_state* state) {
    const int rate_hz = state->rtl_ctx ? (int)rtl_stream_output_rate(state->rtl_ctx) : 0;
    if (!g_svc_rtl_ran.opened_on_p25p2 || rate_hz <= 0) {
        return;
    }
    if (state->sps_hunt_idx != DSD_FRAME_SYNC_SPS_PROFILE_6000_4) {
        state->sps_hunt_idx = DSD_FRAME_SYNC_SPS_PROFILE_6000_4;
        dsd_frame_sync_sps_hunt_restart_dwell(state);
    }
    if (state->rf_mod != 1) {
        state->rf_mod = 1;
        dsd_frame_sync_reset_mod_state();
    }
    const int sps = dsd_opts_compute_sps_rate(opts, 6000, rate_hz);
    dsd_state_set_symbol_timing(state, sps, dsd_opts_symbol_center(sps), 6000);
    state->symbol_timing_rate_hz = rate_hz;
    dsd_symbol_note_timing_rate(rate_hz);
}

/* Create and start the stream on the squelch the options hold, the analog default where it belongs (issue #899): on
   the gate the decoder resolves for this start when nothing holds it, else on the analog family closed until the
   decoder writes its gate, and off the monitor under the session's own squelch, resolved here on the decoder thread
   (never a scan row's, which the options may hold). 0, or -1 with no stream. */
static int
svc_rtl_open_on_the_channel_squelch_locked(dsd_opts* opts, dsd_state* state) {
    rtl_stream_start_gate start_gate;
    DSD_MEMSET(&start_gate, 0, sizeof start_gate);
    start_gate.p25p2 = svc_rtl_open_where_it_ran(opts, state);
    (void)dsd_squelch_analog_default_sync(opts, state);
    start_gate.resolved =
        dsd_engine_receiver_gate_resolve_start(opts, state, &start_gate.gate, &start_gate.digital, &start_gate.session);
    int rc = rtl_stream_create(opts, &state->rtl_ctx) < 0 ? -1 : 0;
    if (rc == 0 && rtl_stream_start_gated(state->rtl_ctx, &start_gate) < 0) {
        rtl_stream_destroy(state->rtl_ctx);
        state->rtl_ctx = NULL;
        rc = -1;
    }
    if (rc == 0) {
        dsd_engine_receiver_gate_due();
    }
    return rc;
}

/* If the radio pipeline is the active input, create and start the stream so changes take effect as soon as the user
   confirms the setting; nothing to start otherwise. Returns 0 then, or when the stream started. */
static int
svc_rtl_start_locked(dsd_opts* opts, dsd_state* state) {
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return 0;
    }
    /* The stream stopped before this start may have sealed its I/Q capture at a rate change (issue #806 X9), with the
       notice not drained yet: taken now, the capture stays off and its file is not opened again. */
    dsd_app_take_capture_stopped(opts, state);
    if (svc_rtl_open_on_the_channel_squelch_locked(opts, state) < 0) {
        return -1;
    }
    opts->rtl_started = 1;
    opts->rtl_needs_restart = 0;
    ++g_svc_rtl_starts;
    svc_apply_scan_autogain(opts, state);
    /* A stream on another source than the one before it is another carrier (issue #575): every start comes here, so a
       command that changes the source and restarts needs no boundary of its own. Callers hold the P25 SM tick guard. A
       replay that resumes where it stopped (issue #701) goes on on the carrier it was on: it takes no boundary. */
    if (!opts->iq_replay_resume_pending) {
        dsd_engine_note_stream_source(opts, state, 1);
    }
    return 0;
}

/* Tell the scans where the stream a restart stopped opened again, if at all (issue #644): a tune the stop dropped lands
   when the new stream opened on its target, and the note goes either way. */
static void
svc_rtl_scans_stream_reopened(const dsd_opts* opts, dsd_state* state, int rc) {
    const int opened = rc == 0 && opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx != NULL;
    dsd_engine_manual_tune_stream_reopened(opts, state, opened);
    dsd_engine_channel_scan_stream_reopened(opts, state, opened);
    dsd_engine_trunk_scan_stream_reopened(opts, state, opened);
}

/* After a restart stopped a stream (@p stream_ran) that was recording to --iq-capture: the stop closed the file with
   what it recorded, and the start would open it for writing again and empty it (issue #743 B16). The capture goes off
   for the rest of the session before the start, and the log names the file. Returns 1 when it turned the capture off. */
static int
svc_restart_stop_capture(dsd_opts* opts, int stream_ran) {
    if (!stream_ran || !opts->iq_capture_requested) {
        return 0;
    }
    opts->iq_capture_requested = 0;
    LOG_WARN("I/Q capture stopped: the stream restarted, and reopening %s would write over what it recorded, which is "
             "kept. The capture stays off for the rest of this session.\n",
             opts->iq_capture_path);
    return 1;
}

int
svc_rtl_restart_locked(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    /* A seal not drained yet (a retune's rate change, issue #806 X9) has turned the capture off already: taken first,
       so the restart does not report it again. */
    dsd_app_take_capture_stopped(opts, state);
    const int stream_ran = state->rtl_ctx != NULL;
    svc_rtl_stop_locked(opts, state);
    const int capture_stopped = svc_restart_stop_capture(opts, stream_ran);
    const int rc = svc_rtl_start_locked(opts, state);
    /* A restart that worked says so after the start, which takes a notice before it opens: the toast follows the
       command's own. One that failed did not restart anything: the command's failure toast reports the stop, or the
       recovery that follows does, from the capture the change found on (svc_rtl_restart_recovery_locked()). */
    if (capture_stopped && rc == 0) {
        dsd_app_note_capture_stopped_at_restart();
    }
    /* A start that failed leaves the note to the recovery a failed change runs next, whose start may open on the tune's
       target (it puts back the centre the input ran, which a pending tune's timeout cached as its target). With no
       recovery, the note dies with the drop: the poll and the service take it, which ends what it names. */
    if (rc == 0) {
        svc_rtl_follow_started_stream(opts, state);
        svc_rtl_scans_stream_reopened(opts, state, rc);
    }
    return rc;
}

/* Start the replay the options describe at @p at (issue #701): the start's copy of the options carries the checkpoint
   (dsd_opts::iq_replay_resume), consumed by that one start. */
static int
svc_rtl_start_replay_at_locked(dsd_opts* opts, dsd_state* state, const dsd_iq_replay_checkpoint* at) {
    if (at) {
        opts->iq_replay_resume = *at;
        opts->iq_replay_resume_pending = 1;
    }
    const int rc = svc_rtl_start_locked(opts, state);
    if (rc == 0) {
        svc_rtl_follow_started_stream(opts, state);
    }
    opts->iq_replay_resume_pending = 0;
    DSD_MEMSET(&opts->iq_replay_resume, 0, sizeof opts->iq_replay_resume);
    return rc;
}

/* Reopen the running replay on the rate chain its options now plan, resuming where it stopped; a chain that does not
   start puts the profile back (@p restore) and resumes the previous one there. A SVC_REPLAY_REPLAN_* verdict. */
static int
svc_rtl_replay_reopen_locked(dsd_opts* opts, dsd_state* state, const char* reason,
                             svc_replay_profile_restore_fn restore, const void* restore_ctx, char* why,
                             size_t why_size) {
    svc_rtl_stop_ex_locked(opts, state, 1);
    dsd_iq_replay_checkpoint at;
    const int have_at = rtl_stream_replay_checkpoint(&at) == 0;
    if (have_at) {
        LOG_INFO("IQ replay: re-planning the rate chain for %s; resuming at capture byte %llu.\n",
                 reason ? reason : "the change", (unsigned long long)at.data_offset);
    }
    if (svc_rtl_start_replay_at_locked(opts, state, have_at ? &at : NULL) == 0) {
        return SVC_REPLAY_REPLAN_REOPENED;
    }
    /* The new chain did not start: the previous one resumes from the same checkpoint. */
    restore(opts, state, restore_ctx);
    svc_rtl_stop_ex_locked(opts, state, 1);
    if (svc_rtl_start_replay_at_locked(opts, state, have_at ? &at : NULL) == 0) {
        svc_why(why, why_size, "the replay did not start at the new rate (see log)");
        return SVC_REPLAY_REPLAN_REFUSED;
    }
    svc_rtl_stop_locked(opts, state);
    return SVC_REPLAY_REPLAN_FAILED;
}

int
svc_rtl_replay_replan_locked(dsd_opts* opts, dsd_state* state, const char* reason,
                             svc_replay_profile_restore_fn restore, const void* restore_ctx, uint32_t* out_dsp_rate_hz,
                             int* out_resampled, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts || !state || !restore || !dsd_opts_input_is_iq_replay(opts) || !state->rtl_ctx) {
        return SVC_REPLAY_REPLAN_KEPT;
    }
    char reason_text[192];
    const int verdict =
        rtl_stream_replay_replan_check(opts, out_dsp_rate_hz, out_resampled, reason_text, sizeof reason_text);
    if (verdict == RTL_STREAM_REPLAN_NO_REPLAY || verdict == RTL_STREAM_REPLAN_SAME) {
        return SVC_REPLAY_REPLAN_KEPT;
    }
    if (verdict == RTL_STREAM_REPLAN_REFUSED) {
        LOG_WARN("IQ replay: %s needs a rate chain this capture cannot run: %s. The replay keeps its rate.\n",
                 reason ? reason : "the change", reason_text);
        restore(opts, state, restore_ctx);
        svc_why(why, why_size, "%s", reason_text);
        return SVC_REPLAY_REPLAN_REFUSED;
    }
    return svc_rtl_replay_reopen_locked(opts, state, reason, restore, restore_ctx, why, why_size);
}

int
svc_fixed_stream_replan_locked(dsd_opts* opts, dsd_state* state, const char* reason,
                               svc_replay_profile_restore_fn restore, const void* restore_ctx,
                               uint32_t* out_dsp_rate_hz, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts || !state || !restore || !dsd_opts_input_is_fixed_stream(opts) || !state->rtl_ctx) {
        return SVC_REPLAY_REPLAN_KEPT;
    }
    const dsd_fixed_stream_words* words = dsd_opts_fixed_stream_words(opts);
    const char* what = reason ? reason : "the change";
    char reason_text[192];
    uint32_t rate_hz = 0U;
    if (dsd_input_dsp_stream_plan_check(opts->audio_in_dev, opts->rtl_dsp_bw_khz, opts->frame_tetra == 1, &rate_hz,
                                        reason_text, sizeof reason_text)
        != 0) {
        LOG_WARN("%s: %s needs a rate chain this stream cannot run: %s. The stream keeps its rate.\n", words->name,
                 what, reason_text);
        restore(opts, state, restore_ctx);
        svc_why(why, why_size, "%s", reason_text);
        return SVC_REPLAY_REPLAN_REFUSED;
    }
    if (dsd_opts_input_is_if_audio(opts) && (int)rate_hz != rtl_stream_get_request_rate_hz()) {
        LOG_WARN("%s: %s needs a %u Hz DSP rate; %s.\n", words->name, what, (unsigned)rate_hz, k_if_audio_rate_refusal);
        restore(opts, state, restore_ctx);
        svc_why(why, why_size, "%s", k_if_audio_rate_refusal);
        return SVC_REPLAY_REPLAN_REFUSED;
    }
    if (out_dsp_rate_hz) {
        *out_dsp_rate_hz = rate_hz;
    }
    if ((int)rate_hz == rtl_stream_get_request_rate_hz()) {
        /* No start follows to say what a stream under TETRA needs; a switch to TETRA says it now. */
        dsd_engine_note_iq_stream_tetra(opts);
        return SVC_REPLAY_REPLAN_KEPT;
    }
    LOG_INFO("%s: re-planning the rate chain for %s; %s.\n", words->name, what, words->restarts);
    if (svc_rtl_restart_locked(opts, state) == 0) {
        return SVC_REPLAY_REPLAN_REOPENED;
    }
    /* The new chain did not start: the previous one starts again. */
    restore(opts, state, restore_ctx);
    if (svc_rtl_restart_locked(opts, state) == 0) {
        svc_why(why, why_size, "the %s did not start at the new rate (see log)", words->name);
        return SVC_REPLAY_REPLAN_REFUSED;
    }
    return SVC_REPLAY_REPLAN_FAILED;
}

/* Turn the I/Q capture off for the rest of the session before a rollback restart (svc_rtl_restart_recovery_locked()),
   and log it naming the file, when a stream start would write over what the stream the failed change stopped
   recorded: the restart of a radio input that ran, or, with a PCM input put back (@p stream_stopped: a radio stream ran
   behind it, which a switch to PCM leaves running), the next radio start of the session. The start the change made
   may have written over it already: it opens the capture once its device runs, before its workers and the device's
   streaming, which can still fail (rtl_stream_start_opened_capture()). Returns 1 when it turned the capture off. */
static int
svc_recovery_stop_capture(dsd_opts* opts, int stream_stopped) {
    const int restarts_radio = opts->audio_in_type == AUDIO_IN_RTL;
    if (!opts->iq_capture_requested || (!restarts_radio && !stream_stopped)) {
        return 0;
    }
    opts->iq_capture_requested = 0;
    if (rtl_stream_start_opened_capture()) {
        LOG_WARN("I/Q capture stopped: the start the change made had already reopened %s, writing over what %s "
                 "recorded. %s\n",
                 opts->iq_capture_path,
                 restarts_radio ? "the input that ran" : "the radio stream running behind the input that ran",
                 restarts_radio ? "That input restarts without the capture, which stays off for the rest of this "
                                  "session."
                                : "The capture stays off for the rest of this session.");
    } else if (restarts_radio) {
        LOG_WARN("I/Q capture stopped: restarting the input that ran would reopen %s and write over what it "
                 "recorded, which is kept. The capture stays off for the rest of this session.\n",
                 opts->iq_capture_path);
    } else {
        LOG_WARN("I/Q capture stopped: the change stopped the radio stream running behind the input that ran, closing "
                 "%s with what it recorded, which is kept; the next radio start would write over it. The capture "
                 "stays off for the rest of this session.\n",
                 opts->iq_capture_path);
    }
    return 1;
}

/* Start the input the options describe on the receive profile the stream the failed change stopped ran (issue #578).
   Outside a scan row's suspended scope that is the options in force. A config apply runs with the scope suspended, so
   the options hold the configured settings, while the stream ran the row's constraint over them
   (dsd_scan_mode_suspended_effective()): a typed digital row's profile, or an analog row's own width, at a rate that
   need not run the configured analog width (a DSP bandwidth lowered while a digital row ran). The start opens on that
   constraint, and the configured settings go back once it has, for the resume to put the row back over. */
static int
svc_rtl_start_on_the_profile_that_ran_locked(dsd_opts* opts, dsd_state* state) {
    const dsd_scan_settings* ran = dsd_scan_mode_suspended_effective(state);
    if (!ran) {
        return svc_rtl_start_locked(opts, state);
    }
    dsd_scan_settings configured;
    dsd_scan_settings_capture(opts, state, &configured);
    /* The squelch apart: the captures hold the configured one, which the restore of the profile that ran writes over
       the standing the change left (a config's squelch keys that ended the analog default, issue #899). */
    dsd_squelch_standing configured_squelch;
    dsd_squelch_standing_capture(opts, &configured_squelch);
    dsd_scan_settings_restore(ran, opts, state);
    dsd_squelch_standing_restore(opts, &configured_squelch);
    const int rc = svc_rtl_start_locked(opts, state);
    dsd_scan_settings_restore(&configured, opts, state);
    dsd_squelch_standing_restore(opts, &configured_squelch);
    return rc;
}

int
svc_rtl_restart_recovery_locked(dsd_opts* opts, dsd_state* state, int stream_stopped, int capture_before,
                                const dsd_input_failure_record* failure_before, int* out_capture_stopped) {
    if (out_capture_stopped) {
        *out_capture_stopped = 0;
    }
    if (!opts || !state) {
        return -1;
    }
    /* The restart that failed may have turned the capture off itself, before its start (svc_rtl_restart_locked()):
       the capture the change found on and is off now stopped during the change. */
    const int stopped_here = svc_recovery_stop_capture(opts, stream_stopped);
    const int capture_stopped = stopped_here || (capture_before && !opts->iq_capture_requested);
    if (out_capture_stopped) {
        *out_capture_stopped = capture_stopped;
    }
    /* The input that ran runs again, so a failure the failed change latched is not the session's: the latch goes back
       to the one from before the change once the stream the change left is gone and before the restart starts
       anything, so a failure the restarted stream latches stands, even one its threads latch before its start returns
       (an Airspy whose device stops at once). The put-back replaces only the change's own write (issue #1027): the
       latch as the change left it is read before the stop here, and the put-back is refused when anything wrote the
       latch since, or when the latch holds a failure that is not an open's (a receiver that ended during the change,
       a replay that could not be read), which stays for the session. A restart that fails and leaves no failure of its
       own latched gets the change's back, with no input running: one that wrote nothing to the latch since the
       put-back, or whose writes left it clear (an Airspy that opened, then failed), checked in the same locked step as
       the write. The latch's write count tells what the restart wrote, not its value, which reads as the one put back
       when the restart latches that failure again (an Airspy that again does not open). */
    dsd_input_failure_record failed;
    dsd_input_failure_get_record(&failed);
    svc_rtl_stop_locked(opts, state);
    unsigned int put_back_generation = 0U;
    const int put_back =
        failure_before
        && dsd_input_failure_restore_if_unchanged(failed.generation, failure_before, 0, &put_back_generation);
    const int rc = svc_rtl_start_on_the_profile_that_ran_locked(opts, state);
    if (rc == 0) {
        svc_rtl_follow_started_stream(opts, state);
    }
    /* The input that ran is back, on the centre it ran: a tune a stop dropped lands if that is its target (issue #644).
       A stream still running stopped above, and noted its own. */
    svc_rtl_scans_stream_reopened(opts, state, rc);
    if (rc != 0 && put_back) {
        (void)dsd_input_failure_restore_if_unchanged(put_back_generation, &failed, 1, NULL);
    }
    if (capture_stopped && !out_capture_stopped) {
        /* A caller with no toast of its own for it (a scan-row gain edit, a trunk-scan gain settle): the drain says it,
           on the end of the toast it leaves showing (dsd_app_take_capture_stopped()). Posted after the start above,
           which takes a notice before it opens. */
        dsd_app_note_capture_stopped_at_restart();
    }
    return rc;
}

static void
svc_airspy_restore_tuning(dsd_opts* opts, const svc_airspy_tuning* tuning) {
    opts->rtlsdr_center_freq = tuning->frequency;
    dsd_opts_set_rtl_dsp_bw(opts, tuning->bandwidth, tuning->bandwidth_source);
    if (tuning->has_squelch_standing) {
        dsd_squelch_standing_restore(opts, &tuning->squelch_standing);
    } else {
        opts->rtl_squelch_level = tuning->squelch;
        opts->rtl_squelch_mode = tuning->squelch_mode;
        opts->rtl_squelch_margin_db = tuning->squelch_margin_db;
    }
    opts->rtl_volume_multiplier = tuning->volume;
}

/* The Airspy @p config names, as the input the next start opens. */
static void
svc_airspy_select(dsd_opts* opts, const dsd_airspy_config* config) {
    opts->airspy = *config;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "airspy%s%s", config->serial[0] ? ":serial=" : "",
                 config->serial);
}

/* Reopen the Airspy with @p config, and on a failed start put back @p previous and @p previous_tuning and start that
   again, without the I/Q capture that would write over the recording, and with the input failure the session had
   latched before the reopen (svc_rtl_restart_recovery_locked(), which sets @p out_capture_stopped when it turned the
   capture off; may be NULL). The watchdog reads the input under the P25 SM tick guard, so the whole of it runs inside
   one hold (issue #578): the caller's (@p guard_held), or one taken here. */
static int
svc_airspy_reopen_impl(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config,
                       const dsd_airspy_config* previous, const svc_airspy_tuning* previous_tuning, int guard_held,
                       int* out_capture_stopped) {
    if (!guard_held) {
        p25_sm_tick_guard_enter();
    }
    dsd_input_failure_record failure_before;
    dsd_input_failure_get_record(&failure_before);
    const int stream_stopped = state->rtl_ctx != NULL;
    const int capture_before = opts->iq_capture_requested;
    svc_airspy_select(opts, config);
    const int rc = svc_rtl_restart_locked(opts, state);
    if (rc != 0) {
        svc_airspy_select(opts, previous);
        svc_airspy_restore_tuning(opts, previous_tuning);
        (void)svc_rtl_restart_recovery_locked(opts, state, stream_stopped, capture_before, &failure_before,
                                              out_capture_stopped);
    }
    if (!guard_held) {
        p25_sm_tick_guard_leave();
    }
    return rc;
}

int
svc_airspy_reopen_locked(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config) {
    if (!opts || !state || !dsd_airspy_config_valid(config)) {
        return -1;
    }
    svc_airspy_select(opts, config);
    const int rc = svc_rtl_restart_locked(opts, state);
    (void)rtl_stream_airspy_info(&opts->airspy_info);
    return rc;
}

/* Squelch is a linear power level; differences below this are the same threshold. The mode and the dynamic margin are
   part of the setting too. */
static int
svc_airspy_squelch_changed(const svc_airspy_tuning* previous, const dsd_opts* current) {
    return fabs(previous->squelch - current->rtl_squelch_level) > 1e-12
           || previous->squelch_mode != current->rtl_squelch_mode
           || (dsd_squelch_mode_is_dynamic(current->rtl_squelch_mode)
               && previous->squelch_margin_db != current->rtl_squelch_margin_db);
}

/* In-place path: native controls first, then the shared tuning the stream did not reopen for. */
static int
svc_airspy_apply_live(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config,
                      const svc_airspy_tuning* previous_tuning, int guard_held) {
    int rc = rtl_stream_airspy_controls(config);
    if (rc != 0) {
        svc_airspy_restore_tuning(opts, previous_tuning);
        return rc;
    }
    opts->airspy = *config;
    if (previous_tuning->frequency != opts->rtlsdr_center_freq) {
        uint32_t frequency = opts->rtlsdr_center_freq;
        opts->rtlsdr_center_freq = previous_tuning->frequency;
        rc = guard_held ? svc_rtl_set_freq_locked(opts, state, frequency) : svc_rtl_set_freq(opts, state, frequency);
        if (rc == RTL_STREAM_TUNE_TIMEOUT) {
            /* Accepted-but-pending requests remain owned by the controller. DEFERRED
             * means the request was never queued (replay, PPM training, or a
             * competing tagged retune), so it is reported as a failure. */
            opts->rtlsdr_center_freq = frequency;
            rc = 0;
        }
        if (rc != 0) {
            svc_airspy_restore_tuning(opts, previous_tuning);
            return rc;
        }
    }
    /* What the channel runs, the analog default where it belongs (issue #899), not the bare value an apply wrote; under
       a suspended scan scope the row's (svc_rtl_push_channel_squelch()), on the channel a native retune puts on air
       once it lands, or the one on air. */
    (void)dsd_squelch_analog_default_sync(opts, state);
    if (svc_airspy_squelch_changed(previous_tuning, opts)) {
        svc_rtl_push_channel_squelch(opts, state);
    }
    return 0;
}

/* svc_airspy_apply_config(), holding the guard when @p guard_held is 0, and setting @p out_capture_stopped (may be
   NULL; 0 on entry) when the restart of the settings a failed reopen replaced turned the I/Q capture off. */
static int
svc_airspy_apply_config_impl(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config,
                             const svc_airspy_tuning* previous_tuning, int guard_held, int* out_capture_stopped) {
    if (out_capture_stopped) {
        *out_capture_stopped = 0;
    }
    if (!opts || !state || !previous_tuning || !dsd_airspy_config_valid(config)) {
        return -1;
    }
    if (!dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)) {
        return DSD_ERR_NOT_SUPPORTED;
    }
    dsd_airspy_config previous = opts->airspy;
    int reopen = svc_airspy_settings_reopen(&previous, config, previous_tuning->bandwidth, opts->rtl_dsp_bw_khz);
    int rc = (reopen || !state->rtl_ctx) ? svc_airspy_reopen_impl(opts, state, config, &previous, previous_tuning,
                                                                  guard_held, out_capture_stopped)
                                         : svc_airspy_apply_live(opts, state, config, previous_tuning, guard_held);
    (void)rtl_stream_airspy_info(&opts->airspy_info);
    return rc;
}

int
svc_airspy_apply_config(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config,
                        const svc_airspy_tuning* previous_tuning) {
    return svc_airspy_apply_config_impl(opts, state, config, previous_tuning, 0, NULL);
}

int
svc_airspy_apply_config_locked(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config,
                               const svc_airspy_tuning* previous_tuning) {
    return svc_airspy_apply_config_impl(opts, state, config, previous_tuning, 1, NULL);
}

int
svc_airspy_apply(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config, int* out_capture_stopped) {
    if (out_capture_stopped) {
        *out_capture_stopped = 0;
    }
    if (!opts) {
        return -1;
    }
    svc_airspy_tuning tuning;
    DSD_MEMSET(&tuning, 0, sizeof tuning);
    tuning.frequency = opts->rtlsdr_center_freq;
    tuning.bandwidth = opts->rtl_dsp_bw_khz;
    tuning.bandwidth_source = opts->rtl_dsp_bw_source;
    tuning.volume = opts->rtl_volume_multiplier;
    tuning.squelch = opts->rtl_squelch_level;
    tuning.squelch_mode = opts->rtl_squelch_mode;
    tuning.squelch_margin_db = opts->rtl_squelch_margin_db;
    tuning.has_squelch_standing = 1;
    dsd_squelch_standing_capture(opts, &tuning.squelch_standing);
    return svc_airspy_apply_config_impl(opts, state, config, &tuning, 0, out_capture_stopped);
}

/* The spec that names the RTL-SDR, in the field the next open reads, as the change found it or makes it. The spec alone
   names the dongle: the open selects it from there (dsd_rtl_spec_select_device()) and hands the selection back. */
typedef struct {
    dsd_app_radio_row_field field;
    char spec[sizeof(((dsd_opts*)0)->audio_in_dev)];
} svc_rtl_device_choice;

/* The spec is the one record of the dongle an input opens, so a device change writes its selector where the next open
   reads the spec (dsd_app_rtl_device_spec_field(), the rule the Device prompt's prefill reads it by), creating
   `rtl:<dev>` when no RTL-SDR spec is remembered. DSD_ERR_NOT_SUPPORTED when that open is no local RTL-SDR (another
   radio, or another input staged in place of a running one). */
static int
svc_rtl_device_spec_field(const dsd_opts* opts, dsd_app_radio_row_field* out) {
    return dsd_app_rtl_device_spec_field(opts, out) == 0 ? 0 : DSD_ERR_NOT_SUPPORTED;
}

static const char*
svc_rtl_device_field_text(const dsd_opts* opts, dsd_app_radio_row_field field) {
    return field == DSD_APP_RADIO_ROW_AUDIO_IN_DEV ? opts->audio_in_dev : opts->radio_in_dev;
}

static void
svc_rtl_device_select(dsd_opts* opts, const svc_rtl_device_choice* choice) {
    if (choice->field == DSD_APP_RADIO_ROW_AUDIO_IN_DEV) {
        DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", choice->spec);
    } else {
        DSD_SNPRINTF(opts->radio_in_dev, sizeof opts->radio_in_dev, "%s", choice->spec);
    }
}

/* Restart the stream on @p next, and on a failed start put @p previous back and start it again, inside one hold of the
   P25 SM tick guard, which the watchdog reads the input under (svc_airspy_reopen_impl()). With no stream running
   before (an RTL-SDR input whose last start failed), the failed start puts back only the options: there is no receiver
   to bring back, and starting the previous selector would open a dongle nobody asked for. */
static int
svc_rtl_device_reopen(dsd_opts* opts, dsd_state* state, const svc_rtl_device_choice* next,
                      const svc_rtl_device_choice* previous, int* out_capture_stopped) {
    p25_sm_tick_guard_enter();
    dsd_input_failure_record failure_before;
    dsd_input_failure_get_record(&failure_before);
    const int stream_stopped = state->rtl_ctx != NULL;
    const int capture_before = opts->iq_capture_requested;
    svc_rtl_device_select(opts, next);
    const int rc = svc_rtl_restart_locked(opts, state);
    if (rc != 0) {
        svc_rtl_device_select(opts, previous);
        if (stream_stopped) {
            (void)svc_rtl_restart_recovery_locked(opts, state, stream_stopped, capture_before, &failure_before,
                                                  out_capture_stopped);
        } else if (out_capture_stopped) {
            *out_capture_stopped = capture_before && !opts->iq_capture_requested;
        }
    }
    p25_sm_tick_guard_leave();
    return rc;
}

/* An input with no local RTL-SDR to select. A fixed source (an I/Q replay) has no device to change: the restart would
   only rewind it (issue #743 B2). An rtl_tcp server opens the dongle the server chose: a restart would only reconnect
   it. */
static int
svc_rtl_device_not_selectable(const dsd_opts* opts) {
    return svc_radio_source_is_soapy(opts) || dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)
           || dsd_opts_input_has_fixed_tuning(opts)
           || (opts->audio_in_type == AUDIO_IN_RTL && dsd_opts_audio_in_dev_is_rtltcp_spec(opts->audio_in_dev));
}

/* The spec in force (@p previous) and the one the change makes (@p next), built before anything changes:
   DSD_ERR_NOT_SUPPORTED when the next open is no local RTL-SDR (svc_rtl_device_spec_field()), -1 for a serial the rule
   refuses or a spec the new device field does not fit. */
static int
svc_rtl_device_stage(const dsd_opts* opts, int index, const char* serial, svc_rtl_device_choice* previous,
                     svc_rtl_device_choice* next) {
    const int by_serial = serial && serial[0] != '\0';
    if (by_serial && !dsd_rtl_serial_is_valid(serial)) {
        return -1;
    }
    dsd_app_radio_row_field field = DSD_APP_RADIO_ROW_DEFAULT;
    const int where = svc_rtl_device_spec_field(opts, &field);
    if (where != 0) {
        return where;
    }
    const char* spec = svc_rtl_device_field_text(opts, field);
    previous->field = field;
    DSD_SNPRINTF(previous->spec, sizeof previous->spec, "%s", spec);
    next->field = field;
    /* The spec names the new dongle (B2: a change used to leave the old one in it, which a save wrote), or is created
       for it when no RTL-SDR spec was there. */
    DSD_SNPRINTF(next->spec, sizeof next->spec, "%s", dsd_opts_audio_in_dev_is_rtl_spec(spec) ? spec : "rtl");
    return dsd_rtl_spec_set_device(next->spec, sizeof next->spec, by_serial ? 0 : (index < 0 ? 0 : index),
                                   by_serial ? serial : NULL)
                   == 0
               ? 0
               : -1;
}

int
svc_rtl_set_device(dsd_opts* opts, dsd_state* state, int index, const char* serial, int* out_capture_stopped) {
    if (out_capture_stopped) {
        *out_capture_stopped = 0;
    }
    if (!opts || !state) {
        return -1;
    }
    if (svc_rtl_device_not_selectable(opts)) {
        return DSD_ERR_NOT_SUPPORTED;
    }
    svc_rtl_device_choice previous;
    svc_rtl_device_choice next;
    const int staged = svc_rtl_device_stage(opts, index, serial, &previous, &next);
    if (staged != 0) {
        return staged;
    }
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        svc_rtl_device_select(opts, &next);
        opts->rtl_needs_restart = 1;
        return 0;
    }
    return svc_rtl_device_reopen(opts, state, &next, &previous, out_capture_stopped);
}

int
svc_rtl_set_gain(dsd_opts* opts, dsd_state* state, int value) {
    /* A fixed source (an I/Q replay) has no tuner gain: its gain is the one its capture recorded, and the restart a
       change makes would only rewind it (issue #743 B2). Refused before anything changes. */
    if (opts && (dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev) || dsd_opts_input_has_fixed_tuning(opts))) {
        return DSD_ERR_NOT_SUPPORTED;
    }
    if (!opts || !state) {
        return -1;
    }
    dsd_app_rtl_gain_view view;
    (void)dsd_app_rtl_gain_view_get(opts, state, &view);
    if (opts->audio_in_type == AUDIO_IN_RTL && state->rtl_ctx && !view.row_override) {
        const int unavailable = rtl_stream_control_unavailable();
        if (unavailable != 0) {
            return unavailable;
        }
    }
    if (value < 0) {
        value = 0;
    }
    if (value > 49) {
        value = 49;
    }
    /* Under --trunk-scan the edit is the configured gain every target without its own rtl_gain runs and the scan puts
       back at each switch; while the parked target's own rtl_gain is on air nothing on the device changes. The P25
       watchdog's control-channel returns read that gain through the retune profile under the P25 SM tick guard, so it
       changes under the guard; the restart below takes the guard itself. */
    p25_sm_tick_guard_enter();
    const int scan = dsd_engine_trunk_scan_set_configured_gain(opts, state, value);
    if (scan < 0) {
        opts->rtl_gain_value = value;
    }
    p25_sm_tick_guard_leave();
    if (scan == 0) {
        return 0;
    }
    /* Manual gain change requires reopen to apply */
    opts->rtl_needs_restart = 1;
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        return svc_rtl_restart(opts, state);
    }
    return 0;
}

/* The fix a DSP bandwidth refused for a width of @p kind names, into @p fix, given @p max_hz, the widest width that
   bandwidth filters. Narrowing helps only where the bandwidth filters some width of the kind; below that, the unset NFM
   default (which runs DSP-limited at any rate) is the width left to fall back on, and for any other kind only a
   bandwidth this one is not. A scan row's own width (@p row) stays until the row leaves, so the bandwidth is its only
   fix. Returns 1 when the fix is the width's own, which the log names after the validator's. */
static int
svc_rtl_bw_width_fix(int kind, int max_hz, int row, char* fix, size_t fix_size) {
    const char* label = dsd_analog_demod_label(kind);
    if (row) {
        DSD_SNPRINTF(fix, fix_size, "%s", "keep a wider DSP bandwidth");
        return 0;
    }
    if (max_hz >= dsd_analog_width_min_hz(kind)) {
        DSD_SNPRINTF(fix, fix_size, "narrow the %s width first", label);
        return 1;
    }
    if (kind == DSD_ANALOG_DEMOD_FM) {
        DSD_SNPRINTF(fix, fix_size, "%s", "leave the NFM width unset first");
        return 1;
    }
    DSD_SNPRINTF(fix, fix_size, "no %s width fits it; keep a wider DSP bandwidth", label);
    return 0;
}

/* Whether a stream reopened at an RTL DSP bandwidth of @p khz can filter analog width @p configured_hz of @p kind (0 =
   the kind's default: the AM default is held as its 6 kHz, since AM always runs its channel filter, and the unset NFM
   default is never refused). A refusal gives the toast text and logs the validator's full message. @p row says the
   width is a scan row's own (--nfm-bandwidth-hz or --am-bandwidth-hz), which the width controls do not edit: the toast
   names the row, and the only fix is the bandwidth. */
static int
svc_rtl_bandwidth_fits_width(int kind, int configured_hz, int row, int khz, int rate_hz, char* why, size_t why_size) {
    const int width_hz = svc_analog_held_width_hz(kind, configured_hz);
    if (width_hz > 0 && !svc_analog_width_env_allows(kind, configured_hz, why, why_size)) {
        return 0; /* the reopen's start would refuse the width at any rate */
    }
    if (width_hz <= 0 || rate_hz <= 0 || dsd_analog_width_realizable(width_hz, rate_hz)) {
        return 1;
    }
    char width[DSD_ANALOG_WIDTH_TEXT_MAX];
    char max[DSD_ANALOG_WIDTH_TEXT_MAX];
    const int max_hz = dsd_analog_width_max_for_rate(rate_hz);
    (void)dsd_analog_width_format(width_hz, width, sizeof width);
    if (max_hz <= 0 || dsd_analog_width_format(max_hz, max, sizeof max) != 0) {
        DSD_SNPRINTF(max, sizeof max, "%s", "none");
    }
    const char* label = dsd_analog_demod_label(kind);
    char fix[64];
    const int width_fix = svc_rtl_bw_width_fix(kind, max_hz, row, fix, sizeof fix);
    svc_why(why, why_size, "DSP BW %d kHz cannot filter %s%s %s (max %s); %s", khz, row ? "the scan row's " : "", label,
            width, max, fix);
    char err[DSD_ANALOG_ERROR_TEXT_MAX];
    if (dsd_analog_width_check(kind, width_hz, rate_hz, err, sizeof err) != 0) {
        /* The validator's fix names the DSP bandwidths that fit; the width's own fix, where one exists, follows. */
        LOG_WARN("RTL DSP bandwidth %d kHz refused%s: %s%s%s.\n", khz, row ? " for the scan row's width" : "", err,
                 width_fix ? ", or " : "", width_fix ? fix : "");
    }
    return 0;
}

/* The DSP rate an explicit analog width, or the AM default, runs at: a bandwidth that cannot filter it is refused rather
   than leaving the next start to fail, or the width to be clamped. The configured preset decides: a typed digital scan
   row on an analog session still returns to the analog monitor, at this rate. RTL_SET_BW is unscoped, so the stream it
   reopens starts on the settings in force: while a scan row runs the analog family with its own width (issue #526),
   that width is held to the rate as well, since a start that refuses it would leave the session with no radio input. */
static int
svc_rtl_bandwidth_fits_analog_width(const dsd_opts* opts, const dsd_state* state, int khz, char* why, size_t why_size) {
    int kind = DSD_ANALOG_DEMOD_FM;
    int configured_hz = 0;
    (void)svc_configured_analog_width(opts, state, &kind, &configured_hz);
    /* The rate the bandwidth gives: an RTL-SDR or rtl_tcp input's DSP bandwidth, or the rate a running I/Q replay
       re-plans to for it (issue #701). */
    int rate_hz = svc_rtl_bw_dsp_rate_hz(opts, khz);
    if (rate_hz <= 0) {
        rate_hz = svc_replay_planned_rate_hz(opts, state, khz, DSD_RTL_DSP_BW_SOURCE_EXPLICIT, opts->frame_tetra == 1,
                                             dsd_opts_is_analog_family(opts));
    }
    if (!svc_rtl_bandwidth_fits_width(kind, configured_hz, 0, khz, rate_hz, why, why_size)) {
        return 0;
    }
    for (int row_kind = DSD_ANALOG_DEMOD_FM; row_kind <= DSD_ANALOG_DEMOD_AM; row_kind++) {
        if (svc_scan_width_beside_preset(opts, state, kind, row_kind)
            && !svc_rtl_bandwidth_fits_width(row_kind, dsd_scan_mode_configured_analog_width(opts, state, row_kind), 0,
                                             khz, rate_hz, why, why_size)) {
            return 0;
        }
    }
    const int in_force_hz = dsd_opts_analog_width_hz(opts);
    if (!dsd_opts_is_analog_family(opts) || svc_analog_held_width_hz(opts->analog_demod, in_force_hz) <= 0
        || (in_force_hz == configured_hz && opts->analog_demod == kind)) {
        return 1;
    }
    /* A row without a width of its own runs the configured one (on a digital session, where the configured preset holds
       none): the width's own fix applies to it. */
    return svc_rtl_bandwidth_fits_width(opts->analog_demod, in_force_hz, svc_row_sets_width(state, opts->analog_demod),
                                        khz, rate_hz, why, why_size);
}

/* The requested DSP bandwidth a refused replay re-plan puts back. */
typedef struct {
    int khz;
    int source;
} svc_rtl_bw_request;

static void
svc_rtl_bw_request_restore(dsd_opts* opts, dsd_state* state, const void* ctx) {
    (void)state;
    const svc_rtl_bw_request* req = (const svc_rtl_bw_request*)ctx;
    dsd_opts_set_rtl_dsp_bw(opts, req->khz, req->source);
}

/* RTL_SET_BW on a running replay or fixed live stream, whose rate follows the bandwidth (issue #701): a replay reopens at
   the chain the request plans, where it stopped; a raw I/Q stream restarts and reconnects (issue #743), once its spec is
   known to plan the request. A refused re-plan puts @p before back and says why. 0, or -1 when refused or failed. */
static int
svc_rtl_bandwidth_replan_locked(dsd_opts* opts, dsd_state* state, int khz, const svc_rtl_bw_request* before, char* why,
                                size_t why_size) {
    char reason[64];
    DSD_SNPRINTF(reason, sizeof reason, "a %d kHz DSP bandwidth", khz);
    const int stream = dsd_opts_input_is_fixed_stream(opts);
    const int replan = stream ? svc_fixed_stream_replan_locked(opts, state, reason, svc_rtl_bw_request_restore, before,
                                                               NULL, why, why_size)
                              : svc_rtl_replay_replan_locked(opts, state, reason, svc_rtl_bw_request_restore, before,
                                                             NULL, NULL, why, why_size);
    opts->rtl_needs_restart = 0;
    if (replan != SVC_REPLAY_REPLAN_REFUSED) {
        return replan == SVC_REPLAY_REPLAN_FAILED ? -1 : 0;
    }
    if (why && why_size > 0U && why[0] == '\0') {
        if (stream) {
            svc_why(why, why_size, "the %s cannot run at that bandwidth", dsd_opts_fixed_stream_words(opts)->name);
        } else {
            svc_why(why, why_size, "the replay cannot run at that bandwidth");
        }
    }
    return -1;
}

/* RTL_SET_BW over the IF audio input selected but stopped (issue #1027): the analog monitor in use, held to the IF band
   at the rate @p bw_khz plans, before the bandwidth is stored; the reopen that follows would refuse it. 1 when refused,
   @p why saying why. */
static int
svc_stopped_if_audio_bandwidth_refused(const dsd_opts* opts, const dsd_state* state, int bw_khz, char* why,
                                       size_t why_size) {
    if (!dsd_opts_input_is_if_audio(opts) || svc_rtl_stream_running(opts, state) || !dsd_opts_is_analog_family(opts)) {
        return 0;
    }
    const int kind = opts->analog_demod == DSD_ANALOG_DEMOD_AM ? DSD_ANALOG_DEMOD_AM : DSD_ANALOG_DEMOD_FM;
    return svc_if_audio_planned_band_refusal(opts, opts->audio_in_dev, kind,
                                             dsd_scan_mode_configured_analog_width(opts, state, kind), bw_khz,
                                             opts->frame_tetra == 1, why, why_size);
}

int
svc_rtl_set_bandwidth_locked(dsd_opts* opts, dsd_state* state, int khz, char* why, size_t why_size) {
    svc_why(why, why_size, "%s", "");
    if (!opts || !state) {
        return -1;
    }
    khz = dsd_analog_rtl_dsp_bw_or_default(khz);
    if (svc_if_audio_replan_refused(opts, state, khz, opts->frame_tetra == 1, why, why_size)
        || svc_stopped_if_audio_bandwidth_refused(opts, state, khz, why, why_size)) {
        return -1;
    }
    if (!svc_rtl_bandwidth_fits_analog_width(opts, state, khz, why, why_size)) {
        return -1;
    }
    const svc_rtl_bw_request before = {opts->rtl_dsp_bw_khz, opts->rtl_dsp_bw_source};
    dsd_opts_set_rtl_dsp_bw(opts, khz, DSD_RTL_DSP_BW_SOURCE_EXPLICIT);
    /* Tuner bandwidth change requires reopen */
    opts->rtl_needs_restart = 1;
    if (opts->audio_in_type == AUDIO_IN_RTL && dsd_opts_input_rate_is_fixed(opts) && state->rtl_ctx) {
        return svc_rtl_bandwidth_replan_locked(opts, state, khz, &before, why, why_size);
    }
    if (opts->audio_in_type == AUDIO_IN_RTL) {
        return svc_rtl_restart_locked(opts, state);
    }
    return 0;
}

int
svc_rtl_set_bandwidth(dsd_opts* opts, dsd_state* state, int khz, char* why, size_t why_size) {
    /* The watchdog reads the input under this guard: the new bandwidth and the reopen it takes run inside one hold. */
    p25_sm_tick_guard_enter();
    const int rc = svc_rtl_set_bandwidth_locked(opts, state, khz, why, why_size);
    p25_sm_tick_guard_leave();
    return rc;
}

int
svc_rtl_set_volume_mult(dsd_opts* opts, int mult) {
    if (!opts) {
        return -1;
    }
    opts->rtl_volume_multiplier = dsd_opts_rtl_volume_multiplier_or_default(mult);
    return 0;
}

int
svc_rtl_set_bias_tee(dsd_opts* opts, const dsd_state* state, int on) {
    if (!opts) {
        return -1;
    }
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return DSD_ERR_NOT_SUPPORTED;
    }
    const int requested = on ? 1 : 0;
    if (state && state->rtl_ctx) {
        /* Apply live when RTL stream is active */
        const int rc = rtl_stream_set_bias_tee(requested);
        if (rc != 0) {
            return rc;
        }
    }
    opts->rtl_bias_tee = requested;
    return 0;
}

const char*
svc_radio_control_unavailable_text(int device_rc) {
    int code = device_rc;
    if (code != RTL_DEVICE_EBUSY && code != RTL_DEVICE_ENOTCONN) {
        code = rtl_stream_control_unavailable();
    }
    if (code == RTL_DEVICE_EBUSY) {
        return "the RTL-SDR is being reset; try again in a moment";
    }
    if (code == RTL_DEVICE_ENOTCONN) {
        return "the rtl_tcp server is not connected";
    }
    return NULL;
}

int
svc_rtltcp_set_autotune(dsd_opts* opts, const dsd_state* state, int on) {
    if (!opts) {
        return -1;
    }
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return DSD_ERR_NOT_SUPPORTED;
    }
    const int requested = on ? 1 : 0;
    if (state && state->rtl_ctx) {
        /* Apply live when RTL stream is active. */
        const int rc = rtl_stream_set_rtltcp_autotune(requested);
        if (rc != 0) {
            return rc;
        }
    }
    opts->rtltcp_autotune = requested;
    /* A session override, so a stream restart and a saved config keep it */
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_TCP_AUTOTUNE", on ? "1" : "0") != 0) {
        LOG_WARN("Could not set DSD_NEO_TCP_AUTOTUNE for this session; a restart may not keep it\n");
    }
    return 0;
}

int
svc_rtl_set_auto_ppm(dsd_opts* opts, const dsd_state* state, int on) {
    if (!opts) {
        return -1;
    }
    if (dsd_opts_input_has_fixed_tuning(opts)) {
        return DSD_ERR_NOT_SUPPORTED;
    }
    opts->rtl_auto_ppm = on ? 1 : 0;
    /* A session override, so a stream restart and a saved config keep it */
    if (dsd_env_set(DSD_ENV_LAYER_SESSION, "DSD_NEO_AUTO_PPM", on ? "1" : "0") != 0) {
        LOG_WARN("Could not set DSD_NEO_AUTO_PPM for this session; a restart may not keep it\n");
    }
    if (state && state->rtl_ctx) {
        rtl_stream_set_auto_ppm(on ? 1 : 0);
    }
    return 0;
}
#endif

/* The frequency entry's tune, on every build: a radio-off build tunes a rigctl peer with it (issue #671). */
/* An RTL-family tune is a new channel (issue #899, @p mark 1): its landing on the analog family starts closed until the
   decoder writes its gate. Once the tune returned (@p mark 0), a profile it never took is marked no more. Nothing with
   a rigctl peer tuning in its place or no radio stream. */
static void
svc_rtl_mark_tune_new_channel(const dsd_opts* opts, const dsd_state* state, uint32_t hz, int mark) {
#ifdef USE_RADIO
    if (opts->use_rigctl != 1 && opts->audio_in_type == AUDIO_IN_RTL && state && state->rtl_ctx) {
        rtl_stream_prepare_retune_new_channel_for_target(hz, mark);
    }
#else
    (void)opts;
    (void)state;
    (void)hz;
    (void)mark;
#endif
}

/* A tune the user asked for, through the centralized io/control tuning API for both RTL and rigctl. One that reached
   the tuner replaces any manual tune still pending, and an RTL tune that timed out is followed to its completion, a
   late failure putting the cached frequency back (issue #671). */
int
svc_io_control_tune(dsd_opts* opts, dsd_state* state, uint32_t hz, uint64_t* out_pending_id) {
    if (!opts) {
        return -1;
    }
    const uint32_t sent_before_hz = dsd_engine_rigctl_peer_before_tune(opts);
    /* The frequency last sent, confirmed or not: a reply lost after it leaves where the receiver is uncertain. */
    const uint32_t sent_last_hz = opts->rigctl_sent_freq_hz;
    /* Marked by the leg immediately before it sends the frequency: the peer may move and send new audio before it
       answers, and is on the old frequency while it answers a passband request before that. */
    dsd_input_cut mark;
    DSD_MEMSET(&mark, 0, sizeof mark);
    svc_rtl_mark_tune_new_channel(opts, state, hz, 1);
    const int rc = io_control_set_freq_tagged(opts, state, hz, out_pending_id, &mark);
    svc_rtl_mark_tune_new_channel(opts, state, hz, 0);
    /* With rigctl in use io_control tunes the peer alone (no RTL leg), and 0 is its RPRT 0. */
    if (rc == 0 && opts->use_rigctl == 1) {
        dsd_engine_note_rigctl_retune(opts, state, sent_before_hz, (long int)hz, &mark);
    } else if (opts->use_rigctl == 1 && sent_last_hz != 0U && opts->rigctl_sent_freq_hz == 0U) {
        /* A request whose reply could not be read may have moved the peer, where it was known: DMR no longer takes the
           receiver to be where it last put it (a control channel it parked on), so its hunt sends that channel again
           rather than listening on. A complete refusal left the peer, and DMR's attribution, where they were. */
        dmr_sm_note_receiver_unknown(dmr_sm_get_ctx());
    }
    return rc;
}

int
svc_rtl_tune_only(dsd_opts* opts, dsd_state* state, uint32_t hz) {
    if (!opts) {
        return -1;
    }
    const uint32_t prior_hz = opts->rtlsdr_center_freq;
    uint64_t pending_id = 0U;
    const int rc = svc_io_control_tune(opts, state, hz, &pending_id);
    /* A tune taken decides where the receiver goes, so it replaces a tune still pending; a refused one decides nothing,
       and that tune stands (issue #644). */
    if (state && (rc == RTL_STREAM_TUNE_OK || rc == RTL_STREAM_TUNE_TIMEOUT)) {
        dsd_engine_manual_tune_note_pending(state, DSD_MANUAL_TUNE_ENTRY, pending_id, hz, prior_hz, -1, 0U, 0U);
    }
    return rc;
}

void
svc_operator_carrier_boundary(dsd_opts* opts, dsd_state* state, int guard_held) {
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_TUNE, guard_held);
    dmr_t3_chan_network_changed(opts, state);
}

void
svc_operator_tune_carrier_boundary(dsd_opts* opts, dsd_state* state, int guard_held) {
    dsd_engine_carrier_boundary(opts, state, DSD_CARRIER_BOUNDARY_OPERATOR_TUNE, guard_held);
    dmr_t3_chan_network_changed(opts, state);
}

/* svc_rtl_tune_only(), and its carrier boundary: an accepted tune (applied or pending) puts the receiver on another
   carrier, which can sync before any no-carrier pass, so the boundary runs at this success point (issue #575).
   @p guard_held says whether the caller holds the P25 SM tick guard. */
static int
svc_rtl_tune(dsd_opts* opts, dsd_state* state, uint32_t hz, int guard_held) {
    if (!opts) {
        return -1;
    }
    const int rc = svc_rtl_tune_only(opts, state, hz);
    if (state && (rc == RTL_STREAM_TUNE_OK || rc == RTL_STREAM_TUNE_TIMEOUT)) {
        svc_operator_carrier_boundary(opts, state, guard_held);
    }
    return rc;
}

int
svc_rtl_set_freq(dsd_opts* opts, dsd_state* state, uint32_t hz) {
    return svc_rtl_tune(opts, state, hz, 0);
}

int
svc_rtl_set_freq_locked(dsd_opts* opts, dsd_state* state, uint32_t hz) {
    return svc_rtl_tune(opts, state, hz, 1);
}

/* Defined with the trunk-scan pause services below, which build without radio support too. */
static void svc_trunk_scan_settle_gain(dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_leave_report* report);

int
svc_pause_trunk_scan_for_tune(dsd_opts* opts, dsd_state* state, uint32_t hz, svc_tune_leg_fn tune_leg,
                              int* out_paused) {
    if (out_paused) {
        *out_paused = 0;
    }
    if (!opts || !state) {
        return -1;
    }
    /* One hold from the tune to the boundary: no watchdog tick sees the scan's target with the receiver moved. */
    p25_sm_tick_guard_enter();
    const int rc = (tune_leg ? tune_leg : svc_rtl_tune_only)(opts, state, hz);
    if (rc == RTL_STREAM_TUNE_OK || rc == RTL_STREAM_TUNE_TIMEOUT) {
        /* The target's calls end under its name before the boundary, which then forgets the carrier left. */
        dsd_trunk_scan_leave_report report;
        const int paused = svc_trunk_scan_pause_and_record(opts, state, DSD_TRUNK_SCAN_PAUSE_TUNE, &report) == 0;
        if (out_paused) {
            *out_paused = paused;
        }
        svc_operator_carrier_boundary(opts, state, 1);
        svc_trunk_scan_settle_gain(opts, state, &report);
    }
    p25_sm_tick_guard_leave();
    return rc;
}

/* The target a trunk scan paused at ran a tuner gain of its own (@p report): a retune carries no gain profile outside a
   running scan, so the device keeps it until the stream reopens, which it does here on the configured gain the pause
   put back (issue #671). A reopen that fails starts the input that ran again through the recovery path, as a target's
   gain edit does (scan_row_edit_restart_gain()). The caller holds the P25 SM tick guard. A trunk scan also runs with
   only a rigctl peer to tune, so the pause and resume services build without radio support too. */
static void
svc_trunk_scan_settle_gain(dsd_opts* opts, dsd_state* state, const dsd_trunk_scan_leave_report* report) {
#ifdef USE_RADIO
    if (!report->restart_gain) {
        return;
    }
    opts->rtl_needs_restart = 1;
    if (opts->audio_in_type != AUDIO_IN_RTL) {
        return;
    }
    dsd_input_failure_record failure_before;
    dsd_input_failure_get_record(&failure_before);
    const int stream_stopped = state->rtl_ctx != NULL;
    const int capture_before = opts->iq_capture_requested;
    if (svc_rtl_restart_locked(opts, state) != 0) {
        (void)svc_rtl_restart_recovery_locked(opts, state, stream_stopped, capture_before, &failure_before, NULL);
    }
#else
    (void)opts;
    (void)state;
    (void)report;
#endif
}

int
svc_pause_trunk_scan_in_place(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    dsd_trunk_scan_leave_report report;
    const int rc = svc_trunk_scan_pause_and_record(opts, state, DSD_TRUNK_SCAN_PAUSE_IN_PLACE, &report);
    svc_trunk_scan_settle_gain(opts, state, &report);
    return rc;
}

int
svc_resume_trunk_scan(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return -1;
    }
    dsd_trunk_scan_leave_report report;
    const int rc = svc_trunk_scan_resume_and_record(opts, state, &report);
    svc_trunk_scan_settle_gain(opts, state, &report);
    return rc;
}

/* A trunk scan's go-to (issue #644): the target's resume-at, if the scan is paused, records its return to the monitor
   and reopens on the configured gain as a refused resume does. Under the tick guard the caller holds. */
static dsd_scan_goto_result
svc_scan_goto_trunk_target(dsd_opts* opts, dsd_state* state, int index, long* park_hz) {
    dsd_trunk_scan_goto_report report = {0};
    const dsd_scan_goto_result result = svc_trunk_scan_goto_and_record(opts, state, index, &report);
    const dsd_trunk_scan_leave_report left = {
        .monitor_request = report.monitor_request,
        .restart_gain = report.restart_gain,
    };
    svc_trunk_scan_settle_gain(opts, state, &left);
    *park_hz = report.park_hz;
    return result;
}

int
svc_scan_goto_entry(dsd_opts* opts, dsd_state* state, const dsd_scan_entry_match_t* match) {
    if (!opts || !state || !match || match->scanner == DSD_SCAN_ENTRY_NONE) {
        return DSD_SCAN_GOTO_REFUSED;
    }
    const uint32_t seq_before = state->ui_msg_seq;
    long park_hz = 0;
    dsd_scan_goto_result result;
    p25_sm_tick_guard_enter();
    if (match->scanner == DSD_SCAN_ENTRY_TRUNK) {
        result = svc_scan_goto_trunk_target(opts, state, match->row, &park_hz);
    } else if (opts->scanner_mode == 1 && !state->lcn_scan_paused) {
        result = dsd_engine_channel_scan_goto_row(opts, state, match->row);
    } else {
        result = dsd_engine_channel_scan_resume_at(opts, state, match->row);
    }
    p25_sm_tick_guard_leave();
    /* A failure inside the call is the outcome named below, not a late one to name again. */
    (void)dsd_engine_scan_entry_take_failure(state, NULL);
    /* Every toast counts (dsd_state_toast_publish()): the engine's failure set again with the same text is still its. */
    const int engine_toasted = state->ui_msg_seq != seq_before;
    svc_scan_entry_toast_outcome(state, match, result, park_hz, engine_toasted);
    return (int)result;
}

int
svc_scan_entry_continue(dsd_opts* opts, dsd_state* state) {
    if (!opts || !state) {
        return 0;
    }
    if (opts->trunk_scan_enabled == 1) {
        if (!dsd_trunk_scan_owns_tuner(opts, state)) {
            return 0;
        }
        if (state->trunk_scan_entry_hold) {
            dsd_engine_trunk_scan_entry_release_locked(opts, state);
            svc_scan_entry_toast_continues(state);
            return 1;
        }
        if (dsd_engine_trunk_scan_entry_pending(state)) {
            svc_scan_entry_toast_waiting(state);
            return 1;
        }
        return 0;
    }
    if (opts->scanner_mode != 1) {
        return 0;
    }
    if (state->lcn_scan_entry_hold) {
        dsd_engine_channel_scan_entry_release(opts, state);
        svc_scan_entry_toast_continues(state);
        return 1;
    }
    if (dsd_engine_channel_scan_entry_pending(state)) {
        svc_scan_entry_toast_waiting(state);
        return 1;
    }
    return 0;
}

/* The squelch services run on every input: audio input takes a level or the noise squelch (issue #628). */
int
svc_rtl_set_sql_db(dsd_opts* opts, const dsd_state* state, double dB) {
    if (!opts) {
        return -1;
    }
    /* 0 dB is full scale, so as a threshold it would close the gate on every
     * signal there is. Spending that value on "off" instead gives both UIs a way
     * to switch the squelch off, and matches what 0 already means in the `sql`
     * CLI field and the rtl_sql config key. */
    const double level = (dB >= 0.0) ? 0.0 : dsd_squelch_level_from_sql(dB);
    /* The operator edits the configured default. A scan row or target that overrides the
     * squelch (--squelch-db) keeps its own threshold, in dsd_opts and in the demod, until the
     * scanner leaves it. */
    (void)dsd_scan_mode_set_configured_squelch(opts, state, level);
    /* The receiver hears it on the channel the decoder committed, resolved for that channel (issue #899), whether or not
       the row on air keeps its own threshold. */
    svc_rtl_push_channel_squelch(opts, state);
    return 0;
}

int
svc_rtl_set_sql_setting(dsd_opts* opts, const dsd_state* state, const dsd_squelch_setting* setting) {
    if (!opts || !setting) {
        return -1;
    }
    if (dsd_squelch_mode_is_dynamic(setting->mode)
        && (setting->margin_db < DSD_SQUELCH_MARGIN_MIN_DB || setting->margin_db > DSD_SQUELCH_MARGIN_MAX_DB)) {
        return -1;
    }
    if (!dsd_squelch_setting_level_finite(setting)) {
        return -1;
    }
    /* On the AM monitor of a radio input the noise setting runs as auto with the same N, as at startup (issue #899
       D4); on AM audio nothing can stand in for it. */
    if (setting->mode == DSD_SQUELCH_MODE_NOISE && dsd_squelch_noise_has_no_fm(opts, state)
        && dsd_squelch_input_kind(opts) == DSD_SQUELCH_INPUT_AUDIO) {
        return SVC_SQL_NOISE_NEEDS_FM;
    }
    /* The auto squelch learns a floor from the channel power DSD-neo's own receiver measures; audio input has none, so
       it would resolve to off there. */
    if (setting->mode == DSD_SQUELCH_MODE_AUTO && dsd_squelch_input_kind(opts) == DSD_SQUELCH_INPUT_AUDIO) {
        return SVC_SQL_AUTO_NEEDS_RADIO;
    }
    const dsd_squelch_setting stored = dsd_squelch_mode_is_dynamic(setting->mode)
                                           ? dsd_squelch_setting_dynamic(setting->mode, setting->margin_db)
                                           : dsd_squelch_setting_of_level(setting->level);
    (void)dsd_scan_mode_set_configured_squelch_setting(opts, state, &stored);
    svc_rtl_push_channel_squelch(opts, state);
    return 0;
}

void
svc_rtl_push_channel_squelch(dsd_opts* opts, const dsd_state* state) {
    if (!opts || opts->audio_in_type != AUDIO_IN_RTL) {
        return;
    }
    (void)dsd_squelch_analog_default_sync(opts, state);
    dsd_engine_receiver_gate_settle(opts, state, 1);
}
