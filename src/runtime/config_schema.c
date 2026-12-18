// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Configuration schema data and accessor implementation.
 *
 * Defines all valid configuration keys, their types, descriptions,
 * and constraints for validation and template generation.
 */

#include <dsd-neo/core/opts.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config_schema.h>
#include <dsd-neo/runtime/input_spec.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "dsd-neo/core/safe_api.h"

/* A numeric default as the schema's text: the value of the macro, not its name. */
#define DSDCFG_SCHEMA_STR_(x) #x
#define DSDCFG_SCHEMA_STR(x)  DSDCFG_SCHEMA_STR_(x)

static const dsdcfg_schema_entry_t s_schema[] = {
    /* [input] section */
    {"input", "source", "Input source type", "pulse", "pulse|rtl|rtltcp|soapy|airspy|file|tcp|udp|iqtcp|iqudp|ifaudio",
     DSDCFG_TYPE_ENUM, 0, 0},
    {"input", "pulse_source", "PulseAudio source device name", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "rtl_device", "RTL-SDR device index (0-based)", "0", NULL, DSDCFG_TYPE_INT, 0, 255},
    {"input", "rtl_serial",
     "RTL-SDR USB serial (exact, as --rtl-list shows it; wins over rtl_device; empty selects by "
     "index)",
     "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "rtl_freq", "RTL-SDR frequency (supports K/M/G suffix)", "851.375M", NULL, DSDCFG_TYPE_FREQ, 0, 0},
    {"input", "rtl_gain", "RTL-SDR gain in dB (0 for AGC)", "0", NULL, DSDCFG_TYPE_INT, 0, 49},
    {"input", "rtl_ppm", "RTL-SDR frequency correction in PPM", "0", NULL, DSDCFG_TYPE_INT, -1000, 1000},
    {"input", "rtl_bw_khz", "RTL-SDR DSP bandwidth in kHz", DSDCFG_SCHEMA_STR(DSD_ANALOG_RTL_DSP_BW_DEFAULT_KHZ), NULL,
     DSDCFG_TYPE_INT, 4, DSD_ANALOG_RTL_DSP_BW_MAX_KHZ},
    {"input", "rtl_sql", "Squelch level in dB (0 to disable); radio and audio inputs", "0", NULL, DSDCFG_TYPE_INT, -120,
     0},
    {"input", "rtl_sql_mode",
     "Squelch: a fixed level (rtl_sql), auto (a margin over the learned noise floor; radio inputs) or noise (FM "
     "quieting)",
     "level", "level|auto|noise", DSDCFG_TYPE_ENUM, 0, 0},
    {"input", "rtl_sql_margin_db", "Auto squelch margin over the noise floor, or noise squelch quieting, in dB", "10",
     NULL, DSDCFG_TYPE_INT, 3, 30},
    {"input", "rtl_volume", "RTL-SDR volume multiplier", "2", NULL, DSDCFG_TYPE_INT, 1, 3},
    {"input", "auto_ppm", "Enable carrier/error-based RTL auto-PPM correction", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"input", "rtltcp_host", "RTL-TCP server hostname or IP", "127.0.0.1", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "rtltcp_port", "RTL-TCP server port", "1234", NULL, DSDCFG_TYPE_INT, 1, 65535},
    {"input", "airspy_serial", "Airspy serial (16 hex digits; empty selects first device)", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"input", "airspy_sample_rate", "Airspy sample rate in Hz (0 selects automatically)", "0", NULL, DSDCFG_TYPE_INT, 0,
     10000000},
    {"input", "airspy_gain_mode", "Airspy gain mode", "sensitivity", "sensitivity|linearity|manual", DSDCFG_TYPE_ENUM,
     0, 0},
    {"input", "airspy_sensitivity_gain", "Airspy sensitivity gain index", "10", NULL, DSDCFG_TYPE_INT, 0, 21},
    {"input", "airspy_linearity_gain", "Airspy linearity gain index", "10", NULL, DSDCFG_TYPE_INT, 0, 21},
    {"input", "airspy_lna_gain", "Airspy lna gain index", "1", NULL, DSDCFG_TYPE_INT, 0, 15},
    {"input", "airspy_mixer_gain", "Airspy mixer gain index", "5", NULL, DSDCFG_TYPE_INT, 0, 15},
    {"input", "airspy_vga_gain", "Airspy vga gain index", "5", NULL, DSDCFG_TYPE_INT, 0, 15},
    {"input", "airspy_lna_agc", "Airspy lna agc", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"input", "airspy_mixer_agc", "Airspy mixer agc", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"input", "airspy_bias_tee", "Airspy bias tee", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"input", "soapy_args", "SoapySDR device selection args string", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "soapy_profile", "SoapySDR profile", "auto",
     "auto|generic|airspy|sdrplay|hackrf|lime|pluto|rtlsdr|uhd|sddc", DSDCFG_TYPE_ENUM, 0, 0},
    {"input", "soapy_stream_format", "SoapySDR RX stream format", "auto", "auto|cf32|cs16", DSDCFG_TYPE_ENUM, 0, 0},
    {"input", "soapy_antenna", "SoapySDR RX antenna name", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "soapy_clock", "SoapySDR clock source name", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "soapy_settings", "SoapySDR device/RX setting overrides (key=value[,rx:key=value])", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"input", "soapy_gains", "SoapySDR named gain stages (NAME:dB[,NAME:dB])", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "soapy_bandwidth_hz", "SoapySDR hardware bandwidth in Hz (-1 profile, 0 auto)", "-1", NULL,
     DSDCFG_TYPE_INT, -1, 20000000},
    {"input", "digital_resample", "Resample the digital FSK stream to the resampler target rate", "auto", "auto|on|off",
     DSDCFG_TYPE_ENUM, 0, 0},
    {"input", "file_path", "Input audio file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"input", "file_sample_rate", "Input file sample rate in Hz", "48000", NULL, DSDCFG_TYPE_INT, 8000, 192000},
    {"input", "tcp_host", "TCP direct input hostname", "127.0.0.1", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "tcp_port", "TCP direct input port", "7355", NULL, DSDCFG_TYPE_INT, 1, 65535},
    {"input", "udp_addr", "UDP input bind address", "127.0.0.1", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "udp_port", "UDP input port", "7355", NULL, DSDCFG_TYPE_INT, 1, 65535},
    {"input", "iq_host", "I/Q stream server (iqtcp) or bind address (iqudp)", "127.0.0.1", NULL, DSDCFG_TYPE_STRING, 0,
     0},
    {"input", "iq_port", "I/Q stream port", "1234", NULL, DSDCFG_TYPE_INT, 1, 65535},
    {"input", "iq_rate", "I/Q stream sample rate in samples per second (supports k/M suffix)", "240k", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"input", "iq_format", "I/Q stream sample format", "cs16", "cu8|cs8|cs16|cs32|cf32", DSDCFG_TYPE_ENUM, 0, 0},
    {"input", "iq_freq", "I/Q stream receiver (centre) frequency; empty for unknown (supports K/M/G suffix)", "", NULL,
     DSDCFG_TYPE_FREQ, 0, 0},
    {"input", "if_device", "IF audio input device name (ifaudio); empty for the default input", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"input", "if_freq", "IF audio receiver's tuned frequency; empty for unknown (supports K/M/G suffix)", "", NULL,
     DSDCFG_TYPE_FREQ, 0, 0},
    {"input", "if_hz",
     "Centre of the IF audio input's IF in Hz (live input only; a recording uses --if-hz with --iq-replay-if)", "12000",
     NULL, DSDCFG_TYPE_INT, 0, 0},
    {"input", "if_spectrum", "Orientation of a receiver's IF output", "upright", "upright|inverted", DSDCFG_TYPE_ENUM,
     0, 0},
    {"input", "if_channel", "Channel of a receiver's IF output to read", "mix", "mix|left|right", DSDCFG_TYPE_ENUM, 0,
     0},
    {"input", "input_warn_db", "Low input-level advisory threshold in dBFS", "-40.0", NULL, DSDCFG_TYPE_DOUBLE, -200,
     0},

    /* [output] section */
    {"output", "backend", "Audio output backend", "pulse", "pulse|null", DSDCFG_TYPE_ENUM, 0, 0},
    {"output", "pulse_sink", "PulseAudio sink device name", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"output", "frontend", "Frontend implementation", "none", "none|terminal", DSDCFG_TYPE_ENUM, 0, 0},
    {"output", "terminal_mouse_wheel", "Terminal mouse wheel steps -Y and trunk-scan channels", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},

    /* [mode] section */
    {"mode", "decode", "Decode mode preset", "auto",
     "auto|p25p1|p25p2|dmr|dmr_mono|nxdn48|nxdn96|x2tdma|ysf|dstar|edacs_pv|dpmr|m17|tdma|analog|am|tetra",
     DSDCFG_TYPE_ENUM, 0, 0},
    {"mode", "dmr_mono", "Enable the DMR single-slot mono decoder without changing the decode preset", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"mode", "dmr_lrrp_ports", "Extra UDP ports decoded as DMR LRRP, comma-separated (at most 8)", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"mode", "dmr_udp_comp_ports",
     "UDP ports linked to DMR compressed-UDP port indices 95-127, comma-separated <index>=<port> (e.g. 97=4005)", "",
     NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"mode", "edacs_addressing",
     "EDACS addressing mode without changing the decode preset: none (ProVoice alone, -fp), standard (-fh) or "
     "extended (-fe); wins over edacs_ea",
     "", "none|standard|extended", DSDCFG_TYPE_ENUM, 0, 0},
    {"mode", "edacs_ea",
     "Older form of edacs_addressing: true is extended, false standard addressing; read when edacs_addressing is "
     "absent",
     "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"mode", "edacs_esk", "Apply the EDACS ESK 0xA0 scrambling mask, without changing the decode preset", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"mode", "demod", "Demodulator path (auto/C4FM/GFSK/QPSK)", "auto", "auto|c4fm|gfsk|qpsk", DSDCFG_TYPE_ENUM, 0, 0},

    /* [trunking] section */
    {"trunking", "enabled", "Enable trunking support", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "chan_csv", "Channel map CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunking", "group_csv", "Group list CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunking", "p25_bandplan_csv", "P25 band plan CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunking", "src_csv", "Source ID alias list CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunking", "allow_list", "Use group.csv as allow list (vs block list)", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "persist_tg_lockouts", "Save quick user talkgroup lockouts to the global group file", "true", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "tune_group_calls", "Tune to group voice calls", "true", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "tune_private_calls", "Tune to private/individual calls", "true", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "tune_data_calls", "Tune to data channel grants", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "tune_enc_calls", "Follow P25 encrypted grants without key lockout", "true", NULL, DSDCFG_TYPE_BOOL, 0,
     0},
    {"trunking", "scanner", "Use the channel map as a conventional scanner instead of following a control channel",
     "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "p25_prefer_candidates", "Prefer learned P25 control-channel candidates when hunting", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "scan_voice_only", "Only stop scan on channels carrying voice", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "scan_skip_silent", "Skip a silent conventional scan channel after a quick RF check", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"trunking", "scan_skip_silent_ms",
     "Expert: length of the skip-silent reading in ms, rounded up to 10 ms slices (0 = the calibrated reading; else "
     "10..500)",
     "0", NULL, DSDCFG_TYPE_INT, 0, DSD_SCAN_SKIP_SILENT_MS_MAX},
    {"trunking", "scan_voice_qualify_ms", "Window after sync in which voice must appear or the scan moves on", "1000",
     NULL, DSDCFG_TYPE_INT, 100, 600000},
    {"trunking", "scan_voice_hold_ms", "Time to stay after the last voice frame", "2000", NULL, DSDCFG_TYPE_INT, 100,
     600000},
    {"trunking", "scan_max_visit_ms", "Maximum time on one scan target per visit (0 disables; else 1000..3600000)", "0",
     NULL, DSDCFG_TYPE_INT, 0, 3600000},

    /* [radioreference] section */
    {"radioreference", "username", "RadioReference account username", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"radioreference", "app_key", "RadioReference application key (ignored when a key is baked into the build)", "",
     NULL, DSDCFG_TYPE_STRING, 0, 0},

    /* [trunk_scan] section */
    {"trunk_scan", "enabled", "Enable single-tuner trunk scan mode", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"trunk_scan", "targets_csv", "Trunk scan target list CSV file path (list 1)", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunk_scan", "targets_csv_2", "Trunk scan list 2 target CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunk_scan", "targets_csv_3", "Trunk scan list 3 target CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunk_scan", "targets_csv_4", "Trunk scan list 4 target CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunk_scan", "targets_csv_5", "Trunk scan list 5 target CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunk_scan", "targets_csv_6", "Trunk scan list 6 target CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunk_scan", "targets_csv_7", "Trunk scan list 7 target CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunk_scan", "targets_csv_8", "Trunk scan list 8 target CSV file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"trunk_scan", "lists_off", "Trunk scan lists that start switched off, by number (e.g. 2, 3)", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"trunk_scan", "idle_dwell_ms", "Default idle dwell per scan target", "3000", NULL, DSDCFG_TYPE_INT, 250, 600000},
    {"trunk_scan", "activity_hold_ms",
     "Default conventional digital activity hold (DMR, P25, NXDN, YSF, D-STAR, dPMR, M17, TETRA DMO) and analog "
     "(nfm/am-conventional) carrier tail",
     "1200", NULL, DSDCFG_TYPE_INT, 250, 600000},

    /* [logging] section */
    {"logging", "event_log", "Event history log file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"logging", "frame_log", "Frame trace log file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"logging", "p25_sm_log", "P25 state-machine health log file path", "", NULL, DSDCFG_TYPE_PATH, 0, 0},

    /* [alerts] section */
    {"alerts", "enabled", "Enable audible call-alert beeps", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"alerts", "voice_start", "Beep when a voice call starts", "true", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"alerts", "voice_end", "Beep when a voice call ends", "true", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"alerts", "data", "Beep when a data call is logged", "true", NULL, DSDCFG_TYPE_BOOL, 0, 0},

    /* [recording] section */
    {"recording", "per_call_wav", "Enable per-call WAV output (decoded voice, and conventional analog calls)", "false",
     NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"recording", "per_call_wav_dir", "Per-call WAV output directory", "./WAV", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"recording", "static_wav", "Static decoded voice WAV output file", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"recording", "raw_wav", "Raw (48 kHz) audio WAV output file", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"recording", "unknown_talkgroups_only", "Record only talkgroups not in the group list", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"recording", "analog_max_gap_ms",
     "Longest pause in ms that keeps one analog call and its recording going, saved as silence (its end as heard while "
     "analog_preroll_ms is on); 200 or less is off",
     DSDCFG_SCHEMA_STR(DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS), NULL, DSDCFG_TYPE_INT, 0,
     DSD_ANALOG_RECORD_MAX_GAP_MAX_MS},
    {
        "recording",
        "analog_preroll_ms",
        "Audio in ms from just before an NFM call that each new recording starts with, "
        "only what the tone filter allows; 0 is off",
        DSDCFG_SCHEMA_STR(DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS),
        NULL,
        DSDCFG_TYPE_INT,
        0,
        DSD_ANALOG_RECORD_PREROLL_MAX_MS,
    },
    {"recording", "rdio_mode", "rdio-scanner export mode", "off", "off|dirwatch|api|both", DSDCFG_TYPE_ENUM, 0, 0},
    {"recording", "rdio_system_id", "rdio-scanner numeric system ID", "0", NULL, DSDCFG_TYPE_INT, 0, 2147483647},
    {"recording", "rdio_api_url", "rdio-scanner API base URL", "http://127.0.0.1:3000", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"recording", "rdio_api_key", "rdio-scanner API key", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"recording", "rdio_upload_timeout_ms", "rdio API upload timeout in milliseconds", "5000", NULL, DSDCFG_TYPE_INT,
     100, 120000},
    {"recording", "rdio_upload_retries", "rdio API upload attempts per call", "1", NULL, DSDCFG_TYPE_INT, 0, 10},
    {"recording", "rdio_api_delete_after_upload", "Delete per-call WAV after successful API-only upload", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {
        "recording",
        "rdio_analog_system_id",
        "rdio-scanner system ID for analog calls; 0 uses rdio_system_id",
        "0",
        NULL,
        DSDCFG_TYPE_INT,
        0,
        2147483647,
    },
    {
        "recording",
        "rdio_analog_talkgroup",
        "rdio-scanner talkgroup for analog calls with no known frequency (audio input); 0 leaves them unexported",
        "0",
        NULL,
        DSDCFG_TYPE_INT,
        0,
        2147483647,
    },
    {
        "recording",
        "rdio_unknown_talkgroup",
        "rdio-scanner talkgroup for digital calls with no talkgroup and no known frequency (audio input, or an "
        "SDRTrunk .mbe call played with -r); 0 leaves them unexported",
        "0",
        NULL,
        DSDCFG_TYPE_INT,
        0,
        2147483647,
    },
    {"recording", "rdio_system_by_frequency",
     "File each rdio-scanner call with a known frequency under the system numbered by that frequency in kHz", "false",
     NULL, DSDCFG_TYPE_BOOL, 0, 0},

    /* [dsp] section */
    {"dsp", "iq_balance", "Enable RTL IQ balance (image suppression)", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"dsp", "iq_dc_block", "Enable RTL I/Q DC blocker", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},

    /* [receive] section */
    {"receive", "slot_enabled", "Enable the SLOT receive filter; unknown identifiers wait for validation", "false",
     NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"receive", "slot_allow", "Slash-separated SLOT allow list (NAC is hexadecimal); block wins", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"receive", "slot_block", "Slash-separated SLOT block list (NAC is hexadecimal); block wins", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"receive", "dcc_enabled", "Enable the DCC receive filter; unknown identifiers wait for validation", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"receive", "dcc_allow", "Slash-separated DCC allow list (NAC is hexadecimal); block wins", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"receive", "dcc_block", "Slash-separated DCC block list (NAC is hexadecimal); block wins", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"receive", "ran_enabled", "Enable the RAN receive filter; unknown identifiers wait for validation", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"receive", "ran_allow", "Slash-separated RAN allow list (NAC is hexadecimal); block wins", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"receive", "ran_block", "Slash-separated RAN block list (NAC is hexadecimal); block wins", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"receive", "nac_enabled", "Enable the NAC receive filter; unknown identifiers wait for validation", "false", NULL,
     DSDCFG_TYPE_BOOL, 0, 0},
    {"receive", "nac_allow", "Slash-separated NAC allow list (NAC is hexadecimal); block wins", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"receive", "nac_block", "Slash-separated NAC block list (NAC is hexadecimal); block wins", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},
    {"receive", "names", "Service naming options, e.g. --dcc-name \"7=Hospital\"; names alone do not filter", "", NULL,
     DSDCFG_TYPE_STRING, 0, 0},

    /* [analog] section */
    {"analog", "nfm_bandwidth_hz",
     "NFM channel-filter width in Hz: the full RF passband, not the tuner or audio bandwidth. Leave it out for the "
     "default; an explicit value, 16000 included, always runs the channel filter and must fit the DSP rate",
     "16000", NULL, DSDCFG_TYPE_INT, 8000, 25000},
    {"analog", "am_bandwidth_hz",
     "AM channel-filter width in Hz: the full RF passband, not the tuner or audio bandwidth; decode = am needs an I/Q "
     "radio input. Leave it out for the default; it must fit the DSP rate",
     "6000", NULL, DSDCFG_TYPE_INT, 5000, 20000},
    {"analog", "tone_filter",
     "CTCSS/DCS receive policy on the analog FM monitor and nfm scan rows: allow hears only traffic carrying a "
     "tone_list tone or code, block mutes it; off (the default) keeps tone_list. The received tone is shown apart",
     "off", "off|allow|block", DSDCFG_TYPE_ENUM, 0, 0},
    {"analog", "tone_list",
     "Tones and codes for tone_filter: '/'-separated supported CTCSS tones (150.0 too) and DCS codes, e.g. "
     "67.0/100.0/D023N (a bare D023 is D023N; commas are refused)",
     "", NULL, DSDCFG_TYPE_STRING, 0, 0},
};

/* Deprecated persisted spellings remain accepted for read compatibility, but are deliberately kept out of the
 * enumerated schema so generated templates expose only canonical keys. */
static const dsdcfg_schema_entry_t s_compat_alias_schema[] = {
    {"input", "pulse_input", "Deprecated alias for pulse_source", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"input", "rtl_auto_ppm", "Deprecated alias for auto_ppm", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"output", "pulse_output", "Deprecated alias for pulse_sink", "", NULL, DSDCFG_TYPE_STRING, 0, 0},
    {"output", "ncurses_ui", "Deprecated boolean alias for frontend", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"logging", "event_log_file", "Deprecated alias for event_log", "", NULL, DSDCFG_TYPE_PATH, 0, 0},
    {"alerts", "call_alert", "Deprecated alias for enabled", "false", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"alerts", "start", "Deprecated alias for voice_start", "true", NULL, DSDCFG_TYPE_BOOL, 0, 0},
    {"alerts", "end", "Deprecated alias for voice_end", "true", NULL, DSDCFG_TYPE_BOOL, 0, 0},
};

static const int s_schema_count = sizeof(s_schema) / sizeof(s_schema[0]);
static const int s_compat_alias_schema_count = sizeof(s_compat_alias_schema) / sizeof(s_compat_alias_schema[0]);

int
dsdcfg_schema_count(void) {
    return s_schema_count;
}

const dsdcfg_schema_entry_t*
dsdcfg_schema_get(int index) {
    if (index < 0 || index >= s_schema_count) {
        return NULL;
    }
    return &s_schema[index];
}

const dsdcfg_schema_entry_t*
dsdcfg_schema_find(const char* section, const char* key) {
    if (!section || !key) {
        return NULL;
    }
    for (int i = 0; i < s_schema_count; i++) {
        if (dsd_strcasecmp(s_schema[i].section, section) == 0 && dsd_strcasecmp(s_schema[i].key, key) == 0) {
            return &s_schema[i];
        }
    }
    for (int i = 0; i < s_compat_alias_schema_count; i++) {
        if (dsd_strcasecmp(s_compat_alias_schema[i].section, section) == 0
            && dsd_strcasecmp(s_compat_alias_schema[i].key, key) == 0) {
            return &s_compat_alias_schema[i];
        }
    }
    return NULL;
}

void
dsdcfg_diags_init(dsdcfg_diagnostics_t* diags) {
    if (!diags) {
        return;
    }
    diags->items = NULL;
    diags->count = 0;
    diags->capacity = 0;
    diags->error_count = 0;
    diags->warning_count = 0;
    diags->dropped = 0;
}

#ifdef DSD_NEO_TEST_HOOKS
static int g_diag_growth_skip;
static int g_diag_growth_fail;

void
dsdcfg_test_fail_diag_growth(int skip, int count) {
    g_diag_growth_skip = skip;
    g_diag_growth_fail = count;
}

/* Whether this growth fails (test hook). */
static int
diag_growth_fails(void) {
    if (g_diag_growth_skip > 0) {
        g_diag_growth_skip--;
        return 0;
    }
    if (g_diag_growth_fail > 0) {
        g_diag_growth_fail--;
        return 1;
    }
    return 0;
}
#else
static int
diag_growth_fails(void) {
    return 0;
}
#endif

/* Room for one more diagnostic in @p diags: 1, or 0 when the array cannot grow (its size checked, issue #1043). */
static int
diags_make_room(dsdcfg_diagnostics_t* diags) {
    if (diags->count < diags->capacity) {
        return 1;
    }
    if (diags->capacity > INT_MAX / 2 || diag_growth_fails()) {
        return 0;
    }
    const int new_cap = diags->capacity == 0 ? 8 : diags->capacity * 2;
    if ((size_t)new_cap > SIZE_MAX / sizeof(*diags->items)) {
        return 0;
    }
    dsdcfg_diagnostic_t* new_items = (dsdcfg_diagnostic_t*)realloc(diags->items, (size_t)new_cap * sizeof(*new_items));
    if (!new_items) {
        return 0;
    }
    diags->items = new_items;
    diags->capacity = new_cap;
    return 1;
}

void
dsdcfg_diags_add(dsdcfg_diagnostics_t* diags, dsdcfg_diag_level_t level, int line, const char* section, const char* key,
                 const char* message) {
    if (!diags) {
        return;
    }

    /* Counted whether or not it is kept: a dropped error still fails the check it belongs to (issue #1043). The counts
       stop at INT_MAX: a count that stays positive is what every check reads. */
    if (level == DSDCFG_DIAG_ERROR) {
        diags->error_count += diags->error_count < INT_MAX ? 1 : 0;
    } else if (level == DSDCFG_DIAG_WARNING) {
        diags->warning_count += diags->warning_count < INT_MAX ? 1 : 0;
    }
    if (!diags_make_room(diags)) {
        diags->dropped += diags->dropped < INT_MAX ? 1 : 0;
        return;
    }

    dsdcfg_diagnostic_t* d = &diags->items[diags->count++];
    d->level = level;
    d->line_number = line;
    d->source_path[0] = '\0';

    d->section[0] = '\0';
    if (section) {
        DSD_SNPRINTF(d->section, sizeof(d->section), "%s", section);
        d->section[sizeof(d->section) - 1] = '\0';
    }

    d->key[0] = '\0';
    if (key) {
        DSD_SNPRINTF(d->key, sizeof(d->key), "%s", key);
        d->key[sizeof(d->key) - 1] = '\0';
    }

    d->message[0] = '\0';
    if (message) {
        DSD_SNPRINTF(d->message, sizeof(d->message), "%s", message);
        d->message[sizeof(d->message) - 1] = '\0';
    }
}

void
dsdcfg_diags_free(dsdcfg_diagnostics_t* diags) {
    if (!diags) {
        return;
    }
    free(diags->items);
    diags->items = NULL;
    diags->count = 0;
    diags->capacity = 0;
    diags->error_count = 0;
    diags->warning_count = 0;
    diags->dropped = 0;
}

void
dsdcfg_diags_print(const dsdcfg_diagnostics_t* diags, FILE* stream, const char* path) {
    if (!diags || !stream) {
        return;
    }

    for (int i = 0; i < diags->count; i++) {
        const dsdcfg_diagnostic_t* d = &diags->items[i];
        const char* diagnostic_path = d->source_path[0] ? d->source_path : path;
        const char* level_str = "info";
        if (d->level == DSDCFG_DIAG_WARNING) {
            level_str = "warning";
        } else if (d->level == DSDCFG_DIAG_ERROR) {
            level_str = "error";
        }

        if (diagnostic_path && d->line_number > 0) {
            DSD_FPRINTF(stream, "%s:%d: %s", diagnostic_path, d->line_number, level_str);
        } else if (d->line_number > 0) {
            DSD_FPRINTF(stream, "line %d: %s", d->line_number, level_str);
        } else {
            DSD_FPRINTF(stream, "%s", level_str);
        }

        /* The section, the key and the message may quote the file's own bytes (a profile name, a key): shown with
           their control characters as '?' (issue #1043); the diagnostic keeps them. */
        char section[sizeof d->section];
        char key[sizeof d->key];
        char message[sizeof d->message];
        dsd_text_copy_for_display(section, sizeof section, d->section);
        dsd_text_copy_for_display(key, sizeof key, d->key);
        dsd_text_copy_for_display(message, sizeof message, d->message);
        if (section[0] && key[0]) {
            DSD_FPRINTF(stream, " [%s] %s: ", section, key);
        } else if (section[0]) {
            DSD_FPRINTF(stream, " [%s]: ", section);
        } else {
            DSD_FPRINTF(stream, ": ");
        }

        DSD_FPRINTF(stream, "%s\n", message);
    }

    if (diags->error_count > 0 || diags->warning_count > 0) {
        DSD_FPRINTF(stream, "\nSummary: %d error(s), %d warning(s)\n", diags->error_count, diags->warning_count);
    }
}

int
dsdcfg_schema_sections(const char** sections, int max_sections) {
    if (!sections || max_sections <= 0) {
        return 0;
    }

    int count = 0;
    for (int i = 0; i < s_schema_count && count < max_sections; i++) {
        const char* sec = s_schema[i].section;

        /* Check if section already in output list */
        int found = 0;
        for (int j = 0; j < count; j++) {
            if (dsd_strcasecmp(sections[j], sec) == 0) {
                found = 1;
                break;
            }
        }

        if (!found) {
            sections[count++] = sec;
        }
    }

    return count;
}
