// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/audio.h>
#include <dsd-neo/core/enc_lockout.h>
#include <dsd-neo/core/events.h>
#include <dsd-neo/core/init.h>
#include <dsd-neo/core/key_set.h>
#include <dsd-neo/core/keyring.h>
#include <dsd-neo/core/nxdn_session.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/p25_cqpsk_dibit.h>
#include <dsd-neo/core/p25_patch.h>
#include <dsd-neo/core/p25p2_playout.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/state.h>
#include <dsd-neo/core/state_ext.h>
#include <dsd-neo/core/synctype_ids.h>
#include <dsd-neo/crypto/dmr_keystream.h>
#include <dsd-neo/dsp/symbol_timing_debug.h>
#include <dsd-neo/dsp/sync_calibration.h>
#include <dsd-neo/platform/nonce.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/scan_row_edit.h>
#include <dsd-neo/runtime/shutdown.h>
#include <mbelib-neo/mbelib.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dsd-neo/core/call_state.h"
#include "dsd-neo/core/dibit.h"
#include "dsd-neo/core/frontend_types.h"
#include "dsd-neo/core/opts_fwd.h"
#include "dsd-neo/core/safe_api.h"
#include "dsd-neo/core/state_fwd.h"
#include "dsd-neo/platform/sockets.h"
#include "dsd-neo/runtime/call_alert.h"
#include "key_set_internal.h"

#ifdef USE_CODEC2
#include <codec2/codec2.h>
#include "dsd-neo/core/real_if_settings.h"
#endif

// Small helpers to efficiently set fixed-width strings
static inline void
set_spaces(char* buf, size_t count) {
    DSD_MEMSET(buf, ' ', count);
    buf[count] = '\0';
}

static inline void
set_underscores(char* buf, size_t count) {
    DSD_MEMSET(buf, '_', count);
    buf[count] = '\0';
}

static void
init_opts_display_and_audio_defaults(dsd_opts* opts) {
    opts->floating_point = 0; //use floating point audio output
    opts->onesymbol = 10;
    opts->mbe_in_file[0] = 0;
    opts->mbe_in_f = NULL;
    opts->errorbars = 1;
    opts->datascope = 0;
    opts->frontend_display.constellation = 0;
    opts->frontend_display.const_gate_qpsk = 0.25f;
    opts->frontend_display.const_gate_other = 0.05f;
    opts->frontend_display.const_norm_mode = 0; // default: radial percentile normalization
    opts->frontend_display.eye_view = 0;
    opts->frontend_display.fsk_hist_view = 0;
    opts->frontend_terminal_display.eye_unicode = 1;     //default On for clearer rendering
    opts->frontend_terminal_display.eye_color = 1;       //default On when terminal supports color
    opts->frontend_display.show_dsp_panel = 0;           // hide compact DSP panel by default
    opts->frontend_display.show_p25_metrics = 0;         // hide P25 metrics by default
    opts->frontend_display.show_p25_neighbors = 0;       // hide P25 Neighbors by default
    opts->frontend_display.show_p25_iden_plan = 0;       // hide P25 IDEN Plan by default
    opts->frontend_display.show_p25_cc_candidates = 0;   // hide P25 CC Candidates by default
    opts->frontend_display.show_p25_callsign_decode = 0; // hide P25 callsign decode by default (many false positives)
    opts->show_keys = 0;                                 // redact radio keys/keystreams unless CLI explicitly opts in
    opts->frontend_display.show_channels = 0;            // hide Channels section by default
    opts->verbose = 2;
    opts->p25enc = 0;
    opts->p25lc = 0;
    opts->p25status = 0;
    opts->p25tg = 0;
    opts->scoperate = 15;
    DSD_SNPRINTF(opts->audio_in_dev, sizeof opts->audio_in_dev, "%s", "pulse");
    opts->radio_in_dev[0] = 0;
    DSD_SNPRINTF(opts->audio_out_dev, sizeof opts->audio_out_dev, "%s", "pulse");
    opts->audio_in_fd = -1;
    opts->audio_out_fd = -1;
}

static void
init_opts_output_defaults(dsd_opts* opts) {
    opts->split = 0;
    opts->playoffset = 0;
    opts->playoffsetR = 0;
    DSD_SNPRINTF(opts->wav_out_dir, sizeof opts->wav_out_dir, "%s", "./WAV");
    opts->mbe_out_dir[0] = 0;
    opts->mbe_out_file[0] = 0;
    opts->mbe_out_fileR[0] = 0; //second slot on a TDMA system
    opts->mbe_out_path[0] = 0;
    opts->mbe_out_f = NULL;
    opts->mbe_out_fR = NULL; //second slot on a TDMA system
    opts->mbe_out_retry_at = 0.0;
    opts->mbe_out_retry_atR = 0.0;
    opts->mbe_out_owner = 0;
    opts->mbe_out_ownerR = 0;
    opts->mbe_out_format = 0;
    opts->mbe_out_formatR = 0;
    opts->mbe_out_fail_logged = 0;
    opts->mbe_out_fail_loggedR = 0;
    opts->audio_gain = 0;
    opts->audio_gainR = 0;
    opts->audio_gainA = 0.0f; //0 = auto (the analog AGC); 1 - 100 fixed, 50 = reference level
    opts->audio_out = 1;
    opts->wav_out_file[0] = 0;
    opts->wav_out_fileR[0] = 0;
    opts->wav_out_file_raw[0] = 0;
    opts->wav_journal_file[0] = 0;
    opts->symbol_out_file[0] = 0;
    opts->symbol_out_open_path[0] = 0;
    opts->symbol_capture_last[0] = 0;
    opts->lrrp_out_file[0] = 0;
    opts->event_out_file[0] = 0;
    opts->frame_log_file[0] = 0;
    opts->p25_sm_log_file[0] = 0;
    //csv import filenames
    opts->group_in_file[0] = 0;
    opts->chan_in_file[0] = 0;
    opts->dmr_chan_overrides_file[0] = 0;
    opts->key_in_file[0] = 0;
    opts->p25_bandplan_in_file[0] = 0;
    opts->src_in_file[0] = 0;
    opts->p25_bandplan_export_file[0] = 0;
    //end import filenames
    opts->szNumbers[0] = 0;
    opts->symbol_out_f = NULL;
    opts->frame_log_f = NULL;
    opts->p25_sm_log_f = NULL;
    opts->frame_log_open_error_reported = 0;
    opts->frame_log_write_error_reported = 0;
    opts->p25_sm_log_open_error_reported = 0;
    opts->p25_sm_log_write_error_reported = 0;
    /* No per-call WAV is open yet; set before the rebase below, which clamps these. */
    opts->wav_out_open_time = 0;
    opts->wav_out_open_timeR = 0;
    opts->wav_out_reopen = 0;
    /* symbol_out_file_creation_time, on the list the engine's replay rebase shares. */
    dsd_state_rebase_decode_timestamps(opts, NULL);
    opts->symbol_out_file_is_auto = 0;
    opts->symbol_out_open_at_start = 0;
    opts->mbe_out_dir_ready = 0;
    opts->mbe_out = 0;
    opts->mbe_outR = 0; //second slot on a TDMA system
    opts->wav_out_f = NULL;
    opts->wav_out_fR = NULL;
    opts->wav_out_raw = NULL;
}

/* The squelch: a -110 dB level until a spec, a config or --squelch sets one, and the auto squelch's default margin
   ready for a switch to it. */
static void
init_opts_squelch_defaults(dsd_opts* opts) {
    opts->rtl_squelch_level = dB_to_pwr(DSD_SQUELCH_STARTUP_DB);
    opts->rtl_squelch_mode = DSD_SQUELCH_MODE_LEVEL;
    opts->rtl_squelch_margin_db = DSD_SQUELCH_MARGIN_DEFAULT_DB;
}

/* TETRA off, with no uplink decoding and no network identity preset (--tetra-uplink, --tetra-net). */
static void
init_opts_tetra_defaults(dsd_opts* opts) {
    opts->frame_tetra = 0;
    opts->tetra_uplink = 0;
    opts->tetra_net_preset = 0;
    opts->tetra_net_mcc = 0;
    opts->tetra_net_mnc = 0;
    opts->tetra_net_colour = 0;
}

static void
init_opts_radio_input_defaults(dsd_opts* opts) {
    //all RTL user options -- enabled AGC by default due to weak signal related issues
    opts->rtl_dev_index = 0;        //choose which device we want by index number
    opts->rtl_dev_serial[0] = '\0'; // or by USB serial (an rtl: spec's device field)
    opts->rtl_gain_value = 0;       //mid value, 0 - AGC - 0 to 49 acceptable values
    opts->rtl_volume_multiplier =
        2; //sample multiplier; This multiplies the sample value to produce a higher 'inlvl' for the demodulator
    // Generic input volume for non-RTL inputs (Pulse/WAV/TCP/UDP)
    opts->input_volume_multiplier = 1;
    opts->rtl_udp_port = 0; // external RTL retune control is disabled by default
    DSD_SNPRINTF(opts->rtl_udp_bindaddr, sizeof opts->rtl_udp_bindaddr, "%s", "127.0.0.1");
    opts->rtl_dsp_bw_khz = DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ; // DSP baseband kHz (a selectable one). Not tuner IF BW.
    opts->rtl_dsp_bw_source = DSD_RTL_DSP_BW_SOURCE_DEFAULT;
    opts->rtlsdr_ppm_error = 0;           // no frequency correction until one is set
    opts->rtlsdr_center_freq = 850000000; // an initial tune, so a channel map user needs nothing beyond -i rtl
    dsd_airspy_config_defaults(&opts->airspy);
    DSD_MEMSET(&opts->airspy_info, 0, sizeof opts->airspy_info);
    opts->airspy_list = 0;
    opts->rtl_list = 0;
    opts->airspy_config_error = 0;
    opts->airspy_controls_unconfirmed = 0;
    opts->soapy_bandwidth_hz = -1;
    opts->soapy_profile[0] = '\0';
    opts->soapy_stream_format[0] = '\0';
    opts->soapy_antenna[0] = '\0';
    opts->soapy_clock[0] = '\0';
    opts->soapy_settings[0] = '\0';
    opts->soapy_gains[0] = '\0';
    opts->digital_resample_mode = 0; // DSD_DIGITAL_RESAMPLE_AUTO
    opts->rtl_started = 0;
    opts->rtl_needs_restart = 0;
    opts->rtl_pwr = 0;      // mean power approximation level on rtl input signal
    opts->rtl_bias_tee = 0; // bias tee disabled by default
    opts->rtl_auto_ppm = 0; // auto PPM disabled by default
    opts->rtl_iq_balance = 0;
    opts->rtl_iq_dc_block = 0;
    opts->rtl_iq_dc_shift = 0;
    opts->rtl_ted_gain = 0.0f;
    //end RTL user options
}

static void
init_opts_decoder_and_input_defaults(dsd_opts* opts) {
    opts->dmr_stereo_wav = 0;  //flag for per call dmr stereo wav recordings
    opts->static_wav_file = 0; //single static wav file for decoding duration
    opts->rdio_mode = 0;
    opts->rdio_system_id = 0;
    opts->rdio_upload_timeout_ms = 5000;
    opts->rdio_upload_retries = 1;
    opts->rdio_api_delete_after_upload = 0;
    opts->rdio_analog_system_id = 0;
    opts->rdio_analog_talkgroup = 0;
    opts->rdio_unknown_talkgroup = 0;
    opts->rdio_system_by_frequency = 0;
    opts->record_unknown_only = 0;
    opts->analog_record_max_gap_ms = DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS;
    opts->analog_record_preroll_ms = DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS;
    opts->rdio_api_key[0] = 0;
    DSD_SNPRINTF(opts->rdio_api_url, sizeof opts->rdio_api_url, "%s", "http://127.0.0.1:3000");
    opts->serial_baud = 115200;
    opts->serial_fd = -1;
    DSD_SNPRINTF(opts->serial_dev, sizeof opts->serial_dev, "%s", "/dev/ttyUSB0");
    opts->resume = 0;
    /* Auto is the default: exactly the decoder set decode_mode_apply_auto() (-fa) installs, so a session that names no
       -f, a config without a decode key and the frontends' Auto choice all decode every digital mode but TETRA. */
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
    opts->mod_c4fm = 1;
    opts->mod_qpsk = 0;
    opts->mod_gfsk = 0;
    opts->mod_p25p2_c4fm = 0;
    opts->mod_p25p2_profile_lock = 0;
    opts->mod_cli_lock = 0;    // by default, allow auto modulation selection
    opts->inverted_x2tdma = 1; // most transmitter + scanner + sound card combinations show inverted signals for this
    opts->inverted_dmr = 0; // most transmitter + scanner + sound card combinations show non-inverted signals for this
    opts->inverted_m17 = 0; //samples from M17_Education seem to all be positive polarity (same from m17-tools programs)
    opts->ssize = 128;      //36 default, max is 128, much cleaner data decodes on Phase 2 cqpsk at max
    opts->msize = 1024;     //15 default, max is 1024, much cleaner data decodes on Phase 2 cqpsk at max
    opts->playfiles = 0;
    opts->m17encoder = 0;
    opts->m17encoderbrt = 0;
    opts->m17encoderpkt = 0;
    opts->m17decoderip = 0;
    opts->delay = 0;
    opts->use_cosine_filter = 1;
    opts->unmute_encrypted_p25 = 0;
    init_opts_radio_input_defaults(opts);
    opts->pulse_raw_rate_in = 48000;
    opts->pulse_raw_rate_out = 48000; //
    opts->pulse_digi_rate_in = 48000;
    opts->pulse_digi_rate_out = 8000; //
    opts->pulse_raw_in_channels = 1;
    opts->pulse_raw_out_channels = 1;
    opts->pulse_digi_in_channels = 1;  //2
    opts->pulse_digi_out_channels = 2; //new default for AUTO
    DSD_MEMSET(opts->pa_input_idx, 0, sizeof opts->pa_input_idx);
    DSD_MEMSET(opts->pa_output_idx, 0, sizeof opts->pa_output_idx);

    opts->wav_sample_rate = 48000; //default value (DSDPlus uses 96000 on raw signal wav files)
    opts->staged_file_sample_rate = 0;
    opts->wav_header_replaced_rate = 0;
    opts->wav_interpolator = 1;  //default factor of 1 on 48000; 2 on 96000; sample rate / decimator
    opts->wav_decimator = 48000; //maybe for future use?
    DSD_MEMSET(&opts->input_resampler, 0, sizeof(opts->input_resampler));
    DSD_MEMSET(opts->input_upsample_buf, 0, sizeof(opts->input_upsample_buf));
    opts->input_upsample_prev = 0.0f;
    opts->input_upsample_len = 0;
    opts->input_upsample_pos = 0;
    opts->input_upsample_tail_blocks = 0;
    opts->input_upsample_prev_valid = 0;
}

/* I/Q capture and replay: nothing requested, a replay reads as it always has. */
static void
init_opts_iq_defaults(dsd_opts* opts) {
    opts->iq_capture_requested = 0;
    opts->iq_replay_requested = 0;
    opts->iq_replay_loop = 0;
    opts->iq_replay_active = 0;
    opts->iq_replay_rate_mode = DSD_IQ_REPLAY_RATE_FAST;
    opts->iq_replay_center_freq = 0U;
    opts->iq_replay_resume_pending = 0;
    DSD_MEMSET(&opts->iq_replay_resume, 0, sizeof opts->iq_replay_resume);
    opts->iq_replay_real_if = 0;
    opts->iq_replay_freq_set = 0;
    opts->iq_replay_freq_hz = 0U;
    dsd_real_if_settings_default(&opts->real_if);
}

static void
init_opts_runtime_and_network_defaults(dsd_opts* opts) {
    DSD_SNPRINTF(opts->output_name, sizeof opts->output_name, "%s", "AUTO");
    opts->pulse_flush = 1; //set 0 to flush, 1 for flushed
    opts->frontend_kind = DSD_FRONTEND_NONE;
    opts->frontend_terminal_display.terminal_compact = 0;
    opts->frontend_terminal_display.terminal_history = 1;
#ifdef LIMAZULUTWEAKS
    opts->frontend_terminal_display.terminal_compact = 1;
#endif
    opts->payload = 0;
    opts->inverted_dpmr = 0;
    opts->dmr_mono = 0;
    opts->dmr_stereo = 1;
    opts->aggressive_framesync = 1;
    /* DMR: strict CRC gating by default (use -F to relax, like other protocols). */
    opts->dmr_crc_relaxed_default = 0;
    opts->dmr_debug_burst = 0;
    opts->dmr_debug_unsynced = 0;
    init_opts_iq_defaults(opts);
    opts->iq_capture_format = 1; /* DSD_IQ_FORMAT_CU8 */
    opts->iq_capture_max_bytes = 0;
    opts->iq_capture_path[0] = '\0';
    opts->iq_replay_path[0] = '\0';

    opts->audio_in_type = AUDIO_IN_PULSE;
    opts->audio_out_type = 0;

    opts->lrrp_file_output = 0;
    opts->lrrp_extra_port_count = 0;
    DSD_MEMSET(opts->lrrp_extra_ports, 0, sizeof(opts->lrrp_extra_ports));
    DSD_MEMSET(opts->dmr_udp_comp_ports, 0, sizeof(opts->dmr_udp_comp_ports));

    opts->dmr_mute_encL = 1;
    opts->dmr_mute_encR = 1;

    opts->monitor_input_audio = 0; //enable with -8
    opts->analog_only = 0;         //only turned on with -fA
    opts->analog_demod = DSD_ANALOG_DEMOD_FM;
    opts->analog_nfm_bandwidth_hz = 0;              // 0 = default NFM channel width, not an explicit request
    opts->analog_am_bandwidth_hz = 0;               // 0 = default AM channel width, not an explicit request
    opts->analog_tone_filter = DSD_TONE_FILTER_OFF; // no CTCSS/DCS receive policy (issue #527)
    DSD_MEMSET(&opts->analog_tone_set, 0, sizeof(opts->analog_tone_set));
    DSD_MEMSET(&opts->receive, 0, sizeof(opts->receive)); // no receive filters or service names (issue #637)

    opts->inverted_p2 = 0;
    opts->p2counter = 0;

    opts->call_alert = 0; //call alert beeper for ncurses
    opts->call_alert_events = (uint8_t)DSD_CALL_ALERT_EVENT_ALL;

    // rigctl options
    opts->use_rigctl = 0;
    opts->rigctl_sockfd = DSD_INVALID_SOCKET;
    opts->rigctl_sent_freq_hz = 0U;
    opts->rigctlportno = 4532; //TCP Port Number; GQRX - 7356; SDR++ - 4532
    DSD_SNPRINTF(opts->rigctlhostname, sizeof opts->rigctlhostname, "%s", "localhost");

    // UDP Socket Blaster Audio
    opts->udp_sockfd = DSD_INVALID_SOCKET;
    opts->udp_sockfdA = DSD_INVALID_SOCKET;
    opts->udp_portno = 23456; //default port, same os OP25's sockaudio.py
    DSD_SNPRINTF(opts->udp_hostname, sizeof opts->udp_hostname, "%s", "127.0.0.1");

    // M17 UDP Port and hostname
    opts->m17_use_ip = 0;                    // If enabled, open UDP and broadcast IP frame
    opts->m17_portno = 17000;                //default is 17000
    opts->m17_udp_sock = DSD_INVALID_SOCKET; //actual UDP socket for M17 to send to
    opts->m17_ip_rx_sock = DSD_INVALID_SOCKET;
    DSD_SNPRINTF(opts->m17_hostname, sizeof opts->m17_hostname, "%s", "127.0.0.1");

    // tcp input options
    opts->tcp_sockfd = DSD_INVALID_SOCKET;
    opts->tcp_portno = 7355; //default favored by SDR++
    DSD_SNPRINTF(opts->tcp_hostname, sizeof opts->tcp_hostname, "%s", "localhost");

    // rtl_tcp defaults
    opts->rtltcp_enabled = 0;
    opts->rtltcp_portno = 1234;
    DSD_SNPRINTF(opts->rtltcp_hostname, sizeof opts->rtltcp_hostname, "%s", "127.0.0.1");
    opts->rtltcp_autotune = 0; // default off; enable via CLI --rtltcp-autotune or env

    // UDP direct input defaults
    opts->udp_in_sockfd = DSD_INVALID_SOCKET;
    opts->udp_in_portno = 7355;
    opts->udp_in_bindaddr[0] = '\0';
    opts->udp_in_ctx = NULL;
    opts->udp_in_packets = 0ULL;
    opts->udp_in_bytes = 0ULL;
    opts->udp_in_drops = 0ULL;

    // RadioReference account mirrors (see include/dsd-neo/app_control/rr_import_apply.h)
    opts->rr_username[0] = '\0';
    opts->rr_app_key[0] = '\0';
}

static void
init_opts_trunking_and_filter_defaults(dsd_opts* opts) {
    opts->trunk_enable = 0;
    opts->trunk_is_tuned = 0;
    // Default hangtime aligned with OP25 (2s) while still releasing promptly after calls.
    opts->trunk_hangtime = 2.0f;

    opts->scanner_mode = 0; //0 disabled, 1 is enabled
    opts->trunk_scan_enabled = 0;
    DSD_MEMSET(opts->trunk_scan_lists, 0, sizeof opts->trunk_scan_lists);
    opts->trunk_scan_list_count = 0;
    opts->trunk_scan_hold_id[0] = '\0';
    opts->trunk_scan_off_by_cli = 0;
    opts->trunk_scan_idle_dwell_ms = 3000;
    opts->trunk_scan_activity_hold_ms = 1200;
    opts->scan_voice_only = 0;
    opts->scan_skip_silent = 0;
    opts->scan_skip_silent_ms = 0;
    opts->scan_voice_qualify_ms = 1000;
    opts->scan_voice_hold_ms = 2000;
    opts->scan_max_visit_ms = 0;
    opts->trunk_cli_seen = 0;
    opts->input_cli_seen = 0;
    opts->input_rate_cli_seen = 0;

    //reverse mute
    opts->reverse_mute = 0;

    //setmod bandwidth
    opts->setmod_bw = 0; //default to 0 - off

    //DMR Location Area - DMRLA B***S***
    opts->dmr_dmrla_is_set = 0;
    opts->dmr_dmrla_n = 0;

    //DMR Late Entry
    opts->dmr_le = 1; //re-enabled again

    //Trunking - Use Group List as Allow List
    opts->trunk_use_allow_list = 0; //disabled by default

    //Trunking - Tune Group Calls
    opts->trunk_tune_group_calls = 1; //enabled by default

    //Trunking - Tune Private Calls
    opts->trunk_tune_private_calls = 1; //enabled by default

    //Trunking - Tune Data Calls
    opts->trunk_tune_data_calls = 0; //disabled by default

    //Trunking - Tune Encrypted Calls (P25 only on applicable grants with svc opts)
    opts->trunk_tune_enc_calls = 1; //enabled by default
    opts->persist_tg_lockouts = 1;

    //P25 LCW explicit retune (format 0x44)
    //Enabled by default so explicit-only P25 systems follow voice grants out-of-the-box.
    opts->p25_lcw_retune = 1;

    opts->dPMR_next_part_of_superframe = 0;

    opts->slot_preference = 2;
    //hardset slots to synthesize
    opts->slot1_on = 1;
    opts->slot2_on = 1;

    //filter options (-v 0x1): the analog voice band-pass on, the digital high-pass off
    opts->use_lpf = 0;
    opts->use_hpf = 0;
    opts->use_pbf = 1;
    opts->use_hpf_d = 0;

    //dsp structured file
    opts->dsp_out_file[0] = 0;
    opts->use_dsp_output = 0;

    //DMR TIII heuristic LCN fill (opt-in)
    opts->dmr_t3_heuristic_fill = 0;

    // Low input level warning defaults
    opts->input_warn_db = -40.0;        // warn if below -40 dBFS
    opts->input_warn_cooldown_sec = 10; // rate-limit warnings
    opts->last_input_warn_time = 0;

    // P25 SM unified follower config (CLI-mirrored; values <=0 mean unset)
    opts->p25_vc_grace_s = 0.0;
    opts->p25_min_follow_dwell_s = 0.0;
    opts->p25_grant_voice_to_s = 0.0;
    opts->p25_force_release_extra_s = 0.0;
    opts->p25_force_release_margin_s = 0.0;
    opts->p25_p1_err_hold_pct = 0.0;
    opts->p25_p1_err_hold_s = 0.0;
}

void
dsd_state_rebase_decode_timestamps(dsd_opts* opts, dsd_state* state) {
    const time_t now = dsd_decode_time();
    if (opts) {
        opts->symbol_out_file_creation_time = now;
        /* A per-call WAV cannot have been opened after now. One opened on the system clock before the decode clock
           moved back onto a replay's capture has recorded nothing yet, so it takes the capture's now; a stamp already
           behind now is a real open time and stays. */
        if (opts->wav_out_open_time > now) {
            opts->wav_out_open_time = now;
        }
        if (opts->wav_out_open_timeR > now) {
            opts->wav_out_open_timeR = now;
        }
    }
    if (state) {
        state->last_cc_sync_time = now;
        state->last_vc_sync_time = now;
        state->last_t3_tune_time = now;
    }
}

void
initOpts(dsd_opts* opts) {
    init_opts_display_and_audio_defaults(opts);
    init_opts_output_defaults(opts);
    init_opts_decoder_and_input_defaults(opts);
    init_opts_tetra_defaults(opts);
    init_opts_squelch_defaults(opts);
    init_opts_runtime_and_network_defaults(opts);
    init_opts_trunking_and_filter_defaults(opts);
} //initopts

#ifdef DSD_NEO_TEST_HOOKS
static long init_alloc_fail_after = -1;

void
dsd_init_test_alloc_fail_after(long successful_allocations) {
    init_alloc_fail_after = successful_allocations;
}

/* The test seam's countdown: the one allocation it reaches fails and the seam disarms, so a test fails each of
 * initState()'s checked allocations on its own. */
static int
init_alloc_test_fails(void) {
    if (init_alloc_fail_after == 0) {
        init_alloc_fail_after = -1;
        return 1;
    }
    if (init_alloc_fail_after > 0) {
        init_alloc_fail_after--;
    }
    return 0;
}
#endif

/* initState()'s checked allocations, which the test seam can fail one at a time. */
static void*
init_aligned_alloc(size_t bytes) {
#ifdef DSD_NEO_TEST_HOOKS
    if (init_alloc_test_fails()) {
        return NULL;
    }
#endif
    return dsd_aligned_alloc(64, bytes);
}

static void*
init_malloc(size_t bytes) {
#ifdef DSD_NEO_TEST_HOOKS
    if (init_alloc_test_fails()) {
        return NULL;
    }
#endif
    return malloc(bytes);
}

static void*
init_calloc(size_t count, size_t size) {
#ifdef DSD_NEO_TEST_HOOKS
    if (init_alloc_test_fails()) {
        return NULL;
    }
#endif
    return calloc(count, size);
}

/* A buffer decoding needs failed to allocate: the state stays safe to free, and is marked so no frontend runs it. */
static void
init_required_failed(dsd_state* state, const char* what) {
    LOG_ERROR("memory allocation failure for the %s\n", what);
    state->init_failed = 1U;
}

static void
init_state_extension_slots(dsd_state* state) {
    for (int ext_i = 0; ext_i < DSD_STATE_EXT_MAX; ext_i++) {
        state->state_ext[ext_i] = NULL;
        state->state_ext_cleanup[ext_i] = NULL;
    }
    /* No scan holds the TETRA extension yet (issue #890). */
    state->tetra_ext_scan_held = 0U;
}

/* The rolling dibit buffers, each with its cursor 200 entries in over cleared entries -- only once the allocation is
 * known to have succeeded, so a failed one leaves a NULL buffer and a NULL cursor rather than a bogus pointer past
 * NULL. The soft-metric buffer is optional (its readers check it); the other two are required. */
static void
init_state_rolling_buffers(dsd_state* state) {
    state->dibit_buf = init_aligned_alloc(sizeof(int) * 1000000);
    state->dibit_buf_p = NULL;
    if (state->dibit_buf) {
        state->dibit_buf_p = state->dibit_buf + 200;
        DSD_MEMSET(state->dibit_buf, 0, sizeof(int) * 200);
    } else {
        init_required_failed(state, "dibit buffer");
    }
    //dmr buffer -- double check this set up
    state->dmr_payload_buf = init_aligned_alloc(sizeof(int) * 1000000);
    state->dmr_payload_p = NULL;
    if (state->dmr_payload_buf) {
        state->dmr_payload_p = state->dmr_payload_buf + 200;
        DSD_MEMSET(state->dmr_payload_buf, 0, sizeof(int) * 200);
    } else {
        init_required_failed(state, "DMR payload buffer");
    }
    state->dmr_soft_buf = init_aligned_alloc(sizeof(dsd_dibit_soft_t) * 1000000);
    state->dmr_soft_p = NULL;
    if (state->dmr_soft_buf) {
        state->dmr_soft_p = state->dmr_soft_buf + 200;
        DSD_MEMSET(state->dmr_soft_buf, 0, sizeof(dsd_dibit_soft_t) * 200);
    }
}

static void
init_state_core_buffers(dsd_state* state) {
    init_state_rolling_buffers(state);
    DSD_MEMSET(state->dmr_stereo_payload, 1, sizeof(int) * 144);
    //dmr buffer end

    // Symbol history buffer for resample-on-sync (SDRTrunk-style)
    // Note: Buffer stores symbols (one per dibit decision), not raw audio samples
    state->symbol_history_size = DSD_SYMBOL_HISTORY_SIZE; // ~427ms at 4800 sym/s
    state->symbol_history = dsd_aligned_alloc(64, sizeof(float) * state->symbol_history_size);
    if (state->symbol_history) {
        DSD_MEMSET(state->symbol_history, 0, sizeof(float) * state->symbol_history_size);
    }
    state->symbol_history_head = 0;
    state->symbol_history_count = 0;

    // Post-filter sample trace for the symbol-timing diagnostic. Sized for the template the
    // measurement correlates over plus a symbol of shift room; see dsp/symbol_timing_debug.h.
    const size_t timing_sample_bytes = (size_t)DSD_SYMBOL_TIMING_SPAN_SAMPLES * sizeof(float);
    const size_t timing_span_bytes = (size_t)DSD_SYMBOL_TIMING_TEMPLATE_SYMS * sizeof(uint8_t);
    state->timing_trace.samples = dsd_aligned_alloc(64, timing_sample_bytes);
    if (state->timing_trace.samples) {
        DSD_MEMSET(state->timing_trace.samples, 0, timing_sample_bytes);
    }
    state->timing_trace.spans = dsd_aligned_alloc(64, timing_span_bytes);
    if (state->timing_trace.spans) {
        DSD_MEMSET(state->timing_trace.spans, 0, timing_span_bytes);
    }
    state->timing_trace.sample_head = 0;
    state->timing_trace.sample_count = 0;
    state->timing_trace.span_head = 0;
    state->timing_trace.span_count = 0;

    // The matched filter the symbol grid reads through starts as "none", with no history behind it.
    DSD_MEMSET(&state->matched_filter, 0, sizeof(state->matched_filter));

    state->repeat = 0;

    // RTL-SDR stream context (initialized to NULL; lifecycle managed by caller)
    state->rtl_ctx = NULL;
    DSD_MEMSET(state->rtl_symbol_cache, 0, sizeof(state->rtl_symbol_cache));
    state->rtl_symbol_cache_pos = 0;
    state->rtl_symbol_cache_len = 0;
    state->rtl_symbol_cache_output_kind = 0;
    state->rtl_symbol_cache_channel_profile = 0;
    state->rtl_symbol_cache_symbol_rate_hz = 0;
    state->rtl_symbol_cache_levels = 0;
    state->rtl_symbol_cache_generation = 0;
    state->rtl_symbol_cache_published_pending = 0;
    state->rtl_symbol_cache_media_start_ns = 0U;
    state->rtl_symbol_cache_media_duration_ns = 0U;
    state->rtl_symbol_cache_media_count = 0U;
    state->rtl_symbol_cache_media_first_index = 0U;
    state->rtl_fsk_sps_num = 0;
    state->rtl_fsk_sps_den = 0;
    state->rtl_fsk_sps_accum = 0;
    // Optional RC2 crypto context (allocated on demand by key setup path)
    state->rc2_context = NULL;

    //Bitmap Filtering Options
    state->audio_smoothing = 0;

    DSD_MEMSET(state->audio_out_temp_buf, 0.0f, sizeof(state->audio_out_temp_buf));
    DSD_MEMSET(state->audio_out_temp_bufR, 0.0f, sizeof(state->audio_out_temp_bufR));

    dsd_audio_dmr_mix_media_discard(0);
    dsd_audio_dmr_mix_media_discard(1);

    //zero out the short sample storage buffers
    DSD_MEMSET(state->s_l, 0, sizeof(state->s_l));
    DSD_MEMSET(state->s_r, 0, sizeof(state->s_r));
    DSD_MEMSET(state->s_l4, 0, sizeof(state->s_l4));
    DSD_MEMSET(state->s_r4, 0, sizeof(state->s_r4));
    DSD_MEMSET(state->s4_fresh, 0, sizeof(state->s4_fresh));

    DSD_MEMSET(state->s_lu, 0, sizeof(state->s_lu));
    DSD_MEMSET(state->s_ru, 0, sizeof(state->s_ru));
    DSD_MEMSET(state->s_l4u, 0, sizeof(state->s_l4u));
    DSD_MEMSET(state->s_r4u, 0, sizeof(state->s_r4u));
}

/* One audio output buffer with its cursor 100 entries in over cleared entries, or NULL with a NULL cursor (required). */
static short*
init_state_short_output_buffer(dsd_state* state, short** cursor, const char* what) {
    short* buf = (short*)init_aligned_alloc(sizeof(short) * 1000000);
    *cursor = NULL;
    if (!buf) {
        init_required_failed(state, what);
        return NULL;
    }
    DSD_MEMSET(buf, 0, 100 * sizeof(short));
    *cursor = buf + 100;
    return buf;
}

static float*
init_state_float_output_buffer(dsd_state* state, float** cursor, const char* what) {
    float* buf = (float*)init_aligned_alloc(sizeof(float) * 1000000);
    *cursor = NULL;
    if (!buf) {
        init_required_failed(state, what);
        return NULL;
    }
    DSD_MEMSET(buf, 0, 100 * sizeof(float));
    *cursor = buf + 100;
    return buf;
}

static void
init_state_audio_output_buffers(dsd_state* state) {
    state->audio_out_buf = init_state_short_output_buffer(state, &state->audio_out_buf_p, "audio output buffer");
    state->audio_out_bufR =
        init_state_short_output_buffer(state, &state->audio_out_buf_pR, "right audio output buffer");
    //analog/raw signal audio buffers
    state->analog_sample_counter = 0; //when it reaches 960, then dump the raw/analog audio signal and reset
    DSD_MEMSET(state->analog_out_f, 0, sizeof(state->analog_out_f));
    DSD_MEMSET(state->analog_out, 0, sizeof(state->analog_out));
    state->audio_out_float_buf =
        init_state_float_output_buffer(state, &state->audio_out_float_buf_p, "float audio output buffer");
    state->audio_out_float_bufR =
        init_state_float_output_buffer(state, &state->audio_out_float_buf_pR, "right float audio output buffer");
    state->audio_out_idx = 0;
    state->audio_out_idx2 = 0;
    state->audio_out_idxR = 0;
    state->audio_out_idx2R = 0;
    state->audio_out_temp_buf_p = state->audio_out_temp_buf;
    state->audio_out_temp_buf_pR = state->audio_out_temp_bufR;
}

static void
init_state_sync_and_stream_defaults(dsd_state* state) {
    state->input_interrupted = 0;
    state->input_interrupt_reason = DSD_INTERRUPT_NONE;
    state->input_boundary = 0;
    state->input_fallback_pending = 0;
    state->center = 0;
    state->jitter = -1;
    state->synctype = DSD_SYNC_NONE;
    state->min = -15000;
    state->max = 15000;
    state->lmid = 0;
    state->umid = 0;
    state->minref = -12000;
    state->maxref = 12000;
    state->lastsample = 0;
    for (int i = 0; i < 128; i++) {
        state->sbuf[i] = 0;
    }
    state->sidx = 0;
    for (int i = 0; i < 1024; i++) {
        state->maxbuf[i] = 15000;
    }
    for (int i = 0; i < 1024; i++) {
        state->minbuf[i] = -15000;
    }
    state->midx = 0;
    dsd_state_invalidate_minmax_sums(state);
    state->err_str[0] = '\0';
    state->err_strR[0] = '\0';
    set_spaces(state->fsubtype, 14);
    set_spaces(state->ftype, 13);
    state->symbolcnt = 0;
    state->datascope_symbolcnt_mark = 0;
    state->symbolc = 0; //
    state->symbol_replay_format = DSD_SYMBOL_REPLAY_FORMAT_UNKNOWN;
    state->symbol_replay_header_checked = 0;
    state->symbol_replay_has_soft = 0;
    state->symbol_replay_soft.reliability = 0;
    state->symbol_replay_soft.llr[0] = 0;
    state->symbol_replay_soft.llr[1] = 0;
    state->symbol_replay_soft_symbol = 0.0f;
    state->symbol_replay_symbol_unusable = 0;
    state->symbol_replay_fixup = 0;
    state->symbol_replay_soft_records = 0;
    state->symbol_capture_soft_records = 0;
    state->rf_mod = 0;
    state->lastsynctype = DSD_SYNC_NONE;
    state->frame_dispatch_active = 0;
    state->frame_dispatch_synctype = DSD_SYNC_NONE;
    state->frame_dispatch_carrier_seq = 0U;
    state->scan_landing_visit = 0U;
    state->frame_dispatch_scan_visit = 0U;
    state->p25_cqpsk_dibit_map_idx = DSD_P25_CQPSK_DIBIT_MAP_IDENTITY;
    state->lastp25type = 0;
    state->offset = 0;
    state->carrier = 0;
    for (int i = 0; i < 25; i++) {
        for (int j = 0; j < 16; j++) {
            state->tg[i][j] = 48;
        }
    }
    state->tgcount = 0;
    state->eh_index = 0;
    state->eh_slot = 2;
    state->nac = 0;
    state->errs = 0;
    state->errs2 = 0;
    state->mbe_file_type = -1;
    state->mbe_file_c0_valid = 0;
    state->optind = 0;
    state->numtdulc = 0;
    state->firstframe = 0;
    state->p25_lcw_retune_disabled_warned = 0;
    state->slot1light[0] = '\0';
    state->slot2light[0] = '\0';
    /* Readouts of the applied gains, in dB: the voice chain and the analog monitor set them as they run. */
    state->aout_gain = 0.0f;
    state->aout_gainR = 0.0f;
    state->aout_gainA = 0.0f;

    dsd_state_set_symbol_timing(state, 10, 4, 4800);
    state->symbol_timing_rate_hz = 48000; /* base values until the input opens (issue #1027) */
    set_underscores(state->algid, 8);
    set_underscores(state->keyid, 16);
    state->currentslot = 0;
}

static int
init_state_mbe_contexts(dsd_state* state) {
    state->cur_mp = init_malloc(sizeof(mbe_parms));
    state->prev_mp = init_malloc(sizeof(mbe_parms));
    state->prev_mp_enhanced = init_malloc(sizeof(mbe_parms));

    state->cur_mp2 = init_malloc(sizeof(mbe_parms));
    state->prev_mp2 = init_malloc(sizeof(mbe_parms));
    state->prev_mp_enhanced2 = init_malloc(sizeof(mbe_parms));

    if (state->cur_mp == NULL || state->prev_mp == NULL || state->prev_mp_enhanced == NULL || state->cur_mp2 == NULL
        || state->prev_mp2 == NULL || state->prev_mp_enhanced2 == NULL) {
        LOG_ERROR("memory allocation failure for mbelib vocoder state\n");
        free(state->cur_mp);
        state->cur_mp = NULL;
        free(state->prev_mp);
        state->prev_mp = NULL;
        free(state->prev_mp_enhanced);
        state->prev_mp_enhanced = NULL;
        free(state->cur_mp2);
        state->cur_mp2 = NULL;
        free(state->prev_mp2);
        state->prev_mp2 = NULL;
        free(state->prev_mp_enhanced2);
        state->prev_mp_enhanced2 = NULL;
        state->init_failed = 1U;
        dsd_request_shutdown(NULL, NULL);
        return 0;
    }

    mbe_initMbeParms(state->cur_mp, state->prev_mp, state->prev_mp_enhanced);
    mbe_initMbeParms(state->cur_mp2, state->prev_mp2, state->prev_mp_enhanced2);
    state->p25kid = 0;
    return 1;
}

static void
init_state_vendor_crypto_defaults(dsd_state* state) {
    state->tyt_ap = 0;
    state->tyt_bp = 0;
    state->tyt_bp_key = 0U;
    state->tyt_ep = 0;
    state->baofeng_ap = 0;
    state->csi_ee = 0;
    DSD_MEMSET(state->csi_ee_key, 0, sizeof(state->csi_ee_key));
    state->retevis_ap = 0;

    state->ken_sc = 0;
    state->any_bp = 0;
    state->straight_ks = 0;
    state->straight_mod = 0;
    state->straight_frame_mode = 0;
    state->straight_frame_off = 0;
    state->straight_frame_step = 0;

    DSD_MEMSET(state->ks_octetL, 0, sizeof(state->ks_octetL));
    DSD_MEMSET(state->ks_octetR, 0, sizeof(state->ks_octetR));
    DSD_MEMSET(state->ks_bitstreamL, 0, sizeof(state->ks_bitstreamL));
    DSD_MEMSET(state->ks_bitstreamR, 0, sizeof(state->ks_bitstreamR));
    state->octet_counter = 0;
    state->bit_counterL = 0;
    state->bit_counterR = 0;

    DSD_MEMSET(state->static_ks_bits, 0, sizeof(state->static_ks_bits));
    DSD_MEMSET(state->static_ks_counter, 0, sizeof(state->static_ks_counter));
    DSD_MEMSET(state->vertex_ks_key, 0, sizeof(state->vertex_ks_key));
    DSD_MEMSET(state->vertex_ks_bits, 0, sizeof(state->vertex_ks_bits));
    DSD_MEMSET(state->vertex_ks_mod, 0, sizeof(state->vertex_ks_mod));
    DSD_MEMSET(state->vertex_ks_frame_mode, 0, sizeof(state->vertex_ks_frame_mode));
    DSD_MEMSET(state->vertex_ks_frame_off, 0, sizeof(state->vertex_ks_frame_off));
    DSD_MEMSET(state->vertex_ks_frame_step, 0, sizeof(state->vertex_ks_frame_step));
    state->vertex_ks_count = 0;
    state->vertex_ks_active_idx[0] = -1;
    state->vertex_ks_active_idx[1] = -1;
    state->vertex_ks_counter[0] = 0;
    state->vertex_ks_counter[1] = 0;
    state->vertex_ks_warned[0] = 0;
    state->vertex_ks_warned[1] = 0;
    keyring_dmr_tg_map_reset(state);
}

/* What the current dPMR transmission has proved: whether a CCH CRC-7 has passed on it at all,
 * and how recently, for the identity gate and the SPS hunt respectively (#407). Cleared
 * directly rather than through dpmr_confirm_reset(): core must not call into protocol
 * modules. */
static void
init_state_dpmr_confirmation(dsd_state* state) {
    state->dpmr_confirmed = 0;
    state->dpmr_confirm_weak_streak = 0;
    state->dpmr_confirm_frame_evidence = 0;
    state->dpmr_confirm_last_frame_valid = 0;
    state->dpmr_confirm_last_frame_symbol = 0;
    state->dpmr_scrambled = 0;
    state->dpmr_mode = 0;
    state->dpmr_scramble_place = 0;
    state->dpmr_cch_evidence = 0;
    state->dpmr_cch_evidence_symbolcnt = 0;
}

/* NXDN RAN, confirmation and cipher defaults. */
static void
init_state_nxdn_defaults(dsd_state* state) {
    state->nxdn_last_ran = -1;
    state->nxdn_last_ran_stand_in = 0U;
    state->nxdn_confirmed = 0;
    state->nxdn_confirm_weak_streak = 0;
    state->nxdn_confirm_frame_evidence = 0;
    state->nxdn_cipher_type = 0;
    /* Cleared directly rather than through nxdn_cipher_class_reset(): core must not call into
     * protocol modules. */
    state->nxdn_cipher_class = 0;
    state->nxdn_cipher_class_est = 0;
    state->nxdn_cipher_class_pending = 0;
    state->nxdn_cipher_rx_class = 0;
    state->nxdn_cipher_rx_est = 0;
    state->nxdn_cipher_rx_pending = 0;
    state->nxdn_key = 0;
    state->nxdn_pn95_seed = 228;
    state->payload_miN = 0;
    state->nxdn_payload_mi = 0;
    state->nxdn_iv_on_air = 0U;
}

/* DMR voice crypto continuity and polarity evidence (issue #729): nothing known, every frame unpositioned, and no run of
   bursts to place the next one by. */
static void
init_state_dmr_voice_crypto_continuity(dsd_state* state) {
    state->dmr_slot_run_len = 0U;
    for (int slot = 0; slot < 2; slot++) {
        state->dmr_vc_ref_state[slot] = 0U;
        state->dmr_vc_ref_clock[slot] = 0U;
        state->dmr_vc_ref_epoch[slot] = 0U;
        state->dmr_vc_ref_carrier[slot] = 0U;
        state->dmr_vc_untrusted[slot] = 0U;
        state->dmr_voice_ks_pos[slot] = 0;
        state->dmr_ks_key_tag[slot] = 0U;
        state->dmr_ks_tag_burst[slot] = 0U;
        state->dmr_vc6_seed[slot] = 0ULL;
        state->dmr_vc6_seed_valid[slot] = 0U;
        state->dmr_le_frag_mask[slot] = 0U;
        state->dmr_le_candidate_valid[slot] = 0U;
        state->dmr_le_candidate_mi[slot] = 0ULL;
        state->dmr_crypto_pi_verified[slot] = 0U;
    }
    state->dmr_inverted_voice_evidence = 0U;
    state->dmr_voice_sync_run = 0U;
    state->dmr_voice_sync_clock = 0U;
    state->dmr_voice_sync_epoch = 0U;
}

static void
init_state_protocol_defaults_a(dsd_state* state) {
    // Initialize P25 neighbor/candidate UI helpers
    state->p25_nb_count = 0;
    DSD_MEMSET(state->p25_nb_entries, 0, sizeof(state->p25_nb_entries));
    state->p25_src_nid = 0;
    // Clear P25 call flags

    // Initialize P25 Phase 1 metrics counters (also reset on retune)
    state->p25_p1_fec_ok = 0;
    state->p25_p1_fec_err = 0;
    state->p25_p1_voice_fec_ok = 0;
    state->p25_p1_voice_fec_err = 0;

    state->debug_audio_errors = 0;
    state->debug_audio_errorsR = 0;
    state->debug_header_errors = 0;
    state->debug_header_critical_errors = 0;
    state->nid_corrections_total = 0;
    state->nid_failures_total = 0;
    state->nid_parity_overrides = 0;
    state->p25_p1_accepted_frames = 0;
    state->p25_p1_clean_frames = 0;
    state->p25_p1_corrected_frames = 0;
    state->p25_p1_concealed_frames = 0;
    state->p25_p1_accepted_corrections = 0;
    state->p25_p1_suppressed_tail_frames = 0;
    state->p25_p1_excluded_tail_corrections = 0;
    state->debug_mode = 0;

    init_state_nxdn_defaults(state);

    state->dpmr_color_code = -1;
    init_state_dpmr_confirmation(state);

    state->payload_mi = 0;
    state->payload_miR = 0;
    state->payload_mfid = 0;
    state->payload_mfidR = 0;
    state->payload_algid = 0;
    state->payload_algidR = 0;
    state->payload_keyid = 0;
    state->payload_keyidR = 0;
    DSD_MEMSET(state->dmr_pi_precall_rx, 0, sizeof(state->dmr_pi_precall_rx));
    DSD_MEMSET(state->dmr_pi_precall_algid, 0, sizeof(state->dmr_pi_precall_algid));
    DSD_MEMSET(state->dmr_pi_precall_kid, 0, sizeof(state->dmr_pi_precall_kid));
    DSD_MEMSET(state->dmr_pi_precall_m, 0, sizeof(state->dmr_pi_precall_m));
    DSD_MEMSET(state->dmr_pi_precall_ev, 0, sizeof(state->dmr_pi_precall_ev));
    DSD_MEMSET(state->dmr_pi_precall_ev_alg, 0, sizeof(state->dmr_pi_precall_ev_alg));
    DSD_MEMSET(state->dmr_pi_precall_ev_kid, 0, sizeof(state->dmr_pi_precall_ev_kid));
    DSD_MEMSET(state->dmr_pi_precall_ev_m, 0, sizeof(state->dmr_pi_precall_ev_m));
    DSD_MEMSET(state->dmr_crypto_inherited, 0, sizeof(state->dmr_crypto_inherited));
    DSD_MEMSET(state->dmr_live_pub_epoch, 0, sizeof(state->dmr_live_pub_epoch));

    //init P2 ESS_B fragments and 4V counter
    DSD_MEMSET(state->ess_b, 0, sizeof(state->ess_b));
    DSD_MEMSET(state->ess_b_llr, 0, sizeof(state->ess_b_llr));
    state->fourv_counter[0] = 0;
    state->fourv_counter[1] = 0;
    dsd_p25p2_playout_reset(state, -1);
    state->p25_crypto_state[0] = DSD_P25_CRYPTO_UNKNOWN;
    state->p25_crypto_state[1] = DSD_P25_CRYPTO_UNKNOWN;
    DSD_MEMSET(state->p25_p2_rekey, 0, sizeof(state->p25_p2_rekey));
    state->K = 0;
    state->R = 0;
    state->RR = 0;
    state->scalar_key_present[0] = state->scalar_key_present[1] = 0;
    state->basic_key_present = 0;
    state->H = 0;
    state->K1 = 0;
    state->K2 = 0;
    state->K3 = 0;
    state->K4 = 0;
    state->hytera_key_segments = 0U;
    state->M = 0; // Force key priority over settings from fid/so

    state->dmr_stereo = 0;    //1, or 0?
    state->dmr_mono_slot = 0; //single-slot DMR defaults to TS1
    state->dmrburstL = 17;    //initialize at higher value than possible
    state->dmrburstR = 17;    //17 in char array is set for ERR
    state->dmr_so = 0;
    state->dmr_soR = 0;
    state->dmr_fid = 0;
    state->dmr_fidR = 0;
    state->dmr_le_vendor[0] = state->dmr_le_vendor[1] = 0; // DMR_LE_VENDOR_NONE
    state->dmr_flco = 0;
    state->dmr_flcoR = 0;
    state->dmr_ms_mode = 0;

    state->HYTL = 0;
    state->HYTR = 0;
    state->DMRvcL = 0;
    state->DMRvcR = 0;
    state->dropL = 256;
    state->dropR = 256;
    init_state_dmr_voice_crypto_continuity(state);

    init_state_vendor_crypto_defaults(state);
}

static void
init_state_protocol_defaults_b(dsd_state* state) {
    //AES Specific Variables
    DSD_MEMSET(state->aes_key, 0, sizeof(state->aes_key));
    DSD_MEMSET(state->aes_iv, 0, sizeof(state->aes_iv));
    DSD_MEMSET(state->aes_ivR, 0, sizeof(state->aes_ivR));
    DSD_MEMSET(state->A1, 0, sizeof(state->A1));
    DSD_MEMSET(state->A2, 0, sizeof(state->A2));
    DSD_MEMSET(state->A3, 0, sizeof(state->A3));
    DSD_MEMSET(state->A4, 0, sizeof(state->A4));
    DSD_MEMSET(state->aes_key_loaded, 0, sizeof(state->aes_key_loaded));
    DSD_MEMSET(state->aes_key_segments, 0, sizeof(state->aes_key_segments));

    //xl specific, we need to know if the ESS is from HDU, or from LDU2
    state->xl_is_hdu = 0;

    //NXDN, when a new IV has arrived
    dsd_nxdn_session_wipe(state);

    /* Cleared directly rather than through provoice_confirm_reset(): core must not call into
     * protocol modules. */
    state->provoice_confirmed = 0;
    state->provoice_confirm_weak_streak = 0;
    state->provoice_confirm_frame_evidence = 0;
    state->provoice_confirm_last_frame_valid = 0;
    state->provoice_confirm_last_frame_symbol = 0;

    state->p25vc = 0;
    state->payload_miP = 0;
    state->payload_miN = 0;

    //initialize dmr data header source
    state->dmr_lrrp_source[0] = 0;
    state->dmr_lrrp_source[1] = 0;
    state->dmr_lrrp_target[0] = 0;
    state->dmr_lrrp_target[1] = 0;
    //qualifies dmr_lrrp_target, so it has to be cleared with it: a stale group flag left behind a
    //cleared target would qualify whatever target is written next
    state->dmr_data_target_is_group[0] = 0;
    state->dmr_data_target_is_group[1] = 0;
    state->dmr_data_checked_group[0] = 0;
    state->dmr_data_checked_group[1] = 0;

    //initialize data header bits
    state->data_header_blocks[0] = 1; //initialize with 1, otherwise we may end up segfaulting when no/bad data header
    state->data_header_blocks[1] = 1; //when trying to fill the superframe and 0-1 blocks give us an overflow
    state->data_header_padding[0] = 0;
    state->data_header_padding[1] = 0;
    state->data_header_format[0] = 7;
    state->data_header_format[1] = 7;
    state->data_header_sap[0] = 0;
    state->data_header_sap[1] = 0;
    state->data_block_counter[0] = 1;
    state->data_block_counter[1] = 1;
    state->data_p_head[0] = 0;
    state->data_p_head[1] = 0;
    state->data_header_dd_format[0] = 0;
    state->data_header_dd_format[1] = 0;
    state->data_header_bit_padding[0] = 0;
    state->data_header_bit_padding[1] = 0;
    state->data_block_poc[0] = 0;
    state->data_block_poc[1] = 0;
    state->data_byte_ctr[0] = 0;
    state->data_byte_ctr[1] = 0;
    state->data_ks_start[0] = 0;
    state->data_ks_start[1] = 0;

    /* menu overlay is now fully async and nonblocking; no demod gating needed */

    state->dmr_encL = 0;
    state->dmr_encR = 0;
    state->mbe_slot_muted[0] = 0;
    state->mbe_slot_muted[1] = 0;
}

static void
init_state_p25_patch_defaults(dsd_state* state) {
    dsd_p25_patch_clear_all(state);
}

/* What a decoded P25p1 NID has taught this session, and nothing else has any way to know:
 * which demodulator carried the frame (#423), and that the symbol profile under it is
 * carrying P25p1 at all (#400). Both start out untaught, with no chain comparison run. */
static void
init_state_p25p1_nid_learning(dsd_state* state) {
    state->p25_p1_validated_rf_mod = -1;
    state->p25_p1_validated_symbolcnt = 0;
    state->p25_p1_nid_evidence = 0;
    state->p25_p1_nid_evidence_symbolcnt = 0;
    state->p25_frame_nac = 0U;
    state->p25_frame_nac_valid = 0U;
    DSD_MEMSET(&state->p25_p1_carrier_nac, 0, sizeof(state->p25_p1_carrier_nac));
    DSD_MEMSET(&state->p25_p1_sync_anchor, 0, sizeof(state->p25_p1_sync_anchor));
    DSD_MEMSET(&state->p25_p2_sync_anchor, 0, sizeof(state->p25_p2_sync_anchor));
    state->p25_p1_unit_dibits = 0U;
    DSD_MEMSET(&state->p25_p1_mod_compare, 0, sizeof(state->p25_p1_mod_compare));
}

/* A new decoder state and a new, empty LCN list (issue #672): fresh stamps from the process-wide counter, so nothing a
 * frontend copied from an earlier state -- one this state replaces, or this one before a re-init -- reads as current.
 * The trunk-scan avoid list starts empty and publishable; its revision moves only at the coordinator's rebuilds. It is
 * released here rather than by the LCN umbrella free, so no other path empties it without a new revision. */
static void
init_state_scan_avoid_identity(dsd_state* state) {
    dsd_state_trunk_scan_avoids_free(state);
    dsd_state_trunk_scan_entry_reasons_free(state);
    state->trunk_scan_entry_rev = 0;
    state->trunk_scan_entry_on_air = -1;
    state->state_instance = dsd_state_rev_next();
    state->lcn_list_rev = dsd_state_rev_next();
    state->lcn_avoid_rev = dsd_state_rev_next();
    state->lcn_avoid_total = 0;
    state->trunk_scan_avoid_rev = 0;
    state->trunk_scan_session = 0;
    state->trunk_scan_avoids_ok = 1U;
    state->scan_avoids_complete = 1U;
}

/* Trunk-scan publication for the frontends. Reset here so a re-initialised state
 * cannot keep advertising the target the previous run was parked on. */
static void
init_state_trunk_scan_publication(dsd_state* state) {
    DSD_MEMSET(state->trunk_scan_active_id, 0, sizeof(state->trunk_scan_active_id));
    DSD_MEMSET(state->trunk_scan_active_label, 0, sizeof(state->trunk_scan_active_label));
    state->trunk_scan_active_ordinal = 0;
    state->trunk_scan_target_count = 0;
    state->lcn_scan_hold = 0;
    state->lcn_scan_entry_hold = 0;
    state->lcn_scan_paused = 0;
    state->lcn_scan_resume_pending = 0;
    state->lcn_scan_entry_seq = 0U;
    state->operator_tuned = 0;
    state->tuning_gen = 0U;
    state->run_tuning_gen = 0U;
    state->operator_tune_gen = 0U;
    state->lcn_avoid_count = 0;
    state->trunk_scan_hold = 0;
    state->trunk_scan_entry_hold = 0;
    state->trunk_scan_paused = 0;
    state->trunk_scan_active_avoided = 0;
    state->trunk_scan_avoided_count = 0;
    state->trunk_scan_configured_gain = 0;
    state->trunk_scan_gain_override = 0;
    state->trunk_scan_configured_autogain = 0;
    state->trunk_scan_configured_trunk_enable = 0;
    state->trunk_scan_list_count = 0U;
    state->trunk_scan_active_list = 0U;
    state->trunk_scan_active_list_off = 0U;
    state->trunk_scan_active_lists = 0U;
    state->trunk_scan_rotation_ordinal = 0U;
    state->trunk_scan_rotation_count = 0U;
    state->trunk_scan_lists_seq = 0U;
    DSD_MEMSET(state->trunk_scan_lists, 0, sizeof(state->trunk_scan_lists));
    DSD_MEMSET(state->trunk_scan_membership_counts, 0, sizeof(state->trunk_scan_membership_counts));
    state->scan_row_session = 0U;
    state->scan_row_index = -1;
    state->scan_row_scanner = (uint8_t)DSD_SCAN_ROW_SCANNER_NONE;
    state->scan_row_editable = 0U;
    state->scan_row_edited = 0U;
    state->scan_row_listed = 0U;
    state->scan_row_scope_seq = 0U;
    state->scan_voice_gate_arrive_m = -1.0;
    state->scan_voice_gate_sync_m = -1.0;
    state->scan_voice_gate_voice_m = -1.0;
    state->scan_y_content_seq = 0U;
    state->scan_y_content_seen = 0U;
    state->scan_y_content_m = -1.0;
    state->scan_y_partial_seq = 0U;
    state->scan_y_partial_seen = 0U;
    state->scan_y_partial_hold_ms = 0U;
    state->scan_y_partial_until_m = -1.0;
    state->scan_y_unchecked_seq = 0U;
    state->scan_y_unchecked_seen = 0U;
    state->scan_y_unchecked_m = -1.0;
    state->scan_y_call_seq = 0U;
    state->scan_y_stay_call_seq = 0U;
    state->scan_y_opening_stay = 0U;
    state->scan_voice_gate_roll_seen = 0;
    state->scan_voice_gate_hold_seen = 0;
    state->scan_voice_gate_phase = (uint8_t)DSD_SCAN_VOICE_GATE_OFF;
    /* No visit anchored: -1.0, never 0.0, which would read as a park at monotonic 0. */
    state->scan_visit_since_m = -1.0;
    state->scan_visit_roll_seen = 0;
    state->scan_visit_rearm_pending = 0U;
    state->lcn_avoid_depart_m = 0.0;
    state->lcn_owed_recovery_armed = 0U;
    DSD_MEMSET(&state->scan_timing, 0, sizeof(state->scan_timing));
    state->scan_timing.started_m = -1.0;
    state->scan_timing.deadline_m = -1.0;
    state->scan_timing.visit_deadline_m = -1.0;
}

/* The voice channel frequencies, and with trunking off the one a grant update named for its call's target (issue
   #575). */
static void
init_state_p25_voice_channel_freqs(dsd_state* state) {
    state->p25_vc_freq[0] = 0;
    state->p25_vc_freq[1] = 0;
    DSD_MEMSET(state->p25_conventional_grant_freq, 0, sizeof(state->p25_conventional_grant_freq));
    DSD_MEMSET(state->p25_conventional_grant_target, 0, sizeof(state->p25_conventional_grant_target));
}

static void
init_state_edacs_defaults(dsd_state* state) {
    //edacs - may need to make these user configurable instead for stability on non-ea systems
    state->ea_mode = -1;   //init on -1, 0 is standard, 1 is ea
    state->esk_mask = 0x0; //esk mask value
    state->edacs_site_id = 0;
    state->edacs_sys_id = 0;
    state->edacs_area_code = 0;
    state->edacs_lcn_count = 0;
    state->edacs_cc_lcn = 0;
    state->edacs_tuned_lcn = -1;
    state->edacs_tune_request = 0U;
    state->edacs_cc_return_request = 0U;
    state->edacs_tune_carrier_seq = 0U;
    state->edacs_cc_return_carrier_seq = 0U;
    state->edacs_a_bits = 4;   //  Agency Significant Bits
    state->edacs_f_bits = 4;   //   Fleet Significant Bits
    state->edacs_s_bits = 3;   //Subfleet Significant Bits
    state->edacs_a_shift = 7;  //Calculated Shift for A Bits
    state->edacs_f_shift = 3;  //Calculated Shift for F Bits
    state->edacs_a_mask = 0xF; //Calculated Mask for A Bits
    state->edacs_f_mask = 0xF; //Calculated Mask for F Bits
    state->edacs_s_mask = 0x7; //Calculated Mask for S Bits
}

static void
init_state_p25_and_trunk_defaults(dsd_state* state) {
    //P2 variables
    state->p2_wacn = 0;
    state->p2_sysid = 0;
    state->p2_cc = 0;
    dsd_state_forget_p2_proof(state);
    state->p2_siteid = 0;
    state->p2_rfssid = 0;
    state->p2_hardset = 0;
    state->p2_is_lcch = 0;
    // P25p2 RS metrics
    state->p25_p2_rs_facch_ok = 0;
    state->p25_p2_rs_facch_err = 0;
    state->p25_p2_rs_facch_corr = 0;
    state->p25_p2_rs_sacch_ok = 0;
    state->p25_p2_rs_sacch_err = 0;
    state->p25_p2_rs_sacch_corr = 0;
    state->p25_p2_rs_ess_ok = 0;
    state->p25_p2_rs_ess_err = 0;
    state->p25_p2_rs_ess_corr = 0;
    state->p25_p2_soft_erasure_ok = 0;
    state->p25_p1_soft_hamming_ok = 0;
    state->p25_p1_soft_golay_ok = 0;
    state->p25_p1_soft_rs_ok = 0;
    state->p25_p2_soft_ess_ok = 0;
    state->p25_p2_soft_ess_max_depth = 0;
    state->p25_p1_soft_combined_ok = 0;
    state->p25_p2_active_slot = -1;
    state->p25_p1_identity_pending = 0;
    state->p25_p1_identity_epoch_started = 0;
    state->p25_p1_hdu_crypto_fresh = 0;
    DSD_MEMSET(state->p25_crypto_inherited, 0, sizeof(state->p25_crypto_inherited));
    DSD_MEMSET(&state->p25_p1_crypto_conflict, 0, sizeof(state->p25_p1_crypto_conflict));
    DSD_MEMSET(state->p25_p2_media_rejected, 0, sizeof(state->p25_p2_media_rejected));
    DSD_MEMSET(state->p25_mac_frag, 0, sizeof(state->p25_mac_frag));
    state->p25_cc_is_tdma =
        2; //init on 2, TSBK NET_STS will set 0, TDMA NET_STS will set 1. //used to determine if we need to change symbol rate when cc hunting
    state->p25_sys_is_tdma = 0;
    state->p25_vc_cqpsk_pref = -1;
    state->p25_vc_cqpsk_override = -1;
    init_state_p25p1_nid_learning(state);

    state->use_throttle = 0;
    state->symbol_replay_next_deadline_ns = 0;

    state->p2_scramble_offset = 0;
    state->p2_vch_chan_num = 0;

    //p25 iden_up values
    state->p25_chan_iden = 0;

    //values displayed in ncurses terminal
    state->trunk_recovery_protocol = 0;
    state->p25_cc_freq = 0;
    state->p25_last_cc_msg_time = 0;
    state->p25_last_cc_msg_time_m = 0.0;
    init_state_p25_voice_channel_freqs(state);

    init_state_p25_patch_defaults(state);
    dsd_enc_lockout_init(state);

    init_state_edacs_defaults(state);

    //trunking
    DSD_MEMSET(state->trunk_lcn_freq, 0, sizeof(state->trunk_lcn_freq));
    // Keep initState() idempotent with respect to the scan-list heap tail: re-initialising a
    // state that already imported a >26-entry list would otherwise orphan the allocation, and a
    // state that was not zero-initialised would leave reserve() calling realloc() on garbage.
    dsd_state_trunk_lcn_free(state);
    init_state_trunk_scan_publication(state);
    init_state_scan_avoid_identity(state);
    DSD_MEMSET(state->trunk_chan_map, 0, sizeof(state->trunk_chan_map));
    DSD_MEMSET(state->trunk_chan_map_used, 0, sizeof(state->trunk_chan_map_used));
    state->trunk_chan_map_used_count = 0;
    state->trunk_chan_map_seq = 0;
    state->lcn_freq_count = 0; //number of frequncies imported as an enumerated lcn list
    state->lcn_freq_roll = 0;  //needs reset if sync is found?
    state->lcn_scan_session = 0U;
    dsd_state_lcn_nav_reset(state);
    /* last_cc_sync_time, last_vc_sync_time and last_t3_tune_time, on the list the engine's replay rebase shares. */
    dsd_state_rebase_decode_timestamps(NULL, state);
    state->rtl_fsk_reacquire_last_sync_time = 0;
    state->rtl_fsk_reacquire_last_sync_m = 0.0;
    state->rtl_fsk_reacquire_gap_start_m = 0.0;
    state->rtl_fsk_reacquire_last_request_m = 0.0;
    state->is_con_plus = 0;
}

static void
init_state_nxdn_and_dmr_defaults(dsd_state* state) {
    //dmr trunking/ncurses stuff
    state->dmr_rest_channel = -1; //init on -1
    state->dmr_mfid = -1;         //
    state->tg_hold = 0;

    //new nxdn stuff
    state->nxdn_part_of_frame = 0;
    state->nxdn_ran = 0;
    state->nxdn_sf = 0;
    DSD_MEMSET(state->nxdn_sacch_frame_segcrc, 1, sizeof(state->nxdn_sacch_frame_segcrc)); //init on 1, bad CRC all
    state->nxdn_sacch_non_superframe = 1;
    DSD_MEMSET(state->nxdn_sacch_frame_segment, 1, sizeof(state->nxdn_sacch_frame_segment));
    DSD_MEMSET(&state->nxdn_alias_prop, 0, sizeof(state->nxdn_alias_prop));
    state->nxdn_alias_arib_total_segments = 0;
    state->nxdn_alias_arib_seen_mask = 0;
    DSD_MEMSET(state->nxdn_alias_arib_segments, 0, sizeof(state->nxdn_alias_arib_segments));
    state->nxdn_dcr_sf_message_type = 0xFFU;

    //site/srv/cch info
    state->nxdn_location_site_code = 0;
    state->nxdn_location_sys_code = 0;
    set_spaces(state->nxdn_location_category, 1);
    state->nxdn_idas_system_id = 0;
    state->nxdn_idas_site_code = 0;

    //channel access information
    state->nxdn_rcn = 0;
    state->nxdn_base_freq = 0;
    state->nxdn_step = 0;
    state->nxdn_bw = 0;
    // The channel map is emptied with the rest of the trunking state, so the DFA record starts empty with it.
    DSD_MEMSET(&state->nxdn_ca, 0, sizeof(state->nxdn_ca));
    DSD_MEMSET(&state->nxdn_dfa_learned, 0, sizeof(state->nxdn_dfa_learned));
    DSD_MEMSET(&state->nxdn_site, 0, sizeof(state->nxdn_site));

    //multi-key array
    DSD_MEMSET(state->rkey_array, 0, sizeof(state->rkey_array));
    DSD_MEMSET(state->rkey_array_loaded, 0, sizeof(state->rkey_array_loaded));
    DSD_MEMSET(state->tetra_air_keys, 0, sizeof(state->tetra_air_keys));
    dsd_key_set_dmr_ota(state, NULL);
    state->keyloader = 0; //keyloader off

    //Remus DMR End Call Alert Beep

    state->dmr_branding[0] = '\0';
    state->dmr_branding_sub[0] = '\0';
    state->dmr_site_parms[0] = '\0';

    //initialize unified dmr pdu 'superframe'
    DSD_MEMSET(state->dmr_pdu_sf, 0, sizeof(state->dmr_pdu_sf));
    DSD_MEMSET(state->data_header_valid, 0, sizeof(state->data_header_valid));
    DSD_MEMSET(state->p25_apx_alias_rx, 0, sizeof(state->p25_apx_alias_rx));
    DSD_MEMSET(state->p25_l3h_alias_phase1, 0, sizeof(state->p25_l3h_alias_phase1));
    DSD_MEMSET(state->p25_l3h_alias_talker, 0, sizeof(state->p25_l3h_alias_talker));

    //initialize cap+ bits and block num storage
    DSD_MEMSET(state->cap_plus_csbk_bits, 0, sizeof(state->cap_plus_csbk_bits));
    DSD_MEMSET(state->cap_plus_block_num, 0, sizeof(state->cap_plus_block_num));

    //init confirmed data individual block crc as invalid
    DSD_MEMSET(state->data_block_crc_valid, 0, sizeof(state->data_block_crc_valid));

    //dmr slco stuff
    DSD_MEMSET(state->dmr_cach_fragment, 1, sizeof(state->dmr_cach_fragment));
    state->dmr_cach_counter = 0;

    //embedded signalling
    DSD_MEMSET(state->dmr_embedded_signalling, 0, sizeof(state->dmr_embedded_signalling));

    // DMR talker alias assembly state
    DSD_MEMSET(state->dmr_alias_format, 0, sizeof(state->dmr_alias_format));
    DSD_MEMSET(state->dmr_alias_block_len, 0, sizeof(state->dmr_alias_block_len));
    DSD_MEMSET(state->dmr_alias_char_size, 0, sizeof(state->dmr_alias_char_size));
    DSD_MEMSET(state->dmr_alias_block_segment, 0, sizeof(state->dmr_alias_block_segment));
    DSD_MEMSET(state->dmr_embedded_gps, 0, sizeof(state->dmr_embedded_gps));
    DSD_MEMSET(state->p25_live_position, 0, sizeof(state->p25_live_position));
    DSD_MEMSET(state->dmr_lrrp_gps, 0, sizeof(state->dmr_lrrp_gps));
}

static void
init_state_string_and_m17_defaults(dsd_state* state) {
    //Generic Talker Alias String
    DSD_MEMSET(state->generic_talker_alias, 0, sizeof(state->generic_talker_alias));

    //late entry mi fragments
    DSD_MEMSET(state->late_entry_mi_fragment, 0, sizeof(state->late_entry_mi_fragment));

    DSD_MEMSET(state->dPMRVoiceFS2Frame.Version, 0, 8);

    //YSF Fusion Call Strings
    set_spaces(state->ysf_rm1, 5); //5 spaces
    set_spaces(state->ysf_rm2, 5); //5 spaces
    set_spaces(state->ysf_rm3, 5); //5 spaces
    set_spaces(state->ysf_rm4, 5); //5 spaces
    DSD_MEMSET(state->ysf_txt, 0, sizeof(state->ysf_txt));
    state->ysf_dt = 9;
    state->ysf_fi = 9;
    state->ysf_cm = 9;
    state->ysf_call_cm = 9;
    state->ysf_fich_confirmed = 0;

    //DSTAR Call Strings
    set_spaces(state->dstar_txt, 8); //8 spaces
    set_spaces(state->dstar_gps, 8); //8 spaces
    /* Cleared directly rather than through dstar_confirm_reset(): core must not call into
     * protocol modules. */
    state->dstar_confirmed = 0;
    state->dstar_confirm_weak_streak = 0;
    state->dstar_confirm_frame_evidence = 0;
    state->dstar_resync_kind = 0;
    state->dstar_resync_bit_errors = 0;
    state->dstar_resync_missed = 0;
    state->dstar_confirmed_tx_seq = 0;
    state->dstar_tx_weak_words = 0;
    /* As dstar_tx_begin() does: the next transmission is another one. The slow-data assemblies (the D-STAR protocol's
       state extension) are bound to the transmission, so nothing they assembled survives its next use. */
    state->dstar_tx_seq++;
    state->dstar_tx_call_epoch = 0U;
    DSD_MEMSET(&state->dstar_tx_call_origin, 0, sizeof(state->dstar_tx_call_origin));

    //M17 Storage
    DSD_MEMSET(state->m17_lsf, 0, sizeof(state->m17_lsf));
    DSD_MEMSET(&state->m17_lich, 0, sizeof(state->m17_lich));
    DSD_MEMSET(state->m17_pkt, 0, sizeof(state->m17_pkt));
    state->m17_pbc_ct = 0;
    state->m17_str_dt = 9;
    state->m17_pre_run = 0;
    state->m17_pre_candidate = 0;
    state->m17_pre_candidate_ttl = 0;
    dsd_sync_hit_history_clear(&state->m17_join_hits);
    dsd_nxdn96_sync_clear(&state->nxdn96_sync);
    state->m17_confirmed = 0;
    state->m17_confirm_weak_streak = 0;
    state->m17_confirm_frame_evidence = 0;
    state->m17_bert_locked = 0;
    state->m17_bert_lfsr = 1;
    state->m17_bert_lock_count = 0;
    state->m17_bert_window_bits = 0;
    state->m17_bert_window_errors = 0;
    state->m17_bert_bits = 0;
    state->m17_bert_errors = 0;
    state->m17_bert_resyncs = 0;

    //misc str storage
    DSD_MEMSET(state->str50b, 0, 50 * sizeof(char));
    DSD_MEMSET(state->str50c, 0, 50 * sizeof(char));
    DSD_MEMSET(state->m17sms, 0, sizeof(state->m17sms));
    state->m17dat[0] = '\0';

    state->m17_can = 0;      //can value that was decoded from signal
    state->m17_can_en = -1;  //can value supplied to the encoding side
    state->m17_rate = 48000; //sampling rate for audio input
    state->m17_vox = 0;      //vox mode enabled on M17 encoder

    state->m17_enc = 0;
    state->m17_enc_st = 0;
    state->m17_payload_decrypted = 0;
    state->m17_signature_advertised = 0;
    DSD_MEMSET(state->m17_signature_digest, 0, sizeof(state->m17_signature_digest));
    DSD_MEMSET(state->m17_signature, 0, sizeof(state->m17_signature));
    state->m17_signature_received_mask = 0;
    state->m17_signature_complete = 0;
    state->m17_signature_bad_sequence = 0;
    DSD_MEMSET(state->m17_signature_public_key, 0, sizeof(state->m17_signature_public_key));
    state->m17_signature_public_key_loaded = 0;
    state->m17_signature_verification_status = 0;
    state->m17encoder_tx = 0;
    state->m17encoder_eot = 0;
    DSD_MEMSET(state->m17_meta, 0, sizeof(state->m17_meta));
    /* A new session: no M17 network end lost yet (the fallback has the M17 extension's lifetime). */
    state->m17_ip_ended_lost = 0;
}

static void
init_state_codec2_and_events(dsd_state* state) {
#ifdef USE_CODEC2
    state->codec2_3200 = codec2_create(CODEC2_MODE_3200);
    state->codec2_1600 = codec2_create(CODEC2_MODE_1600);
#endif

    state->dmr_color_code = 16;
    state->dmr_confidence_color_code = 16;
    state->dmr_confidence_candidate_cc = 16;
    state->dmr_t3_syscode = 0;

    // Allocate per-slot event history (2 slots)
    state->event_history_s = init_calloc(2, sizeof(Event_History_I));
    DSD_MEMSET(state->event_crc_invalid, 0, sizeof(state->event_crc_invalid));
    DSD_MEMSET(state->data_header_crc_invalid, 0, sizeof(state->data_header_crc_invalid));
    DSD_MEMSET(state->dmr_mnis_header_seq, 0, sizeof(state->dmr_mnis_header_seq));

    /* Required: the event log writer (write_event_to_log_file()) indexes the ring without checking it, so a state
       without one refuses to start. The slots are set up only when it exists -- &event_history_s[1] of a NULL ring is
       a non-NULL pointer, not a usable slot. */
    if (state->event_history_s == NULL) {
        init_required_failed(state, "event history");
    } else {
        //initialize event history items (0 to 255)
        for (uint8_t i = 0; i < 2; i++) {
            init_event_history(&state->event_history_s[i], 0, 255);
        }
        /* The ring's identity (Event_History_I::instance): a replay decoded again in a fresh state pushes the
           same rows at the same stamps, and only this tells that ring from the one a frontend read before. */
        uint64_t instance = 0U;
        while (instance == 0U) {
            dsd_nonce_fill(&instance, sizeof(instance));
        }
        state->event_history_s[0].instance = instance;
        state->event_history_s[1].instance = instance;
    }

    // Initialize transient UI toast message state
    state->ui_msg[0] = '\0';
    state->ui_msg_expire = 0;
}

void
initState(dsd_state* state) {
    state->init_failed = 0U;
    state->last_dibit = 0;
    init_state_extension_slots(state);
    init_state_core_buffers(state);
    init_state_audio_output_buffers(state);
    init_state_sync_and_stream_defaults(state);
    if (!init_state_mbe_contexts(state)) {
        return;
    }
    init_state_protocol_defaults_a(state);
    init_state_protocol_defaults_b(state);
    init_state_p25_and_trunk_defaults(state);
    init_state_nxdn_and_dmr_defaults(state);
    init_state_string_and_m17_defaults(state);
    init_state_codec2_and_events(state);
    (void)dsd_call_state_ensure(state);
    // No engine run has used this state yet (see dsd_state::engine_fresh).
    state->engine_fresh = 1U;
    // Outside any run every move holds the DMR slots' voice (dsd_state::run_landed).
    state->run_landed = 1U;

} //init_state

void
freeOpts(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    DSD_SECURE_ZERO(opts->rdio_api_key, sizeof opts->rdio_api_key);
    DSD_SECURE_ZERO(opts->rdio_api_url, sizeof opts->rdio_api_url);
    DSD_SECURE_ZERO(opts->rr_app_key, sizeof opts->rr_app_key);
    DSD_SECURE_ZERO(opts->api_token, sizeof opts->api_token);
}

void
freeState(dsd_state* state) {
    if (!state) {
        return;
    }

    state->m17_ip_ended_lost = 0; // the M17 lost-end fallback goes with the M17 extension freed below
    dsd_state_ext_free_all(state);
    dsd_state_trunk_lcn_free(state);
    dsd_state_trunk_scan_avoids_free(state);
    dsd_state_trunk_scan_entry_reasons_free(state);
    dsd_key_state_secure_wipe(state); // its keys go with it, whatever armed them (keyloader or not)
    retevis_rc2_context_release(state);
    dmr_vendor_key_contexts_wipe(); // the TYT and Baofeng keys the session loaded, held for the process

#ifdef USE_CODEC2
    if (state->codec2_3200) {
        codec2_destroy(state->codec2_3200);
        state->codec2_3200 = NULL;
    }
    if (state->codec2_1600) {
        codec2_destroy(state->codec2_1600);
        state->codec2_1600 = NULL;
    }
#endif

    free(state->cur_mp);
    state->cur_mp = NULL;
    free(state->prev_mp);
    state->prev_mp = NULL;
    free(state->prev_mp_enhanced);
    state->prev_mp_enhanced = NULL;

    free(state->cur_mp2);
    state->cur_mp2 = NULL;
    free(state->prev_mp2);
    state->prev_mp2 = NULL;
    free(state->prev_mp_enhanced2);
    state->prev_mp_enhanced2 = NULL;

    free(state->event_history_s);
    state->event_history_s = NULL;

    if (state->cli_argv) {
        for (int i = 0; i < state->cli_argc_effective; i++) {
            if (state->cli_argv[i]) {
                DSD_SECURE_ZERO(state->cli_argv[i], strlen(state->cli_argv[i]));
            }
            free(state->cli_argv[i]);
        }
        free((void*)state->cli_argv);
        state->cli_argv = NULL;
    }
    state->cli_argc_effective = 0;

    dsd_aligned_free(state->audio_out_buf);
    state->audio_out_buf = NULL;
    state->audio_out_buf_p = NULL;

    dsd_aligned_free(state->audio_out_bufR);
    state->audio_out_bufR = NULL;
    state->audio_out_buf_pR = NULL;

    dsd_aligned_free(state->audio_out_float_buf);
    state->audio_out_float_buf = NULL;
    state->audio_out_float_buf_p = NULL;

    dsd_aligned_free(state->audio_out_float_bufR);
    state->audio_out_float_bufR = NULL;
    state->audio_out_float_buf_pR = NULL;

    dsd_aligned_free(state->symbol_history);
    state->symbol_history = NULL;
    state->symbol_history_size = 0;
    state->symbol_history_head = 0;
    state->symbol_history_count = 0;

    dsd_aligned_free(state->timing_trace.samples);
    dsd_aligned_free(state->timing_trace.spans);
    state->timing_trace.samples = NULL;
    state->timing_trace.spans = NULL;
    state->timing_trace.sample_head = 0;
    state->timing_trace.sample_count = 0;
    state->timing_trace.span_head = 0;
    state->timing_trace.span_count = 0;

    // The matched filter the symbol grid reads through starts as "none", with no history behind it.
    DSD_MEMSET(&state->matched_filter, 0, sizeof(state->matched_filter));

    dsd_aligned_free(state->dibit_buf);
    state->dibit_buf = NULL;
    state->dibit_buf_p = NULL;

    dsd_aligned_free(state->dmr_payload_buf);
    state->dmr_payload_buf = NULL;
    state->dmr_payload_p = NULL;

    dsd_aligned_free(state->dmr_soft_buf);
    state->dmr_soft_buf = NULL;
    state->dmr_soft_p = NULL;
}
